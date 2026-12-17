#include "assets/audio_bank_reader.hpp"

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
// (docs section 9: both bank formats are little-endian records).
std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int32_t read_i32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::int32_t>(read_u32_le(p));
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

JCError bank_error(JCErrorCode code, std::string_view source, std::string_view default_source,
                   JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string(default_source) : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

} // namespace

std::span<const std::uint8_t> SabBank::payload(std::size_t descriptor_index) const noexcept {
    if (descriptor_index >= descriptors.size()) {
        return {};
    }
    const std::uint64_t start = payload_offset() + descriptors[descriptor_index].data_offset;
    const std::uint64_t length = descriptors[descriptor_index].data_bytes;
    if (start + length > bytes.size()) {
        return {}; // defensive; the parser validated every span
    }
    return bytes.subspan(static_cast<std::size_t>(start), static_cast<std::size_t>(length));
}

JCResult<SabBank> jc_parse_sab_bank(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kSabHeaderBytes) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::malformed, source, "CSW2", 0, "short CSW2 header"));
    }
    if (!has_magic(bytes, "CSW2")) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::malformed, source, "CSW2", 0, "bad magic (expected \"CSW2\")"));
    }

    SabBank bank;
    bank.bytes = bytes;
    bank.header.version = read_u32_le(bytes.data() + 0x04);
    bank.header.sample_count = read_u32_le(bytes.data() + 0x08);
    bank.header.alignment = read_u32_le(bytes.data() + 0x0C);
    bank.header.block_count = read_u32_le(bytes.data() + 0x10);
    bank.header.bank_slot = read_u32_le(bytes.data() + 0x14);

    // Version: only the two words observed across the 416 shipped banks are
    // accepted (docs section 9 census); an unobserved revision is rejected
    // rather than guessed.
    if (bank.header.version != kSabVersionA && bank.header.version != kSabVersionB) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::unsupported, source, "CSW2", 0x04,
                       "unsupported CSW2 version 0x" + std::to_string(bank.header.version)));
    }
    if (bank.header.sample_count > kSabMaxSampleCount) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::malformed, source, "CSW2", 0x08, "implausible sample count"));
    }
    if (bank.header.alignment == 0 || bank.header.alignment > kSabMaxAlignment) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::malformed, source, "CSW2", 0x0C, "invalid alignment"));
    }

    // Payload region: block_count * alignment bytes ending at the end of
    // the file (docs section 9). Both factors are u32 with alignment capped
    // at 4096, so the product cannot overflow 64 bits; the size is compared
    // against the file before any allocation.
    const std::uint64_t alignment = bank.header.alignment;
    const std::uint64_t block_count = bank.header.block_count;
    const std::uint64_t payload_size = block_count * alignment;
    if (payload_size > bytes.size()) {
        return JCResult<SabBank>::err(
            bank_error(JCErrorCode::malformed, source, "CSW2", 0x10, "payload exceeds file size"));
    }
    const std::uint64_t payload_base = bytes.size() - payload_size;

    // The descriptor table must fit between the header and the payload.
    const std::uint64_t table_end =
        kSabHeaderBytes +
        static_cast<std::uint64_t>(bank.header.sample_count) * kSabDescriptorBytes;
    if (table_end > payload_base) {
        return JCResult<SabBank>::err(bank_error(JCErrorCode::malformed, source, "CSW2",
                                                 kSabHeaderBytes,
                                                 "descriptor table overlaps payload"));
    }

    bank.descriptors.reserve(bank.header.sample_count);
    for (std::uint32_t i = 0; i < bank.header.sample_count; ++i) {
        const std::uint8_t *p =
            bytes.data() + kSabHeaderBytes + static_cast<std::size_t>(i) * kSabDescriptorBytes;
        SabDescriptor descriptor;
        descriptor.is_file = read_u32_le(p + kSabDescIsFile);
        descriptor.channels = read_u32_le(p + kSabDescChannels);
        descriptor.rate = read_u32_le(p + kSabDescRate);
        descriptor.data_bytes = read_u32_le(p + kSabDescDataBytes);
        descriptor.loop_start = read_u32_le(p + kSabDescLoopStart);
        descriptor.loop_end = read_u32_le(p + kSabDescLoopEnd);
        descriptor.data_offset = read_u32_le(p + kSabDescDataOffset);

        const JCOffset at = kSabHeaderBytes + static_cast<JCOffset>(i) * kSabDescriptorBytes;
        if (descriptor.channels == 0) {
            return JCResult<SabBank>::err(bank_error(JCErrorCode::malformed, source, "CSW2",
                                                     at + kSabDescChannels,
                                                     "descriptor with zero channel count"));
        }
        if (descriptor.channels > 2) {
            // Shipped banks are mono/stereo only (docs section 9 census:
            // 8,475 mono / 183 stereo); multichannel is unobserved.
            return JCResult<SabBank>::err(
                bank_error(JCErrorCode::unsupported, source, "CSW2", at + kSabDescChannels,
                           "unsupported channel count " + std::to_string(descriptor.channels)));
        }
        if (descriptor.rate == 0) {
            return JCResult<SabBank>::err(bank_error(JCErrorCode::malformed, source, "CSW2",
                                                     at + kSabDescRate,
                                                     "descriptor with zero sample rate"));
        }
        if (descriptor.rate > kSabMaxRate) {
            return JCResult<SabBank>::err(
                bank_error(JCErrorCode::unsupported, source, "CSW2", at + kSabDescRate,
                           "implausible sample rate " + std::to_string(descriptor.rate)));
        }
        if (static_cast<std::uint64_t>(descriptor.data_offset) % alignment != 0) {
            // Payload offsets are block-aligned in every shipped bank
            // (8,658 of 8,658 descriptors; docs section 9 payload layout).
            return JCResult<SabBank>::err(bank_error(JCErrorCode::malformed, source, "CSW2",
                                                     at + kSabDescDataOffset,
                                                     "data offset is not block-aligned"));
        }
        if (static_cast<std::uint64_t>(descriptor.data_bytes) % (2ull * descriptor.channels) != 0) {
            // S16LE PCM stores whole frames of 2 * channels bytes; every
            // shipped descriptor satisfies this (8,658 of 8,658).
            return JCResult<SabBank>::err(
                bank_error(JCErrorCode::malformed, source, "CSW2", at + kSabDescDataBytes,
                           "data size is not a whole number of S16LE frames"));
        }
        if (static_cast<std::uint64_t>(descriptor.data_offset) + descriptor.data_bytes >
            payload_size) {
            return JCResult<SabBank>::err(bank_error(JCErrorCode::malformed, source, "CSW2",
                                                     at + kSabDescDataOffset,
                                                     "sample data outside the payload"));
        }
        bank.descriptors.push_back(descriptor);
    }
    return JCResult<SabBank>::ok(std::move(bank));
}

JCResult<SobFile> jc_parse_sob_file(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kSobHeaderBytes) {
        return JCResult<SobFile>::err(
            bank_error(JCErrorCode::malformed, source, "CTF2", 0, "short CTF2 header"));
    }
    if (!has_magic(bytes, "CTF2")) {
        return JCResult<SobFile>::err(
            bank_error(JCErrorCode::malformed, source, "CTF2", 0, "bad magic (expected \"CTF2\")"));
    }

    SobFile file;
    file.header.version = read_u32_le(bytes.data() + 0x04);
    file.header.object_count = read_u32_le(bytes.data() + 0x08);
    file.header.group = read_u32_le(bytes.data() + 0x0C);

    // Version: the single word observed across the 219 shipped files.
    if (file.header.version != kSobVersion) {
        return JCResult<SobFile>::err(
            bank_error(JCErrorCode::unsupported, source, "CTF2", 0x04,
                       "unsupported CTF2 version 0x" + std::to_string(file.header.version)));
    }
    if (file.header.object_count > kSobMaxObjectCount) {
        return JCResult<SobFile>::err(
            bank_error(JCErrorCode::malformed, source, "CTF2", 0x08, "implausible object count"));
    }

    std::uint64_t cursor = kSobHeaderBytes;
    file.objects.reserve(file.header.object_count);
    for (std::uint32_t i = 0; i < file.header.object_count; ++i) {
        if (cursor + kSobObjectBaseBytes > bytes.size()) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2", cursor,
                                                     "truncated object base"));
        }
        const std::uint8_t *base = bytes.data() + cursor;
        SobObject object;
        std::memcpy(object.raw_base.data(), base, kSobObjectBaseBytes);
        object.type = read_u32_le(base + 0x00);
        object.flags = read_u32_le(base + 0x04);
        object.gain = read_i32_le(base + 0x08);
        object.item_count = read_u32_le(base + 0x20);

        // Item kind = low byte of the raw type word. Kinds 0/1/5 carry 28-
        // byte sound items, kinds 8/9 carry 16-byte sequence items. Kinds
        // 32/65 are absent from the shipped banks and unverified (docs
        // section 9 and section 12 item 17): they are rejected and no
        // layout for them is invented. The high byte of type is an
        // unverified category flag (observed 0..3) and stays raw.
        const std::uint32_t kind = object.kind();
        std::size_t item_size = 0;
        bool sequence_kind = false;
        if (kind == 0u || kind == 1u || kind == 5u) {
            item_size = kSobSoundItemBytes;
        } else if (kind == 8u || kind == 9u) {
            item_size = kSobSequenceItemBytes;
            sequence_kind = true;
        } else {
            return JCResult<SobFile>::err(
                bank_error(JCErrorCode::unsupported, source, "CTF2", cursor,
                           "unsupported object kind " + std::to_string(kind) + " (type 0x" +
                               std::to_string(object.type) + ")"));
        }
        if (object.item_count > kSobMaxItemCount) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                     cursor + 0x20, "implausible item count"));
        }

        const bool has_3d = (object.type & 1u) != 0u;
        std::uint64_t item_base = cursor + kSobObjectBaseBytes;
        if (has_3d) {
            if (item_base + kSobThreeDBlockBytes > bytes.size()) {
                return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                         item_base, "truncated 3D block"));
            }
            SobThreeDBlock block;
            std::memcpy(block.raw.data(), bytes.data() + item_base, kSobThreeDBlockBytes);
            block.min_distance = read_f32_le(block.raw.data() + kSob3dMinDistance);
            block.max_distance = read_f32_le(block.raw.data() + kSob3dMaxDistance);
            block.rolloff = read_f32_le(block.raw.data() + kSob3dRolloff);
            // Distance-attenuation invariants observed in all 661 shipped
            // 3D blocks: finite values with min > 0, max >= min and
            // rolloff >= 0 (docs section 9: 10/100/1 and 10/50/1 cases).
            if (!std::isfinite(block.min_distance) || !std::isfinite(block.max_distance) ||
                !std::isfinite(block.rolloff) || !(block.min_distance > 0.0f) ||
                !(block.max_distance >= block.min_distance) || !(block.rolloff >= 0.0f)) {
                return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                         item_base, "invalid 3D block distances"));
            }
            object.three_d = block;
            item_base += kSobThreeDBlockBytes;
        }

        const std::uint64_t item_bytes = static_cast<std::uint64_t>(object.item_count) * item_size;
        if (item_base + item_bytes > bytes.size()) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                     item_base, "truncated item array"));
        }

        if (!sequence_kind) {
            object.sounds.reserve(object.item_count);
            for (std::uint32_t j = 0; j < object.item_count; ++j) {
                const std::uint8_t *q =
                    bytes.data() + item_base + static_cast<std::size_t>(j) * kSobSoundItemBytes;
                SobSoundItem item;
                item.loop_flag = read_u32_le(q + 0x00);
                item.bank_slot = read_u32_le(q + 0x04);
                item.sample_index = read_u32_le(q + 0x08);
                item.level = read_i32_le(q + 0x0C);
                item.cents = read_i32_le(q + 0x10);
                item.random_cents = read_i32_le(q + 0x14);
                item.random_level = read_i32_le(q + 0x18);
                object.sounds.push_back(item);
            }
        } else {
            object.sequence.reserve(object.item_count);
            for (std::uint32_t j = 0; j < object.item_count; ++j) {
                const std::uint8_t *q =
                    bytes.data() + item_base + static_cast<std::size_t>(j) * kSobSequenceItemBytes;
                SobSequenceStep step;
                step.flags = read_u32_le(q + 0x00);
                step.sound_id = read_u32_le(q + 0x04);
                step.object_index = read_u32_le(q + 0x08);
                step.delay_seconds = read_f32_le(q + 0x0C);
                const JCOffset at = item_base + static_cast<JCOffset>(j) * kSobSequenceItemBytes;
                if (!std::isfinite(step.delay_seconds) || !(step.delay_seconds >= 0.0f)) {
                    return JCResult<SobFile>::err(
                        bank_error(JCErrorCode::malformed, source, "CTF2", at + 0x0C,
                                   "sequence delay is negative or not finite"));
                }
                // Sequence steps reference simple objects in this same bank
                // (docs section 9); every shipped step is in range.
                if (step.object_index >= file.header.object_count) {
                    return JCResult<SobFile>::err(
                        bank_error(JCErrorCode::malformed, source, "CTF2", at + 0x08,
                                   "sequence step references an object outside this bank"));
                }
                object.sequence.push_back(step);
            }
        }
        cursor = item_base + item_bytes;
        file.objects.push_back(std::move(object));
    }

    // Trailing name table: {u32 index; u32 length; bytes} records running
    // to end of file. Every shipped object is named (2,440 of 2,440) and
    // the index field is sequential, so records must cover every object
    // exactly once, in order (docs section 9).
    while (cursor < bytes.size()) {
        if (cursor + 8 > bytes.size()) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2", cursor,
                                                     "truncated name record"));
        }
        const std::uint32_t index = read_u32_le(bytes.data() + cursor);
        const std::uint32_t length = read_u32_le(bytes.data() + cursor + 4);
        if (index != file.names.size()) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2", cursor,
                                                     "name index " + std::to_string(index) +
                                                         " is not sequential (expected " +
                                                         std::to_string(file.names.size()) + ")"));
        }
        if (length > kSobMaxNameLength) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                     cursor + 4, "name length exceeds cap"));
        }
        if (cursor + 8 + length > bytes.size()) {
            return JCResult<SobFile>::err(bank_error(JCErrorCode::malformed, source, "CTF2",
                                                     cursor + 8, "truncated name bytes"));
        }
        file.names.emplace_back(reinterpret_cast<const char *>(bytes.data() + cursor + 8), length);
        cursor += 8 + length;
    }
    if (file.names.size() != file.header.object_count) {
        return JCResult<SobFile>::err(
            bank_error(JCErrorCode::malformed, source, "CTF2", cursor,
                       "name table does not cover every object exactly once"));
    }
    return JCResult<SobFile>::ok(std::move(file));
}

std::vector<JCResolvedSound> jc_resolve_sob_sounds(const SobFile &sob,
                                                   std::span<const SabBank> banks) {
    std::vector<JCResolvedSound> resolved;
    for (std::size_t object_index = 0; object_index < sob.objects.size(); ++object_index) {
        const SobObject &object = sob.objects[object_index];
        if (!object.is_playable()) {
            continue;
        }
        for (std::size_t item_index = 0; item_index < object.sounds.size(); ++item_index) {
            const SobSoundItem &item = object.sounds[item_index];
            JCResolvedSound entry;
            entry.object_index = static_cast<std::uint32_t>(object_index);
            entry.item_index = static_cast<std::uint32_t>(item_index);
            entry.bank_slot = item.bank_slot;
            entry.sample_index = item.sample_index;
            for (std::size_t bank_index = 0; bank_index < banks.size(); ++bank_index) {
                const SabBank &bank = banks[bank_index];
                if (bank.header.bank_slot != item.bank_slot) {
                    continue;
                }
                if (item.sample_index >= bank.descriptors.size()) {
                    continue;
                }
                entry.candidate_banks.push_back(bank_index);
            }
            if (entry.candidate_banks.size() == 1) {
                entry.status = JCResolveStatus::resolved;
            } else if (entry.candidate_banks.size() > 1) {
                entry.status = JCResolveStatus::ambiguous;
            } else {
                entry.status = JCResolveStatus::unresolved;
            }
            resolved.push_back(std::move(entry));
        }
    }
    return resolved;
}

} // namespace just_godot
