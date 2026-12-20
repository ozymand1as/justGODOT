#include "runtime/water_locomotion.hpp"

#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace just_godot {

namespace {

// FNV-1a 64 offset basis / prime — the canonical hash encoding every seam in
// this repository uses (parachute.cpp, anim_state.cpp, game_session.cpp).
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

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u8(std::uint64_t hash, std::uint8_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_f32(std::uint64_t hash, float value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

JCError water_error(JCErrorCode code, std::string reason) noexcept {
    JCError error;
    error.code = code;
    error.source = "water_locomotion";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

bool vec3_finite(const std::array<float, 3> &values) noexcept {
    return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]);
}

bool config_finite(const JcWaterConfig &config) noexcept {
    return std::isfinite(config.wade_max_depth) && std::isfinite(config.wade_max_speed) &&
           std::isfinite(config.swim_max_speed) && std::isfinite(config.surface_band) &&
           std::isfinite(config.boyancy) && std::isfinite(config.drag) &&
           std::isfinite(config.side_area) && std::isfinite(config.linear_damping) &&
           std::isfinite(config.mass) && std::isfinite(config.sphere_radius) && config.mass > 0.0f;
}

} // namespace

const char *jc_water_state_name(JcWaterState state) noexcept {
    switch (state) {
    case JcWaterState::None:
        return "none";
    case JcWaterState::Wading:
        return "wading";
    case JcWaterState::Swimming:
        return "swimming";
    }
    return "unknown";
}

JcWaterEvaluation jc_water_evaluate(const JcWaterReading &reading,
                                    const JcWaterConfig &config) noexcept {
    JcWaterEvaluation evaluation;
    // Defensive finiteness gate (total function): a non-finite reading reads
    // None — the step boundary rejects non-finite readings first.
    if (!std::isfinite(reading.feet_y) || !std::isfinite(reading.water_level) ||
        (reading.has_terrain && !std::isfinite(reading.terrain_y))) {
        return evaluation;
    }
    // Rule 1: no terrain under the feet — the depth is undefined, never in
    // water.
    if (!reading.has_terrain) {
        return evaluation;
    }
    // Rule 2: the terrain at or above the water plane is dry ground — the
    // exit-to-ground handback (strict > rejects NaN).
    if (reading.terrain_y >= reading.water_level) {
        return evaluation;
    }
    // Rule 3: the feet at or above the water surface + band are clearly above
    // the water (jumped out / airborne over water). Strict, so NaN feet never
    // engage a state.
    if (reading.feet_y >= reading.water_level + config.surface_band) {
        return evaluation;
    }
    // Rule 4: depth-driven state (native threshold).
    evaluation.depth = reading.water_level - reading.terrain_y;
    evaluation.submerged = reading.feet_y < reading.water_level;
    evaluation.state =
        (evaluation.depth < config.wade_max_depth) ? JcWaterState::Wading : JcWaterState::Swimming;
    return evaluation;
}

bool jc_water_runtime_equal(const JcWaterRuntimeState &a, const JcWaterRuntimeState &b) noexcept {
    return a.state == b.state && a.depth == b.depth && a.submerged == b.submerged &&
           a.water_ticks == b.water_ticks;
}

std::uint64_t jc_water_state_hash(const JcWaterRuntimeState &state) noexcept {
    std::uint64_t hash = fnv_feed_u8(kFnvOffsetBasis, static_cast<std::uint8_t>(state.state));
    // depth by IEEE-754 bit pattern (the save system's float rule): identical
    // depths hash identically, no float arithmetic in the hash.
    std::uint32_t depth_bits = 0;
    static_assert(sizeof(depth_bits) == sizeof(state.depth),
                  "the water state hash assumes IEEE-754 binary32");
    std::memcpy(&depth_bits, &state.depth, sizeof(depth_bits));
    hash = fnv_feed(hash, &depth_bits, sizeof(depth_bits));
    hash = fnv_feed_u8(hash, state.submerged ? 1u : 0u);
    return fnv_feed_u64(hash, state.water_ticks);
}

JCResult<JcWaterStepResult> jc_water_step(JCPlayerState &player, JcWaterRuntimeState &runtime,
                                          const JcWaterReading &reading,
                                          const JcWaterConfig &config, float dt) noexcept {
    // --- validation before mutation (the parachute convention) ---------------
    if (!vec3_finite(player.position) || !vec3_finite(player.velocity)) {
        return JCResult<JcWaterStepResult>::err(water_error(
            JCErrorCode::invalid_argument, "water player state has a non-finite component"));
    }
    if (!std::isfinite(dt)) {
        return JCResult<JcWaterStepResult>::err(
            water_error(JCErrorCode::invalid_argument, "water step dt is non-finite"));
    }
    if (!std::isfinite(reading.feet_y) || !std::isfinite(reading.water_level) ||
        (reading.has_terrain && !std::isfinite(reading.terrain_y))) {
        return JCResult<JcWaterStepResult>::err(
            water_error(JCErrorCode::invalid_argument, "water reading has a non-finite component"));
    }
    if (!config_finite(config)) {
        return JCResult<JcWaterStepResult>::err(
            water_error(JCErrorCode::invalid_argument, "water config has a non-finite component"));
    }

    // Negative dt clamps to 0 (the remaster convention); dt is capped like the
    // flight controller. dt = 0 degrades to a pure re-evaluation (no forces).
    const float step = (dt < 0.0f) ? 0.0f : (dt > kJcWaterMaxDt ? kJcWaterMaxDt : dt);

    JcWaterStepResult result;
    const JcWaterEvaluation evaluation = jc_water_evaluate(reading, config);
    result.state = evaluation.state;
    result.depth = evaluation.depth;
    result.submerged = evaluation.submerged;

    // Carry the runtime forward (state/depth/submerged; the tick counter only
    // advances while in water — a None tick resets it, the session then drops
    // the optional and hands the player back to the plain on-foot controller).
    runtime.state = evaluation.state;
    runtime.depth = evaluation.depth;
    runtime.submerged = evaluation.submerged;
    runtime.water_ticks = (evaluation.state == JcWaterState::None) ? 0 : runtime.water_ticks + 1;

    if (evaluation.state == JcWaterState::None) {
        // No forces: the capsule controller's state stands untouched.
        result.hash = kFnvOffsetBasis;
        result.hash = fnv_feed_u8(result.hash, static_cast<std::uint8_t>(result.state));
        result.hash = fnv_feed_f32(result.hash, result.depth);
        result.hash = fnv_feed_u8(result.hash, result.submerged ? 1u : 0u);
        result.hash = fnv_feed_u8(result.hash, 0); // clamped
        result.hash = fnv_feed_f32(result.hash, result.lift);
        return JCResult<JcWaterStepResult>::ok(result);
    }

    // --- capsule-as-sphere buoyancy + drag (DECODED formulas) ----------------
    // The player capsule is approximated as a sphere of radius
    // config.sphere_radius (capsule height / 2) centred on the capsule centre
    // (JCPlayerState.position is the centre) — labelled native. The sphere cap
    // volume/area, the lift and the drag split are the decoded guest formulas
    // (docs/decoding-reference.md sections 7.15/7.16, src/physics/buoyancy.hpp).
    const JCBuoyancySphereCap cap =
        jc_buoyancy_sphere_cap(config.sphere_radius, player.position[1], reading.water_level);
    const float lift = jc_buoyancy_lift(cap.volume, config.boyancy);
    result.lift = lift;

    const JCVec3 velocity{player.velocity[0], player.velocity[1], player.velocity[2]};
    // The drag axis is the vertical (the guest path uses the body-local Z
    // axis; the player has no body orientation here — the vertical axis is the
    // native choice). jc_buoyancy_drag splits the velocity into the axis-
    // normal (vertical) and tangent (horizontal) parts and applies the
    // decoded drag with the 1e-4 skip.
    const JCVec3 up_axis{0.0f, 1.0f, 0.0f};
    const JCVec3 drag_force =
        jc_buoyancy_drag(cap.area, config.drag, config.side_area, velocity, up_axis);

    // The decoded integrate order (jc_integrate_linear): v += inv_mass*dt*F;
    // v += dt*gravity; v *= max(0, 1 - rate*dt). This step supplies NO gravity
    // of its own (the capsule controller already applied it this tick) and
    // only the water linear damping.
    const float inv_mass = 1.0f / config.mass;
    const JCVec3 total_force{drag_force.x, drag_force.y + lift, drag_force.z};
    JCVec3 integrated = velocity;
    integrated = integrated + total_force * (inv_mass * step);
    integrated = integrated + JCVec3{0.0f, 0.0f, 0.0f} * step; // gravity: none this step
    const float decay = 1.0f - config.linear_damping * step;
    integrated = integrated * (decay > 0.0f ? decay : 0.0f);

    // --- horizontal speed limits (native table) ------------------------------
    const float limit =
        (evaluation.state == JcWaterState::Wading) ? config.wade_max_speed : config.swim_max_speed;
    const float horizontal_sq = integrated.x * integrated.x + integrated.z * integrated.z;
    if (horizontal_sq > limit * limit && horizontal_sq > 0.0f) {
        const float scale = limit / std::sqrt(horizontal_sq);
        integrated.x *= scale;
        integrated.z *= scale;
        result.clamped = true;
    }

    player.velocity[0] = integrated.x;
    player.velocity[1] = integrated.y;
    player.velocity[2] = integrated.z;

    result.hash = kFnvOffsetBasis;
    result.hash = fnv_feed_u8(result.hash, static_cast<std::uint8_t>(result.state));
    result.hash = fnv_feed_f32(result.hash, result.depth);
    result.hash = fnv_feed_u8(result.hash, result.submerged ? 1u : 0u);
    result.hash = fnv_feed_u8(result.hash, result.clamped ? 1u : 0u);
    result.hash = fnv_feed_f32(result.hash, result.lift);
    return JCResult<JcWaterStepResult>::ok(result);
}

} // namespace just_godot
