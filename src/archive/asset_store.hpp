#pragma once

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace just_godot {

// Thin handle for one archive asset: a pc.tab record id plus an optional
// SARC entry name. An empty `entry_name` addresses the whole record payload;
// a non-empty name addresses the first matching SARC entry inside it.
struct AssetHandle {
    std::uint32_t record_id = 0;
    std::string entry_name;

    // True when the handle addresses a full record rather than one entry.
    bool is_record() const noexcept { return entry_name.empty(); }
};

// Minimal read-only store over an ArchiveReader. It adds nothing to the
// decoding rules; it only binds stable handles (record id + entry name) to
// bounded reads and exposes their source provenance. Safe for concurrent
// reads because every load goes through ArchiveReader's positional reads.
class AssetStore {
public:
    // Takes ownership of a prepared reader. The store never mutates it.
    explicit AssetStore(std::shared_ptr<const ArchiveReader> reader);

    const ArchiveReader &reader() const noexcept { return *reader_; }

    // Resolves a handle to its physical source range: the record's range in
    // the concatenated pc*.arc stream for whole-record handles, unchanged for
    // entry handles (the entry lies inside the record range).
    // Errors (out_of_range): unknown record id or unreadable mapping.
    JCResult<ArchiveSourceRange> locate(const AssetHandle &handle) const;

    // Loads the raw bytes addressed by `handle` with one bounded read.
    // Provenance of the returned bytes is decoded shipped content.
    // Errors (out_of_range/io/malformed): unknown record, missing entry or
    // a malformed SARC container.
    JCResult<std::vector<std::uint8_t>> load(const AssetHandle &handle) const;

private:
    std::shared_ptr<const ArchiveReader> reader_;
};

} // namespace just_godot
