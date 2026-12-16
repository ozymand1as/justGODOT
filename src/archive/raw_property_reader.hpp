#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// Raw Property tree reader (docs/decoding-reference.md section 1.3).
//
// Format, all integers little-endian and read without platform-endian
// assumptions:
//
//   node     := u8 section_count, section[section_count]
//   section  := u16 type, u16 element_count, payload
//   type 0   := authored no-value entries: element_count entries, no payload
//   type 1   := named child nodes: element_count * (u32 name_len, ASCII name, node)
//   type 2   := named variants:    element_count * (u32 name_len, ASCII name, variant)
//   type 3   := ASCII tag: element_count bytes
//   type 4   := hashed child nodes: element_count * (u32 id, node)
//   type 5   := hashed variants:    element_count * (u32 id, variant)
//
// Variant payloads by type id: 0 Null (no payload), 1 i32, 2 f32,
// 3 u16 length + bytes, 4/5/6 = 2/3/4 f32, 7 = 9 f32 (Matrix3x3),
// 8 = 12 f32 (Matrix4x3), 9 = u32 count + count i32, 10 = u32 count + count
// f32. Matrix payloads keep every float in shipped order; class-specific
// interpretation (row-major basis rows, spawn forward, diameters) belongs to
// higher layers and is never applied here.
//
// Caps are enforced with structured errors (source + offset + reason) before
// any allocation: node nesting at most kRawPropertyMaxDepth levels below the
// root, strings at most kRawPropertyMaxString bytes, arrays at most
// kRawPropertyMaxArray elements and never larger than the remaining input.
//
// Raw retention policy: hash ids stay numeric and are never mapped to names;
// no-value entries and tags are kept exactly as authored; every decoded node,
// section and variant records its source offset and byte size. Type values
// outside the documented sets have no decodable payload length, so they are
// rejected with structured errors carrying the raw value and offset instead of
// being guessed or coerced.

// Maximum node nesting below the root. The root is depth 0; a node at depth
// greater than this limit is rejected.
inline constexpr std::size_t kRawPropertyMaxDepth = 64;

// Maximum length of any string-like field: child/variant names, tag bytes and
// byte-array variant payloads.
inline constexpr std::size_t kRawPropertyMaxString = 0x7fff;

// Maximum element count of integer and float array variants.
inline constexpr std::uint32_t kRawPropertyMaxArray = 1000000;

// Section type ids as shipped. Type 0 marks authored no-value entries and is
// distinct from an absent section; types 1..5 carry the documented payloads.
enum class RawPropertySectionType : std::uint16_t {
    NoValue = 0,
    NamedChildren = 1,
    NamedVariants = 2,
    Tag = 3,
    HashedChildren = 4,
    HashedVariants = 5,
};

// Variant type ids as shipped. Null carries no payload.
enum class RawPropertyVariantType : std::uint8_t {
    Null = 0,
    Int32 = 1,
    Float32 = 2,
    Bytes = 3,
    Vector2 = 4,
    Vector3 = 5,
    Vector4 = 6,
    Matrix3x3 = 7,
    Matrix4x3 = 8,
    Int32Array = 9,
    Float32Array = 10,
};

// One decoded variant. Exactly one payload field group is meaningful for the
// variant's type: int32_value (Int32), float32_value (Float32), byte_data
// (Bytes), float_values (Vector2/3/4, Matrix3x3/4x3, Float32Array) or
// int_values (Int32Array). Offsets and sizes are provenance: `offset` is the
// type byte's position in the parsed input and `size` covers the whole
// encoded variant including the type byte.
struct RawPropertyVariant {
    RawPropertyVariantType type = RawPropertyVariantType::Null;
    std::int32_t int32_value = 0;
    float float32_value = 0.0f;
    std::vector<std::uint8_t> byte_data;
    std::vector<float> float_values;
    std::vector<std::int32_t> int_values;
    JCOffset offset = 0;
    JCOffset size = 0;
};

struct RawPropertyNode;

// A named child node (section type 1 element).
struct RawPropertyNamedChild {
    std::string name;
    std::unique_ptr<RawPropertyNode> node;
};

// A named variant (section type 2 element).
struct RawPropertyNamedVariant {
    std::string name;
    RawPropertyVariant variant;
};

// A hashed child node (section type 4 element). The id stays numeric; no name
// mapping is invented for it.
struct RawPropertyHashedChild {
    std::uint32_t id = 0;
    std::unique_ptr<RawPropertyNode> node;
};

// A hashed variant (section type 5 element). The id stays numeric.
struct RawPropertyHashedVariant {
    std::uint32_t id = 0;
    RawPropertyVariant variant;
};

// One decoded section. Only the payload vector matching `type` is populated;
// the others stay empty. `offset` is the section header's position in the
// parsed input and `size` covers header plus payload. `element_count` is the
// count exactly as shipped.
struct RawPropertySection {
    RawPropertySectionType type = RawPropertySectionType::NoValue;
    std::uint16_t element_count = 0;
    std::vector<RawPropertyNamedChild> named_children;
    std::vector<RawPropertyNamedVariant> named_variants;
    std::vector<std::uint8_t> tag;
    std::vector<RawPropertyHashedChild> hashed_children;
    std::vector<RawPropertyHashedVariant> hashed_variants;
    JCOffset offset = 0;
    JCOffset size = 0;
};

// One decoded Raw Property node: its sections in source order plus the node's
// own source range. All members are public so tests and callers can iterate
// the tree directly; the find_* methods cover the documented lookup rules.
struct RawPropertyNode {
    std::vector<RawPropertySection> sections;
    JCOffset offset = 0;
    JCOffset size = 0;

    // Current-node lookups. Each returns the first match in section order or
    // nullptr when the current node has no such entry. These never descend
    // into child nodes.
    const RawPropertyNode *find_named_child(std::string_view name) const;
    const RawPropertyVariant *find_named_variant(std::string_view name) const;
    const RawPropertyNode *find_hashed_child(std::uint32_t id) const;
    const RawPropertyVariant *find_hashed_variant(std::uint32_t id) const;

    // Recursive lookups: current node first, then named children in order,
    // then hashed children in order, each subtree searched depth-first.
    const RawPropertyNode *find_named_child_recursive(std::string_view name) const;
    const RawPropertyVariant *find_named_variant_recursive(std::string_view name) const;
    const RawPropertyNode *find_hashed_child_recursive(std::uint32_t id) const;
    const RawPropertyVariant *find_hashed_variant_recursive(std::uint32_t id) const;
};

// Parses the complete root list. Inputs: `bytes` is the whole input, `source`
// labels errors and error offsets are byte offsets into `bytes`. Outputs: one
// root per node, consumed until EOF; an empty input yields an empty list.
// Errors (malformed): truncated nodes/sections/variants, oversized strings or
// arrays, nesting deeper than kRawPropertyMaxDepth, and section/variant type
// values outside the documented sets (reason carries the raw value and
// offset). On failure nothing is returned.
JCResult<std::vector<RawPropertyNode>>
raw_property_parse_root_list(std::span<const std::uint8_t> bytes,
                             std::string_view source = "raw_property");

// Transactional one-root parse for forward-scanning walkers (for example
// `.blo` chunk bodies). Inputs: `bytes` starts at a candidate root; `out` is
// the caller's destination. Outputs: on success `out` is replaced with the
// parsed root (offsets relative to `bytes`) and the result value is the number
// of consumed bytes; trailing bytes after the root are allowed and ignored.
// On failure `out` is left untouched and a structured error explains why, so
// a walker can advance one byte and retry without corrupting its results.
JCResult<std::size_t> raw_property_parse_one_root(std::span<const std::uint8_t> bytes,
                                                  RawPropertyNode &out,
                                                  std::string_view source = "raw_property");

// Splits a command string on space, tab, CR and LF. Consecutive delimiters
// produce no empty tokens and leading/trailing delimiters are ignored; an
// all-delimiter or empty string yields an empty vector. Used for the command
// strings carried by mission and logic variants.
std::vector<std::string> raw_property_split_command(std::string_view text);

} // namespace just_godot
