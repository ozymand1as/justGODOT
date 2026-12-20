// Spawn realizer tests (docs/next-steps.md step 1, SPAWN REALIZATION): the
// orchestration seam from a spawn WorldCommand / effect to a resolved
// prototype + mesh + registered actor. Synthetic in-memory MissionDefinitions
// and synthetic `.epe`/`.lod`/`.rbm` byte fixtures via JCInMemoryAssetResolver
// only — CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 1.3, 2.1, 2.3, 2.6 and 2.8. The optional
// archive-backed resolver check is an opt-in TEST_CASE at the bottom that
// skips itself when JC_GAME_ROOT is unset; it reads the installation
// read-only and commits nothing.
#include "core/jc_error.hpp"
#include "mission/mission_reader.hpp"
#include "mission/world_command_consumer.hpp"
#include "runtime/entity_registry.hpp"
#include "runtime/spawn_realizer.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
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

// The shipped object roots are followed by a type-3 tag root spelling "inst".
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

// Minimal valid RBMDL: 49-byte header + one material (quad, interleaved
// 24-byte records, encoded-up normal, texture "a.dds"). The material name
// is parameterized so two fixtures can differ only in name (the level-
// selection byte-equality check needs distinguishable valid payloads).
Bytes make_rbm_diffuse(std::string_view material_name = "Diffuse") {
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
    append_u32(out, 1); // material count
    append_u32(out, static_cast<std::uint32_t>(material_name.size()));
    append_text(out, material_name);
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

JCSpawnEffect make_agent_effect(std::size_t source_object, std::string_view subject,
                                std::uint64_t tick) {
    JCSpawnEffect effect;
    effect.spawn_kind = JCSpawnKind::agent;
    effect.subject = std::string(subject);
    effect.source_object = static_cast<std::uint64_t>(source_object);
    effect.tick = tick;
    effect.sequence = 1;
    return effect;
}

} // namespace

TEST_CASE("present agent spawn resolves prototype + mesh and registers the actor",
          "[spawn_realizer]") {
    // A CAgentSpawnPoint with an `.ee` template, no trigger tokens and an
    // authored Matrix4x3: present at level load.
    MissionDefinition definition =
        make_definition({make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> report = realizer.spawn_level_load(42);
    REQUIRE(report.has_value());
    REQUIRE(report.value().spawned == 1);
    REQUIRE(report.value().skipped == 0);
    REQUIRE(report.value().outcomes.size() == 1);

    const JCSpawnOutcome &outcome = report.value().outcomes[0];
    REQUIRE(outcome.skip_reason == JCSpawnSkipReason::none);
    REQUIRE(outcome.result.has_value());
    const JCSpawnResult &result = *outcome.result;

    // Exact spawn-point transform (section 2.8): position = values 9..11,
    // yaw = atan2(forward.x, forward.z).
    REQUIRE(result.position.x == Approx(10.5f));
    REQUIRE(result.position.y == Approx(2.0f));
    REQUIRE(result.position.z == Approx(-4.25f));
    REQUIRE(result.yaw == Approx(std::atan2(1.0f, 0.0f)));
    REQUIRE(result.transform_authored);
    REQUIRE(result.transform_values == make_spawn_transform().values);

    // Correct kind + registry identity: one live record, generation 0.
    REQUIRE(result.kind == ActorKind::agent);
    REQUIRE(result.spawn_index == 3);
    REQUIRE(result.handle.kind == ActorKind::agent);
    REQUIRE(result.handle.spawn_index == 3);
    REQUIRE(result.handle.generation == 0);
    REQUIRE(registry.size() == 1);
    const ActorResolve resolved = registry.resolve(result.handle);
    REQUIRE(resolved.status == ActorLookupStatus::ok);
    REQUIRE(resolved.record.has_value());
    REQUIRE(resolved.record->prototype_reference == "HERO.EE");
    REQUIRE(resolved.record->spawned_tick == 42);
    REQUIRE(resolved.record->source_object == 3);

    // `.ee` -> `.epe` resolution (basename + extension swap; the resolver
    // key fold is case-insensitive): "HERO.EE" -> "HERO.epe".
    REQUIRE(result.epe_name == "HERO.epe");
    REQUIRE(result.template_reference == "HERO.EE");

    // Mesh chain: body `.lod` (agent character fallback = body lod) -> first
    // parseable level's `.rbm` -> parsed RBMDL with material + texture slots.
    REQUIRE(result.mesh.lod_reference == "AGENT_BODY.LOD");
    REQUIRE(result.mesh.rbm_reference == "HERO_BODY.RBM");
    REQUIRE(result.mesh.model.materials.size() == 1);
    REQUIRE(result.mesh.model.materials[0].name == "Diffuse");
    REQUIRE(result.mesh.model.materials[0].textures[0] == "a.dds");
    REQUIRE(result.mesh.model.materials[0].vertex_count == 4);

    // The .rbm-bytes seam: the realized mesh carries the exact resolved
    // `.rbm` entry bytes (the resolver payload verbatim) for the Godot
    // wiring to feed JCActorBridge/JCMeshBridge.
    REQUIRE_FALSE(result.mesh.rbm_bytes.empty());
    REQUIRE(result.mesh.rbm_bytes == make_rbm_diffuse());

    // Agent prototype references (skeleton / animation sets / health /
    // weapon / faction / death tokens).
    REQUIRE(result.agent.has_value());
    REQUIRE(result.agent->character_lod == "AGENT_BODY.LOD");
    REQUIRE(result.agent->skeleton_skl == "HERO.SKL");
    REQUIRE(result.agent->animation_upper == "HERO_UPPER");
    REQUIRE(result.agent->animation_full == "HERO_FULL");
    REQUIRE(result.agent->max_health == 100);
    REQUIRE(result.agent->weapon_id == 5);
    REQUIRE(result.agent->faction == 2);
    REQUIRE(result.agent->death_tokens == "hero_killed obj_done");
    REQUIRE_FALSE(result.vehicle.has_value());

    REQUIRE(result.provenance == JCProvenance::decoded);
    REQUIRE(result.tick == 42);
    REQUIRE(realizer.deferred_points().empty());
}

TEST_CASE("deferred spawn is not spawned at level load and fires on its trigger",
          "[spawn_realizer]") {
    MissionDefinition definition = make_definition({
        make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true),
        make_spawn_object(5, "CAgentSpawnPoint", "HERO.EE", {"spawns_ready"}, true),
    });
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    // Level load: only the present point spawns; the deferred point is
    // recorded, not spawned (section 2.8).
    const JCResult<JCSpawnReport> load = realizer.spawn_level_load(42);
    REQUIRE(load.has_value());
    REQUIRE(load.value().spawned == 1);
    REQUIRE(load.value().outcomes.size() == 1);
    REQUIRE(load.value().outcomes[0].spawn_index == 3);
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.lookup(5) == std::nullopt);

    const std::vector<JCSpawnPointState> deferred = realizer.deferred_points();
    REQUIRE(deferred.size() == 1);
    REQUIRE(deferred[0].point.object_index == 5);
    REQUIRE(deferred[0].point.deferred);
    REQUIRE_FALSE(deferred[0].spawned);

    // A non-matching token fires nothing.
    MissionToken wrong;
    wrong.text = "other_event";
    wrong.tick = 50;
    const JCResult<JCSpawnReport> wrong_fire = realizer.fire_trigger(wrong);
    REQUIRE(wrong_fire.has_value());
    REQUIRE(wrong_fire.value().outcomes.empty());
    REQUIRE(registry.size() == 1);

    // The matching token spawns the deferred point at the token's tick.
    MissionToken trigger;
    trigger.text = "spawns_ready";
    trigger.tick = 77;
    const JCResult<JCSpawnReport> fired = realizer.fire_trigger(trigger);
    REQUIRE(fired.has_value());
    REQUIRE(fired.value().spawned == 1);
    REQUIRE(fired.value().outcomes.size() == 1);
    REQUIRE(fired.value().outcomes[0].spawn_index == 5);
    REQUIRE(fired.value().outcomes[0].result.has_value());
    REQUIRE(fired.value().outcomes[0].result->tick == 77);
    REQUIRE(registry.size() == 2);
    REQUIRE(realizer.deferred_points().empty());

    // Idempotent re-trigger: the spawned point never fires twice.
    const JCResult<JCSpawnReport> again = realizer.fire_trigger(trigger);
    REQUIRE(again.has_value());
    REQUIRE(again.value().outcomes.empty());
    REQUIRE(registry.size() == 2);

    // Level load again is idempotent for the already-spawned present point.
    const JCResult<JCSpawnReport> reload = realizer.spawn_level_load(80);
    REQUIRE(reload.has_value());
    REQUIRE(reload.value().outcomes.empty());
    REQUIRE(registry.size() == 2);
}

TEST_CASE("resolution chain is case-insensitive with path separators", "[spawn_realizer]") {
    // Mixed-case references and a path-prefixed `.rbm` level: the `.lod`
    // resolves by basename rules (docs sections 2.3/2.6).
    MissionDefinition definition =
        make_definition({make_spawn_object(1, "CAgentSpawnPoint", "HeRo.Ee", {}, true)});
    EntityRegistry registry;
    JCInMemoryAssetResolver resolver;
    resolver.add("HERO.EPE", make_agent_epe());
    // The `.lod` lists a full build path; the resolver holds the bare
    // basename (the documented archive matching rule).
    resolver.add("AGENT_BODY.LOD", lod_text("models\\sub\\hero_body.rbm\n"));
    resolver.add("hero_body.rbm", make_rbm_diffuse());
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> report = realizer.spawn_level_load(1);
    REQUIRE(report.has_value());
    REQUIRE(report.value().spawned == 1);
    REQUIRE(report.value().outcomes[0].result.has_value());
    REQUIRE(report.value().outcomes[0].result->epe_name == "HeRo.epe");
    REQUIRE(report.value().outcomes[0].result->mesh.rbm_reference == "models\\sub\\hero_body.rbm");
    REQUIRE(report.value().outcomes[0].result->mesh.model.materials.size() == 1);
}

TEST_CASE("first parseable `.lod` level wins; earlier missing levels are skipped",
          "[spawn_realizer]") {
    MissionDefinition definition =
        make_definition({make_spawn_object(1, "CAgentSpawnPoint", "HERO.EE", {}, true)});
    EntityRegistry registry;
    JCInMemoryAssetResolver resolver;
    resolver.add("hero.epe", make_agent_epe());
    // Level 0 is absent from the resolver; level 1 parses.
    resolver.add("agent_body.lod", lod_text("MISSING.RBM\nHERO_BODY.RBM\n"));
    resolver.add("hero_body.rbm", make_rbm_diffuse());
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> report = realizer.spawn_level_load(1);
    REQUIRE(report.has_value());
    REQUIRE(report.value().spawned == 1);
    const JCSpawnResult &result = *report.value().outcomes[0].result;
    REQUIRE(result.mesh.rbm_reference == "HERO_BODY.RBM");
    REQUIRE(result.mesh.model.materials.size() == 1);
}

TEST_CASE("the realized mesh exposes the exact `.rbm` bytes of the selected level",
          "[spawn_realizer]") {
    // Path-prefixed level: the `.lod` lists a full build path, the resolver
    // holds the bare basename (the documented archive rule); the exposed
    // bytes must be the resolver payload verbatim.
    {
        MissionDefinition definition =
            make_definition({make_spawn_object(1, "CAgentSpawnPoint", "HERO.EE", {}, true)});
        EntityRegistry registry;
        JCInMemoryAssetResolver resolver;
        resolver.add("hero.epe", make_agent_epe());
        resolver.add("agent_body.lod", lod_text("models\\sub\\hero_body.rbm\n"));
        const Bytes input = make_rbm_diffuse();
        resolver.add("hero_body.rbm", input);
        JCSpawnRealizer realizer(std::move(definition), registry, resolver);

        const JCResult<JCSpawnReport> report = realizer.spawn_level_load(1);
        REQUIRE(report.has_value());
        REQUIRE(report.value().spawned == 1);
        const JCSpawnResult &result = *report.value().outcomes[0].result;
        REQUIRE(result.mesh.rbm_reference == "models\\sub\\hero_body.rbm");
        REQUIRE(result.mesh.rbm_bytes == input);
    }

    // Level selection: two listed levels, both resolvable, both parseable —
    // the FIRST listed level wins, and the exposed bytes are that level's
    // payload (distinguishable fixtures: the material name differs).
    {
        MissionDefinition definition =
            make_definition({make_spawn_object(1, "CAgentSpawnPoint", "HERO.EE", {}, true)});
        EntityRegistry registry;
        JCInMemoryAssetResolver resolver;
        resolver.add("hero.epe", make_agent_epe());
        resolver.add("agent_body.lod", lod_text("VARIANT.RBM\nPLAIN.RBM\n"));
        const Bytes variant = make_rbm_diffuse("Specular");
        const Bytes plain = make_rbm_diffuse();
        REQUIRE_FALSE(variant == plain); // the fixtures must be distinguishable
        resolver.add("variant.rbm", variant);
        resolver.add("plain.rbm", plain);
        JCSpawnRealizer realizer(std::move(definition), registry, resolver);

        const JCResult<JCSpawnReport> report = realizer.spawn_level_load(1);
        REQUIRE(report.has_value());
        REQUIRE(report.value().spawned == 1);
        const JCSpawnResult &result = *report.value().outcomes[0].result;
        REQUIRE(result.mesh.rbm_reference == "VARIANT.RBM");
        REQUIRE(result.mesh.rbm_bytes == variant);
        REQUIRE_FALSE(result.mesh.rbm_bytes == plain);
    }

    // Skips carry no bytes: an unresolvable `.rbm` is a labelled skip and
    // the outcome has NO result at all — the mesh bytes are structurally
    // absent, never empty-but-present and never fabricated.
    {
        MissionDefinition definition =
            make_definition({make_spawn_object(1, "CAgentSpawnPoint", "HERO.EE", {}, true)});
        EntityRegistry registry;
        JCInMemoryAssetResolver resolver;
        resolver.add("hero.epe", make_agent_epe());
        resolver.add("agent_body.lod", lod_text("GHOST_BODY.RBM\n")); // level absent
        JCSpawnRealizer realizer(std::move(definition), registry, resolver);

        const JCResult<JCSpawnReport> report = realizer.spawn_level_load(1);
        REQUIRE(report.has_value());
        REQUIRE(report.value().spawned == 0);
        REQUIRE(report.value().skipped == 1);
        REQUIRE(report.value().outcomes[0].skip_reason == JCSpawnSkipReason::rbm_not_found);
        REQUIRE_FALSE(report.value().outcomes[0].result.has_value());
        REQUIRE(registry.empty()); // no phantom slot, no fabricated mesh
    }
}

TEST_CASE("unresolvable references are labelled skips, never crashes or fabricated meshes",
          "[spawn_realizer]") {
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
        make_spawn_object(5, "CAgentSpawnPoint", "JEEP.EE", {}, true),      // kind mismatch
        make_spawn_object(6, "CObjectSpawnPoint", "HERO.EE", {}, true),     // objects not decoded
        make_spawn_object(7, "CAgentSpawnPoint", std::nullopt, {}, true),   // no template
    });
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> report = realizer.spawn_level_load(9);
    REQUIRE(report.has_value());
    REQUIRE(report.value().spawned == 0);
    REQUIRE(report.value().skipped == 7);
    REQUIRE(report.value().outcomes.size() == 7);

    const auto reason_at = [&report](std::size_t index) {
        return report.value().outcomes[index].skip_reason;
    };
    REQUIRE(reason_at(0) == JCSpawnSkipReason::template_not_found);
    REQUIRE(reason_at(1) == JCSpawnSkipReason::body_lod_not_found);
    REQUIRE(reason_at(2) == JCSpawnSkipReason::rbm_not_found);
    REQUIRE(reason_at(3) == JCSpawnSkipReason::rbm_parse_error);
    REQUIRE(reason_at(4) == JCSpawnSkipReason::prototype_kind_mismatch);
    REQUIRE(reason_at(5) == JCSpawnSkipReason::object_spawn_not_decoded);
    REQUIRE(reason_at(6) == JCSpawnSkipReason::missing_template_reference);

    // Every skip carries a structured error and NO actor was registered:
    // never a fabricated mesh, never a phantom slot.
    for (const JCSpawnOutcome &outcome : report.value().outcomes) {
        REQUIRE_FALSE(outcome.result.has_value());
        REQUIRE(outcome.error.has_value());
        REQUIRE_FALSE(outcome.error->reason.empty());
    }
    REQUIRE(registry.empty());
    for (std::size_t root = 1; root <= 7; ++root) {
        REQUIRE(registry.lookup(root) == std::nullopt);
    }

    // Skip-reason names are stable labels.
    REQUIRE(std::string_view(jc_spawn_skip_reason_name(JCSpawnSkipReason::template_not_found)) ==
            "template_not_found");
}

TEST_CASE("realize_spawn drives one VM spawn effect and maps skips to errors", "[spawn_realizer]") {
    // A deferred point: level load does not spawn it, but a VM-driven
    // realize_spawn (the consumer sink path) spawns it now.
    MissionDefinition definition = make_definition(
        {make_spawn_object(5, "CAgentSpawnPoint", "HERO.EE", {"spawns_ready"}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> load = realizer.spawn_level_load(10);
    REQUIRE(load.has_value());
    REQUIRE(load.value().outcomes.empty());
    REQUIRE(registry.empty());

    const JCResult<JCSpawnResult> spawned =
        realizer.realize_spawn(make_agent_effect(5, "HERO.EE", 20));
    REQUIRE(spawned.has_value());
    REQUIRE(spawned.value().handle.spawn_index == 5);
    REQUIRE(spawned.value().handle.generation == 0);
    REQUIRE(spawned.value().tick == 20);
    REQUIRE(registry.size() == 1);

    // An effect naming an unknown source object and template is an
    // invalid_argument, never a silent no-op.
    const JCResult<JCSpawnResult> unknown =
        realizer.realize_spawn(make_agent_effect(99, "NOPE.EE", 21));
    REQUIRE_FALSE(unknown.has_value());
    REQUIRE(unknown.error().code == JCErrorCode::invalid_argument);

    // A skipped spawn on the single-spawn path becomes a structured error:
    // the point is found by source_object, but the overridden template does
    // not resolve (template_not_found).
    const JCResult<JCSpawnResult> skipped =
        realizer.realize_spawn(make_agent_effect(5, "GHOST.EE", 22));
    REQUIRE_FALSE(skipped.has_value());
    REQUIRE(skipped.error().code == JCErrorCode::invalid_argument);
    const bool labelled = skipped.error().source == "GHOST.epe";
    REQUIRE(labelled);
    REQUIRE(registry.size() == 1);
}

TEST_CASE("slot reuse bumps the generation and stale handles are rejected", "[spawn_realizer]") {
    MissionDefinition definition =
        make_definition({make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnResult> first =
        realizer.realize_spawn(make_agent_effect(3, "HERO.EE", 1));
    REQUIRE(first.has_value());
    REQUIRE(first.value().handle.generation == 0);
    const ActorHandle stale = first.value().handle;

    // Re-spawn through the same point: the registry's slot reuse bumps the
    // generation; no duplicate slot (plan 6.4).
    const JCResult<JCSpawnResult> second =
        realizer.realize_spawn(make_agent_effect(3, "HERO.EE", 2));
    REQUIRE(second.has_value());
    REQUIRE(second.value().handle.generation == 1);
    REQUIRE(registry.size() == 1);

    // The old handle is stale and never targets the respawned entity.
    const ActorResolve stale_resolve = registry.resolve(stale);
    REQUIRE(stale_resolve.status == ActorLookupStatus::stale);
    REQUIRE_FALSE(stale_resolve.record.has_value());
    const ActorResolve fresh_resolve = registry.resolve(second.value().handle);
    REQUIRE(fresh_resolve.status == ActorLookupStatus::ok);

    // Tombstone then re-spawn: the slot is reused without duplication.
    const JCResult<TombstoneOutcome> tombstoned = registry.tombstone(3, 3);
    REQUIRE(tombstoned.has_value());
    REQUIRE(tombstoned.value() == TombstoneOutcome::tombstoned);
    const JCResult<JCSpawnResult> third =
        realizer.realize_spawn(make_agent_effect(3, "HERO.EE", 4));
    REQUIRE(third.has_value());
    REQUIRE(third.value().handle.generation == 2);
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.resolve(third.value().handle).status == ActorLookupStatus::ok);
}

TEST_CASE("vehicle spawn carries mount, seat and mounted-weapon references", "[spawn_realizer]") {
    MissionDefinition definition =
        make_definition({make_spawn_object(7, "CVehicleSpawnPoint", "JEEP.EE", {}, true)});
    EntityRegistry registry;
    const JCInMemoryAssetResolver resolver = make_resolver();
    JCSpawnRealizer realizer(std::move(definition), registry, resolver);

    const JCResult<JCSpawnReport> report = realizer.spawn_level_load(5);
    REQUIRE(report.has_value());
    REQUIRE(report.value().spawned == 1);
    const JCSpawnResult &result = *report.value().outcomes[0].result;

    REQUIRE(result.kind == ActorKind::vehicle);
    REQUIRE(result.handle.kind == ActorKind::vehicle);
    REQUIRE(result.vehicle.has_value());
    REQUIRE_FALSE(result.agent.has_value());
    REQUIRE(result.vehicle->body_lod == "JEEP_BODY.LOD");
    REQUIRE(result.vehicle->mounted_weapon == "M60");
    REQUIRE(result.vehicle->has_mg_gate);
    REQUIRE(result.vehicle->has_mg);
    REQUIRE(result.vehicle->mount_authored);
    REQUIRE(result.vehicle->mount_translation[0] == Approx(0.3f));
    REQUIRE(result.vehicle->mount_translation[1] == Approx(2.3f));
    REQUIRE(result.vehicle->mount_translation[2] == Approx(1.05f));
    REQUIRE(result.vehicle->has_driver_seat);
    REQUIRE(result.mesh.lod_reference == "JEEP_BODY.LOD");
    REQUIRE(result.mesh.rbm_reference == "JEEP_BODY.RBM");
    REQUIRE(registry.lookup(7).has_value());
}

TEST_CASE("vehicle spawn resolves the tire .lod and labels a miss", "[spawn_realizer]") {
    // W7.1: the tire `.lod` is an optional child visual. A resolvable one
    // lands on the result; a miss keeps the vehicle spawn and labels why.
    const Bytes epe = hashed_prototype_file({
        {0xef911d14u, var_str("CCarJeep")},
        {0xdfe26313u, var_str("JEEP_BODY.LOD")},
        {0xe2cfbec7u, var_str("JEEP_TIRE.LOD")},
    });
    const auto definition = [] {
        return make_definition({make_spawn_object(7, "CVehicleSpawnPoint", "JEEP.EE", {}, true)});
    };

    {
        JCInMemoryAssetResolver resolver;
        resolver.add("jeep.epe", epe);
        resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
        resolver.add("jeep_body.rbm", make_rbm_diffuse());
        resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
        resolver.add("jeep_tire.rbm", make_rbm_diffuse());
        EntityRegistry registry;
        JCSpawnRealizer realizer(definition(), registry, resolver);
        const JCResult<JCSpawnReport> report = realizer.spawn_level_load(3);
        REQUIRE(report.has_value());
        REQUIRE(report.value().spawned == 1);
        const JCSpawnResult &result = *report.value().outcomes[0].result;
        REQUIRE(result.vehicle.has_value());
        REQUIRE(result.vehicle->tire_lod == "JEEP_TIRE.LOD");
        INFO("tire skip: " << jc_spawn_skip_reason_name(result.tire_skip));
        REQUIRE(result.tires.has_value());
        REQUIRE(result.tires->lod_reference == "JEEP_TIRE.LOD");
        REQUIRE_FALSE(result.tires->rbm_bytes.empty());
        REQUIRE(result.tire_skip == JCSpawnSkipReason::none);
    }
    {
        JCInMemoryAssetResolver resolver;
        resolver.add("jeep.epe", epe);
        resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
        resolver.add("jeep_body.rbm", make_rbm_diffuse());
        // The tire `.lod` is absent: the body spawn stands, the tire is a
        // labelled skip.
        EntityRegistry registry;
        JCSpawnRealizer realizer(definition(), registry, resolver);
        const JCResult<JCSpawnReport> report = realizer.spawn_level_load(3);
        REQUIRE(report.has_value());
        REQUIRE(report.value().spawned == 1);
        const JCSpawnResult &result = *report.value().outcomes[0].result;
        REQUIRE_FALSE(result.tires.has_value());
        REQUIRE(result.tire_skip == JCSpawnSkipReason::body_lod_not_found);
        REQUIRE(result.tire_error.has_value());
        REQUIRE(result.seats.empty());
    }
}

TEST_CASE("spawn realization is deterministic across identical inputs", "[spawn_realizer]") {
    auto build = [](std::uint64_t *hash_out) {
        MissionDefinition definition = make_definition({
            make_spawn_object(3, "CAgentSpawnPoint", "HERO.EE", {}, true),
            make_spawn_object(5, "CAgentSpawnPoint", "HERO.EE", {"spawns_ready"}, true),
            make_spawn_object(7, "CVehicleSpawnPoint", "JEEP.EE", {}, true),
            make_spawn_object(9, "CAgentSpawnPoint", "GHOST.EE", {}, true), // skip
        });
        EntityRegistry registry;
        const JCInMemoryAssetResolver resolver = make_resolver();
        // Heap-allocated so the lambda can return both handles.
        auto *realizer = new JCSpawnRealizer(std::move(definition), registry, resolver);
        const JCResult<JCSpawnReport> load = realizer->spawn_level_load(42);
        REQUIRE(load.has_value());
        MissionToken trigger;
        trigger.text = "spawns_ready";
        trigger.tick = 60;
        const JCResult<JCSpawnReport> fired = realizer->fire_trigger(trigger);
        REQUIRE(fired.has_value());
        *hash_out = realizer->state_hash();
        return std::tuple<JCSpawnRealizer *, JCSpawnReport, JCSpawnReport>(
            realizer, std::move(load.value()), std::move(fired.value()));
    };

    std::uint64_t hash_a = 0;
    std::uint64_t hash_b = 0;
    auto realizer_a = build(&hash_a);
    auto realizer_b = build(&hash_b);

    // Canonical state hashes match for identical inputs.
    REQUIRE(hash_a == hash_b);

    // Every field of every outcome matches, result by result — level load
    // and trigger reports.
    REQUIRE(std::get<1>(realizer_a).outcomes.size() == std::get<1>(realizer_b).outcomes.size());
    REQUIRE(std::get<1>(realizer_a).outcomes.size() == 3);
    REQUIRE(std::get<2>(realizer_a).outcomes.size() == std::get<2>(realizer_b).outcomes.size());
    REQUIRE(std::get<2>(realizer_a).outcomes.size() == 1);
    const JCSpawnReport load_report = std::get<1>(realizer_a);
    const JCSpawnReport load_report_b = std::get<1>(realizer_b);
    for (std::size_t i = 0; i < load_report.outcomes.size(); ++i) {
        const JCSpawnOutcome &lhs = load_report.outcomes[i];
        const JCSpawnOutcome &rhs = load_report_b.outcomes[i];
        REQUIRE(lhs.skip_reason == rhs.skip_reason);
        REQUIRE(lhs.spawn_index == rhs.spawn_index);
        REQUIRE(lhs.result.has_value() == rhs.result.has_value());
        if (lhs.result.has_value() && rhs.result.has_value()) {
            const JCSpawnResult &a = *lhs.result;
            const JCSpawnResult &b = *rhs.result;
            REQUIRE(a.handle == b.handle);
            REQUIRE(a.spawn_index == b.spawn_index);
            REQUIRE(a.kind == b.kind);
            REQUIRE(a.position.x == Approx(b.position.x));
            REQUIRE(a.position.y == Approx(b.position.y));
            REQUIRE(a.position.z == Approx(b.position.z));
            REQUIRE(a.yaw == Approx(b.yaw));
            REQUIRE(a.transform_values == b.transform_values);
            REQUIRE(a.epe_name == b.epe_name);
            REQUIRE(a.template_reference == b.template_reference);
            REQUIRE(a.mesh.lod_reference == b.mesh.lod_reference);
            REQUIRE(a.mesh.rbm_reference == b.mesh.rbm_reference);
            // The .rbm-bytes seam is deterministic too: identical inputs
            // yield identical resolved entry bytes (and they are present —
            // a spawned result always carries them).
            REQUIRE_FALSE(a.mesh.rbm_bytes.empty());
            REQUIRE(a.mesh.rbm_bytes == b.mesh.rbm_bytes);
            REQUIRE(a.mesh.model.materials.size() == b.mesh.model.materials.size());
            for (std::size_t m = 0; m < a.mesh.model.materials.size(); ++m) {
                REQUIRE(a.mesh.model.materials[m].name == b.mesh.model.materials[m].name);
                REQUIRE(a.mesh.model.materials[m].textures == b.mesh.model.materials[m].textures);
            }
        }
    }

    // Point-state tables match too (root order).
    const JCSpawnRealizer &ra = *std::get<0>(realizer_a);
    const JCSpawnRealizer &rb = *std::get<0>(realizer_b);
    REQUIRE(ra.points().size() == rb.points().size());
    for (std::size_t i = 0; i < ra.points().size(); ++i) {
        REQUIRE(ra.points()[i].spawned == rb.points()[i].spawned);
        REQUIRE(ra.points()[i].generation == rb.points()[i].generation);
        REQUIRE(ra.points()[i].skip_reason == rb.points()[i].skip_reason);
    }

    delete std::get<0>(realizer_a);
    delete std::get<0>(realizer_b);
}

// --- Opt-in corpus check (JC_GAME_ROOT) ------------------------------------------

TEST_CASE("corpus: archive-backed resolver reads real entries when JC_GAME_ROOT is set",
          "[spawn_realizer][corpus]") {
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "the archive-backed resolver check");
        return;
    }
    // The corpus root convention (the other corpus cases): the variable names
    // either the directory holding Archives/ or the Archives directory
    // itself — whichever carries pc.tab wins.
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const JCResult<ArchiveReader> reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader.has_value());

    JCArchiveAssetResolver resolver(reader.value());

    // The first entry of the first SARC record must resolve verbatim and
    // case-insensitively, and match a direct read_entry payload (the same
    // exercise the archive corpus test runs, through the resolver seam).
    std::optional<PcTabRecord> first;
    for (const PcTabRecord &record : reader.value().table().records()) {
        const JCResult<bool> is_sarc = reader.value().is_sarc_record(record);
        REQUIRE(is_sarc.has_value());
        if (is_sarc.value()) {
            first = record;
            break;
        }
    }
    REQUIRE(first.has_value());
    const JCResult<std::vector<SarcEntry>> entries = reader.value().list_sarc(*first);
    REQUIRE(entries.has_value());
    REQUIRE_FALSE(entries.value().empty());
    const std::string name = entries.value()[0].name;

    const JCResult<std::optional<Bytes>> resolved = resolver.resolve(name);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved.value().has_value());
    REQUIRE_FALSE(resolved.value()->empty());

    const JCResult<std::vector<std::uint8_t>> direct = reader.value().read_entry(*first, name);
    REQUIRE(direct.has_value());
    REQUIRE(*resolved.value() == direct.value());

    // Unknown names are clean misses, not errors.
    const JCResult<std::optional<Bytes>> missing = resolver.resolve("no_such_asset_xyz.rbm");
    REQUIRE(missing.has_value());
    REQUIRE_FALSE(missing.value().has_value());
}
