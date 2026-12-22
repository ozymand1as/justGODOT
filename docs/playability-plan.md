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
- **All §7 questions resolved (2026-12-18)**: mission→world mapping ported
  from jcause's cover-blo-instances rule; authored placement Y kept as-is
  (u16-fitted, M72); AI decoded (`.fsm`/`.bfsm`/`.spg`) + converted to Godot
  resources; visual parity = multi-screenshot comparison vs the jcause SW
  renderer; all shipped missions must be playable; front-end matches the
  authored `frontend_pc.bl` layout (settings deferred); minimap = closest
  feasible decoded stack tuned to oracle captures.

---

## 1. Definition — "full playable, including visuals"

**Primary acceptance target: A1M1 first, then all shipped missions** (A1M1 =
the original game's first mission, `a1m1_mission.bl`, 956 roots, 5 objectives,
played by a human from the main menu to mission complete; every other shipped
mission becomes playable data-driven — W12 is mandatory, not stretch).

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
   Pixels are verified by **multi-screenshot comparison against the jcause
   software (SW) renderer** (§6): Godot screenshots at the same frames/
   cameras as oracle captures, scored with PSNR/SSIM/ROI. The frame-4230 gate
   is the first named baseline (`16.3561 / 0.604380 / 19.6193`,
   composition+sun); more oracle captures follow (walk-4600, npc-3000, …).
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
- **W1.2 Mission → world mapping (RESOLVED — port the jcause viewer rule).**
  Evidence: `jcause/remaster/gameplay/mission_catalog.{hpp,cpp}`
  (`build_scene_index`, `nearest_scene`, `terrain_rect`) and
  `jcause/remaster/src/viewer_main.cpp` (~6069–6098 selection/fallback,
  6191–6295 mission-scoped attaches). The mapping is a **derived cover rule**,
  not a field in the mission `.bl`:
  * Collect mission world positions in this fixed order: objective markers,
    trigger volume centres, vehicle spawns, agent spawns, weapon objects.
    Keep only usable positions (finite; |x| or |z| > 1 m).
  * Index every SARC `.blo` (unique basename) by its top-level instance
    translations `(x, z)` + container/bytes. Exclude "world containers"
    (`ws_*`, `smt_province*`, `test_*`).
  * Score each `.blo` by (a) query positions it covers within 100 m of any
    instance point (descending), (b) nearest distance ascending, (c) base
    name ascending. `min_cover = 2` when the query has ≥ 2 positions, else 1.
    Unresolved below that. Result `source = "cover-blo-instances"`.
  * **A1M1 maps to `st_sea_puertoprimobeach.blo`** (`distance=1.276`,
    `matched_positions=31`, `fallback=0`; observed in
    `jcause/out/step16/a31/run.log`).
  * A resolved scene is not guaranteed for every mission: if unresolved, the
    reference falls back to `st_sea_puertoprimobeach.blo` labelled
    `deterministic-fallback fallback=1 note="scene mapping unknown…"` — port
    that labelled fallback.
  * **Mission-scoped attaches** (evidence: the same viewer blocks):
    A1M2 extra `si_prisonfortress.blo` + `si_prisonfortressentrance.blo` +
    sibling `.cgd`; A3M15 sibling `.cgd` only; A3M20 extra
    `na_key_montalbanairport.blo` + sibling `.cgd`; A2M16 extra
    `se_lab_section.blo` + `se_fuel_tanks.blo` + sibling `.cgd`; A2M09 extra
    `se_key_cocafield01..06.blo` (no `.cgd`). Sibling-`.cgd` fallback also
    applies when no loaded container has a `.lod` reference (A3M19).
  * **Terrain rect** = same query positions: `first = floor((min - (-16384))/64)
    - 1`, `last = ceil((max - (-16384))/64) + 1`, clamp 0..511, inclusive;
    `--terrain auto` / `--terrain_texture auto`. For the 4 m cache the mission
    bounds also include every spawn + the start position.
  * `mission.level` (`0x6b7d9fdd`) is retained as `level_hint` only; it is
    **not** proven to select the world — do not use it for scene selection.
  * Provenance: this is the remaster's evidence-backed derived rule
    (`native` derivation with decoded inputs). No guest `.blo` loader
    execution exists — state that caveat once in the evidence note.
  Port this as pure C++ (`src/.../mission_world_map.*`) with deterministic
  scoring/hashes and the same report strings; test with synthetic
  `.blo`/mission data + an opt-in corpus test for A1M1 (`st_sea_puerto…`,
  31 covered, 1.276 m). *Accept:* A1M1 → `st_sea_puertoprimobeach.blo`,
  fallback + attach rules pinned, deterministic hash.
- **W1.4b Mission-scoped attach + sibling `.cgd` fallback:** implement the
  table above and the A3M19-style rule. *Accept:* per-mission attach test
  (synthetic or corpus), `.cgd` sibling fallback only when no loaded
  container has a `.lod` reference.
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

- **W6.1 Weapons data (decoder; reference exists):** decode the shipped
  weapon table — the top-level text Raw Property document root
  `<object name="weapons">` (`Settings\weapons_pc.bin`, 44 `<object name="weapon_N">`
  records: `accuracy_ai`, `ammo_max_damage_ai`, `firerate`, …; the shipped
  RBMDL, `WP_*` fire one-shot, damage/range/rate/magazine/reload, pellet
  count, area radius). Agent prototype fields `0xca3d2419` weapon id,
  `0x721305f0` max health, `0x00289e92` base behaviour `.xml`. Reference
  decode: `jcause/remaster/gameplay/agent_data.{hpp,cpp}` +
  `weapon_data.{hpp,cpp}`; native run: `jcause/remaster/src/viewer/weapon.{hpp,cpp}`.
  Fields the original code owns (projectile flight, explosions, vehicle
  mounts, scope FOV, aim cones) are labelled native where not decoded.
  *Accept:* decoded field table + tests.
- **W6.2 Player combat:** aim mode/zoom, fire, reload, weapon switch, melee
  if in A1M1, ammo HUD; hitscan/projectile trace against terrain, bodies,
  agents, vehicles; muzzle effects + sounds. *Accept:* deterministic hit
  tests.
- **W6.3 Health/damage/armour:** `DamageableObject` health, player
  health/armour, damage sources (weapon, explosion, vehicle, fall), death,
  invulnerability flag, death tokens, destroyed `.lod` swap; `CSimpleRigidObject`
  physics bodies. *Accept:* unit tests.
- **W6.4 Agent AI — decode and convert to Godot formats (RESOLVED).**
  Evidence base in jcause (all decoded):
  * `.fsm` behaviour graphs are **Raw Property trees** (same grammar as `.bl`;
    165 shipped entries / 65 distinct names all parse): `_fsm` →
    `_variables` (`_type`/`_value`), `_inputs` (`_class`/`_neg`/`_invars`/
    `_outvars`), `_states` (`_action`/`_invars`/`_outvars`), `_transitions`
    (`_inputs`/`_sources`/`_target`), `_start_state`/`_done_state`/
    `_failed_state`. `_action` strings name either an action class
    (`CTimerInput`, `CVisionInput`, `CPlayAnimAction`, …) or a cooked stem
    (`universal_soldier/foot/s_foot.xml`).
  * `.bfsm` cooked container is decoded structurally (v1/v3; 10,478/10,513
    parse, 9,860 v3 graphs resolve) and can be aligned to the authored graph
    (`align_cooked_fsm`).
  * `.spg` AI navigation graph (`Editor/AI_Graphs/*.spg`; e.g.
    `st_sea_puertoprimobeach.spg` = 498 nodes / 2,866 directed edges):
    node positions, hide/crouch/road/enter flags, edge indices, convex hull,
    opaque kdtree bytes.
  * Reference decoders: `jcause/remaster/gameplay/fsm.{hpp,cpp}`,
    `cooked_fsm.{hpp,cpp}`, `ai_graph.{hpp,cpp}`; behaviour runtime reference
    `combat.{hpp,cpp}` (`step_agent_ai`, `AgentBrain`/senses/config) and the
    agent wiring in `viewer_main.cpp`.
  **Plan:** port the decoders to pure C++ (`src/.../fsm_reader`,
  `ai_graph_reader`; `.fsm` via the existing `raw_property_reader`), and
  **convert to Godot formats**: behaviour graph → a Godot `Resource`
  (`JCBehaviourGraph` with states/transitions/inputs/variables) + a Godot
  nav graph (`AStar3D`/custom `Resource` from `.spg`, node flags retained);
  keep the runtime interpreter deterministic in the C++ simulation (same
  declarative evaluation as `FsmMachine`, labelled: not original engine tick
  order). Add perception/patrol/alert/engage/cover/dead + navigation +
  targeting/firing; faction relations (`CRelationControl`), `ai_blind_all`.
  Agent skinned animation; 31-agent population budget. *Accept:* decoded
  graph + Godot resource tests; deterministic AI tick test; A1M1 kills count.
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
- **W9.4 Minimap — as close to the original as possible (RESOLVED).**
  Evidence: `jcause-rework/docs/m74-hud-minimap-4230.md`,
  `m76-minimap-compositing.md`, `m77-minimap-tint-table.md`,
  `m78-inland-minimap-capture.md`, `m79-minimap-draw-path.md`.
  * The guest base is a **runtime 8×8 grid of 512² render-target tiles**
    (4096 m cells) — the bake is undecoded (`m79`: behind renderer-manager
    `[0xd4d3d8]`, no M80 trace). Do **not** fabricate a tile bake.
  * Closest feasible equivalent (all decoded / oracle-measured): hypsometric
    **height→colour ramp** (oracle-measured, no shipped LUT; refit from the
    oracle scatter — m77), shipped **`jun<island>.rds` road splines**
    rasterised over it, `hud_minimap_mask.dds` (square inset ~2/128 texels),
    `map_ocean.dds` (107,130,99) as the ocean fallback, icons
    `pda_icon_briefing.dds`/`pda_icon_player.dds`/`pda_icon_objective.dds`,
    compass `hud_compass_n.dds` + `hud_compass_arrow.dds`, minimap rect
    `CGuiMiniMap (0.874, 0.00995, 0.112, 0.16)` → `(559,5,72,77)` at 640×480.
  * **Zoom curve (decoded, m79):** `z ∈ [0.3, 1.3]`, target
    `clamp(1.3 - (hspeed - 3)/20, 0.3, 1.3)`, lerp `1.2/s` in, `0.1/s` out,
    visible radius `= (rect_w/2) * 4096 / z`; heading-up rotation (north =
    screen right when facing west — m74 fix). Markers: objectives clamp to
    the edge, others outside the radius skipped (`hud_layout` exists).
  * Targets from the oracle runs: m77 minimap rect 14.08 dB / SSIM 0.513 /
    MAD 32.7 at the frame-4230 transform — tune ramp/roads/art toward the
    oracle captures (4230, walk-4600, npc-3000; see §6).
  * `.cgd`/mask/etc. per-item evidence is in `hud_art` (`jcause/remaster/src/viewer/hud_art.{hpp,cpp}`).
  *Accept:* layout tests + resource checks + multi-shot oracle comparison.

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
- **W11.2 Front-end — match the original menus/screens (RESOLVED).**
  Evidence: `jcause/remaster/frontend/{menu,menu_art,frontend_layout,settings}.{hpp,cpp}`.
  * Pages (`MenuPage`): `Main`, `Options`, `SaveLoad`, `Missions`, `General`,
    `Hud`, `Video`, `Audio`, `Controls`; actions `Play`, `Continue`,
    `Options`, `SaveLoad`, `Back`, `Quit`, `ToggleHud`, `SaveSlot`,
    `LoadSlot`, `PlayMission`, `OpenGeneral/Hud/Video/Audio/Controls`,
    `AdjustSetting`, `ResetSettings`.
  * Layout is authored in `frontend_pc.bl` (78,244 B, 177 objects:
    `CGuiMenuWindow` list anchors/spacing/scale/text-key list/action list/
    font/arrow/selected-unselected colours; `CGuiTextObject` titles/footers;
    `CGuiLoadSave`/`CGuiAnimatedWindow` page containers; `CGuiRadioBtnGrp`
    options; `CGuiSpinner` step/width/height). Coordinates are authored
    fractions of the 16:9 viewport; property ids documented in
    `frontend_layout.hpp`.
  * Strings from `frontend.csv` (with `frontend_pc.bl` keys); fonts
    `gui\font\font_pda.dds` (255 codes, `.abc` sidecar) and
    `font_pda_small.dds`; shipped DDS art via `menu_art.cpp` (largest decoded
    copy wins, record id/payload/RGBA hashes kept).
  * `Missions` page has no authored page evidence → keep labelled native
    composition; everything else match the authored layout/art as close as
    possible. Settings values (`settings.cpp`) can be deferred (user decision)
    but the pages must render/navigate like the original.
  *Accept:* menu state tests + headless layout/resource checks + oracle
  screenshot comparison (multiple shots).
- **W11.3 Loading/transition:** loading screen, fade, pause menu.
- **W11.4 Settings (deferred per decision):** values/persistence can wait;
  pages exist per W11.2. Persist in `user://` (never inside installation).
- **W11.5 Mission complete/fail screens** and next-mission flow.
- **W11.6 Save/load/checkpoint integration (G23):** wire `SaveSystem` +
  `CheckpointService` into `JCGameSession` and a `user://` slot path (never
  inside the install); `capture_checkpoint()`/`restore()` (`JCStateRecord`
  set including ragdoll warm state); save slots list/save/load/delete; auto
  checkpoints from VM `capture_checkpoint`; cross-process restore gate;
  modal save/load UI. *Accept:* cross-process restore test, slot round-trip;
  frontend UI check.

### W12 — All shipped missions playable (G24 — MANDATORY per decision §7.5)

- **W12.1 Mission ids/data:** register the shipped missions in
  `MissionCatalog`; resolve each mission `.bl` from the archive; data-driven
  loading (catalog lists every mission entry; no per-mission script in the
  engine). World selection uses the W1.2 mapping + attach table.
- **W12.2 Per-mission acceptance:** a named route + completion definition +
  deterministic evidence per mission (style of the reference A1M1 route);
  missions whose VM tokens are unhandled (45 in A1M1, more elsewhere) must
  have their tokens lowered via W5 rows first — the mission VM gate is the
  per-mission gate.
- **W12.3 Mission-specific classes/mechanics:** whatever new classes the
  other missions use (decode as needed); interiors / multi-level navigation
  (the `.spg` bundle + level partition + route planner landed in W14.22);
  keep A1M1 green throughout.
- **W12.4 Playability sweep:** every mission loads its world (W1.2 mapping,
  fallback labelled when unresolved), runs its VM to completion under the
  route bot or scripted input, and renders; blocked missions are reported
  with the exact missing token/class, never silently skipped.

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
| **P0 Runtime shell** | W0, W2.1 first pass, W1.1, W1.2+W1.4b (port mission→world mapping + attach table), W4.1, W4.2, W4.3, W1.3, W1.4, W1.6 | main scene boots; deterministic `JCGameSession`; A1M1 → `st_sea_puertoprimobeach.blo` mapping pinned; terrain collision capsule rests | scene shows terrain + props from the frame-4230 camera |
| **P1 Walk the beach** | W3.1–W3.4, W4.4, W4.5, W2.2–W2.4, W1.5 | synthetic drop/land; movement/animation cursor hashes; streaming cells | Rico animated, walks/runs/jumps/lands/camera |
| **P2 A1M1 runs** | W5.1–W5.6, W9.1–W9.3, W10.1–W10.4, W11.1, W11.3, W11.6 (basic save/checkpoint) | A1M1 VM + trigger + spawn + objectives 1→5 via scripted input; checkpoint round-trip | intro FMV → mission starts → objectives/HUD appear → outro FMV → complete |
| **P3 Combat + AI** | W6.1–W6.6, W2.7 (first pass: muzzle/impact/explosion) | deterministic combat tick; kill tokens to VM; ragdoll room menu | beach fight visible; enemies animate and die |
| **P4 Vehicles** | W7.1–W7.5 | headless drive test; route follow trace; enter/exit state | `sheldons_car`, mounted M60, route to roadblock |
| **P5 Water** | W8.1–W8.3 | buoyancy/float tests | landing water, splash, swim |
| **P6 Full presentation** | W2.5, W2.6, W2.7, W2.8, W2.9, W9.4, W10 (rest), W11.2, W11.4, W11.5, W11.6 (full) | material/vegetation/particle/HUD plans; save/load UI state tests | frame-4230 gate PASS; vegetation/shadows/particles; menu/options; saves |
| **P7 Breadth + release** | W12 (all missions), W13 | per-mission routes for **every shipped mission**; two A1M1 runs byte-identical; cross-platform CI | human playthrough of multiple missions |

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

**Frontend gates — multi-screenshot comparison vs the jcause SW renderer
(RESOLVED, decision §7.4/§7.8):** Godot screenshots are compared against
captures from the jcause software renderer, not a single frame.

*Oracle capture pipeline (read-only, from `jcause-rework/docs/m78`,
`jcause/docs/jc2026-remaster.md`):*

```sh
JCAUSE_AUDIO=0 native_image_n3 --image game/JustCause.exe \
  --renderer software --clock fixed --fixed-step 1/30 \
  --replay-input <route.jcin> --render-from <N-10> \
  --present-path-at <N>:<out.ppm> --camera-at <N-1>:<cam.txt> \
  --stop-after-present <N>
```

*Existing oracle captures (SW renderer, 640×480):*
`jcause/out/render-origin/oracle-sw-4230.ppm` (frame 4230 skydive, SHA-256
`fe59a861…01eb88`, camera `oracle-camera-4230.txt`),
`jcause-rework/out/m78/oracle-sw-walk-4400.ppm` (pause),
`oracle-sw-walk-4600.ppm` (player on beach, heading 274°, R≈350 m),
`oracle-sw-npc-3000.ppm` (inland, heading 212°, R≈385 m),
`oracle-sw-npc-5000.ppm`.

*Metric tooling:* `jcause/tools/render_compare.py` (PSNR/SSIM/ROI/masks,
`--json`, `--min-psnr`); justGODOT mirrors it in `tools/frame4230_gate.py`
— extend it into a **multi-shot batch gate**: a shot list (name, reference
PPM, Godot PNG, camera file, ROI rects) producing per-shot metrics +
aggregate JSON; the frame-4230 composition+sun target stays
`16.3561 / 0.604380 / 19.6193`.

*Per-milestone shots:* A1M1 stages (freefall, landing, beach, vehicle, MG,
roadblock, safehouse, outro, complete) get oracle captures at the same
frames/cameras as the Godot renders (new captures via the pipeline above +
the A1M1 route replay); minimap shots at the m78 transforms (4230, walk
4600, npc 3000 — targets m77: rect 14.08 dB / SSIM 0.513 / MAD 32.7);
front-end shots at menu pages. ROI rects terrain/water/shadow are currently
APPROX (no screen-space rects in the decoding reference) — confirm or
override on the frontend.

**Provenance:** every new decoder/behaviour is labelled (`decoded` /
`oracle-measured` / `native` / `fallback` / `unknown`); a passing test never
promotes an approximation.

---

## 7. Decisions (resolved 2026-12-18) + remaining unknowns

User answers + jcause investigation. Each resolution names its evidence.

1. **Mission → world mapping — RESOLVED (W1.2/W1.4b).** Port the jcause
   viewer's derived cover rule (`jcause/remaster/gameplay/mission_catalog.
   {hpp,cpp}`: `build_scene_index`/`nearest_scene`/`terrain_rect`;
   `viewer_main.cpp` ~6069–6098 + 6191–6295): score `.blo` containers by
   mission positions covered within 100 m (desc), nearest distance (asc),
   name (asc); A1M1 → `st_sea_puertoprimobeach.blo` (`distance=1.276`,
   `matched_positions=31`); unresolved → labelled `deterministic-fallback`;
   mission-scoped attach table (A1M2, A3M15, A3M20, A2M16, A2M09) +
   sibling-`.cgd` fallback (A3M19); terrain rect from the same positions
   (origin −16384, cell 64, pad 1, clamp 0..511). `mission.level`
   (`0x6b7d9fdd`) is a `level_hint` only — NOT the selector. Caveat to
   record: the guest `.blo` loader is unexecuted; this is the remaster's
   evidence-backed derivation (native rule over decoded inputs), labelled as
   such in every report string.
2. **Terrain placement Y — RESOLVED (no re-grounding).** Evidence:
   `jcause-rework/docs/m72-coherent-byte-migration.md` §2 — authored
   placements are **u16-fitted**: 17 land vehicles authored Y − u16 triangle
   median −0.452 m (MAE 1.835) vs byte +2.477 (MAE 3.538); objective marker
   +0.47 (u16) vs +1.66 (byte); 895 `.blo` instances fit
   `world_y ≈ (u16/256)*7 + 0.14`. Guest static-placement re-grounding is
   unproven (no guest loader execution). Rule: **keep authored transforms
   as-is**; draw terrain u16; collision byte (D1); physics settles; ground
   queries split per consumer (render-fits u16, physics/planner byte). Do
   not invent a re-grounding switch.
3. **AI source — RESOLVED: decode and convert to Godot formats (W6.4).**
   `.fsm` = Raw Property tree (165 entries / 65 names, all parse);
   `.bfsm` cooked v1/v3 decoded (10,478/10,513 parse, 9,860 v3 resolve,
   `align_cooked_fsm` aligns to authored); `.spg` nav graph decoded (e.g.
   `st_sea_puertoprimobeach.spg` 498 nodes / 2,866 edges). Port
   `jcause/remaster/gameplay/{fsm,cooked_fsm,ai_graph}.{hpp,cpp}` +
   `combat.{hpp,cpp}` runtime model; convert graphs to Godot resources
   (`JCBehaviourGraph`, nav/AStar data from `.spg`); deterministic runtime
   interpreter in the C++ sim; labels kept (not original tick order).
4. **Visual parity bar — RESOLVED: multiple-screenshot comparison** against
   the jcause SW renderer (see §6). Frame-4230 gate stays as the first named
   baseline; new oracle captures per milestone/stage via the documented
   `native_image_n3 --renderer software` pipeline; PSNR/SSIM/ROI metrics via
   `render_compare.py`-equivalent batch tool.
5. **Scope — RESOLVED: A1M1 first, then ALL shipped missions playable.**
   W12 is mandatory (§4 W12, §5 P7); per-mission VM token gates; blocked
   missions reported with exact missing tokens, never silently skipped.
6. **Front-end — RESOLVED: menus/screens match the originals as closely as
   possible; settings deferred (W11.2).** Evidence: `jcause/remaster/
   frontend/{menu,menu_art,frontend_layout,settings}.{hpp,cpp}` — pages
   Main/Options/SaveLoad/Missions/General/Hud/Video/Audio/Controls; layout
   from `frontend_pc.bl` (177 objects, authored anchors/fonts/arrows/
   colours); strings `frontend.csv`; fonts `font_pda.dds` (255 codes +
   `.abc`) / `font_pda_small.dds`; shipped DDS art (largest decoded copy
   wins, hashes kept). Missions page has no authored evidence (A4 sweep:
   `frontend_pc.bl` decodes 177 objects / 14 page objects — 11
   `CGuiAnimatedWindow` + 3 `CGuiWindowObject`; none is a mission-select
   page, and the jcause remaster's own `SELECT MISSION` page (N2.5) is a
   native addition too) → recorded decision: it stays a labelled native
   composition built from the registered mission list; every row carries
   `JcFrontendProvenance::native` and the page anchor evidence reads "no
   authored page" (`src/runtime/frontend_plan.cpp`), no gap remains.
   Settings *values/persistence* remain deferred (Wave E4).
7. **Minimap — RESOLVED: as close to the original as possible (W9.4).**
   Tile bake undecodable (M79: behind `[0xd4d3d8]`, no M80) — never
   fabricate. Equivalent stack, all decoded/oracle-measured: hypsometric
   ramp (refit per m77), `jun<island>.rds` road raster,
   `hud_minimap_mask.dds`, `map_ocean.dds` (107,130,99), PDA icons,
   compass; decoded zoom curve (`z∈[0.3,1.3]`, target
   `clamp(1.3−(hspeed−3)/20,…)`, lerp 1.2/s in / 0.1/s out, radius
   `(rect_w/2)*4096/z`); rect `CGuiMiniMap (0.874,0.00995,0.112,0.16)`.
   Tuned against oracle captures at the m78 transforms (targets m77:
   14.08 dB / SSIM 0.513 / MAD 32.7). Vehicle markers: recorded decision
   (A2, `known-gaps-closed.txt`) — no decoded vehicle map-icon type exists
   among the 25 `CGuiMapIconType` records and the oracle shows none, so the
   original plots no vehicle icons; the opt-in native marker in
   `src/runtime/minimap_plan.cpp` stays off (`original_plots = false`) and no
   gap remains.
8. **Frontend verification — RESOLVED: compare Godot screenshots to the
   jcause SW renderer** (user: "idk, compare godot screenshots to jcause SW
   renderer"). Capture pipeline + shot list in §6; Godot side renders at the
   same frame/camera (oracle camera files like `oracle-camera-4230.txt`
   carry eye/target/FOV/viewport); the user runs the frontend captures,
   the batch gate scores them headlessly.

9. **Save format — RESOLVED (recorded non-goal for the original layout).**
   Original Just Cause saves were never decoded and are a recorded non-goal:
   the jcause guest loader is `FUN_00492320` (16 KiB profile at offset 0,
   slot *n* at `n*0x14000 + 0x4000`, length `0x14000`; the only
   `JCSaves.sav` in the install is guest-written by our own runs, no shipped
   save exists), and the jcause remaster decision (N6.0,
   `jcause/remaster/save/save_file.hpp`, `docs/jc2026-remaster.md` §N6.0)
   is explicitly "never read or claim the original `save*.dat` format".
   The remaster's own versioned format is the fidelity target: per-kind
   schema versions (`src/runtime/save_system.hpp`), a JCMF blob version
   policy for checkpoints, and a reader that rejects unknown schemas
   cleanly. No byte-identity with the original is claimed or required.

10. **Native policy values — RESOLVED: permanent labelled native policy with a
    register (A5, W14.5).** The values named by the gap (FMV
    container/codec/bitrate/warm-up, LOD distances, clutch
    `max(derived,100)`, motion-7 = static, ragdoll masses/damping, vehicle
    defaults, sky/atmosphere) have no decoded source in the shipped data:
    `.lod` float semantics are unknown and runtime thresholds are computed
    (`decoding-reference.md` §2.3), the Jolt clutch stand-in failed five
    derived forms (§7.12), ragdolls have no shipped constraint set (§7.10),
    and no day/weather table exists (§5.10). They are indexed in
    `docs/native-policy-register.md` with site, value, reason and the
    evidence that would promote each one. None is promoted to decoded.

11. **Case sensitivity — RESOLVED (B1, W14.7).** Mission VM token matching is
    ASCII case-insensitive per the reference `MissionRuntime::contains_token`
    (`jcause/remaster/gameplay/mission.cpp:3515`): decoded token lists, global
    engine-event rows, the `{GUID}::event` shape and the music stop asset
    compare use `jc_token_equals_ascii_ci` (`src/mission/mission_tokens.hpp`).
    The native global state table (`kGlobalTokenRules`) is the deliberate
    exact-case exception: `memorysave`, `delayedmemorysave` and `MemorySave`
    stay distinct rows and variants of them stay unhandled. SARC/record
    lookups stay exact: the archive is a flat case-sensitive inventory in the
    shipped data, with no case-folded fallback. Recorded as decision §7 item
    11; closed in `docs/known-gaps-closed.txt`.
12. **NPC heading residual — RESOLVED (B4, W14.10).** The documented ~9 degree
    residual came from evaluating the cached basis row with `atan2(z, x)` and
    comparing it to a road-raster fit, not from a missing orientation term. The
    decoded Matrix4x3 forward row (`docs/decoding-reference.md` §2.8) gives
    `atan2(x, z)`, and the guest minimap heading uses the same argument order
    (JustCause.exe `0x7521ac` calls `atan2l`). With that convention the
    recovered A1M1 agent rows agree within 0.03 degrees (31 rows, max
    0.0284), and the npc-3000 row differs from the swapped order by exactly
    8.589 degrees. Which object the camera-chain `+0x20` vector belongs to is
    a separate question, not part of this gate. Closed in
    `docs/known-gaps-closed.txt`.
13. **`mission.level` is editor grouping metadata, retained as a hint
    (D4, W14.21).** A read-only sweep of all 201 shipped missions (parsed
    through `jc_parse_mission`) finds `0x6b7d9fdd` on 1,273 of 23,844 objects
    (5.3%) across 163 missions, with 23 distinct string values. Most values
    are the owning class's editor name (`CParticleResource1` on all 269
    `CParticleResource` objects, `CGuiMapIcon1` on 115 of 116 `CGuiMapIcon`,
    `CCreationMsg1` on 135 of 139 `CCreationMsg`, `CSideMissionType1` on 58
    objects); the rest are mission-scoped group names
    (`InGame1-Roadblock_01`, `Ladder_arc_3m`, `A2M06_ShowConvoy`,
    `a3m19_missile`, `give_health_50`). It selects no world: the same value
    spans unrelated scenes (`CCreationMsg1` in 8 scenes,
    `InGame1-Roadblock_01` in 2). It selects no spawn tier: in A3M17 the four
    `Ladder_arc_3m` agent spawns span y 76.3..113.0 while the ten unlevelled
    spawns span 76.9..88.4. The reference consumes it only as a hint: the
    first trigger level, else the first objective level, becomes
    `mission.level` (`jcause/remaster/gameplay/mission.cpp:1151`, `:1190`);
    the catalog stores it as `level_hint` (`mission_catalog.cpp:352`) and
    prints it (`:621-622`); the spawn report prints it (`mission.cpp:2622`);
    and the field is documented on `MissionMapIcon` (`mission.hpp:265`) and
    `MissionAgentSpawn` (`:659`). The same hashed id is the particle resource
    class (`particle_catalog.cpp:16`, `particle_catalog.hpp:9`; this repo
    `src/assets/particle_reader.hpp:28`), so it is a generic editor name
    string, not a map level. Decision: keep it as the retained hint
    `MissionObject::level` (already parsed and pinned in
    `tests/cpp/test_mission_reader.cpp`); never use it for scene selection or
    spawn tiering; no runtime consumer is decoded.

14. **Objective-less activities stay blocked on their own managers (D3
    follow-up, W14.20).** The reference has no activity-completion VM. Its
    `refresh_current` completes only a non-empty objective set
    (`all_complete = !states_.empty()`, `jcause/remaster/gameplay/mission.cpp
    :5991-6010`); it classifies a `.bl` as an activity by name and derives an
    object kind with no completion rule (`mission_catalog.cpp:63-83`,
    `:84-96`); and it decodes none of the shipped activity managers -
    `CSideMissionType` (111 roots), `CDropoffManager` (1), `CGarage` (2),
    `CNamedPointFinder`, `CItemDropHandler` (2) -
    `jcause/docs/asset-coverage.md:133,176,188,192,195` lists them unhandled,
    and
    `jcause/remaster/README.md:5378,5425` states that side-mission/race
    scripts remain undecoded. The sweep therefore gains the
    `activity_complete` verdict, but a record gets it only when a decoded
    mechanic's authored complete request is present with no fail request, no
    retained token and an assembled world. Zero of the 123 activities
    qualify, so the 12 airstrike files, `SIDEMISSIONS`,
    `SIDEMISSIONDROPOFF` and `SIDEMISSIONHIJACKDROPOFFLOGIC` stay blocked
    with their named mechanic and `mission_vm.blocked_missions` stays open.

    The fourteen tokens still retained by the three activities with missing
    tokens come from already-decoded producer fields, not from undecoded
    field ids. `BENITOSIDEMAIRSTRIKE6`: `CTrigger` action `0xF647677E` carries
    `enable_teleport_button teleport_here`, and a `CTeleport` event
    `0x52A130EB` nested under the same root carries `teleport_here` (the
    nested object is not a typed root, so its event list is never fed).
    `SIDEMISSIONDROPOFF`: `CTrigger` action `0xF647677E` carries
    `waiting_for_mission_complete` plus five `*_dropoff` names, and
    `CTimerObject` fire `0x2B42CEE8` carries `disable_emp_obj` (twice). Its
    `CDropoffManager` root also carries `0x6BBFE335` = `fail_sidemission
    complete_sidemission`; that class is untyped, so the walk never feeds it.
    `SIDEMISSIONHIJACKDROPOFFLOGIC`: `CTrigger` action
    `0xF647677E` carries `{GUID}::vehicleintrigger disable_sm_outcar_nag`
    (the GUID event routes as an object event; the nag command has no
    consumer). Each of those commands addresses a manager the reference does
    not decode, so it stays retained with its exact text instead of being
    marked handled by name alone. The twelve airstrike files retain none:
    their walk only feeds `CGroupSpawner` enable/disable and one
    `CTimerObject` fire (`enable_mission_wanted`), and no completion request
    reaches the VM. `SIDEMISSIONS` is 111 `CSideMissionType` definition rows
    (each names a side-mission `.bl` and an enable/disable token pair in
    `0x39E82511` / `0x884ED8BB`); none carries a completion list.

**Remaining unknowns (non-blocking, tracked in code/docs):** `.spg` kdtree
bytes (opaque, retained and hashed; a labelled native grid answers spatial
queries, B5 closed); guest static-
placement re-grounding (moot under rule §7.2); ROI screen rects (APPROX,
frontend-confirmable).

### 7.9 Known-gap closure protocol

`docs/known-gaps.txt` holds the open reds (`gate|owner|reason`).
`docs/known-gaps-closed.txt` holds every gate that left it
(`gate|closed-in|evidence`). `tests/cpp/test_release_gate.cpp` asserts that the
two lists are disjoint, that their union equals the full 28-entry gap registry,
that no closed gate is still red, and that each closed entry names evidence
that exists in this repository (an existing path or a test tag present under
`tests/`). A gap closes only when the underlying gate stops being red; one
commit then removes the open line and adds the closed line, with a
`WORKLOG.md` entry carrying the before/after numbers and any deliberate
hash-pin updates. Partial closures are split into a new named entry first,
never recorded as a closed one. The full wave plan is
`docs/known-gaps-plan.md`.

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
