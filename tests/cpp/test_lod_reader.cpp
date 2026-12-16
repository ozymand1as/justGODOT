// `.lod` model-descriptor reader tests: synthetic byte fixtures only, so the
// suite is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md section 2.3. The optional full-corpus check is an
// opt-in TEST_CASE at the bottom that skips itself when JC_GAME_ROOT is unset.
#include "archive/archive_reader.hpp"
#include "assets/lod_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes from_text(std::string_view text) {
    Bytes bytes;
    bytes.reserve(text.size());
    for (const char character : text)
        bytes.push_back(static_cast<std::uint8_t>(character));
    return bytes;
}

// Byte-exact fixture builder for inputs containing NUL bytes (a string_view
// built from a string literal would truncate at the first NUL).
Bytes from_bytes(std::initializer_list<std::uint8_t> values) {
    return Bytes(values);
}

} // namespace

TEST_CASE("lod: LF line endings produce ordered levels") {
    const Bytes bytes = from_text("alpha.rbm\nbeta.rbm\ngamma.rbm\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    const LodFile &file = result.value();
    REQUIRE(file.provenance == JCProvenance::decoded);
    REQUIRE(file.levels.size() == 3);
    REQUIRE_FALSE(file.levels[0].placeholder);
    REQUIRE(file.levels[0].reference == "alpha.rbm");
    REQUIRE(file.levels[1].reference == "beta.rbm");
    REQUIRE(file.levels[2].reference == "gamma.rbm");
    REQUIRE_FALSE(file.trailing_value.has_value());
    REQUIRE(file.padding_bytes == 0);
}

TEST_CASE("lod: CRLF line endings are accepted and carriage returns stripped") {
    const Bytes bytes = from_text("one.rbm\r\ntwo.rbm\r\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    REQUIRE(result.value().levels.size() == 2);
    REQUIRE(result.value().levels[0].reference == "one.rbm");
    REQUIRE(result.value().levels[1].reference == "two.rbm");
}

TEST_CASE("lod: trailing NUL padding is counted, not content") {
    Bytes bytes = from_text("mesh.rbm\n");
    bytes.push_back(0);
    bytes.push_back(0);
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    REQUIRE(result.value().levels.size() == 1);
    REQUIRE(result.value().levels[0].reference == "mesh.rbm");
    REQUIRE(result.value().padding_bytes == 2);
}

TEST_CASE("lod: '-' lines are placeholders, paths are mesh references") {
    const Bytes bytes = from_text("-\nreal.rbm\n-\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    const LodFile &file = result.value();
    REQUIRE(file.levels.size() == 3);
    REQUIRE(file.levels[0].placeholder);
    REQUIRE(file.levels[0].reference.empty());
    REQUIRE_FALSE(file.levels[1].placeholder);
    REQUIRE(file.levels[1].reference == "real.rbm");
    REQUIRE(file.levels[2].placeholder);
}

TEST_CASE("lod: optional final float is preserved raw and is not a level") {
    const Bytes bytes = from_text("a.rbm\nb.rbm\n0.2\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    const LodFile &file = result.value();
    REQUIRE(file.levels.size() == 2);
    REQUIRE(file.levels[0].reference == "a.rbm");
    REQUIRE(file.levels[1].reference == "b.rbm");
    REQUIRE(file.trailing_value.has_value());
    REQUIRE(file.trailing_value.value() == 0.2f);
}

TEST_CASE("lod: final float 1.0 is preserved") {
    const Bytes bytes = from_text("only.rbm\n1.0\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    REQUIRE(result.value().levels.size() == 1);
    REQUIRE(result.value().trailing_value.has_value());
    REQUIRE(result.value().trailing_value.value() == 1.0f);
}

TEST_CASE("lod: empty, padding-only and float-only content parse with zero levels") {
    SECTION("empty input") {
        auto result = jc_parse_lod({}, "synthetic");
        REQUIRE(result);
        REQUIRE(result.value().levels.empty());
        REQUIRE_FALSE(result.value().trailing_value.has_value());
        REQUIRE(result.value().padding_bytes == 0);
    }
    SECTION("all-NUL padding") {
        const Bytes bytes = from_bytes({0x00, 0x00, 0x00});
        auto result = jc_parse_lod(bytes, "synthetic");
        REQUIRE(result);
        REQUIRE(result.value().levels.empty());
        REQUIRE(result.value().padding_bytes == 3);
    }
    SECTION("float only") {
        const Bytes bytes = from_text("0.5\n");
        auto result = jc_parse_lod(bytes, "synthetic");
        REQUIRE(result);
        REQUIRE(result.value().levels.empty());
        REQUIRE(result.value().trailing_value.has_value());
        REQUIRE(result.value().trailing_value.value() == 0.5f);
    }
    SECTION("newline only") {
        const Bytes bytes = from_text("\n\n");
        auto result = jc_parse_lod(bytes, "synthetic");
        REQUIRE(result);
        REQUIRE(result.value().levels.empty());
    }
}

TEST_CASE("lod: NUL byte inside the text is malformed") {
    // "al" NUL "pha.rbm" newline: the inner NUL is content, not padding.
    const Bytes bytes = from_bytes({'a', 'l', 0x00, 'p', 'h', 'a', '.', 'r', 'b', 'm', '\n'});
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().source == "synthetic");
    REQUIRE(result.error().reason.find("NUL byte inside") != std::string::npos);
}

TEST_CASE("lod: non-printable byte is malformed") {
    Bytes bytes = from_text("al\x01pha.rbm\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("lod: numeric line that is not the last line is malformed") {
    const Bytes bytes = from_text("0.5\nalpha.rbm\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("not the last line") != std::string::npos);
}

TEST_CASE("lod: two numeric lines fail because the first is not last") {
    const Bytes bytes = from_text("0.5\n0.6\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("lod: implausibly long path is malformed") {
    std::string long_path(600, 'a');
    long_path += ".rbm";
    const Bytes bytes = from_text(long_path + "\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("long model path") != std::string::npos);
}

TEST_CASE("lod: implausible level count is malformed") {
    Bytes bytes;
    const std::string line = "x.rbm\n";
    for (int i = 0; i < 5000; ++i)
        bytes.insert(bytes.end(), line.begin(), line.end());
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("level count") != std::string::npos);
}

TEST_CASE("lod: line offsets point at the line text within the entry") {
    const Bytes bytes = from_text("aa.rbm\nbb.rbm\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    const LodFile &file = result.value();
    REQUIRE(file.levels.size() == 2);
    REQUIRE(file.levels[0].offset == 0);
    REQUIRE(file.levels[1].offset == 7); // "aa.rbm\n" is 7 bytes
}

TEST_CASE("lod: reference text is preserved verbatim (backslashes, casing)") {
    const Bytes bytes = from_text("Building_Blocks\\General\\City_Lod3.RBM\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    REQUIRE(result.value().levels.size() == 1);
    REQUIRE(result.value().levels[0].reference == "Building_Blocks\\General\\City_Lod3.RBM");
}

TEST_CASE("lod: basename helper splits on backslash and forward slash") {
    REQUIRE(jc_lod_basename("a\\b\\c.rbm") == "c.rbm");
    REQUIRE(jc_lod_basename("x/y/z.rbm") == "z.rbm");
    REQUIRE(jc_lod_basename("n.rbm") == "n.rbm");
    REQUIRE(jc_lod_basename("") == "");
    REQUIRE(jc_lod_basename("trail\\") == "");
}

TEST_CASE("lod: resolved-levels helper uses the lookup callback and skips placeholders") {
    const Bytes bytes = from_text("missing.rbm\n-\npresent.rbm\npresent.rbm\n");
    auto result = jc_parse_lod(bytes, "synthetic");
    REQUIRE(result);
    const LodFile &file = result.value();
    // Only "present" resolves; placeholders and unknown basenames are skipped.
    auto resolved = jc_lod_resolved_levels(
        file, [](std::string_view basename) { return basename == "present.rbm"; });
    REQUIRE(resolved.size() == 2);
    REQUIRE(resolved[0] == 2);
    REQUIRE(resolved[1] == 3);
}

TEST_CASE("corpus: every shipped .lod parses with zero structural failures", "[lod][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10.2: exact
    // counts, zero structural failures). Enabled only when JC_GAME_ROOT points
    // at an original installation; it skips itself otherwise, so CI never needs
    // assets. The installation is read-only throughout: bounded pread through
    // jc_archive, one parsed descriptor live at a time, only counts retained.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab"))
        dir /= "Archives";
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // Reference census: docs/decoding-reference.md section 1.2 / section 12
    // ("Names inside SARCs: .lod 2,763"). The census counts distinct names; the
    // raw entry count is higher because shipped descriptors are duplicated
    // across SARC records.
    constexpr std::uint64_t kReferenceDistinctLod = 2763;

    std::uint64_t total = 0;
    std::uint64_t failures = 0;
    std::set<std::string> distinct;
    std::vector<std::string> first_failures;

    for (const PcTabRecord &record : reader.value().table().records()) {
        // Only SARC containers carry named `.lod` entries; top-level records
        // carry no names and are skipped (docs/decoding-reference.md 1.2).
        auto is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc);
        if (!is_sarc.value())
            continue;
        auto sarc = reader.value().read_sarc(record);
        REQUIRE(sarc); // zero structural failures across the corpus
        for (const SarcEntry &entry : sarc.value().entries()) {
            const std::string name(entry.name);
            if (name.size() < 4)
                continue;
            std::string extension = name.substr(name.size() - 4);
            for (char &c : extension)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            if (extension != ".lod")
                continue;
            ++total;
            std::string lower = name;
            for (char &c : lower)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            distinct.insert(lower);
            auto parsed = jc_parse_lod(sarc.value().entry_data(entry.index), name);
            if (!parsed) {
                ++failures;
                if (first_failures.size() < 8)
                    first_failures.push_back(name + ": " + parsed.error().reason);
            }
        }
    }

    if (failures != 0) {
        for (const std::string &failure : first_failures)
            INFO("lod parse failure: " << failure);
    }
    INFO("lod raw entries=" << total << " distinct=" << distinct.size()
                            << " failures=" << failures);
    REQUIRE(failures == 0);
    REQUIRE(distinct.size() == kReferenceDistinctLod);
}
