// jc_vegetation_bump.gdshader — VegetationBump family (M13 family 4).
//
// Replaces: VegetationBump — guest VS24/PS47 (Tex1ABump; slot1 inferred).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — VegetationBump:
//     `2*(Ambient+Diffuse*ndl*(rev1w-rev2w*shadow))*(d*InstanceColor)`;
//     alpha `clamp(2*InstanceColor.a)`; `t2.w` unknown.
//   - jcause native translation: remaster/shaders/mesh_veg_bump.frag —
//     full PS47 op order (dp3_sat r0, t1_bx2, v0_bx2 with the 2×texel−1
//     normal decode; `mad r1.w, c3.w, -t2.w, c2.w` shadow factor;
//     `mad r0.xyz, r0.w, c0, c1` = Diffuse*irr + Ambient;
//     `mul r1, t0, c4` = diffuse*InstanceColor; `mov r0.w, c4.w` then
//     mov_x2 → alpha = clamp(2*InstanceColor.a)); NO +LightColor term
//     (unlike PS25: PS47's v0 is the light coordinate, not oD0).
//   - InstanceColor: guest c4 is a per-draw constant, not a vertex stream
//     (remaster mesh_veg_bump.frag header: natively it rides pc.material).
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - rev1w = 1 (guest c2.w) and rev2w = 0 (guest c3.w) as captured
//     (remaster renderer).
//
// Native / fallback (labelled, not decoded):
//   - ndl: the guest dotted the decoded normal texel (2×texel−1) with the
//     per-vertex ENCODED tangent-space light basis (v0, 0.5*dot+0.5);
//     Godot perturbs the geometric normal via the mesh tangent frame and
//     dots it with the decoded surface-to-sun direction (native
//     approximation, same as jc_diffuse_bump.gdshader; geometric-normal
//     fallback without a tangent basis).
//   - shadow_occlusion: the guest read t2.w of the s2 shadow tap (§5.7
//     marks t2.w unknown); runtime shadow-stage input (deferred); the
//     captured rev2w = 0 keeps the term at rev1w regardless.
//   - instance_color = guest InstanceColor (c4), per-draw; native default
//     white (.w feeds the output alpha).
//   - Output alpha: `clamp(2*InstanceColor.a)` is meaningful per-instance
//     opacity → ALPHA write (Godot transparent pipeline); cutout-vs-blend
//     routing is a material-level choice at wiring time (README).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse, s1 normal map, both at the diffuse UV (§5.7 slot layout).
// Data textures: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
uniform sampler2D texture_normal : filter_linear, repeat_enable;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest InstanceColor (c4), per-draw constant (native default white).
uniform vec4 instance_color = vec4(1.0, 1.0, 1.0, 1.0);
// Shadow factor constants as captured (c2.w / c3.w; remaster renderer).
uniform float rev1w = 1.0;
uniform float rev2w = 0.0;
// Runtime shadow input (deferred wiring); rev2w = 0 makes it inert.
uniform float shadow_occlusion = 0.0;

varying vec3 v_world_normal;
varying vec3 v_tangent_world;
varying vec3 v_binormal_world;

void vertex() {
	// Uniform-scale assumption for the normal/tangent basis (native).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
	v_tangent_world = (MODEL_MATRIX * vec4(TANGENT, 0.0)).xyz;
	v_binormal_world = (MODEL_MATRIX * vec4(BINORMAL, 0.0)).xyz;
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	// Native 2×texel−1 normal decode (remaster mesh_veg_bump.frag).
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
	// irr_scalar = ndl * (rev1w - rev2w*shadow) (PS47 mad/mul r1.w, r0.w).
	float irr_scalar = ndl * (rev1w - rev2w * shadow_occlusion);
	// `Diffuse*irr + Ambient` (PS47 mad r0.xyz, r0.w, c0, c1) — no
	// +LightColor term (PS47 differs from PS25, §5.7 / remaster).
	vec3 irr = sun_ambient + sun_diffuse * irr_scalar;
	// `2*irr*(diffuse*InstanceColor)` (§5.7; mov_x2 output scale).
	vec3 color = 2.0 * irr * (d.rgb * instance_color.rgb);

	ALBEDO = color;
	// alpha = clamp(2*InstanceColor.a) (§5.7; PS47 mov r0.w, c4.w + mov_x2).
	ALPHA = clamp(2.0 * instance_color.a, 0.0, 1.0);
}