// W13.5 release gate tests (docs/playability-plan.md W13.5):
//
//  1. Two full A1M1 acceptance runs are byte-identical: the W12.2 route runs
//     twice from scratch (fresh MissionRuntime + MissionFlow each time) and
//     every canonical stage capture (start, walk, positions, settle, outro,
//     final), every command-stream hash and the final state hash must match.
//     The stage hash list is printed so the release record carries it.
//  2. The known-red allowlist (docs/known-gaps.txt) is the checked list: the
//     current red set must equal it exactly (a new undocumented red fails, a
//     stale entry fails), every entry names one exact gate with an owner and a
//     concrete reason, and the reds observed by the A1M1 corpus run must be
//     listed.
//
// The allowlist test needs no installation; the two-run test is opt-in via
// JC_GAME_ROOT and skips itself otherwise (the corpus convention).

#include "mission_acceptance_harness.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using namespace just_godot::test;

namespace {

// One allowlist entry: the exact gate id, the owner decision reference and
// the reason the gate is still red.
struct KnownGap {
    std::string gate;
    std::string owner;
    std::string reason;
};

// One check outcome: reds with no allowlist entry, and allowlist entries that
// are no longer red (both are gate failures).
struct KnownGapCheck {
    std::vector<std::string> undocumented;
    std::vector<std::string> stale;

    [[nodiscard]] bool ok() const { return undocumented.empty() && stale.empty(); }
};

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

bool valid_gate_id(std::string_view gate) {
    if (gate.empty()) {
        return false;
    }
    bool has_namespace = false;
    for (const char character : gate) {
        const unsigned char byte = static_cast<unsigned char>(character);
        if (character == '.') {
            has_namespace = true;
            continue;
        }
        if (std::islower(byte) == 0 && std::isdigit(byte) == 0 && character != '_' &&
            character != '-') {
            return false;
        }
    }
    return has_namespace;
}

// Parses docs/known-gaps.txt (gate|owner|reason). Malformed lines are
// collected in `errors` and never silently skipped.
std::vector<KnownGap> load_known_gaps(std::vector<std::string> *errors = nullptr) {
    std::vector<KnownGap> gaps;
    const std::filesystem::path path =
        std::filesystem::path(JC_SOURCE_ROOT) / "docs" / "known-gaps.txt";
    std::ifstream file(path);
    if (!file) {
        if (errors != nullptr) {
            errors->push_back("cannot open " + path.string());
        }
        return gaps;
    }
    std::string line;
    std::size_t number = 0;
    while (std::getline(file, line)) {
        ++number;
        const std::string text = trim(line);
        if (text.empty() || text[0] == '#') {
            continue;
        }
        const std::size_t first = text.find('|');
        const std::size_t second =
            first == std::string::npos ? std::string::npos : text.find('|', first + 1);
        if (first == std::string::npos || second == std::string::npos) {
            if (errors != nullptr) {
                errors->push_back("line " + std::to_string(number) +
                                  ": expected gate|owner|reason");
            }
            continue;
        }
        KnownGap gap;
        gap.gate = trim(std::string_view(text).substr(0, first));
        gap.owner = trim(std::string_view(text).substr(first + 1, second - first - 1));
        gap.reason = trim(std::string_view(text).substr(second + 1));
        if (!valid_gate_id(gap.gate)) {
            if (errors != nullptr) {
                errors->push_back("line " + std::to_string(number) + ": invalid gate id '" +
                                  gap.gate + "'");
            }
            continue;
        }
        if (gap.owner.empty() || gap.reason.size() < 20) {
            if (errors != nullptr) {
                errors->push_back("line " + std::to_string(number) +
                                  ": an entry needs a non-empty owner and a concrete reason");
            }
            continue;
        }
        gaps.push_back(std::move(gap));
    }
    return gaps;
}

std::set<std::string> gate_ids(const std::vector<KnownGap> &gaps) {
    std::set<std::string> ids;
    for (const KnownGap &gap : gaps) {
        ids.insert(gap.gate);
    }
    return ids;
}

// Does the allowlist cover exactly the given red set? Missing reds are
// undocumented; entries with no red are stale. Both fail.
KnownGapCheck check_known_gaps(const std::vector<KnownGap> &gaps,
                               const std::vector<std::string> &reds) {
    const std::set<std::string> allowed = gate_ids(gaps);
    const std::set<std::string> observed(reds.begin(), reds.end());
    KnownGapCheck check;
    for (const std::string &red : observed) {
        if (allowed.find(red) == allowed.end()) {
            check.undocumented.push_back(red);
        }
    }
    for (const std::string &gate : allowed) {
        if (observed.find(gate) == observed.end()) {
            check.stale.push_back(gate);
        }
    }
    return check;
}

// The release gate's current red set. Every id is an OPEN, labelled item of the
// plan's final state (docs/playability-plan.md §7/§8, docs/user-guide.md
// "Known labelled gaps"); the allowlist file carries the reason and the owner
// for each. Listing is a claim of honesty, not a fix: removing an entry from
// this list requires the gate to become green first.
std::vector<std::string> current_red_gates() {
    return {
        "ai.npc_heading_residual",
        "ai.spg_kdtree",
        "audio.frontend_unverified",
        "ci.cross_platform_unverified",
        "content.case_sensitive_matching",
        "fmv.playback_frontend_unverified",
        "fmv.webm_codec",
        "frontend.frame4230_psnr",
        "frontend.menu_oracle_shots",
        "frontend.missions_page",
        "frontend.roi_rects",
        "frontend.settings_values",
        "frontend.shader_pixels",
        "minimap.tile_bake",
        "minimap.vehicle_icons",
        "mission.level_hint_semantics",
        "mission.relay_extra_lists",
        "mission_vm.blocked_missions",
        "mission_vm.unhandled_tokens",
        "movie.queue_drops_no_producer",
        "native_policy.values",
        "navigation.interior_ceiling",
        "physics.islands_caller_fed",
        "save.native_layout_undecoded",
        "shadows.projected_mask",
        "terrain.regrounding_unproven",
        "water.coverage_4230",
        "world_mapping.fallback_scene",
    };
}

} // namespace

TEST_CASE("release gate: the known-gaps allowlist is strict, unique and sorted",
          "[release][known-gaps]") {
    std::vector<std::string> errors;
    const std::vector<KnownGap> gaps = load_known_gaps(&errors);
    for (const std::string &error : errors) {
        INFO(error);
    }
    REQUIRE(errors.empty());
    REQUIRE(gaps.size() >= 10);

    // Strictly ascending gate ids: no duplicate, no reordering that would make
    // a diff hide a changed entry.
    for (std::size_t index = 1; index < gaps.size(); ++index) {
        INFO(gaps[index].gate);
        REQUIRE(gaps[index - 1].gate < gaps[index].gate);
    }
    // Each entry names one gate with a decision owner and a concrete reason;
    // nothing is listed under a vague umbrella id.
    for (const KnownGap &gap : gaps) {
        INFO(gap.gate);
        CHECK(valid_gate_id(gap.gate));
        CHECK_FALSE(gap.owner.empty());
        CHECK(gap.reason.size() >= 20);
    }
    // Exact set equality with the current red set: no undocumented red, no
    // stale allowlist entry.
    const KnownGapCheck check = check_known_gaps(gaps, current_red_gates());
    for (const std::string &gate : check.undocumented) {
        INFO("undocumented red: " << gate);
    }
    for (const std::string &gate : check.stale) {
        INFO("stale allowlist entry: " << gate);
    }
    REQUIRE(check.ok());
}

TEST_CASE("release gate: a new red fails until documented and a stale entry fails",
          "[release][known-gaps]") {
    const std::vector<KnownGap> gaps = load_known_gaps();
    REQUIRE_FALSE(gaps.empty());

    // A new red that nobody documented is a gate failure.
    std::vector<std::string> reds = current_red_gates();
    reds.push_back("fake.new_red");
    const KnownGapCheck missing = check_known_gaps(gaps, reds);
    REQUIRE_FALSE(missing.ok());
    REQUIRE(missing.undocumented == std::vector<std::string>{"fake.new_red"});
    REQUIRE(missing.stale.empty());

    // A red that became green must leave the allowlist: a stale entry fails.
    std::vector<std::string> fewer = current_red_gates();
    const std::string removed = fewer.back();
    fewer.pop_back();
    const KnownGapCheck stale = check_known_gaps(gaps, fewer);
    REQUIRE_FALSE(stale.ok());
    REQUIRE(stale.undocumented.empty());
    REQUIRE(stale.stale == std::vector<std::string>{removed});

    // Documenting the fake red by hand is not enough if no gate produces it.
    std::vector<KnownGap> padded = gaps;
    padded.push_back(KnownGap{"fake.new_red", "test", "A synthetic red used only by this test."});
    std::sort(padded.begin(), padded.end(),
              [](const KnownGap &lhs, const KnownGap &rhs) { return lhs.gate < rhs.gate; });
    const KnownGapCheck padded_check = check_known_gaps(padded, current_red_gates());
    REQUIRE_FALSE(padded_check.ok());
    REQUIRE(padded_check.undocumented.empty());
    REQUIRE(padded_check.stale == std::vector<std::string>{"fake.new_red"});
}

TEST_CASE("corpus: two full A1M1 acceptance runs are byte-identical when JC_GAME_ROOT is set",
          "[release][mission][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const JCResult<ArchiveReader> reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    const MissionCatalog catalog = MissionCatalog::shipped();
    const JCResult<std::vector<std::uint8_t>> bytes =
        catalog.resolve_mission("A1M1", reader.value());
    REQUIRE(bytes.has_value());
    const JCResult<MissionDefinition> parsed = jc_parse_mission(bytes.value(), "a1m1_mission.bl");
    REQUIRE(parsed.has_value());

    // Two complete runs from scratch: run_mission_acceptance owns a fresh
    // MissionRuntime and MissionFlow per call (no shared state).
    const MissionAcceptanceRun first = run_mission_acceptance("A1M1", parsed.value());
    const MissionAcceptanceRun second = run_mission_acceptance("A1M1", parsed.value());

    // The stage sequence is fixed by the route; a changed boundary set is a
    // changed evidence format and must be reviewed, not silently accepted.
    const std::vector<std::string> expected_stages = {"start",  "walk",  "positions",
                                                      "settle", "outro", "final"};
    REQUIRE(first.stages.size() == expected_stages.size());
    REQUIRE(second.stages.size() == expected_stages.size());
    for (std::size_t index = 0; index < expected_stages.size(); ++index) {
        REQUIRE(first.stages[index].name == expected_stages[index]);
    }

    // The stage hash list: printed for both runs so the release record keeps
    // it, and compared stage by stage (canonical state and stream hashes).
    for (std::size_t index = 0; index < first.stages.size(); ++index) {
        std::printf("A1M1 stage %zu %s\n", index,
                    jc_mission_acceptance_stage_line(first.stages[index]).c_str());
        std::printf("A1M1 stage %zu %s\n", index,
                    jc_mission_acceptance_stage_line(second.stages[index]).c_str());
        INFO("stage " << index << " " << first.stages[index].name);
        REQUIRE(first.stages[index] == second.stages[index]);
    }

    // Identical command streams, token streams, final state and whole evidence.
    REQUIRE(first.commands == second.commands);
    REQUIRE(first.command_hash == second.command_hash);
    REQUIRE(first.token_hash == second.token_hash);
    REQUIRE(first.state_hash == second.state_hash);
    REQUIRE(first.stage_sequence_hash == second.stage_sequence_hash);
    REQUIRE(first.stage_sequence_hash != 0);
    REQUIRE(first == second);

    // The final stage is the run's final evidence (no stage drift).
    const MissionAcceptanceStage &final_stage = first.stages.back();
    REQUIRE(final_stage.name == "final");
    REQUIRE(final_stage.command_hash == first.command_hash);
    REQUIRE(final_stage.state_hash == first.state_hash);
    REQUIRE(final_stage.commands == first.commands);

    std::printf("A1M1 final status=%s objectives=%zu/%zu unhandled=%zu commands=%zu "
                "token=%016llx command=%016llx state=%016llx stages=%016llx\n",
                jc_mission_acceptance_status_name(first.status), first.objectives_satisfied,
                first.objectives.size(), first.unhandled, first.commands,
                static_cast<unsigned long long>(first.token_hash),
                static_cast<unsigned long long>(first.command_hash),
                static_cast<unsigned long long>(first.state_hash),
                static_cast<unsigned long long>(first.stage_sequence_hash));

    // A1M1 is the release mission: it must complete under the documented route,
    // with every added objective satisfied (5/5 on the shipped definition).
    REQUIRE(first.status == MissionAcceptanceStatus::complete);
    REQUIRE(first.objectives_satisfied == first.objectives.size());

    // Every red the corpus run observes must already be in the allowlist: the
    // unhandled-token remainder is the only open item this route can produce.
    std::vector<std::string> observed;
    if (first.unhandled > 0) {
        observed.push_back("mission_vm.unhandled_tokens");
    }
    const KnownGapCheck check = check_known_gaps(load_known_gaps(), observed);
    for (const std::string &gate : check.undocumented) {
        INFO("undocumented corpus red: " << gate);
    }
    REQUIRE(check.undocumented.empty());
}
