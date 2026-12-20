#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// `.seq` sequencer timeline (docs/playability-plan.md W5.4;
// docs/decoding-reference.md 8.2.1; jcause N2.6/N9.12/N9.15).
//
// Provenance (plan 1.3 evidence vocabulary):
//  - `decoded`: the `.seq` container is the shipped XML-like text tree. An
//    action container holds one `<object>` per action; each action carries
//    `<value>` fields. Property names appear in TWO encodings in the shipped
//    corpus: readable names (`_class`, `name`, `b_fade_in`, `b_fade_time`,
//    `b_enable`, `m4_matrix`, `time`, `action`) and their 32-bit hashes
//    (`-275702508` class, `-1191454578` name, `1804328205` fade-in flag,
//    `-1832714532` fade time, `-1103010829` fade enable, `987889722` matrix,
//    `683303940` time, `248100583` action index; send-event token list
//    `-503923202`, dialog sound `-75720238`). A sibling timeline object
//    pairs `action` (index) with `time` (seconds). Action classes seen:
//    CActionMovieCamera (Matrix4x3), CActionFadeScreen, CActionSendEvent,
//    CActionPlayDialog.
//  - `native`: the fixed 120 Hz tick conversion (llround(seconds * 120),
//    plan 6.1), the entry ordering rule (authored time, then document
//    order), the derived per-entry duration (authored fade duration; other
//    kinds run to the next entry or the sequence end), the sequence end
//    tick (last authored time, extended by fade durations), the
//    fade-enable default when the field is absent (true: the action exists
//    to fade), and the player's sampling rule (an entry is due when its
//    start tick is reached; the timeline is sampled once per fixed tick).
//
// Guarantees: pure C++, engine-independent, no wall clock, no randomness,
// no hash-container iteration order. Identical bytes -> identical timeline
// and hash; identical timelines + tick counts -> identical frames, events
// and player hash.

namespace just_godot {

// The fixed mission clock (plan 6.1): 120 ticks per second. Mirrors
// MissionRuntime's kMissionTicksPerSecond (mission_runtime.hpp) so this
// header stays independent of the VM.
inline constexpr std::uint64_t kSequencerTicksPerSecond = 120;

// Action kind. `camera` requests a camera override, `fade` a screen fade,
// `action` is any other action (send-event/dialog/...).
enum class SequencerEntryKind : std::uint8_t {
    action,
    camera,
    fade,
};

const char *sequencer_entry_kind_name(SequencerEntryKind kind) noexcept;

// One decoded `.seq` action, placed on the fixed timeline.
struct SequencerEntry {
    SequencerEntryKind kind = SequencerEntryKind::action;
    std::string action_class;       // `_class` verbatim
    std::string name;               // `name` verbatim
    std::size_t authored_index = 0; // position in the action container
    double time_seconds = 0.0;      // authored timeline time
    std::uint64_t start_tick = 0;   // llround(time_seconds * 120), clamped >= 0
    std::uint64_t duration_ticks = 0;
    std::vector<std::string> events; // CActionSendEvent token list
    std::string dialog;              // CActionPlayDialog sound name
    std::array<float, 12> matrix{};  // CActionMovieCamera Matrix4x3
    bool has_matrix = false;
    bool fade_to_black = true; // b_fade_in == 0 (fade out); absent reads true
    bool fade_enabled = true;  // b_enable != 0; absent reads true (native)
    double fade_seconds = 0.0; // b_fade_time
};

// The mission-agnostic decoded sequence.
struct SequencerTimeline {
    std::vector<SequencerEntry> entries; // sorted by (time_seconds, authored_index)
    std::uint64_t end_tick = 0;          // last authored time + fade tails
    std::size_t actions = 0;             // entries with kind action
    std::size_t cameras = 0;             // entries with kind camera
    std::size_t fades = 0;               // entries with kind fade

    bool empty() const noexcept { return entries.empty(); }

    // Canonical 64-bit FNV-1a hash over the timeline in entry order (kind,
    // ticks, names, payloads, counts, end tick). Deterministic.
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one complete `.seq` payload. `source` labels errors. An empty input
// yields an empty timeline (inert, never an error); non-empty text that
// parses to no action and no timeline entry is malformed. Unknown action
// classes are kept verbatim with no invented effect.
JCResult<SequencerTimeline> jc_parse_sequence(std::span<const std::uint8_t> bytes,
                                              std::string_view source = "sequence");

// One emitted timeline entry (an entry became due during advance()).
struct SequencerEvent {
    SequencerEntryKind kind = SequencerEntryKind::action;
    std::size_t entry_index = 0; // index into SequencerTimeline::entries
    std::uint64_t tick = 0;      // player tick when emitted
    std::string action_class;
    std::string name;
    std::vector<std::string> events;
    std::string dialog;
    std::array<float, 12> matrix{};
    bool has_matrix = false;
    bool fade_to_black = true;
    float fade_alpha = 0.0f;
};

// The player state after one advance(): the events emitted during it and the
// presentation the timeline is at (newest camera / newest fade).
struct SequencerFrame {
    std::uint64_t tick = 0;     // fixed ticks advanced since start
    bool active = false;        // still before the sequence end
    bool stopped = false;       // reached the end during this advance
    std::size_t next_entry = 0; // index of the next unemitted entry
    std::size_t emitted = 0;    // total entries emitted
    std::vector<SequencerEvent> events;

    bool camera_valid = false;
    std::string camera_name;
    std::array<float, 12> camera_matrix{};

    bool fade_active = false;
    bool fade_to_black = true;
    float fade_alpha = 0.0f; // 0 clear, 1 fully black
};

// Fixed-step timeline player (pure state machine; no scene access).
// The mission VM owns WHEN the sequence starts; this player owns the
// timeline. It never feeds mission state.
class SequencerPlayer {
public:
    explicit SequencerPlayer(SequencerTimeline timeline);

    // Advances `ticks` fixed steps (120 Hz). Returns the frame after the
    // advance: events for every entry that became due, in timeline order, and
    // the presentation at the final tick. Deterministic; no wall clock. Once
    // the sequence end is passed the player is inert and later advances emit
    // nothing.
    SequencerFrame advance(std::uint64_t ticks = 1);

    const SequencerTimeline &timeline() const noexcept { return timeline_; }
    const SequencerFrame &frame() const noexcept { return frame_; }
    bool active() const noexcept { return active_; }
    std::uint64_t tick() const noexcept { return tick_; }
    std::size_t action_events() const noexcept { return action_events_; }

    // Canonical 64-bit FNV-1a hash of the player state (tick, active flag,
    // cursors, counters, presentation). Deterministic.
    std::uint64_t state_hash() const noexcept;

private:
    static constexpr std::size_t kNoEntry = static_cast<std::size_t>(-1);

    void emit_entry(std::size_t index);
    void update_presentation();
    static float fade_alpha_at(const SequencerEntry &entry, std::uint64_t tick);

    SequencerTimeline timeline_;
    std::uint64_t tick_ = 0;
    bool active_ = false;
    std::size_t next_entry_ = 0;
    std::size_t emitted_ = 0;
    std::size_t action_events_ = 0;
    std::size_t camera_entry_ = kNoEntry; // newest due camera
    std::size_t fade_entry_ = kNoEntry;   // newest due fade
    SequencerFrame frame_;
};

} // namespace just_godot
