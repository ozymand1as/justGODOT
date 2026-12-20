#pragma once

#include <cstddef>

namespace just_godot {

// Fixed capacity of the mission-flow checkpoint blob (docs/playability-plan.md
// W5.5). The blob itself (mission_flow.hpp: MissionFlow::checkpoint_blob) is
// self-describing (magic, version, payload size, FNV hash) and carries the
// mission flow bookkeeping plus the full MissionRuntimeSnapshot. The save
// system carries it as one opaque fixed-size record payload
// (JCRecordKind::mission_flow), so the record size is this capacity and the
// unused tail is zero. A state larger than this is rejected at capture (an
// empty blob), never truncated.
inline constexpr std::size_t kJCMissionCheckpointBlobBytes = 16384;

} // namespace just_godot
