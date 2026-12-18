// jc_diffuse.gdshader — Diffuse lit family (M13 family 2).
//
// Replaces: Diffuse, DiffuseAlpha — guest VS18/PS19 (inferred);
// DiffuseVertexColors — guest VS31/PS32; VegetationDetailVertexColors —
// VS97 family, reuses the diffuse-VC plain program (§5.7).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — `2*d*irr*InstanceColor`;
//     alpha `LightColor.w`; DiffuseAlpha keeps cutoff (native cutoff 0.5,
//     §5.7 alpha/blend policy); DiffuseVertexColors: texel×COLOR0 before
//     lighting, guest alpha multiply dropped (§5.7).
//   - jcause native translations: remaster/shaders/mesh.frag (generic
//     diffuse) and mesh_diffuse_vc_plain.frag (PS32 vertex-colour multiply
//     `mul t0.rgb, t0, v1` with v1 = COLOR0, applied before lighting).
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790): guest c0 Ambient / c1 Diffuse /
//     c17 light dir / c16 LightColor are supplied from the decoded scene
//     sun (terrain.hpp kTerrainSunLight4230).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//
// Native / fallback (labelled, not decoded):
//   - irr: the guest received per-draw engine irradiance; the remaster
//     renderer maps the decoded sun into it, so irr = Ambient +
//     Diffuse*max(N.L,0) here (native mapping of decoded inputs).
//   - instance_color = guest InstanceColor (c4), a per-draw constant, not
//     a vertex stream (§5.7; remaster: pc.material). Value not decoded →
//     native default white.
//   - light_color = guest c16 LightColor (oD0); was (0,0,0) at the
//     frame-4230 capture (remaster renderer comment); native default white,
//     .w feeds the output alpha.
//   - Output alpha: the decoded alpha is LightColor.w and the remaster
//     renderer pushes 1.0, so no ALPHA write (keeps the opaque pipeline;
//     any ALPHA write would route the material to the transparent pass).
//     Re-enable at wiring time if a draw needs per-draw alpha < 1.
//   - use_vertex_color = 1 selects DiffuseVertexColors semantics
//     (texel×COLOR0 before lighting). Plain Diffuse/DiffuseAlpha draws
//     must set 0 — Godot's COLOR default for meshes without a color
//     stream is not guaranteed, so the multiply is opt-in (frontend
//     verify).
//   - DiffuseAlpha cutoff: use_alpha_cutoff = 1 discards texel alpha below
//     alpha_cutoff (native 0.5, §5.7). Blend/additive pass routing is
//     material-level (see godot/shaders/README.md).

shader_type spatial;
// unshaded: decoded program carries its own light — no engine lighting.
// fog_disabled: the decoded program has no fog term.
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DiffuseTexture). Data texture: no sRGB decode in the
// guest program, so no source_color hint.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// Guest per-draw constants (native defaults where not decoded).
uniform vec4 instance_color = vec4(1.0, 1.0, 1.0, 1.0);
uniform vec4 light_color = vec4(1.0, 1.0, 1.0, 1.0);

// Family switches (native, documented per material name above).
uniform float use_vertex_color = 0.0;
uniform float use_alpha_cutoff = 0.0;
uniform float alpha_cutoff = 0.5;

varying vec3 v_world_normal;

void vertex() {
	// Uniform-scale assumption for the normal basis (native approximation).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	if (use_vertex_color > 0.5) {
		// DiffuseVertexColors (PS32): texel×COLOR0 before lighting (§5.7).
		d *= COLOR;
	}

	if (use_alpha_cutoff > 0.5 && d.a < alpha_cutoff) {
		// DiffuseAlpha keeps the cutoff (native 0.5, §5.7). discard keeps
		// this family in the opaque, depth-writing pipeline.
		discard;
	}

	float ndl = max(dot(normalize(v_world_normal), sun_to_world), 0.0);
	vec3 irr = sun_ambient + sun_diffuse * ndl;

	// `2*d*irr*InstanceColor` (§5.7; ps_1.1 mov_x2 output scale).
	ALBEDO = 2.0 * d.rgb * irr * instance_color.rgb;
}