#include "mission/mission_csv.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

namespace {

// ASCII-lowercases one byte for case-insensitive key comparison. Only A-Z is
// folded; every other byte (digits, underscore, UTF-8 continuation bytes) is
// left exactly as shipped.
char ascii_lower(char character) {
    return (character >= 'A' && character <= 'Z') ? static_cast<char>(character + ('a' - 'A'))
                                                  : character;
}

// True when `a` and `b` are equal after ASCII-lowercasing both; lengths must
// match. Used so an upper-case `.bl` key resolves against the lower-case CSV
// key without rewriting either side.
bool ascii_iequal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t index = 0; index < a.size(); ++index) {
        if (ascii_lower(a[index]) != ascii_lower(b[index])) {
            return false;
        }
    }
    return true;
}

// Extracts every `#D#...#D#` segment from one line, in order. A field is the
// text between an opening `#D#` and the next `#D#`; the `,#D#` separators
// between wrapped fields are skipped because the scan resumes past each close
// marker. A trailing `#D#` with no following close yields no field, so a
// truncated row contributes only its complete fields.
std::vector<std::string> extract_hash_d_fields(std::string_view line) {
    std::vector<std::string> fields;
    std::size_t pos = 0;
    while (pos < line.size()) {
        const std::size_t open = line.find("#D#", pos);
        if (open == std::string_view::npos) {
            break;
        }
        const std::size_t start = open + 3;
        const std::size_t close = line.find("#D#", start);
        if (close == std::string_view::npos) {
            break;
        }
        fields.emplace_back(line.substr(start, close - start));
        pos = close + 3;
    }
    return fields;
}

} // namespace

const std::string *MissionCsvTable::find(std::string_view key) const noexcept {
    for (const auto &entry : entries) {
        if (ascii_iequal(entry.first, key)) {
            return &entry.second;
        }
    }
    return nullptr;
}

std::string MissionCsvTable::text_or_empty(std::string_view key) const {
    const std::string *found = find(key);
    return found != nullptr ? *found : std::string();
}

MissionCsvTable jc_parse_mission_csv(std::span<const std::uint8_t> bytes) {
    MissionCsvTable table;
    std::string_view text(reinterpret_cast<const char *>(bytes.data()), bytes.size());

    // Ignore a leading UTF-8 byte-order mark if one is present; it is an
    // encoding artifact, never part of the first key.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view line = text.substr(pos, end - pos);
        // Drop the CR of a CRLF line ending so it never lands in a field.
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::vector<std::string> fields = extract_hash_d_fields(line);
        // A row needs a key and an English text; anything else is skipped, so a
        // partially malformed table still decodes every valid row.
        if (fields.size() >= 2) {
            const std::string &key = fields[0];
            const std::string &english = fields[1];
            if (!key.empty() && !english.empty()) {
                table.entries.emplace_back(key, english);
            }
        }
        pos = end + 1;
    }
    return table;
}

} // namespace just_godot
