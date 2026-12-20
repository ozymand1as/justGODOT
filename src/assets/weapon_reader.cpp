#include "assets/weapon_reader.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

namespace just_godot {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

void fnv_feed_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void fnv_feed_bytes(std::uint64_t &hash, std::string_view text) noexcept {
    for (const char c : text) {
        fnv_feed_byte(hash, static_cast<std::uint8_t>(c));
    }
}

void fnv_feed_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        fnv_feed_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void fnv_feed_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        fnv_feed_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view trim_view(std::string_view text) noexcept {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) {
        ++begin;
    }
    while (end > begin && is_space(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool equals_ci(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        char a = lhs[i];
        char b = rhs[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && equals_ci(text.substr(0, prefix.size()), prefix);
}

std::string base_name(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string stem_name(std::string_view path) {
    std::string base = base_name(path);
    const std::size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) {
        base.resize(dot);
    }
    return base;
}

// A byte-for-byte copy with every `<!-- ... -->` span replaced by spaces (and
// line breaks kept). Offsets stay identical to the caller's input.
JCResult<std::string> blank_comments(std::string text, std::string_view source) {
    std::size_t pos = 0;
    while ((pos = text.find("<!--", pos)) != std::string::npos) {
        const std::size_t close = text.find("-->", pos + 4);
        if (close == std::string::npos) {
            return JCResult<std::string>::err(JCError{JCErrorCode::malformed, std::string(source),
                                                      static_cast<JCOffset>(pos),
                                                      "unterminated comment"});
        }
        for (std::size_t i = pos; i < close + 3; ++i) {
            if (text[i] != '\r' && text[i] != '\n') {
                text[i] = ' ';
            }
        }
        pos = close + 3;
    }
    return JCResult<std::string>::ok(std::move(text));
}

// One authored `<value>` entry.
struct AuthoredValue {
    std::string name;
    std::string type;
    std::string text;
    JCOffset offset = 0;
};

// One authored `<object>` node with its direct values and child objects.
struct AuthoredObject {
    std::string name;
    JCOffset offset = 0;
    std::vector<AuthoredValue> values;
    std::vector<AuthoredObject> children;
};

class TextDocumentParser {
public:
    TextDocumentParser(std::string_view text, std::string_view source)
        : text_(text), source_(source) {
        // A UTF-8 BOM is not content; offsets stay relative to the input.
        if (text_.size() >= 3 && static_cast<unsigned char>(text_[0]) == 0xef &&
            static_cast<unsigned char>(text_[1]) == 0xbb &&
            static_cast<unsigned char>(text_[2]) == 0xbf) {
            pos_ = 3;
        }
    }

    JCResult<AuthoredObject> parse_root() {
        skip_space();
        if (at_end()) {
            return JCResult<AuthoredObject>::err(error(0, "empty document"));
        }
        if (text_[pos_] != '<') {
            return JCResult<AuthoredObject>::err(error(pos_, "expected '<object'"));
        }
        auto object = parse_object(0);
        if (!object) {
            return JCResult<AuthoredObject>::err(std::move(object).error());
        }
        skip_space();
        if (!at_end()) {
            return JCResult<AuthoredObject>::err(
                error(pos_, "trailing content after the root object"));
        }
        return object;
    }

private:
    std::string_view text_;
    std::string source_;
    std::size_t pos_ = 0;
    std::size_t object_count_ = 0;

    JCError error(JCOffset offset, std::string reason) const {
        return JCError{JCErrorCode::malformed, std::string(source_), offset, std::move(reason)};
    }

    bool at_end() const noexcept { return pos_ >= text_.size(); }

    void skip_space() noexcept {
        while (!at_end() && is_space(text_[pos_])) {
            ++pos_;
        }
    }

    // End of the tag that opens at `open` ('>'), honouring quoted attributes.
    std::size_t tag_end(std::size_t open) const noexcept {
        bool quoted = false;
        char quote = '\0';
        for (std::size_t i = open + 1; i < text_.size(); ++i) {
            const char c = text_[i];
            if (quoted) {
                if (c == quote) {
                    quoted = false;
                }
            } else if (c == '"' || c == '\'') {
                quoted = true;
                quote = c;
            } else if (c == '>') {
                return i;
            }
        }
        return std::string_view::npos;
    }

    static std::string attribute(std::string_view tag, std::string_view key) {
        const std::string needle = std::string(key) + "=";
        std::size_t pos = 0;
        while ((pos = tag.find(needle, pos)) != std::string_view::npos) {
            const bool boundary = pos == 0 || is_space(tag[pos - 1]) || tag[pos - 1] == '<';
            if (boundary) {
                std::size_t value = pos + needle.size();
                if (value < tag.size() && (tag[value] == '"' || tag[value] == '\'')) {
                    const char quote = tag[value++];
                    const std::size_t end = tag.find(quote, value);
                    if (end == std::string_view::npos) {
                        return {};
                    }
                    return std::string(tag.substr(value, end - value));
                }
            }
            pos += needle.size();
        }
        return {};
    }

    static bool self_closing(std::string_view tag) noexcept {
        std::size_t end = tag.size();
        while (end > 0 && is_space(tag[end - 1])) {
            --end;
        }
        return end >= 2 && tag[end - 2] == '/';
    }

    JCResult<AuthoredObject> parse_object(std::size_t depth) {
        if (depth > kJcWeaponMaxDepth) {
            return JCResult<AuthoredObject>::err(
                error(pos_, "object nesting exceeds the depth cap"));
        }
        if (++object_count_ > kJcWeaponMaxObjects) {
            return JCResult<AuthoredObject>::err(error(pos_, "object count exceeds the cap"));
        }
        const std::size_t open = pos_;
        if (!starts_with_ci(text_.substr(open, 7), "<object")) {
            return JCResult<AuthoredObject>::err(error(open, "expected '<object'"));
        }
        const std::size_t close = tag_end(open);
        if (close == std::string_view::npos) {
            return JCResult<AuthoredObject>::err(error(open, "unterminated <object tag"));
        }
        const std::string_view tag = text_.substr(open, close - open + 1);
        AuthoredObject out;
        out.name = attribute(tag, "name");
        out.offset = static_cast<JCOffset>(open);
        if (out.name.empty()) {
            return JCResult<AuthoredObject>::err(
                error(open, "<object tag without a name attribute"));
        }
        if (out.name.size() > kJcWeaponMaxNameLength) {
            return JCResult<AuthoredObject>::err(error(open, "object name exceeds the cap"));
        }
        pos_ = close + 1;
        if (self_closing(tag)) {
            return JCResult<AuthoredObject>::ok(std::move(out));
        }
        while (true) {
            skip_space();
            if (at_end()) {
                return JCResult<AuthoredObject>::err(error(open, "unterminated <object>"));
            }
            if (text_.compare(pos_, 9, "</object>") == 0) {
                pos_ += 9;
                return JCResult<AuthoredObject>::ok(std::move(out));
            }
            if (text_.compare(pos_, 2, "</") == 0) {
                return JCResult<AuthoredObject>::err(
                    error(pos_, "mismatched closing tag inside <object>"));
            }
            if (starts_with_ci(text_.substr(pos_, 7), "<object")) {
                auto child = parse_object(depth + 1);
                if (!child) {
                    return JCResult<AuthoredObject>::err(std::move(child).error());
                }
                out.children.push_back(std::move(child).value());
                continue;
            }
            if (starts_with_ci(text_.substr(pos_, 6), "<value")) {
                if (out.values.size() >= kJcWeaponMaxProperties) {
                    return JCResult<AuthoredObject>::err(
                        error(pos_, "property count exceeds the cap"));
                }
                auto value = parse_value();
                if (!value) {
                    return JCResult<AuthoredObject>::err(std::move(value).error());
                }
                out.values.push_back(std::move(value).value());
                continue;
            }
            return JCResult<AuthoredObject>::err(error(pos_, "unexpected tag inside <object>"));
        }
    }

    JCResult<AuthoredValue> parse_value() {
        const std::size_t open = pos_;
        const std::size_t close = tag_end(open);
        if (close == std::string_view::npos) {
            return JCResult<AuthoredValue>::err(error(open, "unterminated <value tag"));
        }
        const std::string_view tag = text_.substr(open, close - open + 1);
        AuthoredValue out;
        out.name = attribute(tag, "name");
        out.type = attribute(tag, "type");
        out.offset = static_cast<JCOffset>(open);
        if (out.name.empty()) {
            return JCResult<AuthoredValue>::err(error(open, "<value tag without a name attribute"));
        }
        if (out.name.size() > kJcWeaponMaxNameLength) {
            return JCResult<AuthoredValue>::err(error(open, "value name exceeds the cap"));
        }
        pos_ = close + 1;
        if (self_closing(tag)) {
            return JCResult<AuthoredValue>::ok(std::move(out));
        }
        const std::size_t text_end = text_.find("</value>", pos_);
        if (text_end == std::string_view::npos) {
            return JCResult<AuthoredValue>::err(error(open, "unterminated <value> text"));
        }
        const std::string_view raw = text_.substr(pos_, text_end - pos_);
        if (raw.size() > kJcWeaponMaxTextLength) {
            return JCResult<AuthoredValue>::err(error(open, "value text exceeds the cap"));
        }
        out.text = std::string(trim_view(raw));
        pos_ = text_end + 8;
        return JCResult<AuthoredValue>::ok(std::move(out));
    }
};

bool type_is_int(std::string_view type) {
    return equals_ci(type, "int");
}

bool type_is_float(std::string_view type) {
    return equals_ci(type, "float");
}

bool type_is_string(std::string_view type) {
    return type.empty() || equals_ci(type, "string");
}

// The reference parse: a plain integer, or the authored "5.0" spelling
// rounded. Trailing garbage and non-finite numbers are invalid.
bool parse_int_text(std::string_view text, int &out) {
    const std::string_view trimmed = trim_view(text);
    if (trimmed.empty()) {
        return false;
    }
    int value = 0;
    const auto result = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (result.ec == std::errc() && result.ptr == trimmed.data() + trimmed.size()) {
        out = value;
        return true;
    }
    const std::string copy(trimmed);
    char *end = nullptr;
    const double number = std::strtod(copy.c_str(), &end);
    if (end == copy.c_str() || !std::isfinite(number)) {
        return false;
    }
    while (*end == ' ' || *end == '\t') {
        ++end;
    }
    if (*end != '\0') {
        return false;
    }
    if (number < static_cast<double>(std::numeric_limits<int>::min()) ||
        number > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(std::lround(number));
    return true;
}

bool parse_float_text(std::string_view text, float &out) {
    const std::string_view trimmed = trim_view(text);
    if (trimmed.empty()) {
        return false;
    }
    const std::string copy(trimmed);
    char *end = nullptr;
    const float value = std::strtof(copy.c_str(), &end);
    if (end == copy.c_str() || !std::isfinite(value)) {
        return false;
    }
    while (*end == ' ' || *end == '\t') {
        ++end;
    }
    if (*end != '\0') {
        return false;
    }
    out = value;
    return true;
}

enum class DecodeOutcome : std::uint8_t { unknown, decoded, invalid };

// Maps one authored property to its typed member. Returns `unknown` when the
// name is outside the schema; a known name with a wrong type or unparseable
// text returns `invalid` and never writes the member.
DecodeOutcome decode_property(JcWeaponRecord &record, const JcWeaponProperty &property) {
    const auto int_field = [&property](int &member) -> DecodeOutcome {
        if (!type_is_int(property.type)) {
            return DecodeOutcome::invalid;
        }
        int value = 0;
        if (!parse_int_text(property.text, value)) {
            return DecodeOutcome::invalid;
        }
        member = value;
        return DecodeOutcome::decoded;
    };
    const auto float_field = [&property](float &member) -> DecodeOutcome {
        if (!type_is_int(property.type) && !type_is_float(property.type)) {
            return DecodeOutcome::invalid;
        }
        float value = 0.0f;
        if (!parse_float_text(property.text, value)) {
            return DecodeOutcome::invalid;
        }
        member = value;
        return DecodeOutcome::decoded;
    };
    const auto string_field = [&property](std::string &member) -> DecodeOutcome {
        if (!type_is_string(property.type)) {
            return DecodeOutcome::invalid;
        }
        member = property.text;
        return DecodeOutcome::decoded;
    };
    const auto bool_field = [&int_field](bool &member) -> DecodeOutcome {
        int value = 0;
        const DecodeOutcome outcome = int_field(value);
        if (outcome != DecodeOutcome::decoded) {
            return outcome;
        }
        member = value != 0;
        return DecodeOutcome::decoded;
    };

    const std::string &name = property.name;
    // Identity / presentation.
    if (name == "id") {
        return int_field(record.id);
    }
    if (name == "name") {
        return string_field(record.name);
    }
    if (name == "display_name") {
        return string_field(record.display_name);
    }
    if (name == "model") {
        return string_field(record.model);
    }
    if (name == "weapontype") {
        return int_field(record.weapon_type);
    }
    if (name == "animtype") {
        return int_field(record.anim_type);
    }
    if (name == "icon_index") {
        return int_field(record.icon_index);
    }
    if (name == "master_weapon") {
        return string_field(record.master_weapon);
    }
    // Accuracy / aim.
    if (name == "accuracy_ai") {
        return float_field(record.accuracy_ai);
    }
    if (name == "accuracy_player") {
        return float_field(record.accuracy_player);
    }
    if (name == "aim_max_range_ai") {
        return float_field(record.aim_range_ai);
    }
    if (name == "aim_max_range_player") {
        return float_field(record.aim_range_player);
    }
    if (name == "minaimangledeg") {
        return float_field(record.min_aim_angle_deg);
    }
    if (name == "maxaimangledeg") {
        return float_field(record.max_aim_angle_deg);
    }
    // Damage / range / rate / ammo.
    if (name == "ammo_max_damage_ai") {
        return float_field(record.damage_ai);
    }
    if (name == "ammo_max_damage_player") {
        return float_field(record.damage_player);
    }
    if (name == "ammo_max_range") {
        return float_field(record.range);
    }
    if (name == "firerate") {
        return float_field(record.fire_interval);
    }
    if (name == "magazinesize") {
        return int_field(record.magazine);
    }
    if (name == "reloadtime") {
        return float_field(record.reload_time);
    }
    if (name == "ammo_velocity") {
        return float_field(record.ammo_velocity);
    }
    if (name == "ammo_area_damage_radius") {
        return float_field(record.area_radius);
    }
    if (name == "bulletspershot") {
        return int_field(record.pellets);
    }
    if (name == "bullettype") {
        return int_field(record.bullet_type);
    }
    // Miss model.
    if (name == "miss_min_distance") {
        return float_field(record.miss_min_distance);
    }
    if (name == "miss_max_distance") {
        return float_field(record.miss_max_distance);
    }
    if (name == "miss_shrink_distance") {
        return float_field(record.miss_shrink_distance);
    }
    // Burst model.
    if (name == "min_burst_bullets") {
        return int_field(record.min_burst);
    }
    if (name == "max_burst_bullets") {
        return int_field(record.max_burst);
    }
    if (name == "min_burst_delay") {
        return float_field(record.min_burst_delay);
    }
    if (name == "max_burst_delay") {
        return float_field(record.max_burst_delay);
    }
    // Flags / interaction.
    if (name == "use_against_vehicles") {
        return bool_field(record.use_against_vehicles);
    }
    if (name == "unlimited_ammo") {
        return bool_field(record.unlimited_ammo);
    }
    if (name == "usableinvehicle") {
        return bool_field(record.usable_in_vehicle);
    }
    if (name == "click_fire") {
        return bool_field(record.click_fire);
    }
    if (name == "min_click_delay") {
        return float_field(record.min_click_delay);
    }
    if (name == "max_click_delay") {
        return float_field(record.max_click_delay);
    }
    if (name == "play_recoil_on_release") {
        return bool_field(record.play_recoil_on_release);
    }
    if (name == "eject_shells_on_fire") {
        return bool_field(record.eject_shells_on_fire);
    }
    if (name == "scope") {
        return bool_field(record.scoped);
    }
    if (name == "scope_min_fov") {
        return float_field(record.scope_min_fov);
    }
    if (name == "scope_max_fov") {
        return float_field(record.scope_max_fov);
    }
    if (name == "scope_shake_factor") {
        return float_field(record.scope_shake_factor);
    }
    if (name == "silencer") {
        return int_field(record.silencer);
    }
    // Sound ids.
    if (name == "soundweaponid") {
        return int_field(record.sound_weapon_id);
    }
    if (name == "soundfireid") {
        return int_field(record.sound_fire_id);
    }
    if (name == "soundreloadid") {
        return int_field(record.sound_reload_id);
    }
    if (name == "soundclickid") {
        return int_field(record.sound_click_id);
    }
    // Effects.
    if (name == "fireeffectid1") {
        return string_field(record.fire_effect_1);
    }
    if (name == "fireeffectid2") {
        return string_field(record.fire_effect_2);
    }
    if (name == "fireeffectid6") {
        return string_field(record.fire_effect_6);
    }
    if (name == "fireeffectpos_x") {
        return float_field(record.fire_effect_position[0]);
    }
    if (name == "fireeffectpos_y") {
        return float_field(record.fire_effect_position[1]);
    }
    if (name == "fireeffectpos_z") {
        return float_field(record.fire_effect_position[2]);
    }
    if (name == "shelleffectid1") {
        return string_field(record.shell_effect_1);
    }
    if (name == "shelleffectpos_x") {
        return float_field(record.shell_effect_position[0]);
    }
    if (name == "shelleffectpos_y") {
        return float_field(record.shell_effect_position[1]);
    }
    if (name == "shelleffectpos_z") {
        return float_field(record.shell_effect_position[2]);
    }
    if (name == "ammo_explosion_effect") {
        return string_field(record.explosion_effect);
    }
    return DecodeOutcome::unknown;
}

bool contains_name(const std::vector<std::string> &names, std::string_view name) {
    return std::any_of(names.begin(), names.end(),
                       [name](const std::string &candidate) { return candidate == name; });
}

JCResult<JcWeaponRecord> decode_record(const AuthoredObject &object) {
    if (!object.children.empty()) {
        return JCResult<JcWeaponRecord>::err(
            JCError{JCErrorCode::malformed,
                    {},
                    object.children.front().offset,
                    "nested <object> inside weapon record '" + object.name + "'"});
    }
    JcWeaponRecord record;
    record.object_name = object.name;
    record.properties.reserve(object.values.size());
    std::vector<std::string> seen;
    seen.reserve(object.values.size());
    for (const AuthoredValue &authored : object.values) {
        JcWeaponProperty property;
        property.index = static_cast<std::uint32_t>(record.properties.size());
        property.name = authored.name;
        property.type = authored.type;
        property.text = authored.text;
        property.offset = authored.offset;
        if (contains_name(seen, property.name)) {
            property.state = JcWeaponPropertyState::duplicate;
        } else {
            seen.push_back(property.name);
            switch (decode_property(record, property)) {
            case DecodeOutcome::decoded:
                property.state = JcWeaponPropertyState::decoded;
                break;
            case DecodeOutcome::invalid:
                property.state = JcWeaponPropertyState::invalid;
                break;
            case DecodeOutcome::unknown:
                property.state = JcWeaponPropertyState::unknown;
                break;
            }
        }
        record.properties.push_back(std::move(property));
    }
    record.model_stem = stem_name(record.model);
    const JcWeaponProperty *id_property = record.find("id");
    if (id_property == nullptr || id_property->state != JcWeaponPropertyState::decoded) {
        return JCResult<JcWeaponRecord>::err(
            JCError{JCErrorCode::malformed,
                    {},
                    object.offset,
                    "weapon record '" + object.name + "' has no decodable 'id'"});
    }
    const JcWeaponProperty *name_property = record.find("name");
    if (name_property == nullptr || name_property->state != JcWeaponPropertyState::decoded ||
        record.name.empty()) {
        return JCResult<JcWeaponRecord>::err(
            JCError{JCErrorCode::malformed,
                    {},
                    object.offset,
                    "weapon record '" + object.name + "' has no decodable 'name'"});
    }
    return JCResult<JcWeaponRecord>::ok(std::move(record));
}

} // namespace

const char *jc_weapon_property_state_name(JcWeaponPropertyState state) noexcept {
    switch (state) {
    case JcWeaponPropertyState::decoded:
        return "decoded";
    case JcWeaponPropertyState::duplicate:
        return "duplicate";
    case JcWeaponPropertyState::unknown:
        return "unknown";
    case JcWeaponPropertyState::invalid:
        return "invalid";
    }
    return "unknown";
}

const JcWeaponProperty *JcWeaponRecord::find(std::string_view name) const noexcept {
    for (const JcWeaponProperty &property : properties) {
        if (property.name == name) {
            return &property;
        }
    }
    return nullptr;
}

bool JcWeaponRecord::has(std::string_view name) const noexcept {
    return find(name) != nullptr;
}

std::size_t JcWeaponRecord::unknown_property_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(properties.begin(), properties.end(), [](const JcWeaponProperty &property) {
        return property.state == JcWeaponPropertyState::unknown;
    }));
}

std::size_t JcWeaponRecord::invalid_property_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(properties.begin(), properties.end(), [](const JcWeaponProperty &property) {
        return property.state == JcWeaponPropertyState::invalid;
    }));
}

const JcWeaponRecord *JcWeaponTable::by_id(int id) const noexcept {
    for (const JcWeaponRecord &weapon : weapons) {
        if (weapon.id == id) {
            return &weapon;
        }
    }
    return nullptr;
}

const JcWeaponRecord *JcWeaponTable::by_name(std::string_view name) const noexcept {
    const std::string lowered = lower_ascii(trim_view(name));
    if (lowered.empty()) {
        return nullptr;
    }
    for (const JcWeaponRecord &weapon : weapons) {
        if (lower_ascii(weapon.name) == lowered || lower_ascii(weapon.display_name) == lowered) {
            return &weapon;
        }
    }
    return nullptr;
}

const JcWeaponRecord *JcWeaponTable::by_model(std::string_view spec) const noexcept {
    const std::string stem = lower_ascii(stem_name(spec));
    if (stem.empty()) {
        return nullptr;
    }
    for (const JcWeaponRecord &weapon : weapons) {
        const std::string model_stem = lower_ascii(weapon.model_stem);
        if (model_stem.empty()) {
            continue;
        }
        // `weap_006` matches `weap_006_lod4`; `weap_006_lod4` matches exactly.
        if (model_stem == stem || model_stem.rfind(stem, 0) == 0 ||
            stem.rfind(model_stem, 0) == 0) {
            return &weapon;
        }
    }
    return nullptr;
}

std::uint64_t JcWeaponTable::canonical_hash() const noexcept {
    std::vector<std::size_t> order(weapons.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    // Ascending id; equal ids keep document order (stable_sort).
    std::stable_sort(order.begin(), order.end(), [this](std::size_t lhs, std::size_t rhs) {
        return weapons[lhs].id < weapons[rhs].id;
    });
    std::uint64_t hash = kFnvOffsetBasis;
    fnv_feed_u64(hash, order.size());
    for (const std::size_t index : order) {
        const JcWeaponRecord &weapon = weapons[index];
        fnv_feed_bytes(hash, weapon.object_name);
        fnv_feed_u32(hash, static_cast<std::uint32_t>(weapon.id));
        fnv_feed_u64(hash, weapon.properties.size());
        for (const JcWeaponProperty &property : weapon.properties) {
            fnv_feed_bytes(hash, property.name);
            fnv_feed_bytes(hash, property.type);
            fnv_feed_bytes(hash, property.text);
        }
    }
    fnv_feed_u64(hash, root_properties.size());
    for (const JcWeaponProperty &property : root_properties) {
        fnv_feed_bytes(hash, property.name);
        fnv_feed_bytes(hash, property.type);
        fnv_feed_bytes(hash, property.text);
    }
    return hash;
}

JCResult<JcWeaponTable> jc_parse_weapon_table(std::span<const std::uint8_t> bytes,
                                              std::string_view source) {
    if (bytes.empty()) {
        return JCResult<JcWeaponTable>::err(
            JCError{JCErrorCode::malformed, std::string(source), 0, "empty weapon document"});
    }
    const std::string_view raw(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    auto cleaned = blank_comments(std::string(raw), source);
    if (!cleaned) {
        return JCResult<JcWeaponTable>::err(std::move(cleaned).error());
    }
    TextDocumentParser parser(cleaned.value(), source);
    auto root = parser.parse_root();
    if (!root) {
        return JCResult<JcWeaponTable>::err(std::move(root).error());
    }
    if (root.value().name != "weapons") {
        return JCResult<JcWeaponTable>::err(
            JCError{JCErrorCode::malformed, std::string(source), root.value().offset,
                    "root object is '" + root.value().name + "', expected 'weapons'"});
    }
    JcWeaponTable table;
    table.source = std::string(source);
    if (!root.value().values.empty()) {
        table.root_properties.reserve(root.value().values.size());
        for (const AuthoredValue &authored : root.value().values) {
            JcWeaponProperty property;
            property.index = static_cast<std::uint32_t>(table.root_properties.size());
            property.name = authored.name;
            property.type = authored.type;
            property.text = authored.text;
            property.offset = authored.offset;
            // No root-level schema is evidenced: keep the value unknown
            // rather than interpreting it.
            property.state = JcWeaponPropertyState::unknown;
            table.unknown_property_count += 1;
            table.root_properties.push_back(std::move(property));
        }
        table.property_count += table.root_properties.size();
    }
    table.weapons.reserve(root.value().children.size());
    for (const AuthoredObject &child : root.value().children) {
        if (!starts_with_ci(child.name, "weapon_")) {
            return JCResult<JcWeaponTable>::err(
                JCError{JCErrorCode::malformed, std::string(source), child.offset,
                        "unexpected object '" + child.name + "' under the weapons root"});
        }
        auto record = decode_record(child);
        if (!record) {
            JCError error = std::move(record).error();
            error.source = std::string(source);
            return JCResult<JcWeaponTable>::err(std::move(error));
        }
        table.property_count += record.value().properties.size();
        table.unknown_property_count += record.value().unknown_property_count();
        table.invalid_property_count += record.value().invalid_property_count();
        table.weapons.push_back(std::move(record).value());
    }
    return JCResult<JcWeaponTable>::ok(std::move(table));
}

JCResult<JcWeaponTable> jc_load_weapon_table(const ArchiveReader &archive,
                                             std::string_view source) {
    std::optional<JcWeaponTable> best;
    std::uint32_t best_id = 0;
    std::size_t best_weapons = 0;
    std::size_t best_properties = 0;
    int copies = 0;
    int rejected = 0;
    for (const PcTabRecord &record : archive.table().records()) {
        // The reference size window; the shipped document is ~122 KB.
        if (record.size < 32 || record.size > 400000) {
            continue;
        }
        auto payload = archive.read_payload(record);
        if (!payload) {
            continue;
        }
        const std::string_view text(reinterpret_cast<const char *>(payload.value().data()),
                                    payload.value().size());
        const std::size_t head_size = std::min<std::size_t>(text.size(), 64);
        if (text.substr(0, head_size).find("<object name=\"weapons\"") == std::string_view::npos) {
            continue;
        }
        auto parsed = jc_parse_weapon_table(payload.value(), source);
        if (!parsed) {
            ++rejected;
            continue;
        }
        if (parsed.value().weapons.size() < 4) {
            ++rejected;
            continue;
        }
        ++copies;
        const std::size_t weapon_count = parsed.value().weapons.size();
        const std::size_t property_count = parsed.value().property_count;
        const bool better = !best || weapon_count > best_weapons ||
                            (weapon_count == best_weapons && property_count > best_properties) ||
                            (weapon_count == best_weapons && property_count == best_properties &&
                             record.id < best_id);
        if (better) {
            best = std::move(parsed).value();
            best_id = record.id;
            best_weapons = weapon_count;
            best_properties = property_count;
        }
    }
    if (!best) {
        return JCResult<JcWeaponTable>::err(
            JCError{JCErrorCode::out_of_range, std::string(source), 0,
                    "no <object name=\"weapons\"> document in pc.tab records"});
    }
    best->source_record = best_id;
    best->source_copies = copies;
    best->source_rejected = rejected;
    return JCResult<JcWeaponTable>::ok(std::move(*best));
}

const JcWeaponRecord *jc_weapon_for_agent(const JcWeaponTable &table,
                                          const AgentPrototype &agent) noexcept {
    if (agent.weapon_id < 0) {
        return nullptr;
    }
    return table.by_id(agent.weapon_id);
}

std::string jc_dump_weapon_table(const JcWeaponTable &table) {
    std::ostringstream out;
    out << "weapon.table: weapons=" << table.weapons.size()
        << " properties=" << table.property_count << " unknown=" << table.unknown_property_count
        << " invalid=" << table.invalid_property_count << " copies=" << table.source_copies
        << " record=" << table.source_record << " rejected=" << table.source_rejected << "\n";
    for (const JcWeaponProperty &property : table.root_properties) {
        out << "weapon.root: name=\"" << property.name << "\" type=\"" << property.type
            << "\" text=\"" << property.text
            << "\" state=" << jc_weapon_property_state_name(property.state) << "\n";
    }
    for (const JcWeaponRecord &weapon : table.weapons) {
        out << "weapon.row: id=" << weapon.id << " object=\"" << weapon.object_name << "\" name=\""
            << weapon.name << "\" display=\"" << weapon.display_name << "\" model=\""
            << weapon.model << "\" mesh=\"" << weapon.model_stem
            << "\" damage_ai=" << weapon.damage_ai << " damage_player=" << weapon.damage_player
            << " range=" << weapon.range << " aim_ai=" << weapon.aim_range_ai
            << " aim_player=" << weapon.aim_range_player << " rate=" << weapon.fire_interval
            << " mag=" << weapon.magazine << " reload=" << weapon.reload_time
            << " pellets=" << weapon.pellets << " area=" << weapon.area_radius
            << " accuracy_ai=" << weapon.accuracy_ai
            << " accuracy_player=" << weapon.accuracy_player
            << " properties=" << weapon.properties.size()
            << " unknown=" << weapon.unknown_property_count()
            << " invalid=" << weapon.invalid_property_count() << "\n";
    }
    return out.str();
}

} // namespace just_godot
