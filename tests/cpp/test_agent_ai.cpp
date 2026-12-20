// W6.4b agent AI runtime tests (docs/playability-plan.md W6.4).
//
// Synthetic fixtures only in the base run: hand-built behaviour graphs and
// cooked behaviours, hand-built navigation graphs, scripted perception
// samples and one in-memory session with a synthetic `.epe`/`.lod`/`.rbm`
// spawn chain (the test_spawn_realizer fixture pattern). No Godot, no Jolt, no
// wall clock, no randomness beyond the documented splitmix64 agent stream, no
// original assets. The A1M1 behaviour-graph + navigation-graph corpus case at
// the bottom is opt-in via JC_GAME_ROOT and skips itself when unset.
//
// Gates:
// - authored FSM: class semantics (vision/negation/timer/proximity/health/
//   has-target/unknown-inert-counted), last-fired transition wins, per-state
//   timer reset, variable-bound thresholds,
// - cooked FSM: resolved transition graph, group-bound thresholds, action
//   accounting (play-anim known, other classes inert counted), tail skips,
//   unknown inputs counted, chain variables,
// - perception: FOV cone inside/outside, LOS blocked, ai_blind_all gate,
// - state machine: patrol -> alert -> engage -> dead, cooldown/burst/reload,
// - targeting: faction hostility policy, friendly agent never engages,
// - cover selection and `.spg` patrol navigation,
// - firing resolution: nearest actor first, player hit, terrain block,
//   accuracy roll, deterministic spread,
// - session wiring: agent registration from realized spawns, the 31-agent
//   population budget, faction seeding, player damage/death, hash
//   determinism across two identical runs.

#include "archive/archive_reader.hpp"
#include "assets/ai_graph_reader.hpp"
#include "assets/fsm_reader.hpp"
#include "runtime/agent_ai.hpp"
#include "runtime/combat.hpp"
#include "runtime/game_session.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// --- behaviour graph fixtures ------------------------------------------------

void resolve_transition(JcFsmGraph &graph, JcFsmTransition &transition) {
    transition.target_index = graph.state_index(transition.target);
    for (const std::string &name : transition.inputs) {
        transition.input_indices.push_back(graph.input_index(name));
    }
    for (const std::string &name : transition.sources) {
        transition.source_indices.push_back(graph.state_index(name));
    }
}

JcFsmGraph make_authored_graph() {
    JcFsmGraph graph;
    graph.parsed = true;
    graph.variables = {{"timer_len", "float", "0.05"}, {"near_dist", "float", "4.0"}};
    graph.inputs = {
        {"see_enemy", "CVisionInput", false, {}, {}},
        {"not_see", "CVisionInput", true, {}, {}},
        {"wait", "CTimerInput", false, {{"time", "timer_len"}}, {}},
        {"near", "CProximityInput", false, {{"distance", "near_dist"}}, {}},
        {"targeted", "CHasTargetInput", false, {}, {}},
        {"hurt", "CHealthInput", false, {{"threshold", "0.5"}}, {}},
        {"mystery", "CMysteryInput", false, {}, {}},
    };
    graph.states = {{"patrol", "CPlayAnimAction", {}, {}},
                    {"attack", "CPlayAnimAction", {}, {}},
                    {"finished", "CGotoAction", {}, {}}};
    graph.transitions = {
        {"to_attack", "attack", {"see_enemy"}, {"patrol"}},
        {"to_attack_near", "attack", {"near"}, {"patrol"}},
        {"to_patrol", "patrol", {"not_see"}, {"attack"}},
        {"to_finished", "finished", {"wait"}, {"patrol"}},
    };
    for (JcFsmTransition &transition : graph.transitions) {
        resolve_transition(graph, transition);
    }
    graph.start_state = "patrol";
    return graph;
}

JcFsmGraph make_name_schema() {
    JcFsmGraph names;
    names.parsed = true;
    names.inputs = {{"see_enemy", "CVisionInput", false, {}, {}},
                    {"near", "CProximityInput", false, {}, {}},
                    {"odd", "CMysteryInput", false, {}, {}}};
    names.states = {{"patrol", "CPlayAnimAction", {}, {}},
                    {"attack", "CPlayAnimAction", {}, {}},
                    {"drive", "CGotoAction", {}, {}}};
    return names;
}

JcCookedVariable make_variable(std::string name, std::string value, double number) {
    JcCookedVariable variable;
    variable.name = std::move(name);
    variable.type_id = 4;
    variable.type = "float";
    variable.value = std::move(value);
    variable.is_number = true;
    variable.number = number;
    return variable;
}

JcCookedBehaviour make_cooked_graph() {
    JcCookedBehaviour cooked;
    cooked.parsed = true;
    cooked.transition_graph_resolved = true;
    cooked.start_state = 0;
    cooked.states.resize(3);
    cooked.inputs = {{0, 0, 0}, {0, 1, 1}, {0, 2, 2}};
    cooked.variables = {make_variable("radius", "0.5", 0.5)};
    JcCookedGroup group;
    group.invars = {{0, 0}}; // input 0 pos0 binds variable 0
    JcCookedGroup proximity_group;
    proximity_group.invars = {{0, 0}}; // input 1 pos0 binds the same radius
    cooked.groups = {group, proximity_group, JcCookedGroup{}};
    cooked.transitions = {
        {10, 1, kJcFsmNoIndex, {0}, {0}},
        {11, 2, 3, {0, 1}, {0, 1}},
    };
    return cooked;
}

// --- navigation graph fixture ----------------------------------------------

JcAiGraph make_nav_graph() {
    JcAiGraph graph;
    graph.source_name = "synthetic.spg";
    JcAiGraphNode first;
    first.position = {0.0f, 0.0f, 5.0f};
    first.edge_begin = 0;
    first.edge_count = 1;
    JcAiGraphNode second;
    second.position = {0.0f, 0.0f, 10.0f};
    second.crouch = true; // a cover node
    second.edge_begin = 1;
    second.edge_count = 1;
    graph.nodes = {first, second};
    graph.edges = {1, 0};
    return graph;
}

// --- senses -----------------------------------------------------------------

JcAgentSenses make_senses(float target_x, float target_z, bool visible = true) {
    JcAgentSenses senses;
    senses.position = {0.0f, 0.0f, 0.0f};
    senses.forward = {0.0f, 0.0f, 1.0f};
    senses.target = {target_x, 1.5f, target_z};
    senses.distance = std::sqrt(target_x * target_x + target_z * target_z);
    senses.line_of_sight = visible;
    senses.target_alive = true;
    senses.ai_sighted = true;
    const float dy = senses.target[1] - 1.55f;
    senses.target_distance2 = senses.distance * senses.distance + dy * dy;
    return senses;
}

JcAgentConfig make_config() {
    JcAgentConfig config;
    config.fov_degrees = 90.0f;
    config.reaction_time = 0.05f;
    config.aim_time = 0.1f;
    config.fire_interval = 0.1f;
    config.burst = 1;
    config.burst_pause = 0.2f;
    config.engage_distance = 5.0f;
    config.detect_range = 30.0f;
    return config;
}

// Runs one agent for `ticks` fixed 1/120 s steps against a fixed sample.
JcAgentBrain run_agent(const JcAgentSenses &senses, const JcAgentConfig &config, int ticks,
                       std::uint64_t seed = 1, int *fire_count = nullptr,
                       JcAgentBrain brain = JcAgentBrain{}) {
    std::uint64_t rng = jc_agent_rng_seed(7, seed);
    int fires = 0;
    for (int i = 0; i < ticks; ++i) {
        const JcAgentDecision decision = jc_agent_step(brain, true, 1.0f, senses, config, nullptr,
                                                       nullptr, nullptr, rng, 1.0f / 120.0f);
        if (decision.fire) {
            ++fires;
        }
    }
    if (fire_count != nullptr) {
        *fire_count = fires;
    }
    return brain;
}

// --- synthetic spawn chain (the test_spawn_realizer fixture pattern) ---------

using Bytes = std::vector<std::uint8_t>;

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
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}

void append_text(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}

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

Bytes hashed_prototype_file(std::vector<HashedVariant> fields) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{0xcec968b8u, std::move(child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

Bytes make_agent_epe(int faction, int weapon_id) {
    return hashed_prototype_file({
        {0xef911d14u, var_str("CAgentType")},
        {0xdfe26313u, var_str("AGENT_BODY.LOD")},
        {0xdbb70e08u, var_str("HERO.SKL")},
        {0x4ee10b6du, var_str("HERO_UPPER")},
        {0x97fbdb91u, var_str("HERO_FULL")},
        {0x721305f0u, var_i32(100)},
        {0xca3d2419u, var_i32(weapon_id)},
        {0xe2704360u, var_i32(faction)},
        {0xa0cc3516u, var_str("hero_killed obj_done")},
    });
}

Bytes lod_text(std::string_view content) {
    Bytes out;
    append_text(out, content);
    return out;
}

// Minimal valid RBMDL: header + one material (quad, interleaved records).
Bytes make_rbm() {
    static constexpr std::array<std::array<float, 3>, 4> kQuad = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes out;
    append_u32(out, 5);
    append_text(out, "RBMDL");
    append_u32(out, 1);
    append_u32(out, 3);
    append_u32(out, 1);
    for (float value : {-1.0f, -1.0f, -1.0f}) {
        append_f32(out, value);
    }
    for (float value : {1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1);
    append_u32(out, 7);
    append_text(out, "Diffuse");
    append_u32(out, 5);
    append_text(out, "a.dds");
    for (int slot = 1; slot < 4; ++slot) {
        append_u32(out, 0);
    }
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f);
    append_u32(out, 3);
    append_u32(out, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        append_f32(out, kQuad[i][0]);
        append_f32(out, kQuad[i][1]);
        append_f32(out, kQuad[i][2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        append_f32(out, 0.25f + static_cast<float>(i) * 0.25f);
        append_f32(out, 0.5f);
    }
    append_u32(out, 0xdeadbeefu);
    append_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (const std::uint16_t index : kIndices) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu);
    return out;
}

JCInMemoryAssetResolver make_resolver(int faction) {
    JCInMemoryAssetResolver resolver;
    resolver.add("hero.epe", make_agent_epe(faction, 1));
    resolver.add("agent_body.lod", lod_text("HERO_BODY.RBM\n"));
    resolver.add("hero_body.rbm", make_rbm());
    return resolver;
}

MissionObject make_agent_spawn(std::size_t root_index, float x, float z, int faction) {
    (void)faction; // the prototype carries it
    MissionObject object;
    object.root_index = root_index;
    object.class_name = "CAgentSpawnPoint";
    MissionSpawnFields fields;
    fields.template_reference = "HERO.EE";
    object.spawn = std::move(fields);
    MissionTransform transform;
    transform.values = {1, 0, 0, 0, 1, 0, 0, 0, 1, x, 0.0f, z};
    transform.position = {x, 0.0f, z};
    transform.forward = {1.0f, 0.0f, 0.0f};
    object.transform = transform;
    return object;
}

} // namespace

// --- authored FSM -----------------------------------------------------------

TEST_CASE("authored FSM evaluates classes, variables and transitions", "[agent_ai][fsm]") {
    const JcFsmGraph graph = make_authored_graph();
    JcFsmMachine machine;
    machine.reset(graph);
    REQUIRE(machine.state == graph.state_index("patrol"));

    JcFsmInputContext context;
    context.sees_target = true;
    context.target_distance2 = 1.0f;
    CHECK(machine.tick(context, 0.016f));
    CHECK(machine.state == graph.state_index("attack")); // last fired wins
    CHECK(machine.transitions_taken == 1);
    CHECK(machine.unknown_inputs == 1); // CMysteryInput counted, inert

    context.sees_target = false;
    CHECK(machine.tick(context, 0.016f));
    CHECK(machine.state == graph.state_index("patrol")); // negated vision

    // The timer threshold is variable-bound (timer_len = 0.05 s) and resets
    // on every state change.
    context.target_distance2 = 100.0f; // keep the proximity input false
    CHECK_FALSE(machine.tick(context, 0.02f));
    CHECK_FALSE(machine.tick(context, 0.02f));
    CHECK(machine.tick(context, 0.02f));
    CHECK(machine.state == graph.state_index("finished"));

    // Direct class semantics: proximity and health read their bounds.
    JcFsmInputContext probe;
    probe.target_distance2 = 3.0f;
    probe.health_ratio = 0.4f;
    probe.has_target = true;
    std::uint64_t unknown = 0;
    const std::vector<bool> truth = jc_fsm_evaluate_inputs(graph, probe, &unknown);
    CHECK(truth[graph.input_index("near")]);
    CHECK(truth[graph.input_index("hurt")]);
    CHECK(truth[graph.input_index("targeted")]);
    CHECK_FALSE(truth[graph.input_index("see_enemy")]);
    CHECK_FALSE(truth[graph.input_index("mystery")]);
    CHECK(unknown == 1);
    probe.target_distance2 = 9.0f;
    probe.health_ratio = 0.9f;
    const std::vector<bool> outside = jc_fsm_evaluate_inputs(graph, probe);
    CHECK_FALSE(outside[graph.input_index("near")]);
    CHECK_FALSE(outside[graph.input_index("hurt")]);
}

// --- cooked FSM -------------------------------------------------------------

TEST_CASE("cooked FSM evaluates the resolved graph with action accounting", "[agent_ai][bfsm]") {
    const JcFsmGraph names = make_name_schema();
    const JcCookedBehaviour cooked = make_cooked_graph();
    JcCookedFsmMachine machine;
    machine.reset(cooked, &names, nullptr);
    CHECK(machine.play_anim_actions == 1); // start state action
    CHECK(machine.unknown_actions == 0);

    JcFsmInputContext context;
    context.sees_target = true;
    context.target_distance2 = 0.25f; // < the group-bound radius 0.5
    CHECK(machine.tick(context, 1.0f / 120.0f));
    CHECK(machine.state == 2);
    CHECK(machine.transitions_fired == 1); // one fired step (reference counter)
    CHECK(machine.transitions_taken == 1);
    CHECK(machine.tail_skips == 1);        // the flagged transition's tail is not executed
    CHECK(machine.play_anim_actions == 1); // start state action only
    CHECK(machine.unknown_actions == 1);   // CGotoAction passed through the native interpreter
    CHECK(machine.unknown_inputs == 1);    // the third input's class is not modelled
    CHECK(machine.numbers.at("radius") == Approx(0.5f));

    // Determinism: an identical reset and tick reproduces the state hash.
    JcCookedFsmMachine again;
    again.reset(cooked, &names, nullptr);
    (void)again.tick(context, 1.0f / 120.0f);
    CHECK(again.state_hash() == machine.state_hash());

    // Without a name schema every input class is unknown and stays false.
    JcCookedFsmMachine unnamed;
    unnamed.reset(cooked);
    CHECK_FALSE(unnamed.tick(context, 1.0f / 120.0f));
    CHECK(unnamed.unknown_inputs == cooked.inputs.size());
    CHECK(unnamed.state == 0);
}

// --- perception -------------------------------------------------------------

TEST_CASE("agent perception gates on the vision cone, LOS and ai_blind_all",
          "[agent_ai][perception]") {
    const JcAgentConfig config = make_config();
    // Outside the 90 degree cone (+z forward, target behind): stays on patrol.
    const JcAgentBrain behind = run_agent(make_senses(0.0f, -10.0f), config, 5);
    CHECK(behind.activity == JcAgentActivity::patrol);

    // Inside the cone: alert first, then engage after the reaction time.
    const JcAgentBrain inside = run_agent(make_senses(0.0f, 10.0f), config, 10);
    CHECK(inside.activity == JcAgentActivity::engage);

    // Blocked line of sight: no alert.
    const JcAgentBrain blocked = run_agent(make_senses(0.0f, 10.0f, false), config, 5);
    CHECK(blocked.activity == JcAgentActivity::patrol);

    // ai_blind_all: the global gate suppresses sight even inside the cone.
    JcAgentSenses blind_senses = make_senses(0.0f, 10.0f);
    blind_senses.ai_sighted = false;
    const JcAgentBrain blind = run_agent(blind_senses, config, 5);
    CHECK(blind.activity == JcAgentActivity::patrol);

    // Out of detect range: no alert.
    JcAgentConfig short_range = config;
    short_range.detect_range = 5.0f;
    const JcAgentBrain far = run_agent(make_senses(0.0f, 10.0f), short_range, 5);
    CHECK(far.activity == JcAgentActivity::patrol);
}

// --- state machine ----------------------------------------------------------

TEST_CASE("agent state machine: patrol -> alert -> engage -> dead", "[agent_ai][brain]") {
    const JcAgentConfig config = make_config();
    const JcAgentSenses senses = make_senses(0.0f, 10.0f);
    JcAgentBrain brain;
    std::uint64_t rng = jc_agent_rng_seed(7, 1);
    const JcAgentDecision first = jc_agent_step(brain, true, 1.0f, senses, config, nullptr, nullptr,
                                                nullptr, rng, 1.0f / 120.0f);
    CHECK(first.state_changed);
    CHECK(brain.activity == JcAgentActivity::alert);
    int ticks = 1;
    while (brain.activity == JcAgentActivity::alert && ticks < 120) {
        (void)jc_agent_step(brain, true, 1.0f, senses, config, nullptr, nullptr, nullptr, rng,
                            1.0f / 120.0f);
        ++ticks;
    }
    CHECK(brain.activity == JcAgentActivity::engage);
    bool fired = false;
    for (int i = 0; i < 60 && !fired; ++i) {
        const JcAgentDecision decision = jc_agent_step(brain, true, 1.0f, senses, config, nullptr,
                                                       nullptr, nullptr, rng, 1.0f / 120.0f);
        fired = decision.fire;
    }
    CHECK(fired);
    CHECK(brain.shots > 0);

    // A dead agent is absorbing.
    JcAgentBrain dead;
    const JcAgentDecision death = jc_agent_step(dead, false, 0.0f, senses, config, nullptr, nullptr,
                                                nullptr, rng, 1.0f / 120.0f);
    CHECK(death.state_changed);
    CHECK(dead.activity == JcAgentActivity::dead);
    const JcAgentDecision after = jc_agent_step(dead, false, 0.0f, senses, config, nullptr, nullptr,
                                                nullptr, rng, 1.0f / 120.0f);
    CHECK_FALSE(after.state_changed);
}

TEST_CASE("agent fire cadence honours cooldown, burst and magazine reload", "[agent_ai][brain]") {
    JcAgentConfig config = make_config();
    config.magazine = 2;
    config.reload_time = 0.2f;
    const JcAgentSenses senses = make_senses(0.0f, 10.0f);
    int fires = 0;
    const JcAgentBrain brain = run_agent(senses, config, 120, 3, &fires);
    // Cooldown + burst pause pace the shots: far fewer than one per tick.
    CHECK(fires >= 2);
    CHECK(fires < 40);
    CHECK(brain.reloads > 0);
    CHECK(brain.shots >= static_cast<std::uint64_t>(fires));
}

// --- targeting / factions ---------------------------------------------------

TEST_CASE("faction policy: hostile ids engage, friendly ids never do", "[agent_ai][faction]") {
    CHECK(jc_faction_hostility(3) == 1); // military
    CHECK(jc_faction_hostility(4) == 1); // police
    CHECK(jc_faction_hostility(6) == 1); // black ops
    CHECK(jc_faction_hostility(7) == 1); // montano
    CHECK(jc_faction_hostility(0) == 0); // civilian
    CHECK(jc_faction_hostility(2) == 0); // key character
    CHECK(jc_faction_hostility(5) == 0); // guerilla (the player)
    CHECK(jc_faction_hostility(-1) == 0);
    CHECK(std::string(jc_faction_name(3)) == "military");
    CHECK(std::string(jc_faction_name(5)) == "guerilla");
    CHECK(std::string(jc_faction_name(99)) == "unknown");

    // The session sets target_alive = player alive AND agent hostile, so a
    // friendly agent sees nothing to engage even inside the cone.
    const JcAgentConfig config = make_config();
    JcAgentSenses friendly = make_senses(0.0f, 10.0f);
    friendly.target_alive = jc_faction_hostility(5) != 0 ? true : false;
    const JcAgentBrain friendly_brain = run_agent(friendly, config, 5);
    CHECK(friendly_brain.activity == JcAgentActivity::patrol);
    JcAgentSenses hostile = make_senses(0.0f, 10.0f);
    hostile.target_alive = jc_faction_hostility(3) != 0;
    const JcAgentBrain hostile_brain = run_agent(hostile, config, 10);
    CHECK(hostile_brain.activity == JcAgentActivity::engage);
}

// --- navigation and cover ---------------------------------------------------

TEST_CASE("agent patrols the navigation graph and selects authored cover",
          "[agent_ai][navigation]") {
    const JcAiGraph nav = make_nav_graph();
    const JcAgentConfig config = make_config();
    // Out-of-cone target keeps the agent on patrol.
    const JcAgentSenses senses = make_senses(0.0f, -10.0f);
    JcAgentBrain brain;
    std::uint64_t rng = jc_agent_rng_seed(7, 2);
    (void)jc_agent_step(brain, true, 1.0f, senses, config, &nav, &nav, nullptr, rng, 1.0f / 120.0f);
    CHECK(brain.activity == JcAgentActivity::patrol);
    REQUIRE(brain.has_patrol_target);
    CHECK(brain.patrol_node == 0);
    CHECK(brain.patrol_target[2] == Approx(5.0f));
    // Reaching the node pauses, then the deterministic edge pick moves on.
    JcAgentSenses at_node = senses;
    at_node.position = {0.0f, 0.0f, 5.0f};
    (void)jc_agent_step(brain, true, 1.0f, at_node, config, &nav, &nav, nullptr, rng,
                        1.0f / 120.0f);
    CHECK_FALSE(brain.has_patrol_target);
    brain.patrol_wait = 0.0f;
    (void)jc_agent_step(brain, true, 1.0f, at_node, config, &nav, &nav, nullptr, rng,
                        1.0f / 120.0f);
    REQUIRE(brain.has_patrol_target);
    CHECK(brain.patrol_node == 1);
    CHECK(brain.patrol_target[2] == Approx(10.0f));

    // Losing the target from Engage enters Search and picks the nearest cover.
    JcAgentBrain cover_brain;
    std::uint64_t cover_rng = jc_agent_rng_seed(7, 3);
    JcAgentConfig cover_config = config;
    cover_config.cover_radius = 40.0f;
    const JcAgentSenses visible = make_senses(0.0f, 10.0f);
    for (int i = 0; i < 40 && cover_brain.activity != JcAgentActivity::engage; ++i) {
        (void)jc_agent_step(cover_brain, true, 1.0f, visible, cover_config, &nav, &nav, nullptr,
                            cover_rng, 1.0f / 120.0f);
    }
    REQUIRE(cover_brain.activity == JcAgentActivity::engage);
    JcAgentSenses lost = visible;
    lost.target_alive = false;
    lost.line_of_sight = false;
    (void)jc_agent_step(cover_brain, true, 1.0f, lost, cover_config, &nav, &nav, nullptr, cover_rng,
                        1.0f / 120.0f);
    CHECK(cover_brain.activity == JcAgentActivity::search);
    CHECK(cover_brain.has_cover_target);
    CHECK(cover_brain.cover_target[2] == Approx(10.0f));
}

// --- firing resolution ------------------------------------------------------

TEST_CASE("agent shot resolves nearest actor, player hit, terrain block and spread",
          "[agent_ai][fire]") {
    JCCombatScene scene;
    JcCombatTarget target;
    target.kind = JcCombatTargetKind::agent;
    target.id = 42;
    target.position = {0.0f, 0.0f, 8.0f};
    target.radius = kJCCapsuleDefaultRadius;
    target.height = kJCCapsuleDefaultHeight;
    scene.targets.push_back(target);

    JcAgentConfig config = make_config();
    config.accuracy = 1.0f;
    config.spread = 0.0f;
    const std::array<float, 3> eye{0.0f, 1.55f, 0.0f};
    const std::array<float, 3> player{0.0f, 1.5f, 20.0f};
    std::uint64_t rng = jc_agent_rng_seed(1, 1);
    const JcAgentShot blocked_by_actor = jc_agent_fire(config, nullptr, scene, 7, eye, player, rng);
    CHECK(blocked_by_actor.fired);
    CHECK(blocked_by_actor.actor_hit == 42);
    CHECK_FALSE(blocked_by_actor.player_hit);

    // No actor between: an accurate shot hits the player.
    JCCombatScene empty;
    std::uint64_t rng2 = jc_agent_rng_seed(1, 1);
    const JcAgentShot player_hit = jc_agent_fire(config, nullptr, empty, 7, eye, player, rng2);
    CHECK(player_hit.player_hit);
    CHECK(player_hit.actor_hit == kInvalidSpawnIndex);

    // Zero accuracy never hits the player.
    JcAgentConfig inaccurate = config;
    inaccurate.accuracy = 0.0f;
    std::uint64_t rng3 = jc_agent_rng_seed(1, 1);
    const JcAgentShot miss = jc_agent_fire(inaccurate, nullptr, empty, 7, eye, player, rng3);
    CHECK_FALSE(miss.player_hit);

    // A static body in front stops the shot.
    JCCombatScene wall;
    JcCombatStatic body;
    body.id = 9;
    body.center = {0.0f, 1.5f, 5.0f};
    body.half_extents = {2.0f, 2.0f, 0.5f};
    wall.statics.push_back(body);
    std::uint64_t rng4 = jc_agent_rng_seed(1, 1);
    const JcAgentShot blocked = jc_agent_fire(config, nullptr, wall, 7, eye, player, rng4);
    CHECK_FALSE(blocked.player_hit);
    CHECK(blocked.actor_hit == kInvalidSpawnIndex);

    // Deterministic spread: the same seed reproduces the same direction.
    JcAgentConfig spread_config = config;
    spread_config.spread = 0.05f;
    std::uint64_t rng5 = jc_agent_rng_seed(9, 4);
    std::uint64_t rng6 = rng5;
    const JcAgentShot first = jc_agent_fire(spread_config, nullptr, empty, 7, eye, player, rng5);
    const JcAgentShot second = jc_agent_fire(spread_config, nullptr, empty, 7, eye, player, rng6);
    CHECK(first.direction == second.direction);
    CHECK(first.player_hit == second.player_hit);
    CHECK(rng5 == rng6);
}

// --- determinism ------------------------------------------------------------

TEST_CASE("agent brain is deterministic across two identical runs", "[agent_ai][determinism]") {
    const JcAgentConfig config = make_config();
    const auto run = [&config]() {
        JcAgentBrain brain;
        std::uint64_t rng = jc_agent_rng_seed(11, 3);
        for (int tick = 0; tick < 240; ++tick) {
            JcAgentSenses senses = make_senses(0.0f, 10.0f, (tick % 80) < 50);
            senses.position = {static_cast<float>(tick) * 0.01f, 0.0f, 0.0f};
            (void)jc_agent_step(brain, true, 0.8f, senses, config, nullptr, nullptr, nullptr, rng,
                                1.0f / 120.0f);
        }
        return std::pair<std::uint64_t, std::uint64_t>{jc_agent_brain_hash(brain), rng};
    };
    CHECK(run() == run());
}

// --- session wiring ---------------------------------------------------------

TEST_CASE("session agent runtime: budget cap, faction seeding and determinism",
          "[agent_ai][session]") {
    JCInMemoryAssetResolver resolver = make_resolver(3); // military: hostile
    const auto build_session = [&resolver]() {
        MissionDefinition definition;
        definition.source = "synthetic.bl";
        for (int i = 0; i < 33; ++i) {
            // root_index addresses both roots and objects (the shipped
            // invariant), so the spawn index equals the object position.
            definition.objects.push_back(make_agent_spawn(static_cast<std::size_t>(i),
                                                          static_cast<float>(i) - 16.0f, 8.0f, 3));
        }
        auto made = JCGameSession::create(0.0f, 0.0f, 0.0f);
        REQUIRE(made.has_value());
        std::unique_ptr<JCGameSession> session = std::move(made.value());
        session->attach_asset_resolver(resolver);
        REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
        REQUIRE(session->start_mission(std::move(definition)).has_value());
        REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
        return session;
    };
    const auto run_ticks = [](JCGameSession &session, int ticks) {
        const JCInputFrame frame;
        for (int i = 0; i < ticks; ++i) {
            REQUIRE(session.step(frame).has_value());
        }
    };

    std::unique_ptr<JCGameSession> first = build_session();
    // The spawn path seeds the decoded prototype faction into the registry.
    CHECK(first->spawn_report() != nullptr);
    if (first->spawn_report() != nullptr) {
        CHECK(first->spawn_report()->entries.size() == 33);
        CHECK(first->spawn_report()->spawned == 33);
    }
    CHECK(first->entity_registry().size() == 33);
    int seeded = 0;
    for (const auto &[index, record] : first->entity_registry().records()) {
        if (record.kind == ActorKind::agent) {
            CHECK(record.faction == 3);
            ++seeded;
        }
    }
    CHECK(seeded == 33);
    run_ticks(*first, 180);
    const JCGameSnapshot snapshot = first->current_snapshot();
    CHECK(snapshot.agents.managed == kJcAgentPopulationBudget);
    CHECK(snapshot.agents.over_budget == 2);
    CHECK(snapshot.agents.rows.size() == kJcAgentPopulationBudget);
    std::size_t counted = 0;
    for (const std::size_t count : snapshot.agents.state_counts) {
        counted += count;
    }
    CHECK(counted == kJcAgentPopulationBudget);
    // 31 military agents at close range damage the player: the death proves
    // the fire resolution and damage landing ran.
    CHECK(snapshot.combat.deaths >= 1);

    // Two identical runs produce identical hashes and snapshots.
    std::unique_ptr<JCGameSession> second = build_session();
    run_ticks(*second, 180);
    CHECK(second->state_hash() == first->state_hash());
    CHECK(second->current_snapshot().agents == first->current_snapshot().agents);
}

// --- optional corpus gate ---------------------------------------------------

namespace {

std::filesystem::path corpus_archive_directory(const char *root) {
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    return dir;
}

} // namespace

TEST_CASE("corpus: A1M1 behaviour graph + nav graph drive an agent deterministically",
          "[agent_ai][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    auto reader = ArchiveReader::open_directory(corpus_archive_directory(root));
    REQUIRE(reader);
    const auto fsm_matches = reader.value().find_entries("universal_soldier.fsm");
    REQUIRE(!fsm_matches.empty());
    auto fsm_bytes = reader.value().read_entry(fsm_matches.front().record, "universal_soldier.fsm");
    REQUIRE(fsm_bytes);
    auto authored =
        jc_parse_fsm(std::span<const std::uint8_t>(fsm_bytes.value()), "universal_soldier.fsm");
    REQUIRE(authored);
    REQUIRE(authored.value().parsed);

    const auto spg_matches = reader.value().find_entries("st_sea_puertoprimobeach.spg");
    REQUIRE(!spg_matches.empty());
    auto spg_bytes =
        reader.value().read_entry(spg_matches.front().record, "st_sea_puertoprimobeach.spg");
    REQUIRE(spg_bytes);
    auto nav = jc_parse_ai_graph(std::span<const std::uint8_t>(spg_bytes.value()),
                                 "st_sea_puertoprimobeach.spg");
    REQUIRE(nav);
    CHECK(nav.value().node_count() == 498);
    CHECK(nav.value().edge_count() == 2866);

    const auto run = [&]() {
        JcAgentBrain brain;
        JcBehaviourRuntime behaviour;
        REQUIRE(behaviour.reset(&authored.value()));
        std::uint64_t rng = jc_agent_rng_seed(2026, 1);
        JcAgentConfig config = make_config();
        config.squad_alert_radius = 0.0f;
        for (int tick = 0; tick < 600; ++tick) {
            // 0..199 patrol (no target), then a visible target: the graph
            // drives Patrol <-> Engage deterministically.
            JcAgentSenses senses = make_senses(0.0f, 12.0f, tick >= 200);
            senses.target_alive = tick >= 200;
            senses.position = {static_cast<float>(tick) * 0.02f, 0.0f, 0.0f};
            (void)jc_agent_step(brain, true, 1.0f, senses, config, &nav.value(), &nav.value(),
                                &behaviour, rng, 1.0f / 120.0f);
        }
        std::uint64_t hash = jc_agent_brain_hash(brain);
        hash ^= behaviour.state_hash() + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
        hash ^= rng + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
        return std::pair<std::uint64_t, JcAgentActivity>{hash, brain.activity};
    };
    const auto first = run();
    const auto second = run();
    CHECK(first.first == second.first);
    CHECK(first.second == JcAgentActivity::engage);
    CHECK(authored.value().canonical_hash() != 0);
    CHECK(nav.value().canonical_hash() != 0);
}
