// W6.5 persistent projectiles, explosive placement, material impact mapping
// and the explosion area rule. See src/runtime/projectiles.hpp for the
// contract and the provenance labels (decoded columns vs native policy).
// Pure logic: no Godot, no Jolt, no clock, no randomness, no container
// iteration order -- every function is deterministic in its arguments.

#include "runtime/projectiles.hpp"

#include "runtime/damageable.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace just_godot {
namespace {

constexpr float kFixedDt = static_cast<float>(kJCCapsuleFixedDt);

bool finite_vec(const JcCombatVec3 &value) noexcept {
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
}

JcCombatVec3 add(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

JcCombatVec3 sub(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

JcCombatVec3 scale(const JcCombatVec3 &value, float factor) noexcept {
    return {value[0] * factor, value[1] * factor, value[2] * factor};
}

float length_squared(const JcCombatVec3 &value) noexcept {
    return value[0] * value[0] + value[1] * value[1] + value[2] * value[2];
}

float length(const JcCombatVec3 &value) noexcept {
    return std::sqrt(length_squared(value));
}

bool normalize(JcCombatVec3 &value) noexcept {
    const float magnitude = length(value);
    if (!(magnitude > 1e-6f) || !std::isfinite(magnitude)) {
        return false;
    }
    value = scale(value, 1.0f / magnitude);
    return true;
}

bool finite_spec(const JcProjectileSpec &spec) noexcept {
    return std::isfinite(spec.speed) && std::isfinite(spec.gravity) &&
           std::isfinite(spec.max_range) && std::isfinite(spec.damage) &&
           std::isfinite(spec.area_radius);
}

// Case-insensitive substring test used only for the native placement
// classification of decoded weapon names.
bool name_contains(std::string_view name, std::string_view token) noexcept {
    if (token.empty() || token.size() > name.size()) {
        return false;
    }
    const auto lower = [](char value) {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
    };
    for (std::size_t start = 0; start + token.size() <= name.size(); ++start) {
        bool match = true;
        for (std::size_t i = 0; i < token.size(); ++i) {
            if (lower(name[start + i]) != lower(token[i])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

// Native default material of a hit kind when the primitive carries none.
JcSurfaceMaterial default_material(JcCombatHitKind kind) noexcept {
    switch (kind) {
    case JcCombatHitKind::agent:
        return JcSurfaceMaterial::flesh;
    case JcCombatHitKind::vehicle:
        return JcSurfaceMaterial::metal;
    case JcCombatHitKind::terrain:
    case JcCombatHitKind::static_body:
    case JcCombatHitKind::object:
        break;
    }
    return JcSurfaceMaterial::unknown;
}

JcCombatVec3 direction_from(const JcCombatVec3 &direction, float speed) noexcept {
    JcCombatVec3 unit = direction;
    if (!normalize(unit)) {
        return {};
    }
    return scale(unit, speed);
}

} // namespace

const char *jc_explosive_placement_name(JcExplosivePlacement placement) noexcept {
    switch (placement) {
    case JcExplosivePlacement::timed:
        return "timed";
    case JcExplosivePlacement::triggered:
        return "triggered";
    case JcExplosivePlacement::remote:
        return "remote";
    case JcExplosivePlacement::none:
        break;
    }
    return "none";
}

const char *jc_projectile_kind_name(JcProjectileKind kind) noexcept {
    switch (kind) {
    case JcProjectileKind::bullet:
        return "bullet";
    case JcProjectileKind::rocket:
        return "rocket";
    case JcProjectileKind::grenade:
        return "grenade";
    case JcProjectileKind::remote_explosive:
        return "remote_explosive";
    }
    return "unknown";
}

const char *jc_projectile_event_kind_name(JcProjectileEventKind kind) noexcept {
    switch (kind) {
    case JcProjectileEventKind::impact:
        return "impact";
    case JcProjectileEventKind::expired:
        return "expired";
    case JcProjectileEventKind::detonated:
        return "detonated";
    }
    return "unknown";
}

JcMaterialHit jc_material_hit_mapping(JcCombatHitKind kind, JcSurfaceMaterial material) noexcept {
    JcMaterialHit out;
    out.material = material == JcSurfaceMaterial::unknown ? default_material(kind) : material;
    // The four documented outcomes (section 5.7) -- the only effect ids.
    switch (out.material) {
    case JcSurfaceMaterial::rock:
        out.effect_id = "bullit_rock";
        break;
    case JcSurfaceMaterial::sand:
        out.effect_id = "bullit_sand";
        break;
    case JcSurfaceMaterial::water:
        out.effect_id = "water_bullet";
        break;
    case JcSurfaceMaterial::unknown:
    case JcSurfaceMaterial::metal:
    case JcSurfaceMaterial::wood:
    case JcSurfaceMaterial::flesh:
    case JcSurfaceMaterial::concrete:
        out.effect_id = "bullet_hit";
        break;
    }
    // No shipped material -> sound table exists: the sound id stays unset.
    out.sound_id = -1;
    return out;
}

JcProjectileSpec jc_projectile_spec_from_weapon(const JcWeaponRecord &weapon) noexcept {
    JcProjectileSpec spec;
    spec.weapon_id = weapon.id;
    spec.explosion_effect = weapon.explosion_effect;
    spec.speed = weapon.ammo_velocity > 0.0f ? weapon.ammo_velocity : kJcProjectileFallbackSpeed;
    spec.max_range = weapon.range > 0.0f ? weapon.range : kJcCombatFallbackRange;
    spec.damage = weapon.damage_player > 0.0f ? weapon.damage_player : weapon.damage_ai;
    spec.area_radius = weapon.area_radius;
    const JcWeaponDelivery delivery = jc_weapon_delivery(weapon);
    if (delivery == JcWeaponDelivery::explosive) {
        if (name_contains(weapon.name, "grenade") || name_contains(weapon.name, "mine")) {
            spec.placement = JcExplosivePlacement::timed;
            spec.kind = JcProjectileKind::grenade;
            spec.fuse_ticks = kJcProjectileTimedFuseTicks;
            // A thrown grenade uses the native throw velocity, not a rocket's
            // muzzle speed.
            spec.speed = kJcProjectileThrowSpeed;
        } else if (name_contains(weapon.name, "remote") || name_contains(weapon.name, "c4") ||
                   name_contains(weapon.name, "satchel")) {
            spec.placement = JcExplosivePlacement::remote;
            spec.kind = JcProjectileKind::remote_explosive;
            spec.speed = 0.0f;
        } else {
            spec.placement = JcExplosivePlacement::triggered;
            spec.kind = JcProjectileKind::rocket;
        }
        spec.explode_on_impact = spec.placement == JcExplosivePlacement::triggered;
    } else {
        spec.kind = JcProjectileKind::bullet;
        // A projectile-delivery row with a splash radius still explodes on
        // impact (the W6.2 rocket case is bullet type 7 + area radius).
        spec.explode_on_impact = spec.area_radius > 0.0f;
    }
    return spec;
}

std::uint32_t jc_projectile_spawn(JcProjectileManager &manager, const JcProjectileSpec &spec,
                                  const JcCombatVec3 &origin, const JcCombatVec3 &direction,
                                  std::uint32_t tick) noexcept {
    if (manager.projectiles.size() >= kJcProjectileMaxLive || !finite_vec(origin) ||
        !finite_vec(direction) || !finite_spec(spec)) {
        ++manager.refused;
        return 0;
    }
    if (spec.placement == JcExplosivePlacement::timed && !manager.grenades_enabled) {
        ++manager.refused; // the grenade manager disabled grenades (W5.3 hook)
        return 0;
    }
    const JcCombatVec3 velocity = direction_from(direction, spec.speed);
    if (spec.placement != JcExplosivePlacement::remote && spec.speed > 0.0f &&
        length_squared(velocity) <= 0.0f) {
        ++manager.refused;
        return 0;
    }
    JcProjectile projectile;
    projectile.id = manager.next_id++;
    projectile.spec = spec;
    projectile.position = origin;
    projectile.velocity = velocity;
    projectile.fuse_ticks_left = spec.fuse_ticks;
    projectile.spawn_tick = tick;
    manager.projectiles.push_back(std::move(projectile));
    ++manager.spawned;
    return manager.projectiles.back().id;
}

std::uint32_t jc_projectile_spawn_from_weapon(JcProjectileManager &manager,
                                              const JcWeaponRecord &weapon,
                                              const JcCombatVec3 &origin,
                                              const JcCombatVec3 &direction,
                                              JcProjectileOwner owner, std::uint64_t owner_id,
                                              std::uint32_t tick) noexcept {
    JcProjectileSpec spec = jc_projectile_spec_from_weapon(weapon);
    spec.owner = owner;
    spec.owner_id = owner_id;
    return jc_projectile_spawn(manager, spec, origin, direction, tick);
}

std::uint32_t jc_projectile_place_explosive(JcProjectileManager &manager,
                                            const JcProjectileSpec &spec,
                                            const JcCombatVec3 &position,
                                            const JcCombatVec3 &velocity,
                                            std::uint32_t tick) noexcept {
    if (manager.projectiles.size() >= kJcProjectileMaxLive || !finite_vec(position) ||
        !finite_vec(velocity) || !finite_spec(spec) ||
        spec.placement == JcExplosivePlacement::none) {
        ++manager.refused;
        return 0;
    }
    if (spec.placement == JcExplosivePlacement::timed && !manager.grenades_enabled) {
        ++manager.refused;
        return 0;
    }
    JcProjectile projectile;
    projectile.id = manager.next_id++;
    projectile.spec = spec;
    projectile.position = position;
    projectile.velocity = velocity;
    projectile.fuse_ticks_left = spec.fuse_ticks;
    projectile.spawn_tick = tick;
    manager.projectiles.push_back(std::move(projectile));
    ++manager.spawned;
    return manager.projectiles.back().id;
}

void jc_projectile_step(JcProjectileManager &manager, const JCCombatScene &scene,
                        std::vector<JcProjectileEvent> &events) noexcept {
    for (JcProjectile &projectile : manager.projectiles) {
        if (!projectile.active) {
            continue;
        }
        // Timed explosives: the fuse is the only clock; it runs while the
        // projectile flies or rests.
        if (projectile.spec.placement == JcExplosivePlacement::timed &&
            projectile.fuse_ticks_left > 0) {
            --projectile.fuse_ticks_left;
            if (projectile.fuse_ticks_left == 0) {
                JcProjectileEvent event;
                event.projectile_id = projectile.id;
                event.kind = JcProjectileEventKind::detonated;
                event.position = projectile.position;
                event.exploded = true;
                event.area_radius = projectile.spec.area_radius;
                event.base_damage = projectile.spec.damage;
                events.push_back(event);
                ++manager.explosions;
                projectile.active = false;
                continue;
            }
        }
        // Remote charges wait for the detonator; a rested timed charge only
        // runs its fuse (counted above).
        if (projectile.spec.placement == JcExplosivePlacement::remote || projectile.resting) {
            continue;
        }

        const JcCombatVec3 previous = projectile.position;
        projectile.velocity[1] += projectile.spec.gravity * kFixedDt;
        projectile.position = add(projectile.position, scale(projectile.velocity, kFixedDt));
        const float step_length = length(sub(projectile.position, previous));
        const JcCombatHit hit = jc_combat_trace(scene, previous, projectile.position);
        if (hit.hit) {
            projectile.position = hit.point;
            projectile.travel += hit.t * step_length;
            JcProjectileEvent event;
            event.projectile_id = projectile.id;
            event.kind = JcProjectileEventKind::impact;
            event.hit = hit;
            event.material = jc_material_hit_mapping(hit.kind, hit.material);
            event.position = hit.point;
            event.base_damage = projectile.spec.damage;
            ++manager.impacts;
            const bool explosive =
                projectile.spec.placement == JcExplosivePlacement::timed
                    ? false
                    : (projectile.spec.explode_on_impact || projectile.spec.area_radius > 0.0f);
            if (explosive) {
                event.exploded = true;
                event.area_radius = projectile.spec.area_radius;
                event.base_damage = projectile.spec.damage;
                ++manager.explosions;
                projectile.active = false;
            } else if (projectile.spec.placement == JcExplosivePlacement::timed) {
                // A thrown grenade comes to rest on the first surface and keeps
                // its fuse (the bounce is not decoded; native approximation).
                projectile.velocity = {};
                projectile.resting = true;
            } else {
                projectile.active = false;
            }
            events.push_back(event);
            continue;
        }
        projectile.travel += step_length;
        ++projectile.ticks;
        const bool range_spent =
            projectile.spec.max_range > 0.0f && projectile.travel >= projectile.spec.max_range;
        if (!range_spent && projectile.ticks < kJcProjectileMaxTicks) {
            continue;
        }
        JcProjectileEvent event;
        event.projectile_id = projectile.id;
        event.kind = JcProjectileEventKind::expired;
        event.position = projectile.position;
        event.base_damage = projectile.spec.damage;
        const bool explosive = projectile.spec.explode_on_impact ||
                               projectile.spec.area_radius > 0.0f ||
                               projectile.spec.placement == JcExplosivePlacement::timed;
        if (explosive) {
            event.exploded = true;
            event.area_radius = projectile.spec.area_radius;
            event.base_damage = projectile.spec.damage;
            ++manager.explosions;
        }
        events.push_back(event);
        ++manager.expired;
        projectile.active = false;
    }
    manager.projectiles.erase(
        std::remove_if(manager.projectiles.begin(), manager.projectiles.end(),
                       [](const JcProjectile &projectile) { return !projectile.active; }),
        manager.projectiles.end());
}

std::uint32_t jc_projectile_remote_trigger(JcProjectileManager &manager,
                                           std::vector<JcProjectileEvent> &events) noexcept {
    std::uint32_t detonated = 0;
    for (JcProjectile &projectile : manager.projectiles) {
        if (!projectile.active || projectile.spec.placement != JcExplosivePlacement::remote ||
            !projectile.armed) {
            continue;
        }
        JcProjectileEvent event;
        event.projectile_id = projectile.id;
        event.kind = JcProjectileEventKind::detonated;
        event.position = projectile.position;
        event.exploded = true;
        event.area_radius = projectile.spec.area_radius;
        event.base_damage = projectile.spec.damage;
        events.push_back(event);
        ++manager.explosions;
        ++detonated;
        projectile.active = false;
    }
    manager.projectiles.erase(
        std::remove_if(manager.projectiles.begin(), manager.projectiles.end(),
                       [](const JcProjectile &projectile) { return !projectile.active; }),
        manager.projectiles.end());
    return detonated;
}

bool jc_projectile_grenade_token(JcProjectileManager &manager, std::string_view token) noexcept {
    if (token == "grenade_enable") {
        manager.grenades_enabled = true;
    } else if (token == "grenade_disable") {
        manager.grenades_enabled = false;
    } else {
        return false;
    }
    ++manager.grenade_tokens;
    return true;
}

std::uint64_t jc_projectile_manager_hash(const JcProjectileManager &manager) noexcept {
    constexpr std::uint64_t kOffset = 0xcbf29ce484222325ull;
    constexpr std::uint64_t kPrime = 0x100000003b3ull;
    std::uint64_t hash = kOffset;
    const auto mix_bytes = [&hash](const void *data, std::size_t size) {
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= bytes[i];
            hash *= kPrime;
        }
    };
    const auto mix_u8 = [&mix_bytes](std::uint8_t value) {
        mix_bytes(&value, 1);
    };
    const auto mix_u32 = [&mix_bytes](std::uint32_t value) {
        mix_bytes(&value, sizeof(value));
    };
    const auto mix_u64 = [&mix_bytes](std::uint64_t value) {
        mix_bytes(&value, sizeof(value));
    };
    const auto mix_f32 = [&mix_bytes](float value) {
        mix_bytes(&value, sizeof(value));
    };
    mix_u32(manager.next_id);
    mix_u8(manager.grenades_enabled ? 1u : 0u);
    mix_u64(manager.spawned);
    mix_u64(manager.refused);
    mix_u64(manager.impacts);
    mix_u64(manager.explosions);
    mix_u64(manager.expired);
    mix_u64(manager.grenade_tokens);
    mix_u64(manager.projectiles.size());
    for (const JcProjectile &projectile : manager.projectiles) {
        mix_u32(projectile.id);
        mix_u32(static_cast<std::uint32_t>(projectile.spec.weapon_id));
        mix_u8(static_cast<std::uint8_t>(projectile.spec.kind));
        mix_u8(static_cast<std::uint8_t>(projectile.spec.placement));
        mix_u8(static_cast<std::uint8_t>(projectile.spec.owner));
        mix_u64(projectile.spec.owner_id);
        mix_f32(projectile.spec.speed);
        mix_f32(projectile.spec.gravity);
        mix_f32(projectile.spec.max_range);
        mix_f32(projectile.spec.damage);
        mix_f32(projectile.spec.area_radius);
        mix_u32(projectile.spec.fuse_ticks);
        mix_u8(projectile.spec.explode_on_impact ? 1u : 0u);
        mix_u8(static_cast<std::uint8_t>(projectile.spec.material));
        mix_u64(projectile.spec.explosion_effect.size());
        mix_bytes(projectile.spec.explosion_effect.data(), projectile.spec.explosion_effect.size());
        mix_f32(projectile.position[0]);
        mix_f32(projectile.position[1]);
        mix_f32(projectile.position[2]);
        mix_f32(projectile.velocity[0]);
        mix_f32(projectile.velocity[1]);
        mix_f32(projectile.velocity[2]);
        mix_f32(projectile.travel);
        mix_u32(projectile.ticks);
        mix_u32(projectile.fuse_ticks_left);
        mix_u8(projectile.active ? 1u : 0u);
        mix_u8(projectile.armed ? 1u : 0u);
        mix_u8(projectile.resting ? 1u : 0u);
        mix_u32(projectile.spawn_tick);
    }
    return hash;
}

std::vector<JcExplosionHit>
jc_explosion_targets(const JCCombatScene &los_scene, const JcCombatVec3 &center, float radius,
                     float base_damage, const std::vector<JcExplosionTarget> &targets,
                     JcCombatTargetKind direct_kind, std::uint64_t direct_id) noexcept {
    std::vector<JcExplosionHit> hits;
    if (!finite_vec(center) || !(radius > 0.0f) || !(base_damage > 0.0f)) {
        return hits;
    }
    for (const JcExplosionTarget &target : targets) {
        if (!finite_vec(target.point)) {
            continue;
        }
        const float dx = target.point[0] - center[0];
        const float dy = target.point[1] - center[1];
        const float dz = target.point[2] - center[2];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        const bool direct = target.kind == direct_kind && target.id == direct_id && direct_id != 0;
        if (!direct && distance >= radius) {
            continue;
        }
        const JcCombatHit los = jc_combat_trace(los_scene, center, target.point);
        const bool clear = !los.hit || los.t >= 0.999f;
        JcExplosionHit hit;
        hit.kind = target.kind;
        hit.id = target.id;
        hit.distance = distance;
        hit.line_of_sight = clear;
        hit.direct = direct;
        if (direct) {
            hit.damage = base_damage; // the projectile itself struck this victim
        } else if (clear) {
            hit.damage = jc_explosion_damage(base_damage, radius, distance);
        }
        if (hit.damage > 0.0f || !clear) {
            hits.push_back(hit); // blocked victims stay reported with damage 0
        }
    }
    return hits;
}

} // namespace just_godot
