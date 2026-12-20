#include "mission/sequencer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

namespace just_godot {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        hash ^= (value >> shift) & 0xffull;
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t fnv_feed_u32(std::uint64_t hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        hash ^= (value >> shift) & 0xffu;
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t fnv_feed_float(std::uint64_t hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return fnv_feed_u32(hash, bits);
}

std::uint64_t fnv_feed_double(std::uint64_t hash, double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return fnv_feed_u64(hash, bits);
}

std::uint64_t fnv_feed_string(std::uint64_t hash, std::string_view text) noexcept {
    hash = fnv_feed_u64(hash, text.size());
    for (const char c : text) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= kFnvPrime;
    }
    return hash;
}

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

std::uint64_t seconds_to_ticks(double seconds) noexcept {
    if (!std::isfinite(seconds) || seconds <= 0.0) {
        return 0;
    }
    const double ticks = seconds * static_cast<double>(kSequencerTicksPerSecond);
    if (ticks >= static_cast<double>(std::numeric_limits<std::uint64_t>::max())) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return static_cast<std::uint64_t>(std::llround(ticks));
}

std::vector<std::string> split_tokens(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                        text[cursor] == '\r' || text[cursor] == '\n')) {
            ++cursor;
        }
        const std::size_t start = cursor;
        while (cursor < text.size() && text[cursor] != ' ' && text[cursor] != '\t' &&
               text[cursor] != '\r' && text[cursor] != '\n') {
            ++cursor;
        }
        if (cursor > start) {
            tokens.emplace_back(text.substr(start, cursor - start));
        }
    }
    return tokens;
}

bool parse_matrix(std::string_view text, std::array<float, 12> &out) noexcept {
    std::size_t cursor = 0;
    for (int i = 0; i < 12; ++i) {
        while (cursor < text.size() &&
               (text[cursor] == ' ' || text[cursor] == '\t' || text[cursor] == '\n' ||
                text[cursor] == '\r' || text[cursor] == ',')) {
            ++cursor;
        }
        if (cursor >= text.size()) {
            return false;
        }
        const std::string number(text.substr(cursor));
        char *end = nullptr;
        const float value = std::strtof(number.c_str(), &end);
        if (end == number.c_str()) {
            return false;
        }
        out[static_cast<std::size_t>(i)] = value;
        cursor += static_cast<std::size_t>(end - number.c_str());
    }
    return true;
}

bool name_matches(std::string_view name, std::string_view readable,
                  std::string_view hashed) noexcept {
    return name == readable || (!hashed.empty() && name == hashed);
}

// One `<value>` field of an object node.
struct SequenceValue {
    std::string name;
    std::string type;
    std::string text;
};

// One `<object>` node with its direct values.
struct SequenceNode {
    std::string name;
    std::vector<SequenceValue> values;
};

std::string attribute(std::string_view tag, std::string_view key) {
    std::string needle(key);
    needle += "=\"";
    const std::size_t position = tag.find(needle);
    if (position == std::string_view::npos) {
        return {};
    }
    const std::size_t start = position + needle.size();
    const std::size_t end = tag.find('"', start);
    if (end == std::string_view::npos) {
        return {};
    }
    return std::string(tag.substr(start, end - start));
}

int parse_int(std::string_view text) noexcept {
    const std::string number(trim(text));
    return static_cast<int>(std::strtol(number.c_str(), nullptr, 10));
}

double parse_double(std::string_view text) noexcept {
    const std::string number(trim(text));
    return std::strtod(number.c_str(), nullptr);
}

} // namespace

const char *sequencer_entry_kind_name(SequencerEntryKind kind) noexcept {
    switch (kind) {
    case SequencerEntryKind::action:
        return "action";
    case SequencerEntryKind::camera:
        return "camera";
    case SequencerEntryKind::fade:
        return "fade";
    }
    return "action";
}

std::uint64_t SequencerTimeline::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, entries.size());
    hash = fnv_feed_u64(hash, end_tick);
    hash = fnv_feed_u64(hash, actions);
    hash = fnv_feed_u64(hash, cameras);
    hash = fnv_feed_u64(hash, fades);
    for (const SequencerEntry &entry : entries) {
        hash = fnv_feed_u64(hash, static_cast<std::uint64_t>(entry.kind));
        hash = fnv_feed_u64(hash, entry.authored_index);
        hash = fnv_feed_double(hash, entry.time_seconds);
        hash = fnv_feed_u64(hash, entry.start_tick);
        hash = fnv_feed_u64(hash, entry.duration_ticks);
        hash = fnv_feed_string(hash, entry.action_class);
        hash = fnv_feed_string(hash, entry.name);
        hash = fnv_feed_u64(hash, entry.events.size());
        for (const std::string &event : entry.events) {
            hash = fnv_feed_string(hash, event);
        }
        hash = fnv_feed_string(hash, entry.dialog);
        hash = fnv_feed_u64(hash, entry.has_matrix ? 1u : 0u);
        for (const float component : entry.matrix) {
            hash = fnv_feed_float(hash, component);
        }
        hash = fnv_feed_u64(hash, entry.fade_to_black ? 1u : 0u);
        hash = fnv_feed_u64(hash, entry.fade_enabled ? 1u : 0u);
        hash = fnv_feed_double(hash, entry.fade_seconds);
    }
    return hash;
}

JCResult<SequencerTimeline> jc_parse_sequence(std::span<const std::uint8_t> bytes,
                                              std::string_view source) {
    SequencerTimeline timeline;
    if (bytes.empty()) {
        return JCResult<SequencerTimeline>::ok(std::move(timeline));
    }
    const std::string_view text(reinterpret_cast<const char *>(bytes.data()), bytes.size());

    std::vector<SequenceNode> stack;
    std::vector<SequencerEntry> actions; // document order
    std::vector<std::pair<int, double>> times;

    const auto classify = [&actions, &times](SequenceNode &&node) {
        std::string class_name;
        std::string display_name;
        std::string events_text;
        std::string dialog;
        std::string matrix_text;
        bool has_matrix_text = false;
        int fade_flag = -1;
        bool has_fade_flag = false;
        double fade_seconds = 0.0;
        bool has_fade_time = false;
        int fade_enable = 0;
        bool has_fade_enable = false;
        int action_index = -1;
        bool has_action_index = false;
        double time_seconds = 0.0;
        bool has_time = false;
        for (const SequenceValue &value : node.values) {
            if (name_matches(value.name, "_class", "-275702508")) {
                class_name = value.text;
            } else if (name_matches(value.name, "name", "-1191454578")) {
                display_name = value.text;
            } else if (name_matches(value.name, "events", "-503923202")) {
                events_text = value.text;
            } else if (name_matches(value.name, "dialog", "-75720238")) {
                dialog = value.text;
            } else if (name_matches(value.name, "m4_matrix", "987889722")) {
                matrix_text = value.text;
                has_matrix_text = true;
            } else if (name_matches(value.name, "b_fade_in", "1804328205")) {
                fade_flag = parse_int(value.text);
                has_fade_flag = true;
            } else if (name_matches(value.name, "b_fade_time", "-1832714532")) {
                fade_seconds = parse_double(value.text);
                has_fade_time = true;
            } else if (name_matches(value.name, "b_enable", "-1103010829")) {
                fade_enable = parse_int(value.text);
                has_fade_enable = true;
            } else if (name_matches(value.name, "action", "248100583")) {
                action_index = parse_int(value.text);
                has_action_index = true;
            } else if (name_matches(value.name, "time", "683303940")) {
                time_seconds = parse_double(value.text);
                has_time = true;
            }
        }
        if (!class_name.empty()) {
            SequencerEntry entry;
            entry.action_class = std::move(class_name);
            entry.name = std::move(display_name);
            entry.authored_index = actions.size();
            entry.events = split_tokens(events_text);
            entry.dialog = std::move(dialog);
            if (has_matrix_text) {
                entry.has_matrix = parse_matrix(matrix_text, entry.matrix);
            }
            if (has_fade_flag) {
                entry.fade_to_black = fade_flag != 1;
            }
            if (has_fade_time) {
                entry.fade_seconds = fade_seconds;
            }
            if (has_fade_enable) {
                entry.fade_enabled = fade_enable != 0;
            }
            if (entry.action_class == "CActionMovieCamera" || entry.has_matrix) {
                entry.kind = SequencerEntryKind::camera;
            } else if (entry.action_class == "CActionFadeScreen" || has_fade_flag ||
                       has_fade_time) {
                entry.kind = SequencerEntryKind::fade;
            } else {
                entry.kind = SequencerEntryKind::action;
            }
            actions.push_back(std::move(entry));
        } else if (has_action_index && has_time) {
            times.emplace_back(action_index, time_seconds);
        }
    };

    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const std::size_t open = text.find('<', cursor);
        if (open == std::string_view::npos) {
            break;
        }
        if (text.compare(open, 2, "</") == 0) {
            if (text.compare(open, 9, "</object>") == 0) {
                cursor = open + 9;
                if (stack.empty()) {
                    continue;
                }
                SequenceNode node = std::move(stack.back());
                stack.pop_back();
                classify(std::move(node));
            } else {
                const std::size_t close = text.find('>', open);
                cursor = close == std::string_view::npos ? open + 1 : close + 1;
            }
            continue;
        }
        if (text.compare(open, 7, "<object") == 0) {
            const std::size_t close = text.find('>', open);
            if (close == std::string_view::npos) {
                return JCResult<SequencerTimeline>::err(
                    JCError{JCErrorCode::malformed, std::string(source),
                            static_cast<JCOffset>(open), "unterminated <object tag"});
            }
            const std::string_view tag = text.substr(open, close - open + 1);
            SequenceNode node;
            node.name = attribute(tag, "name");
            const bool self_closing = tag.size() >= 2 && tag[tag.size() - 2] == '/';
            if (self_closing) {
                classify(std::move(node));
            } else {
                stack.push_back(std::move(node));
            }
            cursor = close + 1;
        } else if (text.compare(open, 6, "<value") == 0) {
            const std::size_t close = text.find('>', open);
            if (close == std::string_view::npos) {
                return JCResult<SequencerTimeline>::err(
                    JCError{JCErrorCode::malformed, std::string(source),
                            static_cast<JCOffset>(open), "unterminated <value tag"});
            }
            const std::string_view tag = text.substr(open, close - open + 1);
            SequenceValue value;
            value.name = attribute(tag, "name");
            value.type = attribute(tag, "type");
            const bool self_closing = tag.size() >= 2 && tag[tag.size() - 2] == '/';
            if (!self_closing) {
                const std::size_t text_end = text.find('<', close + 1);
                if (text_end == std::string_view::npos) {
                    return JCResult<SequencerTimeline>::err(
                        JCError{JCErrorCode::malformed, std::string(source),
                                static_cast<JCOffset>(open), "unterminated <value text"});
                }
                value.text = std::string(trim(text.substr(close + 1, text_end - close - 1)));
                cursor = text_end;
            } else {
                cursor = close + 1;
            }
            if (!stack.empty()) {
                stack.back().values.push_back(std::move(value));
            }
        } else {
            cursor = open + 1;
        }
    }

    // Authored index -> time, in document order (a duplicate index keeps the
    // last authored time, the shipped format's map semantics).
    for (const auto &[index, seconds] : times) {
        if (index >= 0 && static_cast<std::size_t>(index) < actions.size()) {
            actions[static_cast<std::size_t>(index)].time_seconds = seconds;
        }
    }
    std::stable_sort(actions.begin(), actions.end(),
                     [](const SequencerEntry &a, const SequencerEntry &b) {
        if (a.time_seconds != b.time_seconds) {
            return a.time_seconds < b.time_seconds;
        }
        return a.authored_index < b.authored_index;
    });
    if (actions.empty() && times.empty()) {
        return JCResult<SequencerTimeline>::err(
            JCError{JCErrorCode::malformed, std::string(source), 0,
                    "no .seq action and no timeline entry found"});
    }

    for (SequencerEntry &entry : actions) {
        entry.start_tick = seconds_to_ticks(entry.time_seconds);
        if (entry.kind == SequencerEntryKind::fade) {
            entry.duration_ticks = seconds_to_ticks(entry.fade_seconds);
        }
        timeline.end_tick = std::max(timeline.end_tick, entry.start_tick);
        if (entry.kind == SequencerEntryKind::fade) {
            timeline.end_tick =
                std::max(timeline.end_tick, entry.start_tick + entry.duration_ticks);
        }
        switch (entry.kind) {
        case SequencerEntryKind::action:
            ++timeline.actions;
            break;
        case SequencerEntryKind::camera:
            ++timeline.cameras;
            break;
        case SequencerEntryKind::fade:
            ++timeline.fades;
            break;
        }
    }
    // Derived durations (native): non-fade entries run to the next entry's
    // start (or the sequence end); fades keep their authored duration.
    for (std::size_t i = 0; i < actions.size(); ++i) {
        SequencerEntry &entry = actions[i];
        if (entry.kind == SequencerEntryKind::fade) {
            continue;
        }
        const std::uint64_t next =
            i + 1 < actions.size() ? actions[i + 1].start_tick : timeline.end_tick;
        entry.duration_ticks = next > entry.start_tick ? next - entry.start_tick : 0;
    }
    timeline.entries = std::move(actions);
    return JCResult<SequencerTimeline>::ok(std::move(timeline));
}

SequencerPlayer::SequencerPlayer(SequencerTimeline timeline)
    : timeline_(std::move(timeline)), active_(!timeline_.entries.empty()) {}

float SequencerPlayer::fade_alpha_at(const SequencerEntry &entry, std::uint64_t tick) {
    const double elapsed = tick > entry.start_tick
                               ? static_cast<double>(tick - entry.start_tick) /
                                     static_cast<double>(kSequencerTicksPerSecond)
                               : 0.0;
    double t = 0.0;
    if (entry.fade_seconds > 1e-9) {
        t = std::clamp(elapsed / entry.fade_seconds, 0.0, 1.0);
    } else {
        t = entry.fade_to_black ? 1.0 : 0.0;
    }
    const double alpha = entry.fade_to_black ? t : 1.0 - t;
    return static_cast<float>(alpha);
}

void SequencerPlayer::update_presentation() {
    if (camera_entry_ != kNoEntry) {
        const SequencerEntry &entry = timeline_.entries[camera_entry_];
        frame_.camera_valid = entry.has_matrix;
        frame_.camera_name = entry.name;
        frame_.camera_matrix = entry.matrix;
    }
    if (fade_entry_ != kNoEntry) {
        const SequencerEntry &entry = timeline_.entries[fade_entry_];
        frame_.fade_active = entry.fade_enabled;
        frame_.fade_to_black = entry.fade_to_black;
        frame_.fade_alpha = fade_alpha_at(entry, tick_);
    }
}

void SequencerPlayer::emit_entry(std::size_t index) {
    const SequencerEntry &entry = timeline_.entries[index];
    SequencerEvent event;
    event.kind = entry.kind;
    event.entry_index = index;
    event.tick = tick_;
    event.action_class = entry.action_class;
    event.name = entry.name;
    event.events = entry.events;
    event.dialog = entry.dialog;
    event.matrix = entry.matrix;
    event.has_matrix = entry.has_matrix;
    event.fade_to_black = entry.fade_to_black;
    if (entry.kind == SequencerEntryKind::camera) {
        camera_entry_ = index;
    } else if (entry.kind == SequencerEntryKind::fade) {
        fade_entry_ = index;
        event.fade_alpha = fade_alpha_at(entry, tick_);
    } else {
        ++action_events_;
    }
    frame_.events.push_back(std::move(event));
    ++emitted_;
}

SequencerFrame SequencerPlayer::advance(std::uint64_t ticks) {
    frame_.events.clear();
    frame_.stopped = false;
    for (std::uint64_t i = 0; i < ticks && active_; ++i) {
        ++tick_;
        while (next_entry_ < timeline_.entries.size() &&
               timeline_.entries[next_entry_].start_tick <= tick_) {
            emit_entry(next_entry_);
            ++next_entry_;
        }
        update_presentation();
        if (tick_ > timeline_.end_tick) {
            active_ = false;
            frame_.stopped = true;
            frame_.camera_valid = false;
            frame_.fade_active = false;
        }
    }
    frame_.tick = tick_;
    frame_.active = active_;
    frame_.next_entry = next_entry_;
    frame_.emitted = emitted_;
    return frame_;
}

std::uint64_t SequencerPlayer::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, tick_);
    hash = fnv_feed_u64(hash, active_ ? 1u : 0u);
    hash = fnv_feed_u64(hash, next_entry_);
    hash = fnv_feed_u64(hash, emitted_);
    hash = fnv_feed_u64(hash, action_events_);
    hash = fnv_feed_u64(hash, camera_entry_ == kNoEntry ? ~0ull : camera_entry_);
    hash = fnv_feed_u64(hash, fade_entry_ == kNoEntry ? ~0ull : fade_entry_);
    hash = fnv_feed_u64(hash, frame_.camera_valid ? 1u : 0u);
    hash = fnv_feed_string(hash, frame_.camera_name);
    for (const float component : frame_.camera_matrix) {
        hash = fnv_feed_float(hash, component);
    }
    hash = fnv_feed_u64(hash, frame_.fade_active ? 1u : 0u);
    hash = fnv_feed_u64(hash, frame_.fade_to_black ? 1u : 0u);
    hash = fnv_feed_float(hash, frame_.fade_alpha);
    return hash;
}

} // namespace just_godot
