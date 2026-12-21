#include "extension/material_builder.hpp"

#include "extension/material_plan.hpp"
#include "extension/shadow_mask_plan.hpp"
#include "extension/terrain_material_plan.hpp"
#include "extension/texture_bridge.hpp"
#include "extension/vegetation_plan.hpp"
#include "extension/water_clipmap.hpp"
#include "extension/water_render_plan.hpp"

#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Godot-facing builder implementation. See material_builder.hpp for the
// contract and material_plan.hpp for the pure plan it consumes.
// ---------------------------------------------------------------------------

namespace godot {

using just_godot::jc_directional_light_setup;
using just_godot::jc_material_blend_policy_name;
using just_godot::jc_material_cull_mode_name;
using just_godot::jc_material_pass_policy_for_name;
using just_godot::jc_material_plan_for_name;
using just_godot::jc_material_plan_table;
using just_godot::jc_material_plan_table_hash;
using just_godot::jc_material_sort_layer_name;
using just_godot::jc_material_winding_name;
using just_godot::jc_parse_shader_render_mode;
using just_godot::jc_provenance_name;
using just_godot::jc_shadow_mask_pass_policy;
using just_godot::jc_shadow_mask_plan;
using just_godot::jc_shadow_mask_plan_hash;
using just_godot::jc_sky_atmosphere_constants;
using just_godot::jc_sky_fog_mapping;
using just_godot::jc_sky_light_basis;
using just_godot::jc_terrain_layer_channel_offset;
using just_godot::jc_terrain_plan_for_name;
using just_godot::jc_terrain_plan_table;
using just_godot::jc_terrain_plan_table_hash;
using just_godot::jc_terrain_sun_constants;
using just_godot::jc_vegetation_fallback_aliases;
using just_godot::jc_vegetation_lod_rules;
using just_godot::jc_water_geometry_plan;
using just_godot::jc_water_render_plan_hash;
using just_godot::jc_water_scene_coverage;
using just_godot::jc_water_shader_constants;
using just_godot::jc_water_texture_plan;
using just_godot::JcDirectionalLightSetup;
using just_godot::JcMaterialPassPolicy;
using just_godot::JcMaterialShaderPlan;
using just_godot::JcShaderRenderModePlan;
using just_godot::JcShadowMaskPlan;
using just_godot::JcSkyAtmosphereConstants;
using just_godot::JcSkyFogMapping;
using just_godot::JcSkyLightBasis;
using just_godot::JcTerrainShaderPlan;
using just_godot::JcTerrainSunConstants;
using just_godot::JcTerrainTextureSlotPlan;
using just_godot::JcWaterGeometryPlan;
using just_godot::JcWaterSceneCoverage;
using just_godot::JcWaterShaderConstants;
using just_godot::JcWaterTexturePlan;
using just_godot::kJcSkyDefaultCameraFarM;
using just_godot::kJcSkyTerrainHorizontalRadiusM;

namespace {

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

// True when the shader declares the uniform. Only declared uniforms are ever
// set: the gdshader files are the decoded composition evidence and the plan
// maps into them, never the other way round (W2.1 hard constraint).
bool shader_has_uniform(const Ref<Shader> &shader, std::string_view name) {
    if (!shader.is_valid()) {
        return false;
    }
    const Array uniforms = shader->get_shader_uniform_list();
    const String target(std::string(name).c_str());
    for (int64_t i = 0; i < uniforms.size(); ++i) {
        const Dictionary uniform = uniforms[i];
        if (String(uniform.get(StringName("name"), String())) == target) {
            return true;
        }
    }
    return false;
}

// Reads a loaded shader's declarative render state back from its source
// (render_mode tokens; comments stripped by the pure parser). Never edits.
JcShaderRenderModePlan shader_render_mode(const Ref<Shader> &shader) {
    if (!shader.is_valid()) {
        return {};
    }
    const String code = shader->get_code();
    const CharString utf8 = code.utf8();
    return jc_parse_shader_render_mode(
        std::string_view(utf8.get_data(), static_cast<std::size_t>(utf8.length())));
}

// The Godot-side readback of one shader's render_mode as a Dictionary.
Dictionary render_mode_dictionary(const JcShaderRenderModePlan &mode) {
    Dictionary result;
    result["has_render_mode"] = mode.has_render_mode;
    Array tokens;
    for (const std::string &token : mode.modes) {
        tokens.push_back(String(token.c_str()));
    }
    result["modes"] = tokens;
    // Declared token or Godot's effective default (labelled).
    result["cull"] = mode.cull.empty() ? String("back (default)") : String(mode.cull.c_str());
    result["blend"] = mode.blend.empty() ? String("mix (default)") : String(mode.blend.c_str());
    result["depth_draw"] =
        mode.depth_draw.empty() ? String("opaque (default)") : String(mode.depth_draw.c_str());
    result["depth_test"] =
        mode.depth_test.empty() ? String("enabled (default)") : String(mode.depth_test.c_str());
    result["unshaded"] = mode.unshaded;
    result["fog_disabled"] = mode.fog_disabled;
    result["shadows_disabled"] = mode.shadows_disabled;
    result["writes_alpha"] = mode.writes_alpha;
    result["writes_alpha_scissor"] = mode.writes_alpha_scissor;
    return result;
}

// The W2.8 pure pass policy as a Dictionary (every field + provenance).
Dictionary pass_policy_dictionary(const JcMaterialPassPolicy &policy) {
    Dictionary result;
    result["blend"] = string_from_view(jc_material_blend_policy_name(policy.blend));
    result["blend_provenance"] = string_from_view(jc_provenance_name(policy.blend_provenance));
    result["depth_write"] = policy.depth_write;
    result["depth_write_provenance"] =
        string_from_view(jc_provenance_name(policy.depth_write_provenance));
    result["depth_test"] = policy.depth_test;
    result["depth_test_provenance"] =
        string_from_view(jc_provenance_name(policy.depth_test_provenance));
    result["cull_mode"] = string_from_view(jc_material_cull_mode_name(policy.cull_mode));
    result["cull_provenance"] = string_from_view(jc_provenance_name(policy.cull_provenance));
    result["sort_layer"] = string_from_view(jc_material_sort_layer_name(policy.sort_layer));
    result["sort_provenance"] = string_from_view(jc_provenance_name(policy.sort_provenance));
    result["render_priority"] = static_cast<int64_t>(policy.render_priority);
    result["winding"] = string_from_view(jc_material_winding_name(policy.winding));
    result["winding_provenance"] = string_from_view(jc_provenance_name(policy.winding_provenance));
    result["note"] = string_from_view(policy.note);
    return result;
}

// Classifies one family's policy against what Godot's runtime API allows:
//   applied     runtime-API effects (render_priority; cutoff when uniform),
//   declared    the shader's render_mode tokens (fixed at compile time),
//   deferred    shader-level policy this step cannot apply without editing a
//               .gdshader (blend/depth/cull/discard),
//   mismatches  declared state that contradicts the policy.
void classify_pass_application(const JcMaterialPassPolicy &policy,
                               const JcShaderRenderModePlan &mode, bool cutoff_uniform,
                               Array &applied, Array &declared, Array &deferred,
                               Array &mismatches) {
    applied.push_back(String("render_priority=") +
                      String::num_int64(static_cast<int64_t>(policy.render_priority)));
    for (const std::string &token : mode.modes) {
        declared.push_back(String(token.c_str()));
    }

    const bool blend_policy = policy.blend == just_godot::JcMaterialBlendPolicy::AlphaBlend;
    const bool additive = policy.blend == just_godot::JcMaterialBlendPolicy::Additive;
    const bool cutout = policy.blend == just_godot::JcMaterialBlendPolicy::AlphaTest;
    const bool writes_alpha = mode.writes_alpha;

    if (blend_policy) {
        if (!mode.blend.empty() && mode.blend != "mix") {
            mismatches.push_back(String("shader declares blend_") + String(mode.blend.c_str()) +
                                 String(" but the policy is alpha blend (SRC_ALPHA/INVSRC_ALPHA)"));
        } else {
            applied.push_back(String("Godot blend_mix default = SRC_ALPHA/INVSRC_ALPHA (§5.7)"));
        }
        if (writes_alpha) {
            applied.push_back(String("ALPHA write -> Godot transparent pipeline (depth test, "
                                     "no depth write; §5.7)"));
        } else {
            deferred.push_back(
                String("depth write off (§5.7): no ALPHA write; shader declares "
                       "depth_draw_") +
                String(mode.depth_draw.empty() ? "opaque" : mode.depth_draw.c_str()));
        }
        deferred.push_back(String("discard below 0.004 (§5.7): not exposed by the shader API"));
    } else if (additive) {
        if (mode.blend != "add") {
            deferred.push_back(String("additive SRC_ALPHA/ONE (§5.7): shader declares blend_") +
                               String(mode.blend.empty() ? "mix" : mode.blend.c_str()) +
                               String("; render_mode is shader-level, .gdshader not edited"));
        } else {
            applied.push_back(String("blend_add declared by the shader (matches additive)"));
        }
        if (writes_alpha) {
            applied.push_back(String("ALPHA write -> transparent pipeline (no depth write)"));
        } else {
            deferred.push_back(String("depth write off (native additive): shader-level"));
        }
        deferred.push_back(String("discard below 0.004 (§5.7): not exposed by the shader API"));
    } else if (cutout) {
        if (cutoff_uniform) {
            applied.push_back(String("alpha cutoff uniform = 0.5 (native cutoff, §5.7)"));
        } else {
            deferred.push_back(String("alpha cutoff 0.5 (§5.7): shader exposes no cutoff "
                                      "uniform; deferred"));
        }
        if (writes_alpha) {
            mismatches.push_back(String("shader writes ALPHA -> Godot transparent pipeline "
                                        "(no depth write); alpha-test policy needs the "
                                        "depth-writing scissor pipeline"));
        } else if (mode.writes_alpha_scissor) {
            applied.push_back(String("ALPHA_SCISSOR_THRESHOLD write -> opaque/scissor pipeline"));
        } else {
            applied.push_back(String("no ALPHA write -> opaque depth-writing pipeline"));
        }
    } else if (writes_alpha) {
        mismatches.push_back(String("shader writes ALPHA -> Godot transparent pipeline, "
                                    "but the policy is opaque/depth-writing"));
    }

    if (policy.depth_write && mode.depth_draw == "never") {
        mismatches.push_back(String("shader declares depth_draw_never but the policy writes "
                                    "depth"));
    }

    if (policy.cull_mode == just_godot::JcMaterialCullMode::Back) {
        if (!mode.cull.empty() && mode.cull != "back") {
            mismatches.push_back(String("shader declares cull_") + String(mode.cull.c_str()) +
                                 String(" but the policy is cull back"));
        } else if (mode.cull.empty()) {
            declared.push_back(String("cull_back (Godot default)"));
        }
    }
}

// The diffuse sampler uniform name the shader exposes: texture_diffuse for
// every translated family except jc_water, whose water surface sampler is
// texture_detail (docs/decoding-reference.md section 5.5 t3). "" when the
// shader exposes neither (reported as a gap, never invented).
String diffuse_sampler_name(const Ref<Shader> &shader) {
    if (shader_has_uniform(shader, "texture_diffuse")) {
        return String("texture_diffuse");
    }
    if (shader_has_uniform(shader, "texture_detail")) {
        return String("texture_detail");
    }
    return String();
}

// --- W2.2 terrain builder helpers -------------------------------------------

// Sets one sampler uniform, or stands the diagnostic 8x8 checker in when the
// slot is flagged missing (provenance "fallback", docs 4.3). A null texture
// without its flag is a reported gap note, never an invented binding. Only
// uniforms the shader declares are ever set.
void set_terrain_sampler(Ref<ShaderMaterial> &material, const Ref<Shader> &shader,
                         std::string_view uniform_name, const Ref<Texture2D> &texture, bool missing,
                         Array &notes) {
    const String name(std::string(uniform_name).c_str());
    if (!shader_has_uniform(shader, uniform_name)) {
        notes.push_back(String("shader exposes no ") + name + String(" uniform (gap)"));
        return;
    }
    if (missing) {
        Ref<Texture2D> checker = JCTextureBridge::make_missing_texture();
        if (checker.is_valid()) {
            material->set_shader_parameter(name, checker);
            notes.push_back(String(name) + String(": missing bytes — diagnostic "
                                                  "checker stands in (fallback, §4.3)"));
        } else {
            notes.push_back(String("missing-texture checker unavailable (defensive)"));
        }
        return;
    }
    if (texture.is_valid()) {
        material->set_shader_parameter(name, texture);
        return;
    }
    notes.push_back(String(name) + String(": no texture resolved"));
}

// Sets one float uniform when the shader declares it (gap note otherwise).
void set_terrain_float(Ref<ShaderMaterial> &material, const Ref<Shader> &shader,
                       std::string_view uniform_name, float value, Array &notes) {
    const String name(std::string(uniform_name).c_str());
    if (!shader_has_uniform(shader, uniform_name)) {
        notes.push_back(String("shader exposes no ") + name + String(" uniform (gap)"));
        return;
    }
    material->set_shader_parameter(name, value);
}

// Sets one vec3 uniform when the shader declares it (gap note otherwise).
void set_terrain_vec3(Ref<ShaderMaterial> &material, const Ref<Shader> &shader,
                      std::string_view uniform_name, const std::array<float, 3> &value,
                      Array &notes) {
    const String name(std::string(uniform_name).c_str());
    if (!shader_has_uniform(shader, uniform_name)) {
        notes.push_back(String("shader exposes no ") + name + String(" uniform (gap)"));
        return;
    }
    material->set_shader_parameter(name, Vector3(value[0], value[1], value[2]));
}

// Sets one vec2 uniform when the shader declares it (gap note otherwise).
void set_terrain_vec2(Ref<ShaderMaterial> &material, const Ref<Shader> &shader,
                      std::string_view uniform_name, const std::array<float, 2> &value,
                      Array &notes) {
    const String name(std::string(uniform_name).c_str());
    if (!shader_has_uniform(shader, uniform_name)) {
        notes.push_back(String("shader exposes no ") + name + String(" uniform (gap)"));
        return;
    }
    material->set_shader_parameter(name, Vector2(value[0], value[1]));
}

// The white 1x1 texture bound for the overlay's shadow_mask sampler when the
// caller supplies no mask (docs/decoding-reference.md section 5.6: white
// clear = 1.0; the captured mask state is 99.57% white, so the mask term
// stays at its captured value). Native fallback; deterministic.
Ref<Texture2D> white_clear_texture() {
    Ref<Image> image = Image::create(1, 1, false, Image::FORMAT_RGBA8);
    if (image.is_null()) {
        return Ref<Texture2D>();
    }
    image->set_pixel(0, 0, Color(1.0f, 1.0f, 1.0f, 1.0f));
    return ImageTexture::create_from_image(image);
}

// Loads one plan shader by its res:// path (the W2.1 single load path).
Ref<Shader> load_plan_shader(std::string_view shader_path) {
    Ref<Resource> loaded =
        ResourceLoader::get_singleton()->load(String(std::string(shader_path).c_str()));
    Ref<Shader> shader = loaded; // type-checked conversion; null when not a Shader
    return shader;
}

// Fills the shared result shape of the build methods (the W2.1 keys).
Dictionary terrain_build_result(const JcTerrainShaderPlan &plan) {
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    result["family"] = string_from_view(plan.family);
    result["shader"] = string_from_view(plan.shader);
    result["blend_policy"] = string_from_view(jc_material_blend_policy_name(plan.blend));
    result["blend_provenance"] = string_from_view(jc_provenance_name(plan.blend_provenance));
    result["provenance"] = string_from_view(jc_provenance_name(plan.mapping_provenance));
    result["reason"] = String();
    result["notes"] = Array();
    return result;
}

// The uniform wishlist of one terrain row: the uniforms the plan wants to set
// (the decoded constants + the samplers). The gap scan reports the wishlist
// entries the gdshader does not declare — never invents them.
Array terrain_uniform_wishlist(const JcTerrainShaderPlan &plan) {
    Array wishlist;
    if (plan.detail_overlay) {
        // jc_terrain_detail_overlay.gdshader (§5.6).
        for (std::string_view name :
             {"texture_overlay", "shadow_mask", "overlay_c20", "mask_term_base", "mask_term_scale",
              "detail_uv_scale", "fade_start_m", "color4_x", "overlay_tiles", "overlay_extent_m",
              "overlay_tile_m", "overlay_grid_verts", "overlay_grid_spacing_m",
              "overlay_texture_mip"}) {
            wishlist.push_back(String(std::string(name).c_str()));
        }
    } else {
        // jc_terrain_ps11.gdshader (§5.2).
        for (std::string_view name :
             {"texture_base", "texture_detail", "texture_weight", "detail_uv_scale", "sun_ambient",
              "sun_diffuse", "sun_to_world", "road_color_c4", "mask_bias_c6_a",
              "mask_scale_c7_a"}) {
            wishlist.push_back(String(std::string(name).c_str()));
        }
    }
    return wishlist;
}

// Scans one plan row against its shader: returns the wishlist uniforms the
// shader does not declare (empty when the shader loads and declares them
// all). A shader that fails to load reports one gap entry (never a crash).
Array terrain_uniform_gaps(const JcTerrainShaderPlan &plan, const Ref<Shader> &shader) {
    Array gaps;
    if (!shader.is_valid()) {
        gaps.push_back(String("shader ") + string_from_view(plan.shader) +
                       String(" failed to load (gaps unknown)"));
        return gaps;
    }
    const Array wishlist = terrain_uniform_wishlist(plan);
    for (int64_t i = 0; i < wishlist.size(); ++i) {
        const String name = wishlist[i];
        const CharString name_utf8 = name.utf8();
        if (!shader_has_uniform(shader, std::string_view(name_utf8.get_data()))) {
            gaps.push_back(name);
        }
    }
    return gaps;
}

// --- W2.4 water builder helpers ---------------------------------------------

constexpr std::string_view kWaterShader = "res://shaders/jc_water.gdshader";

// The jc_water uniform wishlist: the uniforms the water plan wants to set
// (the t3 sampler + the decoded constants). texture_reflection is on the
// list for the DECLARED scan but deliberately never SET (the reflection is
// default off — the shader gates the tap).
Array water_uniform_wishlist() {
    Array wishlist;
    for (std::string_view name :
         {"texture_detail", "texture_reflection", "water_c8", "water_c9", "reflection_enabled"}) {
        wishlist.push_back(String(std::string(name).c_str()));
    }
    return wishlist;
}

// The uniform names a shader actually declares (the declared-only scan
// source for the water and shadow reports; an unloadable shader reports an
// empty list plus a gap note — never a crash).
Array declared_uniforms(const Ref<Shader> &shader) {
    Array declared;
    if (!shader.is_valid()) {
        return declared;
    }
    const Array uniforms = shader->get_shader_uniform_list();
    for (int64_t i = 0; i < uniforms.size(); ++i) {
        const Dictionary uniform = uniforms[i];
        declared.push_back(String(uniform.get(StringName("name"), String())));
    }
    return declared;
}

// Scans the jc_water wishlist against the shader: the wishlist uniforms the
// gdshader does not declare (empty when the shader loads and declares them
// all). A shader that fails to load reports one gap entry (never a crash).
Array water_uniform_gaps(const Ref<Shader> &shader) {
    Array gaps;
    if (!shader.is_valid()) {
        gaps.push_back(String("shader ") + string_from_view(kWaterShader) +
                       String(" failed to load (gaps unknown)"));
        return gaps;
    }
    const Array wishlist = water_uniform_wishlist();
    for (int64_t i = 0; i < wishlist.size(); ++i) {
        const String name = wishlist[i];
        const CharString name_utf8 = name.utf8();
        if (!shader_has_uniform(shader, std::string_view(name_utf8.get_data()))) {
            gaps.push_back(name);
        }
    }
    return gaps;
}

// --- W2.5 shadow mask builder helpers ---------------------------------------

constexpr std::string_view kShadowShader = "res://shaders/jc_shadow_mask.gdshader";

// The jc_shadow_mask uniform wishlist: coverage_color only. The shader is the
// caster-side coverage write (§5.6) and declares exactly that one uniform;
// the mask sampler and the receiver matrix are NOT settable through it (the
// consumer tap is deferred to the terrain-detail overlay wiring).
Array shadow_uniform_wishlist() {
    Array wishlist;
    wishlist.push_back(String("coverage_color"));
    return wishlist;
}

// Scans the shadow wishlist against jc_shadow_mask.gdshader: the wishlist
// uniforms the gdshader does not declare (empty when it declares them all).
Array shadow_uniform_gaps(const Ref<Shader> &shader) {
    Array gaps;
    if (!shader.is_valid()) {
        gaps.push_back(String("shader ") + string_from_view(kShadowShader) +
                       String(" failed to load (gaps unknown)"));
        return gaps;
    }
    const Array wishlist = shadow_uniform_wishlist();
    for (int64_t i = 0; i < wishlist.size(); ++i) {
        const String name = wishlist[i];
        const CharString name_utf8 = name.utf8();
        if (!shader_has_uniform(shader, std::string_view(name_utf8.get_data()))) {
            gaps.push_back(name);
        }
    }
    return gaps;
}

} // namespace

void JCMaterialBuilder::_bind_methods() {
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("material_plan"),
                                &JCMaterialBuilder::material_plan);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_shader_material", "material_name",
                                         "diffuse_texture", "diffuse_missing", "normal_texture",
                                         "env_cube"),
                                &JCMaterialBuilder::build_shader_material);
    ClassDB::bind_static_method(
        "JCMaterialBuilder",
        D_METHOD("build_standard_material", "material_name", "diffuse_texture", "diffuse_missing"),
        &JCMaterialBuilder::build_standard_material);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("pass_policy_report"),
                                &JCMaterialBuilder::pass_policy_report);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_terrain_ps11_material", "base_texture",
                                         "weight_texture", "detail_texture", "base_missing",
                                         "weight_missing", "detail_missing"),
                                &JCMaterialBuilder::build_terrain_ps11_material);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_terrain_overlay_material", "overlay_texture",
                                         "shadow_mask", "overlay_missing", "color4_x"),
                                &JCMaterialBuilder::build_terrain_overlay_material);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("terrain_render_report"),
                                &JCMaterialBuilder::terrain_render_report);
    ClassDB::bind_static_method(
        "JCMaterialBuilder", D_METHOD("build_water_material", "detail_texture", "detail_missing"),
        &JCMaterialBuilder::build_water_material);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("sky_setup_report"),
                                &JCMaterialBuilder::sky_setup_report);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("water_render_report"),
                                &JCMaterialBuilder::water_render_report);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_shadow_mask_material", "white_writer"),
                                &JCMaterialBuilder::build_shadow_mask_material);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("shadow_render_report"),
                                &JCMaterialBuilder::shadow_render_report);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_vegetation_material", "family", "diffuse_texture",
                                         "normal_texture", "diffuse_missing", "normal_missing"),
                                &JCMaterialBuilder::build_vegetation_material);
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("vegetation_material_report"),
                                &JCMaterialBuilder::vegetation_material_report);
}

Dictionary JCMaterialBuilder::material_plan() {
    Dictionary result;
    Dictionary families;
    Array fallback_families;
    int64_t mapped_count = 0;
    for (const JcMaterialShaderPlan &row : jc_material_plan_table()) {
        Dictionary vertex_color_flags;
        vertex_color_flags["color0"] = row.uses_color0;
        vertex_color_flags["color1"] = row.uses_color1;
        vertex_color_flags["color3"] = row.uses_color3;
        vertex_color_flags["basis"] = row.uses_basis;

        Dictionary entry;
        entry["shader"] = string_from_view(row.shader);
        entry["blend_policy"] = string_from_view(jc_material_blend_policy_name(row.blend));
        entry["blend_provenance"] = string_from_view(jc_provenance_name(row.blend_provenance));
        entry["cutoff"] = row.cutoff;
        entry["vertex_color_flags"] = vertex_color_flags;
        entry["env_cube"] = row.env_cube;
        entry["normal_slot"] = static_cast<int64_t>(row.normal_slot);
        entry["provenance"] = string_from_view(jc_provenance_name(row.mapping_provenance));
        entry["note"] = string_from_view(row.note);
        entry["pass"] = pass_policy_dictionary(jc_material_pass_policy_for_name(row.family));
        families[string_from_view(row.family)] = entry;
        if (row.shader.empty()) {
            fallback_families.push_back(string_from_view(row.family));
        } else {
            ++mapped_count;
        }
    }
    result["families"] = families;
    result["fallback_families"] = fallback_families;
    result["family_count"] = static_cast<int64_t>(jc_material_plan_table().size());
    result["mapped_count"] = mapped_count;
    result["hash"] = static_cast<int64_t>(jc_material_plan_table_hash());
    return result;
}

Dictionary JCMaterialBuilder::build_shader_material(const String &material_name,
                                                    const Ref<Texture2D> &diffuse_texture,
                                                    bool diffuse_missing,
                                                    const Ref<Texture2D> &normal_texture,
                                                    const Ref<Texture> &env_cube) {
    // Structured result; every failure path reports instead of crashing.
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    result["family"] = String();
    result["shader"] = String();
    result["blend_policy"] = String();
    result["blend_provenance"] = String();
    result["provenance"] = String();
    result["reason"] = String();
    result["notes"] = Array();

    // The CharString buffer stays alive past the call; the plan row it
    // selects is static storage, so no view escapes the call.
    const CharString name_utf8 = material_name.utf8();
    const char *name_data = name_utf8.get_data();
    const JcMaterialShaderPlan &plan = jc_material_plan_for_name(
        name_data != nullptr ? std::string_view(name_data) : std::string_view());
    result["family"] = string_from_view(plan.family);
    result["shader"] = string_from_view(plan.shader);
    result["blend_policy"] = string_from_view(jc_material_blend_policy_name(plan.blend));
    result["blend_provenance"] = string_from_view(jc_provenance_name(plan.blend_provenance));
    result["provenance"] = string_from_view(jc_provenance_name(plan.mapping_provenance));

    // Unmapped family: the caller keeps its StandardMaterial3D fallback
    // ("native" provenance kept; docs/implementation-plan.md 1.3).
    if (plan.shader.empty()) {
        result["reason"] = String("family '") + material_name +
                           String("' has no shader mapping: StandardMaterial3D fallback");
        return result;
    }

    // One shader load path: res:// paths through ResourceLoader (the same
    // resources godot/scripts/shader_library.gd validates).
    Ref<Resource> loaded = ResourceLoader::get_singleton()->load(string_from_view(plan.shader));
    Ref<Shader> shader = loaded; // type-checked conversion; null when not a Shader
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(plan.shader);
        return result;
    }

    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;

    // Diffuse sampler: the resolved first-non-empty-slot texture (docs 4.3),
    // or the diagnostic checker when the slot resolved to nothing / failed to
    // decode (provenance "fallback").
    const String sampler = diffuse_sampler_name(shader);
    if (sampler.is_empty()) {
        notes.push_back(String("shader exposes no diffuse sampler uniform (gap)"));
    } else if (diffuse_missing) {
        Ref<Texture2D> checker = JCTextureBridge::make_missing_texture();
        if (checker.is_valid()) {
            material->set_shader_parameter(sampler, checker);
        } else {
            notes.push_back(String("missing-texture checker unavailable (defensive)"));
        }
    } else if (diffuse_texture.is_valid()) {
        material->set_shader_parameter(sampler, diffuse_texture);
    } else {
        notes.push_back(String("no diffuse texture resolved"));
    }

    // Bump-family normal map: only the plan's normal slot, only when the
    // shader declares texture_normal.
    if (normal_texture.is_valid()) {
        if (shader_has_uniform(shader, "texture_normal")) {
            material->set_shader_parameter(String("texture_normal"), normal_texture);
        } else {
            notes.push_back(String("shader exposes no texture_normal uniform (gap)"));
        }
    }

    // Vertex-colour switches (docs sections 2.1/5.7): set only what the
    // shader declares. use_vertex_color covers COLOR0 tint and the COLOR3
    // raw word (jc_facade/jc_facade_bump); vertex_color_bump covers COLOR3
    // (jc_diffuse_bump). A family that wants a switch the shader lacks is a
    // reported gap, never an invented uniform.
    const bool wants_color_switch = plan.uses_color0 || plan.uses_color3;
    bool color_switch_set = false;
    if (wants_color_switch && shader_has_uniform(shader, "use_vertex_color")) {
        material->set_shader_parameter(String("use_vertex_color"), 1.0f);
        color_switch_set = true;
    }
    if (plan.uses_color3 && shader_has_uniform(shader, "vertex_color_bump")) {
        material->set_shader_parameter(String("vertex_color_bump"), 1.0f);
        color_switch_set = true;
    }
    if (wants_color_switch && !color_switch_set) {
        notes.push_back(String("shader exposes no vertex-colour uniform (gap)"));
    }

    // Env cube (docs section 5.7 record 4021725589): set when the family
    // wants it and the caller supplied the cube; otherwise reported.
    if (plan.env_cube) {
        if (!env_cube.is_valid()) {
            notes.push_back(String("env cube wanted (record 4021725589, §5.7) "
                                   "but not supplied"));
        } else if (shader_has_uniform(shader, "env_cube")) {
            material->set_shader_parameter(String("env_cube"), env_cube);
        } else {
            notes.push_back(String("shader exposes no env_cube uniform (gap)"));
        }
    }

    // W2.8 pass/alpha policy (docs section 5.7): opaque and alpha-test write
    // depth; blend keeps depth test without write; additive uses
    // SRC_ALPHA/ONE. Godot 4.4's ShaderMaterial exposes no runtime
    // render_mode (its blend/depth/cull state is compiled from the shader
    // source, and the 17 translated shaders declare only
    // cull_back/unshaded/fog_disabled — decoded evidence, never edited here).
    // The runtime API does expose Material.render_priority and shader
    // parameters, so those are applied; the rest is reported as deferred
    // shader-level policy, never faked.
    const std::string_view name_view =
        name_data != nullptr ? std::string_view(name_data) : std::string_view();
    const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(name_view);
    material->set_render_priority(pass.render_priority);

    const JcShaderRenderModePlan render_mode = shader_render_mode(shader);
    bool cutoff_uniform = false;
    if (plan.blend == just_godot::JcMaterialBlendPolicy::AlphaTest &&
        shader_has_uniform(shader, "use_alpha_cutoff")) {
        material->set_shader_parameter(String("use_alpha_cutoff"), 1.0f);
        material->set_shader_parameter(String("alpha_cutoff"), plan.cutoff);
        cutoff_uniform = true;
    }

    Array applied;
    Array declared;
    Array deferred;
    Array mismatches;
    classify_pass_application(pass, render_mode, cutoff_uniform, applied, declared, deferred,
                              mismatches);

    Dictionary pass_report = pass_policy_dictionary(pass);
    pass_report["applied"] = applied;
    pass_report["declared"] = declared;
    pass_report["deferred"] = deferred;
    pass_report["mismatches"] = mismatches;
    pass_report["render_mode"] = render_mode_dictionary(render_mode);
    result["pass_policy"] = pass_report;
    for (int64_t i = 0; i < deferred.size(); ++i) {
        notes.push_back(deferred[i]);
    }
    for (int64_t i = 0; i < mismatches.size(); ++i) {
        notes.push_back(String("pass mismatch: ") + String(mismatches[i]));
    }

    // Provenance meta (docs/implementation-plan.md 1.3): the family -> shader
    // mapping label, the shader path, the blend policy and the W2.8 pass state
    // travel with the material.
    material->set_meta(StringName("material_provenance"),
                       string_from_view(jc_provenance_name(plan.mapping_provenance)));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
    material->set_meta(StringName("blend_policy"),
                       string_from_view(jc_material_blend_policy_name(plan.blend)));
    material->set_meta(StringName("blend_provenance"),
                       string_from_view(jc_provenance_name(plan.blend_provenance)));
    material->set_meta(StringName("render_priority"), pass.render_priority);
    material->set_meta(StringName("sort_layer"),
                       string_from_view(jc_material_sort_layer_name(pass.sort_layer)));
    material->set_meta(StringName("pass_depth_write"), pass.depth_write);
    material->set_meta(StringName("pass_depth_test"), pass.depth_test);
    material->set_meta(StringName("pass_cull_mode"),
                       string_from_view(jc_material_cull_mode_name(pass.cull_mode)));
    material->set_meta(StringName("pass_winding"),
                       string_from_view(jc_material_winding_name(pass.winding)));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::build_standard_material(const String &material_name,
                                                      const Ref<Texture2D> &diffuse_texture,
                                                      bool diffuse_missing) {
    // W2.8: the documented StandardMaterial3D fallback carries every pass
    // aspect BaseMaterial3D exposes at runtime (the ShaderMaterial path can
    // only carry render_priority + shader parameters).
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    result["family"] = String();
    result["shader"] = String();
    result["blend_policy"] = String();
    result["blend_provenance"] = String();
    result["provenance"] = String();
    result["reason"] = String();
    result["notes"] = Array();

    const CharString name_utf8 = material_name.utf8();
    const char *name_data = name_utf8.get_data();
    const std::string_view name_view =
        name_data != nullptr ? std::string_view(name_data) : std::string_view();
    const JcMaterialShaderPlan &plan = jc_material_plan_for_name(name_view);
    const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(name_view);
    result["family"] = string_from_view(plan.family);
    result["shader"] = string_from_view(plan.shader);
    result["blend_policy"] = string_from_view(jc_material_blend_policy_name(plan.blend));
    result["blend_provenance"] = string_from_view(jc_provenance_name(plan.blend_provenance));
    result["provenance"] = String("native");

    Ref<StandardMaterial3D> material;
    material.instantiate();
    Array notes;

    // Albedo: the resolved slot texture, or the diagnostic checker.
    if (diffuse_missing) {
        Ref<Texture2D> checker = JCTextureBridge::make_missing_texture();
        if (checker.is_valid()) {
            material->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, checker);
        } else {
            notes.push_back(String("missing-texture checker unavailable (defensive)"));
        }
    } else if (diffuse_texture.is_valid()) {
        material->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, diffuse_texture);
    } else {
        notes.push_back(String("no diffuse texture resolved"));
    }

    // The translated families are self-lit (unshaded in every .gdshader), so
    // the fallback keeps the same no-engine-lighting policy.
    material->set_shading_mode(BaseMaterial3D::SHADING_MODE_UNSHADED);
    material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, plan.uses_color0);

    // Culling (native default; section 5.7 silent, section 2.4 winding).
    switch (pass.cull_mode) {
    case just_godot::JcMaterialCullMode::Back:
        material->set_cull_mode(BaseMaterial3D::CULL_BACK);
        break;
    case just_godot::JcMaterialCullMode::Front:
        material->set_cull_mode(BaseMaterial3D::CULL_FRONT);
        break;
    case just_godot::JcMaterialCullMode::Disabled:
        material->set_cull_mode(BaseMaterial3D::CULL_DISABLED);
        break;
    }

    // Depth (section 5.7): opaque/alpha-test write, blend/additive test only.
    material->set_depth_draw_mode(pass.depth_write ? BaseMaterial3D::DEPTH_DRAW_OPAQUE_ONLY
                                                   : BaseMaterial3D::DEPTH_DRAW_DISABLED);
    material->set_flag(BaseMaterial3D::FLAG_DISABLE_DEPTH_TEST, !pass.depth_test);

    // Blend/transparency (section 5.7 factors).
    switch (pass.blend) {
    case just_godot::JcMaterialBlendPolicy::Opaque:
        material->set_transparency(BaseMaterial3D::TRANSPARENCY_DISABLED);
        material->set_blend_mode(BaseMaterial3D::BLEND_MODE_MIX);
        break;
    case just_godot::JcMaterialBlendPolicy::AlphaTest:
        material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR);
        material->set_alpha_scissor_threshold(plan.cutoff);
        material->set_blend_mode(BaseMaterial3D::BLEND_MODE_MIX);
        break;
    case just_godot::JcMaterialBlendPolicy::AlphaBlend:
        material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA);
        material->set_blend_mode(BaseMaterial3D::BLEND_MODE_MIX);
        break;
    case just_godot::JcMaterialBlendPolicy::Additive:
        material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA);
        material->set_blend_mode(BaseMaterial3D::BLEND_MODE_ADD);
        break;
    }
    material->set_render_priority(pass.render_priority);

    Dictionary pass_report = pass_policy_dictionary(pass);
    Array applied;
    applied.push_back(String("cull_mode"));
    applied.push_back(String("depth_draw_mode"));
    applied.push_back(String("depth_test flag"));
    applied.push_back(String("transparency + blend_mode"));
    applied.push_back(String("render_priority=") +
                      String::num_int64(static_cast<int64_t>(pass.render_priority)));
    if (pass.blend == just_godot::JcMaterialBlendPolicy::AlphaTest) {
        applied.push_back(String("alpha_scissor_threshold=0.5 (§5.7 native cutoff)"));
    }
    Array deferred;
    deferred.push_back(String("discard below 0.004 (§5.7): no per-fragment threshold in "
                              "BaseMaterial3D"));
    pass_report["applied"] = applied;
    pass_report["declared"] = Array();
    pass_report["deferred"] = deferred;
    pass_report["mismatches"] = Array();
    pass_report["render_mode"] = Dictionary();
    result["pass_policy"] = pass_report;

    material->set_meta(StringName("material_provenance"), String("native"));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
    material->set_meta(StringName("blend_policy"),
                       string_from_view(jc_material_blend_policy_name(plan.blend)));
    material->set_meta(StringName("render_priority"), pass.render_priority);
    material->set_meta(StringName("sort_layer"),
                       string_from_view(jc_material_sort_layer_name(pass.sort_layer)));
    material->set_meta(StringName("pass_depth_write"), pass.depth_write);
    material->set_meta(StringName("pass_depth_test"), pass.depth_test);
    material->set_meta(StringName("pass_cull_mode"),
                       string_from_view(jc_material_cull_mode_name(pass.cull_mode)));

    result["material"] = material;
    result["built"] = true;
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::pass_policy_report() {
    // W2.8: per-family pure policy + the shader render_mode readback + what
    // the runtime API applies vs what stays shader-level. The .gdshader files
    // are decoded evidence: this report asserts they still declare only the
    // untouched baseline (cull_back, unshaded, fog_disabled).
    Dictionary result;
    result["evidence"] = String("§5.7 alpha/blend policy; §2.4 winding; §5.6 shadow mask");
    result["api_limits"] =
        String("ShaderMaterial exposes shader, shader parameters and "
               "Material.render_priority only; render_mode (blend/depth/cull) is "
               "fixed by the shader source and the 17 .gdshader files are not edited");

    Dictionary families;
    Dictionary shader_modes;
    Dictionary deferred_set;
    Array mismatches_all;
    bool gdshader_edits = false;

    for (const JcMaterialShaderPlan &row : jc_material_plan_table()) {
        const JcMaterialPassPolicy pass = jc_material_pass_policy_for_name(row.family);
        Dictionary entry = pass_policy_dictionary(pass);
        Array applied;
        Array declared;
        Array deferred;
        Array mismatches;
        JcShaderRenderModePlan mode;
        if (!row.shader.empty()) {
            Ref<Shader> shader = load_plan_shader(row.shader);
            mode = shader_render_mode(shader);
            const bool cutoff_uniform = shader_has_uniform(shader, "use_alpha_cutoff");
            classify_pass_application(pass, mode, cutoff_uniform, applied, declared, deferred,
                                      mismatches);
            // Sorting gaps the per-material API cannot express.
            if (pass.blend == just_godot::JcMaterialBlendPolicy::Opaque ||
                pass.blend == just_godot::JcMaterialBlendPolicy::AlphaTest) {
                deferred.push_back(String("texture-sorted opaque order (§5.7): Godot sorts "
                                          "opaque front-to-back; texture order is a batching "
                                          "concern"));
            }
            if (pass.blend == just_godot::JcMaterialBlendPolicy::AlphaBlend && mode.writes_alpha) {
                applied.push_back(String("transparent queue sorts back-to-front by depth "
                                         "(§5.7)"));
            }
            if (pass.blend == just_godot::JcMaterialBlendPolicy::Additive) {
                applied.push_back(String("render_priority=1 draws additive after the blends "
                                         "(native ordering)"));
            }
            shader_modes[string_from_view(row.shader)] = render_mode_dictionary(mode);
            // No-.gdshader-edits assertion: no blend/depth render_mode token
            // and culling stays the baseline back (or undeclared).
            if (!mode.blend.empty() || !mode.depth_draw.empty() || mode.depth_test == "disabled" ||
                (!mode.cull.empty() && mode.cull != "back")) {
                gdshader_edits = true;
            }
        } else {
            applied.push_back(String("StandardMaterial3D path: cull/depth/"
                                     "transparency/blend/render_priority"));
            deferred.push_back(String("discard below 0.004 (§5.7): no per-fragment "
                                      "threshold"));
        }
        entry["applied"] = applied;
        entry["declared"] = declared;
        entry["deferred"] = deferred;
        entry["mismatches"] = mismatches;
        entry["render_mode"] = render_mode_dictionary(mode);
        families[string_from_view(row.family)] = entry;
        for (int64_t i = 0; i < deferred.size(); ++i) {
            deferred_set[deferred[i]] = true;
        }
        for (int64_t i = 0; i < mismatches.size(); ++i) {
            mismatches_all.push_back(string_from_view(row.family) + String(": ") +
                                     String(mismatches[i]));
        }
    }
    result["families"] = families;
    result["shader_render_modes"] = shader_modes;
    result["gdshader_edits"] = gdshader_edits;
    Array deferred_all;
    const Array deferred_keys = deferred_set.keys();
    for (int64_t i = 0; i < deferred_keys.size(); ++i) {
        deferred_all.push_back(deferred_keys[i]);
    }
    result["deferred_shader_level"] = deferred_all;
    result["mismatches"] = mismatches_all;

    Array gaps;
    gaps.push_back(String("cull face per family: §5.7 is silent -> native cull back; the "
                          "per-surface winding is already normalized in JCMeshBridge "
                          "(§2.4)"));
    gaps.push_back(String("per-family blend modes §5.7 does not name stay native "
                          "reconstructions (row blend_provenance)"));
    gaps.push_back(String("opaque texture sorting and the 0.004 blend/additive discard are "
                          "not expressible per material"));
    result["gaps"] = gaps;

    // W2.5 consistency: the shadow-mask caster pass stays opaque and
    // depth-writing with cull back and priority 0.
    Dictionary shadow = pass_policy_dictionary(jc_shadow_mask_pass_policy());
    Ref<Shader> mask_shader = load_plan_shader(kShadowShader);
    const JcShaderRenderModePlan mask_mode = shader_render_mode(mask_shader);
    Array shadow_applied;
    Array shadow_declared;
    Array shadow_deferred;
    Array shadow_mismatches;
    classify_pass_application(jc_shadow_mask_pass_policy(), mask_mode, false, shadow_applied,
                              shadow_declared, shadow_deferred, shadow_mismatches);
    shadow["applied"] = shadow_applied;
    shadow["declared"] = shadow_declared;
    shadow["deferred"] = shadow_deferred;
    shadow["mismatches"] = shadow_mismatches;
    shadow["render_mode"] = render_mode_dictionary(mask_mode);
    result["shadow_mask"] = shadow;

    result["hash"] = static_cast<int64_t>(jc_material_plan_table_hash());
    return result;
}

Dictionary JCMaterialBuilder::build_terrain_ps11_material(const Ref<Texture2D> &base_texture,
                                                          const Ref<Texture2D> &weight_texture,
                                                          const Ref<Texture2D> &detail_texture,
                                                          bool base_missing, bool weight_missing,
                                                          bool detail_missing) {
    // The Terrain row (docs/decoding-reference.md section 5.2): the ps_1.1
    // composition with the decoded sun. Structured result; every failure
    // path reports instead of crashing (the W2.1 contract).
    const JcTerrainShaderPlan &plan = jc_terrain_plan_for_name("Terrain");
    Dictionary result = terrain_build_result(plan);

    if (plan.shader.empty()) {
        result["reason"] = String("terrain plan has no shader: StandardMaterial3D fallback");
        return result;
    }
    Ref<Shader> shader = load_plan_shader(plan.shader);
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(plan.shader);
        return result;
    }

    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;
    // The three decoded samplers (§5.2): t0 base (clamp), t3 weight (clamp),
    // t1 detail (wraps 8x per chunk — the shader's detail_uv_scale = 8).
    set_terrain_sampler(material, shader, "texture_base", base_texture, base_missing, notes);
    set_terrain_sampler(material, shader, "texture_weight", weight_texture, weight_missing, notes);
    set_terrain_sampler(material, shader, "texture_detail", detail_texture, detail_missing, notes);

    // The decoded ps_1.1 immediates and the decoded sun (§5.2), set only
    // where the shader declares them.
    set_terrain_float(material, shader, "detail_uv_scale", plan.detail_uv_scale, notes);
    set_terrain_vec3(material, shader, "road_color_c4", plan.road_color_c4, notes);
    set_terrain_float(material, shader, "mask_bias_c6_a", plan.mask_bias_c6_a, notes);
    set_terrain_float(material, shader, "mask_scale_c7_a", plan.mask_scale_c7_a, notes);
    const JcTerrainSunConstants &sun = jc_terrain_sun_constants();
    set_terrain_vec3(material, shader, "sun_ambient", sun.ambient, notes);
    set_terrain_vec3(material, shader, "sun_diffuse", sun.diffuse, notes);
    set_terrain_vec3(material, shader, "sun_to_world", sun.to_sun, notes);

    // Provenance meta (docs/implementation-plan.md 1.3), the W2.1 keys plus
    // the terrain row label.
    material->set_meta(StringName("material_provenance"),
                       string_from_view(jc_provenance_name(plan.mapping_provenance)));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
    material->set_meta(StringName("blend_policy"),
                       string_from_view(jc_material_blend_policy_name(plan.blend)));
    material->set_meta(StringName("blend_provenance"),
                       string_from_view(jc_provenance_name(plan.blend_provenance)));
    material->set_meta(StringName("terrain_family"), string_from_view(plan.family));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::build_terrain_overlay_material(const Ref<Texture2D> &overlay_texture,
                                                             const Ref<Texture2D> &shadow_mask,
                                                             bool overlay_missing, float color4_x) {
    // The TerrainDetailHighEnd row (docs/decoding-reference.md section 5.6):
    // the material-detail overlay. The overlay MESH is deferred runtime
    // geometry (camera-follow 2x3 tile grid — W2.5 wiring); this builds the
    // material so the disposition is reportable and the wiring lands with it.
    const JcTerrainShaderPlan &plan = jc_terrain_plan_for_name("TerrainDetailHighEnd");
    Dictionary result = terrain_build_result(plan);

    if (plan.shader.empty()) {
        result["reason"] = String("terrain overlay plan has no shader: fallback");
        return result;
    }
    Ref<Shader> shader = load_plan_shader(plan.shader);
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(plan.shader);
        return result;
    }

    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;
    set_terrain_sampler(material, shader, "texture_overlay", overlay_texture, overlay_missing,
                        notes);
    // The shadow mask: the caller's mask when supplied, else the white 1x1
    // (captured mask state 99.57% white — the mask term stays at its captured
    // value; native fallback, §5.6). The light-space UV wiring is deferred
    // (the shader samples the diffuse UV as the documented fallback).
    if (shadow_mask.is_valid()) {
        set_terrain_sampler(material, shader, "shadow_mask", shadow_mask, false, notes);
    } else {
        Ref<Texture2D> white = white_clear_texture();
        if (white.is_valid()) {
            set_terrain_sampler(material, shader, "shadow_mask", white, false, notes);
            notes.push_back(String("shadow_mask: white 1x1 bound (captured mask state "
                                   "99.57% white, §5.6; UV wiring deferred — native "
                                   "fallback)"));
        } else {
            notes.push_back(String("shadow_mask: white fallback unavailable (defensive)"));
        }
    }

    // The decoded overlay constants (§5.6) + the COLOR4.x uniform fallback.
    set_terrain_vec3(material, shader, "overlay_c20", plan.overlay_c20, notes);
    set_terrain_float(material, shader, "mask_term_base", plan.mask_term_base, notes);
    set_terrain_float(material, shader, "mask_term_scale", plan.mask_term_scale, notes);
    set_terrain_float(material, shader, "detail_uv_scale", plan.detail_uv_scale, notes);
    set_terrain_float(material, shader, "fade_start_m", plan.fade_start_m, notes);
    set_terrain_float(material, shader, "color4_x", color4_x, notes);
    set_terrain_vec2(material, shader, "overlay_tiles", plan.overlay_tiles, notes);
    set_terrain_vec2(material, shader, "overlay_extent_m", plan.overlay_extent_m, notes);
    set_terrain_float(material, shader, "overlay_tile_m", plan.overlay_tile_m, notes);
    set_terrain_vec2(material, shader, "overlay_grid_verts", plan.overlay_grid_verts, notes);
    set_terrain_float(material, shader, "overlay_grid_spacing_m", plan.overlay_grid_spacing_m,
                      notes);
    if (shader_has_uniform(shader, "overlay_texture_mip")) {
        material->set_shader_parameter(String("overlay_texture_mip"),
                                       static_cast<int32_t>(plan.overlay_texture_mip));
    } else {
        notes.push_back(String("shader exposes no overlay_texture_mip uniform (gap)"));
    }

    material->set_meta(StringName("material_provenance"),
                       string_from_view(jc_provenance_name(plan.mapping_provenance)));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
    material->set_meta(StringName("blend_policy"),
                       string_from_view(jc_material_blend_policy_name(plan.blend)));
    material->set_meta(StringName("blend_provenance"),
                       string_from_view(jc_provenance_name(plan.blend_provenance)));
    material->set_meta(StringName("terrain_family"), string_from_view(plan.family));
    // The overlay policy (§5.6: opt-in — the 32-64 m fade leaves the overlay
    // transparent at the frame-4230 eye; A/B/opt-in).
    material->set_meta(StringName("detail_overlay_policy"), String("opt_in"));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::terrain_render_report() {
    // The W2.2 terrain render report (tests/UI): per-family disposition,
    // texture-slot resolution data, uniform gaps, the sun/atmosphere seam and
    // the canonical hash. Deterministic; loads only the two terrain shaders.
    Dictionary result;
    Dictionary families;
    Array fallback_families;
    int64_t mapped_count = 0;
    for (const JcTerrainShaderPlan &row : jc_terrain_plan_table()) {
        Ref<Shader> shader = row.shader.empty() ? Ref<Shader>() : load_plan_shader(row.shader);

        Dictionary slot_entries;
        for (const JcTerrainTextureSlotPlan &slot : row.slots) {
            Dictionary entry;
            entry["slot"] = string_from_view(slot.slot);
            entry["source"] = string_from_view(slot.source);
            entry["record_id"] = static_cast<int64_t>(slot.record_id);
            entry["uv_scale"] = slot.uv_scale;
            entry["provenance"] = string_from_view(jc_provenance_name(slot.provenance));
            entry["note"] = string_from_view(slot.note);
            slot_entries[string_from_view(slot.slot)] = entry;
        }

        Dictionary vertex_color_flags;
        vertex_color_flags["color3"] = row.uses_color3;
        vertex_color_flags["color4"] = row.uses_color4;

        Dictionary constants;
        constants["detail_uv_scale"] = row.detail_uv_scale;
        Array road_color;
        for (const float value : row.road_color_c4) {
            road_color.push_back(value);
        }
        constants["road_color_c4"] = road_color;
        constants["mask_bias_c6_a"] = row.mask_bias_c6_a;
        constants["mask_scale_c7_a"] = row.mask_scale_c7_a;
        Array overlay_c20;
        for (const float value : row.overlay_c20) {
            overlay_c20.push_back(value);
        }
        constants["overlay_c20"] = overlay_c20;
        constants["mask_term_base"] = row.mask_term_base;
        constants["mask_term_scale"] = row.mask_term_scale;
        constants["fade_start_m"] = row.fade_start_m;
        Array overlay_tiles;
        for (const float value : row.overlay_tiles) {
            overlay_tiles.push_back(value);
        }
        constants["overlay_tiles"] = overlay_tiles;
        Array overlay_extent_m;
        for (const float value : row.overlay_extent_m) {
            overlay_extent_m.push_back(value);
        }
        constants["overlay_extent_m"] = overlay_extent_m;
        constants["overlay_tile_m"] = row.overlay_tile_m;
        Array overlay_grid_verts;
        for (const float value : row.overlay_grid_verts) {
            overlay_grid_verts.push_back(value);
        }
        constants["overlay_grid_verts"] = overlay_grid_verts;
        constants["overlay_grid_spacing_m"] = row.overlay_grid_spacing_m;
        constants["overlay_texture_mip"] = static_cast<int64_t>(row.overlay_texture_mip);

        Dictionary entry;
        entry["shader"] = string_from_view(row.shader);
        entry["blend_policy"] = string_from_view(jc_material_blend_policy_name(row.blend));
        entry["blend_provenance"] = string_from_view(jc_provenance_name(row.blend_provenance));
        entry["provenance"] = string_from_view(jc_provenance_name(row.mapping_provenance));
        entry["note"] = string_from_view(row.note);
        entry["texture_slots"] = slot_entries;
        entry["vertex_color_flags"] = vertex_color_flags;
        entry["constants"] = constants;
        entry["per_chunk_textures"] = row.per_chunk_textures;
        entry["chunk_uv_denominator"] = row.chunk_uv_denominator;
        entry["detail_overlay"] = row.detail_overlay;
        entry["uniform_gaps"] = terrain_uniform_gaps(row, shader);
        families[string_from_view(row.family)] = entry;
        if (row.shader.empty()) {
            fallback_families.push_back(string_from_view(row.family));
        } else {
            ++mapped_count;
        }
    }

    // The sun/atmosphere seam (the W2.3 shared table).
    Dictionary sun;
    const JcTerrainSunConstants &terrain_sun = jc_terrain_sun_constants();
    Dictionary terrain_sun_entry;
    const std::pair<std::string_view, const std::array<float, 3> *> sun_fields[] = {
        {"travel", &terrain_sun.travel},
        {"to_sun", &terrain_sun.to_sun},
        {"diffuse", &terrain_sun.diffuse},
        {"ambient", &terrain_sun.ambient},
    };
    for (const auto &[name, values] : sun_fields) {
        Array array;
        for (const float value : *values) {
            array.push_back(value);
        }
        terrain_sun_entry[String(std::string(name).c_str())] = array;
    }
    terrain_sun_entry["provenance"] = string_from_view(jc_provenance_name(terrain_sun.provenance));
    terrain_sun_entry["evidence"] = String("§5.2 (decoded; per-channel attenuation "
                                           "(ambient + diffuse*max(N.L,0))/(ambient+diffuse))");
    sun["terrain"] = terrain_sun_entry;

    const JcSkyAtmosphereConstants &sky = jc_sky_atmosphere_constants();
    Dictionary sky_entry;
    {
        Array direction;
        for (const float value : sky.sun_direction) {
            direction.push_back(value);
        }
        sky_entry["sun_direction"] = direction;
    }
    sky_entry["sun_intensity"] = sky.sun_intensity;
    {
        Array zenith;
        for (const float value : sky.zenith) {
            zenith.push_back(value);
        }
        sky_entry["zenith"] = zenith;
    }
    {
        Array horizon;
        for (const float value : sky.horizon_fog) {
            horizon.push_back(value);
        }
        sky_entry["horizon_fog"] = horizon;
    }
    {
        Array ground;
        for (const float value : sky.ground_ambient) {
            ground.push_back(value);
        }
        sky_entry["ground_ambient"] = ground;
    }
    {
        Array sky_ambient;
        for (const float value : sky.sky_ambient) {
            sky_ambient.push_back(value);
        }
        sky_entry["sky_ambient"] = sky_ambient;
    }
    {
        Array mesh_sun;
        for (const float value : sky.mesh_sun_color) {
            mesh_sun.push_back(value);
        }
        sky_entry["mesh_sun_color"] = mesh_sun;
    }
    sky_entry["provenance"] = string_from_view(jc_provenance_name(sky.provenance));
    sky_entry["evidence"] = String("§5.10 (native; no shipped day/weather table)");
    sun["sky"] = sky_entry;

    const JcDirectionalLightSetup light = jc_directional_light_setup();
    Dictionary light_entry;
    {
        Array direction;
        for (const float value : light.direction) {
            direction.push_back(value);
        }
        light_entry["direction"] = direction;
    }
    light_entry["energy"] = light.energy;
    {
        Array color;
        for (const float value : light.color) {
            color.push_back(value);
        }
        light_entry["color"] = color;
    }
    light_entry["provenance"] = String(light.provenance);
    light_entry["note"] = string_from_view(light.note);
    sun["directional_light"] = light_entry;

    // The §5.3 layer -> BGRA channel offsets (decoded): layer 0..7 maps to
    // +2,+1,+0,+3,+6,+5,+4,+7.
    Array layer_offsets;
    for (std::uint8_t layer = 0; layer < 8; ++layer) {
        layer_offsets.push_back(static_cast<int64_t>(jc_terrain_layer_channel_offset(layer)));
    }

    Dictionary overlay_policy;
    overlay_policy["policy"] = String("opt_in");
    overlay_policy["note"] =
        String("§5.6: the overlay is a camera-follow 2x3 tile grid (128x192 m, 17x17 "
               "verts at 4 m); the 32-64 m fade leaves it transparent at the "
               "frame-4230 eye, so it stays A/B/opt-in. The mesh is deferred runtime "
               "geometry (W2.5 shadow/overlay wiring); the material builds now.");

    result["families"] = families;
    result["fallback_families"] = fallback_families;
    result["family_count"] = static_cast<int64_t>(jc_terrain_plan_table().size());
    result["mapped_count"] = mapped_count;
    result["hash"] = static_cast<int64_t>(jc_terrain_plan_table_hash());
    result["sun"] = sun;
    result["layer_channel_offsets"] = layer_offsets;
    result["detail_overlay"] = overlay_policy;
    result["atlas_note"] =
        String("§5.1: the global landscape atlas (record 3944103529, 8192^2 DXT1) is "
               "the alternative global source; the per-chunk DXT1/DXT5 spans take "
               "priority, modern_ground_tiles_a.dds is only a fallback.");
    return result;
}

Dictionary JCMaterialBuilder::build_water_material(const Ref<Texture2D> &detail_texture,
                                                   bool detail_missing) {
    // The jc_water water body (docs/decoding-reference.md section 5.5):
    // texture_detail (t3 record 2815089603), the decoded c8/c9 fresnel
    // constants and reflection off (the frame-4230 verdict). Structured
    // result; every failure path reports instead of crashing (the W2.1
    // contract). Only uniforms the shader declares are ever set.
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    result["family"] = String("WaterSurface");
    result["shader"] = string_from_view(kWaterShader);
    result["blend_policy"] = String();
    result["blend_provenance"] = String();
    result["provenance"] = String("decoded");
    result["reason"] = String();
    result["notes"] = Array();

    Ref<Shader> shader = load_plan_shader(kWaterShader);
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(kWaterShader);
        return result;
    }

    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;
    // The t3 sampler (§5.5): the resolved detail texture, or the diagnostic
    // checker when the bytes are missing (provenance "fallback", docs 4.3).
    set_terrain_sampler(material, shader, "texture_detail", detail_texture, detail_missing, notes);
    // texture_reflection is deliberately NOT bound: the planar reflection is
    // default off (§5.5 verdict — t1 = 0 at draw, water = exactly 2*v0; the
    // planar pass measured worse) and the shader gates the tap, so the
    // unbound sampler never contributes.
    notes.push_back(String("texture_reflection: unbound (reflection default off, "
                           "§5.5 verdict; the shader gates the tap)"));

    // The decoded constants (extension/water_render_plan.hpp pins them; the
    // gdshader defaults already carry c8/c9 verbatim — setting them
    // explicitly makes a value change a deliberate edit).
    const JcWaterShaderConstants &constants = jc_water_shader_constants();
    set_terrain_vec3(material, shader, "water_c8", constants.c8, notes);
    set_terrain_vec3(material, shader, "water_c9", constants.c9, notes);
    set_terrain_float(material, shader, "reflection_enabled", constants.reflection_enabled, notes);

    // Blend policy: the decoded PS writes ALPHA (oD0.a = clipz*0.0015+0.95,
    // >= 0.95 — near-opaque); section 5.5 states no guest blend state. Per
    // the W2.1 rule the policy is recorded on the meta, never faked at build
    // time (the render_mode flags land with W2.8; jc_water.gdshader declares
    // cull_back/unshaded/fog_disabled — decoded evidence, never edited).
    material->set_meta(StringName("material_provenance"), String("decoded"));
    material->set_meta(StringName("shader"), string_from_view(kWaterShader));
    material->set_meta(StringName("water_family"), String("WaterSurface"));
    material->set_meta(StringName("blend_policy"), String("alpha_blend"));
    material->set_meta(StringName("blend_provenance"), String("native"));
    material->set_meta(StringName("reflection_default"), String("off"));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::sky_setup_report() {
    // The W2.3 sky/atmosphere setup report (tests/UI): the native section
    // 5.10 constants, the fog mapping (the section 5.10 law at the pinned
    // native inputs, landing on Godot 4.4 FOG_MODE_DEPTH), the
    // ProceduralSkyMaterial colour mapping, the ambient source, the
    // DirectionalLight3D setup + basis and the representability gaps.
    // Deterministic; loads no shaders. All native (no shipped day/weather/
    // time-of-day table exists — section 5.10).
    Dictionary result;
    result["provenance"] = String("native");
    result["evidence"] = String("§5.10 (native; no shipped day/weather/time-of-day table)");

    // The native constants (the W2.2 seam; jc_sky_atmosphere_constants).
    const JcSkyAtmosphereConstants &sky = jc_sky_atmosphere_constants();
    Dictionary constants;
    auto push_vec3 = [](const std::array<float, 3> &value) {
        Array array;
        for (const float component : value) {
            array.push_back(component);
        }
        return array;
    };
    constants["sun_direction"] = push_vec3(sky.sun_direction);
    constants["sun_intensity"] = sky.sun_intensity;
    constants["zenith"] = push_vec3(sky.zenith);
    constants["horizon_fog"] = push_vec3(sky.horizon_fog);
    constants["ground_ambient"] = push_vec3(sky.ground_ambient);
    constants["sky_ambient"] = push_vec3(sky.sky_ambient);
    constants["mesh_sun_color"] = push_vec3(sky.mesh_sun_color);
    constants["provenance"] = string_from_view(jc_provenance_name(sky.provenance));
    constants["note"] = String("§5.10 raw sun vector (unnormalized; the unit "
                               "vector is jc_sky_sun_direction) + intensity 0.85 + "
                               "zenith/horizon/ground/sky/mesh colours.");
    result["constants"] = constants;

    // The fog mapping: the section 5.10 law evaluated at the pinned native
    // inputs (the Godot 4.4 Camera3D default far + the island half extent).
    const JcSkyFogMapping fog =
        jc_sky_fog_mapping(kJcSkyDefaultCameraFarM, kJcSkyTerrainHorizontalRadiusM);
    Dictionary fog_entry;
    fog_entry["law"] = string_from_view(fog.law);
    fog_entry["far_m"] = kJcSkyDefaultCameraFarM;
    fog_entry["terrain_horizontal_radius_m"] = kJcSkyTerrainHorizontalRadiusM;
    fog_entry["fog_start_m"] = fog.fog_start_m;
    fog_entry["fog_end_m"] = fog.fog_end_m;
    fog_entry["godot_mode"] = String("FOG_MODE_DEPTH");
    fog_entry["godot_depth_begin"] = fog.fog_start_m;
    fog_entry["godot_depth_end"] = fog.fog_end_m;
    fog_entry["godot_depth_curve"] = fog.godot_depth_curve;
    fog_entry["fog_light_color"] = push_vec3(sky.horizon_fog);
    fog_entry["note"] = string_from_view(fog.godot_note);
    fog_entry["provenance"] = string_from_view(jc_provenance_name(fog.provenance));
    result["fog"] = fog_entry;

    // The ProceduralSkyMaterial colour mapping (native mapping of the
    // section 5.10 constants; Godot built-in, no new .gdshader).
    Dictionary sky_material;
    sky_material["sky_top_color"] = push_vec3(sky.zenith);
    sky_material["sky_horizon_color"] = push_vec3(sky.horizon_fog);
    sky_material["ground_bottom_color"] = push_vec3(sky.ground_ambient);
    // §5.10: below the horizon the sky blends toward fog*0.72 — the
    // ground-horizon band takes exactly that colour (native mapping).
    Array ground_horizon;
    for (const float component : sky.horizon_fog) {
        ground_horizon.push_back(component * 0.72f);
    }
    sky_material["ground_horizon_color"] = ground_horizon;
    sky_material["provenance"] = String("native");
    sky_material["note"] = String("Godot 4.4 ProceduralSkyMaterial (built-in; no new "
                                  ".gdshader): sky_top=zenith, sky_horizon=horizon/fog, "
                                  "ground_bottom=ground ambient, ground_horizon=fog*0.72 "
                                  "(§5.10 below-horizon rule). The sky/sun curve constants "
                                  "stay at the Godot defaults (see gaps).");
    result["sky_material"] = sky_material;

    // The ambient source (native mapping).
    Dictionary ambient;
    ambient["source"] = String("color");
    ambient["color"] = push_vec3(sky.sky_ambient);
    ambient["note"] = String("§5.10 ambient=mix(ground,sky,0.5+0.5*n.y) is per-normal; "
                             "Godot's single ambient colour takes the sky term (the "
                             "dominant term for the visible up-facing surfaces); the "
                             "ground term enters through the procedural sky's ground "
                             "colours. Native mapping (see gaps).");
    result["ambient"] = ambient;

    // The DirectionalLight3D setup + basis (the -Z emission convention).
    const JcDirectionalLightSetup light = jc_directional_light_setup();
    const JcSkyLightBasis basis = jc_sky_light_basis(light.direction);
    Dictionary light_entry;
    light_entry["direction"] = push_vec3(light.direction);
    light_entry["energy"] = light.energy;
    light_entry["color"] = push_vec3(light.color);
    Dictionary basis_entry;
    basis_entry["x"] = push_vec3(basis.x_axis);
    basis_entry["y"] = push_vec3(basis.y_axis);
    basis_entry["z"] = push_vec3(basis.z_axis);
    light_entry["basis"] = basis_entry;
    light_entry["emission"] = String("-Z (Godot DirectionalLight3D emits along the node's "
                                     "-Z axis; the basis puts +Z along the unit to-sun "
                                     "direction, so the emission is -to_sun: sun -> scene)");
    light_entry["provenance"] = String(light.provenance);
    light_entry["note"] = string_from_view(light.note);
    light_entry["basis_note"] = string_from_view(basis.note);
    result["directional_light"] = light_entry;

    // The representability gaps (documented, never fabricated; the task
    // forbids shader edits for them).
    Array gaps;
    gaps.push_back(String("sun disc pow(cos_sun,900)*4 (§5.10): Godot's procedural sun "
                          "has no sun-disc intensity control (ProceduralSkyMaterial "
                          "exposes sun_angle_max/sun_curve only) — not representable "
                          "with built-ins; documented gap, no shader edit."));
    gaps.push_back(String("sun glow pow(cos_sun,12)*0.16 (§5.10): no Godot built-in "
                          "sun-glow term — not representable; documented gap."));
    gaps.push_back(String("ambient=mix(ground,sky,0.5+0.5*n.y) (§5.10): per-normal law; "
                          "Godot's single ambient colour takes the sky term — "
                          "approximation documented above."));
    gaps.push_back(String("sky mix(horizon,zenith,pow(max(dir.y,0),0.55)) + below-horizon "
                          "blend max 0.65 (§5.10): Godot's sky_curve/ground_curve "
                          "semantics differ; the Godot curve defaults stay (the colour "
                          "mapping is exact, the gradient law is approximate)."));
    result["gaps"] = gaps;
    return result;
}

Dictionary JCMaterialBuilder::water_render_report() {
    // The W2.4 water render report (tests/UI): the geometry plan (§5.5
    // captured grid + clipmap rule), the native scene coverage, the t3
    // texture plan, the uniform declared/set/gap scan and the canonical
    // hash. Deterministic; loads only jc_water.gdshader.
    Dictionary result;
    const JcWaterGeometryPlan &geometry = jc_water_geometry_plan();
    const JcWaterSceneCoverage &coverage = jc_water_scene_coverage();
    const JcWaterTexturePlan &texture = jc_water_texture_plan();

    Dictionary geometry_entry;
    geometry_entry["water_level_m"] = geometry.water_level_m;
    geometry_entry["tile_size_m"] = geometry.tile_size_m;
    geometry_entry["strip_count"] = static_cast<int64_t>(geometry.strip_count);
    geometry_entry["high_strip_count"] = static_cast<int64_t>(geometry.high_strip_count);
    geometry_entry["low_strip_count"] = static_cast<int64_t>(geometry.low_strip_count);
    geometry_entry["high_grid_n"] = static_cast<int64_t>(geometry.high_grid_n);
    geometry_entry["low_grid_n"] = static_cast<int64_t>(geometry.low_grid_n);
    geometry_entry["high_proximity_m"] = static_cast<int64_t>(geometry.high_proximity_m);
    geometry_entry["high_primitives"] = static_cast<int64_t>(geometry.high_primitives);
    geometry_entry["low_primitives"] = static_cast<int64_t>(geometry.low_primitives);
    geometry_entry["captured_real_triangles"] =
        static_cast<int64_t>(geometry.captured_real_triangles);
    geometry_entry["captured_triangles_with_degenerates"] =
        static_cast<int64_t>(geometry.captured_triangles_with_degenerates);
    geometry_entry["captured_vertices"] = static_cast<int64_t>(geometry.captured_vertices);
    geometry_entry["captured_indices"] = static_cast<int64_t>(geometry.captured_indices);
    geometry_entry["clipmap_level_min"] = static_cast<int64_t>(geometry.clipmap_level_min);
    geometry_entry["clipmap_level_max"] = static_cast<int64_t>(geometry.clipmap_level_max);
    geometry_entry["clipmap_cells_per_axis"] =
        static_cast<int64_t>(geometry.clipmap_cells_per_axis);
    geometry_entry["clipmap_window_min"] = static_cast<int64_t>(geometry.clipmap_window_min);
    geometry_entry["clipmap_window_max"] = static_cast<int64_t>(geometry.clipmap_window_max);
    geometry_entry["recentre_step_m"] = static_cast<int64_t>(geometry.recentre_step_m);
    geometry_entry["reserve_tiles"] = static_cast<int64_t>(geometry.reserve_tiles);
    geometry_entry["reserve_vertices_per_tile"] =
        static_cast<int64_t>(geometry.reserve_vertices_per_tile);
    geometry_entry["reserve_indices"] = static_cast<int64_t>(geometry.reserve_indices);
    geometry_entry["frame4230_tiles"] = static_cast<int64_t>(geometry.frame4230_tiles);
    geometry_entry["frame4230_real_triangles"] =
        static_cast<int64_t>(geometry.frame4230_real_triangles);
    geometry_entry["default_start_tiles"] = static_cast<int64_t>(geometry.default_start_tiles);
    geometry_entry["default_start_triangles"] =
        static_cast<int64_t>(geometry.default_start_triangles);
    geometry_entry["capture_provenance"] =
        string_from_view(jc_provenance_name(geometry.capture_provenance));
    geometry_entry["note"] = string_from_view(geometry.note);
    result["geometry"] = geometry_entry;

    // W14.12 (C1): the decoded clipmap rule now drives the runtime water
    // geometry; the single fixed plane below is the labelled fallback. This
    // static entry pins the rule; the live per-camera counts + mesh come from
    // JCGameBridge.water_clipmap_plan(eye, level, scene_origin_y).
    Dictionary clipmap_entry;
    Array clipmap_levels;
    clipmap_levels.push_back(static_cast<int64_t>(just_godot::kJcWaterClipmapFinestLevel));
    clipmap_levels.push_back(static_cast<int64_t>(just_godot::kJcWaterClipmapCoarsestLevel));
    clipmap_entry["levels"] = clipmap_levels;
    clipmap_entry["cells_per_axis"] = static_cast<int64_t>(just_godot::kJcWaterClipmapCellsPerAxis);
    Array clipmap_window;
    clipmap_window.push_back(static_cast<int64_t>(just_godot::kJcWaterClipmapWindowMin));
    clipmap_window.push_back(static_cast<int64_t>(just_godot::kJcWaterClipmapWindowMax));
    clipmap_entry["window"] = clipmap_window;
    clipmap_entry["high_proximity_m"] =
        static_cast<int64_t>(just_godot::kJcWaterClipmapHighDetailDistanceM);
    clipmap_entry["high_grid_n"] = static_cast<int64_t>(just_godot::kJcWaterClipmapHighGridN);
    clipmap_entry["low_grid_n"] = static_cast<int64_t>(just_godot::kJcWaterClipmapLowGridN);
    clipmap_entry["recentre_step_m"] =
        static_cast<int64_t>(just_godot::kJcWaterClipmapRecentreStepM);
    clipmap_entry["reserve_tiles"] = static_cast<int64_t>(just_godot::kJcWaterClipmapReserveTiles);
    clipmap_entry["reserve_vertices_per_tile"] =
        static_cast<int64_t>(just_godot::kJcWaterClipmapReserveVerticesPerTile);
    clipmap_entry["reserve_indices"] =
        static_cast<int64_t>(just_godot::kJcWaterClipmapReserveIndices);
    clipmap_entry["primitive_formula"] = String("primitive_count = 2N^2-6 (2N^2-4 indices); "
                                                "2(N-1)^2 real triangles");
    clipmap_entry["strip_layout"] =
        String("serpentine quad bands (rows r and r+1 same direction, alternating per "
               "band), two degenerate indices between bands, four between tiles");
    clipmap_entry["tile_order"] = String("level ascending, origin z ascending, origin x ascending");
    clipmap_entry["ownership"] =
        String("a coarser cell drops only when fully inside a finer level's footprint");
    clipmap_entry["sea_mask"] =
        String("centre or any inset corner over water; the caller's predicate decides "
               "(scene-local ground vs world level)");
    clipmap_entry["accept_frame4230_tiles"] = static_cast<int64_t>(geometry.frame4230_tiles);
    clipmap_entry["accept_frame4230_triangles"] =
        static_cast<int64_t>(geometry.frame4230_real_triangles);
    clipmap_entry["accept_default_start_tiles"] =
        static_cast<int64_t>(geometry.default_start_tiles);
    clipmap_entry["accept_default_start_triangles"] =
        static_cast<int64_t>(geometry.default_start_triangles);
    clipmap_entry["live_source"] = String("JCGameBridge.water_clipmap_plan(eye, level, "
                                          "scene_origin_y)");
    clipmap_entry["provenance"] = String("decoded");
    clipmap_entry["note"] =
        String("§5.5 clipmap: decoded capture evidence. The strip layout reproduces the "
               "decoded primitive formula; the captured strip's raw index bytes are not "
               "retained. The single fixed plane in scene_coverage is the labelled native "
               "fallback when no terrain is attached.");
    result["clipmap"] = clipmap_entry;

    Dictionary coverage_entry;
    coverage_entry["level_m"] = coverage.level_m;
    coverage_entry["extent_m"] = coverage.extent_m;
    coverage_entry["island_extent_m"] = coverage.island_extent_m;
    coverage_entry["ocean_margin_m"] = coverage.ocean_margin_m;
    coverage_entry["rule"] = string_from_view(coverage.rule);
    coverage_entry["provenance"] = string_from_view(jc_provenance_name(coverage.provenance));
    result["scene_coverage"] = coverage_entry;

    Dictionary texture_entry;
    texture_entry["record_id"] = static_cast<int64_t>(texture.record_id);
    texture_entry["width"] = static_cast<int64_t>(texture.width);
    texture_entry["height"] = static_cast<int64_t>(texture.height);
    texture_entry["mip_count"] = static_cast<int64_t>(texture.mip_count);
    texture_entry["format"] = string_from_view(texture.format);
    texture_entry["uv_scale"] = texture.uv_scale;
    texture_entry["addressing"] = string_from_view(texture.addressing);
    texture_entry["note"] = string_from_view(texture.note);
    texture_entry["provenance"] = string_from_view(jc_provenance_name(texture.provenance));
    result["texture"] = texture_entry;

    // The uniform declared/set/gap scan (declared-only, never invented).
    Ref<Shader> shader = load_plan_shader(kWaterShader);
    Dictionary uniforms;
    uniforms["shader"] = string_from_view(kWaterShader);
    uniforms["declared"] = declared_uniforms(shader);
    Array set_list;
    for (std::string_view name : {"texture_detail", "water_c8", "water_c9", "reflection_enabled"}) {
        set_list.push_back(String(std::string(name).c_str()));
    }
    uniforms["set"] = set_list;
    uniforms["gaps"] = water_uniform_gaps(shader);
    Array uniform_notes;
    uniform_notes.push_back(String("vertex colour: jc_water lacks a vertex-colour switch "
                                   "(the W2.1 note); the decoded 2*v0 rides the shader's own "
                                   "fresnel v0, not the mesh COLOR stream (WaterSurface "
                                   "SoA16 raw colour@8, §2.1) — reported, not fixed."));
    uniform_notes.push_back(String("shore foam: §5.5 states no decoded foam rule (foam "
                                   "appears only in the native `auto` composition); "
                                   "jc_water declares no foam uniform — deferred with a "
                                   "documented seam, reported not fixed."));
    uniform_notes.push_back(String("texture_reflection: reflection default off (§5.5 "
                                   "verdict); no runtime mirror target — the sampler stays "
                                   "unbound (the shader gates the tap)."));
    uniforms["notes"] = uniform_notes;
    result["uniforms"] = uniforms;

    result["reflection_default"] = String("off");
    result["hash"] = static_cast<int64_t>(jc_water_render_plan_hash());
    return result;
}

Dictionary JCMaterialBuilder::build_shadow_mask_material(bool white_writer) {
    // W2.5: the jc_shadow_mask caster coverage material (docs/decoding-
    // reference.md §5.6). The captured mask clears white and casters write
    // black; the 41 white writers write white per draw. Only coverage_color
    // is declared by the shader, so only it is set. Structured result; every
    // failure path reports instead of crashing (the W2.1 contract).
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    result["family"] = String("ProjectedShadowMask");
    result["shader"] = string_from_view(kShadowShader);
    result["blend_policy"] = String("opaque");
    result["blend_provenance"] = String("native");
    result["provenance"] = String("decoded");
    result["reason"] = String();
    result["notes"] = Array();

    Ref<Shader> shader = load_plan_shader(kShadowShader);
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(kShadowShader);
        return result;
    }

    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;
    // Coverage polarity (§5.6): black = caster silhouette over the white
    // clear; the 41 white writers pass white_writer = true.
    const std::array<float, 3> coverage = white_writer
                                              ? jc_shadow_mask_plan().target.coverage_color_white
                                              : jc_shadow_mask_plan().target.coverage_color;
    set_terrain_vec3(material, shader, "coverage_color", coverage, notes);
    notes.push_back(String("coverage_color: ") +
                    String(white_writer ? "white writer (§5.6: 41 white draws)"
                                        : "black caster (§5.6: 41 black + skinned + vegetation)"));
    notes.push_back(String("mask sampler/receiver matrix: jc_shadow_mask declares no "
                           "sampler (§5.6 caster-side only) - the consumer tap is "
                           "deferred to the terrain-detail overlay wiring"));

    // W2.8 consistency: the caster pass is opaque and depth-writing (§5.6);
    // render_priority is the one runtime pass knob the API exposes.
    const JcMaterialPassPolicy pass = jc_shadow_mask_pass_policy();
    material->set_render_priority(pass.render_priority);
    Dictionary pass_report = pass_policy_dictionary(pass);
    Array applied;
    applied.push_back(String("render_priority=") +
                      String::num_int64(static_cast<int64_t>(pass.render_priority)));
    pass_report["applied"] = applied;
    pass_report["declared"] = Array();
    pass_report["deferred"] = Array();
    pass_report["mismatches"] = Array();
    pass_report["render_mode"] = render_mode_dictionary(shader_render_mode(shader));
    result["pass_policy"] = pass_report;

    material->set_meta(StringName("material_provenance"), String("decoded"));
    material->set_meta(StringName("shader"), string_from_view(kShadowShader));
    material->set_meta(StringName("blend_policy"), String("opaque"));
    material->set_meta(StringName("blend_provenance"), String("native"));
    material->set_meta(StringName("shadow_family"), String("ProjectedShadowMask"));
    material->set_meta(StringName("caster_side"), String("true"));
    material->set_meta(StringName("receiver_depth_compare"), String("false"));
    material->set_meta(StringName("render_priority"), pass.render_priority);
    material->set_meta(StringName("pass_depth_write"), pass.depth_write);
    material->set_meta(StringName("pass_depth_test"), pass.depth_test);
    material->set_meta(StringName("pass_cull_mode"),
                       string_from_view(jc_material_cull_mode_name(pass.cull_mode)));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::shadow_render_report() {
    // The W2.5 shadow-mask report (tests/UI): the captured target, the exact
    // receiver rows, the light basis from c13, the orthographic projection
    // mapping, the caster census + policy, the follow rule, the mask
    // consumption parameters, the uniform declared/gap scan against
    // jc_shadow_mask.gdshader and the canonical hash. Deterministic; loads
    // only jc_shadow_mask.gdshader.
    Dictionary result;
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    result["provenance"] = string_from_view(jc_provenance_name(plan.capture_provenance));
    result["evidence"] = String("§5.6 (captured projected shadow mask 0x202623d0)");

    auto push_vec = [](const auto &values) {
        Array array;
        for (const auto value : values) {
            array.push_back(value);
        }
        return array;
    };

    // The captured target.
    Dictionary target;
    target["width"] = static_cast<int64_t>(plan.target.width);
    target["height"] = static_cast<int64_t>(plan.target.height);
    target["format"] = string_from_view(plan.target.format);
    target["godot_format"] = string_from_view(plan.target.godot_format);
    target["clear_color"] = push_vec(plan.target.clear_color);
    target["coverage_color"] = push_vec(plan.target.coverage_color);
    target["coverage_color_white"] = push_vec(plan.target.coverage_color_white);
    target["captured_white_fraction"] = plan.target.captured_white_fraction;
    target["captured_black_pixels"] = static_cast<int64_t>(plan.target.captured_black_pixels);
    Array bbox;
    for (const std::int32_t value : plan.target.captured_black_bbox) {
        bbox.push_back(static_cast<int64_t>(value));
    }
    target["captured_black_bbox"] = bbox;
    target["captured_rgba_fnv"] = static_cast<int64_t>(plan.target.captured_rgba_fnv);
    target["provenance"] = string_from_view(jc_provenance_name(plan.target.provenance));
    target["note"] = string_from_view(plan.target.note);
    result["target"] = target;

    // The exact receiver rows.
    Dictionary receiver;
    Array rows;
    for (const std::array<float, 4> &row : plan.receiver.rows) {
        rows.push_back(push_vec(row));
    }
    receiver["rows"] = rows;
    receiver["row_lengths"] = push_vec(plan.receiver.row_lengths);
    receiver["full_extents_m"] = push_vec(plan.receiver.full_extents_m);
    receiver["half_extents_m"] = push_vec(plan.receiver.half_extents_m);
    receiver["depth_span_m"] = plan.receiver.depth_span_m;
    receiver["depth_axis_offset_deg"] = plan.receiver.depth_axis_offset_deg;
    receiver["addressing"] = string_from_view(plan.receiver.addressing);
    receiver["provenance"] = string_from_view(jc_provenance_name(plan.receiver.provenance));
    receiver["note"] = string_from_view(plan.receiver.note);
    result["receiver"] = receiver;

    // The decoded sun + native basis.
    Dictionary light;
    light["to_sun"] = push_vec(plan.light.to_sun);
    Dictionary basis;
    basis["x"] = push_vec(plan.light.basis.x_axis);
    basis["y"] = push_vec(plan.light.basis.y_axis);
    basis["z"] = push_vec(plan.light.basis.z_axis);
    basis["provenance"] = string_from_view(jc_provenance_name(plan.light.basis.provenance));
    basis["note"] = string_from_view(plan.light.basis.note);
    light["basis"] = basis;
    light["direction_provenance"] =
        string_from_view(jc_provenance_name(plan.light.direction_provenance));
    light["note"] = string_from_view(plan.light.note);
    result["light"] = light;

    // The orthographic projection mapping.
    Dictionary projection;
    projection["half_width_m"] = plan.projection.half_width_m;
    projection["half_height_m"] = plan.projection.half_height_m;
    projection["depth_span_m"] = plan.projection.depth_span_m;
    projection["ortho_size_m"] = plan.projection.ortho_size_m;
    projection["ortho_aspect"] = plan.projection.ortho_aspect;
    projection["eye_distance_m"] = plan.projection.eye_distance_m;
    projection["near_m"] = plan.projection.near_m;
    projection["far_m"] = plan.projection.far_m;
    projection["extent_provenance"] =
        string_from_view(jc_provenance_name(plan.projection.extent_provenance));
    projection["mapping_provenance"] =
        string_from_view(jc_provenance_name(plan.projection.mapping_provenance));
    projection["note"] = string_from_view(plan.projection.note);
    result["projection"] = projection;

    // The caster census + policy.
    Dictionary casters;
    Array kinds;
    for (const std::string_view kind : plan.casters.kinds) {
        kinds.push_back(string_from_view(kind));
    }
    casters["kinds"] = kinds;
    Dictionary writers;
    writers["black_point_instanced"] =
        static_cast<int64_t>(plan.casters.writers.black_point_instanced);
    writers["white_point_instanced"] =
        static_cast<int64_t>(plan.casters.writers.white_point_instanced);
    writers["skinned_player"] = static_cast<int64_t>(plan.casters.writers.skinned_player);
    writers["vegetation"] = static_cast<int64_t>(plan.casters.writers.vegetation);
    writers["total"] = static_cast<int64_t>(plan.casters.writers.total);
    writers["provenance"] = string_from_view(jc_provenance_name(plan.casters.writers.provenance));
    casters["captured_writers"] = writers;
    casters["base_mesh_only"] = plan.casters.base_mesh_only;
    casters["light_frustum_cull"] = plan.casters.light_frustum_cull;
    casters["frustum_slack_m"] = plan.casters.frustum_slack_m;
    casters["receiver_depth_compare"] = plan.casters.receiver_depth_compare;
    casters["native_depth_compare_regression"] = plan.casters.native_depth_compare_regression;
    casters["alpha_test_silhouette"] = plan.casters.alpha_test_silhouette;
    casters["kinds_provenance"] =
        string_from_view(jc_provenance_name(plan.casters.kinds_provenance));
    casters["policy_provenance"] =
        string_from_view(jc_provenance_name(plan.casters.policy_provenance));
    casters["note"] = string_from_view(plan.casters.note);
    result["casters"] = casters;

    // The follow rule.
    Dictionary follow;
    follow["cell_size_m"] = plan.follow.cell_size_m;
    follow["captured_eye"] = push_vec(plan.follow.captured_eye);
    follow["captured_centre"] = push_vec(plan.follow.captured_centre);
    follow["captured_cell_reproduces_matrix"] = plan.follow.captured_cell_reproduces_matrix;
    follow["sun_match_dot"] = plan.follow.sun_match_dot;
    follow["captured_provenance"] =
        string_from_view(jc_provenance_name(plan.follow.captured_provenance));
    follow["composition_provenance"] =
        string_from_view(jc_provenance_name(plan.follow.composition_provenance));
    follow["note"] = string_from_view(plan.follow.note);
    result["follow"] = follow;

    // The mask consumption parameters + the uniform declared/gap scan
    // (declared-only, never invented).
    Ref<Shader> shader = load_plan_shader(kShadowShader);
    Dictionary overlay;
    overlay["family"] = string_from_view(plan.overlay.family);
    overlay["shader"] = string_from_view(plan.overlay.shader);
    overlay["blend_policy"] = string_from_view(plan.overlay.blend_policy);
    overlay["sample_channel"] = string_from_view(plan.overlay.sample_channel);
    overlay["bilinear"] = plan.overlay.bilinear;
    overlay["clamp_to_edge"] = plan.overlay.clamp_to_edge;
    overlay["receiver_depth_compare"] = plan.overlay.receiver_depth_compare;
    overlay["mask_term_base"] = plan.overlay.mask_term_base;
    overlay["mask_term_scale"] = plan.overlay.mask_term_scale;
    overlay["overlay_blend"] = string_from_view(plan.overlay.overlay_blend);
    Array wanted;
    for (const std::string_view name : plan.overlay.wanted_uniforms) {
        wanted.push_back(string_from_view(name));
    }
    overlay["wanted"] = wanted;
    overlay["declared"] = declared_uniforms(shader);
    overlay["gaps"] = shadow_uniform_gaps(shader);
    overlay["provenance"] = string_from_view(jc_provenance_name(plan.overlay.provenance));
    overlay["note"] = string_from_view(plan.overlay.note);
    result["overlay"] = overlay;

    result["hash"] = static_cast<int64_t>(jc_shadow_mask_plan_hash());
    return result;
}

Dictionary JCMaterialBuilder::build_vegetation_material(const String &family,
                                                        const Ref<Texture2D> &diffuse_texture,
                                                        const Ref<Texture2D> &normal_texture,
                                                        bool diffuse_missing, bool normal_missing) {
    // The W2.6 vegetation material: the section 5.7 family mapped into the two
    // translated jc_vegetation_* shaders. Only uniforms the shader declares are
    // ever set; the gdshader files are never edited. Structured result on every
    // path (the W2.1 contract).
    Dictionary result;
    result["material"] = Variant();
    result["built"] = false;
    result["kind"] = String("standard");
    const CharString family_utf8 = family.utf8();
    const std::string_view family_view(family_utf8.get_data(),
                                       static_cast<std::size_t>(family_utf8.length()));
    const JcMaterialShaderPlan &plan = jc_material_plan_for_name(family_view);
    result["family"] = string_from_view(plan.family);
    result["shader"] = string_from_view(plan.shader);
    result["blend_policy"] = string_from_view(jc_material_blend_policy_name(plan.blend));
    result["blend_provenance"] = string_from_view(jc_provenance_name(plan.blend_provenance));
    result["provenance"] = string_from_view(jc_provenance_name(plan.mapping_provenance));
    result["reason"] = String();
    result["notes"] = Array();
    if (plan.shader.empty()) {
        result["reason"] = String("no translated shader for family ") + family +
                           String(" (labelled StandardMaterial3D fallback)");
        return result;
    }
    Ref<Shader> shader = load_plan_shader(plan.shader);
    if (!shader.is_valid()) {
        result["reason"] =
            String("shader resource failed to load: ") + string_from_view(plan.shader);
        return result;
    }
    Ref<ShaderMaterial> material;
    material.instantiate();
    material->set_shader(shader);

    Array notes;
    set_terrain_sampler(material, shader, "texture_diffuse", diffuse_texture, diffuse_missing,
                        notes);
    if (shader_has_uniform(shader, "texture_normal")) {
        set_terrain_sampler(material, shader, "texture_normal", normal_texture, normal_missing,
                            notes);
    }
    // Native per-instance/per-draw constants (the guest c4/c16 values are
    // per-draw; white is the documented native default).
    if (shader_has_uniform(shader, "instance_color")) {
        material->set_shader_parameter(String("instance_color"), Color(1.0f, 1.0f, 1.0f, 1.0f));
    }
    if (shader_has_uniform(shader, "light_color")) {
        material->set_shader_parameter(String("light_color"), Color(1.0f, 1.0f, 1.0f, 1.0f));
    }
    const JcTerrainSunConstants &sun = jc_terrain_sun_constants();
    set_terrain_vec3(material, shader, "sun_ambient", sun.ambient, notes);
    set_terrain_vec3(material, shader, "sun_diffuse", sun.diffuse, notes);
    set_terrain_vec3(material, shader, "sun_to_world", sun.to_sun, notes);

    material->set_meta(StringName("material_provenance"),
                       string_from_view(jc_provenance_name(plan.mapping_provenance)));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
    material->set_meta(StringName("vegetation_family"), string_from_view(plan.family));
    material->set_meta(StringName("blend_policy"),
                       string_from_view(jc_material_blend_policy_name(plan.blend)));
    material->set_meta(StringName("blend_provenance"),
                       string_from_view(jc_provenance_name(plan.blend_provenance)));

    result["material"] = material;
    result["built"] = true;
    result["kind"] = String("shader");
    result["notes"] = notes;
    return result;
}

Dictionary JCMaterialBuilder::vegetation_material_report() {
    // The W2.6 material half: per family the shader, its DECLARED uniform list
    // (read from the shader, never invented), the uniforms the plan sets, the
    // gaps, and the native LOD/fallback lists from the pure plan. Deterministic;
    // loads only the jc_vegetation_* shaders.
    Dictionary result;
    result["provenance"] = String("native");
    result["evidence"] = String("§5.7 vegetation families; §5.8 records/placement");
    result["gaps"] = Array();

    struct FamilyRow {
        const char *family;
        const char *shader;
        std::array<const char *, 6> set;
        std::size_t set_count;
    };
    const FamilyRow rows[] = {
        {"VegetationBump",
         "res://shaders/jc_vegetation_bump.gdshader",
         {"texture_diffuse", "texture_normal", "sun_ambient", "sun_diffuse", "sun_to_world",
          "instance_color"},
         6},
        {"VegetationTex1A",
         "res://shaders/jc_vegetation_tex1a.gdshader",
         {"texture_diffuse", "light_color"},
         2},
        {"VegetationDetailVertexColors",
         "res://shaders/jc_diffuse.gdshader",
         {"texture_diffuse"},
         1},
    };

    Array families;
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    auto mix = [&hash](std::string_view text) {
        for (const char character : text) {
            hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
            hash *= 0x100000001b3ULL;
        }
    };
    for (const FamilyRow &row : rows) {
        Dictionary entry;
        entry["family"] = String(row.family);
        entry["shader"] = String(row.shader);
        Ref<Shader> shader = load_plan_shader(row.shader);
        const Array declared = declared_uniforms(shader);
        entry["declared_uniforms"] = declared;
        Array set_list;
        Array gaps;
        for (std::size_t i = 0; i < row.set_count; ++i) {
            const String name(row.set[i]);
            if (shader_has_uniform(shader, row.set[i])) {
                set_list.push_back(name);
            } else {
                gaps.push_back(name);
            }
        }
        entry["set_uniforms"] = set_list;
        entry["gaps"] = gaps;
        Array declared_not_set;
        for (int64_t i = 0; i < declared.size(); ++i) {
            const String name = declared[i];
            if (!set_list.has(name)) {
                declared_not_set.push_back(name);
            }
        }
        entry["declared_not_set"] = declared_not_set;
        entry["uniform_count"] = declared.size();
        families.push_back(entry);
        mix(row.family);
        for (int64_t i = 0; i < declared.size(); ++i) {
            const String name = declared[i];
            const CharString utf8 = name.utf8();
            mix(std::string_view(utf8.get_data(), static_cast<std::size_t>(utf8.length())));
        }
    }
    // The shader-less families stay labelled fallbacks (never fabricated).
    Array fallbacks;
    fallbacks.push_back(String("VegetationTex1: PS95 deferred pending COLOR0 capture (§5.7)"));
    fallbacks.push_back(String("VegetationFoliageBillboard: billboard VS unknown; CPU card "
                               "expansion lives in the vegetation plan (§5.7)"));
    result["families"] = families;
    result["fallbacks"] = fallbacks;

    Array lods;
    for (const just_godot::JcVegetationLodRule &rule : jc_vegetation_lod_rules()) {
        Dictionary entry;
        entry["kind"] = string_from_view(rule.kind);
        entry["begin_m"] = rule.begin_m;
        entry["end_m"] = rule.end_m;
        entry["fade"] = rule.fade;
        entry["provenance"] = string_from_view(jc_provenance_name(rule.provenance));
        entry["note"] = string_from_view(rule.note);
        lods.push_back(entry);
        mix(rule.kind);
    }
    result["lod_rules"] = lods;

    Array aliases;
    for (const just_godot::JcVegetationFallbackAlias &alias : jc_vegetation_fallback_aliases()) {
        Dictionary entry;
        entry["missing"] = string_from_view(alias.missing);
        entry["preferred"] = string_from_view(alias.preferred);
        entry["secondary"] = string_from_view(alias.secondary);
        entry["reason"] = string_from_view(alias.reason);
        aliases.push_back(entry);
        mix(alias.missing);
        mix(alias.preferred);
    }
    result["fallback_aliases"] = aliases;
    result["hash"] = static_cast<int64_t>(hash);
    return result;
}

} // namespace godot
