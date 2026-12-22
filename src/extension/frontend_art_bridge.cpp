#include "extension/frontend_art_bridge.hpp"

#include "assets/texture_decoder.hpp"
#include "extension/game_content.hpp"
#include "extension/hud_art_bridge.hpp"
#include "extension/texture_bridge.hpp"

#include <godot_cpp/classes/font_file.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace godot {

namespace {

using just_godot::ArchiveReader;
using just_godot::JcFrontendAction;
using just_godot::JcFrontendCensus;
using just_godot::JcFrontendItem;
using just_godot::JcFrontendLayout;
using just_godot::JcFrontendNavigation;
using just_godot::JcFrontendNavResult;
using just_godot::JcFrontendPageId;
using just_godot::JcFrontendPagePlan;
using just_godot::JcFrontendPlan;
using just_godot::JcFrontendStringTable;
using just_godot::SarcEntry;
using just_godot::SarcMatch;

String to_godot_string(std::string_view text) {
    return String(std::string(text).c_str());
}

std::string basename_lower(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    std::string lowered(base);
    for (char &character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return lowered;
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

std::optional<std::pair<std::uint32_t, std::uint32_t>>
dds_dimensions(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 128 || bytes[0] != 'D' || bytes[1] != 'D' || bytes[2] != 'S' ||
        bytes[3] != ' ') {
        return std::nullopt;
    }
    const auto read_u32 = [&bytes](std::size_t offset) {
        return static_cast<std::uint32_t>(bytes[offset]) |
               (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
               (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
               (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
    };
    const std::uint32_t height = read_u32(12);
    const std::uint32_t width = read_u32(16);
    if (width == 0 || height == 0) {
        return std::nullopt;
    }
    return std::make_pair(width, height);
}

// One opened installation indexed by lowercase SARC basename (the content
// resolver's first-match rule in one pass over the entry tables). A multimap
// keeps every shipped copy of a name, in archive order: the front-end art copy
// selection needs all of them (largest decoded area wins).
struct AssetIndex {
    std::shared_ptr<ArchiveReader> reader;
    std::multimap<std::string, SarcMatch> entries;
    bool ready = false;
};

AssetIndex build_asset_index(just_godot::JCGameContent *content) {
    AssetIndex index;
    if (content == nullptr) {
        return index;
    }
    index.reader = content->archive_reader();
    if (index.reader == nullptr) {
        return index;
    }
    for (const just_godot::PcTabRecord &record : index.reader->table().records()) {
        const just_godot::JCResult<std::vector<SarcEntry>> sarc = index.reader->list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const SarcEntry &entry : sarc.value()) {
            SarcMatch match;
            match.record = record;
            match.name = entry.name;
            match.offset = entry.offset;
            match.size = entry.size;
            index.entries.emplace(basename_lower(entry.name), std::move(match));
        }
    }
    index.ready = true;
    return index;
}

std::optional<std::vector<std::uint8_t>> read_entry(const AssetIndex &index,
                                                    std::string_view name) {
    if (!index.ready) {
        return std::nullopt;
    }
    const auto found = index.entries.find(basename_lower(name));
    if (found == index.entries.end()) {
        return std::nullopt;
    }
    just_godot::JCResult<std::vector<std::uint8_t>> bytes =
        index.reader->read_entry_bounded(found->second.record, found->second.name);
    if (!bytes || bytes.value().empty()) {
        return std::nullopt;
    }
    return std::move(bytes).value();
}

// Every shipped copy of one name, in archive order, read fully. The front end
// has few copies per art name; copy selection needs the decoded headers.
std::vector<std::pair<SarcMatch, std::vector<std::uint8_t>>>
read_all_copies(const AssetIndex &index, std::string_view name) {
    std::vector<std::pair<SarcMatch, std::vector<std::uint8_t>>> copies;
    if (!index.ready) {
        return copies;
    }
    const std::string base = basename_lower(name);
    for (const auto &[entry_base, match] : index.entries) {
        if (entry_base != base) {
            continue;
        }
        just_godot::JCResult<std::vector<std::uint8_t>> bytes =
            index.reader->read_entry_bounded(match.record, match.name);
        if (!bytes || bytes.value().empty()) {
            continue;
        }
        copies.emplace_back(match, std::move(bytes).value());
    }
    return copies;
}

struct ChosenCopy {
    SarcMatch match;
    std::vector<std::uint8_t> bytes;
    bool present = false;
};

// The reference copy-selection rule: the largest decoded pixel area wins; ties
// keep archive order. A non-DDS copy falls back to its payload size as the
// comparison key (it cannot be decoded as an image anyway).
ChosenCopy choose_largest(const AssetIndex &index, std::string_view name) {
    ChosenCopy chosen;
    std::uint64_t best_area = 0;
    for (auto &[match, bytes] : read_all_copies(index, name)) {
        const auto dimensions = dds_dimensions(bytes);
        const std::uint64_t area =
            dimensions.has_value()
                ? static_cast<std::uint64_t>(dimensions->first) * dimensions->second
                : static_cast<std::uint64_t>(bytes.size());
        if (!chosen.present || area > best_area) {
            chosen.match = match;
            chosen.bytes = std::move(bytes);
            best_area = area;
            chosen.present = true;
        }
    }
    return chosen;
}

PackedByteArray packed_of(const std::vector<std::uint8_t> &bytes) {
    PackedByteArray array;
    if (bytes.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(bytes.size()));
    std::memcpy(array.ptrw(), bytes.data(), bytes.size());
    return array;
}

// --- plan report conversion ----------------------------------------------------

Dictionary color_dictionary(const std::array<float, 4> &rgba) {
    Dictionary row;
    row["r"] = rgba[0];
    row["g"] = rgba[1];
    row["b"] = rgba[2];
    row["a"] = rgba[3];
    return row;
}

Dictionary item_dictionary(const JcFrontendItem &item, const JcFrontendPlan &plan) {
    Dictionary row;
    row["id"] = to_godot_string(item.id);
    row["label"] = to_godot_string(item.label);
    row["text_key"] = to_godot_string(item.text_key);
    row["command"] = to_godot_string(item.command);
    row["focus"] = to_godot_string(item.focus);
    row["action"] = just_godot::jc_frontend_action_name(item.action);
    row["alternate_action"] = just_godot::jc_frontend_action_name(item.alternate_action);
    row["target"] = item.target < JcFrontendPageId::count
                        ? to_godot_string(just_godot::jc_frontend_page_name(item.target))
                        : String();
    row["provenance"] = just_godot::jc_frontend_provenance_name(item.provenance);
    row["evidence"] = to_godot_string(item.evidence);
    row["authored_index"] = static_cast<int64_t>(item.authored_index);
    row["setting_id"] = static_cast<int64_t>(item.setting_id);
    row["value_x"] = item.value_x;
    row["value_width"] = item.value_width;
    row["value_step"] = item.value_step;
    row["dynamic"] = item.dynamic;
    // The authored option column of a paired setting row (resolved English).
    Array options;
    for (const auto &radio : plan.layout.radios) {
        if (radio.option_id != item.setting_id || radio.label_key != item.text_key) {
            continue;
        }
        for (const std::string &label : radio.option_labels) {
            options.push_back(to_godot_string(label));
        }
        break;
    }
    row["options"] = options;
    return row;
}

Dictionary page_dictionary(const JcFrontendPagePlan &page, const JcFrontendPlan &plan) {
    Dictionary row;
    row["id"] = static_cast<int64_t>(page.id);
    row["page"] = to_godot_string(page.name);
    row["shipped_page"] = to_godot_string(page.shipped_page);
    row["anchor_class"] = to_godot_string(page.anchor_class);
    row["shipped_layout"] = page.shipped_layout;
    row["dynamic_items"] = page.dynamic_items;
    row["title_object"] = to_godot_string(page.title_object);
    row["title_key"] = to_godot_string(page.title_key);
    row["title"] = to_godot_string(page.title);
    row["hint_object"] = to_godot_string(page.hint_object);
    row["hint_key"] = to_godot_string(page.hint_key);
    row["hint"] = to_godot_string(page.hint);
    row["menu_index"] = static_cast<int64_t>(page.menu_index);
    row["list_index"] = static_cast<int64_t>(page.list_index);
    row["x"] = page.x;
    row["y"] = page.y;
    row["step_x"] = page.step_x;
    row["step_y"] = page.step_y;
    row["scale_x"] = page.scale_x;
    row["scale_y"] = page.scale_y;
    row["title_x"] = page.title_x;
    row["title_y"] = page.title_y;
    row["hint_x"] = page.hint_x;
    row["hint_y"] = page.hint_y;
    row["font"] = to_godot_string(page.font);
    row["title_font"] = to_godot_string(page.title_font);
    row["hint_font"] = to_godot_string(page.hint_font);
    row["arrow"] = to_godot_string(page.arrow);
    row["selected_color"] = color_dictionary(page.selected_color);
    row["unselected_color"] = color_dictionary(page.unselected_color);
    row["anchor_provenance"] = just_godot::jc_frontend_provenance_name(page.anchor_provenance);
    row["metrics_provenance"] = just_godot::jc_frontend_provenance_name(page.metrics_provenance);
    row["anchor_evidence"] = to_godot_string(page.anchor_evidence);
    row["back_target"] = to_godot_string(just_godot::jc_frontend_page_name(page.back_target));
    Array items;
    for (const JcFrontendItem &item : page.items) {
        items.push_back(item_dictionary(item, plan));
    }
    row["items"] = items;
    Array authored;
    for (const JcFrontendItem &item : page.authored_items) {
        authored.push_back(item_dictionary(item, plan));
    }
    row["authored_items"] = authored;
    return row;
}

Dictionary census_dictionary(const JcFrontendCensus &census) {
    Dictionary row;
    row["objects"] = static_cast<int64_t>(census.objects);
    row["menus"] = static_cast<int64_t>(census.menus);
    row["texts"] = static_cast<int64_t>(census.texts);
    row["lists"] = static_cast<int64_t>(census.lists);
    row["radios"] = static_cast<int64_t>(census.radios);
    row["spinners"] = static_cast<int64_t>(census.spinners);
    row["page_objects"] = static_cast<int64_t>(census.page_objects);
    row["pages_with_shipped_layout"] = static_cast<int64_t>(census.pages_with_shipped_layout);
    row["logical_items"] = static_cast<int64_t>(census.logical_items);
    row["authored_items"] = static_cast<int64_t>(census.authored_items);
    row["commands_mapped"] = static_cast<int64_t>(census.commands_mapped);
    row["commands_unmapped"] = static_cast<int64_t>(census.commands_unmapped);
    row["strings_resolved"] = static_cast<int64_t>(census.strings_resolved);
    row["strings_missing"] = static_cast<int64_t>(census.strings_missing);
    return row;
}

// The plan over the opened content (or the pure fallback without content).
JcFrontendPlan load_frontend_plan(just_godot::JCGameContent *content,
                                  JcFrontendLayout *layout_out = nullptr,
                                  bool *layout_present = nullptr, bool *strings_present = nullptr) {
    JcFrontendLayout layout;
    JcFrontendStringTable strings;
    bool layout_present_local = false;
    bool strings_present_local = false;
    if (content != nullptr) {
        const AssetIndex index = build_asset_index(content);
        if (std::optional<std::vector<std::uint8_t>> bytes = read_entry(index, "frontend_pc.bl");
            bytes.has_value()) {
            just_godot::JCResult<JcFrontendLayout> parsed = just_godot::jc_parse_frontend_layout(
                std::span<const std::uint8_t>(bytes->data(), bytes->size()), "frontend_pc.bl");
            if (parsed) {
                layout = std::move(parsed).value();
                layout_present_local = true;
            }
        }
        if (std::optional<std::vector<std::uint8_t>> bytes = read_entry(index, "frontend.csv");
            bytes.has_value()) {
            strings = just_godot::jc_parse_frontend_strings(
                std::span<const std::uint8_t>(bytes->data(), bytes->size()), "frontend.csv");
            strings_present_local = true;
        }
    }
    if (layout_out != nullptr) {
        *layout_out = layout;
    }
    if (layout_present != nullptr) {
        *layout_present = layout_present_local;
    }
    if (strings_present != nullptr) {
        *strings_present = strings_present_local;
    }
    return just_godot::jc_build_frontend_plan(layout_present_local ? &layout : nullptr,
                                              strings_present_local ? &strings : nullptr);
}

} // namespace

// --- reports -------------------------------------------------------------------

Dictionary jc_frontend_plan_report(just_godot::JCGameContent *content) {
    JcFrontendLayout layout;
    bool layout_present = false;
    bool strings_present = false;
    const JcFrontendPlan plan =
        load_frontend_plan(content, &layout, &layout_present, &strings_present);

    Dictionary report;
    report["hash"] = static_cast<int64_t>(plan.hash);
    report["content"] = content != nullptr;
    report["layout_present"] = layout_present;
    report["strings_present"] = strings_present;
    report["page_count"] = static_cast<int64_t>(plan.pages.size());
    Array pages;
    for (const JcFrontendPagePlan &page : plan.pages) {
        pages.push_back(page_dictionary(page, plan));
    }
    report["pages"] = pages;
    report["census"] = census_dictionary(just_godot::jc_frontend_census(plan));
    Dictionary class_counts;
    for (const auto &[name, count_value] : plan.layout.class_counts) {
        class_counts[to_godot_string(name)] = static_cast<int64_t>(count_value);
    }
    report["class_counts"] = class_counts;
    Dictionary counts;
    counts["objects"] = static_cast<int64_t>(plan.layout.objects.size());
    counts["menus"] = static_cast<int64_t>(plan.layout.menus.size());
    counts["texts"] = static_cast<int64_t>(plan.layout.texts.size());
    counts["lists"] = static_cast<int64_t>(plan.layout.lists.size());
    counts["radios"] = static_cast<int64_t>(plan.layout.radios.size());
    counts["spinners"] = static_cast<int64_t>(plan.layout.spinners.size());
    counts["page_objects"] = static_cast<int64_t>(plan.layout.pages.size());
    report["counts"] = counts;
    Array missing;
    for (const std::string &key : plan.missing_strings) {
        missing.push_back(to_godot_string(key));
    }
    report["missing_strings"] = missing;
    Dictionary result;
    result["banner_complete"] = to_godot_string(plan.result.banner_complete);
    result["banner_failed"] = to_godot_string(plan.result.banner_failed);
    result["action_retry"] = to_godot_string(plan.result.action_retry);
    result["action_next"] = to_godot_string(plan.result.action_next);
    result["action_continue"] = to_godot_string(plan.result.action_continue);
    result["provenance"] = just_godot::jc_frontend_provenance_name(plan.result.provenance);
    report["result"] = result;
    report["error"] = Dictionary();
    return report;
}

Dictionary jc_frontend_art_report(just_godot::JCGameContent *content) {
    Dictionary report;
    report["disposition"] = String("skipped");
    report["content"] = content != nullptr;
    report["hash"] = static_cast<int64_t>(0);
    report["texture_count"] = static_cast<int64_t>(0);
    report["textures"] = Dictionary();
    report["font_count"] = static_cast<int64_t>(0);
    report["fonts"] = Dictionary();
    report["images"] = Dictionary();
    report["font_metrics"] = Dictionary();
    report["missing"] = Array();
    report["note"] = String();
    report["error"] = Dictionary();
    if (content == nullptr) {
        return report;
    }
    const AssetIndex index = build_asset_index(content);
    if (!index.ready) {
        report["disposition"] = String("error");
        Dictionary error;
        error["reason"] = String("frontend art: no archive reader");
        report["error"] = error;
        return report;
    }

    const char *const kImageNames[] = {
        "frontend_bg_logo.dds",  "frontend_arrow.dds",    "frontend_beta_arrow.dds",
        "frontend_sel_bg_1.dds", "frontend_sel_bg_2.dds", "frontend_intro.dds",
    };
    Dictionary textures;
    Dictionary images;
    Array missing;
    std::string note;
    int texture_count = 0;
    for (const char *name : kImageNames) {
        const ChosenCopy chosen = choose_largest(index, name);
        Dictionary row;
        row["present"] = false;
        if (!chosen.present) {
            row["record_id"] = static_cast<int64_t>(0);
            row["entry_index"] = static_cast<int64_t>(0);
            row["payload_size"] = static_cast<int64_t>(0);
            row["width"] = static_cast<int64_t>(0);
            row["height"] = static_cast<int64_t>(0);
            row["source_fnv1a64"] = static_cast<int64_t>(0);
            row["rgba_fnv1a64"] = static_cast<int64_t>(0);
            images[to_godot_string(name)] = row;
            missing.push_back(to_godot_string(name));
            note += "missing=" + std::string(name) + ";";
            continue;
        }
        const auto dimensions = dds_dimensions(chosen.bytes);
        just_godot::JCResult<just_godot::Texture> decoded = just_godot::jc_decode_image(
            std::span<const std::uint8_t>(chosen.bytes.data(), chosen.bytes.size()),
            std::string(name));
        if (!decoded || decoded.value().levels.empty()) {
            row["present"] = false;
            images[to_godot_string(name)] = row;
            missing.push_back(to_godot_string(name));
            note += "undecodable=" + std::string(name) + ";";
            continue;
        }
        const just_godot::TextureLevel &level = decoded.value().levels[0];
        Ref<ImageTexture> texture = JCTextureBridge::texture_from_rgba8_level(
            packed_of(level.rgba), static_cast<int64_t>(level.width),
            static_cast<int64_t>(level.height));
        if (texture.is_null()) {
            row["present"] = false;
            images[to_godot_string(name)] = row;
            missing.push_back(to_godot_string(name));
            note += "texture_failed=" + std::string(name) + ";";
            continue;
        }
        textures[to_godot_string(name)] = texture;
        ++texture_count;
        row["present"] = true;
        row["record_id"] = static_cast<int64_t>(chosen.match.record.id);
        row["entry_index"] = static_cast<int64_t>(chosen.match.entry_index);
        row["payload_size"] = static_cast<int64_t>(chosen.bytes.size());
        row["width"] = static_cast<int64_t>(level.width);
        row["height"] = static_cast<int64_t>(level.height);
        row["source_fnv1a64"] = static_cast<int64_t>(fnv1a64(chosen.bytes));
        row["rgba_fnv1a64"] = static_cast<int64_t>(fnv1a64(level.rgba));
        images[to_godot_string(name)] = row;
        if (dimensions.has_value()) {
            note += std::string(name) + ":" + std::to_string(dimensions->first) + "x" +
                    std::to_string(dimensions->second) +
                    ":id=" + std::to_string(chosen.match.record.id) + ";";
        }
    }
    report["textures"] = textures;
    report["texture_count"] = static_cast<int64_t>(texture_count);
    report["images"] = images;

    // Bitmap fonts: the shipped atlas + `.abc` metrics. Atlas copy selection is
    // largest-area; `.abc` copies are byte-identical, so the first match wins.
    Dictionary fonts;
    Dictionary font_metrics;
    int font_count = 0;
    const char *const kFontFamilies[] = {"font_pda", "font_pda_small", "font_hud_medium"};
    for (const char *family : kFontFamilies) {
        const std::string atlas_name = std::string(family) + ".dds";
        const std::string metrics_name = std::string(family) + ".abc";
        const ChosenCopy atlas = choose_largest(index, atlas_name);
        const std::optional<std::vector<std::uint8_t>> metrics = read_entry(index, metrics_name);
        Dictionary metrics_row;
        metrics_row["present"] = false;
        metrics_row["glyphs"] = static_cast<int64_t>(0);
        metrics_row["metrics_fnv1a64"] = static_cast<int64_t>(0);
        metrics_row["size"] = static_cast<int64_t>(0);
        if (!atlas.present || !metrics.has_value()) {
            if (!atlas.present) {
                missing.push_back(to_godot_string(atlas_name));
            }
            if (!metrics.has_value()) {
                missing.push_back(to_godot_string(metrics_name));
            }
            font_metrics[to_godot_string(family)] = metrics_row;
            continue;
        }
        const just_godot::JCResult<just_godot::JcHudFont> parsed = just_godot::jc_parse_hud_font(
            std::span<const std::uint8_t>(metrics->data(), metrics->size()), metrics_name);
        if (!parsed) {
            font_metrics[to_godot_string(family)] = metrics_row;
            note += std::string(family) + "_abc=malformed;";
            continue;
        }
        just_godot::JCResult<just_godot::Texture> decoded = just_godot::jc_decode_image(
            std::span<const std::uint8_t>(atlas.bytes.data(), atlas.bytes.size()), atlas_name);
        if (!decoded || decoded.value().levels.empty()) {
            font_metrics[to_godot_string(family)] = metrics_row;
            continue;
        }
        const just_godot::TextureLevel &level = decoded.value().levels[0];
        Ref<ImageTexture> atlas_texture = JCTextureBridge::texture_from_rgba8_level(
            packed_of(level.rgba), static_cast<int64_t>(level.width),
            static_cast<int64_t>(level.height));
        if (atlas_texture.is_null()) {
            font_metrics[to_godot_string(family)] = metrics_row;
            continue;
        }
        const Dictionary built = JCHudArt::font_from_metrics(atlas_texture, packed_of(*metrics),
                                                             to_godot_string(metrics_name));
        const Ref<FontFile> font = built.get("font", Variant());
        if (font.is_null()) {
            font_metrics[to_godot_string(family)] = metrics_row;
            continue;
        }
        fonts[to_godot_string(family)] = font;
        ++font_count;
        metrics_row["present"] = true;
        metrics_row["glyphs"] = static_cast<int64_t>(parsed.value().declared_glyphs);
        metrics_row["metrics_fnv1a64"] = static_cast<int64_t>(parsed.value().metrics_fnv1a64);
        metrics_row["size"] = static_cast<int64_t>(parsed.value().metrics_size);
        font_metrics[to_godot_string(family)] = metrics_row;
    }
    report["fonts"] = fonts;
    report["font_count"] = static_cast<int64_t>(font_count);
    report["font_metrics"] = font_metrics;
    report["missing"] = missing;

    // The plan hash over the same content (strings + layout), so a caller can
    // tie the art report to the plan report.
    const JcFrontendPlan plan = load_frontend_plan(content);
    report["hash"] = static_cast<int64_t>(plan.hash);
    report["note"] = to_godot_string(note);
    report["disposition"] = String(texture_count > 0 || font_count > 0 ? "ok" : "error");
    if (texture_count == 0 && font_count == 0) {
        Dictionary error;
        error["reason"] = String("frontend art: no decodable entry");
        report["error"] = error;
    }
    return report;
}

Dictionary jc_frontend_navigate_report(const Dictionary &state, const String &event,
                                       int64_t dynamic_rows) {
    Dictionary report;
    report["disposition"] = String("ok");
    report["event"] = event;
    report["page"] = String("main");
    report["selected"] = static_cast<int64_t>(0);
    report["slot_mode"] = static_cast<int64_t>(0);
    report["action"] = String("none");
    report["handled"] = false;
    report["quit"] = false;
    report["state"] = Dictionary();
    report["error"] = Dictionary();

    const std::string event_text = event.utf8().get_data();
    const std::optional<just_godot::JcFrontendEvent> parsed =
        just_godot::jc_frontend_event_from_name(event_text);
    if (!parsed.has_value()) {
        report["disposition"] = String("error");
        Dictionary error;
        error["reason"] = String("unknown frontend event '") + event + String("'");
        report["error"] = error;
        return report;
    }
    JcFrontendNavigation navigation;
    const Variant page_value = state.get("page", Variant(String("main")));
    if (page_value.get_type() == Variant::STRING) {
        const std::string page_text = String(page_value).utf8().get_data();
        const std::optional<JcFrontendPageId> page =
            just_godot::jc_frontend_page_from_name(page_text);
        if (page.has_value()) {
            navigation.page = page.value();
        }
    }
    navigation.selected = static_cast<int>(static_cast<int64_t>(state.get("selected", Variant(0))));
    navigation.slot_mode =
        static_cast<int>(static_cast<int64_t>(state.get("slot_mode", Variant(0))));
    navigation.quit = static_cast<bool>(state.get("quit", Variant(false)));

    const JcFrontendPlan plan = load_frontend_plan(nullptr);
    const JcFrontendNavResult result = just_godot::jc_frontend_navigate(
        plan, navigation, parsed.value(),
        static_cast<std::size_t>(std::max<int64_t>(0, dynamic_rows)));

    report["page"] = to_godot_string(just_godot::jc_frontend_page_name(result.page));
    report["selected"] = static_cast<int64_t>(result.selected);
    report["slot_mode"] = static_cast<int64_t>(navigation.slot_mode);
    report["action"] = to_godot_string(just_godot::jc_frontend_action_name(result.action));
    report["handled"] = result.handled;
    report["quit"] = result.quit;
    Dictionary out;
    out["page"] = to_godot_string(just_godot::jc_frontend_page_name(navigation.page));
    out["selected"] = static_cast<int64_t>(navigation.selected);
    out["slot_mode"] = static_cast<int64_t>(navigation.slot_mode);
    out["quit"] = navigation.quit;
    report["state"] = out;
    return report;
}

// --- JCFrontendArt ----------------------------------------------------------------

void JCFrontendArt::_bind_methods() {
    ClassDB::bind_static_method("JCFrontendArt", D_METHOD("plan_report"),
                                &JCFrontendArt::plan_report);
    ClassDB::bind_static_method("JCFrontendArt",
                                D_METHOD("navigate", "state", "event", "dynamic_rows"),
                                &JCFrontendArt::navigate, DEFVAL(0));
    ClassDB::bind_static_method("JCFrontendArt", D_METHOD("next_mission", "mission_ids", "current"),
                                &JCFrontendArt::next_mission);
}

Dictionary JCFrontendArt::plan_report() {
    return jc_frontend_plan_report(nullptr);
}

Dictionary JCFrontendArt::navigate(const Dictionary &state, const String &event,
                                   int64_t dynamic_rows) {
    return jc_frontend_navigate_report(state, event, dynamic_rows);
}

String JCFrontendArt::next_mission(const PackedStringArray &mission_ids, const String &current) {
    std::vector<std::string> ids;
    ids.reserve(static_cast<std::size_t>(mission_ids.size()));
    for (int i = 0; i < mission_ids.size(); ++i) {
        ids.push_back(std::string(mission_ids[i].utf8().get_data()));
    }
    return to_godot_string(
        just_godot::jc_frontend_next_mission(ids, std::string(current.utf8().get_data())));
}

} // namespace godot
