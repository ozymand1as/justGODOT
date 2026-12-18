#include "extension/material_builder.hpp"

#include "extension/material_plan.hpp"
#include "extension/texture_bridge.hpp"

#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/string_name.hpp>

#include <string>
#include <string_view>

// ---------------------------------------------------------------------------
// Godot-facing builder implementation. See material_builder.hpp for the
// contract and material_plan.hpp for the pure plan it consumes.
// ---------------------------------------------------------------------------

namespace godot {

using just_godot::jc_material_blend_policy_name;
using just_godot::jc_material_plan_for_name;
using just_godot::jc_material_plan_table;
using just_godot::jc_material_plan_table_hash;
using just_godot::jc_provenance_name;
using just_godot::JcMaterialShaderPlan;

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

} // namespace

void JCMaterialBuilder::_bind_methods() {
    ClassDB::bind_static_method("JCMaterialBuilder", D_METHOD("material_plan"),
                                &JCMaterialBuilder::material_plan);
    ClassDB::bind_static_method("JCMaterialBuilder",
                                D_METHOD("build_shader_material", "material_name",
                                         "diffuse_texture", "diffuse_missing", "normal_texture",
                                         "env_cube"),
                                &JCMaterialBuilder::build_shader_material);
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

} // namespace godot
