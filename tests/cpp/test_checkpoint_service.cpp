// Checkpoint service tests (docs/next-steps.md step 11, SAVES + CHECKPOINTS
// M12): the fixed-step checkpoint servicing seam (src/runtime/checkpoint_service.hpp).
// Synthetic record sets and synthetic checkpoint requests only — no corpus,
// no Godot, no wall clock, no randomness, no original assets, no realizer
// consumption (the injected request list is the documented input; the effect
// carries no kind/id). Covers: fixed-step servicing (immediate services at
// its own tick; delayed does not service early; the delay knob is labelled
// policy), immediate vs delayed remain distinct records, blob round-trip
// through the save system, restore is explicit + DEFAULT-OFF (unrequested
// restore refused with the named reason, target untouched), gated restore
// returns the target to the captured state, gate refusals forwarded with
// named reasons, determinism (identical sequences -> identical blobs, store
// and state_hash; perturbed -> different), un-serviced requests stay pending,
// duplicate/unknown-kind rejection with batch atomicity, overflow never
// services, and atomic rejection of an invalid current state.
#include "runtime/checkpoint_service.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace just_godot;

namespace {
// Synthetic record set (deterministic; health perturbs the float field for
// the determinism/perturbation tests). Real game-state capture is a later
// integration — these records stand in for it by design.
JCStateRecordSet make_state(float health = 100.0F) {
    JCStateRecordSet records;
    JCStateRecord cursor;
    cursor.kind = JCRecordKind::mission_cursor;
    cursor.stable_id = 7;
    cursor.payload = JCMissionCursorRecord{1, 3};
    records.push_back(cursor);
    JCStateRecord player;
    player.kind = JCRecordKind::player_state;
    player.stable_id = 1;
    player.payload = JCPlayerStateRecord{health, 50.0F, 30, 2};
    records.push_back(player);
    JCStateRecord rng;
    rng.kind = JCRecordKind::rng_state;
    rng.stable_id = 9;
    rng.payload = JCRngStateRecord{0x1234ull};
    records.push_back(rng);
    return records;
}
// Synthetic request builder.
JCCheckpointRequest make_request(std::uint32_t checkpoint_id, std::uint64_t tick,
                                 JCCheckpointRequestKind kind) {
    JCCheckpointRequest request;
    request.checkpoint_id = checkpoint_id;
    request.tick = tick;
    request.kind = kind;
    return request;
}
// Serializes a record set through the save system (test helper; the tests
// only ever feed valid sets except where rejection is the target).
std::vector<std::uint8_t> serialize_records(const JCStateRecordSet &records) {
    JCResult<std::vector<std::uint8_t>> result = jc_serialize_state_records(records);
    REQUIRE(result.has_value());
    return std::move(result.value());
}
// Two record sets are equal when their deterministic serializations are
// byte-identical (the seam's equality is bytes, not struct identity).
bool same_records(const JCStateRecordSet &lhs, const JCStateRecordSet &rhs) {
    return serialize_records(lhs) == serialize_records(rhs);
}
// One full deterministic run of the shared fixture sequence: build, submit,
// service across three boundaries. Returned by value; the determinism tests
// run it twice and compare everything.
struct RunResult {
    JCCheckpointService service;
    std::vector<JCServicedCheckpoint> first;
    std::vector<JCServicedCheckpoint> second;
    std::vector<JCServicedCheckpoint> third;
};
RunResult run_sequence(float health = 100.0F) {
    RunResult run;
    run.service = JCCheckpointService(JCCheckpointServicePolicy{5});
    REQUIRE(
        run.service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE(run.service.submit(make_request(2, 12, JCCheckpointRequestKind::delayed)).has_value());
    REQUIRE(run.service.submit(make_request(3, 20, JCCheckpointRequestKind::delayed)).has_value());
    // Boundary 10: only the immediate request is due (delayed@12 services at
    // 17, delayed@20 at 25).
    JCResult<std::vector<JCServicedCheckpoint>> first =
        run.service.service_due(10, make_state(health));
    REQUIRE(first.has_value());
    run.first = std::move(first.value());
    // Boundary 17: delayed@12 (servicing tick 17) services; delayed@20 not.
    JCResult<std::vector<JCServicedCheckpoint>> second =
        run.service.service_due(17, make_state(health));
    REQUIRE(second.has_value());
    run.second = std::move(second.value());
    // Boundary 25: delayed@20 services.
    JCResult<std::vector<JCServicedCheckpoint>> third =
        run.service.service_due(25, make_state(health));
    REQUIRE(third.has_value());
    run.third = std::move(third.value());
    return run;
}
} // namespace

TEST_CASE("checkpoint service: immediate request services at its own tick") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    // Before the boundary: nothing services, the request stays pending.
    JCResult<std::vector<JCServicedCheckpoint>> early = service.service_due(9, make_state());
    REQUIRE(early.has_value());
    REQUIRE(early.value().empty());
    REQUIRE(service.pending_count() == 1);
    REQUIRE(service.checkpoints().empty());
    // At the boundary: the immediate request services at its own tick.
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, make_state());
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    REQUIRE(due.value().at(0).checkpoint_id == 1);
    REQUIRE(due.value().at(0).request_tick == 10);
    REQUIRE(due.value().at(0).served_tick == 10);
    REQUIRE(due.value().at(0).kind == JCCheckpointRequestKind::immediate);
    REQUIRE(due.value().at(0).sequence == 1);
    REQUIRE(service.pending_count() == 0);
    REQUIRE(service.find_checkpoint(1) != nullptr);
    // A second call at the same tick must not double-service.
    JCResult<std::vector<JCServicedCheckpoint>> again = service.service_due(10, make_state());
    REQUIRE(again.has_value());
    REQUIRE(again.value().empty());
    REQUIRE(service.checkpoints().size() == 1);
}

TEST_CASE("checkpoint service: delayed request does not service early") {
    JCCheckpointService service(JCCheckpointServicePolicy{5});
    REQUIRE(service.policy().delayed_delay_ticks == 5);
    REQUIRE(service.submit(make_request(2, 10, JCCheckpointRequestKind::delayed)).has_value());
    // Servicing tick = 10 + 5 = 15: tick 14 does not service, 15 does.
    JCResult<std::vector<JCServicedCheckpoint>> early = service.service_due(14, make_state());
    REQUIRE(early.has_value());
    REQUIRE(early.value().empty());
    REQUIRE(service.pending_count() == 1);
    REQUIRE(service.checkpoints().empty());
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(15, make_state());
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    REQUIRE(due.value().at(0).request_tick == 10);
    REQUIRE(due.value().at(0).served_tick == 15);
    REQUIRE(due.value().at(0).kind == JCCheckpointRequestKind::delayed);
}

TEST_CASE("checkpoint service: default delay knob services delayed at its request tick") {
    // Documented identity knob: the decoded delay is unknown, so the default
    // (0) services delayed requests at their request tick — the same boundary
    // as immediate. Labelled policy, never a fabricated decoded value.
    JCCheckpointService service;
    REQUIRE(service.policy().delayed_delay_ticks == 0);
    REQUIRE(service.submit(make_request(2, 10, JCCheckpointRequestKind::delayed)).has_value());
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, make_state());
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    REQUIRE(due.value().at(0).kind == JCCheckpointRequestKind::delayed);
    REQUIRE(due.value().at(0).served_tick == 10);
}

TEST_CASE("checkpoint service: immediate and delayed remain distinct records") {
    JCCheckpointService service(JCCheckpointServicePolicy{5});
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE(service.submit(make_request(2, 10, JCCheckpointRequestKind::delayed)).has_value());
    // At tick 10 only the immediate request services: the kinds stay distinct
    // end to end (same request tick, different servicing ticks).
    JCResult<std::vector<JCServicedCheckpoint>> first = service.service_due(10, make_state());
    REQUIRE(first.has_value());
    REQUIRE(first.value().size() == 1);
    REQUIRE(first.value().at(0).kind == JCCheckpointRequestKind::immediate);
    REQUIRE(service.find_checkpoint(2) == nullptr);
    JCResult<std::vector<JCServicedCheckpoint>> second = service.service_due(15, make_state());
    REQUIRE(second.has_value());
    REQUIRE(second.value().size() == 1);
    REQUIRE(second.value().at(0).kind == JCCheckpointRequestKind::delayed);
    // Both entries keep their distinct kind labels in the store.
    REQUIRE(service.find_checkpoint(1)->kind == JCCheckpointRequestKind::immediate);
    REQUIRE(service.find_checkpoint(2)->kind == JCCheckpointRequestKind::delayed);
    // Stable kind names (provenance labels); out-of-range is "unknown".
    REQUIRE(std::string(jc_checkpoint_request_kind_name(JCCheckpointRequestKind::immediate)) ==
            "immediate");
    REQUIRE(std::string(jc_checkpoint_request_kind_name(JCCheckpointRequestKind::delayed)) ==
            "delayed");
    REQUIRE(std::string(jc_checkpoint_request_kind_name(static_cast<JCCheckpointRequestKind>(7))) ==
            "unknown");
}

TEST_CASE("checkpoint service: serviced blob round-trips through the save system") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    const JCStateRecordSet captured = make_state(42.0F);
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, captured);
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    // The stored blob is the save system's deterministic encoding of the
    // captured set, and it deserializes back to exactly those records.
    REQUIRE(due.value().at(0).blob == serialize_records(captured));
    REQUIRE(due.value().at(0).state_hash == jc_state_set_hash(captured));
    JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(due.value().at(0).blob);
    REQUIRE(decoded.has_value());
    REQUIRE(same_records(decoded.value(), captured));
}

TEST_CASE("checkpoint service: restore is default-off and refuses unrequested restore") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, make_state(100.0F));
    REQUIRE(due.has_value());
    // A mutated target (the restore candidate).
    JCStateRecordSet target = make_state(1.0F);
    const std::vector<std::uint8_t> before = serialize_records(target);
    // Default-constructed gate = restore_enabled false = DEFAULT-OFF: the
    // restore is refused with the named reason and the target is untouched.
    JCResult<std::size_t> refused = service.restore(target, 1);
    REQUIRE_FALSE(refused.has_value());
    REQUIRE(refused.error().code == JCErrorCode::invalid_argument);
    REQUIRE(refused.error().reason == "restore_not_requested");
    REQUIRE(serialize_records(target) == before);
}

TEST_CASE("checkpoint service: explicit gated restore returns the captured state") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    const JCStateRecordSet captured = make_state(100.0F);
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, captured);
    REQUIRE(due.has_value());
    JCStateRecordSet target = make_state(1.0F);
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    JCResult<std::size_t> restored = service.restore(target, 1, gate);
    REQUIRE(restored.has_value());
    REQUIRE(restored.value() == captured.size());
    REQUIRE(same_records(target, captured));
    // The restored target also satisfies the canonical hash gate.
    REQUIRE(jc_state_set_hash(target) == jc_state_set_hash(captured));
}

TEST_CASE("checkpoint service: gate refusals are forwarded with named reasons") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    // The fixture set carries a mission cursor with mission_id 1.
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, make_state());
    REQUIRE(due.has_value());
    JCStateRecordSet target = make_state(1.0F);
    const std::vector<std::uint8_t> before = serialize_records(target);
    // Cross-backend restore fails closed.
    JCStateRestoreGate backend_gate;
    backend_gate.restore_enabled = true;
    backend_gate.expected_backend = 99;
    JCResult<std::size_t> backend = service.restore(target, 1, backend_gate);
    REQUIRE_FALSE(backend.has_value());
    REQUIRE(backend.error().reason == "backend_mismatch");
    REQUIRE(serialize_records(target) == before);
    // Mission binding fails closed.
    JCStateRestoreGate mission_gate;
    mission_gate.restore_enabled = true;
    mission_gate.required_mission_id = 2;
    JCResult<std::size_t> mission = service.restore(target, 1, mission_gate);
    REQUIRE_FALSE(mission.has_value());
    REQUIRE(mission.error().reason == "mission_mismatch");
    REQUIRE(serialize_records(target) == before);
}

TEST_CASE("checkpoint service: restore of an unknown checkpoint fails named") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(10, make_state());
    REQUIRE(due.has_value());
    JCStateRecordSet target = make_state(1.0F);
    const std::vector<std::uint8_t> before = serialize_records(target);
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    JCResult<std::size_t> missing = service.restore(target, 42, gate);
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().code == JCErrorCode::out_of_range);
    REQUIRE(missing.error().reason == "checkpoint_not_found");
    REQUIRE(serialize_records(target) == before);
}

TEST_CASE("checkpoint service: determinism — identical sequences match") {
    const RunResult first = run_sequence();
    const RunResult second = run_sequence();
    // Identical request + tick + state sequence -> identical serviced entries
    // (blobs byte-for-byte), identical store, identical canonical hash.
    REQUIRE(first.first == second.first);
    REQUIRE(first.second == second.second);
    REQUIRE(first.third == second.third);
    REQUIRE(first.service.checkpoints() == second.service.checkpoints());
    REQUIRE(first.service.pending() == second.service.pending());
    REQUIRE(first.service.state_hash() == second.service.state_hash());
    // Service order: sequences 1,2 then 3; store order matches service order.
    REQUIRE(first.first.at(0).sequence == 1);
    REQUIRE(first.second.at(0).sequence == 2);
    REQUIRE(first.third.at(0).sequence == 3);
    REQUIRE(first.service.checkpoints().size() == 3);
    // Boundary semantics: tick 10 services only the immediate; tick 17 adds
    // the delayed@12; tick 25 adds the delayed@20.
    REQUIRE(first.first.size() == 1);
    REQUIRE(first.second.size() == 1);
    REQUIRE(first.third.size() == 1);
    REQUIRE(first.first.at(0).checkpoint_id == 1);
    REQUIRE(first.second.at(0).checkpoint_id == 2);
    REQUIRE(first.third.at(0).checkpoint_id == 3);
}

TEST_CASE("checkpoint service: determinism — perturbation changes outputs") {
    const RunResult base = run_sequence();
    // Perturbed request tick -> different canonical state.
    RunResult perturbed_request;
    perturbed_request.service = JCCheckpointService(JCCheckpointServicePolicy{5});
    REQUIRE(
        perturbed_request.service.submit(make_request(1, 11, JCCheckpointRequestKind::immediate))
            .has_value());
    REQUIRE(perturbed_request.service.state_hash() != base.service.state_hash());
    // Perturbed captured state (one float field) -> different blob + hash.
    const RunResult perturbed_state = run_sequence(99.0F);
    REQUIRE(perturbed_state.first.at(0).blob != base.first.at(0).blob);
    REQUIRE(perturbed_state.first.at(0).state_hash != base.first.at(0).state_hash);
    REQUIRE(perturbed_state.service.state_hash() != base.service.state_hash());
}

TEST_CASE("checkpoint service: un-serviced requests stay pending") {
    JCCheckpointService service(JCCheckpointServicePolicy{10});
    REQUIRE(service.submit(make_request(1, 100, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE(service.submit(make_request(2, 100, JCCheckpointRequestKind::delayed)).has_value());
    // Before both servicing ticks: both stay pending, nothing is stored.
    JCResult<std::vector<JCServicedCheckpoint>> early = service.service_due(99, make_state());
    REQUIRE(early.has_value());
    REQUIRE(early.value().empty());
    REQUIRE(service.pending_count() == 2);
    REQUIRE(service.checkpoints().empty());
    REQUIRE(service.find_checkpoint(1) == nullptr);
    // Only the immediate services at 100; the delayed (servicing tick 110)
    // stays pending.
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(100, make_state());
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    REQUIRE(service.pending_count() == 1);
    REQUIRE(service.pending().at(0).checkpoint_id == 2);
}

TEST_CASE("checkpoint service: duplicate checkpoint ids are rejected") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(5, 10, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE(service.pending_count() == 1);
    // Duplicate against pending: rejected, nothing appended.
    JCResult<std::size_t> duplicate =
        service.submit(make_request(5, 20, JCCheckpointRequestKind::delayed));
    REQUIRE_FALSE(duplicate.has_value());
    REQUIRE(duplicate.error().code == JCErrorCode::invalid_argument);
    REQUIRE(duplicate.error().reason == "duplicate_checkpoint_id");
    REQUIRE(service.pending_count() == 1);
    // Batch atomicity: a batch containing a duplicate appends nothing.
    std::vector<JCCheckpointRequest> batch = {
        make_request(6, 10, JCCheckpointRequestKind::immediate),
        make_request(5, 20, JCCheckpointRequestKind::immediate)};
    REQUIRE_FALSE(service.submit_all(batch).has_value());
    REQUIRE(service.pending_count() == 1);
    // After servicing, the id stays taken for the life of the instance.
    REQUIRE(service.submit(make_request(7, 10, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE(service.service_due(10, make_state()).has_value());
    REQUIRE_FALSE(
        service.submit(make_request(5, 30, JCCheckpointRequestKind::immediate)).has_value());
    REQUIRE_FALSE(
        service.submit(make_request(7, 30, JCCheckpointRequestKind::immediate)).has_value());
}

TEST_CASE("checkpoint service: out-of-range request kinds are rejected") {
    JCCheckpointService service;
    const JCCheckpointRequest bad = make_request(1, 10, static_cast<JCCheckpointRequestKind>(7));
    JCResult<std::size_t> result = service.submit(bad);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::invalid_argument);
    REQUIRE(result.error().reason == "unknown_request_kind");
    REQUIRE(service.pending_count() == 0);
    // Batch validation is whole-batch: one bad kind rejects the whole batch.
    std::vector<JCCheckpointRequest> batch = {
        make_request(1, 10, JCCheckpointRequestKind::immediate), bad};
    REQUIRE_FALSE(service.submit_all(batch).has_value());
    REQUIRE(service.pending_count() == 0);
}

TEST_CASE("checkpoint service: overflowing delayed request never services") {
    JCCheckpointService service(JCCheckpointServicePolicy{5});
    const std::uint64_t max_tick = std::numeric_limits<std::uint64_t>::max();
    // request tick + delay would overflow u64: the request never becomes due.
    REQUIRE(service.submit(make_request(1, max_tick - 2, JCCheckpointRequestKind::delayed))
                .has_value());
    JCResult<std::vector<JCServicedCheckpoint>> result =
        service.service_due(max_tick, make_state());
    REQUIRE(result.has_value());
    REQUIRE(result.value().empty());
    REQUIRE(service.pending_count() == 1);
    // An immediate request at the maximum tick still services (no delay).
    REQUIRE(
        service.submit(make_request(2, max_tick, JCCheckpointRequestKind::immediate)).has_value());
    JCResult<std::vector<JCServicedCheckpoint>> due = service.service_due(max_tick, make_state());
    REQUIRE(due.has_value());
    REQUIRE(due.value().size() == 1);
    REQUIRE(due.value().at(0).checkpoint_id == 2);
    REQUIRE(service.pending_count() == 1); // the overflowing request stays pending
}

TEST_CASE("checkpoint service: invalid current state rejects servicing atomically") {
    JCCheckpointService service;
    REQUIRE(service.submit(make_request(1, 10, JCCheckpointRequestKind::immediate)).has_value());
    // Duplicate stable identity: the save system rejects before producing
    // bytes; the whole service_due call rejects with the named reason and
    // the request stays pending (no partial service).
    JCStateRecordSet invalid = make_state();
    JCStateRecord duplicate_cursor;
    duplicate_cursor.kind = JCRecordKind::mission_cursor;
    duplicate_cursor.stable_id = 7; // collides with the first record's id
    duplicate_cursor.payload = JCMissionCursorRecord{2, 4};
    invalid.push_back(duplicate_cursor);
    JCResult<std::vector<JCServicedCheckpoint>> rejected = service.service_due(10, invalid);
    REQUIRE_FALSE(rejected.has_value());
    // The save system's serialize-side codes duplicate_identity as
    // invalid_argument (malformed is the deserialize-side code); the named
    // reason is the gate, forwarded verbatim.
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(rejected.error().reason ==
            jc_validation_error_name(JCStateValidationError::duplicate_identity));
    REQUIRE(service.pending_count() == 1);
    REQUIRE(service.checkpoints().empty());
    // A valid state services normally afterwards.
    REQUIRE(service.service_due(10, make_state()).has_value());
    REQUIRE(service.pending_count() == 0);
}

TEST_CASE("checkpoint service: service_due without pending requests is a no-op") {
    JCCheckpointService service;
    JCCheckpointService fresh;
    REQUIRE(service.state_hash() == fresh.state_hash());
    JCResult<std::vector<JCServicedCheckpoint>> result = service.service_due(999, make_state());
    REQUIRE(result.has_value());
    REQUIRE(result.value().empty());
    REQUIRE(service.state_hash() == fresh.state_hash());
    REQUIRE(service.checkpoints().empty());
}
