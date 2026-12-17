#include "archive/package_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as pc_tab_reader.cpp / save_system.cpp: length-prefixed
// complete strings, fixed field order, no hash-container iteration order.
// The helpers are file-local by design — the seams do not share a hash
// utility.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Canonical domain tags: mixed first so a cache key and a manifest hash
// never collide across domains.
constexpr const char *kCacheKeyDomain = "jc_package_cache_key";
constexpr const char *kManifestDomain = "jc_package_manifest";

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_bytes(std::uint64_t &hash, const std::uint8_t *data, std::size_t size) noexcept {
    for (std::size_t index = 0; index < size; ++index) {
        mix_byte(hash, data[index]);
    }
}

void mix_span(std::uint64_t &hash, std::span<const std::uint8_t> bytes) noexcept {
    mix_bytes(hash, bytes.data(), bytes.size());
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    mix_bytes(hash, reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
}

std::string format_u64_hex(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(18);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0xFU]);
    }
    return out;
}

JCError make_error(JCErrorCode code, std::string_view source, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

// Splits `path` on '/' into segments. Canonical package paths never contain
// "." / ".." / empty segments; the validator rejects those.
std::vector<std::string_view> split_path(std::string_view path) {
    std::vector<std::string_view> segments;
    std::size_t start = 0;
    while (true) {
        const std::size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) {
            segments.push_back(path.substr(start));
            break;
        }
        segments.push_back(path.substr(start, slash - start));
        start = slash + 1;
    }
    return segments;
}

} // namespace

std::uint64_t jc_compute_package_cache_key(std::span<const std::uint8_t> pc_tab_bytes,
                                           std::span<const JCPackageArcEntry> ordered_arcs,
                                           std::string_view importer_schema,
                                           std::string_view godot_version) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_string(hash, kCacheKeyDomain);
    mix_u64(hash, static_cast<std::uint64_t>(pc_tab_bytes.size()));
    mix_span(hash, pc_tab_bytes);
    mix_u64(hash, static_cast<std::uint64_t>(ordered_arcs.size()));
    // The arc list ORDER is part of the encoding: reordering changes the key.
    for (const JCPackageArcEntry &arc : ordered_arcs) {
        mix_string(hash, arc.name);
        mix_u64(hash, arc.size);
        mix_u64(hash, arc.content_hash);
    }
    mix_string(hash, importer_schema);
    mix_string(hash, godot_version);
    return hash;
}

std::string jc_format_package_cache_key(std::uint64_t key) {
    return format_u64_hex(key);
}

JCResult<std::uint64_t> jc_parse_package_cache_key(std::string_view text) {
    if (text.size() != 18 || text.compare(0, 2, "0x") != 0) {
        return JCResult<std::uint64_t>::err(
            make_error(JCErrorCode::invalid_argument, "package_cache_key",
                       "cache key must be \"0x\" + 16 lowercase hex digits"));
    }
    for (std::size_t index = 2; index < text.size(); ++index) {
        if (!is_hex_digit(text[index])) {
            return JCResult<std::uint64_t>::err(
                make_error(JCErrorCode::invalid_argument, "package_cache_key",
                           "cache key must be \"0x\" + 16 lowercase hex digits"));
        }
    }
    std::uint64_t value = 0;
    for (std::size_t index = 2; index < text.size(); ++index) {
        const char c = text[index];
        const std::uint64_t digit = static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
        value = (value << 4) | digit;
    }
    return JCResult<std::uint64_t>::ok(value);
}

bool jc_is_package_cache_valid(std::uint64_t stored_key, std::uint64_t current_key) noexcept {
    // 0 is the "no cache" / "no key" sentinel on both sides.
    return stored_key != 0 && current_key != 0 && stored_key == current_key;
}

const char *jc_package_manifest_entry_kind_name(JCPackageManifestEntryKind kind) noexcept {
    switch (kind) {
    case JCPackageManifestEntryKind::generated_resource:
        return "generated_resource";
    case JCPackageManifestEntryKind::manifest:
        return "manifest";
    }
    return nullptr;
}

JCResult<JCPackageManifestEntry>
jc_validate_package_manifest_entry(const JCPackageManifestEntry &entry,
                                   std::string_view source_root) {
    if (jc_package_manifest_entry_kind_name(entry.kind) == nullptr) {
        return JCResult<JCPackageManifestEntry>::err(make_error(
            JCErrorCode::invalid_argument, "package_manifest", "unknown manifest entry kind"));
    }
    if (entry.path.empty()) {
        return JCResult<JCPackageManifestEntry>::err(make_error(
            JCErrorCode::invalid_argument, "package_manifest", "manifest entry path is empty"));
    }
    // Absolute paths and Windows drive prefixes hardcode a location outside
    // the package; backslashes are not part of canonical package paths.
    const char first = entry.path.front();
    if (first == '/' || first == '\\') {
        return JCResult<JCPackageManifestEntry>::err(
            make_error(JCErrorCode::invalid_argument, "package_manifest",
                       "manifest entry path must be package-relative, not absolute"));
    }
    if (entry.path.find('\\') != std::string::npos) {
        return JCResult<JCPackageManifestEntry>::err(
            make_error(JCErrorCode::invalid_argument, "package_manifest",
                       "manifest entry path must use '/' separators only"));
    }
    if (entry.path.size() >= 2 && entry.path[1] == ':') {
        return JCResult<JCPackageManifestEntry>::err(
            make_error(JCErrorCode::invalid_argument, "package_manifest",
                       "manifest entry path must not carry a drive prefix"));
    }
    // "." / ".." / empty segments escape or de-canonicalize the path.
    for (const std::string_view segment : split_path(entry.path)) {
        if (segment.empty() || segment == "." || segment == "..") {
            return JCResult<JCPackageManifestEntry>::err(
                make_error(JCErrorCode::invalid_argument, "package_manifest",
                           "manifest entry path must not contain \".\", \"..\" or empty segments"));
        }
    }
    // Hardcoded source-tree path: reject entries written against the
    // development tree instead of the package root.
    if (!source_root.empty()) {
        std::string_view normalized_root = source_root;
        while (normalized_root.size() >= 2 && normalized_root.compare(0, 2, "./") == 0) {
            normalized_root.remove_prefix(2);
        }
        while (normalized_root.size() > 1 && normalized_root.back() == '/') {
            normalized_root.remove_suffix(1);
        }
        std::string_view path = entry.path;
        while (path.size() >= 2 && path.compare(0, 2, "./") == 0) {
            path.remove_prefix(2);
        }
        const bool under_root = path == normalized_root ||
                                (path.size() > normalized_root.size() &&
                                 path.compare(0, normalized_root.size(), normalized_root) == 0 &&
                                 path[normalized_root.size()] == '/');
        if (under_root) {
            return JCResult<JCPackageManifestEntry>::err(
                make_error(JCErrorCode::invalid_argument, "package_manifest",
                           "manifest entry path lies under the source-tree root "
                           "(hardcoded source-tree path)"));
        }
    }
    return JCResult<JCPackageManifestEntry>::ok(entry);
}

std::uint64_t JCPackageManifest::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_string(hash, kManifestDomain);
    mix_string(hash, package_name);
    mix_u64(hash, cache_key);
    mix_u64(hash, static_cast<std::uint64_t>(entries.size()));
    for (const JCPackageManifestEntry &entry : entries) {
        mix_u64(hash, static_cast<std::uint64_t>(entry.kind));
        mix_string(hash, entry.path);
        mix_u64(hash, entry.size);
        mix_u64(hash, entry.content_hash);
    }
    return hash;
}

std::string JCPackageManifest::to_report() const {
    std::string report;
    report += "jc_package_manifest\n";
    report += "package_name=";
    report += package_name;
    report += "\ncache_key=";
    report += format_u64_hex(cache_key);
    report += "\nentry_count=";
    report += std::to_string(entries.size());
    for (const JCPackageManifestEntry &entry : entries) {
        report += "\n";
        report += jc_package_manifest_entry_kind_name(entry.kind);
        report += ' ';
        report += entry.path;
        report += " size=";
        report += std::to_string(entry.size);
        report += " hash=";
        report += format_u64_hex(entry.content_hash);
    }
    report += "\nmanifest_hash=";
    report += format_u64_hex(canonical_hash());
    report += "\n";
    return report;
}

JCResult<JCPackageManifest> jc_validate_package_manifest(const JCPackageManifest &manifest,
                                                         std::string_view source_root) {
    if (manifest.package_name.empty()) {
        return JCResult<JCPackageManifest>::err(make_error(
            JCErrorCode::invalid_argument, "package_manifest", "manifest package_name is empty"));
    }
    for (std::size_t index = 0; index < manifest.entries.size(); ++index) {
        const JCPackageManifestEntry &entry = manifest.entries[index];
        auto validated = jc_validate_package_manifest_entry(entry, source_root);
        if (!validated) {
            JCError error = validated.error();
            error.reason =
                "entry " + std::to_string(index) + " ('" + entry.path + "'): " + error.reason;
            return JCResult<JCPackageManifest>::err(std::move(error));
        }
    }
    // Duplicate paths are ambiguous: two entries may never share one path.
    for (std::size_t outer = 0; outer < manifest.entries.size(); ++outer) {
        for (std::size_t inner = outer + 1; inner < manifest.entries.size(); ++inner) {
            if (manifest.entries[outer].path == manifest.entries[inner].path) {
                return JCResult<JCPackageManifest>::err(make_error(
                    JCErrorCode::invalid_argument, "package_manifest",
                    "manifest entries " + std::to_string(outer) + " and " + std::to_string(inner) +
                        " share the path '" + manifest.entries[outer].path + "'"));
            }
        }
    }
    return JCResult<JCPackageManifest>::ok(manifest);
}

} // namespace just_godot
