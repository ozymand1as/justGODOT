#include "runtime/spawn_realizer.hpp"

#include "assets/lod_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "assets/rbm_model_reader.hpp"

#include <algorithm>
#include <utility>

namespace just_godot {

namespace {

// --- spawn-point class names (docs/decoding-reference.md section 2.8) ---------

constexpr std::string_view kClassAgentSpawnPoint = "CAgentSpawnPoint";
constexpr std::string_view kClassVehicleSpawnPoint = "CVehicleSpawnPoint";
constexpr std::string_view kClassObjectSpawnPoint = "CObjectSpawnPoint";

// --- canonical hash helpers (FNV-1a, plan 9.3; same constants as
// entity_registry.cpp so the two hashes compose without ambiguity) ------------

constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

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
    mix_byte(hash, value ? 1 : 0);
}

// Length-prefixed, never truncated (same rule as the registry/consumer hashes).
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// --- small helpers -------------------------------------------------------------

// ASCII lowercase fold (the resolver key fold and the archive matching are
// both case-insensitive on ASCII asset names; no locale is involved).
std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char &character : out) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return out;
}

JCError make_error(JCErrorCode code, std::string source, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::move(source);
    error.reason = std::move(reason);
    return error;
}

// Explicit 1:1 mapping ActorKind -> spawn WorldCommandKind (the inverse of
// the registry's actor_kind_from_command; total over the three spawn kinds).
WorldCommandKind command_kind_of(ActorKind kind) noexcept {
    switch (kind) {
    case ActorKind::agent:
        return WorldCommandKind::spawn_agent;
    case ActorKind::vehicle:
        return WorldCommandKind::spawn_vehicle;
    case ActorKind::object:
        return WorldCommandKind::spawn_object;
    }
    return WorldCommandKind::spawn_agent;
}

bool has_separator(std::string_view name) noexcept {
    return name.find('\\') != std::string_view::npos || name.find('/') != std::string_view::npos;
}

std::string basename_of(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    if (slash == std::string_view::npos) {
        return std::string(name);
    }
    return std::string(name.substr(slash + 1));
}

} // namespace

// --- JCInMemoryAssetResolver ----------------------------------------------------

void JCInMemoryAssetResolver::add(std::string name, std::vector<std::uint8_t> bytes) {
    entries_[ascii_lower(name)] = std::move(bytes);
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCInMemoryAssetResolver::resolve(std::string_view name) const {
    using Res = JCResult<std::optional<std::vector<std::uint8_t>>>;
    const auto it = entries_.find(ascii_lower(name));
    if (it == entries_.end()) {
        return Res::ok(std::nullopt);
    }
    return Res::ok(it->second);
}

// --- JCArchiveAssetResolver ------------------------------------------------------

JCResult<std::optional<std::vector<std::uint8_t>>>
JCArchiveAssetResolver::resolve(std::string_view name) const {
    using Res = JCResult<std::optional<std::vector<std::uint8_t>>>;
    if (reader_ == nullptr || name.empty()) {
        return Res::ok(std::nullopt);
    }
    // find_entries is deterministic: (pc.tab record, entry) order. The first
    // match wins; read_entry reads exactly that entry's payload (bounded).
    const std::vector<SarcMatch> matches = reader_->find_entries(name);
    if (matches.empty()) {
        return Res::ok(std::nullopt);
    }
    JCResult<std::vector<std::uint8_t>> payload = reader_->read_entry(matches.front().record, name);
    if (!payload.has_value()) {
        return Res::err(std::move(payload.error()));
    }
    return Res::ok(std::move(payload.value()));
}

// --- jc_collect_spawn_points ------------------------------------------------------

std::vector<JCSpawnPointRef> jc_collect_spawn_points(const MissionDefinition &definition) {
    std::vector<JCSpawnPointRef> refs;
    for (const MissionObject &object : definition.objects) {
        if (!object.class_name.has_value()) {
            continue;
        }
        ActorKind kind;
        if (*object.class_name == kClassAgentSpawnPoint) {
            kind = ActorKind::agent;
        } else if (*object.class_name == kClassVehicleSpawnPoint) {
            kind = ActorKind::vehicle;
        } else if (*object.class_name == kClassObjectSpawnPoint) {
            kind = ActorKind::object;
        } else {
            continue;
        }
        JCSpawnPointRef ref;
        ref.object_index = object.root_index;
        // Stable identity (plan 6.3): the spawn-point root index.
        ref.spawn_index = static_cast<SpawnIndex>(object.root_index);
        ref.kind = kind;
        if (object.spawn.has_value()) {
            ref.template_reference = object.spawn->template_reference.value_or(std::string());
            ref.trigger_tokens = object.spawn->spawn_trigger_tokens;
        }
        // The documented section 2.8 rule, recomputed from the token list so
        // a hand-built definition cannot carry a stale flag.
        ref.deferred = !ref.trigger_tokens.empty();
        if (object.transform.has_value()) {
            ref.has_transform = true;
            ref.transform = *object.transform;
        }
        refs.push_back(std::move(ref));
    }
    return refs;
}

// --- jc_spawn_skip_reason_name -----------------------------------------------------

const char *jc_spawn_skip_reason_name(JCSpawnSkipReason reason) noexcept {
    switch (reason) {
    case JCSpawnSkipReason::none:
        return "none";
    case JCSpawnSkipReason::missing_template_reference:
        return "missing_template_reference";
    case JCSpawnSkipReason::template_not_found:
        return "template_not_found";
    case JCSpawnSkipReason::prototype_parse_error:
        return "prototype_parse_error";
    case JCSpawnSkipReason::prototype_kind_mismatch:
        return "prototype_kind_mismatch";
    case JCSpawnSkipReason::object_spawn_not_decoded:
        return "object_spawn_not_decoded";
    case JCSpawnSkipReason::body_lod_missing:
        return "body_lod_missing";
    case JCSpawnSkipReason::body_lod_not_found:
        return "body_lod_not_found";
    case JCSpawnSkipReason::lod_parse_error:
        return "lod_parse_error";
    case JCSpawnSkipReason::rbm_not_found:
        return "rbm_not_found";
    case JCSpawnSkipReason::rbm_parse_error:
        return "rbm_parse_error";
    case JCSpawnSkipReason::resolver_error:
        return "resolver_error";
    }
    return "unknown";
}

// --- JCSpawnRealizer ----------------------------------------------------------------

JCSpawnRealizer::JCSpawnRealizer(MissionDefinition definition, EntityRegistry &registry,
                                 const JCAssetResolver &resolver,
                                 const RbmParseOptions &rbm_options)
    : definition_(std::move(definition)), registry_(registry), resolver_(resolver),
      rbm_options_(rbm_options) {}

void JCSpawnRealizer::build_points() {
    if (points_built_) {
        return;
    }
    std::vector<JCSpawnPointState> states;
    for (JCSpawnPointRef ref : jc_collect_spawn_points(definition_)) {
        JCSpawnPointState state;
        state.point = std::move(ref);
        states.push_back(std::move(state));
    }
    points_ = std::move(states);
    points_built_ = true;
}

JCResult<std::optional<std::vector<std::uint8_t>>>
JCSpawnRealizer::resolve_asset(std::string_view name, bool basename_first) {
    using Res = JCResult<std::optional<std::vector<std::uint8_t>>>;
    const bool separated = has_separator(name);
    const std::string base = separated ? basename_of(name) : std::string();
    if (basename_first && separated) {
        // `.rbm` levels: jc_lod_basename is the documented archive lookup
        // rule (docs/decoding-reference.md section 2.3), so try it first.
        Res primary = resolver_.resolve(base);
        if (!primary.has_value()) {
            return primary;
        }
        if (primary.value().has_value()) {
            return primary;
        }
        return resolver_.resolve(name);
    }
    Res primary = resolver_.resolve(name);
    if (!primary.has_value()) {
        return primary;
    }
    if (primary.value().has_value() || !separated) {
        return primary;
    }
    return resolver_.resolve(base);
}

JCSpawnRealizer::ResolvedVisuals JCSpawnRealizer::resolve_visuals(const JCSpawnPointRef &point,
                                                                  std::string_view template_ref) {
    ResolvedVisuals visuals;

    // Authoring gap: the point carries no `.ee` reference (docs section 2.8:
    // CObjectSpawnPoint and hand-built points). Never fabricated.
    if (template_ref.empty()) {
        visuals.skip = JCSpawnSkipReason::missing_template_reference;
        visuals.error = make_error(JCErrorCode::invalid_argument, "spawn_point",
                                   "spawn point carries no `.ee` template reference");
        return visuals;
    }

    // `.ee` -> `.epe` (basename + extension swap, case-insensitive archive
    // matching; prototype_reader owns the spelling rewrite).
    const std::string epe = jc_resolve_epe_reference(template_ref);
    visuals.epe_name = epe;

    JCResult<std::optional<std::vector<std::uint8_t>>> epe_bytes = resolver_.resolve(epe);
    if (!epe_bytes.has_value()) {
        visuals.skip = JCSpawnSkipReason::resolver_error;
        visuals.error = std::make_optional(std::move(epe_bytes.error()));
        return visuals;
    }
    if (!epe_bytes.value().has_value()) {
        visuals.skip = JCSpawnSkipReason::template_not_found;
        visuals.error =
            make_error(JCErrorCode::invalid_argument, epe, "asset not found in resolver");
        return visuals;
    }

    // Prototype parse (section 2.6). A parse failure is a labelled skip that
    // carries the parser's structured error verbatim.
    const JCResult<EntityPrototype> prototype = jc_parse_entity_prototype(*epe_bytes.value(), epe);
    if (!prototype.has_value()) {
        visuals.skip = JCSpawnSkipReason::prototype_parse_error;
        visuals.error = std::make_optional(std::move(prototype.error()));
        return visuals;
    }
    const EntityPrototype &proto = prototype.value();

    // Kind gate: the command kind and the decoded prototype kind must agree
    // (a spawn index is stable identity; the prototype is not repurposed).
    if (point.kind == ActorKind::agent && proto.kind != EntityPrototypeKind::Agent) {
        visuals.skip = JCSpawnSkipReason::prototype_kind_mismatch;
        visuals.error = make_error(JCErrorCode::invalid_argument, epe,
                                   std::string("spawn kind is agent but prototype decoded as ") +
                                       jc_entity_prototype_kind_name(proto.kind));
        return visuals;
    }
    if (point.kind == ActorKind::vehicle && proto.kind != EntityPrototypeKind::Vehicle) {
        visuals.skip = JCSpawnSkipReason::prototype_kind_mismatch;
        visuals.error = make_error(JCErrorCode::invalid_argument, epe,
                                   std::string("spawn kind is vehicle but prototype decoded as ") +
                                       jc_entity_prototype_kind_name(proto.kind));
        return visuals;
    }
    if (point.kind == ActorKind::object) {
        // Object prototypes are not decoded (docs section 2.6/2.8); no mesh
        // source exists, so the spawn is a labelled skip, never a guess.
        visuals.skip = JCSpawnSkipReason::object_spawn_not_decoded;
        visuals.error = make_error(JCErrorCode::unsupported, epe,
                                   "object spawn prototypes are not decoded yet");
        return visuals;
    }

    // Body `.lod` selection: agent -> character `.lod` (key-character with
    // the documented body fallback already applied by the reader), vehicle ->
    // body `.lod`.
    std::string lod_ref;
    if (point.kind == ActorKind::agent) {
        visuals.agent = proto.agent;
        lod_ref = proto.agent.character_lod;
    } else {
        visuals.vehicle = proto.vehicle;
        lod_ref = proto.vehicle.body_lod;
    }
    if (lod_ref.empty()) {
        visuals.skip = JCSpawnSkipReason::body_lod_missing;
        visuals.error =
            make_error(JCErrorCode::invalid_argument, epe, "prototype carries no body `.lod`");
        return visuals;
    }

    // `.lod` resolve + parse, then the first parseable `.rbm` level (the
    // body/tire shared path).
    resolve_lod_mesh(lod_ref, visuals.mesh, visuals.skip, visuals.error);
    if (visuals.skip != JCSpawnSkipReason::none) {
        return visuals;
    }

    if (point.kind == ActorKind::vehicle && visuals.vehicle.has_value()) {
        // W7.1/W7.2: the decoded seat/mount table attaches to the vehicle
        // record (spawn identity -> registry). No seat fields -> empty table.
        visuals.seats = jc_vehicle_seat_table(*visuals.vehicle);
        // W7.1: the tire `.lod` is an optional child visual. Its failure is a
        // labelled skip on the result, never a failed vehicle spawn (the body
        // is the primary visual).
        if (!visuals.vehicle->tire_lod.empty()) {
            JCSpawnMeshData tires;
            resolve_lod_mesh(visuals.vehicle->tire_lod, tires, visuals.tire_skip,
                             visuals.tire_error);
            if (visuals.tire_skip == JCSpawnSkipReason::none) {
                visuals.tires = std::move(tires);
            }
        }
    }
    return visuals;
}

void JCSpawnRealizer::resolve_lod_mesh(std::string_view lod_ref, JCSpawnMeshData &mesh,
                                       JCSpawnSkipReason &skip, std::optional<JCError> &error) {
    skip = JCSpawnSkipReason::none;
    error.reset();
    JCResult<std::optional<std::vector<std::uint8_t>>> lod_result =
        resolve_asset(lod_ref, /*basename_first=*/false);
    if (!lod_result.has_value()) {
        skip = JCSpawnSkipReason::resolver_error;
        error = std::make_optional(std::move(lod_result.error()));
        return;
    }
    if (!lod_result.value().has_value()) {
        skip = JCSpawnSkipReason::body_lod_not_found;
        error = make_error(JCErrorCode::invalid_argument, std::string(lod_ref),
                           "asset not found in resolver");
        return;
    }
    const JCResult<LodFile> lod = jc_parse_lod(*lod_result.value(), lod_ref);
    if (!lod.has_value()) {
        skip = JCSpawnSkipReason::lod_parse_error;
        error = std::make_optional(std::move(lod.error()));
        return;
    }

    // First parseable level's `.rbm` (docs section 2.3: the first resolved
    // level is the synchronous base mesh; placeholders never resolve).
    mesh.lod_reference = std::string(lod_ref);
    bool any_level_found = false;
    bool have_parse_error = false;
    JCError first_parse_error;
    for (const LodLevel &level : lod.value().levels) {
        if (level.placeholder) {
            continue;
        }
        JCResult<std::optional<std::vector<std::uint8_t>>> rbm_result =
            resolve_asset(level.reference, /*basename_first=*/true);
        if (!rbm_result.has_value()) {
            skip = JCSpawnSkipReason::resolver_error;
            error = std::make_optional(std::move(rbm_result.error()));
            return;
        }
        if (!rbm_result.value().has_value()) {
            continue;
        }
        any_level_found = true;
        const std::string rbm_name = std::string(jc_lod_basename(level.reference));
        const JCResult<RbmModel> model = jc_parse_rbm(*rbm_result.value(), rbm_name, rbm_options_);
        if (model.has_value()) {
            mesh.rbm_reference = level.reference;
            // The .rbm-bytes seam: store the exact resolved entry bytes (the
            // resolver payload verbatim) so the Godot wiring feeds JCActorBridge
            // the same bytes that parsed, without re-resolving or re-reading.
            mesh.rbm_bytes = std::move(*rbm_result.value());
            mesh.model = std::move(model.value());
            return;
        }
        if (!have_parse_error) {
            first_parse_error = std::move(model.error());
            have_parse_error = true;
        }
    }

    if (any_level_found) {
        skip = JCSpawnSkipReason::rbm_parse_error;
        error = std::make_optional(std::move(first_parse_error));
    } else {
        skip = JCSpawnSkipReason::rbm_not_found;
        error = make_error(JCErrorCode::invalid_argument, std::string(lod_ref),
                           "no listed `.rbm` level exists in the resolver");
    }
}

JCResult<JCSpawnOutcome> JCSpawnRealizer::attempt_spawn(std::size_t point_index, std::uint64_t tick,
                                                        std::uint64_t sequence,
                                                        std::string_view template_override) {
    using Res = JCResult<JCSpawnOutcome>;
    JCSpawnPointState &state = points_[point_index];
    const JCSpawnPointRef &point = state.point;

    JCSpawnOutcome outcome;
    outcome.object_index = point.object_index;
    outcome.spawn_index = point.spawn_index;
    outcome.kind = point.kind;

    const std::string template_ref =
        template_override.empty() ? point.template_reference : std::string(template_override);

    ResolvedVisuals visuals = resolve_visuals(point, template_ref);
    if (visuals.skip != JCSpawnSkipReason::none) {
        outcome.skip_reason = visuals.skip;
        outcome.error = std::move(visuals.error);
        state.skip_reason = visuals.skip;
        return Res::ok(std::move(outcome));
    }

    // Registry seam (plan 6.4): apply_spawn_command owns new-slot, slot-reuse
    // and tombstone-reuse; generation tagging is the registry's.
    SpawnCommand command;
    command.command.kind = command_kind_of(point.kind);
    command.command.tick = tick;
    command.command.sequence = sequence;
    command.command.subject = template_ref;
    command.command.source_object = point.object_index;
    command.spawn_index = point.spawn_index;
    command.transform.authored = point.has_transform;
    if (point.has_transform) {
        command.transform.values = point.transform.values;
    }

    const JCResult<ActorHandle> handle = registry_.apply_spawn_command(command);
    if (!handle.has_value()) {
        // Registry failures (capacity, kind conflict, generation exhaustion)
        // are exceptional and fail the whole call with the registry's error.
        return Res::err(std::move(handle.error()));
    }

    JCSpawnResult result;
    result.handle = handle.value();
    // W6.4: seed the registry record's faction from the decoded agent
    // prototype (0xe2704360) before the record is copied into the result, so
    // the agent AI reads it from its first tick. Non-agent spawns keep the
    // registry default (-1, unknown) and are never guessed.
    if (visuals.agent.has_value()) {
        (void)registry_.set_actor_faction(point.spawn_index, visuals.agent->faction);
    }
    // W7.1: attach the decoded vehicle seat/mount table to the record before
    // it is copied into the result. Non-vehicles keep the empty default.
    if (point.kind == ActorKind::vehicle) {
        (void)registry_.set_actor_vehicle_seats(point.spawn_index, visuals.seats);
    }
    const std::optional<ActorRecord> record = registry_.lookup(point.spawn_index);
    result.record = record.value_or(ActorRecord{});
    result.kind = point.kind;
    result.spawn_index = point.spawn_index;
    if (point.has_transform) {
        result.position = point.transform.position;
        result.yaw = point.transform.yaw;
        result.transform_values = point.transform.values;
        result.transform_authored = true;
    }
    result.mesh = std::move(visuals.mesh);
    result.epe_name = std::move(visuals.epe_name);
    result.agent = std::move(visuals.agent);
    result.vehicle = std::move(visuals.vehicle);
    result.tires = std::move(visuals.tires);
    result.tire_skip = visuals.tire_skip;
    result.tire_error = std::move(visuals.tire_error);
    result.seats = std::move(visuals.seats);
    result.template_reference = template_ref;
    result.source_object = point.object_index;
    result.tick = tick;
    result.provenance = JCProvenance::decoded;

    outcome.result = std::move(result);
    outcome.skip_reason = JCSpawnSkipReason::none;
    state.spawned = true;
    state.spawned_tick = tick;
    state.generation = handle.value().generation;
    state.skip_reason = JCSpawnSkipReason::none;
    return Res::ok(std::move(outcome));
}

JCResult<JCSpawnReport> JCSpawnRealizer::spawn_level_load(std::uint64_t tick) {
    using Res = JCResult<JCSpawnReport>;
    build_points();
    JCSpawnReport report;
    report.tick = tick;
    for (std::size_t i = 0; i < points_.size(); ++i) {
        const JCSpawnPointState &state = points_[i];
        if (state.point.deferred || state.spawned) {
            continue; // deferred points wait for their trigger (section 2.8)
        }
        const JCResult<JCSpawnOutcome> outcome = attempt_spawn(i, tick, 0, std::string());
        if (!outcome.has_value()) {
            return Res::err(std::move(outcome.error()));
        }
        if (outcome.value().skip_reason == JCSpawnSkipReason::none) {
            ++report.spawned;
        } else {
            ++report.skipped;
        }
        report.outcomes.push_back(std::move(outcome.value()));
    }
    return Res::ok(std::move(report));
}

JCResult<JCSpawnReport> JCSpawnRealizer::fire_trigger(const MissionToken &token) {
    using Res = JCResult<JCSpawnReport>;
    build_points();
    JCSpawnReport report;
    report.tick = token.tick;
    for (std::size_t i = 0; i < points_.size(); ++i) {
        const JCSpawnPointState &state = points_[i];
        if (!state.point.deferred || state.spawned) {
            continue;
        }
        // Exact, case-sensitive token match (the MissionToken rule); any
        // token of the point's trigger list fires it.
        const bool matched =
            std::find(state.point.trigger_tokens.begin(), state.point.trigger_tokens.end(),
                      token.text) != state.point.trigger_tokens.end();
        if (!matched) {
            continue;
        }
        const JCResult<JCSpawnOutcome> outcome = attempt_spawn(i, token.tick, 0, std::string());
        if (!outcome.has_value()) {
            return Res::err(std::move(outcome.error()));
        }
        if (outcome.value().skip_reason == JCSpawnSkipReason::none) {
            ++report.spawned;
        } else {
            ++report.skipped;
        }
        report.outcomes.push_back(std::move(outcome.value()));
    }
    return Res::ok(std::move(report));
}

JCResult<JCSpawnResult> JCSpawnRealizer::realize_spawn(const JCSpawnEffect &effect) {
    using Res = JCResult<JCSpawnResult>;
    build_points();

    // Point location: the producing MissionObject root index first; when
    // that root is not a spawn point, the first spawn point whose decoded
    // template equals the effect subject (root order) wins.
    std::size_t point_index = points_.size();
    for (std::size_t i = 0; i < points_.size(); ++i) {
        if (points_[i].point.object_index == effect.source_object) {
            point_index = i;
            break;
        }
    }
    if (point_index == points_.size()) {
        for (std::size_t i = 0; i < points_.size(); ++i) {
            if (!points_[i].point.template_reference.empty() &&
                points_[i].point.template_reference == effect.subject) {
                point_index = i;
                break;
            }
        }
    }
    if (point_index == points_.size()) {
        return Res::err(make_error(JCErrorCode::invalid_argument, "spawn_effect",
                                   "no spawn point matches source_object " +
                                       std::to_string(effect.source_object) + " or subject '" +
                                       effect.subject + "'"));
    }

    const JCResult<JCSpawnOutcome> outcome =
        attempt_spawn(point_index, effect.tick, effect.sequence, effect.subject);
    if (!outcome.has_value()) {
        return Res::err(std::move(outcome.error()));
    }
    const JCSpawnOutcome &resolved = outcome.value();
    if (resolved.skip_reason != JCSpawnSkipReason::none) {
        // A labelled skip becomes a structured error on this single-spawn
        // path (the report path keeps skips as outcomes).
        JCError error = resolved.error.value_or(make_error(
            JCErrorCode::invalid_argument, points_[point_index].point.template_reference,
            std::string("spawn skipped: ") + jc_spawn_skip_reason_name(resolved.skip_reason)));
        return Res::err(std::move(error));
    }
    if (!resolved.result.has_value()) {
        return Res::err(make_error(JCErrorCode::unknown, "spawn_effect", "internal: no result"));
    }
    return Res::ok(std::move(*resolved.result));
}

std::vector<JCSpawnPointState> JCSpawnRealizer::deferred_points() const {
    std::vector<JCSpawnPointState> deferred;
    for (const JCSpawnPointState &state : points_) {
        if (state.point.deferred && !state.spawned) {
            deferred.push_back(state);
        }
    }
    return deferred;
}

std::uint64_t JCSpawnRealizer::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, points_.size());
    // Root order: canonical, no hash-container iteration order (plan 9.3).
    for (const JCSpawnPointState &state : points_) {
        mix_u64(hash, state.point.object_index);
        mix_u64(hash, state.point.spawn_index);
        mix_u32(hash, static_cast<std::uint32_t>(state.point.kind));
        mix_bool(hash, state.spawned);
        mix_u64(hash, state.spawned_tick);
        mix_u32(hash, static_cast<std::uint32_t>(state.skip_reason));
        mix_u64(hash, state.generation);
        mix_text(hash, state.point.template_reference);
    }
    mix_u64(hash, registry_.state_hash());
    return hash;
}

} // namespace just_godot
