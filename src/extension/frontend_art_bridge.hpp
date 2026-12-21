#pragma once

#include "runtime/frontend_plan.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstdint>

namespace just_godot {
class JCGameContent;
}

namespace godot {

// ---------------------------------------------------------------------------
// Front-end bridge (docs/playability-plan.md W11.2/W11.5): turns the pure
// front-end plan (just_godot::JcFrontendPlan, src/runtime/frontend_plan.hpp)
// plus the shipped content service into Godot data and resources for the menu
// layer (godot/scripts/frontend_menu.gd).
//
// Three report builders shared by JCGameBridge:
//  - jc_frontend_plan_report: the nine page records (shipped anchors, titles,
//    hints, rows, action graph) with per-field provenance, the class census and
//    the canonical plan hash. Works without content (native fallbacks).
//  - jc_frontend_art_report: decodes the shipped front-end art and bitmap
//    fonts. Copy selection is the reference rule: among the shipped copies of
//    a name the largest decoded pixel area wins (ties keep archive order), and
//    the chosen record id/entry/payload size/decoded hashes are reported.
//    `.abc` copies are byte-identical, so the first match is deterministic.
//  - jc_frontend_navigate_report: one navigator event over the plan, with the
//    state Dictionary in and out (the bridge-exposed navigation state).
//
// Provenance: decoded art keeps its shipped pixels; a missing/undecodable entry
// stays absent and is listed in `missing` (never a synthetic texture). Native
// rows (Missions page, BACK rows, controls bindings) are labelled in the plan.
//
// MAIN THREAD ONLY for every resource-creating path (ImageTexture/FontFile,
// plan section 13.2); headless-safe (the dummy renderer accepts resource
// creation). The pure plan builder itself is engine-independent.
// ---------------------------------------------------------------------------

// The W11.2 plan report Dictionary. `content` may be null: the report then
// carries the nine pages with native fallbacks and no shipped strings. Fixed
// field order:
//   hash, content, layout_present, strings_present, page_count, pages,
//   census, class_counts, counts, missing_strings, error
Dictionary jc_frontend_plan_report(just_godot::JCGameContent *content);

// The W11.2 art resources Dictionary. `content` may be null: no texture or
// font is built and the disposition is "skipped". Fixed field order:
//   disposition, content, hash, texture_count, textures, font_count, fonts,
//   images, font_metrics, missing, note, error
Dictionary jc_frontend_art_report(just_godot::JCGameContent *content);

// One navigator event. `state` is a Dictionary {page, selected, slot_mode,
// quit}; `event` is a JcFrontendEvent name (up/down/left/right/accept/back);
// `dynamic_rows` is the runtime row count of a dynamic page. Fixed field order:
//   disposition, event, page, selected, slot_mode, action, handled, quit,
//   state, error
Dictionary jc_frontend_navigate_report(const Dictionary &state, const String &event,
                                       int64_t dynamic_rows);

// Godot-facing front-end helpers. The class owns no state.
class JCFrontendArt : public RefCounted {
    GDCLASS(JCFrontendArt, RefCounted)

protected:
    static void _bind_methods();

public:
    // The pure plan report (no content service): the nine pages with native
    // fallbacks and the canonical hash. Same shape as
    // jc_frontend_plan_report(nullptr).
    static Dictionary plan_report();

    // One navigator event over the pure plan (same shape as
    // jc_frontend_navigate_report).
    static Dictionary navigate(const Dictionary &state, const String &event,
                               int64_t dynamic_rows = 0);

    // Natural campaign order helper (W11.5 next-mission flow): the id after
    // `current` in natural order (wrapping), or "".
    static String next_mission(const PackedStringArray &mission_ids, const String &current);
};

} // namespace godot
