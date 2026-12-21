// Game session tests (docs/playability-plan.md W0.1/W0.6/W0.7): the
// deterministic composition root (JCGameSession), the flow state machine and
// the diagnostics counter feeds. Synthetic in-memory MissionDefinitions,
// synthetic `.epe`/`.lod`/`.rbm` byte fixtures via JCInMemoryAssetResolver,
// synthetic sound providers and synthetic chunk loaders only — no corpus, no
// Godot, no wall clock, no randomness, no original assets (fixture layouts
// follow docs/decoding-reference.md sections 1.3/2.1/2.3/2.6/2.8; test files
// stay self-contained by convention, so the fixture builders are duplicated
// here).
//
// Provenance note: these tests pin the NATIVE orchestration's documented
// semantics (see game_session.hpp), not original-engine parity.
#include "runtime/game_session.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) ---------------------------
void append_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}
void append_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}
void append_i32(Bytes &out, std::int32_t value) {
    append_u32(out, static_cast<std::uint32_t>(value));
}
void append_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}
void append_text(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}

// --- Raw Property writers for the `.epe` fixture (docs sections 1.3/2.6) -------
Bytes var_i32(std::int32_t value) {
    Bytes out{1};
    append_i32(out, value);
    return out;
}
Bytes var_str(std::string_view text) {
    Bytes out{3};
    append_u16(out, static_cast<std::uint16_t>(text.size()));
    append_text(out, text);
    return out;
}
// Matrix4x3 variant (docs section 1.3): 12 little-endian floats, shipped order
// (basis columns 0..8 then translation 9..11).
Bytes var_mat4x3(const std::array<float, 12> &values) {
    Bytes out{8}; // type 8 = 12 floats
    for (const float value : values) {
        append_f32(out, value);
    }
    return out;
}
Bytes var_f32(float value) {
    Bytes out{2};
    append_f32(out, value);
    return out;
}
struct HashedVariant {
    std::uint32_t id = 0;
    Bytes variant;
};
Bytes section_hashed_variants(std::vector<HashedVariant> entries) {
    Bytes out;
    append_u16(out, 5);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const HashedVariant &entry : entries) {
        append_u32(out, entry.id);
        out.insert(out.end(), entry.variant.begin(), entry.variant.end());
    }
    return out;
}
Bytes section_hashed_children(std::vector<std::pair<std::uint32_t, Bytes>> entries) {
    Bytes out;
    append_u16(out, 4);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const auto &[id, child] : entries) {
        append_u32(out, id);
        out.insert(out.end(), child.begin(), child.end());
    }
    return out;
}
Bytes node(std::vector<Bytes> sections) {
    Bytes out;
    out.push_back(static_cast<std::uint8_t>(sections.size()));
    for (const Bytes &section : sections) {
        out.insert(out.end(), section.begin(), section.end());
    }
    return out;
}
Bytes inst_root() {
    Bytes tag;
    append_u16(tag, 3);
    append_u16(tag, 4);
    append_text(tag, "inst");
    return node({tag});
}
// Hashed-export prototype file shape: object root (type-4 section -> hashed
// child -> type-5 section of fields), then the "inst" tag root.
Bytes hashed_prototype_file(std::vector<HashedVariant> fields,
                            std::uint32_t child_id = 0xcec968b8u) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{child_id, std::move(child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

// --- prototype / `.lod` / `.rbm` fixtures (docs sections 2.6/2.3/2.1) -----------
// Agent prototype: class CAgentType, body `.lod` only, skeleton, animation
// sets, health/weapon/faction and the death-token string (the same synthetic
// layout as test_spawn_sink.cpp).
Bytes make_agent_epe() {
    return hashed_prototype_file({
        {0xef911d14u, var_str("CAgentType")},
        {0xdfe26313u, var_str("AGENT_BODY.LOD")}, // body lod (paperdoll)
        {0xdbb70e08u, var_str("HERO.SKL")},       // skeleton
        {0x4ee10b6du, var_str("HERO_UPPER")},     // upper animation set
        {0x97fbdb91u, var_str("HERO_FULL")},      // full animation set
        {0x721305f0u, var_i32(100)},              // max health
        {0xca3d2419u, var_i32(5)},                // weapon id
        {0xe2704360u, var_i32(2)},                // faction
        {0xa0cc3516u, var_str("hero_killed obj_done")},
    });
}
Bytes lod_text(std::string_view content) {
    Bytes out;
    append_text(out, content);
    return out;
}
// Minimal valid RBMDL: 49-byte header + one "Diffuse" material (quad,
// interleaved 24-byte records, encoded-up normal, texture "a.dds").
Bytes make_rbm_diffuse() {
    static constexpr std::array<std::array<float, 3>, 4> kQuad = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes out;
    append_u32(out, 5); // format version
    append_text(out, "RBMDL");
    append_u32(out, 1); // lod
    append_u32(out, 3); // flags
    append_u32(out, 1); // unknown_11
    for (float value : {-1.0f, -1.0f, -1.0f}) {
        append_f32(out, value);
    }
    for (float value : {1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1);                             // material count
    append_u32(out, static_cast<std::uint32_t>(7)); // "Diffuse" name length
    append_text(out, "Diffuse");
    append_u32(out, static_cast<std::uint32_t>(5)); // texture slot 0: "a.dds"
    append_text(out, "a.dds");
    for (int slot = 1; slot < 4; ++slot) {
        append_u32(out, 0); // empty texture slots
    }
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f); // opacity
    append_u32(out, 3);    // primitive: triangle list
    append_u32(out, 4);    // vertex count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        append_f32(out, kQuad[i][0]);
        append_f32(out, kQuad[i][1]);
        append_f32(out, kQuad[i][2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        append_f32(out, 0.25f + static_cast<float>(i) * 0.25f);
        append_f32(out, 0.5f);
    }
    append_u32(out, 0xdeadbeefu); // family tail word
    append_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (std::uint16_t index : kIndices) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu); // sentinel
    return out;
}

// The full synthetic hero chain: `.ee` -> `.epe` -> body `.lod` -> `.rbm`.
JCInMemoryAssetResolver make_resolver() {
    JCInMemoryAssetResolver resolver;
    resolver.add("hero.epe", make_agent_epe());
    resolver.add("agent_body.lod", lod_text("HERO_BODY.RBM\n"));
    resolver.add("hero_body.rbm", make_rbm_diffuse());
    return resolver;
}

// --- synthetic mission builders (in-memory; no Raw Property bytes) -------------
MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}

MissionObject make_object(std::size_t root_index, std::string_view class_name) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    return object;
}

MissionObject make_objective(std::size_t index, std::string_view key,
                             std::vector<std::string> add_tokens,
                             std::vector<std::string> complete_tokens) {
    MissionObject object = make_object(index, "CObjective");
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    object.objective = std::move(fields);
    return object;
}

// Axis-aligned box volume: rows of length 10 => half-extent 5 on every axis,
// centred on `centre` (the same rule as test_mission_runtime.cpp).
MissionTransform make_box_volume(MissionVec3 centre) {
    MissionTransform transform;
    transform.values[0] = 10.0f;
    transform.values[4] = 10.0f;
    transform.values[8] = 10.0f;
    transform.values[9] = centre.x;
    transform.values[10] = centre.y;
    transform.values[11] = centre.z;
    transform.position = centre;
    return transform;
}

MissionObject make_trigger(std::size_t index, bool starts_enabled,
                           std::vector<std::string> action_tokens,
                           std::optional<MissionTransform> transform) {
    MissionObject object = make_object(index, "CTrigger");
    MissionTriggerFields fields;
    fields.starts_enabled = starts_enabled;
    fields.action_tokens = std::move(action_tokens);
    object.trigger = std::move(fields);
    object.transform = transform;
    return object;
}

MissionObject make_timer_object(std::size_t index, std::vector<std::string> listen_tokens,
                                std::vector<std::string> fire_tokens, float delay_seconds) {
    MissionObject object = make_object(index, "CTimerObject");
    MissionTimerFields fields;
    fields.listen_tokens = std::move(listen_tokens);
    fields.fire_tokens = std::move(fire_tokens);
    fields.delay_seconds = delay_seconds;
    object.timer = std::move(fields);
    return object;
}

MissionObject make_relay_object(std::size_t index, std::vector<std::string> in_tokens,
                                std::vector<std::string> out_tokens) {
    MissionObject object = make_object(index, "CRelay");
    MissionRelayFields fields;
    fields.in_tokens = std::move(in_tokens);
    fields.out_tokens = std::move(out_tokens);
    object.relay = std::move(fields);
    return object;
}

MissionObject make_dialog_object(std::size_t index, std::string sound,
                                 std::vector<std::string> start_tokens,
                                 std::vector<std::string> finish_tokens) {
    MissionObject object = make_object(index, "CDialog");
    MissionDialogFields fields;
    fields.sound = std::move(sound);
    fields.start_tokens = std::move(start_tokens);
    fields.finish_tokens = std::move(finish_tokens);
    object.dialog = std::move(fields);
    return object;
}

MissionObject make_sequencer_object(std::size_t index, std::vector<std::string> start_tokens,
                                    std::string sequence_file) {
    MissionObject object = make_object(index, "CSequencerObject");
    MissionSequencerFields fields;
    fields.start_tokens = std::move(start_tokens);
    fields.sequence_file = std::move(sequence_file);
    object.sequencer = std::move(fields);
    return object;
}

// A shipped-shape `.seq`: fade @0 s (0.5 s), camera @0.5 s, send-event @1 s.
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

std::vector<std::uint8_t> synthetic_sequence_bytes() {
    const std::string text = synthetic_sequence_text();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::span<const std::uint8_t> bytes_span(const std::vector<std::uint8_t> &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

// Relay touch -> seq_play + an always-enabled trigger volume at the origin +
// a sequencer started by seq_play (its timeline is registered by the test).
MissionDefinition make_sequence_definition() {
    return make_definition({
        make_relay_object(0, {"touch"}, {"seq_play"}),
        make_trigger(1, true, {"touch"}, make_box_volume({0.0f, 0.0f, 0.0f})),
        make_sequencer_object(2, {"seq_play"}, "synthetic.seq"),
    });
}

MissionObject make_spawn_object(std::size_t index, std::string_view template_reference,
                                std::vector<std::string> trigger_tokens) {
    MissionObject object = make_object(index, "CAgentSpawnPoint");
    MissionSpawnFields fields;
    fields.template_reference = std::string(template_reference);
    fields.spawn_trigger_tokens = std::move(trigger_tokens);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    object.spawn = std::move(fields);
    return object;
}

// One present agent spawn (root 0) + one deferred agent spawn (root 1,
// trigger token "go").
MissionDefinition make_spawn_definition() {
    return make_definition({
        make_spawn_object(0, "HERO.EE", {}),
        make_spawn_object(1, "HERO.EE", {"go"}),
    });
}

// Objective "obj_a" (add "obj_add", complete "fin") + a 0.5 s timer
// (listen "start", fire "fin"): the timer fires 60 mission ticks after its
// listen token and completes the objective through the fire token.
MissionDefinition make_timer_definition() {
    return make_definition({
        make_objective(0, "obj_a", {"obj_add"}, {"fin"}),
        make_timer_object(1, {"start"}, {"fin"}, 0.5f),
    });
}

// Objective "obj_a" (add "obj_add", complete "fin") + relay touch -> fin +
// an always-enabled trigger volume centred on the origin (action "touch").
MissionDefinition make_trigger_definition() {
    return make_definition({
        make_objective(0, "obj_a", {"obj_add"}, {"fin"}),
        make_relay_object(1, {"touch"}, {"fin"}),
        make_trigger(2, true, {"touch"}, make_box_volume({0.0f, 0.0f, 0.0f})),
    });
}

// One dialog: sound "voice1", start token "intro", finish token "voice1"
// (the audio completion token carries the sound name verbatim).
MissionDefinition make_dialog_definition() {
    return make_definition({
        make_dialog_object(0, "voice1", {"intro"}, {"voice1"}),
    });
}

MissionToken make_token(std::string text) {
    MissionToken token;
    token.text = std::move(text);
    return token;
}

// --- synthetic audio provider (same shape as test_world_command_realizer.cpp) ---
class SyntheticProvider final : public JCSoundProvider {
public:
    // Adds a sound at a bank slot with an exact duration in fixed-clock
    // ticks: at the synthetic 12,000 Hz rate, frames = ticks * 100 makes
    // jc_audio_duration_ticks(frames, rate) == ticks exactly.
    void add_slot(std::uint32_t bank_slot, std::uint32_t sample_index, std::string name,
                  std::uint64_t duration_ticks) {
        JCSoundDescriptor sound;
        sound.name = std::move(name);
        sound.channels = 1;
        sound.rate = 12000;
        sound.frames = duration_ticks * 100;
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
        // Name resolution is not exercised here (resolution is by bank
        // slot); every name misses.
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "synthetic";
        error.reason = "no synthetic sound named '" + std::string(name) + "'";
        return JCResult<JCSoundDescriptor>::err(std::move(error));
    }

private:
    std::map<std::pair<std::uint32_t, std::uint32_t>, JCSoundDescriptor> slots_;
};

// --- synthetic chunk loader ------------------------------------------------------
class SyntheticChunkLoader final : public JcChunkLoader {
public:
    [[nodiscard]] JCResult<std::vector<std::uint8_t>> load(const JcChunkKey &key) override {
        // Deterministic synthetic payload derived from the key (no bytes
        // content requirement: the streamer only hashes them).
        Bytes bytes;
        bytes.push_back(0x43); // "C"
        bytes.push_back(static_cast<std::uint8_t>(key.x & 0xffu));
        bytes.push_back(static_cast<std::uint8_t>((key.x >> 8) & 0xffu));
        bytes.push_back(static_cast<std::uint8_t>(key.z & 0xffu));
        bytes.push_back(static_cast<std::uint8_t>((key.z >> 8) & 0xffu));
        bytes.push_back(static_cast<std::uint8_t>(key.kind));
        for (int i = 0; i < 10; ++i) {
            bytes.push_back(0x5au);
        }
        return JCResult<std::vector<std::uint8_t>>::ok(std::move(bytes));
    }
};

// --- session helpers ----------------------------------------------------------------
std::unique_ptr<JCGameSession> create_session() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    return std::move(made.value());
}

// A session moved all the way to Playing with one mission started (the
// definition is moved in — MissionDefinition is move-only).
std::unique_ptr<JCGameSession> create_playing_session(MissionDefinition definition,
                                                      const JCAssetResolver *resolver = nullptr) {
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    if (resolver != nullptr) {
        session->attach_asset_resolver(*resolver);
    }
    REQUIRE(session->start_mission(std::move(definition)).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

// A session in Playing WITHOUT a mission (the flow transitions alone).
std::unique_ptr<JCGameSession> create_playing_session_no_mission() {
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

// A walkable ground box under the spawn (top at y = 0, 20 x 20 m).
void add_ground_box(JCGameSession &session) {
    JCStaticBoxDesc box;
    box.center = {0.0f, -0.5f, 0.0f};
    box.half_extents = {10.0f, 0.5f, 10.0f};
    REQUIRE(session.collision_world().add_static_box(box).has_value());
}

// The deterministic input pattern (no wall clock, no randomness): a fixed
// formula over the tick index.
JCInputFrame pattern_frame(std::uint64_t i) {
    JCInputFrame frame;
    frame.move_x = static_cast<std::int8_t>((i % 3 == 0) ? 100 : ((i % 3 == 1) ? -60 : 0));
    frame.move_z = static_cast<std::int8_t>((i % 2 == 0) ? 40 : -25);
    frame.look_yaw = static_cast<std::int8_t>(static_cast<int>((i % 7) * 3) - 9);
    if ((i % 10) < 5) {
        frame.actions |= kJCInputActionRun;
    }
    if (i % 50 == 0) {
        frame.actions |= kJCInputActionJump;
    }
    return frame;
}

// A valid checkpoint capture record set (mission cursor, unique identity).
JCStateRecordSet make_capture() {
    JCStateRecordSet records;
    JCStateRecord cursor;
    cursor.kind = JCRecordKind::mission_cursor;
    cursor.stable_id = 7;
    cursor.payload = JCMissionCursorRecord{1, 3};
    records.push_back(cursor);
    return records;
}

} // namespace

// --- W0.1 determinism gate ----------------------------------------------------------

TEST_CASE("game session: identical input sequences produce identical tick, state and hash") {
    JCInMemoryAssetResolver resolver = make_resolver();
    auto first = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*first);
    auto second = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*second);

    for (std::uint64_t i = 0; i < 240; ++i) {
        auto r1 = first->step(pattern_frame(i));
        auto r2 = second->step(pattern_frame(i));
        REQUIRE(r1.has_value());
        REQUIRE(r2.has_value());
        REQUIRE(r1.value() == r2.value()); // full snapshot equality (incl. hash)
    }
    REQUIRE(first->tick() == 240);
    REQUIRE(second->tick() == 240);
    REQUIRE(first->state_hash() == second->state_hash());
    REQUIRE(first->state_hash() != 0);
    REQUIRE(jc_player_state_equal(first->player_state(), second->player_state()));
    REQUIRE(first->diagnostics().snapshot() == second->diagnostics().snapshot());
    REQUIRE(first->mission()->state_hash() == second->mission()->state_hash());

    // Perturbed input -> a different canonical hash (the gate is sensitive).
    auto perturbed = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*perturbed);
    for (std::uint64_t i = 0; i < 240; ++i) {
        JCInputFrame frame = pattern_frame(i);
        if (i == 120) {
            frame.move_x = 127;
        }
        REQUIRE(perturbed->step(frame).has_value());
    }
    REQUIRE(perturbed->state_hash() != first->state_hash());
}

// --- W0.1 mission start + deferred spawns ---------------------------------------------

TEST_CASE(
    "game session: mission start spawns present actors; deferred spawns wait for their trigger") {
    JCInMemoryAssetResolver resolver = make_resolver();
    auto session = create_playing_session(make_spawn_definition(), &resolver);

    // The present spawn (root 0) realized at mission start; the deferred
    // spawn (root 1, trigger token "go") did NOT.
    REQUIRE(session->entity_registry().size() == 1);
    REQUIRE(session->spawn_report() != nullptr);
    REQUIRE(session->spawn_report()->entries.size() == 1);
    REQUIRE(session->spawn_report()->entries[0].status == JCSpawnSinkStatus::spawned);
    REQUIRE(session->spawn_report()->spawned == 1);
    REQUIRE(session->world_commands() != nullptr);
    REQUIRE(session->world_commands()->counts().spawns == 1);

    // Firing the deferred spawn's trigger token through the session feeds the
    // VM, which emits the spawn command; the sink realizes it.
    REQUIRE(session->process_token(make_token("go")).has_value());
    REQUIRE(session->entity_registry().size() == 2);
    REQUIRE(session->spawn_report()->entries.size() == 2);
    REQUIRE(session->spawn_report()->entries[1].status == JCSpawnSinkStatus::spawned);
    REQUIRE(session->world_commands()->counts().spawns == 2);
}

// --- W0.1 mission VM ordering ------------------------------------------------------------

TEST_CASE("game session: a realized agent spawn seeds its damageable profile") {
    // W6.3: phase 8 reads the decoded agent prototype of a newly realized
    // spawn: max health 0x721305f0 (100 in the synthetic fixture) and the
    // death token string 0xa0cc3516 split on whitespace, stored on the
    // registry record.
    JCInMemoryAssetResolver resolver = make_resolver();
    auto session = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*session);
    REQUIRE(session->entity_registry().size() == 1);
    REQUIRE(session->step(pattern_frame(0)).has_value());
    const auto record = session->entity_registry().lookup(0);
    REQUIRE(record.has_value());
    CHECK(record->damage.health.max == Approx(100.0f));
    CHECK(record->damage.health.current == Approx(100.0f));
    REQUIRE(record->damage.death_tokens.size() == 2);
    CHECK(record->damage.death_tokens[0] == "hero_killed");
    CHECK(record->damage.death_tokens[1] == "obj_done");
}

TEST_CASE("game session: mission VM advance fires timers in order") {
    auto session = create_playing_session(make_timer_definition());

    // The objective is added by its add token (rows are created on first add).
    REQUIRE(session->process_token(make_token("obj_add")).has_value());
    REQUIRE(session->mission()->objectives().size() == 1);
    REQUIRE(session->mission()->objectives()[0].status == MissionObjectiveStatus::active);

    // The listen token starts the timer: deadline = tick 0 + llround(0.5*120) = 60.
    REQUIRE(session->process_token(make_token("start")).has_value());
    REQUIRE(session->mission()->timers()[0].started);
    REQUIRE_FALSE(session->mission()->timers()[0].fired);

    // 59 steps: mission tick 59 < 60 — the objective is still active.
    for (std::uint64_t i = 0; i < 59; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    REQUIRE(session->mission()->objectives()[0].status == MissionObjectiveStatus::active);
    REQUIRE_FALSE(session->mission()->timers()[0].fired);

    // Step 60: the timer fires "fin" inside advance(); the objective completes.
    REQUIRE(session->step(pattern_frame(59)).has_value());
    REQUIRE(session->mission()->timers()[0].fired);
    REQUIRE(session->mission()->objectives()[0].status == MissionObjectiveStatus::completed);
}

TEST_CASE("game session: trigger volume fires on entry and drives the relay chain") {
    auto session = create_playing_session(make_trigger_definition());
    REQUIRE(session->process_token(make_token("obj_add")).has_value());

    // The player spawns inside the volume centred on the origin (half-extent
    // 5 m). Phase 2 samples triggers at the player position: the first
    // outside->inside transition fires the trigger -> relay -> objective.
    REQUIRE(session->step(pattern_frame(0)).has_value());
    REQUIRE(session->mission()->triggers()[0].inside);
    REQUIRE(session->mission()->triggers()[0].enabled);
    REQUIRE(session->mission()->relays()[0].out_fired);
    REQUIRE(session->mission()->objectives()[0].status == MissionObjectiveStatus::completed);
}

// --- W5.4 sequencer wiring --------------------------------------------------------------

TEST_CASE("game session: a mission sequence fires at its decoded tick and the end hook "
          "closes the VM start flag") {
    auto session = create_playing_session(make_sequence_definition());
    auto twin = create_playing_session(make_sequence_definition());
    const std::vector<std::uint8_t> bytes = synthetic_sequence_bytes();
    REQUIRE(session->register_sequence("synthetic.seq", bytes_span(bytes)).has_value());
    // The twin runs the SAME mission without a registered timeline: its VM
    // state must stay identical (the player never writes back).
    JCGameSnapshot last{};

    for (int i = 0; i < 130; ++i) {
        auto stepped = session->step(pattern_frame(static_cast<std::uint64_t>(i)));
        auto other = twin->step(pattern_frame(static_cast<std::uint64_t>(i)));
        REQUIRE(stepped.has_value());
        REQUIRE(other.has_value());
        last = stepped.value();
        // W5.5 end hook closes the one-way started flag: until the timeline
        // ends both runs match; afterwards the timeline run holds the end
        // latch (started=false, finished=true) while the twin, which never
        // advanced a timeline, is still "started".
        if (session->mission()->sequencers()[0].finished) {
            CHECK_FALSE(session->mission()->sequencers()[0].started);
            CHECK(twin->mission()->sequencers()[0].started);
            CHECK_FALSE(twin->mission()->sequencers()[0].finished);
        } else {
            REQUIRE(session->mission()->state_hash() == twin->mission()->state_hash());
        }
        if (i == 0) {
            // The trigger fires in phase 2, the relay starts the sequencer and
            // the player advances the same tick: entry @0 (the fade) is due.
            REQUIRE(session->mission()->sequencers()[0].started);
            CHECK(stepped.value().sequencer_active);
            CHECK(stepped.value().sequencer_entry_index == 1);
            CHECK(stepped.value().sequencer_tick == 1);
            CHECK(stepped.value().sequencer_fade);
            CHECK_FALSE(stepped.value().sequencer_camera);
            CHECK_FALSE(other.value().sequencer_active);
        }
        if (i == 29) { // tick 30: half of the 0.5 s fade that started at 0
            CHECK(stepped.value().sequencer_fade);
            CHECK(stepped.value().sequencer_fade_to_black);
            CHECK(std::abs(stepped.value().sequencer_fade_alpha - 0.5f) < 0.0001f);
        }
        if (i == 59) { // tick 60: the camera entry is emitted exactly at 0.5 s
            CHECK(stepped.value().sequencer_entry_index == 2);
            CHECK(stepped.value().sequencer_camera);
            CHECK(stepped.value().sequencer_camera_name == "Movie Camera");
        }
        if (i == 119) { // tick 120: the send-event action is emitted and recorded
            CHECK(stepped.value().sequencer_entry_index == 3);
            CHECK(stepped.value().sequencer_actions == 1);
        }
    }
    // Tick 121 passed the sequence end: the presentation is inactive again
    // and the W5.5 end hook latched the VM row as finished (the twin never
    // advanced a timeline, so its row stays started).
    CHECK_FALSE(last.sequencer_active);
    CHECK(session->mission()->sequencers()[0].finished);
    CHECK_FALSE(session->mission()->sequencers()[0].started);
    CHECK(twin->mission()->sequencers()[0].started);
}

TEST_CASE("game session: sequencer state joins the hash tail only while active") {
    const std::vector<std::uint8_t> bytes = synthetic_sequence_bytes();
    auto first = create_playing_session(make_sequence_definition());
    auto second = create_playing_session(make_sequence_definition());
    REQUIRE(first->register_sequence("synthetic.seq", bytes_span(bytes)).has_value());
    REQUIRE(second->register_sequence("synthetic.seq", bytes_span(bytes)).has_value());
    std::uint64_t active_hash = 0;
    for (int i = 0; i < 130; ++i) {
        auto a = first->step(pattern_frame(static_cast<std::uint64_t>(i)));
        auto b = second->step(pattern_frame(static_cast<std::uint64_t>(i)));
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        REQUIRE(a.value() == b.value()); // full snapshot equality incl. hash
        if (i == 0) {
            active_hash = first->state_hash();
        }
    }
    REQUIRE(active_hash != 0);
    // A third identical session without a timeline: the sequencer TAIL is
    // appended only while active, but the W5.5 end hook leaves the VM end
    // latch on the timeline run (the no-timeline run stays started), so the
    // overall session hashes intentionally diverge after the end.
    auto plain = create_playing_session(make_sequence_definition());
    for (int i = 0; i < 130; ++i) {
        REQUIRE(plain->step(pattern_frame(static_cast<std::uint64_t>(i))).has_value());
    }
    CHECK(first->mission()->sequencers()[0].finished);
    CHECK(plain->mission()->sequencers()[0].started);

    // Replay determinism: a fresh session reproduces the active hash exactly.
    auto replay = create_playing_session(make_sequence_definition());
    REQUIRE(replay->register_sequence("synthetic.seq", bytes_span(bytes)).has_value());
    REQUIRE(replay->step(pattern_frame(0)).has_value());
    CHECK(replay->state_hash() == active_hash);
}

// --- W0.6 state machine --------------------------------------------------------------------

TEST_CASE(
    "game session: flow state machine accepts the documented transitions and rejects the rest") {
    struct Edge {
        JCGameFlowState from;
        JCGameEvent event;
        JCGameFlowState to;
    };
    const Edge edges[] = {
        {JCGameFlowState::Boot, JCGameEvent::boot_complete, JCGameFlowState::FrontEnd},
        {JCGameFlowState::FrontEnd, JCGameEvent::start_loading, JCGameFlowState::Loading},
        {JCGameFlowState::Loading, JCGameEvent::loading_complete, JCGameFlowState::Playing},
        {JCGameFlowState::Playing, JCGameEvent::mission_complete, JCGameFlowState::Complete},
        {JCGameFlowState::Playing, JCGameEvent::mission_failed, JCGameFlowState::Failed},
        {JCGameFlowState::Complete, JCGameEvent::to_front_end, JCGameFlowState::FrontEnd},
        {JCGameFlowState::Failed, JCGameEvent::to_front_end, JCGameFlowState::FrontEnd},
    };

    // Exhaustive: every state x event pair is either a documented edge (the
    // pure function returns the target state) or rejected (invalid_argument).
    for (int s = 0; s <= 5; ++s) {
        for (int e = 0; e <= 5; ++e) {
            const auto state = static_cast<JCGameFlowState>(s);
            const auto event = static_cast<JCGameEvent>(e);
            const auto result = jc_game_flow_transition(state, event);
            const Edge *edge = nullptr;
            for (const Edge &candidate : edges) {
                if (candidate.from == state && candidate.event == event) {
                    edge = &candidate;
                }
            }
            if (edge != nullptr) {
                REQUIRE(result.has_value());
                REQUIRE(result.value() == edge->to);
            } else {
                REQUIRE_FALSE(result.has_value());
                REQUIRE(result.error().code == JCErrorCode::invalid_argument);
            }
        }
    }

    // Canonical names for every enumerator + the out-of-range fallback.
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::Boot)) == "boot");
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::FrontEnd)) == "front_end");
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::Loading)) == "loading");
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::Playing)) == "playing");
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::Complete)) == "complete");
    REQUIRE(std::string(jc_game_flow_state_name(JCGameFlowState::Failed)) == "failed");
    REQUIRE(std::string(jc_game_flow_state_name(static_cast<JCGameFlowState>(99))) == "unknown");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::boot_complete)) == "boot_complete");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::start_loading)) == "start_loading");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::loading_complete)) == "loading_complete");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::mission_complete)) == "mission_complete");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::mission_failed)) == "mission_failed");
    REQUIRE(std::string(jc_game_event_name(JCGameEvent::to_front_end)) == "to_front_end");
    REQUIRE(std::string(jc_game_event_name(static_cast<JCGameEvent>(99))) == "unknown");

    // The session applies the same machine and refuses invalid events
    // without changing state.
    auto session = create_session();
    REQUIRE(session->flow_state() == JCGameFlowState::Boot);
    REQUIRE_FALSE(session->transition(JCGameEvent::mission_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Boot);
    REQUIRE(session->transition(JCGameEvent::boot_complete).value() == JCGameFlowState::FrontEnd);
    REQUIRE(session->flow_state() == JCGameFlowState::FrontEnd);
}

TEST_CASE("game session: allowed-inputs table gates simulation input") {
    // Playing with no blocking sub-state: every known action is allowed.
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstateNone) ==
            kJCGameAllInputActions);
    // Every blocking sub-state (and their combination) consumes everything.
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstateFmv) == 0);
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstatePaused) == 0);
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstateSaveLoadModal) == 0);
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstateAll) == 0);
    // Every other state consumes everything, sub-states or not.
    const JCGameFlowState other[] = {JCGameFlowState::Boot, JCGameFlowState::FrontEnd,
                                     JCGameFlowState::Loading, JCGameFlowState::Complete,
                                     JCGameFlowState::Failed};
    for (JCGameFlowState state : other) {
        REQUIRE(jc_game_allowed_actions(state, kJCGameSubstateNone) == 0);
        REQUIRE(jc_game_allowed_actions(state, kJCGameSubstateAll) == 0);
    }
    // Unknown sub-state bits block nothing (documented).
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, 0x80) == kJCGameAllInputActions);

    // Frame filtering: Playing passes actions + axes; blocking states zero both.
    JCInputFrame frame;
    frame.actions =
        kJCInputActionJump | kJCInputActionRun | kJCInputActionCrouch | kJCInputActionAttack;
    frame.move_x = 100;
    frame.move_z = -50;
    frame.look_pitch = 10;
    frame.look_yaw = -10;
    const JCInputFrame playing = jc_game_filter_frame(JCGameFlowState::Playing, 0, frame);
    REQUIRE(playing.actions == frame.actions);
    REQUIRE(playing.move_x == frame.move_x);
    REQUIRE(playing.move_z == frame.move_z);
    REQUIRE(playing.look_pitch == frame.look_pitch);
    REQUIRE(playing.look_yaw == frame.look_yaw);
    const JCInputFrame paused =
        jc_game_filter_frame(JCGameFlowState::Playing, kJCGameSubstatePaused, frame);
    REQUIRE(paused.actions == 0);
    REQUIRE(paused.move_x == 0);
    REQUIRE(paused.move_z == 0);
    REQUIRE(paused.look_pitch == 0);
    REQUIRE(paused.look_yaw == 0);
    const JCInputFrame menu = jc_game_filter_frame(JCGameFlowState::FrontEnd, 0, frame);
    REQUIRE(menu.actions == 0);
    REQUIRE(menu.move_x == 0);

    // Session integration: paused consumes the move input; unpaused runs.
    auto session = create_playing_session_no_mission();
    add_ground_box(*session);
    session->set_substates(kJCGameSubstatePaused);
    const auto before = session->player_state().position;
    JCInputFrame move;
    move.move_x = 127;
    move.move_z = 127;
    for (int i = 0; i < 24; ++i) {
        REQUIRE(session->step(move).has_value());
    }
    REQUIRE(session->player_state().position == before); // no motion while paused
    session->set_substates(kJCGameSubstateNone);
    for (int i = 0; i < 24; ++i) {
        REQUIRE(session->step(move).has_value());
    }
    REQUIRE(session->player_state().position != before); // moves once unpaused
}

// --- W0.1/W0.6 checkpoint servicing --------------------------------------------------------

TEST_CASE("game session: checkpoint requests service at the right tick") {
    JCCheckpointServicePolicy policy;
    policy.delayed_delay_ticks = 2;
    auto made = JCGameSession::create(0.0f, 0.0f, 0.0f, policy);
    REQUIRE(made.has_value());
    auto session = std::move(made.value());
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());

    // The capture set is validated eagerly: a duplicate identity is rejected
    // and the previous set is kept; the valid set is stored.
    JCStateRecordSet invalid = make_capture();
    JCStateRecord duplicate = invalid[0];
    invalid.push_back(duplicate);
    REQUIRE_FALSE(session->set_checkpoint_capture(invalid).has_value());
    const JCStateRecordSet capture = make_capture();
    REQUIRE(session->set_checkpoint_capture(capture).has_value());
    auto serialized = jc_serialize_state_records(capture);
    REQUIRE(serialized.has_value());

    // Step to tick 5.
    for (std::uint64_t i = 0; i < 5; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    REQUIRE(session->tick() == 5);

    // An immediate request at tick 5 services on the step ending at tick 6.
    JCCheckpointRequest immediate;
    immediate.checkpoint_id = 1;
    immediate.tick = 5;
    immediate.kind = JCCheckpointRequestKind::immediate;
    REQUIRE(session->submit_checkpoint_request(immediate).has_value());
    REQUIRE(session->step(pattern_frame(5)).has_value());
    const JCServicedCheckpoint *served = session->checkpoint_service().find_checkpoint(1);
    REQUIRE(served != nullptr);
    REQUIRE(served->request_tick == 5);
    REQUIRE(served->served_tick == 6);
    REQUIRE(served->kind == JCCheckpointRequestKind::immediate);
    REQUIRE(served->blob == serialized.value());
    REQUIRE(session->diagnostics().snapshot().checkpoint_bytes > 0);

    // A delayed request at tick 6 (policy delay 2) services at tick 8, not 7.
    JCCheckpointRequest delayed;
    delayed.checkpoint_id = 2;
    delayed.tick = 6;
    delayed.kind = JCCheckpointRequestKind::delayed;
    REQUIRE(session->submit_checkpoint_request(delayed).has_value());
    REQUIRE(session->step(pattern_frame(6)).has_value()); // tick 7
    REQUIRE(session->checkpoint_service().find_checkpoint(2) == nullptr);
    REQUIRE(session->checkpoint_service().pending_count() == 1);
    REQUIRE(session->step(pattern_frame(7)).has_value()); // tick 8
    served = session->checkpoint_service().find_checkpoint(2);
    REQUIRE(served != nullptr);
    REQUIRE(served->request_tick == 6);
    REQUIRE(served->served_tick == 8);
    REQUIRE(served->kind == JCCheckpointRequestKind::delayed);
    REQUIRE(session->checkpoint_service().pending_count() == 0);
}

TEST_CASE("game session: a VM checkpoint request token reaches the checkpoint service") {
    // W5.3 end to end: the VM's memorysave token emits capture_checkpoint,
    // the session drains it through the consumer, bridges it in phase 8 and
    // services it in phase 10.
    JCInMemoryAssetResolver resolver = make_resolver();
    auto session = create_playing_session(make_spawn_definition(), &resolver);
    REQUIRE(session->set_checkpoint_capture(make_capture()).has_value());

    MissionToken token;
    token.text = "memorysave";
    const auto drained = session->process_token(token);
    REQUIRE(drained.has_value());
    REQUIRE(drained.value() == 1); // one capture_checkpoint command

    const auto stepped = session->step(pattern_frame(0));
    REQUIRE(stepped.has_value());
    const JCServicedCheckpoint *served = session->checkpoint_service().find_checkpoint(1);
    REQUIRE(served != nullptr);
    REQUIRE(served->kind == JCCheckpointRequestKind::immediate);
    // The transient flags surface through the phase-12 snapshot too.
    REQUIRE(stepped.value().hud_visible);
}

// --- W0.7 diagnostics -------------------------------------------------------------------------

TEST_CASE("game session: diagnostics counters are deterministic and monotone") {
    JCInMemoryAssetResolver resolver = make_resolver();
    JCPhysicsWorld physics;
    auto session = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*session);
    session->attach_physics_world(&physics);

    // Counters start empty (the mission-start spawn feeds at the first step).
    REQUIRE(session->diagnostics().snapshot().mission_ticks == 0);
    REQUIRE(session->diagnostics().snapshot().physics_steps == 0);
    REQUIRE(session->diagnostics().snapshot().meshes == 0);

    JCDiagnosticsSnapshot at5;
    for (std::uint64_t i = 0; i < 5; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    at5 = session->diagnostics().snapshot();
    REQUIRE(at5.mission_ticks == 5);
    REQUIRE(at5.physics_steps == 5);
    REQUIRE(at5.meshes == 1); // the present spawn realized at mission start
    REQUIRE(at5.mesh_instances == 1);
    REQUIRE(at5.mission_state_hash == session->mission()->state_hash());

    for (std::uint64_t i = 5; i < 10; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    const JCDiagnosticsSnapshot at10 = session->diagnostics().snapshot();
    // Monotone accumulation (counters never decrease).
    REQUIRE(at10.mission_ticks >= at5.mission_ticks);
    REQUIRE(at10.physics_steps >= at5.physics_steps);
    REQUIRE(at10.meshes >= at5.meshes);
    REQUIRE(at10.mesh_instances >= at5.mesh_instances);
    REQUIRE(at10.mission_ticks == 10);
    REQUIRE(at10.physics_steps == 10);

    // Determinism: an identical session (its own physics world) produces
    // identical counters and the identical canonical hash.
    JCPhysicsWorld physics_second;
    auto second = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*second);
    second->attach_physics_world(&physics_second);
    for (std::uint64_t i = 0; i < 10; ++i) {
        REQUIRE(second->step(pattern_frame(i)).has_value());
    }
    REQUIRE(second->diagnostics().snapshot() == at10);
    REQUIRE(second->state_hash() == session->state_hash());
}

// --- W13.2 instrumentation -------------------------------------------------------

TEST_CASE("game session: instrumentation A/B preserves the simulation canonical hash") {
    JCInMemoryAssetResolver resolver = make_resolver();
    JCPhysicsWorld physics_instrumented;
    JCPhysicsWorld physics_plain;
    auto instrumented = create_playing_session(make_spawn_definition(), &resolver);
    auto plain = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*instrumented);
    add_ground_box(*plain);
    instrumented->attach_physics_world(&physics_instrumented);
    plain->attach_physics_world(&physics_plain);
    REQUIRE(instrumented->instrumentation_enabled());
    plain->set_instrumentation_enabled(false);
    REQUIRE_FALSE(plain->instrumentation_enabled());

    for (std::uint64_t i = 0; i < 120; ++i) {
        auto with = instrumented->step(pattern_frame(i));
        auto without = plain->step(pattern_frame(i));
        REQUIRE(with.has_value());
        REQUIRE(without.has_value());
        // The whole snapshot (including its canonical hash) is identical:
        // instrumentation is passive.
        REQUIRE(with.value() == without.value());
        REQUIRE(instrumented->state_hash() == plain->state_hash());
    }

    // The instrumentation blocks differ: the instrumented run recorded work
    // ticks and counters, the plain run recorded nothing.
    REQUIRE(instrumented->diagnostics().phase_ticks(JCDiagnosticPhase::input) == 120);
    REQUIRE(instrumented->diagnostics().phase_ticks(JCDiagnosticPhase::snapshot) == 120);
    REQUIRE(plain->diagnostics().phase_ticks(JCDiagnosticPhase::input) == 0);
    REQUIRE(plain->diagnostics().snapshot() == JCDiagnosticsSnapshot{});
    REQUIRE(instrumented->diagnostics().state_hash() != plain->diagnostics().state_hash());
}

TEST_CASE("game session: one work tick per phase per successful step") {
    auto session = create_playing_session_no_mission();
    add_ground_box(*session);
    for (std::uint64_t i = 0; i < 7; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    // Fixed phase order, one tick per phase per step.
    for (std::size_t index = 0; index < jc_diagnostic_phase_count; ++index) {
        REQUIRE(session->diagnostics().phase_ticks(static_cast<JCDiagnosticPhase>(index)) == 7);
    }
}

TEST_CASE("game session: instrumentation categories move under a synthetic workload") {
    JCInMemoryAssetResolver resolver = make_resolver();
    JCPhysicsWorld physics;
    JCPhysicsBodyDesc body;
    body.shape = JCPhysicsShapeKind::box;
    body.motion = JCPhysicsMotionKind::dynamic;
    body.box_half_extents = {0.5f, 0.5f, 0.5f};
    body.position = {0.0f, 5.0f, 0.0f};
    body.mass = 1.0f;
    REQUIRE(physics.add_body(body).has_value());

    auto session = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*session);
    session->attach_physics_world(&physics);
    for (std::uint64_t i = 0; i < 3; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }

    // The seam-owned categories moved from the real workload: mission ticks,
    // physics steps/bodies, spawn meshes/instances, physics gauge.
    JCDiagnosticsSnapshot snapshot = session->diagnostics().snapshot();
    REQUIRE(snapshot.mission_ticks == 3);
    REQUIRE(snapshot.physics_steps == 3);
    REQUIRE(snapshot.physics_bodies == 1);
    REQUIRE(snapshot.meshes >= 1);
    REQUIRE(snapshot.mesh_instances >= 1);
    REQUIRE(snapshot.physics_active_bodies <= 1);
    // W14.6: the world produces its own island count (one dynamic box = one
    // island per step), so physics_islands moves from the real workload.
    REQUIRE(snapshot.physics_islands == 3);

    const std::uint64_t islands_before_note = snapshot.physics_islands;
    const std::uint64_t simulation_before = session->state_hash();
    const std::uint64_t diagnostics_before = session->diagnostics().state_hash();
    // The SARC/content, movie and batching categories are fed by their own
    // seams through the narrow accessor (a synthetic workload here).
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::archive_reads, 4));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::archive_bytes_read, 4096));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::package_cache_hits, 2));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::package_cache_misses, 1));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::package_cache_bytes, 2048));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::draws, 7));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::triangles, 700));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::physics_islands, 2));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::audio_underruns, 1));
    REQUIRE(session->note_instrumentation(JCDiagnosticCounter::movie_queue_drops, 1));
    snapshot = session->diagnostics().snapshot();
    REQUIRE(snapshot.archive_reads == 4);
    REQUIRE(snapshot.archive_bytes_read == 4096);
    REQUIRE(snapshot.package_cache_hits == 2);
    REQUIRE(snapshot.package_cache_misses == 1);
    REQUIRE(snapshot.package_cache_bytes == 2048);
    REQUIRE(snapshot.draws == 7);
    REQUIRE(snapshot.triangles == 700);
    REQUIRE(snapshot.physics_islands == islands_before_note + 2);
    REQUIRE(snapshot.audio_underruns == 1);
    REQUIRE(snapshot.movie_queue_drops == 1);

    // Instrumentation is passive: the simulation hash never moves, only the
    // diagnostics block hash does.
    REQUIRE(session->state_hash() == simulation_before);
    REQUIRE(session->diagnostics().state_hash() != diagnostics_before);

    // Presentation-only wall time is excluded from both canonical hashes.
    const std::uint64_t diagnostics_with_wall = session->diagnostics().state_hash();
    session->set_phase_wall_ms(JCDiagnosticPhase::physics, 3.5);
    REQUIRE(session->diagnostics()
                .presentation()
                .phase_wall_ms[static_cast<std::size_t>(JCDiagnosticPhase::physics)] == 3.5);
    REQUIRE(session->diagnostics().state_hash() == diagnostics_with_wall);
    REQUIRE(session->state_hash() == simulation_before);

    // Disabled instrumentation: the accessor is a labelled no-op.
    session->set_instrumentation_enabled(false);
    auto muted = session->note_instrumentation(JCDiagnosticCounter::archive_reads, 1);
    REQUIRE(muted);
    REQUIRE(muted.value() == 0);
    REQUIRE(session->diagnostics().snapshot().archive_reads == 4);

    // An unknown counter is rejected and never mutates.
    session->set_instrumentation_enabled(true);
    auto invalid = session->note_instrumentation(static_cast<JCDiagnosticCounter>(200), 1);
    REQUIRE_FALSE(invalid);
    REQUIRE(invalid.error().code == JCErrorCode::invalid_argument);
}

// --- W0.1 mission-less safety + flow gating ---------------------------------------------------

TEST_CASE("game session: stepping without a mission is safe and flow gates step/start") {
    auto session = create_session();
    const JCInputFrame frame = pattern_frame(0);

    // Boot rejects stepping and mission start; nothing changes.
    auto rejected_step = session->step(frame);
    REQUIRE_FALSE(rejected_step.has_value());
    REQUIRE(rejected_step.error().code == JCErrorCode::invalid_argument);
    REQUIRE_FALSE(session->start_mission(MissionDefinition{}).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Boot);

    // The flow reaches Playing without any mission.
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    // Loading rejects stepping.
    REQUIRE_FALSE(session->step(frame).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Playing);

    // Stepping without a mission is safe: no crash, the tick advances.
    JCGameSnapshot last;
    for (std::uint64_t i = 0; i < 10; ++i) {
        auto result = session->step(pattern_frame(i));
        REQUIRE(result.has_value());
        last = result.value();
    }
    REQUIRE(session->tick() == 10);
    REQUIRE_FALSE(last.mission_active);
    REQUIRE(last.actors == 0);
    REQUIRE(last.state_hash != 0);
    REQUIRE(session->mission() == nullptr);
    REQUIRE(session->world_commands() == nullptr);
    REQUIRE(session->spawn_report() == nullptr);
    REQUIRE(session->diagnostics().snapshot().mission_ticks == 0);

    // Mission-only methods refuse without a mission; mission start refuses
    // outside FrontEnd.
    REQUIRE_FALSE(session->process_token(make_token("x")).has_value());
    REQUIRE_FALSE(session->start_mission(MissionDefinition{}).has_value());

    // The full round trip: Playing -> Complete -> FrontEnd.
    REQUIRE(session->transition(JCGameEvent::mission_complete).value() ==
            JCGameFlowState::Complete);
    REQUIRE(session->transition(JCGameEvent::to_front_end).value() == JCGameFlowState::FrontEnd);
}

// --- W0.1 phase 7: attached physics
// ----------------------------------------------------------------

TEST_CASE("game session: attached physics world steps in phase 7") {
    JCPhysicsWorld world;
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.box_half_extents = {0.5f, 0.5f, 0.5f};
    desc.position = {0.0f, 5.0f, 0.0f};
    desc.mass = 1.0f;
    auto handle = world.add_body(desc);
    REQUIRE(handle.has_value());

    auto session = create_playing_session_no_mission();
    session->attach_physics_world(&world);
    for (std::uint64_t i = 0; i < 10; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }

    REQUIRE(world.body_count() == 1);
    REQUIRE(session->diagnostics().snapshot().physics_steps == 10);
    auto transform = world.get_transform(handle.value());
    REQUIRE(transform.has_value());
    // Free fall under the world's -22 m/s^2 gravity over 10 fixed ticks:
    // 5 - 0.5 * 22 * (10/120)^2 ~= 4.92 (integration-order tolerance).
    REQUIRE(transform.value().position[1] < 5.0f);
    REQUIRE(transform.value().position[1] == Approx(4.92f).margin(0.05f));
}

// --- W0.1 attached chunk streamer
// -------------------------------------------------------------------

TEST_CASE("game session: attached chunk streamer advances with the player cell") {
    SyntheticChunkLoader loader;
    JcChunkStreamer streamer(loader, JcChunkStreamerConfig{});
    auto session = create_playing_session_no_mission();
    session->attach_chunk_streamer(&streamer);

    for (std::uint64_t i = 0; i < 30; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    REQUIRE(streamer.tick() == 30);
    REQUIRE(streamer.live_count() >= 1);

    auto snapshot = session->step(pattern_frame(30));
    REQUIRE(snapshot.has_value());
    REQUIRE(snapshot.value().chunk_live == streamer.live_count());
}

// --- W0.1 phase 2: audio completion feeds the mission
// -------------------------------------------------

TEST_CASE("game session: audio completion feeds the mission as input") {
    SyntheticProvider provider;
    provider.add_slot(3, 0, "voice1", 120); // exactly 120 fixed ticks
    JCAudioDirector director(provider);

    // The audio director must be attached BEFORE start_mission (the command
    // realizer is built there).
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    session->attach_audio_director(&director);
    REQUIRE(session->start_mission(make_dialog_definition()).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());

    JCWorldCommandAudioMapping mapping;
    mapping.sound = "voice1";
    mapping.bank_slot = 3;
    mapping.sample_index = 0;
    mapping.bus = JCAudioBus::dialogue; // dialogue completion is mission input
    REQUIRE(session->register_audio_mapping(mapping).has_value());

    // The dialog start token emits play_audio; the command realizer maps it
    // to a bank-slot voice of exactly 120 ticks.
    REQUIRE(session->process_token(make_token("intro")).has_value());
    REQUIRE(director.voice_count() == 1);
    REQUIRE(session->world_commands()->counts().audio == 1);

    // 119 steps: the voice is still playing (end tick 120).
    for (std::uint64_t i = 0; i < 119; ++i) {
        REQUIRE(session->step(pattern_frame(i)).has_value());
    }
    REQUIRE(session->mission()->dialogs()[0].status == MissionDialogStatus::active);

    // Step 120: the director reaps the voice at tick 120; the completion
    // token ("voice1") feeds MissionRuntime::process; the dialog finishes.
    REQUIRE(session->step(pattern_frame(119)).has_value());
    REQUIRE(session->mission()->dialogs()[0].status == MissionDialogStatus::finished);
    REQUIRE(session->diagnostics().snapshot().audio_voices == 1);
}

// --- W0.1 atomicity: non-finite player state
// ----------------------------------------------------------------

TEST_CASE("game session: non-finite player state rejects the step without mutating") {
    auto session = create_playing_session_no_mission();
    add_ground_box(*session);
    REQUIRE(session->step(pattern_frame(0)).has_value());
    REQUIRE(session->tick() == 1);

    JCPlayerState broken = session->player_state();
    broken.position[0] = std::numeric_limits<float>::quiet_NaN();
    session->set_player_state(broken);
    auto rejected = session->step(pattern_frame(1));
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(session->tick() == 1); // the tick does not advance

    // Restoring a finite state makes stepping work again.
    JCPlayerState fixed = session->player_state();
    fixed.position[0] = 0.0f;
    session->set_player_state(fixed);
    REQUIRE(session->step(pattern_frame(1)).has_value());
    REQUIRE(session->tick() == 2);
}

// --- W3.3: the phase-9 animation cursor in the hash + snapshot ---------------

TEST_CASE("game session: the animation cursor advances in phase 9 and joins the canonical hash") {
    auto first = create_playing_session_no_mission();
    auto second = create_playing_session_no_mission();

    // Walk/run/jump/land pattern: identical runs produce identical cursors,
    // snapshots and hashes.
    for (std::uint64_t i = 0; i < 120; ++i) {
        JCInputFrame frame = pattern_frame(i);
        auto r1 = first->step(frame);
        auto r2 = second->step(frame);
        REQUIRE(r1.has_value());
        REQUIRE(r2.has_value());
        const JcAnimCursor c1 = r1.value().anim_cursor;
        const JcAnimCursor c2 = r2.value().anim_cursor;
        REQUIRE(jc_anim_cursor_equal(c1, c2));
        REQUIRE(c1.tick == i + 1);
        REQUIRE(jc_anim_state_name(c1.state) != std::string("unknown"));
    }
    REQUIRE(first->state_hash() == second->state_hash());
    REQUIRE(jc_anim_cursor_equal(first->anim_cursor(), second->anim_cursor()));

    // The cursor is part of the canonical hash: a perturbed stream (one
    // different frame — a walk tick where the pattern idles) diverges the
    // hash.
    auto perturbed = create_playing_session_no_mission();
    for (std::uint64_t i = 0; i < 120; ++i) {
        JCInputFrame frame = pattern_frame(i);
        if (i == 60) {
            frame.move_x = 127;
        }
        REQUIRE(perturbed->step(frame).has_value());
    }
    REQUIRE(perturbed->state_hash() != first->state_hash());
}

TEST_CASE("game session: the animation cursor resets on transitions and reaches states") {
    auto session = create_playing_session_no_mission();
    // A walkable ground box under the spawn (the capsule otherwise falls; the
    // ladder's grounded branch is what this test drives).
    add_ground_box(*session);

    // Grounded idle: the cursor holds Idle and accumulates time.
    JcAnimCursor last;
    for (std::uint64_t i = 0; i < 30; ++i) {
        auto result = session->step(JCInputFrame{});
        REQUIRE(result.has_value());
        last = result.value().anim_cursor;
        REQUIRE(last.state == JcAnimState::Idle);
    }
    CHECK(last.time_in_state == Approx(30.0f / 120.0f).margin(1e-6));

    // A walk stream flips the state and resets the time (the transition tick
    // reads 0, the next accumulate); the tick keeps its fixed cadence.
    for (std::uint64_t i = 0; i < 30; ++i) {
        JCInputFrame frame;
        frame.move_x = 127;
        auto result = session->step(frame);
        REQUIRE(result.has_value());
        last = result.value().anim_cursor;
        REQUIRE(last.state == JcAnimState::Walk);
        REQUIRE(last.time_in_state ==
                Approx(static_cast<float>(i) * kJCCapsuleFixedDt).margin(1e-6));
    }

    // The snapshot carries the same cursor (phase-12 read-only surface).
    const JCGameSnapshot snapshot = session->step(JCInputFrame{}).value();
    CHECK(jc_anim_cursor_equal(snapshot.anim_cursor, session->anim_cursor()));
}

TEST_CASE("game session: checkpoint captures stay byte-identical with the cursor hashed") {
    // The capture set is caller-provided (set_checkpoint_capture), so the
    // cursor reaches a checkpoint through the canonical hash: identical
    // input sequences service identical blobs and hashes (cursor included);
    // a perturbed run diverges. A cursor persistence record kind is a
    // save-system follow-up (documented on game_session.hpp).
    JCInMemoryAssetResolver resolver = make_resolver();
    auto first = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*first);
    REQUIRE(first->set_checkpoint_capture(make_capture()).has_value());
    JCCheckpointRequest request;
    request.checkpoint_id = 1;
    request.tick = 90;
    request.kind = JCCheckpointRequestKind::immediate;
    REQUIRE(first->submit_checkpoint_request(request).has_value());

    auto second = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*second);
    REQUIRE(second->set_checkpoint_capture(make_capture()).has_value());
    REQUIRE(second->submit_checkpoint_request(request).has_value());

    for (std::uint64_t i = 0; i < 120; ++i) {
        JCInputFrame frame = pattern_frame(i);
        REQUIRE(first->step(frame).has_value());
        REQUIRE(second->step(frame).has_value());
    }
    const auto &checkpoints = first->checkpoint_service().checkpoints();
    REQUIRE(checkpoints.size() == 1);
    const auto &second_checkpoints = second->checkpoint_service().checkpoints();
    REQUIRE(second_checkpoints.size() == 1);
    CHECK(checkpoints[0].blob == second_checkpoints[0].blob);
    CHECK(checkpoints[0].state_hash == second_checkpoints[0].state_hash);

    // A perturbed stream (one different frame) diverges the canonical hash.
    auto perturbed = create_playing_session(make_spawn_definition(), &resolver);
    add_ground_box(*perturbed);
    REQUIRE(perturbed->set_checkpoint_capture(make_capture()).has_value());
    REQUIRE(perturbed->submit_checkpoint_request(request).has_value());
    for (std::uint64_t i = 0; i < 120; ++i) {
        JCInputFrame frame = pattern_frame(i);
        if (i == 30) {
            frame.move_z = -127;
        }
        REQUIRE(perturbed->step(frame).has_value());
    }
    REQUIRE(perturbed->state_hash() != first->state_hash());
}

// --- W5.5 mission flow wiring ---------------------------------------------------

namespace {

MissionObject flow_objective(std::size_t index, std::string_view key,
                             std::vector<std::string> add_tokens,
                             std::vector<std::string> complete_tokens,
                             std::optional<MissionVec3> marker = std::nullopt) {
    MissionObject object = make_object(index, "CObjective");
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    object.objective = std::move(fields);
    object.marker = marker;
    return object;
}

MissionObject flow_movie(std::size_t index, std::vector<std::string> play_tokens,
                         std::vector<std::string> stop_tokens,
                         std::vector<std::string> skip_events = {}) {
    MissionObject object = make_object(index, "CGuiFMVObject");
    MissionMovieFields fields;
    fields.play_tokens = std::move(play_tokens);
    fields.stop_tokens = std::move(stop_tokens);
    fields.skip_event_tokens = std::move(skip_events);
    object.movie = std::move(fields);
    return object;
}

MissionCsvTable flow_text() {
    const std::string csv = "#D#obj_1#D#,#D#Meet with Sheldon#D#\n";
    return jc_parse_mission_csv(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(csv.data()), csv.size()));
}

} // namespace

TEST_CASE("game session: mission HUD snapshot carries CSV text, markers and counters") {
    auto session = create_playing_session(make_definition({
        flow_objective(0, "OBJ_1", {"obj_add"}, {"obj_done"}, MissionVec3{7.0f, 8.0f, 9.0f}),
        make_relay_object(1, {"touch"}, {"counter_arm"}),
        [](std::size_t index) {
        MissionObject object = make_object(index, "CGuiCounterObject");
        MissionCounterFields fields;
        fields.target = 1;
        fields.enable_events = {"counter_arm"};
        fields.add_events = {"counter_kill"};
        object.counter = std::move(fields);
        object.display = "Assault_2";
        return object;
    }(2),
    }));
    session->set_mission_text(flow_text());

    REQUIRE(session->process_token(make_token("obj_add")).has_value());
    REQUIRE(session->process_token(make_token("touch")).has_value());
    REQUIRE(session->process_token(make_token("counter_kill")).has_value());
    auto stepped = session->step(pattern_frame(0));
    REQUIRE(stepped.has_value());

    const MissionHudState &hud = stepped.value().mission_hud;
    REQUIRE(hud.mission_active);
    REQUIRE(hud.objectives.size() == 1);
    CHECK(hud.objectives[0].key == "OBJ_1");
    CHECK(hud.objectives[0].text == "Meet with Sheldon");
    CHECK(hud.objectives[0].text_localized);
    REQUIRE(hud.markers.size() == 1);
    CHECK(hud.markers[0].position.x == 7.0f);
    CHECK(hud.markers[0].position.y == 8.0f);
    CHECK(hud.markers[0].position.z == 9.0f);
    REQUIRE(hud.counters.size() == 1);
    CHECK(hud.counters[0].name == "Assault_2");
    CHECK(hud.counters[0].count == 1);
    CHECK(hud.counters[0].completed);
    CHECK(hud.outcome == MissionOutcome::playing);
    CHECK_FALSE(hud.mission_complete);
}

TEST_CASE("game session: mission flow completes after the outro movie and fails on gameover") {
    auto session = create_playing_session(make_definition({
        flow_movie(0, {"mv_play"}, {"mv_stop"}),
    }));
    REQUIRE(session->process_token(make_token("mv_play")).has_value());
    session->request_mission_complete();
    CHECK(session->mission_flow()->outcome() == MissionOutcome::outro);
    REQUIRE(session->process_token(make_token("mv_stop")).has_value());
    CHECK(session->mission_flow()->outcome() == MissionOutcome::complete);
    CHECK(session->mission_flow()->mission_complete());
    auto stepped = session->step(pattern_frame(0));
    REQUIRE(stepped.has_value());
    CHECK(stepped.value().mission_hud.mission_complete);
    CHECK(stepped.value().mission_hud.outcome == MissionOutcome::complete);

    // Failure path: the engine-produced gameover token fails the mission.
    auto failing = create_playing_session(make_definition({
        flow_objective(0, "OBJ", {"add"}, {"done"}),
    }));
    REQUIRE(failing->process_token(make_token("gameover")).has_value());
    CHECK(failing->mission_flow()->outcome() == MissionOutcome::failed);
    CHECK(failing->mission_flow()->failure_reason() == "gameover");
    auto failed_step = failing->step(pattern_frame(0));
    REQUIRE(failed_step.has_value());
    CHECK(failed_step.value().mission_hud.outcome == MissionOutcome::failed);
    CHECK_FALSE(failed_step.value().mission_hud.mission_complete);
    // Terminal: completing objectives afterwards never flips it.
    REQUIRE(failing->process_token(make_token("add")).has_value());
    REQUIRE(failing->process_token(make_token("done")).has_value());
    CHECK(failing->mission_flow()->outcome() == MissionOutcome::failed);
}

TEST_CASE("game session: finish_playing_movie feeds the authored end token") {
    // W11.1: the FMV layer reports the end; the session (mission owner) feeds
    // the VM token. Natural end -> stop list, skip input -> skip-event list.
    auto session = create_playing_session(make_definition({
        flow_movie(0, {"mv_play"}, {"mv_stop"}, {"mv_skip"}),
    }));
    REQUIRE(session->process_token(make_token("mv_play")).has_value());
    CHECK(session->mission()->movies().front().playing);

    const auto natural = session->finish_playing_movie(false);
    REQUIRE(natural.has_value());
    CHECK(natural.value().found);
    CHECK_FALSE(natural.value().skipped);
    CHECK(natural.value().token.text == "mv_stop");
    CHECK(natural.value().commands.size() == 1U);
    CHECK_FALSE(session->mission()->movies().front().playing);
    CHECK(session->mission_flow()->hud(*session->mission(), MissionCsvTable{}).movies_finished ==
          1U);

    // Skip input on a replay uses the skip-event token.
    REQUIRE(session->process_token(make_token("mv_play")).has_value());
    const auto skipped = session->finish_playing_movie(true);
    REQUIRE(skipped.has_value());
    CHECK(skipped.value().found);
    CHECK(skipped.value().skipped);
    CHECK(skipped.value().token.text == "mv_skip");

    // Idempotent when nothing plays; an error without a mission.
    const auto again = session->finish_playing_movie(true);
    REQUIRE(again.has_value());
    CHECK_FALSE(again.value().found);
    auto bare = create_session();
    CHECK_FALSE(bare->finish_playing_movie(true).has_value());
}

TEST_CASE("game session: a serviced checkpoint carries the mission flow and restores mid-mission") {
    auto session = create_playing_session(make_definition({
        flow_objective(0, "OBJ_1", {"add"}, {"done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
    }));
    session->set_mission_text(flow_text());
    REQUIRE(session->process_token(make_token("add")).has_value());

    // A decoded checkpoint request token services on the next fixed step; the
    // capture set carries the live mission-flow record automatically.
    REQUIRE(session->process_token(make_token("memorysave")).has_value());
    REQUIRE(session->step(pattern_frame(0)).has_value());
    // The serviced state is the post-step VM state (phase 2 advanced the
    // clock): take the reference AFTER the step, before any further token.
    const std::uint64_t captured_vm = session->mission()->state_hash();
    const MissionHudState captured_hud =
        session->mission_flow()->hud(*session->mission(), session->mission_text());
    const auto &checkpoints = session->checkpoint_service().checkpoints();
    REQUIRE(checkpoints.size() == 1);
    const std::vector<JCStateRecord> records =
        jc_deserialize_state_records(checkpoints[0].blob).value();
    std::size_t mission_flow_records = 0;
    std::vector<std::uint8_t> stored_blob;
    for (const JCStateRecord &record : records) {
        if (record.kind == JCRecordKind::mission_flow) {
            ++mission_flow_records;
            const auto *payload = std::get_if<JCMissionFlowRecord>(&record.payload);
            REQUIRE(payload != nullptr);
            stored_blob.assign(payload->bytes.begin(), payload->bytes.end());
        }
    }
    CHECK(mission_flow_records == 1);

    // Move past the checkpoint, then restore it.
    REQUIRE(session->process_token(make_token("done")).has_value());
    REQUIRE(session->mission()->state_hash() != captured_vm);
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    // Diagnostic: the stored blob is a well-formed JCMF header.
    REQUIRE(stored_blob.size() == kJCMissionCheckpointBlobBytes);
    CHECK(stored_blob[0] == 'J');
    CHECK(stored_blob[1] == 'C');
    CHECK(stored_blob[2] == 'M');
    CHECK(stored_blob[3] == 'F');
    const auto restored = session->restore_checkpoint(checkpoints[0].checkpoint_id, gate);
    INFO((restored.has_value() ? std::string() : restored.error().reason));
    REQUIRE(restored.has_value());
    CHECK(session->mission()->state_hash() == captured_vm);
    CHECK(session->mission_flow()->hud(*session->mission(), session->mission_text()) ==
          captured_hud);
    CHECK(session->mission_flow()->outcome() == MissionOutcome::playing);

    // The restored run continues exactly like a replay driven to the same point.
    auto replay = create_playing_session(make_definition({
        flow_objective(0, "OBJ_1", {"add"}, {"done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
    }));
    REQUIRE(replay->process_token(make_token("add")).has_value());
    REQUIRE(replay->process_token(make_token("memorysave")).has_value());
    REQUIRE(replay->step(pattern_frame(0)).has_value());
    REQUIRE(replay->process_token(make_token("done")).has_value());
    REQUIRE(session->process_token(make_token("done")).has_value());
    CHECK(session->mission()->state_hash() == replay->mission()->state_hash());
    CHECK(session->mission_flow()->state_hash() == replay->mission_flow()->state_hash());
}

// --- W5.6 world-command side effects -----------------------------------------

namespace {

MissionObject make_visibility_object(std::size_t index, std::string display,
                                     std::vector<std::string> hide, std::vector<std::string> show) {
    MissionObject object = make_object(index, "CDamageableObject");
    object.display = std::move(display);
    MissionActorVisibilityFields fields;
    fields.hide_tokens = std::move(hide);
    fields.visibility_tokens = std::move(show);
    object.actor_visibility = std::move(fields);
    return object;
}

MissionObject make_teleport_object(std::size_t index, std::vector<std::string> events,
                                   MissionVec3 position) {
    MissionObject object = make_object(index, "CTeleport");
    MissionTeleportFields fields;
    fields.event_tokens = std::move(events);
    fields.enabled = true;
    fields.has_transform = true;
    fields.position = position;
    MissionTransform transform;
    transform.values[0] = 1.0f;
    transform.values[4] = 1.0f;
    transform.values[8] = 1.0f;
    transform.values[9] = position.x;
    transform.values[10] = position.y;
    transform.values[11] = position.z;
    transform.position = position;
    object.transform = transform;
    object.teleport = std::move(fields);
    return object;
}

MissionObject make_movie_seam_object(std::size_t index, std::vector<std::string> play,
                                     std::vector<std::string> stop) {
    MissionObject object = make_object(index, "CGuiFMVObject");
    MissionMovieFields fields;
    fields.play_tokens = std::move(play);
    fields.stop_tokens = std::move(stop);
    object.movie = std::move(fields);
    return object;
}

MissionObject make_icon_object(std::size_t index, std::vector<std::string> show,
                               std::vector<std::string> hide) {
    MissionObject object = make_object(index, "CActionIcon");
    MissionActionIconFields fields;
    fields.show_tokens = std::move(show);
    fields.hide_tokens = std::move(hide);
    object.action_icon = std::move(fields);
    return object;
}

MissionObject make_music_seam_object(std::size_t index, std::string asset,
                                     std::vector<std::string> start,
                                     std::vector<std::string> stop) {
    MissionObject object = make_object(index, "CMusicObject");
    MissionMusicFields fields;
    fields.asset = std::move(asset);
    fields.start_tokens = std::move(start);
    fields.stop_switch_tokens = std::move(stop);
    object.music = std::move(fields);
    return object;
}

// One complete W5.6 run: the snapshot after the stream, the canonical session
// hash and the registry hash (determinism compares whole runs).
struct W56Run {
    JCGameSnapshot snapshot;
    std::uint64_t state_hash = 0;
    std::uint64_t registry_hash = 0;
    std::size_t checkpoints = 0;
    bool operator==(const W56Run &other) const {
        return snapshot == other.snapshot && state_hash == other.state_hash &&
               registry_hash == other.registry_hash && checkpoints == other.checkpoints;
    }
};

W56Run run_w56_stream() {
    SyntheticProvider provider;
    provider.add_slot(10, 0, "voice1", 120);
    provider.add_slot(11, 0, "track_a", 240);
    JCAudioDirector director(provider);
    JCInMemoryAssetResolver resolver = make_resolver();

    MissionObject spawn = make_spawn_object(0, "HERO.EE", {});
    spawn.spawn->destroy_tokens = {"hero_destroyed"};
    spawn.spawn->killed_tokens = {"hero_killed"};
    MissionDefinition definition = make_definition({
        std::move(spawn),
        make_visibility_object(1, "HERO.EE", {"hero_hide"}, {"hero_show"}),
        make_teleport_object(2, {"tp_player"}, MissionVec3{12.0f, 4.0f, -6.0f}),
        make_movie_seam_object(3, {"fmv_play"}, {"fmv_stop"}),
        make_icon_object(4, {"icon_show"}, {"icon_hide"}),
        make_music_seam_object(5, "track_a", {"music_start"}, {"track_a"}),
        make_dialog_object(6, "voice1", {"dialog_intro"}, {"voice1"}),
    });

    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    session->attach_audio_director(&director);
    session->attach_asset_resolver(resolver);
    REQUIRE(session->start_mission(std::move(definition)).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    add_ground_box(*session);
    REQUIRE(session->entity_registry().size() == 1); // present spawn realized

    JCWorldCommandAudioMapping voice_mapping;
    voice_mapping.sound = "voice1";
    voice_mapping.bank_slot = 10;
    voice_mapping.bus = JCAudioBus::dialogue;
    REQUIRE(session->register_audio_mapping(voice_mapping).has_value());
    JCWorldCommandAudioMapping music_mapping;
    music_mapping.sound = "track_a";
    music_mapping.bank_slot = 11;
    music_mapping.bus = JCAudioBus::sfx; // the music family forces the Music bus
    REQUIRE(session->register_audio_mapping(music_mapping).has_value());
    REQUIRE(session->set_checkpoint_capture(make_capture()).has_value());

    auto feed_and_step = [&session](const std::string &token) {
        REQUIRE(session->process_token(make_token(token)).has_value());
        auto stepped = session->step(JCInputFrame{});
        REQUIRE(stepped.has_value());
        return stepped.value();
    };

    // enable_actor: subject match disables, then re-enables the spawned actor.
    JCGameSnapshot snapshot = feed_and_step("hero_hide");
    CHECK_FALSE(session->entity_registry().lookup(0)->enabled);
    CHECK(snapshot.actors_disabled == 1);
    CHECK(snapshot.enable_actor_applied == 1);
    CHECK(snapshot.enable_actor_unresolved == 0);
    snapshot = feed_and_step("hero_show");
    CHECK(session->entity_registry().lookup(0)->enabled);
    CHECK(snapshot.actors_disabled == 0);
    CHECK(snapshot.enable_actor_applied == 2);
    // Spawn destroy: source object is the spawn index -> direct resolution.
    snapshot = feed_and_step("hero_destroyed");
    CHECK_FALSE(session->entity_registry().lookup(0)->enabled);
    CHECK(snapshot.actors_disabled == 1);
    // An actor request with no registry match is counted, never dropped.
    snapshot = feed_and_step("hero_killed_endless"); // unknown token: no command
    CHECK(snapshot.enable_actor_unresolved == 0);    // nothing emitted
    snapshot = feed_and_step("hero_show");

    // Teleport: the CTeleport position moves the player with spawn semantics.
    snapshot = feed_and_step("tp_player");
    CHECK(snapshot.player.position[0] == 12.0f);
    CHECK(snapshot.player.position[2] == -6.0f);
    CHECK(snapshot.player.position[1] > 4.0f); // feet at 4 + capsule offset
    CHECK(snapshot.player.velocity[0] == 0.0f);
    CHECK(snapshot.player.grounded);

    // FMV seam: play flag + label, then a stop that keeps the label.
    snapshot = feed_and_step("fmv_play");
    CHECK(snapshot.movie_playing);
    CHECK(snapshot.movie_subject == "fmv_play");
    CHECK(snapshot.movie_queue == 1);
    snapshot = feed_and_step("fmv_stop");
    CHECK_FALSE(snapshot.movie_playing);
    CHECK(snapshot.movie_subject == "fmv_play");
    CHECK(snapshot.movie_queue == 2);

    // HUD flags: show asserts visible + the subject; hide clears visibility.
    snapshot = feed_and_step("icon_show");
    CHECK(snapshot.hud_visible);
    CHECK(snapshot.hud_subject == "icon_show");
    snapshot = feed_and_step("icon_hide");
    CHECK_FALSE(snapshot.hud_visible);

    // Music: start routes to the Music bus, stop retires the tracked voice.
    snapshot = feed_and_step("music_start");
    bool music_voice = false;
    for (const JCAudioVoice &voice : director.voices()) {
        music_voice = music_voice || voice.bus == JCAudioBus::music;
    }
    CHECK(music_voice);
    snapshot = feed_and_step("track_a");
    for (const JCAudioVoice &voice : director.voices()) {
        CHECK(voice.bus != JCAudioBus::music);
    }

    // Audio: the dialog line becomes a dialogue-bus voice.
    snapshot = feed_and_step("dialog_intro");
    bool dialogue_voice = false;
    for (const JCAudioVoice &voice : director.voices()) {
        dialogue_voice = dialogue_voice || voice.bus == JCAudioBus::dialogue;
    }
    CHECK(dialogue_voice);

    // Invulnerability / blindness: session flags in the snapshot (effects on
    // damage are W6).
    snapshot = feed_and_step("invulnerable_rico");
    CHECK_FALSE(snapshot.rico_vulnerable);
    snapshot = feed_and_step("ai_blind_all");
    CHECK_FALSE(snapshot.ai_sighted);

    // Checkpoint: the command reaches the checkpoint service and is serviced.
    snapshot = feed_and_step("memorysave");
    CHECK(session->checkpoint_service().checkpoints().size() == 1);
    CHECK(snapshot.checkpoints_served == 1);

    W56Run run;
    run.snapshot = snapshot;
    run.state_hash = session->state_hash();
    run.registry_hash = session->entity_registry().state_hash();
    run.checkpoints = session->checkpoint_service().checkpoints().size();
    return run;
}

} // namespace

TEST_CASE("game session: W5.6 command stream applies every effect family and is deterministic") {
    const W56Run first = run_w56_stream();
    const W56Run second = run_w56_stream();
    // Determinism gate: two identical runs are byte-identical in snapshot,
    // canonical session hash and registry hash.
    CHECK(first.state_hash == second.state_hash);
    CHECK(first.registry_hash == second.registry_hash);
    CHECK(first == second);
    CHECK(first.state_hash != 0);
}

TEST_CASE("game session: vehicle teleport moves the registry actor, not the player") {
    SyntheticProvider provider;
    JCAudioDirector director(provider);
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    session->attach_audio_director(&director);
    REQUIRE(session->start_mission(make_definition({})).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    add_ground_box(*session);

    // A registered vehicle slot (the spawn path does not need an asset here:
    // the registry is the identity authority the teleport names).
    ActorDefinition definition;
    definition.spawn_index = 42;
    definition.kind = ActorKind::vehicle;
    definition.prototype_reference = "JEEP.EE";
    REQUIRE(session->entity_registry().register_actor(definition).has_value());

    JCWorldCommandTeleportPoint point;
    point.subject = "jeep_teleport";
    point.target = JCWorldCommandTeleportTarget::vehicle;
    point.spawn_index = 42;
    point.x = 100.0f;
    point.y = 5.0f;
    point.z = -50.0f;
    REQUIRE(session->register_teleport_point(point).has_value());

    WorldCommand command;
    command.kind = WorldCommandKind::teleport;
    command.subject = "jeep_teleport";
    command.sequence = 1;
    REQUIRE(session->inject_world_command(command).has_value());
    const JCPlayerState before = session->player_state();
    auto stepped = session->step(JCInputFrame{});
    REQUIRE(stepped.has_value());

    // The registry actor moved; the player's horizontal state did not.
    const std::optional<ActorRecord> moved = session->entity_registry().lookup(42);
    REQUIRE(moved.has_value());
    CHECK(moved->transform.values[9] == 100.0f);
    CHECK(moved->transform.values[10] == 5.0f);
    CHECK(moved->transform.values[11] == -50.0f);
    CHECK(moved->transform.authored);
    CHECK(stepped.value().player.position[0] == before.position[0]);
    CHECK(stepped.value().player.position[2] == before.position[2]);
}

// --- W5.6 corpus: A1M1 command stream (opt-in via JC_GAME_ROOT) --------------

TEST_CASE("corpus: A1M1 command stream applies cleanly when JC_GAME_ROOT is set",
          "[game][corpus]") {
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
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);

    // One census row per run; two identical runs must agree (determinism).
    struct CorpusRun {
        JCWorldCommandCounts counts;
        std::size_t actors = 0;
        std::size_t disabled = 0;
        std::size_t movie_queue = 0;
        std::size_t movie_playing = 0;
        std::size_t enable_applied = 0;
        std::size_t enable_unresolved = 0;
        std::size_t checkpoints = 0;
        float player_x = 0.0f;
        std::uint64_t state_hash = 0;
        std::uint64_t registry_hash = 0;
        bool operator==(const CorpusRun &other) const {
            return counts == other.counts && actors == other.actors && disabled == other.disabled &&
                   movie_queue == other.movie_queue && movie_playing == other.movie_playing &&
                   enable_applied == other.enable_applied &&
                   enable_unresolved == other.enable_unresolved &&
                   checkpoints == other.checkpoints && player_x == other.player_x &&
                   state_hash == other.state_hash && registry_hash == other.registry_hash;
        }
    };

    auto run = [&payload, &matches]() {
        auto parsed = jc_parse_mission(payload.value(), matches.front().name);
        REQUIRE(parsed.has_value());
        SyntheticProvider provider;
        JCAudioDirector director(provider);
        auto session = create_session();
        REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
        session->attach_audio_director(&director);
        REQUIRE(session->start_mission(std::move(parsed.value())).has_value());
        REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());

        // Drive the authored teleport and movie command producers plus one
        // decoded global checkpoint request; every command drains through the
        // consumer and the wired realizer.
        const MissionDefinition &definition = session->mission()->definition();
        for (const MissionObject &object : definition.objects) {
            if (object.teleport.has_value()) {
                for (const std::string &token : object.teleport->event_tokens) {
                    REQUIRE(session->process_token(make_token(token)).has_value());
                }
            }
            if (object.movie.has_value()) {
                for (const std::string &token : object.movie->play_tokens) {
                    REQUIRE(session->process_token(make_token(token)).has_value());
                }
            }
        }
        REQUIRE(session->process_token(make_token("memorysave")).has_value());
        for (int tick = 0; tick < 5; ++tick) {
            REQUIRE(session->step(JCInputFrame{}).has_value());
        }

        const JCWorldCommandConsumer *commands = session->world_commands();
        REQUIRE(commands != nullptr);
        const JCGameSnapshot snapshot = session->current_snapshot();
        CorpusRun result;
        result.counts = commands->counts();
        result.actors = session->entity_registry().size();
        result.disabled = snapshot.actors_disabled;
        result.movie_queue = snapshot.movie_queue;
        result.movie_playing = snapshot.movie_playing ? 1 : 0;
        result.enable_applied = snapshot.enable_actor_applied;
        result.enable_unresolved = snapshot.enable_actor_unresolved;
        result.checkpoints = session->checkpoint_service().checkpoints().size();
        result.player_x = snapshot.player.position[0];
        result.state_hash = session->state_hash();
        result.registry_hash = session->entity_registry().state_hash();
        return result;
    };

    const CorpusRun first = run();
    const CorpusRun second = run();

    INFO("A1M1 census: consumed=" << first.counts.consumed << " spawns=" << first.counts.spawns
                                  << " audio=" << first.counts.audio
                                  << " music=" << first.counts.music << " hud=" << first.counts.hud
                                  << " teleport=" << first.counts.teleport << " checkpoint="
                                  << first.counts.checkpoint << " movie=" << first.counts.movie
                                  << " status=" << first.counts.status_effects
                                  << " enable_actor=" << first.counts.enable_actor << " unhandled="
                                  << first.counts.unhandled << " actors=" << first.actors
                                  << " checkpoints=" << first.checkpoints);
    // Every command landed in exactly one family list.
    CHECK(first.counts.consumed ==
          first.counts.spawns + first.counts.audio + first.counts.music + first.counts.hud +
              first.counts.teleport + first.counts.checkpoint + first.counts.movie +
              first.counts.status_effects + first.counts.enable_actor + first.counts.unhandled);
    CHECK(first.counts.unhandled == 0);
    CHECK(first.counts.spawns > 0);   // start_level present spawns
    CHECK(first.counts.teleport > 0); // decoded CTeleport applied
    CHECK(first.counts.movie > 0);    // movie queue recorded
    CHECK(first.checkpoints == 1);    // memorysave serviced
    CHECK(first.player_x != 0.0f);    // the teleport moved the player
    // Determinism across two identical runs.
    CHECK(first == second);
}

// --- W11.6 save/load integration ------------------------------------------------

namespace {

// A fresh slot temp directory (process-local counter; no wall clock).
class SessionSlotDir {
public:
    SessionSlotDir() {
        static int counter = 0;
        path_ = std::filesystem::temp_directory_path() /
                ("just_godot_session_slot_" + std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
    }
    ~SessionSlotDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    SessionSlotDir(const SessionSlotDir &) = delete;
    SessionSlotDir &operator=(const SessionSlotDir &) = delete;
    std::string path() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

// One objective plus one timer: the VM has queued timer state at the save
// point, so a restore must carry the VM snapshot (not just objectives).
MissionDefinition make_persist_definition() {
    return make_definition({
        flow_objective(0, "OBJ_1", {"obj_add"}, {"obj_done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
        make_timer_object(1, {"timer_start"}, {"timer_fire"}, 0.5f),
    });
}

JCSaveSlotMetadata persist_metadata(std::uint32_t slot) {
    JCSaveSlotMetadata metadata;
    metadata.slot = slot;
    metadata.tick = 0;
    metadata.mission = "A1M1";
    metadata.label = "cross-process";
    metadata.objective = "OBJ_1";
    return metadata;
}

} // namespace

TEST_CASE("game session: save state carries mission flow, session fields and caller capture") {
    auto session = create_playing_session(make_definition({
        flow_objective(0, "OBJ_1", {"add"}, {"done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
    }));
    REQUIRE(session->process_token(make_token("add")).has_value());
    REQUIRE(session->step(pattern_frame(0)).has_value());
    REQUIRE(session->set_checkpoint_capture(make_capture()).has_value());

    const JCStateRecordSet captured = session->capture_save_state();
    std::size_t mission_flow_records = 0;
    std::size_t session_records = 0;
    std::size_t cursor_records = 0;
    for (const JCStateRecord &record : captured) {
        if (record.kind == JCRecordKind::mission_flow) {
            ++mission_flow_records;
        } else if (record.kind == JCRecordKind::session_state) {
            ++session_records;
            const auto &state = std::get<JCSessionStateRecord>(record.payload);
            CHECK(state.tick == session->tick());
            CHECK(state.flow == static_cast<std::uint8_t>(session->flow_state()));
        } else if (record.kind == JCRecordKind::mission_cursor) {
            ++cursor_records;
        }
    }
    CHECK(mission_flow_records == 1);
    CHECK(session_records == 1);
    CHECK(cursor_records == 1); // the caller capture survived

    // The set serializes and round-trips through the slot store.
    SessionSlotDir dir;
    const JCSaveSlotStore store(dir.path());
    REQUIRE(store.save(2, persist_metadata(2), captured).has_value());
    const auto loaded = store.load(2);
    REQUIRE(loaded.has_value());
    CHECK(jc_state_set_hash(loaded.value().records) == jc_state_set_hash(captured));
}

TEST_CASE("game session: cross-process restore continues exactly like the uninterrupted run") {
    // Process A: start, run 37 ticks, let the VM service a checkpoint, save the
    // slot, then run 50 more ticks as the reference.
    auto run_a = create_playing_session(make_persist_definition());
    REQUIRE(run_a->process_token(make_token("obj_add")).has_value());
    REQUIRE(run_a->process_token(make_token("timer_start")).has_value());
    for (std::uint64_t i = 0; i < 37; ++i) {
        REQUIRE(run_a->step(pattern_frame(i)).has_value());
    }
    // The VM capture_checkpoint command services on the next fixed step: the
    // auto-checkpoint path (phase 8 bridge -> phase 10 service).
    REQUIRE(run_a->process_token(make_token("memorysave")).has_value());
    REQUIRE(run_a->step(pattern_frame(37)).has_value());
    REQUIRE(run_a->checkpoint_service().checkpoints().size() == 1);
    const std::uint64_t saved_mission_hash = run_a->mission()->state_hash();
    const std::uint64_t saved_flow_hash = run_a->mission_flow()->state_hash();
    const std::uint64_t saved_tick = run_a->tick();

    // Save the slot (metadata is presentation data; payload is the record set).
    SessionSlotDir dir;
    const JCSaveSlotStore store(dir.path());
    JCSaveSlotMetadata metadata = persist_metadata(4);
    metadata.tick = saved_tick;
    REQUIRE(store.save(4, metadata, run_a->capture_save_state()).has_value());
    const auto slot = store.load(4);
    REQUIRE(slot.has_value());

    // Reference continuation of process A.
    for (std::uint64_t i = 38; i < 88; ++i) {
        REQUIRE(run_a->step(pattern_frame(i)).has_value());
    }
    const std::uint64_t reference_mission_hash = run_a->mission()->state_hash();
    const std::uint64_t reference_flow_hash = run_a->mission_flow()->state_hash();
    const JCPlayerState reference_player = run_a->player_state();
    const std::uint64_t reference_tick = run_a->tick();
    const std::uint64_t reference_anim_hash = jc_anim_cursor_hash(run_a->anim_cursor());
    const std::uint64_t reference_set_hash = jc_state_set_hash(run_a->capture_save_state());

    // Process B: a NEW session (fresh process semantics) over the same mission
    // bytes/payload, then the slot load through the restore gate.
    auto run_b = create_playing_session(make_persist_definition());
    // The gate is DEFAULT-OFF: an unrequested restore is refused and the
    // session is untouched.
    const std::uint64_t before_refusal = jc_state_set_hash(run_b->capture_save_state());
    const auto refused = run_b->restore_save_state(slot.value().payload);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().reason == "restore_not_requested");
    CHECK(jc_state_set_hash(run_b->capture_save_state()) == before_refusal);

    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    const auto restored = run_b->restore_save_state(slot.value().payload, gate);
    const std::string restore_info = restored.has_value() ? std::string() : restored.error().reason;
    INFO(restore_info);
    REQUIRE(restored.has_value());
    CHECK(run_b->tick() == saved_tick);
    CHECK(run_b->mission()->state_hash() == saved_mission_hash);
    CHECK(run_b->mission_flow()->state_hash() == saved_flow_hash);

    for (std::uint64_t i = 38; i < 88; ++i) {
        REQUIRE(run_b->step(pattern_frame(i)).has_value());
    }
    CHECK(run_b->tick() == reference_tick);
    CHECK(run_b->mission()->state_hash() == reference_mission_hash);
    CHECK(run_b->mission_flow()->state_hash() == reference_flow_hash);
    CHECK(jc_player_state_equal(run_b->player_state(), reference_player));
    CHECK(jc_anim_cursor_hash(run_b->anim_cursor()) == reference_anim_hash);
    // The canonical saved subset (mission flow blob + session fields) matches
    // the uninterrupted run. The whole-session hash is NOT compared: the
    // checkpoint service store and diagnostics counters are documented
    // restore bounds (they differ in a fresh session).
    CHECK(jc_state_set_hash(run_b->capture_save_state()) == reference_set_hash);
}

// --- W7.2: vehicle seats in the session -------------------------------------

namespace {

// Vehicle prototype with a body + tire `.lod`, a translated mount with the mg
// gate and gun limits, and a translated driver seat (docs section 2.6 ids).
Bytes make_session_vehicle_epe() {
    const std::array<float, 12> driver_seat{-1.0f, 0.0f, 0.0f,  0.0f,  1.0f,  0.0f,
                                            0.0f,  0.0f, -1.0f, -0.4f, 0.63f, -0.44f};
    const std::array<float, 12> mount{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.3f, 2.3f, 1.05f};
    return hashed_prototype_file({
        {0xef911d14u, var_str("CCarJeep")},
        {0xdfe26313u, var_str("JEEP_BODY.LOD")},
        {0xe2cfbec7u, var_str("JEEP_TIRE.LOD")},
        {0x274e57fbu, var_str("Mounted M60")},
        {0x316ec15eu, var_mat4x3(mount)},
        {0x2f61d80eu, var_i32(1)}, // has_mg gate
        {0x5796b6e7u, var_mat4x3(driver_seat)},
        {0x9b92cd11u, var_f32(-0.37f)}, // min pitch
        {0x29ae9b9du, var_f32(0.65f)},  // max pitch
        {0x71b9da94u, var_f32(-1.0f)},  // min yaw
        {0x9fcd3bc1u, var_f32(1.0f)},   // max yaw
    });
}

MissionObject make_vehicle_spawn_object(std::size_t index, std::string_view template_reference,
                                        MissionVec3 position) {
    MissionObject object = make_object(index, "CVehicleSpawnPoint");
    MissionSpawnFields fields;
    fields.template_reference = std::string(template_reference);
    object.spawn = std::move(fields);
    MissionTransform transform;
    transform.values[0] = 1.0f;
    transform.values[5] = 1.0f;
    transform.values[8] = 1.0f;
    transform.values[9] = position.x;
    transform.values[10] = position.y;
    transform.values[11] = position.z;
    transform.position = position;
    object.transform = transform;
    return object;
}

JCInputFrame frame_with_actions(std::uint32_t actions) {
    JCInputFrame frame;
    frame.actions = actions;
    return frame;
}

} // namespace

TEST_CASE("game session: F mounts the nearest seat, suspends the player and exits",
          "[game_session][vehicle]") {
    JCInMemoryAssetResolver resolver;
    resolver.add("jeep.epe", make_session_vehicle_epe());
    resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
    resolver.add("jeep_body.rbm", make_rbm_diffuse());
    resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
    resolver.add("jeep_tire.rbm", make_rbm_diffuse());
    MissionDefinition definition =
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})});
    auto session = create_playing_session(std::move(definition), &resolver);

    // The CVehicleSpawnPoint realized through the VM -> consumer -> sink ->
    // realizer path: a vehicle record with the decoded seat table.
    const std::optional<ActorRecord> record = session->entity_registry().lookup(0);
    REQUIRE(record.has_value());
    REQUIRE(record->kind == ActorKind::vehicle);
    REQUIRE(record->vehicle_seats.size() == 2);
    REQUIRE(record->vehicle_seats.seat(0)->kind == JcVehicleSeatKind::Driver);
    REQUIRE(record->vehicle_seats.seat(1)->kind == JcVehicleSeatKind::Gunner);

    // W7.1: the tire `.lod` resolved as a child visual on the spawn result.
    REQUIRE(session->spawn_report() != nullptr);
    REQUIRE(session->spawn_report()->entries.size() == 1);
    const JCSpawnResult &spawned = *session->spawn_report()->entries[0].result;
    REQUIRE(spawned.tires.has_value());
    CHECK(spawned.tires->lod_reference == "JEEP_TIRE.LOD");
    CHECK(spawned.tire_skip == JCSpawnSkipReason::none);

    // F rising edge: mount the driver seat (the nearest), suspend the capsule.
    auto entered = session->step(frame_with_actions(kJCInputActionEnterExit));
    REQUIRE(entered.has_value());
    REQUIRE(session->vehicle_mounted());
    CHECK(entered.value().vehicle.mounted);
    CHECK(entered.value().vehicle.seat == 0);
    CHECK(entered.value().vehicle.seat_kind == JcVehicleSeatKind::Driver);
    CHECK(entered.value().vehicle.state_hash != 0);
    // Rule 2 of the animation table: in a vehicle with the enter/exit action
    // held is the Exit beat.
    CHECK(entered.value().anim_cursor.state == JcAnimState::Exit);
    // The player state is pinned to the occupant anchor (the seat with a zero
    // driver pelvis), not stepped by the capsule.
    const JCVehicleMountState *mount = session->vehicle_mount();
    REQUIRE(mount != nullptr);
    CHECK(session->player_state().position == mount->occupant_position);
    CHECK(session->player_state().velocity == std::array<float, 3>{0.0f, 0.0f, 0.0f});
    // Occupancy on the vehicle record.
    CHECK(session->entity_registry().lookup(0)->occupant_seat == 0);
    CHECK(session->entity_registry().lookup(0)->occupant_player);

    // Released: Drive.
    auto driving = session->step(frame_with_actions(0));
    REQUIRE(driving.has_value());
    CHECK(driving.value().anim_cursor.state == JcAnimState::Drive);

    // F again: exit, the player is placed at the recorded exit position and
    // the capsule controller resumes.
    const std::array<float, 3> seat_world = mount->seat_world;
    auto exited = session->step(frame_with_actions(kJCInputActionEnterExit));
    REQUIRE(exited.has_value());
    CHECK_FALSE(session->vehicle_mounted());
    CHECK(exited.value().anim_cursor.state != JcAnimState::Drive);
    CHECK(session->entity_registry().lookup(0)->occupant_seat == -1);
    CHECK_FALSE(session->entity_registry().lookup(0)->occupant_player);
    // The exit position is the seat origin offset along the seat's local +X
    // (labelled native clearance; no decoded exit position exists). The
    // driver seat basis is diag(-1,1,-1), so local +X is world -X.
    const std::array<float, 3> expected_exit{seat_world[0] - 1.2f, seat_world[1], seat_world[2]};
    CHECK(mount->exit_position == expected_exit);
    // The same tick resumes the capsule, so the snapshot position is the exit
    // placement after one gravity tick: x/z exact, y at or below the seat.
    CHECK(exited.value().player.position[0] == Approx(expected_exit[0]).margin(1e-4f));
    CHECK(exited.value().player.position[1] <= expected_exit[1] + 1e-4f);
    CHECK(exited.value().player.position[2] == Approx(expected_exit[2]).margin(1e-4f));
}

TEST_CASE("game session: gunner seat carries limits, rates and the gunner clip",
          "[game_session][vehicle]") {
    JCInMemoryAssetResolver resolver;
    resolver.add("jeep.epe", make_session_vehicle_epe());
    resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
    resolver.add("jeep_body.rbm", make_rbm_diffuse());
    resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
    resolver.add("jeep_tire.rbm", make_rbm_diffuse());
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}), &resolver);

    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    REQUIRE(session->vehicle_mounted());
    const JCVehicleMountState *mount = session->vehicle_mount();
    REQUIRE(mount != nullptr);
    CHECK(mount->seat_data.kind == JcVehicleSeatKind::Gunner);
    CHECK(mount->seat_data.gunner_clip == "using_mtd_gun.anim");
    CHECK(mount->seat_data.has_gun_limits);
    CHECK(mount->gun.entered);
    // The authored pelvis lowers the occupant anchor below the mount.
    CHECK(mount->occupant_position[1] == Approx(mount->seat_world[1] - 0.49f).margin(1e-4f));

    // An aim request outside the authored interval clamps (yaw max 1.0).
    REQUIRE(session->aim_mounted_gun(3.0f, 5.0f).has_value());
    CHECK(session->vehicle_mount()->gun.yaw_clamps >= 1);
    CHECK(session->vehicle_mount()->gun.pitch_clamps >= 1);

    // The snapshot carries the seat camera and the gun read-out.
    const JCGameSnapshot snapshot = session->current_snapshot();
    CHECK(snapshot.vehicle.mounted);
    CHECK(snapshot.vehicle.gun_available);
    CHECK(snapshot.vehicle.gun_has_limits);
    CHECK(snapshot.vehicle.gunner_clip == "using_mtd_gun.anim");
    CHECK(std::isfinite(snapshot.vehicle.camera_position[0]));
    CHECK(std::isfinite(snapshot.vehicle.camera_position[1]));
    CHECK(std::isfinite(snapshot.vehicle.camera_position[2]));

    // A non-gunner seat ignores the aim request.
    REQUIRE(session->exit_vehicle_seat().has_value());
    REQUIRE(session->enter_vehicle_seat(0, 0).has_value());
    REQUIRE(session->aim_mounted_gun(0.5f, 0.5f).has_value());
    CHECK(session->vehicle_mount()->seat_data.kind == JcVehicleSeatKind::Driver);
}

TEST_CASE("game session: vehicle mount state is deterministic and hashed",
          "[game_session][vehicle]") {
    const auto run = []() {
        JCInMemoryAssetResolver resolver;
        resolver.add("jeep.epe", make_session_vehicle_epe());
        resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
        resolver.add("jeep_body.rbm", make_rbm_diffuse());
        resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
        resolver.add("jeep_tire.rbm", make_rbm_diffuse());
        auto session = create_playing_session(
            make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
            &resolver);
        std::vector<std::uint64_t> hashes;
        const std::uint32_t actions[] = {kJCInputActionEnterExit, 0, 0, kJCInputActionEnterExit, 0};
        for (const std::uint32_t action : actions) {
            REQUIRE(session->step(frame_with_actions(action)).has_value());
            hashes.push_back(session->state_hash());
        }
        return hashes;
    };
    const std::vector<std::uint64_t> first = run();
    const std::vector<std::uint64_t> second = run();
    REQUIRE(first == second);
    // Mount and exit change the hash (the mount state is in the tail).
    CHECK(first[0] != first[1]);
    CHECK(first[2] != first[3]);
}

// --- W7.3: the drive loop over the attached physics world --------------------

TEST_CASE("game session: a mounted driver drives the physics chassis and checkpoints it",
          "[game_session][vehicle][drive]") {
    JCInMemoryAssetResolver resolver;
    resolver.add("jeep.epe", make_session_vehicle_epe());
    resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
    resolver.add("jeep_body.rbm", make_rbm_diffuse());
    resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
    resolver.add("jeep_tire.rbm", make_rbm_diffuse());

    // The attached rigid-body world with a flat ground box (top at y = 0).
    JCPhysicsWorld world;
    JCPhysicsBodyDesc ground;
    ground.shape = JCPhysicsShapeKind::box;
    ground.motion = JCPhysicsMotionKind::static_;
    ground.box_half_extents = {64.0f, 0.5f, 64.0f};
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.friction = 0.8f;
    REQUIRE(world.add_body(ground).has_value());

    auto session = create_session();
    session->attach_physics_world(&world);
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    session->attach_asset_resolver(resolver);
    REQUIRE(session
                ->start_mission(
                    make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}))
                .has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());

    const auto drive_frame = [](int move_x, int move_z, std::uint32_t actions = 0) {
        JCInputFrame frame;
        frame.move_x = static_cast<std::int8_t>(move_x);
        frame.move_z = static_cast<std::int8_t>(move_z);
        frame.actions = actions;
        return frame;
    };

    // F mounts the driver seat: the drive loop creates the Jolt chassis.
    REQUIRE(session->step(frame_with_actions(kJCInputActionEnterExit)).has_value());
    REQUIRE(session->vehicle_mounted());
    REQUIRE(session->vehicle_mount()->seat_data.kind == JcVehicleSeatKind::Driver);
    const JCVehiclePhysicsState *initial = session->vehicle_physics_state(0);
    REQUIRE(initial != nullptr);
    REQUIRE(initial->active);
    REQUIRE(initial->world_handle != kInvalidVehicleWorldHandle);
    const float start_x = initial->position[0];
    const float start_seat_x = session->vehicle_mount()->seat_world[0];

    // Forward: full throttle for 2 s. The native RPM/clutch model drives the
    // rear axle. The identity mission basis is read as forward = +X (the
    // shipped Matrix4x3 first column, docs sections 2.8/7.12), so the mount
    // yaw is pi/2 and the chassis travels along +X.
    for (int i = 0; i < 240; ++i) {
        REQUIRE(session->step(drive_frame(0, 127)).has_value());
    }
    const JCVehiclePhysicsState *forward = session->vehicle_physics_state(0);
    REQUIRE(forward != nullptr);
    CHECK(forward->position[0] > start_x + 0.5f);
    CHECK(forward->engine_rpm >= jc_default_vehicle_engine_curves().rpm_min);
    CHECK(forward->engine_rpm <= jc_default_vehicle_engine_curves().rpm_max);
    // The mount solved from the physics pose, not the spawn transform.
    CHECK(session->vehicle_mount()->seat_world[0] > start_seat_x + 0.5f);

    // Reverse: brake to a stop first, then negative throttle selects reverse
    // in the engine model and the negative axle force moves the chassis back.
    for (int i = 0; i < 180; ++i) {
        REQUIRE(session->step(drive_frame(0, 0, kJCInputActionCrouch)).has_value());
    }
    const JCVehiclePhysicsState *braked = session->vehicle_physics_state(0);
    REQUIRE(braked != nullptr);
    const float braked_x = braked->position[0];
    for (int i = 0; i < 360; ++i) {
        REQUIRE(session->step(drive_frame(0, -127)).has_value());
    }
    const JCVehiclePhysicsState *reverse = session->vehicle_physics_state(0);
    REQUIRE(reverse != nullptr);
    CHECK(reverse->position[0] < braked_x);

    // Steering: native +1 = right turns the chassis (its rotation leaves the
    // spawn yaw).
    const std::array<float, 4> before_steer_rotation = reverse->rotation;
    for (int i = 0; i < 240; ++i) {
        REQUIRE(session->step(drive_frame(127, 127)).has_value());
    }
    const JCVehiclePhysicsState *steered = session->vehicle_physics_state(0);
    REQUIRE(steered != nullptr);
    CHECK(steered->rotation != before_steer_rotation);

    // Checkpoint round-trip: capture the session record set, disturb the
    // drive, restore, and the vehicle state comes back.
    const float captured_rpm = steered->engine_rpm;
    const std::array<float, 3> captured_position = steered->position;
    const JCStateRecordSet capture = session->capture_save_state();
    bool carries_vehicle = false;
    for (const JCStateRecord &record : capture) {
        carries_vehicle = carries_vehicle || record.kind == JCRecordKind::vehicle_physics_state;
    }
    CHECK(carries_vehicle);
    const JCResult<std::vector<std::uint8_t>> bytes = jc_serialize_state_records(capture);
    REQUIRE(bytes.has_value());
    for (int i = 0; i < 60; ++i) {
        REQUIRE(session->step(drive_frame(0, 127)).has_value());
    }
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    gate.expected_backend = kSaveBackendNative;
    REQUIRE(session->restore_save_state(bytes.value(), gate).has_value());
    const JCVehiclePhysicsState *restored = session->vehicle_physics_state(0);
    REQUIRE(restored != nullptr);
    CHECK(restored->engine_rpm == captured_rpm);
    CHECK(restored->position[0] == Approx(captured_position[0]).margin(1.0e-4f));
    CHECK(restored->position[2] == Approx(captured_position[2]).margin(1.0e-4f));

    // Exit keeps the chassis (momentum) in the world: the vehicle count does
    // not drop and the record stays active.
    REQUIRE(session->step(frame_with_actions(kJCInputActionEnterExit)).has_value());
    CHECK_FALSE(session->vehicle_mounted());
    CHECK(world.vehicle_count() == 1u);
    CHECK(session->vehicle_physics_state(0)->active);
}

TEST_CASE("game session: the mount solve reads the vehicle physics pose (W7.3)",
          "[game_session][vehicle][drive]") {
    JCInMemoryAssetResolver resolver;
    resolver.add("jeep.epe", make_session_vehicle_epe());
    resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
    resolver.add("jeep_body.rbm", make_rbm_diffuse());
    resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
    resolver.add("jeep_tire.rbm", make_rbm_diffuse());
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}), &resolver);

    // Inject a chassis pose: the registry record is the authoritative
    // readback the mount solve consumes once vehicle physics is active.
    JCVehiclePhysicsState state;
    state.active = true;
    state.position = {10.0f, 2.0f, 5.0f}; // chassis COM
    state.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    REQUIRE(session->entity_registry().set_vehicle_physics_state(0, state).has_value());

    REQUIRE(session->enter_vehicle_seat(0, 0).has_value());
    const JCVehicleMountState *mount = session->vehicle_mount();
    REQUIRE(mount != nullptr);
    // The default drive config lifts the COM 1.0 m above the vehicle root, so
    // the root is (10, 1, 5); the driver seat matrix is diag(-1,1,-1) with
    // translation (-0.4, 0.63, -0.44) (docs section 2.8).
    CHECK(mount->seat_world[0] == Approx(9.6f).margin(1.0e-4f));
    CHECK(mount->seat_world[1] == Approx(1.63f).margin(1.0e-4f));
    CHECK(mount->seat_world[2] == Approx(4.56f).margin(1.0e-4f));
    // The driver pelvis is zero, so the occupant anchor is the seat origin.
    CHECK(mount->occupant_position == mount->seat_world);
    // The spawn transform (1.5, 0, 0) is NOT the source any more.
    CHECK(mount->seat_world[0] != Approx(1.1f).margin(1.0e-4f));
}
