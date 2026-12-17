// HUD + minimap layout/zoom/projection tests (docs/next-steps.md step 5,
// HUD + MINIMAP M7; src/runtime/hud_layout.hpp). Synthetic inputs only — no
// corpus, no Godot, no wall clock, no randomness, no original assets. Covers:
// the decoded normalized->pixel rect transform (the (559,5,72,77) @ 640x480
// decoded target plus a 1280x720 value), the decoded panel rects at the two
// decoded resolutions, the decoded zoom curve (target clamp, convergence
// toward the target, the fast-approach/slow-retreat asymmetry and the radius
// formula — the recovered-state z values stay a fidelity target that needs
// the original's hspeed sequences), marker projection (heading-up decoded
// formula + raster inverse round trip, north-up, clamp-to-edge for
// objectives, skip policy for others, player centring), compass/north-arrow
// geometry, the altitude AGL/fill formulas and the canonical state-hash
// determinism gates.
#include "runtime/hud_layout.hpp"

#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <string>
#include <vector>

using Catch::Approx;
using namespace just_godot;

TEST_CASE("minimap normalized rect maps to the decoded pixels at 640x480") {
    // `decoded` target (decoding-reference 6.1): (559,5,72,77) at 640x480.
    const JCResult<JcRect> rect = norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{640, 480});
    REQUIRE(rect.has_value());
    REQUIRE(rect.value().x == 559);
    REQUIRE(rect.value().y == 5);
    REQUIRE(rect.value().w == 72);
    REQUIRE(rect.value().h == 77);
}

TEST_CASE("minimap normalized rect transforms at 1280x720") {
    // No decoded pixel target exists at 1280x720; the normalized transform is
    // resolution-independent: 0.874*1280 -> 1119, 0.00995*720 -> 7,
    // 0.112*1280 -> 143, 0.16*720 -> 115 (per-component rounding).
    const JCResult<JcRect> rect = norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{1280, 720});
    REQUIRE(rect.has_value());
    REQUIRE(rect.value().x == 1119);
    REQUIRE(rect.value().y == 7);
    REQUIRE(rect.value().w == 143);
    REQUIRE(rect.value().h == 115);
}

TEST_CASE("altitude meter rect transforms from its decoded normalized form") {
    // `decoded` normalized rect (decoding-reference 6.5); the pixel value is
    // derived through the same transform (no decoded pixel target).
    const JCResult<JcRect> rect = norm_rect_to_px(kCguiAltitudeMeterNormRect, JcViewport{640, 480});
    REQUIRE(rect.has_value());
    REQUIRE(rect.value().x == 533);
    REQUIRE(rect.value().y == 7);
    REQUIRE(rect.value().w == 9);
    REQUIRE(rect.value().h == 56);
}

TEST_CASE("rect transform rejects invalid viewport and rect inputs") {
    REQUIRE_FALSE(norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{0, 480}).has_value());
    REQUIRE_FALSE(norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{640, 0}).has_value());
    REQUIRE_FALSE(norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{-5, 480}).has_value());
    const JcNormRect negative_width{0.1, 0.1, -0.2, 0.1};
    REQUIRE_FALSE(norm_rect_to_px(negative_width, JcViewport{640, 480}).has_value());
    const JcNormRect nan_rect{std::nan(""), 0.1, 0.1, 0.1};
    REQUIRE_FALSE(norm_rect_to_px(nan_rect, JcViewport{640, 480}).has_value());
    const JCResult<JcRect> failed = norm_rect_to_px(kCguiMiniMapNormRect, JcViewport{0, 480});
    REQUIRE(failed.error().code == JCErrorCode::invalid_argument);
    REQUIRE(std::string(failed.error().source) == "hud_layout");
}

TEST_CASE("panel rects expose the decoded constants at both resolutions") {
    // `decoded` (decoding-reference 6.6): action, subtitle, combat, objective.
    const JcHudPanels &low = hud_panels_640x360();
    REQUIRE(low.action.x == 360);
    REQUIRE(low.action.y == 292);
    REQUIRE(low.action.w == 272);
    REQUIRE(low.action.h == 52);
    REQUIRE(low.subtitle.x == 368);
    REQUIRE(low.subtitle.y == 192);
    REQUIRE(low.subtitle.w == 240);
    REQUIRE(low.subtitle.h == 92);
    REQUIRE(low.combat.x == 16);
    REQUIRE(low.combat.y == 232);
    REQUIRE(low.combat.w == 336);
    REQUIRE(low.combat.h == 112);
    REQUIRE(low.objective.x == 16);
    REQUIRE(low.objective.y == 16);
    REQUIRE(low.objective.w == 404);
    REQUIRE(low.objective.h == 92);

    const JcHudPanels &high = hud_panels_1280x720();
    REQUIRE(high.action.x == 700);
    REQUIRE(high.action.y == 618);
    REQUIRE(high.action.w == 408);
    REQUIRE(high.action.h == 78);
    REQUIRE(high.subtitle.x == 552);
    REQUIRE(high.subtitle.y == 498);
    REQUIRE(high.subtitle.w == 678);
    REQUIRE(high.subtitle.h == 108);
    REQUIRE(high.combat.x == 24);
    REQUIRE(high.combat.y == 528);
    REQUIRE(high.combat.w == 504);
    REQUIRE(high.combat.h == 168);
    REQUIRE(high.objective.x == 24);
    REQUIRE(high.objective.y == 24);
    REQUIRE(high.objective.w == 606);
    REQUIRE(high.objective.h == 138);
}

TEST_CASE("font names are the decoded constants") {
    REQUIRE(std::string(kFontHudMedium) == "font_hud_medium");
    REQUIRE(std::string(kFontPdaSmall) == "font_pda_small");
    REQUIRE(std::string(kFontHudMedium) != std::string(kFontPdaSmall));
}

TEST_CASE("zoom target curve matches the decoded clamp formula") {
    // `decoded`: target = clamp(1.3 - (hspeed - 3)/20, 0.3, 1.3).
    REQUIRE(JcMinimapZoom::target_zoom(3.0) == Approx(1.3));
    REQUIRE(JcMinimapZoom::target_zoom(0.0) == Approx(1.3)); // 1.45 clamped
    REQUIRE(JcMinimapZoom::target_zoom(13.0) == Approx(0.8));
    REQUIRE(JcMinimapZoom::target_zoom(23.0) == Approx(0.3));
    REQUIRE(JcMinimapZoom::target_zoom(100.0) == Approx(0.3)); // clamped low
    REQUIRE(JcMinimapZoom::target_zoom(-10.0) == Approx(1.3)); // clamped high
}

TEST_CASE("zoom converges toward the target with the decoded asymmetry") {
    // Fast approach (target > z uses 1.2): from the decoded ctor default
    // 0.5 toward target 1.3 (hspeed 3).
    JcMinimapZoom zoom;
    REQUIRE(zoom.z() == Approx(0.5));
    double previous = zoom.z();
    for (int i = 0; i < 600; ++i) {
        const double next = zoom.step(3.0, 1.0 / 60.0);
        REQUIRE(next >= previous); // monotone approach
        previous = next;
    }
    REQUIRE(std::abs(zoom.z() - 1.3) < 1e-4);

    // Slow retreat (target < z uses 0.1): toward target 0.3 (hspeed 200).
    JcMinimapZoom retreat;
    previous = retreat.z();
    for (int i = 0; i < 600; ++i) {
        const double next = retreat.step(200.0, 1.0 / 60.0);
        REQUIRE(next <= previous); // monotone retreat
        previous = next;
    }
    REQUIRE(retreat.z() > 0.3);  // never crosses the low clamp
    REQUIRE(retreat.z() < 0.40); // 0.2 * (1 - 0.1/60)^600 ~= 0.0735
    REQUIRE(retreat.z() > 0.35);
}

TEST_CASE("zoom step is the decoded asymmetric formula exactly") {
    // Golden values from the decoded update:
    // z += (target - z) * dt * (target > z ? 1.2 : 0.1)
    JcMinimapZoom approach; // z = 0.5, target(3) = 1.3 -> rate 1.2
    REQUIRE(approach.step(3.0, 1.0 / 60.0) == Approx(0.5 + 0.8 * (1.0 / 60.0) * 1.2));
    JcMinimapZoom retreat; // z = 0.5, target(200) = 0.3 -> rate 0.1
    REQUIRE(retreat.step(200.0, 1.0 / 60.0) == Approx(0.5 - 0.2 * (1.0 / 60.0) * 0.1));
    // The approach rate is 12x the retreat rate (1.2 vs 0.1) at equal gap:
    // fast rises 0.5 -> target 1.3 (gap 0.8), slow falls 1.1 -> target 0.3
    // (gap -0.8).
    JcMinimapZoom fast;
    JcMinimapZoom slow(1.1);
    const double fast_delta = std::abs(fast.step(3.0, 1.0 / 60.0) - 0.5);
    const double slow_delta = std::abs(slow.step(200.0, 1.0 / 60.0) - 1.1);
    REQUIRE(fast_delta == Approx(slow_delta * 12.0).epsilon(1e-9));
}

TEST_CASE("zoom radius matches the decoded formula") {
    // `decoded`: radius = (rect_w/2) * 4096 / z with rect_w normalized 0.112.
    // Decoding-reference 6.3 documents 176.4 / 458.8 / 764.6 m (rounded).
    REQUIRE(JcMinimapZoom::map_radius_m(1.3) == Approx(176.4).margin(0.05));
    REQUIRE(JcMinimapZoom::map_radius_m(0.5) == Approx(458.8).margin(0.05));
    REQUIRE(JcMinimapZoom::map_radius_m(0.3) == Approx(764.6).margin(0.05));
    // Exact formula values.
    REQUIRE(JcMinimapZoom::map_radius_m(0.5) == Approx((0.112 / 2.0) * 4096.0 / 0.5));
    JcMinimapZoom zoom(0.5);
    REQUIRE(zoom.radius_m() == Approx(JcMinimapZoom::map_radius_m(0.5)));
}

TEST_CASE("heading-up projection matches the decoded formula") {
    // `decoded`: rel_x = (-dx*cos(h) + dz*sin(h))/radius,
    //            rel_y = ( dx*sin(h) + dz*cos(h))/radius.
    double rel_x = 0.0;
    double rel_y = 0.0;
    project_map_offset(100.0, 0.0, 0.0, 200.0, JcMapOrientation::heading_up, rel_x, rel_y);
    REQUIRE(rel_x == Approx(-0.5));
    REQUIRE(rel_y == Approx(0.0));
    project_map_offset(0.0, 100.0, 0.0, 200.0, JcMapOrientation::heading_up, rel_x, rel_y);
    REQUIRE(rel_x == Approx(0.0));
    REQUIRE(rel_y == Approx(0.5));
    // Quarter turn: a marker due +x with h = pi/2 lands on the rel_y axis.
    project_map_offset(100.0, 0.0, std::numbers::pi_v<double> / 2.0, 200.0,
                       JcMapOrientation::heading_up, rel_x, rel_y);
    REQUIRE(rel_x == Approx(0.0).margin(1e-12));
    REQUIRE(rel_y == Approx(0.5));
}

TEST_CASE("heading-up projection round-trips through the raster inverse") {
    // `decoded` raster inverse: dx = -sx*c + sy*s, dz = sx*s + sy*c with
    // sx = rel_x*radius, sy = rel_y*radius.
    const double heading = 0.7;
    const double radius = JcMinimapZoom::map_radius_m(0.5);
    const double dx = 123.4;
    const double dz = -56.7;
    double rel_x = 0.0;
    double rel_y = 0.0;
    project_map_offset(dx, dz, heading, radius, JcMapOrientation::heading_up, rel_x, rel_y);
    const double sx = rel_x * radius;
    const double sy = rel_y * radius;
    const double c = std::cos(heading);
    const double s = std::sin(heading);
    REQUIRE(-sx * c + sy * s == Approx(dx).margin(1e-9));
    REQUIRE(sx * s + sy * c == Approx(dz).margin(1e-9));
}

TEST_CASE("north-up projection is the unrotated scale") {
    // `native`: same scale, no rotation.
    double rel_x = 0.0;
    double rel_y = 0.0;
    project_map_offset(100.0, -50.0, 0.9, 200.0, JcMapOrientation::north_up, rel_x, rel_y);
    REQUIRE(rel_x == Approx(0.5));
    REQUIRE(rel_y == Approx(-0.25));
}

TEST_CASE("objective markers clamp to the edge, others skip") {
    // Decoded policy (decoding-reference 6.5) with native disc-clamp geometry.
    const std::vector<JcMapMarker> markers{
        JcMapMarker{JcMarkerKind::objective, -300.0, 0.0, 160},
        JcMapMarker{JcMarkerKind::interest, -300.0, 0.0, 170},
        JcMapMarker{JcMarkerKind::objective, -50.0, 0.0, 161},
        JcMapMarker{JcMarkerKind::objective, -300.0, -400.0, 162},
    };
    const JcMarkerPass pass =
        project_markers(markers, 0.0, 0.0, 0.0, 100.0, JcMapOrientation::heading_up);
    REQUIRE(pass.skipped == 1); // the interest marker outside the radius
    REQUIRE(pass.placed.size() == 3);
    // Far objective: clamped onto the unit circle (3,0) -> (1,0).
    REQUIRE(pass.placed[0].clamped);
    REQUIRE(pass.placed[0].rel_x == Approx(1.0));
    REQUIRE(pass.placed[0].rel_y == Approx(0.0).margin(1e-12));
    // Near objective: unchanged.
    REQUIRE_FALSE(pass.placed[1].clamped);
    REQUIRE(pass.placed[1].rel_x == Approx(0.5));
    REQUIRE(pass.placed[1].rel_y == Approx(0.0).margin(1e-12));
    // Diagonal far objective: heading-up rel = (-dx/R, dz/R) = (3,-4) ->
    // (0.6,-0.8), length exactly 1.
    REQUIRE(pass.placed[2].clamped);
    REQUIRE(pass.placed[2].rel_x == Approx(0.6));
    REQUIRE(pass.placed[2].rel_y == Approx(-0.8));
    REQUIRE(std::hypot(pass.placed[2].rel_x, pass.placed[2].rel_y) == Approx(1.0).margin(1e-12));
    // Kind and icon id survive the pass.
    REQUIRE(pass.placed[0].kind == JcMarkerKind::objective);
    REQUIRE(pass.placed[0].icon_id == 160u);
}

TEST_CASE("player position centres and non-finite markers skip") {
    const std::vector<JcMapMarker> markers{
        JcMapMarker{JcMarkerKind::objective, 100.0, 200.0, 160},
        JcMapMarker{JcMarkerKind::objective, std::nan(""), 0.0, 161},
    };
    const JcMarkerPass pass =
        project_markers(markers, 100.0, 200.0, 0.3, 458.752, JcMapOrientation::heading_up);
    REQUIRE(pass.placed.size() == 1);
    REQUIRE(pass.placed[0].rel_x == Approx(0.0).margin(1e-12));
    REQUIRE(pass.placed[0].rel_y == Approx(0.0).margin(1e-12));
    REQUIRE_FALSE(pass.placed[0].clamped);
    REQUIRE(pass.skipped == 1);
}

TEST_CASE("rel space maps to rect pixels with the player centred") {
    const JcRect rect{559, 5, 72, 77};
    std::int32_t px_x = 0;
    std::int32_t px_y = 0;
    // rel 0 -> rect centre (35.5/38 offset rounds to 36/38).
    marker_rel_to_px(rect, 0.0, 0.0, px_x, px_y);
    REQUIRE(px_x == 559 + 36);
    REQUIRE(px_y == 5 + 38);
    // rel -1 -> top-left edge pixel; rel +1 -> bottom-right edge pixel.
    marker_rel_to_px(rect, -1.0, -1.0, px_x, px_y);
    REQUIRE(px_x == 559);
    REQUIRE(px_y == 5);
    marker_rel_to_px(rect, 1.0, 1.0, px_x, px_y);
    REQUIRE(px_x == 559 + 71);
    REQUIRE(px_y == 5 + 76);
}

TEST_CASE("chevron angle is up in heading-up and yaw-rotated in north-up") {
    REQUIRE(player_chevron_angle(0.7, JcMapOrientation::heading_up) == 0.0);
    REQUIRE(player_chevron_angle(0.7, JcMapOrientation::north_up) == Approx(0.7));
}

TEST_CASE("glyph sizes match the decoded rect_w factors") {
    // `decoded` (decoding-reference 6.5) at rect_w 72: ~15/~14/~16/~10 px.
    REQUIRE(glyph_px(kObjectiveGlyphWFactor, 72) == 15);
    REQUIRE(glyph_px(kPlayerChevronWFactor, 72) == 14);
    REQUIRE(glyph_px(kCompassDiscWFactor, 72) == 16);
    REQUIRE(glyph_px(kCompassArrowWFactor, 72) == 10);
    REQUIRE(glyph_px(kCompassDiscWFactor, 0) == 0);
}

TEST_CASE("compass geometry places the disc bottom-right with the north arrow") {
    const JcRect rect{559, 5, 72, 77};
    const JcCompass north = compass_geometry(rect, 0.0);
    REQUIRE(north.disc_diameter_px == 16);
    REQUIRE(north.arrow_length_px == 10);
    // `native`: inscribed at the bottom-right corner (radius 8).
    REQUIRE(north.disc_center_x == 559 + 72 - 8);
    REQUIRE(north.disc_center_y == 5 + 77 - 8);
    // `decoded`: north_sx = -sin(h), north_sy = cos(h); h=0 -> (0, 1).
    REQUIRE(north.north_sx == Approx(0.0).margin(1e-12));
    REQUIRE(north.north_sy == Approx(1.0));
    const JcCompass quarter = compass_geometry(rect, std::numbers::pi_v<double> / 2.0);
    REQUIRE(quarter.north_sx == Approx(-1.0).margin(1e-12));
    REQUIRE(quarter.north_sy == Approx(0.0).margin(1e-12));
}

TEST_CASE("altitude AGL and fill match the decoded formulas") {
    // `decoded`: AGL = max(0, y - ground); fill = clamp(AGL/1000, 0, 1);
    // hidden without an active player.
    const JcAltitude cruise = altitude_state(true, 150.0, 50.0);
    REQUIRE(cruise.visible);
    REQUIRE(cruise.agl == Approx(100.0));
    REQUIRE(cruise.fill_fraction == Approx(0.1));
    const JcAltitude below = altitude_state(true, 10.0, 50.0);
    REQUIRE(below.visible);
    REQUIRE(below.agl == Approx(0.0));
    REQUIRE(below.fill_fraction == Approx(0.0));
    const JcAltitude beyond = altitude_state(true, 2000.0, 500.0);
    REQUIRE(beyond.agl == Approx(1500.0));
    REQUIRE(beyond.fill_fraction == Approx(1.0)); // clamped at full scale
    const JcAltitude hidden = altitude_state(false, 150.0, 50.0);
    REQUIRE_FALSE(hidden.visible);
    REQUIRE(hidden.agl == Approx(0.0));
    REQUIRE(hidden.fill_fraction == Approx(0.0));
}

TEST_CASE("build_hud_state composes the frame and rejects invalid inputs") {
    const std::vector<JcMapMarker> markers{
        JcMapMarker{JcMarkerKind::objective, 300.0, 200.0, 160},
        JcMapMarker{JcMarkerKind::interest, 100.0, 350.0, 170},
        JcMapMarker{JcMarkerKind::objective, 5000.0, 5000.0, 161},
    };
    const JcHudInput input{JcViewport{640, 480},         0.5,     100.0, 200.0, 0.7,
                           JcMapOrientation::heading_up, markers, true,  120.0, 20.0};
    const JCResult<JcHudState> built = build_hud_state(input);
    REQUIRE(built.has_value());
    REQUIRE(built.value().minimap_px.x == 559);
    REQUIRE(built.value().minimap_px.y == 5);
    REQUIRE(built.value().minimap_px.w == 72);
    REQUIRE(built.value().minimap_px.h == 77);
    REQUIRE(built.value().zoom_z == Approx(0.5));
    REQUIRE(built.value().markers.placed.size() == 3);
    REQUIRE(built.value().markers.skipped == 0);
    REQUIRE(built.value().markers.placed[2].clamped); // the far objective
    REQUIRE(built.value().altitude.visible);
    REQUIRE(built.value().altitude.agl == Approx(100.0));

    // Invalid inputs are rejected with invalid_argument.
    JcHudInput bad = input;
    bad.viewport = JcViewport{0, 480};
    REQUIRE(build_hud_state(bad).error().code == JCErrorCode::invalid_argument);
    bad = input;
    bad.zoom_z = 0.0;
    REQUIRE(build_hud_state(bad).error().code == JCErrorCode::invalid_argument);
    bad = input;
    bad.heading = std::nan("");
    REQUIRE(build_hud_state(bad).error().code == JCErrorCode::invalid_argument);
    bad = input;
    const std::array<JcMapMarker, 1> nan_marker{{
        JcMapMarker{JcMarkerKind::objective, std::nan(""), 0.0, 160},
    }};
    bad.markers = nan_marker;
    REQUIRE(build_hud_state(bad).error().code == JCErrorCode::invalid_argument);
    bad = input;
    bad.altitude_player_active = true;
    bad.player_y = std::nan("");
    REQUIRE(build_hud_state(bad).error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("identical inputs produce identical HUD state and hash") {
    const std::vector<JcMapMarker> markers{
        JcMapMarker{JcMarkerKind::objective, 300.0, 200.0, 160},
        JcMapMarker{JcMarkerKind::interest, 100.0, 350.0, 170},
        JcMapMarker{JcMarkerKind::objective, 5000.0, 5000.0, 161},
    };
    const JcHudInput input{JcViewport{640, 480},         0.5,     100.0, 200.0, 0.7,
                           JcMapOrientation::heading_up, markers, true,  120.0, 20.0};
    const JCResult<JcHudState> first = build_hud_state(input);
    const JCResult<JcHudState> second = build_hud_state(input);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(hud_state_hash(first.value()) == hud_state_hash(second.value()));
    // Field-by-field equality as well (hash alone could hide collisions).
    REQUIRE(first.value().minimap_px.x == second.value().minimap_px.x);
    REQUIRE(first.value().zoom_z == second.value().zoom_z);
    REQUIRE(first.value().markers.placed.size() == second.value().markers.placed.size());
    for (std::size_t i = 0; i < first.value().markers.placed.size(); ++i) {
        REQUIRE(first.value().markers.placed[i].rel_x == second.value().markers.placed[i].rel_x);
        REQUIRE(first.value().markers.placed[i].rel_y == second.value().markers.placed[i].rel_y);
        REQUIRE(first.value().markers.placed[i].icon_id ==
                second.value().markers.placed[i].icon_id);
    }
    REQUIRE(first.value().altitude.fill_fraction == second.value().altitude.fill_fraction);

    // A perturbed marker changes the hash.
    std::vector<JcMapMarker> perturbed = markers;
    perturbed[0].z += 1.0;
    const JcHudInput perturbed_input{JcViewport{640, 480},         0.5,       100.0, 200.0, 0.7,
                                     JcMapOrientation::heading_up, perturbed, true,  120.0, 20.0};
    const JCResult<JcHudState> third = build_hud_state(perturbed_input);
    REQUIRE(third.has_value());
    REQUIRE(hud_state_hash(third.value()) != hud_state_hash(first.value()));
}
