// M8 physics stage 2: PFX rigid-body + basic-shape interpretation and the
// Jolt mapping. See src/physics/pfx_shape_mapping.hpp for the member-offset
// provenance, the deferred scope and the labelled conventions (motion-byte
// mapping, transform conversion, inertia fallback).
//
// Pure C++20: no Jolt headers, no Godot, no archive, no file I/O. The world
// populator only calls the pure JCPhysicsWorld API. Every multi-byte word is
// assembled little-endian from bytes; the host byte order is never assumed.
// No hidden globals: every helper is file-local or a declared function.

#include "physics/pfx_shape_mapping.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>
#include <utility>

namespace just_godot {
namespace {

// --- Little-endian byte readers (the host byte order is never assumed) -------

std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint8_t read_u8(const std::uint8_t *p) noexcept {
    return *p;
}

float read_f32_le(const std::uint8_t *p) noexcept {
    std::uint32_t bits = read_u32_le(p);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool finite(std::array<float, 3> v) noexcept {
    for (float f : v) {
        if (!std::isfinite(f))
            return false;
    }
    return true;
}

bool finite(std::array<float, 4> v) noexcept {
    for (float f : v) {
        if (!std::isfinite(f))
            return false;
    }
    return true;
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// --- Bounds-checked payload member readers -----------------------------------
//
// Every documented member read goes through one of these helpers so no offset
// is ever touched without a span check first (stage 2 contract). The offset
// reported on failure is the member's byte position within the payload.

JCResult<float> read_f32(std::span<const std::uint8_t> payload, std::size_t offset,
                         std::string_view member, std::string_view source) {
    if (offset + sizeof(float) > payload.size())
        return JCResult<float>::err(
            make_error(JCErrorCode::out_of_range, source, offset,
                       std::string(member) + " at 0x" + std::to_string(offset) + " runs past the " +
                           std::to_string(payload.size()) + "-byte payload"));
    return JCResult<float>::ok(read_f32_le(payload.data() + offset));
}

JCResult<std::array<float, 3>> read_vec3(std::span<const std::uint8_t> payload, std::size_t offset,
                                         std::string_view member, std::string_view source) {
    // The x/y/z lanes are required finite; the vector4 w lane is Havok
    // padding for position/velocity/COM members and is never read (docs
    // section 7.2/7.3).
    std::array<float, 3> out{};
    for (std::size_t i = 0; i < 3; ++i) {
        JCResult<float> lane = read_f32(payload, offset + i * sizeof(float), member, source);
        if (!lane)
            return JCResult<std::array<float, 3>>::err(std::move(lane.error()));
        out[i] = lane.value();
        if (!std::isfinite(out[i]))
            return JCResult<std::array<float, 3>>::err(
                make_error(JCErrorCode::invalid_argument, source, offset + i * sizeof(float),
                           std::string(member) + " lane " + std::to_string(i) + " is non-finite"));
    }
    return JCResult<std::array<float, 3>>::ok(out);
}

JCResult<std::array<float, 4>> read_vec4(std::span<const std::uint8_t> payload, std::size_t offset,
                                         std::string_view member, std::string_view source) {
    // All four lanes are required (the rotation quaternion uses every lane).
    std::array<float, 4> out{};
    for (std::size_t i = 0; i < 4; ++i) {
        JCResult<float> lane = read_f32(payload, offset + i * sizeof(float), member, source);
        if (!lane)
            return JCResult<std::array<float, 4>>::err(std::move(lane.error()));
        out[i] = lane.value();
        if (!std::isfinite(out[i]))
            return JCResult<std::array<float, 4>>::err(
                make_error(JCErrorCode::invalid_argument, source, offset + i * sizeof(float),
                           std::string(member) + " lane " + std::to_string(i) + " is non-finite"));
    }
    return JCResult<std::array<float, 4>>::ok(out);
}

JCResult<std::uint32_t> read_u32(std::span<const std::uint8_t> payload, std::size_t offset,
                                 std::string_view member, std::string_view source) {
    if (offset + sizeof(std::uint32_t) > payload.size())
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::out_of_range, source, offset,
                       std::string(member) + " at 0x" + std::to_string(offset) + " runs past the " +
                           std::to_string(payload.size()) + "-byte payload"));
    return JCResult<std::uint32_t>::ok(read_u32_le(payload.data() + offset));
}

// Reads one serialized [stale host pointer, count, capacity] array header
// (docs section 7.1). The stale pointer and the capacity are preserved but
// never interpreted (the same policy as jc_pfx_array_view); the count is
// bounds-checked against the inline region that starts at `inline_start` and
// is walked in member order, which jc_pfx_array_view cannot express for the
// multi-member shape classes below.
struct PfxInlineArray {
    std::uint32_t count = 0;
    std::span<const std::uint8_t> elements; // validated: count * element_bytes bytes
};

JCResult<PfxInlineArray> read_inline_array(std::span<const std::uint8_t> payload,
                                           std::size_t header_offset, std::size_t element_bytes,
                                           std::size_t inline_start, std::string_view member,
                                           std::string_view source) {
    if (header_offset + 12 > payload.size())
        return JCResult<PfxInlineArray>::err(
            make_error(JCErrorCode::out_of_range, source, header_offset,
                       std::string(member) + " array header at 0x" + std::to_string(header_offset) +
                           " runs past the " + std::to_string(payload.size()) + "-byte payload"));
    const std::uint32_t count = read_u32_le(payload.data() + header_offset + 4);
    if (inline_start > payload.size())
        return JCResult<PfxInlineArray>::err(
            make_error(JCErrorCode::out_of_range, source, inline_start,
                       std::string(member) + " inline region starts past the payload"));
    const std::uint64_t needed = static_cast<std::uint64_t>(count) * element_bytes;
    if (needed > payload.size() - inline_start)
        return JCResult<PfxInlineArray>::err(
            make_error(JCErrorCode::out_of_range, source, header_offset + 4,
                       std::string(member) + " count " + std::to_string(count) + " x " +
                           std::to_string(element_bytes) + " bytes exceeds the " +
                           std::to_string(payload.size() - inline_start) + " inline bytes"));
    PfxInlineArray array;
    array.count = count;
    array.elements = payload.subspan(inline_start, static_cast<std::size_t>(needed));
    return JCResult<PfxInlineArray>::ok(array);
}

// Walks one inline array member and advances `cursor` past its elements.
JCResult<PfxInlineArray> take_inline_array(std::span<const std::uint8_t> payload,
                                           std::size_t header_offset, std::size_t element_bytes,
                                           std::size_t &cursor, std::string_view member,
                                           std::string_view source) {
    JCResult<PfxInlineArray> array =
        read_inline_array(payload, header_offset, element_bytes, cursor, member, source);
    if (!array)
        return JCResult<PfxInlineArray>::err(std::move(array.error()));
    cursor += array.value().elements.size();
    return array;
}

// --- Quaternion helpers (x, y, z, w) ------------------------------------------

// Hamilton product: the rotation of `b` followed by `a` (applying q to a
// vector is the standard q v q* convention Jolt uses).
std::array<float, 4> quat_mul(const std::array<float, 4> &a,
                              const std::array<float, 4> &b) noexcept {
    std::array<float, 4> out{};
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    return out;
}

std::array<float, 4> quat_normalize(const std::array<float, 4> &q) noexcept {
    const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (!(length > 0.0f) || !std::isfinite(length))
        return {0.0f, 0.0f, 0.0f, 1.0f}; // unreachable for validated inputs
    return {q[0] / length, q[1] / length, q[2] / length, q[3] / length};
}

// Rotation quaternion from a 3x3 rotation matrix R (R[row][col], the
// column-vector convention Jolt uses). Replicates Jolt's Mat44::
// GetQuaternion branch structure exactly: Jolt stores columns and reads
// mCol[j].mF32[i], which is R[i][j] — so every Jolt mCol[a][b] below is
// element(b, a). The trace and every branch compare is deterministic.
std::array<float, 4> quat_from_rows(const float R[3][3]) noexcept {
    auto element = [&](int row, int col) {
        return R[row][col];
    };
    const float tr = element(0, 0) + element(1, 1) + element(2, 2);
    if (tr >= 0.0f) {
        const float s = std::sqrt(tr + 1.0f);
        const float is = 0.5f / s;
        return {
            (element(2, 1) - element(1, 2)) * is, // mCol[1][2] - mCol[2][1]
            (element(0, 2) - element(2, 0)) * is, // mCol[2][0] - mCol[0][2]
            (element(1, 0) - element(0, 1)) * is, // mCol[0][1] - mCol[1][0]
            0.5f * s,
        };
    }
    int i = 0;
    if (element(1, 1) > element(0, 0))
        i = 1;
    if (element(2, 2) > element(i, i))
        i = 2;
    if (i == 0) {
        const float s = std::sqrt(element(0, 0) - (element(1, 1) + element(2, 2)) + 1.0f);
        const float is = 0.5f / s;
        return {
            0.5f * s, (element(0, 1) + element(1, 0)) * is, // mCol[1][0] + mCol[0][1]
            (element(0, 2) + element(2, 0)) * is,           // mCol[2][0] + mCol[0][2]
            (element(2, 1) - element(1, 2)) * is,           // mCol[1][2] - mCol[2][1]
        };
    }
    if (i == 1) {
        const float s = std::sqrt(element(1, 1) - (element(2, 2) + element(0, 0)) + 1.0f);
        const float is = 0.5f / s;
        return {
            (element(0, 1) + element(1, 0)) * is,           // mCol[1][0] + mCol[0][1]
            0.5f * s, (element(1, 2) + element(2, 1)) * is, // mCol[2][1] + mCol[1][2]
            (element(0, 2) - element(2, 0)) * is,           // mCol[2][0] - mCol[0][2]
        };
    }
    const float s = std::sqrt(element(2, 2) - (element(0, 0) + element(1, 1)) + 1.0f);
    const float is = 0.5f / s;
    return {
        (element(2, 0) + element(0, 2)) * is,           // mCol[0][2] + mCol[2][0]
        (element(1, 2) + element(2, 1)) * is,           // mCol[2][1] + mCol[1][2]
        0.5f * s, (element(1, 0) - element(0, 1)) * is, // mCol[0][1] - mCol[1][0]
    };
}

// hkTransformShape 4x4 -> (translation, rotation). Docs section 7.3: the
// matrix is labelled row-major but consumer math uses column-vector
// multiplication and translation m12..14 — the translation is the flat words
// 12..14 and the rotation takes the stored rows as the columns of the
// rotation matrix (the jcause-rework remaster convention). Scale/shear is
// dropped by that convention (labelled); the raw words are preserved by the
// caller in Child::source_matrix.
void transform_to_placement(const std::array<float, 16> &matrix, std::array<float, 3> &translation,
                            std::array<float, 4> &rotation) noexcept {
    translation = {matrix[kPfxTransformTranslationWord], matrix[kPfxTransformTranslationWord + 1],
                   matrix[kPfxTransformTranslationWord + 2]};
    // Rotation matrix element (row, col) = matrix[col * 4 + row] (stored
    // rows act as the columns of the rotation matrix).
    float rows[3][3];
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col)
            rows[row][col] = matrix[col * 4 + row];
    }
    rotation = quat_normalize(quat_from_rows(rows));
}

// --- MOPP bytecode walk (docs section 5.4) -------------------------------------
//
// Bounded, deterministic port of the jcause-rework remaster physics/mopp.cpp
// decode_mopp (decoded: the reader is validated against all 3,629 shipped
// moppcode objects, which decode into contiguous terminal sets). The payload
// is a 0x30-byte quantization/build header (offset vector4 @0x00, scale
// @0x0C, payload byte count @0x20, build type @0x24) followed by the
// big-endian bytecode at @0x30. The walk executes every branch of the small
// VM and collects the sorted unique terminal keys (shape leaf indexes).
// Malformed/oversized code is refused (ok = false with a reason), never
// partially interpreted. The command/state rails are the labelled native
// safety caps from the header constants (the decoded reader uses 1<<24 for
// both; shipped codes average a few hundred commands, far below these).

struct PfxMoppWalk {
    bool ok = false;
    std::string error;
    std::uint32_t commands = 0;
    std::vector<std::uint32_t> leaves; // sorted unique terminal keys
};

std::uint32_t read_be(std::span<const std::uint8_t> code, std::size_t at, std::size_t length) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < length; ++i)
        value = (value << 8) | code[at + i];
    return value;
}

bool mopp_read_be(std::span<const std::uint8_t> code, std::size_t at, std::size_t length,
                  std::uint32_t &value) noexcept {
    if (length > 4 || at > code.size() || length > code.size() - at)
        return false;
    value = read_be(code, at, length);
    return true;
}

struct PfxMoppFrame {
    std::uint32_t pc = 0;
    std::uint32_t terminal_offset = 0;
};

PfxMoppWalk decode_mopp_payload(std::span<const std::uint8_t> payload) {
    PfxMoppWalk walk;
    if (payload.size() < kPfxMoppCodeHeaderSize) {
        walk.error = "MOPP payload shorter than the 0x30-byte header";
        return walk;
    }
    // Header frame (the decoded validation: finite offset, positive finite
    // scale, self-sized payload).
    for (std::size_t i = 0; i < 3; ++i) {
        const float offset_lane = read_f32_le(payload.data() + i * sizeof(float));
        if (!std::isfinite(offset_lane)) {
            walk.error = "MOPP header offset is non-finite";
            return walk;
        }
    }
    const float scale = read_f32_le(payload.data() + kPfxMoppCodeScale);
    if (!std::isfinite(scale) || !(scale > 0.0f)) {
        walk.error = "MOPP header scale is non-positive or non-finite";
        return walk;
    }
    const std::uint32_t total_size = read_u32_le(payload.data() + kPfxMoppCodeTotalSize);
    if (total_size != payload.size() || total_size < kPfxMoppCodeHeaderSize) {
        walk.error = "MOPP header is not a finite, self-sized 0x30-byte frame";
        return walk;
    }
    const std::span<const std::uint8_t> code =
        payload.subspan(kPfxMoppCodeHeaderSize, payload.size() - kPfxMoppCodeHeaderSize);
    if (code.empty()) {
        walk.error = "MOPP code is empty";
        return walk;
    }

    std::vector<std::uint32_t> leaves;
    std::unordered_set<std::uint64_t> seen;
    std::vector<PfxMoppFrame> stack;
    stack.push_back({0, 0});
    while (!stack.empty()) {
        PfxMoppFrame frame = stack.back();
        stack.pop_back();
        std::uint32_t pc = frame.pc;
        std::uint32_t terminal_offset = frame.terminal_offset;
        while (true) {
            const std::uint64_t state_key =
                (static_cast<std::uint64_t>(pc) << 32) | terminal_offset;
            if (!seen.insert(state_key).second)
                break;
            if (seen.size() > kPfxMoppMaxStates) {
                walk.error = "MOPP code exceeds the state limit";
                return walk;
            }
            if (pc >= code.size()) {
                walk.error = "MOPP execution leaves the code bytes";
                return walk;
            }
            if (walk.commands >= kPfxMoppMaxCommands) {
                walk.error = "MOPP code exceeds the command limit";
                return walk;
            }
            const std::uint8_t op = code[pc];
            ++walk.commands;
            std::uint32_t value = 0;
            // Pushes a branch target; the walk is bounded by the code size.
            auto push_target = [&](std::uint64_t target) -> bool {
                if (target > code.size())
                    return false;
                stack.push_back({static_cast<std::uint32_t>(target), terminal_offset});
                return true;
            };
            switch (op) {
            case 0x01:
            case 0x02:
            case 0x03:
            case 0x04:
                // Rescale: three frame bytes; the query frame shifts.
                if (!mopp_read_be(code, pc + 1, 3, value) || pc + 4 > code.size()) {
                    walk.error = "MOPP rescale runs past the code";
                    return walk;
                }
                pc += 4;
                break;
            case 0x05:
            case 0x06: {
                // Relative jump: the target is queued AND the path continues
                // there (the decoded reader's semantics; the seen-state set
                // makes the double visit a no-op).
                const std::size_t size = op == 0x05 ? 1 : 2;
                if (!mopp_read_be(code, pc + 1, size, value)) {
                    walk.error = "MOPP jump argument runs past the code";
                    return walk;
                }
                const std::uint64_t next = static_cast<std::uint64_t>(pc) + 1 + size;
                if (!push_target(next + value)) {
                    walk.error = "MOPP jump target is outside the code";
                    return walk;
                }
                pc = static_cast<std::uint32_t>(next + value);
                continue;
            }
            case 0x70:
                // Absolute jump.
                if (!mopp_read_be(code, pc + 1, 4, value)) {
                    walk.error = "MOPP absolute jump argument runs past the code";
                    return walk;
                }
                if (value > code.size()) {
                    walk.error = "MOPP absolute jump target is outside the code";
                    return walk;
                }
                pc = value;
                continue;
            case 0x09:
                if (!mopp_read_be(code, pc + 1, 1, value)) {
                    walk.error = "MOPP terminal offset runs past the code";
                    return walk;
                }
                if (terminal_offset > 0xFFFFFFFFu - value) {
                    walk.error = "MOPP terminal offset overflows 32 bits";
                    return walk;
                }
                terminal_offset += value;
                pc += 2;
                break;
            case 0x0A:
                if (!mopp_read_be(code, pc + 1, 2, value)) {
                    walk.error = "MOPP terminal offset runs past the code";
                    return walk;
                }
                if (terminal_offset > 0xFFFFFFFFu - value) {
                    walk.error = "MOPP terminal offset overflows 32 bits";
                    return walk;
                }
                terminal_offset += value;
                pc += 3;
                break;
            case 0x0B:
                if (!mopp_read_be(code, pc + 1, 4, terminal_offset)) {
                    walk.error = "MOPP terminal offset runs past the code";
                    return walk;
                }
                pc += 5;
                break;
            case 0x10:
            case 0x11:
            case 0x12:
            case 0x13:
            case 0x14:
            case 0x15:
            case 0x16:
            case 0x17:
            case 0x18:
            case 0x19:
            case 0x1A:
            case 0x1B:
            case 0x1C: {
                // Split: left_max, right_min, right_jump8; left is the next
                // command, right is the queued target.
                std::uint32_t left_max = 0;
                std::uint32_t right_min = 0;
                std::uint32_t jump = 0;
                if (!mopp_read_be(code, pc + 1, 1, left_max) ||
                    !mopp_read_be(code, pc + 2, 1, right_min) ||
                    !mopp_read_be(code, pc + 3, 1, jump)) {
                    walk.error = "MOPP split runs past the code";
                    return walk;
                }
                const std::uint64_t end = static_cast<std::uint64_t>(pc) + 4;
                if (!push_target(end + jump)) {
                    walk.error = "MOPP split target is outside the code";
                    return walk;
                }
                pc = static_cast<std::uint32_t>(end);
                break;
            }
            case 0x20:
            case 0x21:
            case 0x22: {
                // Single-sided split: split_value, jump.
                std::uint32_t split_value = 0;
                std::uint32_t jump = 0;
                if (!mopp_read_be(code, pc + 1, 1, split_value) ||
                    !mopp_read_be(code, pc + 2, 1, jump)) {
                    walk.error = "MOPP single-sided split runs past the code";
                    return walk;
                }
                const std::uint64_t end = static_cast<std::uint64_t>(pc) + 3;
                if (!push_target(end + jump)) {
                    walk.error = "MOPP split target is outside the code";
                    return walk;
                }
                pc = static_cast<std::uint32_t>(end);
                break;
            }
            case 0x23:
            case 0x24:
            case 0x25: {
                // 16-bit split: left_max, right_min, left_jump16, right_jump16.
                std::uint32_t left_max = 0;
                std::uint32_t right_min = 0;
                std::uint32_t left_jump = 0;
                std::uint32_t right_jump = 0;
                if (!mopp_read_be(code, pc + 1, 1, left_max) ||
                    !mopp_read_be(code, pc + 2, 1, right_min) ||
                    !mopp_read_be(code, pc + 3, 2, left_jump) ||
                    !mopp_read_be(code, pc + 5, 2, right_jump)) {
                    walk.error = "MOPP 16-bit split runs past the code";
                    return walk;
                }
                const std::uint64_t end = static_cast<std::uint64_t>(pc) + 7;
                if (!push_target(end + right_jump) || !push_target(end + left_jump)) {
                    walk.error = "MOPP split target is outside the code";
                    return walk;
                }
                pc = static_cast<std::uint32_t>(end + left_jump);
                continue;
            }
            case 0x26:
            case 0x27:
            case 0x28:
                // Bound an axis: three bytes, the query frame narrows.
                if (pc + 3 > code.size()) {
                    walk.error = "MOPP bounds run past the code";
                    return walk;
                }
                pc += 3;
                break;
            case 0x50:
            case 0x51:
            case 0x52:
            case 0x53: {
                // Terminal with an explicit argument.
                const std::size_t size = op - 0x4F;
                if (!mopp_read_be(code, pc + 1, size, value)) {
                    walk.error = "MOPP terminal argument runs past the code";
                    return walk;
                }
                if (terminal_offset > 0xFFFFFFFFu - value) {
                    walk.error = "MOPP terminal key overflows 32 bits";
                    return walk;
                }
                leaves.push_back(terminal_offset + value);
                pc = static_cast<std::uint32_t>(pc + 1 + size);
                break;
            }
            default:
                if (op >= 0x30 && op <= 0x4F) {
                    // Terminal: key = terminal_offset + (op - 0x30).
                    leaves.push_back(terminal_offset + (op - 0x30));
                } else {
                    walk.error = "unsupported MOPP opcode " + std::to_string(op);
                    return walk;
                }
                break;
            }
            // A terminal ends this path; the next queued branch follows.
            if (op >= 0x30 && op <= 0x53)
                break;
        }
        if (seen.size() > kPfxMoppMaxStates) {
            walk.error = "MOPP code exceeds the state limit";
            return walk;
        }
    }

    std::sort(leaves.begin(), leaves.end());
    leaves.erase(std::unique(leaves.begin(), leaves.end()), leaves.end());
    walk.ok = true;
    walk.leaves = std::move(leaves);
    return walk;
}

// --- Shape-tree decode helpers -------------------------------------------------

bool is_deferred_shape_class(std::string_view class_name) noexcept {
    // Step 4 remainder decoded hkStorageMeshShape, hkMoppBvTreeShape and
    // hkExtendedBvShape/hkBvShape (and the hkMeshShape fixed part); only
    // hkMultiSphereShape stays deferred at this stage. hkMeshShape decodes
    // its fixed part but carries no serialized geometry, so its branch
    // reports deferred from within the decoder (see decode_shape_tree_at).
    return class_name == kPfxClassNameMultiSphereShape;
}

// "Is this class a shape class?" — port of the jcause-rework remaster
// physics/pfx_graph.cpp class_is_shape (decoded): the name contains "Shape"
// but is neither a "ShapePhantom" nor a "ShapeCollection". Used by the BV
// child selection to decide whether the 0x08 reference points at real
// collision geometry. Provenance: decoded.
bool pfx_class_is_shape(std::string_view class_name) noexcept {
    return class_name.find("Shape") != std::string_view::npos &&
           class_name.find("ShapePhantom") == std::string_view::npos &&
           class_name.find("ShapeCollection") == std::string_view::npos;
}

// Copies the decoded geometry of `source` into `dest` (the wrapper keeps its
// own object_index/class_name/record_offset and provenance fields). Used by
// the transparent BV wrapper and the MOPP one-leaf flatten. Field-by-field,
// deterministic.
void copy_shape_geometry(const JCPhysicsPfxShapeDesc &source, JCPhysicsPfxShapeDesc &dest) {
    dest.kind = source.kind;
    dest.half_extents = source.half_extents;
    dest.radius = source.radius;
    dest.capsule_a = source.capsule_a;
    dest.capsule_b = source.capsule_b;
    dest.vertices = source.vertices;
    dest.indices = source.indices;
    dest.materials = source.materials;
    dest.children = source.children;
}

// Primitive kinds only (a compound child is never a compound or deferred).
bool is_primitive_kind(JCPhysicsPfxShapeKind kind) noexcept {
    return kind == JCPhysicsPfxShapeKind::box || kind == JCPhysicsPfxShapeKind::sphere ||
           kind == JCPhysicsPfxShapeKind::capsule || kind == JCPhysicsPfxShapeKind::convex_hull;
}

// Maps a decoded primitive shape kind onto the world shape kind (the two
// enums are deliberately separate: the decode layer names the authored PFX
// class, the world layer names the Jolt shape).
JCPhysicsShapeKind to_world_shape_kind(JCPhysicsPfxShapeKind kind) noexcept {
    switch (kind) {
    case JCPhysicsPfxShapeKind::box:
        return JCPhysicsShapeKind::box;
    case JCPhysicsPfxShapeKind::sphere:
        return JCPhysicsShapeKind::sphere;
    case JCPhysicsPfxShapeKind::capsule:
        return JCPhysicsShapeKind::capsule;
    case JCPhysicsPfxShapeKind::convex_hull:
        return JCPhysicsShapeKind::convex_hull;
    case JCPhysicsPfxShapeKind::compound:
    case JCPhysicsPfxShapeKind::mesh:
    case JCPhysicsPfxShapeKind::deferred:
        break;
    }
    return JCPhysicsShapeKind::box; // unreachable for primitive kinds
}

// Appends `child` (a primitive) with the placement composed from the
// accumulated parent placement (rotation applied first, then translation —
// the column-vector convention).
void append_child(JCPhysicsPfxShapeDesc::Child &child,
                  const std::array<float, 3> &accumulated_translation,
                  const std::array<float, 4> &accumulated_rotation) {
    // Rotate the child's own placement into the parent frame, then add the
    // accumulated translation: v' = R_acc * (R_child v) + t_acc, i.e.
    // q_total = q_acc * q_child and t_total = t_acc + R_acc * t_child (the
    // column-vector convention of docs section 7.3).
    const std::array<float, 4> q = accumulated_rotation;
    // Straight rotation of a vector by the quaternion (explicit, no shortcuts):
    auto rotate = [&](const std::array<float, 3> &v) {
        // t = 2 * cross(q.xyz, v); v' = v + q.w * t + cross(q.xyz, t)
        const std::array<float, 3> qv = {q[0], q[1], q[2]};
        const std::array<float, 3> t = {2.0f * (qv[1] * v[2] - qv[2] * v[1]),
                                        2.0f * (qv[2] * v[0] - qv[0] * v[2]),
                                        2.0f * (qv[0] * v[1] - qv[1] * v[0])};
        return std::array<float, 3>{v[0] + q[3] * t[0] + (qv[1] * t[2] - qv[2] * t[1]),
                                    v[1] + q[3] * t[1] + (qv[2] * t[0] - qv[0] * t[2]),
                                    v[2] + q[3] * t[2] + (qv[0] * t[1] - qv[1] * t[0])};
    };
    const std::array<float, 3> rotated = rotate(child.offset);
    child.offset = {accumulated_translation[0] + rotated[0],
                    accumulated_translation[1] + rotated[1],
                    accumulated_translation[2] + rotated[2]};
    child.rotation = quat_mul(accumulated_rotation, child.rotation);
}

// The recursive shape-tree decoder. `path` carries the object indexes being
// visited (cycle detection) and `depth` bounds the recursion.
JCResult<JCPhysicsPfxShapeDesc>
decode_shape_tree_at(const PfxGraph &graph, std::uint32_t object_index, std::string_view source,
                     std::span<const std::uint32_t> path, std::size_t depth) {
    if (depth > kPfxMaxShapeDepth)
        return JCResult<JCPhysicsPfxShapeDesc>::err(
            make_error(JCErrorCode::malformed, source, 0,
                       "shape tree deeper than " + std::to_string(kPfxMaxShapeDepth) +
                           " at object " + std::to_string(object_index)));
    for (std::uint32_t visited : path) {
        if (visited == object_index)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::malformed, source, 0,
                           "shape reference cycle at object " + std::to_string(object_index)));
    }

    const PfxObject *object = graph.find_object(object_index);
    if (object == nullptr)
        return JCResult<JCPhysicsPfxShapeDesc>::err(
            make_error(JCErrorCode::malformed, source, 0,
                       "object index " + std::to_string(object_index) + " is not in the graph"));

    const std::span<const std::uint8_t> payload = object->payload;
    const std::string_view class_name = object->class_name;
    const std::size_t payload_offset =
        payload.empty() && graph.source_bytes.empty()
            ? 0
            : static_cast<std::size_t>(payload.data() - graph.source_bytes.data());

    JCPhysicsPfxShapeDesc desc;
    desc.object_index = object_index;
    desc.class_name = std::string(class_name);
    desc.record_offset = payload_offset;

    if (is_deferred_shape_class(class_name)) {
        desc.kind = JCPhysicsPfxShapeKind::deferred;
        desc.deferred_reason = std::string(class_name) +
                               " interpretation is deferred (docs sections 7.3/7.7, stage 2 scope)";
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // Child resolution helper for the composite classes: decodes the child
    // subtree and reports structured errors with the child's index.
    auto decode_child = [&](std::uint32_t child_index) -> JCResult<JCPhysicsPfxShapeDesc> {
        std::vector<std::uint32_t> extended_path(path.begin(), path.end());
        extended_path.push_back(object_index);
        return decode_shape_tree_at(graph, child_index, source, extended_path, depth + 1);
    };

    // Flattens a decoded child subtree into primitive children of `desc`,
    // composing the given placement. Compounds recurse; deferred or unknown
    // kinds propagate as a deferred root (fail-closed, never partial).
    auto flatten_child = [&](const JCPhysicsPfxShapeDesc &child,
                             const std::array<float, 3> &translation,
                             const std::array<float, 4> &rotation,
                             const std::array<float, 16> &source_matrix) -> bool {
        if (child.kind == JCPhysicsPfxShapeKind::compound) {
            for (const JCPhysicsPfxShapeDesc::Child &grandchild : child.children) {
                JCPhysicsPfxShapeDesc::Child copy = grandchild;
                // Provenance: the innermost transform that directly wrapped
                // the primitive keeps its raw matrix; an outer wrapper's
                // composition is already folded into offset/rotation.
                if (copy.source_matrix == std::array<float, 16>{})
                    copy.source_matrix = source_matrix;
                desc.children.push_back(copy);
                append_child(desc.children.back(), translation, rotation);
            }
            return true;
        }
        if (!is_primitive_kind(child.kind))
            return false; // deferred/unknown: caller marks the root deferred
        JCPhysicsPfxShapeDesc::Child copy;
        copy.kind = child.kind;
        copy.half_extents = child.half_extents;
        copy.radius = child.radius;
        copy.capsule_a = child.capsule_a;
        copy.capsule_b = child.capsule_b;
        copy.vertices = child.vertices;
        copy.offset = translation;
        copy.rotation = rotation;
        copy.source_matrix = source_matrix;
        desc.children.push_back(copy);
        return true;
    };

    if (class_name == kPfxClassNameBoxShape) {
        if (payload.size() < kPfxBoxShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkBoxShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x20"));
        JCResult<float> margin = read_f32(payload, kPfxBoxMargin, "margin", source);
        if (!margin)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(margin.error()));
        desc.radius = margin.value(); // inherited radius/margin (0.05 in the corpus)
        JCResult<std::array<float, 3>> extents =
            read_vec3(payload, kPfxBoxHalfExtents, "half extents", source);
        if (!extents)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(extents.error()));
        desc.half_extents = extents.value();
        desc.kind = JCPhysicsPfxShapeKind::box;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    if (class_name == kPfxClassNameSphereShape) {
        if (payload.size() < kPfxSphereShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkSphereShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x08"));
        JCResult<float> radius = read_f32(payload, kPfxSphereRadius, "radius", source);
        if (!radius)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(radius.error()));
        desc.radius = radius.value();
        desc.kind = JCPhysicsPfxShapeKind::sphere;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    if (class_name == kPfxClassNameCapsuleShape) {
        if (payload.size() < kPfxCapsuleShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkCapsuleShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x30"));
        JCResult<float> radius = read_f32(payload, kPfxCapsuleRadius, "radius", source);
        if (!radius)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(radius.error()));
        desc.radius = radius.value();
        JCResult<std::array<float, 3>> a =
            read_vec3(payload, kPfxCapsuleVertexA, "endpoint A", source);
        if (!a)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(a.error()));
        JCResult<std::array<float, 3>> b =
            read_vec3(payload, kPfxCapsuleVertexB, "endpoint B", source);
        if (!b)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(b.error()));
        desc.capsule_a = a.value();
        desc.capsule_b = b.value();
        desc.kind = JCPhysicsPfxShapeKind::capsule;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    if (class_name == kPfxClassNameConvexVerticesShape) {
        if (payload.size() < kPfxConvexVerticesShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkConvexVerticesShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x20"));
        JCResult<float> margin = read_f32(payload, kPfxShapeMargin, "radius", source);
        if (!margin)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(margin.error()));
        desc.radius = margin.value();
        // Inline elements start at the fixed-part end and are walked in member
        // order: vertices (vector4) then plane equations (vector4). The plane
        // count is bounds-checked and skipped: the Jolt hull is rebuilt from
        // the vertices (docs section 7.7) and the planes are not needed.
        std::size_t cursor = kPfxConvexVerticesShapeSize;
        JCResult<PfxInlineArray> vertices = take_inline_array(
            payload, kPfxConvexVerticesArray, kPfxVector4Bytes, cursor, "vertices", source);
        if (!vertices)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(vertices.error()));
        JCResult<PfxInlineArray> planes = take_inline_array(
            payload, kPfxConvexPlanesArray, kPfxVector4Bytes, cursor, "planes", source);
        if (!planes)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(planes.error()));
        desc.vertices.reserve(vertices.value().count);
        for (std::uint32_t i = 0; i < vertices.value().count; ++i) {
            const std::uint8_t *element =
                vertices.value().elements.data() + static_cast<std::size_t>(i) * kPfxVector4Bytes;
            std::array<float, 3> vertex{};
            for (std::size_t lane = 0; lane < 3; ++lane) {
                vertex[lane] = read_f32_le(element + lane * sizeof(float));
                if (!std::isfinite(vertex[lane]))
                    return JCResult<JCPhysicsPfxShapeDesc>::err(make_error(
                        JCErrorCode::invalid_argument, source,
                        kPfxConvexInlineStart + static_cast<std::size_t>(i) * kPfxVector4Bytes +
                            lane * sizeof(float),
                        "hkConvexVerticesShape vertex " + std::to_string(i) + " lane " +
                            std::to_string(lane) + " is non-finite"));
            }
            desc.vertices.push_back(vertex); // the vector4 w lane is padding
        }
        desc.kind = JCPhysicsPfxShapeKind::convex_hull;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    if (class_name == kPfxClassNameListShape) {
        if (payload.size() < kPfxListShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkListShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x1C"));
        // Inline elements in member order: child object references (u32) then
        // the per-child filter words (u32). Filters are preserved verbatim
        // and never interpreted (collision filters are deferred, section 7.6).
        std::size_t cursor = kPfxListInlineStart;
        JCResult<PfxInlineArray> children = take_inline_array(
            payload, kPfxListChildrenArray, kPfxU32Bytes, cursor, "children", source);
        if (!children)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(children.error()));
        JCResult<PfxInlineArray> filters = take_inline_array(
            payload, kPfxListFilterArray, kPfxU32Bytes, cursor, "filters", source);
        if (!filters)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(filters.error()));

        desc.kind = JCPhysicsPfxShapeKind::compound;
        for (std::uint32_t i = 0; i < children.value().count; ++i) {
            const std::uint8_t *element =
                children.value().elements.data() + static_cast<std::size_t>(i) * kPfxU32Bytes;
            const std::uint32_t child_index = read_u32_le(element);
            JCResult<JCPhysicsPfxShapeDesc> child = decode_child(child_index);
            if (!child)
                return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child.error()));
            if (child.value().kind == JCPhysicsPfxShapeKind::deferred) {
                desc.kind = JCPhysicsPfxShapeKind::deferred;
                desc.deferred_reason = "hkListShape child " + std::to_string(child_index) + ": " +
                                       child.value().deferred_reason;
                desc.children.clear();
                return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
            }
            const std::size_t children_before = desc.children.size();
            if (!flatten_child(child.value(), {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}, {})) {
                desc.kind = JCPhysicsPfxShapeKind::deferred;
                desc.deferred_reason = "hkListShape child " + std::to_string(child_index) +
                                       " is not a primitive shape";
                desc.children.clear();
                return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
            }
            // The per-child filter belongs to the child reference; it is
            // recorded on the first primitive the reference flattened into
            // (a compound child keeps the filter on its first primitive; the
            // value is preserved verbatim and never interpreted).
            if (i < filters.value().count && desc.children.size() > children_before) {
                const std::uint8_t *filter_element =
                    filters.value().elements.data() + static_cast<std::size_t>(i) * kPfxU32Bytes;
                desc.children[children_before].filter_info = read_u32_le(filter_element);
            }
        }
        if (desc.children.empty()) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkListShape with no child shapes";
        }
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    if (class_name == kPfxClassNameTransformShape) {
        if (payload.size() < kPfxTransformShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkTransformShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x50"));
        JCResult<std::uint32_t> child_index =
            read_u32(payload, kPfxTransformChild, "child", source);
        if (!child_index)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child_index.error()));
        std::array<float, 16> matrix{};
        for (std::size_t word = 0; word < kPfxTransformMatrixWords; ++word) {
            JCResult<float> lane =
                read_f32(payload, kPfxTransformMatrix + word * sizeof(float), "matrix", source);
            if (!lane)
                return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(lane.error()));
            matrix[word] = lane.value();
            if (!std::isfinite(matrix[word]))
                return JCResult<JCPhysicsPfxShapeDesc>::err(make_error(
                    JCErrorCode::invalid_argument, source,
                    kPfxTransformMatrix + word * sizeof(float),
                    "hkTransformShape matrix word " + std::to_string(word) + " is non-finite"));
        }
        JCResult<JCPhysicsPfxShapeDesc> child = decode_child(child_index.value());
        if (!child)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child.error()));
        if (child.value().kind == JCPhysicsPfxShapeKind::deferred) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkTransformShape child " + std::to_string(child_index.value()) +
                                   ": " + child.value().deferred_reason;
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        // The transform wrapper is transparent: its child flattens into this
        // compound with the matrix placement composed in. A bare primitive
        // child keeps the raw matrix as its source_matrix provenance.
        desc.kind = JCPhysicsPfxShapeKind::compound;
        std::array<float, 3> translation{};
        std::array<float, 4> rotation{};
        transform_to_placement(matrix, translation, rotation);
        if (!flatten_child(child.value(), translation, rotation, matrix)) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkTransformShape child " + std::to_string(child_index.value()) +
                                   " is not a primitive shape";
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // --- Step 4 remainder: hkExtendedBvShape / hkBvShape ----------------------
    //
    // Bounding-vs-detailed child selection (docs section 7.7; the
    // jcause-rework remaster physics/pfx_graph.cpp pointer semantics): the
    // DETAILED child @0x08 is the collision shape — the decoder recurses into
    // it and the selected child tree IS the shape (the wrapper is
    // transparent). The bounding proxy @0x04 feeds broad phase / plane gate
    // ONLY and never becomes collision geometry; it is recorded on the
    // descriptor (bounding_object + bounding_broad_phase_only). The detailed
    // child is selected when it resolves to a shape-class object; otherwise
    // the bounding proxy is the fallback (the original's semantics). The
    // hkExtendedBvShape extended-convex-hull member @0x0C is not decoded (the
    // original does not read it either). Provenance: decoded.
    if (class_name == kPfxClassNameExtendedBvShape || class_name == kPfxClassNameBvShape) {
        const std::size_t fixed_size =
            class_name == kPfxClassNameExtendedBvShape ? kPfxExtendedBvShapeSize : kPfxBvShapeSize;
        if (payload.size() < fixed_size)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           std::string(class_name) + " payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x" + std::to_string(fixed_size)));
        JCResult<std::uint32_t> bounding =
            read_u32(payload, kPfxBvBounding, "bounding proxy", source);
        if (!bounding)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(bounding.error()));
        JCResult<std::uint32_t> child_ref =
            read_u32(payload, kPfxBvChild, "detailed child", source);
        if (!child_ref)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child_ref.error()));

        std::uint32_t selected = child_ref.value();
        const PfxObject *child_object = graph.find_object(selected);
        if (child_object == nullptr || !pfx_class_is_shape(child_object->class_name))
            selected = bounding.value(); // the original's fallback

        desc.bounding_object = bounding.value();
        desc.bounding_broad_phase_only = true;
        JCResult<JCPhysicsPfxShapeDesc> decoded = decode_child(selected);
        if (!decoded)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(decoded.error()));
        if (decoded.value().kind == JCPhysicsPfxShapeKind::deferred) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = std::string(class_name) + " child " + std::to_string(selected) +
                                   ": " + decoded.value().deferred_reason;
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        copy_shape_geometry(decoded.value(), desc);
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // --- Step 4 remainder: hkStorageMeshShape ---------------------------------
    //
    // The stored triangle soup (docs section 7.3): the 0x2C fixed part carries
    // the inherited radius/margin @0x04 and the three array headers (indices
    // @0x08 u32, vector4 vertices @0x14, u8 materials @0x20); the inline
    // elements follow at 0x2C in member order (section 7.1 grammar). Indices
    // are validated against the vertex count (a bad soup is deferred, never
    // partially mapped); the material bytes are preserved verbatim. The
    // dynamic-vs-static Jolt choice (convex hull vs MeshShape, section 7.7)
    // happens in the plan/desc layer, which sees the motion kind.
    // Provenance: decoded.
    if (class_name == kPfxClassNameStorageMeshShape) {
        if (payload.size() < kPfxStorageMeshShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkStorageMeshShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x2C"));
        JCResult<float> margin = read_f32(payload, kPfxStorageMeshRadius, "radius", source);
        if (!margin)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(margin.error()));
        desc.radius = margin.value(); // inherited radius/margin (the convex margin)

        std::size_t cursor = kPfxStorageMeshInlineStart;
        JCResult<PfxInlineArray> indices = take_inline_array(
            payload, kPfxStorageMeshIndices, kPfxU32Bytes, cursor, "trianglesIndices", source);
        if (!indices)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(indices.error()));
        const std::size_t vertex_inline_start = cursor;
        JCResult<PfxInlineArray> vertices =
            take_inline_array(payload, kPfxStorageMeshVertices, kPfxVector4Bytes, cursor,
                              "trianglesVertices", source);
        if (!vertices)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(vertices.error()));
        JCResult<PfxInlineArray> materials = take_inline_array(payload, kPfxStorageMeshMaterials, 1,
                                                               cursor, "materialIndices", source);
        if (!materials)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(materials.error()));

        desc.vertices.reserve(vertices.value().count);
        for (std::uint32_t i = 0; i < vertices.value().count; ++i) {
            const std::uint8_t *element =
                vertices.value().elements.data() + static_cast<std::size_t>(i) * kPfxVector4Bytes;
            std::array<float, 3> vertex{};
            for (std::size_t lane = 0; lane < 3; ++lane) {
                vertex[lane] = read_f32_le(element + lane * sizeof(float));
                if (!std::isfinite(vertex[lane]))
                    return JCResult<JCPhysicsPfxShapeDesc>::err(make_error(
                        JCErrorCode::invalid_argument, source,
                        vertex_inline_start + static_cast<std::size_t>(i) * kPfxVector4Bytes +
                            lane * sizeof(float),
                        "hkStorageMeshShape vertex " + std::to_string(i) + " lane " +
                            std::to_string(lane) + " is non-finite"));
            }
            desc.vertices.push_back(vertex); // the vector4 w lane is padding
        }
        desc.indices.reserve(indices.value().count);
        for (std::uint32_t i = 0; i < indices.value().count; ++i) {
            const std::uint8_t *element =
                indices.value().elements.data() + static_cast<std::size_t>(i) * kPfxU32Bytes;
            desc.indices.push_back(read_u32_le(element));
        }
        desc.materials.reserve(materials.value().count);
        for (std::uint32_t i = 0; i < materials.value().count; ++i)
            desc.materials.push_back(materials.value().elements[i]); // verbatim

        // Structural validation (fail closed -> deferred, never partial):
        // triangle triples, at least 3 vertices, indices within the vertex
        // count. The material count is NOT gate-checked (the bytes are
        // preserved verbatim; a mismatch is data quality, the mapping layer
        // does not instantiate Jolt materials at this stage).
        if (desc.indices.size() < 3 || desc.indices.size() % 3 != 0 || desc.vertices.size() < 3) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkStorageMeshShape invalid index/vertex counts";
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        for (std::uint32_t index : desc.indices) {
            if (index >= desc.vertices.size()) {
                desc.kind = JCPhysicsPfxShapeKind::deferred;
                desc.deferred_reason = "hkStorageMeshShape index " + std::to_string(index) +
                                       " is beyond the vertex count " +
                                       std::to_string(desc.vertices.size());
                return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
            }
        }
        desc.kind = JCPhysicsPfxShapeKind::mesh;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // --- Step 4 remainder: hkMeshShape ----------------------------------------
    //
    // The 0xC0 fixed part decodes (radius @0x04, scaling vector4 @0x10, the
    // 12 subpart array headers @0x24..0xB4 with a 0x0C stride,
    // numBitsForSubpartIndex @0xB4), but the subpart vertex/index buffers are
    // host pointers and are NOT serialized (docs section 7.3: zero shipped
    // instances; the jcause-rework remaster "fabricates no geometry"). The
    // shape therefore carries no collision geometry and is reported deferred
    // with that exact reason; the mesh -> MeshShape/convex-hull path is
    // exercised by hkStorageMeshShape, the class that does serialize
    // geometry. The subpart headers are bounds-checked and read for
    // provenance but never interpreted. Provenance: decoded.
    if (class_name == kPfxClassNameMeshShape) {
        if (payload.size() < kPfxMeshShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkMeshShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0xC0"));
        JCResult<float> margin = read_f32(payload, kPfxShapeMargin, "radius", source);
        if (!margin)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(margin.error()));
        desc.radius = margin.value();
        JCResult<std::array<float, 4>> scaling =
            read_vec4(payload, kPfxMeshShapeScaling, "scaling", source);
        if (!scaling)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(scaling.error()));
        // The 12 subpart array headers [stale host pointer, count, capacity]:
        // read (bounds-checked) and dropped — the pointed buffers are host
        // memory, not payload bytes.
        for (std::uint32_t subpart = 0; subpart < kPfxMeshShapeSubpartCount; ++subpart) {
            const std::size_t at = kPfxMeshShapeSubparts + subpart * kPfxMeshShapeSubpartStride;
            for (std::size_t word = 0; word < 3; ++word) {
                JCResult<std::uint32_t> header_word =
                    read_u32(payload, at + word * kPfxU32Bytes, "subpart header", source);
                if (!header_word)
                    return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(header_word.error()));
            }
        }
        JCResult<std::uint32_t> num_bits =
            read_u32(payload, kPfxMeshShapeNumBits, "numBitsForSubpartIndex", source);
        if (!num_bits)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(num_bits.error()));
        desc.kind = JCPhysicsPfxShapeKind::deferred;
        desc.deferred_reason = "hkMeshShape subpart vertex buffers are host pointers; no "
                               "inline mesh data serialized (docs section 7.3)";
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // --- Step 4 remainder: hkMoppBvTreeShape ----------------------------------
    //
    // MOPP terrain (docs sections 5.4/7.7): the collection child @0x04 is
    // decoded normally; the moppcode reference @0x08 names a graph object
    // whose payload is the 0x30-byte frame + big-endian bytecode walked by
    // decode_mopp_payload (a bounded port of the documented remaster VM). A
    // one-leaf MOPP wrapper flattens into the collection primitive the single
    // terminal key selects (the plan's "MOPP one-leaf flatten"); a missing or
    // malformed code falls back to the decoded child shape (the original's
    // documented fallback). Multi-leaf expansion (terminal-mask filtering) is
    // deferred: more than one terminal is reported deferred with a reason.
    // Provenance: the bytecode walk is decoded (a port of the validated
    // remaster VM) and the code-missing/malformed child fallback is decoded
    // (the original's documented behavior). The one-leaf flatten itself is
    // labelled NATIVE relative to a full MOPP decode: full multi-leaf
    // expansion is not decoded here, so selecting the single terminal leaf as
    // the collision geometry is the step 4 scope simplification, not a full
    // BVH/terminal-mask evaluation.
    if (class_name == kPfxClassNameMoppBvTreeShape) {
        if (payload.size() < kPfxMoppBvTreeShapeSize)
            return JCResult<JCPhysicsPfxShapeDesc>::err(
                make_error(JCErrorCode::out_of_range, source, payload.size(),
                           "hkMoppBvTreeShape payload " + std::to_string(payload.size()) +
                               " bytes < fixed size 0x0C"));
        JCResult<std::uint32_t> child_ref =
            read_u32(payload, kPfxMoppChild, "collection child", source);
        if (!child_ref)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child_ref.error()));
        JCResult<std::uint32_t> code_ref =
            read_u32(payload, kPfxMoppCode, "moppcode reference", source);
        if (!code_ref)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(code_ref.error()));

        JCResult<JCPhysicsPfxShapeDesc> child = decode_child(child_ref.value());
        if (!child)
            return JCResult<JCPhysicsPfxShapeDesc>::err(std::move(child.error()));
        if (child.value().kind == JCPhysicsPfxShapeKind::deferred) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkMoppBvTreeShape child " + std::to_string(child_ref.value()) +
                                   ": " + child.value().deferred_reason;
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }

        // Missing or malformed code: the decoded child shape is the fallback
        // (the jcause-rework remaster's documented behavior).
        const PfxObject *code_object = graph.find_object(code_ref.value());
        if (code_object == nullptr || code_object->payload.empty()) {
            copy_shape_geometry(child.value(), desc);
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        const PfxMoppWalk walk = decode_mopp_payload(code_object->payload);
        if (!walk.ok) {
            copy_shape_geometry(child.value(), desc);
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        if (walk.leaves.empty()) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkMoppBvTreeShape MOPP code has no terminal keys";
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        if (walk.leaves.size() > 1) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason =
                "hkMoppBvTreeShape multi-leaf MOPP (" + std::to_string(walk.leaves.size()) +
                " terminals); full expansion is deferred (one-leaf flatten only)";
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }

        // One-leaf flatten: the sorted-unique terminal key selects the
        // collection primitive. A compound collection indexes its flattened
        // primitive children; a single-primitive collection only accepts key 0.
        const std::uint32_t key = walk.leaves.front();
        if (child.value().kind == JCPhysicsPfxShapeKind::compound) {
            if (key >= child.value().children.size()) {
                desc.kind = JCPhysicsPfxShapeKind::deferred;
                desc.deferred_reason =
                    "hkMoppBvTreeShape terminal key " + std::to_string(key) + " is out of range (" +
                    std::to_string(child.value().children.size()) + " collection primitives)";
                return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
            }
            const JCPhysicsPfxShapeDesc::Child &leaf = child.value().children[key];
            const bool identity_placement =
                leaf.offset == std::array<float, 3>{0.0f, 0.0f, 0.0f} &&
                leaf.rotation == std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f};
            if (identity_placement) {
                // The selected primitive is body-centered: a bare primitive.
                desc.kind = leaf.kind;
                desc.half_extents = leaf.half_extents;
                desc.radius = leaf.radius;
                desc.capsule_a = leaf.capsule_a;
                desc.capsule_b = leaf.capsule_b;
                desc.vertices = leaf.vertices;
                desc.mopp_terminal = key;
                return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
            }
            // The selected primitive carries a composed placement (a transform
            // wrapper inside the collection): keep it as a one-child compound
            // so the placement survives the flatten.
            desc.kind = JCPhysicsPfxShapeKind::compound;
            JCPhysicsPfxShapeDesc::Child kept = leaf;
            desc.children.push_back(kept);
            desc.mopp_terminal = key;
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        if (key != 0) {
            desc.kind = JCPhysicsPfxShapeKind::deferred;
            desc.deferred_reason = "hkMoppBvTreeShape terminal key " + std::to_string(key) +
                                   " is out of range (single-primitive collection)";
            return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
        }
        copy_shape_geometry(child.value(), desc);
        desc.mopp_terminal = 0;
        return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
    }

    // Unknown shape class (not one of the decoded classes and not a
    // documented deferred class): reported as deferred so the owning body is
    // skipped with a named reason instead of failing the scan.
    desc.kind = JCPhysicsPfxShapeKind::deferred;
    desc.deferred_reason =
        "unhandled shape class " + std::string(class_name) + " (docs section 7.3)";
    return JCResult<JCPhysicsPfxShapeDesc>::ok(std::move(desc));
}

} // namespace

// --- Layer 1: rigid-body member decode ----------------------------------------

JCResult<JCPhysicsRigidBodyDesc> jc_pfx_decode_rigid_body(std::span<const std::uint8_t> payload,
                                                          std::string_view class_name,
                                                          std::uint32_t object_index,
                                                          std::string_view source) {
    const std::size_t fixed_size =
        class_name == kPfxClassNameRigidBody
            ? kPfxRigidBodySize
            : (class_name == kPfxClassNameFloatingRigidBody ? kPfxFloatingRigidBodySize : 0);
    if (fixed_size == 0)
        return JCResult<JCPhysicsRigidBodyDesc>::err(
            make_error(JCErrorCode::invalid_argument, source, 0,
                       "not a rigid-body class: \"" + std::string(class_name) + "\""));
    if (payload.size() < fixed_size)
        return JCResult<JCPhysicsRigidBodyDesc>::err(
            make_error(JCErrorCode::out_of_range, source, 0,
                       std::string(class_name) + " payload " + std::to_string(payload.size()) +
                           " bytes < fixed size 0x" + std::to_string(fixed_size)));

    JCPhysicsRigidBodyDesc desc;
    desc.object_index = object_index;
    desc.is_floating = class_name == kPfxClassNameFloatingRigidBody;

    // Shape reference (0x04): the authored object index of the body's shape,
    // 0xFFFFFFFF meaning "no shape" (kPfxNoParent). Provenance: the
    // jcause-rework remaster executable reflection (kShapeRef); the corpus
    // gate reports the shipped resolution rate.
    JCResult<std::uint32_t> shape_ref =
        read_u32(payload, kPfxRbShapeRef, "shape reference", source);
    if (!shape_ref)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(shape_ref.error()));
    desc.shape_object = shape_ref.value();
    desc.has_shape_reference = shape_ref.value() != kPfxNoParent;

    JCResult<std::array<float, 3>> position =
        read_vec3(payload, kPfxRbPosition, "position", source);
    if (!position)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(position.error()));
    desc.position = position.value();

    JCResult<std::array<float, 4>> rotation =
        read_vec4(payload, kPfxRbRotation, "rotation", source);
    if (!rotation)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(rotation.error()));
    desc.rotation = rotation.value();

    JCResult<std::array<float, 3>> linear_velocity =
        read_vec3(payload, kPfxRbLinearVelocity, "linear velocity", source);
    if (!linear_velocity)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(linear_velocity.error()));
    desc.linear_velocity = linear_velocity.value();

    JCResult<std::array<float, 3>> angular_velocity =
        read_vec3(payload, kPfxRbAngularVelocity, "angular velocity", source);
    if (!angular_velocity)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(angular_velocity.error()));
    desc.angular_velocity = angular_velocity.value();

    // Inertia tensor matrix3: three vector4 rows with a 16-byte stride
    // (0x60..0x90); all nine words are required finite (the off-diagonals
    // are decoded for provenance and dropped by the mapping, docs section
    // 7.2).
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t column = 0; column < 3; ++column) {
            const std::size_t offset =
                kPfxRbInertiaTensor + row * kPfxRbInertiaRowStride + column * sizeof(float);
            JCResult<float> word = read_f32(payload, offset, "inertia tensor", source);
            if (!word)
                return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(word.error()));
            desc.inertia_tensor[row * 3 + column] = word.value();
            if (!std::isfinite(word.value()))
                return JCResult<JCPhysicsRigidBodyDesc>::err(
                    make_error(JCErrorCode::invalid_argument, source, offset,
                               "inertia tensor word (" + std::to_string(row) + "," +
                                   std::to_string(column) + ") is non-finite"));
        }
    }

    JCResult<std::array<float, 3>> com =
        read_vec3(payload, kPfxRbCenterOfMass, "centre of mass", source);
    if (!com)
        return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(com.error()));
    desc.center_of_mass = com.value();

    const std::pair<std::size_t, float *> scalars[] = {
        {kPfxRbMass, &desc.mass},
        {kPfxRbLinearDamping, &desc.linear_damping},
        {kPfxRbAngularDamping, &desc.angular_damping},
        {kPfxRbFriction, &desc.friction},
        {kPfxRbRestitution, &desc.restitution},
    };
    for (const auto &[offset, target] : scalars) {
        JCResult<float> value = read_f32(payload, offset, "scalar member", source);
        if (!value)
            return JCResult<JCPhysicsRigidBodyDesc>::err(std::move(value.error()));
        *target = value.value();
        if (!std::isfinite(*target))
            return JCResult<JCPhysicsRigidBodyDesc>::err(
                make_error(JCErrorCode::invalid_argument, source, offset,
                           "scalar member at 0x" + std::to_string(offset) + " is non-finite"));
    }

    // The two bytes are always valid; they are decoded verbatim (the motion
    // mapping is a plan-layer policy, the deactivator is unused until the
    // sleep/warm-state increment, docs sections 7.2/7.9).
    desc.motion_type = read_u8(payload.data() + kPfxRbMotionType);
    desc.deactivator = read_u8(payload.data() + kPfxRbDeactivator);

    return JCResult<JCPhysicsRigidBodyDesc>::ok(std::move(desc));
}

// --- Layer 1: shape-tree decode ------------------------------------------------

JCResult<JCPhysicsPfxShapeDesc> jc_pfx_decode_shape_tree(const PfxGraph &graph,
                                                         std::uint32_t object_index,
                                                         std::string_view source) {
    // The root starts with an empty visit path: decode_child appends each
    // object it descends into, so a reference cycle (A -> B -> A) is caught
    // when the revisited index is already on the path.
    const std::span<const std::uint32_t> empty_path{};
    return decode_shape_tree_at(graph, object_index, source, empty_path, 0);
}

// --- Layer 2: the plan seam ------------------------------------------------------

void jc_pfx_apply_com_rule(JCPhysicsBodyPlan &plan) noexcept {
    const JCPhysicsComRule rule = jc_pfx_com_rule(plan.body.center_of_mass, plan.mesh_local_centre);
    plan.shape_offset = rule.shape_offset;
    plan.mesh_shift = rule.mesh_shift;
}

namespace {

// Sign/range policy for one decoded primitive shape (the decode layer only
// checks finiteness). Returns false with *reason filled in when the primitive
// is not mappable at this stage.
bool primitive_mappable(const JCPhysicsPfxShapeDesc &shape, std::string &reason) {
    switch (shape.kind) {
    case JCPhysicsPfxShapeKind::box:
        for (float extent : shape.half_extents) {
            if (!(extent > 0.0f)) {
                reason = "hkBoxShape half extents must be > 0";
                return false;
            }
        }
        return true;
    case JCPhysicsPfxShapeKind::sphere:
        if (!(shape.radius > 0.0f)) {
            reason = "hkSphereShape radius must be > 0";
            return false;
        }
        return true;
    case JCPhysicsPfxShapeKind::capsule: {
        if (!(shape.radius > 0.0f)) {
            reason = "hkCapsuleShape radius must be > 0";
            return false;
        }
        const std::array<float, 3> delta = {shape.capsule_b[0] - shape.capsule_a[0],
                                            shape.capsule_b[1] - shape.capsule_a[1],
                                            shape.capsule_b[2] - shape.capsule_a[2]};
        const float half_length =
            0.5f * std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
        if (!(half_length > shape.radius)) {
            reason = "hkCapsuleShape half length must exceed the radius (degenerate capsule)";
            return false;
        }
        return true;
    }
    case JCPhysicsPfxShapeKind::convex_hull:
        if (shape.vertices.size() < 4) {
            reason = "hkConvexVerticesShape needs at least 4 vertices";
            return false;
        }
        if (shape.vertices.size() > kJCPhysicsWorldMaxConvexHullPoints) {
            reason = "hkConvexVerticesShape exceeds " +
                     std::to_string(kJCPhysicsWorldMaxConvexHullPoints) + " vertices";
            return false;
        }
        return true;
    case JCPhysicsPfxShapeKind::compound:
    case JCPhysicsPfxShapeKind::mesh:
    case JCPhysicsPfxShapeKind::deferred:
        break; // handled by the callers (mesh carries its own motion policy)
    }
    reason = "shape kind is not mappable";
    return false;
}

bool child_mappable(const JCPhysicsPfxShapeDesc::Child &child, std::string &reason) {
    switch (child.kind) {
    case JCPhysicsPfxShapeKind::box:
        for (float extent : child.half_extents) {
            if (!(extent > 0.0f)) {
                reason = "compound child box half extents must be > 0";
                return false;
            }
        }
        return true;
    case JCPhysicsPfxShapeKind::sphere:
        if (!(child.radius > 0.0f)) {
            reason = "compound child sphere radius must be > 0";
            return false;
        }
        return true;
    case JCPhysicsPfxShapeKind::capsule: {
        if (!(child.radius > 0.0f)) {
            reason = "compound child capsule radius must be > 0";
            return false;
        }
        const std::array<float, 3> delta = {child.capsule_b[0] - child.capsule_a[0],
                                            child.capsule_b[1] - child.capsule_a[1],
                                            child.capsule_b[2] - child.capsule_a[2]};
        const float half_length =
            0.5f * std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
        if (!(half_length > child.radius)) {
            reason = "compound child capsule half length must exceed the radius";
            return false;
        }
        return true;
    }
    case JCPhysicsPfxShapeKind::convex_hull:
        if (child.vertices.size() < 4) {
            reason = "compound child convex hull needs at least 4 vertices";
            return false;
        }
        if (child.vertices.size() > kJCPhysicsWorldMaxConvexHullPoints) {
            reason = "compound child convex hull exceeds " +
                     std::to_string(kJCPhysicsWorldMaxConvexHullPoints) + " vertices";
            return false;
        }
        return true;
    case JCPhysicsPfxShapeKind::compound:
    case JCPhysicsPfxShapeKind::mesh:
    case JCPhysicsPfxShapeKind::deferred:
        break;
    }
    reason = "compound child kind is not a primitive";
    return false;
}

// Capsule mapping (docs section 7.7): endpoints A/B give the midpoint, the
// half length and the axis rotation from +Y. The Jolt cylinder half height
// is |B - A| / 2 - radius; a degenerate capsule is rejected, never clamped.
// Returns false with `reason` filled in on a degenerate capsule.
bool capsule_placement(const std::array<float, 3> &a, const std::array<float, 3> &b, float radius,
                       float &half_height, std::array<float, 4> &axis_rotation,
                       std::array<float, 3> &midpoint, std::string &reason) {
    const std::array<float, 3> delta = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    const float half_length =
        0.5f * std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    if (!(half_length > radius)) {
        reason = "capsule half length must exceed the radius (degenerate capsule)";
        return false;
    }
    half_height = half_length - radius;
    JCResult<std::array<float, 4>> axis = jc_pfx_axis_rotation_from_plus_y(delta);
    if (!axis) {
        reason = axis.error().reason;
        return false;
    }
    axis_rotation = axis.value();
    midpoint = {0.5f * (a[0] + b[0]), 0.5f * (a[1] + b[1]), 0.5f * (a[2] + b[2])};
    return true;
}

} // namespace

JCResult<std::array<float, 4>> jc_pfx_axis_rotation_from_plus_y(std::array<float, 3> axis) {
    for (float lane : axis) {
        if (!std::isfinite(lane))
            return JCResult<std::array<float, 4>>::err(
                make_error(JCErrorCode::invalid_argument, "jc_pfx_axis_rotation_from_plus_y", 0,
                           "axis contains a non-finite lane"));
    }
    const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    if (!(length > 0.0f))
        return JCResult<std::array<float, 4>>::err(make_error(JCErrorCode::invalid_argument,
                                                              "jc_pfx_axis_rotation_from_plus_y", 0,
                                                              "axis has zero length"));
    const std::array<float, 3> n = {axis[0] / length, axis[1] / length, axis[2] / length};
    // Shortest arc from +Y to n: q = (1 + dot, cross(+Y, n)) normalised, with
    // the deterministic antiparallel branch (180 degrees about X). The dot
    // epsilon keeps the branch selection stable for near-degenerate axes.
    constexpr float kEpsilon = 1.0e-6f;
    const float dot = n[1]; // dot((0,1,0), n)
    if (dot >= 1.0f - kEpsilon)
        return JCResult<std::array<float, 4>>::ok({0.0f, 0.0f, 0.0f, 1.0f});
    if (dot <= -1.0f + kEpsilon)
        return JCResult<std::array<float, 4>>::ok({1.0f, 0.0f, 0.0f, 0.0f}); // 180 deg about X
    // cross((0,1,0), n) = (n.z, 0, -n.x)
    std::array<float, 4> q = {n[2], 0.0f, -n[0], 1.0f + dot};
    const float q_length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    q = {q[0] / q_length, q[1] / q_length, q[2] / q_length, q[3] / q_length};
    return JCResult<std::array<float, 4>>::ok(q);
}

std::vector<JCPhysicsBodyPlan> jc_pfx_plan_bodies(const PfxGraph &graph) {
    std::vector<JCPhysicsBodyPlan> plans;
    for (std::size_t record = 0; record < graph.objects.size(); ++record) {
        const PfxObject &object = graph.objects[record];
        const bool is_rigid_body = object.class_name == kPfxClassNameRigidBody ||
                                   object.class_name == kPfxClassNameFloatingRigidBody;
        if (!is_rigid_body)
            continue;

        JCPhysicsBodyPlan plan;
        plan.body_object = object.object_index;
        plan.body_record = record;
        plans.push_back(std::move(plan));
        JCPhysicsBodyPlan &out = plans.back();

        JCResult<JCPhysicsRigidBodyDesc> body =
            jc_pfx_decode_rigid_body(object.payload, object.class_name, object.object_index, "PFX");
        if (!body) {
            out.skip_reason = body.error().format();
            continue;
        }
        out.body = std::move(body.value());

        // Motion-type byte mapping (labelled convention; see the header).
        if (!jc_pfx_motion_kind(out.body.motion_type, out.motion)) {
            out.skip_reason = "unmapped motion type byte " +
                              std::to_string(static_cast<unsigned>(out.body.motion_type));
            continue;
        }

        // Shape resolution through the 0x04 reference.
        if (!out.body.has_shape_reference) {
            out.skip_reason = "rigid body has no shape reference (0x04 = 0xFFFFFFFF)";
            continue;
        }
        const PfxObject *shape_object = graph.find_object(out.body.shape_object);
        if (shape_object == nullptr) {
            out.skip_reason = "shape reference " + std::to_string(out.body.shape_object) +
                              " does not resolve to a graph object";
            continue;
        }
        JCResult<JCPhysicsPfxShapeDesc> shape =
            jc_pfx_decode_shape_tree(graph, out.body.shape_object, "PFX");
        if (!shape) {
            out.skip_reason = shape.error().format();
            continue;
        }
        if (shape.value().kind == JCPhysicsPfxShapeKind::deferred) {
            out.skip_reason = "shape: " + shape.value().deferred_reason;
            continue;
        }
        out.shape = std::move(shape.value());

        // Mappability policy (sign/range checks; the decode layer only
        // checked finiteness).
        if (out.motion == JCPhysicsMotionKind::dynamic && !(out.body.mass > 0.0f)) {
            out.skip_reason = "dynamic body mass must be > 0";
            continue;
        }
        std::string reason;
        switch (out.shape.kind) {
        case JCPhysicsPfxShapeKind::compound:
            if (out.shape.children.empty()) {
                out.skip_reason = "compound shape has no children";
                continue;
            }
            for (const auto &child : out.shape.children) {
                if (!child_mappable(child, reason)) {
                    out.skip_reason = reason;
                    break;
                }
            }
            if (!out.skip_reason.empty())
                continue;
            break;
        case JCPhysicsPfxShapeKind::box:
        case JCPhysicsPfxShapeKind::sphere:
        case JCPhysicsPfxShapeKind::capsule:
        case JCPhysicsPfxShapeKind::convex_hull:
            if (!primitive_mappable(out.shape, reason)) {
                out.skip_reason = reason;
                continue;
            }
            break;
        case JCPhysicsPfxShapeKind::mesh: {
            // Mesh policy (docs section 7.7): static -> MeshShape; dynamic ->
            // convex hull of the decoded vertices (Jolt MeshShape has no mass
            // properties). The decode layer already validated the triangle
            // soup (a bad soup is deferred); the checks here are the
            // defense-in-depth re-validation plus the dynamic convex-hull
            // vertex bound (the Jolt ConvexHullShape cap).
            bool indices_ok = out.shape.indices.size() >= 3 && out.shape.indices.size() % 3 == 0;
            for (std::uint32_t index : out.shape.indices) {
                if (index >= out.shape.vertices.size())
                    indices_ok = false;
            }
            if (out.shape.vertices.size() < 3 || !indices_ok) {
                out.skip_reason =
                    "hkStorageMeshShape needs >= 3 vertices and valid triangle indices";
                continue;
            }
            if (out.motion == JCPhysicsMotionKind::dynamic && out.shape.vertices.size() < 4) {
                out.skip_reason = "dynamic storage mesh convex hull needs at least 4 vertices";
                continue;
            }
            if (out.motion == JCPhysicsMotionKind::dynamic &&
                out.shape.vertices.size() > kJCPhysicsWorldMaxConvexHullPoints) {
                out.skip_reason = "dynamic storage mesh convex hull exceeds " +
                                  std::to_string(kJCPhysicsWorldMaxConvexHullPoints) + " vertices";
                continue;
            }
            break;
        }
        case JCPhysicsPfxShapeKind::deferred:
            out.skip_reason = "shape: " + out.shape.deferred_reason;
            continue;
        }

        // COM/shape-offset rule (docs section 7.7): mesh_local_centre is
        // zero for every stage 2 body (no meshes are mapped yet), so c
        // equals the decoded COM.
        out.mesh_local_centre = {0.0f, 0.0f, 0.0f};
        jc_pfx_apply_com_rule(out);
        out.stable_ordinal = 0;
    }
    return plans;
}

void jc_pfx_assign_stable_ordinals(std::span<JCPhysicsBodyPlan> plans) noexcept {
    // docs section 7.9 stable ranges: statics 0x110000 + static index,
    // dynamic props 0x150000 + authored prop instance index. The scene-level
    // prop index belongs to the world assembler; plan order is the
    // deterministic stand-in at this stage. A plan with a stamped ordinal
    // keeps it; skipped plans are never stamped.
    std::uint32_t static_index = 0;
    std::uint32_t dynamic_index = 0;
    for (JCPhysicsBodyPlan &plan : plans) {
        if (!plan.skip_reason.empty() || plan.stable_ordinal != 0)
            continue;
        if (plan.motion == JCPhysicsMotionKind::static_)
            plan.stable_ordinal = 0x110000u + static_index++;
        else
            plan.stable_ordinal = 0x150000u + dynamic_index++;
    }
}

JCResult<JCPhysicsBodyDesc> jc_pfx_body_desc(const JCPhysicsBodyPlan &plan) {
    if (!plan.skip_reason.empty())
        return JCResult<JCPhysicsBodyDesc>::err(make_error(JCErrorCode::invalid_argument,
                                                           "jc_pfx_body_desc", 0,
                                                           "plan is skipped: " + plan.skip_reason));

    JCPhysicsBodyDesc desc;
    desc.motion = plan.motion;
    desc.position = plan.body.position;
    desc.rotation = plan.body.rotation;
    desc.linear_velocity = plan.body.linear_velocity;
    desc.angular_velocity = plan.body.angular_velocity;
    desc.mass = plan.body.mass;
    desc.shape_offset = plan.shape_offset;
    desc.stable_ordinal = plan.stable_ordinal;

    // Negative surface values clamp to zero (labelled policy: Jolt requires
    // non-negative combine inputs; the authored bytes stay verbatim in the
    // plan).
    desc.friction = plan.body.friction > 0.0f ? plan.body.friction : 0.0f;
    desc.restitution = plan.body.restitution > 0.0f ? plan.body.restitution : 0.0f;
    desc.linear_damping = plan.body.linear_damping > 0.0f ? plan.body.linear_damping : 0.0f;
    desc.angular_damping = plan.body.angular_damping > 0.0f ? plan.body.angular_damping : 0.0f;

    // Inertia: the tensor diagonal verbatim (docs section 7.2, M61 Unicorn
    // trace — scalar tensor bytes reach motion verbatim, off-diagonals
    // dropped by design). A degenerate diagonal (any lane <= 0 or non-finite)
    // falls back to the world's CalculateInertia path (labelled fallback).
    const bool diagonal_usable = plan.body.inertia_tensor[0] > 0.0f &&
                                 plan.body.inertia_tensor[4] > 0.0f &&
                                 plan.body.inertia_tensor[8] > 0.0f;
    desc.provided_inertia = diagonal_usable;
    if (diagonal_usable) {
        desc.inertia_diagonal = {plan.body.inertia_tensor[0], plan.body.inertia_tensor[4],
                                 plan.body.inertia_tensor[8]};
    }

    std::string reason;
    switch (plan.shape.kind) {
    case JCPhysicsPfxShapeKind::box:
        desc.shape = JCPhysicsShapeKind::box;
        desc.box_half_extents = plan.shape.half_extents;
        break;
    case JCPhysicsPfxShapeKind::sphere:
        desc.shape = JCPhysicsShapeKind::sphere;
        desc.sphere_radius = plan.shape.radius;
        break;
    case JCPhysicsPfxShapeKind::capsule: {
        desc.shape = JCPhysicsShapeKind::capsule;
        float half_height{};
        std::array<float, 4> axis{};
        std::array<float, 3> midpoint{};
        if (!capsule_placement(plan.shape.capsule_a, plan.shape.capsule_b, plan.shape.radius,
                               half_height, axis, midpoint, reason))
            return JCResult<JCPhysicsBodyDesc>::err(
                make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0, reason));
        desc.capsule_radius = plan.shape.radius;
        desc.capsule_half_height = half_height;
        desc.capsule_axis_rotation = axis;
        desc.capsule_offset = midpoint;
        break;
    }
    case JCPhysicsPfxShapeKind::convex_hull:
        desc.shape = JCPhysicsShapeKind::convex_hull;
        desc.convex_vertices = plan.shape.vertices;
        desc.convex_radius = plan.shape.radius;
        break;
    case JCPhysicsPfxShapeKind::compound: {
        desc.shape = JCPhysicsShapeKind::compound;
        desc.compound_children.reserve(plan.shape.children.size());
        for (const auto &child : plan.shape.children) {
            if (!child_mappable(child, reason))
                return JCResult<JCPhysicsBodyDesc>::err(
                    make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0, reason));
            JCPhysicsBodyDesc::CompoundChild out;
            out.shape = to_world_shape_kind(child.kind);
            out.half_extents = child.half_extents;
            out.offset = child.offset;
            out.rotation = child.rotation;
            switch (child.kind) {
            case JCPhysicsPfxShapeKind::sphere:
                out.radius = child.radius;
                break;
            case JCPhysicsPfxShapeKind::capsule: {
                float half_height{};
                std::array<float, 4> axis{};
                std::array<float, 3> midpoint{};
                if (!capsule_placement(child.capsule_a, child.capsule_b, child.radius, half_height,
                                       axis, midpoint, reason))
                    return JCResult<JCPhysicsBodyDesc>::err(
                        make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0, reason));
                out.radius = child.radius;
                out.capsule_half_height = half_height;
                out.capsule_axis_rotation = axis;
                // The midpoint folds into the child placement: the capsule is
                // centred on its child shape origin, placed by offset/rotation.
                out.offset = {child.offset[0] + midpoint[0], child.offset[1] + midpoint[1],
                              child.offset[2] + midpoint[2]};
                out.rotation = quat_mul(child.rotation, axis);
                break;
            }
            case JCPhysicsPfxShapeKind::convex_hull:
                out.convex_vertices = child.vertices;
                out.convex_radius = child.radius;
                break;
            case JCPhysicsPfxShapeKind::box:
            case JCPhysicsPfxShapeKind::compound:
            case JCPhysicsPfxShapeKind::mesh:
            case JCPhysicsPfxShapeKind::deferred:
                break;
            }
            desc.compound_children.push_back(out);
        }
        break;
    }
    case JCPhysicsPfxShapeKind::mesh: {
        // Docs section 7.7: dynamic storage mesh -> convex hull of the
        // decoded vertices with the decoded margin as the Jolt convex radius
        // (Jolt MeshShape has no mass properties); static -> the MeshShape
        // static collider with the decoded vertices, triangle indices and
        // verbatim material bytes.
        if (plan.motion == JCPhysicsMotionKind::dynamic) {
            desc.shape = JCPhysicsShapeKind::convex_hull;
            desc.convex_vertices = plan.shape.vertices;
            desc.convex_radius = plan.shape.radius;
        } else {
            desc.shape = JCPhysicsShapeKind::mesh;
            desc.mesh_vertices = plan.shape.vertices;
            desc.mesh_indices = plan.shape.indices;
            desc.mesh_materials = plan.shape.materials;
        }
        break;
    }
    case JCPhysicsPfxShapeKind::deferred:
        return JCResult<JCPhysicsBodyDesc>::err(
            make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0,
                       "shape is deferred: " + plan.shape.deferred_reason));
    }

    // Final finiteness gate (the decoders checked every lane, but the desc
    // carries composed values; fail closed rather than trust the composition).
    if (!finite(desc.position) || !finite(desc.rotation) || !finite(desc.linear_velocity) ||
        !finite(desc.angular_velocity) || !finite(desc.shape_offset) || !std::isfinite(desc.mass) ||
        !std::isfinite(desc.friction) || !std::isfinite(desc.restitution) ||
        !std::isfinite(desc.linear_damping) || !std::isfinite(desc.angular_damping))
        return JCResult<JCPhysicsBodyDesc>::err(
            make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0,
                       "body description contains a non-finite float"));
    for (const std::array<float, 3> &vertex : desc.mesh_vertices) {
        if (!finite(vertex))
            return JCResult<JCPhysicsBodyDesc>::err(
                make_error(JCErrorCode::invalid_argument, "jc_pfx_body_desc", 0,
                           "mesh description contains a non-finite float"));
    }
    return JCResult<JCPhysicsBodyDesc>::ok(desc);
}

// --- Layer 3: the world populator ------------------------------------------------

JCResult<JCPhysicsPopulateSummary> jc_pfx_populate_world(JCPhysicsWorld &world,
                                                         const PfxGraph &graph) {
    std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    jc_pfx_assign_stable_ordinals(plans);

    JCPhysicsPopulateSummary summary;
    summary.bodies_planned = plans.size();
    summary.created_handles.reserve(plans.size());
    summary.created_objects.reserve(plans.size());

    for (const JCPhysicsBodyPlan &plan : plans) {
        if (!plan.skip_reason.empty()) {
            summary.skipped.emplace_back(plan.body_object, plan.skip_reason);
            continue;
        }
        JCResult<JCPhysicsBodyDesc> desc = jc_pfx_body_desc(plan);
        if (!desc)
            return JCResult<JCPhysicsPopulateSummary>::err(make_error(
                desc.error().code, "jc_pfx_populate_world", 0,
                "body " + std::to_string(plan.body_object) + ": " + desc.error().reason));
        JCResult<std::uint32_t> handle = world.add_body(desc.value());
        if (!handle)
            return JCResult<JCPhysicsPopulateSummary>::err(make_error(
                handle.error().code, "jc_pfx_populate_world", 0,
                "body " + std::to_string(plan.body_object) + ": " + handle.error().reason));
        summary.created_handles.push_back(handle.value());
        summary.created_objects.push_back(plan.body_object);
        ++summary.bodies_created;
    }
    return JCResult<JCPhysicsPopulateSummary>::ok(std::move(summary));
}

} // namespace just_godot
