#pragma once

#include "archive/raw_property_reader.hpp"
#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Entity prototype reader — `.ee`/`.epe` agent and vehicle prototypes
// (docs/decoding-reference.md section 2.6; docs/implementation-plan.md
// sections 3.2, 6.4 and 10).
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete `.epe` payload as a byte span and returns typed
// prototype metadata plus the raw remainder. The entity registry and actor
// factory (a later layer) consume the typed models; this reader never
// follows references between files and never invents a model from a name.
//
// Container finding (resolved empirically against the shipped corpus and
// the read-only remaster reference, docs section 2.6/1.3):
//
// - `.epe` IS a Raw Property root-list payload (section 1.3 grammar): a
//   sequence of root nodes consumed until EOF. It carries no distinct magic
//   of its own; `.ee` is a reference spelling, not a separate container.
//   All 642 shipped `.epe` entries parse as Raw Property root lists with
//   zero structural failures (docs section 1.2 census says 641; the
//   installed corpus counts 642 — the extra entry is a shipped-name edge
//   the census predates).
//
// - How prototype fields attach: each object root holds one type-4 section
//   whose single hashed child carries a type-5 section of hashed variants —
//   every section 2.6 field is a hashed variant (String/Int32/Float32/
//   Matrix4x3) on that object node. Named source exports instead spell the
//   same fields as named variants under a named child (13 shipped files,
//   e.g. LAVE_006_Jeep_1_MG.epe). Each object root is followed by a type-3
//   tag root spelling "inst"; it terminates the object and is never a
//   prototype. Lookups therefore stay recursive (current node, then named
//   children, then hashed children, depth-first) exactly as the Raw
//   Property reader documents.
//
// - Root selection by class (hashed variant 0xef911d14, named "_class"
//   fallback on named exports): vehicle prototypes accept case-insensitive
//   prefixes CCar*, CAirPlane*, CBoat*, CSubmarine* (docs section 2.6);
//   agent prototypes accept classes containing "agenttype" (CAgentType,
//   CPDAgentType). Helicopter, motorbike and tank roots remain outside the
//   decoder and decode as Unknown. A CVehicleType composite stub is not an
//   accepted root: its composite occupant ids are read (below) but the stub
//   is not followed to an accepted root — that following is deferred.
//
// Provenance and raw retention:
//
// - Hash ids stay numeric; no property-name table is invented. The typed
//   member names below are documentation terms, not shipped names.
// - Wrong-typed variants are never coerced: a field decodes only from its
//   documented variant type and every undecoded variant (including
//   wrong-typed occurrences of decoded ids) stays in `raw_variants`.
//   Undecoded child subtrees (for example an authored PhysicsParams tree —
//   that is PFX/M8 territory, deferred here) stay in `roots`.
// - Caps and bounds are inherited from the Raw Property reader before any
//   allocation (depth 64, strings 0x7fff, arrays one million elements and
//   never larger than the remaining input); this layer adds no new caps.
// - Little-endian throughout; the host byte order is never assumed.
// - Field semantics: docs/decoding-reference.md section 2.6 tables. The
//   mount/seat interpretation (translation = values 9..11, yaw =
//   atan2(values[2], values[8]), authored-mount gate) and the named-export
//   fallback names are evidenced by the read-only remaster reference
//   (vehicle_proto N9.20/N9.25/N9.26/N9.31/N9.32 findings); the named
//   `pitch_speed`/`yaw_speed` rates carry a labelled radians/second
//   assumption because no shipped unit evidence or hashed id exists for
//   them (docs section 2.6: no evidenced hashed ids — none are invented).
// ---------------------------------------------------------------------------

// Prototype classification. `Vehicle` and `Agent` mean the matching root was
// found and decoded; `Unknown` means the payload parsed but carried no
// accepted prototype root (mission objects, composite stubs, out-of-scope
// vehicle families) — the raw remainder is always preserved either way.
enum class EntityPrototypeKind : std::uint8_t {
    Vehicle,
    Agent,
    Unknown,
};

// Returns the stable lowercase name of a kind ("vehicle", "agent",
// "unknown"); any out-of-range value returns "unknown".
const char *jc_entity_prototype_kind_name(EntityPrototypeKind kind) noexcept;

// Sentinel for `EntityPrototype::matched_root` when no root matched.
inline constexpr std::size_t kEntityPrototypeNoRoot = static_cast<std::size_t>(-1);

// One Raw Property variant preserved raw because the typed decode did not
// consume it. `hashed` discriminates the key: true keeps the numeric hashed
// `id` (never mapped to a name), false keeps the named-variant `name`.
// `variant` carries the full decoded variant including its source offset and
// size provenance.
struct PrototypeRawVariant {
    bool hashed = true;
    std::uint32_t id = 0;
    std::string name;
    RawPropertyVariant variant;
};

// Vehicle prototype fields (docs section 2.6 vehicle tables). String members
// decode from a String (Bytes) variant of the hashed id or, when the id is
// absent, from the documented named-export fallback; the two are never
// merged when both exist (hashed wins, the named copy stays raw). Matrix
// members decode only from a Matrix4x3 variant (12 floats, shipped order).
// Missing numeric fields keep their default; there is no coercion.
struct VehiclePrototype {
    // String fields.
    std::string object_name;      // 0xb8fbd88e, named "name"
    std::string class_name;       // 0xef911d14, named "_class"
    std::string display_name;     // 0xc16ed911, named "displayed_name"
    std::string modifier;         // 0x3e730608, named "modifier"
    std::string body_lod;         // 0xdfe26313, named "model"
    std::string tire_lod;         // 0xe2cfbec7, named "wheel_model"
    std::string tire_damaged_lod; // 0x4a1c81fc, named "broken_wheel_model"
    std::string physics_pfx;      // 0x62b03494, named "physic"
    std::string effect_pfx;       // 0xe82d4eb5 (hashed only; no fallback)
    std::string damage_model_dmf; // 0xfbb640e5, named "dmg_file"
    std::string paint_bmp;        // 0xb0ecdc44 (hashed only; "palette" is
                                  // not evidenced as paint and stays raw)
    std::string mounted_weapon;   // 0x274e57fb, named "weapon_name"

    // Mount/occupancy.
    std::string mount_lod; // 0xa4ab5487 (hashed only)
    bool has_mount_matrix = false;
    std::array<float, 12> mount_matrix{};     // 0x316ec15e / named "mg_offset"
    std::array<float, 3> mount_translation{}; // matrix values 9..11
    float mount_yaw = 0.0f;                   // atan2(values[2], values[8])
    // True only when the mount is translated or rotated: an identity mount on
    // an unarmed prototype is the authored default, not a mount (docs section
    // 2.6: limits apply only when a translated or rotated mount exists).
    bool mount_authored = false;
    bool has_mg_gate = false; // 0x2f61d80e / named "has_mg" present
    bool has_mg = false;      // gate value != 0; an unarmed prototype may
                              // still name a weapon while has_mg is false
    bool has_driver_seat = false;
    std::array<float, 12> driver_seat_matrix{};     // 0x5796b6e7 / named
                                                    // "drivers_seat"
    std::array<float, 3> driver_seat_translation{}; // values 9..11
    float driver_seat_yaw = 0.0f;                   // atan2(values[2],
                                                    // values[8])

    // Gun limits, decoded in field order 0x9b92cd11 min pitch, 0x29ae9b9d
    // max pitch, 0x71b9da94 min yaw, 0x9fcd3bc1 max yaw (named fallbacks
    // "min_pitch"/"max_pitch"/"min_yaw"/"max_yaw"). They decode only when a
    // translated or rotated mount exists and all four are Float32.
    bool has_gun_limits = false;
    float gun_min_pitch = 0.0f;
    float gun_max_pitch = 0.0f;
    float gun_min_yaw = 0.0f;
    float gun_max_yaw = 0.0f;

    // Named-export occupancy schema (docs section 2.6: named exports also
    // provide these; the hashed exports carry no name table, so no hashed id
    // is guessed for any of them).
    bool has_drivers_seat_symetric = false;
    std::int32_t drivers_seat_symetric = 0; // named "drivers_seat_symetric"
    bool has_sp = false;                    // named "has_sp" != 0
    bool has_back_seats = false;            // named "has_back_seats" != 0
    bool has_sp_offset = false;             // named "sp_offset" Matrix4x3
    std::array<float, 12> sp_offset{};
    bool has_back_seat = false; // named "back_seat" Matrix4x3
    std::array<float, 12> back_seat{};
    // Named `pitch_speed`/`yaw_speed`: no evidenced hashed ids exist (docs
    // section 2.6), so these decode from named variants only, and only when
    // both are present as Float32. Radians/second is a labelled assumption —
    // the values are decoded floats; the unit is not shipped evidence.
    bool has_named_gun_rates = false;
    float gun_pitch_speed = 0.0f;
    float gun_yaw_speed = 0.0f;
};

// Hashed ids of the agent combat defaults exposed by AgentPrototype (docs
// section 2.6 agent table): 0xca3d2419 weapon id, 0x721305f0 max health and
// 0x00289e92 base behaviour `.xml`. Callers (for example the weapon table
// integration) use the names instead of repeating the literals.
inline constexpr std::uint32_t kAgentPrototypeBaseBehaviourId = 0x00289e92u;
inline constexpr std::uint32_t kAgentPrototypeMaxHealthId = 0x721305f0u;
inline constexpr std::uint32_t kAgentPrototypeWeaponId = 0xca3d2419u;

// Agent prototype fields (docs section 2.6 agent table). All decode from
// hashed variants of the listed ids (no named fallbacks are evidenced for
// agent prototypes). Missing numeric fields default to -1 (docs section 2.6:
// missing numeric defaults return -1); wrong-typed variants never coerce and
// stay raw.
struct AgentPrototype {
    std::string class_name;        // 0xef911d14 (CAgentType/CPDAgentType)
    std::string display_name;      // 0xb8fbd88e
    std::string key_character_lod; // 0x206d0589
    std::string body_lod;          // 0xdfe26313 soldier paperdoll
    // Derived per docs section 2.6: the character `.lod` falls back to the
    // body `.lod` — `key_character_lod` when present, else `body_lod`.
    std::string character_lod;
    std::string skeleton_skl;         // 0xdbb70e08
    std::string animation_upper;      // 0x4ee10b6d upper-body animation set
    std::string animation_full;       // 0x97fbdb91 full-body animation set
    std::string base_behaviour;       // 0x00289e92 (behaviour file string)
    std::int32_t max_health = -1;     // 0x721305f0
    std::int32_t shooting_skill = -1; // 0xe901211e
    std::int32_t weapon_id = -1;      // 0xca3d2419
    std::int32_t faction = -1;        // 0xe2704360
    // 0xa0cc3516 death-token list, preserved as the authored token string;
    // splitting tokens into gameplay events is caller policy.
    std::string death_tokens;
};

// One decoded `.epe` payload. `vehicle` is populated exactly when
// `kind == Vehicle` and `agent` exactly when `kind == Agent`. The raw
// remainder is twofold: `roots` keeps the complete parsed root list (every
// section, offset and size, including undecoded child subtrees and the
// trailing "inst" tag roots), and `raw_variants` indexes every hashed or
// named variant the typed decode did not consume, in source order.
//
// Move-only (the retained tree owns its child nodes); copyable members all
// through. No hidden globals; every constant is file-local.
struct EntityPrototype {
    EntityPrototypeKind kind = EntityPrototypeKind::Unknown;
    // Provenance label of the input payload, as passed to the parse call.
    std::string source;
    VehiclePrototype vehicle;
    AgentPrototype agent;

    // Composite occupant references (docs section 2.6 mount/occupancy:
    // 0x0a7f8a7d passenger, 0x260d2d2b gunner, 0xb8ea267e driver, 0x8a27fd04
    // vehicle). They are read wherever authored — the matched root or a
    // sibling CVehicleType stub root — first non-empty String wins, roots in
    // order. Following a stub to its accepted root and preserving its
    // occupants beyond these ids is deferred (docs section 2.6: composite
    // stubs are followed to the accepted root; that following is a later
    // layer's job).
    std::string composite_passenger;
    std::string composite_gunner;
    std::string composite_driver;
    std::string composite_vehicle;

    // Raw remainder: the complete parsed root list plus the flat index of
    // unconsumed variants.
    std::vector<RawPropertyNode> roots;
    std::vector<PrototypeRawVariant> raw_variants;
    // Index into `roots` of the root the typed kind decoded from, or
    // kEntityPrototypeNoRoot for Unknown.
    std::size_t matched_root = kEntityPrototypeNoRoot;
};

// Parses one complete `.epe` payload.
//
// Inputs: `bytes` is the whole payload; `source` labels errors and error
// offsets are byte offsets into `bytes`.
// Outputs: on success one EntityPrototype (kind Vehicle/Agent/Unknown as
// documented above; an empty input yields an empty root list and kind
// Unknown, not an error). On failure nothing is returned and the structured
// error explains why.
// Errors: every Raw Property structural failure of the payload (truncated
// nodes/sections/variants, oversized strings or arrays, nesting deeper than
// kRawPropertyMaxDepth, section/variant type values outside the documented
// sets) is propagated with the caller's `source`, offset and reason. This
// layer adds no failure modes of its own: an unrecognizable class is an
// Unknown prototype with the raw remainder preserved, never an error.
JCResult<EntityPrototype> jc_parse_entity_prototype(std::span<const std::uint8_t> bytes,
                                                    std::string_view source = "entity_prototype");

// Resolves an `.ee` mission reference to its `.epe` payload name
// (docs section 2.6: ".ee references resolve by basename with extension
// swap to .epe; .ee is a reference spelling, not a separate observed magic
// container").
//
// Inputs: `reference` is one reference string; path separators are preserved
// verbatim. Outputs: ".ee" (case-insensitive) is replaced by ".epe" at the
// end of the reference; a reference already ending in ".epe" is returned
// unchanged; any other reference gets ".epe" appended. An empty reference
// yields an empty string. The basename half of resolution (shipped entries
// are bare basenames and SARC lookup matches bare basenames against full
// build paths case-insensitively) belongs to the archive layer
// (ArchiveReader::find_entries); this function rewrites the spelling only.
std::string jc_resolve_epe_reference(std::string_view reference);

} // namespace just_godot
