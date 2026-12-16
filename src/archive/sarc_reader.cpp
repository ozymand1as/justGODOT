#include "archive/sarc_reader.hpp"

#include <string>
#include <utility>

namespace just_godot {

namespace {

std::uint32_t read_le32(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 24U);
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

bool is_printable_ascii(std::span<const std::uint8_t> bytes) noexcept {
    for (const std::uint8_t byte : bytes) {
        if (byte < 0x20U || byte > 0x7EU) {
            return false;
        }
    }
    return true;
}

// Basename of a normalised name, or an empty view when it has no '/'.
std::string_view bare_basename(std::string_view normalised) noexcept {
    const std::size_t slash = normalised.find_last_of('/');
    if (slash == std::string_view::npos) {
        return {};
    }
    return normalised.substr(slash + 1);
}

// SARC name comparison (docs/decoding-reference.md section 1.2): case
// insensitive, '\' equal to '/', and a bare basename matches a full build
// path in either direction. Both sides are normalised before comparing.
bool sarc_name_matches(std::string_view normalised_entry,
                       std::string_view normalised_query) noexcept {
    if (normalised_entry == normalised_query) {
        return true;
    }
    if (const std::string_view entry_bare = bare_basename(normalised_entry);
        !entry_bare.empty() && entry_bare == normalised_query) {
        return true;
    }
    const std::string_view query_bare = bare_basename(normalised_query);
    return !query_bare.empty() && query_bare == normalised_entry;
}

} // namespace

std::string sarc_normalise_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char character : name) {
        if (character == '\\') {
            out.push_back('/');
        } else if (character >= 'A' && character <= 'Z') {
            out.push_back(static_cast<char>(character - 'A' + 'a'));
        } else {
            out.push_back(character);
        }
    }
    return out;
}

bool Sarc::has_sarc_prefix(std::span<const std::uint8_t> bytes) noexcept {
    return bytes.size() >= kSarcHeaderSize && read_le32(bytes.data()) == kSarcVersionPrefix &&
           bytes[kSarcMagicOffset] == 'S' && bytes[kSarcMagicOffset + 1] == 'A' &&
           bytes[kSarcMagicOffset + 2] == 'R' && bytes[kSarcMagicOffset + 3] == 'C';
}

// Shared parser body. `prefix` holds at least the header; `container_size` is
// the full record size used for entry range validation. `has_payload` marks
// whether the payload bytes are present for entry_data().
JCResult<Sarc> Sarc::parse_impl(std::span<const std::uint8_t> prefix, JCOffset container_size,
                                bool has_payload, std::string_view source) {
    if (prefix.size() < kSarcHeaderSize) {
        return JCResult<Sarc>::err(make_error(JCErrorCode::malformed, source, 0,
                                              "SARC container shorter than 16 bytes (" +
                                                  std::to_string(prefix.size()) + ")"));
    }
    if (read_le32(prefix.data()) != kSarcVersionPrefix) {
        return JCResult<Sarc>::err(make_error(
            JCErrorCode::malformed, source, 0,
            "SARC version prefix is " + std::to_string(read_le32(prefix.data())) + ", expected 4"));
    }
    if (prefix[kSarcMagicOffset] != 'S' || prefix[kSarcMagicOffset + 1] != 'A' ||
        prefix[kSarcMagicOffset + 2] != 'R' || prefix[kSarcMagicOffset + 3] != 'C') {
        return JCResult<Sarc>::err(make_error(JCErrorCode::malformed, source, kSarcMagicOffset,
                                              "SARC magic is not \"SARC\""));
    }

    Sarc sarc;
    sarc.header_.variant = read_le32(prefix.data() + 8);
    sarc.header_.entry_table_size = read_le32(prefix.data() + 12);

    if (static_cast<JCOffset>(sarc.header_.entry_table_size) > container_size - kSarcHeaderSize) {
        return JCResult<Sarc>::err(make_error(
            JCErrorCode::malformed, source, 12,
            "SARC entry table (" + std::to_string(sarc.header_.entry_table_size) +
                " bytes) runs past the container (" + std::to_string(container_size) + " bytes)"));
    }

    const std::size_t table_end = kSarcHeaderSize + sarc.header_.entry_table_size;
    std::size_t pos = kSarcHeaderSize;
    std::uint32_t previous_offset = 0;
    bool have_previous = false;
    std::size_t entry_index = 0;

    while (pos < table_end) {
        const std::size_t remaining = table_end - pos;
        if (remaining < 4) {
            // Final padding is 0..3 bytes and cannot hold a name length.
            break;
        }
        const std::uint32_t name_length = read_le32(prefix.data() + pos);
        if (name_length == 0) {
            // Zero padding word: the entry table ends here.
            break;
        }
        if (name_length > kSarcMaxNameLength) {
            return JCResult<Sarc>::err(
                make_error(JCErrorCode::malformed, source, pos,
                           "SARC entry name length " + std::to_string(name_length) +
                               " exceeds the " + std::to_string(kSarcMaxNameLength) + "-byte cap"));
        }
        const std::size_t record_size = 4 + name_length + 8;
        if (record_size > remaining) {
            return JCResult<Sarc>::err(
                make_error(JCErrorCode::malformed, source, pos,
                           "SARC entry runs past the entry table (" + std::to_string(record_size) +
                               " bytes needed, " + std::to_string(remaining) + " remain)"));
        }

        const std::span<const std::uint8_t> name_bytes(prefix.data() + pos + 4, name_length);
        if (!is_printable_ascii(name_bytes)) {
            return JCResult<Sarc>::err(
                make_error(JCErrorCode::malformed, source, pos + 4,
                           "SARC entry name is not printable ASCII (no NUL allowed)"));
        }

        SarcEntry entry;
        entry.name.assign(reinterpret_cast<const char *>(name_bytes.data()), name_bytes.size());
        entry.offset = read_le32(prefix.data() + pos + 4 + name_length);
        entry.size = read_le32(prefix.data() + pos + 4 + name_length + 4);
        entry.index = entry_index++;

        const JCOffset data_offset = sarc.header_.data_offset();
        if (entry.offset < data_offset) {
            return JCResult<Sarc>::err(
                make_error(JCErrorCode::malformed, source, pos + 4 + name_length,
                           "SARC entry offset " + std::to_string(entry.offset) +
                               " points into the header (payload starts at " +
                               std::to_string(data_offset) + ")"));
        }
        if (static_cast<JCOffset>(entry.offset) > container_size ||
            entry.size > container_size - entry.offset) {
            return JCResult<Sarc>::err(make_error(
                JCErrorCode::malformed, source, pos + 4 + name_length,
                "SARC entry range [" + std::to_string(entry.offset) + "," +
                    std::to_string(static_cast<JCOffset>(entry.offset) + entry.size) +
                    ") is outside the container (" + std::to_string(container_size) + " bytes)"));
        }
        if (have_previous && entry.offset < previous_offset) {
            return JCResult<Sarc>::err(
                make_error(JCErrorCode::malformed, source, pos + 4 + name_length,
                           "SARC entry offsets are not monotonic (" + std::to_string(entry.offset) +
                               " after " + std::to_string(previous_offset) + ")"));
        }
        previous_offset = entry.offset;
        have_previous = true;

        sarc.entries_.push_back(std::move(entry));
        pos += record_size;
    }

    sarc.bytes_.assign(prefix.begin(), prefix.end());
    sarc.has_payload_ = has_payload;
    return JCResult<Sarc>::ok(std::move(sarc));
}

JCResult<Sarc> Sarc::parse(std::span<const std::uint8_t> bytes, std::string_view source) {
    return parse_impl(bytes, bytes.size(), true, source);
}

JCResult<Sarc> Sarc::parse_table(std::span<const std::uint8_t> prefix, JCOffset container_size,
                                 std::string_view source) {
    if (prefix.size() < kSarcHeaderSize) {
        return parse_impl(prefix, container_size, false, source);
    }
    const JCOffset expected =
        kSarcHeaderSize + static_cast<JCOffset>(read_le32(prefix.data() + 12));
    if (prefix.size() < expected) {
        return JCResult<Sarc>::err(
            make_error(JCErrorCode::malformed, source, 12,
                       "SARC entry table is truncated (" + std::to_string(prefix.size()) +
                           " bytes supplied, " + std::to_string(expected) + " expected)"));
    }
    return parse_impl(prefix.subspan(0, expected), container_size, false, source);
}

std::vector<std::size_t> Sarc::find(std::string_view name) const {
    const std::string wanted = sarc_normalise_name(name);
    std::vector<std::size_t> matches;
    for (const SarcEntry &entry : entries_) {
        const std::string normalised = sarc_normalise_name(entry.name);
        if (sarc_name_matches(normalised, wanted)) {
            matches.push_back(entry.index);
        }
    }
    return matches;
}

std::span<const std::uint8_t> Sarc::entry_data(std::size_t index) const noexcept {
    // Precondition: index < entries().size(); find() only returns validated
    // indices and callers check bounds before calling. Containers parsed
    // without their payload (parse_table) have no bytes to hand out.
    if (!has_payload_) {
        return {};
    }
    const SarcEntry &entry = entries_[index];
    return std::span<const std::uint8_t>(bytes_.data() + entry.offset, entry.size);
}

} // namespace just_godot
