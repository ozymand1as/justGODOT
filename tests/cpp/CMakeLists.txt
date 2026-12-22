include(FetchContent)

# Catch2 supplies the C++ test harness; it is fetched only when tests are enabled.
set(CATCH_DEVELOPMENT_BUILD OFF CACHE BOOL "Disable Catch2 development targets" FORCE)
FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG ${JC_CATCH2_TAG}
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Catch2)

list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
include(Catch)

add_executable(jc_core_tests
    test_jc_error.cpp
    test_provenance.cpp
)
jc_enable_warnings(jc_core_tests)
target_link_libraries(jc_core_tests PRIVATE jc_core Catch2::Catch2WithMain)

catch_discover_tests(jc_core_tests)

# Archive layer tests: synthetic byte fixtures only; the full-corpus check is
# opt-in via JC_GAME_ROOT and skips itself when the variable is unset.
# test_package_cache.cpp covers the step-14 packaging cache-invalidation key
# and the generated-resources-only manifest structure model (synthetic bytes
# only; the real-archive key check is an opt-in TEST_CASE that skips itself
# when JC_GAME_ROOT is unset).
add_executable(jc_archive_tests
    test_pc_tab_reader.cpp
    test_sarc_reader.cpp
    test_archive_reader.cpp
    test_raw_property_reader.cpp
    test_package_cache.cpp
)
jc_enable_warnings(jc_archive_tests)
target_link_libraries(jc_archive_tests PRIVATE jc_archive Catch2::Catch2WithMain)

catch_discover_tests(jc_archive_tests)

# Mission reader tests: synthetic Raw Property bytes only; the A1M1 corpus
# check is an opt-in TEST_CASE in the same file that skips itself when
# JC_GAME_ROOT is unset. test_mission_csv.cpp covers the mission CSV text
# table (synthetic rows plus an opt-in A1M1 corpus check). test_mission_runtime.cpp
# covers the deterministic mission VM seam: synthetic in-memory MissionDefinitions
# plus one reader->VM integration case (CI-safe, no corpus). Links jc_mission
# (which pulls jc_archive/jc_core in through its own PUBLIC dependency) for the
# archive reads in the corpus cases.
# test_mission_support.cpp covers the M14 step-13 mission support seam: the
# token coverage audit (every token class handled or named-unhandled,
# deterministic canonical hash, zero unnamed unhandled) and the data-driven
# mission catalog (id -> decoded MissionDefinition, structured miss,
# catalog->mission->VM smoke). Synthetic definitions only; the A1M1 corpus
# case is an opt-in TEST_CASE that skips itself when JC_GAME_ROOT is unset.
# test_mission_catalog.cpp covers W12.1: the single shipped mission table
# (201 `.bl` entries: 21 story missions, 123 activities, 6 areas, 22
# briefings, 29 global tables), archive resolution with labelled misses, the
# deterministic resolution census and the unchanged W1.2 attach table;
# synthetic archive fixtures plus one opt-in corpus case (JC_GAME_ROOT) that
# resolves and parses every shipped mission.
# test_mission_world_map.cpp covers the mission -> world mapping seam
# (playability plan W1.2 + W1.4b): the derived cover-blo-instances rule,
# terrain rect, mission-scoped attach table and sibling-.cgd fallback over
# synthetic definitions and synthetic .blo bytes; the A1M1 mapping pin
# (st_sea_puertoprimobeach.blo, matched_positions=31, distance=1.276) is an
# opt-in corpus TEST_CASE that skips itself when JC_GAME_ROOT is unset.
# mission_acceptance_harness.cpp + test_mission_census.cpp cover W12.2: the
# per-mission acceptance route (authored token walk + scripted trigger
# positions + completion definition + unhandled census + command/state hashes),
# the W12.2 global engine-event rows (each class has its own test: routed,
# handled, no mission-VM state effect) and the opt-in full 201-mission census
# (catalog order, two runs per mission identical, aggregate pins).
# test_release_gate.cpp covers W13.5: the known-red allowlist
# (docs/known-gaps.txt, exact-set checked) and the opt-in two-run A1M1 gate that
# compares every canonical stage capture, command stream hash and final state.
# JC_SOURCE_ROOT lets the test read the checked allowlist from the source tree.
add_executable(jc_mission_tests
    test_mission_reader.cpp
    test_mission_csv.cpp
    test_mission_runtime.cpp
    test_mission_support.cpp
    test_mission_catalog.cpp
    test_mission_vm_handlers.cpp
    test_mission_world_map.cpp
    test_sequencer.cpp
    test_mission_flow.cpp
    mission_acceptance_harness.cpp
    test_mission_census.cpp
    test_release_gate.cpp
)
jc_enable_warnings(jc_mission_tests)
target_compile_definitions(jc_mission_tests PRIVATE JC_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(jc_mission_tests PRIVATE jc_mission Catch2::Catch2WithMain)

catch_discover_tests(jc_mission_tests)

# World command consumer tests (docs/implementation-plan.md sections 6.3/9.3):
# hand-built synthetic WorldCommands only — no corpus, no Godot, no wall
# clock, no randomness, no original assets. Covers typed classification of
# every known command kind, consumption-order preservation, the optional
# typed sink seam (recording sinks), verbatim unhandled retention for unknown
# kinds, batch-vs-single equivalence and the canonical state-hash
# determinism gates. Links jc_mission, which owns the consumer and
# mission_tokens.hpp (and pulls jc_archive/jc_core in through its own PUBLIC
# dependency).
add_executable(jc_world_command_consumer_tests
    test_world_command_consumer.cpp
)
jc_enable_warnings(jc_world_command_consumer_tests)
target_link_libraries(jc_world_command_consumer_tests PRIVATE jc_mission Catch2::Catch2WithMain)

catch_discover_tests(jc_world_command_consumer_tests)

# Texture decoder, RBMDL model reader, `.lod`/`.blo`/`.cgd` reader, GlobalHeights
# terrain heightfield, M7 audio bank (CSW2 `.sab` / CTF2 `.sob`) and `.ee`/`.epe`
# entity prototype tests: synthetic byte fixtures only. The full-corpus checks
# live in the same files as opt-in TEST_CASEs that skip themselves when
# JC_GAME_ROOT is unset, so they need jc_archive for the bounded archive reads.
add_executable(jc_assets_tests
    test_texture_decoder.cpp
    test_rbm_model_reader.cpp
    test_lod_reader.cpp
    test_blo_reader.cpp
    test_terrain_reader.cpp
    test_terrain_chunk_reader.cpp
    test_skeleton_reader.cpp
    test_anim_reader.cpp
    test_audio_bank_reader.cpp
    test_rds_reader.cpp
    test_prototype_reader.cpp
    test_weapon_reader.cpp
    # W6.4: AI content decoders (authored .fsm, cooked .bfsm + alignment, .spg).
    test_fsm_reader.cpp
    test_ai_graph_reader.cpp
)
jc_enable_warnings(jc_assets_tests)
target_link_libraries(jc_assets_tests PRIVATE jc_assets jc_archive Catch2::Catch2WithMain)

catch_discover_tests(jc_assets_tests)

# FMV manifest + mission-clock timing tests (M11, docs/next-steps.md step
# 10): synthetic manifest data only — no FFmpeg run, no original assets, no
# wall clock. The M01Outro conversion check is an opt-in TEST_CASE in the
# same file that runs tools/convert_fmv.py and skips itself when
# JC_GAME_ROOT (or python3/ffmpeg/ffprobe) is unavailable. JC_SOURCE_ROOT
# points the corpus case at the repository root for the driver script.
add_executable(jc_fmv_tests
    test_fmv_manifest.cpp
)
jc_enable_warnings(jc_fmv_tests)
target_compile_definitions(jc_fmv_tests PRIVATE JC_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(jc_fmv_tests PRIVATE jc_fmv Catch2::Catch2WithMain)

catch_discover_tests(jc_fmv_tests)

# PFX graph reader tests: synthetic byte fixtures only; the full-corpus check
# is an opt-in TEST_CASE in the same file that skips itself when JC_GAME_ROOT
# is unset. The corpus case enumerates the shipped SARC containers through
# jc_archive, so the target links it alongside jc_physics.
add_executable(jc_physics_tests
    test_pfx_reader.cpp
)
jc_enable_warnings(jc_physics_tests)
target_link_libraries(jc_physics_tests PRIVATE jc_physics jc_archive Catch2::Catch2WithMain)

catch_discover_tests(jc_physics_tests)

# Physics world determinism tests (M8 stage 1): headless bit-exact gates over
# the pinned, patched JoltPhysics v5.7.0 (docs/implementation-plan.md sections
# 7.9/9.3, docs/decoding-reference.md section 7.9). Synthetic scenes only: a
# static ground box, a dynamic box and a dynamic sphere under the documented
# fixed gravity (-22 m/s^2) and fixed dt (1/120 s); no corpus, no Godot.
# Step 4 (docs/next-steps.md) adds two files to this target:
# test_stable_order.cpp (the pure ordinal policy of decoding-reference
# section 7.9 plus a world-level permutation gate) and test_water_proxy.cpp
# (the water-proxy body: logical-world membership, Jolt collision
# exclusion, bit-exact against a water-free world).
add_executable(jc_physics_world_tests
    test_physics_world.cpp
    test_stable_order.cpp
    test_water_proxy.cpp
)
jc_enable_warnings(jc_physics_world_tests)
target_link_libraries(jc_physics_world_tests PRIVATE
    jc_physics_world
    jc_stable_order
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_physics_world_tests)

# Step 4 terrain heightfield collision tests (docs/next-steps.md step 4;
# docs/handoff.md decision D1 byte resolution; docs/decoding-reference.md
# sections 5.1/7.7/1007): the pure byte/resample/placement layer plus the
# Jolt heightfield body (capsule rest, no tunnelling, bit-exact recreation
# and creation order, scene_origin offset, water-proxy exclusion).
# Synthetic height data only; the shipped-payload gate in the same file is
# an opt-in TEST_CASE that skips itself when JC_GAME_ROOT is unset (it
# reads GlobalHeights.raw through the archive reader, so the target links
# jc_archive alongside the collision layer and the world).
add_executable(jc_terrain_collision_tests
    test_terrain_collision.cpp
)
jc_enable_warnings(jc_terrain_collision_tests)
target_link_libraries(jc_terrain_collision_tests PRIVATE
    jc_terrain_collision
    jc_physics_world
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_terrain_collision_tests)

# Step 8 native route planner tests (docs/next-steps.md step 8;
# docs/handoff.md decision D2): synthetic heightfield/OBB/road fixtures only
# — no original assets for the core gates. Covers the direct/detour plans,
# the goal-disc endpoint search, the retry tiers (zero-inflation half-cell,
# nearest reachable closed cell), the road-graph preference/bias/fallback,
# structured no-route and invalid-input contracts, and plan-hash
# determinism. The A1M1 road-route gate in the same file is an opt-in
# TEST_CASE that skips itself when JC_GAME_ROOT is unset (it reads
# a1m1_mission.rds through the archive reader, so the target links
# jc_archive alongside the planner).
add_executable(jc_route_planner_tests
    test_route_planner.cpp
)
jc_enable_warnings(jc_route_planner_tests)
target_link_libraries(jc_route_planner_tests PRIVATE
    jc_route_planner
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_route_planner_tests)

# Step 8 part 2 vehicle tests (docs/next-steps.md step 8; docs/decoding-
# reference.md sections 7.4/7.12): synthetic `.pfx` payload bytes and synthetic
# scenes only — no original assets, no Godot, no wall clock. Covers the native
# RPM/clutch engine model (determinism + bit-exact state/hash, f_r <= 0.95
# clamp, T_net = peak*f_t*(1-f_r), reverse gear -1 on negative throttle, one
# shift per step, RPM clamps, the labelled clutch stand-in max(derived, 100))
# and the Jolt VehicleConstraint backend (chassis rest on the static ground,
# four-wheel grounding, native axle-force drive, steering-sign negation,
# nonzero-input wake, clutch stand-in readback, bit-exact recreation). The
# target links jc_physics_world (which pulls the pinned Jolt library in
# through its own PUBLIC dependency) alongside the pure engine model.
add_executable(jc_vehicle_engine_tests
    test_vehicle_engine.cpp
)
jc_enable_warnings(jc_vehicle_engine_tests)
target_link_libraries(jc_vehicle_engine_tests PRIVATE
    jc_vehicle_engine
    jc_physics_world
    jc_stable_order
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_vehicle_engine_tests)

# Step 4 remainder ragdoll tests (docs/next-steps.md step 4 "Ragdolls";
# docs/decoding-reference.md sections 7.9/7.11): the 11-part/10-joint model,
# the GroupFilterTable self-collision exclusion, inter-ragdoll contacts +
# permutation bit-exactness, the versioned warm state (capture/mutate/
# restore == uninterrupted continuation, no Jolt ids/SaveState, named
# corruption rejections) and the save/checkpoint record path. Synthetic
# scenes only — no corpus (the shipped assets have no ragdoll constraint
# set), no Godot, no wall clock. Links the pure ragdoll model + warm state
# (jc_ragdoll), the world (jc_physics_world, which pulls the pinned Jolt in
# through its own PUBLIC dependency), the ordinal policy (jc_stable_order)
# and the runtime save/checkpoint seams (jc_runtime).
add_executable(jc_ragdoll_tests
    test_ragdoll.cpp
)
jc_enable_warnings(jc_ragdoll_tests)
target_link_libraries(jc_ragdoll_tests PRIVATE
    jc_ragdoll
    jc_physics_world
    jc_stable_order
    jc_runtime
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_ragdoll_tests)

# Buoyancy math tests (step 9, docs/next-steps.md; M10): synthetic
# sphere/params/byte payloads only — no corpus, no Godot, no Jolt, no wall
# clock. Covers the exact guest sphere-cap formula, lift, the drag
# normal/tangent split + epsilon skip, the plane gate, the Sigma V
# accumulator, the pfxBoyancy byte decode, the damping tail, the boat
# thrust/displacement gate, the rudder speed/upright gates + curve table,
# the SeaVehicle tail, the dispatch order and the canonical-hash
# determinism gate.
add_executable(jc_buoyancy_tests
    test_buoyancy.cpp
)
jc_enable_warnings(jc_buoyancy_tests)
target_link_libraries(jc_buoyancy_tests PRIVATE jc_buoyancy Catch2::Catch2WithMain)

catch_discover_tests(jc_buoyancy_tests)

# W8.1 buoyancy integration tests (docs/playability-plan.md W8.1): the
# floating-body seam over the decoded math core (plane gate, drag split,
# damping tail, integrate order, equilibrium, two-run hash determinism,
# checkpoint round-trip, boat thrust/rudder, non-finite rejection) plus the
# Jolt sea chassis (gravity factor 9.82/22, COM offset, verbatim tensor).
# Synthetic bodies only; links the pure buoyancy lib, the Jolt world and the
# runtime save-record seam.
add_executable(jc_buoyancy_integration_tests
    test_buoyancy_integration.cpp
)
jc_enable_warnings(jc_buoyancy_integration_tests)
target_link_libraries(jc_buoyancy_integration_tests PRIVATE
    jc_buoyancy
    jc_physics_world
    jc_runtime
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_buoyancy_integration_tests)

# Physics stage 2 mapping tests (M8): synthetic PFX byte graphs covering the
# hkRigidBody member decode, the basic shape decodes, the structured
# rejection paths, the COM/shape-offset rule and deterministic world building
# from a graph (docs/implementation-plan.md sections 7.2/7.3/10;
# docs/decoding-reference.md sections 7.2/7.3/7.7). Plus one opt-in corpus
# gate in the same file that skips itself when JC_GAME_ROOT is unset; the
# corpus case enumerates the shipped SARC containers through jc_archive, so
# the target links it alongside the mapping library.
add_executable(jc_pfx_mapping_tests
    test_pfx_shape_mapping.cpp
)
jc_enable_warnings(jc_pfx_mapping_tests)
target_link_libraries(jc_pfx_mapping_tests PRIVATE
    jc_pfx_mapping
    jc_physics_world
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_pfx_mapping_tests)

# Capsule controller tests (M8 stage 3): headless deterministic gates over
# the kinematic capsule controller (docs/implementation-plan.md sections
# 6.5/7.2/10, milestone M8; docs/decoding-reference.md section 7.10).
# Synthetic scenes only: a synthetic GlobalHeights heightfield built in
# memory plus injected static boxes — no corpus, no Godot, no Jolt.
add_executable(jc_capsule_controller_tests
    test_capsule_controller.cpp
)
jc_enable_warnings(jc_capsule_controller_tests)
target_link_libraries(jc_capsule_controller_tests PRIVATE
    jc_capsule_controller
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_capsule_controller_tests)

# Player controller + fixed-tick game loop tests (docs/next-steps.md step 3;
# docs/implementation-plan.md sections 6.1/6.2/6.5): synthetic static collision
# worlds only — no corpus, no Godot, no Jolt, no wall clock, no randomness.
# Covers the JCInputFrame quantized bridge, walk/run distance and groundedness,
# the jump ballistic arc, step-up over a low box, wall block stop-and-slide,
# determinism (identical inputs -> identical tick + state + state_hash;
# perturbed input -> different hash), non-finite state rejection, the fixed
# tick clock and the documented camera constants.
add_executable(jc_player_controller_tests
    test_player_controller.cpp
    # W3.3: the animation state machine + fixed-tick cursor (transition
    # table, cursor determinism, hash separation). The opt-in corpus drive
    # over the W3.2-verified skinned pair lives in jc_character_bridge_tests
    # (it needs jc_character_seek).
    test_anim_state.cpp
)
jc_enable_warnings(jc_player_controller_tests)
target_link_libraries(jc_player_controller_tests PRIVATE
    jc_player_controller
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_player_controller_tests)

# Entity registry + actor factory tests (docs/implementation-plan.md sections
# 6.4/6.3/9.2): synthetic spawn WorldCommands and checkpoint snapshots only —
# no corpus, no Godot, no Jolt, no wall clock, no randomness. Covers stable
# spawn indices, generation-tagged stale-handle rejection, tombstones, slot
# reuse without duplication, the spawn-command seam, checkpoint reconciliation
# and the canonical state-hash determinism gates.
# test_diagnostics.cpp covers the step-14 instrumentation registry: the
# fixed-order counter set, deterministic report + state hash, reset/snapshot
# and the caller-fed frame-time fields (synthetic increments only; no wall
# clock, no corpus, no Godot). Wiring the registry into the real seams is a
# follow-up, so these tests feed it synthetically.
add_executable(jc_runtime_tests
    test_entity_registry.cpp
    test_diagnostics.cpp
)
jc_enable_warnings(jc_runtime_tests)
target_link_libraries(jc_runtime_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_runtime_tests)

# Chunk streaming tests (docs/next-steps.md step 7, WORLD/CHUNK STREAMING M4):
# the deterministic pure-C++ streaming seam (src/runtime/chunk_streamer.hpp).
# Synthetic JcChunkLoader bytes only — no corpus, no Godot, no threads, no
# wall clock, no randomness, no original assets. Covers the chunk state
# machine progression within the per-tick budgets, selection (player cell +
# focus cells), LRU eviction with pinned-mission protection, hysteresis at
# cell boundaries, budget caps, and the canonical state-hash determinism
# gates.
add_executable(jc_chunk_streamer_tests
    test_chunk_streamer.cpp
)
jc_enable_warnings(jc_chunk_streamer_tests)
target_link_libraries(jc_chunk_streamer_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_chunk_streamer_tests)

# W1.5 chunk-streaming WIRING tests (docs/playability-plan.md W1.5): the
# scene-side streaming layer over the pure orchestrator — the session's
# mission focus cells (deterministic + deduplicated), the observer event log
# (causal attach-before-detach order, cell-major attach order), the per-tick
# budget caps with a draining backlog, the eviction rule (leaving the radius
# evicts; pinned chunks never evict — the streamer's actual protection), the
# run determinism gate (identical sequences -> identical observer logs +
# state hashes), and the pure adapter seams (the metre -> cell mapping, the
# cell -> terrain-chunk lookup, the DXT1 span decoder, the LOD band policy,
# the instance-batch partition/grouping plan, the production config and the
# archive loader's labelled error paths). Synthetic in-memory sessions,
# synthetic chunk loaders and synthetic pc.tab/pc*.arc fixtures only — no
# Godot runtime calls, no wall clock, no randomness, no original assets. The
# A1M1 terrain-chunk corpus pin is an opt-in TEST_CASE that skips itself when
# JC_GAME_ROOT is unset. The Godot-facing JCStreamingBridge (node building,
# drain, stats) is covered by the extension smoke test and
# godot/tests/test_streaming.gd. Compiles the streaming translation unit (the
# mission-assembly test pattern) and links godot-cpp.
add_executable(jc_streaming_wiring_tests
    test_streaming_wiring.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/streaming_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/world_assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/texture_bridge.cpp
    # W2.1: world_assembler's texture path feeds JCMaterialBuilder, which
    # reads the pure material plan table (the test targets link
    # -undefined,dynamic_lookup, so a missing TU would segfault at run time).
    ${CMAKE_SOURCE_DIR}/src/extension/material_builder.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
    # W2.2: the terrain render plan anchors jc_terrain_detail_level0 + the
    # terrain table/sun seam (a missing TU would segfault at run time).
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_material_plan.cpp
)
jc_enable_warnings(jc_streaming_wiring_tests)
target_link_libraries(jc_streaming_wiring_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_streaming_wiring_tests)

# Spawn realization tests (docs/next-steps.md step 1): synthetic
# MissionDefinitions + synthetic `.epe`/`.lod`/`.rbm` bytes via an in-memory
# AssetResolver — no corpus, no Godot, no wall clock, no randomness, no
# original assets for the core cases. Covers spawn-point -> prototype -> mesh
# -> actor registration, the exact spawn-point transform, deferred-vs-present
# spawns and spawn-on-trigger, case-insensitive `.ee`->`.epe`->`.lod`->`.rbm`
# resolution, labelled skips for unresolvable references, determinism, and
# slot reuse / generation tagging. The archive-backed resolver check is an
# opt-in TEST_CASE that skips itself when JC_GAME_ROOT is unset.
add_executable(jc_spawn_realizer_tests
    test_spawn_realizer.cpp
)
jc_enable_warnings(jc_spawn_realizer_tests)
target_link_libraries(jc_spawn_realizer_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_spawn_realizer_tests)
# Spawn sink tests (docs/next-steps.md step 2, WORLD COMMAND CONSUMER -> REAL
# SIDE EFFECTS, the SPAWN sink): the consumer -> realizer wiring seam.
# Synthetic MissionDefinitions + synthetic `.epe`/`.lod`/`.rbm` bytes via an
# in-memory AssetResolver — no corpus, no Godot, no wall clock, no randomness,
# no original assets. Covers spawn WorldCommands consumed by
# JCWorldCommandConsumer realizing through JCSpawnSink into registered
# actors, deferred-vs-present spawns with trigger firing, labelled skips
# with a consistent registry, non-spawn effects retained in the consumer
# lists, slot reuse through the sink and the canonical report-hash
# determinism gates.
add_executable(jc_spawn_sink_tests
    test_spawn_sink.cpp
)
jc_enable_warnings(jc_spawn_sink_tests)
target_link_libraries(jc_spawn_sink_tests PRIVATE jc_runtime Catch2::Catch2WithMain)
catch_discover_tests(jc_spawn_sink_tests)
# W7.1/W7.2 vehicle seat/mount tests (docs/playability-plan.md W7.1/W7.2):
# the seat-table decode from a synthetic VehiclePrototype, the documented
# seat/occupant matrix composition (sections 2.6/7.14), mounted-gun limits/
# rates, the seat camera and the canonical table hash. The A1M1 corpus census
# (vehicle prototype count, driver/gun seat counts, gun limits, the
# sheldons_jeep driver-seat pin) is an opt-in TEST_CASE that skips itself when
# JC_GAME_ROOT is unset.
add_executable(jc_vehicle_seat_tests
    test_vehicle_seat.cpp
)
jc_enable_warnings(jc_vehicle_seat_tests)
target_link_libraries(jc_vehicle_seat_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_vehicle_seat_tests)

# W7.4 mounted-gun tests (docs/playability-plan.md W7.4): the M60 gun runtime
# over the W7.2 seat state -- look-aim clamping at the authored limits with the
# named rates, fire cadence + recoil, muzzle/impact/sound read-outs,
# determinism, the W7.3 rule that a gunner-only mount creates no drive, and the
# opt-in sheldons_car corpus pin (self-skips without JC_GAME_ROOT). Links
# jc_game (the session) like the other session-level tests.
add_executable(jc_mounted_gun_tests
    test_mounted_gun.cpp
)
jc_enable_warnings(jc_mounted_gun_tests)
target_link_libraries(jc_mounted_gun_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_mounted_gun_tests)
# W7.5 vehicle route follow tests (docs/playability-plan.md W7.5): the pure
# deterministic autopilot (waypoint seek, steering sign, speed tiers, slope
# caps, stuck detection + reverse retry, skip tiers, the decoded recovery climb
# ladder and the per-tick trace hash) and the session wiring (route start/stop,
# autopilot input while the player mans the gunner seat, planned route
# determinism, the objective auto-start and the completion token feed). The
# A1M1 road-route corpus trace is an opt-in TEST_CASE that skips itself when
# JC_GAME_ROOT is unset.
add_executable(jc_vehicle_route_tests
    test_vehicle_route.cpp
)
jc_enable_warnings(jc_vehicle_route_tests)
target_link_libraries(jc_vehicle_route_tests PRIVATE
    jc_game
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_vehicle_route_tests)
# Save system tests (docs/next-steps.md step 11, SAVES + CHECKPOINTS M12):
# the versioned native save/checkpoint format + capture/serialize/validate/
# restore seam (src/runtime/save_system.hpp). Synthetic record sets only —
# no corpus, no Godot, no wall clock, no randomness, no original assets, no
# JCSaves.sav reinterpretation. Covers format round-trip, payload-hash
# determinism, validation-first rejection with named reasons (unknown
# version, truncation, excessive count/size, hash mismatch, unknown
# kind/schema, duplicate identity, non-finite value, trailing bytes),
# appended + independently versioned checkpoint schemas (older checkpoint
# schemas still read), the native v1 byte-identity fidelity target, capture
# -> mutate -> restore == uninterrupted, and the DEFAULT-OFF restore gate
# (refusals leave the target untouched).
add_executable(jc_save_system_tests
    test_save_system.cpp
)
jc_enable_warnings(jc_save_system_tests)
target_link_libraries(jc_save_system_tests PRIVATE jc_runtime Catch2::Catch2WithMain)
catch_discover_tests(jc_save_system_tests)
# Checkpoint service tests (docs/next-steps.md step 11, SAVES + CHECKPOINTS
# M12): the fixed-step checkpoint servicing seam (src/runtime/checkpoint_service.hpp).
# Synthetic record sets + synthetic checkpoint requests only — no corpus, no
# Godot, no wall clock, no randomness, no original assets, no realizer
# consumption (the injected request list is the documented input). Covers
# fixed-step servicing (immediate at its own tick; delayed not early; the
# delay knob is labelled policy), immediate vs delayed remain distinct
# records, blob round-trip through the save system, restore is explicit +
# DEFAULT-OFF (unrequested restore refused, target untouched), gated restore
# returns the captured state, gate refusals forwarded with named reasons,
# determinism (identical sequences -> identical blobs/store/state_hash;
# perturbed -> different), un-serviced requests stay pending, duplicate /
# unknown-kind rejection with batch atomicity, overflow never services, and
# atomic rejection of an invalid current state.
add_executable(jc_checkpoint_service_tests
    test_checkpoint_service.cpp
)
jc_enable_warnings(jc_checkpoint_service_tests)
target_link_libraries(jc_checkpoint_service_tests PRIVATE jc_runtime Catch2::Catch2WithMain)
catch_discover_tests(jc_checkpoint_service_tests)

# AudioDirector tests (docs/next-steps.md step 6, M7; docs/implementation-plan.md
# section 8.1 audio architecture; docs/decoding-reference.md sections 8.2/9):
# synthetic sound providers only — no corpus, no Godot, no wall clock, no
# randomness, no original assets — plus synthetic CSW2 `.sab`/CTF2 `.sob` byte
# fixtures for the bank-backed provider adapter and one synthetic
# MissionDefinition for the completion -> mission-token feed. Covers resolution
# by name + by bank slot, bounded priority voice allocation with the documented
# deterministic reclaim order, SFX/Music/Dialogue + 3D/2D routing as data,
# completion events exactly at start + duration that feed the mission clock as
# mission input, the radio cue chain (trigger -> A -> 120 ticks -> B), stop /
# stop-bus, and the determinism/state-hash gates.
add_executable(jc_audio_director_tests
    test_audio_director.cpp
)
jc_enable_warnings(jc_audio_director_tests)
target_link_libraries(jc_audio_director_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_audio_director_tests)

# HUD + minimap layout tests (docs/next-steps.md step 5, HUD + MINIMAP M7;
# docs/decoding-reference.md sections 6.1-6.6; src/runtime/hud_layout.hpp):
# synthetic inputs only — no corpus, no Godot, no wall clock, no randomness,
# no original assets. Covers the decoded normalized->pixel rect transform
# (the (559,5,72,77) @ 640x480 decoded target plus a 1280x720 value), the
# decoded panel rects at the two decoded resolutions, the decoded zoom curve
# (target clamp, convergence, fast-approach/slow-retreat asymmetry, radius
# formula — the recovered-state z values stay a fidelity target that needs
# the original's hspeed sequences), marker projection (heading-up decoded
# formula + raster inverse round trip, north-up, clamp-to-edge for
# objectives, skip policy for others, player centring), compass/north-arrow
# geometry, the altitude AGL/fill formulas and the canonical state-hash
# determinism gates.
add_executable(jc_hud_layout_tests
    test_hud_layout.cpp
)
jc_enable_warnings(jc_hud_layout_tests)
target_link_libraries(jc_hud_layout_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_hud_layout_tests)

# HUD data/art plan tests (docs/playability-plan.md W9.1;
# src/runtime/hud_plan.hpp): synthetic .abc metrics and gui_pc.bl Raw
# Property bytes, the fixed element table coverage/provenance gates, art
# resolution and plan determinism. The corpus census at the end of the file is
# opt-in via JC_GAME_ROOT and skips itself when unset.
add_executable(jc_hud_plan_tests
    test_hud_plan.cpp
)
jc_enable_warnings(jc_hud_plan_tests)
target_link_libraries(jc_hud_plan_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_hud_plan_tests)

# Front-end plan tests (docs/playability-plan.md W11.2/W11.5;
# src/runtime/frontend_plan.hpp): synthetic frontend_pc.bl Raw Property bytes
# and a synthetic frontend.csv, the nine-page action graph, the string join,
# viewport fraction math, the navigator, natural mission order and plan
# determinism. The corpus census at the end of the file is opt-in via
# JC_GAME_ROOT and skips itself when unset.
add_executable(jc_frontend_plan_tests
    test_frontend_plan.cpp
)
jc_enable_warnings(jc_frontend_plan_tests)
target_link_libraries(jc_frontend_plan_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_frontend_plan_tests)

# Minimap plan/state tests (docs/playability-plan.md W9.4;
# src/runtime/minimap_plan.hpp): synthetic icon records only, the draw-order
# table, category policy, raster stack provenance, world->map UV, height ramp,
# zoom/projection composition, placeholder labels and plan/state determinism.
# The corpus census at the end of the file is opt-in via JC_GAME_ROOT and
# skips itself when unset.
add_executable(jc_minimap_plan_tests
    test_minimap_plan.cpp
)
jc_enable_warnings(jc_minimap_plan_tests)
target_link_libraries(jc_minimap_plan_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_minimap_plan_tests)

# Minimap world-data bake tests (docs/known-gaps-plan.md C5;
# src/runtime/minimap_bake.hpp): synthetic heightfield/roads/coverage/
# footprints, layer provenance, deterministic hash across runs, per-source
# hash sensitivity, the camera-relative tile window and input validation.
# The corpus bake at the end of the file is opt-in via JC_GAME_ROOT.
add_executable(jc_minimap_bake_tests
    test_minimap_bake.cpp
)
jc_enable_warnings(jc_minimap_bake_tests)
target_link_libraries(jc_minimap_bake_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_minimap_bake_tests)

# World-command realizer tests (docs/next-steps.md step 2, WORLD COMMAND
# CONSUMER -> REAL SIDE EFFECTS, the remaining sinks;
# src/runtime/world_command_realizer.cpp): synthetic sound providers (injected
# descriptors by name and bank slot) + in-memory synthetic MissionDefinitions
# only — no corpus, no Godot, no wall clock, no randomness, no original
# assets. Covers play_audio -> AudioDirector voice mapping by bank slot + bus
# with labelled unmapped/error outcomes, start/stop_music on the Music bus
# with the 8.2 named-asset stop rule and replace semantics, completion tokens
# as mission input (SFX filtered; end-to-end MissionRuntime feed), the
# transient HUD/status flags (show_hud / set_invulnerability / set_blindness,
# restore semantics), teleport/checkpoint/movie/enable_actor records, sink
# invocation order, unhandled-kind retention and the determinism/state-hash
# gates.
add_executable(jc_world_command_realizer_tests
    test_world_command_realizer.cpp
)
jc_enable_warnings(jc_world_command_realizer_tests)
target_link_libraries(jc_world_command_realizer_tests PRIVATE jc_runtime Catch2::Catch2WithMain)

catch_discover_tests(jc_world_command_realizer_tests)

# Game session tests (docs/playability-plan.md W0.1/W0.6/W0.7): the
# deterministic composition root (JCGameSession), the flow state machine and
# the diagnostics counter feeds (src/runtime/game_session.hpp), plus the W1.3
# terrain world loader (src/runtime/world_terrain.hpp): synthetic in-memory
# MissionDefinitions, synthetic `.epe`/`.lod`/`.rbm` bytes via an in-memory
# AssetResolver, synthetic sound providers and synthetic chunk loaders only —
# no Godot, no wall clock, no randomness, no original assets in the base run.
# Covers the determinism gate (identical input sequences -> identical
# tick/state/hash; perturbed -> different), mission-start present spawns +
# deferred spawns on their trigger token, mission VM timer/trigger ordering
# through the session, the W0.6 transition table (every valid edge + rejection
# of every invalid pair) and the allowed-inputs gating, checkpoint servicing
# at the right tick (immediate + delayed policy knob), deterministic monotone
# diagnostics counters, safe mission-less stepping with flow gating, the
# attached-physics phase-7 step, the attached chunk streamer, the audio
# completion -> mission input feed, non-finite player-state rejection, and the
# terrain plan (determinism, rect->chunk enumeration, water level, capsule
# rest through the plan pipeline, session attach_terrain). The terrain corpus
# case in test_world_terrain.cpp is an opt-in TEST_CASE that skips itself when
# JC_GAME_ROOT is unset (it reads GlobalHeights.raw through the archive
# reader, read-only).
# test_player_movement.cpp covers the W4.3 player movement + collision wiring
# over the session-owned capsule collision world: attach_terrain feeds the
# capsule world the D1 byte field (the plan's capsule_field, Physics slot on
# the guest byte model), walk/run/jump on the decoded 512x512 synthetic grid,
# the static-box API seam (step-up / snap-down / block event flags), insertion-
# order collision resolution (deterministic and order-visible), the teleport
# application seam (apply_teleport spawn semantics + the phase-8 injection
# path until the W5 producer lands) and the movement/teleport hash
# determinism gate.
add_executable(jc_game_tests
    test_game_session.cpp
    test_world_terrain.cpp
    test_player_movement.cpp
)
jc_enable_warnings(jc_game_tests)
target_link_libraries(jc_game_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_game_tests)

# W6 combat + damageable tests (docs/playability-plan.md W6.2/W6.3): pure
# combat core (weapon state machine, segment primitives, deterministic scene
# trace, ballistic projectile step) + the damageable core (armour split,
# invulnerability, death tokens, destroyed swap) + the session wiring (shots
# damage registry actors, death tokens feed the mission VM, player damage/
# death, fall damage, hash determinism). Synthetic text weapon documents,
# terrain grids and in-memory sessions only; the A1M1 weapon-table corpus case
# self-skips without JC_GAME_ROOT. Links jc_game (the session) which pulls the
# weapon reader/archive in through its own dependencies.
add_executable(jc_combat_tests
    test_combat.cpp
)
jc_enable_warnings(jc_combat_tests)
target_link_libraries(jc_combat_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_combat_tests)

# W6.4b agent AI runtime tests (docs/playability-plan.md W6.4): the behaviour
# interpreter over authored/cooked graphs, the native agent brain, perception,
# factions, cover/navigation, fire resolution and the session population
# budget. Synthetic graphs and one in-memory session; the A1M1 corpus case
# self-skips without JC_GAME_ROOT. Links jc_game (the session and the runtime).
add_executable(jc_agent_ai_tests
    test_agent_ai.cpp
)
jc_enable_warnings(jc_agent_ai_tests)
target_link_libraries(jc_agent_ai_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_agent_ai_tests)

# W6.5 projectile / explosive / material mapping tests
# (docs/playability-plan.md W6.5) plus the session-level W6.6 dithered-death
# and ragdoll save/load gates. Synthetic scenes, weapon rows and in-memory
# sessions only -- no corpus, no Godot, no Jolt, no wall clock. Links jc_game
# (the session) which pulls the runtime and the weapon reader through its own
# dependencies.
add_executable(jc_projectile_tests
    test_projectiles_explosions.cpp
)
jc_enable_warnings(jc_projectile_tests)
target_link_libraries(jc_projectile_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_projectile_tests)

# Freefall + parachute flight controller tests (docs/playability-plan.md W4.4):
# the pure jc_player_controller controller port of the jcause remaster N11.0
# native flight controller (src/runtime/parachute.hpp). Synthetic
# heightfields only — no corpus, no Godot, no wall clock, no randomness.
# Covers the grounded no-op, terminal velocity, auto-deploy altitude + 0.70 s
# deploy timer, manual one-shot deploy, canopy descent/brake rates, terrain and
# water landing + the Grounded handoff, the decoded-target guidance law
# (engages only with a supplied target) vs the unguided control, look-axis
# scaling, non-finite rejection, dt rules, determinism (identical runs ->
# identical state + canonical hash) and the flight hash separation. The
# session integration (begin_flight/phase-3 flight tick/landing handoff) and
# the opt-in A1M1 corpus drop (start teleport -> `m1_land_point`, landing
# numbers reported) live in test_player_movement.cpp (jc_game_tests) and skip
# themselves unless JC_GAME_ROOT is set.
add_executable(jc_parachute_tests
    test_parachute.cpp
)
jc_enable_warnings(jc_parachute_tests)
target_link_libraries(jc_parachute_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_parachute_tests)

# Water locomotion tests (docs/playability-plan.md W4.5): the pure
# jc_player_controller controller (src/runtime/water_locomotion.hpp — wade/
# swim state evaluation, capsule-as-sphere buoyancy/drag over the decoded
# buoyancy formulas, horizontal speed limits, exit handback, non-finite dt
# rejection, hash determinism) + the Swim anim-state transition rows + the
# session integration (synthetic terrain: water state in the snapshot and the
# hash tail; exit handback; baseline untouched without water) + the opt-in
# A1M1 corpus drop (shore-water landing engages the water state; self-skips
# unless JC_GAME_ROOT is set). Synthetic heightfields only — no Godot, no
# wall clock, no randomness.
add_executable(jc_water_tests
    test_water_locomotion.cpp
    # W8.3: the water contact presentation event extraction (pure seam) +
    # the session snapshot/hash integration.
    test_water_fx.cpp
)
jc_enable_warnings(jc_water_tests)
target_link_libraries(jc_water_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_water_tests)

# Game bridge pure-seam tests (docs/playability-plan.md W0.2/W0.4/W0.5 +
# W4.2): the input quantization contract, the W0.6 menu-action name mapping,
# the W0.5 replay packer/unpacker + replay-equality gate (two sessions from
# the same packed frames -> identical tick/snapshot/hash) and the W4.2 camera
# seam (jc_camera_desired_position: pitch = 0 identity with the decoded
# helper, fixed-radius pitch orbit, pitch clamp, first-person eye variant,
# total/deterministic contract), over src/extension/game_bridge.cpp's pure
# namespace (compiled directly, the spawn/mission bridge test pattern).
# Synthetic frames and in-memory sessions only — no Godot runtime calls, no
# corpus, no wall clock. The Godot-facing JCGameBridge (Variant mapping) is
# covered by the extension smoke test and godot/tests/test_game_bridge.gd.
add_executable(jc_game_bridge_tests
    test_game_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/game_bridge.cpp
    # W6.4: JCGameBridge::load_*/decode_* build the AI Resources (ai_bridge).
    ${CMAKE_SOURCE_DIR}/src/extension/ai_bridge.cpp
    # The W1.5 streaming adapter: game_bridge.cpp owns the JCStreamingBridge
    # member (start_streaming/stop_streaming), so the streaming translation
    # unit (and the JcArchiveChunkLoader vtable it anchors) must link here.
    ${CMAKE_SOURCE_DIR}/src/extension/streaming_bridge.cpp
    # W2.1: JCGameBridge::material_plan() delegates to JCMaterialBuilder
    # (which anchors the texture bridge's missing-texture helper).
    ${CMAKE_SOURCE_DIR}/src/extension/material_builder.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_material_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/texture_bridge.cpp
)
jc_enable_warnings(jc_game_bridge_tests)
target_link_libraries(jc_game_bridge_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_game_bridge_tests)

# Archive content service tests (docs/playability-plan.md W1.1): the pure
# just_godot::JCGameContent seam (src/extension/game_content.cpp compiled
# directly, the game bridge test pattern) over synthetic pc.tab + pc*.arc
# fixtures written to temporary directories (the test_archive_reader.cpp
# fixture-builder pattern). Covers open failure modes + the corpus root
# convention, resolve hits/misses/first-match order, the typed lookups
# (including the resolve_lod parse gate), cache key determinism and the
# read-only guarantee; the corpus case self-skips unless JC_GAME_ROOT is set.
# Synthetic fixtures and temporary directories only — no engine, no wall
# clock, no original assets in the base run. The Godot-facing JCGameContent
# (Variant mapping) is covered by the extension smoke test and
# godot/tests/test_game_content.gd.
add_executable(jc_game_content_tests
    test_game_content.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/game_content.cpp
)
jc_enable_warnings(jc_game_content_tests)
target_link_libraries(jc_game_content_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_game_content_tests)

# Mission world assembly tests (docs/playability-plan.md W1.4 + W1.6): the
# pure planning halves of the mission assembly (the `.cgd` placement seam,
# the combined scene hash, the cgd fallback rule at the mapping level), the
# W1.6 spawn-sink tail conversion (realize-counting idempotency), the W1.4
# world archive index + the JCGameContent `.blo` inventory over synthetic
# pc.tab + pc*.arc fixtures, and the A1M1 full-path corpus pin (mapping +
# primary .blo plan hash stability + spawn census + terrain chunks; opt-in
# via JC_GAME_ROOT, self-skipping otherwise). Compiles the Godot-facing
# translation units the pure seams live in (the game bridge test pattern:
# game_bridge/game_content/world_assembler + the mesh/terrain/texture/
# actor/spawn bridges) and links godot-cpp; the tests only call pure
# functions and never touch the engine interface (that would crash without
# a running Godot). The Godot-facing Dictionary surface is covered by the
# extension smoke test and godot/tests/test_mission_world.gd.
add_executable(jc_mission_assembly_tests
    test_mission_world_assembly.cpp
    # W14.22: the interior evidence sweep (gate navigation.interior_ceiling).
    test_interior_nav.cpp
    # W14.23: the static-placement Y residual distribution (gate
    # terrain.regrounding_unproven).
    test_terrain_regrounding.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/game_bridge.cpp
    # W6.4: JCGameBridge::load_*/decode_* build the AI Resources (ai_bridge).
    ${CMAKE_SOURCE_DIR}/src/extension/ai_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/game_content.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/world_assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/texture_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/actor_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/spawn_bridge.cpp
    # W2.1 material plan + builder (see the streaming wiring target note).
    ${CMAKE_SOURCE_DIR}/src/extension/material_builder.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_material_plan.cpp
    # The W1.5 streaming adapter (game_bridge.cpp owns the JCStreamingBridge
    # member; the streaming TU anchors the JcArchiveChunkLoader vtable).
    ${CMAKE_SOURCE_DIR}/src/extension/streaming_bridge.cpp
)
jc_enable_warnings(jc_mission_assembly_tests)
target_link_libraries(jc_mission_assembly_tests PRIVATE
    jc_game
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_mission_assembly_tests)

# Skinning / rig seam tests (M5, docs/implementation-plan.md section 6.6;
# docs/decoding-reference.md sections 3.3/2.2/3.1/3.2): synthetic SKL/ANIM/
# RBMDL byte fixtures and hand-built rigs only — no corpus, no Godot, no
# wall clock, no randomness. Covers the matrix utility, quaternion sampling,
# the §3.3 bone-transform formulas, the skin stream + name-based remap,
# TravelFrame, bind-pose identity and the determinism hash gates.
add_executable(jc_skinning_tests
    test_skinning.cpp
)
jc_enable_warnings(jc_skinning_tests)
target_link_libraries(jc_skinning_tests PRIVATE jc_skinning Catch2::Catch2WithMain)

catch_discover_tests(jc_skinning_tests)

# Texture corpus gate: opt-in full-corpus decode check over the shipped
# images. Enabled only via JC_GAME_ROOT; the test skips itself when the
# variable is unset, so base CI stays green and fast without assets.
add_executable(jc_texture_corpus_tests
    test_texture_corpus.cpp
)
jc_enable_warnings(jc_texture_corpus_tests)
target_link_libraries(jc_texture_corpus_tests PRIVATE
    jc_assets
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_texture_corpus_tests)

# Mesh bridge planning-seam tests. mesh_bridge.cpp also contains the
# Godot-facing JCMeshBridge class, so this target compiles it and links
# godot-cpp; the tests only call the pure planning functions and never touch
# the engine interface (that would crash without a running Godot). The
# Godot-facing behavior is covered by the extension smoke test below.
add_executable(jc_mesh_bridge_tests
    test_mesh_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    # W2.1: the surface plan carries the pure material plan table.
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
)
jc_enable_warnings(jc_mesh_bridge_tests)
target_link_libraries(jc_mesh_bridge_tests PRIVATE
    jc_assets
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_mesh_bridge_tests)

# Terrain bridge planning-seam tests. terrain_bridge.cpp also contains the
# Godot-facing JCTerrainBridge class, so this target compiles it and links
# godot-cpp; the tests only call the pure planning functions and never touch
# the engine interface (that would crash without a running Godot). The
# Godot-facing behavior is covered by the extension smoke test below.
add_executable(jc_terrain_bridge_tests
    test_terrain_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_bridge.cpp
)
jc_enable_warnings(jc_terrain_bridge_tests)
target_link_libraries(jc_terrain_bridge_tests PRIVATE
    jc_assets
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_terrain_bridge_tests)

# Texture bridge planning-seam tests. texture_bridge.cpp also contains the
# Godot-facing JCTextureBridge class, so this target compiles it and links
# godot-cpp; the tests only call the pure planning functions (name
# normalization, the asset index, first-non-empty-slot resolution, the
# jc_decode_image-backed assignment decision and the missing-texture bytes)
# and never touch the engine interface (that would crash without a running
# Godot). The Godot-facing behavior is covered by the extension smoke test
# below.
add_executable(jc_texture_bridge_tests
    test_texture_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/texture_bridge.cpp
)
jc_enable_warnings(jc_texture_bridge_tests)
target_link_libraries(jc_texture_bridge_tests PRIVATE
    jc_assets
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_texture_bridge_tests)

# Material plan seam tests (docs/playability-plan.md W2.1): the pure family ->
# shader mapping table (docs/decoding-reference.md section 5.7 evidence), the
# blend policy pins, the vertex-colour/env-cube flags (sections 2.1/5.7), the
# slot-key extraction over synthetic RBMDL fixtures (section 4.3) and the
# canonical table hash. material_plan.cpp is the pure planning half (no Godot
# types), so this target links no engine; the Godot-side JCMaterialBuilder is
# covered by the extension smoke test and godot/tests/test_material_plan.gd.
# The corpus case (env cube record 4021725589 + one shipped .rbm material
# census) is an opt-in TEST_CASE that skips itself when JC_GAME_ROOT is unset.
add_executable(jc_material_plan_tests
    test_material_plan.cpp
    test_terrain_material_plan.cpp
    # W2.4: the water render plan (geometry/texture/coverage pins, the t3
    # record level-0 resolver, the plan hash) + the opt-in water texture
    # corpus census; the Godot-side builder lives in material_builder.cpp
    # (smoke + GDScript coverage).
    test_water_render_plan.cpp
    # W2.5: the projected shadow-mask plan (target/receiver rows/light basis/
    # caster census/follow rule pins + the canonical hash); no corpus case -
    # the captured mask is a runtime render target, not an archive record.
    test_shadow_mask_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
    # W2.2: the terrain render plan (family -> shader, texture slots, sun/
    # atmosphere seam) is the pure half beside the W2.1 plan; the Godot-side
    # builders live in material_builder.cpp (smoke + GDScript coverage).
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_material_plan.cpp
    # W2.4: the water render plan pure half (jc_water_detail_level0 needs
    # jc_decode_dds from jc_assets, already linked below).
    ${CMAKE_SOURCE_DIR}/src/extension/water_render_plan.cpp
    # W2.5: the shadow-mask plan pure half (the light basis reuses
    # jc_sky_light_basis from terrain_material_plan.cpp, already in this
    # target).
    ${CMAKE_SOURCE_DIR}/src/extension/shadow_mask_plan.cpp
)
jc_enable_warnings(jc_material_plan_tests)
target_link_libraries(jc_material_plan_tests PRIVATE
    jc_assets
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_material_plan_tests)

# W14.12 (C1): the pure water clipmap geometry plan (decoded section 5.5 rule:
# 8x8 window per level, ownership cut, centre/corner sea mask, 112 m split),
# the serpentine strip layout (primitive_count = 2N^2-6) and the 32 m
# recentre anchor. The corpus case (frame-4230 camera 406 tiles / 26,432
# triangles; A1M1 default start 375 / 31,200) is opt-in via JC_GAME_ROOT.
add_executable(jc_water_clipmap_tests
    test_water_clipmap.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/water_clipmap.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/water_render_plan.cpp
)
jc_enable_warnings(jc_water_clipmap_tests)
target_link_libraries(jc_water_clipmap_tests PRIVATE
    jc_assets
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_water_clipmap_tests)

# W2.6 vegetation: the XML table reader (VegetationTypes/VegetationSet/
# GrassTypes) and the pure placement plan (native scatter over the decoded
# land-cover map + heightfield, card expansion, fallback list, canonical hash).
# The Godot-side layer lives in godot/scripts/vegetation_layer.gd; the corpus
# cases are opt-in TEST_CASEs that self-skip without JC_GAME_ROOT.
add_executable(jc_vegetation_tests
    test_vegetation_reader.cpp
    test_vegetation_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/vegetation_plan.cpp
)
jc_enable_warnings(jc_vegetation_tests)
target_link_libraries(jc_vegetation_tests PRIVATE
    jc_assets
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_vegetation_tests)

# W2.7 particles/decals/effects: the particles.bl catalog + XML-style effect
# document reader and the pure particle plan (atlas joins, behaviour
# classification, native procedural fallbacks, decal quads, canonical hash).
# The Godot-side layer lives in godot/scripts/particle_layer.gd; the corpus
# cases are opt-in TEST_CASEs that self-skip without JC_GAME_ROOT.
add_executable(jc_particle_tests
    test_particle_reader.cpp
    test_particle_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/particle_plan.cpp
)
jc_enable_warnings(jc_particle_tests)
target_link_libraries(jc_particle_tests PRIVATE
    jc_assets
    jc_archive
    Catch2::Catch2WithMain
)

catch_discover_tests(jc_particle_tests)

# World assembler planning-seam tests. world_assembler.cpp also contains the
# Godot-facing JCWorldAssembler class, so this target compiles it (plus the
# mesh/terrain/texture bridge translation units its Godot half references) and
# links godot-cpp; the tests only call the pure planning functions and never
# touch the engine interface (that would crash without a running Godot). The
# Godot-facing behavior (scene nodes, camera, materials) is covered by the
# extension smoke test below.
add_executable(jc_world_assembler_tests
    test_world_assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/world_assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/texture_bridge.cpp
    # W2.1 material plan + builder (see the streaming wiring target note).
    ${CMAKE_SOURCE_DIR}/src/extension/material_builder.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/terrain_material_plan.cpp
)
jc_enable_warnings(jc_world_assembler_tests)
target_link_libraries(jc_world_assembler_tests PRIVATE
    jc_assets
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_world_assembler_tests)

# Mission bridge seam tests. mission_bridge.cpp also contains the
# Godot-facing JCMissionBridge class, so this target compiles it and links
# godot-cpp; the tests only call the pure JCMissionSession seam (synthetic Raw
# Property mission bytes, no engine) and never touch the engine interface
# (that would crash without a running Godot). The Godot-facing Dictionary
# mapping is covered by the extension smoke test below.
add_executable(jc_mission_bridge_tests
    test_mission_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mission_bridge.cpp
)
jc_enable_warnings(jc_mission_bridge_tests)
target_link_libraries(jc_mission_bridge_tests PRIVATE
    jc_mission
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_mission_bridge_tests)

# Physics bridge seam tests. physics_bridge.cpp also contains the Godot-facing
# JCPhysicsBridge class, so this target compiles it and links godot-cpp; the
# tests only call the pure JCPhysicsSession seam (synthetic body descriptions,
# static boxes and PFX byte graphs, no engine) and never touch the engine
# interface (that would crash without a running Godot). The Godot-facing
# Dictionary mapping is covered by the extension smoke test below. Links the
# physics substrate libraries the bridge wraps (jc_physics_world pulls in the
# pinned Jolt, jc_pfx_mapping the PFX mapping, jc_capsule_controller the
# kinematic capsule controller).
add_executable(jc_physics_bridge_tests
    test_physics_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/physics_bridge.cpp
)
jc_enable_warnings(jc_physics_bridge_tests)
target_link_libraries(jc_physics_bridge_tests PRIVATE
    jc_physics_world
    jc_pfx_mapping
    jc_capsule_controller
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_physics_bridge_tests)

# Character bridge seam tests. character_bridge.cpp also contains the
# Godot-facing JCCharacterBridge class, so this target compiles it and links
# godot-cpp; the tests only call the pure jc_character_skeleton /
# jc_character_animation seam (synthetic SKL/ANIM byte fixtures, no engine)
# and never touch the engine interface (that would crash without a running
# Godot). The Godot-facing Skeleton3D/Animation mapping is covered by the
# extension smoke test below.
add_executable(jc_character_bridge_tests
    test_character_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/character_bridge.cpp
)
jc_enable_warnings(jc_character_bridge_tests)
target_link_libraries(jc_character_bridge_tests PRIVATE
    jc_assets
    # W3.1: the skinning seam (jc_character_skinning / jc_character_seek)
    # calls jc_skinning; the tests only call the pure seam (no engine).
    jc_skinning
    # W3.3: the corpus cursor-drive case advances the sim-side animation
    # cursor (jc_player_controller's anim_state seam).
    jc_player_controller
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_character_bridge_tests)

# Actor bridge seam tests. actor_bridge.cpp also contains the Godot-facing
# JCActorBridge class, so this target compiles it (plus the mesh bridge its
# Godot half calls for RBMDL -> ArrayMesh reuse) and links godot-cpp; the
# tests only call the pure jc_actor_spawn_transform_is_finite /
# JcActorHandleTable seam (no engine) and never touch the engine interface
# (that would crash without a running Godot). The Godot-facing spawn/despawn
# behaviour is covered by the extension smoke test below.
add_executable(jc_actor_bridge_tests
    test_actor_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/actor_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    # W2.1: the surface plan carries the pure material plan table.
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
)
jc_enable_warnings(jc_actor_bridge_tests)
target_link_libraries(jc_actor_bridge_tests PRIVATE
    jc_assets
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_actor_bridge_tests)

# Spawn bridge planning-seam tests (docs/next-steps.md step 1, the deferred
# Godot wiring named in src/runtime/spawn_realizer.hpp): spawn_bridge.cpp
# also contains the Godot-facing JCSpawnBridge class, so this target compiles
# it (plus the actor/mesh bridge translation units its Godot half references)
# and links godot-cpp; the tests only call the pure jc_spawn_placement seam
# (synthetic JCSpawnResult structs, no engine) and never touch the engine
# interface (that would crash without a running Godot). The Godot-facing
# node-creation behaviour is covered by the extension smoke test below.
# Links jc_runtime for the JCSpawnResult/JCSpawnReport/JCSpawnRealizer types
# (the Jolt-free runtime spine).
add_executable(jc_spawn_bridge_tests
    test_spawn_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/spawn_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/actor_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/extension/mesh_bridge.cpp
    # W2.1: the surface plan carries the pure material plan table.
    ${CMAKE_SOURCE_DIR}/src/extension/material_plan.cpp
)
jc_enable_warnings(jc_spawn_bridge_tests)
target_link_libraries(jc_spawn_bridge_tests PRIVATE
    jc_runtime
    Catch2::Catch2WithMain
    "$<IF:$<CONFIG:Debug>,godot-cpp.template_debug,godot-cpp.template_release>"
)

catch_discover_tests(jc_spawn_bridge_tests)

# Extension smoke test: load the built GDExtension in a headless Godot project
# and call JCProbe.get_build_info() plus the JCMeshBridge mesh bridge and the
# JCTerrainBridge terrain patch bridge. Skipped when Godot is not installed.
find_program(GODOT_EXECUTABLE NAMES godot godot4)
if(NOT GODOT_EXECUTABLE AND APPLE)
    foreach(candidate
        "/Applications/Godot_mono.app/Contents/MacOS/Godot"
        "/Applications/Godot.app/Contents/MacOS/Godot"
    )
        if(EXISTS "${candidate}")
            set(GODOT_EXECUTABLE "${candidate}" CACHE FILEPATH "Godot executable used by smoke test" FORCE)
            break()
        endif()
    endforeach()
endif()

if(GODOT_EXECUTABLE)
    add_test(
        NAME extension_smoke
        COMMAND "${CMAKE_COMMAND}"
            "-DGODOT_EXECUTABLE=${GODOT_EXECUTABLE}"
            "-DEXTENSION_ROOT=${CMAKE_SOURCE_DIR}/godot"
            "-DSMOKE_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/extension_smoke"
            "-DSMOKE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/extension_smoke_project"
            "-DEXTENSION_ARTIFACT=${JC_EXTENSION_ARTIFACT}"
            "-DSHADERS_SOURCE_DIR=${CMAKE_SOURCE_DIR}/godot/shaders"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/run_extension_smoke.cmake"
    )
    set_tests_properties(extension_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "JC_EXTENSION_SMOKE_OK"
    )
    message(STATUS "Extension smoke test enabled with Godot: ${GODOT_EXECUTABLE}")
else()
    message(STATUS "Godot executable not found; extension smoke test disabled")
endif()
