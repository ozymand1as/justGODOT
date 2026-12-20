#pragma once

#include "assets/terrain_reader.hpp"
#include "assets/weapon_reader.hpp"
#include "physics/capsule_controller.hpp"
#include "runtime/player_controller.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Player combat (docs/playability-plan.md W6.2) over the W6.1 weapon table.
//
// Pure C++20, engine-independent (no Godot types, no wall clock, no hidden
// globals). Lives in jc_player_controller beside the input frame and the
// player state it consumes; the session (jc_game) drives it and applies the
// resolved hits to the W6.3 damageable core (jc_runtime).
//
// What is DECODED (weapon_reader.hpp): per-row damage, range, firerate,
// magazine, reload time, pellet count, bullet type, accuracy, scope FOV,
// sound/effect ids, and the agent's prototype weapon id. What is NATIVE and
// labelled here:
//  - the DELIVERY classification (hitscan/pellets/projectile/explosive/
//    utility) read off the decoded bullet type/pellet columns (the same rule
//    the reference viewer uses — an interpretation, not a shipped table);
//  - spread (accuracy is decoded, the angular spread scale is not authored);
//  - the ballistic projectile step (ammo_velocity is decoded; gravity/drag are
//    not authored for projectiles, so the world gravity is reused and drag is
//    zero);
//  - the melee swing (the shipped 44-row weapon table has NO melee row, so
//    the swing is unarmed and uses native range/damage/interval);
//  - the fire-sound id -> shipped family mapping (the reference's native map;
//    the table ships numeric ids only);
//  - the terrain ray march step/refinement.
//
// Determinism: every step is a pure function of the frame and the state; the
// only pseudo-randomness is the splitmix64 stream carried IN the state, so
// identical input sequences produce bit-identical state and hash. Fixed dt is
// the capsule constant (1/120 s). No allocation in the trace path; the scene
// and its vectors are caller-owned.
// ---------------------------------------------------------------------------

// Additive action bits (W6.2). Bits 0-8 keep their values, so replay frames
// written against the original set stay byte-compatible; consumers that do
// not know them ignore them. The bits themselves live in
// player_controller.hpp beside the rest of the action vocabulary.

// Eye height above the capsule centre: the decoded first-person camera rise
// (kJCCameraFirstPersonUp) reused as the native eye reference.
inline constexpr float kJcCombatEyeOffset = kJCCameraFirstPersonUp;

// Native look mapping: the quantized look axis [-127, 127] scales to radians.
// The sensitivity is a native tuning constant (the original ratio is not
// decoded); pitch is clamped short of vertical so the aim basis stays stable.
inline constexpr float kJcCombatLookSensitivity = 0.01f; // radians per axis unit
inline constexpr float kJcCombatMaxPitch = 1.5f;         // radians

// Native spread scale: a row's decoded accuracy_player in [0, 1] maps to a
// cone of (1 - accuracy) * max. At accuracy 1 the shot is exact.
inline constexpr float kJcCombatMaxSpreadRadians = 0.08f;

// Native projectile step: semi-implicit Euler at the capsule fixed dt, the
// world gravity constant (the same -22 m/s^2 the capsule uses; projectiles
// have no authored gravity column), zero drag, bounded flight.
inline constexpr float kJcCombatProjectileGravity = kJCCapsuleGravity;
inline constexpr std::uint32_t kJcCombatMaxProjectileTicks = 4096;

// Native terrain ray march: one-metre samples with bisection refinement (a
// heightfield cannot be thinner than its 64 m cell, so the march cannot
// tunnel), clamped step count.
inline constexpr float kJcCombatTerrainMarchMeters = 1.0f;
inline constexpr int kJcCombatTerrainMinSteps = 8;
inline constexpr int kJcCombatTerrainMaxSteps = 2048;
inline constexpr int kJcCombatTerrainBisectionSteps = 24;

// Hard cap on pellets per shot (the shipped maximum is 10).
inline constexpr std::size_t kJcCombatMaxPellets = 64;

// Native unarmed melee (no melee row ships): reach, damage and swing interval.
inline constexpr float kJcCombatMeleeRange = 1.6f;
inline constexpr float kJcCombatMeleeDamage = 10.0f;
inline constexpr float kJcCombatMeleeInterval = 0.5f;

// A fallback range when a fired row authors range 0 (native; e.g. a row whose
// range column is absent). The trace stays bounded either way.
inline constexpr float kJcCombatFallbackRange = 100.0f;

// --- primitives -----------------------------------------------------------------

using JcCombatVec3 = std::array<float, 3>;

// One segment/primitive intersection: `hit`, the parameter t along
// from -> to in [0, 1], the world point and a surface normal (normalized when
// the primitive defines one; zero for the capsule's degenerate case).
struct JcSegmentHit {
    bool hit = false;
    float t = 1.0f;
    JcCombatVec3 point{};
    JcCombatVec3 normal{};
};

// Segment against a vertical capsule: `base` is the bottom cap centre (feet),
// `radius` the cap radius and `height` the total height (axis from
// base + radius up to base + max(radius, height - radius)). Exact closest-
// approach test plus first-surface-entry refinement along the axis cylinder
// and both sphere caps. A degenerate (zero-length) segment or a non-positive
// dimension never hits. Deterministic float math only.
JcSegmentHit jc_segment_capsule(const JcCombatVec3 &from, const JcCombatVec3 &to,
                                const JcCombatVec3 &base, float radius, float height) noexcept;

// Segment against an oriented box. `rotation` is a row-major local->world 3x3
// matrix (identity when default); `half_extents` are the local half sizes.
// Slab test in local space; a segment starting inside reports t = 0. The
// normal is the touched face's world normal.
JcSegmentHit jc_segment_box(const JcCombatVec3 &from, const JcCombatVec3 &to,
                            const JcCombatVec3 &center, const JcCombatVec3 &half_extents,
                            const std::array<float, 9> &rotation) noexcept;

// Segment against the terrain heightfield under `slot` (the capsule world's
// D1 byte path uses TerrainSourceSlot::Physics). Native one-metre march with
// bisection; an out-of-span sample contributes no ground there (same rule as
// the capsule controller), and the hit normal is the finite-difference
// surface normal. A start point at or below ground hits at t = 0.
JcSegmentHit jc_segment_terrain(const JcCombatVec3 &from, const JcCombatVec3 &to,
                                const TerrainHeightfield &field,
                                TerrainSourceSlot slot = TerrainSourceSlot::Physics) noexcept;

// --- combat scene ------------------------------------------------------------------

// What a trace can hit. Stable ordinals are also the tie-break order.
enum class JcCombatHitKind : std::uint8_t {
    terrain = 0,
    static_body = 1,
    agent = 2,
    vehicle = 3,
    object = 4,
};

const char *jc_combat_hit_kind_name(JcCombatHitKind kind) noexcept;

// The surface material a trace hit reports (W6.5). The shipped material
// TEXTURE tokens are decoded asset data; the token -> material classification
// below is the native policy of docs/decoding-reference.md section 5.7
// ("rock->bullit_rock, sand->bullit_sand, water->water_bullet,
// unknown->bullet_hit; no shipped material->effect table exists"). Only those
// four outcomes are evidenced: every other token (metal, wood, flesh,
// concrete, ...) classifies as a distinct material but maps to the unknown
// impact effect.
enum class JcSurfaceMaterial : std::uint8_t {
    unknown = 0,
    rock = 1,
    sand = 2,
    water = 3,
    metal = 4,
    wood = 5,
    flesh = 6,
    concrete = 7,
};

// Stable lowercase name ("unknown", "rock", ...); out-of-range reads
// "unknown". Allocation-free.
const char *jc_surface_material_name(JcSurfaceMaterial material) noexcept;

// Classifies one shipped material/texture token (case-insensitive exact
// match on the documented tokens: rock, sand, water, metal, wood, flesh,
// concrete). An empty or unrecognised token is unknown -- never guessed.
JcSurfaceMaterial jc_surface_material_from_token(std::string_view token) noexcept;

// Actor proxy kind in the scene (maps to JcCombatHitKind for targets).
enum class JcCombatTargetKind : std::uint8_t {
    agent = 0,
    vehicle = 1,
    object = 2,
};

const char *jc_combat_target_kind_name(JcCombatTargetKind kind) noexcept;

// One static body proxy (the session copies the capsule world's static box
// descriptions here; ids are caller-assigned stable ordinals).
struct JcCombatStatic {
    std::uint64_t id = 0;
    JcCombatVec3 center{};
    JcCombatVec3 half_extents{};
    std::array<float, 9> rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    // Surface material token classification (W6.5; unknown when the caller
    // has no material evidence).
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
};

// One actor proxy. Agents are vertical capsules at `position` (feet); vehicles
// and objects are oriented boxes centred at `position` (box rotation +
// half extents). `enabled`/`alive` gate inclusion (a hidden or destroyed
// actor is never hit). `id` is the registry spawn index.
struct JcCombatTarget {
    JcCombatTargetKind kind = JcCombatTargetKind::agent;
    std::uint64_t id = 0;
    JcCombatVec3 position{};
    float radius = kJCCapsuleDefaultRadius;
    float height = kJCCapsuleDefaultHeight;
    JcCombatVec3 half_extents{};
    std::array<float, 9> rotation{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    bool enabled = true;
    bool alive = true;
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
};

// The trace world: terrain (optional), static bodies and actor targets. The
// session assembles it from its capsule collision world + entity registry;
// tests build it directly. Borrowed terrain: the field must outlive the use.
struct JCCombatScene {
    const TerrainHeightfield *terrain = nullptr;
    TerrainSourceSlot terrain_slot = TerrainSourceSlot::Physics;
    JcSurfaceMaterial terrain_material = JcSurfaceMaterial::unknown;
    std::vector<JcCombatStatic> statics;
    std::vector<JcCombatTarget> targets;
};

// One resolved scene hit.
struct JcCombatHit {
    bool hit = false;
    JcCombatHitKind kind = JcCombatHitKind::terrain;
    std::uint64_t id = 0; // target id (spawn index); static body id; 0 terrain
    float t = 1.0f;
    JcCombatVec3 point{};
    JcCombatVec3 normal{};
    // Surface material of the hit primitive (W6.5; unknown when the scene
    // carries none).
    JcSurfaceMaterial material = JcSurfaceMaterial::unknown;
};

// Nearest hit along from -> to (W6.2 determinism contract): every primitive is
// tested in fixed order (terrain, statics in insertion order, targets in
// scene order) and the winner is the smallest t; EXACT float ties break by
// hit-kind ordinal then id, so the result never depends on insertion order of
// equal-distance primitives. Disabled/dead targets are skipped. A zero-length
// segment misses.
JcCombatHit jc_combat_trace(const JCCombatScene &scene, const JcCombatVec3 &from,
                            const JcCombatVec3 &to) noexcept;

// One deterministic projectile flight (W6.2 native simple step; reusable by
// W6.5): from the muzzle along `direction` at `speed` (m/s), gravity applied
// per fixed tick (semi-implicit Euler: velocity first, then position; drag is
// zero because the table authors none), traced against the scene each step.
// Stops at the first hit, when `max_range` is spent, or at the flight tick cap.
// `speed` <= 0 or a non-finite input makes an empty trace at `from`.
struct JcProjectileTrace {
    bool hit = false;
    JcCombatHit hit_info{};
    JcCombatVec3 end{};
    float travel = 0.0f;
    std::uint32_t ticks = 0;
};

JcProjectileTrace jc_projectile_trace(const JCCombatScene &scene, const JcCombatVec3 &from,
                                      const JcCombatVec3 &direction, float speed, float max_range,
                                      float gravity = kJcCombatProjectileGravity) noexcept;

// --- delivery classification (native interpretation of decoded columns) ------------

enum class JcWeaponDelivery : std::uint8_t {
    hitscan = 0,
    pellets = 1,
    projectile = 2,
    explosive = 3,
    utility = 4,
};

const char *jc_weapon_delivery_name(JcWeaponDelivery delivery) noexcept;

// Classifies one decoded row (labelled native, see the file comment):
// bullettype 11/12/13 -> explosive; 10 -> utility; 6/7 -> projectile;
// bulletspershot > 1 -> pellets; else hitscan.
JcWeaponDelivery jc_weapon_delivery(const JcWeaponRecord &weapon) noexcept;

// True when the row fires a damaging trace in this increment (hitscan,
// pellets or projectile). Explosive rows are placed by W6.5; utility rows
// fire but trace nothing.
bool jc_weapon_has_damage_trace(const JcWeaponRecord &weapon) noexcept;

// True when the row can be fired by the combat tick at all (everything except
// the explosive delivery, whose placement W6.5 owns).
bool jc_weapon_fireable(const JcWeaponRecord &weapon) noexcept;

// Native `soundfireid` -> shipped one-shot family name (reference mapping;
// the shipped table carries numeric ids only, so this is an interpretation).
// Empty when the id has no evidenced family.
std::string_view jc_weapon_fire_sound_name(int sound_fire_id) noexcept;

// --- combat state -------------------------------------------------------------------

// The player's combat state: the borrowed weapon table, the loadout (weapon
// ids in slot order), per-slot magazine rounds, timers in fixed ticks, the aim
// angles and the deterministic RNG for pellet spread. Value state; replay-safe;
// no owned asset data.
struct JcPlayerCombat {
    const JcWeaponTable *weapons = nullptr; // borrowed
    std::vector<int> loadout;
    std::size_t selected = 0;
    std::vector<int> slot_ammo; // magazine rounds per loadout slot
    std::uint32_t cooldown_ticks = 0;
    std::uint32_t reload_ticks = 0;
    bool reloading = false;
    bool aiming = false;
    float yaw = 0.0f;
    float pitch = 0.0f;
    std::uint32_t last_actions = 0;
    std::uint64_t rng_state = 0x9E3779B97F4A7C15ull;
    std::uint64_t shots = 0;
    std::uint64_t shot_sequence = 0;
    // Set by jc_combat_step when a trigger pull happened; jc_combat_fire
    // consumes it, so one pull resolves exactly one shot.
    bool shot_pending = false;
    std::uint64_t melee_swings = 0;
    std::uint32_t melee_cooldown = 0;
    // Set by jc_combat_step on a swing; jc_combat_melee consumes it.
    bool melee_pending = false;
    std::string last_muzzle_effect; // decoded fireeffectid1 of the last shot
    int last_fire_sound_id = -1;    // decoded soundfireid of the last shot
    int last_hit_kind = -1;         // JcCombatHitKind as int (-1: no hit yet)
    std::uint64_t last_hit_id = 0;
    float last_hit_distance = 0.0f;
    float last_damage = 0.0f;
};

// The selected row (nullptr with no table, empty loadout or a stale id).
const JcWeaponRecord *jc_combat_weapon(const JcPlayerCombat &combat) noexcept;

// Rounds in the selected slot's magazine (0 when none).
int jc_combat_ammo(const JcPlayerCombat &combat) noexcept;

// Configures the combat state: borrows `table` and copies the loadout ids in
// order. Every id must resolve in the table (a duplicate keeps both slots).
// An empty id list disables firing but keeps the table. The state is left
// untouched when `table` is null or an id does not resolve (returns false).
// Resets timers, aim and the RNG seed; magazine rounds start full per slot.
bool jc_combat_configure(JcPlayerCombat &combat, const JcWeaponTable *table,
                         const std::vector<int> &weapon_ids) noexcept;

// Aim direction from the state's yaw/pitch (yaw 0 faces +z, right-positive;
// pitch up-positive): {sin yaw cos pitch, sin pitch, cos yaw cos pitch}.
JcCombatVec3 jc_combat_forward(const JcPlayerCombat &combat) noexcept;

// Eye position: the capsule centre plus the native eye offset.
JcCombatVec3 jc_combat_eye(const JCPlayerState &player) noexcept;

// Zoom read-out: the decoded scope FOV (scope_max_fov, else scope_min_fov) while
// aiming a scoped row, 0 otherwise. Applying it to the camera is native-owned.
float jc_combat_zoom_fov(const JcPlayerCombat &combat) noexcept;

// One combat tick outcome (the state machine part; traces are separate).
struct JcCombatTick {
    bool fired = false;
    bool melee = false;
    bool reload_started = false;
    bool reload_finished = false;
    bool switched = false;
    bool aim_started = false;
    bool aim_stopped = false;
    // W6.5: an explosive-delivery row was triggered; the session places the
    // explosive entity. No damage trace is resolved for it (`fired` stays
    // false), so one trigger pull yields exactly one placement.
    bool placed_explosive = false;
    int weapon_id = -1;
    int ammo = 0;
};

// Advances ONE fixed tick of the combat state machine from the filtered input
// frame (edges are taken against the previous frame stored in the state):
//  - look axes update yaw/pitch (native sensitivity, pitch clamped);
//  - aim is held (zoom while aiming a scoped row);
//  - melee swings on the rising edge with a native interval;
//  - weapon switch cycles the loadout on its rising edge (cancels reload and
//    cooldown: the fresh weapon is ready — native rule);
//  - reload starts on its rising edge (or when firing an empty magazine) and
//    finishes after ceil(reload_time * 120) ticks (0 s refills instantly);
//  - fire consumes one round, starts the ceil(firerate * 120)-tick cooldown
//    (minimum one) and records the decoded muzzle effect + sound id; a
//    click-fire row needs the rising edge, an automatic row fires while held;
//    non-fireable rows (explosive) never fire.
// Deterministic, allocation-free (the loadout vectors are only read).
JcCombatTick jc_combat_step(JcPlayerCombat &combat, const JCInputFrame &frame) noexcept;

// One pellet outcome.
struct JcShotPellet {
    JcCombatHit hit{};
    float damage = 0.0f; // decoded damage_player on a hit, 0 on a miss
};

// One resolved shot (the trigger pull the tick reported): per-pellet hits,
// the nearest hit over all pellets and the summed damage. `area_radius` is
// the decoded splash radius the session applies at `impact` (0 = none).
struct JcShotResult {
    bool fired = false;
    int weapon_id = -1;
    int pellets = 0;
    int hits = 0;
    std::array<JcShotPellet, kJcCombatMaxPellets> pellet_hits{};
    JcCombatHit nearest{};
    float damage = 0.0f;
    float area_radius = 0.0f;
    JcCombatVec3 impact{};
};

// Resolves one shot the previous jc_combat_step reported as fired: traces each
// pellet from the eye along the aim direction, spread by the native cone from
// the decoded accuracy (deterministic splitmix64 stream in the state), or for
// a projectile row steps the ballistic path (see the constants above) and
// traces each step. Every hit fills the state's last-hit read-outs. No-op
// (fired false) when the state has nothing to fire.
JcShotResult jc_combat_fire(JcPlayerCombat &combat, const JCCombatScene &scene,
                            const JCPlayerState &player) noexcept;

// The same resolution from an explicit origin (W7.4: the mounted gun fires
// from the decoded mount pivot, not the player eye). The aim still comes from
// the combat state's yaw/pitch; jc_combat_fire is this with origin =
// jc_combat_eye(player). No-op (fired false) when no shot is pending.
JcShotResult jc_combat_fire_from(JcPlayerCombat &combat, const JCCombatScene &scene,
                                 const JcCombatVec3 &origin) noexcept;

// Consumes a pending shot without resolving a trace: the W6.5 persistent-
// projectile path owns the damage after the tick reports it fired (the
// immediate W6.2 trace would double-resolve the same pull). No-op when no shot
// is pending.
void jc_combat_discard_shot(JcPlayerCombat &combat) noexcept;

// Resolves one melee swing the previous tick reported: a short trace along
// the aim direction; the nearest hit is returned and recorded. Unarmed, native
// reach/damage (no melee weapon row ships). Misses (out of range or nothing in
// the scene) return hit = false.
JcCombatHit jc_combat_melee(JcPlayerCombat &combat, const JCCombatScene &scene,
                            const JCPlayerState &player) noexcept;

// Native melee damage per swing (the session applies it to the hit target).
float jc_combat_melee_damage() noexcept;

// Canonical 64-bit FNV-1a over the combat state in fixed field order: loadout
// ids, selected slot, per-slot ammo, cooldown/reload ticks, reload/aim flags,
// yaw/pitch bits, previous actions, RNG state, shot/melee counters, melee
// cooldown, last muzzle/sound/hit read-outs. The borrowed table is NOT hashed
// (content, not state); the loadout ids identify the rows. Deterministic.
std::uint64_t jc_combat_state_hash(const JcPlayerCombat &combat) noexcept;

} // namespace just_godot
