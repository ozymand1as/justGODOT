#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Front-end data/action plan (docs/playability-plan.md W11.2 "Front-end" and
// W11.5 "Mission complete/fail screens"; evidence:
// jcause/remaster/frontend/{frontend_layout,menu,menu_art}.{hpp,cpp}).
//
// The plan is one deterministic, provenance-labelled description of the
// original menu surface plus the port's action graph:
//  - the shipped `frontend_pc.bl` GUI object graph (177 objects at 78,244 B:
//    7 CGuiMenuWindow, 25 CGuiTextObject, 16 CGuiRadioBtnGrp, 3 CGuiSpinner,
//    2 CGuiLoadSave, 11 CGuiAnimatedWindow, 2 CGuiWindowObject, ...), parsed
//    with the Raw Property reader;
//  - the shipped `frontend.csv` localized string table, joined by key;
//  - one page record per MenuPage (Main, Options, SaveLoad, Missions, General,
//    Hud, Video, Audio, Controls) with the shipped anchor when the original
//    authors one and a labelled native composition otherwise (Missions has no
//    authored page evidence);
//  - the action graph (open/back/play/continue/quit/save/load/settings) the
//    Godot menu layer and the bridge navigator consume.
//
// Provenance (per field, plan section 1.3 vocabulary):
//  - `authored`: read from a shipped file (frontend_pc.bl, frontend.csv) and
//    cited at the field.
//  - `native`: a deliberate interpretation of the port that the shipped data
//    does not fix (the Missions page composition, BACK rows, the Continue row,
//    the slot rows, the action names mapped from authored commands).
//  - `missing`: a referenced string/art name absent from the installation;
//    the raw key is kept and the consumer renders a labelled placeholder.
//  The action ENUM is the reference front end's state machine
//  (frontend/menu.hpp MenuAction); which authored command maps to which action
//  is a fixed table in frontend_plan.cpp. A command with no mapping stays
//  `none` and is counted, never guessed.
//
// Coordinates stay authored fractions of the 16:9 front-end viewport; the
// viewport helpers below map them onto any surface (the original captures are
// 1024x576 content in a 1024x768 window: title X=0.124, Y=0.370 -> x=127,
//  y=309).
//
// Guarantees:
//  - Pure C++, engine-independent: no Godot types, no wall clock, no hidden
//    globals, no hash-container iteration order. Every function is a pure
//    function over its arguments.
//  - Determinism: identical inputs produce identical plans and an identical
//    canonical hash (FNV-1a over a fixed field order).
//  - Bounded: parsing inherits the Raw Property caps; the string table is one
//    pass with no unbounded allocation.
//
// Single-threaded, reentrant.

namespace just_godot {

// --- provenance ---------------------------------------------------------------

enum class JcFrontendProvenance : std::uint8_t {
    authored = 0,
    native = 1,
    missing = 2,
};

// Stable lowercase name ("authored", "native", "missing").
const char *jc_frontend_provenance_name(JcFrontendProvenance provenance) noexcept;

// --- logical pages and actions ------------------------------------------------

// The nine pages of the reference front end (frontend/menu.hpp MenuPage), in
// its enum order. `count` is not a page.
enum class JcFrontendPageId : std::uint8_t {
    main = 0,
    options = 1,
    saveload = 2,
    missions = 3,
    general = 4,
    hud = 5,
    video = 6,
    audio = 7,
    controls = 8,
    count = 9,
};

const char *jc_frontend_page_name(JcFrontendPageId page) noexcept;
std::optional<JcFrontendPageId> jc_frontend_page_from_name(std::string_view name) noexcept;

// The reference action set (MenuAction) plus the two rows the save/load page
// needs. `count` is not an action.
enum class JcFrontendAction : std::uint8_t {
    none = 0,
    play = 1,
    continue_game = 2, // stable name "continue"
    options = 3,
    saveload = 4,
    back = 5,
    quit = 6,
    toggle_hud = 7,
    toggle_slot_mode = 8,
    save_slot = 9,
    load_slot = 10,
    select_mission = 11,
    play_mission = 12,
    open_general = 13,
    open_hud = 14,
    open_video = 15,
    open_audio = 16,
    open_controls = 17,
    adjust_setting = 18,
    reset_settings = 19,
    count = 20,
};

const char *jc_frontend_action_name(JcFrontendAction action) noexcept;

// The page an action opens, or `count` when the action leaves the menu or
// changes a value in place.
JcFrontendPageId jc_frontend_action_target(JcFrontendAction action) noexcept;

// --- frontend_pc.bl records (authored) ----------------------------------------

// One hashed property of a GUI object, kept with its shipped id. The id -> name
// mapping is only decoded where the reference parser documents it; every other
// id stays opaque (frontend_layout.hpp).
struct JcFrontendProperty {
    enum class Kind : std::uint8_t {
        integer = 0,
        float32 = 1,
        string = 2,
        vector2 = 3,
        vector3 = 4,
        vector4 = 5,
        other = 6,
    };
    std::uint32_t id = 0;
    Kind kind = Kind::other;
    std::int32_t integer = 0;
    float number = 0.0f;
    std::string text;
    std::array<float, 4> values{};
};

// One CGuiTextObject: a page title or hint/footer line.
struct JcFrontendTextObject {
    std::string object_name;
    std::string page;            // owning page object name (298285427)
    std::string text_key;        // object name / display name (3103512718)
    std::string format;          // localized format string (1736485690)
    std::string font;            // .dds reference (2897039319)
    std::string visible_state;   // 731887725
    std::string alternate_state; // 3189845526
    float x = 0.0f;
    float y = 0.0f;
    float scale_x = 0.0f;
    float scale_y = 0.0f;
};

// One CGuiMenuWindow: the authored menu list.
struct JcFrontendMenuWindow {
    std::string object_name;
    std::string page;
    std::string font;
    std::string arrow;
    float x = 0.0f;
    float y = 0.0f;
    float spacing_x = 0.0f; // authored arrow indent
    float spacing_y = 0.0f; // authored row step
    float scale_x = 0.0f;
    float scale_y = 0.0f;
    float item_step = 0.0f;
    std::vector<std::string> items;     // normalized text keys / literals
    std::vector<std::string> raw_items; // exact authored entries
    std::vector<bool> item_restart;     // the authored ` *` suffix
    std::vector<std::string> commands;  // paired command/child names
    std::vector<std::string> focus;     // paired focus states
    std::string up_input;
    std::string down_input;
    std::array<float, 4> selected_color{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> unselected_color{1.0f, 1.0f, 1.0f, 1.0f};
};

// One CGuiLoadSave page container: same anchor fields as a menu window but no
// authored item list (the rows come from the save directory).
struct JcFrontendListWindow {
    std::string object_name;
    std::string class_name;
    std::string page;
    std::string font;
    std::string arrow;
    float x = 0.0f;
    float y = 0.0f;
    float spacing_x = 0.0f;
    float spacing_y = 0.0f;
    float scale_x = 0.0f;
    float scale_y = 0.0f;
    float item_step = 0.0f;
    std::string up_input;
    std::string down_input;
    std::array<float, 4> selected_color{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> unselected_color{1.0f, 1.0f, 1.0f, 1.0f};
};

// One CGuiRadioBtnGrp option row. `label_key` is the owning page menu item whose
// focus state equals this group's focus state (authored pairing, not a name
// heuristic); empty when the shipped data does not pair them.
struct JcFrontendRadioGroup {
    std::string object_name;
    std::string page;
    std::string focus_state;
    std::string label_key;
    std::string font;
    std::vector<std::string> options;
    std::vector<std::string> raw_options;
    std::vector<std::string> option_labels; // options resolved through frontend.csv
    std::int32_t option_id = 0;             // 1134775569 (authored setting id)
    int order = 0;                          // 2469717113 (preserved)
    float x = 0.0f;
    float y = 0.0f;
    float scale_x = 0.0f;
    float scale_y = 0.0f;
};

// One CGuiSpinner volume row.
struct JcFrontendSpinner {
    std::string object_name;
    std::string page;
    std::string focus_state;
    std::string label_key;
    std::string font;
    std::int32_t value = 0; // 1134775569 (authored setting id)
    float x = 0.0f;
    float y = 0.0f;
    float step = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    std::string background;
    std::string hover;
    std::string fill;
};

// One CGuiAnimatedWindow / CGuiWindowObject page container.
struct JcFrontendPageObject {
    std::string name; // object name, or the owning page name when unnamed
    std::string class_name;
    std::string state;                        // 971515153
    std::string background;                   // 692115896
    std::vector<std::string> links;           // 2286868667
    std::vector<std::string> alternate_links; // 3189845526
    float x = 0.0f;
    float y = 0.0f;
};

// One GUI object root: its class, display name and every hashed property.
struct JcFrontendObject {
    std::string class_name;
    std::string name;
    std::map<std::uint32_t, JcFrontendProperty> hashed;
};

// The parsed shipped front end. `parsed` is false for a valid Raw Property
// payload that carries no GUI objects (the `error` then says so); malformed
// bytes are a structured JCResult error instead.
struct JcFrontendLayout {
    std::string source_name;
    bool parsed = false;
    std::string error;
    std::vector<JcFrontendObject> objects;
    std::vector<JcFrontendTextObject> texts;
    std::vector<JcFrontendMenuWindow> menus;
    std::vector<JcFrontendListWindow> lists;
    std::vector<JcFrontendRadioGroup> radios;
    std::vector<JcFrontendSpinner> spinners;
    std::vector<JcFrontendPageObject> pages;
    std::map<std::string, std::size_t> class_counts;

    const JcFrontendMenuWindow *find_menu(std::string_view page) const noexcept;
    const JcFrontendListWindow *find_list(std::string_view page) const noexcept;
    const JcFrontendTextObject *find_text(std::string_view page,
                                          std::string_view object_name) const noexcept;
    // First text object of the page whose format names a {GUI_...} token.
    const JcFrontendTextObject *find_hint(std::string_view page) const noexcept;
    const JcFrontendPageObject *find_page(std::string_view name) const noexcept;
};

// Parses one frontend_pc.bl image through the Raw Property reader. Inputs:
// the complete entry bytes and a source label. Outputs: JCResult with the
// layout. Errors (malformed): the Raw Property reader's structured errors
// (forwarded verbatim with the source label). Unknown classes and property ids
// are ignored, never invented.
JCResult<JcFrontendLayout>
jc_parse_frontend_layout(std::span<const std::uint8_t> bytes,
                         std::string_view source_name = "frontend_pc.bl");

// --- frontend.csv string table (authored) -------------------------------------

// The shipped CSV is a UTF-8 table with a BOM and `#D#`-delimited language
// columns: `#D#key#D#,#D#value#D#,#D#value...`. The first value column is
// English. Rows with fewer than one value are kept with an empty value list.
// Missing keys are a lookup miss (never a fabricated string).
struct JcFrontendStringTable {
    std::string source_name;
    std::vector<std::string> languages;
    std::map<std::string, std::vector<std::string>> rows;

    const std::vector<std::string> *row(std::string_view key) const noexcept;
    std::string english(std::string_view key) const;
};

JcFrontendStringTable jc_parse_frontend_strings(std::span<const std::uint8_t> bytes,
                                                std::string_view source_name = "frontend.csv");

// One authored CSV key or literal: trimmed, looked up in the table, and kept
// verbatim when unresolved (the reference front end's rule).
std::string jc_frontend_resolve_string(const JcFrontendStringTable &strings, std::string_view raw);

// Splits a `$`-separated authored list, preserving empty entries exactly.
std::vector<std::string> jc_frontend_split_dollar_list(std::string_view text);

// --- logical page/action plan -------------------------------------------------

// One rendered row of a page.
struct JcFrontendItem {
    std::string id;       // stable row id ("main.play", "video.row0", ...)
    std::string label;    // resolved English label (or the raw key)
    std::string text_key; // authored key/literal ("" for a native row)
    std::string command;  // authored command string verbatim ("" when none)
    std::string focus;    // authored focus state ("" when none)
    JcFrontendAction action = JcFrontendAction::none;
    JcFrontendAction alternate_action = JcFrontendAction::none;
    JcFrontendPageId target = JcFrontendPageId::count;
    JcFrontendProvenance provenance = JcFrontendProvenance::native;
    std::string evidence;
    int authored_index = -1; // index into JcFrontendPagePlan::authored_items
    int setting_id = -1;     // paired radio/spinner setting id
    float value_x = 0.0f;
    float value_width = 0.0f;
    float value_step = 0.0f;
    bool dynamic = false; // expanded by runtime rows (missions/slots)
};

// One page of the plan.
struct JcFrontendPagePlan {
    JcFrontendPageId id = JcFrontendPageId::main;
    std::string name;         // "main"
    std::string shipped_page; // frontend_pc.bl page object ("" when none)
    std::string anchor_class; // CGuiMenuWindow / CGuiLoadSave / CGuiWindowObject / ""
    bool shipped_layout = false;
    bool dynamic_items = false; // SaveLoad slots / Missions list
    std::string title_object;   // text-object display name used as the title
    std::string title_key;      // authored format string
    std::string title;          // resolved English
    std::string hint_object;
    std::string hint_key;
    std::string hint;
    int menu_index = -1; // index into JcFrontendPlan::layout.menus
    int list_index = -1; // index into JcFrontendPlan::layout.lists
    float x = 0.0f;
    float y = 0.0f;
    float step_x = 0.0f;
    float step_y = 0.0f;
    float scale_x = 0.0f;
    float scale_y = 0.0f;
    float title_x = 0.0f;
    float title_y = 0.0f;
    float hint_x = 0.0f;
    float hint_y = 0.0f;
    std::string font;
    std::string title_font;
    std::string hint_font;
    std::string arrow;
    std::array<float, 4> selected_color{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> unselected_color{1.0f, 1.0f, 1.0f, 1.0f};
    JcFrontendProvenance anchor_provenance = JcFrontendProvenance::native;
    JcFrontendProvenance metrics_provenance = JcFrontendProvenance::native;
    std::string anchor_evidence;
    JcFrontendPageId back_target = JcFrontendPageId::main;
    std::vector<JcFrontendItem> items;          // rendered rows
    std::vector<JcFrontendItem> authored_items; // exact shipped list rows
};

// The W11.5 mission complete/fail screen. No shipped mission-complete string or
// screen layout exists in frontend_pc.bl/frontend.csv, so every value is the
// port's native composition (labelled); the next-mission id itself comes from
// the registered mission list in natural order.
struct JcFrontendResultScreen {
    std::string banner_complete = "MISSION COMPLETE";
    std::string banner_failed = "MISSION FAILED";
    std::string action_retry = "retry";
    std::string action_next = "next_mission";
    std::string action_continue = "continue";
    JcFrontendProvenance provenance = JcFrontendProvenance::native;
};

// The assembled plan. `layout_present`/`strings_present` distinguish an absent
// source from an empty one. `pages` always holds one row per JcFrontendPageId
// below `count`, in enum order.
struct JcFrontendPlan {
    bool layout_present = false;
    bool strings_present = false;
    JcFrontendLayout layout;
    JcFrontendStringTable strings;
    std::vector<JcFrontendPagePlan> pages;
    JcFrontendResultScreen result;
    std::vector<std::string> missing_strings; // sorted unique unresolved keys
    std::uint64_t hash = 0;
};

// Builds the plan. Inputs: optional parsed sources (nullptr when absent).
// Deterministic: identical inputs produce an identical plan and hash.
JcFrontendPlan jc_build_frontend_plan(const JcFrontendLayout *layout,
                                      const JcFrontendStringTable *strings);

// Canonical FNV-1a hash over a fixed field order: every GUI object (class,
// name, hashed property ids/kinds/values), every typed record, every page plan
// (anchors, provenance, titles, hints, items), every resolved string the plan
// uses, and the missing-key list. Floats mix their IEEE-754 bit patterns.
std::uint64_t jc_frontend_plan_hash(const JcFrontendPlan &plan) noexcept;

// Counts for the bridge report and the corpus census.
struct JcFrontendCensus {
    std::size_t objects = 0;
    std::size_t menus = 0;
    std::size_t texts = 0;
    std::size_t lists = 0;
    std::size_t radios = 0;
    std::size_t spinners = 0;
    std::size_t page_objects = 0;
    std::size_t pages_with_shipped_layout = 0;
    std::size_t logical_items = 0;
    std::size_t authored_items = 0;
    std::size_t commands_mapped = 0;
    std::size_t commands_unmapped = 0;
    std::size_t strings_resolved = 0;
    std::size_t strings_missing = 0;
};
JcFrontendCensus jc_frontend_census(const JcFrontendPlan &plan) noexcept;

// --- 16:9 viewport math --------------------------------------------------------

// Authored fractions are relative to the 16:9 front-end content rect inside
// the render surface (the original captures are 1024x576 content in a 1024x768
// window, so the title at Y=0.370 lands at y=96+213=309).
struct JcFrontendRect {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct JcFrontendPoint {
    float x = 0.0f;
    float y = 0.0f;
};

// Largest centred 16:9 rect inside width x height. Zero surface -> zero rect.
JcFrontendRect jc_frontend_viewport_rect(int width, int height) noexcept;

// Authored (x, y) fraction -> absolute point inside the 16:9 rect.
JcFrontendPoint jc_frontend_point(float x, float y, int width, int height) noexcept;

// Authored list origin plus `row` row steps: y uses step_y.
JcFrontendPoint jc_frontend_row_point(float x, float y, float step_y, int row, int width,
                                      int height) noexcept;

// Authored value-column x at the same row (the radio/spinner column).
JcFrontendPoint jc_frontend_value_point(float value_x, float y, float step_y, int row, int width,
                                        int height) noexcept;

// --- mission order (W11.5 next-mission flow) ----------------------------------

// Natural campaign order of mission ids: split into digit and non-digit runs,
// digits compare numerically, text byte-wise; a shorter equal prefix sorts
// first. A1M2 < A1M10. Deterministic, locale-free.
bool jc_frontend_mission_id_less(std::string_view a, std::string_view b) noexcept;

// The id after `current` in natural order, wrapping to the first id; "" for an
// empty list or when `current` is not in the list and has no successor.
std::string jc_frontend_next_mission(const std::vector<std::string> &mission_ids,
                                     std::string_view current);

// --- navigation state (bridge/tests) -------------------------------------------

// The reference front end's input events (MenuEvent) plus the value-column
// left/right pair already covered by `left`/`right`.
enum class JcFrontendEvent : std::uint8_t {
    up = 0,
    down = 1,
    left = 2,
    right = 3,
    accept = 4,
    back = 5,
    count = 6,
};

const char *jc_frontend_event_name(JcFrontendEvent event) noexcept;
std::optional<JcFrontendEvent> jc_frontend_event_from_name(std::string_view name) noexcept;

// The navigator state the bridge exposes for tests. `slot_mode` is the
// SaveLoad page's MODE row (0 save, 1 load).
struct JcFrontendNavigation {
    JcFrontendPageId page = JcFrontendPageId::main;
    int selected = 0;
    int slot_mode = 0;
    bool quit = false;
};

// One navigation result; `page`/`selected`/`quit` mirror the updated state.
struct JcFrontendNavResult {
    JcFrontendPageId page = JcFrontendPageId::main;
    int selected = 0;
    JcFrontendAction action = JcFrontendAction::none;
    bool handled = false;
    bool quit = false;
};

// Rows a page shows for a runtime row count: one dynamic row expands to
// max(dynamic_rows, 1) rows, so the empty placeholder row stays navigable.
int jc_frontend_row_count(const JcFrontendPagePlan &page, std::size_t dynamic_rows) noexcept;

// The item under `row` after expansion (dynamic rows share their template
// item), or nullptr when out of range.
const JcFrontendItem *jc_frontend_row_item(const JcFrontendPagePlan &page, int row,
                                           std::size_t dynamic_rows) noexcept;

// Applies one event to the navigation state. Up/down wrap over the expanded
// rows. Accept activates the selected row: page targets switch pages, back
// follows `back_target` (or quits on Main), Quit sets quit. Left/right returns
// the in-place action of the row (adjust_setting, toggle_hud,
// toggle_slot_mode) and flips slot_mode on the SaveLoad page. The runtime
// enabled mask is the caller's: the plan never knows checkpoint/slot state.
JcFrontendNavResult jc_frontend_navigate(const JcFrontendPlan &plan, JcFrontendNavigation &state,
                                         JcFrontendEvent event, std::size_t dynamic_rows = 0);

} // namespace just_godot
