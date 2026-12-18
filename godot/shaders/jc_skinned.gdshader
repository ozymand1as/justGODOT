// jc_skinned.gdshader — Skinned family (M13 family 4).
//
// Replaces: the 13 `*Skinned*` material names — 2,678 blocks; guest
// VS39/41/42/43/45/46/54 (§5.7).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — "13 *Skinned* names |
//     2,678 blocks; VS39/41/42/43/45/46/54 | native CPU skinning; 28 B
//     bump tangents open".
//   - docs/decoding-reference.md §2.1 generic decode rules — the skinned
//     families share the lit diffuse program structure (texel × irradiance
//     with the ps_1.1 mov_x2 output scale); the per-PS variants are not
//     separately decoded.
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2; terrain.hpp
//     kTerrainSunLight4230).
//
// Native / fallback (labelled, not decoded):
//   - Skinning: the original skinned on the CPU (§5.7); Godot 4 skins on
//     the GPU via SkinnedMeshInstance3D + Skeleton3D — a labelled native
//     policy change, not a decoded behaviour. This shader therefore
//     contains no skinning code: feed it a SkinnedMeshInstance3D and the
//     engine supplies skinned VERTEX/NORMAL.
//   - Formula: generic lit diffuse translation (native inference from the
//     §5.7 generic rules; the individual VS39..54 variants stay open).
//   - light_color = guest c16 LightColor (oD0); native default white;
//     .w is the decoded output alpha (= 1.0 per the remaster renderer →
//     no ALPHA write, opaque pipeline).
//   - The 28 B bump tangent question (§5.7) is open; no bump tap here.

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DiffuseTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest per-draw constants (native defaults where not decoded).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);
uniform vec4 instance_color = vec4(1.0, 1.0, 1.0, 1.0);

varying vec3 v_world_normal;

void vertex() {
	// Uniform-scale assumption for the normal basis (native approximation).
	// Skinned meshes: NORMAL arrives already skinned (GPU skinning).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);

	float ndl = max(dot(normalize(v_world_normal), sun_to_world), 0.0);
	vec3 irr = sun_ambient + sun_diffuse * ndl;

	// Generic lit diffuse shape (§5.7/§2.1): `2*d*irr*InstanceColor`.
	ALBEDO = 2.0 * d.rgb * irr * instance_color.rgb;
	// Decoded alpha = LightColor.w = 1.0 per the remaster renderer →
	// opaque pipeline (no ALPHA write; see header).
}