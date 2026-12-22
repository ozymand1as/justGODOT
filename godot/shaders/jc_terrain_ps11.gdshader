// jc_terrain_ps11.gdshader — Terrain: ps_1.1 composition + decoded sun
// (M13 material/render parity campaign, family 1).
//
// Replaces: the original Terrain material — guest VS 0x20995740 /
// PS 0x209952e0 (ps_1.1), shipped source Landscape/TerrainShader.vsh
// (the frame-4230 visible terrain pass).
//
// Evidence (provenance labels per plan §1.3: decoded / oracle-measured /
// native / fallback / unknown):
//   - docs/decoding-reference.md §5.2 — full ps_1.1 token stream, ps_1.1
//     per-instruction clamp semantics (D3DCAPS9.PixelShader1xMaxValue = 1.0),
//     constants c3/c4/c6/c7, stage map t0/t1/t2/t3, and the decoded sun
//     (travel, to-sun, diffuse, ambient) with the per-channel attenuation
//     (ambient + diffuse*max(N.L,0)) / (ambient+diffuse).
//   - jcause native translation: remaster/shaders/mesh_terrain.frag
//     (N9.4/N9.10/N9.21) — the instruction-order mirror this file follows
//     (dp3 / sub_x2_sat / mul_x2 / mul_sat / lrp / final mul_x2).
//   - jcause remaster/assets/terrain.hpp kTerrainSunLight4230 — decoded
//     sun struct (ambient, diffuse, travel, to-sun).
//
// Decoded values encoded below:
//   - Sun travel (-0.293697, -0.813998, -0.501149); to-sun
//     (0.293697, 0.813998, 0.501149) = negated travel (§5.2).
//   - Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - c3 = (0.663019, 0.65625, 0.622719) "multiply with sunlight color"
//     ≈ Ambient+Diffuse (§5.2 sum; c3.x differs from the sum by 7e-6 from
//     source rounding — both kept verbatim).
//   - c4 = (0.3, 0.26, 0.22, 1); c6 = (0.5, 0.5, 0.5, 0.25);
//     c7 = (1, 0, 0, 1.666666) (§5.2 ps_1.1 def immediates).
//   - Stage map: t0 = per-chunk 128² DXT1 base (clamp); t1 = record
//     3939513569, 512² A4R4G4B4 far detail, wrapped 8x per 512 m chunk
//     (oT1 = oT0*8); t3 = per-chunk 128² DXT5 material weights (clamp);
//     t2 bound but never read by the program — not sampled here (§5.2).
//
// Native / fallback (labelled, not decoded):
//   - UV input: the Godot terrain mapper supplies per-chunk UV
//     (world-chunk_origin)/512 (§5.1); the frame-4230 world mapping
//     oT0 = v0.xz*c73.xy+c70.xy is runtime wiring, not this shader.
//   - The projected shadow-mask receiver tap (§5.6) is a native runtime
//     stage, not part of the decoded ps_1.1 program — runtime wiring is
//     deferred (see godot/shaders/README.md).
//   - The native close-detail branch (four-tap unsharp, 32–256 m fade,
//     strength 0.65; "--terrain-composition off") is separate (§5.2) and
//     is not translated here.

shader_type spatial;
// unshaded: the decoded program carries its own light — no engine lighting.
// fog_disabled: the decoded ps_1.1 program has no fog term; keep the output
// exactly the decoded formula (scene fog is a separate runtime stage).
render_mode cull_back, unshaded, fog_disabled;

// t0: streamed per-chunk 128² DXT1 base, clamp (§5.2). Data texture: the
// guest sampled texels without sRGB decode, so no source_color hint.
uniform sampler2D texture_base : filter_linear_mipmap, repeat_disable;
// t1: record 3939513569, 512² A4R4G4B4 far detail; wraps 8x per chunk.
uniform sampler2D texture_detail : filter_linear_mipmap, repeat_enable;
// t3: per-chunk 128² DXT5 material weights, clamp (§5.2).
uniform sampler2D texture_weight : filter_linear_mipmap, repeat_disable;
// Decoded oT1 = oT0 * 8 (§5.2).
uniform float detail_uv_scale = 8.0;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

// ps_1.1 def immediates (§5.2).
uniform vec3 road_color_c4 = vec3(0.3, 0.26, 0.22);
uniform float mask_bias_c6_a = 0.25;
uniform float mask_scale_c7_a = 1.666666;

varying vec3 v_world_normal;

// ps_1.1 keeps every component in [-1,1] after each instruction (§5.2).
vec3 jc_clamp11(vec3 x) {
	return clamp(x, vec3(-1.0), vec3(1.0));
}

// The decoded native program writes 8-bit display-space colour. Godot treats
// ALBEDO as linear and encodes it to sRGB on present, so the display-space
// value must be decoded first or every output is gamma-brightened.
vec3 jc_srgb_to_linear(vec3 c) {
	vec3 low = c / 12.92;
	vec3 high = pow((c + 0.055) / 1.055, vec3(2.4));
	return mix(low, high, step(vec3(0.04045), c));
}

void vertex() {
	// Uniform-scale assumption for the normal basis (native approximation;
	// non-uniform scale would need the inverse-transpose basis).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
}

void fragment() {
	vec4 t0 = texture(texture_base, UV);
	vec4 t1 = texture(texture_detail, UV * detail_uv_scale);
	vec4 t3 = texture(texture_weight, UV);

	// dp3 r1.rgb, t1, t3 (result broadcast; only rgb is written).
	float dot3 = clamp(dot(t1.rgb, t3.rgb), -1.0, 1.0);
	// +sub_x2_sat r0.a, t3.a, c6.a
	float road_mask = clamp(clamp((t3.a - mask_bias_c6_a) * 2.0, 0.0, 1.0), -1.0, 1.0);
	// mul_x2 t0.rgb, t0, r1
	vec3 terrain = jc_clamp11(2.0 * t0.rgb * dot3);
	// +mul_sat r0.a, r0.a, c7.a
	road_mask = clamp(road_mask * mask_scale_c7_a, 0.0, 1.0);
	// mul_x2 r1, c4, t1.a
	vec3 road = jc_clamp11(2.0 * road_color_c4 * t1.a);
	// lrp t0.rgb, r0.a, r1, t0  (lrp dst, s0, s1, s2 = s2 + s0*(s1-s2))
	vec3 blended = jc_clamp11(terrain + road_mask * (road - terrain));

	// Decoded sun: the c3 multiply becomes the fixed-function directional
	// result Ambient + Diffuse * max(N.L, 0) (§5.2; N9.21). The per-channel
	// attenuation (ambient + diffuse*ndl)/(ambient+diffuse) applied to c3
	// equals this product; c3-only variant (native "--terrain-composition
	// off") would use c3 = (0.663019, 0.65625, 0.622719) directly instead.
	float ndl = max(dot(normalize(v_world_normal), sun_to_world), 0.0);
	vec3 light = sun_ambient + sun_diffuse * ndl;
	// mul_x2 r0.rgb, t0, light; final r0 clamped [0,1] before blending.
	vec3 color = clamp(jc_clamp11(2.0 * blended * light), vec3(0.0), vec3(1.0));

	ALBEDO = jc_srgb_to_linear(color);
	// r0.a is the road mask; the draw is opaque, so alpha does not blend
	// (§5.2). No ALPHA write: keeps the opaque pipeline (depth-writing).
}