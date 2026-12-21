#pragma once

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// W2.7 particle assets (docs/playability-plan.md W2.7;
// docs/decoding-reference.md section 5.9).
//
// Two shipped families are read here, both pure data (no Godot, no wall clock):
//
// 1. `particles.bl` - a binary Raw Property file (the same tree format as
//    `.bl`/`.blo`, parsed by raw_property_reader) holding the CParticleResource
//    catalog. Each resource node carries four hashed variants under the
//    wrapper id 0x59427258:
//      0x1f8fa9f6 string  effect name (`FireMedium_Static.xml`, ...)
//      0xef911d14 string  editor class (`CParticleResource`)
//      0x6b7d9fdd string  resource class (`CParticleResource1`)
//      0x525a07d4 int     authored index (0 on every shipped resource)
//
// 2. The per-effect payload documents - XML-style property text records in
//    pc.tab (`<value name="..." type="...">text</value>` /
//    `<object name="...">...</object>` sequences, no root wrapper). They are
//    joined to the catalog by the loose top-level display name
//    (-1191454578, case-insensitive stem equality): 254/269 shipped
//    resources match; the reference parser counted 25 named sub-effect
//    documents and 15 resources with no shipped document (section 5.9;
//    record-id/hash/order joins are negative). The lenient numeric-root sniff
//    in jc_load_particle_documents accepts every numeric-root document, so the
//    sub-effect count is reported per install rather than pinned.
//
// The semantic field ids are global property ids, not per-class names. Only
// ids with direct shipped evidence are exposed as semantics (section 5.9);
// every other id/value pair stays raw. The atlas identities are a
// runtime/content join (the particle DDS payloads are unnamed records), not a
// name-table join.
// ---------------------------------------------------------------------------

// Global particle document field ids with shipped evidence (section 5.9).
inline constexpr std::int32_t kJcParticleFieldClass = -275702508;
inline constexpr std::int32_t kJcParticleFieldDisplayName = -1191454578;
inline constexpr std::int32_t kJcParticleFieldTexture = 188828019;
inline constexpr std::int32_t kJcParticleFieldModuleStart = 1465916588;
inline constexpr std::int32_t kJcParticleFieldModuleEnd = -1446761661;
inline constexpr std::int32_t kJcParticleFieldVisualSize = -565564544;
inline constexpr std::int32_t kJcParticleFieldVisualOpacity = -910399534;
inline constexpr std::int32_t kJcParticleFieldPhysicalDamping = -1990883246;
inline constexpr std::int32_t kJcParticleFieldForceLateralA = -101868080;
inline constexpr std::int32_t kJcParticleFieldForceVertical = 1592028711;
inline constexpr std::int32_t kJcParticleFieldForceLateralB = 1877064190;
inline constexpr std::int32_t kJcParticleFieldColorRed = -911595513;
inline constexpr std::int32_t kJcParticleFieldColorGreen = 1407148706;
inline constexpr std::int32_t kJcParticleFieldColorBlue = 2122708086;
inline constexpr std::int32_t kJcParticleFieldAnimEnd = -451132238;
inline constexpr std::int32_t kJcParticleFieldAnimBegin = 1640499731;
inline constexpr std::int32_t kJcParticleFieldAnimLoop = 1279534791;
inline constexpr std::int32_t kJcParticleFieldAnimFps = 240765954;
inline constexpr std::int32_t kJcParticleFieldEffectAdditive = 264868527;
inline constexpr std::int32_t kJcParticleFieldEffectLifetime = 885763919;
inline constexpr std::int32_t kJcParticleFieldEffectRadius = 904936557;

// `particles.bl` catalog variant ids (section 5.9; wrapped in 0x59427258).
inline constexpr std::uint32_t kJcParticleCatalogWrapperId = 0x59427258;
inline constexpr std::uint32_t kJcParticleCatalogNameId = 0x1f8fa9f6;
inline constexpr std::uint32_t kJcParticleCatalogEditorClassId = 0xef911d14;
inline constexpr std::uint32_t kJcParticleCatalogResourceClassId = 0x6b7d9fdd;
inline constexpr std::uint32_t kJcParticleCatalogIndexId = 0x525a07d4;

// Caps: every allocation is bounded before shipped bytes are consumed.
inline constexpr std::size_t kJcParticleMaxDocumentBytes = 1u << 20; // 1 MiB
inline constexpr std::size_t kJcParticleMaxElements = 65536;
inline constexpr std::size_t kJcParticleMaxDocuments = 8192;
inline constexpr std::size_t kJcParticleMaxResources = 8192;

// One property value inside a particle document (or module).
enum class JcParticleFieldType : std::uint8_t {
    integer = 0,
    floating = 1,
    string = 2,
    other = 3, // kept as text; never coerced into a number
};

struct JcParticleField {
    std::int32_t id = 0;
    JcParticleFieldType type = JcParticleFieldType::other;
    double number = 0.0; // integer/floating
    std::string text;    // string/other
};

// One `<object>` module (a CParticle* subsystem window).
struct JcParticleModule {
    std::int32_t object_id = 0;
    std::string class_name; // field kJcParticleFieldClass
    std::vector<JcParticleField> fields;

    const JcParticleField *find(std::int32_t id) const noexcept;
};

// One effect payload document. `record_id` is the pc.tab record (0 when the
// caller parsed an in-memory fixture).
struct JcParticleDocument {
    std::uint32_t record_id = 0;
    std::string name;                    // field kJcParticleFieldDisplayName
    std::string texture;                 // field kJcParticleFieldTexture (authored path)
    std::vector<JcParticleField> fields; // loose top-level values, source order
    std::vector<JcParticleModule> modules;

    const JcParticleField *find(std::int32_t id) const noexcept;
    const JcParticleModule *module(std::string_view class_name) const noexcept;
    // Number of non-empty string values (loose + modules).
    std::size_t string_count() const noexcept;
};

// One CParticleResource catalog row.
struct JcParticleResource {
    std::string name;
    std::string editor_class;
    std::string resource_class;
    std::int32_t index = 0;
};

// The parsed `particles.bl` catalog (resources in file order, de-duplicated by
// case-insensitive name like the shipped pairs).
struct JcParticleCatalog {
    std::vector<JcParticleResource> resources;
    std::size_t node_count = 0;
    std::size_t variant_count = 0;
    std::uint64_t hash = 0;

    const JcParticleResource *find(std::string_view name) const noexcept;
};

// Parses one `particles.bl` payload. Errors (malformed): a Raw Property
// failure or more resources than the cap.
JCResult<JcParticleCatalog> jc_parse_particle_catalog(std::span<const std::uint8_t> bytes,
                                                      std::string_view source = "particles.bl");

// Finds the `particles.bl` SARC entry in `reader` and parses it. Errors
// (out_of_range/malformed): no entry, an unreadable entry or a parse failure.
JCResult<JcParticleCatalog> jc_load_particle_catalog(const ArchiveReader &reader,
                                                     std::string_view source = "pc.tab");

// Parses one XML-style particle document. `record_id` is carried for
// reporting only. Errors (malformed): an unterminated element, an unquoted or
// unterminated attribute, a non-numeric element name, unbalanced closing tags,
// a document over the byte cap or too many elements.
JCResult<JcParticleDocument>
jc_parse_particle_document(std::span<const std::uint8_t> bytes, std::uint32_t record_id = 0,
                           std::string_view source = "particle_document");

// True when a record head looks like a particle document candidate: the first
// element is a loose `<value ...>` or an `<object name="...">` whose name is a
// signed decimal property id (the shipped document family; other XML records
// such as the weapons config open with a named object and are rejected).
bool jc_looks_like_particle_document(std::span<const std::uint8_t> head) noexcept;

// Scan options. The defaults cover the shipped size band (documents are
// ~2.7-4.6 KiB in the reference install; 512..65536 reads only ~24 MiB of the
// whole pc*.arc stream) and skip SARC containers.
struct JcParticleDocumentScan {
    std::size_t min_record_bytes = 512;
    std::size_t max_record_bytes = 65536;
    std::size_t max_documents = kJcParticleMaxDocuments;
};

// One scan result: documents in pc.tab record order plus the counters.
struct JcParticleDocumentSet {
    std::vector<JcParticleDocument> documents;
    std::size_t scanned_records = 0; // records inside the size band
    std::size_t candidates = 0;      // records whose head matched the sniff
    std::size_t rejected = 0;        // candidates that failed to parse
    std::uint64_t hash = 0;
};

// Scans every non-SARC pc.tab record in the size band, sniffs the head and
// parses the matching documents. Deterministic (pc.tab record order). A
// malformed candidate is counted in `rejected` and skipped, never fatal;
// only archive I/O failures (a structured JCError) fail the scan.
JCResult<JcParticleDocumentSet> jc_load_particle_documents(const ArchiveReader &reader,
                                                           const JcParticleDocumentScan &scan = {},
                                                           std::string_view source = "pc.tab");

// Joins one document to a catalog resource: case-insensitive stem equality of
// the catalog file name (`FireMedium_Static.xml` -> `firemedium_static`)
// against the document display name. Returns the matched resource index or
// -1. Record-id/hash/order joins are negative (section 5.9) and never tried.
int jc_join_particle_document(const JcParticleCatalog &catalog,
                              const JcParticleDocument &document) noexcept;

// ---------------------------------------------------------------------------
// Decoded atlas identities (section 5.9). These rows are the runtime/content
// join of the shipped particle DDS payloads - the archive has no particle
// texture name index - so the identity (record id, size, frame grid) is
// decoded content evidence, never a name-hash guess. `blend_evidence` records
// where the blend state comes from; `blend_provenance` is decoded only when
// the shipped documents agree on the blend field, otherwise the row keeps its
// native default.
// ---------------------------------------------------------------------------
struct JcParticleAtlas {
    std::string_view name; // base file name, e.g. "muzzleflash.dds"
    std::uint32_t record_id = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t columns = 1;
    std::uint32_t rows = 1;
    bool additive = false;
    JCProvenance identity_provenance = JCProvenance::decoded;
    JCProvenance blend_provenance = JCProvenance::native;
    std::string_view blend_evidence;
};

// The 13 decoded atlas rows in section 5.9 table order.
std::span<const JcParticleAtlas> jc_particle_atlas_table() noexcept;

// Finds an atlas by authored texture path or base name: case-insensitive,
// '/' and '\' treated equal. Returns nullptr when the path is not one of the
// 13 decoded identities (the caller then keeps the procedural billboard).
const JcParticleAtlas *jc_find_particle_atlas(std::string_view texture_path) noexcept;

// Total frames of one atlas row (columns*rows, at least 1).
std::uint32_t jc_particle_atlas_frame_count(const JcParticleAtlas &atlas) noexcept;

} // namespace just_godot
