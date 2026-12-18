// jc_decal.gdshader — Decal family (M13 family 4).
//
// Replaces: DecalPoster, DecalAlpha, DecalOverlay, DecalFaction,
// FactionDecal — guest VS60/PS62 (one program covers the family).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — DecalPoster/Alpha/Overlay/
//     Faction/FactionDecal: "single diffuse × VS light; no spec/shadow/
//     vertex colour; poster blend-vs-test and polygon offset open".
//   - docs/decoding-reference.md §5.7 alpha/blend policy — blend keeps
//     depth test without write, back-to-front SRC_ALPHA/INVSRC_ALPHA;
//     blend/additive discard below 0.004; DecalFaction/FactionDecal were
//     changed Opaque→AlphaBlend to avoid black nulldecal.dds quads.
//
// Decoded values encoded below:
//   - None beyond the formula shape: the program is a single diffuse texel
//     times the VS light colour, with no spec/shadow/vertex-colour terms
//     (§5.7).
//
// Native / fallback (labelled, not decoded):
//   - light_color = the VS light colour (oD0-style per-draw constant);
//     its value is not decoded → native default white.
//   - Output alpha: the guest out alpha is not separately decoded →
//     native fallback d.a*LightColor.a (decals are blend-policy draws).
//   - DecalPoster blend-vs-test and polygon offset remain OPEN (§5.7);
//     poster draws may need depth bias at wiring time (runtime concern).
//   - The blend/additive discard-below-0.004 policy and the pass routing
//     are material-level choices at wiring time (README). This shader
//     writes ALPHA → Godot transparent pipeline (blend_mix default =
//     SRC_ALPHA/INVSRC_ALPHA, matching the native blend policy).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DecalTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;

// Guest VS light colour (per-draw constant; native default white).
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);

void fragment() {
	vec4 d = texture(texture_diffuse, UV);

	// "single diffuse × VS light" (§5.7) — no spec/shadow/vertex colour.
	ALBEDO = d.rgb * light_color.rgb;
	// Native fallback alpha (see header): d.a*LightColor.a.
	ALPHA = d.a * light_color.a;
}