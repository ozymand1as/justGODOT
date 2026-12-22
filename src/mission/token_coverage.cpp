#include "mission/token_coverage.hpp"

#include <algorithm>
#include <array>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3; same encoding as the runtime
// and consumer hashes: strings length-prefixed, never truncated) -------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

std::uint64_t hash_rows(std::span<const MissionTokenCoverageRow> rows) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, rows.size());
    for (const MissionTokenCoverageRow &row : rows) {
        mix_text(hash, row.token_class);
        mix_byte(hash, static_cast<std::uint8_t>(row.disposition));
        mix_text(hash, row.system);
        mix_text(hash, row.detail);
    }
    return hash;
}

// --- base coverage table ------------------------------------------------------
//
// Immutable data: built once at static initialization, never mutated (no
// hidden mutable state). Row order is fixed and part of the canonical
// encoding: command rows in WorldCommandKind order, then handled token rows
// by VM system (objective, trigger, timer, relay, counter, dialog, music,
// spawn), then deferred-list rows, then class-level deferrals, then the
// catch-all. Decoded categories cite their decoded property ids; the
// dispositions are this seam's documented reasons (plan 1.3 provenance).

constexpr MissionTokenDisposition kHandled = MissionTokenDisposition::handled;
constexpr MissionTokenDisposition kUnhandled = MissionTokenDisposition::unhandled_named;

const MissionTokenCoverageRow kBaseRows[] = {
    // --- WorldCommandKind rows (mission_tokens.hpp, enum order) --------------
    MissionTokenCoverageRow{"command.spawn_agent", kHandled, "world_command",
                            "emitted by MissionRuntime from CAgentSpawnPoint cues (present in "
                            "start_level, deferred on trigger event); the consumer records a "
                            "JCSpawnEffect"},
    MissionTokenCoverageRow{"command.spawn_vehicle", kHandled, "world_command",
                            "emitted by MissionRuntime from CVehicleSpawnPoint cues (present in "
                            "start_level, deferred on trigger event); the consumer records a "
                            "JCSpawnEffect"},
    MissionTokenCoverageRow{"command.spawn_object", kHandled, "world_command",
                            "emitted by MissionRuntime from CObjectSpawnPoint cues (the same "
                            "spawn ids 0x8EB5AFF2/0x6D9A2C64 as agents/vehicles; present in "
                            "start_level, deferred on trigger event) with the decoded transform "
                            "position; the consumer records a JCSpawnEffect"},
    MissionTokenCoverageRow{"command.enable_actor", kHandled, "world_command",
                            "emitted by actor visibility tokens (CDamageableObject/"
                            "CSimpleRigidObject 0x96190716 show -> true, 0x0DE66400 hide -> "
                            "false) and by spawn destroy/killed lifecycle tokens "
                            "(0x3E760696/0x606AD651 -> false) (W5.3, native interpretation); "
                            "the consumer records a JCEnableActorEffect"},
    MissionTokenCoverageRow{"command.play_audio", kHandled, "world_command",
                            "emitted from CDialog start (sound asset 0xA2731689); the consumer "
                            "records a JCAudioEffect"},
    MissionTokenCoverageRow{"command.show_hud", kHandled, "world_command",
                            "emitted by the global show_hud/hide_hud tokens and by CActionIcon "
                            "show 0x39E82511/0x46C35D75 / hide 0x884ED8BB (W5.3); `enabled` "
                            "carries show/hide; the consumer records a JCHudEffect"},
    MissionTokenCoverageRow{"command.set_invulnerability", kHandled, "world_command",
                            "emitted by the decoded global invulnerable_rico / "
                            "vulnerable_rico tokens (docs 8.3, W5.3); `enabled` carries the "
                            "asserted state; the consumer records a JCStatusEffect"},
    MissionTokenCoverageRow{"command.set_blindness", kHandled, "world_command",
                            "emitted by the decoded global ai_blind_all / ai_unblind_all "
                            "tokens (docs 8.3, W5.3); `enabled` carries the asserted state; "
                            "the consumer records a JCStatusEffect"},
    MissionTokenCoverageRow{"command.teleport", kHandled, "world_command",
                            "emitted by CTeleport 0x52A130EB events (once per object, enabled "
                            "0xEE2CC81D honoured) with the 0x0ACAEFB1 translation (W5.3; jcause "
                            "N10.5); the consumer records a JCTeleportEffect"},
    MissionTokenCoverageRow{"command.queue_movie", kHandled, "world_command",
                            "emitted by CGuiFMVObject play 0xA21112EE (enabled) and stop "
                            "0x334CECAC / skip 0x884ED8BB (disabled) (W5.3); the consumer "
                            "records a JCMovieEffect"},
    MissionTokenCoverageRow{"command.capture_checkpoint", kHandled, "world_command",
                            "emitted by the global memorysave / delayedmemorysave tokens "
                            "(W5.3; the decoded delay is not modelled); the consumer records a "
                            "JCCheckpointEffect"},
    MissionTokenCoverageRow{"command.start_music", kHandled, "world_command",
                            "emitted from CMusicObject start (asset 0xA2731689); the consumer "
                            "records a JCMusicEffect"},
    MissionTokenCoverageRow{"command.stop_music", kHandled, "world_command",
                            "emitted when a stop/switch token 0x60470680 names the active asset; "
                            "the consumer records a JCMusicEffect"},
    // --- handled token rows (decoded lists MissionRuntime matches) -----------
    MissionTokenCoverageRow{"token.objective.add", kHandled, "objective",
                            "CObjective add_tokens 0xB82C81C0: creates and "
                            "activates the objective row (re-add idempotent)"},
    MissionTokenCoverageRow{"token.objective.complete", kHandled, "objective",
                            "CObjective complete_tokens 0x5EC6A145: completes "
                            "an ACTIVE objective row"},
    MissionTokenCoverageRow{"token.objective.force", kHandled, "objective",
                            "CObjective force_tokens 0x20200F3E: "
                            "force-completes an ACTIVE objective row"},
    MissionTokenCoverageRow{"token.objective.next", kHandled, "objective",
                            "CObjective next_tokens 0x43677192: advances the "
                            "current objective (native interpretation)"},
    MissionTokenCoverageRow{"token.trigger.enable", kHandled, "trigger",
                            "CTrigger enable_tokens 0xC9094354: enables the "
                            "trigger row (idempotent)"},
    MissionTokenCoverageRow{"token.trigger.fire", kHandled, "trigger",
                            "volume entry of an enabled trigger queues its "
                            "event/action tokens (0xCD4EC2FA family; events "
                            "first, native order)"},
    MissionTokenCoverageRow{"token.timer.listen", kHandled, "timer",
                            "CTimerObject listen_tokens 0xDB362651: starts "
                            "the one-shot deadline (delay 0xEB84C689); on a "
                            "CGuiTimerWindow the same id is its stop list "
                            "(latch stopped, jcause mission.cpp:5441)"},
    MissionTokenCoverageRow{"token.timer.fire", kHandled, "timer",
                            "deadline reached: fire_tokens 0x2B42CEE8 queue "
                            "(one-shot even when repeat 0xEFCECEE4)"},
    MissionTokenCoverageRow{"token.relay.in", kHandled, "relay",
                            "CRelay in_tokens 0x285A76D3: one-shot fire; "
                            "out_tokens 0x5A648587 queue"},
    MissionTokenCoverageRow{"token.relay.extra_enable", kHandled, "relay",
                            "relay extra_enable 0x39E82511 sets the relay "
                            "enabled (reference CRelay state)"},
    MissionTokenCoverageRow{"token.relay.extra_disable", kHandled, "relay",
                            "relay extra_disable 0x884ED8BB clears the relay "
                            "enabled state (reference CRelay)"},
    MissionTokenCoverageRow{"token.counter.enable", kHandled, "counter",
                            "CGuiCounterObject / CCounter enable union "
                            "0xC9094354 / 0x5A71C04D: arms the counter"},
    MissionTokenCoverageRow{"token.counter.add", kHandled, "counter",
                            "add_events 0xAD012E9F: counts up while armed "
                            "(disarmed: documented handled no-op)"},
    MissionTokenCoverageRow{"token.counter.remove", kHandled, "counter",
                            "remove_events 0x5EA4AB77: counts down while "
                            "armed, floors at zero"},
    MissionTokenCoverageRow{"token.counter.complete", kHandled, "counter",
                            "complete_events 0x36DC4813 + 0xCD4EC2FA + "
                            "0xC5E891E0 (the reference union): completes an "
                            "armed counter"},
    MissionTokenCoverageRow{"token.counter.reset", kHandled, "counter",
                            "reset_events 0x6F33B1D4: clears count/completed "
                            "(armed or not)"},
    MissionTokenCoverageRow{"token.dialog.start", kHandled, "dialog",
                            "CDialog start_tokens 0xB22EAFFD: activates and "
                            "emits play_audio (sound 0xA2731689)"},
    MissionTokenCoverageRow{"token.dialog.finish", kHandled, "dialog",
                            "CDialog finish_tokens 0x33D2C5F5: finishes an "
                            "active dialog"},
    MissionTokenCoverageRow{"token.music.start", kHandled, "music",
                            "CMusicObject start_tokens 0xB22EAFFD: selects "
                            "the asset and emits start_music"},
    MissionTokenCoverageRow{"token.music.stop_switch", kHandled, "music",
                            "stop/switch 0x60470680: clears the track only "
                            "when the token names the active asset"},
    MissionTokenCoverageRow{"token.spawn.present", kHandled, "spawn",
                            "spawn points with empty spawn_trigger_tokens "
                            "emit spawn_agent/spawn_vehicle in start_level "
                            "(docs 2.8)"},
    MissionTokenCoverageRow{"token.spawn.deferred", kHandled, "spawn",
                            "spawn_trigger_tokens 0x6D9A2C64: a deferred "
                            "point emits spawn_* when the event arrives"},
    // --- W5.3 rows (formerly deferred; now handled by the VM) ----------------
    MissionTokenCoverageRow{"token.timer.start_by_name", kHandled, "timer",
                            "start_by_name_tokens 0xFF09AF02 start the timer like "
                            "a listen token (jcause N3.4; one-shot idempotent)"},
    MissionTokenCoverageRow{"token.dialog.stop", kHandled, "dialog",
                            "stop_tokens 0xE6D85C43 end an active dialog "
                            "(native: same finished transition as finish)"},
    MissionTokenCoverageRow{"token.dialog.abort", kHandled, "dialog",
                            "abort_tokens 0x60470680 end an active dialog "
                            "(native: same finished transition as finish)"},
    MissionTokenCoverageRow{"token.dialog.action", kHandled, "dialog",
                            "action_tokens 0xE9B2E8B7 recognized and recorded; "
                            "no verified runtime effect (docs 8.2)"},
    MissionTokenCoverageRow{"token.spawn.spawned", kHandled, "spawn",
                            "spawned_tokens 0x53D9223D queue once when the actor "
                            "spawns; a returned copy is acknowledged (idempotent)"},
    MissionTokenCoverageRow{"token.spawn.destroyed", kHandled, "spawn",
                            "destroy_tokens 0x3E760696 mark the row and emit "
                            "enable_actor(false) (native lifecycle reading)"},
    MissionTokenCoverageRow{"token.spawn.killed", kHandled, "spawn",
                            "killed_tokens 0x606AD651 mark the row and emit "
                            "enable_actor(false) (native lifecycle reading)"},
    // --- class-level rows (every class the reader exposes is handled) --------
    MissionTokenCoverageRow{"token.class.cyclical", kHandled, "unknown",
                            "CCyclical 0xDB9E820F advance fires entries[cursor] "
                            "and advances; 0xCD4EC2FA stops; 0xB1937830 loop flag "
                            "(native reading of jcause N9.11)"},
    MissionTokenCoverageRow{"token.class.sequencer", kHandled, "unknown",
                            "CSequencerObject start 0xFF09AF02 records started; "
                            "the .seq timeline (actions/camera/fade) is W5.4"},
    MissionTokenCoverageRow{"token.class.camera_sequence", kHandled, "unknown",
                            "CCameraSequence is decoded as a sequencer "
                            "(jcause mission.cpp:1697): start 0x1115F6A1 is "
                            "consumed, start/end events 0xE4059A5C / 0xEDF54CB3 "
                            "are recorded"},
    MissionTokenCoverageRow{"token.class.teleport", kHandled, "unknown",
                            "CTeleport 0x52A130EB -> command.teleport with the "
                            "decoded position (W5.3)"},
    MissionTokenCoverageRow{"token.class.movie", kHandled, "unknown",
                            "CGuiFMVObject play/stop/skip -> command.queue_movie "
                            "(W5.3); FMV playback is W11"},
    MissionTokenCoverageRow{"token.class.checkpoint_request", kHandled, "unknown",
                            "checkpoint request tokens (memorysave family) -> "
                            "command.capture_checkpoint (W5.3); save codec W11.6"},
    MissionTokenCoverageRow{"token.class.force_pulse", kHandled, "unknown",
                            "CForcePulse event token recognized and recorded; the "
                            "physics force is W6 (documented inert disposition)"},
    MissionTokenCoverageRow{"token.class.day_cycle", kHandled, "unknown",
                            "CDayCycle event token recognized and recorded; the "
                            "day-cycle presentation is a later step (inert)"},
    MissionTokenCoverageRow{"token.class.relation_control", kHandled, "unknown",
                            "CRelationControl / CFactionRelationSetter tokens "
                            "recognized and recorded; the faction model is W6"},
    MissionTokenCoverageRow{"token.class.action_icon", kHandled, "unknown",
                            "CActionIcon show 0x39E82511 / 0x46C35D75 and hide "
                            "0x884ED8BB -> command.show_hud (W5.3); action "
                            "0xDDC426CA recorded whole and per split token"},
    MissionTokenCoverageRow{"token.class.item_drop", kHandled, "unknown",
                            "CItemDropHandler enable list recognized and "
                            "recorded; item pickup is W6 (inert disposition)"},
    MissionTokenCoverageRow{"token.class.distance_trigger", kHandled, "unknown",
                            "CDistanceTrigger enable/disable/action tokens "
                            "recognized and recorded; distance sampling is W5.2"},
    MissionTokenCoverageRow{"token.class.creation_msg", kHandled, "unknown",
                            "CCreationMsg fire list recognized and recorded; "
                            "guest-chain behavior is a later step (inert)"},
    MissionTokenCoverageRow{"token.class.map_icon", kHandled, "unknown",
                            "CGuiMapIcon event list recognized and recorded; the "
                            "map icon presentation is a later step (inert)"},
    MissionTokenCoverageRow{"token.class.group_spawner", kHandled, "unknown",
                            "CGroupSpawner enable 0xA929A733 / disable "
                            "0x0A109E9A recognized and recorded (jcause "
                            "start_spawner_token); the ambient spawn plan is "
                            "W1.6 (inert). Air enter 0x2FD7D6FF / exit "
                            "0xF065238C are decoded by the reference but not "
                            "consumed by its runtime, so they stay counted"},
    MissionTokenCoverageRow{"token.class.grenade_manager", kHandled, "unknown",
                            "CGrenadeManager enable/disable tokens recognized and "
                            "recorded; grenade gameplay is W6 (inert)"},
    MissionTokenCoverageRow{"token.class.simple_rigid", kHandled, "unknown",
                            "CSimpleRigidObject show 0xB050349A / hide "
                            "0x0DE66400 / visibility 0x96190716 -> "
                            "command.enable_actor (W5.3 native interpretation); "
                            "rigid-body physics is W6"},
    MissionTokenCoverageRow{"token.class.damageable", kHandled, "unknown",
                            "CDamageableObject visibility tokens -> "
                            "command.enable_actor (W5.3 native interpretation); "
                            "damage/health is W6"},
    MissionTokenCoverageRow{"token.class.particle", kHandled, "unknown",
                            "CParticleObject event token recognized and recorded; "
                            "particle presentation is W9 (inert)"},
    MissionTokenCoverageRow{"token.class.sound_game", kHandled, "unknown",
                            "CSoundGameObject: no decoded token list in the "
                            "shipped A1M1 object; class row handled as a "
                            "documented inert disposition"},
    MissionTokenCoverageRow{"token.class.object_spawn_point", kHandled, "unknown",
                            "CObjectSpawnPoint shares the spawn ids "
                            "0x8EB5AFF2/0x6D9A2C64 -> command.spawn_object "
                            "(W5.3)"},
    MissionTokenCoverageRow{"token.class.item_pickup", kHandled, "unknown",
                            "CItemPickup pickup list 0x1FBCF81C recognized and "
                            "recorded; collection needs proximity and is a "
                            "world-layer concern (inert disposition)"},
    MissionTokenCoverageRow{"token.class.train", kHandled, "unknown",
                            "CTrain speed0/1/2 0xB288E796/0xE223C34C/0x1C2B74AB, "
                            "forward 0x48F13AC0, backward 0xC62028DE, stop "
                            "0xEDA21733 and reset 0x86F942A1 recognized and "
                            "recorded; spline motion is a world-layer concern"},
    MissionTokenCoverageRow{"token.class.spline_animation", kHandled, "unknown",
                            "CSplineAnimation start 0xDB8CB24A, speed0 "
                            "0xFCB2C792, speed1 0xEEAB4E29, speed2 0x6CADA75B and "
                            "abort 0x3E7F2ABE recognized and recorded; arc motion "
                            "is a world-layer concern"},
    MissionTokenCoverageRow{"token.class.info_message", kUnhandled, "unknown",
                            "CInfoMessage has no consumer in the reference "
                            "mission runtime (jcause remaster/gameplay/mission.cpp "
                            "never decodes it); its 0xF9F9DE77 / 0x5B7468DF / "
                            "0x5743574B lists stay raw, so their tokens stay "
                            "counted with this reason"},
    MissionTokenCoverageRow{"token.class.bookmark", kUnhandled, "unknown",
                            "CBookMark has no consumer in the reference mission "
                            "runtime; the shipped roots carry only display, class "
                            "and link text, so no VM token is invented"},
    MissionTokenCoverageRow{"token.class.checkpoint", kUnhandled, "unknown",
                            "CCheckPoint has no consumer in the reference mission "
                            "runtime; its 0xF647677E action tokens fire with no "
                            "decoded listener and stay counted"},
    MissionTokenCoverageRow{"token.class.user_input", kUnhandled, "unknown",
                            "CUserInputObject is an input/frontend object with no "
                            "mission-VM consumer in the reference; its event "
                            "lists stay raw and any fired token stays counted"},
    MissionTokenCoverageRow{"token.class.safehouse", kUnhandled, "unknown",
                            "CSafeHouse enable 0xC9094354 / disable 0xCD4EC2FA "
                            "have no consumer in the reference mission runtime; "
                            "they stay counted with this reason"},
    MissionTokenCoverageRow{"token.class.side_mission_type", kUnhandled, "unknown",
                            "CSideMissionType (111 shipped roots in SIDEMISSIONS) "
                            "has no consumer in the reference mission runtime "
                            "(jcause remaster/gameplay/mission.cpp never decodes "
                            "it; jcause/docs/asset-coverage.md lists it "
                            "unhandled); its fields stay raw and any fired token "
                            "stays counted"},
    MissionTokenCoverageRow{"token.class.dropoff_manager", kUnhandled, "unknown",
                            "CDropoffManager has no consumer in the reference "
                            "mission runtime; its activate_*_dropoff and "
                            "complete/fail lists stay raw and any fired token "
                            "stays counted"},
    MissionTokenCoverageRow{"token.class.garage", kUnhandled, "unknown",
                            "CGarage has no consumer in the reference mission "
                            "runtime; its fields stay raw and any fired token "
                            "stays counted"},
    MissionTokenCoverageRow{"token.class.named_point_finder", kUnhandled, "unknown",
                            "CNamedPointFinder has no consumer in the reference "
                            "mission runtime; its fields stay raw and any fired "
                            "token stays counted"},
    // --- W12.2 global engine-event rows (routed, no mission-VM effect) ------
    MissionTokenCoverageRow{"token.global.wanted", kHandled, "global",
                            "engine wanted/heat requests (activate_wanted, "
                            "captured_target, deactivate_wanted, "
                            "enable_medium_wanted, enable_mission_wanted, "
                            "enable_target_escaping2): recognized and routed to "
                            "the wanted system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.world_streaming", kHandled, "global",
                            "world-simulation streaming toggles "
                            "(deactivate_area_worldsim, disable_default_worldsim, "
                            "unload_worldsim): routed to the streaming system; "
                            "no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.population", kHandled, "global",
                            "civilian population toggles (activate_civilians, "
                            "deactivate_civilians, despawn_civilians): routed to "
                            "the population system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.province", kHandled, "global",
                            "province activation (activate_province, "
                            "deactivate_province): routed to the province/wanted "
                            "region system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.hud_message", kHandled, "global",
                            "front-end message/dialog button/icon requests "
                            "(disable_info_mess, enable_dialog_button, "
                            "show_dialog_icon, show_interest_points_tutorial, "
                            "show_new_gue_safehouse_text, "
                            "show_switch_target_tutorial): routed to the HUD "
                            "system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.faction", kHandled, "global",
                            "Rico faction forcing (_force_rico_faction, "
                            "_unforce_rico_faction): routed to the faction "
                            "system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.side_mission", kHandled, "global",
                            "side-mission lifecycle/driver requests "
                            "(complete_sidemission, driver_attack_sidemission, "
                            "driver_flee_sidemission, fail_sidemission): routed "
                            "to the side-mission system; no mission-VM effect"},
    MissionTokenCoverageRow{"token.global.traffic", kHandled, "global",
                            "ambient traffic toggles (disable_default_traffic, "
                            "enable_default_traffic): routed to the traffic "
                            "system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.support", kHandled, "global",
                            "support service requests (disable_dropoff, "
                            "disable_extraction, enable_extraction): routed to "
                            "the support system; no mission-VM state effect"},
    MissionTokenCoverageRow{"token.global.inventory", kHandled, "global",
                            "inventory exchange request (exchange_stuff): "
                            "routed to the inventory system; no mission-VM "
                            "state effect"},
    MissionTokenCoverageRow{"token.global.object_event", kHandled, "global",
                            "object-scoped {GUID}::event tokens (braced "
                            "8-4-4-4-12 GUID, '::', non-empty event): routed to "
                            "the addressed game object; the mission VM owns no "
                            "GUID registry, so no mission-VM state effect"},
    MissionTokenCoverageRow{"token.unmatched.unknown", kUnhandled, "unknown",
                            "catch-all: a token no decoded list matches is "
                            "retained IN FULL and attributed to system "
                            "'unknown' (docs 8.3); never dropped silently"},
};

} // namespace

std::span<const MissionTokenCoverageRow> jc_token_coverage_base() noexcept {
    return std::span<const MissionTokenCoverageRow>(kBaseRows);
}

JCResult<MissionTokenCoverageAudit>
jc_audit_token_coverage(std::span<const MissionTokenCoverageRow> extras) {
    // Validate extras first: empty or duplicate token classes are caller
    // errors (invalid_argument), reported with the fixed source label.
    for (const MissionTokenCoverageRow &extra : extras) {
        if (extra.token_class.empty()) {
            return JCResult<MissionTokenCoverageAudit>::err(
                JCError{JCErrorCode::invalid_argument, "token_coverage", 0,
                        "coverage row token_class must not be empty"});
        }
        for (const MissionTokenCoverageRow &base : jc_token_coverage_base()) {
            if (base.token_class == extra.token_class) {
                return JCResult<MissionTokenCoverageAudit>::err(
                    JCError{JCErrorCode::invalid_argument, "token_coverage", 0,
                            "duplicate coverage token_class: " + extra.token_class});
            }
        }
    }
    for (std::size_t index = 0; index < extras.size(); ++index) {
        for (std::size_t other = index + 1; other < extras.size(); ++other) {
            if (extras[index].token_class == extras[other].token_class) {
                return JCResult<MissionTokenCoverageAudit>::err(
                    JCError{JCErrorCode::invalid_argument, "token_coverage", 0,
                            "duplicate coverage token_class: " + extras[index].token_class});
            }
        }
    }

    // Rows: base order, then extras sorted by token_class (byte order) — the
    // same set in any order produces the same rows and the same hash.
    std::vector<MissionTokenCoverageRow> rows(jc_token_coverage_base().begin(),
                                              jc_token_coverage_base().end());
    rows.insert(rows.end(), extras.begin(), extras.end());
    std::stable_sort(rows.begin() + static_cast<std::ptrdiff_t>(jc_token_coverage_base().size()),
                     rows.end(),
                     [](const MissionTokenCoverageRow &lhs, const MissionTokenCoverageRow &rhs) {
        return lhs.token_class < rhs.token_class;
    });

    MissionTokenCoverageAudit audit;
    audit.rows = std::move(rows);
    audit.canonical_hash = hash_rows(audit.rows);
    for (const MissionTokenCoverageRow &row : audit.rows) {
        if (row.disposition == MissionTokenDisposition::handled) {
            ++audit.handled_count;
        } else if (row.detail.empty()) {
            ++audit.unhandled_unnamed_count;
        } else {
            ++audit.unhandled_named_count;
        }
    }
    return JCResult<MissionTokenCoverageAudit>::ok(std::move(audit));
}

} // namespace just_godot
