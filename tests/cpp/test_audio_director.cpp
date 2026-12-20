// AudioDirector tests (docs/next-steps.md step 6, M7;
// docs/implementation-plan.md section 8.1 audio architecture;
// docs/decoding-reference.md sections 8.2/9). All synthetic: injected sound
// descriptors, hand-built CSW2 `.sab`/CTF2 `.sob` byte fixtures for the
// bank-backed provider, one synthetic MissionDefinition for the
// completion -> mission-token feed. CI-safe: no corpus, no Godot, no wall
// clock, no randomness, no original assets.
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see runtime/audio_director.hpp), not original-engine parity.
// The bank-fixture cases pin the DECODED reader layouts the provider adapter
// builds on (docs/decoding-reference.md section 9).

#include "runtime/audio_director.hpp"

#include "assets/audio_bank_reader.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- synthetic sound provider ----------------------------------------------------

// Injects fake sounds by name and by bank slot with known durations, so the
// director is testable without real `.sab`/`.sob` bytes. Storage is std::map
// (ordered): iteration is never hash-order dependent. Descriptor provenance
// is labelled native — a synthetic injection is a labeled replacement for
// absent content, never presented as decoded (plan section 1.3).
class SyntheticProvider final : public JCSoundProvider {
public:
    // Adds a named sound with an exact duration in fixed-clock ticks: at the
    // synthetic 12,000 Hz rate, frames = ticks * 100 makes
    // jc_audio_duration_ticks(frames, rate) == ticks exactly.
    void add(std::string name, std::uint64_t duration_ticks, std::uint32_t channels = 1,
             std::optional<JCAudioAttenuation> attenuation = std::nullopt, bool loops = false) {
        JCSoundDescriptor sound;
        sound.name = std::move(name);
        sound.channels = channels;
        sound.rate = 12000;
        sound.frames = duration_ticks * 100;
        sound.loops = loops;
        sound.attenuation = attenuation;
        sound.provenance = JCProvenance::native;
        named_[sound.name] = std::move(sound);
    }

    void add_slot(std::uint32_t bank_slot, std::uint32_t sample_index, JCSoundDescriptor sound) {
        slots_.emplace(std::make_pair(bank_slot, sample_index), std::move(sound));
    }

    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::uint32_t bank_slot,
                                                      std::uint32_t sample_index) override {
        const auto it = slots_.find(std::make_pair(bank_slot, sample_index));
        if (it == slots_.end()) {
            JCError error;
            error.code = JCErrorCode::out_of_range;
            error.source = "synthetic";
            error.reason = "no synthetic sound at slot " + std::to_string(bank_slot) + " sample " +
                           std::to_string(sample_index);
            return JCResult<JCSoundDescriptor>::err(std::move(error));
        }
        return JCResult<JCSoundDescriptor>::ok(it->second);
    }

    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::string_view name) override {
        const auto it = named_.find(std::string(name));
        if (it == named_.end()) {
            JCError error;
            error.code = JCErrorCode::out_of_range;
            error.source = "synthetic";
            error.reason = "no synthetic sound named '" + std::string(name) + "'";
            return JCResult<JCSoundDescriptor>::err(std::move(error));
        }
        return JCResult<JCSoundDescriptor>::ok(it->second);
    }

private:
    std::map<std::string, JCSoundDescriptor> named_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, JCSoundDescriptor> slots_;
};

// --- request builders ---------------------------------------------------------------

JCAudioPlayRequest by_name(std::string name, JCAudioBus bus = JCAudioBus::sfx, int priority = 0) {
    JCAudioPlayRequest request;
    request.name = std::move(name);
    request.bus = bus;
    request.priority = priority;
    return request;
}

JCAudioPlayRequest by_slot(std::uint32_t bank_slot, std::uint32_t sample_index,
                           JCAudioBus bus = JCAudioBus::sfx) {
    JCAudioPlayRequest request;
    request.bank_slot = bank_slot;
    request.sample_index = sample_index;
    request.bus = bus;
    return request;
}

// --- synthetic CSW2 `.sab` / CTF2 `.sob` fixture builders ----------------------------
// Layouts follow docs/decoding-reference.md section 9 (same builders as
// test_audio_bank_reader.cpp; synthetic bytes only).

void append_u32(Bytes &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}

void append_magic(Bytes &out, std::string_view magic) {
    out.insert(out.end(), magic.begin(), magic.end());
}

void write_u32_at(Bytes &out, std::size_t at, std::uint32_t value) {
    if (out.size() < at + 4) {
        out.resize(at + 4, 0);
    }
    out[at + 0] = static_cast<std::uint8_t>(value & 0xffu);
    out[at + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    out[at + 2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    out[at + 3] = static_cast<std::uint8_t>(value >> 24);
}

void write_f32_at(Bytes &out, std::size_t at, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    write_u32_at(out, at, bits);
}

struct SabDescSpec {
    std::uint32_t channels = 1;
    std::uint32_t rate = 22050;
    std::uint32_t data_bytes = 64;
};

// Builds a valid CSW2 bank: 24-byte header, sample_count x 28-byte
// descriptors at +0x18 with sequentially block-aligned payload offsets, then
// the payload (block_count x alignment bytes) ending at the end of the file.
Bytes make_sab(const std::vector<SabDescSpec> &descriptors, std::uint32_t bank_slot) {
    const std::uint32_t alignment = 32;
    Bytes out;
    append_magic(out, "CSW2");
    append_u32(out, kSabVersionA);
    append_u32(out, static_cast<std::uint32_t>(descriptors.size()));
    append_u32(out, alignment);
    const std::size_t block_count_at = out.size();
    append_u32(out, 0); // placeholder; patched below
    append_u32(out, bank_slot);

    std::uint64_t used = 0;
    for (const SabDescSpec &spec : descriptors) {
        append_u32(out, 1); // is_file: always 1 in the shipped banks
        append_u32(out, spec.channels);
        append_u32(out, spec.rate);
        append_u32(out, spec.data_bytes);
        append_u32(out, 0); // loop_start: always 0 in the shipped banks
        append_u32(out, 0); // loop_end
        append_u32(out, static_cast<std::uint32_t>(used));
        used += spec.data_bytes;
        used = (used + alignment - 1) / alignment * alignment;
    }
    if (descriptors.empty()) {
        used = 0;
    } else if (used == 0) {
        used = alignment;
    }
    write_u32_at(out, block_count_at, static_cast<std::uint32_t>(used / alignment));
    for (std::uint64_t i = 0; i < used; ++i) {
        out.push_back(static_cast<std::uint8_t>((i * 7 + 3) & 0xffu));
    }
    return out;
}

struct SobObjectSpec {
    std::uint32_t type = 0; // low byte = kind (0/1/5 sound); bit 0 adds a 3D block
    float min_distance = 10.0f;
    float max_distance = 100.0f;
    float rolloff = 1.0f;
    std::uint32_t loop_flag = 0;
    std::uint32_t bank_slot = 240;
    std::uint32_t sample_index = 0;
};

// Builds a valid CTF2 file: 16-byte header, then each object (44-byte base,
// optional 64-byte 3D block when type & 1, then one sound item), then the
// sequential name table running to end of file.
Bytes make_sob(const std::vector<SobObjectSpec> &objects, const std::vector<std::string> &names) {
    Bytes out;
    append_magic(out, "CTF2");
    append_u32(out, kSobVersion);
    append_u32(out, static_cast<std::uint32_t>(objects.size()));
    append_u32(out, 210); // group: per-file identifier, preserved raw

    for (const SobObjectSpec &spec : objects) {
        append_u32(out, spec.type);   // +0x00
        append_u32(out, 0);           // +0x04 flags
        append_u32(out, 0);           // +0x08 gain
        for (int i = 0; i < 5; ++i) { // +0x0C..0x1F unknown base low bytes
            append_u32(out, 0);
        }
        append_u32(out, 1);           // +0x20 item_count: one sound item
        for (int i = 0; i < 2; ++i) { // +0x24..0x2B unknown base high bytes
            append_u32(out, 0);
        }
        if ((spec.type & 1u) != 0u) {
            for (std::size_t i = 0; i < 64; ++i) {
                out.push_back(0);
            }
            write_f32_at(out, out.size() - 64 + kSob3dMinDistance, spec.min_distance);
            write_f32_at(out, out.size() - 64 + kSob3dMaxDistance, spec.max_distance);
            write_f32_at(out, out.size() - 64 + kSob3dRolloff, spec.rolloff);
        }
        append_u32(out, spec.loop_flag);
        append_u32(out, spec.bank_slot);
        append_u32(out, spec.sample_index);
        append_u32(out, 0); // level
        append_u32(out, 0); // cents
        append_u32(out, 0); // random_cents
        append_u32(out, 0); // random_level
    }

    for (std::size_t i = 0; i < names.size(); ++i) {
        append_u32(out, static_cast<std::uint32_t>(i));
        append_u32(out, static_cast<std::uint32_t>(names[i].size()));
        out.insert(out.end(), names[i].begin(), names[i].end());
    }
    return out;
}

// --- mission fixture builders (in-memory; no Raw Property bytes) ---------------------

MissionDefinition make_dialog_definition(std::string sound_name, std::string start_token,
                                         std::string finish_token) {
    MissionObject object;
    object.root_index = 0;
    object.class_name = "CDialog";
    object.display = "Dialog0";
    MissionDialogFields fields;
    fields.sound = std::move(sound_name);
    fields.start_tokens = {std::move(start_token)};
    fields.finish_tokens = {std::move(finish_token)};
    object.dialog = std::move(fields);

    MissionDefinition definition;
    definition.objects = {std::move(object)};
    definition.source = "synthetic_audio_director.bl";
    return definition;
}

MissionToken make_token(std::string text) {
    MissionToken token;
    token.text = std::move(text);
    token.origin = "test";
    token.sequence = 0;
    token.tick = 0;
    return token;
}

// Finds one event of a kind in a collected stream (first match; tests assert
// exact counts separately).
const JCAudioEvent *find_event(const std::vector<JCAudioEvent> &events, JCAudioEventKind kind) {
    for (const JCAudioEvent &event : events) {
        if (event.kind == kind) {
            return &event;
        }
    }
    return nullptr;
}

std::size_t count_events(const std::vector<JCAudioEvent> &events, JCAudioEventKind kind) {
    std::size_t count = 0;
    for (const JCAudioEvent &event : events) {
        if (event.kind == kind) {
            ++count;
        }
    }
    return count;
}

} // namespace

// --- resolution ------------------------------------------------------------------------

TEST_CASE("resolution: by name and by bank slot", "[audio][director]") {
    SyntheticProvider provider;
    provider.add("footstep", 120);
    JCSoundDescriptor slot_sound;
    slot_sound.name = "sab:240:22";
    slot_sound.channels = 1;
    slot_sound.rate = 22050;
    slot_sound.frames = 92991; // the reference line's frame count (decoding-reference 8.2)
    slot_sound.provenance = JCProvenance::native;
    provider.add_slot(240, 22, slot_sound);

    JCAudioDirector director(provider);

    SECTION("by name") {
        JCResult<JCAudioVoice> voice = director.play(by_name("footstep"));
        REQUIRE(voice);
        REQUIRE(voice.value().sound_name == "footstep");
        REQUIRE(voice.value().duration_ticks == 120);
        REQUIRE(voice.value().rate == 12000);
        REQUIRE(voice.value().channels == 1);
        REQUIRE(voice.value().start_tick == 0);
        REQUIRE(voice.value().end_tick == 120);
    }

    SECTION("by bank slot") {
        JCResult<JCAudioVoice> voice = director.play(by_slot(240, 22));
        REQUIRE(voice);
        REQUIRE(voice.value().sound_name == "sab:240:22");
        // llround(92991 * 120 / 22050) = 506 ticks (the reference line's duration).
        REQUIRE(voice.value().duration_ticks == 506);
        REQUIRE(voice.value().rate == 22050);
    }

    SECTION("exactly one resolution key is required") {
        JCAudioPlayRequest both = by_name("footstep");
        both.bank_slot = 240;
        both.sample_index = 22;
        JCResult<JCAudioVoice> result = director.play(both);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);

        JCResult<JCAudioVoice> none = director.play(JCAudioPlayRequest{});
        REQUIRE_FALSE(none);
        REQUIRE(none.error().code == JCErrorCode::invalid_argument);
    }

    SECTION("unknown sounds are structured errors, not crashes") {
        JCResult<JCAudioVoice> result = director.play(by_name("missing"));
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::out_of_range);

        JCResult<JCAudioVoice> slot_miss = director.play(by_slot(999, 0));
        REQUIRE_FALSE(slot_miss);
        REQUIRE(slot_miss.error().code == JCErrorCode::out_of_range);
    }

    SECTION("malformed descriptors are rejected") {
        JCSoundDescriptor zero_rate;
        zero_rate.name = "zero_rate";
        zero_rate.channels = 1;
        zero_rate.rate = 0;
        zero_rate.frames = 100;
        provider.add_slot(7, 7, zero_rate);
        JCResult<JCAudioVoice> result = director.play(by_slot(7, 7));
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);
        REQUIRE(director.voice_count() == 0);
    }

    SECTION("a zero-capacity director rejects every play") {
        JCAudioDirector tiny(provider, 0);
        JCResult<JCAudioVoice> result = tiny.play(by_name("footstep"));
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("jc_audio_duration_ticks uses the fixed 120 Hz clock", "[audio][director]") {
    // Plan section 6.1: dt = 1/120 s; llround conversion (mission VM rule).
    REQUIRE(jc_audio_duration_ticks(100, 12000) == 1);
    REQUIRE(jc_audio_duration_ticks(22050, 22050) == 120); // exactly 1.0 s
    REQUIRE(jc_audio_duration_ticks(92991, 22050) == 506); // the reference line
    REQUIRE(jc_audio_duration_ticks(0, 22050) == 0);
    REQUIRE(jc_audio_duration_ticks(1, 0) == 0); // defensive: zero rate maps to 0
}

// --- routing ---------------------------------------------------------------------------

TEST_CASE("routing classifies SFX/Music/Dialogue and 3D/2D as data", "[audio][director]") {
    // Plan section 8.1: Master/SFX/Music/Dialogue buses; world sounds 3D,
    // music/UI 2D; the dialogue default is a documented native interpretation.
    REQUIRE(jc_audio_default_dimension(JCAudioBus::sfx) == JCAudioDimension::world_3d);
    REQUIRE(jc_audio_default_dimension(JCAudioBus::music) == JCAudioDimension::ui_2d);
    REQUIRE(jc_audio_default_dimension(JCAudioBus::dialogue) == JCAudioDimension::ui_2d);
    REQUIRE(jc_audio_default_dimension(JCAudioBus::master) == JCAudioDimension::ui_2d);

    JCSoundDescriptor plain;
    plain.name = "plain";
    JCAudioRoute sfx_route = jc_audio_resolve_route(by_name("x"), plain);
    REQUIRE(sfx_route.bus == JCAudioBus::sfx);
    REQUIRE(sfx_route.dimension == JCAudioDimension::world_3d);
    // The docs' common authored attenuation case (decoding-reference 9).
    REQUIRE(sfx_route.attenuation.min_distance == 10.0f);
    REQUIRE(sfx_route.attenuation.max_distance == 100.0f);
    REQUIRE(sfx_route.attenuation.rolloff == 1.0f);

    JCAudioPlayRequest music_request = by_name("theme", JCAudioBus::music);
    JCAudioRoute music_route = jc_audio_resolve_route(music_request, plain);
    REQUIRE(music_route.bus == JCAudioBus::music);
    REQUIRE(music_route.dimension == JCAudioDimension::ui_2d);

    JCAudioPlayRequest dialogue_request = by_name("line", JCAudioBus::dialogue);
    JCAudioRoute dialogue_route = jc_audio_resolve_route(dialogue_request, plain);
    REQUIRE(dialogue_route.bus == JCAudioBus::dialogue);
    REQUIRE(dialogue_route.dimension == JCAudioDimension::ui_2d);

    SECTION("per-request dimension override wins") {
        JCAudioPlayRequest override = by_name("boom", JCAudioBus::sfx);
        override.dimension = JCAudioDimension::ui_2d;
        REQUIRE(jc_audio_resolve_route(override, plain).dimension == JCAudioDimension::ui_2d);
    }

    SECTION("attenuation chain: request > descriptor > 10/100/1 default") {
        JCSoundDescriptor with_block;
        with_block.name = "with_block";
        with_block.attenuation = JCAudioAttenuation{10.0f, 50.0f, 1.0f}; // vehicle-doors case
        REQUIRE(jc_audio_resolve_route(by_name("x"), with_block).attenuation.max_distance == 50.0f);

        JCAudioPlayRequest override = by_name("x");
        override.attenuation = JCAudioAttenuation{5.0f, 500.0f, 0.0f};
        JCAudioRoute route = jc_audio_resolve_route(override, with_block);
        REQUIRE(route.attenuation.min_distance == 5.0f);
        REQUIRE(route.attenuation.max_distance == 500.0f);
        REQUIRE(route.attenuation.rolloff == 0.0f);
    }

    SECTION("mission-input classes are dialogue and music") {
        REQUIRE(jc_audio_is_mission_input(JCAudioBus::dialogue));
        REQUIRE(jc_audio_is_mission_input(JCAudioBus::music));
        REQUIRE_FALSE(jc_audio_is_mission_input(JCAudioBus::sfx));
        REQUIRE_FALSE(jc_audio_is_mission_input(JCAudioBus::master));
    }

    SECTION("voices carry their routing decision") {
        SyntheticProvider provider;
        provider.add("alarm", 60);
        provider.add("theme", 60);
        JCAudioDirector director(provider);
        JCResult<JCAudioVoice> sfx_voice = director.play(by_name("alarm", JCAudioBus::sfx));
        REQUIRE(sfx_voice);
        REQUIRE(sfx_voice.value().bus == JCAudioBus::sfx);
        REQUIRE(sfx_voice.value().dimension == JCAudioDimension::world_3d);
        JCResult<JCAudioVoice> music_voice = director.play(by_name("theme", JCAudioBus::music));
        REQUIRE(music_voice);
        REQUIRE(music_voice.value().bus == JCAudioBus::music);
        REQUIRE(music_voice.value().dimension == JCAudioDimension::ui_2d);
    }

    SECTION("stable names") {
        REQUIRE(std::string_view(jc_audio_bus_name(JCAudioBus::dialogue)) == "dialogue");
        REQUIRE(std::string_view(jc_audio_dimension_name(JCAudioDimension::world_3d)) ==
                "world_3d");
        REQUIRE(std::string_view(jc_audio_event_kind_name(JCAudioEventKind::voice_completed)) ==
                "voice_completed");
    }
}

// --- voice allocation --------------------------------------------------------------------

TEST_CASE("voice allocation is bounded and reclaims deterministically", "[audio][director]") {
    SyntheticProvider provider;
    provider.add("a", 120);
    provider.add("b", 120);
    provider.add("c", 120);
    provider.add("loop_a", 120, 1, std::nullopt, true);

    SECTION("N+1 concurrent plays reclaim the oldest (lowest priority, tie rules)") {
        JCAudioDirector director(provider, 2);
        const JCResult<JCAudioVoice> a = director.play(by_name("a"));
        const JCResult<JCAudioVoice> b = director.play(by_name("b"));
        REQUIRE(a);
        REQUIRE(b);
        REQUIRE(director.voice_count() == 2);

        // Full: the third play reclaims the lowest-priority/oldest voice —
        // "a" (same priority and start tick as "b", lower voice id).
        REQUIRE(director.play(by_name("c")));
        REQUIRE(director.voice_count() == 2);
        REQUIRE(director.reclaimed_count() == 1);
        const JCAudioEvent *reclaim =
            find_event(director.event_log(), JCAudioEventKind::voice_reclaimed);
        REQUIRE(reclaim != nullptr);
        REQUIRE(reclaim->sound_name == "a");
        REQUIRE(reclaim->voice_id == a.value().voice_id);
        REQUIRE(director.voices()[0].sound_name == "b");
        REQUIRE(director.voices()[0].voice_id == b.value().voice_id);
        REQUIRE(director.voices()[1].sound_name == "c");
        // The reclaim event precedes the voice_started event of the new voice.
        REQUIRE(reclaim->sequence < director.event_log().back().sequence);
    }

    SECTION("priority beats age: the lowest-priority voice is reclaimed first") {
        JCAudioDirector director(provider, 2);
        REQUIRE(director.play(by_name("a", JCAudioBus::sfx, 0)));
        REQUIRE(director.play(by_name("b", JCAudioBus::sfx, 5)));
        REQUIRE(director.play(by_name("c", JCAudioBus::sfx, 0)));
        REQUIRE(director.voice_count() == 2);
        // "a" (priority 0, oldest) is the victim; the priority-5 "b" survives.
        REQUIRE(director.voices()[0].sound_name == "b");
        REQUIRE(director.voices()[1].sound_name == "c");
        const JCAudioEvent *reclaim =
            find_event(director.event_log(), JCAudioEventKind::voice_reclaimed);
        REQUIRE(reclaim != nullptr);
        REQUIRE(reclaim->sound_name == "a");
    }

    SECTION("looping voices are reclaimable too (the bound always holds)") {
        JCAudioDirector director(provider, 1);
        REQUIRE(director.play(by_name("loop_a")));
        REQUIRE(director.voice_count() == 1);
        REQUIRE(director.voices()[0].loops);
        REQUIRE(director.play(by_name("c")));
        REQUIRE(director.voice_count() == 1);
        REQUIRE(director.voices()[0].sound_name == "c");
        REQUIRE(director.reclaimed_count() == 1);
    }

    SECTION("events_emitted counts every event ever emitted") {
        JCAudioDirector director(provider, 32);
        const std::uint64_t before = director.events_emitted();
        REQUIRE(director.play(by_name("a")));
        REQUIRE(director.events_emitted() == before + 1); // voice_started only
    }
}

// --- completion feeds the mission clock ----------------------------------------------------

TEST_CASE("completion fires exactly at start + duration and feeds the mission clock",
          "[audio][director]") {
    SyntheticProvider provider;
    provider.add("radio_line", 240);
    provider.add("theme", 120);
    provider.add("footstep", 60, 1, std::nullopt, false);
    provider.add("ambience", 60, 1, std::nullopt, true); // looped: never completes

    SECTION("the completion event lands exactly at start + D, never before or after") {
        JCAudioDirector director(provider);
        JCResult<JCAudioVoice> voice = director.play(by_name("radio_line", JCAudioBus::dialogue));
        REQUIRE(voice);
        REQUIRE(voice.value().end_tick == 240);

        // One tick early: no completion.
        JCResult<std::vector<JCAudioEvent>> early = director.advance_to_tick(239);
        REQUIRE(early);
        REQUIRE(count_events(early.value(), JCAudioEventKind::voice_completed) == 0);
        REQUIRE(director.voice_count() == 1);

        // Exactly at start + D: the completion fires, stamped with end_tick.
        JCResult<std::vector<JCAudioEvent>> exact = director.advance_to_tick(240);
        REQUIRE(exact);
        const JCAudioEvent *completion =
            find_event(exact.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(completion->tick == 240);
        REQUIRE(completion->sound_name == "radio_line");
        REQUIRE(completion->bus == JCAudioBus::dialogue);
        REQUIRE(director.voice_count() == 0);
        REQUIRE(director.completed_count() == 1);

        // Re-running the same tick never re-emits (the voice is gone).
        JCResult<std::vector<JCAudioEvent>> again = director.advance_to_tick(240);
        REQUIRE(again);
        REQUIRE(count_events(again.value(), JCAudioEventKind::voice_completed) == 0);
    }

    SECTION("an overshooting advance still reports the exact end tick") {
        JCAudioDirector director(provider);
        REQUIRE(director.play(by_name("radio_line", JCAudioBus::dialogue)));
        JCResult<std::vector<JCAudioEvent>> overshoot = director.advance_to_tick(1000);
        REQUIRE(overshoot);
        const JCAudioEvent *completion =
            find_event(overshoot.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(completion->tick == 240); // exact, not the overshoot tick
    }

    SECTION("a dialogue completion is consumable mission input") {
        JCAudioDirector director(provider);
        REQUIRE(director.play(by_name("radio_line", JCAudioBus::dialogue)));
        JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(240);
        REQUIRE(advanced);
        const JCAudioEvent *completion =
            find_event(advanced.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(jc_audio_is_mission_input(completion->bus));

        // The completion converts to the MissionToken the VM consumes.
        const MissionToken token = jc_audio_completion_token(*completion);
        REQUIRE(token.text == "radio_line");
        REQUIRE(token.origin == "audio_director");
        REQUIRE(token.tick == 240);

        // Feed it through a synthetic mission: the dialog starts on its start
        // token, and the completion token (authored here as the dialog's
        // finish token — synthetic wiring) finishes it. The mission clock is
        // the same 120 Hz clock, so it advances with the director.
        const MissionDefinition definition =
            make_dialog_definition("radio_line", "radio_start", "radio_line");
        MissionRuntime runtime(definition);
        const std::vector<WorldCommand> started = runtime.process(make_token("radio_start"));
        REQUIRE(started.size() == 1);
        REQUIRE(started[0].kind == WorldCommandKind::play_audio);
        REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
        REQUIRE(runtime.advance(240).empty());
        REQUIRE(runtime.tick() == 240);

        REQUIRE(runtime.process(token).empty());
        REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::finished);
        REQUIRE(runtime.dialogs()[0].finished_tick == 240);
    }

    SECTION("a music completion is mission input too") {
        JCAudioDirector director(provider);
        REQUIRE(director.play(by_name("theme", JCAudioBus::music)));
        JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(120);
        REQUIRE(advanced);
        const JCAudioEvent *completion =
            find_event(advanced.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(completion->bus == JCAudioBus::music);
        REQUIRE(jc_audio_is_mission_input(completion->bus));
        REQUIRE(jc_audio_completion_token(*completion).text == "theme");
    }

    SECTION("looping voices never complete; stop retires them") {
        JCAudioDirector director(provider);
        REQUIRE(director.play(by_name("ambience")));
        REQUIRE(director.voices()[0].loops);
        REQUIRE(director.voices()[0].end_tick == 0); // start tick sentinel
        JCResult<std::vector<JCAudioEvent>> far = director.advance_to_tick(100000);
        REQUIRE(far);
        REQUIRE(count_events(far.value(), JCAudioEventKind::voice_completed) == 0);
        REQUIRE(director.voice_count() == 1);
        REQUIRE(director.completed_count() == 0);
    }

    SECTION("zero-duration sounds complete at their start tick") {
        provider.add("click", 0);
        JCAudioDirector director(provider);
        REQUIRE(director.play(by_name("click")));
        REQUIRE(director.voices()[0].duration_ticks == 0);
        JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(0);
        REQUIRE(advanced);
        const JCAudioEvent *completion =
            find_event(advanced.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(completion->tick == 0);
    }

    SECTION("the clock never runs backwards") {
        JCAudioDirector director(provider);
        REQUIRE(director.advance_to_tick(10));
        JCResult<std::vector<JCAudioEvent>> rewind = director.advance_to_tick(9);
        REQUIRE_FALSE(rewind);
        REQUIRE(rewind.error().code == JCErrorCode::invalid_argument);
        REQUIRE(director.tick() == 10);
    }
}

// --- radio cue chain -----------------------------------------------------------------------

TEST_CASE("radio cue chain: trigger -> A -> 120 ticks -> B", "[audio][director]") {
    // The step-6 verify chain (docs/decoding-reference.md section 8.2):
    // `50m (Trigger)` -> mission_sheldon_m01_39 -> 1.0 s timer ->
    // mission_sheldon_m01_38, with 1.0 s = 120 ticks at the fixed 120 Hz
    // clock. A's duration mirrors the reference line (92,991 frames at
    // 22,050 Hz -> 506 ticks); B is a synthetic 300-tick stand-in.
    SyntheticProvider provider;
    provider.add("mission_sheldon_m01_39", 506);
    provider.add("mission_sheldon_m01_38", 300);

    const auto make_reference_chain = []() {
        JCAudioCueChain chain;
        chain.name = "radio_m01_39_38";
        chain.trigger = "50m Trigger";
        chain.first = by_name("mission_sheldon_m01_39", JCAudioBus::dialogue);
        chain.wait_ticks = 120; // 1.0 s at kMissionTicksPerSecond = 120
        chain.second = by_name("mission_sheldon_m01_38", JCAudioBus::dialogue);
        return chain;
    };

    SECTION("registration validates name, trigger and keys") {
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(make_reference_chain()));
        REQUIRE_FALSE(director.register_cue_chain(make_reference_chain())); // duplicate name
        REQUIRE(director.cue_chains().size() == 1);

        JCAudioCueChain empty_name = make_reference_chain();
        empty_name.name.clear();
        REQUIRE_FALSE(director.register_cue_chain(empty_name));

        JCAudioCueChain empty_trigger = make_reference_chain();
        empty_trigger.name = "other";
        empty_trigger.trigger.clear();
        REQUIRE_FALSE(director.register_cue_chain(empty_trigger));

        JCAudioCueChain both_keys = make_reference_chain();
        both_keys.name = "both";
        both_keys.first.bank_slot = 240;
        both_keys.first.sample_index = 22;
        REQUIRE_FALSE(director.register_cue_chain(both_keys));
    }

    SECTION("the trigger plays A; B plays exactly 120 ticks later") {
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(make_reference_chain()));

        // An unknown trigger is total: no events, no state.
        REQUIRE(director.fire_cue_trigger("nope").empty());
        REQUIRE(director.tick() == 0);

        // Trigger fires: cue_started + A starts at tick 0.
        const std::vector<JCAudioEvent> fired = director.fire_cue_trigger("50m Trigger");
        REQUIRE(fired.size() == 2);
        REQUIRE(fired[0].kind == JCAudioEventKind::cue_started);
        REQUIRE(fired[0].chain_name == "radio_m01_39_38");
        REQUIRE(fired[1].kind == JCAudioEventKind::voice_started);
        REQUIRE(fired[1].sound_name == "mission_sheldon_m01_39");
        REQUIRE(fired[1].tick == 0);
        REQUIRE(director.voice_count() == 1);

        // 119 ticks in: B has not played.
        JCResult<std::vector<JCAudioEvent>> before = director.advance_to_tick(119);
        REQUIRE(before);
        REQUIRE(count_events(before.value(), JCAudioEventKind::cue_fired) == 0);
        REQUIRE(director.voice_count() == 1);

        // Exactly at 120: the timer fires; B starts at tick 120 (A overlaps —
        // the timer runs from the trigger, the documented chain semantics).
        JCResult<std::vector<JCAudioEvent>> due = director.advance_to_tick(120);
        REQUIRE(due);
        REQUIRE(count_events(due.value(), JCAudioEventKind::cue_fired) == 1);
        const JCAudioEvent *cue = find_event(due.value(), JCAudioEventKind::cue_fired);
        REQUIRE(cue->tick == 120);
        REQUIRE(cue->chain_name == "radio_m01_39_38");
        REQUIRE(director.voice_count() == 2);
        REQUIRE(director.voices()[1].sound_name == "mission_sheldon_m01_38");
        REQUIRE(director.voices()[1].start_tick == 120);
        REQUIRE(director.voices()[1].end_tick == 420);

        // A completes at its own exact end tick (506), after B started.
        JCResult<std::vector<JCAudioEvent>> end = director.advance_to_tick(506);
        REQUIRE(end);
        const JCAudioEvent *a_done = find_event(end.value(), JCAudioEventKind::voice_completed);
        REQUIRE(a_done != nullptr);
        REQUIRE(a_done->sound_name == "mission_sheldon_m01_39");
        REQUIRE(a_done->tick == 506);
    }

    SECTION("an overshooting advance still plays B at its exact deadline") {
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(make_reference_chain()));
        director.fire_cue_trigger("50m Trigger");
        JCResult<std::vector<JCAudioEvent>> overshoot = director.advance_to_tick(1000);
        REQUIRE(overshoot);
        const JCAudioEvent *cue = find_event(overshoot.value(), JCAudioEventKind::cue_fired);
        REQUIRE(cue != nullptr);
        REQUIRE(cue->tick == 120); // the deadline, not the overshoot tick
        REQUIRE(director.voices()[0].sound_name == "mission_sheldon_m01_38");
        REQUIRE(director.voices()[0].start_tick == 120);
    }

    SECTION("wait_ticks = 0 makes B due at the trigger tick") {
        JCAudioCueChain instant = make_reference_chain();
        instant.name = "instant";
        instant.wait_ticks = 0;
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(instant));
        director.fire_cue_trigger("50m Trigger");
        JCResult<std::vector<JCAudioEvent>> same = director.advance_to_tick(0);
        REQUIRE(same);
        REQUIRE(count_events(same.value(), JCAudioEventKind::cue_fired) == 1);
        REQUIRE(director.voices()[0].start_tick == 0);
    }

    SECTION("an unresolvable A aborts the chain with cue_error; B never plays") {
        JCAudioCueChain chain = make_reference_chain();
        chain.name = "broken_a";
        chain.first = by_name("missing_sound");
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(chain));
        const std::vector<JCAudioEvent> fired = director.fire_cue_trigger("50m Trigger");
        REQUIRE(fired.size() == 2);
        REQUIRE(fired[0].kind == JCAudioEventKind::cue_started);
        REQUIRE(fired[1].kind == JCAudioEventKind::cue_error);
        REQUIRE(director.voice_count() == 0);
        JCResult<std::vector<JCAudioEvent>> far = director.advance_to_tick(10000);
        REQUIRE(far);
        REQUIRE(count_events(far.value(), JCAudioEventKind::cue_fired) == 0);
        REQUIRE(count_events(far.value(), JCAudioEventKind::cue_error) == 0);
    }

    SECTION("an unresolvable B reports cue_error at the deadline") {
        JCAudioCueChain chain = make_reference_chain();
        chain.name = "broken_b";
        chain.second = by_name("missing_sound");
        JCAudioDirector director(provider);
        REQUIRE(director.register_cue_chain(chain));
        director.fire_cue_trigger("50m Trigger"); // A plays fine
        REQUIRE(director.voice_count() == 1);
        JCResult<std::vector<JCAudioEvent>> due = director.advance_to_tick(120);
        REQUIRE(due);
        REQUIRE(count_events(due.value(), JCAudioEventKind::cue_fired) == 0);
        const JCAudioEvent *error = find_event(due.value(), JCAudioEventKind::cue_error);
        REQUIRE(error != nullptr);
        REQUIRE(error->tick == 120);
        REQUIRE(error->chain_name == "broken_b");
    }

    SECTION("several chains may share one trigger (registration order)") {
        JCAudioCueChain second = make_reference_chain();
        second.name = "radio_second";
        second.wait_ticks = 60;
        JCAudioDirector director(provider, 8);
        REQUIRE(director.register_cue_chain(make_reference_chain()));
        REQUIRE(director.register_cue_chain(second));
        const std::vector<JCAudioEvent> fired = director.fire_cue_trigger("50m Trigger");
        REQUIRE(count_events(fired, JCAudioEventKind::cue_started) == 2);
        // Both chains played A (registration order): voices 0 and 1.
        REQUIRE(director.voice_count() == 2);
        JCResult<std::vector<JCAudioEvent>> due = director.advance_to_tick(60);
        REQUIRE(due);
        // The 60-tick chain fires first (deadline order); the 120-tick chain
        // fires on the next advance. B is voice 2 (after the two As).
        REQUIRE(count_events(due.value(), JCAudioEventKind::cue_fired) == 1);
        REQUIRE(director.voices()[2].sound_name == "mission_sheldon_m01_38");
        REQUIRE(director.voices()[2].start_tick == 60);
        JCResult<std::vector<JCAudioEvent>> later = director.advance_to_tick(120);
        REQUIRE(later);
        REQUIRE(count_events(later.value(), JCAudioEventKind::cue_fired) == 1);
        REQUIRE(director.voices()[3].start_tick == 120);
    }
}

// --- stopping ------------------------------------------------------------------------------

TEST_CASE("stop_voice and stop_bus retire voices with events", "[audio][director]") {
    SyntheticProvider provider;
    provider.add("door", 600);
    provider.add("theme", 600);
    provider.add("line", 600);
    JCAudioDirector director(provider);
    REQUIRE(director.play(by_name("door", JCAudioBus::sfx)));
    REQUIRE(director.play(by_name("theme", JCAudioBus::music)));
    REQUIRE(director.play(by_name("line", JCAudioBus::dialogue)));

    SECTION("stop_voice retires exactly one voice") {
        const std::uint64_t music_id = director.voices()[1].voice_id;
        const std::vector<JCAudioEvent> stopped = director.stop_voice(music_id);
        REQUIRE(stopped.size() == 1);
        REQUIRE(stopped[0].kind == JCAudioEventKind::voice_stopped);
        REQUIRE(stopped[0].sound_name == "theme");
        REQUIRE(director.voice_count() == 2);
        REQUIRE(director.stopped_count() == 1);
        // Stopping again is idempotent-total: empty, no error.
        REQUIRE(director.stop_voice(music_id).empty());
        // The stopped voice never completes later; the two survivors do.
        JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(1000);
        REQUIRE(advanced);
        REQUIRE(count_events(advanced.value(), JCAudioEventKind::voice_completed) == 2);
        for (const JCAudioEvent &event : advanced.value()) {
            if (event.kind == JCAudioEventKind::voice_completed) {
                REQUIRE(event.sound_name != "theme");
            }
        }
    }

    SECTION("stop_bus clears one bus only (music switch/stop)") {
        REQUIRE(director.play(by_name("theme", JCAudioBus::music))); // a second music voice
        REQUIRE(director.voice_count() == 4);
        const std::vector<JCAudioEvent> stopped = director.stop_bus(JCAudioBus::music);
        REQUIRE(stopped.size() == 2);
        for (const JCAudioEvent &event : stopped) {
            REQUIRE(event.bus == JCAudioBus::music);
        }
        // The sfx and dialogue voices survive the music stop.
        REQUIRE(director.voice_count() == 2);
        REQUIRE(director.voices()[0].sound_name == "door");
        REQUIRE(director.voices()[1].sound_name == "line");
        // The dialogue bus stops too; the master bus has no voice.
        REQUIRE_FALSE(director.stop_bus(JCAudioBus::dialogue).empty());
        REQUIRE(director.stop_bus(JCAudioBus::master).empty());
        REQUIRE(director.voice_count() == 1); // only the sfx "door" remains
        REQUIRE(director.voices()[0].sound_name == "door");
    }
}

// --- determinism ------------------------------------------------------------------------------

TEST_CASE("determinism: identical sequences -> identical voices, events and state_hash",
          "[audio][director]") {
    struct RunResult {
        std::vector<JCAudioVoice> voices;
        std::vector<JCAudioEvent> events;
        std::vector<JCAudioEvent> log;
        std::uint64_t hash = 0;
        std::uint64_t tick = 0;
    };

    // One scripted sequence: plays, a reclaim, a cue chain, stops and advances.
    auto run_script = [](std::size_t capacity) {
        SyntheticProvider provider;
        provider.add("alpha", 100);
        provider.add("beta", 200);
        provider.add("gamma", 300);
        JCAudioDirector director(provider, capacity);

        JCAudioCueChain chain;
        chain.name = "det_chain";
        chain.trigger = "det_trigger";
        chain.first = by_name("alpha", JCAudioBus::sfx, 2);
        chain.wait_ticks = 120;
        chain.second = by_name("gamma", JCAudioBus::dialogue, 1);
        REQUIRE(director.register_cue_chain(chain));

        RunResult result;
        auto collect = [&result](std::vector<JCAudioEvent> events) {
            for (JCAudioEvent &event : events) {
                result.events.push_back(event);
            }
        };
        auto advance = [&director, &collect](std::uint64_t target) {
            const JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(target);
            REQUIRE(advanced);
            collect(std::move(advanced.value()));
        };

        collect(director.fire_cue_trigger("det_trigger")); // cue_started + alpha
        REQUIRE(director.play(by_name("beta", JCAudioBus::music, 0)));
        REQUIRE(director.play(by_name("beta", JCAudioBus::music, 0))); // capacity 2 -> reclaim
        advance(100);                                                  // alpha completes
        collect(director.stop_bus(JCAudioBus::music));
        advance(120); // gamma fires
        advance(1000);

        result.voices = director.voices();
        result.log = director.event_log();
        result.hash = director.state_hash();
        result.tick = director.tick();
        return result;
    };

    const RunResult first = run_script(2);
    const RunResult second = run_script(2);

    REQUIRE(first.voices == second.voices);
    REQUIRE(first.events == second.events);
    REQUIRE(first.log == second.log);
    REQUIRE(first.tick == second.tick);
    REQUIRE(first.hash == second.hash);
    // The script really exercised the interesting paths (not vacuously equal).
    // The reclaim comes from a play() call, whose events land in the retained
    // log (play returns the voice row, not the events).
    REQUIRE(count_events(first.log, JCAudioEventKind::voice_reclaimed) == 1);
    REQUIRE(count_events(first.events, JCAudioEventKind::voice_completed) >= 1);
    REQUIRE(count_events(first.events, JCAudioEventKind::cue_fired) == 1);
    REQUIRE(first.hash != 0);

    SECTION("a different sequence diverges the hash") {
        SyntheticProvider provider;
        provider.add("alpha", 100);
        JCAudioDirector director_a(provider, 4);
        JCAudioDirector director_b(provider, 4);
        REQUIRE(director_a.play(by_name("alpha")));
        REQUIRE(director_b.play(by_name("alpha")));
        REQUIRE(director_a.advance_to_tick(50));
        REQUIRE(director_b.advance_to_tick(51));
        REQUIRE(director_a.state_hash() != director_b.state_hash());
    }
}

// --- bank-backed provider ------------------------------------------------------------------------

TEST_CASE("bank-backed provider resolves parsed CSW2/CTF2 fixtures", "[audio][director][bank]") {
    // Synthetic `.sab`/`.sob` bytes (docs/decoding-reference.md section 9
    // layouts): bank slot 240 with a mono and a stereo descriptor; a named
    // 3D sound object (10/50/1, the vehicle-doors case) and a plain looping
    // object referencing the same slot.
    const Bytes sab_bytes =
        make_sab({SabDescSpec{1, 22050, 22050}, SabDescSpec{2, 22050, 8820}}, 240);
    const Bytes sob_bytes = make_sob(
        {SobObjectSpec{1, 10.0f, 50.0f, 1.0f, 0, 240, 0}, SobObjectSpec{0, 0, 0, 0, 1, 240, 1}},
        {"mission_sheldon_m01_39", "plain"});

    JCResult<SabBank> sab = jc_parse_sab_bank(sab_bytes, "synthetic.sab");
    REQUIRE(sab);
    REQUIRE(sab.value().header.bank_slot == 240);
    REQUIRE(sab.value().descriptors.size() == 2);

    JCResult<SobFile> sob = jc_parse_sob_file(sob_bytes, "synthetic.sob");
    REQUIRE(sob);
    REQUIRE(sob.value().objects.size() == 2);

    const std::vector<SabBank> banks{sab.value()};
    const std::vector<SobFile> sobs{sob.value()};
    JCBankSoundProvider provider(banks, sobs);

    SECTION("slot resolution carries the bank descriptor metadata (decoded)") {
        JCResult<JCSoundDescriptor> sound = provider.resolve(240u, 0u);
        REQUIRE(sound);
        REQUIRE(sound.value().name == "sab:240:0"); // banks carry no names
        REQUIRE(sound.value().channels == 1);
        REQUIRE(sound.value().rate == 22050);
        REQUIRE(sound.value().frames == 11025); // 22050 bytes / (2 * 1)
        REQUIRE_FALSE(sound.value().loops);     // shipped loop points are zero
        REQUIRE_FALSE(sound.value().attenuation.has_value());
        REQUIRE(jc_provenance_is_decoded(sound.value().provenance));

        JCResult<JCSoundDescriptor> stereo = provider.resolve(240u, 1u);
        REQUIRE(stereo);
        REQUIRE(stereo.value().channels == 2);
        REQUIRE(stereo.value().frames == 2205); // 8820 bytes / (2 * 2)
    }

    SECTION("name resolution carries the sob name, loop flag and 3D block") {
        JCResult<JCSoundDescriptor> sound = provider.resolve("mission_sheldon_m01_39");
        REQUIRE(sound);
        REQUIRE(sound.value().name == "mission_sheldon_m01_39");
        REQUIRE(sound.value().frames == 11025);
        REQUIRE_FALSE(sound.value().loops);
        REQUIRE(sound.value().attenuation.has_value());
        REQUIRE(sound.value().attenuation->min_distance == 10.0f);
        REQUIRE(sound.value().attenuation->max_distance == 50.0f);
        REQUIRE(sound.value().attenuation->rolloff == 1.0f);
        REQUIRE(jc_provenance_is_decoded(sound.value().provenance));

        JCResult<JCSoundDescriptor> plain = provider.resolve("plain");
        REQUIRE(plain);
        REQUIRE(plain.value().loops);                         // loop_flag 1
        REQUIRE_FALSE(plain.value().attenuation.has_value()); // kind 0: no 3D block
        REQUIRE(plain.value().channels == 2);                 // slot 240 sample 1
    }

    SECTION("unknown names and slots are structured errors") {
        JCResult<JCSoundDescriptor> missing = provider.resolve("missing");
        REQUIRE_FALSE(missing);
        REQUIRE(missing.error().code == JCErrorCode::out_of_range);

        JCResult<JCSoundDescriptor> no_slot = provider.resolve(999u, 0u);
        REQUIRE_FALSE(no_slot);
        REQUIRE(no_slot.error().code == JCErrorCode::out_of_range);

        JCResult<JCSoundDescriptor> no_sample = provider.resolve(240u, 5u);
        REQUIRE_FALSE(no_sample);
        REQUIRE(no_sample.error().code == JCErrorCode::out_of_range);
    }

    SECTION("an ambiguous slot picks the first bank (documented policy)") {
        // Slot 240 duplicated (the shipped language-bank case): the adapter
        // picks the first match in input order until the language policy lands.
        const Bytes second_bank_bytes = make_sab({SabDescSpec{1, 8000, 800}}, 240);
        JCResult<SabBank> second_bank = jc_parse_sab_bank(second_bank_bytes, "second.sab");
        REQUIRE(second_bank);
        const std::vector<SabBank> duplicated{sab.value(), second_bank.value()};
        JCBankSoundProvider first_wins(duplicated, sobs);
        JCResult<JCSoundDescriptor> sound = first_wins.resolve(240u, 0u);
        REQUIRE(sound);
        REQUIRE(sound.value().rate == 22050); // first bank, not 8000

        // ... and a name whose slot only the second bank carries still
        // resolves against the first matching bank for that slot.
        const Bytes third_bank_bytes =
            make_sob({SobObjectSpec{0, 0, 0, 0, 0, 777, 0}}, {"only_second"});
        JCResult<SobFile> third_sob = jc_parse_sob_file(third_bank_bytes, "third.sob");
        REQUIRE(third_sob);
        const Bytes slot_777_bytes = make_sab({SabDescSpec{1, 8000, 800}}, 777);
        JCResult<SabBank> slot_777 = jc_parse_sab_bank(slot_777_bytes, "slot777.sab");
        REQUIRE(slot_777);
        const std::vector<SabBank> all_banks{sab.value(), slot_777.value()};
        const std::vector<SobFile> all_sobs{sob.value(), third_sob.value()};
        JCBankSoundProvider multi(all_banks, all_sobs);
        JCResult<JCSoundDescriptor> cross = multi.resolve("only_second");
        REQUIRE(cross);
        REQUIRE(cross.value().rate == 8000);
    }

    SECTION("end-to-end: the director plays a bank-resolved sound") {
        JCAudioDirector director(provider);
        JCResult<JCAudioVoice> voice =
            director.play(by_name("mission_sheldon_m01_39", JCAudioBus::dialogue));
        REQUIRE(voice);
        REQUIRE(voice.value().rate == 22050);
        REQUIRE(voice.value().frames == 11025);
        REQUIRE(voice.value().duration_ticks == 60); // llround(11025 * 120 / 22050)
        // The 3D block attenuation flows into the route for a world_3d voice.
        REQUIRE(voice.value().attenuation.max_distance == 50.0f);

        JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(60);
        REQUIRE(advanced);
        const JCAudioEvent *completion =
            find_event(advanced.value(), JCAudioEventKind::voice_completed);
        REQUIRE(completion != nullptr);
        REQUIRE(completion->tick == 60);
    }
}

// --- W10.1: PCM clips and the deterministic clip cache -------------------------------

TEST_CASE("PCM clip building carries bank bytes, format and loop", "[audio][director][clip]") {
    const Bytes sab_bytes =
        make_sab({SabDescSpec{1, 22050, 22050}, SabDescSpec{2, 22050, 8820}}, 240);
    const Bytes sob_bytes =
        make_sob({SobObjectSpec{0, 0, 0, 0, 0, 240, 0}}, {"mission_sheldon_m01_39"});
    JCResult<SabBank> sab = jc_parse_sab_bank(sab_bytes, "synthetic.sab");
    REQUIRE(sab);
    JCResult<SobFile> sob = jc_parse_sob_file(sob_bytes, "synthetic.sob");
    REQUIRE(sob);
    const std::vector<SabBank> banks{sab.value()};
    const std::vector<SobFile> sobs{sob.value()};
    JCBankSoundProvider provider(banks, sobs);

    SECTION("slot clip: S16LE bytes verbatim, format from the descriptor") {
        JCResult<JCAudioClip> clip = jc_build_audio_clip(provider, provider, by_slot(240, 0));
        REQUIRE(clip);
        REQUIRE(clip.value().name == "sab:240:0");
        REQUIRE(clip.value().channels == 1);
        REQUIRE(clip.value().rate == 22050);
        REQUIRE(clip.value().frames == 11025);
        REQUIRE_FALSE(clip.value().loops);
        REQUIRE(clip.value().data_bytes() == 22050);
        REQUIRE(jc_provenance_is_decoded(clip.value().provenance));

        JCResult<std::span<const std::uint8_t>> payload = provider.pcm(240, 0);
        REQUIRE(payload);
        REQUIRE(payload.value().size() == clip.value().pcm.size());
        REQUIRE(std::memcmp(payload.value().data(), clip.value().pcm.data(),
                            payload.value().size()) == 0);

        // Deterministic: same request, same bytes, same hash.
        JCResult<JCAudioClip> again = jc_build_audio_clip(provider, provider, by_slot(240, 0));
        REQUIRE(again);
        REQUIRE(again.value().pcm_hash() == clip.value().pcm_hash());
        // Different sample -> different bytes/hash.
        JCResult<JCAudioClip> stereo = jc_build_audio_clip(provider, provider, by_slot(240, 1));
        REQUIRE(stereo);
        REQUIRE(stereo.value().channels == 2);
        REQUIRE(stereo.value().frames == 2205);
        REQUIRE(stereo.value().pcm_hash() != clip.value().pcm_hash());
    }

    SECTION("name clip resolves through the sob item to the same bank sample") {
        JCAudioPlayRequest request = by_name("mission_sheldon_m01_39");
        JCResult<JCAudioClip> clip = jc_build_audio_clip(provider, provider, request);
        REQUIRE(clip);
        REQUIRE(clip.value().name == "mission_sheldon_m01_39");
        JCResult<JCAudioClip> slot_clip = jc_build_audio_clip(provider, provider, by_slot(240, 0));
        REQUIRE(slot_clip);
        REQUIRE(clip.value().pcm_hash() == slot_clip.value().pcm_hash());
        REQUIRE(clip.value().frames == slot_clip.value().frames);
    }

    SECTION("request.loop forces a looping clip; missing sources are structured errors") {
        JCAudioPlayRequest looped = by_slot(240, 0);
        looped.loop = true;
        JCResult<JCAudioClip> clip = jc_build_audio_clip(provider, provider, looped);
        REQUIRE(clip);
        REQUIRE(clip.value().loops);

        JCResult<JCAudioClip> missing = jc_build_audio_clip(provider, provider, by_slot(999, 0));
        REQUIRE_FALSE(missing);
        REQUIRE(missing.error().code == JCErrorCode::out_of_range);
        REQUIRE(missing.error().source == "CSW2");

        JCResult<JCAudioClip> no_key =
            jc_build_audio_clip(provider, provider, JCAudioPlayRequest{});
        REQUIRE_FALSE(no_key);
        REQUIRE(no_key.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("clip cache is deterministic: one entry per source, counted hits",
          "[audio][director][clip]") {
    const Bytes sab_bytes =
        make_sab({SabDescSpec{1, 22050, 22050}, SabDescSpec{1, 16000, 3200}}, 240);
    const Bytes sob_bytes = make_sob({SobObjectSpec{0, 0, 0, 0, 0, 240, 0}}, {"radio_line"});
    JCResult<SabBank> sab = jc_parse_sab_bank(sab_bytes, "synthetic.sab");
    REQUIRE(sab);
    JCResult<SobFile> sob = jc_parse_sob_file(sob_bytes, "synthetic.sob");
    REQUIRE(sob);
    const std::vector<SabBank> banks{sab.value()};
    const std::vector<SobFile> sobs{sob.value()};
    JCBankSoundProvider provider(banks, sobs);
    JCAudioClipCache cache;

    JCResult<const JCAudioClip *> first = cache.get(provider, provider, by_slot(240, 0));
    REQUIRE(first);
    REQUIRE(cache.size() == 1);
    REQUIRE(cache.misses() == 1);
    REQUIRE(cache.hits() == 0);

    // Same source again, by slot: cache hit, same pointer and bytes.
    JCResult<const JCAudioClip *> second = cache.get(provider, provider, by_slot(240, 0));
    REQUIRE(second);
    REQUIRE(second.value() == first.value());
    REQUIRE(cache.hits() == 1);
    REQUIRE(cache.size() == 1);

    // Same source through the sob name: the resolved key is the slot key.
    JCResult<const JCAudioClip *> by_name_clip =
        cache.get(provider, provider, by_name("radio_line"));
    REQUIRE(by_name_clip);
    REQUIRE(by_name_clip.value() == first.value());
    REQUIRE(cache.hits() == 2);

    // Different sample -> a second entry.
    JCResult<const JCAudioClip *> other = cache.get(provider, provider, by_slot(240, 1));
    REQUIRE(other);
    REQUIRE(other.value() != first.value());
    REQUIRE(cache.size() == 2);

    // Failure is never cached: the entry count stays, misses keep counting.
    JCResult<const JCAudioClip *> missing = cache.get(provider, provider, by_slot(999, 0));
    REQUIRE_FALSE(missing);
    REQUIRE(missing.error().code == JCErrorCode::out_of_range);
    REQUIRE(cache.size() == 2);
    REQUIRE(cache.misses() == 3);

    // Canonical addressing: the key is a pure function of the resolved sound.
    JCResult<JCSoundDescriptor> sound = provider.resolve(240, 0);
    REQUIRE(sound);
    const std::string key = JCAudioClipCache::key_for(sound.value());
    REQUIRE(key == "slot:240:0");
    REQUIRE(cache.find(key) == first.value());
    REQUIRE(cache.find("slot:240:9") == nullptr);

    // Ordered iteration is stable across identical sequences: a second cache
    // fed the same requests in the same order holds the identical entries.
    JCAudioClipCache replay;
    REQUIRE(replay.get(provider, provider, by_slot(240, 0)));
    REQUIRE(replay.get(provider, provider, by_slot(240, 1)));
    REQUIRE(replay.size() == cache.size());
    REQUIRE(replay.find("slot:240:0")->pcm_hash() == cache.find("slot:240:0")->pcm_hash());
}

TEST_CASE("voice rows carry the resolved bank reference", "[audio][director][clip]") {
    const Bytes sab_bytes = make_sab({SabDescSpec{1, 22050, 22050}}, 240);
    JCResult<SabBank> sab = jc_parse_sab_bank(sab_bytes, "synthetic.sab");
    REQUIRE(sab);
    const std::vector<SabBank> banks{sab.value()};
    const std::vector<SobFile> sobs{};
    JCBankSoundProvider provider(banks, sobs);
    JCAudioDirector director(provider);

    JCResult<JCAudioVoice> voice = director.play(by_slot(240, 0));
    REQUIRE(voice);
    REQUIRE(voice.value().bank_slot == 240);
    REQUIRE(voice.value().sample_index == 0);

    // A synthetic provider without bank references keeps the sentinel.
    SyntheticProvider synthetic;
    synthetic.add("beep", 10);
    JCAudioDirector synthetic_director(synthetic);
    JCResult<JCAudioVoice> synthetic_voice = synthetic_director.play(by_name("beep"));
    REQUIRE(synthetic_voice);
    REQUIRE(synthetic_voice.value().bank_slot == kJcNoBankSlot);
}

// --- W10.1 corpus gate (opt-in via JC_GAME_ROOT) -------------------------------------
// Reads only the 24-byte CSW2 header + descriptor table of each `.sab` until a
// bank carrying slot 240 sample 22 (the A1M1 Sheldon line, docs section 8.2:
// 92,991 frames) is found, then loads exactly that one bank and builds the
// clip. Read-only; commits nothing.

TEST_CASE("corpus: an A1M1 bank slot resolves to decodable PCM when JC_GAME_ROOT is set",
          "[audio][clip][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path sfx;
    for (const char *candidate : {"game/PC/Sfx", "PC/Sfx", "Sfx"}) {
        const std::filesystem::path probe = std::filesystem::path(root) / candidate;
        if (std::filesystem::is_directory(probe)) {
            sfx = probe;
            break;
        }
    }
    if (sfx.empty()) {
        INFO("skipped: no PC/Sfx directory under " << root);
        return;
    }
    std::vector<std::filesystem::path> sab_paths;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(
             sfx, std::filesystem::directory_options::skip_permission_denied)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::string extension = entry.path().extension().string();
        for (char &c : extension) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (extension == ".sab") {
            sab_paths.push_back(entry.path());
        }
    }
    std::sort(sab_paths.begin(), sab_paths.end());

    // Find the first bank carrying slot 240 sample 22 by reading only the
    // header and the one descriptor.
    std::filesystem::path matched;
    for (const std::filesystem::path &path : sab_paths) {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            continue;
        }
        std::uint8_t header[24] = {};
        file.read(reinterpret_cast<char *>(header), sizeof(header));
        if (file.gcount() != static_cast<std::streamsize>(sizeof(header)) ||
            std::memcmp(header, "CSW2", 4) != 0) {
            continue;
        }
        const auto read_u32 = [](const std::uint8_t *p) {
            return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                   (static_cast<std::uint32_t>(p[2]) << 16) |
                   (static_cast<std::uint32_t>(p[3]) << 24);
        };
        const std::uint32_t sample_count = read_u32(header + 8);
        const std::uint32_t bank_slot = read_u32(header + 20);
        if (bank_slot != 240 || sample_count <= 22) {
            continue;
        }
        file.seekg(24 + 28 * 22);
        std::uint8_t descriptor[28] = {};
        file.read(reinterpret_cast<char *>(descriptor), sizeof(descriptor));
        if (file.gcount() == static_cast<std::streamsize>(sizeof(descriptor))) {
            matched = path;
            break;
        }
    }
    if (matched.empty()) {
        INFO("skipped: no .sab under " << sfx << " carries slot 240 sample 22");
        return;
    }

    std::ifstream file(matched, std::ios::binary);
    REQUIRE(file);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                                          std::istreambuf_iterator<char>());
    JCResult<SabBank> sab = jc_parse_sab_bank(bytes, matched.string());
    REQUIRE(sab);
    const std::vector<SabBank> banks{sab.value()};
    const std::vector<SobFile> sobs{};
    JCBankSoundProvider provider(banks, sobs);

    JCResult<JCAudioClip> clip = jc_build_audio_clip(provider, provider, by_slot(240, 22));
    REQUIRE(clip);
    INFO("bank: " << matched << " rate: " << clip.value().rate << " frames: " << clip.value().frames
                  << " bytes: " << clip.value().data_bytes() << " hash: 0x" << std::hex
                  << clip.value().pcm_hash());
    // The decoded A1M1 reference line: 92,991 frames at 22,050 Hz.
    REQUIRE(clip.value().rate == 22050);
    REQUIRE(clip.value().frames == 92991);
    REQUIRE(clip.value().channels == 1);
    REQUIRE(clip.value().data_bytes() == 185982);
    // Deterministic across builds from the same bytes.
    JCResult<JCAudioClip> again = jc_build_audio_clip(provider, provider, by_slot(240, 22));
    REQUIRE(again);
    REQUIRE(again.value().pcm_hash() == clip.value().pcm_hash());
}
