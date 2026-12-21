#include "runtime/minimap_plan.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <utility>

namespace just_godot {
namespace {

JCError make_minimap_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "minimap_plan";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- canonical hash helpers (FNV-1a, plan 9.3; same rules as hud_layout) -----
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

void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_f64(std::uint64_t &hash, double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u64(hash, bits);
}

void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

std::int32_t round_px(double value) noexcept {
    return static_cast<std::int32_t>(std::lround(value));
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

bool ascii_istarts_with(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && ascii_iequals(text.substr(0, prefix.size()), prefix);
}

// --- category table ---------------------------------------------------------

std::vector<JcMinimapCategoryRule> build_category_rules() {
    std::vector<JcMinimapCategoryRule> rules;
    rules.reserve(static_cast<std::size_t>(JcMinimapMarkerCategory::count));
    {
        JcMinimapCategoryRule rule;
        rule.category = JcMinimapMarkerCategory::objective;
        rule.name = "objective";
        rule.provenance = JcHudProvenance::decoded;
        rule.original_plots = true;
        rule.default_icon_name = "icon_objective";
        rule.evidence = "decoding-reference 6.5: objective markers clamp to the edge; "
                        "gui_pc.bl icon_objective (index 176)";
        rules.push_back(std::move(rule));
    }
    {
        JcMinimapCategoryRule rule;
        rule.category = JcMinimapMarkerCategory::interest;
        rule.name = "interest";
        rule.provenance = JcHudProvenance::decoded;
        rule.original_plots = true;
        rule.default_icon_name = "icon_interestpoint";
        rule.evidence = "decoding-reference 6.5: others outside the radius are skipped; "
                        "gui_pc.bl icon_interestpoint_* half extents 0.011745/0.00875";
        rules.push_back(std::move(rule));
    }
    {
        // `native`: no decoded actor icon type exists; the original shows no
        // actor markers on the minimap (decoding-reference 6.5).
        JcMinimapCategoryRule rule;
        rule.category = JcMinimapMarkerCategory::actor;
        rule.name = "actor";
        rule.provenance = JcHudProvenance::native;
        rule.original_plots = false;
        rule.evidence = "native addition: no decoded actor map icon type; plotted only "
                        "when the caller enables native_actor_markers";
        rules.push_back(std::move(rule));
    }
    {
        // `native`: vehicles are explicitly not plotted by the original (no
        // decoded vehicle icon type; the oracle shows none).
        JcMinimapCategoryRule rule;
        rule.category = JcMinimapMarkerCategory::vehicle;
        rule.name = "vehicle";
        rule.provenance = JcHudProvenance::native;
        rule.original_plots = false;
        rule.evidence = "native addition: decoding-reference 6.5 -- no decoded vehicle "
                        "icon type, the oracle shows none; opt-in only";
        rules.push_back(std::move(rule));
    }
    return rules;
}

// --- raster stack -----------------------------------------------------------

JcMinimapRasterPlan build_raster_plan() {
    JcMinimapRasterPlan plan;
    plan.layers.push_back(JcMinimapRasterLayer{
        "height_ramp", JcMinimapRasterKind::height_ramp, JcHudProvenance::native,
        "decoding-reference 6.4 native equivalent: the 10-stop "
        "hypsometric ramp over the decoded heightfield (the guest tile "
        "bake is undecodable, M79)"});
    plan.layers.push_back(JcMinimapRasterLayer{
        "jun<island>.rds", JcMinimapRasterKind::road_raster, JcHudProvenance::native,
        "decoding-reference 6.4: the decoded jun<island>.rds road "
        "splines drawn into the native equivalent (road colour "
        "168,165,163 alpha 0.75)"});
    plan.layers.push_back(JcMinimapRasterLayer{
        "hud_minimap_mask.dds", JcMinimapRasterKind::mask, JcHudProvenance::decoded,
        "decoding-reference 6.2: CGuiMiniMap CreateChildren loads the "
        "128^2 DXT3 mask"});
    plan.layers.push_back(
        JcMinimapRasterLayer{"map_ocean.dds", JcMinimapRasterKind::ocean, JcHudProvenance::decoded,
                             "decoding-reference 6.2: guest base-class ocean fallback, "
                             "single colour 107,130,99"});
    plan.layers.push_back(JcMinimapRasterLayer{
        "hud_minimap_raster.dds", JcMinimapRasterKind::raster_strip, JcHudProvenance::native,
        "decoding-reference 6.4: 8x64 gradient strip blended "
        "additively at 1.0 (art decoded, blend native)"});
    plan.layers.push_back(JcMinimapRasterLayer{
        "hud_minimap_frame.dds", JcMinimapRasterKind::frame, JcHudProvenance::decoded,
        "decoding-reference 6.1: 16^2 DXT3 frame, a 47% black tint "
        "drawn behind the map (not a border)"});
    plan.layers.push_back(JcMinimapRasterLayer{
        "hud_compass_n.dds/hud_compass_arrow.dds", JcMinimapRasterKind::compass,
        JcHudProvenance::decoded, "decoding-reference 6.1/6.5: north marker + arrow"});
    return plan;
}

// `native` ramp stops (decoding-reference 6.4, oracle-fitted).
constexpr std::array<JcMinimapRampStop, kJcMinimapRampStopCount> kHeightRamp = {{
    {35.0, 102, 122, 96},
    {52.5, 102, 122, 96},
    {62.5, 107, 128, 99},
    {67.5, 110, 128, 98},
    {72.5, 79, 80, 50},
    {77.5, 68, 70, 32},
    {82.5, 62, 65, 28},
    {100.0, 56, 60, 25},
    {150.0, 54, 59, 26},
    {250.0, 62, 67, 31},
}};

} // namespace

// --- icon roles ---------------------------------------------------------------

const char *jc_minimap_icon_role_name(JcMinimapIconRole role) noexcept {
    switch (role) {
    case JcMinimapIconRole::unknown:
        return "unknown";
    case JcMinimapIconRole::player:
        return "player";
    case JcMinimapIconRole::objective:
        return "objective";
    case JcMinimapIconRole::briefing:
        return "briefing";
    case JcMinimapIconRole::interest:
        return "interest";
    }
    return "unknown";
}

JcMinimapIconRole jc_minimap_icon_role(std::string_view name) noexcept {
    if (ascii_iequals(name, "icon_objective")) {
        return JcMinimapIconRole::objective;
    }
    if (ascii_iequals(name, "icon_briefing")) {
        return JcMinimapIconRole::briefing;
    }
    if (ascii_istarts_with(name, "icon_interestpoint")) {
        return JcMinimapIconRole::interest;
    }
    if (ascii_iequals(name, "icon_player")) {
        return JcMinimapIconRole::player;
    }
    return JcMinimapIconRole::unknown;
}

std::vector<JcMinimapIcon> jc_minimap_icon_table(const JcGuiHudCatalog &catalog) {
    std::vector<JcMinimapIcon> icons;
    icons.reserve(catalog.icon_types.size());
    for (std::size_t i = 0; i < catalog.icon_types.size(); ++i) {
        const JcGuiMapIconType &type = catalog.icon_types[i];
        JcMinimapIcon icon;
        icon.index = type.index;
        icon.name = type.name;
        icon.display_name = type.display_name;
        icon.texture = type.texture;
        icon.half_width = type.half_width;
        icon.half_height = type.half_height;
        icon.category = type.category;
        icon.offset = type.offset;
        icon.draw_order = type.draw_order;
        icon.starts_enabled = type.starts_enabled;
        icon.role = jc_minimap_icon_role(type.name);
        icon.record_order = i;
        icons.push_back(std::move(icon));
    }
    // `native`: stable ascending draw_order; ties keep shipped record order.
    std::stable_sort(
        icons.begin(), icons.end(),
        [](const JcMinimapIcon &a, const JcMinimapIcon &b) { return a.draw_order < b.draw_order; });
    for (std::size_t i = 0; i < icons.size(); ++i) {
        icons[i].draw_rank = i;
    }
    return icons;
}

const JcMinimapIcon *jc_minimap_find_icon(const std::vector<JcMinimapIcon> &icons,
                                          int index) noexcept {
    for (const JcMinimapIcon &icon : icons) {
        if (icon.index == index) {
            return &icon;
        }
    }
    return nullptr;
}

const JcMinimapIcon *jc_minimap_find_icon(const std::vector<JcMinimapIcon> &icons,
                                          std::string_view name) noexcept {
    for (const JcMinimapIcon &icon : icons) {
        if (ascii_iequals(icon.name, name) || ascii_iequals(icon.display_name, name)) {
            return &icon;
        }
    }
    return nullptr;
}

// --- marker categories ----------------------------------------------------------

const char *jc_minimap_marker_category_name(JcMinimapMarkerCategory category) noexcept {
    switch (category) {
    case JcMinimapMarkerCategory::objective:
        return "objective";
    case JcMinimapMarkerCategory::interest:
        return "interest";
    case JcMinimapMarkerCategory::actor:
        return "actor";
    case JcMinimapMarkerCategory::vehicle:
        return "vehicle";
    case JcMinimapMarkerCategory::count:
        break;
    }
    return "unknown";
}

const std::vector<JcMinimapCategoryRule> &jc_minimap_category_rules() {
    static const std::vector<JcMinimapCategoryRule> rules = build_category_rules();
    return rules;
}

// --- raster source --------------------------------------------------------------

const char *jc_minimap_raster_kind_name(JcMinimapRasterKind kind) noexcept {
    switch (kind) {
    case JcMinimapRasterKind::height_ramp:
        return "height_ramp";
    case JcMinimapRasterKind::road_raster:
        return "road_raster";
    case JcMinimapRasterKind::mask:
        return "mask";
    case JcMinimapRasterKind::ocean:
        return "ocean";
    case JcMinimapRasterKind::raster_strip:
        return "raster_strip";
    case JcMinimapRasterKind::frame:
        return "frame";
    case JcMinimapRasterKind::compass:
        return "compass";
    }
    return "unknown";
}

const JcMinimapRasterPlan &jc_minimap_raster_plan() noexcept {
    static const JcMinimapRasterPlan plan = build_raster_plan();
    return plan;
}

const JcMinimapRampStop *jc_minimap_height_ramp() noexcept {
    return kHeightRamp.data();
}

void jc_minimap_height_ramp_color(double height_m, std::uint8_t &r, std::uint8_t &g,
                                  std::uint8_t &b) noexcept {
    if (!std::isfinite(height_m) || height_m <= kHeightRamp.front().height_m) {
        r = kHeightRamp.front().r;
        g = kHeightRamp.front().g;
        b = kHeightRamp.front().b;
        return;
    }
    if (height_m >= kHeightRamp.back().height_m) {
        r = kHeightRamp.back().r;
        g = kHeightRamp.back().g;
        b = kHeightRamp.back().b;
        return;
    }
    for (std::size_t i = 1; i < kHeightRamp.size(); ++i) {
        const JcMinimapRampStop &hi = kHeightRamp[i];
        if (height_m > hi.height_m) {
            continue;
        }
        const JcMinimapRampStop &lo = kHeightRamp[i - 1];
        const double range = hi.height_m - lo.height_m;
        const double t = range > 0.0 ? (height_m - lo.height_m) / range : 0.0;
        const auto lerp = [t](std::uint8_t a, std::uint8_t b8) {
            return static_cast<std::uint8_t>(
                std::lround(static_cast<double>(a) + (static_cast<double>(b8) - a) * t));
        };
        r = lerp(lo.r, hi.r);
        g = lerp(lo.g, hi.g);
        b = lerp(lo.b, hi.b);
        return;
    }
    r = kHeightRamp.back().r;
    g = kHeightRamp.back().g;
    b = kHeightRamp.back().b;
}

// --- world -> map UV -------------------------------------------------------------

JcMinimapUv jc_minimap_world_to_uv(double world_x, double world_z) noexcept {
    const JcMinimapWorldBounds &bounds = jc_minimap_raster_plan().bounds;
    JcMinimapUv uv;
    uv.u = (world_x - bounds.origin_x) / bounds.span;
    uv.v = (world_z - bounds.origin_z) / bounds.span;
    return uv;
}

JcMinimapWorld jc_minimap_uv_to_world(double u, double v) noexcept {
    const JcMinimapWorldBounds &bounds = jc_minimap_raster_plan().bounds;
    JcMinimapWorld world;
    world.x = bounds.origin_x + u * bounds.span;
    world.z = bounds.origin_z + v * bounds.span;
    return world;
}

// --- assembled plan -------------------------------------------------------------

JcMinimapPlan jc_build_minimap_plan(const JcGuiHudCatalog *catalog) {
    JcMinimapPlan plan;
    plan.categories = jc_minimap_category_rules();
    plan.raster = jc_minimap_raster_plan();
    if (catalog != nullptr) {
        plan.gui_decoded = catalog->minimap.decoded;
        plan.minimap = catalog->minimap;
        plan.icons = jc_minimap_icon_table(*catalog);
    }
    plan.hash = jc_minimap_plan_hash(plan);
    return plan;
}

std::uint64_t jc_minimap_plan_hash(const JcMinimapPlan &plan) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u8(hash, plan.gui_decoded ? 1 : 0);
    mix_f32(hash, plan.minimap.x);
    mix_f32(hash, plan.minimap.y);
    mix_f32(hash, plan.minimap.width);
    mix_f32(hash, plan.minimap.height);
    mix_f32(hash, plan.minimap.padding);
    mix_u8(hash, plan.minimap.decoded ? 1 : 0);
    mix_u64(hash, static_cast<std::uint64_t>(plan.icons.size()));
    for (const JcMinimapIcon &icon : plan.icons) {
        mix_i32(hash, icon.index);
        mix_string(hash, icon.name);
        mix_string(hash, icon.display_name);
        mix_string(hash, icon.texture);
        mix_f32(hash, icon.half_width);
        mix_f32(hash, icon.half_height);
        mix_i32(hash, icon.category);
        mix_f32(hash, icon.offset);
        mix_f32(hash, icon.draw_order);
        mix_u8(hash, icon.starts_enabled ? 1 : 0);
        mix_u8(hash, static_cast<std::uint8_t>(icon.role));
        mix_u64(hash, static_cast<std::uint64_t>(icon.record_order));
        mix_u64(hash, static_cast<std::uint64_t>(icon.draw_rank));
    }
    mix_u64(hash, static_cast<std::uint64_t>(plan.categories.size()));
    for (const JcMinimapCategoryRule &rule : plan.categories) {
        mix_u8(hash, static_cast<std::uint8_t>(rule.category));
        mix_string(hash, rule.name);
        mix_u8(hash, static_cast<std::uint8_t>(rule.provenance));
        mix_u8(hash, rule.original_plots ? 1 : 0);
        mix_string(hash, rule.default_icon_name);
        mix_string(hash, rule.evidence);
    }
    mix_u64(hash, static_cast<std::uint64_t>(plan.raster.layers.size()));
    for (const JcMinimapRasterLayer &layer : plan.raster.layers) {
        mix_string(hash, layer.name);
        mix_u8(hash, static_cast<std::uint8_t>(layer.kind));
        mix_u8(hash, static_cast<std::uint8_t>(layer.provenance));
        mix_string(hash, layer.evidence);
    }
    mix_f64(hash, plan.raster.bounds.origin_x);
    mix_f64(hash, plan.raster.bounds.origin_z);
    mix_f64(hash, plan.raster.bounds.span);
    mix_u32(hash, plan.raster.bounds.texels);
    mix_f64(hash, plan.raster.bounds.cell_m);
    mix_u8(hash, plan.raster.bounds.decoded ? 1 : 0);
    mix_u8(hash, plan.raster.ocean_r);
    mix_u8(hash, plan.raster.ocean_g);
    mix_u8(hash, plan.raster.ocean_b);
    return hash;
}

// --- per-frame state --------------------------------------------------------------

namespace {

const JcMinimapCategoryRule *category_rule(JcMinimapMarkerCategory category) noexcept {
    const std::vector<JcMinimapCategoryRule> &rules = jc_minimap_category_rules();
    for (const JcMinimapCategoryRule &rule : rules) {
        if (rule.category == category) {
            return &rule;
        }
    }
    return nullptr;
}

const JcMinimapIcon *resolve_icon(const JcMinimapPlan &plan, const JcMinimapIconInput &input,
                                  const JcMinimapCategoryRule &rule, std::string &requested_name) {
    if (input.icon_index >= 0) {
        const JcMinimapIcon *icon = jc_minimap_find_icon(plan.icons, input.icon_index);
        if (icon != nullptr) {
            requested_name = icon->name;
            return icon;
        }
        requested_name = "index:" + std::to_string(input.icon_index);
        return nullptr;
    }
    requested_name = !input.icon_name.empty() ? input.icon_name : rule.default_icon_name;
    if (const JcMinimapIcon *icon = jc_minimap_find_icon(plan.icons, requested_name)) {
        return icon;
    }
    // Fall back to the first shipped record of the category's documented role
    // (the authored names carry suffixes: icon_interestpoint_*).
    JcMinimapIconRole role = JcMinimapIconRole::unknown;
    switch (input.category) {
    case JcMinimapMarkerCategory::objective:
        role = JcMinimapIconRole::objective;
        break;
    case JcMinimapMarkerCategory::interest:
        role = JcMinimapIconRole::interest;
        break;
    default:
        break;
    }
    if (role != JcMinimapIconRole::unknown) {
        for (const JcMinimapIcon &icon : plan.icons) {
            if (icon.role == role) {
                return &icon;
            }
        }
    }
    return nullptr;
}

} // namespace

JCResult<JcMinimapState> jc_compose_minimap_state(const JcMinimapPlan &plan,
                                                  const JcMinimapInput &input) {
    if (input.viewport.width <= 0 || input.viewport.height <= 0) {
        return JCResult<JcMinimapState>::err(
            make_minimap_error(JCErrorCode::invalid_argument, "viewport must be positive"));
    }
    if (!std::isfinite(input.player_x) || !std::isfinite(input.player_z) ||
        !std::isfinite(input.heading) || !std::isfinite(input.hspeed)) {
        return JCResult<JcMinimapState>::err(
            make_minimap_error(JCErrorCode::invalid_argument, "non-finite player/heading/speed"));
    }
    if (!std::isfinite(input.dt) || input.dt < 0.0) {
        return JCResult<JcMinimapState>::err(
            make_minimap_error(JCErrorCode::invalid_argument, "dt must be finite and >= 0"));
    }
    if (!std::isfinite(input.zoom_z) || input.zoom_z <= 0.0) {
        return JCResult<JcMinimapState>::err(
            make_minimap_error(JCErrorCode::invalid_argument, "zoom must be finite and > 0"));
    }
    const JcNormRect norm =
        plan.minimap.decoded && plan.minimap.width > 0.0f
            ? JcNormRect{plan.minimap.x, plan.minimap.y, plan.minimap.width, plan.minimap.height}
            : kCguiMiniMapNormRect;
    const JCResult<JcRect> rect_result = norm_rect_to_px(norm, input.viewport);
    if (!rect_result.has_value()) {
        return JCResult<JcMinimapState>::err(rect_result.error());
    }

    JcMinimapState state;
    state.minimap_px = rect_result.value();
    if (state.minimap_px.w <= 0 || state.minimap_px.h <= 0) {
        return JCResult<JcMinimapState>::err(make_minimap_error(
            JCErrorCode::invalid_argument, "minimap rect has a non-positive extent"));
    }

    // Decoded zoom curve (decoding-reference 6.3). dt = 0 keeps z.
    JcMinimapZoom zoom(input.zoom_z);
    state.zoom_z = input.dt > 0.0 ? zoom.step(input.hspeed, input.dt) : input.zoom_z;
    state.radius_m = JcMinimapZoom::map_radius_m(state.zoom_z, norm.w);

    // Decoded policy composition (decoding-reference 6.5): heading-up map.
    const bool heading_up = input.orientation == JcMapOrientation::heading_up;
    state.icon_y_up = heading_up;
    state.map_rotation_rad = heading_up ? (3.14159265358979323846 + input.heading) : 0.0;
    state.compass = compass_geometry(state.minimap_px, input.heading);
    state.north_sx = state.compass.north_sx;
    state.north_sy = state.compass.north_sy;
    // `native`: Godot's Control.rotation is clockwise on screen (y down);
    // heading-up keeps the arrow up, north-up rotates it with the yaw
    // (facing +z is down on an unrotated map).
    state.player_arrow_rotation_rad = heading_up ? 0.0 : (3.14159265358979323846 - input.heading);

    const double centre_x =
        static_cast<double>(state.minimap_px.x) + static_cast<double>(state.minimap_px.w) * 0.5;
    const double centre_y =
        static_cast<double>(state.minimap_px.y) + static_cast<double>(state.minimap_px.h) * 0.5;
    const double half_w = static_cast<double>(state.minimap_px.w - 1) * 0.5;
    const double half_h = static_cast<double>(state.minimap_px.h - 1) * 0.5;

    for (std::size_t i = 0; i < input.icons.size(); ++i) {
        const JcMinimapIconInput &icon_input = input.icons[i];
        if (!icon_input.enabled) {
            ++state.disabled;
            continue;
        }
        const JcMinimapCategoryRule *rule = category_rule(icon_input.category);
        if (rule == nullptr) {
            ++state.policy_skipped;
            continue;
        }
        if (!rule->original_plots) {
            const bool native_enabled = (icon_input.category == JcMinimapMarkerCategory::actor &&
                                         input.native_actor_markers) ||
                                        (icon_input.category == JcMinimapMarkerCategory::vehicle &&
                                         input.native_vehicle_markers);
            if (!native_enabled) {
                ++state.policy_skipped;
                continue;
            }
        }
        if (!std::isfinite(icon_input.x) || !std::isfinite(icon_input.z)) {
            ++state.skipped;
            continue;
        }
        std::string requested_name;
        const JcMinimapIcon *icon = resolve_icon(plan, icon_input, *rule, requested_name);

        // Reuse the hud_layout decoded marker policy exactly (objectives
        // clamp, every other kind outside the radius is skipped).
        const JcMapMarker marker{
            icon_input.category == JcMinimapMarkerCategory::objective ? JcMarkerKind::objective
                                                                      : JcMarkerKind::interest,
            icon_input.x,
            icon_input.z,
            icon != nullptr && icon->index >= 0 ? static_cast<std::uint32_t>(icon->index)
                                                : kMapIconTypeFirst,
        };
        const JcMarkerPass pass =
            project_markers(std::span<const JcMapMarker>(&marker, 1), input.player_x,
                            input.player_z, input.heading, state.radius_m, input.orientation);
        if (pass.placed.empty()) {
            ++state.skipped;
            continue;
        }
        const JcProjectedMarker &projected = pass.placed.front();

        JcMinimapPlacedIcon placed;
        placed.category = icon_input.category;
        placed.icon_index = icon != nullptr ? icon->index : -1;
        placed.icon_name = requested_name;
        placed.texture = icon != nullptr ? icon->texture : std::string();
        placed.placeholder = icon == nullptr;
        placed.rel_x = projected.rel_x;
        placed.rel_y = projected.rel_y;
        placed.world_x = icon_input.x;
        placed.world_z = icon_input.z;
        placed.clamped = projected.clamped;
        placed.input_order = i;
        placed.draw_order = icon != nullptr ? icon->draw_order : 0.0f;
        if (placed.placeholder) {
            ++state.unresolved;
        }
        // `native`: half extent as a fraction of the decoded minimap rect
        // width (the hud_layout header says the render layer scales the
        // extents; this rule is one labelled choice, A/B switchable).
        placed.half_extent_px_x = static_cast<double>(icon != nullptr ? icon->half_width : 0.0f) *
                                  static_cast<double>(state.minimap_px.w);
        placed.half_extent_px_y = static_cast<double>(icon != nullptr ? icon->half_height : 0.0f) *
                                  static_cast<double>(state.minimap_px.w);
        placed.w = std::max<std::int32_t>(2, round_px(2.0 * placed.half_extent_px_x));
        placed.h = std::max<std::int32_t>(2, round_px(2.0 * placed.half_extent_px_y));
        // `native`: rel (0,0) is the rect centre. Heading-up draws rel_y up
        // (the player's forward is up); north-up draws the unrotated map with
        // screen y down (world +z down), matching the icon_y_up flag.
        const std::int32_t px_x = round_px(centre_x + placed.rel_x * half_w);
        const std::int32_t px_y = heading_up ? round_px(centre_y - placed.rel_y * half_h)
                                             : round_px(centre_y + placed.rel_y * half_h);
        placed.x = px_x - placed.w / 2;
        placed.y = px_y - placed.h / 2;
        state.icons.push_back(std::move(placed));
    }

    // `native`: stable ascending draw order over the placed list, ties keep
    // input order; the stored vector is the draw order.
    std::stable_sort(state.icons.begin(), state.icons.end(),
                     [](const JcMinimapPlacedIcon &a, const JcMinimapPlacedIcon &b) {
        if (a.draw_order != b.draw_order) {
            return a.draw_order < b.draw_order;
        }
        return a.input_order < b.input_order;
    });
    for (std::size_t i = 0; i < state.icons.size(); ++i) {
        state.icons[i].draw_rank = i;
    }
    state.hash = jc_minimap_state_hash(state);
    return JCResult<JcMinimapState>::ok(std::move(state));
}

std::uint64_t jc_minimap_state_hash(const JcMinimapState &state) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_i32(hash, state.minimap_px.x);
    mix_i32(hash, state.minimap_px.y);
    mix_i32(hash, state.minimap_px.w);
    mix_i32(hash, state.minimap_px.h);
    mix_f64(hash, state.zoom_z);
    mix_f64(hash, state.radius_m);
    mix_f64(hash, state.map_rotation_rad);
    mix_u8(hash, state.icon_y_up ? 1 : 0);
    mix_f64(hash, state.north_sx);
    mix_f64(hash, state.north_sy);
    mix_f64(hash, state.player_arrow_rotation_rad);
    mix_i32(hash, state.compass.disc_diameter_px);
    mix_i32(hash, state.compass.arrow_length_px);
    mix_i32(hash, state.compass.disc_center_x);
    mix_i32(hash, state.compass.disc_center_y);
    mix_u64(hash, static_cast<std::uint64_t>(state.skipped));
    mix_u64(hash, static_cast<std::uint64_t>(state.policy_skipped));
    mix_u64(hash, static_cast<std::uint64_t>(state.disabled));
    mix_u64(hash, static_cast<std::uint64_t>(state.unresolved));
    for (const JcMinimapPlacedIcon &icon : state.icons) {
        mix_u8(hash, static_cast<std::uint8_t>(icon.category));
        mix_i32(hash, icon.icon_index);
        mix_string(hash, icon.icon_name);
        mix_string(hash, icon.texture);
        mix_u8(hash, icon.placeholder ? 1 : 0);
        mix_f64(hash, icon.half_extent_px_x);
        mix_f64(hash, icon.half_extent_px_y);
        mix_f64(hash, icon.rel_x);
        mix_f64(hash, icon.rel_y);
        mix_f64(hash, icon.world_x);
        mix_f64(hash, icon.world_z);
        mix_i32(hash, icon.x);
        mix_i32(hash, icon.y);
        mix_i32(hash, icon.w);
        mix_i32(hash, icon.h);
        mix_f32(hash, icon.draw_order);
        mix_u64(hash, static_cast<std::uint64_t>(icon.draw_rank));
        mix_u64(hash, static_cast<std::uint64_t>(icon.input_order));
        mix_u8(hash, icon.clamped ? 1 : 0);
    }
    return hash;
}

} // namespace just_godot
