#include "assets/prototype_reader.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Hashed ids (docs/decoding-reference.md section 2.6). They stay numeric
// here and in every raw retention path; no property-name table is invented.
// ---------------------------------------------------------------------------
namespace {

// Shared class id and vehicle/agent field ids.
constexpr std::uint32_t kClassId = 0xef911d14u;
constexpr std::uint32_t kObjectName = 0xb8fbd88eu; // vehicle object name,
                                                   // agent display name
constexpr std::uint32_t kVehicleDisplayName = 0xc16ed911u;
constexpr std::uint32_t kVehicleModifier = 0x3e730608u;
constexpr std::uint32_t kBodyLod = 0xdfe26313u;
constexpr std::uint32_t kTireLod = 0xe2cfbec7u;
constexpr std::uint32_t kTireDamagedLod = 0x4a1c81fcu;
constexpr std::uint32_t kPhysicsPfx = 0x62b03494u;
constexpr std::uint32_t kEffectPfx = 0xe82d4eb5u;
constexpr std::uint32_t kDamageModelDmf = 0xfbb640e5u;
constexpr std::uint32_t kPaintBmp = 0xb0ecdc44u;
constexpr std::uint32_t kMountedWeapon = 0x274e57fbu;

// Mount/occupancy ids.
constexpr std::uint32_t kMountLod = 0xa4ab5487u;
constexpr std::uint32_t kMountMatrix = 0x316ec15eu;
constexpr std::uint32_t kHasMg = 0x2f61d80eu;
constexpr std::uint32_t kDriverSeat = 0x5796b6e7u;
constexpr std::uint32_t kCompositePassenger = 0x0a7f8a7du;
constexpr std::uint32_t kCompositeGunner = 0x260d2d2bu;
constexpr std::uint32_t kCompositeDriver = 0xb8ea267eu;
constexpr std::uint32_t kCompositeVehicle = 0x8a27fd04u;

// Gun limits, in the docs' field order.
constexpr std::uint32_t kGunMinPitch = 0x9b92cd11u;
constexpr std::uint32_t kGunMaxPitch = 0x29ae9b9du;
constexpr std::uint32_t kGunMinYaw = 0x71b9da94u;
constexpr std::uint32_t kGunMaxYaw = 0x9fcd3bc1u;

// Agent field ids.
constexpr std::uint32_t kKeyCharacterLod = 0x206d0589u;
constexpr std::uint32_t kSkeletonSkl = 0xdbb70e08u;
constexpr std::uint32_t kAnimationUpper = 0x4ee10b6du;
constexpr std::uint32_t kAnimationFull = 0x97fbdb91u;
constexpr std::uint32_t kBaseBehaviour = 0x00289e92u;
constexpr std::uint32_t kMaxHealth = 0x721305f0u;
constexpr std::uint32_t kShootingSkill = 0xe901211eu;
constexpr std::uint32_t kWeaponId = 0xca3d2419u;
constexpr std::uint32_t kFaction = 0xe2704360u;
constexpr std::uint32_t kDeathTokens = 0xa0cc3516u;

// Named-export fallbacks. The shipped hashed exports carry no name table, so
// only these names are bound, exactly as evidenced by the read-only remaster
// reference (vehicle_proto N9.20/N9.25/N9.26/N9.31/N9.32: the named LAVE_006/
// LAVE_007 source exports spell the same fields, e.g. the named `drivers_seat`
// value equals the 0x5796b6e7 payload). `pitch_speed`/`yaw_speed` and the
// named occupancy schema have no hashed ids and are looked up by name only.
constexpr std::string_view kNamedClass = "_class";
constexpr std::string_view kNamedObjectName = "name";
constexpr std::string_view kNamedDisplayName = "displayed_name";
constexpr std::string_view kNamedModifier = "modifier";
constexpr std::string_view kNamedBodyLod = "model";
constexpr std::string_view kNamedTireLod = "wheel_model";
constexpr std::string_view kNamedTireDamagedLod = "broken_wheel_model";
constexpr std::string_view kNamedPhysicsPfx = "physic";
constexpr std::string_view kNamedDamageModel = "dmg_file";
constexpr std::string_view kNamedMountedWeapon = "weapon_name";
constexpr std::string_view kNamedMountMatrix = "mg_offset";
constexpr std::string_view kNamedHasMg = "has_mg";
constexpr std::string_view kNamedDriverSeat = "drivers_seat";
constexpr std::string_view kNamedGunMinPitch = "min_pitch";
constexpr std::string_view kNamedGunMaxPitch = "max_pitch";
constexpr std::string_view kNamedGunMinYaw = "min_yaw";
constexpr std::string_view kNamedGunMaxYaw = "max_yaw";
constexpr std::string_view kNamedDriversSeatSymetric = "drivers_seat_symetric";
constexpr std::string_view kNamedHasSp = "has_sp";
constexpr std::string_view kNamedHasBackSeats = "has_back_seats";
constexpr std::string_view kNamedSpOffset = "sp_offset";
constexpr std::string_view kNamedBackSeat = "back_seat";
constexpr std::string_view kNamedPitchSpeed = "pitch_speed";
constexpr std::string_view kNamedYawSpeed = "yaw_speed";

// Authored-mount gate thresholds (read-only remaster reference, N9.20): the
// unarmed prototypes carry the field with identity values, so only a
// translated or rotated basis counts as an authored mount.
constexpr float kMountTranslationEpsilon = 1e-5f;
constexpr float kMountYawSineEpsilon = 1e-4f;

char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_lower(text[i]) != ascii_lower(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    return starts_with_ci(text.substr(text.size() - suffix.size()), suffix);
}

bool contains_ci(std::string_view text, std::string_view needle) {
    if (needle.size() > text.size()) {
        return false;
    }
    for (std::size_t start = 0; start + needle.size() <= text.size(); ++start) {
        if (starts_with_ci(text.substr(start, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

// Accepted vehicle roots (docs section 2.6): CCar*, CAirPlane*, CBoat*,
// CSubmarine*. Helicopter, motorbike and tank roots remain outside the
// decoder.
bool is_vehicle_class(std::string_view class_name) {
    return starts_with_ci(class_name, "CCar") || starts_with_ci(class_name, "CAirPlane") ||
           starts_with_ci(class_name, "CBoat") || starts_with_ci(class_name, "CSubmarine");
}

// Agent roots (docs section 2.6): classes containing "agenttype" cover the
// documented CAgentType and CPDAgentType roots.
bool is_agent_class(std::string_view class_name) {
    return contains_ci(class_name, "agenttype");
}

std::string text_of(const RawPropertyVariant &variant) {
    return std::string(reinterpret_cast<const char *>(variant.byte_data.data()),
                       variant.byte_data.size());
}

bool is_consumed(JCOffset offset, const std::vector<JCOffset> &consumed) {
    for (JCOffset used : consumed) {
        if (used == offset) {
            return true;
        }
    }
    return false;
}

// Type-strict field lookups: the hashed id wins when it carries the
// documented variant type; otherwise the evidenced named-export fallback is
// tried. A wrong-typed hashed variant never coerces and never shadows the
// named fallback (it stays in the raw remainder).
const RawPropertyVariant *find_string_field(const RawPropertyNode &node, std::uint32_t id,
                                            std::string_view named_name) {
    if (const RawPropertyVariant *found = node.find_hashed_variant_recursive(id);
        found != nullptr && found->type == RawPropertyVariantType::Bytes) {
        return found;
    }
    if (!named_name.empty()) {
        if (const RawPropertyVariant *found = node.find_named_variant_recursive(named_name);
            found != nullptr && found->type == RawPropertyVariantType::Bytes) {
            return found;
        }
    }
    return nullptr;
}

const RawPropertyVariant *find_matrix_field(const RawPropertyNode &node, std::uint32_t id,
                                            std::string_view named_name) {
    if (const RawPropertyVariant *found = node.find_hashed_variant_recursive(id);
        found != nullptr && found->type == RawPropertyVariantType::Matrix4x3 &&
        found->float_values.size() >= 12) {
        return found;
    }
    if (!named_name.empty()) {
        if (const RawPropertyVariant *found = node.find_named_variant_recursive(named_name);
            found != nullptr && found->type == RawPropertyVariantType::Matrix4x3 &&
            found->float_values.size() >= 12) {
            return found;
        }
    }
    return nullptr;
}

const RawPropertyVariant *find_int_field(const RawPropertyNode &node, std::uint32_t id,
                                         std::string_view named_name) {
    if (const RawPropertyVariant *found = node.find_hashed_variant_recursive(id);
        found != nullptr && found->type == RawPropertyVariantType::Int32) {
        return found;
    }
    if (!named_name.empty()) {
        if (const RawPropertyVariant *found = node.find_named_variant_recursive(named_name);
            found != nullptr && found->type == RawPropertyVariantType::Int32) {
            return found;
        }
    }
    return nullptr;
}

const RawPropertyVariant *find_float_field(const RawPropertyNode &node, std::uint32_t id,
                                           std::string_view named_name) {
    if (const RawPropertyVariant *found = node.find_hashed_variant_recursive(id);
        found != nullptr && found->type == RawPropertyVariantType::Float32) {
        return found;
    }
    if (!named_name.empty()) {
        if (const RawPropertyVariant *found = node.find_named_variant_recursive(named_name);
            found != nullptr && found->type == RawPropertyVariantType::Float32) {
            return found;
        }
    }
    return nullptr;
}

const RawPropertyVariant *find_named_of_type(const RawPropertyNode &node, std::string_view name,
                                             RawPropertyVariantType type) {
    const RawPropertyVariant *found = node.find_named_variant_recursive(name);
    if (found != nullptr && found->type == type) {
        return found;
    }
    return nullptr;
}

// Class text: hashed 0xef911d14 first, named "_class" fallback (named source
// exports spell the class under that name). nullopt when neither carries a
// String variant.
const RawPropertyVariant *find_class_variant(const RawPropertyNode &root) {
    if (const RawPropertyVariant *found = root.find_hashed_variant_recursive(kClassId);
        found != nullptr && found->type == RawPropertyVariantType::Bytes) {
        return found;
    }
    return find_named_of_type(root, kNamedClass, RawPropertyVariantType::Bytes);
}

// Mount/seat interpretation (docs section 2.6): translation uses values
// 9..11 and yaw is atan2(values[2], values[8]). Returns the gate result for
// whether the matrix describes a translated or rotated mount/seat.
bool apply_matrix_fields(const RawPropertyVariant &matrix, std::array<float, 12> &target,
                         std::array<float, 3> &translation, float &yaw) {
    for (std::size_t i = 0; i < target.size(); ++i) {
        target[i] = matrix.float_values[i];
    }
    translation = {matrix.float_values[9], matrix.float_values[10], matrix.float_values[11]};
    yaw = std::atan2(matrix.float_values[2], matrix.float_values[8]);
    const float translation_size =
        std::fabs(translation[0]) + std::fabs(translation[1]) + std::fabs(translation[2]);
    return translation_size > kMountTranslationEpsilon ||
           std::fabs(std::sin(yaw)) > kMountYawSineEpsilon;
}

void decode_vehicle(const RawPropertyNode &root, VehiclePrototype &out,
                    std::vector<JCOffset> &consumed) {
    auto take_text = [&](std::uint32_t id, std::string_view named, std::string &dest) {
        if (const RawPropertyVariant *found = find_string_field(root, id, named);
            found != nullptr) {
            dest = text_of(*found);
            consumed.push_back(found->offset);
        }
    };
    take_text(kObjectName, kNamedObjectName, out.object_name);
    take_text(kVehicleDisplayName, kNamedDisplayName, out.display_name);
    take_text(kVehicleModifier, kNamedModifier, out.modifier);
    take_text(kBodyLod, kNamedBodyLod, out.body_lod);
    take_text(kTireLod, kNamedTireLod, out.tire_lod);
    take_text(kTireDamagedLod, kNamedTireDamagedLod, out.tire_damaged_lod);
    take_text(kPhysicsPfx, kNamedPhysicsPfx, out.physics_pfx);
    // The effect `.pfx` has no named fallback and never falls back to the
    // physics `.pfx`: the two ids are independent typed fields.
    take_text(kEffectPfx, {}, out.effect_pfx);
    take_text(kDamageModelDmf, kNamedDamageModel, out.damage_model_dmf);
    // Paint has no named fallback: the named exports spell a `palette` field
    // whose identity as paint is not evidenced, so it stays raw.
    take_text(kPaintBmp, {}, out.paint_bmp);
    take_text(kMountedWeapon, kNamedMountedWeapon, out.mounted_weapon);
    if (const RawPropertyVariant *found = find_class_variant(root); found != nullptr) {
        out.class_name = text_of(*found);
        consumed.push_back(found->offset);
    }

    // Mount `.lod` (hashed only).
    take_text(kMountLod, {}, out.mount_lod);

    // Mount Matrix4x3: hashed 0x316ec15e, named "mg_offset" fallback.
    if (const RawPropertyVariant *found = find_matrix_field(root, kMountMatrix, kNamedMountMatrix);
        found != nullptr) {
        out.has_mount_matrix = true;
        out.mount_authored =
            apply_matrix_fields(*found, out.mount_matrix, out.mount_translation, out.mount_yaw);
        consumed.push_back(found->offset);
    }

    // has_mg gate: an unarmed prototype can name a weapon while has_mg is 0.
    if (const RawPropertyVariant *found = find_int_field(root, kHasMg, kNamedHasMg);
        found != nullptr) {
        out.has_mg_gate = true;
        out.has_mg = found->int32_value != 0;
        consumed.push_back(found->offset);
    }

    // Driver seat Matrix4x3: hashed 0x5796b6e7, named "drivers_seat"
    // fallback (value-linked in the remaster reference, N9.31).
    if (const RawPropertyVariant *found = find_matrix_field(root, kDriverSeat, kNamedDriverSeat);
        found != nullptr) {
        out.has_driver_seat = true;
        apply_matrix_fields(*found, out.driver_seat_matrix, out.driver_seat_translation,
                            out.driver_seat_yaw);
        consumed.push_back(found->offset);
    }

    // Gun limits decode only when a translated or rotated mount exists
    // (docs section 2.6); the unarmed prototype's +-0.75-style values are its
    // placeholder, not a mounted-gun envelope. All four must be Float32.
    if (out.mount_authored) {
        const RawPropertyVariant *limits[4] = {
            find_float_field(root, kGunMinPitch, kNamedGunMinPitch),
            find_float_field(root, kGunMaxPitch, kNamedGunMaxPitch),
            find_float_field(root, kGunMinYaw, kNamedGunMinYaw),
            find_float_field(root, kGunMaxYaw, kNamedGunMaxYaw),
        };
        bool all_found = true;
        for (const RawPropertyVariant *limit : limits) {
            all_found = all_found && limit != nullptr;
        }
        if (all_found) {
            out.has_gun_limits = true;
            out.gun_min_pitch = limits[0]->float32_value;
            out.gun_max_pitch = limits[1]->float32_value;
            out.gun_min_yaw = limits[2]->float32_value;
            out.gun_max_yaw = limits[3]->float32_value;
            for (const RawPropertyVariant *limit : limits) {
                consumed.push_back(limit->offset);
            }
        }
    }

    // Named-export occupancy schema (no hashed ids are evidenced for any of
    // these, so none are guessed).
    if (const RawPropertyVariant *found =
            find_named_of_type(root, kNamedDriversSeatSymetric, RawPropertyVariantType::Int32);
        found != nullptr) {
        out.has_drivers_seat_symetric = true;
        out.drivers_seat_symetric = found->int32_value;
        consumed.push_back(found->offset);
    }
    if (const RawPropertyVariant *found =
            find_named_of_type(root, kNamedHasSp, RawPropertyVariantType::Int32);
        found != nullptr) {
        out.has_sp = found->int32_value != 0;
        consumed.push_back(found->offset);
    }
    if (const RawPropertyVariant *found =
            find_named_of_type(root, kNamedHasBackSeats, RawPropertyVariantType::Int32);
        found != nullptr) {
        out.has_back_seats = found->int32_value != 0;
        consumed.push_back(found->offset);
    }
    if (const RawPropertyVariant *found =
            find_named_of_type(root, kNamedSpOffset, RawPropertyVariantType::Matrix4x3);
        found != nullptr && found->float_values.size() >= 12) {
        out.has_sp_offset = true;
        for (std::size_t i = 0; i < out.sp_offset.size(); ++i) {
            out.sp_offset[i] = found->float_values[i];
        }
        consumed.push_back(found->offset);
    }
    if (const RawPropertyVariant *found =
            find_named_of_type(root, kNamedBackSeat, RawPropertyVariantType::Matrix4x3);
        found != nullptr && found->float_values.size() >= 12) {
        out.has_back_seat = true;
        for (std::size_t i = 0; i < out.back_seat.size(); ++i) {
            out.back_seat[i] = found->float_values[i];
        }
        consumed.push_back(found->offset);
    }
    // Named `pitch_speed`/`yaw_speed`: no evidenced hashed ids exist (docs
    // section 2.6), so both named Float32 variants must be present. The
    // radians/second unit is a labelled assumption, not shipped evidence.
    const RawPropertyVariant *pitch_speed =
        find_named_of_type(root, kNamedPitchSpeed, RawPropertyVariantType::Float32);
    const RawPropertyVariant *yaw_speed =
        find_named_of_type(root, kNamedYawSpeed, RawPropertyVariantType::Float32);
    if (pitch_speed != nullptr && yaw_speed != nullptr) {
        out.has_named_gun_rates = true;
        out.gun_pitch_speed = pitch_speed->float32_value;
        out.gun_yaw_speed = yaw_speed->float32_value;
        consumed.push_back(pitch_speed->offset);
        consumed.push_back(yaw_speed->offset);
    }
}

void decode_agent(const RawPropertyNode &root, AgentPrototype &out,
                  std::vector<JCOffset> &consumed) {
    auto take_text = [&](std::uint32_t id, std::string &dest) {
        if (const RawPropertyVariant *found = root.find_hashed_variant_recursive(id);
            found != nullptr && found->type == RawPropertyVariantType::Bytes) {
            dest = text_of(*found);
            consumed.push_back(found->offset);
        }
    };
    auto take_int = [&](std::uint32_t id, std::int32_t &dest) {
        if (const RawPropertyVariant *found = root.find_hashed_variant_recursive(id);
            found != nullptr && found->type == RawPropertyVariantType::Int32) {
            dest = found->int32_value;
            consumed.push_back(found->offset);
        }
        // Missing or wrong-typed keeps the -1 default (docs section 2.6);
        // the wrong-typed variant stays in the raw remainder.
    };
    if (const RawPropertyVariant *found = find_class_variant(root); found != nullptr) {
        out.class_name = text_of(*found);
        consumed.push_back(found->offset);
    }
    take_text(kObjectName, out.display_name);
    take_text(kKeyCharacterLod, out.key_character_lod);
    take_text(kBodyLod, out.body_lod);
    // Character `.lod` falls back to the body `.lod` (docs section 2.6).
    out.character_lod = out.key_character_lod.empty() ? out.body_lod : out.key_character_lod;
    take_text(kSkeletonSkl, out.skeleton_skl);
    take_text(kAnimationUpper, out.animation_upper);
    take_text(kAnimationFull, out.animation_full);
    take_text(kBaseBehaviour, out.base_behaviour);
    take_int(kMaxHealth, out.max_health);
    take_int(kShootingSkill, out.shooting_skill);
    take_int(kWeaponId, out.weapon_id);
    take_int(kFaction, out.faction);
    take_text(kDeathTokens, out.death_tokens);
}

// Reads the composite occupant ids wherever authored (the matched root or a
// sibling CVehicleType stub root). First non-empty String wins, roots in
// order; the references are recorded but never followed (that following is
// deferred).
void scan_composite_refs(const std::vector<RawPropertyNode> &roots, EntityPrototype &out,
                         std::vector<JCOffset> &consumed) {
    const std::pair<std::uint32_t, std::string *> ids[4] = {
        {kCompositePassenger, &out.composite_passenger},
        {kCompositeGunner, &out.composite_gunner},
        {kCompositeDriver, &out.composite_driver},
        {kCompositeVehicle, &out.composite_vehicle},
    };
    for (const RawPropertyNode &root : roots) {
        for (const auto &[id, dest] : ids) {
            if (!dest->empty()) {
                continue;
            }
            const RawPropertyVariant *found = root.find_hashed_variant_recursive(id);
            if (found != nullptr && found->type == RawPropertyVariantType::Bytes &&
                !found->byte_data.empty()) {
                *dest = text_of(*found);
                consumed.push_back(found->offset);
            }
        }
    }
}

// Deterministic depth-first walk collecting every variant the typed decode
// did not consume: per node, each section's variants in section order (a
// section carries either named or hashed variants, never both), then the
// named child subtrees in order, then the hashed child subtrees in order.
void collect_raw_variants(const RawPropertyNode &node, const std::vector<JCOffset> &consumed,
                          std::vector<PrototypeRawVariant> &out) {
    std::vector<const RawPropertyNode *> named_children;
    std::vector<const RawPropertyNode *> hashed_children;
    for (const RawPropertySection &section : node.sections) {
        for (const RawPropertyNamedVariant &named : section.named_variants) {
            if (!is_consumed(named.variant.offset, consumed)) {
                out.push_back(PrototypeRawVariant{false, 0, named.name, named.variant});
            }
        }
        for (const RawPropertyHashedVariant &hashed : section.hashed_variants) {
            if (!is_consumed(hashed.variant.offset, consumed)) {
                out.push_back(PrototypeRawVariant{true, hashed.id, std::string(), hashed.variant});
            }
        }
        for (const RawPropertyNamedChild &child : section.named_children) {
            named_children.push_back(child.node.get());
        }
        for (const RawPropertyHashedChild &child : section.hashed_children) {
            hashed_children.push_back(child.node.get());
        }
    }
    for (const RawPropertyNode *child : named_children) {
        collect_raw_variants(*child, consumed, out);
    }
    for (const RawPropertyNode *child : hashed_children) {
        collect_raw_variants(*child, consumed, out);
    }
}

} // namespace

const char *jc_entity_prototype_kind_name(EntityPrototypeKind kind) noexcept {
    switch (kind) {
    case EntityPrototypeKind::Vehicle:
        return "vehicle";
    case EntityPrototypeKind::Agent:
        return "agent";
    case EntityPrototypeKind::Unknown:
        break;
    }
    return "unknown";
}

JCResult<EntityPrototype> jc_parse_entity_prototype(std::span<const std::uint8_t> bytes,
                                                    std::string_view source) {
    auto parsed = raw_property_parse_root_list(bytes, source);
    if (!parsed) {
        return JCResult<EntityPrototype>::err(parsed.error());
    }
    EntityPrototype prototype;
    prototype.source = std::string(source);
    prototype.roots = std::move(parsed.value());

    std::vector<JCOffset> consumed;
    scan_composite_refs(prototype.roots, prototype, consumed);

    // The first accepted prototype root in file order wins: vehicle classes
    // before agent classes only decide which kind that root decodes as.
    for (std::size_t index = 0; index < prototype.roots.size(); ++index) {
        const RawPropertyNode &root = prototype.roots[index];
        const RawPropertyVariant *class_variant = find_class_variant(root);
        if (class_variant == nullptr) {
            continue;
        }
        const std::string class_name = text_of(*class_variant);
        if (is_vehicle_class(class_name)) {
            prototype.kind = EntityPrototypeKind::Vehicle;
            prototype.matched_root = index;
            decode_vehicle(root, prototype.vehicle, consumed);
            break;
        }
        if (is_agent_class(class_name)) {
            prototype.kind = EntityPrototypeKind::Agent;
            prototype.matched_root = index;
            decode_agent(root, prototype.agent, consumed);
            break;
        }
    }

    for (const RawPropertyNode &root : prototype.roots) {
        collect_raw_variants(root, consumed, prototype.raw_variants);
    }
    return JCResult<EntityPrototype>::ok(std::move(prototype));
}

std::string jc_resolve_epe_reference(std::string_view reference) {
    if (reference.empty()) {
        return std::string();
    }
    std::string resolved(reference);
    if (ends_with_ci(resolved, ".ee")) {
        resolved.resize(resolved.size() - 3);
        resolved += ".epe";
    } else if (!ends_with_ci(resolved, ".epe")) {
        resolved += ".epe";
    }
    return resolved;
}

} // namespace just_godot
