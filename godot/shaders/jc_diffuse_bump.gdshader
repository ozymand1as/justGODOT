// jc_diffuse_bump.gdshader — DiffuseBump lit family (M13 family 2).
//
// Replaces: DiffuseBump — guest VS24/PS25 (NormalMapping, slot1 inferred);
// DiffuseVertexColorsBump — guest VS33/PS34 (confirmed capture).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — DiffuseBump
//     `2*d*(Ambient+Diffuse*ndl+LightColor)`, alpha `clamp(2*d.a*
//     LightColor.w)`; DiffuseVertexColorsBump `2*d*irr*COLOR3`, same alpha
//     clamp, confirmed capture.
//   - jcause native translations: remaster/shaders/mesh_diffuse_bump.frag
//     (PS25) and mesh_diffuse_vc.frag (PS34: `dp3_sat r0, t1_bx2, v1_bx2`,
//     normal-texel 2×texel−1 decode, no +LightColor term, COLOR3 credit).
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - rev1w = 1 (guest c2.w) and rev2w = 0 (guest c3.w) as captured
//     (remaster renderer: "rev.x (rev1w) is 1 as captured (c2.w). rev.y
//     (rev2w) was 0 (c3.w) at the capture").
//
// Native / fallback (labelled, not decoded):
//   - ndl: the guest dotted the decoded normal texel (2×texel−1) with the
//     per-vertex ENCODED tangent-space light basis (oD1, 0.5*dot+0.5).
//     Godot has no encoded-basis stream, so this translation perturbs the
//     geometric normal with the normal map via the mesh tangent frame and
//     dots it with the decoded surface-to-sun direction (native
//     approximation; the encoded-basis path stays a runtime concern).
//     Meshes without a tangent basis fall back to the geometric normal.
//   - light_color = guest c16 LightColor (oD0); native default white (the
//     frame-4230 capture pushed (0,0,0) — remaster renderer comment).
//   - shadow_occlusion: PS34's shadow factor (rev1w - rev2w*shadow) takes
//     its occlusion input from the runtime shadow stage (deferred); the
//     captured rev2w = 0 keeps the term at rev1w regardless.
//   - vertex_color_bump = 1 selects DiffuseVertexColorsBump (PS34);
//     0 selects DiffuseBump (PS25).
//   - Output alpha: decoded `clamp(2*d.a*LightColor.w)` is kept as a
//     comment; LightColor.w = 1.0 per the remaster renderer, so no ALPHA
//     write (opaque pipeline). Re-enable at wiring time if needed.

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse, s1 normal map (guest NormalMap), both at the diffuse UV
// (§5.7 slot layout). Data textures: no sRGB decode in the guest program.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
uniform sampler2D texture_normal : filter_linear, repeat_enable;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest per-draw constants (native defaults where not decoded).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);
// Shadow factor constants as captured (c2.w / c3.w; remaster renderer).
uniform float rev1w = 1.0;
uniform float rev2w = 0.0;
// Runtime shadow input (deferred wiring); rev2w = 0 captures make it inert.
uniform float shadow_occlusion = 0.0;

// 0 = DiffuseBump (PS25), 1 = DiffuseVertexColorsBump (PS34).
uniform float vertex_color_bump = 0.0;

varying vec3 v_world_normal;
varying vec3 v_tangent_world;
varying vec3 v_binormal_world;

void vertex() {
	// Vertex data is model space (Godot 4.4 spatial shader reference);
	// transform the tangent frame to world with the model matrix
	// (uniform-scale assumption, native approximation).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
	v_tangent_world = (MODEL_MATRIX * vec4(TANGENT, 0.0)).xyz;
	v_binormal_world = (MODEL_MATRIX * vec4(BINORMAL, 0.0)).xyz;
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	// Native 2×texel−1 normal decode (remaster mesh_diffuse_vc.frag
	// "the same 2*texel-1 decode of the normal texel").
	vec3 tn = 2.0 * texture(texture_normal, UV).rgb - 1.0;

	vec3 n = normalize(v_world_normal);
	// Tangent-frame perturbation with a geometric-normal fallback when the
	// mesh carries no tangent basis (native fallback, labelled).
	if (dot(v_tangent_world, v_tangent_world) > 1e-6
			&& dot(v_binormal_world, v_binormal_world) > 1e-6) {
		n = normalize(v_tangent_world * tn.x
			+ v_binormal_world * tn.y
			+ n * tn.z);
	}

	float ndl = clamp(dot(n, sun_to_world), 0.0, 1.0);
	float shadow_factor = rev1w - rev2w * shadow_occlusion;

	vec3 color;
	if (vertex_color_bump > 0.5) {
		// DiffuseVertexColorsBump (PS34): `2*d*irr*COLOR3`; NO +LightColor
		// term (oD0.rgb here is COLOR3, credited to the diffuse multiply —
		// remaster mesh_diffuse_vc.frag).
		vec3 irr = sun_ambient + sun_diffuse * ndl * shadow_factor;
		color = 2.0 * d.rgb * irr * COLOR.rgb;
	} else {
		// DiffuseBump (PS25): `2*d*(Ambient+Diffuse*ndl+LightColor)`.
		color = 2.0 * d.rgb * (sun_ambient + sun_diffuse * ndl + light_color.rgb);
	}

	ALBEDO = color;
	// Decoded alpha (both variants): clamp(2*d.a*LightColor.w) (§5.7).
	// LightColor.w = 1.0 per the remaster renderer → opaque pipeline;
	// write `ALPHA = clamp(2.0 * d.a * light_color.a, 0.0, 1.0);` at wiring
	// time if a draw needs per-draw alpha.
}