# justGODOT implementation plan

Status: design for implementation. No runner code exists yet.

This plan describes a **refactorable, readable Godot application** that uses original Just Cause PC assets and runs their behavior natively in Godot. It is not a plan to write another renderer, physics engine, video codec or mission framework from scratch. Existing open software supplies the engine substrate; our code supplies the asset importers, original-data mappings, original mission/gameplay semantics and evidence tests.

The companion [decoding reference](decoding-reference.md) is the field-level specification. This document assigns that work to Godot systems and milestones.

---

## 1. Goals, non-goals and acceptance language

### 1.1 Goals

1. Open the shipped `pc.tab`/`pc*.arc`/SARC installation without converting assets by hand.
2. Convert original models, textures, animation, physics and mission data into ordinary Godot resources at import time, and read the same data through the same library at runtime when streaming requires it.
3. Run the A1M1 beach mission end-to-end first: world, player, agents, vehicles, objectives, dialogue, music, HUD and FMV.
4. Extend to other missions only after the A1M1 acceptance slice is stable and deterministic.
5. Preserve original behavior where it is decoded. Native approximations remain explicit, configurable and measured against original evidence.
6. Keep the code small enough to change safely: typed modules, engine-standard resource types, independent tests and documented boundaries.

### 1.2 Non-goals

- A custom general-purpose engine, Vulkan renderer, video codec, physics solver or editor.
- Full original-engine AI/Havok/graphics parity by assertion. These are separate evidence targets, reached incrementally.
- Re-authoring roads, maps, geometry, missions or physics values to make a scene look right.
- Bundling original assets, generated videos, PPMs, dumps, large binaries or `out/` in the repository.
- Supporting every shipped mission before A1M1 is accepted.
- A single `Game`/`ViewerMain` class containing archive parsing, world simulation, rendering, physics, audio and UI.

### 1.3 Evidence vocabulary

Every importer and behavior uses one label in code and docs:

| Label | Meaning |
|---|---|
| `decoded` | Shipped bytes or guest-code execution establish the format/behavior. |
| `oracle-measured` | An original-engine capture establishes a value, but no shipped/guest-code source has been decoded. |
| `native` | Deliberate native approximation. It must be named and A/B switchable. |
| `fallback` | Labeled replacement for absent/unsupported content. It must never be presented as original. |
| `unknown` | Not established; preserve raw data and exclude from behavior. |

A test passing an approximation does not promote it to `decoded`.

---

## 2. Technology choices and why

### 2.1 Engine baseline

Use **Godot 4.x** and pin an exact stable version in `godot-version.txt` when bootstrapping. Do not depend on unreleased APIs.

Initial target is desktop with the **Forward+ renderer**. Add a compatibility-renderer smoke configuration after the first accepted scene; it is not allowed to alter simulation or assets. Low-end/mobile is not a first-stage target.

Recommended engine features, in preference order:

| Problem | Use first | Custom work only when necessary |
|---|---|---|
| Project/resources/scenes | `Resource`, `PackedScene`, `.tres`/`.res`, `SceneTree` | Import-specific resource classes only. |
| Meshes | `ArrayMesh`, `SurfaceTool` in editor/tools, `RenderingServer` for large runtime batches | Custom vertex/layout conversion, never a second renderer. |
| Large repeated instances | `MultiMeshInstance3D` and `RenderingServer` | Chunk registries and stream state only. |
| Materials | `StandardMaterial3D` for basic cases; `ShaderMaterial` for decoded original programs | Small original-shader translations. |
| Characters | `Skeleton3D`, `Skin`, `Animation`, `AnimationPlayer`, `AnimationTree` | SKL/ANIM importer and attachment constraints. |
| UI | `Control`, `CanvasLayer`, `SubViewport`, `TextureRect`, `Label` | Original layout and minimap generation. |
| Audio | `AudioStreamPlayer`, `AudioStreamPlayer3D`, mixer buses | Original bank/sequence decoding and voice policy. |
| Video | `VideoStreamPlayer` and standard codecs | FFmpeg conversion pipeline only. |
| Physics | Jolt as the underlying solver | Integration, deterministic ordering, original semantics and state. |
| Threading | `WorkerThreadPool`, thread-safe queues, `call_deferred` for scene mutation | Archive I/O and decode jobs. |
| Tests | GUT for GDScript, CTest/Catch2 for C++ GDExtension, golden scene scripts | Corpus and deterministic differential harnesses. |

### 2.2 C++ GDExtension versus GDScript

Use a **C++20 GDExtension** for parsing, binary decoding, streaming, physics integration, fixed-step simulation and performance-sensitive batching. Use **typed GDScript** for scene composition, editor import dialogs, UI, tools and test scenarios.

C++ is appropriate because the decoders are byte-sensitive and the world contains hundreds of thousands of objects and large binary streams. GDScript remains the default for behavior that benefits from Godot's scene model and rapid iteration.

Do not put the entire application in C++. Do not put binary parsers in GDScript. Do not expose raw pointers or byte offsets to GDScript; expose typed handles and value objects.

### 2.3 Existing open software

- **Godot**: scene graph, renderer, resources, animation, UI, input and audio.
- **Jolt**: rigid-body substrate. Keep the existing pinned Jolt version and ordering patch available as a source reference; choose the integrated version only after an ABI/determinism spike.
- **FFmpeg**: Bink video/audio extraction and standard-codec conversion. Do not maintain a second Bink decoder in the runner.
- **CMake + godot-cpp**: native extension build.
- **GUT / CTest / Catch2**: tests.
- **Python 3**: offline corpus inventories and evidence tools only, not the runtime engine.
- **clang-format / clang-tidy / gdformat / gdlint**: style and static checks.

### 2.4 Bink and FMV policy

Use an **offline FFmpeg conversion step**, driven by a manifest:

```text
original .bik
  -> build/import/video/<content-hash>/video.ogv (or WebM)
  -> build/import/video/<content-hash>/audio-<track>.wav (when separate control is needed)
  -> build/import/video/<content-hash>/metadata.json
```

Metadata records source hash, frame size, frame count, fps numerator/denominator, track mapping, output hashes and FFmpeg version. All original audio tracks must be mapped; do not repeat the old “first stream only” limitation.

The runtime uses `VideoStreamPlayer` for video and the audio mixer for tracks. The original fullscreen composition is a `Control`/`TextureRect` path with explicit `stretch` and aspect-preserving `letterbox` modes. Mission timing advances from the mission clock; video decode never drives mission state.

---

## 3. Architecture

### 3.1 Layered design

```text
Original installation
  pc.tab + pc*.arc + SARC + loose files
                  |
        [1] Binary readers (C++)
       pc.tab / SARC / Raw Property / image / RBMDL / PFX / SKL / ANIM / RDS
                  |
        [2] Typed decoded assets (C++)
       immutable structs, stable IDs, source provenance, raw unknowns
                  |
        +-------------------------+-------------------------+
        | Editor import           | Runtime direct reader   |
        | Godot resources         | chunk streaming         |
        +-------------------------+-------------------------+
                  |
        [3] Native Godot resources
       ArrayMesh / ImageTexture / Animation / PackedScene / .tres/.res
                  |
        [4] Independent runtime services
       world / mission / player / physics / AI / audio / HUD / saves
                  |
        [5] Godot scene composition + rendering + input
```

The editor importer and runtime reader call the **same** layer-1 and layer-2 functions. A direct reader may not invent different values from the importer.

### 3.2 Proposed repository layout

```text
justGODOT/
  README.md
  godot-version.txt
  CMakeLists.txt
  project.godot
  godot-cpp/                       # pinned dependency, not game content
  src/
    extension/
      register_types.cpp
      jc_extension.hpp/.cpp       # thin Godot-facing wrappers only
    archive/
      pc_tab_reader.hpp/.cpp
      sarc_reader.hpp/.cpp
      asset_store.hpp/.cpp
      raw_property_reader.hpp/.cpp
      source_manifest.hpp/.cpp
    assets/
      texture_decoder.hpp/.cpp
      rbm_model_reader.hpp/.cpp
      lod_reader.hpp/.cpp
      blo_reader.hpp/.cpp
      skeleton_reader.hpp/.cpp
      anim_reader.hpp/.cpp
      terrain_reader.hpp/.cpp
      rds_reader.hpp/.cpp
      particle_reader.hpp/.cpp
      audio_bank_reader.hpp/.cpp
    physics/
      pfx_reader.hpp/.cpp
      mopp_reader.hpp/.cpp
      physics_types.hpp
      jolt_world.hpp/.cpp
      heightfield.hpp/.cpp
      vehicle_model.hpp/.cpp
      sea_model.hpp/.cpp
      ragdoll_model.hpp/.cpp
    mission/
      mission_reader.hpp/.cpp
      mission_runtime.hpp/.cpp
      mission_tokens.hpp
      mission_state.hpp/.cpp
      mission_audio.hpp/.cpp
    runtime/
      fixed_clock.hpp/.cpp
      stable_id.hpp
      rng.hpp/.cpp
      world_streamer.hpp/.cpp
      entity_registry.hpp/.cpp
      actor_factory.hpp/.cpp
      player_controller.hpp/.cpp
      vehicle_controller.hpp/.cpp
      save_game.hpp/.cpp
    render/
      mesh_builder.hpp/.cpp
      material_registry.hpp/.cpp
      terrain_batches.hpp/.cpp
      water_clipmap.hpp/.cpp
      shadow_mask.hpp/.cpp
      minimap_baker.hpp/.cpp
    tests/
  godot/
    project.godot
    scenes/
      main.tscn
      bootstrap.tscn
      test_beach.tscn
    scripts/
      game_root.gd
      asset_manifest.gd
      hud_root.gd
      minimap.gd
      movie_overlay.gd
      debug_overlay.gd
    importers/
      import_dialog.gd
      import_runner.gd
    resources/
      materials/                  # original shader translations only
      shaders/
    tests/
  tools/
    convert_bik.py
    corpus_inventory.py
    compare_capture.py
  docs/
    implementation-plan.md
    decoding-reference.md
  tests/
    fixtures/                    # small synthetic bytes only
    corpus/                      # optional full-install tests
  build/                         # ignored
  out/                           # ignored
```

### 3.3 Composition root instead of a god object

`Main.tscn` is the only composition root. `game_root.gd` constructs services and injects references explicitly:

```text
GameRoot
  AssetManifest
  WorldStreamer
  MissionRuntime
  PlayerController
  PhysicsWorld
  EntityRegistry
  AudioDirector
  HudRoot
  SaveGameService
  DebugOverlay
```

Services communicate through typed calls and a bounded mission-command queue. They do not search the scene tree for one another and do not mutate global variables. Tests instantiate only the required services plus fakes.

### 3.4 Typed intermediate representations

Use immutable C++ structs between parsers and runtime. They contain numeric hash IDs, source record/entry, exact source ranges, decoded values and an optional raw unknown subtree.

Examples:

- `ArchiveRecord { id, page, size, virtual_offset, source_range }`
- `ModelAsset { bounds, materials[], source_name, content_hash }`
- `ModelMaterial { name, primitive, textures[4], constants[16], opacity, layout, vertices, indices }`
- `WorldInstance { instance_id, transform, lod_reference, physics_reference, damageable? }`
- `PhysicsBodyDesc { stable_token, shape_tree, com, mass, inertia_diag, damping, motion_type, filter }`
- `MissionSpawn { kind, spawn_index, name, template, transform, events }`
- `ActorHandle { kind, stable_spawn_index, generation }`

Never serialize pointers, Jolt IDs, Node paths, vector positions or scene-tree instance IDs as persistent identity.

---

## 4. Import and runtime data pipeline

### 4.1 Installation manifest

`asset_manifest.gd` selects an original installation. It records paths, file sizes and content hashes for `pc.tab` and every `pc*.arc`, plus an asset-format schema version. It never writes to the installation.

Cache identity:

```text
cache_key = hash(pc.tab bytes + ordered pc*.arc sizes/hashes + importer_schema + Godot version)
```

`build/import/` is ignored and disposable. Full-install corpus tests are optional and activated only by `JC_GAME_ROOT` or the manifest. CI uses synthetic fixtures and no proprietary content.

### 4.2 Import modes

**Editor import** produces native Godot resources for iteration and packaging:

- `.tres` for metadata, materials and small definitions.
- `.res` for large meshes/animations.
- `ImageTexture`/compatible `CompressedTexture2D` for images.
- `Animation` for clips, `Skeleton3D`/`Skin` for rigs.
- `PackedScene` for reusable prototype visual assemblies.
- `.ogv`/WebM and WAV for FMV.

**Runtime direct reading** handles world/chunk streaming without loading the whole island. It calls the same decoders and stores immutable typed assets behind handles.

**Packaging** includes generated Godot resources and manifests, not original game files unless the user explicitly supplies them locally. Converted content remains uncommitted.

### 4.3 Resource handles and lifetimes

`AssetStore` returns stable content-hash handles. `WorldStreamer` owns chunk assets. A chunk has:

```text
Unloaded -> Queued -> Reading -> Decoding -> ReadyToAttach -> Live -> Retiring
```

Worker threads read/decode. Only the main thread creates/mutates `Node`, `Resource`, `RenderingServer`, `PhysicsServer` and playback objects. Ready jobs attach via `call_deferred`.

References are strong only while a chunk is live. Raw archive reads use bounded mapped ranges or `pread`, never an entire 227 MB stream for one chunk.

### 4.4 Error and fallback policy

Malformed input returns a structured error with source, offset and reason. Unknown classes/fields remain in the raw tree with counts. Missing textures use a labelled checker only in diagnostics; they are not silently replaced in acceptance runs.

Fallback resources have an explicit `fallback` provenance and are excluded from hash comparisons. A decode failure must not become invisible magenta scenery or a fabricated primitive.

---

## 5. Godot rendering implementation

### 5.1 Mesh and material import

RBMDL converts to one `ArrayMesh` surface per material. Source-local Y-up positions and metre units are preserved. Indices are preserved initially; winding normalization follows the model-family and transform rules in the decoding reference, never a global flip.

Each `ModelMaterial` maps to a `ShaderMaterial` when a decoded program exists, otherwise a basic `StandardMaterial3D` with `native` provenance. Texture names resolve case-insensitively with slash normalization. Four texture slots remain intact even when later slots are currently unused.

Vertex layout conversion is centralized in `mesh_builder`:

- Positions `PackedVector3Array`.
- Normals from encoded D3DCOLOR or float3 according to the family.
- UV/UV2 `PackedVector2Array`.
- Vertex colours `PackedColorArray` from raw BGRA memory.
- Tangents/basis only for families whose fields are decoded.
- Skin weights/indices from palette records, with weight normalization and global-bone remapping.

No model parser writes Godot nodes. It returns data; the mesh builder creates Godot resources.

### 5.2 World scenes and batching

Use a small `WorldChunk` node per streamed terrain/world chunk, not a `Node3D` per prop. Static instances are grouped by `(mesh, material, lod, chunk)` into `MultiMeshInstance3D`. Dynamic actors use `MeshInstance3D`/`Node3D` because they move independently.

`BLO` transforms are transposed into Godot column-major transforms as required by the record. Preserve the basis and determinant; negative determinant affects winding. Nested-record composition remains unsupported until decoded; do not multiply guessed parent transforms.

LOD uses `visibility_range_begin/end` and a native hysteresis policy. The optional `.lod` final float is retained but not assigned a threshold meaning until decoded.

### 5.3 Terrain

Terrain uses the original GlobalHeights grid and GlobalTerrainData chunk textures. Chunks are built around the player from source offsets, not from a pre-decoded island-sized RGBA image.

Keep independent source selectors from the rework evidence:

```text
drawn, ground, physics, planner, cache
```

Initial default is the accepted `kDrawnU16` production behavior. `kGuestByte` is available only for A/B research after placement/coherency work. Do not switch a single subsystem to byte heights and call it fidelity.

Geometry and collision triangles use the same diagonal and source. Jolt receives the analytic surface resampled 2×; 4× is rejected by existing ragdoll evidence. Drawn scale and runtime scale remain separate configuration values rather than a universal `7.0`.

### 5.4 Original material/shader programs

Translate original programs into small Godot shader files by family. Keep names and evidence comments next to formulas:

- terrain `ps_1.1` composition + decoded ambient/diffuse sun.
- Diffuse/VertexColors/Bump variants.
- Facade/Window/Chrome/CarPaint with the decoded environment cube and family-specific fresnel rules.
- Vegetation, decals, skinned and emissive variants.
- Water body and optional planar reflection.
- Decoded projected shadow mask and detail overlay.

Do not invent one universal PBR conversion for every material. A simple StandardMaterial fallback is acceptable only as a labelled comparison path.

### 5.5 Water

Water uses an `ArrayMesh` clipmap with level selection and recentring, not one giant plane. The low-quality frame-4230 evidence keeps the decoded `2*v0` body when the render-target source is black. A native sky/reflection/foam blend is a separate labelled option.

The main collision world retains the water proxy for player/native support. The Jolt copy excludes it so ship hulls do not collide with an artificial solid sea surface.

### 5.6 Vegetation, particles and shadows

Vegetation uses `MultiMesh` with original types/textures and deterministic placement. Missing original types use an explicit named fallback only in the native profile; acceptance captures record the fallback count and cannot claim original placement.

Particles use bounded pools, decoded atlas animation and deterministic serials. Rendering instances are rebuilt from simulation state; they are not save data.

The decoded projected shadow mask is the initial faithful path. A generic Godot shadow map is an alternative labelled approximation and must not silently replace the mask in parity captures.

### 5.7 HUD and minimap

Use `CanvasLayer` + `Control` for HUD. Layout comes from decoded GUI values and original art.

The minimap has two implementations:

1. **Research/fidelity target:** runtime tile baking inspired by the decoded guest path — 8×8 tiles of 512×512, one per 4096 m cell, using a `SubViewport` top-down world render or a proven CPU splat after the bake mechanism is established.
2. **Current labelled equivalent:** the world-data bake
   (`src/runtime/minimap_bake.hpp`: terrain height + slope, water coverage,
   decoded jun roads and instance footprints on the decoded 512-texel grid) +
   `hud_minimap_raster`, retained as an A/B until the guest tile bake is
   understood.

The decoded zoom curve is used in both:

```text
target = clamp(1.3 - (horizontal_speed - 3)/20, 0.3, 1.3)
z += (target-z) * dt * (target>z ? 1.2 : 0.1)
radius = (rect_width/2) * 4096 / z
```

No separate ground clamp exists. Heading, marker placement, compass, briefing/objective overlap and altitude meter follow the decoded layout. Vehicles are not plotted without a decoded icon type.

---

## 6. Runtime simulation and gameplay

### 6.1 Fixed clock

Set `physics_ticks_per_second=120`. The deterministic mission/gameplay tick is an integer `uint64 tick`; `dt=1/120`. Rendering may interpolate but never changes simulation state.

Godot's `_physics_process` calls `GameRoot.step_once()`. The step order is explicit and tested:

1. Consume one quantized `JCInputFrame`.
2. Mission token/command boundary.
3. Player and agent controllers.
4. AI decisions and spawn commands.
5. Vehicle controllers and route state.
6. Projectile and effect simulation.
7. Physics step in stable ordinal order.
8. Apply body outcomes, deaths, health and spawn/death tokens.
9. Animation cursors and presentation state.
10. Checkpoint request service at the fixed boundary.
11. Canonical diagnostics/hash sampling.
12. Visual interpolation state for the next render.

Physics order within a step is `Boyancy -> boat propulsion -> tail -> integrate` for sea bodies, because guest execution proved it. Other systems use similarly documented ordering, not callback order.

### 6.2 Input

Use Godot `InputMap` for live input. Convert it to `JCInputFrame` containing stable action bits and quantized axes. Replay uses the same structure from files, so live and replay share the entire simulation path.

Do not let wall-clock SDL/Godot events directly alter mission time. Mouse look is quantized before simulation. Bots/replays are test tools, not hidden mission automation in the player build.

### 6.3 Mission VM

`MissionReader` decodes Raw Property definitions into immutable `MissionDefinition`. `MissionRuntime` advances only decoded objective/trigger/timer/relay/counter/cyclical/sequencer/music/dialog/movie/teleport/checkpoint behavior.

Events use a typed `MissionToken { text, origin, sequence, tick }`. Side effects are `WorldCommand`s: spawn agent/vehicle/object, enable actor, play audio, show HUD, set invulnerability/blindness, teleport, queue movie, capture checkpoint.

Unhandled tokens are retained in full, not truncated, and counted by system. An already-satisfied decoded event is handled/idempotent, not “unknown”. A newly handled token may not be a silent no-op: it must have a documented meaning or a justified idempotence.

`spawn_index` is the stable identity for agents and vehicles. Runtime vector order is never saved or used for script identity.

### 6.4 Entity registry and actor factory

`EntityRegistry` maps stable spawn indices to actor records. `ActorFactory` creates visuals, physics and gameplay state from definitions. Actor lifetimes are generation-tagged so stale references cannot target a respawned entity.

Post-checkpoint entities absent from the snapshot are tombstoned, not erased while a route/controller can hold a reference. Later legitimate spawn cues reuse the stable slot without duplication.

### 6.5 Player, AI and combat

The player controller is a kinematic capsule with decoded controller parameters where available. Native controller rules (speed, jump, snap, step and camera) remain labelled until guest-decoded.

AI consumes decoded agent settings and behaviour data. The native state machine and graph approximation are separate from original AI claims. Cooked/authored FSM execution activates only after alignment and names are validated; fallback paths are logged.

Hitscan/projectile combat uses real decoded weapon rows, ammunition caps, damage and ballistics. Projectiles carry stable serials and owner spawn indices. Explosion rendering never substitutes for the actual hit/damage path.

### 6.6 Animation

SKL and ANIM import to Godot `Skeleton3D`, `Skin` and `Animation`. Remap by bone name, not slot order. Missing bones use nearest shipped ancestors or documented fallback.

Use `AnimationTree` for locomotion composition where convenient, but original overlay clocks and one-shot trigger counters are simulation state and must be restored exactly. Root travel, attachment seats and gun mounts use the authored transforms. Original blend graph/IK remains unknown until decoded; native two-bone helpers stay optional and labelled.

---

## 7. Physics architecture

### 7.1 Substrate decision

Do a short spike comparing:

A. Godot's available Jolt integration through physics nodes/server APIs.
B. A dedicated `JCPhysicsWorld` in GDExtension using a pinned Jolt library directly.

Choose **B** if exact warm-state, stable solver ordering, custom sea bodies, controller state and cross-process checkpoint continuation cannot be expressed through A. Current evidence strongly suggests B is required for the fidelity path. Godot nodes remain presentation wrappers; they do not force a second physics world to disagree with simulation.

This is still using existing open physics software, not writing a solver. Original behavior lives in reader/integration/model modules.

### 7.2 Collision and shapes

Implement PFX shape trees to Jolt shapes:

- boxes/spheres/capsules/convex hulls/static compounds.
- dynamic storage mesh to convex hull; static storage mesh to mesh shape.
- `hkBvShape` child @0x08 for detailed collision; bounding child @0x04 only for broad phase/plane gate.
- transform/COM offset rules exactly as decoded.
- MOPP parse/validate; external terrain primitive sets remain unresolved and are not fabricated.

Terrain collision is generated from the height cache/heightfield, not MOPP terminal keys. The runtime 144×144, 4 m shape is the reference for that mechanism.

Water proxy filtering differs between the main collision world and the Jolt copy, as measured by M75.

### 7.3 Deterministic ordering

Port the stable-ordinal policy from the pinned Jolt patch into `JCPhysicsWorld`, with the patch applied and verified at configure time:

- terrain/static/player/agent/vehicle/prop/ragdoll-part/joint/constraint stable ranges.
- contact sort keys, constraint/CCD tie breaks and pair orientation by effective ordinal.
- unstamped fallback preserves upstream order.
- body creation after restore appends logical slots; it cannot renumber existing items.

Physics recreation/permutation tests must match bit-for-bit over fixed steps. If the integrated Jolt version changes, rerun pristine-patch application and every physics gate.

### 7.4 Land vehicles

Implement the native RPM/clutch model from authored `.pfx` curves first because it has route evidence. Keep the Jolt `VehicleConstraint` path as another backend with explicit labels:

- Steering sign corrected at the Jolt call site only.
- Nonzero input wakes sleeping chassis.
- Jolt clutch `strength=max(derived,100)` is a labelled stand-in. Five derived replacements failed; do not refit them without new Havok evidence.
- Native RPM, gear, clutch slip and transmitted torque are checkpoint state.
- Authored shift points remain unit-proven until a route actually reaches an upshift.

The route planner is native, not the original AI driver. Use the decoded road graph and terrain/OBB checks, named handling profiles only where present, and the measured retry/recovery policies. Never pretend the native route is an original patrol graph.

### 7.5 Sea bodies and buoyancy

Sea bodies are plain dynamic bodies, not wheeled vehicles. Use decoded COM, tensor, damping, guest gravity factor, hull geometry and buoyancy formula from the reference.

Do not use the land slab approximation for ships; it launches them. Keep slab only as the labelled land fallback. Sea propulsion/rudder uses the guest setters, volume gate, direction and damping formulas. Tail impulse is wired only for a gated asset with nonzero FrontArea/Drag.

### 7.6 Ragdolls

Shipped files do not provide a complete ragdoll asset. Construction is therefore runtime policy. The 11-part/10-joint Jolt model and its native masses/damping are labelled defaults, not decoded original rig data.

Warm-start/sleep state is separate versioned data: contacts, joint lambdas, sleep spheres/timers, previous dt, kinematic capsule history, dynamic sleep records and vehicle controller history. Never serialize Jolt body/constraint IDs or `SaveState` streams.

---

## 8. Audio, dialogue, music and FMV

### 8.1 Audio architecture

Use one mixer concept mapped to Godot buses:

```text
Master
  SFX
  Music
  Dialogue
```

Original bank/sequence readers produce PCM or Godot audio streams. `AudioStreamPlayer3D` handles world sounds with decoded attenuation/pan; `AudioStreamPlayer` handles 2D music/UI. Voice allocation and priorities are centralized in `AudioDirector`; no subsystem opens its own device or mixer.

Mission dialogues and music are selected from decoded objects and tokens, not hardcoded track order. `CMusicObject` start/stop/switch cues are honored. Original crossfade/volume semantics remain unknown until decoded; immediate stop/start is labelled.

### 8.2 FMV

Offline FFmpeg output is treated as another imported asset with a content hash. Mission schedule data supplies intro/outro names and durations. Playback supports every audio track, exact fps and letterbox/stretch composition. A missing movie reports the name and continues only through an explicitly documented timed path; no arbitrary still is substituted.

---

## 9. Saves, checkpoints and determinism

### 9.1 Save format

Use a versioned native format with a small header, bounded little-endian sections and payload hash. Ordinary records without a checkpoint remain byte-identical to the original native v1 contract. Checkpoint schemas are appended and independently versioned; old readers stay available and never reinterpret suffixes.

Save validation rejects unknown versions, truncation, excessive counts, non-finite values, duplicate/unknown identities and trailing bytes before any state mutation. Cross-backend restores fail closed with named reasons.

### 9.2 Checkpoint state

Capture at the fixed-step boundary after authored `MemorySave`/`memorysave`/`delayedmemorysave` requests. Immediate/delayed remain distinct records because shipped fields do not settle the original timing; fixed-step servicing is a labelled native policy.

State includes mission cursors, player health/armour/ammo/weapon, spawn masks, agents/vehicles by stable index, AI/RNG/route state, mounted weapon slot, live projectiles, ragdoll/warm state, particles, animation, locomotion, interactive vehicle and backend-specific state.

Restore remains explicit and default-off initially. Death restore is the first route. Cross-process export/import is opt-in, exclusive-create, validates mission/assets/schema and is pending until the corresponding sequence is serviced in-process. Never overwrite a user save slot.

### 9.3 Determinism harness

For every meaningful simulation slice:

- Run the same input twice and compare canonical state hashes.
- Run an uninterrupted reference and a capture/mutate/restore branch through subsequent fixed steps and compare each sample.
- Repeat across process boundaries for portable state.
- Include active entities, not only empty/default records.
- Reject the first divergent step with a named subsystem and state field; never average away or rerun until green.

Canonical state hashes include the whole save plus per-subsystem hashes, making a mismatch diagnosable.

---

## 10. Testing and acceptance strategy

### 10.1 Test pyramid

**Byte/unit tests**

- Synthetic malformed and boundary inputs for every reader.
- Exact DXT/texture, RBMDL layout, SKL/ANIM, PFX, MOPP and mission field values.
- No original assets required in CI.

**Optional corpus tests**

- Activated by an original installation path.
- Assert counts and zero malformed records: 7,000 pc.tab records, 3,309 SARCs/199,902 entries, 20,719 images, RBMDL/material family census, PFX and MOPP sets.
- Record counts and content hashes without committing content.

**Godot resource tests**

- Import a small synthetic model/texture/rig and inspect the resulting `ArrayMesh`, `ImageTexture`, `Skeleton3D`, `Animation`, `ShaderMaterial` and node structure.
- Verify scene mutation occurs only on the main thread.

**Deterministic simulation tests**

- Fixed-step unit tests for controller, mission VM, vehicles, sea bodies, projectiles and save codec.
- Full A1M1 route and focused physics segments.
- Reference vs restore comparisons and repeat runs.

**Presentation tests**

- Same effective camera, internal resolution, viewport and content state.
- PPM capture only in ignored `out/`; compare ROI/full-frame metrics and byte identity where required.
- Frame-4230 terrain/water/shadow/HUD fixtures from existing evidence, without committing oracle images.

### 10.2 Acceptance gates are specific

Examples:

- Archive gate: full corpus decodes with zero structural failures and exact counts.
- Texture gate: every shipped DDS/BMP/TGA decodes; compressed-format unit pins match expected RGBA bytes.
- Geometry gate: model bounds/index validity, face-normal medians and source triangle collision agreement.
- A1M1 gameplay gate: authored objectives complete 5/5 with real input, no director teleport, no missing mission tokens hidden, two runs identical.
- Vehicle gate: entered vehicle capture/restoration, drive and exit match reference on each supported backend.
- Sea gate: SEVE_008 floats and drives, max speed remains in the guest-derived band, two runs identical; land routes unchanged.
- HUD gate: decoded rect and zoom, original art, minimap comparison improves against a stated baseline.
- Save gate: old schemas read, malformed inputs reject, subsequent fixed-step hashes match.

A gate is never made green by deleting its assertion, hiding logs or tolerating a new failure without analysis.

---

## 11. Performance and memory plan

### 11.1 Budgets

Initial budgets are measurements, not promises:

- Main-thread simulation/render submission target: 16.6 ms at 1280×720 on the development host; record p50/p99/1%-low rather than claiming universal 60 fps.
- Worker pool default: 4 threads, configurable.
- Chunk attach budget per frame: bounded and reported.
- Texture upload budget per frame: bounded; no synchronous whole-island decode.
- Full decoded image corpus (~14.6 GB) is never resident.
- Object count uses MultiMesh/batches, not hundreds of thousands of scene nodes.

### 11.2 Streaming

- Terrain/world chunks load by camera/player cell with hysteresis.
- Prioritize the current mission objective and visible chunks before speculative neighbors.
- Texture mip/LOD uploads are asynchronous; no per-texture fence per draw.
- Install GPU resources after readiness; a draw needing an unfinished resource uses its previous valid LOD or a labelled pending path.
- Cache eviction uses last-used chunk and pinned-mission state, not wall-clock nondeterminism.

### 11.3 Instrumentation

Expose Godot monitors plus custom counters:

- Archive bytes read, cache hits, jobs queued/active/failed, attach time.
- Meshes/instances/draw calls/triangles per chunk and LOD.
- Texture bytes live/uploaded and compression format.
- Physics bodies/islands/steps/sleeping bodies/contact pairs.
- Audio voices/underruns and movie queue drops.
- Mission ticks/hash and checkpoint bytes.
- Frame p50/p99/1%-low, separated into simulation, rendering, I/O and attach.

Performance changes require an A/B capture and unchanged simulation hashes.

---

## 12. Milestones

Each milestone ends only after its acceptance checks and documentation are complete. Commit small, reviewable changes by subsystem.

### M0 — Project skeleton and conventions

**Work**

- Pin Godot, godot-cpp, Jolt and FFmpeg versions.
- Create CMake extension, empty Godot project, formatting/lint, CI.
- Add manifest path configuration, ignored `build/`/`out/`, fixture conventions.
- Implement composition root and typed error/result/provenance types.

**Accept**

- Empty Godot project opens on CI/dev host.
- C++ and GDScript test harnesses run.
- No original installation is needed for base CI.

### M1 — Archive and Raw Property readers

**Work**

- `pc.tab`, cumulative ARC mapping, SARC v4 lookup, source ranges and bounds checks.
- Raw Property node/variant parser with recursion/string/array caps.
- Content-hash manifest and optional corpus runner.

**Accept**

- Full archive validates: 7,000 records; 3,309 SARCs/199,902 entries.
- Case/slash/basename lookups match corpus expectations.
- Malformed offsets, duplicates and truncations fail with source+reason.

### M2 — Texture decode and material resource foundation

**Work**

- DDS DXT1/3/5, uncompressed/palette formats, BMP and TGA.
- Mip/cube retention, RGBA output, Godot image/texture conversion.
- Basic StandardMaterial and missing-texture diagnostic.

**Accept**

- Corpus: 20,719 images with zero failures; counts match reference.
- Unit pins for block interpolation, alpha, mip chains and all cube faces.
- A small model displays correctly with original diffuse texture.

### M3 — RBMDL, `.lod`, world instances and first beach frame

**Work**

- RBMDL bounds/material streams/index/sentinel and all current layout families.
- `.lod` resolution, BLO transforms, static MultiMesh batching.
- First A1M1 scene/terrain/chunk visual with original atlas.
- Effective camera and winding/depth test fixtures.

**Accept**

- Every material family has a disposition and unit/corpus validation.
- First beach frame renders original meshes/textures at the matched camera.
- Drawn terrain and collision triangle surface agree.
- No per-object node explosion; draw/instance counts are logged.

### M4 — Terrain and world streaming

**Work**

- GlobalHeights and GlobalTerrainData chunk loading.
- 4 m cache semantics, terrain mesh updates, dirty-range upload.
- Source selectors and A/B diagnostics for u16 versus guest byte.
- Async worker pool, chunk state machine, eviction and metrics.

**Accept**

- Camera travel produces no synchronous whole-chunk decode stalls beyond measured budget.
- Two identical travels produce the same scene/resources and frame hashes.
- No node/GPU resource is created on a worker thread.
- M0 beach identity remains stable.

### M5 — Skeleton, animation and characters

**Work**

- SKL/ANIM importer, bone-name remap, palettes, skins and `Animation` resources.
- Player/AI visual actors, locomotion state, attachment seats and gun mounts.
- Root travel and overlay clocks as simulation state.

**Accept**

- Rico and 31 agents use original meshes/clips, not bind-pose stand-ins.
- Bone transforms and skinning match source tests; driver/gunner seats match authored transforms.
- Pausing/resuming/restoring a clip does not replay one-shot events.

### M6 — Mission definition, VM and A1M1 gameplay slice

**Work**

- Mission object classes, objectives, triggers, timers, relays, counters, cyclicals, sequences, dialogs, music and spawn cues.
- Stable-spawn registry and world-command consumers.
- Player controller and basic combat/AI sufficient for the route.
- Full unhandled-token report and mission diagnostics.

**Accept**

- A1M1 completes 5/5 from real input with no test teleport or objective shortcut.
- Two runs match state hashes and mission event sequence.
- The unhandled-token ceiling only decreases, with every remaining token named.

### M7 — HUD, minimap and basic audio

**Work**

- HUD layouts/art, objective/subtitle/combat panels, compass and altitude meter.
- Initial minimap equivalent (ramp+raster+jun roads) plus decoded zoom/projection.
- Audio bus, dialogues and CMusicObject playback.

**Accept**

- HUD matches decoded rect/layout at 640×480 and 1280×720.
- Minimap transform and zoom match recovered states; no vehicle icons are invented.
- Radio/music cues resolve with zero underruns on the reference host.

### M8 — Physics bodies, ragdolls and checkpoints

**Work**

- PFX shapes/mass properties/filters, Jolt integration and stable ordinals.
- Kinematic player/agent capsules, dynamic props and ragdolls.
- Versioned save/checkpoint framework and warm/sleep state.

**Accept**

- Physics unit and recreation/permutation cases match bit-for-bit over fixed steps.
- Agent deaths create bounded ragdolls and settle deterministically.
- Capture/mutate/restore equals uninterrupted continuation, including cross-process portable fields.
- Old v1/no-checkpoint bytes remain identical.

### M9 — Land vehicles and native planner

**Work**

- Native RPM/clutch model and Jolt VehicleConstraint backend.
- Driver/gunner seats, mounted weapon, handling profile where named.
- Route planner, terrain/OBB avoidance, recovery and mesh-slope policy.
- Entered vehicle checkpoint/restore.

**Accept**

- Entered native and Jolt routes drive/exit after restore with reference hashes.
- Named-prototype A/B uses authored speeds and deterministic completion.
- Hashed Sheldon and flagship routes remain unchanged unless a named intentional change is documented.
- Jolt clutch remains labelled stand-in; no fitted replacement is called authored.

### M10 — Water, buoyancy and boats

**Work**

- Water clipmap/body and main-vs-Jolt proxy semantics.
- Generic buoyancy formula, lattice generator, sea-body mode and damping.
- Boat propulsion/rudder/tail and sea checkpoints.

**Accept**

- SEVE_008 floats and drives with decoded model, in the guest-derived speed band, two runs identical.
- Guest-vs-native replay comparison is documented, including bed-source divergence.
- Slab-on-ship is never used; dry land routes remain byte-identical.

### M11 — FMV and presentation completion

**Work**

- FFmpeg Bink manifest/conversion, multi-track playback, mission schedule and composition.
- Vegetation, particles/effects, decoded shadow mask/detail overlay and water options.
- Frontend menu/settings/save slots integration.

**Accept**

- Intro/outro playback uses all original tracks at authored fps with zero dropped frames/underruns in the reference run.
- Menu-to-game-to-outro order and HUD transitions match existing evidence.
- No movie decode advances mission state.

### M12 — Save games and full checkpoint continuation

**Work**

- Complete schema migrations, validation and exclusive export/import.
- Full agent/AI/vehicle/projectile/effect/animation/interactive state.
- User-facing save/load UX distinct from authored checkpoint memory.

**Accept**

- v1 and every checkpoint schema reads correctly; malformed files fail before mutation.
- All supported state continues identically in-process and across processes.
- No restore silently adopts a new spawn, wrong backend or mismatched mission.

### M13 — Materials/render parity campaign

**Work**

- Remaining material/shader families, environment cube and bump declarations.
- Frame-4230 terrain/water/shadow/HUD measurements and ROI gates.
- Minimap runtime tile-bake investigation and implementation if decoded.

**Accept**

- Per-material dispositions are backed by source/capture evidence.
- Metrics improve against named baselines without changing unrelated state.
- Minimap equivalent remains labelled until the guest bake is implemented.

### M14 — Broader mission support

**Work**

- Mission catalog and data-driven scene resolution.
- Additional decoded mission classes and actor mechanics.
- Generic player/AI navigation, including explicit multi-level support planning.
- Mission-specific acceptance scenarios selected by evidence, not guesses.

**Accept**

- A1M1 remains green.
- Each new mission has a named route, completion definition and deterministic evidence.
- Multi-level interiors are either supported by a real planner or reported as a precise ceiling; no route is declared complete by teleporting.

### M15 — Optimization and release hardening

**Work**

- Profile and optimize batches, uploads, memory and workers.
- Full-suite CI, corpus tests, save migrations and installation robustness.
- Packaging, cache invalidation, diagnostics and user documentation.

**Accept**

- Full suite passes with no known-red gate hidden.
- Two complete A1M1 runs are byte-identical in canonical state and expected captures.
- Performance reports distinguish simulation/render/I/O/attach and make no universal fps claim.
- Package runs without the original source tree path hardcoded and without mutating the installation.

---

## 13. Coding and review conventions

### 13.1 Readability rules

- Files and GDScript use `snake_case`; Godot wrapper classes use `JCPascalCase`; C++ domain types use `JCSnakeCase` or project-standard `PascalCase` consistently.
- Public functions have a short contract comment: inputs, outputs, errors and provenance.
- Importers do not create scene nodes. Runtime systems do not parse bytes inline. UI does not mutate physics state directly.
- Prefer small translation units and value types. If a module grows multiple responsibilities, split reader/model/runtime/tests rather than adding another section to a giant file.
- Every native approximation is a named enum/config option with a log line, not a scattered magic boolean.
- Prefer an existing, maintained dependency (Godot subsystem, Jolt, FFmpeg, a standard codec) over in-house infrastructure; record the dependency, version and why it was chosen. Custom code is reserved for original formats and original behavior.
- Follow Godot idioms for file naming, resources, scenes, signals and typed APIs; follow the project's one-term-per-thing vocabulary across C++, GDScript, docs and logs.
- Raw unknown fields are retained, not coerced into guessed enums.
- Comments link to the evidence doc/address for non-obvious layouts and formulas.

### 13.2 Godot conventions

- Scene composition lives in `.tscn`; procedural assembly lives in factories.
- Use `_ready` for local initialization, `_physics_process` for fixed simulation, `_process` only for presentation.
- Use `call_deferred` for main-thread attach/remove. No worker-thread scene mutation.
- Prefer engine `Resource` caching and reference ownership over custom global registries where practical.
- Use `AnimationTree` for blend orchestration, but keep original timing/overlay counters in simulation.
- Do not use Godot groups or `get_nodes_in_group` as a second identity system. Stable spawn tokens are authoritative.

### 13.3 Review checklist for every change

- What shipped bytes or guest execution justify this behavior?
- Is the path labelled decoded/oracle-measured/native/fallback?
- Does it preserve old files and default behavior?
- Is there a unit test with malformed input and a deterministic simulation test?
- Are all new nodes/resources created on the main thread?
- Does it allocate per object when MultiMesh/chunk batching is appropriate?
- Does it introduce wall-clock time, pointer identity, hash iteration order or platform-endian assumptions?
- Did docs and native-runner/uncertainty notes change accordingly?

---

## 14. Risks and explicit decisions

| Risk | Decision |
|---|---|
| Godot Jolt does not expose exact ordering/warm state | Use dedicated GDExtension Jolt integration; keep stock physics only for experiments. |
| Full island decode overwhelms memory | Chunked direct readers and compressed/on-demand resources; never decode the entire corpus. |
| Two import paths diverge | One shared parser library and corpus hash tests for both paths. |
| Native approximations become invisible defaults | Provenance enums, A/B flags, acceptance logs and docs. |
| Physics height source mismatch | Independent source slots; no single-subsystem byte switch without coherency evidence. |
| Mission VM becomes a hardcoded A1M1 script | Data-driven definitions and token consumers; mission-specific behavior requires decoded evidence. |
| Node count grows uncontrollably | Chunk/MultiMesh architecture from the first scene. |
| FMV maintenance burden | Offline FFmpeg only; Godot standard video/audio playback. |
| Save compatibility expands without bound | Bounded independently versioned sections and fixture-pinned old readers. |
| Tests depend on proprietary assets | Synthetic fixtures in CI; full corpus is opt-in via external manifest. |

---

## 15. Immediate first work packages

The first four pull requests should remain narrow:

1. **PR1 scaffold:** Godot/CMake extension, manifest, ignored outputs, test harness, style checks.
2. **PR2 archive:** `pc.tab`/SARC/Raw Property + unit tests + optional full-corpus inventory.
3. **PR3 textures:** image decoders, Godot conversion and full-image corpus gate.
4. **PR4 first mesh:** RBMDL reader and one beach model/scene with original texture, bounds and triangle tests.

After PR4, implement world/chunk streaming before adding more gameplay. This prevents the architecture from becoming a large single-scene demo that later needs a rewrite.

The implementation is ready to begin when these documents, the original installation manifest and the optional corpus test path are available locally.

---

## 17. Reference baseline: the original paths already run the full game

This plan is a port of a *working* original game, not a reconstruction from an unfinished prototype. Before the remaster/rework effort began, the full retail game was technically playable through the original engine code on two paths in the `jcause` tree.

### 17.1 Two working original paths

| Path | What it is | Evidence |
|---|---|---|
| **Software oracle** | AOT/JIT emulation of the original x86 engine plus Win32/DirectInput/D3D9/audio/Bink shims and the software D3D9 renderer. | First interactive 3D gameplay (`HANDOFF.md`); parachute/landing/tutorial through guest input (`docs/handoff.md`); a 3,687,324,581,094-step / 53,627.7 s app session at 68.8 M steps/s, 12.45 fps (`docs/native-runner-inventory.md`). |
| **Native runner** | Whole-image static recompilation of `JustCause.exe` to arm64 (`native_image_n3`) plus the same platform shims; removes per-instruction emulator machinery while preserving guest semantics. | Menu → New game → retail load → all 2,470 intro frames → freefall (N3.20); canopy, steering, tutorials, hillside/water landing, death, `GAME OVER` (N3.28); recorded/replayed routes match 30/30 phase samples and 115/115 camera probes (N3.34/36); 54/54 fight checkpoints (N3.39); original save load plus long gameplay (N3.61, `live-r4`/`live-perf`); Los Miraoles objectives across 3/3 fixed-clock runs and later audio-gated stages (N3.98+). |

`a3b9863` (2026-11-26) already had live uncapped native play, before the `5041e99` remaster scaffold. The AOT/JIT remains the behavioral oracle: `--jit=off` must stay a complete no-op, and default/oracle behavior changes only with a measured, frame-gated result.

### 17.2 What the baseline actually proves

Proven: the original engine boots, loads retail content and saves, renders, plays audio/FMV, accepts live and replayed input, runs combat, and progresses non-A1M1 mission objectives on both original paths.

Not proven by these documents: final mission completion or credits, all 21 story missions, all 123 activities, or 100% content. The longest measured run is a runtime/session measurement, not a completion certificate. Treat “full game playable” as **full-engine/content operability**, and keep three separate acceptance levels for Godot:

1. **Capability baseline (already supported originally):** boot, live gameplay, saves, traversal, combat and non-A1M1 objectives.
2. **Main-story completion:** needs dedicated 21-mission end-to-end evidence and the final outro/credits.
3. **All content:** needs activities, races, locations, traversal and a content checklist.

### 17.3 Decisions from the original work that this port preserves

1. **Original engine semantics first.** The original runner needed no reimplementation of `.rbm`, `.blo`, `.bl`, mission or physics formats; lifted engine code parsed them. The strongest lesson is to reproduce original rules for the content we port rather than author substitute mission systems. Godot's mission runtime is a reimplementation and therefore a *separate validation problem*, never evidence inherited from the original baseline.
2. **Oracle/production split.** Keep a separate software/oracle configuration for behavior and pixel comparisons. Do not tune production until it diverges from the oracle without a measured gate.
3. **The 32-bit guest process model is real.** Fixed 4 GiB numeric address space, PE base `0x00400000`, 32-bit pointers, cdecl/stdcall/thiscall cleanup, TEB/FS/GS, SEH chain, per-thread x87 and MXCSR, exact post-call rule. A Godot port that decodes original data must preserve the same numeric ranges, pointer widths and stack-cleanup conventions when interpreting them. Loud traps, never fabricated returns.
4. **Imports are an ABI surface, not just names.** 203 imports over 11 DLLs; each needs correct stack cleanup. COM objects (D3D9/DirectInput/DirectSound) dispatch through guest vtables outside the PE import count. Godot's platform integration must keep the same distinction between engine-owned interfaces and the few DLL-shaped formats (DDS/BMP/TGA, Bink, waveOut/DirectSound contracts, registry storage).
5. **Host shims parse only DLL-shaped formats.** Archive/SARC/model/world parsing belongs to engine data paths. justGODOT's native importers take that role, so they must follow the decoded formats, not a shim-shaped subset.
6. **`pc.tab` mapping is cumulative by actual file size**, with case-insensitive lookup and loud ambiguity; async `ReadFileEx` + APC completion is the original streaming contract.
7. **Renderer roles stay separate.** Software D3D9 is the pixel oracle; Vulkan is production. Per-draw constants are immutable; render-target hazards and pass boundaries are preserved; projective divide applies even at count zero; merges are only for measured-safe hazard groups.
8. **Audio is mission input.** The CODA worker is a real guest thread with its own TEB/stack; device completion belongs to the opening thread's clock; Bink queues one exact PCM slice per presented frame, multi-track. Silent mode is explicit. Godot mixing must not turn dialogue/music completion into cosmetic events.
9. **Input is one bridge.** `SDL event → HostInput → HostInputBridge → DirectInput8 injected keyboard/mouse → guest GetDeviceState/GetDeviceData`, with 256-key DIK mask, four mouse buttons, relative dx/dy/wheel, held state and buffered edges; human and replay share it. Godot's `InputMap`/`JCInputFrame` equivalent must preserve that single path.
10. **Timing modes stay separate.** Deterministic replay uses fixed 1/30 per Present (per guest thread in frame); live play uses host-time accumulation on the 1/30 grid with bounded catch-up; Bink pacing uses raw host time. Host-time runs are not bit-identical oracle comparisons. Modal tutorials are mission state dismissed by input, never bypassed.
11. **Original saves are not remaster saves.** `JCSaves.sav`: profile chunk `0x4000`, slot *n* at `n × 0x14000 + 0x4000`. Restore before every A/B. Do not invent the original format from early stubs.

### 17.4 Evidence boundary relative to later rework

Later A1M1-specific rework evidence (decoded mission VM token coverage, the native viewer's director/input-bot routes, multi-mission input-bot gates from December) is not the original baseline and does not upgrade it. Conversely, the original baseline does not diminish those later results: they are additional, separately gated evidence. Use the original baseline for architecture/contract questions and the rework M-series for field-level decoder corrections.

### 17.5 Acceptance for this port

- Godot's first full-slice acceptance remains A1M1 end-to-end (M6).
- Before claiming broader playability, run the capability-baseline check: original boot, live play, save load, traversal, combat and at least one non-A1M1 objective through Godot.
- Never state “the full game works in justGODOT” without a dedicated campaign/content evidence record. The original baseline itself does not support that sentence.
