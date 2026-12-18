// jc_chrome.gdshader — Chrome env-cube family (M13 family 3).
//
// Replaces: Chrome — guest VS48/PS49; env cube s2 (SphereMap).
//
// Evidence (labels per plan §1.3):
//   - docs/decoding-reference.md §5.7 table — Chrome:
//     `sphereUV=(.5nx+.5,-.5ny+.5,1)`; `mix(body,sphere*DiffuseLight,
//     d.a)`; world-space normal approx.
//   - jcause native translation: remaster/shaders/mesh_chrome.frag — s2 is
//     the same file cube texture as Window's s1 (texture 0x2018daf0, SARC
//     record 4021725589); the guest hardware sampled the cube with the
//     direction (sphere_u, sphere_v, 1) — oT2.z = 1 lands the direction on
//     the +Z face with the sphere xy as face-local uv (windowcap verdict,
//     assembly inference): "the s2 stage samples the env cube with
//     vec3(u, v, 1), NOT a 2D texture and NOT face 0 blindly".
//   - Env cube capture: §5.7 — record 4021725589 in pc3.arc, 128² DXT1
//     six-face cube; guest object 0x2018daf0; face0 MD5 begins e9d64222.
//   - Decoded-sun → per-draw constant mapping: remaster/src/viewer/
//     vulkan_renderer.cpp (~L7761-7790).
//
// Decoded values encoded below:
//   - Sun to-world (0.293697, 0.813998, 0.501149) (travel = negation);
//     Diffuse (0.386907, 0.360614, 0.350512);
//     Ambient (0.276105, 0.295636, 0.272198) (§5.2).
//   - Sphere-UV map (.5nx+.5, -.5ny+.5, 1) (§5.7).
//   - Env cube record 4021725589, 128² DXT1 six-face (§5.7).
//
// Native / fallback (labelled, not decoded):
//   - Normal source: §5.7 labels the Chrome normal a "world-space normal
//     approx" (the guest oT2 came from VS48); here the world geometric
//     normal feeds the sphere UV (native approximation, labelled).
//   - irr: per-draw engine irradiance mapped from the decoded sun:
//     Ambient + Diffuse*max(N.L,0) (same mapping as the lit families).
//   - The env cube texture itself is runtime wiring: bind the decoded
//     record 4021725589 to env_cube; the unbound sampler default is
//     engine-defined (native fallback; frontend verify).
//   - Output alpha: not decoded for PS49 → opaque, no ALPHA write (native;
//     keeps the depth-writing pipeline).

shader_type spatial;
render_mode cull_back, unshaded, fog_disabled;

// s0 diffuse (guest DiffuseTexture). Data texture: no sRGB decode.
uniform sampler2D texture_diffuse : filter_linear_mipmap, repeat_enable;
// s2 env cube: decoded record 4021725589, 128² DXT1 six-face (§5.7).
uniform samplerCube env_cube;

// Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230).
uniform vec3 sun_ambient = vec3(0.276105, 0.295636, 0.272198);
uniform vec3 sun_diffuse = vec3(0.386907, 0.360614, 0.350512);
uniform vec3 sun_to_world = vec3(0.293697, 0.813998, 0.501149);

varying vec3 v_world_normal;

void vertex() {
	// Uniform-scale assumption for the normal basis (native approximation).
	v_world_normal = normalize((MODEL_MATRIX * vec4(NORMAL, 0.0)).xyz);
}

void fragment() {
	vec4 d = texture(texture_diffuse, UV);
	vec3 n = normalize(v_world_normal);

	// `sphereUV=(.5nx+.5,-.5ny+.5,1)` (§5.7); the guest sampled the cube at
	// that direction (remaster mesh_chrome.frag windowcap verdict).
	vec3 sphere_uv = vec3(0.5 * n.x + 0.5, -0.5 * n.y + 0.5, 1.0);
	vec3 sphere = texture(env_cube, sphere_uv).rgb;

	float ndl = max(dot(n, sun_to_world), 0.0);
	vec3 irr = sun_ambient + sun_diffuse * ndl;
	// `body=2*d*irr`; `mix(body,sphere*DiffuseLight,d.a)` (§5.7).
	vec3 body = 2.0 * d.rgb * irr;
	vec3 color = mix(body, sphere * sun_diffuse, d.a);

	ALBEDO = color;
}