// World command consumer tests (docs/implementation-plan.md 6.3/9.3). All
// synthetic: hand-built WorldCommand values only — no corpus, no Godot, no
// wall clock, no randomness, no original assets. CI-safe.
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see world_command_consumer.hpp), not original-engine parity.

#include "mission/world_command_consumer.hpp"

#include "mission/mission_tokens.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- synthetic command builder ----------------------------------------------

WorldCommand make_command(WorldCommandKind kind, std::uint64_t tick, std::uint64_t sequence,
                          std::string subject = {}, std::uint64_t source_object = 0) {
    WorldCommand command;
    command.kind = kind;
    command.tick = tick;
    command.sequence = sequence;
    command.subject = std::move(subject);
    command.source_object = source_object;
    return command;
}

// --- recording sinks ---------------------------------------------------------

// One log entry per sink call, in call order; fields are encoded so the log
// pins the exact record the sink received.
struct RecordingSinks {
    std::vector<std::string> log;

    JCWorldCommandSinks make_sinks() {
        JCWorldCommandSinks sinks;
        sinks.on_spawn = [this](const JCSpawnEffect &effect) {
            log.push_back("spawn|" + std::to_string(static_cast<int>(effect.spawn_kind)) + "|" +
                          effect.subject + "|" + std::to_string(effect.source_object) + "|" +
                          std::to_string(effect.tick) + "|" + std::to_string(effect.sequence));
        };
        sinks.on_audio = [this](const JCAudioEffect &effect) {
            log.push_back("audio|" + effect.subject + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_music = [this](const JCMusicEffect &effect) {
            log.push_back("music|" + std::to_string(static_cast<int>(effect.action)) + "|" +
                          effect.subject + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_hud = [this](const JCHudEffect &effect) {
            log.push_back("hud|" + effect.subject + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_teleport = [this](const JCTeleportEffect &effect) {
            log.push_back("teleport|" + effect.subject + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_checkpoint = [this](const JCCheckpointEffect &effect) {
            log.push_back("checkpoint|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_movie = [this](const JCMovieEffect &effect) {
            log.push_back("movie|" + effect.subject + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_invulnerability = [this](const JCStatusEffect &effect) {
            log.push_back("status|" + std::to_string(static_cast<int>(effect.effect)) + "|" +
                          (effect.enabled ? "1" : "0") + "|" + std::to_string(effect.tick) + "|" +
                          std::to_string(effect.sequence));
        };
        sinks.on_enable_actor = [this](const JCEnableActorEffect &effect) {
            log.push_back("enable_actor|" + effect.subject + "|" + std::to_string(effect.tick) +
                          "|" + std::to_string(effect.sequence));
        };
        return sinks;
    }
};

// --- list comparison helpers -------------------------------------------------

template <typename T>
void require_same_list(const std::vector<T> &lhs, const std::vector<T> &rhs,
                       std::string_view what) {
    REQUIRE(lhs.size() == rhs.size());
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        CAPTURE(what);
        CAPTURE(index);
        REQUIRE(lhs[index] == rhs[index]);
    }
}

// A mixed command sequence covering every known kind, with distinct fields so
// classification, order and sink firing are all observable.
std::vector<WorldCommand> make_mixed_sequence() {
    std::vector<WorldCommand> commands;
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 10, 0, "template_ee", 3));
    commands.push_back(make_command(WorldCommandKind::play_audio, 12, 1, "dialog_sob"));
    commands.push_back(make_command(WorldCommandKind::spawn_vehicle, 20, 2, "", 7));
    commands.push_back(make_command(WorldCommandKind::start_music, 30, 3, "sfx_track_a"));
    commands.push_back(make_command(WorldCommandKind::show_hud, 33, 4, "hud_message"));
    commands.push_back(make_command(WorldCommandKind::spawn_object, 40, 5, "prop_ee", 1));
    commands.push_back(make_command(WorldCommandKind::enable_actor, 44, 6, "actor_name"));
    commands.push_back(make_command(WorldCommandKind::set_invulnerability, 50, 7));
    commands.push_back(make_command(WorldCommandKind::stop_music, 55, 8, "sfx_track_a"));
    commands.push_back(make_command(WorldCommandKind::teleport, 60, 9, "teleport_target"));
    commands.push_back(make_command(WorldCommandKind::queue_movie, 66, 10, "movie_name"));
    commands.push_back(make_command(WorldCommandKind::capture_checkpoint, 70, 11));
    commands.push_back(make_command(WorldCommandKind::set_blindness, 80, 12));
    return commands;
}

} // namespace

TEST_CASE("spawn commands classify into typed spawn effects with faithful fields") {
    JCWorldCommandConsumer consumer;
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 10, 0, "template_ee", 3));
    consumer.consume(make_command(WorldCommandKind::spawn_vehicle, 20, 1, "", 7));
    consumer.consume(make_command(WorldCommandKind::spawn_object, 30, 2, "prop_ee", 1));

    const JCWorldCommandCounts counts = consumer.counts();
    REQUIRE(counts.consumed == 3);
    REQUIRE(counts.spawns == 3);
    REQUIRE(counts.unhandled == 0);
    // Nothing else recorded.
    REQUIRE(counts.audio == 0);
    REQUIRE(counts.music == 0);
    REQUIRE(counts.hud == 0);
    REQUIRE(counts.teleport == 0);
    REQUIRE(counts.checkpoint == 0);
    REQUIRE(counts.movie == 0);
    REQUIRE(counts.status_effects == 0);
    REQUIRE(counts.enable_actor == 0);

    REQUIRE(consumer.spawns().size() == 3);
    REQUIRE(consumer.spawns()[0].spawn_kind == JCSpawnKind::agent);
    REQUIRE(consumer.spawns()[0].subject == "template_ee");
    REQUIRE(consumer.spawns()[0].source_object == 3);
    REQUIRE(consumer.spawns()[0].tick == 10);
    REQUIRE(consumer.spawns()[0].sequence == 0);
    REQUIRE(consumer.spawns()[1].spawn_kind == JCSpawnKind::vehicle);
    REQUIRE(consumer.spawns()[1].subject.empty());
    REQUIRE(consumer.spawns()[1].source_object == 7);
    REQUIRE(consumer.spawns()[2].spawn_kind == JCSpawnKind::object);
    REQUIRE(consumer.spawns()[2].subject == "prop_ee");
    REQUIRE(consumer.spawns()[2].source_object == 1);
}

TEST_CASE("every known kind lands in its list with faithful fields and order") {
    JCWorldCommandConsumer consumer;
    consumer.consume_all(make_mixed_sequence());

    const JCWorldCommandCounts counts = consumer.counts();
    REQUIRE(counts.consumed == 13);
    REQUIRE(counts.spawns == 3);
    REQUIRE(counts.audio == 1);
    REQUIRE(counts.music == 2);
    REQUIRE(counts.hud == 1);
    REQUIRE(counts.teleport == 1);
    REQUIRE(counts.checkpoint == 1);
    REQUIRE(counts.movie == 1);
    REQUIRE(counts.status_effects == 2);
    REQUIRE(counts.enable_actor == 1);
    REQUIRE(counts.unhandled == 0);
    // Every consumed command lands in exactly one list (never dropped).
    REQUIRE(counts.spawns + counts.audio + counts.music + counts.hud + counts.teleport +
                counts.checkpoint + counts.movie + counts.status_effects + counts.enable_actor +
                counts.unhandled ==
            counts.consumed);

    // Spawns: consumption order preserved across kinds.
    REQUIRE(consumer.spawns().size() == 3);
    REQUIRE(consumer.spawns()[0].spawn_kind == JCSpawnKind::agent);
    REQUIRE(consumer.spawns()[1].spawn_kind == JCSpawnKind::vehicle);
    REQUIRE(consumer.spawns()[2].spawn_kind == JCSpawnKind::object);

    // Audio: the `.sob` sound-object name of the CDialog.
    REQUIRE(consumer.audio().size() == 1);
    REQUIRE(consumer.audio()[0].subject == "dialog_sob");
    REQUIRE(consumer.audio()[0].tick == 12);
    REQUIRE(consumer.audio()[0].sequence == 1);

    // Music: start before stop, both carrying the Sfx asset name.
    REQUIRE(consumer.music().size() == 2);
    REQUIRE(consumer.music()[0].action == JCMusicAction::start);
    REQUIRE(consumer.music()[0].subject == "sfx_track_a");
    REQUIRE(consumer.music()[1].action == JCMusicAction::stop);
    REQUIRE(consumer.music()[1].subject == "sfx_track_a");

    // HUD / teleport / movie: subject carried verbatim.
    REQUIRE(consumer.hud().size() == 1);
    REQUIRE(consumer.hud()[0].subject == "hud_message");
    REQUIRE(consumer.teleport().size() == 1);
    REQUIRE(consumer.teleport()[0].subject == "teleport_target");
    REQUIRE(consumer.movies().size() == 1);
    REQUIRE(consumer.movies()[0].subject == "movie_name");

    // Checkpoint: tick only (no subject in the current command shape).
    REQUIRE(consumer.checkpoints().size() == 1);
    REQUIRE(consumer.checkpoints()[0].tick == 70);
    REQUIRE(consumer.checkpoints()[0].sequence == 11);

    // Status: invulnerability then blindness, both enabled (the command kinds
    // assert the state; WorldCommand carries no payload flag yet).
    REQUIRE(consumer.status_effects().size() == 2);
    REQUIRE(consumer.status_effects()[0].effect == JCStatusEffectKind::invulnerability);
    REQUIRE(consumer.status_effects()[0].enabled);
    REQUIRE(consumer.status_effects()[0].tick == 50);
    REQUIRE(consumer.status_effects()[1].effect == JCStatusEffectKind::blindness);
    REQUIRE(consumer.status_effects()[1].enabled);
    REQUIRE(consumer.status_effects()[1].tick == 80);

    // enable_actor: subject verbatim.
    REQUIRE(consumer.enable_actor().size() == 1);
    REQUIRE(consumer.enable_actor()[0].subject == "actor_name");
    REQUIRE(consumer.enable_actor()[0].tick == 44);
    REQUIRE(consumer.enable_actor()[0].source_object == 0); // neutral default

    REQUIRE(consumer.unhandled().empty());
}

TEST_CASE("consumption order is preserved within every list across a mixed sequence") {
    JCWorldCommandConsumer consumer;
    consumer.consume_all(make_mixed_sequence());

    // Each list's records follow the relative order of their commands in the
    // consumed sequence (sequences are strictly increasing by construction).
    for (const JCSpawnEffect &effect : consumer.spawns()) {
        REQUIRE(effect.sequence < 13);
    }
    REQUIRE(consumer.spawns()[0].sequence < consumer.spawns()[1].sequence);
    REQUIRE(consumer.spawns()[1].sequence < consumer.spawns()[2].sequence);
    REQUIRE(consumer.music()[0].sequence < consumer.music()[1].sequence);
    REQUIRE(consumer.status_effects()[0].sequence < consumer.status_effects()[1].sequence);
}

TEST_CASE("each typed sink fires for its kind, in command order") {
    RecordingSinks recording;
    JCWorldCommandSinks sinks = recording.make_sinks();
    JCWorldCommandConsumer consumer(sinks);
    consumer.consume_all(make_mixed_sequence());

    const std::vector<std::string> expected = {
        "spawn|0|template_ee|3|10|0",
        "audio|dialog_sob|12|1",
        "spawn|1||7|20|2",
        "music|0|sfx_track_a|30|3",
        "hud|hud_message|33|4",
        "spawn|2|prop_ee|1|40|5",
        "enable_actor|actor_name|44|6",
        "status|0|1|50|7",
        "music|1|sfx_track_a|55|8",
        "teleport|teleport_target|60|9",
        "movie|movie_name|66|10",
        "checkpoint|70|11",
        "status|1|1|80|12",
    };
    REQUIRE(recording.log == expected);
}

TEST_CASE("sinks are optional: unregistered sinks still record, registered ones fire") {
    RecordingSinks recording;
    // Only the audio sink is registered; spawn commands must still be recorded.
    JCWorldCommandSinks sinks;
    sinks.on_audio = recording.make_sinks().on_audio;
    JCWorldCommandConsumer consumer(sinks);
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 10, 0, "template_ee", 3));
    consumer.consume(make_command(WorldCommandKind::play_audio, 12, 1, "dialog_sob"));

    REQUIRE(consumer.spawns().size() == 1);
    REQUIRE(consumer.audio().size() == 1);
    REQUIRE(recording.log.size() == 1);
    REQUIRE(recording.log[0] == "audio|dialog_sob|12|1");

    // A consumer with no sinks at all records everything and never crashes.
    JCWorldCommandConsumer plain;
    plain.consume_all(make_mixed_sequence());
    REQUIRE(plain.counts().consumed == 13);
    REQUIRE(plain.counts().unhandled == 0);
}

TEST_CASE("unknown kinds are retained verbatim in the unhandled list") {
    JCWorldCommandConsumer consumer;
    const WorldCommand one_past = make_command(static_cast<WorldCommandKind>(13), 5, 0, "x", 1);
    const WorldCommand mid = make_command(static_cast<WorldCommandKind>(200), 6, 1, "y", 2);
    const WorldCommand max_value = make_command(static_cast<WorldCommandKind>(255), 7, 2, "z", 3);
    consumer.consume(one_past);
    consumer.consume(mid);
    consumer.consume(max_value);

    REQUIRE(consumer.unhandled().size() == 3);
    // Verbatim and complete: kind, tick, sequence, subject, source_object.
    REQUIRE(consumer.unhandled()[0] == one_past);
    REQUIRE(consumer.unhandled()[1] == mid);
    REQUIRE(consumer.unhandled()[2] == max_value);
    REQUIRE(consumer.unhandled()[0].kind == static_cast<WorldCommandKind>(13));
    REQUIRE(consumer.unhandled()[0].subject == "x");
    REQUIRE(consumer.unhandled()[0].source_object == 1);

    const JCWorldCommandCounts counts = consumer.counts();
    REQUIRE(counts.consumed == 3);
    REQUIRE(counts.unhandled == 3);
    // Nothing else recorded; nothing dropped silently.
    REQUIRE(counts.spawns + counts.audio + counts.music + counts.hud + counts.teleport +
                counts.checkpoint + counts.movie + counts.status_effects + counts.enable_actor ==
            0);
}

TEST_CASE("known kinds never land in the unhandled list") {
    JCWorldCommandConsumer consumer;
    // One command of every known kind (13 enumerators).
    std::vector<WorldCommand> commands;
    for (int kind = 0; kind <= 12; ++kind) {
        commands.push_back(make_command(static_cast<WorldCommandKind>(kind),
                                        static_cast<std::uint64_t>(kind),
                                        static_cast<std::uint64_t>(kind), "subject", 9));
    }
    consumer.consume_all(commands);
    REQUIRE(consumer.unhandled().empty());
    REQUIRE(consumer.counts().consumed == 13);
    REQUIRE(consumer.counts().unhandled == 0);
}

TEST_CASE("determinism: identical sequences produce identical state, sink log and hash") {
    const std::vector<WorldCommand> sequence = make_mixed_sequence();

    RecordingSinks first_recording;
    RecordingSinks second_recording;
    JCWorldCommandConsumer first(first_recording.make_sinks());
    JCWorldCommandConsumer second(second_recording.make_sinks());
    first.consume_all(sequence);
    second.consume_all(sequence);

    // Identical effect lists.
    require_same_list(first.spawns(), second.spawns(), "spawns");
    require_same_list(first.audio(), second.audio(), "audio");
    require_same_list(first.music(), second.music(), "music");
    require_same_list(first.hud(), second.hud(), "hud");
    require_same_list(first.teleport(), second.teleport(), "teleport");
    require_same_list(first.checkpoints(), second.checkpoints(), "checkpoints");
    require_same_list(first.movies(), second.movies(), "movies");
    require_same_list(first.status_effects(), second.status_effects(), "status");
    require_same_list(first.enable_actor(), second.enable_actor(), "enable_actor");
    require_same_list(first.unhandled(), second.unhandled(), "unhandled");
    REQUIRE(first.counts() == second.counts());

    // Identical sink-call sequence.
    REQUIRE(first_recording.log == second_recording.log);
    REQUIRE_FALSE(first_recording.log.empty());

    // Identical canonical state hash.
    REQUIRE(first.state_hash() == second.state_hash());

    // Sink registration does not affect the recorded state or its hash.
    JCWorldCommandConsumer plain;
    plain.consume_all(sequence);
    REQUIRE(plain.state_hash() == first.state_hash());
    require_same_list(plain.spawns(), first.spawns(), "plain spawns");

    // A fresh consumer hashes deterministically too.
    JCWorldCommandConsumer fresh;
    REQUIRE(fresh.state_hash() == fresh.state_hash());
}

TEST_CASE("determinism: a perturbed sequence changes the state hash") {
    const std::vector<WorldCommand> sequence = make_mixed_sequence();

    JCWorldCommandConsumer base;
    base.consume_all(sequence);

    // Perturb one tick.
    std::vector<WorldCommand> perturbed = sequence;
    perturbed[4].tick += 1;
    JCWorldCommandConsumer tick_changed;
    tick_changed.consume_all(perturbed);
    REQUIRE(tick_changed.state_hash() != base.state_hash());

    // Perturb one subject.
    perturbed = sequence;
    perturbed[1].subject = "other_sob";
    JCWorldCommandConsumer subject_changed;
    subject_changed.consume_all(perturbed);
    REQUIRE(subject_changed.state_hash() != base.state_hash());

    // Reorder two commands of the same family (order is part of the state).
    perturbed = sequence;
    std::swap(perturbed[0], perturbed[2]); // two spawn commands
    JCWorldCommandConsumer reordered;
    reordered.consume_all(perturbed);
    REQUIRE(reordered.state_hash() != base.state_hash());
    REQUIRE(reordered.spawns()[0].sequence != reordered.spawns()[1].sequence);

    // Append one unhandled command.
    perturbed = sequence;
    perturbed.push_back(make_command(static_cast<WorldCommandKind>(200), 99, 99, "junk", 0));
    JCWorldCommandConsumer extended;
    extended.consume_all(perturbed);
    REQUIRE(extended.state_hash() != base.state_hash());
    REQUIRE(extended.unhandled().size() == 1);
}

TEST_CASE("batch consume_all equals repeated single consume") {
    const std::vector<WorldCommand> sequence = make_mixed_sequence();

    RecordingSinks batch_recording;
    RecordingSinks single_recording;
    JCWorldCommandConsumer batch(batch_recording.make_sinks());
    JCWorldCommandConsumer single(single_recording.make_sinks());
    batch.consume_all(sequence);
    for (const WorldCommand &command : sequence) {
        single.consume(command);
    }

    require_same_list(batch.spawns(), single.spawns(), "spawns");
    require_same_list(batch.audio(), single.audio(), "audio");
    require_same_list(batch.music(), single.music(), "music");
    require_same_list(batch.hud(), single.hud(), "hud");
    require_same_list(batch.teleport(), single.teleport(), "teleport");
    require_same_list(batch.checkpoints(), single.checkpoints(), "checkpoints");
    require_same_list(batch.movies(), single.movies(), "movies");
    require_same_list(batch.status_effects(), single.status_effects(), "status");
    require_same_list(batch.enable_actor(), single.enable_actor(), "enable_actor");
    require_same_list(batch.unhandled(), single.unhandled(), "unhandled");
    REQUIRE(batch.counts() == single.counts());
    REQUIRE(batch_recording.log == single_recording.log);
    REQUIRE(batch.state_hash() == single.state_hash());

    // An empty batch is a no-op.
    JCWorldCommandConsumer empty_batch;
    empty_batch.consume_all({});
    REQUIRE(empty_batch.counts().consumed == 0);
    JCWorldCommandConsumer fresh;
    REQUIRE(empty_batch.state_hash() == fresh.state_hash());
}

TEST_CASE("W5.3 payload fields flow into the typed effects") {
    JCWorldCommandConsumer consumer;

    WorldCommand teleport = make_command(WorldCommandKind::teleport, 7, 1, "tp_road");
    teleport.has_position = true;
    teleport.position_x = 1.5f;
    teleport.position_y = -2.0f;
    teleport.position_z = 3.25f;
    WorldCommand hud = make_command(WorldCommandKind::show_hud, 7, 2, "icon_a");
    hud.enabled = false;
    WorldCommand status = make_command(WorldCommandKind::set_invulnerability, 7, 3);
    status.enabled = false;
    WorldCommand movie = make_command(WorldCommandKind::queue_movie, 7, 4, "a1m1_intro");
    movie.enabled = false;
    WorldCommand checkpoint =
        make_command(WorldCommandKind::capture_checkpoint, 7, 5, "memorysave");
    WorldCommand actor = make_command(WorldCommandKind::enable_actor, 7, 6, "barrel.ee");
    actor.enabled = false;
    actor.source_object = 123;
    WorldCommand object_spawn = make_command(WorldCommandKind::spawn_object, 7, 7, "barrel.ee");
    object_spawn.has_position = true;
    object_spawn.position_x = 9.0f;

    for (const WorldCommand &command :
         {teleport, hud, status, movie, checkpoint, actor, object_spawn}) {
        consumer.consume(command);
    }

    REQUIRE(consumer.teleport().size() == 1);
    REQUIRE(consumer.teleport()[0].has_position);
    REQUIRE(consumer.teleport()[0].position_x == 1.5f);
    REQUIRE(consumer.teleport()[0].position_y == -2.0f);
    REQUIRE(consumer.teleport()[0].position_z == 3.25f);
    REQUIRE_FALSE(consumer.hud()[0].enabled);
    REQUIRE_FALSE(consumer.status_effects()[0].enabled);
    REQUIRE_FALSE(consumer.movies()[0].enabled);
    REQUIRE(consumer.checkpoints()[0].subject == "memorysave");
    REQUIRE_FALSE(consumer.enable_actor()[0].enabled);
    REQUIRE(consumer.enable_actor()[0].source_object == 123);
    REQUIRE(consumer.spawns()[0].has_position);
    REQUIRE(consumer.spawns()[0].position_x == 9.0f);

    // The payload participates in the canonical hash: changing one field
    // changes it, and equal sequences stay equal.
    JCWorldCommandConsumer same;
    for (const WorldCommand &command :
         {teleport, hud, status, movie, checkpoint, actor, object_spawn}) {
        same.consume(command);
    }
    REQUIRE(same.state_hash() == consumer.state_hash());
    JCWorldCommandConsumer changed;
    WorldCommand different = teleport;
    different.position_z = 4.0f;
    changed.consume(different);
    JCWorldCommandConsumer base;
    base.consume(teleport);
    REQUIRE(changed.state_hash() != base.state_hash());
}
