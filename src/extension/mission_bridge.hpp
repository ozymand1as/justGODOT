#pragma once

#include "mission/mission_flow.hpp"
#include "mission/mission_runtime.hpp"
#include "mission/mission_tokens.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Mission VM bridge — the Godot-facing seam over the deterministic mission VM.
//
// Provenance (docs/implementation-plan.md sections 1.3 and 6.3): the mission
// VM is a NATIVE REIMPLEMENTATION, not a copy of the original engine. The
// underlying MissionRuntime and jc_parse_mission are pure C++ seams; this
// bridge adds only ownership and Godot Dictionary mapping on top. Token and
// command semantics are exactly the runtime's (mission_runtime.hpp,
// decoding-reference section 8.3); nothing here invents or alters a field.
//
// Layering (same pattern as the mesh/terrain/texture bridges):
//
// - A pure session seam (namespace just_godot, no Godot types): JCMissionSession
//   owns one MissionDefinition + one MissionRuntime per instance and exposes
//   load/start/advance/process/hash/report/reset. It is unit-tested without a
//   running engine (tests/cpp/test_mission_bridge.cpp).
// - The Godot-facing JCMissionBridge class: a stateful RefCounted that wraps
//   one session and maps MissionToken/WorldCommand fields to/from Godot
//   Dictionaries. Its behaviour is covered by the headless extension smoke.
//
// Determinism: the bridge forwards every call to the session unchanged. No
// wall clock, no randomness, no hidden globals, no map-iteration order in any
// output (the unhandled report's per-system counts come from an ordered
// std::map and are converted in that fixed order). Identical token/advance
// sequences produce identical command sequences and identical state hashes.
//
// Errors: the VM itself has no error path on valid or invalid input — it is
// total (mission_runtime.hpp). The only fallible step is jc_parse_mission,
// which returns a JCResult<MissionDefinition>; the bridge surfaces that as a
// structured Dictionary error ({code, source, offset, reason, formatted}) and
// never crashes on malformed bytes.
// ---------------------------------------------------------------------------

namespace just_godot {

// Outcome of one JCMissionSession::load_mission attempt (pure; no Godot
// types). `ok` true: the mission loaded and the counts are meaningful.
// `ok` false: `error` carries the structured jc_parse_mission failure and the
// session is left unloaded.
struct JCMissionLoadOutcome {
    bool ok = false;
    std::size_t object_count = 0;    // decoded MissionDefinition::objects size
    std::size_t objective_count = 0; // roots typed CObjective
    JCError error;                   // valid only when !ok
};

// Stateful per-instance mission session: owns one MissionDefinition (from
// jc_parse_mission) plus the MissionRuntime built over it. The definition
// outlives the runtime inside the session (MissionRuntime references it).
//
// Not loaded: every step method returns empty/no state, state_hash() is 0,
// tick() is 0 and unhandled_report() is an empty report; reset() is a no-op.
// Nothing here can fail except load_mission's parse step.
class JCMissionSession {
public:
    // Parses `bytes` with jc_parse_mission (source labels errors and
    // provenance; byte offsets are into `bytes`) and, on success, constructs
    // the runtime over the decoded definition. Always replaces any previously
    // loaded mission: on success the session holds the new mission; on parse
    // failure the session is left unloaded. Malformed bytes never crash —
    // they produce ok == false with a structured JCError.
    JCMissionLoadOutcome load_mission(std::span<const std::uint8_t> bytes,
                                      std::string_view source = "mission");

    // True when a mission is loaded.
    bool loaded() const noexcept { return runtime_ != nullptr; }

    // Current fixed-clock tick; 0 when not loaded. Never reads a wall clock.
    std::uint64_t tick() const noexcept;

    // Forwards to MissionRuntime::start_level()/advance()/process(). Each
    // returns the commands that call emitted, in emission order; empty when
    // not loaded.
    std::vector<WorldCommand> start_level();
    std::vector<WorldCommand> advance(std::uint64_t ticks);
    std::vector<WorldCommand> process_token(const MissionToken &token);

    // Canonical VM state hash; 0 when not loaded. Identical input sequences
    // produce identical hashes (mission_runtime.hpp determinism guarantee).
    std::uint64_t state_hash() const noexcept;

    // --- W5.5 mission flow -----------------------------------------------------
    // Attaches the mission CSV text table (parsed from the `.csv` beside the
    // mission `.bl`) so the objective HUD resolves CObjective keys. A value
    // copy; replaces any previous table.
    void load_text(std::span<const std::uint8_t> bytes);
    std::size_t text_entries() const noexcept { return text_.size(); }

    // The objective HUD read-out (mission_flow.hpp) over the current VM state
    // and text table. Empty/inert when not loaded.
    MissionHudState objective_hud() const;

    // The mission.complete flag (the flow's one-way completion latch).
    bool mission_complete() const noexcept;

    // Explicit completion request / failure (see MissionFlow).
    void request_complete();
    void fail_mission(std::string reason);

    // Full unhandled-token report (retained tokens in retention order plus
    // per-system counts); an empty report when not loaded.
    const MissionUnhandledReport &unhandled_report() const noexcept;

    // Clears the runtime back to fresh VM state over the SAME loaded mission
    // (clock, objectives, queues, unhandled report and emission counters all
    // return to their post-load values). A second load_mission replaces both
    // definition and runtime. Not loaded: no-op.
    void reset();

private:
    std::unique_ptr<MissionDefinition> definition_;
    std::unique_ptr<MissionRuntime> runtime_;
    std::unique_ptr<MissionFlow> flow_;      // W5.5; built with runtime_
    MissionCsvTable text_;                   // W5.5 mission CSV text table
    MissionUnhandledReport unloaded_report_; // stable empty return when unloaded
};

} // namespace just_godot

namespace godot {

// Godot-facing mission VM bridge: one instance owns one loaded mission.
// Stateful (unlike the static builder bridges): load_mission binds a mission,
// start_level/advance/process_token step it, state_hash/unhandled_report
// inspect it, reset() clears it. Every method is main-thread only; the VM
// underneath is single-threaded and not reentrant, so calling these methods
// from inside another call, or from a worker thread, is undefined.
//
// Field mapping (faithful to mission_tokens.hpp; no invented fields):
//
// - A WorldCommand Dictionary carries {kind: String, tick: int,
//   sequence: int, subject: String, source_object: int, has_position: bool,
//   position: Vector3, enabled: bool}. `kind` is the runtime's stable
//   lowercase name (jc_world_command_kind_name); the payload fields are the
//   W5.3 additive payload (mission_tokens.hpp), neutral (false, zero, true)
//   when the kind does not use them.
// - A MissionToken input Dictionary carries {text: String, origin: String,
//   sequence: int, tick: int}. Missing or wrongly typed keys read as ""/0;
//   negative sequence/tick clamp to 0 (the VM fields are unsigned).
// - unhandled_report() returns {tokens: Array[Dictionary], counts: Dictionary}
//   where each token Dictionary adds {system: String} to the four token
//   fields and `counts` maps system name -> retained count (ordered map,
//   fixed order).
class JCMissionBridge : public RefCounted {
    GDCLASS(JCMissionBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Parses one complete mission `.bl` payload (Raw Property bytes) and
    // builds the VM over it. bytes: the whole payload; empty bytes load an
    // empty mission. Returns a Dictionary:
    //   "disposition":   "ok" or "error";
    //   "object_count":  decoded objects (one per Raw Property root);
    //   "objective_count": roots typed CObjective;
    //   "error":         empty Dictionary on success, otherwise
    //                    {code, source, offset, reason, formatted}.
    // On "error" the session is unloaded (any previous mission discarded) and
    // the error Dictionary explains the failure; the call never crashes and
    // never writes engine state.
    Dictionary load_mission(const PackedByteArray &bytes);

    // Emits the present spawns (spawn points with empty spawn_trigger_tokens,
    // docs section 2.8) and returns them as Array[Dictionary] (see the class
    // comment for the command fields). Idempotent through the VM: a second
    // call emits nothing. Empty when no mission is loaded.
    Array start_level();

    // Advances the fixed clock by `ticks` steps (plan 6.1, 120 Hz) and
    // returns the emitted commands as Array[Dictionary]. Negative ticks clamp
    // to 0 (advance(0) still fires due timers and drains). Empty when no
    // mission is loaded.
    Array advance(int64_t ticks);

    // Feeds one external MissionToken (see the class comment for the token
    // fields) and returns the emitted commands as Array[Dictionary]. A token
    // no handled list matches is retained in the unhandled report, never
    // rejected. Empty when no mission is loaded.
    Array process_token(const Dictionary &token);

    // The VM's canonical 64-bit state hash as an int64. The bit pattern is
    // preserved, so values above 2^63-1 read as negative; equality and
    // stability across identical sequences are what matter, not the sign.
    // 0 when no mission is loaded.
    int64_t state_hash() const;

    // The retained unhandled tokens (verbatim and complete, in retention
    // order) plus per-system counts: {tokens: Array[Dictionary], counts:
    // Dictionary}. Empty when no mission is loaded.
    Dictionary unhandled_report() const;

    // W5.5: parses one mission CSV text table (PackedByteArray of the `.csv`
    // bytes) and attaches it to the session for objective HUD text. Returns
    // {disposition, entries, error}; never fails (the CSV parser is lenient).
    Dictionary load_mission_text(const PackedByteArray &bytes);

    // W5.5 objective HUD: {active, outcome, outcome_name, complete_requested,
    // complete, failure_reason, objective_key, objective_text,
    // objectives_active, objectives_satisfied, objectives: [{key, text,
    // text_localized, status, status_name, current, icon, has_marker, marker:
    // Vector3}], markers: [{key, position: Vector3, active, icon}],
    // counters: [{name, count, target, completed, enabled}],
    // movies: {queued, finished, outro}}. Empty/inert when no mission is
    // loaded.
    Dictionary objective_hud() const;

    // W5.5 mission.complete flag (the flow's one-way completion latch).
    bool mission_complete() const;

    // Clears the runtime to fresh VM state over the same loaded mission (see
    // JCMissionSession::reset). No-op when no mission is loaded.
    void reset();

private:
    just_godot::JCMissionSession session_;
};

} // namespace godot
