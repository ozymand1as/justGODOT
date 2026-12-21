#include "extension/game_content.hpp"

#include "assets/lod_reader.hpp"

#include <godot_cpp/classes/os.hpp>

#include <cstring>
#include <fstream>
#include <utility>

// ---------------------------------------------------------------------------
// Pure half: just_godot::JCGameContent — the W1.1 read-only archive content
// service. See the header comment for the provenance (NATIVE orchestration
// over decoded archives) and the read-only contract.
// ---------------------------------------------------------------------------

namespace just_godot {
namespace {

// pc.tab is small (12-byte header + 16 bytes per record; ~112 KB for the
// 7000-record bundle). Cap the read far above the bundle size and reject
// anything larger instead of allocating speculatively.
constexpr std::uint64_t kMaxPcTabBytes = 16ull * 1024ull * 1024ull;

// Reads one complete file (the shipped pc.tab image) bounded by the cap
// above. Read-only; errors are io (stat/open/read failure) or malformed (an
// absurd size).
JCResult<std::vector<std::uint8_t>> read_pc_tab_image(const std::filesystem::path &path) {
    using Res = JCResult<std::vector<std::uint8_t>>;
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        return Res::err(JCError{JCErrorCode::io, "game_content", 0,
                                "cannot stat pc.tab: " + path.string() + ": " + ec.message()});
    }
    if (size > kMaxPcTabBytes) {
        return Res::err(JCError{JCErrorCode::malformed, "game_content", 0,
                                "pc.tab is larger than the content-service cap: " + path.string()});
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return Res::err(JCError{JCErrorCode::io, "game_content", 0,
                                "cannot open pc.tab for reading: " + path.string()});
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (size > 0) {
        file.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size));
        if (!file) {
            return Res::err(JCError{JCErrorCode::io, "game_content", 0,
                                    "pc.tab read failed: " + path.string()});
        }
    }
    return Res::ok(std::move(bytes));
}

// Case-insensitive ASCII suffix check (the .blo inventory filter rule).
bool ends_with_ignore_case(std::string_view text, std::string_view suffix) {
    if (suffix.size() > text.size()) {
        return false;
    }
    const std::string_view tail = text.substr(text.size() - suffix.size());
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        char left = tail[index];
        char right = suffix[index];
        if (left >= 'A' && left <= 'Z') {
            left = static_cast<char>(left + 32);
        }
        if (right >= 'A' && right <= 'Z') {
            right = static_cast<char>(right + 32);
        }
        if (left != right) {
            return false;
        }
    }
    return true;
}

} // namespace

JCResult<std::filesystem::path> jc_resolve_archive_directory(const std::filesystem::path &root) {
    using Res = JCResult<std::filesystem::path>;
    if (!std::filesystem::is_directory(root)) {
        return Res::err(JCError{JCErrorCode::invalid_argument, "game_content", 0,
                                "the install root is not a directory: " + root.string()});
    }
    // Corpus convention (tests/cpp/test_archive_reader.cpp and friends): the
    // root names either the directory holding Archives/ or the Archives
    // directory itself — whichever carries pc.tab wins. Existence checks
    // only; ArchiveReader::open_directory does the real open.
    const std::filesystem::path nested = root / "Archives";
    if (std::filesystem::exists(nested / "pc.tab")) {
        return Res::ok(nested);
    }
    if (std::filesystem::exists(root / "pc.tab")) {
        return Res::ok(root);
    }
    return Res::err(JCError{JCErrorCode::invalid_argument, "game_content", 0,
                            "no pc.tab under '" + root.string() + "' (checked '" +
                                (nested / "pc.tab").string() + "' and '" +
                                (root / "pc.tab").string() + "')"});
}

JCResult<JCGameContent> JCGameContent::open(const std::filesystem::path &root) {
    using Res = JCResult<JCGameContent>;
    auto directory = jc_resolve_archive_directory(root);
    if (!directory.has_value()) {
        return Res::err(std::move(directory.error()));
    }
    auto reader = ArchiveReader::open_directory(directory.value());
    if (!reader.has_value()) {
        return Res::err(std::move(reader.error()));
    }
    // The cache key covers the shipped pc.tab bytes. ArchiveReader
    // deliberately does not expose the raw image, so re-read it read-only
    // (a small index file; the cap above rejects anything implausible).
    auto tab = read_pc_tab_image(directory.value() / "pc.tab");
    if (!tab.has_value()) {
        return Res::err(std::move(tab.error()));
    }
    // The ordered arc entry list in stream order. The volume content hash is
    // NOT computed here: hashing multi-gigabyte pc*.arc volumes on every
    // open is the packaging pipeline's job (W13), so the entries carry name +
    // on-disk size with a labelled 0 hash. The key therefore covers the
    // shipped pc.tab bytes + the arc names/sizes/order + the pinned schema
    // and engine-version labels — deterministic, and any changed byte, size,
    // order or label changes it.
    std::vector<JCPackageArcEntry> arcs;
    const std::span<const std::string> names = reader.value().archive_names();
    const std::span<const std::uint64_t> sizes = reader.value().archive_sizes();
    arcs.reserve(names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        arcs.push_back(JCPackageArcEntry{names[index], sizes[index], 0});
    }
    const std::uint64_t key =
        jc_compute_package_cache_key(std::span<const std::uint8_t>(tab.value()), arcs,
                                     kJCGameContentImporterSchema, kJCGameContentGodotVersion);

    JCGameContent content;
    content.reader_ = std::make_shared<ArchiveReader>(std::move(reader.value()));
    // The resolver borrows the reader above; both are owned here and die
    // together, so every attachment outlived by the service stays valid.
    content.resolver_ = std::make_shared<JCArchiveAssetResolver>(*content.reader_);
    content.root_ = root;
    content.archive_directory_ = directory.value();
    content.cache_key_ = key;
    return Res::ok(std::move(content));
}

// --- lookups -------------------------------------------------------------------

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve(std::string_view name) const {
    // The resolver is the single source of truth for match semantics:
    // record order then entry order, first match wins, bounded payload read.
    auto outcome = resolver_->resolve(name);
    ++counters_.lookups;
    if (!outcome.has_value()) {
        ++counters_.errors;
    } else if (outcome.value().has_value()) {
        ++counters_.hits;
        counters_.bytes += outcome.value()->size();
    } else {
        ++counters_.misses;
    }
    return outcome;
}

bool JCGameContent::has(std::string_view name) const {
    if (name.empty()) {
        return false; // the resolver treats an empty name as a labelled miss
    }
    // find_entries reads entry tables only (never payloads), so this is the
    // cheap existence check; a failed lookup reads as false (no io error).
    const bool found = !reader_->find_entries(name).empty();
    ++counters_.lookups;
    if (found) {
        ++counters_.hits;
    } else {
        ++counters_.misses;
    }
    return found;
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_blo(std::string_view name) const {
    // Plain delegation: jc_parse_blo validates at the world loader (W1.4);
    // world containers can be megabytes and re-parsing here would double the
    // loader's decode cost. See the header comment.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_lod(std::string_view name) const {
    auto bytes = resolve(name);
    if (!bytes.has_value() || !bytes.value().has_value()) {
        return bytes; // forward lookup errors and labelled misses unchanged
    }
    // Provenance check: a .lod is a small text-line descriptor and
    // jc_parse_lod is cheap, so validate the bytes here. The consumer's
    // loader parses again at load time; the double parse is bounded and
    // small. Only bytes that parse are ok(bytes); anything else is a
    // structured malformed error naming the entry and the reason.
    const auto parsed = jc_parse_lod(*bytes.value(), name);
    if (!parsed.has_value()) {
        return JCResult<std::optional<std::vector<std::uint8_t>>>::err(
            JCError{JCErrorCode::malformed, std::string(name), 0,
                    "the resolved entry does not parse as .lod: " + parsed.error().reason});
    }
    return bytes;
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_rbm(std::string_view name) const {
    // Plain delegation: jc_parse_rbm validates at the mesh bridge; a full
    // mesh parse here would double that decode cost. See the header comment.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_dds(std::string_view name) const {
    // Plain delegation: jc_decode_image validates at the texture bridge; a
    // full image decode here would double that decode cost. See the header
    // comment.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_bin(std::string_view name) const {
    // Plain delegation: no consumer parses .bin yet (raw_property_
    // parse_root_list is the intended parser, docs/decoding-reference.md
    // section 1.3), so there is nothing to validate against.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_fsm(std::string_view name) const {
    // Plain delegation: jc_parse_fsm validates in the game bridge load path.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_bfsm(std::string_view name) const {
    // Plain delegation: the cooked container scan is not repeated here.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_ai_graph(std::string_view name) const {
    // Plain delegation: jc_parse_ai_graph validates in the game bridge load path.
    return resolve(name);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_record(std::uint32_t id) const {
    // The narrow additive record-id lookup (W2.1): find_record is the binary
    // search over the sorted pc.tab ids, read_payload the bounded
    // record-size read. An absent record is a labelled miss, not an error.
    const std::optional<PcTabRecord> record = reader_->find_record(id);
    ++counters_.lookups;
    if (!record.has_value()) {
        ++counters_.misses;
        return JCResult<std::optional<std::vector<std::uint8_t>>>::ok(std::nullopt);
    }
    auto payload = reader_->read_payload(*record);
    if (!payload.has_value()) {
        ++counters_.errors;
        return JCResult<std::optional<std::vector<std::uint8_t>>>::err(std::move(payload.error()));
    }
    ++counters_.hits;
    counters_.bytes += payload.value().size();
    return JCResult<std::optional<std::vector<std::uint8_t>>>::ok(std::move(payload.value()));
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCGameContent::resolve_sarc_entry(std::uint32_t record_id, std::string_view entry_name) const {
    // The additive (record id, entry name) lookup (W4.4): find_record the
    // record, then ArchiveReader::read_entry (first entry-order match). An
    // absent record is a labelled miss like resolve_record; an absent entry
    // is a lookup error (out_of_range naming the entry) — read_entry's own
    // contract, kept verbatim.
    const std::optional<PcTabRecord> record = reader_->find_record(record_id);
    ++counters_.lookups;
    if (!record.has_value()) {
        ++counters_.misses;
        return JCResult<std::optional<std::vector<std::uint8_t>>>::ok(std::nullopt);
    }
    auto payload = reader_->read_entry(*record, entry_name);
    if (!payload.has_value()) {
        ++counters_.errors;
        return JCResult<std::optional<std::vector<std::uint8_t>>>::err(std::move(payload.error()));
    }
    ++counters_.hits;
    counters_.bytes += payload.value().size();
    return JCResult<std::optional<std::vector<std::uint8_t>>>::ok(std::move(payload.value()));
}

std::vector<std::string> JCGameContent::blo_inventory() const {
    std::vector<std::string> names;
    for (const PcTabRecord &record : reader_->table().records()) {
        // Entry table only (header + entry table, never the payload): the
        // walk is bounded by the index size. Non-SARC/unreadable records are
        // skipped exactly like find_entries skips them (the total contract).
        const auto entries = reader_->list_sarc(record);
        if (!entries.has_value()) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            // The entry name is kept verbatim (full build path as stored);
            // duplicates appear once per entry hit and the mapping's
            // first-payload-per-basename rule handles them downstream.
            if (ends_with_ignore_case(entry.name, ".blo")) {
                names.push_back(entry.name);
            }
        }
    }
    return names;
}

// --- diagnostics -----------------------------------------------------------------

std::size_t JCGameContent::record_count() const noexcept {
    return reader_->table().records().size();
}

std::size_t JCGameContent::arc_count() const noexcept {
    return reader_->archive_names().size();
}

std::span<const std::string> JCGameContent::archive_names() const noexcept {
    return reader_->archive_names();
}

std::span<const std::uint64_t> JCGameContent::archive_sizes() const noexcept {
    return reader_->archive_sizes();
}

std::string JCGameContent::cache_key_text() const {
    return jc_format_package_cache_key(cache_key_);
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing half: JCGameContent — the Variant boundary over the pure
// service (the JCGameBridge pattern).
// ---------------------------------------------------------------------------

namespace godot {
namespace {

using LookupResult = just_godot::JCResult<std::optional<std::vector<std::uint8_t>>>;

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::string string_to_view(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

// The structured error Dictionary shared with the other bridges:
// {code, source, offset, reason, formatted}.
Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(just_godot::jc_error_code_name(error.code));
    error_info["source"] = string_from_view(error.source);
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = string_from_view(error.reason);
    error_info["formatted"] = string_from_view(error.format());
    return error_info;
}

// std::vector<uint8_t> -> PackedByteArray (the same copy pattern as the
// game bridge and the texture bridge).
PackedByteArray packed_from_bytes(const std::vector<std::uint8_t> &bytes) {
    PackedByteArray array;
    if (bytes.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(bytes.size()));
    std::memcpy(array.ptrw(), bytes.data(), bytes.size());
    return array;
}

// The typed-lookup result shape: {disposition: "ok"|"miss"|"error", name,
// size, error} (fixed field order; size is the byte count on "ok", 0
// otherwise). The bytes themselves come from resolve() — this result carries
// the verdict only.
Dictionary typed_lookup_result(const String &name, LookupResult resolved) {
    Dictionary result;
    result["disposition"] = String("error");
    result["name"] = name;
    result["size"] = static_cast<int64_t>(0);
    result["error"] = Dictionary();
    if (!resolved.has_value()) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    result["disposition"] = String("ok");
    result["size"] = static_cast<int64_t>(resolved.value()->size());
    return result;
}

// The not-open structured error shared by the typed lookups (the plain
// resolve() reports the same state as an empty PackedByteArray instead).
just_godot::JCError not_open_error() {
    return just_godot::JCError{just_godot::JCErrorCode::unsupported, "game_content", 0,
                               "the content service is not open; call open() first"};
}

} // namespace

String jc_game_content_effective_root(const String &root) {
    if (!string_to_view(root).empty()) {
        return root;
    }
    // JC_GAME_ROOT fallback — the convention godot/scripts/asset_manifest.gd
    // (ENV_GAME_ROOT) and the C++ corpus tests use.
    if (OS::get_singleton() != nullptr) {
        return OS::get_singleton()->get_environment("JC_GAME_ROOT");
    }
    return String();
}

Dictionary jc_game_content_info_dictionary(const just_godot::JCGameContent *content) {
    Dictionary info;
    info["ready"] = content != nullptr;
    info["root"] = content != nullptr ? string_from_view(content->root().string()) : String();
    info["archive_directory"] =
        content != nullptr ? string_from_view(content->archive_directory().string()) : String();
    info["record_count"] = content != nullptr ? static_cast<int64_t>(content->record_count())
                                              : static_cast<int64_t>(0);
    info["arc_count"] =
        content != nullptr ? static_cast<int64_t>(content->arc_count()) : static_cast<int64_t>(0);
    info["cache_key"] = content != nullptr ? string_from_view(content->cache_key_text()) : String();
    return info;
}

JCGameContent::JCGameContent() = default;
JCGameContent::~JCGameContent() = default;

Dictionary JCGameContent::open(const String &root) {
    const String effective = jc_game_content_effective_root(root);
    const std::string root_text = string_to_view(effective);

    // Fixed field order; every field is zero/empty until the success path
    // fills it (the error paths keep the uniform shape).
    Dictionary result;
    result["disposition"] = String();
    result["root"] = effective;
    result["archive_directory"] = String();
    result["record_count"] = static_cast<int64_t>(0);
    result["arc_count"] = static_cast<int64_t>(0);
    result["cache_key"] = String();
    result["importer_schema"] = string_from_view(just_godot::kJCGameContentImporterSchema);
    result["godot_version"] = string_from_view(just_godot::kJCGameContentGodotVersion);
    result["error"] = Dictionary();

    if (root_text.empty()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_content", 0,
                                "no install root: pass one to open() or set JC_GAME_ROOT"});
        return result;
    }
    auto opened = just_godot::JCGameContent::open(std::filesystem::path(root_text));
    if (!opened.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(opened.error());
        return result;
    }
    // A successful open replaces the previous installation (nothing is
    // written; the old handles are released with it).
    content_ = std::make_unique<just_godot::JCGameContent>(std::move(opened.value()));
    result["disposition"] = String("ok");
    result["root"] = effective;
    result["archive_directory"] = string_from_view(content_->archive_directory().string());
    result["record_count"] = static_cast<int64_t>(content_->record_count());
    result["arc_count"] = static_cast<int64_t>(content_->arc_count());
    result["cache_key"] = string_from_view(content_->cache_key_text());
    return result;
}

PackedByteArray JCGameContent::resolve(const String &name) {
    if (content_ == nullptr) {
        return PackedByteArray();
    }
    const LookupResult resolved = content_->resolve(string_to_view(name));
    // Empty covers miss, not-open and a lookup error (documented); the
    // typed lookups and archive_info() carry the structured reason.
    if (!resolved.has_value() || !resolved.value().has_value()) {
        return PackedByteArray();
    }
    return packed_from_bytes(resolved.value().value());
}

bool JCGameContent::has(const String &name) const {
    return content_ != nullptr && content_->has(string_to_view(name));
}

Dictionary JCGameContent::resolve_blo(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_blo(string_to_view(name)));
}

Dictionary JCGameContent::resolve_lod(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_lod(string_to_view(name)));
}

Dictionary JCGameContent::resolve_rbm(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_rbm(string_to_view(name)));
}

Dictionary JCGameContent::resolve_dds(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_dds(string_to_view(name)));
}

Dictionary JCGameContent::resolve_bin(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_bin(string_to_view(name)));
}

Dictionary JCGameContent::resolve_fsm(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_fsm(string_to_view(name)));
}

Dictionary JCGameContent::resolve_bfsm(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_bfsm(string_to_view(name)));
}

Dictionary JCGameContent::resolve_ai_graph(const String &name) {
    if (content_ == nullptr) {
        return typed_lookup_result(name, LookupResult::err(not_open_error()));
    }
    return typed_lookup_result(name, content_->resolve_ai_graph(string_to_view(name)));
}

Dictionary JCGameContent::resolve_record(int64_t id) {
    // {disposition: "ok"|"miss"|"error", id, size, bytes, error}: unlike the
    // typed name lookups, "ok" carries the payload bytes (records have no
    // entry name, so resolve() cannot reach them — W2.1 env cube 4021725589).
    Dictionary result;
    result["disposition"] = String("error");
    result["id"] = id;
    result["size"] = static_cast<int64_t>(0);
    result["bytes"] = PackedByteArray();
    result["error"] = Dictionary();
    if (id < 0) {
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_content", 0,
                                "record id must be non-negative"});
        return result;
    }
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(not_open_error());
        return result;
    }
    auto resolved = content_->resolve_record(static_cast<std::uint32_t>(id));
    if (!resolved.has_value()) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    result["disposition"] = String("ok");
    result["size"] = static_cast<int64_t>(resolved.value()->size());
    result["bytes"] = packed_from_bytes(*resolved.value());
    return result;
}

Dictionary JCGameContent::resolve_sarc_entry(int64_t id, const String &name) {
    // {disposition: "ok"|"miss"|"error", id, name, size, bytes, error}: the
    // additive SARC entry lookup (W4.4). "miss" only when the RECORD is
    // absent; an absent entry is "error" (out_of_range naming the entry),
    // mirroring read_entry's contract.
    Dictionary result;
    result["disposition"] = String("error");
    result["id"] = id;
    result["name"] = name;
    result["size"] = static_cast<int64_t>(0);
    result["bytes"] = PackedByteArray();
    result["error"] = Dictionary();
    if (id < 0) {
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_content", 0,
                                "record id must be non-negative"});
        return result;
    }
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(not_open_error());
        return result;
    }
    auto resolved =
        content_->resolve_sarc_entry(static_cast<std::uint32_t>(id), string_to_view(name));
    if (!resolved.has_value()) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    result["disposition"] = String("ok");
    result["size"] = static_cast<int64_t>(resolved.value()->size());
    result["bytes"] = packed_from_bytes(*resolved.value());
    return result;
}

Dictionary JCGameContent::blo_inventory() {
    Dictionary result;
    result["disposition"] = String("error");
    Array names;
    result["names"] = names;
    result["count"] = static_cast<int64_t>(0);
    result["error"] = Dictionary();
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(not_open_error());
        return result;
    }
    const std::vector<std::string> inventory = content_->blo_inventory();
    for (const std::string &name : inventory) {
        names.push_back(String(name.c_str()));
    }
    result["disposition"] = String("ok");
    result["count"] = static_cast<int64_t>(inventory.size());
    return result;
}

bool JCGameContent::ready() const {
    return content_ != nullptr;
}

String JCGameContent::cache_key() const {
    return content_ != nullptr ? string_from_view(content_->cache_key_text()) : String();
}

Dictionary JCGameContent::archive_info() const {
    return jc_game_content_info_dictionary(content_.get());
}

std::shared_ptr<const just_godot::JCArchiveAssetResolver> JCGameContent::archive_resolver() const {
    return content_ != nullptr ? content_->archive_resolver() : nullptr;
}

std::shared_ptr<just_godot::ArchiveReader> JCGameContent::archive_reader() const {
    return content_ != nullptr ? content_->archive_reader() : nullptr;
}

void JCGameContent::_bind_methods() {
    ClassDB::bind_method(D_METHOD("open", "root"), &JCGameContent::open);
    ClassDB::bind_method(D_METHOD("resolve", "name"), &JCGameContent::resolve);
    ClassDB::bind_method(D_METHOD("has", "name"), &JCGameContent::has);
    ClassDB::bind_method(D_METHOD("resolve_blo", "name"), &JCGameContent::resolve_blo);
    ClassDB::bind_method(D_METHOD("resolve_lod", "name"), &JCGameContent::resolve_lod);
    ClassDB::bind_method(D_METHOD("resolve_rbm", "name"), &JCGameContent::resolve_rbm);
    ClassDB::bind_method(D_METHOD("resolve_dds", "name"), &JCGameContent::resolve_dds);
    ClassDB::bind_method(D_METHOD("resolve_bin", "name"), &JCGameContent::resolve_bin);
    ClassDB::bind_method(D_METHOD("resolve_fsm", "name"), &JCGameContent::resolve_fsm);
    ClassDB::bind_method(D_METHOD("resolve_bfsm", "name"), &JCGameContent::resolve_bfsm);
    ClassDB::bind_method(D_METHOD("resolve_ai_graph", "name"), &JCGameContent::resolve_ai_graph);
    ClassDB::bind_method(D_METHOD("resolve_record", "id"), &JCGameContent::resolve_record);
    ClassDB::bind_method(D_METHOD("resolve_sarc_entry", "id", "name"),
                         &JCGameContent::resolve_sarc_entry);
    ClassDB::bind_method(D_METHOD("blo_inventory"), &JCGameContent::blo_inventory);
    ClassDB::bind_method(D_METHOD("ready"), &JCGameContent::ready);
    ClassDB::bind_method(D_METHOD("cache_key"), &JCGameContent::cache_key);
    ClassDB::bind_method(D_METHOD("archive_info"), &JCGameContent::archive_info);
}

} // namespace godot
