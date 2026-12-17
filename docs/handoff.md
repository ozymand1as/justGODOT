# Handoff — decisions / pain points needing a human call

These are the open items that block (or cap fidelity of) the remaining
`docs/next-steps.md` work. Each has the question, the evidence, the options, and
what is blocked until it is resolved. Resolve any subset; I'll pick up the rest.

Provenance labels used below follow plan §1.3: `decoded` / `oracle-measured` /
`native` / `fallback` / `unknown`.

---

## D1. Terrain collision height model  (BLOCKS step 4 terrain collision)

**Question:** what height resolution does the runtime terrain *collision* heightfield
use — `byte` or `u16`?

**Evidence (conflicting):**
- `docs/decoding-reference.md` §5.1 states "runtime collision/cache is **byte**".
- M72 source slots default to `kDrawnU16` (the *drawn* terrain is 16-bit).
- `kGuestByte` exists in the schema but is **unwired** (no consumer today).
- The plan's step 4 also needs (a) a `scene_origin` for the §7.7 Jolt offset rule —
  the world assembler does not provide one yet — and (b) the MOPP one-leaf-flatten
  decision.

**Options:**
- (a) Collision heightfield samples **byte** heights (§5.1 literal). 8-bit height
  resolution; may band on steep terrain.
- (b) Collision heightfield samples **u16** (matches drawn terrain, higher fidelity,
  but contradicts the §5.1 "collision is byte" note — that note may refer to a
  *cache*, not the source).
- (c) Resample the analytic surface 2× to 32 m nodes (the plan's stated target) and
  store the resampled grid as byte or u16 — the resolution choice is the same as
  (a)/(b).

**Blocked until resolved:** terrain heightfield collision; consequently player/vehicle
ground contact against real terrain (today only synthetic/static-box collision is
tested). Ragdoll + PFX child-shape work also sits behind this.

---

## D2. Vehicle route evidence  (CAPS step 8 vehicles)

**Question:** is there original route / patrol data to verify a native route planner
against, or should the planner be built native-only with verification deferred?

**Evidence:**
- Step 8 says "**route evidence first**" and "**never call the native route an
  original patrol graph**".
- The road graph source (`.rds`, decoded, 90 distinct) exists.
- I have not located decoded original *patrol/route* graphs in the repo.

**Options:**
- (a) You point me at original route/patrol evidence (file(s) or a capture) → I build
  the native 10 m A* planner (heightfield + inflated OBBs, `.rds` road graph, retry
  tiers) and verify it reproduces the original routes (oracle-measured).
- (b) No evidence available → I build the native A* planner as `native`-labelled and
  mark "matches original patrol routes" as an open fidelity target (not claimed
  decoded).

**Blocked until resolved:** the *verification* half of step 8. The planner itself,
the native RPM/clutch model from `.pfx` curves, and the Jolt `VehicleConstraint`
backend can proceed under (b) with the verification caveat.

---

## D3. COM sign convention  (physics, minor — already test-pinned)

**Question:** literal vs "natural" reading of the COM offset sign (sign of C).

**Evidence:** Part 3 says "COM sign convention is open (literal vs 'natural' reading
differ by sign of C — pinned by tests, one-line fix documented)."

**Options:** (a) keep the current literal reading (test-pinned), (b) switch to the
natural reading (one-line fix, test updated). Not a hard blocker — current behaviour
is pinned + documented.

---

## D4. Water plane-gate sign  (step 9 buoyancy, minor)

**Question:** is the submersion plane gate `water_level > AABB.min.y + 0.15` (stricter,
currently implemented, literal reading of "expansion 0.1 + margin 0.05") or
`water_level > AABB.min.y - 0.15` (outward expansion)?

**Evidence:** step 9 text "plane gate strict `water_level > transformed_AABB.min.y`
(+0.15 expansion)". I implemented the stricter literal reading; the header documents
the outward-expansion alternative as a one-line change.

**Options:** (a) keep strict literal, (b) switch to outward expansion. Not a hard
blocker — both are documented.

---

## D5. Delayed-checkpoint delay  (step 11, minor)

**Question:** the `delayed_delay_ticks` knob is a labelled native policy (default 0 =
identity). Is there a decoded value?

**Options:** (a) leave default 0 (native stand-in), (b) provide a decoded delay.
Not a blocker.

---

## Not blocked — proceeding regardless

- **Step 10 FMV:** FFmpeg 9.0.2 decodes `.bik` (binkvideo + binkaudio_dct). All 46
  original `.bik` present under `PC/FMV/`. `M01Intro.bik` = 29.97 fps + 5 audio
  tracks; `M01Outro.bik` = 29.97 fps + 5 tracks. I will build the offline conversion
  (per-track WAV + video + metadata manifest) and the playback seam. Playback is
  frontend-verified (you run it), per your note.
- **Step 12 render parity:** shader translation + frame-4230 gates built; pixel/ROI
  acceptance verified in the frontend (you run it), since headless has no display.
- **Step 4 PFX child shapes / ragdoll, step 8 planner+RPM+VehicleConstraint:** proceed
  under the caveats above.
---

# Resolution (educated, principle-guided)

Principles applied: **(a)** precision vs speed = balanced (mixed precision, or the faster option if measured error < 0.3 m in scaled units); **(b)** unknown values dug out of the original `jcause/` source project + `docs/decoding-reference.md` (the oracle); **(c)** human-based evaluation = if the difference is subpixel at HD, choose the fastest/most stable option, else match the oracle.

## D1. Terrain collision height model -> MIXED PRECISION (byte collision + u16 drawn)
- **Decision:** byte collision heightfield + u16 drawn overlay.
- **Why (a+b+c):** the original is itself mixed precision — decoding-reference §5.1: "Runtime collision/cache is **byte**; the drawn/streamed overlay is **u16** (M71 captured overlay evidence)". That is exactly principle (a)'s balanced option AND it matches the oracle. Byte collision is faster (less memory); u16 drawn keeps render precision.
- **Heightfield shape:** procedural **144x144 @ 4 m**. Jolt offset = `terrain.origin - scene_origin` including `-scene_origin.y` (§1007). Analytic surface resampled **2x to 32 m nodes** (4x rejected by ragdoll-settling evidence).
- **scene_origin:** derived from the terrain data, NOT guessed — map raster + heightfield share origin/span `(-16384, 32768 m)`, one texel per 64 m cell (§826); `HeightFieldShape` offset = `terrain.origin - source_origin` on X/Z.
- If a later measurement shows the byte-collision error vs the analytic surface exceeds 0.3 m, that is the oracle's own error — I match it rather than deviate.
- **Unblocks:** terrain heightfield collision (byte), player/vehicle ground contact; ragdoll + PFX child-shape work proceeds.

## D2. Vehicle route evidence -> the planner EXISTS in the original code; PORT it
- **Decision:** port the native route planner from the original source `jcause/remaster/src/viewer/route_planner.{hpp,cpp}` and verify against its tests (`route_planner_tests.cpp`, 45 checks).
- It is **native A\*** (NOT the original patrol graph — per the plan, "never call the native route an original patrol graph"): 10 m grid over the decoded 512x512 heightfield + inflated static OBBs; 400k cells, 6 km max range, 36 m start/goal margin (§1113); road graph from `.rds`.
- **Why (b):** the planner exists in the original code — I found it, so I port it and verify against its tests (oracle-measured). Nothing to guess or defer.
- **Unblocks:** step 8 route planner (native A*), verified against the original's tests.

## D3. COM sign convention -> shape offset -c, render shift +c (DECODED)
- **Decision:** shape offset = `-c`, render shift = `+c`, where `c = decoded_com - mesh_local_centre`; `OffsetCenterOfMassShape(-shapeCOM)`.
- **Why (b):** §1005 states it verbatim: "shape offset is `-c` where `c = decoded_com - mesh_local_centre`; the rendered mesh shifts by `+c`". Not ambiguous. The Part-3 "literal vs natural" worry is settled by §1005. Match the oracle.

## D4. Water plane-gate sign -> OUTWARD expansion (min.y - 0.15)
- **Decision:** `water_level > AABB.min.y - 0.15`.
- **Why (b+c):** "expansion" of an AABB means expanding it **outward**, which lowers `min.y` (decoded doc: "expansion 0.1 + margin 0.05" = 0.15). The strict `min.y + 0.15` reading currently in `buoyancy.cpp` flips to outward. The 0.3 m spread between the two readings is small and likely subpixel at HD, but "expansion" reads outward; if oracle measurement shows a body floating/sinking wrongly, revisit.
- **Minor:** one-line change in the buoyancy plane gate; re-run the buoyancy tests.

## D5. Delayed-checkpoint delay -> keep native default (0)
- **Decision:** keep `delayed_delay_ticks` as a labelled native stand-in (default 0 = identity).
- **Why (b):** no decoded delay value exists in the original code or docs (the dig returned nothing). Keep the native default; set it if a decoded value surfaces.

---

**Bottom line:** no decision is left blocked. D1 = mixed precision (byte collision + u16 drawn); D2 = port the existing native route planner; D3 = shape offset -c / render shift +c; D4 = outward expansion; D5 = native default.
Implementation order: finish step 10 (FMV — already unblocked), then step 4 terrain collision (D1), step 8 vehicles (D2), step 12 render parity, applying D3/D4/D5 inline.
