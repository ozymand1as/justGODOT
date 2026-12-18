# godot/shaders — M13 material/render parity shaders (step 12, part 1)

Small Godot 4.4 spatial (`.gdshader`) translations of the original
just-cause shader families, per `docs/next-steps.md` step 12 (M13):
**no universal PBR conversion** — each shader keeps the decoded
fixed-function formula, its original material name, evidence comments and
the decoded values it encodes.

## Placement

`godot/shaders/` is a new resource directory beside `godot/scripts/` and
`godot/scenes/`. Rationale:

- `.gdshader` files are `res://` resources; keeping them in their own
  top-level directory mirrors the existing layout (`scripts/`, `scenes/`)
  and keeps the 17 family shaders out of `scripts/`.
- Nothing in the existing project loads this directory yet — the
  increment is purely additive. `godot/scripts/shader_library.gd` is the
  only new code reference: a small headless loader/validator (also the
  parse-check entry point below) and the future `ShaderMaterial` wiring
  reference. No existing script, scene or test was modified.

## Provenance labels

Per plan §1.3 / `docs/handoff.md`: `decoded` / `oracle-measured` /
`native` / `fallback` / `unknown`. Every shader header carries the family
name, the original material + guest program ids it replaces, the evidence
(`docs/decoding-reference.md` §refs and the jcause remaster translations
under `remaster/shaders/`), and which values are decoded vs native
fallback. No decoded value is fabricated: anything not decoded is labelled
`native`/`fallback` in the header.

## Decoded values encoded (shared)

| Value | Number | Evidence |
|---|---|---|
| Sun travel | `(-0.293697, -0.813998, -0.501149)` | decoding-reference §5.2; `remaster/assets/terrain.hpp` `kTerrainSunLight4230` |
| Sun to-world | `(0.293697, 0.813998, 0.501149)` | §5.2 (negated travel); shadow-mask `c13` §5.6 |
| Sun diffuse | `(0.386907, 0.360614, 0.350512)` | §5.2; terrain.hpp |
| Sun ambient | `(0.276105, 0.295636, 0.272198)` | §5.2; terrain.hpp |
| Terrain `c3` | `(0.663019, 0.65625, 0.622719)` | §5.2 (≈ ambient+diffuse; 7e-6 source rounding kept verbatim) |
| Terrain `c4/c6/c7` | `(0.3,0.26,0.22,1)` / `(0.5,0.5,0.5,0.25)` / `(1,0,0,1.666666)` | §5.2 ps_1.1 def immediates |
| Water `c8` | `(0.293598, 0.814033, 0.501149)` | §5.5 |
| Water `c9` | `(0.154765, 0.144245, 0.140208)` | §5.5 |
| Overlay `c20` | `(0.207081, 0.22173, 0.204151)` | §5.6 |
| rev1w / rev2w | `1` (c2.w) / `0` (c3.w) as captured | remaster `vulkan_renderer.cpp` (~L7761-7790) |
| Env cube | record `4021725589` in `pc3.arc`, 128² DXT1 six-face; guest object `0x2018daf0`; face0 MD5 `e9d64222…` | §5.7 (Window PS59 s1, Chrome PS49 s2, FacadeBump s2) |
| Water detail `t3` | record `2815089603`, 128² A8R8G8B8 | §5.5 |
| Overlay stage0 | record `1263544629`, 2048² DXT1, runtime mip2 | §5.6 |
| Terrain detail `t1` | record `3939513569`, 512² A4R4G4B4, 10 mips | §5.2 |

The remaster renderer maps the decoded scene sun into the mesh families'
per-draw constants (guest `c0` Ambient / `c1` Diffuse / `c17` light dir /
`c16` LightColor), so the decoded sun values above are the family light
defaults — see `remaster/src/viewer/vulkan_renderer.cpp` (~L7761-7790).

## Shader ↔ family map

| File | Original family (guest program) | Notes |
|---|---|---|
| `jc_terrain_ps11.gdshader` | Terrain — VS `0x20995740` / PS `0x209952e0` (ps_1.1) | full composition + decoded sun; `c3`-only variant noted |
| `jc_diffuse.gdshader` | Diffuse, DiffuseAlpha (VS18/PS19), DiffuseVertexColors (VS31/PS32), VegetationDetailVertexColors (VS97 family) | cutoff via `use_alpha_cutoff` |
| `jc_diffuse_bump.gdshader` | DiffuseBump (VS24/PS25), DiffuseVertexColorsBump (VS33/PS34) | `vertex_color_bump` switch; TBN normal-map approximation |
| `jc_facade.gdshader` | Facade (VS0/PS1), FacadeVertexColors (VS6/PS7) | env cube; unnormalized-V quirk noted |
| `jc_facade_bump.gdshader` | FacadeBump (VS10/PS11), FacadeVertexColorsBump (VS14/PS15) | s3 normal = `urban_town_facades_bump.dds` level0 (§5.7) |
| `jc_window.gdshader` | Window (VS58/PS59) | fresnel + `ndh^20` spec; no shadow tap |
| `jc_chrome.gdshader` | Chrome (VS48/PS49) | sphere-UV cube tap `(u, v, 1)` (windowcap verdict) |
| `jc_carpaint.gdshader` | CarPaint (VS50/PS55) | `c4` paint colour = native white approximation (§5.7); PS51 sphere variant unimplemented |
| `jc_specular.gdshader` | Specular (VS35/PS36, inferred) | `ndh^16` spec |
| `jc_vegetation_bump.gdshader` | VegetationBump (VS24/PS47) | `t2.w` unknown (§5.7) |
| `jc_vegetation_tex1a.gdshader` | VegetationTex1A (VS100/PS101) | unlit `2*d*LightColor` |
| `jc_decal.gdshader` | DecalPoster/Alpha/Overlay/Faction/FactionDecal (VS60/PS62) | poster blend-vs-test + polygon offset open (§5.7) |
| `jc_skinned.gdshader` | 13 `*Skinned*` names (VS39/41/42/43/45/46/54) | original CPU skinning → Godot GPU skinning (native policy change) |
| `jc_emissive.gdshader` | EmissiveAlpha, AdditiveAlpha (VS56/PS57) | unlit `texel*const`; additive is a material-level blend choice |
| `jc_water.gdshader` | Water body — VS `0x20901700` / PS `0x20901260`; WaterSurface (VS63) | frame-4230 verdict `2*v0`; planar reflection optional, default off |
| `jc_shadow_mask.gdshader` | Projected shadow-mask casters (§5.6) | caster-side coverage write only |
| `jc_terrain_detail_overlay.gdshader` | TerrainDetailHighEnd (ps `0x20983850`) | 2×3 tiles 128×192 m, 17×17 verts, mip2 encoded as uniforms |

All shaders are `shader_type spatial` with `render_mode cull_back,
unshaded, fog_disabled`: the decoded programs carry their own light and
have no fog term, so engine lighting/fog must not add on top.

## Alpha / pass policy (Godot 4.4)

Godot 4.4 routes any material that writes `ALPHA` to the transparent
pipeline (spatial shader reference). Mapping of the §5.7 native policy:

- Opaque / alpha-test families (terrain, diffuse, facade, chrome,
  carpaint, specular, skinned, shadow mask): **no `ALPHA` write** →
  opaque, depth-writing pipeline. `DiffuseAlpha`'s cutoff is a manual
  `discard` (native cutoff 0.5).
- Genuinely transparent families (window, vegetation bump/tex1a, decals,
  emissive, water, overlay): **`ALPHA` write** → transparent pipeline
  (blend default = `SRC_ALPHA/INVSRC_ALPHA`, matching the native blend
  policy). Additive (`SRC_ALPHA/ONE`) and cutoff-vs-blend routing are
  material-level choices at wiring time (`render_mode blend_add` exists
  for additive; `ALPHA_SCISSOR_THRESHOLD` output exists for cutouts).
- Decoded alphas that equal `LightColor.w` (= 1.0 per the remaster
  renderer) are kept as comments, not writes, to preserve the opaque
  pipeline; re-enable at wiring time if a draw needs per-draw alpha.

## Deferred (not this increment)

Per the step-12 plan and the task brief:

- **Frame-4230 ROI + full-frame PSNR/SSIM metric gates**
  (composition+sun world 16.3561/0.604380/19.6193 vs stand-in
  16.3449/0.555720/22.4097) — frontend/runtime-verified; needs a GPU.
- **Minimap runtime tile bake** (guest 8×8 512² render-target path) —
  runtime; not a shader translation.
- **Material `.tscn` / scene wiring** — beyond the additive
  `shader_library.gd` reference; wiring pass/blend/cutoff per draw is a
  runtime step.
- **Planar reflection pass** — the water shader keeps the optional tap
  (`reflection_enabled`, default off per the §5.5 verdict); the mirror
  render pass itself is runtime.
- **Receiver-side shadow-mask tap + light matrix** (§5.6 exact receiver
  UV rows) — runtime wiring; the mask shader is caster-side only.
- **Road family** (VS21/PS23) — "not implemented: four-tap terrain-like
  composition needs engine normal/noise sources; generic path only"
  (§5.7); no shader translated.
- **VegetationTex1** (VS94/PS95) — deferred pending COLOR0 capture (§5.7).
- **VegetationFoliageBillboard** — CPU card expansion, no original
  billboard shader (§5.7/§2.1); nothing to translate.
- **Halo / Movie** families — not in the step-12 family list.

## Verifying (headless)

Shaders cannot be pixel-verified without a GPU. Structure check:

```sh
/Applications/Godot_mono.app/Contents/MacOS/Godot --headless --path godot \
  --script res://scripts/shader_library.gd
# exits 0 when every shader parses, 1 otherwise
```

or load every file programmatically:

```gdscript
const JCShaderLibrary = preload("res://scripts/shader_library.gd")
var result: Dictionary = JCShaderLibrary.load_all()  # path -> Shader|null
```

`load()` parses the shader text (shader_type, render modes, uniform
declarations and hints), and the headless dummy renderer's
`shader_set_code` additionally compiles/type-checks the GLSL — it caught
a `vec3`×`vec4` type error headlessly during this campaign. Full GPU
compilation and pixels stay frontend-verified (see §Frontend verify
below).

## Frontend verify (user, on a GPU)

1. Each shader compiles in-editor (open each `.gdshader` in the shader
   editor; assign to a `ShaderMaterial` on a test mesh).
2. `COLOR` behaviour for meshes without a vertex-colour stream (the
   `use_vertex_color` switches assume you set 0 for plain draws).
3. Water `SCREEN_UV` Y orientation vs the decoded `oT1` (§5.5).
4. Env-cube binding: assign the decoded record `4021725589` cube to
   `env_cube` on facade/window/chrome materials.
5. Frame-4230 ROI/metric comparison against the named baselines (the
   deferred gate).
