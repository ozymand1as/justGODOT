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
    //                            provenance, note, pass {blend, depth_write,
    //                            depth_test, cull_mode, sort_layer,
    //                            render_priority, winding + per-aspect
    //                            provenance and note} } }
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

    // --- W2.8 pass/alpha policy ---------------------------------------------
    //
    // Godot 4.4's ShaderMaterial exposes no runtime render_mode: the blend,
    // depth and cull state is fixed by the shader source, and the 17
    // godot/shaders/*.gdshader files are decoded evidence that is never
    // edited. The runtime API does expose Material.render_priority and shader
    // parameters (the jc_diffuse cutoff), so build_shader_material applies
    // those and reports the rest as deferred shader-level policy.

    // Builds a StandardMaterial3D fallback carrying the full W2.8 policy the
    // BaseMaterial3D API allows: cull_mode, depth draw mode, depth test flag,
    // transparency mode (disabled / alpha scissor / alpha), blend mode
    // (mix / add), alpha scissor threshold, render_priority and the
    // vertex-colour flag. Used by callers that keep the documented
    // StandardMaterial3D fallback; build_shader_material keeps its existing
    // contract (material null when no shader maps).
    // Returns a Dictionary: "material" (StandardMaterial3D), "built" true,
    // "kind" "standard", the plan labels, "pass_policy" (the same shape as
    // the shader builder's), "reason" and "notes".
    static Dictionary build_standard_material(const String &material_name,
                                              const Ref<Texture2D> &diffuse_texture,
                                              bool diffuse_missing);

    // The W2.8 pass policy report for tests/UI: one row per section 5.7 family
    // with the pure policy (blend/depth/cull/sort/priority/winding and
    // provenance), the shader render_mode readback (declared tokens parsed
    // from the loaded shader source), the runtime-applied list, the deferred
    // shader-level list and the mismatch list. Also carries the jc_shadow_mask
    // caster policy (W2.5 consistency) and the no-.gdshader-edits assertion.
    // Deterministic; loads each distinct mapped shader once.
    static Dictionary pass_policy_report();

    // --- W2.2 terrain materials (jc_terrain_ps11 / jc_terrain_detail_overlay) ---
    //
    // Same contract as build_shader_material: structured results, missing
    // textures stand the diagnostic 8x8 checker in (provenance "fallback"),
    // only uniforms the shader declares are ever set (the plan's decoded
    // constants come from extension/terrain_material_plan.hpp). MAIN THREAD
    // ONLY.
    //
    // Builds the Terrain row material (jc_terrain_ps11, docs/decoding-
    // reference.md section 5.2): texture_base (per-chunk DXT1), texture_detail
    // (record 3939513569, wrapped 8x per chunk) and texture_weight (per-chunk
    // DXT5) plus the decoded sun/immediate uniforms. The *_missing flags mark
    // the slots whose bytes did not resolve (checker + note, never a crash);
    // a null texture without its flag is reported as a gap note.
    // Returns the same Dictionary shape as build_shader_material.
    static Dictionary build_terrain_ps11_material(const Ref<Texture2D> &base_texture,
                                                  const Ref<Texture2D> &weight_texture,
                                                  const Ref<Texture2D> &detail_texture,
                                                  bool base_missing, bool weight_missing,
                                                  bool detail_missing);

    // Builds the TerrainDetailHighEnd row material (jc_terrain_detail_overlay,
    // docs/decoding-reference.md section 5.6): texture_overlay (record
    // 1263544629, runtime mip2) and the shadow_mask sampler (a white 1x1 is
    // bound when shadow_mask is null — the captured mask state is 99.57%
    // white, so the mask term stays at its captured value; native fallback).
    // color4_x is the guest COLOR4.x second-colour-stream value (Godot has no
    // second COLOR built-in; the uniform is the documented native fallback).
    // Returns the same Dictionary shape as build_shader_material.
    static Dictionary build_terrain_overlay_material(const Ref<Texture2D> &overlay_texture,
                                                     const Ref<Texture2D> &shadow_mask,
                                                     bool overlay_missing, float color4_x);

    // The W2.2 terrain render report for tests/UI: the terrain plan table
    // (per-family disposition: shader, blend, texture slots with record ids
    // and uv scales, vertex-colour flags, decoded constants), the uniform-
    // gap scan (plan-wanted uniforms vs what each gdshader declares —
    // declared-only, never invented), the sun/atmosphere seam (decoded §5.2
    // sun, native §5.10 sky constants, DirectionalLight3D setup) and the
    // canonical hash. Deterministic; loads only the two terrain shaders.
    static Dictionary terrain_render_report();

    // --- W2.3 sky setup report + W2.4 water material (jc_water) --------------
    //
    // Same contract as the terrain builders: structured results, missing
    // textures stand the diagnostic 8x8 checker in (provenance "fallback"),
    // only uniforms the shader declares are ever set. MAIN THREAD ONLY.

    // W2.4: builds the jc_water ShaderMaterial (jc_water.gdshader, docs/
    // decoding-reference.md section 5.5): texture_detail (the t3 record
    // 2815089603 detail/foam sampler), the decoded c8/c9 fresnel constants
    // (extension/water_render_plan.hpp pins them) and reflection_enabled = 0
    // (the frame-4230 verdict: t1 = 0 at draw; the planar pass is default
    // off, measured worse). texture_reflection is deliberately NOT bound
    // (the shader gates the tap; an unbound sampler never contributes).
    // Returns the same Dictionary shape as build_shader_material.
    static Dictionary build_water_material(const Ref<Texture2D> &detail_texture,
                                           bool detail_missing);

    // --- W2.5 shadow mask (jc_shadow_mask) --------------------------------------
    //
    // Same contract as the terrain builders: structured results, only uniforms
    // the shader declares are ever set. MAIN THREAD ONLY.

    // Builds the jc_shadow_mask caster coverage material (docs/decoding-
    // reference.md §5.6): coverage_color black for the caster draws, white
    // when white_writer is true (the captured 41 white writers). The shader is
    // the caster-side coverage write and declares exactly that one uniform;
    // the mask sampler/receiver matrix is not settable through it (the
    // consumer tap is deferred to the terrain-detail overlay wiring). Returns
    // the same Dictionary shape as build_shader_material.
    static Dictionary build_shadow_mask_material(bool white_writer);

    // The W2.5 shadow-mask report for tests/UI: the captured target (1024^2
    // X8R8G8B8, white clear, coverage colours, 99.57%/1,312/bbox/FNV), the
    // exact receiver UV rows + extents + depth, the decoded c13 to-sun and
    // the native light basis, the orthographic projection mapping, the caster
    // census (41+41+23+6 = 111) + native policy, the 64 m follow rule, the mask
    // consumption parameters and the uniform declared/gap scan against
    // jc_shadow_mask.gdshader (declared-only, never invented). Deterministic;
    // loads only jc_shadow_mask.gdshader.
    static Dictionary shadow_render_report();

    // --- W2.6 vegetation materials (jc_vegetation_bump / jc_vegetation_tex1a) -
    //
    // Same contract as the terrain builders: structured results, missing
    // textures stand the diagnostic 8x8 checker in (provenance "fallback"),
    // only uniforms the shader declares are ever set. MAIN THREAD ONLY.
    //
    // Builds one vegetation ShaderMaterial for a section 5.7 family name
    // ("VegetationBump" -> jc_vegetation_bump.gdshader, "VegetationTex1A" ->
    // jc_vegetation_tex1a.gdshader; "VegetationTex1"/"VegetationFoliageBillboard"
    // answer the labelled StandardMaterial3D fallback). The decoded sun
    // constants are set on the bump family; instance_color/light_color stay at
    // their native white defaults. Returns the same Dictionary shape as
    // build_shader_material.
    static Dictionary build_vegetation_material(const String &family,
                                                const Ref<Texture2D> &diffuse_texture,
                                                const Ref<Texture2D> &normal_texture,
                                                bool diffuse_missing, bool normal_missing);

    // The W2.6 vegetation material report for tests/UI: per family the shader
    // path, the shader's DECLARED uniform list, the uniforms the plan sets, the
    // gaps (declared but not set, and wanted but not declared), the native
    // blend/cutout carry-overs and the LOD/fallback lists from
    // extension/vegetation_plan.hpp. Deterministic; loads only the two
    // jc_vegetation_* shaders.
    static Dictionary vegetation_material_report();

    // The W2.3 sky/atmosphere setup report for tests/UI: the native §5.10
    // constants (jc_sky_atmosphere_constants), the fog mapping (the §5.10
    // law evaluated at the pinned native inputs, landing on Godot 4.4
    // FOG_MODE_DEPTH begin/end), the ProceduralSkyMaterial colour mapping
    // (native), the ambient source, the DirectionalLight3D setup + basis
    // (the -Z emission convention) and the representability gaps (sun disc/
    // glow, the per-normal ambient mix). Deterministic; loads no shaders.
    static Dictionary sky_setup_report();

    // W2.4: the water render report for tests/UI: the geometry plan (§5.5
    // captured grid + clipmap rule, decoded), the native scene coverage
    // rule, the t3 texture plan (record 2815089603), the uniform
    // declared/set/gap scan against jc_water.gdshader (declared-only, never
    // invented; the W2.1 vertex-colour gap and the deferred shore foam are
    // reported, not fixed) and the canonical jc_water_render_plan_hash().
    // Deterministic; loads only jc_water.gdshader.
    static Dictionary water_render_report();
};

} // namespace godot
