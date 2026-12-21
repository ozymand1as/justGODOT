// Front-end plan tests (docs/playability-plan.md W11.2/W11.5;
// src/runtime/frontend_plan.hpp): synthetic frontend_pc.bl Raw Property bytes
// and a synthetic frontend.csv, the shipped-record parser (menu windows, text
// objects, load/save pages, radio groups, spinners, page containers), the
// nine-page action graph, the string join, viewport fraction math, the
// navigator state machine, natural mission order, plan determinism and
// structured rejection.
//
// The last TEST_CASE is the opt-in corpus census (JC_GAME_ROOT) and skips
// itself when the variable is unset: the real frontend_pc.bl (177 objects),
// the shipped frontend.csv join and the art reference census.
#include "runtime/frontend_plan.hpp"

#include "archive/archive_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

using Catch::Approx;
using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

void push_u8(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void push_u16(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
}

void push_u32(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
    push_u8(bytes, value >> 16);
    push_u8(bytes, value >> 24);
}

void push_f32(Bytes &bytes, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32(bytes, bits);
}

void append(Bytes &bytes, const Bytes &other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
}

// --- Raw Property builders (the shipped frontend_pc.bl root shape) -------------

Bytes var_bytes(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3);
    push_u16(bytes, static_cast<std::uint32_t>(text.size()));
    for (const char character : text) {
        push_u8(bytes, static_cast<std::uint8_t>(character));
    }
    return bytes;
}

Bytes var_i32(std::int32_t value) {
    Bytes bytes;
    push_u8(bytes, 1);
    push_u32(bytes, static_cast<std::uint32_t>(value));
    return bytes;
}

Bytes var_f32(float value) {
    Bytes bytes;
    push_u8(bytes, 2);
    push_f32(bytes, value);
    return bytes;
}

Bytes var_vec2(float x, float y) {
    Bytes bytes;
    push_u8(bytes, 4);
    push_f32(bytes, x);
    push_f32(bytes, y);
    return bytes;
}

Bytes var_vec4(float x, float y, float z, float w) {
    Bytes bytes;
    push_u8(bytes, 6);
    push_f32(bytes, x);
    push_f32(bytes, y);
    push_f32(bytes, z);
    push_f32(bytes, w);
    return bytes;
}

Bytes hashed_variants(const std::vector<std::pair<std::uint32_t, Bytes>> &fields) {
    Bytes payload;
    for (const auto &[id, variant] : fields) {
        push_u32(payload, id);
        append(payload, variant);
    }
    Bytes section;
    push_u16(section, 5);
    push_u16(section, static_cast<std::uint32_t>(fields.size()));
    append(section, payload);
    return section;
}

Bytes variant_node(const std::vector<std::pair<std::uint32_t, Bytes>> &fields) {
    Bytes node;
    push_u8(node, 1);
    append(node, hashed_variants(fields));
    return node;
}

// One root: a hashed-child section wrapping the property node.
Bytes gui_root(std::uint32_t child_id, const std::vector<std::pair<std::uint32_t, Bytes>> &fields) {
    Bytes node;
    push_u8(node, 1);
    push_u16(node, 4);
    push_u16(node, 1);
    push_u32(node, child_id);
    append(node, variant_node(fields));
    return node;
}

void append_root(Bytes &roots, const Bytes &root) {
    append(roots, root);
}

// The documented frontend property ids.
constexpr std::uint32_t kX = 12191578u;
constexpr std::uint32_t kY = 1131852207u;
constexpr std::uint32_t kScaleX = 718236842u;
constexpr std::uint32_t kScaleY = 3430015106u;
constexpr std::uint32_t kItemScale = 3377666301u;
constexpr std::uint32_t kItemSpacing = 744433609u;
constexpr std::uint32_t kItemStep = 3869906604u;
constexpr std::uint32_t kItemText = 1967405791u;
constexpr std::uint32_t kItemCommands = 803114128u;
constexpr std::uint32_t kItemFocus = 3916414736u;
constexpr std::uint32_t kPage = 298285427u;
constexpr std::uint32_t kClass = 4019264788u;
constexpr std::uint32_t kName = 3103512718u;
constexpr std::uint32_t kFormat = 1736485690u;
constexpr std::uint32_t kFont = 2897039319u;
constexpr std::uint32_t kArrow = 274528792u;
constexpr std::uint32_t kSelected = 1081868506u;
constexpr std::uint32_t kUnselected = 2503211731u;
constexpr std::uint32_t kOrder = 2469717113u;
constexpr std::uint32_t kRadioX = 3464407212u;
constexpr std::uint32_t kRadioY = 190976863u;
constexpr std::uint32_t kRadioFocus = 971515153u;
constexpr std::uint32_t kRadioOptionId = 1134775569u;
constexpr std::uint32_t kSpinnerX = 2399369473u;
constexpr std::uint32_t kSpinnerY = 2239667056u;
constexpr std::uint32_t kSpinnerStep = 324356344u;
constexpr std::uint32_t kSpinnerWidth = 1452664204u;
constexpr std::uint32_t kSpinnerHeight = 1512611738u;

std::uint32_t next_child_id = 1;

// One object root with a class/name and extra fields.
Bytes object_root(std::string_view class_name, std::string_view name,
                  const std::vector<std::pair<std::uint32_t, Bytes>> &extra = {}) {
    std::vector<std::pair<std::uint32_t, Bytes>> fields;
    fields.emplace_back(kClass, var_bytes(class_name));
    fields.emplace_back(kName, var_bytes(name));
    for (const auto &field : extra) {
        fields.push_back(field);
    }
    return gui_root(next_child_id++, fields);
}

// A menu window root with the shipped anchor fields and one item list.
Bytes menu_root(std::string_view page, std::string_view items, std::string_view commands,
                std::string_view focus, float x, float y) {
    return object_root("CGuiMenuWindow", "CGuiMenuWindow1",
                       {
                           {kPage, var_bytes(page)},
                           {kX, var_f32(x)},
                           {kY, var_f32(y)},
                           {kItemScale, var_vec2(0.7f, 0.7f)},
                           {kItemSpacing, var_vec2(0.032f, 0.047f)},
                           {kItemStep, var_f32(0.05f)},
                           {kItemText, var_bytes(items)},
                           {kItemCommands, var_bytes(commands)},
                           {kItemFocus, var_bytes(focus)},
                           {kFont, var_bytes("gui\\font\\font_pda.dds")},
                           {kArrow, var_bytes("gui\\frontend\\frontend_beta_arrow.dds")},
                           {kSelected, var_vec4(1.0f, 1.0f, 1.0f, 1.0f)},
                           {kUnselected, var_vec4(1.0f, 1.0f, 1.0f, 0.6f)},
                       });
}

Bytes text_root(std::string_view page, std::string_view object_name, std::string_view format,
                std::string_view font, float x, float y) {
    return object_root("CGuiTextObject", object_name,
                       {
                           {kPage, var_bytes(page)},
                           {kFormat, var_bytes(format)},
                           {kFont, var_bytes(font)},
                           {kX, var_f32(x)},
                           {kY, var_f32(y)},
                           {kScaleX, var_f32(0.7f)},
                           {kScaleY, var_f32(0.7f)},
                       });
}

Bytes radio_root(std::string_view page, std::string_view focus, std::int32_t id,
                 std::string_view options) {
    return object_root("CGuiRadioBtnGrp", "radiobutton",
                       {
                           {kPage, var_bytes(page)},
                           {kRadioFocus, var_bytes(focus)},
                           {kRadioOptionId, var_i32(id)},
                           {kOrder, var_i32(128)},
                           {kRadioX, var_f32(0.368f)},
                           {kRadioY, var_f32(0.432f)},
                           {kItemScale, var_vec2(0.7f, 0.7f)},
                           {kItemText, var_bytes(options)},
                           {kFont, var_bytes("gui\\font\\font_pda.dds")},
                       });
}

Bytes spinner_root(std::string_view page, std::string_view focus, std::int32_t id) {
    return object_root("CGuiSpinner", "spinner_musicvolume",
                       {
                           {kPage, var_bytes(page)},
                           {kRadioFocus, var_bytes(focus)},
                           {kRadioOptionId, var_i32(id)},
                           {kSpinnerX, var_f32(0.368f)},
                           {kSpinnerY, var_f32(0.456f)},
                           {kSpinnerStep, var_f32(0.05f)},
                           {kSpinnerWidth, var_f32(0.175f)},
                           {kSpinnerHeight, var_f32(0.0238f)},
                       });
}

Bytes load_save_root(std::string_view page) {
    return object_root("CGuiLoadSave", "CGuiLoadSave1",
                       {
                           {kPage, var_bytes(page)},
                           {kX, var_f32(0.073f)},
                           {kY, var_f32(0.328334f)},
                           {kItemScale, var_vec2(0.7f, 0.7f)},
                           {kItemSpacing, var_vec2(0.032f, 0.047f)},
                           {kItemStep, var_f32(0.05f)},
                           {kFont, var_bytes("gui\\font\\font_pda.dds")},
                           {kArrow, var_bytes("gui\\frontend\\frontend_beta_arrow.dds")},
                       });
}

Bytes page_root(std::string_view page) {
    return object_root("CGuiAnimatedWindow", page,
                       {
                           {kPage, var_bytes(page)},
                           {kX, var_f32(0.0f)},
                           {kY, var_f32(0.0f)},
                       });
}

// A compact synthetic front end carrying every record class the plan reads.
Bytes synthetic_frontend() {
    Bytes roots;
    append_root(roots, menu_root("parent_fe_main",
                                 "gui_fe_7_a$fe_menuitem_99$fe_menuitem_28$fe_menuitem_168",
                                 "frontend_start$frontend_settings$frontend_credits "
                                 "frontend_movie_off$exitgame_dlg_show",
                                 "$frontend_main_settings$$", 0.073f, 0.414f));
    append_root(roots, text_root("parent_fe_main", "text_MAIN MENU", "fe_menuitem_70",
                                 "gui\\font\\font_pda.dds", 0.124f, 0.370f));
    append_root(roots, text_root("parent_fe_main", "text_SELECT", "{GUI_OK} fe_menuitem_96",
                                 "gui\\font\\font_pda_small.dds", 0.124f, 0.5753f));
    append_root(roots, page_root("parent_fe_main"));

    append_root(roots,
                menu_root("parent_fe_settings", "fe_menuitem_52$fe_menuitem_59$fe_menuitem_115",
                          "frontend_s_general$frontend_s_hud$frontend_s_video", "$$", 0.073f,
                          0.414f));
    append_root(roots, page_root("parent_fe_settings"));

    append_root(roots, menu_root("parent_fe_settings_video", "fe_menuitem_86", "empty",
                                 "frontend_s_video_post", 0.073f, 0.059f));
    append_root(roots, radio_root("parent_fe_settings_video", "frontend_s_video_post", 20,
                                  "fe_menuitem_79$fe_menuitem_82"));
    append_root(roots, page_root("parent_fe_settings_video"));

    append_root(roots, menu_root("parent_fe_settings_audio", "fe_menuitem_73", "",
                                 "frontend_s_audio_mv", 0.073f, 0.449f));
    append_root(roots, spinner_root("parent_fe_settings_audio", "frontend_s_audio_mv", 1));
    append_root(roots, page_root("parent_fe_settings_audio"));

    append_root(roots, page_root("parent_fe_settings_gen"));
    append_root(roots, page_root("parent_fe_settings_hud"));
    append_root(roots, page_root("parent_fe_settings_con"));
    append_root(roots, load_save_root("parent_fe_loadgame"));
    append_root(roots, page_root("parent_fe_loadgame"));
    return roots;
}

// The synthetic string table: a BOM, #D# columns, English first.
Bytes synthetic_strings() {
    const std::string text = "\xEF\xBB\xBF"
                             "#D#fe_menuitem_70#D#,#D#MAIN MENU#D#,#D#MENU PRINCIPAL#D#\n"
                             "#D#gui_fe_7_a#D#,#D#Start game#D#,#D#Nouvelle partie#D#\n"
                             "#D#fe_menuitem_99#D#,#D#Settings#D#,#D#Options#D#\n"
                             "#D#fe_menuitem_28#D#,#D#Credits#D#,#D#Credits#D#\n"
                             "#D#fe_menuitem_168#D#,#D#Exit to Windows#D#,#D#Quitter#D#\n"
                             "#D#fe_menuitem_52#D#,#D#General#D#,#D#General#D#\n"
                             "#D#fe_menuitem_59#D#,#D#HUD#D#,#D#HUD#D#\n"
                             "#D#fe_menuitem_115#D#,#D#Video#D#,#D#Video#D#\n"
                             "#D#fe_menuitem_86#D#,#D#Post Effects#D#,#D#Post-traitement#D#\n"
                             "#D#fe_menuitem_79#D#,#D#Off#D#,#D#Desactive#D#\n"
                             "#D#fe_menuitem_82#D#,#D#On#D#,#D#Active#D#\n"
                             "#D#fe_menuitem_73#D#,#D#Music volume#D#,#D#Volume musique#D#\n";
    return Bytes(text.begin(), text.end());
}

} // namespace

// --- parser -------------------------------------------------------------------

TEST_CASE("frontend layout parses the shipped record classes", "[frontend][frontend_plan]") {
    const Bytes bytes = synthetic_frontend();
    const JCResult<JcFrontendLayout> parsed = jc_parse_frontend_layout(bytes, "frontend_pc.bl");
    REQUIRE(parsed.has_value());
    const JcFrontendLayout &layout = parsed.value();
    REQUIRE(layout.parsed);
    CHECK(layout.objects.size() == 17);
    CHECK(layout.menus.size() == 4);
    CHECK(layout.texts.size() == 2);
    CHECK(layout.radios.size() == 1);
    CHECK(layout.spinners.size() == 1);
    CHECK(layout.lists.size() == 1);
    CHECK(layout.pages.size() == 8);
    CHECK(layout.class_counts.at("CGuiMenuWindow") == 4);
    CHECK(layout.class_counts.at("CGuiTextObject") == 2);

    const JcFrontendMenuWindow *main = layout.find_menu("parent_fe_main");
    REQUIRE(main != nullptr);
    CHECK(main->x == Approx(0.073f));
    CHECK(main->y == Approx(0.414f));
    CHECK(main->spacing_x == Approx(0.032f));
    CHECK(main->spacing_y == Approx(0.047f));
    CHECK(main->items.size() == 4);
    CHECK(main->items[0] == "gui_fe_7_a");
    CHECK(main->commands[0] == "frontend_start");
    CHECK(main->font == "gui\\font\\font_pda.dds");
    CHECK(main->arrow == "gui\\frontend\\frontend_beta_arrow.dds");
    CHECK(main->selected_color[3] == Approx(1.0f));
    CHECK(main->unselected_color[3] == Approx(0.6f));

    // The ` *` restart suffix is stripped from the key, kept as a flag.
    REQUIRE(layout.find_menu("parent_fe_settings_video") != nullptr);
    const JcFrontendMenuWindow *video = layout.find_menu("parent_fe_settings_video");
    CHECK(video->items[0] == "fe_menuitem_86");

    const JcFrontendTextObject *title = layout.find_text("parent_fe_main", "text_MAIN MENU");
    REQUIRE(title != nullptr);
    CHECK(title->format == "fe_menuitem_70");
    CHECK(title->x == Approx(0.124f));
    CHECK(title->y == Approx(0.370f));
    const JcFrontendTextObject *hint = layout.find_hint("parent_fe_main");
    REQUIRE(hint != nullptr);
    CHECK(hint->format.find("{GUI_OK}") == 0);

    REQUIRE(layout.find_list("parent_fe_loadgame") != nullptr);
    CHECK(layout.find_list("parent_fe_loadgame")->y == Approx(0.328334f));

    // The radio label pairs through the menu focus list (authored, not a name
    // heuristic).
    CHECK(layout.radios[0].label_key == "fe_menuitem_86");
    CHECK(layout.radios[0].option_id == 20);
    CHECK(layout.spinners[0].label_key == "fe_menuitem_73");
    CHECK(layout.spinners[0].value == 1);
    CHECK(layout.spinners[0].step == Approx(0.05f));
}

TEST_CASE("frontend layout rejects malformed bytes with a structured error",
          "[frontend][frontend_plan]") {
    const Bytes truncated = {0x01, 0x05, 0x01};
    const JCResult<JcFrontendLayout> rejected =
        jc_parse_frontend_layout(truncated, "frontend_pc.bl");
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == JCErrorCode::malformed);
    CHECK(rejected.error().source == "frontend_pc.bl");
    CHECK_FALSE(rejected.error().reason.empty());

    // Valid Raw Property, no GUI object: parsed=false with the layout reason.
    const Bytes tag_only = {0x01, 0x03, 0x00, 0x01, 0x00, 0x41};
    const JCResult<JcFrontendLayout> empty = jc_parse_frontend_layout(tag_only, "frontend_pc.bl");
    REQUIRE(empty.has_value());
    CHECK_FALSE(empty.value().parsed);
    CHECK(empty.value().error.find("no GUI objects") != std::string::npos);
}

// --- strings --------------------------------------------------------------------

TEST_CASE("frontend string table joins authored keys", "[frontend][frontend_plan]") {
    const Bytes bytes = synthetic_strings();
    const JcFrontendStringTable table = jc_parse_frontend_strings(bytes, "frontend.csv");
    CHECK(table.languages.size() == 7);
    CHECK(table.languages[0] == "en");
    CHECK(table.rows.size() == 12);
    REQUIRE(table.row("fe_menuitem_70") != nullptr);
    CHECK(table.english("fe_menuitem_70") == "MAIN MENU");
    CHECK(table.english("fe_menuitem_70") != table.row("fe_menuitem_70")->at(1));
    CHECK(table.row("does_not_exist") == nullptr);
    CHECK(table.english("does_not_exist").empty());

    // Resolution keeps unresolved keys and literals verbatim.
    CHECK(jc_frontend_resolve_string(table, "  fe_menuitem_82 ") == "On");
    CHECK(jc_frontend_resolve_string(table, "640x480") == "640x480");
    CHECK(jc_frontend_resolve_string(table, "") == "");

    // Dollar lists preserve empty entries exactly.
    const std::vector<std::string> parts = jc_frontend_split_dollar_list("a$$c$");
    REQUIRE(parts.size() == 4);
    CHECK(parts[0] == "a");
    CHECK(parts[1] == "");
    CHECK(parts[2] == "c");
    CHECK(parts[3] == "");
}

// --- plan -----------------------------------------------------------------------

TEST_CASE("frontend plan enumerates the nine pages and the action graph",
          "[frontend][frontend_plan]") {
    const Bytes layout_bytes = synthetic_frontend();
    const JCResult<JcFrontendLayout> layout = jc_parse_frontend_layout(layout_bytes);
    REQUIRE(layout.has_value());
    const Bytes string_bytes = synthetic_strings();
    const JcFrontendStringTable strings = jc_parse_frontend_strings(string_bytes);
    const JcFrontendPlan plan = jc_build_frontend_plan(&layout.value(), &strings);

    REQUIRE(plan.pages.size() == static_cast<std::size_t>(JcFrontendPageId::count));
    for (int i = 0; i < static_cast<int>(JcFrontendPageId::count); ++i) {
        CHECK(plan.pages[static_cast<std::size_t>(i)].id == static_cast<JcFrontendPageId>(i));
    }

    const JcFrontendPagePlan &main = plan.pages[0];
    CHECK(main.shipped_layout);
    CHECK(main.title == "MAIN MENU");
    CHECK(main.title_key == "fe_menuitem_70");
    CHECK(main.items.size() == 6);
    CHECK(main.items[0].action == JcFrontendAction::play);
    CHECK(main.items[1].action == JcFrontendAction::options);
    CHECK(main.items[1].target == JcFrontendPageId::options);
    CHECK(main.items[2].action == JcFrontendAction::select_mission);
    CHECK(main.items[2].target == JcFrontendPageId::missions);
    CHECK(main.items[3].action == JcFrontendAction::continue_game);
    CHECK(main.items[4].action == JcFrontendAction::saveload);
    CHECK(main.items[5].action == JcFrontendAction::quit);
    CHECK(main.authored_items.size() == 4);

    // Options rows open the settings pages; every page has a back row.
    const JcFrontendPagePlan &options = plan.pages[1];
    REQUIRE(options.items.size() == 7);
    CHECK(options.items[0].target == JcFrontendPageId::general);
    CHECK(options.items[4].target == JcFrontendPageId::controls);
    CHECK(options.items[5].action == JcFrontendAction::toggle_hud);
    CHECK(options.items[6].action == JcFrontendAction::back);
    for (const JcFrontendPagePlan &page : plan.pages) {
        if (page.id == JcFrontendPageId::main) {
            continue; // Back on Main is the Escape/quit event, not a row.
        }
        const bool has_back =
            std::any_of(page.items.begin(), page.items.end(), [](const JcFrontendItem &item) {
            return item.action == JcFrontendAction::back;
        });
        CHECK(has_back);
    }

    // The settings row joins its radio setting id and the authored value column.
    const JcFrontendPagePlan &video = plan.pages[6];
    REQUIRE(video.items.size() == 2); // one authored row + BACK
    CHECK(video.items[0].setting_id == 20);
    CHECK(video.items[0].value_x == Approx(0.368f));
    CHECK(video.items[0].action == JcFrontendAction::adjust_setting);

    // The audio spinner row joins its setting id and width.
    const JcFrontendPagePlan &audio = plan.pages[7];
    REQUIRE_FALSE(audio.items.empty());
    CHECK(audio.items[0].setting_id == 1);
    CHECK(audio.items[0].value_width == Approx(0.175f));

    // SaveLoad is the authored CGuiLoadSave page with dynamic slot rows.
    const JcFrontendPagePlan &saveload = plan.pages[2];
    CHECK(saveload.shipped_layout);
    CHECK(saveload.anchor_class == "CGuiLoadSave");
    CHECK(saveload.dynamic_items);
    CHECK(saveload.items[1].dynamic);
    CHECK(saveload.items[1].alternate_action == JcFrontendAction::load_slot);

    // Missions has no authored page: native composition, labelled.
    const JcFrontendPagePlan &missions = plan.pages[3];
    CHECK_FALSE(missions.shipped_layout);
    CHECK(missions.anchor_provenance == JcFrontendProvenance::native);
    CHECK(missions.metrics_provenance == JcFrontendProvenance::native);
    CHECK(missions.title == "SELECT MISSION");
    CHECK(missions.dynamic_items);

    // Controls ships a page container only: authored x/y, native row metrics.
    const JcFrontendPagePlan &controls = plan.pages[8];
    CHECK(controls.shipped_layout);
    CHECK(controls.anchor_provenance == JcFrontendProvenance::authored);
    CHECK(controls.metrics_provenance == JcFrontendProvenance::native);
    CHECK(controls.items.back().action == JcFrontendAction::back);

    // W11.5 result screen: a labelled native composition with a next action.
    CHECK(plan.result.banner_complete == "MISSION COMPLETE");
    CHECK(plan.result.banner_failed == "MISSION FAILED");
    CHECK(plan.result.action_next == "next_mission");
    CHECK(plan.result.provenance == JcFrontendProvenance::native);

    // Missing keys stay raw; the resolved title is not in the missing list.
    const auto &missing = plan.missing_strings;
    CHECK(std::find(missing.begin(), missing.end(), "fe_menuitem_70") == missing.end());
    CHECK(std::find(missing.begin(), missing.end(), "xg_missing_key") == missing.end());
    CHECK(std::find(missing.begin(), missing.end(), "{GUI_OK} fe_menuitem_96") != missing.end());
}

TEST_CASE("frontend plan hash is deterministic and sensitive", "[frontend][frontend_plan]") {
    const Bytes layout_bytes = synthetic_frontend();
    const JCResult<JcFrontendLayout> layout = jc_parse_frontend_layout(layout_bytes);
    REQUIRE(layout.has_value());
    const Bytes string_bytes = synthetic_strings();
    const JcFrontendStringTable strings = jc_parse_frontend_strings(string_bytes);

    const JcFrontendPlan first = jc_build_frontend_plan(&layout.value(), &strings);
    const JcFrontendPlan second = jc_build_frontend_plan(&layout.value(), &strings);
    CHECK(first.hash == second.hash);
    CHECK(first.hash != 0);

    // Without strings the resolved labels change, so the hash changes.
    const JcFrontendPlan no_strings = jc_build_frontend_plan(&layout.value(), nullptr);
    CHECK(no_strings.hash != first.hash);
    CHECK(jc_frontend_census(no_strings).strings_missing > 0);

    // Without the layout the pages still exist (native fallbacks) but the
    // hash differs.
    const JcFrontendPlan no_layout = jc_build_frontend_plan(nullptr, &strings);
    CHECK(no_layout.hash != first.hash);
    CHECK(no_layout.pages.size() == static_cast<std::size_t>(JcFrontendPageId::count));
    for (const JcFrontendPagePlan &page : no_layout.pages) {
        CHECK_FALSE(page.shipped_layout);
        CHECK(page.anchor_provenance == JcFrontendProvenance::native);
        CHECK_FALSE(page.title.empty());
    }

    const JcFrontendCensus census = jc_frontend_census(first);
    CHECK(census.objects == 17);
    CHECK(census.menus == 4);
    CHECK(census.strings_resolved > 0);
    CHECK(census.strings_missing > 0);
}

// --- fraction math ---------------------------------------------------------------

TEST_CASE("frontend fractions resolve inside the 16:9 viewport", "[frontend][frontend_plan]") {
    // 1024x576 content fills the surface exactly.
    JcFrontendRect rect = jc_frontend_viewport_rect(1024, 576);
    CHECK(rect.x == Approx(0.0f));
    CHECK(rect.y == Approx(0.0f));
    CHECK(rect.width == Approx(1024.0f));
    CHECK(rect.height == Approx(576.0f));

    // 1024x768 letterboxes vertically: the title fraction lands at the
    // documented x=127, y=309 of the original captures.
    rect = jc_frontend_viewport_rect(1024, 768);
    CHECK(rect.x == Approx(0.0f));
    CHECK(rect.y == Approx(96.0f));
    CHECK(rect.width == Approx(1024.0f));
    CHECK(rect.height == Approx(576.0f));
    const JcFrontendPoint title = jc_frontend_point(0.124f, 0.370f, 1024, 768);
    CHECK(title.x == Approx(126.976f).margin(0.001f));
    CHECK(title.y == Approx(309.12f).margin(0.01f));

    // Row layout: one 0.047 row below the list anchor.
    const JcFrontendPoint row0 = jc_frontend_row_point(0.073f, 0.414f, 0.047f, 0, 1024, 576);
    const JcFrontendPoint row1 = jc_frontend_row_point(0.073f, 0.414f, 0.047f, 1, 1024, 576);
    CHECK(row0.x == Approx(74.752f));
    CHECK(row0.y == Approx(238.464f));
    CHECK(row1.y - row0.y == Approx(0.047f * 576.0f));
    const JcFrontendPoint value = jc_frontend_value_point(0.368f, 0.414f, 0.047f, 1, 1024, 576);
    CHECK(value.x == Approx(0.368f * 1024.0f));

    // Zero surface: zero rect, no division.
    const JcFrontendRect zero = jc_frontend_viewport_rect(0, 0);
    CHECK(zero.width == 0.0f);
    CHECK(zero.height == 0.0f);
    const JcFrontendPoint point = jc_frontend_point(0.5f, 0.5f, 0, 0);
    CHECK(point.x == 0.0f);
    CHECK(point.y == 0.0f);

    // A wide surface letterboxes horizontally.
    const JcFrontendRect wide = jc_frontend_viewport_rect(1920, 720);
    CHECK(wide.height == Approx(720.0f));
    CHECK(wide.width == Approx(1280.0f));
    CHECK(wide.x == Approx(320.0f));
}

// --- navigation ------------------------------------------------------------------

TEST_CASE("frontend navigator follows the page graph", "[frontend][frontend_plan]") {
    const Bytes layout_bytes = synthetic_frontend();
    const JCResult<JcFrontendLayout> layout = jc_parse_frontend_layout(layout_bytes);
    REQUIRE(layout.has_value());
    const JcFrontendPlan plan = jc_build_frontend_plan(&layout.value(), nullptr);

    JcFrontendNavigation nav;
    CHECK(nav.page == JcFrontendPageId::main);
    CHECK(nav.selected == 0);

    // Down wraps around the six Main rows.
    JcFrontendNavResult result = jc_frontend_navigate(plan, nav, JcFrontendEvent::down);
    CHECK(result.handled);
    CHECK(nav.selected == 1);
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::up);
    CHECK(nav.selected == 0);
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::up);
    CHECK(nav.selected == 5);

    // Accept the OPTIONS row (index 1) -> Options page.
    nav.selected = 1;
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::accept);
    CHECK(result.action == JcFrontendAction::options);
    CHECK(nav.page == JcFrontendPageId::options);
    CHECK(nav.selected == 0);

    // Open General, then back returns to Options with the General row selected.
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::accept);
    CHECK(result.action == JcFrontendAction::open_general);
    CHECK(nav.page == JcFrontendPageId::general);
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::back);
    CHECK(result.action == JcFrontendAction::back);
    CHECK(nav.page == JcFrontendPageId::options);
    CHECK(nav.selected == 0);

    // Back from Options selects the item that opened it on Main.
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::back);
    CHECK(nav.page == JcFrontendPageId::main);
    CHECK(nav.selected == 1);

    // Back from Main quits (the reference Escape rule).
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::back);
    CHECK(result.quit);
    CHECK(nav.quit);

    // SaveLoad: right flips to LOAD mode, accept then yields load_slot.
    nav = JcFrontendNavigation{};
    nav.page = JcFrontendPageId::saveload;
    nav.selected = 1; // the dynamic slot row
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::right, 3);
    CHECK(result.action == JcFrontendAction::toggle_slot_mode);
    CHECK(nav.slot_mode == 1);
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::accept, 3);
    CHECK(result.action == JcFrontendAction::load_slot);
    CHECK(nav.slot_mode == 1);

    // Dynamic expansion: 3 slots make 5 rows (mode + 3 slots + back).
    CHECK(jc_frontend_row_count(plan.pages[2], 3) == 5);
    CHECK(jc_frontend_row_count(plan.pages[2], 0) == 3); // placeholder kept
    CHECK(jc_frontend_row_item(plan.pages[2], 3, 3) != nullptr);
    CHECK(jc_frontend_row_item(plan.pages[2], 4, 3)->action == JcFrontendAction::back);
    CHECK(jc_frontend_row_item(plan.pages[2], 5, 3) == nullptr);

    // A settings row adjusts in place on left/right.
    nav = JcFrontendNavigation{};
    nav.page = JcFrontendPageId::video;
    result = jc_frontend_navigate(plan, nav, JcFrontendEvent::right);
    CHECK(result.action == JcFrontendAction::adjust_setting);
    CHECK(nav.page == JcFrontendPageId::video);

    // Event names round-trip.
    CHECK(jc_frontend_event_name(JcFrontendEvent::accept) == std::string("accept"));
    REQUIRE(jc_frontend_event_from_name("ui_cancel").has_value());
    CHECK(jc_frontend_event_from_name("ui_cancel").value() == JcFrontendEvent::back);
    CHECK_FALSE(jc_frontend_event_from_name("nope").has_value());
}

// --- mission order -----------------------------------------------------------------

TEST_CASE("mission ids order naturally for the next-mission flow", "[frontend][frontend_plan]") {
    CHECK(jc_frontend_mission_id_less("A1M2", "A1M10"));
    CHECK(jc_frontend_mission_id_less("A1M1", "A2M1"));
    CHECK_FALSE(jc_frontend_mission_id_less("A1M1", "A1M1"));
    CHECK_FALSE(jc_frontend_mission_id_less("A1M10", "A1M2"));
    CHECK(jc_frontend_mission_id_less("M2", "M02"));
    CHECK_FALSE(jc_frontend_mission_id_less("M02", "M2"));

    const std::vector<std::string> ids = {"A1M10", "A1M2", "A1M1", "A2M1"};
    CHECK(jc_frontend_next_mission(ids, "A1M1") == "A1M2");
    CHECK(jc_frontend_next_mission(ids, "A1M2") == "A1M10");
    CHECK(jc_frontend_next_mission(ids, "A1M10") == "A2M1");
    // The last mission wraps to the first.
    CHECK(jc_frontend_next_mission(ids, "A2M1") == "A1M1");
    CHECK(jc_frontend_next_mission(ids, "unknown").empty());
    CHECK(jc_frontend_next_mission({}, "A1M1").empty());
}

// --- corpus --------------------------------------------------------------------

TEST_CASE("corpus: frontend plan resolves the shipped menus when JC_GAME_ROOT is set",
          "[frontend][corpus]") {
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

    std::map<std::string, SarcMatch> entries;
    std::size_t entry_count = 0;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> sarc = reader.list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const SarcEntry &entry : sarc.value()) {
            ++entry_count;
            std::string name = entry.name;
            const std::size_t slash = name.find_last_of("/\\");
            std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
            for (char &character : base) {
                character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
            }
            entries.emplace(base, SarcMatch{0, record, 0, entry.name, entry.offset, entry.size});
        }
    }
    INFO("archive entries: " << entry_count << ", unique basenames: " << entries.size());
    REQUIRE(entry_count > 100000);

    const auto read_named = [&](std::string_view name) -> std::optional<Bytes> {
        std::string base(name);
        const std::size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) {
            base = base.substr(slash + 1);
        }
        for (char &character : base) {
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        }
        const auto found = entries.find(base);
        if (found == entries.end()) {
            return std::nullopt;
        }
        JCResult<std::vector<std::uint8_t>> bytes =
            reader.read_entry_bounded(found->second.record, found->second.name);
        if (!bytes) {
            return std::nullopt;
        }
        return std::move(bytes).value();
    };

    // frontend_pc.bl: 78,244 B, 177 objects.
    const std::optional<Bytes> layout_bytes = read_named("frontend_pc.bl");
    REQUIRE(layout_bytes.has_value());
    CHECK(layout_bytes->size() == 78244);
    const JCResult<JcFrontendLayout> parsed = jc_parse_frontend_layout(
        std::span<const std::uint8_t>(layout_bytes->data(), layout_bytes->size()),
        "frontend_pc.bl");
    REQUIRE(parsed.has_value());
    const JcFrontendLayout &layout = parsed.value();
    REQUIRE(layout.parsed);
    CHECK(layout.objects.size() == 177);
    CHECK(layout.class_counts.at("CGuiMenuWindow") == 7);
    CHECK(layout.class_counts.at("CGuiTextObject") == 25);
    CHECK(layout.class_counts.at("CGuiRadioBtnGrp") == 16);
    CHECK(layout.class_counts.at("CGuiSpinner") == 3);
    CHECK(layout.class_counts.at("CGuiLoadSave") == 2);
    CHECK(layout.class_counts.at("CGuiAnimatedWindow") == 11);
    CHECK(layout.class_counts.at("CGuiWindowObject") == 2);
    CHECK(layout.pages.size() == 13);

    // frontend.csv: the English join.
    const std::optional<Bytes> string_bytes = read_named("frontend.csv");
    REQUIRE(string_bytes.has_value());
    const JcFrontendStringTable strings = jc_parse_frontend_strings(
        std::span<const std::uint8_t>(string_bytes->data(), string_bytes->size()), "frontend.csv");
    CHECK(strings.rows.size() > 300);
    CHECK(strings.english("fe_menuitem_70") == "MAIN MENU");

    const JcFrontendPlan plan = jc_build_frontend_plan(&layout, &strings);
    REQUIRE(plan.pages.size() == static_cast<std::size_t>(JcFrontendPageId::count));
    CHECK(plan.pages[0].title == "MAIN MENU");
    CHECK(plan.pages[0].shipped_layout);
    CHECK(plan.pages[0].menu_index >= 0);
    CHECK_FALSE(plan.pages[3].shipped_layout);
    CHECK(plan.pages[2].anchor_class == "CGuiLoadSave");
    for (const JcFrontendPagePlan &page : plan.pages) {
        INFO("page " << page.name << " shipped " << (page.shipped_layout ? 1 : 0));
        CHECK_FALSE(page.title.empty());
    }

    const JcFrontendCensus census = jc_frontend_census(plan);
    INFO("frontend census: objects "
         << census.objects << ", menus " << census.menus << ", texts " << census.texts << ", lists "
         << census.lists << ", radios " << census.radios << ", spinners " << census.spinners
         << ", page objects " << census.page_objects << ", shipped pages "
         << census.pages_with_shipped_layout << ", logical items " << census.logical_items
         << ", authored items " << census.authored_items << ", commands mapped "
         << census.commands_mapped << ", unmapped " << census.commands_unmapped
         << ", strings resolved " << census.strings_resolved << ", missing "
         << census.strings_missing);
    CHECK(census.objects == 177);
    CHECK(census.pages_with_shipped_layout >= 8);
    CHECK(census.logical_items > 40);
    CHECK(census.authored_items > 30);
    CHECK(census.commands_mapped > 20);
    CHECK(census.strings_resolved > 50);

    // Art references carried by the shipped layout objects: every .dds path is
    // either present in the archive or reported missing (never invented).
    std::vector<std::string> art_refs;
    const auto collect_art = [&art_refs](const auto &records) {
        for (const auto &record : records) {
            for (const std::string *path : {&record.font, &record.arrow}) {
                if (!path->empty() &&
                    std::find(art_refs.begin(), art_refs.end(), *path) == art_refs.end()) {
                    art_refs.push_back(*path);
                }
            }
        }
    };
    collect_art(layout.menus);
    collect_art(layout.lists);
    for (const JcFrontendTextObject &text : layout.texts) {
        if (!text.font.empty() &&
            std::find(art_refs.begin(), art_refs.end(), text.font) == art_refs.end()) {
            art_refs.push_back(text.font);
        }
    }
    std::size_t present = 0;
    std::vector<std::string> missing;
    for (const std::string &path : art_refs) {
        std::string base = path;
        const std::size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) {
            base = base.substr(slash + 1);
        }
        for (char &character : base) {
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        }
        if (entries.count(base) != 0) {
            ++present;
        } else {
            missing.push_back(path);
        }
    }
    INFO("frontend art refs: " << art_refs.size() << ", present " << present << ", missing "
                               << missing.size());
    CHECK(present >= 2); // font_pda.dds + frontend_beta_arrow.dds
    CHECK(present + missing.size() == art_refs.size());

    // Determinism over the real corpus: two builds hash identically.
    const JcFrontendPlan again = jc_build_frontend_plan(&layout, &strings);
    CHECK(again.hash == plan.hash);
}
