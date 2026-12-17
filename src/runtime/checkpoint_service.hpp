#pragma once
#include "core/jc_error.hpp"
#include "runtime/save_system.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace just_godot {
// ---------------------------------------------------------------------------
// Checkpoint service — docs/next-steps.md step 11 (SAVES + CHECKPOINTS, M12):
// the pure-C++, deterministic, engine-independent seam that consumes the
// checkpoint requests recorded by step 2 (the world-command consumer's
// capture_checkpoint effects) and services them at fixed-step boundaries
// using the save system (save_system.hpp). This is the deferred checkpoint
// servicing piece the save system and the realizer both point at.
//
// Provenance (docs/implementation-plan.md section 1.3):
//  - Fixed-step servicing is a LABELLED NATIVE POLICY: the fixed-step
//    boundary is the servicing moment; a request services when its servicing
//    tick is <= the current fixed tick. The original game's exact servicing
//    policy (which boundary a delayed checkpoint lands on) is not decoded in
//    this repository, so the delay is a caller-supplied policy knob
//    (JCCheckpointServicePolicy::delayed_delay_ticks) and this seam never
//    fabricates a specific delay in ticks.
//  - Immediate vs delayed checkpoint requests are DISTINCT by design: the
//    save system keeps them as distinct record kinds, checkpoint_immediate /
//    checkpoint_delayed (save_system.hpp; docs/next-steps.md step 11:
//    "immediate vs delayed remain distinct records"). This service keeps the
//    two request kinds distinct end to end (request kind -> serviced entry
//    kind) and services them by the same fixed-step rule, with the delay knob
//    applying to the delayed kind only.
//  - The REQUEST INPUT is an injected list of JCCheckpointRequest. The step-2
//    realizer records the consumer's JCCheckpointEffect = {tick, sequence}
//    (world_command_consumer.hpp) in report().checkpoints, but the effect
//    carries no immediate/delayed kind and no checkpoint id, and the realizer
//    is not modified here; bridging the realizer's recorded effects into this
//    service's request list (assigning kind + id) is a later integration.
//  - The CAPTURED RECORD SET is synthetic in this increment: callers inject
//    the current JCStateRecordSet at each service boundary (tests use
//    synthetic records). Hooking the real player/physics/mission/actor
//    systems into the record set is a later integration (DEFERRED, step 11);
//    nothing here claims decoded game-state parity.
//  - Deferred (documented, not invented here): real game-state capture/
//    restore wiring; cross-process export/import; save-file I/O (this service
//    works on in-memory blobs via the save system); the specific delayed
//    checkpoint delay in ticks (not decoded — policy knob); consuming the
//    realizer's recorded effect list directly (the effect has no kind/id).
//
// Layering:
//  - Lives in src/runtime (jc_runtime) like the other runtime service seams
//    (save_system.hpp, world_command_realizer.hpp). Depends only on jc_core
//    (JCResult/JCError) and the save system (jc_serialize_state_records,
//    jc_state_set_hash, jc_apply_state_restore, JCStateRestoreGate) — both
//    already inside jc_runtime.
//  - No Godot types, no wall clock, no randomness, no hidden globals, no
//    map-iteration-order dependence. Deterministic: identical requests +
//    ticks + state sequence produce identical blobs, store and state_hash.
//
// Servicing model (labelled native):
//  - Requests are submitted (submit/submit_all) and stay PENDING in
//    submission order until serviced.
//  - service_due(current_tick, current_state) services every pending request
//    whose servicing tick is <= current_tick, in submission order:
//      immediate: servicing tick = request tick
//      delayed:   servicing tick = request tick + delayed_delay_ticks
//    A servicing tick that would overflow u64 never becomes due — the
//    request stays pending, deterministically.
//  - Each service_due call captures the CURRENT record set ONCE: the set is
//    serialized via jc_serialize_state_records and every request due at that
//    boundary stores the same deterministic blob, its canonical state hash
//    and a 1-based store sequence in service order. served_tick is the fixed
//    tick at which service_due ran (the servicing moment); it is >= the
//    request's servicing tick (equal when the caller services exactly on the
//    boundary). Servicing is atomic: a serialization failure (invalid record
//    set) rejects the whole call and leaves pending/store untouched.
//  - Restore is EXPLICIT and DEFAULT-OFF: restore() forwards to
//    jc_apply_state_restore with the caller's JCStateRestoreGate (default
//    constructed = restore_enabled false = refused with the named reason
//    restore_not_requested, target untouched).
//
// Failure naming (stable lowercase reasons; invalid_argument unless noted):
//  - duplicate_checkpoint_id: the id already exists in pending or in the
//    store (ids are unique for the life of the service instance).
//  - unknown_request_kind: the kind is outside JCCheckpointRequestKind.
//  - checkpoint_not_found (out_of_range): restore() on an id the store does
//    not hold.
//  - Serialization/restore failures are forwarded verbatim from the save
//    system (named JCStateValidationError / JCStateRestoreRefusal reasons).
// ---------------------------------------------------------------------------
// Request kind labels. immediate and delayed are distinct by design (the
// save system's checkpoint_immediate / checkpoint_delayed record kinds);
// the fixed-step servicing rule differs only in the delay knob.
enum class JCCheckpointRequestKind : std::uint8_t {
    immediate = 0, // services at its own request tick
    delayed = 1,   // services at request tick + delayed_delay_ticks
};
// Returns the stable lowercase name of a request kind; out-of-range values
// return "unknown". Deterministic and allocation-free.
const char *jc_checkpoint_request_kind_name(JCCheckpointRequestKind kind) noexcept;
// One checkpoint request: a stable id unique within the service instance
// (pending + store for its life), the tick the request was recorded at
// (the captured moment), and the kind. Injected input — see the header note
// on the realizer's recorded effects (no kind/id fields on JCCheckpointEffect).
struct JCCheckpointRequest {
    std::uint32_t checkpoint_id = 0;
    std::uint64_t tick = 0;
    JCCheckpointRequestKind kind = JCCheckpointRequestKind::immediate;
};
// Value equality on all fields.
inline bool operator==(const JCCheckpointRequest &lhs, const JCCheckpointRequest &rhs) {
    return lhs.checkpoint_id == rhs.checkpoint_id && lhs.tick == rhs.tick && lhs.kind == rhs.kind;
}
// Fixed-step servicing policy (labelled native). delayed_delay_ticks is the
// caller-supplied delay knob for the delayed kind: the decoded delay is not
// known, so no specific value is fabricated here. The default (0) services
// delayed requests at their request tick — the same boundary as immediate —
// and is documented as the identity knob, not a decoded value.
struct JCCheckpointServicePolicy {
    std::uint64_t delayed_delay_ticks = 0;
};
// Value equality on all fields.
inline bool operator==(const JCCheckpointServicePolicy &lhs, const JCCheckpointServicePolicy &rhs) {
    return lhs.delayed_delay_ticks == rhs.delayed_delay_ticks;
}
// One serviced checkpoint: the request verbatim (id, request tick, kind) plus
// the servicing moment, the 1-based store sequence (service order), the
// save-system blob of the captured record set, and that set's canonical hash.
struct JCServicedCheckpoint {
    std::uint32_t checkpoint_id = 0;
    std::uint64_t request_tick = 0;
    std::uint64_t served_tick = 0;
    JCCheckpointRequestKind kind = JCCheckpointRequestKind::immediate;
    std::uint64_t sequence = 0;
    std::vector<std::uint8_t> blob;
    std::uint64_t state_hash = 0;
};
// Value equality on all fields (blob compared byte-for-byte).
inline bool operator==(const JCServicedCheckpoint &lhs, const JCServicedCheckpoint &rhs) {
    return lhs.checkpoint_id == rhs.checkpoint_id && lhs.request_tick == rhs.request_tick &&
           lhs.served_tick == rhs.served_tick && lhs.kind == rhs.kind &&
           lhs.sequence == rhs.sequence && lhs.blob == rhs.blob && lhs.state_hash == rhs.state_hash;
}
// ---------------------------------------------------------------------------
// The deterministic checkpoint service. Built once per mission/session; the
// game loop advances the fixed tick and calls service_due at boundaries
// (this seam never reads a wall clock). All methods are deterministic: no
// hash containers, no iteration-order dependence, no randomness.
class JCCheckpointService {
public:
    // Builds a service with the given servicing policy (delay knob).
    explicit JCCheckpointService(JCCheckpointServicePolicy policy = {});
    // The servicing policy in use (inspection).
    const JCCheckpointServicePolicy &policy() const noexcept { return policy_; }
    // Submits one request. Inputs: the request (kind in range; checkpoint_id
    // unique across pending + store for the life of the instance). Outputs:
    // the pending index the request was stored at. Errors (invalid_argument):
    // unknown_request_kind, duplicate_checkpoint_id. On error nothing is
    // appended. Deterministic.
    [[nodiscard]] JCResult<std::size_t> submit(const JCCheckpointRequest &request);
    // Submits a batch atomically: the whole batch is validated first (kinds
    // in range; ids unique across pending + store and within the batch) and
    // only then appended in order. Inputs: the requests. Outputs: the pending
    // count after the batch. Errors (invalid_argument): the same named
    // reasons as submit; on error NO request of the batch is appended.
    [[nodiscard]] JCResult<std::size_t> submit_all(std::span<const JCCheckpointRequest> requests);
    // Services every pending request whose servicing tick is <= current_tick,
    // in submission order, capturing current_state once (see the servicing
    // model above). Inputs: the current fixed tick and the current record
    // set. Outputs: the serviced entries in service order (empty when nothing
    // is due — a no-op that leaves pending/store untouched). Errors: the
    // save system's named validation reasons when the record set cannot be
    // serialized; on error the whole call is rejected (atomic, no partial
    // service). Deterministic: identical requests + ticks + state produce
    // identical entries.
    [[nodiscard]] JCResult<std::vector<JCServicedCheckpoint>>
    service_due(std::uint64_t current_tick, const JCStateRecordSet &current_state);
    // --- inspection ---------------------------------------------------------
    // The pending requests in submission order (un-serviced requests stay
    // pending until their servicing tick is reached).
    const std::vector<JCCheckpointRequest> &pending() const noexcept { return pending_; }
    std::size_t pending_count() const noexcept { return pending_.size(); }
    // The serviced checkpoints in store order (service order; 1-based
    // sequences). Linear scan on lookup — deterministic, no hash container.
    const std::vector<JCServicedCheckpoint> &checkpoints() const noexcept { return store_; }
    // The stored entry with the given id, or nullptr (first match in store
    // order; ids are unique, so the lookup is total).
    const JCServicedCheckpoint *find_checkpoint(std::uint32_t checkpoint_id) const noexcept;
    // --- restore (explicit, DEFAULT-OFF) --------------------------------------
    // Restores one serviced checkpoint into the target via the save system's
    // full restore seam (jc_apply_state_restore): deserialize + validate the
    // stored blob, apply the gate, then replace the target atomically. The
    // gate is caller-supplied; the default-constructed gate has
    // restore_enabled false, so an unrequested restore is refused with the
    // named reason restore_not_requested and the target is untouched.
    // Inputs: the target record set (replaced on success), the checkpoint id,
    // the gate. Outputs: the number of records applied. Errors:
    // checkpoint_not_found (out_of_range) for an unknown id, plus every
    // save-system refusal/validation reason (gate, backend, mission, format);
    // on every failure the target is byte-for-byte untouched. Deterministic.
    [[nodiscard]] JCResult<std::size_t>
    restore(JCStateRecordSet &target, std::uint32_t checkpoint_id,
            const JCStateRestoreGate &gate = JCStateRestoreGate{}) const;
    // Canonical 64-bit FNV-1a hash over the whole service state in fixed
    // order: the policy knob, then the pending requests (size then id, tick,
    // kind), then the store (size then every entry: id, request tick, served
    // tick, kind, sequence, state hash, blob bytes). Two identical request +
    // tick + state sequences produce identical hashes; no hash-container
    // iteration order feeds it. Used by the determinism tests.
    std::uint64_t state_hash() const noexcept;

private:
    JCCheckpointServicePolicy policy_;
    std::vector<JCCheckpointRequest> pending_; // submission order
    std::vector<JCServicedCheckpoint> store_;  // service order
    std::uint64_t next_sequence_ = 1;          // 1-based store sequences
};
} // namespace just_godot
