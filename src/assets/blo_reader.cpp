#include "assets/blo_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// ---------------------------------------------------------------------------
// Format constants. Layout evidence: docs/decoding-reference.md section 2.5
// (`.blo` records and `.cgd` placements) and section 1.3 (Raw Property
// variants used by the damageable scan). Caps bound allocations before stream
// bytes are inspected.
// ---------------------------------------------------------------------------

constexpr std::uint8_t kFileHeader[5] = {0x01, 0x04, 0x00, 0x01, 0x00};
constexpr std::uint8_t kTransformMarker[5] = {0xb1, 0xef, 0xca, 0x0a, 0x08};
constexpr std::uint8_t kTopLevelTag[5] = {0x01, 0x04, 0x00, 0x01, 0x00};
constexpr std::uint8_t kNodeTag[3] = {0x01, 0x05, 0x00};
constexpr std::uint8_t kChildTag[5] = {0x01, 0x01, 0x00, 0x00, 0x00};
constexpr std::uint8_t kNamedChildTag[5] = {0x01, 0x00, 0x00, 0x00, 0x00};
constexpr std::size_t kTransformPayload = 12 * sizeof(float); // 48 bytes

// `.cgd` placement (docs section 2.5).
constexpr std::uint32_t kCgdMagic = 0x83030314u;
constexpr std::size_t kCgdHeaderSize = 0x44;
constexpr std::size_t kCgdTransformBytes = 16 * sizeof(float); // 64
constexpr std::size_t kCgdLodIndexBytes = 2;

// Damageable retention (docs section 2.5). The flat scan walks
// `<u32 id><u8 variant type><payload>` records; variant ids are the Raw
// Property variant table of docs section 1.3.
constexpr std::uint32_t kDamageableClass = 0xef911d14u;
constexpr std::uint32_t kDamageableDisplayName = 0xb8fbd88eu;
constexpr std::uint32_t kDamageableLod = 0xea402acfu;
constexpr std::uint32_t kDamageableDestroyedLod = 0xd221db60u;
constexpr std::uint32_t kDamageableDeath = 0x0de66400u;
constexpr std::uint32_t kDamageableEnable = 0xb701bfeau;
constexpr std::uint32_t kDamageableHealth = 0x8c15bd26u;
constexpr std::uint32_t kDamageableHealthMirror = 0xfdd85bfau;
constexpr std::uint8_t kInstTerminator[9] = {0x01, 0x03, 0x00, 0x04, 0x00, 'i', 'n', 's', 't'};

// Caps.
constexpr std::size_t kMaxBloRecords = 1000000;
constexpr std::size_t kMaxReferenceLength = 4096;
constexpr std::size_t kMaxDamageableArrayElements = 1000000;
constexpr std::size_t kMaxCgdTransforms = 1000000;
constexpr std::size_t kMaxCgdTailStrings = 1000000;

// Little-endian scalar reads; the host byte order is never assumed.
std::uint16_t le16(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t le32(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

float f32_from_bits(std::uint32_t bits) noexcept {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool has_suffix_ci(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size())
        return false;
    const auto tail = text.substr(text.size() - suffix.size());
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char a = tail[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z')
            a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = static_cast<char>(b - 'A' + 'a');
        if (a != b)
            return false;
    }
    return true;
}

bool is_printable_ascii(const std::uint8_t *p, std::size_t size) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
        if (p[i] < 0x20 || p[i] > 0x7e)
            return false;
    }
    return true;
}

void append_unique(std::vector<std::string> &list, std::string value) {
    if (std::find(list.begin(), list.end(), value) != list.end())
        return;
    list.push_back(std::move(value));
}

// Splits a command string on space, tab, CR and LF (docs section 1.3: command
// strings split on those four whitespace characters).
std::vector<std::string> split_space_tokens(const std::string &text) {
    std::vector<std::string> tokens;
    std::size_t start = 0;
    while (start < text.size()) {
        while (start < text.size() && (text[start] == ' ' || text[start] == '\t' ||
                                       text[start] == '\r' || text[start] == '\n'))
            ++start;
        if (start >= text.size())
            break;
        std::size_t end = start;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t' && text[end] != '\r' &&
               text[end] != '\n')
            ++end;
        tokens.emplace_back(text.substr(start, end - start));
        start = end;
    }
    return tokens;
}

// A discovered transform block before its header is fully interpreted.
struct RawRecord {
    BloRecordKind kind = BloRecordKind::Unclassified;
    std::size_t marker = 0;
    std::size_t start = 0;
    std::uint32_t instance_id = 0;
    std::uint16_t flags = 0;
};

// Collects `.lod` / `.pfx` string nodes in [begin, end). Only well-formed
// printable string nodes are read; unknown bytes are opaque. Two encodings
// occur in the shipped tree:
//   03 <u16 len> <ascii>            (path/value nodes)
//   01 03 00 <u16 len> <ascii>      (named nodes, e.g. the "inst" terminator)
// The second form is why the plain 3-byte scan must not read
// `03 00 04 00 69 6e 73 74` as a 1024-byte string. Property-first children can
// place `.lod` strings before the transform, so the whole span is scanned.
void collect_references(std::span<const std::uint8_t> bytes, std::size_t begin, std::size_t end,
                        BloRecord &record) {
    std::size_t i = begin;
    while (i < end) {
        std::size_t header = 0;
        if (i + 5 <= end && bytes[i] == 0x01 && bytes[i + 1] == 0x03 && bytes[i + 2] == 0x00) {
            header = 5;
        } else if (i + 3 <= end && bytes[i] == 0x03) {
            header = 3;
        } else {
            ++i;
            continue;
        }
        const std::size_t length = le16(bytes.data() + i + header - 2);
        if (length == 0 || length > kMaxReferenceLength || i + header + length > end) {
            ++i;
            continue;
        }
        const std::uint8_t *text = bytes.data() + i + header;
        if (is_printable_ascii(text, length)) {
            const std::string value(reinterpret_cast<const char *>(text), length);
            if (has_suffix_ci(value, ".lod"))
                append_unique(record.lod_references, value);
            else if (has_suffix_ci(value, ".pfx"))
                append_unique(record.effect_references, value);
        }
        i += header + length;
    }
}

// Retains the `CDamageableObject` fields of one record. The span from the
// transform marker is a flat sequence of `<u32 id><u8 type><payload>` hashed
// variants (the marker itself is the `0x0acaeff1` Matrix4x3 variant id)
// terminated by the `inst` tag node; this walk follows that sequence strictly
// and retains the damageable fields only when the class variant says
// `CDamageableObject`. Any inconsistency (unknown type, overrun, bad length)
// abandons the optional retention silently: the caller never fails the scene
// because of this optional decode (docs section 2.5).
void collect_damageable_retention(std::span<const std::uint8_t> bytes, std::size_t begin,
                                  std::size_t end, BloRecord &record) {
    BloDamageable retention;
    std::string class_name;
    std::optional<std::int32_t> health_mirror;
    std::size_t i = begin;
    bool terminated = false;
    while (i < end) {
        if (i + sizeof(kInstTerminator) <= end &&
            std::memcmp(bytes.data() + i, kInstTerminator, sizeof(kInstTerminator)) == 0) {
            terminated = true;
            break;
        }
        if (i + 5 > end)
            return; // abandon: truncated header
        const std::uint32_t id = le32(bytes.data() + i);
        const std::uint8_t type = bytes[i + 4];
        std::size_t p = i + 5;
        std::string text;
        std::int32_t integer = 0;
        switch (type) {
        case 0: // Null
            break;
        case 1: // Integer
            if (p + 4 > end)
                return;
            integer = static_cast<std::int32_t>(le32(bytes.data() + p));
            p += 4;
            break;
        case 2: // Float
            if (p + 4 > end)
                return;
            p += 4;
            break;
        case 3: { // String
            if (p + 2 > end)
                return;
            const std::size_t length = le16(bytes.data() + p);
            p += 2;
            if (length > kMaxReferenceLength || p + length > end)
                return;
            text.assign(reinterpret_cast<const char *>(bytes.data() + p), length);
            p += length;
            break;
        }
        case 4: // Vector2
            if (p + 8 > end)
                return;
            p += 8;
            break;
        case 5: // Vector3
            if (p + 12 > end)
                return;
            p += 12;
            break;
        case 6: // Vector4
            if (p + 16 > end)
                return;
            p += 16;
            break;
        case 7: // Matrix3x3
            if (p + 36 > end)
                return;
            p += 36;
            break;
        case 8: // Matrix4x3
            if (p + 48 > end)
                return;
            p += 48;
            break;
        case 9:    // Integers
        case 10: { // Floats
            if (p + 4 > end)
                return;
            const std::uint32_t count = le32(bytes.data() + p);
            p += 4;
            if (count > kMaxDamageableArrayElements ||
                p + 4 * static_cast<std::size_t>(count) > end)
                return;
            p += 4 * static_cast<std::size_t>(count);
            break;
        }
        default:
            return; // abandon: unknown variant type
        }
        switch (id) {
        case kDamageableClass:
            if (type == 3)
                class_name = text;
            break;
        case kDamageableDisplayName:
            if (type == 3)
                retention.display_name = text;
            break;
        case kDamageableLod:
            if (type == 3)
                retention.lod_reference = text;
            break;
        case kDamageableDestroyedLod:
            if (type == 3)
                retention.destroyed_lod_reference = text;
            break;
        case kDamageableDeath:
            if (type == 3)
                retention.death_tokens = split_space_tokens(text);
            break;
        case kDamageableEnable:
            if (type == 3)
                retention.enable_tokens = split_space_tokens(text);
            break;
        case kDamageableHealth:
            if (type == 1) {
                retention.health = integer;
                retention.health_decoded = true;
            }
            break;
        case kDamageableHealthMirror:
            if (type == 1)
                health_mirror = integer;
            break;
        default:
            break;
        }
        i = p;
    }
    if (!terminated && i != end)
        return; // abandon: did not reach a clean boundary
    if (class_name != "CDamageableObject")
        return; // not a damageable object
    if (!retention.health_decoded && health_mirror.has_value()) {
        retention.health = *health_mirror;
        retention.health_decoded = true;
    }
    retention.class_name = class_name;
    record.damageable = std::move(retention);
}

} // namespace

const char *jc_blo_record_kind_name(BloRecordKind kind) noexcept {
    switch (kind) {
    case BloRecordKind::TopLevel:
        return "top-level";
    case BloRecordKind::Nested:
        return "nested";
    case BloRecordKind::Unclassified:
        return "unclassified";
    }
    return "unknown";
}

JCResult<BloFile> jc_parse_blo(std::span<const std::uint8_t> bytes, std::string_view source,
                               const BloParseOptions &options) {
    auto fail = [source](JCErrorCode code, JCOffset offset, std::string reason) {
        JCError error;
        error.code = code;
        error.source.assign(source);
        error.offset = offset;
        error.reason = std::move(reason);
        return JCResult<BloFile>::err(std::move(error));
    };

    if (bytes.size() < 9)
        return fail(JCErrorCode::malformed, 0, "blo: entry is shorter than the 9-byte file header");
    if (std::memcmp(bytes.data(), kFileHeader, sizeof(kFileHeader)) != 0)
        return fail(JCErrorCode::malformed, 0, "blo: bad file header (expected 01 04 00 01 00)");

    BloFile file;
    file.header_hash = le32(bytes.data() + 5);

    // Discover every transform marker and classify the bytes before it.
    std::vector<RawRecord> raw;
    for (std::size_t i = 0; i + sizeof(kTransformMarker) <= bytes.size(); ++i) {
        if (std::memcmp(bytes.data() + i, kTransformMarker, sizeof(kTransformMarker)) != 0)
            continue;
        RawRecord record;
        record.marker = i;
        if (i >= 14 &&
            std::memcmp(bytes.data() + i - 14, kTopLevelTag, sizeof(kTopLevelTag)) == 0 &&
            std::memcmp(bytes.data() + i - 5, kNodeTag, sizeof(kNodeTag)) == 0) {
            record.kind = BloRecordKind::TopLevel;
            record.start = i - 14;
            record.instance_id = le32(bytes.data() + i - 9);
            record.flags = le16(bytes.data() + i - 2);
        } else if (i >= 14 && std::memcmp(bytes.data() + i - 14, kNodeTag, sizeof(kNodeTag)) == 0 &&
                   std::memcmp(bytes.data() + i - 5, kChildTag, sizeof(kChildTag)) == 0) {
            record.kind = BloRecordKind::Nested;
            record.start = i - 14;
            record.flags = le16(bytes.data() + i - 11);
        } else if (i >= 14 &&
                   std::memcmp(bytes.data() + i - 14, kNamedChildTag, sizeof(kNamedChildTag)) ==
                       0 &&
                   std::memcmp(bytes.data() + i - 5, kNamedChildTag, sizeof(kNamedChildTag)) == 0) {
            // `01 00 00 00 00 <u32 child tag> 01 00 00 00 00 <marker>`.
            record.kind = BloRecordKind::Nested;
            record.start = i - 14;
            record.flags = 0;
        } else if (i >= 14 && std::memcmp(bytes.data() + i - 14, kNodeTag, sizeof(kNodeTag)) == 0 &&
                   std::memcmp(bytes.data() + i - 5, kNamedChildTag, sizeof(kNamedChildTag)) == 0) {
            // `01 05 00 <u16 flags> <u32 child tag> 01 00 00 00 00 <marker>`
            // (the province/attached spelling).
            record.kind = BloRecordKind::Nested;
            record.start = i - 14;
            record.flags = le16(bytes.data() + i - 11);
        } else {
            // A transform block with no recognised header. The record boundary
            // is unknown, so it is preserved as an unclassified marker and kept
            // out of the default scene (docs section 2.5).
            record.kind = BloRecordKind::Unclassified;
            record.start = i;
        }
        raw.push_back(record);
        if (raw.size() > kMaxBloRecords)
            return fail(JCErrorCode::malformed, i, "blo: implausible record count");
    }

    if (raw.empty())
        return fail(JCErrorCode::malformed, 0, "blo: no transform/instance records found");

    // Preserve every unclassified marker as a raw range (provenance), even when
    // one is later included as a record.
    for (const RawRecord &record : raw) {
        if (record.kind == BloRecordKind::Unclassified) {
            ++file.unclassified_count;
            file.unclassified.push_back(BloUnclassifiedMarker{
                static_cast<JCOffset>(record.start), static_cast<JCOffset>(record.marker)});
        }
    }

    // Candidate records: recognised records always; unclassified only when the
    // option asks for them. Spans are computed over the candidates so an
    // excluded unclassified marker never truncates a recognised record.
    std::vector<const RawRecord *> candidates;
    candidates.reserve(raw.size());
    for (const RawRecord &record : raw) {
        if (record.kind == BloRecordKind::Unclassified && !options.include_unclassified)
            continue;
        candidates.push_back(&record);
    }
    if (candidates.empty())
        return fail(JCErrorCode::malformed, 0, "blo: no recognised instance records");

    std::sort(candidates.begin(), candidates.end(), [](const RawRecord *a, const RawRecord *b) {
        if (a->start != b->start)
            return a->start < b->start;
        return a->marker < b->marker;
    });

    for (std::size_t index = 0; index < candidates.size(); ++index) {
        const RawRecord &record = *candidates[index];
        const std::size_t own_end =
            index + 1 < candidates.size() ? candidates[index + 1]->start : bytes.size();
        if (own_end <= record.marker || own_end > bytes.size())
            return fail(JCErrorCode::malformed, record.marker, "blo: record span is invalid");

        BloRecord out;
        out.kind = record.kind;
        out.record_offset = static_cast<JCOffset>(record.start);
        out.marker_offset = static_cast<JCOffset>(record.marker);
        out.span_end = static_cast<JCOffset>(own_end);
        out.instance_id = record.instance_id;
        out.flags = record.flags;

        // Decode the 12-float transform at marker + 5 (row-major basis then
        // translation). No axis conversion, no transpose, no rescale.
        const std::size_t transform_begin = record.marker + sizeof(kTransformMarker);
        if (transform_begin + kTransformPayload > bytes.size())
            return fail(JCErrorCode::malformed, transform_begin, "blo: truncated transform");
        for (std::size_t f = 0; f < 12; ++f) {
            const float value = f32_from_bits(le32(bytes.data() + transform_begin + f * 4));
            if (!std::isfinite(value))
                return fail(JCErrorCode::malformed, transform_begin + f * 4,
                            "blo: non-finite transform value");
            if (f < 9)
                out.transform.basis[f] = value;
            else
                out.transform.translation[f - 9] = value;
        }

        // Scan the whole record span for `.lod` / `.pfx` string nodes (a
        // property-first child can place them before the transform).
        collect_references(bytes, record.start, own_end, out);
        // Flat hashed-variant walk for optional damageable retention.
        collect_damageable_retention(bytes, record.marker, own_end, out);

        // Preserve the raw property tree from just after the transform.
        const std::size_t property_begin = transform_begin + kTransformPayload;
        if (own_end > property_begin)
            out.property.assign(bytes.begin() + property_begin, bytes.begin() + own_end);

        if (record.kind == BloRecordKind::TopLevel)
            ++file.top_level_count;
        else if (record.kind == BloRecordKind::Nested)
            ++file.nested_count;
        file.records.push_back(std::move(out));
    }

    return JCResult<BloFile>::ok(std::move(file));
}

JCResult<CgdFile> jc_parse_cgd(std::span<const std::uint8_t> bytes, std::string_view source) {
    auto fail = [source](JCErrorCode code, JCOffset offset, std::string reason) {
        JCError error;
        error.code = code;
        error.source.assign(source);
        error.offset = offset;
        error.reason = std::move(reason);
        return JCResult<CgdFile>::err(std::move(error));
    };
    auto le32_at = [&](JCOffset at) {
        return le32(bytes.data() + at);
    };

    if (bytes.size() < kCgdHeaderSize)
        return fail(JCErrorCode::malformed, 0, "cgd: entry is shorter than the 0x44-byte header");
    if (le32_at(0) != kCgdMagic)
        return fail(JCErrorCode::malformed, 0, "cgd: bad magic (expected 0x83030314)");

    CgdFile file;
    file.variant = le32_at(4);
    if (file.variant != 1 && file.variant != 2)
        return fail(JCErrorCode::malformed, 4,
                    "cgd: unexpected variant " + std::to_string(file.variant));
    file.transform_count = le32_at(8);
    file.lod_count = le32_at(12);
    if (file.transform_count > kMaxCgdTransforms)
        return fail(JCErrorCode::malformed, 8,
                    "cgd: implausible transform count " + std::to_string(file.transform_count));
    if (file.lod_count > kMaxCgdTailStrings)
        return fail(JCErrorCode::malformed, 12,
                    "cgd: implausible lod count " + std::to_string(file.lod_count));

    // The "+0x10..0x43 remaining header fields" are under-specified; preserve
    // them raw rather than guess.
    file.header_remaining.assign(bytes.begin() + 0x10, bytes.begin() + kCgdHeaderSize);

    const std::size_t transforms_begin = kCgdHeaderSize;
    const std::size_t transforms_end = transforms_begin + file.transform_count * kCgdTransformBytes;
    if (transforms_end > bytes.size())
        return fail(JCErrorCode::malformed, transforms_begin, "cgd: truncated transform table");
    file.transforms.reserve(file.transform_count);
    for (std::uint32_t t = 0; t < file.transform_count; ++t) {
        CgdTransform transform;
        const std::size_t begin = transforms_begin + t * kCgdTransformBytes;
        for (std::size_t f = 0; f < 16; ++f) {
            const float value = f32_from_bits(le32_at(begin + f * 4));
            if (!std::isfinite(value))
                return fail(JCErrorCode::malformed, begin + f * 4,
                            "cgd: non-finite transform value");
            transform.matrix[f] = value;
        }
        file.transforms.push_back(transform);
    }

    const std::size_t lod_indices_begin = transforms_end;
    const std::size_t lod_indices_end =
        lod_indices_begin + file.transform_count * kCgdLodIndexBytes;
    if (lod_indices_end > bytes.size())
        return fail(JCErrorCode::malformed, lod_indices_begin, "cgd: truncated lod index table");
    file.lod_indices.reserve(file.transform_count);
    for (std::uint32_t t = 0; t < file.transform_count; ++t)
        file.lod_indices.push_back(le16(bytes.data() + lod_indices_begin + t * kCgdLodIndexBytes));

    // The tail is graph data plus NUL-terminated `.lod` strings; preserve it
    // raw and best-effort scan the `.lod` strings out of it. A string is
    // accumulated over printable bytes and emitted when a non-printable byte
    // (the NUL separator, a control or a high byte) ends a run whose text ends
    // with ".lod"; binary graph bytes between strings never form a match.
    file.tail.assign(bytes.begin() + lod_indices_end, bytes.end());
    std::string run;
    for (std::size_t i = 0; i <= file.tail.size(); ++i) {
        const bool printable = i < file.tail.size() && file.tail[i] >= 0x20 && file.tail[i] <= 0x7e;
        if (printable) {
            if (run.size() >= kMaxReferenceLength)
                run.clear(); // over-long run: not a path, discard and restart
            run.push_back(static_cast<char>(file.tail[i]));
            continue;
        }
        if (run.size() >= 4 && has_suffix_ci(run, ".lod") &&
            file.lod_strings.size() < kMaxCgdTailStrings)
            file.lod_strings.push_back(run);
        run.clear();
    }

    return JCResult<CgdFile>::ok(std::move(file));
}

} // namespace just_godot
