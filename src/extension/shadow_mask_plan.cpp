#include "extension/shadow_mask_plan.hpp"

#include "extension/terrain_material_plan.hpp" // jc_sky_light_basis (the shared look-at rule)

#include <cmath>
#include <cstring>
#include <string_view>

// ---------------------------------------------------------------------------
// W2.5 projected shadow-mask plan - pure implementation. Evidence:
// docs/decoding-reference.md section 5.6 (target 0x202623d0, receiver rows,
// c13, census, follow rule). The gdshader files are the decoded composition
// and are never touched here.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// Appends bytes to the FNV-1a state (the material_plan.cpp hash rule).
void fnv_append(std::uint64_t &hash, std::string_view bytes) noexcept {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

// Appends one little-endian u32 to the FNV-1a state.
void fnv_append_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    const std::uint8_t bytes[4] = {
        static_cast<std::uint8_t>(value),
        static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 24),
    };
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 4));
}

// Appends one little-endian i32 to the FNV-1a state.
void fnv_append_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    fnv_append_u32(hash, static_cast<std::uint32_t>(value));
}

// Appends one little-endian u64 to the FNV-1a state.
void fnv_append_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    fnv_append_u32(hash, static_cast<std::uint32_t>(value));
    fnv_append_u32(hash, static_cast<std::uint32_t>(value >> 32));
}

// Appends the raw bits of one float to the FNV-1a state.
void fnv_append_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

// Appends every element of a float array in order.
template <std::size_t N>
void fnv_append_floats(std::uint64_t &hash, const std::array<float, N> &values) noexcept {
    for (const float value : values) {
        fnv_append_f32(hash, value);
    }
}

// The decoded §5.6 to-sun direction c13 (the §5.2 terrain to-sun).
constexpr std::array<float, 3> kJcShadowToSun = {0.293697f, 0.813998f, 0.501149f};

// The exact captured receiver rows (§5.6): u, v, d.
constexpr std::array<std::array<float, 4>, 3> kJcShadowReceiverRows = {{
    {0.00361076f, 0.0f, -0.00211607f, -81.819f},
    {0.00148176f, -0.00189144f, 0.0025284f, 13.6147f},
    {-0.000693778f, -0.002126f, -0.00118383f, -5.28847f},
}};

// The decoded extents (§5.6).
constexpr float kJcShadowHalfWidth = 119.48848f;
constexpr float kJcShadowHalfHeight = 143.34969f;
constexpr float kJcShadowDepth = 395.26481f;

// The captured eye and box centre (§5.6 follow rule; frame-4230).
constexpr std::array<float, 3> kJcShadowCapturedEye = {14803.628f, 123.680f, -13790.794f};
constexpr std::array<float, 3> kJcShadowCapturedCentre = {14729.7539f, 66.9762f, -13768.7523f};

// The decoded 64 m terrain-detail LOD cell the follow rule snaps to (§5.6).
constexpr float kJcShadowCellSize = 64.0f;

// The native sun-match tolerance: the captured rows are exact for c13; the
// tolerance is the jcause remaster N10.33 rule (dot >= 0.99999, ~0.26 deg).
constexpr float kJcShadowSunMatchDot = 0.99999f;

// The unit c13 direction (double-precision length, float result).
std::array<float, 3> normalized_to_sun() noexcept {
    const double length = std::sqrt(static_cast<double>(kJcShadowToSun[0]) * kJcShadowToSun[0] +
                                    static_cast<double>(kJcShadowToSun[1]) * kJcShadowToSun[1] +
                                    static_cast<double>(kJcShadowToSun[2]) * kJcShadowToSun[2]);
    if (!(length > 0.0)) {
        return {0.0f, 0.0f, 0.0f};
    }
    return {static_cast<float>(kJcShadowToSun[0] / length),
            static_cast<float>(kJcShadowToSun[1] / length),
            static_cast<float>(kJcShadowToSun[2] / length)};
}

// One cell index of the follow rule (floor of the eye coordinate / 64).
std::int32_t shadow_cell(float coordinate) noexcept {
    return static_cast<std::int32_t>(
        std::floor(static_cast<double>(coordinate) / static_cast<double>(kJcShadowCellSize)));
}

// The plan singleton (all fields decoded unless the note says native).
const JcShadowMaskPlan &build_plan() noexcept {
    static const JcShadowMaskPlan kPlan = [] {
        JcShadowMaskPlan plan;

        plan.target.width = 1024;
        plan.target.height = 1024;
        plan.target.format = "X8R8G8B8";
        plan.target.godot_format = "RGBA8";
        plan.target.clear_color = {1.0f, 1.0f, 1.0f, 1.0f};
        plan.target.coverage_color = {0.0f, 0.0f, 0.0f};
        plan.target.coverage_color_white = {1.0f, 1.0f, 1.0f};
        plan.target.captured_white_fraction = 0.9957f;
        plan.target.captured_black_pixels = 1312;
        plan.target.captured_black_bbox = {15, 104, 836, 900};
        plan.target.captured_rgba_fnv = 0xa4d676b231cf48f2ULL;
        plan.target.provenance = JCProvenance::decoded;
        plan.target.note =
            "§5.6 captured target 0x202623d0: 1024^2 X8R8G8B8 cleared white; final "
            "99.57% white, 1,312 black pixels, bbox x15..836,y104..900, RGBA FNV "
            "0xa4d676b231cf48f2. The X channel has no D3D meaning; Godot lands on an "
            "RGBA8 SubViewport (native mapping).";

        plan.receiver.rows = kJcShadowReceiverRows;
        plan.receiver.row_lengths = {0.00836900752f, 0.00697594802f, 0.00252994946f};
        plan.receiver.full_extents_m = {238.941f, 286.699f, 395.203f};
        plan.receiver.half_extents_m = {kJcShadowHalfWidth, kJcShadowHalfHeight};
        plan.receiver.depth_span_m = kJcShadowDepth;
        plan.receiver.depth_axis_offset_deg = 2.67f;
        plan.receiver.addressing = "projected, linear, clamp-to-edge";
        plan.receiver.provenance = JCProvenance::decoded;
        plan.receiver.note =
            "§5.6 exact receiver UV rows (u, v, d): the terrain-shadow VS oT1 = "
            "dp4(r0, c9..c12), the projection itself, not a fit. Row lengths are "
            "1/half-extent for u/v and 1/depth for d (the documented full extents "
            "are 238.941/286.699/395.203). The depth axis "
            "differs from c13 by 2.67 deg: use the exact rows, not the earlier "
            "2.5-degree roll fit. One bilinear clamp-to-edge tap, no receiver compare.";

        plan.light.to_sun = kJcShadowToSun;
        plan.light.basis = jc_shadow_mask_light_basis();
        plan.light.direction_provenance = JCProvenance::decoded;
        plan.light.note = "§5.6 c13 to-sun (decoded; equals the §5.2 terrain to-sun). The "
                          "right-handed look-at basis is native wiring; the receiver depth row is "
                          "2.67 deg off c13 (decoded discrepancy, reported not fixed).";

        plan.projection.half_width_m = kJcShadowHalfWidth;
        plan.projection.half_height_m = kJcShadowHalfHeight;
        plan.projection.depth_span_m = kJcShadowDepth;
        plan.projection.ortho_size_m = 2.0f * kJcShadowHalfHeight;
        plan.projection.ortho_aspect = kJcShadowHalfWidth / kJcShadowHalfHeight;
        plan.projection.eye_distance_m = kJcShadowDepth * 0.5f;
        plan.projection.near_m = 1.0f;
        plan.projection.far_m = 1.0f + kJcShadowDepth;
        plan.projection.extent_provenance = JCProvenance::decoded;
        plan.projection.mapping_provenance = JCProvenance::native;
        plan.projection.note =
            "§5.6 extents/half extents/depth are decoded; the Godot Camera3D "
            "mapping is native: orthographic `size` is the vertical extent "
            "(2*143.34969), a square viewport projects square, so the u axis is "
            "squeezed to half_width/half_height by a caster-root scale along the "
            "light x axis; the eye sits depth/2 from the centre along +to_sun; "
            "near = 1 m guard, far = near + depth.";

        plan.casters.kinds = {"player", "canopy", "vegetation_scatter", "agent", "vehicle"};
        plan.casters.writers.black_point_instanced = 41;
        plan.casters.writers.white_point_instanced = 41;
        plan.casters.writers.skinned_player = 23;
        plan.casters.writers.vegetation = 6;
        plan.casters.writers.total = 111;
        plan.casters.writers.provenance = JCProvenance::decoded;
        plan.casters.writers.note =
            "§5.6 captured writers: 41 black + 41 white point-instanced, 23 skinned "
            "player, 6 vegetation = 111.";
        plan.casters.base_mesh_only = true;
        plan.casters.light_frustum_cull = true;
        plan.casters.frustum_slack_m = 1.0f;
        plan.casters.receiver_depth_compare = false;
        plan.casters.native_depth_compare_regression = true;
        plan.casters.alpha_test_silhouette = true;
        plan.casters.kinds_provenance = JCProvenance::decoded;
        plan.casters.policy_provenance = JCProvenance::native;
        plan.casters.note =
            "§5.6 caster list decoded (player, canopy, native vegetation scatter, "
            "agents, vehicles); native policy: base mesh not async LOD, light-frustum "
            "cull of the transformed AABB with 1 m slack, alpha-test silhouette "
            "(remaster shadow.frag), and NO receiver depth compare (the native "
            "compare against terrain self-shadow is a measured regression). Native "
            "caster positions are not the original tree table.";

        plan.follow.cell_size_m = kJcShadowCellSize;
        plan.follow.captured_eye = kJcShadowCapturedEye;
        plan.follow.captured_centre = kJcShadowCapturedCentre;
        plan.follow.captured_cell_reproduces_matrix = true;
        plan.follow.sun_match_dot = kJcShadowSunMatchDot;
        plan.follow.captured_provenance = JCProvenance::decoded;
        plan.follow.composition_provenance = JCProvenance::native;
        plan.follow.note = "§5.6 follow rule: X/Z translate by whole 64 m cells from the "
                           "frame-4230 eye (14803.628,123.680,-13790.794); Y = ground under the "
                           "shifted centre + captured centre-ground offset, camera-height delta as "
                           "fallback; captured extents/depth/receiver rows retained while the sun "
                           "matches; the captured cell reproduces the matrix exactly.";

        plan.overlay.family = "ProjectedShadowMask";
        plan.overlay.shader = "res://shaders/jc_shadow_mask.gdshader";
        plan.overlay.blend_policy = "opaque";
        plan.overlay.declared_uniforms = {"coverage_color"};
        plan.overlay.wanted_uniforms = {"coverage_color"};
        plan.overlay.sample_channel = "r";
        plan.overlay.bilinear = true;
        plan.overlay.clamp_to_edge = true;
        plan.overlay.receiver_depth_compare = false;
        plan.overlay.mask_term_base = 0.6f;
        plan.overlay.mask_term_scale = 0.4f;
        plan.overlay.overlay_blend = "SRCALPHA/INVSRCALPHA/ADD";
        plan.overlay.provenance = JCProvenance::decoded;
        plan.overlay.note =
            "§5.6 mask consumption: one bilinear clamp-to-edge tap (channel .r), no "
            "receiver compare, RGB term 0.6 + 0.4*mask (c4.w / -c5.w), overlay blend "
            "SRCALPHA/INVSRCALPHA/ADD. jc_shadow_mask.gdshader is the caster-side "
            "coverage write and declares only coverage_color (no sampler): the "
            "consumer tap is deferred to the terrain-detail overlay wiring.";

        plan.capture_provenance = JCProvenance::decoded;
        plan.note = "§5.6 projected shadow mask. No archive record exists for the mask: the "
                    "captured target 0x202623d0 is a runtime render target, so there is no "
                    "corpus test (reported).";
        return plan;
    }();
    return kPlan;
}

} // namespace

const JcShadowMaskPlan &jc_shadow_mask_plan() noexcept {
    return build_plan();
}

std::array<float, 3> jc_shadow_mask_sun_direction() noexcept {
    return normalized_to_sun();
}

JcShadowMaskBasis jc_shadow_mask_light_basis() noexcept {
    // Reuse the shared look-at rule (the §5.10 basis construction): +Z along
    // the given direction, x = normalize(cross(+Y, z)) with a +X fallback,
    // y = cross(z, x). Here the direction is the DECODED §5.6 c13, so the
    // direction is decoded while the construction is native.
    const JcSkyLightBasis shared = jc_sky_light_basis(jc_shadow_mask_sun_direction());
    JcShadowMaskBasis basis;
    basis.x_axis = shared.x_axis;
    basis.y_axis = shared.y_axis;
    basis.z_axis = shared.z_axis;
    basis.provenance = JCProvenance::native;
    basis.note = "native look-at construction over the decoded §5.6 c13: +Z = to_sun, "
                 "x = normalize(cross(+Y, z)), y = cross(z, x); right-handed, "
                 "orthonormal (Godot Camera3D looks along -Z, so its view is -to_sun, "
                 "sun -> scene).";
    return basis;
}

bool jc_shadow_mask_sun_matches(std::array<float, 3> to_sun) noexcept {
    const double length = std::sqrt(static_cast<double>(to_sun[0]) * to_sun[0] +
                                    static_cast<double>(to_sun[1]) * to_sun[1] +
                                    static_cast<double>(to_sun[2]) * to_sun[2]);
    if (!(length > 1e-6)) {
        return false; // never a match (defensive; no NaN)
    }
    const std::array<float, 3> decoded = normalized_to_sun();
    const double dot = (static_cast<double>(to_sun[0]) / length) * decoded[0] +
                       (static_cast<double>(to_sun[1]) / length) * decoded[1] +
                       (static_cast<double>(to_sun[2]) / length) * decoded[2];
    return dot >= static_cast<double>(kJcShadowSunMatchDot);
}

std::array<float, 3> jc_shadow_mask_receiver_uv(std::array<float, 3> world) noexcept {
    std::array<float, 3> out = {};
    for (std::size_t row = 0; row < kJcShadowReceiverRows.size(); ++row) {
        const std::array<float, 4> &r = kJcShadowReceiverRows[row];
        out[row] = r[0] * world[0] + r[1] * world[1] + r[2] * world[2] + r[3];
    }
    return out;
}

std::array<float, 3>
jc_shadow_mask_receiver_uv_translated(std::array<float, 3> world,
                                      std::array<float, 3> box_delta) noexcept {
    // Moving the box by delta is the captured matrix evaluated at world-delta
    // (the jcause remaster translate_decoded_shadow_mask identity).
    return jc_shadow_mask_receiver_uv(
        {world[0] - box_delta[0], world[1] - box_delta[1], world[2] - box_delta[2]});
}

std::array<float, 3> jc_shadow_mask_follow_centre(std::array<float, 3> eye) noexcept {
    const std::int32_t delta_x = shadow_cell(eye[0]) - shadow_cell(kJcShadowCapturedEye[0]);
    const std::int32_t delta_z = shadow_cell(eye[2]) - shadow_cell(kJcShadowCapturedEye[2]);
    return {kJcShadowCapturedCentre[0] + static_cast<float>(delta_x) * kJcShadowCellSize,
            kJcShadowCapturedCentre[1] + (eye[1] - kJcShadowCapturedEye[1]),
            kJcShadowCapturedCentre[2] + static_cast<float>(delta_z) * kJcShadowCellSize};
}

std::array<float, 3> jc_shadow_mask_follow_centre_grounded(std::array<float, 3> eye, float ground_y,
                                                           float reference_ground_y) noexcept {
    std::array<float, 3> centre = jc_shadow_mask_follow_centre(eye);
    centre[1] = ground_y + (kJcShadowCapturedCentre[1] - reference_ground_y);
    return centre;
}

std::array<float, 3> jc_shadow_mask_camera_position(std::array<float, 3> centre) noexcept {
    const std::array<float, 3> to_sun = normalized_to_sun();
    const float distance = kJcShadowDepth * 0.5f;
    return {centre[0] + to_sun[0] * distance, centre[1] + to_sun[1] * distance,
            centre[2] + to_sun[2] * distance};
}

std::uint64_t jc_shadow_mask_plan_hash() noexcept {
    const JcShadowMaskPlan &plan = jc_shadow_mask_plan();
    std::uint64_t hash = 0xcbf29ce484222325ULL;

    // Target.
    fnv_append_u32(hash, plan.target.width);
    fnv_append_u32(hash, plan.target.height);
    fnv_append(hash, plan.target.format);
    fnv_append(hash, plan.target.godot_format);
    fnv_append_floats(hash, plan.target.clear_color);
    fnv_append_floats(hash, plan.target.coverage_color);
    fnv_append_floats(hash, plan.target.coverage_color_white);
    fnv_append_f32(hash, plan.target.captured_white_fraction);
    fnv_append_i32(hash, plan.target.captured_black_pixels);
    for (const std::int32_t value : plan.target.captured_black_bbox) {
        fnv_append_i32(hash, value);
    }
    fnv_append_u64(hash, plan.target.captured_rgba_fnv);

    // Receiver.
    for (const std::array<float, 4> &row : plan.receiver.rows) {
        fnv_append_floats(hash, row);
    }
    fnv_append_floats(hash, plan.receiver.row_lengths);
    fnv_append_floats(hash, plan.receiver.full_extents_m);
    fnv_append_floats(hash, plan.receiver.half_extents_m);
    fnv_append_f32(hash, plan.receiver.depth_span_m);
    fnv_append_f32(hash, plan.receiver.depth_axis_offset_deg);
    fnv_append(hash, plan.receiver.addressing);

    // Light.
    fnv_append_floats(hash, plan.light.to_sun);
    fnv_append_floats(hash, plan.light.basis.x_axis);
    fnv_append_floats(hash, plan.light.basis.y_axis);
    fnv_append_floats(hash, plan.light.basis.z_axis);

    // Projection.
    fnv_append_f32(hash, plan.projection.half_width_m);
    fnv_append_f32(hash, plan.projection.half_height_m);
    fnv_append_f32(hash, plan.projection.depth_span_m);
    fnv_append_f32(hash, plan.projection.ortho_size_m);
    fnv_append_f32(hash, plan.projection.ortho_aspect);
    fnv_append_f32(hash, plan.projection.eye_distance_m);
    fnv_append_f32(hash, plan.projection.near_m);
    fnv_append_f32(hash, plan.projection.far_m);

    // Casters.
    for (const std::string_view kind : plan.casters.kinds) {
        fnv_append(hash, kind);
    }
    fnv_append_i32(hash, plan.casters.writers.black_point_instanced);
    fnv_append_i32(hash, plan.casters.writers.white_point_instanced);
    fnv_append_i32(hash, plan.casters.writers.skinned_player);
    fnv_append_i32(hash, plan.casters.writers.vegetation);
    fnv_append_i32(hash, plan.casters.writers.total);
    fnv_append_u32(hash, plan.casters.base_mesh_only ? 1u : 0u);
    fnv_append_u32(hash, plan.casters.light_frustum_cull ? 1u : 0u);
    fnv_append_f32(hash, plan.casters.frustum_slack_m);
    fnv_append_u32(hash, plan.casters.receiver_depth_compare ? 1u : 0u);
    fnv_append_u32(hash, plan.casters.native_depth_compare_regression ? 1u : 0u);
    fnv_append_u32(hash, plan.casters.alpha_test_silhouette ? 1u : 0u);

    // Follow.
    fnv_append_f32(hash, plan.follow.cell_size_m);
    fnv_append_floats(hash, plan.follow.captured_eye);
    fnv_append_floats(hash, plan.follow.captured_centre);
    fnv_append_u32(hash, plan.follow.captured_cell_reproduces_matrix ? 1u : 0u);
    fnv_append_f32(hash, plan.follow.sun_match_dot);

    // Overlay.
    fnv_append(hash, plan.overlay.family);
    fnv_append(hash, plan.overlay.shader);
    fnv_append(hash, plan.overlay.blend_policy);
    for (const std::string_view name : plan.overlay.declared_uniforms) {
        fnv_append(hash, name);
    }
    for (const std::string_view name : plan.overlay.wanted_uniforms) {
        fnv_append(hash, name);
    }
    fnv_append(hash, plan.overlay.sample_channel);
    fnv_append_u32(hash, plan.overlay.bilinear ? 1u : 0u);
    fnv_append_u32(hash, plan.overlay.clamp_to_edge ? 1u : 0u);
    fnv_append_u32(hash, plan.overlay.receiver_depth_compare ? 1u : 0u);
    fnv_append_f32(hash, plan.overlay.mask_term_base);
    fnv_append_f32(hash, plan.overlay.mask_term_scale);
    fnv_append(hash, plan.overlay.overlay_blend);

    return hash;
}

} // namespace just_godot
