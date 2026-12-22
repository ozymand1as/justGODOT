#pragma once

#include "core/jc_error.hpp"
#include "extension/streaming_bridge.hpp"
#include "mission/mission_catalog.hpp"
#include "runtime/game_session.hpp"
#include "runtime/player_controller.hpp"
#include "runtime/spawn_sink.hpp"

#include <godot_cpp/classes/audio_stream_player.hpp>
#include <godot_cpp/classes/audio_stream_player3d.hpp>
#include <godot_cpp/classes/audio_stream_wav.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Godot-facing game bridge — docs/playability-plan.md W0.2 (JCGameBridge),
// W0.4 (input quantization seam) and W0.5 (tick loop / replay frames). The
// bridge wraps ONE JCGameSession (src/runtime/game_session.hpp, the
// deterministic W0.1 composition root) and maps Godot Variants at the
// boundary: pure types live in C++, Variant mapping lives here (the
// JCSpawnBridge/JCMissionBridge pattern).
//
// Provenance (docs/playability-plan.md section 8): NATIVE ORCHESTRATION. The
// session, the flow state machine and the input quantization contract are
// native seams; this file adds ownership and Dictionary mapping on top and
// makes no original-engine claim. Nothing is invented: a missing service or
// an unknown mission id returns a structured error, never a substitute.
//
// Layering:
//
// - A pure seam (namespace just_godot, no Godot types): the W0.4 input
//   quantization (JCGameInputSample -> JCInputFrame per the
//   player_controller.hpp contract: axes * 127 rounded, clamped to
//   [-127, 127]), the W0.6 menu-action name -> event mapping and the W0.5
//   replay packer/unpacker (packed JCInputFrames, 8 bytes per frame).
//   Unit-tested without a running engine (tests/cpp/test_game_bridge.cpp).
// - The Godot-facing JCGameBridge class: a stateful RefCounted that owns the
//   heap session (std::unique_ptr — the session is heap-only per its header)
//   and the registered mission payloads, and returns structured Dictionaries
//   for every call. Main-thread only: the session is single-threaded and not
//   reentrant (its documented contract).
//
// Registered missions (W0.2 start_mission by id): the bridge stores the raw
// `.bl`-format payloads in a std::map keyed by mission id (fixed lookup
// order, no hash-container iteration) and re-parses on start. W12.1 adds the
// shipped MissionCatalog table beside it: list_missions() reports the full
// catalog, and start_mission/build_mission_world resolve an unregistered
// shipped id from the opened archive (mission_catalog.hpp resolve_mission),
// caching the bytes in the same map. The catalog stores metadata only (no
// MissionDefinition by value), so a catalog lookup still never hands a
// move-only definition to session->start_mission: the bytes are parsed at
// start, exactly like a registration. Registration parses once (fail fast,
// structured error) and keeps the original bytes, so the same id can start
// again after a full mission round trip.
//
// Terrain (W1.3): load_terrain_global()/load_terrain_for_rect() turn the
// opened content service's GlobalHeights record (672811098) into the
// deterministic TerrainWorldPlan (src/runtime/world_terrain.hpp: byte
// collision per decision D1 + drawn u16 patch request + rect->chunk
// enumeration + water level 70), attach the plan to the session (the
// collision body when a physics world is attached) and materialize the drawn
// ArrayMesh through JCTerrainBridge. The mission->world mapping's terrain
// rect (W1.2) reaches the bridge as explicit caller input — the bridge never
// walks the .blo inventory itself (W1.4 owns mission scene assembly); the
// GlobalTerrainData chunk DECODE is W2.2.
//
// Save slots (W11.6 save_slot/load_slot/list_slots/delete_slot): the bridge
// owns the slot home path the Godot caller configures (configure_save_directory
// receives the globalized `user://` directory, so slots never live inside the
// installation) and forwards to the pure JCSaveSlotStore file layer over the
// versioned record format (src/runtime/save_system.hpp). save captures the
// session state (mission-flow blob + player/session record), load restores it
// through the DEFAULT-OFF restore gate (explicitly enabled for a user load),
// and list returns deterministic metadata (mission, objective, label, tick)
// with no wall clock. A fresh bridge + registered mission + load is the
// cross-process restore path.
//
// Input quantization (W0.4, complete): a frame Dictionary {move_x, move_z,
// look_pitch, look_yaw: float in [-1, 1], action bits: int} maps through
// jc_quantize_input_frame to one JCInputFrame. The action-bit key reads
// "actions" first, then "action_bits" (step_input's historical shape);
// step_input_dict is the live-bridge alias of step_input. Missing or wrongly
// typed keys read as 0; action bits clamp to [0, 2^32-1] (the frame field is
// unsigned). A non-finite axis quantizes to 0 (labelled native policy: a
// frame can never carry a non-finite value; a rejected axis decays to
// neutral instead of crashing). The live Godot side is godot/scripts/
// input_bridge.gd, which builds exactly this Dictionary per physics tick.
//
// Replay (W0.5): jc_pack_input_frames/jc_unpack_input_frames store frames as
// 8 little-endian bytes each — actions u32, then move_x, move_z, look_pitch,
// look_yaw as signed bytes — so live input (quantized) and replay share the
// exact JCInputFrame stream (plan section 6.2). The static bridge methods
// pack_input_frame/unpack_input_frame expose the same layout to GDScript for
// the replay-file reader path (godot/scripts/game_root.gd), and
// run_replay(frames) drives a whole packed replay through the session in one
// call (W4.1: the replay source the deterministic route bot will use).
//
// Determinism (plan 6.1/9.3): no wall clock, no randomness, no hidden
// globals; every output Dictionary is built in fixed field order. Identical
// boot/mission/input sequences produce identical tick, snapshot and
// state_hash (the session's own guarantee, forwarded unchanged).
// ---------------------------------------------------------------------------

namespace just_godot {

// The W1.1 archive content service (src/extension/game_content.hpp): the
// bridge owns one opened instance (or none) and attaches its resolver to the
// session; the full definition is only needed by game_bridge.cpp.
class JCGameContent;

// The W1.2 terrain rect (src/mission/mission_world_map.hpp): the W1.3
// load_terrain_for_rect path takes one by pointer; the full definition is
// only needed by game_bridge.cpp.
struct MissionTerrainRect;

// The combined archive layer (src/archive/archive_reader.hpp): the W1.4
// world asset index walks its entry tables; the full definition is only
// needed by game_bridge.cpp.
class ArchiveReader;

// --- W0.4 input quantization seam (pure) --------------------------------------

// Quantizes one analog axis per the player_controller.hpp contract:
// lroundf(value * 127.0f), clamped to [-127, 127]. A non-finite value
// quantizes to 0 (labelled native policy — see the header comment). Pure and
// total: the returned int8 can never be non-finite by construction.
[[nodiscard]] std::int8_t jc_quantize_input_axis(float value) noexcept;

// One unquantized input sample (the Dictionary/record shape the live input
// bridge and the replay reader both produce before quantization). Value
// type; the axes are analog floats in [-1, 1] (out-of-range magnitudes
// clamp, they are never rejected) and action_bits is the raw action bitmask.
struct JCGameInputSample {
    float move_x = 0.0f;
    float move_z = 0.0f;
    float look_pitch = 0.0f;
    float look_yaw = 0.0f;
    std::uint32_t action_bits = 0;
};

// Maps one sample to its JCInputFrame through jc_quantize_input_axis (the
// quantization contract above). Pure and total.
[[nodiscard]] JCInputFrame jc_quantize_input_frame(const JCGameInputSample &sample) noexcept;

// --- W0.6 menu-action mapping (pure) -------------------------------------------

// Maps a menu action name to its flow event: the stable lowercase event names
// of jc_game_event_name ("boot_complete", "start_loading", "loading_complete",
// "mission_complete", "mission_failed", "to_front_end"). Any other name (or
// an empty one) returns nullopt — the caller turns that into a structured
// invalid_argument error. Pure and total.
[[nodiscard]] std::optional<JCGameEvent>
jc_game_menu_event_from_name(std::string_view name) noexcept;

// --- W0.5 replay frames (pure) ---------------------------------------------------

// Packed JCInputFrame size: actions u32 LE, then move_x, move_z, look_pitch,
// look_yaw as signed bytes (8 bytes per frame). The replay file is a bare
// concatenation of frames — no header, no per-frame length (the fixed size
// IS the framing; plan section 6.2: live and replay share the frame stream).
inline constexpr std::size_t kJCReplayFrameSize = 8;

// Packs frames into the replay byte layout above. Pure; deterministic.
[[nodiscard]] std::vector<std::uint8_t> jc_pack_input_frames(std::span<const JCInputFrame> frames);

// Unpacks packed replay bytes. Errors (malformed): a length that is not a
// multiple of kJCReplayFrameSize (truncation or trailing bytes — the frame
// count is not recoverable, so nothing is returned). Action bits pass through
// verbatim (unknown bits are ignored by consumers, player_controller.hpp).
[[nodiscard]] JCResult<std::vector<JCInputFrame>>
jc_unpack_input_frames(std::span<const std::uint8_t> bytes);

// --- W4.2 camera seam (pure) ---------------------------------------------------
//
// The camera pose the Godot rig (godot/scripts/camera_rig.gd) drives per
// RENDERED frame. Provenance: the CONSTANTS are decoded/native-documented
// values from the original camera (player_controller.hpp, reference section
// 7.14, single-sourced there — this seam never redefines them); the
// composition below is a native approximation (labelled native), matching
// the player_controller.hpp camera-helper contract. The segment raycast,
// the vegetation filter (W2.6 camera-only AABBs) and the collision response
// live on the Godot rig side (presentation only — nothing here ever enters
// JCInputFrame or the canonical hash).

// The camera pose modes the W4.2 rig selects between. third_person is the
// decoded default (the jc_third_person_camera_position offset composition);
// first_person is the eye-position variant (the kJCCameraFirstPerson*
// constants). Seat/freefall are FOV variants of the SAME pose (the rig's
// concern, camera_rig.gd), not separate modes.
enum class JCCameraMode : std::uint8_t {
    third_person,
    first_person,
};

// The pitch clamp in radians (positive pitch orbits the camera UP / looks
// up): keeps the composition away from the exact zenith/nadir degeneracies.
// Labelled native policy (the original camera's pitch limits were not
// decoded; the clamp is this seam's own choice). ≈ ±77.3 degrees.
inline constexpr float kJCCameraMaxPitch = 1.35f;

// The desired camera position for a player reference point, yaw and pitch
// (W4.2). Pure arithmetic on the player_controller.hpp decoded constants —
// no collision, no wall clock, deterministic; non-finite inputs propagate
// non-finite outputs (the same total contract as
// jc_third_person_camera_position — the rig guards its own inputs).
//
// third_person composition (labelled native approximation):
//  1. the base pose is jc_third_person_camera_position(player_reference,
//     yaw, side_sign) verbatim (the decoded offset: 1.8 up, 3.8 back, 0.9
//     side; yaw = 0 faces world +z);
//  2. pitch then rotates the camera around the reference point on the fixed
//     orbit radius D = |base offset|, preserving the back/side shoulder
//     ratio: the base elevation e0 = atan2(up, horizontal radius) shifts by
//     the clamped pitch (positive orbits up), the horizontal offset scales
//     by cos(e)/cos(e0) and the vertical by sin(e).
//  At pitch = 0 the result is EXACTLY the base helper output.
// first_person composition (labelled native approximation): the eye sits at
// the reference + kJCCameraFirstPersonUp and pulls back along the look
// direction (sin yaw * cos pitch, sin pitch, cos yaw * cos pitch) by
// kJCCameraFirstPersonBack; at pitch = 0, yaw = 0 the eye is
// reference + (0, 0.62, -0.48).
// Yaw convention throughout: yaw = 0 faces world +z; forward =
// (sin yaw, 0, cos yaw); right = (cos yaw, 0, -sin yaw). `side_sign`
// selects the shoulder side (+1 right, -1 left), third_person only.
[[nodiscard]] std::array<float, 3>
jc_camera_desired_position(const std::array<float, 3> &player_reference, float yaw_radians,
                           float pitch_radians, JCCameraMode mode = JCCameraMode::third_person,
                           float side_sign = 1.0f) noexcept;

// --- W1.6 spawn-report tail conversion (pure) ----------------------------------
//
// Converts the not-yet-realized tail of a JCSpawnSinkReport (entries
// [from, entries.size()), consumption order) into the JCSpawnReport batch
// shape JCSpawnBridge::realize_report consumes. One outcome per entry, in
// consumption order: a spawned entry carries its JCSpawnResult verbatim; a
// skipped/error entry carries the labelled skip reason and the structured
// error (never a result, never a fabricated actor). `from` beyond the entry
// count yields an empty report (the idempotent no-op the deferred-spawn
// growth path relies on: the sink report never clears, so each call realizes
// only the entries appended since the previous one). Pure: no Godot, no
// scene tree, deterministic.
[[nodiscard]] JCSpawnReport jc_spawn_sink_report_tail(const JCSpawnSinkReport &report,
                                                      std::size_t from) noexcept;

// --- W1.4 world archive index (pure) --------------------------------------------
//
// One bounded SARC entry reference of an opened archive: the record's index
// in ArchiveReader::table().records() plus the entry's stored name/range.
struct JCWorldAssetRef {
    std::size_t record_index = 0;
    std::string name; // the entry name as stored (full build path)
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
};

// The deterministic world asset index of an opened archive (W1.4): ONE walk
// of every pc.tab record's SARC entry table (header + entry table only —
// record payloads are never read whole), in pc.tab record order then entry
// order, collecting
//   - every `.blo` entry's complete bytes via the bounded entry read
//     (ArchiveReader::read_entry_bounded): the mapping inventory payload set
//     (reference parity: the scene index walks every container once); and
//   - the FIRST `.lod`/`.rbm`/`.cgd` entry per lowercased basename
//     (std::map, insertion-ordered first-wins): the asset-resolution index
//     the world assembler's basename lookups use. The first-wins rule
//     mirrors the JCArchiveAssetResolver's documented match order for
//     basename lookups (record order, then entry order); the full resolver
//     (path + case rules) remains the spawn realizer's path.
// Non-SARC/unreadable records are skipped and counted (the find_entries
// precedent); a bounded read failure skips that entry and is counted. Never
// fatal, never fabricates. Pure: no wall clock; deterministic in pc.tab
// order. Duplicate names within one record read the FIRST matching entry
// (the read_entry_bounded rule).
struct JCWorldArchiveIndex {
    // The `.blo` payloads, in (record, entry) order: entry name + bytes.
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs;
    // Lowercased basename -> first matching .lod/.rbm/.cgd entry.
    std::map<std::string, JCWorldAssetRef> assets;
    std::size_t records_walked = 0;
    std::size_t records_skipped = 0;
    std::size_t blob_read_failures = 0;
};

[[nodiscard]] JCResult<JCWorldArchiveIndex>
jc_build_world_archive_index(const ArchiveReader &reader);

} // namespace just_godot

namespace godot {

class Node;
class JCSpawnBridge;

// Godot-facing game bridge: one instance owns one heap JCGameSession plus the
// registered mission payloads. Stateful across calls (boot binds the session,
// register_mission/start_mission drive the flow, step_input/step_input_bytes
// advance the fixed clock). Every method returns structured results and never
// crashes: a rejected call is a {disposition: "error", error: {...}} Dictionary
// with the session state untouched.
//
// Result shapes (fixed field order; "error" is always the structured bridge
// shape {code, source, offset, reason, formatted}, empty on success):
//
// - boot/register/start/step/menu/slot results: {disposition, flow, error}
//   ("flow" is the session flow-state name after the call, "" when no
//   session exists; slot results also carry "not_wired": true while the save
//   surface is unwired).
// - step results additionally carry "snapshot": the phase-12 snapshot
//   Dictionary (below) on success.
// - snapshot(): {tick: int, flow: String, substates: int, player:
//   {position: [x, y, z], velocity: [x, y, z], grounded, stepped_up,
//   snapped_down, blocked}, anim: {...}, flight: {...}, water: {...},
//   command_state: {hud_visible, hud_subject, rico_vulnerable, ai_sighted,
//   movie_queue, movie_subject, movie_playing, enable_actor_requests,
//   enable_actor_applied, enable_actor_unresolved, actors_disabled},
//   sequence: {active, entry_index, tick, events,
//   actions, camera: {valid, name, matrix}, fade: {active, to_black,
//   alpha}}, mission: {active, outcome, outcome_name, complete_requested,
//   complete, failure_reason, objective_key, objective_text,
//   objectives_active, objectives_satisfied, objectives: [...], markers:
//   [...], counters: [...], movies: {queued, finished, outro}},
//   mission_active: bool, mission_state_hash: int,
//   objectives_active: int, objectives_satisfied: int,
//   current_objective_key: String, actors: int, chunk_live: int,
//   checkpoints_served: int, checkpoints_pending: int, state_hash: int,
//   agents: {managed, dead, over_budget, state_counts: [6], rows:
//   [{spawn_index, activity, activity_name, faction, faction_name, aim_yaw,
//   aim_pitch, moving, firing, health, anim_state, anim_state_name,
//   anim_time}], state_hash},
//   floating_bodies: {count, active, rows: [{spawn_index, active,
//   world_handle, position, rotation, linear_velocity, angular_velocity,
//   damp_val, sum_volume, ticks, state_hash}], state_hash}} — the
//   JCGameSnapshot fields as Variants, built from the session's live state
//   (hash values above 2^63-1 read as negative; equality is what matters).
//
// MAIN THREAD ONLY: the session is single-threaded and not reentrant; calling
// these methods from a worker thread, or from inside another call, is a
// contract violation.
class JCGameBridge : public RefCounted {
    GDCLASS(JCGameBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    JCGameBridge();
    ~JCGameBridge() override;

    // Boots the session (W0.2). install_root is the installation root the
    // content services read from (plan W1.1): when it is non-empty the
    // archive content service is opened from it (jc_game_content_effective_root
    // is NOT consulted here — game_root.gd resolves JC_GAME_ROOT before
    // booting) and the session's spawn-realizer resolver is attached before
    // any start_mission; an empty root keeps the boot-without-installation
    // contract (the session needs no assets). A failed content open never
    // fails boot — it is reported in the "content" field and the session
    // stays usable. Creates the session at the default spawn (0, 0) and
    // leaves the flow state at "boot" (menu_action("boot_complete") drives
    // Boot -> FrontEnd, W0.6). Returns {disposition, flow, install_root,
    // content, error}, where "content" is
    // {disposition: "ok"|"error"|"skipped", root, archive_directory,
    // record_count, arc_count, cache_key, error} ("skipped" for an empty
    // root). Errors (invalid_argument): already booted, or the session
    // creation failed (non-finite defaults are impossible; forwarded
    // verbatim). Never crashes.
    Dictionary boot(const String &install_root);

    // Registers one mission payload under a stable id (feeds start_mission
    // by id; see the header comment for why this is a byte map and not the
    // MissionCatalog). mission_id: non-empty and not already registered;
    // payload: a complete mission `.bl`-format payload. Parses once with
    // jc_parse_mission (fail fast) and stores the original bytes. Returns
    // {disposition, flow, error}. Errors: invalid_argument (empty id,
    // duplicate id, malformed payload — the parse failure passes through
    // unchanged). Nothing partial is stored on failure.
    Dictionary register_mission(const String &mission_id, const PackedByteArray &payload);

    // Starts the registered mission with this id (W0.2), or a shipped
    // catalog mission resolved from the opened archive (W12.1: the catalog
    // table names every shipped `.bl`; no per-mission code). Requires the
    // booted session in the "front_end" flow state. Misses are structured
    // errors (out_of_range, the id named in the reason) — never fabricated.
    // Returns {disposition, flow, error}; on success flow is "loading" (the
    // session's start_mission moves FrontEnd -> Loading; menu_action
    // ("loading_complete") then moves Loading -> Playing).
    Dictionary start_mission(const String &mission_id);

    // Starts one mission from raw payload bytes without registering an id
    // (the JCMissionBridge-style parse path: jc_parse_mission over the whole
    // payload). Same contract/returns as start_mission.
    Dictionary start_mission_bytes(const PackedByteArray &payload);

    // Advances ONE fixed tick with one quantized input frame (W0.2/W0.4/
    // W0.5). frame: {move_x, move_z, look_pitch, look_yaw: float,
    // action_bits: int} (missing/wrongly typed keys read as 0; see the header
    // comment). The frame is quantized (W0.4 seam) and handed to
    // session->step, which filters it through the W0.6 allowed-inputs table.
    // Requires the Playing flow state (stepping without a mission is safe
    // once Playing is reached: the tick advances, no mission state changes —
    // the session's test-9 semantics). Returns {disposition, flow, snapshot,
    // error}.
    Dictionary step_input(const Dictionary &frame);

    // GDScript-facing alias of step_input for the W0.4 live input bridge:
    // one Dictionary {move_x, move_z, look_pitch, look_yaw, actions} in,
    // quantization + session step out — GDScript never hand-packs bytes.
    // The action bitmask key reads "actions" FIRST, then "action_bits"
    // (step_input's historical key); every other key and contract is
    // identical. Bound to the same implementation (one method, two names).
    Dictionary step_input_dict(const Dictionary &frame);

    // Runs one packed replay (W4.1/W0.5) end to end: unpacks `frames` (the
    // jc_pack_input_frames 8-byte layout) and steps the session once per
    // frame with NO live input mixed in — the exact path the deterministic
    // route bot will use. Requires a booted session in the Playing flow
    // state (a structured error otherwise; nothing is stepped). A malformed
    // buffer is a structured malformed error before the first step. A step
    // rejection mid-run stops the run there (the session's state is the
    // post-failure state; the error names the failing frame index). Returns
    // {disposition, flow, frames_stepped, tick, state_hash, error}: tick and
    // state_hash are the session's values after the run (0/0 before the
    // first frame). Deterministic: identical bytes -> identical outputs.
    Dictionary run_replay(const PackedByteArray &frames);

    // Advances ONE fixed tick with one packed replay frame (8 bytes, the
    // jc_pack_input_frames layout; W0.5). Same contract/returns as
    // step_input. Errors (malformed): a length that is not exactly
    // kJCReplayFrameSize.
    Dictionary step_input_bytes(const PackedByteArray &frame);

    // The current snapshot Dictionary (see the class comment for the fields),
    // built from the session's live state. Before boot: a zeroed snapshot
    // with flow "" and state_hash 0 (never a crash).
    Dictionary snapshot();

    // W5.5: parses one mission CSV text table (the `.csv` shipped beside the
    // mission `.bl`, decoding-reference 8.1) and attaches it to the session so
    // the objective HUD resolves CObjective keys to English text. Content,
    // not simulation state (never hashed). Returns {disposition, entries,
    // error}; requires a booted session.
    Dictionary set_mission_text(const PackedByteArray &bytes);

    // The session's canonical 64-bit state hash as an int64 (0 before the
    // first step / without a session). Bit pattern preserved; equality is
    // what matters.
    int64_t state_hash();

    // --- W13.2 instrumentation ---------------------------------------------------

    // The deterministic instrumentation block (fixed field order):
    //   disposition: "ok" with a session, "inactive" without one;
    //   enabled: the session instrumentation switch;
    //   counters: {<canonical counter name>: int} in enum order;
    //   phase_ticks: {<phase name>: int} in phase order (WORK ticks, hashed);
    //   phase_wall_ms: {<phase name>: float} presentation-only, NEVER hashed;
    //   presentation_only: true (the marker for phase_wall_ms);
    //   physics_active_bodies / mission_state_hash: the snapshot gauges;
    //   state_hash: the diagnostics block's canonical hash;
    //   simulation_hash: the session's canonical hash (diagnostics excluded
    //   by construction, so it is identical with instrumentation on or off);
    //   report / presentation_report: the canonical text forms;
    //   content: {record_count, arc_count, cache_key, lookups, hits, misses,
    //   errors, bytes} from the archive content service (zeroed without it);
    //   error: structured, empty on success.
    Dictionary diagnostics_report();

    // Enables/disables passive instrumentation on the session. Returns false
    // without a session.
    bool diagnostics_set_enabled(bool enabled);

    // Feeds one counter by canonical name ("movie_queue_drops", ...) by
    // `delta`. Returns false for an unknown name, a negative delta, or no
    // session. Passive: never touches simulation state.
    bool diagnostics_note(const String &counter, int64_t delta);

    // Sets one phase's presentation-only wall time (milliseconds) by phase
    // name ("input", ...). Returns false for an unknown phase, a negative or
    // non-finite value, or no session. Never hashed.
    bool diagnostics_set_phase_wall_ms(const String &phase, double milliseconds);

    // --- W11.1 FMV seam ---------------------------------------------------------

    // The mission movie state for the FMV layer and tests: {disposition,
    // subject, playing, queue, tick, queued, finished, outro, rows, error}.
    // `subject`/`playing`/`queue` are the snapshot command-state read-outs
    // (the last queued movie identifier and whether playback is requested);
    // `queued`/`finished`/`outro` are the MissionFlow movie lifecycle
    // counters; `rows` lists every CGuiFMVObject row (object_index, playing,
    // play_count) in definition order. "inactive" with a zeroed shape when no
    // mission runs (never a crash).
    Dictionary movie_state();

    // W11.1: reports the FMV player's end (skipped: the skip input ended it
    // early) to the mission owner. The MissionRuntime feeds the playing
    // movie's authored stop/skip token back through the VM, so the flow sees
    // the playing -> stopped edge and the movie's end events fire. The movie
    // layer never calls this itself (it only emits a signal); game_root.gd
    // forwards the report. Returns {disposition, subject, token, origin,
    // skipped, found, commands, playing, queued, finished, error}; an
    // idempotent ok no-op when no movie plays, a structured error without a
    // session or mission.
    Dictionary movie_finish(bool skipped);

    // The session flow-state name after the last call ("boot", "front_end",
    // "loading", "playing", "complete", "failed"); "" before boot.
    String flow_state();

    // True once boot() has created the session.
    bool booted();

    // --- W1.1 archive content services -----------------------------------------

    // Opens (or re-opens) the archive content service (W1.1). root: an
    // explicit install root, or "" to fall back to JC_GAME_ROOT; when
    // neither resolves, a structured invalid_argument error (nothing is
    // opened). Requires a booted session in the Boot or FrontEnd flow state:
    // the session binds the spawn realizer to the resolver at start_mission
    // (the attach contract: before start_mission), so re-opening mid-mission
    // is rejected and the live realizer's resolver can never dangle. A
    // successful open replaces the previous content and re-attaches the
    // resolver; a failed open keeps the previous content (state untouched).
    // Returns {disposition, flow, root, archive_directory, record_count,
    // arc_count, cache_key, error} (fixed field order; zeroed on error).
    Dictionary content_open(const String &root);

    // True once content_open() (or boot() with a resolvable root) has opened
    // the content service.
    bool content_ready();

    // Name -> bytes through the opened content service (W1.1 lookups: record
    // order then entry order, first match wins). An empty PackedByteArray
    // means miss, not-open or a lookup error — never a crash; use
    // content_has()/content_info() for the structured picture.
    PackedByteArray content_resolve(const String &name);

    // True when at least one archive entry matches `name` (false while not
    // open).
    bool content_has(const String &name);

    // W3.4: pc.tab record id -> bytes through the opened content service
    // (the narrow additive record-id lookup of JCGameContent::resolve_record):
    // raw pc.tab records are opaque ids with NO entry name, so name
    // resolution cannot reach them (rico_pc.skl = record 0x1a769b65,
    // decoding-reference section 3.1). An empty PackedByteArray means miss,
    // not-open or a lookup error — never a crash. Additive: the existing
    // name-based surface is unchanged.
    PackedByteArray content_resolve_record(int64_t id);

    // W4.4: pc.tab record id + SARC entry name -> bytes through the opened
    // content service (JCGameContent::resolve_sarc_entry). An empty
    // PackedByteArray means miss, not-open or a lookup error — never a crash
    // (the same convention content_resolve documents). The consumer is the
    // W4.5 parachute clip playback wiring (the clip SARC record 3684687211).
    // Additive: the existing surface is unchanged.
    PackedByteArray content_resolve_sarc_entry(int64_t id, const String &entry_name);

    // The deterministic package cache key in canonical "0x" + 16 hex form
    // ("" while not open).
    String content_cache_key();

    // The content diagnostics census: {ready, root, archive_directory,
    // record_count, arc_count, cache_key} (the shared archive_info shape;
    // the SARC entry count is skipped — ArchiveReader does not expose it).
    Dictionary content_info();

    // --- W2.4 water t3 texture resolution ---------------------------------------

    // Resolves + decodes the water t3 detail texture (record 2815089603,
    // docs/decoding-reference.md section 5.5: 128^2 A8R8G8B8 one mip) through
    // the opened content service and the pure jc_water_detail_level0 resolver
    // (DDS container or raw A8R8G8B8 — the same record-id resolution pattern
    // the W2.2 terrain detail resolver applies). Main-thread only (creates
    // Godot image/texture resources). Returns {disposition, texture,
    // record_id, container, width, height, reason}: "resolved" + texture on
    // success; "skipped" without a content service (the caller stands the
    // diagnostic checker in — never a crash, never fabricated bytes);
    // "error" with the structured reason on a lookup/decode failure.
    Dictionary water_detail_texture();

    // --- W14.12 (C1) per-camera water clipmap ------------------------------------

    // Builds the decoded section 5.5 water clipmap for one eye from the
    // terrain plan attached to the session (load_terrain_global /
    // load_terrain_for_rect must have run): the 8x8 window per level 5..12,
    // the finer-level ownership cut, the centre/corner sea mask and the
    // 112 m N=17/N=5 split, then the serpentine strip mesh. `level_m` is the
    // WORLD water level (70, kJCTerrainWaterLevelMeters); `scene_origin_y` is
    // the mission world assembly's source origin Y (0.0 = the global sea
    // level fallback). The sea mask compares the scene-local ground height
    // (world height - scene_origin_y) with `level_m - 0.2`, the captured
    // reference comparison. Returns the fixed-key Dictionary
    // {disposition, reason, level_m, scene_origin_y, scene_local_level_m,
    // anchor:[x,z], tile_count, high_tiles, low_tiles, real_triangles,
    // strip_primitives, hash, mesh_hash, vertices (PackedVector3Array),
    // indices (PackedInt32Array strip), tiles (Array of per-tile
    // Dictionaries), provenance, note}. disposition is "ok", "skipped"
    // (no terrain attached / empty plan) or "error". Deterministic;
    // read-only; no wall clock.
    Dictionary water_clipmap_plan(double eye_x, double eye_y, double eye_z, double level_m,
                                  double scene_origin_y = 0.0);

    // --- W8.3 water contact particle textures ----------------------------------

    // Resolves + decodes one water contact particle atlas by shipped record id
    // through the opened content service (docs/decoding-reference.md section
    // 5.9 atlas identities: water_ring.dds 2679611970, particle_water.dds
    // 662255893, bubble.dds 4190819503) with the shared jc_decode_image DDS
    // path. `source_name` only labels the atlas in errors. Main-thread only
    // (creates Godot image/texture resources). Returns {disposition, texture,
    // record_id, source, width, height, mip_count, reason}: "resolved" +
    // texture on success; "skipped" without a content service or when the
    // record is absent (the caller uses the labelled native fallback);
    // "error" with the structured reason on a decode failure.
    Dictionary water_particle_texture(int64_t record_id, const String &source_name);

    // --- W1.3 terrain world mesh + collision ------------------------------------

    // Builds the WHOLE-ISLAND terrain (docs/playability-plan.md W1.3):
    // resolves the GlobalHeights record (672811098) from the opened content
    // service, builds the deterministic TerrainWorldPlan (src/runtime/
    // world_terrain.hpp: byte-quantized collision heightfield per decision
    // D1, drawn u16 patch request, water level 70), attaches the plan to the
    // session (the collision body when a physics world is attached — the
    // bridge owns none today, so the plan is stored and "terrain" reports
    // attached=false; W4.3 attaches the world before this call for collision)
    // and materializes the drawn ArrayMesh through JCTerrainBridge from the
    // same heightfield bytes. Requires boot() + an opened content service.
    // The GlobalTerrainData chunk DECODE (DXT1/DXT5 textures) is W2.2 — this
    // call never reads record 1335310099. Returns {disposition, flow, plan,
    // mesh, terrain, error}; "plan" is the fixed-order plan Dictionary
    // (heightfield summary, collision layout + byte hash, drawn patch
    // request, rect, chunk list, water_level, canonical_hash), empty when
    // the plan build itself failed (a later mesh/attach failure still
    // reports the plan); "mesh" is the ArrayMesh or null; "terrain" is
    // {attached: bool, body: int} (body is kJCTerrainNoBody as -1 in the
    // Dictionary when no physics world was attached). Errors (structured):
    // out_of_range (the record is absent), malformed (the heights payload),
    // invalid_argument (no content service; the session's own rejections).
    // Never crashes; a mesh-build failure is reported, not fatal.
    Dictionary load_terrain_global();

    // Same as load_terrain_global but scoped to one explicit terrain-sample
    // rect (MissionTerrainRect, W1.2: the caller supplies it from the
    // MissionWorldMapReport's terrain rect; the bridge never walks the .blo
    // inventory itself — W1.4 owns mission scene assembly). The rect scopes
    // the drawn patch + the GlobalTerrainData chunk ENUMERATION (indices +
    // world spans only; the chunk decode is W2.2); the collision heightfield
    // stays whole-island (one Jolt body, the decoded grid is one record).
    // Rect components: 0..511 inclusive with first <= last per axis
    // (validated BEFORE the content check — an invalid rect is a structured
    // invalid_argument even without an installation; inverted rects are
    // rejected, not swapped: explicit caller input). Returns the same shape
    // as load_terrain_global.
    Dictionary load_terrain_for_rect(int64_t first_x, int64_t first_z, int64_t last_x,
                                     int64_t last_z);

    // --- W1.4 mission world assembly --------------------------------------------

    // Builds one mission's world (docs/playability-plan.md W1.4 + W1.4b):
    // resolves the registered mission definition, maps it to its world scene
    // over the FULL archive `.blo` inventory (jc_map_mission_world, reference
    // parity), resolves the primary `.blo` + the mission-scoped extras and
    // the sibling `.cgd` descriptors (the A3M19 fallback rule / attach-table
    // rule from the mapping report), resolves every referenced `.lod`/`.rbm`
    // by basename through ONE bounded archive walk, builds the scene graph
    // through JCWorldAssembler::build_mission_world_scene, loads the terrain
    // through the W1.3 path with the mapping report's terrain rect (one call
    // yields scene + terrain) and collects the mission's spawn points (root
    // order — the same object order the mapping scored).
    //
    // Requires boot() + an opened content service + the mission registered
    // (register_mission). MAIN THREAD ONLY (creates scene nodes).
    //
    // Returns {disposition, provenance, flow, mapping_report, root, plan,
    // scene_hash, spawn_points, terrain, skips, seams, error} (fixed field
    // order):
    //   "disposition":  "ok" when the scene root was built (per-record and
    //                   per-container skips are reported, not failures),
    //                   "skipped" when the call is valid but no scene could
    //                   be built (the primary payload is missing — the
    //                   reference treats a missing primary as fatal, this
    //                   seam reports it and keeps the call total), "error"
    //                   for call-level rejections;
    //   "provenance":   "decoded" when the scene was built, else "";
    //   "root":         the Node3D "MissionWorld" or null;
    //   "mapping_report": the jc_mission_world_map_report fields (scene,
    //                   fallback, note, match, terrain rect, attach plan,
    //                   cgd fallback decision, report_text, canonical_hash);
    //   "plan"/"scene_hash": the assembler's combined plan + hash;
    //   "spawn_points": {total, agents, vehicles, objects, deferred, points}
    //                   — one entry per spawn point in root order (object
    //                   index, kind, template reference, deferred flag,
    //                   transform position/yaw, trigger tokens);
    //   "terrain":      {disposition "ok"/"error"/"absent", error, plan,
    //                   node, attached, body, collision_body} (+ "reason"
    //                   when the rect is invalid) — the W1.3 plan + session
    //                   attach + the drawn patch node under the root when
    //                   it built;
    //   "skips":        one {what, name, reason} Dictionary per bridge-level
    //                   skip (missing primary/extras payload, missing .cgd,
    //                   terrain failure);
    //   "seams":        the labelled unwired seams with their owners
    //                   (static boxes, mission-start teleport, despawn);
    //   "error":        empty on success.
    //
    // SEAMS (documented, never fabricated): static collision boxes for
    // placed instances are NOT added (owner: the collision/physics increment
    // — capsule_controller.hpp names RBMDL-AABB proxies as a later increment
    // and the box pool has no removal API, so a rebuild would duplicate);
    // the mission-start teleport is NOT applied (the reader decodes no start
    // position — owner: W5 mission tokens; the W4.3 apply_teleport seam and
    // the session's create()-time spawn stand); session-side despawn is NOT
    // wired (owner: W5/W6 — no decoded despawn producer; the bridge's
    // JCSpawnBridge::despawn_actor(handle) passthrough stands).
    Dictionary build_mission_world(const String &mission_id);

    // --- W10 audio (docs/playability-plan.md W10.1-W10.4) -----------------------
    //
    // Landed: bank -> AudioStreamWAV (W10.1), director bus routing + per-frame
    // event flush with the dialogue FIFO / music switch (W10.2), listener sync
    // and the decoded attenuation -> Godot parameter mapping (W10.3), and
    // name-resolved mission dialog/music mappings registered at mission start
    // (W10.4). Documented seams: the decoded rolloff has no Godot parameter
    // (only min/max map); 3D emitter positions come from the caller (mission
    // commands carry none); weapon/explosion cues wait for the W6 combat
    // producers and vehicle/water cues for W7/W8 (no command-stream producer
    // yet); `.sab` slot-index streaming from the archive is the remaining
    // content seam (`.sob` files load automatically, `.sab` banks explicitly).

    // Loads one shipped audio bank into the bridge's library by content name
    // (a `.sab` CSW2 sample bank or a `.sob` CTF2 sound-object file). Banks
    // must be loaded before the first audio_play/audio_poll/start_mission:
    // the library is then locked (its spans back the director's provider).
    // Returns {disposition: "ok"|"miss"|"error", kind: "sab"|"sob"|"",
    // label, bytes, sab_banks, sob_files, samples, objects, playable_objects,
    // error}. A content miss is a structured "miss"; a parse failure passes
    // its JCError through.
    Dictionary audio_load_bank(const String &name);

    // Loads every `.sob` sound-object entry of the opened installation
    // (walking the archive's SARC entry tables; `.sob` files are small). This
    // makes `.sob` names resolvable without knowing file names. `.sab`
    // sample banks stay explicit (a full bank can be hundreds of MB; the
    // slot-index streaming path is the documented W10 seam).
    // Returns {disposition, loaded, skipped, error}.
    Dictionary audio_load_sobs();

    // Injects raw bank bytes (synthetic fixtures in tests/packaging). Same
    // parse and same lock rules as audio_load_bank; `label` only names the
    // source in the census. Returns the audio_load_bank shape.
    Dictionary audio_inject_bank(const String &label, const PackedByteArray &bytes);

    // The loaded-library census: {locked, sab_banks, sob_files, samples,
    // bytes, objects, playable_objects, slots, names}.
    Dictionary audio_bank_census();

    // Binds the scene nodes the audio bridge parents players under: the 2D
    // Audio node (reuses its Sfx/Music/Dialogue children when present) and
    // the 3D world root (the AudioStreamPlayer3D pool). One binding per
    // bridge lifetime; both may be null (playback then configures streams
    // only, which keeps headless tests device-free).
    Dictionary audio_attach(Node *audio_root, Node *world_root);

    // Plays one request through the AudioDirector (the single audio seam).
    // request keys: name (String) OR bank_slot (int) + sample_index (int);
    // bus ("sfx"|"music"|"dialogue"|"master"), priority (int), loop (bool),
    // dimension ("world_3d"|"ui_2d"), attenuation {min, max, rolloff},
    // position (Vector3, world_3d voices only). Returns
    // {disposition: "ok"|"miss"|"error", voice_id, sound_name, bus,
    // dimension, rate, channels, frames, duration_ticks, stream, player,
    // poll, error}. "miss" is an out_of_range resolution failure (never a
    // crash). `poll` is the audio_poll() result of the flush this play ran
    // (empty on miss/error), so the caller can read its started/queued/
    // skipped/retired counts.
    Dictionary audio_play(const Dictionary &request);

    // Flushes AudioDirector events emitted since the previous call into the
    // Godot players: starts streams for voice_started, retires players on
    // completion/reclaim/stop, and pulls each bus's FIFO queue (dialogue
    // queue; music is replace-in-place). Called once per rendered frame by
    // game_root.gd. Returns {disposition, started, retired, queued, skipped,
    // lost, active_2d, active_3d, queued_total}.
    Dictionary audio_poll();

    // Stops every active voice through the director (stop_voice per voice in
    // voice-id order), flushes the resulting events and clears the queues.
    Dictionary audio_stop_all();

    // Stores the listener transform (game_root.gd syncs it from the camera
    // basis every frame). 3D voices without an authored position use the
    // listener position; the returned Dictionary reports the position.
    Dictionary audio_set_listener(const Transform3D &transform);

    // The audio state for tests/UI: {director: {tick, voices, play_count,
    // completed_count, reclaimed_count, stopped_count, events_emitted,
    // state_hash}, cache: {size, hits, misses}, streams, players:
    // {two_d, three_d, music}, queues: {two_d, three_d}, event_cursor,
    // listener: {x, y, z}, mappings_registered}.
    Dictionary audio_state();

    // --- W1.6 spawn orchestration -------------------------------------------------

    // Realizes the session's not-yet-realized spawn outcomes into actor
    // nodes (docs/playability-plan.md W1.6): pulls the session's
    // JCSpawnSinkReport (the spawn sink's collected report — present spawns
    // from start_mission plus every deferred spawn fired through
    // process_token since), converts the tail appended after the previous
    // call into a JCSpawnReport batch and hands it to the owned
    // JCSpawnBridge::realize_report (actor nodes under `parent`).
    //
    // IDEMPOTENT: the sink report never clears, so the bridge tracks the
    // realized entry count and realizes only the new tail — calling this
    // after every trigger-token drain realizes each outcome exactly once;
    // a call with nothing new is an "ok" no-op. A report that SHRANK (a new
    // mission replaced the sink) resets the count. Without a spawn path
    // (no resolver attached at mission start: no report exists) the result
    // is a structured "skipped", never an error and never a crash.
    //
    // Requires boot(). parent: optional Node the actor nodes are added to
    // (default none — the owned actor bridge keeps them until despawned or
    // parented). MAIN THREAD ONLY (creates scene nodes).
    //
    // Returns {disposition, flow, tick, report_total, realized_before,
    // realized_new, spawned_count, skipped_count, node_count, error_count,
    // outcomes, reason, error}: the realized_* fields count sink entries
    // (the disposition is "skipped" with an empty outcome list and a
    // "reason" when no spawn report exists, and "ok" with realized_new 0
    // when nothing is new).
    Dictionary realize_pending_spawns(Node *parent = nullptr);

    // --- W6 combat (docs/playability-plan.md W6.2) -----------------------------
    // Configures the player combat loadout. On first use it loads the shipped
    // weapon table from the opened content service (jc_load_weapon_table over
    // its archive directory), attaches it to the session and applies the
    // loadout. weapon_ids: weapon ids in slot order; an EMPTY array selects
    // the native default loadout (the first three fireable rows in document
    // order — a native policy over decoded rows, no invented names).
    // Requires boot(). Returns {disposition: "ok"|"skipped"|"error",
    // weapons, loadout, error}; "skipped" when no installation content is
    // open (combat stays disabled). The snapshot's "combat" block carries the
    // resulting state. MAIN THREAD ONLY (opens the archive reader).
    Dictionary configure_combat(const Array &weapon_ids);

    // --- W6.4 AI content (docs/playability-plan.md W6.4) -----------------------
    // Decodes one AI asset by record name and converts it to a Godot Resource.
    // The stem rule matches the reference: the basename without directory or
    // extension, then the suffix (.fsm / .bfsm / .spg); the archive matches
    // basenames against full build paths case-insensitively, first match wins.
    // Requires an opened content service (content_open or boot()).
    //
    // Returns the uniform shape {disposition: "ok"|"miss"|"error", name,
    // entry, matches, resource, report, error}:
    // - "ok": resource is a JCBehaviourGraph (load_fsm: authored graph;
    //   load_bfsm: cooked graph, aligned to the authored same-stem graph when
    //   it is shipped) or a JCNavGraph (load_ai_graph); report carries the
    //   counts, canonical hashes and the alignment outcome.
    // - "miss": no archive entry matches the candidate (resource null).
    // - "error": no content service, empty name, or a decode failure (the
    //   structured error names the source and reason).
    // MAIN THREAD ONLY (creates Godot resources).
    Dictionary load_fsm(const String &name);
    Dictionary load_bfsm(const String &name);
    Dictionary load_ai_graph(const String &name);

    // Same decoders over caller-supplied bytes (no content service needed;
    // used by the headless GDScript tests with synthetic payloads). Returns
    // the same shape with entry empty and matches 0. decode_bfsm performs no
    // authored alignment (there is no authored graph to align to).
    static Dictionary decode_fsm(const PackedByteArray &bytes, const String &name);
    static Dictionary decode_bfsm(const PackedByteArray &bytes, const String &name);
    static Dictionary decode_ai_graph(const PackedByteArray &bytes, const String &name);

    // --- W1.5 chunk streaming (docs/playability-plan.md W1.5) -------------------

    // Starts the chunk-streaming stack for the current session (the W1.5
    // adapter): creates the owned JCStreamingBridge (src/extension/
    // streaming_bridge.hpp), configures it with the opened content service's
    // archive reader + resolver and the production JcChunkStreamerConfig
    // (jc_stream_production_config), and attaches its streamer to the session
    // (phase 2 advances it every step). parent: the Node3D the chunk nodes
    // are added under (game_root passes the mission world root; null keeps
    // them unparented and owned by the bridge). IDEMPOTENT: an active stack
    // is torn down (streamer detached, nodes freed) and re-armed.
    //
    // Requires boot(). Without an opened content service the call is a
    // structured "skipped" (streaming needs the terrain chunk record; never
    // fabricated). MAIN THREAD ONLY (creates scene nodes).
    //
    // Returns {disposition, bridge, config, stats, error}: "ok" with the
    // bridge object (JCStreamingBridge — drain/stats surface) and the active
    // config; "skipped" (no content service) with an empty bridge; "error"
    // for call-level rejections (no session).
    Dictionary start_streaming(Node *parent);

    // Stops the chunk-streaming stack (detaches the streamer from the
    // session, frees the chunk nodes, clears the pending queue). Idempotent:
    // without an active stack it is an "ok" no-op. Call BEFORE freeing the
    // parent node (the bridge frees its nodes against it). MAIN THREAD ONLY.
    //
    // Returns {disposition, was_active, error}.
    Dictionary stop_streaming();

    // The active streaming bridge (null when no stack is active). The script
    // surface: drain_pending/set_player_cell/stats/push_observer_event live
    // on JCStreamingBridge (game_root.gd drives them per rendered frame).
    // Returned as a RefCounted pointer (the Variant keeps its own reference;
    // the bridge member keeps the stack alive until stop_streaming()).
    RefCounted *streaming_bridge() const { return streaming_.ptr(); }

    // --- save slots (W11.6) ---------------------------------------------------

    // Configures the slot home (the Godot caller passes the globalized
    // `user://` directory: slots NEVER live inside the installation). Stores
    // the path for every later slot call; the directory is created on the
    // first save. Empty path clears the configuration (slot calls then report
    // save_directory_not_configured). Returns
    // {disposition, directory, error}. Never fails (the store validates the
    // path per operation).
    Dictionary configure_save_directory(const String &directory);

    // The configured slot directory ("" when unset).
    String save_directory() const;

    // Saves the current session state to one slot. The metadata is
    // deterministic session data: the started mission id ("" for the bytes
    // path), the current objective key, the caller label (empty -> "Slot N")
    // and the session tick. Returns {disposition, flow, slot, metadata,
    // error}; "metadata" is the fixed-order summary Dictionary on success.
    // Errors (invalid_argument unless the slot store forwards one):
    // save_directory_not_configured, no session, invalid_slot, the save
    // system's validation reasons, slot_write_failed.
    Dictionary save_slot(int64_t slot, const String &label = String());

    // Loads one slot into the running session through the save system's
    // restore gate (restore_enabled is set here because a user load is an
    // explicit request; wrong-backend/wrong-mission sets still fail closed).
    // When no mission is running and the slot names a registered mission id,
    // the bridge starts that mission (flow FrontEnd -> Loading -> Playing)
    // first: the cross-process path (fresh bridge + registered payload +
    // slot load). Returns {disposition, flow, slot, metadata, records,
    // error}. Errors: save_directory_not_configured, no session,
    // slot_not_found, the slot-format reasons, the restore gate/format
    // reasons, or a mission that is not registered.
    Dictionary load_slot(int64_t slot);

    // Lists the configured slot directory: {disposition, directory, slots:
    // Array[Dictionary] (ascending slot index, each {slot, mission, label,
    // objective, tick, payload_size, payload_hash}), invalid_slots:
    // Array[int], error}. A missing directory lists empty. Errors:
    // save_directory_not_configured, invalid_directory, slot_read_failed.
    Dictionary list_slots();

    // Deletes one slot file: {disposition, flow, slot, removed, error}.
    // Errors: save_directory_not_configured, invalid_slot, slot_read_failed.
    Dictionary delete_slot(int64_t slot);

    // Applies one menu action to the session flow (W0.2/W0.6). action: a
    // jc_game_event_name name ("boot_complete", "start_loading",
    // "loading_complete", "mission_complete", "mission_failed",
    // "to_front_end"). Unknown names are structured invalid_argument errors;
    // a state that does not accept the event forwards the session's
    // rejection verbatim. Returns {disposition, flow, error}.
    Dictionary menu_action(const String &action);

    // Replaces the session sub-state mask (W0.6 bits: fmv / paused /
    // save_load_modal; unknown bits are ignored by the session). The UI driver
    // mirrors the save/load modal bit here. Returns {disposition, flow,
    // substates, error}. Errors (invalid_argument): boot() has not run.
    Dictionary set_substates(int64_t mask);

    // --- static replay helpers (W0.5; pure seam exposure) ----------------------

    // Quantizes one input sample and packs it into the 8-byte replay frame
    // layout (the same bytes jc_pack_input_frames writes). Pure.
    static PackedByteArray pack_input_frame(float move_x, float move_z, float look_pitch,
                                            float look_yaw, int64_t action_bits);

    // Unpacks one 8-byte replay frame into the step_input Dictionary shape
    // (axes decoded to [-1, 1] floats, action_bits int). Errors (malformed):
    // a length that is not exactly kJCReplayFrameSize. Pure.
    static Dictionary unpack_input_frame(const PackedByteArray &bytes);

    // --- W11.1 FMV manifest/timing exposure (pure seam) -----------------------

    // Parses + validates one converted-movie metadata.json (the
    // jc_parse_fmv_manifest_json + jc_validate_fmv_manifest contract) and
    // returns {disposition, manifest, error}. The manifest Dictionary is the
    // fixed-order summary: schema_version, source_path, source_hash,
    // frame_width, frame_height, frame_count, fps_num, fps_den,
    // duration_seconds, mission_steps (jc_mission_steps_for_duration),
    // video_output_name, video_size, video_content_hash, ffmpeg_version,
    // backend ("" = video container, "frames" = codec-free JPEG sequence),
    // frame_hashes (frames backend: one u64 per frame, in order),
    // audio_tracks (source_index, output_name, sample_rate, channels, size,
    // content_hash) and canonical_hash. u64 hashes cross as int64 bit
    // patterns (equality is what matters). Malformed JSON attaches the
    // structured error and an empty manifest.
    static Dictionary fmv_manifest_summary(const String &metadata_json);

    // jc_mission_steps_for_duration over the bridge: round(duration * 120),
    // ties away from zero; non-finite/negative durations clamp to 0.
    static int64_t fmv_mission_steps(double duration_seconds);

    // jc_fmv_frame_due_wall_time over the bridge: wall_start + frame * den /
    // num. Negative or oversized integers clamp into the uint32 fields.
    static double fmv_frame_due_wall_time(int64_t frame, int64_t fps_num, int64_t fps_den,
                                          double wall_start);

    // jc_fmv_playback_decode_next over the bridge: {frames_decoded,
    // finished} after decoding one presentation frame of a manifest with
    // frame_count frames. Never touches the mission clock.
    static Dictionary fmv_decode_next(int64_t frames_decoded, int64_t frame_count);

    // --- W4.2 camera seam exposure (pure; constants stay single-sourced) ------

    // The desired camera position (jc_camera_desired_position through the
    // bridge — the player_controller.hpp kJCCamera* constants are never
    // redefined on the GDScript side). player_reference: the player point
    // the camera poses around (the snapshot player position, the capsule
    // centre); yaw/pitch in radians (pitch positive orbits the camera up,
    // clamped to ±kJCCameraMaxPitch); first_person selects the eye variant
    // (kJCCameraFirstPerson*). Presentation only: the result never enters
    // the simulation. Non-finite inputs return a non-finite Vector3 (the
    // pure seam's total contract; the rig guards its own inputs).
    static Vector3 camera_desired_position(Vector3 player_reference, float yaw_radians,
                                           float pitch_radians, bool first_person);

    // The decoded/native camera constants in one Dictionary (fixed field
    // order — the single-source exposure for the rig's segment composition
    // and FOV-free fallbacks): up, back, side, first_person_up,
    // first_person_back, segment_margin, min_distance, eye_pull,
    // bounded_push, max_pitch. Labelled native composition (see the pure
    // seam's contract).
    static Dictionary camera_constants();

    // W6.2: the native decoded `soundfireid` -> shipped one-shot family name
    // mapping (combat.hpp jc_weapon_fire_sound_name). Empty when the id has no
    // evidenced family; the caller labels the skip. Presentation helper only.
    static String weapon_fire_sound_name(int64_t sound_fire_id);

    // --- W2.1 material plan exposure (pure seam; deterministic) ---------------

    // The W2.1 family -> shader mapping table as a Dictionary for tests/UI
    // (JCMaterialBuilder::material_plan, docs/decoding-reference.md section
    // 5.7 evidence): "families" maps each canonical family name to
    // {shader, blend_policy, blend_provenance, cutoff, vertex_color_flags
    // {color0, color1, color3, basis}, env_cube, normal_slot, provenance,
    // note}; "fallback_families" lists the shader-less rows (StandardMaterial3D
    // fallback); "family_count"/"mapped_count" size the table; "hash" is the
    // canonical jc_material_plan_table_hash(). Each family also carries its
    // W2.8 "pass" policy. Pure and deterministic.
    static Dictionary material_plan();

    // --- W13.1 static prop batching report (pure seam; deterministic) --------

    // Plans static prop batches over parallel instance arrays: `families`
    // (the shared-mesh key per prop), `lod_levels` (the decoded .lod chain
    // length; 0 = no chain) and `distances` (metres to the player/camera).
    // The arrays must have equal length; every value is validated (negative
    // LOD counts and distances read as 0, budget floors at 1). The returned
    // fixed-order Dictionary:
    //   disposition, error,
    //   families: Array of {family, instances, batches, lod_levels: Array}
    //             (first-seen order),
    //   groups: Array of {family, lod_level, batch, instances, first_item,
    //           items: Array[int]} (attach order = ascending batch; `items`
    //           are the caller's item indices in order),
    //   batch_count, batched_instances, single_instances, flushed_batches,
    //   dropped_batches, dropped_instances, item_count,
    //   batched_triangles, single_triangles,
    //   lod_bands: Array [near_m, far_m],
    //   lod_threshold_provenance: "native",
    //   budget: {max_instances_per_batch, max_batches},
    //   stats: {meshes, draws, triangles, dropped_instances, plan_hash},
    //   plan_hash.
    // The grouping/budget rule is just_godot::jc_plan_prop_batches
    // (src/extension/streaming_bridge.hpp); the LOD selection is
    // jc_prop_lod_level_index (native distance bands over the decoded chain).
    // triangle_counts (W13.2) is the optional per-item geometry census fed
    // into the plan's triangle totals (empty = unknown, all zero).
    static Dictionary
    prop_batch_plan_report(const PackedStringArray &families, const PackedInt32Array &lod_levels,
                           const PackedFloat32Array &distances,
                           int64_t max_instances_per_batch = 1024, int64_t max_batches = 0,
                           const PackedInt64Array &triangle_counts = PackedInt64Array());

    // The W2.8 pass/alpha policy report (JCMaterialBuilder::pass_policy_report,
    // docs/decoding-reference.md sections 5.7/2.4/5.6 evidence): per-family
    // blend/depth/cull/sort/priority/winding policy with provenance, the
    // shader render_mode readback, runtime-applied vs deferred shader-level
    // lists, the jc_shadow_mask caster policy and the no-.gdshader-edits
    // assertion. Pure and deterministic.
    static Dictionary material_pass_policy_report();

    // --- W2.2 terrain render report exposure (pure seam; deterministic) --------

    // The W2.2 terrain render report as a Dictionary for tests/UI
    // (JCMaterialBuilder::terrain_render_report; docs/decoding-reference.md
    // sections 5.1/5.2/5.3/5.6/5.7/5.10 evidence): "families" maps each
    // terrain family name (Terrain, TerrainDetailHighEnd) to {shader,
    // blend_policy, blend_provenance, provenance, note, texture_slots,
    // vertex_color_flags {color3, color4}, constants, per_chunk_textures,
    // chunk_uv_denominator, detail_overlay, uniform_gaps}; "family_count"/
    // "mapped_count" size the table; "hash" is the canonical
    // jc_terrain_plan_table_hash(); "sun" carries the decoded §5.2 sun, the
    // native §5.10 sky constants and the DirectionalLight3D setup (the W2.3
    // seam); "layer_channel_offsets" is the §5.3 table. Loads only the two
    // terrain shaders. Pure and deterministic.
    static Dictionary terrain_render_report();

    // --- W2.3 sky setup + W2.4 water report exposure (pure seams) ---------------

    // The W2.3 sky/atmosphere setup report as a Dictionary for tests/UI
    // (JCMaterialBuilder::sky_setup_report; docs/decoding-reference.md
    // section 5.10 evidence): "constants" (the native §5.10 set), "fog" (the
    // §5.10 law at the pinned native inputs + the Godot FOG_MODE_DEPTH
    // begin/end/curve landing), "sky_material" (the ProceduralSkyMaterial
    // colour mapping), "ambient" (the source + colour), "directional_light"
    // (the setup + the -Z emission basis) and "gaps" (the representability
    // notes: sun disc/glow, the per-normal ambient mix, the gradient law).
    // Loads no shaders. Pure and deterministic.
    static Dictionary sky_setup_report();

    // --- W9.1 HUD data/art exposure ---------------------------------------------

    // The HUD data/art plan report (src/runtime/hud_plan.hpp and
    // src/extension/hud_art_bridge.hpp): the element table with per-field
    // provenance, the decoded gui_pc.bl records (minimap layout, 25
    // CGuiMapIconType rows, GUI object asset references), the parsed `.abc`
    // font metrics and the art resolution dispositions (present/missing,
    // placeholder policy) plus the canonical plan hash. Works without content:
    // the pure table is reported with every art reference missing.
    Dictionary hud_plan();

    // The HUD art resources Dictionary: decodes every referenced texture and
    // both bitmap fonts from the opened content service into ImageTextures and
    // FontFiles; a missing or undecodable entry becomes a labelled placeholder
    // texture. "skipped" without content. Creates Godot resources: MAIN
    // THREAD ONLY, headless-safe.
    Dictionary hud_art();

    // --- W11.2/W11.5 front-end exposure -----------------------------------------

    // The front-end plan report (src/runtime/frontend_plan.hpp and
    // src/extension/frontend_art_bridge.hpp): the nine menu pages with the
    // shipped frontend_pc.bl anchors/titles/hints/rows, the frontend.csv
    // string join, per-field provenance, the class census and the canonical
    // plan hash. Works without content: every page is then a labelled native
    // composition.
    Dictionary frontend_plan();

    // The front-end art resources Dictionary: the shipped menu textures and
    // the two bitmap fonts (font_pda, font_pda_small) built from their `.abc`
    // sidecars. Copy selection is the reference rule (largest decoded pixel
    // area wins; the chosen record id/payload size/decoded hashes are
    // reported). "skipped" without content. Creates Godot resources: MAIN
    // THREAD ONLY, headless-safe.
    Dictionary frontend_art();

    // One navigator event over the front-end plan, state Dictionary in and
    // out ({page, selected, slot_mode, quit}). event: up/down/left/right/
    // accept/back. dynamic_rows: runtime rows of the SaveLoad/Missions pages.
    // Pure; no session state is touched.
    Dictionary frontend_navigate(const Dictionary &state, const String &event,
                                 int64_t dynamic_rows = 0);

    // The full shipped mission catalog ids (W12.1): every row of the single
    // table source in ascending id order, followed by explicitly registered
    // ids that the table does not carry (bridge map order, deterministic).
    // The front-end Missions page and the W11.5 next-mission flow consume it.
    PackedStringArray list_missions();

    // The full catalog as rows: Array[Dictionary] with {id, display_name,
    // archive_name, category, registered, attach_scoped, extra_world_specs}.
    // `attach_scoped`/`extra_world_specs` come from the W1.2 attach table
    // (mission_world_map.hpp); the rest from the shipped table. Deterministic
    // order: list_missions() order.
    Array mission_catalog();

    // The Mission Select rows exactly as the reference front end lists them
    // (menu.cpp menu_missions): Array[Dictionary] {id, label}, where label is
    // "<id>  <n> OBJ  <n> TRG  <scene>" (or the labelled "SCENE UNRESOLVED"
    // fallback). Only shipped missions whose definition parses with at least
    // one objective, category Mission/Activity/Area, sorted by (category, id).
    // Requires boot() with an opened installation; empty otherwise.
    Array frontend_mission_rows();

    // W11.5 next-mission order: the id after `current` in natural campaign
    // order (A1M2 before A1M10; wraps), or "" when the list is empty.
    static String frontend_next_mission(const PackedStringArray &mission_ids,
                                        const String &current);

    // The W9.4 minimap report (src/runtime/minimap_plan.hpp; the W9.1 decoded
    // gui_pc.bl records): the draw-ordered icon type table, the marker category
    // policy (objective/interest decoded, actor/vehicle native opt-ins), the
    // raster source stack with the decoded world bounds, the art presence
    // census and one composed frame from `snapshot` (all keys optional). The
    // frame carries the placed icons (world-projected, draw ordered), zoom,
    // rotation, north vector, compass and counters. Works without content.
    Dictionary minimap_state(const Dictionary &snapshot);

    // The W2.4 water render report as a Dictionary for tests/UI
    // (JCMaterialBuilder::water_render_report; docs/decoding-reference.md
    // section 5.5 evidence): "geometry" (the §5.5 captured grid + clipmap
    // rule, decoded), "scene_coverage" (the native plane rule), "texture"
    // (the t3 record 2815089603 plan), "uniforms" (the declared/set/gap
    // scan against jc_water.gdshader — declared-only, never invented; the
    // vertex-colour and shore-foam gaps are reported, not fixed) and "hash"
    // (jc_water_render_plan_hash). Loads only jc_water.gdshader. Pure and
    // deterministic.
    static Dictionary water_render_report();

    // --- W2.5 shadow mask report + follow helpers (pure seam) -------------------

    // The W2.5 projected shadow-mask report as a Dictionary for tests/UI
    // (JCMaterialBuilder::shadow_render_report; docs/decoding-reference.md
    // section 5.6 evidence): "target" (1024^2 X8R8G8B8, white clear, coverage
    // colours, the captured 99.57%/1,312/bbox/FNV), "receiver" (the exact UV
    // rows + row lengths + extents + depth + the 2.67 deg note), "light" (the
    // decoded c13 to-sun + the native basis x/y/z), "projection" (the decoded
    // extents mapped onto the Godot Camera3D), "casters" (decoded kinds +
    // writer census 41+41+23+6 = 111 + the native policy), "follow" (the 64 m
    // cell rule + captured eye/centre), "overlay" (the mask consumption
    // parameters + the declared/gap uniform scan against jc_shadow_mask.
    // gdshader) and "hash" (jc_shadow_mask_plan_hash). Loads only
    // jc_shadow_mask.gdshader. Pure and deterministic.
    static Dictionary shadow_render_report();

    // --- W2.6 vegetation plan (docs/playability-plan.md W2.6) ----------------
    //
    // Builds the vegetation placement plan from the opened installation: the
    // three XML tables (jc_load_vegetation_table), the 1024^2 land-cover map
    // (record 3239023034) and the GlobalHeights heightfield, scattered around
    // `anchor_x`/`anchor_z` with the documented native rules (6,000 trees at
    // 7 m within 1,000 m, 1,485 grass at 4 m within 120 m). Returns a
    // fixed-field Dictionary:
    //   disposition "ok"|"error"|"skipped", error (bridge shape),
    //   anchor [x,z], types/sets/grass_types census Arrays,
    //   tree_transforms/grass_transforms PackedFloat32Array stride 6
    //     (type_index, x, y, z, yaw, scale) in placement order,
    //   cards Array (per type: type_index, uv_rect, rect_fallback, count),
    //   census Array (per type: name, is_grass, has_lod, picked, placed,
    //     fallback_from, fallback_to),
    //   fallbacks Array (missing, stand_in, reason, count),
    //   textures Dictionary (tree_point/grass/land_cover: record, resolved,
    //     width, height, format, hash - metadata only, no Godot textures),
    //   lod_rules/fallback_aliases Arrays, stats Dictionary, hash (int64),
    //   material_report (JCMaterialBuilder::vegetation_material_report()).
    // Main-thread only (reads the archive through the content service).
    Dictionary vegetation_plan_report(float anchor_x = 0.0f, float anchor_z = 0.0f);

    // --- W2.7 particle plan (docs/playability-plan.md W2.7) -----------------
    //
    // Builds the particle plan from the opened installation: the particles.bl
    // CParticleResource catalog (jc_load_particle_catalog) and, when
    // `include_documents` is true, the XML-style effect documents scanned from
    // pc.tab (jc_load_particle_documents; records 512..65536 bytes, non-SARC,
    // ~24 MiB of reads), joined by display-name stem and planned with
    // jc_plan_particles. Returns a fixed-field Dictionary:
    //   disposition "ok"|"error"|"skipped", error (bridge shape),
    //   catalog Dictionary (resources Array[String], nodes, variants, hash),
    //   effects/sub_effects Arrays (name, display_name, record, behaviour,
    //     material, atlas {texture, record_id, width, height, columns, rows,
    //     frame_count, additive, provenance, blend_provenance}, scalars,
    //     animation, blend, has, provenance, evidence, notes),
    //   decals Array (name, record, size, lifetime, fade, alpha_blend,
    //     provenance), fallbacks Array (behaviour, name, additive, lifetime,
    //     gravity, drag, start_size, end_size, start_alpha, layers,
    //     provenance, note), atlases Array (the 13 decoded identities),
    //   events Array (event, behaviour, atlas_record), census Dictionary,
    //   hash (int64).
    // Every value is deterministic; no wall clock enters. Main-thread only.
    Dictionary particle_plan_report(bool include_documents = false);

    // Resolves + decodes one particle atlas by shipped record id (the same
    // content-service DDS path as water_particle_texture; section 5.9 lists
    // all 13 decoded atlas identities). Main-thread only. Same result shape
    // as water_particle_texture.
    Dictionary particle_atlas_texture(int64_t record_id, const String &source_name);

    // The followed shadow box centre for an eye position, no ground sample:
    // X/Z by whole 64 m cells from the captured frame-4230 eye, Y by the
    // camera-height delta (jc_shadow_mask_follow_centre, §5.6 rule). The
    // captured eye returns the captured centre exactly. Pure.
    static Vector3 shadow_follow_centre(const Vector3 &eye);

    // The exact receiver mask UV/depth of a world point under the captured
    // projection rows (jc_shadow_mask_receiver_uv, §5.6): (u, v, depth), no
    // receiver compare. Pure.
    static Vector3 shadow_receiver_uv(const Vector3 &world);

private:
    // Builds the snapshot Dictionary from the session's live public state    // (fixed field order;
    // see the class comment). Returns a zeroed snapshot when no session exists.
    Dictionary build_snapshot_dictionary() const;

    // The structured not_wired error Dictionary shared by the three slot
    // methods (the reason names the missing surface and its owner).
    Dictionary not_wired_result(const char *operation) const;

    // --- W10 audio helpers -------------------------------------------------------
    // Creates the bank provider, director and clip cache once (idempotent),
    // attaches the director to the session when one exists and locks the
    // bank library. Called by start_mission and every audio entry point.
    void ensure_audio();
    // Appends one parsed bank/sob payload to the library. Returns the census
    // Dictionary shape audio_load_bank documents. Rejects when locked or full.
    Dictionary add_audio_bank_bytes(const std::string &label, std::span<const std::uint8_t> bytes);
    // Registers one name-resolved audio mapping for every playable `.sob`
    // object (deterministic file then object order; first name wins). Runs at
    // start_mission: the realizer exists only after the session started.
    std::size_t register_mission_audio_mappings();
    // The shared AudioStreamWAV for one voice's (bank_slot, sample_index),
    // built through the clip cache; null when the source is not bank-backed
    // or its bank is not loaded.
    Ref<AudioStreamWAV> stream_for_voice(const just_godot::JCAudioVoice &voice);
    // Starts (or queues) one director voice on the Godot players. Returns
    // {started: bool, queued: bool, skipped: bool}.
    Dictionary start_voice_playback(const just_godot::JCAudioVoice &voice);
    // Stops the player carrying `voice_id` (if any) and pulls the next live
    // queued voice for that bus/pool.
    void retire_voice(std::uint64_t voice_id);
    // Pulls queued voices whose predecessor retired: 2D per bus, 3D pool.
    void pump_audio_queues();

    // The shared W1.3 terrain load behind load_terrain_global() and
    // load_terrain_for_rect(): `rect` is nullptr for the whole island, else
    // an already-validated terrain rect (the callers validate the explicit
    // rect before calling). Resolves the GlobalHeights record, builds the
    // plan, attaches it to the session and materializes the drawn mesh.
    // Main-thread only (creates Godot resources).
    Dictionary load_terrain_impl(const just_godot::MissionTerrainRect *rect);

    // W5.4: resolves each CSequencerObject's authored `.seq` file through the
    // content service and registers the timeline on the session. The shipped
    // mission property omits the extension for some entries, so a miss on the
    // verbatim name retries name + ".seq" (native resolution rule). Missing
    // content, misses and malformed files are skipped, never fatal. Returns
    // the number of timelines registered.
    std::size_t register_mission_sequences(const just_godot::MissionDefinition &mission);

    // The W1.1 archive content service (nullptr until content_open() or
    // boot() with a resolvable root opens it). Declared BEFORE session_ so
    // the session (which borrows the content's resolver) is destroyed first.
    std::unique_ptr<just_godot::JCGameContent> content_;

    // W5.6/W10.1: the command-realizer audio director the session borrows. The
    // bridge owns it so the W5.3/W5.6 command sinks (HUD/status/movie/
    // teleport/checkpoint/enable_actor and audio routing) exist in the Godot
    // path, not only in C++ tests. Since W10 the provider is the real
    // bank-backed adapter over the loaded CSW2/CTF2 library (empty until
    // banks load: every lookup is then a structured miss, so the director
    // routes and the realizer records unmapped/error entries instead of any
    // command being dropped). Declared provider-then-director BEFORE
    // session_: destruction is session_, content_, director, provider.
    std::unique_ptr<just_godot::JCBankSoundProvider> audio_provider_;
    std::unique_ptr<just_godot::JCAudioDirector> audio_director_;

    // W10.1: the loaded bank library. Payloads own the bytes; the parsed
    // records alias them (SabBank::bytes), so payloads are never reallocated
    // in place (std::vector move keeps each inner buffer address). The two
    // parsed vectors are reserved up front (512 banks / 256 sob files, above
    // the shipped 416/219 census) so a push_back never moves an element the
    // provider's span points at. `audio_locked_` freezes the library once the
    // provider exists.
    std::vector<std::vector<std::uint8_t>> audio_sab_bytes_;
    std::vector<std::vector<std::uint8_t>> audio_sob_bytes_;
    std::vector<just_godot::SabBank> audio_sabs_;
    std::vector<just_godot::SobFile> audio_sobs_;
    bool audio_locked_ = false;

    // W10.1: PCM clip cache (deterministic, slot-keyed) and the Godot stream
    // cache (AudioStreamWAV per canonical clip key, shared by every player).
    std::unique_ptr<just_godot::JCAudioClipCache> audio_clips_;
    std::map<std::string, Ref<AudioStreamWAV>> audio_streams_;

    // W10.2 playback state: the 2D player per bus (0..3), its active voice and
    // FIFO queue, and the 3D pool (slot -> voice). Players are created under
    // the attached scene nodes; an unattached bridge keeps the streams only.
    Node *audio_2d_root_ = nullptr;
    Node *audio_3d_root_ = nullptr;
    std::map<int, AudioStreamPlayer *> audio_2d_players_;
    std::map<int, std::uint64_t> audio_2d_active_;
    std::map<int, std::deque<std::uint64_t>> audio_2d_queue_;
    std::vector<AudioStreamPlayer3D *> audio_3d_players_;
    std::vector<std::uint64_t> audio_3d_active_;
    std::deque<std::uint64_t> audio_3d_queue_;
    // Per-voice world position supplied by audio_play (absent: the listener
    // position is used, so the native attenuation is unity).
    std::map<std::uint64_t, Vector3> audio_voice_positions_;
    std::uint64_t audio_event_cursor_ = 0;
    Transform3D audio_listener_;
    std::uint64_t audio_mappings_registered_ = 0;

    // The W1.5 chunk streaming adapter (created by start_streaming(); null
    // while no stack is active): owns the production JcChunkStreamer +
    // JcArchiveChunkLoader stack and the chunk nodes under the parent.
    // Declared after content_ (the loader borrows the content's archive
    // reader through a shared_ptr — the shared_ptr keeps it alive regardless
    // of the content re-open) and BEFORE session_ (the session borrows the
    // streamer pointer: destruction is the reverse of declaration order, so
    // the session dies first and the streamer with it).
    Ref<JCStreamingBridge> streaming_;

    // W6.2 weapon table (loaded on the first configure_combat call). Declared
    // BEFORE session_: the session borrows the table pointer, and members
    // destroy in reverse declaration order, so the session dies first.
    std::optional<just_godot::JcWeaponTable> weapon_table_;

    // The heap session (heap-only per the session header: the unique_ptr is
    // the stable-address home). nullptr before boot().
    std::unique_ptr<just_godot::JCGameSession> session_;

    // Registered mission payloads: id -> original `.bl`-format bytes.
    // std::map: fixed ordered lookup, no hash-container iteration.
    std::map<std::string, std::vector<std::uint8_t>> missions_;

    // W12.1 shipped mission table (the single source in mission_catalog.cpp):
    // id -> archive name/category/display. Built once per bridge; resolution
    // goes through the opened content service and caches into missions_.
    just_godot::MissionCatalog shipped_catalog_ = just_godot::MissionCatalog::shipped();

    // W12.1: bytes for `id` - an explicit registration first, else the
    // shipped catalog resolved from the archive (cached into missions_ on
    // success). Errors name the id and the reason.
    just_godot::JCResult<const std::vector<std::uint8_t> *>
    mission_payload_for(const std::string &id);

    // W11.6 save slots: the slot home configured by the Godot caller (the
    // globalized user:// directory) and the id of the mission started last
    // ("" when the bytes path started it or none started). The store is
    // constructed on configure_save_directory; slot files are written only by
    // save_slot.
    std::optional<just_godot::JCSaveSlotStore> slot_store_;
    std::string current_mission_id_;

    // The W1.6 spawn realization bridge (lazily created on the first
    // realize_pending_spawns call): owns the actor bridge handle -> node map,
    // so despawn_actor works on handles returned by earlier calls. Declared
    // after session_ (it borrows nothing from it; the declaration order only
    // keeps destruction clean: the bridge deletes its still-unparented nodes
    // before the session dies).
    std::unique_ptr<JCSpawnBridge> spawn_bridge_;

    // The W1.6 idempotency counter: how many entries of the session's spawn
    // sink report have been realized so far (the sink report never clears,
    // so each call realizes only the appended tail). Reset on a successful
    // start_mission/start_mission_bytes (a new mission builds a new sink)
    // and when the report shrinks underneath (defensive).
    std::size_t realized_spawn_entries_ = 0;

    // The install root recorded by boot() (reported back verbatim; unused
    // until the W1.1 content service lands).
    std::string install_root_;
};

} // namespace godot
