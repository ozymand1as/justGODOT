#include "runtime/diagnostics.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as the other runtime seams: fixed field order, floats hashed
// by IEEE-754 bit pattern (little-endian bytes, as skinning.cpp does), no
// hash-container iteration order. The helpers are file-local by design — the
// seams do not share a hash utility.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Canonical domain tag: mixed first so a diagnostics hash never collides
// across domains.
constexpr const char *kDiagnosticsDomain = "jc_diagnostics";

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (std::size_t index = 0; index < text.size(); ++index) {
        mix_byte(hash, static_cast<std::uint8_t>(text[index]));
    }
}

void mix_double(std::uint64_t &hash, double value) noexcept {
    static_assert(sizeof(double) == 8, "frame samples hash 8-byte IEEE-754 doubles");
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u64(hash, bits);
}

std::string format_u64_hex(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(18);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0xFU]);
    }
    return out;
}

// Display-grade fixed-notation formatting: classic locale, 6 decimals, so
// the report is deterministic across runs. state_hash() carries the exact
// values; the report is for humans.
std::string format_fixed6(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(6) << value;
    return out.str();
}

JCError make_error(JCErrorCode code, std::string_view source, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// One counter field of the snapshot: the canonical name and where it lives.
// The table order is the enum order (static_assert below), so the report can
// never drift from the canonical field order.
struct CounterField {
    const char *name;
    std::uint64_t JCDiagnosticsSnapshot::*member;
};

constexpr CounterField kCounterFields[] = {
    {"archive_bytes_read", &JCDiagnosticsSnapshot::archive_bytes_read},
    {"package_cache_hits", &JCDiagnosticsSnapshot::package_cache_hits},
    {"jobs", &JCDiagnosticsSnapshot::jobs},
    {"meshes", &JCDiagnosticsSnapshot::meshes},
    {"mesh_instances", &JCDiagnosticsSnapshot::mesh_instances},
    {"physics_bodies", &JCDiagnosticsSnapshot::physics_bodies},
    {"physics_islands", &JCDiagnosticsSnapshot::physics_islands},
    {"physics_steps", &JCDiagnosticsSnapshot::physics_steps},
    {"physics_sleeps", &JCDiagnosticsSnapshot::physics_sleeps},
    {"physics_contact_pairs", &JCDiagnosticsSnapshot::physics_contact_pairs},
    {"audio_voices", &JCDiagnosticsSnapshot::audio_voices},
    {"audio_underruns", &JCDiagnosticsSnapshot::audio_underruns},
    {"movie_queue_drops", &JCDiagnosticsSnapshot::movie_queue_drops},
    {"mission_ticks", &JCDiagnosticsSnapshot::mission_ticks},
    {"checkpoint_bytes", &JCDiagnosticsSnapshot::checkpoint_bytes},
    {"archive_reads", &JCDiagnosticsSnapshot::archive_reads},
    {"package_cache_misses", &JCDiagnosticsSnapshot::package_cache_misses},
    {"package_cache_bytes", &JCDiagnosticsSnapshot::package_cache_bytes},
    {"draws", &JCDiagnosticsSnapshot::draws},
    {"triangles", &JCDiagnosticsSnapshot::triangles},
};

static_assert(std::size(kCounterFields) == jc_diagnostic_counter_count,
              "the report table must cover every storage counter in enum order");

constexpr const char *kPhaseNames[] = {
    "input",   "mission", "player",    "agents",     "vehicles",    "projectiles",
    "physics", "apply",   "animation", "checkpoint", "diagnostics", "snapshot",
};

static_assert(std::size(kPhaseNames) == jc_diagnostic_phase_count,
              "the phase table must cover every phase in enum order");

// Canonical state hash over a snapshot in fixed field order: domain tag,
// counters in enum order, phase work ticks in phase order, mission_state_hash,
// then the frame samples as IEEE-754 double bit patterns. Used by both
// state_hash() and the report's trailing state_hash= line, so the two can
// never drift apart.
std::uint64_t hash_snapshot(const JCDiagnosticsSnapshot &snapshot) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_string(hash, kDiagnosticsDomain);
    mix_u64(hash, snapshot.archive_bytes_read);
    mix_u64(hash, snapshot.package_cache_hits);
    mix_u64(hash, snapshot.jobs);
    mix_u64(hash, snapshot.meshes);
    mix_u64(hash, snapshot.mesh_instances);
    mix_u64(hash, snapshot.physics_bodies);
    mix_u64(hash, snapshot.physics_islands);
    mix_u64(hash, snapshot.physics_steps);
    mix_u64(hash, snapshot.physics_sleeps);
    mix_u64(hash, snapshot.physics_contact_pairs);
    mix_u64(hash, snapshot.audio_voices);
    mix_u64(hash, snapshot.audio_underruns);
    mix_u64(hash, snapshot.movie_queue_drops);
    mix_u64(hash, snapshot.mission_ticks);
    mix_u64(hash, snapshot.checkpoint_bytes);
    mix_u64(hash, snapshot.archive_reads);
    mix_u64(hash, snapshot.package_cache_misses);
    mix_u64(hash, snapshot.package_cache_bytes);
    mix_u64(hash, snapshot.draws);
    mix_u64(hash, snapshot.triangles);
    for (const std::uint64_t ticks : snapshot.phase_ticks) {
        mix_u64(hash, ticks);
    }
    mix_u64(hash, snapshot.mission_state_hash);
    mix_u64(hash, snapshot.physics_active_bodies);
    const JCDiagnosticsFrameSamples &frames = snapshot.frame_samples;
    mix_double(hash, frames.p50_ms);
    mix_double(hash, frames.p99_ms);
    mix_double(hash, frames.p1_low_ms);
    mix_double(hash, frames.sim_p50_ms);
    mix_double(hash, frames.sim_p99_ms);
    mix_double(hash, frames.render_p50_ms);
    mix_double(hash, frames.render_p99_ms);
    mix_double(hash, frames.io_p50_ms);
    mix_double(hash, frames.io_p99_ms);
    mix_double(hash, frames.attach_p50_ms);
    mix_double(hash, frames.attach_p99_ms);
    return hash;
}

bool is_storage_counter(JCDiagnosticCounter counter) noexcept {
    return static_cast<std::uint8_t>(counter) <
           static_cast<std::uint8_t>(JCDiagnosticCounter::count);
}

bool is_storage_phase(JCDiagnosticPhase phase) noexcept {
    return static_cast<std::uint8_t>(phase) < static_cast<std::uint8_t>(JCDiagnosticPhase::count);
}

std::uint64_t &counter_slot(JCDiagnosticsSnapshot &snapshot, JCDiagnosticCounter counter) {
    return snapshot.*(kCounterFields[static_cast<std::size_t>(counter)].member);
}

} // namespace

const char *jc_diagnostic_counter_name(JCDiagnosticCounter counter) noexcept {
    if (!is_storage_counter(counter)) {
        return nullptr;
    }
    return kCounterFields[static_cast<std::size_t>(counter)].name;
}

const char *jc_diagnostic_phase_name(JCDiagnosticPhase phase) noexcept {
    if (!is_storage_phase(phase)) {
        return nullptr;
    }
    return kPhaseNames[static_cast<std::size_t>(phase)];
}

std::string jc_format_diagnostics_report(const JCDiagnosticsSnapshot &snapshot) {
    std::string report;
    report += "jc_diagnostics\n";
    // Counters in enum order (the canonical field order).
    for (const CounterField &field : kCounterFields) {
        report += field.name;
        report += '=';
        report += std::to_string(snapshot.*(field.member));
        report += '\n';
    }
    // Per-phase work ticks, phase order (wall time is presentation-only).
    for (std::size_t index = 0; index < jc_diagnostic_phase_count; ++index) {
        report += "phase_";
        report += kPhaseNames[index];
        report += "_ticks=";
        report += std::to_string(snapshot.phase_ticks[index]);
        report += '\n';
    }
    // Caller-supplied state values (never measured here).
    report += "mission_state_hash=";
    report += format_u64_hex(snapshot.mission_state_hash);
    report += "\nphysics_active_bodies=";
    report += std::to_string(snapshot.physics_active_bodies);
    const JCDiagnosticsFrameSamples &frames = snapshot.frame_samples;
    report += "\nframe_p50_ms=";
    report += format_fixed6(frames.p50_ms);
    report += "\nframe_p99_ms=";
    report += format_fixed6(frames.p99_ms);
    report += "\nframe_p1_low_ms=";
    report += format_fixed6(frames.p1_low_ms);
    report += "\nframe_sim_p50_ms=";
    report += format_fixed6(frames.sim_p50_ms);
    report += "\nframe_sim_p99_ms=";
    report += format_fixed6(frames.sim_p99_ms);
    report += "\nframe_render_p50_ms=";
    report += format_fixed6(frames.render_p50_ms);
    report += "\nframe_render_p99_ms=";
    report += format_fixed6(frames.render_p99_ms);
    report += "\nframe_io_p50_ms=";
    report += format_fixed6(frames.io_p50_ms);
    report += "\nframe_io_p99_ms=";
    report += format_fixed6(frames.io_p99_ms);
    report += "\nframe_attach_p50_ms=";
    report += format_fixed6(frames.attach_p50_ms);
    report += "\nframe_attach_p99_ms=";
    report += format_fixed6(frames.attach_p99_ms);
    report += "\nstate_hash=";
    report += format_u64_hex(hash_snapshot(snapshot));
    report += "\n";
    return report;
}

std::string jc_format_diagnostics_presentation(const JCDiagnosticsPresentation &presentation) {
    std::string report;
    report += "jc_diagnostics_presentation\n";
    report += "presentation_only=1\n";
    for (std::size_t index = 0; index < jc_diagnostic_phase_count; ++index) {
        report += "phase_";
        report += kPhaseNames[index];
        report += "_wall_ms=";
        report += format_fixed6(presentation.phase_wall_ms[index]);
        report += '\n';
    }
    return report;
}

JCResult<std::uint64_t> JCDiagnostics::add(JCDiagnosticCounter counter, std::uint64_t delta) {
    if (!is_storage_counter(counter)) {
        return JCResult<std::uint64_t>::err(make_error(JCErrorCode::invalid_argument,
                                                       "jc_diagnostics",
                                                       "unknown diagnostic counter enumerator"));
    }
    std::uint64_t &slot = counter_slot(state_, counter);
    slot += delta;
    return JCResult<std::uint64_t>::ok(slot);
}

JCResult<std::uint64_t> JCDiagnostics::add_phase_ticks(JCDiagnosticPhase phase,
                                                       std::uint64_t delta) {
    if (!is_storage_phase(phase)) {
        return JCResult<std::uint64_t>::err(make_error(JCErrorCode::invalid_argument,
                                                       "jc_diagnostics",
                                                       "unknown diagnostic phase enumerator"));
    }
    std::uint64_t &slot = state_.phase_ticks[static_cast<std::size_t>(phase)];
    slot += delta;
    return JCResult<std::uint64_t>::ok(slot);
}

std::uint64_t JCDiagnostics::phase_ticks(JCDiagnosticPhase phase) const noexcept {
    if (!is_storage_phase(phase)) {
        return 0;
    }
    return state_.phase_ticks[static_cast<std::size_t>(phase)];
}

std::uint64_t JCDiagnostics::counter(JCDiagnosticCounter counter) const noexcept {
    if (!is_storage_counter(counter)) {
        return 0;
    }
    return state_.*(kCounterFields[static_cast<std::size_t>(counter)].member);
}

void JCDiagnostics::set_mission_state_hash(std::uint64_t hash) noexcept {
    state_.mission_state_hash = hash;
}

void JCDiagnostics::set_physics_active_bodies(std::uint64_t active) noexcept {
    state_.physics_active_bodies = active;
}

void JCDiagnostics::set_frame_samples(const JCDiagnosticsFrameSamples &samples) noexcept {
    state_.frame_samples = samples;
}

void JCDiagnostics::set_phase_wall_ms(JCDiagnosticPhase phase, double milliseconds) noexcept {
    if (!is_storage_phase(phase)) {
        return;
    }
    presentation_.phase_wall_ms[static_cast<std::size_t>(phase)] = milliseconds;
}

JCDiagnosticsPresentation JCDiagnostics::presentation() const noexcept {
    return presentation_;
}

JCDiagnosticsSnapshot JCDiagnostics::snapshot() const noexcept {
    return state_;
}

void JCDiagnostics::reset() noexcept {
    state_ = JCDiagnosticsSnapshot{};
    presentation_ = JCDiagnosticsPresentation{};
}

std::uint64_t JCDiagnostics::state_hash() const noexcept {
    return hash_snapshot(state_);
}

std::string JCDiagnostics::report() const {
    return jc_format_diagnostics_report(state_);
}

std::string JCDiagnostics::presentation_report() const {
    return jc_format_diagnostics_presentation(presentation_);
}

} // namespace just_godot
