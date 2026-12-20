#include "runtime/spawn_sink.hpp"

#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as world_command_consumer.cpp and spawn_realizer.cpp:
// length-prefixed complete strings, fixed field order, floats hashed by
// IEEE-754 bit pattern, no hash-container iteration order. The helpers are
// file-local by design — the seams do not share a hash utility.

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Canonical section name of the report hash (the first thing mixed).
constexpr const char *kReportSection = "jc_spawn_sink_report";

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u16(std::uint64_t &hash, std::uint16_t value) noexcept {
    for (int shift = 0; shift < 16; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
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
    mix_byte(hash, value ? 1 : 0);
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// Floats hash by IEEE-754 bit pattern (plan 9.3; same rule as the registry
// transform hash): no rounding, no epsilon, identical inputs identical bits.
void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(value));
}

template <std::size_t N>
void mix_f32_array(std::uint64_t &hash, const std::array<float, N> &values) noexcept {
    for (float value : values) {
        mix_f32(hash, value);
    }
}

void mix_f32_vector(std::uint64_t &hash, const std::vector<float> &values) noexcept {
    mix_u64(hash, values.size());
    for (float value : values) {
        mix_f32(hash, value);
    }
}

void mix_basis_vector(std::uint64_t &hash,
                      const std::vector<std::array<float, 3>> &values) noexcept {
    mix_u64(hash, values.size());
    for (const std::array<float, 3> &value : values) {
        mix_f32_array(hash, value);
    }
}

void mix_u16_vector(std::uint64_t &hash, const std::vector<std::uint16_t> &values) noexcept {
    mix_u64(hash, values.size());
    for (std::uint16_t value : values) {
        mix_u16(hash, value);
    }
}

// --- result sections ---------------------------------------------------------
// Fixed field order per struct; every decoded content field the spawn path
// produces is mixed. Excluded (see the JCSpawnSinkReport::state_hash
// contract): RbmMaterial raw preserved word vectors + tail bytes (byte-
// preserved input copies), skin influences/palette (opt-in skinned data) and
// RbmMaterialSource parse ranges (parse positions, not content).

void hash_error(std::uint64_t &hash, const JCError &error) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(error.code));
    mix_text(hash, error.source);
    mix_u64(hash, error.offset);
    mix_text(hash, error.reason);
}

void hash_effect(std::uint64_t &hash, const JCSpawnEffect &effect) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(effect.spawn_kind));
    mix_text(hash, effect.subject);
    mix_u64(hash, effect.source_object);
    mix_u64(hash, effect.tick);
    mix_u64(hash, effect.sequence);
}

void hash_material(std::uint64_t &hash, const RbmMaterial &material) noexcept {
    mix_text(hash, material.name);
    for (const std::string &texture : material.textures) {
        mix_text(hash, texture);
    }
    mix_f32_array(hash, material.constants);
    mix_f32(hash, material.opacity);
    mix_u32(hash, material.primitive);
    mix_u32(hash, static_cast<std::uint32_t>(material.layout.family));
    mix_u32(hash, material.layout.record_stride);
    mix_u32(hash, material.layout.attribute_stride);
    mix_u32(hash, material.layout.tail_bytes);
    mix_bool(hash, material.layout.has_normals);
    mix_bool(hash, material.layout.has_uvs);
    mix_bool(hash, material.layout.has_vertex_colors);
    mix_bool(hash, material.layout.has_basis);
    mix_bool(hash, material.layout.skinned);
    mix_u32(hash, material.vertex_count);
    mix_u32(hash, material.index_count);
    mix_f32_vector(hash, material.positions);
    mix_f32_vector(hash, material.normals);
    mix_f32_vector(hash, material.uvs);
    mix_f32_vector(hash, material.vertex_colors);
    mix_basis_vector(hash, material.basis0);
    mix_basis_vector(hash, material.basis1);
    mix_basis_vector(hash, material.basis2);
    mix_u16_vector(hash, material.indices);
}

void hash_model(std::uint64_t &hash, const RbmModel &model) noexcept {
    mix_bool(hash, model.skinned);
    mix_u32(hash, static_cast<std::uint32_t>(model.provenance));
    mix_u32(hash, model.header.format_version);
    mix_u32(hash, model.header.lod);
    mix_u32(hash, model.header.flags);
    mix_u32(hash, model.header.unknown_11);
    mix_f32_array(hash, model.header.bounds.min);
    mix_f32_array(hash, model.header.bounds.max);
    mix_u32(hash, model.header.material_count);
    mix_u64(hash, model.materials.size());
    for (const RbmMaterial &material : model.materials) {
        hash_material(hash, material);
    }
}

void hash_agent(std::uint64_t &hash, const AgentPrototype &agent) noexcept {
    mix_text(hash, agent.class_name);
    mix_text(hash, agent.display_name);
    mix_text(hash, agent.key_character_lod);
    mix_text(hash, agent.body_lod);
    mix_text(hash, agent.character_lod);
    mix_text(hash, agent.skeleton_skl);
    mix_text(hash, agent.animation_upper);
    mix_text(hash, agent.animation_full);
    mix_text(hash, agent.base_behaviour);
    mix_i32(hash, agent.max_health);
    mix_i32(hash, agent.shooting_skill);
    mix_i32(hash, agent.weapon_id);
    mix_i32(hash, agent.faction);
    mix_text(hash, agent.death_tokens);
}

void hash_vehicle(std::uint64_t &hash, const VehiclePrototype &vehicle) noexcept {
    mix_text(hash, vehicle.object_name);
    mix_text(hash, vehicle.class_name);
    mix_text(hash, vehicle.display_name);
    mix_text(hash, vehicle.modifier);
    mix_text(hash, vehicle.body_lod);
    mix_text(hash, vehicle.tire_lod);
    mix_text(hash, vehicle.tire_damaged_lod);
    mix_text(hash, vehicle.physics_pfx);
    mix_text(hash, vehicle.effect_pfx);
    mix_text(hash, vehicle.damage_model_dmf);
    mix_text(hash, vehicle.paint_bmp);
    mix_text(hash, vehicle.mounted_weapon);
    mix_text(hash, vehicle.mount_lod);
    mix_bool(hash, vehicle.has_mount_matrix);
    mix_f32_array(hash, vehicle.mount_matrix);
    mix_f32_array(hash, vehicle.mount_translation);
    mix_f32(hash, vehicle.mount_yaw);
    mix_bool(hash, vehicle.mount_authored);
    mix_bool(hash, vehicle.has_mg_gate);
    mix_bool(hash, vehicle.has_mg);
    mix_bool(hash, vehicle.has_driver_seat);
    mix_f32_array(hash, vehicle.driver_seat_matrix);
    mix_f32_array(hash, vehicle.driver_seat_translation);
    mix_f32(hash, vehicle.driver_seat_yaw);
    mix_bool(hash, vehicle.has_gun_limits);
    mix_f32(hash, vehicle.gun_min_pitch);
    mix_f32(hash, vehicle.gun_max_pitch);
    mix_f32(hash, vehicle.gun_min_yaw);
    mix_f32(hash, vehicle.gun_max_yaw);
    mix_bool(hash, vehicle.has_drivers_seat_symetric);
    mix_i32(hash, vehicle.drivers_seat_symetric);
    mix_bool(hash, vehicle.has_sp);
    mix_bool(hash, vehicle.has_back_seats);
    mix_bool(hash, vehicle.has_sp_offset);
    mix_f32_array(hash, vehicle.sp_offset);
    mix_bool(hash, vehicle.has_back_seat);
    mix_f32_array(hash, vehicle.back_seat);
    mix_bool(hash, vehicle.has_named_gun_rates);
    mix_f32(hash, vehicle.gun_pitch_speed);
    mix_f32(hash, vehicle.gun_yaw_speed);
}

void hash_result(std::uint64_t &hash, const JCSpawnResult &result) noexcept {
    // Registry identity: handle then the stored record.
    mix_u32(hash, static_cast<std::uint32_t>(result.handle.kind));
    mix_u64(hash, result.handle.spawn_index);
    mix_u64(hash, result.handle.generation);
    mix_u64(hash, result.record.spawn_index);
    mix_u32(hash, static_cast<std::uint32_t>(result.record.kind));
    mix_u64(hash, result.record.generation);
    mix_u32(hash, static_cast<std::uint32_t>(result.record.status));
    mix_text(hash, result.record.prototype_reference);
    mix_u64(hash, result.record.source_object);
    mix_u64(hash, result.record.spawned_tick);
    mix_u64(hash, result.record.tombstoned_tick);
    mix_bool(hash, result.record.transform.authored);
    mix_f32_array(hash, result.record.transform.values);
    // Spawn placement (docs/decoding-reference.md section 2.8).
    mix_u32(hash, static_cast<std::uint32_t>(result.kind));
    mix_u64(hash, result.spawn_index);
    mix_f32(hash, result.position.x);
    mix_f32(hash, result.position.y);
    mix_f32(hash, result.position.z);
    mix_f32(hash, result.yaw);
    mix_f32_array(hash, result.transform_values);
    mix_bool(hash, result.transform_authored);
    // Mesh: references then decoded content.
    mix_text(hash, result.mesh.lod_reference);
    mix_text(hash, result.mesh.rbm_reference);
    hash_model(hash, result.mesh.model);
    // Prototype summaries (exactly one is set, matching the kind).
    mix_bool(hash, result.agent.has_value());
    if (result.agent.has_value()) {
        hash_agent(hash, *result.agent);
    }
    mix_bool(hash, result.vehicle.has_value());
    if (result.vehicle.has_value()) {
        hash_vehicle(hash, *result.vehicle);
    }
    // W7.1 vehicle child visuals (tire mesh) and the decoded seat/mount table
    // (its own canonical hash folded as one u64 field). Tail of the result
    // section: appended after the prototype summaries.
    mix_bool(hash, result.tires.has_value());
    if (result.tires.has_value()) {
        mix_text(hash, result.tires->lod_reference);
        mix_text(hash, result.tires->rbm_reference);
        hash_model(hash, result.tires->model);
    }
    mix_u32(hash, static_cast<std::uint32_t>(result.tire_skip));
    mix_bool(hash, result.tire_error.has_value());
    if (result.tire_error.has_value()) {
        hash_error(hash, *result.tire_error);
    }
    mix_u64(hash, result.seats.state_hash());
    // Spawn-cue provenance.
    mix_text(hash, result.epe_name);
    mix_text(hash, result.template_reference);
    mix_u64(hash, result.source_object);
    mix_u64(hash, result.tick);
    mix_u32(hash, static_cast<std::uint32_t>(result.provenance));
}

} // namespace

const char *jc_spawn_sink_status_name(JCSpawnSinkStatus status) noexcept {
    switch (status) {
    case JCSpawnSinkStatus::spawned:
        return "spawned";
    case JCSpawnSinkStatus::skipped:
        return "skipped";
    case JCSpawnSinkStatus::error:
        return "error";
    }
    return "unknown";
}

std::uint64_t JCSpawnSinkReport::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kReportSection);
    mix_u64(hash, spawned);
    mix_u64(hash, skipped);
    mix_u64(hash, errored);
    mix_u64(hash, entries.size());
    for (const JCSpawnSinkEntry &entry : entries) {
        mix_u32(hash, static_cast<std::uint32_t>(entry.status));
        hash_effect(hash, entry.effect);
        mix_u32(hash, static_cast<std::uint32_t>(entry.skip_reason));
        mix_bool(hash, entry.error.has_value());
        if (entry.error.has_value()) {
            hash_error(hash, *entry.error);
        }
        mix_bool(hash, entry.result.has_value());
        if (entry.result.has_value()) {
            hash_result(hash, *entry.result);
        }
    }
    return hash;
}

JCSpawnSink::JCSpawnSink(JCSpawnRealizer &realizer) noexcept : realizer_(realizer) {}

JCWorldCommandSinks JCSpawnSink::sinks() {
    JCWorldCommandSinks sinks;
    // Only on_spawn is wired; every other sink stays unregistered so the
    // consumer keeps recording those effects in its typed lists for the
    // later realization steps (docs/next-steps.md steps 2/5/6/10/11).
    sinks.on_spawn = [this](const JCSpawnEffect &effect) {
        on_spawn(effect);
    };
    return sinks;
}

std::optional<std::size_t> JCSpawnSink::find_point(const JCSpawnEffect &effect) const {
    // Mirrors the documented realize_spawn point-location rule
    // (spawn_realizer.hpp); see the private declaration for the contract.
    const std::vector<JCSpawnPointState> &points = realizer_.points();
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (points[i].point.object_index == effect.source_object) {
            return i;
        }
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (!points[i].point.template_reference.empty() &&
            points[i].point.template_reference == effect.subject) {
            return i;
        }
    }
    return std::nullopt;
}

void JCSpawnSink::on_spawn(const JCSpawnEffect &effect) {
    JCSpawnSinkEntry entry;
    entry.effect = effect;
    const JCResult<JCSpawnResult> realized = realizer_.realize_spawn(effect);
    if (realized.has_value()) {
        entry.status = JCSpawnSinkStatus::spawned;
        entry.result = std::move(realized.value());
        ++report_.spawned;
    } else {
        // The error is always structured (realize_spawn is total on the
        // resolution path): copy it onto the entry, then label the outcome
        // from the realizer's per-point skip state.
        entry.error = realized.error();
        const std::optional<std::size_t> point = find_point(effect);
        if (point.has_value() &&
            realizer_.points()[*point].skip_reason != JCSpawnSkipReason::none) {
            entry.status = JCSpawnSinkStatus::skipped;
            entry.skip_reason = realizer_.points()[*point].skip_reason;
            ++report_.skipped;
        } else {
            // No matching spawn point, or a registry failure on a clean
            // point (exceptional): an error, never a silent skip.
            entry.status = JCSpawnSinkStatus::error;
            ++report_.errored;
        }
    }
    report_.entries.push_back(std::move(entry));
}

} // namespace just_godot
