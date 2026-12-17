// M7 audio bank reader tests: CSW2 `.sab` sample banks and CTF2 `.sob`
// sound object files. Synthetic byte fixtures only, so the suite is CI-safe
// without the original installation. Fixture layouts follow
// docs/decoding-reference.md section 9 (audio banks and sequences) and the
// section 10 census. The optional corpus check is an opt-in TEST_CASE at the
// bottom that skips itself when JC_GAME_ROOT is unset; it reads the
// installation read-only and commits nothing.
#include "assets/audio_bank_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void append_u32(Bytes &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}

void append_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}

void append_magic(Bytes &out, std::string_view magic) {
    out.insert(out.end(), magic.begin(), magic.end());
}

// Writes raw LE bits at an absolute offset, extending the record with zeros.
void write_u32_at(Bytes &out, std::size_t at, std::uint32_t value) {
    if (out.size() < at + 4) {
        out.resize(at + 4, 0);
    }
    out[at + 0] = static_cast<std::uint8_t>(value & 0xffu);
    out[at + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    out[at + 2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    out[at + 3] = static_cast<std::uint8_t>(value >> 24);
}

void write_f32_at(Bytes &out, std::size_t at, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    write_u32_at(out, at, bits);
}

// --- CSW2 fixture builder ------------------------------------------------------

struct SabDescSpec {
    std::uint32_t is_file = 1;
    std::uint32_t channels = 1;
    std::uint32_t rate = 22050;
    std::uint32_t data_bytes = 64;
    std::uint32_t loop_start = 0;
    std::uint32_t loop_end = 0;
};

// Builds a valid CSW2 bank: 24-byte header, sample_count × 28-byte
// descriptors at +0x18 with sequentially block-aligned payload offsets, then
// the payload (block_count × alignment bytes) ending at the end of the
// file. Payload bytes follow a deterministic pattern so tests can verify
// span aliasing.
Bytes make_sab(const std::vector<SabDescSpec> &descriptors, std::uint32_t version = kSabVersionA,
               std::uint32_t bank_slot = 266, std::uint32_t alignment = 32) {
    Bytes out;
    append_magic(out, "CSW2");
    append_u32(out, version);
    append_u32(out, static_cast<std::uint32_t>(descriptors.size()));
    append_u32(out, alignment);
    // block_count computed after the payload size is known; placeholder 0.
    const std::size_t block_count_at = out.size();
    append_u32(out, 0);
    append_u32(out, bank_slot);

    std::uint64_t used = 0;
    for (const SabDescSpec &spec : descriptors) {
        append_u32(out, spec.is_file);
        append_u32(out, spec.channels);
        append_u32(out, spec.rate);
        append_u32(out, spec.data_bytes);
        append_u32(out, spec.loop_start);
        append_u32(out, spec.loop_end);
        append_u32(out, static_cast<std::uint32_t>(used));
        used += spec.data_bytes;
        // Next descriptor starts at the next block boundary.
        used = (used + alignment - 1) / alignment * alignment;
    }
    // Round the payload up to whole blocks; at least one block when samples
    // exist so the payload region is non-empty like the shipped banks.
    if (descriptors.empty()) {
        used = 0;
    } else if (used == 0) {
        used = alignment;
    }
    const std::uint32_t block_count = static_cast<std::uint32_t>(used / alignment);
    write_u32_at(out, block_count_at, block_count);
    for (std::uint64_t i = 0; i < used; ++i) {
        out.push_back(static_cast<std::uint8_t>((i * 7 + 3) & 0xffu));
    }
    return out;
}

// Payload pattern byte at payload-relative offset i (mirrors make_sab).
std::uint8_t sab_pattern(std::uint64_t i) {
    return static_cast<std::uint8_t>((i * 7 + 3) & 0xffu);
}

// --- CTF2 fixture builder ------------------------------------------------------

struct SobSoundItemSpec {
    std::uint32_t loop_flag = 0;
    std::uint32_t bank_slot = 266;
    std::uint32_t sample_index = 0;
    std::int32_t level = 0;
    std::int32_t cents = 0;
    std::int32_t random_cents = 0;
    std::int32_t random_level = 0;
};

struct SobStepSpec {
    std::uint32_t flags = 0;
    std::uint32_t sound_id = 0;
    std::uint32_t object_index = 0;
    float delay = 0.0f;
};

struct SobObjectSpec {
    std::uint32_t type = 0;
    std::uint32_t flags = 0;
    std::int32_t gain = 0;
    // Unknown base bytes: +0x0C..0x1F and +0x24..0x2B (zero in the shipped
    // banks except 306 objects; tests may inject patterns).
    std::array<std::uint8_t, 20> unknown_low{};
    std::array<std::uint8_t, 8> unknown_high{};
    // 3D block distances (used when type & 1). The shipped pattern also
    // fills +0x18 with 1.0 and the u32 pair at +0x34/+0x38 with 360.
    float min_distance = 10.0f;
    float max_distance = 100.0f;
    float rolloff = 1.0f;
    std::vector<SobSoundItemSpec> items;
    std::vector<SobStepSpec> steps;
};

// Builds a valid CTF2 file: 16-byte header, then each object (44-byte base,
// optional 64-byte 3D block when type & 1, then its items), then the
// sequential name table running to end of file.
Bytes make_sob(const std::vector<SobObjectSpec> &objects, const std::vector<std::string> &names,
               std::uint32_t version = kSobVersion, std::uint32_t group = 210) {
    Bytes out;
    append_magic(out, "CTF2");
    append_u32(out, version);
    append_u32(out, static_cast<std::uint32_t>(objects.size()));
    append_u32(out, group);

    for (const SobObjectSpec &spec : objects) {
        append_u32(out, spec.type);
        append_u32(out, spec.flags);
        append_u32(out, static_cast<std::uint32_t>(spec.gain));
        out.insert(out.end(), spec.unknown_low.begin(), spec.unknown_low.end());
        append_u32(out, static_cast<std::uint32_t>(spec.items.size() + spec.steps.size()));
        out.insert(out.end(), spec.unknown_high.begin(), spec.unknown_high.end());
        if ((spec.type & 1u) != 0u) {
            for (std::size_t i = 0; i < 64; ++i) {
                out.push_back(0);
            }
            write_f32_at(out, out.size() - 64 + 0x18, 1.0f);
            write_f32_at(out, out.size() - 64 + kSob3dMinDistance, spec.min_distance);
            write_f32_at(out, out.size() - 64 + kSob3dMaxDistance, spec.max_distance);
            write_f32_at(out, out.size() - 64 + kSob3dRolloff, spec.rolloff);
            write_u32_at(out, out.size() - 64 + 0x34, 360);
            write_u32_at(out, out.size() - 64 + 0x38, 360);
        }
        const std::uint32_t kind = spec.type & 0xffu;
        if (kind == 0u || kind == 1u || kind == 5u) {
            for (const SobSoundItemSpec &item : spec.items) {
                append_u32(out, item.loop_flag);
                append_u32(out, item.bank_slot);
                append_u32(out, item.sample_index);
                append_u32(out, static_cast<std::uint32_t>(item.level));
                append_u32(out, static_cast<std::uint32_t>(item.cents));
                append_u32(out, static_cast<std::uint32_t>(item.random_cents));
                append_u32(out, static_cast<std::uint32_t>(item.random_level));
            }
        } else {
            for (const SobStepSpec &step : spec.steps) {
                append_u32(out, step.flags);
                append_u32(out, step.sound_id);
                append_u32(out, step.object_index);
                append_f32(out, step.delay);
            }
        }
    }

    for (std::size_t i = 0; i < names.size(); ++i) {
        append_u32(out, static_cast<std::uint32_t>(i));
        append_u32(out, static_cast<std::uint32_t>(names[i].size()));
        out.insert(out.end(), names[i].begin(), names[i].end());
    }
    return out;
}

// Offset helpers for patching a built fixture.
constexpr std::size_t kSabSampleCountAt = 0x08;
constexpr std::size_t kSabAlignmentAt = 0x0C;
constexpr std::size_t kSabBlockCountAt = 0x10;
constexpr std::size_t kSabVersionAt = 0x04;
constexpr std::size_t kSobVersionAt = 0x04;
constexpr std::size_t kSobObjectCountAt = 0x08;

// First descriptor record offset in a built bank (header is 24 bytes).
constexpr std::size_t kFirstDescriptorAt = kSabHeaderBytes;

} // namespace

// --- CSW2 `.sab` parsing -------------------------------------------------------

TEST_CASE("CSW2: valid bank parses header, descriptors and payload spans", "[audio][csw2]") {
    const std::vector<SabDescSpec> specs = {
        {1, 1, 22050, 64, 0, 0},  // mono, 32 frames
        {1, 2, 44100, 400, 0, 0}, // stereo, 100 frames
        {1, 1, 8000, 32, 0, 0},   // mono, 16 frames
    };
    const Bytes bytes = make_sab(specs, kSabVersionA, 266, 32);
    const auto result = jc_parse_sab_bank(bytes, "TEST.sab");
    REQUIRE(result);

    const SabBank &bank = result.value();
    REQUIRE(bank.header.version == kSabVersionA);
    REQUIRE(bank.header.sample_count == 3);
    REQUIRE(bank.header.alignment == 32);
    REQUIRE(bank.header.bank_slot == 266);
    REQUIRE(bank.descriptors.size() == 3);
    REQUIRE(bank.provenance == JCProvenance::decoded);

    // Payload sits at file_size - block_count * alignment (docs section 9).
    const std::uint64_t expected_payload = bytes.size() - bank.header.block_count * 32;
    REQUIRE(bank.payload_offset() == expected_payload);
    REQUIRE(bank.payload_size() == bank.header.block_count * 32);
    REQUIRE(expected_payload == kSabHeaderBytes + 3 * kSabDescriptorBytes);

    // Descriptor field offsets: 28-byte stride, fields at +0x00..+0x18.
    REQUIRE(bank.descriptors[0].is_file == 1);
    REQUIRE(bank.descriptors[0].channels == 1);
    REQUIRE(bank.descriptors[0].rate == 22050);
    REQUIRE(bank.descriptors[0].data_bytes == 64);
    REQUIRE(bank.descriptors[0].loop_start == 0);
    REQUIRE(bank.descriptors[0].loop_end == 0);
    REQUIRE(bank.descriptors[0].data_offset == 0);
    REQUIRE(bank.descriptors[1].channels == 2);
    REQUIRE(bank.descriptors[1].rate == 44100);
    REQUIRE(bank.descriptors[1].data_bytes == 400);
    REQUIRE(bank.descriptors[1].data_offset == 64); // 64 is block-aligned already
    REQUIRE(bank.descriptors[2].rate == 8000);
    // Descriptor 1 ends at payload offset 64 + 400 = 464 -> next block 480.
    REQUIRE(bank.descriptors[2].data_offset == 480);

    // Mono vs stereo frame counts (S16LE: 2 bytes per frame per channel).
    REQUIRE(bank.descriptors[0].frame_count() == 32);
    REQUIRE(bank.descriptors[1].frame_count() == 100);
    REQUIRE(bank.descriptors[2].frame_count() == 16);

    // Payload spans alias the source bytes at payload_base + data_offset.
    const std::span<const std::uint8_t> span = bank.payload(0);
    REQUIRE(span.size() == 64);
    REQUIRE(span.data() == bytes.data() + expected_payload);
    for (std::size_t i = 0; i < span.size(); ++i) {
        REQUIRE(span[i] == sab_pattern(i));
    }
    const std::span<const std::uint8_t> stereo = bank.payload(1);
    REQUIRE(stereo.size() == 400);
    REQUIRE(stereo.data() == bytes.data() + expected_payload + 64);
    // Out-of-range index yields an empty span, never a fault.
    REQUIRE(bank.payload(99).empty());
}

TEST_CASE("CSW2: rejects bad magic and short input", "[audio][csw2]") {
    Bytes bytes = make_sab({{1, 1, 22050, 64, 0, 0}});
    bytes[0] = 'X'; // corrupt the magic
    auto result = jc_parse_sab_bank(bytes, "bad.sab");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 0);
    REQUIRE(result.error().source == "bad.sab");

    // Shorter than the 24-byte header.
    const Bytes truncated(bytes.begin(), bytes.begin() + 23);
    result = jc_parse_sab_bank(truncated);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Empty input.
    result = jc_parse_sab_bank({});
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CSW2: rejects unobserved versions, accepts both shipped words", "[audio][csw2]") {
    // The shipped banks carry exactly 0x02000010 (210 files) and
    // 0x02000012 (206 files); anything else is unsupported, not guessed.
    const Bytes version_b = make_sab({{1, 1, 22050, 32, 0, 0}}, kSabVersionB, 7);
    auto result = jc_parse_sab_bank(version_b);
    REQUIRE(result);
    REQUIRE(result.value().header.version == kSabVersionB);

    Bytes bytes = make_sab({{1, 1, 22050, 64, 0, 0}}, kSabVersionA);
    write_u32_at(bytes, kSabVersionAt, 0x02000011u); // unobserved revision
    result = jc_parse_sab_bank(bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
    REQUIRE(result.error().offset == kSabVersionAt);

    write_u32_at(bytes, kSabVersionAt, 0x10000002u); // big-endian misreading
    result = jc_parse_sab_bank(bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
}

TEST_CASE("CSW2: rejects truncated table and payload inconsistencies", "[audio][csw2]") {
    const Bytes valid = make_sab({{1, 1, 22050, 64, 0, 0}, {1, 2, 22050, 128, 0, 0}});

    // Chopping the end shrinks the file, so the descriptor table reaches
    // past the (recomputed) payload base.
    Bytes truncated(valid.begin(), valid.begin() + valid.size() - 10);
    auto result = jc_parse_sab_bank(truncated);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Sample data outside the payload region.
    Bytes outside = valid;
    write_u32_at(outside, kFirstDescriptorAt + kSabDescDataOffset, 100000);
    result = jc_parse_sab_bank(outside);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Descriptor table larger than the payload can hold: inflate the sample
    // count past what fits between header and payload.
    Bytes inflated = valid;
    write_u32_at(inflated, kSabSampleCountAt, 1000);
    result = jc_parse_sab_bank(inflated);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CSW2: rejects implausible caps and invalid geometry", "[audio][csw2]") {
    const Bytes valid = make_sab({{1, 1, 22050, 64, 0, 0}});

    // sample_count above the cap is rejected before any large allocation.
    Bytes capped = valid;
    write_u32_at(capped, kSabSampleCountAt, kSabMaxSampleCount + 1);
    auto result = jc_parse_sab_bank(capped);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Alignment must be non-zero and bounded.
    Bytes zero_alignment = valid;
    write_u32_at(zero_alignment, kSabAlignmentAt, 0);
    result = jc_parse_sab_bank(zero_alignment);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    Bytes huge_alignment = valid;
    write_u32_at(huge_alignment, kSabAlignmentAt, kSabMaxAlignment + 1);
    result = jc_parse_sab_bank(huge_alignment);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Payload beyond the file: block_count * alignment exceeds the input.
    Bytes beyond = valid;
    write_u32_at(beyond, kSabBlockCountAt, 100000);
    result = jc_parse_sab_bank(beyond);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CSW2: rejects bad channel counts and rates", "[audio][csw2]") {
    const Bytes valid = make_sab({{1, 1, 22050, 64, 0, 0}});

    // Zero channels: payload layout undefined.
    Bytes zero_channels = valid;
    write_u32_at(zero_channels, kFirstDescriptorAt + kSabDescChannels, 0);
    auto result = jc_parse_sab_bank(zero_channels);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Above stereo: shipped banks are mono/stereo only (docs section 9).
    Bytes quad = valid;
    write_u32_at(quad, kFirstDescriptorAt + kSabDescChannels, 4);
    result = jc_parse_sab_bank(quad);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);

    // Zero rate: duration undefined.
    Bytes zero_rate = valid;
    write_u32_at(zero_rate, kFirstDescriptorAt + kSabDescRate, 0);
    result = jc_parse_sab_bank(zero_rate);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Implausible rate above the sanity cap.
    Bytes absurd_rate = valid;
    write_u32_at(absurd_rate, kFirstDescriptorAt + kSabDescRate, kSabMaxRate + 1);
    result = jc_parse_sab_bank(absurd_rate);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
}

TEST_CASE("CSW2: rejects unaligned offsets and partial S16LE frames", "[audio][csw2]") {
    const Bytes valid = make_sab({{1, 1, 22050, 64, 0, 0}, {1, 2, 22050, 64, 0, 0}});

    // Payload offsets are block-aligned in every shipped bank.
    Bytes unaligned = valid;
    write_u32_at(unaligned, kFirstDescriptorAt + kSabDescDataOffset, 1);
    auto result = jc_parse_sab_bank(unaligned);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Odd data size for a mono sample: not a whole S16LE frame.
    Bytes partial = valid;
    write_u32_at(partial, kFirstDescriptorAt + kSabDescDataBytes, 3);
    result = jc_parse_sab_bank(partial);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Data size not a multiple of 2 * channels for stereo (66 % 4 != 0).
    Bytes partial_stereo = valid;
    write_u32_at(partial_stereo, kFirstDescriptorAt + kSabDescriptorBytes + kSabDescDataBytes, 66);
    result = jc_parse_sab_bank(partial_stereo);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CSW2: preserves raw is_file, loop points and shipped rate census", "[audio][csw2]") {
    // is_file and the loop points are preserved verbatim even when they
    // differ from the shipped census (is_file always 1, loops always 0).
    const std::vector<SabDescSpec> specs = {
        {0xdeadbeefu, 1, 22050, 32, 5, 100},
        {1, 1, 11025, 32, 0, 0},
        {1, 1, 16000, 32, 0, 0},
        {1, 1, 32000, 32, 0, 0},
        {1, 1, 44100, 32, 0, 0},
        {1, 1, 8000, 32, 0, 0},
    };
    const Bytes bytes = make_sab(specs);
    const auto result = jc_parse_sab_bank(bytes);
    REQUIRE(result);
    REQUIRE(result.value().descriptors[0].is_file == 0xdeadbeefu);
    REQUIRE(result.value().descriptors[0].loop_start == 5);
    REQUIRE(result.value().descriptors[0].loop_end == 100);
    // The six shipped rates (docs section 9 census) parse verbatim.
    const std::uint32_t expected_rates[] = {22050, 11025, 16000, 32000, 44100, 8000};
    for (std::size_t i = 0; i < 6; ++i) {
        REQUIRE(result.value().descriptors[i].rate == expected_rates[i]);
    }
}

TEST_CASE("CSW2: zero-sample bank parses with an empty payload", "[audio][csw2]") {
    const Bytes bytes = make_sab({});
    const auto result = jc_parse_sab_bank(bytes);
    REQUIRE(result);
    REQUIRE(result.value().header.sample_count == 0);
    REQUIRE(result.value().header.block_count == 0);
    REQUIRE(result.value().descriptors.empty());
    REQUIRE(result.value().payload_offset() == bytes.size());
    REQUIRE(result.value().payload_size() == 0);
}

// --- CTF2 `.sob` parsing -------------------------------------------------------

TEST_CASE("CTF2: valid file parses header, objects, items and names", "[audio][ctf2]") {
    const std::vector<SobObjectSpec> objects = {
        {0x100,
         0xffffffffu,
         0,
         {},
         {},
         10,
         100,
         1,
         {{0, 266, 0, 0, 0, 0, 0}},
         {}}, // simple, no 3D, loop flag 0
        {0x105, 0, -600, {}, {}, 10, 50, 1, {{1, 266, 1, -1200, 12, -50, 300}}, {}}, // simple + 3D,
                                                                                     // looping
    };
    const Bytes bytes = make_sob(objects, {"DOOR_O", "DOOR_C"});
    const auto result = jc_parse_sob_file(bytes, "DOOR_GARAGE.sob");
    REQUIRE(result);

    const SobFile &file = result.value();
    REQUIRE(file.header.version == kSobVersion);
    REQUIRE(file.header.object_count == 2);
    REQUIRE(file.header.group == 210);
    REQUIRE(file.provenance == JCProvenance::decoded);
    REQUIRE(file.objects.size() == 2);
    REQUIRE(file.names.size() == 2);
    REQUIRE(file.names[0] == "DOOR_O");
    REQUIRE(file.names[1] == "DOOR_C");

    // Object 0: type 0x100 (kind 0, high-byte category flag preserved raw),
    // no 3D block, one 28-byte sound item.
    const SobObject &simple = file.objects[0];
    REQUIRE(simple.type == 0x100);
    REQUIRE(simple.kind() == 0);
    REQUIRE(simple.is_playable());
    REQUIRE_FALSE(simple.is_sequence());
    REQUIRE_FALSE(simple.three_d.has_value());
    REQUIRE(simple.flags == 0xffffffffu);
    REQUIRE(simple.item_count == 1);
    REQUIRE(simple.sounds.size() == 1);
    REQUIRE(simple.sounds[0].loop_flag == 0);
    REQUIRE(simple.sounds[0].bank_slot == 266);
    REQUIRE(simple.sounds[0].sample_index == 0);
    // The 44-byte base record is preserved verbatim.
    REQUIRE(std::memcmp(simple.raw_base.data(), bytes.data() + kSobHeaderBytes,
                        kSobObjectBaseBytes) == 0);

    // Object 1: type 0x105 (kind 5 + 3D block), looping item with raw
    // level/cents/random fields and a raw negative gain.
    const SobObject &spatial = file.objects[1];
    REQUIRE(spatial.type == 0x105);
    REQUIRE(spatial.kind() == 5);
    REQUIRE(spatial.gain == -600);
    REQUIRE(spatial.three_d.has_value());
    REQUIRE(spatial.sounds.size() == 1);
    REQUIRE(spatial.sounds[0].loop_flag == 1);
    REQUIRE(spatial.sounds[0].level == -1200);
    REQUIRE(spatial.sounds[0].cents == 12);
    REQUIRE(spatial.sounds[0].random_cents == -50);
    REQUIRE(spatial.sounds[0].random_level == 300);
}

TEST_CASE("CTF2: object stride is 44 B + conditional 64 B 3D block + items", "[audio][ctf2]") {
    // One no-3D object, one 3D object, one sequence object; the parser must
    // walk exactly 44 + (type&1 ? 64 : 0) + item_count * item_size bytes.
    const std::vector<SobObjectSpec> objects = {
        {0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 5, 0}}, {}},
        {0x101, 0, 0, {}, {}, 20, 250, 1, {{0, 5, 1}}, {}},
        {0x8, 0, 0, {}, {}, 0, 0, 0, {}, {{0, 3, 1, 0.412f}}},
    };
    const Bytes bytes = make_sob(objects, {"A", "B", "SEQ"});
    const auto result = jc_parse_sob_file(bytes);
    REQUIRE(result);
    REQUIRE(result.value().objects.size() == 3);

    // Sizes: object 0 = 44 + 0 + 28; object 1 = 44 + 64 + 28; object 2 =
    // 44 + 0 + 16. Names follow immediately after the last item.
    const std::size_t size0 = kSobHeaderBytes;
    const std::size_t size1 = size0 + kSobObjectBaseBytes + kSobSoundItemBytes;
    const std::size_t size2 =
        size1 + kSobObjectBaseBytes + kSobThreeDBlockBytes + kSobSoundItemBytes;
    const std::size_t size3 = size2 + kSobObjectBaseBytes + kSobSequenceItemBytes;
    // Patch the first name index to a sentinel and confirm the parser finds
    // the name table exactly at size3 (a wrong stride would misread it).
    Bytes patched = bytes;
    write_u32_at(patched, size3, 77);
    auto bad = jc_parse_sob_file(patched);
    REQUIRE_FALSE(bad);
    REQUIRE(bad.error().code == JCErrorCode::malformed); // index 77 not sequential

    auto good = jc_parse_sob_file(bytes);
    REQUIRE(good);
    REQUIRE(good.value().names.size() == 3);
    REQUIRE(good.value().names[0] == "A");
    REQUIRE(good.value().names[2] == "SEQ");

    // The 3D object's block carries the shipped distance pattern.
    REQUIRE(good.value().objects[1].three_d.has_value());
    REQUIRE(good.value().objects[1].three_d->min_distance == 20.0f);
    REQUIRE(good.value().objects[1].three_d->max_distance == 250.0f);
    REQUIRE(good.value().objects[1].three_d->rolloff == 1.0f);
    // Unknown base bytes are preserved.
    REQUIRE(good.value().objects[0].raw_base[0x0C] == 0);
    REQUIRE(good.value().objects[0].raw_base[0x24] == 0);
}

TEST_CASE("CTF2: 3D block min/max/rolloff pins the shipped 10/100/1 and 10/50/1 cases",
          "[audio][ctf2]") {
    // docs section 9: "3D block min/max/rolloff is 10/100/1 (vehicle doors
    // 10/50/1)". The floats sit at block +0x1C/+0x24/+0x28.
    const std::vector<SobObjectSpec> objects = {
        {0x105, 0, 0, {}, {}, 10.0f, 100.0f, 1.0f, {{0, 266, 0}}, {}},
        {0x105, 0, 0, {}, {}, 10.0f, 50.0f, 1.0f, {{0, 266, 1}}, {}},
    };
    const Bytes bytes = make_sob(objects, {"A", "B"});
    const auto result = jc_parse_sob_file(bytes);
    REQUIRE(result);
    REQUIRE(result.value().objects[0].three_d->min_distance == 10.0f);
    REQUIRE(result.value().objects[0].three_d->max_distance == 100.0f);
    REQUIRE(result.value().objects[0].three_d->rolloff == 1.0f);
    REQUIRE(result.value().objects[1].three_d->min_distance == 10.0f);
    REQUIRE(result.value().objects[1].three_d->max_distance == 50.0f);
    REQUIRE(result.value().objects[1].three_d->rolloff == 1.0f);
    // The raw 64-byte block is preserved, including the shipped +0x18 = 1.0
    // pattern and the zero positions.
    const SobThreeDBlock &block = *result.value().objects[0].three_d;
    float pattern = 0.0f;
    std::memcpy(&pattern, block.raw.data() + 0x18, sizeof(pattern));
    REQUIRE(pattern == 1.0f);
    for (std::size_t i = 0; i < 0x18; ++i) {
        REQUIRE(block.raw[i] == 0); // positions are zero (the game places them)
    }
}

TEST_CASE("CTF2: sequence items are 16 B {flags, sound_id, object_index, delay}", "[audio][ctf2]") {
    // docs section 9: absolute delays; the shipped WEAPON_RIFLE_ASSAULT
    // sequence steps sit at 0.000/0.412/0.744 s (RA/RB/RC).
    const std::vector<SobObjectSpec> objects = {
        {0x8,
         0,
         0,
         {},
         {},
         0,
         0,
         0,
         {},
         {{0, 12, 1, 0.0f}, {0, 13, 2, 0.412f}, {0, 14, 3, 0.744f}}},
        {0x5, 0, 0, {}, {}, 10, 100, 1, {{0, 266, 0}}, {}}, // referenced simple
        {0x5, 0, 0, {}, {}, 10, 100, 1, {{0, 266, 1}}, {}},
        {0x5, 0, 0, {}, {}, 10, 100, 1, {{1, 266, 2}}, {}},
    };
    const Bytes bytes = make_sob(objects, {"SEQ", "RA", "RB", "RC"});
    const auto result = jc_parse_sob_file(bytes);
    REQUIRE(result);
    REQUIRE(result.value().objects.size() == 4);

    const SobObject &sequence = result.value().objects[0];
    REQUIRE(sequence.is_sequence());
    REQUIRE_FALSE(sequence.is_playable());
    REQUIRE(sequence.kind() == 8);
    REQUIRE(sequence.sounds.empty());
    REQUIRE(sequence.sequence.size() == 3);
    REQUIRE(sequence.sequence[0].flags == 0);
    REQUIRE(sequence.sequence[0].sound_id == 12);
    REQUIRE(sequence.sequence[0].object_index == 1);
    REQUIRE(sequence.sequence[0].delay_seconds == 0.0f);
    REQUIRE(sequence.sequence[1].sound_id == 13);
    REQUIRE(sequence.sequence[1].object_index == 2);
    REQUIRE(sequence.sequence[1].delay_seconds == 0.412f);
    REQUIRE(sequence.sequence[2].sound_id == 14);
    REQUIRE(sequence.sequence[2].object_index == 3);
    REQUIRE(sequence.sequence[2].delay_seconds == 0.744f);

    // Type 9 is the shipped 3D sequence (Vehicle/SEVE.sob).
    const std::vector<SobObjectSpec> type9 = {
        {0x9, 0, 0, {}, {}, 10, 100, 1, {}, {{0, 0, 0, 0.0f}}},
    };
    const Bytes bytes9 = make_sob(type9, {"SEQ3D"});
    const auto result9 = jc_parse_sob_file(bytes9);
    REQUIRE(result9);
    REQUIRE(result9.value().objects[0].kind() == 9);
    REQUIRE(result9.value().objects[0].is_sequence());
    REQUIRE(result9.value().objects[0].three_d.has_value());
}

TEST_CASE("CTF2: rejects bad magic, short header and unobserved versions", "[audio][ctf2]") {
    Bytes bytes = make_sob({{0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}}}, {"A"});
    bytes[0] = 'X';
    auto result = jc_parse_sob_file(bytes, "bad.sob");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().source == "bad.sob");

    const Bytes truncated(bytes.begin(), bytes.begin() + 15);
    result = jc_parse_sob_file(truncated);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    result = jc_parse_sob_file({});
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    bytes = make_sob({{0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}}}, {"A"});
    write_u32_at(bytes, kSobVersionAt, 0x02000100u);
    result = jc_parse_sob_file(bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
    REQUIRE(result.error().offset == kSobVersionAt);

    write_u32_at(bytes, kSobVersionAt, 0x01000102u); // big-endian misreading
    result = jc_parse_sob_file(bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
}

TEST_CASE("CTF2: rejects truncated bases, 3D blocks, items and names", "[audio][ctf2]") {
    // A file with a no-3D object, a 3D object and a trailing name table:
    // header 16 + obj0 (44+28) + obj1 (44+64+28) + names (8+1) + (8+1).
    const std::vector<SobObjectSpec> objects = {
        {0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}},
        {0x105, 0, 0, {}, {}, 10, 100, 1, {{0, 266, 1}}, {}},
    };
    const Bytes valid = make_sob(objects, {"A", "B"});

    // Layout anchors: object 1's base starts after the header and object 0.
    const std::size_t obj1_base = kSobHeaderBytes + kSobObjectBaseBytes + kSobSoundItemBytes;
    const std::size_t obj1_3d = obj1_base + kSobObjectBaseBytes;
    const std::size_t obj1_items = obj1_3d + kSobThreeDBlockBytes;
    const std::size_t names_at = obj1_items + kSobSoundItemBytes; // two names "A","B"
    REQUIRE(valid.size() == names_at + 2 * (8 + 1));

    // Truncated object base: chop inside object 1's 44-byte base.
    Bytes short_base(valid.begin(), valid.begin() + obj1_base + 30);
    auto result = jc_parse_sob_file(short_base);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Truncated 3D block: chop inside the 64-byte block.
    Bytes short_3d(valid.begin(), valid.begin() + obj1_3d + 16);
    result = jc_parse_sob_file(short_3d);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Truncated item array: chop inside the 3D object's item.
    Bytes short_items(valid.begin(), valid.begin() + obj1_items + 10);
    result = jc_parse_sob_file(short_items);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Truncated name record header: chop inside the first name's {index,len}.
    Bytes short_name_record(valid.begin(), valid.begin() + names_at + 6);
    result = jc_parse_sob_file(short_name_record);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Truncated name bytes: chop inside the second name's bytes.
    Bytes short_name_bytes(valid.begin(), valid.begin() + valid.size() - 1);
    result = jc_parse_sob_file(short_name_bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CTF2: rejects invalid name tables", "[audio][ctf2]") {
    const std::vector<SobObjectSpec> objects = {
        {0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}},
        {0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 1}}, {}},
    };
    const Bytes valid = make_sob(objects, {"A", "B"});

    // Non-sequential name index: the first name record starts right after
    // the objects, which take 2 * (44 + 28) bytes after the header.
    Bytes bad_index = valid;
    const std::size_t first_name_at =
        kSobHeaderBytes + 2 * (kSobObjectBaseBytes + kSobSoundItemBytes);
    write_u32_at(bad_index, first_name_at, 1);
    auto result = jc_parse_sob_file(bad_index);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Missing coverage: drop the last name record.
    const Bytes missing = make_sob(objects, {"A"});
    result = jc_parse_sob_file(missing);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Extra record: one name per object plus a stray record.
    const Bytes extra = make_sob(objects, {"A", "B", "C"});
    result = jc_parse_sob_file(extra);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Name length above the cap.
    const std::string long_name(kSobMaxNameLength + 1, 'x');
    const Bytes huge_name = make_sob(objects, {long_name, "B"});
    result = jc_parse_sob_file(huge_name);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CTF2: rejects invalid 3D distances and sequence references", "[audio][ctf2]") {
    // min must be positive.
    Bytes zero_min =
        make_sob({{0x105, 0, 0, {}, {}, 0.0f, 100.0f, 1.0f, {{0, 266, 0}}, {}}}, {"A"});
    auto result = jc_parse_sob_file(zero_min);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // max must be >= min.
    Bytes inverted =
        make_sob({{0x105, 0, 0, {}, {}, 100.0f, 10.0f, 1.0f, {{0, 266, 0}}, {}}}, {"A"});
    result = jc_parse_sob_file(inverted);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // NaN rolloff.
    Bytes nan_rolloff =
        make_sob({{0x105, 0, 0, {}, {}, 10.0f, 100.0f, 1.0f, {{0, 266, 0}}, {}}}, {"A"});
    const std::size_t block_at = kSobHeaderBytes + kSobObjectBaseBytes;
    write_f32_at(nan_rolloff, block_at + kSob3dRolloff, std::numeric_limits<float>::quiet_NaN());
    result = jc_parse_sob_file(nan_rolloff);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Sequence step referencing an object outside the bank.
    const std::vector<SobObjectSpec> objects = {
        {0x8, 0, 0, {}, {}, 0, 0, 0, {}, {{0, 0, 9, 0.0f}}}, // object_index 9 >= 1
    };
    const Bytes oob = make_sob(objects, {"SEQ"});
    result = jc_parse_sob_file(oob);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Negative sequence delay.
    const std::vector<SobObjectSpec> negative = {
        {0x8, 0, 0, {}, {}, 0, 0, 0, {}, {{0, 0, 0, -1.0f}}},
    };
    const Bytes negative_bytes = make_sob(negative, {"SEQ"});
    result = jc_parse_sob_file(negative_bytes);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // Non-finite sequence delay.
    Bytes nan_delay = make_sob(negative, {"SEQ"});
    const std::size_t step_at = kSobHeaderBytes + kSobObjectBaseBytes + 0x0C;
    write_f32_at(nan_delay, step_at, std::numeric_limits<float>::quiet_NaN());
    result = jc_parse_sob_file(nan_delay);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("CTF2: types 32/65 are absent, unverified and rejected — not invented", "[audio][ctf2]") {
    // docs sections 9 and 12 item 17: types 32/65 (matrices) are not present
    // in the shipped banks; no layout for them is invented. The parser must
    // reject them instead of guessing an item layout.
    for (const std::uint32_t type : {32u, 65u}) {
        const std::vector<SobObjectSpec> objects = {
            {type, 0, 0, {}, {}, 10, 100, 1, {{0, 266, 0}}, {}},
        };
        const Bytes bytes = make_sob(objects, {"MATRIX"});
        const auto result = jc_parse_sob_file(bytes);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::unsupported);
        REQUIRE(result.error().reason.find("unsupported object kind") != std::string::npos);
    }
    // Other unobserved kinds are rejected the same way.
    const Bytes seven = make_sob({{0x7, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}}}, {"X"});
    auto result = jc_parse_sob_file(seven);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
}

TEST_CASE("CTF2: preserves raw type high byte, flags, gain, group and unknown bytes",
          "[audio][ctf2]") {
    // The high byte of type is an unverified category flag (observed 0..3 in
    // the shipped banks): the raw word is preserved and the kind is the low
    // byte. Unknown base bytes are preserved verbatim.
    std::array<std::uint8_t, 20> unknown_low{};
    unknown_low[0] = 0xab;
    unknown_low[19] = 0xcd;
    std::array<std::uint8_t, 8> unknown_high{};
    unknown_high[0] = 0x11;
    const std::vector<SobObjectSpec> objects = {
        {0x305, 0x3, -10000, unknown_low, unknown_high, 10, 50, 1, {{0, 266, 0}}, {}},
    };
    const Bytes bytes = make_sob(objects, {"VEH_DOOR"}, kSobVersion, 217);
    const auto result = jc_parse_sob_file(bytes);
    REQUIRE(result);
    const SobObject &object = result.value().objects[0];
    REQUIRE(object.type == 0x305);
    REQUIRE(object.kind() == 5);
    REQUIRE(object.is_playable());
    REQUIRE(object.flags == 0x3);
    REQUIRE(object.gain == -10000);
    REQUIRE(object.raw_base[0x0C] == 0xab);
    REQUIRE(object.raw_base[0x1F] == 0xcd);
    REQUIRE(object.raw_base[0x24] == 0x11);
    REQUIRE(result.value().header.group == 217);
}

TEST_CASE("CTF2: rejects implausible caps", "[audio][ctf2]") {
    const Bytes valid = make_sob({{0x0, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}}, {}}}, {"A"});

    // object_count above the cap.
    Bytes many_objects = valid;
    write_u32_at(many_objects, kSobObjectCountAt, kSobMaxObjectCount + 1);
    auto result = jc_parse_sob_file(many_objects);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);

    // item_count above the cap (patched into the object base at +0x20).
    Bytes many_items = valid;
    write_u32_at(many_items, kSobHeaderBytes + 0x20, kSobMaxItemCount + 1);
    result = jc_parse_sob_file(many_items);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

// --- Bank-slot resolution ------------------------------------------------------

TEST_CASE("resolution: bank slot, never filename, decides the candidate banks",
          "[audio][resolve]") {
    // docs section 9: "Resolve by bank slot, not filename (DLG_M25.sob ->
    // English DLG_ENG_M25.sab, slot 266)". The SabBank model carries no
    // filename at all, so resolution cannot depend on one. Shipped slots are
    // shared across languages, so a slot may match several banks.
    const std::vector<SobObjectSpec> objects = {
        {0x100, 0, 0, {}, {}, 0, 0, 0, {{0, 266, 0}, {0, 266, 2}}, {}},
        {0x100, 0, 0, {}, {}, 0, 0, 0, {{0, 7, 0}, {0, 99, 0}, {0, 266, 5}}, {}},
        {0x8, 0, 0, {}, {}, 0, 0, 0, {}, {{0, 0, 0, 0.0f}}}, // sequence: skipped
    };
    const Bytes sob_bytes = make_sob(objects, {"A", "B", "SEQ"});
    auto sob_result = jc_parse_sob_file(sob_bytes);
    REQUIRE(sob_result);

    // Three banks: two share slot 266 (like the five language banks), one
    // carries slot 7. File names are irrelevant to the parser.
    const Bytes sab_a =
        make_sab({{1, 1, 22050, 32, 0, 0}, {1, 1, 22050, 32, 0, 0}, {1, 1, 22050, 32, 0, 0}},
                 kSabVersionA, 266);
    const Bytes sab_b =
        make_sab({{1, 1, 22050, 32, 0, 0}, {1, 1, 22050, 32, 0, 0}, {1, 1, 22050, 32, 0, 0}},
                 kSabVersionA, 266);
    const Bytes sab_c = make_sab({{1, 1, 22050, 32, 0, 0}}, kSabVersionA, 7);
    auto bank_a = jc_parse_sab_bank(sab_a, "DLG_ENG_M25.sab");
    auto bank_b = jc_parse_sab_bank(sab_b, "DLG_FRE_M25.sab");
    auto bank_c = jc_parse_sab_bank(sab_c, "OTHER.sab");
    REQUIRE(bank_a);
    REQUIRE(bank_b);
    REQUIRE(bank_c);
    const std::vector<SabBank> banks = {bank_a.value(), bank_b.value(), bank_c.value()};

    const std::vector<JCResolvedSound> resolved = jc_resolve_sob_sounds(sob_result.value(), banks);

    // Object 0 has two items; object 1 has three; the sequence object is
    // skipped (it carries no bank-slot references).
    REQUIRE(resolved.size() == 5);

    // Slot 266 with sample 0: both slot-266 banks qualify, in input order.
    REQUIRE(resolved[0].object_index == 0);
    REQUIRE(resolved[0].item_index == 0);
    REQUIRE(resolved[0].bank_slot == 266);
    REQUIRE(resolved[0].sample_index == 0);
    REQUIRE(resolved[0].status == JCResolveStatus::ambiguous);
    REQUIRE(resolved[0].candidate_banks == std::vector<std::size_t>({0, 1}));

    // Slot 266, sample 2: still in range for both.
    REQUIRE(resolved[1].status == JCResolveStatus::ambiguous);
    REQUIRE(resolved[1].candidate_banks == std::vector<std::size_t>({0, 1}));

    // Slot 7, sample 0: exactly one candidate.
    REQUIRE(resolved[2].bank_slot == 7);
    REQUIRE(resolved[2].status == JCResolveStatus::resolved);
    REQUIRE(resolved[2].candidate_banks == std::vector<std::size_t>({2}));

    // Slot 99: no bank carries it.
    REQUIRE(resolved[3].bank_slot == 99);
    REQUIRE(resolved[3].status == JCResolveStatus::unresolved);
    REQUIRE(resolved[3].candidate_banks.empty());

    // Slot 266 but sample 5: out of range for every slot-266 bank.
    REQUIRE(resolved[4].bank_slot == 266);
    REQUIRE(resolved[4].sample_index == 5);
    REQUIRE(resolved[4].status == JCResolveStatus::unresolved);
    REQUIRE(resolved[4].candidate_banks.empty());
}

// --- Optional corpus gate (opt-in via JC_GAME_ROOT) -----------------------------

TEST_CASE("corpus: audio gate parses every shipped .sab/.sob when JC_GAME_ROOT is set",
          "[audio][corpus]") {
    // Reference targets: docs/decoding-reference.md sections 9 and 10.
    constexpr std::uint64_t kReferenceSabFiles = 416;
    constexpr std::uint64_t kReferenceSabBytes = 2308183936ull;
    constexpr std::uint64_t kReferenceSobFiles = 219;
    constexpr std::uint64_t kReferenceSobBytes = 299653ull;
    constexpr std::uint64_t kReferenceDescriptors = 8658;
    constexpr std::uint64_t kReferenceMono = 8475;
    constexpr std::uint64_t kReferenceStereo = 183;
    constexpr std::uint64_t kReferenceObjects = 2440;
    constexpr std::uint64_t kReferencePlayable = 2424;
    constexpr std::uint64_t kReferenceSequenceObjects = 16;

    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }

    std::filesystem::path dir(root);
    std::filesystem::path sfx;
    for (const char *candidate : {"game/PC/Sfx", "PC/Sfx", "Sfx"}) {
        const std::filesystem::path probe = dir / candidate;
        if (std::filesystem::is_directory(probe)) {
            sfx = probe;
            break;
        }
    }
    if (sfx.empty()) {
        INFO("skipped: no PC/Sfx (or Sfx) directory under " << dir);
        return;
    }
    INFO("game root: " << dir << " sfx: " << sfx);

    std::vector<std::filesystem::path> sab_paths;
    std::vector<std::filesystem::path> sob_paths;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(
             sfx, std::filesystem::directory_options::skip_permission_denied)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string extension = entry.path().extension().string();
        std::string lower = extension;
        for (char &c : lower) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (lower == ".sab") {
            sab_paths.push_back(entry.path());
        } else if (lower == ".sob") {
            sob_paths.push_back(entry.path());
        }
    }
    std::sort(sab_paths.begin(), sab_paths.end());
    std::sort(sob_paths.begin(), sob_paths.end());

    auto read_file = [](const std::filesystem::path &path) -> std::optional<Bytes> {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            return std::nullopt;
        }
        const std::uintmax_t size = std::filesystem::file_size(path);
        Bytes bytes(static_cast<std::size_t>(size));
        if (size != 0) {
            file.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size));
            if (file.gcount() != static_cast<std::streamsize>(size)) {
                return std::nullopt;
            }
        }
        return bytes;
    };

    // Parse every .sab bank. The payload is validated structurally (spans,
    // bounds, alignment) but not retained: only metadata survives, so the
    // gate never holds the 2.3 GB of PCM in memory (one file live at a
    // time, like the texture corpus gate).
    std::vector<SabBank> slim_banks;
    std::vector<std::string> slim_paths;
    std::uint64_t sab_file_count = 0;
    std::uint64_t sab_bytes_total = 0;
    std::uint64_t descriptor_total = 0;
    std::uint64_t mono = 0;
    std::uint64_t stereo = 0;
    std::uint64_t loop_nonzero = 0;
    std::uint64_t is_file_not_one = 0;
    std::uint64_t alignment_not_32 = 0;
    std::map<std::uint32_t, std::uint64_t> rates;
    std::map<std::uint32_t, std::uint64_t> sab_versions;
    std::vector<std::string> sab_failures;

    for (const std::filesystem::path &path : sab_paths) {
        auto bytes = read_file(path);
        if (!bytes) {
            sab_failures.push_back(path.string() + ": unreadable");
            continue;
        }
        ++sab_file_count;
        sab_bytes_total += bytes->size();
        auto parsed = jc_parse_sab_bank(*bytes, path.string());
        if (!parsed) {
            if (sab_failures.size() < 8) {
                sab_failures.push_back(path.string() + ": " + parsed.error().format());
            }
            continue;
        }
        ++sab_versions[parsed.value().header.version];
        if (parsed.value().header.alignment != 32) {
            ++alignment_not_32;
        }
        for (const SabDescriptor &descriptor : parsed.value().descriptors) {
            ++descriptor_total;
            if (descriptor.channels == 1) {
                ++mono;
            } else if (descriptor.channels == 2) {
                ++stereo;
            }
            ++rates[descriptor.rate];
            if (descriptor.loop_start != 0 || descriptor.loop_end != 0) {
                ++loop_nonzero;
            }
            if (descriptor.is_file != 1) {
                ++is_file_not_one;
            }
        }
        // Metadata-only copy for the resolution census: the structural
        // validation above already ran over the full payload spans.
        SabBank slim;
        slim.header = parsed.value().header;
        slim.descriptors = std::move(parsed.value().descriptors);
        slim.provenance = parsed.value().provenance;
        slim_paths.push_back(path.string());
        slim_banks.push_back(std::move(slim));
    }

    // Parse every .sob file and resolve all sound items by bank slot.
    std::map<std::string, SobFile> sob_files;
    std::uint64_t sob_file_count = 0;
    std::uint64_t sob_bytes_total = 0;
    std::uint64_t object_total = 0;
    std::uint64_t named_total = 0;
    std::uint64_t playable_total = 0;
    std::uint64_t sequence_total = 0;
    std::uint64_t kind8_total = 0;
    std::uint64_t kind9_total = 0;
    std::uint64_t threed_total = 0;
    std::uint64_t kind32_total = 0;
    std::uint64_t kind65_total = 0;
    std::uint64_t sound_item_total = 0;
    std::uint64_t unresolved = 0;
    std::uint64_t ambiguous = 0;
    std::uint64_t resolved_unique = 0;
    float min_delay = 0.0f;
    float max_delay = 0.0f;
    bool first_delay = true;
    std::vector<std::string> sob_failures;
    std::vector<std::string> dlg_m25_candidates;

    for (const std::filesystem::path &path : sob_paths) {
        auto bytes = read_file(path);
        if (!bytes) {
            sob_failures.push_back(path.string() + ": unreadable");
            continue;
        }
        ++sob_file_count;
        sob_bytes_total += bytes->size();
        auto parsed = jc_parse_sob_file(*bytes, path.string());
        if (!parsed) {
            if (sob_failures.size() < 8) {
                sob_failures.push_back(path.string() + ": " + parsed.error().format());
            }
            continue;
        }
        const std::string relative = std::filesystem::relative(path, sfx).generic_string();
        sob_files.emplace(relative, std::move(parsed.value()));
        const SobFile &file = sob_files.at(relative);
        object_total += file.objects.size();
        named_total += file.names.size();
        for (const SobObject &object : file.objects) {
            if (object.is_playable()) {
                ++playable_total;
            }
            if (object.is_sequence()) {
                ++sequence_total;
                if (object.kind() == 8) {
                    ++kind8_total;
                } else if (object.kind() == 9) {
                    ++kind9_total;
                }
                for (const SobSequenceStep &step : object.sequence) {
                    if (first_delay) {
                        min_delay = step.delay_seconds;
                        max_delay = step.delay_seconds;
                        first_delay = false;
                    }
                    min_delay = std::min(min_delay, step.delay_seconds);
                    max_delay = std::max(max_delay, step.delay_seconds);
                }
            }
            if (object.kind() == 32) {
                ++kind32_total;
            }
            if (object.kind() == 65) {
                ++kind65_total;
            }
            if (object.three_d.has_value()) {
                ++threed_total;
            }
        }
        const std::vector<JCResolvedSound> resolved = jc_resolve_sob_sounds(file, slim_banks);
        sound_item_total += resolved.size();
        for (const JCResolvedSound &entry : resolved) {
            switch (entry.status) {
            case JCResolveStatus::resolved:
                ++resolved_unique;
                break;
            case JCResolveStatus::ambiguous:
                ++ambiguous;
                break;
            case JCResolveStatus::unresolved:
                ++unresolved;
                break;
            }
            // docs section 9 example: DLG_M25.sob resolves through slot 266
            // to the English bank; the candidate set must contain it.
            if (relative == "Dialogue/DLG_M25.sob") {
                for (const std::size_t candidate : entry.candidate_banks) {
                    dlg_m25_candidates.push_back(slim_paths[candidate]);
                }
            }
        }
    }

    // Zero structural failures across the whole corpus.
    if (!sab_failures.empty()) {
        for (const std::string &failure : sab_failures) {
            INFO("sab failure: " << failure);
        }
    }
    if (!sob_failures.empty()) {
        for (const std::string &failure : sob_failures) {
            INFO("sob failure: " << failure);
        }
    }
    REQUIRE(sab_failures.empty());
    REQUIRE(sob_failures.empty());

    // Section 9/10 census.
    REQUIRE(sab_file_count == kReferenceSabFiles);
    REQUIRE(sob_file_count == kReferenceSobFiles);
    REQUIRE(sab_bytes_total == kReferenceSabBytes);
    REQUIRE(sob_bytes_total == kReferenceSobBytes);
    REQUIRE(descriptor_total == kReferenceDescriptors);
    REQUIRE(mono == kReferenceMono);
    REQUIRE(stereo == kReferenceStereo);
    REQUIRE(object_total == kReferenceObjects);
    REQUIRE(named_total == kReferenceObjects); // every shipped object is named
    REQUIRE(playable_total == kReferencePlayable);
    REQUIRE(sequence_total == kReferenceSequenceObjects);
    REQUIRE(kind8_total == 15);
    REQUIRE(kind9_total == 1);
    // Types 32/65 are absent from the shipped banks (docs section 9).
    REQUIRE(kind32_total == 0);
    REQUIRE(kind65_total == 0);
    // Descriptor census details (docs section 9).
    REQUIRE(alignment_not_32 == 0);
    REQUIRE(loop_nonzero == 0);
    REQUIRE(is_file_not_one == 0);
    REQUIRE(sab_versions.size() == 2);
    REQUIRE(sab_versions.count(kSabVersionA) == 1);
    REQUIRE(sab_versions.count(kSabVersionB) == 1);
    const std::map<std::uint32_t, std::uint64_t> expected_rates = {
        {8000, 3}, {11025, 21}, {16000, 9}, {22050, 8612}, {32000, 12}, {44100, 1},
    };
    if (rates != expected_rates) {
        for (const auto &[rate, count] : rates) {
            INFO("rate " << rate << " = " << count);
        }
    }
    REQUIRE(rates == expected_rates);

    // Every shipped sound item resolves to at least one bank by slot; the
    // shared language slots make ambiguity normal (measured: 1,685 of 2,872
    // items match several banks).
    REQUIRE(sound_item_total > 0);
    REQUIRE(unresolved == 0);
    REQUIRE(resolved_unique + ambiguous == sound_item_total);

    // Summary evidence for the report; attached before the remaining
    // assertions so it is visible in passing runs.
    INFO("sab files=" << sab_file_count << " bytes=" << sab_bytes_total
                      << " descriptors=" << descriptor_total << " mono=" << mono
                      << " stereo=" << stereo << " loop_nonzero=" << loop_nonzero);
    INFO("sab versions: v_a=" << sab_versions[kSabVersionA]
                              << " v_b=" << sab_versions[kSabVersionB]);
    INFO("sob files=" << sob_file_count << " bytes=" << sob_bytes_total
                      << " objects=" << object_total << " playable=" << playable_total
                      << " sequences=" << sequence_total << " kind8=" << kind8_total
                      << " kind9=" << kind9_total << " 3d_blocks=" << threed_total);
    INFO("sequence delay range: " << min_delay << ".." << max_delay);
    INFO("resolution: unique=" << resolved_unique << " ambiguous=" << ambiguous
                               << " unresolved=" << unresolved);

    // The docs section 9 example: DLG_M25.sob's items reference slot 266,
    // and the English DLG_ENG_M25.sab (slot 266) must be among the
    // candidates — resolved by slot, not filename.
    INFO("DLG_M25 slot-266 candidates=" << dlg_m25_candidates.size());
    REQUIRE_FALSE(dlg_m25_candidates.empty());
    bool english_found = false;
    for (const std::string &candidate : dlg_m25_candidates) {
        if (candidate.find("Dialogue/English/DLG_ENG_M25.sab") != std::string::npos) {
            english_found = true;
        }
    }
    REQUIRE(english_found);
}
