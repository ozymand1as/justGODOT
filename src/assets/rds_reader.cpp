#include "assets/rds_reader.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// Explicit little-endian assembly: the host byte order is never assumed
// (docs section 2.9: every `.rds` integer is a little-endian record).
std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

float read_f32_le(const std::uint8_t *p) noexcept {
    const std::uint32_t bits = read_u32_le(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool has_magic(std::span<const std::uint8_t> bytes, std::string_view magic) noexcept {
    return bytes.size() >= magic.size() &&
           std::memcmp(bytes.data(), magic.data(), magic.size()) == 0;
}

JCError rds_error(JCErrorCode code, std::string_view source, std::string_view default_source,
                  JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string(default_source) : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Byte cursor over the payload. Every read is preceded by fits() at the call
// site, so the cursor never runs past the end and no allocation happens
// before the bounds check (docs section 2.9 caps policy).
struct RdsCursor {
    std::span<const std::uint8_t> bytes;
    JCOffset offset = 0;

    // True when `count` bytes are available at the cursor.
    [[nodiscard]] bool fits(std::size_t count) const noexcept {
        return offset <= bytes.size() && count <= bytes.size() - offset;
    }
    // Bytes remaining from the cursor to the end of the payload.
    [[nodiscard]] std::uint64_t remaining() const noexcept {
        return offset <= bytes.size() ? bytes.size() - offset : 0;
    }

    [[nodiscard]] std::uint16_t read_u16() noexcept {
        const std::uint16_t value =
            static_cast<std::uint16_t>(bytes[offset]) |
            static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1]) << 8);
        offset += 2;
        return value;
    }
    [[nodiscard]] std::uint32_t read_u32() noexcept {
        const std::uint32_t value = read_u32_le(bytes.data() + offset);
        offset += 4;
        return value;
    }
    [[nodiscard]] float read_f32() noexcept {
        const float value = read_f32_le(bytes.data() + offset);
        offset += 4;
        return value;
    }
};

} // namespace

std::string_view jc_rds_magic_name(RdsMagic magic) noexcept {
    switch (magic) {
    case RdsMagic::road:
        return "ROAD";
    case RdsMagic::road2:
        return "ROA2";
    }
    return "ROAD"; // unreachable for the two enumerators
}

std::size_t RdsFile::point_count() const noexcept {
    std::size_t total = 0;
    for (const RdsSpline &spline : splines) {
        total += spline.points.size();
    }
    return total;
}

std::size_t RdsFile::branch_count() const noexcept {
    std::size_t total = 0;
    for (const RdsSpline &spline : splines) {
        total += spline.branches.size();
    }
    return total;
}

std::size_t RdsFile::link_count() const noexcept {
    std::size_t total = 0;
    for (const RdsJunction &junction : junctions) {
        total += junction.links.size();
    }
    return total;
}

JCResult<RdsFile> jc_parse_rds_file(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kRdsMinFileBytes) {
        return JCResult<RdsFile>::err(
            rds_error(JCErrorCode::malformed, source, "RDS", 0, "short RDS header (need 6 bytes)"));
    }

    RdsFile file;
    if (has_magic(bytes, "ROAD")) {
        file.magic = RdsMagic::road;
    } else if (has_magic(bytes, "ROA2")) {
        file.magic = RdsMagic::road2;
    } else {
        return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS", 0,
                                                "bad magic (expected \"ROAD\" or \"ROA2\")"));
    }

    RdsCursor cursor{bytes, 4};
    file.declared_splines = cursor.read_u16();
    if (file.declared_splines > kRdsMaxSplineCount) {
        return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS", 4,
                                                "implausible declared spline count " +
                                                    std::to_string(file.declared_splines)));
    }

    // declared_splines vs actual policy (docs section 2.9, header comment):
    // the grammar is count-driven, so exactly declared_splines splines are
    // read. declared > actual cannot fit the minimum record size and is
    // rejected here with a structured error; actual > declared leaves spline
    // bytes after the footer, which the trailing-padding check rejects.
    const std::uint64_t min_spline_bytes =
        file.is_roa2() ? kRdsSplineMinBytesRoA2 : kRdsSplineMinBytes;
    if (static_cast<std::uint64_t>(file.declared_splines) * min_spline_bytes > cursor.remaining()) {
        return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS", 4,
                                                "declared spline count exceeds payload"));
    }

    file.splines.reserve(file.declared_splines);
    for (std::uint16_t s = 0; s < file.declared_splines; ++s) {
        const JCOffset spline_at = cursor.offset;
        if (!cursor.fits(2)) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    spline_at, "truncated spline name length"));
        }
        const std::uint16_t name_len = cursor.read_u16();
        if (name_len > kRdsMaxNameLength) {
            return JCResult<RdsFile>::err(
                rds_error(JCErrorCode::malformed, source, "RDS", spline_at,
                          "implausible spline name length " + std::to_string(name_len)));
        }
        if (!cursor.fits(name_len)) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    cursor.offset, "truncated spline name"));
        }
        RdsSpline spline;
        spline.name.assign(reinterpret_cast<const char *>(bytes.data() + cursor.offset), name_len);
        cursor.offset += name_len;

        if (!cursor.fits(16)) {
            return JCResult<RdsFile>::err(
                rds_error(JCErrorCode::malformed, source, "RDS", cursor.offset,
                          "truncated spline header (width/flags/texture/kind)"));
        }
        spline.width = cursor.read_u32();
        spline.flags = cursor.read_u32();
        spline.texture = cursor.read_u32();
        spline.kind = cursor.read_u32();

        if (!cursor.fits(2)) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    cursor.offset,
                                                    "truncated control-point count"));
        }
        const std::uint16_t point_count = cursor.read_u16();
        // Bound the reservation by the remaining bytes before filling.
        if (static_cast<std::uint64_t>(point_count) * kRdsPointBytes > cursor.remaining()) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    cursor.offset, "truncated control points"));
        }
        spline.points.reserve(point_count);
        for (std::uint16_t p = 0; p < point_count; ++p) {
            RdsPoint point;
            point.x = cursor.read_f32();
            point.y = cursor.read_f32();
            point.z = cursor.read_f32();
            // Raw authored float; unknown semantics, preserved verbatim.
            point.scale = cursor.read_f32();
            spline.points.push_back(point);
        }

        if (file.is_roa2()) {
            if (!cursor.fits(2)) {
                return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                        cursor.offset, "truncated branch count"));
            }
            const std::uint16_t branch_count = cursor.read_u16();
            if (static_cast<std::uint64_t>(branch_count) * kRdsBranchBytes > cursor.remaining()) {
                return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                        cursor.offset, "truncated branch records"));
            }
            spline.branches.reserve(branch_count);
            for (std::uint16_t b = 0; b < branch_count; ++b) {
                RdsBranch branch;
                // Eight opaque authored bytes; unknown semantics, copied
                // verbatim (docs section 2.9).
                std::memcpy(branch.key.data(), bytes.data() + cursor.offset, branch.key.size());
                cursor.offset += branch.key.size();
                branch.link_index = bytes[cursor.offset++];
                branch.lane = bytes[cursor.offset++];
                branch.point_index = bytes[cursor.offset++];
                branch.flags = bytes[cursor.offset++];
                spline.branches.push_back(branch);
            }
        }

        file.splines.push_back(std::move(spline));
    }

    // Footer: junction count and junction records (docs section 2.9).
    if (!cursor.fits(2)) {
        return JCResult<RdsFile>::err(
            rds_error(JCErrorCode::malformed, source, "RDS", cursor.offset,
                      "missing junction footer (truncated junction count)"));
    }
    const JCOffset footer_at = cursor.offset;
    const std::uint16_t junction_count = cursor.read_u16();
    if (junction_count > kRdsMaxJunctionCount) {
        return JCResult<RdsFile>::err(
            rds_error(JCErrorCode::malformed, source, "RDS", footer_at,
                      "implausible junction count " + std::to_string(junction_count)));
    }
    file.junctions.reserve(junction_count);
    for (std::uint16_t j = 0; j < junction_count; ++j) {
        const JCOffset junction_at = cursor.offset;
        if (!cursor.fits(kRdsJunctionBaseBytes)) {
            return JCResult<RdsFile>::err(
                rds_error(JCErrorCode::malformed, source, "RDS", junction_at,
                          "truncated junction record (position + link count)"));
        }
        RdsJunction junction;
        junction.x = cursor.read_f32();
        junction.y = cursor.read_f32();
        junction.z = cursor.read_f32();
        const std::uint32_t link_count = cursor.read_u32();
        if (link_count > kRdsMaxLinkCount) {
            return JCResult<RdsFile>::err(
                rds_error(JCErrorCode::malformed, source, "RDS", cursor.offset - 4,
                          "implausible junction link count " + std::to_string(link_count)));
        }
        // Bound the reservation by the remaining bytes before filling.
        if (static_cast<std::uint64_t>(link_count) * kRdsLinkBytes > cursor.remaining()) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    cursor.offset, "truncated junction links"));
        }
        junction.links.reserve(link_count);
        for (std::uint32_t l = 0; l < link_count; ++l) {
            RdsJunctionLink link;
            link.spline_index = cursor.read_u32();
            link.point_index = cursor.read_u32();
            // Authored pairs are preserved verbatim, including dangling ones
            // (the shipped set carries one; docs section 2.9).
            junction.links.push_back(link);
        }
        file.junctions.push_back(std::move(junction));
    }

    // Trailing bytes: the shipped set carries 0..5 zero padding (docs section
    // 2.9). Anything else — extra spline bytes from an under-declared count,
    // or a later revision's block — is a structured error rather than silent
    // tolerance.
    const std::size_t trailing = bytes.size() - cursor.offset;
    if (trailing > kRdsMaxTrailingPadding) {
        return JCResult<RdsFile>::err(
            rds_error(JCErrorCode::malformed, source, "RDS", cursor.offset,
                      "trailing bytes beyond zero padding (" + std::to_string(trailing) + " > " +
                          std::to_string(kRdsMaxTrailingPadding) + ")"));
    }
    for (std::size_t i = 0; i < trailing; ++i) {
        if (bytes[cursor.offset + i] != 0) {
            return JCResult<RdsFile>::err(rds_error(JCErrorCode::malformed, source, "RDS",
                                                    cursor.offset + i,
                                                    "trailing non-zero byte after the footer"));
        }
    }
    file.trailing_padding = trailing;

    return JCResult<RdsFile>::ok(std::move(file));
}

const RdsPoint *jc_rds_find_point(const RdsFile &file, std::uint32_t spline_index,
                                  std::uint32_t point_index) noexcept {
    if (spline_index >= file.splines.size()) {
        return nullptr;
    }
    const RdsSpline &spline = file.splines[spline_index];
    if (point_index >= spline.points.size()) {
        return nullptr;
    }
    return &spline.points[point_index];
}

std::vector<RdsResolvedLink> jc_resolve_rds_links(const RdsFile &file) {
    std::vector<RdsResolvedLink> resolved;
    resolved.reserve(file.link_count());
    for (std::size_t j = 0; j < file.junctions.size(); ++j) {
        const RdsJunction &junction = file.junctions[j];
        for (std::size_t l = 0; l < junction.links.size(); ++l) {
            const RdsJunctionLink &link = junction.links[l];
            RdsResolvedLink result;
            result.junction_index = static_cast<std::uint32_t>(j);
            result.link_index = static_cast<std::uint32_t>(l);
            result.spline_index = link.spline_index;
            result.point_index = link.point_index;
            if (const RdsPoint *point =
                    jc_rds_find_point(file, link.spline_index, link.point_index)) {
                result.resolves = true;
                // 3D Euclidean distance, junction position to control point;
                // docs section 2.9 counts links "within 1 m" with this
                // metric (inclusive of 1 m).
                const float dx = junction.x - point->x;
                const float dy = junction.y - point->y;
                const float dz = junction.z - point->z;
                result.distance_metres = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            resolved.push_back(std::move(result));
        }
    }
    return resolved;
}

RdsLinkStats jc_rds_link_stats(const RdsFile &file) {
    RdsLinkStats stats;
    for (const RdsResolvedLink &link : jc_resolve_rds_links(file)) {
        ++stats.total_links;
        if (!link.resolves) {
            ++stats.dangling_links;
            continue;
        }
        ++stats.resolved_links;
        if (link.distance_metres.has_value() && *link.distance_metres <= 1.0f) {
            ++stats.within_one_metre;
        }
    }
    return stats;
}

} // namespace just_godot
