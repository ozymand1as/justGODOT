#include "archive/package_cache.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

std::vector<std::uint8_t> synthetic_tab() {
    // Synthetic pc.tab-shaped bytes: a header + a few record-like groups.
    // The key hashes raw bytes, so the shape only needs to be stable.
    std::vector<std::uint8_t> bytes;
    for (std::uint32_t value : {3U, 0x800U, 5U, 100U, 0U, 0x100U, 200U, 2U, 0x200U}) {
        for (int shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
        }
    }
    return bytes;
}

JCPackageArcEntry make_arc(std::string name, std::uint64_t size, std::uint64_t content_hash) {
    JCPackageArcEntry arc;
    arc.name = std::move(name);
    arc.size = size;
    arc.content_hash = content_hash;
    return arc;
}

std::vector<JCPackageArcEntry> default_arcs() {
    return {make_arc("pc0.arc", 0x3FFF9000ull, 0x1111ull),
            make_arc("pc1.arc", 0x20000000ull, 0x2222ull),
            make_arc("pc2.arc", 0x1000000ull, 0x3333ull)};
}

std::uint64_t key_of(const std::vector<std::uint8_t> &tab,
                     const std::vector<JCPackageArcEntry> &arcs,
                     std::string_view schema = "importer_schema_v1",
                     std::string_view godot_version = "4.4.stable.mono.official.4c311cbee") {
    return jc_compute_package_cache_key(tab, arcs, schema, godot_version);
}

} // namespace

TEST_CASE("package cache key is deterministic for identical inputs", "[archive]") {
    const std::vector<std::uint8_t> tab = synthetic_tab();
    const std::vector<JCPackageArcEntry> arcs = default_arcs();
    const std::uint64_t first = key_of(tab, arcs);
    const std::uint64_t second = key_of(tab, arcs);
    REQUIRE(first == second);
    // Independently rebuilt inputs (fresh allocations, same values) hash the
    // same: no allocation-order or pointer dependence.
    REQUIRE(key_of(synthetic_tab(), default_arcs()) == first);
    REQUIRE(first != 0);
}

TEST_CASE("a changed pc.tab byte changes the package cache key", "[archive]") {
    const std::vector<std::uint8_t> tab = synthetic_tab();
    const std::vector<JCPackageArcEntry> arcs = default_arcs();
    const std::uint64_t base = key_of(tab, arcs);

    std::vector<std::uint8_t> flipped = tab;
    flipped[4] ^= 0x01U;
    REQUIRE(key_of(flipped, arcs) != base);

    // A changed length (extra trailing byte) also changes the key: the
    // length is part of the encoding.
    std::vector<std::uint8_t> extended = tab;
    extended.push_back(0x00);
    REQUIRE(key_of(extended, arcs) != base);

    // Same bytes at a different length prefix cannot collide: a one-byte
    // tab and the two-byte tab extended with 0x00 differ from the base.
    REQUIRE(key_of({tab[0]}, arcs) != base);
}

TEST_CASE("a changed arc size or content hash changes the package cache key", "[archive]") {
    const std::vector<std::uint8_t> tab = synthetic_tab();
    const std::vector<JCPackageArcEntry> arcs = default_arcs();
    const std::uint64_t base = key_of(tab, arcs);

    std::vector<JCPackageArcEntry> bigger = arcs;
    bigger[1].size += 1;
    REQUIRE(key_of(tab, bigger) != base);

    std::vector<JCPackageArcEntry> rehashed = arcs;
    rehashed[1].content_hash ^= 0x8000000000000001ull;
    REQUIRE(key_of(tab, rehashed) != base);

    // An extra arc (count change) changes the key.
    std::vector<JCPackageArcEntry> extra = arcs;
    extra.push_back(make_arc("pc3.arc", 0x40ull, 0x44ull));
    REQUIRE(key_of(tab, extra) != base);

    // A changed arc name changes the key.
    std::vector<JCPackageArcEntry> renamed = arcs;
    renamed[0].name = "pc9.arc";
    REQUIRE(key_of(tab, renamed) != base);
}

TEST_CASE("a reordered arc list changes the package cache key", "[archive]") {
    // The ordered arc list is the determinism anchor: order is part of the
    // hashed encoding, so reordering yields a different key.
    const std::vector<std::uint8_t> tab = synthetic_tab();
    const std::vector<JCPackageArcEntry> arcs = default_arcs();
    const std::uint64_t base = key_of(tab, arcs);

    std::vector<JCPackageArcEntry> swapped = arcs;
    std::swap(swapped[0], swapped[1]);
    REQUIRE(key_of(tab, swapped) != base);

    std::vector<JCPackageArcEntry> reversed(arcs.rbegin(), arcs.rend());
    REQUIRE(key_of(tab, reversed) != base);

    // Rotation also differs (every position contributes in order).
    std::vector<JCPackageArcEntry> rotated;
    rotated.push_back(arcs[2]);
    rotated.push_back(arcs[0]);
    rotated.push_back(arcs[1]);
    REQUIRE(key_of(tab, rotated) != base);
}

TEST_CASE("importer_schema and godot_version changes change the package cache key", "[archive]") {
    const std::vector<std::uint8_t> tab = synthetic_tab();
    const std::vector<JCPackageArcEntry> arcs = default_arcs();
    const std::uint64_t base = key_of(tab, arcs);

    REQUIRE(key_of(tab, arcs, "importer_schema_v2") != base);
    REQUIRE(key_of(tab, arcs, "") != base);
    REQUIRE(key_of(tab, arcs, "4.5.stable") != base);
    REQUIRE(key_of(tab, arcs, "importer_schema_v1", "4.3.stable") != base);
    REQUIRE(key_of(tab, arcs, "importer_schema_v1", "") != base);
}

TEST_CASE("is_cache_valid compares keys with zero sentinels", "[archive]") {
    const std::uint64_t key_a = 0x0123456789abcdefull;
    const std::uint64_t key_b = 0xfedcba9876543210ull;

    REQUIRE(jc_is_package_cache_valid(key_a, key_a));
    REQUIRE_FALSE(jc_is_package_cache_valid(key_a, key_b));
    // 0 means "no cache" / "no key": never valid on either side.
    REQUIRE_FALSE(jc_is_package_cache_valid(0, key_a));
    REQUIRE_FALSE(jc_is_package_cache_valid(key_a, 0));
    REQUIRE_FALSE(jc_is_package_cache_valid(0, 0));
}

TEST_CASE("package cache key hex form round-trips and rejects non-canonical text", "[archive]") {
    const std::uint64_t key = 0xdeadbeefcafe1234ull;
    const std::string text = jc_format_package_cache_key(key);
    REQUIRE(text == "0xdeadbeefcafe1234");
    auto parsed = jc_parse_package_cache_key(text);
    REQUIRE(parsed);
    REQUIRE(parsed.value() == key);

    // Zero formats to the full 16-digit sentinel form and parses back.
    REQUIRE(jc_format_package_cache_key(0) == "0x0000000000000000");
    auto zero = jc_parse_package_cache_key("0x0000000000000000");
    REQUIRE(zero);
    REQUIRE(zero.value() == 0);

    // Non-canonical inputs are rejected (invalid_argument).
    for (const char *bad :
         {"", "0x", "0Xdeadbeefcafe1234", "0xDEADBEEFCAFEBABE", "deadbeefcafe1234",
          "0xdeadbeefcafe123",     // 13 digits
          "0xdeadbeefcafe12345",   // 15 digits
          " 0xdeadbeefcafe1234",   // leading space
          "0xdeadbeefcafe1234 ",   // trailing space
          "0xdeadbeefcafe123g"}) { // non-hex digit
        auto rejected = jc_parse_package_cache_key(bad);
        REQUIRE_FALSE(rejected);
        REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("manifest kinds are generated resources and manifests only", "[archive]") {
    // The structure model carries exactly two kinds: there is no
    // "original_file" kind, so a manifest cannot carry original content.
    REQUIRE(std::string_view(jc_package_manifest_entry_kind_name(
                JCPackageManifestEntryKind::generated_resource)) == "generated_resource");
    REQUIRE(std::string_view(jc_package_manifest_entry_kind_name(
                JCPackageManifestEntryKind::manifest)) == "manifest");
    REQUIRE(jc_package_manifest_entry_kind_name(static_cast<JCPackageManifestEntryKind>(2)) ==
            nullptr);
    REQUIRE(jc_package_manifest_entry_kind_name(static_cast<JCPackageManifestEntryKind>(255)) ==
            nullptr);

    // The validator rejects an unknown kind.
    JCPackageManifestEntry bad_kind;
    bad_kind.kind = static_cast<JCPackageManifestEntryKind>(2);
    bad_kind.path = "assets/mesh.scn";
    auto rejected = jc_validate_package_manifest_entry(bad_kind);
    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("manifest validator accepts clean package-relative paths", "[archive]") {
    JCPackageManifestEntry resource;
    resource.kind = JCPackageManifestEntryKind::generated_resource;
    resource.path = "assets/meshes/prop_001.scn";
    resource.size = 4096;
    resource.content_hash = 0xABCDull;
    auto ok_resource = jc_validate_package_manifest_entry(resource, "sourcetree");
    REQUIRE(ok_resource);
    REQUIRE(ok_resource.value().path == resource.path);

    JCPackageManifestEntry manifest_entry;
    manifest_entry.kind = JCPackageManifestEntryKind::manifest;
    manifest_entry.path = "manifests/package_manifest.csv";
    auto ok_manifest = jc_validate_package_manifest_entry(manifest_entry, "sourcetree/");
    REQUIRE(ok_manifest);

    // A path merely sharing a prefix with the source root is fine: the
    // containment check is segment-boundary aware.
    JCPackageManifestEntry near_miss;
    near_miss.path = "sourcetreeball/assets/x.scn";
    REQUIRE(jc_validate_package_manifest_entry(near_miss, "sourcetree"));
}

TEST_CASE("manifest canonical hash and report are deterministic and order-sensitive", "[archive]") {
    JCPackageManifest manifest;
    manifest.package_name = "justgodot-package";
    manifest.cache_key = 0x0123456789abcdefull;
    manifest.entries.push_back(JCPackageManifestEntry{
        JCPackageManifestEntryKind::generated_resource, "assets/meshes/a.scn", 100, 0x11ull});
    manifest.entries.push_back(JCPackageManifestEntry{JCPackageManifestEntryKind::manifest,
                                                      "manifests/m.csv", 7, 0x22ull});

    const std::uint64_t hash_a = manifest.canonical_hash();
    const std::uint64_t hash_b = manifest.canonical_hash();
    REQUIRE(hash_a == hash_b);

    const std::string report_a = manifest.to_report();
    const std::string report_b = manifest.to_report();
    REQUIRE(report_a == report_b);
    REQUIRE(report_a.find("jc_package_manifest\n") == 0);
    REQUIRE(report_a.find("package_name=justgodot-package\n") != std::string::npos);
    REQUIRE(report_a.find("cache_key=0x0123456789abcdef\n") != std::string::npos);
    REQUIRE(report_a.find("entry_count=2\n") != std::string::npos);
    REQUIRE(report_a.find(
                "generated_resource assets/meshes/a.scn size=100 hash=0x0000000000000011\n") !=
            std::string::npos);
    REQUIRE(report_a.find("manifest manifests/m.csv size=7 hash=0x0000000000000022\n") !=
            std::string::npos);
    REQUIRE(report_a.find("manifest_hash=0x") != std::string::npos);

    // Reordering the entries changes the canonical hash (order is significant).
    JCPackageManifest reordered = manifest;
    std::swap(reordered.entries[0], reordered.entries[1]);
    REQUIRE(reordered.canonical_hash() != hash_a);
    REQUIRE(reordered.to_report() != report_a);

    // A changed cache key or entry hash also changes the hash.
    JCPackageManifest recached = manifest;
    recached.cache_key += 1;
    REQUIRE(recached.canonical_hash() != hash_a);
    JCPackageManifest rehashed = manifest;
    rehashed.entries[0].content_hash += 1;
    REQUIRE(rehashed.canonical_hash() != hash_a);
}

TEST_CASE("manifest validator rejects absolute, escaping and source-tree paths", "[archive]") {
    const std::string_view source_root = "sourcetree";

    const std::vector<std::string> bad_paths = {
        "",               // empty
        "/etc/passwd",    // absolute
        "/assets/x.scn",  // absolute
        "C:/tools/x.scn", // drive prefix
        "assets\\x.scn",  // backslash
        "../escape.scn",  // escapes the package root
        "assets/../../x", // escapes mid-path
        "./x.scn",        // "." segment
        "assets//x.scn",  // empty segment
        "assets/x/",      // trailing empty segment
    };
    for (const std::string &path : bad_paths) {
        JCPackageManifestEntry entry;
        entry.path = path;
        auto rejected = jc_validate_package_manifest_entry(entry, source_root);
        REQUIRE_FALSE(rejected);
        REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
        REQUIRE_FALSE(rejected.error().reason.empty());
    }

    // Hardcoded source-tree path: an entry under the source root is rejected
    // (with or without trailing separator / leading "./" on the root).
    JCPackageManifestEntry source_entry;
    source_entry.path = "sourcetree/game/pc.tab";
    REQUIRE_FALSE(jc_validate_package_manifest_entry(source_entry, source_root));
    REQUIRE_FALSE(jc_validate_package_manifest_entry(source_entry, "sourcetree/"));
    REQUIRE_FALSE(jc_validate_package_manifest_entry(source_entry, "./sourcetree"));
    // The root itself is rejected too.
    JCPackageManifestEntry root_entry;
    root_entry.path = "sourcetree";
    REQUIRE_FALSE(jc_validate_package_manifest_entry(root_entry, source_root));
    // With an empty source root the check is disabled: the entry is fine.
    REQUIRE(jc_validate_package_manifest_entry(source_entry, ""));
}

TEST_CASE("jc_validate_package_manifest rejects empty names, bad and duplicate entries",
          "[archive]") {
    JCPackageManifest manifest;
    manifest.package_name = "pkg";
    manifest.entries.push_back(JCPackageManifestEntry{
        JCPackageManifestEntryKind::generated_resource, "assets/a.scn", 1, 1});
    manifest.entries.push_back(
        JCPackageManifestEntry{JCPackageManifestEntryKind::manifest, "manifests/m.csv", 2, 2});

    auto ok = jc_validate_package_manifest(manifest, "sourcetree");
    REQUIRE(ok);
    REQUIRE(ok.value().entries.size() == 2);

    // Empty package name.
    JCPackageManifest unnamed = manifest;
    unnamed.package_name.clear();
    auto no_name = jc_validate_package_manifest(unnamed);
    REQUIRE_FALSE(no_name);
    REQUIRE(no_name.error().code == JCErrorCode::invalid_argument);

    // A bad entry is named by index in the reason.
    JCPackageManifest with_bad = manifest;
    with_bad.entries[1].path = "/abs/path";
    auto bad = jc_validate_package_manifest(with_bad, "sourcetree");
    REQUIRE_FALSE(bad);
    REQUIRE(bad.error().code == JCErrorCode::invalid_argument);
    REQUIRE(bad.error().reason.find("entry 1") != std::string::npos);

    // Duplicate paths are ambiguous and rejected.
    JCPackageManifest duplicated = manifest;
    duplicated.entries[1].path = duplicated.entries[0].path;
    auto dup = jc_validate_package_manifest(duplicated);
    REQUIRE_FALSE(dup);
    REQUIRE(dup.error().code == JCErrorCode::invalid_argument);
    REQUIRE(dup.error().reason.find("share the path") != std::string::npos);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------
TEST_CASE("corpus: package cache key over the shipped pc.tab when JC_GAME_ROOT is set",
          "[archive][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // The gate hashes the real pc.tab bytes plus the ordered pc*.arc
    // (name, on-disk size) entries; content hashes stay 0 here because full
    // content hashing is the packaging pipeline's job (a follow-up), and the
    // gate tests key sensitivity, not content hashing.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const std::filesystem::path tab_path = dir / "pc.tab";
    if (!std::filesystem::exists(tab_path)) {
        INFO("skipped: no pc.tab under " << dir.string());
        return;
    }
    std::ifstream tab_file(tab_path, std::ios::binary);
    REQUIRE(tab_file.good());
    const std::vector<std::uint8_t> tab((std::istreambuf_iterator<char>(tab_file)),
                                        std::istreambuf_iterator<char>());
    REQUIRE(tab.size() >= 12);

    // archive_count lives at byte offset 8 of the pc.tab header.
    std::uint32_t archive_count =
        static_cast<std::uint32_t>(tab[8]) | (static_cast<std::uint32_t>(tab[9]) << 8U) |
        (static_cast<std::uint32_t>(tab[10]) << 16U) | (static_cast<std::uint32_t>(tab[11]) << 24U);
    if (archive_count == 0 || archive_count > 16) {
        INFO("skipped: unexpected pc.tab archive_count " << archive_count);
        return;
    }

    std::vector<JCPackageArcEntry> arcs;
    for (std::uint32_t index = 0; index < archive_count; ++index) {
        const std::filesystem::path arc_path = dir / ("pc" + std::to_string(index) + ".arc");
        if (!std::filesystem::exists(arc_path)) {
            INFO("skipped: missing " << arc_path.string());
            return;
        }
        arcs.push_back(make_arc("pc" + std::to_string(index) + ".arc",
                                std::filesystem::file_size(arc_path), 0));
    }

    // Determinism: identical inputs -> identical key.
    const std::uint64_t base =
        jc_compute_package_cache_key(tab, arcs, "importer_schema_gate_v1", "corpus_gate");
    REQUIRE(base ==
            jc_compute_package_cache_key(tab, arcs, "importer_schema_gate_v1", "corpus_gate"));
    REQUIRE(base != 0);

    // Sensitivity: one flipped pc.tab byte changes the key.
    std::vector<std::uint8_t> flipped = tab;
    flipped[tab.size() / 2] ^= 0x01U;
    REQUIRE(jc_compute_package_cache_key(flipped, arcs, "importer_schema_gate_v1", "corpus_gate") !=
            base);

    // Sensitivity: reordering the arc list changes the key.
    if (arcs.size() >= 2) {
        std::vector<JCPackageArcEntry> swapped = arcs;
        std::swap(swapped[0], swapped[1]);
        REQUIRE(jc_compute_package_cache_key(tab, swapped, "importer_schema_gate_v1",
                                             "corpus_gate") != base);
    }
}
