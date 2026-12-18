#include "runtime/hud_layout.hpp"

#include <cmath>
#include <cstring>
#include <utility>

// STEP 12 part 3 (2026-12-18) — MINIMAP RUNTIME TILE BAKE: investigated,
// verdict NOT DECODABLE; the labelled ramp+raster+roads equivalent
// (decoding-reference 6.4) is kept unchanged.  Evidence:
//  - `decoded` (composition scaffolding only): the guest base is 64
//    runtime render-target tiles, 8x8 of 512^2, one per 4096 m cell,
//    drawn by DrawMap 0x751c30 as heading-rotated quads with an
//    island-bounds ocean/mask fallback (jcause-rework m79;
//    decoding-reference 6.2).  The decoded zoom curve is shipped here
//    (JcMinimapZoom); the grid/quad scaffolding stays a render-layer
//    deferral (header contract above).
//  - `unknown` (tile content): the bake behind the renderer manager
//    [0xd4d3d8] (0x520060/0x520180/0x520110) — top-down terrain pass vs
//    CPU splat, resolution, refresh — was never traced (m79 "Remaining
//    gaps"; the recommended M80 does not exist; decoding-reference 6.2
//    "remain unknown" and 12.13).
//  - Not stored: the full 3,309-container SARC census (m76) finds no
//    tile candidate — hud_minimap_raster.dds (8x64) is a gradient strip
//    and map_ocean.dds a single colour; the guest exe carries only the
//    mask + ocean DDS names.
// A tile path filled from decoded data would be a fabricated bake, not
// the guest mechanism, and GPU render-target work is deferred (step 12).
// No tile path is implemented here; do not fabricate one.

namespace just_godot {
namespace {

JCError make_hud_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "hud_layout";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- canonical hash helpers (FNV-1a, plan 9.3; same rules as entity_registry)
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u8(std::uint64_t &hash, std::uint8_t value) noexcept {
    mix_byte(hash, value);
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(value));
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

// Doubles mix their IEEE-754 bit patterns: identical finite double inputs
// produce identical hashes (callers must keep inputs finite; the builder
// validates).
void mix_f64(std::uint64_t &hash, double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u64(hash, bits);
}

// Per-component pixel rounding (native transform; see the header contract).
std::int32_t round_px(double value) noexcept {
    return static_cast<std::int32_t>(std::lround(value));
}

} // namespace

// --- layout primitives ------------------------------------------------------

JCResult<JcRect> norm_rect_to_px(JcNormRect rect, JcViewport viewport) {
    if (viewport.width <= 0 || viewport.height <= 0) {
        return JCResult<JcRect>::err(
            make_hud_error(JCErrorCode::invalid_argument, "viewport dimensions must be positive"));
    }
    if (!std::isfinite(rect.x) || !std::isfinite(rect.y) || !std::isfinite(rect.w) ||
        !std::isfinite(rect.h) || rect.w < 0.0 || rect.h < 0.0) {
        return JCResult<JcRect>::err(
            make_hud_error(JCErrorCode::invalid_argument,
                           "normalized rect components must be finite with non-negative "
                           "size"));
    }
    JcRect px;
    px.x = round_px(rect.x * static_cast<double>(viewport.width));
    px.y = round_px(rect.y * static_cast<double>(viewport.height));
    px.w = round_px(rect.w * static_cast<double>(viewport.width));
    px.h = round_px(rect.h * static_cast<double>(viewport.height));
    return JCResult<JcRect>::ok(px);
}

const JcHudPanels &hud_panels_640x360() noexcept {
    // `decoded` (decoding-reference 6.6): action, subtitle, combat, objective
    // at 640x360, absolute pixels.
    static const JcHudPanels panels{
        JcRect{360, 292, 272, 52}, // action
        JcRect{368, 192, 240, 92}, // subtitle
        JcRect{16, 232, 336, 112}, // combat
        JcRect{16, 16, 404, 92},   // objective
    };
    return panels;
}

const JcHudPanels &hud_panels_1280x720() noexcept {
    // `decoded` (decoding-reference 6.6): action, subtitle, combat, objective
    // at 1280x720, absolute pixels.
    static const JcHudPanels panels{
        JcRect{700, 618, 408, 78},  // action
        JcRect{552, 498, 678, 108}, // subtitle
        JcRect{24, 528, 504, 168},  // combat
        JcRect{24, 24, 606, 138},   // objective
    };
    return panels;
}

// --- glyph size factors ------------------------------------------------------

std::int32_t glyph_px(double factor, std::int32_t rect_w_px) noexcept {
    if (rect_w_px <= 0) {
        return 0;
    }
    return round_px(factor * static_cast<double>(rect_w_px));
}

// --- minimap zoom -------------------------------------------------------------

JcMinimapZoom::JcMinimapZoom(double z) noexcept : z_(std::isfinite(z) ? z : 0.5) {}

double JcMinimapZoom::target_zoom(double hspeed) noexcept {
    // `decoded` (decoding-reference 6.3):
    // target = clamp(1.3 - (horizontal_speed - 3)/20, 0.3, 1.3)
    const double target = 1.3 - (hspeed - 3.0) / 20.0;
    if (target < 0.3) {
        return 0.3;
    }
    if (target > 1.3) {
        return 1.3;
    }
    return target;
}

double JcMinimapZoom::map_radius_m(double z, double rect_w_norm) noexcept {
    // `decoded` (decoding-reference 6.3): radius = (rect_width/2) * 4096 / z
    // with rect_width normalized.
    return (rect_w_norm / 2.0) * 4096.0 / z;
}

double JcMinimapZoom::step(double hspeed, double dt) noexcept {
    // `decoded` (decoding-reference 6.3), applied verbatim — no post-step
    // clamp (the decoded text shows none; see the class contract):
    // z += (target - z) * dt * (target > z ? 1.2 : 0.1)
    const double target = target_zoom(hspeed);
    const double rate = target > z_ ? 1.2 : 0.1;
    z_ += (target - z_) * dt * rate;
    return z_;
}

// --- marker projection ---------------------------------------------------------

void project_map_offset(double dx, double dz, double heading, double radius,
                        JcMapOrientation orientation, double &rel_x, double &rel_y) noexcept {
    if (orientation == JcMapOrientation::north_up) {
        // `native`: the decoded scale without rotation (north-up map).
        rel_x = dx / radius;
        rel_y = dz / radius;
        return;
    }
    // `decoded` (decoding-reference 6.3), native heading-up:
    // rel_x = (-dx*cos(h) + dz*sin(h)) / radius
    // rel_y = ( dx*sin(h) + dz*cos(h)) / radius
    const double c = std::cos(heading);
    const double s = std::sin(heading);
    rel_x = (-dx * c + dz * s) / radius;
    rel_y = (dx * s + dz * c) / radius;
}

JcMarkerPass project_markers(std::span<const JcMapMarker> markers, double player_x, double player_z,
                             double heading, double radius, JcMapOrientation orientation) {
    JcMarkerPass pass;
    pass.placed.reserve(markers.size());
    for (const JcMapMarker &marker : markers) {
        if (!std::isfinite(marker.x) || !std::isfinite(marker.z)) {
            // Non-finite marker coordinates are never placed.
            ++pass.skipped;
            continue;
        }
        double rel_x = 0.0;
        double rel_y = 0.0;
        project_map_offset(marker.x - player_x, marker.z - player_z, heading, radius, orientation,
                           rel_x, rel_y);
        if (!std::isfinite(rel_x) || !std::isfinite(rel_y)) {
            // Non-finite projection (bad radius/heading/player input): never
            // placed.
            ++pass.skipped;
            continue;
        }
        const double len_sq = rel_x * rel_x + rel_y * rel_y;
        if (len_sq <= 1.0) {
            // Inside the radius: pass through unchanged.
            pass.placed.push_back(
                JcProjectedMarker{marker.icon_id, marker.kind, rel_x, rel_y, false});
            continue;
        }
        if (marker.kind == JcMarkerKind::interest) {
            // `decoded` (decoding-reference 6.5): others outside the radius
            // are skipped.
            ++pass.skipped;
            continue;
        }
        // `decoded` policy (objective clamps to edge) with `native` geometry:
        // radial pull-back onto the unit circle (see the header contract).
        const double len = std::sqrt(len_sq);
        pass.placed.push_back(
            JcProjectedMarker{marker.icon_id, marker.kind, rel_x / len, rel_y / len, true});
    }
    return pass;
}

void marker_rel_to_px(const JcRect &rect, double rel_x, double rel_y, std::int32_t &px_x,
                      std::int32_t &px_y) noexcept {
    // `native`: rel (0,0) -> rect centre, rel +-1 -> rect edge pixels.
    px_x = rect.x + round_px((rel_x + 1.0) * 0.5 * static_cast<double>(rect.w - 1));
    px_y = rect.y + round_px((rel_y + 1.0) * 0.5 * static_cast<double>(rect.h - 1));
}

double player_chevron_angle(double heading, JcMapOrientation orientation) noexcept {
    // `decoded` policy (decoding-reference 6.5): up in heading-up, yaw-rotated
    // in north-up. `native` angle convention: 0 = up.
    return orientation == JcMapOrientation::north_up ? heading : 0.0;
}

JcCompass compass_geometry(const JcRect &rect, double heading) noexcept {
    JcCompass compass;
    compass.disc_diameter_px = glyph_px(kCompassDiscWFactor, rect.w);
    compass.arrow_length_px = glyph_px(kCompassArrowWFactor, rect.w);
    // `native`: the disc is inscribed at the rect's bottom-right corner (the
    // decoded text fixes "bottom-right" but no inset; none is applied).
    const std::int32_t radius_px = compass.disc_diameter_px / 2;
    compass.disc_center_x = rect.x + rect.w - radius_px;
    compass.disc_center_y = rect.y + rect.h - radius_px;
    // `decoded` (decoding-reference 6.5): north_sx = -sin(h), north_sy =
    // cos(h). Screen-space y flipping is the render layer's job (deferred).
    compass.north_sx = -std::sin(heading);
    compass.north_sy = std::cos(heading);
    return compass;
}

// --- altitude meter -------------------------------------------------------------

JcAltitude altitude_state(bool player_active, double player_y, double ground_height) noexcept {
    JcAltitude state;
    // `decoded` (decoding-reference 6.5): hidden without an active player.
    state.visible = player_active && std::isfinite(player_y) && std::isfinite(ground_height);
    if (!state.visible) {
        return state;
    }
    // `decoded`: AGL = max(0, player.y - ground_height); white fill rises
    // clamp(AGL/full_scale, 0, 1) with full_scale 1000 (inferred).
    const double agl = std::max(0.0, player_y - ground_height);
    state.agl = agl;
    const double fill = agl / kAltitudeFullScale;
    state.fill_fraction = fill < 0.0 ? 0.0 : (fill > 1.0 ? 1.0 : fill);
    return state;
}

// --- composed HUD frame + canonical hash ------------------------------------------

JCResult<JcHudState> build_hud_state(const JcHudInput &input) {
    if (input.viewport.width <= 0 || input.viewport.height <= 0) {
        return JCResult<JcHudState>::err(
            make_hud_error(JCErrorCode::invalid_argument, "viewport dimensions must be positive"));
    }
    if (!std::isfinite(input.zoom_z) || input.zoom_z <= 0.0) {
        return JCResult<JcHudState>::err(
            make_hud_error(JCErrorCode::invalid_argument, "zoom_z must be finite and positive"));
    }
    if (!std::isfinite(input.heading) || !std::isfinite(input.player_x) ||
        !std::isfinite(input.player_z)) {
        return JCResult<JcHudState>::err(make_hud_error(
            JCErrorCode::invalid_argument, "heading and player position must be finite"));
    }
    for (const JcMapMarker &marker : input.markers) {
        if (!std::isfinite(marker.x) || !std::isfinite(marker.z)) {
            return JCResult<JcHudState>::err(
                make_hud_error(JCErrorCode::invalid_argument, "marker coordinates must be finite"));
        }
    }
    if (input.altitude_player_active &&
        (!std::isfinite(input.player_y) || !std::isfinite(input.ground_height))) {
        return JCResult<JcHudState>::err(make_hud_error(
            JCErrorCode::invalid_argument, "altitude inputs must be finite when the meter is "
                                           "active"));
    }
    const JCResult<JcRect> rect = norm_rect_to_px(kCguiMiniMapNormRect, input.viewport);
    if (!rect.has_value()) {
        // Unreachable (the viewport was validated above); propagated anyway.
        return JCResult<JcHudState>::err(rect.error());
    }
    JcHudState state;
    state.viewport = input.viewport;
    state.minimap_px = rect.value();
    state.zoom_z = input.zoom_z;
    state.markers = project_markers(input.markers, input.player_x, input.player_z, input.heading,
                                    JcMinimapZoom::map_radius_m(input.zoom_z), input.orientation);
    state.altitude =
        altitude_state(input.altitude_player_active, input.player_y, input.ground_height);
    return JCResult<JcHudState>::ok(std::move(state));
}

std::uint64_t hud_state_hash(const JcHudState &state) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_i32(hash, state.viewport.width);
    mix_i32(hash, state.viewport.height);
    mix_i32(hash, state.minimap_px.x);
    mix_i32(hash, state.minimap_px.y);
    mix_i32(hash, state.minimap_px.w);
    mix_i32(hash, state.minimap_px.h);
    mix_f64(hash, state.zoom_z);
    mix_u64(hash, static_cast<std::uint64_t>(state.markers.skipped));
    // Canonical order: placed markers in input (span) order — there is no
    // hash-container iteration anywhere (plan 9.3).
    for (const JcProjectedMarker &marker : state.markers.placed) {
        mix_u32(hash, marker.icon_id);
        mix_u8(hash, static_cast<std::uint8_t>(marker.kind));
        mix_u8(hash, marker.clamped ? 1 : 0);
        mix_f64(hash, marker.rel_x);
        mix_f64(hash, marker.rel_y);
    }
    mix_u8(hash, state.altitude.visible ? 1 : 0);
    mix_f64(hash, state.altitude.agl);
    mix_f64(hash, state.altitude.fill_fraction);
    return hash;
}

} // namespace just_godot
