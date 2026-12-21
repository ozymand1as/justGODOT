// Material plan seam tests (docs/playability-plan.md W2.1): the pure
// family -> shader mapping table (docs/decoding-reference.md section 5.7
// evidence), the blend policy pins, the vertex-colour/env-cube flags
// (sections 2.1/5.7), the slot-key extraction over synthetic RBMDL fixtures
// (section 4.3) and the canonical table hash. The corpus case (env cube
// record 4021725589 + one shipped .rbm material census) is an opt-in
// TEST_CASE that skips itself when JC_GAME_ROOT is unset.
//
// material_plan.cpp is the pure planning half (no Godot types), so these
// tests link no engine; the Godot-side builder is covered by the extension
// smoke test and godot/tests/test_material_plan.gd. Fixtures are synthetic
// bytes only (CI-safe, no original assets); layouts follow the fixture
// builders in test_rbm_model_reader.cpp.

#include "archive/archive_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "extension/material_plan.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u8(Bytes &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(Bytes &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

void put_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

void put_str(Bytes &out, std::string_view text) {
    put_u32(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
}

// --- shared fixture constants ------------------------------------------------

// Unit-quad positions (flat z=0 sheet) and the D3DCOLOR memory B,G,R,A that
// encodes to (-1, 2*128/255-1, 1).
constexpr std::array<std::array<float, 3>, 4> kQuad = {{
    {0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f},
    {1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f},
}};
constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
constexpr std::uint32_t kTailWord = 0xdeadbeefu;
constexpr std::uint32_t kSentinel = 0x89abcdefu;

// --- fixture builders ----------------------------------------------------------

// 49-byte header + one material's name/slots/constants/opacity prefix with
// explicit texture slots (the shipped twelve-1.0/four-0.0 constants, opacity
// 1.0, bounds [-1,1]^3).
void put_prologue_slots(Bytes &out, std::string_view material_name,
                        const std::array<std::string, 4> &slots) {
    put_u32(out, 5);
    out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    put_u32(out, 1); // lod
    put_u32(out, 3); // flags
    put_u32(out, 1); // unknown_11
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, -1.0f);
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, 1.0f);
    put_u32(out, 1); // material_count
    put_str(out, material_name);
    for (const std::string &slot : slots)
        put_str(out, slot);
    for (int i = 0; i < 12; ++i)
        put_f32(out, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(out, 0.0f);
    put_f32(out, 1.0f); // opacity
}

void put_index_block(Bytes &out) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    put_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (const std::uint16_t index : kIndices)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

// GenericInterleaved24 quad (Diffuse layout): pos@0, encoded normal@12,
// uv@16, tail word, index block.
Bytes make_diffuse_rbm(std::string_view material_name, const std::array<std::string, 4> &slots) {
    Bytes bytes;
    put_prologue_slots(bytes, material_name, slots);
    put_u32(bytes, 3); // primitive
    put_u32(bytes, 4); // vertex count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes);
    return bytes;
}

// BumpBasis32 quad (FacadeBump layout): pos@0, COLOR0/1/2 basis@12/16/20,
// uv@24, tail word, index block.
Bytes make_facadebump_rbm(std::string_view material_name, const std::array<std::string, 4> &slots) {
    static constexpr std::array<std::array<std::uint8_t, 4>, 3> kBasis = {{
        {255, 128, 0, 0},   // COLOR0 -> world-normal basis
        {0, 128, 255, 0},   // COLOR1 -> X basis
        {128, 255, 128, 0}, // COLOR2 -> Y basis
    }};
    Bytes bytes;
    put_prologue_slots(bytes, material_name, slots);
    put_u32(bytes, 3); // primitive
    put_u32(bytes, 4); // vertex count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        for (const auto &word : kBasis)
            bytes.insert(bytes.end(), word.begin(), word.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes);
    return bytes;
}

// Lowercases ASCII letters for the corpus extension check.
std::string ascii_lower(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char character : name) {
        out.push_back(character >= 'A' && character <= 'Z'
                          ? static_cast<char>(character - 'A' + 'a')
                          : character);
    }
    return out;
}

bool ends_with(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

// --- mapping table coverage -----------------------------------------------------

TEST_CASE("material plan: every layout family answers a shader disposition") {
    // jc_rbm_family_dispositions() carries exactly one row per
    // RbmMaterialFamily value (rbm_model_reader.hpp contract): the loop below
    // visits every enum value, so a gap or a crash in the family->shader
    // answer fails here.
    const auto dispositions = jc_rbm_family_dispositions();
    REQUIRE_FALSE(dispositions.empty());
    for (const RbmFamilyInfo &info : dispositions) {
        const std::string_view shader = jc_material_family_shader(info.family);
        const char *provenance = jc_material_family_shader_provenance(info.family);
        // The answer is never a crash: shader is a res:// path or "", and the
        // provenance label is non-empty exactly when a shader is answered.
        REQUIRE(provenance != nullptr);
        CHECK((std::string_view(provenance).empty()) == shader.empty());
        if (!shader.empty()) {
            CHECK(ends_with(shader, ".gdshader"));
            CHECK(shader.compare(0, 14, "res://shaders/") == 0);
        }
        INFO("family " << info.name << " -> '" << shader << "' (" << provenance << ")");
    }

    // Layout families with exactly one section 5.7 semantic member answer
    // their shader; the ambiguous ones (GenericInterleaved24 spans
    // Diffuse/Window/Specular/Facade/DiffuseAlpha/DecalPoster, ...) answer "".
    CHECK(jc_material_family_shader(RbmMaterialFamily::FacadeVertexColors28) ==
          "res://shaders/jc_facade.gdshader");
    CHECK(jc_material_family_shader(RbmMaterialFamily::VegetationDetail44) ==
          "res://shaders/jc_diffuse.gdshader");
    CHECK(jc_material_family_shader(RbmMaterialFamily::VegetationDetail44Legacy) ==
          "res://shaders/jc_diffuse.gdshader");
    CHECK(jc_material_family_shader(RbmMaterialFamily::Skinned) ==
          "res://shaders/jc_skinned.gdshader");
    CHECK(jc_material_family_shader(RbmMaterialFamily::GenericInterleaved24).empty());
    CHECK(jc_material_family_shader(RbmMaterialFamily::Soa12).empty());
    CHECK(jc_material_family_shader(RbmMaterialFamily::Unknown).empty());
    CHECK(std::string_view(jc_material_family_shader_provenance(
              RbmMaterialFamily::FacadeVertexColors28)) == "decoded");
    CHECK(std::string_view(
              jc_material_family_shader_provenance(RbmMaterialFamily::GenericInterleaved24))
              .empty());
}

TEST_CASE("material plan: the name table covers every section 5.7 family") {
    // Every material family docs/decoding-reference.md section 5.7 names has
    // exactly one table row (exact-name match, section 2.1 matching order).
    static constexpr std::string_view kSection57Families[] = {
        "Diffuse",
        "DiffuseAlpha",
        "DiffuseVertexColors",
        "DiffuseVertexColorsBump",
        "DiffuseBump",
        "VegetationBump",
        "Facade",
        "FacadeBump",
        "FacadeVertexColors",
        "FacadeVertexColorsBump",
        "Specular",
        "Window",
        "Chrome",
        "CarPaint",
        "Road",
        "DecalPoster",
        "DecalAlpha",
        "DecalOverlay",
        "DecalFaction",
        "FactionDecal",
        "VegetationTex1",
        "VegetationTex1A",
        "VegetationDetailVertexColors",
        "VegetationFoliageBillboard",
        "WaterSurface",
        "EmissiveAlpha",
        "AdditiveAlpha",
        "Halo",
        "Movie",
    };
    // The families section 5.7 leaves without a shader translation among the
    // 17 gdshader files: labelled StandardMaterial3D fallback, never a crash.
    static constexpr std::string_view kFallbackFamilies[] = {
        "Road",                       // §5.7: not implemented; generic path only
        "VegetationTex1",             // §5.7: PS95 deferred
        "VegetationFoliageBillboard", // §5.7: billboard VS unknown
        "Halo",                       // §5.7: VS61, no PS translation
        "Movie",                      // §5.7: no guest program
    };

    for (const std::string_view name : kSection57Families) {
        const JcMaterialShaderPlan &plan = jc_material_plan_for_name(name);
        CHECK(plan.family == name);
        if (!plan.shader.empty()) {
            CHECK(plan.shader.compare(0, 14, "res://shaders/") == 0);
            CHECK(ends_with(plan.shader, ".gdshader"));
            CHECK(plan.mapping_provenance == JCProvenance::decoded);
        }
        const bool expected_fallback =
            std::find(std::begin(kFallbackFamilies), std::end(kFallbackFamilies), name) !=
            std::end(kFallbackFamilies);
        if (expected_fallback) {
            CHECK(plan.shader.empty());
            CHECK(plan.mapping_provenance == JCProvenance::native);
            CHECK_FALSE(plan.note.empty());
        } else {
            REQUIRE_FALSE(plan.shader.empty());
        }
        INFO(name << " -> '" << plan.shader << "' blend "
                  << jc_material_blend_policy_name(plan.blend));
    }

    // The "*Skinned*" row answers by substring (the reader's rule).
    const JcMaterialShaderPlan &skinned = jc_material_plan_for_name("ShirtSkinnedBump");
    CHECK(skinned.family == "*Skinned*");
    CHECK(skinned.shader == "res://shaders/jc_skinned.gdshader");
}

TEST_CASE("material plan: blend policy pins cite section 5.7") {
    // Section 5.7's alpha/blend policy paragraph states the modes for exactly
    // these families; every other row is a labelled native reconstruction.
    const JcMaterialShaderPlan &diffuse_alpha = jc_material_plan_for_name("DiffuseAlpha");
    CHECK(diffuse_alpha.blend == JcMaterialBlendPolicy::AlphaTest);
    CHECK(diffuse_alpha.blend_provenance == JCProvenance::decoded);
    CHECK(diffuse_alpha.cutoff == Approx(0.5f)); // native cutoff 0.5 (§5.7)

    CHECK(jc_material_plan_for_name("DecalFaction").blend == JcMaterialBlendPolicy::AlphaBlend);
    CHECK(jc_material_plan_for_name("DecalFaction").blend_provenance == JCProvenance::decoded);
    CHECK(jc_material_plan_for_name("FactionDecal").blend == JcMaterialBlendPolicy::AlphaBlend);
    CHECK(jc_material_plan_for_name("FactionDecal").blend_provenance == JCProvenance::decoded);

    // Name/semantics rows: the mode is a native reconstruction (labelled).
    CHECK(jc_material_plan_for_name("AdditiveAlpha").blend == JcMaterialBlendPolicy::Additive);
    CHECK(jc_material_plan_for_name("AdditiveAlpha").blend_provenance == JCProvenance::native);
    CHECK(jc_material_plan_for_name("EmissiveAlpha").blend == JcMaterialBlendPolicy::AlphaBlend);
    CHECK(jc_material_plan_for_name("EmissiveAlpha").blend_provenance == JCProvenance::native);
    CHECK(jc_material_plan_for_name("WaterSurface").blend == JcMaterialBlendPolicy::AlphaBlend);
    CHECK(jc_material_plan_for_name("VegetationBump").blend == JcMaterialBlendPolicy::AlphaTest);
    CHECK(jc_material_plan_for_name("VegetationTex1A").blend == JcMaterialBlendPolicy::AlphaTest);

    // The opaque majority (section 5.7: "opaque and alpha-test write depth").
    CHECK(jc_material_plan_for_name("Diffuse").blend == JcMaterialBlendPolicy::Opaque);
    CHECK(jc_material_plan_for_name("Facade").blend == JcMaterialBlendPolicy::Opaque);
    CHECK(jc_material_plan_for_name("Window").blend == JcMaterialBlendPolicy::Opaque);
    CHECK(jc_material_plan_for_name("Chrome").blend == JcMaterialBlendPolicy::Opaque);

    // Stable policy names (the report/mask contract).
    CHECK(std::string_view(jc_material_blend_policy_name(JcMaterialBlendPolicy::Opaque)) ==
          "opaque");
    CHECK(std::string_view(jc_material_blend_policy_name(JcMaterialBlendPolicy::AlphaTest)) ==
          "alpha_test");
    CHECK(std::string_view(jc_material_blend_policy_name(JcMaterialBlendPolicy::AlphaBlend)) ==
          "alpha_blend");
    CHECK(std::string_view(jc_material_blend_policy_name(JcMaterialBlendPolicy::Additive)) ==
          "additive");
}

TEST_CASE("material plan: vertex-colour and env-cube flags cite sections 2.1/5.7") {
    // Vertex colours (section 2.1 layout table + section 5.7 formulas).
    CHECK(jc_material_plan_for_name("DiffuseVertexColors").uses_color0);
    CHECK(jc_material_plan_for_name("DiffuseVertexColorsBump").uses_color3);
    CHECK(jc_material_plan_for_name("DiffuseVertexColorsBump").uses_basis);
    CHECK(jc_material_plan_for_name("FacadeVertexColors").uses_color0);
    CHECK(jc_material_plan_for_name("FacadeVertexColorsBump").uses_color3);
    CHECK(jc_material_plan_for_name("FacadeVertexColorsBump").uses_basis);
    CHECK(jc_material_plan_for_name("VegetationDetailVertexColors").uses_color0);
    CHECK(jc_material_plan_for_name("DiffuseBump").uses_basis);
    CHECK(jc_material_plan_for_name("VegetationBump").uses_basis);
    CHECK(jc_material_plan_for_name("FacadeBump").uses_basis);
    CHECK(jc_material_plan_for_name("WaterSurface").uses_color0); // raw colour word (§2.1)
    CHECK(jc_material_plan_for_name("Halo").uses_color0);         // COLOR0 corner (§2.1)
    CHECK(jc_material_plan_for_name("Halo").uses_color1);         // COLOR1 tint (§2.1)
    CHECK_FALSE(jc_material_plan_for_name("Diffuse").uses_color0);
    CHECK_FALSE(jc_material_plan_for_name("Chrome").uses_basis);

    // Env cube (section 5.7: record 4021725589; Window PS59 s1, Chrome PS49
    // s2 and FacadeBump s2 share it; Facade/FacadeVertexColors mix the cube).
    for (const std::string_view name : {"Facade", "FacadeBump", "FacadeVertexColors",
                                        "FacadeVertexColorsBump", "Window", "Chrome"}) {
        CHECK(jc_material_plan_for_name(name).env_cube);
        INFO(name << " wants the env cube");
    }
    CHECK_FALSE(jc_material_plan_for_name("Diffuse").env_cube);
    CHECK_FALSE(jc_material_plan_for_name("CarPaint").env_cube);
    CHECK_FALSE(jc_material_plan_for_name("DecalPoster").env_cube);
    CHECK_FALSE(jc_material_plan_for_name("*Skinned*").env_cube);

    // Normal slots (section 5.7: FacadeBump s3 normal, DiffuseBump/VegetationBump
    // slot1 inferred; DiffuseVertexColorsBump's slot is not established).
    CHECK(jc_material_plan_for_name("FacadeBump").normal_slot == 3);
    CHECK(jc_material_plan_for_name("FacadeVertexColorsBump").normal_slot == 3);
    CHECK(jc_material_plan_for_name("DiffuseBump").normal_slot == 1);
    CHECK(jc_material_plan_for_name("VegetationBump").normal_slot == 1);
    CHECK(jc_material_plan_for_name("DiffuseVertexColorsBump").normal_slot == -1);
    CHECK(jc_material_plan_for_name("Diffuse").normal_slot == -1);
}

// --- slot-key extraction (synthetic RBMDL fixtures) -------------------------------

TEST_CASE("material plan: slot keys from synthetic RBMDL fixtures") {
    // FacadeBump with four filled slots: the first non-empty slot is the
    // diffuse authority (docs section 4.3), the plan's normal_slot (3, §5.7)
    // carries "normal", the rest stay "unused".
    auto parsed =
        jc_parse_rbm(make_facadebump_rbm("FacadeBump", {"a.dds", "b.dds", "c.dds", "d.dds"}),
                     "facadebump_fixture");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().materials.size() == 1);
    const auto keys = jc_material_texture_keys(parsed.value().materials[0]);
    REQUIRE(keys.size() == 4);
    CHECK(keys[0].key == "a.dds");
    CHECK(keys[0].role == "diffuse");
    CHECK(keys[1].key == "b.dds");
    CHECK(keys[1].role == "unused");
    CHECK(keys[2].key == "c.dds");
    CHECK(keys[2].role == "unused");
    CHECK(keys[3].key == "d.dds");
    CHECK(keys[3].role == "normal");

    // Diffuse with one filled slot: diffuse only, the empty slots stay unused.
    auto diffuse =
        jc_parse_rbm(make_diffuse_rbm("Diffuse", {"a.dds", "", "", ""}), "diffuse_fixture");
    REQUIRE(diffuse.has_value());
    const auto diffuse_keys = jc_material_texture_keys(diffuse.value().materials[0]);
    CHECK(diffuse_keys[0].key == "a.dds");
    CHECK(diffuse_keys[0].role == "diffuse");
    CHECK(diffuse_keys[1].role == "unused");
    CHECK(diffuse_keys[1].key.empty());
    CHECK(diffuse_keys[2].role == "unused");
    CHECK(diffuse_keys[3].role == "unused");

    // Other-cased names keep the same semantic family (section 2.1: legacy
    // decoding, same material) — the normal role follows the plan. The
    // reader's BumpBasis32 branch is exact-name; other casings decode the
    // LegacyBump32 layout, but the material is still FacadeBump. Slot 0 stays
    // the diffuse authority (docs section 4.3); slot 3 carries the normal.
    auto lowered_parsed =
        jc_parse_rbm(make_facadebump_rbm("facadebump", {"a.dds", "", "", "n.dds"}), "other_cased");
    REQUIRE(lowered_parsed.has_value());
    CHECK(lowered_parsed.value().materials[0].name == "facadebump");
    const auto lowered_keys = jc_material_texture_keys(lowered_parsed.value().materials[0]);
    CHECK(lowered_keys[0].role == "diffuse");
    CHECK(lowered_keys[3].role == "normal"); // FacadeBump semantics, any casing
    CHECK(lowered_keys[3].key == "n.dds");
    CHECK(lowered_keys[1].role == "unused"); // empty slots carry no role
}

TEST_CASE("material plan: table hash is deterministic") {
    const std::uint64_t first = jc_material_plan_table_hash();
    const std::uint64_t second = jc_material_plan_table_hash();
    CHECK(first == second);
    CHECK(first != 0);
    // Pinned change detector (v2: the hash now also covers every W2.8 pass
    // policy field and its provenance): any intentional edit of the mapping
    // table or the pass policy changes the hash; update this value in the
    // same commit as the edit.
    CHECK(first == 0x48e62ac794deba4eULL);
    INFO("jc_material_plan_table_hash = 0x" << std::hex << first << std::dec);
}

TEST_CASE("material plan: fallback labelling never crashes and never claims a shader") {
    // Unmapped families answer the labelled StandardMaterial3D fallback.
    for (const std::string_view name :
         {"Road", "VegetationTex1", "VegetationFoliageBillboard", "Halo", "Movie"}) {
        const JcMaterialShaderPlan &plan = jc_material_plan_for_name(name);
        CHECK(plan.shader.empty());
        CHECK(plan.mapping_provenance == JCProvenance::native);
        CHECK_FALSE(plan.note.empty());
        INFO(name << " note: " << plan.note);
    }
    // Unrecognised names: the generic fallback row, never a crash (the parser
    // rejects unknown names before this layer in practice).
    const JcMaterialShaderPlan &unknown = jc_material_plan_for_name("NotARealFamily");
    CHECK(unknown.shader.empty());
    CHECK(unknown.mapping_provenance == JCProvenance::native);
    CHECK(unknown.family == "*");
    // Case-insensitive matching keeps the semantic family (section 2.1).
    CHECK(jc_material_plan_for_name("DIFFUSE").family == "Diffuse");
    CHECK(jc_material_plan_for_name("facadebump").family == "FacadeBump");
    CHECK(jc_material_plan_for_name("chrome").shader == "res://shaders/jc_chrome.gdshader");
    // Empty names answer the generic fallback.
    CHECK(jc_material_plan_for_name("").family == "*");
}

// --- W2.8 pass/alpha policy -------------------------------------------------------

TEST_CASE("material plan: W2.8 pass policy covers every family") {
    // Every section 5.7 row resolves to a complete pass policy: the blend
    // mirrors the row, culling is the native back default, depth testing is
    // always on (section 5.7: opaque/alpha-test write, blend keeps the test),
    // and the note carries the evidence.
    for (const JcMaterialShaderPlan &row : jc_material_plan_table()) {
        const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(row.family);
        CHECK(pass.blend == row.blend);
        CHECK(pass.blend_provenance == row.blend_provenance);
        CHECK(pass.depth_test);
        CHECK(pass.cull_mode == JcMaterialCullMode::Back);
        CHECK(pass.cull_provenance == JCProvenance::native);
        CHECK(pass.render_priority >= 0);
        CHECK_FALSE(pass.note.empty());
        INFO(row.family << " -> blend " << jc_material_blend_policy_name(pass.blend)
                        << " depth_write " << pass.depth_write << " sort "
                        << jc_material_sort_layer_name(pass.sort_layer));
    }
    // Case-insensitive matching keeps the semantic family (section 2.1).
    CHECK(jc_material_pass_policy_for_name("DIFFUSE").blend == JcMaterialBlendPolicy::Opaque);
    CHECK(jc_material_pass_policy_for_name("ShirtSkinnedBump").winding ==
          JcMaterialWinding::Preserved);
    // Unrecognised names answer the generic fallback: opaque, depth-writing.
    const JcMaterialPassPolicy unknown = jc_material_pass_policy_for_name("NotARealFamily");
    CHECK(unknown.blend == JcMaterialBlendPolicy::Opaque);
    CHECK(unknown.depth_write);
    CHECK(unknown.winding == JcMaterialWinding::NormalizedOutward);
}

TEST_CASE("material plan: W2.8 pass pins cite sections 5.7/2.4") {
    // Section 5.7: "opaque and alpha-test write depth, texture-sorted".
    for (const std::string_view name : {"Diffuse", "Facade", "Window", "Chrome", "DiffuseAlpha",
                                        "VegetationBump", "VegetationTex1A", "*Skinned*"}) {
        const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(name);
        CHECK(pass.depth_write);
        CHECK(pass.depth_test);
        CHECK(pass.sort_layer == JcMaterialSortLayer::Opaque);
        CHECK(pass.depth_write_provenance == JCProvenance::decoded);
        CHECK(pass.depth_test_provenance == JCProvenance::decoded);
        CHECK(pass.sort_provenance == JCProvenance::decoded);
        INFO(name << " writes depth and is texture-sorted");
    }

    // Section 5.7: "blend keeps depth test without write, back-to-front".
    for (const std::string_view name :
         {"DecalFaction", "FactionDecal", "DecalPoster", "WaterSurface", "EmissiveAlpha"}) {
        const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(name);
        CHECK_FALSE(pass.depth_write);
        CHECK(pass.depth_test);
        CHECK(pass.sort_layer == JcMaterialSortLayer::AlphaBlend);
        CHECK(pass.depth_write_provenance == JCProvenance::decoded);
        CHECK(pass.depth_test_provenance == JCProvenance::decoded);
        CHECK(pass.sort_provenance == JCProvenance::decoded);
        INFO(name << " keeps depth test without write, back-to-front");
    }

    // Section 5.7: "additive uses SRC_ALPHA/ONE" (depth/order unstated ->
    // labelled native: no write, test on, after the blends).
    const JcMaterialPassPolicy additive = jc_material_pass_policy_for_name("AdditiveAlpha");
    CHECK(additive.blend == JcMaterialBlendPolicy::Additive);
    CHECK_FALSE(additive.depth_write);
    CHECK(additive.depth_test);
    CHECK(additive.sort_layer == JcMaterialSortLayer::Additive);
    CHECK(additive.render_priority == 1);
    CHECK(additive.depth_write_provenance == JCProvenance::native);
    CHECK(additive.depth_test_provenance == JCProvenance::native);
    CHECK(additive.sort_provenance == JCProvenance::native);

    // Section 2.4: world meshes normalized to outward CCW; skinned meshes keep
    // the opposite convention.
    CHECK(jc_material_pass_policy_for_name("Diffuse").winding ==
          JcMaterialWinding::NormalizedOutward);
    CHECK(jc_material_pass_policy_for_name("Diffuse").winding_provenance == JCProvenance::decoded);
    CHECK(jc_material_pass_policy_for_name("ShirtSkinnedBump").winding ==
          JcMaterialWinding::Preserved);

    // Stable names (report/test contract).
    CHECK(std::string_view(jc_material_cull_mode_name(JcMaterialCullMode::Back)) == "back");
    CHECK(std::string_view(jc_material_cull_mode_name(JcMaterialCullMode::Front)) == "front");
    CHECK(std::string_view(jc_material_cull_mode_name(JcMaterialCullMode::Disabled)) == "disabled");
    CHECK(std::string_view(jc_material_sort_layer_name(JcMaterialSortLayer::Opaque)) == "opaque");
    CHECK(std::string_view(jc_material_sort_layer_name(JcMaterialSortLayer::AlphaBlend)) ==
          "alpha_blend");
    CHECK(std::string_view(jc_material_sort_layer_name(JcMaterialSortLayer::Additive)) ==
          "additive");
    CHECK(std::string_view(jc_material_winding_name(JcMaterialWinding::NormalizedOutward)) ==
          "normalized_outward_ccw");
    CHECK(std::string_view(jc_material_winding_name(JcMaterialWinding::Preserved)) == "preserved");
}

TEST_CASE("material plan: W2.8 shader render_mode readback") {
    // The baseline every translated shader declares today: cull back, unlit,
    // no engine fog. No blend/depth token, so Godot's defaults apply.
    const JcShaderRenderModePlan baseline = jc_parse_shader_render_mode(
        "shader_type spatial;\nrender_mode cull_back, unshaded, fog_disabled;\n");
    REQUIRE(baseline.has_render_mode);
    REQUIRE(baseline.modes.size() == 3);
    CHECK(baseline.cull == "back");
    CHECK(baseline.blend.empty());
    CHECK(baseline.depth_draw.empty());
    CHECK(baseline.depth_test.empty());
    CHECK(baseline.unshaded);
    CHECK(baseline.fog_disabled);

    const JcShaderRenderModePlan additive = jc_parse_shader_render_mode(
        "render_mode blend_add, depth_draw_never, cull_disabled, unshaded;");
    CHECK(additive.blend == "add");
    CHECK(additive.depth_draw == "never");
    CHECK(additive.cull == "disabled");

    const JcShaderRenderModePlan depth =
        jc_parse_shader_render_mode("render_mode depth_test_disabled, depth_draw_always;");
    CHECK(depth.depth_test == "disabled");
    CHECK(depth.depth_draw == "always");

    // Comments are prose: the shaders discuss render_mode in comments and the
    // parser must read the statement, not the discussion.
    const JcShaderRenderModePlan commented = jc_parse_shader_render_mode(
        "// render_mode blend_add, cull_disabled;\nrender_mode cull_back;\n");
    REQUIRE(commented.has_render_mode);
    REQUIRE(commented.modes.size() == 1);
    CHECK(commented.cull == "back");
    CHECK(commented.blend.empty());

    const JcShaderRenderModePlan block =
        jc_parse_shader_render_mode("/* render_mode blend_add; */ shader_type spatial;");
    CHECK_FALSE(block.has_render_mode);

    const JcShaderRenderModePlan none =
        jc_parse_shader_render_mode("shader_type spatial;\nvoid fragment() {}\n");
    CHECK_FALSE(none.has_render_mode);

    // ALPHA assignments decide the Godot pipeline (transparent) and
    // ALPHA_SCISSOR_THRESHOLD keeps a cutout opaque. Comments and `==`
    // comparisons never count.
    const JcShaderRenderModePlan alpha =
        jc_parse_shader_render_mode("void fragment() { ALPHA = 0.5; }");
    CHECK(alpha.writes_alpha);
    CHECK_FALSE(alpha.writes_alpha_scissor);
    const JcShaderRenderModePlan scissor =
        jc_parse_shader_render_mode("void fragment() { ALPHA_SCISSOR_THRESHOLD = 0.5; }");
    CHECK_FALSE(scissor.writes_alpha);
    CHECK(scissor.writes_alpha_scissor);
    const JcShaderRenderModePlan alpha_comment =
        jc_parse_shader_render_mode("// ALPHA = 0.5;\n/* ALPHA = 0.25; */");
    CHECK_FALSE(alpha_comment.writes_alpha);
    const JcShaderRenderModePlan alpha_compare =
        jc_parse_shader_render_mode("if (color.a == ALPHA) { }");
    CHECK_FALSE(alpha_compare.writes_alpha);
}

TEST_CASE("material plan: W2.8 shadow mask pass stays opaque and depth-writing") {
    // W2.5 consistency: section 5.6 mask use writes depth for covered
    // fragments (clear stays 1) and has no receiver compare.
    const JcMaterialPassPolicy pass = jc_shadow_mask_pass_policy();
    CHECK(pass.blend == JcMaterialBlendPolicy::Opaque);
    CHECK(pass.depth_write);
    CHECK(pass.depth_test);
    CHECK(pass.cull_mode == JcMaterialCullMode::Back);
    CHECK(pass.sort_layer == JcMaterialSortLayer::Opaque);
    CHECK(pass.render_priority == 0);
    CHECK(pass.depth_write_provenance == JCProvenance::decoded);
    CHECK(pass.winding_provenance == JCProvenance::decoded);
    CHECK_FALSE(pass.note.empty());
}

// --- opt-in corpus ---------------------------------------------------------------

TEST_CASE("corpus: env cube record 4021725589 and a shipped RBMDL material census",
          "[material][corpus]") {
    // Enabled only when JC_GAME_ROOT points at an original installation.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader.has_value());
    INFO("game root: " << dir.string());

    // 1. The environment cube (docs/decoding-reference.md section 5.7): an
    //    opaque pc.tab record id with no entry name, so only the record-id
    //    path reaches it. 128² DXT1 six-face sanity.
    const auto cube_record = reader.value().find_record(4021725589u);
    REQUIRE(cube_record.has_value());
    auto cube_payload = reader.value().read_payload(*cube_record);
    REQUIRE(cube_payload.has_value());
    INFO("env cube payload bytes: " << cube_payload.value().size());
    auto cube = jc_decode_image(cube_payload.value(), "env_cube_4021725589");
    REQUIRE(cube.has_value());
    CHECK(cube.value().cube);
    CHECK(cube.value().face_count == 6);
    CHECK(cube.value().width == 128);
    CHECK(cube.value().height == 128);
    CHECK(std::string(jc_texture_format_name(cube.value().format)) == "DXT1");

    // 2. One real .rbm census: the documented A1M1 names first (they resolve
    //    through the shipped SARC containers), then a bounded walk for the
    //    first parseable .rbm entry. The census REPORTS unmapped families;
    //    it never fails on them (task contract).
    std::vector<std::uint8_t> rbm_bytes;
    std::string rbm_label;
    for (const char *name : {"fishing_net_pole_lod1pc.rbm", "fish_stand_crate_empty2pc.rbm"}) {
        const auto matches = reader.value().find_entries(name);
        if (matches.empty()) {
            INFO("candidate missed: " << name);
            continue;
        }
        auto entry = reader.value().read_entry(matches.front().record, matches.front().name);
        if (!entry.has_value()) {
            INFO("candidate unreadable: " << name);
            continue;
        }
        auto parsed = jc_parse_rbm(entry.value(), name);
        if (!parsed.has_value()) {
            INFO("candidate unparseable: " << name << " (" << parsed.error().reason << ")");
            continue;
        }
        rbm_bytes = std::move(entry.value());
        rbm_label = name;
        break;
    }
    if (rbm_label.empty()) {
        // Bounded walk: the first four .rbm SARC entries in pc.tab order.
        std::vector<std::pair<PcTabRecord, std::string>> candidates;
        for (const PcTabRecord &record : reader.value().table().records()) {
            if (candidates.size() >= 4) {
                break;
            }
            const auto is_sarc = reader.value().is_sarc_record(record);
            if (!is_sarc.has_value() || !is_sarc.value()) {
                continue; // non-SARC records are skipped (the find_entries rule)
            }
            auto sarc = reader.value().read_sarc(record);
            if (!sarc.has_value()) {
                continue;
            }
            for (const SarcEntry &entry : sarc.value().entries()) {
                if (ascii_lower(std::string(entry.name)).size() >= 4 &&
                    ends_with(ascii_lower(entry.name), ".rbm")) {
                    candidates.emplace_back(record, entry.name);
                    if (candidates.size() >= 4) {
                        break;
                    }
                }
            }
        }
        for (const auto &[record, name] : candidates) {
            auto entry = reader.value().read_entry(record, name);
            if (!entry.has_value()) {
                continue;
            }
            auto parsed = jc_parse_rbm(entry.value(), name);
            if (!parsed.has_value()) {
                INFO("walk candidate unparseable: " << name);
                continue;
            }
            rbm_bytes = std::move(entry.value());
            rbm_label = name;
            break;
        }
    }
    REQUIRE_FALSE(rbm_label.empty());
    INFO("rbm census source: " << rbm_label);
    auto model = jc_parse_rbm(rbm_bytes, rbm_label);
    REQUIRE(model.has_value());

    std::size_t mapped = 0;
    std::size_t unmapped = 0;
    std::vector<std::string> unmapped_names;
    for (const RbmMaterial &material : model.value().materials) {
        const JcMaterialShaderPlan &plan = jc_material_plan_for_name(material.name);
        if (!plan.shader.empty()) {
            ++mapped;
        } else {
            ++unmapped;
            if (unmapped_names.size() < 16) {
                unmapped_names.push_back(material.name);
            }
        }
        INFO("material '" << material.name << "' -> '" << plan.shader << "' (" << plan.note << ")");
    }
    INFO("census: " << mapped << " mapped, " << unmapped << " unmapped of "
                    << model.value().materials.size());
    for (const std::string &name : unmapped_names) {
        INFO("unmapped family: " << name);
    }
    // Never fail on unmapped families: the census reports them (task contract).
    CHECK(mapped + unmapped == model.value().materials.size());
}
