// Water contact presentation events (docs/playability-plan.md W8.3): the pure
// event extraction over the W4.5 water read-out, the W6.5 projectile impacts
// and the W8.1 floating-body rows. See src/runtime/water_fx.hpp for the full
// contract and the provenance labels.
//
// Pure logic: no Godot, no Jolt, no clock, no randomness, no unordered
// iteration.

#include "runtime/water_fx.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace just_godot {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

std::uint64_t fnv_feed(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t fnv_feed_u8(std::uint64_t hash, std::uint8_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_f32(std::uint64_t hash, float value) noexcept {
    // IEEE-754 bits: -0.0 and 0.0 stay distinct, NaN payloads never leak.
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return fnv_feed(hash, &bits, sizeof(bits));
}

std::uint64_t fnv_feed_position(std::uint64_t hash, const std::array<float, 3> &position) noexcept {
    hash = fnv_feed_f32(hash, position[0]);
    hash = fnv_feed_f32(hash, position[1]);
    return fnv_feed_f32(hash, position[2]);
}

bool position_finite(const std::array<float, 3> &position) noexcept {
    return std::isfinite(position[0]) && std::isfinite(position[1]) && std::isfinite(position[2]);
}

float vec3_length(const std::array<float, 3> &value) noexcept {
    return std::sqrt(value[0] * value[0] + value[1] * value[1] + value[2] * value[2]);
}

// Linear 0..1 ramp from `min` to `max`; a degenerate range is a hard step.
float ramp(float value, float min, float max) noexcept {
    if (!(max > min)) {
        return value >= min ? 1.0f : 0.0f;
    }
    const float t = (value - min) / (max - min);
    return std::clamp(t, 0.0f, 1.0f);
}

float clamp01(float value) noexcept {
    return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}

} // namespace

const char *jc_water_fx_kind_name(JcWaterFxKind kind) noexcept {
    switch (kind) {
    case JcWaterFxKind::player_enter:
        return "player_enter";
    case JcWaterFxKind::player_exit:
        return "player_exit";
    case JcWaterFxKind::player_swim:
        return "player_swim";
    case JcWaterFxKind::projectile_splash:
        return "projectile_splash";
    case JcWaterFxKind::body_splash:
        return "body_splash";
    case JcWaterFxKind::hull_spray:
        return "hull_spray";
    }
    return "unknown";
}

std::uint64_t jc_water_fx_event_seed(JcWaterFxKind kind, std::uint64_t tick,
                                     const std::array<float, 3> &position, float intensity,
                                     std::uint64_t source) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(kind));
    hash = fnv_feed_u64(hash, tick);
    hash = fnv_feed_position(hash, position);
    hash = fnv_feed_f32(hash, intensity);
    return fnv_feed_u64(hash, source);
}

void jc_water_fx_collect(const JcWaterFxInput &input, const JcWaterFxConfig &config,
                         JcWaterFxState &state, JcWaterFxSnapshot &out) noexcept {
    out.events.clear();
    out.kind_counts = {};
    out.count = 0;
    out.state_hash = 0;

    const auto push = [&out, &config, &input](JcWaterFxKind kind,
                                              const std::array<float, 3> &position, float intensity,
                                              std::uint64_t source) {
        if (!position_finite(position) || out.events.size() >= config.max_events) {
            return;
        }
        JcWaterFxEvent event;
        event.kind = kind;
        event.tick = input.tick;
        event.position = position;
        event.intensity = clamp01(intensity);
        event.source = source;
        event.seed = jc_water_fx_event_seed(kind, input.tick, position, event.intensity, source);
        out.events.push_back(event);
    };

    // --- player events (W4.5) -----------------------------------------------
    const bool player_active = input.player_state != JcWaterState::None;
    const bool player_was_active =
        state.has_player_state && state.prev_player_state != JcWaterState::None;
    if (player_active && !player_was_active && input.player_water_ticks <= 1) {
        const float depth = std::isfinite(input.player_depth) ? input.player_depth : 0.0f;
        push(JcWaterFxKind::player_enter, input.player_position,
             std::clamp(0.25f + depth * 0.25f, 0.25f, 1.0f), 0);
    }
    if (!player_active && player_was_active) {
        push(JcWaterFxKind::player_exit, input.player_position, 0.5f, 0);
    }
    if (input.player_state == JcWaterState::Swimming) {
        const float speed =
            std::isfinite(input.player_speed) ? std::max(0.0f, input.player_speed) : 0.0f;
        const float intensity = input.player_submerged
                                    ? std::clamp(0.3f + speed / 3.0f, 0.3f, 1.0f)
                                    : std::clamp(0.2f + speed / 3.0f, 0.2f, 0.8f);
        push(JcWaterFxKind::player_swim, input.player_position, intensity, 0);
    }
    state.prev_player_state = input.player_state;
    state.has_player_state = true;

    // --- projectile water splashes (W6.5, impact order) ----------------------
    for (const JcWaterFxProjectileSample &hit : input.projectile_hits) {
        if (hit.material != JcSurfaceMaterial::water) {
            continue;
        }
        push(JcWaterFxKind::projectile_splash, hit.position, hit.exploded ? 1.0f : 0.7f,
             hit.projectile);
    }

    // --- floating-body contact splash + hull spray (W8.1, ascending index) ---
    for (const JcWaterFxBodySample &body : input.bodies) {
        if (!body.active || body.gated) {
            continue;
        }
        const float speed = vec3_length(body.linear_velocity);
        if (!std::isfinite(speed) || !std::isfinite(body.sum_volume) ||
            !position_finite(body.position)) {
            continue;
        }
        if (body.sum_volume > 0.0f && speed >= config.body_splash_min_speed) {
            push(JcWaterFxKind::body_splash, body.position,
                 ramp(speed, config.body_splash_min_speed, config.body_splash_full_speed),
                 body.vehicle);
        }
        if (speed >= config.hull_spray_min_speed &&
            (!input.has_water_level ||
             std::abs(body.position[1] - input.water_level) <= config.hull_surface_band)) {
            push(JcWaterFxKind::hull_spray, body.position,
                 ramp(speed, config.hull_spray_min_speed, config.hull_spray_full_speed),
                 body.vehicle);
        }
    }

    // Counts and canonical hash over the accepted events, in emission order.
    out.count = out.events.size();
    for (const JcWaterFxEvent &event : out.events) {
        const std::size_t index = static_cast<std::size_t>(event.kind);
        if (index < out.kind_counts.size()) {
            ++out.kind_counts[index];
        }
    }
    out.state_hash = jc_water_fx_hash(out);
}

std::uint64_t jc_water_fx_hash(const JcWaterFxSnapshot &snapshot) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, snapshot.count);
    for (const std::size_t count : snapshot.kind_counts) {
        hash = fnv_feed_u64(hash, count);
    }
    for (const JcWaterFxEvent &event : snapshot.events) {
        hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(event.kind));
        hash = fnv_feed_u64(hash, event.tick);
        hash = fnv_feed_position(hash, event.position);
        hash = fnv_feed_f32(hash, event.intensity);
        hash = fnv_feed_u64(hash, event.source);
        hash = fnv_feed_u64(hash, event.seed);
    }
    return hash;
}

} // namespace just_godot
