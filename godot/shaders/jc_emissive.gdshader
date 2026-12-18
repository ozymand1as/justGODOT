// jc_emissive.gdshader — Emissive/Additive family (M13 family 4).
//
// Replaces: EmissiveAlpha, AdditiveAlpha — guest VS56/PS57.
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — EmissiveAlpha, AdditiveAlpha:
//     "unlit `texel*const`".
//   - docs/decoding-reference.md §5.7 alpha/blend policy — additive uses
//     SRC_ALPHA/ONE; blend keeps depth test without write; blend/additive
//     discard below 0.004.
//
// Decoded values encoded below:
//   - None: the program is an unlit texel×constant multiply (§5.7). The
//     constant's value is a per-material/per-draw input, not decoded.
//
// Native / fallback (labelled, not decoded):
//   - tint = the guest `const`: native default white (value not decoded).
//   - EmissiveAlpha vs AdditiveAlpha differ only in blend policy: this
//     shader writes ALPHA (Godot transparent pipeline, blend_mix default =
//     SRC_ALPHA/INVSRC_ALPHA = the native blend policy). AdditiveAlpha
//     draws set the material to additive blending at wiring time
//     (SRC_ALPHA/ONE, §5.7; Godot render_mode blend_add or the material's
//     blend setting — see godot/shaders/README.md).
//   - The blend/additive discard-below-0.004 policy is a material-level
//     choice at wiring time (README).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 texture (guest EmissiveTexture/AdditiveTexture). Data texture: no
// sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;

// Guest `const` multiplier (native default white; value not decoded).
uniform vec4 tint = vec4(1.0, 1.0, 1.0, 1.0);

void fragment() {
	// "unlit texel*const" (§5.7).
	vec4 c = texture(texture_diffuse, UV) * tint;

	ALBEDO = c.rgb;
	ALPHA = c.a;
}