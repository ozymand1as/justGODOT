#pragma once

#include "runtime/hud_plan.hpp"

#include <godot_cpp/classes/font_file.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/rect2.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstdint>

namespace just_godot {
class JCGameContent;
}

namespace godot {

// ---------------------------------------------------------------------------
// HUD art bridge (docs/playability-plan.md W9.1): turns the pure HUD data/art
// plan (just_godot::JcHudPlan, src/runtime/hud_plan.hpp) plus the shipped
// content service into Godot data and resources for the W9.2 HUD nodes.
//
// Two report builders shared by JCGameBridge and JCHudArt:
//  - jc_hud_plan_report: the element table (provenance per field), the decoded
//    gui_pc.bl records (minimap layout, 25 CGuiMapIconType records, GUI object
//    asset references), the parsed `.abc` font metrics, and the art resolution
//    dispositions (present / missing / decode_failed, placeholder policy) with
//    the canonical plan hash. Works without content (pure table only).
//  - jc_hud_art_report: decodes every referenced HUD texture and font through
//    the content service into ImageTextures and bitmap FontFiles; a missing or
//    undecodable entry becomes a labelled placeholder texture (never a crash,
//    never invented pixels).
//
// Provenance: decoded art keeps its shipped pixels; placeholders are
// `fallback` diagnostic markers with resource meta "provenance" = "fallback".
// No original art is ever synthesised.
//
// MAIN THREAD ONLY for every resource-creating path (ImageTexture/FontFile,
// plan section 13.2); headless-safe (Godot's dummy renderer accepts resource
// creation). The pure plan builder itself is engine-independent.
// ---------------------------------------------------------------------------

// The W9.1 plan report Dictionary. `content` may be null: the report then
// carries the pure element table with empty decoded records and every art
// reference unresolved (missing). Field order is fixed:
//   hash, element_count, elements, icon_type_count, icon_types, font_count,
//   fonts, gui, content, art, census, provenance
// (shapes documented in hud_art_bridge.cpp).
Dictionary jc_hud_plan_report(just_godot::JCGameContent *content);

// The W9.1 art resources Dictionary. `content` may be null: no texture or
// font is built and the disposition is "skipped". Fixed field order:
//   disposition, content, hash, texture_count, textures, font_count, fonts,
//   placeholder_count, placeholders, decode_failed, census, error
Dictionary jc_hud_art_report(just_godot::JCGameContent *content);

// The W9.4 minimap report Dictionary: the draw-ordered icon type table (decoded
// CGuiMapIconType fields + native role), the marker category policy, the raster
// source stack with the decoded world bounds, the art presence census, one
// composed frame from `snapshot` (all keys optional: viewport, player position/
// velocity, heading, hspeed, dt, zoom_z, orientation, markers, native actor/
// vehicle marker opt-ins) and the C5 world-data bake (requested with
// snapshot "bake": true; sources are the GlobalHeights content record,
// "island" for jun<island>.rds, optional "water" PackedByteArray with
// water_width/water_height, "footprints" Array of {position|[x,z], half_x,
// half_z, rotation}, "tiles_x"/"tiles_y" for the camera-relative window and
// "bake_pixels" to include the RGBA bytes). Fixed field order:
//   hash, content, icon_type_count, icons, categories, raster, bake, art,
//   icon_art_present, provenance, frame, error
// Works without content (empty icon table, fixed tables only).
Dictionary jc_minimap_report(just_godot::JCGameContent *content, const Dictionary &snapshot);

// Godot-facing HUD art helpers. The class owns no state: every method is a
// pure conversion or a main-thread resource construction.
class JCHudArt : public RefCounted {
    GDCLASS(JCHudArt, RefCounted)

protected:
    static void _bind_methods();

public:
    // The pure plan report (no content service): the element table, provenance
    // and the canonical hash. Same shape as jc_hud_plan_report(nullptr).
    static Dictionary plan_report();

    // Builds a bitmap FontFile from one decoded `.abc` metrics table and its
    // glyph atlas texture. The .abc supplies the glyph UV rects, bearings and
    // ink sizes (decoded); the atlas size comes from the texture; the pen
    // advance (ink width + 1) and the baseline rule (ink bottom on the
    // baseline, ascent = line height) are labelled native because the file has
    // no advance or baseline word. UVs outside [0, 1] (four authored
    // font_hud_medium rows) are clamped at this resource boundary only.
    // Returns a Dictionary:
    //   disposition: "ok" or "error"
    //   font: FontFile on success, null otherwise
    //   source_name, line_height, glyphs, clamped, atlas_width, atlas_height
    //   error: empty on success, else the reason string
    static Dictionary font_from_metrics(const Ref<Texture2D> &atlas, const PackedByteArray &metrics,
                                        const String &source_name);

    // Returns an AtlasTexture over `region` when the region has area and the
    // atlas is valid; otherwise returns `atlas` unchanged (null included).
    static Ref<Texture2D> atlas_texture(const Ref<Texture2D> &atlas, const Rect2 &region);

    // Deterministic labelled placeholder: a solid `colour` fill with a
    // contrasting 1-pixel border. Dimensions clamp to [1, 4096]. The texture
    // carries meta "provenance" = "fallback" and is never presented as
    // original art.
    static Ref<ImageTexture> placeholder_texture(int64_t width, int64_t height,
                                                 const Color &colour);
};

} // namespace godot
