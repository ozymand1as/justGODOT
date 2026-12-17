#include "physics/pfx_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// Explicit little-endian assembly: the host byte order is never assumed
// (docs section 7.1: every PFX word is a little-endian record word).
std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool has_pfx_magic(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return offset + sizeof(kPfxFileMagic) <= bytes.size() &&
           std::memcmp(bytes.data() + offset, kPfxFileMagic, sizeof(kPfxFileMagic)) == 0;
}

// True when every byte in [offset, offset + count) is zero. Used for the EOF
// tail: the shipped entries end with 0..3 trailing zero bytes.
bool all_zero(std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t count) noexcept {
    if (offset + count > bytes.size())
        return false;
    for (std::size_t i = offset; i < offset + count; ++i) {
        if (bytes[i] != 0)
            return false;
    }
    return true;
}

std::string hex_u32(std::uint32_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(10);
    // Fixed-width 8-nibble rendering keeps error strings deterministic.
    for (int shift = 28; shift >= 0; shift -= 4)
        out += kDigits[(value >> shift) & 0xFu];
    return out;
}

JCError pfx_error(JCErrorCode code, std::string_view source, std::string_view default_source,
                  JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string(default_source) : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// One NAME record collected during the scan; the sparse table is built after
// the scan so a DATA record may legally reference a NAME declared later.
struct RawName {
    std::uint32_t index = 0;
    std::string name;
};

// One DATA record collected during the scan; payload spans are resolved
// against the graph-owned copy once the scan finishes.
struct RawData {
    std::uint32_t object = 0;
    std::uint32_t class_index = 0;
    std::optional<std::uint32_t> parent;
    bool is_data_b = false;
    std::size_t payload_offset = 0;
    std::size_t payload_size = 0;
    std::size_t record_offset = 0;
};

// Shared parser body. `pfx_offset` is 0 for a direct payload and 64 for a
// `.pfs` wrapper; every error offset is absolute in `bytes`.
JCResult<PfxGraph> parse_pfx_impl(std::span<const std::uint8_t> bytes, std::size_t pfx_offset,
                                  std::string_view source) {
    PfxGraph graph;
    graph.source_bytes.assign(bytes.begin(), bytes.end());
    const std::uint8_t *base = graph.source_bytes.data();
    const std::size_t size = graph.source_bytes.size();

    if (size < pfx_offset + kPfxHeaderSize) {
        return JCResult<PfxGraph>::err(pfx_error(JCErrorCode::malformed, source, "PFX", pfx_offset,
                                                 "PFX payload is shorter than the 68-byte header"));
    }
    if (!has_pfx_magic(graph.source_bytes, pfx_offset)) {
        return JCResult<PfxGraph>::err(
            pfx_error(JCErrorCode::malformed, source, "PFX", pfx_offset,
                      "PFX magic \"PFX\\0\" is missing at the payload start"));
    }
    graph.pfx_offset = pfx_offset;
    graph.wrapper = std::span<const std::uint8_t>(graph.source_bytes).subspan(0, pfx_offset);

    graph.header.version = read_u32_le(base + pfx_offset + 4);
    if (graph.header.version != kPfxVersion) {
        // The 40 non-SARC version-2 records in the installation carry raw
        // `.hke` XML after this header, not tagged records (docs section 7.1
        // pins version 1); they are rejected instead of misparsed.
        return JCResult<PfxGraph>::err(
            pfx_error(JCErrorCode::unsupported, source, "PFX", pfx_offset + 4,
                      "unsupported PFX version " + std::to_string(graph.header.version) +
                          "; only version 1 is shipped"));
    }
    // `count` stays raw: its semantics are unpinned (shipped values 1..19)
    // and it is never compared against the parsed record count.
    graph.header.count = read_u32_le(base + pfx_offset + 8);
    std::memcpy(graph.header.reserved.data(), base + pfx_offset + 12, graph.header.reserved.size());

    std::vector<RawName> raw_names;
    std::vector<RawData> raw_data;
    std::size_t cursor = pfx_offset + kPfxHeaderSize;

    // Bounds-checked cursor helpers: every read below is preceded by fits(),
    // so no read ever runs past the end and no allocation is driven by a
    // declared length before that check (docs section 7.1 caps policy).
    auto fits = [&](std::size_t offset, std::size_t count) noexcept {
        return offset <= size && count <= size - offset;
    };

    while (cursor < size) {
        const std::size_t remaining = size - cursor;
        // EOF tail: a run of zero bytes terminates the stream. The shipped
        // entries carry 0..3 trailing zero bytes here; non-zero tail bytes
        // are malformed rather than silently skipped.
        if (all_zero(graph.source_bytes, cursor, remaining))
            break;
        if (remaining < 4) {
            return JCResult<PfxGraph>::err(
                pfx_error(JCErrorCode::malformed, source, "PFX", cursor,
                          "truncated PFX tail (fewer than 4 bytes before end of input)"));
        }
        const std::uint32_t tag = read_u32_le(base + cursor);

        if (tag == kPfxMagicName) {
            if (!fits(cursor, 8)) {
                return JCResult<PfxGraph>::err(pfx_error(JCErrorCode::malformed, source, "PFX",
                                                         cursor, "truncated NAME record header"));
            }
            const std::uint32_t length = read_u32_le(base + cursor + 4);
            if (length < 4) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 4,
                              "NAME length " + std::to_string(length) + " is below 4"));
            }
            if (static_cast<std::size_t>(length) - 4 > kPfxMaxNameLength) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 4,
                              "NAME length " + std::to_string(length) + " exceeds the " +
                                  std::to_string(kPfxMaxNameLength + 4) + "-byte cap"));
            }
            // Record = magic(4) + len(4) + index(4) + name(len-4) + sentinel(4)
            //         = 12 + len bytes.
            if (!fits(cursor, 12 + length)) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor,
                              "truncated NAME record (declared length does not fit the input)"));
            }
            const std::uint32_t index = read_u32_le(base + cursor + 8);
            if (index > kPfxMaxNameIndex) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 8,
                              "NAME index " + std::to_string(index) + " exceeds the " +
                                  std::to_string(kPfxMaxNameIndex) + " cap"));
            }
            const std::uint32_t sentinel = read_u32_le(base + cursor + 8 + length);
            if (sentinel != kPfxMagicNameEnd) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 8 + length,
                              "NAME trailing sentinel is " + hex_u32(sentinel) + ", expected " +
                                  hex_u32(kPfxMagicNameEnd)));
            }
            const std::size_t name_offset = cursor + 12;
            const std::size_t name_size = length - 4;
            raw_names.push_back(RawName{
                index, std::string(reinterpret_cast<const char *>(base + name_offset), name_size)});
            cursor += 12 + length;
            continue;
        }

        if (tag == kPfxMagicDataA || tag == kPfxMagicDataB) {
            const bool variant_b = tag == kPfxMagicDataB;
            if (!fits(cursor, 16)) {
                return JCResult<PfxGraph>::err(pfx_error(JCErrorCode::malformed, source, "PFX",
                                                         cursor, "truncated DATA record header"));
            }
            const std::uint32_t length = read_u32_le(base + cursor + 4);
            std::size_t record_size = 0;
            std::size_t sentinel_offset = 0;
            std::size_t payload_offset = 0;
            std::size_t payload_size = 0;
            if (variant_b) {
                // Record = magic(4) + len(4) + obj(4) + class(4) + payload(len-8)
                //          + sentinel(4) = 12 + len bytes; len includes the
                // 8-byte obj,class header.
                if (length < 8) {
                    return JCResult<PfxGraph>::err(
                        pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 4,
                                  "DATA-B length " + std::to_string(length) + " is below 8"));
                }
                if (length > kPfxMaxPayloadBytes + 8) {
                    return JCResult<PfxGraph>::err(pfx_error(
                        JCErrorCode::malformed, source, "PFX", cursor + 4,
                        "DATA-B length " + std::to_string(length) + " exceeds the payload cap"));
                }
                payload_size = length - 8;
                payload_offset = cursor + 16;
                sentinel_offset = cursor + 16 + payload_size;
                record_size = 12 + length;
            } else {
                // Record = magic(4) + len(4) + obj(4) + parent(4) + class(4)
                //          + payload(len) + sentinel(4) = 24 + len bytes.
                if (length > kPfxMaxPayloadBytes) {
                    return JCResult<PfxGraph>::err(
                        pfx_error(JCErrorCode::malformed, source, "PFX", cursor + 4,
                                  "DATA-A length " + std::to_string(length) + " exceeds the " +
                                      std::to_string(kPfxMaxPayloadBytes) + "-byte payload cap"));
                }
                payload_size = length;
                payload_offset = cursor + 20;
                sentinel_offset = cursor + 20 + payload_size;
                record_size = 24 + length;
            }
            // record_size already includes the trailing sentinel.
            if (!fits(cursor, record_size)) {
                return JCResult<PfxGraph>::err(
                    pfx_error(JCErrorCode::malformed, source, "PFX", cursor,
                              "truncated DATA record (declared length does not fit the input)"));
            }
            const std::uint32_t sentinel = read_u32_le(base + sentinel_offset);
            const std::uint32_t expected = variant_b ? kPfxMagicDataBEnd : kPfxMagicDataAEnd;
            if (sentinel != expected) {
                return JCResult<PfxGraph>::err(pfx_error(
                    JCErrorCode::malformed, source, "PFX", sentinel_offset,
                    (variant_b ? "DATA-B" : "DATA-A") + std::string(" trailing sentinel is ") +
                        hex_u32(sentinel) + ", expected " + hex_u32(expected)));
            }
            if (raw_data.size() >= kPfxMaxObjects) {
                return JCResult<PfxGraph>::err(pfx_error(
                    JCErrorCode::malformed, source, "PFX", cursor,
                    "object count exceeds the " + std::to_string(kPfxMaxObjects) + " cap"));
            }
            RawData data;
            data.object = read_u32_le(base + cursor + 8);
            data.class_index = read_u32_le(base + cursor + (variant_b ? 12 : 16));
            if (!variant_b)
                data.parent = read_u32_le(base + cursor + 12);
            data.is_data_b = variant_b;
            data.payload_offset = payload_offset;
            data.payload_size = payload_size;
            data.record_offset = cursor;
            raw_data.push_back(std::move(data));
            cursor += record_size;
            continue;
        }

        return JCResult<PfxGraph>::err(pfx_error(JCErrorCode::malformed, source, "PFX", cursor,
                                                 "unknown PFX record tag " + hex_u32(tag)));
    }

    // Sparse NAME table: position == index, nullopt where undeclared. Sized
    // to the highest declared index + 1; the kPfxMaxNameIndex cap above bounds
    // the allocation. Duplicate indices keep the first declaration (the
    // corpus never repeats an index; later declarations stay visible in
    // record order but do not replace the first name).
    std::uint32_t max_index = 0;
    bool any_name = false;
    for (const RawName &raw : raw_names) {
        any_name = true;
        if (raw.index > max_index)
            max_index = raw.index;
    }
    if (any_name) {
        graph.names.resize(static_cast<std::size_t>(max_index) + 1);
        for (const RawName &raw : raw_names) {
            if (!graph.names[raw.index].has_value())
                graph.names[raw.index] = PfxNameEntry{raw.index, raw.name};
        }
    }

    // Resolve objects against the finished table. An undeclared class index
    // is not an error: the object keeps an empty class name (docs section
    // 7.1: class indexes the NAME table; the shipped corpus declares every
    // class it uses, but unresolved references stay visible).
    graph.objects.reserve(raw_data.size());
    for (const RawData &raw : raw_data) {
        PfxObject object;
        object.object_index = raw.object;
        object.class_index = raw.class_index;
        object.class_name = std::string(graph.class_name(raw.class_index));
        object.parent = raw.parent;
        object.is_data_b = raw.is_data_b;
        object.payload = std::span<const std::uint8_t>(graph.source_bytes)
                             .subspan(raw.payload_offset, raw.payload_size);
        object.record_offset = raw.record_offset;
        graph.objects.push_back(std::move(object));
    }

    return JCResult<PfxGraph>::ok(std::move(graph));
}

} // namespace

const PfxObject *PfxGraph::find_object(std::uint32_t object_index) const noexcept {
    for (const PfxObject &object : objects) {
        if (object.object_index == object_index)
            return &object;
    }
    return nullptr;
}

JCResult<PfxGraph> jc_parse_pfx_graph(std::span<const std::uint8_t> bytes,
                                      std::string_view source) {
    if (!has_pfx_magic(bytes, 0)) {
        return JCResult<PfxGraph>::err(pfx_error(
            JCErrorCode::malformed, source, "PFX", 0,
            bytes.size() < sizeof(kPfxFileMagic) ? "input is shorter than the PFX magic"
                                                 : "PFX magic \"PFX\\0\" is missing at offset 0"));
    }
    return parse_pfx_impl(bytes, 0, source);
}

JCResult<PfxGraph> jc_parse_pfx_entry(std::span<const std::uint8_t> bytes,
                                      std::string_view source) {
    if (has_pfx_magic(bytes, 0))
        return parse_pfx_impl(bytes, 0, source);
    if (bytes.size() >= kPfxPfsWrapperSize + sizeof(kPfxFileMagic) &&
        has_pfx_magic(bytes, kPfxPfsWrapperSize)) {
        // `.pfs` rule from the shipped corpus: a 64-byte wrapper (a 4x4
        // matrix in every probe) followed by the embedded PFX at offset 64.
        return parse_pfx_impl(bytes, kPfxPfsWrapperSize, source);
    }
    return JCResult<PfxGraph>::err(
        pfx_error(JCErrorCode::malformed, source, "PFX", 0,
                  "no PFX magic at offset 0 or 64 (expected a direct PFX or a 64-byte "
                  ".pfs wrapper)"));
}

std::vector<std::size_t> jc_pfx_objects_by_class(const PfxGraph &graph,
                                                 std::string_view class_name) {
    std::vector<std::size_t> positions;
    for (std::size_t i = 0; i < graph.objects.size(); ++i) {
        if (graph.objects[i].class_name == class_name)
            positions.push_back(i);
    }
    return positions;
}

JCResult<PfxArrayView> jc_pfx_array_view(std::span<const std::uint8_t> payload,
                                         std::size_t header_offset, std::size_t element_bytes) {
    if (element_bytes == 0) {
        return JCResult<PfxArrayView>::err(pfx_error(JCErrorCode::invalid_argument, "PFX array",
                                                     "PFX", header_offset,
                                                     "array element size must be positive"));
    }
    if (header_offset > payload.size() || payload.size() - header_offset < 12) {
        return JCResult<PfxArrayView>::err(
            pfx_error(JCErrorCode::out_of_range, "PFX array", "PFX", header_offset,
                      "array header runs past the payload (need 12 bytes)"));
    }
    const std::uint8_t *p = payload.data() + header_offset;
    PfxArrayView view;
    // The stale host pointer word is preserved verbatim and always ignored:
    // the inline elements are the truth (docs section 7.1).
    view.stale_pointer = read_u32_le(p);
    view.count = read_u32_le(p + 4);
    view.capacity = read_u32_le(p + 8);
    view.element_bytes = element_bytes;
    view.inline_tail = payload.subspan(header_offset + 12);
    // Bounds-check the count before any element byte is touched: the 64-bit
    // product cannot overflow, and an oversized count is rejected here.
    const std::uint64_t needed = static_cast<std::uint64_t>(view.count) * element_bytes;
    if (needed > view.inline_tail.size()) {
        return JCResult<PfxArrayView>::err(pfx_error(
            JCErrorCode::out_of_range, "PFX array", "PFX", header_offset,
            "array count " + std::to_string(view.count) + " x " + std::to_string(element_bytes) +
                " bytes exceeds the " + std::to_string(view.inline_tail.size()) + " inline bytes"));
    }
    view.elements = view.inline_tail.subspan(0, static_cast<std::size_t>(needed));
    return JCResult<PfxArrayView>::ok(std::move(view));
}

} // namespace just_godot
