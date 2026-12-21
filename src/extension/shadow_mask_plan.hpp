#pragma once

#include "core/provenance.hpp"

#include <array>
#include <cstdint>
#include <string_view>

// ---------------------------------------------------------------------------
// W2.5 projected shadow-mask plan - pure plan layer (no Godot types, no I/O,
// no wall clock). The Godot-side material builder lives in
// extension/material_builder.hpp (build_shadow_mask_material /
// shadow_render_report); this file is the pure half, unit-tested without a
// running engine (tests/cpp/test_shadow_mask_plan.cpp).
//
// Evidence: docs/decoding-reference.md section 5.6 (shadow mask and
// terrain-detail overlay):
//  - the captured projected mask: target 0x202623d0, 1024^2 X8R8G8B8
//    cleared white; final 99.57% white, 1,312 black pixels, bbox
//    x15..836,y104..900, RGBA FNV 0xa4d676b231cf48f2;
//  - writers: 41 black + 41 white point-instanced, 23 skinned player,
//    6 vegetation = 111;
//  - matrix row lengths 0.00836900752/0.00697594802/0.00252994946;
//    orthographic half extents 119.48848 x 143.34969 m; depth 395.26481 m;
//    centre (14729.7539,66.9762,-13768.7523); to-sun
//    c13=(0.293697,0.813998,0.501149);
//  - the exact receiver UV rows (u, v, d) below; row lengths correspond to
//    full extents 238.941, 286.699, 395.203; the depth axis differs from
//    c13 by 2.67 degrees - use the exact matrix, not the earlier 2.5-degree
//    roll fit;
//  - native mask use: covered fragments write depth 0, clear stays 1, one
//    bilinear clamp-to-edge tap, no receiver compare; casters: player,
//    canopy, native vegetation scatter, agents, vehicles; base mesh (not
//    async LOD) for deterministic silhouettes; light-frustum cull uses the
//    transformed AABB with 1 m slack; a native depth compare against terrain
//    self-shadow is a measured regression; square mask and 17x17 overlay
//    remain A/B/opt-in;
//  - follow rule: X/Z translate by whole 64 m cells from the frame-4230 eye
//    (14803.628,123.680,-13790.794); Y uses the ground under the shifted
//    centre plus the captured centre-ground offset (camera-height delta
//    fallback); captured extents/depth/receiver rows are retained while the
//    sun matches; the captured cell reproduces the matrix exactly.
//
// Provenance discipline (docs/implementation-plan.md 1.3): the captured
// target, census, matrix rows, extents, centre and sun are DECODED. The
// light-camera basis construction (look-at), the square-mask overscan
// squeeze, the near/far guards, the sun-match tolerance, the Y composition
// and the caster-sorting rules are NATIVE wiring. A native value is never
// promoted to decoded.
// ---------------------------------------------------------------------------

namespace just_godot {

// --- captured target (§5.6) -------------------------------------------------

// The captured projected-shadow render target: 1024^2 X8R8G8B8 cleared
// white, casters writing black (and 41 white writers). The Godot landing is a
// 1024^2 SubViewport with an RGBA8 colour target (the X channel has no D3D
// meaning; Godot maps it to alpha = 1) - a NATIVE format mapping of a decoded
// format. Every captured statistic is decoded.
struct JcShadowMaskTargetPlan {
    std::uint32_t width = 0;                              // 1024 (decoded)
    std::uint32_t height = 0;                             // 1024 (decoded)
    std::string_view format = {};                         // "X8R8G8B8" (decoded)
    std::string_view godot_format = {};                   // "RGBA8" (native mapping)
    std::array<float, 4> clear_color = {};                // white clear (decoded)
    std::array<float, 3> coverage_color = {};             // black coverage (decoded)
    std::array<float, 3> coverage_color_white = {};       // the 41 white writers (decoded)
    float captured_white_fraction = 0.0f;                 // 0.9957 (decoded)
    std::int32_t captured_black_pixels = 0;               // 1,312 (decoded)
    std::array<std::int32_t, 4> captured_black_bbox = {}; // x15..836,y104..900 (decoded)
    std::uint64_t captured_rgba_fnv = 0;                  // 0xa4d676b231cf48f2 (decoded)
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// --- writer census (§5.6) ---------------------------------------------------

// The captured mask writers, decoded: 41 black + 41 white point-instanced,
// 23 skinned player, 6 vegetation = 111 draws.
struct JcShadowMaskWriterPlan {
    std::int32_t black_point_instanced = 0; // 41 (decoded)
    std::int32_t white_point_instanced = 0; // 41 (decoded)
    std::int32_t skinned_player = 0;        // 23 (decoded)
    std::int32_t vegetation = 0;            // 6 (decoded)
    std::int32_t total = 0;                 // 111 (decoded)
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// --- receiver projection (§5.6) ---------------------------------------------

// The exact captured world -> mask texture rows (the terrain-shadow VS
// oT1 = dp4(r0, c9..c12)): u, v and depth, each (x, y, z, constant). The rows
// are the receiver projection itself, not a fit: the box centre maps to
// ~(0.5, 0.5). Row lengths are 1/half-extent for u/v and 1/depth for d; the
// depth axis differs from c13 by 2.67 degrees, so the exact rows are
// authoritative for receiver UV.
struct JcShadowMaskReceiverPlan {
    std::array<std::array<float, 4>, 3> rows = {}; // u, v, d (decoded)
    std::array<float, 3> row_lengths = {};         // decoded
    std::array<float, 3> full_extents_m = {};      // 238.941, 286.699, 395.203 (decoded)
    std::array<float, 2> half_extents_m = {};      // 119.48848, 143.34969 (decoded)
    float depth_span_m = 0.0f;                     // 395.26481 (decoded)
    float depth_axis_offset_deg = 0.0f;            // 2.67 vs c13 (decoded)
    std::string_view addressing = {};              // projected, linear, clamp (decoded)
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// --- light basis (§5.6 c13; native look-at) ---------------------------------

// The light-camera basis: +Z along the unit to-sun direction c13 (so the
// camera's -Z emission is -to_sun, sun -> scene). The direction is decoded;
// the right-handed look-at construction (x = normalize(cross(up, z)),
// y = cross(z, x), up = +Y with a +X fallback) is NATIVE wiring.
struct JcShadowMaskBasis {
    std::array<float, 3> x_axis = {1.0f, 0.0f, 0.0f};
    std::array<float, 3> y_axis = {0.0f, 1.0f, 0.0f};
    std::array<float, 3> z_axis = {0.0f, 0.0f, 1.0f};
    JCProvenance provenance = JCProvenance::native;
    std::string_view note = {};
};

// The decoded to-sun direction (§5.6 c13) plus the native basis derived from
// it. c13 equals the §5.2 terrain to-sun; the receiver depth row is 2.67
// degrees off it (decoded discrepancy, reported not fixed).
struct JcShadowMaskLightPlan {
    std::array<float, 3> to_sun = {}; // c13 (decoded)
    JcShadowMaskBasis basis = {};
    JCProvenance direction_provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// --- orthographic projection mapping (decoded extents; native engine map) ---

// The decoded orthographic box mapped onto Godot's Camera3D. The extents and
// depth are decoded; how they land on the engine is native:
//  - Godot's orthographic `size` is the VERTICAL extent (KEEP_HEIGHT) and a
//    square viewport gives a square projection, so the mask covers
//    2*half_height in both axes and the u axis is squeezed to
//    half_width/half_height by a caster-root scale along the light x axis
//    (mathematically the original non-uniform projection for an
//    orthographic axis-aligned box);
//  - the camera sits half the depth span from the centre along +to_sun;
//  - near = 1 m (guard), far = near + depth span.
struct JcShadowMaskProjectionPlan {
    float half_width_m = 0.0f;   // u half extent (decoded)
    float half_height_m = 0.0f;  // v half extent (decoded)
    float depth_span_m = 0.0f;   // decoded
    float ortho_size_m = 0.0f;   // 2*half_height (native mapping)
    float ortho_aspect = 0.0f;   // half_width/half_height (native squeeze)
    float eye_distance_m = 0.0f; // depth/2 (native)
    float near_m = 0.0f;         // native guard
    float far_m = 0.0f;          // near + depth (native)
    JCProvenance extent_provenance = JCProvenance::decoded;
    JCProvenance mapping_provenance = JCProvenance::native;
    std::string_view note = {};
};

// --- caster policy (§5.6) ---------------------------------------------------

// What casts into the mask. The KIND LIST and the writer census are decoded
// (§5.6: player, canopy, native vegetation scatter, agents, vehicles). The
// policy details are native rules recorded by §5.6 as the native behaviour:
// base mesh (not async LOD), light-frustum cull of the transformed AABB with
// 1 m slack, the alpha-test silhouette rule (remaster shadow.frag), and NO
// receiver depth compare (the native compare against terrain self-shadow is a
// measured regression).
struct JcShadowMaskCasterPolicy {
    std::array<std::string_view, 5> kinds = {}; // decoded list
    JcShadowMaskWriterPlan writers = {};
    bool base_mesh_only = true;                   // native rule
    bool light_frustum_cull = true;               // native rule
    float frustum_slack_m = 0.0f;                 // 1.0 (native rule)
    bool receiver_depth_compare = false;          // decoded: no compare
    bool native_depth_compare_regression = false; // native measured regression
    bool alpha_test_silhouette = true;            // native (remaster shadow.frag)
    JCProvenance kinds_provenance = JCProvenance::decoded;
    JCProvenance policy_provenance = JCProvenance::native;
    std::string_view note = {};
};

// --- follow rule (§5.6) -----------------------------------------------------

// The general box rule: X/Z translate by whole 64 m cells from the frame-4230
// eye (the terrain-detail LOD cell, decoded); Y uses the ground under the
// shifted centre plus the captured centre-ground offset (the camera-height
// delta is the fallback when no ground sample exists); extents/depth/receiver
// rows are retained while the sun matches; the captured cell reproduces the
// matrix exactly. The captured constants and the cell rule are decoded; the
// Y composition and the sun-match tolerance are native composition.
struct JcShadowMaskFollowPlan {
    float cell_size_m = 0.0f;                     // 64 (decoded)
    std::array<float, 3> captured_eye = {};       // decoded
    std::array<float, 3> captured_centre = {};    // decoded
    bool captured_cell_reproduces_matrix = false; // decoded rule
    float sun_match_dot = 0.0f;                   // native tolerance
    JCProvenance captured_provenance = JCProvenance::decoded;
    JCProvenance composition_provenance = JCProvenance::native;
    std::string_view note = {};
};

// --- overlay / mask consumption (§5.6) --------------------------------------

// The mask consumer parameters. jc_shadow_mask.gdshader is the CASTER-side
// coverage write and declares exactly one uniform (coverage_color); it has no
// sampler, so the mask CONSUMER tap (bilinear clamp-to-edge, channel .r, no
// receiver compare, the 0.6 + 0.4*mask term, the SRCALPHA/INVSRCALPHA/ADD
// overlay blend) is documented here and stays deferred to the terrain-detail
// overlay wiring. Declared-only: the uniform wishlist is scanned against the
// shader, never invented.
struct JcShadowMaskOverlayPlan {
    std::string_view family = {};       // "ProjectedShadowMask"
    std::string_view shader = {};       // res://shaders/jc_shadow_mask.gdshader
    std::string_view blend_policy = {}; // "opaque" (no ALPHA write, native §5.7)
    std::array<std::string_view, 1> declared_uniforms = {}; // coverage_color
    std::array<std::string_view, 1> wanted_uniforms = {};   // coverage_color
    std::string_view sample_channel = {};                   // "r" (decoded)
    bool bilinear = true;                                   // decoded (one bilinear tap)
    bool clamp_to_edge = true;                              // decoded
    bool receiver_depth_compare = false;                    // decoded
    float mask_term_base = 0.0f;                            // 0.6 (decoded §5.6 c4.w)
    float mask_term_scale = 0.0f;                           // 0.4 (decoded §5.6 -c5.w)
    std::string_view overlay_blend = {};                    // SRCALPHA/INVSRCALPHA/ADD (decoded)
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// --- the complete plan ------------------------------------------------------

// The W2.5 shadow-mask plan, one struct per decoded aspect. Static storage;
// every string_view lives for the process lifetime.
struct JcShadowMaskPlan {
    JcShadowMaskTargetPlan target = {};
    JcShadowMaskReceiverPlan receiver = {};
    JcShadowMaskLightPlan light = {};
    JcShadowMaskProjectionPlan projection = {};
    JcShadowMaskCasterPolicy casters = {};
    JcShadowMaskFollowPlan follow = {};
    JcShadowMaskOverlayPlan overlay = {};
    JCProvenance capture_provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// The plan singleton (deterministic; static storage).
const JcShadowMaskPlan &jc_shadow_mask_plan() noexcept;

// The light basis derived from the decoded §5.6 c13 to-sun direction (native
// look-at construction; right-handed, orthonormal, +Z = to_sun).
JcShadowMaskBasis jc_shadow_mask_light_basis() noexcept;

// The decoded to-sun direction c13 (unit length: the captured vector sums to
// 1.000001, so the function normalizes it - native normalization of a decoded
// direction).
std::array<float, 3> jc_shadow_mask_sun_direction() noexcept;

// True when `to_sun` (any length) is within the native sun-match tolerance of
// the decoded c13 direction (dot >= the plan's sun_match_dot). A zero vector
// never matches. The captured extents/rows stay valid only while this holds;
// a different sun rebuilds the box around the followed centre.
bool jc_shadow_mask_sun_matches(std::array<float, 3> to_sun) noexcept;

// The exact receiver UV/depth of a world point under the captured matrix:
// u, v in [0, 1] inside the box and d the depth row (no compare). Pure.
std::array<float, 3> jc_shadow_mask_receiver_uv(std::array<float, 3> world) noexcept;

// The receiver UV/depth after the box followed the camera by `box_delta`:
// translating the box by delta is the same as evaluating the captured rows at
// (world - delta) (the jcause translate_decoded_shadow_mask identity). A zero
// delta reproduces the captured matrix exactly. Pure.
std::array<float, 3> jc_shadow_mask_receiver_uv_translated(std::array<float, 3> world,
                                                           std::array<float, 3> box_delta) noexcept;

// The followed box centre without a ground sample: X/Z by whole 64 m cells
// from the captured eye, Y by the camera-height delta (captured centre Y +
// (eye.y - captured eye Y)). The captured eye returns the captured centre
// exactly. Pure.
std::array<float, 3> jc_shadow_mask_follow_centre(std::array<float, 3> eye) noexcept;

// The followed box centre with a ground sample: X/Z as above; Y = ground_y +
// (captured centre Y - reference_ground_y), where reference_ground_y is the
// ground under the captured centre. Deterministic; no clamp. Pure.
std::array<float, 3> jc_shadow_mask_follow_centre_grounded(std::array<float, 3> eye, float ground_y,
                                                           float reference_ground_y) noexcept;

// The light-camera position of a box centre: centre + to_sun * depth/2 (the
// orthographic eye sits half the decoded depth from the centre). Pure.
std::array<float, 3> jc_shadow_mask_camera_position(std::array<float, 3> centre) noexcept;

// Canonical FNV-1a hash over every plan field in fixed order (target,
// receiver, light, projection, casters, follow, overlay): deterministic for
// the same bytes, changes with any intentional edit (the tests pin the
// value as a change detector).
std::uint64_t jc_shadow_mask_plan_hash() noexcept;

} // namespace just_godot
