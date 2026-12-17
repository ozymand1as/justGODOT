#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// HUD + minimap layout/zoom/projection seam (docs/next-steps.md step 5,
// HUD + MINIMAP M7; docs/decoding-reference.md sections 6.1-6.6).
//
// Provenance (plan section 1.3 evidence vocabulary):
//  - `decoded`: the normalized CGuiMiniMap / CGuiAltitudeMeter rects, the
//    panel rects at the two decoded resolutions, the font names, the map icon
//    half extents and index range, the zoom curve (target formula, z update,
//    radius formula, ctor default 0.5, no separate ground clamp), the
//    heading-up projection formula, the marker policy (objectives clamp to the
//    edge, others outside the radius are skipped), the player-chevron and
//    compass glyph size factors and the north-arrow vector are decoded guest
//    values (decoding-reference 6.1/6.3/6.5/6.6).
//  - `native`: the per-component rounded normalized->pixel transform, the
//    north-up (unrotated) projection, the unit-disc edge-clamp geometry, the
//    rel->rect-pixel placement, the compass disc corner inset and the
//    chevron-angle convention are deliberate native interpretations of decoded
//    text that does not fix the geometry; each is named at its declaration and
//    must stay A/B switchable in the render layer.
//  - `unknown`: the CGuiMiniMap padding 0.035 and the altitude meter authored
//    ints 200/70 carry decoded values but undecoded meaning; they are exposed
//    as opaque constants and never feed behavior here.
//
// Guarantees:
//  - Pure C++, engine-independent: no Godot types, no wall clock, no hidden
//    globals, no hash-container iteration order. Every function is a pure
//    formula over its arguments except JcMinimapZoom, which carries the
//    decoded z state through step().
//  - Determinism: identical inputs produce identical HUD state and an
//    identical canonical state hash (FNV-1a over the fixed field order;
//    plan 9.3). Marker order is the caller's span order — there is no
//    map iteration anywhere.
//  - All doubles are finite for validated inputs; build_hud_state rejects
//    non-finite inputs with JCErrorCode::invalid_argument.
//
// Deferred to later increments (documented, not faked here):
//  - The Godot render layer: Control nodes, the SubViewport top-down tile
//    bake (8x8 tiles of 512^2 per 4096 m cell), the hud_minimap_raster
//    additive path, road polylines, MultiMeshInstance3D icons and the
//    height-ramp native equivalent (decoding-reference 6.2/6.4).
//  - Actual font rendering; only the decoded font names are exposed.
//  - The recovered-state z match (frame 4230 z=0.3000006, walk-4600
//    z=0.8052009, npc-3000 z=1.1857022) needs the original's hspeed
//    sequences; this seam tests the zoom-curve math and convergence, and the
//    recovered values stay a fidelity target.
//  - Panel rects at resolutions other than the two decoded ones (no decoded
//    values exist; nothing is fabricated here).
//  - Vehicle icons: there is no decoded vehicle icon type (decoding-reference
//    6.5), so none is modelled.
//
// Single-threaded, reentrant (no shared state outside the JcMinimapZoom
// instance).

namespace just_godot {

// --- layout primitives ------------------------------------------------------

// Viewport size in pixels. Both dimensions must be > 0 for rect transforms.
struct JcViewport {
    std::int32_t width = 0;
    std::int32_t height = 0;
};

// Pixel rect (top-left origin, y down — the GUI convention of the decoded
// rects).
struct JcRect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t w = 0;
    std::int32_t h = 0;
};

// Normalized GUI rect (fractions of the viewport), the form the decoded
// CGuiMiniMap / CGuiAltitudeMeter layout values take.
struct JcNormRect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

// `decoded` (decoding-reference 6.1): CGuiMiniMap rect
// x=0.874, y=0.00995, w=0.112, h=0.16, padding=0.035 -> (559,5,72,77) at
// 640x480. The padding's meaning is `unknown` (undecoded); exposed opaque.
inline constexpr JcNormRect kCguiMiniMapNormRect{0.874, 0.00995, 0.112, 0.16};
inline constexpr double kCguiMiniMapPadding = 0.035;

// `decoded` (decoding-reference 6.5): CGuiAltitudeMeter rect
// (0.83297, 0.015, 0.014218, 0.116666).
inline constexpr JcNormRect kCguiAltitudeMeterNormRect{0.83297, 0.015, 0.014218, 0.116666};

// `decoded` font names (decoding-reference 6.6): the original-art path uses
// font_hud_medium; minimap markers use font_pda_small (shipped path
// GUI\Font\font_pda_small, decoding-reference 6.2); the built-in 5x7 is the
// fallback. No font file is opened here.
inline constexpr const char *kFontHudMedium = "font_hud_medium";
inline constexpr const char *kFontPdaSmall = "font_pda_small";

// Normalized -> pixel rect transform.
// Inputs: a normalized rect (all components finite) and a viewport (both
// dimensions > 0). Outputs: JCResult with the pixel rect — each component is
// rounded independently (native: the decoded (559,5,72,77) @ 640x480 target
// matches per-component rounding; floor does not). Errors:
// invalid_argument for a non-positive viewport dimension or a non-finite /
// negative normalized rect component.
JCResult<JcRect> norm_rect_to_px(JcNormRect rect, JcViewport viewport);

// Panel rects (action / subtitle / combat / objective), `decoded` absolute
// pixel rects at the two decoded resolutions (decoding-reference 6.6). No
// rect is defined for other resolutions: the GUI decode does not provide
// values there and nothing is scaled or fabricated. Action panel moves right
// on combat overlap with 2*scale gap; subtitle 4*scale (decoded composition
// rules, applied by the render layer, not here).
struct JcHudPanels {
    JcRect action;
    JcRect subtitle;
    JcRect combat;
    JcRect objective;
};

// `decoded` (decoding-reference 6.6) rects at 640x360. Stable address.
const JcHudPanels &hud_panels_640x360() noexcept;
// `decoded` (decoding-reference 6.6) rects at 1280x720. Stable address.
const JcHudPanels &hud_panels_1280x720() noexcept;

// --- glyph size factors ------------------------------------------------------

// `decoded` (decoding-reference 6.5) glyph sizes as factors of rect_w:
// objective/briefing glyph 0.208 (~15 px at rect_w 72), player chevron 0.20
// (~14 px), compass disc 0.222 (~16 px), compass arrow 0.14 (~10 px).
inline constexpr double kObjectiveGlyphWFactor = 0.208;
inline constexpr double kPlayerChevronWFactor = 0.20;
inline constexpr double kCompassDiscWFactor = 0.222;
inline constexpr double kCompassArrowWFactor = 0.14;

// Glyph size in pixels for a rect of width rect_w_px (per-component rounding,
// native). Inputs: a factor and a positive rect width. Outputs: the rounded
// pixel size (0 for rect_w_px <= 0).
std::int32_t glyph_px(double factor, std::int32_t rect_w_px) noexcept;

// `decoded` map icon data (decoding-reference 6.1): 25 CGuiMapIconTypes with
// indices 160..179; icon_objective half extents 0.02429/0.01862; small
// interest icons 0.011745/0.00875 (normalized half extents; the render layer
// scales them). Exposed as constants; no icon type table is decoded beyond
// the objective/interest sizes.
inline constexpr std::uint32_t kMapIconTypeFirst = 160;
inline constexpr std::uint32_t kMapIconTypeCount = 25;
inline constexpr double kIconObjectiveHalfW = 0.02429;
inline constexpr double kIconObjectiveHalfH = 0.01862;
inline constexpr double kIconInterestHalfW = 0.011745;
inline constexpr double kIconInterestHalfH = 0.00875;

// --- minimap zoom -------------------------------------------------------------

// Decoded minimap zoom state (decoding-reference 6.3):
//   z in [0.3, 1.3], ctor default 0.5
//   target = clamp(1.3 - (horizontal_speed - 3)/20, 0.3, 1.3)
//   z += (target - z) * dt * (target > z ? 1.2 : 0.1)
//   radius = (rect_width/2) * 4096 / z      [rect_width normalized]
// No separate ground clamp (decoded). The update is applied verbatim: the z
// range holds for any dt with dt*1.2 <= 1 (every frame-rate dt); the decoded
// text shows no post-step clamp, so a large dt can overshoot the range —
// native behavior for such dt is unknown and not corrected here.
// Deterministic: dt is a parameter, never a wall clock.
class JcMinimapZoom {
public:
    // Decoded ctor default z = 0.5.
    JcMinimapZoom() noexcept = default;
    // Inputs: the initial z (any finite value; the decoded range is
    // [0.3, 1.3]). Non-finite z is rejected by keeping 0.5.
    explicit JcMinimapZoom(double z) noexcept;

    // Current z.
    double z() const noexcept { return z_; }

    // One decoded update step. Inputs: horizontal_speed (m/s, any finite
    // value) and dt (seconds; precondition: finite, >= 0). Outputs: the new
    // z (also stored). The asymmetric rates are decoded: target > z uses
    // 1.2 (fast approach), otherwise 0.1 (slow retreat).
    double step(double hspeed, double dt) noexcept;

    // World radius in meters at the current z (decoded radius formula at the
    // decoded minimap width). Precondition: z_ > 0.
    double radius_m() const noexcept { return map_radius_m(z_); }

    // Decoded target zoom for a horizontal speed. Pure formula, no state.
    static double target_zoom(double hspeed) noexcept;

    // Decoded radius formula: (rect_w_norm/2) * 4096 / z. With the decoded
    // rect_w 0.112: z=1.3 -> 176.4 m, z=0.5 -> 458.8 m, z=0.3 -> 764.6 m
    // (decoding-reference 6.3). Precondition: z > 0 and rect_w_norm > 0.
    static double map_radius_m(double z) noexcept {
        return map_radius_m(z, kCguiMiniMapNormRect.w);
    }
    static double map_radius_m(double z, double rect_w_norm) noexcept;

private:
    double z_ = 0.5; // decoded ctor default (decoding-reference 6.3)
};

// --- marker projection ---------------------------------------------------------

// Marker classes modelled here (decoded policy, decoding-reference 6.5):
// objective markers clamp to the edge; other markers outside the radius are
// skipped. Vehicles are NOT a kind: there is no decoded vehicle icon type, so
// none is plotted (documented absence, not a skip policy).
enum class JcMarkerKind : std::uint8_t {
    objective = 0,
    interest = 1,
};

// Map orientation. `decoded` heading-up uses the decoded rotation formula;
// north-up (map unrotated, player chevron yaw-rotated) is the native reading
// of "Player stays centred (up in heading-up; yaw-rotated in north-up)".
enum class JcMapOrientation : std::uint8_t {
    heading_up = 0,
    north_up = 1,
};

// One world marker input. Positions are world meters in the XZ plane; the
// y/altitude axis is not part of map projection. icon_id is the caller's
// CGuiMapIconType index (decoded range 160..179; not range-validated here).
struct JcMapMarker {
    JcMarkerKind kind = JcMarkerKind::objective;
    double x = 0.0;
    double z = 0.0;
    std::uint32_t icon_id = kMapIconTypeFirst;
};

// One projected marker, in unit-rect rel space: rel (0,0) is the rect centre,
// |rel| 1 the edge. clamped marks an objective marker pulled back from
// outside the radius.
struct JcProjectedMarker {
    std::uint32_t icon_id = kMapIconTypeFirst;
    JcMarkerKind kind = JcMarkerKind::objective;
    double rel_x = 0.0;
    double rel_y = 0.0;
    bool clamped = false;
};

// Result of one marker pass: placed markers in input order (span order — no
// container iteration order), plus the count of skipped markers.
struct JcMarkerPass {
    std::vector<JcProjectedMarker> placed;
    std::size_t skipped = 0;
};

// Heading-up projection of one world offset (decoded formula,
// decoding-reference 6.3):
//   rel_x = (-dx*cos(h) + dz*sin(h)) / radius
//   rel_y = ( dx*sin(h) + dz*cos(h)) / radius
// north-up is `native`: the same scale without rotation (rel = offset /
// radius). Inputs: world offsets dx/dz (m), heading h (rad, any finite
// value), radius > 0 m, orientation. Outputs: rel_x/rel_y.
void project_map_offset(double dx, double dz, double heading, double radius,
                        JcMapOrientation orientation, double &rel_x, double &rel_y) noexcept;

// Marker pass with the decoded placement policy (decoding-reference 6.5):
// a marker is outside the radius when rel_x^2 + rel_y^2 > 1. Objective
// markers outside the radius clamp to the edge — `native` geometry: radial
// pull-back onto the unit circle (the decoded text says "clamp to edge"
// without fixing disc vs rect; the radius-based skip boundary makes the unit
// disc the visible edge). Other markers outside the radius are skipped.
// Inside markers pass through unchanged. Player centring is inherent: a
// marker at the player position projects to rel (0,0).
// Inputs: markers (span order preserved), player position, heading, radius
// (precondition: > 0), orientation. Outputs: placed list + skipped count.
// Markers with non-finite coordinates (or a non-finite projection) are
// skipped and never reach `placed`.
JcMarkerPass project_markers(std::span<const JcMapMarker> markers, double player_x, double player_z,
                             double heading, double radius, JcMapOrientation orientation);

// Rel -> pixel placement, `native`: rel (0,0) maps to the rect centre,
// rel +-1 to the rect edge pixels. Inputs: pixel rect (precondition:
// w,h >= 1) and finite rel components. Outputs: pixel position.
void marker_rel_to_px(const JcRect &rect, double rel_x, double rel_y, std::int32_t &px_x,
                      std::int32_t &px_y) noexcept;

// Player chevron angle (rad) for the render layer. `decoded`: the player
// stays centred — up in heading-up, yaw-rotated in north-up. `native`: the
// angle convention is 0 = up, increasing with heading in north-up; the
// rotation sign at the pixel layer is the render layer's choice.
// Inputs: heading and orientation. Outputs: chevron angle (0.0 for
// heading_up).
double player_chevron_angle(double heading, JcMapOrientation orientation) noexcept;

// Compass disc + north arrow geometry (decoding-reference 6.5).
struct JcCompass {
    std::int32_t disc_diameter_px = 0; // 0.222*rect_w (~16 px at rect_w 72)
    std::int32_t arrow_length_px = 0;  // 0.14*rect_w (~10 px at rect_w 72)
    std::int32_t disc_center_x = 0;    // `native`: inscribed at the rect's
    std::int32_t disc_center_y = 0;    // bottom-right corner (no decoded inset)
    double north_sx = 0.0;             // `decoded`: -sin(heading)
    double north_sy = 0.0;             // `decoded`:  cos(heading)
};

// Compass geometry for a rect and heading. Inputs: pixel rect (precondition:
// w,h >= 1) and finite heading. Outputs: disc/arrow sizes (glyph_px), the
// disc centre inscribed at the bottom-right corner (native inset: none — the
// disc touches both edges) and the decoded north-arrow direction vector.
// Screen-space y flipping is the render layer's job (deferred).
JcCompass compass_geometry(const JcRect &rect, double heading) noexcept;

// --- altitude meter -------------------------------------------------------------

// `decoded` (decoding-reference 6.5): authored ints 200/70/1000; 1000 is the
// inferred full scale. 200/70 have undecoded meaning (`unknown`) — opaque.
inline constexpr double kAltitudeFullScale = 1000.0;
inline constexpr std::int32_t kAltitudeAuthoredInt0 = 200;
inline constexpr std::int32_t kAltitudeAuthoredInt1 = 70;

// Altitude meter state. `decoded`: AGL = max(0, player.y - ground_height);
// the white fill rises clamp(AGL/full_scale, 0, 1); the meter is hidden
// without an active player.
struct JcAltitude {
    bool visible = false;       // false when no active player
    double agl = 0.0;           // meters above ground, >= 0
    double fill_fraction = 0.0; // [0, 1]
};

// Inputs: player-active flag, player y and ground height (m). Outputs: the
// altitude state. Non-finite y/ground with an active player yields agl/fill
// 0 and visible false (defensive; callers should pass finite values).
JcAltitude altitude_state(bool player_active, double player_y, double ground_height) noexcept;

// --- composed HUD frame + canonical hash ------------------------------------------

// Full HUD frame inputs. Markers keep span order (no map iteration).
struct JcHudInput {
    JcViewport viewport;
    double zoom_z = 0.5; // decoded ctor default
    double player_x = 0.0;
    double player_z = 0.0;
    double heading = 0.0;
    JcMapOrientation orientation = JcMapOrientation::heading_up;
    std::span<const JcMapMarker> markers;
    bool altitude_player_active = false;
    double player_y = 0.0;
    double ground_height = 0.0;
};

// One composed, deterministic HUD frame: the decoded layout rect, the zoom z,
// the marker pass and the altitude state.
struct JcHudState {
    JcViewport viewport;
    JcRect minimap_px; // norm_rect_to_px(kCguiMiniMapNormRect, viewport)
    double zoom_z = 0.0;
    JcMarkerPass markers;
    JcAltitude altitude;
};

// Compose a HUD frame. Inputs: JcHudInput (preconditions enforced here).
// Outputs: JCResult with the composed state. Errors: invalid_argument for a
// non-positive viewport, a non-finite or non-positive zoom_z, a non-finite
// heading/player/marker/altitude input. Deterministic: identical inputs ->
// identical state (field-by-field) and identical hud_state_hash.
JCResult<JcHudState> build_hud_state(const JcHudInput &input);

// Canonical FNV-1a state hash over a fixed field order (viewport, minimap
// rect, zoom z, skipped count, each placed marker in input order, altitude).
// Double fields mix their IEEE-754 bit patterns; inputs must be finite (the
// builder guarantees this), so the hash is reproducible across runs.
std::uint64_t hud_state_hash(const JcHudState &state) noexcept;

} // namespace just_godot
