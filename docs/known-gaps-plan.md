# Closing the known-gaps allowlist — detailed plan

Status: plan, not yet executed. Baseline at `06701ba`: ctest **1313/1313**
(61 corpus cases), GDScript **300/300**, shaders **17/17**, hygiene **0/0**,
exported symbols `_just_godot_library_init` only, two A1M1 acceptance runs
byte-identical (`0d87f914c6fef6e6`).

Scope: `docs/known-gaps.txt`, **28 open entries**. This plan closes 22 of them
and leaves 6 open, all of which require an action no headless agent can take
(audible output, a desktop-GPU capture comparison against the jcause SW
renderer, or a CI runner on another OS). Each remaining entry gets a harness
first, so "open" means "waiting for the user's run", never "unbuilt".

---

## 0. How the gate works today (read before changing anything)

`docs/known-gaps.txt` is a `gate|owner|reason` list, strictly sorted.
`tests/cpp/test_release_gate.cpp` asserts:

1. the file parses, is unique and sorted (`[release][known-gaps]`);
2. the file equals the current red set **exactly** — a new red fails until it
   is listed, and a stale entry fails until it is removed;
3. every red observed by the corpus A1M1 route is a subset of the list.

Consequence: a gap can never be closed by editing the file alone. Closing
requires (a) the underlying gate to stop being red, and (b) the line removed in
the same commit.

### 0.1 Gate plumbing change (Wave A step 1)

Add a second registry so "closed" is a claim with evidence, not a deletion:

* `docs/known-gaps-closed.txt` — `gate|closed-in|evidence` (`closed-in` = commit
  or step id, `evidence` = the test name or report that proves it).
* `tests/cpp/test_release_gate.cpp` gains:
  * parse of the closed list with the same strictness (unique, sorted);
  * **disjointness**: no gate may appear in both lists;
  * **registry union** = the 28 gate ids recorded here in section 1 (a
    compile-time array in the test), so a gap cannot silently disappear from
    both lists;
  * **non-regression**: for every closed gate that has a machine gate (all
    except the 6 user-run ones), the corresponding assertion is reachable by
    name; a re-red must re-enter the open list.
* No simulation change, no hash change. One commit.

---

## 1. The 28 entries, classified

Legend — class: **A** = closable headless by code+tests; **B** = harness can be
built headless, final pass needs a desktop GPU / audio device / CI runner;
**C** = permanent non-goal or decision re-scope (the red is a recorded decision,
not a defect). Effort in agent steps (1 step = one bounded subagent like the
P0–P7 campaign).

| # | gate | class | wave | effort | closure target |
|---|---|---|---|---|---|
| 1 | `ai.npc_heading_residual` | A | B4 | 1–2 | residual < 1° vs oracle states, or the term is identified and decoded |
| 2 | `ai.spg_kdtree` | A | B5 | 1 | native grid index, query results identical to linear scan |
| 3 | `audio.frontend_unverified` | B | E3 | 1 | headless probe proves routing/advance; audible parity stays user-run |
| 4 | `ci.cross_platform_unverified` | B | E5 | 1 | CI matrix green on Linux + Windows runners |
| 5 | `content.case_sensitive_matching` | A (split) | B1 | 2 | VM token match ASCII case-insensitive (reference rule); SARC exactness becomes a recorded decision |
| 6 | `fmv.playback_frontend_unverified` | B | E2 | 1 | headless playback probe over the new frame backend |
| 7 | `fmv.webm_codec` | A | E1 | 2 | codec-free frame-sequence backend; real M01Intro/Outro play |
| 8 | `frontend.frame4230_psnr` | B | C4 | 3–5 | gate PASS (target 16.3561 dB / 0.604380 SSIM / 19.6193) |
| 9 | `frontend.menu_oracle_shots` | B | C7 | 2 | 9-page capture + oracle compare, threshold recorded |
| 10 | `frontend.missions_page` | C | A4 | 1 | evidence sweep; either authored layout found or decision recorded |
| 11 | `frontend.roi_rects` | B | C3 | 1 | rects frozen with derivation from oracle rows |
| 12 | `frontend.settings_values` | A | E4 | 2 | decoded spinner/radio ranges + `user://` persistence |
| 13 | `frontend.shader_pixels` | A/B | C6 | 2 | 17-shader pixel probe with recorded hashes on this host |
| 14 | `minimap.tile_bake` | A/B | C5 | 3 | world-data bake replacing the height ramp; oracle crop compare |
| 15 | `minimap.vehicle_icons` | C | A2 | 0.5 | decision: the original plots no vehicle icons |
| 16 | `mission.level_hint_semantics` | A/C | D4 | 1 | semantics decoded from corpus + reference, or decision |
| 17 | `mission.relay_extra_lists` | A | B2 | 2 | relay enabled state + JCMF v3 + migration |
| 18 | `mission_vm.blocked_missions` | A | D3 | 3 | per-category completion; parity with the reference's 129-objective set |
| 19 | `mission_vm.unhandled_tokens` | A | D2 | 3–4 | 832 → documented floor; every remaining class named with its reason |
| 20 | `movie.queue_drops_no_producer` | A | B3 | 1 | real drop producer wired into diagnostics |
| 21 | `native_policy.values` | C (split) | A5 | 1 | decode-able sub-items closed; the rest move to a native-policy register |
| 22 | `navigation.interior_ceiling` | A/C | D5 | 1–3 | evidence: do shipped missions need interiors? then implement or record |
| 23 | `physics.islands_caller_fed` | A | A6 | 1 | native deterministic island count from our own contact graph |
| 24 | `save.native_layout_undecoded` | C | A3 | 1 | evidence sweep on original saves; else decision (native format is deliberate) |
| 25 | `shadows.projected_mask` | A/B | C2 | 2 | real casters + mask on in the baseline capture |
| 26 | `terrain.regrounding_unproven` | A | D6 | 1–2 | rule proven from corpus geometry, switch + test |
| 27 | `water.coverage_4230` | A | C1 | 2–3 | §5.5 clipmap geometry; frame4230 tile/triangle counts match |
| 28 | `world_mapping.fallback_scene` | A | D1 | 2 | scene selection matches the reference for all 201 |

Waves run in this order because later waves depend on earlier ones: C4 (PSNR)
needs C1 (water), C2 (shadows) and C3 (ROI); D3 (blocked missions) needs D1
(correct worlds) and D2 (token vocabulary); E2 needs E1; B2 (relay) must land
before any checkpoint-format work in D.

---

## 2. Per-entry closure cards

### Wave A — plumbing and decisions (no simulation risk)

#### A1. Gate plumbing (`docs/known-gaps-closed.txt` + test)
Files: `docs/known-gaps-closed.txt` (new), `tests/cpp/test_release_gate.cpp`,
`docs/playability-plan.md` §7.9 (one paragraph recording the closure protocol).
Tests: parse strictness, disjointness, registry union, sorted order.
Accept: `ctest -R "release gate"` green; `known-gaps.txt` still 28 entries.

#### A2. `minimap.vehicle_icons` → closed by decision
Evidence already in tree: `src/runtime/minimap_plan.cpp:132` — "vehicles are
explicitly not plotted by the original (no decoded vehicle icon type; the
oracle shows none)". The 25 `CGuiMapIconType` records (indices 160..179) carry
no vehicle category.
Action: record the decision in §7.7 ("no vehicle markers, matching the
original"), keep the marker code path behind the existing opt-in flag, remove
the entry. No code change beyond the decision text.
Accept: registry union still 28; the minimap test still asserts 25 icon types.

#### A3. `save.native_layout_undecoded` → evidence sweep, then decision
Sweep: `$JC_GAME_ROOT` for `save*.dat`, `*.sav`, `SaveGame/`; grep the jcause
tree for any original-save decode (`docs/*.md`, `remaster/save/`). Known
already: `JC26SAVE` is the reference's **own** native format
(`docs/jc2026-remaster.md:2058`), so the original layout was never decoded
anywhere.
Outcome: if no bytes exist → decision entry: "original save layout is a
recorded non-goal; the port's versioned native format is the fidelity target".
If bytes exist → 1 extra step to decode a container + a reader test.
Accept: decision text cites the sweep result (paths searched, count found).

#### A4. `frontend.missions_page` → evidence sweep, then decision
Sweep: re-read `frontend_pc.bl` for any page container not yet assigned (the
W11.2 work left one empty `CGuiLoadSave` unassigned); grep the shipped
`frontend.csv` for mission-list keys (`SELECT MISSION`, mission names); check
`we_cou_*`/`si_*` GUI records. If authored rows exist → build the page from
them (1 step, same parser). If not → decision: "native composition, no authored
evidence" and remove the entry.
Accept: evidence cited by record id or the decision recorded.

#### A5. `native_policy.values` → split
Decode-able sub-items (real work):
* LOD distances — `docs/decoding-reference.md` §2.3 calls `.lod` float
  semantics unknown; attempt a decode over the shipped `.lod` files (they carry
  a distance table); if decoded, replace the 256/1024 m bands in
  `streaming_bridge`/`prop_batch_layer.gd` and in the vegetation plan.
* clutch `max(derived,100)` and ragdoll masses — check the reference formulas
  for a decoded source; if present, promote with a citation.
Remaining sub-items (FMV bitrate, sky/atmosphere constants, motion-7 = static,
vehicle defaults) move to `docs/native-policy-register.md` with one row each:
site, value, why native, what would decode it. The register is the closure.
Accept: `known-gaps.txt` loses the entry; register file exists and is linked
from §7; any decoded promotion carries a section cite.

#### A6. `physics.islands_caller_fed` → real producer
Jolt does not expose an island count, but our simulation does own the contact
graph. Add a deterministic union-find over body pairs that are in contact
(AABB overlap + the existing collision filters) inside `JCPhysicsWorld`, exposed
as `island_count()`; feed it into `diagnostics` as `physics_islands`.
Files: `src/physics/jc_physics_world.{hpp,cpp}`, `src/runtime/game_session.cpp`
(diagnostics feed), `tests/cpp/test_diagnostics.cpp`, `test_physics_bridge.cpp`.
Accept: two runs identical count; a two-body stack reports 1 island, two
separated bodies report 2; the caller-fed path is deleted (not just unused).

---

### Wave B — determinism and fidelity

#### B1. `content.case_sensitive_matching` (split into two claims)
Evidence: reference `MissionRuntime::contains_token`
(`jcause/remaster/gameplay/mission.cpp:3515`) compares with
`std::tolower` per byte — **ASCII case-insensitive**. Our VM compares with
`token == text` (`src/mission/mission_runtime.cpp:215`, `:321`).
Work:
1. Add `jc_token_equals_ascii_ci` and use it for every mission token match:
   objective `add/complete/force/next` lists, trigger action/event lists, relay
   in/out, timer start/stop, dialog events, movie play/stop/skip, `{GUID}::event`.
2. Keep the *exact* rule where the decoded data requires it: `MemorySave` row
   matching (documented exact spelling) stays exact — record this as a
   deliberate exception in the header comment.
3. Hash pins move. Update every pinned mission hash **deliberately**, list them
   in the commit message (A1M1 acceptance state hash, stage sequence, coverage
   ceilings, census aggregate). Expect A1M1 unhandled to drop (case variants
   start matching).
4. SARC/record lookups stay exact (the archive is a flat case-sensitive
   inventory in the shipped data) → this half becomes a decision line inside
   the same entry's closure note, not an open red.
Tests: case-variant token completes the objective; `MemorySave` vs
`memorysave` still does not; two-run determinism.
Accept: entry closed; census numbers re-pinned and reported.

#### B2. `mission.relay_extra_lists` → relay state machine + migration
Evidence: `CRelay.extra_enable/extra_disable` (0x39e82511/0x884ed8bb), reference
`start_relay_token` toggles relay state; our `MissionRelayState` carries only
`fired` (`src/mission/mission_runtime.hpp:169`).
Work:
1. `MissionRelayState` gains `enabled` (native default: enabled) and
   `out_fired` bookkeeping; `extra_enable` sets enabled=true, `extra_disable`
   sets false; a disabled relay never fires its out list; enabling after firing
   is a no-op (one-shot in→out rule preserved, 8.3).
2. Serialization: JCMF blob `kBlobVersion` 2 → 3 (`mission_flow.cpp:59`) with a
   **v2 read path** that defaults `enabled = true` (the pre-W-relay behaviour),
   plus the `mission_flow` save record schema 1 → 2
   (`jc_record_kind_latest_schema_version`). Both directions tested.
3. Hash pins: the relay state joins the mission state hash (it is simulation
   state); update deliberately.
Tests: enable/disable gating, disabled relay inert, re-enable after fire inert,
v2 blob restores, v1 record still rejects, round-trip determinism.
Accept: corpus census shows relay tokens consumed (not "inert"), unhandled
drops again (was −160 occurrences when inert).

#### B3. `movie.queue_drops_no_producer`
The diagnostics counter exists with no producer. Add it where a drop really
happens: `movie_layer.gd` counts a movie replaced or skipped before its first
frame, and `game_bridge` forwards it through `note_instrumentation`
(presentation-only category, outside the canonical hash).
Tests: three queued movies with one replaced → `movie_drops = 1`; diagnostics
canonical hash unchanged by the counter.
Accept: entry closed; counter has a caller in production code.

#### B4. `ai.npc_heading_residual`
Current: NPC heading keeps ~9° residual against recovered oracle states; the
conversion is decoded, the last orientation term is not.
Work: take the oracle agent states in the jcause tree (`out/…` recovered
states), compute per-agent `yaw_ours − yaw_oracle`, histogram the residual, and
look for a constant or per-prototype offset — candidates: model forward axis
(`.rbm` bind pose), a skeleton root rotation, the `0x0acaefb1` matrix row
convention, or a heading-from-velocity vs heading-from-transform difference.
Fix at the identified site (likely `agent_ai` facing or the actor transform
composition), add a regression test pinning the residual per prototype, and
record the residual statistic in the test output.
Accept: residual < 1° on the oracle set, or the missing term is named and the
entry is re-scoped to that term with evidence.

#### B5. `ai.spg_kdtree` → native spatial index
The `.spg` kdtree bytes are opaque; queries are linear today. Build a
deterministic uniform grid over the node positions (cell size from the graph
extent, insertion order = node index) inside `ai_graph_reader`, and use it for
`nearest`/`nearest_cover`/`next_edge` candidates.
Tests: for every corpus graph, grid results equal the linear scan exactly
(same node ids, same distances); determinism; timing improvement reported.
Accept: entry closed — the opaque bytes stay retained and hashed, the
interpretation is a labelled native index, and behaviour is proven identical.

---

### Wave C — presentation parity (frontend-decisive)

#### C1. `water.coverage_4230` → decoded clipmap geometry
This is the root blocker for `frontend.frame4230_psnr`. Today:
`src/extension/water_render_plan.cpp:108` returns a **single** 40960 m plane at
y = 70, while the decoded plan already in the same file
(`jc_water_geometry_plan`) carries the real rule: levels 5..12 (32 m..4096 m),
8×8 cells, window −4..+3, recentre 32 m, 112 m proximity split, N=17 / N=5
strips (`primitive_count = 2N²−6`), captured 406 tiles / 26,432 real triangles
at frame 4230 and 375 tiles / 31,200 triangles at the default start.
Work:
1. Implement the clipmap in pure C++ (`water_render_plan` or a new
   `water_clipmap.{hpp,cpp}`): tile set for a camera position, per-level
   quads, degenerate stitch strips, deterministic ordering, canonical hash.
2. Camera-relative recentring at the decoded 32 m step; coverage follows the
   player/camera instead of the world origin.
3. Mission scene-local water level: A1M1's is −4.217 (source origin Y 74.217),
   not the global 70 — take the level from the mission world assembly, with the
   global sea level as the fallback for scenes without a local level.
4. Godot: build the tile mesh from the plan (`ArrayMesh`), keep the existing
   `jc_water` material; hide the single-plane path behind a labelled fallback.
5. Report the tile/triangle counts through `water_render_report`.
Accept (hard, headless): frame-4230 camera → **406 tiles / 26,432 real
triangles**; default start → **375 / 31,200**; plan hash deterministic across
two runs; then the water ROI in `tools/frame4230_gate.py --roi-stats` reports a
band mean within the oracle tolerance instead of a 20 km miss.

#### C2. `shadows.projected_mask`
The mask pass exists (W2.5) but casters are placeholder proxies and the mask is
off in the baseline. Work: feed real casters (world-assembler instances with
meshes, agents, vehicles) through the decoded 64 m follow cell; enable the mask
in the frame-4230 capture; A/B toggle keeps the simulation hash identical.
Accept: mask renders with the decoded 1024² X8R8G8B8/white-clear contract, the
receiver UV rows are unchanged, A/B simulation hash equal, and the gate's shadow
ROI is diagnostic-only (documented) until a screen projection is decoded.

#### C3. `frontend.roi_rects`
After C1/C2, re-derive each ROI from oracle row scans
(`tools/frame4230_gate.py --roi-stats` already prints band means): freeze the
rects with a comment per rect naming the scan that produced it (row range, mean
luma, boundary). Remove the APPROX marker for every rect that is now derived.
Accept: rect table has a derivation comment per row; the gate's own Python
suite pins the table.

#### C4. `frontend.frame4230_psnr`
Sequence after C1–C3: run
`--frame4230` capture → `tools/frame4230_gate.py --rendered … --reference …`
with `$JC_FRAME4230_REFERENCE` (oracle `oracle-sw-4230.ppm`). Iterate the
highest-error ROIs in order (water, terrain, sky/atmosphere, player silhouette,
props). Target the recorded oracle numbers: 16.3561 dB PSNR / 0.604380 SSIM /
19.6193 composition+sun.
Accept: gate PASS on this host, capture path documented in `docs/user-guide.md`.
If a residual remains, split it: close the entry only when the gate passes; a
residual becomes its own named entry with the ROI and the measured number.

#### C5. `minimap.tile_bake`
The guest 8×8 render-target bake is undecodable (M79 behind `[0xd4d3d8]`, no
M80 trace) — do not fabricate it. Replace the labelled "height ramp" with a
**world-data bake**, which is what the guest bake effectively renders:
* terrain height + slope shading from the assembled heightfield,
* roads from the `.rds` graph,
* water from the mask/coverage,
* building footprints from the assembled instances,
baked into the decoded 512-texel / 64 m-per-cell grid (origin −16384, span
32768) at camera-relative tile positions, deterministic hash.
Accept: headless bake hash stable across runs; icon/raster alignment unchanged
(25 icon types still placed at the decoded rect); a desktop capture of the
minimap compared against an oracle minimap crop within a recorded tolerance.
Residual, if any, is re-labelled as a bake-fidelity number, not "undecoded".

**Advance (W14.15, headless part done; desktop capture is the user-run
remainder).** `src/runtime/minimap_bake.{hpp,cpp}` now bakes the world data into
the decoded 512-texel / 64 m grid (origin −16384, span 32768) and the raster
stack's first layer is `world_data_bake` (the height-ramp stops remain only as
its terrain shading table). Sources and provenance per layer:

* terrain: decoded GlobalHeights heightfield; native 10-stop ramp + native
  slope shade `clamp(1 − 0.30·|∇h|, 0.55, 1)`;
* water: decoded 70 m level (or caller coverage/mask, carried verbatim);
  native 1 m band rule and native tint (70,105,160) at 0.85·coverage;
* roads: decoded `.rds` control-point polylines; native stroke
  (168,165,163 at 0.75 alpha);
* footprints: decoded `.blo` instance transforms; native yaw-rotated
  rectangle with caller half extents (176,168,152 at 0.90 alpha).
The camera-relative tile window (`jc_minimap_tile_window`) reuses the decoded
8×8 tiles of 4096 m (64 decoded texels per tile) centred on the camera and
clamped to the grid. The canonical hash is FNV-1a over the RGBA bytes and every
layer row; per-layer texel hashes are finalized row-major over a visited mask.
Verified: two bakes of the shipped heightfield + a shipped `jun<island>.rds`
produce the same hash and byte-identical RGBA (corpus bake hash
4204419379686482571, roads 4 texels, water 153345 texels); the corpus minimap
test still places all 25 icon types at the decoded rect. Recorded tolerance for
the desktop capture: capture the decoded minimap rect (0.874, 0.00995, 0.112,
0.16 of the viewport), resample both crops to the same rect, and require
per-channel MAE ≤ 24/255 and 95th-percentile per-channel error ≤ 48/255
against the oracle minimap crop of the same frame; the measured numbers and
the residual (a bake-fidelity number, never "undecoded") are recorded when
the capture runs. The capture itself is not claimed on this host (no display).

#### C6. `frontend.shader_pixels`
Build `godot/tests/shader_pixels.gd` + a `--shader-pixels` capture mode: render
each of the 17 shaders on a fixed quad/plane with fixed uniforms at 256×256,
save PNGs under `build/shader_pixels/`, and record per-shader 64-bit hashes in
the test output plus a coarse sanity assertion (non-black, expected dominant
channel for sky/water/emissive).
Accept: 17/17 render, hashes recorded in the commit message; entry closed as
"machine-verified on this host", with cross-GPU variance explicitly out of
scope.

#### C7. `frontend.menu_oracle_shots`
Build `tools/capture_frontend.gd` (page arg + deterministic navigation) and
`tools/frontend_oracle_compare.py` (image compare with per-page thresholds).
Generate the oracle shots with the jcause SW renderer (`remaster` frontend
screenshot path) into an external directory; record the command in the tool
docstring.
Accept: 9 pages captured; comparison report per page with a threshold; the
entry closes when the report exists and passes on this host (or narrows to the
failing pages with numbers).

**Advance (W14.17, tooling + both 9-page sets captured; the gate narrows to the
nine failing pages with numbers).** `tools/capture_frontend.gd` takes
`--page=` (the nine PAGE_ORDER pages) and `--output=`, builds the game's menu
tree with the bridge plan/art (the report prints `plan=decoded art=bridge` or
`fallback`), calls `show_page()` with selection 0 and saves `<page>.png` after
a fixed 4-frame warm-up. Under `--headless` it prints
`frontend capture: SKIP (headless display server (dummy renderer)) page=<page>`
and writes nothing; on this host the non-headless Godot run uses Metal
(Apple M1 Pro), so all 9 pages were captured for real (640x360 PNG; with
`JC_GAME_ROOT` set, a repeated main run is byte-identical, SHA-256
`cbfd76d6...`). `tools/frontend_oracle_compare.py`
decodes the oracle P6 PPM and the capture PNG with stdlib zlib/struct (shared
with `frame4230_gate.py`), reports per page MAE, nearest-rank p95 of the
per-pixel max-channel error and non-blank/distinct counters against
`PAGE_THRESHOLDS`, and its synthetic-image `--self-test` passes 10/10 checks.
The jcause remaster frontend viewer generated all 9 oracle PPMs (640x360,
external temp dir, never committed; a repeated main run is byte-identical,
SHA-256 `704171a4...`):
`<jcause-tree>/build-remaster/jc2026_viewer --frontend --headless --menu-config off --no-audio --menu-background off --menu-page <page> --menu-select 0 --window-size 640x360 --stop-after-frames 1 --screenshot <oracle-dir>/<page>.ppm --root "$JC_GAME_ROOT"`.
The comparison report (provisional C5-shape threshold MAE <= 24, p95 <= 48)
compares 9/9 pages and passes 0/9 with the decoded `frontend_pc.bl` plan and the
shipped art (`JC_GAME_ROOT` set):
main 65.5564/247, options 65.9096/247, saveload 65.5213/247,
missions 78.2912/246, general 64.8531/247, hud 65.0068/247,
video 63.9632/246, audio 64.4936/247, controls 67.3498/247 (MAE/p95).
Without `JC_GAME_ROOT` (the native fallback table) the same run measures
34.2692-55.7494 MAE and 97-197 p95, so the decoded bitmap-font/layout path is
the larger divergence. The gate stays open: the remaining work is front-end
visual parity (background/font/layout) until the pages pass the recorded
thresholds; thresholds are re-pinned only from measured parity, never to force
a pass.

**Closed (W14.17 follow-up).** The parity work is done: the static background is
contained and dimmed like the reference, the DXT3 font atlases decode in the
standard block order, glyphs are tinted from their alpha mask only, and Mission
Select is the reference native composition fed by the reference mission
catalog. All nine pages now pass the unchanged thresholds (MAE 4.2783-12.3064,
p95 16): main 9.3360, options 8.7720, saveload 8.8379, missions 4.2783,
general 9.5670, hud 10.3398, video 11.3280, audio 9.5471, controls 12.3064.
`frontend.menu_oracle_shots` moved to `docs/known-gaps-closed.txt`.

---

### Wave D — content coverage

#### D1. `world_mapping.fallback_scene`
Today: 158/201 fallback, 43 resolved; we resolve A1M25 where the reference
falls back, and A2M10 reports 45/44 queries/matches vs the reference 16/15.
Both divergences point at the same thing: our position extraction is broader
than the reference's. Work:
1. Diff the position sets: reference terrain rects come from objective markers,
   trigger centres, vehicle spawns and weapon positions only
   (`docs/jc2026-remaster.md` N2.5). Exclude whatever we add beyond that
   (likely nested-record positions).
2. Re-derive with the reference's exact rule and the ≥2-covered-positions
   acceptance; verify A1M25 falls back and A2M10 reports 15/16 @ 1.73 m.
3. Produce a per-mission scene report and compare against the reference's
   `--mission-list=verbose` totals (201 entries, 129 with objectives, 356
   objectives / 720 triggers / 109 vehicle spawns).
Accept: scene selection matches the reference for all 201 (or every mismatch is
listed with its cause); the fallback count changes and is re-pinned; the entry
closes with the new number in the reason column.

#### D2. `mission_vm.unhandled_tokens` (832 → documented floor)
Order by occurrence, decode the consumer in the reference first, then implement:
`CGroupSpawner` (2,723 roots), `CInfoMessage` (476), `CBookMark` (425),
`CItemPickup` (164), `CCreationMsg` (141), `CCheckPoint` (118),
`CUserInputObject` (121), `CGuiTimerWindow` (36), `CTrain`/`CTrainWagon` (23),
`CSplineAnimation` (5). Each class: field decode in `mission_reader` (with ids
and cites), a VM handler or a documented handled disposition, a coverage row, a
unit test, and a census delta.
Rules: never invent a consumer; producer-only events with no reference consumer
stay counted and are listed by name with that reason.
Accept: unhandled drops materially (target ≤ 300 overall, ≤ 20 in A1M1); every
remaining class has a named reason; the A1M1 ceiling is re-pinned deliberately.

#### D3. `mission_vm.blocked_missions` (78)
Breakdown: 64 `vm_no_objectives`, 11 `vm_failed`, 3 `vm_objectives_active`,
30 `vm_missing_tokens` (reasons overlap). Work:
1. Per-category completion: activities are not objective missions. Use their
   own decoded completion mechanics (safehouse capture, race finish, item
   pickup, checkpoint) once D2 lands; the reference itself never completes a
   zero-objective mission via `refresh_current` (`all_complete = !states_.empty()`),
   so the sweep definition must be per-category, not a faked objective.
2. The 11 `vm_failed` are exhaustive-walk artifacts (fail tokens fed by the
   walk). Add a walk mode that does not feed `gameover`/fail tokens unless the
   mission's own state machine asks for them.
3. Report playable per category and match the reference's 129-entry
   "has objectives" set as the target for story/activity entries.
Accept: playable count rises with each cause documented; the sweep prints a
per-category table; blocked entries still print exact `class:token` lists.

**Follow-up evidence (W14.20, activity completion).** The 15 blocked entries
are the reference's 15 objective-less activities (12 `*_airstrike_*.bl` plus
`SIDEMISSIONS`, `SIDEMISSIONDROPOFF` and `SIDEMISSIONHIJACKDROPOFFLOGIC`). No
activity-completion mechanic is decoded anywhere in the reference tree: its
mission runtime completes only a non-empty objective set (`refresh_current`,
`jcause/remaster/gameplay/mission.cpp:5991-6010`), the catalog classifies
activities by name and derives a completion-free object kind
(`mission_catalog.cpp:63-83`, `:84-96`), and `CSideMissionType`,
`CDropoffManager`, `CGarage`, `CNamedPointFinder` and `CItemDropHandler` are
all unhandled (`jcause/docs/asset-coverage.md:133,176,188,192,195`; side-mission/race
scripts undecoded per `jcause/remaster/README.md:5378,5425`). The sweep now
carries an `activity_complete` verdict gated on a decoded mechanic plus an
authored complete request (no fail request, no retained token, assembled
world); 0 of 123 activities qualify. The 14 retained tokens of the three
activities that have any come from already-decoded fields (`CTrigger` action
`0xF647677E`, `CTimerObject` fire `0x2B42CEE8`, `CTeleport` event
`0x52A130EB`) and stay counted by exact text. Gate stays open.

#### D4. `mission.level_hint_semantics`
`0x6b7d9fdd` (level) is consumed as a hint only. Sweep: correlate the value
across all 201 missions with scene/terrain/agent spawn heights; check the
reference consumer list (`mission.hpp:265`, `:659` mention it for agent spawn
points and particle resources). If it selects an editor layer or a spawn tier,
decode it and use it; if it is editor metadata, record the decision.
Accept: either a decoded meaning with a cite and a consumer, or a decision line.

#### D5. `navigation.interior_ceiling`
Evidence first: enumerate shipped missions whose objective/trigger positions
fall inside building footprints (interior worlds). If none of the 201 requires
interiors, record the decision and close. If some do, implement multi-level nav:
per-level `.spg` + portal/teleport links + the existing distance-trigger
mechanics, with a route test per level.
Accept: either the evidence list is empty (decision) or one interior mission
routes end-to-end.

**Evidence (W14.22, `tests/cpp/test_interior_nav.cpp`).** The opt-in corpus
case sweeps all 201 missions against every shipped instance. Positions are the
keyed `CObjective` markers and the `CTrigger`/`CDistanceTrigger`/`CTeleport`
positions. Each top-level `.blo` record and `.cgd` placement resolves its
`.lod` chain to a parsed `.rbm`; the RBMDL header bounds become an oriented box
under the instance transform. A position is `inside` when it falls in the
box's local X/Z/Y bounds, and is classified as `band` (within 2 m), `below` or
`above` otherwise. Records flatter than 1.5 m and boxes above 1000 m are
rejected. Corpus coverage: 871 parsed `.blo` scenes and 75,672 top-level
records give 42,027 footprints from 414 models, plus 36,285 `.cgd`
placements; 6,104 `.rbm` parse (67 fail) and 2,763 `.lod` parse (0 fail).

The list is **not empty**: of 1,130 objective/trigger positions, 150 are
inside a footprint, 9 are in the 2 m band, 4 are below and 18 are above
(roof/air) - 181 horizontal hits in 35 of 201 missions. The strongest named
hits are A1M2 17/30 (`kbui_002_fortress_prison_lod1.rbm`, safehouse garage),
A2M12 6/14 (`trainhangar_lod2.rbm`), A2M16 3/17 (`kbui_025_026_lab_lod1.rbm`),
A3M18 4/9 (`kbui_038_prsdntl_cliff_lod1.rbm`), A2M07 2/39 (`slu_b_house_c`),
A3M20 1/12 and A3M19 1/7. A3M15's 20/21 hits are aggregate `city_*` boxes and
are weaker evidence. Remaining missions with inside hits: A1M1 8, A1M3 2,
A1M4 4, A1M5 2, A2M06 1, A2M08 2, A2M09 4, A2M10 8, A2M11 6, A2M13 3,
A2M14 17, A3M17 4, EXTRACTION 3, MISSIONS 1, RMTR11 4, SAFEHOUSES 12, plus
the briefing variants A1M2BRIEFING 2, A1M3BRIEFING 2, A2M06BRIEFING 1,
A2M07BRIEFING 1, A2M08BRIEFING 1, A2M10BRIEFING 1, A2M11BRIEFING 2,
A2M13BRIEFING 1, A2M14BRIEFING 2, A3M15BRIEFING 1, A3M17BRIEFING 1.
The other 166 missions have no horizontal hit.

The `.spg` census agrees on multi-level interiors: of 179 graphs, three carry
more than one Y level (3 m gap, 5-node minimum): `SE_BR_Gorge.spg` 5 levels
y=199.1..333.5 (A2M07), `SE_VIL_PuebloMechanoLibra_part01.spg` 2 levels
y=178.0..218.1 and `me_urb_paradisomelledino.spg` 2 levels y=76.8..81.8.
Bundle-aware recount (W14.22 follow-up): `si_prisonfortress.spg` concatenates
three whole AI-GRAPH blobs, and the single-blob decoder rejected the payload,
so the first census never saw the prison's stacked floors. Decoding every
bundled blob gives 3,072 graphs in 765 files and four multi-level graphs; the
fourth is the prison main blob (523 nodes, y=71.1..84.9) whose floors sit at
the same XZ.

**Closing the ceiling (W14.22 follow-up).** Implemented in
`src/assets/ai_graph_reader.cpp`:
- `jc_parse_ai_graph_bundle` splits a bundled `.spg` payload at the AI-GRAPH
  magic and decodes every blob (the shipped prison file is 523 + 13 + 15
  nodes).
- `JcAiGraph::nearest_3d` snaps with a horizontal AND a vertical bound; the
  old XZ-only query returned an upper-floor node for 50 of A1M2's positions
  (floors are stacked within 1 m horizontally and up to 13 m vertically).
- `jc_partition_ai_graph_levels` splits the graph into walkable islands
  (edges within the 0.6 m capsule step) and keeps the steeper edges as
  cross-level stair/ramp links. It can also inject `CTeleport` portals
  (`JcAiPortal`): a teleport position links the levels near it because the
  mission payload carries a position only, no decoded source/destination
  pair (labelled native).
- `jc_plan_ai_graph_route` is the multi-level planner: deterministic
  Dijkstra over graph edges plus level links with 3D lengths, a (cost, node)
  priority order, and per-level legs. The distance trigger itself is already
  a 3D OBB and works on any level. The vehicle route planner stays a
  separate terrain-grid subsystem; the `.spg` is the shipped interior walk
  graph.

Route proof (`tests/cpp/test_interior_nav.cpp`, gate
`navigation.interior_ceiling`): A1M2's prison graph
(`si_prisonfortress.spg` blob 0, 523 nodes, 21 levels, 65 cross-level links)
routes a real `CAgentSpawnPoint` at (9793.4, 84.1, -13600.7) to a real keyed
`CObjective` `OBJECTIVE_M02_01_b` at (9796.6, 72.0, -13622.1): 34 nodes,
8 level legs, 7 links, 121.6 m, y=72.8..84.9. The plan hash
`0xca0f6aa3e2d8caf3` is identical on two runs, and the partition hash is
`0x7286541126fb805b`. The capsule's stacked-slab floor/ceiling case is pinned
in `tests/cpp/test_capsule_controller.cpp`. The gate is CLOSED.

#### D6. `terrain.regrounding_unproven`
Decide the rule from data: compare authored static-placement Y against terrain
height at building/road positions across several scenes; if authored Y is
consistently the ground contact, the rule is "keep authored" (prove with a
tolerance distribution); if it drifts, implement re-grounding with a switch and
a report. Either way the entry closes with the measured distribution.
Accept: test prints the per-scene Y residual histogram and pins the chosen rule.

---

### Wave E — media, platform, settings

#### E1. `fmv.webm_codec`
Verified locally: `ffmpeg` here has `libvpx`/`libvpx-vp9` and **no**
`libtheora`, and Godot 4.4 ships only `VideoStreamTheora`. Work:
1. Add a codec-free **frame-sequence backend**: `tools/convert_fmv.py
   --frames` decodes to `frames/%05d.jpg` at a documented size/fps + a manifest
   entry (`backend: "frames"`, frame count, per-frame hashes); `movie_layer.gd`
   gains a frame backend that maps the mission tick to a frame index and swaps
   an `ImageTexture` (preloaded window of N frames to bound memory).
2. Keep the Theora path when an encoder exists (`ffmpeg -encoders | grep
   theora`), documented as the preferred backend.
3. Audio stays as today (per-track WAV on the W10 buses).
4. Conversion: M01Intro 2470 frames / 82.4157 s, M01Outro 1563 / 52.1522 s,
   2997/100 fps, 5 tracks each — verify both convert and play.
Accept: frame backend plays in a desktop run with no codec warning; timing
helpers unchanged (`wall_start` still a tick-derived parameter); skip input ends
the movie through the existing `movie_finish` path.

#### E2. `fmv.playback_frontend_unverified`
Headless probe: with the frame backend, assert in a skip-guarded test that the
manifest parses, the tick→frame mapping is monotonic and clamped, the audio
tracks load as `AudioStreamWAV`, and the layer reports `playing` then
`finished` without touching mission state (the existing invariant test).
Accept: probe green; the remaining claim ("it looks right") stays user-run and
is stated as such in the closure evidence.

#### E3. `audio.frontend_unverified`
Headless probe with Godot's dummy audio driver: assert bus layout
(Master/SFX/Music/Dialogue), that a resolved bank clip starts a player on the
right bus, that `playback_position` advances while `playing`, that music
replacement retires the previous voice, and that a missing clip produces a
counted skip. Machine-verifies routing; audible parity stays user-run.
Accept: probe green; entry narrowed to the audible claim and then closed with
that evidence.

#### E4. `frontend.settings_values`
Decoded inputs: `frontend_pc.bl` has 3 `CGuiSpinner` (step/width/height) and 16
`CGuiRadioBtnGrp` (option lists); W11.2 already renders them with cycling
values. Work: build a settings model (page → item → type/range/default, decoded
where authored, native default otherwise), persist to `user://settings.cfg`
(never the install), apply what is wired today (HUD on/off, music/SFX volume,
LOD/shadow toggles), and label undecoded semantics per value.
Accept: round-trip persistence test; a fresh profile loads defaults; no write
outside `user://`; entry closed (value *semantics* stay labelled native where
the original is silent).

#### E5. `ci.cross_platform_unverified`
Push a branch and let the matrix run (Linux build + symbol check, Windows build
+ `.def` check, macOS extension smoke). Requires runners; no local substitute
beyond the linker-level checks already done.
Accept: three jobs green on the remote; the entry closes with the run URL.

---

## 3. Commit and verification protocol (per step, same as P0–P7)

Every step is one bounded subagent plus an orchestrator verify/commit:

1. subagent implements, runs build + its tests, reports numbers;
2. orchestrator: `cmake --build --preset debug`, `ctest --preset debug`,
   corpus run when the step touches mission content
   (`JC_GAME_ROOT=<install>/game`,
   full corpus ≈ 1450 s), `python3 tools/check_hygiene.py`,
   clang-format dry-run on changed C++ (direct binary:
   `/tmp/jg_cf/lib/python3.15/site-packages/clang_format/data/bin/clang-format`),
   Godot headless `--import` + `run_tests.gd` + smoke + `shader_library.gd`
   (17/17);
3. the same commit removes the gap line and adds the closed line — never a
   commit that leaves the allowlist partially closed;
4. `WORKLOG.md` entry with the before/after numbers and the deliberate hash-pin
   list.

Hash discipline: any pin update is listed explicitly in the commit message.
Simulation-affecting steps (B1, B2, D2, D3, D6) expect pin churn; presentation
steps (C, E) must not move a simulation hash — assert it.

---

## 4. Expected end state

| Class | entries | after |
|---|---|---|
| A — code-closable | 16 | closed |
| B — harness built, user run pending | 6 | 2–3 closed on this host (C4, C7 if the oracle render is produced), remainder open with a harness |
| C — decisions | 6 | closed by recorded decision |

Concrete targets:
* `known-gaps.txt` 28 → **≤ 6**;
* `mission_vm.unhandled_tokens` 832 → **≤ 300**, A1M1 ≤ 20;
* playable missions 123 → **≥ 160**, with the reference's 129-objective set as
  the hard floor;
* fallback worlds 158 → **reference parity** (expected to drop sharply once the
  position extraction matches);
* frame-4230 gate: FAIL (PSNR 9.95) → **PASS** at 16.3561 dB / 0.604380 SSIM /
  19.6193, with water coverage proven by 406 tiles / 26,432 triangles;
* all other gates stay green: ctest baseline grows, GDScript grows, shaders
  17/17, hygiene 0/0, exported symbols unchanged.

## 5. Risks and mitigations

| risk | mitigation |
|---|---|
| Case-insensitive matching (B1) moves many pins at once | land it alone, list every pin, re-run the full corpus census and diff the aggregate before/after |
| Relay state (B2) changes the checkpoint blob | v2 read path + record schema bump, both tested; old saves stay loadable |
| Water clipmap (C1) is real geometry work | acceptance is numeric (406/26,432 and 375/31,200) before any visual claim; keep the plane as a labelled fallback |
| Minimap bake (C5) cannot match an undecodable guest bake | define a measured tolerance, re-label the residual as fidelity, never claim decode |
| Token lowering (D2) can invent consumers | decode the reference consumer first; producer-only events stay counted with a named reason |
| PSNR (C4) may plateau below target | split the residual by ROI into its own named entries rather than editing the target |
| Decisions (A2/A3/A4/A5) could look like hiding reds | each decision cites evidence (paths searched, record ids) and lives in the closed registry with the decision reference |
