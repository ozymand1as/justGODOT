// W14.22 (gate `navigation.interior_ceiling`, docs/known-gaps-plan.md D5):
// the interior evidence sweep over the shipped installation.
//
// Question: do shipped missions place objectives/triggers (and the other
// world positions the reference collects: vehicle/agent spawns, weapon
// objects) inside building footprints? The test assembles every placed
// instance's oriented bounding box from the decoded data and tests each
// mission position against it:
//
//  - footprint: one top-level `.blo` record (or `.cgd` placement) whose
//    `.lod` chain resolves to a parseable `.rbm`; local extents are the
//    RBMDL header bounds, the world box is basis * local + translation.
//  - horizontal containment: the point, transformed into the instance's
//    local space, lies within the authored X/Z bounds (0.05 m tolerance).
//  - vertical classification: `inside` = Y within the authored bounds,
//    `band` = within 2 m of them, `below`/`above` = further below/above.
//    A flat record (height < 1.5 m: ground planes, decals) is not a
//    building volume and is rejected; implausible extents (> 1000 m) too.
//  - `.spg` graphs are censused separately: Y is clustered with a 3 m gap
//    and a level needs at least 5 nodes, so a multi-storey interior graph
//    shows more than one level.
//
// Positions come from `jc_collect_mission_positions` (the same fixed
// reference order the mission->world mapping uses). Every number is
// deterministic; the corpus case self-skips without JC_GAME_ROOT.

#include "archive/archive_reader.hpp"
#include "assets/ai_graph_reader.hpp"
#include "assets/blo_reader.hpp"
#include "assets/lod_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "extension/game_bridge.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

constexpr float kHorizontalTolerance = 0.05f;
constexpr float kVerticalBand = 2.0f;
constexpr float kMinBuildingHeight = 1.5f;
constexpr float kMaxFootprintExtent = 1000.0f;
constexpr float kGridCell = 32.0f;
constexpr float kSpgLevelGap = 3.0f;
constexpr std::size_t kSpgLevelMinNodes = 5;

using Vec3 = std::array<float, 3>;
using Mat3 = std::array<float, 9>; // row-major

bool finite_vec(const Vec3 &value) {
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size())
        return false;
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        const auto lower = [](char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        };
        if (lower(text[offset + index]) != lower(suffix[index]))
            return false;
    }
    return true;
}

std::string path_base(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

Vec3 mul(const Mat3 &matrix, const Vec3 &vector) {
    return {matrix[0] * vector[0] + matrix[1] * vector[1] + matrix[2] * vector[2],
            matrix[3] * vector[0] + matrix[4] * vector[1] + matrix[5] * vector[2],
            matrix[6] * vector[0] + matrix[7] * vector[1] + matrix[8] * vector[2]};
}

bool invert3(const Mat3 &matrix, Mat3 &inverse) {
    const double a = matrix[0];
    const double b = matrix[1];
    const double c = matrix[2];
    const double d = matrix[3];
    const double e = matrix[4];
    const double f = matrix[5];
    const double g = matrix[6];
    const double h = matrix[7];
    const double i = matrix[8];
    const double determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-9)
        return false;
    const double scale = 1.0 / determinant;
    inverse = {
        static_cast<float>((e * i - f * h) * scale), static_cast<float>((c * h - b * i) * scale),
        static_cast<float>((b * f - c * e) * scale), static_cast<float>((f * g - d * i) * scale),
        static_cast<float>((a * i - c * g) * scale), static_cast<float>((c * d - a * f) * scale),
        static_cast<float>((d * h - e * g) * scale), static_cast<float>((b * g - a * h) * scale),
        static_cast<float>((a * e - b * d) * scale)};
    return true;
}

struct LocalBounds {
    Vec3 min{};
    Vec3 max{};
};

struct Footprint {
    Mat3 basis{};
    Mat3 inverse{};
    Vec3 translation{};
    LocalBounds bounds{};
    Vec3 world_min{};
    Vec3 world_max{};
    std::string scene;
    std::string model;
};

enum class Hit : std::uint8_t { None = 0, Above, Below, Band, Inside };

Hit classify(const Footprint &footprint, const Vec3 &point) {
    const Vec3 local = mul(footprint.inverse, {point[0] - footprint.translation[0],
                                               point[1] - footprint.translation[1],
                                               point[2] - footprint.translation[2]});
    if (!finite_vec(local))
        return Hit::None;
    if (local[0] < footprint.bounds.min[0] - kHorizontalTolerance ||
        local[0] > footprint.bounds.max[0] + kHorizontalTolerance ||
        local[2] < footprint.bounds.min[2] - kHorizontalTolerance ||
        local[2] > footprint.bounds.max[2] + kHorizontalTolerance)
        return Hit::None;
    if (local[1] >= footprint.bounds.min[1] && local[1] <= footprint.bounds.max[1])
        return Hit::Inside;
    if (local[1] > footprint.bounds.max[1]) {
        return local[1] <= footprint.bounds.max[1] + kVerticalBand ? Hit::Band : Hit::Above;
    }
    return local[1] >= footprint.bounds.min[1] - kVerticalBand ? Hit::Band : Hit::Below;
}

// Uniform XZ grid over footprint world AABBs: a footprint is inserted in every
// cell its AABB overlaps, so a point only has to visit its own cell.
struct FootprintGrid {
    std::map<std::pair<int, int>, std::vector<std::uint32_t>> cells;
    std::vector<Footprint> footprints;

    static int cell_of(float value) { return static_cast<int>(std::floor(value / kGridCell)); }

    void add(Footprint footprint) {
        const int min_x = cell_of(footprint.world_min[0]);
        const int max_x = cell_of(footprint.world_max[0]);
        const int min_z = cell_of(footprint.world_min[2]);
        const int max_z = cell_of(footprint.world_max[2]);
        const std::uint32_t index = static_cast<std::uint32_t>(footprints.size());
        footprints.push_back(std::move(footprint));
        for (int x = min_x; x <= max_x; ++x) {
            for (int z = min_z; z <= max_z; ++z) {
                cells[{x, z}].push_back(index);
            }
        }
    }

    std::span<const std::uint32_t> candidates(float x, float z) const {
        const auto it = cells.find({cell_of(x), cell_of(z)});
        if (it == cells.end())
            return {};
        return it->second;
    }
};

// First parseable `.rbm` of a `.lod` descriptor (the world assembler's level
// order; the mesh-surface filter lives in the Godot-facing planner and is not
// repeated here). Empty when no level resolves.
std::optional<std::string>
first_rbm_basename(const LodFile &lod,
                   const std::map<std::string, std::optional<LocalBounds>> &rbm_bounds) {
    for (const LodLevel &level : lod.levels) {
        if (level.placeholder)
            continue;
        const std::string basename = ascii_lower(path_base(level.reference));
        const auto found = rbm_bounds.find(basename);
        if (found != rbm_bounds.end() && found->second.has_value())
            return basename;
    }
    return std::nullopt;
}

struct SpgInfo {
    std::string name;
    std::size_t nodes = 0;
    float min_y = 0.0f;
    float max_y = 0.0f;
    std::size_t levels = 0;
    float min_x = 0.0f;
    float max_x = 0.0f;
    float min_z = 0.0f;
    float max_z = 0.0f;
};

std::size_t count_levels(const std::vector<JcAiGraphNode> &nodes) {
    std::vector<float> ys;
    ys.reserve(nodes.size());
    for (const JcAiGraphNode &node : nodes)
        ys.push_back(node.position.y);
    std::sort(ys.begin(), ys.end());
    std::size_t levels = 0;
    std::size_t begin = 0;
    for (std::size_t index = 1; index <= ys.size(); ++index) {
        const bool split = index == ys.size() || ys[index] - ys[index - 1] > kSpgLevelGap;
        if (split) {
            if (index - begin >= kSpgLevelMinNodes)
                ++levels;
            begin = index;
        }
    }
    return levels;
}

std::uint64_t fnv1a(std::uint64_t hash, std::string_view text) {
    for (const char c : text) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

} // namespace

TEST_CASE("corpus: shipped mission positions inside building footprints when JC_GAME_ROOT is set",
          "[mission][interior][corpus][W14]") {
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
    const std::span<const PcTabRecord> records = reader.value().table().records();

    // One bounded archive walk: `.blo` payloads + first-wins `.lod`/`.rbm`/
    // `.cgd` references (the W1.4 index), then a table-only pass for `.spg`.
    const JCResult<JCWorldArchiveIndex> indexed = jc_build_world_archive_index(reader.value());
    REQUIRE(indexed.has_value());
    const JCWorldArchiveIndex &index = indexed.value();
    REQUIRE_FALSE(index.blobs.empty());
    REQUIRE_FALSE(index.assets.empty());

    std::vector<JCWorldAssetRef> spg_refs;
    for (std::size_t record_index = 0; record_index < records.size(); ++record_index) {
        const JCResult<std::vector<SarcEntry>> entries =
            reader.value().list_sarc(records[record_index]);
        if (!entries.has_value())
            continue;
        for (const SarcEntry &entry : entries.value()) {
            if (ends_with_ci(entry.name, ".spg")) {
                spg_refs.push_back(
                    JCWorldAssetRef{record_index, entry.name, entry.offset, entry.size});
            }
        }
    }

    const auto read_asset = [&](const JCWorldAssetRef &ref) -> std::vector<std::uint8_t> {
        const JCResult<std::vector<std::uint8_t>> bytes =
            reader.value().read_entry_bounded(records[ref.record_index], ref.name);
        return bytes.has_value() ? std::move(bytes.value()) : std::vector<std::uint8_t>{};
    };

    // `.rbm` local bounds, parsed once per basename.
    std::map<std::string, std::optional<LocalBounds>> rbm_bounds;
    std::size_t rbm_parsed = 0;
    std::size_t rbm_failed = 0;
    for (const auto &[basename, ref] : index.assets) {
        if (!ends_with_ci(basename, ".rbm"))
            continue;
        const std::vector<std::uint8_t> bytes = read_asset(ref);
        if (bytes.empty()) {
            rbm_bounds[basename] = std::nullopt;
            ++rbm_failed;
            continue;
        }
        const JCResult<RbmModel> parsed = jc_parse_rbm(bytes, basename);
        if (!parsed.has_value() || !finite_vec(parsed.value().header.bounds.min) ||
            !finite_vec(parsed.value().header.bounds.max)) {
            rbm_bounds[basename] = std::nullopt;
            ++rbm_failed;
            continue;
        }
        ++rbm_parsed;
        rbm_bounds[basename] = LocalBounds{
            Vec3{parsed.value().header.bounds.min[0], parsed.value().header.bounds.min[1],
                 parsed.value().header.bounds.min[2]},
            Vec3{parsed.value().header.bounds.max[0], parsed.value().header.bounds.max[1],
                 parsed.value().header.bounds.max[2]}};
    }

    // `.lod` descriptors, parsed once per basename.
    std::map<std::string, std::optional<LodFile>> lod_files;
    std::size_t lod_parsed = 0;
    std::size_t lod_failed = 0;
    for (const auto &[basename, ref] : index.assets) {
        if (!ends_with_ci(basename, ".lod"))
            continue;
        const std::vector<std::uint8_t> bytes = read_asset(ref);
        if (bytes.empty()) {
            lod_files[basename] = std::nullopt;
            ++lod_failed;
            continue;
        }
        const JCResult<LodFile> parsed = jc_parse_lod(bytes, basename);
        if (parsed.has_value()) {
            ++lod_parsed;
            lod_files[basename] = std::move(parsed.value());
        } else {
            ++lod_failed;
            lod_files[basename] = std::nullopt;
        }
    }

    FootprintGrid grid;
    std::size_t blo_scenes = 0;
    std::size_t blo_records = 0;
    std::size_t blo_parse_failures = 0;
    std::size_t empty_blobs = 0;
    std::size_t top_level_records = 0;
    std::size_t no_lod = 0;
    std::size_t unresolved_lod = 0;
    std::size_t rejected_flat = 0;
    std::size_t rejected_extent = 0;
    std::size_t rejected_invertible = 0;
    std::set<std::string> models;

    const auto add_footprint = [&](const Mat3 &basis, const Vec3 &translation,
                                   const LocalBounds &bounds, const std::string &scene,
                                   const std::string &model) {
        const Vec3 extent{std::abs(bounds.max[0] - bounds.min[0]),
                          std::abs(bounds.max[1] - bounds.min[1]),
                          std::abs(bounds.max[2] - bounds.min[2])};
        if (extent[1] < kMinBuildingHeight || !std::isfinite(extent[1])) {
            ++rejected_flat;
            return;
        }
        if (extent[0] > kMaxFootprintExtent || extent[1] > kMaxFootprintExtent ||
            extent[2] > kMaxFootprintExtent) {
            ++rejected_extent;
            return;
        }
        Footprint footprint;
        footprint.basis = basis;
        if (!invert3(basis, footprint.inverse)) {
            ++rejected_invertible;
            return;
        }
        footprint.translation = translation;
        footprint.bounds = bounds;
        footprint.scene = scene;
        footprint.model = model;
        footprint.world_min = {std::numeric_limits<float>::infinity(),
                               std::numeric_limits<float>::infinity(),
                               std::numeric_limits<float>::infinity()};
        footprint.world_max = {-std::numeric_limits<float>::infinity(),
                               -std::numeric_limits<float>::infinity(),
                               -std::numeric_limits<float>::infinity()};
        for (int corner = 0; corner < 8; ++corner) {
            const Vec3 local{(corner & 1) != 0 ? bounds.max[0] : bounds.min[0],
                             (corner & 2) != 0 ? bounds.max[1] : bounds.min[1],
                             (corner & 4) != 0 ? bounds.max[2] : bounds.min[2]};
            const Vec3 world = mul(basis, local);
            for (int axis = 0; axis < 3; ++axis) {
                const float value = world[axis] + translation[axis];
                footprint.world_min[axis] = std::min(footprint.world_min[axis], value);
                footprint.world_max[axis] = std::max(footprint.world_max[axis], value);
            }
        }
        if (!finite_vec(footprint.world_min) || !finite_vec(footprint.world_max))
            return;
        models.insert(model);
        grid.add(std::move(footprint));
    };

    for (const auto &[name, bytes] : index.blobs) {
        if (bytes.empty()) {
            ++empty_blobs;
            continue;
        }
        const JCResult<BloFile> blo = jc_parse_blo(bytes, name);
        if (!blo.has_value()) {
            ++blo_parse_failures;
            continue;
        }
        ++blo_scenes;
        blo_records += blo.value().records.size();
        for (const BloRecord &record : blo.value().records) {
            if (record.kind != BloRecordKind::TopLevel)
                continue;
            ++top_level_records;
            if (record.lod_references.empty()) {
                ++no_lod;
                continue;
            }
            bool placed = false;
            for (const std::string &lod_reference : record.lod_references) {
                const std::string lod_basename = ascii_lower(path_base(lod_reference));
                const auto lod_it = lod_files.find(lod_basename);
                if (lod_it == lod_files.end() || !lod_it->second.has_value())
                    continue;
                const std::optional<std::string> rbm =
                    first_rbm_basename(lod_it->second.value(), rbm_bounds);
                if (!rbm.has_value())
                    continue;
                const auto bounds_it = rbm_bounds.find(*rbm);
                if (bounds_it == rbm_bounds.end() || !bounds_it->second.has_value())
                    continue;
                add_footprint(record.transform.basis, record.transform.translation,
                              bounds_it->second.value(), name, *rbm);
                placed = true;
                break;
            }
            if (!placed)
                ++unresolved_lod;
        }
    }

    // `.cgd` placements (the sibling-cgd fallback and the attach-table worlds):
    // one OBB per transform with an in-range lod index whose `.lod` resolves.
    std::size_t cgd_files = 0;
    std::size_t cgd_placements = 0;
    for (const auto &[basename, ref] : index.assets) {
        if (!ends_with_ci(basename, ".cgd"))
            continue;
        const std::vector<std::uint8_t> bytes = read_asset(ref);
        if (bytes.empty())
            continue;
        const JCResult<CgdFile> parsed = jc_parse_cgd(bytes, basename);
        if (!parsed.has_value())
            continue;
        ++cgd_files;
        const CgdFile &cgd = parsed.value();
        for (std::size_t transform_index = 0; transform_index < cgd.transforms.size();
             ++transform_index) {
            if (transform_index >= cgd.lod_indices.size())
                continue;
            const std::size_t lod_index = cgd.lod_indices[transform_index];
            if (lod_index >= cgd.lod_strings.size())
                continue;
            const std::string lod_basename = ascii_lower(path_base(cgd.lod_strings[lod_index]));
            const auto lod_it = lod_files.find(lod_basename);
            if (lod_it == lod_files.end() || !lod_it->second.has_value())
                continue;
            const std::optional<std::string> rbm =
                first_rbm_basename(lod_it->second.value(), rbm_bounds);
            if (!rbm.has_value())
                continue;
            const auto bounds_it = rbm_bounds.find(*rbm);
            if (bounds_it == rbm_bounds.end() || !bounds_it->second.has_value())
                continue;
            const std::array<float, 16> &m = cgd.transforms[transform_index].matrix;
            // Row-vector stored matrix: world = local * M, so the row-major
            // column-vector basis is M's transpose (world_assembler's rule).
            const Mat3 basis{m[0], m[4], m[8], m[1], m[5], m[9], m[2], m[6], m[10]};
            const Vec3 translation{m[12], m[13], m[14]};
            add_footprint(basis, translation, bounds_it->second.value(), basename, *rbm);
            ++cgd_placements;
        }
    }

    REQUIRE_FALSE(grid.footprints.empty());

    // `.spg` graphs: Y levels (3 m gap, >= 5 nodes per level).
    std::vector<SpgInfo> spg_graphs;
    for (const JCWorldAssetRef &ref : spg_refs) {
        const std::vector<std::uint8_t> bytes = read_asset(ref);
        if (bytes.empty())
            continue;
        const JCResult<JcAiGraph> parsed = jc_parse_ai_graph(bytes, ref.name);
        if (!parsed.has_value() || parsed.value().nodes.empty())
            continue;
        SpgInfo info;
        info.name = path_base(ref.name);
        info.nodes = parsed.value().nodes.size();
        info.min_y = std::numeric_limits<float>::infinity();
        info.max_y = -std::numeric_limits<float>::infinity();
        info.min_x = std::numeric_limits<float>::infinity();
        info.max_x = -std::numeric_limits<float>::infinity();
        info.min_z = std::numeric_limits<float>::infinity();
        info.max_z = -std::numeric_limits<float>::infinity();
        for (const JcAiGraphNode &node : parsed.value().nodes) {
            info.min_y = std::min(info.min_y, node.position.y);
            info.max_y = std::max(info.max_y, node.position.y);
            info.min_x = std::min(info.min_x, node.position.x);
            info.max_x = std::max(info.max_x, node.position.x);
            info.min_z = std::min(info.min_z, node.position.z);
            info.max_z = std::max(info.max_z, node.position.z);
        }
        info.levels = count_levels(parsed.value().nodes);
        spg_graphs.push_back(std::move(info));
    }

    // Objective and trigger positions only (the card's question): keyed
    // CObjective markers, CTrigger volume centres, CDistanceTrigger and
    // CTeleport positions. Spawn points are deliberately excluded here so a
    // vehicle spawn inside its own vehicle model is not interior evidence.
    const auto collect_objective_trigger_positions = [](const MissionDefinition &mission) {
        std::vector<std::pair<MissionVec3, std::string>> positions;
        for (const MissionObject &object : mission.objects) {
            if (!object.class_name.has_value())
                continue;
            const std::string &class_name = *object.class_name;
            if (class_name == "CObjective") {
                if (!object.objective.has_value() || !object.objective->objective_key.has_value() ||
                    object.objective->objective_key->empty() || !object.marker.has_value())
                    continue;
                positions.emplace_back(*object.marker, "obj");
            } else if (class_name == "CTrigger" || class_name == "CDistanceTrigger") {
                if (object.transform.has_value())
                    positions.emplace_back(object.transform->position, "trig");
            } else if (class_name == "CTeleport") {
                if (object.teleport.has_value() && object.teleport->has_transform)
                    positions.emplace_back(object.teleport->position, "trig");
            }
        }
        return positions;
    };

    struct MissionEvidence {
        std::string id;
        std::size_t objective_positions = 0;
        std::size_t objective_inside = 0;
        std::size_t trigger_positions = 0;
        std::size_t trigger_inside = 0;
        std::size_t inside = 0;
        std::size_t band = 0;
        std::size_t below = 0;
        std::size_t above = 0;
        std::size_t horizontal = 0;
        std::size_t spg_levels = 0;
        std::set<std::string> hit_models;
        std::vector<std::string> samples;
    };
    const MissionCatalog catalog = MissionCatalog::shipped();
    std::vector<MissionEvidence> evidence;
    evidence.reserve(jc_shipped_missions().size());
    std::size_t total_positions = 0;
    std::size_t total_inside = 0;
    std::size_t total_band = 0;
    std::size_t total_below = 0;
    std::size_t total_above = 0;
    std::size_t total_horizontal = 0;
    std::size_t total_objective_inside = 0;
    std::size_t total_trigger_inside = 0;
    std::size_t missions_with_inside = 0;
    std::size_t missions_with_horizontal = 0;

    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        const JCResult<std::vector<std::uint8_t>> bytes =
            catalog.resolve_mission(record.id, reader.value());
        REQUIRE(bytes.has_value());
        const JCResult<MissionDefinition> parsed =
            jc_parse_mission(bytes.value(), record.archive_name);
        if (!parsed.has_value()) {
            INFO("parse failed for " << record.id << ": " << parsed.error().format());
        }
        REQUIRE(parsed.has_value());
        const std::vector<std::pair<MissionVec3, std::string>> positions =
            collect_objective_trigger_positions(parsed.value());

        MissionEvidence row;
        row.id = record.id;
        total_positions += positions.size();
        std::vector<MissionVec3> raw_positions;
        raw_positions.reserve(positions.size());
        for (const auto &[position, kind] : positions) {
            raw_positions.push_back(position);
            if (kind == "obj")
                ++row.objective_positions;
            else
                ++row.trigger_positions;
            const Vec3 point{position.x, position.y, position.z};
            Hit best = Hit::None;
            const Footprint *best_footprint = nullptr;
            for (const std::uint32_t candidate : grid.candidates(point[0], point[2])) {
                const Footprint &footprint = grid.footprints[candidate];
                const Hit hit = classify(footprint, point);
                if (static_cast<int>(hit) > static_cast<int>(best)) {
                    best = hit;
                    best_footprint = &footprint;
                }
            }
            switch (best) {
            case Hit::Inside:
                ++row.inside;
                if (kind == "obj")
                    ++row.objective_inside;
                else
                    ++row.trigger_inside;
                ++row.horizontal;
                break;
            case Hit::Band:
                ++row.band;
                ++row.horizontal;
                break;
            case Hit::Below:
                ++row.below;
                ++row.horizontal;
                break;
            case Hit::Above:
                ++row.above;
                ++row.horizontal;
                break;
            case Hit::None:
                break;
            }
            if (best_footprint != nullptr &&
                (best == Hit::Inside || best == Hit::Band || best == Hit::Below)) {
                row.hit_models.insert(best_footprint->model);
                if (best == Hit::Inside && row.samples.size() < 3) {
                    row.samples.push_back(kind + ":" + best_footprint->scene + "/" +
                                          best_footprint->model);
                }
            }
        }

        // Touched `.spg` graphs (XZ bbox + 50 m): the maximum Y-level count.
        for (const SpgInfo &graph : spg_graphs) {
            for (const MissionVec3 &position : raw_positions) {
                if (position.x >= graph.min_x - 50.0f && position.x <= graph.max_x + 50.0f &&
                    position.z >= graph.min_z - 50.0f && position.z <= graph.max_z + 50.0f) {
                    row.spg_levels = std::max(row.spg_levels, graph.levels);
                    break;
                }
            }
        }

        if (row.inside > 0)
            ++missions_with_inside;
        if (row.horizontal > 0)
            ++missions_with_horizontal;
        total_inside += row.inside;
        total_band += row.band;
        total_below += row.below;
        total_above += row.above;
        total_horizontal += row.horizontal;
        total_objective_inside += row.objective_inside;
        total_trigger_inside += row.trigger_inside;
        std::printf("interior %-20s obj=%2zu/%-2zu trig=%2zu/%-2zu inside=%2zu band=%2zu "
                    "below=%2zu above=%2zu spg=%zu",
                    row.id.c_str(), row.objective_inside, row.objective_positions,
                    row.trigger_inside, row.trigger_positions, row.inside, row.band, row.below,
                    row.above, row.spg_levels);
        std::size_t printed = 0;
        for (const std::string &sample : row.samples) {
            if (printed == 2)
                break;
            std::printf("%s%s", printed == 0 ? " hit=" : ",", sample.c_str());
            ++printed;
        }
        std::printf("\n");
        evidence.push_back(std::move(row));
    }

    // Aggregate hash over every printed count and the sorted hit-model set.
    std::string summary;
    for (const MissionEvidence &row : evidence) {
        summary += row.id + ":" + std::to_string(row.objective_positions) + ":" +
                   std::to_string(row.objective_inside) + ":" +
                   std::to_string(row.trigger_positions) + ":" +
                   std::to_string(row.trigger_inside) + ":" + std::to_string(row.band) + ":" +
                   std::to_string(row.below) + ":" + std::to_string(row.above) + ":" +
                   std::to_string(row.spg_levels) + ";";
        for (const std::string &model : row.hit_models)
            summary += model + ",";
        summary += "\n";
    }
    const std::uint64_t evidence_hash = fnv1a(0xcbf29ce484222325ULL, summary);

    std::size_t spg_multi_level = 0;
    std::size_t spg_max_levels = 0;
    float spg_max_span = 0.0f;
    for (const SpgInfo &graph : spg_graphs) {
        if (graph.levels >= 2)
            ++spg_multi_level;
        spg_max_levels = std::max(spg_max_levels, graph.levels);
        spg_max_span = std::max(spg_max_span, graph.max_y - graph.min_y);
    }

    std::printf("interior footprints: blo_scenes=%zu blo_records=%zu top_level=%zu "
                "placed=%zu no_lod=%zu unresolved=%zu flat=%zu extent=%zu singular=%zu "
                "cgd_files=%zu cgd_placements=%zu models=%zu blo_failures=%zu empty=%zu "
                "rbm=%zu/%zu lod=%zu/%zu\n",
                blo_scenes, blo_records, top_level_records, grid.footprints.size(), no_lod,
                unresolved_lod, rejected_flat, rejected_extent, rejected_invertible, cgd_files,
                cgd_placements, models.size(), blo_parse_failures, empty_blobs, rbm_parsed,
                rbm_failed, lod_parsed, lod_failed);
    std::printf("interior spg: graphs=%zu multi_level=%zu max_levels=%zu max_y_span=%.1f\n",
                spg_graphs.size(), spg_multi_level, spg_max_levels,
                static_cast<double>(spg_max_span));
    for (const SpgInfo &graph : spg_graphs) {
        if (graph.levels >= 2) {
            std::printf("interior spg_multi %s nodes=%zu levels=%zu y=%.1f..%.1f\n",
                        graph.name.c_str(), graph.nodes, graph.levels,
                        static_cast<double>(graph.min_y), static_cast<double>(graph.max_y));
        }
    }
    std::printf("interior summary: missions=%zu positions=%zu objective_inside=%zu "
                "trigger_inside=%zu inside=%zu band=%zu below=%zu above=%zu horizontal=%zu "
                "missions_inside=%zu missions_horizontal=%zu hash=%016llx\n",
                evidence.size(), total_positions, total_objective_inside, total_trigger_inside,
                total_inside, total_band, total_below, total_above, total_horizontal,
                missions_with_inside, missions_with_horizontal,
                static_cast<unsigned long long>(evidence_hash));

    std::printf("interior missions_inside:");
    for (const MissionEvidence &row : evidence) {
        if (row.inside > 0)
            std::printf(" %s(%zu)", row.id.c_str(), row.inside);
    }
    std::printf("\n");

    CHECK(evidence.size() == jc_shipped_missions().size());
    // Pinned evidence (one shipped installation): the sweep is deterministic,
    // so a data or geometry change moves exactly one of these numbers.
    CHECK(total_positions == 1130);
    CHECK(total_objective_inside == 31);
    CHECK(total_trigger_inside == 119);
    CHECK(total_inside == 150);
    CHECK(total_band == 9);
    CHECK(total_below == 4);
    CHECK(total_above == 18);
    CHECK(total_horizontal == 181);
    CHECK(missions_with_inside == 35);
    CHECK(missions_with_horizontal == 35);
    CHECK(evidence_hash == 0x4cdccbab9a99cd9bULL);
}

// W14.22 route proof (gate navigation.interior_ceiling): the A1M2 prison
// interior routes end to end over the shipped `.spg` walk graph. The graph
// bundles three AI-GRAPH blobs (si_prisonfortress.spg: 523 + 13 + 15 nodes)
// that the single-blob decoder used to reject; the main blob stacks the
// prison's floors at the same XZ (y=71.1..84.9) with stair edges between
// them. Start and goal are REAL mission positions: a CAgentSpawnPoint
// transform and a keyed CObjective marker. The planner snaps in 3D (an
// XZ-only snap picks another floor), partitions the graph into walkable
// islands (edges within the 0.6 m capsule step), and routes over the graph
// edges plus the level links. Two runs must agree bit for bit.
TEST_CASE("corpus: A1M2 prison interior routes end to end across levels when JC_GAME_ROOT is set",
          "[mission][interior][route][corpus][W14]") {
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
    const std::span<const PcTabRecord> records = reader.value().table().records();

    // The mission's own positions: agent spawn points and keyed objectives.
    const MissionCatalog catalog = MissionCatalog::shipped();
    std::string archive_name;
    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        if (record.id == "A1M2") {
            archive_name = record.archive_name;
            break;
        }
    }
    REQUIRE_FALSE(archive_name.empty());
    const JCResult<std::vector<std::uint8_t>> mission_bytes =
        catalog.resolve_mission("A1M2", reader.value());
    REQUIRE(mission_bytes.has_value());
    const JCResult<MissionDefinition> mission =
        jc_parse_mission(mission_bytes.value(), archive_name);
    REQUIRE(mission.has_value());

    struct Query {
        std::string label;
        std::array<float, 3> position{};
    };
    std::vector<Query> spawns;
    std::vector<Query> objectives;
    std::vector<JcAiPortal> portals;
    for (const MissionObject &object : mission.value().objects) {
        if (!object.class_name.has_value()) {
            continue;
        }
        const std::string &class_name = *object.class_name;
        if (class_name == "CAgentSpawnPoint" && object.transform.has_value()) {
            spawns.push_back({"spawn" + std::to_string(spawns.size()),
                              {object.transform->position.x, object.transform->position.y,
                               object.transform->position.z}});
        } else if (class_name == "CObjective" && object.objective.has_value() &&
                   object.objective->objective_key.has_value() &&
                   !object.objective->objective_key->empty() && object.marker.has_value()) {
            objectives.push_back({*object.objective->objective_key,
                                  {object.marker->x, object.marker->y, object.marker->z}});
        } else if (class_name == "CTeleport" && object.teleport.has_value() &&
                   object.teleport->has_transform) {
            portals.push_back({{object.teleport->position.x, object.teleport->position.y,
                                object.teleport->position.z},
                               3.0f});
        }
    }
    REQUIRE_FALSE(spawns.empty());
    REQUIRE_FALSE(objectives.empty());

    // Every bundled `.spg` blob that has a node near a mission position is a
    // candidate; deterministic order (largest first, then canonical hash).
    struct Candidate {
        std::string name;
        std::size_t blob = 0;
        JcAiGraph graph;
    };
    std::vector<Candidate> candidates;
    std::size_t spg_files = 0;
    std::size_t spg_blobs = 0;
    for (std::size_t record_index = 0; record_index < records.size(); ++record_index) {
        const JCResult<std::vector<SarcEntry>> entries =
            reader.value().list_sarc(records[record_index]);
        if (!entries.has_value()) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            if (!ends_with_ci(entry.name, ".spg")) {
                continue;
            }
            const JCResult<std::vector<std::uint8_t>> bytes =
                reader.value().read_entry_bounded(records[record_index], entry.name);
            if (!bytes.has_value()) {
                continue;
            }
            ++spg_files;
            const JCResult<std::vector<JcAiGraph>> bundle =
                jc_parse_ai_graph_bundle(bytes.value(), entry.name);
            if (!bundle.has_value()) {
                continue; // one malformed blob rejects the payload (documented)
            }
            for (std::size_t blob = 0; blob < bundle.value().size(); ++blob) {
                const JcAiGraph &graph = bundle.value()[blob];
                ++spg_blobs;
                bool near = false;
                for (const JcAiGraphNode &node : graph.nodes) {
                    const auto near_any = [&node](const std::vector<Query> &queries) {
                        for (const Query &query : queries) {
                            const float dx = node.position.x - query.position[0];
                            const float dz = node.position.z - query.position[2];
                            if (dx * dx + dz * dz <= 50.0f * 50.0f) {
                                return true;
                            }
                        }
                        return false;
                    };
                    if (near_any(spawns) || near_any(objectives)) {
                        near = true;
                        break;
                    }
                }
                if (near) {
                    candidates.push_back({path_base(entry.name), blob, graph});
                }
            }
        }
    }
    REQUIRE(spg_files > 0);
    REQUIRE_FALSE(candidates.empty());
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        if (a.graph.nodes.size() != b.graph.nodes.size()) {
            return a.graph.nodes.size() > b.graph.nodes.size();
        }
        if (a.graph.canonical_hash() != b.graph.canonical_hash()) {
            return a.graph.canonical_hash() < b.graph.canonical_hash();
        }
        return a.name < b.name;
    });

    struct Routed {
        bool found = false;
        std::string graph_name;
        std::size_t blob = 0;
        JcAiGraph graph;
        JcAiGraphLevels levels;
        JcAiRoute route;
        std::size_t spawn = 0;
        std::size_t objective = 0;
        float path_min_y = 0.0f;
        float path_max_y = 0.0f;
    };
    Routed best;
    for (const Candidate &candidate : candidates) {
        const JCResult<JcAiGraphLevels> levels =
            jc_partition_ai_graph_levels(candidate.graph, portals);
        if (!levels.has_value()) {
            continue;
        }
        for (std::size_t spawn = 0; spawn < spawns.size(); ++spawn) {
            for (std::size_t objective = 0; objective < objectives.size(); ++objective) {
                const JCResult<JcAiRoute> route =
                    jc_plan_ai_graph_route(candidate.graph, levels.value(), spawns[spawn].position,
                                           objectives[objective].position);
                if (!route.has_value() || route.value().status != JcAiRouteStatus::ok) {
                    continue;
                }
                float min_y = candidate.graph.nodes[route.value().nodes.front()].position.y;
                float max_y = min_y;
                for (const std::uint32_t node : route.value().nodes) {
                    min_y = std::min(min_y, candidate.graph.nodes[node].position.y);
                    max_y = std::max(max_y, candidate.graph.nodes[node].position.y);
                }
                const auto key = std::make_tuple(route.value().legs.size(), max_y - min_y);
                const auto best_key =
                    std::make_tuple(best.route.legs.size(), best.path_max_y - best.path_min_y);
                if (!best.found || key > best_key) {
                    best.found = true;
                    best.graph_name = candidate.name;
                    best.blob = candidate.blob;
                    best.graph = candidate.graph;
                    best.levels = levels.value();
                    best.route = route.value();
                    best.spawn = spawn;
                    best.objective = objective;
                    best.path_min_y = min_y;
                    best.path_max_y = max_y;
                }
            }
        }
        if (best.found && best.route.legs.size() >= 2) {
            break;
        }
    }
    REQUIRE(best.found);
    REQUIRE(best.route.legs.size() >= 2);
    REQUIRE(best.path_max_y - best.path_min_y > 5.0f);
    REQUIRE(best.levels.levels.size() >= 2);
    REQUIRE_FALSE(best.levels.links.empty());

    // Determinism: the same partition and plan produce the identical hash.
    const JCResult<JcAiGraphLevels> levels_again =
        jc_partition_ai_graph_levels(best.graph, portals);
    REQUIRE(levels_again.has_value());
    REQUIRE(levels_again.value().canonical_hash == best.levels.canonical_hash);
    const JCResult<JcAiRoute> route_again = jc_plan_ai_graph_route(
        best.graph, best.levels, spawns[best.spawn].position, objectives[best.objective].position);
    REQUIRE(route_again.has_value());
    REQUIRE(route_again.value().hash == best.route.hash);
    REQUIRE(route_again.value().nodes == best.route.nodes);

    std::printf("interior route: spg_files=%zu blobs=%zu candidates=%zu graph=%s blob=%zu "
                "nodes=%zu levels=%zu links=%zu (graph=%zu portal=%zu) partition_hash=%016llx\n",
                spg_files, spg_blobs, candidates.size(), best.graph_name.c_str(), best.blob,
                best.graph.nodes.size(), best.levels.levels.size(), best.levels.links.size(),
                best.levels.graph_link_count, best.levels.portal_link_count,
                static_cast<unsigned long long>(best.levels.canonical_hash));
    std::printf(
        "interior route: %s (%.1f %.1f %.1f) -> node %u level %u snap %.2f; "
        "%s (%.1f %.1f %.1f) -> node %u level %u snap %.2f\n",
        spawns[best.spawn].label.c_str(), static_cast<double>(spawns[best.spawn].position[0]),
        static_cast<double>(spawns[best.spawn].position[1]),
        static_cast<double>(spawns[best.spawn].position[2]), best.route.start_node,
        best.levels.node_level[best.route.start_node], static_cast<double>(best.route.start_snap),
        objectives[best.objective].label.c_str(),
        static_cast<double>(objectives[best.objective].position[0]),
        static_cast<double>(objectives[best.objective].position[1]),
        static_cast<double>(objectives[best.objective].position[2]), best.route.goal_node,
        best.levels.node_level[best.route.goal_node], static_cast<double>(best.route.goal_snap));
    std::printf("interior route: nodes=%zu legs=%zu links_used=%zu length=%.1f y=%.1f..%.1f "
                "hash=%016llx\n",
                best.route.nodes.size(), best.route.legs.size(), best.route.links_used.size(),
                static_cast<double>(best.route.length), static_cast<double>(best.path_min_y),
                static_cast<double>(best.path_max_y),
                static_cast<unsigned long long>(best.route.hash));
    for (const JcAiRouteLeg &leg : best.route.legs) {
        std::printf("interior route leg: level=%u path=%u..%u length=%.1f\n", leg.level, leg.begin,
                    leg.end, static_cast<double>(leg.length));
    }
}
