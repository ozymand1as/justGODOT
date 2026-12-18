// jc_carpaint.gdshader — CarPaint family (M13 family 3).
//
// Replaces: CarPaint — guest VS50/PS55 (the variant captured bound on
// foot, object 0x201b9060). The PS51 sphere variant (PaintColor c4 + s2
// sphere tap) has 0 binds in the on-foot logs and is unimplemented in the
// native translation too (§5.7; remaster mesh_carpaint.frag header).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — CarPaint:
//     `f*body+(1-f)*DiffuseLight+0.08*spec*shadowF`; c4 native white
//     approximation; PS51 sphere variant unimplemented. Fresnel (§5.7):
//     `g=ndh+1`; `w=min(g*g^2+(1-g^2)*0.1,0.7)`; `f=1-w`.
//   - jcause native translation: remaster/shaders/mesh_carpaint.frag —
//     full PS55 op order (mad irr = Ambient + oD0*shadowFactor / mul
//     diffuse*irr no x2 / mul spec*shadowFactor / mul_x2 body*...c4 /
//     lrp f*body+(1-f)*DiffuseLight / mad +0.08*spec*shadowF), c5 =
//     (0.08, 0.08, 0.08, 0) def immediate, out alpha `mov r0.a, v0.a`
//     = LightColor.w.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790): ambient c0, diffuse c1, rev1w/
//     rev2w c2.w/c3.w, LightColor c16; "its c4 SkinTone slot is
//     pc.material".
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Fresnel: 0.1 and the 0.7 cap (§5.7); spec scale 0.08 (PS55 c5).
//   - rev1w = 1 (guest c2.w) and rev2w = 0 (guest c3.w) as captured
//     (remaster renderer).
//
// Native / fallback (labelled, not decoded):
//   - paint_color = guest c4 PaintColor/SkinTone: §5.7 labels it a
//     "native white approximation" (the remaster fills it from pc.material
//     per draw) → native default white; NOT a decoded value.
//   - specular_color = guest oD1.rgb (VS50-computed spec); its source
//     formula is not decoded for PS55 → native default white.
//   - shadow_occlusion: runtime shadow-stage input (deferred); the
//     captured rev2w = 0 keeps shadow_factor at rev1w = 1 regardless.
//   - light_color = guest c16 LightColor (oD0); native default white;
//     .rgb enters irr, .w is the output alpha.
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
// c4 PaintColor: native white approximation (§5.7), not decoded.
uniform vec3 paint_color = vec3(1.0, 1.0, 1.0);
// oD1.rgb spec colour: source not decoded for PS55 (native default).
uniform vec3 specular_color = vec3(1.0, 1.0, 1.0);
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

	// §5.7 fresnel: g=ndh+1; w=min(g*g^2+(1-g^2)*0.1,0.7); f=1-w.
	vec3 view_dir = normalize(v_eye - v_world_pos);
	vec3 h = normalize(sun_to_world + view_dir);
	float ndh = max(dot(n, h), 0.0);
	float g = ndh + 1.0;
	float w = min(g * g * g + (1.0 - g * g) * 0.1, 0.7);
	float f = 1.0 - w;

	float shadow_factor = rev1w - rev2w * shadow_occlusion;
	// `irr = Ambient + oD0*shadowFactor` (PS55 mad t2, v0, t1, c0).
	vec3 irr = sun_ambient + light_color.rgb * shadow_factor;
	// `body = 2*(diffuse*irr)*c4` (PS55: mul t0*t2 then mul_x2 *c4).
	vec3 body = 2.0 * d.rgb * irr * paint_color;
	// `spec*shadowFactor` then `+0.08*spec*shadowF` (PS55 c5 = 0.08).
	vec3 spec = specular_color * shadow_factor;
	// `f*body+(1-f)*DiffuseLight+0.08*spec*shadowF` (§5.7).
	vec3 color = f * body + (1.0 - f) * sun_diffuse + spec * vec3(0.08);

	ALBEDO = color;
	// Decoded alpha: `mov r0.a, v0.a` = LightColor.w (§5.7 / remaster)
	// = 1.0 per the renderer → opaque pipeline (see header).
}