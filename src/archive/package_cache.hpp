#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Package cache invalidation — docs/next-steps.md step 14 (M15): the
// deterministic cache key and packaging-manifest structure model for the
// generated-resource packaging pipeline.
//
// Contract:
//  - Inputs: the raw pc.tab bytes, the ORDERED list of pc*.arc entries
//    (name, on-disk size, caller-computed content hash), an importer_schema
//    version string and a Godot version string (the repository records the
//    engine build in godot-version.txt, e.g. "4.4.stable.mono.official....";
//    the packaging pipeline passes that string here).
//  - Outputs: a deterministic 64-bit cache key (canonical FNV-1a over a
//    length-prefixed encoding of those inputs), its hex form, a validity
//    comparison, and a manifest structure that can only carry generated
//    Godot resources and manifests.
//  - Errors: jc_compute_package_cache_key is total (a pure hash of whatever
//    bytes it is handed); the manifest validators are the fallible surface
//    and return JCResult/JCError (invalid_argument) with a structured reason.
//  - Provenance (docs/implementation-plan.md section 1.3): this seam decodes
//    no game content. The key covers shipped archive bytes (decoded evidence
//    at the archive layer, see archive/pc_tab_reader.hpp) and caller-supplied
//    version strings (native policy). Nothing here claims byte-identity with
//    any original packaging tool; the scheme is a labelled native
//    reimplementation ("native").
//
// Determinism: fixed field order, length-prefixed complete strings, no map
// iteration order, no wall clock, no randomness, no hidden globals.
// Identical inputs -> identical key. The ORDERED arc list is the
// determinism anchor: the arc list order is part of the hashed encoding, so
// a reordered list yields a different key (order is significant, exactly as
// the concatenated pc*.arc stream mapping in pc_tab_reader.hpp requires).
// ---------------------------------------------------------------------------

// One pc*.arc volume as the cache key sees it. `content_hash` is the
// caller's canonical hash of the volume bytes (the packaging pipeline
// computes it; this seam never re-hashes files). `name` is the shipped
// volume name, e.g. "pc0.arc"; the list order across entries is significant.
struct JCPackageArcEntry {
    std::string name;
    std::uint64_t size = 0;         // On-disk byte size of the volume.
    std::uint64_t content_hash = 0; // Caller-computed canonical hash of the bytes.
};

// Computes the packaging cache key over (pc.tab bytes + ordered arc entries
// + importer_schema + Godot version). The encoding is: domain tag, then
// length-prefixed pc.tab bytes, then the arc count followed by each entry in
// LIST ORDER (length-prefixed name, size, content hash), then the
// length-prefixed importer_schema and godot_version strings. Identical
// inputs -> identical key; any changed byte, size, hash, arc order, schema
// or engine version -> a different key with overwhelming probability (FNV-1a
// is not a cryptographic guarantee; it is the repository's canonical
// determinism hash, same encoding as the other seams).
// Total: empty inputs hash to a valid key; callers that require non-empty
// pc.tab bytes reject them upstream (pc.tab parsing lives in
// archive/pc_tab_reader.hpp).
std::uint64_t jc_compute_package_cache_key(std::span<const std::uint8_t> pc_tab_bytes,
                                           std::span<const JCPackageArcEntry> ordered_arcs,
                                           std::string_view importer_schema,
                                           std::string_view godot_version) noexcept;

// Formats a cache key as "0x" + 16 lowercase hex digits (canonical display
// form for manifests and logs). Deterministic for a given key.
std::string jc_format_package_cache_key(std::uint64_t key);

// Parses the exact canonical form produced by jc_format_package_cache_key
// ("0x" prefix + 16 lowercase hex digits). Errors: invalid_argument for any
// other input (bare hex, uppercase, wrong width, missing prefix).
JCResult<std::uint64_t> jc_parse_package_cache_key(std::string_view text);

// Cache validity: true only when both keys are non-zero and equal. A stored
// key of 0 means "no cached package" and a current key of 0 means "no key
// computed"; either way the cache is invalid. Equal non-zero keys -> valid.
bool jc_is_package_cache_valid(std::uint64_t stored_key, std::uint64_t current_key) noexcept;

// ---------------------------------------------------------------------------
// Packaging manifest structure model (docs/next-steps.md step 14):
// "generated Godot resources + manifests only — no original files unless
// user-supplied locally; converted content uncommitted; no hardcoded
// source-tree path."
//
// The STRUCTURE enforces the first rule: the entry-kind enumeration has
// exactly two members (generated_resource, manifest). There is deliberately
// no "original_file" kind, so a manifest cannot carry original archive
// content by construction. Original files enter a package only when the user
// supplies them locally — a packaging policy outside this structure.
// Converted content is uncommitted: generated_resource entries describe
// outputs the importer produces at package time; the manifest records them
// but the repository never commits the converted bytes.
// ---------------------------------------------------------------------------

// What a manifest entry describes. Canonical lowercase names:
// "generated_resource", "manifest". jc_package_manifest_entry_kind_name
// returns the name, or nullptr for an out-of-range enumerator.
enum class JCPackageManifestEntryKind : std::uint8_t {
    generated_resource, // Generated Godot resource output (.scn/.tres/...).
    manifest,           // Deterministic manifest record (text/csv/json).
};

const char *jc_package_manifest_entry_kind_name(JCPackageManifestEntryKind kind) noexcept;

// One manifest entry: a generated resource or manifest, addressed by a
// package-relative path. `path` must be relative, slash-separated, free of
// "." / ".." / empty segments and free of backslashes; `content_hash` is the
// caller's canonical hash of the generated bytes and `size` their byte size.
struct JCPackageManifestEntry {
    JCPackageManifestEntryKind kind = JCPackageManifestEntryKind::generated_resource;
    std::string path;
    std::uint64_t size = 0;
    std::uint64_t content_hash = 0;
};

// Validates one entry. Errors (invalid_argument, source "package_manifest"):
//  - an unknown entry kind;
//  - an empty path, an absolute path (leading '/' or '\\', or a Windows
//    drive prefix such as "C:"), any backslash, or any "." / ".." / empty
//    path segment (the path must stay inside the package root);
//  - when `source_root` is non-empty: a path that lies under `source_root`
//    (after stripping a leading "./" from the entry path and a trailing '/'
//    from source_root) — a hardcoded source-tree path. An empty source_root
//    disables this check; the packaging pipeline passes the real source-tree
//    root to catch entries written against the development tree.
// On success returns a copy of the entry. Pure string logic: no filesystem
// access, no wall clock.
JCResult<JCPackageManifestEntry>
jc_validate_package_manifest_entry(const JCPackageManifestEntry &entry,
                                   std::string_view source_root = {});

// A complete packaging manifest: package name, the cache key of the inputs
// that produced it, and the entries in canonical (caller) order. The list
// order is part of the canonical hash: reordering entries changes it.
struct JCPackageManifest {
    std::string package_name;
    std::uint64_t cache_key = 0; // 0 = unknown/not yet computed (allowed).
    std::vector<JCPackageManifestEntry> entries;

    // Canonical FNV-1a hash over the fixed field order: package name, cache
    // key, entry count, then each entry (kind, path, size, content hash) in
    // list order. Identical manifests -> identical hash; reordered entries
    // -> different hash.
    std::uint64_t canonical_hash() const noexcept;

    // Canonical text report: fixed field order, one line per field:
    //   jc_package_manifest
    //   package_name=<name>
    //   cache_key=0x<hex16>
    //   entry_count=<n>
    //   <kind> <path> size=<n> hash=0x<hex16>   (one line per entry)
    //   manifest_hash=0x<hex16>
    // Deterministic for identical manifests; no wall clock, no floats.
    std::string to_report() const;
};

// Validates a whole manifest: a non-empty package name, every entry via
// jc_validate_package_manifest_entry (with `source_root`), and no duplicate
// entry paths (two entries sharing one path are ambiguous). Errors name the
// offending entry index in the reason. On success returns a copy of the
// manifest. Pure logic: no filesystem access.
JCResult<JCPackageManifest> jc_validate_package_manifest(const JCPackageManifest &manifest,
                                                         std::string_view source_root = {});

} // namespace just_godot
