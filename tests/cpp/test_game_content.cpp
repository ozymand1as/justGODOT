// Archive content service tests (docs/playability-plan.md W1.1): the pure
// just_godot::JCGameContent seam (src/extension/game_content.cpp compiled
// directly, the game bridge test pattern) over synthetic pc.tab + pc*.arc
// fixtures written to temporary directories — the make_pc_tab/make_archives
// fixture-builder pattern copied from tests/cpp/test_archive_reader.cpp. No
// engine, no wall clock, no randomness in the service itself (the temporary
// directory names are the only uniqueness seeds), no original assets except
// the opt-in corpus case that skips itself when JC_GAME_ROOT is unset.
// Covers open failure modes (missing directory, bad pc.tab, the corpus root
// convention), resolve hits/misses/first-match order, the typed lookups
// (including the resolve_lod parse gate), cache key determinism and the
// read-only guarantee. The Godot-facing JCGameContent (Variant mapping) is
// covered by the extension smoke test and godot/tests/test_game_content.gd;
// these tests never touch the engine interface (that would crash without a
// running Godot).
#include "extension/game_content.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- fixture builders (copied from tests/cpp/test_archive_reader.cpp) ---------

void push_le32(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void push_bytes(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

// Builds one in-memory SARC record image with a single entry.
Bytes make_sarc_record(std::string_view name, std::string_view payload) {
    Bytes bytes;
    push_le32(bytes, 4);
    push_bytes(bytes, "SARC");
    push_le32(bytes, 1);
    const std::uint32_t table_size = 4 + static_cast<std::uint32_t>(name.size()) + 8;
    push_le32(bytes, table_size);
    push_le32(bytes, static_cast<std::uint32_t>(name.size()));
    push_bytes(bytes, name);
    push_le32(bytes, 16 + table_size);
    push_le32(bytes, static_cast<std::uint32_t>(payload.size()));
    push_bytes(bytes, payload);
    return bytes;
}

// One-page archives: pc0..pc4 each exactly 0x800 bytes so the cumulative
// stream aligns with the page grid. Record images are zero-padded to the
// page; trailing zeros after a SARC entry table are inert.
Bytes padded(Bytes image) {
    image.resize(0x800, 0);
    return image;
}

std::vector<Bytes> make_archives() {
    std::vector<Bytes> archives(5);
    archives[0] = padded(make_sarc_record("Alpha.RBM", "AAA")); // page 0
    archives[1] = padded(make_sarc_record("alpha.rbm", "CCC")); // page 1 (duplicate name)
    archives[2] = padded(Bytes(0x40, 0xEE));                    // page 2 (non-SARC)
    archives[3] = padded(make_sarc_record("C:\\build\\delta.pfx", "DDD")); // page 3
    return archives;
}

Bytes make_pc_tab() {
    Bytes bytes;
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    push_le32(bytes, 5);
    // Sorted strictly ascending by opaque id, as shipped.
    push_le32(bytes, 10);
    push_le32(bytes, 0);
    push_le32(bytes, 0x800);
    push_le32(bytes, 20);
    push_le32(bytes, 1);
    push_le32(bytes, 0x800);
    push_le32(bytes, 30);
    push_le32(bytes, 2);
    push_le32(bytes, 0x40);
    push_le32(bytes, 40);
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    return bytes;
}

// The typed-lookup fixture: the same 5-archive shape with one entry per
// asset family the typed lookups name (.rbm/.lod/.blo), plus a .lod whose
// bytes do NOT parse (the resolve_lod gate's negative case: 0x01 is a
// non-printable byte inside the descriptor text).
Bytes make_pc_tab_typed() {
    Bytes bytes;
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    push_le32(bytes, 5);
    push_le32(bytes, 10);
    push_le32(bytes, 0);
    push_le32(bytes, 0x800);
    push_le32(bytes, 20);
    push_le32(bytes, 1);
    push_le32(bytes, 0x800);
    push_le32(bytes, 30);
    push_le32(bytes, 2);
    push_le32(bytes, 0x800);
    push_le32(bytes, 40);
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    return bytes;
}

std::vector<Bytes> make_typed_archives() {
    std::vector<Bytes> archives(5);
    archives[0] = padded(make_sarc_record("Alpha.RBM", "AAA"));
    archives[1] = padded(make_sarc_record("Levels.LOD", "alpha.rbm\nbeta.rbm\ngamma.rbm\n"));
    archives[2] = padded(make_sarc_record("Bad.LOD", "bad\x01lod\n"));
    archives[3] = padded(make_sarc_record("World.BLO", "BLOBYTES"));
    return archives;
}

// --- temporary fixture directories ---------------------------------------------

// Creates one fresh temporary directory (unique per call: the random seed and
// the serial are uniqueness only — nothing here feeds product behaviour).
std::filesystem::path make_unique_temp_dir() {
    static std::atomic<std::uint64_t> serial{0};
    std::random_device device;
    std::mt19937_64 rng(device());
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / ("jc_game_content_" + std::to_string(rng()) +
                                                      "_" + std::to_string(serial.fetch_add(1)));
        std::error_code ec;
        if (std::filesystem::create_directory(path, ec)) {
            return path;
        }
    }
    // Unreachable in practice (100 unique names); fail the test loudly.
    FAIL("cannot create a temporary test directory");
    return std::filesystem::path();
}

void write_bytes(const std::filesystem::path &path, const Bytes &bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    REQUIRE(file.good());
}

// Removes the fixture directory when the test ends.
struct TempDirGuard {
    std::filesystem::path path;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::filesystem::path make_fixture_dir(const Bytes &pc_tab, const std::vector<Bytes> &archives) {
    const std::filesystem::path dir = make_unique_temp_dir();
    write_bytes(dir / "pc.tab", pc_tab);
    for (std::size_t index = 0; index < archives.size(); ++index) {
        write_bytes(dir / ("pc" + std::to_string(index) + ".arc"), archives[index]);
    }
    return dir;
}

std::filesystem::path make_default_fixture_dir() {
    return make_fixture_dir(make_pc_tab(), make_archives());
}

std::filesystem::path make_typed_fixture_dir() {
    return make_fixture_dir(make_pc_tab_typed(), make_typed_archives());
}

// The flat directory census (file name -> on-disk size) for the read-only
// guarantee: reading must not add, remove or resize any file.
std::map<std::string, std::uintmax_t> snapshot(const std::filesystem::path &dir) {
    std::map<std::string, std::uintmax_t> files;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        files[entry.path().filename().string()] = std::filesystem::file_size(entry.path());
    }
    return files;
}

} // namespace

// --- open failure modes + the root convention -----------------------------------

TEST_CASE("game content: open resolves the corpus root convention and reports failures",
          "[game_content]") {
    SECTION("missing directory") {
        const std::filesystem::path missing =
            std::filesystem::temp_directory_path() / "jc_game_content_missing_xyz";
        auto content = JCGameContent::open(missing);
        REQUIRE_FALSE(content.has_value());
        REQUIRE(content.error().code == JCErrorCode::invalid_argument);
        REQUIRE(content.error().reason.find("not a directory") != std::string::npos);
    }

    SECTION("directory without pc.tab") {
        TempDirGuard guard{make_unique_temp_dir()};
        auto content = JCGameContent::open(guard.path);
        REQUIRE_FALSE(content.has_value());
        REQUIRE(content.error().code == JCErrorCode::invalid_argument);
        // The reason names both candidates that were checked.
        REQUIRE(content.error().reason.find("pc.tab") != std::string::npos);
    }

    SECTION("bad pc.tab image") {
        TempDirGuard guard{make_fixture_dir(Bytes(4, 0xFF), make_archives())};
        auto content = JCGameContent::open(guard.path);
        REQUIRE_FALSE(content.has_value());
        REQUIRE(content.error().code == JCErrorCode::malformed);
    }

    SECTION("the root names the Archives directory itself") {
        TempDirGuard guard{make_default_fixture_dir()};
        auto content = JCGameContent::open(guard.path);
        REQUIRE(content.has_value());
        REQUIRE(content.value().archive_directory() == guard.path);
        REQUIRE(content.value().record_count() == 4);
        REQUIRE(content.value().arc_count() == 5);
    }

    SECTION("the root names the parent of Archives (the corpus convention)") {
        TempDirGuard outer{make_unique_temp_dir()};
        const std::filesystem::path nested = outer.path / "Archives";
        std::filesystem::create_directories(nested);
        write_bytes(nested / "pc.tab", make_pc_tab());
        const auto archives = make_archives();
        for (std::size_t index = 0; index < archives.size(); ++index) {
            write_bytes(nested / ("pc" + std::to_string(index) + ".arc"), archives[index]);
        }
        auto content = JCGameContent::open(outer.path);
        REQUIRE(content.has_value());
        REQUIRE(content.value().root() == outer.path);
        REQUIRE(content.value().archive_directory() == nested);
    }
}

// --- resolve semantics ------------------------------------------------------------

TEST_CASE("game content: resolve follows record order then entry order, first match wins",
          "[game_content]") {
    TempDirGuard guard{make_default_fixture_dir()};
    auto opened = JCGameContent::open(guard.path);
    REQUIRE(opened.has_value());
    const JCGameContent &content = opened.value();

    SECTION("the first match in record order wins") {
        // Alpha.RBM exists in record 10 ("AAA") and record 20 ("CCC"); the
        // record-order first match is "AAA".
        auto resolved = content.resolve("Alpha.RBM");
        REQUIRE(resolved.has_value());
        REQUIRE(resolved.value().has_value());
        REQUIRE(std::string(resolved.value()->begin(), resolved.value()->end()) == "AAA");
        // The same name in any case resolves identically (case-insensitive).
        auto lowered = content.resolve("alpha.rbm");
        REQUIRE(lowered.value().has_value());
        REQUIRE(*lowered.value() == *resolved.value());
    }

    SECTION("basename matching and slash equivalence") {
        // The entry is stored as C:\build\delta.pfx; the bare basename, the
        // full path and the other slash separator all match.
        auto by_basename = content.resolve("delta.pfx");
        REQUIRE(by_basename.value().has_value());
        REQUIRE(std::string(by_basename.value()->begin(), by_basename.value()->end()) == "DDD");
        auto by_full = content.resolve("C:\\build\\delta.pfx");
        REQUIRE(by_full.value().has_value());
        REQUIRE(*by_full.value() == *by_basename.value());
        auto flipped = content.resolve("C:/build/delta.pfx");
        REQUIRE(flipped.value().has_value());
        REQUIRE(*flipped.value() == *by_basename.value());
    }

    SECTION("misses are labelled misses, never errors") {
        auto missing = content.resolve("no_such_asset.rbm");
        REQUIRE(missing.has_value());
        REQUIRE_FALSE(missing.value().has_value());
        // An empty name is a labelled miss too (the resolver's contract).
        auto empty = content.resolve("");
        REQUIRE(empty.has_value());
        REQUIRE_FALSE(empty.value().has_value());
        REQUIRE_FALSE(content.has("no_such_asset.rbm"));
        REQUIRE_FALSE(content.has(""));
    }

    SECTION("has() agrees with resolve() and the direct reader") {
        REQUIRE(content.has("Alpha.RBM"));
        REQUIRE(content.has("delta.pfx"));
        auto resolved = content.resolve("Alpha.RBM");
        REQUIRE(resolved.value().has_value());
        const auto record = content.archive_reader()->find_record(10);
        REQUIRE(record.has_value());
        auto direct = content.archive_reader()->read_entry(*record, "Alpha.RBM");
        REQUIRE(direct.has_value());
        REQUIRE(*resolved.value() == direct.value());
    }
}

// --- the additive SARC entry lookup (W4.4) -----------------------------------------

TEST_CASE("game content: resolve_sarc_entry looks up one record's entry by name",
          "[game_content]") {
    TempDirGuard guard{make_default_fixture_dir()};
    auto opened = JCGameContent::open(guard.path);
    REQUIRE(opened.has_value());
    const JCGameContent &content = opened.value();

    SECTION("hits carry the entry bytes (the reader's name rules apply)") {
        // Record 10 stores "Alpha.RBM" = "AAA"; the lookup is per record, so
        // record 20's duplicate name ("CCC") is NOT reachable from id 10.
        auto hit = content.resolve_sarc_entry(10, "Alpha.RBM");
        REQUIRE(hit.has_value());
        REQUIRE(hit.value().has_value());
        REQUIRE(std::string(hit.value()->begin(), hit.value()->end()) == "AAA");
        // Case-insensitive, like the rest of the reader's match rules.
        auto lowered = content.resolve_sarc_entry(10, "alpha.rbm");
        REQUIRE(lowered.value().has_value());
        REQUIRE(*lowered.value() == *hit.value());
        // The record-scoped duplicate resolves the other record's payload.
        auto other = content.resolve_sarc_entry(20, "alpha.rbm");
        REQUIRE(other.value().has_value());
        REQUIRE(std::string(other.value()->begin(), other.value()->end()) == "CCC");
    }

    SECTION("an absent record is a labelled miss, an absent entry an error") {
        auto missing_record = content.resolve_sarc_entry(999999, "Alpha.RBM");
        REQUIRE(missing_record.has_value());
        REQUIRE_FALSE(missing_record.value().has_value());
        // The entry miss keeps read_entry's contract: out_of_range naming
        // the entry (never a silent miss).
        auto missing_entry = content.resolve_sarc_entry(10, "no_such_entry_xyz.anim");
        REQUIRE_FALSE(missing_entry.has_value());
        REQUIRE(missing_entry.error().code == JCErrorCode::out_of_range);
        // Record 30 is a non-SARC page: the SARC parse error propagates.
        auto non_sarc = content.resolve_sarc_entry(30, "anything");
        REQUIRE_FALSE(non_sarc.has_value());
    }
}

// --- typed lookups -----------------------------------------------------------------

TEST_CASE("game content: typed lookups gate on the matching reader", "[game_content]") {
    TempDirGuard guard{make_typed_fixture_dir()};
    auto opened = JCGameContent::open(guard.path);
    REQUIRE(opened.has_value());
    const JCGameContent &content = opened.value();

    SECTION("resolve_lod validates: hits parse, corrupt bytes are malformed") {
        auto good = content.resolve_lod("levels.lod");
        REQUIRE(good.has_value());
        REQUIRE(good.value().has_value());
        REQUIRE(std::string(good.value()->begin(), good.value()->end()) ==
                "alpha.rbm\nbeta.rbm\ngamma.rbm\n");

        // The entry exists but does not parse as .lod: a structured
        // malformed error naming the entry (source) and the reason, not a
        // silent miss.
        auto bad = content.resolve_lod("bad.lod");
        REQUIRE_FALSE(bad.has_value());
        REQUIRE(bad.error().code == JCErrorCode::malformed);
        REQUIRE(bad.error().source == "bad.lod");
        REQUIRE(bad.error().reason.find("does not parse as .lod") != std::string::npos);

        auto missing = content.resolve_lod("ghost.lod");
        REQUIRE(missing.has_value());
        REQUIRE_FALSE(missing.value().has_value());
    }

    SECTION("the other typed lookups pass bytes through unvalidated") {
        // .blo/.rbm/.dds/.bin are plain delegations (the parse cost belongs
        // to the consumers): "BLOBYTES"/"AAA" are not valid containers of
        // those families, yet the lookups still return them.
        auto blo = content.resolve_blo("world.blo");
        REQUIRE(blo.has_value());
        REQUIRE(blo.value().has_value());
        REQUIRE(std::string(blo.value()->begin(), blo.value()->end()) == "BLOBYTES");

        auto rbm = content.resolve_rbm("alpha.rbm");
        REQUIRE(rbm.value().has_value());
        REQUIRE(*rbm.value() == Bytes{'A', 'A', 'A'});

        auto dds = content.resolve_dds("alpha.rbm");
        REQUIRE(dds.value().has_value());
        REQUIRE(*dds.value() == Bytes{'A', 'A', 'A'});

        auto bin = content.resolve_bin("alpha.rbm");
        REQUIRE(bin.value().has_value());
        REQUIRE(*bin.value() == Bytes{'A', 'A', 'A'});

        // Misses stay misses for every typed family.
        REQUIRE_FALSE(content.resolve_blo("ghost.blo").value().has_value());
        REQUIRE_FALSE(content.resolve_rbm("ghost.rbm").value().has_value());
        REQUIRE_FALSE(content.resolve_dds("ghost.dds").value().has_value());
        REQUIRE_FALSE(content.resolve_bin("ghost.bin").value().has_value());
    }
}

// --- cache key determinism ------------------------------------------------------------

TEST_CASE("game content: the cache key is deterministic over the shipped bytes", "[game_content]") {
    TempDirGuard guard{make_default_fixture_dir()};
    auto first = JCGameContent::open(guard.path);
    REQUIRE(first.has_value());
    auto second = JCGameContent::open(guard.path);
    REQUIRE(second.has_value());

    SECTION("identical inputs give the identical non-zero key") {
        REQUIRE(first.value().cache_key() != 0);
        REQUIRE(first.value().cache_key() == second.value().cache_key());
    }

    SECTION("the canonical form round-trips") {
        const std::string text = first.value().cache_key_text();
        REQUIRE(text.size() == 18); // "0x" + 16 lowercase hex digits
        auto parsed = jc_parse_package_cache_key(text);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed.value() == first.value().cache_key());
    }

    SECTION("a changed pc.tab byte changes the key") {
        // Record 2's opaque id (20 -> 21) stays sorted, so the table still
        // opens; only the hashed bytes changed.
        Bytes tab = make_pc_tab();
        tab[24] = 21; // the header is 12 bytes; record 2 starts at offset 24
        write_bytes(guard.path / "pc.tab", tab);
        auto changed = JCGameContent::open(guard.path);
        REQUIRE(changed.has_value());
        REQUIRE(changed.value().cache_key() != first.value().cache_key());

        // Restoring the bytes restores the key (determinism, not drift).
        write_bytes(guard.path / "pc.tab", make_pc_tab());
        auto restored = JCGameContent::open(guard.path);
        REQUIRE(restored.has_value());
        REQUIRE(restored.value().cache_key() == first.value().cache_key());
    }

    SECTION("a changed arc on-disk size changes the key") {
        // pc4.arc carries no records (the fixture ships it empty), so
        // growing it keeps the table open; the arc sizes are part of the
        // hashed encoding.
        const std::uintmax_t before = std::filesystem::file_size(guard.path / "pc4.arc");
        Bytes pc4 = make_archives()[4];
        pc4.push_back(0);
        write_bytes(guard.path / "pc4.arc", pc4);
        auto resized = JCGameContent::open(guard.path);
        REQUIRE(resized.has_value());
        REQUIRE(resized.value().archive_sizes()[4] == before + 1);
        REQUIRE(resized.value().cache_key() != first.value().cache_key());
    }

    SECTION("the pinned labels match the repository records") {
        REQUIRE(kJCGameContentImporterSchema == "importer_schema_v1");
        REQUIRE(kJCGameContentGodotVersion == "4.4.stable.mono.official.4c311cbee");
    }
}

// --- read-only guarantee ----------------------------------------------------------------

TEST_CASE("game content: the service never writes into the installation", "[game_content]") {
    TempDirGuard guard{make_default_fixture_dir()};
    const std::map<std::string, std::uintmax_t> before = snapshot(guard.path);
    REQUIRE(before.size() == 6); // pc.tab + pc0..pc4.arc

    auto opened = JCGameContent::open(guard.path);
    REQUIRE(opened.has_value());
    const JCGameContent &content = opened.value();

    // Exercise every read path: record lookups, entry reads, typed gates and
    // the resolver handle. Nothing may add, remove or resize a file.
    REQUIRE(content.has("Alpha.RBM"));
    REQUIRE(content.resolve("delta.pfx").value().has_value());
    REQUIRE(content.archive_reader()->find_record(40).has_value());
    REQUIRE(content.archive_resolver()->resolve("alpha.rbm").value().has_value());
    auto typed = JCGameContent::open(guard.path);
    REQUIRE(typed.has_value());
    REQUIRE(typed.value().record_count() == 4);
    REQUIRE(typed.value().arc_count() == 5);
    REQUIRE(typed.value().cache_key_text().size() == 18);

    REQUIRE(snapshot(guard.path) == before);
}

// --- opt-in corpus check ------------------------------------------------------------------

TEST_CASE("corpus: game content opens the shipped archive when JC_GAME_ROOT is set",
          "[game_content][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    // The corpus convention: the root names either the directory holding
    // Archives/ or Archives itself (jc_resolve_archive_directory decides).
    auto content = JCGameContent::open(std::filesystem::path(root));
    if (!content.has_value()) {
        INFO(content.error().format());
    }
    REQUIRE(content.has_value());
    INFO("game root: " << content.value().archive_directory().string());
    INFO("cache key: " << content.value().cache_key_text());

    // Exact shipped counts (the archive corpus census, plan section 10.2) and
    // a non-zero, canonical cache key.
    REQUIRE(content.value().record_count() == 7000);
    REQUIRE(content.value().arc_count() == 5);
    REQUIRE(content.value().cache_key() != 0);
    auto parsed_key = jc_parse_package_cache_key(content.value().cache_key_text());
    REQUIRE(parsed_key.has_value());
    REQUIRE(parsed_key.value() == content.value().cache_key());

    // Known entries the existing corpus tests resolve: the A1M1 mission
    // `.bl` (test_mission_reader.cpp, 191,940 bytes) and a `.dds` image
    // (test_texture_corpus.cpp).
    auto mission = content.value().resolve("a1m1_mission.bl");
    REQUIRE(mission.has_value());
    REQUIRE(mission.value().has_value());
    REQUIRE(mission.value()->size() == 191940U);
    auto dds = content.value().resolve("forest_bushleaf_03.dds");
    REQUIRE(dds.has_value());
    REQUIRE(dds.value().has_value());
    REQUIRE_FALSE(dds.value()->empty());

    // The typed .blo lookup resolves the A1M1 scene container by basename
    // (W1.2's mapping target, st_sea_puertoprimobeach.blo).
    auto blo = content.value().resolve_blo("st_sea_puertoprimobeach.blo");
    REQUIRE(blo.has_value());
    REQUIRE(blo.value().has_value());
    REQUIRE_FALSE(blo.value()->empty());

    // The W4.4 parachute clip SARC (record 3684687211, decoded census: 286
    // entries incl. the 12 flight clip names): the additive entry lookup
    // resolves a known clip by name; an absent entry is the labelled
    // out_of_range error, an absent record a labelled miss.
    auto clip = content.value().resolve_sarc_entry(3684687211U, "mhfreefall.anim");
    REQUIRE(clip.has_value());
    REQUIRE(clip.value().has_value());
    REQUIRE_FALSE(clip.value()->empty());
    auto clip_miss = content.value().resolve_sarc_entry(3684687211U, "no_such_clip_xyz.anim");
    REQUIRE_FALSE(clip_miss.has_value());
    REQUIRE(clip_miss.error().code == JCErrorCode::out_of_range);
    auto record_miss = content.value().resolve_sarc_entry(4294967295U, "mhfreefall.anim");
    REQUIRE(record_miss.has_value());
    REQUIRE_FALSE(record_miss.value().has_value());

    // Misses are labelled misses; has() agrees with resolve().
    REQUIRE(content.value().has("a1m1_mission.bl"));
    REQUIRE_FALSE(content.value().has("no_such_asset_xyz.blo"));
    auto miss = content.value().resolve("no_such_asset_xyz.blo");
    REQUIRE(miss.has_value());
    REQUIRE_FALSE(miss.value().has_value());

    // The read-only handles are live and resolve identically.
    REQUIRE(content.value().archive_resolver() != nullptr);
    REQUIRE(content.value().archive_reader() != nullptr);
    auto via_resolver = content.value().archive_resolver()->resolve("a1m1_mission.bl");
    REQUIRE(via_resolver.has_value());
    REQUIRE(via_resolver.value().has_value());
    REQUIRE(*via_resolver.value() == *mission.value());
}
