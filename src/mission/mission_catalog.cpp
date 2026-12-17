#include "mission/mission_catalog.hpp"

#include <utility>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3; same encoding as the runtime,
// consumer and coverage hashes: strings length-prefixed, never truncated) ----

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

} // namespace

JCResult<std::size_t> MissionCatalog::add(std::string id, MissionDefinition definition) {
    if (id.empty()) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "mission id must not be empty"});
    }
    if (index_by_id_.contains(id)) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "duplicate mission id: " + id});
    }
    const std::size_t index = entries_.size();
    entries_.push_back(MissionCatalogEntry{std::move(id), std::move(definition)});
    index_by_id_.emplace(entries_.back().id, index);
    return JCResult<std::size_t>::ok(index);
}

const MissionCatalogEntry *MissionCatalog::find(std::string_view id) const noexcept {
    const auto found = index_by_id_.find(std::string(id));
    if (found == index_by_id_.end()) {
        return nullptr;
    }
    return &entries_[found->second];
}

JCResult<const MissionCatalogEntry *> MissionCatalog::resolve(std::string_view id) const {
    if (const MissionCatalogEntry *entry = find(id); entry != nullptr) {
        return JCResult<const MissionCatalogEntry *>::ok(entry);
    }
    return JCResult<const MissionCatalogEntry *>::err(
        JCError{JCErrorCode::out_of_range, "mission_catalog", 0,
                "mission not found in catalog: " + std::string(id)});
}

std::vector<std::string> MissionCatalog::ids() const {
    std::vector<std::string> result;
    result.reserve(entries_.size());
    for (const MissionCatalogEntry &entry : entries_) {
        result.push_back(entry.id);
    }
    return result;
}

std::uint64_t MissionCatalog::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, entries_.size());
    for (const MissionCatalogEntry &entry : entries_) {
        mix_text(hash, entry.id);
        const MissionDefinition &definition = entry.definition;
        mix_text(hash, definition.source);
        mix_u32(hash, static_cast<std::uint32_t>(definition.provenance));
        mix_u64(hash, definition.roots.size());
        mix_u64(hash, definition.objects.size());
        for (const MissionClassCount &row : definition.class_census) {
            mix_text(hash, row.class_name);
            mix_u64(hash, row.count);
        }
        for (const MissionObject &object : definition.objects) {
            mix_u64(hash, object.root_index);
            mix_text(hash, object.class_name.value_or(std::string()));
            mix_text(hash, object.display.value_or(std::string()));
        }
    }
    return hash;
}

} // namespace just_godot
