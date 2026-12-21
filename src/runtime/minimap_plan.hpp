#pragma once

#include "runtime/hud_layout.hpp"
#include "runtime/hud_plan.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Minimap plan/state (docs/playability-plan.md W9.4; docs/decoding-reference.md
// section 6). It composes the W9.1 decoded GUI records (the 25
// CGuiMapIconType rows and the CGuiMiniMap layout) and the hud_layout seam
// (zoom curve, heading-up projection, marker policy, compass) into one
// deterministic per-frame minimap state plus the raster-source stack.
//
// Provenance (plan section 1.3 vocabulary), per field:
//  - `decoded`: the minimap rect (0.874, 0.00995, 0.112, 0.16), the icon type
//    records (index, name, texture, half extents, category, offset, draw
//    order, start-enabled), the zoom curve and radius formula, the heading-up
//    projection formula, the marker policy (objectives clamp, others outside
//    the radius are skipped), the compass glyph factors and north-arrow
//    vector, the ocean fallback colour (107,130,99), the minimap mask load,
//    and the map-raster world bounds (origin -16384, span 32768 m, one texel
//    per 64 m cell; decoding-reference 6.1/6.3/6.5).
//  - `native`: the role names read from the authored icon names, the
//    draw-order application (stable ascending), the icon pixel size (half
//    extent as a fraction of the decoded minimap rect width), the pixel
//    placement (rel space is y-up in heading-up so the player's forward is up;
//    north-up is the unrotated map), the raster transform decomposition, the
//    world-data bake over the decoded inputs (runtime/minimap_bake.hpp; the
//    guest tile bake stays undecoded), the raster strip's
//    additive blend, and the actor/vehicle marker categories (no decoded icon
//    type exists for them; the original plots neither).
//  - `unknown`: the CGuiMiniMap padding 0.035 and the icon flag words carry
//    decoded values with undecoded meaning; they are carried verbatim and
//    never feed behavior.
//
// Guarantees:
//  - Pure C++, engine-independent: no Godot types, no wall clock, no hidden
//    globals, no hash-container iteration order. Every function is a pure
//    formula over its arguments; the zoom state is advanced through the
//    existing JcMinimapZoom instance semantics (input z + dt + hspeed).
//  - Determinism: identical inputs produce identical plans/states and
//    identical canonical hashes (FNV-1a over a fixed field order).
//  - Bounded: icon input is a caller span; no allocation scales with world
//    size here.
//
// Single-threaded, reentrant.

namespace just_godot {

// --- icon roles ---------------------------------------------------------------

// Role of one CGuiMapIconType record. The record fields are decoded; the role
// is a `native` reading of the authored type name: only names the decoding
// reference names are mapped (icon_objective, icon_briefing,
// icon_interestpoint_*), everything else stays `unknown` and is carried
// verbatim. A role never changes the decoded record fields.
enum class JcMinimapIconRole : std::uint8_t {
    unknown = 0,
    player = 1,
    objective = 2,
    briefing = 3,
    interest = 4,
};

const char *jc_minimap_icon_role_name(JcMinimapIconRole role) noexcept;

// `native`: ASCII case-insensitive name rule (exact icon_objective /
// icon_briefing / icon_player, prefix icon_interestpoint). Empty name ->
// unknown.
JcMinimapIconRole jc_minimap_icon_role(std::string_view name) noexcept;

// One planned icon type: the decoded CGuiMapIconType fields plus the native
// role, the shipped record position and the draw rank.
struct JcMinimapIcon {
    int index = -1; // authored index (160..179 in the shipped file)
    std::string name;
    std::string display_name;
    std::string texture; // authored DDS path text
    float half_width = 0.0f;
    float half_height = 0.0f;
    int category = 0;
    float offset = 0.0f;
    float draw_order = 0.0f;
    bool starts_enabled = true;
    JcMinimapIconRole role = JcMinimapIconRole::unknown;
    std::size_t record_order = 0; // shipped record position (stable tiebreak)
    std::size_t draw_rank = 0;    // position after the draw-order sort
};

// `native` application of the decoded draw_order: stable ascending sort (lower
// order draws first), ties keep shipped record order. The role is assigned by
// jc_minimap_icon_role. The result is never empty when the catalog is not.
std::vector<JcMinimapIcon> jc_minimap_icon_table(const JcGuiHudCatalog &catalog);

// First planned icon with this authored index, or nullptr.
const JcMinimapIcon *jc_minimap_find_icon(const std::vector<JcMinimapIcon> &icons,
                                          int index) noexcept;
// First planned icon whose name or display name matches (ASCII case-
// insensitive), or nullptr.
const JcMinimapIcon *jc_minimap_find_icon(const std::vector<JcMinimapIcon> &icons,
                                          std::string_view name) noexcept;

// --- marker categories ----------------------------------------------------------

// Marker classes the minimap can plot. objective and interest are the decoded
// original kinds (decoding-reference 6.5). actor and vehicle are `native`
// additions: the original has no decoded actor/vehicle map icon type, so they
// are not plotted unless the caller explicitly enables the native options.
enum class JcMinimapMarkerCategory : std::uint8_t {
    objective = 0,
    interest = 1,
    actor = 2,
    vehicle = 3,
    count = 4,
};

const char *jc_minimap_marker_category_name(JcMinimapMarkerCategory category) noexcept;

// One category policy row.
struct JcMinimapCategoryRule {
    JcMinimapMarkerCategory category = JcMinimapMarkerCategory::objective;
    std::string name;
    JcHudProvenance provenance = JcHudProvenance::decoded;
    bool original_plots = true;
    std::string default_icon_name;
    std::string evidence;
};

// Fixed category table in enum order (stable address).
const std::vector<JcMinimapCategoryRule> &jc_minimap_category_rules();

// --- raster source --------------------------------------------------------------

// One layer of the minimap raster stack. The guest base is 64 runtime
// render-target tiles (8x8 of 512^2 per 4096 m cell) whose bake is undecodable
// (M79: behind [0xd4d3d8], no M80) -- never fabricated. This table is the
// equivalent stack the plan resolved to (decoding-reference 6.4): the
// world-data bake (runtime/minimap_bake.hpp) replaces the old height-ramp
// placeholder.
enum class JcMinimapRasterKind : std::uint8_t {
    world_data_bake = 0,
    mask = 1,
    ocean = 2,
    raster_strip = 3,
    frame = 4,
    compass = 5,
};

const char *jc_minimap_raster_kind_name(JcMinimapRasterKind kind) noexcept;

struct JcMinimapRasterLayer {
    std::string name;
    JcMinimapRasterKind kind = JcMinimapRasterKind::world_data_bake;
    JcHudProvenance provenance = JcHudProvenance::native;
    std::string evidence;
};

// The decoded world->map raster grid: the 512x512 heightfield and the shipped
// 512x512 PDA map share origin (-16384, -16384) and span 32768 m, one texel
// per 64 m cell (decoding-reference 6.1).
struct JcMinimapWorldBounds {
    double origin_x = -16384.0;
    double origin_z = -16384.0;
    double span = 32768.0;
    std::uint32_t texels = 512;
    double cell_m = 64.0;
    bool decoded = true;
};

// The full raster plan: ordered layers (bottom to top), the world grid and the
// decoded single-colour ocean fallback.
struct JcMinimapRasterPlan {
    std::vector<JcMinimapRasterLayer> layers;
    JcMinimapWorldBounds bounds;
    std::uint8_t ocean_r = 107;
    std::uint8_t ocean_g = 130;
    std::uint8_t ocean_b = 99;
};

// Fixed raster stack (stable address): world-data bake, mask, ocean, raster
// strip, frame, compass.
const JcMinimapRasterPlan &jc_minimap_raster_plan() noexcept;

// `native` height-ramp stops (decoding-reference 6.4), the terrain shading
// table inside the world-data bake (runtime/minimap_bake.hpp): 10 oracle-
// fitted stops, linear interpolation, rounded channels, clamped below the
// first stop and above the last.
struct JcMinimapRampStop {
    double height_m = 0.0;
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
};

inline constexpr std::size_t kJcMinimapRampStopCount = 10;
// Stable address of the 10 shipped oracle-fitted stops.
const JcMinimapRampStop *jc_minimap_height_ramp() noexcept;

// Height (m) -> ramp colour. Non-finite heights return the first stop.
void jc_minimap_height_ramp_color(double height_m, std::uint8_t &r, std::uint8_t &g,
                                  std::uint8_t &b) noexcept;

// --- world -> map UV -------------------------------------------------------------

// Normalized map coordinates in [0, 1] over the decoded world bounds.
struct JcMinimapUv {
    double u = 0.0;
    double v = 0.0;
};

struct JcMinimapWorld {
    double x = 0.0;
    double z = 0.0;
};

// `decoded` mapping: u = (x - origin_x) / span, v = (z - origin_z) / span.
// Out-of-bounds world points map outside [0, 1] (the caller clamps to the
// ocean/mask fallback); nothing is clamped here.
JcMinimapUv jc_minimap_world_to_uv(double world_x, double world_z) noexcept;

// Inverse of jc_minimap_world_to_uv.
JcMinimapWorld jc_minimap_uv_to_world(double u, double v) noexcept;

// --- per-frame state --------------------------------------------------------------

// One marker request. icon_index is a CGuiMapIconType index; -1 resolves the
// category default name (or icon_name when non-empty).
struct JcMinimapIconInput {
    JcMinimapMarkerCategory category = JcMinimapMarkerCategory::objective;
    double x = 0.0;
    double z = 0.0;
    int icon_index = -1;
    std::string icon_name;
    bool enabled = true;
};

// One frame input. zoom_z is the current decoded zoom state; dt > 0 advances it
// with the decoded curve (hspeed is the horizontal speed in m/s).
struct JcMinimapInput {
    JcViewport viewport;
    double player_x = 0.0;
    double player_z = 0.0;
    double heading = 0.0;
    double hspeed = 0.0;
    double dt = 0.0;
    double zoom_z = 0.5; // decoded ctor default
    JcMapOrientation orientation = JcMapOrientation::heading_up;
    std::span<const JcMinimapIconInput> icons;
    bool native_actor_markers = false;
    bool native_vehicle_markers = false;
};

// One placed marker, in draw order.
struct JcMinimapPlacedIcon {
    JcMinimapMarkerCategory category = JcMinimapMarkerCategory::objective;
    int icon_index = -1;
    std::string icon_name;
    std::string texture;
    bool placeholder = false;
    double half_extent_px_x = 0.0; // native: half_width * minimap rect width
    double half_extent_px_y = 0.0; // native: half_height * minimap rect width
    double rel_x = 0.0;            // decoded projection
    double rel_y = 0.0;            // decoded projection
    double world_x = 0.0;          // input world position (metres)
    double world_z = 0.0;
    std::int32_t x = 0; // top-left pixel rect (native placement)
    std::int32_t y = 0;
    std::int32_t w = 0;
    std::int32_t h = 0;
    float draw_order = 0.0f;
    std::size_t draw_rank = 0;
    std::size_t input_order = 0;
    bool clamped = false;
};

// One composed frame.
struct JcMinimapState {
    JcRect minimap_px;
    double zoom_z = 0.0;
    double radius_m = 0.0;
    // Map raster rotation for the render layer: heading-up = pi + heading
    // (so the decoded projection is matched in y-up icon space); north-up = 0.
    double map_rotation_rad = 0.0;
    // `native`: true in heading-up mode (icon rel space drawn y-up, forward up);
    // false in north-up mode (screen y down, world +z down).
    bool icon_y_up = true;
    double north_sx = 0.0;                  // decoded: -sin(heading)
    double north_sy = 0.0;                  // decoded:  cos(heading)
    double player_arrow_rotation_rad = 0.0; // native: 0 heading-up, pi-heading north-up
    JcCompass compass;
    std::vector<JcMinimapPlacedIcon> icons; // sorted by draw rank
    std::size_t skipped = 0;                // outside the radius (decoded policy)
    std::size_t policy_skipped = 0;         // category not plotted by the original
    std::size_t disabled = 0;               // input enabled = false
    std::size_t unresolved = 0;             // placed with a labelled placeholder
    std::uint64_t hash = 0;
};

struct JcMinimapPlan; // defined below

// Composes one frame. Inputs: the plan and the frame input. Outputs: JCResult
// with the state. Errors: invalid_argument for a non-positive viewport, a
// non-finite/negative dt, a non-finite player/heading/hspeed input, a
// non-finite or non-positive zoom, or a minimap width <= 0.
JCResult<JcMinimapState> jc_compose_minimap_state(const JcMinimapPlan &plan,
                                                  const JcMinimapInput &input);

// Canonical FNV-1a hash over the fixed state field order (rect, zoom, radius,
// rotation, north, arrow, compass, counters and each placed icon in draw order).
std::uint64_t jc_minimap_state_hash(const JcMinimapState &state) noexcept;

// --- assembled plan -------------------------------------------------------------

// The minimap plan: the draw-ordered icon table, the category rules and the
// raster stack. Without a gui_pc.bl catalog the icon table is empty and the
// minimap layout stays at the hud_layout decoded constant.
struct JcMinimapPlan {
    bool gui_decoded = false;
    JcGuiMiniMapLayout minimap;
    std::vector<JcMinimapIcon> icons;
    std::vector<JcMinimapCategoryRule> categories;
    JcMinimapRasterPlan raster;
    std::uint64_t hash = 0;
};

// Builds the plan. catalog may be null (pure plan: no icons, default layout).
JcMinimapPlan jc_build_minimap_plan(const JcGuiHudCatalog *catalog);

// Canonical FNV-1a hash over the plan (layout, every icon row, every category
// row and every raster layer with the world bounds and ocean colour).
std::uint64_t jc_minimap_plan_hash(const JcMinimapPlan &plan) noexcept;

} // namespace just_godot
