// Agent behaviour graph reader tests (docs/playability-plan.md W6.4).
//
// Synthetic Raw Property `.fsm` trees and synthetic cooked `.bfsm` containers
// only, so the suite is CI-safe without the original installation. The
// optional corpus checks at the bottom are opt-in TEST_CASEs that skip
// themselves when JC_GAME_ROOT is unset; they read the installation
// read-only and commit nothing.
#include "archive/archive_reader.hpp"
#include "assets/fsm_reader.hpp"
#include "core/jc_error.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- synthetic Raw Property builders ----------------------------------------

void put_u8(Bytes &out, std::uint8_t value) {
    out.push_back(value);
}

void put_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
}

void put_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
    }
}

void put_name(Bytes &out, std::string_view name) {
    put_u32(out, static_cast<std::uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
}

Bytes named_variant(std::string_view name, Bytes variant) {
    Bytes out;
    put_name(out, name);
    out.insert(out.end(), variant.begin(), variant.end());
    return out;
}

Bytes named_child(std::string_view name, Bytes node) {
    Bytes out;
    put_name(out, name);
    out.insert(out.end(), node.begin(), node.end());
    return out;
}

Bytes section(std::uint16_t type, const std::vector<Bytes> &elements) {
    Bytes out;
    put_u16(out, type);
    put_u16(out, static_cast<std::uint16_t>(elements.size()));
    for (const Bytes &element : elements) {
        out.insert(out.end(), element.begin(), element.end());
    }
    return out;
}

Bytes node(const std::vector<Bytes> &sections) {
    Bytes out;
    put_u8(out, static_cast<std::uint8_t>(sections.size()));
    for (const Bytes &part : sections) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

Bytes variant_string(std::string_view text) {
    Bytes out;
    put_u8(out, 3); // RawPropertyVariantType::Bytes (the string carrier)
    put_u16(out, static_cast<std::uint16_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    return out;
}

Bytes variant_i32(std::int32_t value) {
    Bytes out;
    put_u8(out, 1); // RawPropertyVariantType::Int32
    put_u32(out, static_cast<std::uint32_t>(value));
    return out;
}

// A `name -> node` list section plus a `name -> variant` list section.
Bytes entry_node(const std::vector<std::pair<std::string, Bytes>> &variants,
                 const std::vector<std::pair<std::string, Bytes>> &children = {}) {
    std::vector<Bytes> sections;
    if (!children.empty()) {
        std::vector<Bytes> elements;
        for (const auto &[name, child] : children) {
            elements.push_back(named_child(name, child));
        }
        sections.push_back(section(1, elements));
    }
    if (!variants.empty()) {
        std::vector<Bytes> elements;
        for (const auto &[name, variant] : variants) {
            elements.push_back(named_variant(name, variant));
        }
        sections.push_back(section(2, elements));
    }
    return node(sections);
}

// A synthetic authored graph:
//   variables:  health(float,100), morale(int,5)
//   inputs:     see_enemy(CVisionInput, neg), patrol_done(CActionDoneInput)
//   states:     idle(CTimerInput), attack(CPlayAnimAction),
//               patrol(universal_soldier/foot/s_foot.xml)
//   transitions t0: idle -> attack on see_enemy
//               t1: attack|patrol -> idle on patrol_done
//               t_unknown: missing_state -> missing on ghost_input
//   start idle, done done, failed failed (the last two undeclared)
// `mystery` adds an unknown `_mystery` child under `_fsm` and an unknown
// `_extra` variant to the idle state, to check raw retention.
Bytes synthetic_fsm_bytes(bool mystery = false) {
    std::vector<Bytes> variable_children{
        named_child("health", entry_node({{"_type", variant_string("float")},
                                          {"_value", variant_string("100")}})),
        named_child("morale", entry_node({{"_type", variant_string("int")},
                                          {"_value", variant_string("5")}})),
    };
    std::vector<Bytes> input_children{
        named_child(
            "see_enemy",
            entry_node({{"_class", variant_string("CVisionInput")}, {"_neg", variant_i32(1)}},
                       {{"_invars", entry_node({{"fov", variant_string("120")}})}})),
        named_child("patrol_done",
                    entry_node({{"_class", variant_string("CActionDoneInput")}},
                               {{"_invars", entry_node({{"action", variant_string("patrol")}})}})),
    };
    std::vector<Bytes> state_children{
        named_child(
            "idle",
            entry_node(
                mystery
                    ? std::vector<std::pair<std::string, Bytes>>{{"_action",
                                                                  variant_string("CTimerInput")},
                                                                 {"_extra", variant_string("kept")}}
                    : std::vector<std::pair<std::string, Bytes>>{{"_action",
                                                                  variant_string("CTimerInput")}},
                {{"_outvars", entry_node({{"timer", variant_string("delay")}})}})),
        named_child("attack",
                    entry_node({{"_action", variant_string("CPlayAnimAction")}},
                               {{"_invars", entry_node({{"anim", variant_string("fire")}})}})),
        named_child("patrol",
                    entry_node({{"_action", variant_string("universal_soldier/foot/s_foot.xml")}})),
    };
    std::vector<Bytes> transition_children{
        named_child("t0", entry_node({{"_target", variant_string("attack")}},
                                     {{"_inputs", entry_node({{"see_enemy", variant_string("")}})},
                                      {"_sources", entry_node({{"idle", variant_string("")}})}})),
        named_child("t1",
                    entry_node({{"_target", variant_string("idle")}},
                               {{"_inputs", entry_node({{"patrol_done", variant_string("")}})},
                                {"_sources", entry_node({{"attack", variant_string("")},
                                                         {"patrol", variant_string("")}})}})),
        named_child(
            "t_unknown",
            entry_node({{"_target", variant_string("missing")}},
                       {{"_inputs", entry_node({{"ghost_input", variant_string("")}})},
                        {"_sources", entry_node({{"missing_state", variant_string("")}})}})),
    };

    std::vector<Bytes> fsm_sections;
    fsm_sections.push_back(
        section(1, {named_child("_variables", node({section(1, variable_children)})),
                    named_child("_inputs", node({section(1, input_children)})),
                    named_child("_states", node({section(1, state_children)})),
                    named_child("_transitions", node({section(1, transition_children)}))}));
    fsm_sections.push_back(section(2, {named_variant("_start_state", variant_string("idle")),
                                       named_variant("_done_state", variant_string("done")),
                                       named_variant("_failed_state", variant_string("failed"))}));
    Bytes fsm = node(fsm_sections);
    if (mystery) {
        // Rebuild with the unknown child appended to the `_fsm` named list.
        fsm_sections.clear();
        fsm_sections.push_back(section(
            1, {named_child("_variables", node({section(1, variable_children)})),
                named_child("_inputs", node({section(1, input_children)})),
                named_child("_states", node({section(1, state_children)})),
                named_child("_transitions", node({section(1, transition_children)})),
                named_child("_mystery",
                            node({section(2, {named_variant("opaque", variant_i32(7))})}))}));
        fsm_sections.push_back(
            section(2, {named_variant("_start_state", variant_string("idle")),
                        named_variant("_done_state", variant_string("done")),
                        named_variant("_failed_state", variant_string("failed"))}));
        fsm = node(fsm_sections);
    }
    return node({section(1, {named_child("_fsm", fsm)})});
}

// --- synthetic cooked `.bfsm` builder ---------------------------------------

void put_words(Bytes &out, const std::vector<std::uint32_t> &words) {
    for (const std::uint32_t word : words) {
        put_u32(out, word);
    }
}

// One cooked behaviour matching synthetic_fsm_bytes() minus the unknown
// transition, with one variable in the chain and an opaque trailing word
// before the action-string table.
//   states 0/1, input 0, actions 0/1, transition 0 (target 1, source 0)
//   action strings: "idle", "attack"
Bytes synthetic_cooked_bytes(std::uint8_t version, bool two_transitions = false) {
    Bytes out;
    put_u8(out, version);
    std::vector<std::uint32_t> header{
        0, 0xffffffffu, 0xffffffffu, 2, // start/done/failed/state_count
        0, 0xffffffffu, 0,              // state 0
        1, 0xffffffffu, 0xffffffffu,    // state 1
        1,                              // input_count
        0, 0xffffffffu, 5,              // input 0
        2,                              // action_count
        0, 1,                           // action 0
        1, 1,                           // action 1
    };
    if (two_transitions) {
        // state 0 owns source list 0, state 1 owns source list 1.
        header[8] = 0;
        header[11] = 1;
        header.push_back(2); // transition_count
        for (const std::uint32_t word : {1u, 0u, 0xffffffffu, 0u, 1u, 0xffffffffu}) {
            header.push_back(word);
        }
    } else {
        header.push_back(1); // transition_count
        for (const std::uint32_t word : {1u, 0u, 0xffffffffu}) {
            header.push_back(word);
        }
    }
    for (const std::uint32_t word : {0u, 1u, 1u}) { // trailer
        header.push_back(word);
    }
    put_words(out, header);
    put_u32(out, 1); // chain_count
    put_name(out, "health");
    put_u8(out, 5); // int
    put_u32(out, 100);
    std::vector<std::uint32_t> tail{
        0, // group_count
    };
    if (two_transitions) {
        for (const std::uint32_t word : {2u, 1u, 0u, 1u, 0u, 2u, 1u, 0u, 1u, 1u}) {
            tail.push_back(word);
        }
        // tail: 2 transitions, each inputs [0]; 2 source lists, list 0 -> {0},
        // list 1 -> {1}.
    } else {
        for (const std::uint32_t word : {1u, 1u, 0u, 1u, 1u, 0u}) {
            tail.push_back(word);
        }
    }
    tail.push_back(7); // opaque trailing word (tail record area)
    put_words(out, tail);
    put_u32(out, 2); // action string count
    put_name(out, "idle");
    put_name(out, "attack");
    return out;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

} // namespace

TEST_CASE("fsm: synthetic authored graph decodes its typed fields", "[fsm]") {
    const Bytes bytes = synthetic_fsm_bytes();
    auto parsed = jc_parse_fsm(span_of(bytes), "synthetic.fsm");
    REQUIRE(parsed);
    const JcFsmGraph &graph = parsed.value();
    REQUIRE(graph.parsed);
    CHECK(graph.error.empty());
    REQUIRE(graph.variables.size() == 2);
    CHECK(graph.variables[0].name == "health");
    CHECK(graph.variables[0].type == "float");
    CHECK(graph.variables[0].value == "100");
    CHECK(graph.variables[1].name == "morale");
    REQUIRE(graph.inputs.size() == 2);
    CHECK(graph.inputs[0].name == "see_enemy");
    CHECK(graph.inputs[0].class_name == "CVisionInput");
    CHECK(graph.inputs[0].negated);
    CHECK(graph.inputs[0].invars.at("fov") == "120");
    CHECK_FALSE(graph.inputs[1].negated);
    REQUIRE(graph.states.size() == 3);
    CHECK(graph.states[0].action == "CTimerInput");
    CHECK(graph.states[0].outvars.at("timer") == "delay");
    CHECK(graph.states[2].action == "universal_soldier/foot/s_foot.xml");
    REQUIRE(graph.transitions.size() == 3);
    CHECK(graph.start_state == "idle");
    CHECK(graph.done_state == "done");
    CHECK(graph.failed_state == "failed");
    CHECK(graph.state_index("attack") == 1u);
    CHECK(graph.input_index("patrol_done") == 1u);
    CHECK(graph.state_index("nope") == kJcFsmNoIndex);
    CHECK(graph.variable("health") != nullptr);
    CHECK(graph.number("health", 0.0f) == 100.0f);
    CHECK(graph.text("morale") == "5");
}

TEST_CASE("fsm: reference indices resolve and dangling references are reported", "[fsm]") {
    const Bytes bytes = synthetic_fsm_bytes();
    auto parsed = jc_parse_fsm(span_of(bytes), "synthetic.fsm");
    REQUIRE(parsed);
    const JcFsmGraph &graph = parsed.value();
    REQUIRE(graph.transitions.size() == 3);
    const JcFsmTransition &t0 = graph.transitions[0];
    CHECK(t0.target_index == 1u); // attack
    REQUIRE(t0.source_indices.size() == 1);
    CHECK(t0.source_indices[0] == 0u); // idle
    REQUIRE(t0.input_indices.size() == 1);
    CHECK(t0.input_indices[0] == 0u); // see_enemy
    const JcFsmTransition &t1 = graph.transitions[1];
    REQUIRE(t1.source_indices.size() == 2);
    CHECK(t1.source_indices[0] == 1u); // attack
    CHECK(t1.source_indices[1] == 2u); // patrol
    const JcFsmTransition &t_unknown = graph.transitions[2];
    CHECK(t_unknown.target_index == kJcFsmNoIndex);
    REQUIRE(t_unknown.source_indices.size() == 1);
    CHECK(t_unknown.source_indices[0] == kJcFsmNoIndex);
    REQUIRE(t_unknown.input_indices.size() == 1);
    CHECK(t_unknown.input_indices[0] == kJcFsmNoIndex);
    // The dangling references are named, never repaired.
    bool target_reported = false;
    bool source_reported = false;
    bool input_reported = false;
    for (const std::string &line : graph.unresolved) {
        target_reported =
            target_reported || line.find("targets unknown state 'missing'") != std::string::npos;
        source_reported = source_reported ||
                          line.find("sources unknown state 'missing_state'") != std::string::npos;
        input_reported = input_reported ||
                         line.find("references unknown input 'ghost_input'") != std::string::npos;
    }
    CHECK(target_reported);
    CHECK(source_reported);
    CHECK(input_reported);
}

TEST_CASE("fsm: unknown authored nodes are retained in the raw tree", "[fsm]") {
    const Bytes plain = synthetic_fsm_bytes(false);
    const Bytes with_mystery = synthetic_fsm_bytes(true);
    auto parsed = jc_parse_fsm(span_of(with_mystery), "synthetic.fsm");
    REQUIRE(parsed);
    const JcFsmGraph &graph = parsed.value();
    REQUIRE(graph.parsed);
    // Unknown top-level child and unknown state variant survive in raw_root.
    CHECK(graph.raw_root->find_named_child_recursive("_mystery") != nullptr);
    CHECK(graph.raw_root->find_named_variant_recursive("_extra") != nullptr);
    // The typed view is unchanged by the unknown nodes.
    CHECK(graph.states.size() == 3);
    // The canonical hash covers the raw tree, so retention is visible.
    auto plain_parsed = jc_parse_fsm(span_of(plain), "synthetic.fsm");
    REQUIRE(plain_parsed);
    CHECK(plain_parsed.value().canonical_hash() != graph.canonical_hash());
}

TEST_CASE("fsm: canonical hash is deterministic and content-sensitive", "[fsm]") {
    const Bytes bytes = synthetic_fsm_bytes();
    auto first = jc_parse_fsm(span_of(bytes), "synthetic.fsm");
    auto second = jc_parse_fsm(span_of(bytes), "another-name.fsm");
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first.value().canonical_hash() == second.value().canonical_hash());
    Bytes changed = bytes;
    // Flip the last payload byte of the start-state string ("idle" -> "idlf").
    changed[changed.size() - 1] = 'f';
    auto third = jc_parse_fsm(span_of(changed), "synthetic.fsm");
    REQUIRE(third);
    CHECK(third.value().canonical_hash() != first.value().canonical_hash());
}

TEST_CASE("fsm: malformed Raw Property input is a structured error", "[fsm]") {
    const Bytes truncated = {1, 1, 0, 1, 0};
    auto parsed = jc_parse_fsm(span_of(truncated), "broken.fsm");
    REQUIRE_FALSE(parsed);
    CHECK(parsed.error().code == JCErrorCode::malformed);
    CHECK(parsed.error().source == "broken.fsm");
}

TEST_CASE("fsm: a valid tree without _fsm reports parsed=false", "[fsm]") {
    const Bytes bytes = node({section(1, {named_child("something", node({}))})});
    auto parsed = jc_parse_fsm(span_of(bytes), "empty.fsm");
    REQUIRE(parsed);
    CHECK_FALSE(parsed.value().parsed);
    CHECK(parsed.value().error == "no '_fsm' node");
    CHECK(parsed.value().states.empty());
}

TEST_CASE("fsm: action stems are collected in authored order", "[fsm]") {
    const Bytes bytes = synthetic_fsm_bytes();
    auto parsed = jc_parse_fsm(span_of(bytes), "synthetic.fsm");
    REQUIRE(parsed);
    const std::vector<std::string> stems = jc_fsm_action_stems(parsed.value());
    REQUIRE(stems.size() == 1);
    CHECK(stems[0] == "s_foot");
    CHECK(JcFsmGraph::action_is_stem("a/b.xml"));
    CHECK_FALSE(JcFsmGraph::action_is_stem("CPlayAnimAction"));
    CHECK(JcFsmGraph::action_stem("universal_soldier/foot/s_foot.xml") == "s_foot");
}

TEST_CASE("bfsm: synthetic v1/v3 containers decode and resolve the graph", "[bfsm]") {
    for (const std::uint8_t version : {std::uint8_t{1}, std::uint8_t{3}}) {
        const Bytes bytes = synthetic_cooked_bytes(version);
        auto parsed = jc_parse_cooked_fsm(span_of(bytes), "synthetic.bfsm");
        REQUIRE(parsed);
        const JcCookedBehaviour &cooked = parsed.value();
        CHECK(cooked.parsed);
        CHECK(cooked.version == version);
        CHECK(cooked.transition_graph_resolved == (version == 3));
        REQUIRE(cooked.states.size() == 2);
        REQUIRE(cooked.inputs.size() == 1);
        REQUIRE(cooked.actions.size() == 2);
        REQUIRE(cooked.transitions.size() == 1);
        CHECK(cooked.transitions[0].target_state == 1u);
        REQUIRE(cooked.transitions[0].inputs.size() == 1);
        CHECK(cooked.transitions[0].inputs[0] == 0u);
        REQUIRE(cooked.transitions[0].sources.size() == 1);
        CHECK(cooked.transitions[0].sources[0] == 0u);
        REQUIRE(cooked.variables.size() == 1);
        CHECK(cooked.variables[0].name == "health");
        CHECK(cooked.variables[0].type == "int");
        CHECK(cooked.variables[0].number == 100.0);
        REQUIRE(cooked.action_strings.size() == 2);
        CHECK(cooked.action_strings[0] == "idle");
        CHECK(cooked.action_strings[1] == "attack");
        // The opaque tail word is retained verbatim.
        REQUIRE(cooked.trailing_words.size() == 1);
        CHECK(cooked.trailing_words[0] == 7u);
        CHECK(cooked.canonical_hash() != 0);
        // A second parse of the same bytes is identical.
        auto again = jc_parse_cooked_fsm(span_of(bytes), "synthetic.bfsm");
        REQUIRE(again);
        CHECK(again.value().canonical_hash() == cooked.canonical_hash());
        // v1 and v3 differ only by the version field, so the hashes differ.
    }
    const Bytes v1 = synthetic_cooked_bytes(1);
    const Bytes v3 = synthetic_cooked_bytes(3);
    auto parsed_v1 = jc_parse_cooked_fsm(span_of(v1), "v1.bfsm");
    auto parsed_v3 = jc_parse_cooked_fsm(span_of(v3), "v3.bfsm");
    REQUIRE(parsed_v1);
    REQUIRE(parsed_v3);
    CHECK(parsed_v1.value().canonical_hash() != parsed_v3.value().canonical_hash());
}

TEST_CASE("bfsm: alignment recovers authored state/input names", "[bfsm]") {
    const Bytes authored_bytes = synthetic_fsm_bytes();
    auto authored = jc_parse_fsm(span_of(authored_bytes), "synthetic.fsm");
    REQUIRE(authored);
    // The authored fixture has 3 states and 3 transitions; the cooked fixture
    // has 2 and 1, so use a matching authored slice for the alignment.
    JcFsmGraph slice = authored.value();
    slice.states.resize(2); // idle, attack
    slice.transitions.resize(1);
    slice.transitions[0].sources = {"idle"};
    slice.inputs.resize(1); // see_enemy
    slice.transitions[0].inputs = {"see_enemy"};
    slice.start_state = "idle";
    slice.done_state.clear();
    slice.failed_state.clear();

    const Bytes cooked_bytes = synthetic_cooked_bytes(3);
    auto cooked = jc_parse_cooked_fsm(span_of(cooked_bytes), "synthetic.bfsm");
    REQUIRE(cooked);
    JcCookedAlignment alignment = jc_align_cooked_fsm(cooked.value(), slice);
    INFO(alignment.error);
    CHECK(alignment.solutions >= 1);
    CHECK(alignment.validated);
    CHECK(alignment.exact);
    REQUIRE(alignment.state_names.size() == 2);
    CHECK(alignment.state_names[0] == "idle");
    CHECK(alignment.state_names[1] == "attack");
    REQUIRE(alignment.input_names.size() == 1);
    CHECK(alignment.input_names[0] == "see_enemy");
    CHECK(alignment.canonical_hash() != 0);
    // Deterministic across a repeated alignment.
    JcCookedAlignment again = jc_align_cooked_fsm(cooked.value(), slice);
    CHECK(again.canonical_hash() == alignment.canonical_hash());
}

TEST_CASE("bfsm: alignment reports a dropped authored input", "[bfsm]") {
    JcFsmGraph authored;
    authored.parsed = true;
    authored.states = {{"idle", "CTimerInput", {}, {}}, {"attack", "CPlayAnimAction", {}, {}}};
    authored.inputs = {{"see_enemy", "CVisionInput", false, {}, {}},
                       {"driving", "CVehicleInput", false, {}, {}}};
    JcFsmTransition first;
    first.name = "tA";
    first.target = "attack";
    first.sources = {"idle"};
    first.inputs = {"see_enemy"};
    authored.transitions.push_back(first);
    JcFsmTransition second;
    second.name = "tB";
    second.target = "idle";
    second.sources = {"attack"};
    second.inputs = {"see_enemy", "driving"};
    authored.transitions.push_back(second);
    authored.start_state = "idle";

    // Two cooked transitions with one input each: only dropping `driving`
    // leaves an arity pattern the cooked table can match, so the dropped
    // input is unique.
    const Bytes cooked_bytes = synthetic_cooked_bytes(3, true);
    auto cooked = jc_parse_cooked_fsm(span_of(cooked_bytes), "synthetic.bfsm");
    REQUIRE(cooked);
    JcCookedAlignment alignment = jc_align_cooked_fsm(cooked.value(), authored);
    INFO(alignment.error);
    CHECK(alignment.solutions >= 1);
    CHECK(alignment.dropped_input == "driving");
}

TEST_CASE("bfsm: alignment rejects mismatched graph sizes with a reason", "[bfsm]") {
    JcFsmGraph authored;
    authored.states = {{"only", "CTimerInput", {}, {}}};
    const Bytes cooked_bytes = synthetic_cooked_bytes(3);
    auto cooked = jc_parse_cooked_fsm(span_of(cooked_bytes), "synthetic.bfsm");
    REQUIRE(cooked);
    const JcCookedAlignment alignment = jc_align_cooked_fsm(cooked.value(), authored);
    CHECK(alignment.solutions == 0);
    CHECK_FALSE(alignment.validated);
    CHECK(alignment.error.find("state counts differ") != std::string::npos);
}

TEST_CASE("bfsm: malformed containers are structured errors", "[bfsm]") {
    const Bytes tiny = {3, 1, 2};
    auto parsed = jc_parse_cooked_fsm(span_of(tiny), "broken.bfsm");
    REQUIRE_FALSE(parsed);
    CHECK(parsed.error().code == JCErrorCode::malformed);
    CHECK(parsed.error().source == "broken.bfsm");

    Bytes garbage(128, 0xab);
    garbage[0] = 3;
    auto second = jc_parse_cooked_fsm(span_of(garbage), "garbage.bfsm");
    REQUIRE_FALSE(second);
    CHECK(second.error().code == JCErrorCode::malformed);
}

// --- optional corpus gates (opt-in via JC_GAME_ROOT; self-skip in CI) --------

namespace {

std::filesystem::path corpus_archive_directory(const char *root) {
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    return dir;
}

} // namespace

TEST_CASE("corpus: every shipped .fsm entry parses when JC_GAME_ROOT is set", "[fsm][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    auto reader = ArchiveReader::open_directory(corpus_archive_directory(root));
    REQUIRE(reader);
    // The archive has no suffix lookup (a query matches a full name or a
    // basename), so the .fsm census walks the SARC entry tables like the .blo
    // inventory does.
    std::vector<std::pair<PcTabRecord, std::string>> entries;
    for (const PcTabRecord &record : reader.value().table().records()) {
        const auto listed = reader.value().list_sarc(record);
        if (!listed) {
            continue;
        }
        for (const SarcEntry &entry : listed.value()) {
            if (entry.name.size() >= 4 &&
                entry.name.compare(entry.name.size() - 4, 4, ".fsm") == 0) {
                entries.emplace_back(record, entry.name);
            }
        }
    }
    REQUIRE(!entries.empty());
    // The shipped census (docs/playability-plan.md W6.4): 165 entries of 65
    // distinct names.
    CHECK(entries.size() == 165u);
    std::size_t parsed = 0;
    for (const auto &[record, name] : entries) {
        auto bytes = reader.value().read_entry(record, name);
        REQUIRE(bytes);
        auto graph = jc_parse_fsm(std::span<const std::uint8_t>(bytes.value()), name);
        INFO("entry: " << name);
        REQUIRE(graph);
        if (graph.value().parsed) {
            ++parsed;
        }
        CHECK(graph.value().parsed);
    }
    CHECK(parsed == entries.size());
}

TEST_CASE("corpus: a named A1M1 agent behaviour graph and its cooked cache parse",
          "[fsm][bfsm][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    auto reader = ArchiveReader::open_directory(corpus_archive_directory(root));
    REQUIRE(reader);
    // The authored universal_soldier graph and its v1 cooked cache.
    const auto fsm_matches = reader.value().find_entries("universal_soldier.fsm");
    REQUIRE(!fsm_matches.empty());
    auto fsm_bytes = reader.value().read_entry(fsm_matches.front().record, "universal_soldier.fsm");
    REQUIRE(fsm_bytes);
    auto authored =
        jc_parse_fsm(std::span<const std::uint8_t>(fsm_bytes.value()), "universal_soldier.fsm");
    REQUIRE(authored);
    CHECK(authored.value().parsed);
    CHECK(!authored.value().states.empty());
    CHECK(!jc_fsm_action_stems(authored.value()).empty());

    // The A1M1 beach agent's cooked cache (a named A1M1 agent graph).
    const auto beach_matches = reader.value().find_entries("a1m1_beach_boy.bfsm");
    REQUIRE(!beach_matches.empty());
    auto beach_bytes =
        reader.value().read_entry(beach_matches.front().record, "a1m1_beach_boy.bfsm");
    REQUIRE(beach_bytes);
    auto beach = jc_parse_cooked_fsm(std::span<const std::uint8_t>(beach_bytes.value()),
                                     "a1m1_beach_boy.bfsm");
    REQUIRE(beach);
    CHECK(beach.value().parsed);
    CHECK(beach.value().canonical_hash() != 0);

    // v1 alignment against the authored graph: the universal_soldier cache
    // needs the documented three edits, so only a solution is required here
    // (the exact names are reported by the alignment itself).
    const auto bf_sm_matches = reader.value().find_entries("universal_soldier.bfsm");
    REQUIRE(!bf_sm_matches.empty());
    auto cooked_bytes =
        reader.value().read_entry(bf_sm_matches.front().record, "universal_soldier.bfsm");
    REQUIRE(cooked_bytes);
    auto cooked = jc_parse_cooked_fsm(std::span<const std::uint8_t>(cooked_bytes.value()),
                                      "universal_soldier.bfsm");
    REQUIRE(cooked);
    CHECK(cooked.value().version == 1);
    const JcCookedAlignment alignment = jc_align_cooked_fsm(cooked.value(), authored.value());
    INFO(alignment.error);
    INFO("alignment: validated=" << alignment.validated << " exact=" << alignment.exact
                                 << " solutions=" << alignment.solutions
                                 << " dropped_input=" << alignment.dropped_input
                                 << " dropped_transition=" << alignment.dropped_transition
                                 << " dropped_source=" << alignment.dropped_source);
    CHECK(alignment.solutions >= 1);

    // Hashes are deterministic across two parses of the same bytes.
    auto again = jc_parse_cooked_fsm(std::span<const std::uint8_t>(cooked_bytes.value()),
                                     "universal_soldier.bfsm");
    REQUIRE(again);
    CHECK(again.value().canonical_hash() == cooked.value().canonical_hash());
    CHECK(jc_align_cooked_fsm(again.value(), authored.value()).canonical_hash() ==
          alignment.canonical_hash());
}

TEST_CASE("corpus: the cooked .bfsm census parses and resolves when JC_GAME_ROOT is set",
          "[bfsm][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    auto reader = ArchiveReader::open_directory(corpus_archive_directory(root));
    REQUIRE(reader);
    std::vector<std::pair<PcTabRecord, std::string>> entries;
    for (const PcTabRecord &record : reader.value().table().records()) {
        const auto listed = reader.value().list_sarc(record);
        if (!listed) {
            continue;
        }
        for (const SarcEntry &entry : listed.value()) {
            if (entry.name.size() >= 5 &&
                entry.name.compare(entry.name.size() - 5, 5, ".bfsm") == 0) {
                entries.emplace_back(record, entry.name);
            }
        }
    }
    // The verified shipped census (jcause cooked_fsm_tests, N10.23): all
    // 10,513 entries parse and 9,891 version-3 graphs resolve. (The older
    // plan figures 10,478 / 9,860 predate the corrected tail grammar.)
    CHECK(entries.size() == 10513u);
    std::size_t parsed = 0;
    std::size_t resolved = 0;
    for (const auto &[record, name] : entries) {
        auto bytes = reader.value().read_entry(record, name);
        REQUIRE(bytes);
        auto cooked = jc_parse_cooked_fsm(std::span<const std::uint8_t>(bytes.value()), name);
        if (!cooked) {
            continue;
        }
        ++parsed;
        if (cooked.value().transition_graph_resolved) {
            ++resolved;
        }
    }
    INFO("cooked entries=" << entries.size() << " parsed=" << parsed << " resolved=" << resolved);
    CHECK(parsed == 10513u);
    CHECK(resolved == 9891u);
}
