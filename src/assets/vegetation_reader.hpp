#pragma once

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Vegetation table reader (docs/playability-plan.md W2.6;
// docs/decoding-reference.md section 5.8; jcause N9.40/N9.42/N10.57).
//
// The shipped vegetation configuration is three TEXT Raw Property documents:
//
//   Settings/VegetationTypes.bin  record 2682598212: 30 `tree_N` objects,
//       each naming a `.lod` mesh plus radius, bush count, collision flag and
//       a TreePoint.dds point-sprite rectangle;
//   Settings/VegetationSet.bin    record 3536833988: 7 `set_N` objects with
//       weighted tree/bush type rows, grass type rows, maxslope, minheight and
//       far_tree_layer;
//   Settings/GrassTypes.bin       record 464922934: 10 `grass_N` objects with
//       an atlas rectangle, width/height, scale range, spread and sway.
//
// pc.tab carries no record names, so the record ids above are the canonical
// selectors (the same ids the jcause remaster resolves). When a pinned id is
// absent this loader scans the pc.tab records in a bounded size window for the
// document's root tag and keeps the most complete copy (most objects, then
// lowest record id) - a deterministic NATIVE selection rule over shipped
// bytes, never a fabricated table.
//
// Document grammar (the text form of the Raw Property family): the root is
// `<object name="vegetation_types|vegetation_set|grass_types">` wrapping
// `<object name="tree_N|set_N|grass_N">` children, each holding
// `<value name="..." type="int|float|string">text</value>` properties.
// `<!-- ... -->` comments may appear anywhere between tags. This parser
// blanks comments while scanning (recorded offsets stay input byte offsets).
//
// Retention and provenance discipline:
// - Every authored property of a tree_N/set_N/grass_N record is retained in
//   document order with its authored name, type attribute, trimmed text, byte
//   offset and decode state. Root-level scalar settings (depth 1) are not
//   record fields and are ignored, never invented into the schema. Unknown
//   names are never dropped; a duplicate keeps both copies (the typed member
//   takes the first); a known name that does not decode is `invalid`, never
//   silently defaulted.
// - Typed members are the decoded view of authored columns. Their defaults are
//   loader defaults for an absent column, not shipped values: `has(name)`
//   separates an absent column from an authored default.
// - The XML fields are DECODED. Their application (set selection, density,
//   slope rule, scale/yaw draws) is NATIVE placement, labelled in
//   extension/vegetation_plan.hpp. A native rule is never promoted to decoded.
// - Nothing here writes, caches or commits an asset; the shipped install is
//   read-only.
//
// Canonical hash: FNV-1a 64 over the records in document order and every
// property in document order (typed fields and authored text included), so
// repeated parses of the same bytes are identical.
// ---------------------------------------------------------------------------

// Top-level record ids (docs section 5.8; the jcause record selectors).
inline constexpr std::uint32_t kVegetationTypesRecordId = 2682598212u;
inline constexpr std::uint32_t kVegetationSetRecordId = 3536833988u;
inline constexpr std::uint32_t kGrassTypesRecordId = 464922934u;
// The 1024^2 DXT1 land-cover map (aligns with the 512^2 x 64 m heightfield).
inline constexpr std::uint32_t kVegetationLandCoverRecordId = 3239023034u;
// The 1024^2 DXT5 TreePoint point-sprite atlas (shared category icons, not
// per-type silhouettes - docs section 5.8).
inline constexpr std::uint32_t kVegetationTreePointRecordId = 1557427879u;
// The grass atlas: the engine names it Landscape\grasses.dds, the archive
// stores the 256^2 DXT5 sheet as grass.dds (the jcause loader resolves the
// same base name).
inline constexpr std::string_view kGrassAtlasEntryName = "grass.dds";
inline constexpr std::string_view kGrassAtlasEngineName = "Landscape\\grasses.dds";

// Parser caps, enforced with structured errors while parsing.
inline constexpr std::size_t kJcVegetationMaxObjects = 4096;
inline constexpr std::size_t kJcVegetationMaxProperties = 4096;
inline constexpr std::size_t kJcVegetationMaxNameLength = 256;
inline constexpr std::size_t kJcVegetationMaxTextLength = 4096;
// The pc.tab scan window for the root-tag fallback (same bounded shape as the
// weapon table loader).
inline constexpr std::uint64_t kJcVegetationScanMinBytes = 32;
inline constexpr std::uint64_t kJcVegetationScanMaxBytes = 400000;

// What the typed decode did with one authored property.
enum class JcVegetationPropertyState : std::uint8_t {
    decoded,   // a typed record member decoded from this property
    duplicate, // a later copy of an already decoded property name
    unknown,   // the authored name is not part of the typed schema
    invalid,   // a known name whose type/text does not decode
};

// Stable lowercase name ("decoded", "duplicate", "unknown", "invalid").
const char *jc_vegetation_property_state_name(JcVegetationPropertyState state) noexcept;

// One authored `<value>` property, retained exactly as shipped.
struct JcVegetationProperty {
    // Position in its owning object's document order (0-based).
    std::uint32_t index = 0;
    // Authored property name and type attribute, verbatim.
    std::string name;
    std::string type;
    // Trimmed text payload, verbatim otherwise.
    std::string text;
    // Byte offset of the opening `<value` tag in the parsed input.
    JCOffset offset = 0;
    // Shipped bytes are decoded evidence for every retained property.
    JCProvenance provenance = JCProvenance::decoded;
    JcVegetationPropertyState state = JcVegetationPropertyState::unknown;
};

// One decoded `tree_N` record.
struct JcVegetationTypeRecord {
    std::string object_name;    // authored object name, e.g. "tree_3"
    std::string name;           // name (internal, e.g. "jungle_tree_5")
    std::string lod;            // lodfile: Vegetation\jungle_tree_5.lod
    float radius = 1.0f;        // radius (loader default when absent)
    int bushcount = 0;          // bushcount
    bool has_collision = false; // has_collision (int, non-zero = true)
    // pointspriteu0/v0/u1/v1: the TreePoint.dds rectangle (shared category
    // icon, docs section 5.8 - never a per-type silhouette).
    std::array<float, 4> point_sprite{0.0f, 0.0f, 0.0f, 0.0f};
    // Every authored property in document order (recognised or not).
    std::vector<JcVegetationProperty> properties;

    // First authored property with `name`, or nullptr (duplicates keep the
    // first, reference map semantics). Pure.
    const JcVegetationProperty *find(std::string_view name) const noexcept;
    bool has(std::string_view name) const noexcept;
};

// One decoded `set_N` record.
struct JcVegetationSetRecord {
    std::string name; // authored object name, e.g. "set_1"
    // Weighted rows: (probability, tree/bush type name) and (probability,
    // grass type index). Rows keep document order.
    std::vector<std::pair<float, std::string>> trees;
    std::vector<std::pair<float, std::string>> bushes;
    std::vector<std::pair<float, int>> grasses;
    float max_slope = 0.70710678f; // maxslope (loader default when absent)
    float min_height = 0.0f;       // minheight
    int far_tree_layer = 0;        // far_tree_layer (meaning not decoded)
    // Authored counts, retained for cross-checking the rows.
    int tree_type_count = 0;
    int bush_type_count = 0;
    std::vector<JcVegetationProperty> properties;

    const JcVegetationProperty *find(std::string_view name) const noexcept;
    bool has(std::string_view name) const noexcept;
};

// One decoded `grass_N` record.
struct JcGrassTypeRecord {
    std::string object_name; // authored object name, e.g. "grass_2"
    // The grass atlas rectangle (u0, v0, u1, v1) in tex_rect_x1/y1/x2/y2.
    std::array<float, 4> rect{0.0f, 0.0f, 1.0f, 1.0f};
    float width = 1.0f;       // width
    float height = 1.0f;      // height
    float scale_begin = 1.0f; // scale_range_begin
    float scale_end = 1.0f;   // scale_range_end
    float spread = 0.0f;      // spread_factor
    float sway = 0.0f;        // sway_factor
    std::vector<JcVegetationProperty> properties;

    const JcVegetationProperty *find(std::string_view name) const noexcept;
    bool has(std::string_view name) const noexcept;
};

// One parsed vegetation configuration: the three sections plus provenance.
struct JcVegetationTable {
    std::vector<JcVegetationTypeRecord> types;
    std::vector<JcVegetationSetRecord> sets;
    std::vector<JcGrassTypeRecord> grass_types;
    // Caller-supplied source label of the parsed payload(s).
    std::string source;
    // Set by jc_load_vegetation_table: pc.tab record ids of the selected
    // copies (0 when that section came from an explicit parse call).
    std::uint32_t types_record = 0;
    std::uint32_t sets_record = 0;
    std::uint32_t grass_record = 0;
    // Property census over every retained property.
    std::size_t property_count = 0;
    std::size_t unknown_property_count = 0;
    std::size_t invalid_property_count = 0;

    // Index of the type named `name` (case-sensitive authored name), or
    // types.size() when absent.
    std::size_t find_type(std::string_view name) const noexcept;
    // The set named `name` ("set_1"), or nullptr.
    const JcVegetationSetRecord *find_set(std::string_view name) const noexcept;

    // FNV-1a 64 over the canonical record/property order (see the file
    // comment). Deterministic for the same bytes.
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one complete `vegetation_types` document. The returned table carries
// only `types` (and the property census); merge sections with the loader or
// keep them separate.
// Errors (malformed): empty input, a missing/mismatched root, an unterminated
// comment/tag/value, trailing garbage, a record without a decodable name or
// lodfile, a numeric field that does not decode, and the caps above.
JCResult<JcVegetationTable>
jc_parse_vegetation_types(std::span<const std::uint8_t> bytes,
                          std::string_view source = "VegetationTypes.bin");

// Parses one complete `vegetation_set` document. A set row count smaller than
// its authored treetypecount/bushtypecount is malformed (the jcause rule).
JCResult<JcVegetationTable> jc_parse_vegetation_sets(std::span<const std::uint8_t> bytes,
                                                     std::string_view source = "VegetationSet.bin");

// Parses one complete `grass_types` document. A grass record with a
// non-positive width/height or a non-increasing rectangle is malformed.
JCResult<JcVegetationTable> jc_parse_grass_types(std::span<const std::uint8_t> bytes,
                                                 std::string_view source = "GrassTypes.bin");

// Resolves and parses all three documents through the ArchiveReader: pinned
// record ids first, then the bounded root-tag scan. Sets the *_record ids and
// the merged source label. Errors when a document cannot be found or parsed.
// Reads payloads only; nothing is written or cached.
JCResult<JcVegetationTable> jc_load_vegetation_table(const ArchiveReader &archive,
                                                     std::string_view source = "pc.tab");

// Deterministic one-line-per-record census plus a summary line (diagnostics;
// no wall clock, no locale-dependent formatting).
std::string jc_dump_vegetation_table(const JcVegetationTable &table);

} // namespace just_godot
