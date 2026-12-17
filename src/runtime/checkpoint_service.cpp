#include "runtime/checkpoint_service.hpp"

#include <limits>
#include <string>
#include <utility>

namespace just_godot {
namespace {
// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as save_system.cpp / world_command_consumer.cpp /
// spawn_sink.cpp: length-prefixed complete strings, fixed field order,
// floats hashed by IEEE-754 bit pattern, no hash-container iteration order.
// The helpers are file-local by design — the seams do not share a hash
// utility.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;
// Canonical section name of the service-state hash domain (mixed first so a
// service state never collides across hash domains).
constexpr const char *kServiceSection = "jc_checkpoint_service";
void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}
void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}
void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}
// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}
// --- error helper -------------------------------------------------------------
// Named-reason errors for this seam (the save system forwards its own named
// reasons verbatim; they are never re-wrapped here).
JCError service_error(JCErrorCode code, std::string_view reason) {
    JCError error;
    error.code = code;
    error.source = "jc_checkpoint_service";
    error.offset = 0;
    error.reason = std::string(reason);
    return error;
}
// True for the two in-range request kinds; an out-of-range cast rejects with
// the named reason unknown_request_kind.
bool known_kind(JCCheckpointRequestKind kind) noexcept {
    return kind == JCCheckpointRequestKind::immediate || kind == JCCheckpointRequestKind::delayed;
}
// Id membership scans (linear, deterministic — no hash container). Ids are
// unique across pending + store for the life of the service instance.
bool id_in_pending(const std::vector<JCCheckpointRequest> &pending,
                   std::uint32_t checkpoint_id) noexcept {
    for (const JCCheckpointRequest &request : pending) {
        if (request.checkpoint_id == checkpoint_id) {
            return true;
        }
    }
    return false;
}
bool id_in_store(const std::vector<JCServicedCheckpoint> &store,
                 std::uint32_t checkpoint_id) noexcept {
    for (const JCServicedCheckpoint &entry : store) {
        if (entry.checkpoint_id == checkpoint_id) {
            return true;
        }
    }
    return false;
}
} // namespace
const char *jc_checkpoint_request_kind_name(JCCheckpointRequestKind kind) noexcept {
    switch (kind) {
    case JCCheckpointRequestKind::immediate:
        return "immediate";
    case JCCheckpointRequestKind::delayed:
        return "delayed";
    }
    return "unknown";
}
JCCheckpointService::JCCheckpointService(JCCheckpointServicePolicy policy) : policy_(policy) {}
JCResult<std::size_t> JCCheckpointService::submit(const JCCheckpointRequest &request) {
    // Validate first; on any rejection nothing is appended.
    if (!known_kind(request.kind)) {
        return JCResult<std::size_t>::err(
            service_error(JCErrorCode::invalid_argument, "unknown_request_kind"));
    }
    if (id_in_pending(pending_, request.checkpoint_id) ||
        id_in_store(store_, request.checkpoint_id)) {
        return JCResult<std::size_t>::err(
            service_error(JCErrorCode::invalid_argument, "duplicate_checkpoint_id"));
    }
    const std::size_t index = pending_.size();
    pending_.push_back(request);
    return JCResult<std::size_t>::ok(index);
}
JCResult<std::size_t>
JCCheckpointService::submit_all(std::span<const JCCheckpointRequest> requests) {
    // Validate the WHOLE batch first (kinds, then duplicates against pending,
    // the store and the batch itself); on any rejection no request is
    // appended — the batch is atomic.
    for (const JCCheckpointRequest &request : requests) {
        if (!known_kind(request.kind)) {
            return JCResult<std::size_t>::err(
                service_error(JCErrorCode::invalid_argument, "unknown_request_kind"));
        }
    }
    for (std::size_t index = 0; index < requests.size(); ++index) {
        const std::uint32_t checkpoint_id = requests[index].checkpoint_id;
        if (id_in_pending(pending_, checkpoint_id) || id_in_store(store_, checkpoint_id)) {
            return JCResult<std::size_t>::err(
                service_error(JCErrorCode::invalid_argument, "duplicate_checkpoint_id"));
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (requests[other].checkpoint_id == checkpoint_id) {
                return JCResult<std::size_t>::err(
                    service_error(JCErrorCode::invalid_argument, "duplicate_checkpoint_id"));
            }
        }
    }
    for (const JCCheckpointRequest &request : requests) {
        pending_.push_back(request);
    }
    return JCResult<std::size_t>::ok(pending_.size());
}
JCResult<std::vector<JCServicedCheckpoint>>
JCCheckpointService::service_due(std::uint64_t current_tick,
                                 const JCStateRecordSet &current_state) {
    // Partition pending into due / not-due in submission order. The servicing
    // tick is the request tick (immediate) or request tick + the policy delay
    // knob (delayed); a servicing tick that would overflow u64 never becomes
    // due — the request stays pending, deterministically.
    std::vector<const JCCheckpointRequest *> due;
    std::vector<const JCCheckpointRequest *> rest;
    for (const JCCheckpointRequest &request : pending_) {
        const std::uint64_t delay =
            request.kind == JCCheckpointRequestKind::delayed ? policy_.delayed_delay_ticks : 0;
        const bool overflow =
            delay != 0 && request.tick > (std::numeric_limits<std::uint64_t>::max() - delay);
        if (!overflow && request.tick + delay <= current_tick) {
            due.push_back(&request);
        } else {
            rest.push_back(&request);
        }
    }
    if (due.empty()) {
        // Nothing due: a no-op that leaves pending/store untouched.
        return JCResult<std::vector<JCServicedCheckpoint>>::ok(std::vector<JCServicedCheckpoint>{});
    }
    // Capture the current record set ONCE (validation-first: the save system
    // serializes only a valid set and produces no bytes on failure; any
    // rejection rejects the whole call with the named reason, pending/store
    // untouched — atomic, no partial service).
    JCResult<std::vector<std::uint8_t>> blob = jc_serialize_state_records(current_state);
    if (!blob) {
        return JCResult<std::vector<JCServicedCheckpoint>>::err(std::move(blob.error()));
    }
    const std::uint64_t state_hash = jc_state_set_hash(current_state);
    // Service the due requests in submission order; every entry stores the
    // shared deterministic blob, its canonical state hash and a 1-based
    // store sequence (service order). served_tick is the current fixed tick
    // (the servicing moment), never earlier than the request's servicing tick.
    std::vector<JCServicedCheckpoint> serviced;
    serviced.reserve(due.size());
    for (const JCCheckpointRequest *request : due) {
        JCServicedCheckpoint entry;
        entry.checkpoint_id = request->checkpoint_id;
        entry.request_tick = request->tick;
        entry.served_tick = current_tick;
        entry.kind = request->kind;
        entry.sequence = next_sequence_++;
        entry.blob = blob.value();
        entry.state_hash = state_hash;
        serviced.push_back(std::move(entry));
    }
    // Rebuild pending from the not-due requests (submission order kept), then
    // append the serviced entries to the store in service order.
    std::vector<JCCheckpointRequest> kept;
    kept.reserve(rest.size());
    for (const JCCheckpointRequest *request : rest) {
        kept.push_back(*request);
    }
    pending_ = std::move(kept);
    for (const JCServicedCheckpoint &entry : serviced) {
        store_.push_back(entry);
    }
    return JCResult<std::vector<JCServicedCheckpoint>>::ok(std::move(serviced));
}
const JCServicedCheckpoint *
JCCheckpointService::find_checkpoint(std::uint32_t checkpoint_id) const noexcept {
    // Linear scan in store order — deterministic, no hash container. Ids are
    // unique, so the first match is the only match.
    for (const JCServicedCheckpoint &entry : store_) {
        if (entry.checkpoint_id == checkpoint_id) {
            return &entry;
        }
    }
    return nullptr;
}
JCResult<std::size_t> JCCheckpointService::restore(JCStateRecordSet &target,
                                                   std::uint32_t checkpoint_id,
                                                   const JCStateRestoreGate &gate) const {
    const JCServicedCheckpoint *entry = find_checkpoint(checkpoint_id);
    if (entry == nullptr) {
        return JCResult<std::size_t>::err(
            service_error(JCErrorCode::out_of_range, "checkpoint_not_found"));
    }
    // Forward to the save system's full restore seam: deserialize + validate
    // the stored blob, apply the gate (default constructed = DEFAULT-OFF =
    // refused with restore_not_requested before any mutation), then replace
    // the target atomically. Every failure leaves the target untouched.
    return jc_apply_state_restore(target, entry->blob, gate);
}
std::uint64_t JCCheckpointService::state_hash() const noexcept {
    // Canonical order: section name, policy knob, pending (size then id,
    // tick, kind), store (size then every entry: id, request tick, served
    // tick, kind, sequence, state hash, blob bytes). No hash-container
    // iteration order feeds it; identical sequences produce identical hashes.
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kServiceSection);
    mix_u64(hash, policy_.delayed_delay_ticks);
    mix_u64(hash, static_cast<std::uint64_t>(pending_.size()));
    for (const JCCheckpointRequest &request : pending_) {
        mix_u32(hash, request.checkpoint_id);
        mix_u64(hash, request.tick);
        mix_byte(hash, static_cast<std::uint8_t>(request.kind));
    }
    mix_u64(hash, static_cast<std::uint64_t>(store_.size()));
    for (const JCServicedCheckpoint &entry : store_) {
        mix_u32(hash, entry.checkpoint_id);
        mix_u64(hash, entry.request_tick);
        mix_u64(hash, entry.served_tick);
        mix_byte(hash, static_cast<std::uint8_t>(entry.kind));
        mix_u64(hash, entry.sequence);
        mix_u64(hash, entry.state_hash);
        mix_u64(hash, static_cast<std::uint64_t>(entry.blob.size()));
        for (const std::uint8_t byte : entry.blob) {
            mix_byte(hash, byte);
        }
    }
    return hash;
}
} // namespace just_godot
