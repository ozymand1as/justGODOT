// World-command realizer tests (docs/next-steps.md step 2, WORLD COMMAND
// CONSUMER -> REAL SIDE EFFECTS, the REMAINING sinks): the pure-C++ wiring
// seam from the consumer's on_audio / on_music / on_hud / on_teleport /
// on_checkpoint / on_movie / on_invulnerability / on_enable_actor sinks to
// the JCAudioDirector, the transient runtime flags and the request/queue
// records. Synthetic sound providers (injected descriptors by name and bank
// slot) and in-memory synthetic MissionDefinitions only — CI-safe without the
// original installation: no corpus, no Godot, no wall clock, no randomness,
// no original assets. The synthetic provider pattern follows
// tests/cpp/test_audio_director.cpp; test files stay self-contained by
// convention, so the fixture builders are duplicated here.
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see runtime/world_command_realizer.hpp), not original-engine
// parity.
#include "runtime/world_command_realizer.hpp"

#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- synthetic sound provider (test_audio_director.cpp pattern) ----------------

// Injects fake sounds by name and by bank slot with known durations, so the
// seam is testable without real `.sab`/`.sob` bytes. Storage is std::map
// (ordered): iteration is never hash-order dependent. Descriptor provenance
// is labelled native — a synthetic injection is a labeled replacement for
// absent content, never presented as decoded (plan section 1.3).
class SyntheticProvider final : public JCSoundProvider {
public:
    // Adds a sound at a bank slot with an exact duration in fixed-clock
    // ticks: at the synthetic 12,000 Hz rate, frames = ticks * 100 makes
    // jc_audio_duration_ticks(frames, rate) == ticks exactly. The descriptor
    // name is the sound's resolution identity (the completion token text).
    void add_slot(std::uint32_t bank_slot, std::uint32_t sample_index, std::string name,
                  std::uint64_t duration_ticks, bool loops = false) {
        JCSoundDescriptor sound;
        sound.name = std::move(name);
        sound.channels = 1;
        sound.rate = 12000;
        sound.frames = duration_ticks * 100;
        sound.loops = loops;
        sound.provenance = JCProvenance::native;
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
        // Name resolution is only exercised by the W10.4 name-mapping test:
        // named_ is empty unless add_name registered one, so every other test
        // still pins that no name-key request leaks in.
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

    // W10.4: a name-resolvable sound (no bank slot needed).
    void add_name(std::string name, std::uint64_t duration_ticks) {
        JCSoundDescriptor sound;
        sound.name = name;
        sound.channels = 1;
        sound.rate = 12000;
        sound.frames = duration_ticks * 100;
        sound.provenance = JCProvenance::native;
        named_.emplace(std::move(name), std::move(sound));
    }

private:
    std::map<std::pair<std::uint32_t, std::uint32_t>, JCSoundDescriptor> slots_;
    std::map<std::string, JCSoundDescriptor> named_;
};

// --- command / mapping builders ---------------------------------------------------

WorldCommand make_command(WorldCommandKind kind, std::string subject, std::uint64_t tick,
                          std::uint64_t sequence) {
    WorldCommand command;
    command.kind = kind;
    command.subject = std::move(subject);
    command.tick = tick;
    command.sequence = sequence;
    return command;
}

JCWorldCommandAudioMapping make_mapping(std::string sound, std::uint32_t bank_slot,
                                        std::uint32_t sample_index, JCAudioBus bus,
                                        int priority = 0) {
    JCWorldCommandAudioMapping mapping;
    mapping.sound = std::move(sound);
    mapping.bank_slot = bank_slot;
    mapping.sample_index = sample_index;
    mapping.bus = bus;
    mapping.priority = priority;
    return mapping;
}

// --- mission fixture builders (in-memory; no Raw Property bytes) ---------------------
// Same layouts as test_audio_director.cpp (self-contained by convention).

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
    definition.source = "synthetic_world_command_realizer.bl";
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

const JCAudioEvent *find_event(const std::vector<JCAudioEvent> &events, JCAudioEventKind kind) {
    for (const JCAudioEvent &event : events) {
        if (event.kind == kind) {
            return &event;
        }
    }
    return nullptr;
}

} // namespace

// --- audio sink ---------------------------------------------------------------------

TEST_CASE("play_audio maps to an AudioDirector voice on the mapped bus and bank slot",
          "[world_command_realizer][audio]") {
    SyntheticProvider provider;
    provider.add_slot(266, 0, "radio_line", 240);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(realizer.register_audio_mapping(
        make_mapping("radio_line", 266, 0, JCAudioBus::dialogue, 5)));

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "radio_line", 10, 1));

    // The consumer recorded the effect (its own list stays authoritative).
    REQUIRE(consumer.counts().audio == 1);
    REQUIRE(consumer.audio()[0].subject == "radio_line");

    // The seam realized it: one played entry with the bank-slot request.
    REQUIRE(realizer.report().audio.size() == 1);
    const JCWorldCommandAudioEntry &entry = realizer.report().audio[0];
    REQUIRE(entry.status == JCWorldCommandAudioStatus::played);
    REQUIRE(entry.effect.subject == "radio_line");
    REQUIRE(entry.effect.tick == 10);
    REQUIRE(entry.effect.sequence == 1);
    REQUIRE(entry.request.has_value());
    // Resolution key B only: bank slot + sample index, never a name/filename.
    REQUIRE(entry.request->name.empty());
    REQUIRE(entry.request->bank_slot == 266u);
    REQUIRE(entry.request->sample_index == 0u);
    REQUIRE(entry.request->bus == JCAudioBus::dialogue);
    REQUIRE(entry.request->priority == 5);

    // The director allocated the voice on the right bus with the mapped
    // priority and the resolved descriptor identity.
    REQUIRE(director.voice_count() == 1);
    REQUIRE(director.voices()[0].bus == JCAudioBus::dialogue);
    REQUIRE(director.voices()[0].priority == 5);
    REQUIRE(director.voices()[0].sound_name == "radio_line");
    REQUIRE(director.voices()[0].duration_ticks == 240);
    REQUIRE(entry.voice_id == director.voices()[0].voice_id);
    REQUIRE(entry.error.has_value() == false);

    // The call log carries one audio invocation with the command identity.
    REQUIRE(realizer.report().calls.size() == 1);
    REQUIRE(realizer.report().calls[0].sink == JCWorldCommandSinkId::audio);
    REQUIRE(realizer.report().calls[0].effect_sequence == 1);
    REQUIRE(realizer.report().calls[0].tick == 10);
}

TEST_CASE("an unmapped play_audio subject is a labelled unmapped entry; the director is untouched",
          "[world_command_realizer][audio]") {
    SyntheticProvider provider;
    provider.add_slot(266, 0, "radio_line", 240);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    // No mapping registered.

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "ghost_line", 5, 1));

    REQUIRE(realizer.report().audio.size() == 1);
    const JCWorldCommandAudioEntry &entry = realizer.report().audio[0];
    REQUIRE(entry.status == JCWorldCommandAudioStatus::unmapped);
    REQUIRE(entry.effect.subject == "ghost_line");
    REQUIRE(entry.request.has_value() == false);
    REQUIRE(entry.voice_id.has_value() == false);
    REQUIRE(entry.error.has_value() == false);
    // Resolution is by bank slot, never by a guessed name: no voice, no
    // name-resolution attempt (the synthetic provider misses every name).
    REQUIRE(director.voice_count() == 0);
    REQUIRE(director.play_count() == 0);
    // The effect is retained (consumer list + call log): nothing is dropped.
    REQUIRE(consumer.counts().audio == 1);
    REQUIRE(realizer.report().calls.size() == 1);
}

TEST_CASE("a name-resolved mapping (W10.4) plays by .sob name without a bank slot",
          "[world_command_realizer][audio][name]") {
    SyntheticProvider provider;
    provider.add_name("mission_sheldon_m01_39", 240);
    provider.add_name("MUSIC_ACTION_HIGH_01", 480);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    JCWorldCommandAudioMapping line;
    line.sound = "mission_sheldon_m01_39";
    line.resolve_by_name = true; // key A: no bank slot authored
    line.bus = JCAudioBus::dialogue;
    REQUIRE(realizer.register_audio_mapping(line));
    JCWorldCommandAudioMapping music;
    music.sound = "MUSIC_ACTION_HIGH_01";
    music.resolve_by_name = true;
    music.bus = JCAudioBus::sfx; // start_music forces the Music bus anyway
    REQUIRE(realizer.register_audio_mapping(music));

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "mission_sheldon_m01_39", 10, 1));
    REQUIRE(realizer.report().audio.size() == 1);
    const JCWorldCommandAudioEntry &entry = realizer.report().audio[0];
    REQUIRE(entry.status == JCWorldCommandAudioStatus::played);
    REQUIRE(entry.request.has_value());
    REQUIRE(entry.request->name == "mission_sheldon_m01_39");
    REQUIRE(entry.request->bank_slot == kJcNoBankSlot);
    REQUIRE(entry.request->bus == JCAudioBus::dialogue);
    REQUIRE(director.voice_count() == 1);
    REQUIRE(director.voices()[0].sound_name == "mission_sheldon_m01_39");
    REQUIRE(director.voices()[0].duration_ticks == 240);

    consumer.consume(make_command(WorldCommandKind::start_music, "MUSIC_ACTION_HIGH_01", 20, 2));
    REQUIRE(realizer.report().music.size() == 1);
    const JCWorldCommandMusicEntry &started = realizer.report().music[0];
    REQUIRE(started.status == JCWorldCommandMusicStatus::started);
    REQUIRE(started.request.has_value());
    REQUIRE(started.request->name == "MUSIC_ACTION_HIGH_01");
    REQUIRE(started.request->bank_slot == kJcNoBankSlot);
    REQUIRE(started.request->bus == JCAudioBus::music);
    REQUIRE(director.voice_count() == 2);
}

TEST_CASE("a mapping whose slot the provider cannot resolve is a propagated error",
          "[world_command_realizer][audio]") {
    SyntheticProvider provider;
    provider.add_slot(266, 0, "radio_line", 240);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(realizer.register_audio_mapping(make_mapping("bad_line", 999, 0, JCAudioBus::sfx)));

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "bad_line", 7, 2));

    REQUIRE(realizer.report().audio.size() == 1);
    const JCWorldCommandAudioEntry &entry = realizer.report().audio[0];
    REQUIRE(entry.status == JCWorldCommandAudioStatus::error);
    // The routed request is still recorded (a mapping existed).
    REQUIRE(entry.request.has_value());
    REQUIRE(entry.request->bank_slot == 999u);
    // The provider's structured failure is carried unchanged.
    REQUIRE(entry.error.has_value());
    REQUIRE(entry.error->code == JCErrorCode::out_of_range);
    REQUIRE(entry.error->source == "synthetic");
    REQUIRE(director.voice_count() == 0);
}

TEST_CASE("register_audio_mapping and register_teleport_point validate inputs",
          "[world_command_realizer][config]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    // Empty sound name.
    JCWorldCommandAudioMapping empty_sound;
    empty_sound.bank_slot = 266;
    JCResult<std::size_t> rejected = realizer.register_audio_mapping(empty_sound);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);

    // Missing bank slot: resolution is by bank slot, never filename.
    JCWorldCommandAudioMapping no_slot = make_mapping("x", 0, 0, JCAudioBus::sfx);
    no_slot.bank_slot = kJcNoBankSlot;
    rejected = realizer.register_audio_mapping(no_slot);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);

    // Valid registration returns the stored index; a duplicate sound is
    // rejected (the table is unique, so lookup is a total first-match scan).
    REQUIRE(realizer.register_audio_mapping(make_mapping("x", 266, 0, JCAudioBus::sfx)).value() ==
            0u);
    rejected = realizer.register_audio_mapping(make_mapping("x", 267, 0, JCAudioBus::sfx));
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(realizer.audio_mappings().size() == 1);

    // Teleport points: empty subject and duplicate subject rejected.
    JCWorldCommandTeleportPoint empty_subject;
    rejected = realizer.register_teleport_point(empty_subject);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    JCWorldCommandTeleportPoint point;
    point.subject = "exit_gate";
    REQUIRE(realizer.register_teleport_point(point).value() == 0u);
    rejected = realizer.register_teleport_point(point);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(realizer.teleport_points().size() == 1);
}

// --- music sink ----------------------------------------------------------------------

TEST_CASE("start/stop_music control the Music bus with the 8.2 named-asset stop rule",
          "[world_command_realizer][music]") {
    SyntheticProvider provider;
    provider.add_slot(300, 0, "theme", 1200);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(realizer.register_audio_mapping(make_mapping("theme", 300, 0, JCAudioBus::music, 3)));

    JCWorldCommandConsumer consumer(realizer.sinks());

    // start_music: mapped, played on the Music bus (the family rule forces
    // the bus regardless of the mapping's bus field), priority carried.
    // (Copied, not referenced: later consumes append to the report vector.)
    consumer.consume(make_command(WorldCommandKind::start_music, "theme", 20, 1));
    REQUIRE(realizer.report().music.size() == 1);
    const JCWorldCommandMusicEntry start = realizer.report().music[0];
    REQUIRE(start.status == JCWorldCommandMusicStatus::started);
    REQUIRE(start.effect.action == JCMusicAction::start);
    REQUIRE(start.request.has_value());
    REQUIRE(start.request->bus == JCAudioBus::music);
    REQUIRE(start.request->bank_slot == 300u);
    REQUIRE(start.request->priority == 3);
    REQUIRE(director.voice_count() == 1);
    REQUIRE(director.voices()[0].bus == JCAudioBus::music);
    REQUIRE(start.voice_id == director.voices()[0].voice_id);

    // stop_music naming a DIFFERENT asset: skipped — the 8.2 rule clears only
    // the asset the command names; the active track keeps playing.
    consumer.consume(make_command(WorldCommandKind::stop_music, "other_theme", 30, 2));
    REQUIRE(realizer.report().music.size() == 2);
    REQUIRE(realizer.report().music[1].status == JCWorldCommandMusicStatus::skipped);
    REQUIRE(director.voice_count() == 1);

    // stop_music naming the active asset: the tracked voice is stopped.
    consumer.consume(make_command(WorldCommandKind::stop_music, "theme", 40, 3));
    REQUIRE(realizer.report().music.size() == 3);
    REQUIRE(realizer.report().music[2].status == JCWorldCommandMusicStatus::stopped);
    REQUIRE(realizer.report().music[2].voice_id == start.voice_id);
    REQUIRE(director.voice_count() == 0);

    // stop_music again: skipped (no active tracked music).
    consumer.consume(make_command(WorldCommandKind::stop_music, "theme", 50, 4));
    REQUIRE(realizer.report().music.size() == 4);
    REQUIRE(realizer.report().music[3].status == JCWorldCommandMusicStatus::skipped);

    // start_music without a mapping: unmapped, director untouched.
    consumer.consume(make_command(WorldCommandKind::start_music, "ghost_theme", 60, 5));
    REQUIRE(realizer.report().music.size() == 5);
    REQUIRE(realizer.report().music[4].status == JCWorldCommandMusicStatus::unmapped);
    REQUIRE(director.voice_count() == 0);
}

TEST_CASE("a music start replaces the tracked music voice (never layers two tracks)",
          "[world_command_realizer][music]") {
    SyntheticProvider provider;
    provider.add_slot(300, 0, "track_a", 1200);
    provider.add_slot(301, 0, "track_b", 1200);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(realizer.register_audio_mapping(make_mapping("track_a", 300, 0, JCAudioBus::music)));
    REQUIRE(realizer.register_audio_mapping(make_mapping("track_b", 301, 0, JCAudioBus::music)));

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::start_music, "track_a", 10, 1));
    const std::optional<std::uint64_t> first_voice = realizer.report().music[0].voice_id;
    REQUIRE(first_voice.has_value());
    REQUIRE(director.voice_count() == 1);

    // Starting a new track stops the still-active tracked one first: the
    // mission VM's music start replaces the current track (mission_runtime
    // apply_music), so the director must not layer two music voices.
    consumer.consume(make_command(WorldCommandKind::start_music, "track_b", 20, 2));
    REQUIRE(realizer.report().music.size() == 2);
    REQUIRE(realizer.report().music[1].status == JCWorldCommandMusicStatus::started);
    REQUIRE(director.voice_count() == 1);
    REQUIRE(director.voices()[0].sound_name == "track_b");
    REQUIRE(director.voices()[0].voice_id != *first_voice);
    REQUIRE(director.stopped_count() == 1); // the replaced voice was stopped

    // The replacement stopped cleanly; stopping the new track works.
    consumer.consume(make_command(WorldCommandKind::stop_music, "track_b", 30, 3));
    REQUIRE(realizer.report().music[2].status == JCWorldCommandMusicStatus::stopped);
    REQUIRE(director.voice_count() == 0);
}

// --- completion tokens as mission input ------------------------------------------------

TEST_CASE("audio completions convert to consumable mission-input tokens; SFX is filtered",
          "[world_command_realizer][completion]") {
    SyntheticProvider provider;
    provider.add_slot(266, 0, "radio_line", 240); // dialogue, 240 ticks
    provider.add_slot(267, 0, "footstep", 60);    // sfx, 60 ticks
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(
        realizer.register_audio_mapping(make_mapping("radio_line", 266, 0, JCAudioBus::dialogue))
            .has_value());
    REQUIRE(realizer.register_audio_mapping(make_mapping("footstep", 267, 0, JCAudioBus::sfx))
                .has_value());

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "radio_line", 0, 1));
    consumer.consume(make_command(WorldCommandKind::play_audio, "footstep", 0, 2));
    REQUIRE(director.voice_count() == 2);

    // Advance to the dialogue completion; the SFX completes too (decorative).
    JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(240);
    REQUIRE(advanced.has_value());
    std::size_t completions = 0;
    const JCAudioEvent *dialogue_completion = nullptr;
    for (const JCAudioEvent &event : advanced.value()) {
        if (event.kind == JCAudioEventKind::voice_completed) {
            ++completions;
            if (event.bus == JCAudioBus::dialogue) {
                dialogue_completion = &event;
            }
        }
    }
    REQUIRE(completions == 2); // both voices completed; only one is mission input
    REQUIRE(dialogue_completion != nullptr);
    REQUIRE(dialogue_completion->tick == 240);
    // voice_started is a play-time event: it lives in the retained log, not
    // in the advance's return (which carries only the reap events).
    REQUIRE(find_event(director.event_log(), JCAudioEventKind::voice_started) != nullptr);

    // The seam converts ONLY mission-input completions (dialogue/music) into
    // the MissionTokens MissionRuntime consumes; the SFX completion is
    // filtered out (jc_audio_is_mission_input).
    const std::vector<MissionToken> tokens = realizer.audio_mission_input_tokens(advanced.value());
    REQUIRE(tokens.size() == 1);
    REQUIRE(tokens[0].text == "radio_line");
    REQUIRE(tokens[0].origin == "audio_director");
    REQUIRE(tokens[0].tick == 240);
    REQUIRE(tokens[0] == jc_audio_completion_token(*dialogue_completion));

    // End-to-end feed: the token is consumable mission input — a synthetic
    // dialog authored to finish on the sound name consumes it (the same
    // wiring test_audio_director.cpp pins for the director itself).
    const MissionDefinition definition =
        make_dialog_definition("radio_line", "radio_start", "radio_line");
    MissionRuntime runtime(definition);
    const std::vector<WorldCommand> started = runtime.process(make_token("radio_start"));
    REQUIRE(started.size() == 1);
    REQUIRE(started[0].kind == WorldCommandKind::play_audio);
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.advance(240).empty());
    REQUIRE(runtime.process(tokens[0]).empty());
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::finished);
    REQUIRE(runtime.dialogs()[0].finished_tick == 240);
}

TEST_CASE("a music completion is mission input too", "[world_command_realizer][completion]") {
    SyntheticProvider provider;
    provider.add_slot(300, 0, "theme", 120);
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE(realizer.register_audio_mapping(make_mapping("theme", 300, 0, JCAudioBus::music)));

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::start_music, "theme", 0, 1));
    JCResult<std::vector<JCAudioEvent>> advanced = director.advance_to_tick(120);
    REQUIRE(advanced.has_value());
    const std::vector<MissionToken> tokens = realizer.audio_mission_input_tokens(advanced.value());
    REQUIRE(tokens.size() == 1);
    REQUIRE(tokens[0].text == "theme");
    REQUIRE(jc_audio_is_mission_input(JCAudioBus::music));
}

// --- HUD + status transient flags ------------------------------------------------------

TEST_CASE("show_hud and the status flags toggle transient runtime state with restore semantics",
          "[world_command_realizer][flags]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    // Defaults: the documented restore state (visible / vulnerable / sighted).
    REQUIRE(realizer.flags().hud_visible);
    REQUIRE(realizer.flags().rico_vulnerable);
    REQUIRE(realizer.flags().ai_sighted);

    JCWorldCommandConsumer consumer(realizer.sinks());

    // hide has no command kind yet: the direct toggle is the stand-in, and
    // show_hud asserts the HUD visible again.
    realizer.set_hud_visible(false);
    REQUIRE_FALSE(realizer.flags().hud_visible);
    consumer.consume(make_command(WorldCommandKind::show_hud, "mission_brief", 40, 4));
    REQUIRE(realizer.flags().hud_visible);
    REQUIRE(realizer.report().hud.size() == 1);
    REQUIRE(realizer.report().hud[0].effect.subject == "mission_brief"); // message id retained
    REQUIRE(realizer.report().hud[0].hud_visible_after);
    REQUIRE(realizer.hud_subject() == "mission_brief"); // W5.6 HUD label source

    // W5.3: the payload's enabled flag asserts the state; a hide command
    // (hide_hud producer) clears visibility.
    WorldCommand hide = make_command(WorldCommandKind::show_hud, "", 45, 44);
    hide.enabled = false;
    consumer.consume(hide);
    REQUIRE_FALSE(realizer.flags().hud_visible);
    REQUIRE_FALSE(realizer.report().hud[1].hud_visible_after);
    REQUIRE(realizer.hud_subject().empty());

    // set_invulnerability: invulnerable_rico — the player becomes
    // invulnerable (vulnerable flag clears); the AI flag is untouched.
    consumer.consume(make_command(WorldCommandKind::set_invulnerability, "", 50, 5));
    REQUIRE_FALSE(realizer.flags().rico_vulnerable);
    REQUIRE(realizer.flags().ai_sighted);
    REQUIRE(realizer.report().status.size() == 1);
    REQUIRE(realizer.report().status[0].effect.effect == JCStatusEffectKind::invulnerability);
    REQUIRE_FALSE(realizer.report().status[0].rico_vulnerable_after);
    REQUIRE(realizer.report().status[0].ai_sighted_after);

    // set_blindness: ai_blind_all — every AI loses sight; the player flag is
    // untouched.
    consumer.consume(make_command(WorldCommandKind::set_blindness, "", 60, 6));
    REQUIRE_FALSE(realizer.flags().ai_sighted);
    REQUIRE_FALSE(realizer.flags().rico_vulnerable);
    REQUIRE(realizer.report().status.size() == 2);
    REQUIRE(realizer.report().status[1].effect.effect == JCStatusEffectKind::blindness);
    REQUIRE(realizer.report().status[1].ai_sighted_after == false);

    // Transient semantics: restore returns every flag to the documented
    // default (visible / vulnerable / sighted). The flags are NOT part of the
    // consumer state (the consumer never sees them) and NOT part of the
    // report hash (current state, not report content) — but they ARE part of
    // the realizer's canonical state_hash().
    const std::uint64_t report_hash = realizer.report().state_hash();
    const std::uint64_t realizer_hash = realizer.state_hash();
    realizer.restore_transient_flags();
    REQUIRE(realizer.flags().hud_visible);
    REQUIRE(realizer.flags().rico_vulnerable);
    REQUIRE(realizer.flags().ai_sighted);
    REQUIRE(realizer.report().state_hash() == report_hash); // report unchanged
    REQUIRE(realizer.state_hash() != realizer_hash);        // flags changed
    REQUIRE(consumer.counts().consumed == 4);               // consumer untouched
}

// --- teleport / checkpoint / movie / enable_actor records -------------------------------

TEST_CASE("teleport records the request and the resolved position; the latest wins",
          "[world_command_realizer][teleport]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    REQUIRE_FALSE(realizer.latest_teleport_destination().has_value());

    JCWorldCommandTeleportPoint point;
    point.subject = "exit_gate";
    point.x = 12.5f;
    point.y = -0.5f;
    point.z = 30.25f;
    REQUIRE(realizer.register_teleport_point(point).has_value());

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::teleport, "exit_gate", 55, 7));
    REQUIRE(realizer.report().teleport.size() == 1);
    const JCWorldCommandTeleportEntry &entry = realizer.report().teleport[0];
    REQUIRE(entry.effect.subject == "exit_gate");
    REQUIRE(entry.effect.tick == 55);
    REQUIRE(entry.effect.sequence == 7);
    REQUIRE(entry.point.has_value());
    REQUIRE(entry.point->x == 12.5f);
    REQUIRE(entry.point->y == -0.5f);
    REQUIRE(entry.point->z == 30.25f);

    // The game-loop application surface: the latest resolved destination.
    const std::optional<JCWorldCommandTeleportPoint> destination =
        realizer.latest_teleport_destination();
    REQUIRE(destination.has_value());
    REQUIRE(destination->subject == "exit_gate");

    // An unregistered subject is still recorded (never dropped) — without a
    // fabricated position — and supersedes the earlier destination.
    consumer.consume(make_command(WorldCommandKind::teleport, "unknown_gate", 65, 8));
    REQUIRE(realizer.report().teleport.size() == 2);
    REQUIRE(realizer.report().teleport[1].effect.subject == "unknown_gate");
    REQUIRE_FALSE(realizer.report().teleport[1].point.has_value());
    REQUIRE_FALSE(realizer.latest_teleport_destination().has_value());

    // W5.3: a command carrying its own decoded position (the CTeleport
    // producer) resolves without any registered point.
    WorldCommand carried = make_command(WorldCommandKind::teleport, "tp_roadblock", 75, 9);
    carried.has_position = true;
    carried.position_x = -3.0f;
    carried.position_y = 8.5f;
    carried.position_z = 11.25f;
    consumer.consume(carried);
    REQUIRE(realizer.report().teleport.size() == 3);
    REQUIRE(realizer.report().teleport[2].point.has_value());
    REQUIRE(realizer.report().teleport[2].point->subject == "tp_roadblock");
    REQUIRE(realizer.report().teleport[2].point->x == -3.0f);
    REQUIRE(realizer.report().teleport[2].point->y == 8.5f);
    REQUIRE(realizer.report().teleport[2].point->z == 11.25f);
    REQUIRE(realizer.latest_teleport_destination().has_value());
}

TEST_CASE("teleport target is injected configuration: player by default, vehicle by spawn index",
          "[world_command_realizer][teleport][vehicle]") {
    CHECK(std::string_view(jc_world_command_teleport_target_name(
              JCWorldCommandTeleportTarget::player)) == "player");
    CHECK(std::string_view(jc_world_command_teleport_target_name(
              JCWorldCommandTeleportTarget::vehicle)) == "vehicle");
    CHECK(std::string_view(jc_world_command_teleport_target_name(
              static_cast<JCWorldCommandTeleportTarget>(99))) == "unknown");

    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    // A player point must not name a spawn index; a vehicle point must.
    JCWorldCommandTeleportPoint player_point;
    player_point.subject = "exit_gate";
    player_point.spawn_index = 7;
    REQUIRE_FALSE(realizer.register_teleport_point(player_point).has_value());

    JCWorldCommandTeleportPoint vehicle_point;
    vehicle_point.subject = "jeep_teleport";
    vehicle_point.target = JCWorldCommandTeleportTarget::vehicle;
    REQUIRE_FALSE(realizer.register_teleport_point(vehicle_point).has_value());
    vehicle_point.spawn_index = 42;
    REQUIRE(realizer.register_teleport_point(vehicle_point).has_value());

    JCWorldCommandConsumer consumer(realizer.sinks());
    // The decoded position comes from the command; the target and the spawn
    // index come from the registered point (the payload carries no target).
    WorldCommand carried = make_command(WorldCommandKind::teleport, "jeep_teleport", 10, 1);
    carried.has_position = true;
    carried.position_x = 1.0f;
    carried.position_y = 2.0f;
    carried.position_z = 3.0f;
    consumer.consume(carried);
    REQUIRE(realizer.report().teleport.size() == 1);
    const JCWorldCommandTeleportEntry &entry = realizer.report().teleport[0];
    REQUIRE(entry.point.has_value());
    CHECK(entry.point->x == 1.0f); // command position wins
    CHECK(entry.point->y == 2.0f);
    CHECK(entry.point->z == 3.0f);
    CHECK(entry.point->target == JCWorldCommandTeleportTarget::vehicle);
    CHECK(entry.point->spawn_index == 42);

    // An unregistered subject carrying a position stays a player teleport.
    WorldCommand plain = make_command(WorldCommandKind::teleport, "tp_start", 20, 2);
    plain.has_position = true;
    plain.position_x = 9.0f;
    consumer.consume(plain);
    REQUIRE(realizer.report().teleport.size() == 2);
    REQUIRE(realizer.report().teleport[1].point.has_value());
    CHECK(realizer.report().teleport[1].point->target == JCWorldCommandTeleportTarget::player);
    CHECK(realizer.report().teleport[1].point->spawn_index == kInvalidSpawnIndex);
}

TEST_CASE("checkpoint requests are recorded with their tick, in order",
          "[world_command_realizer][checkpoint]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::capture_checkpoint, "", 100, 1));
    consumer.consume(make_command(WorldCommandKind::capture_checkpoint, "", 250, 2));

    // Request records only — the save/restore service is step 11, not here.
    REQUIRE(realizer.report().checkpoints.size() == 2);
    REQUIRE(realizer.report().checkpoints[0].tick == 100);
    REQUIRE(realizer.report().checkpoints[0].sequence == 1);
    REQUIRE(realizer.report().checkpoints[1].tick == 250);
    REQUIRE(realizer.report().checkpoints[1].sequence == 2);
    REQUIRE(realizer.report().calls.size() == 2);
    REQUIRE(realizer.report().calls[0].sink == JCWorldCommandSinkId::checkpoint);
    REQUIRE(realizer.report().calls[1].sink == JCWorldCommandSinkId::checkpoint);
}

TEST_CASE("movie queue records are appended in order; enable_actor requests are retained",
          "[world_command_realizer][movie]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::queue_movie, "intro", 5, 1));
    consumer.consume(make_command(WorldCommandKind::queue_movie, "outro", 500, 2));
    consumer.consume(make_command(WorldCommandKind::enable_actor, "guard_01", 9, 3));

    // Movie queue records (tick + movie id) — FMV playback is step 10.
    REQUIRE(realizer.report().movies.size() == 2);
    REQUIRE(realizer.report().movies[0].subject == "intro");
    REQUIRE(realizer.report().movies[0].tick == 5);
    REQUIRE(realizer.report().movies[1].subject == "outro");
    REQUIRE(realizer.report().movies[1].tick == 500);

    // W5.6 FMV seam state: the last play request names the movie and asks
    // for playback; a stop clears the flag but keeps the label.
    REQUIRE(realizer.movie_state().play_requested);
    REQUIRE(realizer.movie_state().subject == "outro");
    REQUIRE(realizer.movie_state().queued == 2);
    WorldCommand stop = make_command(WorldCommandKind::queue_movie, "outro_stop", 600, 4);
    stop.enabled = false;
    consumer.consume(stop);
    REQUIRE_FALSE(realizer.movie_state().play_requested);
    REQUIRE(realizer.movie_state().subject == "outro");
    REQUIRE(realizer.movie_state().stopped == 1);

    // enable_actor: retained/forwarded as a request record; the consumer's
    // own list keeps the effect too (nothing dropped, nothing realized early).
    REQUIRE(realizer.report().enable_actor.size() == 1);
    REQUIRE(realizer.report().enable_actor[0].subject == "guard_01");
    REQUIRE(realizer.report().enable_actor[0].tick == 9);
    REQUIRE(consumer.counts().enable_actor == 1);
    REQUIRE(consumer.enable_actor()[0].subject == "guard_01");
}

// --- sink invocation order + unhandled retention ------------------------------------------

TEST_CASE("sink invocation order matches the command order across all families",
          "[world_command_realizer][order]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(make_command(WorldCommandKind::play_audio, "line", 10, 1));
    consumer.consume(make_command(WorldCommandKind::set_invulnerability, "", 20, 2));
    consumer.consume(make_command(WorldCommandKind::start_music, "theme", 30, 3));
    consumer.consume(make_command(WorldCommandKind::show_hud, "msg", 40, 4));
    consumer.consume(make_command(WorldCommandKind::teleport, "gate", 50, 5));
    consumer.consume(make_command(WorldCommandKind::capture_checkpoint, "", 60, 6));
    consumer.consume(make_command(WorldCommandKind::queue_movie, "intro", 70, 7));
    consumer.consume(make_command(WorldCommandKind::enable_actor, "guard", 80, 8));

    // One call per command, in command order, each carrying the family's
    // sink id and the command's emission identity.
    REQUIRE(realizer.report().calls.size() == 8);
    const JCWorldCommandSinkId expected[] = {
        JCWorldCommandSinkId::audio,    JCWorldCommandSinkId::status,
        JCWorldCommandSinkId::music,    JCWorldCommandSinkId::hud,
        JCWorldCommandSinkId::teleport, JCWorldCommandSinkId::checkpoint,
        JCWorldCommandSinkId::movie,    JCWorldCommandSinkId::enable_actor,
    };
    for (std::size_t i = 0; i < realizer.report().calls.size(); ++i) {
        REQUIRE(realizer.report().calls[i].sink == expected[i]);
        REQUIRE(realizer.report().calls[i].effect_sequence == i + 1);
        REQUIRE(realizer.report().calls[i].tick == (i + 1) * 10);
    }
    // Spawn is NOT wired by this seam (the spawn sink's job): a spawn command
    // is recorded by the consumer but fires no call here.
    consumer.consume(make_command(WorldCommandKind::spawn_agent, "HERO.EE", 90, 9));
    REQUIRE(realizer.report().calls.size() == 8);
    REQUIRE(consumer.counts().spawns == 1);
}

TEST_CASE("unhandled kinds are retained verbatim with the realizer sinks wired",
          "[world_command_realizer][unhandled]") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);

    const WorldCommand unknown =
        make_command(static_cast<WorldCommandKind>(200), "raw_payload", 12, 1);
    JCWorldCommandConsumer consumer(realizer.sinks());
    consumer.consume(unknown);

    // The consumer retains the command verbatim and complete (plan 6.3) —
    // the realizer never touches, drops or re-classifies unhandled kinds.
    REQUIRE(consumer.counts().unhandled == 1);
    REQUIRE(consumer.unhandled().size() == 1);
    REQUIRE(consumer.unhandled()[0] == unknown);
    REQUIRE(consumer.unhandled()[0].subject == "raw_payload");
    REQUIRE(consumer.unhandled()[0].kind == static_cast<WorldCommandKind>(200));

    // No sink fired for it: the report stays empty.
    REQUIRE(realizer.report().calls.empty());
    REQUIRE(realizer.report().audio.empty());
    REQUIRE(realizer.report().music.empty());
    REQUIRE(realizer.report().hud.empty());
    REQUIRE(realizer.report().status.empty());
    REQUIRE(realizer.report().teleport.empty());
    REQUIRE(realizer.report().checkpoints.empty());
    REQUIRE(realizer.report().movies.empty());
    REQUIRE(realizer.report().enable_actor.empty());
}

// --- determinism ---------------------------------------------------------------------------

TEST_CASE("identical command sequences realize identically; a perturbed sequence diverges",
          "[world_command_realizer][determinism]") {
    // The realized-state snapshot of one batch run (the realizer itself is
    // non-movable, so the test extracts its observable state).
    struct BatchResult {
        std::uint64_t report_hash = 0;
        std::uint64_t realizer_hash = 0;
        JCTransientRuntimeFlags flags;
        JCWorldCommandRealizationReport report;
    };
    auto run_batch = [](bool perturb) {
        SyntheticProvider provider;
        provider.add_slot(266, 0, "radio_line", 240);
        provider.add_slot(300, 0, "theme", 1200);
        JCAudioDirector director(provider);
        JCWorldCommandRealizer realizer(director);
        REQUIRE(
            realizer
                .register_audio_mapping(make_mapping("radio_line", 266, 0, JCAudioBus::dialogue, 5))
                .has_value());
        REQUIRE(realizer.register_audio_mapping(make_mapping("theme", 300, 0, JCAudioBus::music, 3))
                    .has_value());
        JCWorldCommandTeleportPoint point;
        point.subject = "exit_gate";
        point.x = 12.5f;
        point.z = 30.25f;
        REQUIRE(realizer.register_teleport_point(point).has_value());

        std::vector<WorldCommand> commands = {
            make_command(WorldCommandKind::play_audio, "radio_line", 10, 1),
            make_command(WorldCommandKind::start_music, "theme", 20, 2),
            make_command(WorldCommandKind::set_invulnerability, "", 30, 3),
            make_command(WorldCommandKind::show_hud, "msg", 40, 4),
            make_command(WorldCommandKind::teleport, "exit_gate", 50, 5),
            make_command(WorldCommandKind::capture_checkpoint, "", 60, 6),
            make_command(WorldCommandKind::queue_movie, "intro", 70, 7),
            make_command(WorldCommandKind::enable_actor, "guard", 80, 8),
            make_command(WorldCommandKind::stop_music, "theme", 90, 9),
        };
        if (perturb) {
            commands.push_back(make_command(WorldCommandKind::play_audio, "radio_line", 100, 10));
        }
        JCWorldCommandConsumer consumer(realizer.sinks());
        consumer.consume_all(commands);

        BatchResult result;
        result.report_hash = realizer.report().state_hash();
        result.realizer_hash = realizer.state_hash();
        result.flags = realizer.flags();
        result.report = realizer.report();
        return result;
    };

    // Two identical runs: identical reports (field-by-field on every family
    // list), identical hashes and identical transient flags.
    const BatchResult first = run_batch(false);
    const BatchResult second = run_batch(false);
    REQUIRE(first.report.calls == second.report.calls);
    REQUIRE(first.report.audio == second.report.audio);
    REQUIRE(first.report.music == second.report.music);
    REQUIRE(first.report.hud == second.report.hud);
    REQUIRE(first.report.status == second.report.status);
    REQUIRE(first.report.teleport == second.report.teleport);
    REQUIRE(first.report.checkpoints == second.report.checkpoints);
    REQUIRE(first.report.movies == second.report.movies);
    REQUIRE(first.report.enable_actor == second.report.enable_actor);
    REQUIRE(first.report_hash == second.report_hash);
    REQUIRE(first.realizer_hash == second.realizer_hash);
    REQUIRE(first.flags == second.flags);
    // The flags pin the documented end state: hud visible, player no longer
    // vulnerable, AI sighted (restore was never called).
    REQUIRE(first.flags.hud_visible);
    REQUIRE_FALSE(first.flags.rico_vulnerable);
    REQUIRE(first.flags.ai_sighted);

    // The perturbed run diverges: one more audio effect, one more call, a
    // different report hash and a different canonical state hash.
    const BatchResult perturbed = run_batch(true);
    REQUIRE(perturbed.report.audio.size() == first.report.audio.size() + 1);
    REQUIRE(perturbed.report.calls.size() == first.report.calls.size() + 1);
    REQUIRE(perturbed.report_hash != first.report_hash);
    REQUIRE(perturbed.realizer_hash != first.realizer_hash);
}

// --- sink composition ------------------------------------------------------------------------

TEST_CASE("jc_compose_world_command_sinks merges the spawn and realizer wiring",
          "[world_command_realizer][compose]") {
    bool spawn_called = false;
    bool audio_called = false;
    bool music_called = false;

    // Pure composition: the overlay wins where non-empty; an empty overlay
    // callback leaves the base registration untouched.
    JCWorldCommandSinks base;
    base.on_spawn = [&](const JCSpawnEffect &) {
        spawn_called = true;
    };
    base.on_music = [&](const JCMusicEffect &) {
        music_called = true;
    };
    JCWorldCommandSinks overlay;
    overlay.on_audio = [&](const JCAudioEffect &) {
        audio_called = true;
    };

    JCWorldCommandSinks composed =
        jc_compose_world_command_sinks(std::move(base), std::move(overlay));
    REQUIRE(composed.on_spawn != nullptr);
    REQUIRE(composed.on_audio != nullptr);
    REQUIRE(composed.on_music != nullptr); // the base's registration survives
    REQUIRE(composed.on_hud == nullptr);   // not wired anywhere
    composed.on_spawn(JCSpawnEffect{});
    composed.on_audio(JCAudioEffect{});
    composed.on_music(JCMusicEffect{});
    REQUIRE(spawn_called);
    REQUIRE(audio_called); // the overlay's callback won over the empty base
    REQUIRE(music_called); // the base's callback survived the empty overlay

    // End-to-end through a consumer: the documented spawn-sink +
    // realizer-sink composition wires both families.
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    JCWorldCommandRealizer realizer(director);
    bool composed_spawn_called = false;
    JCWorldCommandSinks spawn_sinks;
    spawn_sinks.on_spawn = [&](const JCSpawnEffect &) {
        composed_spawn_called = true;
    };
    JCWorldCommandConsumer consumer(
        jc_compose_world_command_sinks(std::move(spawn_sinks), realizer.sinks()));
    consumer.consume(make_command(WorldCommandKind::spawn_agent, "HERO.EE", 1, 1));
    consumer.consume(make_command(WorldCommandKind::play_audio, "line", 2, 2));
    REQUIRE(composed_spawn_called);
    // The realizer's own on_audio fired: one unmapped audio entry recorded.
    REQUIRE(realizer.report().audio.size() == 1);
    REQUIRE(realizer.report().audio[0].status == JCWorldCommandAudioStatus::unmapped);
    REQUIRE(realizer.report().calls.size() == 1);
}

TEST_CASE("sink and status names are stable lowercase labels", "[world_command_realizer][names]") {
    REQUIRE(std::string(jc_world_command_sink_name(JCWorldCommandSinkId::audio)) == "audio");
    REQUIRE(std::string(jc_world_command_sink_name(JCWorldCommandSinkId::status)) == "status");
    REQUIRE(std::string(jc_world_command_sink_name(JCWorldCommandSinkId::enable_actor)) ==
            "enable_actor");
    REQUIRE(std::string(jc_world_command_audio_status_name(JCWorldCommandAudioStatus::played)) ==
            "played");
    REQUIRE(std::string(jc_world_command_music_status_name(JCWorldCommandMusicStatus::stopped)) ==
            "stopped");
    REQUIRE(std::string(jc_world_command_audio_status_name(
                static_cast<JCWorldCommandAudioStatus>(99))) == "unknown");
}
