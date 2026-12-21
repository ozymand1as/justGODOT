#pragma once

#include "archive/package_cache.hpp"
#include "archive/pc_tab_reader.hpp"
#include "core/jc_error.hpp"
#include "runtime/spawn_realizer.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Archive content service — docs/playability-plan.md W1.1: the read-only
// name -> bytes service over the original installation's pc.tab + pc*.arc
// archives, owning the ArchiveReader and the PackageCache key and exposing a
// read-only content handle (the JCArchiveAssetResolver) to the game bridge,
// the session and the future world/spawn wiring (W1.2 mapping report, W1.3
// terrain, W1.4 scene assembly, W1.6 spawn orchestration).
//
// Provenance (docs/playability-plan.md section 8): NATIVE ORCHESTRATION over
// DECODED archives. Every payload this service returns is decoded evidence:
// ArchiveReader reads bounded ranges of the shipped pc*.arc stream (the
// multi-gigabyte stream is never read or mapped whole), and the resolver's
// match order is deterministic — pc.tab record order, then SARC entry order,
// '\' equals '/', bare basenames match full build paths, case-insensitive,
// FIRST match wins (the documented JCArchiveAssetResolver semantics). No
// original-engine claim is made anywhere in this file.
//
// Layering (the JCGameBridge pattern):
//
// - just_godot::JCGameContent — the pure C++ service (no Godot types):
//   opens the archive, serves lookups, pins the package cache key and owns
//   the ArchiveReader + JCArchiveAssetResolver handles. Unit-tested without
//   a running engine (tests/cpp/test_game_content.cpp).
// - godot::JCGameContent — the Godot-facing RefCounted registered in
//   ClassDB as "JCGameContent" (like every other bridge): thin Variant
//   mapping over the pure service, covered by the extension smoke test and
//   godot/tests/test_game_content.gd.
//
// Read-only contract: the service never writes. open() reads pc.tab +
// pc*.arc (bounded) and nothing else; no cache files are written in this
// step. Cache-directory policy (W13 territory): converted/cached content
// belongs OUTSIDE the installation (user:// or a build directory), never
// inside the install root; this step delivers the deterministic key +
// validity API only, no file-backed caching.
//
// Root resolution convention (matches the corpus tests —
// tests/cpp/test_archive_reader.cpp and friends): the install root names
// either the directory holding Archives/ (pc.tab + pc0.arc..pcN.arc inside)
// or the Archives directory itself; jc_resolve_archive_directory picks
// whichever carries pc.tab. An empty root falls back to the JC_GAME_ROOT
// environment variable at the Godot layer (the asset_manifest.gd and corpus
// test convention); the pure layer takes explicit paths only.
// ---------------------------------------------------------------------------

namespace just_godot {

// --- pure path seam ----------------------------------------------------------

// Resolves an install root to the archive directory: `root/Archives` when
// `root/Archives/pc.tab` exists, otherwise `root` when `root/pc.tab` exists,
// otherwise a structured invalid_argument error naming both candidates.
// Existence checks only — no file is read here (ArchiveReader::open_directory
// does the real open and reports io/malformed failures). Pure: no wall clock.
[[nodiscard]] JCResult<std::filesystem::path>
jc_resolve_archive_directory(const std::filesystem::path &root);

// The cache-key labels pinned by the content service. The repository records
// the engine build in godot-version.txt (4.4.stable.mono.official....); the
// service pins that same string so its key matches the packaging pipeline's
// for the same installation (the pipeline passes the engine's real version at
// package time — W13). The importer schema label matches the package_cache
// tests' canonical "importer_schema_v1".
inline constexpr std::string_view kJCGameContentImporterSchema = "importer_schema_v1";
inline constexpr std::string_view kJCGameContentGodotVersion = "4.4.stable.mono.official.4c311cbee";

// W13.2 archive/cache instrumentation: the lookup census of one content
// service. A "lookup" is one name/record/entry resolution; a "hit" returned
// bytes, a "miss" was the labelled absent case and an "error" was a failed
// lookup (io/malformed/out_of_range). `bytes` sums the payload sizes of the
// hits. Deterministic counters only (no wall clock).
struct JCGameContentCounters {
    std::uint64_t lookups = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t errors = 0;
    std::uint64_t bytes = 0;

    bool operator==(const JCGameContentCounters &other) const = default;
};

// --- pure content service -----------------------------------------------------

// One opened installation: the ArchiveReader, the JCArchiveAssetResolver
// over it and the deterministic package cache key. Constructed only through
// open(); movable (the reader and the resolver are heap objects owned by
// shared_ptr, so moving the service never moves the objects the resolver
// borrows). Non-copyable. Read-only: no method writes anything.
//
// Diagnostics note: ArchiveReader exposes the pc.tab record count and the
// arc names/sizes, so record_count()/arc_count() are served; the SARC entry
// count is NOT exposed by ArchiveReader and is deliberately skipped here
// rather than adding a new archive API (walk entry_count over the records if
// a census is ever needed — the archive corpus test does exactly that).
class JCGameContent {
public:
    // Opens the installation at `root` (the corpus convention above; an
    // empty root resolves to nothing and errors). Steps: resolve the archive
    // directory, open ArchiveReader::open_directory, re-read the shipped
    // pc.tab image read-only (ArchiveReader deliberately does not expose the
    // raw image; the cache key must cover the shipped bytes), build the
    // ordered arc entry list in stream order and compute the deterministic
    // package cache key. The resolver handle borrows the reader; both are
    // owned here and die together. Errors are forwarded verbatim (invalid_
    // argument from the path seam, io/malformed from ArchiveReader or the
    // pc.tab re-read).
    [[nodiscard]] static JCResult<JCGameContent> open(const std::filesystem::path &root);

    JCGameContent(const JCGameContent &) = delete;
    JCGameContent &operator=(const JCGameContent &) = delete;
    JCGameContent(JCGameContent &&) noexcept = default;
    JCGameContent &operator=(JCGameContent &&) noexcept = default;

    // The root and the resolved archive directory, as opened.
    const std::filesystem::path &root() const noexcept { return root_; }
    const std::filesystem::path &archive_directory() const noexcept { return archive_directory_; }

    // --- lookups ---------------------------------------------------------------

    // Name -> encoded bytes through the owned JCArchiveAssetResolver:
    // record order then entry order, first match wins, '\' equals '/',
    // basenames match full build paths, case-insensitive. ok(bytes) — the
    // asset exists; ok(nullopt) — a labelled miss; err — the lookup itself
    // failed (io/malformed). Deterministic: the same name always yields the
    // same bytes or the same miss.
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve(std::string_view name) const;

    // True when at least one archive entry matches `name` (the resolver's
    // match semantics). Backed by ArchiveReader::find_entries — the entry
    // tables are read, never the payloads — so it is cheaper than resolve()
    // and never reports an io error (a failed lookup reads as false).
    [[nodiscard]] bool has(std::string_view name) const;

    // Typed conveniences. Each is resolve() plus, where the matching reader
    // parses cheaply, a provenance check that the bytes actually parse;
    // where parsing is expensive the bytes pass through unvalidated with a
    // per-method comment (the consumer's reader validates with a structured
    // error at load time). No new decoders are invented here.
    //
    // .blo: consumed by jc_parse_blo at the world loader (W1.4). Plain
    // delegation — world containers can be megabytes and re-parsing here
    // would double the loader's decode cost.
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_blo(std::string_view name) const;
    // .lod: consumed by jc_parse_lod at the world loader. Validated — a .lod
    // is a small text-line descriptor and jc_parse_lod is cheap, so a miss
    // is ok(nullopt), a parse failure is err(malformed) naming the entry and
    // the reason, and only bytes that parse are ok(bytes).
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_lod(std::string_view name) const;
    // .rbm: consumed by jc_parse_rbm at the mesh bridge. Plain delegation
    // (a full mesh parse here would double the mesh bridge's decode cost).
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_rbm(std::string_view name) const;
    // .dds: consumed by jc_decode_image at the texture bridge. Plain
    // delegation (a full image decode here would double the texture
    // bridge's decode cost).
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_dds(std::string_view name) const;
    // .bin: the settings-style Raw Property payloads (docs/decoding-
    // reference.md section 1.3; raw_property_parse_root_list is the intended
    // parser). Plain delegation — no consumer parses .bin yet, so there is
    // nothing to validate against.
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_bin(std::string_view name) const;
    // W6.4 AI content: authored behaviour graphs (.fsm), cooked behaviour
    // caches (.bfsm) and navigation graphs (.spg). Plain delegation like
    // .blo/.rbm: the behaviour/nav readers (jc_parse_fsm, jc_parse_cooked_fsm,
    // jc_parse_ai_graph) validate at load time in the game bridge, and a
    // double parse here would repeat the cooked container scan.
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_fsm(std::string_view name) const;
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_bfsm(std::string_view name) const;
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_ai_graph(std::string_view name) const;

    // The narrow additive record-id lookup (W2.1): pc.tab records are opaque
    // ids with no entry name, so name resolution cannot reach records like
    // the environment cube record 4021725589 (docs/decoding-reference.md
    // section 5.7). ok(bytes) on a hit; ok(nullopt) — the record is absent;
    // err — the lookup itself failed (io/malformed from ArchiveReader).
    // Deterministic: find_record is the binary search over the sorted pc.tab
    // ids and read_payload the bounded record-size read.
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_record(std::uint32_t id) const;

    // The additive (record id, entry name) SARC lookup (W4.4): find_record
    // the record, then ArchiveReader::read_entry (first entry-order match;
    // the reader's case/slash/basename rules apply). Same miss contract as
    // resolve_record for the RECORD: ok(nullopt) when absent; ok(bytes) on a
    // hit. An absent ENTRY is a lookup error (out_of_range naming the entry),
    // like read_entry — not a silent miss. Consumer: the W4.5 parachute clip
    // playback wiring (the clip SARC record 3684687211).
    [[nodiscard]] JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve_sarc_entry(std::uint32_t record_id, std::string_view entry_name) const;

    // The ordered `.blo` inventory (W1.4): the name of every `.blo` SARC
    // entry of the installation, in pc.tab record order then entry order
    // (deterministic; the same walk the reference's build_scene_index performs
    // over its container set). Suffix match is case-insensitive; the entry
    // name is kept verbatim (full build path as stored). Reads only SARC
    // header + entry tables (never payloads), so the cost is bounded by the
    // index size, and non-SARC/unreadable records are skipped exactly like
    // find_entries skips them (total: never fails). Duplicate names appear
    // once per entry hit (the mapping's first-payload-per-basename rule
    // handles duplicates downstream).
    std::vector<std::string> blo_inventory() const;

    // --- diagnostics -------------------------------------------------------------

    // pc.tab record count and arc count (stream order), from ArchiveReader.
    std::size_t record_count() const noexcept;
    std::size_t arc_count() const noexcept;
    std::span<const std::string> archive_names() const noexcept;
    std::span<const std::uint64_t> archive_sizes() const noexcept;

    // The deterministic package cache key (jc_compute_package_cache_key over
    // the shipped pc.tab bytes + the ordered arc entry list (name, size;
    // content hash labelled 0 — see the open() comment) + the pinned schema
    // and engine-version labels) and its canonical "0x" + 16 lowercase hex
    // digits form. Compare with jc_is_package_cache_valid for cache
    // validity; the key is non-zero for any opened installation.
    std::uint64_t cache_key() const noexcept { return cache_key_; }
    [[nodiscard]] std::string cache_key_text() const;

    // W13.2 archive/cache census: lookups, hits, misses, errors and hit
    // bytes accumulated since open(). Mutable instrumentation only (const
    // lookups count); it never changes a lookup's result.
    const JCGameContentCounters &counters() const noexcept { return counters_; }

    // --- read-only content handles ------------------------------------------------

    // The resolver the spawn realizer resolves through (W1.6): borrowed by
    // whoever attaches it (JCGameBridge attaches it to JCGameSession before
    // start_mission); owned here, so it outlives every attachment while the
    // service lives. Never null after a successful open().
    std::shared_ptr<const JCArchiveAssetResolver> archive_resolver() const noexcept {
        return resolver_;
    }
    // The opened reader itself, for the seams that need more than name ->
    // bytes (W1.2's .blo inventory indexes records/entries through it). All
    // ArchiveReader methods are const; treat the handle as read-only. Never
    // null after a successful open().
    std::shared_ptr<ArchiveReader> archive_reader() const noexcept { return reader_; }

private:
    JCGameContent() = default;

    std::shared_ptr<ArchiveReader> reader_;
    std::shared_ptr<const JCArchiveAssetResolver> resolver_;
    std::filesystem::path root_;
    std::filesystem::path archive_directory_;
    std::uint64_t cache_key_ = 0;
    // W13.2 instrumentation: mutated by the const lookups (counters only,
    // never a lookup result).
    mutable JCGameContentCounters counters_;
};

} // namespace just_godot

namespace godot {

// Resolves the install root for the content services: the explicit root
// wins; an empty root falls back to the JC_GAME_ROOT environment variable
// (the convention godot/scripts/asset_manifest.gd and the C++ corpus tests
// use). Returns "" when neither is set. Godot layer only — the pure service
// takes explicit paths.
String jc_game_content_effective_root(const String &root);

// The archive_info() census Dictionary for one content handle (nullptr ->
// the all-zero not-ready shape). Shared by the Godot-facing class and the
// game bridge so both report the identical fixed field order.
Dictionary jc_game_content_info_dictionary(const just_godot::JCGameContent *content);

// Godot-facing archive content service (W1.1): the Variant boundary over
// just_godot::JCGameContent, registered in ClassDB as "JCGameContent" (the
// JCGameBridge pattern: pure types in C++, Variant mapping here). One
// instance owns one opened installation (or none: open() has not run / failed).
//
// Result shapes (fixed field order; "error" is always the structured bridge
// shape {code, source, offset, reason, formatted}, empty on success):
//
// - open(): {disposition: "ok"|"error", root, archive_directory,
//   record_count, arc_count, cache_key, importer_schema, godot_version,
//   error}. Re-opening replaces the previous installation (nothing is
//   written; the old handles are released).
// - resolve(name): PackedByteArray — the matched entry's bytes; an EMPTY
//   array means miss, not-open or a lookup error (use the typed lookups or
//   archive_info() for the structured reason; has() separates miss from hit).
// - resolve_blo/lod/rbm/dds/bin(name): {disposition: "ok"|"miss"|"error",
//   name, size, error} — the typed gate over the same bytes resolve() would
//   return (resolve() for the bytes; the typed result carries the verdict).
//   resolve_lod reports err(malformed) when the bytes exist but do not parse.
// - resolve_fsm/resolve_bfsm/resolve_ai_graph(name): the same typed gate for
//   the W6.4 AI content; the bytes are parsed by JCGameBridge::load_*.
// - archive_info(): {ready, root, archive_directory, record_count,
//   arc_count, cache_key} — the diagnostics census (the SARC entry count is
//   skipped: ArchiveReader does not expose it; see the pure class comment).
//
// C++ handles (for JCGameBridge and the future world/spawn wiring):
// archive_resolver()/archive_reader() forward the pure service's read-only
// handles (null while not open).
//
// MAIN THREAD ONLY: the underlying ArchiveReader is safe for concurrent
// bounded reads, but this wrapper's open()/re-open path mutates state;
// keep calls on the main thread like every other bridge.
class JCGameContent : public RefCounted {
    GDCLASS(JCGameContent, RefCounted)

protected:
    static void _bind_methods();

public:
    JCGameContent();
    ~JCGameContent() override;

    // Opens the installation (W1.1). root: an explicit install root, or ""
    // to fall back to JC_GAME_ROOT; when neither resolves, a structured
    // invalid_argument error (nothing is opened). On success the service is
    // ready and the deterministic cache key is reported. Returns the open()
    // result shape above. Never crashes; never writes.
    Dictionary open(const String &root);

    // Name -> bytes (see the class comment for the empty-array contract).
    PackedByteArray resolve(const String &name);

    // True when at least one archive entry matches `name` (false while not
    // open).
    bool has(const String &name) const;

    // The ordered `.blo` inventory (W1.4): {disposition: "ok"|"error",
    // names: PackedStringArray of the entry names in pc.tab record then
    // entry order, count, error} — "error" (unsupported) while not open;
    // never fails once open (skipped records stay skipped, see the pure
    // method).
    Dictionary blo_inventory();

    // The typed conveniences (see the class comment and the pure class for
    // what each validates). All miss gracefully while not open.
    Dictionary resolve_blo(const String &name);
    Dictionary resolve_lod(const String &name);
    Dictionary resolve_rbm(const String &name);
    Dictionary resolve_dds(const String &name);
    Dictionary resolve_bin(const String &name);
    // W6.4 AI content: the same typed lookup gate for .fsm/.bfsm/.spg bytes.
    Dictionary resolve_fsm(const String &name);
    Dictionary resolve_bfsm(const String &name);
    Dictionary resolve_ai_graph(const String &name);

    // The narrow additive record-id lookup (W2.1; the pure class's
    // resolve_record): {disposition: "ok"|"miss"|"error", id, size, bytes,
    // error} — "ok" carries the record's full payload bytes (records have no
    // entry name, so there is no name-based resolve() for them); a negative
    // id is a structured invalid_argument error.
    Dictionary resolve_record(int64_t id);

    // The additive SARC entry lookup (W4.4; the pure class's
    // resolve_sarc_entry): {disposition: "ok"|"miss"|"error", id, name, size,
    // bytes, error}. "miss" only when the RECORD is absent; an absent entry
    // is "error" (out_of_range naming the entry), mirroring the typed
    // contract. A negative id is a structured invalid_argument error.
    Dictionary resolve_sarc_entry(int64_t id, const String &name);

    // True once open() has succeeded (and stays true across re-opens; a
    // failed re-open keeps the previous installation).
    bool ready() const;

    // The cache key in canonical "0x" + 16 hex form ("" while not open).
    String cache_key() const;

    // The diagnostics census (see the class comment for the fields).
    Dictionary archive_info() const;

    // The read-only content handles (null while not open): the resolver the
    // spawn realizer resolves through and the opened reader itself.
    std::shared_ptr<const just_godot::JCArchiveAssetResolver> archive_resolver() const;
    std::shared_ptr<just_godot::ArchiveReader> archive_reader() const;

private:
    std::unique_ptr<just_godot::JCGameContent> content_;
};

} // namespace godot
