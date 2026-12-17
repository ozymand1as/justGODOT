#include "runtime/diagnostics.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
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

// Canonical state hash over a snapshot in fixed field order: domain tag,
// counters in enum order, mission_state_hash, then the frame samples as
// IEEE-754 double bit patterns. Used by both state_hash() and the report's
// trailing state_hash= line, so the two can never drift apart.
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
    mix_u64(hash, snapshot.mission_state_hash);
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

} // namespace

const char *jc_diagnostic_counter_name(JCDiagnosticCounter counter) noexcept {
    switch (counter) {
    case JCDiagnosticCounter::archive_bytes_read:
        return "archive_bytes_read";
    case JCDiagnosticCounter::package_cache_hits:
        return "package_cache_hits";
    case JCDiagnosticCounter::jobs:
        return "jobs";
    case JCDiagnosticCounter::meshes:
        return "meshes";
    case JCDiagnosticCounter::mesh_instances:
        return "mesh_instances";
    case JCDiagnosticCounter::physics_bodies:
        return "physics_bodies";
    case JCDiagnosticCounter::physics_islands:
        return "physics_islands";
    case JCDiagnosticCounter::physics_steps:
        return "physics_steps";
    case JCDiagnosticCounter::physics_sleeps:
        return "physics_sleeps";
    case JCDiagnosticCounter::physics_contact_pairs:
        return "physics_contact_pairs";
    case JCDiagnosticCounter::audio_voices:
        return "audio_voices";
    case JCDiagnosticCounter::audio_underruns:
        return "audio_underruns";
    case JCDiagnosticCounter::movie_queue_drops:
        return "movie_queue_drops";
    case JCDiagnosticCounter::mission_ticks:
        return "mission_ticks";
    case JCDiagnosticCounter::checkpoint_bytes:
        return "checkpoint_bytes";
    case JCDiagnosticCounter::count:
        break; // Sentinel: not a storage counter.
    }
    return nullptr;
}

std::string jc_format_diagnostics_report(const JCDiagnosticsSnapshot &snapshot) {
    std::string report;
    report += "jc_diagnostics\n";
    // Counters in enum order (the canonical field order).
    report += "archive_bytes_read=";
    report += std::to_string(snapshot.archive_bytes_read);
    report += "\npackage_cache_hits=";
    report += std::to_string(snapshot.package_cache_hits);
    report += "\njobs=";
    report += std::to_string(snapshot.jobs);
    report += "\nmeshes=";
    report += std::to_string(snapshot.meshes);
    report += "\nmesh_instances=";
    report += std::to_string(snapshot.mesh_instances);
    report += "\nphysics_bodies=";
    report += std::to_string(snapshot.physics_bodies);
    report += "\nphysics_islands=";
    report += std::to_string(snapshot.physics_islands);
    report += "\nphysics_steps=";
    report += std::to_string(snapshot.physics_steps);
    report += "\nphysics_sleeps=";
    report += std::to_string(snapshot.physics_sleeps);
    report += "\nphysics_contact_pairs=";
    report += std::to_string(snapshot.physics_contact_pairs);
    report += "\naudio_voices=";
    report += std::to_string(snapshot.audio_voices);
    report += "\naudio_underruns=";
    report += std::to_string(snapshot.audio_underruns);
    report += "\nmovie_queue_drops=";
    report += std::to_string(snapshot.movie_queue_drops);
    report += "\nmission_ticks=";
    report += std::to_string(snapshot.mission_ticks);
    report += "\ncheckpoint_bytes=";
    report += std::to_string(snapshot.checkpoint_bytes);
    // Caller-supplied state values (never measured here).
    report += "\nmission_state_hash=";
    report += format_u64_hex(snapshot.mission_state_hash);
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

JCResult<std::uint64_t> JCDiagnostics::add(JCDiagnosticCounter counter, std::uint64_t delta) {
    const std::uint8_t raw = static_cast<std::uint8_t>(counter);
    if (raw >= static_cast<std::uint8_t>(JCDiagnosticCounter::count)) {
        return JCResult<std::uint64_t>::err(make_error(JCErrorCode::invalid_argument,
                                                       "jc_diagnostics",
                                                       "unknown diagnostic counter enumerator"));
    }
    switch (counter) {
    case JCDiagnosticCounter::archive_bytes_read:
        state_.archive_bytes_read += delta;
        return JCResult<std::uint64_t>::ok(state_.archive_bytes_read);
    case JCDiagnosticCounter::package_cache_hits:
        state_.package_cache_hits += delta;
        return JCResult<std::uint64_t>::ok(state_.package_cache_hits);
    case JCDiagnosticCounter::jobs:
        state_.jobs += delta;
        return JCResult<std::uint64_t>::ok(state_.jobs);
    case JCDiagnosticCounter::meshes:
        state_.meshes += delta;
        return JCResult<std::uint64_t>::ok(state_.meshes);
    case JCDiagnosticCounter::mesh_instances:
        state_.mesh_instances += delta;
        return JCResult<std::uint64_t>::ok(state_.mesh_instances);
    case JCDiagnosticCounter::physics_bodies:
        state_.physics_bodies += delta;
        return JCResult<std::uint64_t>::ok(state_.physics_bodies);
    case JCDiagnosticCounter::physics_islands:
        state_.physics_islands += delta;
        return JCResult<std::uint64_t>::ok(state_.physics_islands);
    case JCDiagnosticCounter::physics_steps:
        state_.physics_steps += delta;
        return JCResult<std::uint64_t>::ok(state_.physics_steps);
    case JCDiagnosticCounter::physics_sleeps:
        state_.physics_sleeps += delta;
        return JCResult<std::uint64_t>::ok(state_.physics_sleeps);
    case JCDiagnosticCounter::physics_contact_pairs:
        state_.physics_contact_pairs += delta;
        return JCResult<std::uint64_t>::ok(state_.physics_contact_pairs);
    case JCDiagnosticCounter::audio_voices:
        state_.audio_voices += delta;
        return JCResult<std::uint64_t>::ok(state_.audio_voices);
    case JCDiagnosticCounter::audio_underruns:
        state_.audio_underruns += delta;
        return JCResult<std::uint64_t>::ok(state_.audio_underruns);
    case JCDiagnosticCounter::movie_queue_drops:
        state_.movie_queue_drops += delta;
        return JCResult<std::uint64_t>::ok(state_.movie_queue_drops);
    case JCDiagnosticCounter::mission_ticks:
        state_.mission_ticks += delta;
        return JCResult<std::uint64_t>::ok(state_.mission_ticks);
    case JCDiagnosticCounter::checkpoint_bytes:
        state_.checkpoint_bytes += delta;
        return JCResult<std::uint64_t>::ok(state_.checkpoint_bytes);
    case JCDiagnosticCounter::count:
        break; // Unreachable: rejected by the range check above.
    }
    return JCResult<std::uint64_t>::err(make_error(JCErrorCode::invalid_argument, "jc_diagnostics",
                                                   "unknown diagnostic counter enumerator"));
}

void JCDiagnostics::set_mission_state_hash(std::uint64_t hash) noexcept {
    state_.mission_state_hash = hash;
}

void JCDiagnostics::set_frame_samples(const JCDiagnosticsFrameSamples &samples) noexcept {
    state_.frame_samples = samples;
}

JCDiagnosticsSnapshot JCDiagnostics::snapshot() const noexcept {
    return state_;
}

void JCDiagnostics::reset() noexcept {
    state_ = JCDiagnosticsSnapshot{};
}

std::uint64_t JCDiagnostics::state_hash() const noexcept {
    return hash_snapshot(state_);
}

std::string JCDiagnostics::report() const {
    return jc_format_diagnostics_report(state_);
}

} // namespace just_godot
