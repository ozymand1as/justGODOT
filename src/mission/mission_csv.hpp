#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// Mission CSV text table reader (docs/decoding-reference.md section 8.1).
//
// Each mission `.bl` ships beside it a same-base `.csv` text table that carries
// the localized strings the mission references by key. A row wraps every field
// in `#D#` and separates fields with `#D#,#D#`:
//
//   #D#key#D#,#D#English#D#,#D#<other languages>#D#...
//
// The English column (the second `#D#`-wrapped field) is the text the mission
// shows; later columns are other languages and are not decoded here. The marker
// `#D#`, not the comma, is the field delimiter, because English dialogue
// contains bare commas (docs section 8.1; jcause evidence).
//
// Keys are authored lowercase in the CSV (e.g. `objective_m01_1_a`) while the
// `.bl` objective/dialog keys are upper-case (e.g. `OBJECTIVE_M01_1_a`), so
// MissionCsvTable::find matches case-insensitively on ASCII. The shipped keys
// are stored verbatim; nothing is rewritten.
//
// The parse is deliberately lenient: a row that does not yield at least two
// `#D#`-wrapped fields, an empty key, or an empty English text is skipped, so a
// partially malformed table still decodes every valid row. There is no failure
// value: any byte sequence produces a (possibly empty) table. Pure CPU: no Godot
// types, no engine state, no hidden globals, no file access.

// One decoded mission CSV text table. `entries` holds the key -> English text
// pairs in file order, verbatim as authored. `find` performs an ASCII
// case-insensitive lookup and returns the first match, so a `.bl` upper-case
// key resolves against the lower-case CSV key.
struct MissionCsvTable {
    std::vector<std::pair<std::string, std::string>> entries;

    // First entry whose key equals `key` under ASCII case-insensitive
    // comparison; nullptr when no entry matches. Never invents a value.
    const std::string *find(std::string_view key) const noexcept;

    // Resolved English text for `key` (case-insensitive, first match), or an
    // empty string when the table has no entry. Additive convenience over
    // find(): callers that need to distinguish a miss from an empty authored
    // value use find() directly.
    std::string text_or_empty(std::string_view key) const;

    // Number of decoded entries.
    std::size_t size() const noexcept { return entries.size(); }

    // True when no valid row was decoded.
    bool empty() const noexcept { return entries.empty(); }
};

// Parses a complete mission CSV payload. Input: `bytes` is the whole `.csv`
// entry; a leading UTF-8 byte-order mark is ignored. Output: a MissionCsvTable
// with one entry per valid `#D#key#D#,#D#English#D#` row, in file order; empty
// or all-malformed input yields an empty table. This function does not fail.
MissionCsvTable jc_parse_mission_csv(std::span<const std::uint8_t> bytes);

} // namespace just_godot
