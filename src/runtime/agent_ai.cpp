#include "runtime/agent_ai.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding rule as the other seams: fixed field order, floats by
// IEEE-754 bit pattern, strings length-prefixed and complete. File-local by
// design (the seams do not share a hash utility).

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1u : 0u);
}

void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, text.size());
    for (const char c : text) {
        mix_byte(hash, static_cast<std::uint8_t>(c));
    }
}

// --- small vector helpers (float math only) ---------------------------------

using V3 = std::array<float, 3>;

V3 v_add(const V3 &a, const V3 &b) noexcept {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}
V3 v_sub(const V3 &a, const V3 &b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}
V3 v_mul(const V3 &a, float s) noexcept {
    return {a[0] * s, a[1] * s, a[2] * s};
}
float v_dot(const V3 &a, const V3 &b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
float v_length(const V3 &a) noexcept {
    return std::sqrt(v_dot(a, a));
}

V3 v_normalized(const V3 &a) noexcept {
    const float length = v_length(a);
    if (!(length > 1e-20f)) {
        return {0.0f, 0.0f, 0.0f};
    }
    return v_mul(a, 1.0f / length);
}

V3 to_v3(const JcVec3f &value) noexcept {
    return {value.x, value.y, value.z};
}

// --- bound numeric parameter resolution ------------------------------------

// Parses a complete float literal (surrounding spaces allowed).
bool parse_float(std::string_view text, float &out) noexcept {
    std::string copy(text);
    if (copy.empty()) {
        return false;
    }
    char *end = nullptr;
    const float value = std::strtof(copy.c_str(), &end);
    if (end == copy.c_str()) {
        return false;
    }
    while (*end == ' ' || *end == '\t') {
        ++end;
    }
    if (*end != '\0') {
        return false;
    }
    out = value;
    return true;
}

// A bound value is either a literal or the name of an authored variable.
bool resolve_number(const JcFsmGraph &graph, std::string_view text, float &out) noexcept {
    if (parse_float(text, out)) {
        return true;
    }
    const JcFsmVariable *variable = graph.variable(text);
    return variable != nullptr && parse_float(variable->value, out);
}

// The authored parameter names with a documented numeric meaning, tried in
// order. Any other invar falls back to the first resolvable number in map
// order (deterministic: std::map is sorted by name).
constexpr std::string_view kAuthoredNumberParams[] = {
    "time", "delay", "seconds", "duration", "threshold", "distance", "value", "health",
};

bool authored_bound_number(const JcFsmGraph &graph, const JcFsmInput &input, float &out) noexcept {
    for (const std::string_view name : kAuthoredNumberParams) {
        const auto it = input.invars.find(std::string(name));
        if (it != input.invars.end() && resolve_number(graph, it->second, out)) {
            return true;
        }
    }
    for (const auto &[name, value] : input.invars) {
        (void)name;
        if (resolve_number(graph, value, out)) {
            return true;
        }
    }
    return false;
}

bool cooked_bound_number(const JcCookedFsmMachine &machine, std::uint32_t input,
                         float &out) noexcept {
    const JcCookedBehaviour &graph = *machine.graph;
    if (input < graph.inputs.size()) {
        const std::uint32_t group_index = graph.inputs[input].field_b;
        if (group_index != kJcFsmNoIndex && group_index < graph.groups.size()) {
            const JcCookedGroup &group = graph.groups[group_index];
            const JcCookedBinding *binding = nullptr;
            for (const JcCookedBinding &candidate : group.invars) {
                if (candidate.position == 0) {
                    binding = &candidate;
                    break;
                }
            }
            if (binding == nullptr && !group.invars.empty()) {
                binding = &group.invars.front();
            }
            if (binding != nullptr && binding->variable < graph.variables.size()) {
                const JcCookedVariable &variable = graph.variables[binding->variable];
                if (variable.is_number) {
                    out = static_cast<float>(variable.number);
                    return true;
                }
                if (parse_float(variable.value, out)) {
                    return true;
                }
            }
        }
    }
    // Authored fallback through the name join.
    if (machine.names != nullptr) {
        const JcFsmInput *authored = nullptr;
        if (machine.alignment != nullptr && machine.alignment->validated &&
            input < machine.alignment->input_names.size() &&
            !machine.alignment->input_names[input].empty()) {
            authored = machine.names->input(machine.alignment->input_names[input]);
        } else if (machine.names->inputs.size() == graph.inputs.size()) {
            authored = &machine.names->inputs[input];
        }
        if (authored != nullptr) {
            return authored_bound_number(*machine.names, *authored, out);
        }
    }
    return false;
}

// Evaluates one input class from the context. `has_bound`/`bound` is the
// numeric parameter (timer deadline seconds, proximity distance squared,
// health threshold). Timer uses the machine's per-input elapsed seconds.
bool evaluate_kind(JcFsmInputKind kind, bool has_bound, float bound,
                   const JcFsmInputContext &context, float timer_elapsed) noexcept {
    switch (kind) {
    case JcFsmInputKind::timer:
        return has_bound && timer_elapsed >= std::max(0.0f, bound);
    case JcFsmInputKind::action_done:
        return context.action_done;
    case JcFsmInputKind::action_failed:
        return context.action_failed;
    case JcFsmInputKind::vision:
        return context.sees_target && context.target_alive;
    case JcFsmInputKind::event:
        return context.event;
    case JcFsmInputKind::agent_comms:
        return context.agent_comms;
    case JcFsmInputKind::interest_point:
        return context.interest_point;
    case JcFsmInputKind::action_point:
        return context.action_point;
    case JcFsmInputKind::got_punched:
        return context.got_punched;
    case JcFsmInputKind::player:
        return context.player;
    case JcFsmInputKind::proximity:
        return has_bound && context.target_distance2 < bound;
    case JcFsmInputKind::has_target:
        return context.has_target;
    case JcFsmInputKind::health:
        return has_bound && context.health_ratio < bound;
    case JcFsmInputKind::unknown:
        break;
    }
    return false;
}

float clamp_dt(float dt) noexcept {
    if (!(dt > 0.0f) || !std::isfinite(dt)) {
        return 0.0f;
    }
    return std::min(dt, 0.25f);
}

// State-entry action accounting for the cooked machine.
void note_cooked_action(JcCookedFsmMachine &machine) noexcept {
    const std::string_view name = machine.current_action_name();
    if (name == "CPlayAnimAction") {
        ++machine.play_anim_actions;
    } else if (!name.empty()) {
        // Any other action class or cooked stem is inert in the native
        // interpreter: no gameplay effect is invented for it.
        ++machine.unknown_actions;
    }
}

} // namespace

// --- deterministic stream ---------------------------------------------------

std::uint64_t jc_agent_rng_seed(std::uint64_t world_seed, std::uint64_t agent_key) noexcept {
    return world_seed ^ (agent_key + 1ull) * kJcAgentRngSeedMix;
}

std::uint64_t jc_splitmix64_next(std::uint64_t &state) noexcept {
    state += 0x9e3779b97f4a7c15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

float jc_splitmix64_unit(std::uint64_t &state) noexcept {
    return static_cast<float>(jc_splitmix64_next(state) >> 40) * (1.0f / 16777216.0f);
}

// --- behaviour input classes ------------------------------------------------

JcFsmInputKind jc_fsm_input_kind(std::string_view class_name) noexcept {
    // The classes the reference native runtime models (fsm.cpp
    // fsm_input_class_supported) plus the proximity/health/has-target
    // templates of the cooked runtime.
    if (class_name == "CTimerInput") {
        return JcFsmInputKind::timer;
    }
    if (class_name == "CActionDoneInput") {
        return JcFsmInputKind::action_done;
    }
    if (class_name == "CActionFailedInput") {
        return JcFsmInputKind::action_failed;
    }
    if (class_name == "CVisionInput") {
        return JcFsmInputKind::vision;
    }
    if (class_name == "CEventInput") {
        return JcFsmInputKind::event;
    }
    if (class_name == "CAgentCommsInput") {
        return JcFsmInputKind::agent_comms;
    }
    if (class_name == "CInterestPointInput") {
        return JcFsmInputKind::interest_point;
    }
    if (class_name == "CActionPointInput") {
        return JcFsmInputKind::action_point;
    }
    if (class_name == "CGotPunchedInput") {
        return JcFsmInputKind::got_punched;
    }
    if (class_name == "CPlayerInput") {
        return JcFsmInputKind::player;
    }
    if (class_name == "CProximityInput") {
        return JcFsmInputKind::proximity;
    }
    if (class_name == "CHasTargetInput") {
        return JcFsmInputKind::has_target;
    }
    if (class_name == "CHealthInput") {
        return JcFsmInputKind::health;
    }
    return JcFsmInputKind::unknown;
}

const char *jc_fsm_input_kind_name(JcFsmInputKind kind) noexcept {
    switch (kind) {
    case JcFsmInputKind::unknown:
        return "unknown";
    case JcFsmInputKind::timer:
        return "timer";
    case JcFsmInputKind::action_done:
        return "action_done";
    case JcFsmInputKind::action_failed:
        return "action_failed";
    case JcFsmInputKind::vision:
        return "vision";
    case JcFsmInputKind::event:
        return "event";
    case JcFsmInputKind::agent_comms:
        return "agent_comms";
    case JcFsmInputKind::interest_point:
        return "interest_point";
    case JcFsmInputKind::action_point:
        return "action_point";
    case JcFsmInputKind::got_punched:
        return "got_punched";
    case JcFsmInputKind::player:
        return "player";
    case JcFsmInputKind::proximity:
        return "proximity";
    case JcFsmInputKind::has_target:
        return "has_target";
    case JcFsmInputKind::health:
        return "health";
    }
    return "unknown";
}

// --- authored `.fsm` machine ------------------------------------------------

std::vector<bool> jc_fsm_evaluate_inputs(const JcFsmGraph &graph, const JcFsmInputContext &context,
                                         std::uint64_t *unknown) {
    std::vector<bool> truth(graph.inputs.size(), false);
    for (std::size_t i = 0; i < graph.inputs.size(); ++i) {
        const JcFsmInput &input = graph.inputs[i];
        const JcFsmInputKind kind = jc_fsm_input_kind(input.class_name);
        if (kind == JcFsmInputKind::unknown) {
            if (unknown != nullptr) {
                ++*unknown;
            }
            continue;
        }
        float bound = 0.0f;
        const bool has_bound = authored_bound_number(graph, input, bound);
        bool value = evaluate_kind(kind, has_bound, bound, context, context.elapsed_seconds);
        if (input.negated) {
            value = !value;
        }
        truth[i] = value;
    }
    return truth;
}

void JcFsmMachine::reset(const JcFsmGraph &graph_, std::uint32_t start) noexcept {
    graph = &graph_;
    state = start;
    if (state >= graph_.states.size()) {
        state = kJcFsmNoIndex;
    }
    if (state == kJcFsmNoIndex && !graph_.states.empty()) {
        const std::uint32_t authored = graph_.state_index(graph_.start_state);
        state = authored != kJcFsmNoIndex ? authored : 0u;
    }
    state_time = 0.0f;
    timer_elapsed.assign(graph_.inputs.size(), 0.0f);
    input_truth.assign(graph_.inputs.size(), false);
    transitions_taken = 0;
    last_transition = kJcFsmNoIndex;
    unknown_inputs = 0;
    timer_inputs = 0;
    proximity_inputs = 0;
}

bool JcFsmMachine::step(const std::vector<bool> &truth) noexcept {
    if (graph == nullptr || state >= graph->states.size()) {
        return false;
    }
    std::uint32_t next = state;
    std::uint32_t fired = kJcFsmNoIndex;
    for (std::uint32_t t = 0; t < graph->transitions.size(); ++t) {
        const JcFsmTransition &transition = graph->transitions[t];
        if (std::find(transition.source_indices.begin(), transition.source_indices.end(), state) ==
            transition.source_indices.end()) {
            continue;
        }
        bool fire = true;
        for (const std::uint32_t input : transition.input_indices) {
            if (input >= truth.size() || !truth[input]) {
                fire = false;
                break;
            }
        }
        if (fire) {
            next = transition.target_index;
            fired = t;
        }
    }
    if (fired == kJcFsmNoIndex) {
        return false;
    }
    last_transition = fired;
    if (next == state || next >= graph->states.size()) {
        return false;
    }
    state = next;
    state_time = 0.0f;
    std::fill(timer_elapsed.begin(), timer_elapsed.end(), 0.0f);
    ++transitions_taken;
    return true;
}

bool JcFsmMachine::tick(const JcFsmInputContext &context, float dt) noexcept {
    if (graph == nullptr) {
        return false;
    }
    const float elapsed_dt = clamp_dt(dt);
    state_time += elapsed_dt;
    for (float &timer : timer_elapsed) {
        timer += elapsed_dt;
    }
    std::vector<bool> truth(graph->inputs.size(), false);
    for (std::size_t i = 0; i < graph->inputs.size(); ++i) {
        const JcFsmInput &input = graph->inputs[i];
        const JcFsmInputKind kind = jc_fsm_input_kind(input.class_name);
        if (kind == JcFsmInputKind::unknown) {
            ++unknown_inputs;
            continue;
        }
        if (kind == JcFsmInputKind::timer) {
            ++timer_inputs;
        } else if (kind == JcFsmInputKind::proximity) {
            ++proximity_inputs;
        }
        float bound = 0.0f;
        const bool has_bound = authored_bound_number(*graph, input, bound);
        const float elapsed = i < timer_elapsed.size() ? timer_elapsed[i] : 0.0f;
        bool value = evaluate_kind(kind, has_bound, bound, context, elapsed);
        if (input.negated) {
            value = !value;
        }
        truth[i] = value;
    }
    input_truth = truth;
    return step(truth);
}

const JcFsmState *JcFsmMachine::current_state() const noexcept {
    if (graph == nullptr || state >= graph->states.size()) {
        return nullptr;
    }
    return &graph->states[state];
}

std::uint64_t JcFsmMachine::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bool(hash, graph != nullptr);
    mix_u32(hash, state);
    mix_u32(hash, static_cast<std::uint32_t>(graph != nullptr ? graph->states.size() : 0));
    mix_u32(hash, static_cast<std::uint32_t>(timer_elapsed.size()));
    for (const float timer : timer_elapsed) {
        mix_f32(hash, timer);
    }
    mix_u64(hash, transitions_taken);
    mix_u32(hash, last_transition);
    mix_u64(hash, unknown_inputs);
    return hash;
}

// --- cooked `.bfsm` machine ------------------------------------------------

void JcCookedFsmMachine::reset(const JcCookedBehaviour &graph_, const JcFsmGraph *names_,
                               const JcCookedAlignment *alignment_) noexcept {
    graph = &graph_;
    names = names_;
    alignment = alignment_;
    state = graph_.start_state;
    if (graph_.states.empty() || state >= graph_.states.size()) {
        state = 0;
    }
    state_time = 0.0f;
    timer_elapsed.assign(graph_.inputs.size(), 0.0f);
    input_truth.assign(graph_.inputs.size(), false);
    input_kinds.assign(graph_.inputs.size(), static_cast<std::int8_t>(JcFsmInputKind::unknown));
    for (std::size_t i = 0; i < graph_.inputs.size(); ++i) {
        JcFsmInputKind kind = JcFsmInputKind::unknown;
        if (names != nullptr) {
            const JcFsmInput *authored = nullptr;
            if (alignment != nullptr && alignment->validated && i < alignment->input_names.size() &&
                !alignment->input_names[i].empty()) {
                authored = names->input(alignment->input_names[i]);
            } else if (names->inputs.size() == graph_.inputs.size()) {
                authored = &names->inputs[i];
            }
            if (authored != nullptr) {
                kind = jc_fsm_input_kind(authored->class_name);
            }
        }
        input_kinds[i] = static_cast<std::int8_t>(kind);
    }
    numbers.clear();
    texts.clear();
    for (const JcCookedVariable &variable : graph_.variables) {
        if (variable.is_number) {
            numbers[variable.name] = static_cast<float>(variable.number);
        } else {
            texts[variable.name] = variable.value;
        }
    }
    transitions_taken = 0;
    transitions_fired = 0;
    last_transition_id = kJcFsmNoIndex;
    unknown_inputs = 0;
    unknown_actions = 0;
    play_anim_actions = 0;
    tail_skips = 0;
    note_cooked_action(*this);
}

bool JcCookedFsmMachine::step(const std::vector<bool> &truth) noexcept {
    if (graph == nullptr) {
        return false;
    }
    std::uint32_t next = state;
    std::uint32_t fired = kJcFsmNoIndex;
    for (const JcCookedTransition &transition : graph->transitions) {
        if (std::find(transition.sources.begin(), transition.sources.end(), state) ==
            transition.sources.end()) {
            continue;
        }
        bool fire = true;
        for (const std::uint32_t input : transition.inputs) {
            if (input >= truth.size() || !truth[input]) {
                fire = false;
                break;
            }
        }
        if (!fire) {
            continue;
        }
        // The tail executor is not decoded: a flagged transition is a
        // documented skip, counted so a native runner can see it.
        if (transition.flag != kJcFsmNoIndex) {
            ++tail_skips;
        }
        next = transition.target_state;
        fired = transition.id;
    }
    if (fired == kJcFsmNoIndex) {
        return false;
    }
    last_transition_id = fired;
    ++transitions_fired;
    if (next == state) {
        return false;
    }
    state = next;
    state_time = 0.0f;
    std::fill(timer_elapsed.begin(), timer_elapsed.end(), 0.0f);
    ++transitions_taken;
    note_cooked_action(*this);
    return true;
}

bool JcCookedFsmMachine::tick(const JcFsmInputContext &context, float dt) noexcept {
    if (graph == nullptr) {
        return false;
    }
    const float elapsed_dt = clamp_dt(dt);
    state_time += elapsed_dt;
    for (float &timer : timer_elapsed) {
        timer += elapsed_dt;
    }
    std::vector<bool> truth(graph->inputs.size(), false);
    for (std::size_t i = 0; i < graph->inputs.size(); ++i) {
        const JcFsmInputKind kind = static_cast<JcFsmInputKind>(input_kinds[i]);
        if (kind == JcFsmInputKind::unknown) {
            ++unknown_inputs;
            continue;
        }
        float bound = 0.0f;
        const bool has_bound = cooked_bound_number(*this, static_cast<std::uint32_t>(i), bound);
        const float elapsed = i < timer_elapsed.size() ? timer_elapsed[i] : 0.0f;
        bool value = evaluate_kind(kind, has_bound, bound, context, elapsed);
        // The cooked class tag's bit 0 is `_neg`; the authored join carries
        // the same flag, so apply it from the name schema when available.
        if (names != nullptr) {
            const JcFsmInput *authored = nullptr;
            if (alignment != nullptr && alignment->validated && i < alignment->input_names.size() &&
                !alignment->input_names[i].empty()) {
                authored = names->input(alignment->input_names[i]);
            } else if (names->inputs.size() == graph->inputs.size()) {
                authored = &names->inputs[i];
            }
            if (authored != nullptr && authored->negated) {
                value = !value;
            }
        }
        truth[i] = value;
    }
    input_truth = truth;
    return step(truth);
}

const JcCookedActionRecord *JcCookedFsmMachine::current_action() const noexcept {
    return graph != nullptr ? graph->action_for_state(state) : nullptr;
}

std::string_view JcCookedFsmMachine::current_action_name() const noexcept {
    if (graph == nullptr) {
        return {};
    }
    if (names != nullptr) {
        const JcFsmState *authored = nullptr;
        if (alignment != nullptr && alignment->validated && state < alignment->state_names.size() &&
            !alignment->state_names[state].empty()) {
            authored = names->state(alignment->state_names[state]);
        } else if (names->states.size() == graph->states.size() && state < names->states.size()) {
            authored = &names->states[state];
        }
        if (authored != nullptr && !authored->action.empty()) {
            return authored->action;
        }
    }
    const char *action = graph->action_string_for_state(state);
    return action != nullptr ? std::string_view(action) : std::string_view();
}

std::string_view JcCookedFsmMachine::current_state_name() const noexcept {
    if (graph == nullptr || names == nullptr) {
        return {};
    }
    if (alignment != nullptr && alignment->validated && state < alignment->state_names.size() &&
        !alignment->state_names[state].empty()) {
        return alignment->state_names[state];
    }
    if (names->states.size() == graph->states.size() && state < names->states.size()) {
        return names->states[state].name;
    }
    return {};
}

std::uint64_t JcCookedFsmMachine::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bool(hash, graph != nullptr);
    mix_bool(hash, names != nullptr);
    mix_bool(hash, alignment != nullptr && alignment->validated);
    mix_u32(hash, state);
    mix_u32(hash, static_cast<std::uint32_t>(timer_elapsed.size()));
    for (const float timer : timer_elapsed) {
        mix_f32(hash, timer);
    }
    mix_u64(hash, transitions_taken);
    mix_u64(hash, transitions_fired);
    mix_u32(hash, last_transition_id);
    mix_u64(hash, unknown_inputs);
    mix_u64(hash, unknown_actions);
    mix_u64(hash, play_anim_actions);
    mix_u64(hash, tail_skips);
    mix_u32(hash, static_cast<std::uint32_t>(numbers.size()));
    for (const auto &[name, value] : numbers) {
        mix_text(hash, name);
        mix_f32(hash, value);
    }
    mix_u32(hash, static_cast<std::uint32_t>(texts.size()));
    for (const auto &[name, value] : texts) {
        mix_text(hash, name);
        mix_text(hash, value);
    }
    return hash;
}

// --- behaviour runtime -----------------------------------------------------

bool JcBehaviourRuntime::reset(const JcFsmGraph *authored_graph,
                               const JcCookedBehaviour *cooked_graph,
                               const JcCookedAlignment *alignment) noexcept {
    has_authored = authored_graph != nullptr && authored_graph->parsed;
    has_cooked =
        cooked_graph != nullptr && cooked_graph->parsed && cooked_graph->transition_graph_resolved;
    if (has_authored) {
        authored.reset(*authored_graph);
    }
    if (has_cooked) {
        cooked.reset(*cooked_graph, has_authored ? authored_graph : nullptr, alignment);
    }
    return has_authored || has_cooked;
}

bool JcBehaviourRuntime::tick(const JcFsmInputContext &context, float dt) noexcept {
    // Reference order (N10.15 block, then N10.16 block): both machines
    // advance when both are attached; the cooked state is the authoritative
    // override read-out.
    bool changed = false;
    if (has_authored) {
        changed = authored.tick(context, dt) || changed;
    }
    if (has_cooked) {
        changed = cooked.tick(context, dt) || changed;
    }
    return changed;
}

std::string_view JcBehaviourRuntime::current_state_name() const noexcept {
    if (has_cooked) {
        const std::string_view name = cooked.current_state_name();
        if (!name.empty()) {
            return name;
        }
    }
    if (has_authored) {
        const JcFsmState *state = authored.current_state();
        if (state != nullptr) {
            return state->name;
        }
    }
    return {};
}

std::uint64_t JcBehaviourRuntime::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bool(hash, has_authored);
    mix_bool(hash, has_cooked);
    mix_u64(hash, authored.state_hash());
    mix_u64(hash, cooked.state_hash());
    return hash;
}

// --- agent brain -----------------------------------------------------------

const char *jc_agent_activity_name(JcAgentActivity activity) noexcept {
    switch (activity) {
    case JcAgentActivity::idle:
        return "idle";
    case JcAgentActivity::patrol:
        return "patrol";
    case JcAgentActivity::alert:
        return "alert";
    case JcAgentActivity::engage:
        return "engage";
    case JcAgentActivity::search:
        return "search";
    case JcAgentActivity::dead:
        return "dead";
    }
    return "unknown";
}

JcAnimState jc_agent_anim_state(JcAgentActivity activity) noexcept {
    switch (activity) {
    case JcAgentActivity::idle:
        return JcAnimState::Idle;
    case JcAgentActivity::patrol:
        return JcAnimState::Walk;
    case JcAgentActivity::alert:
        return JcAnimState::Aim;
    case JcAgentActivity::engage:
        return JcAnimState::Fire;
    case JcAgentActivity::search:
        return JcAnimState::Walk;
    case JcAgentActivity::dead:
        return JcAnimState::Dead;
    }
    return JcAnimState::Idle;
}

const char *jc_faction_name(int faction) noexcept {
    switch (faction) {
    case 0:
        return "civilian";
    case 1:
        return "neutral";
    case 2:
        return "key-character";
    case 3:
        return "military";
    case 4:
        return "police";
    case 5:
        return "guerilla";
    case 6:
        return "black-ops";
    case 7:
        return "montano";
    default:
        return "unknown";
    }
}

int jc_faction_hostility(int faction) noexcept {
    // Reference native policy (agent_data.cpp faction_hostility): Rico is a
    // guerilla, so military/police/black-ops/montano are hostile and the rest
    // (civilian, neutral, key character, guerilla) are not. Unknown ids are
    // not hostile. This is a policy over decoded faction ids, not a decoded
    // relation matrix.
    switch (faction) {
    case 3:
    case 4:
    case 6:
    case 7:
        return 1;
    default:
        return 0;
    }
}

void jc_agent_alert(JcAgentBrain &brain, const std::array<float, 3> &target,
                    float reaction_delay) noexcept {
    if (brain.activity == JcAgentActivity::dead || brain.activity == JcAgentActivity::engage) {
        return;
    }
    if (brain.activity != JcAgentActivity::alert) {
        brain.activity = JcAgentActivity::alert;
        brain.state_time = 0.0f;
        brain.reaction = std::max(0.01f, reaction_delay);
        brain.aim = 0.0f;
    }
    brain.has_last_known = true;
    brain.last_known = target;
}

JcAgentDecision jc_agent_step(JcAgentBrain &brain, bool alive, float health_fraction,
                              const JcAgentSenses &senses, const JcAgentConfig &config,
                              const JcAiGraph *patrol_graph, const JcAiGraph *cover_graph,
                              JcBehaviourRuntime *behaviour, std::uint64_t &rng_state,
                              float dt) noexcept {
    JcAgentDecision out;
    const float step = clamp_dt(dt);
    brain.state_time += step;
    brain.cooldown = std::max(0.0f, brain.cooldown - step);

    if (config.magazine > 0) {
        if (brain.reloading) {
            brain.reload_timer = std::max(0.0f, brain.reload_timer - step);
            if (brain.reload_timer <= 1e-4f) {
                brain.reloading = false;
                brain.ammo = config.magazine;
            }
        } else if (brain.ammo <= 0) {
            brain.ammo = config.magazine;
        }
    }

    if (!alive) {
        if (brain.activity != JcAgentActivity::dead) {
            brain.activity = JcAgentActivity::dead;
            out.state_changed = true;
        }
        return out;
    }

    const auto change = [&](JcAgentActivity next) {
        if (brain.activity == next) {
            return;
        }
        brain.activity = next;
        brain.state_time = 0.0f;
        out.state_changed = true;
    };

    const V3 position = senses.position;
    const V3 eye = v_add(position, V3{0.0f, 1.55f, 0.0f});

    // A cover break continues even when moving breaks line of sight.
    if (brain.seeking_cover) {
        brain.cover_seek_time += step;
        const V3 delta = v_sub(brain.engage_cover_target, position);
        const float distance = v_length(delta);
        out.seeking_cover = true;
        out.has_aim = true;
        const V3 to_target = v_sub(senses.target, eye);
        const float flat = std::sqrt(to_target[0] * to_target[0] + to_target[2] * to_target[2]);
        out.aim_yaw = std::atan2(to_target[0], to_target[2]);
        out.aim_pitch = std::atan2(to_target[1], flat);
        if (distance <= 1.5f || brain.cover_seek_time >= config.engage_cover_seek_seconds) {
            brain.seeking_cover = false;
            brain.cover_cooldown = std::max(0.0f, config.engage_cover_cooldown);
            out.cover_arrived = true;
        } else {
            out.move = true;
            out.move_direction = v_normalized(delta);
            return out;
        }
    }

    bool in_fov = true;
    if (config.fov_degrees > 0.0f && config.fov_degrees < 359.0f) {
        V3 flat = v_sub(senses.target, eye);
        flat[1] = 0.0f;
        const V3 facing = v_normalized(senses.forward);
        const V3 to_target = v_normalized(flat);
        const float half = config.fov_degrees * 0.5f * 3.14159265359f / 180.0f;
        in_fov = v_dot(facing, to_target) >= std::cos(half);
    }
    const bool sees_target = senses.target_alive && senses.line_of_sight &&
                             senses.distance <= config.detect_range && in_fov && senses.ai_sighted;

    if (sees_target) {
        brain.last_known = senses.target;
        brain.has_last_known = true;
        if (brain.activity != JcAgentActivity::engage && brain.activity != JcAgentActivity::alert) {
            change(JcAgentActivity::alert);
            brain.reaction = std::max(0.01f, config.reaction_time);
            brain.aim = 0.0f;
        }
        if (brain.activity == JcAgentActivity::alert) {
            brain.reaction -= step;
            if (brain.reaction <= 0.0f) {
                change(JcAgentActivity::engage);
            }
        }
        if (brain.activity == JcAgentActivity::engage) {
            if (config.engage_cover) {
                brain.cover_cooldown = std::max(0.0f, brain.cover_cooldown - step);
                const float cover_radius =
                    cover_graph != nullptr && config.cover_radius > 0.0f
                        ? std::min(config.engage_cover_radius, config.cover_radius)
                        : config.engage_cover_radius;
                if (!brain.seeking_cover && brain.cover_cooldown <= 0.0f &&
                    health_fraction < config.engage_cover_health && cover_graph != nullptr &&
                    cover_radius > 0.0f) {
                    const std::size_t cover = cover_graph->nearest_cover(
                        {position[0], position[1], position[2]}, cover_radius);
                    if (cover < cover_graph->node_count()) {
                        const V3 goal = to_v3(cover_graph->nodes[cover].position);
                        if (v_length(v_sub(goal, position)) > 1.5f) {
                            brain.seeking_cover = true;
                            brain.cover_seek_time = 0.0f;
                            brain.engage_cover_target = goal;
                            out.cover_started = true;
                        }
                    }
                }
            }
            brain.aim = std::min(config.aim_time, brain.aim + step);
            const V3 to_target = v_sub(senses.target, eye);
            const float flat = std::sqrt(to_target[0] * to_target[0] + to_target[2] * to_target[2]);
            out.has_aim = true;
            out.aim_yaw = std::atan2(to_target[0], to_target[2]);
            out.aim_pitch = std::atan2(to_target[1], flat);
            if (brain.aim >= config.aim_time && brain.cooldown <= 0.0f && !brain.reloading &&
                senses.distance <= config.fire_range) {
                if (brain.burst_left <= 0) {
                    brain.burst_left = std::max(1, config.burst);
                }
                out.fire = true;
                --brain.burst_left;
                ++brain.shots;
                if (config.magazine > 0 && brain.ammo > 0) {
                    --brain.ammo;
                    if (brain.ammo <= 0) {
                        brain.reloading = true;
                        brain.reload_timer = std::max(0.01f, config.reload_time);
                        ++brain.reloads;
                    }
                }
                brain.cooldown = config.fire_interval;
                if (brain.burst_left <= 0) {
                    brain.cooldown += config.burst_pause;
                }
            }
            if (senses.distance > config.engage_distance) {
                out.move = true;
                out.move_direction = v_normalized(v_sub(senses.target, position));
            }
        }
    } else {
        if (brain.activity == JcAgentActivity::engage || brain.activity == JcAgentActivity::alert) {
            change(JcAgentActivity::search);
            brain.aim = 0.0f;
            brain.has_cover_target = false;
            if (cover_graph != nullptr && config.cover_radius > 0.0f) {
                const std::size_t cover = cover_graph->nearest_cover(
                    {position[0], position[1], position[2]}, config.cover_radius);
                if (cover < cover_graph->node_count()) {
                    brain.cover_target = to_v3(cover_graph->nodes[cover].position);
                    brain.has_cover_target = true;
                }
            }
        }
        if (brain.activity == JcAgentActivity::search) {
            const V3 destination = brain.has_cover_target ? brain.cover_target : brain.last_known;
            const bool arrived =
                !brain.has_last_known || v_length(v_sub(destination, position)) < 1.4f;
            if (arrived || brain.state_time > config.search_seconds) {
                change(JcAgentActivity::patrol);
                brain.has_patrol_target = false;
                brain.has_cover_target = false;
                brain.patrol_wait = 0.4f + jc_splitmix64_unit(rng_state) * 1.2f;
            } else {
                out.has_aim = true;
                out.move = true;
                out.move_direction = v_normalized(v_sub(destination, position));
                out.aim_yaw = std::atan2(out.move_direction[0], out.move_direction[2]);
                out.aim_pitch = 0.0f;
            }
        } else {
            if (brain.activity != JcAgentActivity::patrol) {
                change(JcAgentActivity::patrol);
            }
            if (!brain.has_patrol_target) {
                if (brain.patrol_wait > 0.0f) {
                    brain.patrol_wait -= step;
                } else if (patrol_graph != nullptr && !patrol_graph->empty()) {
                    const JcAiGraph &graph = *patrol_graph;
                    const std::size_t node_count = graph.node_count();
                    if (brain.patrol_node >= node_count) {
                        const std::size_t nearest =
                            graph.nearest({position[0], position[1], position[2]});
                        brain.patrol_node = static_cast<std::uint32_t>(nearest);
                    } else {
                        const std::size_t next = graph.next_edge(
                            brain.patrol_node,
                            static_cast<std::uint32_t>(jc_splitmix64_next(rng_state) >> 32));
                        brain.patrol_node = static_cast<std::uint32_t>(next);
                    }
                    if (brain.patrol_node < node_count) {
                        brain.patrol_target = to_v3(graph.nodes[brain.patrol_node].position);
                        brain.has_patrol_target = true;
                    }
                } else {
                    const float angle = jc_splitmix64_unit(rng_state) * 6.28318530718f;
                    const float radius =
                        std::sqrt(jc_splitmix64_unit(rng_state)) * config.patrol_radius;
                    brain.patrol_target = v_add(
                        position, V3{std::sin(angle) * radius, 0.0f, std::cos(angle) * radius});
                    brain.has_patrol_target = true;
                }
            }
            if (brain.has_patrol_target) {
                const V3 to_target = v_sub(brain.patrol_target, position);
                if (v_length(to_target) < 1.0f) {
                    brain.has_patrol_target = false;
                    brain.patrol_wait = 0.6f + jc_splitmix64_unit(rng_state) * 1.8f;
                } else {
                    out.has_aim = true;
                    out.move = true;
                    out.move_direction = v_normalized(to_target);
                    out.aim_yaw = std::atan2(out.move_direction[0], out.move_direction[2]);
                    out.aim_pitch = 0.0f;
                }
            }
        }
        if (senses.distance > config.lose_range) {
            brain.has_last_known = false;
        }
    }

    // Behaviour-graph override (reference N10.15/N10.16): the graph runs after
    // the native machine, never in Search/Dead, and its state name maps the
    // attack/patrol activities.
    if (behaviour != nullptr && brain.activity != JcAgentActivity::dead &&
        brain.activity != JcAgentActivity::search) {
        JcFsmInputContext context;
        context.sees_target = sees_target;
        context.has_target = brain.has_last_known;
        context.target_alive = senses.target_alive;
        context.target_distance2 = senses.target_distance2;
        context.health_ratio = health_fraction;
        context.elapsed_seconds = brain.state_time;
        // The reference binds "done" to !sees_target; CActionDoneInput reads
        // that native bind. No other action-completion producer exists yet.
        context.action_done = !sees_target;
        (void)behaviour->tick(context, step);
        const std::string_view name = behaviour->current_state_name();
        if (name == "attack") {
            if (brain.activity != JcAgentActivity::engage) {
                brain.activity = JcAgentActivity::engage;
                brain.state_time = 0.0f;
                out.state_changed = true;
            }
        } else if (name == "patrol" && brain.activity != JcAgentActivity::patrol) {
            brain.activity = JcAgentActivity::patrol;
            brain.state_time = 0.0f;
            brain.has_patrol_target = false;
            out.state_changed = true;
        }
    }
    return out;
}

JcAgentShot jc_agent_fire(const JcAgentConfig &config, const JcWeaponRecord *weapon,
                          const JCCombatScene &scene, std::uint64_t shooter_id,
                          const std::array<float, 3> &eye, const std::array<float, 3> &target,
                          std::uint64_t &rng_state) noexcept {
    JcAgentShot shot;
    shot.from = eye;
    shot.range = weapon != nullptr && weapon->range > 0.0f ? weapon->range
                                                           : std::max(config.fire_range, 1.0f);
    shot.damage = weapon != nullptr && weapon->damage_ai > 0.0f ? weapon->damage_ai : config.damage;
    V3 direction = v_sub(target, eye);
    const float length = v_length(direction);
    if (!(length > 1e-6f)) {
        return shot;
    }
    direction = v_mul(direction, 1.0f / length);
    // Deterministic target spread: three splitmix64 draws (documented stream).
    const float spread = config.spread;
    direction[0] += (jc_splitmix64_unit(rng_state) * 2.0f - 1.0f) * spread;
    direction[1] += (jc_splitmix64_unit(rng_state) * 2.0f - 1.0f) * spread * 0.5f;
    direction[2] += (jc_splitmix64_unit(rng_state) * 2.0f - 1.0f) * spread;
    direction = v_normalized(direction);
    if (!(v_length(direction) > 1e-6f)) {
        return shot;
    }
    shot.fired = true;
    shot.direction = direction;
    const V3 end = v_add(eye, v_mul(direction, shot.range));
    // The shooter is in the trace world; exclude it so the ray starts outside
    // its own capsule.
    JCCombatScene shot_scene = scene;
    shot_scene.targets.erase(std::remove_if(shot_scene.targets.begin(), shot_scene.targets.end(),
                                            [shooter_id](const JcCombatTarget &candidate) {
        return candidate.id == shooter_id;
    }),
                             shot_scene.targets.end());
    const JcCombatHit hit = jc_combat_trace(shot_scene, eye, end);
    const float to_target = v_dot(v_sub(target, eye), direction);
    const bool target_in_range = to_target > 0.0f && to_target <= shot.range;
    const float target_fraction = target_in_range ? to_target / shot.range : 2.0f;
    const bool hit_roll = jc_splitmix64_unit(rng_state) < config.accuracy;
    if (hit.hit && hit.t < target_fraction) {
        // Any nearer primitive stops the shot; only actor hits take damage.
        if (hit.kind != JcCombatHitKind::terrain && hit.kind != JcCombatHitKind::static_body) {
            shot.actor_hit = hit.id;
        }
    } else if (target_in_range && hit_roll) {
        shot.player_hit = true;
    }
    return shot;
}

std::uint64_t jc_agent_brain_hash(const JcAgentBrain &brain) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u32(hash, static_cast<std::uint32_t>(brain.activity));
    mix_f32(hash, brain.state_time);
    mix_f32(hash, brain.reaction);
    mix_f32(hash, brain.aim);
    mix_f32(hash, brain.cooldown);
    mix_u32(hash, static_cast<std::uint32_t>(brain.burst_left));
    mix_u32(hash, static_cast<std::uint32_t>(brain.ammo));
    mix_f32(hash, brain.reload_timer);
    mix_bool(hash, brain.reloading);
    mix_u64(hash, brain.reloads);
    mix_f32(hash, brain.patrol_wait);
    mix_bool(hash, brain.has_last_known);
    for (const float value : brain.last_known) {
        mix_f32(hash, value);
    }
    for (const float value : brain.patrol_target) {
        mix_f32(hash, value);
    }
    mix_bool(hash, brain.has_patrol_target);
    mix_u32(hash, brain.patrol_node);
    for (const float value : brain.cover_target) {
        mix_f32(hash, value);
    }
    mix_bool(hash, brain.has_cover_target);
    mix_bool(hash, brain.seeking_cover);
    mix_f32(hash, brain.cover_seek_time);
    mix_f32(hash, brain.cover_cooldown);
    for (const float value : brain.engage_cover_target) {
        mix_f32(hash, value);
    }
    mix_u64(hash, brain.shots);
    mix_u64(hash, brain.hits);
    mix_f32(hash, brain.damage_done);
    return hash;
}

} // namespace just_godot
