# justGODOT — Full Playability Plan (what is left, and how to build it)

_Last updated 2026-12-18. Companion to `docs/next-steps.md` (steps 1–14 complete),
`docs/decoding-reference.md` (evidence), `docs/implementation-plan.md` (architecture)
and `docs/handoff.md` (D1–D5 decisions). Audit baseline: `main` @ `c2273c1`
(775 ctest tests incl. extension smoke, 27 GDScript tests, 17 shaders parsing), clean tree._

---

## 0. TL;DR

- **Headless core is complete.** Every shipped-data reader, the deterministic
  physics/runtime seams and the reference-mission VM logic are implemented and
  tested (775 ctest + 27 GDScript). All 14 `docs/next-steps.md` steps are done.
- **The running game does not exist yet.** `godot/scenes/main.tscn` is a bare
  `Node` with `game_root.gd` (manifest + debug log + integer tick). No 3D scene,
  no world, no player, no input, no HUD, no audio, no menus. The extension
  classes are **bridges** (pure data → Godot resources), not a game.
- **What remains is the runtime + presentation layer**:
  1. game session / fixed-tick loop / input / camera (W0, W4),
  2. mission → world loading + streaming + spawn orchestration (W1),
  3. rendering: material/shader wiring, terrain, sky, water, vegetation,
     shadows, particles/decals (W2),
  4. skinned characters + animation playback / animation state (W3),
  5. mission gameplay wiring: trigger volumes, remaining VM tokens, sequencer,
     teleport, movie queue, checkpoint requests, objectives (W5),
  6. combat, weapons, damage, death/ragdoll + AI (W6),
  7. vehicles: seats, drive, mounted guns, route follow (W7),
  8. water/swim/boats (W8),
  9. HUD/minimap nodes, audio playback, FMV playback, front-end menus,
     save/load UI (W9–W11),
  10. other missions + hardening (W12–W13).
- **Recommended order**: **P0 Runtime shell → P1 Walk the beach → P2 A1M1 runs
  end-to-end (VM/triggers/spawns/FMV/HUD/checkpoint) → P3 Combat + AI → P4
  Vehicles → P5 Water → P6 Full presentation (shaders/particles/shadows/audio/
  menus) → P7 Breadth + release.** A1M1 is the acceptance slice; every phase
  closes with a named deterministic gate (headless) and a frontend check.

---

## 1. Definition — "full playable, including visuals"

**Primary acceptance target: A1M1** (the original game's first mission, `a1m1_mission.bl`,
956 roots, 5 objectives) played by a human from the main menu to mission complete.

1. **Human input.** Keyboard + mouse drives everything: menu → Play → intro FMV
   → `Start (Teleport)` → freefall → deploy parachute → land → 5 objectives →
   outro FMV → mission complete → save/continue. No test director, no test
   placement; every teleport is a decoded mission command.
2. **A1M1 content** is wired from the decoded mission definition: objectives,
   31 agent spawn points + 27 vehicle spawn points (`CAgentSpawnPoint` ×31,
   `CVehicleSpawnPoint` ×27 in the 956-root census), triggers, timers, relays,
   counters, dialogs, music, teleports, sequencer
   (`InGame1-Roadblock_01.seq`), checkpoints, FMV (`M01Intro.bik` /
   `M01Outro.bik`), `sheldons_car` + mounted-M60 section, the roadblock and
   safehouse legs.
3. **Visuals.** Terrain composition + decoded sun, material/shader families,
   water body, vegetation, projected shadows + overlay, particles/decals,
   skinned/animated characters and agents, vehicles, HUD/minimap, FMV.
   Pixels are frontend-verified; the existing frame-4230 gate is the named
   baseline (`16.3561 / 0.604380 / 19.6193`, composition+sun).
4. **Audio.** Music (`MUSIC_*` assets), dialogue (`mission_sheldon_*` etc.),
   SFX (weapons, explosions, vehicles, water) through the AudioDirector.
5. **Persistence.** Manual saves + automatic checkpoints, cross-process
   deterministic continuation.
6. **Determinism.** Live input, replay and the deterministic route bot share
   one path. Identical input → identical state hash. Two complete A1M1 runs are
   byte-identical in canonical state and stage captures.
7. **Breadth.** The same path loads the other shipped missions data-driven
   (catalog, no hardcoded script); A1M1 stays green throughout.

**Non-goals:** original Havok parity, original-AI equivalence, fps claims, and
shipping original assets. Evidence vocabulary is unchanged (`decoded` /
`oracle-measured` / `native` / `fallback` / `unknown`); a passing test never
promotes `native` to `decoded`.

---

## 2. Audit — what exists now

### 2.1 Headless seams (implemented, tested, **not wired into a game**)

| Area | Delivered seam(s) | Tests |
|---|---|---|
| Archive / data | `pc.tab`, cumulative ARC stream, SARC v4, Raw Property, asset store, package cache | `test_archive_reader`, `test_sarc_reader`, `test_raw_property_reader`, `test_package_cache` |
| Asset readers | `.rbm` (RBMDL), `.lod`, `.blo`, `.cgd`, `.pfx`, `.epe/.ee` prototype, `.skl`, `.anim`, GlobalHeights, GlobalTerrainData chunks, CSW2 `.sab` / CTF2 `.sob`, `.rds` | one test per reader + corpus gates |
| Textures | DDS DXT1/3/5, uncompressed, palette, BMP/TGA → RGBA8; mip/cube retention | `test_texture_decoder`, `test_texture_corpus` |
| Terrain | heightfield parse, 3 scale models, 4 m cache cells, chunk reader, terrain collision byte heightfield (D1) | `test_terrain_reader`, `test_terrain_chunk_reader`, `test_terrain_collision` |
| Physics | Jolt v5.7.0 world (bit-exact), stable ordering, PFX→Jolt shape mapping (incl. hkBvShape/bounding, storage mesh, MOPP one-leaf), capsule controller, ragdolls + versioned warm state, vehicle RPM/clutch engine + real `VehicleConstraint`, native A* route planner, buoyancy/boat math | `test_physics_world`, `test_physics_bridge`, `test_pfx_shape_mapping`, `test_ragdoll`, `test_vehicle_engine`, `test_route_planner`, `test_buoyancy` |
| Player + loop seam | `JCInputFrame` (quantized), `JCPlayerController` (capsule), camera constants + `jc_third_person_camera_position`, 12-phase `JCSimulationStep` (phases 1, 3-player, 11 implemented; 2/4–10/12 are documented no-op seams) | `test_player_controller` |
| Runtime | `EntityRegistry`, `ActorFactory`, `JCSpawnRealizer` (spawn-point → `.epe` → `.lod` → `.rbm` → registry), `JCSpawnSink`, `JCWorldCommandConsumer`, `JCWorldCommandRealizer`, `JcChunkStreamer`, `JCAudioDirector`, `HudLayout`, `SaveSystem`, `CheckpointService`, `JCDiagnostics`, `Skinning` (pure) | `test_spawn_realizer`, `test_world_command_consumer`, `test_world_command_realizer`, `test_chunk_streamer`, `test_audio_director`, `test_hud_layout`, `test_save_system`, `test_checkpoint_service`, `test_diagnostics`, `test_skinning` |
| Mission | `MissionReader` (common + 8 typed classes), `MissionRuntime` (objectives/triggers/timers/relays/counters/dialogs/music/spawns), `MissionCatalog`, `MissionCsv`, token coverage audit | `test_mission_reader`, `test_mission_runtime`, `test_mission_support`, `test_mission_csv` |
| FMV | manifest/metadata, mission-clock timing, FFmpeg conversion (`tools/convert_fmv.py`; M01Outro converted), `tools/frame4230_gate.py` metric gate | `test_fmv_manifest`, `tests/python/test_frame4230_gate.py` (28) |

### 2.2 Godot-facing bridges (registered classes in `src/extension/register_types.cpp`)

| Class | Exposes | Limits |
|---|---|---|
| `JCProbe` | build metadata | — |
| `JCMeshBridge` | `build_from_rbm_bytes(bytes, allow_skinned)` → ArrayMesh + per-material descriptors, `StandardMaterial3D` only | no shader materials, no envelope cube, no material descriptor mapping |
| `JCActorBridge` | `spawn_actor(rbm_bytes, transform, name, kind, parent)` (MeshInstance3D), despawn, query | creation only; no animation/skinning |
| `JCCharacterBridge` | `build_skeleton(skl)` → Skeleton3D, `build_animation(anim)` → Animation | **no skin / SkinnedMesh binding, no playback/AnimationTree/IK** |
| `JCTerrainBridge` | `build_patch_from_heightfield_bytes(bytes, size, source_slot)` → ArrayMesh + triangle plan | single patch; caller-supplied |
| `JCTextureBridge` | `decode_image_bytes`, `texture_from_rgba8_level`, missing-texture | no mip-chain beyond level 0 |
| `JCMissionBridge` | `load_mission(bytes)`, `start_level()`, `advance(ticks)`, `process_token(dict)`, `state_hash()`, `unhandled_report()`, `reset()` | returns `WorldCommand` dicts only; no world side effects |
| `JCPhysicsBridge` | rigid bodies, capsule create/state/step, static boxes, `populate_from_pfx`, `step`, `body_count`, transform/gravity | **no terrain heightfield, no vehicle, no ragdoll** |
| `JCSpawnBridge` | `despawn_actor`, `actor_count` (script) + C++ `realize_spawn`/`realize_report` (not GDScript-bindable) | **full realizer setup (MissionDefinition + EntityRegistry + AssetResolver) not included** |
| `JCWorldAssembler` | `build_beach_frame_scene(blo_bytes, lod_assets, rbm_assets, terrain_request, texture_assets)` → root Node3D + instances + optional terrain + frame-4230 Camera3D | one fixture scene, caller-supplied bytes; archive lookup deferred |

### 2.3 Godot project (what a player would launch today)

| File | State |
|---|---|
| `godot/project.godot` | Godot 4.4, Forward+, 1280×720, 120 Hz physics tick |
| `godot/scenes/main.tscn` | single `Node` named `GameRoot` with `game_root.gd` |
| `godot/scripts/game_root.gd` | owns `JCAssetManifest` + `JCDebugLog` + integer `tick` + `step_once()`. **No WorldStreamer, MissionRuntime, PhysicsWorld, EntityRegistry, player, camera, HUD, audio or menu.** |
| `godot/shaders/*.gdshader` | 17 translated shaders, parse-clean headless (dummy renderer), **no material uses them yet** |
| `godot/scripts/shader_library.gd` | headless parse-check only |
| `godot/tests/*` | 27 tests (manifest, game root, main scene, texture material) |
| `godot/tests/extension_smoke/smoke.gd` | headless extension registration checks for every bridge |

### 2.4 Explicitly deferred items already recorded in code/docs

- `spawn_realizer.hpp`: the full realizer setup (MissionDefinition + EntityRegistry + JCAssetResolver) and the game-scene orchestration.
- `world_assembler.hpp`: the archive name→bytes lookup (JC_GAME_ROOT) is a deferred follow-up; only the beach-frame scene exists.
- `character_bridge.hpp`: Skin/SkinnedMesh wiring, AnimationTree playback, IK, `.as` sets.
- `world_command_realizer.hpp`: the Godot realization of the audio/HUD/movie/checkpoint/enable_actor records.
- `chunk_streamer.hpp`: Godot attach/evict (MultiMesh, node trees) deferred to the integration seam.
- `hud_layout.hpp`, `audio_director.hpp`, `save_system.hpp`, `checkpoint_service.hpp`: pure seams, no engine side.
- `fmv_manifest.hpp`: no playback.
- `jc_extension` / CMake: Jolt symbol isolation is macOS-only; Linux/Windows export equivalents pending.

### 2.5 Mission VM coverage snapshot (the visible gap)

`src/mission/token_coverage.cpp` (audit that the VM reports):

- **Handled**: `objective.add/complete/force/next`, `trigger.enable/fire`,
  `timer.listen/fire`, `relay.in/extra_enable/extra_disable`,
  `counter.enable/add/remove/complete/reset`, `dialog.start/finish`,
  `music.start/stop_switch`, `spawn.present/deferred`.
- **Unhandled (named)**: `command.spawn_object`, `command.enable_actor`,
  `command.show_hud`, `command.set_invulnerability`, `command.set_blindness`,
  `command.teleport`, `command.queue_movie`, `command.capture_checkpoint`,
  `token.timer.start_by_name`, `token.dialog.stop/abort/action`,
  `token.spawn.spawned/destroyed/killed`, `token.class.cyclical`,
  `token.class.sequencer`, `token.class.teleport`, `token.class.movie`,
  `token.class.checkpoint_request`, `token.class.force_pulse`,
  `token.class.day_cycle`, `token.class.relation_control`,
  `token.class.action_icon`, `token.class.item_drop`,
  `token.class.distance_trigger`, `token.class.creation_msg`,
  `token.class.map_icon`, `token.class.group_spawner`,
  `token.class.grenade_manager`, `token.class.simple_rigid`,
  `token.class.damageable`, `token.class.particle`,
  `token.class.sound_game`, `token.class.object_spawn_point`,
  `token.unmatched.unknown`.

`mission_reader` types only `CObjective`, `CTrigger`, `CAgentSpawnPoint`,
`CVehicleSpawnPoint`, `CDialog`, `CTimerObject`, `CMusicObject`, `CRelay`,
`CGuiCounterObject`; every other mission class (sequencer, teleport, particle,
force pulse, day cycle, relation control, action icon, item drop, distance
trigger, creation message, map icon, FMV, group spawner, grenade manager,
object spawn point, simple rigid, damageable, …) is retained **raw** — decoded
fields must be added before they can be spawned/acted on.

---

## 3. Gap list (what is left, ordered by dependency)

| ID | Gap | Blocks | Depends on |
|---|---|---|---|
| G1 | Game session / composition root / fixed-tick loop over all services; scene tree; state machine | everything | — |
| G2 | Godot input → quantized `JCInputFrame` (live + replay source) | player, menus | G1 |
| G3 | Camera node + follow/collision/aim/vehicle/freefall rigs | visuals, playability | G1, G4 |
| G4 | Mission→world content mapping + world scene assembly (terrain, `.blo` instances, `.cgd`, spawns) | visuals, mission | G1 |
| G5 | Chunk streaming in Godot (attach/evict, LOD, MultiMesh, budgets) | full-area playability, perf | G4 |
| G6 | Material descriptor → `ShaderMaterial` wiring (17 shaders, env cube, alpha policy) | visuals | G4 |
| G7 | Terrain rendering (chunk mesh/textures/atlas/composition) + terrain collision bridge | visuals, physics | G4 |
| G8 | Sky/atmosphere (native constants §5.10) + sun | visuals | G4, G6 |
| G9 | Water render + buoyancy/physics wiring + swim | visuals, A1M1 landing | G4, G6 |
| G10 | Vegetation reader + placement + meshes/shaders | visuals | G4, G6 |
| G11 | Projected shadow mask + overlay | visuals | G4, G6 |
| G12 | Particles/decals/effects (`particles.bl`, atlases, billboards, procedural fallback) | combat visuals, water | G4, G6 |
| G13 | Skinned character mesh + Skin + animation playback/state | characters, AI | G3, G4 |
| G14 | Player visual (Rico) + freefall/parachute + water locomotion | playability | G2, G3, G13 |
| G15 | Mission wiring: producers, remaining VM handlers, sequencer, teleport, movies, checkpoints, objectives | playability (A1M1) | G1, G4, G13 |
| G16 | Spawn orchestration in game (full realizer + `realize_report` + deferred spawns) | A1M1 population | G1, G4 |
| G17 | Combat/weapons/damage/health/death/ragdoll | playability | G13, G15 |
| G18 | AI: `.fsm/.bfsm` or native behaviour, navigation, combat, agent animation | playability | G13, G17 |
| G19 | Vehicles: spawn, seats, enter/exit, drive, mounted guns, route follow | A1M1 | G2, G3, G7, G17 |
| G20 | HUD/minimap nodes + HUD data (fonts/icons/art) + transient flags | playability | G1, G15 |
| G21 | Audio playback (bank → AudioStreamWAV/Player/buses/3D) wired to AudioDirector | playability | G1, G15 |
| G22 | FMV playback + front-end menus + settings + loading screens | playability | G1, G15 |
| G23 | Save/load/checkpoint UI + disk path + game-session integration | persistence | G1, G15, G22 |
| G24 | Other missions: mission ids/data, mission-specific classes, per-mission acceptance | breadth | G15–G19 |
| G25 | Performance/hardening: batching, async, instrumentation, cross-platform Jolt symbols, CI | release | all |

> G4's first task (mission→world mapping) is the only true **research** item:
> the original-world `level` → `.blo`/terrain-chunk selection is not documented
> in `decoding-reference.md` yet. It must be investigated before the world
> loader is fixed. Everything else can follow the evidence already recorded.

---

## 4. Workstreams and tasks

Each task lists the existing seams it consumes, the new files/APIs, verification
and the provenance rule. New pure logic goes in pure C++ (no Godot types);
Godot nodes live in `src/extension`; every test is headless unless marked
**frontend**.

### W0 — Game runtime shell (composition root, loop, session)

**Goal:** one deterministic `JCGameSession` that owns the service graph and runs
the 12-phase fixed step; a Godot scene tree that mirrors its snapshot.

- **W0.1 `JCGameSession` (pure C++, `src/game/` or `src/runtime/game_session.*`).**
  Owns: `MissionDefinition`, `MissionRuntime`, `EntityRegistry`,
  `JCPhysicsWorld`, `JCPlayerController`, `JCSpawnRealizer`,
  `JCWorldCommandConsumer` + `JCWorldCommandRealizer` + `JCSpawnSink`,
  `JcChunkStreamer`, `JCAudioDirector`, `HudState`, `SaveSystem` /
  `CheckpointService`, `JCDiagnostics`. Implements the 12 phases of
  `JCSimulationStep` (phase 1 input, phase 2 mission VM advance + drain,
  phase 3 player/agent controllers, phase 4 AI/spawns, phase 5 vehicles,
  phase 6 projectiles/effects, phase 7 physics step, phase 8 outcomes/deaths/
  tokens, phase 9 animation cursors, phase 10 checkpoint service, phase 11
  diagnostics/hash, phase 12 interpolation snapshot). Deterministic hash
  covers all state. *Accept:* headless test: two identical input sequences →
  identical tick/state/hash; every phase has a test seam.
- **W0.2 `JCGameBridge` (Godot-facing) / or explicit C++ session API called
  from GDScript:** `boot(install_root)`, `start_mission(id)`,
  `step_input(dict)`, `snapshot()`, `state_hash()`, `save_slot()`,
  `load_slot()`, `list_slots()`, `menu_action()`. Keep `JCSpawnBridge`-style
  separation (pure types in C++, Variant mapping in extension).
- **W0.3 Scene tree:** replace `main.tscn` with `GameRoot` → `World3D`
  (`Node3D`), `PlayerRig` (`Node3D` + `Camera3D`), `HudLayer` (`CanvasLayer`),
  `MovieLayer`, `MenuLayer`, `Audio` (`AudioStreamPlayer`s). GDScript or
  bridge creates nodes on the main thread. *Accept:* headless main-scene test
  finds the nodes and runs 10 ticks.
- **W0.4 Input bridge:** Godot `_input` / `Input` → quantized `JCInputFrame`
  (per `player_controller.hpp` contract: `move_x/move_z/look_pitch/look_yaw`
  · 127, action bits). Live and replay share the same `JCInputFrame` stream.
  InputMap actions: move, run, crouch, jump, attack, aim, enter/exit (F),
  use/parachute (E), reload, pause. Mouse capture; menu mode. *Accept:*
  headless quantisation tests + frontend capture.
- **W0.5 Tick loop:** `_physics_process` calls `step_once()` exactly once at
  120 Hz; rendering reads the interpolation snapshot (`JCGameStepResult`);
  no wall clock enters the simulation. Replay file = packed `JCInputFrame`s
  (already planned in `player_controller.hpp`). *Accept:* replay equality.
- **W0.6 State machine:** `Boot → FrontEnd → Loading → Playing → Complete |
  Failed → FrontEnd`; sub-states for FMV, pause, save/load modal. Allowed
  inputs per state. *Accept:* headless transition tests.
- **W0.7 Diagnostics:** extend `JCDiagnostics` with per-phase timing,
  chunk counts, body/voice counters; expose a snapshot for tests. *Accept:*
  deterministic counters.

### W1 — World content: mission → world, streaming, spawns (G4, G5, G16)

**Goal:** a mission's world (terrain, props, terrain collision, spawns) is
loaded, streamed and attached deterministically in the Godot scene.

- **W1.1 Archive content service (Godot):** `JCGameContent` (or extend
  `JCGameRoot`) owning `ArchiveReader` + `PackageCache`; name → bytes lookups
  for every asset type; exposes a read-only content handle to the other
  bridges. *Accept:* corpus test (JC_GAME_ROOT, opt-in) reads known entries.
- **W1.2 Mission → world mapping (research first).** Determine which `.blo`
  scene records / terrain chunks / `.cgd` placements belong to a mission
  (the mission `.bl` carries a `level` field `1803395037`; the original
  loader is the reference — dig `jcause/remaster/src/viewer/scene.cpp` /
  `viewer_main.cpp` or the decoder). Write the answer as an evidence note
  (likely into `decoding-reference.md` §2.5/§8.1 or a dedicated note) before
  coding the loader. If not decodable: document the native rule (e.g.
  load all `.blo` for the level) with a label. *Accept:* evidence note +
  one called-out mapping for A1M1.
- **W1.3 Terrain world mesh + collision:** build the terrain mesh from
  `GlobalTerrainData` chunks (base 128² DXT1 + 128² DXT5 normal + heights,
  grid 512 m chunks) using `JCTerrainBridge`; expose the terrain collision
  heightfield in the Godot-side session (`jc_terrain_collision_*` +
  `JCPhysicsWorld::add_terrain_heightfield`, with `scene_origin` from the
  terrain data); wire `JCPhysicsBridge`/session. Water level 70. *Accept:*
  synthetic terrain test (capsule rests), A1M1 terrain plan hash.
- **W1.4 Mission world scene assembly (extend `JCWorldAssembler` or new
  `JCWorldScene`):** plan + nodes for `.blo` instances, `.cgd` placements,
  terrain, water, sky (W2), spawn points, mission static objects. Returns a
  deterministic plan + per-record skips, never fabricated content. *Accept:*
  plan hash stable over runs; node count checks; frontend screenshot.
- **W1.5 Streaming:** wire `JcChunkStreamer` to the scene: `advance(view,
  focus)` at fixed ticks, attach/evict terrain chunks and object batches on
  the main thread; LOD from `.lod`; MultiMesh batching for repeated props;
  budgets in `JcChunkStreamerConfig`. *Accept:* deterministic streaming test
  with synthetic cells; attach/evict order pinned.
- **W1.6 Spawn orchestration (full realizer):** construct
  `JCSpawnRealizer(mission definition, entity registry, JCArchiveAssetResolver)`;
  feed present spawns from `MissionRuntime::start_level()`, deferred spawns
  from trigger tokens; map `WorldCommand` → `JCSpawnEffect` → `JCSpawnReport`
  → `JCSpawnBridge::realize_report(report, parent)` (needs a script-facing
  or session-facing call); register actors in `EntityRegistry`; handle
  despawn. *Accept:* synthetic mission + archive-backed resolver spawns in
  root order; deferred spawn fires only after its trigger token; determinism.
- **W1.7 Mission object classes:** decode the raw classes into typed members
  (`mission_reader`): `CParticleObject`, `CForcePulse`, `CSimpleRigidObject`,
  `CDamageableObject` (display, intact/destroyed `.lod`, health, tokens),
  `CObjectSpawnPoint`, `CItemDropHandler`, `CSoundGameObject`, `CCyclical`,
  `CGrenadeManager`, `CActionIcon`, `CGuiMapIcon`, `CDayCycle`,
  `CRelationControl`, `CFactionRelationSetter`, `CCreationMsg`,
  `CDistanceTrigger`, `CRelay`/`CDistanceTrigger` variants. Spawn them and
  hook their events. *Accept:* parse/plan tests per class; corpus census.

### W2 — Rendering (G6–G12)

**Goal:** a scene that looks like the reference: materials use the decoded
shaders; terrain, sky, water, vegetation, shadows, particles and decals are
drawn.

- **W2.1 Material system:** decode material descriptors (§5.3) and map
  `RbmMaterial` families → the 17 `godot/shaders/*.gdshader`; build
  `ShaderMaterial`s with texture slots, vertex-colour switches, env cube
  record `4021725589` (128² DXT1 six-face), constants; alpha/cutoff/blend
  policy per §5.7; keep `StandardMaterial3D` as labelled fallback.
  *Accept:* headless plan test (family → shader, slot → texture key);
  shader parse still 17/17.
- **W2.2 Terrain rendering:** chunk meshes from W1.3; terrain ps_1.1
  composition + decoded sun (travel/diffuse/ambient constants); layer/atlas
  textures, COLOR3/COLOR4, detail overlay; UVs per §5.1. *Accept:* plan test
  + frontend frame comparison.
- **W2.3 Sky/atmosphere:** native constants §5.10 (zenith/horizon/ground/sky
  ambient, fog start/end, sun disc/glow); Godot Sky shader or
  `Environment`; sun direction from §5.2. Label native. *Accept:* constants
  pinned by tests; frontend.
- **W2.4 Water render:** water surface from the decoded water geometry
  (28-strip tile grid) with `jc_water.gdshader`: `2*v0`, `t3` record
  `2815089603`, optional reflection default off; water level 70; shore foam.
  *Accept:* plan/geometry test + frontend.
- **W2.5 Shadows:** decoded projected shadow mask (1024² X8R8G8B8, receiver
  UV rows, light basis, casters, white clear) + `jc_shadow_mask` overlay;
  shadow box follows the camera (native rule); A/B on/off groundwork.
  *Accept:* mask plan test + frontend frame diff.
- **W2.6 Vegetation:** read `VegetationTypes.bin` / `VegetationSet.bin` /
  `GrassTypes.bin` / land-cover / `TreePoint` / `grass`; native placement
  (6,000 trees 7 m within 1,000 m, 1,485 grass within 120 m) + card/billboard
  expansion; `jc_vegetation_*` shaders; fallback list. *Accept:* placement
  plan test; frontend.
- **W2.7 Particles/decals/effects:** read `particles.bl` resources + atlas
  joins; billboard quads; muzzle/shell/impact/explosion/water ring/bubble
  behaviours; procedural fallback; decal quads; `jc_emissive`/`jc_decal`
  shaders. *Accept:* particle plan tests; frontend.
- **W2.8 Pass/alpha policy:** winding (already in `JCMeshBridge`), depth-write
  and sorting rules (§5.7), additive vs alpha blends, culling. *Accept:*
  material plan test.
- **W2.9 Frame-4230 gate loop:** capture the frame 4230 camera view in Godot
  and run `tools/frame4230_gate.py --rendered … --reference …`; confirm/refine
  the APPROX ROI rects; target composition+sun baseline. *Accept:* gate PASS
  (frontend).

### W3 — Characters, skinning, animation (G13)

- **W3.1 Skinned mesh node:** `JCCharacterBridge` → `ArrayMesh` (bone
  weights/indices, skin stream §2.2) + `Skin` resource + `MeshInstance3D`
  bound to `Skeleton3D`; name remap per `skinning`. *Accept:* headless
  resource test (bones/skin present).
- **W3.2 Animation playback:** `AnimationPlayer` over `JCCharacterBridge`'s
  `Animation`s; clips by name; loop/one-shot; root motion (`TravelFrame`);
  the simulation owns the cursor, Godot samples it. *Accept:* cursor test.
- **W3.3 Animation state machine (sim side):** idle/walk/run/jump/fall/land/
  crouch/aim/fire/enter/exit/drive/freefall/parachute/dead, transitions from
  player/vehicle/agent state; cursor included in checkpoint state.
  *Accept:* deterministic state-hash test.
- **W3.4 Player + NPC visuals (Rico + agents):** `.epe` body `.lod` → `.rbm`
  (skinned) + `.skl` + `.anim` clips; weapon attach socket; `.as` animation
  sets (deferred in §3.4 — decode only if needed). *Accept:* headless node
  structure tests; frontend capture.

### W4 — Input, player, camera, freefall/parachute (G2, G3, G14)

- **W4.1 Input bridge** — part of W0.4; replay source (`JCInputFrame` file)
  used by the deterministic route bot.
- **W4.2 Camera rig:** `Camera3D` following `JCPlayerState`; yaw/pitch from
  look deltas; offsets from `player_controller.hpp` constants
  (`kJCCameraThirdPerson*`, first-person, segment margin/min, eye-pull,
  bounded push); segment raycast against world; vegetation filter
  (camera-only AABBs); seat/freefall/aim FOV variants. *Accept:* pure camera
  tests (existing helper) + frontend.
- **W4.3 Player movement + collision:** wire `JCPlayerController` +
  `JCSimulationStep` phase 3 to the physics world (terrain heightfield +
  static boxes); step-up/snap-down; ground state; player spawn from
  `Start (Teleport)` (decoded mission command). *Accept:* deterministic
  movement test on synthetic terrain.
- **W4.4 Freefall + parachute:** decoded flight constants (from the
  original / remaster; evidence), canopy mesh (`RBMDL` canopy + clips),
  deploy input, steering, landing target (decoded `m1_land_point` is in the
  reference docs — re-derive from the mission file), landing; added to
  checkpoint state. *Accept:* simulated drop lands within tolerance; frontend.
- **W4.5 Water locomotion:** wading/swim state driven by water level (70),
  capsule behaviour, animation states. *Accept:* synthetic water test.

### W5 — Mission gameplay wiring (G15)

**Goal:** the VM, the world and the presentation talk to each other: gameplay
emits tokens; VM emits commands; commands drive world/HUD/audio/movie/checkpoint.

- **W5.1 Mission session in the loop:** phase 2: `advance(1)` + drain
  `WorldCommand`s through `JCWorldCommandConsumer` + `JCWorldCommandRealizer`
  + `JCSpawnSink`; call `start_level()` after loading; sample triggers with
  the player position (`sample_triggers`) each tick; emit gameplay tokens.
  *Accept:* synthetic mission tick test.
- **W5.2 Trigger volumes + trigger producers:** decode `CTrigger` geometry
  (centre/radius/extents; verify from original code if not in
  `decoding-reference` §8.2.1), volume sampling, enable/disable/start-enabled,
  fire tokens; distance triggers. *Accept:* unit test; A1M1 trigger 1 fires
  when the player enters.
- **W5.3 Remaining VM handlers:** `command.teleport`, `command.queue_movie`,
  `command.capture_checkpoint`, `command.spawn_object`,
  `command.enable_actor`, `command.show_hud`, `command.set_invulnerability`,
  `command.set_blindness`, `token.timer.start_by_name`,
  `token.dialog.stop/abort/action`, `token.spawn.spawned/destroyed/killed`,
  `token.class.cyclical`, `token.class.sequencer`, `token.class.teleport`,
  `token.class.movie`, `token.class.checkpoint_request`,
  `token.class.force_pulse`, `token.class.day_cycle`,
  `token.class.relation_control`, `token.class.action_icon`,
  `token.class.item_drop`, `token.class.distance_trigger`,
  `token.class.creation_msg`, `token.class.map_icon`,
  `token.class.group_spawner`, `token.class.grenade_manager`,
  `token.class.simple_rigid`, `token.class.damageable`,
  `token.class.particle`, `token.class.sound_game`,
  `token.class.object_spawn_point`, `token.unmatched.unknown`.
  Each row lowers the unhandled ceiling (currently 45 in A1M1) with its
  own test. *Accept:* per-token tests; monotone ceiling decrease.
- **W5.4 Sequencer runtime:** `.seq` reader + action/camera/fade per fixed
  step (`InGame1-Roadblock_01.seq` 9 actions, 2 cameras, 4 fades) — wire to
  camera + fade presentation but never advance mission state from decode.
  *Accept:* deterministic seq test; mission sequence fires at the right tick.
- **W5.5 Objectives & mission flow:** objectives → HUD text (mission CSV),
  markers, counters, completion; mission complete → outro movie →
  `mission.complete=1`; failure path; mission checkpoint state. *Accept:*
  objective state test; A1M1 5/5 route headless (with input bot once W0/W4
  exist).
- **W5.6 WorldCommand side effects in Godot:** teleport (player/vehicle),
  movie queue → FMV player (W11), HUD flags, invulnerability/blindness,
  enable_actor (spawned entity), checkpoint service (W11.6), audio/music →
  AudioDirector (W10), spawn → realizer (W1.6).

### W6 — Combat, weapons, damage, death, AI (G17, G18)

**Goal:** the beach fight and the mounted-gun/shooting section work.

- **W6.1 Weapons data (research/decoder):** locate weapon definitions
  (agent prototype fields `weapon`/`ammo`/`health`; the original/remaster
  `weapon.cpp` as reference); weapon models, muzzle, fire rate, damage,
  ammo capacity, reload, projectile/instant model, spread/recoil.
  *Accept:* decoded field table + tests.
- **W6.2 Player combat:** aim mode/zoom, fire, reload, weapon switch, melee
  if in A1M1, ammo HUD; hitscan/projectile trace against terrain, bodies,
  agents, vehicles; muzzle effects + sounds. *Accept:* deterministic hit
  tests.
- **W6.3 Health/damage/armour:** `DamageableObject` health, player
  health/armour, damage sources (weapon, explosion, vehicle, fall), death,
  invulnerability flag, death tokens, destroyed `.lod` swap; `CSimpleRigidObject`
  physics bodies. *Accept:* unit tests.
- **W6.4 Agent AI:** `.fsm`/`.bfsm` data if usable (decode from original
  evidence; else native behaviour with a label); perception, patrol/alert/
  engage/cover/dead, navigation (route planner/nav), targeting, firing,
  faction relations (`CRelationControl`), `ai_blind_all`; agent skinned
  animation; 31-agent population budget. *Accept:* deterministic AI tick
  test; A1M1 kills count.
- **W6.5 Projectiles/explosions:** projectile simulation + material hit
  mapping; explosion damage/force + particle; bullet/shell impacts.
- **W6.6 Ragdoll death:** wire ragdoll model + warm state to agent death
  (Jolt), checkpoint round-trip. *Accept:* dithered death test; save/load.

### W7 — Vehicles (G19)

- **W7.1 Vehicle spawn + visuals:** `CVehicleSpawnPoint` → spawn realizer;
  prototype body `.lod` → `.rbm`; tires (`.lod`); seats/mounts.
- **W7.2 Seats/mounts:** decode driver seat basis/translation, occupant
  transform (`seat_world × translate(-posed_pelvis_local)`), mounted-gun
  limits/rates, gunner clip; enter/exit (F), seat camera, exit position.
- **W7.3 Vehicle physics wiring:** expose `JCPhysicsWorld::add_vehicle` /
  `set_vehicle_input` (steering negated at the call site only) /
  `set_vehicle_engine_state` / `get_vehicle_state` through the physics
  bridge/session; wire the RPM/clutch engine model; drive input; dynamic
  chassis; checkpoint state. *Accept:* headless drive test (forward/reverse/
  steering).
- **W7.4 Mounted gun:** `M60` mounted-gun behaviour: limits, aim, fire,
  muzzle/impact effects + audio, gunner pose; `sheldons_car` section.
- **W7.5 Vehicle route follow:** route planner + retry tiers + recovery
  ladder in the loop; vehicle drives `sheldons_car` along the native route
  to roadblock/safehouse while the player mans the gun; autopilot input.
  *Accept:* deterministic route trace; frontend.
- **W7.6 Boats/planes/etc.:** out of the A1M1 core path; add when a mission
  needs them (buoyancy math exists).

### W8 — Water, buoyancy, boats (G9)

- **W8.1 Buoyancy integration:** PFX floating bodies → physics world with
  water level; plane-gate (D4 outward expansion); per-step forces; checkpoint
  state. *Accept:* deterministic float tests.
- **W8.2 Swim/wade:** tied to W4.5.
- **W8.3 Water contact particles + audio:** water ring/bubble textures, splash
  SFX; hull spray.

### W9 — HUD + minimap (G20)

- **W9.1 HUD data/art:** decode the HUD art/fonts/icon atlas/panel textures
  from the original data (like the reference `hud_art`); document what is
  decoded vs native.
- **W9.2 HUD nodes:** `HudLayer` controls: combat panel (health/ammo),
  actions panel (prompts), subtitles, objective/compass, altimeter, mission
  complete/failed banners; layout from `hud_layout` (decoded rects/zoom/
  projection; native interpretations labelled).
- **W9.3 HUD state:** `show_hud`/`hide_hud`, counters, objective text
  (mission CSV), subtitles (dialog start/finish), prompt state.
- **W9.4 Minimap:** labelled ramp+raster+roads equivalent (tile bake not
  decodable); `.rds` road strokes; zoom/projection; markers (objectives clamp
  to edge; others outside radius skipped). *Accept:* layout tests + headless
  resource checks + frontend.

### W10 — Audio playback (G21)

- **W10.1 Bank → Godot:** `JCAudioBridge`: resolve bank slot request →
  `AudioStreamWAV` (PCM) → `AudioStreamPlayer`/`AudioStreamPlayer3D`; cache;
  buses Master/SFX/Music/Dialogue; centralised through AudioDirector (no
  subsystem opens its own player). *Accept:* headless resource test.
- **W10.2 Wire AudioDirector:** per-tick event flush; sink `play_audio`/
  `start_music`/`stop_music` from `JCWorldCommandRealizer`; music start/stop/
  switch; dialogue queue; priority/reclaim.
- **W10.3 3D attenuation/listener:** sync listener to camera; attenuation
  from director records.
- **W10.4 Mission audio:** dialogue (`mission_sheldon_*`), mission music
  (`MUSIC_ACTION_HIGH_01` etc.), weapon/explosion/vehicle/water cues.

### W11 — Front-end, FMV playback, loading, persistence (G22, G23)

- **W11.1 FMV playback:** convert the movies needed by the selected mission
  (A1M1: `M01Intro.bik`, `M01Outro.bik`) through `tools/convert_fmv.py`;
  play the manifest-driven video + audio inside the Godot movie layer;
  timing helpers from `fmv_manifest.hpp`; skip input; "decode never advances
  mission state" invariant.
- **W11.2 Front-end:** main menu (`Play`, `Continue`, `Load`, `Options`,
  `Quit`) with keyboard/mouse; a background scene; menu state in the game
  session; new game → mission selection/loading.
- **W11.3 Loading/transition:** loading screen, fade, pause menu.
- **W11.4 Settings:** audio volume/buses, video basics (window/resolution),
  controls; persisted in `user://` (never inside installation).
- **W11.5 Mission complete/fail screens** and next-mission flow.
- **W11.6 Save/load/checkpoint integration (G23):** wire `SaveSystem` +
  `CheckpointService` into `JCGameSession` and a `user://` slot path (never
  inside the install); `capture_checkpoint()`/`restore()` (`JCStateRecord`
  set including ragdoll warm state); save slots list/save/load/delete; auto
  checkpoints from VM `capture_checkpoint`; cross-process restore gate;
  modal save/load UI. *Accept:* cross-process restore test, slot round-trip;
  frontend UI check.

### W12 — Broader missions (G24)

- **W12.1 Mission ids/data:** register the shipped missions in
  `MissionCatalog`; resolve each mission `.bl` from the archive; data-driven
  loading.
- **W12.2 Per-mission acceptance:** a named route + completion definition +
  deterministic evidence per mission (style of the reference A1M1 route).
- **W12.3 Mission-specific classes/mechanics:** whatever new classes the
  other missions use (decode as needed); interiors / multi-level navigation
  ceiling from next-steps step 13; keep A1M1 green.

### W13 — Performance, hardening, release (G25)

- **W13.1 Batching/streaming budgets:** MultiMesh for props/vegetation,
  chunk batching, async decode with deterministic attach order, LOD.
- **W13.2 Instrumentation:** per-phase timings, archive/cache hits, meshes/
  draws/triangles, bodies/islands/steps, voices/underruns, movie drops,
  checkpoint bytes; A/B captures preserve simulation hashes.
- **W13.3 Cross-platform Jolt symbols:** Linux version script / Windows
  `.def` mirroring the macOS exported-symbols list; CI runs the extension
  in-Godot on each platform.
- **W13.4 Packaging/user docs:** no source-tree paths hardcoded; original
  assets untouched; converted content untracked; cache invalidation key;
  diagnostics output.
- **W13.5 Two full A1M1 runs byte-identical** in canonical state and stage
  captures; no known-red gate; save migrations; install robustness.

---

## 5. Milestones and sequencing

| Milestone | Includes | Exit gate (headless) | Frontend check |
|---|---|---|---|
| **P0 Runtime shell** | W0, W2.1 first pass, W1.1, W1.2 (research), W4.1, W4.2, W4.3, W1.3, W1.4, W1.6 | main scene boots; deterministic `JCGameSession`; mission→world plan; terrain collision capsule rests | scene shows terrain + props from the frame-4230 camera |
| **P1 Walk the beach** | W3.1–W3.4, W4.4, W4.5, W2.2–W2.4, W1.5 | synthetic drop/land; movement/animation cursor hashes; streaming cells | Rico animated, walks/runs/jumps/lands/camera |
| **P2 A1M1 runs** | W5.1–W5.6, W9.1–W9.3, W10.1–W10.4, W11.1, W11.3, W11.6 (basic save/checkpoint) | A1M1 VM + trigger + spawn + objectives 1→5 via scripted input; checkpoint round-trip | intro FMV → mission starts → objectives/HUD appear → outro FMV → complete |
| **P3 Combat + AI** | W6.1–W6.6, W2.7 (first pass: muzzle/impact/explosion) | deterministic combat tick; kill tokens to VM; ragdoll room menu | beach fight visible; enemies animate and die |
| **P4 Vehicles** | W7.1–W7.5 | headless drive test; route follow trace; enter/exit state | `sheldons_car`, mounted M60, route to roadblock |
| **P5 Water** | W8.1–W8.3 | buoyancy/float tests | landing water, splash, swim |
| **P6 Full presentation** | W2.5, W2.6, W2.7, W2.8, W2.9, W9.4, W10 (rest), W11.2, W11.4, W11.5, W11.6 (full) | material/vegetation/particle/HUD plans; save/load UI state tests | frame-4230 gate PASS; vegetation/shadows/particles; menu/options; saves |
| **P7 Breadth + release** | W12, W13 | per-mission routes; two A1M1 runs byte-identical; cross-platform CI | human playthrough |

**Why this order.** P0 unblocks everything and removes the "no game exists"
gap with the smallest change. P1 gets a character on the beach with the
required terrain/sky/water baseline. P2 closes the mission loop so A1M1 is
*completable* even before combat polish. P3/P4/P5 add the gameplay systems the
mission route touches in that order. P6 finishes the visual/audio/UI parity.
P7 extends to the rest of the game.

**Parallelisable:** W2.1/W2.2/W2.3/W2.6/W2.7 are independent rendering tasks;
W3/W6/W9/W10 are independent of W5 once W0/W1 exist — a small team can run
them side by side with one integrator on W0/W5.

---

## 6. Verification and gates

Every task keeps the existing discipline: pure C++ core (no Godot types, no
wall clock, no map-iteration order), a Catch2 test with synthetic data, an
opt-in corpus test (`JC_GAME_ROOT`, self-skips in CI), the hygiene check and
clang-format. Godot-side additions need a headless smoke test; pixels are
**frontend-verified** by the user.

**Per change:** `cmake --build --preset debug`, `ctest --preset debug`,
`python3 tools/check_hygiene.py` (0 errors/0 warnings), clang-format 18
(`/tmp/jg_cf/bin/clang-format --dry-run --Werror`), Godot headless
`--import` + `godot/tests/run_tests.gd` + `tests/cpp/extension_smoke/smoke.gd`
+ `godot/scripts/shader_library.gd`.

**Determinism gate:** identical `JCInputFrame` sequence → identical tick,
state hash and stage snapshots; replay and live share the same path; two
complete A1M1 runs byte-identical.

**Corpus gate (opt-in):** the shipped install (`JC_GAME_ROOT`) is read-only;
no asset bytes are committed; corpus tests skip without it.

**Frontend gates:** `tools/frame4230_gate.py --rendered frame4230.png
--reference <oracle-sw-4230.ppm>` (composition+sun target
`16.3561 / 0.604380 / 19.6193`), plus per-milestone captures (A1M1 stages:
freefall, landing, beach, vehicle, MG, roadblock, safehouse, outro, complete).
ROI rects terrain/water/shadow are currently APPROX (no screen-space rects in
the decoding reference) — confirm or override on the frontend.

**Provenance:** every new decoder/behaviour is labelled (`decoded` /
`oracle-measured` / `native` / `fallback` / `unknown`); a passing test never
promotes an approximation.

---

## 7. Open questions / decisions needed (handoff candidates)

1. **Mission → world content mapping** (W1.2) — the one blocking unknown.
   Which `.blo` / terrain chunks / `.cgd` belong to a mission, and how does
   the original select them? Investigate `jcause/remaster/src/viewer/scene.cpp`
   + `viewer_main.cpp` / the original engine first (principle b); if not
   decodable, agree on a native rule (label it).
2. **Terrain placement Y** (decoding-reference §12.1) — guest `.blo`
   placement Y and RDS road-Y paths are unexecuted; the world loader needs a
   decision or evidence.
3. **AI source** — `.fsm`/`.bfsm` data is not read by justGODOT yet. Decide
   whether agent AI must be decoded from the original graphs (preferred per
   principle b) or a native behaviour model is acceptable (label it).
4. **Visual parity bar** — how strict is "looks right"? The frame-4230 metric
   gate is the only named numeric baseline; vegetation/shadows/sky/particles
   are currently native reconstructions (with decoded constants where known).
   Confirm the acceptance tolerance / approval process.
5. **Scope of "full playability"** — A1M1 is the reference slice; is the
   target all shipped missions or A1M1-first (recommended) then the rest?
6. **Front-end scope** — which original menus/settings/screens are required
   (main menu, options, save/load slots, mission select, loading screens)?
7. **Minimap** — tile bake is not decodable (M79/M80 gap); the labelled
   ramp+raster+roads equivalent stands. Confirm that is acceptable for play.
8. **Frontend verification** — every pixel/audio gate needs a display; the
   user runs those checks. Confirm the capture procedure (Godot screenshot
   at 1280×720 / 640×480; frame-4230 camera settings).

---

## 8. Cross-cutting constraints (carried forward)

- Headless CI cannot verify pixels/audio — frontend or virtual framebuffer
  needed; logic/data/determinism are verified headlessly.
- Jolt symbol isolation: macOS exported-symbols list exists; Linux/Windows
  equivalents are still required before CI runs the physics bridge in-Godot.
- Labelled stand-ins stay labelled: clutch `max(derived,100)`, motion-7=static,
  COM sign convention (D3), byte terrain (D1), water plane gate (D4),
  ragdoll masses/damping, vehicle defaults, sky/atmosphere, minimap.
- Evidence discipline: every importer/behaviour carries a provenance label;
  no approximation is promoted to `decoded` by a passing test; determinism is
  a release blocker.
- Original assets stay external/untracked; the install is read-only; corpus
  gates are opt-in via `JC_GAME_ROOT`.
- The existing 775 ctest tests, 27 GDScript tests and 17 shader parses must
  stay green throughout.
