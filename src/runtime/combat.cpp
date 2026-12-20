#include "runtime/combat.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace just_godot {
namespace {

// --- small vector helpers (file-local, deterministic float math) -------------

JcCombatVec3 add(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

JcCombatVec3 sub(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

JcCombatVec3 scale(const JcCombatVec3 &v, float s) noexcept {
    return {v[0] * s, v[1] * s, v[2] * s};
}

float dot(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

JcCombatVec3 cross(const JcCombatVec3 &a, const JcCombatVec3 &b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

float length_squared(const JcCombatVec3 &v) noexcept {
    return dot(v, v);
}

float length(const JcCombatVec3 &v) noexcept {
    return std::sqrt(length_squared(v));
}

JcCombatVec3 normalized(const JcCombatVec3 &v) noexcept {
    const float len = length(v);
    if (!(len > 0.0f)) {
        return {0.0f, 0.0f, 0.0f};
    }
    return scale(v, 1.0f / len);
}

bool finite_vec(const JcCombatVec3 &v) noexcept {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

// Row-major 3x3 local->world rotation.
JcCombatVec3 rotate(const std::array<float, 9> &m, const JcCombatVec3 &v) noexcept {
    return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
            m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
}

JcCombatVec3 rotate_transpose(const std::array<float, 9> &m, const JcCombatVec3 &v) noexcept {
    return {m[0] * v[0] + m[3] * v[1] + m[6] * v[2], m[1] * v[0] + m[4] * v[1] + m[7] * v[2],
            m[2] * v[0] + m[5] * v[1] + m[8] * v[2]};
}

// --- canonical hash helpers (FNV-1a, plan 9.3; file-local by design) ---------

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

// --- deterministic RNG (splitmix64; the state is the complete state) ---------

std::uint64_t splitmix64_next(std::uint64_t &state) noexcept {
    state += 0x9E3779B97F4A7C15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// Uniform float in [0, 1) from the top 24 bits (exactly representable).
float splitmix64_unit(std::uint64_t &state) noexcept {
    return static_cast<float>(splitmix64_next(state) >> 40) * (1.0f / 16777216.0f);
}

// --- segment/segment closest approach (Ericson, Real-Time Collision Detection)

bool closest_segment_segment(const JcCombatVec3 &p1, const JcCombatVec3 &q1, const JcCombatVec3 &p2,
                             const JcCombatVec3 &q2, float &s, float &t) noexcept {
    constexpr float kEpsilon = 1e-8f;
    const JcCombatVec3 d1 = sub(q1, p1);
    const JcCombatVec3 d2 = sub(q2, p2);
    const JcCombatVec3 r = sub(p1, p2);
    const float a = dot(d1, d1);
    const float e = dot(d2, d2);
    const float f = dot(d2, r);
    if (a <= kEpsilon && e <= kEpsilon) {
        s = 0.0f;
        t = 0.0f;
        return false; // both degenerate: caller falls back to a point test
    }
    if (a <= kEpsilon) {
        s = 0.0f;
        t = std::clamp(f / e, 0.0f, 1.0f);
        return false;
    }
    const float c = dot(d1, r);
    if (e <= kEpsilon) {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
        return false;
    }
    const float b = dot(d1, d2);
    const float denom = a * e - b * b;
    if (denom > kEpsilon) {
        s = std::clamp((b * f - c * e) / denom, 0.0f, 1.0f);
    } else {
        s = 0.0f; // parallel: pick the deterministic endpoint
    }
    t = (b * s + f) / e;
    if (t < 0.0f) {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
    } else if (t > 1.0f) {
        t = 1.0f;
        s = std::clamp((b - c) / a, 0.0f, 1.0f);
    }
    return true;
}

// --- fixed-tick helpers -----------------------------------------------------

constexpr std::uint32_t kTicksPerSecond = kJCGameTicksPerSecond;

// Authored seconds -> fixed ticks, rounded (the authored rates are decimal
// seconds; rounding keeps 0.15 s exactly 18 ticks). Minimum one tick.
std::uint32_t ticks_at_least_one(float seconds) noexcept {
    if (!std::isfinite(seconds) || seconds <= 0.0f) {
        return 1;
    }
    const long ticks = std::lround(seconds * static_cast<float>(kTicksPerSecond));
    return static_cast<std::uint32_t>(std::max(1L, ticks));
}

// Authored seconds -> fixed ticks, rounding, zero stays zero (a reload with no
// authored time is instant).
std::uint32_t ticks_allow_zero(float seconds) noexcept {
    if (!std::isfinite(seconds) || seconds <= 0.0f) {
        return 0;
    }
    const long ticks = std::lround(seconds * static_cast<float>(kTicksPerSecond));
    return static_cast<std::uint32_t>(std::max(0L, ticks));
}

int hit_kind_rank(JcCombatHitKind kind) noexcept {
    return static_cast<int>(kind);
}

void consider_hit(JcCombatHit &best, const JcSegmentHit &candidate, JcCombatHitKind kind,
                  std::uint64_t id,
                  JcSurfaceMaterial material = JcSurfaceMaterial::unknown) noexcept {
    if (!candidate.hit) {
        return;
    }
    const float t = std::clamp(candidate.t, 0.0f, 1.0f);
    if (!best.hit || t < best.t ||
        (t == best.t && (hit_kind_rank(kind) < hit_kind_rank(best.kind) ||
                         (hit_kind_rank(kind) == hit_kind_rank(best.kind) && id < best.id)))) {
        best.hit = true;
        best.kind = kind;
        best.id = id;
        best.t = t;
        best.point = candidate.point;
        best.normal = candidate.normal;
        best.material = material;
    }
}

// One weapon shot direction with the native spread cone.
JcCombatVec3 spread_direction(const JcCombatVec3 &forward, float spread,
                              std::uint64_t &rng) noexcept {
    if (!(spread > 0.0f)) {
        return forward;
    }
    const float u1 = splitmix64_unit(rng);
    const float u2 = splitmix64_unit(rng);
    const float angle = spread * std::sqrt(u1);
    const float phi = 6.28318530718f * u2;
    JcCombatVec3 right = normalized(cross(JcCombatVec3{0.0f, 1.0f, 0.0f}, forward));
    if (length_squared(right) <= 0.0f) {
        right = JcCombatVec3{1.0f, 0.0f, 0.0f};
    }
    const JcCombatVec3 up = cross(forward, right);
    const float tangent = std::tan(angle);
    const JcCombatVec3 offset =
        add(scale(right, tangent * std::cos(phi)), scale(up, tangent * std::sin(phi)));
    return normalized(add(forward, offset));
}

// Starts the decoded reload pause on the selected row (no-op for rows without
// a magazine: they never reload). Returns true when the reload began or the
// magazine refilled instantly (reload time 0).
bool start_reload(JcPlayerCombat &combat, const JcWeaponRecord &weapon) noexcept {
    if (combat.reloading || weapon.magazine <= 0) {
        return false;
    }
    if (jc_combat_ammo(combat) >= weapon.magazine) {
        return false; // full magazine
    }
    combat.reloading = true;
    combat.reload_ticks = ticks_allow_zero(weapon.reload_time);
    if (combat.reload_ticks == 0) {
        // Instant refill in the same tick: no pause to carry.
        combat.slot_ammo[combat.selected] = weapon.magazine;
        combat.reloading = false;
    }
    return true;
}

} // namespace

// --- names -------------------------------------------------------------------

const char *jc_combat_hit_kind_name(JcCombatHitKind kind) noexcept {
    switch (kind) {
    case JcCombatHitKind::terrain:
        return "terrain";
    case JcCombatHitKind::static_body:
        return "static_body";
    case JcCombatHitKind::agent:
        return "agent";
    case JcCombatHitKind::vehicle:
        return "vehicle";
    case JcCombatHitKind::object:
        return "object";
    }
    return "unknown";
}

const char *jc_combat_target_kind_name(JcCombatTargetKind kind) noexcept {
    switch (kind) {
    case JcCombatTargetKind::agent:
        return "agent";
    case JcCombatTargetKind::vehicle:
        return "vehicle";
    case JcCombatTargetKind::object:
        return "object";
    }
    return "unknown";
}

const char *jc_surface_material_name(JcSurfaceMaterial material) noexcept {
    switch (material) {
    case JcSurfaceMaterial::rock:
        return "rock";
    case JcSurfaceMaterial::sand:
        return "sand";
    case JcSurfaceMaterial::water:
        return "water";
    case JcSurfaceMaterial::metal:
        return "metal";
    case JcSurfaceMaterial::wood:
        return "wood";
    case JcSurfaceMaterial::flesh:
        return "flesh";
    case JcSurfaceMaterial::concrete:
        return "concrete";
    case JcSurfaceMaterial::unknown:
        break;
    }
    return "unknown";
}

JcSurfaceMaterial jc_surface_material_from_token(std::string_view token) noexcept {
    // Case-insensitive exact match on the documented tokens (section 5.7).
    const auto equals = [token](std::string_view name) {
        if (token.size() != name.size()) {
            return false;
        }
        for (std::size_t i = 0; i < token.size(); ++i) {
            char left = token[i];
            if (left >= 'A' && left <= 'Z') {
                left = static_cast<char>(left - 'A' + 'a');
            }
            if (left != name[i]) {
                return false;
            }
        }
        return true;
    };
    if (equals("rock")) {
        return JcSurfaceMaterial::rock;
    }
    if (equals("sand")) {
        return JcSurfaceMaterial::sand;
    }
    if (equals("water")) {
        return JcSurfaceMaterial::water;
    }
    if (equals("metal")) {
        return JcSurfaceMaterial::metal;
    }
    if (equals("wood")) {
        return JcSurfaceMaterial::wood;
    }
    if (equals("flesh")) {
        return JcSurfaceMaterial::flesh;
    }
    if (equals("concrete")) {
        return JcSurfaceMaterial::concrete;
    }
    return JcSurfaceMaterial::unknown;
}

const char *jc_weapon_delivery_name(JcWeaponDelivery delivery) noexcept {
    switch (delivery) {
    case JcWeaponDelivery::hitscan:
        return "hitscan";
    case JcWeaponDelivery::pellets:
        return "pellets";
    case JcWeaponDelivery::projectile:
        return "projectile";
    case JcWeaponDelivery::explosive:
        return "explosive";
    case JcWeaponDelivery::utility:
        return "utility";
    }
    return "unknown";
}

// --- primitives ---------------------------------------------------------------

JcSegmentHit jc_segment_capsule(const JcCombatVec3 &from, const JcCombatVec3 &to,
                                const JcCombatVec3 &base, float radius, float height) noexcept {
    JcSegmentHit out;
    if (!finite_vec(from) || !finite_vec(to) || !finite_vec(base) || !std::isfinite(radius) ||
        !std::isfinite(height) || radius <= 0.0f || height <= 0.0f) {
        return out;
    }
    const JcCombatVec3 ray = sub(to, from);
    if (length_squared(ray) <= 1e-20f) {
        return out;
    }
    const JcCombatVec3 axis_a = add(base, JcCombatVec3{0.0f, radius, 0.0f});
    const JcCombatVec3 axis_b =
        add(base, JcCombatVec3{0.0f, std::max(radius, height - radius), 0.0f});
    float s = 0.0f;
    float t = 0.0f;
    if (closest_segment_segment(from, to, axis_a, axis_b, s, t)) {
        const JcCombatVec3 ray_point = add(from, scale(ray, s));
        const JcCombatVec3 axis_point = add(axis_a, scale(sub(axis_b, axis_a), t));
        if (length(sub(ray_point, axis_point)) > radius) {
            return out;
        }
        out.hit = true;
        out.t = s;
    } else {
        // Degenerate capsule axis (a sphere): nearest ray point to the centre.
        const float denom = length_squared(ray);
        const float closest = std::clamp(dot(sub(base, from), ray) / denom, 0.0f, 1.0f);
        const JcCombatVec3 ray_point = add(from, scale(ray, closest));
        if (length(sub(ray_point, base)) > radius) {
            return out;
        }
        out.hit = true;
        out.t = closest;
    }
    // First-surface entry refinement along the axis cylinder and both caps,
    // so ordering agent vs world hits is stable (same approach as the
    // reference native model).
    const JcCombatVec3 axis = sub(axis_b, axis_a);
    const float axis_len2 = length_squared(axis);
    const JcCombatVec3 dir = normalized(ray);
    if (axis_len2 > 1e-20f) {
        const JcCombatVec3 delta = sub(from, axis_a);
        const float dir_dot_axis = dot(dir, axis);
        const JcCombatVec3 perpendicular_dir = sub(dir, scale(axis, dir_dot_axis / axis_len2));
        const JcCombatVec3 perpendicular_delta =
            sub(delta, scale(axis, dot(delta, axis) / axis_len2));
        const float a = dot(perpendicular_dir, perpendicular_dir);
        const float b = 2.0f * dot(perpendicular_dir, perpendicular_delta);
        const float c = dot(perpendicular_delta, perpendicular_delta) - radius * radius;
        float entry = std::numeric_limits<float>::infinity();
        if (a > 1e-20f) {
            const float disc = b * b - 4.0f * a * c;
            if (disc >= 0.0f) {
                const float root = std::sqrt(disc);
                const float t0 = (-b - root) / (2.0f * a);
                const float t1 = (-b + root) / (2.0f * a);
                for (const float candidate : {t0, t1}) {
                    if (candidate < 0.0f) {
                        continue;
                    }
                    const JcCombatVec3 point = add(from, scale(dir, candidate));
                    const float along = dot(sub(point, axis_a), axis) / axis_len2;
                    if (along >= 0.0f && along <= 1.0f) {
                        entry = candidate;
                        break;
                    }
                }
            }
        }
        for (const JcCombatVec3 &centre : {axis_a, axis_b}) {
            const JcCombatVec3 oc = sub(from, centre);
            const float sb = 2.0f * dot(dir, oc);
            const float sc = dot(oc, oc) - radius * radius;
            const float disc = sb * sb - 4.0f * sc;
            if (disc < 0.0f) {
                continue;
            }
            const float root = std::sqrt(disc);
            const float t0 = (-sb - root) * 0.5f;
            if (t0 >= 0.0f && t0 < entry) {
                entry = t0;
            }
        }
        if (std::isfinite(entry)) {
            out.t = entry / length(ray);
        }
    }
    out.t = std::clamp(out.t, 0.0f, 1.0f);
    out.point = add(from, scale(ray, out.t));
    const JcCombatVec3 axis_point =
        axis_len2 > 1e-20f
            ? add(axis_a, scale(axis, std::clamp(dot(sub(out.point, axis_a), axis) / axis_len2,
                                                 0.0f, 1.0f)))
            : base;
    out.normal = normalized(sub(out.point, axis_point));
    return out;
}

JcSegmentHit jc_segment_box(const JcCombatVec3 &from, const JcCombatVec3 &to,
                            const JcCombatVec3 &center, const JcCombatVec3 &half_extents,
                            const std::array<float, 9> &rotation) noexcept {
    JcSegmentHit out;
    if (!finite_vec(from) || !finite_vec(to) || !finite_vec(center) || !finite_vec(half_extents)) {
        return out;
    }
    for (const float extent : half_extents) {
        if (!(extent > 0.0f)) {
            return out;
        }
    }
    for (const float value : rotation) {
        if (!std::isfinite(value)) {
            return out;
        }
    }
    // Local space: origin offset and direction rotated by R^T.
    const JcCombatVec3 local_from = rotate_transpose(rotation, sub(from, center));
    const JcCombatVec3 local_delta = rotate_transpose(rotation, sub(to, from));
    if (length_squared(local_delta) <= 1e-20f) {
        return out;
    }
    float t_min = 0.0f;
    float t_max = 1.0f;
    int hit_axis = -1;
    float hit_sign = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        const float origin = local_from[static_cast<std::size_t>(axis)];
        const float delta = local_delta[static_cast<std::size_t>(axis)];
        const float extent = half_extents[static_cast<std::size_t>(axis)];
        if (std::abs(delta) < 1e-20f) {
            if (origin < -extent || origin > extent) {
                return out;
            }
            continue;
        }
        const float inv = 1.0f / delta;
        float t0 = (-extent - origin) * inv;
        float t1 = (extent - origin) * inv;
        float sign = -1.0f;
        if (t0 > t1) {
            std::swap(t0, t1);
            sign = 1.0f;
        }
        if (t0 > t_min) {
            t_min = t0;
            hit_axis = axis;
            hit_sign = sign;
        }
        t_max = std::min(t_max, t1);
        if (t_min > t_max) {
            return out;
        }
    }
    out.hit = true;
    out.t = std::clamp(t_min, 0.0f, 1.0f);
    out.point = add(from, scale(sub(to, from), out.t));
    if (hit_axis >= 0) {
        JcCombatVec3 local_normal{0.0f, 0.0f, 0.0f};
        local_normal[static_cast<std::size_t>(hit_axis)] = hit_sign;
        out.normal = rotate(rotation, local_normal);
    } else {
        // Started inside: face the ray.
        out.normal = scale(normalized(sub(from, to)), 1.0f);
    }
    return out;
}

JcSegmentHit jc_segment_terrain(const JcCombatVec3 &from, const JcCombatVec3 &to,
                                const TerrainHeightfield &field, TerrainSourceSlot slot) noexcept {
    JcSegmentHit out;
    if (!finite_vec(from) || !finite_vec(to)) {
        return out;
    }
    const JcCombatVec3 delta = sub(to, from);
    const float segment_length = length(delta);
    if (!(segment_length > 1e-4f)) {
        return out;
    }
    const int steps =
        std::clamp(static_cast<int>(std::ceil(segment_length / kJcCombatTerrainMarchMeters)),
                   kJcCombatTerrainMinSteps, kJcCombatTerrainMaxSteps);
    auto ground_at = [&](const JcCombatVec3 &point, float &ground) noexcept {
        auto sampled = jc_terrain_sample_bilinear(field, point[0], point[2], slot);
        if (!sampled.has_value()) {
            return false;
        }
        ground = sampled.value();
        return true;
    };
    float previous_t = 0.0f;
    bool previous_below = false;
    for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const JcCombatVec3 point = add(from, scale(delta, t));
        float ground = 0.0f;
        if (!ground_at(point, ground)) {
            previous_t = t;
            previous_below = false;
            continue;
        }
        const bool below = point[1] <= ground;
        if (below) {
            float low = previous_t;
            float high = t;
            if (i == 0) {
                low = 0.0f;
                high = 0.0f;
            } else if (!previous_below) {
                for (int k = 0; k < kJcCombatTerrainBisectionSteps; ++k) {
                    const float mid = (low + high) * 0.5f;
                    const JcCombatVec3 m = add(from, scale(delta, mid));
                    float g = 0.0f;
                    // An unsampleable midpoint cannot confirm the crossing:
                    // keep it above (native rule, documented).
                    if (!ground_at(m, g) || m[1] <= g) {
                        high = mid;
                    } else {
                        low = mid;
                    }
                }
            }
            out.hit = true;
            out.t = std::clamp(high, 0.0f, 1.0f);
            out.point = add(from, scale(delta, out.t));
            // Finite-difference surface normal; unsampleable neighbours fall
            // back to straight up.
            float gx0 = 0.0f;
            float gx1 = 0.0f;
            float gz0 = 0.0f;
            float gz1 = 0.0f;
            const bool have_x0 = ground_at({out.point[0] - 1.0f, out.point[1], out.point[2]}, gx0);
            const bool have_x1 = ground_at({out.point[0] + 1.0f, out.point[1], out.point[2]}, gx1);
            const bool have_z0 = ground_at({out.point[0], out.point[1], out.point[2] - 1.0f}, gz0);
            const bool have_z1 = ground_at({out.point[0], out.point[1], out.point[2] + 1.0f}, gz1);
            const float dx = (have_x0 && have_x1) ? (gx1 - gx0) * 0.5f : 0.0f;
            const float dz = (have_z0 && have_z1) ? (gz1 - gz0) * 0.5f : 0.0f;
            out.normal = normalized(JcCombatVec3{-dx, 1.0f, -dz});
            return out;
        }
        previous_t = t;
        previous_below = below;
    }
    return out;
}

JcCombatHit jc_combat_trace(const JCCombatScene &scene, const JcCombatVec3 &from,
                            const JcCombatVec3 &to) noexcept {
    JcCombatHit best;
    if (!finite_vec(from) || !finite_vec(to)) {
        return best;
    }
    if (scene.terrain != nullptr) {
        consider_hit(best, jc_segment_terrain(from, to, *scene.terrain, scene.terrain_slot),
                     JcCombatHitKind::terrain, 0, scene.terrain_material);
    }
    for (const JcCombatStatic &body : scene.statics) {
        consider_hit(best, jc_segment_box(from, to, body.center, body.half_extents, body.rotation),
                     JcCombatHitKind::static_body, body.id, body.material);
    }
    for (const JcCombatTarget &target : scene.targets) {
        if (!target.enabled || !target.alive) {
            continue;
        }
        JcCombatHitKind kind = JcCombatHitKind::agent;
        switch (target.kind) {
        case JcCombatTargetKind::agent:
            kind = JcCombatHitKind::agent;
            break;
        case JcCombatTargetKind::vehicle:
            kind = JcCombatHitKind::vehicle;
            break;
        case JcCombatTargetKind::object:
            kind = JcCombatHitKind::object;
            break;
        }
        const bool box = target.kind != JcCombatTargetKind::agent;
        if (box) {
            consider_hit(
                best,
                jc_segment_box(from, to, target.position, target.half_extents, target.rotation),
                kind, target.id, target.material);
        } else {
            consider_hit(
                best, jc_segment_capsule(from, to, target.position, target.radius, target.height),
                kind, target.id, target.material);
        }
    }
    return best;
}

JcProjectileTrace jc_projectile_trace(const JCCombatScene &scene, const JcCombatVec3 &from,
                                      const JcCombatVec3 &direction, float speed, float max_range,
                                      float gravity) noexcept {
    JcProjectileTrace out;
    out.end = from;
    if (!finite_vec(from) || !finite_vec(direction) || !std::isfinite(speed) ||
        !std::isfinite(max_range) || !std::isfinite(gravity) || speed <= 0.0f ||
        max_range <= 0.0f) {
        return out;
    }
    JcCombatVec3 position = from;
    JcCombatVec3 velocity = scale(direction, speed);
    const float dt = static_cast<float>(kJCCapsuleFixedDt);
    while (out.travel < max_range && out.ticks < kJcCombatMaxProjectileTicks) {
        velocity[1] += gravity * dt;
        const JcCombatVec3 next = add(position, scale(velocity, dt));
        const JcCombatHit hit = jc_combat_trace(scene, position, next);
        const float step_length = length(sub(next, position));
        ++out.ticks;
        if (hit.hit) {
            out.hit = true;
            out.hit_info = hit;
            out.end = hit.point;
            out.travel += hit.t * step_length;
            return out;
        }
        out.travel += step_length;
        position = next;
        out.end = position;
    }
    return out;
}

// --- delivery -------------------------------------------------------------------

JcWeaponDelivery jc_weapon_delivery(const JcWeaponRecord &weapon) noexcept {
    // Native interpretation of the decoded bullettype/pellet columns (the
    // reference viewer's classification, not a shipped table).
    const int bullet = weapon.bullet_type;
    if (bullet == 11 || bullet == 12 || bullet == 13) {
        return JcWeaponDelivery::explosive;
    }
    if (bullet == 10) {
        return JcWeaponDelivery::utility;
    }
    if (bullet == 6 || bullet == 7) {
        return JcWeaponDelivery::projectile;
    }
    if (weapon.pellets > 1) {
        return JcWeaponDelivery::pellets;
    }
    return JcWeaponDelivery::hitscan;
}

bool jc_weapon_has_damage_trace(const JcWeaponRecord &weapon) noexcept {
    const JcWeaponDelivery delivery = jc_weapon_delivery(weapon);
    return delivery == JcWeaponDelivery::hitscan || delivery == JcWeaponDelivery::pellets ||
           delivery == JcWeaponDelivery::projectile;
}

bool jc_weapon_fireable(const JcWeaponRecord &weapon) noexcept {
    return jc_weapon_delivery(weapon) != JcWeaponDelivery::explosive;
}

std::string_view jc_weapon_fire_sound_name(int sound_fire_id) noexcept {
    // Decoded `soundfireid` -> shipped one-shot family (native mapping ported
    // from the reference; the families are corroborated by the weapon type and
    // the shipped bank names). Empty = no evidenced family, never a guess.
    switch (sound_fire_id) {
    case 0:
        return "WP_P_F";
    case 1:
        return "WP_PS_F";
    case 2:
        return "WP_R_F";
    case 4:
        return "WP_SM1_F_T";
    case 5:
        return "WP_SM2_F_T";
    case 7:
        return "WP_SG_F";
    case 9:
        return "WP_LG_F";
    case 11:
        return "WP_MG_F_T";
    case 12:
        return "WP_LR_F";
    case 13:
        return "WP_MG_F_L";
    case 14:
        return "WP_ML_F";
    case 15:
        return "WP_B_F";
    case 16:
        return "WP_T_F";
    case 17:
        return "WP_PS_F";
    case 18:
        return "WP_SMS_F_T";
    default:
        return {};
    }
}

// --- state -------------------------------------------------------------------

const JcWeaponRecord *jc_combat_weapon(const JcPlayerCombat &combat) noexcept {
    if (combat.weapons == nullptr || combat.selected >= combat.loadout.size()) {
        return nullptr;
    }
    return combat.weapons->by_id(combat.loadout[combat.selected]);
}

int jc_combat_ammo(const JcPlayerCombat &combat) noexcept {
    if (combat.selected >= combat.slot_ammo.size()) {
        return 0;
    }
    return combat.slot_ammo[combat.selected];
}

bool jc_combat_configure(JcPlayerCombat &combat, const JcWeaponTable *table,
                         const std::vector<int> &weapon_ids) noexcept {
    if (table == nullptr) {
        return false;
    }
    // Validate first: a rejected configure must not mutate the state.
    for (const int id : weapon_ids) {
        if (table->by_id(id) == nullptr) {
            return false;
        }
    }
    combat.weapons = table;
    combat.loadout = weapon_ids;
    combat.slot_ammo.assign(weapon_ids.size(), 0);
    for (std::size_t slot = 0; slot < weapon_ids.size(); ++slot) {
        const JcWeaponRecord *row = table->by_id(weapon_ids[slot]);
        combat.slot_ammo[slot] = row != nullptr && row->magazine > 0 ? row->magazine : 0;
    }
    combat.selected = 0;
    combat.cooldown_ticks = 0;
    combat.reload_ticks = 0;
    combat.reloading = false;
    combat.aiming = false;
    combat.yaw = 0.0f;
    combat.pitch = 0.0f;
    combat.last_actions = 0;
    combat.rng_state = 0x9E3779B97F4A7C15ull;
    combat.shots = 0;
    combat.shot_sequence = 0;
    combat.shot_pending = false;
    combat.melee_swings = 0;
    combat.melee_cooldown = 0;
    combat.melee_pending = false;
    combat.last_muzzle_effect.clear();
    combat.last_fire_sound_id = -1;
    combat.last_hit_kind = -1;
    combat.last_hit_id = 0;
    combat.last_hit_distance = 0.0f;
    combat.last_damage = 0.0f;
    return true;
}

JcCombatVec3 jc_combat_forward(const JcPlayerCombat &combat) noexcept {
    const float cos_pitch = std::cos(combat.pitch);
    return {std::sin(combat.yaw) * cos_pitch, std::sin(combat.pitch),
            std::cos(combat.yaw) * cos_pitch};
}

JcCombatVec3 jc_combat_eye(const JCPlayerState &player) noexcept {
    return {player.position[0], player.position[1] + kJcCombatEyeOffset, player.position[2]};
}

float jc_combat_zoom_fov(const JcPlayerCombat &combat) noexcept {
    if (!combat.aiming) {
        return 0.0f;
    }
    const JcWeaponRecord *weapon = jc_combat_weapon(combat);
    if (weapon == nullptr || !weapon->scoped) {
        return 0.0f;
    }
    // Native application: prefer the wide end of the authored scope range.
    // Blending it into the camera is original-code owned (scope_fov native).
    if (weapon->scope_max_fov > 0.0f) {
        return weapon->scope_max_fov;
    }
    return weapon->scope_min_fov > 0.0f ? weapon->scope_min_fov : 0.0f;
}

JcCombatTick jc_combat_step(JcPlayerCombat &combat, const JCInputFrame &frame) noexcept {
    JcCombatTick tick;
    const std::uint32_t actions = frame.actions;
    const std::uint32_t previous = combat.last_actions;

    // Look: quantized axes -> native sensitivity, pitch clamped short of
    // vertical so the aim basis stays stable.
    combat.yaw += static_cast<float>(frame.look_yaw) * kJcCombatLookSensitivity;
    combat.pitch += static_cast<float>(frame.look_pitch) * kJcCombatLookSensitivity;
    combat.pitch = std::clamp(combat.pitch, -kJcCombatMaxPitch, kJcCombatMaxPitch);
    // Keep yaw bounded without changing the direction (float precision).
    // Add/subtract one full turn at most (the per-tick delta is far below
    // 2 pi), avoiding a libm remainder call.
    constexpr float kTwoPi = 6.28318530717958647692f;
    if (combat.yaw > kTwoPi) {
        combat.yaw -= kTwoPi;
    } else if (combat.yaw < -kTwoPi) {
        combat.yaw += kTwoPi;
    }

    // Aim: held. Edges are reported for the animation/presentation layer.
    const bool aim_held = (actions & kJCInputActionAim) != 0;
    if (aim_held && !combat.aiming) {
        tick.aim_started = true;
    } else if (!aim_held && combat.aiming) {
        tick.aim_stopped = true;
    }
    combat.aiming = aim_held;

    // Melee: rising edge, native swing interval.
    if ((actions & kJCInputActionMelee) != 0 && (previous & kJCInputActionMelee) == 0 &&
        combat.melee_cooldown == 0) {
        tick.melee = true;
        ++combat.melee_swings;
        combat.melee_pending = true;
        combat.melee_cooldown = ticks_at_least_one(kJcCombatMeleeInterval);
    }
    if (combat.melee_cooldown > 0) {
        --combat.melee_cooldown;
    }

    // Weapon switch: rising edge cycles the loadout; the fresh weapon is
    // ready (native rule: reload and cooldown are cancelled, per-slot ammo
    // persists).
    if ((actions & kJCInputActionSwitchWeapon) != 0 &&
        (previous & kJCInputActionSwitchWeapon) == 0 && combat.loadout.size() > 1) {
        combat.selected = (combat.selected + 1) % combat.loadout.size();
        combat.reloading = false;
        combat.reload_ticks = 0;
        combat.cooldown_ticks = 0;
        tick.switched = true;
    }

    const JcWeaponRecord *weapon = jc_combat_weapon(combat);
    tick.weapon_id = weapon != nullptr ? weapon->id : -1;

    // Cooldown: one shot every ceil(firerate) ticks.
    if (combat.cooldown_ticks > 0) {
        --combat.cooldown_ticks;
    }

    // Reload request: rising edge, or firing an empty magazine.
    const bool reload_edge =
        (actions & kJCInputActionReload) != 0 && (previous & kJCInputActionReload) == 0;
    const bool attack_held = (actions & kJCInputActionAttack) != 0;
    const bool attack_edge = attack_held && (previous & kJCInputActionAttack) == 0;
    if (weapon != nullptr && weapon->magazine > 0 && !combat.reloading) {
        if (reload_edge) {
            tick.reload_started = start_reload(combat, *weapon);
        } else if (attack_edge && jc_combat_ammo(combat) <= 0) {
            tick.reload_started = start_reload(combat, *weapon);
        }
    }

    // Fire: the trigger rules (automatic while held, click-fire on the edge),
    // a ready cooldown, no reload pause and rounds (or an unlimited row).
    if (weapon != nullptr && jc_weapon_fireable(*weapon) && !combat.reloading &&
        combat.cooldown_ticks == 0 && attack_held && (!weapon->click_fire || attack_edge)) {
        const bool unlimited = weapon->magazine <= 0 || weapon->unlimited_ammo;
        if (unlimited || jc_combat_ammo(combat) > 0) {
            if (!unlimited) {
                --combat.slot_ammo[combat.selected];
            }
            combat.cooldown_ticks = ticks_at_least_one(weapon->fire_interval);
            ++combat.shots;
            ++combat.shot_sequence;
            combat.shot_pending = true;
            combat.last_muzzle_effect = weapon->fire_effect_1;
            combat.last_fire_sound_id = weapon->sound_fire_id;
            tick.fired = true;
        }
    }

    // W6.5 explosive placement: explosive-delivery rows never resolve a damage
    // trace (jc_weapon_fireable is false for them); the same trigger rules
    // consume a round and report one placement instead. The session spawns the
    // explosive entity (timed/triggered/remote) from this tick.
    if (weapon != nullptr && jc_weapon_delivery(*weapon) == JcWeaponDelivery::explosive &&
        !combat.reloading && combat.cooldown_ticks == 0 && attack_held &&
        (!weapon->click_fire || attack_edge)) {
        const bool unlimited = weapon->magazine <= 0 || weapon->unlimited_ammo;
        if (unlimited || jc_combat_ammo(combat) > 0) {
            if (!unlimited) {
                --combat.slot_ammo[combat.selected];
            }
            combat.cooldown_ticks = ticks_at_least_one(weapon->fire_interval);
            ++combat.shots;
            ++combat.shot_sequence;
            combat.last_muzzle_effect = weapon->fire_effect_1;
            combat.last_fire_sound_id = weapon->sound_fire_id;
            tick.placed_explosive = true;
        }
    }

    // Reload pause: counts down AFTER the fire attempt, so the tick that
    // completes the reload does not also fire (the trigger is held but the
    // pause is still active during the attempt) and the refilled magazine is
    // ready on the next tick.
    if (combat.reloading) {
        if (combat.reload_ticks > 0) {
            --combat.reload_ticks;
        }
        if (combat.reload_ticks == 0) {
            combat.reloading = false;
            if (weapon != nullptr && weapon->magazine > 0) {
                combat.slot_ammo[combat.selected] = weapon->magazine;
            }
            tick.reload_finished = true;
        }
    }

    combat.last_actions = actions;
    tick.ammo = jc_combat_ammo(combat);
    return tick;
}

// --- shot resolution ---------------------------------------------------------

JcShotResult jc_combat_fire_from(JcPlayerCombat &combat, const JCCombatScene &scene,
                                 const JcCombatVec3 &origin) noexcept {
    JcShotResult result;
    const JcWeaponRecord *weapon = jc_combat_weapon(combat);
    if (weapon == nullptr || !combat.shot_pending) {
        return result; // nothing was fired by the tick
    }
    combat.shot_pending = false;
    result.fired = true;
    result.weapon_id = weapon->id;
    const JcCombatVec3 eye = origin;
    const JcCombatVec3 forward = jc_combat_forward(combat);
    const float range = weapon->range > 0.0f ? weapon->range : kJcCombatFallbackRange;
    const JcWeaponDelivery delivery = jc_weapon_delivery(*weapon);

    if (delivery == JcWeaponDelivery::projectile) {
        // Native simple step (W6.2): ammo_velocity is decoded; gravity/drag
        // are not authored for projectiles (see jc_projectile_trace).
        const float speed = weapon->ammo_velocity > 0.0f ? weapon->ammo_velocity : 100.0f;
        const JcProjectileTrace path = jc_projectile_trace(scene, eye, forward, speed, range);
        result.pellets = 1;
        result.area_radius = weapon->area_radius;
        result.impact = path.end;
        if (path.hit) {
            result.pellet_hits[0].hit = path.hit_info;
            result.pellet_hits[0].damage = weapon->damage_player;
            result.hits = 1;
            result.damage = weapon->damage_player;
            result.nearest = path.hit_info;
            combat.last_hit_kind = static_cast<int>(path.hit_info.kind);
            combat.last_hit_id = path.hit_info.id;
            combat.last_hit_distance = path.travel;
            combat.last_damage = weapon->damage_player;
        }
        return result;
    }

    if (!jc_weapon_has_damage_trace(*weapon)) {
        // Utility row: the trigger consumed ammo/cooldown but traces nothing.
        result.pellets = 0;
        return result;
    }

    const int pellets = std::clamp(weapon->pellets, 1, static_cast<int>(kJcCombatMaxPellets));
    result.pellets = pellets;
    const float spread =
        (1.0f - std::clamp(weapon->accuracy_player, 0.0f, 1.0f)) * kJcCombatMaxSpreadRadians;
    for (int pellet = 0; pellet < pellets; ++pellet) {
        const JcCombatVec3 direction = spread_direction(forward, spread, combat.rng_state);
        const JcCombatVec3 end = add(eye, scale(direction, range));
        const JcCombatHit hit = jc_combat_trace(scene, eye, end);
        JcShotPellet &out = result.pellet_hits[static_cast<std::size_t>(pellet)];
        out.hit = hit;
        if (hit.hit) {
            out.damage = weapon->damage_player;
            result.damage += weapon->damage_player;
            ++result.hits;
            if (!result.nearest.hit || hit.t < result.nearest.t) {
                result.nearest = hit;
            }
        }
    }
    if (result.nearest.hit) {
        combat.last_hit_kind = static_cast<int>(result.nearest.kind);
        combat.last_hit_id = result.nearest.id;
        combat.last_hit_distance = result.nearest.t * range;
        combat.last_damage = result.damage;
    }
    return result;
}

JcShotResult jc_combat_fire(JcPlayerCombat &combat, const JCCombatScene &scene,
                            const JCPlayerState &player) noexcept {
    return jc_combat_fire_from(combat, scene, jc_combat_eye(player));
}

void jc_combat_discard_shot(JcPlayerCombat &combat) noexcept {
    combat.shot_pending = false;
}

JcCombatHit jc_combat_melee(JcPlayerCombat &combat, const JCCombatScene &scene,
                            const JCPlayerState &player) noexcept {
    if (!combat.melee_pending) {
        return JcCombatHit{};
    }
    combat.melee_pending = false;
    const JcCombatVec3 eye = jc_combat_eye(player);
    const JcCombatVec3 forward = jc_combat_forward(combat);
    const JcCombatHit hit =
        jc_combat_trace(scene, eye, add(eye, scale(forward, kJcCombatMeleeRange)));
    if (hit.hit) {
        combat.last_hit_kind = static_cast<int>(hit.kind);
        combat.last_hit_id = hit.id;
        combat.last_hit_distance = hit.t * kJcCombatMeleeRange;
        combat.last_damage = kJcCombatMeleeDamage;
    }
    return hit;
}

float jc_combat_melee_damage() noexcept {
    return kJcCombatMeleeDamage;
}

std::uint64_t jc_combat_state_hash(const JcPlayerCombat &combat) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, combat.loadout.size());
    for (const int id : combat.loadout) {
        mix_u32(hash, static_cast<std::uint32_t>(id));
    }
    mix_u64(hash, combat.selected);
    mix_u64(hash, combat.slot_ammo.size());
    for (const int ammo : combat.slot_ammo) {
        mix_u32(hash, static_cast<std::uint32_t>(ammo));
    }
    mix_u32(hash, combat.cooldown_ticks);
    mix_u32(hash, combat.reload_ticks);
    mix_bool(hash, combat.reloading);
    mix_bool(hash, combat.aiming);
    mix_f32(hash, combat.yaw);
    mix_f32(hash, combat.pitch);
    mix_u32(hash, combat.last_actions);
    mix_u64(hash, combat.rng_state);
    mix_u64(hash, combat.shots);
    mix_u64(hash, combat.shot_sequence);
    mix_bool(hash, combat.shot_pending);
    mix_u64(hash, combat.melee_swings);
    mix_u32(hash, combat.melee_cooldown);
    mix_bool(hash, combat.melee_pending);
    mix_text(hash, combat.last_muzzle_effect);
    mix_u32(hash, static_cast<std::uint32_t>(combat.last_fire_sound_id));
    mix_u32(hash, static_cast<std::uint32_t>(combat.last_hit_kind));
    mix_u64(hash, combat.last_hit_id);
    mix_f32(hash, combat.last_hit_distance);
    mix_f32(hash, combat.last_damage);
    return hash;
}

} // namespace just_godot
