// jc_terrain_detail_overlay.gdshader — TerrainDetailHighEnd overlay
// (M13 family 6).
//
// Replaces: the TerrainDetailHighEnd material-detail overlay — guest
// ps 0x20983850 (§5.6 / remaster shadow_overlay.frag N10.34).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.6 — overlay geometry: 2×3 tiles =
//     128×192 m, each 17×17 vertices at 4 m (289 vertices, 1,536 indices/
//     512 triangles); captured multiplicities 4,3,4,3,2,3 = 19 draws;
//     general rule cell=floor(eye/64), x={cell_x-1,cell_x},
//     z={cell_z-1,cell_z,cell_z+1}. Token stream: t0 UV = v0*4;
//     RGB = clamp(4*t0.rgb*(c20*COLOR3.x)*(0.6+0.4*mask)) with
//     c20=(0.207081,0.22173,0.204151); alpha = COLOR4.x*(1-clamp(dist/
//     32-1,0,1)); blend SRCALPHA/INVSRCALPHA/ADD; height = 4 m cache +
//     0.05; reverse-Z bias +0.001*w. Stage0 record 1263544629, 2048²
//     DXT1, 12 mips; runtime uses mip2 (7,968/8,192 blocks match).
//   - jcause native translation: remaster/shaders/shadow_overlay.frag
//     (N10.34) — the captured ps_1_1 stream with the sign fix: c5.w=-0.4,
//     c4.w=0.6, add source negated → the RGB term is 0.6 + 0.4*mask, not
//     0.6 - 0.4*mask; ps_1.1 saturates r0 to [0,1] after the _x4 shift.
//
// Decoded values encoded below:
//   - c20 = (0.207081, 0.22173, 0.204151) (§5.6).
//   - Mask term 0.6 + 0.4*mask (c4.w = 0.6, c5.w = -0.4; remaster
//     shadow_overlay.frag).
//   - Overlay texture: record 1263544629, 2048² DXT1, runtime mip2;
//     t0 UV = v0*4 (§5.6).
//   - Geometry constants (§5.6 / plan step 12): 2×3 tiles, 128×192 m
//     total, 64 m per tile, 17×17 vertices at 4 m spacing, 289 vertices,
//     1,536 indices / 512 triangles — encoded as the OVERLAY_* uniforms
//     below (defaults are the decoded constants; the plan asks for these
//     as uniforms/constants).
//   - Distance fade: 1-clamp(dist/32-1,0,1) (§5.6 alpha formula).
//
// Native / fallback (labelled, not decoded):
//   - COLOR3.x (per-vertex weight, guest stream1 stride20) arrives as
//     Godot COLOR.x; COLOR4.x is the guest SECOND colour stream
//     (stream2 stride8) — Godot has no second COLOR built-in, so it is a
//     uniform (native fallback, default 1.0; wire via custom vertex data
//     at runtime).
//   - mask_uv: the guest sampled the shadow mask at a separate light-space
//     UV (v_mask_uv); the mask UV wiring is deferred, so this uses the
//     diffuse UV as a labelled fallback. shadow_mask defaults to white
//     (the captured mask state is 99.57% white, §5.6) → the mask term
//     stays 1.0, matching the capture.
//   - Blend SRCALPHA/INVSRCALPHA/ADD, height = 4 m cache + 0.05 and the
//     reverse-Z bias +0.001*w are material/runtime concerns (deferred;
//     README). This shader writes ALPHA → Godot transparent pipeline.
//   - Per-tile layer flags selecting Landscape_Material1..8.dds (§5.6)
//     are runtime texture-selection wiring.

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// Stage0: record 1263544629, 2048² DXT1, 12 mips; runtime uses mip2
// (§5.6). Data texture: no sRGB decode. Mip selection is an import/
// runtime concern (mip2); the sampler hint below is the mip chain.
uniform sampler2D texture_overlay : filter_linear_mipmap, repeat_enable;
// Projected shadow mask (white clear = 1.0, §5.6). Bind a white 1×1 (or
// the decoded mask) at wiring time to keep the mask term at its captured
// state; the unbound-sampler default is engine-defined (native fallback).
uniform sampler2D shadow_mask : filter_linear, repeat_disable;

// Decoded constants (§5.6; remaster shadow_overlay.frag).
uniform vec3 overlay_c20 = vec3(0.207081, 0.22173, 0.204151);
uniform float mask_term_base = 0.6;   // c4.w
uniform float mask_term_scale = 0.4;  // -c5.w (c5.w = -0.4, negated add)
uniform float detail_uv_scale = 4.0;  // t0 UV = v0*4 (§5.6)
uniform float fade_start_m = 32.0;    // alpha fade: 1-clamp(dist/32-1,0,1)

// Guest COLOR4.x (second colour stream) — native fallback uniform
// (see header; wire via custom vertex data at runtime).
uniform float color4_x = 1.0;

// Decoded geometry constants (§5.6 / plan step 12) — informational
// defaults documenting the overlay grid; the mesh itself is runtime
// geometry (17×17 verts/tile at 4 m, 2×3 tiles = 128×192 m).
uniform vec2 overlay_tiles = vec2(2.0, 3.0);
uniform vec2 overlay_extent_m = vec2(128.0, 192.0);
uniform float overlay_tile_m = 64.0;
uniform vec2 overlay_grid_verts = vec2(17.0, 17.0);
uniform float overlay_grid_spacing_m = 4.0;
uniform int overlay_texture_mip = 2;

varying vec3 v_world_pos;
varying vec3 v_eye;

void vertex() {
	v_world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	v_eye = INV_VIEW_MATRIX[3].xyz;
}

void fragment() {
	// t0 at v0*4 (§5.6).
	vec4 t0 = texture(texture_overlay, UV * detail_uv_scale);
	// mask tap: white clear = 1.0 (§5.6); UV wiring deferred (header).
	float mask = clamp(texture(shadow_mask, UV).r, 0.0, 1.0);
	// RGB term: 0.6 + 0.4*mask (c4.w/c5.w sign fix, remaster N10.34).
	float mask_term = mask_term_base + mask_term_scale * mask;
	// v0.rgb = c20 * COLOR3.x (§5.6; COLOR3.x → Godot COLOR.x).
	vec3 base = overlay_c20 * COLOR.x;
	// RGB = clamp(4*t0.rgb*(c20*COLOR3.x)*(0.6+0.4*mask)) — ps_1.1
	// saturates r0 to [0,1] after the _x4 shift (§5.6 / remaster).
	vec3 rgb = clamp(4.0 * t0.rgb * base * mask_term, vec3(0.0), vec3(1.0));

	// alpha = COLOR4.x*(1-clamp(dist/32-1,0,1)) (§5.6).
	float dist = length(v_eye - v_world_pos);
	float alpha = color4_x * (1.0 - clamp(dist / fade_start_m - 1.0, 0.0, 1.0));

	ALBEDO = rgb;
	ALPHA = clamp(alpha, 0.0, 1.0);
}