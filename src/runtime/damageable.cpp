#include "runtime/damageable.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding rule as the other seams: fixed field order, floats by
// IEEE-754 bit pattern, strings length-prefixed and complete. File-local by
// design (the seams do not share a hash utility).

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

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

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1 : 0);
}

void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// A finite, non-negative damage amount; everything else is an invalid input.
bool accepted_amount(float amount) noexcept {
    return std::isfinite(amount) && amount > 0.0f;
}

} // namespace

const char *jc_damage_source_name(JcDamageSource source) noexcept {
    switch (source) {
    case JcDamageSource::weapon:
        return "weapon";
    case JcDamageSource::explosion:
        return "explosion";
    case JcDamageSource::vehicle:
        return "vehicle";
    case JcDamageSource::fall:
        return "fall";
    }
    return "unknown";
}

bool jc_damageable_destroyed(const JcDamageable &target) noexcept {
    return !target.health.alive;
}

bool jc_damageable_equal(const JcDamageable &lhs, const JcDamageable &rhs) noexcept {
    const JcHealth &a = lhs.health;
    const JcHealth &b = rhs.health;
    return a.current == b.current && a.max == b.max && a.armour == b.armour &&
           a.max_armour == b.max_armour && a.alive == b.alive &&
           lhs.invulnerable == rhs.invulnerable && lhs.destroyed_lod == rhs.destroyed_lod &&
           lhs.destroyed_effect == rhs.destroyed_effect && lhs.death_tokens == rhs.death_tokens &&
           lhs.destroyed_tick == rhs.destroyed_tick;
}

JcDamageResult jc_apply_damage(JcDamageable &target, float amount, JcDamageSource source,
                               std::uint64_t tick) noexcept {
    // `source` selects the caller's damage curve (jc_fall_damage and friends
    // are applied by the caller); the split below is source-independent, so
    // the parameter is retained for the event record without changing it.
    (void)source;
    JcDamageResult result;
    if (!accepted_amount(amount)) {
        return result; // invalid input: nothing changes
    }
    result.requested = amount;
    if (target.invulnerable) {
        result.blocked = true;
        return result;
    }
    if (!target.health.alive) {
        result.blocked = true; // a destroyed target takes no further damage
        return result;
    }
    JcHealth &health = target.health;
    float remaining = amount;
    // Native split: armour absorbs first, the remainder hits health.
    if (health.armour > 0.0f) {
        const float absorbed = std::min(health.armour, remaining);
        health.armour -= absorbed;
        remaining -= absorbed;
        result.armour_damage = absorbed;
    }
    if (remaining > 0.0f) {
        const float applied = std::min(health.current, remaining);
        health.current = std::max(0.0f, health.current - remaining);
        result.health_damage = applied;
    }
    if (health.current <= 0.0f) {
        health.current = 0.0f;
        health.alive = false;
        result.died = true;
        result.tokens_emitted = target.death_tokens.size();
        if (tick > 0) {
            target.destroyed_tick =
                static_cast<std::uint32_t>(std::min<std::uint64_t>(tick, 0xFFFFFFFFull));
        }
    }
    return result;
}

void jc_damageable_restore(JcDamageable &target) noexcept {
    target.health.current = target.health.max;
    target.health.armour = target.health.max_armour;
    target.health.alive = true;
    target.destroyed_tick = 0;
}

float jc_health_fraction(const JcHealth &health) noexcept {
    if (!(health.max > 0.0f)) {
        return 0.0f;
    }
    return std::clamp(health.current / health.max, 0.0f, 1.0f);
}

float jc_armour_fraction(const JcHealth &health) noexcept {
    if (!(health.max_armour > 0.0f)) {
        return 0.0f;
    }
    return std::clamp(health.armour / health.max_armour, 0.0f, 1.0f);
}

float jc_fall_damage(float impact_speed) noexcept {
    if (!std::isfinite(impact_speed) || impact_speed <= kJcFallSafeSpeed) {
        return 0.0f;
    }
    return (impact_speed - kJcFallSafeSpeed) * kJcFallDamagePerSpeed;
}

float jc_vehicle_impact_damage(float impact_speed) noexcept {
    if (!std::isfinite(impact_speed) || impact_speed <= kJcVehicleSafeSpeed) {
        return 0.0f;
    }
    return (impact_speed - kJcVehicleSafeSpeed) * kJcVehicleDamagePerSpeed;
}

float jc_explosion_damage(float base, float radius, float distance) noexcept {
    if (!std::isfinite(base) || !std::isfinite(radius) || !std::isfinite(distance) ||
        base <= 0.0f || radius <= 0.0f || distance >= radius) {
        return 0.0f;
    }
    const float clamped = std::max(0.0f, distance);
    return base * (1.0f - clamped / radius);
}

std::uint64_t jc_damageable_hash(const JcDamageable &target) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_f32(hash, target.health.current);
    mix_f32(hash, target.health.max);
    mix_f32(hash, target.health.armour);
    mix_f32(hash, target.health.max_armour);
    mix_bool(hash, target.health.alive);
    mix_bool(hash, target.invulnerable);
    mix_u32(hash, target.destroyed_tick);
    mix_text(hash, target.destroyed_lod);
    mix_text(hash, target.destroyed_effect);
    mix_u64(hash, target.death_tokens.size());
    for (const std::string &token : target.death_tokens) {
        mix_text(hash, token);
    }
    return hash;
}

} // namespace just_godot
