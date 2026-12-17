#pragma once

#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Deterministic kinematic capsule controller — M8 stage 3 (docs/
// implementation-plan.md sections 6.5/7.2 and milestone M8; docs/
// decoding-reference.md section 7.10).
//
// Substrate: a STANDALONE kinematic capsule controller for player/agents. It
// does NOT require the Jolt rigid-body world (JCPhysicsWorld) to run: it
// operates on the lightweight JCCapsuleCollisionWorld below (terrain
// heightfield sampling through jc_terrain_sample_bilinear plus a small list
// of static box/OBB proxies), so CTest exercises it headlessly and
// deterministically (plan section 10). The integration seam for the Jolt
// path is documented at the bottom of this header; nothing here links Jolt.
//
// Determinism (plan sections 7.3/7.9/9.3): fixed 1/120 s step, fixed
// constants, no randomness, no wall-clock time, no hidden globals, stable
// iteration order (static boxes are visited in insertion order), and a
// fixed 48-iteration ternary search for the capsule/OBB distance. Identical
// input sequences therefore produce bit-identical trajectories; the tests in
// tests/cpp/test_capsule_controller.cpp gate this with a canonical FNV-1a
// hash over the raw state bytes.
//
// Provenance (plan section 1.3): the controller CONSTANTS are decoded —
// radius 0.35 m, total height 1.8 m, cylindrical half-height
// max(0.01, height/2 - radius) = 0.55 m, fixed 1/120 s, speed 6.5 m/s, run
// x1.75, gravity -22 m/s^2, jump +7.5 m/s, step-up 0.6 m, snap-down 2.0 m,
// half-radius horizontal substeps with up to four iterations, into-normal
// velocity removal (stop-and-slide), flat-top-within-0.6-m stepping and
// "ground = max terrain and flat static top under the footprint" are all
// recorded in docs/decoding-reference.md section 7.10. The collision
// resolution POLICY (step order, push-out rules, footprint sampling, the
// inside-geometry escape axis) is a labelled native approximation: the
// native controller internals were not guest-decoded, and this library is
// the rework's own deterministic stand-in until guest evidence lands.
//
// Deliberately NOT here (deferred to later increments): the camera segment
// (section 7.10 camera 0.25 m margin / 0.6 m minimum distance), RBMDL-AABB-
// derived static proxies (this stage takes simple injected boxes), moving/
// kinematic platforms, multi-level interiors, vehicle seat mounting, AI
// navigation and networking/replay input.
// ---------------------------------------------------------------------------

// --- Decoded controller constants (docs/decoding-reference.md section 7.10) -

// Default capsule radius in metres. Provenance: decoded.
inline constexpr float kJCCapsuleDefaultRadius = 0.35f;
// Default total capsule height in metres (end sphere to end sphere).
// Provenance: decoded.
inline constexpr float kJCCapsuleDefaultHeight = 1.8f;
// Fixed simulation timestep in seconds — the same original-engine fixed step
// as kJCPhysicsWorldDefaultDt (jc_physics_world.hpp), restated here so this
// library stays standalone (no link on jc_physics_world / Jolt).
// Provenance: decoded.
inline constexpr float kJCCapsuleFixedDt = 1.0f / 120.0f;
// Base horizontal walk speed in m/s. Provenance: decoded.
inline constexpr float kJCCapsuleWalkSpeed = 6.5f;
// Run multiplier on the base walk speed (run speed 11.375 m/s).
// Provenance: decoded.
inline constexpr float kJCCapsuleRunMultiplier = 1.75f;
// Gravity in m/s^2 (negative is down). Provenance: decoded.
inline constexpr float kJCCapsuleGravity = -22.0f;
// Jump impulse velocity in m/s (applied when jump intent and grounded).
// Provenance: decoded.
inline constexpr float kJCCapsuleJumpSpeed = 7.5f;
// Maximum step-up height in metres: a flat static top (or a terrain rise)
// within this distance above the feet is stepped onto, not blocked.
// Provenance: decoded.
inline constexpr float kJCCapsuleStepUpHeight = 0.6f;
// Maximum snap-down distance in metres: after leaving support while grounded
// and not jumping, the capsule snaps down to ground within this distance
// instead of floating or falling. Provenance: decoded.
inline constexpr float kJCCapsuleSnapDownDistance = 2.0f;
// Horizontal motion substeps at half the capsule radius, at most four
// iterations per tick (section 7.10). At the decoded speeds one tick moves
// at most 11.375/120 ≈ 0.095 m, below one 0.175 m substep, so the cap only
// binds for externally teleported state; the sweep then clamps the move.
inline constexpr int kJCCapsuleMaxHorizontalIterations = 4;
// Deterministic capsule/OBB distance: ternary search iteration count in
// box-local space (section 7.10). (2/3)^48 ≈ 3.8e-9 relative precision.
inline constexpr int kJCCapsuleTernarySearchIterations = 48;
// Static box pool cap for this stage: add_static_box rejects beyond it.
// Later increments that need more proxies raise this deliberately.
inline constexpr std::size_t kJCCapsuleMaxStaticBoxes = 256;
// A box top is walkable when its world up-normal satisfies
// normal.y >= this bound (axis-aligned tops qualify; tilted tops block but
// are not walkable, section 7.10). 0.99 ≈ 8.1 degrees of tilt tolerance.
// Labelled native policy (the exact native threshold was not decoded).
inline constexpr float kJCCapsuleWalkableNormalY = 0.99f;
// Rest/contact tolerance in metres: a ground candidate within this distance
// below the feet (or up to this distance above them) counts as contact.
// Labelled native policy.
inline constexpr float kJCCapsuleContactEpsilon = 1e-3f;
// Squared-length epsilon below which a horizontal move vector counts as
// exhausted. Labelled native policy.
inline constexpr float kJCCapsuleMoveEpsilonSquared = 1e-14f;

// Jolt cylindrical half-height from the total height and radius
// (section 7.10): max(0.01, height/2 - radius); 0.55 m for the defaults.
// The cylinder is centred on the capsule centre and the radius caps both
// ends. For degenerate heights (height/2 - radius < 0.01) the half-height
// clamps to 0.01 and the capsule's actual total height, 2*(half + radius),
// exceeds the requested height. Provenance: decoded (the formula is the
// section 7.10 default).
inline constexpr float jc_capsule_cylinder_half_height(float height, float radius) noexcept {
    const float cylinder = height * 0.5f - radius;
    return cylinder > 0.01f ? cylinder : 0.01f;
}

// --- Controller state, input and per-tick result ----------------------------

// One capsule state snapshot. `position` is the world-space capsule CENTRE
// (the same convention as a Jolt body position, so a later MoveKinematic
// integration feeds it straight through); the feet sit at position.y minus
// (cylinder half-height + radius). `velocity` is the state velocity in m/s:
// the horizontal part is intent-driven (no acceleration model in this stage)
// and is projected by stop-and-slide collisions; the vertical part integrates
// the fixed gravity when airborne and is zeroed by support while grounded.
// `grounded` is true when support was resolved this tick.
struct JCCapsuleState {
    std::array<float, 3> position{};
    std::array<float, 3> velocity{};
    bool grounded = false;
};

// One controller tick input. `desired_direction` is the desired horizontal
// move direction; the y component is ignored, the vector need not be
// normalized (it is normalized in the xz plane internally), a zero-length
// direction means "no horizontal move", and a non-finite component is a
// rejected input (step returns invalid_argument and mutates nothing).
// `running` selects the x1.75 run speed. `jump` requests a jump; it only
// takes effect while grounded (no coyote time, no double jump in this
// stage). All fields must be finite/valid; there is no acceleration,
// air-control or crouch model in this stage.
struct JCCapsuleInput {
    std::array<float, 3> desired_direction{};
    bool running = false;
    bool jump = false;
};

// One tick outcome: the new state plus the three decoded event flags.
// `stepped_up` is true when at least one horizontal substep was resolved by
// stepping onto a flat top (static box or terrain rise) within the 0.6 m
// step-up height; `snapped_down` is true when the capsule left support while
// grounded and was snapped down to ground within the 2.0 m snap-down
// distance; `blocked` is true when a horizontal substep hit a blocker
// (box side, tilted top or steep terrain rise) and stop-and-slide (or the
// documented no-slide terrain block) was applied instead of free motion.
struct JCCapsuleStepResult {
    JCCapsuleState state{};
    bool stepped_up = false;
    bool snapped_down = false;
    bool blocked = false;
};

// --- Static box/OBB proxies --------------------------------------------------

// One static collision proxy: a box (axis-aligned when `rotation` is the
// identity quaternion, an oriented box otherwise) that the capsule can stand
// on and collide with. Contracts:
// - every float in center/half_extents/rotation must be finite (non-finite
//   values are rejected, never coerced);
// - all three half_extents must be > 0 (zero-thickness boxes are rejected);
// - rotation is a world-space quaternion in (x, y, z, w) order; a zero-length
//   quaternion is rejected and any other quaternion is normalized once,
//   deterministically, at add time (the identity quaternion is exact);
// - a box is WALKABLE when its local +Y axis maps to a world normal with
//   normal.y >= kJCCapsuleWalkableNormalY: flat tops within the step-up
//   height are stepped onto and count as ground; tilted boxes block but are
//   not walkable (section 7.10). The flag is derived at add time, never
//   supplied by the caller;
// - proxies are immutable for their lifetime: this stage has no removal API,
//   so a handle is the index into the world's box list and stays valid.
// Later increments replace the injected boxes with RBMDL-AABB-derived static
// proxies (section 7.10: orthogonal basis gives an OBB, shear gives a world
// AABB); the description shape already covers that mapping.
struct JCStaticBoxDesc {
    std::array<float, 3> center{};
    std::array<float, 3> half_extents{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
};

// The lightweight collision world the controller runs against: an optional
// terrain heightfield (sampled through jc_terrain_sample_bilinear) plus a
// small list of static box/OBB proxies. Value type: copyable and movable;
// the controller holds a pointer, so a world must outlive every controller
// created from it. No hidden globals, no allocation beyond the box list
// (capped at kJCCapsuleMaxStaticBoxes before any inspection).
class JCCapsuleCollisionWorld {
public:
    JCCapsuleCollisionWorld() = default;
    JCCapsuleCollisionWorld(const JCCapsuleCollisionWorld &) = default;
    JCCapsuleCollisionWorld &operator=(const JCCapsuleCollisionWorld &) = default;
    JCCapsuleCollisionWorld(JCCapsuleCollisionWorld &&) = default;
    JCCapsuleCollisionWorld &operator=(JCCapsuleCollisionWorld &&) = default;

    // Sets (or clears, when `field` is null) the terrain heightfield used
    // for ground sampling, and the source slot whose scale model selects the
    // world heights (default TerrainSourceSlot::Physics, the collision
    // subsystem slot). The pointer is borrowed: the world does not own or
    // copy the heightfield, and the caller must keep it alive while the
    // collision world references it. Out-of-span samples (jc_terrain_
    // sample_bilinear out_of_range) contribute no ground at that footprint
    // point; the capsule simply has no terrain support there.
    void set_terrain(const TerrainHeightfield *field,
                     TerrainSourceSlot slot = TerrainSourceSlot::Physics) noexcept {
        terrain_ = field;
        terrain_slot_ = slot;
    }

    // The borrowed terrain heightfield (null when terrain is unset) and its
    // source slot.
    [[nodiscard]] const TerrainHeightfield *terrain() const noexcept { return terrain_; }
    [[nodiscard]] TerrainSourceSlot terrain_slot() const noexcept { return terrain_slot_; }

    // Adds one static box proxy per the JCStaticBoxDesc contract and returns
    // its handle (the index into the box list; stable for the world lifetime
    // because this stage has no removal API). The description is never
    // mutated; the quaternion is normalized once into the stored proxy.
    // Errors (invalid_argument): non-finite floats, non-positive half
    // extents, a zero-length rotation quaternion, or a full box pool
    // (kJCCapsuleMaxStaticBoxes).
    [[nodiscard]] JCResult<std::uint32_t> add_static_box(const JCStaticBoxDesc &desc);

    // Number of static boxes added so far (handles 0..static_box_count()-1
    // are valid). Iteration order for collision resolution is this insertion
    // order (deterministic; plan section 7.3's stable-ordering spirit).
    [[nodiscard]] std::size_t static_box_count() const noexcept { return boxes_.size(); }

private:
    // One stored proxy in precomputed collision form (the controller is a
    // friend and reads these directly; deterministic float math only).
    struct StaticBox {
        std::array<float, 3> center{};
        std::array<float, 3> half_extents{};
        std::array<float, 9> rotation{};   // row-major local->world matrix
        std::array<float, 3> top_normal{}; // rotation * (0, 1, 0)
        std::array<float, 3> top_point{};  // center + top_normal * half_y
        bool walkable = false;
    };

    std::vector<StaticBox> boxes_;
    const TerrainHeightfield *terrain_ = nullptr;
    TerrainSourceSlot terrain_slot_ = TerrainSourceSlot::Physics;

    friend class JCCapsuleController;
};

// --- The controller ----------------------------------------------------------

// A deterministic kinematic capsule controller advancing one fixed
// kJCCapsuleFixedDt tick per step(). Move-only; holds a borrowed pointer to
// the collision world (which must outlive it) and its own state.
//
// Tick policy (labelled native approximation of the decoded section 7.10
// parameters; the order below is fixed and deterministic):
// 1. Validate input and state (non-finite -> invalid_argument, no mutation).
// 2. Horizontal velocity = normalized xz direction * speed (x1.75 when
//    running); jump intent while grounded sets velocity.y = +7.5 and clears
//    grounded; otherwise support cancels gravity while grounded
//    (velocity.y = 0) and gravity integrates only when airborne.
// 3. Horizontal sweep: substeps of half the radius, at most four iterations.
//    Per substep: a terrain rise within the step-up height lifts the feet
//    (stepped_up); a steeper rise blocks the substep (blocked, no slide
//    along terrain this stage); a box hit either steps onto a walkable flat
//    top within the step-up height (stepped_up) or resolves stop-and-slide —
//    push out along the contact normal and remove the into-normal velocity
//    component (blocked). Deep penetration (a segment point inside the box)
//    escapes along the smallest of the six axis escape distances, tie-broken
//    in the order x+, x-, y+, y-, z+, z- (labelled native policy).
// 4. Vertical move by velocity.y * dt, then box push-out (landing on tops,
//    bumping ceilings) with the same into-normal velocity removal.
// 5. Ground resolve: ground = max terrain and flat walkable static top under
//    the footprint (section 7.10), sampled at the centre plus the four axis
//    points at +/- radius; candidates more than the step-up height above the
//    feet are excluded (overhead geometry never supports; a top within the
//    step height is the same support the step rule mounts). Contact clamps
//    the feet to the ground; leaving support while grounded (and not
//    jumping) snaps down within 2.0 m (snapped_down); otherwise the capsule
//    is airborne (ballistic until contact).
//
// The capsule starts inside geometry when the caller places it there: the
// first tick's push-out moves it out along the smallest escape distance
// (this is the documented escape behaviour, not an error). Out-of-terrain-
// span positions contribute no terrain ground; boxes still support it.
//
// Two further labelled-native consequences of the intent-driven horizontal
// velocity: (1) a contact slide is a position-level push-out correction of
// the tick's penetration depth, not an accumulated slide velocity, so a
// capsule on a tilted face drifts off slowly (~0.18 m/s) instead of
// accelerating; (2) a deep penetration exactly on a tilted edge can settle
// into a deterministic rest through the escape tie-break instead of sliding
// off — a non-degenerate drop slides off. Both are deterministic and were
// not guest-decoded.
class JCCapsuleController {
public:
    // Creates a controller for `world` with the decoded default dimensions
    // (radius kJCCapsuleDefaultRadius, height kJCCapsuleDefaultHeight).
    // Errors (invalid_argument): world is null, or radius/height are
    // non-finite or non-positive. The cylinder half-height follows
    // jc_capsule_cylinder_half_height(height, radius).
    [[nodiscard]] static JCResult<JCCapsuleController>
    create(const JCCapsuleCollisionWorld *world, float radius = kJCCapsuleDefaultRadius,
           float height = kJCCapsuleDefaultHeight);

    JCCapsuleController(const JCCapsuleController &) = delete;
    JCCapsuleController &operator=(const JCCapsuleController &) = delete;
    JCCapsuleController(JCCapsuleController &&) = default;
    JCCapsuleController &operator=(JCCapsuleController &&) = default;

    // Replaces the state wholesale (spawn, restore). Precondition: every
    // float in position/velocity is finite — set_state stores the value
    // verbatim; a non-finite state is not coerced but rejected at the next
    // step() with invalid_argument (no mutation).
    void set_state(const JCCapsuleState &state) noexcept { state_ = state; }

    // The current state (position is the capsule centre; see JCCapsuleState).
    [[nodiscard]] const JCCapsuleState &state() const noexcept { return state_; }

    // Advances one fixed kJCCapsuleFixedDt tick and returns the new state
    // plus the event flags. Errors (invalid_argument): any non-finite
    // component of the desired direction or of the current state
    // position/velocity; a rejected step mutates nothing.
    [[nodiscard]] JCResult<JCCapsuleStepResult> step(const JCCapsuleInput &input);

    // Decoded geometry accessors.
    [[nodiscard]] float radius() const noexcept { return radius_; }
    [[nodiscard]] float height() const noexcept { return height_; }
    [[nodiscard]] float cylinder_half_height() const noexcept { return half_height_; }
    // The world-y offset from the capsule centre down to the feet:
    // cylinder half-height + radius (0.9 m for the defaults).
    [[nodiscard]] float feet_offset() const noexcept { return half_height_ + radius_; }

private:
    explicit JCCapsuleController(const JCCapsuleCollisionWorld *world) : world_(world) {}

    // --- Internal collision queries (deterministic; the tick policy above
    // --- is their contract). Footprint sampling uses five fixed points:
    // --- the centre plus the four axis points at +/- radius.
    struct BoxContact {
        float distance = 0.0f;         // capsule surface to box distance
        std::array<float, 3> normal{}; // world, box surface -> capsule
        float depth = 0.0f;            // push-out along the normal
        bool inside = false;           // a segment point is inside the box
    };

    [[nodiscard]] bool terrain_ground_at(float x, float z, float radius, float &out_height) const;
    [[nodiscard]] bool static_box_top_at(std::size_t box_index, float x, float z, float radius,
                                         float &out_height) const;
    [[nodiscard]] bool ground_under_footprint(float x, float z, float radius, float feet_y,
                                              float &out_height) const;
    [[nodiscard]] BoxContact capsule_box_contact(const std::array<float, 3> &segment_bottom,
                                                 const std::array<float, 3> &segment_top,
                                                 std::size_t box_index) const;
    // One horizontal substep attempt on position/velocity (y of position and
    // the feet reference are updated in place). Returns false when the
    // substep was blocked with no motion at all (steep terrain rise: the
    // documented no-slide block); true when the substep motion was applied
    // (possibly reduced by push-out/stop-and-slide).
    bool horizontal_substep(std::array<float, 3> &position, std::array<float, 3> &velocity,
                            const std::array<float, 3> &delta, float &feet_y, bool &stepped_up,
                            bool &blocked) const;

    const JCCapsuleCollisionWorld *world_ = nullptr;
    JCCapsuleState state_{};
    float radius_ = kJCCapsuleDefaultRadius;
    float height_ = kJCCapsuleDefaultHeight;
    float half_height_ = kJCCapsuleDefaultHeight * 0.5f - kJCCapsuleDefaultRadius;
};

// Integration seam for the Jolt path (later increment, NOT this stage):
// section 7.10 records that player/agents are kinematic capsules updated
// with Jolt MoveKinematic. The seam is JCCapsuleController::state():
// - position/velocity map 1:1 onto the Jolt body position/velocity of a
//   kinematic capsule body created through JCPhysicsWorld::add_body
//   (JCPhysicsBodyDesc::capsule with capsule_radius/capsule_half_height
//   from jc_capsule_cylinder_half_height; a later stage adds a kinematic
//   motion kind to jc_physics_world);
// - each tick's step() output feeds a per-frame body transform sync followed
//   by Jolt's MoveKinematic, replacing the standalone box/terrain proxies
//   with the Jolt collision world's static bodies (the injected boxes map
//   directly onto JCPhysicsBodyDesc box bodies with motion static_);
// - the terrain heightfield maps onto the Jolt heightfield shape through
//   the world populator (a later increment).
// Until then this library stays pure C++20 (no Jolt link) so the controller
// gates run headlessly under CTest.
} // namespace just_godot
