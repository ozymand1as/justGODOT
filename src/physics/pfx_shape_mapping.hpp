#pragma once

#include "physics/jc_physics_world.hpp"
#include "physics/pfx_reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// M8 physics stage 2: PFX rigid-body + basic-shape interpretation and the
// Jolt mapping (docs/decoding-reference.md sections 7.2/7.3/7.7,
// docs/implementation-plan.md sections 7.2/7.3/10 and milestone M8).
//
// Pure C++20 domain code: no Godot, no archive, no file I/O, and this header
// carries no Jolt types. Three layers, each unit-testable on its own:
//
// 1. Member decoders (jc_pfx_decode_rigid_body, jc_pfx_decode_shape_tree):
//    raw payload spans -> typed descriptors. Every offset below comes from
//    the executable reflection tables documented in section 7.1 ("Layout
//    comes from executable reflection, not alignment"); every read is
//    bounds-checked against the payload span before the value is touched,
//    and a too-short payload or a non-finite required float is a structured
//    JCError, never a coerced zero.
// 2. The plan seam (jc_pfx_plan_bodies, jc_pfx_body_desc): rigid bodies are
//    paired with their shape objects, the COM/shape-offset rule of section
//    7.7 is applied, the motion-type byte is mapped, and a mappable plan
//    becomes a JCPhysicsBodyDesc. Plans never fail the scan: a body that
//    cannot be mapped carries a skip_reason and the rest of the graph still
//    plans.
// 3. The world populator (jc_pfx_populate_world): plans + descs are created
//    as JCPhysicsWorld bodies in deterministic record order.
//
// Member offsets (section 7.2). hkRigidBody is 0xC0 bytes; the decoder
// requires at least the fixed size and rejects anything shorter:
//
//   0x04 shape object reference (u32; jcause-rework remaster
//        physics/pfx_graph.cpp kShapeRef, the shipped-payload uniformity
//        note there; the corpus gate in tests/cpp/test_pfx_shape_mapping.cpp
//        reports the resolution rate)
//   0x20 position vector4        0x30 rotation quaternion (x, y, z, w)
//   0x40 linear velocity vector4 0x50 angular velocity vector4
//   0x60 inertia tensor matrix3  0x90 centre of mass vector4
//   0xA0 mass  0xA4 linear damping  0xA8 angular damping  0xAC friction
//   0xB0 restitution  0xB4 motion type byte  0xB5 deactivator byte
//
// The inertia tensor is a matrix3: three vector4 rows with a 16-byte stride
// (0x60..0x90), so the diagonal sits at 0x60/0x70/0x80. The factory copies
// the tensor DIAGONAL only into the inverse inertia; off-diagonals are
// dropped by design and no mass-property recompute happens on the creation
// path (section 7.2, M61 Unicorn trace: scalar tensor bytes reach motion
// verbatim). jc_pfx_body_desc therefore feeds the diagonal to
// JCPhysicsBodyDesc::provided_inertia/inertia_diagonal and JCPhysicsWorld
// uses Jolt's MassAndInertiaProvided; the off-diagonals stay in
// JCPhysicsRigidBodyDesc::inertia_tensor for provenance only.
//
// pfxFloatingRigidBody is 0xD0 and adds a BoyancyComponent at 0xC0; the
// decoder reads the base rigid-body part and flags is_floating. Buoyancy
// forces are deferred (section 7.5/7.15/7.16).
//
// Shape layouts (section 7.3). Fixed sizes and member offsets:
//
//   hkBoxShape            0x20; half extents vector4 @0x10; inherited
//                         radius/margin @0x04 (0.05 universally in the
//                         loaded corpus)
//   hkSphereShape         0x08; radius @0x04
//   hkCapsuleShape        0x30; radius @0x04, endpoint A vector4 @0x10,
//                         endpoint B vector4 @0x20
//   hkConvexVerticesShape 0x20; radius @0x04, vertices array header @0x08
//                         (vector4 elements), planes array header @0x14
//                         (vector4 elements), inline elements @0x20 in
//                         member order (vertices then planes)
//   hkListShape           0x1C; children array header @0x04 (u32 object
//                         references), per-child filter array header @0x10
//                         (u32), inline elements @0x1C in member order
//                         (children then filters)
//   hkTransformShape      0x50; child object reference @0x04, row-major
//                         4x4 @0x10 (64 bytes)
//   hkExtendedBvShape     0x10; bounding proxy @0x04, detailed child @0x08,
//                         extended convex hull @0x0C (not decoded)
//   hkBvShape             0x0C; bounding proxy @0x04, detailed child @0x08
//   hkMoppBvTreeShape     0x0C; collection child @0x04, moppcode reference
//                         @0x08
//   hkStorageMeshShape    0x2C; inherited radius/margin @0x04, indices array
//                         header @0x08 (u32), vector4 vertices array header
//                         @0x14, u8 materials array header @0x20, inline
//                         elements @0x2C in member order (indices, vertices,
//                         materials)
//   hkMeshShape           0xC0; radius @0x04, scaling vector4 @0x10, 12
//                         subpart array headers @0x24..0xB4 (0x0C stride:
//                         stale host pointer, count, capacity),
//                         numBitsForSubpartIndex @0xB4; the pointed vertex/
//                         index buffers are host memory and are NOT
//                         serialized (section 7.3)
//
// Collision coordinates are body-local and match RBMDL local space (section
// 7.3). Vector4 members use x/y/z; the w lane is Havok padding except for
// the rotation quaternion, where all four lanes are the quaternion.
//
// Array members follow the section 7.1 grammar: [stale host pointer, count,
// capacity] inside the fixed part, inline elements appended at the end of
// the payload in member order. jc_pfx_array_view's element region assumes
// the header is the last member of the payload, which these classes are
// not, so the decoders here walk the inline tail themselves from the class
// fixed size and bounds-check every element span against the payload.
//
// Step 4 remainder (docs/next-steps.md "PFX shapes -> Jolt (done) +"): the
// previously deferred shape classes are decoded here.
// - hkExtendedBvShape/hkBvShape: the detailed child @0x08 is the collision
//   shape (the decoder recurses into it and the selected child tree IS the
//   shape); the bounding proxy @0x04 is recorded on the descriptor
//   (bounding_object + bounding_broad_phase_only) and is broad-phase /
//   plane-gate ONLY — it never becomes collision geometry. Child selection
//   follows the original pointer semantics (jcause-rework remaster
//   physics/pfx_graph.cpp): the detailed child is used when it resolves to a
//   shape-class object, otherwise the bounding proxy is used as fallback.
// - hkStorageMeshShape: the stored triangle soup decodes (inline u32 indices,
//   vector4 vertices, u8 materials after the 0x2C fixed part). The motion
//   kind picks the Jolt shape: dynamic -> convex hull of the decoded
//   vertices, static -> MeshShape (section 7.7: Jolt MeshShape has no mass
//   properties). The per-triangle material bytes are preserved verbatim.
// - hkMoppBvTreeShape: the MOPP code object's bytecode is walked with a
//   bounded port of the documented VM (section 5.4; jcause-rework remaster
//   physics/mopp.cpp) into its sorted unique terminal keys. A one-leaf MOPP
//   wrapper flattens into the collection primitive the single terminal key
//   selects (the plan's "MOPP one-leaf flatten"); a missing or malformed code
//   falls back to the decoded child shape (the original's documented
//   fallback). Multi-leaf expansion (terminal-mask filtering) stays deferred:
//   a tree whose code walks to more than one terminal is reported deferred
//   with a reason. The walk is decoded; the one-leaf flatten is labelled
//   NATIVE relative to a full MOPP decode (full multi-leaf expansion is not
//   decoded here, so the single terminal leaf is a scope simplification, not
//   a full BVH/terminal-mask evaluation).
// - hkMeshShape: the 0xC0 fixed part decodes (radius, scaling, the 12 subpart
//   array headers, numBitsForSubpartIndex), but the subpart vertex/index
//   buffers are host pointers and are NOT serialized (section 7.3: zero
//   shipped instances; the original decoder "fabricates no geometry"). The
//   shape therefore carries no collision geometry and is reported deferred
//   with that exact reason — fabricating an inline layout would contradict
//   the decoded evidence. The mesh -> MeshShape/convex-hull path is exercised
//   by hkStorageMeshShape, the class that does serialize geometry.
// Still deferred: hkMultiSphereShape. A shape tree that reaches a deferred
// class is reported as JCPhysicsPfxShapeKind::deferred with a reason and the
// owning body is skipped, never partially mapped.
//
// Transform conversion (section 7.3 warning). PfxTransform is labelled
// row-major, but consumer math uses column-vector multiplication and
// translation m12..14: the translation is the flat words 12..14 of the
// stored 4x4 and the rotation is extracted with the stored rows acting as
// the columns of the rotation matrix (the jcause-rework remaster convention,
// Mat44(rows-as-columns).GetQuaternion(), normalised). Scale/shear in the
// stored matrix is dropped by that convention and labelled here; raw values
// are preserved in JCPhysicsPfxShapeDesc::Child::source_matrix.
//
// COM/shape-offset rule (section 7.7). The body position stays at COM; the
// shape offset is -c where c = decoded_com - mesh_local_centre; the rendered
// mesh shifts by +c. jc_pfx_apply_com_rule computes c/shape_offset/mesh_shift
// and jc_pfx_body_desc carries shape_offset into JCPhysicsBodyDesc, which
// JCPhysicsWorld applies as a translation of the whole shape relative to the
// body position. mesh_local_centre is zero for every stage 2 body (no meshes
// are mapped yet), so c equals the decoded COM; the field exists so the
// rule is implemented and testable before the mesh step lands.
//
// Capsule mapping (section 7.7): endpoints A/B give the midpoint, the half
// length and the axis rotation from +Y (jc_pfx_axis_rotation_from_plus_y).
// Jolt's CapsuleShape is a Y-axis cylinder of half height
// |B - A| / 2 - radius, so a degenerate capsule (half length <= radius) is
// rejected, never clamped.
//
// Motion-type byte (section 7.2). The byte is decoded verbatim into
// JCPhysicsRigidBodyDesc::motion_type. The mapping to JCPhysicsMotionKind is
// a labelled convention, not a pinned decode: corpus evidence (the
// jcause-rework havok_params tests pin oil_barrel.pfx motion type 4, a
// dynamic prop, and pair motionType 4 with MOTION_DYNAMIC in their .blo
// fixture; the stage 2 corpus gate pins byte 4 on 9,443 positive-mass/
// positive-tensor bodies and byte 7 on 3,774 zero-mass/zero-tensor bodies
// with deactivator 1 in static level scenes) maps 4 to dynamic and 7 to
// static_. Every other byte is unmapped at this stage: the owning body is
// skipped with a named reason. The corpus gate reports the shipped byte
// histogram so this mapping can be revisited with evidence. The deactivator
// byte is decoded verbatim and unused (sleep/warm state is deferred,
// section 7.9/plan 9.2).
//
// Stable ordinals (section 7.9): jc_pfx_assign_stable_ordinals stamps
// statics at 0x110000 + n and dynamic props at 0x150000 + n in plan order,
// keeping any ordinal the caller already stamped. The scene-level "authored
// prop instance index" of section 7.9 belongs to the world assembler (later
// increment); plan order is the deterministic stand-in here.
//
// Determinism: plans follow record order, populate creates bodies in plan
// order, and no hash/map iteration order leaks into any result. Endianness:
// every multi-byte word is assembled little-endian from bytes; the host byte
// order is never assumed.
//
// Provenance: all decoded fields carry the graph's provenance (shipped bytes
// establish the layout); the motion-byte mapping and the transform
// conversion are labelled conventions as described above.
// ---------------------------------------------------------------------------

// --- hkRigidBody member offsets and fixed sizes (docs section 7.2) ----------

inline constexpr std::size_t kPfxRigidBodySize = 0xC0;
inline constexpr std::size_t kPfxFloatingRigidBodySize = 0xD0;
inline constexpr std::size_t kPfxRbShapeRef = 0x04;
inline constexpr std::size_t kPfxRbPosition = 0x20;
inline constexpr std::size_t kPfxRbRotation = 0x30;
inline constexpr std::size_t kPfxRbLinearVelocity = 0x40;
inline constexpr std::size_t kPfxRbAngularVelocity = 0x50;
inline constexpr std::size_t kPfxRbInertiaTensor = 0x60;
inline constexpr std::size_t kPfxRbInertiaRowStride = 16; // matrix3 = 3 vector4 rows
inline constexpr std::size_t kPfxRbCenterOfMass = 0x90;
inline constexpr std::size_t kPfxRbMass = 0xA0;
inline constexpr std::size_t kPfxRbLinearDamping = 0xA4;
inline constexpr std::size_t kPfxRbAngularDamping = 0xA8;
inline constexpr std::size_t kPfxRbFriction = 0xAC;
inline constexpr std::size_t kPfxRbRestitution = 0xB0;
inline constexpr std::size_t kPfxRbMotionType = 0xB4;
inline constexpr std::size_t kPfxRbDeactivator = 0xB5;

inline constexpr std::string_view kPfxClassNameRigidBody = "hkRigidBody";
inline constexpr std::string_view kPfxClassNameFloatingRigidBody = "pfxFloatingRigidBody";

// Motion-type byte values with shipped evidence (labelled convention, see
// the header comment). Corpus gate histogram (13,217 shipped rigid bodies,
// tests/cpp/test_pfx_shape_mapping.cpp): byte 4 on 9,443 bodies — all with
// positive mass and a positive tensor diagonal (samples: cargo_pallet.pfx,
// oil_barrel.pfx) — maps to dynamic; byte 7 on 3,774 bodies — all with zero
// mass and a zero tensor diagonal, deactivator byte 1 (sample:
// sp_gen_camp2.pfs, static level geometry) — maps to static_. The static
// mapping is a labelled inference: zero mass + zero inertia fits static and
// kinematic equally, and stage 1 has no kinematic bodies; every other byte
// is unmapped and skips with a named reason.
inline constexpr std::uint8_t kPfxMotionTypeDynamic = 4;
inline constexpr std::uint8_t kPfxMotionTypeStatic = 7;

// --- Shape class names, fixed sizes and member offsets (docs section 7.3) ---

inline constexpr std::string_view kPfxClassNameBoxShape = "hkBoxShape";
inline constexpr std::string_view kPfxClassNameSphereShape = "hkSphereShape";
inline constexpr std::string_view kPfxClassNameCapsuleShape = "hkCapsuleShape";
inline constexpr std::string_view kPfxClassNameConvexVerticesShape = "hkConvexVerticesShape";
inline constexpr std::string_view kPfxClassNameListShape = "hkListShape";
inline constexpr std::string_view kPfxClassNameTransformShape = "hkTransformShape";

inline constexpr std::size_t kPfxBoxShapeSize = 0x20;
inline constexpr std::size_t kPfxBoxMargin = 0x04;      // inherited radius/margin (0.05 in corpus)
inline constexpr std::size_t kPfxBoxHalfExtents = 0x10; // vector4
inline constexpr std::size_t kPfxSphereShapeSize = 0x08;
inline constexpr std::size_t kPfxSphereRadius = 0x04;
inline constexpr std::size_t kPfxCapsuleShapeSize = 0x30;
inline constexpr std::size_t kPfxCapsuleRadius = 0x04;
inline constexpr std::size_t kPfxCapsuleVertexA = 0x10; // vector4
inline constexpr std::size_t kPfxCapsuleVertexB = 0x20; // vector4
inline constexpr std::size_t kPfxConvexVerticesShapeSize = 0x20;
inline constexpr std::size_t kPfxShapeMargin =
    0x04; // inherited radius/margin (shared by convex/list)
inline constexpr std::size_t kPfxConvexVerticesArray =
    0x08; // [ptr, count, capacity], vector4 elements
inline constexpr std::size_t kPfxConvexPlanesArray =
    0x14; // [ptr, count, capacity], vector4 elements
inline constexpr std::size_t kPfxConvexInlineStart = 0x20; // vertices then planes
inline constexpr std::size_t kPfxVector4Bytes = 16;
inline constexpr std::size_t kPfxListShapeSize = 0x1C;
inline constexpr std::size_t kPfxListChildrenArray = 0x04; // [ptr, count, capacity], u32 elements
inline constexpr std::size_t kPfxListFilterArray = 0x10;   // [ptr, count, capacity], u32 elements
inline constexpr std::size_t kPfxListInlineStart = 0x1C;   // children then filters
inline constexpr std::size_t kPfxU32Bytes = 4;
inline constexpr std::size_t kPfxTransformShapeSize = 0x50;
inline constexpr std::size_t kPfxTransformChild = 0x04;
inline constexpr std::size_t kPfxTransformMatrix = 0x10; // row-major 4x4, 64 bytes
inline constexpr std::size_t kPfxTransformMatrixWords = 16;
// Flat word indexes of the translation in the stored 4x4 (docs section 7.3:
// consumer math uses column-vector multiplication and translation m12..14).
inline constexpr std::size_t kPfxTransformTranslationWord = 12;

// Shape class names of the step 4 remainder (decoded) plus the class still
// deferred at this stage (hkMultiSphereShape; see the header comment).
inline constexpr std::string_view kPfxClassNameStorageMeshShape = "hkStorageMeshShape";
inline constexpr std::string_view kPfxClassNameMeshShape = "hkMeshShape";
inline constexpr std::string_view kPfxClassNameMoppBvTreeShape = "hkMoppBvTreeShape";
inline constexpr std::string_view kPfxClassNameExtendedBvShape = "hkExtendedBvShape";
inline constexpr std::string_view kPfxClassNameBvShape = "hkBvShape";
inline constexpr std::string_view kPfxClassNameMultiSphereShape = "hkMultiSphereShape";

// --- Step 4 remainder: BV / MOPP / storage-mesh member offsets ---------------
// (docs sections 7.3/7.7; the jcause-rework remaster physics/pfx_graph.cpp
// kExtendedBvBounding/kExtendedBvChild/kMoppChild/kMoppCode/kStorageMesh*.)

// hkBvShape / hkExtendedBvShape (bounding-vs-detailed child selection).
inline constexpr std::size_t kPfxBvShapeSize = 0x0C;         // hkBvShape fixed part
inline constexpr std::size_t kPfxExtendedBvShapeSize = 0x10; // hkExtendedBvShape fixed part
inline constexpr std::size_t kPfxBvBounding = 0x04;          // bounding proxy (broad phase only)
inline constexpr std::size_t kPfxBvChild = 0x08;             // detailed collision child
// hkMoppBvTreeShape (MOPP terrain).
inline constexpr std::size_t kPfxMoppBvTreeShapeSize = 0x0C;
inline constexpr std::size_t kPfxMoppChild = 0x04; // shape collection child
inline constexpr std::size_t kPfxMoppCode = 0x08;  // moppcode object reference
// hkStorageMeshShape (stored triangle soup).
inline constexpr std::size_t kPfxStorageMeshShapeSize = 0x2C;
inline constexpr std::size_t kPfxStorageMeshRadius = 0x04;      // inherited radius/margin
inline constexpr std::size_t kPfxStorageMeshIndices = 0x08;     // [ptr, count, capacity], u32
inline constexpr std::size_t kPfxStorageMeshVertices = 0x14;    // [ptr, count, capacity], vector4
inline constexpr std::size_t kPfxStorageMeshMaterials = 0x20;   // [ptr, count, capacity], u8
inline constexpr std::size_t kPfxStorageMeshInlineStart = 0x2C; // indices, vertices, materials
// hkMeshShape (fixed part only; the subpart buffers are host memory).
inline constexpr std::size_t kPfxMeshShapeSize = 0xC0;
inline constexpr std::size_t kPfxMeshShapeScaling = 0x10;  // vector4 (scale/shear dropped)
inline constexpr std::size_t kPfxMeshShapeSubparts = 0x24; // 12 array headers, 0x0C stride
inline constexpr std::size_t kPfxMeshShapeSubpartStride = 0x0C;
inline constexpr std::size_t kPfxMeshShapeSubpartCount = 12;
inline constexpr std::size_t kPfxMeshShapeNumBits = 0xB4; // numBitsForSubpartIndex

// MOPP code frame (docs section 5.4; the jcause-rework remaster
// physics/mopp.hpp kMoppHeaderSize): a 0x30-byte quantization/build header
// (offset vector4 @0x00, scale @0x0C, 0xFF constant @0x10, payload byte count
// @0x20, build type @0x24) followed by the big-endian bytecode at @0x30.
inline constexpr std::size_t kPfxMoppCodeHeaderSize = 0x30;
inline constexpr std::size_t kPfxMoppCodeScale = 0x0C;
inline constexpr std::size_t kPfxMoppCodeTotalSize = 0x20;
// Native safety rails for the bytecode walk (the decoded remaster reader uses
// 1<<24 for both; shipped codes average a few hundred commands, so these
// bounds never truncate real data while keeping the walk's memory bounded).
// Labelled native: a walk that exceeds a rail is a structured MOPP failure
// (the decoded child-shape fallback then applies), never a crash.
inline constexpr std::uint32_t kPfxMoppMaxCommands = 1u << 22;
inline constexpr std::uint32_t kPfxMoppMaxStates = 1u << 20;

// Recursion guard for shape-tree child references (cycles are structured
// errors, never infinite recursion).
inline constexpr std::size_t kPfxMaxShapeDepth = 32;

// --- Layer 1: rigid-body member decode (docs section 7.2) --------------------

// One decoded hkRigidBody / pfxFloatingRigidBody. Vector members keep the
// x/y/z lanes; the rotation quaternion keeps all four lanes in (x, y, z, w)
// order. inertia_tensor is row-major 3x3 (the full matrix3, including the
// off-diagonals the factory drops); the diagonal is [0], [4], [8].
// shape_object/has_shape_reference carry the 0x04 shape reference
// (kPfxNoParent when the payload authored "no shape"). motion_type and
// deactivator are the verbatim bytes at 0xB4/0xB5. is_floating marks
// pfxFloatingRigidBody (buoyancy deferred).
struct JCPhysicsRigidBodyDesc {
    std::uint32_t object_index = 0;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    std::array<float, 9> inertia_tensor{}; // row-major 3x3; diagonal [0], [4], [8]
    std::array<float, 3> center_of_mass{};
    float mass = 0.0f;
    float linear_damping = 0.0f;
    float angular_damping = 0.0f;
    float friction = 0.0f;
    float restitution = 0.0f;
    std::uint8_t motion_type = 0;
    std::uint8_t deactivator = 0;
    std::uint32_t shape_object = 0;
    bool has_shape_reference = false;
    bool is_floating = false;
};

// Decodes one rigid-body payload. Inputs: the raw payload span, the resolved
// class name (must be kPfxClassNameRigidBody or kPfxClassNameFloatingRigidBody),
// the authored object index and an optional `source` label for errors.
// Outputs: JCPhysicsRigidBodyDesc with every documented member. Errors
// (invalid_argument): an unknown class name. Errors (out_of_range): the
// payload is shorter than the class fixed size (0xC0 / 0xD0) or a member read
// runs past the payload; the offset is the byte position of the failing
// member within the payload. Errors (invalid_argument): any required float
// is non-finite (required = every decoded float except the two bytes, which
// are always valid); sign/range policies live in the plan layer, not here.
// Testable purely from byte vectors. Provenance: decoded.
[[nodiscard]] JCResult<JCPhysicsRigidBodyDesc>
jc_pfx_decode_rigid_body(std::span<const std::uint8_t> payload, std::string_view class_name,
                         std::uint32_t object_index, std::string_view source = "PFX");

// --- Layer 1: shape-tree decode (docs section 7.3) ---------------------------

enum class JCPhysicsPfxShapeKind : std::uint8_t {
    box,
    sphere,
    capsule,
    convex_hull,
    compound, // hkListShape / hkTransformShape, flattened to primitives
    mesh,     // hkStorageMeshShape triangle soup (vertices + indices)
    deferred, // a deferred class was reached; see deferred_reason
};

// One decoded shape tree. Primitives carry their dimensions in body-local
// coordinates. A compound holds flattened primitive children with the
// composed body-local placement (offset/rotation); hkTransformShape wrappers
// are transparent and their raw 4x4 is preserved per child in
// source_matrix (zeros when the child chain passed through no transform).
// A mesh (hkStorageMeshShape) carries the decoded triangle soup: indices are
// triangle triples into vertices (validated against the vertex count at
// decode time) and materials are the authored per-triangle material bytes
// verbatim (preserved, never interpreted — Jolt material instantiation is a
// later increment). Capsule children keep the authored endpoints; the
// midpoint/axis conversion happens in the mapping layer. filter_info is the
// verbatim per-child filter word (collision filters are deferred, section
// 7.6; preserved, never interpreted). record_offset is the payload span's
// position within the graph source for provenance. bounding_object /
// bounding_broad_phase_only record the hkExtendedBvShape/hkBvShape bounding
// proxy (broad-phase/plane-gate only, never collision geometry);
// mopp_terminal records the terminal key a hkMoppBvTreeShape one-leaf
// flatten selected (kPfxNoParent when no flatten happened).
struct JCPhysicsPfxShapeDesc {
    JCPhysicsPfxShapeKind kind = JCPhysicsPfxShapeKind::deferred;
    std::uint32_t object_index = 0;
    std::string class_name;
    std::array<float, 3> half_extents{}; // box
    float radius = 0.0f;                 // sphere radius / capsule radius / convex margin
    std::array<float, 3> capsule_a{};    // capsule endpoints (body-local)
    std::array<float, 3> capsule_b{};
    std::vector<std::array<float, 3>> vertices; // convex hull vertices / mesh vertices
    std::vector<std::uint32_t> indices;         // mesh triangle indices (vertex triples)
    std::vector<std::uint8_t> materials;        // mesh per-triangle material bytes (verbatim)
    struct Child {
        JCPhysicsPfxShapeKind kind = JCPhysicsPfxShapeKind::box; // primitive only
        std::array<float, 3> half_extents{};
        float radius = 0.0f;
        std::array<float, 3> capsule_a{};
        std::array<float, 3> capsule_b{};
        std::vector<std::array<float, 3>> vertices;
        std::array<float, 3> offset{0.0f, 0.0f, 0.0f};         // composed body-local translation
        std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // composed body-local rotation
        std::array<float, 16> source_matrix{}; // raw hkTransformShape 4x4 (zeros: none)
        std::uint32_t filter_info = 0;         // verbatim per-child filter (unused)
    };
    std::vector<Child> children;
    std::string deferred_reason;
    std::size_t record_offset = 0;
    // hkExtendedBvShape/hkBvShape bounding proxy (kPfxNoParent when the
    // payload authored none). bounding_broad_phase_only is true when the
    // tree passed through a BV wrapper: the proxy at 0x04 feeds broad phase /
    // plane gate ONLY and never becomes collision geometry (docs section
    // 7.7; the jcause-rework remaster pointer semantics).
    std::uint32_t bounding_object = kPfxNoParent;
    bool bounding_broad_phase_only = false;
    // hkMoppBvTreeShape one-leaf flatten: the sorted-unique terminal key the
    // bounded MOPP bytecode walk selected (kPfxNoParent when no flatten
    // happened, e.g. the code-missing/code-malformed decoded-child fallback).
    std::uint32_t mopp_terminal = kPfxNoParent;
};

// Decodes the shape tree rooted at one object. Inputs: the parsed graph, the
// root object index and an optional `source` label. Child references
// (hkListShape children, hkTransformShape child, the BV detailed child /
// bounding fallback, the MOPP collection child) resolve through
// PfxGraph::find_object; transform wrappers flatten into their parent with
// the composed placement described in the header comment. BV wrappers
// recurse into the selected child (detailed @0x08, bounding @0x04 fallback)
// and record the bounding proxy as broad-phase-only. MOPP wrappers walk the
// referenced moppcode bytecode (bounded, deterministic) and flatten the one
// terminal leaf, or fall back to the decoded child when the code object is
// missing/malformed. Cycles deeper than kPfxMaxShapeDepth or a reference to
// an already-visiting object are structured errors. Errors (malformed): the
// root or a child object index is not in the graph, or a child reference
// cycle. Errors (out_of_range): a payload is shorter than its class fixed
// size or an inline element span runs past the payload (offset = the failing
// member's byte position within that payload). Errors (invalid_argument): a
// decoded float is non-finite. Deferred classes are NOT errors: the tree
// comes back as JCPhysicsPfxShapeKind::deferred with the reason filled in
// (hkMultiSphereShape, hkMeshShape's unserialized geometry, multi-leaf
// MOPP, invalid storage-mesh soup). Testable purely from a PfxGraph.
// Provenance: decoded (the MOPP bytecode walk is a bounded port of the
// documented remaster VM; the walk safety rails are labelled native in the
// header constants).
[[nodiscard]] JCResult<JCPhysicsPfxShapeDesc>
jc_pfx_decode_shape_tree(const PfxGraph &graph, std::uint32_t object_index,
                         std::string_view source = "PFX");

// --- Layer 2: the plan seam ---------------------------------------------------

// The COM/shape-offset rule of docs section 7.7: c = com - mesh_local_centre,
// shape_offset = -c, mesh_shift = +c. Pure vector arithmetic, exposed so the
// rule is unit-testable and so the plan layer and any future mesh step share
// one implementation.
struct JCPhysicsComRule {
    std::array<float, 3> c{};
    std::array<float, 3> shape_offset{};
    std::array<float, 3> mesh_shift{};
};

[[nodiscard]] inline JCPhysicsComRule jc_pfx_com_rule(std::array<float, 3> com,
                                                      std::array<float, 3> mesh_local_centre) {
    JCPhysicsComRule rule;
    for (std::size_t i = 0; i < 3; ++i) {
        rule.c[i] = com[i] - mesh_local_centre[i];
        rule.shape_offset[i] = -rule.c[i];
        rule.mesh_shift[i] = rule.c[i];
    }
    return rule;
}

// One planned body: the decoded rigid body, its decoded shape tree, the COM
// rule outputs, the mapped motion kind, the stable ordinal and (when the body
// cannot be mapped) the reason. Plans are produced in record order and never
// carry partial state: a failed decode leaves the plan with a skip_reason and
// zeroed decoded members.
struct JCPhysicsBodyPlan {
    std::uint32_t body_object = 0; // the authored object index (stable key)
    std::size_t body_record = 0;   // index into PfxGraph::objects
    JCPhysicsRigidBodyDesc body{};
    JCPhysicsPfxShapeDesc shape{};
    std::array<float, 3> mesh_local_centre{}; // scene hint; zero at this stage
    std::array<float, 3> shape_offset{};      // -c (docs section 7.7)
    std::array<float, 3> mesh_shift{};        // +c (renderer consumes; informational here)
    JCPhysicsMotionKind motion = JCPhysicsMotionKind::dynamic;
    std::uint32_t stable_ordinal = 0; // 0 until stamped
    std::string skip_reason;          // non-empty: the body is not mappable
};

// Recomputes c/shape_offset/mesh_shift from body.center_of_mass and
// mesh_local_centre (docs section 7.7). The plan layer calls this after
// decoding; callers that override mesh_local_centre (a later mesh step) call
// it again. Deterministic pure arithmetic.
void jc_pfx_apply_com_rule(JCPhysicsBodyPlan &plan) noexcept;

// Plans every hkRigidBody / pfxFloatingRigidBody object in the graph, in
// record order. For each: decode the body, decode the shape tree it
// references (0x04), apply the COM rule, map the motion-type byte and run the
// mappability policy (dynamic needs mass > 0; box half extents > 0; sphere
// radius > 0; capsule radius > 0 and half length > radius; convex hull needs
// 4 vertices; compounds need at least one mappable child; a mesh needs at
// least 3 vertices and valid triangle indices, and a DYNAMIC mesh needs
// 4..kJCPhysicsWorldMaxConvexHullPoints vertices because it maps to a
// convex hull (section 7.7: Jolt MeshShape has no mass properties); deferred
// shapes and unresolved references skip with a reason). Nothing here fails
// the scan: per-body problems become skip_reason. Deterministic: record
// order only. Provenance: decoded (see the header comment for the labelled
// conventions).
[[nodiscard]] std::vector<JCPhysicsBodyPlan> jc_pfx_plan_bodies(const PfxGraph &graph);

// Stamps the section 7.9 stable ordinals in plan order: bodies with
// motion static_ take 0x110000 + n and dynamic bodies 0x150000 + n (n counts
// per class, in plan order); plans with a non-zero ordinal keep theirs, and
// skipped plans are never stamped. The scene-level authored prop index of
// section 7.9 belongs to the world assembler; plan order is the deterministic
// stand-in at this stage.
void jc_pfx_assign_stable_ordinals(std::span<JCPhysicsBodyPlan> plans) noexcept;

// Maps the motion-type byte to a motion kind. Labelled convention (see the
// header comment): kPfxMotionTypeDynamic maps to dynamic,
// kPfxMotionTypeStatic maps to static_; every other byte is unmapped at this
// stage and returns false. Exposed so the mapping table is unit-testable and
// the corpus histogram can be checked against it.
[[nodiscard]] inline bool jc_pfx_motion_kind(std::uint8_t motion_byte,
                                             JCPhysicsMotionKind &out) noexcept {
    if (motion_byte == kPfxMotionTypeDynamic) {
        out = JCPhysicsMotionKind::dynamic;
        return true;
    }
    if (motion_byte == kPfxMotionTypeStatic) {
        out = JCPhysicsMotionKind::static_;
        return true;
    }
    return false;
}

// Rotation quaternion (x, y, z, w) taking +Y onto `axis` (the shortest-arc
// formula, with the deterministic antiparallel branch: 180 degrees about X).
// Errors (invalid_argument): a zero-length or non-finite axis. Exposed for
// the capsule mapping and its unit tests.
[[nodiscard]] JCResult<std::array<float, 4>>
jc_pfx_axis_rotation_from_plus_y(std::array<float, 3> axis);

// Maps one plan to a JCPhysicsBodyDesc (pure; no world involved). Capsule:
// half height = |B - A| / 2 - radius (must be > 0), axis rotation from +Y,
// offset = midpoint. Convex hull: the decoded vertices (4..256 points) and
// the decoded margin as the Jolt convex radius. Compound: the flattened
// children (primitives only). Mesh (docs section 7.7): a dynamic body takes
// the convex hull of the decoded mesh vertices with the decoded margin as
// the Jolt convex radius; a static body takes JCPhysicsShapeKind::mesh
// (the static MeshShape collider) with the decoded vertices, triangle
// indices and verbatim material bytes. Friction, restitution and damping: negative
// values are clamped to zero (labelled policy; Jolt requires non-negative
// combine inputs). Inertia: provided_inertia is true when the tensor
// diagonal is all finite and all > 0 (the verbatim MassAndInertiaProvided
// path, docs section 7.2 M61); otherwise the world falls back to
// CalculateInertia (labelled fallback for degenerate authored tensors).
// Errors (invalid_argument): the plan is skipped, a required value is
// non-positive or non-finite, or a shape is deferred/unknown. The plan is
// never mutated.
[[nodiscard]] JCResult<JCPhysicsBodyDesc> jc_pfx_body_desc(const JCPhysicsBodyPlan &plan);

// --- Layer 3: the world populator --------------------------------------------

// What jc_pfx_populate_world did. `created_handles`/`created_objects` are
// parallel vectors in creation order: world handle <-> authored object index.
// `skipped` pairs each skipped body_object with its reason, in plan order.
struct JCPhysicsPopulateSummary {
    std::size_t bodies_planned = 0;
    std::size_t bodies_created = 0;
    std::vector<std::uint32_t> created_handles;
    std::vector<std::uint32_t> created_objects;
    std::vector<std::pair<std::uint32_t, std::string>> skipped;
};

// Plans the graph, stamps stable ordinals and creates every mappable body as
// a JCPhysicsWorld body, in plan order (deterministic). Bodies the world
// rejects despite a valid plan are a structured error (the plan layer
// pre-checks the world contract, so this should not fire on decode-valid
// input); skipped bodies are reported in the summary, never errors. The
// world must be empty or the caller accepts handles continuing its list;
// ordinals are stamped only where still zero. Testable purely against an
// in-memory graph and world. Provenance: decoded.
[[nodiscard]] JCResult<JCPhysicsPopulateSummary> jc_pfx_populate_world(JCPhysicsWorld &world,
                                                                       const PfxGraph &graph);

} // namespace just_godot
