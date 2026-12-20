#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// HUD data/art plan (docs/playability-plan.md W9.1; the HUD + minimap
// evidence of docs/decoding-reference.md section 6).
//
// The plan is one deterministic, provenance-labelled table of HUD elements
// (element id -> rect source, font, text slot, art references, flags) plus
// the decoded HUD records that feed it:
//  - the shipped `gui_pc.bl` HUD object graph (CGuiMiniMap layout, the 25
//    CGuiMapIconType records, and every GUI object's class/display name and
//    asset-path string references), parsed with the Raw Property reader;
//  - the shipped `.abc` bitmap-font metric tables (font_hud_medium,
//    font_pda_small) with their atlas texture names.
//
// Provenance (plan section 1.3 vocabulary), per field:
//  - `decoded`: the value comes from a decoded source and the evidence string
//    cites it (decoding-reference section, or the shipped gui_pc.bl object /
//    property id).
//  - `native`: a deliberate interpretation of decoded text that does not fix
//    the value (geometry conventions, slot assignments, the subtitle font
//    choice, the pen advance). Every native field is named at its row and is
//    kept A/B switchable by the render layer.
//  - `unknown`: a value that is shipped but whose meaning is undecoded; it is
//    carried verbatim and never feeds behaviour.
//  - `missing`: the referenced art/font is not present in the installation.
//    The consumer builds a labelled placeholder; nothing is invented.
//
// No layout number is stored in an element row: an element names the decoded
// layout source (the hud_layout panel rects, the normalized minimap/altitude
// rects, the compass glyph factors or the full-screen fade) and the render
// layer reads it from hud_layout.hpp. Rows with no decoded rect say so.
//
// Guarantees:
//  - Pure C++, engine-independent: no Godot types, no wall clock, no hidden
//    globals, no hash-container iteration order. Every function is a pure
//    function over its arguments.
//  - Determinism: identical inputs produce identical plans and an identical
//    canonical hash (FNV-1a over a fixed field order; plan section 9.3).
//  - Bounded: the .abc parser rejects truncated/oversized tables with
//    structured errors; the gui_pc.bl parser inherits the Raw Property caps.
//
// Single-threaded, reentrant.

namespace just_godot {

// --- provenance ---------------------------------------------------------------

enum class JcHudProvenance : std::uint8_t {
    decoded = 0,
    native = 1,
    unknown = 2,
    missing = 3,
};

// Stable lowercase name ("decoded", "native", "unknown", "missing").
const char *jc_hud_provenance_name(JcHudProvenance provenance) noexcept;

// --- .abc bitmap font metrics (decoded format) ---------------------------------

// One 24-byte glyph record, fields kept verbatim:
//   f32 u0, v0, u1, v1  normalized atlas rectangle
//   i16 bearing        signed left bearing
//   u16 width, height  ink pixel size inside the rectangle
//   u16 aux            pad word (0 for real glyphs, 38 on the sentinel)
// There is no advance word and no kerning table (a decoded negative: the
// +20 word is the ink height, not an advance).
struct JcHudFontGlyph {
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 0.0f;
    float v1 = 0.0f;
    std::int16_t bearing = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t aux = 0;
};

// One parsed `.abc`: the 24-byte header (version 5), the sparse char-code
// table and the n+1 glyph records (record 0 is the sentinel; char_codes[i]
// uses glyphs[i+1]). `metrics_fnv1a64`/`metrics_size` identify the exact
// shipped bytes; `atlas_width`/`atlas_height` stay 0 until the matching DDS
// is decoded and set through jc_hud_font_set_atlas_size (the .abc does not
// carry the atlas size).
struct JcHudFont {
    std::string source_name;
    std::uint32_t version = 0;
    float line_height = 0.0f;
    float field1 = 0.0f;
    float field2 = 0.0f;
    float field3 = 0.0f;
    std::uint32_t declared_glyphs = 0;
    std::uint32_t record_count = 0;
    std::vector<std::uint16_t> char_codes;
    std::vector<JcHudFontGlyph> glyphs;
    std::uint32_t atlas_width = 0;
    std::uint32_t atlas_height = 0;
    std::uint64_t metrics_fnv1a64 = 0;
    std::size_t metrics_size = 0;

    // The glyph for one char code, sentinel-aware (nullptr when the code is
    // not in the char-code table).
    const JcHudFontGlyph *glyph(std::uint16_t code) const noexcept;
    // Number of drawn glyph records (record 0 is the sentinel and is not
    // counted) whose normalized rectangle leaves [0, 1] on some axis. The
    // shipped font_hud_medium has 4 authored rows past v = 1.0. Carried as
    // decoded authored data; clamping is a consumer policy, never applied
    // here.
    std::size_t out_of_range_uv_count() const noexcept;
    // Width of `text` with the native pen rule: ink width per glyph plus
    // `tracking` pixels between drawn glyphs (no advance word exists; missing
    // codes are skipped, never invented).
    std::uint32_t text_width(std::string_view text, std::uint32_t tracking = 0) const noexcept;
};

// Parses one `.abc` metrics table. Inputs: the complete entry bytes and a
// source label. Outputs: JCResult with the font. Errors (malformed): shorter
// than the 28-byte header, version != 5, glyph count 0 or above the cap
// (4096), a truncated char-code table, a record count that is not
// glyph_count + 1, or truncated glyph records. Every error names the source
// and the offending value.
JCResult<JcHudFont> jc_parse_hud_font(std::span<const std::uint8_t> bytes,
                                      std::string_view source_name);

// Stores the decoded atlas dimensions (from the matching DDS) on the font.
// Zero dimensions clear them. Pure data; no image is read here.
void jc_hud_font_set_atlas_size(JcHudFont &font, std::uint32_t width,
                                std::uint32_t height) noexcept;

// --- gui_pc.bl HUD records (decoded) -------------------------------------------

// One asset-path string reference carried by a GUI object: the hashed
// property id exactly as shipped plus the authored path text. The id -> role
// mapping is only decoded where a comment says so; otherwise the id stays
// opaque and the path is reported verbatim.
struct JcGuiAssetRef {
    std::uint32_t property_id = 0;
    std::string path;
};

// One GUI object root: its authored class name (property 0xef911d14), its
// authored display name (0xb8fbd88e) and every asset-like string reference
// (a Bytes variant whose text ends in .dds / .abc / .bl, case-insensitive).
// Roots without a class name (tag-only nodes) are not objects and are skipped.
struct JcGuiHudObject {
    std::string class_name;
    std::string display_name;
    std::vector<JcGuiAssetRef> assets;
};

// CGuiMiniMap layout (properties x 0x00ba075a, y 0x400eaabb, w 0x2e98b2db,
// h 0x82b1a7e9, padding 0x038e47f9; decoded in decoding-reference 6.1).
struct JcGuiMiniMapLayout {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float padding = 0.0f;
    bool decoded = false;
};

// One CGuiMapIconType record (decoded field ids documented in
// decoding-reference 6.1 and the remaster gui_map reader). `index` is the
// authored icon-type index (160..179 in the shipped file; several records may
// share an index). Flags are carried verbatim: their exact meaning is
// undecoded, never guessed as booleans.
struct JcGuiMapIconType {
    int index = -1;
    std::string name;
    std::string display_name;
    std::string texture;
    float half_width = 0.0f;
    float half_height = 0.0f;
    int flag_a = 0;
    int flag_b = 0;
    int category = 0;
    float offset = 0.0f;
    float draw_order = 0.0f;
    bool starts_enabled = true;
};

// The decoded HUD records of one gui_pc.bl image. Vector order is shipped root
// order (no container iteration).
struct JcGuiHudCatalog {
    JcGuiMiniMapLayout minimap;
    std::vector<JcGuiMapIconType> icon_types;
    std::vector<JcGuiHudObject> objects;

    // First icon type whose authored name or display name matches (ASCII
    // case-insensitive), or nullptr.
    const JcGuiMapIconType *find_icon_type(std::string_view name) const noexcept;
    // First object with this exact class name (ASCII case-insensitive), or
    // nullptr.
    const JcGuiHudObject *find_object(std::string_view class_name) const noexcept;
};

// Parses the HUD records of one gui_pc.bl image through the Raw Property
// reader. Inputs: the complete entry bytes. Outputs: JCResult with the
// catalog. Errors (malformed): the Raw Property reader's structured errors
// (forwarded verbatim with the source label). Unknown classes and property
// ids are ignored, never invented.
JCResult<JcGuiHudCatalog> jc_parse_gui_hud(std::span<const std::uint8_t> bytes,
                                           std::string_view source_name = "gui_pc.bl");

// --- element table ------------------------------------------------------------

// HUD elements the W9.2 node layer renders. Stable ids; extend at the end.
enum class JcHudElementId : std::uint8_t {
    minimap = 0,
    minimap_background = 1,
    minimap_raster = 2,
    map_icon = 3,
    compass = 4,
    altimeter = 5,
    objective_panel = 6,
    combat_panel = 7,
    action_panel = 8,
    subtitle = 9,
    info_text = 10,
    relations = 11,
    safehouse_info = 12,
    equip_panel = 13,
    aim = 14,
    zone_text = 15,
    hit_indicator = 16,
    mission_banner = 17,
    flight_telemetry = 18,
    blackscreen = 19,
    count = 20,
};

const char *jc_hud_element_name(JcHudElementId id) noexcept;

// Art categories. The shipped "icon atlas" is a name-keyed set of individual
// DDS files (25 CGuiMapIconType records), not a packed atlas; no pack is
// decoded, so none is invented.
enum class JcHudArtKind : std::uint8_t {
    texture = 0,      // a plain shipped texture
    icon = 1,         // a map-icon texture
    font_atlas = 2,   // a bitmap-font glyph atlas
    font_metrics = 3, // the matching .abc metric table
    panel = 4,        // a HUD panel/background texture
};

const char *jc_hud_art_kind_name(JcHudArtKind kind) noexcept;

// The text a row owns (W9.3 fills it). Slot names are stable strings.
enum class JcHudTextSlot : std::uint8_t {
    none = 0,
    objective = 1,
    subtitle = 2,
    dialogue = 3,
    prompt = 4,
    health = 5,
    map_label = 6,
    zone = 7,
    mission_notice = 8,
    flight_telemetry = 9,
};

const char *jc_hud_text_slot_name(JcHudTextSlot slot) noexcept;

// Which decoded layout source a row names. No numbers are duplicated in the
// element table: the render layer reads the source from hud_layout.hpp.
enum class JcHudRectSource : std::uint8_t {
    none = 0,         // no decoded rect: a native composition decides
    panel_action = 1, // hud_panels_640x360()/1280x720().action
    panel_subtitle = 2,
    panel_combat = 3,
    panel_objective = 4,
    minimap_norm = 5,     // kCguiMiniMapNormRect
    altitude_norm = 6,    // kCguiAltitudeMeterNormRect
    compass_factor = 7,   // kCompass*WFactor glyph sizes
    fullscreen = 8,       // full-rect overlay (decoded fade composition)
    icon_half_extent = 9, // CGuiMapIconType half extents (layout units)
};

const char *jc_hud_rect_source_name(JcHudRectSource source) noexcept;

// One art reference of an element. `evidence` cites the decoded source or
// names the native interpretation; empty only for a missing entry.
struct JcHudArtRef {
    std::string name;
    JcHudArtKind kind = JcHudArtKind::texture;
    JcHudProvenance provenance = JcHudProvenance::decoded;
    std::string evidence;
};

// One element row. `font` is an archive font family name ("" when none);
// `font_provenance` labels the assignment. Flags carry only decoded values.
struct JcHudElement {
    JcHudElementId id = JcHudElementId::minimap;
    std::string name;
    JcHudRectSource rect_source = JcHudRectSource::none;
    JcHudProvenance rect_provenance = JcHudProvenance::native;
    std::string rect_evidence;
    std::string font;
    JcHudProvenance font_provenance = JcHudProvenance::native;
    std::string font_evidence;
    JcHudTextSlot text_slot = JcHudTextSlot::none;
    JcHudProvenance text_provenance = JcHudProvenance::native;
    std::string text_evidence;
    std::vector<JcHudArtRef> art;
    std::uint32_t flags = 0;
};

// Flag bit 0: the objective card auto-hides after kObjectiveAutoHideSeconds.
// `decoded` (decoding-reference 6.6): the authored 3.0 s duration lives on the
// two hashed CGuiObjectiveInfo property ids below.
inline constexpr std::uint32_t kJcHudFlagObjectiveAutoHide = 1u << 0;
inline constexpr double kObjectiveAutoHideSeconds = 3.0;
inline constexpr std::uint32_t kObjectiveAutoHideDurationId0 = 0x2e718dbEu;
inline constexpr std::uint32_t kObjectiveAutoHideDurationId1 = 0x3ec76c8Fu;

// The fixed element table (one row per JcHudElementId below `count`, table
// order = enum order). Stable address; built once.
const std::vector<JcHudElement> &jc_hud_element_table();

// --- art resolution -----------------------------------------------------------

// Availability of one referenced art name, supplied by the caller (the Godot
// side resolves it through the content service; the pure layer never does).
enum class JcHudArtStatus : std::uint8_t {
    present = 0,
    missing = 1,
    decode_failed = 2,
};

const char *jc_hud_art_status_name(JcHudArtStatus status) noexcept;

// One resolved art name: the element rows that reference it (first-seen
// element order), the status and whether the consumer must build a labelled
// placeholder (status != present).
struct JcHudArtResolution {
    std::string name;
    JcHudArtKind kind = JcHudArtKind::texture;
    JcHudArtStatus status = JcHudArtStatus::missing;
    bool placeholder = true;
    std::vector<JcHudElementId> elements;
};

// Resolves every art name of `elements` through `lookup`, deduplicated by
// name in first-seen order. Deterministic: the result order follows the
// element table and each element's art order.
std::vector<JcHudArtResolution>
jc_resolve_hud_art(const std::vector<JcHudElement> &elements,
                   const std::function<JcHudArtStatus(std::string_view)> &lookup);

// --- assembled plan -------------------------------------------------------------

// The HUD plan: the fixed element table plus the decoded records available in
// this installation (catalog/fonts may be absent: the plan then reports the
// pure table with the corresponding presence flags false). `hash` is the
// canonical plan hash.
struct JcHudPlan {
    std::vector<JcHudElement> elements;
    bool gui_decoded = false;
    JcGuiMiniMapLayout minimap;
    std::vector<JcGuiMapIconType> icon_types;
    std::vector<JcGuiHudObject> gui_objects;
    // Index 0: font_hud_medium, index 1: font_pda_small. `font_present`
    // distinguishes an absent font from a parsed one (an empty JcHudFont
    // alone cannot).
    JcHudFont fonts[2];
    bool font_present[2] = {false, false};
    std::uint64_t hash = 0;
};

// Font family names, in JcHudPlan::fonts order.
inline constexpr const char *kJcHudFontNames[2] = {"font_hud_medium", "font_pda_small"};

// Builds the plan. Inputs: optional decoded catalog and fonts (nullptr when
// absent). The element table is always the full fixed table; decoded records
// are copied in shipped order. Deterministic: identical inputs produce an
// identical plan and hash.
JcHudPlan jc_build_hud_plan(const JcGuiHudCatalog *catalog, const JcHudFont *hud_font,
                            const JcHudFont *pda_small_font);

// Canonical FNV-1a hash of the plan over a fixed field order: every element
// row (id, rect source/provenance, font, text slot, flags, art refs), the
// minimap layout, every icon type record, every GUI object (class, display,
// asset ids/paths) and every parsed font (metrics FNV, size, line height,
// glyph/record counts, atlas size). Floats mix their IEEE-754 bit patterns;
// all inputs are finite by construction.
std::uint64_t jc_hud_plan_hash(const JcHudPlan &plan) noexcept;

} // namespace just_godot
