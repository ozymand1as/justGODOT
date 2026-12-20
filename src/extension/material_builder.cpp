#include "extension/material_builder.hpp"

#include "extension/material_plan.hpp"
#include "extension/terrain_material_plan.hpp"
#include "extension/texture_bridge.hpp"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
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

// ---------------------------------------------------------------------------
// Godot-facing builder implementation. See material_builder.hpp for the
// contract and material_plan.hpp for the pure plan it consumes.
// ---------------------------------------------------------------------------

namespace godot {

using just_godot::jc_directional_light_setup;
using just_godot::jc_material_blend_policy_name;
using just_godot::jc_material_plan_for_name;
using just_godot::jc_material_plan_table;
using just_godot::jc_material_plan_table_hash;
using just_godot::jc_provenance_name;
using just_godot::jc_sky_atmosphere_constants;
using just_godot::jc_terrain_layer_channel_offset;
using just_godot::jc_terrain_plan_for_name;
using just_godot::jc_terrain_plan_table;
using just_godot::jc_terrain_plan_table_hash;
using just_godot::jc_terrain_sun_constants;
using just_godot::JcDirectionalLightSetup;
using just_godot::JcMaterialShaderPlan;
using just_godot::JcSkyAtmosphereConstants;
using just_godot::JcTerrainShaderPlan;
using just_godot::JcTerrainSunConstants;
using just_godot::JcTerrainTextureSlotPlan;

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

} // namespace

void JCMaterialBuilder::_bind_methods() {
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("material_plan"),
                                &JCMaterialBuilder::material_plan);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_shader_material", "material_name",
                                         "diffuse_texture", "diffuse_missing", "normal_texture",
                                         "env_cube"),
                                &JCMaterialBuilder::build_shader_material);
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

    // Blend policy (docs section 5.7): opaque and alpha-test write depth;
    // blend keeps depth test without write; additive uses SRC_ALPHA/ONE.
    // Godot 4.4's ShaderMaterial exposes no material-level blend/depth state
    // (its render state comes solely from the shader's render_mode flags, and
    // the translated shaders declare only cull_back/unshaded/fog_disabled —
    // they are decoded evidence and are never edited here), so non-opaque
    // policies are recorded on the material meta and in the report and land
    // as render_mode flags with W2.8 (pass/alpha policy). The in-shader
    // jc_diffuse cutoff is the one policy the shaders already encode. Never
    // faked at build time.
    switch (plan.blend) {
    case just_godot::JcMaterialBlendPolicy::Opaque:
        break;
    case just_godot::JcMaterialBlendPolicy::AlphaTest:
        if (shader_has_uniform(shader, "use_alpha_cutoff")) {
            material->set_shader_parameter(String("use_alpha_cutoff"), 1.0f);
            material->set_shader_parameter(String("alpha_cutoff"), plan.cutoff);
        } else {
            notes.push_back(String("alpha-test cutoff not applied (shader has no "
                                   "cutoff uniform); native cutoff 0.5 (§5.7), "
                                   "W2.8"));
        }
        break;
    case just_godot::JcMaterialBlendPolicy::AlphaBlend:
        notes.push_back(String("blend policy SRC_ALPHA/INVSRC_ALPHA, depth test "
                               "without write (§5.7): recorded; render_mode "
                               "flags land with W2.8; discard<0.004 deferred"));
        break;
    case just_godot::JcMaterialBlendPolicy::Additive:
        notes.push_back(String("blend policy SRC_ALPHA/ONE (§5.7): recorded; "
                               "render_mode flags land with W2.8; "
                               "discard<0.004 deferred"));
        break;
    }

    // Provenance meta (docs/implementation-plan.md 1.3): the family -> shader
    // mapping label, the shader path and the blend policy travel with the
    // material.
    material->set_meta(StringName("material_provenance"),
                       string_from_view(jc_provenance_name(plan.mapping_provenance)));
    material->set_meta(StringName("shader"), string_from_view(plan.shader));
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

} // namespace godot
