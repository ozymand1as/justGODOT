#pragma once

#include "archive/raw_property_reader.hpp"
#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Agent behaviour graph readers: authored `.fsm` and cooked `.bfsm`
// (docs/playability-plan.md W6.4; jcause remaster gameplay/fsm.{hpp,cpp} and
// cooked_fsm.{hpp,cpp}).
//
// The shipped `.fsm` files are ordinary Raw Property trees (the same binary
// grammar as `.bl`, decoded by archive/raw_property_reader.hpp):
//
//   _fsm
//     _variables        name -> {_type, _value}
//     _inputs           name -> {_class, _neg, _invars, _outvars}
//     _states           name -> {_action, _invars, _outvars}
//     _transitions      name -> {_inputs, _sources, _target}
//     _start_state / _done_state / _failed_state
//
// `_action` strings name either an engine action class (`CTimerInput`,
// `CVisionInput`, `CPlayAnimAction`, ...) or a cooked action stem
// (`universal_soldier/foot/s_foot.xml`). Input/action references are kept by
// name and also resolved to indices (kNoIndex when dangling); dangling
// references are reported in `unresolved`, never repaired.
//
// The shipped `.bfsm` is the cooked cache the original engine executes. Its
// container is decoded structurally (never by replaying the unknown VM):
//
//   u8   version                          (1 or 3 on the shipped set)
//   u32  start_state / done_state / failed_state
//   u32  state_count
//   state[]        u32 action_index, u32 group_index, u32 source_list_index
//   u32  input_count
//   input[]        u32 slot, u32 group, u32 class_tag (opaque)
//   u32  action_count
//   action[]       u32 value, u32 class_tag
//   trans[]        u32 target_state, u32 transition_id, u32 flag
//   u32  trailer[3] = {0, variable_count, variable_count}
//   u32  chain_count
//   chain[]        {u32 name_len, name, u8 type, value}
//   u32  group_count N
//   group[N]       u32 in_count, binding[in_count],
//                  u32 out_count, binding[out_count]
//   u32  transition_count T
//   trans_inputs[T] u32 input_count, input_index[input_count]
//   u32  source_state_count S
//   source_lists[S] u32 transition_count, transition_id[...]
//   trailing records (opaque words retained)
//   u32  action_string_count
//   action_strings[]  u32 len + ASCII
//   u32  secondary_string_count (version 3 only)
//
// Chain types: 0 untyped, 1 agent_ref, 2 vehicle_ref, 3 interest_point_ref,
// 4 float, 5 int, 6 string, 7 vector3. Parameter *names* are not stored in the
// cooked container; a binding's position is the authored parameter slot.
//
// The cooked graph can be aligned to the authored graph structurally
// (jc_align_cooked_fsm): a state bijection plus transition/input matching on
// source sets, targets and input arity. The matcher allows one dropped
// authored input, one dropped authored transition and one authored state
// removed from every source list (the universal_soldier v1 cache needs all
// three); it never repairs a graph and reports a non-unique match.
//
// Provenance: the file formats are decoded (jcause). The Godot conversion
// (extension/ai_bridge) is native-labelled. Canonical hashes are FNV-1a 64
// over source-independent fields, so repeated parses of the same bytes are
// identical and copies with different offsets hash the same.
// ---------------------------------------------------------------------------

// Sentinel for a dangling reference index.
inline constexpr std::uint32_t kJcFsmNoIndex = 0xffffffffu;

// One authored behaviour variable: the verbatim `_type` and `_value` strings
// (the value may be empty; the reader never invents a default).
struct JcFsmVariable {
    std::string name;
    std::string type;
    std::string value;
};

// One authored input node. `invars`/`outvars` map the authored parameter name
// to the variable/value string it is bound to; an empty value means
// "unbound" exactly as authored.
struct JcFsmInput {
    std::string name;
    std::string class_name;
    bool negated = false;
    std::map<std::string, std::string> invars;
    std::map<std::string, std::string> outvars;
};

struct JcFsmState {
    std::string name;
    std::string action; // action class or cooked action stem
    std::map<std::string, std::string> invars;
    std::map<std::string, std::string> outvars;
};

// One authored transition. The name lists are kept verbatim and the resolved
// index lists point at JcFsmGraph::states / ::inputs (kJcFsmNoIndex for a
// dangling reference, which is also reported in JcFsmGraph::unresolved).
struct JcFsmTransition {
    std::string name;
    std::string target;
    std::vector<std::string> inputs;
    std::vector<std::string> sources;
    std::uint32_t target_index = kJcFsmNoIndex;
    std::vector<std::uint32_t> input_indices;
    std::vector<std::uint32_t> source_indices;
};

// One parsed authored behaviour graph.
struct JcFsmGraph {
    std::string source_name;
    // True when the payload held an `_fsm` node with at least one state.
    bool parsed = false;
    // Why `parsed` is false (empty when parsed).
    std::string error;
    std::vector<JcFsmVariable> variables;
    std::vector<JcFsmInput> inputs;
    std::vector<JcFsmState> states;
    std::vector<JcFsmTransition> transitions;
    std::string start_state;
    std::string done_state;
    std::string failed_state;
    // Dangling references found while validating (never silently repaired).
    std::vector<std::string> unresolved;
    // The `_fsm` subtree exactly as authored: unknown nodes and variants stay
    // reachable here even though the typed fields above only model the
    // documented grammar. Offsets are relative to the parsed payload. Shared
    // so a graph stays copyable; the tree is immutable after the parse.
    std::shared_ptr<const RawPropertyNode> raw_root;

    const JcFsmVariable *variable(std::string_view name) const noexcept;
    const JcFsmInput *input(std::string_view name) const noexcept;
    const JcFsmState *state(std::string_view name) const noexcept;
    std::uint32_t state_index(std::string_view name) const noexcept;
    std::uint32_t input_index(std::string_view name) const noexcept;
    float number(std::string_view variable, float fallback,
                 bool *resolved = nullptr) const noexcept;
    std::string text(std::string_view variable, std::string_view fallback = {}) const;

    // True when the action string names a cooked `.bfsm` stem
    // (`foo/bar.xml` -> true, `CPlayAnimAction` -> false).
    static bool action_is_stem(std::string_view action) noexcept;
    static std::string action_stem(std::string_view action);

    // FNV-1a 64 over the canonical Raw Property tree (section order, names,
    // variant types and payloads; byte offsets are not hashed).
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one authored `.fsm` payload.
// Inputs: `bytes` is the whole payload; `source` labels errors.
// Outputs: on success the typed graph. A valid tree without `_fsm` (or with
// no states) is ok with `parsed == false` and `error` set.
// Errors (malformed): the Raw Property stream does not decode.
JCResult<JcFsmGraph> jc_parse_fsm(std::span<const std::uint8_t> bytes,
                                  std::string_view source = "fsm");

// Names of the action stems referenced by `_states`, in authored order and
// de-duplicated. These are the `.xml` stems whose cooked form is `<stem>.bfsm`.
std::vector<std::string> jc_fsm_action_stems(const JcFsmGraph &graph);

// --- cooked `.bfsm` --------------------------------------------------------

struct JcCookedBinding {
    std::uint16_t position = 0; // authored parameter slot
    std::uint32_t variable = 0; // chain index
};

struct JcCookedGroup {
    std::vector<JcCookedBinding> invars;
    std::vector<JcCookedBinding> outvars;
};

struct JcCookedVariable {
    std::string name;
    std::uint8_t type_id = 0;
    std::string type;  // authored type name implied by type_id
    std::string value; // authored text for strings/numbers
    bool is_text = false;
    bool is_number = false;
    double number = 0.0;
};

struct JcCookedInputRecord {
    std::uint32_t class_tag = 0; // opaque; one base per file, bit 0 is `_neg`
    std::uint32_t field_a = 0;   // per-input slot id (opaque)
    std::uint32_t field_b = 0;   // parameter-group index, kJcFsmNoIndex = none
};

struct JcCookedActionRecord {
    std::uint32_t class_tag = 0; // opaque base; bit 0 is the kind
    std::uint32_t value = 0;     // action-string index for stem records
    bool stem = false;           // tag bit 0: the authored action is a stem
    // Unanimous parameter-group index across referencing states (kJcFsmNoIndex
    // when unreferenced or conflicting); the per-state link stays in
    // JcCookedStateRecord::group_index.
    std::uint32_t group_index = kJcFsmNoIndex;
};

struct JcCookedStateRecord {
    std::uint32_t action_index = kJcFsmNoIndex;
    std::uint32_t group_index = kJcFsmNoIndex;
    std::uint32_t source_list_index = kJcFsmNoIndex;
};

// One cooked transition, with the tail-resolved input and source lists.
struct JcCookedTransition {
    std::uint32_t id = 0;
    std::uint32_t target_state = 0;
    std::uint32_t flag = kJcFsmNoIndex;
    std::vector<std::uint32_t> inputs;  // cooked input indices (all must be true)
    std::vector<std::uint32_t> sources; // cooked state indices
};

struct JcCookedBehaviour {
    std::string source_name;
    bool parsed = false;
    // True for version 3 graphs whose tail consumed completely.
    bool transition_graph_resolved = false;
    std::string error;
    std::uint8_t version = 0;
    std::uint32_t start_state = 0;
    std::uint32_t done_state = kJcFsmNoIndex;
    std::uint32_t failed_state = kJcFsmNoIndex;
    std::vector<JcCookedStateRecord> states;
    std::vector<JcCookedInputRecord> inputs;
    std::vector<JcCookedActionRecord> actions;
    std::vector<std::uint32_t> transition_targets;
    std::uint32_t variable_count = 0;
    bool trailer_pair_variant = false;
    std::uint32_t chain_count = 0;
    std::vector<JcCookedVariable> variables;
    std::vector<std::string> constants;
    std::vector<JcCookedGroup> groups;
    std::vector<JcCookedTransition> transitions;
    std::vector<std::vector<std::uint32_t>> source_lists;
    // Opaque words between the source lists and the action-string table,
    // retained verbatim (the transition-action tail records).
    std::vector<std::uint32_t> trailing_words;
    std::vector<std::string> action_strings;
    // Byte offsets of the decoded sections within the payload (0 = absent).
    std::size_t tail_offset = 0;
    std::size_t trailing_offset = 0;
    std::size_t action_strings_offset = 0;
    std::uint32_t stem_tag = 0;

    const JcCookedVariable *variable(std::string_view name) const noexcept;
    float number(std::string_view name, float fallback, bool *resolved = nullptr) const noexcept;
    std::string text(std::string_view name, std::string_view fallback = {}) const;
    const JcCookedActionRecord *action_for_state(std::uint32_t state) const noexcept;
    const char *action_string_for_state(std::uint32_t state) const noexcept;
    std::size_t flagged_transition_count() const noexcept;

    // FNV-1a 64 over the decoded fields in a fixed order (container version,
    // header indices, tables, chain, groups, resolved transition graph,
    // trailing words and action strings). Source name and byte offsets are
    // not hashed.
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one cooked `.bfsm` payload.
// Inputs: `bytes` is the whole payload; `source` labels errors.
// Outputs: on success the structurally decoded behaviour.
// Errors (malformed): no consistent container layout was found.
JCResult<JcCookedBehaviour> jc_parse_cooked_fsm(std::span<const std::uint8_t> bytes,
                                                std::string_view source = "bfsm");

// Structural alignment of a cooked graph with its authored graph.
struct JcCookedAlignment {
    bool validated = false;
    bool exact = false;                   // no dropped input/transition/source
    int solutions = 0;                    // 2 means "at least two"; never guessed
    std::vector<std::string> state_names; // cooked state -> authored state
    std::vector<std::string> input_names; // cooked input -> authored input
    std::string dropped_input;
    std::string dropped_transition;
    std::string dropped_source;
    std::string error;

    // FNV-1a 64 over the reported names/drops (a deterministic cross-run
    // check for the corpus).
    std::uint64_t canonical_hash() const noexcept;
};

// Aligns a cooked graph with an authored graph. The search is bounded and
// deterministic; `validated` is true only when the match is unique.
JcCookedAlignment jc_align_cooked_fsm(const JcCookedBehaviour &cooked, const JcFsmGraph &authored);

} // namespace just_godot
