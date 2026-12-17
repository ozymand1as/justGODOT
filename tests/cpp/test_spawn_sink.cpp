// Spawn sink tests (docs/next-steps.md step 2, WORLD COMMAND CONSUMER -> REAL
// SIDE EFFECTS, the SPAWN sink): the pure-C++ wiring seam from the consumer's
// on_spawn sink to the spawn realizer. Synthetic in-memory MissionDefinitions
// and synthetic `.epe`/`.lod`/`.rbm` byte fixtures via JCInMemoryAssetResolver
// only — CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 1.3, 2.1, 2.3, 2.6 and 2.8 (the same
// synthetic layouts as test_spawn_realizer.cpp; test files stay self-contained
// by convention, so the fixture builders are duplicated here).
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see spawn_sink.hpp), not original-engine parity.
#include "mission/mission_reader.hpp"
#include "mission/world_command_consumer.hpp"
#include "runtime/entity_registry.hpp"
#include "runtime/spawn_realizer.hpp"
#include "runtime/spawn_sink.hpp"
#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
using namespace just_godot;
using Catch::Approx;
namespace {
using Bytes = std::vector<std::uint8_t>;
// --- little-endian writers (synthetic fixtures only) ---------------------------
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
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}
void append_text(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}
// --- Raw Property writers for the `.epe` fixtures (docs sections 1.3/2.6) ------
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
Bytes var_mat4x3(const std::array<float, 12> &values) {
    Bytes out{8};
    for (float value : values) {
        append_f32(out, value);
    }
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
// Hashed-export prototype file shape: object root (type-4 section -> hashed
// child -> type-5 section of fields), then the "inst" tag root.
Bytes hashed_prototype_file(std::vector<HashedVariant> fields,
                            std::uint32_t child_id = 0xcec968b8u) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{child_id, std::move(child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}
// --- prototype fixtures (docs section 2.6 field ids) ----------------------------
// Agent prototype: class CAgentType, body `.lod` only (no key-character
// `.lod`, so character_lod must fall back to body_lod), skeleton, animation
// sets, health/weapon/faction and the death-token string.
Bytes make_agent_epe() {
    return hashed_prototype_file({
        {0xef911d14u, var_str("CAgentType")},
        {0xdfe26313u, var_str("AGENT_BODY.LOD")}, // body lod (paperdoll)
        {0xdbb70e08u, var_str("HERO.SKL")},       // skeleton
        {0x4ee10b6du, var_str("HERO_UPPER")},     // upper animation set
        {0x97fbdb91u, var_str("HERO_FULL")},      // full animation set
        {0x721305f0u, var_i32(100)},              // max health
        {0xca3d2419u, var_i32(5)},                // weapon id
        {0xe2704360u, var_i32(2)},                // faction
        {0xa0cc3516u, var_str("hero_killed obj_done")},
    });
}
// Vehicle prototype: class CCar*, body `.lod`, translated (authored) mount
// matrix, mounted weapon, mg gate and a translated driver seat.
Bytes make_vehicle_epe() {
    const std::array<float, 12> translated = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0.3f, 2.3f, 1.05f};
    return hashed_prototype_file({
        {0xef911d14u, var_str("CCarJeep")},
        {0xdfe26313u, var_str("JEEP_BODY.LOD")}, // body lod
        {0x274e57fbu, var_str("M60")},           // mounted weapon
        {0x316ec15eu, var_mat4x3(translated)},   // mount matrix
        {0x2f61d80eu, var_i32(1)},               // has_mg gate
        {0x5796b6e7u, var_mat4x3(translated)},   // driver seat
    });
}
// --- `.lod` and `.rbm` fixtures (docs sections 2.3/2.1) --------------------------
Bytes lod_text(std::string_view content) {
    Bytes out;
    append_text(out, content);
    return out;
}
// Minimal valid RBMDL: 49-byte header + one "Diffuse" material (quad,
// interleaved 24-byte records, encoded-up normal, texture "a.dds").
Bytes make_rbm_diffuse() {
    static constexpr std::array<std::array<float, 3>, 4> kQuad = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes out;
    append_u32(out, 5); // format version
    append_text(out, "RBMDL");
    append_u32(out, 1); // lod
    append_u32(out, 3); // flags
    append_u32(out, 1); // unknown_11
    for (float value : {-1.0f, -1.0f, -1.0f}) {
        append_f32(out, value);
    }
    for (float value : {1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1);                             // material count
    append_u32(out, static_cast<std::uint32_t>(7)); // "Diffuse" name length
    append_text(out, "Diffuse");
    append_u32(out, static_cast<std::uint32_t>(5)); // texture slot 0: "a.dds"
    append_text(out, "a.dds");
    for (int slot = 1; slot < 4; ++slot) {
        append_u32(out, 0); // empty texture slots
    }
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f); // opacity
    append_u32(out, 3);    // primitive: triangle list
    append_u32(out, 4);    // vertex count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        append_f32(out, kQuad[i][0]);
        append_f32(out, kQuad[i][1]);
        append_f32(out, kQuad[i][2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        append_f32(out, 0.25f + static_cast<float>(i) * 0.25f);
        append_f32(out, 0.5f);
    }
    append_u32(out, 0xdeadbeefu); // family tail word
    append_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (std::uint16_t index : kIndices) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu); // sentinel
    return out;
}
// The valid fixture with a wrong format version: parses nowhere, but is a
// complete-looking payload (rbm_parse_error evidence).
Bytes make_rbm_bad_version() {
    Bytes out = make_rbm_diffuse();
    out[0] = 4;
    out[1] = 0;
    out[2] = 0;
    out[3] = 0;
    return out;
}
// --- MissionDefinition fixtures (docs section 2.8) --------------------------------
// The authored spawn transform: forward row (1,0,0) -> yaw = atan2(1, 0);
// position = values 9..11.
MissionTransform make_spawn_transform() {
    MissionTransform transform;
    transform.values = {1, 0, 0, 0, 1, 0, 0, 0, 1, 10.5f, 2.0f, -4.25f};
    transform.position = {10.5f, 2.0f, -4.25f};
    transform.forward = {1.0f, 0.0f, 0.0f};
    transform.yaw = std::atan2(1.0f, 0.0f);
    return transform;
}
MissionObject make_spawn_object(std::size_t root_index, std::string_view class_name,
                                std::optional<std::string> template_reference,
                                std::vector<std::string> trigger_tokens, bool with_transform) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    MissionSpawnFields fields;
    fields.template_reference = std::move(template_reference);
    fields.spawn_trigger_tokens = std::move(trigger_tokens);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    object.spawn = std::move(fields);
    if (with_transform) {
        object.transform = make_spawn_transform();
    }
    return object;
}
MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic";
    return definition;
}
// Resolver holding the full synthetic chain: hero agent + jeep vehicle.
JCInMemoryAssetResolver make_resolver() {
    JCInMemoryAssetResolver resolver;
    resolver.add("hero.epe", make_agent_epe());
    resolver.add("jeep.epe", make_vehicle_epe());
    resolver.add("agent_body.lod", lod_text("HERO_BODY.RBM\n"));
    resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
    resolver.add("hero_body.rbm", make_rbm_diffuse());
    resolver.add("jeep_body.rbm", make_rbm_diffuse());
    return resolver;
}
// --- synthetic command builder (same shape as test_world_command_consumer.cpp) ---
WorldCommand make_command(WorldCommandKind kind, std::uint64_t tick, std::uint64_t sequence,
                          std::string subject = {}, std::uint64_t source_object = 0) {
    WorldCommand command;
    command.kind = kind;
    command.tick = tick;
    command.sequence = sequence;
    command.subject = std::move(subject);
    command.source_object = source_object;
    return command;
}
// --- deep-comparison helpers (determinism gate) ----------------------------------
void require_same_result(const JCSpawnResult &lhs, const JCSpawnResult &rhs) {
    REQUIRE(lhs.handle == rhs.handle);
    REQUIRE(lhs.kind == rhs.kind);
    REQUIRE(lhs.spawn_index == rhs.spawn_index);
    REQUIRE(lhs.position.x == Approx(rhs.position.x));
    REQUIRE(lhs.position.y == Approx(rhs.position.y));
    REQUIRE(lhs.position.z == Approx(rhs.position.z));
    REQUIRE(lhs.yaw == Approx(rhs.yaw));
    REQUIRE(lhs.transform_values == rhs.transform_values);
    REQUIRE(lhs.transform_authored == rhs.transform_authored);
    REQUIRE(lhs.epe_name == rhs.epe_name);
    REQUIRE(lhs.template_reference == rhs.template_reference);
    REQUIRE(lhs.source_object == rhs.source_object);
    REQUIRE(lhs.tick == rhs.tick);
    REQUIRE(lhs.provenance == rhs.provenance);
    REQUIRE(lhs.record.spawn_index == rhs.record.spawn_index);
    REQUIRE(lhs.record.kind == rhs.record.kind);
    REQUIRE(lhs.record.generation == rhs.record.generation);
    REQUIRE(lhs.record.prototype_reference == rhs.record.prototype_reference);
    REQUIRE(lhs.record.source_object == rhs.record.source_object);
    REQUIRE(lhs.record.spawned_tick == rhs.record.spawned_tick);
    REQUIRE(lhs.mesh.lod_reference == rhs.mesh.lod_reference);
    REQUIRE(lhs.mesh.rbm_reference == rhs.mesh.rbm_reference);
    REQUIRE(lhs.mesh.model.skinned == rhs.mesh.model.skinned);
    REQUIRE(lhs.mesh.model.materials.size() == rhs.mesh.model.materials.size());
    for (std::size_t m = 0; m < lhs.mesh.model.materials.size(); ++m) {
        const RbmMaterial &a = lhs.mesh.model.materials[m];
        const RbmMaterial &b = rhs.mesh.model.materials[m];
        REQUIRE(a.name == b.name);
        REQUIRE(a.textures == b.textures);
        REQUIRE(a.vertex_count == b.vertex_count);
        REQUIRE(a.index_count == b.index_count);
        REQUIRE(a.positions == b.positions);
        REQUIRE(a.indices == b.indices);
    }
    REQUIRE(lhs.agent.has_value() == rhs.agent.has_value());
    REQUIRE(lhs.vehicle.has_value() == rhs.vehicle.has_value());
}
void require_same_entry(const JCSpawnSinkEntry &lhs, const JCSpawnSinkEntry &rhs) {
    REQUIRE(lhs.effect == rhs.effect);
    REQUIRE(lhs.status == rhs.status);
    REQUIRE(lhs.skip_reason == rhs.skip_reason);
    REQUIRE(lhs.error.has_value() == rhs.error.has_value());
    if (lhs.error.has_value() && rhs.error.has_value()) {
        REQUIRE(lhs.error->code == rhs.error->code);
        REQUIRE(lhs.error->source == rhs.error->source);
        REQUIRE(lhs.error->offset == rhs.error->offset);
        REQUIRE(lhs.error->reason == rhs.error->reason);
    }
    REQUIRE(lhs.result.has_value() == rhs.result.has_value());
    if (lhs.result.has_value() && rhs.result.has_value()) {
        require_same_result(*lhs.result, *rhs.result);
    }
}
} // namespace

TEST_CASE("consumer spawn effects realize through the sink into registered actors",
          "[spawn_sink]") {
    // A present agent point (root 3) and a present vehicle point (root 7),
    // both with authored transforms; the VM emits one spawn command each.
    MissionDefinition definition = make_definition({
        make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true),
        make_spawn_object(7, "CVehicleSpawnPoint", "JEEP.EE", {}, true),
    });
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);
    JCSpawnSink sink(realizer);
    JCWorldCommandConsumer consumer(sink.sinks());

    std::vector<WorldCommand> commands;
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 42, 1, "HERO.EE", 3));
    commands.push_back(make_command(WorldCommandKind::spawn_vehicle, 43, 2, "JEEP.EE", 7));
    consumer.consume_all(commands);

    // Every consumed command landed in exactly one list; the sink collected
    // one entry per spawn effect, in consumption order.
    const JCWorldCommandCounts counts = consumer.counts();
    REQUIRE(counts.consumed == 2);
    REQUIRE(counts.spawns == 2);
    REQUIRE(consumer.spawns().size() == 2);
    const JCSpawnSinkReport &report = sink.report();
    REQUIRE(report.entries.size() == 2);
    REQUIRE(report.spawned == 2);
    REQUIRE(report.skipped == 0);
    REQUIRE(report.errored == 0);
    REQUIRE(report.spawned + report.skipped + report.errored == report.entries.size());

    // Entry 0: the agent spawn — effect echo, registered actor, exact
    // spawn-point transform, kind and mesh references.
    const JCSpawnSinkEntry &agent_entry = report.entries[0];
    REQUIRE(agent_entry.status == JCSpawnSinkStatus::spawned);
    REQUIRE(agent_entry.effect == consumer.spawns()[0]);
    REQUIRE(agent_entry.effect.spawn_kind == JCSpawnKind::agent);
    REQUIRE(agent_entry.effect.subject == "HERO.EE");
    REQUIRE(agent_entry.effect.source_object == 3);
    REQUIRE(agent_entry.effect.tick == 42);
    REQUIRE(agent_entry.effect.sequence == 1);
    REQUIRE_FALSE(agent_entry.error.has_value());
    REQUIRE(agent_entry.skip_reason == JCSpawnSkipReason::none);
    REQUIRE(agent_entry.result.has_value());
    const JCSpawnResult &agent = *agent_entry.result;
    REQUIRE(agent.kind == ActorKind::agent);
    REQUIRE(agent.spawn_index == 3);
    REQUIRE(agent.handle.kind == ActorKind::agent);
    REQUIRE(agent.handle.spawn_index == 3);
    REQUIRE(agent.handle.generation == 0);
    // Exact spawn-point transform (section 2.8): position = values 9..11,
    // yaw = atan2(forward.x, forward.z).
    REQUIRE(agent.position.x == Approx(10.5f));
    REQUIRE(agent.position.y == Approx(2.0f));
    REQUIRE(agent.position.z == Approx(-4.25f));
    REQUIRE(agent.yaw == Approx(std::atan2(1.0f, 0.0f)));
    REQUIRE(agent.transform_authored);
    REQUIRE(agent.transform_values == make_spawn_transform().values);
    // `.ee` -> `.epe` resolution + the body `.lod` -> `.rbm` mesh chain.
    REQUIRE(agent.epe_name == "HERO.epe");
    REQUIRE(agent.template_reference == "HERO.EE");
    REQUIRE(agent.mesh.lod_reference == "AGENT_BODY.LOD");
    REQUIRE(agent.mesh.rbm_reference == "HERO_BODY.RBM");
    REQUIRE(agent.mesh.model.materials.size() == 1);
    REQUIRE(agent.mesh.model.materials[0].name == "Diffuse");
    REQUIRE(agent.mesh.model.materials[0].textures[0] == "a.dds");
    REQUIRE(agent.mesh.model.materials[0].vertex_count == 4);
    REQUIRE(agent.agent.has_value());
    REQUIRE_FALSE(agent.vehicle.has_value());
    REQUIRE(agent.provenance == JCProvenance::decoded);
    REQUIRE(agent.tick == 42);
    REQUIRE(agent.source_object == 3);
    // The actor is registered: one live record, generation 0.
    REQUIRE(registry.size() == 2);
    const ActorResolve agent_resolve = registry.resolve(agent.handle);
    REQUIRE(agent_resolve.status == ActorLookupStatus::ok);
    REQUIRE(agent_resolve.record.has_value());
    REQUIRE(agent_resolve.record->prototype_reference == "HERO.EE");
    REQUIRE(agent_resolve.record->spawned_tick == 42);
    REQUIRE(agent_resolve.record->source_object == 3);

    // Entry 1: the vehicle spawn — order preserved, vehicle prototype refs.
    const JCSpawnSinkEntry &vehicle_entry = report.entries[1];
    REQUIRE(vehicle_entry.status == JCSpawnSinkStatus::spawned);
    REQUIRE(vehicle_entry.effect == consumer.spawns()[1]);
    REQUIRE(vehicle_entry.result.has_value());
    const JCSpawnResult &vehicle = *vehicle_entry.result;
    REQUIRE(vehicle.kind == ActorKind::vehicle);
    REQUIRE(vehicle.spawn_index == 7);
    REQUIRE(vehicle.handle.kind == ActorKind::vehicle);
    REQUIRE(vehicle.handle.generation == 0);
    REQUIRE(vehicle.mesh.lod_reference == "JEEP_BODY.LOD");
    REQUIRE(vehicle.mesh.rbm_reference == "JEEP_BODY.RBM");
    REQUIRE(vehicle.vehicle.has_value());
    REQUIRE_FALSE(vehicle.agent.has_value());
    REQUIRE(vehicle.vehicle->body_lod == "JEEP_BODY.LOD");
    REQUIRE(vehicle.vehicle->mounted_weapon == "M60");
    REQUIRE(registry.resolve(vehicle.handle).status == ActorLookupStatus::ok);
}

TEST_CASE("deferred spawns are not spawned at level load and fire on their trigger",
          "[spawn_sink]") {
    // Root 3 present; roots 5 and 9 deferred behind trigger tokens.
    MissionDefinition definition = make_definition({
        make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true),
        make_spawn_object(5, "CAgentSpawnPoint", "HERO.EE", {"spawns_ready"}, true),
        make_spawn_object(9, "CAgentSpawnPoint", "HERO.EE", {"never_fires"}, true),
    });
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    // Level load: only the present point spawns (section 2.8); the deferred
    // points are recorded, not spawned.
    const JCResult<JCSpawnReport> load = realizer.spawn_level_load(42);
    REQUIRE(load.has_value());
    REQUIRE(load.value().spawned == 1);
    REQUIRE(load.value().outcomes.size() == 1);
    REQUIRE(load.value().outcomes[0].spawn_index == 3);
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.lookup(5) == std::nullopt);
    REQUIRE(registry.lookup(9) == std::nullopt);
    REQUIRE(realizer.deferred_points().size() == 2);

    // The trigger token fires only its own point.
    MissionToken trigger;
    trigger.text = "spawns_ready";
    trigger.tick = 77;
    const JCResult<JCSpawnReport> fired = realizer.fire_trigger(trigger);
    REQUIRE(fired.has_value());
    REQUIRE(fired.value().spawned == 1);
    REQUIRE(fired.value().outcomes[0].spawn_index == 5);
    REQUIRE(registry.size() == 2);
    REQUIRE(realizer.deferred_points().size() == 1);

    // The sink path: a VM-driven spawn command spawns its point now,
    // regardless of the deferred state — the VM only emits when the spawn
    // should fire (the realize_spawn contract).
    JCSpawnSink sink(realizer);
    JCWorldCommandConsumer consumer(sink.sinks());
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 90, 1, "HERO.EE", 9));
    const JCSpawnSinkReport &report = sink.report();
    REQUIRE(report.entries.size() == 1);
    REQUIRE(report.spawned == 1);
    REQUIRE(report.entries[0].status == JCSpawnSinkStatus::spawned);
    REQUIRE(report.entries[0].result.has_value());
    REQUIRE(report.entries[0].result->spawn_index == 9);
    REQUIRE(report.entries[0].result->tick == 90);
    REQUIRE(registry.size() == 3);
    REQUIRE(registry.lookup(9).has_value());
    REQUIRE(realizer.deferred_points().empty());
}

TEST_CASE("unresolvable spawns are labelled skips, never crash, and the registry stays consistent",
          "[spawn_sink]") {
    EntityRegistry registry;
    JCInMemoryAssetResolver resolver = make_resolver();
    // Dedicated prototypes for the failure modes (docs section 2.6 ids).
    resolver.add("lodabsent.epe", hashed_prototype_file({
                                      {0xef911d14u, var_str("CAgentType")},
                                      {0xdfe26313u, var_str("NO_SUCH_LOD.LOD")}, // not in resolver
                                  }));
    resolver.add("lodbroken.epe", hashed_prototype_file({
                                      {0xef911d14u, var_str("CAgentType")},
                                      {0xdfe26313u, var_str("EMPTY_LOD.LOD")},
                                  }));
    resolver.add("empty_lod.lod", lod_text("MISSING.RBM\n")); // level absent
    resolver.add("rbmbad.epe", hashed_prototype_file({
                                   {0xef911d14u, var_str("CAgentType")},
                                   {0xdfe26313u, var_str("BAD_BODY.LOD")},
                               }));
    resolver.add("bad_body.lod", lod_text("CORRUPT.RBM\n"));
    resolver.add("corrupt.rbm", make_rbm_bad_version());

    // One point per failure mode, all in one definition (distinct roots).
    MissionDefinition definition = make_definition({
        make_spawn_object(1, "CAgentSpawnPoint", "GHOST.EE", {}, true),     // no `.epe`
        make_spawn_object(2, "CAgentSpawnPoint", "LODABSENT.EE", {}, true), // body lod absent
        make_spawn_object(3, "CAgentSpawnPoint", "LODBROKEN.EE", {}, true), // rbm absent
        make_spawn_object(4, "CAgentSpawnPoint", "RBMBAD.EE", {}, true),    // rbm unparseable
        make_spawn_object(5, "CObjectSpawnPoint", "HERO.EE", {}, true),     // objects not decoded
        make_spawn_object(6, "CAgentSpawnPoint", std::nullopt, {}, true),   // no template
    });
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);
    JCSpawnSink sink(realizer);
    JCWorldCommandConsumer consumer(sink.sinks());

    std::vector<WorldCommand> commands;
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 9, 1, "GHOST.EE", 1));
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 9, 2, "LODABSENT.EE", 2));
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 9, 3, "LODBROKEN.EE", 3));
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 9, 4, "RBMBAD.EE", 4));
    commands.push_back(make_command(WorldCommandKind::spawn_object, 9, 5, "HERO.EE", 5));
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 9, 6, "", 6));
    consumer.consume_all(commands);

    const JCSpawnSinkReport &report = sink.report();
    REQUIRE(report.entries.size() == 6);
    REQUIRE(report.spawned == 0);
    REQUIRE(report.skipped == 6);
    REQUIRE(report.errored == 0);
    // Every skip carries its stable label + a structured error, and NO actor
    // was registered: never a crash, never a fabricated mesh, never a
    // phantom slot.
    const JCSpawnSkipReason expected[] = {
        JCSpawnSkipReason::template_not_found,
        JCSpawnSkipReason::body_lod_not_found,
        JCSpawnSkipReason::rbm_not_found,
        JCSpawnSkipReason::rbm_parse_error,
        JCSpawnSkipReason::object_spawn_not_decoded,
        JCSpawnSkipReason::missing_template_reference,
    };
    for (std::size_t i = 0; i < report.entries.size(); ++i) {
        const JCSpawnSinkEntry &entry = report.entries[i];
        REQUIRE(entry.status == JCSpawnSinkStatus::skipped);
        REQUIRE(entry.skip_reason == expected[i]);
        REQUIRE_FALSE(entry.result.has_value());
        REQUIRE(entry.error.has_value());
        REQUIRE_FALSE(entry.error->reason.empty());
    }
    REQUIRE(registry.empty());
    for (std::size_t root = 1; root <= 6; ++root) {
        REQUIRE(registry.lookup(root) == std::nullopt);
    }

    // An effect naming neither a spawn root nor a known template is an error
    // entry (invalid_argument), never a silent skip and never a crash.
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 10, 7, "NOPE.EE", 99));
    REQUIRE(report.entries.size() == 7);
    REQUIRE(report.errored == 1);
    const JCSpawnSinkEntry &unknown = report.entries[6];
    REQUIRE(unknown.status == JCSpawnSinkStatus::error);
    REQUIRE(unknown.skip_reason == JCSpawnSkipReason::none);
    REQUIRE_FALSE(unknown.result.has_value());
    REQUIRE(unknown.error.has_value());
    REQUIRE(unknown.error->code == JCErrorCode::invalid_argument);
    REQUIRE(registry.empty());
}

TEST_CASE("non-spawn effects stay in the consumer lists and the sink registers no other sink",
          "[spawn_sink]") {
    MissionDefinition definition =
        make_definition({make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);
    JCSpawnSink sink(realizer);
    const JCWorldCommandSinks wired = sink.sinks();

    // Only on_spawn is wired; every other sink stays unregistered, so those
    // effects are never realized here (docs/next-steps.md steps 2/5/6/10/11).
    REQUIRE(static_cast<bool>(wired.on_spawn));
    REQUIRE_FALSE(static_cast<bool>(wired.on_audio));
    REQUIRE_FALSE(static_cast<bool>(wired.on_music));
    REQUIRE_FALSE(static_cast<bool>(wired.on_hud));
    REQUIRE_FALSE(static_cast<bool>(wired.on_teleport));
    REQUIRE_FALSE(static_cast<bool>(wired.on_checkpoint));
    REQUIRE_FALSE(static_cast<bool>(wired.on_movie));
    REQUIRE_FALSE(static_cast<bool>(wired.on_invulnerability));
    REQUIRE_FALSE(static_cast<bool>(wired.on_enable_actor));

    JCWorldCommandConsumer consumer(wired);
    std::vector<WorldCommand> commands;
    commands.push_back(make_command(WorldCommandKind::play_audio, 1, 1, "HERO_TALK"));
    commands.push_back(make_command(WorldCommandKind::start_music, 2, 2, "THEME"));
    commands.push_back(make_command(WorldCommandKind::stop_music, 3, 3, "THEME"));
    commands.push_back(make_command(WorldCommandKind::show_hud, 4, 4, "msg_hud"));
    commands.push_back(make_command(WorldCommandKind::teleport, 5, 5, "teleport_subj"));
    commands.push_back(make_command(WorldCommandKind::capture_checkpoint, 6, 6));
    commands.push_back(make_command(WorldCommandKind::queue_movie, 7, 7, "intro_bik"));
    commands.push_back(make_command(WorldCommandKind::set_invulnerability, 8, 8));
    commands.push_back(make_command(WorldCommandKind::set_blindness, 9, 9));
    commands.push_back(make_command(WorldCommandKind::enable_actor, 10, 10, "actor_x"));
    commands.push_back(make_command(static_cast<WorldCommandKind>(200), 11, 11, "x", 1));
    commands.push_back(make_command(WorldCommandKind::spawn_agent, 12, 12, "HERO.EE", 3));
    consumer.consume_all(commands);

    // Every non-spawn effect is retained in the consumer's typed lists —
    // the sink neither drops nor realizes them (later steps own them).
    const JCWorldCommandCounts counts = consumer.counts();
    REQUIRE(counts.consumed == 12);
    REQUIRE(counts.audio == 1);
    REQUIRE(counts.music == 2);
    REQUIRE(counts.hud == 1);
    REQUIRE(counts.teleport == 1);
    REQUIRE(counts.checkpoint == 1);
    REQUIRE(counts.movie == 1);
    REQUIRE(counts.status_effects == 2);
    REQUIRE(counts.enable_actor == 1);
    REQUIRE(counts.unhandled == 1);
    REQUIRE(counts.spawns == 1);
    REQUIRE(consumer.audio()[0].subject == "HERO_TALK");
    REQUIRE(consumer.audio()[0].sequence == 1);
    REQUIRE(consumer.music()[0].action == JCMusicAction::start);
    REQUIRE(consumer.music()[1].action == JCMusicAction::stop);
    REQUIRE(consumer.hud()[0].subject == "msg_hud");
    REQUIRE(consumer.teleport()[0].subject == "teleport_subj");
    REQUIRE(consumer.checkpoints()[0].tick == 6);
    REQUIRE(consumer.movies()[0].subject == "intro_bik");
    REQUIRE(consumer.status_effects()[0].effect == JCStatusEffectKind::invulnerability);
    REQUIRE(consumer.status_effects()[0].enabled);
    REQUIRE(consumer.status_effects()[1].effect == JCStatusEffectKind::blindness);
    REQUIRE(consumer.enable_actor()[0].subject == "actor_x");
    REQUIRE(consumer.unhandled().size() == 1);
    REQUIRE(consumer.unhandled()[0].kind == static_cast<WorldCommandKind>(200));

    // The sink collected exactly the one spawn effect and realized it.
    const JCSpawnSinkReport &report = sink.report();
    REQUIRE(report.entries.size() == 1);
    REQUIRE(report.spawned == 1);
    REQUIRE(report.entries[0].effect.subject == "HERO.EE");
    REQUIRE(registry.size() == 1);

    // Sink registration does not affect the consumer's state hash: a plain
    // consumer over the same commands hashes identically (consumer contract).
    JCWorldCommandConsumer plain;
    plain.consume_all(commands);
    REQUIRE(plain.counts() == counts);
    REQUIRE(plain.state_hash() == consumer.state_hash());
}

TEST_CASE("re-spawning the same point through the sink bumps the generation without duplication",
          "[spawn_sink]") {
    MissionDefinition definition =
        make_definition({make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);
    JCSpawnSink sink(realizer);
    JCWorldCommandConsumer consumer(sink.sinks());
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 1, 1, "HERO.EE", 3));
    consumer.consume(make_command(WorldCommandKind::spawn_agent, 2, 2, "HERO.EE", 3));

    const JCSpawnSinkReport &report = sink.report();
    REQUIRE(report.entries.size() == 2);
    REQUIRE(report.spawned == 2);
    REQUIRE(report.entries[0].result.has_value());
    REQUIRE(report.entries[1].result.has_value());
    REQUIRE(report.entries[0].result->handle.generation == 0);
    REQUIRE(report.entries[1].result->handle.generation == 1);
    // One record per slot, never a duplicate (plan 6.4); the old handle is
    // stale and never targets the respawned entity.
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.resolve(report.entries[0].result->handle).status == ActorLookupStatus::stale);
    REQUIRE(registry.resolve(report.entries[1].result->handle).status == ActorLookupStatus::ok);
}

TEST_CASE("spawn realization through the consumer is deterministic", "[spawn_sink]") {
    struct Run {
        JCSpawnSinkReport report;
        std::uint64_t realizer_hash = 0;
        std::uint64_t registry_hash = 0;
        std::uint64_t consumer_hash = 0;
    };
    // Builds the full stack from scratch and consumes one mixed batch; the
    // report is deep-copied out so the stack can die with the lambda.
    auto build = [](std::uint64_t tick_offset) {
        Run run;
        MissionDefinition definition = make_definition({
            make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true),
            make_spawn_object(5, "CAgentSpawnPoint", "HERO.EE", {"spawns_ready"}, true),
            make_spawn_object(7, "CVehicleSpawnPoint", "JEEP.EE", {}, true),
            make_spawn_object(9, "CAgentSpawnPoint", "GHOST.EE", {}, true), // skip
        });
        EntityRegistry registry;
        const JCInMemoryAssetResolver resolver = make_resolver();
        JCSpawnRealizer realizer(std::move(definition), registry, resolver);
        JCSpawnSink sink(realizer);
        JCWorldCommandConsumer consumer(sink.sinks());
        std::vector<WorldCommand> commands;
        commands.push_back(
            make_command(WorldCommandKind::spawn_agent, 1 + tick_offset, 1, "HERO.EE", 3));
        commands.push_back(
            make_command(WorldCommandKind::spawn_vehicle, 2 + tick_offset, 2, "JEEP.EE", 7));
        commands.push_back(
            make_command(WorldCommandKind::spawn_agent, 3 + tick_offset, 3, "GHOST.EE", 9));
        commands.push_back(
            make_command(WorldCommandKind::spawn_agent, 4 + tick_offset, 4, "HERO.EE", 5));
        commands.push_back(
            make_command(WorldCommandKind::play_audio, 5 + tick_offset, 5, "HERO_TALK"));
        commands.push_back(make_command(WorldCommandKind::show_hud, 6 + tick_offset, 6, "msg"));
        commands.push_back(
            make_command(static_cast<WorldCommandKind>(200), 7 + tick_offset, 7, "x", 1));
        consumer.consume_all(commands);
        run.report = sink.report();
        run.realizer_hash = realizer.state_hash();
        run.registry_hash = registry.state_hash();
        run.consumer_hash = consumer.state_hash();
        return run;
    };
    const Run run_a = build(0);
    const Run run_b = build(0);
    const Run run_c = build(1000); // different input ticks: the hash must differ

    // The batch: three spawns (roots 3, 7 and the VM-driven deferred root 5)
    // + one labelled skip (root 9); the audio/hud/unknown commands stay in
    // the consumer's lists and never reach the report.
    REQUIRE(run_a.report.entries.size() == 4);
    REQUIRE(run_a.report.spawned == 3);
    REQUIRE(run_a.report.skipped == 1);
    REQUIRE(run_a.report.errored == 0);
    REQUIRE(run_b.report.entries.size() == run_a.report.entries.size());
    // Identical inputs -> identical reports and identical canonical hashes
    // (report, realizer, registry and consumer state).
    REQUIRE(run_a.report.state_hash() == run_b.report.state_hash());
    REQUIRE(run_a.realizer_hash == run_b.realizer_hash);
    REQUIRE(run_a.registry_hash == run_b.registry_hash);
    REQUIRE(run_a.consumer_hash == run_b.consumer_hash);
    // Different input ticks -> a different report hash (the hash is not
    // constant over the state).
    REQUIRE(run_c.report.state_hash() != run_a.report.state_hash());
    // Entry-by-entry deep field equality.
    for (std::size_t i = 0; i < run_a.report.entries.size(); ++i) {
        require_same_entry(run_a.report.entries[i], run_b.report.entries[i]);
    }
    // The skip entry keeps its label across runs.
    REQUIRE(run_a.report.entries[2].status == JCSpawnSinkStatus::skipped);
    REQUIRE(run_a.report.entries[2].skip_reason == JCSpawnSkipReason::template_not_found);
    REQUIRE(run_b.report.entries[2].skip_reason == JCSpawnSkipReason::template_not_found);
}
