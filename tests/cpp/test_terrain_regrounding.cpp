// W14.23 (gate `terrain.regrounding_unproven`, docs/known-gaps-plan.md D6):
// the static-placement Y rule, decided from the shipped corpus.
//
// The question: when the world assembler places a static `.blo` instance at
// its authored transform, is the authored Y already the ground contact, or
// does it drift from the terrain and need re-grounding? This test measures
// the residual
//
//     authored translation.y - terrain height at the placement's (x, z)
//
// over every mapped mission scene, using the assembled terrain heightfield
// (jc_build_terrain_plan_from_archive -> the parsed 512x512 GlobalHeights
// grid, sampled through the Drawn slot = kDrawnU16, the u16 model that fits
// authored placements per decision 7.2) and every top-level `.blo` record
// whose `.lod` chain resolves to a parseable `.rbm` (the same resolution the
// world assembler uses). A second residual uses the model's world-space
// minimum Y instead of the record origin, i.e. the bottom of the placed
// bounding box - the actual ground contact of the model.
//
// Road control points (jun<island>.rds, the decoded island road graphs) are
// measured the same way against the same heightfield.
//
// The rule is chosen from the data by choose_static_placement_y_rule: a
// uniform re-grounding is only admissible when a drifting scene is a rigid
// offset (the p05..p95 spread is inside the tolerance band) with no stacked
// placements (instances within 4 m horizontally whose authored Y differs by
// more than the tolerance - multiple floors of one building). A rigid offset
// is what a re-ground can fix; a wide spread is a mixture of ground-based
// placements and attachments (light heads, roof turrets) that a single
// height would destroy, and stacked instances share one (x, z), so
// re-grounding all of them to the one heightfield surface would collapse the
// floors onto each other. No scene is a rigid offset, so the rule stays
// "keep authored" and no switch is invented (docs/playability-plan.md 7.2).
//
// Every number is deterministic; the corpus case self-skips without
// JC_GAME_ROOT.

#include "archive/archive_reader.hpp"
#include "assets/blo_reader.hpp"
#include "assets/lod_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "assets/rds_reader.hpp"
#include "extension/game_bridge.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_world_map.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

// The ground-contact tolerance of the rule: a placement whose authored Y is
// within this distance of the sampled terrain is treated as ground contact.
constexpr float kGroundToleranceMeters = 2.0f;

// Horizontal radius that counts two instances as stacked (same footprint).
constexpr float kStackRadiusMeters = 4.0f;

// The measured Y distribution of one scene (or one road network).
struct ResidualStats {
    std::size_t count = 0;
    float mean = 0.0f;
    float median = 0.0f;
    float p05 = 0.0f;
    float p95 = 0.0f;
    float min = 0.0f;
    float max = 0.0f;
    std::size_t within_tolerance = 0;
    std::string histogram;
};

// Sorts the values (by value) and fills every field; the histogram is 1 m
// buckets from -10..10 with the two tails folded into the end buckets.
ResidualStats summarize(std::vector<float> values) {
    ResidualStats stats;
    if (values.empty()) {
        return stats;
    }
    std::sort(values.begin(), values.end());
    stats.count = values.size();
    double sum = 0.0;
    for (float value : values) {
        sum += value;
    }
    stats.mean = static_cast<float>(sum / static_cast<double>(values.size()));
    stats.median = values[values.size() / 2];
    stats.p05 = values[(values.size() - 1) * 5 / 100];
    stats.p95 = values[(values.size() - 1) * 95 / 100];
    stats.min = values.front();
    stats.max = values.back();
    for (float value : values) {
        if (std::abs(value) <= kGroundToleranceMeters) {
            ++stats.within_tolerance;
        }
    }
    constexpr int kLow = -10;
    constexpr int kHigh = 10;
    std::array<std::size_t, kHigh - kLow + 2> buckets{};
    for (float value : values) {
        int bucket = static_cast<int>(std::floor(value)) - kLow + 1;
        bucket = std::clamp(bucket, 0, static_cast<int>(buckets.size()) - 1);
        ++buckets[static_cast<std::size_t>(bucket)];
    }
    stats.histogram = "[" + std::to_string(buckets.front()) + "]";
    for (int index = 1; index < static_cast<int>(buckets.size()) - 1; ++index) {
        stats.histogram += " " + std::to_string(kLow + index - 1) + ":" +
                           std::to_string(buckets[static_cast<std::size_t>(index)]);
    }
    stats.histogram += " [" + std::to_string(buckets.back()) + "]";
    return stats;
}

// One measured scene: its residual distribution plus the stacking evidence.
struct SceneStats {
    std::string scene;
    std::size_t missions = 0;  // catalog missions mapping to this scene
    std::size_t top_level = 0; // top-level `.blo` records
    std::size_t placed = 0;    // records whose `.lod` chain resolves to an `.rbm`
    std::size_t unsampled = 0; // placed but outside the heightfield span
    ResidualStats origin;
    ResidualStats bottom;
    // Building-sized placements only (world vertical extent >= 5 m): the
    // ground-contact population, separate from small attachments whose
    // origin is a light head or a bench seat, not a base.
    ResidualStats building_origin;
    ResidualStats building_bottom;
    std::size_t stacked = 0; // placements sharing (x, z) within 4 m but Y > tolerance
};

// The pinned rule. keep_authored: the authored transform is final and no
// re-grounding switch exists. reground: a drifting scene without stacking
// evidence would need one.
enum class PlacementYRule : std::uint8_t { keep_authored = 0, reground = 1 };

// A scene needs this many placed instances before it informs the rule.
constexpr std::size_t kMinRuleSample = 8;

// Chooses the rule from the measured scenes. A scene counts as ground contact
// when its median is within tolerance and at least 90% of the placements are.
// A drifting scene argues for re-grounding only when the drift is a rigid
// offset (the p05..p95 spread is inside the tolerance band) and nothing there
// is stacked - re-grounding can fix a uniform shift, but not a mixture:
// a stack means one heightfield sample cannot be the ground of every floor,
// and a wide spread means the population is a mixture of ground-based
// placements and attachments (light heads, roof turrets), not an offset.
PlacementYRule choose_static_placement_y_rule(const std::vector<SceneStats> &scenes) {
    for (const SceneStats &scene : scenes) {
        if (scene.placed < kMinRuleSample) {
            continue;
        }
        const bool ground_contact = std::abs(scene.origin.median) <= kGroundToleranceMeters &&
                                    scene.origin.within_tolerance * 10 >= scene.placed * 9;
        if (ground_contact) {
            continue;
        }
        const float spread = scene.origin.p95 - scene.origin.p05;
        if (spread <= kGroundToleranceMeters && scene.stacked == 0) {
            return PlacementYRule::reground;
        }
    }
    return PlacementYRule::keep_authored;
}

std::string lower_basename(std::string_view name) {
    const std::size_t slash = name.find_last_of("\\/");
    std::string base =
        slash == std::string_view::npos ? std::string(name) : std::string(name.substr(slash + 1));
    for (char &character : base) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return base;
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::string_view tail = text.substr(text.size() - suffix.size());
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        const char a = tail[index] >= 'A' && tail[index] <= 'Z'
                           ? static_cast<char>(tail[index] - 'A' + 'a')
                           : tail[index];
        const char b = suffix[index] >= 'A' && suffix[index] <= 'Z'
                           ? static_cast<char>(suffix[index] - 'A' + 'a')
                           : suffix[index];
        if (a != b) {
            return false;
        }
    }
    return true;
}

using ModelBounds = std::array<std::array<float, 3>, 2>; // min, max

} // namespace

TEST_CASE("corpus: static-placement Y residual distribution pins the keep-authored rule "
          "when JC_GAME_ROOT is set",
          "[mission][corpus][regrounding][W14]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path directory(root);
    if (std::filesystem::exists(directory / "Archives" / "pc.tab")) {
        directory /= "Archives";
    }
    const JCResult<ArchiveReader> reader = ArchiveReader::open_directory(directory);
    REQUIRE(reader.has_value());
    const ArchiveReader &archive = reader.value();

    // One bounded archive walk: every `.blo` payload plus the first-wins
    // `.lod`/`.rbm`/`.cgd` references by basename (the W1.4 index).
    const JCResult<JCWorldArchiveIndex> indexed = jc_build_world_archive_index(archive);
    REQUIRE(indexed.has_value());
    const JCWorldArchiveIndex &index = indexed.value();
    REQUIRE_FALSE(index.blobs.empty());

    // The assembled terrain heightfield: one plan for the whole island (the
    // default rect is invalid = whole grid; the rect only scopes the drawn
    // patch and the chunk enumeration, never the sampled heights). The
    // capsule field is the plan's parsed 512x512 copy; the Drawn slot selects
    // kDrawnU16 (the authored-placement fit of decision 7.2), not the
    // byte-forced Physics slot.
    JCTerrainPlanDesc terrain_desc;
    const JCResult<TerrainWorldPlan> terrain_plan =
        jc_build_terrain_plan_from_archive(archive, terrain_desc);
    if (!terrain_plan.has_value()) {
        INFO(terrain_plan.error().format());
    }
    REQUIRE(terrain_plan.has_value());
    REQUIRE(terrain_plan.value().capsule_field.has_value());
    const TerrainHeightfield &heightfield = *terrain_plan.value().capsule_field;
    REQUIRE(heightfield.samples.size() == kTerrainGridSampleCount);
    REQUIRE(heightfield.origin_x == kTerrainOriginX);
    REQUIRE(heightfield.origin_z == kTerrainOriginZ);
    REQUIRE(heightfield.cell_size == kTerrainCellSize);

    // Every catalog mission maps through W1.2; scenes are de-duplicated
    // (the reference maps most missions to a handful of shared containers).
    // The full jc_map_mission_world rebuilds the .blo scene index per call;
    // the sweep reuses one index and calls the same jc_nearest_scene rule
    // (the A1M1 full-mapping pin lives in test_mission_world_assembly.cpp).
    std::map<std::string, SceneStats> scenes;
    const MissionCatalog catalog = MissionCatalog::shipped();
    std::vector<MissionBloPayload> views;
    views.reserve(index.blobs.size());
    for (const auto &[name, bytes] : index.blobs) {
        views.push_back(MissionBloPayload{name, bytes});
    }
    const MissionSceneIndex scene_index = jc_build_mission_scene_index(views);
    REQUIRE_FALSE(scene_index.points.empty());
    std::size_t mapped_missions = 0;
    std::size_t unresolved_missions = 0;
    for (const std::string &id : catalog.ids()) {
        const JCResult<std::vector<std::uint8_t>> mission_bytes =
            catalog.resolve_mission(id, archive);
        if (!mission_bytes.has_value()) {
            ++unresolved_missions;
            continue;
        }
        const JCResult<MissionDefinition> parsed = jc_parse_mission(mission_bytes.value(), id);
        if (!parsed.has_value()) {
            ++unresolved_missions;
            continue;
        }
        const MissionSceneMatch match =
            jc_nearest_scene(scene_index, jc_collect_mission_positions(parsed.value()));
        if (!match.resolved) {
            ++unresolved_missions;
            continue;
        }
        ++mapped_missions;
        SceneStats &scene = scenes[match.entry];
        scene.scene = match.entry;
        ++scene.missions;
    }
    REQUIRE(scenes.size() > 0);

    // Lazy `.lod` / `.rbm` resolution over the scenes that actually occur.
    std::map<std::string, std::optional<LodFile>> lod_cache;
    std::map<std::string, std::optional<ModelBounds>> bounds_cache;
    const auto read_asset = [&](const JCWorldAssetRef &ref) -> std::vector<std::uint8_t> {
        const JCResult<std::vector<std::uint8_t>> bytes =
            archive.read_entry_bounded(archive.table().records()[ref.record_index], ref.name);
        return bytes.has_value() ? std::move(bytes.value()) : std::vector<std::uint8_t>{};
    };
    const auto lod_for = [&](const std::string &basename) -> const std::optional<LodFile> & {
        std::optional<LodFile> &cached = lod_cache[basename];
        if (cached.has_value()) {
            return cached;
        }
        const auto ref = index.assets.find(basename);
        if (ref == index.assets.end() || !ends_with_ci(basename, ".lod")) {
            return cached;
        }
        const std::vector<std::uint8_t> bytes = read_asset(ref->second);
        const JCResult<LodFile> parsed = jc_parse_lod(bytes, basename);
        if (parsed.has_value()) {
            cached = std::move(parsed.value());
        }
        return cached;
    };
    const auto bounds_for = [&](const std::string &basename) -> const std::optional<ModelBounds> & {
        std::optional<ModelBounds> &cached = bounds_cache[basename];
        if (cached.has_value()) {
            return cached;
        }
        const auto ref = index.assets.find(basename);
        if (ref == index.assets.end() || !ends_with_ci(basename, ".rbm")) {
            return cached;
        }
        const std::vector<std::uint8_t> bytes = read_asset(ref->second);
        const JCResult<RbmModel> parsed = jc_parse_rbm(bytes, basename);
        if (parsed.has_value()) {
            ModelBounds measured{};
            for (int axis = 0; axis < 3; ++axis) {
                measured[0][static_cast<std::size_t>(axis)] =
                    parsed.value().header.bounds.min[axis];
                measured[1][static_cast<std::size_t>(axis)] =
                    parsed.value().header.bounds.max[axis];
            }
            cached = measured;
        }
        return cached;
    };

    std::size_t scene_parse_failures = 0;
    std::vector<std::string> failed_scenes;
    for (auto &[scene_name, scene] : scenes) {
        const std::vector<std::uint8_t> *scene_bytes = nullptr;
        for (const auto &[name, bytes] : index.blobs) {
            if (lower_basename(name) == scene_name) {
                scene_bytes = &bytes;
                break;
            }
        }
        if (scene_bytes == nullptr) {
            ++scene_parse_failures;
            failed_scenes.push_back(scene_name + " (absent from the .blo inventory)");
            continue;
        }
        const JCResult<BloFile> blo = jc_parse_blo(*scene_bytes, scene_name);
        if (!blo.has_value()) {
            ++scene_parse_failures;
            failed_scenes.push_back(scene_name + " (parse: " + blo.error().reason + ")");
            continue;
        }
        struct Placed {
            float x;
            float y;
            float z;
        };
        std::vector<Placed> placed_points;
        std::vector<float> origin_residuals;
        std::vector<float> bottom_residuals;
        std::vector<float> building_origin_residuals;
        std::vector<float> building_bottom_residuals;
        for (const BloRecord &record : blo.value().records) {
            if (record.kind != BloRecordKind::TopLevel) {
                continue;
            }
            ++scene.top_level;
            // The assembler's resolution: the first `.lod` reference whose
            // first non-placeholder level is a parseable `.rbm`.
            std::optional<std::string> model;
            for (const std::string &lod_reference : record.lod_references) {
                const std::optional<LodFile> &lod = lod_for(lower_basename(lod_reference));
                if (!lod.has_value()) {
                    continue;
                }
                for (const LodLevel &level : lod->levels) {
                    if (level.placeholder) {
                        continue;
                    }
                    const std::string rbm = lower_basename(level.reference);
                    if (bounds_for(rbm).has_value()) {
                        model = rbm;
                        break;
                    }
                }
                if (model.has_value()) {
                    break;
                }
            }
            if (!model.has_value()) {
                continue;
            }
            ++scene.placed;
            const ModelBounds &bounds = *bounds_for(*model);
            // World-space minimum Y over the eight local-bound corners
            // (basis is stored row-major: world = basis * local + translation).
            float world_min_y = std::numeric_limits<float>::infinity();
            for (int corner = 0; corner < 8; ++corner) {
                const std::array<float, 3> local{(corner & 1) != 0 ? bounds[1][0] : bounds[0][0],
                                                 (corner & 2) != 0 ? bounds[1][1] : bounds[0][1],
                                                 (corner & 4) != 0 ? bounds[1][2] : bounds[0][2]};
                float y = record.transform.translation[1];
                for (int axis = 0; axis < 3; ++axis) {
                    y += record.transform.basis[1 * 3 + axis] * local[axis];
                }
                world_min_y = std::min(world_min_y, y);
            }
            const float x = record.transform.translation[0];
            const float z = record.transform.translation[2];
            const JCResult<float> ground =
                jc_terrain_sample_bilinear(heightfield, x, z, TerrainSourceSlot::Drawn);
            if (!ground.has_value()) {
                ++scene.unsampled;
                continue;
            }
            origin_residuals.push_back(record.transform.translation[1] - ground.value());
            bottom_residuals.push_back(world_min_y - ground.value());
            // World vertical extent: the local Y extent scaled by the length
            // of the basis image of local Y (column 1 = basis[1],[4],[7]).
            const float column_y = std::sqrt(record.transform.basis[1] * record.transform.basis[1] +
                                             record.transform.basis[4] * record.transform.basis[4] +
                                             record.transform.basis[7] * record.transform.basis[7]);
            const float world_height = std::abs(bounds[1][1] - bounds[0][1]) * column_y;
            if (world_height >= 5.0f) {
                building_origin_residuals.push_back(record.transform.translation[1] -
                                                    ground.value());
                building_bottom_residuals.push_back(world_min_y - ground.value());
            }
            placed_points.push_back(Placed{x, record.transform.translation[1], z});
        }
        scene.origin = summarize(std::move(origin_residuals));
        scene.bottom = summarize(std::move(bottom_residuals));
        scene.building_origin = summarize(std::move(building_origin_residuals));
        scene.building_bottom = summarize(std::move(building_bottom_residuals));

        // Stacking evidence: pairs within 4 m horizontally whose authored Y
        // differs by more than the tolerance. O(n^2) is fine here (a scene
        // has at most a few hundred placed instances).
        std::vector<bool> stacked(placed_points.size(), false);
        for (std::size_t a = 0; a < placed_points.size(); ++a) {
            for (std::size_t b = a + 1; b < placed_points.size(); ++b) {
                const float dx = placed_points[a].x - placed_points[b].x;
                const float dz = placed_points[a].z - placed_points[b].z;
                const float dy = placed_points[a].y - placed_points[b].y;
                if (dx * dx + dz * dz <= kStackRadiusMeters * kStackRadiusMeters &&
                    std::abs(dy) > kGroundToleranceMeters) {
                    stacked[a] = true;
                    stacked[b] = true;
                }
            }
        }
        scene.stacked = static_cast<std::size_t>(std::count(stacked.begin(), stacked.end(), true));
    }

    // Road control points against the same heightfield (every decoded island
    // network, parsed once by basename).
    struct RoadStats {
        std::string name;
        ResidualStats residual;
    };
    std::vector<RoadStats> roads;
    std::map<std::string, bool> road_seen;
    for (const PcTabRecord &record : archive.table().records()) {
        const JCResult<std::vector<SarcEntry>> entries = archive.list_sarc(record);
        if (!entries.has_value()) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            const std::string base = lower_basename(entry.name);
            if (base.rfind("jun", 0) != 0 || !ends_with_ci(base, ".rds") || road_seen[base]) {
                continue;
            }
            road_seen[base] = true;
            const JCResult<std::vector<std::uint8_t>> bytes =
                archive.read_entry_bounded(record, entry.name);
            if (!bytes.has_value()) {
                continue;
            }
            const JCResult<RdsFile> parsed = jc_parse_rds_file(bytes.value(), entry.name);
            if (!parsed.has_value()) {
                continue;
            }
            std::vector<float> residuals;
            for (const RdsSpline &spline : parsed.value().splines) {
                for (const RdsPoint &point : spline.points) {
                    const JCResult<float> ground = jc_terrain_sample_bilinear(
                        heightfield, point.x, point.z, TerrainSourceSlot::Drawn);
                    if (ground.has_value()) {
                        residuals.push_back(point.y - ground.value());
                    }
                }
            }
            roads.push_back(RoadStats{base, summarize(std::move(residuals))});
        }
    }

    // --- the measured distribution (printed, then pinned) -------------------
    std::vector<SceneStats> ordered;
    ordered.reserve(scenes.size());
    for (const auto &[name, scene] : scenes) {
        ordered.push_back(scene);
    }
    std::size_t total_placed = 0;
    std::size_t total_within = 0;
    std::size_t total_buildings = 0;
    std::size_t total_buildings_within = 0;
    std::size_t ground_contact_scenes = 0;
    std::size_t stacked_scenes = 0;
    std::size_t stacked_instances = 0;
    std::size_t empty_scenes = 0;
    for (const SceneStats &scene : ordered) {
        total_placed += scene.placed;
        total_within += scene.origin.within_tolerance;
        total_buildings += scene.building_origin.count;
        total_buildings_within += scene.building_origin.within_tolerance;
        if (scene.placed != 0 && std::abs(scene.origin.median) <= kGroundToleranceMeters &&
            scene.origin.within_tolerance * 10 >= scene.placed * 9) {
            ++ground_contact_scenes;
        }
        if (scene.stacked != 0) {
            ++stacked_scenes;
            stacked_instances += scene.stacked;
        }
        if (scene.placed == 0) {
            ++empty_scenes;
            continue;
        }
        WARN(scene.scene << " missions=" << scene.missions << " top=" << scene.top_level
                         << " placed=" << scene.placed << " unsampled=" << scene.unsampled
                         << " stacked=" << scene.stacked);
        WARN(scene.scene << " origin n=" << scene.origin.count << " median=" << scene.origin.median
                         << " mean=" << scene.origin.mean
                         << " within2=" << scene.origin.within_tolerance);
        WARN(scene.scene << " origin p05=" << scene.origin.p05 << " p95=" << scene.origin.p95
                         << " min=" << scene.origin.min << " max=" << scene.origin.max);
        WARN(scene.scene << " origin hist " << scene.origin.histogram);
        WARN(scene.scene << " bottom n=" << scene.bottom.count << " median=" << scene.bottom.median
                         << " within2=" << scene.bottom.within_tolerance);
        WARN(scene.scene << " building n=" << scene.building_origin.count
                         << " median=" << scene.building_origin.median
                         << " within2=" << scene.building_origin.within_tolerance
                         << " bottom-median=" << scene.building_bottom.median
                         << " bottom-within2=" << scene.building_bottom.within_tolerance);
    }
    WARN("empty_scenes=" << empty_scenes);
    for (const std::string &failed : failed_scenes) {
        WARN("unmeasured scene " << failed);
    }
    WARN("scenes=" << ordered.size() << " parse_failures=" << scene_parse_failures
                   << " mapped_missions=" << mapped_missions
                   << " unresolved_missions=" << unresolved_missions);
    WARN("placements=" << total_placed << " within2=" << total_within);
    WARN("buildings=" << total_buildings << " within2=" << total_buildings_within);
    WARN("ground_contact_scenes=" << ground_contact_scenes << " stacked_scenes=" << stacked_scenes
                                  << " stacked_instances=" << stacked_instances);
    std::size_t road_points = 0;
    std::size_t road_within = 0;
    std::vector<float> road_medians;
    for (const RoadStats &road : roads) {
        road_points += road.residual.count;
        road_within += road.residual.within_tolerance;
        road_medians.push_back(road.residual.median);
        WARN("road " << road.name << " n=" << road.residual.count
                     << " median=" << road.residual.median << " mean=" << road.residual.mean
                     << " p05=" << road.residual.p05 << " p95=" << road.residual.p95
                     << " within2=" << road.residual.within_tolerance);
    }
    std::sort(road_medians.begin(), road_medians.end());
    const float road_median_of_medians =
        road_medians.empty() ? 0.0f : road_medians[road_medians.size() / 2];
    WARN("road networks=" << roads.size() << " points=" << road_points << " within2=" << road_within
                          << " median_of_medians=" << road_median_of_medians);

    // --- pins: the chosen rule and the distribution that proves it ---------
    //
    // The rule is "keep authored": every scene with enough placements is
    // either ground contact within the 2 m tolerance or a wide mixture
    // (attachments and stacked floors), never a rigid offset a re-ground
    // could fix. The pins below freeze the measured distribution; a corpus
    // change that moves it fails here instead of silently changing the rule.
    REQUIRE(choose_static_placement_y_rule(ordered) == PlacementYRule::keep_authored);
    REQUIRE(scenes.size() == 39);
    REQUIRE(mapped_missions == 42);
    REQUIRE(unresolved_missions == 159);
    REQUIRE(scene_parse_failures == 18);
    REQUIRE(total_placed == 743);
    REQUIRE(total_within == 408);
    REQUIRE(total_buildings == 99);
    REQUIRE(total_buildings_within == 63);
    REQUIRE(ground_contact_scenes == 5);
    REQUIRE(stacked_scenes == 1);
    REQUIRE(stacked_instances == 26);
    REQUIRE(roads.size() == 31);
    REQUIRE(road_points == 28365);
    REQUIRE(road_within == 22564);
    REQUIRE(std::abs(road_median_of_medians) <= 1.0f);

    const auto find_scene = [&scenes](std::string_view name) -> const SceneStats & {
        const auto it = scenes.find(std::string(name));
        REQUIRE(it != scenes.end());
        return it->second;
    };
    // The reference beach scene: authored Y is the ground contact for every
    // placed instance (tolerance distribution: all 56 within 2 m, median
    // -0.21 m, extremes -1.40..+0.94 m).
    {
        const SceneStats &scene = find_scene("st_sea_puertoprimobeach.blo");
        REQUIRE(scene.placed == 56);
        REQUIRE(scene.origin.within_tolerance == 56);
        REQUIRE(scene.origin.median == Catch::Approx(-0.212158f).margin(0.001f));
        REQUIRE(scene.origin.p05 == Catch::Approx(-1.19901f).margin(0.001f));
        REQUIRE(scene.origin.p95 == Catch::Approx(0.833054f).margin(0.001f));
        REQUIRE(scene.origin.min >= -1.5f);
        REQUIRE(scene.origin.max <= 1.0f);
    }
    // The airport scene: the same tight ground contact at a second site.
    {
        const SceneStats &scene = find_scene("na_key_montalbanairport.blo");
        REQUIRE(scene.placed == 136);
        REQUIRE(scene.origin.within_tolerance == 136);
        REQUIRE(scene.origin.median == Catch::Approx(-0.00196075f).margin(0.001f));
    }
    // A military base with a ground-contact median and a bounded tail.
    {
        const SceneStats &scene = find_scene("ec_cou_militarybase.blo");
        REQUIRE(scene.placed == 18);
        REQUIRE(scene.origin.within_tolerance == 13);
        REQUIRE(scene.origin.median == Catch::Approx(0.0538406f).margin(0.001f));
    }
    // The gorge interior: the authored Y is below the sampled rim height and
    // stacked instances put multiple floors at one (x, z) - re-grounding
    // would lift them onto the rim and collapse the floors.
    {
        const SceneStats &scene = find_scene("se_gunrunners_gorge.blo");
        REQUIRE(scene.placed == 81);
        REQUIRE(scene.origin.within_tolerance == 21);
        REQUIRE(scene.origin.median == Catch::Approx(-15.5755f).margin(0.001f));
        REQUIRE(scene.stacked == 26);
    }
    // The fortress: mixed floors, not a rigid offset.
    {
        const SceneStats &scene = find_scene("a1m2_mission.blo");
        REQUIRE(scene.placed == 29);
        REQUIRE(scene.origin.median == Catch::Approx(7.61218f).margin(0.001f));
    }
    // The broadcast centre: turrets and the jumbotron mounted on the roof.
    {
        const SceneStats &scene = find_scene("we_cou_broadcastcentre.blo");
        REQUIRE(scene.placed == 6);
        REQUIRE(scene.origin.within_tolerance == 0);
        REQUIRE(scene.origin.median == Catch::Approx(14.0263f).margin(0.001f));
    }
    // Street furniture: the +10 m mode is light heads and halos, not a
    // building base offset.
    {
        const SceneStats &scene = find_scene("ca_cit_paradisobay_streets1.blo");
        REQUIRE(scene.placed == 28);
        REQUIRE(scene.origin.median == Catch::Approx(10.4631f).margin(0.001f));
    }
}
