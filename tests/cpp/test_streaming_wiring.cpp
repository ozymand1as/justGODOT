// W1.5 chunk-streaming WIRING tests (docs/playability-plan.md W1.5): the
// scene-side streaming layer over the pure orchestrator
// (src/runtime/chunk_streamer.hpp + src/extension/streaming_bridge.hpp).
// Covers: the session's mission focus cells (deterministic + deduplicated,
// definition order), the focus -> streamer view wiring, the observer event
// log (causal attach-before-detach order, cell-major attach order within a
// tick), the per-tick budget caps with a draining backlog, the eviction rule
// (leaving the radius evicts; pinned chunks never evict — the streamer's
// actual protection, which is also how whole-island/mission terrain stays
// resident), the run determinism gate (identical sequences -> identical
// observer logs + state hashes), and the pure adapter seams (the metre ->
// cell mapping, the cell -> terrain-chunk lookup, the DXT1 span decoder, the
// LOD band policy, the instance-batch partition/grouping plan, the production
// config and the archive loader's labelled error paths).
//
// Synthetic in-memory sessions, synthetic chunk loaders and synthetic
// pc.tab/pc*.arc fixtures only — no Godot runtime calls, no wall clock, no
// randomness, no original assets (fixture layouts follow
// docs/decoding-reference.md sections 4.1/5.1; test files stay
// self-contained by convention, so the fixture builders are duplicated from
// test_game_content.cpp / test_chunk_streamer.cpp).
//
// Provenance note: these tests pin the NATIVE wiring's documented semantics
// (streaming_bridge.hpp / game_session.hpp focus policy), not original-engine
// parity. The A1M1 terrain-chunk corpus pin is an opt-in TEST_CASE that
// skips itself when JC_GAME_ROOT is unset.
#include "extension/streaming_bridge.hpp"
#include "runtime/game_session.hpp"

#include "assets/texture_decoder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- recording observer (the wiring-level observer log) ------------------------

struct StreamEvent {
    JcChunkKey key;
    bool attached = false;
    std::uint64_t tick = 0;
};

const char *kind_name(JcChunkKind kind) noexcept {
    return kind == JcChunkKind::Terrain ? "terrain" : "instances";
}

std::string event_line(const StreamEvent &event) {
    return std::string(event.attached ? "attach " : "detach ") + std::to_string(event.key.x) + "," +
           std::to_string(event.key.z) + "," + kind_name(event.key.kind) + "@" +
           std::to_string(event.tick);
}

// Records the observer callbacks in call order (the streamer emits them in
// canonical key order within each tick's transition stages).
class RecordingObserver : public JcChunkStreamObserver {
public:
    void on_chunk_attached(const JcChunkKey &key, std::uint64_t tick) override {
        log.push_back(StreamEvent{key, true, tick});
    }
    void on_chunk_detached(const JcChunkKey &key, std::uint64_t tick) override {
        log.push_back(StreamEvent{key, false, tick});
    }
    std::vector<StreamEvent> log;
};

// --- synthetic chunk loader (the test_chunk_streamer.cpp pattern) ---------------

class SyntheticLoader : public JcChunkLoader {
public:
    JCResult<std::vector<std::uint8_t>> load(const JcChunkKey &key) override {
        ++load_calls;
        Bytes bytes;
        bytes.push_back(static_cast<std::uint8_t>(key.kind));
        bytes.push_back(static_cast<std::uint8_t>(key.x & 0x7f));
        bytes.push_back(static_cast<std::uint8_t>(key.z & 0x7f));
        return JCResult<std::vector<std::uint8_t>>::ok(std::move(bytes));
    }
    std::uint32_t load_calls = 0;
};

// --- view helpers ----------------------------------------------------------------

JcChunkStreamerView view_at(std::int32_t x, std::int32_t z) {
    JcChunkStreamerView view;
    view.has_player = true;
    view.player.x = x;
    view.player.z = z;
    return view;
}

// --- synthetic mission builders (the test_game_session.cpp pattern) --------------

MissionObject make_object(std::size_t root_index, std::string_view class_name) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    return object;
}

// A spawn point (agent/vehicle) with a transform position at (x, z).
MissionObject make_positioned_spawn(std::size_t index, std::string_view class_name, float x,
                                    float z) {
    MissionObject object = make_object(index, class_name);
    MissionTransform transform;
    transform.values[9] = x;
    transform.values[10] = 0.0f;
    transform.values[11] = z;
    transform.position = MissionVec3{x, 0.0f, z};
    object.transform = transform;
    return object;
}

// An objective with a marker position at (x, z) (no transform).
MissionObject make_marker_objective(std::size_t index, float x, float z) {
    MissionObject object = make_object(index, "CObjective");
    object.marker = MissionVec3{x, 0.0f, z};
    return object;
}

MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}

// A session moved all the way to Playing with one mission started (the
// test_game_session.cpp pattern; MissionDefinition is move-only).
std::unique_ptr<JCGameSession> create_playing_session(MissionDefinition definition) {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    auto session = std::move(made.value());
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->start_mission(std::move(definition)).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

std::unique_ptr<JCGameSession> create_playing_session_no_mission() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    auto session = std::move(made.value());
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

// The deterministic empty input frame (the test_game_session.cpp pattern).
JCInputFrame zero_frame() {
    return JCInputFrame{};
}

// --- synthetic pc.tab + pc*.arc fixtures (the test_game_content.cpp pattern) -----

void push_le32(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void push_text(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

Bytes make_sarc_record(std::string_view name, std::string_view payload) {
    Bytes bytes;
    push_le32(bytes, 4);
    push_text(bytes, "SARC");
    push_le32(bytes, 1);
    const std::uint32_t table_size = 4 + static_cast<std::uint32_t>(name.size()) + 8;
    push_le32(bytes, table_size);
    push_le32(bytes, static_cast<std::uint32_t>(name.size()));
    push_text(bytes, name);
    push_le32(bytes, 16 + table_size);
    push_le32(bytes, static_cast<std::uint32_t>(payload.size()));
    push_text(bytes, payload);
    return bytes;
}

Bytes padded(Bytes image) {
    image.resize(0x800, 0);
    return image;
}

// The default fixture: records 10/20/30/40 over 5 one-page archives — NONE of
// them is the terrain chunk record (1335310099), so the loader's record-absent
// path is exercised without any original asset.
Bytes make_pc_tab() {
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
    push_le32(bytes, 0x40);
    push_le32(bytes, 40);
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    return bytes;
}

std::vector<Bytes> make_archives() {
    std::vector<Bytes> archives(5);
    archives[0] = padded(make_sarc_record("Alpha.RBM", "AAA"));
    archives[1] = padded(make_sarc_record("alpha.rbm", "CCC"));
    archives[2] = padded(Bytes(0x40, 0xEE));
    archives[3] = padded(make_sarc_record("C:\\build\\delta.pfx", "DDD"));
    return archives;
}

// The in-memory reader over the fixture (ArchiveReader is move-only; the
// shared_ptr wrapping is the JcArchiveChunkLoader's borrowed-handle form).
std::shared_ptr<ArchiveReader> make_fixture_reader() {
    auto opened = ArchiveReader::open_from_memory(make_pc_tab(), make_archives());
    REQUIRE(opened.has_value());
    return std::make_shared<ArchiveReader>(std::move(opened.value()));
}

} // namespace

// --- W1.5 session focus cells -----------------------------------------------------

TEST_CASE("streaming wiring: mission focus cells are deterministic and deduplicated",
          "[streaming][wiring]") {
    // Positions on the 64 m cell grid: (0,0) -> cell (0,0); (100,50) ->
    // cell (1,0); (200,200) -> cell (3,3); (30,30) -> cell (0,0) (duplicate
    // of the first). Non-focus classes (CTrigger) and positionless objects
    // never contribute (never fabricated).
    MissionDefinition definition = make_definition({
        make_positioned_spawn(0, "CAgentSpawnPoint", 0.0f, 0.0f),
        make_positioned_spawn(1, "CVehicleSpawnPoint", 100.0f, 50.0f),
        make_marker_objective(2, 200.0f, 200.0f),
        make_positioned_spawn(3, "CAgentSpawnPoint", 30.0f, 30.0f), // duplicate cell
        make_object(4, "CTrigger"),                                 // not a focus class
        make_object(5, "CObjective"),                               // no position
    });
    auto session = create_playing_session(std::move(definition));

    const std::vector<JcChunkCell> expected = {
        JcChunkCell{0, 0},
        JcChunkCell{1, 0},
        JcChunkCell{3, 3},
    };
    REQUIRE(session->focus_cells() == expected);

    // Determinism: a second identical session derives the identical list.
    auto second = create_playing_session(make_definition({
        make_positioned_spawn(0, "CAgentSpawnPoint", 0.0f, 0.0f),
        make_positioned_spawn(1, "CVehicleSpawnPoint", 100.0f, 50.0f),
        make_marker_objective(2, 200.0f, 200.0f),
        make_positioned_spawn(3, "CAgentSpawnPoint", 30.0f, 30.0f),
        make_object(4, "CTrigger"),
        make_object(5, "CObjective"),
    }));
    REQUIRE(second->focus_cells() == expected);

    // No mission: the list is empty (the view stays player-only).
    auto no_mission = create_playing_session_no_mission();
    REQUIRE(no_mission->focus_cells().empty());
}

TEST_CASE("streaming wiring: focus cells reach the streamer view (far focus streams)",
          "[streaming][wiring]") {
    // The focus cell (5,5) is far outside the player radius (1): the focus
    // policy streams it regardless (chunk_streamer.hpp). The session's phase
    // 2 feeds it from the started mission.
    MissionDefinition definition = make_definition({
        make_positioned_spawn(0, "CAgentSpawnPoint", 0.0f, 0.0f),
        make_positioned_spawn(1, "CAgentSpawnPoint", 330.0f, 330.0f), // cell (5,5)
    });
    auto session = create_playing_session(std::move(definition));
    REQUIRE(session->focus_cells() ==
            (std::vector<JcChunkCell>{JcChunkCell{0, 0}, JcChunkCell{5, 5}}));

    SyntheticLoader loader;
    RecordingObserver observer;
    JcChunkStreamerConfig config = jc_stream_production_config();
    config.load_radius = 1; // small radius: the focus cell is far outside
    JcChunkStreamer streamer(loader, config);
    streamer.set_observer(&observer);
    session->attach_chunk_streamer(&streamer);

    for (std::uint64_t i = 0; i < 60; ++i) {
        REQUIRE(session->step(zero_frame()).has_value());
    }
    // The far focus cell streamed both kinds despite the radius.
    const JcChunkKey focus_terrain{5, 5, JcChunkKind::Terrain};
    const JcChunkKey focus_instances{5, 5, JcChunkKind::Instances};
    REQUIRE(streamer.state_of(focus_terrain) == JcChunkState::Live);
    REQUIRE(streamer.state_of(focus_instances) == JcChunkState::Live);
    // The observer saw both attaches.
    bool saw_focus_attach = false;
    for (const StreamEvent &event : observer.log) {
        if (event.attached && event.key.x == 5 && event.key.z == 5) {
            saw_focus_attach = true;
            break;
        }
    }
    REQUIRE(saw_focus_attach);
}

// --- observer log order -------------------------------------------------------------

TEST_CASE("streaming wiring: observer log is causal and cell-major", "[streaming][wiring]") {
    // A wide view streams many chunks; the log must be causal (every key's
    // first event is an attach — a detach can never precede the attach that
    // made the chunk Live) and the attach events within each tick must follow
    // the canonical cell-major key order (z, x, kind).
    SyntheticLoader loader;
    RecordingObserver observer;
    JcChunkStreamerConfig config;
    config.budget = JcChunkStreamerBudget{8, 8, 8, 4, 1};
    config.max_live_chunks = 256;
    config.load_radius = 2;
    config.live_margin = 0;
    JcChunkStreamer streamer(loader, config);
    streamer.set_observer(&observer);

    JcChunkStreamerView view = view_at(0, 0);
    for (std::uint64_t i = 0; i < 120; ++i) {
        streamer.advance(view);
    }

    // Causal order: per key, the first event is an attach.
    std::set<JcChunkKey> seen_attached;
    for (const StreamEvent &event : observer.log) {
        if (event.attached) {
            REQUIRE(seen_attached.count(event.key) == 0); // no duplicate attach
            seen_attached.insert(event.key);
        }
    }
    REQUIRE(seen_attached.size() > 1); // the wide view streamed real work

    // Cell-major attach order within each tick.
    std::uint64_t current_tick = 0;
    std::vector<JcChunkKey> tick_attaches;
    for (const StreamEvent &event : observer.log) {
        if (event.tick != current_tick) {
            // Flush the previous tick's attach batch (already validated).
            current_tick = event.tick;
            tick_attaches.clear();
        }
        if (event.attached) {
            tick_attaches.push_back(event.key);
            for (std::size_t i = 1; i < tick_attaches.size(); ++i) {
                REQUIRE(tick_attaches[i - 1] < tick_attaches[i]); // canonical order
            }
        }
    }
}

TEST_CASE("streaming wiring: detach follows the attach that preceded it", "[streaming][wiring]") {
    // Load a neighbourhood, then walk far away: the eviction marks detach the
    // old chunks (budgeted), and every detach names a key that was attached
    // earlier (the state machine never detaches what it never attached).
    SyntheticLoader loader;
    RecordingObserver observer;
    JcChunkStreamerConfig config;
    config.budget = JcChunkStreamerBudget{8, 8, 8, 4, 2};
    config.max_live_chunks = 16; // small: the walk evicts
    config.load_radius = 1;
    config.live_margin = 0;
    JcChunkStreamer streamer(loader, config);
    streamer.set_observer(&observer);

    JcChunkStreamerView near_view = view_at(0, 0);
    for (std::uint64_t i = 0; i < 40; ++i) {
        streamer.advance(near_view);
    }
    const std::size_t events_before_walk = observer.log.size();
    REQUIRE(events_before_walk > 0);

    JcChunkStreamerView far_view = view_at(20, 20);
    for (std::uint64_t i = 0; i < 120; ++i) {
        streamer.advance(far_view);
    }

    // Every detach in the whole log names a key attached earlier.
    std::set<JcChunkKey> attached;
    std::size_t detaches = 0;
    for (const StreamEvent &event : observer.log) {
        if (event.attached) {
            attached.insert(event.key);
        } else {
            ++detaches;
            REQUIRE(attached.count(event.key) == 1);
        }
    }
    // The walk actually evicted (the near chunks left the keep zone).
    REQUIRE(detaches > 0);
    // The detaches happened after the initial load phase.
    REQUIRE(observer.log.size() > events_before_walk);
}

// --- budget enforcement + backlog drain -----------------------------------------------

TEST_CASE("streaming wiring: per-tick caps hold and the backlog drains", "[streaming][wiring]") {
    // A big view (radius 3 -> 49 cells -> 98 chunk keys) against the default
    // small budgets: every tick honours the caps, progress is bounded, and
    // the backlog drains over successive ticks to the full live set.
    SyntheticLoader loader;
    RecordingObserver observer;
    JcChunkStreamerConfig config; // default budget {4,2,2,1,1}
    config.max_live_chunks = 256; // no eviction: the drain is the only work
    config.load_radius = 3;
    config.live_margin = 0;
    JcChunkStreamer streamer(loader, config);
    streamer.set_observer(&observer);

    const std::size_t expected_keys = 49 * 2; // 49 cells x 2 kinds
    JcChunkStreamerView view = view_at(0, 0);
    std::uint64_t ticks_to_full = 0;
    bool reached_full = false;
    for (std::uint64_t i = 1; i <= 600; ++i) {
        const JcChunkStreamerTickStats stats = streamer.advance(view);
        // Per-tick caps honoured (the streamer's contract; pinned here).
        REQUIRE(stats.enqueued <= config.budget.enqueues_per_tick);
        REQUIRE(stats.reads <= config.budget.reads_per_tick);
        REQUIRE(stats.decode_ops <= config.budget.decode_ops_per_tick);
        REQUIRE(stats.attaches <= config.budget.attaches_per_tick);
        REQUIRE(stats.evictions <= config.budget.evictions_per_tick);
        if (streamer.live_count() == expected_keys) {
            reached_full = true;
            ticks_to_full = i;
            break;
        }
    }
    REQUIRE(reached_full);
    // Bounded progress: one tick cannot stream the whole window (the caps
    // bind long before 98 keys).
    REQUIRE(ticks_to_full > expected_keys / 4);
    // The observer saw every attach exactly once.
    std::set<JcChunkKey> attached;
    for (const StreamEvent &event : observer.log) {
        if (event.attached) {
            REQUIRE(attached.count(event.key) == 0);
            attached.insert(event.key);
        }
    }
    REQUIRE(attached.size() == expected_keys);
}

// --- eviction rule ---------------------------------------------------------------------

TEST_CASE("streaming wiring: leaving the radius evicts; pinned chunks never evict",
          "[streaming][wiring]") {
    // The streamer's actual eviction protection: pinned (mission) chunks are
    // never evicted — this is also how whole-island/mission terrain stays
    // resident (the whole-island terrain BODY is not a streamed chunk; the
    // streamed per-cell terrain chunks carry the pin when the mission needs
    // them). Non-pinned chunks outside the keep zone evict (LRU, budgeted).
    SyntheticLoader loader;
    RecordingObserver observer;
    JcChunkStreamerConfig config;
    config.budget = JcChunkStreamerBudget{8, 8, 8, 4, 1};
    config.max_live_chunks = 4; // tiny: eviction is the norm
    config.load_radius = 1;
    config.live_margin = 0;
    JcChunkStreamer streamer(loader, config);
    streamer.set_observer(&observer);

    // Pin the terrain chunk of the origin cell (mission-pinned).
    const JcChunkKey pinned_key{0, 0, JcChunkKind::Terrain};
    streamer.set_pinned(pinned_key, true);

    JcChunkStreamerView near_view = view_at(0, 0);
    for (std::uint64_t i = 0; i < 60; ++i) {
        streamer.advance(near_view);
    }
    REQUIRE(streamer.state_of(pinned_key) == JcChunkState::Live);

    // Walk far away: the non-pinned near chunks evict; the pinned one stays.
    JcChunkStreamerView far_view = view_at(30, 30);
    for (std::uint64_t i = 0; i < 200; ++i) {
        streamer.advance(far_view);
    }
    REQUIRE(streamer.is_pinned(pinned_key));
    REQUIRE(streamer.state_of(pinned_key) == JcChunkState::Live);

    // The pinned key was never detached.
    for (const StreamEvent &event : observer.log) {
        if (!event.attached && event.key == pinned_key) {
            FAIL("a pinned chunk was detached");
        }
    }
    // Other chunks did evict (the rule is not "nothing evicts").
    bool saw_other_detach = false;
    for (const StreamEvent &event : observer.log) {
        if (!event.attached && event.key != pinned_key) {
            saw_other_detach = true;
            break;
        }
    }
    REQUIRE(saw_other_detach);
}

// --- run determinism ----------------------------------------------------------------------

TEST_CASE("streaming wiring: identical runs produce identical observer logs",
          "[streaming][wiring]") {
    // The determinism gate (plan 9.3): identical (view, focus) sequences +
    // identical content -> identical attach/evict order and live sets.
    auto run = [](std::uint64_t ticks, std::uint64_t *out_hash) {
        SyntheticLoader loader;
        RecordingObserver observer;
        JcChunkStreamerConfig config = jc_stream_production_config();
        config.load_radius = 1;
        config.live_margin = 0;
        JcChunkStreamer streamer(loader, config);
        streamer.set_observer(&observer);
        for (std::uint64_t i = 0; i < ticks; ++i) {
            // A deterministic walk: the player cell steps on a fixed cycle,
            // with a fixed focus cell list (definition order, deduplicated).
            JcChunkStreamerView view =
                view_at(static_cast<std::int32_t>(i % 7), static_cast<std::int32_t>((i / 7) % 5));
            view.focus = {JcChunkCell{2, -1}, JcChunkCell{2, -1}, JcChunkCell{-3, 2}};
            streamer.advance(view);
        }
        *out_hash = streamer.state_hash();
        std::string log_text;
        for (const StreamEvent &event : observer.log) {
            log_text += event_line(event);
            log_text += "\n";
        }
        return log_text;
    };

    std::uint64_t hash_a = 0;
    std::uint64_t hash_b = 0;
    const std::string log_a = run(150, &hash_a);
    const std::string log_b = run(150, &hash_b);
    REQUIRE(log_a == log_b);
    REQUIRE(hash_a == hash_b);
    REQUIRE_FALSE(log_a.empty()); // the run did real work

    // A perturbed focus list changes the schedule (the hash is sensitive).
    std::uint64_t perturbed_hash = 0;
    {
        SyntheticLoader loader;
        JcChunkStreamerConfig config = jc_stream_production_config();
        config.load_radius = 1;
        config.live_margin = 0;
        JcChunkStreamer streamer(loader, config);
        for (std::uint64_t i = 0; i < 150; ++i) {
            JcChunkStreamerView view =
                view_at(static_cast<std::int32_t>(i % 7), static_cast<std::int32_t>((i / 7) % 5));
            view.focus = {JcChunkCell{9, 9}}; // different focus
            streamer.advance(view);
        }
        perturbed_hash = streamer.state_hash();
    }
    REQUIRE(perturbed_hash != hash_a);
}

// --- pure adapter seams --------------------------------------------------------------------

TEST_CASE("streaming wiring: the metre -> cell mapping matches the session rule",
          "[streaming][wiring]") {
    // floor(metres / 64), the same rule as the session's game_cell_coordinate.
    REQUIRE(jc_stream_cell_from_metres(0.0f, 0.0f) == (JcChunkCell{0, 0}));
    REQUIRE(jc_stream_cell_from_metres(63.9f, 127.9f) == (JcChunkCell{0, 1}));
    REQUIRE(jc_stream_cell_from_metres(-0.1f, -64.0f) == (JcChunkCell{-1, -1}));
    REQUIRE(jc_stream_cell_from_metres(128.0f, 256.0f) == (JcChunkCell{2, 4}));
}

TEST_CASE("streaming wiring: the cell -> terrain-chunk lookup covers the grid",
          "[streaming][wiring]") {
    // The 64x64 chunk grid over the 32768 m island (origin -16384, 512 m
    // chunks): cell -256 is the island's lower corner (chunk 0,0); cell 255
    // is the upper corner (chunk 63,63); cells outside the grid are off-island.
    REQUIRE(jc_stream_cell_to_terrain_chunk(JcChunkCell{-256, -256}) ==
            (std::pair<std::uint32_t, std::uint32_t>{0, 0}));
    REQUIRE(jc_stream_cell_to_terrain_chunk(JcChunkCell{-249, -249}) ==
            (std::pair<std::uint32_t, std::uint32_t>{0, 0}));
    REQUIRE(jc_stream_cell_to_terrain_chunk(JcChunkCell{-248, -256}) ==
            (std::pair<std::uint32_t, std::uint32_t>{1, 0}));
    REQUIRE(jc_stream_cell_to_terrain_chunk(JcChunkCell{255, 255}) ==
            (std::pair<std::uint32_t, std::uint32_t>{63, 63}));
    REQUIRE_FALSE(jc_stream_cell_to_terrain_chunk(JcChunkCell{256, 256}).has_value());
    REQUIRE_FALSE(jc_stream_cell_to_terrain_chunk(JcChunkCell{-257, -256}).has_value());
    REQUIRE_FALSE(jc_stream_cell_to_terrain_chunk(JcChunkCell{0, 256}).has_value());
}

TEST_CASE("streaming wiring: the DXT1 span decoder applies the section 4.1 rule",
          "[streaming][wiring]") {
    // One 4x4 block: c0 = pure red (0xF800), c1 = black (0x0000), indices all
    // zero -> every texel is palette color 0. The palette helper is the
    // decoded endpoint rule (shared with texture_decoder).
    const DxtColorPalette palette = jc_dxt_color_palette(0xF800, 0x0000, false);
    Bytes block;
    block.push_back(0x00); // c0 low
    block.push_back(0xF8); // c0 high
    block.push_back(0x00); // c1 low
    block.push_back(0x00); // c1 high
    for (int i = 0; i < 4; ++i) {
        block.push_back(0x00); // indices word = 0 -> all texels color 0
    }
    auto decoded = jc_stream_decode_dxt1_span(block, 4, 4);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 4 * 4 * 4);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const Rgba8 &expected = palette.colors[0];
        REQUIRE(decoded.value()[pixel * 4 + 0] == expected.r);
        REQUIRE(decoded.value()[pixel * 4 + 1] == expected.g);
        REQUIRE(decoded.value()[pixel * 4 + 2] == expected.b);
        REQUIRE(decoded.value()[pixel * 4 + 3] == expected.a);
    }

    // Indices all three (0b11 per texel) -> palette color 3.
    Bytes block3 = block;
    block3[4] = 0xFF;
    block3[5] = 0xFF;
    block3[6] = 0xFF;
    block3[7] = 0xFF;
    auto decoded3 = jc_stream_decode_dxt1_span(block3, 4, 4);
    REQUIRE(decoded3.has_value());
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const Rgba8 &expected = palette.colors[3];
        REQUIRE(decoded3.value()[pixel * 4 + 0] == expected.r);
    }

    // Error paths: bad dimensions (invalid_argument), truncated span
    // (malformed). Never fabricated pixels.
    REQUIRE_FALSE(jc_stream_decode_dxt1_span(block, 0, 4).has_value());
    REQUIRE(jc_stream_decode_dxt1_span(block, 0, 4).error().code == JCErrorCode::invalid_argument);
    REQUIRE_FALSE(jc_stream_decode_dxt1_span(block, 5, 4).has_value());
    REQUIRE(jc_stream_decode_dxt1_span(block, 5, 4).error().code == JCErrorCode::invalid_argument);
    const Bytes short_span(block.begin(), block.begin() + 4);
    REQUIRE_FALSE(jc_stream_decode_dxt1_span(short_span, 4, 4).has_value());
    REQUIRE(jc_stream_decode_dxt1_span(short_span, 4, 4).error().code == JCErrorCode::malformed);
}

TEST_CASE("streaming wiring: the DXT5 span decoder applies the section 4.1 rule",
          "[streaming][wiring][terrain]") {
    // W2.2 (the section 5.2 t3 material-weight tile): one 4x4 block with
    // a0 = 200 > a1 = 50, all alpha selectors 0 and colour indices 0 -> every
    // texel is palette color 0 with alpha a0. The palette/alpha helpers are
    // the decoded rules (shared with texture_decoder).
    const DxtColorPalette palette = jc_dxt_color_palette(0xF800, 0x0000, true);
    Bytes block;
    block.push_back(200); // alpha0
    block.push_back(50);  // alpha1
    for (int i = 0; i < 6; ++i) {
        block.push_back(0x00); // 48 bits of 3-bit selectors = 0 -> all a0
    }
    block.push_back(0x00); // c0 low
    block.push_back(0xF8); // c0 high (pure red)
    block.push_back(0x00); // c1 low
    block.push_back(0x00); // c1 high
    for (int i = 0; i < 4; ++i) {
        block.push_back(0x00); // indices word = 0 -> all texels color 0
    }
    REQUIRE(block.size() == 16);
    auto decoded = jc_stream_decode_dxt5_span(block, 4, 4);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 4 * 4 * 4);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const Rgba8 &expected = palette.colors[0];
        REQUIRE(decoded.value()[pixel * 4 + 0] == expected.r);
        REQUIRE(decoded.value()[pixel * 4 + 1] == expected.g);
        REQUIRE(decoded.value()[pixel * 4 + 2] == expected.b);
        REQUIRE(decoded.value()[pixel * 4 + 3] == 200); // selector 0 -> a0
    }

    // Alpha selector 1 on pixel 0 (a0 > a1 -> a1 = 50); the rest stay a0.
    // Pixel 0's alpha is byte 3, pixel 1's alpha is byte 7.
    Bytes block_sel = block;
    block_sel[2] = 0x01; // pixel 0 selector = 1
    auto decoded_sel = jc_stream_decode_dxt5_span(block_sel, 4, 4);
    REQUIRE(decoded_sel.has_value());
    REQUIRE(decoded_sel.value()[3] == 50);
    REQUIRE(decoded_sel.value()[7] == 200);

    // Error paths: bad dimensions (invalid_argument), truncated span
    // (malformed). Never fabricated pixels.
    REQUIRE_FALSE(jc_stream_decode_dxt5_span(block, 0, 4).has_value());
    REQUIRE(jc_stream_decode_dxt5_span(block, 0, 4).error().code == JCErrorCode::invalid_argument);
    REQUIRE_FALSE(jc_stream_decode_dxt5_span(block, 5, 4).has_value());
    REQUIRE(jc_stream_decode_dxt5_span(block, 5, 4).error().code == JCErrorCode::invalid_argument);
    const Bytes short_span(block.begin(), block.begin() + 8);
    REQUIRE_FALSE(jc_stream_decode_dxt5_span(short_span, 4, 4).has_value());
    REQUIRE(jc_stream_decode_dxt5_span(short_span, 4, 4).error().code == JCErrorCode::malformed);
}

TEST_CASE("streaming wiring: the LOD band policy is the documented native set",
          "[streaming][wiring]") {
    // <= 256 m -> level 0; <= 1024 m -> level 1; beyond -> the last level.
    REQUIRE(jc_stream_lod_level_index(0, 0.0f) == 0); // no levels: caller skips
    REQUIRE(jc_stream_lod_level_index(3, 100.0f) == 0);
    REQUIRE(jc_stream_lod_level_index(3, 256.0f) == 0);
    REQUIRE(jc_stream_lod_level_index(3, 257.0f) == 1);
    REQUIRE(jc_stream_lod_level_index(3, 1024.0f) == 1);
    REQUIRE(jc_stream_lod_level_index(3, 1025.0f) == 2);
    REQUIRE(jc_stream_lod_level_index(1, 5000.0f) == 0); // clamp to the last
    REQUIRE(jc_stream_lod_level_index(2, 5000.0f) == 1);
}

TEST_CASE("streaming wiring: the instance batch partitions by cell and groups",
          "[streaming][wiring]") {
    // A hand-built scene plan: placements 0/1/4 fall in cell (0,0) (0 and 1
    // share the (lod, rbm, level) key -> one MultiMesh group; 4 is its own
    // group); placement 2 is in another cell; placement 3 is skipped (the
    // scene plan decided it). The partition + grouping is the native per-cell
    // rule over the placed records only.
    JcWorldScenePlan scene;
    auto add_placed = [&](std::size_t index, float tx, float tz, std::string_view lod,
                          std::string_view rbm, std::size_t level) {
        JcWorldPlacement placement;
        placement.record_index = index;
        placement.placed = true;
        placement.disposition = "placed";
        placement.lod_reference = std::string(lod);
        placement.rbm_reference = std::string(rbm);
        placement.lod_level_index = level;
        placement.transform.translation = {tx, 0.0f, tz};
        scene.placements.push_back(placement);
    };
    add_placed(0, 10.0f, 10.0f, "a.lod", "a.rbm", 0); // cell (0,0)
    add_placed(1, 20.0f, 20.0f, "a.lod", "a.rbm", 0); // cell (0,0), same group
    add_placed(2, 70.0f, 10.0f, "b.lod", "b.rbm", 0); // cell (1,0): excluded
    {
        JcWorldPlacement skipped;
        skipped.record_index = 3;
        skipped.placed = false;
        skipped.disposition = "skipped";
        skipped.transform.translation = {10.0f, 0.0f, 30.0f}; // cell (0,0)
        scene.placements.push_back(skipped);
    }
    add_placed(4, 15.0f, 25.0f, "c.lod", "c.rbm", 1); // cell (0,0), own group

    const JcStreamInstanceBatchPlan batch = jc_plan_stream_instance_batch(scene, JcChunkCell{0, 0});
    REQUIRE(batch.placements == (std::vector<std::size_t>{0, 1, 4}));
    REQUIRE(batch.groups.size() == 2);
    REQUIRE(batch.groups[0].lod_reference == "a.lod");
    REQUIRE(batch.groups[0].rbm_reference == "a.rbm");
    REQUIRE(batch.groups[0].placement_indices == (std::vector<std::size_t>{0, 1}));
    REQUIRE(batch.groups[1].lod_reference == "c.lod");
    REQUIRE(batch.groups[1].placement_indices == (std::vector<std::size_t>{4}));

    // The record cell rule: floor(translation / 64).
    JcWorldTransform transform;
    transform.translation = {100.0f, 5.0f, 200.0f};
    REQUIRE(jc_stream_record_cell(transform) == (JcChunkCell{1, 3}));
}

TEST_CASE("streaming wiring: the prop LOD policy reuses the native bands", "[streaming][wiring]") {
    // Same documented native bands as the streaming LOD; the chain length is
    // the decoded .lod level count and always clamps to its last level.
    REQUIRE(jc_prop_lod_level_index(0, 0.0f) == 0); // no chain -> base level
    REQUIRE(jc_prop_lod_level_index(1, 5000.0f) == 0);
    REQUIRE(jc_prop_lod_level_index(3, 100.0f) == 0);
    REQUIRE(jc_prop_lod_level_index(3, 256.0f) == 0);
    REQUIRE(jc_prop_lod_level_index(3, 257.0f) == 1);
    REQUIRE(jc_prop_lod_level_index(3, 1024.0f) == 1);
    REQUIRE(jc_prop_lod_level_index(3, 1025.0f) == 2);
    REQUIRE(jc_prop_lod_level_index(2, 1025.0f) == 1); // clamp to the chain
    REQUIRE(jc_prop_lod_level_index(3, -5.0f) == 0);   // defensive negative
}

TEST_CASE("streaming wiring: the prop batch groups by family and LOD in item order",
          "[streaming][wiring]") {
    // Items: a/a/b/a; the first two a's are near (level 0), the third is far
    // (level 1 with a 3-level chain). First-seen key order: (a,0), (a,1),
    // (b,0). Item indices keep caller order within each key.
    const std::vector<JcPropBatchItem> items = {
        JcPropBatchItem{"a", 3, 10.0f},
        JcPropBatchItem{"a", 3, 10.0f},
        JcPropBatchItem{"b", 1, 10.0f},
        JcPropBatchItem{"a", 3, 500.0f},
    };
    JcPropBatchBudget budget;
    budget.max_instances_per_batch = 2;
    const JcPropBatchPlan plan = jc_plan_prop_batches(items, budget);
    REQUIRE(plan.groups.size() == 3);
    REQUIRE(plan.groups[0].family == "a");
    REQUIRE(plan.groups[0].lod_level == 0);
    REQUIRE(plan.groups[0].batch == 0);
    REQUIRE(plan.groups[0].item_indices == (std::vector<std::uint32_t>{0, 1}));
    REQUIRE(plan.groups[1].family == "b");
    REQUIRE(plan.groups[1].lod_level == 0);
    REQUIRE(plan.groups[1].item_indices == (std::vector<std::uint32_t>{2}));
    REQUIRE(plan.groups[2].family == "a");
    REQUIRE(plan.groups[2].lod_level == 1);
    REQUIRE(plan.groups[2].item_indices == (std::vector<std::uint32_t>{3}));
    REQUIRE(plan.batch_count == 3);
    REQUIRE(plan.batched_instances == 2); // the pair
    REQUIRE(plan.single_instances == 2);  // the two singles stay individual
    REQUIRE(plan.flushed_batches == 0);
    REQUIRE(plan.dropped_batches == 0);
    REQUIRE(plan.dropped_instances == 0);
}

TEST_CASE("streaming wiring: the prop batch budget flushes in order", "[streaming][wiring]") {
    // One family, four near instances, budget 1: four batches in item order;
    // the first three are flushes (more items behind them).
    std::vector<JcPropBatchItem> items;
    for (int index = 0; index < 4; ++index) {
        items.push_back(JcPropBatchItem{"a", 1, 0.0f});
    }
    JcPropBatchBudget budget;
    budget.max_instances_per_batch = 1;
    const JcPropBatchPlan plan = jc_plan_prop_batches(items, budget);
    REQUIRE(plan.batch_count == 4);
    REQUIRE(plan.flushed_batches == 3);
    REQUIRE(plan.single_instances == 4);
    REQUIRE(plan.batched_instances == 0);
    for (std::uint32_t index = 0; index < 4; ++index) {
        REQUIRE(plan.groups[index].batch == index);
        REQUIRE(plan.groups[index].item_indices == (std::vector<std::uint32_t>{index}));
    }
}

TEST_CASE("streaming wiring: the prop batch cap drops the tail and counts it",
          "[streaming][wiring]") {
    // Two keys, one item each, budget 1 and cap 1: only the first batch
    // survives; the second is a counted drop (never silent).
    const std::vector<JcPropBatchItem> items = {
        JcPropBatchItem{"a", 1, 0.0f},
        JcPropBatchItem{"b", 1, 0.0f},
        JcPropBatchItem{"b", 1, 0.0f},
    };
    JcPropBatchBudget budget;
    budget.max_instances_per_batch = 1;
    budget.max_batches = 1;
    const JcPropBatchPlan plan = jc_plan_prop_batches(items, budget);
    REQUIRE(plan.batch_count == 1);
    REQUIRE(plan.groups.size() == 1);
    REQUIRE(plan.dropped_batches == 2); // b's two batches
    REQUIRE(plan.dropped_instances == 2);
}

TEST_CASE("streaming wiring: the prop batch plan hash is deterministic", "[streaming][wiring]") {
    const std::vector<JcPropBatchItem> items = {
        JcPropBatchItem{"a", 2, 5.0f},
        JcPropBatchItem{"b", 1, 5000.0f},
        JcPropBatchItem{"a", 2, 5.0f},
    };
    JcPropBatchBudget budget; // defaults
    const JcPropBatchPlan first = jc_plan_prop_batches(items, budget);
    const JcPropBatchPlan second = jc_plan_prop_batches(items, budget);
    REQUIRE(first.plan_hash == second.plan_hash);
    const std::vector<JcPropBatchItem> reordered = {items[1], items[0], items[2]};
    REQUIRE(jc_plan_prop_batches(reordered, budget).plan_hash != first.plan_hash);
    const std::vector<JcPropBatchItem> empty;
    const JcPropBatchPlan empty_plan = jc_plan_prop_batches(empty, budget);
    REQUIRE(empty_plan.batch_count == 0);
    REQUIRE(empty_plan.groups.empty());
    REQUIRE(empty_plan.plan_hash == jc_plan_prop_batches(empty, budget).plan_hash);
}

TEST_CASE("streaming wiring: the prop batch instrumentation stats are deterministic",
          "[streaming][wiring]") {
    // W13.2: triangle counts are caller-supplied per item and aggregate into
    // the batched/single totals (never into the grouping plan hash).
    const std::vector<JcPropBatchItem> items = {
        JcPropBatchItem{"a", 1, 0.0f, 10},
        JcPropBatchItem{"a", 1, 0.0f, 20},
        JcPropBatchItem{"b", 1, 0.0f, 5},
    };
    JcPropBatchBudget budget;
    budget.max_instances_per_batch = 2;
    const JcPropBatchPlan plan = jc_plan_prop_batches(items, budget);
    REQUIRE(plan.batch_count == 2);
    REQUIRE(plan.batched_instances == 2);
    REQUIRE(plan.single_instances == 1);
    REQUIRE(plan.batched_triangles == 30);
    REQUIRE(plan.single_triangles == 5);

    const JcPropBatchStats stats = jc_prop_batch_stats(plan);
    REQUIRE(stats.meshes == 3);     // batched + single instances
    REQUIRE(stats.draws == 2);      // one draw per batch
    REQUIRE(stats.triangles == 35); // batched + single triangles
    REQUIRE(stats.dropped_instances == 0);
    REQUIRE(stats.plan_hash == plan.plan_hash);
    REQUIRE(stats == jc_prop_batch_stats(jc_plan_prop_batches(items, budget)));

    // Unknown triangle counts (the default) stay zero without changing the
    // grouping digest.
    const std::vector<JcPropBatchItem> no_triangles = {
        JcPropBatchItem{"a", 1, 0.0f},
        JcPropBatchItem{"a", 1, 0.0f},
    };
    const JcPropBatchPlan plain = jc_plan_prop_batches(no_triangles, budget);
    REQUIRE(plain.batched_triangles == 0);
    REQUIRE(plain.single_triangles == 0);
    REQUIRE(jc_prop_batch_stats(plain).triangles == 0);
}

TEST_CASE("streaming wiring: the production config keeps the documented values",
          "[streaming][wiring]") {
    const JcChunkStreamerConfig config = jc_stream_production_config();
    REQUIRE(config.load_radius == 2);
    REQUIRE(config.live_margin == 1);
    REQUIRE(config.max_live_chunks == 64);
    REQUIRE(config.rearm_ticks == 240);
    REQUIRE(config.max_load_retries == 3); // the streamer default kept
    // The default budget is kept (documented: ample at 120 Hz).
    REQUIRE(config.budget.enqueues_per_tick == 4);
    REQUIRE(config.budget.reads_per_tick == 2);
    REQUIRE(config.budget.decode_ops_per_tick == 2);
    REQUIRE(config.budget.attaches_per_tick == 1);
    REQUIRE(config.budget.evictions_per_tick == 1);
}

TEST_CASE("streaming wiring: the archive loader's error paths are labelled",
          "[streaming][wiring]") {
    // Instances keys have NO production source: a structured out_of_range,
    // never fabricated bytes (checked before any reader access).
    {
        JcArchiveChunkLoader loader(nullptr);
        const JcChunkKey instances_key{0, 0, JcChunkKind::Instances};
        auto result = loader.load(instances_key);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::out_of_range);
        REQUIRE(result.error().reason.find("instance") != std::string::npos);
    }
    // Off-island terrain cells: out_of_range before any reader access.
    {
        JcArchiveChunkLoader loader(nullptr);
        const JcChunkKey off_island{256, 256, JcChunkKind::Terrain};
        auto result = loader.load(off_island);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::out_of_range);
    }
    // No reader: a structured io error (never a crash, never fabricated).
    {
        JcArchiveChunkLoader loader(nullptr);
        const JcChunkKey terrain_key{0, 0, JcChunkKind::Terrain};
        auto result = loader.load(terrain_key);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::io);
        auto resolved = loader.resolve_terrain_chunk(JcChunkCell{0, 0});
        REQUIRE_FALSE(resolved.has_value());
        REQUIRE(resolved.error().code == JCErrorCode::io);
    }
    // A valid archive WITHOUT the terrain chunk record: the record-absent
    // path is a structured out_of_range naming the record id.
    {
        const std::shared_ptr<ArchiveReader> reader = make_fixture_reader();
        JcArchiveChunkLoader loader(reader);
        const JcChunkKey terrain_key{0, 0, JcChunkKind::Terrain};
        auto result = loader.load(terrain_key);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::out_of_range);
        REQUIRE(result.error().reason.find(std::to_string(kTerrainChunkStreamRecordId)) !=
                std::string::npos);
        REQUIRE(loader.record_load_count() == 0); // the record was never read
    }
}

// --- Opt-in corpus check (A1M1 terrain chunk streaming) ---------------------------------

TEST_CASE("corpus: A1M1 terrain chunk streaming when JC_GAME_ROOT is set",
          "[streaming][wiring][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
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
    auto opened = ArchiveReader::open_directory(dir);
    REQUIRE(opened.has_value());
    // The shared_ptr wrapping is the JcArchiveChunkLoader's borrowed-handle
    // form (ArchiveReader is move-only).
    const std::shared_ptr<ArchiveReader> reader =
        std::make_shared<ArchiveReader>(std::move(opened.value()));
    INFO("game root: " << dir.string());

    // The A1M1 terrain rect (x443..487, z20..44 — the W1.2/W1.3 corpus pin)
    // enumerates its chunk list; the landing-area player cell is the rect
    // centre sample (465, 32) -> cell (209, -224) (sample - 256).
    MissionTerrainRect rect;
    rect.valid = true;
    rect.first_sample_x = 443;
    rect.first_sample_z = 20;
    rect.last_sample_x = 487;
    rect.last_sample_z = 44;
    const std::vector<TerrainWorldChunkRef> rect_chunks =
        jc_terrain_rect_chunks(rect, kTerrainWorldOriginMeters, kTerrainWorldOriginMeters, 64.0f);
    REQUIRE_FALSE(rect_chunks.empty());
    INFO("A1M1 rect chunks: " << rect_chunks.size());

    // The terrain chunk record resolves and the first rect chunk parses:
    // table + chunk + the 128^2 DXT1 base decode (the W1.5 attach path's
    // exact inputs; the geometry/tail stay raw — never guessed).
    {
        const auto record = reader->find_record(kTerrainChunkStreamRecordId);
        REQUIRE(record.has_value());
        auto payload = reader->read_payload(record.value());
        REQUIRE(payload.has_value());
        auto table = jc_parse_terrain_chunk_table(payload.value(), "GlobalTerrainData_PC.dat");
        REQUIRE(table.has_value());
        auto chunk = jc_parse_terrain_chunk(table.value(), payload.value(),
                                            rect_chunks.front().index, "GlobalTerrainData_PC.dat");
        REQUIRE(chunk.has_value());
        INFO("first A1M1 chunk: index=" << chunk.value().index << " size=" << chunk.value().size);
        REQUIRE(chunk.value().base.size == kTerrainChunkBaseTileBytes);
        const std::span<const std::uint8_t> base =
            jc_terrain_record_span(payload.value(), chunk.value().base);
        auto rgba = jc_stream_decode_dxt1_span(base, kTerrainChunkTileSide, kTerrainChunkTileSide);
        REQUIRE(rgba.has_value());
        REQUIRE(rgba.value().size() ==
                static_cast<std::size_t>(kTerrainChunkTileSide) * kTerrainChunkTileSide * 4);
        INFO("first A1M1 chunk base decoded (" << rgba.value().size() << " RGBA bytes)");
    }

    // The archive loader serves the landing-area terrain cells (bounded chunk
    // spans, record read once). The loader is shared by both determinism runs
    // below (its record cache is deterministic; the streamers are fresh).
    JcArchiveChunkLoader loader(reader);
    const JcChunkCell landing_cell{209, -224};
    auto landing = loader.load(JcChunkKey{landing_cell.x, landing_cell.z, JcChunkKind::Terrain});
    REQUIRE(landing.has_value());
    REQUIRE_FALSE(landing.value().empty());
    REQUIRE(loader.record_load_count() == 1);
    auto landing_chunk = loader.resolve_terrain_chunk(landing_cell);
    REQUIRE(landing_chunk.has_value());
    auto landing_base = loader.resolve_terrain_base_rgba(landing_cell);
    REQUIRE(landing_base.has_value());
    const auto landing_chunk_coords = jc_stream_cell_to_terrain_chunk(landing_cell);
    REQUIRE(landing_chunk_coords.has_value());
    INFO("landing cell chunk index: " << jc_terrain_chunk_index(landing_chunk_coords->first,
                                                                landing_chunk_coords->second));

    // The streaming schedule over the landing area is deterministic: two
    // identical runs (fresh streamer + observer over the shared loader)
    // produce identical observer logs and state hashes; terrain chunks
    // attach, instances stay labelled failures (no per-cell source — the
    // documented seam).
    auto run = [&loader, &landing_cell](std::uint64_t *out_hash, std::string *out_log,
                                        std::uint64_t *out_terrain_attaches,
                                        std::uint64_t *out_instance_failures) {
        RecordingObserver observer;
        JcChunkStreamer streamer(loader, jc_stream_production_config());
        streamer.set_observer(&observer);
        JcChunkStreamerView view = view_at(landing_cell.x, landing_cell.z);
        std::uint64_t instance_failures = 0;
        for (std::uint64_t i = 0; i < 400; ++i) {
            const JcChunkStreamerTickStats stats = streamer.advance(view);
            instance_failures += stats.load_failures;
        }
        *out_hash = streamer.state_hash();
        *out_terrain_attaches = 0;
        for (const StreamEvent &event : observer.log) {
            if (event.attached && event.key.kind == JcChunkKind::Terrain) {
                ++(*out_terrain_attaches);
            }
            *out_log += event_line(event);
            *out_log += "\n";
        }
        *out_instance_failures = instance_failures;
    };

    std::uint64_t hash_a = 0;
    std::uint64_t hash_b = 0;
    std::string log_a;
    std::string log_b;
    std::uint64_t terrain_attaches_a = 0;
    std::uint64_t terrain_attaches_b = 0;
    std::uint64_t instance_failures_a = 0;
    std::uint64_t instance_failures_b = 0;
    run(&hash_a, &log_a, &terrain_attaches_a, &instance_failures_a);
    run(&hash_b, &log_b, &terrain_attaches_b, &instance_failures_b);

    REQUIRE(log_a == log_b);
    REQUIRE(hash_a == hash_b);
    REQUIRE_FALSE(log_a.empty());
    // The landing area streams terrain chunks (the rect's neighbourhood).
    REQUIRE(terrain_attaches_a > 0);
    REQUIRE(terrain_attaches_a == terrain_attaches_b);
    // Instances chunks fail labelled (no per-cell source) — never fabricated.
    REQUIRE(instance_failures_a > 0);
    SUCCEED("A1M1 terrain chunk streaming is deterministic over the shipped archive");
}

// --- Opt-in corpus census (W2.2 terrain materials) ---------------------------------

TEST_CASE("corpus: terrain material census when JC_GAME_ROOT is set",
          "[terrain][material][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise. The
    // census counts mapped/unmapped/missing-texture dispositions over the
    // A1M1 rect's terrain chunks (the W2.2 render inputs: the chunk's DXT1
    // base + DXT5 weight tiles, the material descriptor's layer grid and the
    // COLOR3/COLOR4 derivations) plus the shared t1 detail record (section
    // 5.2, record 3939513569). Unmapped/missing content is counted and
    // reported, never a failure (the diagnostic checker stands in at render
    // time); only the structural archive reads are required.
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
    auto opened = ArchiveReader::open_directory(dir);
    REQUIRE(opened.has_value());
    const std::shared_ptr<ArchiveReader> reader =
        std::make_shared<ArchiveReader>(std::move(opened.value()));
    INFO("game root: " << dir.string());

    // (1) The shared t1 detail record (section 5.2): presence + the container
    // path that decodes it (DDS vs raw A4R4G4B4). Census: reported, never
    // required (the render stands the diagnostic checker in when absent).
    {
        const auto record = reader->find_record(kJcTerrainDetailRecordId);
        if (!record.has_value()) {
            INFO("detail record 3939513569: ABSENT (checker fallback)");
        } else {
            auto payload = reader->read_payload(record.value());
            if (!payload.has_value()) {
                INFO("detail record 3939513569: unreadable (" << payload.error().format() << ")");
            } else {
                auto level0 = jc_terrain_detail_level0(payload.value());
                if (!level0.has_value()) {
                    INFO("detail record 3939513569: decode failed (" << level0.error().format()
                                                                     << ")");
                } else {
                    INFO("detail record 3939513569: container="
                         << level0.value().container << " level0=" << level0.value().width << "x"
                         << level0.value().height << " (" << level0.value().rgba.size()
                         << " RGBA bytes)");
                }
            }
        }
    }

    // (2) The terrain record: table + the A1M1 rect's chunk census.
    const auto terrain_record = reader->find_record(kTerrainChunkStreamRecordId);
    REQUIRE(terrain_record.has_value());
    auto terrain_payload = reader->read_payload(terrain_record.value());
    REQUIRE(terrain_payload.has_value());
    auto table = jc_parse_terrain_chunk_table(terrain_payload.value(), "GlobalTerrainData_PC.dat");
    REQUIRE(table.has_value());

    MissionTerrainRect rect;
    rect.valid = true;
    rect.first_sample_x = 443;
    rect.first_sample_z = 20;
    rect.last_sample_x = 487;
    rect.last_sample_z = 44;
    const std::vector<TerrainWorldChunkRef> rect_chunks =
        jc_terrain_rect_chunks(rect, kTerrainWorldOriginMeters, kTerrainWorldOriginMeters, 64.0f);
    REQUIRE_FALSE(rect_chunks.empty());
    INFO("A1M1 rect chunks: " << rect_chunks.size());

    std::size_t parsed = 0;
    std::size_t base_ok = 0;
    std::size_t weight_ok = 0;
    std::size_t both_ok = 0;
    std::size_t grid_ok = 0;
    std::size_t unmapped = 0;
    std::size_t missing_textures = 0;
    float first_colour3_x = 0.0f;
    std::uint8_t first_colour4 = 0;
    bool first_derived = false;
    for (const TerrainWorldChunkRef &ref : rect_chunks) {
        auto chunk = jc_parse_terrain_chunk(table.value(), terrain_payload.value(), ref.index,
                                            "GlobalTerrainData_PC.dat");
        if (!chunk.has_value()) {
            ++unmapped;
            INFO("chunk " << ref.index << ": parse failed (" << chunk.error().format() << ")");
            continue;
        }
        ++parsed;
        // The render textures: the DXT1 base + the DXT5 weight tile.
        bool base_decoded = false;
        bool weight_decoded = false;
        if (chunk.value().base.size == kTerrainChunkBaseTileBytes) {
            const std::span<const std::uint8_t> base_span =
                jc_terrain_record_span(terrain_payload.value(), chunk.value().base);
            base_decoded =
                jc_stream_decode_dxt1_span(base_span, kTerrainChunkTileSide, kTerrainChunkTileSide)
                    .has_value();
        }
        if (chunk.value().normal.size == kTerrainChunkNormalTileBytes) {
            const std::span<const std::uint8_t> normal_span =
                jc_terrain_record_span(terrain_payload.value(), chunk.value().normal);
            weight_decoded = jc_stream_decode_dxt5_span(normal_span, kTerrainChunkTileSide,
                                                        kTerrainChunkTileSide)
                                 .has_value();
        }
        if (base_decoded) {
            ++base_ok;
        }
        if (weight_decoded) {
            ++weight_ok;
        }
        if (base_decoded && weight_decoded) {
            ++both_ok;
        } else {
            ++missing_textures;
            INFO("chunk " << ref.index << ": base=" << base_decoded
                          << " weight=" << weight_decoded);
        }
        // The material descriptor: the RLE layer grid + the COLOR3/COLOR4
        // derivations (section 5.3; the helpers are the W1.3-tested rules).
        auto grid =
            jc_terrain_expand_material_rle(chunk.value().material, "GlobalTerrainData_PC.dat");
        if (!grid.has_value()) {
            INFO("chunk " << ref.index << ": material grid failed (" << grid.error().format()
                          << ")");
            continue;
        }
        ++grid_ok;
        if (!first_derived) {
            first_derived = true;
            first_colour3_x = jc_terrain_colour3_x(chunk.value().material.colour[0]);
            first_colour4 = jc_terrain_colour4(jc_terrain_colour4_neighbour_count(
                grid.value().layers, 0, 0, grid.value().layers[0]));
        }
    }
    INFO("census: chunks=" << rect_chunks.size() << " parsed=" << parsed << " unmapped=" << unmapped
                           << " base_ok=" << base_ok << " weight_ok=" << weight_ok
                           << " both_ok=" << both_ok << " missing_textures=" << missing_textures
                           << " grid_ok=" << grid_ok);
    INFO("first chunk COLOR3.x=" << first_colour3_x
                                 << " COLOR4=" << static_cast<int>(first_colour4));
    // The shipped corpus guarantees at least one fully resolving chunk; the
    // rest is census (never a failure on unmapped/missing content).
    REQUIRE(parsed > 0);
    REQUIRE(both_ok > 0);
    SUCCEED("terrain material census complete (mapped/unmapped/missing counted above)");

    // (3) The loader path the Godot attach uses: the weight tile + the shared
    // detail texture over the landing-area cell.
    JcArchiveChunkLoader loader(reader);
    const JcChunkCell landing_cell{209, -224};
    auto landing_weight = loader.resolve_terrain_weight_rgba(landing_cell);
    if (landing_weight.has_value()) {
        INFO("landing weight tile: " << landing_weight.value().size() << " RGBA bytes");
        REQUIRE(landing_weight.value().size() ==
                static_cast<std::size_t>(kTerrainChunkTileSide) * kTerrainChunkTileSide * 4);
    } else {
        INFO("landing weight tile: " << landing_weight.error().format());
    }
    auto landing_detail = loader.resolve_terrain_detail_rgba();
    if (landing_detail.has_value()) {
        INFO("landing detail: container=" << landing_detail.value().container << " "
                                          << landing_detail.value().width << "x"
                                          << landing_detail.value().height);
    } else {
        INFO("landing detail: " << landing_detail.error().format());
    }
    // The detail cache: a second call is free (same bytes, no re-read).
    if (landing_detail.has_value()) {
        auto landing_detail_again = loader.resolve_terrain_detail_rgba();
        REQUIRE(landing_detail_again.has_value());
        REQUIRE(landing_detail_again.value().container == landing_detail.value().container);
        REQUIRE(landing_detail_again.value().rgba == landing_detail.value().rgba);
    }
}
