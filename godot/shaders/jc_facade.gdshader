// jc_facade.gdshader — Facade env-cube family, plain (M13 family 3).
//
// Replaces: Facade — guest VS0/PS1; FacadeVertexColors — guest VS6/PS7.
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — Facade: `body=2*d*irr`;
//     `mix(body,cube,d.a)`; unnormalized-V reflect quirk. FacadeVertexColors:
//     `body=2*d*irr*COLOR0`; `mix(body,cube,d.a)`.
//   - jcause native translations: remaster/shaders/mesh_facade_plain.frag
//     (PS1, "the plain pair") and mesh_facade_vc_plain.frag (PS7, PS1 body
//     term plus the COLOR0 multiply and the same s2 env-cube lerp).
//   - Env cube capture: §5.7 — record 4021725589 in pc3.arc, 128² DXT1
//     six-face cube; guest object 0x2018daf0; face0 MD5 begins e9d64222;
//     shared by Window PS59 s1, Chrome PS49 s2 and FacadeBump s2.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Env cube: samplerCube bound to the decoded record 4021725589 above.
//
// Native / fallback (labelled, not decoded):
//   - irr: per-draw engine irradiance mapped from the decoded sun (same
//     mapping as the rest of the lit families): Ambient + Diffuse*max(N.L,0).
//   - use_vertex_color = 1 selects FacadeVertexColors (PS7 COLOR0 multiply);
//     plain Facade (PS1) draws set 0 (Godot's COLOR default for meshes
//     without a color stream is not guaranteed — frontend verify).
//   - Reflect quirk: the guest reflected with an unnormalized V (§5.7).
//     reflect() is linear in I, so normalized and unnormalized V give the
//     same direction; the normalized form here is direction-equivalent
//     (native note, not a value change).
//   - The env cube texture itself is runtime wiring: bind the decoded
//     record 4021725589 (128² DXT1 six-face) to env_cube. The unbound
//     sampler default is engine-defined (native fallback; frontend
//     verify).
//   - Output alpha: not decoded for PS1/PS7 → opaque, no ALPHA write
//     (native; keeps the depth-writing pipeline). FacadeBump's
//     LightColor.w alpha lives in jc_facade_bump.gdshader.
//   - PS1/PS7 s1 shadow taps are runtime shadow-stage inputs (deferred);
//     the decoded body term does not consume them (§5.7 formulas above).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DiffuseTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
// s2 env cube: decoded record 4021725589, 128² DXT1 six-face (§5.7).
uniform samplerCube env_cube;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// 1 = FacadeVertexColors (PS7 COLOR0 multiply); 0 = Facade (PS1).
uniform float use_vertex_color = 0.0;

varying vec3 v_world_pos;
varying vec3 v_world_normal;
varying vec3 v_eye;

void vertex() {
	v_world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	// Uniform-scale assumption for the normal basis (native approximation).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
	// Camera world position = translation column of the view→world matrix.
	v_eye = INV_VIEW_MATRIX[3].xyz;
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	if (use_vertex_color > 0.5) {
		// FacadeVertexColors (PS7): `body=2*d*irr*COLOR0` (§5.7).
		d *= COLOR;
	}

	float ndl = max(dot(normalize(v_world_normal), sun_to_world), 0.0);
	vec3 irr = sun_ambient + sun_diffuse * ndl;

	// `body=2*d*irr`; `mix(body,cube,d.a)` (§5.7).
	vec3 body = 2.0 * d.rgb * irr;
	vec3 view_dir = normalize(v_eye - v_world_pos);
	vec3 reflect_dir = reflect(-view_dir, normalize(v_world_normal));
	vec3 cube = texture(env_cube, reflect_dir).rgb;
	vec3 color = mix(body, cube, d.a);

	ALBEDO = color;
}