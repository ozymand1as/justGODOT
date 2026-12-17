#include "physics/capsule_controller.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

namespace just_godot {
namespace {

// Builds a capsule-controller error with the stable source label.
JCError capsule_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "capsule";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- Small fixed-order float helpers (deterministic; no hidden state) --------

using Vec3 = std::array<float, 3>;

Vec3 v_add(const Vec3 &a, const Vec3 &b) {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

Vec3 v_sub(const Vec3 &a, const Vec3 &b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

Vec3 v_scale(const Vec3 &a, float s) {
    return {a[0] * s, a[1] * s, a[2] * s};
}

float v_dot(const Vec3 &a, const Vec3 &b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

float v_length(const Vec3 &a) {
    return std::sqrt(v_dot(a, a));
}

// The five deterministic footprint sample directions (unit offsets scaled by
// the radius at use): centre, +x, -x, +z, -z. Fixed order; the ground is the
// max over the samples that return a height.
constexpr std::array<Vec3, 5> kFootprintDirections = {
    Vec3{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f},  {-1.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 1.0f},     {0.0f, 0.0f, -1.0f},
};

// Distance from one point to a centred box (local space), 0 inside.
float point_box_distance(const Vec3 &p, const Vec3 &half) {
    const float dx = std::fabs(p[0]) > half[0] ? std::fabs(p[0]) - half[0] : 0.0f;
    const float dy = std::fabs(p[1]) > half[1] ? std::fabs(p[1]) - half[1] : 0.0f;
    const float dz = std::fabs(p[2]) > half[2] ? std::fabs(p[2]) - half[2] : 0.0f;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

} // namespace

// --- Static box proxies -------------------------------------------------------

JCResult<std::uint32_t> JCCapsuleCollisionWorld::add_static_box(const JCStaticBoxDesc &desc) {
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(desc.center[i])) {
            return JCResult<std::uint32_t>::err(
                capsule_error(JCErrorCode::invalid_argument, "box center component is non-finite"));
        }
        if (!std::isfinite(desc.half_extents[i]) || desc.half_extents[i] <= 0.0f) {
            return JCResult<std::uint32_t>::err(capsule_error(
                JCErrorCode::invalid_argument, "box half extent must be finite and > 0"));
        }
        if (!std::isfinite(desc.rotation[i])) {
            return JCResult<std::uint32_t>::err(capsule_error(
                JCErrorCode::invalid_argument, "box rotation component is non-finite"));
        }
    }
    const float length_squared =
        desc.rotation[0] * desc.rotation[0] + desc.rotation[1] * desc.rotation[1] +
        desc.rotation[2] * desc.rotation[2] + desc.rotation[3] * desc.rotation[3];
    if (length_squared <= 0.0f) {
        return JCResult<std::uint32_t>::err(
            capsule_error(JCErrorCode::invalid_argument, "box rotation quaternion is zero-length"));
    }
    if (boxes_.size() >= kJCCapsuleMaxStaticBoxes) {
        return JCResult<std::uint32_t>::err(
            capsule_error(JCErrorCode::invalid_argument, "static box pool is full (cap reached)"));
    }

    // Normalize the quaternion once, deterministically (the identity is
    // exact: length 1 -> scale 1).
    const float inverse_length = 1.0f / std::sqrt(length_squared);
    const float x = desc.rotation[0] * inverse_length;
    const float y = desc.rotation[1] * inverse_length;
    const float z = desc.rotation[2] * inverse_length;
    const float w = desc.rotation[3] * inverse_length;

    StaticBox box;
    box.center = desc.center;
    box.half_extents = desc.half_extents;
    // Row-major local->world rotation matrix; columns are the local axes in
    // world space.
    box.rotation = {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w),
                    2.0f * (x * z + y * w),        2.0f * (x * y + z * w),
                    1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w),
                    2.0f * (x * z - y * w),        2.0f * (y * z + x * w),
                    1.0f - 2.0f * (x * x + y * y)};
    // Top-face normal = rotation * (0, 1, 0) = the matrix's second column.
    box.top_normal = {box.rotation[1], box.rotation[4], box.rotation[7]};
    box.top_point = v_add(desc.center, v_scale(box.top_normal, desc.half_extents[1]));
    // Walkable: flat top (section 7.10). Tilted boxes block but are not
    // walkable; top_normal.y >= 0.99 (~8.1 degrees).
    box.walkable = box.top_normal[1] >= kJCCapsuleWalkableNormalY;

    boxes_.push_back(box);
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(boxes_.size() - 1));
}

// --- Controller creation ------------------------------------------------------

JCResult<JCCapsuleController> JCCapsuleController::create(const JCCapsuleCollisionWorld *world,
                                                          float radius, float height) {
    if (world == nullptr) {
        return JCResult<JCCapsuleController>::err(
            capsule_error(JCErrorCode::invalid_argument, "collision world pointer is null"));
    }
    if (!std::isfinite(radius) || radius <= 0.0f) {
        return JCResult<JCCapsuleController>::err(
            capsule_error(JCErrorCode::invalid_argument, "capsule radius must be finite and > 0"));
    }
    if (!std::isfinite(height) || height <= 0.0f) {
        return JCResult<JCCapsuleController>::err(
            capsule_error(JCErrorCode::invalid_argument, "capsule height must be finite and > 0"));
    }
    JCCapsuleController controller(world);
    controller.radius_ = radius;
    controller.height_ = height;
    controller.half_height_ = jc_capsule_cylinder_half_height(height, radius);
    return JCResult<JCCapsuleController>::ok(std::move(controller));
}

// --- Internal collision queries ------------------------------------------------

bool JCCapsuleController::terrain_ground_at(float x, float z, float radius,
                                            float &out_height) const {
    const TerrainHeightfield *field = world_->terrain_;
    if (field == nullptr) {
        return false;
    }
    bool any = false;
    float best = 0.0f;
    for (const Vec3 &direction : kFootprintDirections) {
        const auto sample = jc_terrain_sample_bilinear(
            *field, x + direction[0] * radius, z + direction[2] * radius, world_->terrain_slot_);
        // Any sample failure (out of span, malformed field) contributes no
        // ground at that point; the capsule simply lacks terrain support there.
        if (sample.has_value() && std::isfinite(sample.value())) {
            if (!any || sample.value() > best) {
                best = sample.value();
                any = true;
            }
        }
    }
    if (any) {
        out_height = best;
    }
    return any;
}

bool JCCapsuleController::static_box_top_at(std::size_t box_index, float x, float z, float radius,
                                            float &out_height) const {
    const JCCapsuleCollisionWorld::StaticBox &box = world_->boxes_[box_index];
    if (!box.walkable) {
        return false; // tilted tops block but are not walkable (section 7.10)
    }
    bool any = false;
    float best = 0.0f;
    for (const Vec3 &direction : kFootprintDirections) {
        const Vec3 point{x + direction[0] * radius, 0.0f, z + direction[2] * radius};
        // World -> box local: q = R^T (point - center). Only the box's x/z
        // lanes matter for the top-face containment test.
        const Vec3 delta = v_sub(point, box.center);
        const float qx =
            box.rotation[0] * delta[0] + box.rotation[3] * delta[1] + box.rotation[6] * delta[2];
        const float qz =
            box.rotation[2] * delta[0] + box.rotation[5] * delta[1] + box.rotation[8] * delta[2];
        if (std::fabs(qx) <= box.half_extents[0] && std::fabs(qz) <= box.half_extents[2]) {
            // Top-face plane height at the footprint point: solve
            // normal . (point - top_point) = 0 for point.y (walkable boxes
            // have normal.y >= 0.99, so the division is safe).
            const float height =
                box.top_point[1] - (box.top_normal[0] * (point[0] - box.top_point[0]) +
                                    box.top_normal[2] * (point[2] - box.top_point[2])) /
                                       box.top_normal[1];
            if (!any || height > best) {
                best = height;
                any = true;
            }
        }
    }
    if (any) {
        out_height = best;
    }
    return any;
}

bool JCCapsuleController::ground_under_footprint(float x, float z, float radius, float feet_y,
                                                 float &out_height) const {
    // Ground = max terrain and flat walkable static top under the footprint
    // (section 7.10). Candidates more than the step-up height above the feet
    // are excluded: overhead geometry (e.g. a shelf jumped under) never
    // supports, while a top within the step height is exactly the support the
    // step rule would mount, so push-out/step discrepancies (a contact point
    // vs the footprint-max height on a slope) still resolve as contact.
    bool any = false;
    float best = 0.0f;
    if (terrain_ground_at(x, z, radius, best)) {
        any = true;
    } else {
        best = -std::numeric_limits<float>::infinity();
    }
    for (std::size_t i = 0; i < world_->boxes_.size(); ++i) {
        float top = 0.0f;
        if (static_box_top_at(i, x, z, radius, top) && top <= feet_y + kJCCapsuleStepUpHeight) {
            if (!any || top > best) {
                best = top;
                any = true;
            }
        }
    }
    if (any) {
        out_height = best;
    }
    return any;
}

JCCapsuleController::BoxContact
JCCapsuleController::capsule_box_contact(const std::array<float, 3> &segment_bottom,
                                         const std::array<float, 3> &segment_top,
                                         std::size_t box_index) const {
    const JCCapsuleCollisionWorld::StaticBox &box = world_->boxes_[box_index];

    // World -> box local (R^T). The distance from the capsule segment to the
    // box is the minimum over the segment of the point-to-box distance; that
    // function is convex in the segment parameter, so a ternary search on
    // [0, 1] finds the global minimum deterministically (section 7.10:
    // 48-iteration ternary search in box-local space).
    auto to_local = [&](const Vec3 &p) {
        const Vec3 delta = v_sub(p, box.center);
        return Vec3{
            box.rotation[0] * delta[0] + box.rotation[3] * delta[1] + box.rotation[6] * delta[2],
            box.rotation[1] * delta[0] + box.rotation[4] * delta[1] + box.rotation[7] * delta[2],
            box.rotation[2] * delta[0] + box.rotation[5] * delta[1] + box.rotation[8] * delta[2]};
    };
    const Vec3 local_bottom = to_local(segment_bottom);
    const Vec3 local_top = to_local(segment_top);
    auto point_at = [&](float t) {
        return Vec3{local_bottom[0] + (local_top[0] - local_bottom[0]) * t,
                    local_bottom[1] + (local_top[1] - local_bottom[1]) * t,
                    local_bottom[2] + (local_top[2] - local_bottom[2]) * t};
    };
    auto distance_at = [&](float t) {
        return point_box_distance(point_at(t), box.half_extents);
    };

    float low = 0.0f;
    float high = 1.0f;
    for (int iteration = 0; iteration < kJCCapsuleTernarySearchIterations; ++iteration) {
        const float m1 = low + (high - low) / 3.0f;
        const float m2 = high - (high - low) / 3.0f;
        if (distance_at(m1) < distance_at(m2)) {
            high = m2;
        } else {
            low = m1;
        }
    }
    const float t = (low + high) * 0.5f;
    const Vec3 closest_local = point_at(t);
    const Vec3 clamped{std::clamp(closest_local[0], -box.half_extents[0], box.half_extents[0]),
                       std::clamp(closest_local[1], -box.half_extents[1], box.half_extents[1]),
                       std::clamp(closest_local[2], -box.half_extents[2], box.half_extents[2])};
    const Vec3 difference = v_sub(closest_local, clamped);
    const float distance = v_length(difference);

    BoxContact contact;
    contact.distance = distance;
    if (distance > 1e-7f) {
        // Shallow surface contact: the normal points from the box surface to
        // the capsule (local -> world = R * n).
        const Vec3 local_normal = v_scale(difference, 1.0f / distance);
        contact.normal = {box.rotation[0] * local_normal[0] + box.rotation[1] * local_normal[1] +
                              box.rotation[2] * local_normal[2],
                          box.rotation[3] * local_normal[0] + box.rotation[4] * local_normal[1] +
                              box.rotation[5] * local_normal[2],
                          box.rotation[6] * local_normal[0] + box.rotation[7] * local_normal[1] +
                              box.rotation[8] * local_normal[2]};
        contact.depth = radius_ - distance;
        contact.inside = false;
        return contact;
    }

    // Deep penetration: a segment point is inside the box. Documented
    // escape policy (labelled native): push along the smallest of the six
    // axis escape distances (clear the +axis or -axis face), tie-broken in
    // the order x+, x-, y+, y-, z+, z-. The escape distance for +axis is
    // half - (segment min - radius); for -axis it is segment max + radius +
    // half. Pushing by it makes the projections touch, which separates the
    // convex shapes.
    const float segment_min[3] = {std::min(local_bottom[0], local_top[0]),
                                  std::min(local_bottom[1], local_top[1]),
                                  std::min(local_bottom[2], local_top[2])};
    const float segment_max[3] = {std::max(local_bottom[0], local_top[0]),
                                  std::max(local_bottom[1], local_top[1]),
                                  std::max(local_bottom[2], local_top[2])};
    int axis = 0;
    float sign = 1.0f;
    float escape = std::numeric_limits<float>::infinity();
    for (int a = 0; a < 3; ++a) {
        const float escape_plus = box.half_extents[a] - segment_min[a] + radius_;
        if (escape_plus < escape) {
            escape = escape_plus;
            axis = a;
            sign = 1.0f;
        }
        const float escape_minus = segment_max[a] + radius_ + box.half_extents[a];
        if (escape_minus < escape) {
            escape = escape_minus;
            axis = a;
            sign = -1.0f;
        }
    }
    // Local axis direction -> world normal.
    float normal_local[3] = {0.0f, 0.0f, 0.0f};
    normal_local[axis] = sign;
    contact.normal = {box.rotation[0] * normal_local[0] + box.rotation[1] * normal_local[1] +
                          box.rotation[2] * normal_local[2],
                      box.rotation[3] * normal_local[0] + box.rotation[4] * normal_local[1] +
                          box.rotation[5] * normal_local[2],
                      box.rotation[6] * normal_local[0] + box.rotation[7] * normal_local[1] +
                          box.rotation[8] * normal_local[2]};
    contact.depth = escape;
    contact.inside = true;
    return contact;
}

bool JCCapsuleController::horizontal_substep(std::array<float, 3> &position,
                                             std::array<float, 3> &velocity,
                                             const std::array<float, 3> &delta, float &feet_y,
                                             bool &stepped_up, bool &blocked) const {
    // Move the xz lanes to the substep target first; everything resolves at
    // the target (the y lane is unchanged until a step raise).
    const float old_x = position[0];
    const float old_z = position[2];
    position[0] += delta[0];
    position[2] += delta[2];

    // Terrain: a rise within the step-up height lifts the feet (stepped_up);
    // a steeper rise blocks the substep with no motion and no slide (the
    // documented terrain-block policy for this stage).
    if (world_->terrain_ != nullptr) {
        float ground = 0.0f;
        if (terrain_ground_at(position[0], position[2], radius_, ground)) {
            if (ground > feet_y + kJCCapsuleStepUpHeight) {
                position[0] = old_x;
                position[2] = old_z;
                blocked = true;
                return false;
            }
            if (ground > feet_y + kJCCapsuleContactEpsilon) {
                position[1] = ground + feet_offset();
                feet_y = ground;
                stepped_up = true;
            }
        }
    }

    // Static boxes, in insertion order (deterministic).
    const Vec3 up{0.0f, half_height_, 0.0f};
    for (std::size_t i = 0; i < world_->boxes_.size(); ++i) {
        const Vec3 centre{position[0], position[1], position[2]};
        const BoxContact contact = capsule_box_contact(v_sub(centre, up), v_add(centre, up), i);
        if (contact.distance >= radius_) {
            continue; // free (touching exactly does not collide)
        }
        if (!contact.inside) {
            // Step/support: a walkable flat top within the step-up height is
            // stepped onto, not blocked (section 7.10).
            float top = 0.0f;
            if (static_box_top_at(i, position[0], position[2], radius_, top) &&
                top > feet_y + kJCCapsuleContactEpsilon && top - feet_y <= kJCCapsuleStepUpHeight) {
                position[1] = top + feet_offset();
                feet_y = top;
                stepped_up = true;
                continue;
            }
        }
        // Stop-and-slide: push out along the contact normal and remove the
        // into-normal velocity component (section 7.10).
        position[0] += contact.normal[0] * contact.depth;
        position[1] += contact.normal[1] * contact.depth;
        position[2] += contact.normal[2] * contact.depth;
        const float into = v_dot(velocity, contact.normal);
        if (into < 0.0f) {
            velocity[0] -= contact.normal[0] * into;
            velocity[1] -= contact.normal[1] * into;
            velocity[2] -= contact.normal[2] * into;
        }
        blocked = true;
    }
    return true;
}

// --- The fixed tick -------------------------------------------------------------

JCResult<JCCapsuleStepResult> JCCapsuleController::step(const JCCapsuleInput &input) {
    // 1. Validate: non-finite inputs/states are rejected, never coerced, and
    //    a rejected step mutates nothing.
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(input.desired_direction[i])) {
            return JCResult<JCCapsuleStepResult>::err(capsule_error(
                JCErrorCode::invalid_argument, "desired direction component is non-finite"));
        }
        if (!std::isfinite(state_.position[i]) || !std::isfinite(state_.velocity[i])) {
            return JCResult<JCCapsuleStepResult>::err(capsule_error(
                JCErrorCode::invalid_argument, "capsule state component is non-finite"));
        }
    }

    JCCapsuleStepResult result;
    JCCapsuleState &state = result.state;
    state = state_;
    const bool was_grounded = state_.grounded;
    const float feet_offset_value = feet_offset();

    // 2. Intent: horizontal velocity is intent-driven (no acceleration model
    //    this stage); jump applies while grounded only.
    Vec3 direction{input.desired_direction[0], 0.0f, input.desired_direction[2]};
    const float direction_length = v_length(direction);
    if (direction_length > 0.0f) {
        direction = v_scale(direction, 1.0f / direction_length);
    }
    const float speed = kJCCapsuleWalkSpeed * (input.running ? kJCCapsuleRunMultiplier : 1.0f);
    state.velocity[0] = direction[0] * speed;
    state.velocity[2] = direction[2] * speed;
    if (input.jump && was_grounded) {
        state.velocity[1] = kJCCapsuleJumpSpeed;
        state.grounded = false;
    } else if (was_grounded) {
        // Support cancels gravity while grounded: no dip accumulates, so the
        // ground resolver's contact epsilon never fights one tick of gravity.
        state.velocity[1] = 0.0f;
    } else {
        state.velocity[1] += kJCCapsuleGravity * kJCCapsuleFixedDt;
    }

    // 3. Horizontal sweep: half-radius substeps, at most four iterations
    //    (section 7.10). At the decoded speeds one tick moves at most
    //    ~0.095 m, below one 0.175 m substep; the cap only binds for
    //    externally teleported state and clamps the move.
    Vec3 remaining{state.velocity[0] * kJCCapsuleFixedDt, 0.0f,
                   state.velocity[2] * kJCCapsuleFixedDt};
    float feet_y = state.position[1] - feet_offset_value;
    for (int iteration = 0; iteration < kJCCapsuleMaxHorizontalIterations; ++iteration) {
        const float remaining_squared = v_dot(remaining, remaining);
        if (remaining_squared <= kJCCapsuleMoveEpsilonSquared) {
            break;
        }
        const float remaining_length = std::sqrt(remaining_squared);
        const float substep_length = std::min(remaining_length, radius_ * 0.5f);
        const Vec3 delta = v_scale(remaining, substep_length / remaining_length);
        const bool moved = horizontal_substep(state.position, state.velocity, delta, feet_y,
                                              result.stepped_up, result.blocked);
        remaining = v_sub(remaining, delta);
        if (!moved) {
            break; // blocked with no motion (steep terrain): stop the sweep
        }
    }

    // 4. Vertical move, then box push-out (landing on tops, bumping
    //    ceilings) with the same into-normal velocity removal.
    state.position[1] += state.velocity[1] * kJCCapsuleFixedDt;
    feet_y = state.position[1] - feet_offset_value;
    const Vec3 up{0.0f, half_height_, 0.0f};
    for (std::size_t i = 0; i < world_->boxes_.size(); ++i) {
        const Vec3 centre{state.position[0], state.position[1], state.position[2]};
        const BoxContact contact = capsule_box_contact(v_sub(centre, up), v_add(centre, up), i);
        if (contact.distance >= radius_) {
            continue;
        }
        state.position[0] += contact.normal[0] * contact.depth;
        state.position[1] += contact.normal[1] * contact.depth;
        state.position[2] += contact.normal[2] * contact.depth;
        const float into = v_dot(state.velocity, contact.normal);
        if (into < 0.0f) {
            state.velocity[0] -= contact.normal[0] * into;
            state.velocity[1] -= contact.normal[1] * into;
            state.velocity[2] -= contact.normal[2] * into;
        }
        feet_y = state.position[1] - feet_offset_value;
    }

    // 5. Ground resolve: ground = max terrain and flat walkable static top
    //    under the footprint (section 7.10). Contact clamps the feet;
    //    leaving support while grounded (and not jumping) snaps down within
    //    the snap-down distance; otherwise airborne (ballistic).
    float ground = 0.0f;
    if (ground_under_footprint(state.position[0], state.position[2], radius_, feet_y, ground)) {
        const float gap = feet_y - ground;
        if (gap <= kJCCapsuleContactEpsilon) {
            // Contact (or slight penetration): rest exactly on the ground.
            state.position[1] = ground + feet_offset_value;
            if (state.velocity[1] < 0.0f) {
                state.velocity[1] = 0.0f;
            }
            state.grounded = true;
        } else if (was_grounded && state.velocity[1] <= 0.0f && gap <= kJCCapsuleSnapDownDistance) {
            // Snap-down: left the support while grounded and falling; the
            // ground is within the snap-down distance, so re-establish
            // contact instead of floating or free-falling.
            state.position[1] = ground + feet_offset_value;
            if (state.velocity[1] < 0.0f) {
                state.velocity[1] = 0.0f;
            }
            state.grounded = true;
            result.snapped_down = true;
        } else {
            state.grounded = false;
        }
    } else {
        state.grounded = false;
    }

    state_ = state;
    return JCResult<JCCapsuleStepResult>::ok(std::move(result));
}

} // namespace just_godot
