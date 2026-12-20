#pragma once

#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Weapon table reader (docs/playability-plan.md W6.1;
// docs/decoding-reference.md sections 2.6 and 7.14; jcause N10.0/N10.4).
//
// The shipped weapon table is a TEXT Raw Property document: the top-level
// record is `<object name="weapons">` and holds 44 `<object name="weapon_N">`
// records, each a list of `<value name="..." type="int|float|string">text</value>`
// properties. The original executable asks for `Settings\weapons_pc.bin`;
// pc.tab carries no record names, so the document is found by its root tag and
// field set (5 identical-root copies ship; they differ only by the optional
// `ammo_explosion_effect` string).
//
// This is the text form of the Raw Property family, not the binary section
// grammar of the archive-layer reader: `<object>` nests, `<value>` carries the
// authored text, and `<!-- ... -->` comments may appear anywhere between tags
// (the shipped document has 200 of them, including inside every weapon). The
// parser blanks comments in place, so every recorded offset is the byte offset
// in the caller's input.
//
// Provenance and retention:
//
// - Every authored property is retained in `JcWeaponRecord::properties` in
//   document order with its authored name (the text document's field id), its
//   authored type attribute, its trimmed text, its byte offset and its decode
//   state. Unknown names are never dropped; a duplicate name keeps both copies
//   (the typed member takes the first, matching the reference loader's map
//   semantics); a known name whose type/text does not decode is `invalid`, not
//   silently defaulted.
// - No property-name table is invented: names are shipped strings. The one
//   hashed carrier is the agent prototype (`0xca3d2419`, `0x721305f0`,
//   `0x00289e92`), whose ids are exposed by prototype_reader.hpp.
// - Numeric text follows the reference parse: integers accept the authored
//   "5.0" spelling (rounded), floats accept int or float spellings, and a
//   non-finite or trailing-garbage number is invalid.
// - Fields the original code owns at run time (projectile flight, explosions,
//   vehicle mounts, scope FOV application, aim cones) exist in
//   `JcWeaponRecord::native` labelled `native` with no value: the table carries
//   no column for them and no number is invented. Decoded columns that feed
//   those systems stay decoded on the record.
// - The document is read-only shipped data: nothing here writes, caches or
//   commits an asset.
//
// The canonical hash is FNV-1a 64 over the records in ascending id order
// (equal ids keep document order) and every property in document order, so it
// is independent of the record order in the source document and repeated
// parses of the same bytes are identical.
// ---------------------------------------------------------------------------

// Parser caps, enforced with structured errors while parsing.
inline constexpr std::size_t kJcWeaponMaxDepth = 32;
inline constexpr std::size_t kJcWeaponMaxObjects = 4096;
inline constexpr std::size_t kJcWeaponMaxProperties = 4096;
inline constexpr std::size_t kJcWeaponMaxNameLength = 256;
inline constexpr std::size_t kJcWeaponMaxTextLength = kRawPropertyMaxString;

// What the typed decode did with one authored property.
enum class JcWeaponPropertyState : std::uint8_t {
    decoded,   // a typed record member decoded from this property
    duplicate, // a later copy of an already decoded property name
    unknown,   // the authored name is not part of the typed schema
    invalid,   // a known name whose type/text does not decode
};

// Stable lowercase name ("decoded", "duplicate", "unknown", "invalid").
const char *jc_weapon_property_state_name(JcWeaponPropertyState state) noexcept;

// One authored `<value>` property, retained exactly as shipped.
struct JcWeaponProperty {
    // Position in its owning object's document order (0-based).
    std::uint32_t index = 0;
    // Authored property name: the text document's field id. Hash-like decimal
    // names would stay verbatim; the shipped weapons use readable names.
    std::string name;
    // Authored `type` attribute ("int", "float", "string", ...), verbatim.
    std::string type;
    // Trimmed text payload, verbatim otherwise.
    std::string text;
    // Byte offset of the opening `<value` tag in the parsed input.
    JCOffset offset = 0;
    // Shipped bytes are decoded evidence for every retained property.
    JCProvenance provenance = JCProvenance::decoded;
    JcWeaponPropertyState state = JcWeaponPropertyState::unknown;
};

// One field the original weapon code computes at run time. `provenance` is
// always native here, `resolved` stays false and `value` stays empty: the
// table has no authored column for it and no number is invented.
// `decoded_inputs` names the decoded record columns that feed the native
// system, if any; `note` says what stays native.
struct JcWeaponNativeField {
    std::string_view name;
    JCProvenance provenance = JCProvenance::native;
    bool resolved = false;
    std::optional<float> value;
    std::string_view decoded_inputs;
    std::string_view note;
};

// The five original-code-owned systems named by W6.1. Every field is present
// on every record and labelled native/unset.
struct JcWeaponNativeFields {
    JcWeaponNativeField projectile_flight{
        "projectile_flight",
        JCProvenance::native,
        false,
        std::nullopt,
        "ammo_velocity",
        "flight integration, gravity and drag belong to the original code; the table has no "
        "gravity or drag column",
    };
    JcWeaponNativeField explosion{
        "explosion",
        JCProvenance::native,
        false,
        std::nullopt,
        "ammo_area_damage_radius",
        "explosion damage, force, timing and falloff belong to the original code; only the area "
        "radius is authored",
    };
    JcWeaponNativeField vehicle_mount{
        "vehicle_mount",
        JCProvenance::native,
        false,
        std::nullopt,
        "usableinvehicle",
        "mount transform, limits, seats and gunner wiring belong to the original code",
    };
    JcWeaponNativeField scope_fov{
        "scope_fov",
        JCProvenance::native,
        false,
        std::nullopt,
        "scope, scope_min_fov, scope_max_fov, scope_shake_factor",
        "the authored FOV numbers are decoded; blending them into the camera is original-code "
        "owned",
    };
    JcWeaponNativeField aim_cone{
        "aim_cone",
        JCProvenance::native,
        false,
        std::nullopt,
        "minaimangledeg, maxaimangledeg, aim_max_range_ai, aim_max_range_player",
        "the authored angles and ranges are decoded; cone gating and aim assist are "
        "original-code owned",
    };
};

// One decoded `<object name="weapon_N">` record. Typed members name the
// authored column in their comment; defaults are the reference reader's
// defaults for an absent column (they are not shipped values). Use
// `has(name)` to tell an absent column from an authored default.
struct JcWeaponRecord {
    std::string object_name; // authored object name, e.g. "weapon_12"

    // Identity / presentation.
    int id = -1;               // id
    std::string name;          // name (internal, e.g. "1H SMG")
    std::string display_name;  // display_name
    std::string model;         // model: RBMDL reference
    std::string model_stem;    // derived: basename without directory/extension
    int weapon_type = 0;       // weapontype
    int anim_type = 0;         // animtype
    int icon_index = -1;       // icon_index
    std::string master_weapon; // master_weapon

    // Accuracy / aim.
    float accuracy_ai = 1.0f;         // accuracy_ai
    float accuracy_player = 1.0f;     // accuracy_player
    float aim_range_ai = 0.0f;        // aim_max_range_ai
    float aim_range_player = 0.0f;    // aim_max_range_player
    float min_aim_angle_deg = 45.0f;  // minaimangledeg
    float max_aim_angle_deg = 135.0f; // maxaimangledeg

    // Damage / range / rate / ammo.
    float damage_ai = 0.0f;     // ammo_max_damage_ai
    float damage_player = 0.0f; // ammo_max_damage_player
    float range = 0.0f;         // ammo_max_range
    float fire_interval = 0.0f; // firerate (seconds)
    int magazine = 0;           // magazinesize (0/-1 = no magazine)
    float reload_time = 0.0f;   // reloadtime
    float ammo_velocity = 0.0f; // ammo_velocity
    float area_radius = 0.0f;   // ammo_area_damage_radius
    int pellets = 1;            // bulletspershot
    int bullet_type = 0;        // bullettype

    // Miss model (AI spread).
    float miss_min_distance = 0.6f;     // miss_min_distance
    float miss_max_distance = 1.2f;     // miss_max_distance
    float miss_shrink_distance = 20.0f; // miss_shrink_distance

    // Burst model.
    int min_burst = 1;            // min_burst_bullets
    int max_burst = 1;            // max_burst_bullets
    float min_burst_delay = 0.0f; // min_burst_delay
    float max_burst_delay = 0.0f; // max_burst_delay

    // Flags / interaction.
    bool use_against_vehicles = false;   // use_against_vehicles
    bool unlimited_ammo = false;         // unlimited_ammo
    bool usable_in_vehicle = false;      // usableinvehicle
    bool click_fire = false;             // click_fire
    float min_click_delay = 0.0f;        // min_click_delay
    float max_click_delay = 0.0f;        // max_click_delay
    bool play_recoil_on_release = false; // play_recoil_on_release
    bool eject_shells_on_fire = false;   // eject_shells_on_fire
    bool scoped = false;                 // scope
    float scope_min_fov = 0.0f;          // scope_min_fov
    float scope_max_fov = 0.0f;          // scope_max_fov
    float scope_shake_factor = 0.0f;     // scope_shake_factor
    int silencer = 0;                    // silencer

    // Sound ids (authored ids; binding an id to a shipped sound family is a
    // native interpretation, not a shipped name table).
    int sound_weapon_id = -1; // soundweaponid
    int sound_fire_id = -1;   // soundfireid
    int sound_reload_id = -1; // soundreloadid
    int sound_click_id = -1;  // soundclickid

    // Effects.
    std::string fire_effect_1;                    // fireeffectid1
    std::string fire_effect_2;                    // fireeffectid2
    std::string fire_effect_6;                    // fireeffectid6
    std::array<float, 3> fire_effect_position{};  // fireeffectpos_x/y/z
    std::string shell_effect_1;                   // shelleffectid1
    std::array<float, 3> shell_effect_position{}; // shelleffectpos_x/y/z
    std::string explosion_effect;                 // ammo_explosion_effect

    // Original-code-owned systems: present, native, unset.
    JcWeaponNativeFields native;

    // Every authored property in document order (recognised or not).
    std::vector<JcWeaponProperty> properties;

    // First authored property with `name`, or nullptr. Duplicates keep the
    // first occurrence (reference map semantics).
    const JcWeaponProperty *find(std::string_view name) const noexcept;
    bool has(std::string_view name) const noexcept;
    std::size_t unknown_property_count() const noexcept;
    std::size_t invalid_property_count() const noexcept;
};

// The decoded document: records in document order plus corpus provenance.
struct JcWeaponTable {
    std::vector<JcWeaponRecord> weapons;
    // Authored values on the weapons root itself (the shipped document has
    // `weaponcount` between weapon records). Retained verbatim; no root
    // schema is invented, so they stay `unknown` with their offset.
    std::vector<JcWeaponProperty> root_properties;
    // Caller-supplied source label of the parsed payload.
    std::string source;
    // Set by jc_load_weapon_table: pc.tab record id of the selected copy.
    std::uint32_t source_record = 0;
    // Set by jc_load_weapon_table: parsed copies in pc.tab.
    int source_copies = 0;
    // Set by jc_load_weapon_table: root-tagged candidates that failed to
    // parse or held fewer than four records.
    int source_rejected = 0;
    std::size_t property_count = 0;
    std::size_t unknown_property_count = 0;
    std::size_t invalid_property_count = 0;

    const JcWeaponRecord *by_id(int id) const noexcept;
    // Case-insensitive authored internal or display name.
    const JcWeaponRecord *by_name(std::string_view name) const noexcept;
    // Matches the authored `model` against a mesh spec/stem, e.g.
    // "weap_006.lod" or "Weapons\WEAP_006_lod4.rbm".
    const JcWeaponRecord *by_model(std::string_view spec) const noexcept;
    // FNV-1a 64, canonical record/property order (see the file comment).
    std::uint64_t canonical_hash() const noexcept;
};

// Parses one complete text Raw Property weapon document.
//
// Inputs: `bytes` is the whole payload; `source` labels errors and error
// offsets are byte offsets into `bytes`.
// Outputs: on success the typed table (records in document order) with every
// property retained.
// Errors (malformed): empty input, a missing/mismatched/unknown tag,
// unterminated comment/tag/value text, trailing content after the root, a root
// not named "weapons", a value outside an object, a nested object inside a
// weapon record, a weapon record without a decodable `id` or `name`, and the
// caps above.
JCResult<JcWeaponTable> jc_parse_weapon_table(std::span<const std::uint8_t> bytes,
                                              std::string_view source = "weapons_pc.bin");

// Scans every pc.tab record in the reference size window (32..400000 bytes) for
// the `<object name="weapons">` document and returns the most complete copy
// (most records, then most properties, then lowest record id). Errors when no
// copy parses. Reads record payloads through the ArchiveReader; nothing is
// written or cached.
JCResult<JcWeaponTable> jc_load_weapon_table(const ArchiveReader &archive,
                                             std::string_view source = "pc.tab");

// Agent prototype integration: resolves an agent's 0xca3d2419 default weapon
// id against the table. Returns nullptr when the id is unset (-1) or absent.
// The 0x721305f0 max health and 0x00289e92 base behaviour stay on
// AgentPrototype itself.
const JcWeaponRecord *jc_weapon_for_agent(const JcWeaponTable &table,
                                          const AgentPrototype &agent) noexcept;

// Deterministic one-line-per-record census plus a summary line (diagnostics;
// no wall clock, no locale-dependent formatting).
std::string jc_dump_weapon_table(const JcWeaponTable &table);

} // namespace just_godot
