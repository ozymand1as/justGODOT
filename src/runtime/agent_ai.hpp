#pragma once

#include "assets/ai_graph_reader.hpp"
#include "assets/fsm_reader.hpp"
#include "runtime/anim_state.hpp"
#include "runtime/combat.hpp"
#include "runtime/entity_registry.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Agent AI runtime (docs/playability-plan.md W6.4b).
//
// Pure C++20, engine-independent (no Godot types, no wall clock, no hidden
// globals). Three layers:
//
//  1. Behaviour interpreter: JcFsmMachine over the authored `JcFsmGraph` and
//     JcCookedFsmMachine over the cooked `JcCookedBehaviour` (W6.4a readers).
//     The evaluation is the same declarative rule as jcause's FsmMachine:
//     transitions whose source list contains the current state and whose
//     inputs are all true fire in graph order; the last fired transition
//     wins. Input classes are evaluated from JcFsmInputContext by the
//     semantics the reference implements (timer, vision, proximity, health,
//     has-target, action-done/failed, event, agent comms, interest/action
//     point, got-punched, player). Unknown classes stay false and are
//     counted, never guessed.
//  2. Agent brain: the jcause remaster native state machine
//     (gameplay/combat.cpp step_agent_ai) ported to this repo's value types:
//     idle/patrol/alert/engage/search/dead, FOV + LOS detection, reaction and
//     aim timers, burst fire with magazine/reload, search and authored cover,
//     patrol over the decoded `.spg` navigation graph, squad alert. The
//     authored/cooked behaviour graph can override Patrol/Engage exactly like
//     the reference's N10.15/N10.16 hooks.
//  3. Deterministic decisions: the only pseudo-randomness is the splitmix64
//     stream carried in the caller's state (seeded per agent by
//     jc_agent_rng_seed, the reference agent_rng mix). No wall clock.
//
// TICK ORDER (documented, deterministic; NOT the original engine order):
//   every fixed tick, for each agent in ascending spawn-index order:
//     a. squad-alert pass first (an Alert/Engage same-faction comrade inside
//        the alert radius shares its last-known target),
//     b. perception sample (caller: FOV/LOS/distance via jc_combat_trace),
//     c. jc_agent_step (timers -> senses -> native state machine ->
//        behaviour-graph override -> movement/aim/fire decision),
//     d. the caller applies the decision (move, aim, fire trace).
//   The behaviour interpreter runs ONE transition pass per tick, after the
//   native machine, exactly as the reference does. The original engine's
//   executor order is not decoded and is not claimed.
//
// Provenance: the FSM grammar, the cooked container and the `.spg` graph are
// decoded (jcause); the input-class semantics mirror the reference's decoded
// templates where it models them; the native state machine, its tuning
// defaults, the faction policy, the population budget and the movement
// application are NATIVE (the reference's own labelled model, not original
// engine code).
// ---------------------------------------------------------------------------

// --- deterministic stream ---------------------------------------------------

// Per-agent seed mix (jcause agent_rng): world_seed XOR (agent_key + 1) *
// 0xd1b54a32d192ed03. `agent_key` is the stable spawn index (or any stable
// per-agent ordinal); the stream is independent of spawn order.
inline constexpr std::uint64_t kJcAgentRngSeedMix = 0xd1b54a32d192ed03ull;

std::uint64_t jc_agent_rng_seed(std::uint64_t world_seed, std::uint64_t agent_key) noexcept;

// splitmix64 step (the reference DeterministicRng): the state is the complete
// state, so replaying a seed and the same call order reproduces every
// decision bit-for-bit. Unit float is the top 24 bits scaled to [0, 1).
std::uint64_t jc_splitmix64_next(std::uint64_t &state) noexcept;
float jc_splitmix64_unit(std::uint64_t &state) noexcept;

// --- behaviour input classes ------------------------------------------------

// The authored input classes the interpreter evaluates itself. `unknown`
// covers every other class: it stays false and is counted (never guessed).
enum class JcFsmInputKind : std::uint8_t {
    unknown = 0,
    timer,          // CTimerInput
    action_done,    // CActionDoneInput
    action_failed,  // CActionFailedInput
    vision,         // CVisionInput
    event,          // CEventInput
    agent_comms,    // CAgentCommsInput
    interest_point, // CInterestPointInput
    action_point,   // CActionPointInput
    got_punched,    // CGotPunchedInput
    player,         // CPlayerInput
    proximity,      // CProximityInput
    has_target,     // CHasTargetInput
    health,         // CHealthInput
};

JcFsmInputKind jc_fsm_input_kind(std::string_view class_name) noexcept;
const char *jc_fsm_input_kind_name(JcFsmInputKind kind) noexcept;

// The per-tick facts the input classes read. The caller fills what it knows;
// every field defaults inert so a default context evaluates like the
// reference with an empty truth map.
struct JcFsmInputContext {
    bool sees_target = false;      // vision
    bool has_target = false;       // has-target (a remembered target counts)
    bool target_alive = true;      // vision requires a live target
    float target_distance2 = 0.0f; // 3D squared distance (proximity)
    float health_ratio = 1.0f;     // current/max (health)
    float elapsed_seconds = 0.0f;  // machine clock (timer fallback)
    bool action_done = false;
    bool action_failed = false;
    bool event = false;
    bool agent_comms = false;
    bool interest_point = false;
    bool action_point = false;
    bool got_punched = false;
    bool player = false;
};

// --- authored `.fsm` machine ------------------------------------------------

// Declarative evaluator over JcFsmGraph. `state` is a state index
// (kJcFsmNoIndex before reset). step(truth) is the reference FsmMachine shape
// (truth by authored input index; a missing entry is false). tick(context,
// dt) evaluates the input classes first and advances the per-state timers.
struct JcFsmMachine {
    const JcFsmGraph *graph = nullptr;
    std::uint32_t state = kJcFsmNoIndex;
    float state_time = 0.0f;
    std::vector<float> timer_elapsed; // per authored input, seconds in state
    std::vector<bool> input_truth;    // last tick's evaluated inputs
    std::uint64_t transitions_taken = 0;
    std::uint32_t last_transition = kJcFsmNoIndex;
    std::uint64_t unknown_inputs = 0; // evaluations of an unsupported class
    std::uint64_t timer_inputs = 0;
    std::uint64_t proximity_inputs = 0;

    void reset(const JcFsmGraph &graph, std::uint32_t start = kJcFsmNoIndex) noexcept;
    bool step(const std::vector<bool> &truth) noexcept;
    bool tick(const JcFsmInputContext &context, float dt) noexcept;
    const JcFsmState *current_state() const noexcept;
    std::uint64_t state_hash() const noexcept;
};

// Evaluates every authored input of `graph` from `context` (no machine state).
// Negated inputs invert the class result (`_neg`). Timer/proximity/health read
// their bound numeric parameter (a literal or a variable name resolved through
// the graph's variables); a missing bound stays false. `unknown` inputs stay
// false and increment `unknown` when the counter is non-null.
std::vector<bool> jc_fsm_evaluate_inputs(const JcFsmGraph &graph, const JcFsmInputContext &context,
                                         std::uint64_t *unknown = nullptr);

// --- cooked `.bfsm` machine ------------------------------------------------

// Declarative evaluator over JcCookedBehaviour's resolved transition graph.
// Input classes come from the authored name schema: `alignment->input_names`
// (cooked input -> authored input) when validated, else the equal-count
// positional join with `names`. Thresholds prefer the cooked group binding
// (invars position -> chain variable) and fall back to the authored invar.
// Tail records are NOT executed (the cooked tail VM is not decoded); a
// transition with a tail flag counts a tail skip. Variables are the cooked
// chain values by name; they are exposed for hosts and tests, not mutated by
// the tail (none is executed).
struct JcCookedFsmMachine {
    const JcCookedBehaviour *graph = nullptr;
    const JcFsmGraph *names = nullptr;
    const JcCookedAlignment *alignment = nullptr;
    std::uint32_t state = 0;
    float state_time = 0.0f;
    std::vector<float> timer_elapsed;
    std::vector<bool> input_truth;
    std::vector<std::int8_t> input_kinds; // JcFsmInputKind per cooked input
    std::map<std::string, float> numbers; // cooked chain numeric variables
    std::map<std::string, std::string> texts;
    std::uint64_t transitions_taken = 0;
    std::uint64_t transitions_fired = 0;
    std::uint32_t last_transition_id = kJcFsmNoIndex;
    std::uint64_t unknown_inputs = 0;
    std::uint64_t unknown_actions = 0;
    std::uint64_t play_anim_actions = 0;
    std::uint64_t tail_skips = 0;

    void reset(const JcCookedBehaviour &graph, const JcFsmGraph *names = nullptr,
               const JcCookedAlignment *alignment = nullptr) noexcept;
    bool step(const std::vector<bool> &truth) noexcept;
    bool tick(const JcFsmInputContext &context, float dt) noexcept;
    const JcCookedActionRecord *current_action() const noexcept;
    // Authored action class when the join resolves, else the cooked action
    // string (stem) when present, else "".
    std::string_view current_action_name() const noexcept;
    // Authored state name when the join resolves, else "".
    std::string_view current_state_name() const noexcept;
    std::uint64_t state_hash() const noexcept;
};

// One agent behaviour: the cooked machine drives when it has a resolved
// transition graph and a name schema; otherwise the authored machine does.
// The runtime borrows both graphs (they must outlive it).
struct JcBehaviourRuntime {
    JcFsmMachine authored;
    JcCookedFsmMachine cooked;
    bool has_authored = false;
    bool has_cooked = false;

    // Resets onto the supplied graphs (nullptr disables that half). Returns
    // true when at least one machine is active.
    bool reset(const JcFsmGraph *authored_graph, const JcCookedBehaviour *cooked_graph = nullptr,
               const JcCookedAlignment *alignment = nullptr) noexcept;
    bool tick(const JcFsmInputContext &context, float dt) noexcept;
    std::string_view current_state_name() const noexcept;
    std::uint64_t state_hash() const noexcept;
};

// --- agent brain -----------------------------------------------------------

// The reference AgentActivity set (same ordinals; idle is the initial state).
enum class JcAgentActivity : std::uint8_t {
    idle = 0,
    patrol = 1,
    alert = 2,
    engage = 3,
    search = 4,
    dead = 5,
};

inline constexpr std::size_t kJcAgentActivityCount = 6;

const char *jc_agent_activity_name(JcAgentActivity activity) noexcept;

// Presentation mapping onto the existing player animation vocabulary
// (anim_state.hpp): patrol/search walk, alert aims, engage fires, dead is
// Dead, idle is Idle. Labelled native; agents reuse the same clip driver.
JcAnimState jc_agent_anim_state(JcAgentActivity activity) noexcept;

// Native population budget: A1M1 ships 31 CAgentSpawnPoint roots
// (docs/playability-plan.md W1.6), so the session caps concurrently managed
// agents at 31. Over-budget spawns stay inert and are counted, never dropped
// silently. Labelled native policy over the decoded spawn count.
inline constexpr std::size_t kJcAgentPopulationBudget = 31;

// The player's faction for the hostility policy: guerilla (5).
inline constexpr int kJcPlayerFaction = 5;

// Shipped `.epe` faction ids seen by the reference (0xe2704360): 0 civilian,
// 1 neutral, 2 key character, 3 military, 4 police, 5 guerilla, 6 black ops,
// 7 montano. Unknown ids read "unknown"; relations are the reference's
// native policy, not a decoded matrix (the mission CRelationControl tokens
// are runtime VM data that is not decoded into a matrix).
const char *jc_faction_name(int faction) noexcept;

// Native hostility policy (jcause gameplay/agent_data.cpp faction_hostility,
// labelled native there and here): factions 3/4/6/7 are hostile to Rico,
// 0/1/2/5 are not; any other id is not hostile. Returns 1 hostile, 0 not.
int jc_faction_hostility(int faction) noexcept;

// Native tuning defaults (reference AgentAIConfig). Decoded values replace
// them when a caller supplies one (weapon row, `.spg` graph, behaviour graph).
struct JcAgentConfig {
    float detect_range = 60.0f;
    float lose_range = 85.0f;
    float fire_range = 45.0f;
    float engage_distance = 17.0f;
    float move_speed = 2.8f;
    float patrol_radius = 7.0f;
    float reaction_time = 0.45f;
    float aim_time = 0.55f;
    float fire_interval = 0.55f;
    int burst = 3;
    float burst_pause = 1.15f;
    float search_seconds = 7.0f;
    float accuracy = 0.62f;
    float spread = 0.018f;
    float damage = 7.0f;
    int magazine = 0;
    float reload_time = 0.0f;
    int pellets = 1;
    float area_radius = 0.0f;
    float fov_degrees = 360.0f; // 360 disables the cone gate
    float squad_alert_radius = 0.0f;
    // Authored cover search radius over the `.spg` cover flags (0 disables
    // the cover path; the reference config's cover_radius).
    float cover_radius = 0.0f;
    bool engage_cover = false;
    float engage_cover_health = 0.85f;
    float engage_cover_radius = 18.0f;
    float engage_cover_seek_seconds = 4.0f;
    float engage_cover_cooldown = 8.0f;
};

// One perception sample. `position` is the feet, `forward` the body facing on
// XZ, `target` the target chest, `distance` the horizontal distance,
// `target_distance2` the full 3D squared distance (proximity templates).
// `line_of_sight` is the caller's trace result; `ai_sighted` is the global
// ai_blind_all gate (false = every agent blind). The reference agent AI has
// NO hearing input, so none is modelled here.
struct JcAgentSenses {
    std::array<float, 3> position{};
    std::array<float, 3> forward{0.0f, 0.0f, 1.0f};
    std::array<float, 3> target{};
    float distance = 0.0f;
    bool line_of_sight = false;
    bool target_alive = true;
    bool ai_sighted = true;
    std::array<float, 3> velocity{};
    float altitude = 0.0f;
    float target_distance2 = 0.0f;
    bool has_vehicle = false;
};

// Per-agent AI state. Value type; deterministic; hashed at the session tail.
struct JcAgentBrain {
    JcAgentActivity activity = JcAgentActivity::idle;
    float state_time = 0.0f;
    float reaction = 0.0f;
    float aim = 0.0f;
    float cooldown = 0.0f;
    int burst_left = 0;
    int ammo = 0;
    float reload_timer = 0.0f;
    bool reloading = false;
    std::uint64_t reloads = 0;
    float patrol_wait = 0.0f;
    bool has_last_known = false;
    std::array<float, 3> last_known{};
    std::array<float, 3> patrol_target{};
    bool has_patrol_target = false;
    std::uint32_t patrol_node = kJcFsmNoIndex;
    std::array<float, 3> cover_target{};
    bool has_cover_target = false;
    bool seeking_cover = false;
    float cover_seek_time = 0.0f;
    float cover_cooldown = 0.0f;
    std::array<float, 3> engage_cover_target{};
    std::uint64_t shots = 0;
    std::uint64_t hits = 0;
    float damage_done = 0.0f;
};

// One tick's decision (the caller applies it). Aim angles are radians:
// yaw = atan2(x, z), pitch = atan2(y, horizontal).
struct JcAgentDecision {
    bool state_changed = false;
    bool has_aim = false;
    float aim_yaw = 0.0f;
    float aim_pitch = 0.0f;
    bool move = false;
    std::array<float, 3> move_direction{};
    bool fire = false;
    bool cover_started = false;
    bool cover_arrived = false;
    bool seeking_cover = false;
};

// Advances one fixed tick of one agent brain (the reference step_agent_ai
// native path). `alive` and `health_fraction` come from the damageable core.
// `patrol_graph`/`cover_graph` are the agent's decoded `.spg` (nullable).
// `behaviour` is the optional authored/cooked graph runtime (nullable).
// `rng_state` is the agent's splitmix64 stream (seeded by jc_agent_rng_seed).
// dt is clamped to [0, 0.25] like the reference. Deterministic.
JcAgentDecision jc_agent_step(JcAgentBrain &brain, bool alive, float health_fraction,
                              const JcAgentSenses &senses, const JcAgentConfig &config,
                              const JcAiGraph *patrol_graph, const JcAiGraph *cover_graph,
                              JcBehaviourRuntime *behaviour, std::uint64_t &rng_state,
                              float dt) noexcept;

// Squad alert (reference alert_agent): a same-faction comrade shares its
// target; the receiver enters Alert (unless Engaged/Dead) with the reaction
// delay. Deterministic; no RNG.
void jc_agent_alert(JcAgentBrain &brain, const std::array<float, 3> &target,
                    float reaction_delay) noexcept;

// Canonical 64-bit FNV-1a over the brain in fixed field order (activity,
// timers, target/patrol/cover state, shot counters). Floats by bit pattern.
// The behaviour machine state is hashed by the caller (session) separately.
std::uint64_t jc_agent_brain_hash(const JcAgentBrain &brain) noexcept;

// One resolved agent trigger pull. No damage is applied here: the session
// lands `damage` on `player_hit` (the player's damageable core) or on the
// registry actor `actor_hit` (a stray round may hit any enabled actor).
struct JcAgentShot {
    bool fired = false;
    bool player_hit = false;
    std::uint64_t actor_hit = kInvalidSpawnIndex;
    float damage = 0.0f;
    std::array<float, 3> from{};
    std::array<float, 3> direction{0.0f, 0.0f, 1.0f};
    float range = 0.0f;
};

// Resolves one shot the brain reported as fire. Deterministic spread from
// `rng_state` (three splitmix64 draws), then a jc_combat_trace from `eye`
// along the spread direction against `scene` with the shooter
// (`shooter_id`) excluded; `target` is the intended victim's centre. The
// first actor/vehicle/object hit takes the damage; when the ray reaches the
// target first, an accuracy roll (config.accuracy, a fourth draw) decides
// the player hit. Terrain/static bodies always stop the shot.
JcAgentShot jc_agent_fire(const JcAgentConfig &config, const JcWeaponRecord *weapon,
                          const JCCombatScene &scene, std::uint64_t shooter_id,
                          const std::array<float, 3> &eye, const std::array<float, 3> &target,
                          std::uint64_t &rng_state) noexcept;

} // namespace just_godot
