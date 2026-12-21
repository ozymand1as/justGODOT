// Minimap plan/state tests (docs/playability-plan.md W9.4;
// src/runtime/minimap_plan.hpp). Synthetic records only in the base run: no
// corpus, no Godot, no wall clock, no randomness, no original assets. The last
// TEST_CASE is the opt-in corpus census (JC_GAME_ROOT) and skips itself when
// the variable is unset.
//
// Covers: the draw-ordered icon table (stable ascending decoded draw_order,
// shipped-order ties), the native icon-role name rule, the marker category
// policy (decoded objective/interest, native actor/vehicle opt-ins), the
// raster stack provenance, the decoded world->map UV bounds, the native
// height ramp, the decoded zoom curve applied per frame, the decoded marker
// policy reused from hud_layout, heading-up/north-up placement and rotation,
// labelled fallbacks for unresolved icons, plan/state determinism and hash
// sensitivity.
#include "runtime/minimap_plan.hpp"

#include "archive/archive_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <numbers>
#include <span>
#include <string>
#include <vector>

using Catch::Approx;
using namespace just_godot;

namespace {

JcGuiMapIconType icon_type(int index, std::string name, std::string texture, float half_w,
                           float half_h, float draw_order, int category = 0) {
    JcGuiMapIconType type;
    type.index = index;
    type.name = std::move(name);
    type.display_name = type.name;
    type.texture = std::move(texture);
    type.half_width = half_w;
    type.half_height = half_h;
    type.category = category;
    type.draw_order = draw_order;
    return type;
}

JcGuiHudCatalog synthetic_catalog() {
    JcGuiHudCatalog catalog;
    catalog.minimap = JcGuiMiniMapLayout{0.874f, 0.00995f, 0.112f, 0.16f, 0.035f, true};
    // Shipped-order records with mixed draw orders (0 / -1 / 0 / 1).
    catalog.icon_types.push_back(icon_type(
        172, "icon_interestpoint_1", "gui\\pda_icon_interest.dds", 0.011745f, 0.00875f, 0.0f, 3));
    catalog.icon_types.push_back(icon_type(176, "icon_objective", "gui\\pda_icon_objective.dds",
                                           0.02429f, 0.01862f, -1.0f, 2));
    catalog.icon_types.push_back(
        icon_type(175, "icon_briefing", "gui\\pda_icon_briefing.dds", 0.02f, 0.015f, 0.0f, 1));
    catalog.icon_types.push_back(
        icon_type(170, "icon_other", "gui\\pda_icon_other.dds", 0.01f, 0.01f, 1.0f, 0));
    return catalog;
}

JcMinimapPlan synthetic_plan() {
    const JcGuiHudCatalog catalog = synthetic_catalog();
    return jc_build_minimap_plan(&catalog);
}

JcMinimapInput base_input(const JcMinimapPlan &plan) {
    (void)plan;
    JcMinimapInput input;
    input.viewport = JcViewport{640, 480};
    input.player_x = 1000.0;
    input.player_z = -500.0;
    input.heading = 0.0;
    input.zoom_z = 0.5;
    return input;
}

} // namespace

// --- icon table -------------------------------------------------------------------

TEST_CASE("minimap icon table applies the decoded draw order stably", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    REQUIRE(plan.icons.size() == 4);
    // -1 draws first; the two 0-order records keep shipped order; 1 last.
    REQUIRE(plan.icons[0].index == 176);
    REQUIRE(plan.icons[1].index == 172);
    REQUIRE(plan.icons[2].index == 175);
    REQUIRE(plan.icons[3].index == 170);
    for (std::size_t i = 0; i < plan.icons.size(); ++i) {
        REQUIRE(plan.icons[i].draw_rank == i);
        REQUIRE(plan.icons[i].record_order == (i == 0 ? 1u : (i == 1 ? 0u : (i == 2 ? 2u : 3u))));
    }
    // The decoded record fields survive verbatim.
    REQUIRE(plan.icons[0].texture == "gui\\pda_icon_objective.dds");
    REQUIRE(plan.icons[0].half_width == Approx(0.02429f));
    REQUIRE(plan.icons[0].half_height == Approx(0.01862f));
}

TEST_CASE("minimap icon roles follow the native name rule", "[minimap]") {
    REQUIRE(jc_minimap_icon_role("ICON_OBJECTIVE") == JcMinimapIconRole::objective);
    REQUIRE(jc_minimap_icon_role("icon_briefing") == JcMinimapIconRole::briefing);
    REQUIRE(jc_minimap_icon_role("icon_interestpoint_3") == JcMinimapIconRole::interest);
    REQUIRE(jc_minimap_icon_role("icon_player") == JcMinimapIconRole::player);
    REQUIRE(jc_minimap_icon_role("aa_gun") == JcMinimapIconRole::unknown);
    REQUIRE(jc_minimap_icon_role("") == JcMinimapIconRole::unknown);
    REQUIRE(std::string(jc_minimap_icon_role_name(JcMinimapIconRole::interest)) == "interest");
    const JcMinimapPlan plan = synthetic_plan();
    REQUIRE(jc_minimap_find_icon(plan.icons, 176) != nullptr);
    REQUIRE(jc_minimap_find_icon(plan.icons, "ICON_BRIEFING") != nullptr);
    REQUIRE(jc_minimap_find_icon(plan.icons, 999) == nullptr);
    REQUIRE(jc_minimap_find_icon(plan.icons, "absent") == nullptr);
}

TEST_CASE("minimap marker categories keep decoded and native apart", "[minimap]") {
    const std::vector<JcMinimapCategoryRule> &rules = jc_minimap_category_rules();
    REQUIRE(rules.size() == 4);
    for (std::size_t i = 0; i < rules.size(); ++i) {
        REQUIRE(static_cast<std::size_t>(rules[i].category) == i);
        REQUIRE(!rules[i].name.empty());
        REQUIRE(!rules[i].evidence.empty());
        REQUIRE((!rules[i].default_icon_name.empty() ||
                 rules[i].category == JcMinimapMarkerCategory::actor ||
                 rules[i].category == JcMinimapMarkerCategory::vehicle));
    }
    REQUIRE(rules[0].provenance == JcHudProvenance::decoded);
    REQUIRE(rules[0].original_plots);
    REQUIRE(rules[0].default_icon_name == "icon_objective");
    REQUIRE(rules[1].provenance == JcHudProvenance::decoded);
    REQUIRE(rules[1].original_plots);
    REQUIRE(rules[2].provenance == JcHudProvenance::native);
    REQUIRE_FALSE(rules[2].original_plots);
    REQUIRE(rules[3].provenance == JcHudProvenance::native);
    REQUIRE_FALSE(rules[3].original_plots);
    REQUIRE(std::string(jc_minimap_marker_category_name(JcMinimapMarkerCategory::vehicle)) ==
            "vehicle");
}

// --- raster -----------------------------------------------------------------------

TEST_CASE("minimap raster stack keeps decoded and native layers apart", "[minimap]") {
    const JcMinimapRasterPlan &raster = jc_minimap_raster_plan();
    REQUIRE(raster.layers.size() == 6);
    std::size_t decoded = 0;
    std::size_t native = 0;
    for (const JcMinimapRasterLayer &layer : raster.layers) {
        REQUIRE(!layer.name.empty());
        REQUIRE(!layer.evidence.empty());
        if (layer.provenance == JcHudProvenance::decoded) {
            ++decoded;
        } else if (layer.provenance == JcHudProvenance::native) {
            ++native;
        }
    }
    REQUIRE(decoded == 4); // mask, ocean, frame, compass
    REQUIRE(native == 2);  // world-data bake, raster strip blend
    REQUIRE(raster.bounds.decoded);
    REQUIRE(raster.bounds.origin_x == Approx(-16384.0));
    REQUIRE(raster.bounds.origin_z == Approx(-16384.0));
    REQUIRE(raster.bounds.span == Approx(32768.0));
    REQUIRE(raster.bounds.texels == 512);
    REQUIRE(raster.bounds.cell_m == Approx(64.0));
    REQUIRE(raster.ocean_r == 107);
    REQUIRE(raster.ocean_g == 130);
    REQUIRE(raster.ocean_b == 99);
    REQUIRE(std::string(jc_minimap_raster_kind_name(JcMinimapRasterKind::mask)) == "mask");
    REQUIRE(std::string(jc_minimap_raster_kind_name(JcMinimapRasterKind::world_data_bake)) ==
            "world_data_bake");
    REQUIRE(raster.layers.front().kind == JcMinimapRasterKind::world_data_bake);
}

TEST_CASE("minimap world to UV uses the decoded 32768 m grid", "[minimap]") {
    const JcMinimapUv low = jc_minimap_world_to_uv(-16384.0, -16384.0);
    REQUIRE(low.u == Approx(0.0));
    REQUIRE(low.v == Approx(0.0));
    const JcMinimapUv high = jc_minimap_world_to_uv(16384.0, 16384.0);
    REQUIRE(high.u == Approx(1.0));
    REQUIRE(high.v == Approx(1.0));
    const JcMinimapUv middle = jc_minimap_world_to_uv(0.0, 0.0);
    REQUIRE(middle.u == Approx(0.5));
    REQUIRE(middle.v == Approx(0.5));
    // One 64 m cell is one texel.
    const JcMinimapUv cell = jc_minimap_world_to_uv(-16384.0 + 64.0, -16384.0);
    REQUIRE(cell.u == Approx(1.0 / 512.0));
    // Inverse round trip.
    const JcMinimapWorld world = jc_minimap_uv_to_world(middle.u, middle.v);
    REQUIRE(world.x == Approx(0.0));
    REQUIRE(world.z == Approx(0.0));
    // Outside the island is not clamped (ocean/mask fallback is the caller's).
    const JcMinimapUv outside = jc_minimap_world_to_uv(-40000.0, 40000.0);
    REQUIRE(outside.u < 0.0);
    REQUIRE(outside.v > 1.0);
}

TEST_CASE("minimap height ramp interpolates and clamps", "[minimap]") {
    const JcMinimapRampStop *stops = jc_minimap_height_ramp();
    REQUIRE(stops[0].height_m == Approx(35.0));
    REQUIRE(stops[9].height_m == Approx(250.0));
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    jc_minimap_height_ramp_color(-100.0, r, g, b);
    REQUIRE(r == 102);
    REQUIRE(g == 122);
    REQUIRE(b == 96);
    jc_minimap_height_ramp_color(10000.0, r, g, b);
    REQUIRE(r == 62);
    REQUIRE(g == 67);
    REQUIRE(b == 31);
    // Midpoint between 52.5 (102,122,96) and 62.5 (107,128,99).
    jc_minimap_height_ramp_color(57.5, r, g, b);
    REQUIRE(r == 105); // 102 + (107-102)*0.5 = 104.5 -> 105 (lround half away)
    REQUIRE(g == 125);
    REQUIRE(b == 98); // 96 + 3*0.5 = 97.5 -> 98
    // A non-finite height is the first stop, never a crash.
    jc_minimap_height_ramp_color(std::nan(""), r, g, b);
    REQUIRE(r == 102);
}

// --- plan determinism -------------------------------------------------------------

TEST_CASE("minimap plan is deterministic and hash-sensitive", "[minimap]") {
    const JcMinimapPlan first = synthetic_plan();
    const JcMinimapPlan second = synthetic_plan();
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.hash != 0);
    REQUIRE(first.gui_decoded);
    REQUIRE(first.minimap.width == Approx(0.112f));
    // Without a catalog the pure plan has no icons but keeps the fixed tables.
    const JcMinimapPlan empty = jc_build_minimap_plan(nullptr);
    REQUIRE(empty.icons.empty());
    REQUIRE_FALSE(empty.gui_decoded);
    REQUIRE(empty.categories.size() == 4);
    REQUIRE(empty.raster.layers.size() == 6);
    REQUIRE(empty.hash != first.hash);
    // One changed decoded field changes the hash.
    JcGuiHudCatalog changed_catalog = synthetic_catalog();
    changed_catalog.icon_types[0].draw_order = 7.0f;
    const JcMinimapPlan changed = jc_build_minimap_plan(&changed_catalog);
    REQUIRE(changed.hash != first.hash);
}

// --- per-frame state --------------------------------------------------------------

TEST_CASE("minimap state applies the decoded rect and zoom curve", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    const JcMinimapState state = jc_compose_minimap_state(plan, base_input(plan)).value();
    REQUIRE(state.minimap_px.x == 559);
    REQUIRE(state.minimap_px.y == 5);
    REQUIRE(state.minimap_px.w == 72);
    REQUIRE(state.minimap_px.h == 77);
    REQUIRE(state.zoom_z == Approx(0.5));
    REQUIRE(state.radius_m == Approx(JcMinimapZoom::map_radius_m(0.5)));

    // dt = 0 keeps z; a fast step moves toward the decoded 0.3 floor.
    JcMinimapInput input = base_input(plan);
    input.hspeed = 100.0;
    input.dt = 1.0;
    const JcMinimapState fast = jc_compose_minimap_state(plan, input).value();
    REQUIRE(fast.zoom_z < 0.5);
    REQUIRE(fast.zoom_z >= 0.3);
    REQUIRE(fast.radius_m > state.radius_m);
    input.dt = 0.0;
    const JcMinimapState kept = jc_compose_minimap_state(plan, input).value();
    REQUIRE(kept.zoom_z == Approx(0.5));
}

TEST_CASE("minimap state validates its inputs", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    input.viewport = JcViewport{0, 480};
    REQUIRE_FALSE(jc_compose_minimap_state(plan, input).has_value());
    input = base_input(plan);
    input.zoom_z = 0.0;
    REQUIRE_FALSE(jc_compose_minimap_state(plan, input).has_value());
    input = base_input(plan);
    input.dt = -1.0;
    REQUIRE_FALSE(jc_compose_minimap_state(plan, input).has_value());
    input = base_input(plan);
    input.heading = std::nan("");
    REQUIRE_FALSE(jc_compose_minimap_state(plan, input).has_value());
}

TEST_CASE("minimap places markers with the decoded policy", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    std::vector<JcMinimapIconInput> icons;
    JcMinimapIconInput objective;
    objective.category = JcMinimapMarkerCategory::objective;
    objective.x = input.player_x;
    objective.z = input.player_z;
    icons.push_back(objective);
    // Far objective: clamps to the edge.
    objective.x = input.player_x + 100000.0;
    icons.push_back(objective);
    // Far interest: skipped.
    JcMinimapIconInput interest;
    interest.category = JcMinimapMarkerCategory::interest;
    interest.x = input.player_x + 100000.0;
    interest.z = input.player_z;
    icons.push_back(interest);
    // Actor without the native opt-in: policy-skipped.
    JcMinimapIconInput actor;
    actor.category = JcMinimapMarkerCategory::actor;
    actor.x = input.player_x + 10.0;
    actor.z = input.player_z;
    icons.push_back(actor);
    // Disabled input.
    JcMinimapIconInput disabled;
    disabled.category = JcMinimapMarkerCategory::objective;
    disabled.enabled = false;
    icons.push_back(disabled);
    input.icons = std::span<const JcMinimapIconInput>(icons);

    const JcMinimapState state = jc_compose_minimap_state(plan, input).value();
    REQUIRE(state.icons.size() == 2);
    REQUIRE(state.skipped == 1);
    REQUIRE(state.policy_skipped == 1);
    REQUIRE(state.disabled == 1);
    // The centred objective lands on the rect centre.
    const JcMinimapPlacedIcon &centre =
        state.icons[0].input_order == 0 ? state.icons[0] : state.icons[1];
    REQUIRE(std::abs(centre.x + centre.w / 2 - (559 + 72 / 2)) <= 1);
    REQUIRE(std::abs(centre.y + centre.h / 2 - (5 + 77 / 2)) <= 1);
    REQUIRE_FALSE(centre.clamped);
    // The far objective is pulled onto the unit circle and clamped.
    const JcMinimapPlacedIcon &edge =
        state.icons[0].input_order == 1 ? state.icons[0] : state.icons[1];
    REQUIRE(edge.clamped);
    const double length = std::sqrt(edge.rel_x * edge.rel_x + edge.rel_y * edge.rel_y);
    REQUIRE(length == Approx(1.0));

    // With the native opt-in the actor is placed (as a labelled placeholder:
    // no actor icon type exists).
    input.native_actor_markers = true;
    const JcMinimapState with_actor = jc_compose_minimap_state(plan, input).value();
    REQUIRE(with_actor.policy_skipped == 0);
    REQUIRE(with_actor.icons.size() == 3);
    bool actor_placeholder = false;
    for (const JcMinimapPlacedIcon &icon : with_actor.icons) {
        if (icon.category == JcMinimapMarkerCategory::actor) {
            actor_placeholder = icon.placeholder;
            REQUIRE(icon.texture.empty());
            REQUIRE(icon.icon_name.empty());
        }
    }
    REQUIRE(actor_placeholder);
}

TEST_CASE("minimap heading-up centers forward up and rotates the map", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    input.heading = 0.0;
    std::vector<JcMinimapIconInput> icons;
    JcMinimapIconInput ahead;
    ahead.category = JcMinimapMarkerCategory::objective;
    ahead.x = input.player_x;
    ahead.z = input.player_z + 50.0;
    icons.push_back(ahead);
    input.icons = std::span<const JcMinimapIconInput>(icons);
    const JcMinimapState state = jc_compose_minimap_state(plan, input).value();
    REQUIRE(state.icon_y_up);
    REQUIRE(state.map_rotation_rad == Approx(std::numbers::pi));
    REQUIRE(state.player_arrow_rotation_rad == Approx(0.0));
    REQUIRE(state.icons.size() == 1);
    // Forward (world +z at heading 0) is up on screen.
    REQUIRE(state.icons[0].rel_y > 0.0);
    REQUIRE(state.icons[0].world_z == Approx(input.player_z + 50.0));
    REQUIRE(state.icons[0].y + state.icons[0].h / 2 < 5 + 77 / 2);

    // North-up is the native unrotated map: no map rotation, y-down
    // placement, arrow rotated with the yaw.
    input.orientation = JcMapOrientation::north_up;
    const JcMinimapState north = jc_compose_minimap_state(plan, input).value();
    REQUIRE_FALSE(north.icon_y_up);
    REQUIRE(north.map_rotation_rad == Approx(0.0));
    REQUIRE(north.player_arrow_rotation_rad == Approx(std::numbers::pi));
    REQUIRE(north.icons[0].y + north.icons[0].h / 2 > 5 + 77 / 2);
    // Decoded north vector: -sin(h), cos(h).
    REQUIRE(north.north_sx == Approx(0.0));
    REQUIRE(north.north_sy == Approx(1.0));
    input.heading = std::numbers::pi / 2.0;
    const JcMinimapState turned = jc_compose_minimap_state(plan, input).value();
    REQUIRE(turned.north_sx == Approx(-1.0));
    REQUIRE(turned.north_sy == Approx(0.0).margin(1e-12));
}

TEST_CASE("minimap respects icon draw order", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    std::vector<JcMinimapIconInput> icons(3);
    icons[0].category = JcMinimapMarkerCategory::interest;
    icons[0].icon_name = "icon_other"; // draw order 1
    icons[1].category = JcMinimapMarkerCategory::objective;
    icons[1].icon_index = 176; // draw order -1
    icons[2].category = JcMinimapMarkerCategory::interest;
    icons[2].icon_name = "icon_interestpoint_1"; // draw order 0
    for (JcMinimapIconInput &icon : icons) {
        icon.x = input.player_x + 10.0;
        icon.z = input.player_z;
    }
    input.icons = std::span<const JcMinimapIconInput>(icons);
    const JcMinimapState state = jc_compose_minimap_state(plan, input).value();
    REQUIRE(state.icons.size() == 3);
    REQUIRE(state.icons[0].icon_index == 176);
    REQUIRE(state.icons[1].icon_name == "icon_interestpoint_1");
    REQUIRE(state.icons[2].icon_name == "icon_other");
    for (std::size_t i = 0; i < state.icons.size(); ++i) {
        REQUIRE(state.icons[i].draw_rank == i);
    }
}

TEST_CASE("minimap labels unresolved icons as placeholders", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    JcMinimapIconInput unknown;
    unknown.category = JcMinimapMarkerCategory::objective;
    unknown.icon_index = 999;
    unknown.x = input.player_x + 5.0;
    unknown.z = input.player_z;
    const std::span<const JcMinimapIconInput> icons(&unknown, 1);
    input.icons = icons;
    const JcMinimapState state = jc_compose_minimap_state(plan, input).value();
    REQUIRE(state.icons.size() == 1);
    REQUIRE(state.icons[0].placeholder);
    REQUIRE(state.icons[0].icon_index == -1);
    REQUIRE(state.icons[0].icon_name == "index:999");
    REQUIRE(state.icons[0].texture.empty());
    REQUIRE(state.unresolved == 1);
}

TEST_CASE("minimap state is deterministic and hash-sensitive", "[minimap]") {
    const JcMinimapPlan plan = synthetic_plan();
    JcMinimapInput input = base_input(plan);
    JcMinimapIconInput marker;
    marker.category = JcMinimapMarkerCategory::objective;
    marker.x = input.player_x + 25.0;
    marker.z = input.player_z - 5.0;
    const std::span<const JcMinimapIconInput> icons(&marker, 1);
    input.icons = icons;
    const JcMinimapState first = jc_compose_minimap_state(plan, input).value();
    const JcMinimapState second = jc_compose_minimap_state(plan, input).value();
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.hash != 0);
    REQUIRE(jc_minimap_state_hash(first) == first.hash);
    input.heading = 1.25;
    const JcMinimapState turned = jc_compose_minimap_state(plan, input).value();
    REQUIRE(turned.hash != first.hash);
}

// --- corpus census (opt-in) ---------------------------------------------------------

TEST_CASE("corpus: minimap records and art resolve when JC_GAME_ROOT is set", "[minimap][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const JCResult<ArchiveReader> reader_result = ArchiveReader::open_directory(dir);
    REQUIRE(reader_result.has_value());
    const ArchiveReader &reader = reader_result.value();

    // One pass over the SARC entry tables: lowercase basename -> first match.
    std::map<std::string, SarcMatch> entries;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> sarc = reader.list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const SarcEntry &entry : sarc.value()) {
            std::string base = entry.name;
            const std::size_t slash = base.find_last_of("/\\");
            if (slash != std::string::npos) {
                base = base.substr(slash + 1);
            }
            for (char &character : base) {
                character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
            }
            entries.emplace(base, SarcMatch{0, record, 0, entry.name, entry.offset, entry.size});
        }
    }
    const auto read_named = [&](std::string_view name) -> std::vector<std::uint8_t> {
        std::string base(name);
        const std::size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) {
            base = base.substr(slash + 1);
        }
        for (char &character : base) {
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        }
        const auto found = entries.find(base);
        REQUIRE(found != entries.end());
        JCResult<std::vector<std::uint8_t>> bytes =
            reader.read_entry_bounded(found->second.record, found->second.name);
        REQUIRE(bytes.has_value());
        return std::move(bytes).value();
    };
    const auto exists = [&](std::string_view name) {
        std::string base(name);
        const std::size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) {
            base = base.substr(slash + 1);
        }
        for (char &character : base) {
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        }
        return entries.count(base) != 0;
    };

    const std::vector<std::uint8_t> gui_bytes = read_named("gui_pc.bl");
    const JCResult<JcGuiHudCatalog> catalog_result = jc_parse_gui_hud(
        std::span<const std::uint8_t>(gui_bytes.data(), gui_bytes.size()), "gui_pc.bl");
    REQUIRE(catalog_result.has_value());
    const JcMinimapPlan plan = jc_build_minimap_plan(&catalog_result.value());
    REQUIRE(plan.gui_decoded);
    REQUIRE(plan.minimap.x == Approx(0.874f));
    REQUIRE(plan.icons.size() == 25);

    // Census: roles, categories, draw orders, extents and texture resolution.
    std::map<std::string, int> role_counts;
    std::map<int, int> category_counts;
    std::map<float, int> draw_order_counts;
    std::size_t index_min = 1000;
    std::size_t index_max = 0;
    std::size_t textures_present = 0;
    std::size_t enabled = 0;
    for (const JcMinimapIcon &icon : plan.icons) {
        ++role_counts[jc_minimap_icon_role_name(icon.role)];
        ++category_counts[icon.category];
        ++draw_order_counts[icon.draw_order];
        index_min = std::min<std::size_t>(index_min, static_cast<std::size_t>(icon.index));
        index_max = std::max<std::size_t>(index_max, static_cast<std::size_t>(icon.index));
        if (exists(icon.texture)) {
            ++textures_present;
        }
        if (icon.starts_enabled) {
            ++enabled;
        }
    }
    // WARN prints the census unconditionally (INFO would only surface on a
    // failing assertion); counts are reported, never asserted as a policy.
    WARN("icon census: " + std::to_string(plan.icons.size()) + " records, indices " +
         std::to_string(index_min) + ".." + std::to_string(index_max) + ", start-enabled " +
         std::to_string(enabled) + ", textures present " + std::to_string(textures_present));
    for (const auto &entry : role_counts) {
        WARN("role " << entry.first << ": " << entry.second);
    }
    for (const auto &entry : category_counts) {
        WARN("authored category " << entry.first << ": " << entry.second);
    }
    for (const auto &entry : draw_order_counts) {
        WARN("draw order " << entry.first << ": " << entry.second);
    }
    REQUIRE(index_min >= 160);
    REQUIRE(index_max <= 179);
    REQUIRE(textures_present == plan.icons.size());
    REQUIRE(role_counts.count("objective") == 1);
    REQUIRE(role_counts.at("objective") == 1);
    REQUIRE(role_counts.count("interest") == 1);
    REQUIRE(role_counts.at("interest") > 0);

    // A synthetic frame over the real table: every shipped icon type places
    // (a stack of markers at the player centre), in draw order, with art.
    std::vector<JcMinimapIconInput> inputs(plan.icons.size());
    for (std::size_t i = 0; i < plan.icons.size(); ++i) {
        inputs[i].category = plan.icons[i].role == JcMinimapIconRole::interest
                                 ? JcMinimapMarkerCategory::interest
                                 : JcMinimapMarkerCategory::objective;
        inputs[i].icon_index = plan.icons[i].index;
        inputs[i].x = 14804.621;
        inputs[i].z = -13790.724;
    }
    JcMinimapInput frame;
    frame.viewport = JcViewport{1280, 720};
    frame.player_x = 14804.621;
    frame.player_z = -13790.724;
    frame.heading = 0.0;
    frame.zoom_z = 0.3000006; // recovered frame-4230 z
    frame.icons = std::span<const JcMinimapIconInput>(inputs);
    const JcMinimapState state = jc_compose_minimap_state(plan, frame).value();
    INFO("frame 4230 z: radius " << state.radius_m << " m, placed " << state.icons.size()
                                 << ", skipped " << state.skipped);
    REQUIRE(state.icons.size() == inputs.size());
    REQUIRE(state.skipped == 0);
    REQUIRE(state.unresolved == 0);
    REQUIRE(state.radius_m == Approx(JcMinimapZoom::map_radius_m(0.3000006)));
}
