#include "archive/raw_property_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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

void push_ascii(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

void append(Bytes &bytes, std::span<const std::uint8_t> other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
}

// --- Variant payload builders ------------------------------------------------

Bytes var_null() {
    return Bytes{0x00};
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

Bytes var_byte_string(std::span<const std::uint8_t> data) {
    Bytes bytes;
    push_u8(bytes, 3);
    push_u16(bytes, data.size());
    append(bytes, data);
    return bytes;
}

// Fixed float count variants: type ids 4..8 carry 2, 3, 4, 9 or 12 floats.
Bytes var_fixed_floats(std::uint8_t type, std::span<const float> values) {
    Bytes bytes;
    push_u8(bytes, type);
    for (const float value : values) {
        push_f32(bytes, value);
    }
    return bytes;
}

Bytes var_i32_array(std::span<const std::int32_t> values) {
    Bytes bytes;
    push_u8(bytes, 9);
    push_u32(bytes, values.size());
    for (const std::int32_t value : values) {
        push_i32(bytes, value);
    }
    return bytes;
}

Bytes var_f32_array(std::span<const float> values) {
    Bytes bytes;
    push_u8(bytes, 10);
    push_u32(bytes, values.size());
    for (const float value : values) {
        push_f32(bytes, value);
    }
    return bytes;
}

// --- Node/section builders ----------------------------------------------------

void push_named_variant_entry(Bytes &bytes, std::string_view name, const Bytes &variant) {
    push_u32(bytes, name.size());
    push_ascii(bytes, name);
    append(bytes, variant);
}

void push_named_child_entry(Bytes &bytes, std::string_view name, const Bytes &child) {
    push_u32(bytes, name.size());
    push_ascii(bytes, name);
    append(bytes, child);
}

void push_hashed_variant_entry(Bytes &bytes, std::uint32_t id, const Bytes &variant) {
    push_u32(bytes, id);
    append(bytes, variant);
}

void push_hashed_child_entry(Bytes &bytes, std::uint32_t id, const Bytes &child) {
    push_u32(bytes, id);
    append(bytes, child);
}

void push_section(Bytes &bytes, std::uint16_t type, std::uint16_t element_count,
                  std::string_view payload) {
    push_u16(bytes, type);
    push_u16(bytes, element_count);
    push_ascii(bytes, payload);
}

// A leaf node: zero sections, one byte.
Bytes leaf_node() {
    return Bytes{0x00};
}

// A chain of `node_count` nodes nested through single named children, leaf
// at the bottom. Each nesting level costs 10 bytes before the child header.
Bytes nested_chain(std::size_t node_count) {
    Bytes bytes;
    for (std::size_t level = 0; level + 1 < node_count; ++level) {
        push_u8(bytes, 1);   // section_count
        push_u16(bytes, 1);  // type 1: named child nodes
        push_u16(bytes, 1);  // element_count
        push_u32(bytes, 1);  // name_len
        push_u8(bytes, 'a'); // name
    }
    append(bytes, leaf_node());
    return bytes;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

} // namespace

TEST_CASE("Raw Property parses every section type 0 through 5", "[archive]") {
    Bytes bytes;
    push_u8(bytes, 6); // section_count

    // Type 0: authored no-value entries, count only.
    push_section(bytes, 0, 2, {});
    // Type 1: one named child node holding a leaf.
    const std::size_t named_children_at = bytes.size();
    push_u16(bytes, 1);
    push_u16(bytes, 1);
    push_named_child_entry(bytes, "kid", leaf_node());
    // Type 2: one named variant.
    const std::size_t named_variants_at = bytes.size();
    push_u16(bytes, 2);
    push_u16(bytes, 1);
    push_named_variant_entry(bytes, "hp", var_i32(42));
    // Type 3: ASCII tag ("CTrigger" is 8 bytes).
    const std::size_t tag_at = bytes.size();
    push_u16(bytes, 3);
    push_u16(bytes, 8);
    push_ascii(bytes, "CTrigger");
    // Type 4: one hashed child node.
    const std::size_t hashed_children_at = bytes.size();
    push_u16(bytes, 4);
    push_u16(bytes, 1);
    push_hashed_child_entry(bytes, 0xDEADBEEFU, leaf_node());
    // Type 5: one hashed variant.
    const std::size_t hashed_variants_at = bytes.size();
    push_u16(bytes, 5);
    push_u16(bytes, 1);
    push_hashed_variant_entry(bytes, 7, var_f32(2.5f));

    auto parsed = raw_property_parse_root_list(span_of(bytes), "all_sections.bl");
    REQUIRE(parsed);
    REQUIRE(parsed.value().size() == 1);
    const RawPropertyNode &root = parsed.value()[0];
    REQUIRE(root.sections.size() == 6);

    REQUIRE(root.sections[0].type == RawPropertySectionType::NoValue);
    REQUIRE(root.sections[0].element_count == 2);
    REQUIRE(root.sections[0].offset == 1);
    REQUIRE(root.sections[0].size == 4);

    REQUIRE(root.sections[1].type == RawPropertySectionType::NamedChildren);
    REQUIRE(root.sections[1].offset == named_children_at);
    REQUIRE(root.sections[1].named_children.size() == 1);
    REQUIRE(root.sections[1].named_children[0].name == "kid");
    REQUIRE(root.sections[1].named_children[0].node != nullptr);
    REQUIRE(root.sections[1].named_children[0].node->sections.empty());

    REQUIRE(root.sections[2].type == RawPropertySectionType::NamedVariants);
    REQUIRE(root.sections[2].offset == named_variants_at);
    REQUIRE(root.sections[2].named_variants.size() == 1);
    REQUIRE(root.sections[2].named_variants[0].name == "hp");
    REQUIRE(root.sections[2].named_variants[0].variant.type == RawPropertyVariantType::Int32);
    REQUIRE(root.sections[2].named_variants[0].variant.int32_value == 42);

    REQUIRE(root.sections[3].type == RawPropertySectionType::Tag);
    REQUIRE(root.sections[3].offset == tag_at);
    REQUIRE(std::string(root.sections[3].tag.begin(), root.sections[3].tag.end()) == "CTrigger");
    REQUIRE(root.sections[3].size == 4 + 8);

    REQUIRE(root.sections[4].type == RawPropertySectionType::HashedChildren);
    REQUIRE(root.sections[4].offset == hashed_children_at);
    REQUIRE(root.sections[4].hashed_children.size() == 1);
    REQUIRE(root.sections[4].hashed_children[0].id == 0xDEADBEEFU);
    REQUIRE(root.sections[4].hashed_children[0].node != nullptr);

    REQUIRE(root.sections[5].type == RawPropertySectionType::HashedVariants);
    REQUIRE(root.sections[5].offset == hashed_variants_at);
    REQUIRE(root.sections[5].hashed_variants.size() == 1);
    REQUIRE(root.sections[5].hashed_variants[0].id == 7);
    REQUIRE(root.sections[5].hashed_variants[0].variant.type == RawPropertyVariantType::Float32);
    REQUIRE(root.sections[5].hashed_variants[0].variant.float32_value == 2.5f);

    // Node provenance covers the whole input.
    REQUIRE(root.offset == 0);
    REQUIRE(root.size == bytes.size());
}

TEST_CASE("Raw Property parses every variant type 0 through 10", "[archive]") {
    Bytes bytes;
    push_u8(bytes, 1); // section_count
    push_u16(bytes, 2);
    push_u16(bytes, 11); // element_count: one of each variant type

    struct Expectation {
        RawPropertyVariantType type;
        JCOffset offset;
        JCOffset size;
    };
    std::vector<Expectation> expectations;
    // Each entry is name_len u32 + one name byte, so the variant's type byte
    // sits 5 bytes past the current end of the buffer.
    auto record = [&](RawPropertyVariantType type, const Bytes &variant) {
        expectations.push_back(
            Expectation{type, static_cast<JCOffset>(bytes.size() + 5), variant.size()});
        push_named_variant_entry(bytes, "v", variant);
    };

    record(RawPropertyVariantType::Null, var_null());
    record(RawPropertyVariantType::Int32, var_i32(-123456));
    record(RawPropertyVariantType::Float32, var_f32(2.5f));
    record(RawPropertyVariantType::Bytes,
           var_byte_string(std::span<const std::uint8_t>(
               reinterpret_cast<const std::uint8_t *>("\xDE\xAD\x01"), 3)));
    const std::vector<float> two{1.0f, 2.0f};
    const std::vector<float> three{1.0f, 2.0f, 3.0f};
    const std::vector<float> four{1.0f, 2.0f, 3.0f, 4.0f};
    const std::vector<float> nine{0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f};
    const std::vector<float> twelve{0.0f, 1.0f, 2.0f, 3.0f, 4.0f,  5.0f,
                                    6.0f, 7.0f, 8.0f, 9.0f, 10.0f, 11.0f};
    record(RawPropertyVariantType::Vector2, var_fixed_floats(4, two));
    record(RawPropertyVariantType::Vector3, var_fixed_floats(5, three));
    record(RawPropertyVariantType::Vector4, var_fixed_floats(6, four));
    record(RawPropertyVariantType::Matrix3x3, var_fixed_floats(7, nine));
    record(RawPropertyVariantType::Matrix4x3, var_fixed_floats(8, twelve));
    const std::vector<std::int32_t> ints{7, -8, 9};
    record(RawPropertyVariantType::Int32Array, var_i32_array(ints));
    const std::vector<float> floats{1.5f, -2.25f};
    record(RawPropertyVariantType::Float32Array, var_f32_array(floats));

    auto parsed = raw_property_parse_root_list(span_of(bytes), "all_variants.bl");
    REQUIRE(parsed);
    REQUIRE(parsed.value().size() == 1);
    const RawPropertySection &section = parsed.value()[0].sections[0];
    REQUIRE(section.named_variants.size() == 11);

    const std::vector<std::vector<float>> expected_floats{{},   {},   {},     {}, two,   three,
                                                          four, nine, twelve, {}, floats};
    for (std::size_t index = 0; index < expectations.size(); ++index) {
        const RawPropertyVariant &variant = section.named_variants[index].variant;
        INFO("variant index " << index);
        REQUIRE(variant.type == expectations[index].type);
        REQUIRE(variant.offset == expectations[index].offset);
        REQUIRE(variant.size == expectations[index].size);
        // The recorded offset must point at the variant's own type byte.
        REQUIRE(bytes[variant.offset] == static_cast<std::uint8_t>(expectations[index].type));
        REQUIRE(variant.float_values == expected_floats[index]);
    }

    // Payload spot checks beyond the float arrays.
    REQUIRE(section.named_variants[1].variant.int32_value == -123456);
    REQUIRE(section.named_variants[2].variant.float32_value == 2.5f);
    const Bytes expected_string{0xDEU, 0xADU, 0x01U};
    REQUIRE(section.named_variants[3].variant.byte_data == expected_string);
    REQUIRE(section.named_variants[9].variant.int_values == std::vector<std::int32_t>({7, -8, 9}));
    REQUIRE(section.named_variants[10].variant.float_values.size() == 2);
    REQUIRE(section.named_variants[10].variant.float_values[0] == 1.5f);
    REQUIRE(section.named_variants[10].variant.float_values[1] == -2.25f);
    // Matrix payloads keep every shipped float in order (no interpretation).
    REQUIRE(section.named_variants[8].variant.float_values.size() == 12);
    REQUIRE(section.named_variants[8].variant.float_values[11] == 11.0f);
}

TEST_CASE("Raw Property root list is consumed until EOF", "[archive]") {
    Bytes bytes;
    append(bytes, leaf_node());
    Bytes tagged;
    push_u8(tagged, 1);
    push_section(tagged, 3, 3, "abc");
    append(bytes, tagged);
    append(bytes, leaf_node());

    auto parsed = raw_property_parse_root_list(span_of(bytes), "roots.bl");
    REQUIRE(parsed);
    REQUIRE(parsed.value().size() == 3);
    REQUIRE(parsed.value()[0].offset == 0);
    REQUIRE(parsed.value()[0].size == 1);
    REQUIRE(parsed.value()[1].offset == 1);
    REQUIRE(parsed.value()[1].size == tagged.size());
    REQUIRE(parsed.value()[1].sections.size() == 1);
    REQUIRE(parsed.value()[1].sections[0].tag.size() == 3);
    REQUIRE(parsed.value()[2].offset == 1 + tagged.size());
    REQUIRE(parsed.value()[2].size == 1);

    // Empty input is a valid, empty root list.
    auto empty = raw_property_parse_root_list({}, "empty.bl");
    REQUIRE(empty);
    REQUIRE(empty.value().empty());
}

TEST_CASE("Raw Property enforces the recursion limit of 64", "[archive]") {
    // 65 nested nodes (root at depth 0 .. leaf at depth 64) is accepted.
    auto accepted = raw_property_parse_root_list(span_of(nested_chain(65)), "deep.bl");
    REQUIRE(accepted);
    REQUIRE(accepted.value().size() == 1);

    // 66 nodes put a node at depth 65, past the limit. Each nesting level is
    // 10 bytes, so the rejected node header starts at offset 650.
    auto rejected = raw_property_parse_root_list(span_of(nested_chain(66)), "deeper.bl");
    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.error().code == JCErrorCode::malformed);
    REQUIRE(rejected.error().source == "deeper.bl");
    REQUIRE(rejected.error().offset == 650);
    REQUIRE(rejected.error().reason.find("65") != std::string::npos);
    REQUIRE(rejected.error().reason.find("64") != std::string::npos);
}

TEST_CASE("Raw Property enforces the 0x7fff string cap", "[archive]") {
    // Oversized child name length: rejected at the length field, no bytes read.
    Bytes big_name;
    push_u8(big_name, 1);
    push_u16(big_name, 1); // type 1
    push_u16(big_name, 1);
    const JCOffset name_offset = big_name.size();
    push_u32(big_name, 0x8000);
    auto oversized = raw_property_parse_root_list(span_of(big_name), "cap.bl");
    REQUIRE_FALSE(oversized);
    REQUIRE(oversized.error().code == JCErrorCode::malformed);
    REQUIRE(oversized.error().offset == name_offset);
    REQUIRE(oversized.error().reason.find("0x7fff") != std::string::npos);

    // Oversized byte-array variant length (u16 can exceed the cap).
    Bytes big_string;
    push_u8(big_string, 1);
    push_u16(big_string, 2); // type 2
    push_u16(big_string, 1);
    push_u32(big_string, 1);
    push_u8(big_string, 'v');
    push_u8(big_string, 3);
    push_u16(big_string, 0x8000);
    auto oversized_string = raw_property_parse_root_list(span_of(big_string), "cap.bl");
    REQUIRE_FALSE(oversized_string);
    REQUIRE(oversized_string.error().reason.find("0x7fff") != std::string::npos);

    // Oversized tag (element_count is the tag length).
    Bytes big_tag;
    push_u8(big_tag, 1);
    push_u16(big_tag, 3); // type 3
    push_u16(big_tag, 0x8000);
    auto oversized_tag = raw_property_parse_root_list(span_of(big_tag), "cap.bl");
    REQUIRE_FALSE(oversized_tag);
    REQUIRE(oversized_tag.error().reason.find("0x7fff") != std::string::npos);

    // The cap boundary itself is accepted: a 0x7fff-byte name parses.
    Bytes at_cap;
    push_u8(at_cap, 1);
    push_u16(at_cap, 2);
    push_u16(at_cap, 1);
    push_u32(at_cap, kRawPropertyMaxString);
    at_cap.insert(at_cap.end(), kRawPropertyMaxString, 'a');
    push_u8(at_cap, 0); // Null variant
    auto boundary = raw_property_parse_root_list(span_of(at_cap), "cap.bl");
    REQUIRE(boundary);
    REQUIRE(boundary.value()[0].sections[0].named_variants[0].name.size() == kRawPropertyMaxString);
}

TEST_CASE("Raw Property enforces the one million element array cap", "[archive]") {
    auto make_node_with = [](std::uint8_t variant_type, std::uint32_t count) {
        Bytes bytes;
        push_u8(bytes, 1);
        push_u16(bytes, 2); // type 2
        push_u16(bytes, 1);
        push_u32(bytes, 1);
        push_u8(bytes, 'v');
        const JCOffset count_offset = bytes.size() + 1; // after the variant type byte
        push_u8(bytes, variant_type);
        push_u32(bytes, count);
        return std::pair<Bytes, JCOffset>{bytes, count_offset};
    };

    // Declared counts past the cap are rejected before any allocation, even
    // with no payload bytes present.
    auto ints = make_node_with(9, 1000001);
    auto rejected = raw_property_parse_root_list(span_of(ints.first), "array_cap.bl");
    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.error().code == JCErrorCode::malformed);
    REQUIRE(rejected.error().offset == ints.second);
    REQUIRE(rejected.error().reason.find("1000000") != std::string::npos);

    auto floats = make_node_with(10, 1000001);
    auto rejected_floats = raw_property_parse_root_list(span_of(floats.first), "array_cap.bl");
    REQUIRE_FALSE(rejected_floats);
    REQUIRE(rejected_floats.error().reason.find("1000000") != std::string::npos);

    // A cap-legal count with no payload is a truncation error, never an
    // allocation: the reader bounds arrays by the remaining input.
    auto truncated = make_node_with(9, 1000000);
    auto result = raw_property_parse_root_list(span_of(truncated.first), "array_cap.bl");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("past the input") != std::string::npos);
}

TEST_CASE("Raw Property rejects truncated input at every prefix length", "[archive]") {
    // A rich single root: named variants section plus a named child subtree.
    Bytes bytes;
    push_u8(bytes, 2); // section_count
    push_u16(bytes, 2);
    push_u16(bytes, 2);
    push_named_variant_entry(bytes, "one", var_i32(1));
    push_named_variant_entry(bytes, "two", var_f32(2.0f));
    push_u16(bytes, 1);
    push_u16(bytes, 1);
    push_named_child_entry(bytes, "child", leaf_node());

    // The full buffer parses and consumes everything.
    RawPropertyNode out;
    auto parsed = raw_property_parse_one_root(span_of(bytes), out, "rich.bl");
    REQUIRE(parsed);
    REQUIRE(parsed.value() == bytes.size());
    REQUIRE(out.sections.size() == 2);

    // Every strict prefix must fail: the declared section_count makes partial
    // roots undecodable, so no prefix can masquerade as a complete root.
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        RawPropertyNode prefix_out;
        auto prefix =
            raw_property_parse_one_root(span_of(bytes).subspan(0, length), prefix_out, "rich.bl");
        INFO("prefix length " << length);
        REQUIRE_FALSE(prefix);
    }

    // Root list: cutting the second root short fails the whole list.
    Bytes two_roots;
    append(two_roots, leaf_node());
    append(two_roots, span_of(bytes).subspan(0, bytes.size() - 1));
    auto list = raw_property_parse_root_list(span_of(two_roots), "rich.bl");
    REQUIRE_FALSE(list);
}

TEST_CASE("Raw Property root list rejects trailing bytes one-root parse ignores them",
          "[archive]") {
    Bytes bytes;
    append(bytes, leaf_node());
    append(bytes, leaf_node());
    push_u8(bytes, 1); // trailing byte: section_count 1 with no section header

    auto list = raw_property_parse_root_list(span_of(bytes), "trailing.bl");
    REQUIRE_FALSE(list);
    REQUIRE(list.error().code == JCErrorCode::malformed);
    REQUIRE(list.error().offset >= 2);

    // One-root parse succeeds on the same buffer and consumes only the first
    // root, which is what lets .blo walkers scan forward safely.
    RawPropertyNode out;
    auto one = raw_property_parse_one_root(span_of(bytes), out, "trailing.bl");
    REQUIRE(one);
    REQUIRE(one.value() == 1);
    REQUIRE(out.sections.empty());

    // Empty input has no root to parse.
    RawPropertyNode empty_out;
    auto empty = raw_property_parse_one_root({}, empty_out, "trailing.bl");
    REQUIRE_FALSE(empty);
    REQUIRE(empty.error().offset == 0);
}

TEST_CASE("Raw Property lookup checks current node then named then hashed children", "[archive]") {
    // Tree A: "x" exists at the current node, a named child and a hashed child.
    Bytes tree_a;
    push_u8(tree_a, 3);
    push_u16(tree_a, 2);
    push_u16(tree_a, 1);
    push_named_variant_entry(tree_a, "x", var_i32(1));
    Bytes child_a;
    push_u8(child_a, 1);
    push_u16(child_a, 2);
    push_u16(child_a, 1);
    push_named_variant_entry(child_a, "x", var_i32(2));
    push_u16(tree_a, 1);
    push_u16(tree_a, 1);
    push_named_child_entry(tree_a, "a", child_a);
    Bytes hashed_a;
    push_u8(hashed_a, 1);
    push_u16(hashed_a, 2);
    push_u16(hashed_a, 1);
    push_named_variant_entry(hashed_a, "x", var_i32(3));
    push_u16(tree_a, 4);
    push_u16(tree_a, 1);
    push_hashed_child_entry(tree_a, 0xAAU, hashed_a);

    auto parsed_a = raw_property_parse_root_list(span_of(tree_a), "order.bl");
    REQUIRE(parsed_a);
    const RawPropertyNode &root_a = parsed_a.value()[0];
    REQUIRE(root_a.find_named_variant("x") != nullptr);
    REQUIRE(root_a.find_named_variant("x")->int32_value == 1); // current node wins
    REQUIRE(root_a.find_named_variant_recursive("x")->int32_value == 1);
    REQUIRE(root_a.find_named_child("a") != nullptr);
    REQUIRE(root_a.find_named_child("b") == nullptr);
    REQUIRE(root_a.find_hashed_child(0xAAU) != nullptr);
    REQUIRE(root_a.find_hashed_child(0xBBU) == nullptr);

    // Tree B: "x" only below; named children are searched before hashed ones.
    Bytes tree_b;
    push_u8(tree_b, 2);
    push_u16(tree_b, 1);
    push_u16(tree_b, 1);
    push_named_child_entry(tree_b, "a", child_a);
    push_u16(tree_b, 4);
    push_u16(tree_b, 1);
    push_hashed_child_entry(tree_b, 0xAAU, hashed_a);
    auto parsed_b = raw_property_parse_root_list(span_of(tree_b), "order.bl");
    REQUIRE(parsed_b);
    const RawPropertyNode &root_b = parsed_b.value()[0];
    REQUIRE(root_b.find_named_variant("x") == nullptr); // no descent without _recursive
    REQUIRE(root_b.find_named_variant_recursive("x")->int32_value == 2);

    // Tree C: hashed variants — current node wins, then descendants.
    Bytes hashed_c;
    push_u8(hashed_c, 1);
    push_u16(hashed_c, 5);
    push_u16(hashed_c, 1);
    push_hashed_variant_entry(hashed_c, 0x11U, var_i32(7));
    Bytes tree_c;
    push_u8(tree_c, 2);
    push_u16(tree_c, 5);
    push_u16(tree_c, 1);
    push_hashed_variant_entry(tree_c, 0x11U, var_i32(99));
    push_u16(tree_c, 4);
    push_u16(tree_c, 1);
    push_hashed_child_entry(tree_c, 0x22U, hashed_c);
    auto parsed_c = raw_property_parse_root_list(span_of(tree_c), "order.bl");
    REQUIRE(parsed_c);
    const RawPropertyNode &root_c = parsed_c.value()[0];
    REQUIRE(root_c.find_hashed_variant(0x11U)->int32_value == 99);
    REQUIRE(root_c.find_hashed_variant_recursive(0x11U)->int32_value == 99);
    REQUIRE(root_c.find_hashed_variant(0x33U) == nullptr);
    REQUIRE(root_c.find_hashed_variant_recursive(0x33U) == nullptr);

    // Tree D: hashed variant only below; recursive lookup descends through
    // named children as well as hashed children.
    Bytes tree_d;
    push_u8(tree_d, 1);
    push_u16(tree_d, 4);
    push_u16(tree_d, 1);
    push_hashed_child_entry(tree_d, 0x22U, hashed_c);
    auto parsed_d = raw_property_parse_root_list(span_of(tree_d), "order.bl");
    REQUIRE(parsed_d);
    const RawPropertyNode &root_d = parsed_d.value()[0];
    REQUIRE(root_d.find_hashed_variant(0x11U) == nullptr);
    REQUIRE(root_d.find_hashed_variant_recursive(0x11U)->int32_value == 7);

    // Tree E: a hashed child nested under a named child is reachable by the
    // recursive hashed-child lookup, and vice versa.
    Bytes tree_e;
    push_u8(tree_e, 1);
    push_u16(tree_e, 1);
    push_u16(tree_e, 1);
    Bytes nested_e;
    push_u8(nested_e, 1);
    push_u16(nested_e, 4);
    push_u16(nested_e, 1);
    push_hashed_child_entry(nested_e, 0x33U, leaf_node());
    push_named_child_entry(tree_e, "n", nested_e);
    auto parsed_e = raw_property_parse_root_list(span_of(tree_e), "order.bl");
    REQUIRE(parsed_e);
    const RawPropertyNode &root_e = parsed_e.value()[0];
    REQUIRE(root_e.find_hashed_child(0x33U) == nullptr);
    REQUIRE(root_e.find_hashed_child_recursive(0x33U) != nullptr);

    Bytes tree_f;
    push_u8(tree_f, 1);
    push_u16(tree_f, 4);
    push_u16(tree_f, 1);
    Bytes nested_f;
    push_u8(nested_f, 1);
    push_u16(nested_f, 1);
    push_u16(nested_f, 1);
    push_named_child_entry(nested_f, "deep", leaf_node());
    push_hashed_child_entry(tree_f, 0x44U, nested_f);
    auto parsed_f = raw_property_parse_root_list(span_of(tree_f), "order.bl");
    REQUIRE(parsed_f);
    REQUIRE(parsed_f.value()[0].find_named_child("deep") == nullptr);
    REQUIRE(parsed_f.value()[0].find_named_child_recursive("deep") != nullptr);
}

TEST_CASE("Raw Property splits command strings on space, tab, CR and LF", "[archive]") {
    REQUIRE(raw_property_split_command("move forward\tfire\r\nstop  again") ==
            std::vector<std::string>({"move", "forward", "fire", "stop", "again"}));
    REQUIRE(raw_property_split_command("single").size() == 1);
    REQUIRE(raw_property_split_command("single")[0] == "single");
    REQUIRE(raw_property_split_command("").empty());
    REQUIRE(raw_property_split_command("   ").empty());
    REQUIRE(raw_property_split_command("\t\r\n").empty());
    REQUIRE(raw_property_split_command("a\n\n\nb") == std::vector<std::string>({"a", "b"}));
    REQUIRE(raw_property_split_command(" lead and trail ") ==
            std::vector<std::string>({"lead", "and", "trail"}));

    // End to end: a byte-array variant carrying a command string splits.
    Bytes bytes;
    push_u8(bytes, 1);
    push_u16(bytes, 2);
    push_u16(bytes, 1);
    push_named_variant_entry(bytes, "cmd",
                             var_byte_string(std::span<const std::uint8_t>(
                                 reinterpret_cast<const std::uint8_t *>("fire\tweapon\nnow"),
                                 std::strlen("fire\tweapon\nnow"))));
    auto parsed = raw_property_parse_root_list(span_of(bytes), "command.bl");
    REQUIRE(parsed);
    const RawPropertyVariant &variant = parsed.value()[0].sections[0].named_variants[0].variant;
    REQUIRE(variant.type == RawPropertyVariantType::Bytes);
    const std::string_view text(reinterpret_cast<const char *>(variant.byte_data.data()),
                                variant.byte_data.size());
    REQUIRE(raw_property_split_command(text) ==
            std::vector<std::string>({"fire", "weapon", "now"}));
}

TEST_CASE("Raw Property keeps type 0 no-value entries distinct from absent", "[archive]") {
    // A type 0 section is an authored entry with a count and no payload.
    Bytes bytes;
    push_u8(bytes, 2);
    push_section(bytes, 0, 3, {});
    push_u16(bytes, 0);
    push_u16(bytes, 0);
    auto parsed = raw_property_parse_root_list(span_of(bytes), "noval.bl");
    REQUIRE(parsed);
    const RawPropertyNode &root = parsed.value()[0];
    REQUIRE(root.sections.size() == 2);
    REQUIRE(root.sections[0].type == RawPropertySectionType::NoValue);
    REQUIRE(root.sections[0].element_count == 3);
    REQUIRE(root.sections[0].named_children.empty());
    REQUIRE(root.sections[0].named_variants.empty());
    REQUIRE(root.sections[0].tag.empty());
    REQUIRE(root.sections[0].hashed_children.empty());
    REQUIRE(root.sections[0].hashed_variants.empty());
    REQUIRE(root.sections[0].size == 4);

    // An authored Null variant is found and carries type Null; an absent
    // variant is nullptr. The two states never collapse into one another.
    Bytes with_null;
    push_u8(with_null, 1);
    push_u16(with_null, 2);
    push_u16(with_null, 2);
    push_named_variant_entry(with_null, "authored", var_null());
    push_named_variant_entry(with_null, "other", var_i32(5));
    auto null_parsed = raw_property_parse_root_list(span_of(with_null), "noval.bl");
    REQUIRE(null_parsed);
    const RawPropertyNode &null_root = null_parsed.value()[0];
    const RawPropertyVariant *authored = null_root.find_named_variant("authored");
    REQUIRE(authored != nullptr);
    REQUIRE(authored->type == RawPropertyVariantType::Null);
    REQUIRE(authored->size == 1);
    REQUIRE(null_root.find_named_variant("missing") == nullptr);
    REQUIRE(null_root.find_named_variant_recursive("missing") == nullptr);
    REQUIRE(null_root.find_hashed_variant(0) == nullptr);
}

TEST_CASE("Raw Property one-root parse is transactional", "[archive]") {
    Bytes root_bytes;
    push_u8(root_bytes, 1);
    push_section(root_bytes, 3, 8, "CTrigger");
    const std::size_t consumed = root_bytes.size();

    // Seed the caller's output with a sentinel.
    RawPropertyNode out;
    out.offset = 0xBEEF;
    out.sections.push_back(RawPropertySection{});

    // Failure leaves the output untouched.
    Bytes truncated(root_bytes.begin(), root_bytes.end() - 1);
    auto failed = raw_property_parse_one_root(span_of(truncated), out, "transactional.bl");
    REQUIRE_FALSE(failed);
    REQUIRE(out.offset == 0xBEEF);
    REQUIRE(out.sections.size() == 1);

    // Empty input also fails without touching the output.
    auto empty = raw_property_parse_one_root({}, out, "transactional.bl");
    REQUIRE_FALSE(empty);
    REQUIRE(out.offset == 0xBEEF);
    REQUIRE(out.sections.size() == 1);

    // Success replaces the output and reports the consumed byte count, with
    // trailing bytes allowed (the .blo chunk shape).
    Bytes with_trailing = root_bytes;
    with_trailing.push_back(0xFF);
    auto succeeded = raw_property_parse_one_root(span_of(with_trailing), out, "transactional.bl");
    REQUIRE(succeeded);
    REQUIRE(succeeded.value() == consumed);
    REQUIRE(out.offset == 0);
    REQUIRE(out.size == consumed);
    REQUIRE(out.sections.size() == 1);
    REQUIRE(std::string(out.sections[0].tag.begin(), out.sections[0].tag.end()) == "CTrigger");

    // .blo-style forward scan: garbage, one valid root, garbage. Failed
    // attempts leave the accumulated output untouched.
    Bytes chunk;
    chunk.push_back(0xFF);
    chunk.push_back(0xFF);
    chunk.push_back(0xFF);
    append(chunk, root_bytes);
    chunk.push_back(0x01);
    std::vector<RawPropertyNode> found;
    std::size_t position = 0;
    while (position < chunk.size()) {
        RawPropertyNode candidate;
        auto one =
            raw_property_parse_one_root(span_of(chunk).subspan(position), candidate, "scan.blo");
        if (one) {
            candidate.offset += position;
            found.push_back(std::move(candidate));
            position += one.value();
        } else {
            ++position;
        }
    }
    REQUIRE(found.size() == 1);
    REQUIRE(found[0].offset == 3);
    REQUIRE(found[0].size == consumed);
    REQUIRE(found[0].sections.size() == 1);
    REQUIRE(std::string(found[0].sections[0].tag.begin(), found[0].sections[0].tag.end()) ==
            "CTrigger");
}

TEST_CASE("Raw Property rejects unknown section and variant types with raw values", "[archive]") {
    // Unknown section type: the error carries the raw value and offset.
    Bytes section_bytes;
    push_u8(section_bytes, 1);
    const JCOffset section_offset = section_bytes.size();
    push_u16(section_bytes, 6);
    push_u16(section_bytes, 0);
    auto section_rejected = raw_property_parse_root_list(span_of(section_bytes), "unknown.bl");
    REQUIRE_FALSE(section_rejected);
    REQUIRE(section_rejected.error().code == JCErrorCode::unsupported);
    REQUIRE(section_rejected.error().offset == section_offset);
    REQUIRE(section_rejected.error().reason.find("6") != std::string::npos);

    Bytes big_type;
    push_u8(big_type, 1);
    push_u16(big_type, 0xFFFF);
    push_u16(big_type, 0);
    auto big_rejected = raw_property_parse_root_list(span_of(big_type), "unknown.bl");
    REQUIRE_FALSE(big_rejected);
    REQUIRE(big_rejected.error().code == JCErrorCode::unsupported);
    REQUIRE(big_rejected.error().reason.find("65535") != std::string::npos);

    // Unknown variant type: payload length is undecodable, so it is rejected
    // with the raw value rather than guessed.
    Bytes variant_bytes;
    push_u8(variant_bytes, 1);
    push_u16(variant_bytes, 2);
    push_u16(variant_bytes, 1);
    push_u32(variant_bytes, 1);
    push_u8(variant_bytes, 'v');
    const JCOffset variant_offset = variant_bytes.size();
    push_u8(variant_bytes, 11);
    auto variant_rejected = raw_property_parse_root_list(span_of(variant_bytes), "unknown.bl");
    REQUIRE_FALSE(variant_rejected);
    REQUIRE(variant_rejected.error().code == JCErrorCode::unsupported);
    REQUIRE(variant_rejected.error().offset == variant_offset);
    REQUIRE(variant_rejected.error().reason.find("11") != std::string::npos);
}

TEST_CASE("Raw Property retains raw bytes, numeric ids and exact source ranges", "[archive]") {
    // Little-endian assembly is pinned: 0x11223344 ships as 44 33 22 11.
    Bytes bytes;
    push_u8(bytes, 2); // section_count
    const JCOffset tag_section_offset = bytes.size();
    push_u16(bytes, 3);
    push_u16(bytes, 4);
    // Tag keeps every shipped byte exactly, including non-printable ones.
    const Bytes tag_bytes{0x43, 0x54, 0x00, 0xFF};
    append(bytes, tag_bytes);
    const JCOffset variant_section_offset = bytes.size();
    push_u16(bytes, 2);
    push_u16(bytes, 1);
    push_u32(bytes, 2);
    push_ascii(bytes, "id");
    const JCOffset variant_offset = bytes.size();
    push_u8(bytes, 1); // Int32
    push_i32(bytes, 0x11223344);

    auto parsed = raw_property_parse_root_list(span_of(bytes), "raw.bl");
    REQUIRE(parsed);
    const RawPropertyNode &root = parsed.value()[0];
    REQUIRE(root.offset == 0);
    REQUIRE(root.size == bytes.size());

    // Exact source ranges for provenance.
    REQUIRE(root.sections[0].offset == tag_section_offset);
    REQUIRE(root.sections[0].size == 4 + tag_bytes.size());
    REQUIRE(root.sections[0].tag == tag_bytes);
    REQUIRE(root.sections[1].offset == variant_section_offset);
    REQUIRE(root.sections[1].named_variants[0].variant.offset == variant_offset);
    REQUIRE(bytes[variant_offset] == 1); // provenance offset points at the type byte
    REQUIRE(root.sections[1].named_variants[0].variant.size == 5);
    REQUIRE(root.sections[1].named_variants[0].variant.int32_value ==
            static_cast<std::int32_t>(0x11223344));

    // Hash ids stay numeric: no name mapping is invented for them.
    Bytes hashed;
    push_u8(hashed, 2);
    push_u16(hashed, 4);
    push_u16(hashed, 1);
    push_hashed_child_entry(hashed, 0xDEADBEEFU, leaf_node());
    push_u16(hashed, 5);
    push_u16(hashed, 1);
    push_hashed_variant_entry(hashed, 0xDEADBEEFU, var_i32(5));
    auto hashed_parsed = raw_property_parse_root_list(span_of(hashed), "raw.bl");
    REQUIRE(hashed_parsed);
    const RawPropertyNode &hashed_root = hashed_parsed.value()[0];
    REQUIRE(hashed_root.find_hashed_child(0xDEADBEEFU) != nullptr);
    REQUIRE(hashed_root.find_hashed_variant(0xDEADBEEFU)->int32_value == 5);
    // The id is not reachable as a name in any form.
    REQUIRE(hashed_root.find_named_variant("3735928559") == nullptr);
    REQUIRE(hashed_root.find_named_child("0xDEADBEEF") == nullptr);
    REQUIRE(hashed_root.find_hashed_child(0xDEADBEEEU) == nullptr);

    // f32 payloads keep their exact bit patterns, including -0.0f.
    Bytes floats;
    push_u8(floats, 1);
    push_u16(floats, 2);
    push_u16(floats, 1);
    push_named_variant_entry(floats, "negzero", var_f32(-0.0f));
    auto floats_parsed = raw_property_parse_root_list(span_of(floats), "raw.bl");
    REQUIRE(floats_parsed);
    const float decoded =
        floats_parsed.value()[0].sections[0].named_variants[0].variant.float32_value;
    REQUIRE(std::signbit(decoded));
    std::uint32_t bits = 0;
    std::memcpy(&bits, &decoded, sizeof(bits));
    REQUIRE(bits == 0x80000000U);
}
