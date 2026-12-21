#pragma once

#include "mission/mission_reader.hpp"
#include "mission/mission_tokens.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// Deterministic mission VM state machine (docs/implementation-plan.md 6.3 and
// 9.3; docs/decoding-reference.md 8.3).
//
// Provenance: NATIVE REIMPLEMENTATION. This seam implements the mission VM as
// a pure C++20 state machine over a decoded MissionDefinition (plus the
// mission CSV table only as an opaque text source for callers). It makes no
// claim of original-engine parity: token semantics the decoded data does not
// pin down — relay extra enable/disable targeting, counter arming, objective
// `next` advance, trigger fire token order — are documented native
// interpretations, each covered by a test in tests/cpp/test_mission_runtime.cpp.
// W5.3 adds more labelled native readings, each tested in
// tests/cpp/test_mission_vm_handlers.cpp: dialog stop/abort reuse the finished
// transition, movie stop/skip ends a playing movie, cyclical wrap follows the
// authored loop flag, spawn destroy/killed disable the actor, actor visibility
// tokens map to enable_actor, and the global HUD/status table asserts on/off.
// Class rows without a decoded runtime effect (day cycle, force pulse,
// relation control, group spawner, grenade manager, creation msg, map icon,
// item drop, particle) are recognized and recorded, never invented into an
// effect.
//
// Guarantees:
//  - Deterministic (plan 9.3): no wall clock, no randomness, no hidden
//    globals, no scene-tree access. The only clock is the integer tick
//    (plan 6.1, 120 Hz). Identical input sequences produce identical command
//    sequences and identical state hashes; state_hash() has a canonical,
//    stable field order and never depends on hash-container iteration order.
//  - Idempotent (decoding-reference 8.3): a token naming an already-satisfied
//    objective/relay/spawn/timer/dialog/music state is HANDLED — recognized,
//    never re-applied, and never reported as unhandled.
//  - Total: a token no handled list matches is retained IN FULL (never
//    truncated) in the unhandled report and counted by system. Nothing
//    crashes; valid or garbage tokens are both safe.
//  - Stable ordering: all state lives in vectors in root/add/emission order;
//    multi-match application order is a fixed system order, then root order.
//
// The runtime is single-threaded and not reentrant: one public call at a
// time, no concurrent calls, no calls from inside another call.
//
// Handled token categories (decoding-reference 8.3, this seam):
//  - objectives: add/complete/force/next; only an ACTIVE objective can be
//    force-completed; `next` advances the current objective without
//    completing it (native interpretation, documented on process()).
//  - triggers: enable (enable_tokens 0xc9094354), disable (event_tokens
//    0xcd4ec2fa, the N2.4 disable list), fire via the volume/inside test
//    (sample_triggers); entering a volume fires the action list only.
//  - timers: delay/fire on listen_tokens; repeat is decoded but treated
//    ONE-SHOT (8.2/8.3); start_by_name_tokens start the timer like a listen
//    token (the command field the runtime listens to, jcause N3.4).
//  - relays: the one-shot in -> out rule gated by the relay enable state; the
//    extra enable/disable lists toggle it per event (enable, in/out, disable:
//    reference CRelay order, jcause N2.6).
//  - counters: count (add/remove), complete (target reached or complete
//    events), reset, enable (arming; native: counters start disarmed).
//  - dialogs: start/finish; stop/abort end an active dialog (native: same
//    finished transition as finish, idempotent); action is recognized and
//    recorded with no runtime effect (8.2 decodes it, no verified path).
//  - music: start/stop/switch by asset (stop clears only when the token text
//    names the active asset, 8.2).
//  - spawn cues: agent/vehicle/object spawn points emit spawn_* WorldCommands;
//    present spawns (empty spawn_trigger_tokens, 2.8) fire in start_level(),
//    deferred spawns fire when their trigger event arrives. The spawned event
//    list is queued when the actor spawns; destroy/killed tokens mark the
//    actor's lifecycle state and emit enable_actor(false) (native reading).
//  - teleports (CTeleport): an event fires the decoded position once per
//    object (enabled flag honoured; jcause N10.5 start_teleport_token).
//  - movies (CGuiFMVObject): play queues queue_movie and its start events;
//    stop/skip ends it, queues queue_movie(enabled=false) and its end events.
//  - sequencers (CSequencerObject): the start command records the started
//    state; the timeline runtime is W5.4 (documented disposition).
//  - cyclicals (CCyclical): the advance token fires entries[cursor] and
//    advances (wrap when loop_flag nonzero, stop at the end otherwise); the
//    stop list disables it. Native reading of jcause N9.11.
//  - class token rows (action icon, distance trigger, day cycle, force pulse,
//    relation control, group spawner, grenade manager, creation msg, map
//    icon, item drop, particle, actor visibility): recognized and recorded in
//    per-object class state; commands only where a WorldCommandKind exists
//    (action icon show/hide -> show_hud; actor visibility -> enable_actor).
//  - global state tokens (8.3): show_hud/hide_hud, invulnerable_rico/
//    vulnerable_rico, ai_blind_all/ai_unblind_all, memorysave/
//    delayedmemorysave/MemorySave (capture_checkpoint; the delay is not
//    modelled). W14.B1: decoded authored token lists match ASCII
//    case-insensitively (the reference contains_token rule); this native
//    global state table is the deliberate exact-case exception, so
//    `MemorySave` stays its own row and never aliases `memorysave`.
//  - global engine events (W12.2): authored tokens that address game systems
//    outside the mission VM (wanted, world streaming, population, province,
//    HUD messages, faction forcing, side-mission lifecycle, traffic, support
//    (dropoff/extraction), inventory) and object-scoped `{GUID}::event`
//    tokens. Each is recognized as handled and routed by class
//    (jc_global_mission_event_system); the addressed engine system is not
//    modelled in this seam, so recognition changes no mission state and emits
//    no command - the same documented-inert disposition as a class row with
//    no decoded runtime effect, never an invented effect.
//
// Deferred to the unhandled report (8.3): only tokens no decoded list matches
// (token.unmatched.unknown). Every category the reader exposes is handled.

// Fixed mission clock (plan 6.1): dt = 1/120 s. Timer delay seconds convert
// to ticks as llround(seconds * kMissionTicksPerSecond), clamped at zero.
inline constexpr std::uint64_t kMissionTicksPerSecond = 120;

// Hard cap on tokens drained per public call. A chain longer than this keeps
// its remainder in the pending queue for the next call; the cap only bounds
// runaway chains, it is not a semantic limit (decoded one-shot rules make
// chains terminate on their own).
inline constexpr std::size_t kMaxPendingTokensPerDrain = 4096;

// Objective lifecycle. `active` objectives count toward `current_objective`;
// `completed`/`force_completed` are satisfied states (8.3: only an active
// objective can be force-completed).
enum class MissionObjectiveStatus : std::uint8_t {
    active,
    completed,
    force_completed,
};

// Per-object runtime state rows. Every row is plain data in a stable vector
// order; object_index addresses MissionDefinition::objects (root order).

struct MissionObjectiveState {
    std::size_t object_index = 0;
    std::string key; // CObjective key, "" when the object carries none
    MissionObjectiveStatus status = MissionObjectiveStatus::active;
    std::uint64_t added_tick = 0;
    std::optional<std::uint64_t> completed_tick;
};

struct MissionTriggerState {
    std::size_t object_index = 0;
    bool enabled = false; // starts_enabled (0xee2cc81d) when authored
    bool inside = false;  // last volume-sample result
};

// One CDistanceTrigger row (W5.2). `enabled` follows the authored
// starts-enabled flag and the decoded enable/disable token lists. `outside`
// is the last distance-sample edge state: false while within the range,
// true after leaving it. Leaving fires the action list, returning fires the
// reset list and re-arms, so the rule repeats (native interpretation).
struct MissionDistanceTriggerState {
    std::size_t object_index = 0;
    bool enabled = false; // starts_enabled (0xee2cc81d) when authored
    bool outside = false; // last distance-sample result (distance > range)
};

struct MissionTimerState {
    std::size_t object_index = 0;
    bool started = false;
    bool fired = false;              // one-shot even when repeat is authored
    bool stopped = false;            // CGuiTimerWindow stop list latched
    std::uint64_t deadline_tick = 0; // meaningful while started && !fired
};

struct MissionRelayState {
    std::size_t object_index = 0;
    // Relay enable state. Native default true: the authored start flag
    // (0xee2cc81d) is not decoded for relays, so every relay starts enabled.
    // extra_enable sets it, extra_disable clears it (reference CRelay).
    bool enabled = true;
    // One-shot in -> out rule (8.3 idempotence): the out list fires at most
    // once. Firing requires enabled && !out_fired, so re-enabling after a
    // fire never re-arms it.
    bool out_fired = false;
};

struct MissionCounterState {
    std::size_t object_index = 0;
    bool enabled = false;   // armed by an enable event (native: starts disarmed)
    std::int64_t count = 0; // remove floors at zero
    bool completed = false; // reset re-arms
};

enum class MissionDialogStatus : std::uint8_t { idle, active, finished };

struct MissionDialogState {
    std::size_t object_index = 0;
    MissionDialogStatus status = MissionDialogStatus::idle;
    std::optional<std::uint64_t> started_tick;
    std::optional<std::uint64_t> finished_tick;
};

struct MissionSpawnState {
    std::size_t object_index = 0;
    WorldCommandKind kind = WorldCommandKind::spawn_agent; // agent, vehicle or object
    bool deferred = false;                                 // spawn_trigger_tokens nonempty (2.8)
    bool spawned = false;              // spawn command emitted (present or deferred)
    bool spawned_events_fired = false; // 0x53D9223D list queued once at spawn
    bool destroyed = false;            // 0x3E760696 lifecycle token arrived (native)
    bool killed = false;               // 0x606AD651 lifecycle token arrived (native)
};

// Spawned-actor bookkeeping: one row per emitted spawn command, in emission
// order. `spawn_index`-style identity comes from emission order plus
// source_object; the runtime vector order is never used as script identity
// beyond this record (plan 6.3).
struct MissionSpawnedActor {
    WorldCommandKind kind = WorldCommandKind::spawn_agent;
    std::string template_reference; // verbatim `.ee` reference, "" when absent
    std::size_t source_object = 0;
    std::uint64_t tick = 0;
};

// One CTeleport row (W5.3; jcause N10.5). `fired` is one-shot per object:
// a repeated event is handled and never re-applied (8.3 idempotence).
struct MissionTeleportState {
    std::size_t object_index = 0;
    bool fired = false;
};

// One CGuiFMVObject row (W5.3). `playing` tracks the movie state; `play_count`
// counts accepted play requests (diagnostics, hashed).
struct MissionMovieState {
    std::size_t object_index = 0;
    bool playing = false;
    std::uint64_t play_count = 0;
};

// Result of MissionRuntime::finish_movie (W11.1): the authored end token fed
// back into the VM when the FMV player reports a natural end or a skip, and
// the commands that token produced. `found` is false when no movie row was
// playing (an idempotent no-op); `token.text` is empty when the playing row
// authors no end token in either list.
struct MissionMovieFinish {
    bool found = false;
    bool skipped = false;
    MissionToken token;
    std::vector<WorldCommand> commands;
};

// One CSequencerObject row (W5.3 disposition; W5.5 end hook). `started` is
// true between the decoded start command and the timeline end; `finished` is
// the one-way end latch (the session reports the `.seq` player's end back
// through finish_sequence, which fires the decoded end-event list). A row can
// be started again only by a new start token after a finish (the VM never
// re-arms `finished`; restore replaces the row wholesale).
struct MissionSequencerState {
    std::size_t object_index = 0;
    bool started = false;
    bool finished = false;
};

// One CCyclical row (W5.3; jcause N9.11). `cursor` indexes entries(); it
// starts at (start_index mod entries.size()) on first advance. `fired` counts
// fired entries.
struct MissionCyclicalState {
    std::size_t object_index = 0;
    bool enabled = false;
    std::size_t cursor = 0;
    std::uint64_t fired = 0;
};

// One generic class-token row (W5.3): classes whose decoded token lists have a
// documented inert disposition or a narrow command mapping. `accepted` counts
// every recognized token (idempotent repeats included), `last_text` keeps the
// last token verbatim (never truncated).
struct MissionClassTokenState {
    std::size_t object_index = 0;
    std::uint64_t accepted = 0;
    std::string last_text;
    // Actor visibility latch (reference start_simple_rigid_token transitions
    // only when the state changes): a repeated show/hide is handled but emits
    // no duplicate command.
    bool actor_visible = false;
    bool actor_visible_known = false;
};

// Global transient VM flags (W5.3; docs 8.3: not saved, restore starts
// visible/vulnerable/sighted). `hud_visible` true = HUD shown,
// `rico_invulnerable` true = invulnerable, `ai_blind` true = AI blinded.
struct MissionGlobalState {
    bool hud_visible = true;
    bool rico_invulnerable = false;
    bool ai_blind = false;
};

// One global engine-event row (W12.2): an authored mission token that
// addresses a game system outside the mission VM. W14.B1: `token` matches
// ASCII case-insensitively like every decoded mission token list (the
// reference contains_token rule); `system` names the addressed engine system
// ("wanted", "world_streaming", "population", "province", "hud_message",
// "faction", "side_mission", "traffic", "support", "inventory"). Rows carry a
// documented handled disposition: the VM
// recognizes the token and changes no mission state (the engine system is not
// modelled in this seam), exactly like a class row without a decoded runtime
// effect. The table is deterministic, immutable data in fixed row order.
struct MissionGlobalEventRule {
    std::string_view token;
    std::string_view system;
};

// The complete global engine-event table, in fixed class order (rows within a
// class in vocabulary order). Deterministic: the same table every call; no
// archive access, no wall clock.
std::span<const MissionGlobalEventRule> jc_global_mission_event_rules() noexcept;

// Engine system name for a mission token: the row's system (matched ASCII
// case-insensitively, W14.B1), or "object_event" for the object-scoped
// `{GUID}::event` addressing form (the engine's object-reference syntax: a
// braced 8-4-4-4-12 GUID, `::`, a non-empty event name), or an empty view
// when the token is not a recognized engine event. Deterministic and
// allocation-free.
std::string_view jc_global_mission_event_system(std::string_view token) noexcept;

// One retained unhandled token (plan 6.3: retained in full, never truncated).
// `system` attributes the token when a decoded list names it; after W5.3 every
// decoded category is handled, so shipped tokens read "unknown" (the field
// stays for forward attribution by later steps).
struct MissionUnhandledToken {
    MissionToken token; // verbatim and complete
    std::string system = "unknown";
};

// Full unhandled-token report: the retained list in retention order plus
// per-system counts (std::map, ordered and stable).
struct MissionUnhandledReport {
    std::vector<MissionUnhandledToken> tokens;
    std::map<std::string, std::size_t> counts_by_system;
};

// Full VM checkpoint state (W5.5): every value member of MissionRuntime
// except the borrowed definition. Plain copyable data in the runtime's stable
// row order. capture_state() copies it out; restore_state() validates it
// against the current definition (row counts and objective object indices)
// and then replaces the runtime state atomically. The pending token queue and
// the unhandled report are included, so a restored run reproduces the same
// subsequent command stream for the same input tokens.
struct MissionRuntimeSnapshot {
    std::uint64_t tick = 0;
    std::uint64_t token_sequence = 0;
    std::uint64_t command_sequence = 0;
    std::vector<MissionObjectiveState> objectives;
    std::vector<MissionTriggerState> triggers;
    std::vector<MissionDistanceTriggerState> distance_triggers;
    std::vector<MissionTimerState> timers;
    std::vector<MissionRelayState> relays;
    std::vector<MissionCounterState> counters;
    std::vector<MissionDialogState> dialogs;
    std::vector<MissionSpawnState> spawns;
    std::vector<MissionSpawnedActor> spawned;
    std::vector<MissionTeleportState> teleports;
    std::vector<MissionMovieState> movies;
    std::vector<MissionSequencerState> sequencers;
    std::vector<MissionCyclicalState> cyclicals;
    std::vector<MissionClassTokenState> class_tokens;
    std::optional<std::size_t> current_objective;
    std::optional<std::size_t> last_completed;
    std::optional<std::pair<std::size_t, std::string>> music;
    MissionGlobalState globals;
    std::deque<MissionToken> pending;
    MissionUnhandledReport unhandled;
};

// The deterministic mission VM. Built once from a decoded MissionDefinition;
// advanced by explicit calls only. All public methods are total (they do not
// fail): the VM has no error path on valid or invalid input, so no JCResult
// is returned — a fallible contract here would only paper over the
// never-fail design (docs/implementation-plan.md 4.4 applies to readers).
class MissionRuntime {
public:
    // Builds VM state from a decoded mission. The definition must outlive the
    // runtime (it is referenced, not copied). Per-object state rows for
    // triggers, timers, relays, counters, dialogs and spawn points are
    // created here in root order; objective rows are created on first add.
    explicit MissionRuntime(const MissionDefinition &definition);

    // --- clock (plan 6.1) ---------------------------------------------------

    // Current fixed-clock tick; starts at 0. Never reads a wall clock.
    std::uint64_t tick() const noexcept { return tick_; }

    // Advances the clock by `ticks` fixed steps, fires every timer whose
    // deadline is reached in root order (one-shot; fire tokens chain into the
    // pending queue), then drains the queue. Fire-and-drain repeats until no
    // new timer becomes due, so a chain that starts another due timer (delay
    // 0) fires within the same call. Returns every command emitted by this
    // call in emission order. advance(0) only fires due timers and drains.
    std::vector<WorldCommand> advance(std::uint64_t ticks);

    // Emits the present spawns — spawn points with empty spawn_trigger_tokens
    // (2.8) — in root order, and records them in the spawned-actor
    // bookkeeping. Idempotent: a second call emits nothing and changes
    // nothing. Returns the commands (empty after the first call).
    std::vector<WorldCommand> start_level();

    // --- event processing ---------------------------------------------------

    // Handles one external token. The token is matched against every decoded
    // handled list (fixed system order — objective, trigger, timer, relay,
    // counter, dialog, music, spawn — and root order within a system, so a
    // token naming several listeners is broadcast to all of them). Effects:
    //
    //  - objective add: creates the objective row (status active, added_tick)
    //    and makes it current; re-add is idempotent.
    //  - objective complete: an existing ACTIVE objective becomes completed
    //    (completed_tick, last_completed updated, current recomputed); an
    //    already-satisfied objective is idempotent; an absent objective is
    //    handled-rejected (recognized, no effect, not unhandled).
    //  - objective force: only an ACTIVE objective becomes force_completed;
    //    absent or non-active is handled-rejected (8.3); already-satisfied is
    //    idempotent.
    //  - objective next (native interpretation): an ACTIVE objective X makes
    //    the current objective the first active objective added after X in
    //    add order, or none when there is no later active objective; X stays
    //    active. Absent or non-active X is handled-rejected.
    //  - trigger enable: enabled triggers stay enabled (idempotent).
    //  - trigger disable (W12.3): the decoded 0xcd4ec2fa event list is the
    //    trigger's disable list (jcause N2.4); a matching token disables the
    //    trigger (already disabled is idempotent). Enable is applied before
    //    disable for a token in both lists (reference gate order).
    //  - timer listen: a not-yet-started timer starts with
    //    deadline = tick + llround(delay_seconds * kMissionTicksPerSecond)
    //    (delay absent => deadline = current tick); listening again while
    //    started or fired is idempotent (one-shot, repeat ignored).
    //  - relay extra lists (W14.8): extra_enable sets the relay enabled,
    //    extra_disable clears it (reference CRelay, jcause N2.6). Per event
    //    the order is enable, then in/out, then disable, so a token in both
    //    the in and disable lists still fires once (A3M19 self-disable).
    //  - relay in (one-shot): an enabled, not-yet-fired relay fires and
    //    queues its out_tokens; a disabled or fired relay never fires (8.3).
    //    Re-enabling after a fire is inert because out_fired stays set.
    //  - counter enable: arms the counter (idempotent). add/remove count up/
    //    down only while armed (a disarmed counter ignores them — documented,
    //    handled, not unhandled); remove floors at zero. Reaching `target`
    //    completes the counter. complete_events tokens complete an armed
    //    counter directly. reset_events clear count and completed (armed or
    //    not). A counter without target can only complete via complete_events.
    //  - dialog start: an idle dialog becomes active and emits play_audio
    //    with its sound asset (no command when the asset is absent); an
    //    active/finished dialog is idempotent. dialog finish: an active
    //    dialog becomes finished; idle/finished is handled-rejected.
    //  - music start: selects the asset (emits start_music, replaces the
    //    current track); starting the already-current asset is idempotent; a
    //    music object without an asset is a documented no-op. music
    //    stop/switch: clears the current track only when the token text names
    //    the active asset (8.2), emitting stop_music; otherwise no effect.
    //  - spawn trigger: a deferred spawn point that has not spawned emits its
    //    spawn_* command and records the actor; re-trigger is idempotent.
    //  - spawn lifecycle (W5.3): a spawn point's spawned_tokens are queued
    //    once when its actor spawns; a destroy/killed token marks the row and
    //    emits enable_actor(false) (native reading: lifecycle disables the
    //    actor in the registry).
    //  - teleport (W5.3): an event fires the decoded CTeleport position once
    //    per object (enabled flag honoured; repeated events are idempotent).
    //  - movie (W5.3): play queues queue_movie(enabled=true) plus start event
    //    tokens; stop/skip while playing queues queue_movie(enabled=false)
    //    plus end event tokens. Repeats are idempotent.
    //  - sequencer (W5.3 disposition): the start command sets started; the
    //    `.seq` timeline runtime is W5.4.
    //  - cyclical (W5.3): the advance token fires the current entry and moves
    //    the cursor (wrap when loop_flag != 0, stop at the end otherwise);
    //    the stop list disables it. Native reading of jcause N9.11.
    //  - class token rows (W5.3): action-icon show/hide emit show_hud with the
    //    authored action token; actor visibility tokens emit enable_actor;
    //    every other class list is recognized and recorded in
    //    MissionClassTokenState (documented inert disposition, never
    //    invented into an effect).
    //  - global state tokens (W5.3, docs 8.3): show_hud/hide_hud toggle HUD
    //    visibility, invulnerable_rico/vulnerable_rico toggle invulnerability,
    //    ai_blind_all/ai_unblind_all toggle AI blindness (each emits the
    //    matching WorldCommand only on a state change) and memorysave/
    //    delayedmemorysave emit capture_checkpoint (the delay is not
    //    modelled; every request emits).
    //
    // Produced mission events (relay out, timer fire, trigger fire, counter
    // complete events) chain through the pending queue, drained FIFO after
    // the input token (capped at kMaxPendingTokensPerDrain per call; the
    // remainder stays pending). A token that matched no handled list is
    // retained in full in the unhandled report and counted by system.
    // Returns every command emitted by this call, in emission order.
    std::vector<WorldCommand> process(const MissionToken &token);

    // Samples every enabled trigger against `position` (the player position),
    // then every enabled distance trigger, in root order.
    //
    // CTrigger (docs 2.8; jcause N2.4): the volume is the decoded OBB
    // (MissionTriggerVolume: half-extent = matrix row length * 0.5, row length
    // is the diameter, axes are the normalized rows). A hand-built definition
    // without the decoded volume falls back to the same OBB test on its common
    // transform. A degenerate row or a missing transform never contains.
    // Each outside->inside transition of an enabled trigger fires it: its
    // action_tokens queue (the 0xcd4ec2fa event list is the disable list and
    // is never fired on entry, jcause N2.4). Exiting sets inside=false
    // without firing; re-entering fires again. Disabled or transform-less
    // triggers never fire.
    //
    // CDistanceTrigger (W5.2): the range is the decoded Float32 0x87F9D3FF
    // (metres, A1M1 75); the target is the linked object 0xC3A589BC resolved
    // to a world position in root order (display-name transform/marker, then
    // link marker/transform, then named point), falling back to the trigger's
    // own transform. A trigger without a decoded range never fires. Native
    // interpretation: leaving the range (distance > range) fires action_tokens
    // once per exit edge; returning (distance <= range, boundary inside) fires
    // reset_tokens (0xC840638C) and re-arms. Disabled distance triggers are not
    // sampled.
    //
    // Returns the emitted commands, then drains the queue.
    std::vector<WorldCommand> sample_triggers(MissionVec3 position);

    // W5.5 sequencer end hook: ends one started CSequencerObject row (the
    // session calls it when its `.seq` player reaches the timeline end). Sets
    // started=false and the one-way finished latch, queues the decoded
    // end-event list (0xD8EA41E0), drains the queue and returns the emitted
    // commands. A row that is not started or already finished is a no-op
    // (empty result), so a repeated end report is idempotent.
    std::vector<WorldCommand> finish_sequence(std::size_t row);

    // W11.1 FMV end hook: ends the first playing CGuiFMVObject row (row
    // order) by feeding one authored end token back into the VM. `skipped`
    // selects the skip-event list first (0x884ED8BB), otherwise the stop list
    // (0x334CECAC); the other list is the fallback, and a row with neither
    // reports found=true with an empty token (no token is invented). The
    // token goes through the same matching path as an external token, so the
    // VM clears `playing`, emits queue_movie(enabled=false) and queues the
    // decoded end-event list. No mission clock is read or advanced here: the
    // caller owns the mission and only reports a presentation fact. Returns
    // the end token plus the emitted commands (already drained); a repeated
    // call with no playing row is an empty no-op.
    MissionMovieFinish finish_movie(bool skipped);

    // --- queries --------------------------------------------------------------

    const MissionDefinition &definition() const noexcept { return definition_; }
    const std::vector<MissionObjectiveState> &objectives() const noexcept { return objectives_; }
    const std::vector<MissionTriggerState> &triggers() const noexcept { return triggers_; }
    const std::vector<MissionDistanceTriggerState> &distance_triggers() const noexcept {
        return distance_triggers_;
    }
    const std::vector<MissionTimerState> &timers() const noexcept { return timers_; }
    const std::vector<MissionRelayState> &relays() const noexcept { return relays_; }
    const std::vector<MissionCounterState> &counters() const noexcept { return counters_; }
    const std::vector<MissionDialogState> &dialogs() const noexcept { return dialogs_; }
    const std::vector<MissionSpawnState> &spawns() const noexcept { return spawns_; }
    const std::vector<MissionSpawnedActor> &spawned_actors() const noexcept { return spawned_; }
    const std::vector<MissionTeleportState> &teleports() const noexcept { return teleports_; }
    const std::vector<MissionMovieState> &movies() const noexcept { return movies_; }
    const std::vector<MissionSequencerState> &sequencers() const noexcept { return sequencers_; }
    const std::vector<MissionCyclicalState> &cyclicals() const noexcept { return cyclicals_; }
    const std::vector<MissionClassTokenState> &class_tokens() const noexcept {
        return class_tokens_;
    }
    const MissionGlobalState &globals() const noexcept { return globals_; }

    // Index into objectives() of the current objective — the most recently
    // added objective that is still active; nullopt when none is active.
    std::optional<std::size_t> current_objective() const noexcept { return current_objective_; }

    // Index into objectives() of the most recently satisfied (completed or
    // force_completed) objective, in satisfaction order; nullopt when none.
    std::optional<std::size_t> last_completed_objective() const noexcept { return last_completed_; }

    // Current music track as {source object index, asset name}; nullopt when
    // no music is playing.
    const std::optional<std::pair<std::size_t, std::string>> &current_music() const noexcept {
        return music_;
    }

    // Full unhandled-token report: every token no handled list matched, in
    // retention order, with per-system counts. Never truncated (plan 6.3).
    const MissionUnhandledReport &unhandled_report() const noexcept { return unhandled_; }

    // --- determinism (plan 9.3) ------------------------------------------------

    // Full VM state capture/restore (W5.5 checkpoint). capture_state() returns
    // every value member in row order. restore_state() validates the snapshot
    // against the current definition FIRST (fixed row counts for triggers,
    // timers, relays, counters, dialogs, spawns, teleports, movies, sequencers,
    // cyclicals and class tokens; objective rows must name decoded objects and
    // be unique) and returns false without changing anything on a mismatch.
    // On success it replaces the whole VM state (including the clock, pending
    // queue and unhandled report). The command sink is transient per call and
    // is not part of the snapshot.
    [[nodiscard]] MissionRuntimeSnapshot capture_state() const;
    [[nodiscard]] bool restore_state(const MissionRuntimeSnapshot &snapshot);

    // Canonical 64-bit FNV-1a hash over the whole mission state in fixed
    // field order: clock and emission counters, objectives, triggers,
    // timers, relays, counters, dialogs, music, spawns, spawned-actor
    // bookkeeping, pending queue, unhandled report, then the W5.3 tail
    // sections (teleports, movies, sequencers, cyclicals, class tokens,
    // globals), then the W5.5 `sequencer_end` section ONLY when at least one
    // sequencer row is finished (so a mission that never ended a sequence
    // keeps its pre-W5.5 hash). Strings are hashed whole (length-prefixed,
    // never truncated). Two identical input sequences produce identical
    // hashes; no hash-container iteration order feeds it.
    std::uint64_t state_hash() const noexcept;

    // Per-subsystem canonical hashes (same encoding, one section each), for
    // diagnosing the first divergent subsystem (plan 9.3). Section names are
    // stable: clock, objectives, triggers, timers, relays, counters,
    // dialogs, music, spawns, spawned, pending, unhandled, teleports,
    // movies, sequencers, cyclicals, class_tokens, globals, sequencer_end.
    // Returned in that fixed order (the W5.5 section is appended at the tail).
    std::vector<std::pair<std::string, std::uint64_t>> subsystem_hashes() const;

private:
    // Internal mission systems in fixed application order (plan 6.3 broadcast
    // rule: a token naming several listeners is applied to all of them in
    // this order, root order within a system).
    enum class System : std::uint8_t {
        objective,
        trigger,
        timer,
        relay,
        counter,
        dialog,
        music,
        spawn,
        // W5.3 systems, appended so the original broadcast order is unchanged.
        teleport,
        movie,
        sequencer,
        cyclical,
        class_token,
        global,
    };

    struct TokenMatch {
        System system = System::objective;
        std::size_t object_index = 0;
    };

    // Decoded token lists, built once in the constructor. `handled_` drives
    // process(); after W5.3 every decoded category is handled, so a token
    // that matches nothing here is the unknown retention path. W14.B1: keys
    // are ASCII-folded tokens (jc_token_fold_ascii_ci), so every case variant
    // reaches the same bucket; the native global state table stays out of
    // this map and is matched exact-case by apply_global(). std::map
    // (ordered): iteration never depends on hash order.
    std::map<std::string, std::vector<TokenMatch>> handled_;

    void index_object_lists(const MissionObject &object);
    void index_trigger_lists(const MissionObject &object);
    void index_timer_lists(const MissionObject &object);
    void index_relay_lists(const MissionObject &object);
    void index_counter_lists(const MissionObject &object);
    void index_dialog_lists(const MissionObject &object);
    void index_music_lists(const MissionObject &object);
    void index_spawn_lists(const MissionObject &object);
    void index_teleport_lists(const MissionObject &object);
    void index_movie_lists(const MissionObject &object);
    void index_sequencer_lists(const MissionObject &object);
    void index_cyclical_lists(const MissionObject &object);
    void index_class_lists(const MissionObject &object);
    void index_global_lists();

    // Applies one token (external or synthesized) to all matching listeners.
    // Returns true when at least one handled list matched.
    bool apply_token(const MissionToken &token);

    // Per-system handlers; each returns true when it recognized the token.
    bool apply_objective(const MissionToken &token, std::size_t object_index);
    bool apply_trigger(const MissionToken &token, std::size_t object_index);
    bool apply_timer_listen(const MissionToken &token, std::size_t object_index);
    bool apply_relay_in(const MissionToken &token, std::size_t object_index);
    bool apply_counter(const MissionToken &token, std::size_t object_index);
    bool apply_dialog(const MissionToken &token, std::size_t object_index);
    bool apply_music(const MissionToken &token, std::size_t object_index);
    bool apply_spawn_trigger(const MissionToken &token, std::size_t object_index);
    bool apply_teleport(const MissionToken &token, std::size_t object_index);
    bool apply_movie(const MissionToken &token, std::size_t object_index);
    bool apply_sequencer(const MissionToken &token, std::size_t object_index);
    bool apply_cyclical(const MissionToken &token, std::size_t object_index);
    bool apply_class_token(const MissionToken &token, std::size_t object_index);
    bool apply_global(const MissionToken &token, std::size_t object_index);

    void fire_timer(std::size_t timer_index);
    void fire_trigger(std::size_t trigger_index);
    void emit_spawns(const MissionSpawnState &spawn);
    void record_unhandled(const MissionToken &token);
    void drain_pending();
    void queue_token(std::string_view text, const std::string &origin);
    void emit(WorldCommandKind kind, std::string_view subject, std::uint64_t source,
              bool enabled = true, const MissionVec3 *position = nullptr);

    // Row lookup: object root index -> row index in the per-class state
    // vectors (built in the constructor; objectives are indexed on add).
    std::optional<std::size_t> objective_row(std::size_t object_index) const;

    // FNV-1a section writer for subsystem_hashes/state_hash (section index
    // into the stable section-name table in mission_runtime.cpp).
    void hash_section_into(std::size_t section, std::uint64_t &hash) const;

    std::map<std::size_t, std::size_t> trigger_rows_;
    std::map<std::size_t, std::size_t> distance_trigger_rows_;
    std::map<std::size_t, std::size_t> timer_rows_;
    std::map<std::size_t, std::size_t> relay_rows_;
    std::map<std::size_t, std::size_t> counter_rows_;
    std::map<std::size_t, std::size_t> dialog_rows_;
    std::map<std::size_t, std::size_t> spawn_rows_;
    std::map<std::size_t, std::size_t> teleport_rows_;
    std::map<std::size_t, std::size_t> movie_rows_;
    std::map<std::size_t, std::size_t> sequencer_rows_;
    std::map<std::size_t, std::size_t> cyclical_rows_;
    std::map<std::size_t, std::size_t> class_token_rows_;

    const MissionDefinition &definition_;
    std::uint64_t tick_ = 0;
    std::uint64_t token_sequence_ = 0; // runtime-internal synthesized tokens
    std::uint64_t command_sequence_ = 0;

    std::vector<MissionObjectiveState> objectives_;
    std::vector<MissionTriggerState> triggers_;
    std::vector<MissionDistanceTriggerState> distance_triggers_;
    std::vector<MissionTimerState> timers_;
    std::vector<MissionRelayState> relays_;
    std::vector<MissionCounterState> counters_;
    std::vector<MissionDialogState> dialogs_;
    std::vector<MissionSpawnState> spawns_;
    std::vector<MissionSpawnedActor> spawned_;
    std::vector<MissionTeleportState> teleports_;
    std::vector<MissionMovieState> movies_;
    std::vector<MissionSequencerState> sequencers_;
    std::vector<MissionCyclicalState> cyclicals_;
    std::vector<MissionClassTokenState> class_tokens_;

    std::optional<std::size_t> current_objective_;
    std::optional<std::size_t> last_completed_;
    std::optional<std::pair<std::size_t, std::string>> music_;
    MissionGlobalState globals_;

    std::deque<MissionToken> pending_; // FIFO, drained by process/advance
    MissionUnhandledReport unhandled_;
    std::vector<WorldCommand> command_sink_; // per-call emission buffer
};

} // namespace just_godot
