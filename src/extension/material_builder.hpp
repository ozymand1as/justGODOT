#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/texture.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

// ---------------------------------------------------------------------------
// W2.1 material system — Godot-side ShaderMaterial builder.
//
// Turns the pure plan (extension/material_plan.hpp) plus already-resolved
// textures into a ShaderMaterial, or reports why the StandardMaterial3D
// fallback stands. The 17 godot/shaders/*.gdshader files are the decoded
// composition evidence (docs/decoding-reference.md section 5.7;
// godot/shaders/README.md): this builder maps INTO them, never edits them,
// and only ever sets uniforms the shader actually declares.
//
// MAIN THREAD ONLY (creates Godot resources, plan sections 4.3/13.2). Every
// method is static and returns structured results instead of crashing or
// printing. Missing textures use the diagnostic checker (docs section 4.3,
// provenance "fallback"); an unmapped family keeps the caller's
// StandardMaterial3D with "native" provenance.
// ---------------------------------------------------------------------------

namespace godot {

class JCMaterialBuilder : public RefCounted {
    GDCLASS(JCMaterialBuilder, RefCounted)

protected:
    static void _bind_methods();

public:
    // The W2.1 mapping table as a Dictionary for tests/UI:
    //   "families":          { canonical family name: {
    //                            shader, blend_policy, blend_provenance,
    //                            cutoff, vertex_color_flags {color0, color1,
    //                            color3, basis}, env_cube, normal_slot,
    //                            provenance, note } }
    //   "fallback_families": names whose shader is "" (StandardMaterial3D)
    //   "family_count"/"mapped_count": table size and mapped-row count
    //   "hash":              jc_material_plan_table_hash()
    static Dictionary material_plan();

    // Builds one ShaderMaterial for one RBMDL material from the pure plan.
    // material_name:    the RBMDL material name (the plan lookup key).
    // diffuse_texture:  the resolved first-non-empty-slot texture (docs 4.3),
    //                   or null when nothing resolved.
    // diffuse_missing:  true when the slot resolved to nothing or failed to
    //                   decode: the diagnostic 8x8 checker stands in
    //                   (provenance "fallback", docs 4.3).
    // normal_texture:   the resolved bump-family normal-slot texture, or null.
    // env_cube:         the shared env-cube texture (record 4021725589,
    //                   docs 5.7), or null when not supplied.
    // Returns a Dictionary:
    //   "material":   ShaderMaterial, or null when built is false;
    //   "built":      true when a ShaderMaterial was created;
    //   "kind":       "shader" or "standard" (the caller keeps its
    //                 StandardMaterial3D fallback when not built);
    //   "family"/"shader"/"blend_policy"/"blend_provenance"/"provenance":
    //                 the plan row labels;
    //   "reason":     empty when built, otherwise why not;
    //   "notes":      Array of String — uniform gaps (a uniform the plan
    //                 wants but the shader does not expose), the env-cube
    //                 status and the blend-policy carry-overs. Only uniforms
    //                 the shader actually declares are ever set.
    static Dictionary build_shader_material(const String &material_name,
                                            const Ref<Texture2D> &diffuse_texture,
                                            bool diffuse_missing,
                                            const Ref<Texture2D> &normal_texture,
                                            const Ref<Texture> &env_cube);
};

} // namespace godot
