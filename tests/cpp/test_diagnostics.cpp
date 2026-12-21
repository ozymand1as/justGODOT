#include "runtime/diagnostics.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

using namespace just_godot;

namespace {

// Every storage counter in canonical enum order, for order/coverage gates.
const std::vector<JCDiagnosticCounter> kAllCounters = {
    JCDiagnosticCounter::archive_bytes_read,
    JCDiagnosticCounter::package_cache_hits,
    JCDiagnosticCounter::jobs,
    JCDiagnosticCounter::meshes,
    JCDiagnosticCounter::mesh_instances,
    JCDiagnosticCounter::physics_bodies,
    JCDiagnosticCounter::physics_islands,
    JCDiagnosticCounter::physics_steps,
    JCDiagnosticCounter::physics_sleeps,
    JCDiagnosticCounter::physics_contact_pairs,
    JCDiagnosticCounter::audio_voices,
    JCDiagnosticCounter::audio_underruns,
    JCDiagnosticCounter::movie_queue_drops,
    JCDiagnosticCounter::mission_ticks,
    JCDiagnosticCounter::checkpoint_bytes,
    JCDiagnosticCounter::archive_reads,
    JCDiagnosticCounter::package_cache_misses,
    JCDiagnosticCounter::package_cache_bytes,
    JCDiagnosticCounter::draws,
    JCDiagnosticCounter::triangles,
};

const std::vector<const char *> kCanonicalNames = {
    "archive_bytes_read",
    "package_cache_hits",
    "jobs",
    "meshes",
    "mesh_instances",
    "physics_bodies",
    "physics_islands",
    "physics_steps",
    "physics_sleeps",
    "physics_contact_pairs",
    "audio_voices",
    "audio_underruns",
    "movie_queue_drops",
    "mission_ticks",
    "checkpoint_bytes",
    "archive_reads",
    "package_cache_misses",
    "package_cache_bytes",
    "draws",
    "triangles",
};

// Every phase in canonical enum order, for coverage/order gates.
const std::vector<JCDiagnosticPhase> kAllPhases = {
    JCDiagnosticPhase::input,      JCDiagnosticPhase::mission,     JCDiagnosticPhase::player,
    JCDiagnosticPhase::agents,     JCDiagnosticPhase::vehicles,    JCDiagnosticPhase::projectiles,
    JCDiagnosticPhase::physics,    JCDiagnosticPhase::apply,       JCDiagnosticPhase::animation,
    JCDiagnosticPhase::checkpoint, JCDiagnosticPhase::diagnostics, JCDiagnosticPhase::snapshot,
};

const std::vector<const char *> kCanonicalPhaseNames = {
    "input",   "mission", "player",    "agents",     "vehicles",    "projectiles",
    "physics", "apply",   "animation", "checkpoint", "diagnostics", "snapshot",
};

// Renders a value as "0x" + 16 lowercase hex digits, the canonical form the
// report uses for state_hash and mission_state_hash.
std::string format_hex(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out = "0x";
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0xFU]);
    }
    return out;
}

// Feeds every counter deterministically: counter i gets delta i+1, twice.
// Checks each add returns the running value (index+1, then 2*(index+1)).
void feed_all(JCDiagnostics &diagnostics) {
    std::size_t index = 0;
    for (JCDiagnosticCounter counter : kAllCounters) {
        const std::uint64_t delta = static_cast<std::uint64_t>(index + 1);
        auto first_add = diagnostics.add(counter, delta);
        REQUIRE(first_add);
        REQUIRE(first_add.value() == delta);
        auto second_add = diagnostics.add(counter, delta);
        REQUIRE(second_add);
        REQUIRE(second_add.value() == 2 * delta);
        ++index;
    }
}

} // namespace

TEST_CASE("diagnostic counter names and count are canonical", "[runtime]") {
    REQUIRE(jc_diagnostic_counter_count == kAllCounters.size());
    for (std::size_t index = 0; index < kAllCounters.size(); ++index) {
        const char *name = jc_diagnostic_counter_name(kAllCounters[index]);
        REQUIRE(name != nullptr);
        REQUIRE(std::string(name) == kCanonicalNames[index]);
    }
    // The sentinel and out-of-range casts have no name.
    REQUIRE(jc_diagnostic_counter_name(JCDiagnosticCounter::count) == nullptr);
    REQUIRE(jc_diagnostic_counter_name(static_cast<JCDiagnosticCounter>(200)) == nullptr);
    REQUIRE(jc_diagnostic_counter_name(static_cast<JCDiagnosticCounter>(255)) == nullptr);
}

TEST_CASE("counters accumulate deterministically in fixed field order", "[runtime]") {
    JCDiagnostics first;
    JCDiagnostics second;
    feed_all(first);
    feed_all(second);

    // Identical increments -> identical snapshot, report and hash.
    REQUIRE(first.snapshot() == second.snapshot());
    REQUIRE(first.report() == second.report());
    REQUIRE(first.state_hash() == second.state_hash());

    // The report lists the counters in enum order, then the state values.
    const std::string report = first.report();
    std::size_t previous_position = 0;
    for (const char *name : kCanonicalNames) {
        const std::string line = std::string(name) + "=";
        const std::size_t position = report.find(line, previous_position);
        REQUIRE(position != std::string::npos);
        previous_position = position + line.size();
    }
    // mission_state_hash comes after the counters, frame samples after it,
    // and the state_hash line closes the report.
    REQUIRE(report.find("mission_state_hash=0x0000000000000000\n", previous_position) !=
            std::string::npos);
    REQUIRE(report.find("frame_p50_ms=0.000000\n") != std::string::npos);
    REQUIRE(report.find("state_hash=0x") != std::string::npos);
    REQUIRE(report.back() == '\n');
}

TEST_CASE("identical increments give identical report and hash; different increments differ",
          "[runtime]") {
    JCDiagnostics base;
    REQUIRE(base.add(JCDiagnosticCounter::meshes, 5));

    JCDiagnostics same;
    REQUIRE(same.add(JCDiagnosticCounter::meshes, 5));
    REQUIRE(same.state_hash() == base.state_hash());
    REQUIRE(same.report() == base.report());

    // A different delta changes the hash and the report.
    JCDiagnostics different;
    REQUIRE(different.add(JCDiagnosticCounter::meshes, 6));
    REQUIRE(different.state_hash() != base.state_hash());
    REQUIRE(different.report() != base.report());

    // The same total in a different counter position changes the hash: the
    // fixed field order is part of the encoding.
    JCDiagnostics relocated;
    REQUIRE(relocated.add(JCDiagnosticCounter::jobs, 5));
    REQUIRE(relocated.state_hash() != base.state_hash());
}

TEST_CASE("add validates the counter enumerator", "[runtime]") {
    JCDiagnostics diagnostics;

    // Out-of-range cast and the sentinel are rejected (invalid_argument).
    auto invalid = diagnostics.add(static_cast<JCDiagnosticCounter>(200), 1);
    REQUIRE_FALSE(invalid);
    REQUIRE(invalid.error().code == JCErrorCode::invalid_argument);
    REQUIRE(invalid.error().source == "jc_diagnostics");
    auto sentinel = diagnostics.add(JCDiagnosticCounter::count, 1);
    REQUIRE_FALSE(sentinel);
    REQUIRE(sentinel.error().code == JCErrorCode::invalid_argument);

    // Valid adds return the running value; delta 0 is a valid no-op.
    auto add3 = diagnostics.add(JCDiagnosticCounter::meshes, 3);
    REQUIRE(add3);
    REQUIRE(add3.value() == 3);
    auto add4 = diagnostics.add(JCDiagnosticCounter::meshes, 4);
    REQUIRE(add4);
    REQUIRE(add4.value() == 7);
    auto add0 = diagnostics.add(JCDiagnosticCounter::meshes, 0);
    REQUIRE(add0);
    REQUIRE(add0.value() == 7);

    // Rejected adds never mutated the state.
    JCDiagnosticsSnapshot snapshot = diagnostics.snapshot();
    REQUIRE(snapshot.meshes == 7);
    REQUIRE(snapshot.jobs == 0);
}

TEST_CASE("reset zeroes every counter and state value", "[runtime]") {
    JCDiagnostics fed;
    feed_all(fed);
    fed.set_mission_state_hash(0xdeadbeefcafe1234ull);
    JCDiagnosticsFrameSamples samples;
    samples.p50_ms = 16.6;
    samples.p99_ms = 33.2;
    samples.p1_low_ms = 8.3;
    samples.attach_p99_ms = 1.0;
    fed.set_frame_samples(samples);
    REQUIRE(fed.state_hash() != 0);

    fed.reset();
    const JCDiagnosticsSnapshot empty = fed.snapshot();
    REQUIRE(empty == JCDiagnosticsSnapshot{});
    REQUIRE(empty.mission_state_hash == 0);
    REQUIRE(empty.frame_samples.p50_ms == 0.0);
    REQUIRE(empty.frame_samples.attach_p99_ms == 0.0);

    // The reset state matches a never-fed registry bit for bit (report +
    // hash included).
    JCDiagnostics fresh;
    REQUIRE(fresh.report() == fed.report());
    REQUIRE(fresh.state_hash() == fed.state_hash());
    REQUIRE(jc_format_diagnostics_report(JCDiagnosticsSnapshot{}) == fed.report());
}

TEST_CASE("snapshot is a stable copy of the registry state", "[runtime]") {
    JCDiagnostics diagnostics;
    REQUIRE(diagnostics.add(JCDiagnosticCounter::physics_steps, 100));
    diagnostics.set_mission_state_hash(7);

    const JCDiagnosticsSnapshot before = diagnostics.snapshot();
    const std::string report_before = diagnostics.report();

    // Mutating the registry afterwards never changes the earlier snapshot.
    REQUIRE(diagnostics.add(JCDiagnosticCounter::physics_steps, 50));
    diagnostics.set_mission_state_hash(8);
    REQUIRE(diagnostics.snapshot() != before);
    REQUIRE(before.physics_steps == 100);
    REQUIRE(before.mission_state_hash == 7);
    REQUIRE(diagnostics.report() != report_before);
    REQUIRE(jc_format_diagnostics_report(before) == report_before);
}

TEST_CASE("frame-time fields are caller-fed samples, never wall-clock", "[runtime]") {
    // A fresh registry has zero frame fields: nothing is measured here, and
    // no clock is read by any registry method (adding counters, taking
    // snapshots, hashing and reporting all leave them untouched).
    JCDiagnostics diagnostics;
    REQUIRE(diagnostics.snapshot().frame_samples.p50_ms == 0.0);
    REQUIRE(diagnostics.report().find("frame_p50_ms=0.000000\n") != std::string::npos);
    REQUIRE(diagnostics.add(JCDiagnosticCounter::jobs, 1));
    REQUIRE(diagnostics.snapshot().frame_samples.p99_ms == 0.0);
    REQUIRE(diagnostics.state_hash() == diagnostics.state_hash());

    // The caller supplies samples; they appear verbatim in snapshot/report
    // and are covered by the state hash.
    JCDiagnosticsFrameSamples samples;
    samples.p50_ms = 16.6;
    samples.p99_ms = 33.25;
    samples.p1_low_ms = 4.125;
    samples.sim_p50_ms = 8.0;
    samples.sim_p99_ms = 12.5;
    samples.render_p50_ms = 6.0;
    samples.render_p99_ms = 18.25;
    samples.io_p50_ms = 1.5;
    samples.io_p99_ms = 3.75;
    samples.attach_p50_ms = 0.5;
    samples.attach_p99_ms = 2.25;
    diagnostics.set_frame_samples(samples);
    REQUIRE(diagnostics.snapshot().frame_samples == samples);
    const std::string report = diagnostics.report();
    REQUIRE(report.find("frame_p50_ms=16.600000\n") != std::string::npos);
    REQUIRE(report.find("frame_p99_ms=33.250000\n") != std::string::npos);
    REQUIRE(report.find("frame_p1_low_ms=4.125000\n") != std::string::npos);
    REQUIRE(report.find("frame_render_p99_ms=18.250000\n") != std::string::npos);
    REQUIRE(report.find("frame_attach_p50_ms=0.500000\n") != std::string::npos);

    // Identical samples -> identical hash; one changed sample -> different
    // hash. Later adds do not disturb the supplied samples. The twin gets
    // the same counter state so the two registries are fully identical.
    JCDiagnostics twin;
    REQUIRE(twin.add(JCDiagnosticCounter::jobs, 1));
    twin.set_frame_samples(samples);
    REQUIRE(twin.state_hash() == diagnostics.state_hash());
    samples.p99_ms = 33.26;
    twin.set_frame_samples(samples);
    REQUIRE(twin.state_hash() != diagnostics.state_hash());
    REQUIRE(diagnostics.snapshot().frame_samples.p99_ms == 33.25);
}

TEST_CASE("mission_state_hash is caller-supplied and covered by the state hash", "[runtime]") {
    JCDiagnostics diagnostics;
    REQUIRE(diagnostics.snapshot().mission_state_hash == 0);
    REQUIRE(diagnostics.report().find("mission_state_hash=0x0000000000000000\n") !=
            std::string::npos);

    diagnostics.set_mission_state_hash(0xdeadbeefcafe1234ull);
    REQUIRE(diagnostics.snapshot().mission_state_hash == 0xdeadbeefcafe1234ull);
    REQUIRE(diagnostics.report().find("mission_state_hash=0xdeadbeefcafe1234\n") !=
            std::string::npos);

    // The hash covers the mission state value: a registry without it differs.
    JCDiagnostics without;
    REQUIRE(without.state_hash() != diagnostics.state_hash());
    // Same value set twice -> same hash (last-write-wins is deterministic).
    diagnostics.set_mission_state_hash(0xdeadbeefcafe1234ull);
    REQUIRE(diagnostics.report().find("mission_state_hash=0xdeadbeefcafe1234\n") !=
            std::string::npos);
}

TEST_CASE("diagnostics report is canonical and deterministic", "[runtime]") {
    JCDiagnostics diagnostics;
    feed_all(diagnostics);
    diagnostics.set_mission_state_hash(42);

    const std::string report = diagnostics.report();
    // The report is byte-identical across calls and equals the free
    // formatter applied to the same snapshot.
    REQUIRE(report == diagnostics.report());
    REQUIRE(report == jc_format_diagnostics_report(diagnostics.snapshot()));
    REQUIRE(report.find("jc_diagnostics\n") == 0);

    // The trailing state_hash line matches state_hash() exactly.
    const std::string hash_line = "state_hash=" + format_hex(diagnostics.state_hash());
    REQUIRE(report.find(hash_line + "\n") != std::string::npos);
}

// --- W13.2: per-phase work ticks, presentation-only wall time, census --------

TEST_CASE("diagnostic phase names and count are canonical", "[runtime]") {
    REQUIRE(jc_diagnostic_phase_count == kAllPhases.size());
    for (std::size_t index = 0; index < kAllPhases.size(); ++index) {
        const char *name = jc_diagnostic_phase_name(kAllPhases[index]);
        REQUIRE(name != nullptr);
        REQUIRE(std::string(name) == kCanonicalPhaseNames[index]);
    }
    // The sentinel and out-of-range casts have no name.
    REQUIRE(jc_diagnostic_phase_name(JCDiagnosticPhase::count) == nullptr);
    REQUIRE(jc_diagnostic_phase_name(static_cast<JCDiagnosticPhase>(200)) == nullptr);
}

TEST_CASE("per-phase work ticks are deterministic and in fixed field order", "[runtime]") {
    JCDiagnostics first;
    JCDiagnostics second;
    for (std::size_t index = 0; index < kAllPhases.size(); ++index) {
        const std::uint64_t delta = static_cast<std::uint64_t>(index + 1);
        auto added = first.add_phase_ticks(kAllPhases[index], delta);
        REQUIRE(added);
        REQUIRE(added.value() == delta);
        REQUIRE(second.add_phase_ticks(kAllPhases[index], delta));
    }
    // Same feed -> same snapshot/report/hash; every phase is covered.
    REQUIRE(first.snapshot() == second.snapshot());
    REQUIRE(first.report() == second.report());
    REQUIRE(first.state_hash() == second.state_hash());
    for (std::size_t index = 0; index < kAllPhases.size(); ++index) {
        REQUIRE(first.phase_ticks(kAllPhases[index]) == index + 1);
        REQUIRE(first.snapshot().phase_ticks[index] == index + 1);
    }

    // The same total on a different phase changes the hash: the phase
    // position is part of the fixed field order.
    JCDiagnostics relocated;
    REQUIRE(relocated.add_phase_ticks(JCDiagnosticPhase::physics, 1));
    JCDiagnostics elsewhere;
    REQUIRE(elsewhere.add_phase_ticks(JCDiagnosticPhase::apply, 1));
    REQUIRE(relocated.state_hash() != elsewhere.state_hash());

    // The report lists phase lines in phase order between the counters and
    // the state values.
    const std::string report = first.report();
    std::size_t previous = report.find("triangles=");
    REQUIRE(previous != std::string::npos);
    for (const char *name : kCanonicalPhaseNames) {
        const std::string line = std::string("phase_") + name + "_ticks=";
        const std::size_t position = report.find(line, previous);
        REQUIRE(position != std::string::npos);
        previous = position + line.size();
    }
    REQUIRE(report.find("mission_state_hash=0x", previous) != std::string::npos);
}

TEST_CASE("add_phase_ticks validates the phase enumerator", "[runtime]") {
    JCDiagnostics diagnostics;
    auto invalid = diagnostics.add_phase_ticks(static_cast<JCDiagnosticPhase>(200), 1);
    REQUIRE_FALSE(invalid);
    REQUIRE(invalid.error().code == JCErrorCode::invalid_argument);
    REQUIRE(invalid.error().source == "jc_diagnostics");
    auto sentinel = diagnostics.add_phase_ticks(JCDiagnosticPhase::count, 1);
    REQUIRE_FALSE(sentinel);
    // delta 0 is a valid no-op.
    auto zero = diagnostics.add_phase_ticks(JCDiagnosticPhase::input, 0);
    REQUIRE(zero);
    REQUIRE(zero.value() == 0);
    // Out-of-range reads are 0, never a crash.
    REQUIRE(diagnostics.phase_ticks(static_cast<JCDiagnosticPhase>(200)) == 0);
    REQUIRE(diagnostics.counter(static_cast<JCDiagnosticCounter>(200)) == 0);
}

TEST_CASE("wall timings are presentation-only and never hashed", "[runtime]") {
    JCDiagnostics diagnostics;
    REQUIRE(diagnostics.add(JCDiagnosticCounter::physics_steps, 3));
    REQUIRE(diagnostics.add_phase_ticks(JCDiagnosticPhase::physics, 3));
    const JCDiagnosticsSnapshot snapshot_before = diagnostics.snapshot();
    const std::uint64_t hash_before = diagnostics.state_hash();
    const std::string report_before = diagnostics.report();

    // Feeding wall times changes neither the snapshot, the canonical hash
    // nor the canonical report.
    diagnostics.set_phase_wall_ms(JCDiagnosticPhase::input, 0.125);
    diagnostics.set_phase_wall_ms(JCDiagnosticPhase::physics, 12.5);
    diagnostics.set_phase_wall_ms(JCDiagnosticPhase::snapshot, 0.5);
    // An out-of-range phase is ignored.
    diagnostics.set_phase_wall_ms(static_cast<JCDiagnosticPhase>(200), 1.0);
    REQUIRE(diagnostics.snapshot() == snapshot_before);
    REQUIRE(diagnostics.state_hash() == hash_before);
    REQUIRE(diagnostics.report() == report_before);

    // The presentation view carries them, explicitly labelled, with no
    // state_hash line.
    const JCDiagnosticsPresentation presentation = diagnostics.presentation();
    REQUIRE(presentation.phase_wall_ms[static_cast<std::size_t>(JCDiagnosticPhase::input)] ==
            0.125);
    REQUIRE(presentation.phase_wall_ms[static_cast<std::size_t>(JCDiagnosticPhase::physics)] ==
            12.5);
    const std::string presentation_report = diagnostics.presentation_report();
    REQUIRE(presentation_report.find("jc_diagnostics_presentation\n") == 0);
    REQUIRE(presentation_report.find("presentation_only=1\n") != std::string::npos);
    REQUIRE(presentation_report.find("phase_physics_wall_ms=12.500000\n") != std::string::npos);
    REQUIRE(presentation_report.find("state_hash=") == std::string::npos);

    // reset() clears the presentation view too.
    diagnostics.reset();
    REQUIRE(diagnostics.presentation() == JCDiagnosticsPresentation{});
}
