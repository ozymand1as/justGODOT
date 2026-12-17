# justGODOT — Progress Review + Detailed Next Steps

_Last updated: 2026-12-17. Companion to `implementation-plan.md` and `decoding-reference.md`._
_All audit history in `../WORKLOG.md`._

This document reviews what is built, verified, and committed, and lays out the
remaining work in dependency order with concrete sub-steps and verification
approaches. It is the forward-looking plan for finishing the Godot port.

---

## Part 1 — Progress review

Everything below is on `origin/main`, pure C++20 GDExtension (unless noted),
provenance-labelled, and corpus-verified against the real game install
(`JC_GAME_ROOT=…/jcause/game`). **492 C++ tests + 27 GDScript tests green.**

| Area | Delivered | Verification evidence |
|---|---|---|
| **M0 scaffold** | Godot/CMake GDExtension, `JCGameRoot` composition root, `JCAssetManifest` (read-only, cache-key), CI (hygiene/gdlint/clang-format/C++/GDScript), synthetic fixture policy | C++ + GDScript harnesses run; no assets in CI |
| **M1 archive** | pc.tab + cumulative 5-ARC stream + SARC v4 lookup + Raw Property tree + typed errors | 7,000 records; 3,309 SARCs / 199,902 entries; malformed-input failures |
| **M2 textures** | DDS DXT1/3/5 + uncompressed + palette + BMP + TGA → top-down RGBA8; mip/cube retention; Godot material foundation (basic StandardMaterial + 8×8 magenta missing-texture diagnostic) | 20,719 images, zero failures; decoded-byte total exact; both sample hashes match |
| **M3 models** | RBMDL (18 material families, skin opt-in), `.lod`, `.blo`, `.cgd`; `JCMeshBridge` RBMDL→ArrayMesh (per-material surfaces, signed-volume winding, source-local Y-up m) | 92,761/93,292 `.rbm` parse (531 skinned); `.lod` 2,763 + `.blo` 871/893 parse |
| **M4 terrain** | GlobalHeights heightfield + 3 scale models + source selector; `JCTerrainBridge` drawn/collision-shared triangle plan; GlobalTerrainData chunks + RLE layer/COLOR3-4; `JCWorldAssembler` (beach-frame scene + frame-4230 camera); `JCTextureBridge` (albedo assignment) | chunk 316 offsets/FNV/mean exact; beach-frame assembly structural + deterministic |
| **M5 characters** | SKL v1 (bind + inverse-bind preserved), ANIM v2 (+ IEEE-754 f16), CPU skinning seam (§3.3 formulas, name-remap, TravelFrame), `JCCharacterBridge` (Skeleton3D + Animation) | rico/KC_001 bone counts; clip durations exact; bind-pose identity |
| **M6 missions** | Mission reader (objectives/triggers/spawns + dialog/timer/music/relay/counter) + CSV text + deterministic MissionRuntime (objective/trigger/timer/relay/counter/dialog/music/spawn, idempotent, unhandled-token report) + `JCMissionBridge` + `JCWorldCommandConsumer` | a1m1: 956 roots, §8.1 census exact; objective text + marker exact; VM deterministic |
| **M7 audio/roads** | CSW2 `.sab` + CTF2 `.sob` banks; RDS road networks | 416+219 banks, 8,658 descriptors (exact rate histogram); 599 `.rds` exact census |
| **Prototypes** | `.ee`/`.epe` agent+vehicle fields (string/mount/gun limits/health/weapon/faction/death tokens) | 642 `.epe` → 100 vehicle / 247 agent / 295 unknown, 0 failures |
| **M8 physics** | PFX tagged graph; `JCPhysicsWorld` (pinned Jolt v5.7.0 + stable-ordering patch, gravity −22, dt 1/120); PFX→Jolt shape/COM mapping; deterministic capsule controller (§7.10); `JCPhysicsBridge` (rigid + capsule + PFX populate) | 385,526 objects, 0 malformed; **bit-exact determinism** (same-setup/permuted/cross-process) |
| **Spawn/actor spine** | `EntityRegistry` + `ActorFactory` (stable spawn indices, generation tagging, tombstones, slot reuse) + `JCActorBridge` (actor node lifecycle) | 18+4 tests; stale-handle/tombstone/determinism proven |

**Key fixes during the work:** `.gitignore` `core` pattern wrongly ignoring
`src/core`; duplicate `libjc_core.a` link; **Jolt symbol collision** with Godot
4.4's built-in Jolt (macOS fixed via exported-symbols list — Linux/Windows
pending); DXT3 "discrepancy" proven a false alarm (jcause layout *is* standard).

**Explicitly deferred:** rendering capstone (pixel verification), world/chunk
streaming, HUD/minimap, vehicles, water/boats, ragdolls, FMV, saves, and all of
M9–M15.

---

## Part 2 — Next steps (detailed, ordered by dependency)

### 1. Spawn realization — `WorldCommand` → actual actor nodes (highest leverage for "playable")
**Why:** everything upstream is built (consumer, registry, factory, prototype
reader, mesh bridge, actor bridge). The missing link is the orchestration.
- **1a. Spawn-point resolution:** given a spawn `WorldCommand`
  (`spawn_agent/vehicle/object`, `subject` = stable spawn index), look up the
  spawn point in the decoded `MissionDefinition` (§2.8: Matrix4x3 transform,
  `.ee` template, deferred-vs-present spawn trigger). Resolve `.ee` → `.epe` via
  `jc_resolve_epe_reference` (basename + extension swap, case-insensitive).
- **1b. Prototype → visuals:** from the resolved `.epe`, read body `.lod`
  (+ skeleton `.skl`, animation sets, health, weapon for agents; mount/seat for
  vehicles). Resolve `.lod` → first parseable `.rbm` (existing `.lod` reader) →
  mesh via `JCMeshBridge`.
- **1c. Spawn into the world:** create the actor via `ActorFactory` (stable
  spawn index + generation) and the node via `JCActorBridge` (MeshInstance3D at
  the spawn transform, yaw from the Matrix4x3 forward). Register in
  `EntityRegistry` with generation tagging.
- **1d. Deferred spawns:** empty `spawn_trigger_tokens` = present at level load
  (`start_level`); non-empty = deferred until that event token fires (handled by
  `MissionRuntime`).
- **Verify (headless):** synthetic mission + `.epe` + `.rbm` + mesh provider →
  spawn `WorldCommand` produces a registered actor + placed node with the exact
  spawn-point transform; deferred spawn only fires after its trigger token;
  determinism across two runs; no duplicate actor on slot reuse.

### 2. WorldCommand consumer → real side effects (the remaining sinks)
The consumer already dispatches into typed effect lists + sinks. Wire each sink
to its realizer:
- **Spawn sink →** step 1 above (actor spawn).
- **Audio sink (`play_audio`, `start/stop_music`) →** new **AudioDirector**:
  resolve by **bank slot** (not filename) via the audio-bank reader → S16LE PCM →
  `AudioStreamWAV`/`AudioStreamPlayer(3D)`. Buses: Master / SFX / Music /
  Dialogue. Dialogue + music selection comes from decoded mission objects +
  tokens (start/finish, CMusicObject start/stop/switch). Fade/volume/priority =
  labelled native until decoded.
- **HUD sink (`show_hud`) →** HUD root (step 6). `hide_hud`/`show_hud`,
  `invulnerable_rico`/`vulnerable_rico`, `ai_blind_all`/`ai_unblind_all` are
  **transient runtime flags** (not saved; restore = visible/vulnerable/sighted).
- **Teleport/checkpoint/movie/status sinks →** teleport (position),
  checkpoint-request service (fixed-step boundary), movie queue (FMV, step 10),
  invulnerability/blindness toggles (runtime flags).
- **Verify:** sink invocation order + correct payload mapping; unhandled kinds
  still retained verbatim; determinism.

### 3. Player controller + fixed-tick game loop (`GameRoot.step_once`)
- **Fixed clock:** `physics_ticks_per_second=120`, integer `uint64 tick`,
  `dt=1/120`; rendering interpolates only, never mutates simulation.
- **Step order (§6.1, tested):** consume one quantized `JCInputFrame` → mission
  token/command boundary → player + agent controllers → AI decisions + spawn
  commands → vehicle controllers → projectiles/effects → **physics step in stable
  ordinal order** → apply outcomes/deaths/health/tokens → animation cursors →
  checkpoint service → diagnostics/hash → interpolation state.
- **Player:** kinematic capsule (capsule controller §7.10) driven by
  `JCInputFrame` (stable action bits + quantized axes); live input and replay
  share the entire simulation path; no wall-clock SDL/Godot events driving
  mission time.
- **Camera:** native third-person default (1.8 m up, 3.8 m back, 0.9 m side;
  first-person 0.62/0.48), camera segment 0.25 m margin / 0.6 m min, eye-pull
  0.12 m, bounded push 3.5 m, vegetation AABBs camera-only (never collision).
- **Verify:** identical input → identical state hashes; replay determinism;
  modal tutorials are mission state dismissed by input, never bypassed.

### 4. Physics simulation integration (beyond the current bridge)
- **Terrain collision:** heightfield height cache/heightfield (not MOPP terminal
  keys); runtime 144×144 @ 4 m shape; Jolt quads main diagonal vs analytic
  anti-diagonal → resample analytic surface **2×** to 32 m nodes (4× rejected by
  ragdoll evidence).
- **PFX shapes → Jolt (done) +** `hkBvShape` detailed child @0x08 for collision,
  bounding @0x04 only broad phase/plane gate; COM offset rule (`-c` shape offset,
  `+c` render shift); dynamic storage mesh → convex hull, static → MeshShape;
  MOPP one-leaf flatten.
- **Stable ordering:** terrain/static/player/agent/vehicle/prop/ragdoll/joint
  stable ranges; contact sort keys + constraint/CCD tie-breaks by effective
  ordinal; post-restore creation appends logical slots without renumbering.
- **Water proxy:** kept in the main collision world, **filtered out of the Jolt
  copy** (so hulls don't rest on a solid sea plane).
- **Ragdolls:** 11-part/10-joint Jolt model + native masses/damping (labelled,
  not decoded); `GroupFilterTable` disables only self-collision; warm state
  (contacts, joint lambdas, sleep spheres/timers, previous dt, kinematic capsule
  history, vehicle history) as separate versioned data — never Jolt
  IDs/SaveState streams.
- **Verify:** recreation/permutation bit-exact over fixed steps incl.
  inter-ragdoll contacts; capture/mutate/restore == uninterrupted continuation
  incl. cross-process; old v1/no-checkpoint bytes identical.

### 5. HUD + minimap (M7)
- **Layout from decoded GUI data:** `CGuiMiniMap` rect
  `x=0.874,y=0.00995,w=0.112,h=0.16` → (559,5,72,77) @ 640×480;
  objective/subtitle/combat panels with the decoded rects at 640×360 / 1280×720;
  `font_hud_medium` / `font_pda_small`.
- **Minimap (two paths):** (a) research/fidelity target = runtime tile bake —
  8×8 tiles of 512² per 4096 m cell via `SubViewport` top-down render or proven
  CPU splat; (b) current labelled equivalent = height ramp (10 stops) +
  `hud_minimap_raster` additive + jun road polylines (straight CP polylines beat
  Chaikin). Zoom curve:
  `target=clamp(1.3-(hspeed-3)/20,0.3,1.3)`,
  `z+=(target-z)*dt*(target>z?1.2:0.1)`, `radius=(rect_w/2)*4096/z`;
  **no separate ground clamp**. Markers clamp to edge (others skipped), player
  centred (heading-up/north-up), compass disc bottom-right, north arrow, altitude
  meter `AGL=max(0,y-ground)/full_scale`. **No vehicle icons** (no decoded icon
  type).
- **Verify:** HUD rect/layout at 640×480 + 1280×720; minimap transform/zoom match
  recovered states (frame 4230 z=0.3000006, walk-4600 z=0.8052009, npc-3000
  z=1.1857022); NPC heading residual ≈9° stays open.

### 6. AudioDirector (M7)
- One mixer → Godot buses (Master/SFX/Music/Dialogue). `AudioStreamPlayer3D` for
  world sounds (decoded attenuation/pan 10/100/1 or per-object),
  `AudioStreamPlayer` for 2D music/UI.
- Voice allocation + priorities centralized; **no subsystem opens its own
  device/mixer**. CODA-equivalent completion feeds the mission clock
  (dialogue/music completion is mission input, not cosmetic).
- **FMV audio:** multi-track Bink → per-track WAV (all original tracks mapped,
  not "first stream only"); one exact PCM slice per presented frame.
- **Verify:** radio cue chain (`50m Trigger` → `mission_sheldon_m01_39` → 1.0 s
  timer → `mission_sheldon_m01_38`) resolves; zero underruns on the reference
  host.

### 7. World/chunk streaming (M4)
- **Chunk state machine:** `Unloaded → Queued → Reading → Decoding →
  ReadyToAttach → Live → Retiring`. Workers read/decode; **only the main thread**
  creates/mutates `Node`/`Resource`/`RenderingServer`/`PhysicsServer`; ready jobs
  attach via `call_deferred`.
- **Selection:** load terrain (GlobalTerrainData) + `.blo` instances by
  camera/player cell with hysteresis; prioritize current mission objective +
  visible chunks over speculative neighbors; eviction by last-used chunk +
  pinned-mission state (never wall-clock nondeterminism).
- **Budgets:** bounded chunk-attach time + texture upload per frame; no
  synchronous whole-island decode (never the 14.6 GB corpus);
  `MultiMeshInstance3D` for static instances (no per-prop node explosion).
- **Verify:** camera travel produces no synchronous whole-chunk stalls beyond
  budget; two identical travels → identical scene/resources + frame hashes; zero
  worker-thread node creation; M0 beach identity stable.

### 8. Land vehicles (M9)
- **Native RPM/clutch model** from authored `.pfx` curves (route evidence first):
  `rpm'`, `f_t`, `f_r` (clamped ≤0.95), `T_net=peak*f_t*(1-f_r)`, `ratio`,
  `wheel_rpm`, `slip`, `engagement`, `transmitted`, `axle_force`, `omega`, RPM
  update + clamp; one shift/step; negative throttle → reverse gear −1. Engine
  inertia 0.5 + damping 0.2 are Jolt defaults, not authored.
- **Jolt VehicleConstraint backend** (explicit labels): steering sign negated at
  the Jolt call site only; nonzero input wakes the chassis; **clutch
  `strength=max(derived,100)` is a labelled stand-in** (five derived forms
  failed; do not refit without Havok evidence); native RPM/gear/clutch-slip/
  torque are checkpoint state; shift points unit-proven only until a route
  upshifts.
- **Seats/mounts:** driver-seat `0x5796b6e7` basis `diag(-1,1,-1)`, translation
  `(-0.4,0.63,-0.44)`; actor = seat_world × translate(−posed_pelvis_local);
  mounted-gun limits/rates from named rows (M60 id 5, damage 100, range 75,
  0.075 s); gunner clip `using_mtd_gun.anim` (0.400 s, 33 tracks), wrist-midpoint
  pivot, re-solve socket+yaw 4× (else 2.7 m miss).
- **Native route planner:** 10 m A* over heightfield + inflated OBBs (400k cells,
  6 km, 36 m margin); road graph from `.rds`; retry tiers (goal disc →
  zero-inflation half-cell → nearest reachable closed cell + exact goal);
  stuck/recovery ladders; **never call the native route an original patrol
  graph**.
- **Verify:** entered native + Jolt routes drive/exit after restore with
  reference hashes; named-prototype A/B (LAVE_006 MG/MG Front 80/25 km/h,
  LAVE_007 90/30) uses authored speeds + deterministic completion; hashed
  Sheldon/flagship routes unchanged unless a named intentional change is
  documented.

### 9. Water, buoyancy, boats (M10)
- **Water body:** `ArrayMesh` clipmap, levels 5..12 (32..4096 m), 8×8
  cells/level, recentre on 32 m eye crossing; sea mask keeps cells with
  centre/corner below 70 m; default `2*v0` body when the reflection target is
  black (frame-4230); native sky/foam blend is a separate labelled option;
  horizon haze `smoothstep(2500,9000,dist)*0.7`.
- **Generic buoyancy (exact guest formula):** sphere cap volume/area by
  `depth=c.y−w` vs radius; `F_lift=1000*Boyancy*V*9.82`; drag normal
  `−0.5*A*Drag*|vn|*vn` + tangent `−0.5*A*Drag*SideArea*|vt|` (skip when
  |v|²≤1e-4); applied at sphere centre; accumulator ΣV m³; plane gate strict
  `water_level > transformed_AABB.min.y` (+0.15 expansion); dispatch order
  Boyancy → boat propulsion → tail → integrate.
- **Damping tail:** seed = attach-time body mass;
  `dampVal=1000*ΣV*1.1+seed`, `factor=min(1,prevDampVal/dampVal)`, `vy*=factor`,
  inverse mass/inertia scaled by `seed/dampVal`; no X/Z permutation; gravity
  unscaled by rewritten inverse mass; `v += inv_mass*dt*F`, `v += dt*gravity`,
  `v *= max(0,1-rate*dt)`.
- **Boat engine/rudder:** throttle symmetric (no clamp/abs); prop point
  `EnginePos+PropOffset.y*EngineAxis`; thrust
  `normalize(cross(right,EngineAxisWorld))*throttle*MaxAccel*force_scale`, strict
  displacement gate `ΣV>limit`; rudder only when |v|>0.5 with the curve
  breakpoints (0,4,8,12,16,20,24,180) and upright gate `up.y>0.85`; tail
  `J_tail=-dt*FrontArea*Drag*|v|*v` (SEVE_008 inert).
- **Sea chassis:** plain dynamic bodies (no VehicleConstraint/wheels/limiter),
  `mGravityFactor=9.82/22=0.4464`, sea damping 0.6/2.0 on the decoded branch,
  hull = convex hull of visual RBMDL (44 extremes), pivot = decoded COM with
  `OffsetCenterOfMassShape(-shapeCOM)`, tensor diag 3.2e6.
- **Verify:** SEVE_008 floats + drives in the guest-derived speed band (current
  decoded model max 17.457 m/s vs guest 17.439), two runs identical; **never use
  the land slab model for ships** (it launches them); dry-land routes
  byte-identical.

### 10. FMV + presentation (M11)
- **Offline FFmpeg conversion** by manifest: original `.bik` →
  `build/import/video/<hash>/{video.ogv|webm, audio-<track>.wav, metadata.json}`
  (source hash, frame size/count, fps num/den, track mapping, output hashes,
  FFmpeg version). `M01Intro.bik` 2,470 frames @29.97 = 82.416 s; `M01Outro.bik`
  1,563 = 52.152 s.
- **Playback:** `VideoStreamPlayer` + mixer for **every** original audio track at
  authored fps; fullscreen `Control`/`TextureRect` with `stretch` and
  aspect-preserving `letterbox` modes; mission timing from the mission clock —
  **decode never advances mission state** (frame N due at
  `wall_start + N/29.97`; mission steps = `round(duration/(1/120))`).
- **Frontend:** menu → new game → retail load → intro → gameplay → outro order +
  HUD transitions; settings/save slots; sequence fades are full-screen black
  overlays (not the original post shader).
- **Verify:** intro/outro play all tracks at authored fps with zero dropped
  frames/underruns in the reference run; menu-to-game-to-outro order matches
  evidence; no movie decode advances mission state.

### 11. Saves + checkpoints (M12)
- **Versioned native format:** small header, bounded little-endian sections,
  payload hash; ordinary no-checkpoint records stay byte-identical to native v1;
  checkpoint schemas appended + independently versioned; old readers stay
  available.
- **Validation first (before any state mutation):** reject unknown versions,
  truncation, excessive counts, non-finite values, duplicate/unknown identities,
  trailing bytes; cross-backend restores fail closed with named reasons.
- **Checkpoint content:** mission cursors, player health/armour/ammo/weapon,
  spawn masks, agents/vehicles by stable index, AI/RNG/route state, mounted
  weapon slot, live projectiles, ragdoll/warm state, particles, animation,
  locomotion, interactive vehicle, backend-specific state. Immediate vs delayed
  remain distinct records (fixed-step servicing = labelled native policy).
- **Restore:** explicit + default-off initially (death restore first);
  cross-process export/import opt-in, exclusive-create, validates
  mission/assets/schema; never overwrite a user save slot. Original
  `JCSaves.sav` (profile chunk `0x4000`, slot *n* at `n×0x14000+0x4000`) is a
  **different format** — do not reinterpret.
- **Verify:** v1 + every checkpoint schema reads; malformed files reject before
  mutation; capture/mutate/restore == uninterrupted in-process + cross-process;
  no restore silently adopts a new spawn / wrong backend / mismatched mission.

### 12. Material/render parity campaign (M13)
- Translate remaining original shader families into small Godot shaders with
  names + evidence comments: terrain ps_1.1 composition + decoded sun (travel
  `(-0.293697,-0.813998,-0.501149)`, diffuse `(0.386907,0.360614,0.350512)`,
  ambient `(0.276105,0.295636,0.272198)`), Diffuse/VertexColors/Bump variants,
  Facade/Window/Chrome/CarPaint (decoded env cube record `4021725589` in pc3,
  128² DXT1 six-face), Vegetation, decals, skinned, emissive, water body +
  optional planar reflection, projected shadow mask + terrain-detail overlay.
  **No universal PBR conversion.**
- **Frame-4230 gates:** terrain/water/shadow/HUD ROI + full-frame metrics against
  named baselines (composition+sun world PSNR/SSIM/mean 16.3561/0.604380/19.6193
  vs stand-in 16.3449/0.555720/22.4097); projected shadow mask (1024² X8R8G8B8,
  exact receiver UV rows) and TerrainDetailHighEnd overlay (2×3 tiles 128×192 m,
  17×17 verts, mip2).
- **Minimap runtime tile bake:** investigate + implement the guest 8×8 512²
  render-target tile path if decodable (else keep the labelled ramp+raster+roads
  equivalent).
- **Verify:** per-material dispositions backed by source/capture evidence;
  metrics improve against named baselines without changing unrelated state.

### 13. Broader mission support (M14)
- Mission catalog + data-driven scene resolution (no hardcoded A1M1 script);
  additional decoded mission classes + actor mechanics.
- **Generic player/AI navigation incl. multi-level interiors** — a real planner
  or a precisely reported ceiling; no route declared complete by teleporting.
- Per-mission acceptance scenarios selected by evidence, each with a named route
  + completion definition + deterministic evidence; **A1M1 stays green**
  throughout.
- **Verify:** each new mission has a named route, completion definition, and
  deterministic evidence; unhandled-token ceiling only decreases with every
  remaining token named.

### 14. Optimization + release hardening (M15)
- Profile + optimize batches/uploads/memory/workers: MultiMesh/chunk batching,
  async mip/LOD uploads (no per-texture fence per draw), GPU resources installed
  after readiness (previous valid LOD or labelled pending path).
- Full-suite CI: corpus gates opt-in (7,000 pc.tab, 3,309 SARCs/199,902, 20,719
  images, RBMDL/material census, PFX/MOPP sets); save migrations; installation
  robustness.
- Instrumentation: archive bytes read/cache hits/jobs, meshes/instances/draw
  calls/triangles per chunk+LOD, texture bytes live/uploaded, physics
  bodies/islands/steps/sleep/contact pairs, audio voices/underruns, movie queue
  drops, mission tick/hash + checkpoint bytes, frame p50/p99/1%-low split
  sim/render/I/O/attach. **Performance changes require A/B capture + unchanged
  simulation hashes.**
- Packaging: generated Godot resources + manifests only (no original files unless
  user-supplied locally); converted content uncommitted; cache invalidation via
  `hash(pc.tab bytes + ordered pc*.arc sizes/hashes + importer_schema + Godot
  version)`; diagnostics + user docs; no hardcoded source-tree path; never mutate
  the installation.
- **Verify:** full suite green with no known-red gate hidden; two complete A1M1
  runs byte-identical in canonical state + expected captures; performance reports
  distinguish sim/render/I/O/attach, no universal fps claim; package runs without
  the source tree hardcoded and without mutating the install.

---

## Part 3 — Cross-cutting constraints to keep in mind
- **Headless environment:** this session verifies Godot **headless** (no
  GPU/display), so M3/M4/M7/M13 rendering acceptance (PPM/ROI pixel gates)
  **cannot be confirmed here** — those need a real display or a virtual
  framebuffer. Logic/determinism/data are verified; pixels are not.
- **Jolt symbol isolation:** macOS fixed via exported-symbols list;
  **Linux/Windows still need the equivalent** (version script / .def) before CI
  can run the physics bridge in-Godot without crashing.
- **Jolt clutch stand-in:** `strength=max(derived,100)` is labelled; five derived
  replacements failed — do not refit without new Havok evidence.
- **Motion-7=static is a labelled inference** (zero mass + zero inertia also fits
  kinematic); **COM sign convention is open** (literal vs "natural" reading
  differ by sign of C — pinned by tests, one-line fix documented).
- **Doc corrections to carry forward:** `.rds` distinct count is 90 not 92 (599 =
  all SARC entry instances across 351 containers); `.epe` census is 642 not 641;
  Sheldon resistance pinned 0.25/0.35/1.0; pfxBoyancy layout
  `SphereRad@0x00/Boyancy@0x04/Drag@0x08/SideArea@0x0C`, spheres inline @0x34.
- **Evidence discipline:** every importer/behavior stays labelled
  (`decoded`/`oracle-measured`/`native`/`fallback`/`unknown`); no approximation
  is promoted to `decoded` by a passing test; determinism is a release blocker.

**Recommended immediate sequence:** (1) spawn realization → (2) remaining
WorldCommand sinks (audio/HUD) → (3) player controller + fixed-tick loop → (4)
physics simulation integration → (5) HUD/minimap → (6) AudioDirector → (7)
streaming → (8) vehicles → (9) water → (10) FMV → (11) saves → (12) parity →
(13) broader missions → (14) hardening. That order unblocks the A1M1 playable
slice fastest while keeping every step headlessly verifiable.
