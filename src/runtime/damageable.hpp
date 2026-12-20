#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Damageable core (docs/playability-plan.md W6.3) — health, armour, damage
// sources, invulnerability, death state and the destroyed `.lod` swap record.
//
// Pure C++20, engine-independent (no Godot types, no wall clock, no hidden
// globals). Lives in jc_runtime beside the entity registry: the registry
// carries one JcDamageable per actor record, the game session carries the
// player's, and the mission VM is fed the death tokens of a destroyed actor.
//
// Provenance:
//  - The damage SOURCE SET (weapon, explosion, vehicle, fall) is the W6.3
//    documented set; melee is a weapon source (the native unarmed swing has
//    no weapon-table row, see combat.hpp).
//  - `CDamageableObject` health (0x8c15bd26), destroyed `.lod` (0xd221db60),
//    destroyed effect (0x9f2757df) and death tokens (0x0de66400) are decoded
//    fields (decoding-reference section 2.5; blo_reader.hpp retains them).
//  - The ARMOUR SPLIT (armour absorbs first, remainder to health), the fall/
//    impact/explosion curves and the default player health are NATIVE
//    interpretations ported from the reference model
//    (jcause/remaster/gameplay/combat.hpp `apply_damage`), clearly labelled:
//    no decoded armour column or damage curve exists in the shipped data.
//
// Determinism: every function is a pure function of its arguments; floats are
// compared/hashed by value and IEEE-754 bit pattern, never by locale; no
// container iteration order except the record's own document-order vectors.
// ---------------------------------------------------------------------------

// What produced one damage event (W6.3 set).
enum class JcDamageSource : std::uint8_t {
    weapon = 0,    // bullet/pellet/melee hit from one weapon record
    explosion = 1, // area damage at an impact point
    vehicle = 2,   // vehicle collision/impact
    fall = 3,      // landing impact
};

// Stable lowercase name ("weapon", "explosion", "vehicle", "fall"); any
// out-of-range value returns "unknown". Allocation-free.
const char *jc_damage_source_name(JcDamageSource source) noexcept;

// Native health defaults: the player and any actor without a decoded health
// column start at 100 with no armour. Agent records override `max` from the
// decoded prototype field 0x721305f0; no shipped column gives armour.
inline constexpr float kJcDefaultMaxHealth = 100.0f;

// Native damage curves (labelled native; the reference model's defaults):
// below the safe speed an impact hurts nothing, above it the excess speed
// scales the damage linearly.
inline constexpr float kJcFallSafeSpeed = 12.0f;        // m/s downward
inline constexpr float kJcFallDamagePerSpeed = 8.0f;    // health per m/s
inline constexpr float kJcVehicleSafeSpeed = 8.0f;      // m/s impact
inline constexpr float kJcVehicleDamagePerSpeed = 4.0f; // health per m/s

// One pool pair: current/max health and current/max armour. `alive` is false
// once health reaches zero; a dead pool takes no further damage.
struct JcHealth {
    float current = kJcDefaultMaxHealth;
    float max = kJcDefaultMaxHealth;
    float armour = 0.0f;
    float max_armour = 0.0f;
    bool alive = true;
};

// The full damageable state of one entity: the health pools plus the
// decoded destroyed-swap record and death token list. `invulnerable` honours
// the mission VM's rico_vulnerable flag for the player and is per-actor for
// agents; `destroyed_tick` stamps the death (0 while alive).
struct JcDamageable {
    JcHealth health{};
    bool invulnerable = false;
    std::string destroyed_lod;             // 0xd221db60, "" when absent
    std::string destroyed_effect;          // 0x9f2757df, "" when absent
    std::vector<std::string> death_tokens; // 0x0de66400 / agent 0xa0cc3516
    std::uint32_t destroyed_tick = 0;
};

// True when the health pool is empty (the destroyed state).
bool jc_damageable_destroyed(const JcDamageable &target) noexcept;

// Value equality on every field (used by tests and deterministic checks).
bool jc_damageable_equal(const JcDamageable &lhs, const JcDamageable &rhs) noexcept;

// One applied damage event. `requested` echoes the accepted amount (0 for an
// ignored one); `armour_damage`/`health_damage` are the split actually
// applied; `blocked` is true when invulnerability or the dead state refused
// it; `died` is true exactly on the transition to destroyed (so the caller
// emits the death tokens exactly once); `tokens_emitted` is the count the
// caller must feed into the mission stream from target.death_tokens.
struct JcDamageResult {
    float requested = 0.0f;
    float armour_damage = 0.0f;
    float health_damage = 0.0f;
    bool blocked = false;
    bool died = false;
    std::size_t tokens_emitted = 0;
};

// Applies one damage event to `target` (W6.3). Contract:
//  - a non-finite or negative amount is IGNORED (no mutation, all-zero result,
//    blocked stays false: it is an invalid input, not an invulnerable target);
//  - an invulnerable target is BLOCKED (no mutation, blocked = true);
//  - a destroyed target takes no further damage (blocked = true, died = false);
//  - otherwise armour absorbs first (up to its current value), the remainder
//    hits health (native split, see the file comment); health floors at zero,
//    and reaching zero sets alive = false, stamps `destroyed_tick` when
//    `tick` is non-zero, and reports died with the token count.
// `tick` is the fixed simulation tick of the event (0 = unknown).
JcDamageResult jc_apply_damage(JcDamageable &target, float amount, JcDamageSource source,
                               std::uint64_t tick = 0) noexcept;

// Restores health/armour to their maxima and clears the destroyed state
// (respawn). The swap record and token list are kept (they are authored data,
// not state).
void jc_damageable_restore(JcDamageable &target) noexcept;

// Health fraction in [0, 1] (0 for a non-positive max) and armour fraction.
float jc_health_fraction(const JcHealth &health) noexcept;
float jc_armour_fraction(const JcHealth &health) noexcept;

// Native fall damage from a downward impact speed (m/s): 0 below the safe
// speed, then (speed - safe) * per-speed. Non-finite/negative reads 0.
float jc_fall_damage(float impact_speed) noexcept;

// Native vehicle impact damage from a collision speed (m/s), same curve shape
// with the vehicle constants. Non-finite/negative reads 0.
float jc_vehicle_impact_damage(float impact_speed) noexcept;

// Native linear explosion falloff: `base` at distance 0, 0 at distance >=
// radius (radius <= 0 or a non-finite input reads 0). Distances are clamped
// at zero.
float jc_explosion_damage(float base, float radius, float distance) noexcept;

// Canonical 64-bit FNV-1a hash over the damageable in fixed field order:
// health (current/max/armour/max_armour by IEEE-754 bits + alive flag),
// invulnerable, destroyed tick, destroyed `.lod` and effect (length-prefixed
// complete strings) and every death token in order. Deterministic.
std::uint64_t jc_damageable_hash(const JcDamageable &target) noexcept;

} // namespace just_godot
