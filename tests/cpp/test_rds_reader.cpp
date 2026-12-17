// M7 RDS roads reader tests: ROAD/ROA2 `.rds` road-spline payloads.
// Synthetic byte fixtures only, so the suite is CI-safe without the original
// installation. Fixture layouts follow docs/decoding-reference.md section 2.9
// (RDS roads) and the section 10 census. The optional corpus check is an
// opt-in TEST_CASE at the bottom that skips itself when JC_GAME_ROOT is
// unset; it reads the installation read-only and commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/rds_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;
using PointPair = std::pair<std::uint32_t, std::uint32_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void append_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

void append_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

void append_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}

void append_text(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}

RdsPoint make_point(float x, float y, float z, float scale) {
    RdsPoint point;
    point.x = x;
    point.y = y;
    point.z = z;
    point.scale = scale;
    return point;
}

// Reads a little-endian u32 from a fixture at an absolute offset (stride
// probes: the fixtures are written by this file, so the layout is known).
std::uint32_t fixture_u32(const Bytes &bytes, std::size_t at) {
    return static_cast<std::uint32_t>(bytes[at]) |
           (static_cast<std::uint32_t>(bytes[at + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[at + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[at + 3]) << 24);
}

float fixture_f32(const Bytes &bytes, std::size_t at) {
    const std::uint32_t bits = fixture_u32(bytes, at);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// --- RDS fixture builder -------------------------------------------------------

struct RdsBuilder {
    Bytes bytes;

    void header(std::string_view magic, std::uint16_t declared_splines) {
        append_text(bytes, magic);
        append_u16(bytes, declared_splines);
    }

    // Appends one spline record. `roa2` selects whether the branch block is
    // written (ROAD files omit it by grammar; the builder only writes it for
    // ROA2 fixtures).
    void spline(std::string_view name, std::uint32_t width, std::uint32_t flags,
                std::uint32_t texture, std::uint32_t kind, std::span<const RdsPoint> points,
                bool roa2, std::span<const RdsBranch> branches = {}) {
        append_u16(bytes, static_cast<std::uint16_t>(name.size()));
        append_text(bytes, name);
        append_u32(bytes, width);
        append_u32(bytes, flags);
        append_u32(bytes, texture);
        append_u32(bytes, kind);
        append_u16(bytes, static_cast<std::uint16_t>(points.size()));
        for (const RdsPoint &point : points) {
            append_f32(bytes, point.x);
            append_f32(bytes, point.y);
            append_f32(bytes, point.z);
            append_f32(bytes, point.scale);
        }
        if (roa2) {
            append_u16(bytes, static_cast<std::uint16_t>(branches.size()));
            for (const RdsBranch &branch : branches) {
                bytes.insert(bytes.end(), branch.key.begin(), branch.key.end());
                bytes.push_back(branch.link_index);
                bytes.push_back(branch.lane);
                bytes.push_back(branch.point_index);
                bytes.push_back(branch.flags);
            }
        }
    }

    void junction_count(std::uint16_t count) { append_u16(bytes, count); }

    void junction(float x, float y, float z, std::span<const PointPair> links) {
        append_f32(bytes, x);
        append_f32(bytes, y);
        append_f32(bytes, z);
        append_u32(bytes, static_cast<std::uint32_t>(links.size()));
        for (const PointPair &link : links) {
            append_u32(bytes, link.first);
            append_u32(bytes, link.second);
        }
    }

    void zeros(std::size_t count) { bytes.insert(bytes.end(), count, 0); }
};

// ROAD, zero splines, zero junctions: the smallest valid payload (8 bytes).
Bytes make_empty_road() {
    RdsBuilder builder;
    builder.header("ROAD", 0);
    builder.junction_count(0);
    return builder.bytes;
}

// Two-spline ROAD file used by the field/stride/resolution tests:
//   spline 0 "Sheldons_Road": width 12, flags 0, texture -1, kind 3,
//           points (1,2,3,0.5) (4,5,6,0.5) (7,8,9,0.0)
//   spline 1 "JetPatrol1":    width 6, flags -8, texture -2, kind 4,
//           points (0,0,0,0.5) (10,10,10,0.1)
//   junction 0 at (1,2,3):     link (0,0)            -> 0 m
//   junction 1 at (100,100,100): links (1,1)         -> 155.88 m,
//                                       (9,0) dangling spline,
//                                       (0,7) dangling point
Bytes make_two_spline_road() {
    const std::array<RdsPoint, 3> points0 = {make_point(1.0f, 2.0f, 3.0f, 0.5f),
                                             make_point(4.0f, 5.0f, 6.0f, 0.5f),
                                             make_point(7.0f, 8.0f, 9.0f, 0.0f)};
    const std::array<RdsPoint, 2> points1 = {make_point(0.0f, 0.0f, 0.0f, 0.5f),
                                             make_point(10.0f, 10.0f, 10.0f, 0.1f)};
    const std::array<PointPair, 1> links0 = {PointPair{0u, 0u}};
    const std::array<PointPair, 3> links1 = {PointPair{1u, 1u}, PointPair{9u, 0u},
                                             PointPair{0u, 7u}};

    RdsBuilder builder;
    builder.header("ROAD", 2);
    builder.spline("Sheldons_Road", 12u, 0u, 0xFFFFFFFFu, 3u, points0, false);
    builder.spline("JetPatrol1", 6u, 0xFFFFFFF8u, 0xFFFFFFFEu, 4u, points1, false);
    builder.junction_count(2);
    builder.junction(1.0f, 2.0f, 3.0f, links0);
    builder.junction(100.0f, 100.0f, 100.0f, links1);
    return builder.bytes;
}

} // namespace

// --- Valid ROAD parsing --------------------------------------------------------

TEST_CASE("RDS: ROAD valid two-spline file parses with exact fields") {
    const Bytes bytes = make_two_spline_road();
    auto parsed = jc_parse_rds_file(bytes, "synthetic.road");
    REQUIRE(parsed);
    const RdsFile &file = parsed.value();

    CHECK(file.magic == RdsMagic::road);
    CHECK(jc_rds_magic_name(file.magic) == "ROAD");
    CHECK_FALSE(file.is_roa2());
    CHECK(file.declared_splines == 2);
    CHECK(file.splines.size() == 2);
    CHECK(file.trailing_padding == 0);
    CHECK(jc_provenance_is_decoded(file.provenance));
    CHECK(file.point_count() == 5);
    CHECK(file.branch_count() == 0);
    CHECK(file.link_count() == 4);

    // Spline 0: name, width/flags/texture/kind and every point component.
    const RdsSpline &spline0 = file.splines[0];
    CHECK(spline0.name == "Sheldons_Road");
    CHECK(spline0.width == 12u);
    CHECK(spline0.flags == 0u);
    CHECK(spline0.texture == 0xFFFFFFFFu); // -1 default sentinel, raw word
    CHECK(spline0.kind == 3u);
    REQUIRE(spline0.points.size() == 3);
    CHECK(spline0.points[0].x == Catch::Approx(1.0f));
    CHECK(spline0.points[0].y == Catch::Approx(2.0f));
    CHECK(spline0.points[0].z == Catch::Approx(3.0f));
    CHECK(spline0.points[0].scale == Catch::Approx(0.5f));
    CHECK(spline0.points[2].scale == Catch::Approx(0.0f));
    CHECK(spline0.branches.empty());

    // Spline 1: sentinel words preserved verbatim (flags -8, texture -2).
    const RdsSpline &spline1 = file.splines[1];
    CHECK(spline1.name == "JetPatrol1");
    CHECK(spline1.width == 6u);
    CHECK(spline1.flags == 0xFFFFFFF8u);
    CHECK(spline1.texture == 0xFFFFFFFEu);
    CHECK(spline1.kind == 4u);
    REQUIRE(spline1.points.size() == 2);
    CHECK(spline1.points[1].x == Catch::Approx(10.0f));
    CHECK(spline1.points[1].scale == Catch::Approx(0.1f));

    // Footer: junction positions and authored link pairs.
    REQUIRE(file.junctions.size() == 2);
    CHECK(file.junctions[0].x == Catch::Approx(1.0f));
    CHECK(file.junctions[0].y == Catch::Approx(2.0f));
    CHECK(file.junctions[0].z == Catch::Approx(3.0f));
    REQUIRE(file.junctions[0].links.size() == 1);
    CHECK(file.junctions[0].links[0].spline_index == 0u);
    CHECK(file.junctions[0].links[0].point_index == 0u);
    REQUIRE(file.junctions[1].links.size() == 3);
    CHECK(file.junctions[1].links[2].spline_index == 0u);
    CHECK(file.junctions[1].links[2].point_index == 7u);
}

TEST_CASE("RDS: empty ROAD file (zero splines, zero junctions) parses") {
    const Bytes bytes = make_empty_road();
    auto parsed = jc_parse_rds_file(bytes);
    REQUIRE(parsed);
    CHECK(parsed.value().magic == RdsMagic::road);
    CHECK(parsed.value().declared_splines == 0);
    CHECK(parsed.value().splines.empty());
    CHECK(parsed.value().junctions.empty());
    CHECK(parsed.value().trailing_padding == 0);
}

// --- Valid ROA2 parsing --------------------------------------------------------

TEST_CASE("RDS: ROA2 parses branch records with raw 8-byte keys") {
    const std::array<RdsPoint, 2> points = {make_point(1.0f, 0.0f, -1.0f, 0.5f),
                                            make_point(2.0f, 0.0f, -2.0f, 0.5f)};
    std::array<RdsBranch, 2> branches{};
    branches[0].key = {0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u};
    branches[0].link_index = 3u;
    branches[0].lane = 1u;
    branches[0].point_index = 1u;
    branches[0].flags = 0xFFu;
    branches[1].key = {0xDEu, 0xADu, 0xBEu, 0xEFu, 0x00u, 0x11u, 0x22u, 0x33u};
    branches[1].link_index = 0u;
    branches[1].lane = 0u;
    branches[1].point_index = 0u;
    branches[1].flags = 0u;

    RdsBuilder builder;
    builder.header("ROA2", 1);
    builder.spline("A1M1", 8u, 0u, 0xFFFFFFFFu, 1u, points, true, branches);
    builder.junction_count(0);

    auto parsed = jc_parse_rds_file(builder.bytes, "synthetic.roa2");
    REQUIRE(parsed);
    const RdsFile &file = parsed.value();
    CHECK(file.magic == RdsMagic::road2);
    CHECK(jc_rds_magic_name(file.magic) == "ROA2");
    CHECK(file.is_roa2());
    REQUIRE(file.splines.size() == 1);
    CHECK(file.splines[0].name == "A1M1");
    CHECK(file.branch_count() == 2);
    REQUIRE(file.splines[0].branches.size() == 2);

    // The eight-byte key is opaque authored data: every byte preserved
    // verbatim, never interpreted (docs section 2.9).
    const std::array<std::uint8_t, 8> expected0 = {0x01u, 0x02u, 0x03u, 0x04u,
                                                   0x05u, 0x06u, 0x07u, 0x08u};
    const std::array<std::uint8_t, 8> expected1 = {0xDEu, 0xADu, 0xBEu, 0xEFu,
                                                   0x00u, 0x11u, 0x22u, 0x33u};
    CHECK(file.splines[0].branches[0].key == expected0);
    CHECK(file.splines[0].branches[1].key == expected1);
    CHECK(file.splines[0].branches[0].link_index == 3u);
    CHECK(file.splines[0].branches[0].lane == 1u);
    CHECK(file.splines[0].branches[0].point_index == 1u);
    CHECK(file.splines[0].branches[0].flags == 0xFFu);
    CHECK(file.splines[0].branches[1].link_index == 0u);
    CHECK(file.splines[0].branches[1].flags == 0u);
}

TEST_CASE("RDS: ROA2 spline with zero branches parses") {
    const std::array<RdsPoint, 1> points = {make_point(0.0f, 0.0f, 0.0f, 0.5f)};
    RdsBuilder builder;
    builder.header("ROA2", 1);
    builder.spline("Empty", 4u, 0u, 0xFFFFFFFFu, 0u, points, true);
    builder.junction_count(0);

    auto parsed = jc_parse_rds_file(builder.bytes);
    REQUIRE(parsed);
    CHECK(parsed.value().is_roa2());
    REQUIRE(parsed.value().splines.size() == 1);
    CHECK(parsed.value().splines[0].branches.empty());
    CHECK(parsed.value().branch_count() == 0);
}

// --- Bad magic and short inputs ------------------------------------------------

TEST_CASE("RDS: bad magic rejected") {
    // Magic is the exact four bytes "ROAD" or "ROA2"; case matters and no
    // other word is accepted.
    const std::string_view magics[] = {"ROA3", "roa2", "road", "XXXX", "R0AD", "ROA!"};
    for (const std::string_view magic : magics) {
        CAPTURE(magic);
        Bytes bytes;
        append_text(bytes, magic);
        append_u16(bytes, 0);
        append_u16(bytes, 0);
        auto parsed = jc_parse_rds_file(bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().offset == 0);
    }
}

TEST_CASE("RDS: short header rejected") {
    const Bytes full = make_empty_road();
    for (std::size_t size = 0; size < kRdsMinFileBytes; ++size) {
        CAPTURE(size);
        Bytes truncated(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(size));
        auto parsed = jc_parse_rds_file(truncated);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().offset == 0);
    }
}

// --- Truncation and count-driven mismatch --------------------------------------

TEST_CASE("RDS: every truncation of a valid file is a structured error") {
    const Bytes full = make_two_spline_road();
    // No proper prefix of a valid file may parse: the grammar is
    // count-driven, so cutting into any record runs the parser out of bytes
    // and yields malformed rather than a partial success.
    for (std::size_t size = 0; size < full.size(); ++size) {
        CAPTURE(size);
        Bytes prefix(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(size));
        auto parsed = jc_parse_rds_file(prefix);
        if (size == full.size()) {
            REQUIRE(parsed);
            continue;
        }
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("RDS: declared spline count above the cap rejected") {
    RdsBuilder builder;
    builder.header("ROAD", static_cast<std::uint16_t>(kRdsMaxSplineCount + 1));
    builder.junction_count(0);
    auto parsed = jc_parse_rds_file(builder.bytes);
    REQUIRE_FALSE(parsed);
    CHECK(parsed.error().code == JCErrorCode::malformed);
    CHECK(parsed.error().offset == 4);
}

TEST_CASE("RDS: declared/actual mismatch is a structured error, not tolerance") {
    // Policy (docs section 2.9, reader header): the grammar is count-driven,
    // so declared_splines IS the actual count. declared > actual surfaces as
    // a structured malformed error; actual > declared leaves spline bytes
    // after the footer, which cannot be the 0..5 zero padding.

    // declared > actual, minimum-size pre-check: 100 splines cannot fit.
    {
        const std::array<RdsPoint, 1> points = {make_point(0.0f, 0.0f, 0.0f, 0.5f)};
        RdsBuilder builder;
        builder.header("ROAD", 100);
        builder.spline("Only", 4u, 0u, 0xFFFFFFFFu, 0u, points, false);
        builder.junction_count(0);
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().offset == 4);
        CHECK(parsed.error().reason.find("declared spline count") != std::string::npos);
    }

    // declared > actual, truncation inside the missing spline.
    {
        const Bytes full = make_two_spline_road();
        Bytes bytes(full);
        // Rewrite the declared count from 2 to 3 (offset 4..5, little-endian).
        bytes[4] = 3;
        bytes[5] = 0;
        auto parsed = jc_parse_rds_file(bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }

    // actual > declared: two splines written, one declared. The undeclared
    // spline's bytes are then misread as footer data, which runs into
    // truncation or implausible counts — the count-driven grammar has no
    // other signal, so the mismatch is rejected as a structured error rather
    // than tolerated. (An undeclared spline can never be the 0..5 zero
    // padding: a spline record is at least 20 bytes.)
    {
        const std::array<RdsPoint, 1> points = {make_point(0.0f, 0.0f, 0.0f, 0.5f)};
        RdsBuilder builder;
        builder.header("ROAD", 1);
        builder.spline("First", 4u, 0u, 0xFFFFFFFFu, 0u, points, false);
        builder.spline("Second", 4u, 0u, 0xFFFFFFFFu, 0u, points, false);
        builder.junction_count(0);
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }
}

// --- Field preservation and record strides --------------------------------------

TEST_CASE("RDS: spline name/width/flags/texture/kind preserved verbatim") {
    // Extreme-but-plausible words: width 25 (shipped max), flags -8,
    // texture -2 (second shipped sentinel), kind 7 (shipped max).
    const std::array<RdsPoint, 0> points{};
    RdsBuilder builder;
    builder.header("ROAD", 1);
    builder.spline("jun_03", 25u, 0xFFFFFFF8u, 0xFFFFFFFEu, 7u, points, false);
    builder.junction_count(0);

    auto parsed = jc_parse_rds_file(builder.bytes);
    REQUIRE(parsed);
    REQUIRE(parsed.value().splines.size() == 1);
    const RdsSpline &spline = parsed.value().splines[0];
    CHECK(spline.name == "jun_03");
    CHECK(spline.width == 25u);
    CHECK(spline.flags == 0xFFFFFFF8u);
    CHECK(spline.texture == 0xFFFFFFFEu);
    CHECK(spline.kind == 7u);
    CHECK(spline.points.empty());
}

TEST_CASE("RDS: control points are 16-byte records with scale preserved") {
    // Distinct components per point and per slot pin the x,y,z,scale order
    // and the 16-byte stride; the raw fixture bytes are probed at the
    // computed offsets to prove the layout, not just the parsed values.
    const std::array<RdsPoint, 3> points = {
        make_point(1.5f, -2.5f, 3.25f, 0.5f),
        make_point(100.0f, 200.0f, 300.0f, 0.1f),
        make_point(-7.125f, 0.0f, 8.5f, 2.5f),
    };
    RdsBuilder builder;
    builder.header("ROAD", 1);
    builder.spline("Stride", 8u, 0u, 0xFFFFFFFFu, 0u, points, false);
    builder.junction_count(0);
    const Bytes &bytes = builder.bytes;

    auto parsed = jc_parse_rds_file(bytes);
    REQUIRE(parsed);
    REQUIRE(parsed.value().splines.size() == 1);
    const RdsSpline &spline = parsed.value().splines[0];
    REQUIRE(spline.points.size() == 3);
    for (std::size_t i = 0; i < points.size(); ++i) {
        CHECK(spline.points[i].x == Catch::Approx(points[i].x));
        CHECK(spline.points[i].y == Catch::Approx(points[i].y));
        CHECK(spline.points[i].z == Catch::Approx(points[i].z));
        // The unknown fourth float is preserved exactly, including the
        // non-0.5 values (docs section 2.9: scale semantics unknown).
        CHECK(spline.points[i].scale == Catch::Approx(points[i].scale));
    }

    // Raw layout probe: name_len(2) + name(6) + 4*u32(16) + point_count(2)
    // puts point i at 6 + 2 + 6 + 16 + 2 + i*16 = 32 + i*16.
    const std::size_t base = 6 + 2 + 6 + 16 + 2;
    REQUIRE(base == 32);
    for (std::size_t i = 0; i < points.size(); ++i) {
        const std::size_t at = base + i * kRdsPointBytes;
        CHECK(fixture_f32(bytes, at + 0) == Catch::Approx(points[i].x));
        CHECK(fixture_f32(bytes, at + 4) == Catch::Approx(points[i].y));
        CHECK(fixture_f32(bytes, at + 8) == Catch::Approx(points[i].z));
        CHECK(fixture_f32(bytes, at + 12) == Catch::Approx(points[i].scale));
    }
}

TEST_CASE("RDS: ROA2 branches are 12-byte records with raw key bytes") {
    std::array<RdsBranch, 2> branches{};
    branches[0].key = {0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x01u, 0x02u};
    branches[0].link_index = 7u;
    branches[0].lane = 2u;
    branches[0].point_index = 5u;
    branches[0].flags = 0x80u;
    branches[1].key = {0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u};
    branches[1].link_index = 0u;
    branches[1].lane = 1u;
    branches[1].point_index = 3u;
    branches[1].flags = 0u;

    const std::array<RdsPoint, 1> points = {make_point(0.0f, 0.0f, 0.0f, 0.5f)};
    RdsBuilder builder;
    builder.header("ROA2", 1);
    builder.spline("Branch", 8u, 0u, 0xFFFFFFFFu, 0u, points, true, branches);
    builder.junction_count(0);
    const Bytes &bytes = builder.bytes;

    auto parsed = jc_parse_rds_file(bytes);
    REQUIRE(parsed);
    REQUIRE(parsed.value().splines.size() == 1);
    const RdsSpline &spline = parsed.value().splines[0];
    REQUIRE(spline.branches.size() == 2);
    CHECK(spline.branches[0].key == branches[0].key);
    CHECK(spline.branches[0].link_index == 7u);
    CHECK(spline.branches[0].lane == 2u);
    CHECK(spline.branches[0].point_index == 5u);
    CHECK(spline.branches[0].flags == 0x80u);
    CHECK(spline.branches[1].key == branches[1].key);

    // Raw layout probe: name_len(2) + name(6) + 16 + point_count(2) +
    // 1*16 points + branch_count(2) puts branch i at 6 + 2 + 6 + 16 + 2 +
    // 16 + 2 + i*12 = 50 + i*12. Key bytes at +0..7, link_index +8,
    // lane +9, point_index +10, flags +11.
    const std::size_t base = 6 + 2 + 6 + 16 + 2 + kRdsPointBytes + 2;
    REQUIRE(base == 50);
    for (std::size_t i = 0; i < branches.size(); ++i) {
        const std::size_t at = base + i * kRdsBranchBytes;
        for (std::size_t k = 0; k < 8; ++k) {
            CHECK(bytes[at + k] == branches[i].key[k]);
        }
        CHECK(bytes[at + 8] == branches[i].link_index);
        CHECK(bytes[at + 9] == branches[i].lane);
        CHECK(bytes[at + 10] == branches[i].point_index);
        CHECK(bytes[at + 11] == branches[i].flags);
    }
}

// --- Footer link resolution ------------------------------------------------------

TEST_CASE("RDS: footer link resolution distinguishes valid from dangling links") {
    const Bytes bytes = make_two_spline_road();
    auto parsed = jc_parse_rds_file(bytes);
    REQUIRE(parsed);
    const RdsFile &file = parsed.value();

    // Direct lookup: in-range pairs find their control point.
    const RdsPoint *point = jc_rds_find_point(file, 0u, 0u);
    REQUIRE(point != nullptr);
    CHECK(point->x == Catch::Approx(1.0f));
    CHECK(point->scale == Catch::Approx(0.5f));
    point = jc_rds_find_point(file, 1u, 1u);
    REQUIRE(point != nullptr);
    CHECK(point->x == Catch::Approx(10.0f));

    // Dangling pairs return nullptr and are never clamped: spline index 9
    // is out of range, point index 7 is out of range for spline 0 (the
    // shipped set carries exactly one such link, 5,285/5,286 resolve).
    CHECK(jc_rds_find_point(file, 9u, 0u) == nullptr);
    CHECK(jc_rds_find_point(file, 0u, 7u) == nullptr);
    CHECK(jc_rds_find_point(file, 2u, 0u) == nullptr);

    // Full resolution report: 4 links, 2 resolve, 2 dangle.
    const std::vector<RdsResolvedLink> resolved = jc_resolve_rds_links(file);
    REQUIRE(resolved.size() == 4);
    CHECK(resolved[0].junction_index == 0u);
    CHECK(resolved[0].link_index == 0u);
    CHECK(resolved[0].resolves);
    CHECK(resolved[0].distance_metres.has_value());
    CHECK(*resolved[0].distance_metres == Catch::Approx(0.0f));
    CHECK(resolved[1].junction_index == 1u);
    CHECK(resolved[1].link_index == 0u);
    CHECK(resolved[1].resolves);
    CHECK(resolved[1].spline_index == 1u);
    CHECK(resolved[1].point_index == 1u);
    // (100,100,100) to (10,10,10): 90*sqrt(3) metres.
    CHECK(*resolved[1].distance_metres == Catch::Approx(90.0f * std::sqrt(3.0f)).margin(1e-3f));
    CHECK_FALSE(resolved[2].resolves);
    CHECK_FALSE(resolved[2].distance_metres.has_value());
    CHECK(resolved[2].spline_index == 9u);
    CHECK_FALSE(resolved[3].resolves);
    CHECK(resolved[3].point_index == 7u);

    // Aggregate statistics mirror the docs section 2.9 census shape.
    const RdsLinkStats stats = jc_rds_link_stats(file);
    CHECK(stats.total_links == 4);
    CHECK(stats.resolved_links == 2);
    CHECK(stats.dangling_links == 2);
    CHECK(stats.within_one_metre == 1); // only the 0 m link
}

TEST_CASE("RDS: within-1-metre link statistic is inclusive of 1 m") {
    // Junction at the origin; control points at 0.5 m, exactly 1.0 m and
    // 1.5 m. Docs section 2.9 counts links "within 1 m" of their control
    // point; the boundary is inclusive, the 3D metric is Euclidean.
    const std::array<RdsPoint, 3> points = {make_point(0.5f, 0.0f, 0.0f, 0.5f),
                                            make_point(1.0f, 0.0f, 0.0f, 0.5f),
                                            make_point(1.5f, 0.0f, 0.0f, 0.5f)};
    const std::array<PointPair, 3> links = {PointPair{0u, 0u}, PointPair{0u, 1u},
                                            PointPair{0u, 2u}};
    RdsBuilder builder;
    builder.header("ROAD", 1);
    builder.spline("Boundary", 4u, 0u, 0xFFFFFFFFu, 0u, points, false);
    builder.junction_count(1);
    builder.junction(0.0f, 0.0f, 0.0f, links);

    auto parsed = jc_parse_rds_file(builder.bytes);
    REQUIRE(parsed);
    const RdsLinkStats stats = jc_rds_link_stats(parsed.value());
    CHECK(stats.total_links == 3);
    CHECK(stats.resolved_links == 3);
    CHECK(stats.dangling_links == 0);
    CHECK(stats.within_one_metre == 2); // 0.5 m and exactly 1.0 m, not 1.5 m
}

// --- Trailing padding and count caps ----------------------------------------------

TEST_CASE("RDS: trailing zero padding 0-5 bytes accepted, longer or non-zero rejected") {
    for (std::size_t padding = 0; padding <= kRdsMaxTrailingPadding; ++padding) {
        CAPTURE(padding);
        RdsBuilder builder;
        builder.header("ROAD", 0);
        builder.junction_count(0);
        builder.zeros(padding);
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE(parsed);
        CHECK(parsed.value().trailing_padding == padding);
    }

    // Six trailing zeros exceed the shipped 0..5 padding range.
    {
        Bytes bytes = make_empty_road();
        bytes.insert(bytes.end(), kRdsMaxTrailingPadding + 1, 0);
        auto parsed = jc_parse_rds_file(bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("trailing") != std::string::npos);
    }

    // A non-zero trailing byte is never accepted, even within 5 bytes.
    {
        Bytes bytes = make_empty_road();
        bytes.push_back(0x01);
        auto parsed = jc_parse_rds_file(bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("RDS: implausible junction and link counts rejected") {
    // junction_count above the cap.
    {
        RdsBuilder builder;
        builder.header("ROAD", 0);
        builder.junction_count(static_cast<std::uint16_t>(kRdsMaxJunctionCount + 1));
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("junction count") != std::string::npos);
    }

    // link_count above the cap (u32 word, so the cap must catch it).
    {
        RdsBuilder builder;
        builder.header("ROAD", 0);
        builder.junction_count(1);
        append_f32(builder.bytes, 0.0f);
        append_f32(builder.bytes, 0.0f);
        append_f32(builder.bytes, 0.0f);
        append_u32(builder.bytes, 0xFFFFFFFFu);
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("link count") != std::string::npos);
    }

    // name_len above the cap (filler bytes keep the declared-count
    // pre-check satisfied so the name-length cap is what rejects).
    {
        RdsBuilder builder;
        builder.header("ROAD", 1);
        append_u16(builder.bytes, static_cast<std::uint16_t>(kRdsMaxNameLength + 1));
        builder.zeros(64);
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("name length") != std::string::npos);
    }

    // point_count claims more points than the payload holds.
    {
        const std::array<RdsPoint, 1> points = {make_point(0.0f, 0.0f, 0.0f, 0.5f)};
        RdsBuilder builder;
        builder.header("ROAD", 1);
        append_u16(builder.bytes, 4); // name_len 4
        append_text(builder.bytes, "Name");
        append_u32(builder.bytes, 4u);          // width
        append_u32(builder.bytes, 0u);          // flags
        append_u32(builder.bytes, 0xFFFFFFFFu); // texture
        append_u32(builder.bytes, 0u);          // kind
        append_u16(builder.bytes, 100);         // point_count: 100 points
        for (const RdsPoint &point : points) {
            append_f32(builder.bytes, point.x);
            append_f32(builder.bytes, point.y);
            append_f32(builder.bytes, point.z);
            append_f32(builder.bytes, point.scale);
        }
        auto parsed = jc_parse_rds_file(builder.bytes);
        REQUIRE_FALSE(parsed);
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("control points") != std::string::npos);
    }
}

// --- Optional corpus gate (opt-in via JC_GAME_ROOT) --------------------------------

namespace {

// True when the SARC entry base name ends in ".rds" (case-insensitive), the
// filter behind the docs section 2.9 census of 599 shipped payloads.
bool is_rds_entry_name(std::string_view name) {
    std::string lower(name);
    for (char &character : lower) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    const std::size_t slash = lower.find_last_of("/\\");
    if (slash != std::string::npos) {
        lower = lower.substr(slash + 1);
    }
    return lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".rds") == 0;
}

std::string lower_base_name(std::string_view name) {
    std::string lower(name);
    for (char &character : lower) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    const std::size_t slash = lower.find_last_of("/\\");
    if (slash != std::string::npos) {
        lower = lower.substr(slash + 1);
    }
    return lower;
}

} // namespace

TEST_CASE("corpus: road gate parses every shipped .rds when JC_GAME_ROOT is set", "[rds][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Reference targets: docs/decoding-reference.md sections 2.9 and 10.
    constexpr std::uint64_t kReferencePayloads = 599;
    constexpr std::uint64_t kReferenceRoad = 563;
    constexpr std::uint64_t kReferenceRoad2 = 36;
    constexpr std::uint64_t kReferenceSplines = 3273;
    constexpr std::uint64_t kReferencePoints = 46012;
    constexpr std::uint64_t kReferenceBranches = 13592;
    constexpr std::uint64_t kReferenceJunctions = 2511;
    constexpr std::uint64_t kReferenceLinks = 5286;
    constexpr std::uint64_t kReferenceResolved = 5285;
    constexpr std::uint64_t kReferenceWithinOneMetre = 5113;

    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // Enumerate every SARC entry named *.rds. The payload of each container
    // is read once (read_sarc) and only the containers holding a .rds entry
    // are read in full, so the gate stays bounded.
    std::vector<std::string> failures;
    std::set<std::string> distinct_names;
    std::uint64_t entries = 0;
    std::uint64_t parsed_count = 0;
    std::uint64_t road_count = 0;
    std::uint64_t road2_count = 0;
    std::uint64_t splines = 0;
    std::uint64_t points = 0;
    std::uint64_t branches = 0;
    std::uint64_t junctions = 0;
    std::uint64_t links = 0;
    std::uint64_t resolved_links = 0;
    std::uint64_t dangling_links = 0;
    std::uint64_t within_one_metre = 0;
    std::uint64_t padding_total = 0;
    std::size_t max_padding = 0;

    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value()) {
            continue;
        }
        auto table = reader.value().list_sarc(record);
        REQUIRE(table); // zero structural failures across the corpus
        std::vector<std::size_t> rds_positions;
        for (std::size_t position = 0; position < table.value().size(); ++position) {
            if (is_rds_entry_name(table.value()[position].name)) {
                rds_positions.push_back(position);
            }
        }
        if (rds_positions.empty()) {
            continue;
        }
        auto sarc = reader.value().read_sarc(record);
        if (!sarc) {
            failures.push_back("record " + std::to_string(record.id) + ": " +
                               sarc.error().format());
            continue;
        }
        for (const std::size_t position : rds_positions) {
            const SarcEntry &entry = table.value()[position];
            ++entries;
            distinct_names.insert(lower_base_name(entry.name));
            auto parsed = jc_parse_rds_file(sarc.value().entry_data(entry.index), entry.name);
            if (!parsed) {
                if (failures.size() < 8) {
                    failures.push_back(entry.name + ": " + parsed.error().format());
                }
                continue;
            }
            ++parsed_count;
            const RdsFile &file = parsed.value();
            if (file.is_roa2()) {
                ++road2_count;
            } else {
                ++road_count;
            }
            splines += file.splines.size();
            points += file.point_count();
            branches += file.branch_count();
            junctions += file.junctions.size();
            const RdsLinkStats stats = jc_rds_link_stats(file);
            links += stats.total_links;
            resolved_links += stats.resolved_links;
            dangling_links += stats.dangling_links;
            within_one_metre += stats.within_one_metre;
            padding_total += file.trailing_padding;
            max_padding = std::max(max_padding, file.trailing_padding);
            if (stats.dangling_links > 0) {
                INFO(entry.name << " carries " << stats.dangling_links << " dangling link(s)");
            }
        }
    }

    INFO("entries=" << entries << " parsed=" << parsed_count << " road=" << road_count
                    << " roa2=" << road2_count << " distinct_names=" << distinct_names.size());
    INFO("splines=" << splines << " points=" << points << " branches=" << branches
                    << " junctions=" << junctions << " links=" << links
                    << " resolved=" << resolved_links << " within_1m=" << within_one_metre);
    INFO("trailing padding: total=" << padding_total << " max=" << max_padding);

    // Zero structural failures and the exact docs section 2.9 census.
    REQUIRE(failures.empty());
    REQUIRE(entries == kReferencePayloads);
    REQUIRE(parsed_count == kReferencePayloads);
    REQUIRE(road_count == kReferenceRoad);
    REQUIRE(road2_count == kReferenceRoad2);
    REQUIRE(splines == kReferenceSplines);
    REQUIRE(points == kReferencePoints);
    REQUIRE(branches == kReferenceBranches);
    REQUIRE(junctions == kReferenceJunctions);
    REQUIRE(links == kReferenceLinks);
    REQUIRE(resolved_links == kReferenceResolved);
    REQUIRE(dangling_links == kReferenceLinks - kReferenceResolved);
    REQUIRE(within_one_metre == kReferenceWithinOneMetre);

    // A1M1 mission graph probe (docs section 2.9: A1M1 is 18 splines /
    // 1,047 points / 32 junctions / 36 links, all links resolving).
    const std::vector<SarcMatch> a1m1_matches = reader.value().find_entries("a1m1_mission.rds");
    REQUIRE_FALSE(a1m1_matches.empty());
    auto a1m1_payload =
        reader.value().read_entry(a1m1_matches.front().record, a1m1_matches.front().name);
    REQUIRE(a1m1_payload);
    auto a1m1 = jc_parse_rds_file(a1m1_payload.value(), a1m1_matches.front().name);
    REQUIRE(a1m1);
    CHECK(a1m1.value().is_roa2());
    CHECK(a1m1.value().splines.size() == 18);
    CHECK(a1m1.value().point_count() == 1047);
    CHECK(a1m1.value().junctions.size() == 32);
    CHECK(a1m1.value().link_count() == 36);
    CHECK(jc_rds_link_stats(a1m1.value()).dangling_links == 0);
    bool sheldons_road = false;
    bool jet_patrol = false;
    for (const RdsSpline &spline : a1m1.value().splines) {
        if (spline.name == "Sheldons_Road") {
            sheldons_road = true;
        }
        if (spline.name == "JetPatrol1") {
            jet_patrol = true;
        }
    }
    CHECK(sheldons_road);
    CHECK(jet_patrol);
}
