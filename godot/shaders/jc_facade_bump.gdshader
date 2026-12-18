// jc_facade_bump.gdshader — FacadeBump env-cube family (M13 family 3).
//
// Replaces: FacadeBump — guest VS10/PS11 (s2 cube, s3 normal);
// FacadeVertexColorsBump — guest VS14/PS15.
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — FacadeBump: `S=d*irr`;
//     `2*(1-d.a)*S+d.a*cube`; alpha `LightColor.w`; native PCF shadow
//     approximate. FacadeVertexColorsBump: FacadeBump + COLOR3; oT4 is an
//     unencoded dot, unlike FacadeBump.
//   - jcause native translations: remaster/shaders/mesh_facade.frag (PS11:
//     `S=d*irr`, `out = 2*S + D.a*(C - 2*S)`) and mesh_facade_vc.frag
//     (PS15: oT4 UNENCODED tangent-space light, v_vertex_color = COLOR3).
//   - FacadeBump slot3 normal: §5.7 — 512² DXT1 byte-identical to
//     urban_town_facades_bump.dds level0 (urban_arch_house_detail_new_bump
//     ruled out).
//   - Env cube capture: §5.7 — record 4021725589, 128² DXT1 six-face.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Env cube record 4021725589 (s2); normal map = urban_town_facades_bump
//     level0 (s3) per §5.7.
//
// Native / fallback (labelled, not decoded):
//   - ndl: same tangent-frame approximation as jc_diffuse_bump.gdshader
//     (guest dotted the decoded normal texel with the encoded basis; here
//     the TBN-perturbed world normal meets the decoded surface-to-sun
//     direction; geometric-normal fallback without a tangent basis).
//   - use_vertex_color = 1 selects FacadeVertexColorsBump (PS15 COLOR3
//     multiply); 0 selects FacadeBump (PS11). The PS15 oT4 "unencoded dot"
//     quirk (§5.7) lives in the guest VS light basis, which this
//     fragment-side translation does not carry (native note).
//   - light_color = guest c16 LightColor (oD0); native default white;
//     .w feeds the decoded output alpha.
//   - Output alpha: decoded `LightColor.w` = 1.0 per the remaster renderer
//     → no ALPHA write (opaque pipeline). Write
//     `ALPHA = light_color.a;` at wiring time if a draw needs it.
//   - Native PCF shadow is approximate (§5.7) and is a runtime shadow-stage
//     input (deferred); the decoded body term does not consume it.

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse, s3 normal (guest 512² DXT1 = urban_town_facades_bump.dds
// level0, §5.7), s2 cube. Data textures: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
uniform sampler2D texture_normal : filter_linear, repeat_enable;
// s2 env cube: decoded record 4021725589, 128² DXT1 six-face (§5.7).
uniform samplerCube env_cube;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest per-draw constants (native defaults where not decoded).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);

// 1 = FacadeVertexColorsBump (PS15); 0 = FacadeBump (PS11).
uniform float use_vertex_color = 0.0;

varying vec3 v_world_pos;
varying vec3 v_world_normal;
varying vec3 v_tangent_world;
varying vec3 v_binormal_world;
varying vec3 v_eye;

void vertex() {
	v_world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	// Uniform-scale assumption for the normal/tangent basis (native).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
	v_tangent_world = (MODEL_MATRIX * vec4(TANGENT, 0.0)).xyz;
	v_binormal_world = (MODEL_MATRIX * vec4(BINORMAL, 0.0)).xyz;
	// Camera world position = translation column of the view→world matrix.
	v_eye = INV_VIEW_MATRIX[3].xyz;
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	if (use_vertex_color > 0.5) {
		// FacadeVertexColorsBump (PS15): FacadeBump + COLOR3 (§5.7).
		d *= COLOR;
	}
	// Native 2×texel−1 normal decode (remaster mesh_facade.frag precedent).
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

	float ndl = max(dot(n, sun_to_world), 0.0);
	vec3 irr = sun_ambient + sun_diffuse * ndl;

	// `S=d*irr`; `2*(1-d.a)*S+d.a*cube` (§5.7; guest
	// `out = 2*S + D.a*(C - 2*S)`, remaster mesh_facade.frag).
	vec3 s = d.rgb * irr;
	vec3 view_dir = normalize(v_eye - v_world_pos);
	vec3 reflect_dir = reflect(-view_dir, n);
	vec3 cube = texture(env_cube, reflect_dir).rgb;
	vec3 color = 2.0 * (1.0 - d.a) * s + d.a * cube;

	ALBEDO = color;
	// Decoded alpha: `LightColor.w` (§5.7) = 1.0 per the remaster renderer
	// → opaque pipeline; write `ALPHA = light_color.a;` at wiring time if
	// a draw needs it.
}