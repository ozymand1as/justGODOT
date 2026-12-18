// jc_window.gdshader — Window env-cube family (M13 family 3).
//
// Replaces: Window — guest VS58/PS59; env cube s1. PS59 has NO shadow tap.
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — Window:
//     `f*body+(1-f)*(cube*DiffuseLight)+2*spec*d.a`;
//     `spec=2*diffuseScalar*ndh^20*LightColor`; alpha `clamp(cube_a*
//     LightColor.w)`. Fresnel (§5.7): `g=(1+d)^2` with
//     `d=dot(normalize(world-eye),n)`; `f=1-(g^2+(1-g^2)*0.05)`;
//     `body=2*d*(oD0+Ambient)`; `cube_a=(1-clamp01(f))*d.a+d.a`.
//   - jcause native translation: remaster/shaders/mesh_window.frag — full
//     PS59 op order (mov_sat r0.a / mad cube.a' / add oD0+Ambient /
//     mul_x2 body / mul cube*DiffuseLight / mul_x2 addend / lrp with
//     UNSATURATED f / add), out alpha `clamp(cube_a * LightColor.w)`,
//     ps_1.1 output saturation on alpha only.
//   - Env cube capture: §5.7 — Window PS59 s1 = record 4021725589
//     (SphereMap texunit 1, remaster mesh_window.frag header).
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790): ambient c0, diffuse c1, light dir
//     c17, LightColor c16, live camera eye.
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Fresnel constants 0.05 and the exponents 20 (§5.7).
//   - Env cube record 4021725589, 128² DXT1 six-face (§5.7).
//
// Native / fallback (labelled, not decoded):
//   - light_color = guest c16 LightColor (oD0); was (0,0,0) at the
//     frame-4230 capture (remaster renderer comment); native default white,
//     .rgb enters body, .w scales the output alpha.
//   - diffuse_scalar: guest VS58 computed the spec term into oD1.rgb
//     (2*diffuseScalar*ndh^20*LightColor, §5.7); the VS58 diffuseScalar
//     source is not decoded → native default 1.0. ndh is computed here
//     from the decoded sun and the live eye (decoded structure kept).
//   - f is used UNSATURATED in the lerp and clamped only for cube_a
//     (remaster mesh_window.frag: "f = oD1.w UNSATURATED").
//   - No shadow tap (PS59, §5.7 / remaster header).
//   - Window writes ALPHA (cube alpha is meaningful glass) → Godot routes
//     it to the transparent pipeline; native cutoff-vs-blend routing is a
//     material-level choice at wiring time (godot/shaders/README.md).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DiffuseTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
// s1 env cube: decoded record 4021725589, 128² DXT1 six-face (§5.7).
uniform samplerCube env_cube;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest per-draw constants (native defaults where not decoded).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);
// VS58 diffuseScalar source not decoded → native default (see header).
uniform float diffuse_scalar = 1.0;

varying vec3 v_world_pos;
varying vec3 v_world_normal;
varying vec3 v_eye;

void vertex() {
	v_world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	// Uniform-scale assumption for the normal basis (native approximation).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
	v_eye = INV_VIEW_MATRIX[3].xyz;
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	vec3 n = normalize(v_world_normal);

	// §5.7 fresnel: d=dot(normalize(world-eye),n); g=(1+d)^2;
	// f=1-(g^2+(1-g^2)*0.05). f stays UNSATURATED for the lerp.
	float fd = dot(normalize(v_world_pos - v_eye), n);
	float g = (1.0 + fd) * (1.0 + fd);
	float f = 1.0 - (g * g + (1.0 - g * g) * 0.05);

	// `body=2*d*(oD0+Ambient)` (§5.7; remaster: add t2, v0, c0).
	vec3 body = 2.0 * d.rgb * (light_color.rgb + sun_ambient);
	// `cube*DiffuseLight` (§5.7; remaster: mul t1, c1).
	vec3 view_dir = normalize(v_eye - v_world_pos);
	vec3 reflect_dir = reflect(-view_dir, n);
	vec3 cube_dl = texture(env_cube, reflect_dir).rgb * sun_diffuse;
	// `spec=2*diffuseScalar*ndh^20*LightColor` (§5.7, VS58 oD1 equivalent);
	// addend `2*spec*d.a` (remaster: mul_x2 t2, v1, t0.a).
	vec3 h = normalize(sun_to_world + view_dir);
	float ndh = max(dot(n, h), 0.0);
	vec3 spec = 2.0 * diffuse_scalar * pow(ndh, 20.0) * light_color.rgb;
	// `f*body+(1-f)*(cube*DiffuseLight)+2*spec*d.a` (§5.7; lrp with
	// unsaturated f).
	vec3 color = f * body + (1.0 - f) * cube_dl + 2.0 * spec * d.a;

	ALBEDO = color;
	// `cube_a=(1-clamp01(f))*d.a+d.a`; out alpha `clamp(cube_a*LightColor.w)`
	// (§5.7; remaster: ps_1.1 output saturation clamps alpha to [0,1]).
	float cube_a = (1.0 - clamp(f, 0.0, 1.0)) * d.a + d.a;
	ALPHA = clamp(cube_a * light_color.a, 0.0, 1.0);
}