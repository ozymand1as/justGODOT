#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// RBMDL (".rbm") geometry reader — PR4/M3.
//
// Pure C++20 domain code: no Godot, no engine singletons, no file I/O. The
// parser consumes one complete entry as a byte span and returns immutable
// typed data; the mesh builder and world loader (later layers) consume it.
//
// Format evidence: docs/decoding-reference.md section 2.1 (header, material
// block and the layout-family table), section 2.2 (skin stream) and section
// 2.4 (winding, coordinates and units). Repository layout: docs/
// implementation-plan.md section 3.2 (assets/rbm_model_reader), section 5.1
// (mesh/material import), section 10 (byte tests plus the optional corpus)
// and milestone M3.
//
// Conventions:
// - All integers and floats are little-endian; every read goes through
//   explicit LE helpers, so the host byte order is never assumed.
// - Positions are source-local, Y-up, metres. The parser applies no axis
//   conversion, no unit rescale and no index swap (section 2.4): shipped
//   meshes mix winding conventions, and negative instance determinants flip
//   apparent winding, so normalization is a world-loader concern.
// - Raw unknown fields are preserved, not coerced: unknown_11, material
//   tails, SoA colour words, the VegetationDetail second UV, the foliage
//   packed/card words and skinned attribute records are kept as stored.
// - Caps bound every allocation before stream bytes are inspected (128
//   materials, 1,000,000 vertices, 3,000,000 indices, 1024-byte strings,
//   4096 global bone indices). The format has no recursion.
// - Structural stream detection uses the repeated count words, index-count
//   validity, the 0x89abcdef sentinel and next-material boundaries; the
//   parser never reads past the input span.
// - Successful parses carry JCProvenance::decoded (docs section 1.3).
// ---------------------------------------------------------------------------

// Options for jc_parse_rbm.
struct RbmParseOptions {
    // Opt-in gate for "*Skinned*" materials (docs/decoding-reference.md
    // section 2.2). When false (the default, and the N0.2 baseline
    // contract), a material whose name contains "skinned" is rejected with
    // an unsupported error. When true, the authored bind pose is decoded:
    // SoA positions, a probed attribute record (12/16/20/28/32/36 bytes)
    // and the bone stream (per-vertex weights plus the 21-word palette)
    // resolved to global skeleton indices with normalised weights. Animation
    // is never decoded here; that is milestone M5.
    bool allow_skinned_bind_pose = false;
};

// Axis-aligned bounds from the RBMDL header: source-local, Y-up, metres.
struct RbmBounds {
    std::array<float, 3> min{};
    std::array<float, 3> max{};
};

// The fixed 49-byte RBMDL header (docs/decoding-reference.md section 2.1).
// unknown_11 is preserved exactly as stored; its semantics are unknown.
struct RbmHeader {
    std::uint32_t format_version = 0; // validated: must be 5
    std::uint32_t lod = 0;            // preserved (shipped: 1)
    std::uint32_t flags = 0;          // preserved (shipped: 3)
    std::uint32_t unknown_11 = 0;     // preserved (shipped: 1)
    RbmBounds bounds{};
    std::uint32_t material_count = 0;
};

// Material layout families from the docs/decoding-reference.md section 2.1
// table. Exact-name branches win over other-cased legacy decoding, matching
// the shipped decoder. jc_rbm_family_dispositions() gives the M3 disposition
// of every family; an unrecognised material name fails the parse.
enum class RbmMaterialFamily : std::uint8_t {
    Unknown = 0,
    GenericInterleaved24,     // Diffuse/Window/Specular/Facade/DiffuseAlpha/DecalPoster
    Soa12,                    // CarPaint/Chrome/Road/Decal*/FactionDecal
    Soa16VertexColors,        // exact DiffuseVertexColors/WaterSurface
    Soa16Legacy,              // other-cased DiffuseVertexColors/WaterSurface
    BumpBasis32,              // exact FacadeBump/DiffuseBump/VegetationBump
    BumpBasis36,              // exact FacadeVertexColorsBump/DiffuseVertexColorsBump
    FacadeVertexColors28,     // FacadeVertexColors (any casing)
    VegetationTex1Float32,    // exact VegetationTex1
    VegetationTex1Legacy,     // VegetationTex1A and other-cased legacy names
    VegetationDetail44,       // exact VegetationDetailVertexColors
    VegetationDetail44Legacy, // other-cased VegetationDetailVertexColors
    VegetationFoliageBillboard40,
    EmissiveAlpha20, // EmissiveAlpha/AdditiveAlpha/Movie
    Halo20,
    LegacyBump32, // other-cased FacadeBump/DiffuseBump/VegetationBump
    LegacyBump36, // other-cased *VertexColorsBump
    Skinned,      // *Skinned* bind pose (opt-in)
};

// Returns the stable snake_case name of a family.
const char *jc_rbm_material_family_name(RbmMaterialFamily family) noexcept;

// Per-family disposition for the M3 acceptance gate ("every material family
// has a disposition"): Implemented families decode, Deferred families are
// known but not decoded, Unknown families fail the parse.
enum class RbmFamilyDisposition : std::uint8_t {
    Implemented,
    Deferred,
    Unknown,
};

// Returns the stable lowercase name of a disposition ("implemented", ...).
const char *jc_rbm_family_disposition_name(RbmFamilyDisposition disposition) noexcept;

// One row of the family disposition table.
struct RbmFamilyInfo {
    RbmMaterialFamily family = RbmMaterialFamily::Unknown;
    std::string_view name = {}; // matches jc_rbm_material_family_name()
    RbmFamilyDisposition disposition = RbmFamilyDisposition::Unknown;
    std::string_view note = {}; // evidence and deferred subfields
};

// The complete disposition table: exactly one row per RbmMaterialFamily
// value, in enum order, for every value through the last enumerator.
std::span<const RbmFamilyInfo> jc_rbm_family_dispositions() noexcept;

// Decoded vertex layout descriptor of one material. record_stride is the
// interleaved record size (SoA/Skinned: the 12-byte position stride);
// attribute_stride is the SoA/Skinned attribute record size (0 interleaved).
struct RbmVertexLayout {
    RbmMaterialFamily family = RbmMaterialFamily::Unknown;
    std::uint32_t record_stride = 0;
    std::uint32_t attribute_stride = 0;
    std::uint32_t tail_bytes = 0;
    bool has_normals = false;
    bool has_uvs = false;
    bool has_vertex_colors = false;
    bool has_basis = false; // COLOR0/1/2 basis vectors (bump families)
    bool skinned = false;
};

// One vertex's four bone influences (docs/decoding-reference.md section
// 2.2). weight[] holds the raw stored 0..255 bytes (shipped vertex sums are
// 252..255); bone[] holds the global skeleton index after the material
// palette is applied; normalized_weight[] divides each raw weight by the
// vertex total so the four slots sum to 1. Slots with weight 0 are ignored:
// bone is 0 and normalized_weight is 0 regardless of palette_index.
struct RbmSkinInfluence {
    std::array<std::uint8_t, 4> weight{};
    std::array<std::uint8_t, 4> palette_index{};
    std::array<std::uint32_t, 4> bone{};
    std::array<float, 4> normalized_weight{};

    // Sum of the raw weight bytes (0..1020).
    std::uint32_t total_weight() const noexcept {
        return static_cast<std::uint32_t>(weight[0]) + weight[1] + weight[2] + weight[3];
    }
};

// Half-open byte range [begin, end) within the parsed entry.
struct RbmRange {
    JCOffset begin = 0;
    JCOffset end = 0;
};

// Exact source ranges of every decoded part of one material (provenance).
struct RbmMaterialSource {
    RbmRange block; // name-length word through sentinel end
    RbmRange name;  // name characters
    std::array<RbmRange, 4> textures;
    RbmRange constants;        // 64 bytes as stored
    RbmRange opacity;          // 4 bytes
    RbmRange vertex_stream;    // position stream (SoA/Skinned: excludes count word)
    RbmRange count_word;       // repeated vertex count (SoA/Skinned only)
    RbmRange attribute_stream; // SoA/Skinned attribute records
    RbmRange tail;             // material-specific tail bytes
    RbmRange index_count;      // u32 index-count word
    RbmRange indices;          // u16 index array
    RbmRange sentinel;         // 0x89abcdef word
    RbmRange skin_stream;      // Skinned: repeated count through palette end
};

// One decoded material: descriptor, texture slots, streams and provenance.
// Stream lengths: positions/normals/vertex_colors are 3N floats, uvs are 2N
// floats, basis0/1/2 are N vectors, indices are index_count u16 values.
struct RbmMaterial {
    std::string name;
    std::array<std::string, 4> textures;
    std::array<float, 16> constants; // as stored; shipped: 12x 1.0 then 4x 0.0
    float opacity = 0.0f;            // as stored; shipped census: 1.0
    std::uint32_t primitive = 0;     // validated: 3 (triangle list)
    RbmVertexLayout layout;
    std::uint32_t vertex_count = 0;
    std::uint32_t index_count = 0;

    // SoA f32 positions[3N]: source-local, Y-up, metres, no conversion.
    std::vector<float> positions;
    // Decoded normals (3N): encoded D3DCOLOR (2c/255-1), legacy i8/127 or
    // FLOAT3 verbatim per family; empty when the family carries no normal.
    std::vector<float> normals;
    // UV (2N); empty only for families without a UV stream. Halo decodes
    // {byte14, byte13}/255 from the COLOR0 corner word.
    std::vector<float> uvs;
    // Raw vertex colour (3N) as (R,G,B)/255 from D3DCOLOR memory B,G,R,A;
    // empty when the family carries no colour word.
    std::vector<float> vertex_colors;
    // Bump-basis families: COLOR0 is the world-normal (Z) basis, COLOR1 the
    // X basis, COLOR2 the Y basis, each decoded (2c/255-1); empty elsewhere.
    std::vector<std::array<float, 3>> basis0;
    std::vector<std::array<float, 3>> basis1;
    std::vector<std::array<float, 3>> basis2;

    // Raw preserved words (as stored, little-endian) for fields the reader
    // deliberately does not decode:
    std::vector<std::array<std::uint8_t, 4>> color_words;     // SoA16 colour word
    std::vector<std::array<std::uint8_t, 8>> second_uv_words; // VegetationDetail +36
    std::vector<std::array<std::uint8_t, 12>> packed_words;   // FoliageBillboard +12..+24
    std::vector<std::array<std::uint8_t, 8>> card_data_words; // FoliageBillboard +32..+40
    std::vector<std::uint8_t> raw_attribute_records;          // Skinned: stride*N as stored
    // Material-specific tail bytes exactly as stored (0 or 4 bytes shipped).
    std::vector<std::uint8_t> tail;

    // Source indices preserved verbatim (docs/decoding-reference.md
    // section 2.4: no universal index swap exists for shipped meshes).
    std::vector<std::uint16_t> indices;

    // Skinned materials only (opt-in): parallel to positions, plus the
    // material palette mapping to global skeleton indices.
    std::vector<RbmSkinInfluence> skin;
    std::vector<std::int32_t> skin_palette;

    RbmMaterialSource source;
};

// One parsed RBMDL entry: header plus material_count materials.
struct RbmModel {
    RbmHeader header;
    std::vector<RbmMaterial> materials;
    // True when at least one material was decoded from a *Skinned* record in
    // bind pose (never set by the default parser).
    bool skinned = false;
    // Shipped-format bytes decoded losslessly: JCProvenance::decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete RBMDL entry.
// Inputs: bytes = the full entry (49-byte header, material_count material
// blocks, optionally followed by up to 3 NUL padding bytes); source = label
// carried on errors; options gate skinned decoding.
// Outputs: JCResult<RbmModel> with the header, one RbmMaterial per block,
// exact source ranges and JCProvenance::decoded.
// Errors (malformed): input shorter than the header, bad magic, format
// version != 5, inverted or non-finite bounds, implausible material/vertex/
// index/string counts, non-printable names, bad repeated count words, a
// missing or ambiguous index block, a wrong sentinel, non-finite or
// out-of-bounds positions, a truncated stream, an invalid skin palette or
// trailing garbage. Errors (unsupported): primitive != 3, an unrecognised
// material name, or a skinned material without allow_skinned_bind_pose.
// Provenance: decoded.
JCResult<RbmModel> jc_parse_rbm(std::span<const std::uint8_t> bytes,
                                std::string_view source = "rbm",
                                const RbmParseOptions &options = {});

// Signed volume of the material's triangle soup in source-local space
// (right-handed, Y-up, metres): the sum over triangles of
// dot(p0, cross(p1, p2)) / 6. Positive volume means outward CCW winding
// (docs/decoding-reference.md section 2.4); shipped meshes mix conventions,
// so the world loader normalizes closed meshes by the majority signed-volume
// sign and skips open sheets (zero volume) and degenerate cards. Returns 0.0
// for an empty mesh, a partial triangle, or any index outside vertex_count
// (the parser guarantees validity; the guard keeps hand-built materials safe).
double jc_rbm_signed_volume(const RbmMaterial &material) noexcept;

} // namespace just_godot
