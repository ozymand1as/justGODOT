#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// M7 audio bank reader — CSW2 `.sab` sample banks and CTF2 `.sob` sound
// object files.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. Each parser
// consumes one complete file payload as a byte span and returns immutable
// typed metadata. PCM is NOT decoded here: the runtime mixer (a later layer)
// reads the exposed payload spans on demand (docs/implementation-plan.md
// section 8.1: "Original bank/sequence readers produce PCM or Godot audio
// streams"; voice allocation lives in AudioDirector).
//
// Format evidence: docs/decoding-reference.md section 9 (audio banks and
// sequences) and section 10 (format census). Repository layout:
// docs/implementation-plan.md section 3.2 (assets/audio_bank_reader),
// section 8.1 (audio architecture), section 10 (byte tests plus the optional
// corpus gate), section 13 (contracts, raw fields preserved, one-term-per-
// thing) and milestone M7.
//
// Conventions (both formats are little-endian; the host byte order is never
// assumed; every integer is read through explicit little-endian assembly):
//
// - CSW2 `.sab`: 24-byte header {"CSW2"; version; sample_count; alignment;
//   block_count; bank_slot}, then sample_count × 28-byte descriptors at
//   +0x18 {is_file; channels; rate; data_bytes; loop_start; loop_end;
//   data_offset}. The PCM payload sits at `file_size - block_count *
//   alignment`; a descriptor's data_offset is relative to that payload base
//   and its data bytes are S16LE PCM (mono contiguous, stereo
//   sample-interleaved). Shipped census (docs section 9): 416 banks, 8,658
//   S16LE descriptors — 8,475 mono / 183 stereo; rates 22,050 Hz (8,612),
//   then 11,025/16,000/32,000/44,100/8,000; alignment is always 32; no
//   stored loop point is non-zero; is_file is always 1.
//
// - Version words: the 416 shipped banks carry exactly 0x02000010 (210) and
//   0x02000012 (206). The packing is not decoded; the raw word is preserved
//   and only these two observed revisions are accepted — an unobserved
//   revision is rejected as unsupported rather than guessed.
//
// - CTF2 `.sob`: 16-byte header {"CTF2"; version; object_count; group}, then
//   object_count objects: a 44-byte base {type; flags; gain; item_count at
//   +0x20; unknown bytes preserved raw}, a 64-byte 3D block when `type & 1`,
//   then item_count items. Item kind is the low byte of type: kinds 0/1/5
//   carry 28-byte sound items {loop_flag; bank_slot; sample_index; level;
//   cents; random_cents; random_level}; kinds 8/9 carry 16-byte sequence
//   items {flags; sound_id; object_index; f32 delay_seconds} with absolute
//   delays from the sequence start. The high byte of type is an unverified
//   category flag (observed 0..3): the raw type word is preserved, never
//   coerced. Kinds 32/65 are absent from the shipped banks and unverified
//   (docs sections 9 and 12 item 17): they are rejected as unsupported and
//   no layout for them is invented. A trailing name table of
//   {u32 index; u32 length; bytes} records runs to end of file; every
//   shipped object is named and the index field is sequential.
//
// - CTF2 version: all 219 shipped files carry 0x02000101; only that revision
//   is accepted. `group` is a per-file identifier (shipped values 0..218,
//   one per file) and is preserved raw.
//
// - 3D block: the min/max/rolloff floats sit at block +0x1C/+0x24/+0x28.
//   Shipped values are min 1..500 / max 25..2500 / rolloff 0 or 1, with
//   min > 0, max >= min and rolloff >= 0 in all 661 shipped blocks (the
//   docs' 10/100/1 and 10/50/1 are the common authored cases). The other
//   bytes (zero positions, a secondary distance at +0x20, a u32 pair of 360
//   at +0x34/+0x38) are preserved raw in the block, never interpreted.
//
// - Resolution is by bank slot, never filename: a sound item's bank_slot
//   matches SabBank::header.bank_slot (docs section 9: DLG_M25.sob resolves
//   to the English DLG_ENG_M25.sab through slot 266). Shipped banks reuse
//   slots across languages, so a slot may match several banks; the resolver
//   reports every candidate deterministically and the runtime (language
//   policy, file proximity) picks — this reader invents no tie-break.
//
// - Caps bound every allocation before stream bytes are inspected (header
//   counts, item counts and name lengths are checked against the caps and
//   the remaining bytes before vectors are filled). The formats have no
//   recursion.
//
// - All decoded fields carry JCProvenance::decoded (shipped bytes establish
//   the layout). Unknown/raw fields are preserved, not coerced.
// ---------------------------------------------------------------------------

// --- Record identity, sizes and caps (docs sections 9 and 10) -----------------

inline constexpr std::size_t kSabHeaderBytes = 0x18;       // magic + 5 u32 fields
inline constexpr std::size_t kSabDescriptorBytes = 28;     // 7 u32 fields
inline constexpr std::uint32_t kSabVersionA = 0x02000010u; // 210 shipped banks
inline constexpr std::uint32_t kSabVersionB = 0x02000012u; // 206 shipped banks
inline constexpr std::uint32_t kSabMaxAlignment = 4096;    // shipped: 32
inline constexpr std::uint32_t kSabMaxSampleCount = 65536; // shipped max: 397
inline constexpr std::uint32_t kSabMaxRate = 384000;       // sanity cap; shipped max: 44100

inline constexpr std::size_t kSobHeaderBytes = 0x10;   // magic + 3 u32 fields
inline constexpr std::size_t kSobObjectBaseBytes = 44; // 0x2C
inline constexpr std::size_t kSobThreeDBlockBytes = 64;
inline constexpr std::size_t kSobSoundItemBytes = 28;      // kinds 0/1/5
inline constexpr std::size_t kSobSequenceItemBytes = 16;   // kinds 8/9
inline constexpr std::uint32_t kSobVersion = 0x02000101u;  // all 219 shipped files
inline constexpr std::uint32_t kSobMaxObjectCount = 65536; // shipped max: 397
inline constexpr std::uint32_t kSobMaxItemCount = 65536;
inline constexpr std::uint32_t kSobMaxNameLength = 4096;

// Offsets inside the CSW2 descriptor record (docs section 9).
inline constexpr std::size_t kSabDescIsFile = 0x00;
inline constexpr std::size_t kSabDescChannels = 0x04;
inline constexpr std::size_t kSabDescRate = 0x08;
inline constexpr std::size_t kSabDescDataBytes = 0x0C;
inline constexpr std::size_t kSabDescLoopStart = 0x10;
inline constexpr std::size_t kSabDescLoopEnd = 0x14;
inline constexpr std::size_t kSabDescDataOffset = 0x18;

// Offsets inside the 64-byte CTF2 3D block (docs section 9 + shipped census).
inline constexpr std::size_t kSob3dMinDistance = 0x1C;
inline constexpr std::size_t kSob3dMaxDistance = 0x24;
inline constexpr std::size_t kSob3dRolloff = 0x28;

// --- CSW2 `.sab` sample bank models (docs section 9) --------------------------

struct SabHeader {
    // Raw version word; the packing is not decoded. Shipped banks carry
    // exactly kSabVersionA (210 files) or kSabVersionB (206 files).
    std::uint32_t version = 0;
    // Number of 28-byte descriptors that follow the header.
    std::uint32_t sample_count = 0;
    // Payload alignment in bytes; always 32 in the shipped banks.
    std::uint32_t alignment = 0;
    // Number of alignment-sized payload blocks; the payload occupies
    // block_count * alignment bytes ending at the end of the file.
    std::uint32_t block_count = 0;
    // Sample-bank slot. Sound items reference banks by this slot, never by
    // filename (docs section 9). Shipped slots are not unique: 54 slots are
    // shared by several banks (e.g. slot 266 spans five language banks).
    std::uint32_t bank_slot = 0;
};

struct SabDescriptor {
    // Raw +0x00 flag; always 1 in the shipped banks. Preserved, not coerced.
    std::uint32_t is_file = 0;
    // Channel count; shipped banks are mono (1) or stereo (2). Stereo PCM is
    // sample-interleaved (docs section 9).
    std::uint32_t channels = 0;
    // Sample rate in Hz; shipped values are 8,000..44,100.
    std::uint32_t rate = 0;
    // PCM payload size in bytes for all channels (S16LE: a multiple of
    // 2 * channels).
    std::uint32_t data_bytes = 0;
    // Loop start in frames; always 0 in the shipped banks (docs section 9:
    // "No stored loop point is non-zero"). Preserved raw.
    std::uint32_t loop_start = 0;
    // Loop end in frames; always 0 in the shipped banks. Preserved raw.
    std::uint32_t loop_end = 0;
    // Payload offset in bytes, relative to the bank's payload base
    // (file_size - block_count * alignment) and block-aligned.
    std::uint32_t data_offset = 0;

    // Number of whole S16LE frames (data_bytes / (2 * channels)); 0 when
    // channels is 0 (the parser rejects channels 0, so this is defensive).
    [[nodiscard]] std::uint64_t frame_count() const noexcept {
        if (channels == 0) {
            return 0;
        }
        return static_cast<std::uint64_t>(data_bytes) / (2ull * channels);
    }
};

struct SabBank {
    SabHeader header;
    // One descriptor per sample, in file order.
    std::vector<SabDescriptor> descriptors;
    // The source bytes this bank was parsed from. A view, not a copy: the
    // payload spans below alias it, so the source must outlive the bank.
    std::span<const std::uint8_t> bytes;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;

    // First payload byte in the source: bytes.size() - block_count *
    // alignment (docs section 9). The parser validated this range.
    [[nodiscard]] std::uint64_t payload_offset() const noexcept {
        return bytes.size() - static_cast<std::uint64_t>(header.block_count) * header.alignment;
    }

    // Payload region size in bytes: block_count * alignment.
    [[nodiscard]] std::uint64_t payload_size() const noexcept {
        return static_cast<std::uint64_t>(header.block_count) * header.alignment;
    }

    // PCM span of one descriptor, aliasing `bytes`. Returns an empty span
    // for an out-of-range index; the parser validated every in-range span.
    [[nodiscard]] std::span<const std::uint8_t>
    payload(std::size_t descriptor_index) const noexcept;
};

// Parses one complete CSW2 `.sab` bank. Inputs: the file bytes and an
// optional `source` label for errors (defaults to "CSW2"; callers pass the
// bank path or record id). Outputs: SabBank with the header, every
// descriptor and payload spans into `bytes`; no PCM is decoded.
// Errors (malformed): bad magic, short header (< 24 B), a sample_count
// above kSabMaxSampleCount, an alignment of 0 or above kSabMaxAlignment, a
// payload (block_count * alignment) that overflows or exceeds the file, a
// descriptor table reaching past the payload base, a descriptor whose
// data_offset + data_bytes exceeds the payload, a data_offset that is not
// block-aligned, data_bytes that is not a multiple of 2 * channels, or
// channels/rate of 0. Errors (unsupported): a version word other than
// kSabVersionA/kSabVersionB, a channel count above 2 (shipped banks are
// mono/stereo only) or a rate above kSabMaxRate. All shipped banks (416
// files, 8,658 descriptors) parse with zero failures. Provenance: decoded.
// Testable from byte vectors; no file I/O.
[[nodiscard]] JCResult<SabBank> jc_parse_sab_bank(std::span<const std::uint8_t> bytes,
                                                  std::string_view source = "CSW2");

// --- CTF2 `.sob` sound object models (docs section 9) -------------------------

struct SobHeader {
    // Raw version word; all 219 shipped files carry kSobVersion.
    std::uint32_t version = 0;
    // Number of objects that follow the header.
    std::uint32_t object_count = 0;
    // Raw group identifier; a per-file value in the shipped banks
    // (0..218, one per file). Preserved, not interpreted.
    std::uint32_t group = 0;
};

// One 28-byte sound item (object kinds 0/1/5).
struct SobSoundItem {
    // Raw +0x00 loop flag: 0 = one-shot, 1 = looped (both observed; 301 of
    // 2,872 shipped items loop). Kept as the raw word.
    std::uint32_t loop_flag = 0;
    // Bank slot of the referenced `.sab` (matches SabHeader::bank_slot).
    // Resolution is by slot, never filename (docs section 9).
    std::uint32_t bank_slot = 0;
    // Sample index into that bank's descriptor table.
    std::uint32_t sample_index = 0;
    // Raw playback level, cents pitch offset and the random ranges; the
    // units are not decoded by this reader and are preserved verbatim.
    std::int32_t level = 0;
    std::int32_t cents = 0;
    std::int32_t random_cents = 0;
    std::int32_t random_level = 0;
};

// One 16-byte sequence item (object kinds 8/9). The delay is absolute, in
// seconds from the start of the sequence (docs section 9: the shipped
// WEAPON_RIFLE_ASSAULT sequence steps sit at 0.000/0.412/0.744 s).
struct SobSequenceStep {
    // Raw +0x00 flags; 0 in every shipped sequence item. Preserved.
    std::uint32_t flags = 0;
    // Opaque per-sequence sound id (shipped values 0..153, no cross-
    // reference); preserved, never used as an index.
    std::uint32_t sound_id = 0;
    // Index of the referenced simple object in this same bank; the parser
    // rejects out-of-range references.
    std::uint32_t object_index = 0;
    // Absolute start delay in seconds (f32 as stored).
    float delay_seconds = 0.0f;
};

// The optional 64-byte 3D block present when `type & 1` (docs section 9).
struct SobThreeDBlock {
    // The full 64-byte block, verbatim. The shipped blocks carry zero
    // positions (the game places the emitter in the world), a secondary
    // distance at +0x20 (always <= min_distance) and a u32 pair of 360 at
    // +0x34/+0x38; those bytes are preserved, never interpreted.
    std::array<std::uint8_t, kSobThreeDBlockBytes> raw{};
    // Distance attenuation fields at +0x1C/+0x24/+0x28. Shipped values:
    // min 1..500, max 25..2500, rolloff 0 or 1; min > 0, max >= min and
    // rolloff >= 0 in every shipped block. The docs' common cases are
    // 10/100/1 and 10/50/1.
    float min_distance = 0.0f;
    float max_distance = 0.0f;
    float rolloff = 0.0f;
};

struct SobObject {
    // Raw type word. The item kind is the low byte (0/1/5 sound, 8/9
    // sequence); the high byte is an unverified category flag (observed
    // 0..3) and is preserved raw, never coerced.
    std::uint32_t type = 0;
    // Raw +0x04 flags (shipped values include 0xffffffff, 0..3); preserved.
    std::uint32_t flags = 0;
    // Raw +0x08 gain word; mostly 0 with occasional negative values in the
    // shipped banks. Preserved verbatim (the unit is not decoded here).
    std::int32_t gain = 0;
    // Number of items following the optional 3D block.
    std::uint32_t item_count = 0;
    // The full 44-byte base record, verbatim: the bytes between the known
    // fields (type +0x00, flags +0x04, gain +0x08, item_count +0x20) are
    // unknown and preserved (306 shipped objects carry non-zero bytes
    // there).
    std::array<std::uint8_t, kSobObjectBaseBytes> raw_base{};
    // The 3D block, present exactly when `type & 1` (docs section 9).
    std::optional<SobThreeDBlock> three_d;
    // Sound items (kinds 0/1/5), in file order; empty for sequence objects.
    std::vector<SobSoundItem> sounds;
    // Sequence steps (kinds 8/9), in file order; empty for simple objects.
    std::vector<SobSequenceStep> sequence;

    // The item kind: the low byte of the raw type word.
    [[nodiscard]] std::uint32_t kind() const noexcept { return type & 0xffu; }
    // True when the object carries sound items (kinds 0/1/5): the shipped
    // "playable" objects (2,424 of 2,440). Kinds 2..4 and above 9 are
    // rejected by the parser, so a parsed object is never in that gap.
    [[nodiscard]] bool is_playable() const noexcept {
        const std::uint32_t low = kind();
        return low == 0u || low == 1u || low == 5u;
    }
    // True when the object carries sequence steps (kinds 8/9): 16 shipped.
    [[nodiscard]] bool is_sequence() const noexcept { return !sequence.empty(); }
};

struct SobFile {
    SobHeader header;
    // Objects in file order.
    std::vector<SobObject> objects;
    // Names parallel to objects: names[i] is the name of objects[i]. The
    // trailing name table stores {u32 index; u32 length; bytes} records;
    // every shipped object is named (2,440 objects, 2,440 names) and the
    // index field is sequential, which the parser validates. Name bytes are
    // preserved verbatim.
    std::vector<std::string> names;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete CTF2 `.sob` file. Inputs: the file bytes and an
// optional `source` label for errors (defaults to "CTF2"; callers pass the
// file path or record id). Outputs: SobFile with the header, every object
// (type, raw base, optional 3D block, sound/sequence items) and the names.
// Errors (malformed): bad magic, short header (< 16 B), an object_count
// above kSobMaxObjectCount, a truncated object base, 3D block, item array,
// name record or name bytes, an item_count above kSobMaxItemCount, 3D
// distances that are not finite with min > 0, max >= min and rolloff >= 0,
// a sequence step whose delay is negative or not finite, a sequence step
// referencing an object outside this bank, a name index that is not
// sequential, a name length above kSobMaxNameLength, or a name table that
// does not cover every object exactly once. Errors (unsupported): a
// version word other than kSobVersion, or an object kind other than
// 0/1/5/8/9 — kinds 32/65 are absent from the shipped banks and unverified
// (docs sections 9 and 12 item 17), so no layout for them is invented and
// they are rejected. All shipped files (219 files, 2,440 objects) parse
// with zero failures. Provenance: decoded. Testable from byte vectors; no
// file I/O.
[[nodiscard]] JCResult<SobFile> jc_parse_sob_file(std::span<const std::uint8_t> bytes,
                                                  std::string_view source = "CTF2");

// --- Bank-slot resolution (docs section 9) ------------------------------------

// Outcome of resolving one sound item against the available banks.
enum class JCResolveStatus : std::uint8_t {
    unresolved, // no bank carries the item's slot with the sample in range
    resolved,   // exactly one candidate bank
    ambiguous,  // several banks match (shipped slots span languages)
};

// One resolved sound item. candidate_banks holds the indices into the
// caller's bank span, in input order, for every bank whose header.bank_slot
// equals the item's bank_slot and whose descriptor table holds the item's
// sample_index. Shipped banks reuse slots across languages (slot 266 spans
// five language banks), so ambiguous is normal; picking among candidates is
// the runtime's language/proximity policy, never this reader's.
struct JCResolvedSound {
    std::uint32_t object_index = 0; // index into SobFile::objects
    std::uint32_t item_index = 0;   // index into that object's sounds
    std::uint32_t bank_slot = 0;    // the item's bank_slot
    std::uint32_t sample_index = 0; // the item's sample_index
    std::vector<std::size_t> candidate_banks;
    JCResolveStatus status = JCResolveStatus::unresolved;
};

// Resolves every sound item of every playable object by bank slot (never by
// filename). Inputs: a parsed SobFile and the parsed SabBanks available to
// the runtime. Outputs: one JCResolvedSound per sound item, in object then
// item order. Never fails: an item whose slot matches no bank (or whose
// sample index is out of range for every matching bank) is reported with
// JCResolveStatus::unresolved rather than as an error, so a caller can
// surface missing audio without aborting the whole file. Provenance:
// decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] std::vector<JCResolvedSound> jc_resolve_sob_sounds(const SobFile &sob,
                                                                 std::span<const SabBank> banks);

} // namespace just_godot
