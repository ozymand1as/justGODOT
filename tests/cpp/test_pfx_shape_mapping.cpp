// M8 physics stage 2 mapping tests: synthetic PFX byte graphs only (CI-safe),
// plus one opt-in corpus gate that skips itself when JC_GAME_ROOT is unset.
// Coverage (docs/implementation-plan.md sections 7.2/7.3/10;
// docs/decoding-reference.md sections 7.2/7.3/7.7):
// - hkRigidBody member decode with exact-value pins (position, rotation,
//   velocities, inertia tensor diagonal + off-diagonals, COM, mass, damping,
//   friction, restitution, motion/deactivator bytes, shape reference) for
//   hkRigidBody and pfxFloatingRigidBody;
// - every basic shape decode (box half extents + margin, sphere radius,
//   capsule radius + endpoints A/B, convex vertices with the inline walk,
//   list children + filters, transform child + row-major 4x4);
// - structured rejection: too-short payloads, non-finite required values,
//   unresolved references, reference cycles, deferred classes;
// - the COM/shape-offset rule (c = decoded_com - mesh_local_centre, shape
//   offset -c, mesh shift +c) at the rule, plan, desc and world levels;
// - capsule endpoint mapping (midpoint, half length, rotation from +Y);
// - building a JCPhysicsWorld from a synthetic graph and stepping it
//   deterministically (bit-exact, the section 7.9 hash approach);
// - the corpus gate: shipped .pfx/.pfs rigid bodies + basic shapes decode at
//   the documented offsets with zero structural failures, plus the motion
//   byte / tensor / margin / fit histograms that back the labelled
//   conventions.
//
// The corpus case is read-only throughout (bounded reads through jc_archive;
// only counters are retained, never payload bytes).

#include "physics/pfx_shape_mapping.hpp"

#include "archive/archive_reader.hpp"
#include "physics/jc_physics_world.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- Synthetic PFX byte graph builders (test_pfx_reader.cpp conventions) -----

void push_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

std::vector<std::uint8_t> pfx_header() {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'P', 'F', 'X', 0});
    push_u32(out, 1); // version
    push_u32(out, 1); // count (semantics unpinned)
    out.insert(out.end(), 56, 0);
    return out;
}

void push_name(std::vector<std::uint8_t> &out, std::uint32_t index, std::string_view name) {
    push_u32(out, kPfxMagicName);
    push_u32(out, 4 + static_cast<std::uint32_t>(name.size()));
    push_u32(out, index);
    out.insert(out.end(), name.begin(), name.end());
    push_u32(out, kPfxMagicNameEnd);
}

void push_data_a(std::vector<std::uint8_t> &out, std::uint32_t object, std::uint32_t parent,
                 std::uint32_t class_index, const std::vector<std::uint8_t> &payload) {
    push_u32(out, kPfxMagicDataA);
    push_u32(out, static_cast<std::uint32_t>(payload.size()));
    push_u32(out, object);
    push_u32(out, parent);
    push_u32(out, class_index);
    out.insert(out.end(), payload.begin(), payload.end());
    push_u32(out, kPfxMagicDataAEnd);
}

// A minimal graph builder: NAME records + DATA-A objects, parsed back through
// the real reader so every test runs against validated graph bytes.
class GraphBuilder {
public:
    std::uint32_t add_name(std::string_view class_name, std::uint32_t index) {
        push_name(bytes_, index, class_name);
        return index;
    }
    void add_object(std::uint32_t object, std::uint32_t parent, std::uint32_t class_index,
                    const std::vector<std::uint8_t> &payload) {
        push_data_a(bytes_, object, parent, class_index, payload);
    }
    [[nodiscard]] JCResult<PfxGraph> parse() const { return jc_parse_pfx_graph(bytes_, "test"); }

private:
    std::vector<std::uint8_t> bytes_ = pfx_header();
};

// --- Payload byte helpers ------------------------------------------------------

std::vector<std::uint8_t> zeros(std::size_t size) {
    return std::vector<std::uint8_t>(size, 0);
}

void push_u32_at(std::vector<std::uint8_t> &payload, std::size_t offset, std::uint32_t value) {
    if (payload.size() < offset + 4)
        payload.resize(offset + 4, 0);
    payload[offset + 0] = static_cast<std::uint8_t>(value & 0xFFu);
    payload[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    payload[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    payload[offset + 3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

void put_f32(std::vector<std::uint8_t> &payload, std::size_t offset, float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32_at(payload, offset, bits);
}

std::uint32_t read_le_u32_at(std::span<const std::uint8_t> payload, std::size_t offset) {
    return static_cast<std::uint32_t>(payload[offset]) |
           (static_cast<std::uint32_t>(payload[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(payload[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(payload[offset + 3]) << 24);
}

const char *to_string_kind(JCPhysicsPfxShapeKind kind) noexcept {
    switch (kind) {
    case JCPhysicsPfxShapeKind::box:
        return "box";
    case JCPhysicsPfxShapeKind::sphere:
        return "sphere";
    case JCPhysicsPfxShapeKind::capsule:
        return "capsule";
    case JCPhysicsPfxShapeKind::convex_hull:
        return "convex_hull";
    case JCPhysicsPfxShapeKind::compound:
        return "compound";
    case JCPhysicsPfxShapeKind::mesh:
        return "mesh";
    case JCPhysicsPfxShapeKind::deferred:
        return "deferred";
    }
    return "unknown";
}

void put_vec3(std::vector<std::uint8_t> &payload, std::size_t offset, const std::array<float, 3> &v,
              float w_padding = 0.0f) {
    put_f32(payload, offset, v[0]);
    put_f32(payload, offset + 4, v[1]);
    put_f32(payload, offset + 8, v[2]);
    put_f32(payload, offset + 12, w_padding);
}

const float kNaN = std::numeric_limits<float>::quiet_NaN();

// The oil_barrel-style rigid-body fixture (docs section 7.2 members; the
// jcause-rework havok_params tests pin oil_barrel.pfx at mass 200, friction
// 0.6, damping 0/1, COM y 0.564, motion type 4, deactivator 2).
std::vector<std::uint8_t> rb_payload(std::uint32_t shape_object, std::size_t size = 0xC0,
                                     std::uint8_t motion = kPfxMotionTypeDynamic,
                                     float mass = 200.0f,
                                     const std::array<float, 3> &com = {0.0f, 0.564f, 0.0f}) {
    std::vector<std::uint8_t> payload = zeros(size);
    push_u32_at(payload, kPfxRbShapeRef, shape_object);
    put_vec3(payload, kPfxRbPosition, {1.5f, 2.25f, -3.0f}, 99.0f); // w is padding
    put_f32(payload, kPfxRbRotation, 0.125f);
    put_f32(payload, kPfxRbRotation + 4, -0.5f);
    put_f32(payload, kPfxRbRotation + 8, 0.25f);
    put_f32(payload, kPfxRbRotation + 12, 0.75f);
    put_vec3(payload, kPfxRbLinearVelocity, {1.0f, 2.0f, 3.0f});
    put_vec3(payload, kPfxRbAngularVelocity, {4.0f, 5.0f, 6.0f});
    // Inertia tensor matrix3: three vector4 rows, stride 16 (0x60..0x90).
    put_vec3(payload, kPfxRbInertiaTensor, {10.0f, 1.0f, 2.0f});                          // row 0
    put_vec3(payload, kPfxRbInertiaTensor + kPfxRbInertiaRowStride, {3.0f, 20.0f, 4.0f}); // row 1
    put_vec3(payload, kPfxRbInertiaTensor + 2 * kPfxRbInertiaRowStride,
             {5.0f, 6.0f, 30.0f}); // row 2
    put_vec3(payload, kPfxRbCenterOfMass, com);
    put_f32(payload, kPfxRbMass, mass);
    put_f32(payload, kPfxRbLinearDamping, 0.0f);
    put_f32(payload, kPfxRbAngularDamping, 1.0f);
    put_f32(payload, kPfxRbFriction, 0.6f);
    put_f32(payload, kPfxRbRestitution, 0.0f);
    payload[kPfxRbMotionType] = motion;
    payload[kPfxRbDeactivator] = 2;
    return payload;
}

std::vector<std::uint8_t> box_payload(const std::array<float, 3> &extents, float margin = 0.05f) {
    std::vector<std::uint8_t> payload = zeros(kPfxBoxShapeSize);
    put_f32(payload, kPfxBoxMargin, margin);
    put_vec3(payload, kPfxBoxHalfExtents, extents, 7.0f); // w is padding
    return payload;
}

std::vector<std::uint8_t> sphere_payload(float radius) {
    std::vector<std::uint8_t> payload = zeros(kPfxSphereShapeSize);
    put_f32(payload, kPfxSphereRadius, radius);
    return payload;
}

std::vector<std::uint8_t> capsule_payload(float radius, const std::array<float, 3> &a,
                                          const std::array<float, 3> &b) {
    std::vector<std::uint8_t> payload = zeros(kPfxCapsuleShapeSize);
    put_f32(payload, kPfxCapsuleRadius, radius);
    put_vec3(payload, kPfxCapsuleVertexA, a, 3.0f);
    put_vec3(payload, kPfxCapsuleVertexB, b, 4.0f);
    return payload;
}

// Convex fixture: 4 vertices (a tetrahedron) + 2 plane equations, every
// element a vector4 (the shipped element size; the corpus gate pins it).
std::vector<std::uint8_t> convex_payload(std::uint32_t vertex_count = 4,
                                         std::uint32_t plane_count = 2) {
    std::vector<std::uint8_t> payload =
        zeros(kPfxConvexVerticesShapeSize + vertex_count * kPfxVector4Bytes +
              plane_count * kPfxVector4Bytes);
    put_f32(payload, kPfxShapeMargin, 0.05f);
    push_u32_at(payload, kPfxConvexVerticesArray, 0xDEADBEEFu); // stale host pointer
    push_u32_at(payload, kPfxConvexVerticesArray + 4, vertex_count);
    push_u32_at(payload, kPfxConvexVerticesArray + 8, vertex_count); // capacity
    push_u32_at(payload, kPfxConvexPlanesArray, 0xFEEDFACEu);        // stale host pointer
    push_u32_at(payload, kPfxConvexPlanesArray + 4, plane_count);
    push_u32_at(payload, kPfxConvexPlanesArray + 8, plane_count);
    static const std::array<std::array<float, 3>, 4> kTetra{
        {{1.0f, 1.0f, 1.0f}, {1.0f, -1.0f, -1.0f}, {-1.0f, 1.0f, -1.0f}, {-1.0f, -1.0f, 1.0f}}};
    for (std::uint32_t i = 0; i < vertex_count && i < 4; ++i) {
        put_vec3(payload, kPfxConvexInlineStart + i * kPfxVector4Bytes, kTetra[i], 0.5f);
    }
    for (std::uint32_t i = 0; i < plane_count; ++i) {
        put_vec3(payload,
                 kPfxConvexInlineStart + vertex_count * kPfxVector4Bytes + i * kPfxVector4Bytes,
                 {0.0f, 1.0f, 0.0f}, 1.0f);
    }
    return payload;
}

// List fixture: `count` child object references + one filter word each.
std::vector<std::uint8_t> list_payload(const std::vector<std::uint32_t> &children,
                                       const std::vector<std::uint32_t> &filters) {
    std::vector<std::uint8_t> payload =
        zeros(kPfxListShapeSize + children.size() * kPfxU32Bytes + filters.size() * kPfxU32Bytes);
    push_u32_at(payload, kPfxListChildrenArray, 0x1234u); // stale host pointer
    push_u32_at(payload, kPfxListChildrenArray + 4, static_cast<std::uint32_t>(children.size()));
    push_u32_at(payload, kPfxListChildrenArray + 8, static_cast<std::uint32_t>(children.size()));
    push_u32_at(payload, kPfxListFilterArray, 0x5678u);
    push_u32_at(payload, kPfxListFilterArray + 4, static_cast<std::uint32_t>(filters.size()));
    push_u32_at(payload, kPfxListFilterArray + 8, static_cast<std::uint32_t>(filters.size()));
    for (std::size_t i = 0; i < children.size(); ++i) {
        push_u32_at(payload, kPfxListInlineStart + i * kPfxU32Bytes, children[i]);
    }
    for (std::size_t i = 0; i < filters.size(); ++i) {
        push_u32_at(payload,
                    kPfxListInlineStart + children.size() * kPfxU32Bytes + i * kPfxU32Bytes,
                    filters[i]);
    }
    return payload;
}

// Transform fixture: child reference + the row-major 4x4 whose stored rows
// act as the columns of the rotation matrix (docs section 7.3 consumer
// convention). This matrix is -90 degrees about Z (X -> -Y) with translation
// (5, 0, 0) in words 12..14.
std::vector<std::uint8_t> transform_payload(std::uint32_t child) {
    std::vector<std::uint8_t> payload = zeros(kPfxTransformShapeSize);
    push_u32_at(payload, kPfxTransformChild, child);
    put_f32(payload, kPfxTransformMatrix + 0 * 4, 0.0f);
    put_f32(payload, kPfxTransformMatrix + 1 * 4, -1.0f);
    put_f32(payload, kPfxTransformMatrix + 4 * 4, 1.0f);
    put_f32(payload, kPfxTransformMatrix + 5 * 4, 0.0f);
    put_f32(payload, kPfxTransformMatrix + 8 * 4, 0.0f);
    put_f32(payload, kPfxTransformMatrix + 9 * 4, 0.0f);
    put_f32(payload, kPfxTransformMatrix + 10 * 4, 1.0f);
    put_f32(payload, kPfxTransformMatrix + 12 * 4, 5.0f); // translation m12..14
    put_f32(payload, kPfxTransformMatrix + 15 * 4, 1.0f);
    return payload;
}

// --- Step 4 remainder fixtures (BV / MOPP / storage mesh / mesh shape) --------

// BV fixture: bounding proxy @0x04 + detailed child @0x08. hkExtendedBvShape
// carries the 0x10 fixed part (the extended-convex-hull member @0x0C stays
// zero — it is not decoded); hkBvShape is 0x0C.
std::vector<std::uint8_t> bv_payload(std::uint32_t bounding, std::uint32_t child,
                                     bool extended = false) {
    std::vector<std::uint8_t> payload = zeros(extended ? kPfxExtendedBvShapeSize : kPfxBvShapeSize);
    push_u32_at(payload, kPfxBvBounding, bounding);
    push_u32_at(payload, kPfxBvChild, child);
    return payload;
}

// MOPP fixture: collection child @0x04 + moppcode reference @0x08.
std::vector<std::uint8_t> mopp_payload(std::uint32_t child, std::uint32_t code) {
    std::vector<std::uint8_t> payload = zeros(kPfxMoppBvTreeShapeSize);
    push_u32_at(payload, kPfxMoppChild, child);
    push_u32_at(payload, kPfxMoppCode, code);
    return payload;
}

// moppcode fixture: the 0x30-byte frame + big-endian bytecode. The frame is
// self-sized (total_size @0x20 = the full payload size), scale 1, zero
// offset — the header validation of the decoded remaster reader (docs
// section 5.4). build_type @0x24 = 1 (the shipped constant; the walk does
// not validate it).
std::vector<std::uint8_t> mopp_code_payload(const std::vector<std::uint8_t> &bytecode) {
    std::vector<std::uint8_t> payload = zeros(kPfxMoppCodeHeaderSize + bytecode.size());
    put_f32(payload, kPfxMoppCodeScale, 1.0f);
    push_u32_at(payload, kPfxMoppCodeTotalSize, static_cast<std::uint32_t>(payload.size()));
    push_u32_at(payload, 0x24, 1); // build type (shipped constant)
    std::copy(bytecode.begin(), bytecode.end(), payload.begin() + kPfxMoppCodeHeaderSize);
    return payload;
}

// Storage mesh fixture: the triangle soup. Inline elements in member order
// (u32 indices, vector4 vertices, u8 materials) after the 0x2C fixed part.
std::vector<std::uint8_t> storage_mesh_payload(const std::vector<std::array<float, 3>> &vertices,
                                               const std::vector<std::uint32_t> &indices,
                                               const std::vector<std::uint8_t> &materials,
                                               float radius = 0.05f) {
    std::vector<std::uint8_t> payload =
        zeros(kPfxStorageMeshShapeSize + indices.size() * kPfxU32Bytes +
              vertices.size() * kPfxVector4Bytes + materials.size());
    put_f32(payload, kPfxStorageMeshRadius, radius);
    push_u32_at(payload, kPfxStorageMeshIndices, 0xAAAAu); // stale host pointer
    push_u32_at(payload, kPfxStorageMeshIndices + 4, static_cast<std::uint32_t>(indices.size()));
    push_u32_at(payload, kPfxStorageMeshIndices + 8, static_cast<std::uint32_t>(indices.size()));
    push_u32_at(payload, kPfxStorageMeshVertices, 0xBBBBu);
    push_u32_at(payload, kPfxStorageMeshVertices + 4, static_cast<std::uint32_t>(vertices.size()));
    push_u32_at(payload, kPfxStorageMeshVertices + 8, static_cast<std::uint32_t>(vertices.size()));
    push_u32_at(payload, kPfxStorageMeshMaterials, 0xCCCCu);
    push_u32_at(payload, kPfxStorageMeshMaterials + 4,
                static_cast<std::uint32_t>(materials.size()));
    push_u32_at(payload, kPfxStorageMeshMaterials + 8,
                static_cast<std::uint32_t>(materials.size()));
    std::size_t cursor = kPfxStorageMeshInlineStart;
    for (std::uint32_t index : indices) {
        push_u32_at(payload, cursor, index);
        cursor += kPfxU32Bytes;
    }
    for (const std::array<float, 3> &vertex : vertices) {
        put_vec3(payload, cursor, vertex, 0.5f); // w is padding
        cursor += kPfxVector4Bytes;
    }
    for (std::uint8_t material : materials)
        payload[cursor++] = material;
    return payload;
}

// hkMeshShape fixture: the 0xC0 fixed part (radius + scaling; the subpart
// headers stay zero — the pointed buffers are host memory, never serialized).
std::vector<std::uint8_t> mesh_shape_payload(float radius = 0.05f) {
    std::vector<std::uint8_t> payload = zeros(kPfxMeshShapeSize);
    put_f32(payload, kPfxShapeMargin, radius);
    put_vec3(payload, kPfxMeshShapeScaling, {1.0f, 1.0f, 1.0f}, 1.0f);
    return payload;
}

// The tetrahedron vertex set used by the convex fixture, reused by the mesh
// fixtures (4 vertices -> a valid convex hull for the dynamic path; the 4
// face triangles below form a closed, non-degenerate soup for the static
// MeshShape path).
std::vector<std::array<float, 3>> tetra_vertices() {
    return {{1.0f, 1.0f, 1.0f}, {1.0f, -1.0f, -1.0f}, {-1.0f, 1.0f, -1.0f}, {-1.0f, -1.0f, 1.0f}};
}

std::vector<std::uint32_t> tetra_indices() {
    return {0, 1, 2, 0, 3, 1, 0, 2, 3, 1, 3, 2};
}

// The -90 degree about Z quaternion, recomputed with the same operation
// order as the implementation (quat_from_rows + quat_normalize) so the pin
// is bit-exact: tr = 1, s = sqrt(2), q.z = (R[1][0] - R[0][1]) * (0.5 / s)
// = -2 * (0.5 / s), then the normalisation divide.
std::array<float, 4> expected_minus_90_z() {
    const float s = std::sqrt(2.0f);
    const float is = 0.5f / s;
    const std::array<float, 4> q = {0.0f, 0.0f, -2.0f * is, 0.5f * s};
    const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    return {q[0] / length, q[1] / length, q[2] / length, q[3] / length};
}

// Parses a builder graph or fails the test with the error. The graph is
// MOVED out (never copied): PfxGraph payload spans point into its owned
// source_bytes, and only a move keeps them valid.
PfxGraph require_graph(const GraphBuilder &builder) {
    JCResult<PfxGraph> graph = builder.parse();
    REQUIRE(graph.has_value());
    return std::move(graph.value());
}

// One planned body by object index.
const JCPhysicsBodyPlan *find_plan(const std::vector<JCPhysicsBodyPlan> &plans,
                                   std::uint32_t body_object) {
    for (const JCPhysicsBodyPlan &plan : plans) {
        if (plan.body_object == body_object)
            return &plan;
    }
    return nullptr;
}

// Canonical FNV-1a 64 hash over the transform snapshot bytes in handle order
// (the stage 1 / section 9.3 diagnosable state hash approach).
std::uint64_t hash_snapshots(const std::vector<JCPhysicsBodyTransform> &snaps) {
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    for (const JCPhysicsBodyTransform &t : snaps) {
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(&t);
        for (std::size_t i = 0; i < sizeof(t); ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    }
    return hash;
}

std::vector<JCPhysicsBodyTransform> snapshot(const JCPhysicsWorld &world) {
    std::vector<JCPhysicsBodyTransform> out;
    for (std::size_t i = 0; i < world.body_count(); ++i) {
        JCResult<JCPhysicsBodyTransform> result =
            world.get_transform(static_cast<std::uint32_t>(i));
        REQUIRE(result.has_value());
        out.push_back(result.value());
    }
    return out;
}

bool transforms_bit_equal(const JCPhysicsBodyTransform &a, const JCPhysicsBodyTransform &b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

// --- Canonical plan/desc hashes (step 4 remainder determinism gate) -----------
//
// FNV-1a 64 over a fixed field order (no map/wall-clock/iteration-order
// dependence): the decoded shape descriptor and the mapped body descriptor.
// Identical payloads must produce identical hashes (the determinism contract).

struct JcHash {
    std::uint64_t h = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    void raw(const void *data, std::size_t n) {
        const auto *b = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    }
    void u32(std::uint32_t v) { raw(&v, sizeof(v)); }
    void u64(std::uint64_t v) { raw(&v, sizeof(v)); }
    void u8(std::uint8_t v) { raw(&v, sizeof(v)); }
    void f32(float v) { raw(&v, sizeof(v)); }
    void vec3(const std::array<float, 3> &v) {
        f32(v[0]);
        f32(v[1]);
        f32(v[2]);
    }
    void vec4(const std::array<float, 4> &v) {
        f32(v[0]);
        f32(v[1]);
        f32(v[2]);
        f32(v[3]);
    }
    void str(std::string_view s) {
        u64(s.size());
        raw(s.data(), s.size());
    }
};

void hash_shape_child(JcHash &jh, const JCPhysicsPfxShapeDesc::Child &c) {
    jh.u32(static_cast<std::uint32_t>(c.kind));
    jh.vec3(c.half_extents);
    jh.f32(c.radius);
    jh.vec3(c.capsule_a);
    jh.vec3(c.capsule_b);
    jh.u64(c.vertices.size());
    for (const auto &v : c.vertices)
        jh.vec3(v);
    jh.vec3(c.offset);
    jh.vec4(c.rotation);
    for (float word : c.source_matrix)
        jh.f32(word);
    jh.u32(c.filter_info);
}

std::uint64_t hash_shape_desc(const JCPhysicsPfxShapeDesc &d) {
    JcHash jh;
    jh.u32(static_cast<std::uint32_t>(d.kind));
    jh.u32(d.object_index);
    jh.str(d.class_name);
    jh.vec3(d.half_extents);
    jh.f32(d.radius);
    jh.vec3(d.capsule_a);
    jh.vec3(d.capsule_b);
    jh.u64(d.vertices.size());
    for (const auto &v : d.vertices)
        jh.vec3(v);
    jh.u64(d.indices.size());
    for (std::uint32_t index : d.indices)
        jh.u32(index);
    jh.u64(d.materials.size());
    for (std::uint8_t material : d.materials)
        jh.u8(material);
    jh.u64(d.children.size());
    for (const auto &child : d.children)
        hash_shape_child(jh, child);
    jh.str(d.deferred_reason);
    jh.u64(d.record_offset);
    jh.u32(d.bounding_object);
    jh.u8(d.bounding_broad_phase_only ? 1 : 0);
    jh.u32(d.mopp_terminal);
    return jh.h;
}

std::uint64_t hash_body_desc(const JCPhysicsBodyDesc &d) {
    JcHash jh;
    jh.u32(static_cast<std::uint32_t>(d.shape));
    jh.u32(static_cast<std::uint32_t>(d.motion));
    jh.vec3(d.box_half_extents);
    jh.f32(d.sphere_radius);
    jh.vec3(d.position);
    jh.vec4(d.rotation);
    jh.f32(d.mass);
    jh.u32(d.stable_ordinal);
    jh.f32(d.capsule_radius);
    jh.f32(d.capsule_half_height);
    jh.vec4(d.capsule_axis_rotation);
    jh.vec3(d.capsule_offset);
    jh.f32(d.convex_radius);
    jh.u64(d.convex_vertices.size());
    for (const auto &v : d.convex_vertices)
        jh.vec3(v);
    jh.u64(d.compound_children.size());
    for (const auto &child : d.compound_children) {
        jh.u32(static_cast<std::uint32_t>(child.shape));
        jh.vec3(child.half_extents);
        jh.f32(child.radius);
        jh.f32(child.capsule_half_height);
        jh.vec4(child.capsule_axis_rotation);
        jh.vec3(child.offset);
        jh.vec4(child.rotation);
        jh.u64(child.convex_vertices.size());
        for (const auto &v : child.convex_vertices)
            jh.vec3(v);
        jh.f32(child.convex_radius);
    }
    jh.u64(d.mesh_vertices.size());
    for (const auto &v : d.mesh_vertices)
        jh.vec3(v);
    jh.u64(d.mesh_indices.size());
    for (std::uint32_t index : d.mesh_indices)
        jh.u32(index);
    jh.u64(d.mesh_materials.size());
    for (std::uint8_t material : d.mesh_materials)
        jh.u8(material);
    jh.vec3(d.shape_offset);
    jh.f32(d.friction);
    jh.f32(d.restitution);
    jh.f32(d.linear_damping);
    jh.f32(d.angular_damping);
    jh.vec3(d.linear_velocity);
    jh.vec3(d.angular_velocity);
    jh.u8(d.provided_inertia ? 1 : 0);
    jh.vec3(d.inertia_diagonal);
    jh.u8(d.water_proxy ? 1 : 0);
    return jh.h;
}

std::string lower_extension(std::string_view name) {
    const std::size_t slash = name.find_last_of("/\\");
    std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const std::size_t dot = base.find_last_of('.');
    if (dot == std::string_view::npos)
        return {};
    std::string extension;
    for (std::size_t i = dot; i < base.size(); ++i) {
        char character = base[i];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        extension.push_back(character);
    }
    return extension;
}

} // namespace

// --- Layer 1: rigid-body member decode -----------------------------------------

TEST_CASE("pfx mapping: hkRigidBody members decode with exact values", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_object(10, kPfxNoParent, 0, rb_payload(11));
    const PfxGraph graph = require_graph(builder);

    const PfxObject *object = graph.find_object(10);
    REQUIRE(object != nullptr);
    JCResult<JCPhysicsRigidBodyDesc> result =
        jc_pfx_decode_rigid_body(object->payload, object->class_name, object->object_index);
    REQUIRE(result.has_value());
    const JCPhysicsRigidBodyDesc &body = result.value();

    REQUIRE(body.object_index == 10);
    REQUIRE(!body.is_floating);
    REQUIRE(body.has_shape_reference);
    REQUIRE(body.shape_object == 11);
    // Exact-value pins: the payload round-trips the same float bits.
    REQUIRE(body.position == std::array<float, 3>{1.5f, 2.25f, -3.0f});
    REQUIRE(body.rotation == std::array<float, 4>{0.125f, -0.5f, 0.25f, 0.75f});
    REQUIRE(body.linear_velocity == std::array<float, 3>{1.0f, 2.0f, 3.0f});
    REQUIRE(body.angular_velocity == std::array<float, 3>{4.0f, 5.0f, 6.0f});
    // The matrix3 keeps all nine words; the diagonal is [0], [4], [8].
    REQUIRE(body.inertia_tensor ==
            std::array<float, 9>{10.0f, 1.0f, 2.0f, 3.0f, 20.0f, 4.0f, 5.0f, 6.0f, 30.0f});
    REQUIRE(body.center_of_mass == std::array<float, 3>{0.0f, 0.564f, 0.0f});
    REQUIRE(body.mass == 200.0f);
    REQUIRE(body.linear_damping == 0.0f);
    REQUIRE(body.angular_damping == 1.0f);
    REQUIRE(body.friction == 0.6f);
    REQUIRE(body.restitution == 0.0f);
    REQUIRE(body.motion_type == kPfxMotionTypeDynamic);
    REQUIRE(body.deactivator == 2);
}

TEST_CASE("pfx mapping: pfxFloatingRigidBody decodes the base part", "[physics][pfx-mapping]") {
    // 0xD0 fixed size: the base rigid-body part plus the deferred buoyancy
    // component at 0xC0 (docs section 7.2).
    GraphBuilder builder;
    builder.add_name(kPfxClassNameFloatingRigidBody, 0);
    builder.add_object(10, kPfxNoParent, 0, rb_payload(0xFFFFFFFFu, kPfxFloatingRigidBodySize));
    const PfxGraph graph = require_graph(builder);

    const PfxObject *object = graph.find_object(10);
    REQUIRE(object != nullptr);
    JCResult<JCPhysicsRigidBodyDesc> result =
        jc_pfx_decode_rigid_body(object->payload, object->class_name, object->object_index);
    REQUIRE(result.has_value());
    REQUIRE(result.value().is_floating);
    REQUIRE(result.value().mass == 200.0f);
    REQUIRE(!result.value().has_shape_reference); // 0xFFFFFFFF = no shape
    REQUIRE(result.value().position == std::array<float, 3>{1.5f, 2.25f, -3.0f});
}

TEST_CASE("pfx mapping: rigid-body payloads too short are rejected", "[physics][pfx-mapping]") {
    const std::vector<std::uint8_t> short_payload = zeros(kPfxRigidBodySize - 1);
    JCResult<JCPhysicsRigidBodyDesc> result =
        jc_pfx_decode_rigid_body(short_payload, kPfxClassNameRigidBody, 10);
    REQUIRE(!result.has_value());
    REQUIRE(result.error().code == JCErrorCode::out_of_range);

    // An unknown class is an argument error, not a payload error.
    JCResult<JCPhysicsRigidBodyDesc> unknown =
        jc_pfx_decode_rigid_body(zeros(0xD0), "hkNotARigidBody", 10);
    REQUIRE(!unknown.has_value());
    REQUIRE(unknown.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("pfx mapping: non-finite required values are rejected", "[physics][pfx-mapping]") {
    // Position lane NaN.
    std::vector<std::uint8_t> payload = rb_payload(11);
    put_f32(payload, kPfxRbPosition + 4, kNaN);
    REQUIRE(!jc_pfx_decode_rigid_body(payload, kPfxClassNameRigidBody, 10).has_value());
    // Mass NaN.
    payload = rb_payload(11);
    put_f32(payload, kPfxRbMass, kNaN);
    JCResult<JCPhysicsRigidBodyDesc> mass =
        jc_pfx_decode_rigid_body(payload, kPfxClassNameRigidBody, 10);
    REQUIRE(!mass.has_value());
    REQUIRE(mass.error().code == JCErrorCode::invalid_argument);
    // Inertia off-diagonal NaN: still rejected (all nine words required).
    payload = rb_payload(11);
    put_f32(payload, kPfxRbInertiaTensor + 4, kNaN);
    REQUIRE(!jc_pfx_decode_rigid_body(payload, kPfxClassNameRigidBody, 10).has_value());
    // COM lane NaN.
    payload = rb_payload(11);
    put_f32(payload, kPfxRbCenterOfMass + 8, kNaN);
    REQUIRE(!jc_pfx_decode_rigid_body(payload, kPfxClassNameRigidBody, 10).has_value());
}

// --- Layer 1: shape decodes ------------------------------------------------------

TEST_CASE("pfx mapping: box shape decodes half extents and margin", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_object(20, kPfxNoParent, 0, box_payload({0.5f, 1.0f, 0.25f}));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 20);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(result.value().half_extents == std::array<float, 3>{0.5f, 1.0f, 0.25f});
    REQUIRE(result.value().radius == 0.05f); // the universal corpus margin
    REQUIRE(result.value().object_index == 20);

    // Too short: rejected with the payload size in the reason.
    GraphBuilder truncated;
    truncated.add_name(kPfxClassNameBoxShape, 0);
    truncated.add_object(20, kPfxNoParent, 0, zeros(kPfxBoxShapeSize - 4));
    const PfxGraph truncated_graph = require_graph(truncated);
    JCResult<JCPhysicsPfxShapeDesc> bad = jc_pfx_decode_shape_tree(truncated_graph, 20);
    REQUIRE(!bad.has_value());
    REQUIRE(bad.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("pfx mapping: sphere shape decodes radius", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameSphereShape, 0);
    builder.add_object(21, kPfxNoParent, 0, sphere_payload(0.4f));
    const PfxGraph graph = require_graph(builder);
    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 21);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::sphere);
    REQUIRE(result.value().radius == 0.4f);
}

TEST_CASE("pfx mapping: capsule shape decodes radius and endpoints", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameCapsuleShape, 0);
    builder.add_object(22, kPfxNoParent, 0,
                       capsule_payload(0.25f, {0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}));
    const PfxGraph graph = require_graph(builder);
    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 22);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::capsule);
    REQUIRE(result.value().radius == 0.25f);
    REQUIRE(result.value().capsule_a == std::array<float, 3>{0.0f, -1.0f, 0.0f});
    REQUIRE(result.value().capsule_b == std::array<float, 3>{0.0f, 1.0f, 0.0f});
}

TEST_CASE("pfx mapping: convex vertices decode with the inline walk", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameConvexVerticesShape, 0);
    builder.add_object(23, kPfxNoParent, 0, convex_payload(4, 2));
    const PfxGraph graph = require_graph(builder);
    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 23);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::convex_hull);
    REQUIRE(result.value().radius == 0.05f);
    REQUIRE(result.value().vertices.size() == 4);
    REQUIRE(result.value().vertices[0] == std::array<float, 3>{1.0f, 1.0f, 1.0f});
    REQUIRE(result.value().vertices[1] == std::array<float, 3>{1.0f, -1.0f, -1.0f});
    REQUIRE(result.value().vertices[2] == std::array<float, 3>{-1.0f, 1.0f, -1.0f});
    REQUIRE(result.value().vertices[3] == std::array<float, 3>{-1.0f, -1.0f, 1.0f});

    // A count that does not fit the inline tail is rejected before any
    // element byte is touched.
    std::vector<std::uint8_t> oversized = convex_payload(4, 2);
    push_u32_at(oversized, kPfxConvexVerticesArray + 4, 1000);
    GraphBuilder bad_builder;
    bad_builder.add_name(kPfxClassNameConvexVerticesShape, 0);
    bad_builder.add_object(23, kPfxNoParent, 0, oversized);
    const PfxGraph bad_graph = require_graph(bad_builder);
    JCResult<JCPhysicsPfxShapeDesc> bad = jc_pfx_decode_shape_tree(bad_graph, 23);
    REQUIRE(!bad.has_value());
    REQUIRE(bad.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("pfx mapping: list shape flattens children with filters", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameListShape, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_name(kPfxClassNameSphereShape, 2);
    builder.add_object(30, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    builder.add_object(31, kPfxNoParent, 2, sphere_payload(0.25f));
    builder.add_object(32, kPfxNoParent, 0, list_payload({30, 31}, {0x00FB0007u, 0x00CE0007u}));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 32);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::compound);
    REQUIRE(result.value().children.size() == 2);
    REQUIRE(result.value().children[0].kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(result.value().children[0].half_extents == std::array<float, 3>{0.5f, 0.5f, 0.5f});
    REQUIRE(result.value().children[1].kind == JCPhysicsPfxShapeKind::sphere);
    REQUIRE(result.value().children[1].radius == 0.25f);
    // The per-child filter words are preserved verbatim (unused at this
    // stage; collision filters are deferred, docs section 7.6).
    REQUIRE(result.value().children[0].filter_info == 0x00FB0007u);
    REQUIRE(result.value().children[1].filter_info == 0x00CE0007u);
    // Bare primitives carry no transform provenance.
    REQUIRE(result.value().children[0].source_matrix == std::array<float, 16>{});
}

TEST_CASE("pfx mapping: nested lists flatten into primitives", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameListShape, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_name(kPfxClassNameSphereShape, 2);
    builder.add_object(40, kPfxNoParent, 1, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(41, kPfxNoParent, 2, sphere_payload(0.5f));
    builder.add_object(42, kPfxNoParent, 2, sphere_payload(0.25f));
    builder.add_object(43, kPfxNoParent, 0, list_payload({41, 42}, {0, 0}));
    builder.add_object(44, kPfxNoParent, 0, list_payload({40, 43}, {0, 0}));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 44);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::compound);
    REQUIRE(result.value().children.size() == 3);
    REQUIRE(result.value().children[0].kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(result.value().children[1].kind == JCPhysicsPfxShapeKind::sphere);
    REQUIRE(result.value().children[2].kind == JCPhysicsPfxShapeKind::sphere);
}

TEST_CASE("pfx mapping: transform shape is transparent with composed placement",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameTransformShape, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_object(50, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    builder.add_object(51, kPfxNoParent, 0, transform_payload(50));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> result = jc_pfx_decode_shape_tree(graph, 51);
    REQUIRE(result.has_value());
    REQUIRE(result.value().kind == JCPhysicsPfxShapeKind::compound);
    REQUIRE(result.value().children.size() == 1);
    const JCPhysicsPfxShapeDesc::Child &child = result.value().children[0];
    REQUIRE(child.kind == JCPhysicsPfxShapeKind::box);
    // Translation lives in words 12..14 of the stored 4x4.
    REQUIRE(child.offset == std::array<float, 3>{5.0f, 0.0f, 0.0f});
    // The stored rows act as the columns of the rotation matrix: this is
    // -90 degrees about Z (bit-exact against the same operation order).
    REQUIRE(child.rotation == expected_minus_90_z());
    // The raw matrix is preserved for provenance.
    REQUIRE(child.source_matrix[12] == 5.0f);
    REQUIRE(child.source_matrix[1] == -1.0f);
    REQUIRE(child.source_matrix[4] == 1.0f);
    REQUIRE(child.source_matrix[10] == 1.0f);
    REQUIRE(child.source_matrix[15] == 1.0f);
    REQUIRE(child.source_matrix[0] == 0.0f);
}

TEST_CASE("pfx mapping: deferred classes are reported, not errors", "[physics][pfx-mapping]") {
    // Step 4 remainder: hkStorageMeshShape, hkMoppBvTreeShape and
    // hkExtendedBvShape/hkBvShape are decoded (their own test cases below);
    // hkMultiSphereShape is the class still deferred at this stage, so it
    // carries the "reported, not errors" gate here.
    GraphBuilder builder;
    builder.add_name(kPfxClassNameMultiSphereShape, 0);
    builder.add_name(kPfxClassNameListShape, 1);
    builder.add_name(kPfxClassNameBoxShape, 2);
    builder.add_object(60, kPfxNoParent, 0, zeros(0x10));
    builder.add_object(61, kPfxNoParent, 2, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(62, kPfxNoParent, 1, list_payload({60, 61}, {0, 0}));
    const PfxGraph graph = require_graph(builder);

    // A bare deferred class decodes as deferred with a reason.
    JCResult<JCPhysicsPfxShapeDesc> bare = jc_pfx_decode_shape_tree(graph, 60);
    REQUIRE(bare.has_value());
    REQUIRE(bare.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(bare.value().deferred_reason.find("hkMultiSphereShape") != std::string::npos);

    // A list reaching a deferred child is deferred as a whole (fail closed,
    // never partially mapped).
    JCResult<JCPhysicsPfxShapeDesc> list = jc_pfx_decode_shape_tree(graph, 62);
    REQUIRE(list.has_value());
    REQUIRE(list.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(list.value().deferred_reason.find("hkMultiSphereShape") != std::string::npos);
    REQUIRE(list.value().children.empty());
}

TEST_CASE("pfx mapping: unresolved references and cycles are structured errors",
          "[physics][pfx-mapping]") {
    // Unresolved child reference.
    GraphBuilder missing;
    missing.add_name(kPfxClassNameListShape, 0);
    missing.add_object(70, kPfxNoParent, 0, list_payload({999}, {0}));
    const PfxGraph missing_graph = require_graph(missing);
    JCResult<JCPhysicsPfxShapeDesc> missing_result = jc_pfx_decode_shape_tree(missing_graph, 70);
    REQUIRE(!missing_result.has_value());
    REQUIRE(missing_result.error().code == JCErrorCode::malformed);

    // A list referencing itself is a cycle.
    GraphBuilder cyclic;
    cyclic.add_name(kPfxClassNameListShape, 0);
    cyclic.add_object(71, kPfxNoParent, 0, list_payload({71}, {0}));
    const PfxGraph cyclic_graph = require_graph(cyclic);
    JCResult<JCPhysicsPfxShapeDesc> cycle = jc_pfx_decode_shape_tree(cyclic_graph, 71);
    REQUIRE(!cycle.has_value());
    REQUIRE(cycle.error().code == JCErrorCode::malformed);
    REQUIRE(cycle.error().reason.find("cycle") != std::string::npos);

    // An unknown root object index is malformed.
    JCResult<JCPhysicsPfxShapeDesc> absent = jc_pfx_decode_shape_tree(cyclic_graph, 12345);
    REQUIRE(!absent.has_value());
    REQUIRE(absent.error().code == JCErrorCode::malformed);
}

// --- Layer 2: the plan seam --------------------------------------------------------

TEST_CASE("pfx mapping: COM/shape-offset rule computes c, -c and +c", "[physics][pfx-mapping]") {
    // c = decoded_com - mesh_local_centre; shape offset -c; mesh shift +c
    // (docs section 7.7).
    const JCPhysicsComRule rule = jc_pfx_com_rule({0.0f, 0.5f, 0.0f}, {0.0f, 0.25f, 0.0f});
    REQUIRE(rule.c == std::array<float, 3>{0.0f, 0.25f, 0.0f});
    REQUIRE(rule.shape_offset == std::array<float, 3>{0.0f, -0.25f, 0.0f});
    REQUIRE(rule.mesh_shift == std::array<float, 3>{0.0f, 0.25f, 0.0f});

    // The zero-mesh-centre default (every stage 2 body): c = decoded COM.
    const JCPhysicsComRule zero = jc_pfx_com_rule({1.0f, -2.0f, 3.0f}, {0.0f, 0.0f, 0.0f});
    REQUIRE(zero.c == std::array<float, 3>{1.0f, -2.0f, 3.0f});
    REQUIRE(zero.shape_offset == std::array<float, 3>{-1.0f, 2.0f, -3.0f});
    REQUIRE(zero.mesh_shift == zero.c);
}

TEST_CASE("pfx mapping: plans map motion bytes, COM rule and skips", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_name(kPfxClassNameSphereShape, 2);
    builder.add_object(80, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    builder.add_object(81, kPfxNoParent, 2, sphere_payload(0.5f));
    // Dynamic box (motion 4): mappable.
    builder.add_object(82, kPfxNoParent, 0, rb_payload(80));
    // Unmapped motion byte: skipped with a named reason.
    builder.add_object(83, kPfxNoParent, 0, rb_payload(81, 0xC0, 0));
    // Dynamic with mass 0: skipped.
    builder.add_object(84, kPfxNoParent, 0, rb_payload(81, 0xC0, kPfxMotionTypeDynamic, 0.0f));
    // No shape reference: skipped.
    builder.add_object(85, kPfxNoParent, 0, rb_payload(0xFFFFFFFFu));
    // Unresolved shape reference: skipped.
    builder.add_object(86, kPfxNoParent, 0, rb_payload(999));
    const PfxGraph graph = require_graph(builder);

    const std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    REQUIRE(plans.size() == 5);

    const JCPhysicsBodyPlan *box = find_plan(plans, 82);
    REQUIRE(box != nullptr);
    REQUIRE(box->skip_reason.empty());
    REQUIRE(box->motion == JCPhysicsMotionKind::dynamic);
    // COM (0, 0.564, 0), zero mesh centre: shape offset -c, mesh shift +c.
    REQUIRE(box->shape_offset == std::array<float, 3>{0.0f, -0.564f, 0.0f});
    REQUIRE(box->mesh_shift == std::array<float, 3>{0.0f, 0.564f, 0.0f});
    REQUIRE(box->shape.kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(box->body.mass == 200.0f);

    const JCPhysicsBodyPlan *unmapped = find_plan(plans, 83);
    REQUIRE(unmapped != nullptr);
    REQUIRE(unmapped->skip_reason.find("unmapped motion type byte 0") != std::string::npos);

    const JCPhysicsBodyPlan *no_mass = find_plan(plans, 84);
    REQUIRE(no_mass != nullptr);
    REQUIRE(no_mass->skip_reason == "dynamic body mass must be > 0");

    const JCPhysicsBodyPlan *no_shape = find_plan(plans, 85);
    REQUIRE(no_shape != nullptr);
    REQUIRE(no_shape->skip_reason.find("no shape reference") != std::string::npos);

    const JCPhysicsBodyPlan *unresolved = find_plan(plans, 86);
    REQUIRE(unresolved != nullptr);
    REQUIRE(unresolved->skip_reason.find("does not resolve") != std::string::npos);

    // Overriding the mesh centre re-runs the rule (the future mesh step).
    JCPhysicsBodyPlan mutable_box = *box;
    mutable_box.mesh_local_centre = {0.0f, 0.064f, 0.0f};
    jc_pfx_apply_com_rule(mutable_box);
    REQUIRE(mutable_box.shape_offset == std::array<float, 3>{0.0f, -0.5f, 0.0f});
    REQUIRE(mutable_box.mesh_shift == std::array<float, 3>{0.0f, 0.5f, 0.0f});
}

TEST_CASE("pfx mapping: motion byte mapping table is pinned", "[physics][pfx-mapping]") {
    // Labelled convention backed by the corpus gate histogram (see the
    // header comment): 4 = dynamic, 7 = static_, everything else unmapped.
    JCPhysicsMotionKind kind = JCPhysicsMotionKind::dynamic;
    REQUIRE(jc_pfx_motion_kind(kPfxMotionTypeDynamic, kind));
    REQUIRE(kind == JCPhysicsMotionKind::dynamic);
    REQUIRE(jc_pfx_motion_kind(kPfxMotionTypeStatic, kind));
    REQUIRE(kind == JCPhysicsMotionKind::static_);
    for (std::uint8_t unmapped : {0, 1, 2, 3, 5, 6, 8, 255}) {
        REQUIRE(!jc_pfx_motion_kind(unmapped, kind));
    }
}

TEST_CASE("pfx mapping: static motion bytes build static bodies", "[physics][pfx-mapping]") {
    // Motion byte 7 (the shipped static level-geometry value): zero mass and
    // a zero tensor are fine for a static body; the body is immovable.
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_object(120, kPfxNoParent, 1, box_payload({4.0f, 0.5f, 4.0f}));
    std::vector<std::uint8_t> payload =
        rb_payload(120, 0xC0, kPfxMotionTypeStatic, 0.0f, {0.0f, 0.0f, 0.0f});
    put_vec3(payload, kPfxRbPosition, {0.0f, -0.5f, 0.0f}); // top surface at y = 0
    put_vec3(payload, kPfxRbInertiaTensor, {0.0f, 0.0f, 0.0f});
    put_vec3(payload, kPfxRbInertiaTensor + kPfxRbInertiaRowStride, {0.0f, 0.0f, 0.0f});
    put_vec3(payload, kPfxRbInertiaTensor + 2 * kPfxRbInertiaRowStride, {0.0f, 0.0f, 0.0f});
    builder.add_object(121, kPfxNoParent, 0, payload);
    const PfxGraph graph = require_graph(builder);

    JCPhysicsWorld world;
    JCResult<JCPhysicsPopulateSummary> summary = jc_pfx_populate_world(world, graph);
    REQUIRE(summary.has_value());
    REQUIRE(summary.value().bodies_created == 1);
    REQUIRE(summary.value().skipped.empty());

    JCResult<JCPhysicsBodyTransform> before = world.get_transform(0);
    REQUIRE(before.has_value());
    for (int i = 0; i < 240; ++i)
        REQUIRE(world.step());
    JCResult<JCPhysicsBodyTransform> after = world.get_transform(0);
    REQUIRE(after.has_value());
    // Immovable: bit-identical over 2 s of steps.
    REQUIRE(transforms_bit_equal(before.value(), after.value()));
    // The static ordinal range of docs section 7.9.
    std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    REQUIRE(plans.size() == 1);
    REQUIRE(plans[0].motion == JCPhysicsMotionKind::static_);
    jc_pfx_assign_stable_ordinals(plans);
    REQUIRE(plans[0].stable_ordinal == 0x110000);
}

TEST_CASE("pfx mapping: stable ordinals stamp in plan order", "[physics][pfx-mapping]") {
    // docs section 7.9: dynamic props 0x150000 + n in plan order; a stamped
    // ordinal is kept; skipped plans are never stamped.
    std::vector<JCPhysicsBodyPlan> plans(3);
    plans[0].body_object = 1;
    plans[0].motion = JCPhysicsMotionKind::dynamic;
    plans[1].body_object = 2;
    plans[1].motion = JCPhysicsMotionKind::dynamic;
    plans[1].stable_ordinal = 0x150099; // caller-stamped: kept
    plans[2].body_object = 3;
    plans[2].motion = JCPhysicsMotionKind::dynamic;
    plans[2].skip_reason = "skipped";
    jc_pfx_assign_stable_ordinals(plans);
    REQUIRE(plans[0].stable_ordinal == 0x150000);
    REQUIRE(plans[1].stable_ordinal == 0x150099);
    REQUIRE(plans[2].stable_ordinal == 0);

    // The static branch of the stamp policy (a manually built plan: the
    // motion byte mapping has no static evidence yet, see the corpus gate).
    std::vector<JCPhysicsBodyPlan> statics(2);
    statics[0].motion = JCPhysicsMotionKind::static_;
    statics[1].motion = JCPhysicsMotionKind::static_;
    jc_pfx_assign_stable_ordinals(statics);
    REQUIRE(statics[0].stable_ordinal == 0x110000);
    REQUIRE(statics[1].stable_ordinal == 0x110001);
}

TEST_CASE("pfx mapping: axis rotation from +Y is deterministic", "[physics][pfx-mapping]") {
    // +Y: identity.
    JCResult<std::array<float, 4>> up = jc_pfx_axis_rotation_from_plus_y({0.0f, 1.0f, 0.0f});
    REQUIRE(up.has_value());
    REQUIRE(up.value() == std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f});
    // -Y: the antiparallel branch, 180 degrees about X.
    JCResult<std::array<float, 4>> down = jc_pfx_axis_rotation_from_plus_y({0.0f, -1.0f, 0.0f});
    REQUIRE(down.has_value());
    REQUIRE(down.value() == std::array<float, 4>{1.0f, 0.0f, 0.0f, 0.0f});
    // +X: -90 degrees about Z (takes +Y onto +X). The axis path computes
    // (0, 0, -1, 1) / sqrt(2) directly — a different operation order than
    // the transform-matrix path, so the pin is its own bit-exact value.
    JCResult<std::array<float, 4>> right = jc_pfx_axis_rotation_from_plus_y({1.0f, 0.0f, 0.0f});
    REQUIRE(right.has_value());
    const float sqrt2 = std::sqrt(2.0f);
    REQUIRE(right.value() == std::array<float, 4>{0.0f, 0.0f, -1.0f / sqrt2, 1.0f / sqrt2});
    // +Z: +90 degrees about X (takes +Y onto +Z).
    const float s = std::sqrt(2.0f);
    JCResult<std::array<float, 4>> forward = jc_pfx_axis_rotation_from_plus_y({0.0f, 0.0f, 1.0f});
    REQUIRE(forward.has_value());
    REQUIRE(forward.value() == std::array<float, 4>{1.0f / s, 0.0f, 0.0f, 1.0f / s});
    // Zero-length and non-finite axes are rejected.
    REQUIRE(!jc_pfx_axis_rotation_from_plus_y({0.0f, 0.0f, 0.0f}).has_value());
    REQUIRE(!jc_pfx_axis_rotation_from_plus_y({kNaN, 0.0f, 0.0f}).has_value());
}

TEST_CASE("pfx mapping: body desc maps capsule, inertia and clamped surface",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameCapsuleShape, 1);
    builder.add_name(kPfxClassNameConvexVerticesShape, 2);
    builder.add_object(90, kPfxNoParent, 1,
                       capsule_payload(0.25f, {0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}));
    builder.add_object(91, kPfxNoParent, 2, convex_payload(4, 2));
    builder.add_object(92, kPfxNoParent, 0, rb_payload(90));
    const PfxGraph graph = require_graph(builder);

    const std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    const JCPhysicsBodyPlan *capsule_plan = find_plan(plans, 92);
    REQUIRE(capsule_plan != nullptr);
    REQUIRE(capsule_plan->skip_reason.empty());

    JCResult<JCPhysicsBodyDesc> desc = jc_pfx_body_desc(*capsule_plan);
    REQUIRE(desc.has_value());
    // Capsule: endpoints A/B -> midpoint, cylinder half length, axis from +Y.
    REQUIRE(desc.value().shape == JCPhysicsShapeKind::capsule);
    REQUIRE(desc.value().capsule_radius == 0.25f);
    REQUIRE(desc.value().capsule_half_height == 0.75f); // |B-A|/2 - radius
    REQUIRE(desc.value().capsule_axis_rotation ==
            std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}); // already +Y
    REQUIRE(desc.value().capsule_offset == std::array<float, 3>{0.0f, 0.0f, 0.0f});
    // Inertia: the tensor diagonal verbatim (M61 rule).
    REQUIRE(desc.value().provided_inertia);
    REQUIRE(desc.value().inertia_diagonal == std::array<float, 3>{10.0f, 20.0f, 30.0f});
    REQUIRE(desc.value().mass == 200.0f);
    REQUIRE(desc.value().friction == 0.6f);
    REQUIRE(desc.value().shape_offset == std::array<float, 3>{0.0f, -0.564f, 0.0f});
    REQUIRE(desc.value().stable_ordinal == 0);

    // A zero tensor diagonal falls back to CalculateInertia (labelled).
    std::vector<std::uint8_t> zero_tensor = rb_payload(90);
    put_vec3(zero_tensor, kPfxRbInertiaTensor, {0.0f, 0.0f, 0.0f});
    put_vec3(zero_tensor, kPfxRbInertiaTensor + kPfxRbInertiaRowStride, {0.0f, 0.0f, 0.0f});
    put_vec3(zero_tensor, kPfxRbInertiaTensor + 2 * kPfxRbInertiaRowStride, {0.0f, 0.0f, 0.0f});
    GraphBuilder fallback_builder;
    fallback_builder.add_name(kPfxClassNameRigidBody, 0);
    fallback_builder.add_name(kPfxClassNameCapsuleShape, 1);
    fallback_builder.add_object(90, kPfxNoParent, 1,
                                capsule_payload(0.25f, {0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}));
    fallback_builder.add_object(92, kPfxNoParent, 0, zero_tensor);
    const PfxGraph fallback_graph = require_graph(fallback_builder);
    const std::vector<JCPhysicsBodyPlan> fallback_plans = jc_pfx_plan_bodies(fallback_graph);
    const JCPhysicsBodyPlan *fallback_body = find_plan(fallback_plans, 92);
    REQUIRE(fallback_body != nullptr);
    JCResult<JCPhysicsBodyDesc> fallback = jc_pfx_body_desc(*fallback_body);
    REQUIRE(fallback.has_value());
    REQUIRE(!fallback.value().provided_inertia);

    // Negative surface values clamp to zero (labelled policy).
    std::vector<std::uint8_t> negative = rb_payload(90);
    put_f32(negative, kPfxRbFriction, -0.5f);
    put_f32(negative, kPfxRbLinearDamping, -0.1f);
    GraphBuilder clamp_builder;
    clamp_builder.add_name(kPfxClassNameRigidBody, 0);
    clamp_builder.add_name(kPfxClassNameCapsuleShape, 1);
    clamp_builder.add_object(90, kPfxNoParent, 1,
                             capsule_payload(0.25f, {0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}));
    clamp_builder.add_object(92, kPfxNoParent, 0, negative);
    const PfxGraph clamp_graph = require_graph(clamp_builder);
    const std::vector<JCPhysicsBodyPlan> clamp_plans = jc_pfx_plan_bodies(clamp_graph);
    const JCPhysicsBodyPlan *clamp_body = find_plan(clamp_plans, 92);
    REQUIRE(clamp_body != nullptr);
    JCResult<JCPhysicsBodyDesc> clamped = jc_pfx_body_desc(*clamp_body);
    REQUIRE(clamped.has_value());
    REQUIRE(clamped.value().friction == 0.0f);
    REQUIRE(clamped.value().linear_damping == 0.0f);

    // A skipped plan is an error at the desc layer.
    std::vector<JCPhysicsBodyPlan> skipped = clamp_plans;
    skipped[0].skip_reason = "test";
    REQUIRE(!jc_pfx_body_desc(skipped[0]).has_value());

    // The convex plan maps vertices + margin through.
    const std::vector<JCPhysicsBodyPlan> convex_plans = jc_pfx_plan_bodies(graph);
    // (object 91 is a bare shape, not a rigid body, so no plan exists for
    // it; build the desc from a hand-made plan instead.)
    JCPhysicsBodyPlan convex_plan;
    convex_plan.body_object = 93;
    convex_plan.shape.kind = JCPhysicsPfxShapeKind::convex_hull;
    convex_plan.shape.vertices = {
        {1.0f, 1.0f, 1.0f}, {1.0f, -1.0f, -1.0f}, {-1.0f, 1.0f, -1.0f}, {-1.0f, -1.0f, 1.0f}};
    convex_plan.shape.radius = 0.05f;
    convex_plan.body.mass = 5.0f;
    convex_plan.motion = JCPhysicsMotionKind::dynamic;
    JCResult<JCPhysicsBodyDesc> convex_desc = jc_pfx_body_desc(convex_plan);
    REQUIRE(convex_desc.has_value());
    REQUIRE(convex_desc.value().shape == JCPhysicsShapeKind::convex_hull);
    REQUIRE(convex_desc.value().convex_vertices.size() == 4);
    REQUIRE(convex_desc.value().convex_radius == 0.05f);
    (void)convex_plans;
}

// --- Layer 3: the world populator ---------------------------------------------------

// A five-body free-fall scene: box, sphere, capsule, convex hull and a
// compound (list of box + sphere), every rigid body dynamic (motion byte 4)
// with a usable tensor diagonal. No ground: the gate is determinism, not
// contact settling.
GraphBuilder free_fall_builder() {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_name(kPfxClassNameSphereShape, 2);
    builder.add_name(kPfxClassNameCapsuleShape, 3);
    builder.add_name(kPfxClassNameConvexVerticesShape, 4);
    builder.add_name(kPfxClassNameListShape, 5);
    builder.add_object(11, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    builder.add_object(13, kPfxNoParent, 2, sphere_payload(0.4f));
    builder.add_object(15, kPfxNoParent, 3,
                       capsule_payload(0.25f, {0.0f, -0.5f, 0.0f}, {0.0f, 0.5f, 0.0f}));
    builder.add_object(17, kPfxNoParent, 4, convex_payload(4, 2));
    builder.add_object(21, kPfxNoParent, 2, sphere_payload(0.25f));
    builder.add_object(20, kPfxNoParent, 1, box_payload({0.25f, 0.25f, 0.25f}));
    builder.add_object(19, kPfxNoParent, 5, list_payload({20, 21}, {0, 0}));

    std::array<float, 3> positions[] = {{0.0f, 5.0f, 0.0f},
                                        {2.0f, 5.0f, 0.0f},
                                        {4.0f, 5.0f, 0.0f},
                                        {6.0f, 5.0f, 0.0f},
                                        {8.0f, 5.0f, 0.0f}};
    std::uint32_t shapes[] = {11, 13, 15, 17, 19};
    std::uint32_t objects[] = {10, 12, 14, 16, 18};
    for (std::size_t i = 0; i < 5; ++i) {
        std::vector<std::uint8_t> payload =
            rb_payload(shapes[i], 0xC0, kPfxMotionTypeDynamic, 10.0f + static_cast<float>(i),
                       {0.0f, 0.0f, 0.0f});
        put_vec3(payload, kPfxRbPosition, positions[i]);
        // Zero the fixture's start velocities: the gate is pure free fall
        // from rest (the fixture default (1,2,3)/(4,5,6) would bias y).
        put_vec3(payload, kPfxRbLinearVelocity, {0.0f, 0.0f, 0.0f});
        put_vec3(payload, kPfxRbAngularVelocity, {0.0f, 0.0f, 0.0f});
        put_vec3(payload, kPfxRbInertiaTensor, {1.0f, 0.0f, 0.0f});
        put_vec3(payload, kPfxRbInertiaTensor + kPfxRbInertiaRowStride, {0.0f, 1.0f, 0.0f});
        put_vec3(payload, kPfxRbInertiaTensor + 2 * kPfxRbInertiaRowStride, {0.0f, 0.0f, 1.0f});
        builder.add_object(objects[i], kPfxNoParent, 0, payload);
    }
    return builder;
}

TEST_CASE("pfx mapping: world builds from a synthetic graph and steps deterministically",
          "[physics][pfx-mapping]") {
    const GraphBuilder builder = free_fall_builder();
    const PfxGraph graph = require_graph(builder);

    JCPhysicsWorld world_a;
    JCResult<JCPhysicsPopulateSummary> summary = jc_pfx_populate_world(world_a, graph);
    REQUIRE(summary.has_value());
    REQUIRE(summary.value().bodies_planned == 5);
    REQUIRE(summary.value().bodies_created == 5);
    REQUIRE(summary.value().skipped.empty());
    REQUIRE(world_a.body_count() == 5);

    // Ordinals: dynamic props 0x150000 + plan order (docs section 7.9).
    for (std::size_t i = 0; i < 5; ++i) {
        REQUIRE(summary.value().created_handles[i] == i);
        REQUIRE(summary.value().created_objects[i] == 10 + 2 * i);
    }

    // Free fall: 120 steps = 1 s; y drops by ~0.5 * 22 * 1^2 = 11 m (within
    // the Jolt integration + default damping tolerance).
    for (int i = 0; i < 120; ++i)
        REQUIRE(world_a.step());
    for (std::size_t i = 0; i < 5; ++i) {
        JCResult<JCPhysicsBodyTransform> transform =
            world_a.get_transform(static_cast<std::uint32_t>(i));
        REQUIRE(transform.has_value());
        REQUIRE(transform.value().position[1] < 5.0f - 10.0f);
        REQUIRE(transform.value().position[1] > 5.0f - 12.0f);
    }

    // Bit-exact recreation: the same graph through a fresh world.
    JCPhysicsWorld world_b;
    REQUIRE(jc_pfx_populate_world(world_b, graph).has_value());
    for (int i = 0; i < 120; ++i)
        REQUIRE(world_b.step());
    const std::vector<JCPhysicsBodyTransform> snaps_a = snapshot(world_a);
    const std::vector<JCPhysicsBodyTransform> snaps_b = snapshot(world_b);
    REQUIRE(snaps_a.size() == snaps_b.size());
    for (std::size_t i = 0; i < snaps_a.size(); ++i)
        REQUIRE(transforms_bit_equal(snaps_a[i], snaps_b[i]));
    // The canonical state hash is stable across runs (section 9.3 approach).
    REQUIRE(hash_snapshots(snaps_a) == hash_snapshots(snaps_b));
}

TEST_CASE("pfx mapping: permuted creation order with per-body ordinals is bit-exact",
          "[physics][pfx-mapping]") {
    // The stage 1 permutation property through the mapping seam: same bodies,
    // same per-body stable ordinals (keyed by the authored object index),
    // different creation order -> bit-exact transforms matched by ordinal.
    const GraphBuilder builder = free_fall_builder();
    const PfxGraph graph = require_graph(builder);
    const std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    REQUIRE(plans.size() == 5);

    auto make_world = [&](bool reversed) {
        JCPhysicsWorld world;
        std::vector<std::uint32_t> ordinals;
        const std::size_t count = plans.size();
        for (std::size_t step = 0; step < count; ++step) {
            const std::size_t index = reversed ? (count - 1 - step) : step;
            JCPhysicsBodyPlan plan = plans[index];
            // Per-body ordinal keyed by the authored object index (the
            // scene-level index policy of section 7.9 belongs to the world
            // assembler; the test keys by object index instead).
            plan.stable_ordinal = 0x150000u + (plan.body_object - 10u) / 2u;
            JCResult<JCPhysicsBodyDesc> desc = jc_pfx_body_desc(plan);
            REQUIRE(desc.has_value());
            JCResult<std::uint32_t> handle = world.add_body(desc.value());
            REQUIRE(handle.has_value());
            ordinals.push_back(plan.stable_ordinal);
        }
        return std::pair<JCPhysicsWorld, std::vector<std::uint32_t>>(std::move(world),
                                                                     std::move(ordinals));
    };

    auto [world_a, ordinals_a] = make_world(false);
    auto [world_b, ordinals_b] = make_world(true);
    for (int i = 0; i < 120; ++i) {
        REQUIRE(world_a.step());
        REQUIRE(world_b.step());
    }

    struct OrdinalSnapshot {
        std::uint32_t ordinal = 0;
        JCPhysicsBodyTransform transform{};
    };
    auto by_ordinal = [&](JCPhysicsWorld &world, const std::vector<std::uint32_t> &ordinals) {
        std::vector<OrdinalSnapshot> out;
        for (std::size_t i = 0; i < ordinals.size(); ++i) {
            JCResult<JCPhysicsBodyTransform> result =
                world.get_transform(static_cast<std::uint32_t>(i));
            REQUIRE(result.has_value());
            out.push_back(OrdinalSnapshot{ordinals[i], result.value()});
        }
        std::sort(out.begin(), out.end(), [](const OrdinalSnapshot &a, const OrdinalSnapshot &b) {
            return a.ordinal < b.ordinal;
        });
        return out;
    };
    const std::vector<OrdinalSnapshot> snaps_a = by_ordinal(world_a, ordinals_a);
    const std::vector<OrdinalSnapshot> snaps_b = by_ordinal(world_b, ordinals_b);
    REQUIRE(snaps_a.size() == snaps_b.size());
    for (std::size_t i = 0; i < snaps_a.size(); ++i) {
        REQUIRE(snaps_a[i].ordinal == snaps_b[i].ordinal);
        REQUIRE(transforms_bit_equal(snaps_a[i].transform, snaps_b[i].transform));
    }
}

TEST_CASE("pfx mapping: the COM rule places the shape offset in the world",
          "[physics][pfx-mapping]") {
    // docs section 7.7: body position stays at COM; shape offset -c. With a
    // centred primitive and identity rotation, Jolt's body COM (which
    // includes the placed shape's own center-of-mass offset) lands at
    // position + R * shape_com = position - c. The pin is exact: every
    // value here is a dyadic rational.
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_object(100, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    std::vector<std::uint8_t> payload =
        rb_payload(100, 0xC0, kPfxMotionTypeDynamic, 10.0f, {0.0f, 0.5f, 0.0f});
    put_vec3(payload, kPfxRbPosition, {0.0f, 10.0f, 0.0f});
    // Identity rotation so the transform pin below stays exact (the fixture
    // quaternion is not normalized; the world normalizes it at creation).
    put_f32(payload, kPfxRbRotation, 0.0f);
    put_f32(payload, kPfxRbRotation + 4, 0.0f);
    put_f32(payload, kPfxRbRotation + 8, 0.0f);
    put_f32(payload, kPfxRbRotation + 12, 1.0f);
    put_vec3(payload, kPfxRbInertiaTensor, {1.0f, 0.0f, 0.0f});
    put_vec3(payload, kPfxRbInertiaTensor + kPfxRbInertiaRowStride, {0.0f, 1.0f, 0.0f});
    put_vec3(payload, kPfxRbInertiaTensor + 2 * kPfxRbInertiaRowStride, {0.0f, 0.0f, 1.0f});
    builder.add_object(101, kPfxNoParent, 0, payload);
    const PfxGraph graph = require_graph(builder);

    const std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    REQUIRE(plans.size() == 1);
    REQUIRE(plans[0].shape_offset == std::array<float, 3>{0.0f, -0.5f, 0.0f});
    REQUIRE(plans[0].mesh_shift == std::array<float, 3>{0.0f, 0.5f, 0.0f});

    JCResult<JCPhysicsBodyDesc> desc = jc_pfx_body_desc(plans[0]);
    REQUIRE(desc.has_value());
    REQUIRE(desc.value().shape_offset == std::array<float, 3>{0.0f, -0.5f, 0.0f});

    JCPhysicsWorld world;
    JCResult<std::uint32_t> handle = world.add_body(desc.value());
    REQUIRE(handle.has_value());
    JCResult<JCPhysicsBodyTransform> transform = world.get_transform(handle.value());
    REQUIRE(transform.has_value());
    // Exact: (0, 10, 0) + (0, -0.5, 0) = (0, 9.5, 0), identity rotation.
    REQUIRE(transform.value().position == std::array<float, 3>{0.0f, 9.5f, 0.0f});
    REQUIRE(transform.value().rotation == std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f});
}

TEST_CASE("pfx mapping: deferred shapes skip the body, populate still succeeds",
          "[physics][pfx-mapping]") {
    // Step 4 remainder: hkMultiSphereShape carries the deferred gate (the
    // storage-mesh class is decoded now and has its own cases below).
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameMultiSphereShape, 1);
    builder.add_object(110, kPfxNoParent, 1, zeros(0x10));
    builder.add_object(111, kPfxNoParent, 0, rb_payload(110));
    const PfxGraph graph = require_graph(builder);

    JCPhysicsWorld world;
    JCResult<JCPhysicsPopulateSummary> summary = jc_pfx_populate_world(world, graph);
    REQUIRE(summary.has_value());
    REQUIRE(summary.value().bodies_planned == 1);
    REQUIRE(summary.value().bodies_created == 0);
    REQUIRE(world.body_count() == 0);
    REQUIRE(summary.value().skipped.size() == 1);
    REQUIRE(summary.value().skipped[0].first == 111);
    REQUIRE(summary.value().skipped[0].second.find("deferred") != std::string::npos);
}

// --- Step 4 remainder: the deferred shape classes (docs/next-steps.md
// "PFX shapes -> Jolt (done) +"; docs/decoding-reference.md sections 7.3/7.7) --

TEST_CASE("pfx mapping: BV shape selects the detailed child @0x08 for collision",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameSphereShape, 1);
    builder.add_name(kPfxClassNameBvShape, 2);
    // Bounding proxy (a large sphere, broad-phase only) + the detailed child
    // (the box) that must become the collision shape.
    builder.add_object(200, kPfxNoParent, 1, sphere_payload(5.0f));
    builder.add_object(201, kPfxNoParent, 0, box_payload({1.0f, 2.0f, 3.0f}));
    builder.add_object(202, kPfxNoParent, 2, bv_payload(200, 201));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 202);
    REQUIRE(decoded.has_value());
    // The detailed child (box) is the collision shape — not the bounding sphere.
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(decoded.value().half_extents == (std::array<float, 3>{1.0f, 2.0f, 3.0f}));
    // The bounding proxy is recorded as broad-phase/plane-gate only.
    REQUIRE(decoded.value().bounding_object == 200);
    REQUIRE(decoded.value().bounding_broad_phase_only);
    // Not deferred (the step 4 remainder implements this class).
    REQUIRE(decoded.value().kind != JCPhysicsPfxShapeKind::deferred);
}

TEST_CASE("pfx mapping: BV shape falls back to the bounding proxy", "[physics][pfx-mapping]") {
    // The detailed child @0x08 is used when it resolves to a shape-class
    // object; otherwise the bounding proxy @0x04 is the fallback (the
    // jcause-rework remaster pointer semantics).
    GraphBuilder builder;
    builder.add_name(kPfxClassNameSphereShape, 0);
    builder.add_name(kPfxClassNameRigidBody, 1);
    builder.add_name(kPfxClassNameExtendedBvShape, 2);
    builder.add_object(210, kPfxNoParent, 0, sphere_payload(2.5f));
    // A non-shape-class object (the payload is never read; only the class
    // name matters for the selection).
    builder.add_object(211, kPfxNoParent, 1, zeros(kPfxRigidBodySize));

    // Case 1: the child reference does not resolve -> fall back to bounding.
    builder.add_object(212, kPfxNoParent, 2, bv_payload(210, 999, true));
    // Case 2: the child reference resolves to a non-shape class -> fall back.
    builder.add_object(213, kPfxNoParent, 2, bv_payload(210, 211, true));
    const PfxGraph graph = require_graph(builder);

    for (std::uint32_t object : {212u, 213u}) {
        JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, object);
        REQUIRE(decoded.has_value());
        REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::sphere);
        REQUIRE(decoded.value().radius == 2.5f);
        REQUIRE(decoded.value().bounding_object == 210);
        REQUIRE(decoded.value().bounding_broad_phase_only);
    }
}

TEST_CASE("pfx mapping: hkExtendedBvShape carries the 0x10 fixed part", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameExtendedBvShape, 1);
    builder.add_object(220, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(221, kPfxNoParent, 1, bv_payload(220, 220, true));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 221);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(decoded.value().class_name == "hkExtendedBvShape");

    // A hkBvShape (0x0C) payload shorter than its fixed part is rejected.
    GraphBuilder short_builder;
    short_builder.add_name(kPfxClassNameBvShape, 0);
    short_builder.add_object(222, kPfxNoParent, 0, zeros(kPfxBvShapeSize - 1));
    const PfxGraph short_graph = require_graph(short_builder);
    JCResult<JCPhysicsPfxShapeDesc> short_result = jc_pfx_decode_shape_tree(short_graph, 222);
    REQUIRE(!short_result.has_value());
    REQUIRE(short_result.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("pfx mapping: storage mesh decodes the triangle soup", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameStorageMeshShape, 0);
    builder.add_object(
        310, kPfxNoParent, 0,
        storage_mesh_payload(tetra_vertices(), tetra_indices(), {0, 1, 2, 3}, 0.07f));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 310);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::mesh);
    REQUIRE(decoded.value().radius == 0.07f);
    REQUIRE(decoded.value().vertices == tetra_vertices());
    REQUIRE(decoded.value().indices == tetra_indices());
    REQUIRE(decoded.value().materials == (std::vector<std::uint8_t>{0, 1, 2, 3}));
}

TEST_CASE("pfx mapping: storage mesh dynamic -> convex hull, static -> mesh",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameStorageMeshShape, 1);
    builder.add_object(
        300, kPfxNoParent, 1,
        storage_mesh_payload(tetra_vertices(), tetra_indices(), {0, 1, 2, 3}, 0.07f));
    builder.add_object(
        301, kPfxNoParent, 0,
        rb_payload(300, kPfxRigidBodySize, kPfxMotionTypeDynamic, 200.0f, {0, 0, 0}));
    builder.add_object(302, kPfxNoParent, 0,
                       rb_payload(300, kPfxRigidBodySize, kPfxMotionTypeStatic, 0.0f, {0, 0, 0}));
    const PfxGraph graph = require_graph(builder);

    std::vector<JCPhysicsBodyPlan> plans = jc_pfx_plan_bodies(graph);
    jc_pfx_assign_stable_ordinals(plans);
    const JCPhysicsBodyPlan *dyn = find_plan(plans, 301);
    const JCPhysicsBodyPlan *sta = find_plan(plans, 302);
    REQUIRE(dyn != nullptr);
    REQUIRE(sta != nullptr);
    REQUIRE(dyn->skip_reason.empty());
    REQUIRE(sta->skip_reason.empty());

    JCResult<JCPhysicsBodyDesc> dyn_desc = jc_pfx_body_desc(*dyn);
    REQUIRE(dyn_desc.has_value());
    // Dynamic storage mesh -> convex hull of the decoded vertices (Jolt
    // MeshShape has no mass properties; docs section 7.7).
    REQUIRE(dyn_desc.value().shape == JCPhysicsShapeKind::convex_hull);
    REQUIRE(dyn_desc.value().convex_vertices == tetra_vertices());
    REQUIRE(dyn_desc.value().convex_radius == 0.07f);

    JCResult<JCPhysicsBodyDesc> sta_desc = jc_pfx_body_desc(*sta);
    REQUIRE(sta_desc.has_value());
    // Static storage mesh -> the MeshShape static collider with the decoded
    // soup and the verbatim material bytes.
    REQUIRE(sta_desc.value().shape == JCPhysicsShapeKind::mesh);
    REQUIRE(sta_desc.value().mesh_vertices == tetra_vertices());
    REQUIRE(sta_desc.value().mesh_indices == tetra_indices());
    REQUIRE(sta_desc.value().mesh_materials == (std::vector<std::uint8_t>{0, 1, 2, 3}));
}

TEST_CASE("pfx mapping: invalid storage mesh soup is deferred, not an error",
          "[physics][pfx-mapping]") {
    // Empty soup (zero counts) -> deferred.
    GraphBuilder empty;
    empty.add_name(kPfxClassNameStorageMeshShape, 0);
    empty.add_object(320, kPfxNoParent, 0, zeros(kPfxStorageMeshShapeSize));
    const PfxGraph empty_graph = require_graph(empty);
    JCResult<JCPhysicsPfxShapeDesc> empty_decoded = jc_pfx_decode_shape_tree(empty_graph, 320);
    REQUIRE(empty_decoded.has_value());
    REQUIRE(empty_decoded.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(empty_decoded.value().deferred_reason.find("invalid index/vertex counts") !=
            std::string::npos);

    // An index beyond the vertex count -> deferred.
    GraphBuilder oob;
    oob.add_name(kPfxClassNameStorageMeshShape, 0);
    oob.add_object(321, kPfxNoParent, 0,
                   storage_mesh_payload(tetra_vertices(), {0, 1, 99}, {}, 0.05f));
    const PfxGraph oob_graph = require_graph(oob);
    JCResult<JCPhysicsPfxShapeDesc> oob_decoded = jc_pfx_decode_shape_tree(oob_graph, 321);
    REQUIRE(oob_decoded.has_value());
    REQUIRE(oob_decoded.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(oob_decoded.value().deferred_reason.find("beyond the vertex count") !=
            std::string::npos);
}

TEST_CASE("pfx mapping: hkMeshShape reports its unserialized geometry", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameMeshShape, 0);
    builder.add_object(330, kPfxNoParent, 0, mesh_shape_payload(0.05f));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 330);
    REQUIRE(decoded.has_value());
    // The 0xC0 fixed part decodes, but the subpart vertex/index buffers are
    // host pointers and are NOT serialized (docs section 7.3): the shape
    // carries no collision geometry and is reported deferred with that exact
    // reason (fabricating an inline layout would contradict the decoded
    // evidence; the mesh -> MeshShape/convex-hull path is exercised by
    // hkStorageMeshShape, the class that does serialize geometry).
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(decoded.value().deferred_reason.find("host pointers") != std::string::npos);
    REQUIRE(decoded.value().radius == 0.05f);

    // A payload shorter than the 0xC0 fixed part is a structured error.
    GraphBuilder short_builder;
    short_builder.add_name(kPfxClassNameMeshShape, 0);
    short_builder.add_object(331, kPfxNoParent, 0, zeros(kPfxMeshShapeSize - 1));
    const PfxGraph short_graph = require_graph(short_builder);
    JCResult<JCPhysicsPfxShapeDesc> short_result = jc_pfx_decode_shape_tree(short_graph, 331);
    REQUIRE(!short_result.has_value());
    REQUIRE(short_result.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("pfx mapping: MOPP one-leaf flatten selects the terminal primitive",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameListShape, 1);
    builder.add_name(kPfxClassNameMoppBvTreeShape, 2);
    builder.add_name("moppcode", 3);
    // Collection: two boxes; the MOPP code walks to a single terminal (key 0).
    builder.add_object(340, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f})); // box A
    builder.add_object(341, kPfxNoParent, 0, box_payload({2.0f, 2.0f, 2.0f})); // box B
    builder.add_object(342, kPfxNoParent, 1, list_payload({340, 341}, {0, 0}));
    builder.add_object(343, kPfxNoParent, 2, mopp_payload(342, 344));
    builder.add_object(344, kPfxNoParent, 3, mopp_code_payload({0x30})); // terminal key 0
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 343);
    REQUIRE(decoded.has_value());
    // One-leaf flatten: terminal 0 selects box A (the first collection primitive).
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::box);
    REQUIRE(decoded.value().half_extents == (std::array<float, 3>{1.0f, 1.0f, 1.0f}));
    REQUIRE(decoded.value().mopp_terminal == 0);
    REQUIRE(decoded.value().kind != JCPhysicsPfxShapeKind::deferred);
}

TEST_CASE("pfx mapping: MOPP multi-leaf is deferred (full expansion deferred)",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameListShape, 1);
    builder.add_name(kPfxClassNameMoppBvTreeShape, 2);
    builder.add_name("moppcode", 3);
    builder.add_object(350, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(351, kPfxNoParent, 0, box_payload({2.0f, 2.0f, 2.0f}));
    builder.add_object(352, kPfxNoParent, 1, list_payload({350, 351}, {0, 0}));
    builder.add_object(353, kPfxNoParent, 2, mopp_payload(352, 354));
    // Split bytecode (0x10) -> two terminals {0, 1}: full multi-leaf expansion
    // (terminal-mask filtering) is deferred at this stage.
    builder.add_object(354, kPfxNoParent, 3,
                       mopp_code_payload({0x10, 0x00, 0x00, 0x01, 0x31, 0x30}));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 353);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(decoded.value().deferred_reason.find("multi-leaf") != std::string::npos);
}

TEST_CASE("pfx mapping: MOPP code missing or malformed falls back to the child",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameListShape, 1);
    builder.add_name(kPfxClassNameMoppBvTreeShape, 2);
    builder.add_name("moppcode", 3);
    builder.add_object(360, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(361, kPfxNoParent, 0, box_payload({2.0f, 2.0f, 2.0f}));
    builder.add_object(362, kPfxNoParent, 1, list_payload({360, 361}, {0, 0}));
    // Missing code object (unresolved reference) -> the decoded child is used.
    builder.add_object(363, kPfxNoParent, 2, mopp_payload(362, 999));
    // Malformed code (header total_size does not match the payload) -> child.
    builder.add_object(364, kPfxNoParent, 2, mopp_payload(362, 365));
    std::vector<std::uint8_t> bad_code = mopp_code_payload({0x30});
    push_u32_at(bad_code, kPfxMoppCodeTotalSize, 0xDEADBEEFu);
    builder.add_object(365, kPfxNoParent, 3, bad_code);
    const PfxGraph graph = require_graph(builder);

    for (std::uint32_t object : {363u, 364u}) {
        JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, object);
        REQUIRE(decoded.has_value());
        // The fallback is the decoded child (the compound list), un-flattened.
        REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::compound);
        REQUIRE(decoded.value().children.size() == 2);
        REQUIRE(decoded.value().mopp_terminal == kPfxNoParent);
    }
}

TEST_CASE("pfx mapping: MOPP terminal out of range is deferred", "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBoxShape, 0);
    builder.add_name(kPfxClassNameListShape, 1);
    builder.add_name(kPfxClassNameMoppBvTreeShape, 2);
    builder.add_name("moppcode", 3);
    builder.add_object(370, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
    builder.add_object(371, kPfxNoParent, 0, box_payload({2.0f, 2.0f, 2.0f}));
    builder.add_object(372, kPfxNoParent, 1, list_payload({370, 371}, {0, 0}));
    builder.add_object(373, kPfxNoParent, 2, mopp_payload(372, 374));
    // Opcode 0x35 -> terminal key 5, out of range for a two-primitive collection.
    builder.add_object(374, kPfxNoParent, 3, mopp_code_payload({0x35}));
    const PfxGraph graph = require_graph(builder);

    JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, 373);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().kind == JCPhysicsPfxShapeKind::deferred);
    REQUIRE(decoded.value().deferred_reason.find("out of range") != std::string::npos);
}

TEST_CASE("pfx mapping: step 4 remainder short/non-finite payloads are structured errors",
          "[physics][pfx-mapping]") {
    GraphBuilder builder;
    builder.add_name(kPfxClassNameBvShape, 0);
    builder.add_name(kPfxClassNameExtendedBvShape, 1);
    builder.add_name(kPfxClassNameMoppBvTreeShape, 2);
    builder.add_name(kPfxClassNameStorageMeshShape, 3);
    builder.add_name(kPfxClassNameMeshShape, 4);
    // Each new class with a payload shorter than its fixed size.
    builder.add_object(380, kPfxNoParent, 0, zeros(kPfxBvShapeSize - 1));
    builder.add_object(381, kPfxNoParent, 1, zeros(kPfxExtendedBvShapeSize - 1));
    builder.add_object(382, kPfxNoParent, 2, zeros(kPfxMoppBvTreeShapeSize - 1));
    builder.add_object(383, kPfxNoParent, 3, zeros(kPfxStorageMeshShapeSize - 1));
    builder.add_object(384, kPfxNoParent, 4, zeros(kPfxMeshShapeSize - 1));
    const PfxGraph graph = require_graph(builder);
    for (std::uint32_t object : {380u, 381u, 382u, 383u, 384u}) {
        JCResult<JCPhysicsPfxShapeDesc> decoded = jc_pfx_decode_shape_tree(graph, object);
        REQUIRE(!decoded.has_value());
        REQUIRE(decoded.error().code == JCErrorCode::out_of_range);
    }

    // A non-finite storage-mesh vertex is a structured invalid_argument
    // (never coerced, never a crash).
    GraphBuilder nan_builder;
    nan_builder.add_name(kPfxClassNameStorageMeshShape, 0);
    std::vector<std::array<float, 3>> bad_vertices = tetra_vertices();
    bad_vertices[0][0] = kNaN;
    nan_builder.add_object(385, kPfxNoParent, 0,
                           storage_mesh_payload(bad_vertices, tetra_indices(), {}, 0.05f));
    const PfxGraph nan_graph = require_graph(nan_builder);
    JCResult<JCPhysicsPfxShapeDesc> nan_decoded = jc_pfx_decode_shape_tree(nan_graph, 385);
    REQUIRE(!nan_decoded.has_value());
    REQUIRE(nan_decoded.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("pfx mapping: step 4 remainder identical payloads produce identical plans and hashes",
          "[physics][pfx-mapping]") {
    auto build = []() {
        GraphBuilder builder;
        builder.add_name(kPfxClassNameBoxShape, 0);
        builder.add_name(kPfxClassNameSphereShape, 1);
        builder.add_name(kPfxClassNameBvShape, 2);
        builder.add_name(kPfxClassNameListShape, 3);
        builder.add_name(kPfxClassNameMoppBvTreeShape, 4);
        builder.add_name(kPfxClassNameStorageMeshShape, 5);
        builder.add_name(kPfxClassNameRigidBody, 6);
        builder.add_name("moppcode", 7);
        // BV body: bounding sphere + detailed box child, dynamic rigid body.
        builder.add_object(400, kPfxNoParent, 1, sphere_payload(5.0f));
        builder.add_object(401, kPfxNoParent, 0, box_payload({1.0f, 2.0f, 3.0f}));
        builder.add_object(402, kPfxNoParent, 2, bv_payload(400, 401));
        builder.add_object(
            403, kPfxNoParent, 6,
            rb_payload(402, kPfxRigidBodySize, kPfxMotionTypeDynamic, 100.0f, {0, 0, 0}));
        // MOPP body: one-leaf flatten over a two-box collection.
        builder.add_object(410, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
        builder.add_object(411, kPfxNoParent, 0, box_payload({2.0f, 2.0f, 2.0f}));
        builder.add_object(412, kPfxNoParent, 3, list_payload({410, 411}, {0, 0}));
        builder.add_object(413, kPfxNoParent, 4, mopp_payload(412, 414));
        builder.add_object(414, kPfxNoParent, 7, mopp_code_payload({0x30}));
        builder.add_object(
            415, kPfxNoParent, 6,
            rb_payload(413, kPfxRigidBodySize, kPfxMotionTypeDynamic, 50.0f, {0, 0, 0}));
        // Storage mesh bodies: dynamic -> convex hull, static -> MeshShape.
        builder.add_object(
            420, kPfxNoParent, 5,
            storage_mesh_payload(tetra_vertices(), tetra_indices(), {0, 1, 2, 3}, 0.07f));
        builder.add_object(
            421, kPfxNoParent, 6,
            rb_payload(420, kPfxRigidBodySize, kPfxMotionTypeDynamic, 200.0f, {0, 0, 0}));
        builder.add_object(
            422, kPfxNoParent, 6,
            rb_payload(420, kPfxRigidBodySize, kPfxMotionTypeStatic, 0.0f, {0, 0, 0}));
        return require_graph(builder);
    };

    PfxGraph graph_a = build();
    PfxGraph graph_b = build();
    std::vector<JCPhysicsBodyPlan> plans_a = jc_pfx_plan_bodies(graph_a);
    std::vector<JCPhysicsBodyPlan> plans_b = jc_pfx_plan_bodies(graph_b);
    jc_pfx_assign_stable_ordinals(plans_a);
    jc_pfx_assign_stable_ordinals(plans_b);
    REQUIRE(plans_a.size() == plans_b.size());
    REQUIRE(plans_a.size() == 4);
    for (std::size_t i = 0; i < plans_a.size(); ++i) {
        REQUIRE(plans_a[i].body_object == plans_b[i].body_object);
        REQUIRE(plans_a[i].skip_reason == plans_b[i].skip_reason);
        REQUIRE(plans_a[i].stable_ordinal == plans_b[i].stable_ordinal);
        REQUIRE(plans_a[i].shape_offset == plans_b[i].shape_offset);
        REQUIRE(hash_shape_desc(plans_a[i].shape) == hash_shape_desc(plans_b[i].shape));
        JCResult<JCPhysicsBodyDesc> desc_a = jc_pfx_body_desc(plans_a[i]);
        JCResult<JCPhysicsBodyDesc> desc_b = jc_pfx_body_desc(plans_b[i]);
        REQUIRE(desc_a.has_value() == desc_b.has_value());
        if (desc_a.has_value())
            REQUIRE(hash_body_desc(desc_a.value()) == hash_body_desc(desc_b.value()));
    }
    // All four bodies map (BV box, MOPP box, dynamic mesh hull, static mesh).
    for (const JCPhysicsBodyPlan &plan : plans_a)
        REQUIRE(plan.skip_reason.empty());
}

TEST_CASE("pfx mapping: world builds and steps the step 4 remainder shapes deterministically",
          "[physics][pfx-mapping]") {
    auto build = []() {
        GraphBuilder builder;
        builder.add_name(kPfxClassNameBoxShape, 0);
        builder.add_name(kPfxClassNameBvShape, 1);
        builder.add_name(kPfxClassNameStorageMeshShape, 2);
        builder.add_name(kPfxClassNameRigidBody, 3);
        builder.add_object(430, kPfxNoParent, 0, box_payload({1.0f, 1.0f, 1.0f}));
        builder.add_object(431, kPfxNoParent, 1, bv_payload(430, 430)); // bounding == child
        builder.add_object(
            432, kPfxNoParent, 3,
            rb_payload(431, kPfxRigidBodySize, kPfxMotionTypeDynamic, 10.0f, {0, 0, 0}));
        // Static mesh ground: a flat triangle soup with upward-facing winding.
        std::vector<std::array<float, 3>> ground{{-10.0f, 0.0f, -10.0f},
                                                 {10.0f, 0.0f, -10.0f},
                                                 {10.0f, 0.0f, 10.0f},
                                                 {-10.0f, 0.0f, 10.0f}};
        std::vector<std::uint32_t> ground_indices{0, 2, 1, 0, 3, 2};
        builder.add_object(433, kPfxNoParent, 2,
                           storage_mesh_payload(ground, ground_indices, {0, 0}, 0.05f));
        builder.add_object(
            434, kPfxNoParent, 3,
            rb_payload(433, kPfxRigidBodySize, kPfxMotionTypeStatic, 0.0f, {0, 0, 0}));
        return require_graph(builder);
    };
    auto run = [&]() {
        PfxGraph graph = build();
        JCPhysicsWorld world;
        JCResult<JCPhysicsPopulateSummary> summary = jc_pfx_populate_world(world, graph);
        REQUIRE(summary.has_value());
        REQUIRE(summary.value().bodies_created == 2); // the dynamic BV box + the static mesh
        for (int i = 0; i < 60; ++i)
            REQUIRE(world.step());
        return snapshot(world);
    };
    std::vector<JCPhysicsBodyTransform> run_a = run();
    std::vector<JCPhysicsBodyTransform> run_b = run();
    REQUIRE(run_a.size() == run_b.size());
    REQUIRE(run_a.size() == 2);
    // Bit-exact determinism over the new shape kinds (handle order: the
    // dynamic BV box first, the static mesh ground second).
    REQUIRE(hash_snapshots(run_a) == hash_snapshots(run_b));
    for (std::size_t i = 0; i < run_a.size(); ++i)
        REQUIRE(transforms_bit_equal(run_a[i], run_b[i]));
}

// --- Optional corpus gate ------------------------------------------------------------

TEST_CASE("corpus: PFX rigid body + basic shape gate when JC_GAME_ROOT is set",
          "[physics][pfx-mapping][corpus]") {
    // Scans the shipped .pfx/.pfs entries for hkRigidBody/pfxFloatingRigidBody
    // objects and their shape trees at the documented offsets (docs sections
    // 7.2/7.3) and reports: decode counts, structural failures (must be
    // zero), the motion byte histogram, the tensor/margin/capsule/fit
    // statistics that back the labelled conventions, and the shape-reference
    // resolution rate of the 0x04 member. Read-only; counters only.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab"))
        dir /= "Archives";
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    std::uint64_t parsed_files = 0;
    std::uint64_t rigid_bodies = 0;
    std::uint64_t floating_bodies = 0;
    std::uint64_t structural_failures = 0; // too-short payloads / bad offsets
    std::uint64_t nonfinite_failures = 0;  // non-finite required values
    std::uint64_t decode_failures_other = 0;
    std::map<std::uint8_t, std::uint64_t> motion_histogram;
    std::map<std::uint8_t, std::uint64_t> deactivator_histogram;
    // Motion-byte evidence for the labelled mapping: motion x shape-kind
    // cross histogram, per-byte mass/tensor statistics and sample entry
    // names, so the byte -> JCPhysicsMotionKind convention can be revisited
    // with data.
    std::map<std::pair<std::uint8_t, std::string>, std::uint64_t> motion_kind_histogram;
    std::map<std::uint8_t, std::uint64_t> motion_zero_mass;
    std::map<std::uint8_t, std::uint64_t> motion_positive_mass;
    std::map<std::uint8_t, std::uint64_t> motion_zero_tensor;
    std::map<std::uint8_t, std::string> motion_sample_names;
    std::uint64_t rb_payload_0xc0 = 0;
    std::uint64_t rb_payload_0xd0 = 0;
    std::uint64_t rb_payload_other = 0;
    std::uint64_t tensor_diagonal_positive = 0;
    std::uint64_t tensor_diagonal_degenerate = 0;
    std::uint64_t shape_refs = 0;
    std::uint64_t shape_refs_resolved = 0;
    std::uint64_t shape_refs_shape_class = 0;
    std::uint64_t shape_trees = 0;
    std::map<std::string, std::uint64_t> shape_kind_histogram;
    std::map<std::string, std::uint64_t> deferred_reason_histogram;
    std::uint64_t box_margin_005 = 0;
    std::uint64_t box_count = 0;
    std::uint64_t capsule_degenerate = 0;
    std::uint64_t capsule_count = 0;
    std::uint64_t convex_exact_fit = 0; // payload == 0x20 + nv*16 + np*16
    std::uint64_t convex_loose_fit = 0; // payload larger (trailing bytes)
    std::uint64_t convex_count = 0;
    std::uint64_t list_children_min = ~0ull;
    std::uint64_t list_children_max = 0;
    std::uint64_t transform_count = 0;
    std::vector<std::string> first_failures;

    auto note_failure = [&](const std::string &source, const std::string &reason) {
        if (first_failures.size() < 8)
            first_failures.push_back(source + ": " + reason);
    };

    for (const PcTabRecord &record : reader.value().table().records()) {
        auto is_sarc = reader.value().is_sarc_record(record);
        if (!is_sarc.has_value() || !is_sarc.value())
            continue;
        auto sarc = reader.value().read_sarc(record);
        if (!sarc)
            continue;
        for (const SarcEntry &entry : sarc.value().entries()) {
            const std::string extension = lower_extension(entry.name);
            if (extension != ".pfx" && extension != ".pfs")
                continue;
            if (entry.size == 0)
                continue;
            const std::span<const std::uint8_t> payload = sarc.value().entry_data(entry.index);
            const std::string source = "sarc:" + std::to_string(record.id) + "/" + entry.name;
            auto graph = jc_parse_pfx_entry(payload, source);
            if (!graph)
                continue; // parse failures are the reader gate's scope
            ++parsed_files;

            for (const PfxObject &object : graph.value().objects) {
                const bool is_rb = object.class_name == kPfxClassNameRigidBody ||
                                   object.class_name == kPfxClassNameFloatingRigidBody;
                if (!is_rb)
                    continue;
                ++rigid_bodies;
                if (object.class_name == kPfxClassNameFloatingRigidBody)
                    ++floating_bodies;
                if (object.payload.size() == kPfxRigidBodySize)
                    ++rb_payload_0xc0;
                else if (object.payload.size() == kPfxFloatingRigidBodySize)
                    ++rb_payload_0xd0;
                else
                    ++rb_payload_other;

                JCResult<JCPhysicsRigidBodyDesc> body = jc_pfx_decode_rigid_body(
                    object.payload, object.class_name, object.object_index, source);
                if (!body) {
                    if (body.error().code == JCErrorCode::out_of_range ||
                        body.error().code == JCErrorCode::malformed) {
                        ++structural_failures;
                        note_failure(source, body.error().format());
                    } else if (body.error().code == JCErrorCode::invalid_argument) {
                        ++nonfinite_failures;
                        note_failure(source, body.error().format());
                    } else {
                        ++decode_failures_other;
                        note_failure(source, body.error().format());
                    }
                    continue;
                }
                motion_histogram[body.value().motion_type]++;
                deactivator_histogram[body.value().deactivator]++;
                if (body.value().mass == 0.0f)
                    motion_zero_mass[body.value().motion_type]++;
                else if (body.value().mass > 0.0f)
                    motion_positive_mass[body.value().motion_type]++;
                const bool tensor_zero = body.value().inertia_tensor[0] == 0.0f &&
                                         body.value().inertia_tensor[4] == 0.0f &&
                                         body.value().inertia_tensor[8] == 0.0f;
                if (tensor_zero)
                    motion_zero_tensor[body.value().motion_type]++;
                if (motion_sample_names.find(body.value().motion_type) == motion_sample_names.end())
                    motion_sample_names[body.value().motion_type] = entry.name;
                const bool diagonal_positive = body.value().inertia_tensor[0] > 0.0f &&
                                               body.value().inertia_tensor[4] > 0.0f &&
                                               body.value().inertia_tensor[8] > 0.0f;
                if (diagonal_positive)
                    ++tensor_diagonal_positive;
                else
                    ++tensor_diagonal_degenerate;

                if (!body.value().has_shape_reference)
                    continue;
                ++shape_refs;
                const PfxObject *shape_object =
                    graph.value().find_object(body.value().shape_object);
                if (shape_object == nullptr)
                    continue;
                ++shape_refs_resolved;
                if (shape_object->class_name.find("Shape") != std::string::npos)
                    ++shape_refs_shape_class;

                JCResult<JCPhysicsPfxShapeDesc> shape =
                    jc_pfx_decode_shape_tree(graph.value(), body.value().shape_object, source);
                if (!shape) {
                    if (shape.error().code == JCErrorCode::out_of_range ||
                        shape.error().code == JCErrorCode::malformed) {
                        ++structural_failures;
                        note_failure(source, shape.error().format());
                    } else {
                        ++nonfinite_failures;
                        note_failure(source, shape.error().format());
                    }
                    continue;
                }
                ++shape_trees;
                const JCPhysicsPfxShapeDesc &tree = shape.value();
                shape_kind_histogram[std::string(to_string_kind(tree.kind))]++;
                motion_kind_histogram[{body.value().motion_type,
                                       std::string(to_string_kind(tree.kind))}]++;
                if (tree.kind == JCPhysicsPfxShapeKind::deferred)
                    deferred_reason_histogram[tree.deferred_reason]++;

                // Layout statistics that back the documented conventions.
                switch (tree.kind) {
                case JCPhysicsPfxShapeKind::box: {
                    ++box_count;
                    if (tree.radius == 0.05f)
                        ++box_margin_005;
                    break;
                }
                case JCPhysicsPfxShapeKind::capsule: {
                    ++capsule_count;
                    const std::array<float, 3> delta = {tree.capsule_b[0] - tree.capsule_a[0],
                                                        tree.capsule_b[1] - tree.capsule_a[1],
                                                        tree.capsule_b[2] - tree.capsule_a[2]};
                    const float half_length =
                        0.5f *
                        std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
                    if (!(half_length > tree.radius))
                        ++capsule_degenerate;
                    break;
                }
                case JCPhysicsPfxShapeKind::convex_hull: {
                    ++convex_count;
                    // The vector4 element size (16) for vertices and planes
                    // is pinned by the exact-fit check: a payload whose size
                    // equals 0x20 + nv*16 + np*16 confirms the element size.
                    // The plane count is re-read from the header (the
                    // descriptor keeps the validated vertices only).
                    std::uint64_t planes = 0;
                    if (shape_object->payload.size() >= kPfxConvexPlanesArray + 8) {
                        planes = read_le_u32_at(shape_object->payload, kPfxConvexPlanesArray + 4);
                    }
                    const std::uint64_t exact = kPfxConvexVerticesShapeSize +
                                                tree.vertices.size() * kPfxVector4Bytes +
                                                planes * kPfxVector4Bytes;
                    if (shape_object->payload.size() == exact)
                        ++convex_exact_fit;
                    else
                        ++convex_loose_fit;
                    break;
                }
                case JCPhysicsPfxShapeKind::compound:
                case JCPhysicsPfxShapeKind::mesh:
                    break;
                case JCPhysicsPfxShapeKind::sphere:
                case JCPhysicsPfxShapeKind::deferred:
                    break;
                }
            }

            // List/transform statistics over every shape object (not only
            // the ones a rigid body references).
            for (const PfxObject &object : graph.value().objects) {
                if (object.class_name == kPfxClassNameListShape) {
                    if (object.payload.size() >= kPfxListChildrenArray + 8) {
                        const std::uint32_t children = static_cast<std::uint32_t>(
                            read_le_u32_at(object.payload, kPfxListChildrenArray + 4));
                        list_children_min =
                            std::min(list_children_min, static_cast<std::uint64_t>(children));
                        list_children_max =
                            std::max(list_children_max, static_cast<std::uint64_t>(children));
                    }
                } else if (object.class_name == kPfxClassNameTransformShape) {
                    ++transform_count;
                }
            }
        }
    }

    INFO("parsed files: " << parsed_files);
    INFO("rigid bodies: " << rigid_bodies << " (floating " << floating_bodies << ")");
    INFO("rb payload sizes: 0xC0 " << rb_payload_0xc0 << ", 0xD0 " << rb_payload_0xd0 << ", other "
                                   << rb_payload_other);
    INFO("decode failures: structural " << structural_failures << ", non-finite "
                                        << nonfinite_failures << ", other "
                                        << decode_failures_other);
    for (const std::string &failure : first_failures)
        INFO("failure: " << failure);
    // Catch2 INFO messages are popped at the end of their block scope, so
    // per-entry INFO lines inside a loop never reach the assertions below;
    // each histogram is formatted as one pre-built multi-line string.
    std::string motion_lines;
    for (const auto &[byte, count] : motion_histogram)
        motion_lines += "  motion " + std::to_string(static_cast<unsigned>(byte)) + ": " +
                        std::to_string(count) + "\n";
    std::string deactivator_lines;
    for (const auto &[byte, count] : deactivator_histogram)
        deactivator_lines += "  deactivator " + std::to_string(static_cast<unsigned>(byte)) + ": " +
                             std::to_string(count) + "\n";
    INFO("motion byte histogram:\n" << motion_lines);
    INFO("deactivator byte histogram:\n" << deactivator_lines);
    std::string motion_kind_lines;
    for (const auto &[key, count] : motion_kind_histogram)
        motion_kind_lines += "  motion " + std::to_string(static_cast<unsigned>(key.first)) +
                             " x " + key.second + ": " + std::to_string(count) + "\n";
    std::string mass_lines;
    for (const auto &[byte, count] : motion_zero_mass)
        mass_lines += "  motion " + std::to_string(static_cast<unsigned>(byte)) +
                      " zero mass: " + std::to_string(count) + "\n";
    for (const auto &[byte, count] : motion_positive_mass)
        mass_lines += "  motion " + std::to_string(static_cast<unsigned>(byte)) +
                      " positive mass: " + std::to_string(count) + "\n";
    std::string tensor_lines;
    for (const auto &[byte, count] : motion_zero_tensor)
        tensor_lines += "  motion " + std::to_string(static_cast<unsigned>(byte)) +
                        " zero tensor: " + std::to_string(count) + "\n";
    std::string sample_lines;
    for (const auto &[byte, name] : motion_sample_names)
        sample_lines +=
            "  motion " + std::to_string(static_cast<unsigned>(byte)) + " sample: " + name + "\n";
    INFO("motion x shape kind:\n" << motion_kind_lines);
    INFO("mass by motion byte:\n" << mass_lines);
    INFO("zero tensor by motion byte:\n" << tensor_lines);
    INFO("sample entry names:\n" << sample_lines);
    INFO("tensor diagonal: positive " << tensor_diagonal_positive << ", degenerate "
                                      << tensor_diagonal_degenerate);
    INFO("shape references: " << shape_refs << ", resolved " << shape_refs_resolved
                              << ", shape-class " << shape_refs_shape_class);
    INFO("shape trees decoded: " << shape_trees);
    std::string kind_lines;
    for (const auto &[kind, count] : shape_kind_histogram)
        kind_lines += "  " + kind + ": " + std::to_string(count) + "\n";
    std::string deferred_lines;
    for (const auto &[reason, count] : deferred_reason_histogram)
        deferred_lines += "  " + reason + ": " + std::to_string(count) + "\n";
    INFO("shape kind histogram:\n" << kind_lines);
    INFO("deferred reasons:\n" << deferred_lines);
    INFO("box margin 0.05: " << box_margin_005 << " / " << box_count);
    INFO("capsule degenerate (half length <= radius): " << capsule_degenerate << " / "
                                                        << capsule_count);
    INFO("convex exact fit (16-byte elements): " << convex_exact_fit << ", loose "
                                                 << convex_loose_fit << " / " << convex_count);
    INFO("list children: min " << (list_children_min == ~0ull ? 0 : list_children_min) << ", max "
                               << list_children_max);
    INFO("transform shape objects: " << transform_count);

    // The gate: zero structural failures at the documented offsets. Data
    // quality findings (non-finite values, degenerate capsules, unmapped
    // motion bytes) are reported above, not gate failures at this stage.
    REQUIRE(structural_failures == 0);
    REQUIRE(decode_failures_other == 0);
    if (rigid_bodies > 0) {
        // The 0x04 shape reference must resolve for the mapping to work at
        // all: report the rate and require at least the dynamic-prop path to
        // function (a zero resolution rate would invalidate kPfxRbShapeRef).
        REQUIRE(shape_refs_resolved > 0);
    }
}