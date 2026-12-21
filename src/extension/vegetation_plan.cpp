#include "extension/vegetation_plan.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace just_godot {

namespace {

// --- deterministic hashing (the documented native scatter draws) -----------

std::uint64_t mix64(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

float unit(std::uint64_t hash) noexcept {
    return static_cast<float>(hash >> 40) * (1.0f / 16777216.0f);
}

void fnv_append(std::uint64_t &hash, std::string_view bytes) {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

void fnv_append_u32(std::uint64_t &hash, std::uint32_t value) {
    const std::uint8_t bytes[4] = {
        static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16), static_cast<std::uint8_t>(value >> 24)};
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 4));
}

void fnv_append_float(std::uint64_t &hash, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

std::uint64_t heightfield_hash(const TerrainHeightfield &field) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_vegetation_heightfield/v1");
    fnv_append_u32(hash, static_cast<std::uint32_t>(field.samples.size()));
    for (const std::uint16_t sample : field.samples) {
        const std::uint8_t bytes[2] = {static_cast<std::uint8_t>(sample),
                                       static_cast<std::uint8_t>(sample >> 8)};
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 2));
    }
    fnv_append_float(hash, field.origin_x);
    fnv_append_float(hash, field.origin_z);
    fnv_append_float(hash, field.cell_size);
    return hash;
}

// --- weighted selection over decoded set rows ------------------------------

template <typename T>
const std::pair<float, T> *weighted_pick(const std::vector<std::pair<float, T>> &rows, float draw) {
    float total = 0.0f;
    for (const auto &row : rows) {
        total += std::max(row.first, 0.0f);
    }
    if (total <= 1e-6f) {
        return nullptr;
    }
    float cursor = draw * total;
    for (const auto &row : rows) {
        cursor -= std::max(row.first, 0.0f);
        if (cursor <= 0.0f) {
            return &row;
        }
    }
    return rows.empty() ? nullptr : &rows.back();
}

std::size_t common_prefix_length(std::string_view a, std::string_view b) {
    std::size_t n = 0;
    while (n < a.size() && n < b.size() && a[n] == b[n]) {
        ++n;
    }
    return n;
}

// The pair order of the native scatter: nearest cell first, then z, then x
// (docs section 5.8 nearest-first; deterministic tie-break).
std::vector<std::pair<int, int>> nearest_cells(float radius, float spacing) {
    const int cells = static_cast<int>(std::ceil(radius / spacing));
    std::vector<std::pair<int, int>> out;
    out.reserve(static_cast<std::size_t>(2 * cells + 1) * static_cast<std::size_t>(2 * cells + 1));
    for (int iz = -cells; iz <= cells; ++iz) {
        for (int ix = -cells; ix <= cells; ++ix) {
            out.emplace_back(ix, iz);
        }
    }
    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
        const long da =
            static_cast<long>(a.first) * a.first + static_cast<long>(a.second) * a.second;
        const long db =
            static_cast<long>(b.first) * b.first + static_cast<long>(b.second) * b.second;
        if (da != db) {
            return da < db;
        }
        if (a.second != b.second) {
            return a.second < b.second;
        }
        return a.first < b.first;
    });
    return out;
}

// Terrain slope as the Y component of the surface normal (native 3 m taps).
bool slope_at(const TerrainHeightfield &field, float x, float z, float &normal_y) {
    float center = 0.0f;
    float hx0 = 0.0f;
    float hx1 = 0.0f;
    float hz0 = 0.0f;
    float hz1 = 0.0f;
    auto sampled = [&field](float sx, float sz, float &out) {
        auto result = jc_terrain_sample_bilinear(field, sx, sz, TerrainSourceSlot::Drawn);
        if (!result) {
            return false;
        }
        out = result.value();
        return true;
    };
    if (!sampled(x, z, center) || !sampled(x - 3.0f, z, hx0) || !sampled(x + 3.0f, z, hx1) ||
        !sampled(x, z - 3.0f, hz0) || !sampled(x, z + 3.0f, hz1)) {
        return false;
    }
    const float dx = (hx1 - hx0) / 6.0f;
    const float dz = (hz1 - hz0) / 6.0f;
    normal_y = 1.0f / std::sqrt(1.0f + dx * dx + dz * dz);
    return true;
}

// The five hard negatives (docs section 5.8; jcause N10.57). The MISSING fact
// is decoded (no shipped `.lod` under these stems); the stand-ins are authored
// types chosen natively.
constexpr JcVegetationFallbackAlias kFallbackAliases[] = {
    {"jungle_tree_3", "jungle_tree_5", "jungle_tree_5",
     "no shipped .lod under jungle_tree_3 (hard negative); nearest authored jungle tree"},
    {"jungle_tree_4", "jungle_tree_5", "jungle_tree_5",
     "no shipped .lod under jungle_tree_4 (hard negative); nearest authored jungle tree"},
    {"jungle_tree_6", "jungle_tree_5", "jungle_tree_5",
     "no shipped .lod under jungle_tree_6 (hard negative); nearest authored jungle tree"},
    {"forest_bush_3", "forest_bush_1", "forest_bush_1",
     "no shipped .lod under forest_bush_3 (hard negative); nearest authored forest bush"},
    {"palm_rock_1", "forest_rock_1", "palm_bush_1",
     "no shipped .lod under palm_rock_1 (hard negative); set_3 forest rock, set_0 palm bush"},
};

// The distance rules: the documented placement radii bound visibility; the
// exact LOD switch distances of the original pass are not decoded.
constexpr JcVegetationLodRule kLodRules[] = {
    {"tree", 0.0f, kVegetationTreeRadiusM, true, JCProvenance::native,
     "6,000 trees/bushes within 1,000 m (docs section 5.8 native placement); "
     "finer switch distances not decoded"},
    {"grass", 0.0f, kVegetationGrassRadiusM, true, JCProvenance::native,
     "1,485 grass at 120 m radius, 4 m spacing (docs section 5.8 native placement)"},
    {"card", 0.0f, kVegetationTreeRadiusM, true, JCProvenance::native,
     "CPU card expansion follows the tree draw distance; billboard VS unknown (section 5.7)"},
};

const JcVegetationFallbackAlias *find_alias(std::string_view missing) {
    for (const JcVegetationFallbackAlias &alias : kFallbackAliases) {
        if (alias.missing == missing) {
            return &alias;
        }
    }
    return nullptr;
}

void append_instance_hash(std::uint64_t &hash, const JcVegetationInstance &instance) {
    fnv_append_u32(hash, instance.type_index);
    fnv_append_float(hash, instance.x);
    fnv_append_float(hash, instance.y);
    fnv_append_float(hash, instance.z);
    fnv_append_float(hash, instance.scale);
    fnv_append_float(hash, instance.yaw);
}

} // namespace

bool JcVegetationLandCover::sample(float world_x, float world_z, std::uint8_t &r, std::uint8_t &g,
                                   std::uint8_t &b) const noexcept {
    if (width == 0 || height == 0 || span_x <= 0.0f || span_z <= 0.0f ||
        rgba.size() != static_cast<std::size_t>(width) * height * 4) {
        return false;
    }
    const float u = (world_x - origin_x) / span_x * static_cast<float>(width);
    const float v = (world_z - origin_z) / span_z * static_cast<float>(height);
    if (u < 0.0f || v < 0.0f || u >= static_cast<float>(width) || v >= static_cast<float>(height)) {
        return false;
    }
    const std::size_t x = static_cast<std::size_t>(u);
    const std::size_t y = static_cast<std::size_t>(v);
    const std::size_t offset = (y * width + x) * 4;
    r = rgba[offset + 0];
    g = rgba[offset + 1];
    b = rgba[offset + 2];
    return true;
}

std::uint64_t JcVegetationLandCover::hash() const noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_vegetation_land_cover/v1");
    fnv_append_u32(hash, width);
    fnv_append_u32(hash, height);
    fnv_append_float(hash, origin_x);
    fnv_append_float(hash, origin_z);
    fnv_append_float(hash, span_x);
    fnv_append_float(hash, span_z);
    for (const std::uint8_t byte : rgba) {
        const std::uint8_t value = byte;
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&value), 1));
    }
    return hash;
}

std::span<const JcVegetationLodRule> jc_vegetation_lod_rules() noexcept {
    return std::span<const JcVegetationLodRule>(kLodRules);
}

std::span<const JcVegetationFallbackAlias> jc_vegetation_fallback_aliases() noexcept {
    return std::span<const JcVegetationFallbackAlias>(kFallbackAliases);
}

const JcVegetationSetRecord *jc_vegetation_select_set(const JcVegetationTable &table,
                                                      float above_sea, std::uint8_t r,
                                                      std::uint8_t g, std::uint8_t b) noexcept {
    // Native set selection (docs section 5.8): 0..5 m beach -> set_0 palms;
    // cyan -> set_1 jungle; yellow -> set_3 mixed; the green channel breaks
    // unmatched colours. The colour classes are decoded map bytes, the
    // mapping is the documented native rule.
    if (above_sea <= 6.0f) {
        return table.find_set("set_0");
    }
    if (table.sets.empty()) {
        return nullptr;
    }
    const bool cyan = b > 150 && r < 80;
    const bool yellow = r > 80 && b < 120;
    if (cyan) {
        return table.find_set("set_1");
    }
    if (yellow) {
        return table.find_set("set_3");
    }
    return table.find_set(g < 128 ? "set_1" : "set_3");
}

JCResult<JcVegetationPlan> jc_plan_vegetation(const JcVegetationTable &table,
                                              const JcVegetationLandCover &land_cover,
                                              const TerrainHeightfield &heightfield,
                                              const JcVegetationOptions &options) {
    auto fail = [](JCErrorCode code, std::string reason) {
        return JCResult<JcVegetationPlan>::err(
            JCError{code, "vegetation_plan", 0, std::move(reason)});
    };
    if (table.types.empty() || table.sets.empty()) {
        return fail(JCErrorCode::invalid_argument,
                    "vegetation table is empty (types/sets must both be present)");
    }
    if (land_cover.width == 0 || land_cover.height == 0 ||
        land_cover.rgba.size() !=
            static_cast<std::size_t>(land_cover.width) * land_cover.height * 4) {
        return fail(JCErrorCode::malformed, "land-cover map is not RGBA8");
    }
    if (heightfield.samples.size() != kTerrainGridSampleCount) {
        return fail(JCErrorCode::malformed, "heightfield is not 512x512 samples");
    }
    if (!(options.tree_spacing >= 1.0f) || !(options.tree_radius > 0.0f) ||
        options.max_trees == 0 || !std::isfinite(options.anchor_x) ||
        !std::isfinite(options.anchor_z)) {
        return fail(JCErrorCode::invalid_argument, "vegetation tree options are invalid");
    }
    if (options.grass && (!(options.grass_spacing > 0.1f) || !(options.grass_radius > 0.0f) ||
                          options.max_grass == 0)) {
        return fail(JCErrorCode::invalid_argument, "vegetation grass options are invalid");
    }

    JcVegetationPlan plan;
    plan.stats.tree_limit = options.max_trees;
    plan.stats.grass_limit = options.max_grass;
    plan.stats.table_hash = table.canonical_hash();
    plan.stats.land_cover_hash = land_cover.hash();
    plan.stats.heightfield_hash = heightfield_hash(heightfield);

    // Census: types in table order, then grass types.
    plan.census.reserve(table.types.size() + table.grass_types.size());
    for (const JcVegetationTypeRecord &type : table.types) {
        JcVegetationTypeCensus row;
        row.name = type.name;
        row.lod = type.lod;
        row.has_lod_name = !type.lod.empty();
        plan.census.push_back(std::move(row));
    }
    for (std::size_t i = 0; i < table.grass_types.size(); ++i) {
        JcVegetationTypeCensus row;
        row.name = table.grass_types[i].object_name;
        row.is_grass = true;
        row.has_lod_name = true;
        plan.census.push_back(std::move(row));
    }
    auto census_for = [&plan](std::string_view name, bool grass) -> JcVegetationTypeCensus * {
        for (JcVegetationTypeCensus &row : plan.census) {
            if (row.is_grass == grass && row.name == name) {
                return &row;
            }
        }
        return nullptr;
    };

    // --- trees --------------------------------------------------------------
    const float tree_radius_sq = options.tree_radius * options.tree_radius;
    for (const auto &[ix, iz] : nearest_cells(options.tree_radius, options.tree_spacing)) {
        if (plan.trees.size() >= options.max_trees) {
            break;
        }
        const float wx = options.anchor_x + static_cast<float>(ix) * options.tree_spacing;
        const float wz = options.anchor_z + static_cast<float>(iz) * options.tree_spacing;
        std::uint8_t r = 0;
        std::uint8_t g = 0;
        std::uint8_t b = 0;
        if (!land_cover.sample(wx, wz, r, g, b)) {
            continue;
        }
        auto ground_result =
            jc_terrain_sample_bilinear(heightfield, wx, wz, TerrainSourceSlot::Drawn);
        if (!ground_result) {
            ++plan.stats.skipped_water;
            continue;
        }
        const float ground = ground_result.value();
        const float above_sea = ground - options.sea_level;
        const bool beach = above_sea > 0.0f && above_sea <= kVegetationBeachBandM;
        const bool land = above_sea > kVegetationBeachBandM;
        if (!land && !(options.beach_palms && beach)) {
            ++plan.stats.skipped_water;
            continue;
        }
        float normal_y = 0.0f;
        if (!slope_at(heightfield, wx, wz, normal_y)) {
            ++plan.stats.skipped_water;
            continue;
        }
        const JcVegetationSetRecord *set = jc_vegetation_select_set(table, above_sea, r, g, b);
        if (set == nullptr) {
            continue;
        }
        if (normal_y < set->max_slope) {
            ++plan.stats.skipped_slope;
            continue;
        }
        // minheight and far_tree_layer are decoded fields whose meaning is not
        // decoded: they stay on the record and are deliberately not applied.
        const std::uint64_t hash = mix64((static_cast<std::uint64_t>(options.seed) << 32) ^
                                         (static_cast<std::uint64_t>(ix + 0x8000) << 16) ^
                                         static_cast<std::uint64_t>(iz + 0x8000));
        const float draw = unit(mix64(hash ^ 0x7f4a7c15u));
        const float density = beach
                                  ? kVegetationBeachDensity
                                  : kVegetationLandDensityBase + kVegetationLandDensityGreen *
                                                                     static_cast<float>(g) / 255.0f;
        const float threshold = std::min(density * std::max(options.density_scale, 0.0f), 1.0f);
        if (draw > threshold) {
            ++plan.stats.skipped_density;
            continue;
        }
        ++plan.stats.candidate_cells;

        const float type_draw = unit(mix64(hash ^ 0xa511e9b3u));
        float tree_total = 0.0f;
        for (const auto &row : set->trees) {
            tree_total += std::max(row.first, 0.0f);
        }
        float bush_total = 0.0f;
        for (const auto &row : set->bushes) {
            bush_total += std::max(row.first, 0.0f);
        }
        const float total = tree_total + bush_total;
        if (total <= 1e-6f) {
            ++plan.stats.skipped_no_type;
            continue;
        }
        const float pick = type_draw * total;
        const bool is_tree = pick < tree_total;
        const std::pair<float, std::string> *chosen = nullptr;
        if (is_tree) {
            chosen = weighted_pick(set->trees, pick / tree_total);
        } else if (bush_total > 1e-6f) {
            chosen = weighted_pick(set->bushes, (pick - tree_total) / bush_total);
        }
        if (chosen == nullptr || chosen->second.empty()) {
            ++plan.stats.skipped_no_type;
            continue;
        }
        const std::string chosen_name = chosen->second;
        const std::size_t chosen_index = table.find_type(chosen_name);
        const bool chosen_missing =
            chosen_index == table.types.size() || table.types[chosen_index].lod.empty();
        if (chosen_index != table.types.size()) {
            if (JcVegetationTypeCensus *row = census_for(table.types[chosen_index].name, false)) {
                ++row->picked;
            }
        }
        if (chosen_missing) {
            if (chosen_index != table.types.size()) {
                if (JcVegetationTypeCensus *row =
                        census_for(table.types[chosen_index].name, false)) {
                    ++row->fallback_from;
                }
            }
        }

        const float jitter_x =
            (unit(mix64(hash ^ 0x1b873593u)) - 0.5f) * options.tree_spacing * 0.9f;
        const float jitter_z =
            (unit(mix64(hash ^ 0x85ebca6bu)) - 0.5f) * options.tree_spacing * 0.9f;
        const float px = wx + jitter_x;
        const float pz = wz + jitter_z;
        const float dx = px - options.anchor_x;
        const float dz = pz - options.anchor_z;
        if (dx * dx + dz * dz > tree_radius_sq) {
            continue; // the documented within-radius rule, clamped after jitter
        }
        auto place = [&](std::string_view type_name) -> bool {
            const std::size_t index = table.find_type(type_name);
            if (index == table.types.size() || table.types[index].lod.empty()) {
                return false;
            }
            JcVegetationInstance instance;
            instance.type_index = static_cast<std::uint32_t>(index);
            instance.x = px;
            instance.y = ground;
            instance.z = pz;
            instance.scale =
                kVegetationScaleBase + kVegetationScaleRange * unit(mix64(hash ^ 0x51ed2701u));
            instance.yaw = 6.28318530718f * unit(mix64(hash ^ 0x2f6b7a11u));
            plan.trees.push_back(instance);
            if (JcVegetationTypeCensus *row = census_for(table.types[index].name, false)) {
                ++row->placed;
            }
            return true;
        };
        bool placed = place(chosen_name);
        if (!placed) {
            // Native stand-in order: preferred alias, secondary alias, then the
            // set's own rows by longest common name prefix, then row order.
            const JcVegetationFallbackAlias *alias = find_alias(chosen_name);
            std::string stand_in;
            if (alias != nullptr) {
                if (place(alias->preferred)) {
                    placed = true;
                    stand_in = std::string(alias->preferred);
                } else if (alias->secondary != alias->preferred && place(alias->secondary)) {
                    placed = true;
                    stand_in = std::string(alias->secondary);
                }
            }
            const auto &rows = is_tree ? set->trees : set->bushes;
            std::vector<std::size_t> order(rows.size());
            for (std::size_t n = 0; n < rows.size(); ++n) {
                order[n] = n;
            }
            std::stable_sort(order.begin(), order.end(),
                             [&rows, &chosen_name](std::size_t a, std::size_t b) {
                return common_prefix_length(rows[a].second, chosen_name) >
                       common_prefix_length(rows[b].second, chosen_name);
            });
            if (!placed) {
                for (const std::size_t n : order) {
                    if (rows[n].second == chosen_name) {
                        continue;
                    }
                    if (place(rows[n].second)) {
                        stand_in = rows[n].second;
                        placed = true;
                        break;
                    }
                }
            }
            if (placed) {
                ++plan.stats.fallback_instances;
                JcVegetationTypeCensus *target = census_for(stand_in, false);
                if (target != nullptr) {
                    ++target->fallback_to;
                }
                bool counted = false;
                for (JcVegetationFallback &row : plan.fallbacks) {
                    if (row.missing == chosen_name && row.stand_in == stand_in) {
                        ++row.count;
                        counted = true;
                        break;
                    }
                }
                if (!counted) {
                    JcVegetationFallback row;
                    row.missing = chosen_name;
                    row.stand_in = stand_in;
                    row.reason = alias != nullptr ? std::string(alias->reason)
                                                  : std::string("type has no shipped .lod; "
                                                                "nearest authored set row used");
                    row.count = 1;
                    plan.fallbacks.push_back(std::move(row));
                }
            }
        }
        if (placed && beach) {
            ++plan.stats.beach_palms;
        }
    }
    plan.stats.tree_instances = static_cast<std::uint32_t>(plan.trees.size());

    // --- grass --------------------------------------------------------------
    if (options.grass && !table.grass_types.empty()) {
        std::vector<bool> used(table.grass_types.size(), false);
        const float grass_radius_sq = options.grass_radius * options.grass_radius;
        for (const auto &[ix, iz] : nearest_cells(options.grass_radius, options.grass_spacing)) {
            if (plan.grass.size() >= options.max_grass) {
                break;
            }
            const std::uint64_t hash =
                mix64((static_cast<std::uint64_t>(options.seed) << 32) ^
                      (static_cast<std::uint64_t>(ix + 0x8000) << 16) ^
                      static_cast<std::uint64_t>(iz + 0x8000) ^ 0x6a09e667f3bcc909ull);
            const float jx = (unit(mix64(hash ^ 0x1b873593u)) - 0.5f) * options.grass_spacing;
            const float jz = (unit(mix64(hash ^ 0x85ebca6bu)) - 0.5f) * options.grass_spacing;
            const float wx = options.anchor_x + static_cast<float>(ix) * options.grass_spacing + jx;
            const float wz = options.anchor_z + static_cast<float>(iz) * options.grass_spacing + jz;
            const float dx = wx - options.anchor_x;
            const float dz = wz - options.anchor_z;
            if (dx * dx + dz * dz > grass_radius_sq) {
                continue;
            }
            std::uint8_t r = 0;
            std::uint8_t g = 0;
            std::uint8_t b = 0;
            if (!land_cover.sample(wx, wz, r, g, b)) {
                continue;
            }
            auto ground_result =
                jc_terrain_sample_bilinear(heightfield, wx, wz, TerrainSourceSlot::Drawn);
            if (!ground_result) {
                continue;
            }
            const float ground = ground_result.value();
            const float above_sea = ground - options.sea_level;
            if (above_sea <= 1.2f) {
                continue;
            }
            const JcVegetationSetRecord *set = jc_vegetation_select_set(table, above_sea, r, g, b);
            if (set == nullptr || set->grasses.empty()) {
                continue;
            }
            const bool beach = above_sea <= 6.0f;
            const float density =
                beach ? kVegetationGrassBeachDensity : kVegetationGrassLandDensity;
            if (unit(mix64(hash ^ 0x2545f491u)) >
                std::min(density * std::max(options.density_scale, 0.0f), 1.0f)) {
                continue;
            }
            const std::pair<float, int> *grass =
                weighted_pick(set->grasses, unit(mix64(hash ^ 0x7f4a7c15u)));
            if (grass == nullptr || grass->second < 0 ||
                static_cast<std::size_t>(grass->second) >= table.grass_types.size()) {
                continue;
            }
            const std::size_t grass_index = static_cast<std::size_t>(grass->second);
            const JcGrassTypeRecord &grass_type = table.grass_types[grass_index];
            JcVegetationInstance instance;
            instance.type_index = static_cast<std::uint32_t>(grass_index);
            instance.x = wx;
            instance.y = ground;
            instance.z = wz;
            instance.scale =
                (grass_type.scale_begin + (grass_type.scale_end - grass_type.scale_begin) *
                                              unit(mix64(hash ^ 0xa511e9b3u))) *
                (beach ? kVegetationGrassBeachScale : kVegetationGrassLandScale);
            instance.yaw = 6.28318530718f * unit(mix64(hash ^ 0x2f6b7a11u));
            plan.grass.push_back(instance);
            used[grass_index] = true;
            if (JcVegetationTypeCensus *row = census_for(grass_type.object_name, true)) {
                ++row->placed;
            }
        }
        for (const bool value : used) {
            if (value) {
                ++plan.stats.grass_types_used;
            }
        }
    }
    plan.stats.grass_instances = static_cast<std::uint32_t>(plan.grass.size());

    // --- card/billboard expansion --------------------------------------------
    if (options.expand_cards) {
        for (std::size_t i = 0; i < plan.trees.size(); ++i) {
            const JcVegetationInstance &instance = plan.trees[i];
            const JcVegetationTypeRecord &type = table.types[instance.type_index];
            JcVegetationCard card;
            card.type_index = instance.type_index;
            card.instance_index = static_cast<std::uint32_t>(i);
            card.uv_rect = type.point_sprite;
            card.rect_fallback =
                !(card.uv_rect[2] > card.uv_rect[0] && card.uv_rect[3] > card.uv_rect[1]);
            if (card.rect_fallback) {
                card.uv_rect = {0.0f, 0.0f, 1.0f, 1.0f};
                ++plan.stats.card_rect_fallbacks;
            }
            const float half = std::max(type.radius, 0.5f) * instance.scale;
            const float height = 2.0f * half;
            const float x = instance.x;
            const float y = instance.y;
            const float z = instance.z;
            const std::array<std::array<float, 2>, 4> uv = {{
                {card.uv_rect[0], card.uv_rect[3]},
                {card.uv_rect[2], card.uv_rect[3]},
                {card.uv_rect[2], card.uv_rect[1]},
                {card.uv_rect[0], card.uv_rect[1]},
            }};
            card.quads[0].corners = {{{x - half, y, z},
                                      {x + half, y, z},
                                      {x + half, y + height, z},
                                      {x - half, y + height, z}}};
            card.quads[1].corners = {{{x, y, z - half},
                                      {x, y, z + half},
                                      {x, y + height, z + half},
                                      {x, y + height, z - half}}};
            for (JcVegetationQuad &quad : card.quads) {
                quad.uv = uv;
                quad.normal = {0.0f, 1.0f, 0.0f};
            }
            plan.cards.push_back(std::move(card));
            ++plan.stats.card_instances;
        }
    }

    plan.hash = jc_vegetation_plan_hash(plan);
    return JCResult<JcVegetationPlan>::ok(std::move(plan));
}

std::uint64_t jc_vegetation_plan_hash(const JcVegetationPlan &plan) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_vegetation_plan/v1");
    fnv_append_u32(hash, plan.stats.tree_limit);
    fnv_append_u32(hash, plan.stats.grass_limit);
    fnv_append_u32(hash, plan.stats.candidate_cells);
    fnv_append_u32(hash, plan.stats.skipped_water);
    fnv_append_u32(hash, plan.stats.skipped_slope);
    fnv_append_u32(hash, plan.stats.skipped_density);
    fnv_append_u32(hash, plan.stats.skipped_no_type);
    fnv_append_u32(hash, plan.stats.beach_palms);
    fnv_append_u32(hash, plan.stats.grass_types_used);
    fnv_append_u32(hash, plan.stats.fallback_instances);
    fnv_append_u32(hash, plan.stats.card_instances);
    fnv_append_u32(hash, plan.stats.card_rect_fallbacks);
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.table_hash));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.table_hash >> 32));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.land_cover_hash));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.land_cover_hash >> 32));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.heightfield_hash));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.stats.heightfield_hash >> 32));
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.trees.size()));
    for (const JcVegetationInstance &instance : plan.trees) {
        append_instance_hash(hash, instance);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.grass.size()));
    for (const JcVegetationInstance &instance : plan.grass) {
        append_instance_hash(hash, instance);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.cards.size()));
    for (const JcVegetationCard &card : plan.cards) {
        fnv_append_u32(hash, card.type_index);
        fnv_append_u32(hash, card.instance_index);
        for (const float value : card.uv_rect) {
            fnv_append_float(hash, value);
        }
        fnv_append_u32(hash, card.rect_fallback ? 1u : 0u);
        for (const JcVegetationQuad &quad : card.quads) {
            for (const auto &corner : quad.corners) {
                for (const float value : corner) {
                    fnv_append_float(hash, value);
                }
            }
            for (const auto &uv : quad.uv) {
                fnv_append_float(hash, uv[0]);
                fnv_append_float(hash, uv[1]);
            }
        }
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.census.size()));
    for (const JcVegetationTypeCensus &row : plan.census) {
        fnv_append(hash, row.name);
        fnv_append(hash, "\x1f");
        fnv_append(hash, row.lod);
        fnv_append_u32(hash, row.is_grass ? 1u : 0u);
        fnv_append_u32(hash, row.has_lod_name ? 1u : 0u);
        fnv_append_u32(hash, row.picked);
        fnv_append_u32(hash, row.placed);
        fnv_append_u32(hash, row.fallback_from);
        fnv_append_u32(hash, row.fallback_to);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(plan.fallbacks.size()));
    for (const JcVegetationFallback &row : plan.fallbacks) {
        fnv_append(hash, row.missing);
        fnv_append(hash, "\x1f");
        fnv_append(hash, row.stand_in);
        fnv_append(hash, "\x1f");
        fnv_append(hash, row.reason);
        fnv_append_u32(hash, row.count);
    }
    return hash;
}

} // namespace just_godot
