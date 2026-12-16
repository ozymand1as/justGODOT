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

// ---------------------------------------------------------------------------
// `.lod` model-descriptor reader — PR4/M3.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete `.lod` entry as a byte span and returns immutable
// typed data; the world loader (a later layer) resolves each listed mesh by
// basename through jc_archive.
//
// Format evidence: docs/decoding-reference.md section 2.3 (`.lod` and LOD
// selection). Repository layout: docs/implementation-plan.md section 3.2
// (assets/lod_reader), section 5.2 (world scenes and batching), section 10
// (byte tests plus the optional corpus) and milestone M3.
//
// Conventions:
// - A `.lod` entry is plain text: one `.rbm` path or a "-" placeholder per
//   line. LF and CRLF line endings are both accepted, and trailing NUL bytes
//   are padding (counted, not content). A NUL or a non-printable byte inside
//   the text is a structural error, not padding.
// - An optional single final line may be a float (shipped values are 1.0 and
//   0.2). Its screen-pixel threshold meaning is UNKNOWN (docs section 2.3:
//   runtime thresholds are computed, not read from that float), so it is
//   preserved raw in LodFile::trailing_value and never interpreted.
// - The reader is pure parsing: it does not resolve paths, open the archive or
//   touch the filesystem. jc_lod_basename() and jc_lod_resolved_levels() are
//   dependency-free helpers for the jc_archive integration and are testable
//   without any assets.
// - Caps bound every allocation before content is inspected (4096 levels,
//   512-byte paths). The format has no recursion.
// - Successful parses carry JCProvenance::decoded (docs section 1.3).
// ---------------------------------------------------------------------------

// One level of a `.lod` descriptor: a `.rbm` mesh path or a "-" placeholder.
// Levels keep the order listed in the file (shipped descriptors are ordered
// highest detail first). The path text is preserved exactly as listed; the
// reader never rewrites, lowercases or resolves it.
struct LodLevel {
    bool placeholder = false; // true when the line was exactly "-"
    std::string reference;    // `.rbm` path as listed; empty when placeholder
    JCOffset offset = 0;      // byte offset of the line text within the entry
};

// A parsed `.lod` descriptor (docs/decoding-reference.md section 2.3).
struct LodFile {
    // Ordered mesh/placeholder levels. Empty for an entry that lists no level
    // (empty, padding-only, or float-only content); that is a valid parse, the
    // world loader decides whether zero levels is usable.
    std::vector<LodLevel> levels;
    // The optional final float, preserved exactly as parsed. Shipped values
    // are 1.0 and 0.2; the threshold meaning is unknown, so this stays raw
    // (docs section 2.3, implementation-plan section 5.2).
    std::optional<float> trailing_value;
    JCOffset trailing_value_offset = 0; // byte offset of the float line, when present
    std::size_t padding_bytes = 0;      // trailing NUL padding count
    // Shipped-format bytes decoded losslessly: JCProvenance::decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete `.lod` entry.
// Inputs: bytes = the full entry (text lines, LF or CRLF, optional trailing NUL
// padding); source = label carried on errors.
// Outputs: JCResult<LodFile> with the ordered levels, the optional preserved
// trailing float, the NUL padding count and JCProvenance::decoded.
// Errors (malformed): a NUL byte inside the text, a non-printable byte other
// than CR/LF, an implausibly long path (> 512 bytes), more than 4096 levels,
// or a numeric line that is not the final line. An empty, padding-only or
// float-only entry is a successful parse with zero levels, not an error.
// Provenance: decoded.
JCResult<LodFile> jc_parse_lod(std::span<const std::uint8_t> bytes,
                               std::string_view source = "lod");

// Returns the basename of a listed mesh path: the text after the last '\' or
// '/'. The jc_archive integration resolves each level by this basename
// (docs section 2.3); backslashes and forward slashes are both separators.
// Pure: no allocation, no archive access.
std::string_view jc_lod_basename(std::string_view path) noexcept;

// Resolves the listed levels through `lookup_mesh`, which is called with each
// level's basename (jc_lod_basename of the reference) and returns true when the
// mesh exists in the archive. Returns the indices (into LodFile::levels) of the
// levels whose mesh resolves, in file order; placeholder levels are never
// resolved and are skipped. The first returned index is the synchronous base
// mesh (docs section 2.3). Pure and testable: callers pass a lambda over any
// store; nothing here touches jc_archive.
template <typename LookupMesh>
std::vector<std::size_t> jc_lod_resolved_levels(const LodFile &file, LookupMesh lookup_mesh) {
    std::vector<std::size_t> resolved;
    for (std::size_t i = 0; i < file.levels.size(); ++i) {
        const LodLevel &level = file.levels[i];
        if (level.placeholder)
            continue;
        if (lookup_mesh(jc_lod_basename(level.reference)))
            resolved.push_back(i);
    }
    return resolved;
}

} // namespace just_godot
