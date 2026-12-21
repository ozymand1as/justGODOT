#include "mission/mission_world_map.hpp"

#include "assets/blo_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace just_godot {
namespace {

// --- small text helpers (reference parity: jcause mission_catalog.cpp) -------

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string path_base(std::string_view path) {
    const auto slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size())
        return false;
    return lower_ascii(text.substr(text.size() - suffix.size())) == lower_ascii(suffix);
}

// A usable world position: finite, inside the reference's 1e7 guard, and not
// the shipped (0,0,0) placeholder (|x| or |z| beyond 1 m). The reference drops
// placeholders at collection time so they cannot drag a scene/terrain lookup
// to the map origin.
bool usable_position(const MissionVec3 &value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) &&
           std::abs(value.x) < 1.0e7f && std::abs(value.z) < 1.0e7f &&
           (std::abs(value.x) > 1.0f || std::abs(value.z) > 1.0f);
}

// "World containers" excluded from scene scoring (reference is_world_container:
// lowercased basename starts with "ws_", "smt_province" or "test_").
bool is_world_container(std::string_view base) {
    const std::string lower = lower_ascii(base);
    return lower.rfind("ws_", 0) == 0 || lower.rfind("smt_province", 0) == 0 ||
           lower.rfind("test_", 0) == 0;
}

// --- mission class names and field ids ---------------------------------------

// Core class names this seam interprets (the reader types the same strings;
// the spawn/rigid classes are compared here because the reader keeps only the
// class name for them).
constexpr std::string_view kClassObjective = "CObjective";
constexpr std::string_view kClassTrigger = "CTrigger";
constexpr std::string_view kClassAgentSpawnPoint = "CAgentSpawnPoint";
constexpr std::string_view kClassVehicleSpawnPoint = "CVehicleSpawnPoint";
constexpr std::string_view kClassSimpleRigidObject = "CSimpleRigidObject";
constexpr std::string_view kClassDamageableObject = "CDamageableObject";

// The intact `.lod` reference field (0xea402acf), the same id the `.blo`
// damageable retention and the reference mission loader use for weapon
// detection.
constexpr std::uint32_t kObjectLod = 0xea402acfu;

// String payload of a variant when it is a byte string (type 3); nullopt for
// any other type (a wrongly typed variant is never coerced).
std::optional<std::string> string_variant(const RawPropertyVariant &variant) {
    if (variant.type != RawPropertyVariantType::Bytes)
        return std::nullopt;
    return std::string(variant.byte_data.begin(), variant.byte_data.end());
}

// The weapon rule (reference mission.cpp): a CSimpleRigidObject or
// CDamageableObject whose lowercased `.lod` reference contains "weapon" or
// "weap_". Pure tree lookup; no I/O.
bool is_weapon_object(const MissionObject &object, const MissionDefinition &mission) {
    const std::optional<std::string> class_name = object.class_name;
    if (!class_name.has_value())
        return false;
    if (*class_name != kClassSimpleRigidObject && *class_name != kClassDamageableObject)
        return false;
    if (object.root_index >= mission.roots.size())
        return false;
    const RawPropertyVariant *variant =
        mission.roots[object.root_index].find_hashed_variant_recursive(kObjectLod);
    if (variant == nullptr)
        return false;
    const std::optional<std::string> lod = string_variant(*variant);
    if (!lod.has_value())
        return false;
    const std::string lowered = lower_ascii(*lod);
    return lowered.find("weapon") != std::string::npos ||
           lowered.find("weap_") != std::string::npos;
}

// --- canonical hash helpers (FNV-1a, plan 9.3; same encoding as the catalog,
// runtime, consumer and diagnostics hashes: strings length-prefixed, floats as
// IEEE-754 bit patterns, never truncated) -------------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;
constexpr std::string_view kWorldMapDomain = "mission_world_map";

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8)
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8)
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text)
        mix_byte(hash, static_cast<std::uint8_t>(character));
}

void mix_float(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_strings(std::uint64_t &hash, const std::vector<std::string> &values) noexcept {
    mix_u64(hash, values.size());
    for (const std::string &value : values)
        mix_text(hash, value);
}

// --- deterministic report formatting (classic locale, fixed 3 decimals — the
// same display convention as the diagnostics report; the reference prints the
// same values with %.3f) ------------------------------------------------------

std::string format_fixed3(float value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(3) << static_cast<double>(value);
    return out.str();
}

// --- payload lookup for the sibling-`.cgd` decision --------------------------

// Finds the first payload whose (case-insensitive) base name equals the base
// name of `name` (the archive lookups match bare basenames against full build
// paths the same way; the caller supplies basenames or full names alike).
const MissionBloPayload *find_payload(std::span<const MissionBloPayload> payloads,
                                      std::string_view name) {
    const std::string wanted = lower_ascii(path_base(name));
    for (const MissionBloPayload &payload : payloads) {
        if (lower_ascii(path_base(payload.name)) == wanted)
            return &payload;
    }
    return nullptr;
}

// True when any recognised record of the payload's `.blo` carries a `.lod`
// reference (the reference's any_lod_reference over loaded sources; a payload
// that fails to parse contributes nothing, like a skipped extra).
bool payload_has_lod_reference(const MissionBloPayload &payload) {
    const JCResult<BloFile> parsed = jc_parse_blo(payload.bytes, path_base(payload.name));
    if (!parsed.has_value())
        return false;
    for (const BloRecord &record : parsed.value().records) {
        if (!record.lod_references.empty())
            return true;
    }
    return false;
}

} // namespace

std::vector<MissionVec3> jc_collect_mission_positions(const MissionDefinition &mission) {
    // Fixed reference order: objective markers, trigger volume centres,
    // vehicle spawns, agent spawns, weapon objects. Each category keeps root
    // order; unusable positions are dropped at collection time (reference
    // collect_positions). An objective without a string key is skipped
    // entirely (the reference continues before reading its marker). The
    // reference decodes a trigger's volume centre from the Matrix4x3
    // (values 9..11), which is exactly this reader's decoded transform
    // position, so CTrigger objects contribute their transform.
    std::vector<MissionVec3> objectives;
    std::vector<MissionVec3> triggers;
    std::vector<MissionVec3> vehicles;
    std::vector<MissionVec3> agents;
    std::vector<MissionVec3> weapons;
    for (const MissionObject &object : mission.objects) {
        const std::optional<std::string> class_name = object.class_name;
        if (!class_name.has_value())
            continue; // untyped inst stubs carry no world position
        if (*class_name == kClassObjective) {
            // The reference skips a CObjective root with no string key before
            // it reads anything else (`if (key == nullptr || key->text.empty())
            // continue;`, mission.cpp), so an unkeyed objective's marker never
            // reaches the position list. Mirror that exactly.
            if (!object.objective.has_value() || !object.objective->objective_key.has_value() ||
                object.objective->objective_key->empty())
                continue;
            if (object.marker.has_value() && usable_position(*object.marker))
                objectives.push_back(*object.marker);
        } else if (*class_name == kClassTrigger) {
            if (object.transform.has_value() && usable_position(object.transform->position))
                triggers.push_back(object.transform->position);
        } else if (*class_name == kClassVehicleSpawnPoint) {
            if (object.transform.has_value() && usable_position(object.transform->position))
                vehicles.push_back(object.transform->position);
        } else if (*class_name == kClassAgentSpawnPoint) {
            if (object.transform.has_value() && usable_position(object.transform->position))
                agents.push_back(object.transform->position);
        } else if (is_weapon_object(object, mission)) {
            if (object.transform.has_value() && usable_position(object.transform->position))
                weapons.push_back(object.transform->position);
        }
    }
    std::vector<MissionVec3> positions;
    positions.reserve(objectives.size() + triggers.size() + vehicles.size() + agents.size() +
                      weapons.size());
    positions.insert(positions.end(), objectives.begin(), objectives.end());
    positions.insert(positions.end(), triggers.begin(), triggers.end());
    positions.insert(positions.end(), vehicles.begin(), vehicles.end());
    positions.insert(positions.end(), agents.begin(), agents.end());
    positions.insert(positions.end(), weapons.begin(), weapons.end());
    return positions;
}

MissionTerrainRect jc_mission_terrain_rect(const std::vector<MissionVec3> &positions) {
    MissionTerrainRect rect;
    if (positions.empty())
        return rect;
    // Established heightfield constants (format facts, not guesses; the
    // reference terrain_rect uses the same 512x512 values).
    constexpr float kOriginX = -16384.0f;
    constexpr float kOriginZ = -16384.0f;
    constexpr float kCell = 64.0f;

    float min_x = positions.front().x;
    float max_x = positions.front().x;
    float min_z = positions.front().z;
    float max_z = positions.front().z;
    for (const MissionVec3 &position : positions) {
        min_x = std::min(min_x, position.x);
        max_x = std::max(max_x, position.x);
        min_z = std::min(min_z, position.z);
        max_z = std::max(max_z, position.z);
    }
    const auto clamp_sample = [](int value) {
        return std::clamp(value, 0, 511);
    };
    rect.first_sample_x =
        clamp_sample(static_cast<int>(std::floor((min_x - kOriginX) / kCell)) - 1);
    rect.last_sample_x = clamp_sample(static_cast<int>(std::ceil((max_x - kOriginX) / kCell)) + 1);
    rect.first_sample_z =
        clamp_sample(static_cast<int>(std::floor((min_z - kOriginZ) / kCell)) - 1);
    rect.last_sample_z = clamp_sample(static_cast<int>(std::ceil((max_z - kOriginZ) / kCell)) + 1);
    if (rect.first_sample_x > rect.last_sample_x)
        std::swap(rect.first_sample_x, rect.last_sample_x);
    if (rect.first_sample_z > rect.last_sample_z)
        std::swap(rect.first_sample_z, rect.last_sample_z);
    rect.min_world_x = min_x;
    rect.max_world_x = max_x;
    rect.min_world_z = min_z;
    rect.max_world_z = max_z;
    rect.position_count = positions.size();
    rect.valid = true;
    return rect;
}

MissionSceneIndex jc_build_mission_scene_index(std::span<const MissionBloPayload> payloads) {
    MissionSceneIndex index;
    // Dedupe key: lowercased basename, first payload wins (reference parity:
    // the SARC inventory is walked once and a repeated logical name is a
    // single copy). std::set membership only — no iteration order leaks out.
    std::set<std::string> seen;
    for (const MissionBloPayload &payload : payloads) {
        if (!ends_with_ci(payload.name, ".blo") || payload.bytes.empty()) {
            ++index.skipped_containers;
            continue;
        }
        const std::string base = path_base(payload.name);
        const std::string key = lower_ascii(base);
        if (!seen.insert(key).second)
            continue;
        // Top-level instances only (reference include_nested=false,
        // include_unclassified=false); a malformed payload is skipped and
        // counted, never fatal.
        const JCResult<BloFile> parsed = jc_parse_blo(payload.bytes, base);
        if (!parsed.has_value()) {
            ++index.skipped_containers;
            continue;
        }
        ++index.indexed_containers;
        for (const BloRecord &record : parsed.value().records) {
            if (record.kind != BloRecordKind::TopLevel)
                continue; // nested records share their parent's space; the
                          // reference never indexes them
            const std::array<float, 3> &translation = record.transform.translation;
            if (!std::isfinite(translation[0]) || !std::isfinite(translation[2]) ||
                std::abs(translation[0]) >= 1.0e7f || std::abs(translation[2]) >= 1.0e7f)
                continue;
            index.points.push_back(
                MissionScenePoint{base, record.instance_id, translation[0], translation[2]});
        }
    }
    return index;
}

MissionSceneMatch jc_nearest_scene(const MissionSceneIndex &index,
                                   const std::vector<MissionVec3> &positions,
                                   const MissionVec3 *fallback_start) {
    MissionSceneMatch match;
    match.source = "unresolved";
    std::vector<MissionVec3> query;
    for (const MissionVec3 &position : positions) {
        if (usable_position(position))
            query.push_back(position);
    }
    if (query.empty() && fallback_start != nullptr && usable_position(*fallback_start))
        query.push_back(*fallback_start);
    if (query.empty())
        return match;
    if (index.points.empty())
        return match;

    // Group the scene containers and score each by how much of the mission's
    // own world data it covers (reference nearest_scene): a mission touches
    // many positions (objectives, triggers, vehicles); the area covering most
    // of them is a stronger, more honest match than a single tiny prop
    // container that happens to be closest to one marker. std::map iterates
    // bases in ascending name order, so the scan is deterministic.
    std::map<std::string, std::vector<const MissionScenePoint *>> by_base;
    for (const MissionScenePoint &point : index.points) {
        if (is_world_container(point.base))
            continue;
        by_base[point.base].push_back(&point);
    }

    constexpr float kCoverDistance = 100.0f;
    std::size_t best_covered = 0;
    float best_distance = std::numeric_limits<float>::infinity();
    std::string best_base;
    for (const auto &[base, points] : by_base) {
        std::size_t covered = 0;
        float nearest = std::numeric_limits<float>::infinity();
        for (const MissionVec3 &position : query) {
            float best_for_position = std::numeric_limits<float>::infinity();
            for (const MissionScenePoint *point : points) {
                best_for_position = std::min(
                    best_for_position, std::hypot(point->x - position.x, point->z - position.z));
            }
            nearest = std::min(nearest, best_for_position);
            if (best_for_position <= kCoverDistance)
                ++covered;
        }
        if (covered > best_covered || (covered == best_covered && nearest < best_distance) ||
            (covered == best_covered && nearest == best_distance && base < best_base)) {
            best_covered = covered;
            best_distance = nearest;
            best_base = base;
        }
    }
    if (best_base.empty())
        return match;
    const std::size_t min_cover = query.size() >= 2 ? 2 : 1;
    if (best_covered < min_cover)
        return match;

    match.resolved = true;
    match.entry = best_base;
    match.distance = best_distance;
    match.matched_positions = best_covered;
    match.source = "cover-blo-instances";
    match.instance_count = by_base[best_base].size();
    return match;
}

std::optional<MissionWorldAttach> jc_mission_attach_plan(std::string_view mission_id) {
    // Exact ids, exactly as the reference compares them (viewer_main.cpp
    // attach blocks). Unknown ids: no mission-scoped attach (nullopt).
    if (mission_id == "A1M2") {
        // The prison fort itself is the si_prisonfortress* location
        // containers, whose buildings are .cgd placements (no .blo references
        // kbui_002_fortress_prison.lod).
        return MissionWorldAttach{{"si_prisonfortress.blo", "si_prisonfortressentrance.blo"}, true};
    }
    if (mission_id == "A3M15") {
        // The town buildings live only in the sibling .cgd placements of the
        // matched streets container; no extra container covers them.
        return MissionWorldAttach{{}, true};
    }
    if (mission_id == "A3M20") {
        // The plane interior lives in the na_key_montalbanairport location
        // container; its buildings are sibling .cgd placements.
        return MissionWorldAttach{{"na_key_montalbanairport.blo"}, true};
    }
    if (mission_id == "A2M16") {
        // The satbeacon icons sit on the lab roof and the fuel-tank ladders;
        // attach the lab and fuel-tank containers and decode sibling .cgd for
        // every loaded spec.
        return MissionWorldAttach{{"se_lab_section.blo", "se_fuel_tanks.blo"}, true};
    }
    if (mission_id == "A2M09") {
        // The six coca fields are .blo records (CDamageableObject plants),
        // not .cgd placements: no sibling .cgd decode.
        return MissionWorldAttach{{"se_key_cocafield01.blo", "se_key_cocafield02.blo",
                                   "se_key_cocafield03.blo", "se_key_cocafield04.blo",
                                   "se_key_cocafield05.blo", "se_key_cocafield06.blo"},
                                  false};
    }
    return std::nullopt;
}

std::vector<std::string> jc_sibling_cgd_specs(std::span<const std::string> loaded_containers) {
    std::vector<std::string> specs;
    specs.reserve(loaded_containers.size());
    for (const std::string &name : loaded_containers) {
        std::string spec = name;
        if (ends_with_ci(spec, ".blo"))
            spec.replace(spec.size() - 4, 4, ".cgd");
        specs.push_back(std::move(spec));
    }
    return specs;
}

std::string jc_mission_world_map_report(const MissionWorldMapReport &report) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    // Scene line: the resolved cover match, or the labelled deterministic
    // fallback (exact reference strings; the fallback note is quoted).
    const std::string source =
        report.fallback ? std::string("deterministic-fallback") : report.match.source;
    out << "mission.scene: scene=" << report.scene << " source=" << source;
    if (report.fallback) {
        out << " fallback=1 note=\"" << report.note << "\"";
    } else {
        out << " distance=" << format_fixed3(report.match.distance)
            << " matched_positions=" << report.match.matched_positions << " fallback=0";
    }
    out << "\n";
    // Terrain line (reference mission.terrain).
    if (report.terrain.valid) {
        const MissionTerrainRect &rect = report.terrain;
        out << "mission.terrain: rect=x" << rect.first_sample_x << ".." << rect.last_sample_x
            << ",z" << rect.first_sample_z << ".." << rect.last_sample_z << " world=("
            << format_fixed3(rect.min_world_x) << "," << format_fixed3(rect.min_world_z) << ")-("
            << format_fixed3(rect.max_world_x) << "," << format_fixed3(rect.max_world_z)
            << ") positions=" << rect.position_count
            << " source=objective/trigger/vehicle-positions\n";
    } else {
        out << "mission.terrain: rect=none\n";
    }
    // Attach line only for mission-scoped attaches (reference prints one per
    // attach block; "extra=none" when the attach requests only .cgd).
    if (report.attach_scoped) {
        out << "mission.scene.attach: mission=" << report.mission_id << " extra=";
        if (report.extra_world_specs.empty()) {
            out << "none";
        } else {
            for (std::size_t i = 0; i < report.extra_world_specs.size(); ++i) {
                if (i != 0)
                    out << ",";
                out << report.extra_world_specs[i];
            }
        }
        out << " cgd=" << (report.include_cgd_placements ? 1 : 0) << "\n";
    }
    // Sibling-.cgd fallback line (reference scene.cgd.fallback).
    if (report.cgd_fallback) {
        out << "scene.cgd.fallback: blo=" << report.scene << " reason=no-lod-references\n";
    }
    return out.str();
}

JCResult<MissionWorldMapReport> jc_map_mission_world(std::string_view mission_id,
                                                     const MissionDefinition &mission,
                                                     std::span<const MissionBloPayload> payloads) {
    if (mission_id.empty()) {
        return JCResult<MissionWorldMapReport>::err(JCError{
            JCErrorCode::invalid_argument, "mission_world_map", 0, "mission id must not be empty"});
    }

    MissionWorldMapReport report;
    report.mission_id = std::string(mission_id);

    // Steps 1 + 6: the same usable position list feeds the terrain rect and
    // the cover query (reference parity: collect_positions -> terrain_rect and
    // nearest_scene).
    const std::vector<MissionVec3> positions = jc_collect_mission_positions(mission);
    report.query_positions = positions.size();
    report.terrain = jc_mission_terrain_rect(positions);

    // Steps 2-3: index the supplied .blo payloads and score the cover rule.
    const MissionSceneIndex index = jc_build_mission_scene_index(payloads);
    report.indexed_points = index.points.size();
    report.indexed_containers = index.indexed_containers;
    report.match = jc_nearest_scene(index, positions);

    // Step 4: the labelled deterministic fallback when unresolved.
    if (report.match.resolved) {
        report.scene = report.match.entry;
    } else {
        report.scene = std::string(kMissionFallbackScene);
        report.fallback = true;
        report.note = std::string(kMissionFallbackNote);
    }

    // Step 5: the mission-scoped attach table (W1.4b).
    if (const std::optional<MissionWorldAttach> attach =
            jc_mission_attach_plan(report.mission_id)) {
        report.attach_scoped = true;
        report.extra_world_specs = attach->extra_world_specs;
        report.include_cgd_placements = attach->include_cgd_placements;
    }

    // Step 5 (A3M19 rule): the sibling-.cgd fallback. When sibling .cgd
    // placement was NOT explicitly requested and no loaded container — the
    // primary scene plus the attach extras, resolved through `payloads` —
    // carries any .lod reference, every loaded container's sibling .cgd is
    // planned (the reference decodes them as attached pseudo-instances; this
    // seam plans the names, the loader resolves and decodes them). The
    // decision is only taken when the primary scene payload is inspectable:
    // the reference's load_world treats a missing primary as fatal, so "no
    // .lod reference" is never claimed from an absent container (a payload
    // that fails to parse contributes no reference, like a skipped extra).
    if (!report.include_cgd_placements && find_payload(payloads, report.scene) != nullptr) {
        std::vector<std::string> loaded{report.scene};
        for (const std::string &extra : report.extra_world_specs) {
            // An extra that does not resolve in the supplied payloads is
            // skipped, never fatal (reference: unresolvable extras are
            // dropped with a warning and never join the .cgd specs).
            if (find_payload(payloads, extra) != nullptr)
                loaded.push_back(extra);
        }
        bool any_lod_reference = false;
        for (const std::string &name : loaded) {
            if (const MissionBloPayload *payload = find_payload(payloads, name)) {
                if (payload_has_lod_reference(*payload)) {
                    any_lod_reference = true;
                    break;
                }
            }
        }
        if (!any_lod_reference) {
            report.cgd_fallback = true;
            report.cgd_specs = jc_sibling_cgd_specs(loaded);
        }
    }

    // Canonical hash over the whole report in a fixed field order (floats as
    // IEEE-754 bit patterns; strings length-prefixed).
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kWorldMapDomain);
    mix_text(hash, report.mission_id);
    mix_u32(hash, report.match.resolved ? 1u : 0u);
    mix_text(hash, report.match.entry);
    mix_float(hash, report.match.distance);
    mix_u64(hash, report.match.matched_positions);
    mix_text(hash, report.match.source);
    mix_u64(hash, report.match.instance_count);
    mix_text(hash, report.scene);
    mix_u32(hash, report.fallback ? 1u : 0u);
    mix_text(hash, report.note);
    mix_u64(hash, report.query_positions);
    mix_u32(hash, report.terrain.valid ? 1u : 0u);
    mix_u32(hash, static_cast<std::uint32_t>(report.terrain.first_sample_x));
    mix_u32(hash, static_cast<std::uint32_t>(report.terrain.first_sample_z));
    mix_u32(hash, static_cast<std::uint32_t>(report.terrain.last_sample_x));
    mix_u32(hash, static_cast<std::uint32_t>(report.terrain.last_sample_z));
    mix_float(hash, report.terrain.min_world_x);
    mix_float(hash, report.terrain.min_world_z);
    mix_float(hash, report.terrain.max_world_x);
    mix_float(hash, report.terrain.max_world_z);
    mix_u64(hash, report.terrain.position_count);
    mix_u64(hash, report.indexed_points);
    mix_u64(hash, report.indexed_containers);
    mix_u32(hash, report.attach_scoped ? 1u : 0u);
    mix_strings(hash, report.extra_world_specs);
    mix_u32(hash, report.include_cgd_placements ? 1u : 0u);
    mix_u32(hash, report.cgd_fallback ? 1u : 0u);
    mix_strings(hash, report.cgd_specs);
    report.canonical_hash = hash;

    return JCResult<MissionWorldMapReport>::ok(std::move(report));
}

} // namespace just_godot
