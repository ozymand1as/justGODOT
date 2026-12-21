// Projected shadow-mask plan seam tests (docs/playability-plan.md W2.5): the
// captured 1024^2 X8R8G8B8 white-cleared mask target, the exact receiver UV
// rows, the light basis from the decoded c13 direction, the caster census and
// policy, the 64 m camera-follow rule and the canonical plan hash
// (docs/decoding-reference.md section 5.6 evidence). Pure values only - the
// Godot-side builder (JCMaterialBuilder::build_shadow_mask_material /
// shadow_render_report) is covered by the extension smoke test and
// godot/tests/test_shadow_mask.gd.
//
// No corpus case: the captured mask target 0x202623d0 is a runtime render
// target, not an archive record, so there is nothing to resolve from
// JC_GAME_ROOT (reported in the W2.5 hand-off).

#include "extension/shadow_mask_plan.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

using namespace just_godot;
using Catch::Approx;

namespace {

// Euclidean length of one 3-vector.
double length3(const std::array<float, 3> &v) {
    return std::sqrt(static_cast<double>(v[0]) * v[0] + static_cast<double>(v[1]) * v[1] +
                     static_cast<double>(v[2]) * v[2]);
}

// Dot product of two 3-vectors.
double dot3(const std::array<float, 3> &a, const std::array<float, 3> &b) {
    return static_cast<double>(a[0]) * b[0] + static_cast<double>(a[1]) * b[1] +
           static_cast<double>(a[2]) * b[2];
}

} // namespace

TEST_CASE("shadow mask target pins the captured render target", "[shadow][plan]") {
    // docs/decoding-reference.md §5.6: target 0x202623d0, 1024^2 X8R8G8B8
    // cleared white; final 99.57% white, 1,312 black pixels, bbox
    // x15..836,y104..900, RGBA FNV 0xa4d676b231cf48f2.
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    REQUIRE(plan.target.width == 1024u);
    REQUIRE(plan.target.height == 1024u);
    REQUIRE(plan.target.format == "X8R8G8B8");
    // The Godot landing is a native format mapping of the decoded format.
    REQUIRE(plan.target.godot_format == "RGBA8");
    REQUIRE(plan.target.provenance == JCProvenance::decoded);
    // White clear, black coverage; the 41 white writers set white per draw.
    REQUIRE(plan.target.clear_color[0] == Approx(1.0f));
    REQUIRE(plan.target.clear_color[1] == Approx(1.0f));
    REQUIRE(plan.target.clear_color[2] == Approx(1.0f));
    REQUIRE(plan.target.clear_color[3] == Approx(1.0f));
    REQUIRE(plan.target.coverage_color[0] == Approx(0.0f));
    REQUIRE(plan.target.coverage_color[1] == Approx(0.0f));
    REQUIRE(plan.target.coverage_color[2] == Approx(0.0f));
    REQUIRE(plan.target.coverage_color_white[0] == Approx(1.0f));
    REQUIRE(plan.target.coverage_color_white[1] == Approx(1.0f));
    REQUIRE(plan.target.coverage_color_white[2] == Approx(1.0f));
    REQUIRE(plan.target.captured_white_fraction == Approx(0.9957f));
    REQUIRE(plan.target.captured_black_pixels == 1312);
    REQUIRE(plan.target.captured_black_bbox[0] == 15);
    REQUIRE(plan.target.captured_black_bbox[1] == 104);
    REQUIRE(plan.target.captured_black_bbox[2] == 836);
    REQUIRE(plan.target.captured_black_bbox[3] == 900);
    REQUIRE(plan.target.captured_rgba_fnv == 0xa4d676b231cf48f2ULL);
    REQUIRE_FALSE(plan.target.note.empty());
}

TEST_CASE("shadow mask receiver rows are the exact captured projection", "[shadow][plan]") {
    // §5.6 exact rows: the terrain-shadow VS oT1 = dp4(r0, c9..c12).
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    const std::array<std::array<float, 4>, 3> expected = {{
        {0.00361076f, 0.0f, -0.00211607f, -81.819f},
        {0.00148176f, -0.00189144f, 0.0025284f, 13.6147f},
        {-0.000693778f, -0.002126f, -0.00118383f, -5.28847f},
    }};
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            INFO("row " << row << " column " << column);
            REQUIRE(plan.receiver.rows[row][column] == Approx(expected[row][column]));
        }
    }
    // The origin maps to the translation column.
    const std::array<float, 3> origin = jc_shadow_mask_receiver_uv({0.0f, 0.0f, 0.0f});
    REQUIRE(origin[0] == Approx(-81.819f));
    REQUIRE(origin[1] == Approx(13.6147f));
    REQUIRE(origin[2] == Approx(-5.28847f));
    // The captured box centre lands near the middle of the mask (the rows are
    // a projection, not a fit): u, v within 1% of 0.5.
    const std::array<float, 3> centre = jc_shadow_mask_receiver_uv(plan.follow.captured_centre);
    REQUIRE(std::abs(centre[0] - 0.5f) < 0.01f);
    REQUIRE(std::abs(centre[1] - 0.5f) < 0.01f);
    // Row lengths are 1/full-extent: length_i * half_extent_i ~ 1
    // (half extents for u/v; the depth row pairs with the depth span/2).
    REQUIRE(plan.receiver.row_lengths[0] == Approx(0.00836900752f));
    REQUIRE(plan.receiver.row_lengths[1] == Approx(0.00697594802f));
    REQUIRE(plan.receiver.row_lengths[2] == Approx(0.00252994946f));
    REQUIRE(static_cast<double>(plan.receiver.row_lengths[0]) * plan.receiver.half_extents_m[0] ==
            Approx(1.0).margin(0.001));
    REQUIRE(static_cast<double>(plan.receiver.row_lengths[1]) * plan.receiver.half_extents_m[1] ==
            Approx(1.0).margin(0.001));
    REQUIRE(static_cast<double>(plan.receiver.row_lengths[2]) * plan.receiver.depth_span_m ==
            Approx(1.0).margin(0.001));
    REQUIRE(plan.receiver.depth_axis_offset_deg == Approx(2.67f));
    REQUIRE(plan.receiver.addressing == "projected, linear, clamp-to-edge");
}

TEST_CASE("shadow mask translated rows equal the captured rows at a shifted point",
          "[shadow][plan]") {
    // Translating the box by delta is the captured matrix at world - delta
    // (the jcause remaster translate_decoded_shadow_mask identity); a zero
    // delta reproduces the captured rows exactly.
    const std::array<float, 3> world = {14800.0f, 100.0f, -13790.0f};
    const std::array<float, 3> captured = jc_shadow_mask_receiver_uv(world);
    const std::array<float, 3> zero = jc_shadow_mask_receiver_uv_translated(world, {0, 0, 0});
    for (std::size_t row = 0; row < 3; ++row) {
        REQUIRE(zero[row] == Approx(captured[row]));
    }
    const std::array<float, 3> delta = {64.0f, 0.0f, -64.0f};
    const std::array<float, 3> shifted = jc_shadow_mask_receiver_uv_translated(world, delta);
    const std::array<float, 3> direct =
        jc_shadow_mask_receiver_uv({world[0] - delta[0], world[1] - delta[1], world[2] - delta[2]});
    for (std::size_t row = 0; row < 3; ++row) {
        REQUIRE(shifted[row] == Approx(direct[row]));
    }
}

TEST_CASE("shadow mask light basis is orthonormal and oriented from the sun", "[shadow][plan]") {
    // §5.6 c13 to-sun; the basis construction is native (look-at).
    const JcShadowMaskBasis basis = jc_shadow_mask_light_basis();
    const std::array<float, 3> to_sun = jc_shadow_mask_sun_direction();
    REQUIRE(to_sun[0] == Approx(0.293697f).margin(0.00001f));
    REQUIRE(to_sun[1] == Approx(0.813998f).margin(0.00001f));
    REQUIRE(to_sun[2] == Approx(0.501149f).margin(0.00001f));
    REQUIRE(length3(to_sun) == Approx(1.0).margin(0.00001));
    // Unit axes.
    REQUIRE(length3(basis.x_axis) == Approx(1.0).margin(0.00001));
    REQUIRE(length3(basis.y_axis) == Approx(1.0).margin(0.00001));
    REQUIRE(length3(basis.z_axis) == Approx(1.0).margin(0.00001));
    // +Z is the to-sun direction (the camera emits along -Z: sun -> scene).
    REQUIRE(dot3(basis.z_axis, to_sun) == Approx(1.0).margin(0.00001));
    // Orthogonal.
    REQUIRE(dot3(basis.x_axis, basis.y_axis) == Approx(0.0).margin(0.00001));
    REQUIRE(dot3(basis.x_axis, basis.z_axis) == Approx(0.0).margin(0.00001));
    REQUIRE(dot3(basis.y_axis, basis.z_axis) == Approx(0.0).margin(0.00001));
    // Right-handed: x cross y = z.
    const std::array<float, 3> cross = {
        basis.x_axis[1] * basis.y_axis[2] - basis.x_axis[2] * basis.y_axis[1],
        basis.x_axis[2] * basis.y_axis[0] - basis.x_axis[0] * basis.y_axis[2],
        basis.x_axis[0] * basis.y_axis[1] - basis.x_axis[1] * basis.y_axis[0],
    };
    REQUIRE(cross[0] == Approx(basis.z_axis[0]).margin(0.00001f));
    REQUIRE(cross[1] == Approx(basis.z_axis[1]).margin(0.00001f));
    REQUIRE(cross[2] == Approx(basis.z_axis[2]).margin(0.00001f));
    REQUIRE(basis.provenance == JCProvenance::native);
    // The plan's light entry carries the same basis (one source).
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    REQUIRE(plan.light.direction_provenance == JCProvenance::decoded);
    REQUIRE(plan.light.basis.z_axis[0] == Approx(basis.z_axis[0]));
}

TEST_CASE("shadow mask projection maps the decoded box onto the camera", "[shadow][plan]") {
    // §5.6 extents decoded; the Godot Camera3D mapping is native.
    const JcShadowMaskProjectionPlan &projection = jc_shadow_mask_plan().projection;
    REQUIRE(projection.half_width_m == Approx(119.48848f));
    REQUIRE(projection.half_height_m == Approx(143.34969f));
    REQUIRE(projection.depth_span_m == Approx(395.26481f));
    REQUIRE(projection.ortho_size_m == Approx(2.0f * 143.34969f));
    REQUIRE(projection.ortho_aspect == Approx(119.48848f / 143.34969f));
    REQUIRE(projection.eye_distance_m == Approx(395.26481f * 0.5f));
    REQUIRE(projection.near_m == Approx(1.0f));
    REQUIRE(projection.far_m == Approx(396.26481f));
    REQUIRE(projection.extent_provenance == JCProvenance::decoded);
    REQUIRE(projection.mapping_provenance == JCProvenance::native);
    // The camera position is the centre plus half the depth along to-sun.
    const std::array<float, 3> centre = {0.0f, 0.0f, 0.0f};
    const std::array<float, 3> eye = jc_shadow_mask_camera_position(centre);
    const std::array<float, 3> to_sun = jc_shadow_mask_sun_direction();
    for (std::size_t axis = 0; axis < 3; ++axis) {
        REQUIRE(eye[axis] == Approx(to_sun[axis] * 395.26481f * 0.5f));
    }
}

TEST_CASE("shadow mask caster census and policy follow section 5.6", "[shadow][plan]") {
    // Captured writers decoded: 41 black + 41 white point-instanced,
    // 23 skinned player, 6 vegetation = 111.
    const JcShadowMaskCasterPolicy &casters = jc_shadow_mask_plan().casters;
    REQUIRE(casters.writers.black_point_instanced == 41);
    REQUIRE(casters.writers.white_point_instanced == 41);
    REQUIRE(casters.writers.skinned_player == 23);
    REQUIRE(casters.writers.vegetation == 6);
    REQUIRE(casters.writers.total == 111);
    REQUIRE(casters.writers.black_point_instanced + casters.writers.white_point_instanced +
                casters.writers.skinned_player + casters.writers.vegetation ==
            casters.writers.total);
    REQUIRE(casters.writers.provenance == JCProvenance::decoded);
    // The decoded caster kinds (§5.6): player, canopy, vegetation scatter,
    // agents, vehicles.
    REQUIRE(casters.kinds.size() == 5);
    REQUIRE(casters.kinds[0] == "player");
    REQUIRE(casters.kinds[1] == "canopy");
    REQUIRE(casters.kinds[2] == "vegetation_scatter");
    REQUIRE(casters.kinds[3] == "agent");
    REQUIRE(casters.kinds[4] == "vehicle");
    REQUIRE(casters.kinds_provenance == JCProvenance::decoded);
    // The native policy rules.
    REQUIRE(casters.base_mesh_only);
    REQUIRE(casters.light_frustum_cull);
    REQUIRE(casters.frustum_slack_m == Approx(1.0f));
    REQUIRE(casters.alpha_test_silhouette);
    REQUIRE(casters.native_depth_compare_regression);
    REQUIRE(casters.policy_provenance == JCProvenance::native);
    // No receiver depth compare (decoded); the native compare is a measured
    // regression - never promoted to decoded.
    REQUIRE_FALSE(casters.receiver_depth_compare);
    REQUIRE(jc_shadow_mask_plan().overlay.receiver_depth_compare == false);
}

TEST_CASE("shadow mask follow rule", "[shadow][plan]") {
    // §5.6 follow rule: whole 64 m cells from the captured eye; the captured
    // cell reproduces the matrix exactly; Y camera-height delta fallback (or
    // ground + captured offset).
    const JcShadowMaskFollowPlan &follow = jc_shadow_mask_plan().follow;
    REQUIRE(follow.cell_size_m == Approx(64.0f));
    REQUIRE(follow.captured_eye[0] == Approx(14803.628f));
    REQUIRE(follow.captured_eye[1] == Approx(123.680f));
    REQUIRE(follow.captured_eye[2] == Approx(-13790.794f));
    REQUIRE(follow.captured_centre[0] == Approx(14729.7539f));
    REQUIRE(follow.captured_centre[1] == Approx(66.9762f));
    REQUIRE(follow.captured_centre[2] == Approx(-13768.7523f));
    REQUIRE(follow.captured_cell_reproduces_matrix);
    REQUIRE(follow.captured_provenance == JCProvenance::decoded);
    // The captured eye returns the captured centre exactly.
    const std::array<float, 3> captured = jc_shadow_mask_follow_centre(follow.captured_eye);
    REQUIRE(captured[0] == Approx(follow.captured_centre[0]));
    REQUIRE(captured[1] == Approx(follow.captured_centre[1]));
    REQUIRE(captured[2] == Approx(follow.captured_centre[2]));
    // One cell over in X and Z, +10 m in Y (camera-height delta fallback).
    const std::array<float, 3> moved = jc_shadow_mask_follow_centre(
        {follow.captured_eye[0] + 64.0f, follow.captured_eye[1] + 10.0f,
         follow.captured_eye[2] - 64.0f});
    REQUIRE(moved[0] == Approx(follow.captured_centre[0] + 64.0f));
    REQUIRE(moved[1] == Approx(follow.captured_centre[1] + 10.0f));
    REQUIRE(moved[2] == Approx(follow.captured_centre[2] - 64.0f));
    // Inside the same cell the centre does not move in X/Z.
    const std::array<float, 3> same_cell = jc_shadow_mask_follow_centre(
        {follow.captured_eye[0] + 1.0f, follow.captured_eye[1], follow.captured_eye[2] + 1.0f});
    REQUIRE(same_cell[0] == Approx(follow.captured_centre[0]));
    REQUIRE(same_cell[2] == Approx(follow.captured_centre[2]));
    // Grounded path: ground under the shifted centre + the captured
    // centre-ground offset (reference_ground_y is the ground at the capture).
    const std::array<float, 3> grounded =
        jc_shadow_mask_follow_centre_grounded(follow.captured_eye, 70.0f, 60.0f);
    REQUIRE(grounded[1] == Approx(70.0f + (follow.captured_centre[1] - 60.0f)));
}

TEST_CASE("shadow mask sun match uses the native tolerance", "[shadow][plan]") {
    const std::array<float, 3> to_sun = jc_shadow_mask_sun_direction();
    REQUIRE(jc_shadow_mask_sun_matches(to_sun));
    // Any positive scale matches (the function normalizes).
    REQUIRE(jc_shadow_mask_sun_matches({to_sun[0] * 3.0f, to_sun[1] * 3.0f, to_sun[2] * 3.0f}));
    // The opposite direction never matches; nor does a zero vector.
    REQUIRE_FALSE(jc_shadow_mask_sun_matches({-to_sun[0], -to_sun[1], -to_sun[2]}));
    REQUIRE_FALSE(jc_shadow_mask_sun_matches({0.0f, 0.0f, 0.0f}));
    // A 0.1 deg tilt is inside the ~0.26 deg tolerance; 1 deg is outside.
    const JcShadowMaskBasis basis = jc_shadow_mask_light_basis();
    const auto tilted = [&](double degrees) {
        const double radians = degrees * 3.14159265358979323846 / 180.0;
        const float c = static_cast<float>(std::cos(radians));
        const float s = static_cast<float>(std::sin(radians));
        return std::array<float, 3>{
            to_sun[0] * c + basis.x_axis[0] * s,
            to_sun[1] * c + basis.x_axis[1] * s,
            to_sun[2] * c + basis.x_axis[2] * s,
        };
    };
    REQUIRE(jc_shadow_mask_sun_matches(tilted(0.1)));
    REQUIRE_FALSE(jc_shadow_mask_sun_matches(tilted(1.0)));
}

TEST_CASE("shadow mask overlay parameters are declared-only", "[shadow][plan]") {
    // §5.6 consumption: bilinear clamp-to-edge, no receiver compare,
    // 0.6 + 0.4*mask, SRCALPHA/INVSRCALPHA/ADD. jc_shadow_mask.gdshader is the
    // caster-side coverage write and declares only coverage_color.
    const JcShadowMaskOverlayPlan &overlay = jc_shadow_mask_plan().overlay;
    REQUIRE(overlay.family == "ProjectedShadowMask");
    REQUIRE(overlay.shader == "res://shaders/jc_shadow_mask.gdshader");
    REQUIRE(overlay.blend_policy == "opaque");
    REQUIRE(overlay.declared_uniforms.size() == 1);
    REQUIRE(overlay.declared_uniforms[0] == "coverage_color");
    REQUIRE(overlay.wanted_uniforms.size() == 1);
    REQUIRE(overlay.wanted_uniforms[0] == "coverage_color");
    REQUIRE(overlay.sample_channel == "r");
    REQUIRE(overlay.bilinear);
    REQUIRE(overlay.clamp_to_edge);
    REQUIRE_FALSE(overlay.receiver_depth_compare);
    REQUIRE(overlay.mask_term_base == Approx(0.6f));
    REQUIRE(overlay.mask_term_scale == Approx(0.4f));
    REQUIRE(overlay.overlay_blend == "SRCALPHA/INVSRCALPHA/ADD");
    REQUIRE_FALSE(overlay.note.empty());
}

TEST_CASE("shadow mask plan labels every section", "[shadow][plan]") {
    // Provenance discipline: every section carries its evidence label and a
    // note; decoded facts are never mixed with native wiring silently.
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    REQUIRE(plan.capture_provenance == JCProvenance::decoded);
    REQUIRE(plan.target.provenance == JCProvenance::decoded);
    REQUIRE(plan.casters.writers.provenance == JCProvenance::decoded);
    REQUIRE(plan.receiver.provenance == JCProvenance::decoded);
    REQUIRE(plan.light.direction_provenance == JCProvenance::decoded);
    REQUIRE(plan.light.basis.provenance == JCProvenance::native);
    REQUIRE(plan.projection.extent_provenance == JCProvenance::decoded);
    REQUIRE(plan.projection.mapping_provenance == JCProvenance::native);
    REQUIRE(plan.casters.kinds_provenance == JCProvenance::decoded);
    REQUIRE(plan.casters.policy_provenance == JCProvenance::native);
    REQUIRE(plan.follow.captured_provenance == JCProvenance::decoded);
    REQUIRE(plan.follow.composition_provenance == JCProvenance::native);
    REQUIRE(plan.overlay.provenance == JCProvenance::decoded);
    // Every section note is populated (no unlabelled evidence).
    REQUIRE_FALSE(plan.note.empty());
    REQUIRE_FALSE(plan.target.note.empty());
    REQUIRE_FALSE(plan.receiver.note.empty());
    REQUIRE_FALSE(plan.light.note.empty());
    REQUIRE_FALSE(plan.projection.note.empty());
    REQUIRE_FALSE(plan.casters.note.empty());
    REQUIRE_FALSE(plan.follow.note.empty());
    REQUIRE_FALSE(plan.overlay.note.empty());
    // No archive record for the mask: the plan says the corpus is empty.
    REQUIRE(std::string(plan.note).find("runtime render target") != std::string::npos);
}

TEST_CASE("shadow mask plan hash is deterministic and pinned", "[shadow][plan]") {
    const std::uint64_t first = jc_shadow_mask_plan_hash();
    const std::uint64_t second = jc_shadow_mask_plan_hash();
    REQUIRE(first == second);
    REQUIRE(first != 0u);
    // Change detector: any intentional plan edit updates this pin.
    REQUIRE(first == 0x744714f22b0378c9ULL);
}
