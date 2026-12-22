// jc_water.gdshader — Water body (M13 family 5).
//
// Replaces: the original water surface — guest VS 0x20901700 (bytecode
// 0x209013e0) / PS 0x20901260 (0x20901190); grid c6=(tile_x,70,tile_z,32).
// WaterSurface (VS63, raw colour pass-through) is the same water body's
// vertex-colour path (§5.7).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.5 — full VS/PS token stream:
//     world=(v0.x*32+c6.x, 70, v0.y*32+c6.z); oT0=world.xz*0.1;
//     oT1=0.5*clip.xy/clip.z+0.5; h=normalize(normalize(eye-world)+c8);
//     oD0.rgb=max(h.y²-0.1,0)*1.1*c9; oD0.a=clipz*0.0015+0.95;
//     out.rgb=t1*t3+2*v0; out.a=nz^3*v0.a. Stage map: t0 1×1 white;
//     t1 128² R5G6B5 screen-space target; t2 two 64² DXT5 normal maps;
//     t3 record 2815089603 128² A8R8G8B8 (mirror-U/clamp-V, texbem
//     perturbation). Runtime t1 verdict: level0 entirely zero at draw →
//     frame-4230 water is exactly 2*v0. Planar reflection exists but is
//     default off and measured worse (§5.5). Water level: sea c6.y = 70.
//   - jcause native translation: remaster/shaders/mesh_water.frag —
//     fresnel + screen-UV reflection + t3 detail sampling mirror.
//
// Decoded values encoded below:
//   - c8 = (0.293598, 0.814033, 0.501149) — fresnel bias vector (§5.5).
//   - c9 = (0.154765, 0.144245, 0.140208) — fresnel tint (§5.5).
//   - Fresnel scale 1.1 and bias -0.1 (§5.5 oD0.rgb formula).
//   - oD0.a: clipz*0.0015+0.95 (clipz = view distance in metres, per the
//     §5.5 oFog scale).
//   - t3 detail: record 2815089603, sampled at world.xz*0.1 (§5.5 oT0).
//   - Water level 70 m (sea c6.y; §5.5) — geometry/runtime concern, noted.
//
// Native / fallback (labelled, not decoded):
//   - Planar reflection (t1) is OPTIONAL and default OFF: the frame-4230
//     verdict is t1 = 0 → water = exactly 2*v0; the native planar pass is
//     default off and measured worse (§5.5). reflection_enabled = 1 adds
//     the t1*t3 term from a runtime mirror target (screen UV via Godot
//     SCREEN_UV; Y orientation frontend-verify against oT1).
//   - out.a = nz^3*v0.a: the nz source is not decoded (§5.5) → native
//     fallback drops nz^3 and keeps v0.a (labelled; do not promote).
//   - texbem normal perturbation of t3 is a labelled native approximation
//     (remaster mesh_water.frag: "the perturbation is a labelled
//     approximation"); not carried here.
//   - The native `auto` composition (sky substitution for t1, foam blend,
//     horizon haze smoothstep(2500,9000,dist)*0.7) is native runtime
//     policy (§5.5), not the decoded program — out of scope here.
//   - oFog (VS) is a fog factor for the engine fog stage; the decoded PS
//     does not consume it → fog_disabled keeps the output exact.

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// t3: record 2815089603, 128² A8R8G8B8 detail/foam (§5.5). Guest
// addressing is mirror-U/clamp-V; Godot sampler hints cannot mix axes, so
// this uses clamp on both axes (labelled approximation; frontend verify).
uniform sampler2D texture_detail : filter_linear_mipmap, repeat_disable;
// t1: OPTIONAL planar-reflection target (128² R5G6B5 screen-space, §5.5).
// Default off (frame-4230 verdict: t1 = 0): reflection_enabled gates the
// tap, so the unbound-sampler default never contributes.
uniform sampler2D texture_reflection : filter_linear, repeat_disable;

// Decoded fresnel constants (§5.5).
uniform vec3 water_c8 = vec3(0.293598, 0.814033, 0.501149);
uniform vec3 water_c9 = vec3(0.154765, 0.144245, 0.140208);
// Optional planar reflection (native, default off — §5.5 verdict).
uniform float reflection_enabled = 0.0;

varying vec3 v_world_pos;
varying vec3 v_eye;

// The decoded native program writes 8-bit display-space colour. Godot treats
// ALBEDO as linear and encodes it to sRGB on present, so the display-space
// value must be decoded first or every output is gamma-brightened.
vec3 jc_srgb_to_linear(vec3 c) {
	vec3 low = c / 12.92;
	vec3 high = pow((c + 0.055) / 1.055, vec3(2.4));
	return mix(low, high, step(vec3(0.04045), c));
}

void vertex() {
	v_world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	v_eye = INV_VIEW_MATRIX[3].xyz;
}

void fragment() {
	// Decoded VS fresnel (§5.5): h=normalize(normalize(eye-world)+c8);
	// oD0.rgb=max(h.y²-0.1,0)*1.1*c9.
	vec3 to_eye = v_eye - v_world_pos;
	float view_distance = length(to_eye);
	vec3 h = normalize(normalize(to_eye) + water_c8);
	float fresnel = max(h.y * h.y - 0.1, 0.0) * 1.1;
	vec3 v0 = fresnel * water_c9;

	// t3 detail at oT0 = world.xz*0.1 (§5.5).
	vec3 detail = texture(texture_detail, v_world_pos.xz * 0.1).rgb;

	// t1: frame-4230 verdict — the target is zero at draw, so the decoded
	// water is exactly 2*v0. Optional planar reflection adds t1*t3 (§5.5;
	// default off, measured worse). oT1 = 0.5*clip.xy/clip.z+0.5 ≈ Godot
	// SCREEN_UV (Y orientation: frontend verify).
	vec3 reflection = vec3(0.0);
	if (reflection_enabled > 0.5) {
		reflection = texture(texture_reflection, SCREEN_UV).rgb;
	}

	// out.rgb = t1*t3 + 2*v0 (§5.5).
	vec3 color = reflection * detail + 2.0 * v0;

	ALBEDO = jc_srgb_to_linear(color);
	// out.a = nz^3*v0.a (§5.5); nz source not decoded → native fallback
	// keeps v0.a only (labelled; see header). v0.a = clipz*0.0015+0.95
	// with clipz = view distance in metres (§5.5 oD0.a).
	ALPHA = clamp(view_distance * 0.0015 + 0.95, 0.0, 1.0);
}