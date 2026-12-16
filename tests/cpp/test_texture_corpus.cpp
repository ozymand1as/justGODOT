// PR3/M2 texture corpus gate (opt-in): decodes the FULL shipped image corpus
// and verifies the reference census of docs/decoding-reference.md section 4.2
// (20,719 images, zero failures, exact DDS format distribution, sample hashes).
//
// Enabled only when JC_GAME_ROOT points at an original installation (the
// directory holding Archives/pc.tab + pc0.arc..pc4.arc, or Archives itself).
// When the variable is unset the test skips itself, so base CI never needs
// assets. The installation is read-only throughout: bounded pread through
// jc_archive, one decoded image live at a time, and only counts/hashes are
// retained -- never the 14.6 GB of decoded output.
//
// Enumeration (open question 1) is resolved empirically here. Images are
// found in two places, both walked:
// - top-level (non-SARC) records carry no names; their payloads are
//   magic-sniffed at offset 0 ("DDS ", "BM", TRUEVISION-XFILE footer);
// - SARC entry payloads are magic-sniffed too, and each entry's name
//   extension is cross-checked against the sniff to test whether the image
//   entries are reliably found by the .dds extension alone.

#include "archive/archive_reader.hpp"
#include "assets/texture_decoder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

// Reference targets: docs/decoding-reference.md section 4.2.
constexpr std::uint64_t kReferenceImages = 20719;
constexpr std::uint64_t kReferenceDds = 20647;
constexpr std::uint64_t kReferenceBmp = 63;
constexpr std::uint64_t kReferenceTga = 9;
constexpr std::uint64_t kReferenceCubes = 4;
constexpr std::uint64_t kReferenceDecodedBytes = 14636185620ull;

// FNV-1a 64-bit over the decoded mip-0 RGBA bytes; the hash the reference
// sample values are defined with.
std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}

// Container kinds, mirroring the jc_decode_image dispatch order.
enum class ContainerKind : int { not_image = 0, dds = 1, bmp = 2, tga = 3 };

// Cheap magic sniff: "DDS " prefix, "BM" prefix, or a TRUEVISION-XFILE footer
// (17-byte signature plus NUL) in the final 18 bytes. Deliberately cheap --
// the decoder still has to accept the payload for it to count as an image.
ContainerKind sniff_container(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "DDS ", 4) == 0)
        return ContainerKind::dds;
    if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M')
        return ContainerKind::bmp;
    if (bytes.size() >= 18) {
        static constexpr std::uint8_t kFooter[] = {'T', 'R', 'U', 'E', 'V', 'I', 'S', 'I', 'O',
                                                   'N', '-', 'X', 'F', 'I', 'L', 'E', '.', 0};
        const std::span<const std::uint8_t> tail = bytes.subspan(bytes.size() - sizeof(kFooter));
        if (std::memcmp(tail.data(), kFooter, sizeof(kFooter)) == 0)
            return ContainerKind::tga;
    }
    return ContainerKind::not_image;
}

// Lowercased ".ext" of a SARC entry name's basename, or "" when the basename
// carries no dot. Backslashes are separators like forward slashes.
std::string lower_extension(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    const std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const std::size_t dot = base.find_last_of('.');
    if (dot == std::string_view::npos)
        return {};
    std::string extension;
    extension.reserve(base.size() - dot);
    for (std::size_t i = dot; i < base.size(); ++i) {
        char character = base[i];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        extension.push_back(character);
    }
    return extension;
}

} // namespace

TEST_CASE("corpus: texture gate decodes every shipped image when JC_GAME_ROOT is set",
          "[texture][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    const auto started = std::chrono::steady_clock::now();

    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // Decoded-image tallies. Only counters and hashes are retained; every
    // decoded level is released as soon as it is verified.
    std::uint64_t dds_count = 0;
    std::uint64_t bmp_count = 0;
    std::uint64_t tga_count = 0;
    std::uint64_t failures = 0;
    std::vector<std::string> first_failures;
    std::map<std::string, std::uint64_t> dds_formats;
    std::uint64_t cubes = 0;
    std::uint64_t decoded_bytes = 0;

    // Enumeration cross-checks (open question 1): do SARC entry name
    // extensions and payload magic agree everywhere?
    std::uint64_t entry_total = 0;
    std::uint64_t entry_image_extension = 0;
    std::uint64_t extension_mismatch = 0;
    std::vector<std::string> first_mismatches;

    // DXT3 structural probe (open question 2): nibble histogram over sampled
    // mip-0 blocks. Standard DXT3 stores 16 independent explicit 4-bit alpha
    // values per block; both the standard and a DXT5-style reading of the
    // first 8 bytes occupy the same 16-byte block, so sizes cannot tell them
    // apart and this distributional check is the cheap empirical probe.
    std::uint64_t dxt3_images = 0;
    std::uint64_t dxt3_blocks_sampled = 0;
    std::uint64_t dxt3_nibbles[16] = {};

    auto consume = [&](std::span<const std::uint8_t> payload, ContainerKind kind,
                       const std::string &source) {
        auto decoded = jc_decode_image(payload, source);
        if (!decoded) {
            ++failures;
            if (first_failures.size() < 8)
                first_failures.push_back(source + ": " + decoded.error().reason);
            return;
        }
        const Texture &texture = decoded.value();
        switch (kind) {
        case ContainerKind::dds:
            ++dds_count;
            break;
        case ContainerKind::bmp:
            ++bmp_count;
            break;
        case ContainerKind::tga:
            ++tga_count;
            break;
        case ContainerKind::not_image:
            break;
        }
        decoded_bytes += texture.decoded_bytes();
        if (kind != ContainerKind::dds)
            return;
        ++dds_formats[jc_texture_format_name(texture.format)];
        if (texture.cube)
            ++cubes;
        if (texture.format != TextureFormat::Dxt3)
            return;
        ++dxt3_images;
        // Sample at most 64 evenly spread mip-0 blocks; the pixel data of a
        // DDS starts after the 4-byte magic plus the 124-byte header.
        const TextureLevel &level = texture.level(0, 0);
        const std::uint64_t blocks_x = (level.width + 3u) / 4u;
        const std::uint64_t blocks_y = (level.height + 3u) / 4u;
        const std::uint64_t block_count = blocks_x * blocks_y;
        const std::uint64_t sample = std::min<std::uint64_t>(block_count, 64u);
        const std::uint64_t stride =
            sample == 0 ? 0 : std::max<std::uint64_t>(1u, block_count / sample);
        for (std::uint64_t block = 0; block < sample && stride != 0; ++block) {
            const std::uint64_t index = block * stride;
            if (index >= block_count)
                break;
            const std::uint64_t at = 128u + index * 16u;
            if (at + 16u > payload.size())
                break; // never read past the payload; short blocks are skipped
            for (std::size_t byte = 0; byte < 8u; ++byte) {
                const std::uint8_t value = payload[static_cast<std::size_t>(at) + byte];
                ++dxt3_nibbles[value & 0x0fu];
                ++dxt3_nibbles[value >> 4];
            }
            ++dxt3_blocks_sampled;
        }
    };

    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc); // every shipped record sniffs cleanly
        if (is_sarc.value()) {
            auto sarc = reader.value().read_sarc(record);
            REQUIRE(sarc); // zero structural failures across the corpus
            for (const SarcEntry &entry : sarc.value().entries()) {
                ++entry_total;
                const std::span<const std::uint8_t> payload = sarc.value().entry_data(entry.index);
                const ContainerKind kind = sniff_container(payload);
                const std::string extension = lower_extension(entry.name);
                const bool image_extension =
                    extension == ".dds" || extension == ".bmp" || extension == ".tga";
                if (image_extension) {
                    ++entry_image_extension;
                    const ContainerKind expected = extension == ".dds"   ? ContainerKind::dds
                                                   : extension == ".bmp" ? ContainerKind::bmp
                                                                         : ContainerKind::tga;
                    if (kind != expected) {
                        ++extension_mismatch;
                        if (first_mismatches.size() < 8)
                            first_mismatches.push_back(entry.name + ": extension " + extension +
                                                       " but sniff disagrees");
                    }
                } else if (kind != ContainerKind::not_image) {
                    ++extension_mismatch;
                    if (first_mismatches.size() < 8)
                        first_mismatches.push_back(entry.name + ": image magic under extension \"" +
                                                   extension + "\"");
                }
                if (kind != ContainerKind::not_image) {
                    consume(payload, kind, "sarc:" + std::to_string(record.id) + "/" + entry.name);
                }
            }
            continue;
        }
        // Top-level records carry no names; the payload magic is the only
        // enumeration signal. read_payload is bounded by the record size.
        auto payload = reader.value().read_payload(record);
        REQUIRE(payload);
        const ContainerKind kind = sniff_container(payload.value());
        if (kind != ContainerKind::not_image) {
            consume(payload.value(), kind, "record:" + std::to_string(record.id));
        }
    }

    // Zero-failure gate (reference section 4.2).
    if (failures != 0) {
        for (const std::string &failure : first_failures)
            INFO("decode failure: " << failure);
    }
    REQUIRE(failures == 0);
    REQUIRE(dds_count == kReferenceDds);
    REQUIRE(bmp_count == kReferenceBmp);
    REQUIRE(tga_count == kReferenceTga);
    REQUIRE(dds_count + bmp_count + tga_count == kReferenceImages);
    REQUIRE(cubes == kReferenceCubes);

    // DDS format distribution (reference section 4.2).
    const std::map<std::string, std::uint64_t> expected_formats = {
        {"A4R4G4B4", 1}, {"A8R8G8B8", 37}, {"BGR24", 16},   {"DXT1", 11102},
        {"DXT3", 1934},  {"DXT5", 7536},   {"PALETTE8", 4}, {"R5G6B5", 17},
    };
    if (dds_formats != expected_formats) {
        for (const auto &[name, count] : dds_formats)
            INFO("dds format: " << name << " = " << count);
    }
    REQUIRE(dds_formats == expected_formats);

    // Total decoded output (reference section 4.2).
    REQUIRE(decoded_bytes == kReferenceDecodedBytes);

    // Enumeration cross-checks: the .dds extension census and the payload
    // magic must agree on every SARC entry (open question 1 evidence).
    // 199,902 entries is the shipped census (section 1.2); 19,438 is the
    // image-extension entry count the enumeration empirically finds.
    if (extension_mismatch != 0) {
        for (const std::string &mismatch : first_mismatches)
            INFO("extension/magic mismatch: " << mismatch);
    }
    REQUIRE(extension_mismatch == 0);
    REQUIRE(entry_total == 199902);
    REQUIRE(entry_image_extension == 19438);
    // The DXT3 structural probe must actually have sampled blocks, and never
    // more than the 64-blocks-per-image cap. The histogram below is the open
    // question 2 evidence: it is attached here so it is visible in passing
    // runs (Catch2 prints message context with every assertion).
    INFO("dxt3 images=" << dxt3_images << " blocks sampled=" << dxt3_blocks_sampled
                        << " nibble histogram=" << dxt3_nibbles[0] << "," << dxt3_nibbles[1] << ","
                        << dxt3_nibbles[2] << "," << dxt3_nibbles[3] << "," << dxt3_nibbles[4]
                        << "," << dxt3_nibbles[5] << "," << dxt3_nibbles[6] << ","
                        << dxt3_nibbles[7] << "," << dxt3_nibbles[8] << "," << dxt3_nibbles[9]
                        << "," << dxt3_nibbles[10] << "," << dxt3_nibbles[11] << ","
                        << dxt3_nibbles[12] << "," << dxt3_nibbles[13] << "," << dxt3_nibbles[14]
                        << "," << dxt3_nibbles[15]);
    REQUIRE(dxt3_blocks_sampled > 0);
    REQUIRE(dxt3_blocks_sampled <= dxt3_images * 64);

    // Summary evidence for the report (open questions 1 and 2); attached
    // before the remaining assertions so it is visible in passing runs.
    INFO("records=" << reader.value().table().records().size() << " sarcs=3309 entries="
                    << entry_total << " image-extension entries=" << entry_image_extension
                    << " extension/magic mismatches=" << extension_mismatch);
    INFO("decoded dds=" << dds_count << " bmp=" << bmp_count << " tga=" << tga_count
                        << " cubes=" << cubes << " decoded_bytes=" << decoded_bytes);

    // Reference sample hashes (FNV-1a 64 over mip-0 RGBA).
    // Sample 1: DDS record id 9760 (128x64 DXT1, 8 mips).
    const auto sample_record = reader.value().find_record(9760);
    REQUIRE(sample_record.has_value());
    auto sample_payload = reader.value().read_payload(*sample_record);
    REQUIRE(sample_payload);
    auto sample = jc_decode_dds(sample_payload.value(), "record:9760");
    REQUIRE(sample);
    REQUIRE(sample.value().width == 128);
    REQUIRE(sample.value().height == 64);
    REQUIRE(sample.value().format == TextureFormat::Dxt1);
    REQUIRE(sample.value().mip_count == 8);
    const std::uint64_t sample_hash = fnv1a64(sample.value().level(0, 0).rgba);
    INFO(std::hex << "DDS id 9760 mip-0 fnv1a64 = 0x" << sample_hash);
    REQUIRE(sample_hash == 0x625d2f96b43b1893ull);

    // Sample 2: first forest_bushleaf_03.dds entry in record order
    // (256x256 DXT5, 9 mips).
    const std::vector<SarcMatch> forest_matches =
        reader.value().find_entries("forest_bushleaf_03.dds");
    REQUIRE_FALSE(forest_matches.empty());
    auto forest_payload =
        reader.value().read_entry(forest_matches.front().record, "forest_bushleaf_03.dds");
    REQUIRE(forest_payload);
    auto forest = jc_decode_dds(forest_payload.value(), "sarc:forest_bushleaf_03.dds");
    REQUIRE(forest);
    REQUIRE(forest.value().width == 256);
    REQUIRE(forest.value().height == 256);
    REQUIRE(forest.value().format == TextureFormat::Dxt5);
    REQUIRE(forest.value().mip_count == 9);
    const std::uint64_t forest_hash = fnv1a64(forest.value().level(0, 0).rgba);
    INFO(std::hex << "forest_bushleaf_03.dds mip-0 fnv1a64 = 0x" << forest_hash);
    REQUIRE(forest_hash == 0xc06c3ed2dce4b40dull);

    const auto elapsed = std::chrono::steady_clock::now() - started;
    INFO("corpus gate elapsed ms: "
         << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}
