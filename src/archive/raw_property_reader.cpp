#include "archive/raw_property_reader.hpp"

#include <cstring>
#include <string>
#include <utility>

namespace just_godot {

namespace {

// Little-endian byte cursor. Every read is bounds-checked; the first failure
// latches so a caller can run a sequence of reads and check `failed()` once.
// No hidden state: the cursor is created per parse call and owns nothing.
class RawPropertyCursor {
public:
    RawPropertyCursor(std::span<const std::uint8_t> bytes, std::string_view source) noexcept
        : bytes_(bytes), source_(source) {}

    bool failed() const noexcept { return failed_; }
    const JCError &error() const noexcept { return error_; }
    bool done() const noexcept { return position_ >= bytes_.size(); }
    std::size_t position() const noexcept { return position_; }
    std::size_t remaining() const noexcept { return bytes_.size() - position_; }

    std::uint8_t u8() {
        const std::size_t at = position_;
        if (!require(1)) {
            return 0;
        }
        const std::uint8_t value = bytes_[at];
        position_ = at + 1;
        return value;
    }

    std::uint16_t u16() {
        const std::size_t at = position_;
        if (!require(2)) {
            return 0;
        }
        const std::uint16_t value = static_cast<std::uint16_t>(bytes_[at]) |
                                    static_cast<std::uint16_t>(bytes_[at + 1] << 8U);
        position_ = at + 2;
        return value;
    }

    std::uint32_t u32() {
        const std::size_t at = position_;
        if (!require(4)) {
            return 0;
        }
        const std::uint32_t value = static_cast<std::uint32_t>(bytes_[at]) |
                                    (static_cast<std::uint32_t>(bytes_[at + 1]) << 8U) |
                                    (static_cast<std::uint32_t>(bytes_[at + 2]) << 16U) |
                                    (static_cast<std::uint32_t>(bytes_[at + 3]) << 24U);
        position_ = at + 4;
        return value;
    }

    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }

    // Decodes f32 from its shipped bit pattern; no platform-endian assumption
    // and no value coercion (bit patterns survive, including -0.0f and NaN).
    float f32() {
        const std::uint32_t bits = u32();
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    // Reads `count` raw bytes. Returns an empty span on failure; check
    // failed() before using the result.
    std::span<const std::uint8_t> take(std::size_t count) {
        const std::size_t at = position_;
        if (!require(count)) {
            return {};
        }
        position_ = at + count;
        return bytes_.subspan(at, count);
    }

    // Latches a structured error at `offset` unless one is already latched.
    void fail(JCOffset offset, std::string reason) {
        if (failed_) {
            return;
        }
        failed_ = true;
        error_.code = JCErrorCode::malformed;
        error_.source = std::string(source_);
        error_.offset = offset;
        error_.reason = std::move(reason);
    }

    // Latches an unsupported-type error carrying the raw value and offset.
    void fail_unsupported(JCOffset offset, std::string reason) {
        if (failed_) {
            return;
        }
        failed_ = true;
        error_.code = JCErrorCode::unsupported;
        error_.source = std::string(source_);
        error_.offset = offset;
        error_.reason = std::move(reason);
    }

private:
    bool require(std::size_t count) {
        if (count <= remaining()) {
            return true;
        }
        fail(position_, "raw property input truncated: " + std::to_string(count) +
                            " more bytes needed at offset " + std::to_string(position_) + ", " +
                            std::to_string(remaining()) + " remain");
        return false;
    }

    std::span<const std::uint8_t> bytes_;
    std::string_view source_;
    std::size_t position_ = 0;
    bool failed_ = false;
    JCError error_;
};

// Reads a string-like field: u32/u16 length is capped before any allocation,
// then the bytes are bounds-checked. Returns the bytes or an empty span on
// failure. `field_offset` anchors cap errors at the length field itself.
std::span<const std::uint8_t> take_capped_string(RawPropertyCursor &cursor, std::size_t length,
                                                 JCOffset field_offset, std::string_view what) {
    if (length > kRawPropertyMaxString) {
        cursor.fail(field_offset, "raw property " + std::string(what) + " length " +
                                      std::to_string(length) + " exceeds the 0x7fff string cap");
        return {};
    }
    return cursor.take(length);
}

// Parses one variant: u8 type byte followed by its documented payload.
// Unknown type values are rejected with the raw value and offset because their
// payload length is not decodable.
RawPropertyVariant parse_variant(RawPropertyCursor &cursor) {
    RawPropertyVariant variant;
    const JCOffset start = cursor.position();
    const std::uint8_t type = cursor.u8();
    if (cursor.failed()) {
        return variant;
    }
    switch (type) {
    case 0:
        break;
    case 1:
        variant.int32_value = cursor.i32();
        break;
    case 2:
        variant.float32_value = cursor.f32();
        break;
    case 3: {
        const JCOffset length_offset = cursor.position();
        const std::uint16_t length = cursor.u16();
        const std::span<const std::uint8_t> bytes =
            take_capped_string(cursor, length, length_offset, "byte-array variant");
        if (cursor.failed()) {
            return variant;
        }
        variant.byte_data.assign(bytes.begin(), bytes.end());
        break;
    }
    case 4:
    case 5:
    case 6:
    case 7:
    case 8: {
        const std::size_t count = (type == 4)   ? 2
                                  : (type == 5) ? 3
                                  : (type == 6) ? 4
                                  : (type == 7) ? 9
                                                : 12;
        variant.float_values.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            variant.float_values.push_back(cursor.f32());
        }
        break;
    }
    case 9:
    case 10: {
        const JCOffset count_offset = cursor.position();
        const std::uint32_t count = cursor.u32();
        if (count > kRawPropertyMaxArray) {
            cursor.fail(count_offset, "raw property " +
                                          std::string(type == 9 ? "integer" : "float") +
                                          " array count " + std::to_string(count) +
                                          " exceeds the 1000000 element cap");
            return variant;
        }
        // Bound the allocation by the real input before reading anything.
        if (static_cast<std::uint64_t>(count) * 4ULL > cursor.remaining()) {
            cursor.fail(count_offset, "raw property array of " + std::to_string(count) +
                                          " elements runs past the input");
            return variant;
        }
        if (type == 9) {
            variant.int_values.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                variant.int_values.push_back(cursor.i32());
            }
        } else {
            variant.float_values.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                variant.float_values.push_back(cursor.f32());
            }
        }
        break;
    }
    default:
        cursor.fail_unsupported(start, "unknown raw property variant type " + std::to_string(type));
        return variant;
    }
    variant.type = static_cast<RawPropertyVariantType>(type);
    variant.offset = start;
    variant.size = cursor.position() - start;
    return variant;
}

// Parses one node at `depth` (the root is 0). Nesting deeper than
// kRawPropertyMaxDepth is rejected before the node header is read.
RawPropertyNode parse_node(RawPropertyCursor &cursor, std::size_t depth) {
    RawPropertyNode node;
    if (cursor.failed()) {
        return node;
    }
    if (depth > kRawPropertyMaxDepth) {
        cursor.fail(cursor.position(), "raw property node nesting depth " + std::to_string(depth) +
                                           " exceeds the limit of " +
                                           std::to_string(kRawPropertyMaxDepth));
        return node;
    }
    const std::uint8_t section_count = cursor.u8();
    if (cursor.failed()) {
        return node;
    }
    node.sections.reserve(section_count);
    for (std::uint8_t index = 0; index < section_count && !cursor.failed(); ++index) {
        const JCOffset section_start = cursor.position();
        RawPropertySection section;
        const std::uint16_t type = cursor.u16();
        const std::uint16_t element_count = cursor.u16();
        if (cursor.failed()) {
            return node;
        }
        section.type = static_cast<RawPropertySectionType>(type);
        section.element_count = element_count;
        switch (type) {
        case 0:
            // Authored no-value entries: count only, no payload bytes.
            break;
        case 1:
            for (std::uint16_t element = 0; element < element_count && !cursor.failed();
                 ++element) {
                const JCOffset name_offset = cursor.position();
                const std::uint32_t name_length = cursor.u32();
                const std::span<const std::uint8_t> name_bytes =
                    take_capped_string(cursor, name_length, name_offset, "child name");
                if (cursor.failed()) {
                    return node;
                }
                RawPropertyNamedChild child;
                child.name.assign(reinterpret_cast<const char *>(name_bytes.data()),
                                  name_bytes.size());
                child.node = std::make_unique<RawPropertyNode>(parse_node(cursor, depth + 1));
                if (cursor.failed()) {
                    return node;
                }
                section.named_children.push_back(std::move(child));
            }
            break;
        case 2:
            for (std::uint16_t element = 0; element < element_count && !cursor.failed();
                 ++element) {
                const JCOffset name_offset = cursor.position();
                const std::uint32_t name_length = cursor.u32();
                const std::span<const std::uint8_t> name_bytes =
                    take_capped_string(cursor, name_length, name_offset, "variant name");
                if (cursor.failed()) {
                    return node;
                }
                RawPropertyNamedVariant entry;
                entry.name.assign(reinterpret_cast<const char *>(name_bytes.data()),
                                  name_bytes.size());
                entry.variant = parse_variant(cursor);
                if (cursor.failed()) {
                    return node;
                }
                section.named_variants.push_back(std::move(entry));
            }
            break;
        case 3: {
            const std::span<const std::uint8_t> tag =
                take_capped_string(cursor, element_count, section_start + 2, "tag");
            if (cursor.failed()) {
                return node;
            }
            section.tag.assign(tag.begin(), tag.end());
            break;
        }
        case 4:
            for (std::uint16_t element = 0; element < element_count && !cursor.failed();
                 ++element) {
                const std::uint32_t id = cursor.u32();
                RawPropertyHashedChild child;
                child.id = id;
                child.node = std::make_unique<RawPropertyNode>(parse_node(cursor, depth + 1));
                if (cursor.failed()) {
                    return node;
                }
                section.hashed_children.push_back(std::move(child));
            }
            break;
        case 5:
            for (std::uint16_t element = 0; element < element_count && !cursor.failed();
                 ++element) {
                RawPropertyHashedVariant entry;
                entry.id = cursor.u32();
                entry.variant = parse_variant(cursor);
                if (cursor.failed()) {
                    return node;
                }
                section.hashed_variants.push_back(std::move(entry));
            }
            break;
        default:
            cursor.fail_unsupported(section_start,
                                    "unknown raw property section type " + std::to_string(type));
            return node;
        }
        section.offset = section_start;
        section.size = cursor.position() - section_start;
        node.sections.push_back(std::move(section));
    }
    return node;
}

bool is_command_delimiter(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\r' || character == '\n';
}

} // namespace

const RawPropertyNode *RawPropertyNode::find_named_child(std::string_view name) const {
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedChildren) {
            continue;
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            if (child.name == name) {
                return child.node.get();
            }
        }
    }
    return nullptr;
}

const RawPropertyVariant *RawPropertyNode::find_named_variant(std::string_view name) const {
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedVariants) {
            continue;
        }
        for (const RawPropertyNamedVariant &entry : section.named_variants) {
            if (entry.name == name) {
                return &entry.variant;
            }
        }
    }
    return nullptr;
}

const RawPropertyNode *RawPropertyNode::find_hashed_child(std::uint32_t id) const {
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedChildren) {
            continue;
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            if (child.id == id) {
                return child.node.get();
            }
        }
    }
    return nullptr;
}

const RawPropertyVariant *RawPropertyNode::find_hashed_variant(std::uint32_t id) const {
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedVariants) {
            continue;
        }
        for (const RawPropertyHashedVariant &entry : section.hashed_variants) {
            if (entry.id == id) {
                return &entry.variant;
            }
        }
    }
    return nullptr;
}

const RawPropertyNode *RawPropertyNode::find_named_child_recursive(std::string_view name) const {
    if (const RawPropertyNode *found = find_named_child(name); found != nullptr) {
        return found;
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedChildren) {
            continue;
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            if (const RawPropertyNode *found = child.node->find_named_child_recursive(name);
                found != nullptr) {
                return found;
            }
        }
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedChildren) {
            continue;
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            if (const RawPropertyNode *found = child.node->find_named_child_recursive(name);
                found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

const RawPropertyVariant *
RawPropertyNode::find_named_variant_recursive(std::string_view name) const {
    if (const RawPropertyVariant *found = find_named_variant(name); found != nullptr) {
        return found;
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedChildren) {
            continue;
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            if (const RawPropertyVariant *found = child.node->find_named_variant_recursive(name);
                found != nullptr) {
                return found;
            }
        }
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedChildren) {
            continue;
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            if (const RawPropertyVariant *found = child.node->find_named_variant_recursive(name);
                found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

const RawPropertyNode *RawPropertyNode::find_hashed_child_recursive(std::uint32_t id) const {
    if (const RawPropertyNode *found = find_hashed_child(id); found != nullptr) {
        return found;
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedChildren) {
            continue;
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            if (const RawPropertyNode *found = child.node->find_hashed_child_recursive(id);
                found != nullptr) {
                return found;
            }
        }
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedChildren) {
            continue;
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            if (const RawPropertyNode *found = child.node->find_hashed_child_recursive(id);
                found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

const RawPropertyVariant *RawPropertyNode::find_hashed_variant_recursive(std::uint32_t id) const {
    if (const RawPropertyVariant *found = find_hashed_variant(id); found != nullptr) {
        return found;
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::NamedChildren) {
            continue;
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            if (const RawPropertyVariant *found = child.node->find_hashed_variant_recursive(id);
                found != nullptr) {
                return found;
            }
        }
    }
    for (const RawPropertySection &section : sections) {
        if (section.type != RawPropertySectionType::HashedChildren) {
            continue;
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            if (const RawPropertyVariant *found = child.node->find_hashed_variant_recursive(id);
                found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

JCResult<std::vector<RawPropertyNode>>
raw_property_parse_root_list(std::span<const std::uint8_t> bytes, std::string_view source) {
    RawPropertyCursor cursor(bytes, source);
    std::vector<RawPropertyNode> roots;
    while (!cursor.done()) {
        const JCOffset start = cursor.position();
        RawPropertyNode node = parse_node(cursor, 0);
        if (cursor.failed()) {
            return JCResult<std::vector<RawPropertyNode>>::err(cursor.error());
        }
        node.offset = start;
        node.size = cursor.position() - start;
        roots.push_back(std::move(node));
    }
    return JCResult<std::vector<RawPropertyNode>>::ok(std::move(roots));
}

JCResult<std::size_t> raw_property_parse_one_root(std::span<const std::uint8_t> bytes,
                                                  RawPropertyNode &out, std::string_view source) {
    if (bytes.empty()) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = std::string(source);
        error.offset = 0;
        error.reason = "raw property input has no bytes for a root node";
        return JCResult<std::size_t>::err(std::move(error));
    }
    RawPropertyCursor cursor(bytes, source);
    // Parse into a local first: `out` is only replaced on success, so a
    // failed one-root parse leaves the caller's output untouched.
    RawPropertyNode node = parse_node(cursor, 0);
    if (cursor.failed()) {
        return JCResult<std::size_t>::err(cursor.error());
    }
    node.offset = 0;
    node.size = cursor.position();
    const std::size_t consumed = node.size;
    out = std::move(node);
    return JCResult<std::size_t>::ok(consumed);
}

std::vector<std::string> raw_property_split_command(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t start = 0;
    while (start < text.size()) {
        while (start < text.size() && is_command_delimiter(text[start])) {
            ++start;
        }
        if (start >= text.size()) {
            break;
        }
        std::size_t end = start;
        while (end < text.size() && !is_command_delimiter(text[end])) {
            ++end;
        }
        tokens.emplace_back(text.substr(start, end - start));
        start = end;
    }
    return tokens;
}

} // namespace just_godot
