#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// M8 physics PFX graph reader — the tagged `.pfx` prototype object graph.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. Each parser
// consumes one complete payload as a byte span and returns the immutable
// object graph: the 68-byte header, the NAME table (class-name index ->
// name), and every DATA-A/DATA-B object with its raw payload span. Member
// interpretation (hkRigidBody offsets, shape layouts, vehicle framework,
// buoyancy, collision filters — docs/decoding-reference.md sections 7.2 to
// 7.6) is deliberately NOT done here; payloads stay raw so later steps can
// read members from the exposed spans (docs/implementation-plan.md sections
// 3.2 physics/, 3.4, 10 and milestone M8).
//
// Format evidence: docs/decoding-reference.md section 7.1 (tagged PFX graph),
// section 10 (format census baseline) and section 1.2 (SARC carriers);
// docs/implementation-plan.md section 3.2 (physics/pfx_reader), section 10
// (byte tests plus the optional corpus gate) and section 13 (contracts, raw
// fields preserved, one-term-per-thing). The shipped-corpus facts below were
// confirmed against the original installation (13,217 parseable `.pfx`/`.pfs`
// entries, 385,526 objects, zero malformed records).
//
// Grammar (all integers little-endian; the host byte order is never assumed):
//
//   header   := "PFX\0", u32 version (= 1), u32 count (semantics unpinned),
//               u8[56] reserved (zero in the whole shipped corpus; the first
//               reserved word is unknown and stays raw)
//   NAME     := u32 0xF00D5A33, u32 len (= 4 + name_len), u32 index,
//               char name[len - 4], u32 0xDEAD5A33
//   DATA-A   := u32 0xF00D0BEC, u32 len (= payload bytes), u32 object,
//               u32 parent (0xFFFFFFFF = none), u32 class, u8 payload[len],
//               u32 0xDEAD0BEC
//   DATA-B   := u32 0xF00DC0C3, u32 len (= 8 + payload bytes), u32 object,
//               u32 class, u8 payload[len - 8], u32 0xDEADC0C3
//
//   class indexes the NAME table; object and parent references are indices,
//   never live pointers. Records are contiguous: the corpus shows no
//   inter-record padding, and every parseable entry ends with 0..3 trailing
//   zero bytes ("records are 4-byte padded" in docs section 7.1 corresponds
//   to this EOF padding in the shipped bytes). A `.pfs` entry is a 64-byte
//   wrapper (a 4x4 matrix in the probes) followed by the embedded PFX at
//   offset 64 — seen in all 773 shipped `.pfs` payloads that carry one; one
//   shipped `.pfs` is a bare 64-byte matrix with no PFX at all. Universality
//   of the 64-byte offset is unproven beyond the shipped corpus, so the
//   entry parser accepts exactly two shapes: PFX at offset 0, or PFX at
//   offset 64.
//
// Conventions:
//
// - Unknowns stay raw, never coerced: the header `count` word (shipped values
//   1..19, semantics unpinned), the 56 reserved bytes, the stale host pointer
//   words inside serialized arrays and every payload byte are preserved
//   verbatim. Nothing here interprets them.
//
// - Arrays serialize as `[stale host pointer, count, capacity]` inside the
//   fixed object with the inline elements appended at the end of the payload
//   in member order. jc_pfx_array_view() reads the triple safely and
//   bounds-checks count before any element byte is touched; the stale pointer
//   is preserved but ignored. Locating one member's exact slice inside the
//   inline tail needs the class reflection and is deferred to the section
//   7.2+ steps.
//
// - Caps bound every allocation before stream bytes are inspected: name
//   length, payload length, the name-table index and the object count. Record
//   counts are inherently bounded by the input (each record consumes at
//   least 12 bytes), so no declared count ever drives a reservation.
//
// - Malformed magic/length/trailing-sentinel mismatch, truncation and
//   non-zero tail bytes are structured JCError results (source + offset +
//   reason); offsets are byte positions into the input span. A DATA record
//   whose class index has no NAME declaration is not an error: the object
//   keeps an empty class name (the shipped corpus declares every class it
//   uses, but unresolved references stay visible instead of failing).
//
// - All decoded fields carry JCProvenance::decoded (shipped bytes establish
//   the layout).
// ---------------------------------------------------------------------------

// --- Record identity, sizes and caps (docs section 7.1) ----------------------

inline constexpr std::size_t kPfxHeaderSize = 68;     // magic + version + count + 56 reserved
inline constexpr std::size_t kPfxPfsWrapperSize = 64; // `.pfs` matrix wrapper before the PFX
inline constexpr std::uint32_t kPfxVersion = 1;       // the only shipped version
inline constexpr std::uint32_t kPfxMagicName = 0xF00D5A33;
inline constexpr std::uint32_t kPfxMagicNameEnd = 0xDEAD5A33;
inline constexpr std::uint32_t kPfxMagicDataA = 0xF00D0BEC;
inline constexpr std::uint32_t kPfxMagicDataAEnd = 0xDEAD0BEC;
inline constexpr std::uint32_t kPfxMagicDataB = 0xF00DC0C3;
inline constexpr std::uint32_t kPfxMagicDataBEnd = 0xDEADC0C3;

// The four-byte file magic.
inline constexpr std::uint8_t kPfxFileMagic[4] = {'P', 'F', 'X', 0};

// DATA-A parent value meaning "no parent" (docs section 7.1 evidence).
inline constexpr std::uint32_t kPfxNoParent = 0xFFFFFFFFu;

// Sanity caps far above the shipped per-file range; they bound allocation and
// length arithmetic before any stream byte is inspected. Shipped facts: name
// lengths are short identifiers, payloads stay far below 4 MiB (the largest
// shipped entry is ~57 KiB), name indices are dense and small (max 3,336 over
// the whole corpus) and per-file object counts are far below 1 Mi.
inline constexpr std::size_t kPfxMaxNameLength = 4096;
inline constexpr std::size_t kPfxMaxPayloadBytes = 4u * 1024u * 1024u;
inline constexpr std::uint32_t kPfxMaxNameIndex = 65535;
inline constexpr std::size_t kPfxMaxObjects = 1u << 20;

// --- Typed models (docs section 7.1) -----------------------------------------

// The 68-byte PFX header. `version` must be 1 (the only shipped version; the
// 40 non-SARC version-2 records in the installation carry raw `.hke` XML, not
// tagged records, and are rejected as unsupported). `count` is preserved
// exactly as authored: its semantics are unpinned (shipped values 1..19), so
// it is never validated against the parsed record count. `reserved` keeps the
// 56 trailing header bytes verbatim: they are zero across the shipped corpus
// and the first reserved word is unknown, so nothing here interprets them.
struct PfxHeader {
    std::uint32_t version = 0;
    std::uint32_t count = 0;
    std::array<std::uint8_t, 56> reserved{};
};

// One NAME record: the class/prototype name table entry. `name` keeps the
// authored bytes verbatim (length len - 4; embedded NULs and any non-printable
// byte survive because the corpus never needs coercion and the reader never
// invents one).
struct PfxNameEntry {
    std::uint32_t index = 0; // the authored index other records reference
    std::string name;        // raw name bytes, verbatim
};

// One DATA-A or DATA-B object. `object_index` is the authored object id that
// payload cross-references use (it is not the position in PfxGraph::objects).
// `class_index` indexes the NAME table; `class_name` is the resolved name and
// is empty when no NAME record declared that index. `parent` is present only
// for DATA-A records (DATA-B has no parent field) and carries the authored
// value, 0xFFFFFFFF meaning "none". `payload` is the raw payload span into
// PfxGraph::source_bytes; nothing here interprets it. `record_offset` is the
// byte offset of the record's magic word within source_bytes (provenance).
struct PfxObject {
    std::uint32_t object_index = 0;
    std::uint32_t class_index = 0;
    std::string class_name;
    std::optional<std::uint32_t> parent;
    bool is_data_b = false;
    std::span<const std::uint8_t> payload;
    std::size_t record_offset = 0;
};

// One parsed tagged PFX payload. The graph owns a copy of the input bytes
// (`source_bytes`), so every payload span and `wrapper` stays valid for the
// lifetime of the graph. `pfx_offset` is 0 for a direct PFX payload and 64
// for a `.pfs` wrapper; `wrapper` exposes the bytes before the PFX magic
// verbatim (empty for a direct payload).
struct PfxGraph {
    PfxHeader header{};
    // Position == name index; nullopt where no NAME record declared the
    // index. Sized to the highest declared index + 1 (capped by
    // kPfxMaxNameIndex at parse time).
    std::vector<std::optional<PfxNameEntry>> names;
    // DATA objects in record order.
    std::vector<PfxObject> objects;
    // Graph-owned copy of the parsed input; payload spans point into it.
    std::vector<std::uint8_t> source_bytes;
    std::size_t pfx_offset = 0;
    std::span<const std::uint8_t> wrapper;
    // Evidence label: shipped bytes establish the layout.
    JCProvenance provenance = JCProvenance::decoded;

    // Name-table lookup: the authored name for a NAME-table index, or an
    // empty view when the index was never declared.
    [[nodiscard]] std::string_view class_name(std::uint32_t name_index) const noexcept {
        if (name_index < names.size() && names[name_index].has_value())
            return names[name_index]->name;
        return {};
    }
    // First object whose authored object_index matches, else nullptr. Object
    // ids are not guaranteed unique by the grammar; callers that need every
    // match scan objects themselves.
    [[nodiscard]] const PfxObject *find_object(std::uint32_t object_index) const noexcept;
};

// Parses one complete bare tagged PFX payload. Inputs: the file bytes (the
// "PFX\0" magic must sit at offset 0) and an optional `source` label for
// errors (defaults to "PFX"; callers pass the entry path or record id).
// Outputs: PfxGraph with the header, the sparse NAME table, every DATA object
// (object/class/parent indices, resolved class name, raw payload span) and
// decoded provenance. Errors (malformed): fewer than 68 bytes, a magic other
// than "PFX\0", an unknown record tag, a name length below 4 or above
// kPfxMaxNameLength, a payload length above kPfxMaxPayloadBytes, a DATA-B
// length below 8, a name index above kPfxMaxNameIndex, more than
// kPfxMaxObjects objects, any truncated record or trailing sentinel mismatch,
// and non-zero bytes in the EOF tail (the shipped entries carry 0..3 trailing
// zero bytes). Errors (unsupported): a version other than 1. Error offsets
// are byte positions into `bytes`. Testable purely from byte vectors; no file
// I/O. Provenance: decoded.
[[nodiscard]] JCResult<PfxGraph> jc_parse_pfx_graph(std::span<const std::uint8_t> bytes,
                                                    std::string_view source = "PFX");

// Parses one shipped `.pfx`/`.pfs` entry. Inputs: the entry bytes and an
// optional `source` label. A direct PFX payload (magic at offset 0) is parsed
// as-is; otherwise a 64-byte `.pfs` wrapper is assumed and the embedded PFX
// must sit at offset 64 (the shipped-corpus rule; see the header comment for
// the assumption). The graph exposes pfx_offset and the raw wrapper bytes.
// Errors: everything jc_parse_pfx_graph reports, plus (malformed) no "PFX\0"
// magic at offset 0 or 64 — the shipped corpus's bare 64-byte matrix `.pfs`
// entries land here. Testable purely from byte vectors; no file I/O.
// Provenance: decoded.
[[nodiscard]] JCResult<PfxGraph> jc_parse_pfx_entry(std::span<const std::uint8_t> bytes,
                                                    std::string_view source = "PFX");

// --- Graph access helpers (docs section 7.1) ---------------------------------

// Positions in PfxGraph::objects whose resolved class_name equals `class_name`
// exactly (byte-for-byte), in record order. Empty when nothing matches. This
// is the enumeration seam later steps use to walk one class at a time (for
// example every hkRigidBody in a graph). Provenance: decoded.
[[nodiscard]] std::vector<std::size_t> jc_pfx_objects_by_class(const PfxGraph &graph,
                                                               std::string_view class_name);

// --- Serialized array views (docs section 7.1) --------------------------------

// One safe view of a serialized `[stale host pointer, count, capacity]` array
// header. `stale_pointer` is the authored host pointer word: it is preserved
// verbatim and always ignored (the inline elements are the truth). `count` is
// the element count and `capacity` the authored capacity, both preserved
// exactly as serialized. `inline_tail` is every payload byte after the
// 12-byte header; `elements` is its first count * element_bytes bytes, which
// is the exact element region for the first (or only) array member of a
// payload. Multi-array members append their elements in member order at the
// end of the payload, so locating a later member's slice needs the class
// reflection and is deferred to the section 7.2+ steps.
struct PfxArrayView {
    std::uint32_t stale_pointer = 0;
    std::uint32_t count = 0;
    std::uint32_t capacity = 0;
    std::size_t element_bytes = 0;
    std::span<const std::uint8_t> inline_tail;
    std::span<const std::uint8_t> elements;
};

// Reads one array header from an object payload. Inputs: the raw payload span,
// the header's byte offset inside the payload and the serialized element size
// in bytes (for example 16 for a vector4, 4 for a float). Outputs:
// PfxArrayView with the raw triple and the validated element region. Errors
// (invalid_argument): element_bytes == 0. Errors (out_of_range): the header
// runs past the payload, or count * element_bytes does not fit the inline
// tail — an oversized count is rejected here, never read out of bounds.
// capacity is preserved raw and never checked against count (the shipped
// corpus carries capacity words the reader does not interpret). The stale
// pointer word is preserved and ignored. Testable purely from byte vectors.
// Provenance: decoded.
[[nodiscard]] JCResult<PfxArrayView> jc_pfx_array_view(std::span<const std::uint8_t> payload,
                                                       std::size_t header_offset,
                                                       std::size_t element_bytes);

} // namespace just_godot
