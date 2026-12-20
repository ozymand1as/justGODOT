#include "runtime/hud_plan.hpp"

#include "archive/raw_property_reader.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <utility>

// HUD data/art plan (docs/playability-plan.md W9.1). Evidence lives in
// docs/decoding-reference.md section 6 and in the shipped gui_pc.bl object
// graph. Every decoded value below is read from the archive; every native
// interpretation is named in a comment and in the element row's evidence
// string. Nothing is fabricated: absent art stays a reference with a
// resolution status, never a synthetic name.

namespace just_godot {
namespace {

JCError make_hud_plan_error(JCErrorCode code, std::string source, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::move(source);
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- canonical hash helpers (FNV-1a 64, plan 9.3) -----------------------------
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

void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// The decoded HUD GUI property ids (remaster gui_map reader and
// docs/decoding-reference.md section 6.1). Kept as named constants so no raw
// id is repeated.
constexpr std::uint32_t kGuiClassId = 0xef911d14u;       // class name (Bytes)
constexpr std::uint32_t kGuiDisplayNameId = 0xb8fbd88eu; // display name (Bytes)
constexpr std::uint32_t kMiniMapXId = 0x00ba075au;
constexpr std::uint32_t kMiniMapYId = 0x400eaabbu;
constexpr std::uint32_t kMiniMapWidthId = 0x2e98b2dbu;
constexpr std::uint32_t kMiniMapHeightId = 0x82b1a7e9u;
constexpr std::uint32_t kMiniMapPaddingId = 0x038e47f9u;
constexpr std::uint32_t kMapIconIndexId = 0x5b22b39cu;
constexpr std::uint32_t kMapIconNameId = 0xccd9c837u;
constexpr std::uint32_t kMapIconTextureId = 0x46e62875u;
constexpr std::uint32_t kMapIconHalfWidthId = 0x5c8f3808u;
constexpr std::uint32_t kMapIconHalfHeightId = 0x969629fcu;
constexpr std::uint32_t kMapIconFlagAId = 0x2414a266u;
constexpr std::uint32_t kMapIconFlagBId = 0x9e3809bdu;
constexpr std::uint32_t kMapIconCategoryId = 0xb0c3614fu;
constexpr std::uint32_t kMapIconOffsetId = 0x21d94526u;
constexpr std::uint32_t kMapIconDrawOrderId = 0xebcf37c2u;
constexpr std::uint32_t kMapIconStartEnabledId = 0xee2cc81du;

std::string ascii_lower(std::string_view text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const char character : text) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    return lowered;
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

bool has_asset_extension(std::string_view path) noexcept {
    const std::string lowered = ascii_lower(path);
    return lowered.ends_with(".dds") || lowered.ends_with(".abc") || lowered.ends_with(".bl");
}

// --- little-endian readers (bounds checked by the callers) ----------------------

std::uint16_t read_u16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(bytes[offset]) |
           static_cast<std::uint16_t>(bytes[offset + 1] << 8);
}

std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

float read_f32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    const std::uint32_t bits = read_u32(bytes, offset);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// --- Raw Property lookups ------------------------------------------------------

const RawPropertyVariant *find_variant(const RawPropertyNode &node, std::uint32_t id) noexcept {
    return node.find_hashed_variant_recursive(id);
}

std::string bytes_variant(const RawPropertyNode &node, std::uint32_t id) {
    const RawPropertyVariant *variant = find_variant(node, id);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Bytes) {
        return {};
    }
    return std::string(reinterpret_cast<const char *>(variant->byte_data.data()),
                       variant->byte_data.size());
}

float float_variant(const RawPropertyNode &node, std::uint32_t id, float fallback) noexcept {
    const RawPropertyVariant *variant = find_variant(node, id);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Float32) {
        return fallback;
    }
    return variant->float32_value;
}

int int_variant(const RawPropertyNode &node, std::uint32_t id, int fallback) noexcept {
    const RawPropertyVariant *variant = find_variant(node, id);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Int32) {
        return fallback;
    }
    return variant->int32_value;
}

// Collects asset-path string references in section order (hashed and named
// variants, then children depth-first). A reference is any Bytes variant whose
// text ends in .dds/.abc/.bl; every other string stays out (it is not an
// asset).
void collect_asset_refs(const RawPropertyNode &node, std::vector<JcGuiAssetRef> &out) {
    for (const RawPropertySection &section : node.sections) {
        for (const RawPropertyNamedVariant &named : section.named_variants) {
            if (named.variant.type != RawPropertyVariantType::Bytes) {
                continue;
            }
            const std::string text(reinterpret_cast<const char *>(named.variant.byte_data.data()),
                                   named.variant.byte_data.size());
            if (has_asset_extension(text)) {
                out.push_back(JcGuiAssetRef{0, text});
            }
        }
        for (const RawPropertyHashedVariant &hashed : section.hashed_variants) {
            if (hashed.variant.type != RawPropertyVariantType::Bytes) {
                continue;
            }
            const std::string text(reinterpret_cast<const char *>(hashed.variant.byte_data.data()),
                                   hashed.variant.byte_data.size());
            if (has_asset_extension(text)) {
                out.push_back(JcGuiAssetRef{hashed.id, text});
            }
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            collect_asset_refs(*child.node, out);
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            collect_asset_refs(*child.node, out);
        }
    }
}

// --- element table builders -----------------------------------------------------

JcHudArtRef art_ref(std::string name, JcHudArtKind kind, JcHudProvenance provenance,
                    std::string evidence) {
    return JcHudArtRef{std::move(name), kind, provenance, std::move(evidence)};
}

JcHudElement element(JcHudElementId id, const char *name, JcHudRectSource rect_source,
                     JcHudProvenance rect_provenance, std::string rect_evidence, std::string font,
                     JcHudProvenance font_provenance, std::string font_evidence,
                     JcHudTextSlot text_slot, JcHudProvenance text_provenance,
                     std::uint32_t flags = 0, std::string text_evidence = {}) {
    JcHudElement row;
    row.id = id;
    row.name = name;
    row.rect_source = rect_source;
    row.rect_provenance = rect_provenance;
    row.rect_evidence = std::move(rect_evidence);
    row.font = std::move(font);
    row.font_provenance = font_provenance;
    row.font_evidence = std::move(font_evidence);
    row.text_slot = text_slot;
    row.text_provenance = text_provenance;
    row.text_evidence = std::move(text_evidence);
    row.flags = flags;
    return row;
}

std::vector<JcHudElement> build_element_table() {
    std::vector<JcHudElement> rows;
    rows.reserve(static_cast<std::size_t>(JcHudElementId::count));

    // 1. minimap: the decoded CGuiMiniMap rect/font/raster/mask/compass art.
    {
        JcHudElement row =
            element(JcHudElementId::minimap, "minimap", JcHudRectSource::minimap_norm,
                    JcHudProvenance::decoded,
                    "decoding-reference 6.1: CGuiMiniMap rect 0.874,0.00995,0.112,0.16",
                    kJcHudFontNames[1], JcHudProvenance::decoded,
                    "gui_pc.bl CGuiMiniMap font string 0x10786713 GUI\\Font\\font_pda_small "
                    "(decoding-reference 6.2)",
                    JcHudTextSlot::map_label, JcHudProvenance::native);
        row.art.push_back(art_ref("pda_v2_map_full.dds", JcHudArtKind::texture,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1/6.2: 512x512 minimap raster"));
        row.art.push_back(art_ref("hud_minimap_frame.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1; gui_pc.bl minimap_BACKGROUND "
                                  "0x675d3f72"));
        row.art.push_back(art_ref("hud_minimap_mask.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1/6.2: CGuiMiniMap CreateChildren"));
        row.art.push_back(art_ref("hud_minimap_raster.dds", JcHudArtKind::texture,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1/6.2; gui_pc.bl image_raster "
                                  "0x675d3f72"));
        row.art.push_back(art_ref("map_ocean.dds", JcHudArtKind::texture, JcHudProvenance::decoded,
                                  "decoding-reference 6.2: ocean fallback outside the island"));
        rows.push_back(std::move(row));
    }
    // 2. minimap background image.
    {
        JcHudElement row =
            element(JcHudElementId::minimap_background, "minimap_background", JcHudRectSource::none,
                    JcHudProvenance::native,
                    "only the authored X float is decoded for this object; no complete rect exists",
                    "", JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_minimap_frame.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiImageObject minimap_BACKGROUND 0x675d3f72"));
        rows.push_back(std::move(row));
    }
    // 3. minimap raster strip.
    {
        JcHudElement row =
            element(JcHudElementId::minimap_raster, "minimap_raster", JcHudRectSource::none,
                    JcHudProvenance::native,
                    "only the authored X float is decoded for this object; no complete rect exists",
                    "", JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_minimap_raster.dds", JcHudArtKind::texture,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiImageObject image_raster 0x675d3f72"));
        rows.push_back(std::move(row));
    }
    // 4. map icons: the 25 CGuiMapIconType records carry per-record art.
    {
        JcHudElement row =
            element(JcHudElementId::map_icon, "map_icon", JcHudRectSource::icon_half_extent,
                    JcHudProvenance::decoded,
                    "gui_pc.bl CGuiMapIconType half extents 0x5c8f3808/0x969629fc "
                    "(decoding-reference 6.1)",
                    "", JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("pda_icon_objective.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl icon_objective 0x46e62875; decoding-reference 6.1"));
        row.art.push_back(
            art_ref("pda_icon_briefing.dds", JcHudArtKind::icon, JcHudProvenance::decoded,
                    "decoding-reference 6.5 briefing glyph; gui_pc.bl icon_briefing"));
        row.art.push_back(art_ref("pda_icon_player.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1/6.5 player chevron"));
        rows.push_back(std::move(row));
    }
    // 5. compass disc + north arrow.
    {
        JcHudElement row = element(
            JcHudElementId::compass, "compass", JcHudRectSource::compass_factor,
            JcHudProvenance::decoded,
            "decoding-reference 6.5: disc 0.222*rect_w, arrow 0.14*rect_w (geometry native)", "",
            JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_compass_n.dds", JcHudArtKind::icon, JcHudProvenance::decoded,
                                  "decoding-reference 6.1: authored north marker"));
        row.art.push_back(art_ref("hud_compass_arrow.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "decoding-reference 6.1: compass arrow"));
        rows.push_back(std::move(row));
    }
    // 6. altitude meter.
    {
        JcHudElement row = element(
            JcHudElementId::altimeter, "altimeter", JcHudRectSource::altitude_norm,
            JcHudProvenance::decoded,
            "decoding-reference 6.5: CGuiAltitudeMeter rect 0.83297,0.015,0.014218,0.116666", "",
            JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(
            art_ref("hud_altitude_bg.dds", JcHudArtKind::panel, JcHudProvenance::decoded,
                    "gui_pc.bl CGuiAltitudeMeter 0x12d354f7; decoding-reference 6.1"));
        row.art.push_back(
            art_ref("hud_altitude_white.dds", JcHudArtKind::panel, JcHudProvenance::decoded,
                    "gui_pc.bl CGuiAltitudeMeter 0xf9038e4f; decoding-reference 6.1"));
        rows.push_back(std::move(row));
    }
    // 7. objective card.
    {
        JcHudElement row = element(
            JcHudElementId::objective_panel, "objective_panel", JcHudRectSource::panel_objective,
            JcHudProvenance::decoded, "decoding-reference 6.6: objective panel rect",
            kJcHudFontNames[0], JcHudProvenance::decoded,
            "decoding-reference 6.6: original-art HUD text path uses font_hud_medium",
            JcHudTextSlot::objective, JcHudProvenance::decoded, kJcHudFlagObjectiveAutoHide);
        rows.push_back(std::move(row));
    }
    // 8. combat panel (health/ammo).
    {
        JcHudElement row = element(
            JcHudElementId::combat_panel, "combat_panel", JcHudRectSource::panel_combat,
            JcHudProvenance::decoded, "decoding-reference 6.6: combat panel rect",
            kJcHudFontNames[0], JcHudProvenance::decoded,
            "gui_pc.bl CGuiPlayerHealth font 0x034d656e; decoding-reference 6.6",
            JcHudTextSlot::health, JcHudProvenance::native, 0,
            "the health text class is CGuiPlayerHealth; the ammo slot is not decoded (W9.2)");
        row.art.push_back(art_ref("hud_health_background.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiPlayerHealth 0xf612b3c2"));
        row.art.push_back(art_ref("hud_health_bar.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiPlayerHealth 0xceb2f20f"));
        row.art.push_back(art_ref("hud_health_bar_white.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiPlayerHealth 0x9dd6d087"));
        rows.push_back(std::move(row));
    }
    // 9. action panel (prompts).
    {
        JcHudElement row =
            element(JcHudElementId::action_panel, "action_panel", JcHudRectSource::panel_action,
                    JcHudProvenance::decoded, "decoding-reference 6.6: action panel rect",
                    kJcHudFontNames[0], JcHudProvenance::decoded,
                    "decoding-reference 6.6: original-art HUD text path uses font_hud_medium",
                    JcHudTextSlot::prompt, JcHudProvenance::native, 0,
                    "action prompts (W9.3); no decoded prompt class exists");
        rows.push_back(std::move(row));
    }
    // 10. subtitles.
    {
        JcHudElement row =
            element(JcHudElementId::subtitle, "subtitle", JcHudRectSource::panel_subtitle,
                    JcHudProvenance::decoded, "decoding-reference 6.6: subtitle panel rect",
                    kJcHudFontNames[0], JcHudProvenance::native,
                    "subtitle font is shipped-unspecified; the remaster labels the font_hud_medium "
                    "choice (native)",
                    JcHudTextSlot::subtitle, JcHudProvenance::decoded);
        row.art.push_back(art_ref("pda_new_black_1.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiSubtitleText 0x12d354f7"));
        rows.push_back(std::move(row));
    }
    // 11. info/dialogue text.
    {
        JcHudElement row = element(
            JcHudElementId::info_text, "info_text", JcHudRectSource::none, JcHudProvenance::native,
            "only the authored X float is decoded for this object; no complete rect exists",
            kJcHudFontNames[0], JcHudProvenance::decoded,
            "gui_pc.bl CGuiInfoTextObject font 0xacad4fd7", JcHudTextSlot::dialogue,
            JcHudProvenance::decoded);
        row.art.push_back(art_ref("frontend_dialogue_corner.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiInfoTextObject 0x12ff0915"));
        row.art.push_back(art_ref("frontend_dialogue_background.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiInfoTextObject 0xdf8e87a8"));
        row.art.push_back(art_ref("frontend_empty.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiInfoTextObject 0xf9662048"));
        rows.push_back(std::move(row));
    }
    // 12. relations strip.
    {
        JcHudElement row = element(
            JcHudElementId::relations, "relations", JcHudRectSource::none, JcHudProvenance::native,
            "decoding-reference 6.5: the relations/wanted strip grid remains undecoded",
            kJcHudFontNames[1], JcHudProvenance::decoded, "gui_pc.bl CGuiRelations font 0xacad4fd7",
            JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_relations_score.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded, "gui_pc.bl CGuiRelations 0x908d0e96"));
        row.art.push_back(art_ref("hud_ranks.dds", JcHudArtKind::panel, JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiRelations 0xa5562d1d"));
        row.art.push_back(art_ref("hud_minimap_frame.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded, "gui_pc.bl CGuiRelations 0xb2578904"));
        row.art.push_back(art_ref("hud_icon_rel_government.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiRelations 0x08a837a5 (absent from the census)"));
        row.art.push_back(art_ref("hud_icon_rel_montano.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiRelations 0xc6a1f745 (absent from the census)"));
        row.art.push_back(art_ref("hud_icon_rel_empty.dds", JcHudArtKind::icon,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiRelations 0xe4c22234 (absent from the census)"));
        row.art.push_back(art_ref("hud_province_map.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiRelations 0x66ae87bb (absent; 6.5 notes the "
                                  "strip grid is undecoded)"));
        rows.push_back(std::move(row));
    }
    // 13. safehouse info.
    {
        JcHudElement row =
            element(JcHudElementId::safehouse_info, "safehouse_info", JcHudRectSource::none,
                    JcHudProvenance::native,
                    "only the authored X float is decoded for this object; no complete rect exists",
                    "", JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_handshake.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiSafeHouseInfo 0x55dfa205"));
        row.art.push_back(art_ref("hud_wanted_level.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiSafeHouseInfo 0xa9167920"));
        rows.push_back(std::move(row));
    }
    // 14. equip panel.
    {
        JcHudElement row =
            element(JcHudElementId::equip_panel, "equip_panel", JcHudRectSource::none,
                    JcHudProvenance::native,
                    "only the authored X float is decoded for this object; no complete rect exists",
                    kJcHudFontNames[0], JcHudProvenance::decoded,
                    "gui_pc.bl CGuiEquipObject font 0x14e27aea", JcHudTextSlot::none,
                    JcHudProvenance::native);
        row.art.push_back(art_ref("hud_equip_bg_new.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiEquipObject 0x0d5bc8bf (absent from the census)"));
        row.art.push_back(art_ref("hud_equip_bg_unselected.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiEquipObject 0x77563db2 (absent from the census)"));
        row.art.push_back(art_ref("hud_equip_bg_selected.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiEquipObject 0xbb88369f (absent from the census)"));
        rows.push_back(std::move(row));
    }
    // 15. aim cross.
    {
        JcHudElement row =
            element(JcHudElementId::aim, "aim", JcHudRectSource::none, JcHudProvenance::native,
                    "no decoded rect; the cross is centred by convention (native)", "",
                    JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("aim_new_cross.dds", JcHudArtKind::icon, JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiAim 0xe4e4d4ec (absent from the census)"));
        rows.push_back(std::move(row));
    }
    // 16. zone name text.
    {
        JcHudElement row = element(
            JcHudElementId::zone_text, "zone_text", JcHudRectSource::none, JcHudProvenance::native,
            "only the authored X float is decoded for this object; no complete rect exists",
            kJcHudFontNames[0], JcHudProvenance::decoded,
            "gui_pc.bl CGuiZone font ids (0x05dfcace and siblings)", JcHudTextSlot::zone,
            JcHudProvenance::decoded);
        row.art.push_back(art_ref("font_hud_large.dds", JcHudArtKind::font_atlas,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiZone 0xc16e0d45 (absent from the census)"));
        rows.push_back(std::move(row));
    }
    // 17. hit indicator.
    {
        JcHudElement row =
            element(JcHudElementId::hit_indicator, "hit_indicator", JcHudRectSource::none,
                    JcHudProvenance::native,
                    "only the authored X float is decoded for this object; no complete rect exists",
                    "", JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_hit_indicator.dds", JcHudArtKind::texture,
                                  JcHudProvenance::native,
                                  "name-inferred only: CGuiHitIndicator carries no texture "
                                  "reference in gui_pc.bl"));
        rows.push_back(std::move(row));
    }
    // 18. mission complete/failed banner (W5.5 outcome line).
    {
        rows.push_back(element(
            JcHudElementId::mission_banner, "mission_banner", JcHudRectSource::none,
            JcHudProvenance::native,
            "no decoded banner rect; the W9.2 composition places it (native)", kJcHudFontNames[0],
            JcHudProvenance::native,
            "HUD text path (decoding-reference 6.6); the runtime-notice font is not decoded",
            JcHudTextSlot::mission_notice, JcHudProvenance::native));
    }
    // 19. flight telemetry (W4.4 read-out).
    {
        rows.push_back(element(JcHudElementId::flight_telemetry, "flight_telemetry",
                               JcHudRectSource::none, JcHudProvenance::native,
                               "no decoded rect; the W4.4 read-out is a native composition", "",
                               JcHudProvenance::native, "", JcHudTextSlot::flight_telemetry,
                               JcHudProvenance::native));
    }
    // 20. full-screen black fade.
    {
        JcHudElement row =
            element(JcHudElementId::blackscreen, "blackscreen", JcHudRectSource::fullscreen,
                    JcHudProvenance::decoded,
                    "decoding-reference 6.6: sequence fades are full-screen black overlays", "",
                    JcHudProvenance::native, "", JcHudTextSlot::none, JcHudProvenance::native);
        row.art.push_back(art_ref("hud_blackscreen.dds", JcHudArtKind::panel,
                                  JcHudProvenance::decoded,
                                  "gui_pc.bl CGuiImageObject blackscreen 0x675d3f72"));
        rows.push_back(std::move(row));
    }
    return rows;
}

} // namespace

// --- provenance/kind/slot names ---------------------------------------------------

const char *jc_hud_provenance_name(JcHudProvenance provenance) noexcept {
    switch (provenance) {
    case JcHudProvenance::decoded:
        return "decoded";
    case JcHudProvenance::native:
        return "native";
    case JcHudProvenance::unknown:
        return "unknown";
    case JcHudProvenance::missing:
        return "missing";
    }
    return "unknown";
}

const char *jc_hud_art_kind_name(JcHudArtKind kind) noexcept {
    switch (kind) {
    case JcHudArtKind::texture:
        return "texture";
    case JcHudArtKind::icon:
        return "icon";
    case JcHudArtKind::font_atlas:
        return "font_atlas";
    case JcHudArtKind::font_metrics:
        return "font_metrics";
    case JcHudArtKind::panel:
        return "panel";
    }
    return "texture";
}

const char *jc_hud_text_slot_name(JcHudTextSlot slot) noexcept {
    switch (slot) {
    case JcHudTextSlot::none:
        return "none";
    case JcHudTextSlot::objective:
        return "objective";
    case JcHudTextSlot::subtitle:
        return "subtitle";
    case JcHudTextSlot::dialogue:
        return "dialogue";
    case JcHudTextSlot::prompt:
        return "prompt";
    case JcHudTextSlot::health:
        return "health";
    case JcHudTextSlot::map_label:
        return "map_label";
    case JcHudTextSlot::zone:
        return "zone";
    case JcHudTextSlot::mission_notice:
        return "mission_notice";
    case JcHudTextSlot::flight_telemetry:
        return "flight_telemetry";
    }
    return "none";
}

const char *jc_hud_rect_source_name(JcHudRectSource source) noexcept {
    switch (source) {
    case JcHudRectSource::none:
        return "none";
    case JcHudRectSource::panel_action:
        return "panel_action";
    case JcHudRectSource::panel_subtitle:
        return "panel_subtitle";
    case JcHudRectSource::panel_combat:
        return "panel_combat";
    case JcHudRectSource::panel_objective:
        return "panel_objective";
    case JcHudRectSource::minimap_norm:
        return "minimap_norm";
    case JcHudRectSource::altitude_norm:
        return "altitude_norm";
    case JcHudRectSource::compass_factor:
        return "compass_factor";
    case JcHudRectSource::fullscreen:
        return "fullscreen";
    case JcHudRectSource::icon_half_extent:
        return "icon_half_extent";
    }
    return "none";
}

const char *jc_hud_element_name(JcHudElementId id) noexcept {
    switch (id) {
    case JcHudElementId::minimap:
        return "minimap";
    case JcHudElementId::minimap_background:
        return "minimap_background";
    case JcHudElementId::minimap_raster:
        return "minimap_raster";
    case JcHudElementId::map_icon:
        return "map_icon";
    case JcHudElementId::compass:
        return "compass";
    case JcHudElementId::altimeter:
        return "altimeter";
    case JcHudElementId::objective_panel:
        return "objective_panel";
    case JcHudElementId::combat_panel:
        return "combat_panel";
    case JcHudElementId::action_panel:
        return "action_panel";
    case JcHudElementId::subtitle:
        return "subtitle";
    case JcHudElementId::info_text:
        return "info_text";
    case JcHudElementId::relations:
        return "relations";
    case JcHudElementId::safehouse_info:
        return "safehouse_info";
    case JcHudElementId::equip_panel:
        return "equip_panel";
    case JcHudElementId::aim:
        return "aim";
    case JcHudElementId::zone_text:
        return "zone_text";
    case JcHudElementId::hit_indicator:
        return "hit_indicator";
    case JcHudElementId::mission_banner:
        return "mission_banner";
    case JcHudElementId::flight_telemetry:
        return "flight_telemetry";
    case JcHudElementId::blackscreen:
        return "blackscreen";
    case JcHudElementId::count:
        break;
    }
    return "unknown";
}

// --- font metrics ------------------------------------------------------------------

const JcHudFontGlyph *JcHudFont::glyph(std::uint16_t code) const noexcept {
    for (std::size_t i = 0; i < char_codes.size(); ++i) {
        if (char_codes[i] == code) {
            return i + 1 < glyphs.size() ? &glyphs[i + 1] : nullptr;
        }
    }
    return nullptr;
}

std::size_t JcHudFont::out_of_range_uv_count() const noexcept {
    // Record 0 is the sentinel, never a drawn glyph: counted from record 1.
    std::size_t count = 0;
    for (std::size_t i = 1; i < glyphs.size(); ++i) {
        const JcHudFontGlyph &glyph_record = glyphs[i];
        if (glyph_record.u0 < 0.0f || glyph_record.v0 < 0.0f || glyph_record.u1 > 1.0f ||
            glyph_record.v1 > 1.0f) {
            ++count;
        }
    }
    return count;
}

std::uint32_t JcHudFont::text_width(std::string_view text, std::uint32_t tracking) const noexcept {
    std::uint32_t width = 0;
    std::uint32_t drawn = 0;
    for (const unsigned char character : text) {
        const JcHudFontGlyph *glyph_record = glyph(character);
        if (glyph_record == nullptr || glyph_record->width == 0) {
            continue;
        }
        if (drawn != 0) {
            width += tracking;
        }
        width += glyph_record->width;
        ++drawn;
    }
    return width;
}

JCResult<JcHudFont> jc_parse_hud_font(std::span<const std::uint8_t> bytes,
                                      std::string_view source_name) {
    const std::string source(source_name);
    if (bytes.size() < 28) {
        return JCResult<JcHudFont>::err(make_hud_plan_error(
            JCErrorCode::malformed, source, "abc: shorter than the 28-byte header"));
    }
    JcHudFont font;
    font.source_name = source;
    font.version = read_u32(bytes, 0);
    if (font.version != 5) {
        return JCResult<JcHudFont>::err(
            make_hud_plan_error(JCErrorCode::malformed, source,
                                "abc: unsupported version " + std::to_string(font.version)));
    }
    font.line_height = read_f32(bytes, 4);
    font.field1 = read_f32(bytes, 8);
    font.field2 = read_f32(bytes, 12);
    font.field3 = read_f32(bytes, 16);
    font.declared_glyphs = read_u32(bytes, 20);
    if (font.declared_glyphs == 0 || font.declared_glyphs > 4096) {
        return JCResult<JcHudFont>::err(make_hud_plan_error(
            JCErrorCode::malformed, source,
            "abc: implausible glyph count " + std::to_string(font.declared_glyphs)));
    }
    const std::size_t codes_offset = 24;
    if (codes_offset + static_cast<std::size_t>(font.declared_glyphs) * 2 + 4 > bytes.size()) {
        return JCResult<JcHudFont>::err(make_hud_plan_error(JCErrorCode::malformed, source,
                                                            "abc: char-code table is truncated"));
    }
    font.char_codes.reserve(font.declared_glyphs);
    for (std::uint32_t i = 0; i < font.declared_glyphs; ++i) {
        font.char_codes.push_back(read_u16(bytes, codes_offset + i * 2));
    }
    const std::size_t count_offset =
        codes_offset + static_cast<std::size_t>(font.declared_glyphs) * 2;
    font.record_count = read_u32(bytes, count_offset);
    if (font.record_count != font.declared_glyphs + 1) {
        return JCResult<JcHudFont>::err(make_hud_plan_error(
            JCErrorCode::malformed, source,
            "abc: glyph record count " + std::to_string(font.record_count) +
                " != char codes + 1 (" + std::to_string(font.declared_glyphs + 1) + ")"));
    }
    const std::size_t records_offset = count_offset + 4;
    if (records_offset + static_cast<std::size_t>(font.record_count) * 24 > bytes.size()) {
        return JCResult<JcHudFont>::err(make_hud_plan_error(JCErrorCode::malformed, source,
                                                            "abc: glyph records are truncated"));
    }
    font.glyphs.resize(font.record_count);
    for (std::uint32_t i = 0; i < font.record_count; ++i) {
        const std::size_t offset = records_offset + static_cast<std::size_t>(i) * 24;
        JcHudFontGlyph &glyph_record = font.glyphs[i];
        glyph_record.u0 = read_f32(bytes, offset + 0);
        glyph_record.v0 = read_f32(bytes, offset + 4);
        glyph_record.u1 = read_f32(bytes, offset + 8);
        glyph_record.v1 = read_f32(bytes, offset + 12);
        glyph_record.bearing = static_cast<std::int16_t>(read_u16(bytes, offset + 16));
        glyph_record.width = read_u16(bytes, offset + 18);
        glyph_record.height = read_u16(bytes, offset + 20);
        glyph_record.aux = read_u16(bytes, offset + 22);
    }
    // The metrics identity: FNV-1a over the exact entry bytes.
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::uint8_t byte : bytes) {
        mix_byte(hash, byte);
    }
    font.metrics_fnv1a64 = hash;
    font.metrics_size = bytes.size();
    return JCResult<JcHudFont>::ok(std::move(font));
}

void jc_hud_font_set_atlas_size(JcHudFont &font, std::uint32_t width,
                                std::uint32_t height) noexcept {
    font.atlas_width = width;
    font.atlas_height = height;
}

// --- gui_pc.bl records --------------------------------------------------------------

const JcGuiMapIconType *JcGuiHudCatalog::find_icon_type(std::string_view name) const noexcept {
    for (const JcGuiMapIconType &type : icon_types) {
        if (ascii_iequals(type.name, name) || ascii_iequals(type.display_name, name)) {
            return &type;
        }
    }
    return nullptr;
}

const JcGuiHudObject *JcGuiHudCatalog::find_object(std::string_view class_name) const noexcept {
    for (const JcGuiHudObject &object : objects) {
        if (ascii_iequals(object.class_name, class_name)) {
            return &object;
        }
    }
    return nullptr;
}

JCResult<JcGuiHudCatalog> jc_parse_gui_hud(std::span<const std::uint8_t> bytes,
                                           std::string_view source_name) {
    JCResult<std::vector<RawPropertyNode>> roots = raw_property_parse_root_list(bytes, source_name);
    if (!roots) {
        return JCResult<JcGuiHudCatalog>::err(roots.error());
    }
    JcGuiHudCatalog catalog;
    for (const RawPropertyNode &node : roots.value()) {
        const std::string class_name = bytes_variant(node, kGuiClassId);
        if (class_name.empty()) {
            continue; // tag-only root, not a GUI object
        }
        JcGuiHudObject object;
        object.class_name = class_name;
        object.display_name = bytes_variant(node, kGuiDisplayNameId);
        collect_asset_refs(node, object.assets);

        if (class_name == "CGuiMiniMap") {
            catalog.minimap.x = float_variant(node, kMiniMapXId, 0.0f);
            catalog.minimap.y = float_variant(node, kMiniMapYId, 0.0f);
            catalog.minimap.width = float_variant(node, kMiniMapWidthId, 0.0f);
            catalog.minimap.height = float_variant(node, kMiniMapHeightId, 0.0f);
            catalog.minimap.padding = float_variant(node, kMiniMapPaddingId, 0.0f);
            catalog.minimap.decoded = true;
        } else if (class_name == "CGuiMapIconType") {
            JcGuiMapIconType type;
            type.index = int_variant(node, kMapIconIndexId, -1);
            type.name = bytes_variant(node, kMapIconNameId);
            type.display_name = bytes_variant(node, kGuiDisplayNameId);
            type.texture = bytes_variant(node, kMapIconTextureId);
            type.half_width = float_variant(node, kMapIconHalfWidthId, 0.0f);
            type.half_height = float_variant(node, kMapIconHalfHeightId, 0.0f);
            type.flag_a = int_variant(node, kMapIconFlagAId, 0);
            type.flag_b = int_variant(node, kMapIconFlagBId, 0);
            type.category = int_variant(node, kMapIconCategoryId, 0);
            type.offset = float_variant(node, kMapIconOffsetId, 0.0f);
            type.draw_order = float_variant(node, kMapIconDrawOrderId, 0.0f);
            type.starts_enabled = int_variant(node, kMapIconStartEnabledId, 1) != 0;
            if (type.name.empty()) {
                type.name = type.display_name;
            }
            if (type.display_name.empty()) {
                type.display_name = type.name;
            }
            catalog.icon_types.push_back(std::move(type));
        }
        catalog.objects.push_back(std::move(object));
    }
    return JCResult<JcGuiHudCatalog>::ok(std::move(catalog));
}

// --- element table -------------------------------------------------------------------

const std::vector<JcHudElement> &jc_hud_element_table() {
    static const std::vector<JcHudElement> table = build_element_table();
    return table;
}

// --- art resolution -------------------------------------------------------------------

const char *jc_hud_art_status_name(JcHudArtStatus status) noexcept {
    switch (status) {
    case JcHudArtStatus::present:
        return "present";
    case JcHudArtStatus::missing:
        return "missing";
    case JcHudArtStatus::decode_failed:
        return "decode_failed";
    }
    return "missing";
}

std::vector<JcHudArtResolution>
jc_resolve_hud_art(const std::vector<JcHudElement> &elements,
                   const std::function<JcHudArtStatus(std::string_view)> &lookup) {
    std::vector<JcHudArtResolution> resolutions;
    for (const JcHudElement &element_row : elements) {
        for (const JcHudArtRef &ref : element_row.art) {
            auto found = std::find_if(
                resolutions.begin(), resolutions.end(),
                [&ref](const JcHudArtResolution &candidate) { return candidate.name == ref.name; });
            if (found == resolutions.end()) {
                JcHudArtResolution resolution;
                resolution.name = ref.name;
                resolution.kind = ref.kind;
                resolution.status = lookup != nullptr ? lookup(ref.name) : JcHudArtStatus::missing;
                resolution.placeholder = resolution.status != JcHudArtStatus::present;
                resolution.elements.push_back(element_row.id);
                resolutions.push_back(std::move(resolution));
            } else {
                found->elements.push_back(element_row.id);
            }
        }
    }
    return resolutions;
}

// --- assembled plan + hash -----------------------------------------------------------

JcHudPlan jc_build_hud_plan(const JcGuiHudCatalog *catalog, const JcHudFont *hud_font,
                            const JcHudFont *pda_small_font) {
    JcHudPlan plan;
    plan.elements = jc_hud_element_table();
    if (catalog != nullptr) {
        plan.gui_decoded = catalog->minimap.decoded;
        plan.minimap = catalog->minimap;
        plan.icon_types = catalog->icon_types;
        plan.gui_objects = catalog->objects;
    }
    if (hud_font != nullptr) {
        plan.fonts[0] = *hud_font;
        plan.font_present[0] = true;
    }
    if (pda_small_font != nullptr) {
        plan.fonts[1] = *pda_small_font;
        plan.font_present[1] = true;
    }
    plan.hash = jc_hud_plan_hash(plan);
    return plan;
}

std::uint64_t jc_hud_plan_hash(const JcHudPlan &plan) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    // Elements.
    mix_u32(hash, static_cast<std::uint32_t>(plan.elements.size()));
    for (const JcHudElement &element_row : plan.elements) {
        mix_u32(hash, static_cast<std::uint32_t>(element_row.id));
        mix_string(hash, element_row.name);
        mix_u32(hash, static_cast<std::uint32_t>(element_row.rect_source));
        mix_u32(hash, static_cast<std::uint32_t>(element_row.rect_provenance));
        mix_string(hash, element_row.rect_evidence);
        mix_string(hash, element_row.font);
        mix_u32(hash, static_cast<std::uint32_t>(element_row.font_provenance));
        mix_string(hash, element_row.font_evidence);
        mix_u32(hash, static_cast<std::uint32_t>(element_row.text_slot));
        mix_u32(hash, static_cast<std::uint32_t>(element_row.text_provenance));
        mix_string(hash, element_row.text_evidence);
        mix_u32(hash, element_row.flags);
        mix_u32(hash, static_cast<std::uint32_t>(element_row.art.size()));
        for (const JcHudArtRef &ref : element_row.art) {
            mix_string(hash, ref.name);
            mix_u32(hash, static_cast<std::uint32_t>(ref.kind));
            mix_u32(hash, static_cast<std::uint32_t>(ref.provenance));
            mix_string(hash, ref.evidence);
        }
    }
    // Decoded minimap layout.
    mix_byte(hash, plan.gui_decoded ? 1 : 0);
    mix_f32(hash, plan.minimap.x);
    mix_f32(hash, plan.minimap.y);
    mix_f32(hash, plan.minimap.width);
    mix_f32(hash, plan.minimap.height);
    mix_f32(hash, plan.minimap.padding);
    // Icon types.
    mix_u32(hash, static_cast<std::uint32_t>(plan.icon_types.size()));
    for (const JcGuiMapIconType &type : plan.icon_types) {
        mix_u32(hash, static_cast<std::uint32_t>(type.index));
        mix_string(hash, type.name);
        mix_string(hash, type.display_name);
        mix_string(hash, type.texture);
        mix_f32(hash, type.half_width);
        mix_f32(hash, type.half_height);
        mix_u32(hash, static_cast<std::uint32_t>(type.flag_a));
        mix_u32(hash, static_cast<std::uint32_t>(type.flag_b));
        mix_u32(hash, static_cast<std::uint32_t>(type.category));
        mix_f32(hash, type.offset);
        mix_f32(hash, type.draw_order);
        mix_byte(hash, type.starts_enabled ? 1 : 0);
    }
    // GUI objects.
    mix_u32(hash, static_cast<std::uint32_t>(plan.gui_objects.size()));
    for (const JcGuiHudObject &object : plan.gui_objects) {
        mix_string(hash, object.class_name);
        mix_string(hash, object.display_name);
        mix_u32(hash, static_cast<std::uint32_t>(object.assets.size()));
        for (const JcGuiAssetRef &asset : object.assets) {
            mix_u32(hash, asset.property_id);
            mix_string(hash, asset.path);
        }
    }
    // Fonts.
    for (int i = 0; i < 2; ++i) {
        mix_byte(hash, plan.font_present[i] ? 1 : 0);
        const JcHudFont &font = plan.fonts[i];
        if (!plan.font_present[i]) {
            continue;
        }
        mix_string(hash, font.source_name);
        mix_u32(hash, font.version);
        mix_f32(hash, font.line_height);
        mix_f32(hash, font.field1);
        mix_f32(hash, font.field2);
        mix_f32(hash, font.field3);
        mix_u32(hash, font.declared_glyphs);
        mix_u32(hash, font.record_count);
        mix_u32(hash, font.atlas_width);
        mix_u32(hash, font.atlas_height);
        mix_u64(hash, font.metrics_fnv1a64);
        mix_u64(hash, static_cast<std::uint64_t>(font.metrics_size));
    }
    return hash;
}

} // namespace just_godot
