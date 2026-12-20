// W5.4 sequencer tests (docs/playability-plan.md W5.4;
// docs/decoding-reference.md 8.2.1; jcause N2.6/N9.12/N9.15).
//
// Synthetic `.seq` text fixtures only (the shipped XML-like container shape:
// action objects with readable OR hashed property names plus a timeline object
// pairing action index with time). No wall clock, no randomness, no original
// assets in the base run. The shipped A1M1 `InGame1-Roadblock_01.seq` check is
// an opt-in corpus case that skips itself when JC_GAME_ROOT is unset.
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (sequencer.hpp), not original-engine parity.

#include "mission/sequencer.hpp"

#include "archive/archive_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

std::span<const std::uint8_t> byte_span(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

// Mirror of the shipped container: three actions (a fade with readable names,
// a camera with hashed names, a send-event with the hashed token list) and a
// timeline object pairing authored indices with times 0 / 0.5 / 1.0 s.
std::string synthetic_sequence_text() {
    return "<object name=\"actions\">\r\n"
           "<object name=\"action_0\">\r\n"
           "<value name=\"_class\" type=\"string\">CActionFadeScreen</value>\r\n"
           "<value name=\"name\" type=\"string\">Fade Screen</value>\r\n"
           "<value name=\"b_fade_in\" type=\"int\">0</value>\r\n"
           "<value name=\"b_fade_time\" type=\"float\">0.5</value>\r\n"
           "</object>\r\n"
           "<object name=\"action_1\">\r\n"
           "<value name=\"-275702508\" type=\"string\">CActionMovieCamera</value>\r\n"
           "<value name=\"-1191454578\" type=\"string\">Movie Camera</value>\r\n"
           "<value name=\"987889722\" type=\"mat\">1,0,0, 0,1,0, 0,0,1, 10,20,30</value>\r\n"
           "</object>\r\n"
           "<object name=\"action_2\">\r\n"
           "<value name=\"-275702508\" type=\"string\">CActionSendEvent</value>\r\n"
           "<value name=\"-503923202\" type=\"string\">foo bar </value>\r\n"
           "</object>\r\n"
           "</object>\r\n"
           "<object name=\"sequence\">\r\n"
           "<object name=\"entry_0\">\r\n"
           "<value name=\"time\" type=\"float\">0.5</value>\r\n"
           "<value name=\"action\" type=\"int\">1</value>\r\n"
           "</object>\r\n"
           "<object name=\"entry_1\">\r\n"
           "<value name=\"683303940\" type=\"float\">0</value>\r\n"
           "<value name=\"248100583\" type=\"int\">0</value>\r\n"
           "</object>\r\n"
           "<object name=\"entry_2\">\r\n"
           "<value name=\"683303940\" type=\"float\">1</value>\r\n"
           "<value name=\"248100583\" type=\"int\">2</value>\r\n"
           "</object>\r\n"
           "</object>\r\n";
}

SequencerTimeline synthetic_timeline() {
    const std::string text = synthetic_sequence_text();
    auto parsed = jc_parse_sequence(byte_span(text), "synthetic.seq");
    REQUIRE(parsed.has_value());
    return std::move(parsed.value());
}

} // namespace

TEST_CASE("sequencer: the .seq container parses into a deterministic timeline", "[sequencer]") {
    const std::string text = synthetic_sequence_text();
    auto parsed = jc_parse_sequence(byte_span(text), "synthetic.seq");
    REQUIRE(parsed.has_value());
    const SequencerTimeline &timeline = parsed.value();

    REQUIRE(timeline.entries.size() == 3);
    CHECK(timeline.fades == 1);
    CHECK(timeline.cameras == 1);
    CHECK(timeline.actions == 1);
    CHECK(timeline.end_tick == 120);

    // Authored time order: fade @0, camera @0.5 s, send-event @1 s.
    CHECK(timeline.entries[0].kind == SequencerEntryKind::fade);
    CHECK(timeline.entries[0].action_class == "CActionFadeScreen");
    CHECK(timeline.entries[0].start_tick == 0);
    CHECK(timeline.entries[0].duration_ticks == 60);
    CHECK(timeline.entries[0].fade_to_black);
    CHECK(timeline.entries[0].fade_seconds == 0.5);

    CHECK(timeline.entries[1].kind == SequencerEntryKind::camera);
    CHECK(timeline.entries[1].action_class == "CActionMovieCamera");
    CHECK(timeline.entries[1].start_tick == 60);
    CHECK(timeline.entries[1].has_matrix);
    CHECK(timeline.entries[1].matrix[9] == 10.0f);
    CHECK(timeline.entries[1].matrix[10] == 20.0f);
    CHECK(timeline.entries[1].matrix[11] == 30.0f);

    CHECK(timeline.entries[2].kind == SequencerEntryKind::action);
    REQUIRE(timeline.entries[2].events.size() == 2);
    CHECK(timeline.entries[2].events[0] == "foo");
    CHECK(timeline.entries[2].events[1] == "bar");

    // Identical bytes -> identical timeline and hash.
    auto again = jc_parse_sequence(byte_span(text), "synthetic.seq");
    REQUIRE(again.has_value());
    CHECK(again.value().canonical_hash() == timeline.canonical_hash());
}

TEST_CASE("sequencer: empty input is inert; non-sequence text is malformed", "[sequencer]") {
    auto empty = jc_parse_sequence(std::span<const std::uint8_t>{}, "empty.seq");
    REQUIRE(empty.has_value());
    CHECK(empty.value().empty());

    const std::string junk = "this is not a sequence";
    auto bad = jc_parse_sequence(byte_span(junk), "junk.seq");
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == JCErrorCode::malformed);
    CHECK(bad.error().source == "junk.seq");
}

TEST_CASE("sequencer: player advance is deterministic and fires entries at their ticks",
          "[sequencer][player]") {
    const SequencerTimeline timeline = synthetic_timeline();
    SequencerPlayer first(timeline);
    SequencerPlayer second(timeline);

    std::vector<std::uint64_t> event_ticks;
    for (int i = 0; i < 200; ++i) {
        const SequencerFrame a = first.advance(1);
        const SequencerFrame b = second.advance(1);
        REQUIRE(a.tick == b.tick);
        REQUIRE(a.active == b.active);
        REQUIRE(a.next_entry == b.next_entry);
        REQUIRE(a.camera_valid == b.camera_valid);
        REQUIRE(a.fade_active == b.fade_active);
        REQUIRE(a.fade_alpha == b.fade_alpha);
        REQUIRE(a.events.size() == b.events.size());
        for (std::size_t e = 0; e < a.events.size(); ++e) {
            REQUIRE(a.events[e].kind == b.events[e].kind);
            REQUIRE(a.events[e].entry_index == b.events[e].entry_index);
            REQUIRE(a.events[e].tick == b.events[e].tick);
            event_ticks.push_back(a.events[e].tick);
        }
        REQUIRE(first.state_hash() == second.state_hash());
        // Fade alpha interpolation: the fade starts at tick 0 with 0.5 s.
        if (a.tick == 30) {
            CHECK(a.fade_active);
            CHECK(a.fade_to_black);
            CHECK(std::abs(a.fade_alpha - 0.5f) < 0.0001f);
        }
    }

    // Three entries: fade due at the first tick, camera at 60, event at 120.
    REQUIRE(event_ticks.size() == 3);
    CHECK(event_ticks[0] == 1);
    CHECK(event_ticks[1] == 60);
    CHECK(event_ticks[2] == 120);

    // The sequence ends after its last authored time (ntotal 120): the stop
    // happens on tick 121 and later advances emit nothing.
    CHECK_FALSE(first.active());
    CHECK(first.tick() == 121);
    const SequencerFrame after = first.advance(10);
    CHECK(after.events.empty());
    CHECK_FALSE(after.active);
    CHECK(first.action_events() == 1);
}

TEST_CASE("sequencer: player start/stop state is explicit", "[sequencer][player]") {
    const SequencerTimeline timeline = synthetic_timeline();
    SequencerPlayer player(timeline);
    CHECK(player.active());
    CHECK(player.tick() == 0);

    const SequencerFrame first = player.advance(1);
    CHECK(first.active);
    CHECK(first.events.size() == 1);
    CHECK_FALSE(first.stopped);

    const SequencerFrame end = player.advance(120);
    CHECK(end.stopped);
    CHECK_FALSE(end.active);
    CHECK_FALSE(end.camera_valid);
    CHECK_FALSE(end.fade_active);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: the shipped A1M1 .seq parses when JC_GAME_ROOT is set", "[sequencer][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    const std::vector<SarcMatch> matches = reader.value().find_entries("InGame1-Roadblock_01.seq");
    REQUIRE_FALSE(matches.empty());
    auto bytes =
        reader.value().read_entry_bounded(matches.front().record, "InGame1-Roadblock_01.seq");
    REQUIRE(bytes);

    auto parsed =
        jc_parse_sequence(std::span<const std::uint8_t>(bytes.value().data(), bytes.value().size()),
                          "InGame1-Roadblock_01.seq");
    REQUIRE(parsed.has_value());
    const SequencerTimeline &timeline = parsed.value();
    INFO("entries=" << timeline.entries.size() << " cameras=" << timeline.cameras
                    << " fades=" << timeline.fades << " actions=" << timeline.actions
                    << " end_tick=" << timeline.end_tick);
    // The plan's pinned census of the roadblock sequence.
    CHECK(timeline.entries.size() == 9);
    CHECK(timeline.cameras == 2);
    CHECK(timeline.fades == 4);
    CHECK(timeline.actions == 3);
    // Last authored time 8.5 s; the last fade adds its 0.75 s tail.
    CHECK(timeline.end_tick == 1110);
}
