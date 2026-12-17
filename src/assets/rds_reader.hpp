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
// M7 RDS roads reader — ROAD/ROA2 `.rds` road-spline payloads.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. Each parser
// consumes one complete file payload as a byte span and returns immutable
// typed metadata. The minimap and route consumers (later layers) read the
// exposed splines/junctions; nothing here invents geometry or smooths
// polylines (docs/decoding-reference.md section 2.9: straight
// control-point polylines beat Chaikin smoothing for minimap reproduction).
//
// Format evidence: docs/decoding-reference.md section 2.9 (RDS roads) and
// section 10 (format census). Repository layout:
// docs/implementation-plan.md section 3.2 (assets/rds_reader), section 10
// (byte tests plus the optional corpus gate), section 13 (contracts, raw
// fields preserved, one-term-per-thing) and milestone M7 (HUD/minimap).
//
// Grammar (all integers little-endian; the host byte order is never assumed):
//
//   file     := magic[4] ("ROAD" | "ROA2"), u16 declared_splines, spline[...]
//   spline   := u16 name_len, char name[name_len],
//               u32 width, u32 flags, u32 texture, u32 kind,
//               u16 point_count, point[point_count],
//               if ROA2: u16 branch_count, branch[branch_count]
//   point    := f32 x, f32 y, f32 z, f32 scale          (16 bytes)
//   branch   := u8 key[8], u8 link_index, u8 lane, u8 point_index, u8 flags
//                                                              (12 bytes)
//   footer   := u16 junction_count, junction[junction_count]
//   junction := f32 x, f32 y, f32 z, u32 link_count,
//               (u32 spline_index, u32 point_index)[link_count]
//
// Shipped census (docs section 2.9): 599 payloads parse — 563 ROAD, 36
// ROA2; 3,273 splines, 46,012 points, 13,592 branches, 2,511 junctions,
// 5,286 links. Trailing zero padding is 0..5 bytes. `width` is integer
// metres (1..25 shipped). `texture = -1` is the default sentinel and `-2`
// also occurs; no texture-name table ships. `kind` ranges 0..7 (the A1M1
// examples jeep 3 / boat 1 / jet 4 are examples, not a global enum).
// Spline `flags` are usually zero; -1, -2 and -8 occur. Point `scale` is
// 0.5 on 97.4% of points. 5,285/5,286 footer links resolve; 5,113 valid
// links lie within 1 m of their control point.
//
// Conventions:
//
// - Unknowns stay raw, never coerced: the point `scale`, the eight-byte
//   branch `key`, spline `flags` and the `texture`/`kind` words are
//   preserved verbatim. The scale and branch-key semantics are unknown
//   (docs section 2.9), so no reader here interprets them.
//
// - declared_splines mismatch policy (chosen and documented): the grammar
//   is count-driven — there is no independent "actual" spline count field,
//   so the parser reads exactly `declared_splines` splines. A mismatch can
//   only surface structurally: declared > actual truncates mid-spline
//   (malformed), and actual > declared leaves spline bytes after the
//   footer, which cannot be the 0..5 zero padding (a spline record is at
//   least 20 bytes) and is rejected as malformed. Both cases are
//   structured JCError results, never silent tolerance.
//
// - Caps bound every allocation before stream bytes are inspected:
//   declared_splines, junction_count, link_count and name lengths are
//   checked against the caps below, and every array reservation is first
//   bounded by the remaining payload bytes. The format has no recursion.
//
// - Footer links are preserved exactly as authored, including dangling
//   ones (the shipped set carries one: 5,285/5,286 resolve). Resolution
//   is reported by jc_resolve_rds_links()/jc_rds_link_stats(), never
//   applied by the parser.
//
// - All decoded fields carry JCProvenance::decoded (shipped bytes establish
//   the layout).
// ---------------------------------------------------------------------------

// --- Record identity, sizes and caps (docs section 2.9) ----------------------

inline constexpr std::size_t kRdsMinFileBytes = 6;        // magic[4] + u16 declared_splines
inline constexpr std::size_t kRdsPointBytes = 16;         // f32 x, y, z, scale
inline constexpr std::size_t kRdsBranchBytes = 12;        // key[8] + 4 u8 fields
inline constexpr std::size_t kRdsJunctionBaseBytes = 16;  // 3 f32 + u32 link_count
inline constexpr std::size_t kRdsLinkBytes = 8;           // u32 spline_index + u32 point_index
inline constexpr std::size_t kRdsSplineMinBytes = 20;     // name_len + 4 u32 + point_count (ROAD)
inline constexpr std::size_t kRdsSplineMinBytesRoA2 = 22; // ROAD minimum + u16 branch_count

// Trailing zero padding: the shipped set carries 0..5 bytes (docs section 2.9).
// More bytes, or any non-zero trailing byte, is a structured malformed error
// (see the declared_splines mismatch policy above).
inline constexpr std::size_t kRdsMaxTrailingPadding = 5;

// Sanity caps above the shipped per-file range; they bound allocation before
// any stream byte is inspected. Shipped totals across all 599 payloads are
// 3,273 splines, 2,511 junctions and 5,286 links, so no shipped file exceeds
// these caps. point_count and branch_count are u16 (type-bound at 65,535) and
// are additionally bounded by the remaining payload bytes before reservation.
inline constexpr std::uint32_t kRdsMaxSplineCount = 4096;
inline constexpr std::uint32_t kRdsMaxNameLength = 4096;
inline constexpr std::uint32_t kRdsMaxJunctionCount = 4096;
inline constexpr std::uint32_t kRdsMaxLinkCount = 4096;

// --- File identity (docs section 2.9) ----------------------------------------

// The two shipped magic words. ROAD files omit the per-spline branch block;
// ROA2 files carry it after each spline's points.
enum class RdsMagic : std::uint8_t {
    road,  // "ROAD": 563 shipped payloads
    road2, // "ROA2": 36 shipped payloads, splines carry branch records
};

// Returns the four-byte magic word for a parsed file identity: "ROAD" or
// "ROA2".
std::string_view jc_rds_magic_name(RdsMagic magic) noexcept;

// --- Typed models (docs section 2.9) -----------------------------------------

// One 16-byte control point. The position components are the authored
// control-point coordinates; the fourth float `scale` is preserved exactly
// as stored (0.5 on 97.4% of shipped points, 0.0/0.1 on the rest). Its
// semantics are unknown (docs section 2.9): no consumer here interprets it.
struct RdsPoint {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    // Raw authored fourth float; unknown semantics, preserved verbatim.
    float scale = 0.0f;
};

// One 12-byte ROA2 branch record. The eight-byte `key` is opaque authored
// data with unknown semantics (docs section 2.9); it is preserved verbatim
// and never interpreted. The four trailing bytes keep their authored names.
struct RdsBranch {
    // Raw eight authored bytes; unknown semantics, preserved verbatim.
    std::array<std::uint8_t, 8> key{};
    std::uint8_t link_index = 0;
    std::uint8_t lane = 0;
    std::uint8_t point_index = 0;
    // Raw byte; semantics unknown, preserved verbatim.
    std::uint8_t flags = 0;
};

// One authored road spline. `width` is integer metres (1..25 shipped).
// `flags`, `texture` and `kind` are raw words: flags are usually zero with
// -1/-2/-8 occurring, texture -1 is the default sentinel and -2 also occurs
// (no texture-name table ships), and kind ranges 0..7 without a shipped
// global enum (the A1M1 jeep 3 / boat 1 / jet 4 values are examples only).
// All are preserved, never coerced.
struct RdsSpline {
    // Authored name bytes, verbatim (name_len-prefixed, not NUL-terminated).
    std::string name;
    std::uint32_t width = 0;
    std::uint32_t flags = 0;
    std::uint32_t texture = 0;
    std::uint32_t kind = 0;
    // Control points in file order; the minimap stroke uses these directly
    // as a straight polyline (docs section 2.9).
    std::vector<RdsPoint> points;
    // Branch records in file order; always empty for ROAD files, which omit
    // the block by grammar.
    std::vector<RdsBranch> branches;
};

// One footer link: an authored (spline_index, point_index) pair. The parser
// preserves every pair as written; a pair whose indices fall outside the
// file is dangling and is reported by the resolution helpers, never dropped
// or clamped (the shipped set carries exactly one such link).
struct RdsJunctionLink {
    std::uint32_t spline_index = 0;
    std::uint32_t point_index = 0;
};

// One junction record: a position plus its authored link list.
struct RdsJunction {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    std::vector<RdsJunctionLink> links;
};

// One parsed `.rds` payload. `jun<island>.rds` files supply island road
// networks for minimap strokes; `<mission>_mission.rds` files are AI paths,
// not minimap art (docs section 2.9) — this reader does not distinguish
// them; the caller chooses by filename.
struct RdsFile {
    RdsMagic magic = RdsMagic::road;
    // The u16 header word. The grammar is count-driven: exactly this many
    // splines are parsed (see the mismatch policy in the header comment).
    std::uint16_t declared_splines = 0;
    // Splines in file order; size always equals declared_splines after a
    // successful parse.
    std::vector<RdsSpline> splines;
    // Junctions in footer order.
    std::vector<RdsJunction> junctions;
    // Trailing zero bytes accepted after the footer (0..5 shipped).
    std::size_t trailing_padding = 0;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;

    // True for "ROA2" files, whose splines carry branch records.
    [[nodiscard]] bool is_roa2() const noexcept { return magic == RdsMagic::road2; }
    // Total control points across all splines.
    [[nodiscard]] std::size_t point_count() const noexcept;
    // Total branch records across all splines (ROA2 only).
    [[nodiscard]] std::size_t branch_count() const noexcept;
    // Total footer links across all junctions.
    [[nodiscard]] std::size_t link_count() const noexcept;
};

// Parses one complete `.rds` payload. Inputs: the file bytes and an optional
// `source` label for errors (defaults to "RDS"; callers pass the entry path
// or record id). Outputs: RdsFile with the magic, every spline (name, width,
// flags, texture, kind, points, ROA2 branches), every junction with its
// links, the accepted trailing padding and decoded provenance. Errors
// (malformed): fewer than 6 bytes, a magic other than "ROAD"/"ROA2", a
// declared_splines above kRdsMaxSplineCount or one whose minimum record size
// cannot fit the payload, a name length above kRdsMaxNameLength, a truncated
// spline name/header/points/branch block, a truncated junction footer, record
// or link list, a junction_count above kRdsMaxJunctionCount, a link_count
// above kRdsMaxLinkCount, or trailing bytes beyond kRdsMaxTrailingPadding
// (only zero padding is accepted; a non-zero trailing byte is malformed).
// Dangling footer links are NOT errors: they are preserved and
// reported by the resolution helpers. All 599 shipped payloads (563 ROAD,
// 36 ROA2) parse with zero failures. Provenance: decoded. Testable from byte
// vectors; no file I/O.
[[nodiscard]] JCResult<RdsFile> jc_parse_rds_file(std::span<const std::uint8_t> bytes,
                                                  std::string_view source = "RDS");

// --- Footer link resolution (docs section 2.9) -------------------------------

// Resolves one footer link to its control point. Returns the point when both
// indices are in range (spline_index < splines.size() and point_index <
// points.size()), otherwise nullptr. Never fails and never clamps: the
// shipped set carries one dangling link (5,285/5,286 resolve) and it stays
// visible to the caller. Provenance: decoded. Testable from byte vectors.
const RdsPoint *jc_rds_find_point(const RdsFile &file, std::uint32_t spline_index,
                                  std::uint32_t point_index) noexcept;

// One resolved footer link. `distance_metres` is the 3D Euclidean distance
// between the junction position and the referenced control point; it is set
// exactly when `resolves` is true (docs section 2.9 counts links "within
// 1 m" of their control point with this metric, inclusive of 1 m).
struct RdsResolvedLink {
    std::uint32_t junction_index = 0; // index into RdsFile::junctions
    std::uint32_t link_index = 0;     // index into that junction's links
    std::uint32_t spline_index = 0;   // the authored pair, preserved as written
    std::uint32_t point_index = 0;
    bool resolves = false; // both indices in range
    std::optional<float> distance_metres;
};

// Resolves every footer link of every junction, in junction then link order.
// Inputs: a parsed RdsFile. Outputs: one RdsResolvedLink per authored link.
// Never fails: dangling links are reported with resolves = false rather than
// as errors, so a caller can surface authoring gaps without aborting. The
// shipped census is 5,286 links, 5,285 resolving, 5,113 within 1 m.
// Provenance: decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] std::vector<RdsResolvedLink> jc_resolve_rds_links(const RdsFile &file);

// Aggregate footer-link resolution statistics for one file: total links, how
// many resolve, how many dangle, and how many resolve within 1 m of their
// control point (3D Euclidean, inclusive). Mirrors the docs section 2.9
// census per payload. Provenance: decoded.
struct RdsLinkStats {
    std::size_t total_links = 0;
    std::size_t resolved_links = 0;
    std::size_t dangling_links = 0;
    std::size_t within_one_metre = 0;
};

// Computes jc_resolve_rds_links statistics for one file. Provenance:
// decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] RdsLinkStats jc_rds_link_stats(const RdsFile &file);

} // namespace just_godot
