#pragma once

#include "archive/pc_tab_reader.hpp"
#include "archive/sarc_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// One SARC entry found inside one pc.tab record. `record_index` is the
// record's position in the pc.tab record order and `entry_index` the entry's
// position inside its container; lookups return matches in (record, entry)
// order so duplicates keep a stable sequence.
struct SarcMatch {
    std::size_t record_index = 0;
    PcTabRecord record{};
    std::size_t entry_index = 0;
    std::string name;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;

    // Source provenance of the match: pc.tab record id plus the physical
    // range inside the concatenated pc*.arc stream.
    JCProvenance provenance() const noexcept { return JCProvenance::decoded; }
};

// Combined read-only archive layer: pc.tab record lookup by opaque id,
// cumulative pc*.arc virtual->file mapping and bounded pread payload reads,
// plus SARC v4 entry lookup inside record payloads.
//
// Construction is deterministic: archives are discovered sorted by numeric
// index (pc0.arc, pc1.arc, ...). All read methods are const and use positional
// reads (pread / overlapped ReadFile), never a shared cursor, so one
// ArchiveReader is safe for concurrent reads from multiple threads. Payload
// reads are bounded by the record size; the multi-gigabyte stream is never
// read or mapped whole.
class ArchiveReader {
public:
    // Opens `directory`, which must contain `pc.tab` and pc0.arc ..
    // pc<archive_count-1>.arc exactly as named in the pc.tab header.
    // Errors (io/malformed): missing or unopenable files, an unexpected
    // archive count or index gap, and a pc.tab that fails to parse.
    static JCResult<ArchiveReader> open_directory(const std::filesystem::path &directory);

    // Builds a reader from in-memory bytes for tests and fixtures:
    // `pc_tab_bytes` is a complete pc.tab image and `archives` holds the
    // complete pc0.arc..pcN-1.arc images in order. Same validation and same
    // semantics as open_directory(); provenance stays decoded.
    static JCResult<ArchiveReader>
    open_from_memory(std::span<const std::uint8_t> pc_tab_bytes,
                     std::vector<std::vector<std::uint8_t>> archives);

    ArchiveReader() = default;
    ArchiveReader(ArchiveReader &&other) noexcept;
    ArchiveReader &operator=(ArchiveReader &&other) noexcept;
    ~ArchiveReader();

    ArchiveReader(const ArchiveReader &) = delete;
    ArchiveReader &operator=(const ArchiveReader &) = delete;

    // The parsed pc.tab table (sorted, validated records).
    const PcTab &table() const noexcept;

    // Actual on-disk sizes of pc0.arc..pcN-1.arc, in stream order.
    std::span<const std::uint64_t> archive_sizes() const noexcept;

    // Physical file names in stream order, e.g. {"pc0.arc", ...}.
    std::span<const std::string> archive_names() const noexcept;

    // Binary search for one record by opaque id; nullopt when absent.
    std::optional<PcTabRecord> find_record(std::uint32_t id) const noexcept;

    // Maps a record into the concatenated pc*.arc stream: archive index,
    // file name, file offset and size. Rejects out-of-stream ranges and
    // records crossing an ARC boundary. Errors name the pc.tab source and
    // the record's byte offset in the table.
    JCResult<ArchiveSourceRange> map_record(const PcTabRecord &record) const;

    // Bounded read of one record's complete payload from its ARC file.
    // The buffer is exactly record.size bytes; nothing else is read.
    JCResult<std::vector<std::uint8_t>> read_payload(const PcTabRecord &record) const;

    // Reads one record's payload and parses it as a SARC v4 container.
    // Errors when the record is missing, unreadable or not a SARC.
    JCResult<Sarc> read_sarc(const PcTabRecord &record) const;

    // Entry list of a SARC record in entry order (names, offsets, sizes).
    JCResult<std::vector<SarcEntry>> list_sarc(const PcTabRecord &record) const;

    // True when the record payload starts with a SARC v4 header prefix.
    // Reads only the 16-byte header; entries are not validated.
    JCResult<bool> is_sarc_record(const PcTabRecord &record) const;

    // Case-insensitive SARC lookup across every record: '\' equals '/',
    // bare basenames match full build paths. Matches keep pc.tab record
    // order, then entry order, so duplicate names appear once per hit.
    std::vector<SarcMatch> find_entries(std::string_view name) const;

    // Reads the payload of the first entry of `record` whose name matches
    // `name` under the same rules. Errors when the record is not a SARC or
    // no entry matches.
    JCResult<std::vector<std::uint8_t>> read_entry(const PcTabRecord &record,
                                                   std::string_view name) const;

    // Bounded read of one named SARC entry WITHOUT reading the record's full
    // payload: resolves the record's entry table (SARC header + entry table
    // only — the same bounded path find_entries uses) and reads exactly the
    // first matching entry's byte range at its position in the ARC stream.
    // Same match rules as find_entries/read_entry ('\'' equals '/', bare
    // basenames match full build paths, case-insensitive, first match wins).
    // Errors: io/malformed from the table read, out_of_range when no entry
    // matches, io when the range read fails. Additive (W1.4): the world
    // loader needs single-entry reads over large SARC records.
    JCResult<std::vector<std::uint8_t>> read_entry_bounded(const PcTabRecord &record,
                                                           std::string_view name) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    // Reads only the SARC header + entry table of `record` (never the
    // payload) and validates entries against the full record size. Used by
    // lookups and enumeration; entry payloads still require read_payload.
    JCResult<Sarc> read_sarc_table(const PcTabRecord &record) const;
};

} // namespace just_godot
