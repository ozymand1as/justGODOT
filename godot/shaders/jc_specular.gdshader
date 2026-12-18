// jc_specular.gdshader — Specular family (M13 family 3, §5.7 table row).
//
// Replaces: Specular — guest VS35/PS36 (inferred; Tex1Spec PS).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — Specular:
//     `body=2*d*irr`; `spec=2*diffuseScalar²*ndh^16*shadowF*LightColor`;
//     out `body+spec*d.a`.
//   - jcause native translation: remaster/shaders/mesh_specular.frag —
//     PS36 op order (shadow factor mad/add, `mad t2, v0, t1, c0` =
//     Ambient + oD0*shadowFactor, `mul t1, v1, t1` = spec*shadowFactor,
//     `mul_x2 t0, t0, t2` = 2*diffuse*irr, `mad r0, t1, t0.a, t0` =
//     body + spec*t0.a), out alpha `mov r0.a, v0.a` = LightColor.w.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Exponent 16 and the 2× scale (§5.7 spec formula).
//   - rev1w = 1 (guest c2.w) and rev2w = 0 (guest c3.w) as captured
//     (remaster renderer).
//
// Native / fallback (labelled, not decoded):
//   - diffuse_scalar: guest VS35 computed the spec term into oD1.rgb
//     (2*diffuseScalar²*ndh^16*LightColor, §5.7); the VS35 diffuseScalar
//     source is not decoded → native default 1.0. ndh is computed here
//     from the decoded sun and the live eye (decoded structure kept).
//   - Spec addend alpha: the guest scaled the addend by t0.a =
//     sat(2*diffuse.a*shadow.a); the shadow texel's alpha has no native
//     equivalent in the shared depth map, so the diffuse alpha alone is
//     used (remaster mesh_specular.frag APPROXIMATION note).
//   - shadow_occlusion: runtime shadow-stage input (deferred); the
//     captured rev2w = 0 keeps shadow_factor at rev1w = 1 regardless.
//   - light_color = guest c16 LightColor (oD0); native default white.
//   - Output alpha: decoded LightColor.w = 1.0 per the remaster renderer
//     → no ALPHA write (opaque pipeline); write `ALPHA = light_color.a;`
//     at wiring time if a draw needs it.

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
// VS35 diffuseScalar source not decoded → native default (see header).
uniform float diffuse_scalar = 1.0;
// Shadow factor constants as captured (c2.w / c3.w; remaster renderer).
uniform float rev1w = 1.0;
uniform float rev2w = 0.0;
// Runtime shadow input (deferred wiring); rev2w = 0 makes it inert.
uniform float shadow_occlusion = 0.0;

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

	float shadow_factor = rev1w - rev2w * shadow_occlusion;
	// `Ambient + oD0*shadowFactor` (PS36 mad t2, v0, t1, c0).
	vec3 irr = sun_ambient + light_color.rgb * shadow_factor;
	// `body=2*d*irr` (§5.7; mul_x2 t0, t0, t2).
	vec3 body = 2.0 * d.rgb * irr;
	// `spec=2*diffuseScalar²*ndh^16*shadowF*LightColor` (§5.7).
	vec3 view_dir = normalize(v_eye - v_world_pos);
	vec3 h = normalize(sun_to_world + view_dir);
	float ndh = max(dot(n, h), 0.0);
	vec3 spec = 2.0 * diffuse_scalar * diffuse_scalar * pow(ndh, 16.0)
		* shadow_factor * light_color.rgb;
	// out `body+spec*d.a` (§5.7; mad r0, t1, t0.a, t0 — diffuse-alpha
	// approximation per the remaster note above).
	vec3 color = body + spec * d.a;

	ALBEDO = color;
	// Decoded alpha: `mov r0.a, v0.a` = LightColor.w = 1.0 per the
	// renderer → opaque pipeline (see header).
}