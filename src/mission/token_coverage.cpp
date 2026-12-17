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

const std::array<MissionTokenCoverageRow, 63> kBaseRows = {
    // --- WorldCommandKind rows (mission_tokens.hpp, enum order) --------------
    MissionTokenCoverageRow{"command.spawn_agent", kHandled, "world_command",
                            "emitted by MissionRuntime from CAgentSpawnPoint cues (present in "
                            "start_level, deferred on trigger event); the consumer records a "
                            "JCSpawnEffect"},
    MissionTokenCoverageRow{"command.spawn_vehicle", kHandled, "world_command",
                            "emitted by MissionRuntime from CVehicleSpawnPoint cues (present in "
                            "start_level, deferred on trigger event); the consumer records a "
                            "JCSpawnEffect"},
    MissionTokenCoverageRow{"command.spawn_object", kUnhandled, "world_command",
                            "producer deferred: CObjectSpawnPoint carries no "
                            "decoded fields yet (docs 2.8/8.3); the consumer "
                            "keeps the JCSpawnEffect shape"},
    MissionTokenCoverageRow{"command.enable_actor", kUnhandled, "world_command",
                            "producer deferred: no decoded actor-enable token "
                            "fields in this seam (docs 8.3); the consumer "
                            "keeps the JCEnableActorEffect shape"},
    MissionTokenCoverageRow{"command.play_audio", kHandled, "world_command",
                            "emitted from CDialog start (sound asset 0xA2731689); the consumer "
                            "records a JCAudioEffect"},
    MissionTokenCoverageRow{"command.show_hud", kUnhandled, "world_command",
                            "HUD token category not implemented in this seam "
                            "(docs 8.3); the consumer keeps the JCHudEffect "
                            "shape"},
    MissionTokenCoverageRow{"command.set_invulnerability", kUnhandled, "world_command",
                            "transient runtime flag; producer deferred (docs "
                            "8.3); the consumer keeps the JCStatusEffect shape"},
    MissionTokenCoverageRow{"command.set_blindness", kUnhandled, "world_command",
                            "transient runtime flag; producer deferred (docs "
                            "8.3); the consumer keeps the JCStatusEffect shape"},
    MissionTokenCoverageRow{"command.teleport", kUnhandled, "world_command",
                            "teleport behavior deferred (docs 8.3); the "
                            "consumer keeps the JCTeleportEffect shape"},
    MissionTokenCoverageRow{"command.queue_movie", kUnhandled, "world_command",
                            "movie/FMV behavior deferred (docs 8.3/5.12); the "
                            "consumer keeps the JCMovieEffect shape"},
    MissionTokenCoverageRow{"command.capture_checkpoint", kUnhandled, "world_command",
                            "checkpoint save codec deferred (docs 8.3); the "
                            "consumer keeps the JCCheckpointEffect shape"},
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
                            "the one-shot deadline (delay 0xEB84C689)"},
    MissionTokenCoverageRow{"token.timer.fire", kHandled, "timer",
                            "deadline reached: fire_tokens 0x2B42CEE8 queue "
                            "(one-shot even when repeat 0xEFCECEE4)"},
    MissionTokenCoverageRow{"token.relay.in", kHandled, "relay",
                            "CRelay in_tokens 0x285A76D3: one-shot fire; "
                            "out_tokens 0x5A648587 queue"},
    MissionTokenCoverageRow{"token.relay.extra_enable", kHandled, "relay",
                            "relay extra_enable 0x39E82511 enables triggers "
                            "naming the listed events (native interpretation)"},
    MissionTokenCoverageRow{"token.relay.extra_disable", kHandled, "relay",
                            "relay extra_disable 0x884ED8BB disables triggers "
                            "naming the listed events (native interpretation)"},
    MissionTokenCoverageRow{"token.counter.enable", kHandled, "counter",
                            "CGuiCounterObject enable union 0xC9094354 / "
                            "0x5A71C04D: arms the counter"},
    MissionTokenCoverageRow{"token.counter.add", kHandled, "counter",
                            "add_events 0xAD012E9F: counts up while armed "
                            "(disarmed: documented handled no-op)"},
    MissionTokenCoverageRow{"token.counter.remove", kHandled, "counter",
                            "remove_events 0x5EA4AB77: counts down while "
                            "armed, floors at zero"},
    MissionTokenCoverageRow{"token.counter.complete", kHandled, "counter",
                            "complete_events 0x36DC4813 + 0xCD4EC2FA: "
                            "completes an armed counter"},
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
    // --- deferred-list rows (decoded, attributed in the unhandled report) ----
    MissionTokenCoverageRow{"token.timer.start_by_name", kUnhandled, "timer",
                            "start_by_name_tokens 0xFF09AF02 decoded, "
                            "deferred; reported under system 'timer' (docs "
                            "8.2/8.3)"},
    MissionTokenCoverageRow{"token.dialog.stop", kUnhandled, "dialog",
                            "stop_tokens 0xE6D85C43 decoded, deferred; "
                            "reported under system 'dialog' (docs 8.2/8.3)"},
    MissionTokenCoverageRow{"token.dialog.abort", kUnhandled, "dialog",
                            "abort_tokens 0x60470680 decoded, deferred; "
                            "reported under system 'dialog' (docs 8.2/8.3)"},
    MissionTokenCoverageRow{"token.dialog.action", kUnhandled, "dialog",
                            "action_tokens 0xE9B2E8B7 decoded, deferred; "
                            "reported under system 'dialog' (docs 8.2/8.3)"},
    MissionTokenCoverageRow{"token.spawn.spawned", kUnhandled, "spawn",
                            "spawned_tokens 0x53D9223D decoded, not matched; "
                            "actor lifecycle deferred (docs 2.8/8.3)"},
    MissionTokenCoverageRow{"token.spawn.destroyed", kUnhandled, "spawn",
                            "destroy_tokens 0x3E760696 decoded, not matched; "
                            "actor lifecycle deferred (docs 2.8/8.3)"},
    MissionTokenCoverageRow{"token.spawn.killed", kUnhandled, "spawn",
                            "killed_tokens 0x606AD651 decoded, not matched; "
                            "actor lifecycle deferred (docs 2.8/8.3)"},
    // --- class-level deferrals (classes the reader keeps raw, docs 8.1/8.3) ---
    MissionTokenCoverageRow{"token.class.cyclical", kUnhandled, "unknown",
                            "CCyclical stop/advance behavior not decoded in "
                            "this seam; its tokens stay unhandled (docs "
                            "8.2.1/8.3)"},
    MissionTokenCoverageRow{"token.class.sequencer", kUnhandled, "unknown",
                            "CSequencerObject sequence actions/camera/fade "
                            "not decoded in this seam; tokens stay unhandled "
                            "(docs 8.3)"},
    MissionTokenCoverageRow{"token.class.teleport", kUnhandled, "unknown",
                            "CTeleport event/position behavior deferred; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.movie", kUnhandled, "unknown",
                            "CGuiFMVObject / FMV behavior deferred; tokens "
                            "stay unhandled (docs 8.3/5.12)"},
    MissionTokenCoverageRow{"token.class.checkpoint_request", kUnhandled, "unknown",
                            "checkpoint-request behavior deferred; tokens "
                            "stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.force_pulse", kUnhandled, "unknown",
                            "CForcePulse class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.1/8.3)"},
    MissionTokenCoverageRow{"token.class.day_cycle", kUnhandled, "unknown",
                            "CDayCycle class not decoded in this seam; tokens "
                            "stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.relation_control", kUnhandled, "unknown",
                            "CRelationControl / CFactionRelationSetter not "
                            "decoded; tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.action_icon", kUnhandled, "unknown",
                            "CActionIcon show token 0x39E82511 / 0x46C35D75 "
                            "class not decoded; tokens stay unhandled (docs "
                            "8.2.1/8.3)"},
    MissionTokenCoverageRow{"token.class.item_drop", kUnhandled, "unknown",
                            "CItemDropHandler class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.distance_trigger", kUnhandled, "unknown",
                            "CDistanceTrigger class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.creation_msg", kUnhandled, "unknown",
                            "CCreationMsg class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.map_icon", kUnhandled, "unknown",
                            "CGuiMapIcon class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.group_spawner", kUnhandled, "unknown",
                            "CGroupSpawner spawn cues deferred; tokens stay "
                            "unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.grenade_manager", kUnhandled, "unknown",
                            "CGrenadeManager class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.simple_rigid", kUnhandled, "unknown",
                            "CSimpleRigidObject class not decoded in this "
                            "seam; tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.damageable", kUnhandled, "unknown",
                            "CDamageableObject class not decoded in this "
                            "seam; tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.particle", kUnhandled, "unknown",
                            "CParticleObject class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.sound_game", kUnhandled, "unknown",
                            "CSoundGameObject class not decoded in this seam; "
                            "tokens stay unhandled (docs 8.3)"},
    MissionTokenCoverageRow{"token.class.object_spawn_point", kUnhandled, "unknown",
                            "CObjectSpawnPoint carries no decoded fields yet; "
                            "object-spawn cues stay deferred (docs 2.8/8.3)"},
    MissionTokenCoverageRow{"token.unmatched.unknown", kUnhandled, "unknown",
                            "catch-all: a token no decoded list matches is "
                            "retained IN FULL and attributed to system "
                            "'unknown' (docs 8.3); never dropped silently"},
};

} // namespace

std::span<const MissionTokenCoverageRow> jc_token_coverage_base() noexcept {
    return std::span<const MissionTokenCoverageRow>(kBaseRows.data(), kBaseRows.size());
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
