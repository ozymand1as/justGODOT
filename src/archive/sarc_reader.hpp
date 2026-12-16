#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// SARC v4 container constants.
// Layout evidence: docs/decoding-reference.md section 1.2.
inline constexpr std::uint32_t kSarcVersionPrefix = 4;
inline constexpr std::size_t kSarcHeaderSize = 16;
inline constexpr std::size_t kSarcMagicOffset = 4;
inline constexpr std::size_t kSarcMaxNameLength = 4096;

// Fixed SARC header fields. `variant` is preserved exactly as shipped and is
// never interpreted by this reader.
struct SarcHeader {
    std::uint32_t variant = 0;
    std::uint32_t entry_table_size = 0;

    // Byte offset of the first payload byte: 16 + entry_table_size.
    JCOffset data_offset() const noexcept {
        return kSarcHeaderSize + static_cast<JCOffset>(entry_table_size);
    }
};

// One entry-table row. `offset` is absolute from the SARC container start and
// `size` is the payload length; [offset, offset + size) lies inside the
// container. `index` is the entry's position in entry order (0-based).
struct SarcEntry {
    std::string name;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
    std::size_t index = 0;
};

// Parsed SARC v4 container. Parsing validates the header, every entry name,
// monotonic offsets and in-container payload ranges; duplicate names are kept
// in entry order because lookups must retain them. Provenance is decoded
// shipped bytes for real containers and the same label for synthetic fixtures.
class Sarc {
public:
    // Parses one complete SARC container. `bytes` is the whole container
    // (container size == bytes.size()); `source` labels errors and error
    // offsets are byte offsets into `bytes`.
    // Errors (malformed): short container, wrong version prefix or magic,
    // entry table past the container, entry runs past the table, non-printable
    // or oversized names, offsets pointing into the header, payloads outside
    // the container and non-monotonic offsets.
    static JCResult<Sarc> parse(std::span<const std::uint8_t> bytes,
                                std::string_view source = "sarc");

    // Parses header + entry table only, validating every entry against
    // `container_size` (the full record size) without holding the payload.
    // `prefix` must be exactly 16 + entry_table_size bytes. Lookups and
    // entry enumeration work; entry_data() returns an empty span because the
    // payload bytes were not supplied. Same errors as parse().
    static JCResult<Sarc> parse_table(std::span<const std::uint8_t> prefix, JCOffset container_size,
                                      std::string_view source = "sarc");

    // True when `bytes` starts with a complete SARC v4 header prefix. Does not
    // validate entries; used to sniff record payloads cheaply.
    static bool has_sarc_prefix(std::span<const std::uint8_t> bytes) noexcept;

    const SarcHeader &header() const noexcept { return header_; }
    std::span<const SarcEntry> entries() const noexcept { return entries_; }

    // Case-insensitive lookup. '\' and '/' compare equal; a bare basename
    // matches full build paths. Returns matching entry indices in entry
    // order, so duplicates are retained. Empty when nothing matches.
    std::vector<std::size_t> find(std::string_view name) const;

    // Payload span of one entry. Precondition: index < entries().size();
    // the returned span is valid while the Sarc outlives the use.
    std::span<const std::uint8_t> entry_data(std::size_t index) const noexcept;

    // The full container bytes the Sarc was parsed from.
    std::span<const std::uint8_t> bytes() const noexcept { return bytes_; }

    // Provenance of the parsed container contents. Shipped containers are
    // decoded evidence; synthetic fixtures reuse the label for API uniformity.
    static JCProvenance provenance() noexcept { return JCProvenance::decoded; }

private:
    // Shared parser body used by parse() and parse_table().
    static JCResult<Sarc> parse_impl(std::span<const std::uint8_t> prefix, JCOffset container_size,
                                     bool has_payload, std::string_view source);

    SarcHeader header_{};
    std::vector<SarcEntry> entries_;
    std::vector<std::uint8_t> bytes_;
    bool has_payload_ = false;
};

// Normalises a SARC name for comparison: ASCII-lowercased with '\' mapped to
// '/'. Exported so callers can build their own indexes with identical rules.
std::string sarc_normalise_name(std::string_view name);

} // namespace just_godot
