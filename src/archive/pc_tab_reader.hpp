#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// Shipped PC archive table and concatenated ARC stream constants.
// Layout evidence: docs/decoding-reference.md section 1.1.
inline constexpr std::uint32_t kPcTabVersion = 3;
inline constexpr std::uint32_t kPcTabPageSize = 0x800;
inline constexpr std::uint32_t kPcTabArchiveCount = 5;
inline constexpr std::size_t kPcTabHeaderSize = 12;
inline constexpr std::size_t kPcTabRecordSize = 12;

struct PcTabHeader {
    std::uint32_t version = 0;
    std::uint32_t page_size = 0;
    std::uint32_t archive_count = 0;
};

struct PcTabRecord {
    std::uint32_t id = 0;
    std::uint32_t page = 0;
    std::uint32_t size = 0;

    // Byte offset in the concatenated pc*.arc stream:
    // uint64(page) * page_size.
    JCOffset virtual_offset(std::uint32_t page_size) const noexcept;
};

// Physical byte range of one record inside a single pc*.arc file.
// This is the record's source provenance: archive index/name and file range.
struct ArchiveSourceRange {
    std::uint32_t archive_index = 0;
    std::string archive_name;
    JCOffset file_offset = 0;
    JCOffset size = 0;
    JCOffset virtual_offset = 0;

    JCOffset file_end() const noexcept { return file_offset + size; }

    // Archive bytes are shipped decoded evidence; synthetic fixtures label
    // the same value for API uniformity.
    JCProvenance provenance() const noexcept { return JCProvenance::decoded; }

    // Human-readable source range, e.g. "pc1.arc@0x0+0x100".
    std::string describe() const;
};

// Parsed pc.tab image. Records stay sorted by strictly increasing opaque id.
class PcTab {
public:
    // Parses a complete pc.tab image. `source` labels parse errors; error
    // offsets are byte offsets into `bytes`.
    // Rejects malformed header values, truncated/trailing record bytes,
    // duplicate or unsorted IDs, and zero-size records.
    static JCResult<PcTab> parse(std::span<const std::uint8_t> bytes,
                                 std::string_view source = "pc.tab");

    const PcTabHeader &header() const noexcept { return header_; }
    std::span<const PcTabRecord> records() const noexcept { return records_; }

    // Binary search by opaque ID. Returns nullopt when the ID is absent.
    std::optional<PcTabRecord> find_record(std::uint32_t id) const noexcept;

    // Maps a record into the concatenated pc*.arc stream using the actual
    // on-disk sizes of pc0.arc..pcN-1.arc in order. `source_offset` labels the
    // record's byte offset in the pc.tab image for structured errors.
    // Rejects zero sizes, out-of-stream records and ARC-boundary crossings.
    JCResult<ArchiveSourceRange> map_record(const PcTabRecord &record,
                                            std::span<const std::uint64_t> archive_sizes,
                                            std::string_view source = "pc.tab",
                                            JCOffset source_offset = 0) const;

private:
    PcTabHeader header_{};
    std::vector<PcTabRecord> records_;
};

// Pure concatenated-stream mapping. `archive_sizes` holds actual file sizes of
// pc0.arc, pc1.arc, ... in order. Never uses offset >> 30.
// On failure errors name `source` at `source_offset` and explain why.
JCResult<ArchiveSourceRange> map_pc_tab_record(const PcTabRecord &record, std::uint32_t page_size,
                                               std::span<const std::uint64_t> archive_sizes,
                                               std::string_view source = "pc.tab",
                                               JCOffset source_offset = 0);

} // namespace just_godot
