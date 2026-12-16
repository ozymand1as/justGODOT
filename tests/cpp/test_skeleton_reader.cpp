// SKL v1 skeleton reader tests: synthetic byte fixtures only, so the suite is
// CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md section 3.1 (shipped SKL v1). The optional
// corpus check is an opt-in TEST_CASE at the bottom that skips itself when
// JC_GAME_ROOT is unset; it reads the installation read-only and commits
// nothing.
#include "archive/archive_reader.hpp"
#include "assets/skeleton_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void append_u32(Bytes &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}

void append_name(Bytes &out, std::string_view name) {
    append_u32(out, static_cast<std::uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
}

// Writes raw bits at an absolute offset, extending the record with zeros.
void write_u32_at(Bytes &out, std::size_t at, std::uint32_t value) {
    if (out.size() < at + 4) {
        out.resize(at + 4, 0);
    }
    out[at + 0] = static_cast<std::uint8_t>(value & 0xffu);
    out[at + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    out[at + 2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    out[at + 3] = static_cast<std::uint8_t>((value >> 24) & 0xffu);
}

void write_f32_at(Bytes &out, std::size_t at, float value) {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    write_u32_at(out, at, bits);
}

// --- fixture builder ----------------------------------------------------------

struct SklFixtureBone {
    std::string name;
    std::int32_t parent = -1;
    std::array<float, 3> bind_translation{{0.0f, 0.0f, 0.0f}};
    std::array<float, 16> inverse_bind_matrix{};
};

// Builds a complete SKL v1 record: header, then one record per bone. The
// version and bone count can be overridden to synthesise malformed headers.
Bytes make_skl(const std::vector<SklFixtureBone> &bones, std::uint32_t version = kSklVersion,
               std::optional<std::uint32_t> bone_count_override = std::nullopt) {
    Bytes out;
    out.insert(out.end(), {'S', 'K', 'L'});
    append_u32(out, version);
    append_u32(out, bone_count_override.value_or(static_cast<std::uint32_t>(bones.size())));
    for (const SklFixtureBone &bone : bones) {
        append_name(out, bone.name);
        const std::size_t payload_at = out.size();
        out.resize(payload_at + kSklPayloadBytes, 0);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            write_f32_at(out, payload_at + kSklBindTranslationOffset + axis * 4,
                         bone.bind_translation[axis]);
        }
        write_u32_at(out, payload_at + kSklParentOffset, static_cast<std::uint32_t>(bone.parent));
        for (std::size_t element = 0; element < kSklInverseBindFloats; ++element) {
            write_f32_at(out, payload_at + kSklInverseBindOffset + element * 4,
                         bone.inverse_bind_matrix[element]);
        }
    }
    return out;
}

// A three-bone rig used by the preservation tests: root, child, grandchild.
std::vector<SklFixtureBone> make_fixture_bones() {
    SklFixtureBone root;
    root.name = "root";
    root.parent = -1;
    root.bind_translation = {{0.0f, -0.0f, 0.25f}};
    root.inverse_bind_matrix = {{1.0f, -0.0f, 0.0f, 0.0f, //
                                 0.0f, 1.0f, 0.0f, 0.0f,  //
                                 0.0f, 0.0f, 1.0f, 0.0f,  //
                                 0.0f, -0.25f, 0.0f, 1.0f}};

    SklFixtureBone child;
    child.name = "spine_1";
    child.parent = 0;
    child.bind_translation = {{0.0f, 0.15625f, 0.0f}};
    child.inverse_bind_matrix = {{-1.5f, 2.0f, -0.5f, 65504.0f, //
                                  0.75f, -0.0f, 3.25f, 0.0f,    //
                                  0.0f, 0.0f, 0.0f, 0.0f,       //
                                  0.0f, 0.0f, 0.0f, 0.0f}};

    SklFixtureBone grandchild;
    grandchild.name = "spine_2";
    grandchild.parent = 1;
    grandchild.bind_translation = {{-0.375f, 0.125f, 0.0f}};
    for (std::size_t element = 0; element < kSklInverseBindFloats; ++element) {
        grandchild.inverse_bind_matrix[element] =
            static_cast<float>(static_cast<int>(element) - 8) * 0.25f;
    }
    return {root, child, grandchild};
}

} // namespace

// --- Header validation (docs section 3.1) -------------------------------------

TEST_CASE("SKL rejects a truncated header", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    const Bytes valid = make_skl(bones);
    for (std::size_t size = 0; size < kSklHeaderBytes; ++size) {
        CAPTURE(size);
        const Bytes truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(size));
        auto result = jc_parse_skeleton(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == size);
    }
}

TEST_CASE("SKL rejects bad magic", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    Bytes wrong = make_skl(bones);
    wrong[0] = 'X';
    auto result = jc_parse_skeleton(wrong);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 0);

    wrong = make_skl(bones);
    wrong[0] = 's'; // lowercase is not the shipped magic
    wrong[1] = 'k';
    wrong[2] = 'l';
    result = jc_parse_skeleton(wrong);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("SKL rejects unsupported version", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    for (const std::uint32_t version :
         {std::uint32_t{0}, std::uint32_t{2}, std::uint32_t{0xffffffffu}}) {
        CAPTURE(version);
        auto result = jc_parse_skeleton(make_skl(bones, version));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 3);
        REQUIRE(result.error().reason.find("version") != std::string::npos);
    }
}

TEST_CASE("SKL big-endian duplicate fails version validation", "[skeleton]") {
    // A big-endian v1 record stores the version word as 00 00 00 01; read
    // little-endian it is 0x01000000, which must fail version validation
    // (docs section 3.1).
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    Bytes big_endian = make_skl(bones);
    big_endian[3] = 0x00;
    big_endian[4] = 0x00;
    big_endian[5] = 0x00;
    big_endian[6] = 0x01;
    auto result = jc_parse_skeleton(big_endian);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 3);
}

TEST_CASE("SKL rejects implausible bone count", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();

    SECTION("zero bones") {
        auto result = jc_parse_skeleton(make_skl(bones, kSklVersion, 0));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 7);
    }

    SECTION("above the cap") {
        auto result = jc_parse_skeleton(make_skl(bones, kSklVersion, kSklMaxBones + 1));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 7);
        REQUIRE(result.error().reason.find("implausible bone count") != std::string::npos);
    }

    SECTION("count exceeds the remaining record bytes") {
        // Bound before allocation: three bones cannot back four records.
        auto result = jc_parse_skeleton(make_skl(bones, kSklVersion, 4));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 7);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }
}

TEST_CASE("SKL rejects truncated bone records", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    const Bytes valid = make_skl(bones);

    SECTION("payload runs past the record end") {
        // Six bytes short of the last bone's payload. The bone-count bound
        // (3 * 144 = 432 <= 444 remaining) still passes, so the per-record
        // check is what rejects.
        Bytes truncated(valid.begin(), valid.end() - 6);
        auto result = jc_parse_skeleton(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated bone record") != std::string::npos);
    }

    SECTION("name length word is cut") {
        // A long first name leaves enough slack for the count bound to pass
        // while the second bone's name-length word is cut.
        std::vector<SklFixtureBone> long_names;
        SklFixtureBone first;
        first.name = std::string(kSklMaxNameLength, 'x');
        first.parent = -1;
        SklFixtureBone second;
        second.name = "b";
        second.parent = 0;
        long_names = {first, second};
        const Bytes record = make_skl(long_names);
        // First record: 4 + 256 + 140 = 400 bytes; the second name-length
        // word starts at 11 + 400. Keep 2 bytes of it.
        Bytes truncated(record.begin(), record.begin() + static_cast<std::ptrdiff_t>(11 + 400 + 2));
        auto result = jc_parse_skeleton(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated bone name length") != std::string::npos);
    }

    SECTION("name runs past the record end") {
        // One bone whose 140-byte name is complete but whose payload is cut.
        Bytes out;
        out.insert(out.end(), {'S', 'K', 'L'});
        append_u32(out, kSklVersion);
        append_u32(out, 1);
        append_u32(out, kSklMaxNameLength - 100); // name_len = 156
        out.insert(out.end(), 156, 'x');
        out.resize(out.size() + 100, 0); // payload far too short
        auto result = jc_parse_skeleton(out);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("truncated bone record") != std::string::npos);
    }
}

TEST_CASE("SKL rejects implausible bone name lengths", "[skeleton]") {
    SECTION("zero-length name") {
        Bytes out;
        out.insert(out.end(), {'S', 'K', 'L'});
        append_u32(out, kSklVersion);
        append_u32(out, 1);
        append_u32(out, 0); // name_len = 0
        out.resize(out.size() + kSklPayloadBytes, 0);
        auto result = jc_parse_skeleton(out);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == kSklHeaderBytes);
    }

    SECTION("name length above the cap") {
        Bytes out;
        out.insert(out.end(), {'S', 'K', 'L'});
        append_u32(out, kSklVersion);
        append_u32(out, 1);
        append_u32(out, kSklMaxNameLength + 1);
        // Pad past the bone-count bound so the name-length check is reached.
        out.resize(out.size() + kSklMinimumBoneBytes, 0);
        auto result = jc_parse_skeleton(out);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == kSklHeaderBytes);
        REQUIRE(result.error().reason.find("implausible bone name length") != std::string::npos);
    }

    SECTION("name length overflows the record") {
        Bytes out;
        out.insert(out.end(), {'S', 'K', 'L'});
        append_u32(out, kSklVersion);
        append_u32(out, 1);
        append_u32(out, 0xfffffff0u);
        out.resize(out.size() + kSklPayloadBytes, 0);
        auto result = jc_parse_skeleton(out);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

// --- Parent ordering (docs section 3.1) ----------------------------------------

TEST_CASE("SKL enforces parent ordering", "[skeleton]") {
    SECTION("first bone must be the root") {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[0].parent = 0; // self reference on the first bone
        auto result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == kSklHeaderBytes + 4 + 4 + kSklParentOffset);

        bones[0].parent = -2; // below the root sentinel
        result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("self and forward parents are rejected") {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[1].parent = 1; // self
        auto result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("earlier bone") != std::string::npos);

        bones[1].parent = 2; // forward
        result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("backward parents below -1 are rejected") {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[2].parent = -2;
        auto result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("below -1") != std::string::npos);
    }

    SECTION("a second root bone is structurally accepted") {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[1].parent = -1; // shipped rigs keep one root, but -1 is valid
        auto result = jc_parse_skeleton(make_skl(bones));
        REQUIRE(result.has_value());
        REQUIRE(result.value().bones.size() == 3);
        REQUIRE(result.value().bones[1].parent == -1);
    }

    SECTION("valid earlier-bone parents parse") {
        auto result = jc_parse_skeleton(make_skl(make_fixture_bones()));
        REQUIRE(result.has_value());
        REQUIRE(result.value().bones[0].parent == -1);
        REQUIRE(result.value().bones[1].parent == 0);
        REQUIRE(result.value().bones[2].parent == 1);
    }
}

// --- Preservation (docs section 3.1; plan section 13.1) ------------------------

TEST_CASE("SKL preserves names, bind translations and inverse-bind matrices", "[skeleton]") {
    auto result = jc_parse_skeleton(make_skl(make_fixture_bones()));
    REQUIRE(result.has_value());
    const Skeleton &skeleton = result.value();
    REQUIRE(skeleton.provenance == JCProvenance::decoded);
    REQUIRE(skeleton.bones.size() == 3);

    SECTION("bone names are exposed verbatim for the by-name remap") {
        REQUIRE(skeleton.bones[0].name == "root");
        REQUIRE(skeleton.bones[1].name == "spine_1");
        REQUIRE(skeleton.bones[2].name == "spine_2");
        REQUIRE(jc_skeleton_find_bone(skeleton, "spine_2") == &skeleton.bones[2]);
    }

    SECTION("bind translations are preserved exactly") {
        REQUIRE(skeleton.bones[0].bind_translation[0] == 0.0f);
        REQUIRE(std::signbit(skeleton.bones[0].bind_translation[1])); // -0.0f
        REQUIRE(skeleton.bones[0].bind_translation[2] == 0.25f);
        REQUIRE(skeleton.bones[1].bind_translation[1] == 0.15625f);
        REQUIRE(skeleton.bones[2].bind_translation[0] == -0.375f);
        REQUIRE(skeleton.bones[2].bind_translation[1] == 0.125f);
    }

    SECTION("inverse-bind matrices are preserved, not discarded") {
        // The old native parser dropped these; the reader keeps all 16 floats
        // in stored order (the major-order convention is not established).
        const std::array<float, 16> &root_matrix = skeleton.bones[0].inverse_bind_matrix;
        REQUIRE(root_matrix[0] == 1.0f);
        REQUIRE(std::signbit(root_matrix[1])); // -0.0f survives
        REQUIRE(root_matrix[5] == 1.0f);
        REQUIRE(root_matrix[10] == 1.0f);
        REQUIRE(root_matrix[13] == -0.25f);
        REQUIRE(root_matrix[15] == 1.0f);

        const std::array<float, 16> &child_matrix = skeleton.bones[1].inverse_bind_matrix;
        REQUIRE(child_matrix[0] == -1.5f);
        REQUIRE(child_matrix[1] == 2.0f);
        REQUIRE(child_matrix[2] == -0.5f);
        REQUIRE(child_matrix[3] == 65504.0f); // half maximum finite
        REQUIRE(child_matrix[4] == 0.75f);
        REQUIRE(std::signbit(child_matrix[5])); // -0.0f survives
        REQUIRE(child_matrix[6] == 3.25f);
        for (std::size_t element = 7; element < 16; ++element) {
            REQUIRE(child_matrix[element] == 0.0f);
        }

        const std::array<float, 16> &grandchild_matrix = skeleton.bones[2].inverse_bind_matrix;
        for (std::size_t element = 0; element < kSklInverseBindFloats; ++element) {
            REQUIRE(grandchild_matrix[element] ==
                    static_cast<float>(static_cast<int>(element) - 8) * 0.25f);
        }
    }

    SECTION("non-finite bind translation is rejected") {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[1].bind_translation[0] = std::numeric_limits<float>::quiet_NaN();
        auto result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);

        bones[1].bind_translation[0] = std::numeric_limits<float>::infinity();
        result = jc_parse_skeleton(make_skl(bones));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("SKL rejects trailing bytes after the last bone", "[skeleton]") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    const Bytes valid = make_skl(bones);
    const std::size_t record_bytes = valid.size();
    for (std::size_t extra = 1; extra <= 3; ++extra) {
        CAPTURE(extra);
        Bytes padded = valid;
        padded.insert(padded.end(), extra, 0);
        auto result = jc_parse_skeleton(padded);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == record_bytes);
    }
}

TEST_CASE("SKL find_bone locates bones by name", "[skeleton]") {
    auto result = jc_parse_skeleton(make_skl(make_fixture_bones()));
    REQUIRE(result.has_value());
    const Skeleton &skeleton = result.value();
    REQUIRE(jc_skeleton_find_bone(skeleton, "root") == &skeleton.bones[0]);
    REQUIRE(jc_skeleton_find_bone(skeleton, "spine_1") == &skeleton.bones[1]);
    REQUIRE(jc_skeleton_find_bone(skeleton, "missing") == nullptr);
    REQUIRE(jc_skeleton_find_bone(skeleton, "") == nullptr);

    // Duplicate names keep the first match (shipped rigs are unique).
    std::vector<SklFixtureBone> bones = make_fixture_bones();
    bones[2].name = "spine_1";
    auto duplicated = jc_parse_skeleton(make_skl(bones));
    REQUIRE(duplicated.has_value());
    REQUIRE(jc_skeleton_find_bone(duplicated.value(), "spine_1") == &duplicated.value().bones[1]);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: shipped SKL records parse when JC_GAME_ROOT is set", "[skeleton][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    const std::uint32_t record_ids[] = {kSklKnownRicoRecordId, kSklKnownKc001RecordId};
    const std::size_t expected_bones[] = {22, 33};
    const char *labels[] = {"rico_pc.skl", "KC_001.skl"};
    for (std::size_t which = 0; which < 2; ++which) {
        CAPTURE(labels[which]);
        const auto record = reader.value().find_record(record_ids[which]);
        REQUIRE(record.has_value());
        auto payload = reader.value().read_payload(*record);
        REQUIRE(payload);
        auto skeleton = jc_parse_skeleton(payload.value(), labels[which]);
        if (!skeleton.has_value()) {
            INFO(skeleton.error().format());
        }
        REQUIRE(skeleton.has_value());
        REQUIRE(skeleton.value().bones.size() == expected_bones[which]);
        REQUIRE(skeleton.value().provenance == JCProvenance::decoded);
        // Root at slot 0; every parent references an earlier bone.
        REQUIRE(skeleton.value().bones[0].parent == -1);
        for (std::size_t index = 1; index < skeleton.value().bones.size(); ++index) {
            const std::int32_t parent = skeleton.value().bones[index].parent;
            REQUIRE(parent >= -1);
            REQUIRE(parent < static_cast<std::int32_t>(index));
            REQUIRE_FALSE(skeleton.value().bones[index].name.empty());
        }
        INFO(labels[which] << ": " << skeleton.value().bones.size() << " bones parsed");
    }
}
