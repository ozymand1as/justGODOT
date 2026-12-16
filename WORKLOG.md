# justGODOT orchestration worklog

Audit trail of actions and decisions while implementing the plan in
`docs/implementation-plan.md`. Newest entries appended at the bottom.
Timestamps are local (macOS). Commit SHAs reference `main`.

Legend for provenance of decisions:
- **Plan**: dictated by `docs/implementation-plan.md` / `docs/decoding-reference.md`.
- **Judgment**: orchestrator decision to keep work safe, verifiable or auditable.

---

## 2026-12-16

### Setup
- Read `README.md`, `docs/implementation-plan.md`, `docs/decoding-reference.md`.
- Indexed all three into context-mode (README 5 chunks, docs 157 chunks).
- Confirmed toolchain: Godot `4.4.stable.mono.official.4c311cbee`
  (`/Applications/Godot_mono.app`), cmake 4.4.4, ninja 1.13.2, Apple clang 21,
  python 3.15, ffmpeg 9.0.2. No godot/clang-format/gdtoolkit on PATH initially.
- Original installation located read-only at
  `/Users/ozymand1as/Documents/Personal_projects/jcause/game/Archives`
  (`pc.tab` + `pc0..pc4.arc`, ~4.1 GiB). Not copied into repo.

### PR1 / M0 — project scaffold (complete, committed, pushed)
- **Decision (Judgment):** split PR1 into 3 parallel subagents with disjoint
  file ownership to cut main-context usage: C++ extension, Godot/GDScript,
  repo/CI/tooling.
- Subagents delivered: CMake + godot-cpp (pinned commit
  `714c9e2c...`, tag `godot-4.4-stable`) + Catch2 v3.7.1; `src/core` typed
  error/result + provenance; `src/extension` JCProbe + `just_godot_library_init`;
  Godot 4.4 project (`JCGameRoot`, `JCAssetManifest`, `JCDebugLog`), headless
  GDScript harness; `.gitignore`, style configs, `godot-version.txt`,
  `docs/toolchain.md`, `docs/development.md`, CI workflow, hygiene/staging tools,
  fixture policy.
- **Fix (Judgment):** `.gitignore` had bare `core` pattern that wrongly ignored
  `src/core/*`; anchored to `/core` + `/core.*`.
- **Fix (Judgment):** clang-format-18 reported 5 violations in 3 files; formatted
  `src/` + `tests/cpp/` and made the CI clang-format step blocking (removed
  `continue-on-error`), updated `docs/development.md`.
- **Verification:** `ctest --preset debug` 9/9 (incl. headless extension smoke),
  GDScript 21/21, `tools/check_hygiene.py` clean (43 files), clang-format-18 clean.
- **Commit** `80c960e` "feat: add justGODOT M0 project scaffold" (43 files).
  Remote set to `git@github.com:ozymand1as/justGODOT.git` (SSH; HTTPS had no
  credential). Pushed `main`.
- **Excluded from commit:** `src/archive/pc_tab_reader.*` left by a PR2 subagent
  that hit the free usage limit mid-task. Files were unwired (not in CMake),
  untested, with no SARC/archive companions. Kept untracked as WIP.

### PR2 / M1 — archive + Raw Property readers (in progress)
- **Blocker earlier:** PR2 subagent hit "Free usage limit reached"; only
  partial `pc_tab_reader.*` written. User switched providers; delegation resumed.
- **Decision (Judgment):** run PR2 as two sequential subagents to avoid CMake
  merge conflicts and keep verifiable checkpoints: (1) archive stack
  (pc.tab + ARC + SARC + asset store), then (2) Raw Property tree reader.
- Local corpus available for optional opt-in verification (not committed).

### PR2 step 1 — archive stack (complete, verified)
- Subagent finished `pc_tab_reader` (kept pre-existing partial, confirmed correct
  vs shipped bytes), added `sarc_reader`, `archive_reader`, `asset_store`,
  `jc_archive` static lib + `jc_archive_tests`, wired into CMake.
- **Decision (Judgment):** shipped `pc.tab` verified strictly ascending by id, so
  sorted order is enforced; `Sarc::parse_table` (header+table only) added so
  lookups stay off the multi-GB payload path (full corpus scan 230 s -> 3.5 s).
- **Judgment:** basename matching implemented bidirectionally (spec states one
  direction); documented as a superset. SARC name cap 4096 (sanity bound).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 28/28; opt-in
  corpus `JC_GAME_ROOT=.../jcause/game ctest -R corpus` passed — 7,000 records,
  3,309 SARCs (pc0 350 / pc1 714 / pc2 970 / pc3 1050 / pc4 225), 199,902
  entries, zero structural failures, in 3.5 s. Base CI self-skips corpus.
- **Fix (Judgment):** 10 files lacked trailing newlines (hygiene warnings);
  appended. Hygiene now 0 errors / 0 warnings; clang-format-18 clean.
- Next: PR2 step 2 — Raw Property tree reader.

### PR2 step 2 — Raw Property tree reader (complete, verified)
- Subagent added `src/archive/raw_property_reader.*` to `jc_archive` + 14 Catch2
  cases; wired CMake (one source line + test discovery).
- **Judgment (grammar):** types 1/2/4/5 repeat `element_count` elements; variant
  type id is u8 (cross-checked against ../jcause docs read-only, no code copied).
- **Judgment (unknowns):** unknown section/variant type ids have undecodable
  payload length, so they are rejected with `unsupported` + raw value/offset
  rather than guessed. Raw retention honored: tag/name bytes exact, hash ids
  numeric-only, type-0 no-value retained, exact offsets/sizes, f32 bits preserved.
- **Judgment (recursion):** "recursion limit 64" implemented as max depth 64
  (root depth 0; 65 nodes/leaf depth 64 accepted, 66/depth 65 rejected). Flagged
  for later confirmation against original decoder if it matters.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 42/42; hygiene
  0/0 (58 files); clang-format-18 clean.
- PR2 / M1 complete: archive stack + Raw Property. Next: PR3 / M2 textures.

### PR3 step 1 — texture decoder core (complete, verified)
- Subagent added `src/assets/texture_decoder.*` (`jc_assets` lib) + 27 Catch2
  cases; DDS (DXT1/3/5 + uncompressed A8R8G8B8/X8R8G8B8/L8/A8L8/R5G6B5/
  A1R5G5B5/A4R4G4B4/BGR24/BGRA32/palette8), BMP, TGA. Magic dispatch
  `jc_decode_image`. Pure C++, no Godot. sRGB/linear left as explicit open
  choice (no gamma applied).
- **Judgment (565):** task text mis-stated the B formula; docs §4.1 + standard
  565 are R5/B5 `(v<<3)|(v>>2)`, G6 `(v<<2)|(v>>4)`. Implemented/pinned per
  standard (`0x8408 -> 132,130,66`).
- **FLAG — DXT3 discrepancy (open):** ../jcause `texture.cpp::decode_dxt3_block`
  reads color @+8 / indices @+12 / alpha nibbles @0-7 (DXT5-style layout), NOT
  standard DXT3. Subagent implemented STANDARD DXT3 per docs §4.1 (the spec).
  If the corpus gate compares against jcause-derived hashes, DXT3 output will
  differ. Resolve at corpus-gate time with native evidence; do not silently fit.
- **Image enumeration (open):** §1.2 SARC payload-name census lists no
  .dds/.bmp/.tga, so the 20,719 images are NOT found by SARC name extension.
  Upstream evidence says magic/header scan of the ARC stream + loose tree.
  Confirm at corpus-gate time (ARC/SARC walk + magic scan).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 69/69; hygiene
  0/0 (61 files, after fixing 3 trailing newlines); clang-format-18 clean.
- Next: PR3 step 2 — corpus gate (enumerate + decode 20,719 images) + Godot
  ImageTexture conversion + StandardMaterial + missing-texture diagnostic.
