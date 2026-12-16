#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// `.blo` world-instance reader and `.cgd` placement reader — PR4/M3.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. Each parser
// consumes one complete entry as a byte span and returns immutable typed data;
// the world loader (a later layer) resolves `.lod` references through
// jc_archive and transposes transforms into column-major host matrices.
//
// Format evidence: docs/decoding-reference.md section 2.5 (`.blo` scene
// records and `.cgd` placements), section 1.3 (Raw Property variants used by
// the damageable scan) and the matrix warning in section 1.3. Repository
// layout: docs/implementation-plan.md section 3.2 (assets/blo_reader), section
// 5.2 (world scenes and batching), section 10 (byte tests plus the optional
// corpus) and milestone M3.
//
// Conventions:
// - All integers and floats are little-endian; every read goes through
//   explicit LE helpers, so the host byte order is never assumed.
// - The 3x3 basis is stored row-major exactly as the file stores it
//   (world = basis * local + translation). The reader applies no axis
//   conversion, no transpose and no unit rescale; transposing into
//   column-major host matrices is the world loader's job (docs section 2.5,
//   implementation-plan section 5.2). Negative determinants are preserved.
// - Record discovery uses the transform marker (b1 ef ca 0a 08) plus a
//   recognised header. A marker whose preceding bytes are not a recognised
//   header is an unclassified marker: it is preserved as a raw range and
//   excluded from records by default, never fabricated into an instance.
// - Flags, the full tagged-tree grammar and parent/child composition remain
//   UNDECODED (docs section 2.5, open question 6): flags are preserved raw,
//   nested records are reported with their own transform but are never
//   composed with their parent, and the property tree is preserved as raw
//   bytes rather than coerced into a guessed enum.
// - Caps bound every allocation before stream bytes are inspected (records,
//   strings, damageable arrays). The format has no recursion.
// - Successful parses carry JCProvenance::decoded (docs section 1.3).
// ---------------------------------------------------------------------------

// One `.blo` record transform: a row-major 3x3 basis (rotation * scale) plus a
// translation. world = basis * local + translation. The basis rows are stored
// exactly as shipped; the world loader transposes the 3x3 into column-major
// host matrices (docs section 2.5).
struct BloTransform {
    std::array<float, 9> basis{}; // row-major: basis[row * 3 + col]
    std::array<float, 3> translation{};
};

// How a `.blo` transform block was recognised (docs section 2.5).
enum class BloRecordKind : std::uint8_t {
    TopLevel,     // 01 04 00 01 00 <u32 instance_id> 01 05 00 <u16 flags> <marker>
    Nested,       // child/attached record; omits the instance-id header
    Unclassified, // transform marker with no recognised header; excluded by default
};

// Returns the stable lowercase name of a record kind ("top-level", ...).
const char *jc_blo_record_kind_name(BloRecordKind kind) noexcept;

// Retained `CDamageableObject` fields of one `.blo` record (docs section 2.5).
// Present only when the record's class variant (0xef911d14) decodes to the
// string "CDamageableObject"; every other record keeps an empty optional. The
// fields are gathered by a flat `<u32 id><u8 variant type><payload>` walk that
// starts at the transform marker; a malformed sequence abandons this optional
// retention without failing the surrounding scene parse.
struct BloDamageable {
    std::string class_name;                 // always "CDamageableObject" when present
    std::string display_name;               // 0xb8fbd88e
    std::string lod_reference;              // intact `.lod`, 0xea402acf
    std::string destroyed_lod_reference;    // 0xd221db60; empty when absent
    std::vector<std::string> death_tokens;  // 0x0de66400, split on space/tab/CR/LF
    std::vector<std::string> enable_tokens; // 0xb701bfea, split on space/tab/CR/LF
    std::int32_t health = 0;                // 0x8c15bd26; mirrored-health fallback 0xfdd85bfa
    bool health_decoded = false;
};

// One recognised `.blo` record: decoded transform, `.lod`/`.pfx` references,
// optional damageable retention and the preserved raw property tree.
struct BloRecord {
    BloRecordKind kind = BloRecordKind::TopLevel;
    JCOffset record_offset = 0; // start of the record header (marker header base)
    JCOffset marker_offset = 0; // start of the 5-byte transform marker
    JCOffset span_end = 0;      // end of this record's span (next record or EOF)
    // Top-level instance id / hash. Zero for nested and unclassified records,
    // which omit the instance-id header (docs section 2.5).
    std::uint32_t instance_id = 0;
    // u16 flags preserved exactly as stored; their meaning is UNDECODED.
    std::uint16_t flags = 0;
    BloTransform transform{};
    // `.lod` model-descriptor references found in this record's own span, in
    // file order and de-duplicated; full build paths are preserved (docs
    // section 2.5: `.blo` references `.lod`, not `.rbm`).
    std::vector<std::string> lod_references;
    // `.pfx` effect/particle attachments in the same span, separately.
    std::vector<std::string> effect_references;
    // `CDamageableObject` retention; empty for every non-damageable record.
    std::optional<BloDamageable> damageable;
    // Raw property-tree bytes from just after the transform (marker + 53) to
    // the end of the record's span, preserved losslessly. The tagged-tree
    // grammar is undecoded, so this stays raw rather than coerced.
    std::vector<std::uint8_t> property;
};

// A preserved unclassified transform marker. These are excluded from
// BloFile::records by default (docs section 2.5: unclassified markers stay
// excluded); the range is kept so the world loader can report or re-scan them.
struct BloUnclassifiedMarker {
    JCOffset record_offset = 0; // base of the unrecognised header block
    JCOffset marker_offset = 0; // start of the 5-byte transform marker
};

// A parsed `.blo` instance container (docs section 2.5).
struct BloFile {
    std::uint32_t header_hash = 0; // u32 at file +0x05
    // Recognised records (top-level and nested), in file order. Nested records
    // share their parent's coordinate space; composition is NOT applied.
    std::vector<BloRecord> records;
    // Unclassified transform markers, preserved raw and excluded from records.
    std::vector<BloUnclassifiedMarker> unclassified;
    std::size_t top_level_count = 0;
    std::size_t nested_count = 0;
    std::size_t unclassified_count = 0;
    // Shipped-format bytes decoded losslessly: JCProvenance::decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Options for jc_parse_blo.
struct BloParseOptions {
    // Include unclassified transform markers as records (kind Unclassified).
    // Default false: unclassified markers stay excluded from records and are
    // only preserved in BloFile::unclassified, so nothing is fabricated.
    bool include_unclassified = false;
};

// Parses one complete `.blo` instance container.
// Inputs: bytes = the full entry (file header, then transform-marker records);
// source = label carried on errors; options gate unclassified inclusion.
// Outputs: JCResult<BloFile> with the header hash, the recognised records
// (top-level plus nested, each with basis/translation, `.lod`/`.pfx`
// references, optional damageable retention and a raw property tree), the
// preserved unclassified markers and JCProvenance::decoded.
// Errors (malformed): input shorter than the 9-byte file header, a file header
// that is not 01 04 00 01 00, no recognised record, an implausible record
// count, a truncated or non-finite transform, or an invalid record span.
// Provenance: decoded.
JCResult<BloFile> jc_parse_blo(std::span<const std::uint8_t> bytes, std::string_view source = "blo",
                               const BloParseOptions &options = {});

// ---------------------------------------------------------------------------
// `.cgd` placement reader (docs section 2.5). Folded into blo_reader rather
// than a separate cgd_reader because `.cgd` is a small placement/procedural
// descriptor that shares the `.lod`-reference and row-major-transform concepts
// with `.blo`; it is not terrain and not the primary instance container.
//
//   +0x00 u32 0x83030314
//   +0x04 u32 variant (1 or 2)
//   +0x08 u32 transform_count
//   +0x0c u32 lod_count
//   +0x10 .. +0x43 remaining header fields (preserved raw)
//   +0x44 f32[16] transforms[transform_count]  (row vectors; translation 12..14)
//   then  u16 lod_indices[transform_count]
//   tail  graph data and NUL-terminated `.lod` strings (preserved raw + scanned)
// ---------------------------------------------------------------------------

// One `.cgd` transform: a 4x4 row-vector matrix. The translation is floats
// 12..14 (docs section 2.5); the basis rows are preserved exactly as stored.
struct CgdTransform {
    std::array<float, 16> matrix{};
};

// A parsed `.cgd` placement descriptor (docs section 2.5).
struct CgdFile {
    std::uint32_t variant = 0; // u32 at +0x04 (shipped: 1 or 2)
    std::uint32_t transform_count = 0;
    std::uint32_t lod_count = 0;
    // Raw bytes of the under-specified "+0x10..0x43 remaining header fields",
    // preserved losslessly rather than guessed.
    std::vector<std::uint8_t> header_remaining;
    std::vector<CgdTransform> transforms;
    std::vector<std::uint16_t> lod_indices; // u16 per transform
    // NUL-terminated `.lod` strings found in the tail, in order.
    std::vector<std::string> lod_strings;
    // Raw tail bytes (graph data + `.lod` strings), preserved losslessly.
    std::vector<std::uint8_t> tail;
    // Shipped-format bytes decoded losslessly: JCProvenance::decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete `.cgd` placement descriptor.
// Inputs: bytes = the full entry; source = label carried on errors.
// Outputs: JCResult<CgdFile> with the variant, counts, transforms, lod
// indices, tail `.lod` strings, the preserved raw header/tail and
// JCProvenance::decoded.
// Errors (malformed): input shorter than the 0x44-byte header, a magic that is
// not 0x83030314, an implausible variant/transform_count/lod_count, a truncated
// transform or lod-index table, or a non-finite transform value.
// Provenance: decoded.
JCResult<CgdFile> jc_parse_cgd(std::span<const std::uint8_t> bytes,
                               std::string_view source = "cgd");

} // namespace just_godot
