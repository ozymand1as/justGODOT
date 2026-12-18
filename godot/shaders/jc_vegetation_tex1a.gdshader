// jc_vegetation_tex1a.gdshader — VegetationTex1A family (M13 family 4).
//
// Replaces: VegetationTex1A — guest VS100/PS101.
// (VegetationTex1 — VS94/PS95 — stays DEFERRED pending COLOR0 capture,
// §5.7; see godot/shaders/README.md.)
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — VegetationTex1A:
//     `2*d*LightColor`; alpha `clamp(2*d.a*LightColor.a)`.
//   - jcause native translation: remaster/shaders/mesh_tex1a.frag —
//     `tex t0 / mul r0, t0, v0 / mov_x2 r0, r0`, i.e. out = 2*diffuse*
//     LightColor on all components (v0 = VS100 oD0 = LightColor const,
//     saturating). No shadow tap, no normal lighting, no InstanceColor
//     constant — which is why this family gets its own program instead of
//     the plain mesh path.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790): "VegetationTex1A draws share it
//     too: VS100 reads LightColor verbatim into oD0".
//
// Decoded values encoded below:
//   - LightColor (guest c16, oD0): per-draw constant; native default white
//     (the frame-4230 capture pushed (0,0,0) — remaster renderer comment).
//
// Native / fallback (labelled, not decoded):
//   - The ps_1.1 chain is mul (no clamp beyond the per-instruction
//     [-1,1] rule) then mov_x2 (×2, saturating); the final r0 clamps
//     [0,1] before output. With non-negative inputs the result reduces to
//     clamp01(2*d*LightColor), which is what is written here.
//   - Output alpha: `clamp(2*d.a*LightColor.a)` is meaningful (leaf
//     cutout/opacity) → ALPHA write (Godot transparent pipeline);
//     cutout-vs-blend routing is a material-level choice at wiring time
//     (README; native cutoff 0.5, §5.7).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest VegetationTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;

// Guest LightColor (c16/oD0), per-draw constant (native default white).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);

void fragment() {
	vec4 d = texture(texture_diffuse, UV);

	// `2*d*LightColor` saturating (§5.7; remaster mesh_tex1a.frag).
	ALBEDO = clamp(2.0 * d.rgb * light_color.rgb, vec3(0.0), vec3(1.0));
	// alpha = clamp(2*d.a*LightColor.a) (§5.7).
	ALPHA = clamp(2.0 * d.a * light_color.a, 0.0, 1.0);
}