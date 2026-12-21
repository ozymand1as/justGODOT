#include "mission/mission_runtime.hpp"

#include <cmath>
#include <utility>

namespace just_godot {
namespace {

// --- class names (docs/decoding-reference.md 8.1; identical to the reader) --

constexpr std::string_view kClassObjective = "CObjective";
constexpr std::string_view kClassTrigger = "CTrigger";
constexpr std::string_view kClassAgentSpawnPoint = "CAgentSpawnPoint";
constexpr std::string_view kClassVehicleSpawnPoint = "CVehicleSpawnPoint";
constexpr std::string_view kClassDialog = "CDialog";
constexpr std::string_view kClassTimerObject = "CTimerObject";
constexpr std::string_view kClassGuiTimerWindow = "CGuiTimerWindow";
constexpr std::string_view kClassMusicObject = "CMusicObject";
constexpr std::string_view kClassRelay = "CRelay";
constexpr std::string_view kClassGuiCounterObject = "CGuiCounterObject";
constexpr std::string_view kClassCounter = "CCounter";
constexpr std::string_view kClassObjectSpawnPoint = "CObjectSpawnPoint";
constexpr std::string_view kClassTeleport = "CTeleport";
constexpr std::string_view kClassMovie = "CGuiFMVObject";
constexpr std::string_view kClassSequencer = "CSequencerObject";
constexpr std::string_view kClassCyclical = "CCyclical";
constexpr std::string_view kClassActionIcon = "CActionIcon";
constexpr std::string_view kClassDistanceTrigger = "CDistanceTrigger";
constexpr std::string_view kClassSimpleRigid = "CSimpleRigidObject";
constexpr std::string_view kClassDamageable = "CDamageableObject";
constexpr std::string_view kClassDayCycle = "CDayCycle";
constexpr std::string_view kClassForcePulse = "CForcePulse";
constexpr std::string_view kClassRelationControl = "CRelationControl";
constexpr std::string_view kClassFactionRelationSetter = "CFactionRelationSetter";
constexpr std::string_view kClassGroupSpawner = "CGroupSpawner";
constexpr std::string_view kClassGrenadeManager = "CGrenadeManager";
constexpr std::string_view kClassCreationMsg = "CCreationMsg";
constexpr std::string_view kClassMapIcon = "CGuiMapIcon";
constexpr std::string_view kClassItemDropHandler = "CItemDropHandler";
constexpr std::string_view kClassParticle = "CParticleObject";
constexpr std::string_view kClassItemPickup = "CItemPickup";
constexpr std::string_view kClassTrain = "CTrain";
constexpr std::string_view kClassTrainWagon = "CTrainWagon";
constexpr std::string_view kClassSplineAnimation = "CSplineAnimation";
constexpr std::string_view kClassCameraSequence = "CCameraSequence";

// Global state tokens (W5.3; docs section 8.3). Each entry maps one decoded
// authored token to the command it asserts. Order is fixed; the table is the
// single source for indexing and application (no hash-container iteration).
struct GlobalTokenRule {
    std::string_view token;
    WorldCommandKind kind;
    bool enabled;
};

constexpr GlobalTokenRule kGlobalTokenRules[] = {
    {"show_hud", WorldCommandKind::show_hud, true},
    {"hide_hud", WorldCommandKind::show_hud, false},
    {"invulnerable_rico", WorldCommandKind::set_invulnerability, true},
    {"vulnerable_rico", WorldCommandKind::set_invulnerability, false},
    {"ai_blind_all", WorldCommandKind::set_blindness, true},
    {"ai_unblind_all", WorldCommandKind::set_blindness, false},
    // Checkpoint requests (docs 8.3). delayedmemorysave is treated as
    // immediate: the decoded delay is not modelled in this seam.
    {"memorysave", WorldCommandKind::capture_checkpoint, true},
    {"delayedmemorysave", WorldCommandKind::capture_checkpoint, true},
    // The shipped corpus also spells the checkpoint request `MemorySave`
    // (A1M25, A3M15, SETTINGS). W14.B1 deliberate exception: this native
    // global-state table matches exact case, so `MemorySave` is its own row
    // and never aliases `memorysave`; decoded authored lists are ASCII
    // case-insensitive, this table is not.
    {"MemorySave", WorldCommandKind::capture_checkpoint, true},
};

// W12.2 global engine-event rows: authored mission tokens that address game
// systems outside the mission VM. W14.B1: matched ASCII case-insensitively
// like every decoded token list (no prefix matching); each row carries the
// documented handled
// disposition "routed to <system>, no mission-VM state effect" because the
// addressed engine system is not modelled in this seam. The row order is the
// class order of the census report, alphabetical within a class.
constexpr MissionGlobalEventRule kGlobalEventRules[] = {
    // wanted / heat requests.
    {"activate_wanted", "wanted"},
    {"captured_target", "wanted"},
    {"deactivate_wanted", "wanted"},
    {"enable_medium_wanted", "wanted"},
    {"enable_mission_wanted", "wanted"},
    {"enable_target_escaping2", "wanted"},
    // world-simulation streaming toggles.
    {"deactivate_area_worldsim", "world_streaming"},
    {"disable_default_worldsim", "world_streaming"},
    {"unload_worldsim", "world_streaming"},
    // civilian population toggles.
    {"activate_civilians", "population"},
    {"deactivate_civilians", "population"},
    {"despawn_civilians", "population"},
    // province (wanted region) activation.
    {"activate_province", "province"},
    {"deactivate_province", "province"},
    // front-end message / dialog button / icon requests.
    {"disable_info_mess", "hud_message"},
    {"enable_dialog_button", "hud_message"},
    {"show_dialog_icon", "hud_message"},
    {"show_interest_points_tutorial", "hud_message"},
    {"show_new_gue_safehouse_text", "hud_message"},
    {"show_switch_target_tutorial", "hud_message"},
    // Rico faction forcing.
    {"_force_rico_faction", "faction"},
    {"_unforce_rico_faction", "faction"},
    // side-mission lifecycle and driver behaviour requests.
    {"complete_sidemission", "side_mission"},
    {"driver_attack_sidemission", "side_mission"},
    {"driver_flee_sidemission", "side_mission"},
    {"fail_sidemission", "side_mission"},
    // ambient traffic toggles.
    {"disable_default_traffic", "traffic"},
    {"enable_default_traffic", "traffic"},
    // support services (dropoff / extraction).
    {"disable_dropoff", "support"},
    {"disable_extraction", "support"},
    {"enable_extraction", "support"},
    // inventory exchange.
    {"exchange_stuff", "inventory"},
};

// Object-scoped `{GUID}::event` addressing form: '{', a 36-character GUID
// (8-4-4-4-12 hex with '-' at 8/13/18/23), '}', "::" and a non-empty event.
bool is_object_event_token(std::string_view token) noexcept {
    constexpr std::size_t kGuidOffset = 1;
    constexpr std::size_t kGuidLength = 36;
    constexpr std::size_t kClose = kGuidOffset + kGuidLength;
    constexpr std::size_t kSeparator = kClose + 1;
    constexpr std::size_t kEvent = kSeparator + 2;
    if (token.size() <= kEvent || token.front() != '{' || token[kClose] != '}' ||
        token[kSeparator] != ':' || token[kSeparator + 1] != ':') {
        return false;
    }
    for (std::size_t index = 0; index < kGuidLength; ++index) {
        const char character = token[kGuidOffset + index];
        const bool dash = index == 8 || index == 13 || index == 18 || index == 23;
        const bool hex = (character >= '0' && character <= '9') ||
                         (character >= 'a' && character <= 'f') ||
                         (character >= 'A' && character <= 'F');
        if (dash ? character != '-' : !hex) {
            return false;
        }
    }
    return true;
}

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Stable section names; the order is part of the canonical state encoding.
constexpr const char *kHashSections[] = {
    "clock",
    "objectives",
    "triggers",
    "timers",
    "relays",
    "counters",
    "dialogs",
    "music",
    "spawns",
    "spawned",
    "pending",
    "unhandled",
    // W5.3 tail sections (appended: the original indices above never change).
    "teleports",
    "movies",
    "sequencers",
    "cyclicals",
    "class_tokens",
    "globals",
    // W5.5 tail section: mixed into state_hash() only when it carries state.
    "sequencer_end",
    // W5.2 distance trigger rows (same opt-in mixing rule).
    "distance_triggers",
};
constexpr std::size_t kHashSectionCount = sizeof(kHashSections) / sizeof(kHashSections[0]);

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1 : 0);
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

void mix_optional_u64(std::uint64_t &hash, const std::optional<std::uint64_t> &value) noexcept {
    mix_bool(hash, value.has_value());
    if (value.has_value()) {
        mix_u64(hash, *value);
    }
}

// --- token list helper -------------------------------------------------------

// W14.B1: decoded token lists match ASCII case-insensitively (the reference
// MissionRuntime::contains_token rule). `text` is the incoming token verbatim.
bool list_contains(const std::vector<std::string> &tokens, std::string_view text) {
    for (const std::string &token : tokens) {
        if (jc_token_equals_ascii_ci(token, text)) {
            return true;
        }
    }
    return false;
}

// Converts a timer delay in seconds to fixed-clock ticks (plan 6.1):
// llround(seconds * 120), clamped at zero. IEEE double arithmetic keeps the
// conversion deterministic across replays of the same decoded data.
std::uint64_t seconds_to_ticks(float seconds) noexcept {
    const double ticks = std::llround(static_cast<double>(seconds) * 120.0);
    return ticks > 0 ? static_cast<std::uint64_t>(ticks) : 0;
}

// OBB point test for a trigger volume (docs/decoding-reference.md 2.8):
// half-extent per axis = matrix row length * 0.5; a point is inside when its
// projection onto every row axis fits the half-extent. With a NON-unit row,
// |dot(d, unit)| <= len/2  <=>  |dot(d, row)| <= len^2/2  <=>
// 4*dot^2 <= len^4, so the test avoids sqrt. The boundary counts as inside.
// A degenerate row (length at or below kMissionForwardMinLength) never
// contains.
bool trigger_volume_contains(const MissionTransform &transform, MissionVec3 point) {
    const MissionVec3 delta{point.x - transform.position.x, point.y - transform.position.y,
                            point.z - transform.position.z};
    constexpr float kMinLength = MissionTransform::kMissionForwardMinLength;
    for (int row = 0; row < 3; ++row) {
        const float axis_x = transform.values[3 * row + 0];
        const float axis_y = transform.values[3 * row + 1];
        const float axis_z = transform.values[3 * row + 2];
        const float length_squared = axis_x * axis_x + axis_y * axis_y + axis_z * axis_z;
        if (length_squared <= kMinLength * kMinLength) {
            return false; // degenerate axis: never inside
        }
        const float projection = delta.x * axis_x + delta.y * axis_y + delta.z * axis_z;
        if (4.0f * projection * projection > length_squared * length_squared) {
            return false; // outside this axis
        }
    }
    return true;
}

// OBB point test on the decoded volume (W5.2): axes are unit rows and
// half_extents are already row length / 2, so the test is a plain projection.
// The boundary counts as inside, matching the transform test above.
bool trigger_volume_contains(const MissionTriggerVolume &volume, MissionVec3 point) {
    const MissionVec3 delta{point.x - volume.centre.x, point.y - volume.centre.y,
                            point.z - volume.centre.z};
    const MissionVec3 axes[3] = {volume.axis_x, volume.axis_y, volume.axis_z};
    const float extents[3] = {volume.half_extents.x, volume.half_extents.y, volume.half_extents.z};
    for (int row = 0; row < 3; ++row) {
        const float projection =
            delta.x * axes[row].x + delta.y * axes[row].y + delta.z * axes[row].z;
        if (std::abs(projection) > extents[row]) {
            return false; // outside this axis
        }
    }
    return true;
}

// Resolves a mission object reference to a world position for distance
// sampling (native interpretation; CDistanceTrigger's linked object is an
// authored name). Priority, each pass in root order: a display-name match
// (transform, else marker), a link match (marker, else transform), then a named
// point. A1M1 `a1m1_sheldon` resolves through the objective link marker at
// (14694.705, 71.658, -13808.998).
std::optional<MissionVec3> resolve_mission_object_position(const MissionDefinition &definition,
                                                           std::string_view name) {
    for (const MissionObject &object : definition.objects) {
        if (object.display.has_value() && *object.display == name) {
            if (object.transform.has_value()) {
                return object.transform->position;
            }
            if (object.marker.has_value()) {
                return object.marker;
            }
        }
    }
    for (const MissionObject &object : definition.objects) {
        if (object.link.has_value() && *object.link == name) {
            if (object.marker.has_value()) {
                return object.marker;
            }
            if (object.transform.has_value()) {
                return object.transform->position;
            }
        }
    }
    for (const MissionNamedPoint &point : definition.named_points) {
        if (point.name == name && point.has_transform) {
            return point.transform.position;
        }
    }
    return std::nullopt;
}

} // namespace

// --- global engine-event table (W12.2) ------------------------------------------

std::span<const MissionGlobalEventRule> jc_global_mission_event_rules() noexcept {
    return std::span<const MissionGlobalEventRule>(kGlobalEventRules);
}

std::string_view jc_global_mission_event_system(std::string_view token) noexcept {
    for (const MissionGlobalEventRule &rule : kGlobalEventRules) {
        if (jc_token_equals_ascii_ci(rule.token, token)) {
            return rule.system;
        }
    }
    if (is_object_event_token(token)) {
        return "object_event";
    }
    return {};
}

// --- construction -------------------------------------------------------------

MissionRuntime::MissionRuntime(const MissionDefinition &definition) : definition_(definition) {
    for (std::size_t index = 0; index < definition_.objects.size(); ++index) {
        const MissionObject &object = definition_.objects[index];
        const std::string class_name = object.class_name.value_or(std::string());
        if (class_name == kClassObjective) {
            index_object_lists(object);
        } else if (class_name == kClassTrigger) {
            const MissionTriggerFields &fields = *object.trigger;
            trigger_rows_[index] = triggers_.size();
            triggers_.push_back(
                MissionTriggerState{index, fields.starts_enabled.value_or(false), false});
            index_trigger_lists(object);
        } else if ((class_name == kClassAgentSpawnPoint || class_name == kClassVehicleSpawnPoint ||
                    class_name == kClassObjectSpawnPoint) &&
                   object.spawn.has_value()) {
            const MissionSpawnFields &fields = *object.spawn;
            spawn_rows_[index] = spawns_.size();
            const WorldCommandKind kind =
                class_name == kClassVehicleSpawnPoint
                    ? WorldCommandKind::spawn_vehicle
                    : (class_name == kClassObjectSpawnPoint ? WorldCommandKind::spawn_object
                                                            : WorldCommandKind::spawn_agent);
            spawns_.push_back(
                MissionSpawnState{index, kind, fields.deferred, false, false, false, false});
            index_spawn_lists(object);
        } else if (class_name == kClassTimerObject || class_name == kClassGuiTimerWindow) {
            timer_rows_[index] = timers_.size();
            timers_.push_back(MissionTimerState{index, false, false, false, 0});
            index_timer_lists(object);
        } else if (class_name == kClassRelay) {
            relay_rows_[index] = relays_.size();
            relays_.push_back(MissionRelayState{index, true, false});
            index_relay_lists(object);
        } else if (class_name == kClassGuiCounterObject || class_name == kClassCounter) {
            counter_rows_[index] = counters_.size();
            counters_.push_back(MissionCounterState{index, false, 0, false});
            index_counter_lists(object);
        } else if (class_name == kClassDialog) {
            dialog_rows_[index] = dialogs_.size();
            dialogs_.push_back(
                MissionDialogState{index, MissionDialogStatus::idle, std::nullopt, std::nullopt});
            index_dialog_lists(object);
        } else if (class_name == kClassMusicObject) {
            index_music_lists(object);
        } else if (class_name == kClassTeleport) {
            teleport_rows_[index] = teleports_.size();
            teleports_.push_back(MissionTeleportState{index, false});
            index_teleport_lists(object);
        } else if (class_name == kClassMovie) {
            movie_rows_[index] = movies_.size();
            movies_.push_back(MissionMovieState{index, false, 0});
            index_movie_lists(object);
        } else if (class_name == kClassSequencer || class_name == kClassCameraSequence) {
            sequencer_rows_[index] = sequencers_.size();
            sequencers_.push_back(MissionSequencerState{index, false});
            index_sequencer_lists(object);
        } else if (class_name == kClassCyclical) {
            cyclical_rows_[index] = cyclicals_.size();
            MissionCyclicalState state{index, false, 0, 0};
            if (object.cyclical.has_value()) {
                state.enabled = object.cyclical->starts_enabled;
                const std::size_t entries = object.cyclical->entries.size();
                const std::int32_t start = object.cyclical->start_index;
                state.cursor =
                    entries == 0 ? 0 : static_cast<std::size_t>(start < 0 ? 0 : start) % entries;
            }
            cyclicals_.push_back(state);
            index_cyclical_lists(object);
        } else if (class_name == kClassDistanceTrigger) {
            // W5.2: a sampled row plus the W5.3 class-token bookkeeping its
            // enable/disable/action/reset lists already index.
            const MissionDistanceTriggerFields &fields = *object.distance_trigger;
            distance_trigger_rows_[index] = distance_triggers_.size();
            distance_triggers_.push_back(
                MissionDistanceTriggerState{index, fields.starts_enabled.value_or(false), false});
            class_token_rows_[index] = class_tokens_.size();
            class_tokens_.push_back(MissionClassTokenState{index, 0, std::string(), false, false});
            index_class_lists(object);
        } else if (class_name == kClassActionIcon || class_name == kClassSimpleRigid ||
                   class_name == kClassDamageable || class_name == kClassDayCycle ||
                   class_name == kClassForcePulse || class_name == kClassRelationControl ||
                   class_name == kClassFactionRelationSetter || class_name == kClassGroupSpawner ||
                   class_name == kClassGrenadeManager || class_name == kClassCreationMsg ||
                   class_name == kClassMapIcon || class_name == kClassItemDropHandler ||
                   class_name == kClassParticle || class_name == kClassItemPickup ||
                   class_name == kClassTrain || class_name == kClassTrainWagon ||
                   class_name == kClassSplineAnimation) {
            class_token_rows_[index] = class_tokens_.size();
            class_tokens_.push_back(MissionClassTokenState{index, 0, std::string(), false, false});
            index_class_lists(object);
        }
        // Every other class carries no decoded VM fields in this seam: its
        // tokens stay unhandled (token.unmatched.unknown).
    }

    index_global_lists();

    // Deduplicate each match bucket by (system, object_index): a token listed
    // twice by one object is applied once (the handlers scan all of the
    // object's lists anyway). Buckets are tiny; the scan keeps the order of
    // first occurrence, so application order stays deterministic.
    for (auto &bucket : handled_) {
        std::vector<TokenMatch> unique;
        for (const TokenMatch &match : bucket.second) {
            bool seen = false;
            for (const TokenMatch &kept : unique) {
                if (kept.system == match.system && kept.object_index == match.object_index) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                unique.push_back(match);
            }
        }
        bucket.second = std::move(unique);
    }
}

// --- token indexing ------------------------------------------------------------

void MissionRuntime::index_object_lists(const MissionObject &object) {
    const MissionObjectiveFields &fields = *object.objective;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.add_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.complete_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.force_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.next_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::objective, index});
    }
}

void MissionRuntime::index_trigger_lists(const MissionObject &object) {
    for (const std::string &token : object.trigger->enable_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::trigger, object.root_index});
    }
    // W12.3: 0xcd4ec2fa is the disable list (jcause N2.4), consumed like the
    // enable list.
    for (const std::string &token : object.trigger->event_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::trigger, object.root_index});
    }
}

void MissionRuntime::index_timer_lists(const MissionObject &object) {
    for (const std::string &token : object.timer->listen_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::timer, object.root_index});
    }
    // start-by-name is the command field the runtime listens to (jcause N3.4):
    // it starts the timer like a listen token.
    for (const std::string &token : object.timer->start_by_name_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::timer, object.root_index});
    }
    // CGuiTimerWindow only: 0xdb362651 is its stop list, consumed like a
    // listen token with the cancel-and-latch semantics (jcause mission.cpp:5441).
    for (const std::string &token : object.timer->stop_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::timer, object.root_index});
    }
}

void MissionRuntime::index_relay_lists(const MissionObject &object) {
    // In and the two extra lists are all inputs the relay reacts to; out is
    // produced by the relay itself when it fires.
    for (const std::string &token : object.relay->in_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::relay, object.root_index});
    }
    for (const std::string &token : object.relay->extra_enable_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::relay, object.root_index});
    }
    for (const std::string &token : object.relay->extra_disable_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::relay, object.root_index});
    }
}

void MissionRuntime::index_counter_lists(const MissionObject &object) {
    const MissionCounterFields &fields = *object.counter;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.enable_events) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.add_events) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.remove_events) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.complete_events) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.reset_events) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::counter, index});
    }
}

void MissionRuntime::index_dialog_lists(const MissionObject &object) {
    const MissionDialogFields &fields = *object.dialog;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.start_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.finish_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::dialog, index});
    }
    // stop/abort/action are decoded (8.2) and now handled: stop/abort end an
    // active dialog; action is recognized with no runtime effect.
    for (const std::string &token : fields.stop_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.abort_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.action_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::dialog, index});
    }
}

void MissionRuntime::index_music_lists(const MissionObject &object) {
    const MissionMusicFields &fields = *object.music;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.start_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::music, index});
    }
    for (const std::string &token : fields.stop_switch_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::music, index});
    }
}

void MissionRuntime::index_spawn_lists(const MissionObject &object) {
    const MissionSpawnFields &fields = *object.spawn;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.spawn_trigger_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::spawn, index});
    }
    // Lifecycle lists are inputs from the world (the actor spawned/destroyed/
    // killed) as well as produced events; indexing them makes them handled.
    for (const std::string &token : fields.spawned_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::spawn, index});
    }
    for (const std::string &token : fields.destroy_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::spawn, index});
    }
    for (const std::string &token : fields.killed_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::spawn, index});
    }
}

void MissionRuntime::index_teleport_lists(const MissionObject &object) {
    if (!object.teleport.has_value()) {
        return;
    }
    for (const std::string &token : object.teleport->event_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::teleport, object.root_index});
    }
}

void MissionRuntime::index_movie_lists(const MissionObject &object) {
    if (!object.movie.has_value()) {
        return;
    }
    const MissionMovieFields &fields = *object.movie;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.play_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::movie, index});
    }
    for (const std::string &token : fields.stop_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::movie, index});
    }
    for (const std::string &token : fields.skip_event_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::movie, index});
    }
}

void MissionRuntime::index_sequencer_lists(const MissionObject &object) {
    if (!object.sequencer.has_value()) {
        return;
    }
    for (const std::string &token : object.sequencer->start_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(
            TokenMatch{System::sequencer, object.root_index});
    }
}

void MissionRuntime::index_cyclical_lists(const MissionObject &object) {
    if (!object.cyclical.has_value()) {
        return;
    }
    const MissionCyclicalFields &fields = *object.cyclical;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.next_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::cyclical, index});
    }
    for (const std::string &token : fields.stop_tokens) {
        handled_[jc_token_fold_ascii_ci(token)].push_back(TokenMatch{System::cyclical, index});
    }
}

void MissionRuntime::index_class_lists(const MissionObject &object) {
    const std::size_t index = object.root_index;
    auto add = [&](const std::vector<std::string> &tokens) {
        for (const std::string &token : tokens) {
            handled_[jc_token_fold_ascii_ci(token)].push_back(
                TokenMatch{System::class_token, index});
        }
    };
    if (object.action_icon.has_value()) {
        add(object.action_icon->show_tokens);
        add(object.action_icon->hide_tokens);
        if (object.action_icon->action_token.has_value()) {
            handled_[jc_token_fold_ascii_ci(*object.action_icon->action_token)].push_back(
                TokenMatch{System::class_token, index});
        }
        // The action command string can carry several tokens; each is a
        // recognized action token too (shipped A3M17 carries three).
        add(object.action_icon->action_tokens);
    }
    if (object.distance_trigger.has_value()) {
        add(object.distance_trigger->enable_tokens);
        add(object.distance_trigger->disable_tokens);
        add(object.distance_trigger->action_tokens);
        add(object.distance_trigger->reset_tokens); // 0xC840638C (W5.2)
    }
    if (object.actor_visibility.has_value()) {
        add(object.actor_visibility->hide_tokens);
        add(object.actor_visibility->visibility_tokens);
        add(object.actor_visibility->show_tokens);
    }
    if (object.day_cycle.has_value()) {
        add(object.day_cycle->tokens);
    }
    if (object.force_pulse.has_value()) {
        add(object.force_pulse->tokens);
    }
    if (object.relation_control.has_value()) {
        add(object.relation_control->start_tokens);
        add(object.relation_control->assure_tokens);
    }
    if (object.faction_relation_setter.has_value()) {
        add(object.faction_relation_setter->start_tokens);
        add(object.faction_relation_setter->assure_tokens);
    }
    if (object.group_spawner.has_value()) {
        add(object.group_spawner->tokens);
    }
    if (object.grenade_manager.has_value()) {
        add(object.grenade_manager->tokens);
    }
    if (object.creation_msg.has_value()) {
        add(object.creation_msg->tokens);
    }
    if (object.map_icon.has_value()) {
        add(object.map_icon->tokens);
    }
    if (object.item_drop.has_value()) {
        add(object.item_drop->tokens);
    }
    if (object.particle.has_value()) {
        add(object.particle->tokens);
    }
    if (object.item_pickup.has_value()) {
        // Producer list: the world layer fires it at pickup. Indexing it as a
        // class token is the documented inert disposition (recognized and
        // recorded, never invented into an effect).
        add(object.item_pickup->send_on_pickup);
    }
    if (object.train.has_value()) {
        const MissionTrainFields &fields = *object.train;
        add(fields.speed0_tokens);
        add(fields.speed1_tokens);
        add(fields.speed2_tokens);
        add(fields.forward_tokens);
        add(fields.backward_tokens);
        add(fields.stop_tokens);
        add(fields.reset_tokens);
        // stopped_tokens are fired by the motion, not consumed.
    }
    if (object.spline_animation.has_value()) {
        const MissionSplineAnimationFields &fields = *object.spline_animation;
        add(fields.speed0_tokens);
        add(fields.speed2_tokens);
        add(fields.abort_tokens);
        if (fields.speed1_token.has_value()) {
            add(std::vector<std::string>{*fields.speed1_token});
        }
        if (fields.start_token.has_value()) {
            add(std::vector<std::string>{*fields.start_token});
        }
        // end_tokens are fired on completion, not consumed.
    }
}

void MissionRuntime::index_global_lists() {
    // W14.B1: the native global STATE table (kGlobalTokenRules) is not part
    // of the folded decoded-list index. It is matched exact-case by
    // apply_global() for every token, so its spellings stay distinct rows
    // (memorysave, delayedmemorysave and MemorySave never alias).
    // W12.2 engine events are decoded authored tokens like any other list:
    // they take a folded key and are routed by class, no mission state effect.
    for (const MissionGlobalEventRule &rule : kGlobalEventRules) {
        handled_[jc_token_fold_ascii_ci(rule.token)].push_back(TokenMatch{System::global, 0});
    }
}

// --- public entry points ---------------------------------------------------------

std::vector<WorldCommand> MissionRuntime::start_level() {
    command_sink_.clear();
    for (MissionSpawnState &spawn : spawns_) {
        if (!spawn.deferred && !spawn.spawned) {
            spawn.spawned = true;
            emit_spawns(spawn);
        }
    }
    // Spawned event lists queue tokens; drain them so their chains resolve at
    // level start (nothing else queues here).
    drain_pending();
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::advance(std::uint64_t ticks) {
    command_sink_.clear();
    tick_ += ticks; // integer clock; u64 wrap-around is not a semantic event
    // Fire-and-drain until no new timer becomes due: a chain whose drained
    // tokens start another timer (delay 0 => deadline already reached) fires
    // within the same call. Each iteration with a firing consumes at least
    // one one-shot timer, so the loop is bounded by timers_.size() + 1.
    for (;;) {
        std::size_t fired = 0;
        for (std::size_t index = 0; index < timers_.size(); ++index) {
            const MissionTimerState &state = timers_[index];
            if (state.started && !state.fired && tick_ >= state.deadline_tick) {
                fire_timer(index);
                ++fired;
            }
        }
        drain_pending();
        if (fired == 0) {
            break;
        }
    }
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::process(const MissionToken &token) {
    command_sink_.clear();
    apply_token(token);
    drain_pending();
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::sample_triggers(MissionVec3 position) {
    command_sink_.clear();
    for (MissionTriggerState &state : triggers_) {
        const MissionObject &object = definition_.objects[state.object_index];
        if (!state.enabled) {
            continue; // disabled triggers never fire
        }
        const MissionTriggerFields &fields = *object.trigger;
        bool inside = false;
        if (fields.volume.has_value()) {
            inside = trigger_volume_contains(*fields.volume, position);
        } else if (object.transform.has_value()) {
            // Hand-built definition without the decoded volume: same OBB rule
            // on the common transform (native fallback, never a different shape).
            inside = trigger_volume_contains(*object.transform, position);
        }
        if (inside && !state.inside) {
            // Entering an enabled trigger fires it once per entry transition.
            state.inside = true;
            fire_trigger(state.object_index);
        } else if (!inside && state.inside) {
            state.inside = false;
        }
    }
    for (MissionDistanceTriggerState &state : distance_triggers_) {
        const MissionObject &object = definition_.objects[state.object_index];
        const MissionDistanceTriggerFields &fields = *object.distance_trigger;
        if (!state.enabled || !fields.range.has_value()) {
            continue; // disabled, or no decoded range: never fires
        }
        std::optional<MissionVec3> target;
        if (fields.linked_object.has_value()) {
            target = resolve_mission_object_position(definition_, *fields.linked_object);
        }
        if (!target.has_value() && object.transform.has_value()) {
            target = object.transform->position;
        }
        if (!target.has_value()) {
            continue; // nothing to measure against
        }
        const float dx = position.x - target->x;
        const float dy = position.y - target->y;
        const float dz = position.z - target->z;
        const float range = *fields.range;
        const bool outside = dx * dx + dy * dy + dz * dz > range * range;
        if (outside == state.outside) {
            continue; // no edge
        }
        state.outside = outside;
        // Native interpretation: leaving the range fires the action list,
        // returning fires the reset list and re-arms (boundary is inside).
        const std::vector<std::string> &tokens =
            outside ? fields.action_tokens : fields.reset_tokens;
        const std::string origin = object.display.value_or(std::string());
        for (const std::string &token : tokens) {
            queue_token(token, origin);
        }
    }
    drain_pending();
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::finish_sequence(std::size_t row) {
    command_sink_.clear();
    if (row >= sequencers_.size()) {
        return std::move(command_sink_);
    }
    MissionSequencerState &state = sequencers_[row];
    if (!state.started || state.finished) {
        return std::move(command_sink_); // idempotent end report
    }
    state.started = false;
    state.finished = true;
    const MissionObject &object = definition_.objects[state.object_index];
    if (object.sequencer.has_value()) {
        const std::string origin = object.display.value_or(std::string());
        for (const std::string &event : object.sequencer->end_event_tokens) {
            queue_token(event, origin);
        }
    }
    drain_pending();
    return std::move(command_sink_);
}

MissionMovieFinish MissionRuntime::finish_movie(bool skipped) {
    // W11.1: the FMV player reports "the movie ended / was skipped"; the VM
    // owns the row and the authored end token. No clock, no invented token.
    MissionMovieFinish result;
    result.skipped = skipped;
    std::size_t playing_row = movies_.size();
    for (std::size_t index = 0; index < movies_.size(); ++index) {
        if (movies_[index].playing) {
            playing_row = index;
            break;
        }
    }
    if (playing_row == movies_.size()) {
        return result; // idempotent no-op: nothing playing
    }
    result.found = true;
    const MissionObject &object = definition_.objects[movies_[playing_row].object_index];
    if (!object.movie.has_value()) {
        return result;
    }
    const MissionMovieFields &fields = *object.movie;
    const std::vector<std::string> &primary =
        skipped ? fields.skip_event_tokens : fields.stop_tokens;
    const std::vector<std::string> &fallback =
        skipped ? fields.stop_tokens : fields.skip_event_tokens;
    if (!primary.empty()) {
        result.token.text = primary.front();
    } else if (!fallback.empty()) {
        result.token.text = fallback.front();
    }
    if (result.token.text.empty()) {
        return result;
    }
    result.token.origin = object.display.value_or(std::string());
    result.token.sequence = token_sequence_++;
    result.commands = process(result.token);
    return result;
}

// --- token application -------------------------------------------------------------

bool MissionRuntime::apply_token(const MissionToken &token) {
    // W14.B1: decoded list buckets are keyed by the ASCII-folded token, so a
    // case variant reaches the same decoded lists (the reference
    // contains_token rule). The native global state table is the deliberate
    // exception: apply_global() matches its rows exact-case and is called for
    // every token not already dispatched as a global event row.
    const auto matches = handled_.find(jc_token_fold_ascii_ci(token.text));
    bool global_event_applied = false;
    if (matches != handled_.end()) {
        // Fixed application order: bucket order is the constructor's first-seen
        // order (root order, list order), which is deterministic.
        for (const TokenMatch &match : matches->second) {
            switch (match.system) {
            case System::objective:
                apply_objective(token, match.object_index);
                break;
            case System::trigger:
                apply_trigger(token, match.object_index);
                break;
            case System::timer:
                apply_timer_listen(token, match.object_index);
                break;
            case System::relay:
                apply_relay_in(token, match.object_index);
                break;
            case System::counter:
                apply_counter(token, match.object_index);
                break;
            case System::dialog:
                apply_dialog(token, match.object_index);
                break;
            case System::music:
                apply_music(token, match.object_index);
                break;
            case System::spawn:
                apply_spawn_trigger(token, match.object_index);
                break;
            case System::teleport:
                apply_teleport(token, match.object_index);
                break;
            case System::movie:
                apply_movie(token, match.object_index);
                break;
            case System::sequencer:
                apply_sequencer(token, match.object_index);
                break;
            case System::cyclical:
                apply_cyclical(token, match.object_index);
                break;
            case System::class_token:
                apply_class_token(token, match.object_index);
                break;
            case System::global:
                global_event_applied = true;
                apply_global(token, match.object_index);
                break;
            }
        }
    }
    bool global_state_applied = false;
    if (!global_event_applied) {
        global_state_applied = apply_global(token, 0);
    }
    if (matches != handled_.end() || global_state_applied) {
        return true;
    }
    // W12.2: the object-scoped {GUID}::event addressing form has no per-token
    // index (the GUID set is open); it is recognized by shape and routed to
    // the addressed game object, which this seam does not model: handled, no
    // mission state effect.
    if (!jc_global_mission_event_system(token.text).empty()) {
        return true;
    }
    record_unhandled(token);
    return false;
}

bool MissionRuntime::apply_objective(const MissionToken &token, std::size_t object_index) {
    const MissionObjectiveFields &fields = *definition_.objects[object_index].objective;
    bool matched = false;

    if (list_contains(fields.add_tokens, token.text)) {
        matched = true;
        if (!objective_row(object_index).has_value()) {
            objectives_.push_back(
                MissionObjectiveState{object_index, fields.objective_key.value_or(std::string()),
                                      MissionObjectiveStatus::active, tick_, std::nullopt});
            current_objective_ = objectives_.size() - 1;
        }
        // Re-add of an existing objective: idempotent, no duplicate row.
    }

    if (list_contains(fields.complete_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            MissionObjectiveState &state = objectives_[*row];
            state.status = MissionObjectiveStatus::completed;
            state.completed_tick = tick_;
            last_completed_ = *row;
            current_objective_ = std::nullopt;
            for (std::size_t index = objectives_.size(); index > 0; --index) {
                if (objectives_[index - 1].status == MissionObjectiveStatus::active) {
                    current_objective_ = index - 1;
                    break;
                }
            }
        }
        // Absent or already-satisfied: handled-rejected / idempotent (8.3).
    }

    if (list_contains(fields.force_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            // Only an ACTIVE objective can be force-completed (8.3).
            MissionObjectiveState &state = objectives_[*row];
            state.status = MissionObjectiveStatus::force_completed;
            state.completed_tick = tick_;
            last_completed_ = *row;
            current_objective_ = std::nullopt;
            for (std::size_t index = objectives_.size(); index > 0; --index) {
                if (objectives_[index - 1].status == MissionObjectiveStatus::active) {
                    current_objective_ = index - 1;
                    break;
                }
            }
        }
        // Absent or non-active: handled-rejected; already-satisfied: idempotent.
    }

    if (list_contains(fields.next_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            // Native interpretation: `next` advances the current objective to
            // the first active objective added after this one; it does not
            // complete it.
            std::optional<std::size_t> next;
            for (std::size_t index = *row + 1; index < objectives_.size(); ++index) {
                if (objectives_[index].status == MissionObjectiveStatus::active) {
                    next = index;
                    break;
                }
            }
            current_objective_ = next;
        }
        // Absent or non-active: handled-rejected.
    }

    return matched;
}

bool MissionRuntime::apply_trigger(const MissionToken &token, std::size_t object_index) {
    const MissionTriggerFields &fields = *definition_.objects[object_index].trigger;
    MissionTriggerState &state = triggers_[trigger_rows_.at(object_index)];
    bool matched = false;
    if (list_contains(fields.enable_tokens, token.text)) {
        matched = true;
        state.enabled = true; // enabling an enabled trigger is idempotent
    }
    // W12.3: the common event list 0xcd4ec2fa is the trigger's disable list
    // (jcause N2.4). Enable is applied first, so a token in both lists ends
    // disabled - the reference gate order.
    if (list_contains(fields.event_tokens, token.text)) {
        matched = true;
        state.enabled = false;
    }
    return matched;
}

bool MissionRuntime::apply_timer_listen(const MissionToken &token, std::size_t object_index) {
    const MissionTimerFields &fields = *definition_.objects[object_index].timer;
    MissionTimerState &state = timers_[timer_rows_.at(object_index)];
    // CGuiTimerWindow stop list: cancel a pending start and latch stopped
    // (jcause mission.cpp:5441-5461). Checked before the start lists.
    if (list_contains(fields.stop_tokens, token.text)) {
        state.stopped = true;
        state.started = false;
        return true;
    }
    if (!list_contains(fields.listen_tokens, token.text) &&
        !list_contains(fields.start_by_name_tokens, token.text)) {
        return false;
    }
    if (state.stopped) {
        return true; // latched stopped: handled, never re-armed
    }
    if (!state.started && !state.fired) {
        state.started = true;
        state.deadline_tick =
            tick_ +
            (fields.delay_seconds.has_value() ? seconds_to_ticks(*fields.delay_seconds) : 0);
    }
    // Started-but-undue or already fired: one-shot, idempotent (8.2/8.3:
    // repeat is decoded but treated one-shot).
    return true;
}

bool MissionRuntime::apply_relay_in(const MissionToken &token, std::size_t object_index) {
    const MissionRelayFields &fields = *definition_.objects[object_index].relay;
    MissionRelayState &state = relays_[relay_rows_.at(object_index)];
    bool matched = false;

    // Per-event order is the reference CRelay order (jcause N2.6): enable,
    // then in/out, then disable. A3M19's `Explode(relay)` authors its in token
    // in its own disable list, so applying disable first would kill the relay
    // on its only event. Enable/disable are recognized inputs whether or not
    // they change the state (idempotent).
    if (list_contains(fields.extra_enable_tokens, token.text)) {
        matched = true;
        state.enabled = true; // inert after a fire: out_fired stays set
    }
    if (list_contains(fields.in_tokens, token.text)) {
        matched = true;
        if (state.enabled && !state.out_fired) {
            state.out_fired = true;
            const std::string origin =
                definition_.objects[object_index].display.value_or(std::string());
            for (const std::string &event : fields.out_tokens) {
                queue_token(event, origin);
            }
        }
        // Disabled or already fired: handled, never applied (8.3).
    }
    if (list_contains(fields.extra_disable_tokens, token.text)) {
        matched = true;
        state.enabled = false;
    }
    return matched;
}

bool MissionRuntime::apply_counter(const MissionToken &token, std::size_t object_index) {
    const MissionCounterFields &fields = *definition_.objects[object_index].counter;
    MissionCounterState &state = counters_[counter_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.enable_events, token.text)) {
        matched = true;
        state.enabled = true; // arming; idempotent
    }
    if (list_contains(fields.add_events, token.text)) {
        matched = true;
        if (state.enabled) {
            ++state.count;
            if (fields.target.has_value() && state.count >= *fields.target && !state.completed) {
                state.completed = true;
            }
        }
        // A disarmed counter ignores counting: documented, handled, not
        // unhandled (native: counters start disarmed until an enable event).
    }
    if (list_contains(fields.remove_events, token.text)) {
        matched = true;
        if (state.enabled && state.count > 0) {
            --state.count; // remove floors at zero
        }
    }
    if (list_contains(fields.complete_events, token.text)) {
        matched = true;
        if (state.enabled) {
            state.completed = true; // direct completion while armed
        }
        // Disarmed: handled-rejected.
    }
    if (list_contains(fields.reset_events, token.text)) {
        matched = true;
        state.count = 0;         // reset applies armed or not
        state.completed = false; // and re-arms completion
    }
    return matched;
}

bool MissionRuntime::apply_dialog(const MissionToken &token, std::size_t object_index) {
    const MissionDialogFields &fields = *definition_.objects[object_index].dialog;
    MissionDialogState &state = dialogs_[dialog_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.start_tokens, token.text)) {
        matched = true;
        if (state.status == MissionDialogStatus::idle) {
            state.status = MissionDialogStatus::active;
            state.started_tick = tick_;
            if (fields.sound.has_value()) {
                emit(WorldCommandKind::play_audio, *fields.sound, object_index);
            }
            // A dialog without a sound asset still transitions state; there
            // is no audio to play (documented, not silent).
        }
        // active/finished: idempotent, no re-emit.
    }
    if (list_contains(fields.finish_tokens, token.text)) {
        matched = true;
        if (state.status == MissionDialogStatus::active) {
            state.status = MissionDialogStatus::finished;
            state.finished_tick = tick_;
        }
        // idle/finished: handled-rejected / idempotent.
    }
    // W5.3 native interpretation: stop and abort end an active dialog exactly
    // like finish (idle/finished is handled-rejected). Action is recognized
    // with no runtime effect: 8.2 decodes it but no verified trigger path
    // exists, and the action cue itself is presentation owned elsewhere.
    if (list_contains(fields.stop_tokens, token.text) ||
        list_contains(fields.abort_tokens, token.text)) {
        matched = true;
        if (state.status == MissionDialogStatus::active) {
            state.status = MissionDialogStatus::finished;
            state.finished_tick = tick_;
        }
    }
    if (list_contains(fields.action_tokens, token.text)) {
        matched = true;
    }
    return matched;
}

bool MissionRuntime::apply_music(const MissionToken &token, std::size_t object_index) {
    const MissionMusicFields &fields = *definition_.objects[object_index].music;
    bool matched = false;

    if (list_contains(fields.start_tokens, token.text)) {
        matched = true;
        if (fields.asset.has_value()) {
            if (!music_.has_value() || music_->second != *fields.asset) {
                emit(WorldCommandKind::start_music, *fields.asset, object_index);
                music_ = std::pair<std::size_t, std::string>{object_index, *fields.asset};
            }
            // Already current: idempotent, no re-emit.
        }
        // A music object without an asset: documented no-op (nothing to play).
    }
    if (list_contains(fields.stop_switch_tokens, token.text)) {
        matched = true;
        if (music_.has_value() && jc_token_equals_ascii_ci(music_->second, token.text)) {
            // Stop clears only when the token names the active asset (8.2).
            emit(WorldCommandKind::stop_music, music_->second, music_->first);
            music_.reset();
        }
        // Not the active asset: recognized, no effect.
    }
    return matched;
}

bool MissionRuntime::apply_spawn_trigger(const MissionToken &token, std::size_t object_index) {
    const MissionSpawnFields &fields = *definition_.objects[object_index].spawn;
    MissionSpawnState &state = spawns_[spawn_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.spawn_trigger_tokens, token.text)) {
        matched = true;
        if (!state.spawned) {
            state.spawned = true;
            emit_spawns(state);
        }
        // Re-trigger of a spawned point: idempotent, no duplicate actor (8.3).
    }
    if (list_contains(fields.spawned_tokens, token.text)) {
        // The actor-spawned event: already produced by emit_spawns(), so a
        // returned copy is recognized without re-queueing (idempotent).
        matched = true;
    }
    // Destroy/killed are actor lifecycle inputs (native reading, W5.3): the
    // row records the first event and the actor is disabled in the registry.
    auto lifecycle = [&](const std::vector<std::string> &tokens, bool &flag) {
        if (!list_contains(tokens, token.text)) {
            return;
        }
        matched = true;
        if (!flag) {
            flag = true;
            const std::string actor = fields.template_reference.value_or(
                definition_.objects[object_index].display.value_or(std::string()));
            emit(WorldCommandKind::enable_actor, actor, object_index, false);
        }
    };
    lifecycle(fields.destroy_tokens, state.destroyed);
    lifecycle(fields.killed_tokens, state.killed);
    return matched;
}

// --- effects ------------------------------------------------------------------------

bool MissionRuntime::apply_teleport(const MissionToken &token, std::size_t object_index) {
    const MissionTeleportFields &fields = *definition_.objects[object_index].teleport;
    if (!list_contains(fields.event_tokens, token.text)) {
        return false;
    }
    MissionTeleportState &state = teleports_[teleport_rows_.at(object_index)];
    // One-shot per object (jcause N10.5); only an enabled teleport with a
    // decoded transform can move anyone. Disabled/transform-less teleports are
    // handled (recognized) and never emit.
    if (!state.fired && fields.enabled && fields.has_transform) {
        state.fired = true;
        const MissionVec3 position = fields.position;
        emit(WorldCommandKind::teleport, token.text, object_index, true, &position);
    }
    return true;
}

bool MissionRuntime::apply_movie(const MissionToken &token, std::size_t object_index) {
    const MissionMovieFields &fields = *definition_.objects[object_index].movie;
    MissionMovieState &state = movies_[movie_rows_.at(object_index)];
    const std::string origin = definition_.objects[object_index].display.value_or(std::string());
    bool matched = false;

    if (list_contains(fields.play_tokens, token.text)) {
        matched = true;
        if (fields.starts_enabled && !state.playing) {
            state.playing = true;
            ++state.play_count;
            emit(WorldCommandKind::queue_movie, token.text, object_index, true);
            for (const std::string &event : fields.start_event_tokens) {
                queue_token(event, origin);
            }
        }
        // Already playing: idempotent, no re-queue.
    }
    // Stop and skip both end a playing movie; a token in both lists is one
    // match (single if), so the end events queue once.
    if (list_contains(fields.stop_tokens, token.text) ||
        list_contains(fields.skip_event_tokens, token.text)) {
        matched = true;
        if (state.playing) {
            state.playing = false;
            emit(WorldCommandKind::queue_movie, token.text, object_index, false);
            for (const std::string &event : fields.end_event_tokens) {
                queue_token(event, origin);
            }
        }
        // Not playing: handled-rejected / idempotent.
    }
    return matched;
}

bool MissionRuntime::apply_sequencer(const MissionToken &token, std::size_t object_index) {
    const MissionSequencerFields &fields = *definition_.objects[object_index].sequencer;
    if (!list_contains(fields.start_tokens, token.text)) {
        return false;
    }
    MissionSequencerState &state = sequencers_[sequencer_rows_.at(object_index)];
    if (state.started) {
        return true; // already started: idempotent, no duplicate start events
    }
    // W5.5: the start command begins the sequence and fires its decoded start
    // event list (0xC0974A84) once; the session's `.seq` player consumes the
    // timeline from here. A finished row can be re-started by a new start
    // token (the latch records the last end, it does not block replay).
    state.started = true;
    const std::string origin = definition_.objects[object_index].display.value_or(std::string());
    for (const std::string &event : fields.start_event_tokens) {
        queue_token(event, origin);
    }
    return true;
}

bool MissionRuntime::apply_cyclical(const MissionToken &token, std::size_t object_index) {
    const MissionCyclicalFields &fields = *definition_.objects[object_index].cyclical;
    MissionCyclicalState &state = cyclicals_[cyclical_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.next_tokens, token.text)) {
        matched = true;
        if (state.enabled && !fields.entries.empty()) {
            const std::string origin =
                definition_.objects[object_index].display.value_or(std::string());
            for (const std::string &event : fields.entries[state.cursor]) {
                queue_token(event, origin);
            }
            ++state.fired;
            if (state.cursor + 1 < fields.entries.size()) {
                ++state.cursor;
            } else if (fields.loop_flag != 0) {
                state.cursor = 0; // native: loop only when the authored flag is set
            } else {
                state.enabled = false; // native: stop at the end
            }
        }
        // Disabled cycle: handled, no effect.
    }
    if (list_contains(fields.stop_tokens, token.text)) {
        matched = true;
        state.enabled = false;
    }
    return matched;
}

bool MissionRuntime::apply_class_token(const MissionToken &token, std::size_t object_index) {
    // apply_token only dispatches a token indexed for this object's class
    // lists, so the token is always a match; the row records it in full.
    const MissionObject &object = definition_.objects[object_index];
    MissionClassTokenState &state = class_tokens_[class_token_rows_.at(object_index)];
    ++state.accepted;
    state.last_text = token.text;

    if (object.action_icon.has_value()) {
        const MissionActionIconFields &fields = *object.action_icon;
        const std::string icon = fields.action_token.value_or(token.text);
        if (list_contains(fields.show_tokens, token.text)) {
            emit(WorldCommandKind::show_hud, icon, object_index, true);
        } else if (list_contains(fields.hide_tokens, token.text)) {
            emit(WorldCommandKind::show_hud, icon, object_index, false);
        }
        // Action token: recorded, no command.
    }
    if (object.distance_trigger.has_value()) {
        // W5.2: the decoded enable/disable lists gate distance sampling; the
        // action/reset lists are fired by range in sample_triggers.
        const MissionDistanceTriggerFields &fields = *object.distance_trigger;
        MissionDistanceTriggerState &state =
            distance_triggers_[distance_trigger_rows_.at(object_index)];
        if (list_contains(fields.enable_tokens, token.text)) {
            state.enabled = true;
        } else if (list_contains(fields.disable_tokens, token.text)) {
            state.enabled = false;
        }
    }
    if (object.actor_visibility.has_value()) {
        // Native interpretation (documented): hide wins over visibility when
        // one token sits in both decoded lists. The reference only transitions
        // when the visibility state changes, so a repeated token is handled
        // but emits no duplicate command.
        const MissionActorVisibilityFields &fields = *object.actor_visibility;
        std::optional<bool> next;
        if (list_contains(fields.hide_tokens, token.text)) {
            next = false;
        } else if (list_contains(fields.visibility_tokens, token.text)) {
            next = true;
        } else if (list_contains(fields.show_tokens, token.text)) {
            // CSimpleRigidObject show list (jcause start_simple_rigid_token).
            next = true;
        }
        if (next.has_value() && (!state.actor_visible_known || state.actor_visible != *next)) {
            state.actor_visible = *next;
            state.actor_visible_known = true;
            emit(WorldCommandKind::enable_actor, object.display.value_or(token.text), object_index,
                 *next);
        }
    }
    // Every other class list (day cycle, force pulse, relation control,
    // group spawner, grenade manager, creation msg, map icon, item drop,
    // particle) is a documented inert disposition: the token is recognized
    // and recorded, never invented into an effect.
    return true;
}

bool MissionRuntime::apply_global(const MissionToken &token, std::size_t /*object_index*/) {
    for (const GlobalTokenRule &rule : kGlobalTokenRules) {
        if (rule.token != token.text) {
            continue;
        }
        switch (rule.kind) {
        case WorldCommandKind::show_hud:
            if (globals_.hud_visible != rule.enabled) {
                globals_.hud_visible = rule.enabled;
                emit(WorldCommandKind::show_hud, token.text, kJcNoSourceObject, rule.enabled);
            }
            break;
        case WorldCommandKind::set_invulnerability:
            if (globals_.rico_invulnerable != rule.enabled) {
                globals_.rico_invulnerable = rule.enabled;
                emit(WorldCommandKind::set_invulnerability, token.text, kJcNoSourceObject,
                     rule.enabled);
            }
            break;
        case WorldCommandKind::set_blindness:
            if (globals_.ai_blind != rule.enabled) {
                globals_.ai_blind = rule.enabled;
                emit(WorldCommandKind::set_blindness, token.text, kJcNoSourceObject, rule.enabled);
            }
            break;
        case WorldCommandKind::capture_checkpoint:
            // Every request is an action, not a flag: emit even when repeated
            // (the checkpoint service assigns a fresh id per request).
            emit(WorldCommandKind::capture_checkpoint, token.text, kJcNoSourceObject, true);
            break;
        default:
            break;
        }
        return true;
    }
    // W12.2: an engine event (row or {GUID}::event form) is recognized and
    // routed by class; the addressed system is outside this seam, so no
    // mission state changes and no command is emitted. W14.B1: the event
    // table and the {GUID}::event shape match ASCII case-insensitively.
    return !jc_global_mission_event_system(token.text).empty();
}

void MissionRuntime::fire_timer(std::size_t timer_index) {
    MissionTimerState &state = timers_[timer_index];
    state.fired = true; // one-shot even when repeat is authored
    const std::string origin =
        definition_.objects[state.object_index].display.value_or(std::string());
    for (const std::string &event : definition_.objects[state.object_index].timer->fire_tokens) {
        queue_token(event, origin);
    }
}

void MissionRuntime::fire_trigger(std::size_t trigger_index) {
    const MissionTriggerFields &fields = *definition_.objects[trigger_index].trigger;
    const std::string origin = definition_.objects[trigger_index].display.value_or(std::string());
    // Entering the volume fires the action list only. The 0xcd4ec2fa event
    // list is the trigger's disable list (jcause N2.4: firing it on entry
    // would re-fire a completion token), consumed by apply_trigger instead.
    for (const std::string &event : fields.action_tokens) {
        queue_token(event, origin);
    }
}

void MissionRuntime::emit_spawns(const MissionSpawnState &spawn) {
    const MissionObject &object = definition_.objects[spawn.object_index];
    const MissionSpawnFields &fields = *object.spawn;
    const std::string template_reference = fields.template_reference.value_or(std::string());
    const MissionVec3 *position =
        object.transform.has_value() ? &object.transform->position : nullptr;
    emit(spawn.kind, template_reference, spawn.object_index, true, position);
    spawned_.push_back(
        MissionSpawnedActor{spawn.kind, template_reference, spawn.object_index, tick_});
    // The spawned event list is produced once, when the actor spawns
    // (docs 2.8: spawned_tokens are commands fired on spawn).
    MissionSpawnState &state = spawns_[spawn_rows_.at(spawn.object_index)];
    if (!state.spawned_events_fired) {
        state.spawned_events_fired = true;
        const std::string origin = object.display.value_or(std::string());
        for (const std::string &event : fields.spawned_tokens) {
            queue_token(event, origin);
        }
    }
}

void MissionRuntime::record_unhandled(const MissionToken &token) {
    // W5.3: every decoded category is handled, so an unmatched token is the
    // unknown retention path. The `system` field stays on the record for
    // forward attribution by later steps.
    const std::string system = "unknown";
    unhandled_.tokens.push_back(MissionUnhandledToken{token, system});
    ++unhandled_.counts_by_system[system];
}

void MissionRuntime::drain_pending() {
    std::size_t drained = 0;
    while (!pending_.empty() && drained < kMaxPendingTokensPerDrain) {
        MissionToken token = std::move(pending_.front());
        pending_.pop_front();
        apply_token(token);
        ++drained;
    }
    // Overflow stays pending for the next call; the cap only bounds runaway
    // chains (decoded one-shot rules make chains terminate on their own).
}

void MissionRuntime::queue_token(std::string_view text, const std::string &origin) {
    MissionToken token;
    token.text = text;
    token.origin = origin;
    token.sequence = token_sequence_++;
    token.tick = tick_;
    pending_.push_back(std::move(token));
}

void MissionRuntime::emit(WorldCommandKind kind, std::string_view subject, std::uint64_t source,
                          bool enabled, const MissionVec3 *position) {
    WorldCommand command;
    command.kind = kind;
    command.tick = tick_;
    command.sequence = command_sequence_++;
    command.subject = subject;
    command.source_object = source;
    command.enabled = enabled;
    if (position != nullptr) {
        command.has_position = true;
        command.position_x = position->x;
        command.position_y = position->y;
        command.position_z = position->z;
    }
    command_sink_.push_back(std::move(command));
}

std::optional<std::size_t> MissionRuntime::objective_row(std::size_t object_index) const {
    for (std::size_t index = 0; index < objectives_.size(); ++index) {
        if (objectives_[index].object_index == object_index) {
            return index;
        }
    }
    return std::nullopt;
}

// --- checkpoint snapshot (W5.5) ------------------------------------------------------

MissionRuntimeSnapshot MissionRuntime::capture_state() const {
    MissionRuntimeSnapshot snapshot;
    snapshot.tick = tick_;
    snapshot.token_sequence = token_sequence_;
    snapshot.command_sequence = command_sequence_;
    snapshot.objectives = objectives_;
    snapshot.triggers = triggers_;
    snapshot.distance_triggers = distance_triggers_;
    snapshot.timers = timers_;
    snapshot.relays = relays_;
    snapshot.counters = counters_;
    snapshot.dialogs = dialogs_;
    snapshot.spawns = spawns_;
    snapshot.spawned = spawned_;
    snapshot.teleports = teleports_;
    snapshot.movies = movies_;
    snapshot.sequencers = sequencers_;
    snapshot.cyclicals = cyclicals_;
    snapshot.class_tokens = class_tokens_;
    snapshot.current_objective = current_objective_;
    snapshot.last_completed = last_completed_;
    snapshot.music = music_;
    snapshot.globals = globals_;
    snapshot.pending = pending_;
    snapshot.unhandled = unhandled_;
    return snapshot;
}

bool MissionRuntime::restore_state(const MissionRuntimeSnapshot &snapshot) {
    // Validate FIRST: fixed row counts are definition-derived, objective rows
    // must name decoded CObjective objects uniquely, and the current/last
    // cursors must address captured objectives. A mismatch changes nothing.
    if (snapshot.triggers.size() != triggers_.size() ||
        snapshot.distance_triggers.size() != distance_triggers_.size() ||
        snapshot.timers.size() != timers_.size() || snapshot.relays.size() != relays_.size() ||
        snapshot.counters.size() != counters_.size() ||
        snapshot.dialogs.size() != dialogs_.size() || snapshot.spawns.size() != spawns_.size() ||
        snapshot.teleports.size() != teleports_.size() ||
        snapshot.movies.size() != movies_.size() ||
        snapshot.sequencers.size() != sequencers_.size() ||
        snapshot.cyclicals.size() != cyclicals_.size() ||
        snapshot.class_tokens.size() != class_tokens_.size()) {
        return false;
    }
    for (std::size_t index = 0; index < snapshot.objectives.size(); ++index) {
        const MissionObjectiveState &row = snapshot.objectives[index];
        if (row.object_index >= definition_.objects.size() ||
            !definition_.objects[row.object_index].objective.has_value()) {
            return false;
        }
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            if (snapshot.objectives[earlier].object_index == row.object_index) {
                return false; // duplicate objective row
            }
        }
    }
    if (snapshot.current_objective.has_value() &&
        *snapshot.current_objective >= snapshot.objectives.size()) {
        return false;
    }
    if (snapshot.last_completed.has_value() &&
        *snapshot.last_completed >= snapshot.objectives.size()) {
        return false;
    }
    if (snapshot.music.has_value() && snapshot.music->first >= definition_.objects.size()) {
        return false;
    }

    // Row identity (object_index) is definition-derived and not part of the
    // serialized blob: keep the live rows' indices for the fixed per-class
    // vectors (the blob restores their mutable state only). Objective rows
    // carry their object index in the blob and were validated above.
    MissionRuntimeSnapshot restored = snapshot;
    for (std::size_t index = 0; index < triggers_.size(); ++index) {
        restored.triggers[index].object_index = triggers_[index].object_index;
    }
    for (std::size_t index = 0; index < distance_triggers_.size(); ++index) {
        restored.distance_triggers[index].object_index = distance_triggers_[index].object_index;
    }
    for (std::size_t index = 0; index < timers_.size(); ++index) {
        restored.timers[index].object_index = timers_[index].object_index;
    }
    for (std::size_t index = 0; index < relays_.size(); ++index) {
        restored.relays[index].object_index = relays_[index].object_index;
    }
    for (std::size_t index = 0; index < counters_.size(); ++index) {
        restored.counters[index].object_index = counters_[index].object_index;
    }
    for (std::size_t index = 0; index < dialogs_.size(); ++index) {
        restored.dialogs[index].object_index = dialogs_[index].object_index;
    }
    for (std::size_t index = 0; index < spawns_.size(); ++index) {
        restored.spawns[index].object_index = spawns_[index].object_index;
    }
    for (std::size_t index = 0; index < teleports_.size(); ++index) {
        restored.teleports[index].object_index = teleports_[index].object_index;
    }
    for (std::size_t index = 0; index < movies_.size(); ++index) {
        restored.movies[index].object_index = movies_[index].object_index;
    }
    for (std::size_t index = 0; index < sequencers_.size(); ++index) {
        restored.sequencers[index].object_index = sequencers_[index].object_index;
    }
    for (std::size_t index = 0; index < cyclicals_.size(); ++index) {
        restored.cyclicals[index].object_index = cyclicals_[index].object_index;
    }
    for (std::size_t index = 0; index < class_tokens_.size(); ++index) {
        restored.class_tokens[index].object_index = class_tokens_[index].object_index;
    }

    tick_ = restored.tick;
    token_sequence_ = restored.token_sequence;
    command_sequence_ = restored.command_sequence;
    objectives_ = restored.objectives;
    triggers_ = restored.triggers;
    distance_triggers_ = restored.distance_triggers;
    timers_ = restored.timers;
    relays_ = restored.relays;
    counters_ = restored.counters;
    dialogs_ = restored.dialogs;
    spawns_ = restored.spawns;
    spawned_ = restored.spawned;
    teleports_ = restored.teleports;
    movies_ = restored.movies;
    sequencers_ = restored.sequencers;
    cyclicals_ = restored.cyclicals;
    class_tokens_ = restored.class_tokens;
    current_objective_ = restored.current_objective;
    last_completed_ = restored.last_completed;
    music_ = restored.music;
    globals_ = restored.globals;
    pending_ = restored.pending;
    unhandled_ = restored.unhandled;
    return true;
}

// --- determinism (plan 9.3) -----------------------------------------------------------

void MissionRuntime::hash_section_into(std::size_t section, std::uint64_t &hash) const {
    switch (section) {
    case 0: { // clock
        mix_u64(hash, tick_);
        mix_u64(hash, token_sequence_);
        mix_u64(hash, command_sequence_);
        break;
    }
    case 1: { // objectives
        mix_u64(hash, objectives_.size());
        mix_optional_u64(hash, current_objective_);
        mix_optional_u64(hash, last_completed_);
        for (const MissionObjectiveState &state : objectives_) {
            mix_u64(hash, state.object_index);
            mix_u32(hash, static_cast<std::uint32_t>(state.status));
            mix_text(hash, state.key);
            mix_u64(hash, state.added_tick);
            mix_optional_u64(hash, state.completed_tick);
        }
        break;
    }
    case 2: { // triggers
        mix_u64(hash, triggers_.size());
        for (const MissionTriggerState &state : triggers_) {
            mix_bool(hash, state.enabled);
            mix_bool(hash, state.inside);
        }
        break;
    }
    case 3: { // timers
        mix_u64(hash, timers_.size());
        for (const MissionTimerState &state : timers_) {
            mix_bool(hash, state.started);
            mix_bool(hash, state.fired);
            mix_bool(hash, state.stopped);
            mix_u64(hash, state.deadline_tick);
        }
        break;
    }
    case 4: { // relays
        mix_u64(hash, relays_.size());
        for (const MissionRelayState &state : relays_) {
            // Relay enable state is simulation state (W14.8): both fields
            // are hashed in declaration order.
            mix_bool(hash, state.enabled);
            mix_bool(hash, state.out_fired);
        }
        break;
    }
    case 5: { // counters
        mix_u64(hash, counters_.size());
        for (const MissionCounterState &state : counters_) {
            mix_bool(hash, state.enabled);
            mix_u64(hash, static_cast<std::uint64_t>(state.count));
            mix_bool(hash, state.completed);
        }
        break;
    }
    case 6: { // dialogs
        mix_u64(hash, dialogs_.size());
        for (const MissionDialogState &state : dialogs_) {
            mix_u32(hash, static_cast<std::uint32_t>(state.status));
            mix_optional_u64(hash, state.started_tick);
            mix_optional_u64(hash, state.finished_tick);
        }
        break;
    }
    case 7: { // music
        mix_bool(hash, music_.has_value());
        if (music_.has_value()) {
            mix_u64(hash, music_->first);
            mix_text(hash, music_->second);
        }
        break;
    }
    case 8: { // spawns
        mix_u64(hash, spawns_.size());
        for (const MissionSpawnState &state : spawns_) {
            mix_u32(hash, static_cast<std::uint32_t>(state.kind));
            mix_bool(hash, state.deferred);
            mix_bool(hash, state.spawned);
            // W5.3 lifecycle tail (appended fields).
            mix_bool(hash, state.spawned_events_fired);
            mix_bool(hash, state.destroyed);
            mix_bool(hash, state.killed);
        }
        break;
    }
    case 9: { // spawned-actor bookkeeping
        mix_u64(hash, spawned_.size());
        for (const MissionSpawnedActor &actor : spawned_) {
            mix_u32(hash, static_cast<std::uint32_t>(actor.kind));
            mix_text(hash, actor.template_reference);
            mix_u64(hash, actor.source_object);
            mix_u64(hash, actor.tick);
        }
        break;
    }
    case 10: { // pending queue
        mix_u64(hash, pending_.size());
        for (const MissionToken &token : pending_) {
            mix_text(hash, token.text);
            mix_text(hash, token.origin);
            mix_u64(hash, token.sequence);
            mix_u64(hash, token.tick);
        }
        break;
    }
    case 11: { // unhandled report (full text, per-system counts)
        mix_u64(hash, unhandled_.tokens.size());
        for (const MissionUnhandledToken &record : unhandled_.tokens) {
            mix_text(hash, record.system);
            mix_text(hash, record.token.text);
            mix_text(hash, record.token.origin);
            mix_u64(hash, record.token.sequence);
            mix_u64(hash, record.token.tick);
        }
        mix_u64(hash, unhandled_.counts_by_system.size());
        // std::map iteration is ordered by key: stable by construction.
        for (const auto &[system, count] : unhandled_.counts_by_system) {
            mix_text(hash, system);
            mix_u64(hash, count);
        }
        break;
    }
    case 12: { // teleports (W5.3 tail)
        mix_u64(hash, teleports_.size());
        for (const MissionTeleportState &state : teleports_) {
            mix_bool(hash, state.fired);
        }
        break;
    }
    case 13: { // movies
        mix_u64(hash, movies_.size());
        for (const MissionMovieState &state : movies_) {
            mix_bool(hash, state.playing);
            mix_u64(hash, state.play_count);
        }
        break;
    }
    case 14: { // sequencers
        mix_u64(hash, sequencers_.size());
        for (const MissionSequencerState &state : sequencers_) {
            mix_bool(hash, state.started);
        }
        break;
    }
    case 15: { // cyclicals
        mix_u64(hash, cyclicals_.size());
        for (const MissionCyclicalState &state : cyclicals_) {
            mix_bool(hash, state.enabled);
            mix_u64(hash, state.cursor);
            mix_u64(hash, state.fired);
        }
        break;
    }
    case 16: { // class token rows
        mix_u64(hash, class_tokens_.size());
        for (const MissionClassTokenState &state : class_tokens_) {
            mix_u64(hash, state.accepted);
            mix_text(hash, state.last_text);
            mix_bool(hash, state.actor_visible_known);
            mix_bool(hash, state.actor_visible);
        }
        break;
    }
    case 17: { // global transient flags
        mix_bool(hash, globals_.hud_visible);
        mix_bool(hash, globals_.rico_invulnerable);
        mix_bool(hash, globals_.ai_blind);
        break;
    }
    case 18: { // sequencer end latch (W5.5; mixed only when non-empty)
        std::size_t finished = 0;
        for (const MissionSequencerState &state : sequencers_) {
            if (state.finished) {
                ++finished;
            }
        }
        mix_u64(hash, finished);
        for (std::size_t index = 0; index < sequencers_.size(); ++index) {
            if (sequencers_[index].finished) {
                mix_u64(hash, index);
            }
        }
        break;
    }
    case 19: { // distance triggers (W5.2; mixed only when non-empty)
        mix_u64(hash, distance_triggers_.size());
        for (const MissionDistanceTriggerState &state : distance_triggers_) {
            mix_bool(hash, state.enabled);
            mix_bool(hash, state.outside);
        }
        break;
    }
    default:
        break; // unknown section: hashes as empty
    }
}

std::uint64_t MissionRuntime::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        // W5.5: the sequencer_end section is appended to the encoding ONLY when
        // it carries state, so a mission that never ended a sequence keeps its
        // pre-W5.5 hash bit for bit. W5.2's distance_triggers section uses the
        // same opt-in rule.
        if (section == 18) {
            bool any_finished = false;
            for (const MissionSequencerState &state : sequencers_) {
                if (state.finished) {
                    any_finished = true;
                    break;
                }
            }
            if (!any_finished) {
                continue;
            }
        }
        if (section == 19 && distance_triggers_.empty()) {
            continue;
        }
        mix_text(hash, kHashSections[section]);
        hash_section_into(section, hash);
    }
    return hash;
}

std::vector<std::pair<std::string, std::uint64_t>> MissionRuntime::subsystem_hashes() const {
    std::vector<std::pair<std::string, std::uint64_t>> result;
    result.reserve(kHashSectionCount);
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        std::uint64_t hash = kFnvOffsetBasis;
        mix_text(hash, kHashSections[section]);
        hash_section_into(section, hash);
        result.emplace_back(std::string(kHashSections[section]), hash);
    }
    return result;
}

} // namespace just_godot
