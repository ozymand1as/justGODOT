#include "runtime/frontend_plan.hpp"

#include "archive/raw_property_reader.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <utility>

// Front-end data/action plan (docs/playability-plan.md W11.2/W11.5). Evidence
// lives in the shipped frontend_pc.bl object graph, frontend.csv and the
// reference front end (jcause/remaster/frontend). Every authored value below is
// read from the archive; every native interpretation is named in a comment,
// at the item's evidence string, or at the page's anchor_evidence. Nothing is
// fabricated: an absent string stays its raw key, an absent page stays a
// labelled native composition.

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a 64, plan section 9.3) ---------------------
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// --- text helpers -------------------------------------------------------------

std::string trim(std::string_view text) {
    std::size_t start = 0;
    std::size_t end = text.size();
    while (start < end && (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' ||
                           text[start] == '\n')) {
        ++start;
    }
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                           text[end - 1] == '\n')) {
        --end;
    }
    return std::string(text.substr(start, end - start));
}

std::string ascii_lower(std::string_view text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const char character : text) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    return lowered;
}

std::vector<std::string> split_whitespace(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t index = 0;
    while (index < text.size()) {
        while (index < text.size() && (text[index] == ' ' || text[index] == '\t' ||
                                       text[index] == '\r' || text[index] == '\n')) {
            ++index;
        }
        const std::size_t start = index;
        while (index < text.size() && text[index] != ' ' && text[index] != '\t' &&
               text[index] != '\r' && text[index] != '\n') {
            ++index;
        }
        if (index > start) {
            tokens.emplace_back(text.substr(start, index - start));
        }
    }
    return tokens;
}

// --- Raw Property lookups -----------------------------------------------------

JcFrontendProperty to_property(std::uint32_t id, const RawPropertyVariant &variant) {
    JcFrontendProperty property;
    property.id = id;
    switch (variant.type) {
    case RawPropertyVariantType::Int32:
        property.kind = JcFrontendProperty::Kind::integer;
        property.integer = variant.int32_value;
        break;
    case RawPropertyVariantType::Float32:
        property.kind = JcFrontendProperty::Kind::float32;
        property.number = variant.float32_value;
        break;
    case RawPropertyVariantType::Bytes:
        property.kind = JcFrontendProperty::Kind::string;
        property.text.assign(reinterpret_cast<const char *>(variant.byte_data.data()),
                             variant.byte_data.size());
        break;
    case RawPropertyVariantType::Vector2:
    case RawPropertyVariantType::Vector3:
    case RawPropertyVariantType::Vector4:
        property.kind = variant.type == RawPropertyVariantType::Vector2
                            ? JcFrontendProperty::Kind::vector2
                            : (variant.type == RawPropertyVariantType::Vector3
                                   ? JcFrontendProperty::Kind::vector3
                                   : JcFrontendProperty::Kind::vector4);
        for (std::size_t i = 0; i < variant.float_values.size() && i < 4; ++i) {
            property.values[i] = variant.float_values[i];
        }
        break;
    default:
        property.kind = JcFrontendProperty::Kind::other;
        break;
    }
    return property;
}

// Every hashed variant of the subtree, in section order (later ids override
// earlier ones exactly as the reference front-end reader does).
void collect_properties(const RawPropertyNode &node,
                        std::map<std::uint32_t, JcFrontendProperty> &out) {
    for (const RawPropertySection &section : node.sections) {
        for (const RawPropertyHashedVariant &hashed : section.hashed_variants) {
            out[hashed.id] = to_property(hashed.id, hashed.variant);
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            collect_properties(*child.node, out);
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            collect_properties(*child.node, out);
        }
    }
}

const JcFrontendProperty *find_property(const std::map<std::uint32_t, JcFrontendProperty> &p,
                                        std::uint32_t id) noexcept {
    const auto found = p.find(id);
    return found == p.end() ? nullptr : &found->second;
}

float property_float(const std::map<std::uint32_t, JcFrontendProperty> &p, std::uint32_t id,
                     float fallback = 0.0f) noexcept {
    const JcFrontendProperty *value = find_property(p, id);
    if (value == nullptr) {
        return fallback;
    }
    if (value->kind == JcFrontendProperty::Kind::float32) {
        return value->number;
    }
    if (value->kind == JcFrontendProperty::Kind::integer) {
        return static_cast<float>(value->integer);
    }
    return fallback;
}

std::int32_t property_integer(const std::map<std::uint32_t, JcFrontendProperty> &p,
                              std::uint32_t id, std::int32_t fallback = 0) noexcept {
    const JcFrontendProperty *value = find_property(p, id);
    if (value == nullptr) {
        return fallback;
    }
    if (value->kind == JcFrontendProperty::Kind::integer) {
        return value->integer;
    }
    if (value->kind == JcFrontendProperty::Kind::float32) {
        return static_cast<std::int32_t>(value->number);
    }
    return fallback;
}

std::pair<float, float> property_vec2(const std::map<std::uint32_t, JcFrontendProperty> &p,
                                      std::uint32_t id) noexcept {
    const JcFrontendProperty *value = find_property(p, id);
    if (value == nullptr || (value->kind != JcFrontendProperty::Kind::vector2 &&
                             value->kind != JcFrontendProperty::Kind::vector3 &&
                             value->kind != JcFrontendProperty::Kind::vector4)) {
        return {0.0f, 0.0f};
    }
    return {value->values[0], value->values[1]};
}

std::string property_text(const std::map<std::uint32_t, JcFrontendProperty> &p, std::uint32_t id) {
    const JcFrontendProperty *value = find_property(p, id);
    return value != nullptr && value->kind == JcFrontendProperty::Kind::string ? value->text
                                                                               : std::string();
}

std::array<float, 4> property_vec4(const std::map<std::uint32_t, JcFrontendProperty> &p,
                                   std::uint32_t id, std::array<float, 4> fallback) noexcept {
    const JcFrontendProperty *value = find_property(p, id);
    if (value == nullptr || (value->kind != JcFrontendProperty::Kind::vector2 &&
                             value->kind != JcFrontendProperty::Kind::vector3 &&
                             value->kind != JcFrontendProperty::Kind::vector4)) {
        return fallback;
    }
    return value->values;
}

// --- decoded property ids (frontend_layout.hpp) ------------------------------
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
constexpr std::uint32_t kVisibleState = 731887725u;
constexpr std::uint32_t kAlternateState = 3189845526u;
constexpr std::uint32_t kClass = 4019264788u;
constexpr std::uint32_t kName = 3103512718u;
constexpr std::uint32_t kFormat = 1736485690u;
constexpr std::uint32_t kFont = 2897039319u;
constexpr std::uint32_t kArrow = 274528792u;
constexpr std::uint32_t kSelected = 1081868506u;
constexpr std::uint32_t kUnselected = 2503211731u;
constexpr std::uint32_t kOrder = 2469717113u;
constexpr std::uint32_t kUpInput = 2277319881u;
constexpr std::uint32_t kDownInput = 3271855833u;

constexpr std::uint32_t kRadioX = 3464407212u;
constexpr std::uint32_t kRadioY = 190976863u;
constexpr std::uint32_t kRadioFocus = 971515153u;
constexpr std::uint32_t kRadioOptionId = 1134775569u;

constexpr std::uint32_t kSpinnerX = 2399369473u;
constexpr std::uint32_t kSpinnerY = 2239667056u;
constexpr std::uint32_t kSpinnerStep = 324356344u;
constexpr std::uint32_t kSpinnerWidth = 1452664204u;
constexpr std::uint32_t kSpinnerHeight = 1512611738u;
constexpr std::uint32_t kSpinnerBackground = 657553754u;
constexpr std::uint32_t kSpinnerHover = 3230743763u;
constexpr std::uint32_t kSpinnerFill = 3420792247u;

constexpr std::uint32_t kPageState = 971515153u;
constexpr std::uint32_t kPageBackground = 692115896u;
constexpr std::uint32_t kPageLinks = 2286868667u;
constexpr std::uint32_t kPageAlternateLinks = 3189845526u;

// One authored `$` entry: leading/trailing spaces are formatting; a trailing
// ` *` marks a restart-sensitive row and is not part of the key.
std::string normalize_item_entry(std::string_view entry, bool *restart) {
    std::string text = trim(entry);
    bool flagged = false;
    if (text.size() >= 2 && text.compare(text.size() - 2, 2, " *") == 0) {
        text.erase(text.size() - 2);
        text = trim(text);
        flagged = true;
    }
    if (restart != nullptr) {
        *restart = flagged;
    }
    return text;
}

} // namespace

// --- provenance/page/action names ---------------------------------------------

const char *jc_frontend_provenance_name(JcFrontendProvenance provenance) noexcept {
    switch (provenance) {
    case JcFrontendProvenance::authored:
        return "authored";
    case JcFrontendProvenance::native:
        return "native";
    case JcFrontendProvenance::missing:
        return "missing";
    }
    return "native";
}

const char *jc_frontend_page_name(JcFrontendPageId page) noexcept {
    switch (page) {
    case JcFrontendPageId::main:
        return "main";
    case JcFrontendPageId::options:
        return "options";
    case JcFrontendPageId::saveload:
        return "saveload";
    case JcFrontendPageId::missions:
        return "missions";
    case JcFrontendPageId::general:
        return "general";
    case JcFrontendPageId::hud:
        return "hud";
    case JcFrontendPageId::video:
        return "video";
    case JcFrontendPageId::audio:
        return "audio";
    case JcFrontendPageId::controls:
        return "controls";
    case JcFrontendPageId::count:
        break;
    }
    return "unknown";
}

std::optional<JcFrontendPageId> jc_frontend_page_from_name(std::string_view name) noexcept {
    const std::string value = ascii_lower(trim(name));
    for (int i = 0; i < static_cast<int>(JcFrontendPageId::count); ++i) {
        const auto page = static_cast<JcFrontendPageId>(i);
        if (value == jc_frontend_page_name(page)) {
            return page;
        }
    }
    if (value == "settings") {
        return JcFrontendPageId::options;
    }
    if (value == "save" || value == "load" || value == "save/load") {
        return JcFrontendPageId::saveload;
    }
    if (value == "mission") {
        return JcFrontendPageId::missions;
    }
    return std::nullopt;
}

const char *jc_frontend_action_name(JcFrontendAction action) noexcept {
    switch (action) {
    case JcFrontendAction::none:
        return "none";
    case JcFrontendAction::play:
        return "play";
    case JcFrontendAction::continue_game:
        return "continue";
    case JcFrontendAction::options:
        return "options";
    case JcFrontendAction::saveload:
        return "saveload";
    case JcFrontendAction::back:
        return "back";
    case JcFrontendAction::quit:
        return "quit";
    case JcFrontendAction::toggle_hud:
        return "toggle_hud";
    case JcFrontendAction::toggle_slot_mode:
        return "toggle_slot_mode";
    case JcFrontendAction::save_slot:
        return "save_slot";
    case JcFrontendAction::load_slot:
        return "load_slot";
    case JcFrontendAction::select_mission:
        return "select_mission";
    case JcFrontendAction::play_mission:
        return "play_mission";
    case JcFrontendAction::open_general:
        return "open_general";
    case JcFrontendAction::open_hud:
        return "open_hud";
    case JcFrontendAction::open_video:
        return "open_video";
    case JcFrontendAction::open_audio:
        return "open_audio";
    case JcFrontendAction::open_controls:
        return "open_controls";
    case JcFrontendAction::adjust_setting:
        return "adjust_setting";
    case JcFrontendAction::reset_settings:
        return "reset_settings";
    case JcFrontendAction::count:
        break;
    }
    return "none";
}

JcFrontendPageId jc_frontend_action_target(JcFrontendAction action) noexcept {
    switch (action) {
    case JcFrontendAction::options:
        return JcFrontendPageId::options;
    case JcFrontendAction::saveload:
        return JcFrontendPageId::saveload;
    case JcFrontendAction::select_mission:
        return JcFrontendPageId::missions;
    case JcFrontendAction::open_general:
        return JcFrontendPageId::general;
    case JcFrontendAction::open_hud:
        return JcFrontendPageId::hud;
    case JcFrontendAction::open_video:
        return JcFrontendPageId::video;
    case JcFrontendAction::open_audio:
        return JcFrontendPageId::audio;
    case JcFrontendAction::open_controls:
        return JcFrontendPageId::controls;
    default:
        break;
    }
    return JcFrontendPageId::count;
}

// --- frontend_pc.bl parser -----------------------------------------------------

const JcFrontendMenuWindow *JcFrontendLayout::find_menu(std::string_view page) const noexcept {
    for (const JcFrontendMenuWindow &menu : menus) {
        if (menu.page == page) {
            return &menu;
        }
    }
    return nullptr;
}

const JcFrontendListWindow *JcFrontendLayout::find_list(std::string_view page) const noexcept {
    for (const JcFrontendListWindow &list : lists) {
        if (list.page == page) {
            return &list;
        }
    }
    return nullptr;
}

const JcFrontendTextObject *
JcFrontendLayout::find_text(std::string_view page, std::string_view object_name) const noexcept {
    for (const JcFrontendTextObject &text : texts) {
        if (text.page == page && text.text_key == object_name) {
            return &text;
        }
    }
    return nullptr;
}

const JcFrontendTextObject *JcFrontendLayout::find_hint(std::string_view page) const noexcept {
    for (const JcFrontendTextObject &text : texts) {
        if (text.page == page && text.format.find("{GUI_") != std::string::npos) {
            return &text;
        }
    }
    return nullptr;
}

const JcFrontendPageObject *JcFrontendLayout::find_page(std::string_view name) const noexcept {
    for (const JcFrontendPageObject &page : pages) {
        if (page.name == name) {
            return &page;
        }
    }
    return nullptr;
}

JCResult<JcFrontendLayout> jc_parse_frontend_layout(std::span<const std::uint8_t> bytes,
                                                    std::string_view source_name) {
    JCResult<std::vector<RawPropertyNode>> roots = raw_property_parse_root_list(bytes, source_name);
    if (!roots) {
        return JCResult<JcFrontendLayout>::err(roots.error());
    }
    JcFrontendLayout layout;
    layout.source_name = std::string(source_name);
    for (const RawPropertyNode &node : roots.value()) {
        std::map<std::uint32_t, JcFrontendProperty> properties;
        collect_properties(node, properties);

        JcFrontendObject object;
        object.class_name = property_text(properties, kClass);
        object.name = property_text(properties, kName);
        object.hashed = properties;
        if (object.class_name.empty()) {
            continue; // tag-only root, not a GUI object
        }
        ++layout.class_counts[object.class_name];

        if (object.class_name == "CGuiMenuWindow") {
            JcFrontendMenuWindow menu;
            menu.object_name = object.name;
            menu.page = trim(property_text(properties, kPage));
            menu.font = property_text(properties, kFont);
            menu.arrow = property_text(properties, kArrow);
            menu.x = property_float(properties, kX);
            menu.y = property_float(properties, kY);
            const auto spacing = property_vec2(properties, kItemSpacing);
            menu.spacing_x = spacing.first;
            menu.spacing_y = spacing.second;
            const auto scale = property_vec2(properties, kItemScale);
            menu.scale_x = scale.first;
            menu.scale_y = scale.second;
            menu.item_step = property_float(properties, kItemStep);
            menu.selected_color = property_vec4(properties, kSelected, menu.selected_color);
            menu.unselected_color = property_vec4(properties, kUnselected, menu.unselected_color);
            menu.up_input = trim(property_text(properties, kUpInput));
            menu.down_input = trim(property_text(properties, kDownInput));
            menu.raw_items = jc_frontend_split_dollar_list(property_text(properties, kItemText));
            for (const std::string &raw : menu.raw_items) {
                bool restart = false;
                menu.items.push_back(normalize_item_entry(raw, &restart));
                menu.item_restart.push_back(restart);
            }
            menu.commands = jc_frontend_split_dollar_list(property_text(properties, kItemCommands));
            menu.focus = jc_frontend_split_dollar_list(property_text(properties, kItemFocus));
            layout.menus.push_back(std::move(menu));
        } else if (object.class_name == "CGuiTextObject") {
            JcFrontendTextObject text;
            text.object_name = object.name;
            text.page = trim(property_text(properties, kPage));
            text.text_key = property_text(properties, kName);
            text.format = property_text(properties, kFormat);
            text.font = property_text(properties, kFont);
            text.visible_state = trim(property_text(properties, kVisibleState));
            text.alternate_state = trim(property_text(properties, kAlternateState));
            text.x = property_float(properties, kX);
            text.y = property_float(properties, kY);
            text.scale_x = property_float(properties, kScaleX);
            text.scale_y = property_float(properties, kScaleY);
            layout.texts.push_back(std::move(text));
        } else if (object.class_name == "CGuiLoadSave") {
            JcFrontendListWindow list;
            list.object_name = object.name;
            list.class_name = object.class_name;
            list.page = trim(property_text(properties, kPage));
            list.font = property_text(properties, kFont);
            list.arrow = property_text(properties, kArrow);
            list.x = property_float(properties, kX);
            list.y = property_float(properties, kY);
            const auto spacing = property_vec2(properties, kItemSpacing);
            list.spacing_x = spacing.first;
            list.spacing_y = spacing.second;
            const auto scale = property_vec2(properties, kItemScale);
            list.scale_x = scale.first;
            list.scale_y = scale.second;
            list.item_step = property_float(properties, kItemStep);
            list.up_input = trim(property_text(properties, kUpInput));
            list.down_input = trim(property_text(properties, kDownInput));
            list.selected_color = property_vec4(properties, kSelected, list.selected_color);
            list.unselected_color = property_vec4(properties, kUnselected, list.unselected_color);
            layout.lists.push_back(std::move(list));
        } else if (object.class_name == "CGuiRadioBtnGrp") {
            JcFrontendRadioGroup radio;
            radio.object_name = object.name;
            radio.page = trim(property_text(properties, kPage));
            radio.focus_state = trim(property_text(properties, kRadioFocus));
            radio.font = property_text(properties, kFont);
            radio.option_id = property_integer(properties, kRadioOptionId);
            radio.order = property_integer(properties, kOrder);
            radio.x = property_float(properties, kRadioX);
            radio.y = property_float(properties, kRadioY);
            const auto scale = property_vec2(properties, kItemScale);
            radio.scale_x = scale.first;
            radio.scale_y = scale.second;
            radio.raw_options = jc_frontend_split_dollar_list(property_text(properties, kItemText));
            for (const std::string &raw : radio.raw_options) {
                radio.options.push_back(normalize_item_entry(raw, nullptr));
            }
            layout.radios.push_back(std::move(radio));
        } else if (object.class_name == "CGuiSpinner") {
            JcFrontendSpinner spinner;
            spinner.object_name = object.name;
            spinner.page = trim(property_text(properties, kPage));
            spinner.focus_state = trim(property_text(properties, kPageState));
            spinner.font = property_text(properties, kFont);
            spinner.value = property_integer(properties, kRadioOptionId);
            spinner.x = property_float(properties, kSpinnerX);
            spinner.y = property_float(properties, kSpinnerY);
            spinner.step = property_float(properties, kSpinnerStep);
            spinner.width = property_float(properties, kSpinnerWidth);
            spinner.height = property_float(properties, kSpinnerHeight);
            spinner.background = property_text(properties, kSpinnerBackground);
            spinner.hover = property_text(properties, kSpinnerHover);
            spinner.fill = property_text(properties, kSpinnerFill);
            layout.spinners.push_back(std::move(spinner));
        }
        if (object.class_name == "CGuiAnimatedWindow" || object.class_name == "CGuiWindowObject") {
            JcFrontendPageObject page;
            page.name = object.name.empty() ? trim(property_text(properties, kPage)) : object.name;
            page.class_name = object.class_name;
            page.state = trim(property_text(properties, kPageState));
            page.background = property_text(properties, kPageBackground);
            const std::string links = property_text(properties, kPageLinks);
            if (!links.empty()) {
                page.links = jc_frontend_split_dollar_list(links);
            }
            const std::string alternate = property_text(properties, kPageAlternateLinks);
            if (!alternate.empty()) {
                page.alternate_links = jc_frontend_split_dollar_list(alternate);
            }
            page.x = property_float(properties, kX);
            page.y = property_float(properties, kY);
            if (!page.name.empty()) {
                layout.pages.push_back(std::move(page));
            }
        }
        layout.objects.push_back(std::move(object));
    }
    // The option-row label pairing is authored data: the group's focus state is
    // parallel to the owning page's menu focus list and item list.
    const auto label_for = [&layout](const std::string &page_name, const std::string &focus_state) {
        for (const JcFrontendMenuWindow &menu : layout.menus) {
            if (menu.page != page_name) {
                continue;
            }
            for (std::size_t i = 0; i < menu.focus.size() && i < menu.items.size(); ++i) {
                if (trim(menu.focus[i]) == focus_state) {
                    return menu.items[i];
                }
            }
        }
        return std::string();
    };
    for (JcFrontendRadioGroup &radio : layout.radios) {
        radio.label_key = label_for(radio.page, radio.focus_state);
    }
    for (JcFrontendSpinner &spinner : layout.spinners) {
        spinner.label_key = label_for(spinner.page, spinner.focus_state);
    }
    layout.parsed = !layout.objects.empty();
    if (!layout.parsed) {
        layout.error = "frontend layout: no GUI objects in the Raw Property payload";
    }
    return JCResult<JcFrontendLayout>::ok(std::move(layout));
}

// --- string table -------------------------------------------------------------

const std::vector<std::string> *JcFrontendStringTable::row(std::string_view key) const noexcept {
    const auto found = rows.find(std::string(key));
    return found == rows.end() ? nullptr : &found->second;
}

std::string JcFrontendStringTable::english(std::string_view key) const {
    const std::vector<std::string> *values = row(key);
    if (values == nullptr || values->empty()) {
        return {};
    }
    return values->front();
}

std::vector<std::string> jc_frontend_split_dollar_list(std::string_view text) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t next = text.find('$', start);
        if (next == std::string_view::npos) {
            out.emplace_back(text.substr(start));
            break;
        }
        out.emplace_back(text.substr(start, next - start));
        start = next + 1;
    }
    return out;
}

JcFrontendStringTable jc_parse_frontend_strings(std::span<const std::uint8_t> bytes,
                                                std::string_view source_name) {
    JcFrontendStringTable table;
    table.source_name = std::string(source_name);
    // Seven authored language columns (English first), matching the shipped
    // CSV header shape documented in the reference layout reader.
    table.languages = {"en", "fr", "de", "es", "it", "pl", "extra"};
    std::string_view text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") {
        text.remove_prefix(3);
    }
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find('\n', start);
        std::string_view line = text.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (!line.empty()) {
            std::vector<std::string> cells;
            std::size_t cell = 0;
            while (true) {
                const std::size_t next = line.find("#D#", cell);
                if (next == std::string_view::npos) {
                    cells.emplace_back(line.substr(cell));
                    break;
                }
                cells.emplace_back(line.substr(cell, next - cell));
                cell = next + 3;
            }
            if (cells.size() > 3 && !cells[1].empty()) {
                const std::string key = cells[1];
                std::vector<std::string> values;
                for (std::size_t i = 3; i < cells.size(); i += 2) {
                    if (values.size() >= table.languages.size()) {
                        break;
                    }
                    values.push_back(cells[i]);
                }
                table.rows[key] = std::move(values);
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return table;
}

std::string jc_frontend_resolve_string(const JcFrontendStringTable &strings, std::string_view raw) {
    const std::string key = trim(raw);
    if (key.empty()) {
        return {};
    }
    if (const std::vector<std::string> *row = strings.row(key); row != nullptr && !row->empty()) {
        return row->front();
    }
    return key;
}

// --- action mapping (authored command -> reference action) -------------------

// Maps one authored command string to the reference front end's action. The
// command tokens are shipped; the action names are the reference state
// machine's. `has_setting` is true when the row owns a radio/spinner.
JcFrontendAction action_from_command(std::string_view command, bool has_setting) {
    for (const std::string &token : split_whitespace(command)) {
        if (token == "frontend_start" || token == "frontend_newgame") {
            return JcFrontendAction::play;
        }
        if (token == "frontend_loadgame") {
            return JcFrontendAction::saveload;
        }
        if (token == "frontend_settings") {
            return JcFrontendAction::options;
        }
        if (token == "frontend_s_general") {
            return JcFrontendAction::open_general;
        }
        if (token == "frontend_s_hud") {
            return JcFrontendAction::open_hud;
        }
        if (token == "frontend_s_video") {
            return JcFrontendAction::open_video;
        }
        if (token == "frontend_s_audio") {
            return JcFrontendAction::open_audio;
        }
        if (token == "frontend_s_control") {
            return JcFrontendAction::open_controls;
        }
        if (token == "exitgame_dlg_show") {
            return JcFrontendAction::quit;
        }
        if (token.rfind("reset_", 0) == 0) {
            return JcFrontendAction::reset_settings;
        }
    }
    return has_setting ? JcFrontendAction::adjust_setting : JcFrontendAction::none;
}

// --- page assembly ------------------------------------------------------------

namespace {

struct PageSource {
    JcFrontendPageId id;
    const char *name;
    const char *shipped_page;
    const char *title_object;
    const char *native_title;
    JcFrontendPageId back_target;
};

constexpr PageSource kPageSources[] = {
    {JcFrontendPageId::main, "main", "parent_fe_main", "text_MAIN MENU", "MAIN MENU",
     JcFrontendPageId::main},
    {JcFrontendPageId::options, "options", "parent_fe_settings", "text_SETTINGS", "SETTINGS",
     JcFrontendPageId::main},
    {JcFrontendPageId::saveload, "saveload", "parent_fe_loadgame", "text_loadgame", "LOAD GAME",
     JcFrontendPageId::main},
    {JcFrontendPageId::missions, "missions", "", "", "SELECT MISSION", JcFrontendPageId::main},
    {JcFrontendPageId::general, "general", "parent_fe_settings_gen", "text_GENERAL SETTINGS",
     "GENERAL SETTINGS", JcFrontendPageId::options},
    {JcFrontendPageId::hud, "hud", "parent_fe_settings_hud", "text_HUD_SETTINGS", "HUD SETTINGS",
     JcFrontendPageId::options},
    {JcFrontendPageId::video, "video", "parent_fe_settings_video", "text_VIDEO SETTINGS",
     "VIDEO SETTINGS", JcFrontendPageId::options},
    {JcFrontendPageId::audio, "audio", "parent_fe_settings_audio", "text_audiosettings",
     "AUDIO SETTINGS", JcFrontendPageId::options},
    {JcFrontendPageId::controls, "controls", "parent_fe_settings_con", "text_CONTROLS", "CONTROLS",
     JcFrontendPageId::options},
};

constexpr float kDefaultStepX = 0.032f; // the shipped list arrow indent (every menu)
constexpr float kDefaultStepY = 0.047f; // the shipped list row step
constexpr float kDefaultScale = 0.7f;
constexpr float kDefaultListX = 0.073f; // the shipped list anchor
constexpr float kDefaultListY = 0.414f;

struct PageBuilder {
    const JcFrontendLayout &layout;
    const JcFrontendStringTable &strings;
    std::set<std::string> missing;

    std::string resolve(std::string_view raw) {
        const std::string key = trim(raw);
        if (key.empty()) {
            return {};
        }
        if (strings.row(key) == nullptr) {
            missing.insert(key);
        }
        return jc_frontend_resolve_string(strings, key);
    }
};

JcFrontendItem make_item(std::string id, std::string label, JcFrontendAction action,
                         JcFrontendProvenance provenance, std::string evidence) {
    JcFrontendItem item;
    item.id = std::move(id);
    item.label = std::move(label);
    item.action = action;
    item.target = jc_frontend_action_target(action);
    item.provenance = provenance;
    item.evidence = std::move(evidence);
    return item;
}

// Exact authored list rows of one menu window, with the action mapping applied.
std::vector<JcFrontendItem> authored_rows(PageBuilder &builder, const JcFrontendMenuWindow &menu,
                                          const std::string &page_name) {
    std::vector<JcFrontendItem> rows;
    rows.reserve(menu.items.size());
    for (std::size_t i = 0; i < menu.items.size(); ++i) {
        JcFrontendItem item;
        item.id = page_name + ".authored" + std::to_string(i);
        item.text_key = menu.items[i];
        item.label = builder.resolve(menu.items[i]);
        item.provenance = JcFrontendProvenance::authored;
        item.authored_index = static_cast<int>(i);
        if (i < menu.commands.size()) {
            item.command = menu.commands[i];
        }
        if (i < menu.focus.size()) {
            item.focus = menu.focus[i];
        }
        bool has_setting = false;
        for (std::size_t r = 0; r < builder.layout.radios.size(); ++r) {
            const JcFrontendRadioGroup &radio = builder.layout.radios[r];
            if (radio.page == menu.page && radio.label_key == item.text_key) {
                has_setting = true;
                item.setting_id = radio.option_id;
                item.value_x = radio.x;
                break;
            }
        }
        for (std::size_t s = 0; s < builder.layout.spinners.size(); ++s) {
            const JcFrontendSpinner &spinner = builder.layout.spinners[s];
            if (spinner.page == menu.page && spinner.label_key == item.text_key) {
                has_setting = true;
                item.setting_id = spinner.value;
                item.value_x = spinner.x;
                item.value_width = spinner.width;
                item.value_step = spinner.step;
                break;
            }
        }
        item.action = action_from_command(item.command, has_setting);
        item.target = jc_frontend_action_target(item.action);
        item.evidence = "frontend_pc.bl CGuiMenuWindow '" + menu.page + "' item " +
                        std::to_string(i) + " command '" + item.command + "'";
        rows.push_back(std::move(item));
    }
    return rows;
}

// The logical rows of one page (the reference menu graph over the shipped rows).
void build_logical_rows(JcFrontendPagePlan &page) {
    const auto label_of = [&page](int authored_index) {
        if (authored_index < 0 || authored_index >= static_cast<int>(page.authored_items.size())) {
            return std::string();
        }
        return page.authored_items[static_cast<std::size_t>(authored_index)].label;
    };
    const auto add = [&page](JcFrontendItem item) {
        page.items.push_back(std::move(item));
        return page.items.size() - 1;
    };

    switch (page.id) {
    case JcFrontendPageId::main: {
        JcFrontendItem play = make_item(
            "main.play", label_of(0), JcFrontendAction::play, JcFrontendProvenance::authored,
            "authored row 0 (frontend_start) -> play (reference front end)");
        play.authored_index = 0;
        add(std::move(play));
        JcFrontendItem options = make_item("main.options", label_of(1), JcFrontendAction::options,
                                           JcFrontendProvenance::authored,
                                           "authored row 1 (frontend_settings) -> options");
        options.authored_index = 1;
        add(std::move(options));
        add(make_item("main.missions", "SELECT MISSION", JcFrontendAction::select_mission,
                      JcFrontendProvenance::native,
                      "native row (reference Main list); opens the native Missions page"));
        add(make_item("main.continue", "CONTINUE", JcFrontendAction::continue_game,
                      JcFrontendProvenance::native,
                      "native row (reference Main list); enabled by a checkpoint"));
        add(make_item("main.saveload", "SAVE / LOAD", JcFrontendAction::saveload,
                      JcFrontendProvenance::native,
                      "native row (reference Main list); opens the authored load page"));
        JcFrontendItem quit =
            make_item("main.quit", label_of(3), JcFrontendAction::quit,
                      JcFrontendProvenance::authored, "authored row 3 (exitgame_dlg_show) -> quit");
        quit.authored_index = 3;
        add(std::move(quit));
        break;
    }
    case JcFrontendPageId::options: {
        static const char *const kIds[5] = {"options.general", "options.hud", "options.video",
                                            "options.audio", "options.controls"};
        static const JcFrontendAction kActions[5] = {
            JcFrontendAction::open_general, JcFrontendAction::open_hud,
            JcFrontendAction::open_video, JcFrontendAction::open_audio,
            JcFrontendAction::open_controls};
        for (int i = 0; i < 5; ++i) {
            JcFrontendItem item =
                make_item(kIds[i], label_of(i), kActions[i], JcFrontendProvenance::authored,
                          "authored settings row " + std::to_string(i) + " -> " +
                              jc_frontend_action_name(kActions[i]));
            item.authored_index = i;
            add(std::move(item));
        }
        add(make_item("options.hud_master", "GAME HUD", JcFrontendAction::toggle_hud,
                      JcFrontendProvenance::native,
                      "native row (reference Options list); toggles the in-game HUD"));
        add(make_item("options.back", "BACK", JcFrontendAction::back, JcFrontendProvenance::native,
                      "native row; back to Main"));
        break;
    }
    case JcFrontendPageId::saveload: {
        add(make_item("saveload.mode", "MODE: SAVE", JcFrontendAction::toggle_slot_mode,
                      JcFrontendProvenance::native,
                      "native row; left/right flips SAVE/LOAD (reference slot page)"));
        JcFrontendItem slot = make_item(
            "saveload.slot", "SLOT", JcFrontendAction::save_slot, JcFrontendProvenance::native,
            "native row expanded from the save slot store; LOAD mode uses load_slot");
        slot.alternate_action = JcFrontendAction::load_slot;
        slot.dynamic = true;
        add(std::move(slot));
        add(make_item("saveload.back", "BACK", JcFrontendAction::back, JcFrontendProvenance::native,
                      "native row; back to Main"));
        break;
    }
    case JcFrontendPageId::missions: {
        JcFrontendItem mission = make_item(
            "missions.mission", "MISSION", JcFrontendAction::play_mission,
            JcFrontendProvenance::native, "native row expanded from the registered mission list");
        mission.dynamic = true;
        add(std::move(mission));
        add(make_item("missions.back", "BACK", JcFrontendAction::back, JcFrontendProvenance::native,
                      "native row; back to Main"));
        break;
    }
    case JcFrontendPageId::general:
    case JcFrontendPageId::hud:
    case JcFrontendPageId::video:
    case JcFrontendPageId::audio: {
        for (int i = 0; i < static_cast<int>(page.authored_items.size()); ++i) {
            const JcFrontendItem &row = page.authored_items[static_cast<std::size_t>(i)];
            if (row.action == JcFrontendAction::none && row.command.empty()) {
                continue; // the reference skips rows with no setting and no command
            }
            JcFrontendItem item = make_item(page.name + ".row" + std::to_string(i), row.label,
                                            row.action, JcFrontendProvenance::authored,
                                            "authored settings row " + std::to_string(i) +
                                                " command '" + row.command + "'");
            item.authored_index = i;
            item.text_key = row.text_key;
            item.command = row.command;
            item.focus = row.focus;
            item.setting_id = row.setting_id;
            item.value_x = row.value_x;
            item.value_width = row.value_width;
            item.value_step = row.value_step;
            add(std::move(item));
        }
        add(make_item(page.name + ".back", "BACK", JcFrontendAction::back,
                      JcFrontendProvenance::native, "native row; back to Options"));
        break;
    }
    case JcFrontendPageId::controls: {
        // No authored key rows exist in frontend_pc.bl (the controls page is a
        // dynamic grid). These are the port's read-only bindings, labelled
        // native exactly like the reference front end.
        static const char *const kBindings[] = {
            "MOVE  W A S D",       "LOOK  MOUSE / RIGHT STICK",
            "JUMP  SPACE",         "RUN  SHIFT",
            "CROUCH  CTRL",        "FIRE  LEFT MOUSE",
            "AIM  RIGHT MOUSE",    "PARACHUTE  E",
            "MOUNT / DISMOUNT  G", "INTERACT  F",
            "PAUSE  ESC",          "ACCEPT / BACK  ENTER / ESC",
        };
        for (int i = 0; i < static_cast<int>(std::size(kBindings)); ++i) {
            add(make_item("controls.bind" + std::to_string(i), kBindings[i], JcFrontendAction::none,
                          JcFrontendProvenance::native,
                          "native read-only binding row (no authored key rows)"));
        }
        add(make_item("controls.back", "BACK", JcFrontendAction::back, JcFrontendProvenance::native,
                      "native row; back to Options"));
        break;
    }
    case JcFrontendPageId::count:
        break;
    }
}

JcFrontendPagePlan build_page(PageBuilder &builder, const PageSource &source) {
    JcFrontendPagePlan page;
    page.id = source.id;
    page.name = source.name;
    page.shipped_page = source.shipped_page;
    page.back_target = source.back_target;
    const JcFrontendLayout &layout = builder.layout;

    // --- anchor -----------------------------------------------------------------
    // A page with no shipped object name (Missions) has no authored anchor: the
    // empty name must not match an unnamed container record.
    const bool has_shipped_page = !page.shipped_page.empty();
    if (JcFrontendMenuWindow const *menu =
            has_shipped_page ? layout.find_menu(page.shipped_page) : nullptr;
        menu != nullptr) {
        page.menu_index = static_cast<int>(menu - layout.menus.data());
        page.anchor_class = "CGuiMenuWindow";
        page.shipped_layout = true;
        page.x = menu->x;
        page.y = menu->y;
        page.step_x = menu->spacing_x;
        page.step_y = menu->spacing_y;
        page.scale_x = menu->scale_x;
        page.scale_y = menu->scale_y;
        page.font = menu->font;
        page.arrow = menu->arrow;
        page.selected_color = menu->selected_color;
        page.unselected_color = menu->unselected_color;
        page.anchor_provenance = JcFrontendProvenance::authored;
        page.metrics_provenance = JcFrontendProvenance::authored;
        page.anchor_evidence = "frontend_pc.bl CGuiMenuWindow '" + menu->page + "' x/y/step/scale";
        page.authored_items = authored_rows(builder, *menu, page.name);
    } else if (const JcFrontendListWindow *list =
                   has_shipped_page ? layout.find_list(page.shipped_page) : nullptr;
               list != nullptr) {
        page.list_index = static_cast<int>(list - layout.lists.data());
        page.anchor_class = list->class_name;
        page.shipped_layout = true;
        page.x = list->x;
        page.y = list->y;
        page.step_x = list->spacing_x;
        page.step_y = list->spacing_y;
        page.scale_x = list->scale_x;
        page.scale_y = list->scale_y;
        page.font = list->font;
        page.arrow = list->arrow;
        page.selected_color = list->selected_color;
        page.unselected_color = list->unselected_color;
        page.anchor_provenance = JcFrontendProvenance::authored;
        page.metrics_provenance = JcFrontendProvenance::authored;
        page.anchor_evidence = "frontend_pc.bl CGuiLoadSave '" + list->page + "' x/y/step/scale";
    } else if (const JcFrontendPageObject *object =
                   has_shipped_page ? layout.find_page(page.shipped_page) : nullptr;
               object != nullptr) {
        page.anchor_class = object->class_name;
        page.shipped_layout = true;
        page.x = object->x;
        page.y = object->y;
        page.step_x = kDefaultStepX;
        page.step_y = page.id == JcFrontendPageId::controls ? 0.0371f : kDefaultStepY;
        page.scale_x = kDefaultScale;
        page.scale_y = kDefaultScale;
        page.anchor_provenance = JcFrontendProvenance::authored;
        page.metrics_provenance = JcFrontendProvenance::native;
        page.anchor_evidence = "frontend_pc.bl " + object->class_name + " '" + object->name +
                               "' x/y (no authored row list: step/scale native)";
    } else {
        page.x = kDefaultListX;
        page.y = kDefaultListY;
        page.step_x = kDefaultStepX;
        page.step_y = kDefaultStepY;
        page.scale_x = kDefaultScale;
        page.scale_y = kDefaultScale;
        page.anchor_provenance = JcFrontendProvenance::native;
        page.metrics_provenance = JcFrontendProvenance::native;
        page.anchor_evidence = "native composition: no authored page; list metrics reuse "
                               "the shipped menu grid";
    }

    // --- title + hint -----------------------------------------------------------
    if (has_shipped_page && std::string_view(source.title_object).size() != 0) {
        if (const JcFrontendTextObject *title =
                layout.find_text(page.shipped_page, source.title_object);
            title != nullptr) {
            page.title_object = title->text_key;
            page.title_key = title->format;
            page.title = builder.resolve(title->format);
            page.title_font = title->font;
            page.title_x = title->x;
            page.title_y = title->y;
        }
    }
    if (page.title.empty()) {
        page.title = source.native_title;
        if (page.title_x == 0.0f && page.title_y == 0.0f) {
            page.title_x = page.x;
            page.title_y = std::max(0.0f, page.y - 0.055f);
        }
    }
    if (const JcFrontendTextObject *hint =
            has_shipped_page ? layout.find_hint(page.shipped_page) : nullptr;
        hint != nullptr) {
        page.hint_object = hint->text_key;
        page.hint_key = hint->format;
        page.hint = builder.resolve(hint->format);
        page.hint_font = hint->font;
        page.hint_x = hint->x;
        page.hint_y = hint->y;
    }

    // --- rows -------------------------------------------------------------------
    build_logical_rows(page);
    page.dynamic_items =
        page.id == JcFrontendPageId::saveload || page.id == JcFrontendPageId::missions;
    return page;
}

} // namespace

// --- plan ----------------------------------------------------------------------

JcFrontendPlan jc_build_frontend_plan(const JcFrontendLayout *layout,
                                      const JcFrontendStringTable *strings) {
    JcFrontendPlan plan;
    if (layout != nullptr) {
        plan.layout = *layout;
        plan.layout_present = true;
    }
    if (strings != nullptr) {
        plan.strings = *strings;
        plan.strings_present = true;
    }
    // Radio option rows are resolved through the same table as every other key.
    {
        std::set<std::string> missing;
        for (JcFrontendRadioGroup &radio : plan.layout.radios) {
            radio.option_labels.clear();
            for (const std::string &option : radio.options) {
                const std::string key = trim(option);
                if (!key.empty() && plan.strings.row(key) == nullptr) {
                    missing.insert(key);
                }
                radio.option_labels.push_back(jc_frontend_resolve_string(plan.strings, key));
            }
        }
        plan.missing_strings.assign(missing.begin(), missing.end());
    }

    PageBuilder builder{plan.layout, plan.strings, {}};
    plan.pages.reserve(static_cast<std::size_t>(JcFrontendPageId::count));
    for (const PageSource &source : kPageSources) {
        plan.pages.push_back(build_page(builder, source));
    }
    {
        std::set<std::string> merged(plan.missing_strings.begin(), plan.missing_strings.end());
        merged.insert(builder.missing.begin(), builder.missing.end());
        plan.missing_strings.assign(merged.begin(), merged.end());
    }
    plan.hash = jc_frontend_plan_hash(plan);
    return plan;
}

// --- census ---------------------------------------------------------------------

JcFrontendCensus jc_frontend_census(const JcFrontendPlan &plan) noexcept {
    JcFrontendCensus census;
    census.objects = plan.layout.objects.size();
    census.menus = plan.layout.menus.size();
    census.texts = plan.layout.texts.size();
    census.lists = plan.layout.lists.size();
    census.radios = plan.layout.radios.size();
    census.spinners = plan.layout.spinners.size();
    census.page_objects = plan.layout.pages.size();
    census.strings_missing = plan.missing_strings.size();
    for (const JcFrontendPagePlan &page : plan.pages) {
        if (page.shipped_layout) {
            ++census.pages_with_shipped_layout;
        }
        census.logical_items += page.items.size();
        census.authored_items += page.authored_items.size();
        for (const JcFrontendItem &item : page.authored_items) {
            if (item.action != JcFrontendAction::none) {
                ++census.commands_mapped;
            } else if (!item.command.empty()) {
                ++census.commands_unmapped;
            }
        }
    }
    // Resolved references: every non-empty key the plan presents and the table
    // knows. (Keys are counted per reference, not per unique string.)
    const auto count = [&plan, &census](std::string_view raw) {
        const std::string key = trim(raw);
        if (key.empty()) {
            return;
        }
        if (plan.strings.row(key) != nullptr) {
            ++census.strings_resolved;
        }
    };
    for (const JcFrontendPagePlan &page : plan.pages) {
        count(page.title_key);
        count(page.hint_key);
        for (const JcFrontendItem &item : page.items) {
            count(item.text_key);
        }
        for (const JcFrontendItem &item : page.authored_items) {
            count(item.text_key);
        }
    }
    for (const JcFrontendRadioGroup &radio : plan.layout.radios) {
        for (const std::string &option : radio.options) {
            count(option);
        }
    }
    for (const JcFrontendTextObject &text : plan.layout.texts) {
        count(text.format);
    }
    return census;
}

// --- hash -----------------------------------------------------------------------

std::uint64_t jc_frontend_plan_hash(const JcFrontendPlan &plan) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_byte(hash, plan.layout_present ? 1 : 0);
    mix_byte(hash, plan.strings_present ? 1 : 0);

    // GUI objects: class, name, every hashed property.
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.objects.size()));
    for (const JcFrontendObject &object : plan.layout.objects) {
        mix_string(hash, object.class_name);
        mix_string(hash, object.name);
        mix_u32(hash, static_cast<std::uint32_t>(object.hashed.size()));
        for (const auto &[id, property] : object.hashed) {
            mix_u32(hash, id);
            mix_u32(hash, static_cast<std::uint32_t>(property.kind));
            mix_u32(hash, static_cast<std::uint32_t>(property.integer));
            mix_f32(hash, property.number);
            mix_string(hash, property.text);
            for (const float value : property.values) {
                mix_f32(hash, value);
            }
        }
    }

    // Typed records.
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.menus.size()));
    for (const JcFrontendMenuWindow &menu : plan.layout.menus) {
        mix_string(hash, menu.object_name);
        mix_string(hash, menu.page);
        mix_string(hash, menu.font);
        mix_string(hash, menu.arrow);
        mix_f32(hash, menu.x);
        mix_f32(hash, menu.y);
        mix_f32(hash, menu.spacing_x);
        mix_f32(hash, menu.spacing_y);
        mix_f32(hash, menu.scale_x);
        mix_f32(hash, menu.scale_y);
        mix_f32(hash, menu.item_step);
        mix_u32(hash, static_cast<std::uint32_t>(menu.items.size()));
        for (std::size_t i = 0; i < menu.items.size(); ++i) {
            mix_string(hash, menu.items[i]);
            mix_string(hash, i < menu.raw_items.size() ? menu.raw_items[i] : std::string());
            mix_byte(hash, i < menu.item_restart.size() && menu.item_restart[i] ? 1 : 0);
        }
        for (const std::string &command : menu.commands) {
            mix_string(hash, command);
        }
        for (const std::string &focus : menu.focus) {
            mix_string(hash, focus);
        }
        mix_string(hash, menu.up_input);
        mix_string(hash, menu.down_input);
        for (const float value : menu.selected_color) {
            mix_f32(hash, value);
        }
        for (const float value : menu.unselected_color) {
            mix_f32(hash, value);
        }
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.texts.size()));
    for (const JcFrontendTextObject &text : plan.layout.texts) {
        mix_string(hash, text.object_name);
        mix_string(hash, text.page);
        mix_string(hash, text.text_key);
        mix_string(hash, text.format);
        mix_string(hash, text.font);
        mix_string(hash, text.visible_state);
        mix_string(hash, text.alternate_state);
        mix_f32(hash, text.x);
        mix_f32(hash, text.y);
        mix_f32(hash, text.scale_x);
        mix_f32(hash, text.scale_y);
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.lists.size()));
    for (const JcFrontendListWindow &list : plan.layout.lists) {
        mix_string(hash, list.object_name);
        mix_string(hash, list.class_name);
        mix_string(hash, list.page);
        mix_string(hash, list.font);
        mix_string(hash, list.arrow);
        mix_f32(hash, list.x);
        mix_f32(hash, list.y);
        mix_f32(hash, list.spacing_x);
        mix_f32(hash, list.spacing_y);
        mix_f32(hash, list.scale_x);
        mix_f32(hash, list.scale_y);
        mix_f32(hash, list.item_step);
        mix_string(hash, list.up_input);
        mix_string(hash, list.down_input);
        for (const float value : list.selected_color) {
            mix_f32(hash, value);
        }
        for (const float value : list.unselected_color) {
            mix_f32(hash, value);
        }
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.radios.size()));
    for (const JcFrontendRadioGroup &radio : plan.layout.radios) {
        mix_string(hash, radio.object_name);
        mix_string(hash, radio.page);
        mix_string(hash, radio.focus_state);
        mix_string(hash, radio.label_key);
        mix_string(hash, radio.font);
        mix_u32(hash, static_cast<std::uint32_t>(radio.options.size()));
        for (std::size_t i = 0; i < radio.options.size(); ++i) {
            mix_string(hash, radio.options[i]);
            mix_string(hash,
                       i < radio.option_labels.size() ? radio.option_labels[i] : std::string());
        }
        mix_u32(hash, static_cast<std::uint32_t>(radio.option_id));
        mix_u32(hash, static_cast<std::uint32_t>(radio.order));
        mix_f32(hash, radio.x);
        mix_f32(hash, radio.y);
        mix_f32(hash, radio.scale_x);
        mix_f32(hash, radio.scale_y);
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.spinners.size()));
    for (const JcFrontendSpinner &spinner : plan.layout.spinners) {
        mix_string(hash, spinner.object_name);
        mix_string(hash, spinner.page);
        mix_string(hash, spinner.focus_state);
        mix_string(hash, spinner.label_key);
        mix_string(hash, spinner.font);
        mix_u32(hash, static_cast<std::uint32_t>(spinner.value));
        mix_f32(hash, spinner.x);
        mix_f32(hash, spinner.y);
        mix_f32(hash, spinner.step);
        mix_f32(hash, spinner.width);
        mix_f32(hash, spinner.height);
        mix_string(hash, spinner.background);
        mix_string(hash, spinner.hover);
        mix_string(hash, spinner.fill);
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.layout.pages.size()));
    for (const JcFrontendPageObject &page : plan.layout.pages) {
        mix_string(hash, page.name);
        mix_string(hash, page.class_name);
        mix_string(hash, page.state);
        mix_string(hash, page.background);
        for (const std::string &link : page.links) {
            mix_string(hash, link);
        }
        for (const std::string &link : page.alternate_links) {
            mix_string(hash, link);
        }
        mix_f32(hash, page.x);
        mix_f32(hash, page.y);
    }

    // Page plans.
    mix_u32(hash, static_cast<std::uint32_t>(plan.pages.size()));
    for (const JcFrontendPagePlan &page : plan.pages) {
        mix_u32(hash, static_cast<std::uint32_t>(page.id));
        mix_string(hash, page.name);
        mix_string(hash, page.shipped_page);
        mix_string(hash, page.anchor_class);
        mix_byte(hash, page.shipped_layout ? 1 : 0);
        mix_byte(hash, page.dynamic_items ? 1 : 0);
        mix_string(hash, page.title_object);
        mix_string(hash, page.title_key);
        mix_string(hash, page.title);
        mix_string(hash, page.hint_object);
        mix_string(hash, page.hint_key);
        mix_string(hash, page.hint);
        mix_u32(hash, static_cast<std::uint32_t>(page.menu_index));
        mix_u32(hash, static_cast<std::uint32_t>(page.list_index));
        mix_f32(hash, page.x);
        mix_f32(hash, page.y);
        mix_f32(hash, page.step_x);
        mix_f32(hash, page.step_y);
        mix_f32(hash, page.scale_x);
        mix_f32(hash, page.scale_y);
        mix_f32(hash, page.title_x);
        mix_f32(hash, page.title_y);
        mix_f32(hash, page.hint_x);
        mix_f32(hash, page.hint_y);
        mix_string(hash, page.font);
        mix_string(hash, page.title_font);
        mix_string(hash, page.hint_font);
        mix_string(hash, page.arrow);
        for (const float value : page.selected_color) {
            mix_f32(hash, value);
        }
        for (const float value : page.unselected_color) {
            mix_f32(hash, value);
        }
        mix_u32(hash, static_cast<std::uint32_t>(page.anchor_provenance));
        mix_u32(hash, static_cast<std::uint32_t>(page.metrics_provenance));
        mix_string(hash, page.anchor_evidence);
        mix_u32(hash, static_cast<std::uint32_t>(page.back_target));
        for (const std::vector<JcFrontendItem> *rows : {&page.items, &page.authored_items}) {
            mix_u32(hash, static_cast<std::uint32_t>(rows->size()));
            for (const JcFrontendItem &item : *rows) {
                mix_string(hash, item.id);
                mix_string(hash, item.label);
                mix_string(hash, item.text_key);
                mix_string(hash, item.command);
                mix_string(hash, item.focus);
                mix_u32(hash, static_cast<std::uint32_t>(item.action));
                mix_u32(hash, static_cast<std::uint32_t>(item.alternate_action));
                mix_u32(hash, static_cast<std::uint32_t>(item.target));
                mix_u32(hash, static_cast<std::uint32_t>(item.provenance));
                mix_string(hash, item.evidence);
                mix_u32(hash, static_cast<std::uint32_t>(item.authored_index));
                mix_u32(hash, static_cast<std::uint32_t>(item.setting_id));
                mix_f32(hash, item.value_x);
                mix_f32(hash, item.value_width);
                mix_f32(hash, item.value_step);
                mix_byte(hash, item.dynamic ? 1 : 0);
            }
        }
    }

    // W11.5 result screen (native composition).
    mix_string(hash, plan.result.banner_complete);
    mix_string(hash, plan.result.banner_failed);
    mix_string(hash, plan.result.action_retry);
    mix_string(hash, plan.result.action_next);
    mix_string(hash, plan.result.action_continue);
    mix_u32(hash, static_cast<std::uint32_t>(plan.result.provenance));

    // Strings: source identity, languages and the missing-key census.
    mix_string(hash, plan.strings.source_name);
    mix_u32(hash, static_cast<std::uint32_t>(plan.strings.languages.size()));
    for (const std::string &language : plan.strings.languages) {
        mix_string(hash, language);
    }
    mix_u32(hash, static_cast<std::uint32_t>(plan.missing_strings.size()));
    for (const std::string &missing : plan.missing_strings) {
        mix_string(hash, missing);
    }
    return hash;
}

// --- viewport math --------------------------------------------------------------

JcFrontendRect jc_frontend_viewport_rect(int width, int height) noexcept {
    JcFrontendRect rect;
    if (width <= 0 || height <= 0) {
        return rect;
    }
    // 16:9 content: width-limited on tall surfaces, height-limited on wide ones.
    if (static_cast<long long>(width) * 9 <= static_cast<long long>(height) * 16) {
        rect.width = static_cast<float>(width);
        rect.height = static_cast<float>(width) * 9.0f / 16.0f;
    } else {
        rect.height = static_cast<float>(height);
        rect.width = static_cast<float>(height) * 16.0f / 9.0f;
    }
    rect.x = (static_cast<float>(width) - rect.width) * 0.5f;
    rect.y = (static_cast<float>(height) - rect.height) * 0.5f;
    return rect;
}

JcFrontendPoint jc_frontend_point(float x, float y, int width, int height) noexcept {
    const JcFrontendRect rect = jc_frontend_viewport_rect(width, height);
    return {rect.x + x * rect.width, rect.y + y * rect.height};
}

JcFrontendPoint jc_frontend_row_point(float x, float y, float step_y, int row, int width,
                                      int height) noexcept {
    return jc_frontend_point(x, y + step_y * static_cast<float>(row), width, height);
}

JcFrontendPoint jc_frontend_value_point(float value_x, float y, float step_y, int row, int width,
                                        int height) noexcept {
    return jc_frontend_point(value_x, y + step_y * static_cast<float>(row), width, height);
}

// --- mission order ----------------------------------------------------------------

namespace {

// Compares one run of the two ids. Digit runs compare by numeric value (leading
// zeros ignored; equal values fall back to the shorter run), other runs by
// unsigned byte.
int compare_run(std::string_view a, std::string_view b) noexcept {
    const bool a_digits = !a.empty() && std::isdigit(static_cast<unsigned char>(a[0])) != 0;
    const bool b_digits = !b.empty() && std::isdigit(static_cast<unsigned char>(b[0])) != 0;
    if (a_digits && b_digits) {
        std::size_t ai = 0;
        std::size_t bi = 0;
        while (ai + 1 < a.size() && a[ai] == '0') {
            ++ai;
        }
        while (bi + 1 < b.size() && b[bi] == '0') {
            ++bi;
        }
        const std::string_view a_trimmed = a.substr(ai);
        const std::string_view b_trimmed = b.substr(bi);
        if (a_trimmed.size() != b_trimmed.size()) {
            return a_trimmed.size() < b_trimmed.size() ? -1 : 1;
        }
        const int compared = a_trimmed.compare(b_trimmed);
        if (compared != 0) {
            return compared < 0 ? -1 : 1;
        }
        if (a.size() != b.size()) {
            return a.size() < b.size() ? -1 : 1;
        }
        return 0;
    }
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }
    if (a.size() != b.size()) {
        return a.size() < b.size() ? -1 : 1;
    }
    return 0;
}

std::size_t run_length(std::string_view text, std::size_t start) noexcept {
    const bool digits = std::isdigit(static_cast<unsigned char>(text[start])) != 0;
    std::size_t end = start;
    while (end < text.size() &&
           (std::isdigit(static_cast<unsigned char>(text[end])) != 0) == digits) {
        ++end;
    }
    return end - start;
}

} // namespace

bool jc_frontend_mission_id_less(std::string_view a, std::string_view b) noexcept {
    std::size_t ai = 0;
    std::size_t bi = 0;
    while (ai < a.size() && bi < b.size()) {
        const std::size_t alen = run_length(a, ai);
        const std::size_t blen = run_length(b, bi);
        const int compared = compare_run(a.substr(ai, alen), b.substr(bi, blen));
        if (compared != 0) {
            return compared < 0;
        }
        ai += alen;
        bi += blen;
    }
    return a.size() < b.size();
}

std::string jc_frontend_next_mission(const std::vector<std::string> &mission_ids,
                                     std::string_view current) {
    if (mission_ids.empty()) {
        return {};
    }
    std::vector<std::string> ordered = mission_ids;
    std::sort(ordered.begin(), ordered.end(), [](const std::string &a, const std::string &b) {
        return jc_frontend_mission_id_less(a, b);
    });
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        if (ordered[i] == current) {
            return ordered[(i + 1) % ordered.size()];
        }
    }
    // Unknown current: the first id that sorts after it, else "".
    for (const std::string &id : ordered) {
        if (jc_frontend_mission_id_less(current, id)) {
            return id;
        }
    }
    return {};
}

// --- navigation -----------------------------------------------------------------

const char *jc_frontend_event_name(JcFrontendEvent event) noexcept {
    switch (event) {
    case JcFrontendEvent::up:
        return "up";
    case JcFrontendEvent::down:
        return "down";
    case JcFrontendEvent::left:
        return "left";
    case JcFrontendEvent::right:
        return "right";
    case JcFrontendEvent::accept:
        return "accept";
    case JcFrontendEvent::back:
        return "back";
    case JcFrontendEvent::count:
        break;
    }
    return "unknown";
}

std::optional<JcFrontendEvent> jc_frontend_event_from_name(std::string_view name) noexcept {
    const std::string value = ascii_lower(trim(name));
    for (int i = 0; i < static_cast<int>(JcFrontendEvent::count); ++i) {
        const auto event = static_cast<JcFrontendEvent>(i);
        if (value == jc_frontend_event_name(event)) {
            return event;
        }
    }
    if (value == "ok" || value == "activate" || value == "ui_accept") {
        return JcFrontendEvent::accept;
    }
    if (value == "cancel" || value == "escape" || value == "ui_cancel") {
        return JcFrontendEvent::back;
    }
    return std::nullopt;
}

int jc_frontend_row_count(const JcFrontendPagePlan &page, std::size_t dynamic_rows) noexcept {
    int count = 0;
    for (const JcFrontendItem &item : page.items) {
        if (item.dynamic) {
            count += static_cast<int>(std::max<std::size_t>(dynamic_rows, 1));
        } else {
            ++count;
        }
    }
    return count;
}

const JcFrontendItem *jc_frontend_row_item(const JcFrontendPagePlan &page, int row,
                                           std::size_t dynamic_rows) noexcept {
    if (row < 0) {
        return nullptr;
    }
    int index = 0;
    for (const JcFrontendItem &item : page.items) {
        const int span =
            item.dynamic ? static_cast<int>(std::max<std::size_t>(dynamic_rows, 1)) : 1;
        if (row < index + span) {
            return &item;
        }
        index += span;
    }
    return nullptr;
}

JcFrontendNavResult jc_frontend_navigate(const JcFrontendPlan &plan, JcFrontendNavigation &state,
                                         JcFrontendEvent event, std::size_t dynamic_rows) {
    JcFrontendNavResult result;
    result.page = state.page;
    result.selected = state.selected;
    const auto page_index = [](JcFrontendPageId page) {
        return static_cast<std::size_t>(page);
    };
    const JcFrontendPagePlan *page =
        state.page < JcFrontendPageId::count ? &plan.pages[page_index(state.page)] : nullptr;
    if (page == nullptr) {
        state = JcFrontendNavigation{};
        result.page = state.page;
        result.selected = state.selected;
        return result;
    }
    const int rows = jc_frontend_row_count(*page, dynamic_rows);
    if (rows <= 0) {
        return result;
    }
    state.selected = std::clamp(state.selected, 0, rows - 1);

    const auto enter_page = [&](JcFrontendPageId target) {
        state.page = target;
        state.selected = 0;
    };
    const auto back = [&]() {
        if (state.page == JcFrontendPageId::main) {
            state.quit = true;
            result.quit = true;
            result.action = JcFrontendAction::quit;
            return;
        }
        const JcFrontendPageId parent = page->back_target;
        int selected = 0;
        if (parent < JcFrontendPageId::count) {
            const JcFrontendPagePlan &parent_page = plan.pages[page_index(parent)];
            for (std::size_t i = 0; i < parent_page.items.size(); ++i) {
                if (parent_page.items[i].target == state.page) {
                    selected = static_cast<int>(i);
                    break;
                }
            }
        }
        state.page = parent;
        state.selected = selected;
        result.action = JcFrontendAction::back;
    };

    switch (event) {
    case JcFrontendEvent::up:
        state.selected = (state.selected - 1 + rows) % rows;
        result.handled = true;
        break;
    case JcFrontendEvent::down:
        state.selected = (state.selected + 1) % rows;
        result.handled = true;
        break;
    case JcFrontendEvent::left:
    case JcFrontendEvent::right: {
        const JcFrontendItem *item = jc_frontend_row_item(*page, state.selected, dynamic_rows);
        if (item == nullptr) {
            break;
        }
        if (item->action == JcFrontendAction::adjust_setting ||
            item->action == JcFrontendAction::toggle_hud) {
            result.action = item->action;
            result.handled = true;
        } else if (state.page == JcFrontendPageId::saveload &&
                   (item->action == JcFrontendAction::toggle_slot_mode ||
                    item->action == JcFrontendAction::save_slot ||
                    item->action == JcFrontendAction::load_slot)) {
            const int wanted = event == JcFrontendEvent::right ? 1 : 0;
            if (state.slot_mode != wanted) {
                state.slot_mode = wanted;
                result.action = JcFrontendAction::toggle_slot_mode;
            }
            result.handled = true;
        }
        break;
    }
    case JcFrontendEvent::accept: {
        const JcFrontendItem *item = jc_frontend_row_item(*page, state.selected, dynamic_rows);
        if (item == nullptr) {
            break;
        }
        JcFrontendAction action = item->action;
        if (state.page == JcFrontendPageId::saveload && action == JcFrontendAction::save_slot &&
            state.slot_mode == 1) {
            action = JcFrontendAction::load_slot;
        }
        result.action = action;
        result.handled = true;
        if (action == JcFrontendAction::back) {
            back();
        } else if (action == JcFrontendAction::quit) {
            state.quit = true;
            result.quit = true;
        } else if (item->target < JcFrontendPageId::count) {
            enter_page(item->target);
        }
        break;
    }
    case JcFrontendEvent::back:
        back();
        result.handled = true;
        break;
    case JcFrontendEvent::count:
        break;
    }
    result.page = state.page;
    result.selected = state.selected;
    result.quit = state.quit;
    return result;
}

} // namespace just_godot
