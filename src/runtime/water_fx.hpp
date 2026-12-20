#pragma once

#include "runtime/combat.hpp"           // JcSurfaceMaterial
#include "runtime/water_locomotion.hpp" // JcWaterState

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Water contact presentation events (docs/playability-plan.md W8.3).
//
// Pure C++20 event extraction: turns one tick of already-computed simulation
// read-outs into a small, deterministic list of water presentation events
// (player enter/exit/swim, projectile water splash, floating-body contact
// splash, hull spray). The Godot side (godot/scripts/water_fx.gd) maps each
// event to a particle one-shot and an optional splash sound. This module
// creates no nodes, plays no audio and reads no clock: the session feeds it
// the W4.5 water runtime, the W6.5 projectile impact events and the W8.1
// floating-body rows, then carries the resulting block on the snapshot.
//
// Provenance (docs/decoding-reference.md section 5.9, the particles/effects
// decode):
//  - DECODED identities: the water contact atlases `water_ring.dds`
//    (record 2679611970, 512x128, 4x1/4), `particle_water.dds` (record
//    662255893, 128x128, 1) and `bubble.dds` (record 4190819503, 256x256, 1);
//    the water projectile ring effect `water_rings` (record 2679611970,
//    lifetime 2.22656 s) and bubble `360_water_6_1` (record 4190819503,
//    lifetime 1.5 s, upward force 1.398); the water material token
//    `water_bullet`.
//  - NATIVE (labelled, never promoted): every event KIND, threshold,
//    intensity curve and hull-spray rule below. The original engine's water
//    contact event table is not decoded; these are presentation heuristics
//    over the read-outs the simulation already produces.
//
// Determinism: a pure function of (input, config, carried edge state). No
// wall clock, no randomness, no unordered iteration: events are emitted in a
// fixed order (player events, projectile splashes in impact order, body
// splashes then hull sprays in ascending spawn index). Floats hash by their
// IEEE-754 bits.
// ---------------------------------------------------------------------------

// The presentation event kinds (native labels; fixed order = emission order).
enum class JcWaterFxKind : std::uint8_t {
    player_enter = 0,      // the W4.5 state rose from None to Wading/Swimming
    player_exit = 1,       // the W4.5 state fell back to None
    player_swim = 2,       // the W4.5 state is Swimming this tick
    projectile_splash = 3, // a W6.5 projectile impacted water
    body_splash = 4,       // a W8.1 floating body displaces water at speed
    hull_spray = 5,        // a W8.1 floating body moves fast at the surface
};

inline constexpr std::size_t kJcWaterFxKindCount = 6;

// Stable lowercase name; out-of-range values read "unknown".
const char *jc_water_fx_kind_name(JcWaterFxKind kind) noexcept;

// Native presentation thresholds (labelled native; tests may override).
struct JcWaterFxConfig {
    // Floating-body contact splash: a body displacing water (sum_volume > 0)
    // whose speed reaches min_speed; intensity ramps to 1 at full_speed.
    float body_splash_min_speed = 1.0f;  // m/s
    float body_splash_full_speed = 6.0f; // m/s
    // Hull spray: a body at the surface band moving faster than min_speed;
    // intensity ramps to 1 at full_speed.
    float hull_spray_min_speed = 4.0f;   // m/s
    float hull_spray_full_speed = 12.0f; // m/s
    float hull_surface_band = 2.5f;      // m; |body y - water level| <= band
    // Deterministic cap on events per tick (excess is dropped, never
    // re-ordered).
    std::size_t max_events = 48;
};

// One extracted event (plain data; hashed field by field).
struct JcWaterFxEvent {
    JcWaterFxKind kind = JcWaterFxKind::player_enter;
    std::uint64_t tick = 0;
    std::array<float, 3> position{};
    float intensity = 0.0f;   // 0..1 presentation scale (native curve)
    std::uint64_t source = 0; // vehicle spawn index / projectile id / 0 player
    std::uint64_t seed = 0;   // deterministic per-event particle seed

    friend bool operator==(const JcWaterFxEvent &lhs, const JcWaterFxEvent &rhs) noexcept {
        return lhs.kind == rhs.kind && lhs.tick == rhs.tick && lhs.position == rhs.position &&
               lhs.intensity == rhs.intensity && lhs.source == rhs.source && lhs.seed == rhs.seed;
    }
};

// One W6.5 projectile impact sample (water hits only produce events, but the
// caller may pass every impact: the material gates it).
struct JcWaterFxProjectileSample {
    std::uint64_t projectile = 0;
    std::array<float, 3> position{};
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
    bool exploded = false;
};

// One W8.1 floating-body row sample. `gated` is the plane-gate flag of the
// floating step output; the W8.1 SNAPSHOT row does not carry it, so callers
// pass false there and `sum_volume > 0` is the available contact gate.
struct JcWaterFxBodySample {
    std::uint64_t vehicle = 0;
    bool active = false;
    std::array<float, 3> position{};
    std::array<float, 3> linear_velocity{};
    float sum_volume = 0.0f;
    bool gated = false;
};

// One tick's inputs: the W4.5 water read-out, the W6.5 impacts and the W8.1
// rows. `water_ticks` is the W4.5 consecutive-ticks counter (the enter edge
// reads <= 1, so a restored run that resumes mid-water does not re-enter).
struct JcWaterFxInput {
    std::uint64_t tick = 0;
    JcWaterState player_state = JcWaterState::None;
    float player_depth = 0.0f;
    bool player_submerged = false;
    std::uint64_t player_water_ticks = 0;
    std::array<float, 3> player_position{};
    float player_speed = 0.0f;
    std::vector<JcWaterFxProjectileSample> projectile_hits; // impact order
    std::vector<JcWaterFxBodySample> bodies;                // ascending spawn index
    float water_level = 0.0f;
    bool has_water_level = false;
};

// The carried edge state (value type; one per session). It is presentation
// state: not checkpointed (documented on game_session.hpp).
struct JcWaterFxState {
    JcWaterState prev_player_state = JcWaterState::None;
    bool has_player_state = false;
};

// The per-tick output block carried on the session snapshot.
struct JcWaterFxSnapshot {
    std::size_t count = 0;
    std::array<std::size_t, kJcWaterFxKindCount> kind_counts{};
    std::vector<JcWaterFxEvent> events;
    std::uint64_t state_hash = 0;

    friend bool operator==(const JcWaterFxSnapshot &lhs, const JcWaterFxSnapshot &rhs) noexcept {
        return lhs.count == rhs.count && lhs.kind_counts == rhs.kind_counts &&
               lhs.state_hash == rhs.state_hash && lhs.events == rhs.events;
    }
};

// Extracts one tick's events into `out` (overwritten; `out.events` keeps its
// capacity) and advances `state`. Non-finite samples are skipped (never
// fabricated); negative intensities clamp to 0. Deterministic.
void jc_water_fx_collect(const JcWaterFxInput &input, const JcWaterFxConfig &config,
                         JcWaterFxState &state, JcWaterFxSnapshot &out) noexcept;

// The deterministic per-event particle seed: FNV-1a 64 over (kind byte, tick,
// position, intensity, source) in that fixed order. Identical events seed
// identically; the GDScript presentation feeds it to its PRNG.
std::uint64_t jc_water_fx_event_seed(JcWaterFxKind kind, std::uint64_t tick,
                                     const std::array<float, 3> &position, float intensity,
                                     std::uint64_t source) noexcept;

// Canonical 64-bit FNV-1a over the block in fixed field order: count, every
// kind count (fixed 6-slot order), then each event (kind, tick, position,
// intensity, source, seed) in emission order. Identical blocks hash
// identically; the empty block has a stable non-zero hash.
std::uint64_t jc_water_fx_hash(const JcWaterFxSnapshot &snapshot) noexcept;

} // namespace just_godot
