// Mission world assembly tests (docs/playability-plan.md W1.4 + W1.6): the
// `.cgd` placement planning seam, the combined mission scene hash, the cgd
// fallback rule at the mapping level, the W1.6 spawn-sink tail conversion
// (realize-counting idempotency at the pure level), the W1.4 world archive
// index + the JCGameContent `.blo` inventory over synthetic pc.tab/pc*.arc
// fixtures, and the A1M1 full-path corpus pin (opt-in via JC_GAME_ROOT,
// self-skipping otherwise). Fixture builders follow tests/cpp/
// test_world_assembler.cpp (blo/lod/rbm), tests/cpp/test_blo_reader.cpp (cgd)
// and tests/cpp/test_game_content.cpp (pc.tab/archives). No engine calls
// (the compiled Godot-facing halves are never touched without a running
// Godot), no wall clock, no randomness feeding product behaviour.
#include "extension/game_bridge.hpp"

#include "archive/archive_reader.hpp"
#include "extension/game_content.hpp"
#include "extension/world_assembler.hpp"
#include "mission/mission_world_map.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u8(Bytes &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(Bytes &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

void put_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

void put_raw(Bytes &out, std::span<const std::uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// --- `.blo` fixture builders (docs section 2.5 layout) ----------------------

void put_marker(Bytes &out) {
    put_u8(out, 0xb1);
    put_u8(out, 0xef);
    put_u8(out, 0xca);
    put_u8(out, 0x0a);
    put_u8(out, 0x08);
}

void put_transform(Bytes &out, const std::array<float, 9> &basis,
                   const std::array<float, 3> &translation) {
    put_marker(out);
    for (float value : basis)
        put_f32(out, value);
    for (float value : translation)
        put_f32(out, value);
}

// A top-level record: tag + instance_id + node tag + flags + transform + prop.
// When this is the first thing written, its first nine bytes double as the
// file header (tag + header_hash == instance_id), matching shipped files.
void put_top_level(Bytes &out, std::uint32_t instance_id, std::uint16_t flags,
                   const std::array<float, 9> &basis, const std::array<float, 3> &translation,
                   std::span<const std::uint8_t> property) {
    put_u8(out, 0x01);
    put_u8(out, 0x04);
    put_u8(out, 0x00);
    put_u8(out, 0x01);
    put_u8(out, 0x00);
    put_u32(out, instance_id);
    put_u8(out, 0x01);
    put_u8(out, 0x05);
    put_u8(out, 0x00);
    put_u16(out, flags);
    put_transform(out, basis, translation);
    put_raw(out, property);
}

// String form 1: 03 <u16 len> <text>.
void put_string_form1(Bytes &out, std::string_view text) {
    put_u8(out, 0x03);
    put_u16(out, text.size());
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
}

// The instance-tree terminator: 01 03 00 04 00 "inst".
void put_inst_terminator(Bytes &out) {
    put_u8(out, 0x01);
    put_u8(out, 0x03);
    put_u8(out, 0x00);
    put_u16(out, 4);
    out.insert(out.end(), {'i', 'n', 's', 't'});
}

std::array<float, 9> identity_basis() {
    return {1, 0, 0, 0, 1, 0, 0, 0, 1};
}

// --- `.cgd` fixture builder (docs section 2.5 layout) -----------------------

void put_cgd(Bytes &out, std::uint32_t variant, std::uint32_t transform_count,
             std::uint32_t lod_count, std::span<const std::uint8_t> tail,
             std::span<const std::uint16_t> lod_indices = {}) {
    put_u32(out, 0x83030314u);
    put_u32(out, variant);
    put_u32(out, transform_count);
    put_u32(out, lod_count);
    // 0x10..0x43 remaining header fields (52 bytes of opaque filler).
    for (std::size_t i = 0; i < 0x44 - 0x10; ++i)
        put_u8(out, static_cast<std::uint8_t>(i));
    // transforms: transform_count * 16 floats (row-vector; translation 12..14).
    for (std::uint32_t t = 0; t < transform_count; ++t) {
        for (std::size_t f = 0; f < 16; ++f) {
            float value = 0.0f;
            if (f == 0)
                value = 1.0f; // row 0 diagonal (identity basis)
            if (f == 5)
                value = 1.0f;
            if (f == 10)
                value = 1.0f;
            if (f == 12)
                value = static_cast<float>(t) * 10.0f; // translation x = index * 10
            put_f32(out, value);
        }
    }
    // lod_indices: transform_count * u16 (the caller's table when supplied).
    for (std::uint32_t t = 0; t < transform_count; ++t) {
        const std::uint16_t value =
            t < lod_indices.size() ? lod_indices[t] : static_cast<std::uint16_t>(t);
        put_u16(out, value);
    }
    put_raw(out, tail);
}

// One NUL-terminated lod string in the tail.
void put_cgd_lod_string(Bytes &out, std::string_view text) {
    for (char c : text)
        put_u8(out, static_cast<std::uint8_t>(c));
    put_u8(out, 0);
}

// --- `.lod` / `.rbm` fixture builders (copied from test_world_assembler.cpp) -

Bytes lod_text(std::vector<std::string_view> levels) {
    Bytes bytes;
    for (std::string_view level : levels) {
        bytes.insert(bytes.end(), level.begin(), level.end());
        bytes.push_back('\n');
    }
    return bytes;
}

constexpr std::array<std::array<float, 3>, 8> kCube = {{
    {0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f},
    {1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f},
    {0.0f, 0.0f, 1.0f},
    {1.0f, 0.0f, 1.0f},
    {1.0f, 1.0f, 1.0f},
    {0.0f, 1.0f, 1.0f},
}};

constexpr std::array<std::uint16_t, 36> kOutward = {
    0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
    1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
};

// D3DCOLOR memory B,G,R,A: encodes to (-1, 2*128/255-1, 1).
constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};

constexpr std::uint32_t kTailWord = 0xdeadbeefu;
constexpr std::uint32_t kSentinel = 0x89abcdefu;

void put_header(Bytes &out, std::uint32_t material_count) {
    put_u32(out, 5);
    out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    put_u32(out, 1); // lod
    put_u32(out, 3); // flags
    put_u32(out, 1); // unknown_11
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, -1.0f);
    for (int axis = 0; axis < 3; ++axis)
        put_f32(out, 1.0f);
    put_u32(out, material_count);
}

void put_material_prefix(Bytes &out, std::string_view name) {
    put_u32(out, name.size());
    out.insert(out.end(), name.begin(), name.end());
    const std::array<std::string_view, 4> slots = {std::string_view("a.dds"), std::string_view(),
                                                   std::string_view(), std::string_view()};
    for (std::string_view slot : slots) {
        put_u32(out, slot.size());
        out.insert(out.end(), slot.begin(), slot.end());
    }
    for (int i = 0; i < 12; ++i)
        put_f32(out, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(out, 0.0f);
    put_f32(out, 1.0f); // opacity
}

void put_cube_block(Bytes &out) {
    put_u32(out, 3); // primitive
    put_u32(out, 8);
    for (const auto &position : kCube) {
        put_f32(out, position[0]);
        put_f32(out, position[1]);
        put_f32(out, position[2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(out, 0.0f);
        put_f32(out, 0.0f);
    }
    put_u32(out, kTailWord);
    put_u32(out, 36);
    for (std::uint16_t index : kOutward)
        put_u16(out, index);
    put_u32(out, kSentinel);
}

Bytes make_rbm_cube() {
    Bytes bytes;
    put_header(bytes, 1);
    put_material_prefix(bytes, "Diffuse");
    put_cube_block(bytes);
    return bytes;
}

// --- asset lookups (the planning seam's input contract) ----------------------

std::optional<std::span<const std::uint8_t>> find_bytes(const std::map<std::string, Bytes> &assets,
                                                        std::string_view basename) {
    const auto it = assets.find(std::string(basename));
    if (it == assets.end())
        return std::nullopt;
    return std::span<const std::uint8_t>(it->second.data(), it->second.size());
}

JcWorldAssetLookup make_lookup(const std::map<std::string, Bytes> &lod_assets,
                               const std::map<std::string, Bytes> &rbm_assets) {
    JcWorldAssetLookup lookup;
    lookup.lod = [&lod_assets](std::string_view basename) {
        return find_bytes(lod_assets, basename);
    };
    lookup.rbm = [&rbm_assets](std::string_view basename) {
        return find_bytes(rbm_assets, basename);
    };
    return lookup;
}

// --- mission definition fixtures ---------------------------------------------

MissionObject make_object(std::optional<std::string> class_name, std::size_t index) {
    MissionObject object;
    object.root_index = index;
    object.class_name = class_name;
    return object;
}

// A mission with one objective marker at (100, 0, 100): one usable query
// position for the cover rule.
MissionDefinition make_single_objective_mission() {
    MissionDefinition mission;
    MissionObject object = make_object("CObjective", mission.roots.size());
    MissionObjectiveFields fields;
    fields.objective_key = "fixture_objective";
    object.objective = std::move(fields);
    object.marker = MissionVec3{100.0f, 0.0f, 100.0f};
    mission.objects.push_back(object);
    mission.roots.push_back(RawPropertyNode{});
    return mission;
}

// A `.blo` with one top-level record at (100, 0, 100) carrying the given
// lod reference (empty -> no lod reference).
Bytes make_scene_blo(const std::string &lod_reference) {
    Bytes file;
    Bytes property;
    if (!lod_reference.empty()) {
        put_string_form1(property, lod_reference);
    }
    put_inst_terminator(property);
    put_top_level(file, 0x51000001u, 0x000cu, identity_basis(), {100.0f, 0.0f, 100.0f}, property);
    return file;
}

// --- archive fixtures (the test_game_content.cpp pattern) ---------------------

void push_le32(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void push_bytes(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

// Page-aligned archives: pc0..pc4 each exactly 0x800 bytes (the shipped
// bundle's fixed archive count, kPcTabArchiveCount) so the cumulative stream
// aligns with the page grid. Record images are zero-padded to the page;
// trailing zeros after a SARC entry table are inert.
Bytes padded(Bytes image) {
    image.resize(0x800, 0);
    return image;
}

std::vector<Bytes> make_archives_five(const std::vector<Bytes> &pages) {
    std::vector<Bytes> archives(5, Bytes(0x800, 0));
    for (std::size_t i = 0; i < pages.size() && i < archives.size(); ++i) {
        archives[i] = padded(pages[i]);
    }
    return archives;
}

// (id, page, size) records; the header pins the shipped archive count.
Bytes make_pc_tab_five(
    const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> &records) {
    Bytes bytes;
    push_le32(bytes, 3); // kPcTabVersion
    push_le32(bytes, 0x800);
    push_le32(bytes, 5); // kPcTabArchiveCount (the parser pins it)
    for (const auto &[id, page, size] : records) {
        push_le32(bytes, id);
        push_le32(bytes, page);
        push_le32(bytes, size);
    }
    return bytes;
}

// --- temporary fixture directories (the blo_inventory fixture path) -----------

std::filesystem::path make_unique_temp_dir() {
    static std::atomic<std::uint64_t> serial{0};
    std::random_device device;
    std::mt19937_64 rng(device());
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                           ("jc_mission_assembly_" + std::to_string(rng()) + "_" +
                                            std::to_string(serial.fetch_add(1)));
        std::error_code ec;
        if (std::filesystem::create_directory(path, ec)) {
            return path;
        }
    }
    FAIL("cannot create a temporary test directory");
    return std::filesystem::path();
}

void write_bytes(const std::filesystem::path &path, const Bytes &bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    REQUIRE(file.good());
}

struct TempDirGuard {
    std::filesystem::path path;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::filesystem::path make_fixture_dir(const Bytes &pc_tab, const std::vector<Bytes> &archives) {
    const std::filesystem::path dir = make_unique_temp_dir();
    write_bytes(dir / "pc.tab", pc_tab);
    for (std::size_t index = 0; index < archives.size(); ++index) {
        write_bytes(dir / ("pc" + std::to_string(index) + ".arc"), archives[index]);
    }
    return dir;
}

// Lowercased basename (the asset index key rule).
std::string lower_basename(std::string_view name) {
    const std::size_t slash = name.find_last_of("\\/");
    std::string base =
        slash == std::string_view::npos ? std::string(name) : std::string(name.substr(slash + 1));
    for (char &character : base) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + 32);
        }
    }
    return base;
}

} // namespace

// --- W1.4: the `.cgd` planning seam -------------------------------------------

TEST_CASE("mission assembly: the cgd transform mirrors the .blo axis-image rule") {
    // Row-vector 4x4 with translation (7, 8, 9) and an identity basis.
    CgdTransform transform;
    transform.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 7, 8, 9, 1};
    const JcWorldTransform converted = jc_cgd_transform_to_godot(transform);
    REQUIRE(converted.basis_columns[0] == 1.0f);
    REQUIRE(converted.basis_columns[4] == 1.0f);
    REQUIRE(converted.basis_columns[8] == 1.0f);
    REQUIRE(converted.translation[0] == 7.0f);
    REQUIRE(converted.translation[1] == 8.0f);
    REQUIRE(converted.translation[2] == 9.0f);
    REQUIRE(converted.determinant == 1.0);

    // A mirrored basis keeps its negative determinant (the .blo policy).
    CgdTransform mirrored;
    mirrored.matrix = {-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    REQUIRE(jc_cgd_transform_to_godot(mirrored).determinant == -1.0);
}

TEST_CASE("mission assembly: cgd plans place, skip and count deterministically") {
    // Three transforms, two lod strings: index 0 resolves, index 1 misses,
    // index 5 is out of range (counted, never placed).
    Bytes tail;
    put_cgd_lod_string(tail, "models\\a.lod");
    put_cgd_lod_string(tail, "models\\gone.lod");
    const std::uint16_t lod_indices[] = {0, 1, 5};
    Bytes file;
    put_cgd(file, 2, 3, 2, tail, lod_indices);
    auto parsed = jc_parse_cgd(file, "synthetic");
    REQUIRE(parsed);
    REQUIRE(parsed.value().lod_strings.size() == 2);

    const Bytes cube = make_rbm_cube();
    const std::map<std::string, Bytes> lod_assets{{"a.lod", lod_text({"models\\a.rbm"})}};
    const std::map<std::string, Bytes> rbm_assets{{"a.rbm", cube}};
    const JcWorldAssetLookup lookup = make_lookup(lod_assets, rbm_assets);

    const JcCgdPlacementPlan plan = jc_plan_cgd_placements(parsed.value(), lookup, "scene.cgd");
    REQUIRE(plan.source == "scene.cgd");
    REQUIRE(plan.variant == 2);
    REQUIRE(plan.transform_count == 3);
    REQUIRE(plan.lod_count == 2);
    REQUIRE(plan.placements.size() == 3);
    REQUIRE(plan.placed_count == 1);
    REQUIRE(plan.skipped_count == 2);
    REQUIRE(plan.invalid_lod_index_count == 1);

    // Transform 0: placed through its lod string's first placeable level.
    REQUIRE(plan.placements[0].placed);
    REQUIRE(plan.placements[0].lod_index == 0);
    REQUIRE(plan.placements[0].lod_reference == "models\\a.lod");
    REQUIRE(plan.placements[0].rbm_reference == "models\\a.rbm");
    REQUIRE(plan.placements[0].surface_count == 1);
    REQUIRE(plan.placements[0].transform.translation[0] == 0.0f);
    // Transform 1: the lod string does not resolve (reason trail, skip).
    REQUIRE_FALSE(plan.placements[1].placed);
    REQUIRE(plan.placements[1].disposition == "skipped");
    REQUIRE(plan.placements[1].reason.find("not found") != std::string::npos);
    REQUIRE(plan.placements[1].transform.translation[0] == 10.0f);
    // Transform 2: out-of-range lod index (counted, never fabricated).
    REQUIRE_FALSE(plan.placements[2].placed);
    REQUIRE(plan.placements[2].lod_index == 5);
    REQUIRE(plan.placements[2].reason.find("out of range") != std::string::npos);

    // Determinism: identical inputs -> identical hash (twice).
    const JcCgdPlacementPlan again = jc_plan_cgd_placements(parsed.value(), lookup, "scene.cgd");
    REQUIRE(again.cgd_hash == plan.cgd_hash);
    // A different source label changes the hash (the label is covered).
    const JcCgdPlacementPlan relabeled =
        jc_plan_cgd_placements(parsed.value(), lookup, "other.cgd");
    REQUIRE(relabeled.cgd_hash != plan.cgd_hash);
}

TEST_CASE("mission assembly: the combined scene hash is deterministic over containers and cgd") {
    const std::uint64_t primary = 0x123456789abcdef0ULL;
    const std::vector<std::pair<std::string, std::uint64_t>> additional{
        {"extra_a.blo", 0x0f0f0f0f0f0f0f0fULL}, {"extra_b.blo", 0x1010101010101010ULL}};
    const std::vector<std::pair<std::string, std::uint64_t>> cgd{
        {"scene.cgd", 0x2020202020202020ULL}};
    const std::uint64_t first = jc_combine_scene_hashes(primary, additional, cgd);
    const std::uint64_t second = jc_combine_scene_hashes(primary, additional, cgd);
    REQUIRE(first == second);
    REQUIRE(first != 0);
    // Order is observable (container order feeds the hash).
    std::vector<std::pair<std::string, std::uint64_t>> swapped{
        {"extra_b.blo", 0x1010101010101010ULL}, {"extra_a.blo", 0x0f0f0f0f0f0f0f0fULL}};
    REQUIRE(jc_combine_scene_hashes(primary, swapped, cgd) != first);
    // Dropping the cgd plans changes the hash.
    REQUIRE(jc_combine_scene_hashes(primary, additional, {}) != first);
}

TEST_CASE("mission assembly: the cgd fallback rule fires only without lod references") {
    // The A3M19 rule at the mapping level: a loaded container set with no
    // .lod reference triggers the sibling-.cgd fallback; any .lod reference
    // suppresses it. (The assembly consumes the decision: report.cgd_specs.)
    const MissionDefinition mission = make_single_objective_mission();

    const Bytes without_lod = make_scene_blo("");
    const std::vector<MissionBloPayload> no_lod{{"scene_a.blo", without_lod}};
    const auto fallback = jc_map_mission_world("A9M99", mission, no_lod);
    REQUIRE(fallback);
    REQUIRE(fallback.value().match.resolved);
    REQUIRE(fallback.value().scene == "scene_a.blo");
    REQUIRE(fallback.value().cgd_fallback);
    REQUIRE(fallback.value().cgd_specs == std::vector<std::string>{"scene_a.cgd"});

    const Bytes with_lod = make_scene_blo("models\\prop.lod");
    const std::vector<MissionBloPayload> with_lod_payload{{"scene_a.blo", with_lod}};
    const auto no_fallback = jc_map_mission_world("A9M99", mission, with_lod_payload);
    REQUIRE(no_fallback);
    REQUIRE(no_fallback.value().match.resolved);
    REQUIRE_FALSE(no_fallback.value().cgd_fallback);
    REQUIRE(no_fallback.value().cgd_specs.empty());
}

// --- W1.6: the spawn-sink tail conversion ---------------------------------------

namespace {

// One synthetic spawned result (the conversion only routes fields; the mesh
// bytes are the identity carrier).
JCSpawnResult make_spawn_result(std::uint64_t spawn_index, ActorKind kind,
                                std::span<const std::uint8_t> rbm_bytes) {
    JCSpawnResult result;
    result.handle.kind = kind;
    result.handle.spawn_index = spawn_index;
    result.handle.generation = 1;
    result.kind = kind;
    result.spawn_index = spawn_index;
    result.mesh.rbm_reference = "models\\actor.rbm";
    result.mesh.rbm_bytes.assign(rbm_bytes.begin(), rbm_bytes.end());
    result.epe_name = "HERO.epe";
    return result;
}

JCSpawnSinkEntry make_spawned_entry(std::uint64_t spawn_index, ActorKind kind,
                                    std::uint64_t source_object) {
    JCSpawnSinkEntry entry;
    entry.effect.spawn_kind =
        kind == ActorKind::vehicle ? JCSpawnKind::vehicle : JCSpawnKind::agent;
    entry.effect.subject = "HERO.epe";
    entry.effect.source_object = source_object;
    entry.status = JCSpawnSinkStatus::spawned;
    static const std::uint8_t kBytes[] = {1, 2, 3, 4};
    entry.result = make_spawn_result(spawn_index, kind, kBytes);
    return entry;
}

JCSpawnSinkEntry make_skipped_entry(std::uint64_t source_object, JCSpawnSkipReason reason) {
    JCSpawnSinkEntry entry;
    entry.effect.spawn_kind = JCSpawnKind::agent;
    entry.effect.source_object = source_object;
    entry.status = JCSpawnSinkStatus::skipped;
    entry.skip_reason = reason;
    entry.error = JCError{JCErrorCode::out_of_range, "spawn_realizer", 0, "labelled skip"};
    return entry;
}

JCSpawnSinkEntry make_error_entry(std::uint64_t source_object) {
    JCSpawnSinkEntry entry;
    entry.effect.spawn_kind = JCSpawnKind::agent;
    entry.effect.source_object = source_object;
    entry.status = JCSpawnSinkStatus::error;
    entry.error = JCError{JCErrorCode::out_of_range, "spawn_sink", 0, "no matching spawn point"};
    return entry;
}

} // namespace

TEST_CASE("mission assembly: the sink tail conversion realizes each entry exactly once") {
    JCSpawnSinkReport report;
    report.entries.push_back(make_spawned_entry(11, ActorKind::agent, 1));
    report.entries.push_back(make_skipped_entry(12, JCSpawnSkipReason::missing_template_reference));
    report.entries.push_back(make_error_entry(13));
    report.entries.push_back(make_spawned_entry(14, ActorKind::vehicle, 14));
    report.spawned = 2;
    report.skipped = 1;
    report.errored = 1;

    // The full tail: one outcome per entry, in consumption order.
    const JCSpawnReport batch = jc_spawn_sink_report_tail(report, 0);
    REQUIRE(batch.outcomes.size() == 4);
    REQUIRE(batch.spawned == 2);
    REQUIRE(batch.skipped == 2); // the skipped + the error entry (no result)
    REQUIRE(batch.outcomes[0].spawn_index == 11);
    REQUIRE(batch.outcomes[0].kind == ActorKind::agent);
    REQUIRE(batch.outcomes[0].result.has_value());
    REQUIRE(batch.outcomes[0].result->mesh.rbm_bytes.size() == 4); // verbatim mesh bytes
    REQUIRE(batch.outcomes[1].skip_reason == JCSpawnSkipReason::missing_template_reference);
    REQUIRE_FALSE(batch.outcomes[1].result.has_value());
    REQUIRE(batch.outcomes[1].error.has_value());
    REQUIRE(batch.outcomes[2].result.has_value() == false);
    REQUIRE(batch.outcomes[2].error.has_value());
    REQUIRE(batch.outcomes[3].spawn_index == 14);
    REQUIRE(batch.outcomes[3].kind == ActorKind::vehicle);
    REQUIRE(batch.outcomes[3].object_index == 14);

    // Idempotency: the realized tail advances; a second call at the new
    // count is the empty no-op, and a grown report yields only the new tail.
    const std::size_t realized_after_first = report.entries.size();
    REQUIRE(jc_spawn_sink_report_tail(report, realized_after_first).outcomes.empty());
    REQUIRE(jc_spawn_sink_report_tail(report, 9999).outcomes.empty());

    report.entries.push_back(make_spawned_entry(15, ActorKind::agent, 15));
    report.spawned = 3;
    const JCSpawnReport grown = jc_spawn_sink_report_tail(report, realized_after_first);
    REQUIRE(grown.outcomes.size() == 1);
    REQUIRE(grown.spawned == 1);
    REQUIRE(grown.outcomes[0].spawn_index == 15);
    // The first tail is unchanged by the growth (the entries before it stay).
    const JCSpawnReport first_again = jc_spawn_sink_report_tail(report, 0);
    REQUIRE(first_again.outcomes.size() == 5);
}

// --- W1.4: the world archive index + the .blo inventory ------------------------

TEST_CASE("mission assembly: the world archive index walks entries once, bounded") {
    // pc0: a .blo + a .lod; pc1: an .rbm, a .cgd and a non-asset entry;
    // pc2: a non-SARC record (skipped).
    const Bytes scene = make_scene_blo("models\\prop.lod");
    const Bytes lod_bytes = lod_text({"models\\prop.rbm"});
    const Bytes cube = make_rbm_cube();
    Bytes record0;
    {
        const std::vector<std::pair<std::string, Bytes>> entries = {
            {"World.Scene.BLO", scene},
            {"levels\\prop.LOD", lod_bytes},
        };
        push_le32(record0, 4);
        push_bytes(record0, "SARC");
        push_le32(record0, static_cast<std::uint32_t>(entries.size()));
        std::uint32_t table_size = 0;
        for (const auto &[name, payload] : entries) {
            table_size += 4 + static_cast<std::uint32_t>(name.size()) + 8;
        }
        push_le32(record0, table_size);
        std::uint32_t cursor = 16 + table_size;
        for (const auto &[name, payload] : entries) {
            push_le32(record0, static_cast<std::uint32_t>(name.size()));
            push_bytes(record0, name);
            push_le32(record0, cursor);
            push_le32(record0, static_cast<std::uint32_t>(payload.size()));
            cursor += static_cast<std::uint32_t>(payload.size());
        }
        for (const auto &[name, payload] : entries) {
            put_raw(record0, payload);
        }
    }
    Bytes record1;
    {
        // pc1: an .rbm + a .cgd + a non-asset entry (the .txt stays out of
        // the index; the first-wins duplicate rule has its own case below).
        const Bytes cgd_tail = [] {
            Bytes tail;
            put_cgd_lod_string(tail, "models\\a.lod");
            return tail;
        }();
        Bytes cgd;
        put_cgd(cgd, 1, 0, 1, cgd_tail);
        const std::vector<std::pair<std::string, Bytes>> entries = {
            {"meshes\\prop.RBM", cube},
            {"scene.CGD", cgd},
            {"readme.txt", Bytes{'n', 'o', 't', ' ', 'a', 'n', ' ', 'a', 's', 's', 'e', 't'}},
        };
        push_le32(record1, 4);
        push_bytes(record1, "SARC");
        push_le32(record1, static_cast<std::uint32_t>(entries.size()));
        std::uint32_t table_size = 0;
        for (const auto &[name, payload] : entries) {
            table_size += 4 + static_cast<std::uint32_t>(name.size()) + 8;
        }
        push_le32(record1, table_size);
        std::uint32_t cursor = 16 + table_size;
        for (const auto &[name, payload] : entries) {
            push_le32(record1, static_cast<std::uint32_t>(name.size()));
            push_bytes(record1, name);
            push_le32(record1, cursor);
            push_le32(record1, static_cast<std::uint32_t>(payload.size()));
            cursor += static_cast<std::uint32_t>(payload.size());
        }
        for (const auto &[name, payload] : entries) {
            put_raw(record1, payload);
        }
    }
    auto archives_final = make_archives_five({record0, record1, Bytes(0x40, 0xEE)});
    const Bytes pc_tab = make_pc_tab_five({{10, 0, 0x800}, {20, 1, 0x800}, {30, 2, 0x40}});
    auto reader = ArchiveReader::open_from_memory(pc_tab, archives_final);
    if (!reader.has_value()) {
        INFO(reader.error().format());
    }
    REQUIRE(reader);

    const auto indexed = jc_build_world_archive_index(reader.value());
    REQUIRE(indexed);
    REQUIRE(indexed.value().records_walked == 2);
    REQUIRE(indexed.value().records_skipped == 1);
    REQUIRE(indexed.value().blob_read_failures == 0);

    // The .blo payload: one entry, bytes verbatim.
    REQUIRE(indexed.value().blobs.size() == 1);
    REQUIRE(indexed.value().blobs[0].first == "World.Scene.BLO");
    REQUIRE(indexed.value().blobs[0].second == scene);

    // The asset index: lowercased basenames, first wins.
    const auto &assets = indexed.value().assets;
    REQUIRE(assets.count("prop.lod") == 1);
    REQUIRE(assets.count("prop.rbm") == 1);
    REQUIRE(assets.count("scene.cgd") == 1);
    REQUIRE(assets.count("readme.txt") == 0);
    REQUIRE(assets.at("prop.lod").name == "levels\\prop.LOD");
    REQUIRE(assets.at("prop.rbm").record_index == 1);
    REQUIRE(assets.at("scene.cgd").record_index == 1);

    // The bounded entry reads round-trip through the reader.
    const auto lod_read =
        reader.value().read_entry_bounded(reader.value().table().records()[0], "prop.lod");
    REQUIRE(lod_read);
    REQUIRE(lod_read.value() == lod_bytes);
    const auto missing =
        reader.value().read_entry_bounded(reader.value().table().records()[0], "no_such.lod");
    REQUIRE_FALSE(missing);
    REQUIRE(missing.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("mission assembly: the world archive index keeps the FIRST duplicate basename") {
    // pc0 and pc1 both carry "dup.lod": the index keeps the pc0 entry
    // (record order), the resolver-parity rule for basename lookups.
    Bytes record0;
    Bytes record1;
    {
        const std::vector<std::pair<std::string, Bytes>> entries0 = {
            {"dir_a\\dup.LOD", Bytes{'a'}},
        };
        const std::vector<std::pair<std::string, Bytes>> entries1 = {
            {"dir_b\\dup.lod", Bytes{'b'}},
        };
        auto build = [](Bytes &out, const std::vector<std::pair<std::string, Bytes>> &entries) {
            push_le32(out, 4);
            push_bytes(out, "SARC");
            push_le32(out, static_cast<std::uint32_t>(entries.size()));
            std::uint32_t table_size = 0;
            for (const auto &[name, payload] : entries) {
                table_size += 4 + static_cast<std::uint32_t>(name.size()) + 8;
            }
            push_le32(out, table_size);
            std::uint32_t cursor = 16 + table_size;
            for (const auto &[name, payload] : entries) {
                push_le32(out, static_cast<std::uint32_t>(name.size()));
                push_bytes(out, name);
                push_le32(out, cursor);
                push_le32(out, static_cast<std::uint32_t>(payload.size()));
                cursor += static_cast<std::uint32_t>(payload.size());
            }
            for (const auto &[name, payload] : entries) {
                put_raw(out, payload);
            }
        };
        build(record0, entries0);
        build(record1, entries1);
    }
    auto archives = make_archives_five({record0, record1, Bytes(0x40, 0xEE)});
    const Bytes pc_tab = make_pc_tab_five({{10, 0, 0x800}, {20, 1, 0x800}, {30, 2, 0x40}});
    auto reader = ArchiveReader::open_from_memory(pc_tab, archives);
    REQUIRE(reader);
    const auto indexed = jc_build_world_archive_index(reader.value());
    REQUIRE(indexed);
    REQUIRE(indexed.value().assets.count("dup.lod") == 1);
    REQUIRE(indexed.value().assets.at("dup.lod").record_index == 0);
    REQUIRE(indexed.value().assets.at("dup.lod").name == "dir_a\\dup.LOD");
    // The first-match rule is the resolver's, not a guess: find_entries
    // lists both hits in the same order.
    const std::vector<SarcMatch> matches = reader.value().find_entries("dup.lod");
    REQUIRE(matches.size() == 2);
    REQUIRE(matches[0].name == "dir_a\\dup.LOD");
}

TEST_CASE("content: blo_inventory lists .blo entries in record then entry order") {
    // pc0: two .blo entries (mixed case) + a .lod; pc1: one .BLO; pc2: a
    // non-SARC record (skipped).
    Bytes record0;
    {
        const std::vector<std::pair<std::string, std::string>> entries = {
            {"World.One.BLO", "one"},
            {"levels\\two.lod", "lod"},
            {"World.Three.blo", "three"},
        };
        push_le32(record0, 4);
        push_bytes(record0, "SARC");
        push_le32(record0, static_cast<std::uint32_t>(entries.size()));
        std::uint32_t table_size = 0;
        for (const auto &[name, payload] : entries) {
            table_size += 4 + static_cast<std::uint32_t>(name.size()) + 8;
        }
        push_le32(record0, table_size);
        std::uint32_t cursor = 16 + table_size;
        for (const auto &[name, payload] : entries) {
            push_le32(record0, static_cast<std::uint32_t>(name.size()));
            push_bytes(record0, name);
            push_le32(record0, cursor);
            push_le32(record0, static_cast<std::uint32_t>(payload.size()));
            cursor += static_cast<std::uint32_t>(payload.size());
        }
        for (const auto &[name, payload] : entries) {
            push_bytes(record0, payload);
        }
    }
    Bytes record1;
    {
        const std::vector<std::pair<std::string, std::string>> entries = {
            {"World.Four.Blo", "four"},
        };
        push_le32(record1, 4);
        push_bytes(record1, "SARC");
        push_le32(record1, static_cast<std::uint32_t>(entries.size()));
        const std::uint32_t table_size =
            4 + static_cast<std::uint32_t>(entries[0].first.size()) + 8;
        push_le32(record1, table_size);
        push_le32(record1, static_cast<std::uint32_t>(entries[0].first.size()));
        push_bytes(record1, entries[0].first);
        push_le32(record1, 16 + table_size);
        push_le32(record1, static_cast<std::uint32_t>(entries[0].second.size()));
        push_bytes(record1, entries[0].second);
    }
    auto archives = make_archives_five({record0, record1, Bytes(0x40, 0xEE)});
    const Bytes pc_tab = make_pc_tab_five({{10, 0, 0x800}, {20, 1, 0x800}, {30, 2, 0x40}});
    TempDirGuard guard;
    guard.path = make_fixture_dir(pc_tab, archives);

    auto content = JCGameContent::open(guard.path);
    REQUIRE(content);
    const std::vector<std::string> inventory = content.value().blo_inventory();
    REQUIRE(inventory ==
            std::vector<std::string>{"World.One.BLO", "World.Three.blo", "World.Four.Blo"});

    // Determinism: the same installation inventories identically.
    REQUIRE(content.value().blo_inventory() == inventory);
}

// --- Opt-in corpus check (A1M1 full path) --------------------------------------

TEST_CASE("corpus: A1M1 mission world assembly when JC_GAME_ROOT is set",
          "[mission][corpus][worldassembly]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10): the A1M1
    // mapping pins match tests/cpp/test_mission_world_map.cpp (scene=
    // st_sea_puertoprimobeach.blo, matched_positions=31, distance=1.276,
    // positions=181, rect x443..487 z20..44); this case adds the assembly
    // half: the bounded archive walk, the primary .blo resolve + plan hash
    // stability, the spawn-point census and the terrain chunk count (W1.3:
    // 24 chunks for the A1M1 rect). Enabled only when JC_GAME_ROOT is set.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    auto content = JCGameContent::open(std::filesystem::path(root));
    REQUIRE(content);
    INFO("game root: " << content.value().archive_directory().string());

    // The .blo inventory surface (the reference's build_scene_index walk).
    const std::vector<std::string> inventory = content.value().blo_inventory();
    REQUIRE_FALSE(inventory.empty());
    INFO("blo inventory: " << inventory.size() << " entries");

    const std::shared_ptr<ArchiveReader> &reader = content.value().archive_reader();
    REQUIRE(reader != nullptr);

    // The mission: parsed shipped A1M1 data, no hardcoded script.
    const std::vector<SarcMatch> matches = reader->find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    auto payload = reader->read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);
    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    if (!parsed.has_value()) {
        INFO(parsed.error().format());
    }
    REQUIRE(parsed.has_value());

    // The one bounded walk: inventory payloads + the asset index.
    auto indexed = jc_build_world_archive_index(*reader);
    REQUIRE(indexed);
    const JCWorldArchiveIndex &index = indexed.value();
    INFO("archive walk: records=" << index.records_walked << " skipped=" << index.records_skipped
                                  << " blobs=" << index.blobs.size() << " read failures="
                                  << index.blob_read_failures << " assets=" << index.assets.size());
    REQUIRE_FALSE(index.blobs.empty());
    REQUIRE(index.blob_read_failures == 0);

    // The mapping over the full inventory (reference parity pins).
    std::vector<MissionBloPayload> views;
    views.reserve(index.blobs.size());
    for (const auto &[name, bytes] : index.blobs) {
        views.push_back(MissionBloPayload{name, bytes});
    }
    auto mapped = jc_map_mission_world("A1M1", parsed.value(), views);
    REQUIRE(mapped);
    const MissionWorldMapReport &report = mapped.value();
    INFO(jc_mission_world_map_report(report));
    REQUIRE(report.match.resolved);
    REQUIRE(report.scene == "st_sea_puertoprimobeach.blo");
    REQUIRE_FALSE(report.fallback);
    REQUIRE(report.match.matched_positions == 31U);
    REQUIRE(std::abs(report.match.distance - 1.276f) < 0.002f);
    REQUIRE(report.query_positions == 181U);
    REQUIRE(report.terrain.valid);
    REQUIRE(report.terrain.first_sample_x == 443);
    REQUIRE(report.terrain.last_sample_x == 487);
    REQUIRE(report.terrain.first_sample_z == 20);
    REQUIRE(report.terrain.last_sample_z == 44);
    REQUIRE_FALSE(report.attach_scoped);
    REQUIRE_FALSE(report.cgd_fallback); // A1M1 carries no cgd fallback

    // The primary .blo resolve + parse.
    const std::vector<std::uint8_t> *primary_bytes = nullptr;
    for (const auto &[name, bytes] : index.blobs) {
        if (lower_basename(name) == "st_sea_puertoprimobeach.blo") {
            primary_bytes = &bytes;
            break;
        }
    }
    REQUIRE(primary_bytes != nullptr);
    auto blo = jc_parse_blo(*primary_bytes, "st_sea_puertoprimobeach.blo");
    if (!blo.has_value()) {
        INFO(blo.error().format());
    }
    REQUIRE(blo.has_value());
    INFO("primary .blo: records=" << blo.value().records.size()
                                  << " top-level=" << blo.value().top_level_count
                                  << " nested=" << blo.value().nested_count);
    REQUIRE(blo.value().top_level_count > 0);

    // Asset resolution: the .blo's .lod references -> .lod bytes -> the
    // levels' .rbm references -> .rbm bytes (the bridge's collection rule,
    // at the pure level). Unresolved references stay unresolved (the plan
    // reports them; nothing is fabricated).
    std::map<std::string, std::vector<std::uint8_t>> lod_bytes;
    std::vector<std::string> lod_order;
    std::map<std::string, bool> lod_seen;
    for (const BloRecord &record : blo.value().records) {
        for (const std::string &reference : record.lod_references) {
            const std::string basename(jc_lod_basename(reference));
            if (lod_seen.count(basename) != 0) {
                continue;
            }
            lod_seen[basename] = true;
            lod_order.push_back(basename);
        }
    }
    std::size_t lod_referenced = 0;
    std::size_t lod_resolved = 0;
    for (const std::string &basename : lod_order) {
        ++lod_referenced;
        const auto it = index.assets.find(basename);
        if (it == index.assets.end()) {
            continue;
        }
        auto bytes = reader->read_entry_bounded(reader->table().records()[it->second.record_index],
                                                it->second.name);
        if (!bytes.has_value()) {
            continue;
        }
        ++lod_resolved;
        lod_bytes.emplace(basename, std::move(bytes.value()));
    }
    std::map<std::string, std::vector<std::uint8_t>> rbm_bytes;
    std::vector<std::string> rbm_order;
    std::map<std::string, bool> rbm_seen;
    for (const auto &[basename, bytes] : lod_bytes) {
        auto lod_parsed = jc_parse_lod(bytes, basename);
        if (!lod_parsed.has_value()) {
            continue;
        }
        for (const LodLevel &level : lod_parsed.value().levels) {
            if (level.placeholder) {
                continue;
            }
            const std::string rbm_basename(jc_lod_basename(level.reference));
            if (rbm_seen.count(rbm_basename) != 0) {
                continue;
            }
            rbm_seen[rbm_basename] = true;
            rbm_order.push_back(rbm_basename);
        }
    }
    std::size_t rbm_referenced = 0;
    std::size_t rbm_resolved = 0;
    for (const std::string &basename : rbm_order) {
        ++rbm_referenced;
        const auto it = index.assets.find(basename);
        if (it == index.assets.end()) {
            continue;
        }
        auto bytes = reader->read_entry_bounded(reader->table().records()[it->second.record_index],
                                                it->second.name);
        if (!bytes.has_value()) {
            continue;
        }
        ++rbm_resolved;
        rbm_bytes.emplace(basename, std::move(bytes.value()));
    }
    INFO("asset resolution: lods " << lod_resolved << "/" << lod_referenced << " rbms "
                                   << rbm_resolved << "/" << rbm_referenced);
    REQUIRE(lod_resolved > 0);

    // The assembly plan: placement counts + scene hash stability across two
    // builds (the W1.4 acceptance gate).
    JcWorldAssetLookup lookup;
    lookup.lod = [&lod_bytes](std::string_view basename) {
        return find_bytes(lod_bytes, basename);
    };
    lookup.rbm = [&rbm_bytes](std::string_view basename) {
        return find_bytes(rbm_bytes, basename);
    };
    const JcWorldScenePlan plan_first = jc_plan_world_scene(blo.value(), lookup);
    const JcWorldScenePlan plan_second = jc_plan_world_scene(blo.value(), lookup);
    REQUIRE(plan_first.placed_count == plan_second.placed_count);
    REQUIRE(plan_first.skipped_count == plan_second.skipped_count);
    REQUIRE(plan_first.scene_hash == plan_second.scene_hash);
    REQUIRE(plan_first.placed_count > 0);
    INFO("assembly plan: placed=" << plan_first.placed_count
                                  << " skipped=" << plan_first.skipped_count
                                  << " nested=" << plan_first.nested_reported_count << " hash=0x"
                                  << std::hex << plan_first.scene_hash << std::dec);
    const std::uint64_t combined_first = jc_combine_scene_hashes(plan_first.scene_hash, {}, {});
    const std::uint64_t combined_second = jc_combine_scene_hashes(plan_second.scene_hash, {}, {});
    REQUIRE(combined_first == combined_second);

    // The spawn-point census: derived from the parsed definition (the plan's
    // §1 figures are a cross-check, not an input; the real numbers are
    // reported here).
    const std::vector<JCSpawnPointRef> points = jc_collect_spawn_points(parsed.value());
    std::size_t agents = 0;
    std::size_t vehicles = 0;
    std::size_t objects = 0;
    std::size_t deferred = 0;
    std::size_t previous_object = 0;
    bool first = true;
    for (const JCSpawnPointRef &point : points) {
        switch (point.kind) {
        case ActorKind::agent:
            ++agents;
            break;
        case ActorKind::vehicle:
            ++vehicles;
            break;
        case ActorKind::object:
            ++objects;
            break;
        }
        if (point.deferred) {
            ++deferred;
        }
        // Root order: object indices strictly increase (the mission
        // definition order the mapping/assembly share).
        if (!first) {
            REQUIRE(point.object_index > previous_object);
        }
        previous_object = point.object_index;
        first = false;
    }
    INFO("spawn census: total=" << points.size() << " agents=" << agents << " vehicles=" << vehicles
                                << " objects=" << objects << " deferred=" << deferred);
    REQUIRE(agents > 0);
    REQUIRE(vehicles > 0);

    // Per-agent heading pin against the reference tree's recovered states
    // (jcause-rework out/m11-terrain/off.log `mission.agent[i]` forward rows,
    // in root order; the log is not committed). Each forward is the decoded
    // Matrix4x3 row 0, so the residual must be rounding-only, not a
    // prototype-dependent offset.
    constexpr std::array<std::array<float, 2>, 31> kReferenceAgentForward = {{
        {-0.112f, 0.994f}, {-0.638f, 0.770f}, {-0.638f, 0.770f}, {-0.638f, 0.770f},
        {0.992f, -0.125f}, {0.992f, -0.125f}, {0.992f, -0.125f}, {0.665f, 0.747f},
        {0.665f, 0.747f},  {0.665f, 0.747f},  {0.992f, 0.124f},  {0.992f, 0.124f},
        {-1.000f, 0.015f}, {0.940f, -0.341f}, {0.940f, -0.341f}, {0.940f, -0.341f},
        {0.904f, -0.428f}, {0.904f, -0.428f}, {0.904f, -0.428f}, {0.773f, -0.634f},
        {0.773f, -0.634f}, {0.717f, -0.697f}, {0.591f, -0.807f}, {0.717f, -0.697f},
        {0.591f, -0.807f}, {0.904f, -0.428f}, {0.904f, -0.428f}, {0.904f, -0.428f},
        {0.940f, -0.341f}, {0.940f, -0.341f}, {0.940f, -0.341f},
    }};
    std::size_t agent_index = 0;
    float max_residual_deg = 0.0f;
    for (const JCSpawnPointRef &point : points) {
        if (point.kind != ActorKind::agent) {
            continue;
        }
        REQUIRE(point.has_transform);
        REQUIRE(agent_index < kReferenceAgentForward.size());
        const std::array<float, 2> &forward = kReferenceAgentForward[agent_index];
        const float expected = std::atan2(forward[0], forward[1]);
        float residual = point.transform.yaw - expected;
        constexpr float kPi = 3.14159265358979323846f;
        while (residual > kPi) {
            residual -= 2.0f * kPi;
        }
        while (residual < -kPi) {
            residual += 2.0f * kPi;
        }
        max_residual_deg = std::max(max_residual_deg, std::abs(residual) * 180.0f / kPi);
        ++agent_index;
    }
    REQUIRE(agent_index == kReferenceAgentForward.size());
    INFO("agent heading max residual deg: " << max_residual_deg);
    REQUIRE(max_residual_deg < 1.0f);

    // The terrain rect chunks (W1.3: the A1M1 rect enumerates 24 chunks).
    JCTerrainPlanDesc desc;
    desc.rect = report.terrain;
    auto terrain_plan = jc_build_terrain_plan_from_archive(*reader, desc);
    if (!terrain_plan.has_value()) {
        INFO(terrain_plan.error().format());
    }
    REQUIRE(terrain_plan.has_value());
    INFO("terrain chunks: " << terrain_plan.value().chunks.size()
                            << " water=" << terrain_plan.value().water_level);
    REQUIRE(terrain_plan.value().chunks.size() == 24U);
    REQUIRE(terrain_plan.value().rect_valid);
}
