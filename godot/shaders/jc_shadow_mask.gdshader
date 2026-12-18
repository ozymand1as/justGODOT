// jc_shadow_mask.gdshader — Projected shadow-mask casters (M13 family 6).
//
// Replaces: the projected shadow-mask caster pass — captured target
// 0x202623d0, 1024² X8R8G8B8 cleared white; writers: 41 black + 41 white
// point-instanced, 23 skinned player, 6 vegetation = 111 draws (§5.6).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.6 — white clear / black coverage; no
//     receiver-depth compare; native mask use: covered fragments write
//     depth 0, clear stays 1, one bilinear clamp-to-edge tap; casters:
//     player, canopy, native vegetation scatter, agents, vehicles; base
//     mesh (not async LOD) for deterministic silhouettes.
//   - jcause native translation: remaster/shaders/shadow.frag — depth-only
//     caster pass applying the same alpha-test rule as mesh.frag so
//     cut-out vegetation casts the silhouette it draws.
//
// Decoded values encoded below:
//   - Coverage polarity: clear = white (1), caster coverage = black (0)
//     (§5.6 white clear/black coverage). coverage_color default black;
//     the 41 white writers set white per draw (§5.6).
//
// Native / fallback (labelled, not decoded):
//   - The 1024² X8R8G8B8 target, the white clear, the orthographic light
//     matrix (half extents 119.48848×143.34969 m, depth 395.26481 m,
//     centre (14729.7539,66.9762,-13768.7523); to-sun
//     c13=(0.293697,0.813998,0.501149) — §5.6) and the receiver-side
//     bilinear clamp-to-edge tap are RUNTIME wiring (deferred; see
//     godot/shaders/README.md). This shader is only the caster-side
//     coverage write: unlit, depth-writing, no receiver compare.
//   - Caster alpha-test silhouette rule (cut-out vegetation casts what it
//     draws — remaster shadow.frag): apply the family shader's cutoff at
//     wiring time; this coverage shader itself takes no texture.

shader_type spatial;
// unshaded + opaque: coverage write only, depth-writing (native mask use:
// covered fragments write depth 0, clear stays 1 — §5.6).
render_mode cull_back, unshaded, fog_disabled;

// Coverage polarity (§5.6): black = caster silhouette over the white
// clear. The 41 white writers set this to white per draw.
uniform vec3 coverage_color = vec3(0.0, 0.0, 0.0);

void fragment() {
	ALBEDO = coverage_color;
	// No ALPHA write: the mask pass stays in the opaque, depth-writing
	// pipeline (§5.6 no receiver-depth compare; coverage is the colour).
}