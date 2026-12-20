#include "assets/fsm_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numeric>

namespace just_godot {
namespace {

constexpr std::uint32_t kNoIndex = kJcFsmNoIndex;

// --- deterministic hashing ---------------------------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

void hash_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void hash_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        hash_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void hash_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        hash_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void hash_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    hash_u32(hash, bits);
}

void hash_f64(std::uint64_t &hash, double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    hash_u64(hash, bits);
}

void hash_text(std::uint64_t &hash, std::string_view text) noexcept {
    hash_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char c : text) {
        hash_byte(hash, static_cast<std::uint8_t>(c));
    }
}

void hash_bool(std::uint64_t &hash, bool value) noexcept {
    hash_byte(hash, value ? 1u : 0u);
}

// Canonical Raw Property tree: section order and every authored name/value,
// no byte offsets (copies with different layout hash identically).
void hash_variant(std::uint64_t &hash, const RawPropertyVariant &variant) {
    hash_u32(hash, static_cast<std::uint32_t>(variant.type));
    switch (variant.type) {
    case RawPropertyVariantType::Null:
        break;
    case RawPropertyVariantType::Int32:
        hash_u32(hash, static_cast<std::uint32_t>(variant.int32_value));
        break;
    case RawPropertyVariantType::Float32:
        hash_f32(hash, variant.float32_value);
        break;
    case RawPropertyVariantType::Bytes:
        hash_u64(hash, static_cast<std::uint64_t>(variant.byte_data.size()));
        for (const std::uint8_t byte : variant.byte_data) {
            hash_byte(hash, byte);
        }
        break;
    case RawPropertyVariantType::Int32Array:
        hash_u64(hash, static_cast<std::uint64_t>(variant.int_values.size()));
        for (const std::int32_t value : variant.int_values) {
            hash_u32(hash, static_cast<std::uint32_t>(value));
        }
        break;
    default: // Vector2/3/4, Matrix3x3/4x3, Float32Array: float payloads.
        hash_u64(hash, static_cast<std::uint64_t>(variant.float_values.size()));
        for (const float value : variant.float_values) {
            hash_f32(hash, value);
        }
        break;
    }
}

void hash_node(std::uint64_t &hash, const RawPropertyNode &node) {
    hash_u64(hash, static_cast<std::uint64_t>(node.sections.size()));
    for (const RawPropertySection &section : node.sections) {
        hash_u32(hash, static_cast<std::uint32_t>(section.type));
        hash_u32(hash, section.element_count);
        switch (section.type) {
        case RawPropertySectionType::NoValue:
            break;
        case RawPropertySectionType::NamedChildren:
            for (const RawPropertyNamedChild &child : section.named_children) {
                hash_text(hash, child.name);
                if (child.node != nullptr) {
                    hash_node(hash, *child.node);
                } else {
                    hash_u64(hash, 0);
                }
            }
            break;
        case RawPropertySectionType::NamedVariants:
            for (const RawPropertyNamedVariant &entry : section.named_variants) {
                hash_text(hash, entry.name);
                hash_variant(hash, entry.variant);
            }
            break;
        case RawPropertySectionType::Tag:
            hash_u64(hash, static_cast<std::uint64_t>(section.tag.size()));
            for (const std::uint8_t byte : section.tag) {
                hash_byte(hash, byte);
            }
            break;
        case RawPropertySectionType::HashedChildren:
            for (const RawPropertyHashedChild &child : section.hashed_children) {
                hash_u32(hash, child.id);
                if (child.node != nullptr) {
                    hash_node(hash, *child.node);
                } else {
                    hash_u64(hash, 0);
                }
            }
            break;
        case RawPropertySectionType::HashedVariants:
            for (const RawPropertyHashedVariant &entry : section.hashed_variants) {
                hash_u32(hash, entry.id);
                hash_variant(hash, entry.variant);
            }
            break;
        }
    }
}

// --- authored `.fsm` helpers -------------------------------------------------

std::string variant_text(const RawPropertyVariant *value) {
    if (value == nullptr) {
        return {};
    }
    switch (value->type) {
    case RawPropertyVariantType::Bytes:
        return std::string(value->byte_data.begin(), value->byte_data.end());
    case RawPropertyVariantType::Int32:
        return std::to_string(value->int32_value);
    case RawPropertyVariantType::Float32: {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.9g", static_cast<double>(value->float32_value));
        return buffer;
    }
    default:
        return {};
    }
}

void read_bindings(const RawPropertyNode &parent, std::string_view name,
                   std::map<std::string, std::string> &out) {
    const RawPropertyNode *node = parent.find_named_child(name);
    if (node == nullptr) {
        return;
    }
    for (const RawPropertySection &section : node->sections) {
        if (section.type != RawPropertySectionType::NamedVariants) {
            continue;
        }
        for (const RawPropertyNamedVariant &entry : section.named_variants) {
            const RawPropertyVariant &value = entry.variant;
            if (value.type == RawPropertyVariantType::Bytes) {
                out.emplace(entry.name,
                            std::string(value.byte_data.begin(), value.byte_data.end()));
            } else if (value.type == RawPropertyVariantType::Int32) {
                out.emplace(entry.name, std::to_string(value.int32_value));
            } else if (value.type == RawPropertyVariantType::Float32) {
                char buffer[32];
                std::snprintf(buffer, sizeof(buffer), "%.9g",
                              static_cast<double>(value.float32_value));
                out.emplace(entry.name, buffer);
            }
        }
    }
}

// --- cooked `.bfsm` helpers --------------------------------------------------

std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

float read_f32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    float value = 0.0f;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

bool printable_name(std::span<const std::uint8_t> bytes, std::size_t offset, std::uint32_t length) {
    if (length == 0 || length > 4096 || offset + length > bytes.size()) {
        return false;
    }
    for (std::uint32_t i = 0; i < length; ++i) {
        const unsigned char c = bytes[offset + i];
        if (c < 32 || c >= 127) {
            return false;
        }
    }
    return true;
}

const char *cooked_type_name(std::uint8_t type_id) noexcept {
    switch (type_id) {
    case 0:
        return "untyped";
    case 1:
        return "agent_ref";
    case 2:
        return "vehicle_ref";
    case 3:
        return "interest_point_ref";
    case 4:
        return "float";
    case 5:
        return "int";
    case 6:
        return "string";
    case 7:
        return "vector3";
    default:
        return nullptr;
    }
}

struct ChainEntry {
    std::string name;
    std::uint8_t type_id = 0;
    std::string text;
    double number = 0.0;
    bool is_text = false;
    bool is_number = false;
};

bool parse_chain(std::span<const std::uint8_t> bytes, std::size_t start, std::size_t &end,
                 std::vector<ChainEntry> &out, std::uint32_t type3_extra) {
    std::size_t pos = start;
    out.clear();
    while (pos + 4 <= bytes.size()) {
        const std::uint32_t name_length = read_u32(bytes, pos);
        if (!printable_name(bytes, pos + 4, name_length)) {
            break;
        }
        const std::size_t name_offset = pos + 4;
        pos = name_offset + name_length;
        if (pos >= bytes.size()) {
            break;
        }
        const std::uint8_t type_id = bytes[pos];
        ++pos;
        ChainEntry entry;
        entry.type_id = type_id;
        entry.name.assign(reinterpret_cast<const char *>(bytes.data() + name_offset), name_length);
        if (type_id == 1 || type_id == 2 || type_id == 6 || type_id == 7) {
            if (pos + 4 > bytes.size()) {
                break;
            }
            const std::uint32_t length = read_u32(bytes, pos);
            pos += 4;
            if (length > 4096 || pos + length > bytes.size()) {
                break;
            }
            entry.is_text = true;
            entry.text.assign(reinterpret_cast<const char *>(bytes.data() + pos), length);
            pos += length;
        } else if (type_id == 3) {
            // interest_point_ref: u32 name length + name, followed by either a
            // second length-prefixed string or an opaque u32 id + flag.
            if (pos + 4 > bytes.size()) {
                break;
            }
            const std::uint32_t length = read_u32(bytes, pos);
            pos += 4;
            if (length > 4096 || pos + length + type3_extra > bytes.size()) {
                break;
            }
            entry.is_text = true;
            entry.text.assign(reinterpret_cast<const char *>(bytes.data() + pos), length);
            pos += length;
            bool second_string = false;
            if (type3_extra == 0 && pos + 5 <= bytes.size()) {
                const std::uint8_t second_type = bytes[pos];
                const std::uint32_t second_length = read_u32(bytes, pos + 1);
                if (second_type >= 1 && second_type <= 7 && second_type != 3 &&
                    second_length <= 4096 && pos + 5 + second_length <= bytes.size() &&
                    (second_length == 0 || printable_name(bytes, pos + 5, second_length))) {
                    pos += 5 + second_length;
                    second_string = true;
                }
            }
            if (!second_string) {
                pos += type3_extra;
            }
        } else if (type_id == 0) {
            // Authored variable without a type: a bare type byte, no payload.
        } else if (type_id == 5) {
            if (pos + 4 > bytes.size()) {
                break;
            }
            const std::int32_t value = static_cast<std::int32_t>(read_u32(bytes, pos));
            pos += 4;
            entry.is_number = true;
            entry.number = static_cast<double>(value);
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%d", value);
            entry.text = buffer;
        } else if (type_id == 4) {
            if (pos + 4 > bytes.size()) {
                break;
            }
            const float value = read_f32(bytes, pos);
            pos += 4;
            if (!std::isfinite(value)) {
                break;
            }
            entry.is_number = true;
            entry.number = static_cast<double>(value);
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%.9g", static_cast<double>(value));
            entry.text = buffer;
        } else {
            break;
        }
        out.push_back(std::move(entry));
    }
    end = pos;
    return !out.empty();
}

bool parse_string_table(std::span<const std::uint8_t> bytes, std::size_t offset,
                        std::vector<std::string> &out) {
    if (offset + 4 > bytes.size()) {
        return false;
    }
    const std::uint32_t count = read_u32(bytes, offset);
    if (count > 4096) {
        return false;
    }
    std::size_t pos = offset + 4;
    out.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        if (pos + 4 > bytes.size()) {
            return false;
        }
        const std::uint32_t length = read_u32(bytes, pos);
        pos += 4;
        if (length > 4096 || pos + length > bytes.size()) {
            return false;
        }
        out.emplace_back(reinterpret_cast<const char *>(bytes.data() + pos), length);
        pos += length;
    }
    for (; pos < bytes.size(); ++pos) {
        if (bytes[pos] != 0) {
            return false;
        }
    }
    return true;
}

// Fills `out` from a candidate chain. Returns true only when the header, the
// chain and the tail all consume consistently.
bool parse_with_chain(std::span<const std::uint8_t> bytes, std::string_view source_name,
                      std::size_t chain_start, std::size_t chain_end,
                      const std::vector<ChainEntry> &chain, JcCookedBehaviour &out) {
    out = JcCookedBehaviour{};
    out.source_name = std::string(source_name);
    std::vector<std::uint32_t> header;
    if (chain_start < 5) {
        out.error = "chain too close to payload start";
        return false;
    }
    for (std::size_t offset = 1; offset + 4 <= chain_start - 4; offset += 4) {
        header.push_back(read_u32(bytes, offset));
    }
    if (header.size() < 8) {
        out.error = "header too small";
        return false;
    }
    out.version = bytes[0];
    out.chain_count = read_u32(bytes, chain_start - 4);
    out.start_state = header[0];
    out.done_state = header[1];
    out.failed_state = header[2];
    const std::uint32_t state_count = header[3];
    if (state_count == 0 || state_count > 4096) {
        out.error = "implausible state count";
        return false;
    }
    std::size_t pos = 4;
    if (pos + 3ull * state_count > header.size()) {
        out.error = "state table truncated";
        return false;
    }
    out.states.reserve(state_count);
    for (std::uint32_t i = 0; i < state_count; ++i) {
        out.states.push_back({header[pos], header[pos + 1], header[pos + 2]});
        pos += 3;
    }
    if (pos >= header.size()) {
        out.error = "input table header truncated";
        return false;
    }
    const std::uint32_t input_count = header[pos++];
    if (input_count > 4096) {
        out.error = "implausible input count";
        return false;
    }
    if (pos + 3ull * input_count > header.size()) {
        out.error = "input table truncated";
        return false;
    }
    out.inputs.reserve(input_count);
    for (std::uint32_t i = 0; i < input_count; ++i) {
        out.inputs.push_back({header[pos + 2], header[pos], header[pos + 1]});
        pos += 3;
    }
    if (pos >= header.size()) {
        out.error = "action table header truncated";
        return false;
    }
    const std::uint32_t action_count = header[pos++];
    if (action_count > 4096) {
        out.error = "implausible action count";
        return false;
    }
    if (pos + 2ull * action_count > header.size()) {
        out.error = "action table truncated";
        return false;
    }
    out.actions.reserve(action_count);
    for (std::uint32_t i = 0; i < action_count; ++i) {
        JcCookedActionRecord action;
        action.class_tag = header[pos + 1];
        action.value = header[pos];
        action.stem = (action.class_tag & 1u) != 0;
        out.actions.push_back(action);
        pos += 2;
    }
    if (pos >= header.size()) {
        out.error = "transition table header truncated";
        return false;
    }
    const std::uint32_t transition_count = header[pos++];
    if (transition_count > 4096) {
        out.error = "implausible transition count";
        return false;
    }
    if (pos + 3ull * transition_count > header.size()) {
        out.error = "transition table truncated";
        return false;
    }
    out.transition_targets.reserve(transition_count);
    std::vector<std::uint32_t> transition_ids;
    std::vector<std::uint32_t> transition_flags;
    transition_ids.reserve(transition_count);
    transition_flags.reserve(transition_count);
    for (std::uint32_t i = 0; i < transition_count; ++i) {
        out.transition_targets.push_back(header[pos]);
        transition_ids.push_back(header[pos + 1]);
        transition_flags.push_back(header[pos + 2]);
        pos += 3;
    }
    if (header.size() < pos + 3 || pos != header.size() - 3) {
        out.error = "transition table does not land on the trailer";
        return false;
    }
    out.variable_count = header[header.size() - 1];
    if (header[header.size() - 2] != out.variable_count) {
        // The trailer is (reserved, variable_count, variable_count) on every
        // other shipped cache; a few copies write a zero middle word. The
        // final word still splits the chain.
        if (header[header.size() - 2] != 0 || out.variable_count > chain.size()) {
            out.error = "variable-count trailer mismatch";
            return false;
        }
        out.trailer_pair_variant = true;
    }
    if (out.variable_count > chain.size()) {
        out.error = "variable count exceeds chain";
        return false;
    }
    out.variables.reserve(out.variable_count);
    for (std::uint32_t i = 0; i < out.variable_count; ++i) {
        JcCookedVariable variable;
        variable.name = chain[i].name;
        variable.type_id = chain[i].type_id;
        if (const char *name = cooked_type_name(chain[i].type_id)) {
            variable.type = name;
        }
        variable.value = chain[i].text;
        variable.is_text = chain[i].is_text;
        variable.is_number = chain[i].is_number;
        variable.number = chain[i].number;
        out.variables.push_back(std::move(variable));
    }
    for (std::size_t i = out.variable_count; i < chain.size(); ++i) {
        out.constants.push_back(chain[i].text);
    }

    std::vector<std::uint32_t> words;
    for (std::size_t offset = chain_end; offset + 4 <= bytes.size(); offset += 4) {
        words.push_back(read_u32(bytes, offset));
    }
    if (words.empty()) {
        out.error = "tail missing";
        return false;
    }
    out.tail_offset = chain_end;
    std::size_t at = 0;
    const std::uint32_t group_count = words[at++];
    if (group_count > 4096) {
        out.error = "implausible group count";
        return false;
    }
    out.groups.reserve(group_count);
    for (std::uint32_t i = 0; i < group_count; ++i) {
        JcCookedGroup group;
        if (at >= words.size()) {
            out.error = "group table truncated";
            return false;
        }
        const std::uint32_t in_count = words[at++];
        if (in_count > 4096 || at + in_count > words.size()) {
            out.error = "group in-bindings truncated";
            return false;
        }
        for (std::uint32_t b = 0; b < in_count; ++b) {
            const std::uint32_t word = words[at++];
            group.invars.push_back({static_cast<std::uint16_t>(word & 0xffff), word >> 16});
        }
        if (at >= words.size()) {
            out.error = "group out-count missing";
            return false;
        }
        const std::uint32_t out_count = words[at++];
        if (out_count > 4096 || at + out_count > words.size()) {
            out.error = "group out-bindings truncated";
            return false;
        }
        for (std::uint32_t b = 0; b < out_count; ++b) {
            const std::uint32_t word = words[at++];
            group.outvars.push_back({static_cast<std::uint16_t>(word & 0xffff), word >> 16});
        }
        out.groups.push_back(std::move(group));
    }
    if (at >= words.size()) {
        out.error = "transition-input count missing";
        return false;
    }
    const std::uint32_t tail_transitions = words[at++];
    if (tail_transitions != transition_count) {
        out.error = "tail transition count disagrees with header";
        return false;
    }
    std::vector<std::vector<std::uint32_t>> transition_inputs(tail_transitions);
    for (std::uint32_t i = 0; i < tail_transitions; ++i) {
        if (at >= words.size()) {
            out.error = "transition input list truncated";
            return false;
        }
        const std::uint32_t count = words[at++];
        if (count > 4096 || at + count > words.size()) {
            out.error = "transition input list overruns";
            return false;
        }
        transition_inputs[i].assign(words.begin() + static_cast<std::ptrdiff_t>(at),
                                    words.begin() + static_cast<std::ptrdiff_t>(at + count));
        for (const std::uint32_t input : transition_inputs[i]) {
            if (input >= input_count) {
                out.error = "transition input index out of range";
                return false;
            }
        }
        at += count;
    }
    if (at >= words.size()) {
        out.error = "source-state count missing";
        return false;
    }
    const std::uint32_t source_state_count = words[at++];
    if (source_state_count > 4096) {
        out.error = "implausible source-state count";
        return false;
    }
    out.source_lists.reserve(source_state_count);
    for (std::uint32_t i = 0; i < source_state_count; ++i) {
        if (at >= words.size()) {
            out.error = "source-state list truncated";
            return false;
        }
        const std::uint32_t count = words[at++];
        if (count > 4096 || at + count > words.size()) {
            out.error = "source-state list overruns";
            return false;
        }
        std::vector<std::uint32_t> list(words.begin() + static_cast<std::ptrdiff_t>(at),
                                        words.begin() + static_cast<std::ptrdiff_t>(at + count));
        for (const std::uint32_t id : list) {
            if (id >= transition_count) {
                out.error = "source-state transition id out of range";
                return false;
            }
        }
        out.source_lists.push_back(std::move(list));
        at += count;
    }
    const std::size_t trailing_start = at;
    out.trailing_offset = chain_end + 4 * trailing_start;
    bool strings_ok = false;
    for (std::size_t offset = trailing_start; offset < words.size(); ++offset) {
        const std::size_t byte_offset = chain_end + 4 * offset;
        if (byte_offset + 4 > bytes.size()) {
            break;
        }
        if (read_u32(bytes, byte_offset) == 0) {
            continue; // a zero count is only accepted at end-of-file below
        }
        std::vector<std::string> strings;
        if (!parse_string_table(bytes, byte_offset, strings)) {
            continue;
        }
        out.action_strings = std::move(strings);
        out.action_strings_offset = byte_offset;
        out.trailing_words.assign(words.begin() + static_cast<std::ptrdiff_t>(trailing_start),
                                  words.begin() + static_cast<std::ptrdiff_t>(offset));
        strings_ok = true;
        break;
    }
    if (!strings_ok) {
        // Accept an explicit zero-string table only as the last word.
        const std::size_t last = words.size() - 1;
        const std::size_t byte_offset = chain_end + 4 * last;
        if (byte_offset + 4 <= bytes.size() && read_u32(bytes, byte_offset) == 0) {
            out.action_strings.clear();
            out.action_strings_offset = byte_offset;
            out.trailing_words.assign(words.begin() + static_cast<std::ptrdiff_t>(trailing_start),
                                      words.begin() + static_cast<std::ptrdiff_t>(last));
            strings_ok = true;
        }
    }
    if (!strings_ok) {
        out.trailing_words.assign(words.begin() + static_cast<std::ptrdiff_t>(trailing_start),
                                  words.end());
    }
    out.transitions.reserve(tail_transitions);
    for (std::uint32_t i = 0; i < tail_transitions; ++i) {
        JcCookedTransition transition;
        transition.id = transition_ids[i];
        transition.target_state = out.transition_targets[i];
        transition.flag = transition_flags[i];
        transition.inputs = transition_inputs[i];
        out.transitions.push_back(std::move(transition));
    }
    for (std::uint32_t state = 0; state < out.states.size(); ++state) {
        const std::uint32_t list_index = out.states[state].source_list_index;
        if (list_index == kNoIndex) {
            continue;
        }
        if (list_index >= out.source_lists.size()) {
            out.error = "state source-list index out of range";
            return false;
        }
        for (const std::uint32_t id : out.source_lists[list_index]) {
            out.transitions[id].sources.push_back(state);
        }
    }
    // Action -> group linkage: derive each action record's unanimous group.
    {
        std::vector<char> seen(out.actions.size(), 0);
        std::vector<char> conflicted(out.actions.size(), 0);
        for (const JcCookedStateRecord &state : out.states) {
            const std::uint32_t index = state.action_index;
            if (index == kNoIndex || index >= out.actions.size()) {
                continue;
            }
            const std::uint32_t valid_group =
                state.group_index < out.groups.size() ? state.group_index : kNoIndex;
            JcCookedActionRecord &action = out.actions[index];
            if (!seen[index]) {
                seen[index] = 1;
                action.group_index = valid_group;
            } else if (!conflicted[index] && action.group_index != valid_group) {
                conflicted[index] = 1;
                action.group_index = kNoIndex;
            }
        }
    }
    if (!out.action_strings.empty()) {
        std::uint32_t candidate = 0;
        bool ambiguous = false;
        std::vector<bool> used(out.action_strings.size(), false);
        for (const JcCookedActionRecord &action : out.actions) {
            if (action.value >= out.action_strings.size()) {
                continue;
            }
            used[action.value] = true;
            if (candidate == 0) {
                candidate = action.class_tag;
            } else if (candidate != action.class_tag) {
                ambiguous = true;
            }
        }
        const bool all_used =
            std::all_of(used.begin(), used.end(), [](bool value) { return value; });
        if (!ambiguous && all_used && candidate != 0) {
            out.stem_tag = candidate;
        }
    }
    out.transition_graph_resolved = out.version == 3;
    out.parsed = true;
    return true;
}

} // namespace

// --- JcFsmGraph --------------------------------------------------------------

const JcFsmVariable *JcFsmGraph::variable(std::string_view name) const noexcept {
    for (const JcFsmVariable &value : variables) {
        if (value.name == name) {
            return &value;
        }
    }
    return nullptr;
}

const JcFsmInput *JcFsmGraph::input(std::string_view name) const noexcept {
    for (const JcFsmInput &value : inputs) {
        if (value.name == name) {
            return &value;
        }
    }
    return nullptr;
}

const JcFsmState *JcFsmGraph::state(std::string_view name) const noexcept {
    for (const JcFsmState &value : states) {
        if (value.name == name) {
            return &value;
        }
    }
    return nullptr;
}

std::uint32_t JcFsmGraph::state_index(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < states.size(); ++i) {
        if (states[i].name == name) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return kNoIndex;
}

std::uint32_t JcFsmGraph::input_index(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (inputs[i].name == name) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return kNoIndex;
}

float JcFsmGraph::number(std::string_view name, float fallback, bool *resolved) const noexcept {
    const JcFsmVariable *value = variable(name);
    if (value == nullptr || value->value.empty()) {
        if (resolved != nullptr) {
            *resolved = false;
        }
        return fallback;
    }
    char *end = nullptr;
    const float parsed = std::strtof(value->value.c_str(), &end);
    if (end == value->value.c_str() || !std::isfinite(parsed)) {
        if (resolved != nullptr) {
            *resolved = false;
        }
        return fallback;
    }
    if (resolved != nullptr) {
        *resolved = true;
    }
    return parsed;
}

std::string JcFsmGraph::text(std::string_view name, std::string_view fallback) const {
    const JcFsmVariable *value = variable(name);
    if (value == nullptr || value->value.empty()) {
        return std::string(fallback);
    }
    return value->value;
}

bool JcFsmGraph::action_is_stem(std::string_view action) noexcept {
    return action.size() > 4 && action.substr(action.size() - 4) == ".xml";
}

std::string JcFsmGraph::action_stem(std::string_view action) {
    std::string text(action);
    const auto slash = text.find_last_of("\\/");
    if (slash != std::string::npos) {
        text.erase(0, slash + 1);
    }
    const auto dot = text.find_last_of('.');
    if (dot != std::string::npos) {
        text.erase(dot);
    }
    return text;
}

std::uint64_t JcFsmGraph::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    if (raw_root != nullptr) {
        hash_node(hash, *raw_root);
    }
    // The typed start/done/failed names can come from `_states` as well, so
    // they are hashed explicitly as the semantic view of the tree.
    hash_text(hash, start_state);
    hash_text(hash, done_state);
    hash_text(hash, failed_state);
    return hash;
}

JCResult<JcFsmGraph> jc_parse_fsm(std::span<const std::uint8_t> bytes, std::string_view source) {
    JcFsmGraph graph;
    graph.source_name = std::string(source);
    auto roots = raw_property_parse_root_list(bytes, source);
    if (!roots) {
        return JCResult<JcFsmGraph>::err(std::move(roots.error()));
    }
    std::vector<RawPropertyNode> &root_list = roots.value();
    std::size_t root_index = std::numeric_limits<std::size_t>::max();
    for (std::size_t i = 0; i < root_list.size(); ++i) {
        if (root_list[i].find_named_child("_fsm") != nullptr) {
            root_index = i;
            break;
        }
    }
    if (root_index == std::numeric_limits<std::size_t>::max()) {
        graph.error = "no '_fsm' node";
        return JCResult<JcFsmGraph>::ok(std::move(graph));
    }
    const RawPropertyNode *root = root_list[root_index].find_named_child("_fsm");
    if (root == nullptr) {
        graph.error = "no '_fsm' node";
        return JCResult<JcFsmGraph>::ok(std::move(graph));
    }

    if (const RawPropertyNode *variables = root->find_named_child("_variables")) {
        for (const RawPropertySection &section : variables->sections) {
            if (section.type != RawPropertySectionType::NamedChildren) {
                continue;
            }
            for (const RawPropertyNamedChild &child : section.named_children) {
                if (child.node == nullptr) {
                    continue;
                }
                JcFsmVariable variable;
                variable.name = child.name;
                variable.type = variant_text(child.node->find_named_variant("_type"));
                variable.value = variant_text(child.node->find_named_variant("_value"));
                graph.variables.push_back(std::move(variable));
            }
        }
    }

    if (const RawPropertyNode *inputs = root->find_named_child("_inputs")) {
        for (const RawPropertySection &section : inputs->sections) {
            if (section.type != RawPropertySectionType::NamedChildren) {
                continue;
            }
            for (const RawPropertyNamedChild &child : section.named_children) {
                if (child.node == nullptr) {
                    continue;
                }
                JcFsmInput input;
                input.name = child.name;
                input.class_name = variant_text(child.node->find_named_variant("_class"));
                if (const RawPropertyVariant *negated = child.node->find_named_variant("_neg");
                    negated != nullptr && negated->type == RawPropertyVariantType::Int32) {
                    input.negated = negated->int32_value != 0;
                }
                read_bindings(*child.node, "_invars", input.invars);
                read_bindings(*child.node, "_outvars", input.outvars);
                graph.inputs.push_back(std::move(input));
            }
        }
    }

    if (const RawPropertyNode *states = root->find_named_child("_states")) {
        for (const RawPropertySection &section : states->sections) {
            if (section.type != RawPropertySectionType::NamedChildren) {
                continue;
            }
            for (const RawPropertyNamedChild &child : section.named_children) {
                if (child.node == nullptr) {
                    continue;
                }
                JcFsmState state;
                state.name = child.name;
                state.action = variant_text(child.node->find_named_variant("_action"));
                read_bindings(*child.node, "_invars", state.invars);
                read_bindings(*child.node, "_outvars", state.outvars);
                graph.states.push_back(std::move(state));
            }
        }
    }

    if (const RawPropertyNode *transitions = root->find_named_child("_transitions")) {
        for (const RawPropertySection &section : transitions->sections) {
            if (section.type != RawPropertySectionType::NamedChildren) {
                continue;
            }
            for (const RawPropertyNamedChild &child : section.named_children) {
                if (child.node == nullptr) {
                    continue;
                }
                JcFsmTransition transition;
                transition.name = child.name;
                transition.target = variant_text(child.node->find_named_variant("_target"));
                if (const RawPropertyNode *transition_inputs =
                        child.node->find_named_child("_inputs")) {
                    for (const RawPropertySection &input_section : transition_inputs->sections) {
                        if (input_section.type != RawPropertySectionType::NamedVariants) {
                            continue;
                        }
                        for (const RawPropertyNamedVariant &entry : input_section.named_variants) {
                            transition.inputs.push_back(entry.name);
                        }
                    }
                }
                if (const RawPropertyNode *sources = child.node->find_named_child("_sources")) {
                    for (const RawPropertySection &source_section : sources->sections) {
                        if (source_section.type != RawPropertySectionType::NamedVariants) {
                            continue;
                        }
                        for (const RawPropertyNamedVariant &entry : source_section.named_variants) {
                            transition.sources.push_back(entry.name);
                        }
                    }
                }
                graph.transitions.push_back(std::move(transition));
            }
        }
    }

    graph.start_state = variant_text(root->find_named_variant("_start_state"));
    graph.done_state = variant_text(root->find_named_variant("_done_state"));
    graph.failed_state = variant_text(root->find_named_variant("_failed_state"));
    // Some short graphs author these on the `_states` node instead.
    if (const RawPropertyNode *states = root->find_named_child("_states")) {
        if (graph.start_state.empty()) {
            graph.start_state = variant_text(states->find_named_variant("_start_state"));
        }
        if (graph.done_state.empty()) {
            graph.done_state = variant_text(states->find_named_variant("_done_state"));
        }
        if (graph.failed_state.empty()) {
            graph.failed_state = variant_text(states->find_named_variant("_failed_state"));
        }
    }

    // Resolve the reference indices; dangling references keep kNoIndex.
    for (JcFsmTransition &transition : graph.transitions) {
        transition.target_index = graph.state_index(transition.target);
        transition.source_indices.reserve(transition.sources.size());
        for (const std::string &source_name : transition.sources) {
            transition.source_indices.push_back(graph.state_index(source_name));
        }
        transition.input_indices.reserve(transition.inputs.size());
        for (const std::string &input_name : transition.inputs) {
            transition.input_indices.push_back(graph.input_index(input_name));
        }
    }

    // Validate the authored references without repairing them.
    for (const JcFsmInput &input : graph.inputs) {
        if (input.class_name.empty()) {
            graph.unresolved.push_back("input '" + input.name + "' has no _class");
        }
    }
    for (const JcFsmTransition &transition : graph.transitions) {
        if (transition.target.empty()) {
            graph.unresolved.push_back("transition '" + transition.name + "' has no _target");
        } else if (graph.state(transition.target) == nullptr) {
            graph.unresolved.push_back("transition '" + transition.name +
                                       "' targets unknown state '" + transition.target + "'");
        }
        for (const std::string &source : transition.sources) {
            if (graph.state(source) == nullptr) {
                graph.unresolved.push_back("transition '" + transition.name +
                                           "' sources unknown state '" + source + "'");
            }
        }
        for (const std::string &input : transition.inputs) {
            if (graph.input(input) == nullptr) {
                graph.unresolved.push_back("transition '" + transition.name +
                                           "' references unknown input '" + input + "'");
            }
        }
    }
    if (!graph.start_state.empty() && graph.state(graph.start_state) == nullptr) {
        graph.unresolved.push_back("start state '" + graph.start_state + "' is not declared");
    }
    if (graph.states.empty()) {
        graph.unresolved.push_back("no states");
    }
    graph.parsed = !graph.states.empty();
    // Keep the authored tree verbatim (unknown nodes included).
    graph.raw_root = std::make_shared<const RawPropertyNode>(std::move(root_list[root_index]));
    return JCResult<JcFsmGraph>::ok(std::move(graph));
}

std::vector<std::string> jc_fsm_action_stems(const JcFsmGraph &graph) {
    std::vector<std::string> stems;
    for (const JcFsmState &state : graph.states) {
        if (!JcFsmGraph::action_is_stem(state.action)) {
            continue;
        }
        const std::string stem = JcFsmGraph::action_stem(state.action);
        if (std::find(stems.begin(), stems.end(), stem) == stems.end()) {
            stems.push_back(stem);
        }
    }
    return stems;
}

// --- JcCookedBehaviour -------------------------------------------------------

const JcCookedVariable *JcCookedBehaviour::variable(std::string_view name) const noexcept {
    for (const JcCookedVariable &value : variables) {
        if (value.name == name) {
            return &value;
        }
    }
    return nullptr;
}

float JcCookedBehaviour::number(std::string_view name, float fallback,
                                bool *resolved) const noexcept {
    const JcCookedVariable *value = variable(name);
    if (value == nullptr || !value->is_number) {
        if (resolved != nullptr) {
            *resolved = false;
        }
        return fallback;
    }
    if (resolved != nullptr) {
        *resolved = true;
    }
    return static_cast<float>(value->number);
}

std::string JcCookedBehaviour::text(std::string_view name, std::string_view fallback) const {
    const JcCookedVariable *value = variable(name);
    if (value == nullptr || !value->is_text) {
        return std::string(fallback);
    }
    return value->value;
}

const JcCookedActionRecord *
JcCookedBehaviour::action_for_state(std::uint32_t state) const noexcept {
    if (state >= states.size()) {
        return nullptr;
    }
    const std::uint32_t index = states[state].action_index;
    if (index == kNoIndex || index >= actions.size()) {
        return nullptr;
    }
    return &actions[index];
}

const char *JcCookedBehaviour::action_string_for_state(std::uint32_t state) const noexcept {
    if (stem_tag == 0) {
        return nullptr;
    }
    const JcCookedActionRecord *action = action_for_state(state);
    if (action == nullptr || action->class_tag != stem_tag) {
        return nullptr;
    }
    if (action->value >= action_strings.size()) {
        return nullptr;
    }
    return action_strings[action->value].c_str();
}

std::size_t JcCookedBehaviour::flagged_transition_count() const noexcept {
    std::size_t count = 0;
    for (const JcCookedTransition &transition : transitions) {
        if (transition.flag != kNoIndex) {
            ++count;
        }
    }
    return count;
}

std::uint64_t JcCookedBehaviour::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash_u32(hash, version);
    hash_u32(hash, start_state);
    hash_u32(hash, done_state);
    hash_u32(hash, failed_state);
    hash_bool(hash, transition_graph_resolved);
    hash_u64(hash, static_cast<std::uint64_t>(states.size()));
    for (const JcCookedStateRecord &state : states) {
        hash_u32(hash, state.action_index);
        hash_u32(hash, state.group_index);
        hash_u32(hash, state.source_list_index);
    }
    hash_u64(hash, static_cast<std::uint64_t>(inputs.size()));
    for (const JcCookedInputRecord &input : inputs) {
        hash_u32(hash, input.class_tag);
        hash_u32(hash, input.field_a);
        hash_u32(hash, input.field_b);
    }
    hash_u64(hash, static_cast<std::uint64_t>(actions.size()));
    for (const JcCookedActionRecord &action : actions) {
        hash_u32(hash, action.class_tag);
        hash_u32(hash, action.value);
        hash_bool(hash, action.stem);
        hash_u32(hash, action.group_index);
    }
    hash_u64(hash, static_cast<std::uint64_t>(transition_targets.size()));
    for (const std::uint32_t target : transition_targets) {
        hash_u32(hash, target);
    }
    hash_u32(hash, variable_count);
    hash_bool(hash, trailer_pair_variant);
    hash_u32(hash, chain_count);
    hash_u64(hash, static_cast<std::uint64_t>(variables.size()));
    for (const JcCookedVariable &variable : variables) {
        hash_text(hash, variable.name);
        hash_u32(hash, variable.type_id);
        hash_text(hash, variable.type);
        hash_text(hash, variable.value);
        hash_bool(hash, variable.is_text);
        hash_bool(hash, variable.is_number);
        hash_f64(hash, variable.number);
    }
    hash_u64(hash, static_cast<std::uint64_t>(constants.size()));
    for (const std::string &constant : constants) {
        hash_text(hash, constant);
    }
    hash_u64(hash, static_cast<std::uint64_t>(groups.size()));
    for (const JcCookedGroup &group : groups) {
        hash_u64(hash, static_cast<std::uint64_t>(group.invars.size()));
        for (const JcCookedBinding &binding : group.invars) {
            hash_u32(hash, binding.position);
            hash_u32(hash, binding.variable);
        }
        hash_u64(hash, static_cast<std::uint64_t>(group.outvars.size()));
        for (const JcCookedBinding &binding : group.outvars) {
            hash_u32(hash, binding.position);
            hash_u32(hash, binding.variable);
        }
    }
    hash_u64(hash, static_cast<std::uint64_t>(transitions.size()));
    for (const JcCookedTransition &transition : transitions) {
        hash_u32(hash, transition.id);
        hash_u32(hash, transition.target_state);
        hash_u32(hash, transition.flag);
        hash_u64(hash, static_cast<std::uint64_t>(transition.inputs.size()));
        for (const std::uint32_t input : transition.inputs) {
            hash_u32(hash, input);
        }
        hash_u64(hash, static_cast<std::uint64_t>(transition.sources.size()));
        for (const std::uint32_t source : transition.sources) {
            hash_u32(hash, source);
        }
    }
    hash_u64(hash, static_cast<std::uint64_t>(source_lists.size()));
    for (const std::vector<std::uint32_t> &list : source_lists) {
        hash_u64(hash, static_cast<std::uint64_t>(list.size()));
        for (const std::uint32_t id : list) {
            hash_u32(hash, id);
        }
    }
    hash_u64(hash, static_cast<std::uint64_t>(trailing_words.size()));
    for (const std::uint32_t word : trailing_words) {
        hash_u32(hash, word);
    }
    hash_u64(hash, static_cast<std::uint64_t>(action_strings.size()));
    for (const std::string &text : action_strings) {
        hash_text(hash, text);
    }
    hash_u32(hash, stem_tag);
    return hash;
}

JCResult<JcCookedBehaviour> jc_parse_cooked_fsm(std::span<const std::uint8_t> bytes,
                                                std::string_view source) {
    JcCookedBehaviour last;
    last.source_name = std::string(source);
    if (bytes.size() < 32) {
        return JCResult<JcCookedBehaviour>::err(
            JCError{JCErrorCode::malformed, std::string(source), 0, "payload too small"});
    }
    std::size_t best_chain_size = 0;
    for (std::size_t start = 4; start + 8 < bytes.size(); ++start) {
        const std::uint32_t prefix = read_u32(bytes, start - 4);
        if (prefix == 0 || prefix > 4096) {
            continue;
        }
        const std::uint32_t name_length = read_u32(bytes, start);
        if (!printable_name(bytes, start + 4, name_length)) {
            continue;
        }
        for (const std::uint32_t type3_extra : {0u, 1u, 5u}) {
            std::size_t end = 0;
            std::vector<ChainEntry> chain;
            if (!parse_chain(bytes, start, end, chain, type3_extra)) {
                continue;
            }
            if (chain.size() != prefix && chain.size() + 1 != prefix) {
                continue;
            }
            JcCookedBehaviour candidate;
            if (parse_with_chain(bytes, source, start, end, chain, candidate)) {
                return JCResult<JcCookedBehaviour>::ok(std::move(candidate));
            }
            if (chain.size() >= best_chain_size) {
                best_chain_size = chain.size();
                last = std::move(candidate);
            }
        }
    }
    // Some cooked graphs have an empty name/value chain: their layout still
    // has the zero chain-count word directly before the tail, so accept an
    // empty chain only when the complete header/tail validates.
    for (std::size_t tail_start = 4; tail_start + 8 < bytes.size(); ++tail_start) {
        if (read_u32(bytes, tail_start - 4) != 0) {
            continue;
        }
        const std::vector<ChainEntry> empty;
        JcCookedBehaviour candidate;
        if (parse_with_chain(bytes, source, tail_start, tail_start, empty, candidate)) {
            return JCResult<JcCookedBehaviour>::ok(std::move(candidate));
        }
    }
    std::string reason = last.error.empty() ? "no variable chain found" : last.error;
    return JCResult<JcCookedBehaviour>::err(
        JCError{JCErrorCode::malformed, std::string(source), 0, std::move(reason)});
}

std::uint64_t JcCookedAlignment::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash_bool(hash, validated);
    hash_bool(hash, exact);
    hash_u32(hash, static_cast<std::uint32_t>(solutions));
    hash_text(hash, dropped_input);
    hash_text(hash, dropped_transition);
    hash_text(hash, dropped_source);
    hash_u64(hash, static_cast<std::uint64_t>(state_names.size()));
    for (const std::string &name : state_names) {
        hash_text(hash, name);
    }
    hash_u64(hash, static_cast<std::uint64_t>(input_names.size()));
    for (const std::string &name : input_names) {
        hash_text(hash, name);
    }
    hash_text(hash, error);
    return hash;
}

// --- cooked/authored alignment ----------------------------------------------

namespace {

struct AlignTransition {
    std::string name;
    std::uint32_t target = 0;
    std::vector<std::uint32_t> sources;
    std::vector<std::string> inputs;
};

struct AlignSearch {
    const JcCookedBehaviour &cooked;
    const std::vector<AlignTransition> &authored;
    const JcFsmGraph &authored_graph;
    const std::vector<std::string> &cooked_stems;
    std::vector<std::vector<std::uint32_t>> cooked_sources;
    std::vector<std::uint32_t> cooked_out;
    std::vector<std::uint32_t> cooked_in;
    std::vector<std::uint32_t> authored_out;
    std::vector<std::uint32_t> authored_in;
    std::vector<std::vector<std::uint32_t>> candidates;
    std::vector<std::uint32_t> order;
    std::vector<std::int32_t> mapping; // cooked -> authored, -1 unassigned
    std::vector<bool> used;
    std::vector<std::string> input_names;
    std::vector<std::string> best_state_names;
    std::vector<std::string> best_input_names;
    std::uint64_t budget = 200000;
    int solutions = 0;
    int best_score = -1;
    int best_count = 0;
    bool exhausted = false;

    AlignSearch(const JcCookedBehaviour &cooked_, const std::vector<AlignTransition> &authored_,
                const JcFsmGraph &authored_graph_, const std::vector<std::string> &cooked_stems_,
                std::vector<std::vector<std::uint32_t>> cooked_sources_)
        : cooked(cooked_), authored(authored_), authored_graph(authored_graph_),
          cooked_stems(cooked_stems_), cooked_sources(std::move(cooked_sources_)) {}

    int stem_score() const {
        int score = 0;
        for (std::size_t i = 0; i < mapping.size(); ++i) {
            if (mapping[i] < 0 || cooked_stems[i].empty()) {
                continue;
            }
            const JcFsmState &state = authored_graph.states[static_cast<std::size_t>(mapping[i])];
            if (JcFsmGraph::action_is_stem(state.action) &&
                JcFsmGraph::action_stem(state.action) == cooked_stems[i]) {
                ++score;
            }
        }
        return score;
    }

    static bool same_sources(std::vector<std::uint32_t> a, std::vector<std::uint32_t> b) {
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        return a == b;
    }

    bool partial_ok() const {
        for (std::size_t t = 0; t < cooked_sources.size(); ++t) {
            const auto &sources = cooked_sources[t];
            const auto target = cooked.transitions[t].target_state;
            if (target >= mapping.size()) {
                return false;
            }
            bool complete = mapping[target] >= 0;
            std::vector<std::uint32_t> mapped;
            mapped.reserve(sources.size());
            for (const std::uint32_t source : sources) {
                if (source >= mapping.size()) {
                    complete = false;
                    break;
                }
                if (mapping[source] < 0) {
                    complete = false;
                    break;
                }
                mapped.push_back(static_cast<std::uint32_t>(mapping[source]));
            }
            if (!complete) {
                continue;
            }
            bool found = false;
            for (const AlignTransition &candidate : authored) {
                if (candidate.target != static_cast<std::uint32_t>(mapping[target])) {
                    continue;
                }
                if (candidate.inputs.size() != cooked.transitions[t].inputs.size()) {
                    continue;
                }
                if (same_sources(mapped, candidate.sources)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }
        return true;
    }

    bool derive_inputs() {
        const std::size_t transition_count = cooked.transitions.size();
        std::vector<std::vector<std::size_t>> candidates_by_transition(transition_count);
        for (std::size_t t = 0; t < transition_count; ++t) {
            std::vector<std::uint32_t> mapped;
            mapped.reserve(cooked_sources[t].size());
            for (const std::uint32_t source : cooked_sources[t]) {
                if (source >= mapping.size() || mapping[source] < 0) {
                    return false;
                }
                mapped.push_back(static_cast<std::uint32_t>(mapping[source]));
            }
            const std::uint32_t target_state = cooked.transitions[t].target_state;
            if (target_state >= mapping.size() || mapping[target_state] < 0) {
                return false;
            }
            const auto target = static_cast<std::uint32_t>(mapping[target_state]);
            for (std::size_t a = 0; a < authored.size(); ++a) {
                if (authored[a].target != target) {
                    continue;
                }
                if (authored[a].inputs.size() != cooked.transitions[t].inputs.size()) {
                    continue;
                }
                if (same_sources(mapped, authored[a].sources)) {
                    candidates_by_transition[t].push_back(a);
                }
            }
            if (candidates_by_transition[t].empty()) {
                return false;
            }
        }

        std::vector<std::uint32_t> transition_order(transition_count);
        std::iota(transition_order.begin(), transition_order.end(), 0u);
        std::sort(transition_order.begin(), transition_order.end(),
                  [&](std::uint32_t a, std::uint32_t b) {
            return candidates_by_transition[a].size() < candidates_by_transition[b].size();
        });

        std::vector<bool> used_authored(authored.size(), false);
        std::vector<std::string> inputs(cooked.inputs.size());
        bool result = false;
        const auto recurse = [&](auto &&self, std::size_t index) -> void {
            if (--budget == 0) {
                exhausted = true;
                return;
            }
            if (index == transition_order.size()) {
                result = true;
                input_names = inputs;
                return;
            }
            const std::uint32_t t = transition_order[index];
            for (const std::size_t a : candidates_by_transition[t]) {
                if (used_authored[a]) {
                    continue;
                }
                bool compatible = true;
                for (std::size_t i = 0; i < authored[a].inputs.size(); ++i) {
                    const std::uint32_t cooked_input = cooked.transitions[t].inputs[i];
                    if (cooked_input >= inputs.size()) {
                        compatible = false;
                        break;
                    }
                    const std::string &name = authored[a].inputs[i];
                    if (!inputs[cooked_input].empty() && inputs[cooked_input] != name) {
                        compatible = false;
                        break;
                    }
                }
                if (!compatible) {
                    continue;
                }
                std::vector<std::size_t> changed;
                for (std::size_t i = 0; i < authored[a].inputs.size(); ++i) {
                    const std::uint32_t cooked_input = cooked.transitions[t].inputs[i];
                    if (inputs[cooked_input].empty()) {
                        inputs[cooked_input] = authored[a].inputs[i];
                        changed.push_back(cooked_input);
                    }
                }
                used_authored[a] = true;
                self(self, index + 1);
                used_authored[a] = false;
                for (const std::size_t changed_input : changed) {
                    inputs[changed_input].clear();
                }
                if (result || exhausted) {
                    return;
                }
            }
        };
        recurse(recurse, 0);
        return result;
    }

    void assign(std::size_t index) {
        if (solutions >= 64 || exhausted) {
            return;
        }
        if (--budget == 0) {
            exhausted = true;
            return;
        }
        if (index == order.size()) {
            if (!derive_inputs()) {
                return;
            }
            ++solutions;
            const int score = stem_score();
            if (score > best_score) {
                best_score = score;
                best_count = 1;
                best_state_names.resize(cooked.states.size());
                for (std::size_t i = 0; i < mapping.size(); ++i) {
                    const std::int32_t assigned = mapping[i];
                    best_state_names[i] =
                        assigned >= 0
                            ? authored_graph.states[static_cast<std::size_t>(assigned)].name
                            : std::string();
                }
                best_input_names = input_names;
            } else if (score == best_score) {
                ++best_count;
            }
            return;
        }
        const std::uint32_t state = order[index];
        for (const std::uint32_t candidate : candidates[state]) {
            if (used[candidate]) {
                continue;
            }
            mapping[state] = static_cast<std::int32_t>(candidate);
            used[candidate] = true;
            if (partial_ok()) {
                assign(index + 1);
            }
            used[candidate] = false;
            mapping[state] = -1;
            if (solutions >= 64 || exhausted) {
                return;
            }
        }
    }
};

} // namespace

JcCookedAlignment jc_align_cooked_fsm(const JcCookedBehaviour &cooked, const JcFsmGraph &authored) {
    JcCookedAlignment result;
    result.state_names.assign(cooked.states.size(), std::string());
    result.input_names.assign(cooked.inputs.size(), std::string());

    if (cooked.states.size() != authored.states.size()) {
        result.error = "state counts differ (" + std::to_string(cooked.states.size()) +
                       " cooked vs " + std::to_string(authored.states.size()) + " authored)";
        return result;
    }
    if (authored.transitions.size() < cooked.transitions.size() ||
        authored.transitions.size() > cooked.transitions.size() + 1) {
        result.error = "transition counts differ by more than one";
        return result;
    }
    if (authored.inputs.size() < cooked.inputs.size() ||
        authored.inputs.size() > cooked.inputs.size() + 1) {
        result.error = "input counts differ by more than one";
        return result;
    }

    std::map<std::string, std::uint32_t> authored_state_index;
    for (std::size_t i = 0; i < authored.states.size(); ++i) {
        authored_state_index.emplace(authored.states[i].name, static_cast<std::uint32_t>(i));
    }

    std::vector<AlignTransition> authored_transitions;
    authored_transitions.reserve(authored.transitions.size());
    for (const JcFsmTransition &transition : authored.transitions) {
        AlignTransition out;
        out.name = transition.name;
        const auto target = authored_state_index.find(transition.target);
        if (target == authored_state_index.end()) {
            result.error = "authored transition target is unresolved: " + transition.target;
            return result;
        }
        out.target = target->second;
        for (const std::string &source : transition.sources) {
            const auto found = authored_state_index.find(source);
            if (found == authored_state_index.end()) {
                result.error = "authored transition source is unresolved: " + source;
                return result;
            }
            out.sources.push_back(found->second);
        }
        out.inputs = transition.inputs;
        authored_transitions.push_back(std::move(out));
    }

    std::vector<std::vector<std::uint32_t>> cooked_sources(cooked.transitions.size());
    for (std::size_t t = 0; t < cooked.transitions.size(); ++t) {
        cooked_sources[t] = cooked.transitions[t].sources;
    }

    const std::uint32_t authored_start = authored_state_index.count(authored.start_state)
                                             ? authored_state_index.at(authored.start_state)
                                             : 0;
    const std::uint32_t cooked_start =
        cooked.start_state < cooked.states.size() ? cooked.start_state : 0;

    // Stem strings are the only authored names the cooked header can carry:
    // an action record whose value indexes the trailing string table is a
    // candidate. They rank otherwise symmetric alignments, never repair one.
    std::vector<std::string> cooked_stems(cooked.states.size());
    for (std::size_t i = 0; i < cooked.states.size(); ++i) {
        const JcCookedActionRecord *action = cooked.action_for_state(static_cast<std::uint32_t>(i));
        if (action == nullptr || action->value >= cooked.action_strings.size()) {
            continue;
        }
        cooked_stems[i] = cooked.action_strings[action->value];
    }

    std::vector<std::int32_t> input_drop_options;
    input_drop_options.push_back(-1);
    for (std::size_t i = 0; i < authored.inputs.size(); ++i) {
        input_drop_options.push_back(static_cast<std::int32_t>(i));
    }
    std::vector<std::int32_t> transition_drop_options;
    transition_drop_options.push_back(-1);
    for (std::size_t i = 0; i < authored_transitions.size(); ++i) {
        transition_drop_options.push_back(static_cast<std::int32_t>(i));
    }
    std::vector<std::int32_t> source_drop_options;
    source_drop_options.push_back(-1);
    for (std::size_t i = 0; i < authored.states.size(); ++i) {
        source_drop_options.push_back(static_cast<std::int32_t>(i));
    }

    const auto try_combination = [&](std::int32_t drop_input, std::int32_t drop_transition,
                                     std::int32_t drop_source, JcCookedAlignment &out) -> bool {
        const std::size_t expected_inputs = authored.inputs.size() - (drop_input >= 0 ? 1u : 0u);
        if (expected_inputs != cooked.inputs.size()) {
            return false;
        }
        const std::size_t expected_transitions =
            authored_transitions.size() - (drop_transition >= 0 ? 1u : 0u);
        if (expected_transitions != cooked.transitions.size()) {
            return false;
        }

        std::vector<AlignTransition> transitions;
        transitions.reserve(expected_transitions);
        for (std::size_t i = 0; i < authored_transitions.size(); ++i) {
            if (static_cast<std::int32_t>(i) == drop_transition) {
                continue;
            }
            AlignTransition transition = authored_transitions[i];
            if (drop_source >= 0) {
                const auto removed = static_cast<std::uint32_t>(drop_source);
                transition.sources.erase(
                    std::remove(transition.sources.begin(), transition.sources.end(), removed),
                    transition.sources.end());
            }
            if (drop_input >= 0) {
                const std::string &removed =
                    authored.inputs[static_cast<std::size_t>(drop_input)].name;
                transition.inputs.erase(
                    std::remove(transition.inputs.begin(), transition.inputs.end(), removed),
                    transition.inputs.end());
            }
            transitions.push_back(std::move(transition));
        }

        AlignSearch search(cooked, transitions, authored, cooked_stems, cooked_sources);
        search.cooked_out.assign(cooked.states.size(), 0);
        search.cooked_in.assign(cooked.states.size(), 0);
        for (const JcCookedTransition &transition : cooked.transitions) {
            if (transition.target_state < search.cooked_in.size()) {
                ++search.cooked_in[transition.target_state];
            }
            for (const std::uint32_t source : transition.sources) {
                if (source < search.cooked_out.size()) {
                    ++search.cooked_out[source];
                }
            }
        }
        search.authored_out.assign(authored.states.size(), 0);
        search.authored_in.assign(authored.states.size(), 0);
        for (const AlignTransition &transition : transitions) {
            if (transition.target < search.authored_in.size()) {
                ++search.authored_in[transition.target];
            }
            for (const std::uint32_t source : transition.sources) {
                if (source < search.authored_out.size()) {
                    ++search.authored_out[source];
                }
            }
        }
        // Degree and input-arity multisets are necessary conditions and prune
        // almost every dropped-input/transition/source combination.
        {
            auto sorted = [](std::vector<std::uint32_t> values) {
                std::sort(values.begin(), values.end());
                return values;
            };
            if (sorted(search.cooked_out) != sorted(search.authored_out) ||
                sorted(search.cooked_in) != sorted(search.authored_in)) {
                return false;
            }
            std::vector<std::uint32_t> cooked_arity;
            cooked_arity.reserve(cooked.transitions.size());
            for (const JcCookedTransition &transition : cooked.transitions) {
                cooked_arity.push_back(static_cast<std::uint32_t>(transition.inputs.size()));
            }
            std::vector<std::uint32_t> authored_arity;
            authored_arity.reserve(transitions.size());
            for (const AlignTransition &transition : transitions) {
                authored_arity.push_back(static_cast<std::uint32_t>(transition.inputs.size()));
            }
            if (sorted(cooked_arity) != sorted(authored_arity)) {
                return false;
            }
        }
        search.candidates.resize(cooked.states.size());
        for (std::size_t i = 0; i < cooked.states.size(); ++i) {
            for (std::size_t j = 0; j < authored.states.size(); ++j) {
                if (search.cooked_out[i] == search.authored_out[j] &&
                    search.cooked_in[i] == search.authored_in[j]) {
                    search.candidates[i].push_back(static_cast<std::uint32_t>(j));
                }
            }
            if (search.candidates[i].empty()) {
                return false;
            }
        }
        if (cooked_start >= cooked.states.size() || authored_start >= authored.states.size()) {
            return false;
        }
        if (std::find(search.candidates[cooked_start].begin(),
                      search.candidates[cooked_start].end(),
                      authored_start) == search.candidates[cooked_start].end()) {
            return false;
        }
        search.candidates[cooked_start] = {static_cast<std::uint32_t>(authored_start)};

        search.order.resize(cooked.states.size());
        std::iota(search.order.begin(), search.order.end(), 0u);
        std::sort(search.order.begin(), search.order.end(), [&](std::uint32_t a, std::uint32_t b) {
            if (search.candidates[a].size() != search.candidates[b].size()) {
                return search.candidates[a].size() < search.candidates[b].size();
            }
            return search.cooked_out[a] > search.cooked_out[b];
        });
        search.mapping.assign(cooked.states.size(), -1);
        search.used.assign(authored.states.size(), false);
        search.assign(0);
        if (search.exhausted) {
            out.error = "alignment search budget exhausted";
            return false;
        }
        if (search.solutions == 0) {
            return false;
        }
        out.validated = search.best_count == 1;
        out.solutions = search.best_count;
        out.state_names = search.best_state_names;
        out.input_names = search.best_input_names;
        out.dropped_input = drop_input >= 0
                                ? authored.inputs[static_cast<std::size_t>(drop_input)].name
                                : std::string();
        out.dropped_transition =
            drop_transition >= 0
                ? authored_transitions[static_cast<std::size_t>(drop_transition)].name
                : std::string();
        out.dropped_source = drop_source >= 0
                                 ? authored.states[static_cast<std::size_t>(drop_source)].name
                                 : std::string();
        return true;
    };

    // Collect every unique alignment produced by a valid dropped-node choice.
    // The authored graph is symmetric for some vehicle states, so more than
    // one dropped input can be structurally consistent. The caller gets the
    // names every candidate agrees on; a state or input that differs is left
    // empty and reported, never guessed.
    const int transition_needed = authored_transitions.size() == cooked.transitions.size() ? 0 : 1;
    const int input_needed = authored.inputs.size() == cooked.inputs.size() ? 0 : 1;
    std::vector<JcCookedAlignment> candidates;
    for (int source_edit = 0; source_edit <= 1; ++source_edit) {
        if (source_edit == 1 && transition_needed == 0 && input_needed == 0) {
            continue;
        }
        for (const std::int32_t drop_transition : transition_drop_options) {
            if ((drop_transition >= 0) != (transition_needed != 0)) {
                continue;
            }
            for (const std::int32_t drop_input : input_drop_options) {
                if ((drop_input >= 0) != (input_needed != 0)) {
                    continue;
                }
                if (source_edit == 0) {
                    JcCookedAlignment candidate;
                    if (!try_combination(drop_input, drop_transition, -1, candidate) ||
                        !candidate.validated) {
                        continue;
                    }
                    candidate.exact = transition_needed == 0 && input_needed == 0;
                    candidates.push_back(std::move(candidate));
                    continue;
                }
                for (const std::int32_t drop_source : source_drop_options) {
                    if (drop_source < 0) {
                        continue;
                    }
                    JcCookedAlignment candidate;
                    if (!try_combination(drop_input, drop_transition, drop_source, candidate) ||
                        !candidate.validated) {
                        continue;
                    }
                    candidate.exact = false;
                    candidates.push_back(std::move(candidate));
                }
            }
        }
        // An exact alignment (no drops) is decisive; a single source edit
        // cannot add names the exact graph already fixed.
        if (!candidates.empty() && (transition_needed == 0 && input_needed == 0)) {
            break;
        }
        if (candidates.size() > 64) {
            break;
        }
    }

    if (candidates.empty()) {
        result.error = "no unique cooked/authored alignment";
        return result;
    }

    result = candidates.front();
    result.validated = true;
    result.solutions = static_cast<int>(candidates.size());
    bool dropped_ambiguous = false;
    for (const JcCookedAlignment &candidate : candidates) {
        result.exact = result.exact && candidate.exact;
        dropped_ambiguous = dropped_ambiguous || candidate.dropped_input != result.dropped_input ||
                            candidate.dropped_transition != result.dropped_transition ||
                            candidate.dropped_source != result.dropped_source;
        for (std::size_t i = 0; i < result.state_names.size(); ++i) {
            if (result.state_names[i] != candidate.state_names[i]) {
                result.state_names[i].clear();
                result.validated = false;
            }
        }
        for (std::size_t i = 0; i < result.input_names.size(); ++i) {
            if (result.input_names[i] != candidate.input_names[i]) {
                result.input_names[i].clear();
                result.validated = false;
            }
        }
    }
    if (dropped_ambiguous) {
        result.dropped_input.clear();
        result.dropped_transition.clear();
        result.dropped_source.clear();
    }
    if (!result.validated) {
        std::string ambiguous;
        for (std::size_t i = 0; i < result.state_names.size(); ++i) {
            if (result.state_names[i].empty()) {
                ambiguous += " state" + std::to_string(i);
            }
        }
        for (std::size_t i = 0; i < result.input_names.size(); ++i) {
            if (result.input_names[i].empty()) {
                ambiguous += " input" + std::to_string(i);
            }
        }
        if (dropped_ambiguous) {
            ambiguous += " (dropped input/transition/source also ambiguous)";
        }
        result.error = "ambiguous cooked/authored names:" + ambiguous;
    }
    return result;
}

} // namespace just_godot
