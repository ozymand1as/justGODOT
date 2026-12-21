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
//  3. The closed registry (docs/known-gaps-closed.txt) records every gate that
//     left the allowlist: it is disjoint from the open list, its union with
//     the open list equals the full gap registry below, no closed gate is still
//     red, and each closed entry names evidence that exists in this repository
//     (a path, or a test tag found in tests/).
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
#include <sstream>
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

// One closed-registry entry: the exact gate id, the work step that closed it
// and the evidence a reader can re-run. A closed entry is a claim with a test
// behind it, never a deletion.
struct ClosedGap {
    std::string gate;
    std::string closed_in;
    std::string evidence;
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

// The full gap registry: every gate id this project has opened. A gate leaves
// docs/known-gaps.txt only by entering docs/known-gaps-closed.txt, so the union
// is constant and a gate cannot silently vanish from both lists. New entries
// append here in the same commit that opens them.
const std::vector<std::string> &full_gap_registry() {
    static const std::vector<std::string> registry = {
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
    return registry;
}

// All test sources concatenated once: a closed entry may cite a test tag (for
// example [release][known-gaps]) and the tag must actually exist in tests/.
const std::string &test_source_text() {
    static const std::string text = [] {
        std::string all;
        const std::filesystem::path root = std::filesystem::path(JC_SOURCE_ROOT) / "tests";
        std::error_code error;
        for (const std::filesystem::directory_entry &entry :
             std::filesystem::recursive_directory_iterator(root, error)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".cpp") {
                continue;
            }
            std::ifstream file(entry.path());
            if (!file) {
                continue;
            }
            std::ostringstream buffer;
            buffer << file.rdbuf();
            all += buffer.str();
            all.push_back('\n');
        }
        return all;
    }();
    return text;
}

// Evidence must name something a reader can re-run: a repository-relative path
// that exists, or a [tag] that appears in a test source. Prose alone is not
// evidence.
bool evidence_names_artifact(std::string_view evidence) {
    std::istringstream stream{std::string(evidence)};
    std::string token;
    while (stream >> token) {
        while (!token.empty() &&
               (token.back() == ',' || token.back() == ';' || token.back() == '.' ||
                token.back() == ')' || token.back() == ':')) {
            token.pop_back();
        }
        while (!token.empty() && token.front() == '(') {
            token.erase(token.begin());
        }
        if (token.size() >= 3 && token.front() == '[' && token.back() == ']') {
            if (test_source_text().find(token) != std::string::npos) {
                return true;
            }
            continue;
        }
        if (token.find('/') != std::string::npos) {
            std::error_code error;
            if (std::filesystem::exists(std::filesystem::path(JC_SOURCE_ROOT) / token, error)) {
                return true;
            }
        }
    }
    return false;
}

// Validates one closed entry. Returns human-readable errors (empty = valid).
std::vector<std::string> validate_closed_entry(const ClosedGap &gap) {
    std::vector<std::string> errors;
    if (!valid_gate_id(gap.gate)) {
        errors.push_back("invalid gate id '" + gap.gate + "'");
    }
    if (gap.closed_in.empty() || gap.closed_in.size() > 40) {
        errors.push_back("closed-in must be a non-empty step or commit id");
    } else {
        for (const char character : gap.closed_in) {
            const unsigned char byte = static_cast<unsigned char>(character);
            if (std::isalnum(byte) == 0 && character != '.' && character != '_' &&
                character != '-') {
                errors.push_back("closed-in '" + gap.closed_in +
                                 "' may only contain letters, digits, '.', '_' and '-'");
                break;
            }
        }
    }
    if (gap.evidence.size() < 20) {
        errors.push_back("evidence must name the proof, not a slogan");
    } else if (!evidence_names_artifact(gap.evidence)) {
        errors.push_back("evidence must name an existing path or a test tag from tests/: '" +
                         gap.evidence + "'");
    }
    return errors;
}

// Parses docs/known-gaps-closed.txt (gate|closed-in|evidence). Malformed lines
// are collected in `errors` and never silently skipped.
std::vector<ClosedGap> load_closed_gaps(std::vector<std::string> *errors = nullptr) {
    std::vector<ClosedGap> closed;
    const std::filesystem::path path =
        std::filesystem::path(JC_SOURCE_ROOT) / "docs" / "known-gaps-closed.txt";
    std::ifstream file(path);
    if (!file) {
        if (errors != nullptr) {
            errors->push_back("cannot open " + path.string());
        }
        return closed;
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
                                  ": expected gate|closed-in|evidence");
            }
            continue;
        }
        ClosedGap gap;
        gap.gate = trim(std::string_view(text).substr(0, first));
        gap.closed_in = trim(std::string_view(text).substr(first + 1, second - first - 1));
        gap.evidence = trim(std::string_view(text).substr(second + 1));
        const std::vector<std::string> entry_errors = validate_closed_entry(gap);
        if (!entry_errors.empty()) {
            if (errors != nullptr) {
                for (const std::string &error : entry_errors) {
                    errors->push_back("line " + std::to_string(number) + ": " + error);
                }
            }
            continue;
        }
        closed.push_back(std::move(gap));
    }
    return closed;
}

// Registry invariants: the two lists are disjoint, their union is the full
// registry, no closed gate is still red, and the red set is a subset of the
// registry. Every violation is a gate failure.
std::vector<std::string> check_gap_registry(const std::vector<KnownGap> &open,
                                            const std::vector<ClosedGap> &closed,
                                            const std::vector<std::string> &reds) {
    std::vector<std::string> errors;
    const std::set<std::string> registered(full_gap_registry().begin(), full_gap_registry().end());
    std::set<std::string> open_ids;
    for (const KnownGap &gap : open) {
        if (!open_ids.insert(gap.gate).second) {
            errors.push_back("duplicate open entry: " + gap.gate);
        }
    }
    std::set<std::string> closed_ids;
    for (const ClosedGap &gap : closed) {
        if (!closed_ids.insert(gap.gate).second) {
            errors.push_back("duplicate closed entry: " + gap.gate);
        }
        if (open_ids.find(gap.gate) != open_ids.end()) {
            errors.push_back("gate is both open and closed: " + gap.gate);
        }
        for (const std::string &red : reds) {
            if (red == gap.gate) {
                errors.push_back("closed gate is still red: " + gap.gate);
            }
        }
    }
    std::set<std::string> accounted = open_ids;
    accounted.insert(closed_ids.begin(), closed_ids.end());
    for (const std::string &gate : registered) {
        if (accounted.find(gate) == accounted.end()) {
            errors.push_back("registry gate is in neither list: " + gate);
        }
    }
    for (const std::string &gate : accounted) {
        if (registered.find(gate) == registered.end()) {
            errors.push_back("gate is not in the full registry: " + gate);
        }
    }
    for (const std::string &red : reds) {
        if (registered.find(red) == registered.end()) {
            errors.push_back("red is not in the full registry: " + red);
        }
    }
    return errors;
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

TEST_CASE("release gate: the closed registry keeps every gap accounted for",
          "[release][known-gaps]") {
    std::vector<std::string> open_errors;
    const std::vector<KnownGap> open = load_known_gaps(&open_errors);
    std::vector<std::string> closed_errors;
    const std::vector<ClosedGap> closed = load_closed_gaps(&closed_errors);
    for (const std::string &error : open_errors) {
        INFO("open: " << error);
    }
    for (const std::string &error : closed_errors) {
        INFO("closed: " << error);
    }
    REQUIRE(open_errors.empty());
    REQUIRE(closed_errors.empty());

    // Strictly ascending closed gate ids, same reason as the open list: a
    // duplicate or reordering must never hide a changed entry.
    for (std::size_t index = 1; index < closed.size(); ++index) {
        INFO(closed[index].gate);
        REQUIRE(closed[index - 1].gate < closed[index].gate);
    }
    for (const ClosedGap &gap : closed) {
        INFO(gap.gate);
        CHECK(validate_closed_entry(gap).empty());
    }

    const std::vector<std::string> registry_errors =
        check_gap_registry(open, closed, current_red_gates());
    for (const std::string &error : registry_errors) {
        INFO(error);
    }
    REQUIRE(registry_errors.empty());
    REQUIRE(open.size() + closed.size() == full_gap_registry().size());
}

TEST_CASE("release gate: closing a gap needs evidence and a green gate", "[release][known-gaps]") {
    std::vector<std::string> errors;
    const std::vector<KnownGap> open = load_known_gaps(&errors);
    REQUIRE(errors.empty());

    // A closed entry whose evidence is a slogan, a missing path or a short
    // token is rejected: the registry is not a place to hide reds.
    CHECK_FALSE(
        validate_closed_entry(ClosedGap{"fake.closed", "W99.1", "fixed it, trust me"}).empty());
    CHECK_FALSE(validate_closed_entry(
                    ClosedGap{"fake.closed", "W99.1", "no such file docs/definitely-missing.md"})
                    .empty());
    const std::string fake_tag = "[" + std::string("not-a-real-") + "test-tag]";
    CHECK_FALSE(
        validate_closed_entry(ClosedGap{"fake.closed", "W99.1", "proved by " + fake_tag}).empty());
    CHECK(
        validate_closed_entry(ClosedGap{"fake.closed", "W99.1",
                                        "proved by docs/known-gaps-plan.md [release][known-gaps]"})
            .empty());

    // A closed gate that is still in the red set fails until re-opened.
    const std::vector<ClosedGap> closed_still_red = {
        ClosedGap{"mission_vm.unhandled_tokens", "W99.1",
                  "proved by docs/known-gaps-plan.md [release][known-gaps]"}};
    const std::vector<std::string> still_red =
        check_gap_registry(open, closed_still_red, current_red_gates());
    REQUIRE_FALSE(still_red.empty());
    REQUIRE(std::find(still_red.begin(), still_red.end(),
                      "closed gate is still red: mission_vm.unhandled_tokens") != still_red.end());

    // The same gate in both lists fails, and the union check stays satisfied
    // only because the duplicate is caught by the disjointness rule.
    const std::vector<ClosedGap> closed_open = {ClosedGap{
        "ai.spg_kdtree", "W99.1", "proved by docs/known-gaps-plan.md [release][known-gaps]"}};
    const std::vector<std::string> both =
        check_gap_registry(open, closed_open, current_red_gates());
    REQUIRE(std::find(both.begin(), both.end(), "gate is both open and closed: ai.spg_kdtree") !=
            both.end());

    // A gate missing from both lists fails (silent deletion).
    std::vector<KnownGap> short_open = open;
    short_open.erase(std::find_if(short_open.begin(), short_open.end(),
                                  [](const KnownGap &gap) { return gap.gate == "ai.spg_kdtree"; }));
    std::vector<std::string> reds = current_red_gates();
    reds.erase(std::find(reds.begin(), reds.end(), "ai.spg_kdtree"));
    const std::vector<std::string> missing = check_gap_registry(short_open, {}, reds);
    REQUIRE(std::find(missing.begin(), missing.end(),
                      "registry gate is in neither list: ai.spg_kdtree") != missing.end());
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
