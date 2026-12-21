cmake_minimum_required(VERSION 3.25)

project(just_godot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Pinned toolchain dependencies. Never point these at floating branches.
set(JC_GODOT_CPP_COMMIT "714c9e2c165db2dcb7e6ea57e62a04204d3cfbfa" CACHE STRING
    "Exact godot-cpp commit (tag godot-4.4-stable)")
set(JC_CATCH2_TAG "v3.7.1" CACHE STRING "Exact Catch2 release tag")

include(FetchContent)

# Keep godot-cpp headers quiet under our warning flags.
set(GODOTCPP_SYSTEM_HEADERS ON CACHE BOOL "Expose godot-cpp headers as SYSTEM" FORCE)

FetchContent_Declare(
    godot-cpp
    GIT_REPOSITORY https://github.com/godotengine/godot-cpp.git
    GIT_TAG ${JC_GODOT_CPP_COMMIT}
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(godot-cpp)

# Core domain code is engine-independent so unit tests stay fast and standalone.
add_library(jc_core STATIC
    src/core/jc_error.cpp
    src/core/provenance.cpp
)
target_include_directories(jc_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

function(jc_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()
jc_enable_warnings(jc_core)

# Archive layer: pc.tab table, cumulative pc*.arc mapping, SARC v4 containers
# and the combined read-only reader/store. Engine-independent like jc_core.
# package_cache.cpp (docs/next-steps.md step 14, M15) is the deterministic
# packaging cache-invalidation key (pc.tab bytes + ordered pc*.arc entries +
# importer_schema + Godot version) and the generated-resources-only packaging
# manifest structure model: it lives here because the cache key is defined
# over the archive layer's inputs.
add_library(jc_archive STATIC
    src/archive/pc_tab_reader.cpp
    src/archive/sarc_reader.cpp
    src/archive/archive_reader.cpp
    src/archive/asset_store.cpp
    src/archive/raw_property_reader.cpp
    src/archive/package_cache.cpp
)
target_include_directories(jc_archive PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_archive PUBLIC jc_core)
jc_enable_warnings(jc_archive)

# Asset decoders: engine-independent DDS/BMP/TGA texture decoding, RBMDL
# geometry reading, `.lod`/`.blo`/`.cgd` world-instance reading, `.ee`/`.epe`
# entity prototype decoding and the GlobalHeights terrain heightfield for the
# import pipeline (docs/implementation-plan.md section 3.2, assets/).
# prototype_reader builds on the archive-layer Raw Property reader (same
# pattern as jc_mission), so jc_assets links jc_archive.
add_library(jc_assets STATIC
    src/assets/texture_decoder.cpp
    src/assets/rbm_model_reader.cpp
    src/assets/lod_reader.cpp
    src/assets/blo_reader.cpp
    src/assets/terrain_reader.cpp
    src/assets/terrain_chunk_reader.cpp
    src/assets/skeleton_reader.cpp
    src/assets/anim_reader.cpp
    src/assets/audio_bank_reader.cpp
    src/assets/rds_reader.cpp
    src/assets/prototype_reader.cpp
    src/assets/weapon_reader.cpp
    # W2.6: the vegetation XML tables (VegetationTypes/VegetationSet/GrassTypes)
    # and their pc.tab record selectors (docs section 5.8).
    src/assets/vegetation_reader.cpp
    # W2.7: the particles.bl catalog, the XML-style effect documents and the
    # decoded particle atlas identity table (docs section 5.9).
    src/assets/particle_reader.cpp
    # W6.4: the AI content decoders (authored .fsm, cooked .bfsm, .spg nav graph).
    src/assets/fsm_reader.cpp
    src/assets/ai_graph_reader.cpp
)
target_include_directories(jc_assets PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_assets PUBLIC jc_core jc_archive)
jc_enable_warnings(jc_assets)

# FMV manifest + mission-clock timing (M11, docs/next-steps.md step 10;
# docs/decoding-reference.md section 5.12): the pure-C++ metadata seam for
# the offline FFmpeg conversion of the original Bink movies (source .bik
# hash, frame size/count, authored fps as a rational, the FULL audio-track
# mapping, output hashes, FFmpeg version) plus the mission-clock timing
# helpers ("decode never advances mission state": mission steps span the
# movie duration, frame N is due at wall_start + N/fps, and the playback
# cursor has no path to the mission clock). It lives in src/assets because
# it describes converted import-pipeline output (the same reason
# package_cache.cpp lives in the archive layer), and it is engine-
# independent — no Godot, no FFmpeg, no wall clock — so CTest runs it
# headless. Links jc_core for JCResult/JCError only.
add_library(jc_fmv STATIC
    src/assets/fmv_manifest.cpp
)
target_include_directories(jc_fmv PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_fmv PUBLIC jc_core)
jc_enable_warnings(jc_fmv)

# Mission definitions: decodes mission `.bl` Raw Property payloads into
# typed MissionDefinition objects for the well-documented A1M1 classes and the
# mission CSV text table (mission_csv.cpp) into MissionCsvTable (docs/
# implementation-plan.md sections 3.2 and 6.3, M6; docs/decoding-reference.md
# sections 8.1/8.2/8.2.1/2.8). mission_runtime.cpp is the deterministic
# native-reimplementation mission VM (MissionRuntime: typed MissionToken in,
# WorldCommand out; plan sections 6.3/9.3, decoding-reference 8.3).
# world_command_consumer.cpp is the deterministic WorldCommand consumer /
# dispatcher (JCWorldCommandConsumer: the consumption side of the same
# WorldCommand contract, typed effect lists + optional realization sinks;
# plan sections 6.3/9.3) — it lives in jc_mission because its only type
# dependency is mission_tokens.hpp (this library) and it is the consumer
# half of the MissionRuntime producer contract.
# Engine-independent like jc_core; builds on the archive-layer Raw Property
# reader, so it links jc_archive (which pulls jc_core in through its own
# PUBLIC dependency).
# token_coverage.cpp is the mission token coverage audit (M14 step 13): a
# deterministic map of every token class / WorldCommandKind the reader+VM can
# encounter, each handled or carrying a NAMED unhandled disposition (the
# unhandled-token ceiling); mission_catalog.cpp is the data-driven mission
# catalog (M14 step 13): id -> decoded MissionDefinition from registered data,
# no hardcoded mission script (the mission path was already data-driven — the
# catalog wraps jc_parse_mission output). Both live in jc_mission: their only
# dependencies are mission_reader.hpp / mission_tokens.hpp (this library).
# mission_world_map.cpp is the mission -> world mapping seam (playability plan
# W1.2 + W1.4b): the derived cover-blo-instances rule over MissionDefinition
# and .blo payloads, the mission-scoped attach table and the sibling-.cgd
# fallback plan. It parses .blo payloads with jc_parse_blo, so jc_mission
# links jc_assets (which links jc_core/jc_archive; no cycle).
add_library(jc_mission STATIC
    src/mission/mission_reader.cpp
    src/mission/mission_csv.cpp
    src/mission/mission_runtime.cpp
    src/mission/world_command_consumer.cpp
    src/mission/token_coverage.cpp
    src/mission/mission_catalog.cpp
    src/mission/mission_world_map.cpp
    src/mission/sequencer.cpp
    src/mission/mission_flow.cpp
)
target_include_directories(jc_mission PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_mission PUBLIC jc_archive jc_assets)
jc_enable_warnings(jc_mission)

# Skinning / rig seam (M5, docs/implementation-plan.md section 6.6;
# docs/decoding-reference.md sections 3.3/2.2/3.1/3.2): the deterministic
# reconstruction of the humanoid rig (21-slot order, native parent links) and
# the §3.3 skinning formulas over the SKL/ANIM/RBMDL readers' typed data.
# Pure C++ headless lib — no Godot — so CTest runs it. Links jc_assets for
# the reader types (which pulls jc_core in through its own PUBLIC
# dependency; jc_core is linked directly because this library uses
# JCResult/JCError and JCProvenance itself).
add_library(jc_skinning STATIC
    src/runtime/skinning.cpp
)
target_include_directories(jc_skinning PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_skinning PUBLIC jc_core jc_assets)
jc_enable_warnings(jc_skinning)

# Entity registry + actor factory + spawn realizer (docs/implementation-plan.md
# sections 6.4, 6.3 and 9.2; docs/next-steps.md step 1): the spawn-path spine —
# stable spawn indices, generation-tagged ActorHandles, tombstones, slot reuse
# and the spawn-WorldCommand seam, plus the spawn realization seam that turns a
# spawn effect into a resolved prototype/mesh + registered actor. Pure C++
# headless lib, no Godot/Jolt: visuals and physics attach later through the
# integration seam documented on jc_create_actor_record. Links jc_mission for
# WorldCommand/WorldCommandKind (mission_tokens.hpp), MissionDefinition and
# JCSpawnEffect (world_command_consumer.hpp); jc_assets for the prototype/LOD/
# RBMDL readers the realizer composes (same pattern as jc_skinning); jc_core
# directly for JCResult/JCError; jc_archive directly for the opt-in
# JCArchiveAssetResolver (jc_mission pulls jc_archive in through its own PUBLIC
# dependency, but this library names it). The spawn sink (docs/next-steps.md
# step 2, src/runtime/spawn_sink.cpp) wires the WorldCommand consumer's
# on_spawn sink to the realizer and collects the spawn results/skips; it
# lives here (not in jc_mission) because jc_runtime already depends on
# jc_mission and the reverse edge would be a cycle.
# The AudioDirector (docs/next-steps.md step 6, M7;
# src/runtime/audio_director.cpp) is the centralized pure-C++ mixer/director:
# sound resolution through a provider seam (synthetic injection or the M7
# audio bank reader in jc_assets), bounded priority voice allocation, bus /
# 3D-2D routing as data, fixed-tick completion events that feed the mission
# clock as mission input, and the radio cue chain (trigger -> A -> N ticks ->
# B). It lives here (a simulation seam like the spawn sink; plan section 8.1)
# and needs no new dependency edge: jc_runtime already links jc_mission
# (MissionToken completion contract + kMissionTicksPerSecond), jc_assets
# (SabBank/SobFile provider adapter) and jc_core (JCResult/JCError).
# The HUD + minimap seam (docs/next-steps.md step 5, HUD + MINIMAP M7;
# docs/decoding-reference.md sections 6.1-6.6; src/runtime/hud_layout.cpp) is
# the deterministic pure-C++ HUD geometry: the decoded normalized rect layout
# transform, the decoded minimap zoom curve, marker projection with the
# decoded clamp/skip policy, the compass/altitude geometry and the canonical
# HUD state hash. It lives here (a simulation seam like the chunk streamer;
# layout/zoom math is per-frame runtime logic, not asset decoding) and needs
# no new dependency edge: it uses only jc_core (JCResult/JCError), which
# jc_runtime already links.
# The world-command realizer (docs/next-steps.md step 2, WORLD COMMAND
# CONSUMER -> REAL SIDE EFFECTS, the REMAINING sinks;
# src/runtime/world_command_realizer.cpp) wires the consumer's on_audio /
# on_music / on_hud / on_teleport / on_checkpoint / on_movie /
# on_invulnerability / on_enable_actor sinks to their realizers: the
# AudioDirector (bank-slot audio routing + completion tokens as mission
# input), the transient HUD/status runtime flags (restore =
# visible/vulnerable/sighted) and deterministic teleport/checkpoint/movie/
# enable_actor request records. It lives here (same placement rationale as
# the spawn sink: it composes jc_mission effect types with the jc_runtime
# AudioDirector, so jc_runtime already links everything it needs) and the
# spawn sink stays separate (a different collaborator set).
# The save system (docs/next-steps.md step 11, SAVES + CHECKPOINTS M12;
# src/runtime/save_system.cpp) is the deterministic, engine-independent
# capture/serialize/validate/restore seam for the versioned native save/
# checkpoint format: a small little-endian header + bounded record sections +
# payload hash, validation-first rejects (named reasons, never partial
# apply), appended + independently versioned checkpoint schemas and a
# DEFAULT-OFF restore gate. It lives here (same placement rationale as the
# spawn sink: a runtime service seam) and needs nothing beyond jc_core
# (JCResult/JCError), which jc_runtime already links.
# The diagnostics registry (docs/next-steps.md step 14, M15;
# src/runtime/diagnostics.cpp) is the deterministic instrumentation counter
# set (archive bytes/cache hits/jobs, meshes/instances, physics, audio,
# movie drops, mission tick/hash, checkpoint bytes, caller-fed frame-time
# fields) with a canonical report + state hash. It instruments the runtime
# seams, so it lives here; it measures nothing itself (no wall clock) and
# needs nothing beyond jc_core. Wiring it into every real seam is a follow-up.
# The checkpoint service (docs/next-steps.md step 11, SAVES + CHECKPOINTS M12;
# src/runtime/checkpoint_service.cpp) is the deterministic, engine-independent
# fixed-step checkpoint servicing seam: it consumes checkpoint requests (an
# injected {id, tick, kind} list — the step-2 realizer records
# JCCheckpointEffect = {tick, sequence} without a kind/id, so bridging is a
# later integration), services them at fixed-step boundaries (immediate at
# its request tick, delayed at request tick + the labelled policy delay knob),
# captures the current record set through the save system into in-memory
# blobs and restores them through the DEFAULT-OFF restore gate. It lives here
# (same placement rationale as the save system: a runtime service seam) and
# needs nothing beyond jc_core and jc_runtime's own save system.
add_library(jc_runtime STATIC
    src/runtime/entity_registry.cpp
    # W6.3: the damageable core (health/armour, damage sources, invulnerability,
    # death state, destroyed `.lod` swap record) carried by ActorRecord and the
    # session's player state.
    src/runtime/damageable.cpp
    src/runtime/actor_factory.cpp
    src/runtime/spawn_realizer.cpp
    src/runtime/spawn_sink.cpp
    src/runtime/save_system.cpp
    src/runtime/checkpoint_service.cpp
    src/runtime/audio_director.cpp
    src/runtime/chunk_streamer.cpp
    src/runtime/hud_layout.cpp
    src/runtime/hud_plan.cpp
    src/runtime/minimap_plan.cpp
    # C5 minimap.tile_bake: the world-data bake over the decoded grid
    # (heightfield/roads/water/instances -> 512-texel RGBA + canonical hash).
    src/runtime/minimap_bake.cpp
    # W11.2/W11.5: the front-end data/action plan (frontend_pc.bl + frontend.csv
    # join, page graph, navigator) consumed by the Godot menu layer.
    src/runtime/frontend_plan.cpp
    src/runtime/world_command_realizer.cpp
    src/runtime/diagnostics.cpp
    # W6.5/W6.6: persistent projectiles + explosive placement + material
    # impact mapping, and the ragdoll-death runtime wiring (pure pose state,
    # warm-state checkpoint capture). Both live beside the combat/damageable
    # seams; the ragdoll module borrows the W4 model tables (jc_ragdoll).
    src/runtime/projectiles.cpp
    src/runtime/ragdoll_death.cpp
    # W7.1/W7.2: vehicle seat/mount table decode + seat/occupant/aim math.
    src/runtime/vehicle_seat.cpp
)
target_include_directories(jc_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# Step 4 remainder: the save system carries the versioned ragdoll warm-state
# record (the blob layout constant of src/physics/ragdoll.hpp), so the runtime
# links the pure ragdoll model lib (jc_ragdoll stays Jolt-free).
target_link_libraries(jc_runtime PUBLIC jc_core jc_mission jc_assets jc_archive jc_ragdoll)
jc_enable_warnings(jc_runtime)

# Physics: the M8 tagged PFX graph reader (docs/implementation-plan.md section
# 3.2 physics/pfx_reader, sections 3.4/10 and milestone M8;
# docs/decoding-reference.md section 7.1). Pure and engine-independent like
# jc_core: `.pfx`/`.pfs` byte payloads parse into typed object graphs with raw
# payload spans; member interpretation (sections 7.2-7.6) is deferred to later
# steps, so this library only needs jc_core (errors + provenance).
add_library(jc_physics STATIC
    src/physics/pfx_reader.cpp
)
target_include_directories(jc_physics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_physics PUBLIC jc_core)
jc_enable_warnings(jc_physics)

# Step 8 part 2 (docs/next-steps.md): the NATIVE RPM/clutch engine model —
# the deterministic engine step from the authored `.pfx` powertrain curves
# (docs/decoding-reference.md section 7.12 formula chain, section 7.4 member
# offsets; ported from the original project's native model per docs/handoff.md
# decision D2). Pure C++ headless lib: no Godot, no Jolt, no clock — identical
# inputs produce bit-identical engine state and canonical hash. The `.pfx`
# curve decoder consumes the raw payload spans of src/physics/pfx_reader.hpp
# (jc_physics) without linking it (spans only; class-name selection stays
# with the caller). jc_core supplies JCResult/JCError.
add_library(jc_vehicle_engine STATIC
    src/physics/vehicle_engine.cpp
)
target_include_directories(jc_vehicle_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_vehicle_engine PUBLIC jc_core)
jc_enable_warnings(jc_vehicle_engine)

# --- Pinned JoltPhysics (M8 physics foundation, stage 1) ---------------------
# docs/implementation-plan.md section 7.1 (option B: a dedicated JCPhysicsWorld
# using a pinned Jolt library directly), sections 7.3/7.9 (stable solver
# ordering) and docs/decoding-reference.md sections 7.7/7.9. Pinned to the
# exact v5.7.0 tag commit — never a floating branch or tag. The
# stable-ordering patch is vendored under cmake/ as a byte-identical copy of
# the patch verified in the jcause-rework tree (sha256
# e792004618bf281d5b5828611ce3aae2193213901758ea6fab7601fc0bf0de4e); the
# read-only sibling path is not usable in CI, so the copy is vendored and
# applied at configure time below (idempotent; see the apply step). The
# patch also carries the default-off M36 capped-clutch additions; they are
# inert until the vehicle increments. Jolt builds as a static library, with
# its own warnings-as-errors policy disabled (that flag policy is not ours),
# LTO off (reproducible, deterministic builds) and no install rules.
set(JC_JOLT_COMMIT "cf16769bb0ede9c45d57d06068ff0689e9702f5c" CACHE STRING
    "Exact JoltPhysics commit (tag v5.7.0)")
set(JC_JOLT_PATCH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/jolt-v5.7.0-stable-ordering.patch")
if(NOT EXISTS "${JC_JOLT_PATCH}")
    message(FATAL_ERROR
        "jc_physics_world: stable-ordering patch not found at '${JC_JOLT_PATCH}'")
endif()
find_package(Git REQUIRED)

# Jolt build options, set before MakeAvailable: static lib, no
# warnings-as-errors (Jolt's flag policy is not ours), no LTO, no install.
# Renderer backends off: stage 1 is physics-only, and the shader backends
# would drag dxc/spirv-cross/Metal toolchains into every build for code we
# never link (same proven set as the jcause-rework tree).
set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    JoltPhysics
    GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
    GIT_TAG ${JC_JOLT_COMMIT}
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR Build
)
FetchContent_MakeAvailable(JoltPhysics)
message(STATUS
    "jc_physics_world: JoltPhysics v5.7.0 (${JC_JOLT_COMMIT}) + stable-ordering patch")

# Apply the stable-ordering patch at configure time (docs/
# implementation-plan.md section 7.3: "the patch applied and verified at
# configure time"). Deliberately NOT a FetchContent PATCH_COMMAND: CMake
# re-runs populate steps across reconfigures (stamp invalidation) and
# `git apply` fails on an already-patched tree, which would wedge every
# reconfigure. This is the idempotent reverse-check-then-apply pattern
# proven in the jcause-rework tree: an already-patched tree is detected
# (reverse-check succeeds) and skipped; a pristine tree gets the patch.
execute_process(
    COMMAND ${GIT_EXECUTABLE} -C "${joltphysics_SOURCE_DIR}"
            apply --reverse --check "${JC_JOLT_PATCH}"
    RESULT_VARIABLE JC_JOLT_PATCH_REVERSE_RC
    OUTPUT_QUIET ERROR_QUIET)
if(NOT JC_JOLT_PATCH_REVERSE_RC EQUAL 0)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} -C "${joltphysics_SOURCE_DIR}"
                apply --whitespace=nowarn "${JC_JOLT_PATCH}"
        RESULT_VARIABLE JC_JOLT_PATCH_RC
        OUTPUT_VARIABLE JC_JOLT_PATCH_OUT
        ERROR_VARIABLE JC_JOLT_PATCH_ERR)
    if(NOT JC_JOLT_PATCH_RC EQUAL 0)
        message(FATAL_ERROR
            "jc_physics_world: failed to apply the Jolt stable-ordering patch "
            "to '${joltphysics_SOURCE_DIR}':\n"
            "${JC_JOLT_PATCH_OUT}${JC_JOLT_PATCH_ERR}\n"
            "The checkout must be at ${JC_JOLT_COMMIT} or already patched. "
            "Reset it (git -C '${joltphysics_SOURCE_DIR}' checkout -- .) or "
            "delete the FetchContent download and reconfigure.")
    endif()
    message(STATUS "jc_physics_world: applied Jolt stable-ordering patch")
endif()

# Verify the patch landed at configure time (docs/implementation-plan.md
# section 7.3: "the patch applied and verified at configure time"). The
# marker is the contact-pair comparator the patch adds to
# ContactConstraintManager.cpp. FetchContent exposes the populated root as
# the lowercase <name>_SOURCE_DIR variable.
file(READ "${joltphysics_SOURCE_DIR}/Jolt/Physics/Constraints/ContactConstraintManager.cpp"
     JC_JOLT_PATCH_MARKER LIMIT 262144)
if(NOT JC_JOLT_PATCH_MARKER MATCHES "sJC2026PairLess")
    message(FATAL_ERROR
        "jc_physics_world: Jolt stable-ordering patch verification failed in "
        "'${joltphysics_SOURCE_DIR}'. The checkout must be at ${JC_JOLT_COMMIT} "
        "or already patched; delete the FetchContent download and reconfigure.")
endif()

# Physics world foundation (M8 stage 1): the minimal deterministic
# JCPhysicsWorld over the pinned, patched Jolt (see above). Pure C++ headless
# lib — no Godot — so CTest runs it (docs/implementation-plan.md sections
# 7.1/7.9, 10). jc_core supplies JCResult/JCError; Jolt is linked PUBLIC so
# later increments keep working, but the public header carries no Jolt types.
add_library(jc_physics_world STATIC
    src/physics/jc_physics_world.cpp
)
target_include_directories(jc_physics_world PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# Step 8 part 2: the Jolt VehicleConstraint backend carries the native RPM/
# clutch engine state (JCVehicleEngineState) and the engine-model helpers
# (net torque / clutch stand-in) in JCPhysicsWorld, so the world links the
# pure engine model (jc_vehicle_engine, which stays Jolt-free). Step 4
# remainder: the ragdoll piece links the pure ragdoll model + versioned warm
# state (jc_ragdoll) and stamps the decoded ragdoll stable ordinals through
# the pure ordinal policy (jc_stable_order).
target_link_libraries(jc_physics_world PUBLIC jc_core jc_vehicle_engine jc_ragdoll jc_stable_order Jolt)
jc_enable_warnings(jc_physics_world)

# Step 4 (docs/next-steps.md): the stable body-ordering policy — the pure
# ordinal layer of docs/implementation-plan.md section 7.3 and
# docs/decoding-reference.md section 7.9 (terrain/static/player/agent/
# vehicle/prop/ragdoll/joint stable ranges, effective-ordinal rule, pair
# orientation and captured-pair keys, post-restore append allocator). Pure
# C++ headless lib: no Jolt, no Godot, no clock — the same inputs always
# produce the same ordinals, so the ordering is permutation-stable by
# construction. jc_core supplies JCResult/JCError.
add_library(jc_stable_order STATIC
    src/physics/stable_order.cpp
)
target_include_directories(jc_stable_order PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_stable_order PUBLIC jc_core)
jc_enable_warnings(jc_stable_order)

# Step 4 remainder (docs/next-steps.md "Physics simulation integration"): the
# ragdoll piece — the 11-part/10-joint native model tables (labelled masses/
# damping, docs/decoding-reference.md section 7.11), the pure group-filter
# decision policy and the SEPARATE VERSIONED warm state (magic + version +
# payload hash + deterministic little-endian serialization + canonical hash;
# never Jolt IDs/SaveState streams). Pure C++ headless lib: no Jolt, no
# Godot, no clock — identical inputs produce bit-identical blobs and hashes.
# The Jolt wiring (add_ragdoll / capture / restore) lives in jc_physics_world,
# which links this lib for the model + warm-state types. jc_core supplies
# JCResult/JCError.
add_library(jc_ragdoll STATIC
    src/physics/ragdoll.cpp
)
target_include_directories(jc_ragdoll PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_ragdoll PUBLIC jc_core)
jc_enable_warnings(jc_ragdoll)

# Step 4 (docs/next-steps.md): terrain heightfield collision — the pure data
# layer (docs/handoff.md decision D1: the runtime collision heightfield is
# BYTE, docs/decoding-reference.md sections 5.1/7.7). Analytic heights ->
# 2x resample to 32 m nodes -> byte quantization -> section 1007 placement
# (terrain.origin - scene_origin, terrain origin from the data). Pure C++
# headless lib: no Jolt, no Godot, no clock — identical terrain data always
# produces the bit-identical byte grid, samples and offset. The Jolt body
# itself is JCPhysicsWorld::add_terrain_heightfield (jc_physics_world).
# Links jc_assets for the decoded TerrainHeightfield + scale models (the
# jc_capsule_controller precedent).
add_library(jc_terrain_collision STATIC
    src/physics/terrain_collision.cpp
)
target_include_directories(jc_terrain_collision PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_terrain_collision PUBLIC jc_core jc_assets)
jc_enable_warnings(jc_terrain_collision)

# Step 8 (docs/next-steps.md): the NATIVE route planner — the deterministic
# 10 m A* vehicle route planner over the decoded heightfield and inflated
# static OBBs, with the decoded `.rds` road-graph preference and the retry
# tiers (docs/handoff.md decision D2: ported from the original project's
# native planner, jcause/remaster/src/viewer/route_planner.{hpp,cpp};
# docs/decoding-reference.md section 7.13). Pure C++ headless lib: no Godot,
# no Jolt, no clock — identical inputs produce the bit-identical route and
# canonical plan hash. NATIVE planner; never an original patrol graph. Lives
# in src/physics next to terrain_collision/capsule_controller (a
# collision-space planner over the same inputs); the later step-8 pieces
# (RPM/clutch model, VehicleConstraint backend, seats) consume its routes.
# Links jc_assets for the TerrainHeightfield + jc_terrain_sample_bilinear
# ground sampling and the RdsFile road graph.
add_library(jc_route_planner STATIC
    src/physics/route_planner.cpp
    # W7.5: the deterministic autopilot that follows a planned polyline
    # (waypoint seek, speed tiers, stuck/reverse retries, skip tiers and the
    # decoded recovery climb ladder).
    src/physics/route_follow.cpp
)
target_include_directories(jc_route_planner PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_route_planner PUBLIC jc_core jc_assets)
jc_enable_warnings(jc_route_planner)

# Step 9 (docs/next-steps.md): water, buoyancy, boats (M10) — the pure-C++
# math core: the exact guest sphere-cap buoyancy, the drag normal/tangent
# split, the damping tail, the boat engine/rudder and the decoded
# Boyancy -> boat -> tail -> integrate dispatch (docs/decoding-reference.md
# sections 7.15/7.16). Pure C++ headless lib: no Godot, no Jolt, no clock —
# every function is deterministic in its arguments. New lib (not jc_physics_
# world) so the math stays Jolt-free, mirroring jc_stable_order. jc_core
# supplies JCResult/JCError.
add_library(jc_buoyancy STATIC
    src/physics/buoyancy.cpp
    # W8.1: the floating-body integration seam over the decoded math core
    # (pure rigid state; Jolt application lives in jc_physics_world).
    src/physics/buoyancy_integration.cpp
)
target_include_directories(jc_buoyancy PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_buoyancy PUBLIC jc_core)
jc_enable_warnings(jc_buoyancy)

# Physics stage 2 (M8): the PFX rigid-body + basic-shape mapping bridge
# (docs/implementation-plan.md sections 7.2/7.3/10; docs/decoding-reference.md
# sections 7.2/7.3/7.7). Pure C++ headless lib — no Godot, no Jolt types in
# the public header — that turns parsed PfxGraphs into JCPhysicsWorld bodies:
# member decoders, the plan seam (COM/shape-offset rule, motion mapping,
# stable ordinals) and the world populator. Links the reader (jc_physics) and
# the world (jc_physics_world).
add_library(jc_pfx_mapping STATIC
    src/physics/pfx_shape_mapping.cpp
)
target_include_directories(jc_pfx_mapping PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_pfx_mapping PUBLIC jc_physics jc_physics_world)
jc_enable_warnings(jc_pfx_mapping)

# Capsule controller (M8 stage 3): the deterministic kinematic capsule
# controller for player/agents (docs/implementation-plan.md sections 6.5/7.2
# and milestone M8; docs/decoding-reference.md section 7.10). Pure C++
# headless lib — no Godot, no Jolt — so CTest runs it without the rigid-body
# world: terrain ground sampling goes through the jc_assets heightfield
# reader (jc_terrain_sample_bilinear) and static proxies are simple injected
# box/OBB descriptions. The Jolt MoveKinematic integration seam is documented
# in the public header for a later increment.
add_library(jc_capsule_controller STATIC
    src/physics/capsule_controller.cpp
)
target_include_directories(jc_capsule_controller PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_capsule_controller PUBLIC jc_core jc_assets)
jc_enable_warnings(jc_capsule_controller)

# Player controller + fixed-tick game loop seam (docs/next-steps.md step 3;
# docs/implementation-plan.md sections 6.1/6.2/6.5). Pure C++ headless lib in
# src/runtime (simulation seam, not collision geometry): the JCInputFrame
# input bridge (plan section 6.2 — live and replay share the path), the
# JCPlayerController driving the section 7.10 capsule controller, the
# jc_third_person_camera_position native helper (reference section 7.14
# constants) and the JCSimulationStep twelve-phase step order with only
# phases 1/3/11 implemented and the rest documented no-op seams. Links the
# capsule controller (which pulls jc_core/jc_assets in through its own PUBLIC
# dependency); no Godot, no Jolt, no wall clock.
add_library(jc_player_controller STATIC
    src/runtime/player_controller.cpp
    # W3.3: the animation state machine (anim_state.hpp — sim-side JcAnimState
    # transition function + fixed-tick cursor). Lives HERE, not jc_runtime:
    # it consumes JCPlayerState/JCInputFrame and the decoded capsule constants
    # (jc_capsule_controller), and jc_runtime must stay physics-free.
    src/runtime/anim_state.cpp
    # W4.4: the freefall/parachute flight controller (parachute.hpp — port of
    # the jcause remaster N11.0 native controller). Same precedent as
    # anim_state: physics-consuming sim seam (JCCapsuleCollisionWorld terrain
    # sampling + capsule constants), jc_runtime stays physics-free.
    src/runtime/parachute.cpp
    # W4.5: the water locomotion controller (water_locomotion.hpp — wade/swim
    # state, capsule-as-sphere buoyancy/drag over the decoded buoyancy math,
    # horizontal speed limits). Same precedent: physics-consuming sim seam,
    # jc_runtime stays physics-free.
    src/runtime/water_locomotion.cpp
    # W6.2: player combat (combat.hpp) over the decoded weapon table: weapon
    # selection/switch, fire cooldown, magazine/reload, aim/zoom, deterministic
    # hitscan/pellet/projectile traces against a caller-built scene. Lives here
    # beside the input frame and player state it consumes.
    src/runtime/combat.cpp
)
target_include_directories(jc_player_controller PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# W4.5: the water controller reuses the DECODED buoyancy math (sphere cap,
# lift, drag split, integrate order — src/physics/buoyancy.cpp). jc_buoyancy
# is a pure headless lib (jc_core only, no Godot/Jolt), so linking it here
# keeps jc_player_controller physics-math-complete without new dependencies.
target_link_libraries(jc_player_controller PUBLIC jc_capsule_controller jc_buoyancy)
jc_enable_warnings(jc_player_controller)

# Game session shell (docs/playability-plan.md W0.1/W0.6/W0.7): the
# deterministic composition root — JCGameSession owns the service graph
# (MissionRuntime, EntityRegistry, JCSpawnRealizer + JCSpawnSink +
# JCWorldCommandConsumer/Realizer, JCPlayerController, JCCheckpointService,
# JCDiagnostics) and runs the plan's twelve-phase fixed tick; plus the W0.6
# flow state machine (pure transition/allowed-inputs functions) and the W0.7
# per-phase work-counter feeds. Pure C++ headless lib — no Godot, no wall
# clock. FIRST lib tying jc_runtime and jc_physics_world together (jc_runtime
# does NOT link physics): the physics world is attached by pointer and is
# optional (phase 7 is a labelled seam without it). Also hosts the W1.3
# terrain world loader (src/runtime/world_terrain.cpp): the pure plan builder
# over the decoded GlobalHeights heightfield (byte collision D1 + drawn patch
# request + rect->chunk enumeration + water level) and the session's
# attach_terrain. Links jc_core (JCResult/JCError), jc_mission (mission VM +
# command types + the W1.2 mission->world mapping report), jc_runtime (the
# runtime service spine), jc_player_controller (the input frame + player
# controller + capsule collision world), jc_physics_world and
# jc_terrain_collision (the step-4 byte collision heightfield the terrain
# plan builds). The just_godot dylib below links jc_game through the game
# bridge (W0.2); Jolt was already a direct dylib dependency via
# jc_physics_world (the physics bridge), so linking jc_game adds no new
# external symbols, and the exported-symbols list below stays confined to
# just_godot_library_init.
add_library(jc_game STATIC
    src/runtime/game_session.cpp
    src/runtime/world_terrain.cpp
    # W6.4: the agent AI runtime (behaviour interpreter over the decoded
    # .fsm/.bfsm graphs, the native agent brain and the deterministic stream).
    # Lives here because it composes jc_assets graphs, the W6.2 combat trace
    # and the session's registry.
    src/runtime/agent_ai.cpp
    # W8.3: the water contact presentation event extraction (pure; consumes
    # the W4.5 water read-out, the W6.5 projectile impacts and the W8.1
    # floating-body rows; the Godot driver maps the events to particles and
    # splash audio). Lives beside the session it feeds.
    src/runtime/water_fx.cpp
)
target_include_directories(jc_game PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(jc_game PUBLIC jc_core jc_mission jc_runtime jc_player_controller jc_physics_world jc_terrain_collision jc_fmv jc_route_planner jc_buoyancy)
jc_enable_warnings(jc_game)

# Thin GDExtension wrapper compiled against the pinned godot-cpp bindings.
# The mesh bridge (src/extension/mesh_bridge.cpp) turns parsed RBMDL into
# ArrayMesh resources, the terrain bridge (src/extension/terrain_bridge.cpp)
# turns a decoded GlobalHeights heightfield into the shared drawn/collision
# terrain patch mesh, the texture bridge
# (src/extension/texture_bridge.cpp) decodes DDS/BMP/TGA image bytes with
# jc_decode_image and resolves material texture slots, and the world assembler
# (src/extension/world_assembler.cpp) assembles the beach-frame scene graph
# from `.blo`/`.lod`/`.rbm` byte spans and the mission bridge
# (src/extension/mission_bridge.cpp) exposes the deterministic mission VM
# (jc_mission: jc_parse_mission + MissionRuntime) as the stateful JCMissionBridge,
# and the physics bridge (src/extension/physics_bridge.cpp) exposes the
# deterministic physics substrate (jc_physics_world + the decoded section 7.10
# capsule controller + jc_pfx_populate_world) as the stateful JCPhysicsBridge,
# and the character bridge (src/extension/character_bridge.cpp) turns SKL v1 /
# ANIM v2 bytes into Skeleton3D / Animation resources (jc_parse_skeleton +
# jc_parse_anim_clip); jc_assets supplies jc_parse_rbm, the skeleton and anim
# readers, the terrain heightfield reader and the texture decoder and pulls
# jc_core in through its own PUBLIC dependency; the actor bridge
# (src/extension/actor_bridge.cpp) spawns MeshInstance3D actor nodes from
# RBMDL bytes plus a transform through JCMeshBridge (mesh reuse, no second
# RBMDL parse); the spawn bridge (src/extension/spawn_bridge.cpp) turns
# JCSpawnResult/JCSpawnReport data (jc_runtime, docs/next-steps.md step 1)
# into actor nodes through JCActorBridge — the deferred Godot wiring named
# in src/runtime/spawn_realizer.hpp — and the game bridge
# (src/extension/game_bridge.cpp) wraps the deterministic JCGameSession
# (jc_game, docs/playability-plan.md W0.2/W0.4/W0.5) as the stateful
# JCGameBridge: boot/start_mission/step_input/snapshot/state_hash/menu_action
# plus the pure input-quantization and replay-frame seams, and the content
# service (src/extension/game_content.cpp) owns the W1.1 read-only archive
# content service: JCGameContent opens pc.tab + pc*.arc through ArchiveReader,
# serves name -> bytes lookups over the JCArchiveAssetResolver and pins the
# deterministic package cache key (jc_game links jc_archive/jc_assets through
# jc_runtime, so no new target dependency); the game bridge opens it at boot
# and attaches the resolver to the session. The target links
# jc_runtime (the runtime service spine: jc_core/jc_mission/jc_assets/
# jc_archive/jc_ragdoll) and jc_game (jc_core/jc_mission/jc_runtime/
# jc_player_controller/jc_physics_world — every one of those is already a
# direct dependency of this target through the physics/character/actor
# bridges, so linking jc_game adds no new external dependency and no link
# cycle). The exported-symbols list below stays confined to
# just_godot_library_init regardless.
add_library(just_godot SHARED
    src/extension/actor_bridge.cpp
    # W6.4: JCBehaviourGraph/JCNavGraph resources + AI resource conversion.
    src/extension/ai_bridge.cpp
    src/extension/character_bridge.cpp
    src/extension/game_bridge.cpp
    src/extension/game_content.cpp
    src/extension/frontend_art_bridge.cpp
    src/extension/hud_art_bridge.cpp
    src/extension/jc_extension.cpp
    src/extension/material_builder.cpp
    src/extension/material_plan.cpp
    src/extension/mesh_bridge.cpp
    src/extension/mission_bridge.cpp
    src/extension/physics_bridge.cpp
    src/extension/spawn_bridge.cpp
    src/extension/streaming_bridge.cpp
    src/extension/terrain_bridge.cpp
    src/extension/terrain_material_plan.cpp
    src/extension/texture_bridge.cpp
    # W2.4: the pure water render plan (geometry/texture/coverage pins + the
    # t3 record level-0 resolver; the Godot-side builder lives in
    # material_builder.cpp).
    src/extension/water_render_plan.cpp
    # W14.12 (C1): the pure water clipmap geometry plan (tile selection,
    # serpentine strips, canonical hashes; the Godot-side mesh/bridge wiring
    # lives in game_root.gd / game_bridge.cpp).
    src/extension/water_clipmap.cpp
    # W2.5: the pure shadow-mask plan (target/receiver rows/light basis/caster
    # policy/follow rule pins; the Godot-side builder lives in
    # material_builder.cpp).
    src/extension/shadow_mask_plan.cpp
    # W2.6: the pure vegetation placement plan (decoded tables/land-cover/
    # heightfield inputs, native scatter + card expansion; the Godot-side
    # layer lives in godot/scripts/vegetation_layer.gd).
    src/extension/vegetation_plan.cpp
    # W2.7: the pure particle plan (catalog + document join, atlas joins,
    # behaviour classification, procedural fallbacks, decal quads; the
    # Godot-side layer lives in godot/scripts/particle_layer.gd).
    src/extension/particle_plan.cpp
    src/extension/world_assembler.cpp
    src/extension/register_types.cpp
)
jc_enable_warnings(just_godot)
target_compile_definitions(just_godot PRIVATE
    JC_EXTENSION_VERSION="${PROJECT_VERSION}"
    JC_GODOT_CPP_COMMIT="${JC_GODOT_CPP_COMMIT}"
    JC_BUILD_TYPE="$<CONFIG>"
)
target_link_libraries(just_godot PRIVATE
    jc_assets
    jc_mission
    jc_runtime
    jc_game
    jc_physics_world
    jc_pfx_mapping
    jc_capsule_controller
    # W3.1: the character bridge computes skinned vertices and inverse binds
    # through jc_skinning (the sim/pure side); no other bridge touches it.
    jc_skinning
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)
# GDExtension symbol hygiene: export only the entry symbol. Godot 4.4 ships a
# built-in JoltPhysics whose JPH::* names (PhysicsSystem, JobSolveVelocity-
# Constraints, ...) collide with the pinned v5.7.0 this extension links
# statically; exporting the dylib's Jolt/godot-cpp internals would let the two
# versions interleave in the host process. An exported-symbols list confines
# the binary interface to just_godot_library_init (the entry named in
# godot/just_godot.gdextension); Godot reaches everything else through the
# initialization function pointers, so no other symbol needs to be visible.
#
# One list per platform, all mirroring the same entry point (W13.3):
#   macOS   -exported_symbols_list (generated below; Mach-O adds "_")
#   Linux   --version-script cmake/just_godot_exports.linux.map
#   Windows cmake/just_godot_exports.windows.def
# tools/check_exported_symbols.py (CTest "exported_symbols") verifies that the
# three lists agree with the entry symbol declared in the .gdextension.
if(APPLE)
    set(JC_GODOT_EXPORTED_SYMBOLS
        "${CMAKE_CURRENT_BINARY_DIR}/just_godot_exports.list")
    file(WRITE "${JC_GODOT_EXPORTED_SYMBOLS}" "_just_godot_library_init\n")
    target_link_options(just_godot PRIVATE
        "-Wl,-exported_symbols_list,${JC_GODOT_EXPORTED_SYMBOLS}")
elseif(WIN32)
    # MSVC/clang-cl consume a .def as a linker input; MinGW passes it to ld.
    if(MINGW)
        target_link_options(just_godot PRIVATE
            "-Wl,${CMAKE_CURRENT_SOURCE_DIR}/cmake/just_godot_exports.windows.def")
    else()
        target_sources(just_godot PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/just_godot_exports.windows.def")
    endif()
elseif(UNIX)
    target_link_options(just_godot PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/just_godot_exports.linux.map")
endif()

# Godot loads the binary from godot/bin/; the path is listed in
# godot/just_godot.gdextension. Binaries are build output and stay untracked.
set(JC_EXTENSION_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/godot/bin")
if(APPLE)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.macos")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/libjust_godot.macos.dylib")
elseif(WIN32)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.windows")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/just_godot.windows.dll")
elseif(UNIX)
    set(JC_EXTENSION_OUTPUT_NAME "just_godot.linux")
    set(JC_EXTENSION_ARTIFACT "${JC_EXTENSION_OUTPUT_DIR}/libjust_godot.linux.so")
else()
    message(FATAL_ERROR "Unsupported platform for GDExtension output")
endif()

set_target_properties(just_godot PROPERTIES
    OUTPUT_NAME "${JC_EXTENSION_OUTPUT_NAME}"
    LIBRARY_OUTPUT_DIRECTORY "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${JC_EXTENSION_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${JC_EXTENSION_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${JC_EXTENSION_OUTPUT_DIR}"
)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests/cpp)
    # W2.9: the frame-4230 gate tool's synthetic self-checks (stdlib-only
    # unittest; no GPU, no original assets). The real capture comparison
    # stays frontend/user-run. Optional: no failure when Python is absent.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(
            NAME frame4230_gate_python
            COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests/python -v
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
        # W13.3: the per-platform export lists must all mirror the entry point
        # declared in godot/just_godot.gdextension. On macOS the generated
        # Mach-O list is checked too; Linux/Windows read the tracked files.
        set(JC_EXPORTED_SYMBOLS_TEST_ARGS --root "${CMAKE_CURRENT_SOURCE_DIR}")
        if(APPLE)
            list(APPEND JC_EXPORTED_SYMBOLS_TEST_ARGS
                 --macos-list "${JC_GODOT_EXPORTED_SYMBOLS}")
        endif()
        add_test(
            NAME exported_symbols
            COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_exported_symbols.py"
                    ${JC_EXPORTED_SYMBOLS_TEST_ARGS}
        )
    endif()
endif()
