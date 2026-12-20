#pragma once

#include "assets/weapon_reader.hpp"
#include "runtime/combat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Persistent projectiles, explosive placement and material impact mapping
// (docs/playability-plan.md W6.5).
//
// Pure C++20, engine-independent (no Godot types, no wall clock, no hidden
// globals). Lives in jc_runtime beside the W6.2 combat core: the session owns
// one JcProjectileManager, steps it every fixed tick against the same
// JCCombatScene the traces use, and applies the reported damage events to the
// W6.3 damageable core.
//
// What is DECODED (weapon_reader.hpp / decoding-reference section 2.6):
// launch speed `ammo_velocity`, range `ammo_max_range`, damage
// `ammo_max_damage_player`/`_ai`, splash radius `ammo_area_damage_radius`, the
// explosive effect id `ammo_explosion_effect`, the fire effect id and the
// delivery classification inputs (bullet type / pellets). Material TEXTURE
// tokens are decoded asset data (section 5.7).
//
// What is NATIVE and labelled here (never presented as decoded):
//  - the per-projectile ballistic step: semi-implicit Euler at the fixed
//    capsule tick, world gravity (the same -22 m/s^2 the W6.2 trace uses; the
//    shipped table has no gravity or drag column), zero drag;
//  - the placement classification of an explosive row (timed / triggered /
//    remote): read off the decoded weapon NAME tokens, since no shipped column
//    carries a placement kind;
//  - the timed fuse length, the throw speed of a placed grenade and the
//    remote-trigger rule;
//  - the material impact mapping (decoding-reference section 5.7: rock ->
//    `bullit_rock`, sand -> `bullit_sand`, water -> `water_bullet`, unknown ->
//    `bullet_hit`; no shipped material->effect table exists). No shipped
//    material->SOUND table exists either, so the recorded sound id stays -1
//    (unset) unless a caller supplies one;
//  - the explosion line-of-sight rule (see jc_explosion_target_damage).
//
// Determinism: the manager is a value state stepped in projectile-id order;
// the ids are monotonic from a seeded counter, no randomness is used, and
// every float operation is plain IEEE-754 in a fixed order. Identical input
// sequences produce bit-identical state and hash. Fixed dt is the capsule
// constant (1/120 s), matching jc_projectile_trace.
// ---------------------------------------------------------------------------

// Native fallback launch speed when a row authors no `ammo_velocity` (the
// reference projectile module's default envelope).
inline constexpr float kJcProjectileFallbackSpeed = 50.0f;
// Native timed-fuse length for a placed timed explosive (1.5 s at 120 Hz).
inline constexpr std::uint32_t kJcProjectileTimedFuseTicks = 180;
// Native throw speed of a placed grenade along the aim direction (m/s).
inline constexpr float kJcProjectileThrowSpeed = 12.0f;
// Hard cap on live projectiles (a session never grows without bound).
inline constexpr std::size_t kJcProjectileMaxLive = 256;
// Hard cap on the flight tick counter of one projectile (mirrors the W6.2
// trace cap so a persistent entity can never outlive a bounded trace).
inline constexpr std::uint32_t kJcProjectileMaxTicks = 4096;
// Native projectile radius used for the ground/actor proximity record only;
// the trace itself is a pure segment sweep.
inline constexpr float kJcProjectileRadius = 0.05f;

// The material impact mapping (W6.5): one resolved hit's presentation record.
// `effect_id` is a shipped effect token where documented (the four section
// 5.7 outcomes), otherwise "bullet_hit"; `sound_id` is -1 when unset.
struct JcMaterialHit {
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
    std::string_view effect_id = "bullet_hit";
    int sound_id = -1;
};

// Maps one hit to its impact effect. The KIND supplies a native default
// material when the primitive carries none (agent -> flesh, vehicle ->
// metal, object/static -> unknown, terrain -> the scene's material); the four
// documented material outcomes above are the only effect ids produced.
JcMaterialHit jc_material_hit_mapping(JcCombatHitKind kind, JcSurfaceMaterial material) noexcept;

// The three explosive placement kinds (native classification of a decoded
// explosive row's name; `none` for a non-explosive projectile).
enum class JcExplosivePlacement : std::uint8_t {
    none = 0,
    timed = 1,     // a grenade: thrown, fuse counts down, explodes in place
    triggered = 2, // a rocket/shell: flies, explodes on the first impact
    remote = 3,    // C4/satchel: placed stationary, detonated by the player
};

const char *jc_explosive_placement_name(JcExplosivePlacement placement) noexcept;

// The projectile entity kind (presentation + rules).
enum class JcProjectileKind : std::uint8_t {
    bullet = 0, // a plain ballistic round (projectile delivery)
    rocket = 1, // a triggered explosive
    grenade = 2,
    remote_explosive = 3,
};

const char *jc_projectile_kind_name(JcProjectileKind kind) noexcept;

// Who fired a projectile (registry ids address actors, 0 is the player).
enum class JcProjectileOwner : std::uint8_t {
    player = 0,
    agent = 1,
    vehicle = 2,
};

// One projectile's immutable description, derived from a weapon row (or
// supplied directly by a mission/test).
struct JcProjectileSpec {
    int weapon_id = -1;
    JcProjectileKind kind = JcProjectileKind::bullet;
    JcExplosivePlacement placement = JcExplosivePlacement::none;
    JcProjectileOwner owner = JcProjectileOwner::player;
    std::uint64_t owner_id = 0;
    float speed = kJcProjectileFallbackSpeed;
    float gravity = kJcCombatProjectileGravity;
    float max_range = kJcCombatFallbackRange;
    float damage = 0.0f;
    float area_radius = 0.0f;
    std::uint32_t fuse_ticks = 0;
    bool explode_on_impact = false;
    std::string explosion_effect; // decoded `ammo_explosion_effect` (may be empty)
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
};

// Native row classification: the delivery rule of combat.hpp plus the
// placement/kind tokens of the weapon name (grenade/mine -> timed,
// remote/c4/satchel -> remote, other explosive rows -> triggered). Fields the
// row does not author keep the documented native defaults above.
JcProjectileSpec jc_projectile_spec_from_weapon(const JcWeaponRecord &weapon) noexcept;

// One live projectile. `position`/`velocity` are the ballistic state; `travel`
// is path length; `ticks` the flight tick counter; `fuse_ticks_left` counts
// down only for timed placement; `armed` gates the remote trigger (a remote
// explosive is armed immediately, the original's arming delay is not decoded).
struct JcProjectile {
    std::uint32_t id = 0;
    JcProjectileSpec spec;
    JcCombatVec3 position{};
    JcCombatVec3 velocity{};
    float travel = 0.0f;
    std::uint32_t ticks = 0;
    std::uint32_t fuse_ticks_left = 0;
    bool active = true;
    bool armed = true;
    // A thrown timed explosive came to rest on a surface; only its fuse runs.
    bool resting = false;
    std::uint32_t spawn_tick = 0;
};

// What ended one projectile this step (presentation + damage hand-off).
enum class JcProjectileEventKind : std::uint8_t {
    impact = 0,    // hit the scene; `hit` is the resolved hit
    expired = 1,   // spent its range or tick cap
    detonated = 2, // a timed/remote explosive went off in place
};

const char *jc_projectile_event_kind_name(JcProjectileEventKind kind) noexcept;

// One event of a step. A `detonated` or explosive `impact` carries
// `exploded = true` with the explosion centre/radius/base damage the session
// applies; every impact carries the material record.
struct JcProjectileEvent {
    std::uint32_t projectile_id = 0;
    JcProjectileEventKind kind = JcProjectileEventKind::impact;
    JcCombatHit hit{};
    JcMaterialHit material{};
    JcCombatVec3 position{};
    bool exploded = false;
    float area_radius = 0.0f;
    float base_damage = 0.0f;
};

// The persistent projectile population. `next_id` starts at 1 so 0 reads as
// "no projectile". `grenades_enabled` is the W5.3 grenade-manager hook state
// (the mission VM's grenade_enable/grenade_disable tokens); a grenade spawn is
// refused while disabled. Counters are deterministic work counters.
struct JcProjectileManager {
    std::vector<JcProjectile> projectiles; // ascending id (stable order)
    std::uint32_t next_id = 1;
    bool grenades_enabled = true;
    std::uint64_t spawned = 0;
    std::uint64_t refused = 0;
    std::uint64_t impacts = 0;
    std::uint64_t explosions = 0;
    std::uint64_t expired = 0;
    std::uint64_t grenade_tokens = 0;
};

// Spawns one projectile from `origin` along `direction` (normalized; a zero
// or non-finite direction is rejected). Returns the id, or 0 when rejected:
// a non-finite origin/spec field, a live cap, or a grenade while the grenade
// manager is disabled. Deterministic: the id is next_id++ in call order.
// `tick` is the spawning session tick (recorded, hashed).
std::uint32_t jc_projectile_spawn(JcProjectileManager &manager, const JcProjectileSpec &spec,
                                  const JcCombatVec3 &origin, const JcCombatVec3 &direction,
                                  std::uint32_t tick = 0) noexcept;

// Spawns from a decoded weapon row (spec = jc_projectile_spec_from_weapon).
std::uint32_t jc_projectile_spawn_from_weapon(JcProjectileManager &manager,
                                              const JcWeaponRecord &weapon,
                                              const JcCombatVec3 &origin,
                                              const JcCombatVec3 &direction,
                                              JcProjectileOwner owner, std::uint64_t owner_id,
                                              std::uint32_t tick = 0) noexcept;

// Places a stationary explosive (remote/timed) at `position` with the given
// velocity (zero for a planted charge). Same rejection rules as spawn.
std::uint32_t jc_projectile_place_explosive(JcProjectileManager &manager,
                                            const JcProjectileSpec &spec,
                                            const JcCombatVec3 &position,
                                            const JcCombatVec3 &velocity,
                                            std::uint32_t tick = 0) noexcept;

// Advances every live projectile ONE fixed tick (kJCCapsuleFixedDt) in
// ascending id order:
//  - timed explosions count their fuse down and detonate at zero;
//  - remote explosives stay in place until triggered (armed immediately);
//  - every other projectile integrates the ballistic step and traces the
//    swept segment against `scene`; the first hit resolves the material
//    record, ends the projectile and -- for an explosive spec or a nonzero
//    splash radius -- reports the explosion;
//  - a projectile that spent its range or the tick cap expires (an explosive
//    spec still explodes at the expiry point: a rocket that ran out of range
//    detonates, a remote charge never expires in flight because it is
//    stationary and has no range cap while armed).
// Appends one event per impact/detonation/expiry to `events` in projectile id
// order and compacts the inactive entries deterministically. No allocation
// beyond `events` and the compaction.
void jc_projectile_step(JcProjectileManager &manager, const JCCombatScene &scene,
                        std::vector<JcProjectileEvent> &events) noexcept;

// Triggers every armed remote explosive (the player's detonator): each
// detonates in place, appending one `detonated` event in id order. Returns
// the number detonated.
std::uint32_t jc_projectile_remote_trigger(JcProjectileManager &manager,
                                           std::vector<JcProjectileEvent> &events) noexcept;

// Consumes one grenade-manager token ("grenade_enable"/"grenade_disable",
// the W5.3 token classes). Returns true when the token was consumed; unknown
// tokens are ignored. Deterministic: increments the token counter only on a
// consumed token.
bool jc_projectile_grenade_token(JcProjectileManager &manager, std::string_view token) noexcept;

// Canonical 64-bit FNV-1a over the manager in fixed field order: next id, the
// grenade flag, the counters, the live count and every projectile in vector
// order (id, spec scalars, position/velocity/travel/ticks/fuse/flags). The
// explosion effect string is length-prefixed and complete. Deterministic.
std::uint64_t jc_projectile_manager_hash(const JcProjectileManager &manager) noexcept;

// --- explosion area rule -----------------------------------------------------

// One candidate victim of an explosion: a registry actor or the player.
struct JcExplosionTarget {
    JcCombatTargetKind kind = JcCombatTargetKind::agent;
    std::uint64_t id = 0;
    JcCombatVec3 point{}; // the victim centre used for distance and LOS
};

// One victim's resolved explosion exposure.
struct JcExplosionHit {
    JcCombatTargetKind kind = JcCombatTargetKind::agent;
    std::uint64_t id = 0;
    float distance = 0.0f;
    float damage = 0.0f;
    bool line_of_sight = false;
    bool direct = false;
};

// The explosion LOS/cover rule (NATIVE, documented): a victim takes splash
// damage when the straight segment from the explosion centre to the victim
// centre is clear in `los_scene` (terrain + static bodies; actors never block
// each other, the same rule the agent perception uses). A `direct` victim (the
// entity the projectile itself hit) always takes the full base damage. The
// damage curve is the decoded-input-free native jc_explosion_damage
// (damageable.hpp): base at distance 0, linearly down to 0 at the radius.
// Candidates are evaluated in the caller's order; the result keeps that order
// (deterministic).
std::vector<JcExplosionHit>
jc_explosion_targets(const JCCombatScene &los_scene, const JcCombatVec3 &center, float radius,
                     float base_damage, const std::vector<JcExplosionTarget> &targets,
                     JcCombatTargetKind direct_kind, std::uint64_t direct_id) noexcept;

} // namespace just_godot
