#include "extension/hud_art_bridge.hpp"

#include "archive/archive_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "extension/game_content.hpp"
#include "extension/texture_bridge.hpp"

#include <godot_cpp/classes/atlas_texture.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// HUD art bridge implementation (docs/playability-plan.md W9.1).
//
// Report shapes (fixed field order):
//
// jc_hud_plan_report(content):
//   hash                int64 canonical plan hash
//   element_count       int
//   elements            Array of {id, name, rect_source, rect_provenance,
//                       rect_evidence, font, font_provenance, font_evidence,
//                       text_slot, text_provenance, text_evidence, flags,
//                       art: Array of {name, kind, provenance, evidence}}
//   icon_type_count     int      (CGuiMapIconType records parsed from gui_pc.bl)
//   icon_types          Array of {index, name, display_name, texture,
//                       half_width, half_height, flag_a, flag_b, category,
//                       offset, draw_order, starts_enabled}
//   font_count          int      (parsed .abc tables)
//   fonts               Array of {name, present, line_height, glyph_count,
//                       record_count, atlas_width, atlas_height,
//                       metrics_fnv1a64, source}
//   gui                 {decoded, minimap: {x, y, w, h, padding},
//                       object_count}
//   content             bool (a content service was supplied)
//   art                 Array of {name, kind, status, placeholder,
//                       elements: Array of element id ints}
//   census              {art_refs, resolved, missing, decode_failed,
//                       placeholders}
//   provenance          {decoded, native, unknown, missing} field counts
//
// jc_hud_art_report(content):
//   disposition         "ok" | "partial" | "skipped"
//   content             bool
//   hash                int64 plan hash
//   texture_count       int
//   textures            {authored name: Texture2D} (decoded or placeholder)
//   font_count          int
//   fonts               {font family: FontFile}
//   placeholder_count   int
//   placeholders        Array of String (labelled fallback markers)
//   decode_failed       Array of String (present but undecodable)
//   census              {art_refs, decoded, placeholders, decode_failed,
//                       icon_types, icon_textures}
//   error               empty Dictionary (reserved; a miss is not an error)
//
// Nothing here writes files or mutates engine state beyond creating the
// returned resources. Missing art never crashes: it becomes a labelled
// placeholder with meta "provenance" = "fallback".

namespace godot {
namespace {

using just_godot::JCErrorCode;
using just_godot::JcGuiAssetRef;
using just_godot::JcGuiHudCatalog;
using just_godot::JcGuiMapIconType;
using just_godot::JcHudArtRef;
using just_godot::JcHudArtResolution;
using just_godot::JcHudArtStatus;
using just_godot::JcHudElement;
using just_godot::JcHudFont;
using just_godot::JcHudPlan;
using just_godot::JcHudProvenance;

std::span<const std::uint8_t> span_of(const std::vector<std::uint8_t> &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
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

PackedByteArray packed_from_rgba(const std::vector<std::uint8_t> &rgba) {
    return packed_of(rgba);
}

// One opened installation indexed by lowercase SARC basename. The content
// resolver's lookup (record order, then entry order, first match wins) is
// reproduced with exactly one pass over the entry tables instead of one full
// scan per name: the HUD references ~100 names, and the archive has 7,000
// records. Basenames are unique for every name the HUD references (the
// corpus test cross-checks the present/missing census against the shipped
// installation); duplicates keep the first (record, entry) match like the
// resolver.
struct HudAssetIndex {
    std::shared_ptr<just_godot::ArchiveReader> reader;
    std::map<std::string, just_godot::SarcMatch> entries;
    bool ready = false;
};

std::string basename_lower(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    std::string lowered(base);
    for (char &character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return lowered;
}

HudAssetIndex build_asset_index(just_godot::JCGameContent *content) {
    HudAssetIndex index;
    if (content == nullptr) {
        return index;
    }
    index.reader = content->archive_reader();
    if (!index.reader) {
        return index;
    }
    for (const just_godot::PcTabRecord &record : index.reader->table().records()) {
        const just_godot::JCResult<std::vector<just_godot::SarcEntry>> sarc =
            index.reader->list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const just_godot::SarcEntry &entry : sarc.value()) {
            just_godot::SarcMatch match;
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

bool has_entry(const HudAssetIndex &index, std::string_view name) {
    return index.ready && index.entries.count(basename_lower(name)) != 0;
}

// Name -> bytes through the index; nullopt on miss or read error.
std::optional<std::vector<std::uint8_t>> read_entry(const HudAssetIndex &index,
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

String to_godot_string(const std::string &text) {
    return String(text.c_str());
}

String to_godot_string(std::string_view text) {
    return String(std::string(text).c_str());
}

// One decoded entry: an ImageTexture or a labelled reason.
struct DecodedEntry {
    Ref<ImageTexture> texture;
    std::string reason;
};

DecodedEntry decode_texture(const HudAssetIndex &index, std::string_view name) {
    DecodedEntry entry;
    const std::optional<std::vector<std::uint8_t>> bytes = read_entry(index, name);
    if (!bytes.has_value()) {
        entry.reason = "missing";
        return entry;
    }
    just_godot::JCResult<just_godot::Texture> decoded =
        just_godot::jc_decode_image(span_of(*bytes), std::string(name));
    if (!decoded || decoded.value().levels.empty()) {
        entry.reason = decoded ? "no image levels" : decoded.error().reason;
        return entry;
    }
    const just_godot::TextureLevel &level = decoded.value().levels[0];
    entry.texture = JCTextureBridge::texture_from_rgba8_level(packed_from_rgba(level.rgba),
                                                              static_cast<int64_t>(level.width),
                                                              static_cast<int64_t>(level.height));
    if (entry.texture.is_null()) {
        entry.reason = "engine refused the texture";
    }
    return entry;
}

// The decoded records available in one content service plus the assembled
// plan. Missing pieces stay absent and are reported, never fabricated.
struct LoadedHudData {
    JcHudPlan plan;
    bool gui_present = false;
};

LoadedHudData load_hud_data(const HudAssetIndex &index) {
    LoadedHudData data;
    JcGuiHudCatalog catalog;
    bool gui_present = false;
    JcHudFont fonts[2];
    bool font_present[2] = {false, false};
    if (index.ready) {
        if (std::optional<std::vector<std::uint8_t>> gui_bytes = read_entry(index, "gui_pc.bl");
            gui_bytes.has_value()) {
            just_godot::JCResult<JcGuiHudCatalog> parsed =
                just_godot::jc_parse_gui_hud(span_of(*gui_bytes), "gui_pc.bl");
            if (parsed) {
                catalog = std::move(parsed).value();
                gui_present = true;
            }
        }
        for (int i = 0; i < 2; ++i) {
            const std::string metrics_name = std::string(just_godot::kJcHudFontNames[i]) + ".abc";
            std::optional<std::vector<std::uint8_t>> metrics = read_entry(index, metrics_name);
            if (!metrics.has_value()) {
                continue;
            }
            just_godot::JCResult<JcHudFont> parsed =
                just_godot::jc_parse_hud_font(span_of(*metrics), metrics_name);
            if (!parsed) {
                continue;
            }
            fonts[i] = std::move(parsed).value();
            font_present[i] = true;
            // Atlas dimensions from the matching DDS (the .abc carries none).
            const std::string atlas_name = std::string(just_godot::kJcHudFontNames[i]) + ".dds";
            const DecodedEntry atlas = decode_texture(index, atlas_name);
            if (!atlas.texture.is_null()) {
                just_godot::jc_hud_font_set_atlas_size(
                    fonts[i], static_cast<std::uint32_t>(atlas.texture->get_width()),
                    static_cast<std::uint32_t>(atlas.texture->get_height()));
            }
        }
    }
    data.gui_present = gui_present;
    data.plan = just_godot::jc_build_hud_plan(gui_present ? &catalog : nullptr,
                                              font_present[0] ? &fonts[0] : nullptr,
                                              font_present[1] ? &fonts[1] : nullptr);
    return data;
}

Dictionary element_dictionary(const JcHudElement &element) {
    Dictionary row;
    row["id"] = static_cast<int64_t>(element.id);
    row["name"] = to_godot_string(element.name);
    row["rect_source"] = just_godot::jc_hud_rect_source_name(element.rect_source);
    row["rect_provenance"] = just_godot::jc_hud_provenance_name(element.rect_provenance);
    row["rect_evidence"] = to_godot_string(element.rect_evidence);
    row["font"] = to_godot_string(element.font);
    row["font_provenance"] = just_godot::jc_hud_provenance_name(element.font_provenance);
    row["font_evidence"] = to_godot_string(element.font_evidence);
    row["text_slot"] = just_godot::jc_hud_text_slot_name(element.text_slot);
    row["text_provenance"] = just_godot::jc_hud_provenance_name(element.text_provenance);
    row["text_evidence"] = to_godot_string(element.text_evidence);
    row["flags"] = static_cast<int64_t>(element.flags);
    Array art;
    for (const JcHudArtRef &ref : element.art) {
        Dictionary art_row;
        art_row["name"] = to_godot_string(ref.name);
        art_row["kind"] = just_godot::jc_hud_art_kind_name(ref.kind);
        art_row["provenance"] = just_godot::jc_hud_provenance_name(ref.provenance);
        art_row["evidence"] = to_godot_string(ref.evidence);
        art.push_back(art_row);
    }
    row["art"] = art;
    return row;
}

Dictionary icon_type_dictionary(const JcGuiMapIconType &type) {
    Dictionary row;
    row["index"] = static_cast<int64_t>(type.index);
    row["name"] = to_godot_string(type.name);
    row["display_name"] = to_godot_string(type.display_name);
    row["texture"] = to_godot_string(type.texture);
    row["half_width"] = type.half_width;
    row["half_height"] = type.half_height;
    row["flag_a"] = static_cast<int64_t>(type.flag_a);
    row["flag_b"] = static_cast<int64_t>(type.flag_b);
    row["category"] = static_cast<int64_t>(type.category);
    row["offset"] = type.offset;
    row["draw_order"] = type.draw_order;
    row["starts_enabled"] = type.starts_enabled;
    return row;
}

} // namespace

Dictionary jc_hud_plan_report(just_godot::JCGameContent *content) {
    const HudAssetIndex index = build_asset_index(content);
    const LoadedHudData data = load_hud_data(index);
    const JcHudPlan &plan = data.plan;

    Dictionary report;
    report["hash"] = static_cast<int64_t>(plan.hash);
    report["element_count"] = static_cast<int64_t>(plan.elements.size());

    Array elements;
    std::size_t provenance_counts[4] = {0, 0, 0, 0};
    const auto count_provenance = [&provenance_counts](JcHudProvenance provenance) {
        ++provenance_counts[static_cast<std::size_t>(provenance)];
    };
    for (const JcHudElement &element : plan.elements) {
        count_provenance(element.rect_provenance);
        count_provenance(element.font_provenance);
        count_provenance(element.text_provenance);
        for (const JcHudArtRef &ref : element.art) {
            count_provenance(ref.provenance);
        }
        elements.push_back(element_dictionary(element));
    }
    report["elements"] = elements;

    Array icon_types;
    for (const JcGuiMapIconType &type : plan.icon_types) {
        icon_types.push_back(icon_type_dictionary(type));
    }
    report["icon_type_count"] = static_cast<int64_t>(plan.icon_types.size());
    report["icon_types"] = icon_types;

    Array fonts;
    int font_count = 0;
    for (int i = 0; i < 2; ++i) {
        Dictionary row;
        row["name"] = just_godot::kJcHudFontNames[i];
        row["present"] = plan.font_present[i];
        if (plan.font_present[i]) {
            const JcHudFont &font = plan.fonts[i];
            row["line_height"] = font.line_height;
            row["glyph_count"] = static_cast<int64_t>(font.declared_glyphs);
            row["record_count"] = static_cast<int64_t>(font.record_count);
            row["atlas_width"] = static_cast<int64_t>(font.atlas_width);
            row["atlas_height"] = static_cast<int64_t>(font.atlas_height);
            row["metrics_fnv1a64"] = static_cast<int64_t>(font.metrics_fnv1a64);
            row["source"] = to_godot_string(font.source_name);
            ++font_count;
        } else {
            row["line_height"] = 0.0f;
            row["glyph_count"] = static_cast<int64_t>(0);
            row["record_count"] = static_cast<int64_t>(0);
            row["atlas_width"] = static_cast<int64_t>(0);
            row["atlas_height"] = static_cast<int64_t>(0);
            row["metrics_fnv1a64"] = static_cast<int64_t>(0);
            row["source"] = String();
        }
        fonts.push_back(row);
    }
    report["font_count"] = static_cast<int64_t>(font_count);
    report["fonts"] = fonts;

    Dictionary gui;
    gui["file_present"] = data.gui_present;
    gui["decoded"] = plan.gui_decoded;
    Dictionary minimap;
    minimap["x"] = plan.minimap.x;
    minimap["y"] = plan.minimap.y;
    minimap["w"] = plan.minimap.width;
    minimap["h"] = plan.minimap.height;
    minimap["padding"] = plan.minimap.padding;
    gui["minimap"] = minimap;
    gui["object_count"] = static_cast<int64_t>(plan.gui_objects.size());
    report["gui"] = gui;

    report["content"] = content != nullptr;

    const std::vector<JcHudArtResolution> resolutions =
        just_godot::jc_resolve_hud_art(plan.elements, [&index](std::string_view name) {
        return has_entry(index, name) ? JcHudArtStatus::present : JcHudArtStatus::missing;
    });
    Array art;
    std::size_t resolved_count = 0;
    std::size_t missing_count = 0;
    std::size_t placeholder_count = 0;
    for (const JcHudArtResolution &resolution : resolutions) {
        Dictionary row;
        row["name"] = to_godot_string(resolution.name);
        row["kind"] = just_godot::jc_hud_art_kind_name(resolution.kind);
        row["status"] = just_godot::jc_hud_art_status_name(resolution.status);
        row["placeholder"] = resolution.placeholder;
        Array owners;
        for (const just_godot::JcHudElementId id : resolution.elements) {
            owners.push_back(static_cast<int64_t>(id));
        }
        row["elements"] = owners;
        art.push_back(row);
        if (resolution.status == JcHudArtStatus::present) {
            ++resolved_count;
        } else {
            ++missing_count;
        }
        if (resolution.placeholder) {
            ++placeholder_count;
        }
    }
    report["art"] = art;

    Dictionary census;
    census["art_refs"] = static_cast<int64_t>(resolutions.size());
    census["resolved"] = static_cast<int64_t>(resolved_count);
    census["missing"] = static_cast<int64_t>(missing_count);
    census["decode_failed"] = static_cast<int64_t>(0);
    census["placeholders"] = static_cast<int64_t>(placeholder_count);
    report["census"] = census;

    Dictionary provenance;
    provenance["decoded"] = static_cast<int64_t>(provenance_counts[0]);
    provenance["native"] = static_cast<int64_t>(provenance_counts[1]);
    provenance["unknown"] = static_cast<int64_t>(provenance_counts[2]);
    provenance["missing"] = static_cast<int64_t>(provenance_counts[3]);
    report["provenance"] = provenance;

    return report;
}

Dictionary jc_hud_art_report(just_godot::JCGameContent *content) {
    Dictionary report;
    report["disposition"] = "skipped";
    report["content"] = content != nullptr;
    report["hash"] = static_cast<int64_t>(0);
    report["texture_count"] = static_cast<int64_t>(0);
    report["textures"] = Dictionary();
    report["font_count"] = static_cast<int64_t>(0);
    report["fonts"] = Dictionary();
    report["placeholder_count"] = static_cast<int64_t>(0);
    report["placeholders"] = Array();
    report["decode_failed"] = Array();
    report["census"] = Dictionary();
    report["error"] = Dictionary();
    if (content == nullptr) {
        return report;
    }

    const HudAssetIndex index = build_asset_index(content);
    const LoadedHudData data = load_hud_data(index);
    const JcHudPlan &plan = data.plan;

    Dictionary textures;
    Array placeholders;
    Array decode_failed;
    std::size_t decoded_count = 0;
    std::size_t placeholder_count = 0;

    const auto add_entry = [&](std::string_view name) {
        const DecodedEntry entry = decode_texture(index, name);
        if (!entry.texture.is_null()) {
            textures[to_godot_string(name)] = entry.texture;
            ++decoded_count;
            return;
        }
        Ref<ImageTexture> placeholder =
            JCHudArt::placeholder_texture(8, 8, Color(1.0F, 0.0F, 1.0F, 1.0F));
        textures[to_godot_string(name)] = placeholder;
        placeholders.push_back(to_godot_string(name));
        ++placeholder_count;
        if (entry.reason != "missing") {
            decode_failed.push_back(to_godot_string(name));
        }
    };

    const std::vector<JcHudArtResolution> resolutions =
        just_godot::jc_resolve_hud_art(plan.elements, [&index](std::string_view name) {
        return has_entry(index, name) ? JcHudArtStatus::present : JcHudArtStatus::missing;
    });
    for (const JcHudArtResolution &resolution : resolutions) {
        add_entry(resolution.name);
    }
    // Icon-type textures (the authored CGuiMapIconType paths) are additional
    // art the W9.2 marker layer consumes; keyed by the authored path text.
    std::vector<std::string> icon_textures;
    for (const JcGuiMapIconType &type : plan.icon_types) {
        if (type.texture.empty()) {
            continue;
        }
        if (std::find(icon_textures.begin(), icon_textures.end(), type.texture) ==
            icon_textures.end()) {
            icon_textures.push_back(type.texture);
        }
    }
    for (const std::string &texture : icon_textures) {
        add_entry(texture);
    }

    Dictionary fonts;
    int font_count = 0;
    for (int i = 0; i < 2; ++i) {
        if (!plan.font_present[i]) {
            continue;
        }
        const std::string family = just_godot::kJcHudFontNames[i];
        const DecodedEntry atlas = decode_texture(index, family + ".dds");
        if (atlas.texture.is_null()) {
            continue; // the HUD falls back to the built-in 5x7 font
        }
        textures[to_godot_string(family + ".dds")] = atlas.texture;
        ++decoded_count;
        const std::optional<std::vector<std::uint8_t>> metrics = read_entry(index, family + ".abc");
        if (!metrics.has_value()) {
            continue;
        }
        const Dictionary font_result = JCHudArt::font_from_metrics(
            atlas.texture, packed_of(*metrics), to_godot_string(family));
        if (font_result.get("disposition", "") == String("ok")) {
            fonts[to_godot_string(family)] = font_result.get("font", Variant());
            ++font_count;
        } else {
            decode_failed.push_back(to_godot_string(family + ".abc"));
        }
    }

    report["disposition"] = placeholder_count == 0 ? "ok" : "partial";
    report["hash"] = static_cast<int64_t>(plan.hash);
    report["texture_count"] = static_cast<int64_t>(textures.size());
    report["textures"] = textures;
    report["font_count"] = static_cast<int64_t>(font_count);
    report["fonts"] = fonts;
    report["placeholder_count"] = static_cast<int64_t>(placeholder_count);
    report["placeholders"] = placeholders;
    report["decode_failed"] = decode_failed;
    Dictionary census;
    census["art_refs"] = static_cast<int64_t>(resolutions.size());
    census["decoded"] = static_cast<int64_t>(decoded_count);
    census["placeholders"] = static_cast<int64_t>(placeholder_count);
    census["decode_failed"] = static_cast<int64_t>(decode_failed.size());
    census["icon_types"] = static_cast<int64_t>(plan.icon_types.size());
    census["icon_textures"] = static_cast<int64_t>(icon_textures.size());
    report["census"] = census;
    return report;
}

// --- JCHudArt ------------------------------------------------------------------------

Dictionary JCHudArt::plan_report() {
    return jc_hud_plan_report(nullptr);
}

Dictionary JCHudArt::font_from_metrics(const Ref<Texture2D> &atlas, const PackedByteArray &metrics,
                                       const String &source_name) {
    Dictionary result;
    result["disposition"] = "error";
    result["font"] = Variant();
    result["source_name"] = source_name;
    result["line_height"] = 0.0F;
    result["glyphs"] = static_cast<int64_t>(0);
    result["clamped"] = static_cast<int64_t>(0);
    result["atlas_width"] = static_cast<int64_t>(0);
    result["atlas_height"] = static_cast<int64_t>(0);
    result["error"] = String();

    const std::string source = source_name.utf8().get_data();
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(metrics.size()));
    if (!bytes.empty()) {
        std::memcpy(bytes.data(), metrics.ptr(), bytes.size());
    }
    just_godot::JCResult<JcHudFont> parsed = just_godot::jc_parse_hud_font(span_of(bytes), source);
    if (!parsed) {
        result["error"] = to_godot_string(parsed.error().reason);
        return result;
    }
    if (atlas.is_null()) {
        result["error"] = String("no atlas texture");
        return result;
    }
    Ref<Image> image = atlas->get_image();
    if (image.is_null() || image->is_empty()) {
        result["error"] = String("atlas texture has no image");
        return result;
    }
    const int32_t atlas_width = image->get_width();
    const int32_t atlas_height = image->get_height();
    JcHudFont font = std::move(parsed).value();
    just_godot::jc_hud_font_set_atlas_size(font, static_cast<std::uint32_t>(atlas_width),
                                           static_cast<std::uint32_t>(atlas_height));
    result["line_height"] = font.line_height;
    result["atlas_width"] = static_cast<int64_t>(atlas_width);
    result["atlas_height"] = static_cast<int64_t>(atlas_height);

    Ref<FontFile> font_file;
    font_file.instantiate();
    const int32_t size = std::max(1, static_cast<int32_t>(std::lround(font.line_height)));
    font_file->set_font_name(source_name);
    font_file->set_fixed_size(size);
    font_file->set_allow_system_fallback(false);
    // Native baseline rule (no baseline word exists in the .abc): the line box
    // is line_height tall with the baseline at its bottom, so a glyph's ink
    // bottom sits on the baseline (offset y = -ink height).
    font_file->set_cache_ascent(0, size, font.line_height);
    font_file->set_cache_descent(0, size, 0.0F);
    font_file->set_texture_image(0, Vector2i(size, 0), 0, image);

    std::int64_t built = 0;
    std::int64_t clamped = 0;
    for (const std::uint16_t code : font.char_codes) {
        const just_godot::JcHudFontGlyph *glyph = font.glyph(code);
        if (glyph == nullptr) {
            continue;
        }
        if (glyph->width == 0 || glyph->height == 0) {
            // No ink (space and friends): keep a deterministic pen step. The
            // file has no advance word, so a quarter of the line height is a
            // labelled native choice.
            font_file->set_glyph_advance(0, size, code,
                                         Vector2(std::max(1.0F, font.line_height * 0.25F), 0.0F));
            continue;
        }
        float u0 = glyph->u0;
        float v0 = glyph->v0;
        float u1 = glyph->u1;
        float v1 = glyph->v1;
        const bool out_of_range = u0 < 0.0F || v0 < 0.0F || u1 > 1.0F || v1 > 1.0F;
        u0 = std::clamp(u0, 0.0F, 1.0F);
        v0 = std::clamp(v0, 0.0F, 1.0F);
        u1 = std::clamp(u1, 0.0F, 1.0F);
        v1 = std::clamp(v1, 0.0F, 1.0F);
        if (out_of_range) {
            ++clamped;
        }
        const Rect2 uv_rect(u0 * static_cast<float>(atlas_width),
                            v0 * static_cast<float>(atlas_height),
                            (u1 - u0) * static_cast<float>(atlas_width),
                            (v1 - v0) * static_cast<float>(atlas_height));
        font_file->set_glyph_advance(
            0, size, code, Vector2(static_cast<float>(glyph->width) + 1.0F, 0.0F)); // native pen
        font_file->set_glyph_offset(
            0, Vector2i(size, 0), code,
            Vector2(static_cast<float>(glyph->bearing), -static_cast<float>(glyph->height)));
        font_file->set_glyph_size(
            0, Vector2i(size, 0), code,
            Vector2(static_cast<float>(glyph->width), static_cast<float>(glyph->height)));
        font_file->set_glyph_uv_rect(0, Vector2i(size, 0), code, uv_rect);
        font_file->set_glyph_texture_idx(0, Vector2i(size, 0), code, 0);
        ++built;
    }
    result["disposition"] = "ok";
    result["font"] = font_file;
    result["glyphs"] = built;
    result["clamped"] = clamped;
    return result;
}

Ref<Texture2D> JCHudArt::atlas_texture(const Ref<Texture2D> &atlas, const Rect2 &region) {
    if (atlas.is_null() || region.size.x <= 0.0F || region.size.y <= 0.0F) {
        return atlas;
    }
    Ref<AtlasTexture> sub;
    sub.instantiate();
    sub->set_atlas(atlas);
    sub->set_region(region);
    return sub;
}

Ref<ImageTexture> JCHudArt::placeholder_texture(int64_t width, int64_t height,
                                                const Color &colour) {
    const int32_t w = static_cast<int32_t>(std::clamp<int64_t>(width, 1, 4096));
    const int32_t h = static_cast<int32_t>(std::clamp<int64_t>(height, 1, 4096));
    Ref<Image> image = Image::create(w, h, false, Image::FORMAT_RGBA8);
    image->fill(colour);
    // A contrasting 1-pixel border makes the placeholder visibly a marker, not
    // art: the border is the colour's complement with full alpha.
    const Color border(1.0F - colour.r, 1.0F - colour.g, 1.0F - colour.b, 1.0F);
    for (int32_t x = 0; x < w; ++x) {
        image->set_pixel(x, 0, border);
        image->set_pixel(x, h - 1, border);
    }
    for (int32_t y = 0; y < h; ++y) {
        image->set_pixel(0, y, border);
        image->set_pixel(w - 1, y, border);
    }
    Ref<ImageTexture> texture = ImageTexture::create_from_image(image);
    if (!texture.is_null()) {
        texture->set_meta("provenance", "fallback");
    }
    return texture;
}

void JCHudArt::_bind_methods() {
    ClassDB::bind_static_method("JCHudArt", D_METHOD("plan_report"), &JCHudArt::plan_report);
    ClassDB::bind_static_method("JCHudArt",
                                D_METHOD("font_from_metrics", "atlas", "metrics", "source_name"),
                                &JCHudArt::font_from_metrics);
    ClassDB::bind_static_method("JCHudArt", D_METHOD("atlas_texture", "atlas", "region"),
                                &JCHudArt::atlas_texture);
    ClassDB::bind_static_method("JCHudArt",
                                D_METHOD("placeholder_texture", "width", "height", "colour"),
                                &JCHudArt::placeholder_texture);
}

} // namespace godot
