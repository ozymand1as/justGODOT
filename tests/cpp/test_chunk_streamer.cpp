// Chunk streaming tests (docs/next-steps.md step 7, WORLD/CHUNK STREAMING M4):
// the deterministic pure-C++ streaming orchestration seam
// (src/runtime/chunk_streamer.hpp). Synthetic JcChunkLoader bytes only — no
// corpus, no Godot, no real threads, no wall clock, no randomness, no original
// assets. Covers: the chunk state machine progressing Unloaded -> Queued ->
// Reading -> Decoding -> ReadyToAttach -> Live over successive ticks within
// the per-tick budgets (no single-tick whole-island decode), selection of the
// player cell + focus cells with focus priority, LRU eviction of non-pinned
// chunks over capacity, pinned (mission) chunks never evicting, hysteresis at
// cell boundaries (no thrash within the live margin), budget caps, loader
// failure/retry/abandon handling, observer ordering, and the canonical
// state-hash determinism gates (identical sequences -> identical hashes and
// live sets, perturbed sequence -> different hash).

#include "runtime/chunk_streamer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// Deterministic synthetic chunk bytes: a fixed pattern derived only from the
// key (kind + cell), so two runs produce identical payloads. No corpus, no
// randomness, no wall clock.
std::vector<std::uint8_t> synthetic_bytes(const JcChunkKey &key) {
    std::vector<std::uint8_t> bytes;
    bytes.push_back(static_cast<std::uint8_t>(key.kind));
    bytes.push_back(static_cast<std::uint8_t>(key.x & 0x7f));
    bytes.push_back(static_cast<std::uint8_t>(key.z & 0x7f));
    for (int i = 0; i < 8; ++i) {
        bytes.push_back(static_cast<std::uint8_t>((key.x + key.z + i) & 0xff));
    }
    return bytes;
}

// Synthetic loader: succeeds for every key except an explicit fail set;
// counts calls and per-key attempts.
class SyntheticLoader : public JcChunkLoader {
public:
    JCResult<std::vector<std::uint8_t>> load(const JcChunkKey &key) override {
        ++load_calls;
        ++attempts[key];
        if (fail_keys.count(key) != 0) {
            JCError error;
            error.code = JCErrorCode::malformed;
            error.source = "synthetic";
            error.offset = 0;
            error.reason = "injected failure";
            return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
        }
        return JCResult<std::vector<std::uint8_t>>::ok(synthetic_bytes(key));
    }

    std::size_t load_calls = 0;
    std::map<JcChunkKey, int> attempts;
    std::set<JcChunkKey> fail_keys;
};

// Observer recording attach/detach events for ordering assertions.
class RecordingObserver : public JcChunkStreamObserver {
public:
    void on_chunk_attached(const JcChunkKey &key, std::uint64_t tick) override {
        attached.push_back(key);
        attach_ticks.push_back(tick);
    }
    void on_chunk_detached(const JcChunkKey &key, std::uint64_t tick) override {
        detached.push_back(key);
        detach_ticks.push_back(tick);
    }

    std::vector<JcChunkKey> attached;
    std::vector<std::uint64_t> attach_ticks;
    std::vector<JcChunkKey> detached;
    std::vector<std::uint64_t> detach_ticks;
};

JcChunkKey terrain_key(std::int32_t x, std::int32_t z) {
    return JcChunkKey{x, z, JcChunkKind::Terrain};
}
JcChunkKey instance_key(std::int32_t x, std::int32_t z) {
    return JcChunkKey{x, z, JcChunkKind::Instances};
}

JcChunkStreamerView view_at(std::int32_t x, std::int32_t z) {
    JcChunkStreamerView view;
    view.has_player = true;
    view.player = JcChunkCell{x, z};
    return view;
}

JcChunkStreamerConfig small_budget_config(std::uint32_t max_live) {
    JcChunkStreamerConfig config;
    config.max_live_chunks = max_live;
    config.load_radius = 1;
    config.live_margin = 1;
    config.budget.enqueues_per_tick = 4;
    config.budget.reads_per_tick = 2;
    config.budget.decode_ops_per_tick = 2;
    config.budget.attaches_per_tick = 2;
    config.budget.evictions_per_tick = 2;
    return config;
}

// Collects the Live key set over a candidate cell window (deterministic
// iteration; no container-order dependence).
std::set<JcChunkKey> live_keys(const JcChunkStreamer &streamer, std::int32_t lo, std::int32_t hi) {
    std::set<JcChunkKey> live;
    for (std::int32_t z = lo; z <= hi; ++z) {
        for (std::int32_t x = lo; x <= hi; ++x) {
            for (const JcChunkKey &key : {terrain_key(x, z), instance_key(x, z)}) {
                if (streamer.state_of(key) == JcChunkState::Live) {
                    live.insert(key);
                }
            }
        }
    }
    return live;
}

} // namespace

TEST_CASE("chunk state machine progresses one stage per tick within budget", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.budget = JcChunkStreamerBudget{1, 1, 1, 1, 1};
    JcChunkStreamer streamer(loader, config);

    const JcChunkKey key = terrain_key(3, -2);
    streamer.request(key);
    REQUIRE(streamer.state_of(key) == JcChunkState::Queued);

    JcChunkStreamerView empty_view; // no player, no focus: selection idle
    auto stats1 = streamer.advance(empty_view);
    REQUIRE(stats1.reads == 1);
    REQUIRE(streamer.state_of(key) == JcChunkState::Decoding);

    auto stats2 = streamer.advance(empty_view);
    REQUIRE(stats2.decode_ops == 1);
    REQUIRE(stats2.attaches == 0);
    // Bounded: a chunk never jumps to Live in a single tick.
    REQUIRE(streamer.state_of(key) == JcChunkState::ReadyToAttach);

    auto stats3 = streamer.advance(empty_view);
    REQUIRE(stats3.attaches == 1);
    REQUIRE(streamer.state_of(key) == JcChunkState::Live);
    REQUIRE(streamer.live_count() == 1);

    auto stats4 = streamer.advance(empty_view);
    REQUIRE(stats4.attaches == 0);
    REQUIRE(stats4.reads == 0);
}

TEST_CASE("state names and cell distance are stable helpers", "[chunk_streamer]") {
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Unloaded)) == "unloaded");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Queued)) == "queued");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Reading)) == "reading");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Decoding)) == "decoding");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::ReadyToAttach)) == "ready_to_attach");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Live)) == "live");
    REQUIRE(std::string(jc_chunk_state_name(JcChunkState::Retiring)) == "retiring");

    REQUIRE(jc_chunk_cell_distance(JcChunkCell{0, 0}, JcChunkCell{3, -1}) == 3);
    REQUIRE(jc_chunk_cell_distance(JcChunkCell{2, 2}, JcChunkCell{-1, -1}) == 3);
    REQUIRE(jc_chunk_cell_distance(JcChunkCell{5, 5}, JcChunkCell{5, 5}) == 0);
}

TEST_CASE("selection streams the player cell and focus cells, focus first", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config = small_budget_config(64);
    config.budget.enqueues_per_tick = 2; // prove focus outranks neighbours
    JcChunkStreamer streamer(loader, config);

    JcChunkStreamerView view = view_at(0, 0);
    view.focus = {JcChunkCell{5, 5}};
    auto stats = streamer.advance(view);
    REQUIRE(stats.enqueued == 2);
    // Focus cell keys are queued first (canonical order: Terrain, Instances
    // at the same cell), ahead of the speculative player-radius cells.
    REQUIRE(streamer.state_of(terrain_key(5, 5)) == JcChunkState::Queued);
    REQUIRE(streamer.state_of(instance_key(5, 5)) == JcChunkState::Queued);

    // The focus chunk is far outside the load radius; it streams because it
    // is focused. Once Live it leaves the keep zone and may be evicted while
    // the focus persists, so poll for "was Live" instead of a final state.
    bool focus_was_live = false;
    for (int i = 0; i < 60 && !focus_was_live; ++i) {
        streamer.advance(view);
        focus_was_live = streamer.state_of(terrain_key(5, 5)) == JcChunkState::Live ||
                         streamer.state_of(instance_key(5, 5)) == JcChunkState::Live;
    }
    REQUIRE(focus_was_live);

    // The player cell itself streams and stays Live (inside the keep zone).
    for (int i = 0; i < 120; ++i) {
        streamer.advance(view);
    }
    REQUIRE(streamer.state_of(terrain_key(0, 0)) == JcChunkState::Live);
    REQUIRE(streamer.state_of(instance_key(0, 0)) == JcChunkState::Live);
}

TEST_CASE("over-capacity evicts least-recently-used non-pinned chunks", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 2;
    config.load_radius = 0;
    config.live_margin = 1;    // keep zone = 1 cell around the player
    config.rearm_ticks = 1000; // no re-select churn inside the test window
    config.budget.attaches_per_tick = 1;
    config.budget.evictions_per_tick = 1;
    JcChunkStreamer streamer(loader, config);

    // Fill capacity at the player cell.
    JcChunkStreamerView view = view_at(0, 0);
    for (int i = 0; i < 12; ++i) {
        streamer.advance(view);
    }
    REQUIRE(streamer.state_of(terrain_key(0, 0)) == JcChunkState::Live);
    REQUIRE(streamer.state_of(instance_key(0, 0)) == JcChunkState::Live);
    REQUIRE(streamer.live_count() == 2);

    // A focus chunk arrives inside the keep zone; capacity is exceeded with
    // no out-of-zone candidate, so the LRU original retires (canonical
    // tie-break: Terrain(0,0) first, then Instances(0,0)).
    view.focus = {JcChunkCell{1, 0}};
    for (int i = 0; i < 40; ++i) {
        streamer.advance(view);
        REQUIRE(streamer.live_count() <= config.max_live_chunks + 1);
    }
    REQUIRE(streamer.state_of(terrain_key(0, 0)) != JcChunkState::Live);
    REQUIRE(streamer.state_of(instance_key(0, 0)) != JcChunkState::Live);
    REQUIRE(streamer.state_of(terrain_key(1, 0)) == JcChunkState::Live);
    REQUIRE(streamer.state_of(instance_key(1, 0)) == JcChunkState::Live);
    REQUIRE(streamer.live_count() == config.max_live_chunks);
}

TEST_CASE("pinned mission chunks are never evicted", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 3;
    config.load_radius = 0;
    config.live_margin = 1;
    config.rearm_ticks = 1000;
    config.budget.attaches_per_tick = 1;
    config.budget.evictions_per_tick = 1;
    JcChunkStreamer streamer(loader, config);

    JcChunkStreamerView view = view_at(0, 0);
    for (int i = 0; i < 12; ++i) {
        streamer.advance(view);
    }
    REQUIRE(streamer.live_count() == 2);

    streamer.set_pinned(terrain_key(0, 0), true);
    REQUIRE(streamer.is_pinned(terrain_key(0, 0)));

    // Pressure from a focus chunk: the unpinned original retires, the pinned
    // one stays Live no matter how many ticks pass.
    view.focus = {JcChunkCell{1, 0}};
    for (int i = 0; i < 40; ++i) {
        streamer.advance(view);
        REQUIRE(streamer.state_of(terrain_key(0, 0)) == JcChunkState::Live);
    }
    REQUIRE(streamer.state_of(instance_key(0, 0)) != JcChunkState::Live);
    REQUIRE(streamer.state_of(terrain_key(1, 0)) == JcChunkState::Live);
    REQUIRE(streamer.state_of(instance_key(1, 0)) == JcChunkState::Live);
}

TEST_CASE("hysteresis keeps a Live chunk within the margin at cell boundaries",
          "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 64;
    config.load_radius = 1;
    config.live_margin = 1; // keep zone = 2 cells
    JcChunkStreamer streamer(loader, config);

    JcChunkStreamerView view = view_at(0, 0);
    for (int i = 0; i < 40; ++i) {
        streamer.advance(view);
    }
    const JcChunkKey boundary = terrain_key(1, 0); // distance 1: selected
    REQUIRE(streamer.state_of(boundary) == JcChunkState::Live);

    // Move the player two cells away: the boundary chunk is now outside the
    // load radius (1) but inside the keep margin (2). It must stay Live — no
    // thrash, no retire/reload churn at the boundary.
    view = view_at(3, 0);
    for (int i = 0; i < 40; ++i) {
        streamer.advance(view);
        REQUIRE(streamer.state_of(boundary) == JcChunkState::Live);
    }

    // Beyond the keep margin (distance 3 > 2) the chunk becomes an eviction
    // candidate and does retire.
    view = view_at(5, 0);
    for (int i = 0; i < 60; ++i) {
        streamer.advance(view);
    }
    REQUIRE(streamer.state_of(boundary) != JcChunkState::Live);
}

TEST_CASE("per-tick budgets bound every stage on a large grid", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 200;
    config.load_radius = 3; // 49 cells x 2 kinds = 98 chunks
    config.budget.enqueues_per_tick = 3;
    config.budget.reads_per_tick = 2;
    config.budget.decode_ops_per_tick = 2;
    config.budget.attaches_per_tick = 1;
    config.budget.evictions_per_tick = 0;
    JcChunkStreamer streamer(loader, config);

    JcChunkStreamerView view = view_at(0, 0);
    const std::size_t expected_keys = 98;
    for (int i = 0; i < 400; ++i) {
        auto stats = streamer.advance(view);
        // Hard budget caps: never exceeded on any tick.
        REQUIRE(stats.enqueued <= config.budget.enqueues_per_tick);
        REQUIRE(stats.reads <= config.budget.reads_per_tick);
        REQUIRE(stats.decode_ops <= config.budget.decode_ops_per_tick);
        REQUIRE(stats.attaches <= config.budget.attaches_per_tick);
        REQUIRE(stats.evictions <= config.budget.evictions_per_tick);
    }
    // Progress is real: every selected chunk reached Live over the ticks
    // (a single tick could never do this: the attach cap is 1 per tick).
    std::size_t live = 0;
    for (std::int32_t z = -3; z <= 3; ++z) {
        for (std::int32_t x = -3; x <= 3; ++x) {
            live += streamer.state_of(terrain_key(x, z)) == JcChunkState::Live ? 1 : 0;
            live += streamer.state_of(instance_key(x, z)) == JcChunkState::Live ? 1 : 0;
        }
    }
    REQUIRE(live == expected_keys);
}

TEST_CASE("loader failure requeues, then abandons after max retries", "[chunk_streamer]") {
    SyntheticLoader loader;
    loader.fail_keys.insert(instance_key(1, 1));
    JcChunkStreamerConfig config;
    config.budget = JcChunkStreamerBudget{4, 1, 1, 1, 1};
    config.max_load_retries = 2;
    JcChunkStreamer streamer(loader, config);

    const JcChunkKey key = instance_key(1, 1);
    streamer.request(key);
    JcChunkStreamerView empty_view;
    // Two failures stay requeued (failures 1, 2 <= max_load_retries 2).
    for (int i = 0; i < 2; ++i) {
        auto stats = streamer.advance(empty_view);
        REQUIRE(stats.load_failures == 1);
        REQUIRE(streamer.state_of(key) == JcChunkState::Queued);
    }
    // The third failure exceeds the retry budget: abandoned, never retried
    // by selection.
    auto stats = streamer.advance(empty_view);
    REQUIRE(stats.load_failures == 1);
    REQUIRE(streamer.state_of(key) == JcChunkState::Unloaded);
    REQUIRE(loader.attempts[key] == 3);

    for (int i = 0; i < 10; ++i) {
        streamer.advance(empty_view);
    }
    REQUIRE(loader.attempts[key] == 3); // selection skips abandoned chunks

    streamer.request(key); // explicit retry
    streamer.advance(empty_view);
    REQUIRE(loader.attempts[key] == 4);
    REQUIRE(streamer.state_of(key) == JcChunkState::Unloaded); // fails again
}

TEST_CASE("observer sees attach and detach events in canonical order", "[chunk_streamer]") {
    SyntheticLoader loader;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 3;
    config.load_radius = 0;
    config.live_margin = 1;
    config.rearm_ticks = 1000;
    config.budget.attaches_per_tick = 1;
    config.budget.evictions_per_tick = 1;
    JcChunkStreamer streamer(loader, config);
    RecordingObserver observer;
    streamer.set_observer(&observer);

    JcChunkStreamerView view = view_at(0, 0);
    for (int i = 0; i < 12; ++i) {
        streamer.advance(view);
    }
    // Both cell chunks attached; canonical order is Terrain before Instances
    // at the same cell.
    REQUIRE(observer.attached.size() >= 2);
    REQUIRE(observer.attached[0] == terrain_key(0, 0));
    REQUIRE(observer.attached[1] == instance_key(0, 0));
    REQUIRE(observer.attach_ticks[0] <= observer.attach_ticks[1]);

    // Capacity pressure from a focus chunk fires a detach for the LRU
    // non-pinned chunk.
    view.focus = {JcChunkCell{1, 0}};
    for (int i = 0; i < 40; ++i) {
        streamer.advance(view);
    }
    REQUIRE(!observer.detached.empty());
    // LRU tie among touched keep-zone chunks breaks canonically: Terrain(0,0)
    // (z0, x0, Terrain) precedes every other candidate.
    REQUIRE(observer.detached.front() == terrain_key(0, 0));
    for (const JcChunkKey &key : observer.detached) {
        REQUIRE((key == terrain_key(0, 0) || key == instance_key(0, 0) ||
                 key == terrain_key(1, 0) || key == instance_key(1, 0)));
    }
}

TEST_CASE("determinism: identical sequences give identical hashes and live sets",
          "[chunk_streamer]") {
    auto run = [](bool perturb_focus) {
        SyntheticLoader loader;
        JcChunkStreamer streamer(loader, small_budget_config(64));
        std::vector<std::uint64_t> hashes;
        std::vector<std::set<JcChunkKey>> live_sets;

        std::vector<JcChunkStreamerView> views;
        views.push_back(view_at(0, 0));
        views.push_back(view_at(1, 0));
        JcChunkStreamerView focused = view_at(1, 0);
        focused.focus = {perturb_focus ? JcChunkCell{3, -1} : JcChunkCell{3, -2}};
        views.push_back(focused);
        views.push_back(view_at(2, -1));
        views.push_back(view_at(2, -1));

        for (const JcChunkStreamerView &view : views) {
            streamer.advance(view);
            hashes.push_back(streamer.state_hash());
            live_sets.push_back(live_keys(streamer, -4, 4));
        }
        return std::pair<std::vector<std::uint64_t>, std::vector<std::set<JcChunkKey>>>{hashes,
                                                                                        live_sets};
    };

    auto a = run(false);
    auto b = run(false);
    REQUIRE(a.first == b.first);
    REQUIRE(a.second == b.second);
    REQUIRE_FALSE(a.first.empty());

    // Perturbing one focus cell changes the canonical hash.
    auto c = run(true);
    REQUIRE(a.first != c.first);
}

TEST_CASE("determinism: eviction order does not depend on insertion history", "[chunk_streamer]") {
    // Two streamers reach the same resident set through different queue
    // orders (explicit requests vs selection); the final state hash matches.
    SyntheticLoader loader_a;
    SyntheticLoader loader_b;
    JcChunkStreamerConfig config;
    config.max_live_chunks = 64;
    config.load_radius = 1;
    JcChunkStreamer a(loader_a, config);
    JcChunkStreamer b(loader_b, config);

    // a: selection-driven.
    JcChunkStreamerView view = view_at(0, 0);
    for (int i = 0; i < 40; ++i) {
        a.advance(view);
    }
    // b: explicit requests in canonical order, then the same view (selection
    // is a no-op: every key is already in the pipeline).
    for (std::int32_t z = -1; z <= 1; ++z) {
        for (std::int32_t x = -1; x <= 1; ++x) {
            b.request(terrain_key(x, z));
            b.request(instance_key(x, z));
        }
    }
    for (int i = 0; i < 40; ++i) {
        b.advance(view);
    }
    REQUIRE(a.state_hash() == b.state_hash());
    REQUIRE(live_keys(a, -4, 4) == live_keys(b, -4, 4));
}
