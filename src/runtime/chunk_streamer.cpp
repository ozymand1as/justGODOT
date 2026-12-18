#include "runtime/chunk_streamer.hpp"

#include <algorithm>
#include <span>
#include <utility>

namespace just_godot {

// World/chunk streaming orchestration implementation (docs/next-steps.md step
// 7). Pure C++: no Godot, no threads, no wall clock, no hidden globals.
// Provenance: native reimplementation (see chunk_streamer.hpp); loaded chunk
// bytes are labelled decoded by the loader contract.

bool operator==(const JcChunkCell &a, const JcChunkCell &b) noexcept {
    return a.x == b.x && a.z == b.z;
}

bool operator!=(const JcChunkCell &a, const JcChunkCell &b) noexcept {
    return !(a == b);
}

bool operator==(const JcChunkKey &a, const JcChunkKey &b) noexcept {
    return a.x == b.x && a.z == b.z && a.kind == b.kind;
}

bool operator!=(const JcChunkKey &a, const JcChunkKey &b) noexcept {
    return !(a == b);
}

bool operator<(const JcChunkKey &a, const JcChunkKey &b) noexcept {
    return JcChunkKeyLess{}(a, b);
}

bool JcChunkKeyLess::operator()(const JcChunkKey &a, const JcChunkKey &b) const noexcept {
    // Cell-major order (z, then x, then kind): spatial neighbours stay
    // adjacent in every canonical traversal (queueing, attaching, hashing).
    if (a.z != b.z) {
        return a.z < b.z;
    }
    if (a.x != b.x) {
        return a.x < b.x;
    }
    return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
}

const char *jc_chunk_state_name(JcChunkState state) noexcept {
    switch (state) {
    case JcChunkState::Unloaded:
        return "unloaded";
    case JcChunkState::Queued:
        return "queued";
    case JcChunkState::Reading:
        return "reading";
    case JcChunkState::Decoding:
        return "decoding";
    case JcChunkState::ReadyToAttach:
        return "ready_to_attach";
    case JcChunkState::Live:
        return "live";
    case JcChunkState::Retiring:
        return "retiring";
    }
    return "unknown";
}

std::int32_t jc_chunk_cell_distance(const JcChunkCell &a, const JcChunkCell &b) noexcept {
    const std::int32_t dx = a.x > b.x ? a.x - b.x : b.x - a.x;
    const std::int32_t dz = a.z > b.z ? a.z - b.z : b.z - a.z;
    return dx > dz ? dx : dz;
}

void jc_chunk_cell_keys(const JcChunkCell &cell, std::vector<JcChunkKey> &out) {
    out.push_back(JcChunkKey{cell.x, cell.z, JcChunkKind::Terrain});
    out.push_back(JcChunkKey{cell.x, cell.z, JcChunkKind::Instances});
}

// --- canonical hash helpers (FNV-1a, plan 9.3; same rules as entity_registry)
// Internal linkage: entity_registry.cpp defines the same three helper names
// for its own hashing; without `static` a binary linking both objects (the
// game session does) hits duplicate symbols at link time. The helpers are
// TU-local by construction (no header declares them), so this is a
// linkage-only fix — identical behaviour.

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

static void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u8(std::uint64_t &hash, std::uint8_t value) noexcept {
    mix_byte(hash, value);
}

void mix_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    mix_u8(hash, static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> 0));
    mix_u8(hash, static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> 8));
    mix_u8(hash, static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> 16));
    mix_u8(hash, static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> 24));
}

static void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_u8(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

static void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_u8(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

std::uint64_t hash_bytes(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::uint8_t byte : bytes) {
        mix_byte(hash, byte);
    }
    return hash;
}

// --- streamer -------------------------------------------------------------------

JcChunkStreamer::JcChunkStreamer(JcChunkLoader &loader, JcChunkStreamerConfig config)
    : loader_(loader), config_(config) {}

void JcChunkStreamer::set_pinned(const JcChunkKey &key, bool pinned) {
    Entry &entry = entries_[key];
    entry.pinned = pinned;
    if (pinned && entry.state == JcChunkState::Unloaded && !entry.abandoned) {
        // Pinning an unknown/freed chunk keeps it in the pipeline so the
        // mission pin survives eviction (it can never be evicted while pinned).
        entry.state = JcChunkState::Queued;
        entry.last_used_tick = tick_;
    }
}

void JcChunkStreamer::request(const JcChunkKey &key) {
    Entry &entry = entries_[key];
    if (entry.state != JcChunkState::Unloaded && entry.state != JcChunkState::Retiring) {
        return; // already in the pipeline
    }
    entry.abandoned = false;
    entry.retired_once = false; // explicit intent bypasses the rearm guard
    entry.state = JcChunkState::Queued;
    entry.last_used_tick = tick_;
}

bool JcChunkStreamer::try_enqueue(const JcChunkKey &key, JcChunkStreamerTickStats &stats) {
    if (stats.enqueued >= config_.budget.enqueues_per_tick) {
        return false;
    }
    auto found = entries_.find(key);
    if (found != entries_.end()) {
        Entry &entry = found->second;
        if (entry.abandoned) {
            return false; // only an explicit request() retries an abandoned chunk
        }
        if (entry.state != JcChunkState::Unloaded) {
            return false; // already in the pipeline (Queued..Live, or Retiring)
        }
        if (entry.retired_once && config_.rearm_ticks != 0 &&
            tick_ < entry.unloaded_at + config_.rearm_ticks) {
            return false; // anti-thrash guard: an evicted chunk stays out briefly
        }
        entry.retired_once = false;
        entry.state = JcChunkState::Queued;
        entry.last_used_tick = tick_;
    } else {
        Entry entry;
        entry.state = JcChunkState::Queued;
        entry.last_used_tick = tick_;
        entries_.emplace(key, entry);
    }
    ++stats.enqueued;
    return true;
}

void JcChunkStreamer::select(const JcChunkStreamerView &view, JcChunkStreamerTickStats &stats) {
    // Desired cells: focus cells first (mission objective / visible chunks),
    // then player-radius cells by ascending distance. Within each group the
    // canonical key order breaks ties, so the queue order never depends on
    // input order of equal-priority cells or on container iteration order.

    // Focus cells outrank speculative neighbours: enqueue focus keys first
    // (canonical order), then player-radius keys ordered by distance tier.
    std::vector<JcChunkKey> focus_keys;
    for (const JcChunkCell &cell : view.focus) {
        jc_chunk_cell_keys(cell, focus_keys);
    }
    std::stable_sort(focus_keys.begin(), focus_keys.end(), JcChunkKeyLess{});
    focus_keys.erase(std::unique(focus_keys.begin(), focus_keys.end()), focus_keys.end());
    for (const JcChunkKey &key : focus_keys) {
        if (stats.enqueued >= config_.budget.enqueues_per_tick) {
            return;
        }
        try_enqueue(key, stats);
    }

    if (!view.has_player) {
        return;
    }
    // Player-radius keys, ordered by (distance tier, canonical key).
    struct TieredKey {
        std::int32_t distance = 0;
        JcChunkKey key;
    };
    std::vector<TieredKey> tiered;
    const std::int32_t radius = static_cast<std::int32_t>(config_.load_radius);
    for (std::int32_t dz = -radius; dz <= radius; ++dz) {
        for (std::int32_t dx = -radius; dx <= radius; ++dx) {
            const std::int32_t ax = dx > 0 ? dx : -dx;
            const std::int32_t az = dz > 0 ? dz : -dz;
            tiered.push_back(
                TieredKey{ax > az ? ax : az, JcChunkKey{view.player.x + dx, view.player.z + dz}});
        }
    }
    std::stable_sort(tiered.begin(), tiered.end(), [](const TieredKey &a, const TieredKey &b) {
        if (a.distance != b.distance) {
            return a.distance < b.distance;
        }
        return JcChunkKeyLess{}(a.key, b.key);
    });
    for (const TieredKey &item : tiered) {
        if (stats.enqueued >= config_.budget.enqueues_per_tick) {
            return;
        }
        std::vector<JcChunkKey> keys;
        jc_chunk_cell_keys(JcChunkCell{item.key.x, item.key.z}, keys);
        for (const JcChunkKey &key : keys) {
            if (stats.enqueued >= config_.budget.enqueues_per_tick) {
                return;
            }
            try_enqueue(key, stats);
        }
    }
}

std::size_t JcChunkStreamer::live_count() const noexcept {
    std::size_t count = 0;
    for (const auto &[key, entry] : entries_) {
        if (entry.state == JcChunkState::Live) {
            ++count;
        }
    }
    return count;
}

std::optional<JcChunkState> JcChunkStreamer::state_of(const JcChunkKey &key) const {
    auto found = entries_.find(key);
    if (found == entries_.end()) {
        return std::nullopt;
    }
    return found->second.state;
}

std::optional<std::uint64_t> JcChunkStreamer::last_used_tick_of(const JcChunkKey &key) const {
    auto found = entries_.find(key);
    if (found == entries_.end()) {
        return std::nullopt;
    }
    return found->second.last_used_tick;
}

bool JcChunkStreamer::is_pinned(const JcChunkKey &key) const {
    auto found = entries_.find(key);
    return found != entries_.end() && found->second.pinned;
}

JcChunkStreamerTickStats JcChunkStreamer::advance(const JcChunkStreamerView &view) {
    JcChunkStreamerTickStats stats;
    ++tick_;

    // Fixed stage order (deterministic; documented in the header):
    // 1. retire completions, 2. usage touch, 3. eviction marks,
    // 4. attaches, 5. decode ops, 6. loader reads, 7. selection/enqueue.

    // 1. Retiring -> Unloaded (detach completed on the main thread).
    for (auto &[key, entry] : entries_) {
        if (entry.state == JcChunkState::Retiring) {
            entry.state = JcChunkState::Unloaded;
            entry.retired_once = true;
            entry.unloaded_at = tick_;
            entry.raw.clear();
            entry.payload_hash = 0;
            ++stats.retires;
        }
    }

    // 2. Usage touch: Live chunks within the keep zone (load_radius +
    //    live_margin) of the player, or at a focus cell, are "used" this
    //    tick. Eviction orders by this fixed-tick value, never wall clock.
    const std::int32_t keep_radius =
        static_cast<std::int32_t>(config_.load_radius + config_.live_margin);
    for (auto &[key, entry] : entries_) {
        if (entry.state != JcChunkState::Live) {
            continue;
        }
        const JcChunkCell cell{key.x, key.z};
        bool in_keep = false;
        if (view.has_player && jc_chunk_cell_distance(cell, view.player) <= keep_radius) {
            in_keep = true;
        }
        if (!in_keep) {
            for (const JcChunkCell &focus : view.focus) {
                if (cell.x == focus.x && cell.z == focus.z) {
                    in_keep = true;
                    break;
                }
            }
        }
        if (in_keep) {
            entry.last_used_tick = tick_;
        }
    }

    // 3. Eviction marks (Live -> Retiring). Candidates: Live, non-pinned,
    //    outside the keep zone and not at a focus cell. Over capacity with no
    //    out-of-zone candidate falls back to all non-pinned Live chunks
    //    (capacity is a hard cap). Order: last-used tick, then canonical key.
    //    Never pinned (mission) chunks; never more than evictions_per_tick.
    {
        struct Candidate {
            std::uint64_t last_used = 0;
            JcChunkKey key;
        };
        std::vector<Candidate> candidates;
        std::vector<Candidate> fallback;
        std::size_t live = 0;
        for (const auto &[key, entry] : entries_) {
            if (entry.state != JcChunkState::Live) {
                continue;
            }
            ++live; // pinned chunks count toward capacity; they are never evicted
            if (entry.pinned) {
                continue;
            }
            const JcChunkCell cell{key.x, key.z};
            bool in_keep = false;
            if (view.has_player && jc_chunk_cell_distance(cell, view.player) <= keep_radius) {
                in_keep = true;
            }
            if (!in_keep) {
                for (const JcChunkCell &focus : view.focus) {
                    if (cell.x == focus.x && cell.z == focus.z) {
                        in_keep = true;
                        break;
                    }
                }
            }
            if (in_keep) {
                fallback.push_back(Candidate{entry.last_used_tick, key});
            } else {
                candidates.push_back(Candidate{entry.last_used_tick, key});
            }
        }
        auto by_lru = [](const Candidate &a, const Candidate &b) {
            if (a.last_used != b.last_used) {
                return a.last_used < b.last_used;
            }
            return JcChunkKeyLess{}(a.key, b.key);
        };
        std::stable_sort(candidates.begin(), candidates.end(), by_lru);
        std::stable_sort(fallback.begin(), fallback.end(), by_lru);
        const bool over_capacity = live > config_.max_live_chunks;
        const std::vector<Candidate> &pool =
            (!candidates.empty() || !over_capacity) ? candidates : fallback;
        std::uint32_t marks = 0;
        for (const Candidate &candidate : pool) {
            if (marks >= config_.budget.evictions_per_tick) {
                break;
            }
            auto found = entries_.find(candidate.key);
            if (found == entries_.end() || found->second.state != JcChunkState::Live) {
                continue;
            }
            found->second.state = JcChunkState::Retiring;
            if (observer_ != nullptr) {
                observer_->on_chunk_detached(candidate.key, tick_);
            }
            ++marks;
            ++stats.evictions;
        }
    }

    // 4. Attaches (ReadyToAttach -> Live): the main-thread step, in canonical
    //    key order, capped by attaches_per_tick. The observer models the
    //    future call_deferred Godot attach (native; deferred).
    {
        std::uint32_t attaches = 0;
        for (auto &[key, entry] : entries_) {
            if (attaches >= config_.budget.attaches_per_tick) {
                break;
            }
            if (entry.state == JcChunkState::ReadyToAttach) {
                entry.state = JcChunkState::Live;
                entry.last_used_tick = tick_;
                if (observer_ != nullptr) {
                    observer_->on_chunk_attached(key, tick_);
                }
                ++attaches;
                ++stats.attaches;
            }
        }
    }

    // 5. Decode ops (Decoding -> ReadyToAttach): bounded background work in
    //    canonical key order, capped by decode_ops_per_tick. No whole-island
    //    decode can happen in one tick.
    {
        std::uint32_t ops = 0;
        for (auto &[key, entry] : entries_) {
            if (ops >= config_.budget.decode_ops_per_tick) {
                break;
            }
            if (entry.state == JcChunkState::Decoding) {
                entry.state = JcChunkState::ReadyToAttach;
                ++ops;
                ++stats.decode_ops;
            }
        }
    }

    // 6. Loader reads (Queued -> Reading start is free; the Reading stage
    //    performs exactly one loader call per tick, capped by
    //    reads_per_tick). Success stores the bytes (provenance: decoded via
    //    the loader contract) and moves to Decoding; failure requeues and
    //    counts against max_load_retries, then abandons the chunk.
    {
        std::uint32_t reads = 0;
        for (auto &[key, entry] : entries_) {
            if (reads >= config_.budget.reads_per_tick) {
                break;
            }
            if (entry.state == JcChunkState::Queued) {
                entry.state = JcChunkState::Reading;
            }
            if (entry.state != JcChunkState::Reading) {
                continue;
            }
            ++reads;
            ++stats.reads;
            JCResult<std::vector<std::uint8_t>> result = loader_.load(key);
            if (result.has_value()) {
                entry.raw = std::move(result.value());
                entry.payload_hash = hash_bytes(entry.raw);
                entry.state = JcChunkState::Decoding;
            } else {
                ++entry.load_failures;
                ++stats.load_failures;
                if (entry.load_failures > config_.max_load_retries) {
                    entry.abandoned = true;
                    entry.state = JcChunkState::Unloaded;
                    entry.raw.clear();
                    entry.payload_hash = 0;
                } else {
                    entry.state = JcChunkState::Queued;
                }
            }
        }
    }

    // 7. Selection/enqueue (budgeted).
    select(view, stats);

    return stats;
}

std::uint64_t JcChunkStreamer::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, tick_);
    mix_u32(hash, static_cast<std::uint32_t>(live_count()));
    // Canonical entry order: the ordered map iterates in JcChunkKeyLess
    // order, so the hash never depends on insertion order (plan 9.3).
    for (const auto &[key, entry] : entries_) {
        mix_u8(hash, static_cast<std::uint8_t>(key.kind));
        mix_i32(hash, key.x);
        mix_i32(hash, key.z);
        mix_u8(hash, static_cast<std::uint8_t>(entry.state));
        mix_u8(hash, entry.pinned ? 1 : 0);
        mix_u8(hash, entry.abandoned ? 1 : 0);
        mix_u32(hash, entry.load_failures);
        mix_u64(hash, entry.last_used_tick);
        mix_u64(hash, entry.payload_hash);
    }
    return hash;
}

} // namespace just_godot
