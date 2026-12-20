// HUD data/art plan tests (docs/playability-plan.md W9.1;
// src/runtime/hud_plan.hpp). Synthetic bytes only in the base run: no corpus,
// no Godot, no wall clock, no randomness, no original assets. The last
// TEST_CASE is the opt-in corpus census (JC_GAME_ROOT) and skips itself when
// the variable is unset.
//
// Covers: the decoded .abc metrics layout (header, sparse code table, n+1
// records with the sentinel, atlas size setter, out-of-range UV count, the
// native pen rule), structured rejection of truncated/inconsistent tables,
// the gui_pc.bl HUD record parser (CGuiMiniMap layout, CGuiMapIconType
// records, GUI object asset references through the Raw Property reader), the
// fixed element-table coverage/provenance gates (every element id mapped,
// decoded fields carry evidence, native-only rows carry no rect), art
// resolution (dedupe, statuses, placeholder policy), and plan determinism /
// hash sensitivity.
#include "runtime/hud_plan.hpp"

#include "archive/archive_reader.hpp"
#include "assets/texture_decoder.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

void push_i32(Bytes &bytes, std::int32_t value) {
    push_u32(bytes, static_cast<std::uint32_t>(value));
}

void push_f32(Bytes &bytes, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32(bytes, bits);
}

void append(Bytes &bytes, std::span<const std::uint8_t> other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
}

// --- Raw Property node builders (mirroring the shipped gui_pc.bl shape) -------

Bytes var_bytes(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3); // variant type 3: u16 length + bytes
    push_u16(bytes, static_cast<std::uint32_t>(text.size()));
    for (const char character : text) {
        push_u8(bytes, static_cast<std::uint8_t>(character));
    }
    return bytes;
}

Bytes var_i32(std::int32_t value) {
    Bytes bytes;
    push_u8(bytes, 1);
    push_i32(bytes, value);
    return bytes;
}

Bytes var_f32(float value) {
    Bytes bytes;
    push_u8(bytes, 2);
    push_f32(bytes, value);
    return bytes;
}

// One hashed-variant section (type 5) with the given fields.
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

// One node with a single hashed-variants section.
Bytes variant_node(const std::vector<std::pair<std::uint32_t, Bytes>> &fields) {
    Bytes node;
    push_u8(node, 1); // section count
    append(node, hashed_variants(fields));
    return node;
}

// One root node: a hashed-child section (type 4) wrapping the property node,
// exactly like the shipped gui_pc.bl roots.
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

// --- synthetic .abc metrics ----------------------------------------------------

// Builds one 24-byte glyph record.
void push_glyph(Bytes &bytes, float u0, float v0, float u1, float v1, std::int16_t bearing,
                std::uint16_t width, std::uint16_t height, std::uint16_t aux) {
    push_f32(bytes, u0);
    push_f32(bytes, v0);
    push_f32(bytes, u1);
    push_f32(bytes, v1);
    push_u16(bytes, static_cast<std::uint16_t>(bearing));
    push_u16(bytes, width);
    push_u16(bytes, height);
    push_u16(bytes, aux);
}

// Header + code table + n+1 records. One record per code (1-based) after the
// sentinel at index 0.
Bytes abc_font(std::uint32_t version, float line_height, float field1, float field2, float field3,
               const std::vector<std::uint16_t> &codes,
               const std::vector<std::array<std::uint16_t, 4>> &records) {
    Bytes bytes;
    push_u32(bytes, version);
    push_f32(bytes, line_height);
    push_f32(bytes, field1);
    push_f32(bytes, field2);
    push_f32(bytes, field3);
    push_u32(bytes, static_cast<std::uint32_t>(codes.size()));
    for (const std::uint16_t code : codes) {
        push_u16(bytes, code);
    }
    push_u32(bytes, static_cast<std::uint32_t>(records.size()));
    std::uint32_t record_index = 0;
    for (const auto &record : records) {
        const float u0 = static_cast<float>(record[0]) / 256.0f;
        const float v0 = static_cast<float>(record[1]) / 512.0f;
        const float u1 = static_cast<float>(record[0] + record[2]) / 256.0f;
        const float v1 = static_cast<float>(record[1] + record[3]) / 512.0f;
        push_glyph(bytes, u0, v0, u1, v1, -1, record[2], record[3], record_index == 0 ? 38 : 0);
        ++record_index;
    }
    return bytes;
}

} // namespace

// --- font metrics ---------------------------------------------------------------

TEST_CASE("hud font parses the documented abc layout", "[hud][hud_plan]") {
    // Sentinel + 'A' (6x10 ink) + 'B' (5x8 ink).
    const Bytes bytes = abc_font(5, 24.0f, 1.0f, 2.0f, 21.0f, {65, 66},
                                 {{0, 0, 0, 0}, {1, 2, 6, 10}, {8, 2, 5, 8}});
    const JCResult<JcHudFont> font = jc_parse_hud_font(bytes, "font_test.abc");
    REQUIRE(font.has_value());
    REQUIRE(font.value().version == 5);
    REQUIRE(font.value().line_height == Approx(24.0f));
    REQUIRE(font.value().field1 == Approx(1.0f));
    REQUIRE(font.value().field2 == Approx(2.0f));
    REQUIRE(font.value().field3 == Approx(21.0f));
    REQUIRE(font.value().declared_glyphs == 2);
    REQUIRE(font.value().record_count == 3);
    REQUIRE(font.value().metrics_size == bytes.size());
    REQUIRE(font.value().metrics_fnv1a64 != 0);
    REQUIRE(font.value().atlas_width == 0); // the .abc carries no atlas size
    REQUIRE(font.value().glyph(65) != nullptr);
    REQUIRE(font.value().glyph(65)->width == 6);
    REQUIRE(font.value().glyph(65)->height == 10);
    REQUIRE(font.value().glyph(66)->width == 5);
    REQUIRE(font.value().glyph(67) == nullptr);
    REQUIRE(font.value().glyph(0) == nullptr); // the sentinel is never a code
    // Native pen rule: ink widths plus tracking (the file has no advance).
    REQUIRE(font.value().text_width("AB") == 11);
    REQUIRE(font.value().text_width("AB", 2) == 13);
    REQUIRE(font.value().text_width("A?B") == 11); // missing codes are skipped
    REQUIRE(font.value().out_of_range_uv_count() == 0);
}

TEST_CASE("hud font carries out-of-range authored UVs verbatim", "[hud][hud_plan]") {
    // v1 beyond 1.0: the shipped font_hud_medium has three such authored rows.
    Bytes bytes = abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {65}, {{0, 0, 0, 0}, {1, 2, 6, 10}});
    const std::size_t last_record = bytes.size() - 24;
    std::uint32_t bits = 0;
    const float v1 = 1.25f;
    std::memcpy(&bits, &v1, sizeof(bits));
    for (int i = 0; i < 4; ++i) {
        bytes[last_record + 12 + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(bits >> (8 * i));
    }
    const JCResult<JcHudFont> font = jc_parse_hud_font(bytes, "overflow.abc");
    REQUIRE(font.has_value());
    REQUIRE(font.value().out_of_range_uv_count() == 1);
    REQUIRE(font.value().glyph(65)->v1 == Approx(1.25f)); // never clamped here
}

TEST_CASE("hud font rejects truncated or inconsistent tables", "[hud][hud_plan]") {
    const auto malformed = [](const JCResult<JcHudFont> &result) {
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().source == "bad.abc");
    };
    malformed(jc_parse_hud_font(Bytes{}, "bad.abc"));
    malformed(jc_parse_hud_font(Bytes(27, 0), "bad.abc"));
    // Wrong version.
    malformed(jc_parse_hud_font(
        abc_font(4, 24.0f, 0.0f, 0.0f, 0.0f, {65}, {{0, 0, 0, 0}, {1, 2, 3, 4}}), "bad.abc"));
    // Zero glyph count.
    malformed(jc_parse_hud_font(abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {}, {}), "bad.abc"));
    // Truncated char-code table: header claims 2 codes, only one present.
    Bytes truncated_codes =
        abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {65, 66}, {{0, 0, 0, 0}, {1, 2, 3, 4}, {5, 6, 7, 8}});
    truncated_codes.resize(24 + 2); // one code short of the table + count
    malformed(jc_parse_hud_font(truncated_codes, "bad.abc"));
    // Record count != glyph count + 1: one code ships two records.
    Bytes bad_count = abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {65}, {{0, 0, 0, 0}, {1, 2, 3, 4}});
    const std::size_t count_offset = 24 + 2;
    bad_count[count_offset] = 3;
    bad_count[count_offset + 1] = 0;
    bad_count[count_offset + 2] = 0;
    bad_count[count_offset + 3] = 0;
    malformed(jc_parse_hud_font(bad_count, "bad.abc"));
    // Truncated glyph records.
    Bytes truncated_records =
        abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {65}, {{0, 0, 0, 0}, {1, 2, 3, 4}});
    truncated_records.resize(truncated_records.size() - 1);
    malformed(jc_parse_hud_font(truncated_records, "bad.abc"));
}

TEST_CASE("hud font atlas size is stored explicitly", "[hud][hud_plan]") {
    JCResult<JcHudFont> font = jc_parse_hud_font(
        abc_font(5, 16.0f, 0.0f, 0.0f, 16.0f, {65}, {{0, 0, 0, 0}, {1, 2, 3, 4}}), "font.abc");
    REQUIRE(font.has_value());
    jc_hud_font_set_atlas_size(font.value(), 256, 512);
    REQUIRE(font.value().atlas_width == 256);
    REQUIRE(font.value().atlas_height == 512);
    jc_hud_font_set_atlas_size(font.value(), 0, 0);
    REQUIRE(font.value().atlas_width == 0);
}

// --- gui_pc.bl records -------------------------------------------------------------

TEST_CASE("gui hud parses minimap and icon type records", "[hud][hud_plan]") {
    Bytes roots;
    append_root(roots,
                gui_root(0x52976c99u, {{0xef911d14u, var_bytes("CGuiMiniMap")},
                                       {0xb8fbd88eu, var_bytes("CGuiMiniMap1")},
                                       {0x00ba075au, var_f32(0.874f)},
                                       {0x400eaabbu, var_f32(0.00995f)},
                                       {0x2e98b2dbu, var_f32(0.112f)},
                                       {0x82b1a7e9u, var_f32(0.16f)},
                                       {0x038e47f9u, var_f32(0.035f)},
                                       {0x10786713u, var_bytes("GUI\\Font\\font_pda_small")}}));
    append_root(roots,
                gui_root(0xe2a342f1u, {{0xef911d14u, var_bytes("CGuiMapIconType")},
                                       {0xb8fbd88eu, var_bytes("icon_objective")},
                                       {0x5b22b39cu, var_i32(176)},
                                       {0xccd9c837u, var_bytes("icon_objective")},
                                       {0x46e62875u, var_bytes("gui\\pda_icon_objective.dds")},
                                       {0x5c8f3808u, var_f32(0.02429f)},
                                       {0x969629fcu, var_f32(0.01862f)},
                                       {0x2414a266u, var_i32(1)},
                                       {0x9e3809bdu, var_i32(1)},
                                       {0xb0c3614fu, var_i32(2)},
                                       {0x21d94526u, var_f32(0.0f)},
                                       {0xebcf37c2u, var_f32(-1.0f)},
                                       {0xee2cc81du, var_i32(0)}}));
    append_root(roots,
                gui_root(0x11111111u, {{0xef911d14u, var_bytes("CGuiPlayerHealth")},
                                       {0xb8fbd88eu, var_bytes("CGuiPlayerHealth1")},
                                       {0xceb2f20fu, var_bytes("gui/hud/hud_health_bar.dds")},
                                       {0x12345678u, var_bytes("not_an_asset")}}));
    // Tag-only root: no class name, not an object.
    append_root(roots, Bytes{1, 3, 0, 4, 0, 't', 'e', 's', 't'});

    const JCResult<JcGuiHudCatalog> catalog = jc_parse_gui_hud(roots);
    REQUIRE(catalog.has_value());
    REQUIRE(catalog.value().minimap.decoded);
    REQUIRE(catalog.value().minimap.x == Approx(0.874f));
    REQUIRE(catalog.value().minimap.y == Approx(0.00995f));
    REQUIRE(catalog.value().minimap.width == Approx(0.112f));
    REQUIRE(catalog.value().minimap.height == Approx(0.16f));
    REQUIRE(catalog.value().minimap.padding == Approx(0.035f));
    REQUIRE(catalog.value().icon_types.size() == 1);
    const JcGuiMapIconType &type = catalog.value().icon_types[0];
    REQUIRE(type.index == 176);
    REQUIRE(type.name == "icon_objective");
    REQUIRE(type.display_name == "icon_objective");
    REQUIRE(type.texture == "gui\\pda_icon_objective.dds");
    REQUIRE(type.half_width == Approx(0.02429f));
    REQUIRE(type.half_height == Approx(0.01862f));
    REQUIRE(type.flag_a == 1);
    REQUIRE(type.flag_b == 1);
    REQUIRE(type.category == 2);
    REQUIRE(type.draw_order == Approx(-1.0f));
    REQUIRE_FALSE(type.starts_enabled); // authored int 0
    REQUIRE(catalog.value().find_icon_type("ICON_OBJECTIVE") != nullptr);
    REQUIRE(catalog.value().find_icon_type("absent") == nullptr);
    REQUIRE(catalog.value().find_object("cguiplayerhealth") != nullptr);
    REQUIRE(catalog.value().find_object("CGuiPlayerHealth")->assets.size() == 1);
    REQUIRE(catalog.value().find_object("CGuiPlayerHealth")->assets[0].path ==
            "gui/hud/hud_health_bar.dds");
    REQUIRE(catalog.value().objects.size() == 3);
}

TEST_CASE("gui hud forwards raw property errors", "[hud][hud_plan]") {
    const Bytes garbage{0xFF, 0xFF, 0xFF};
    const JCResult<JcGuiHudCatalog> catalog = jc_parse_gui_hud(garbage, "gui_pc.bl");
    REQUIRE_FALSE(catalog.has_value());
    REQUIRE(catalog.error().code == JCErrorCode::malformed);
    REQUIRE(catalog.error().source == "gui_pc.bl");
}

// --- element table ------------------------------------------------------------------

TEST_CASE("element table covers every element id", "[hud][hud_plan]") {
    const std::vector<JcHudElement> &table = jc_hud_element_table();
    REQUIRE(table.size() == static_cast<std::size_t>(JcHudElementId::count));
    std::vector<std::string> names;
    std::size_t decoded_rects = 0;
    for (std::size_t i = 0; i < table.size(); ++i) {
        const JcHudElement &row = table[i];
        REQUIRE(static_cast<std::size_t>(row.id) == i); // enum order
        REQUIRE(row.name == jc_hud_element_name(row.id));
        names.push_back(row.name);
        // Every field carries evidence when it is not a plain native default.
        if (row.rect_provenance == JcHudProvenance::decoded) {
            REQUIRE(row.rect_source != JcHudRectSource::none);
            REQUIRE_FALSE(row.rect_evidence.empty());
            ++decoded_rects;
        }
        if (row.font_provenance == JcHudProvenance::decoded) {
            REQUIRE_FALSE(row.font.empty());
            REQUIRE_FALSE(row.font_evidence.empty());
        }
        if (row.font_provenance == JcHudProvenance::native && !row.font.empty()) {
            REQUIRE_FALSE(row.font_evidence.empty());
        }
        for (const JcHudArtRef &ref : row.art) {
            REQUIRE_FALSE(ref.name.empty());
            REQUIRE_FALSE(ref.evidence.empty());
        }
    }
    std::sort(names.begin(), names.end());
    REQUIRE(std::adjacent_find(names.begin(), names.end()) == names.end());
    // Nine rows name a decoded layout source; eleven stay native.
    REQUIRE(decoded_rects == 9);
}

TEST_CASE("element table never invents a rect for native rows", "[hud][hud_plan]") {
    const std::vector<JcHudElement> &table = jc_hud_element_table();
    const auto find = [&table](JcHudElementId id) -> const JcHudElement & {
        return table[static_cast<std::size_t>(id)];
    };
    // Mission banners and the flight read-out have no decoded rect: native
    // composition only, and no number is stored in the row.
    for (const JcHudElementId id :
         {JcHudElementId::mission_banner, JcHudElementId::flight_telemetry,
          JcHudElementId::relations, JcHudElementId::aim}) {
        REQUIRE(find(id).rect_source == JcHudRectSource::none);
        REQUIRE(find(id).rect_provenance == JcHudProvenance::native);
    }
    // The objective card carries the decoded 3.0 s auto-hide.
    REQUIRE(find(JcHudElementId::objective_panel).flags == kJcHudFlagObjectiveAutoHide);
    REQUIRE(kObjectiveAutoHideSeconds == Approx(3.0));
    REQUIRE(kObjectiveAutoHideDurationId0 != kObjectiveAutoHideDurationId1);
    // The minimap and altitude rows name the decoded normalized rects.
    REQUIRE(find(JcHudElementId::minimap).rect_source == JcHudRectSource::minimap_norm);
    REQUIRE(find(JcHudElementId::altimeter).rect_source == JcHudRectSource::altitude_norm);
    // The subtitle font is a labelled native choice, never decoded.
    REQUIRE(find(JcHudElementId::subtitle).font_provenance == JcHudProvenance::native);
}

TEST_CASE("art resolution dedupes names and marks placeholders", "[hud][hud_plan]") {
    std::vector<JcHudElement> elements(2);
    elements[0].id = JcHudElementId::combat_panel;
    elements[0].art.push_back(
        JcHudArtRef{"a.dds", JcHudArtKind::panel, JcHudProvenance::decoded, "e"});
    elements[0].art.push_back(
        JcHudArtRef{"b.dds", JcHudArtKind::icon, JcHudProvenance::decoded, "e"});
    elements[1].id = JcHudElementId::minimap;
    elements[1].art.push_back(
        JcHudArtRef{"a.dds", JcHudArtKind::panel, JcHudProvenance::decoded, "e"});
    elements[1].art.push_back(
        JcHudArtRef{"c.dds", JcHudArtKind::texture, JcHudProvenance::native, "e"});
    const auto lookup = [](std::string_view name) {
        if (name == "a.dds") {
            return JcHudArtStatus::present;
        }
        if (name == "b.dds") {
            return JcHudArtStatus::decode_failed;
        }
        return JcHudArtStatus::missing;
    };
    const std::vector<JcHudArtResolution> resolved = jc_resolve_hud_art(elements, lookup);
    REQUIRE(resolved.size() == 3);
    REQUIRE(resolved[0].name == "a.dds");
    REQUIRE(resolved[0].status == JcHudArtStatus::present);
    REQUIRE_FALSE(resolved[0].placeholder);
    REQUIRE(resolved[0].elements.size() == 2);
    REQUIRE(resolved[0].elements[0] == JcHudElementId::combat_panel);
    REQUIRE(resolved[0].elements[1] == JcHudElementId::minimap);
    REQUIRE(resolved[1].name == "b.dds");
    REQUIRE(resolved[1].status == JcHudArtStatus::decode_failed);
    REQUIRE(resolved[1].placeholder);
    REQUIRE(resolved[2].name == "c.dds");
    REQUIRE(resolved[2].status == JcHudArtStatus::missing);
    REQUIRE(resolved[2].placeholder);
    // A null lookup resolves everything as missing (never a crash).
    const std::vector<JcHudArtResolution> unresolved = jc_resolve_hud_art(elements, nullptr);
    REQUIRE(unresolved.size() == 3);
    for (const JcHudArtResolution &resolution : unresolved) {
        REQUIRE(resolution.status == JcHudArtStatus::missing);
        REQUIRE(resolution.placeholder);
    }
}

// --- plan determinism -----------------------------------------------------------------

TEST_CASE("hud plan is deterministic and hash-sensitive", "[hud][hud_plan]") {
    const JcHudPlan empty = jc_build_hud_plan(nullptr, nullptr, nullptr);
    const JcHudPlan empty_again = jc_build_hud_plan(nullptr, nullptr, nullptr);
    REQUIRE(empty.hash == empty_again.hash);
    REQUIRE(empty.hash == jc_hud_plan_hash(empty));
    REQUIRE_FALSE(empty.gui_decoded);
    REQUIRE_FALSE(empty.font_present[0]);
    REQUIRE_FALSE(empty.font_present[1]);
    REQUIRE(empty.elements.size() == static_cast<std::size_t>(JcHudElementId::count));

    // Different catalog -> different hash.
    JcGuiHudCatalog catalog;
    catalog.minimap = JcGuiMiniMapLayout{0.874f, 0.00995f, 0.112f, 0.16f, 0.035f, true};
    JcGuiMapIconType icon;
    icon.index = 176;
    icon.name = "icon_objective";
    icon.texture = "gui\\pda_icon_objective.dds";
    icon.half_width = 0.02429f;
    icon.half_height = 0.01862f;
    catalog.icon_types.push_back(icon);
    catalog.objects.push_back(JcGuiHudObject{"CGuiMiniMap", "CGuiMiniMap1", {}});
    const JcHudPlan with_gui = jc_build_hud_plan(&catalog, nullptr, nullptr);
    REQUIRE(with_gui.hash != empty.hash);
    REQUIRE(with_gui.gui_decoded);
    REQUIRE(with_gui.icon_types.size() == 1);

    // A parsed font changes the hash and sets the presence flag.
    JCResult<JcHudFont> font =
        jc_parse_hud_font(abc_font(5, 24.0f, 0.0f, 0.0f, 0.0f, {65}, {{0, 0, 0, 0}, {1, 2, 3, 4}}),
                          "font_hud_medium.abc");
    REQUIRE(font.has_value());
    const JcHudPlan with_font = jc_build_hud_plan(&catalog, &font.value(), nullptr);
    REQUIRE(with_font.font_present[0]);
    REQUIRE_FALSE(with_font.font_present[1]);
    REQUIRE(with_font.hash != with_gui.hash);

    // Identical inputs rebuild the identical hash (no hidden state).
    const JcHudPlan with_font_again = jc_build_hud_plan(&catalog, &font.value(), nullptr);
    REQUIRE(with_font_again.hash == with_font.hash);
}

TEST_CASE("hud plan keeps shipped record order", "[hud][hud_plan]") {
    JcGuiHudCatalog catalog;
    for (int i = 0; i < 3; ++i) {
        JcGuiMapIconType icon;
        icon.index = 170 + i;
        icon.name = "icon_" + std::to_string(i);
        catalog.icon_types.push_back(icon);
    }
    catalog.objects.push_back(JcGuiHudObject{"First", "", {}});
    catalog.objects.push_back(JcGuiHudObject{"Second", "", {}});
    const JcHudPlan plan = jc_build_hud_plan(&catalog, nullptr, nullptr);
    REQUIRE(plan.icon_types.size() == 3);
    REQUIRE(plan.icon_types[0].index == 170);
    REQUIRE(plan.icon_types[2].index == 172);
    REQUIRE(plan.gui_objects[0].class_name == "First");
    REQUIRE(plan.gui_objects[1].class_name == "Second");
}

// --- corpus census (opt-in) ---------------------------------------------------------

TEST_CASE("corpus: HUD records and art resolve when JC_GAME_ROOT is set", "[hud][corpus]") {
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

    // One pass over the SARC entry tables: lowercase basename -> first match
    // (the content resolver's first-match rule).
    std::map<std::string, SarcMatch> entries;
    std::size_t entry_count = 0;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> sarc = reader.list_sarc(record);
        if (!sarc) {
            continue;
        }
        for (const SarcEntry &entry : sarc.value()) {
            ++entry_count;
            const std::string name = entry.name;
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

    const auto read_named = [&](std::string_view name) -> std::optional<std::vector<std::uint8_t>> {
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
    const auto dds_size = [&](std::string_view name) -> std::array<std::uint32_t, 2> {
        const std::optional<std::vector<std::uint8_t>> bytes = read_named(name);
        if (!bytes.has_value()) {
            return {0, 0};
        }
        const std::span<const std::uint8_t> span(bytes->data(), bytes->size());
        const JCResult<Texture> texture = jc_decode_image(span, std::string(name));
        if (!texture.has_value() || texture.value().levels.empty()) {
            return {0, 0};
        }
        return {texture.value().levels[0].width, texture.value().levels[0].height};
    };

    // gui_pc.bl: the decoded HUD object graph.
    const std::optional<std::vector<std::uint8_t>> gui_bytes = read_named("gui_pc.bl");
    REQUIRE(gui_bytes.has_value());
    const JCResult<JcGuiHudCatalog> catalog_result = jc_parse_gui_hud(
        std::span<const std::uint8_t>(gui_bytes->data(), gui_bytes->size()), "gui_pc.bl");
    REQUIRE(catalog_result.has_value());
    const JcGuiHudCatalog &catalog = catalog_result.value();
    CHECK(catalog.minimap.x == Approx(0.874f));
    CHECK(catalog.minimap.y == Approx(0.00995f));
    CHECK(catalog.minimap.width == Approx(0.112f));
    CHECK(catalog.minimap.height == Approx(0.16f));
    CHECK(catalog.minimap.padding == Approx(0.035f));
    CHECK(catalog.icon_types.size() == 25);
    for (const JcGuiMapIconType &type : catalog.icon_types) {
        CHECK(type.index >= 160);
        CHECK(type.index <= 179);
        CHECK_FALSE(type.texture.empty());
    }
    const JcGuiMapIconType *objective = catalog.find_icon_type("icon_objective");
    REQUIRE(objective != nullptr);
    CHECK(objective->index == 176);
    CHECK(objective->half_width == Approx(0.02429f));
    CHECK(objective->half_height == Approx(0.01862f));
    CHECK(objective->texture.find("pda_icon_objective.dds") != std::string::npos);

    // The HUD object classes of the shipped file.
    for (const char *class_name :
         {"CGuiMiniMap", "CGuiMapIconType", "CGuiPlayerHealth", "CGuiAltitudeMeter",
          "CGuiRelations", "CGuiSubtitleText", "CGuiEquipObject", "CGuiObjectiveInfo", "CGuiAim",
          "CGuiZone", "CGuiSafeHouseInfo", "CGuiHitIndicator"}) {
        CHECK(catalog.find_object(class_name) != nullptr);
    }

    // Art census over every asset-like reference in gui_pc.bl (unique paths).
    std::vector<std::string> unique_refs;
    for (const JcGuiHudObject &object : catalog.objects) {
        for (const JcGuiAssetRef &asset : object.assets) {
            if (std::find(unique_refs.begin(), unique_refs.end(), asset.path) ==
                unique_refs.end()) {
                unique_refs.push_back(asset.path);
            }
        }
    }
    std::size_t present = 0;
    std::vector<std::string> missing;
    for (const std::string &path : unique_refs) {
        if (exists(path)) {
            ++present;
        } else {
            missing.push_back(path);
        }
    }
    INFO("gui_pc.bl art refs: " << unique_refs.size() << ", present " << present << ", missing "
                                << missing.size());
    for (const std::string &path : missing) {
        INFO("missing: " << path);
    }
    CHECK(unique_refs.size() == 82);
    CHECK(present == 55);
    CHECK(missing.size() == 27);
    CHECK_FALSE(exists("hud_province_map.dds"));
    CHECK_FALSE(exists("font_hud_large.dds"));
    CHECK_FALSE(exists("aim_new_cross.dds"));
    CHECK(exists("font_hud_medium.dds"));
    CHECK(exists("font_pda_small.dds"));
    CHECK(exists("hud_minimap_mask.dds"));

    // Icon atlas: every authored icon texture resolves.
    std::size_t icon_present = 0;
    for (const JcGuiMapIconType &type : catalog.icon_types) {
        if (exists(type.texture)) {
            ++icon_present;
        }
    }
    CHECK(icon_present == catalog.icon_types.size());

    // Font metrics + atlas dimensions.
    struct FontTarget {
        const char *name;
        float line_height;
        std::uint32_t declared;
        std::size_t size;
        std::uint32_t atlas_width;
        std::uint32_t atlas_height;
        std::size_t out_of_range;
    };
    const FontTarget font_targets[] = {
        {"font_hud_medium.abc", 24.0f, 294, 7696, 256, 512, 4},
        {"font_pda_small.abc", 16.0f, 290, 7592, 256, 256, 0},
    };
    for (const FontTarget &target : font_targets) {
        const std::optional<std::vector<std::uint8_t>> metrics = read_named(target.name);
        REQUIRE(metrics.has_value());
        const JCResult<JcHudFont> font = jc_parse_hud_font(
            std::span<const std::uint8_t>(metrics->data(), metrics->size()), target.name);
        REQUIRE(font.has_value());
        CHECK(font.value().version == 5);
        CHECK(font.value().line_height == Approx(target.line_height));
        CHECK(font.value().declared_glyphs == target.declared);
        CHECK(font.value().record_count == target.declared + 1);
        CHECK(font.value().metrics_size == target.size);
        CHECK(font.value().out_of_range_uv_count() == target.out_of_range);
        std::string atlas_name(target.name);
        atlas_name.replace(atlas_name.size() - 4, 4, ".dds");
        const std::array<std::uint32_t, 2> size = dds_size(atlas_name);
        CHECK(size[0] == target.atlas_width);
        CHECK(size[1] == target.atlas_height);
        INFO(target.name << ": atlas " << size[0] << "x" << size[1] << ", glyphs "
                         << font.value().declared_glyphs << ", line " << font.value().line_height);
    }

    // Element-table art census through the same resolution helper.
    const std::vector<JcHudArtResolution> resolved =
        jc_resolve_hud_art(jc_hud_element_table(), [&](std::string_view name) {
        return exists(name) ? JcHudArtStatus::present : JcHudArtStatus::missing;
    });
    std::size_t resolved_present = 0;
    std::size_t resolved_missing = 0;
    for (const JcHudArtResolution &resolution : resolved) {
        if (resolution.status == JcHudArtStatus::present) {
            ++resolved_present;
        } else {
            ++resolved_missing;
            INFO("element art missing: " << resolution.name);
        }
    }
    INFO("element art: " << resolved.size() << " refs (" << resolved_present << " present, "
                         << resolved_missing << " missing)");
    CHECK(resolved.size() == 34);
    CHECK(resolved_present == 25);
    CHECK(resolved_missing == 9);

    // Plan determinism over the real records.
    const JcHudFont *hud_font = nullptr;
    JcHudFont parsed_hud_font;
    if (const std::optional<std::vector<std::uint8_t>> metrics = read_named("font_hud_medium.abc");
        metrics.has_value()) {
        JCResult<JcHudFont> font = jc_parse_hud_font(
            std::span<const std::uint8_t>(metrics->data(), metrics->size()), "font_hud_medium.abc");
        REQUIRE(font.has_value());
        const std::array<std::uint32_t, 2> size = dds_size("font_hud_medium.dds");
        jc_hud_font_set_atlas_size(font.value(), size[0], size[1]);
        parsed_hud_font = std::move(font).value();
        hud_font = &parsed_hud_font;
    }
    const JcHudPlan plan = jc_build_hud_plan(&catalog, hud_font, nullptr);
    const JcHudPlan plan_again = jc_build_hud_plan(&catalog, hud_font, nullptr);
    CHECK(plan.hash == plan_again.hash);
    CHECK(plan.hash == jc_hud_plan_hash(plan));
    CHECK(plan.gui_decoded);
    CHECK(plan.font_present[0]);
    CHECK_FALSE(plan.font_present[1]);
    INFO("corpus plan hash: " << plan.hash);
}
