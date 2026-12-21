#include "assets/vegetation_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace just_godot {

namespace {

// One authored <value> tag before typed decoding.
struct RawValue {
    std::string name;
    std::string type;
    std::string text;
    JCOffset offset = 0;
};

// One `<object name="...">` record body.
struct RawObject {
    std::string name;
    JCOffset offset = 0;
    std::vector<RawValue> values;
};

JCError vegetation_error(std::string_view source, JCOffset offset, std::string reason) {
    return JCError{JCErrorCode::malformed, std::string(source), offset, std::move(reason)};
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

bool is_space(char character) {
    return character == ' ' || character == '\t' || character == '\r' || character == '\n';
}

// True when `text` at `at` (a '<') starts with `tag` followed by whitespace,
// '>' or '/' (the tag-name boundary).
bool tag_is(std::string_view text, std::size_t at, std::string_view tag) {
    if (at >= text.size() || text[at] != '<' || text.substr(at + 1, tag.size()) != tag) {
        return false;
    }
    const std::size_t after = at + 1 + tag.size();
    return after >= text.size() || is_space(text[after]) || text[after] == '>' ||
           text[after] == '/';
}

// Reads attribute `key="value"` from the tag starting at `tag_at` and ending
// before `tag_end`. Returns false when the attribute is absent or unterminated.
bool read_attribute(std::string_view text, std::size_t tag_at, std::size_t tag_end,
                    std::string_view key, std::string &out) {
    const std::string needle = std::string(key) + "=\"";
    const std::size_t start = text.find(needle, tag_at);
    if (start == std::string_view::npos || start >= tag_end) {
        return false;
    }
    const std::size_t value_start = start + needle.size();
    const std::size_t value_end = text.find('"', value_start);
    if (value_end == std::string_view::npos || value_end >= tag_end) {
        return false;
    }
    out.assign(text.substr(value_start, value_end - value_start));
    return true;
}

// Blanks XML comments in place (spaces), preserving byte offsets. Returns the
// offset of an unterminated comment, or npos.
std::size_t blank_comments(std::string &text) {
    std::size_t pos = 0;
    while ((pos = text.find("<!--", pos)) != std::string::npos) {
        const std::size_t end = text.find("-->", pos + 4);
        if (end == std::string::npos) {
            return pos;
        }
        std::fill(text.begin() + static_cast<std::ptrdiff_t>(pos),
                  text.begin() + static_cast<std::ptrdiff_t>(end + 3), ' ');
        pos = end + 3;
    }
    return std::string::npos;
}

bool has_prefix_digit(std::string_view name, std::string_view prefix) {
    return name.size() > prefix.size() && name.substr(0, prefix.size()) == prefix &&
           name[prefix.size()] >= '0' && name[prefix.size()] <= '9';
}

// Parses the document grammar into record objects (see the header comment).
// Strict: unknown tags, trailing text, unbalanced objects, a wrong root or a
// nested object inside a record are malformed errors.
JCResult<std::vector<RawObject>> parse_document(std::string_view text, std::string_view source,
                                                std::string_view expected_root,
                                                std::string_view record_prefix) {
    std::vector<RawObject> records;
    RawObject current;
    bool current_open = false;
    int depth = 0;
    bool root_seen = false;
    std::size_t pos = 0;
    std::size_t record_values = 0;
    while (pos < text.size()) {
        const std::size_t open = text.find('<', pos);
        if (open == std::string_view::npos) {
            for (std::size_t i = pos; i < text.size(); ++i) {
                if (!is_space(text[i])) {
                    return JCResult<std::vector<RawObject>>::err(
                        vegetation_error(source, i, "trailing text after the root object"));
                }
            }
            break;
        }
        for (std::size_t i = pos; i < open; ++i) {
            if (!is_space(text[i])) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, i, "text outside a value tag"));
            }
        }
        if (tag_is(text, open, "?xml")) {
            const std::size_t gt = text.find('>', open);
            if (gt == std::string_view::npos) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unterminated XML declaration"));
            }
            pos = gt + 1;
            continue;
        }
        if (tag_is(text, open, "!--")) {
            // Comments are blanked before parsing; reaching one is a bug in
            // the caller's input handling, reported as malformed.
            return JCResult<std::vector<RawObject>>::err(
                vegetation_error(source, open, "unterminated comment"));
        }
        if (tag_is(text, open, "object")) {
            const std::size_t gt = text.find('>', open);
            if (gt == std::string_view::npos) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unterminated object tag"));
            }
            std::string name;
            if (!read_attribute(text, open, gt, "name", name)) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "object without a name attribute"));
            }
            if (name.size() > kJcVegetationMaxNameLength) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "object name exceeds the cap"));
            }
            if (depth == 0) {
                if (name != expected_root) {
                    return JCResult<std::vector<RawObject>>::err(vegetation_error(
                        source, open, "unexpected document root \"" + name + "\""));
                }
                root_seen = true;
            } else if (depth == 1) {
                if (has_prefix_digit(name, record_prefix)) {
                    if (records.size() >= kJcVegetationMaxObjects) {
                        return JCResult<std::vector<RawObject>>::err(
                            vegetation_error(source, open, "object count exceeds the cap"));
                    }
                    current = RawObject{};
                    current.name = std::move(name);
                    current.offset = open;
                    current_open = true;
                    record_values = 0;
                }
                // Other depth-1 objects (wrappers) are descended into.
            } else {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "nested object inside a record"));
            }
            ++depth;
            pos = gt + 1;
            continue;
        }
        if (tag_is(text, open, "/object")) {
            if (depth == 0) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unbalanced closing object tag"));
            }
            --depth;
            if (depth == 1 && current_open) {
                records.push_back(std::move(current));
                current = RawObject{};
                current_open = false;
            }
            const std::size_t gt = text.find('>', open);
            if (gt == std::string_view::npos) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unterminated closing object tag"));
            }
            pos = gt + 1;
            continue;
        }
        if (tag_is(text, open, "value")) {
            if (depth == 1) {
                // Root-level scalar settings are not record fields: ignore
                // them (the reference loader reads only tree_N/set_N/grass_N
                // bodies). Nothing is invented from them.
                const std::size_t gt = text.find('>', open);
                const std::size_t close =
                    gt == std::string_view::npos ? gt : text.find("</value>", gt + 1);
                if (close == std::string_view::npos) {
                    return JCResult<std::vector<RawObject>>::err(
                        vegetation_error(source, open, "unterminated value text"));
                }
                pos = close + 8;
                continue;
            }
            if (depth != 2 || !current_open) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "value outside a record object"));
            }
            const std::size_t gt = text.find('>', open);
            if (gt == std::string_view::npos) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unterminated value tag"));
            }
            std::string name;
            std::string type;
            if (!read_attribute(text, open, gt, "name", name)) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "value without a name attribute"));
            }
            read_attribute(text, open, gt, "type", type);
            if (name.size() > kJcVegetationMaxNameLength) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "value name exceeds the cap"));
            }
            const std::size_t close = text.find("</value>", gt + 1);
            if (close == std::string_view::npos) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "unterminated value text"));
            }
            const std::string_view raw = trim(text.substr(gt + 1, close - gt - 1));
            if (raw.size() > kJcVegetationMaxTextLength) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "value text exceeds the cap"));
            }
            if (record_values >= kJcVegetationMaxProperties) {
                return JCResult<std::vector<RawObject>>::err(
                    vegetation_error(source, open, "property count exceeds the cap"));
            }
            ++record_values;
            current.values.push_back(RawValue{std::move(name), std::move(type), std::string(raw),
                                              static_cast<JCOffset>(open)});
            pos = close + 8; // "</value>"
            continue;
        }
        return JCResult<std::vector<RawObject>>::err(vegetation_error(source, open, "unknown tag"));
    }
    if (depth != 0) {
        return JCResult<std::vector<RawObject>>::err(
            vegetation_error(source, text.size(), "unterminated object"));
    }
    if (!root_seen) {
        return JCResult<std::vector<RawObject>>::err(
            vegetation_error(source, 0, "missing document root"));
    }
    return JCResult<std::vector<RawObject>>::ok(std::move(records));
}

bool parse_float_text(std::string_view text, float &out) {
    if (text.empty()) {
        return false;
    }
    std::string copy(text);
    char *end = nullptr;
    const float value = std::strtof(copy.c_str(), &end);
    if (end == copy.c_str() || !std::isfinite(value)) {
        return false;
    }
    while (end != nullptr && *end != '\0') {
        if (!is_space(*end)) {
            return false;
        }
        ++end;
    }
    out = value;
    return true;
}

bool parse_int_text(std::string_view text, int &out) {
    if (text.empty()) {
        return false;
    }
    std::string copy(text);
    char *end = nullptr;
    const long value = std::strtol(copy.c_str(), &end, 10);
    if (end == copy.c_str() || value < -1000000 || value > 1000000) {
        return false;
    }
    while (end != nullptr && *end != '\0') {
        if (!is_space(*end)) {
            return false;
        }
        ++end;
    }
    out = static_cast<int>(value);
    return true;
}

// The authored field schema of one document kind.
enum class DocumentKind : std::uint8_t { Types, Sets, Grass };

bool is_indexed_name(std::string_view name, std::string_view prefix, int &index) {
    if (name.substr(0, prefix.size()) != prefix || name.size() == prefix.size()) {
        return false;
    }
    int parsed = 0;
    for (std::size_t i = prefix.size(); i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
        parsed = parsed * 10 + (name[i] - '0');
        if (parsed > 100) {
            return false;
        }
    }
    index = parsed;
    return true;
}

// Finds a property by name in one raw object.
const RawValue *find_raw(const RawObject &object, std::string_view name) {
    for (const RawValue &value : object.values) {
        if (value.name == name) {
            return &value;
        }
    }
    return nullptr;
}

// Marks a property state from the typed decode result; duplicates keep the
// first decoded copy.
JcVegetationPropertyState typed_state(const RawValue &value,
                                      std::vector<std::string> &decoded_names, bool ok) {
    const bool seen =
        std::find(decoded_names.begin(), decoded_names.end(), value.name) != decoded_names.end();
    if (!ok) {
        return JcVegetationPropertyState::invalid;
    }
    if (seen) {
        return JcVegetationPropertyState::duplicate;
    }
    decoded_names.push_back(value.name);
    return JcVegetationPropertyState::decoded;
}

std::vector<JcVegetationProperty>
retain_properties(const RawObject &object, const std::vector<JcVegetationPropertyState> &states) {
    std::vector<JcVegetationProperty> out;
    out.reserve(object.values.size());
    for (std::size_t i = 0; i < object.values.size(); ++i) {
        JcVegetationProperty property;
        property.index = static_cast<std::uint32_t>(i);
        property.name = object.values[i].name;
        property.type = object.values[i].type;
        property.text = object.values[i].text;
        property.offset = object.values[i].offset;
        property.state = states[i];
        out.push_back(std::move(property));
    }
    return out;
}

void census_properties(const std::vector<JcVegetationProperty> &properties, std::size_t &total,
                       std::size_t &unknown, std::size_t &invalid) {
    for (const JcVegetationProperty &property : properties) {
        ++total;
        if (property.state == JcVegetationPropertyState::unknown) {
            ++unknown;
        } else if (property.state == JcVegetationPropertyState::invalid) {
            ++invalid;
        }
    }
}

const JcVegetationProperty *find_property(const std::vector<JcVegetationProperty> &properties,
                                          std::string_view name) {
    for (const JcVegetationProperty &property : properties) {
        if (property.name == name) {
            return &property;
        }
    }
    return nullptr;
}

bool has_property(const std::vector<JcVegetationProperty> &properties, std::string_view name) {
    return find_property(properties, name) != nullptr;
}

void fnv_append(std::uint64_t &hash, std::string_view bytes) {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

void fnv_append_u32(std::uint64_t &hash, std::uint32_t value) {
    const std::uint8_t bytes[4] = {
        static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16), static_cast<std::uint8_t>(value >> 24)};
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 4));
}

void fnv_append_float(std::uint64_t &hash, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

void fnv_append_properties(std::uint64_t &hash,
                           const std::vector<JcVegetationProperty> &properties) {
    fnv_append_u32(hash, static_cast<std::uint32_t>(properties.size()));
    for (const JcVegetationProperty &property : properties) {
        fnv_append(hash, property.name);
        fnv_append(hash, "\x1f");
        fnv_append(hash, property.type);
        fnv_append(hash, "\x1f");
        fnv_append(hash, property.text);
        fnv_append(hash, "\x1f");
        const std::uint8_t state = static_cast<std::uint8_t>(property.state);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&state), 1));
    }
}

// Decodes one tree_N object.
JCResult<JcVegetationTypeRecord> decode_type(const RawObject &object, std::string_view source) {
    JcVegetationTypeRecord record;
    record.object_name = object.name;
    std::vector<std::string> decoded;
    std::vector<JcVegetationPropertyState> states;
    states.reserve(object.values.size());
    for (const RawValue &value : object.values) {
        const bool duplicate =
            std::find(decoded.begin(), decoded.end(), value.name) != decoded.end();
        const JcVegetationTypeRecord before = record;
        bool ok = true;
        if (value.name == "name") {
            record.name = value.text;
            ok = !value.text.empty();
            if (ok) {
                record.name = value.text;
            }
        } else if (value.name == "lodfile") {
            record.lod = value.text;
            ok = !value.text.empty();
        } else if (value.name == "radius") {
            ok = parse_float_text(value.text, record.radius);
        } else if (value.name == "bushcount") {
            ok = parse_int_text(value.text, record.bushcount);
        } else if (value.name == "has_collision") {
            int collision = 0;
            ok = parse_int_text(value.text, collision);
            record.has_collision = collision != 0;
        } else if (value.name == "pointspriteu0") {
            ok = parse_float_text(value.text, record.point_sprite[0]);
        } else if (value.name == "pointspritev0") {
            ok = parse_float_text(value.text, record.point_sprite[1]);
        } else if (value.name == "pointspriteu1") {
            ok = parse_float_text(value.text, record.point_sprite[2]);
        } else if (value.name == "pointspritev1") {
            ok = parse_float_text(value.text, record.point_sprite[3]);
        } else {
            states.push_back(JcVegetationPropertyState::unknown);
            continue;
        }
        states.push_back(typed_state(value, decoded, ok));
        if (duplicate) {
            record = before; // the typed member keeps the first copy
        }
    }
    record.properties = retain_properties(object, states);
    if (record.name.empty()) {
        return JCResult<JcVegetationTypeRecord>::err(vegetation_error(
            source, object.offset, "vegetation type " + object.name + " has no name"));
    }
    if (record.lod.empty()) {
        return JCResult<JcVegetationTypeRecord>::err(vegetation_error(
            source, object.offset, "vegetation type " + record.name + " has no lodfile"));
    }
    return JCResult<JcVegetationTypeRecord>::ok(std::move(record));
}

// Decodes one set_N object.
JCResult<JcVegetationSetRecord> decode_set(const RawObject &object, std::string_view source) {
    JcVegetationSetRecord record;
    record.name = object.name;
    std::vector<std::string> decoded;
    std::vector<JcVegetationPropertyState> states;
    states.reserve(object.values.size());
    for (const RawValue &value : object.values) {
        const bool duplicate =
            std::find(decoded.begin(), decoded.end(), value.name) != decoded.end();
        const JcVegetationSetRecord before = record;
        bool ok = true;
        int index = 0;
        if (value.name == "treetypecount") {
            ok = parse_int_text(value.text, record.tree_type_count);
        } else if (value.name == "bushtypecount") {
            ok = parse_int_text(value.text, record.bush_type_count);
        } else if (value.name == "maxslope") {
            ok = parse_float_text(value.text, record.max_slope);
        } else if (value.name == "minheight") {
            ok = parse_float_text(value.text, record.min_height);
        } else if (value.name == "far_tree_layer") {
            ok = parse_int_text(value.text, record.far_tree_layer);
        } else if (is_indexed_name(value.name, "treetype_", index)) {
            float probability = 0.0f;
            const RawValue *row = find_raw(object, "tree_probability_" + std::to_string(index));
            if (row != nullptr) {
                parse_float_text(row->text, probability);
            }
            record.trees.emplace_back(probability, value.text);
            ok = !value.text.empty();
        } else if (is_indexed_name(value.name, "tree_probability_", index)) {
            // The probability is consumed with its treetype row; a lone row is
            // retained as a typed float but never invents a type.
            float ignored = 0.0f;
            ok = parse_float_text(value.text, ignored);
        } else if (is_indexed_name(value.name, "bushtype_", index)) {
            float probability = 0.0f;
            const RawValue *row = find_raw(object, "bush_probability_" + std::to_string(index));
            if (row != nullptr) {
                parse_float_text(row->text, probability);
            }
            record.bushes.emplace_back(probability, value.text);
            ok = !value.text.empty();
        } else if (is_indexed_name(value.name, "bush_probability_", index)) {
            float ignored = 0.0f;
            ok = parse_float_text(value.text, ignored);
        } else if (is_indexed_name(value.name, "grasstype_", index)) {
            int grass_type = 0;
            ok = parse_int_text(value.text, grass_type);
            float probability = 0.0f;
            const RawValue *row = find_raw(object, "grass_probability_" + std::to_string(index));
            if (row != nullptr) {
                parse_float_text(row->text, probability);
            }
            if (ok) {
                record.grasses.emplace_back(probability, grass_type);
            }
        } else if (is_indexed_name(value.name, "grass_probability_", index)) {
            float ignored = 0.0f;
            ok = parse_float_text(value.text, ignored);
        } else {
            states.push_back(JcVegetationPropertyState::unknown);
            continue;
        }
        states.push_back(typed_state(value, decoded, ok));
        if (duplicate) {
            record = before; // the typed member keeps the first copy
        }
    }
    record.properties = retain_properties(object, states);
    if (record.tree_type_count > 0 &&
        record.trees.size() < static_cast<std::size_t>(record.tree_type_count)) {
        return JCResult<JcVegetationSetRecord>::err(vegetation_error(
            source, object.offset, "vegetation set " + record.name + " is missing treetype rows"));
    }
    if (record.bush_type_count > 0 &&
        record.bushes.size() < static_cast<std::size_t>(record.bush_type_count)) {
        return JCResult<JcVegetationSetRecord>::err(vegetation_error(
            source, object.offset, "vegetation set " + record.name + " is missing bushtype rows"));
    }
    return JCResult<JcVegetationSetRecord>::ok(std::move(record));
}

// Decodes one grass_N object.
JCResult<JcGrassTypeRecord> decode_grass(const RawObject &object, std::string_view source) {
    JcGrassTypeRecord record;
    record.object_name = object.name;
    std::vector<std::string> decoded;
    std::vector<JcVegetationPropertyState> states;
    states.reserve(object.values.size());
    for (const RawValue &value : object.values) {
        const bool duplicate =
            std::find(decoded.begin(), decoded.end(), value.name) != decoded.end();
        const JcGrassTypeRecord before = record;
        bool ok = true;
        if (value.name == "tex_rect_x1") {
            ok = parse_float_text(value.text, record.rect[0]);
        } else if (value.name == "tex_rect_y1") {
            ok = parse_float_text(value.text, record.rect[1]);
        } else if (value.name == "tex_rect_x2") {
            ok = parse_float_text(value.text, record.rect[2]);
        } else if (value.name == "tex_rect_y2") {
            ok = parse_float_text(value.text, record.rect[3]);
        } else if (value.name == "width") {
            ok = parse_float_text(value.text, record.width);
        } else if (value.name == "height") {
            ok = parse_float_text(value.text, record.height);
        } else if (value.name == "scale_range_begin") {
            ok = parse_float_text(value.text, record.scale_begin);
        } else if (value.name == "scale_range_end") {
            ok = parse_float_text(value.text, record.scale_end);
        } else if (value.name == "spread_factor") {
            ok = parse_float_text(value.text, record.spread);
        } else if (value.name == "sway_factor") {
            ok = parse_float_text(value.text, record.sway);
        } else {
            states.push_back(JcVegetationPropertyState::unknown);
            continue;
        }
        states.push_back(typed_state(value, decoded, ok));
        if (duplicate) {
            record = before; // the typed member keeps the first copy
        }
    }
    record.properties = retain_properties(object, states);
    if (!(record.width > 0.0f) || !(record.height > 0.0f) || record.rect[2] <= record.rect[0] ||
        record.rect[3] <= record.rect[1]) {
        return JCResult<JcGrassTypeRecord>::err(
            vegetation_error(source, object.offset,
                             "grass type " + object.name + " has an invalid rectangle or size"));
    }
    return JCResult<JcGrassTypeRecord>::ok(std::move(record));
}

// Parses one document of `kind` and returns the section-only table.
JCResult<JcVegetationTable> parse_section(std::span<const std::uint8_t> bytes,
                                          std::string_view source, std::string_view root,
                                          std::string_view prefix, DocumentKind kind) {
    if (bytes.empty()) {
        return JCResult<JcVegetationTable>::err(vegetation_error(source, 0, "empty document"));
    }
    std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const std::size_t bad_comment = blank_comments(text);
    if (bad_comment != std::string::npos) {
        return JCResult<JcVegetationTable>::err(
            vegetation_error(source, bad_comment, "unterminated comment"));
    }
    auto objects = parse_document(text, source, root, prefix);
    if (!objects) {
        return JCResult<JcVegetationTable>::err(std::move(objects.error()));
    }
    if (objects.value().empty()) {
        return JCResult<JcVegetationTable>::err(
            vegetation_error(source, 0, "document has no " + std::string(prefix) + "N objects"));
    }
    JcVegetationTable table;
    table.source = std::string(source);
    for (const RawObject &object : objects.value()) {
        switch (kind) {
        case DocumentKind::Types: {
            auto record = decode_type(object, source);
            if (!record) {
                return JCResult<JcVegetationTable>::err(std::move(record.error()));
            }
            table.types.push_back(std::move(record.value()));
            break;
        }
        case DocumentKind::Sets: {
            auto record = decode_set(object, source);
            if (!record) {
                return JCResult<JcVegetationTable>::err(std::move(record.error()));
            }
            table.sets.push_back(std::move(record.value()));
            break;
        }
        case DocumentKind::Grass: {
            auto record = decode_grass(object, source);
            if (!record) {
                return JCResult<JcVegetationTable>::err(std::move(record.error()));
            }
            table.grass_types.push_back(std::move(record.value()));
            break;
        }
        }
    }
    for (const JcVegetationTypeRecord &record : table.types) {
        census_properties(record.properties, table.property_count, table.unknown_property_count,
                          table.invalid_property_count);
    }
    for (const JcVegetationSetRecord &record : table.sets) {
        census_properties(record.properties, table.property_count, table.unknown_property_count,
                          table.invalid_property_count);
    }
    for (const JcGrassTypeRecord &record : table.grass_types) {
        census_properties(record.properties, table.property_count, table.unknown_property_count,
                          table.invalid_property_count);
    }
    return JCResult<JcVegetationTable>::ok(std::move(table));
}

struct ResolvedDocument {
    std::uint32_t record_id = 0;
    JcVegetationTable table;
};

// Pinned record first, then the bounded root-tag scan. `best_copy` keeps the
// table with the most records (then the lowest record id).
JCResult<ResolvedDocument> resolve_document(const ArchiveReader &archive, std::uint32_t pinned_id,
                                            std::string_view root, std::string_view prefix,
                                            DocumentKind kind, std::string_view source) {
    const auto pinned = archive.find_record(pinned_id);
    if (pinned.has_value()) {
        auto payload = archive.read_payload(*pinned);
        if (!payload) {
            return JCResult<ResolvedDocument>::err(std::move(payload.error()));
        }
        auto table = parse_section(payload.value(), source, root, prefix, kind);
        if (!table) {
            return JCResult<ResolvedDocument>::err(std::move(table.error()));
        }
        ResolvedDocument resolved;
        resolved.record_id = pinned_id;
        resolved.table = std::move(table.value());
        return JCResult<ResolvedDocument>::ok(std::move(resolved));
    }
    std::optional<ResolvedDocument> best;
    for (const PcTabRecord &record : archive.table().records()) {
        if (record.size < kJcVegetationScanMinBytes || record.size > kJcVegetationScanMaxBytes) {
            continue;
        }
        auto payload = archive.read_payload(record);
        if (!payload) {
            continue;
        }
        auto table = parse_section(payload.value(), source, root, prefix, kind);
        if (!table) {
            continue;
        }
        const std::size_t count = table.value().types.size() + table.value().sets.size() +
                                  table.value().grass_types.size();
        std::size_t best_count = 0;
        if (best.has_value()) {
            best_count =
                best->table.types.size() + best->table.sets.size() + best->table.grass_types.size();
        }
        if (!best.has_value() || count > best_count ||
            (count == best_count && record.id < best->record_id)) {
            best = ResolvedDocument{record.id, std::move(table.value())};
        }
    }
    if (!best.has_value()) {
        return JCResult<ResolvedDocument>::err(JCError{
            JCErrorCode::out_of_range, std::string(source), 0,
            "vegetation record " + std::to_string(pinned_id) +
                " is absent and no record carries the \"" + std::string(root) + "\" document"});
    }
    return JCResult<ResolvedDocument>::ok(std::move(*best));
}

} // namespace

const char *jc_vegetation_property_state_name(JcVegetationPropertyState state) noexcept {
    switch (state) {
    case JcVegetationPropertyState::decoded:
        return "decoded";
    case JcVegetationPropertyState::duplicate:
        return "duplicate";
    case JcVegetationPropertyState::unknown:
        return "unknown";
    case JcVegetationPropertyState::invalid:
        return "invalid";
    }
    return "unknown";
}

const JcVegetationProperty *JcVegetationTypeRecord::find(std::string_view name) const noexcept {
    return find_property(properties, name);
}

bool JcVegetationTypeRecord::has(std::string_view name) const noexcept {
    return has_property(properties, name);
}

const JcVegetationProperty *JcVegetationSetRecord::find(std::string_view name) const noexcept {
    return find_property(properties, name);
}

bool JcVegetationSetRecord::has(std::string_view name) const noexcept {
    return has_property(properties, name);
}

const JcVegetationProperty *JcGrassTypeRecord::find(std::string_view name) const noexcept {
    return find_property(properties, name);
}

bool JcGrassTypeRecord::has(std::string_view name) const noexcept {
    return has_property(properties, name);
}

std::size_t JcVegetationTable::find_type(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < types.size(); ++i) {
        if (types[i].name == name) {
            return i;
        }
    }
    return types.size();
}

const JcVegetationSetRecord *JcVegetationTable::find_set(std::string_view name) const noexcept {
    for (const JcVegetationSetRecord &set : sets) {
        if (set.name == name) {
            return &set;
        }
    }
    return nullptr;
}

std::uint64_t JcVegetationTable::canonical_hash() const noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_vegetation_table/v1");
    fnv_append_u32(hash, static_cast<std::uint32_t>(types.size()));
    for (const JcVegetationTypeRecord &record : types) {
        fnv_append(hash, record.object_name);
        fnv_append(hash, "\x1f");
        fnv_append(hash, record.name);
        fnv_append(hash, "\x1f");
        fnv_append(hash, record.lod);
        fnv_append(hash, "\x1f");
        fnv_append_float(hash, record.radius);
        fnv_append_u32(hash, static_cast<std::uint32_t>(record.bushcount));
        fnv_append_u32(hash, record.has_collision ? 1u : 0u);
        for (const float value : record.point_sprite) {
            fnv_append_float(hash, value);
        }
        fnv_append_properties(hash, record.properties);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(sets.size()));
    for (const JcVegetationSetRecord &record : sets) {
        fnv_append(hash, record.name);
        fnv_append(hash, "\x1f");
        fnv_append_u32(hash, static_cast<std::uint32_t>(record.trees.size()));
        for (const auto &row : record.trees) {
            fnv_append_float(hash, row.first);
            fnv_append(hash, row.second);
            fnv_append(hash, "\x1f");
        }
        fnv_append_u32(hash, static_cast<std::uint32_t>(record.bushes.size()));
        for (const auto &row : record.bushes) {
            fnv_append_float(hash, row.first);
            fnv_append(hash, row.second);
            fnv_append(hash, "\x1f");
        }
        fnv_append_u32(hash, static_cast<std::uint32_t>(record.grasses.size()));
        for (const auto &row : record.grasses) {
            fnv_append_float(hash, row.first);
            fnv_append_u32(hash, static_cast<std::uint32_t>(row.second));
        }
        fnv_append_float(hash, record.max_slope);
        fnv_append_float(hash, record.min_height);
        fnv_append_u32(hash, static_cast<std::uint32_t>(record.far_tree_layer));
        fnv_append_properties(hash, record.properties);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(grass_types.size()));
    for (const JcGrassTypeRecord &record : grass_types) {
        fnv_append(hash, record.object_name);
        fnv_append(hash, "\x1f");
        for (const float value : record.rect) {
            fnv_append_float(hash, value);
        }
        fnv_append_float(hash, record.width);
        fnv_append_float(hash, record.height);
        fnv_append_float(hash, record.scale_begin);
        fnv_append_float(hash, record.scale_end);
        fnv_append_float(hash, record.spread);
        fnv_append_float(hash, record.sway);
        fnv_append_properties(hash, record.properties);
    }
    return hash;
}

JCResult<JcVegetationTable> jc_parse_vegetation_types(std::span<const std::uint8_t> bytes,
                                                      std::string_view source) {
    return parse_section(bytes, source, "vegetation_types", "tree_", DocumentKind::Types);
}

JCResult<JcVegetationTable> jc_parse_vegetation_sets(std::span<const std::uint8_t> bytes,
                                                     std::string_view source) {
    return parse_section(bytes, source, "vegetation_set", "set_", DocumentKind::Sets);
}

JCResult<JcVegetationTable> jc_parse_grass_types(std::span<const std::uint8_t> bytes,
                                                 std::string_view source) {
    return parse_section(bytes, source, "grass_types", "grass_", DocumentKind::Grass);
}

JCResult<JcVegetationTable> jc_load_vegetation_table(const ArchiveReader &archive,
                                                     std::string_view source) {
    auto types = resolve_document(archive, kVegetationTypesRecordId, "vegetation_types", "tree_",
                                  DocumentKind::Types, source);
    if (!types) {
        return JCResult<JcVegetationTable>::err(std::move(types.error()));
    }
    auto sets = resolve_document(archive, kVegetationSetRecordId, "vegetation_set", "set_",
                                 DocumentKind::Sets, source);
    if (!sets) {
        return JCResult<JcVegetationTable>::err(std::move(sets.error()));
    }
    auto grass = resolve_document(archive, kGrassTypesRecordId, "grass_types", "grass_",
                                  DocumentKind::Grass, source);
    if (!grass) {
        return JCResult<JcVegetationTable>::err(std::move(grass.error()));
    }
    JcVegetationTable merged;
    merged.source = std::string(source);
    merged.types = std::move(types.value().table.types);
    merged.sets = std::move(sets.value().table.sets);
    merged.grass_types = std::move(grass.value().table.grass_types);
    merged.types_record = types.value().record_id;
    merged.sets_record = sets.value().record_id;
    merged.grass_record = grass.value().record_id;
    for (const JcVegetationTypeRecord &record : merged.types) {
        census_properties(record.properties, merged.property_count, merged.unknown_property_count,
                          merged.invalid_property_count);
    }
    for (const JcVegetationSetRecord &record : merged.sets) {
        census_properties(record.properties, merged.property_count, merged.unknown_property_count,
                          merged.invalid_property_count);
    }
    for (const JcGrassTypeRecord &record : merged.grass_types) {
        census_properties(record.properties, merged.property_count, merged.unknown_property_count,
                          merged.invalid_property_count);
    }
    return JCResult<JcVegetationTable>::ok(std::move(merged));
}

std::string jc_dump_vegetation_table(const JcVegetationTable &table) {
    std::string out;
    for (const JcVegetationTypeRecord &record : table.types) {
        out += "vegetation.type: name=" + record.name + " lod=" + record.lod +
               " radius=" + std::to_string(record.radius) +
               " bushcount=" + std::to_string(record.bushcount) +
               " collision=" + (record.has_collision ? "1" : "0") + "\n";
    }
    for (const JcVegetationSetRecord &record : table.sets) {
        out += "vegetation.set: name=" + record.name +
               " trees=" + std::to_string(record.trees.size()) +
               " bushes=" + std::to_string(record.bushes.size()) +
               " grasses=" + std::to_string(record.grasses.size()) + "\n";
    }
    for (const JcGrassTypeRecord &record : table.grass_types) {
        out += "vegetation.grass: name=" + record.object_name +
               " rect=" + std::to_string(record.rect[0]) + "," + std::to_string(record.rect[1]) +
               "," + std::to_string(record.rect[2]) + "," + std::to_string(record.rect[3]) +
               " size=" + std::to_string(record.width) + "x" + std::to_string(record.height) + "\n";
    }
    auto invalid_properties = [&out](const std::vector<JcVegetationProperty> &properties,
                                     std::string_view owner) {
        for (const JcVegetationProperty &property : properties) {
            if (property.state == JcVegetationPropertyState::invalid) {
                out += "vegetation.invalid: owner=" + std::string(owner) +
                       " property=" + property.name + " type=" + property.type + " text=\"" +
                       property.text + "\"\n";
            }
        }
    };
    for (const JcVegetationTypeRecord &record : table.types) {
        invalid_properties(record.properties, record.name);
    }
    for (const JcVegetationSetRecord &record : table.sets) {
        invalid_properties(record.properties, record.name);
    }
    for (const JcGrassTypeRecord &record : table.grass_types) {
        invalid_properties(record.properties, record.object_name);
    }
    out += "vegetation.summary: types=" + std::to_string(table.types.size()) +
           " sets=" + std::to_string(table.sets.size()) +
           " grasses=" + std::to_string(table.grass_types.size()) +
           " properties=" + std::to_string(table.property_count) +
           " unknown=" + std::to_string(table.unknown_property_count) +
           " invalid=" + std::to_string(table.invalid_property_count) +
           " hash=" + std::to_string(table.canonical_hash()) + "\n";
    return out;
}

} // namespace just_godot
