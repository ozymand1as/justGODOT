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

### PR3 step 2a — texture corpus gate (complete, verified, reproducible)
- Subagent added `tests/cpp/test_texture_corpus.cpp` (opt-in `[corpus]`,
  self-skips without JC_GAME_ROOT) + `jc_texture_corpus_tests` exe.
- **Q1 ANSWER — image enumeration (verified 3 ways):** images live in TWO
  places: (1) top-level non-SARC pc.tab records (3,691) → 1,209 DDS + 63 BMP +
  9 TGA, findable only by magic at offset 0; (2) SARC entries → 19,438 `*.dds`,
  every payload magic-confirmed. 0 extension↔magic mismatches across all 199,902
  entries. Raw magic scan of the 4.06 GiB stream: exactly 20,647 valid `DDS `
  headers, all inside pc.tab records, 0 orphan/embedded. Loose game/ tree: 0
  images. §1.2 census omission of `.dds` is a doc gap (distinct-name counts).
- **Q2 ANSWER — DXT3 (false alarm, resolved):** re-reading ../jcause
  `texture.cpp::decode_dxt3_block` shows alpha nibbles @0-7 (×17, low first),
  color @+8, indices @+12, four-colour palette — that IS standard DXT3. The
  earlier "DXT5-style" flag was a misread (shared colour-block code path, which
  is standard for all DXTn). Standard layout kept; nothing switched. 1,934/1,934
  DXT3 decode clean; nibble histogram bimodal (0x0=35.9%, 0xF=30.2%) = genuine
  explicit-4-bit-alpha cutout art.
- **Corpus counts vs reference: ALL EXACT.** 20,719 total; 20,647/63/9 DDS/BMP/
  TGA; DXT1 11,102 (4 cube), DXT5 7,536, DXT3 1,934, A8R8G8B8 37, R5G6B5 17,
  BGR24 16, palette8 4, A4R4G4B4 1; decoded bytes 14,636,185,620 exact; both
  sample mip-0 hashes match (id 9760, forest_bushleaf_03.dds).
- **Verification:** orchestrator re-ran `ctest --preset debug` 70/70 (corpus
  self-skips 0.01 s) AND the opt-in gate directly: 14,030 assertions, all pass
  (~219 s debug, bounded memory, read-only). Hygiene 0/0 (64 files);
  clang-format clean.
- Caveat noted: 55 SARC containers carry 4-15 trailing bytes after the entry
  table zero-pad word; both parsers stop at the zero word (inert, unrelated).

### PR3 step 2b — Godot material foundation (complete, verified)
- Subagent added `godot/scripts/texture_material.gd` (JCTextureMaterial, static)
  + `godot/tests/test_texture_material.gd` (6 cases) + registered in
  `run_tests.gd`. Pure GDScript, headless-safe, no C++/extension dependency.
- API: `image_from_rgba8` (FORMAT_RGBA8, null on bad dims/size), `texture_from_image`
  (null-safe), `basic_material` (StandardMaterial3D, `provenance=native` meta,
  albedo_texture; no PBR — original shader translation is plan §5.4, later),
  `missing_texture` (8×8 magenta/black checker, diagnostic-only per §4.3),
  `mip_chain_length`.
- **Judgment/caveat:** Godot 4.4 `Image.create_from_data` cannot ingest a
  decoder-built mip chain, so `mipmaps>1` regenerates via `generate_mipmaps()`
  (engine filter, approximation). The later C++→Godot bridge decides whether to
  upload decoded chains itself. Documented in the module contract.
- **Verification (orchestrator re-ran):** Godot headless 27/27 (21 + 6 new);
  hygiene 0/0; clang-format clean.
- PR3 / M2 essentially complete: decoder core + corpus gate (all-exact) + Godot
  material foundation. Remaining M2 item "small model displays with original
  diffuse texture" needs RBMDL → lands with PR4 / M3. Next: PR4 / M3.

### PR4 / M3 step 1 — RBMDL geometry reader (complete, verified)
- Subagent added `src/assets/rbm_model_reader.*` (jc_assets) + 33 Catch2 cases
  (1,610-line test file); wired CMake (source + test only).
- API: `jc_parse_rbm(bytes, source, options)` with `RbmParseOptions{
  allow_skinned_bind_pose }`; `jc_rbm_signed_volume`; family-disposition table.
  Typed `RbmModel`/`RbmMaterial` with exact source ranges/provenance. Little-
  endian, caps before allocation, unknown fields preserved raw.
- **Disposition:** all 18 material families dispositioned; every decodable
  family implemented (GenericInterleaved24, Soa12, Soa16 ±legacy, BumpBasis32/36,
  FacadeVertexColors28, VegetationTex1 float/legacy, VegetationDetail44 ±legacy,
  FoliageBillboard40, EmissiveAlpha20, Halo20, LegacyBump32/36, Skinned opt-in).
  Deferred subfields (second UV@36, foliage card words, skinned tangents, tails,
  unknown_11) preserved raw, never coerced.
- **Winding/coords (§2.4):** source-local Y-up metres, source indices preserved,
  no axis/unit conversion; signed volume exposed for the later loader to
  normalise closed meshes / skip open sheets.
- **Corpus (scratch tool, not committed): EXACT match** — 93,292 `.rbm` entries,
  92,761 parsed default, 531 `*Skinned*`/67 names rejected (all 531 parse with
  opt-in), 0 other failures/magic mismatch, 6,171 distinct names. Matches
  docs §2.1 baseline exactly.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 103/103;
  subagent also ran ASan+UBSan (33/33, 1,133 assertions, zero errors); hygiene
  0/0 (67 files, after fixing 1 trailing newline); clang-format-18 clean.
- Caveats: constants[16]/opacity preserved (finite-checked) not validated against
  the 12×1.0+4×0.0 invariant (more permissive; identical corpus counts); legacy
  SoA16 colour decoded (R,G,B)/255 AND raw word preserved (documented superset).
- Next: M3 step 2 — `.lod` + `.blo` readers; then step 3 Godot mesh builder /
  first beach frame.

### PR4 / M3 step 2 — `.lod` + `.blo` (+`.cgd`) readers (complete, verified)
- Subagent added `src/assets/lod_reader.*`, `blo_reader.*` (`.cgd` folded into
  blo_reader as `jc_parse_cgd`/`CgdFile` — judgment: small placement descriptor
  sharing `.lod`-reference/row-major-transform concepts; not terrain/primary
  container) + 44 tests (17 `.lod`, 25 `.blo`/`.cgd`, 2 corpus gates).
- API: `jc_parse_lod` (LodFile/LodLevel, LF/CRLF/NUL-pad, placeholder, file-level
  trailing float preserved RAW — meaning unknown; `jc_lod_resolved_levels`
  callback helper stays asset-free); `jc_parse_blo` (BloFile/BloRecord: marker +
  header discovery, row-major basis[9]+translation[3] raw — no transpose/axis
  conversion, nested records reported but NEVER composed, unclassified markers
  excluded by default yet preserved raw, damageable retention only for class
  0xef911d14 with all 7 §2.5 ids, malformed retention abandons without failing
  the scene); `jc_parse_cgd` (under-specified header/tail preserved raw).
- **Corpus (opt-in, orchestrator re-ran, reproducible):** `.lod` 2,763 distinct
  names (54,612 raw entries) all parse, 0 failures; `.blo` 1,232 distinct (2,466
  raw): 893 instance-container headers → 871 parse (75,672 top-level + 6,604
  nested records, 11,796 damageable retentions, 0 false positives), 1,347 size-0
  stubs, 226 variant chunks, 22 logic/GUI `.blo` with no transform markers
  (valid, classified separately so the zero-failure assertion stays honest).
  Both gates pass (~55 s each).
- **Judgment notes:** `.lod` trailing float is file-level (shipped data: exactly
  one, always last) — modeled as `LodFile::trailing_value`, not per-level.
  Composition/flags/tagged-tree grammar remain undecoded (§2.5 open items) —
  raw preserved. `.cgd` corpus (881) not gated (scope was `.lod`/`.blo`).
- **Verification:** `ctest --preset debug` 147/147; hygiene 0/0 (73 files, after
  fixing 6 trailing newlines); clang-format clean. `jc_assets_tests` now links
  `jc_archive` (additive) for corpus reads.
- Next: M3 step 3 — Godot mesh builder (RBMDL → ArrayMesh) + material assignment.

### PR4 / M3 step 3 — C++→Godot mesh bridge (complete, verified)
- Subagent added `src/extension/mesh_bridge.*` (pure planning seam
  `jc_rbm_plan_mesh`/`jc_rbm_surface_indices`/`RbmSurfaceWinding` + godot-cpp
  `JCMeshBridge`), registered it, linked `jc_assets` into `just_godot`, extended
  the headless extension smoke + 7 Catch2 seam cases. Parser untouched; bridge
  is the only layer creating Godot resources (plan §5.1).
- **API:** `JCMeshBridge.build_from_rbm_bytes(bytes, allow_skinned:=false) ->
  Dictionary {mesh, materials[], skinned, surface_count, disposition,
  provenance, error{}}`. Static/stateless; parse failure → null mesh +
  structured error, never a crash. One descriptor per material (name, family,
  4 preserved texture slots, constants[16], opacity, primitive, provenance
  native, counts, surface_index, built, winding, skip_reason, skinned, material).
- **Winding (§2.4/§5.1):** per-material signed volume; positive preserved,
  negative swaps last two indices per triangle (never global), |vol|≤1e-6 m³
  skipped with reason. Skinned materials pass through untouched (opposite
  convention, M5 concern). Source-local Y-up metres preserved.
- **Layout:** positions/normals PackedVector3Array (normals decoded or COLOR0
  basis for bump families), tangents only bump families, UV PackedVector2Array
  (UV2 empty — second UV deferred/raw), colors PackedColorArray from BGRA, skin
  as ARRAY_BONES/WEIGHTS (4 bones, normalized) only when allow_skinned.
- **Materials:** basic StandardMaterial3D (white albedo, alpha from opacity,
  TRANSPARENCY_ALPHA when <1), provenance native; NO texture images loaded yet;
  ShaderMaterial translation stays §5.4 (later).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 154/154
  (subagent also ran release preset 154/154); extension_smoke (#154) exercises
  cube/reversed/open-sheet/skinned/bump/invalid headless; hygiene 0/0 (76
  files); clang-format clean.
- Caveats: Godot stores normals/tangents as quantized octahedron dirs (readback
  is normalized decoded normal; engine-inherent); constants[16] preserved in
  descriptors but not mapped to material (no established shader semantics);
  texture-slot names carried, not resolved (later import step).
- Next: M3 remaining — terrain reader + first beach frame (M4 overlap), or
  texture-resolution import path. Decide at next step.

### M4 step 1 — terrain heightfield reader (complete, verified)
- Subagent added `src/assets/terrain_reader.*` (jc_assets) + 19 Catch2 cases.
  GlobalHeights heightfield ONLY (no GlobalTerrainData textures / Terrain_PC /
  MOPP yet).
- API: `jc_parse_global_heights` (record 672811098, 512×512 LE u16, exact
  524,288 B, origin (−16384,−16384), 64 m cells, row-major, lossless); scale
  helpers (`jc_terrain_scale_sample`, `jc_terrain_guest_byte_cache` 262144/
  262144 exact, `jc_terrain_guest_getter` byte*7.0000005); `TerrainSourceSelector`
  (independent slots Drawn/Ground/Physics/Planner/Cache, all default kDrawnU16);
  bilinear `jc_terrain_sample_bilinear` + `jc_terrain_cell_triangle`
  (a-b-c if fx+fz<=1 else b-d-c) + `jc_terrain_patch_indices`; 4 m cache
  (`jc_terrain_cache_cell` key/cell/index, encode/decode 0x808 block round-trip,
  `jc_terrain_cache_value_to_world`, `jc_terrain_guest_fallback_quantize`
  world*65535/1785 truncation, bound 0.027237 m); `jc_terrain_runtime_shape`
  (144×144 @ 4 m, extent 572×1785×572).
- **Judgment (scale models, never merged):** three separate named constants —
  kDrawnU16 `1785/65535` (production default, decoded), kReworkU16 `7/256`
  (rework alternative, native), kGuestByte `7.0000005` (guest, native/A-B,
  unwired). Tests pin all three at 255/256/4660/65535 so they cannot converge.
  Authored-Y-is-u16-fitted evidence (−0.452 m vs +2.477 m, n=17) documented as
  the reason the default stays kDrawnU16.
- **Corpus (opt-in, read-only):** record 672811098 found, payload exactly
  524,288 B, parses zero failures. Sampled kDrawnU16: (0,0) u16=1423→38.76 m,
  (256,256) u16=5304→144.47 m, (511,511) u16=1321→35.98 m; bilinear (0,0)=
  144.467 m (exact node match at (256,256), consistent).
- Caveats: bilinear rejects worlds outside node span [−16384,16320] (docs do not
  define the final 64 m ring; guest &511 wrap exposed separately, not merged);
  cache-cell helper rejects (not wraps) out-of-island/non-finite; cache block
  header preserved verbatim (contents undocumented).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 173/173; hygiene
  0/0 (79 files, after fixing 3 trailing newlines); clang-format clean.
- Next: M4 step 2 — GlobalTerrainData chunk textures + material descriptors
  (RLE layer mapping), then terrain mesh construction in Godot.

### M4 step 2 — drawn-terrain mesh bridge (complete, verified)
- Subagent added `src/extension/terrain_bridge.*` (pure plan seam
  `jc_terrain_plan_patch`/`TerrainPatchPlan` + godot-cpp `JCTerrainBridge`),
  registered it, + 9 seam Catch2 cases, extended headless smoke. Builds on the
  finished heightfield reader; drawn/collision share ONE triangle plan (§5.3).
- **Pure seam:** `jc_terrain_plan_patch(field, origin_x/z, w, h, slot)` ->
  `TerrainPatchPlan` (world positions Y-up metres, per-cell indices verbatim
  from `jc_terrain_patch_indices` on the shared b-c diagonal, normals,
  chunk-relative UV, counts, grid+scale provenance). Exposed for M8 Jolt to
  consume the same plan. Validates before allocating.
- **Godot API:** `JCTerrainBridge.build_patch_from_heightfield_bytes(bytes,
  origin_x, origin_z, size, source_slot_name:="drawn") -> Dictionary {mesh,
  plan, disposition, material_provenance, error}`. origin in world metres on the
  64 m grid (reject out-of-span/non-finite, never wrap); size = cells/side ->
  (size+1)² verts, size²·2 tris. Failure -> null mesh + structured error.
- **Judgment:** custom ArrayMesh (NOT ArrayTerrain) so drawn triangles match
  collision by construction. Normals area-weighted oriented UPWARD (decoded
  winding is CW-from-above in RH Y-up) + CULL_DISABLED so the patch is visible
  from above without altering decoded indices — preserves exact drawn/collision
  agreement; flagged to revisit if M5+ world-loader imposes a winding convention.
  Scale via selector model (default kDrawnU16 sample*1785/65535); models kept
  separate (test pins drawn≠rework≠guest). Basic placeholder StandardMaterial3D,
  provenance native; NO ground textures invented (GlobalTerrainData later).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 182/182;
  extension_smoke passed; hygiene 0/0 (82 files); clang-format clean. Subagent
  added a 300-frame `_process` watchdog to smoke.gd so a runtime error can't hang
  headless CI.
- Caveats: `surface_get_arrays` returns positional Array not Dictionary (smoke
  indexes accordingly); normals assume non-degenerate regular grid (parser
  guarantees cell_size=64); Godot auto-fills tangent slot (harmless).
- Next: M4 step 3 — GlobalTerrainData chunk textures + material descriptors
  (RLE layer mapping), then world streaming / first beach frame.

### M4 step 3 — GlobalTerrainData chunk reader (complete, verified)
- Subagent added `src/assets/terrain_chunk_reader.*` (jc_assets, sibling to
  terrain_reader) + 19 Catch2 cases + opt-in corpus gate.
- API: `jc_parse_terrain_chunk_table` (record 1335310099, 186,218,496 B, 64×64
  chunks of 512 m, u32[4096] table @0x8000, bounds/monotonic/range validation);
  `jc_parse_terrain_material_descriptor` (1,284 B: rows[128]/pairs[256]/
  rle_length/rle/colour[256]/lut_index[256]); `jc_terrain_expand_material_rle`
  -> 128×128 layer grid (raw id mask 0x1f + §5.3 32-value LUT, clamp 0..7);
  COLOR3.x=clamp(colour+64,128,255)/255, COLOR4=63·neighbour count, layer->BGRA
  channel map; chunk exposes base DXT1 (8,192 B) + normal DXT5 (16,384 B) spans
  (no DXT decode here — texture_decoder's job).
- **Judgment (unknowns):** under-specified geometry/tail preserved as raw spans.
  Base-texture locator scans for the constant-alpha DXT5 window; empirically the
  documented position (base at descriptor end) holds for ALL 4096 shipped chunks,
  so shipped records resolve with zero scanning. LightCodebook absent -> zero LUT
  addend labelled `fallback`, colour = base grid. 0x4000..0x8000 float table not
  interpreted (raw/unknown).
- **Corpus (opt-in, orchestrator re-ran, reproducible):** chunk 316 (col 60,
  row 4): base offset 0x00D10869 (pc0 0x00D24869), normal 0x00D12869, rle_length
  4965, FNV base 0x9fbcec45c84ba0ee / normal 0x1603097f4903c424, decoded base
  DXT1 mean (89.7615,86.8045,68.7975) — ALL match reference exactly.
- Caveats: pair locator is structural (a record with geometry containing that
  pattern could false-positive; bounded scan, shipped unaffected); descriptor
  error offsets chunk-relative; tail (height data) exposed raw, split unresolved.
- **Verification:** `ctest --preset debug` 201/201; hygiene 0/0 (85 files);
  clang-format clean.
- **Process note:** terrain bridge (M4 step 2) and GlobalTerrainData (step 3)
  were built by parallel subagents that both edited the shared CMakeLists; split
  into two clean commits (4b832ef, 207a66d) by staging disjoint CMake hunks.
  Lesson: commit between subagents that share build files.
- Next: M4 remaining — world/chunk streaming (async worker pool, chunk state
  machine, eviction, determinism) and/or first beach frame assembly (camera §5.11,
  instances, capture comparison). Both are Godot-runtime/rendering heavy.

### Decision — defer M4 rendering capstone, continue verified data layer
- **Judgment:** M4's remaining work (world/chunk streaming + first beach frame +
  capture comparison vs frame 4230) is Godot-runtime/rendering heavy and cannot
  be verified headlessly to the plan's evidence bar (PPM/ROI gates, §10.1). All
  its DATA dependencies are now built and verified (heightfield, terrain mesh
  bridge, GlobalTerrainData, RBMDL, lod/blo, mesh bridge, textures). Rather than
  delegate a large, low-verifiability rendering task, continue the verified
  cadence with M5's data layer and return to the rendering capstone as a
  dedicated effort (needs: texture-resolution bridge, scene assembly, effective
  camera §5.11, chunk streaming, capture harness). Flagged for user redirect.

### M5 step 1 — SKL v1 + ANIM v2 readers (complete, verified)
- Subagent added `src/assets/skeleton_reader.*` + `anim_reader.*` (jc_assets)
  + 33 Catch2 cases (12 SKL, 21 ANIM) + opt-in corpus gates.
- **SKL v1:** magic/version/bone_count validation; parent must be -1 or reference
  an EARLIER bone; bind translation + **inverse-bind matrix[16] preserved** (old
  native parser discarded them; §13.1 requires keeping decoded data; row/col
  major not established so order preserved, not guessed). Bone names exposed for
  later name-based skin remap. `jc_parse_skeleton`, `jc_skeleton_find_bone`.
- **ANIM v2:** full IEEE-754 binary16<->binary32 converter (`jc_f16_to_f32`/
  `jc_f32_to_f16`, RNE, subnormals/inf/NaN, all 65,536 halves round-trip);
  rotation (10 B) + translation (8 B) keys, u16 zero separators, stable-sorted
  channels, duration; `unknown_08` preserved bit-for-bit (never interpreted).
  `jc_parse_anim_clip`. Tests caught 2 real f16 bugs during development.
- **Corpus (opt-in, orchestrator re-ran, reproducible):** rico_pc.skl 22 bones,
  KC_001.skl 33 bones (root parent -1); mhstd.anim 33 tracks/1.6667 s,
  wk_fwd.anim 33/1.2333 s, sprnt_fwd.anim 33/0.6667 s — durations match docs
  §3.2 walk/sprint figures exactly. Zero failures.
- Caveats: pre-allocation bounds subsume some per-record truncation errors;
  bone/track count 0 + zero-length names rejected as implausible; ANIM trailing
  0-4 zero bytes accepted (shipped-observed), SKL no trailing tolerance.
- Out of scope (later M5 steps): reconstructed humanoid rig §3.3, skinning math,
  AnimationTree/Skeleton3D wiring, `.as` animation sets §3.4.
- **Verification:** `ctest --preset debug` 234/234; hygiene 0/0 (91 files);
  clang-format clean.
- Next: M5 step 2 — reconstructed humanoid rig + skinning math seam (§3.3),
  then `.as` sets (§3.4) and Godot Skeleton3D/Animation wiring.

### Decision — pivot M5 step 2 → M6 mission reader
- **Judgment:** M5 step 2 (reconstructed rig §3.3 + skinning math) is a *native
  approximation* (inferred hierarchy, not decoded evidence) and its Godot
  Skeleton3D/AnimationTree wiring is runtime-heavy. The M6 mission reader is
  *decoded* work central to the A1M1 slice and builds directly on the finished
  Raw Property reader. Pivoted to M6 step 1; M5 step 2 deferred (still needed
  for M5 acceptance, lower evidence value).

### M6 step 1 — mission reader (core) (complete, verified)
- Subagent added `src/mission/mission_reader.*` (new `jc_mission` lib, PUBLIC
  jc_archive) + 8 synthetic tests + 1 opt-in corpus gate.
- `jc_parse_mission(bytes, source)` -> `MissionDefinition`, delegating byte
  parsing/caps to the Raw Property reader. Class typing via the `class` hashed
  variant (id 4019264788) found by recursive lookup; value = class-name string.
  Untyped roots (shipped `inst` stubs) kept with `class_name = nullopt`.
- Common §8.1 fields decoded for every object when present+correctly typed
  (transform Matrix4x3 all 12 floats + position/forward/yaw, degenerate forward
  row stays zero; level/display/action/event; marker Vector3; icon/link). Wrong
  types NOT coerced. Core classes: CObjective (key + add/complete/force/next),
  CTrigger (enable/start-enabled/action), CAgent/VehicleSpawnPoint (.ee template,
  deferred-vs-present spawn trigger per §2.8, road/patrol verbatim, token lists).
- **Raw preservation:** MissionDefinition owns the full parsed root tree; every
  object indexes it 1:1 (root_index) so no-value/tag/named/unknown-hash fields
  survive. Helpers objects_of_class / find_objective / class_census.
- **Corpus (opt-in, orchestrator re-ran, reproducible):** real a1m1_mission.bl
  (record 998045223, 191,940 B) -> **956 roots exactly**, census matches §8.1
  exactly (5 CObjective, 117 CTrigger, 31 CAgentSpawnPoint, 27 CVehicleSpawnPoint,
  +40 CDialog/49 CTimerObject/... 30 classes, 478 typed roots). OBJECTIVE_M01_1_a
  marker = (14694.705, 71.658, -13808.998) and CSV text "Meet with Sheldon in El
  Rosario" both verified. (docs list CRelay twice; actual 13.)
- Caveats: dialog/timer/music/relay/counter/cyclical/sequencer/teleport/particle
  objects raw (class+census+common fields only); spawn road/patrol strings
  verbatim (key=value not decoded); seat lists / CObjectSpawnPoint / CGroupSpawner
  raw; mission CSV text table not a typed asset yet (corpus test scans locally).
- **Verification:** `ctest --preset debug` 243/243 (release also 243/243); hygiene
  0/0 (94 files); clang-format clean.
- Next: M6 step 2 — decode the deferred mission classes (dialog/timer/music/
  relay/counter/cyclical/sequencer/teleport) + mission CSV text table; then the
  mission VM (§8.3).

### M6 step 2 — mission classes (dialog/timer/music/relay/counter) + CSV (complete, verified)
- Subagent extended `src/mission/mission_reader.*` + new `src/mission/mission_csv.*`
  + 13 tests (5 reader + 8 CSV). CSV kept a SEPARATE file (judgment: different
  format — text table vs Raw Property binary; no dependency on RP reader; §13.1
  split-when-responsibilities-grow).
- Decoded: CDialog (sound/start/finish/stop/abort/action), CTimerObject (listened/
  fired/start-by-name/delay f32/repeat i32 one-shot flag), CMusicObject (asset/
  start/stop; display = shared common 0xb8fbd88e), CRelay (in/out/extra enable/
  disable), CGuiCounterObject (target/add/remove/complete dedup-union/reset/
  enable dedup-union). Token lists via raw_property_split_command; wrong types
  never coerced; 1:1 root-tree indexing + raw retention intact.
- **MissionCsvTable** + `jc_parse_mission_csv`: line-based, strips BOM/CR,
  `#D#…#D#` segment delimiter (not comma — dialogue has bare commas), key->English,
  ASCII case-insensitive find (CSV lower-case keys vs .bl upper-case). Returns a
  plain table not JCResult (lenient parse, cannot fail — documented, precedent
  raw_property_split_command).
- **Corpus (opt-in, orchestrator re-ran, reproducible):** a1m1_mission.bl 956
  roots; 40 CDialog (40/40 sound, 39/40 start), 49 CTimerObject (49/49 delay,
  17/49 repeat), 9 CMusicObject (9/9 assets; 7 distinct = MUSIC_ACTION_HIGH_01/
  ACTION_LOW_01/SKYDIVE_01/MENU_01/SEXY_02/MISSION_COMPLETE_01/MISSION_FAILED_01),
  13 CRelay, 6 CGuiCounterObject; census unchanged; CSV OBJECTIVE_M01_1_a ->
  "Meet with Sheldon in El Rosario".
- Caveats: music fade/volume/priority not decoded; timer repeat decoded but
  runtime treats one-shot; one existing test updated (unknown-class example was
  CDialog, now decoded -> uses CStealthScanner; all original assertions hold).
- **Verification:** `ctest --preset debug` 256/256; hygiene 0/0 (97 files);
  clang-format clean.
- Next: M6 step 3 — mission VM (§8.3 native reimplementation): token/event
  processing over the decoded definitions, objective/trigger/timer/relay/counter/
  dialog/music/movie/teleport/sequencer/spawn handling, unhandled-token report.
  Still deferred: CCyclical/CSequencerObject/CTeleport/CParticle/etc. class fields.

### M6 step 3 — core mission VM (complete, verified)
- Subagent added `src/mission/mission_tokens.hpp` + `mission_runtime.*` (jc_mission)
  + 17 Catch2 cases. NATIVE reimplementation (§8.3), deterministic, tested — not
  an engine-parity claim.
- **MissionToken** {text, origin, sequence, tick} (exact/case-sensitive text);
  **WorldCommand** {kind, tick, sequence, subject, source_object} — kinds per
  §6.3 (spawn_agent/vehicle/object, enable_actor, play_audio, show_hud,
  set_invulnerability/blindness, teleport, queue_movie, capture_checkpoint,
  start/stop_music). VM currently emits spawn_agent/vehicle, play_audio,
  start/stop_music; rest defined-but-unemitted (producers deferred), documented.
- **Handled:** objectives add/complete/force/next (force only on ACTIVE), triggers
  enable/fire via OBB volume test (half-extent = row length × 0.5, §2.8;
  entry-transition fires, events then actions), timers listen→delay→fire ONE-SHOT
  (delay ticks = llround(s×120), §6.1), relays one-shot in→out, counters
  arm/count/complete/reset, dialogs start/finish, music start/switch/stop-by-asset,
  agent/vehicle spawn cues present vs deferred (§2.8).
- **Deferred → unhandled report (no crash/truncation):** cyclical, sequencer,
  teleport, movie, checkpoint-request, timer start-by-name, dialog stop/abort/
  action, CObjectSpawnPoint, everything unmatched.
- **Determinism (§9.3):** integer tick clock only (advance(n)); state_hash() =
  FNV-1a over canonical fixed-order sections, strings length-prefixed; per-section
  subsystem_hashes() for first-divergence diagnosis; no hash-iteration-order
  dependence. **Idempotence (§8.3):** satisfied objective/relay/spawn/timer/dialog/
  music re-tokens HANDLED, never re-applied, never unhandled (full-replay hash
  equality test). **Unhandled report:** full token list (retention order) +
  counts_by_system; 5000-char token retained whole.
- Native interpretations documented in headers: relay extra enable/disable, counter
  starts-disarmed, objective next = advance-not-complete, trigger fire events-then-
  actions. Drain cap kMaxPendingTokensPerDrain=4096 bounds runaway chains.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 273/273; hygiene
  0/0 (101 files); clang-format clean. No corpus gate (VM is behavior; tests are
  synthetic + reader→VM byte-parse integration).
- Next: M7 step 1 — audio bank reader (§9 CSW2 .sab / CTF2 .sob), the natural
  next decoded milestone piece; then HUD/minimap + physics (M8).

### M7 step 1 — audio bank reader (CSW2 .sab / CTF2 .sob) (complete, verified)
- Subagent added `src/assets/audio_bank_reader.*` (jc_assets, ONE module for the
  .sab/.sob pair, shared LE/caps/error helpers) + 22 Catch2 cases + opt-in corpus
  gate. No PCM decode (metadata + payload spans only; mixer is runtime).
- `jc_parse_sab_bank`: CSW2 header, 28 B descriptors (is_file/channels/rate/
  data_bytes/loop_start/loop_end/data_offset), `payload_offset()=file_size−
  block_count×align`, zero-copy payload spans. `jc_parse_sob_file`: CTF2 header,
  objects (raw type/flags/gain/item_count + verbatim 44 B base + optional 64 B 3D
  block + 28 B sound items kinds 0/1/5 + 16 B sequence steps kinds 8/9) + names.
  `jc_resolve_sob_sounds`: resolve by BANK SLOT only (model carries no filename),
  status resolved/ambiguous/unresolved, deterministic candidates, never fails.
- **Judgments:** 3D block offsets (min@0x1C/max@0x24/rolloff@0x28) resolved
  empirically (invariants hold 661/661 shipped); docs' "vehicle doors 10/50/1"
  is a loose summary (DOOR_GARAGE is 10/100/1) — layout from corpus evidence.
  Bank slots not unique (54 shared; slot 266 = five language banks) -> resolver
  reports candidates; language picking is runtime policy, not invented. Only
  observed revisions accepted (CSW2 0x02000010/12, CTF2 0x02000101); types 32/65
  rejected unsupported. data_offset is payload-relative (corpus-proved).
- **Corpus (opt-in, orchestrator re-ran, reproducible, 18 s):** 416 `.sab`
  (2,308,183,936 B) + 219 `.sob` (299,653 B); 8,658 descriptors (8,475 mono /
  183 stereo), exact rate histogram {22050:8612, 11025:21, 16000:9, 32000:12,
  44100:1, 8000:3}; all loops zero, is_file=1, align=32; 2,440 named objects
  (2,424 playable / 16 sequences = 15 type-8 + 1 type-9, kinds 32/65 absent); 661
  3D blocks; resolution 1,187 unique + 1,685 ambiguous + 0 unresolved; DLG_M25.sob
  -> slot 266 candidates include Dialogue/English/DLG_ENG_M25.sab. Metadata only,
  never the 2.3 GB PCM.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 295/295; hygiene
  0/0 (104 files); clang-format clean.
- Next: entity prototypes (§2.6 .ee/.epe agent/vehicle fields) — decoded, needed
  for the spawn/actor path; then physics/PFX (M8) and the deferred rendering
  capstone.

### M7 step 2 — RDS roads reader (complete, verified)
- Subagent added `src/assets/rds_reader.*` (jc_assets) + 16 synthetic tests +
  opt-in corpus gate. Pure §2.9 grammar parser + link resolution.
- `jc_parse_rds_file` -> `RdsFile` (ROAD/ROA2, splines with name/width/flags/
  texture/kind + 16 B points + ROA2-only 12 B branches, junction footer with
  (spline_index,point_index) links, 0-5 B trailing zero padding). Helpers
  `jc_rds_find_point` (nullptr when dangling, never clamped), `jc_resolve_rds_links`
  (per-link + 3D distance), `jc_rds_link_stats`.
- **Judgments:** point scale / 8-byte branch key / flags / texture sentinels
  (-1/-2) / kind 0-7 preserved RAW (unknown, never coerced). declared_splines
  mismatch -> structured `malformed` both directions (count-driven grammar;
  documented inherent ambiguity). Link resolution separate from parse (authored
  links incl. dangling preserved); distance = 3D Euclidean junction->control
  point inclusive of 1 m (reproduces corpus 5,113 exactly).
- **Corpus (opt-in, orchestrator re-ran, reproducible, ~8.5 s):** 599 entries
  parsed = 563 ROAD / 36 ROA2; 3,273 splines, 46,012 points, 13,592 branches,
  2,511 junctions, 5,286 links; 5,285 resolved / 1 dangling (loadingkey_tracks.rds
  spline 0 point 38, matches jcause); 5,113 within 1 m; padding total 787/max 3.
  A1M1 probe: ROA2, 18 splines/1,047 points/32 junctions/36 links, 0 dangling.
- **Doc reconciliation (finding):** the §1.1/§10 "92 `.rds`" distinct-name figure
  appears transcribed from the `.dmf` row (also 92); actual `.rds` distinct = 90,
  and 599 = every SARC entry instance named `*.rds` across 351 containers (road
  files bundled redundantly). Gate INFOs the observed distinct count, not pinned.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 312/312; hygiene
  0/0 (107 files); clang-format clean.
- Next: entity prototypes (§2.6) then physics/PFX (M8); rendering capstone deferred.

### Entity prototypes — `.ee`/`.epe` reader (complete, verified)
- Subagent added `src/assets/prototype_reader.*` (jc_assets) + 15 Catch2 cases +
  opt-in corpus gate. jc_assets now links jc_archive (Raw Property), jc_mission
  precedent.
- **Container finding (resolved empirically, read-only ../jcause):** `.epe` is a
  Raw Property root-list payload — no distinct magic; `.ee` is a reference
  spelling only. All 642/642 shipped `.epe` parse via raw_property_parse_root_list
  (docs §1.2 census says 641; installed corpus = 642, flagged). Object root =
  type-4 section -> hashed child -> type-5 hashed variants (§2.6 fields live
  there); trailing type-3 `inst` tag root. 13 shipped *named* exports spell fields
  as named variants under a GUID named child (class under named `_class`). Root
  selection by class 0xef911d14: vehicles = ci-prefix CCar*/CAirPlane*/CBoat*/
  CSubmarine*; agents = class containing `agenttype`; helicopter/motorbike/tank +
  CVehicleType stubs -> Unknown.
- **Decoded (typed):** 12 vehicle string fields; mount .lod/Matrix4x3 (translation
  values 9..11, yaw atan2(values[2],values[8]), authored-mount gate); has_mg gate;
  driver-seat Matrix4x3; 4 gun limits in doc order (gated on authored mount);
  named exports drivers_seat_symetric/has_sp/has_back_seats/sp_offset/back_seat +
  named-only pitch_speed/yaw_speed (rad/s labelled assumption, no ids invented);
  all 13 agent fields incl. character-.lod->body-.lod fallback + -1 numeric
  defaults; 4 composite occupant ids. `jc_resolve_epe_reference` = .ee->.epe
  case-insensitive extension swap.
- **Deferred/raw:** composite-stub following + occupant preservation; PhysicsParams/
  hkType* (stay in roots, PFX/M8); everything unlisted (wrong-typed never coerce,
  stay in raw_variants). No vehicle .lod fallback exists in evidence — none invented
  (the only evidenced fallback is the character rule, §2.6).
- **Corpus (opt-in, orchestrator re-ran, reproducible, ~8 s):** 642 `.epe` parsed
  -> 100 vehicle, 247 agent, 295 unknown (mission objects, ~203 CVehicleType
  stubs, 15 heli/7 motorbike/6 tank out-of-scope), 0 structural failures.
- Caveats: named `_class` fallback applied to vehicle+agent detection (evidence
  vehicle-side; corpus shows +1 agent via it); has_sp/has_back_seats follow remaster
  semantics (authored-0 -> false); mount "authored" thresholds from read-only
  remaster reference (N9.20), cited in code.
- **Pre-existing build note:** benign `ld: ignoring duplicate libraries:
  libjc_core.a` on extension link (jc_core linked directly by just_godot though
  jc_assets already PUBLIC-links it). Flagged; fix as a separate small commit.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 327/327; hygiene
  0/0 (110 files); clang-format clean.
- Next: fix duplicate-library link warning; then physics/PFX (M8); rendering
  capstone still deferred.

### Build fix — duplicate libjc_core.a link (complete)
- Dropped the redundant direct `jc_core` link from `just_godot` (jc_assets
  already PUBLIC-links it). `ld: ignoring duplicate libraries` warning gone;
  327/327 still green. Commit 9eb8c22.

### M8 step 1 — PFX graph reader (complete, verified)
- Subagent added `src/physics/pfx_reader.*` (new `jc_physics` lib, links jc_core)
  + 9 Catch2 cases + opt-in corpus gate. Tagged PFX graph ONLY (§7.1); member/
  shape interpretation deferred.
- `jc_parse_pfx_graph` / `jc_parse_pfx_entry` (direct PFX or 64-byte `.pfs`
  wrapper) -> `PfxGraph {header (version/count raw/reserved[56] raw), names
  (sparse index->name), objects (object/class/parent indices + resolved class
  name + raw payload span + record_offset), graph-owned source_bytes}`.
  `jc_pfx_objects_by_class`, `find_object`/`class_name`, `jc_pfx_array_view`.
- **Array safety:** `jc_pfx_array_view` bounds-checks the 12-byte header, keeps
  the stale pointer but IGNORES it, computes count*element_bytes in 64-bit
  against the inline tail; oversized count -> out_of_range, never OOB. capacity
  preserved raw. Caps: name 4096, payload 4 MiB, name index 65535, objects 1 Mi.
- **Corpus probes that shaped the reader:** records are CONTIGUOUS (no inter-
  record padding; "4-byte padded" = 0-3 trailing zero bytes at EOF). DATA-A =
  24+len, DATA-B = 12+len (len includes the 8-byte obj,class header). All 773
  wrapper `.pfs` carry PFX at offset exactly 64; the 774th (a1m2_mission.pfs) is
  a bare 64-byte matrix (no PFX); 302 `.pfx` are size-0. The 40 non-SARC top-level
  records are PFX **version 2** wrapping raw `.hke` XML — rejected by the version
  pin, out of scope.
- **Corpus (opt-in, orchestrator re-ran, reproducible, ~55 s): EXACT §7.1
  baseline** — 12,746 `.pfx` (1,432 unique names) + 774 `.pfs`; 13,217 parsed
  files; **385,526 objects** (381,897 DATA-A + 3,629 DATA-B, matching the MOPP
  code-object census); **0 malformed**; specials counted separately (302 empty,
  1 bare matrix).
- Caveats: `.pfs` wrapper-at-64 corpus-proven (773/773) but universality
  unproven (strict rule, tested); unresolved class index -> object kept with empty
  class_name (visible, not an error); duplicate name indices -> first wins. One
  intermittent SIGBUS during dev was a real test bug (OOB on a 2-element vector);
  fixed, stable over 8/8 repeat runs.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 336/336; hygiene
  0/0 (113 files); clang-format clean.
- Next: physics member layouts (§7.2 hkRigidBody / §7.3 shapes) on this graph;
  then skinning (M5 step 2), HUD/minimap, and the deferred rendering capstone.

### Rendering capstone — world scene assembly increment (complete, verified)
- **Decision (user directive):** proceed with the full plan, rendering capstone
  included, step by step. First increment = Godot-side world scene assembly
  (world instances + beach frame), structurally verified headlessly.
- Subagent added `src/extension/world_assembler.*` (C++ GDExtension `JCWorldAssembler`,
  registered) + 12 seam Catch2 cases + extension-smoke coverage. Architecture:
  pure planning seam (namespace just_godot, no Godot types, unit-testable) + a
  Godot-facing static method that is the ONLY node-creating place (main-thread,
  plan §4.3/§13.2). Chosen over GDScript to keep placement logic in one shared seam.
- **API:** `JCWorldAssembler.build_beach_frame_scene(blo_bytes, lod_assets,
  rbm_assets, terrain_request) -> Dictionary {root (WorldScene Node3D, caller
  owns), disposition, provenance, plan (per-record placements + counts +
  scene_hash), camera (§5.11 params + node), terrain (disposition/node/plan),
  material_provenance, error}`.
- **.blo->.lod->.rbm->mesh:** per record, first `.lod` reference whose basename
  resolves + parses + lists an `.rbm` level that resolves + parses + builds >=1
  surface (first placeable level wins); missing/unparseable -> deterministic
  reason trail (cap 32), skip not crash. Mesh via JCMeshBridge (basic
  StandardMaterial3D, provenance native, NO textures invented). Skinned not placed
  (static world; M5). `.pfx` ignored; extra `.lod` refs reported.
- **Transforms:** row-major basis[9] transposed to Godot column-major; translation
  copied; determinant preserved + reported (negative = winding flip, never global,
  §2.4/§2.5). Nested records reported, never composed (undecoded). Unclassified
  markers excluded by parser, counted.
- **Camera (§5.11 frame 4230):** `jc_frame_camera_params` (pure) — eye
  (14803.628,123.680,-13790.794), fov 65, basis = roll(-0.71 deg RH about forward)
  x look-at(-Z=forward, up +Y); verified forward = normalize(target-eye);
  clip_depth=vulkan_right_handed_0_1 + y_flip carried as metadata (projection
  application is a later rendering increment).
- **Determinism:** FNV-1a scene_hash over canonical plan bytes (transforms, refs,
  dispositions, reasons, counts; no pointers/map order); smoke rebuilds + compares.
- **Deferred:** texture resolution; chunk/world streaming; real A1M1 wiring
  (synthetic spans only this increment); skinned instances; `.pfx`; destroyed-lod;
  MultiMesh batching; LOD hysteresis; actual Vulkan clip-depth/Y-flip projection.
- Caveats: camera near/far at Godot defaults (native distances undocumented);
  float32 node props vs double params (tests use tolerances); asset keys matched
  exactly (String, no case folding). Gotcha fixed: macOS lazy binding let the test
  target link with undefined bridge symbols (runtime SEGFAULT) -> target now
  compiles mesh_bridge.cpp + terrain_bridge.cpp.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 348/348;
  extension_smoke passed; hygiene 0/0 (116 files); clang-format clean.
- Next: texture-resolution increment (archive name -> DDS decode -> ImageTexture
  -> material), then world/chunk streaming, then physics members / skinning.

### Rendering capstone — texture resolution increment (complete, verified)
- Subagent added `src/extension/texture_bridge.*` (C++ GDExtension `JCTextureBridge`
  + pure seam `jc_plan_material_texture`) + 13 Catch2 cases + smoke coverage;
  extended `JCWorldAssembler` with optional `texture_assets`. Chose C++ over the
  GDScript path (one decode path via jc_decode_image; no MB-scale RGBA8 copies
  across the boundary; ImageTexture creation next to the other bridges).
- **API:** `JCTextureBridge.decode_image_bytes(bytes, source)` -> {levels[face*
  mip_count+mip] top-down tight RGBA8, width/height/mip_count/face_count/cube/
  format_name, disposition, provenance, error}; `missing_texture_rgba8()` (256 B
  8×8 magenta, §4.3 parity with texture_material.gd, pinned both sides);
  `texture_from_rgba8_level`; `make_missing_texture()` (fresh, meta provenance=
  fallback). `build_beach_frame_scene(..., texture_assets:={})` backward
  compatible; result gains `textures` report {disposition absent|ok, entries,
  decoded/missing/decode_failed/no_slot counts}.
- **Slot resolution (§4.3):** first non-empty slot wins, no fall-through; case-
  insensitive, `\`==`/`, full-name then basename match. Decoded -> level 0 (face 0,
  mip 0) -> Image::create_from_data -> ImageTexture -> TEXTURE_ALBEDO, meta
  albedo_provenance=decoded. Missing/decode_failed -> magenta checker + meta
  fallback + albedo_missing_reason (reported verbatim, never presented as
  original). NoSlot -> material stays untextured (no diffuse authority; magenta
  would be wrong). Absent assets -> no assignment, existing 4-arg callers
  unregressed. **Determinism:** scene_hash unchanged; texture entries deterministic
  (smoke rebuild -> same hash + deep-equal entries).
- **Deferred:** archive name->bytes lookup vs JC_GAME_ROOT (bytes caller-supplied);
  cube full-face upload (face 0 only, `note` reports) + decoded mip-chain upload
  (level 0 only, GDScript-parity approximation); later-slot consumption w/ name/
  role evidence; ShaderMaterial translation (§5.4).
- Fixed in-scope pre-existing smoke.gd format-string bug (1 specifier, 3 args ->
  stderr noise). Noted pre-existing dangling-pointer pattern at terrain_bridge.cpp:
  324 (safe there — std::string built in same expression; left alone). Found + fixed
  one dev-time dangling-pointer bug (String::utf8().get_data() temporary).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 361/361; hygiene
  0/0 (119 files); clang-format clean.
- Next: world/chunk streaming increment, then physics members (§7.2/§7.3) /
  skinning (M5 step 2) / mission-VM Godot wiring toward playable A1M1.

### M8 physics foundation — Jolt integration stage 1 (complete, verified)
- **Decision (Judgment):** after the rendering-capstone increments, pivoted to
  M8 physics (foundational for player/vehicles/collision, highly verifiable via
  bit-exact determinism) rather than streaming first. Plan §7.1 option B
  (dedicated JCPhysicsWorld on pinned Jolt) — "evidence strongly suggests B."
- Subagent added `src/physics/jc_physics_world.*` (new `jc_physics_world` lib,
  pure/headless, pimpl — public header carries NO Jolt types) + 8 Catch2 cases +
  vendored `cmake/jolt-v5.7.0-stable-ordering.patch`.
- **Jolt pin:** v5.7.0 commit `cf16769bb0ede9c45d57d06068ff0689e9702f5c` (verified
  = v5.7.0 tag) via FetchContent, static lib, renderer backends off (no Metal
  toolchain here; physics-only). Patch = byte-identical vendored copy of
  ../jcause-rework/remaster/cmake/jolt-v5.7.0-stable-ordering.patch (sha256 match;
  sibling path unusable in CI -> vendored). 675 lines / 33 hunks / 11 Jolt files;
  also carries default-off M36 capped-clutch hunks (inert until vehicles).
- **Judgment (patch apply):** CMake 4.4 re-runs populate across reconfigures +
  `git apply` is not idempotent (second configure wedged "patch does not apply").
  Replaced with jcause-rework-proven configure-time reverse-check-then-apply +
  marker verification (`sJC2026PairLess` in ContactConstraintManager.cpp, FATAL
  if missing). Idempotent across reconfigures; satisfies §7.3 "applied and
  verified at configure time."
- **API/values:** gravity (0,-22,0) m/s^2 + dt 1/120 s (original-engine values,
  §7.8/§7.10); JCPhysicsWorld {add_body(desc)->handle, step(), get_transform,
  set_gravity}; box/sphere, dynamic/static, stable_ordinal stamped into the
  patch's mStableOrdinal (0 = upstream legacy ordering). One-time process init
  (magic static): RegisterDefaultAllocator -> Factory -> RegisterTypes.
- **Determinism (bit-exact YES):** same setup x2 -> memcmp identical raw transform
  bytes (catches ±0.0/NaN/ULP); permuted creation order + same ordinals -> bit-
  exact (the §7.9 recreation/permutation gate); canonical FNV-1a hash equal across
  runs, differs on radius change (§9.3 sensitivity); cross-process (3 throwaway
  processes, raw hex of all 21 floats) identical. Gravity sanity + 9 rejection
  tests + move-semantics.
- **Verification (orchestrator re-ran debug; subagent ran debug+release):**
  `ctest --preset debug` 369/369 (release 369/369, CI parity); hygiene 0/0 (123
  files); clang-format clean. Release full build 10.2 s wall (Jolt ~140 TUs).
- Caveats: Jolt's project() caches `JoltPhysics_SOURCE_DIR`=<root>/Build vs repo-
  root lowercase `joltphysics_SOURCE_DIR` (commented); Jolt headers need
  <Jolt/Jolt.h> first; renderer-backends-off means a future debug-renderer/
  serialization increment must re-enable them + provide toolchains.
- Deferred: PFX->Jolt shape/COM mapping (§7.2-7.7), collision filters (§7.6),
  capsule controller (§7.10), vehicles+buoyancy (§7.4/7.12/7.15/7.16), ragdolls
  (§7.11), warm state/sleep/checkpoints (§7.9/§9.2), heightfield terrain, Godot
  wrapper, body removal, kinematic bodies, variable-dt, authored inertia.
- Next: PFX->Jolt shape mapping (§7.2/§7.3) on this foundation, then capsule
  controller (§7.10) for player/agents; then skinning / mission-VM Godot wiring.

### M8 physics — PFX->Jolt shape mapping stage 2 (complete, verified)
- Subagent added `src/physics/pfx_shape_mapping.*` (new `jc_pfx_mapping` lib, pure
  C++ no Jolt/Godot/IO) + 24 synthetic tests + opt-in corpus gate; extended
  `jc_physics_world` minimally (+capsule/convex_hull/compound shape kinds,
  shape_offset, inertia override, rotation normalization — required, additive).
- **Three layers:** decoders (`jc_pfx_decode_rigid_body` §7.2 members verbatim incl
  9-word tensor + both bytes; `jc_pfx_decode_shape_tree` box/sphere/capsule/convex/
  compound/deferred, lists+transform wrappers flattened, cycle/depth-guarded) ->
  plan seam (`jc_pfx_plan_bodies` record-order w/ per-body skip_reason; `jc_pfx_com_rule`
  c/-c/+c; `jc_pfx_assign_stable_ordinals` §7.9 statics 0x110000+n / dynamics
  0x150000+n) -> populator (`jc_pfx_populate_world`, deterministic).
- **Offsets:** §7.2/§7.3 exactly as documented; every read bounds-checked; too-short
  -> out_of_range, non-finite -> invalid_argument, bad refs/cycles -> malformed. One
  offset ADDED beyond the task list: shape-object ref u32 @0x04 (provenance:
  jcause-rework executable reflection kShapeRef; corpus-validated 13,217/13,217).
- **COM rule (§7.7):** c = decoded_com - mesh_local_centre (centre=0 this stage);
  shape_offset = -c as RotatedTranslatedShape; mesh_shift = +c exposed for the future
  renderer. **Jolt mapping:** box/sphere direct; capsule endpoints -> midpoint + half
  height |B-A|/2 - radius + rotation from +Y (degenerate rejected, never clamped);
  convex -> ConvexHullShapeSettings (4..256 pts); list/transform -> MutableCompoundShape
  (v5.7.0 CompoundShape abstract). Inertia tensor DIAGONAL verbatim via
  MassAndInertiaProvided (M61 rule); zero/degenerate -> labelled CalculateInertia
  fallback. Found+fixed latent trap: Jolt debug asserts unit quaternions -> add_body
  now normalizes every rotation deterministically (identity stays bit-exact).
- **Corpus (opt-in, orchestrator re-ran, reproducible): 13,217 rigid bodies** (9,399
  pfxFloatingRigidBody @0xD0 + 3,818 hkRigidBody @0xC0, zero other sizes); ZERO
  structural/non-finite/decode failures — every documented offset validated. Shape
  refs @0x04 13,217/13,217 resolve 100% shape-class. Motion bytes: 4 -> 9,443 dynamic
  (positive mass+tensor), 7 -> 3,774 static_ (zero mass+tensor, deactivator 1). Shapes
  reached: compound 7,745, convex 1,511 (16-byte vector4 exact-fit 1,511/1,511), box
  149 (margin 0.05 149/149), capsule 5, deferred 3,807 (MOPP 3,628, hkBv 103,
  hKExtendedBv 75, nested 1). No body tree reached hkStorageMeshShape. Lists 1..2,897
  children; 230,847 transform objects.
- Caveats: motion 7=static_ is a LABELLED INFERENCE (zero mass+inertia fits static and
  kinematic equally; stage 1 has no kinematic) — unmapped bytes skip with reason; 2/5
  shipped capsules degenerate (rejected not clamped); **COM sign convention OPEN**
  (implemented literally; the "natural" reading differs by sign of C; unresolvable
  without meshes/render consumer — pinned by exact tests, one-line fix documented);
  transform conversion drops scale/shear (labelled), raw 4x4 preserved; convex element
  size 16 corpus-validated not documented; stage 2 maps <=9,436/13,217 bodies (rest
  deferred-shape/degenerate).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 394/394; corpus gate
  reproducible; hygiene 0/0 (126 files); clang-format clean.
- Next: capsule controller (§7.10) for player/agents, then skinning / mission-VM Godot
  wiring toward playable A1M1; vehicles/buoyancy/ragdolls still deferred.

### M8 physics — capsule controller stage 3 (complete, verified)
- Subagent added `src/physics/capsule_controller.*` (new `jc_capsule_controller`
  lib, links jc_core + jc_assets for terrain sampling; NO Jolt, NO Godot — pure
  headless) + 15 Catch2 cases.
- **API:** §7.10 constants (radius 0.35, height 1.8, dt 1/120, walk 6.5, run x1.75,
  gravity -22, jump +7.5, step-up 0.6, snap-down 2.0, cylinder half-height
  max(0.01,h/2-r)=0.55). `JCCapsuleCollisionWorld` (terrain heightfield ptr via
  Physics slot + injected static box/OBB proxies, cap 256, walkable = top-normal.y
  >=0.99, insertion order). `JCCapsuleController::create/set_state/step(input)`.
- **Mechanics (fixed deterministic tick order):** intent horizontal velocity
  (normalized xz x speed, run x1.75; jump while grounded v.y=+7.5; support cancels
  gravity); horizontal sweep half-radius substeps <=4 (terrain rise <=0.6 steps,
  steeper blocks; box hit walkable flat top <=0.6 steps else stop-and-slide push-out
  + into-normal removal); capsule/OBB distance = 48-iteration ternary search in
  box-local space (§7.10), deep penetration escape along smallest axis (tie-break
  labelled native); ground = max terrain (5-point footprint via
  jc_terrain_sample_bilinear) + walkable box tops (overhead excluded); snap-down
  <=2.0 m else airborne ballistic.
- **Jolt seam (documented, not implemented):** state() maps 1:1 onto a kinematic
  capsule body (needs kinematic motion kind + MoveKinematic per-tick sync); boxes
  -> static_ box bodies; terrain -> Jolt heightfield. Library stays pure so CTest
  gates headless.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 409/409; hygiene
  0/0 (129 files); clang-format clean. Tests: walk 6.5 exact distance, run x1.75,
  step-up (not blocked), tilted blocks/not-walkable, walkable-OBB support, snap-down
  (exactly one, no fall-through), jump arc (discrete apex 1.30972 = v^2/2g + v*dt/2),
  wall stop-and-slide, bit-identical trajectories (FNV-1a over raw state bytes, two
  worlds, input-perturbation sensitivity), NaN/zero/inside-geometry/out-of-span edges.
- Caveats (labelled native): intent-driven horizontal velocity (contact slides are
  position-level push-out, ~0.18 m/s drift, no accumulated slide velocity — tilted
  face crawls slowly); deep-penetration edge freeze (deterministic rest via escape
  tie-break); discrete jump apex exceeds continuous by v*dt/2 (explicit Euler);
  terrain single-valued (no interiors), capsule below terrain pops to surface.
- Deferred: camera segment, RBMDL-AABB proxies, moving platforms, multi-level,
  vehicle seats, AI nav, accel/air-control, coyote time.
- Next: skinning/rig (M5 step 2, §3.3) or mission-VM Godot wiring toward playable
  A1M1; vehicles/buoyancy/ragdolls/streaming/HUD/FMV/saves still ahead.

### M6/M8 runtime — entity registry + actor factory (complete, verified)
- **Decision (Judgment):** chose the spawn-path spine (§6.4 entity registry + actor
  factory) over skinning — it is the "working game" integration point (mission VM
  spawn WorldCommands -> actors) and is contained/pure-C++/deterministic.
- Subagent added `src/runtime/entity_registry.*` + `actor_factory.*` (new `jc_runtime`
  lib, links jc_core + jc_mission for WorldCommand) + 18 Catch2 cases.
- **Identity (§3.4/§6.3):** SpawnIndex (u64) is the ONLY identity (never vector order/
  pointer/Node path). ActorHandle {kind, spawn_index, generation}; ActorRecord;
  ActorStatus {live, tombstoned}; std::map ordered (no hash-iteration-order dep).
  Cap kMaxRegistryActors=65536 checked before insert.
- **Generation tagging:** fresh slot gen 0, every respawn bumps; resolve() checks
  slot->kind->generation; stale handle returns `stale` with NO record (can never
  silently target a respawned entity); wrong kind -> kind_mismatch (before generation).
- **Tombstones (§9.2):** tombstone keeps slot+generation, stamps tombstoned_tick;
  resolving same-gen handle reports `tombstoned` (not never_existed); double-tombstone
  idempotent (zero state change); never-registered index -> out_of_range (no slot
  fabricated). reconcile_checkpoint(snapshot): canonicalizes (sort+dedupe), walks
  slots ascending, absent->tombstoned / present->untouched / unknown->ignored;
  order-independent + idempotent.
- **Slot reuse:** spawn cue for live slot -> respawn (gen+1, one record); tombstoned
  slot -> reuse (gen+1, back to live); two cues same index -> one record, second gen.
- **Spawn-command seam:** SpawnCommand {WorldCommand, spawn_index, transform} — spawn
  index assigned by WORLD layer (explicit; registry never derives it, §6.3). Kind 1:1
  (spawn_agent->agent etc.); non-spawn kind / invalid index / kind conflict rejected.
- **Determinism:** state_hash() = FNV-1a over count + slots ascending (index/kind/gen/
  status/len-prefixed ref/source/ticks/transform IEEE-754 bits); insertion-order-
  independent; identical sequence -> equal hash, perturbed tick -> different.
- **Factory:** pure record production jc_create_actor_record(definition, generation);
  registry owns the counter. Integration seam documented: later increment stores
  Godot node/mesh + Jolt body + animation in its own storage keyed by ActorHandle;
  resolve() validates before attach so stale/tombstoned never attach. No engine state.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 427/427; hygiene 0/0
  (134 files); clang-format clean.
- Caveats: spawn-index assignment policy is the world layer's job (seam takes it as
  input); .ee->.epe resolution stays in the asset layer; capacity test fills 65536
  slots (~0.1 s); generation-exhaustion guard untestable but fails closed.
- Deferred: Godot node/mesh/Skeleton3D + Jolt body + animation creation (integration
  seam), AI/nav, networking, checkpoint save CODEC (§9.2 format; tombstone LOGIC done).
- Next: skinning/rig (§3.3) for character animation, and/or the Godot/Jolt integration
  seam (actor -> visuals/physics); vehicles/buoyancy/ragdolls/streaming/HUD/FMV/saves
  still ahead.

### M5 — skinning / rig reconstruction seam (complete, verified)
- Subagent added `src/runtime/skinning.*` (new `jc_skinning` lib, links jc_core +
  jc_assets) + 28 Catch2 cases. Pure C++ deterministic math seam; NO Godot wiring.
- **Matrix util:** `JcMat4` (column-major std::array<float,16>, m[c*4+r]), JcVec3,
  JcQuat; identity/translation/from_quaternion/multiply/transform_point/
  transform_direction/inverse (cofactor 3x3 + affine; rejects singular/non-finite).
  Quats: normalize, nlerp (shortest-sign, normalized, clamped t, antipodal fallback).
  (Inverse test caught a real cofactor-transposition bug during dev.)
- **Rig (§3.3, native):** `jc_humanoid_slot_table()` (21 slots), `jc_rico_extra_slots()`
  (attach_right/chain_1/2/crusifix; kavaj_* not established -> injected),
  `jc_build_humanoid_rig(skeleton, slot_order)` (slot order INJECTED — re-derivation
  deferred; parents: anatomical table by NAME first -> parent_inferred=true, else
  decoded skeleton parent, else root); `jc_rig_apply_bind_clip` (first time-zero
  translation key wins).
- **Pose/skinning:** `jc_sample_skin_pose(rig, clip, {time, translation_mode
  Bind|Authored, travel_frame})` -> per-bone local/global/bind_global/skin; exact §3.3
  formulas; `jc_skin_mesh(pose, rig, skeleton, influences, bind_positions/normals,
  {uniform_scale})` -> JcSkinnedMesh. Bind pose at t=0 -> skinned == bind vertices.
  Skin stream per §2.2 (weights normalized 252/255->1.0, zero-weight ignored, 21-word
  palette <=18 entries + 0xffffffff filler -> global bone indices). Name-based remap
  (§3.1, never slot position): missing bone -> walk decoded skeleton parent chain to
  nearest shipped ancestor + renormalize; no ancestor -> weight dropped + bind-position
  fallback (native, flagged). TravelFrame: root translation preserved, visual root
  rotation suppressed; root-motion fitting drops wrapped time-zero keys (§3.2).
- **Provenance:** rig hierarchy/slot order = native; sampled transforms + skin formulas
  + skin stream = decoded; ancestor redistribution = native (flagged).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 455/455; hygiene 0/0
  (137 files); clang-format clean. 28 tests: matrix pins, bind-pose identity, 1/2-bone
  transform math, quat nlerp, ANIM mid-key sampling, slot table, rig inference + Rico
  extras, Bind vs Authored pelvis, TravelFrame, skin-stream normalization + palette +
  filler, name-remap, determinism hashes.
- Caveats: jc_skin_mesh takes the rig explicitly (pose alone lacks names); ancestor
  redistribution is wholesale (no interpolation); fully-dropped-weight vertices fall
  back to bind position (deterministic, not physically posed); hashes platform-stable
  within a host (cross-platform bit-identity of the hash not claimed, only the math).
- Deferred: Godot Skeleton3D/Skin/Animation/AnimationTree wiring, IK, blend graph,
  vehicle socket solve, lower-body guard, attachment-seat solving, .as sets (§3.4),
  animation pausing/one-shot replay, slot-order re-derivation.
- Next: Godot integration seams (mission VM bridge / actor visuals+physics), then
  streaming/HUD/vehicles/water/FMV/saves/M9-M15.

### M6 — mission VM Godot bridge (complete, verified)
- Subagent added `src/extension/mission_bridge.*` (`JCMissionSession` pure seam +
  `JCMissionBridge` RefCounted, registered) + 6 seam Catch2 cases + smoke coverage.
  Links `jc_mission` into `just_godot`. Additive; no existing bridge touched.
- **API (stateful instance, main-thread, deterministic):** `load_mission(bytes) ->
  {disposition, object_count, objective_count, error}` (malformed -> "error" +
  structured error, never crash); `start_level() -> Array[Dictionary]` (present
  spawns); `advance(ticks) -> Array` (negative clamps 0); `process_token({text,
  origin, sequence, tick}) -> Array`; `state_hash() -> int` (canonical, may read
  negative above 2^63 — compare, not order); `unhandled_report() -> {tokens[],
  counts{}}`; `reset()`.
- WorldCommand dicts carry exactly the 5 mission_tokens.hpp fields (kind via
  `jc_world_command_kind_name`, tick, sequence, subject, source_object); no
  invented fields. Bridge adds zero state logic (forwards to JCMissionSession ->
  MissionRuntime); no wall-clock, no map-iteration order in outputs. Provenance
  labelled "native reimplementation" (§1.3).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 461/461; hygiene
  0/0 (140 files); clang-format clean. Smoke builds a synthetic Raw Property
  mission (CObjective + CAgentSpawnPoint + CDialog + CTimerObject) in GDScript.
- Deferred: WorldCommand CONSUMERS (spawn/audio/HUD side effects) — bridge returns
  commands, does not act; `sample_triggers` (needs world transforms); per-object
  state accessors (add with consumers).
- Next: actor visuals+physics integration seam (entity registry/factory + mesh/
  terrain/skinning/physics bridges -> Godot nodes/bodies), then WorldCommand
  consumers, then streaming/HUD/vehicles/water/FMV/saves/M9-M15.

### M8 — physics Godot bridge (JCPhysicsBridge) (complete, verified)
- Subagent added `src/extension/physics_bridge.*` (`JCPhysicsSession` pure seam
  owning one JCPhysicsWorld + lazy capsule collision world/controllers, + thin
  `JCPhysicsBridge` RefCounted) + 10 seam Catch2 cases + 4 smoke tests. Links
  jc_physics_world + jc_pfx_mapping + jc_capsule_controller into just_godot.
- **API:** rigid `add_body(desc)->{disposition,handle,error}`, `step()->bool`,
  `get_transform(h)->{position,rotation}`, `body_count`, `set_gravity/gravity`;
  capsule `add_capsule_static_box`, `create_capsule(radius,height)`,
  `capsule_step(id,input)->{state,stepped_up,snapped_down,blocked}`, state get/set;
  **PFX populate INCLUDED**: `populate_from_pfx(bytes)->{bodies_planned,
  bodies_created,created,skipped,error}` (wires jc_parse_pfx_graph +
  jc_pfx_populate_world). Body/capsule dicts mirror the C++ structs field-for-field;
  wrong-typed/sized keys rejected structurally, never coerced. Deterministic
  (identical sequences -> bit-identical transforms). Provenance labelled (§1.3).
- **KEY FIX — Jolt symbol collision:** Godot 4.4 ships a built-in JoltPhysics; the
  dylib statically links a DIFFERENT Jolt (v5.7.0 + stable-ordering patch). Both
  exported identical `JPH::*` symbols (incl. JobSolveVelocityConstraints); in the
  Godot process contact resolution crashed EXC_BAD_ACCESS/PAC — dylib-only (fresh
  zero-page test binaries masked it). Fix: exported-symbols list confining the dylib
  to `_just_godot_library_init` (CMake, `if(APPLE)`). After: contact works in Godot.
  **Linux/Windows still need the equivalent (version script / .def);** Windows likely
  already safe (only GDE_EXPORT dllexported).
- **ENV side-effect (user-level, revertible, NOT a repo file):** to unblock headless
  Godot from a post-crash "reopen windows" modal, set `defaults write
  org.godotengine.godot ApplePersistenceIgnoreState -bool YES` and `NSQuitAlwaysKeeps
  Windows -bool NO`. Revert: `defaults delete org.godotengine.godot
  ApplePersistenceIgnoreState` (+ the other key).
- Benign linker warnings: duplicate libjc_assets.a / libjc_physics_world.a (direct
  deps also re-exported PUBLIC by jc_capsule_controller/jc_pfx_mapping); explicit
  links kept (honest graph), ld dedups.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 471/471; extension_
  smoke passed; hygiene 0/0 (143 files); clang-format clean.
- Deferred: Godot physics-server/scene-node integration, joints, vehicles, buoyancy,
  ragdolls, body removal, kinematic motion kind, collision filters, sleep/warm-state/
  checkpoints, capsule terrain heightfield (bridge capsule uses static boxes).
- Next: actor visuals seam (entity registry/factory + mesh/skinning -> Godot nodes),
  then WorldCommand consumers, then streaming/HUD/vehicles/water/FMV/saves/M9-M15.

### M5 — character animation Godot bridge (JCCharacterBridge) (complete, verified)
- Subagent added `src/extension/character_bridge.*` (pure seam `jc_character_skeleton`
  / `jc_character_animation` + `JCCharacterBridge` RefCounted, registered) + 7 seam
  Catch2 cases + smoke coverage. First attempt returned no output (transient); the
  retry succeeded.
- **API:** `build_skeleton(skl_bytes) -> {disposition, skeleton: Skeleton3D,
  bone_count, error}` (add_bone per SKL bone, set_bone_parent from decoded parent,
  rest = Transform3D(Basis(), bind_translation); inverse-bind preserved in the seam,
  not applied — row/col convention unestablished); `build_animation(anim_bytes) ->
  {disposition, animation: Animation, track_count, duration, error}`
  (TYPE_ROTATION_3D + TYPE_POSITION_3D tracks, path ":<bone>", set_length(duration),
  LOOP_LINEAR). Malformed bytes -> structured error, never crash. Deterministic;
  bone-name authoritative. Provenance: SKL/ANIM decoded (§1.3).
- **Deferred:** Skin/SkinnedMesh, AnimationPlayer/AnimationTree, IK, `.as` sets,
  attachment-bone track filtering.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 478/478; extension_
  smoke passed; hygiene 0/0 (146 files); clang-format clean.
- Caveats: smoke fixtures use hand-written f16 of exactly-representable values (C++
  seam pins arbitrary-value decode); track paths ":bone" assume AnimationPlayer is a
  child of Skeleton3D; duplicate/`:`-containing SKL names rejected (Skeleton3D can't
  represent them; shipped rigs carry unique names).
- Next: actor visuals seam (entity registry/factory + mesh/skinning -> Godot nodes)
  for dynamic actors, then WorldCommand consumers, then streaming/HUD/vehicles/water/
  FMV/saves/M9-M15 + the deferred rendering capstone.

### M3/M6 — actor spawner bridge (JCActorBridge) (complete, verified)
- Subagent added `src/extension/actor_bridge.*` (`JCActorBridge` RefCounted + pure
  seam `JcActorHandleTable`, registered) + 4 seam Catch2 cases + smoke coverage.
- **API:** `spawn_actor(rbm_bytes, transform, actor_name, kind, parent=null,
  allow_skinned=false) -> {disposition, node, handle, error}` (reuses JCMeshBridge
  for RBMDL->ArrayMesh + native StandardMaterial3D; MeshInstance3D placed at
  {position:[x,y,z], yaw:degrees}; optional parent or bridge-owned, despawn
  removes + memdelete synchronously); `despawn_actor(handle)`; `get_actor(handle)`;
  `actor_count()`. Handles monotonic from 1, never reused. Malformed / unknown
  handle -> structured error, no crash. Deterministic. Node meta: actor_handle /
  actor_kind / material_provenance=native / provenance=decoded.
- **Deferred:** skinning/animation (JCCharacterBridge path), physics bodies,
  entity-registry/actor-factory wiring (stable spawn indices / generation tagging —
  with WorldCommand consumers), `.blo` integration, MultiMesh batching,
  despawn-on-checkpoint.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 482/482; extension_
  smoke passed; hygiene 0/0 (149 files); clang-format clean.
- Caveats: caller must not free a spawned node directly or use it after despawn
  (raw pointers, contract documented); name collisions under a shared parent get
  Godot's auto-suffix; allow_skinned defaults false (skinned rejected until the
  animation path lands).
- Next: WorldCommand consumers (spawn -> actor bridge, audio, HUD), then
  streaming/HUD/vehicles/water/FMV/saves/M9-M15 + the rendering capstone.

### M6 — WorldCommand consumer / dispatcher (complete, verified)
- Subagent added `src/mission/world_command_consumer.*` (pure C++ seam, added to
  jc_mission) + 10 Catch2 cases (162 assertions). Engine-independent.
- **API:** `JCWorldCommandConsumer(JCWorldCommandSinks={})`; `consume(cmd)` /
  `consume_all(cmds)`; `counts()`; list accessors spawns/audio/music/hud/teleport/
  checkpoints/movies/status_effects/enable_actor/unhandled; `state_hash()`.
- Classifies all 13 WorldCommand kinds into typed effect records (order preserved;
  record appended, then matching sink invoked). 9 std::function sinks (on_spawn/
  on_audio/on_music/on_hud/on_teleport/on_checkpoint/on_movie/on_invulnerability/
  on_enable_actor); empty sink = unregistered but still recorded. Unknown kinds
  retained verbatim in unhandled() (never dropped, §6.3). Deterministic:
  state_hash() = FNV-1a over 11 fixed sections; same sequence -> identical lists +
  sink log + hash; no map-iteration order.
- **Deferred:** Godot realization (sinks -> JCActorBridge mesh resolution, audio
  playback, HUD, movie queue), mission-runtime-in-Godot integration, checkpoint
  save codec.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 492/492; hygiene
  0/0 (152 files); clang-format clean.
- Caveats: payload interpretations for not-yet-emitted kinds (hud/teleport/movie/
  checkpoint/enable_actor/status) are native placeholders (mission_tokens.hpp:
  "payload undefined until producer lands"); `switch_` enumerator is dead code
  until a switch kind exists (VM expresses switch as stop+start).
- Next: Godot realization wiring (sinks -> actor bridge / audio / HUD), then
  streaming/HUD/vehicles/water/FMV/saves/M9-M15 + the rendering capstone.

### Next-steps step 1 — spawn realization (complete, verified)
- Subagent added `src/runtime/spawn_realizer.*` (pure C++ seam in jc_runtime; the
  only new edge is jc_runtime -> jc_assets) + 10 Catch2 cases.
- **Asset resolver:** `JCAssetResolver` (name -> encoded bytes);
  `JCInMemoryAssetResolver` (synthetic, ASCII case-fold keys, tests) +
  `JCArchiveAssetResolver` (ArchiveReader-backed, INCLUDED; corpus test gated on
  JC_GAME_ROOT, self-skips in CI).
- **API:** `JCSpawnRealizer(MissionDefinition, EntityRegistry&, resolver,
  rbm_options)`; `spawn_level_load(tick)` / `fire_trigger(token)` /
  `realize_spawn(spawn_effect)` / `deferred_points()` / `state_hash()`.
- **Pipeline:** spawn point (§2.8: stable spawn index = root index, Matrix4x3 ->
  position values 9..11, yaw atan2(forward.x, forward.z)) -> `.ee`->`.epe` ->
  prototype parse (agent character_lod w/ body fallback / vehicle body_lod) ->
  `.lod` -> first parseable `.rbm` -> jc_parse_rbm -> register via EntityRegistry
  (generation tagging, slot reuse, tombstones). Result: handle/record/transform/
  mesh data (lod_ref/rbm_ref/RbmModel)/agent+vehicle prototype refs/provenance
  decoded.
- **Deferred spawns:** non-empty spawn_trigger_tokens -> recorded, not spawned at
  load; fired via fire_trigger (exact, case-sensitive, idempotent) or VM-driven
  realize_spawn.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 502/502; hygiene
  0/0 (156 files); clang-format clean.
- Caveats: jc_parse_rbm default options reject *Skinned* (N0.2 baseline); skinned
  agent bodies need a later wiring decision (rbm_options hook); archive resolver
  walks the SARC table per resolve (bounded; cached wrapper = future optimization).
- Deferred: Godot node wiring (JCSpawnResult -> JCActorBridge in a running scene —
  thin follow-up; seam produces exactly the data it needs), audio/HUD/teleport/
  checkpoint/movie sinks (steps 2/5/6), AI behaviour.
- Next: step 2 (WorldCommand consumer -> side effects), spawn sink first.

### Next-steps step 2 — spawn sink wiring (pure C++, complete, verified)
- Subagent added `src/runtime/spawn_sink.*` (`JCSpawnSink`, in jc_runtime — placed
  there because it composes jc_mission's JCSpawnEffect with jc_runtime's
  JCSpawnRealizer/EntityRegistry/JCAssetResolver; reverse placement would cycle) +
  6 Catch2 cases (315 assertions).
- **Wiring:** `JCSpawnSink sink(realizer)`; `JCWorldCommandConsumer consumer(sink.
  sinks())` (only on_spawn wired); `consume_all(commands)`; `sink.report()` ->
  entries + spawned/skipped/errored + state_hash(). JCSpawnSinkEntry echoes the
  effect verbatim + status {spawned,skipped,error} + result/skip_reason/error.
- Skip labelling from the realizer's per-point skip state (source_object first,
  then subject, root order); never crashes, never fabricates. Non-spawn effects
  (all 11 families) stay recorded in the consumer's typed lists (retained for
  steps 5/6/10/11, nothing dropped); asserted sink registration does not change
  the consumer state_hash.
- Determinism: consumption-order vectors; JCSpawnSinkReport::state_hash() canonical
  FNV-1a (counts + per-entry status/effect/skip/error/result); identical input
  twice -> identical report + hash; different tick -> different hash.
- **Godot realization DEFERRED** (not clean within ownership): needs register_types.
  cpp edit + CMake link edge (just_godot does not link jc_runtime) + smoke.gd.
  REAL DESIGN GAP found: JCSpawnResult carries the parsed RbmModel but not the
  selected `.rbm` bytes, while JCActorBridge.spawn_actor needs raw bytes —
  re-resolving via the resolver (mesh.rbm_reference) is contractually sound, but
  the clean fix is the realizer exposing the selected entry. Follow-up.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 508/508; hygiene
  0/0 (159 files); clang-format clean.
- Deferred: Godot node realization (+ .rbm bytes gap), audio sink (step 6), HUD
  sink (step 5), checkpoint (step 11), movie (step 10), teleport/status/
  enable_actor sinks, AI, archive-resolver cache.
- Next: complete the spawn path in Godot (JCSpawnResult -> JCActorBridge node,
  closing steps 1c/2), then step 3 (player controller + fixed-tick game loop).

### Next-steps step 3 — player controller + fixed-tick game loop (complete, verified)
- Subagent added `src/runtime/player_controller.*` (new static lib jc_player_controller,
  links jc_capsule_controller) + 11 Catch2 cases.
- **JCInputFrame** (plan §6.2 single input bridge): uint32 action bits (Jump/Run/Crouch/
  Attack = 1/2/4/8) + int8-quantized axes move_x/move_z/look_pitch/look_yaw in [-127,127];
  quantization lroundf(v*127) clamp; ints can never be non-finite.
- **JCPlayerController:** create(world) -> step(input, state); drives the capsule controller
  (§7.10: walk 6.5, run x1.75, jump +7.5, step-up 0.6, snap-down 2.0, gravity -22, dt 1/120);
  produces player state (position/velocity/grounded/stepped_up/snapped_down/blocked).
- **JCSimulationStep:** minimal deterministic fixed tick; §6.1 step order as documented
  structure with steps 1 (input consume), 3 (player controller), 11 (hash) implemented and
  the rest labelled no-op seams; tick+1 per step; FNV-1a state_hash.
- Camera helper jc_third_person_camera_position uses the documented constants (1.8/3.8/0.9).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 519/519; hygiene 0/0 (162
  files); clang-format clean.
- Caveats: look_pitch/yaw stored but unconsumed (camera deferred); the step-up boundary test
  uses a box exactly at 0.6 m; hash recomputed per step (no chained history).
- Deferred: Godot input bridge, GameRoot.step_once wiring, AI/vehicles/projectiles/
  physics-ordering (step 4), animation cursors, checkpoint service, interpolation, camera
  node/collision, replay input files.
- Next: step 4 (physics simulation integration) per plan order; scope to a contained,
  verifiable increment (step 5 HUD + step 6 AudioDirector to follow).

### Next-steps step 6 — AudioDirector (complete, verified)
- Subagent added `src/runtime/audio_director.*` (in jc_runtime; zero new edges —
  composes existing public jc_assets/jc_mission/jc_core) + 9 Catch2 cases (388
  assertions).
- **Resolution:** `JCSoundProvider` interface (resolve by bank slot or sample name ->
  JCSoundDescriptor); `JCBankSoundProvider` adapts parsed SabBank/SobFile (decoded;
  first-bank-wins for ambiguous slots, documented native policy).
- **Voice allocation:** bounded capacity (default 32, ctor-settable); full -> reclaim
  lowest priority, then earliest start_tick, then lowest voice_id (deterministic);
  emits voice_reclaimed before voice_started.
- **Routing:** `JCAudioRoute{bus, dimension, attenuation}` as data; buses
  Master/SFX/Music/Dialogue; sfx->3D default (10/100/1), music/dialogue/master->2D
  (native interpretation, labelled); `jc_audio_resolve_route` pure + testable.
- **Completion feeds the mission clock:** duration_ticks = llround(frames*120/rate);
  advance_to_tick(t) reaps end_tick <= t voices, emits voice_completed stamped exactly
  at start+D (even on overshoot); jc_audio_completion_token -> MissionToken (dialogue/
  music = mission input, not cosmetic). Test proves dialog start token -> play_audio ->
  completion at tick 240 -> MissionRuntime::process -> dialog finished.
- **Radio cue chain:** register_cue_chain + fire_cue_trigger; reference chain
  `50m Trigger -> mission_sheldon_m01_39 -> 120 ticks -> mission_sheldon_m01_38`
  resolves (A duration 92,991 frames @ 22,050 Hz = 506 ticks); unresolvable -> cue_error.
- Determinism: canonical FNV-1a state_hash (clock/counters/voices/chains/pending; no
  hash-container order); identical sequence -> identical voice state + events + hash.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 528/528; hygiene 0/0
  (165 files); clang-format clean.
- Caveats: dialogue 2D default is a native interpretation (world-attached dialogue
  overrides via request/sob 3D block); cue_fired carries no voice id; event log is a
  bounded inspection window (authoritative stream = returned events + counter).
- Deferred: Godot layer (AudioStreamPlayer3D/2D + buses — unverifiable headless, no
  audio device; routing data is the exposed contract), FMV audio (needs step-10 Bink
  reader), actual playback, per-object attenuation tuning, crossfade, language/bank
  candidate policy.
- Next: step 7 (world/chunk streaming), then step 5 (HUD), then complete step 2's
  audio/HUD sinks (audio sink now unblocked by AudioDirector).

### Next-steps step 7 — world/chunk streaming (complete, verified)
- Subagent added `src/runtime/chunk_streamer.*` (in jc_runtime; no new edge — pure C++,
  jc_core only) + 11 Catch2 cases.
- **Identity:** `JcChunkKey{int32 x,z; JcChunkKind Terrain|Instances}`; canonical order
  (z, x, kind); no unordered containers anywhere.
- **State machine:** Unloaded -> Queued -> Reading -> Decoding -> ReadyToAttach -> Live
  -> Retiring -> Unloaded. `advance()` = one fixed tick, fixed stage order (retire
  completions -> usage touch -> eviction marks -> attaches -> decode ops -> loader reads
  -> selection/enqueue). Reading/Decoding are side-effect-free background; ReadyToAttach
  -> Live is the main-thread attach (observer models the future call_deferred).
- **Loader seam:** `JcChunkLoader::load(key) -> bytes` (spawn-resolver style); synthetic
  for tests; real terrain_chunk_reader/blo_reader adapter deferred.
- **Selection:** `JcChunkStreamerView{has_player, player cell, focus cells}`; focus
  cells stream regardless of radius + enqueue first; player-radius cells (Chebyshev)
  enqueue by distance tier; both kinds per cell; explicit request(key).
- **Hysteresis:** keep zone = load_radius + live_margin; Live chunks inside it are
  touched + never eviction candidates (no boundary thrash).
- **Eviction:** out-of-zone Live chunks LRU (fixed-tick last_used, never wall clock);
  over-capacity fallback to in-zone LRU; pinned chunks never evicted (but count toward
  capacity); rearm_ticks anti-thrash guard.
- **Budget:** ctor-settable caps enqueues/reads/decode_ops/attaches/evictions_per_tick,
  enforced every tick; whole-island decode impossible (attach cap 1/tick in the 98-chunk
  test).
- Determinism: ordered map + canonical comparator; state_hash() FNV-1a over tick, live
  count, every entry (key/state/pinned/abandoned/failures/last-used/payload hash) in
  canonical order.
- **Bug caught by tests:** pinned chunks were excluded from the capacity live-count, so
  over-capacity eviction never fired with pins present; fixed (pinned count toward
  capacity, are just never evicted).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 539/539; hygiene 0/0
  (168 files); clang-format clean.
- Caveats: loader runs to completion within one read op (no partial-read progress model);
  pinned live chunks over capacity -> stays over (pinned wins); decoder stage structural.
- Deferred: real terrain/blo loader adapter, Godot node/MultiMeshInstance3D/Resource +
  call_deferred attach (observer is the hook), real worker threads, rendering/texture
  upload, M0 beach identity check (needs archive).
- Next: step 5 (HUD + minimap) — pure-logic zoom/transform/rect core; then complete step
  2's audio/HUD sinks; step 4 (physics integration) to follow.

### Next-steps step 5 — HUD + minimap (pure-C++ geometry/zoom, complete, verified)
- Subagent added `src/runtime/hud_layout.*` (in jc_runtime; jc_core only) + 22 Catch2
  cases (1371 assertions).
- **Rect layout:** norm_rect_to_px (per-component rounded — the only rounding matching
  the decoded target); kCguiMiniMapNormRect (0.874, 0.00995, 0.112, 0.16) -> (559,5,72,
  77) @640x480 + (1119,7,143,115) @1280x720; decoded panel rects (action/subtitle/
  combat/objective) @640x360 + 1280x720; font name constants (font_hud_medium/
  font_pda_small).
- **Zoom:** JcMinimapZoom (ctor default z=0.5, decoded); target=clamp(1.3-(hspeed-3)/20,
  0.3, 1.3); step verbatim z += (target-z)*dt*(target>z ? 1.2 : 0.1); radius=(rect_w/2)*
  4096/z. No ground clamp, dt is a parameter, asymmetric approach/retreat (1.2 vs 0.1).
- **Markers:** heading-up projection formula + raster inverse round-trip; objective
  outside radius clamps to edge, interest outside skipped, non-finite never placed;
  player centred; compass disc + north-arrow geometry; no vehicle icons (documented).
- **Altitude:** AGL=max(0, y-ground), fill=clamp(AGL/1000, 0, 1).
- Determinism: build_hud_state (JCResult) + hud_state_hash FNV-1a (fixed field order,
  doubles as bit patterns, no maps).
- Decoded: minimap/altitude/panel rects, font names, zoom curve + default, heading-up
  formula, raster inverse, marker policy, glyph factors, north vector, icon extents.
  Native (labelled): px rounding, north-up projection, disc-clamp geometry, pixel
  placement, compass inset, chevron convention. Unknown: padding 0.035, ints 200/70.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 561/561; hygiene 0/0
  (171 files); clang-format clean.
- Caveats: step formula verbatim, no post-step clamp (dt*1.2 > 1 can overshoot [0.3,1.3]
  — documented, recovered z=0.3000006 confirms asymptotic approach); "clamp to edge" is
  a native reading (unit-disc pull-back); two reference resolutions kept as-is.
- Deferred: Godot render layer (Control/SubViewport tile bake, hud_minimap_raster
  additive, road polylines, MultiMeshInstance3D), tile-bake path (a), font rendering,
  recovered-state z match (frame 4230 z=0.3000006 / walk-4600 z=0.8052009 / npc-3000
  z=1.1857022 — need original hspeed sequences; fidelity target), panel rects at other
  resolutions, vehicle icons.
- Next: complete step 2's audio/HUD sinks (both realizers now exist: AudioDirector +
  HUD layout); then step 4 (physics integration).

### Next-steps step 2 (COMPLETE) — world command realizer (all remaining sinks, verified)
- Subagent added `src/runtime/world_command_realizer.*` (in jc_runtime; no new edge) +
  17 Catch2 cases (263 assertions). ONE seam for the 8 remaining sinks (shared report /
  call log / config / state hash); spawn stays separate (different collaborator set).
- **Wiring:** `JCWorldCommandRealizer(JCAudioDirector&)`; `sinks()` wires on_audio/
  on_music/on_hud/on_teleport/on_checkpoint/on_movie/on_invulnerability/
  on_enable_actor (on_spawn left unregistered); `jc_compose_world_command_sinks(base,
  overlay)` merges spawn + realizer wiring.
- **Audio:** play_audio subject -> injected mapping table -> JCAudioPlayRequest resolved
  by BANK SLOT ONLY (bank_slot + sample_index; never filename, decoding-ref §9); bus from
  mapping or forced music; outcomes played/unmapped/error; music start replaces a still-
  active tracked voice (VM apply_music replace semantics); completion tokens filtered to
  mission-input buses (dialogue/music) -> mission input.
- **HUD/status:** JCTransientRuntimeFlags {hud_visible, rico_vulnerable, ai_sighted},
  defaults visible/vulnerable/sighted, NEVER saved; restore_transient_flags().
- **Teleport:** registered teleport points; latest_teleport_destination for the game loop.
- **Checkpoint/movie:** requests/queue recorded with tick (save service / FMV deferred to
  steps 11/10).
- Determinism: report() call log (sink id + effect sequence + tick, invocation order) +
  per-family entries + state_hash() FNV-1a; unhandled kinds retained verbatim (pinned).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 578/578; hygiene 0/0
  (174 files); clang-format clean.
- Caveats: completion-token text for slot-resolved sounds = descriptor name
  (sab:<slot>:<sample>); seam does not advance the director clock (game loop owns it);
  enabled=false / switch_ paths unreachable via the consumer today (mapped + documented).
- Deferred: checkpoint save/restore service (step 11), FMV playback (step 10), Godot
  AudioStreamPlayer/bus layer, actual playback, AI, enable_actor realization.
- Next: step 4 (physics simulation integration) — the last foundational seam; then steps
  8-14.

### Next-steps step 4 (increment) — physics stable ordering + water proxy (complete, verified)
- Subagent added `src/physics/stable_order.*` (new static lib jc_stable_order; pure
  ordinal policy, no Jolt/Godot/clock) + extended `jc_physics_world` (water_proxy flag +
  JcWaterAwarePairFilter) + 14 Catch2 cases (9 stable-order + 5 water-proxy). Existing
  test_physics_world.cpp untouched; prior behaviour bit-identical.
- **Stable ordering (§7.9):** JCPhysicsBodyClass (terrain/static_/player/agent/vehicle/
  prop/ragdoll_part/vehicle_constraint/hinge/ragdoll_joint); decoded bases as constants
  (terrain 0x100000, statics 0x110000+i, player 0x120000, agents 0x130000+i, vehicle
  0x140000, props 0x150000+i, ragdoll parts 0x200000+logical*64+part, vehicle constraint
  0x300000, hinges 0x310000+i, ragdoll joints 0x400000+logical*64+joint);
  jc_stable_ordinal pure -> permutation-stable by construction; jc_stable_effective_
  ordinal; jc_stable_pair_less (pair orientation by effective ordinal + BodyID tie-break,
  total); JCStableOrdinalAllocator (append; seed(cls, highest_restored) -> post-restore
  creation appends logical slots without renumbering).
- **Water proxy:** water_proxy=true -> Jolt object layer 1; JcWaterAwarePairFilter drops
  any pair touching layer 1 at broadphase (logical world keeps handle/transform/broadphase
  tracking, zero contacts). Gate: water-proxy world steps a hull BIT-IDENTICAL (raw
  memcmp) to a water-free world over 240 ticks; control scene proves unflagged planes
  still support.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 592/592 (existing physics
  bit-exact/determinism tests pass UNCHANGED); hygiene 0/0 (178 files); clang-format clean.
- Caveats: world-level permutation gate uses a 7-body synthetic scene (inter-ragdoll
  contacts uncovered — ragdolls deferred); decoded §7.9 ranges can overlap at large
  ragdoll logical indices (totality via body-id tie-break); water proxy excludes from ALL
  collision pairs (query-only buoyancy casts still hit it — intended).
- Deferred: terrain collision heightfield (fidelity decision needed — reference §5.1
  "runtime collision/cache is byte" vs M72 kDrawnU16/kGuestByte unwired; §7.7 Jolt offset
  needs scene_origin; MOPP flatten), ragdolls (11-part/10-joint + native masses +
  GroupFilterTable + warm state), PFX hkBvShape child @0x08 vs bounding @0x04, COM offset
  rules, dynamic storage mesh -> convex hull / static -> MeshShape, capture/mutate/restore
  + cross-process verification (needs step-11 save system).
- Next: step 8 (land vehicles) per plan order; step 11 (saves) to unblock step-4 restore
  verification + the checkpoint sink.

### Next-steps step 11 — saves + checkpoints (complete, verified)
- Subagent added `src/runtime/save_system.*` (in jc_runtime; jc_core only) + 9 Catch2
  cases (537 assertions).
- **Format:** 32-byte LE header (magic "JCSV", format_version=1, header_size, backend_id,
  record_count, payload_size, payload_hash FNV-1a, reserved) + bounded record sections
  (kind u16, schema u16, stable_id u32, payload_size u16, payload). Hard bounds: 4096
  records, 1 MiB payload.
- **API:** jc_serialize_state_records (validate-first, deterministic bit-exact LE, floats
  by IEEE-754 bits); jc_deserialize_state_records (full validation on raw bytes BEFORE any
  record object exists; named-reason JCError, offset = failing byte); jc_state_set_hash;
  jc_apply_state_restore (deserialize + gate + atomic replace; any failure leaves target
  untouched); JCStateRestoreGate {restore_enabled=false DEFAULT-OFF, expected_backend,
  required_mission_id}; refusals named (restore_not_requested/backend_mismatch/
  mission_mismatch).
- **Validation reasons:** bad_magic, unknown_format_version, bad_header_size,
  unknown_backend, reserved_nonzero, truncated_data, excessive_count, excessive_payload,
  hash_mismatch, unknown_record_kind, unknown_schema_version, bad_record_size,
  duplicate_identity, non_finite_value, trailing_bytes, kind_payload_mismatch.
- **Records:** mission_cursor, player_state (health/armour/ammo/weapon), spawn_mask,
  agent_entry, vehicle_entry (stable index), rng_state, checkpoint_immediate,
  checkpoint_delayed (distinct kinds).
- **Checkpoint schema versioning:** per-kind schema_version independent of format version;
  checkpoint kinds v1 (id only, 4 B) -> v2 (id + mission_tick, 8 B); older schema still
  reads (test hand-builds a conforming v1 file); appending v2 did not bump other kinds.
- **Native v1 byte-identity: NOT achievable — fidelity target.** JC26SAVE is named in
  decoding-reference §8.3 but its layout is decoded nowhere in the repo; JCSaves.sav is
  explicitly a different format (not reinterpreted). Test pins the versioned round-trip +
  header constants + documents the target; no v1 layout fabricated.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 601/601; hygiene 0/0 (181
  files); clang-format clean.
- Deferred: real game-state capture/restore wiring (synthetic records only), cross-process
  export/import (opt-in, exclusive-create), JCSaves.sav reinterpretation (never), the
  checkpoint service consuming step-2 recorded requests, multi-schema migration.
- Next: step 13 (broader mission support); steps 8/9/10 (vehicles/water/FMV) are complex/
  partly blocked; step-4 terrain collision needs a fidelity decision.

### Next-steps step 13 — broader mission support (concrete increment, complete, verified)
- Subagent added `src/mission/token_coverage.*` + `src/mission/mission_catalog.*` (in
  jc_mission) + 8 synthetic Catch2 cases + 1 opt-in corpus test.
- **Token coverage audit:** jc_token_coverage_base() + jc_audit_token_coverage(extras).
  63 fixed-order rows: 13 command.* (every WorldCommandKind) + 22 handled token rows (all
  8 VM systems: objective/trigger/timer/relay/counter/dialog/music/spawn) + 7
  deferred-list rows + 20 class-level deferrals + 1 catch-all (token.unmatched.unknown).
  Classifications: 27 handled, 36 named-unhandled. EVERY unhandled row carries a NAMED
  disposition reason; unhandled_unnamed_count must be 0 (base map gates at 0); the
  ceiling only decreases. Canonical FNV-1a hash changes when a token is named. Behaviour
  unchanged — existing silent drops are now NAMED, not re-wired.
- **Mission catalog:** MissionCatalog — add(id, MissionDefinition), find/resolve(id)
  (miss -> out_of_range naming the id), ids() (registration order), canonical_hash().
  Vector + std::map index (no hash-iteration order). NO fabricated A1M1 — grep confirmed
  no A1M1 special-case; the reader was already data-driven (jc_parse_mission parses any
  .bl); the catalog wraps it. Resolves on id (the only stable identity decoded data
  carries).
- **A1M1 green:** all 40 pre-existing mission tests unchanged + passing. New opt-in corpus
  test (JC_GAME_ROOT, self-skips in CI) registers the real a1m1_mission.bl + gates VM
  determinism (two runtimes, identical state_hash). Synthetic catalog->mission->VM smoke
  runs a 9-object reference mission through all 8 systems to completion with zero silent
  drops (unknown token retained verbatim).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 610/610; hygiene 0/0 (186
  files); clang-format clean.
- Caveats: coverage rows are documentation-grade labels of the seam's surface (not decoded
  facts); catalog hash treats registration order as identity (swapped order -> different
  hash); corpus test requires JC_GAME_ROOT.
- Deferred: generic player/AI navigation incl. multi-level interiors (needs route
  planner/evidence), additional decoded mission classes + actor mechanics (needs evidence),
  per-mission acceptance scenarios with named routes (needs route evidence), the
  unhandled-token IMPLEMENTATIONS (vehicles step 8, etc.) — named, not implemented.
- Next: step 14 (optimization + release hardening) — instrumentation/packaging; steps
  8/9/10 complex/blocked, step 12 headless-limited, step-4 terrain collision needs a
  fidelity decision.

### Next-steps step 9 — water/buoyancy/boats (math core, complete, verified)
- Subagent added `src/physics/buoyancy.*` (new static lib jc_buoyancy; links only jc_core
  — keeps the math Jolt/Godot-free, mirroring jc_stable_order) + 26 Catch2 cases (212
  assertions).
- **Buoyancy (exact guest formula):** jc_buoyancy_sphere_cap (depth>r -> 0; depth <= -r ->
  full sphere; else h=r-|d|, C=pi*h^2*(3r-h)/3, V=C or full-C, A=r^2*acos(d/r)-d*sqrt(2rh-
  h^2)); jc_buoyancy_lift = 1000*Boyancy*V*9.82 (+Y); jc_buoyancy_drag normal
  -0.5*A*Drag*|vn|*vn + tangent vt*(-0.5*A*Drag*SideArea*|vt|), skip |v|^2<=1e-4;
  jc_buoyancy_plane_gate strict w > min.y + 0.15; jc_buoyancy_model_from_bytes (pfxBoyancy
  offsets 0x00/04/08/0C, vec4 centres @0x34, LE f32); jc_buoyancy_model_forces -> per-
  sphere forces + sum-V accumulator.
- **Damping tail:** jc_damping_tail_step (dampVal=1000*sumV*1.1+seed, factor=min(1,prev/
  dampVal), next_inv_mass=1/dampVal, inv_inertia=orig*seed/dampVal, no X/Z swap, no
  impulse); jc_damping_tail_force_scale=seed/prev.
- **Integration:** jc_integrate_linear (v += inv_mass*dt*F; v += dt*gravity UNSCALED;
  v *= max(0,1-rate*dt)); jc_integrate_angular.
- **Boat:** jc_boat_prop_point; jc_boat_thrust (normalize(cross(right,axis))*throttle*
  MaxAccel*force_scale, symmetric throttle, strict gate sumV>limit); jc_rudder_curve
  (breakpoints 0,4,8,12,16,20,24,180 -> 0.16..0.8); jc_boat_rudder (gates |v|>0.5 +
  up.y>0.85); jc_sea_vehicle_tail (-dt*FrontArea*Drag*|v|*v).
- **Dispatch:** jc_water_step order Boyancy -> boat (thrust with same-step sumV, then
  rudder) -> tail -> integrate; canonical FNV-1a hash.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 636/636; hygiene 0/0 (189
  files); clang-format clean.
- Caveats: plane-gate sign implemented literally (w > min.y + 0.15; the outward-expansion
  reading is documented, one-line fix if guest truth differs); degenerate cross -> zero
  thrust (native guard); tail rewrites inv_mass from the NEXT step (caller feeds forward);
  rudder has no displacement gate (decoded); rudder-curve domain |x|<=90.
- Deferred: water-body ArrayMesh clipmap (levels 5..12, sea mask, recentre — rendering),
  sea-chassis Jolt dynamic-body setup (RBMDL convex hull, decoded COM pivot, tensor diag
  3.2e6, mGravityFactor 9.82/22), SEVE_008 float+drive verification (needs archive),
  planar reflection/sky/foam/haze.
- Next: step 14 (optimization + release hardening) — instrumentation/packaging; steps
  8/10 blocked, step 12 headless-limited, step-4 terrain collision needs a fidelity
  decision.

### Next-steps step 14 — optimization + release hardening (testable increment, complete, verified)
- Subagent added `src/archive/package_cache.*` (in jc_archive) + `src/runtime/diagnostics.*`
  (in jc_runtime) + 22 Catch2 cases (13 package-cache + 9 diagnostics).
- **Package cache invalidation:** jc_compute_package_cache_key(pc.tab bytes, ordered
  arcs[{name,size,content_hash}], importer_schema, godot_version) -> uint64; canonical
  FNV-1a; ORDER-SENSITIVE (a reordered arc list -> different key); format/parse ("0x" + 16
  lower hex); jc_is_package_cache_valid (both non-zero and equal; 0 = no-cache sentinel).
  Manifest model: JCPackageManifestEntryKind = {generated_resource, manifest} — NO
  original_file kind exists, so the structure cannot carry original content by
  construction; jc_validate_package_manifest_entry rejects absolute paths / drive prefixes /
  backslashes / ./.. / empty segments / paths under source_root; canonical_hash + report.
- **Diagnostics registry:** JCDiagnosticCounter enum = 15 fixed-order counters (archive
  bytes read, package cache hits, jobs, meshes, mesh instances, physics bodies/islands/
  steps/sleeps/contact pairs, audio voices/underruns, movie queue drops, mission ticks,
  checkpoint bytes); caller-supplied mission_state_hash + frame samples (p50/p99/p1-low +
  sim/render/io/attach — fields modelled, zero until fed); add/snapshot/reset/state_hash
  (FNV-1a, doubles as LE bit patterns)/report. No globals, no wall clock.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 658/658; hygiene 0/0 (195
  files); clang-format clean. One opt-in corpus case (real pc.tab + ordered pc*.arc from
  JC_GAME_ROOT, self-skips in CI).
- Caveats: FNV-1a is the repo determinism hash, not cryptographic; report frame values are
  rounded (state_hash is the exact gate); source-root check is pure string logic.
- Deferred: rendering optimization (MultiMesh/chunk batching, async mip/LOD uploads, GPU
  resources after readiness), frame-time p50/p99/1%-low PROFILING (headless can't measure),
  full CI pipeline wiring, SEAM instrumentation wiring (archive/physics/audio/mission feed
  the registry — follow-up; tests feed it synthetically), save migrations, installation
  robustness.
- This completes the testable portion of the next-steps plan. Remaining: step-4 terrain
  collision (fidelity decision) + ragdoll/PFX children, step 8 vehicles (blocked on route
  evidence), step 10 FMV (blocked on FFmpeg/Bink), step 12 parity (headless-limited), +
  Godot node realization. Next feasible increment: the checkpoint service (completes step
  11 — consumes step-2 recorded checkpoint requests at fixed-step boundaries).

### Next-steps step 11 (complete) — checkpoint service (complete, verified)
- Subagent added `src/runtime/checkpoint_service.*` (in jc_runtime) + 17 Catch2 cases (189
  assertions). Completes the checkpoint path deferred in step 11.
- **API:** JCCheckpointService — submit()/submit_all() ingests JCCheckpointRequest
  {checkpoint_id u32, tick u64, kind immediate|delayed} (duplicate ids lifetime-unique ->
  invalid_argument/duplicate_checkpoint_id; bad kind -> unknown_request_kind);
  service_due(current_tick, current_state) -> JCResult<vector<JCServicedCheckpoint>>
  (services all pending requests whose servicing tick <= current_tick, submission order,
  atomically — invalid record set -> named save-system reason, no partial service).
- **Capture:** jc_serialize_state_records(current_state) once per call; every due request
  stores the same blob + jc_state_set_hash + 1-based store sequence in service order.
- **Store:** checkpoints()/find_checkpoint(id) (linear scan, no hash container), pending(),
  state_hash() (canonical FNV-1a over policy + pending + store).
- **Restore:** restore(target, id, gate) forwards to jc_apply_state_restore — default gate
  = DEFAULT-OFF refusal (restore_not_requested, target untouched); unknown id ->
  out_of_range/checkpoint_not_found.
- **Immediate vs delayed + fixed-step boundary:** servicing tick = request tick (immediate)
  or request tick + policy.delayed_delay_ticks (delayed). The delay is a caller-supplied
  LABELLED NATIVE policy knob — decoded value unknown, none fabricated (default 0 =
  identity knob). served_tick = the boundary service_due ran at. Kinds stay distinct end to
  end (matches the save system's checkpoint_immediate/checkpoint_delayed record kinds).
- **Realizer:** consumes an INJECTED list, not the realizer's — report().checkpoints exposes
  JCCheckpointEffect = {tick, sequence} with no kind/id fields; bridging (assign kind+id)
  documented as later integration.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 675/675; hygiene 0/0 (198
  files); clang-format clean.
- Caveats: service_due captures the caller-injected state once per boundary — all requests
  due at one boundary share one blob (distinct captures per boundary need distinct
  service_due calls).
- Deferred: real game-state capture/restore wiring (synthetic records), cross-process
  export/import, save-file I/O (in-memory blobs), the specific delayed delay in ticks,
  direct consumption of the realizer's effect list.
- STATUS: the testable portion of the next-steps plan is COMPLETE (steps 1,2,3,4-inc,5,6,7,
  9,11,13,14). Remaining: step-4 terrain collision (fidelity decision byte-vs-u16) +
  ragdoll/PFX children; step 8 vehicles (blocked on route evidence); step 10 FMV (blocked
  on FFmpeg/Bink); step 12 parity (headless-limited); Godot node realization.

### Next-steps step 10 — FMV + presentation (M11, testable core, complete, verified)
- Subagent added `src/assets/fmv_manifest.*` (new static lib jc_fmv; links only jc_core)
  + `tools/convert_fmv.py` (FFmpeg driver) + 14 Catch2 cases (13 synthetic + 1 opt-in
  corpus).
- **FMV manifest:** JCFmvManifest / JCFmvAudioTrack — schema_version, source path +
  content hash, frame w/h/count, fps as a rational (2997/100), duration, video name/
  size/hash, ffmpeg_version, audio_tracks (EVERY source track, list order significant).
  jc_build_fmv_manifest (derives duration = frame_count*fps_den/fps_num, validates),
  jc_validate_fmv_manifest (JCResult), jc_fmv_manifest_canonical_hash (FNV-1a), JSON
  serialize/parse (strict schema, unknown/duplicate/missing keys rejected).
- **Mission-clock timing:** kJcMissionTickSeconds = 1/120; jc_mission_steps_for_duration
  = llround(d*120); jc_fmv_frame_due_wall_time = wall_start + frame*den/num (no clock
  reads); invariant seam JCFmvPlaybackCursor (presentation only, latches finished) vs
  JCFmvMissionClock — no code path connects them; test asserts the clock stays 0 after
  decoding all 2470 frames ("decode never advances mission state").
- **Conversion driver (tools/convert_fmv.py):** ffprobe enumerates streams -> video
  (binkvideo) + ALL audio streams mapped by source index (audio-<index>.wav at native
  rate/channels, pcm_s16le); FNV-1a-64 source hash -> build/import/video/<16hex>/;
  metadata.json in the exact C++ schema; idempotent (never re-encodes an intact output).
- **Reference run:** M01Outro.bik -> build/import/video/e5dbfbd6b8d4ec6e/: video.webm
  9,836,453 B (VP8 1280x720, 52.152 s, decodes clean), 5 wavs (audio-1 @48k, audio-2..5
  @44.1k, stereo), metadata.json (frame_count 1563, fps 2997/100, 5 track mappings +
  hashes). Round-trips through the C++ parser. Mission steps: 82.416 s -> 9890, 52.152 s
  -> 6258 (exact). Second run = up-to-date, metadata byte-identical.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 689/689; hygiene 0/0
  (203 files); clang-format clean. Corpus test self-skips without JC_GAME_ROOT.
- Caveats: libvpx is not bit-exact across re-encodes in this FFmpeg build (driver never
  re-encodes an intact output dir; manifest hashes record actual bytes; audio wavs ARE
  deterministic). x264->mp4 is deterministic but departs from video.ogv|webm.
- Deferred: frontend menu flow, mission-runtime wiring of the invariant, sequence fades,
  settings/save slots, Godot VideoStreamPlayer playback seam (headless cannot verify
  playback), M01Intro + the other 44 movies (only M01Outro converted).
- Next: step 4 terrain collision (D1 resolved = byte collision + u16 drawn), then step 8
  vehicles (D2 = port the native planner), step 12 render parity (frontend-verified).

### Next-steps step 4 (remainder) — terrain collision (complete, verified)
- Subagent added `src/physics/terrain_collision.*` (new static lib jc_terrain_collision;
  links jc_core + jc_assets) + extended `jc_physics_world` (JCPhysicsTerrainDesc +
  add_terrain_heightfield) + 15 Catch2 cases.
- **Byte heightfield (resolution D1):** byte collision heights (§5.1 decoded). byte =
  floor(h/7.0000005) clamped [0,255]; range/scale [0, 1785.0001] m @ 7.0000005 m/step;
  in-range per-node error [0, 7.0000005) m (collision never above analytic; truncation =
  guest's truncating chain). Builder measures realized error; test asserts <= bound. Jolt
  substrate adds <= ~0.0272 m (global 16-bit) + negligible per-block 16-bit (mBitsPerSample
  = 16, labelled native).
- **Resample:** resample_2x (512x512 @ 64 m -> 1023x1023 @ 32 m); original nodes copied
  bit-exactly, midpoints bilinear (fixed float order).
- **scene_origin/jolt offset:** jc_terrain_collision_terrain_origin (from terrain data,
  never guessed, D1); jc_terrain_collision_jolt_offset = terrain.origin - scene_origin
  including -scene_origin.y (§1007 verbatim).
- **Jolt heightfield:** JCPhysicsWorld::add_terrain_heightfield (static body at the §1007
  offset, default object layer so it collides, stamped ordinal terrain slot 0x100000).
  Cap 4096 samples. Water-proxy exclusion untouched.
- **Determinism/bit-exactness:** resample + build bit-exact across identical inputs
  (memcmp); world recreation AND creation-order permutation bit-exact (transform memcmp) +
  canonical FNV-1a state hash equality.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 704/704 (existing physics
  bit-exact/determinism tests pass UNCHANGED); hygiene 0/0 (206 files); clang-format clean.
- Caveats: byte truncation carries up to ~7 m systematic downward bias vs the analytic/
  drawn surface — the documented guest behavior; the u16 overlay stays separate (step 12).
  scene_origin is caller-supplied (default zero); the world assembler supplies the real
  scene anchor later. kReworkU16 heights can exceed the byte range by <= 6.97 m (clamp).
- Deferred: PFX hkBvShape child shapes, ragdolls, u16 DRAWN overlay (rendering, step 12),
  terrain-detail shader, MOPP flattening, per-quad material list, §7.6 filtering.
- Next: step 8 vehicles (D2 = port the native planner), then step 12 render parity.

### Next-steps step 8 (part 1) — native route planner (complete, verified)
- Subagent added `src/physics/route_planner.*` (new static lib jc_route_planner; links
  jc_core + jc_assets) + 20 Catch2 cases (294 assertions). Placed in src/physics/ — a
  collision-space planner beside terrain_collision/capsule_controller; later step-8
  pieces consume its routes.
- **Ported from the original source (resolution D2):** jcause/remaster/src/viewer/
  route_planner.{hpp,cpp} — same grid/A*/direction order/cost form/tie-breaks (lower
  grid index)/smoothing/anchoring/FNV hash; original tests adapted. Retry-tier POLICY
  decoded (§7.13), implementation native (original tier code not in the ported source).
  Road-bias raster (<=35% discount within 24 m) + follow diagnostics ported. Labeled
  NATIVE everywhere — never an original patrol graph.
- **API:** jc_plan_vehicle_route(terrain, slot, start, goal, obstacles, roads?, config)
  -> JCResult<JCRoutePlan>. Ported order: clear straight segment wins -> .rds road
  preference when served (decoded envelope: blocked-direct connector <=260 m / total
  <=2x+400; clear-direct <=40 m / <=1.15x+30; every road segment terrain/OBB-checked)
  -> 10 m grid A* (400k cells, 6 km range, 36 m margin, climb/descent tan 1.35, slope
  weight 2, footprint 1.15/2.0/0.55, cell growth x1.25 reported as cell-limit) -> greedy
  smoothing rechecking every segment. Ground = jc_terrain_sample_bilinear.
- **Retry tiers:** jc_plan_vehicle_route_with_retries — base (goal-disc nearest-free-
  cell endpoint + exact-goal anchoring) -> tier 2 zero-inflation half-cell -> tier 3
  nearest-reachable closed cell + exact goal. retry_tier on the plan; failures
  structured (no-path/goal-blocked/start-blocked/cell-limit/degenerate), never fabricated.
- **jc_plan_road_route:** .rds graph Dijkstra ((cost,id) open set, snap 180/60 m,
  connector weight 1.5, junction penalty 2). jc_route_plan_hash FNV-1a. Recovery climb
  ladder constants (0.9 / 0.6 after 4 stucks / fallback 1.35).
- **Determinism:** no clock, no unordered containers; A*/Dijkstra open sets (cost,
  index)-ordered; identical inputs -> bit-identical points + hash; perturbed goal ->
  different hash.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 724/724; hygiene 0/0
  (209 files); clang-format clean. Opt-in corpus gate ran against the real install:
  A1M1 road route ok (road_length >2500, turns >=10, points >=100, offroad_start 4.62 m
  vs original expected 4.6). Self-skips in CI.
- Caveats: terrain input is TerrainHeightfield + jc_terrain_sample_bilinear (slot
  Planner), not the byte JCTerrainCollisionHeightfield (matches original height_at
  semantics + capsule precedent). Tier-2 plans are zero-inflated end-to-end (gap
  squeezing, flagged by retry_tier).
- Deferred (LATER step-8 pieces): native RPM/clutch model from .pfx, Jolt
  VehicleConstraint backend (steering negate, clutch max(derived,100) stand-in),
  seats/mounts, stuck-reverse driving-loop recovery.
- Next: step 8 part 2 (RPM/clutch model + VehicleConstraint backend + seats), then step
  12 render parity.

### Next-steps step 8 (part 2) — land-vehicle engine model + VehicleConstraint (complete, verified)
- Subagent added `src/physics/vehicle_engine.*` (new static lib jc_vehicle_engine; links
  jc_core only, Jolt-free) + extended `jc_physics_world` (add_vehicle / set_vehicle_input /
  engine-state setters, purely additive) + 20 Catch2 cases (synthetic fixtures only).
- **Engine model (decoded §7.4/§7.12):** jc_pfx_decode_vehicle_engine_curves (peak/torque/
  resistance fractions, RPM min/opt/max, clutch slip, primary/reverse/gear ratios, shift
  RPMs, clutch delay, wheel radius; bounds-checked, structured rejection); jc_vehicle_engine_
  step — gear demand -> one shift/step -> ratio/slip/engagement/torque/axle_force -> RPM
  update + clamp. f_r clamped <=0.95; T_net = peak*f_t*(1-f_r); negative throttle -> reverse
  gear -1; Sheldon launch arithmetic (262.5 Nm, engagement 0.5, ~7153 N axle force).
- **Labelled native:** engine inertia 0.5 + damping 0.2 (Jolt defaults, not authored);
  ±0.05 reverse threshold, opt/min shift fallbacks, idle-at-rpm_min (native policy);
  clutch stand-in strength = max(derived,100) floor (native; five derived forms failed, no
  refit without Havok evidence).
- **Jolt VehicleConstraint (real constraint, not a fake):** add_vehicle builds the chassis
  through the existing add_body path; WheeledVehicleController, 4 ray-cast wheels;
  axle_force -> PostCollide wheel torque (half per driven wheel, §7.12); steering sign
  negated at the call site ONLY (M33); nonzero input wakes the chassis (M30); native mode
  (default) mutes the Jolt engine (labelled override) and disengages the Jolt clutch with a
  1e-6 epsilon (Jolt asserts strength > 0; no division-by-strength in the solve, solver-
  safe). Springs kN/m + kN*s/m scaled max(1,|g|/9.81) clamped [1,3] (Jeep 2.38 Hz readback).
- **Determinism/bit-exactness:** identical inputs -> identical engine + constraint state +
  canonical hash (memcmp); bit-exact recreation. Existing physics bit-exact/determinism
  tests pass UNCHANGED.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 744/744; hygiene 0/0 (212
  files); clang-format clean.
- Caveats: jolt_engine mode is reference-faithful but not oracle-verified in this increment
  (no route run); native mode is the gated path. Epsilon-clutch workaround labelled in code
  + contract; revisit if Havok lock evidence lands. tire_max_friction stays raw
  (diagnostic-only). omega->wheel seeding deliberately not done (would fight the tire
  solver; labelled, deferred).
- Deferred: seats/mounts, driving-loop integration, shift-point refit (needs Havok
  evidence), real-vehicle JC_GAME_ROOT gate (needs prototype string-field linkage §2.6).
- Next: step 12 render parity (frontend-verified), then step 4 remainder (PFX hkBvShape
  children, ragdolls).

### Next-steps step 4 (remainder, stage 2) — PFX deferred shape classes (complete, verified)
- Subagent extended `src/physics/pfx_shape_mapping.*` + `jc_physics_world` (new `mesh`
  shape kind) + 14 Catch2 cases. Implements the stage-2 deferred shape classes; the base
  mapping (sphere/capsule/convex, COM rule D3, plan/ordinals/populate) is unchanged.
- **hkExtendedBvShape/hkBvShape:** detailed child @0x08 = collision, bounding @0x04 =
  broad-phase/plane-gate ONLY (records bounding_object + bounding_broad_phase_only).
  Selection follows the original remaster pointer semantics (child @0x08 used when it
  resolves to a shape-class object, else bounding fallback). The bounding proxy never
  becomes collision geometry.
- **hkStorageMeshShape:** triangle soup; dynamic -> convex hull, static -> MeshShape
  (chosen by jc_pfx_motion_kind). The mesh->MeshShape/convex-hull path is fully
  implemented + tested (this class DOES serialize geometry; 56 shipped instances).
- **hkMoppBvTreeShape (one-leaf):** bounded MOPP VM walk (0x30-byte frame + big-endian
  bytecode) + one-leaf flatten; sorted-unique terminal keys (vector+sort+unique, no
  hash/map iteration). Missing/malformed code -> decoded-child fallback (original's
  documented behavior). >1 terminal -> deferred.
- **hkMeshShape (deliberate, evidence-based deviation):** fixed part decoded
  (radius/scaling/12 subpart headers/numBits, bounds-checked) but reported deferred —
  decoded evidence (§7.3 "host buffers are not serialized", zero shipped instances) says
  its geometry does not exist in serialized form; fabricating an inline layout would
  contradict "layout comes from executable reflection." NOT a shortcut.
- **MeshShape addition:** JCPhysicsShapeKind::mesh + mesh_vertices/indices/materials;
  built via Jolt MeshShapeSettings(VertexList, IndexedTriangleList); STATIC-only (add_body
  rejects dynamic mesh — dynamic storage meshes route to convex hull since Jolt MeshShape
  has no mass properties, §7.7). Authored material bytes preserved verbatim but NOT
  instantiated as Jolt materials (labelled native; all triangles material 0).
- **COM rule applied** to the new shapes (shape offset -c, mesh shift +c; D3).
- **Determinism/bit-exactness:** identical payloads -> identical plans/descs + canonical
  hash; world build+step bit-exact. Existing physics bit-exact/determinism tests pass
  UNCHANGED.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 758/758; hygiene 0/0
  (212 files); clang-format clean.
- Caveats: opt-in corpus gate not exercised (no JC_GAME_ROOT); MOPP opcodes beyond the
  tested subset (jumps 0x05/0x06/0x70, terminal-offset 0x09-0x0B, splits 0x20-0x25, bounds
  0x26-0x28) are faithful ports of the validated reader but only single-terminal/split
  paths are unit-covered.
- Deferred: ragdolls (11-part/10-joint), collision filters (§7.6), sleep/warm state,
  buoyancy, full MOPP multi-leaf expansion, hkMultiSphereShape.
- Next: step 12 render parity (frontend-verified), then ragdolls (last step-4 remainder).

### Next-steps step 4 (remainder) — ragdolls (complete, verified)
- Subagent added `src/physics/ragdoll.*` (new static lib jc_ragdoll; links jc_core only,
  Jolt-free) + extended `jc_physics_world` (add_ragdoll, warm-state capture/restore,
  velocity setters) + `save_system` (JCRecordKind::ragdoll_warm_state) + 11 Catch2 cases
  (4004 ragdoll assertions). Split: pure model/warm-state/serialization in jc_ragdoll
  (unit-testable without Jolt); Jolt wiring in jc_physics_world (the Jolt TU).
- **Ragdoll model (decoded §7.11 topology):** 11 dynamic bodies (pelvis/torso boxes, head
  sphere, 4 arm + 4 leg capsules; root = pelvis) + 10 JPH::SwingTwistConstraint (spine,
  neck, shoulders, elbows, hips, knees) via the vehicle/constraint path. Stable ordinals:
  part 0x200000 + logical*64 + part, joint 0x400000 + logical*64 + joint (decoded §7.9);
  joint priority = joint ordinal + SetStableOrdinal stamp -> permutation-stable solver
  order. Existing fixed step (1/120 s, gravity (0,-22,0)) reused.
- **GroupFilterTable:** per instance one GroupFilterTable(11), all 55 intra-instance part
  pairs DisableCollision -> self-collision DISABLED, collides with other ragdolls +
  groupless bodies. Pure mirror jc_ragdoll_group_pair_can_collide.
- **Versioned warm state:** JCRagdollWarmState — fixed-size self-contained blob (magic
  "JCRW" + v1 + payload size + FNV-1a payload hash; 2428 B). Holds per-part pose/lin+ang
  velocity/activation, per-joint point/twist/swing/motor lambdas (real GetTotalLambda*
  reads), previous_dt; reserved zero slots for contacts/sleep spheres/capsule/vehicle
  history (§7.9 slot list). NO Jolt IDs/SaveState: identity = logical_index + lane indices
  only (proven: two worlds with shifted body handles -> byte-identical blobs). Restore
  fail-closed on lambda mismatch (pinned Jolt has no lambda setter).
- **Save integration:** JCRecordKind::ragdoll_warm_state (schema v1, fixed payload = blob);
  existing kind values/bytes UNCHANGED. Flows end-to-end through serialize/checkpoint/
  apply-restore (tested).
- **Provenance:** decoded = 11/10 topology + shape kinds + swing-twist + GroupFilterTable
  self-collision (§7.11), ordinal ranges + logical bound (§7.9), warm-state slot list
  (§7.9). Native (labelled) = all masses/damping/friction/restitution, rest-pose layout,
  pivots/axes/limits ("labelled defaults, not decoded rig values"); self-collision = every
  intra-instance pair (wider than Jolt parent-child-only).
- **Determinism/bit-exactness:** recreation/permutation bit-exact over fixed steps incl.
  inter-ragdoll contacts (side-impact gate: B charges A; contact proven by bit-wise
  difference vs single-ragdoll controls + A displacement > 0.05 m); capture/mutate/restore
  == uninterrupted continuation. Existing physics bit-exact/determinism tests pass UNCHANGED.
- **Verification (orchestrator re-ran):** `ctest --preset debug` 769/769; hygiene 0/0 (215
  files); clang-format clean.
- Caveats: restore valid for capture -> mutate/restore WITHOUT stepping -> continue;
  stepping past capture moves lambdas/contact cache -> restore fails closed on the lambda
  check (bit-exact rewind of solver-internal state would need a Jolt patch; forbidden
  SaveState path excluded). Restore never wakes a captured-sleeping part. No corpus gate:
  shipped assets contain no ragdoll constraint set (§7.11).
- Deferred: ragdoll-driven animation blending, NPC integration, ragdoll<->vehicle history
  beyond the slot, per-body material assignment, joint-lambda write-back on restore,
  contact-manifold/sleep-sphere capture (pinned Jolt public API doesn't expose them).
- Next: step 12 render parity (frontend-verified) — the last remaining step.

### Next-steps step 12 (part 1) — material/render parity: shader translation (complete, verified)
- Subagent added `godot/shaders/` (17 `.gdshader` + README.md) + `godot/scripts/shader_library.gd`
  (headless loader/parse-check). No existing script/scene/test/.gdextension touched.
- **Families translated (all `shader_type spatial`, cull_back/unshaded/fog_disabled —
  decoded programs carry their own light, no fog term; NO universal PBR):** terrain ps_1.1
  composition (jc_terrain_ps11, VS 0x20995740/PS 0x209952e0, dp3/sub_x2_sat/mul_x2/mul_sat/
  lrp + decoded sun); Diffuse/DiffuseAlpha/DiffuseVertexColors/VegetationDetailVertexColors
  (jc_diffuse); DiffuseBump/DiffuseVertexColorsBump (jc_diffuse_bump, switch uniform);
  Facade/FacadeBump (jc_facade/jc_facade_bump, env cube); Window (jc_window, fresnel
  g=(1+d)^2, f=1-(g^2+(1-g^2)*0.05), ndh^20); Chrome (jc_chrome, sphere-UV cube tap);
  CarPaint (jc_carpaint, w=min(g^3+(1-g^2)*0.1,0.7), +0.08*spec); Specular (jc_specular,
  ndh^16); Vegetation (jc_vegetation_bump/jc_vegetation_tex1a); Decal (jc_decal, Poster/
  Alpha/Overlay/Faction); Skinned (jc_skinned, 13 *Skinned* names VS39..54 — CPU->GPU
  skinning = labelled native policy change); Emissive (jc_emissive, unlit texel*const);
  Water (jc_water, frame-4230 verdict 2*v0, planar reflection optional uniform default
  off); Shadow mask (jc_shadow_mask, coverage write only); Terrain-detail overlay
  (jc_terrain_detail_overlay, TerrainDetailHighEnd ps 0x20983850, 0.6+0.4*mask sign fix
  N10.34, 2x3 tiles/128x192 m/17x17 verts/mip2 as uniforms).
- **Decoded values encoded + evidence:** sun travel (-0.293697,-0.813998,-0.501149),
  to-sun (0.293697,0.813998,0.501149), diffuse (0.386907,0.360614,0.350512), ambient
  (0.276105,0.295636,0.272198) — §5.2 + jcause remaster/assets/terrain.hpp kTerrainSunLight4230;
  terrain c3/c4/c6/c7, water c8/c9, overlay c20, env-cube record 4021725589 (128² DXT1
  six-face), t1/t3/stage0 records. NO fabricated values — undecoded items labelled
  native/fallback (water out.a nz source unknown; CarPaint c4 native white approx §5.7;
  LightColor default white, capture was (0,0,0)).
- **Verification (orchestrator re-ran):** Godot 4.4 headless `--import` exit 0; shader
  parse-check 17/17 PASS (dummy-renderer shader_set_code type-checks GLSL — round 1 caught
  a real vec3×vec4 error in jc_diffuse_bump + invalid default_white/black hints, both
  fixed; final clean); existing Godot suite 27/27 pass; main.tscn/scripts/.gdextension
  intact; C++ hygiene 0/0 (234 files). Import-generated .uid artifacts removed.
- Caveats / frontend-verify: pixels vs frame-4230 baseline (16.3561/0.604380/19.6193);
  COLOR for meshes without color streams assumes 0; water SCREEN_UV Y orientation vs oT1;
  bind decoded env-cube record + mask white-clear at wiring; TBN normal-map path needs mesh
  tangents (geometric-normal fallback otherwise); pass routing (transparent pipeline,
  cutoff-vs-blend/additive) is a wiring-time material choice (README documents mapping).
- Deferred: frame-4230 ROI + PSNR/SSIM metric gates (GPU/frontend), minimap runtime tile
  bake (runtime), material .tscn/scene wiring beyond the library reference, planar-
  reflection pass, receiver-side mask tap + light matrix (runtime), Road family (§5.7
  generic path only), VegetationTex1 PS95 (pending COLOR0 capture), billboard (CPU expand).
- Next: step 12 parts 2/3 (frame-4230 gates + minimap tile bake) are frontend/runtime-
  verified (user runs them); the plan is otherwise exhausted.

### Next-steps step 12 (part 3) — minimap runtime tile bake: investigation verdict (NOT decodable, equivalent kept)
- Subagent investigated the guest 8×8 512² render-target tile path. VERDICT: NOT DECODABLE.
  Kept the existing labelled ramp+raster+roads equivalent UNCHANGED; added a comment-only
  decision record (23 lines) to src/runtime/hud_layout.cpp (orchestrator verified the diff
  is comment-only — zero non-comment added lines).
- **Evidence:**
  - jcause-rework/docs/m79-minimap-draw-path.md (N9.35f): base = 64 runtime RT tiles (8×8
    of 512², one per 4096 m cell of the 32768 m island); "not a shipped texture and not a
    shader ramp." Only composition scaffolding decoded (CreateChildren 0x755ee0 grows
    this+0x170 to 64 CGuiImageObjects; DrawMap 0x751c30 span 4096.0; per-tile rotated quads
    0x7528a0; island-bounds cull [0xd9ab58]/[0xd9ab5c]; tile texture from renderer manager
    [0xd4d3d8]). Tile-bake INTERNALS (top-down terrain pass vs CPU splat, resolution,
    refresh) sit behind [0xd4d3d8] (0x520060/0x520180/0x520110) and "was not traced in
    M79"; NO m80 doc exists. Roads have no draw call (tile content, untraced).
  - m76-minimap-compositing.md: full SARC census (all 3,309 containers) — only 6 "map"-named
    DDS ship; "no other candidate texture"; hud_minimap_raster.dds (8×64) = "dark gradient
    strip, not a base raster"; map_ocean.dds = single colour (107,130,99).
  - Guest exe (read-only strings): only GUI\HUD\hud_minimap_mask.dds + GUI\PDA\map_ocean.dds
    — no tile asset names anywhere.
  - justGODOT docs/decoding-reference.md §6.2/§11/§12.13: tile-bake internals "remain
    unknown"; ramp+raster+roads is a "labelled native equivalent."
- **Why not decodable (per the task's definition):** tile CONTENT cannot be reproduced
  deterministically from decoded data — the bake that fills each 512² RT is unknown. A CPU
  tile compositor fed by decoded heights/roads would be a FABRICATED bake (explicitly
  forbidden). What IS decoded (grid scaffolding + zoom curve) already ships as pure logic in
  hud_layout (step 5). GPU render-target work is deferred by the task itself.
- **Verification (orchestrator re-ran):** diff comment-only; build ok; `ctest --preset debug`
  769/769 UNCHANGED; hygiene 0/0 (234 files); clang-format clean.
- What could flip the verdict: an M80-style trace of the renderer bake behind [0xd4d3d8] +
  island-bounds writers. Until then the ramp+raster+roads equivalent (decoding-reference
  §6.4) stands as the labelled base.
- Next: step 12 part 2 (frame-4230 PSNR/SSIM gates + HUD ROI baselines) is frontend/GPU-
  verified (user runs it); the plan is otherwise exhausted.

### Next-steps step 12 (part 2) — frame-4230 metric gate tool (complete, verified) — PLAN EXHAUSTED
- Subagent added `tools/frame4230_gate.py` (headless metric-gate tool, Python 3 stdlib-only)
  + `tests/python/test_frame4230_gate.py` (28 self-checks, synthetic only). The gate needs a
  rendered frame (GPU/frontend); this deliverable is the headless METRIC COMPUTATION +
  baseline comparison + run procedure.
- **Language: Python 3, stdlib only.** No PIL/numpy/skimage/cv2 (verified, Python 3.15).
  Required formats — binary P6 PPM (oracle capture) + non-interlaced PNG (Godot screenshots)
  — decode with stdlib zlib/struct alone. Repo precedent: check_hygiene.py is stdlib-only.
  PNG reader: bit depths 8/16, color types 0/2/3/4/6, CRC-verified, alpha dropped, Adam7
  rejected with a clear error.
- **Metric API — exact mirror of tools/render_compare.py** (the tool that produced the
  baselines, jcause-rework tree, READ-ONLY): psnr = 10*log10(255^2/MSE) over every RGB
  channel (inf if equal); ssim = single global window on Rec.709 luma (0.2126/0.7152/
  0.0722), population mean/var, C1=(0.01*255)^2, C2=(0.03*255)^2 — the baseline convention
  is the GLOBAL form, NOT Wang et al. 11x11 local windows (cited); mean_abs = mean |a-b|
  over channels (an ERROR, lower is better). Regions: full, world (minus decoded minimap
  540,0,100,112 + player 240,170,165,310), named ROIs terrain/water/shadow/hud + decoded
  beach (y20..139)/interior (y160..479) bands. ROIs normalized -> scale to any capture.
- **Baselines encoded** (data + provenance): composition+sun 16.3561/0.604380/19.6193 (gate
  target), stand-in 16.3449/0.555720/22.4097 (worse reference). Evidence: jcause-rework/
  docs/m11-terrain-composition.md re-measure table + decoding-reference.md §5.2. Gate: psnr
  >=, ssim >=, mean_abs <= composition+sun; boundary inclusive; --baseline selector.
- **Reference FOUND:** frame-4230 oracle at jcause/out/render-origin/oracle-sw-4230.ppm
  (640x480 P6, SHA-256 fe59a861...01eb88 — matches m11-doc citation). Not in repo / not
  under JC_GAME_ROOT ("not committed" per doc) -> no in-repo default; tool default lookup
  $JC_FRAME4230_REFERENCE, else --reference. Original tree untouched (read-only).
- **Run procedure:** reference = oracle PPM; rendered = Godot frontend capture (NOT headless)
  of the frame-4230 camera (eye (14803.628,123.680,-13790.794), target (14607.6937,
  -103.3252,-13799.6454), FOV 65, per decoding-reference §5.2/§7), 640x480 PNG; then
  `python3 tools/frame4230_gate.py --rendered frame4230.png --reference oracle-sw-4230.ppm`.
  Exit 0 PASS / 1 FAIL / 2 error. Non-640x480 input flagged "indicative only".
- **Verification (orchestrator re-ran):** self-test PASS; unittest 28/28 OK (known-value
  PSNR/SSIM/mean, hand-computed SSIM recheck, PNG/PPM round-trips incl 16-bit + CRC/
  interlace rejection, ROI independence, world-exclude count 244850 = decoded
  compare-world.json count, gate pass/fail/boundary/direction, determinism, CLI exit codes);
  cross-validated vs render_compare.py BIT-IDENTICAL on synthetic pairs; end-to-end with the
  real oracle (near-identical render -> PASS exit 0; oracle-vs-oracle ROI table correct);
  `ctest --preset debug` 769/769 no regression; hygiene 0/0 (236 files).
- Caveats: ROI rects terrain/water/shadow labelled APPROX (decoding-reference has no
  screen-space metric rects; water uses the unnamed y140..159 band; shadow derived from the
  1024^2 mask-texture bbox); hud/beach/interior DECODED (cited). All need frontend
  confirmation; overridable via --roi/--roi-config. SSIM/PSNR/mean conventions mirror
  render_compare.py (the baseline-producing tool); re-verify against baselines once a real
  frame exists (PNG vs PPM / color management).
- Deferred (needs rendered frame / GPU / frontend): the frame-4230 render itself; shadow-mask
  1024^2 X8R8G8B8 receiver-UV verification; TerrainDetailHighEnd overlay pixel check. The
  tool computes their ROI metrics the moment a frame is supplied.
- NEXT: none — the plan is EXHAUSTED. Remaining acceptance (frame-4230 render, shader pixel
  parity vs the 16.3561/0.604380/19.6193 baselines, minimap) is frontend/GPU-verified; the
  user runs it with the tools + procedure above.

### Godot spawn-realization node wiring — deferred seam (complete, verified)
- Subagent added `src/extension/spawn_bridge.*` (new Godot class JCSpawnBridge + pure seam
  jc_spawn_placement) + the `.rbm`-bytes fix in `spawn_realizer` + `register_types.cpp`
  registration + CMake link jc_runtime->just_godot + 6 new tests. This is the deferred
  follow-up named in spawn_realizer.hpp (lines 54-59): JCSpawnResult -> scene nodes.
- **.rbm-BYTES FIX (jc_runtime, pure C++):** JCSpawnMeshData gains
  `std::vector<std::uint8_t> rbm_bytes` (labelled decoded); the realizer stores the exact
  resolver payload for the selected level (rbm_result.value()) verbatim. A skip carries no
  bytes (nothing fabricated); jc_runtime stays Godot-free. Closes the gap: JCActorBridge/
  JCMeshBridge need RAW `.rbm` bytes but the realizer only produced the parsed RbmModel.
- **Spawn bridge (src/extension, Godot-facing):**
  - Pure seam jc_spawn_placement(JCSpawnResult) -> JcSpawnPlacement: position verbatim
    (float->double), yaw RADIANS->DEGREES (MissionTransform.yaw is radians, the actor
    bridge takes degrees), actor_name = `.epe` basename-without-ext + "_" + spawn_index
    ("HERO.epe" spawn 3 -> "HERO_3"; empty epe -> "actor_<index>"), kind =
    jc_actor_kind_name ("agent"/"vehicle"). Non-authored point keeps zero values.
  - realize_spawn(result, parent, allow_skinned): builds transform Dictionary
    {position:[x,y,z], yaw:deg}, feeds result.mesh.rbm_bytes to the owned JCActorBridge::
    spawn_actor, returns a report Dictionary. Empty mesh bytes -> structured
    invalid_argument, never a placeholder.
  - realize_report(report, parent, allow_skinned): one entry per outcome in root order —
    spawned -> realize_spawn; skipped -> status:"skipped" + labelled skip_reason + the
    step's structured error, no node.
  - Script-facing binds: despawn_actor(handle), actor_count(). realize_* are NOT bindable
    (JCSpawnResult/JCSpawnReport are pure C++, not Variants) — the in-dylib C++ API.
  - Full realizer setup (MissionDefinition from `.bl` + EntityRegistry + JCAssetResolver)
    DEFERRED + documented as the remaining seam (unbounded for this increment).
- **register_types.cpp:** ClassDB::register_class<JCSpawnBridge> in
  initialize_just_godot_module. **CMake:** just_godot links jc_runtime (Jolt-free spine) +
  spawn_bridge.cpp. Exported-symbols list UNTOUCHED — `nm -gU` confirms the dylib exports
  only _just_godot_library_init (Jolt-collision hygiene preserved).
- **Verification (orchestrator re-ran):** `ctest --preset debug` 775/775 (769 existing + 6
  new); hygiene 0/0 (239 files); clang-format clean; dylib exports only the entry symbol;
  extension loads headlessly (`--import` exit 0); ClassDB.class_exists("JCSpawnBridge")=true
  + JCSpawnBridge.new() OK + actor_count()=0 + despawn_actor(9999)->invalid_argument (now a
  permanent smoke.gd guard); Godot suite 27/27; shader parse 17/17.
- Caveats: `ld: warning: ignoring duplicate libraries` at dylib link is benign (static-lib
  transitive duplication; jc_runtime adds jc_assets/jc_mission dupes). realize_spawn's node
  path can't be driven from GDScript (C++ types) — covered by pure-seam tests + frontend.
- Deferred: running-scene orchestration (level-load/trigger driving + the
  MissionDefinition/EntityRegistry/AssetResolver setup), animation/mount playback, MultiMesh
  batching, despawn-on-checkpoint, AI behaviour.
- Frontend-verify: actor node appearance/placement in a RUNNING scene (GPU pixels,
  materials, yaw orientation) — i.e. driving JCSpawnBridge::realize_spawn/realize_report
  from game-scene C++ orchestration with a live JCSpawnRealizer.
- NEXT: none — the forward plan AND the deferred seam are exhausted. Remaining acceptance is
  frontend/GPU (frame-4230 gate, shader pixels, running-scene spawn placement).

### Full-playability plan (investigation + docs/playability-plan.md)
- Audited the current tree against "full playable, including visuals": the headless
  core is complete (775 ctest, 27 GDScript, 17 shaders parsing) but the running game
  does not exist yet — godot/scenes/main.tscn is a bare Node with game_root.gd
  (manifest/log/tick). The extension classes are data bridges, not a game.
- Wrote docs/playability-plan.md: definition of done (A1M1 end-to-end + breadth),
  audit tables (what exists headless / what is Godot-wired / deferred items in code),
  gap list G1-G25, workstreams W0-W13 with detailed tasks + acceptance, milestone
  ordering P0-P7, verification gates, open questions (handoff candidates) and
  cross-cutting constraints.
- Key gaps recorded: no game session/orchestration, no mission->world content
  mapping (research item), no Godot input/camera, no skinned character + animation
  playback, no mission gameplay wiring (45 unhandled A1M1 tokens; trigger volumes;
  sequencer/teleport/movie/checkpoint), no combat/weapons/damage/AI, no vehicle
  seats/drive/mounted gun, no water render/swim, no HUD nodes/HUD data, no audio
  playback, no FMV playback/menus, no save/load UI, no terrain/sky/vegetation/
  shadows/particles rendering, no streaming in Godot.

### P0 Step 1 — W1.2/W1.4b mission->world mapping ported (mission_world_map)
- Ported jcause mission_catalog cover-blo-instances rule to pure C++:
  src/mission/mission_world_map.{hpp,cpp} (jc_collect_mission_positions,
  jc_mission_terrain_rect, jc_build_mission_scene_index, jc_nearest_scene,
  jc_mission_attach_plan, jc_sibling_cgd_specs, jc_map_mission_world).
- Scoring: covered-within-100m desc, nearest asc, basename asc; min_cover
  2 (or 1); ws_/smt_province/test_ excluded; unresolved -> labelled
  deterministic-fallback st_sea_puertoprimobeach.blo. Attach table (A1M2,
  A3M15, A3M20, A2M16, A2M09) + sibling-.cgd fallback (A3M19 rule).
- Terrain rect: floor/ceil of (min/max - -16384)/64 +/- 1, clamp 0..511.
- Provenance: NATIVE derivation over decoded inputs; guest .blo loader
  unexecuted (stated once in header). mission.level never read.
- Tests: tests/cpp/test_mission_world_map.cpp, 11 cases (10 synthetic +
  1 opt-in corpus). Corpus pin verified byte-identical to
  jcause/out/step16/a31/run.log: A1M1 -> st_sea_puertoprimobeach.blo,
  distance=1.276, matched_positions=31, fallback=0, rect x443..487 z20..44.
- Verification: cmake debug build clean; ctest 786/786 (baseline 775 + 11);
  hygiene 0/0 (243 files); clang-format clean.
- NEXT: W0.1 JCGameSession (12-phase fixed step) consumes this report.

### P0 Step 2 — W0.1/W0.6/W0.7 JCGameSession shell (jc_game)
- New pure-C++ jc_game lib: src/runtime/game_session.{hpp,cpp} (518+612
  lines). JCGameSession owns the service graph (MissionRuntime, world-command
  consumer/realizer/sink, JCSpawnRealizer, EntityRegistry, JCPhysicsWorld,
  JCPlayerController, JcChunkStreamer, JCAudioDirector, CheckpointService,
  SaveSystem, JCDiagnostics) and runs the 12-phase fixed step.
- Architecture: direct JCPlayerController ownership (not JCSimulationStep)
  so phase 2 (mission VM advance + command drain) runs between phases 1
  and 3; whole-session canonical hash; heap-only create() (composed sinks
  capture member addresses).
- Wired now: phase 1 input, phase 2 VM advance + trigger sampling + command
  drain + spawn realization, phase 3 player, phase 7 physics step when
  attached (falling-box test), phase 8 checkpoint bridge, phase 10
  CheckpointService::service_due, phase 11 diagnostics + hash. Phases 4/5/6/
  9/12 remain labelled no-op seams with documented owners.
- W0.6: JCGameFlowState Boot/FrontEnd/Loading/Playing/Complete/Failed with
  exhaustive 6x6 transition table + allowed-inputs-per-state gate; pause =
  input gate (labelled native policy).
- W0.7: JCDiagnostics not extended (existing counters cover the set);
  session feeds per-phase work counters (tick counts, no wall clock).
- Fixed latent ODR bug: chunk_streamer.cpp mix_byte/mix_u32/mix_u64 had
  external linkage (entity_registry.cpp outlier remains; follow-up).
- Tests: tests/cpp/test_game_session.cpp, 13 cases / 1568 assertions
  (determinism 240 ticks, spawn deferral, VM timer order, trigger->relay->
  objective chain, flow table, checkpoint ticks, diagnostics, physics step,
  streamer, audio completion, rejected-step freeze).
- Verification: cmake debug clean; ctest 799/799 (786 + 13); hygiene 0/0
  (246 files); clang-format clean.
- Notes for W0.2/W0.3: bridge order create -> boot_complete -> attach_* ->
  start_mission -> loading_complete -> step(frame) @120Hz -> snapshot;
  JCGameSnapshot is read-only; spawn_report carries JCSpawnBridge payloads;
  jc_game may join just_godot (Jolt already linked, export list confined).
- NEXT: W0.2/W0.3/W0.5 JCGameBridge + scene tree + tick loop.

### P0 Step 3 — W0.2/W0.3/W0.5 JCGameBridge + scene tree + tick loop
- New JCGameBridge (src/extension/game_bridge.{hpp,cpp}, RefCounted,
  ClassDB-registered): boot/register_mission/start_mission(_bytes)/
  step_input(_bytes)/snapshot/state_hash/flow_state/menu_action/
  save_slot/load_slot/list_slots (slots structured not_wired until the
  save-file surface exists — owner W1.1). Pure seams: jc_quantize_input_
  frame (lroundf(v*127), clamp, non-finite->0), jc_game_menu_event_from_name,
  jc_pack/unpack_input_frames (8-byte frames: actions u32 LE + 4 axis bytes).
- Scene tree (main.tscn): GameRoot -> World3D, PlayerRig/Camera, HudLayer,
  MovieLayer, MenuLayer, Audio/{Music,Sfx,Dialogue}; game_root.gd boots the
  bridge, step_once drives bridge step when flow=="playing", last_snapshot
  is render-only, replay_frames() reader added.
- start_mission uses a bridge-owned ordered byte map (MissionDefinition is
  move-only; catalog could not hand it over) — documented deviation.
- Tests: tests/cpp/test_game_bridge.cpp (6: quantization, frame mapping,
  menu names, 8-byte layout, round-trip/malformed, replay equality incl.
  perturbed-diverges); godot/tests/test_game_bridge.gd (10, skip-guarded);
  test_main_scene.gd +2 (tree structure, 10 ticks); smoke.gd +2 (bridge
  boot/step/snapshot/menu + mission objectives).
- Verification: ctest 805/805 (799 + 6); hygiene 0/0; clang-format clean;
  Godot headless import + run_tests 39/39 + smoke pass + shaders 17/17;
  exported symbols still _just_godot_library_init only (nm -gU).
- .gitignore: *.uid / *.import ignored (Godot 4.4 regenerates per machine).
- NEXT: W0.4 full input bridge (InputMap actions + new action bits),
  then W1.1 content service, W1.3 terrain, W4.2/W4.3 camera + movement.

### P0 Step 4 — W0.4/W4.1 full input bridge + replay path
- Action bits extended (additive, byte-compatible): Aim=1<<4, EnterExit=1<<5
  (F), Use=1<<6 (E), Reload=1<<7, Pause=1<<8 (player_controller.hpp);
  kJCGameAllInputActions updated; native label kept.
- Pause policy wired: phase 1a rising-edge toggles kJCGameSubstatePaused
  while Playing, consumed BEFORE the allowed-table filter (a paused session
  must still consume pause to unpause); menu states ignore the bit. Pause
  remains an input gate, not a clock stop (gravity keeps integrating).
- Bridge: step_input_dict (one impl, two GDScript names), run_replay
  (frames bytes -> stepped session; structured errors not-booted/
  not-Playing/malformed/mid-run failure). run_replay lives on the bridge —
  session-level would pull the extension unpacker into src/runtime.
- Godot: 13 jc_* InputMap actions in project.godot (pause=Escape);
  input_bridge.gd samples {move_x/move_z/look_pitch/look_yaw/actions} per
  tick (jc_move_forward -> +move_z convention); mouse capture CAPTURED
  playing / VISIBLE otherwise (headless guard); menu states send no sim
  input; run_replay_file(path) reader.
- Tests: +3 C++ (bit set compat/allowed table, pause toggle+gating, replay
  equality with new bits), +6 GDScript (InputMap registration, sample
  mapping, pause via real ticks, menu gating, run_replay end-to-end +
  perturbation divergence, run_replay_file errors).
- Verification: ctest 808/808 (805 + 3); hygiene 0/0 (252 files);
  clang-format clean; Godot headless import + run_tests 45/45 + smoke +
  shaders 17/17.
- NEXT: W1.1 archive content service (JCGameContent), then W1.3 terrain,
  W4.2 camera rig, W4.3 movement wiring.

### P0 Step 5 — W1.1 archive content service (JCGameContent)
- New pure service just_godot::JCGameContent (src/extension/game_content.
  {hpp,cpp}, 314+455 lines) + godot::JCGameContent RefCounted wrapper
  (ClassDB "JCGameContent"): open(root) with explicit-arg > JC_GAME_ROOT
  fallback; corpus convention root/Archives when root/Archives/pc.tab
  exists; read-only throughout.
- Lookups: resolve = JCArchiveAssetResolver semantics (record order ->
  entry order, first match, backslash=slash, basename, case-insensitive);
  has() table-only; typed resolve_lod (validates via jc_parse_lod) +
  resolve_blo/rbm/dds/bin (plain delegation, no new decoders).
- Cache key: jc_compute_package_cache_key over pc.tab bytes + ordered arc
  names/sizes + pinned labels (importer_schema_v1, engine version); arc
  content_hash=0 labelled (multi-GB hashing = W13). cache_key() hex +
  validity API ready; cache files out of scope (W13).
- Handles: archive_resolver()/archive_reader() shared_ptr accessors;
  JCGameBridge attaches the resolver at boot/content_open — missions
  started afterwards resolve .ee/.lod/.rbm from the real archive through
  the session's spawn realizer. content_open gated to Boot/FrontEnd;
  failed re-open keeps old content; boot never fails on content open.
- Corpus verified against the real install: root .../jcause/game/Archives,
  cache key 0xa45f387338bb6a17, 7000 records / 5 arcs, a1m1_mission.bl =
  191,940 B, forest_bushleaf_03.dds + st_sea_puertoprimobeach.blo hits.
- Tests: +6 C++ (194 assertions: open failures, resolve order, typed
  gates, cache-key determinism, read-only census, corpus self-skip),
  +5 GDScript, +1 smoke check.
- Verification: ctest 814/814 (808 + 6); corpus run green; hygiene 0/0
  (256 files); clang-format clean; Godot headless import + run_tests
  50/50 + smoke + shaders 17/17.
- NEXT: W1.3 terrain mesh+collision, W4.2 camera, W4.3 movement wiring.

### P0 Step 6 — W1.3 terrain world mesh + collision (world_terrain)
- New pure plan layer src/runtime/world_terrain.{hpp,cpp} (188+269):
  kJCTerrainWaterLevelMeters=70 (decoding-ref 5.5 sea c6.y),
  TerrainWorldPlan (heightfield summary + hashes, D1 collision
  heightfield, drawn patch request, rect + chunk list, canonical hash),
  jc_terrain_rect_chunks (closed-interval enumeration),
  jc_build_terrain_plan(_from_archive) (record 672811098 -> parse -> plan).
- Session: attach_terrain(plan) -> JCPhysicsWorld::add_terrain_heightfield
  body id; terrain_attached/terrain_body/terrain_plan; canonical hash now
  includes terrain flag + body + plan hash. Placement rules labelled per
  terrain_collision.hpp (section 1007 offset, stable slot). D1 byte
  collision + M72 keep-authored-transforms rule honored; nothing re-ground.
- Bridge: load_terrain_global() + load_terrain_for_rect(first_x, first_z,
  last_x, last_z) -> plan/mesh/terrain Dictionaries (JCTerrainBridge
  materializes the drawn u16 mesh from the same bytes; square-rect meshes,
  non-square stays unmeshed labelled for W2.2). game_root.gd guarded
  _load_terrain() after node resolve; mesh under World3D.
- Corpus-verified: plan hash 0xb226857f528db308 stable across builds;
  262144 samples, origin (-16384,-16384), cell 64; collision 1023^2 nodes
  @32m; A1M1 rect x443..487/z20..44 -> 24 of 4096 chunks (cols 55..60 x
  rows 2..5, derived in-test); capsule rests 63.880 m on byte surface
  63.000 m (byte 9 x 7.0000005), delta -0.02 m inside documented window.
- Tests: +8 C++ (determinism, hash tracks content, rect->chunk vs
  independent derivation, capsule rest, malformed/missing errors, session
  attach one-shot, corpus), +3 GDScript (API shape, no-content errors,
  rect validation order).
- Verification: ctest 822/822 (814 + 8); hygiene 0/0 (260 files);
  clang-format clean; Godot headless import + run_tests 53/53 + smoke +
  shaders 17/17.
- NEXT: W4.2 camera rig, W4.3 player movement wiring (attach_physics_world
  BEFORE attach_terrain), then W1.4 scene assembly + W1.6 spawn orchestration.

### P0 Step 7 — W4.2 camera rig + W4.3 player movement/teleport
- W4.3: attach_terrain now feeds the player capsule world via
  TerrainWorldPlan::capsule_field (parsed TerrainHeightfield, Physics slot
  forced kGuestByte = D1 byte path for the capsule consumer; derived data,
  excluded from canonical_hash — documented). Session gains add_static_box
  (API seam), apply_teleport (feet-position spawn semantics, velocity
  zeroed, grounded), register_teleport_point (finiteness validated at
  registration), inject_world_command (external-producer drain; teleport VM
  producer owner = W5), phase-8 apply_recorded_teleports with cursor.
- W4.2: pure jc_camera_desired_position bridge seam over the single-sourced
  kJCCamera* constants (JCCameraMode, kJCCameraMaxPitch clamp 1.35 rad
  native); camera_rig.gd presentation-only rig (per rendered frame: rig
  position from snapshot, third-person offset, look accumulation, segment
  raycast pull-in, FOV variants aim/freefall/seat priority, menu idle
  offset); game_root.gd drives it; aim FOV wired from jc_aim.
- Tests: +14 C++ (byte-field feed + rest 7.0000005 m, walk/run, jump arc,
  box step-up/snap-down/block, insertion-order resolution, teleport spawn
  semantics + rejection, phase-8 injected-teleport end-to-end, hash
  determinism, camera helper yaw-circle, bridge camera identity/orbit/
  clamp/first-person/non-finite), +7 GDScript (finite camera, offsets, FOV
  variants, menu idle, pitch clamp, rig-never-mutates-sim over real
  session, constants single-source).
- Verification: ctest 836/836 (822 + 14); hygiene 0/0 (263 files);
  clang-format clean; Godot headless import + run_tests 60/60 + smoke +
  shaders 17/17.
- NEXT: W1.4 mission world scene assembly + W1.6 spawn orchestration
  (static boxes from assembly; spawn points -> apply_teleport), then W1.5
  streaming, W2.1 materials.

### P0 Step 8 — W1.4 mission world assembly + W1.6 spawn orchestration
- Archive: additive read_entry_bounded(record, name) (entry-table-only
  bounded read); JCGameContent::blo_inventory() (ordered .blo names,
  record->entry order).
- World assembler: pure .cgd planning seam (jc_cgd_transform_to_godot,
  jc_plan_cgd_placements, jc_combine_scene_hashes) +
  build_mission_world_scene(primary+extras containers, cgd assets, lod/rbm
  dicts, textures) through the same planning seam as the beach path;
  per-container/per-cgd error reports; combined deterministic hash.
  Beach frame path untouched.
- Bridge: jc_spawn_sink_report_tail (idempotent tail conversion),
  jc_build_world_archive_index (one bounded walk: .blo payloads +
  first-wins basename asset index), build_mission_world(mission_id)
  (mapping over full inventory -> primary/extras/.cgd resolve -> scene ->
  W1.3 terrain with report rect -> spawn census -> labelled seams) and
  realize_pending_spawns(parent) (owned JCSpawnBridge, realized-entry
  idempotency, reset on new mission). game_root.gd guarded
  build_mission_world/begin_mission + world ownership.
- Corpus A1M1 full path: scene st_sea_puertoprimobeach.blo, 31 matched,
  plan hash 0x9eacb670afed23b9 stable across builds, placed 41 / skipped
  35 / nested 6, lods 14/14, rbms 35/53, spawn census 31 agents + 27
  vehicles + 1 object (57 deferred), terrain 24 chunks, water 70.
- Fixed pre-existing corpus bug: test_spawn_realizer corpus case missed
  the Archives/ nested-root convention.
- Tests: +9 C++ (cgd planning, combined hash, fallback rule, sink tail
  idempotency, archive index, blo_inventory, A1M1 corpus), +5 GDScript,
  +1 smoke check.
- Verification: ctest 845/845 (836 + 9); corpus suite 26/26 with
  JC_GAME_ROOT (566 s); hygiene 0/0 (265 files); clang-format clean;
  Godot headless import + run_tests 65/65 + smoke + shaders 17/17.
- NEXT: W1.5 streaming, W2.1 material system, then P1 (W3 characters,
  W4.4/4.5, W2.2-2.4, W1.5).

### P0 Step 9 — W1.5 chunk streaming wired to the scene
- New JCStreamingBridge (src/extension/streaming_bridge.{hpp,cpp},
  434+942, ClassDB): cell mapping, terrain-chunk lookup (record
  1335310099 read-once cache), DXT1 span decoder (decoded 4.1 rule via
  jc_dxt_color_palette), LOD band policy (256/1024 m native constants),
  instance-batch planning + MultiMesh batching for identical
  (lod,rbm,level) groups, ref-counted 512m terrain chunk nodes, observer
  queue + bounded main-thread drain, production config, stats.
- Session: mission_focus_cells() (CObjective/CAgentSpawnPoint/
  CVehicleSpawnPoint positions, definition order, dedup, 64m grid);
  phase-2 view gains focus only when a mission is active (no-mission
  byte-identical); focus_cells() diagnostic accessor.
- Bridge: start_streaming(parent)/stop_streaming()/streaming_bridge();
  game_root.gd builds -> streams, frees -> stops (dangling-pointer
  contract), _process drains bounded per frame, streaming_stats().
- Corpus A1M1: rect 24 chunks, first chunk index=183 size=45056 base
  decoded (65536 RGBA bytes), landing cell chunk 314, two runs ->
  identical observer logs + state hashes; instance loads labelled skips
  (no per-cell .blo source yet — W2.2 owner).
- Terrain quads flat y=0 with decoded DXT1 albedo (heights = W2.2; W1.3
  drawn patch stays the visual terrain); native placeholder material
  until W2.1.
- Tests: +15 C++ (focus cells, observer causality/order, budget caps +
  backlog drain, evict+pin rule, determinism+hash, metre->cell, chunk
  grid coverage, DXT1 decoder, LOD bands, batch partition, config,
  archive loader errors, corpus), +8 GDScript, +1 smoke (streaming).
- Verification: ctest 860/860 (845 + 15); corpus green; hygiene 0/0
  (269 files); clang-format clean; Godot headless import + run_tests
  73/73 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W2.1 material system (P0 exit), then P1: W3 characters, W4.4/4.5,
  W2.2-2.4 terrain/sky/water rendering.

### P0 Step 10 — W2.1 material system (P0 exit)
- Pure plan layer src/extension/material_plan.{hpp,cpp} (133+745):
  jc_material_family_shader family->res-path table (30 rows incl.
  fallbacks), jc_material_plan_for_name name-keyed authority,
  blend/alpha/cutoff policy table (decoded where 5.7 states, native
  otherwise), vertex-colour flags, env-cube sharing note, canonical hash.
- Builder src/extension/material_builder.{hpp,cpp} (76+284):
  ShaderMaterial for mapped families (uniforms only as declared by each
  gdshader; use_alpha_cutoff/use_vertex_color switches wired), env cube
  resolved by record id via new JCGameContent.resolve_record
  (find_record/read_payload narrow additive), StandardMaterial3D
  labelled fallback for Road/VegetationTex1/FoliageBillboard/Halo/Movie
  and layout families spanning several semantic families.
- Wired: mesh_bridge surface plans carry the material plan; world_assembler
  texture path feeds the builder; game_bridge material_plan() Dictionary.
- Corpus: env cube 4021725589 = 128^2 6-face DXT1 decoded; real-RBM
  material census mapped+unmapped sums; never fails on unmapped.
- Known gaps (report only): jc_water lacks vertex-colour switch (W2.4);
  non-opaque blend recorded, render_mode lands with W2.8; FacadeBump PCF
  approximation native; DiffuseVertexColorsBump normal slot unestablished.
- Tests: +8 C++ (mapping coverage, blend table vs 5.7, slot keys,
  hash determinism, fallback labels, corpus), +5 GDScript (library 17/17
  + mapped paths load, plan shape, pins, builder shapes, resolve_record),
  +smoke (ShaderMaterial path + fallback).
- Verification: ctest 868/868 (860 + 8); corpus green; hygiene 0/0
  (275 files); clang-format clean; Godot headless import + run_tests
  78/78 + smoke + shaders 17/17.
- MILESTONE P0 COMPLETE (frontend check remains user-run: scene shows
  terrain + props from the frame-4230 camera).
- NEXT: P1 — W3.1-3.4 characters/skinning/animation, W4.4 freefall +
  parachute, W4.5 water locomotion, W2.2-2.4 terrain/sky/water rendering.

### P1 Step 11 — W3.1 skinned mesh node + W3.2 animation playback
- Character bridge (additive): build_character(skl, anim, skinned rbm) ->
  {skeleton, animations (AnimationPlayer, named clips), skinned
  MeshInstance3D bound via Skin resource + skeleton path, report}.
  Skinned vertices computed in pure C++ via jc_skinning (jc_skin_mesh at
  bind pose); Skin binds = jc_mat4_inverse(bind_global) (SKL stored
  inverse-bind payload deliberately unused — convention unestablished);
  rig parents forced back to decoded (anatomical inference would diverge
  from the Skeleton3D rest hierarchy — test pins this).
- Playback: MANUAL callback mode, speed_scale 1.0, cursor advances only
  via advance(delta) (game_root drives from the 120 Hz tick; not wired
  yet — W3.4); seek(t) applies pose immediately = deterministic cursor
  seam; play/stop/pause/playback_position/root_motion passthroughs;
  cached playback target held as ObjectID (freed skeleton -> structured
  error, never dangling).
- ANIM v2 carries no loop flags (report: clip_loop_mode linear, native
  provenance, docs-3.2 note). Root motion via jc_sample_skin_pose
  (TravelFrame fit), integration labelled native.
- Corpus: KC_001.skl + kc_003_lod1.rbm + mhstd.anim: 33 bones, 6 skinned
  surfaces, 6663 skinned vertices, pose_hash 0xd152889f9edc4e4,
  mesh_hash 0x487ce53e395d9b0a; mhstd 33 tracks 1.66667 s; seek hashes
  deterministic, wrap(1.9167)==seek(0.25). Rico pairing still unlocated
  (rico_pc.skl record 0x1a769b65, no matching skinned RBM by name).
- Fixture fix: normalized quaternion key (Godot 4.4 rotation tracks
  ignore non-unit keys; shipped ANIM quats are normalized).
- Tests: +7 C++, +8 GDScript, +1 smoke (skinned character).
- Verification: ctest 875/875 (868 + 7); corpus green; hygiene 0/0
  (276 files); clang-format clean; Godot headless import + run_tests
  86/86 + smoke + shaders 17/17.
- NEXT: W3.3 animation state machine (sim side, cursor in checkpoint
  state), W3.4 player + NPC visuals.

### P1 Step 12 — W3.3 animation state machine + W3.4 player/NPC visuals
- Pure anim_state (src/runtime/anim_state.{hpp,cpp}, in jc_player_controller
  — consumes JCPlayerState + capsule constants, jc_runtime stays physics-
  free): JcAnimState 15 states (native label; 3.4 evidence deferred),
  table-driven jc_anim_next, JcAnimCursor {state, time_in_state, tick}
  advanced per fixed tick (transitions reset time_in_state).
- Session phase 9 NO-OP -> WIRED (player cursor; agents/vehicles stay
  NO-OP for W6/W7); cursor in canonical hash (always fed, stable field
  order) + snapshot + anim_cursor() accessor; checkpoint rides the hash.
- Bridge: content_resolve_record(id) (raw pc.tab ids; rico_pc.skl
  0x1a769b65), snapshot anim sub-dict, spawn bridge gets content service.
- Spawn bridge: agent-kind spawns prefer skinned characters when template
  .skl + skinned .rbm resolve (unified handle space; labelled
  visual/visual_skip fields; C++ spawn-report contract untouched).
- game_root.gd: build_player_character (Rico probe -> labelled KC_001
  stand-in), apply_anim_cursor driver (play/advance/seek per tick,
  deterministic), BoneAttachment3D weapon socket (attach_right bone).
- Corpus: KC pair cursor drive through states, 30/30 corpus tests.
- Fixture fixes (prior interrupted run): little-endian fixture writers,
  AnimationPlayer lookup by type, bone-range param.
- Tests: +13 C++ (transition rows, seek invariant, reachability, cursor
  determinism, hash separation, session integration, checkpoint
  byte-identity, corpus), +9 GDScript, +1 smoke (character on rig).
- Verification: ctest 888/888 (875 + 13); corpus 30/30; hygiene 0/0
  (281 files); clang-format clean; Godot headless import + run_tests
  95/95 + smoke + shaders 17/17.
- NEXT: W4.4 freefall + parachute, W4.5 water locomotion, then W2.2-2.4
  terrain/sky/water rendering.

### P1 Step 13 — W4.4 freefall + parachute
- Pure flight controller src/runtime/parachute.{hpp,cpp} (203+454, in
  jc_player_controller): port of jcause remaster viewer/parachute; phases
  Freefall -> Deploying -> Canopy -> Landing -> Ground; fixed-tick 1/120;
  N11.0-fit native constants (terminal 29, steer 28, auto-deploy 380 AGL,
  deploy 0.70 s; pre-fit 22/55/18/150 cited in comments); manual deploy =
  E; guidance law engages only start-over-water (terrain < 70) with native
  speeds 30/19.5; non-finite dt rejected; pose hash per tick.
- CNamedPoint decode (mission_reader, additive): display name 0xb8fbd88e +
  Matrix4x3 0x0acaefb1; A1M1 corpus = 20 points, m1_land_point
  (14695.2646, 71.3822, -13800.5420) exact.
- Session: optional flight controller wired into phase 3; landing hands
  back to on-foot (anim Freefall -> Parachute -> Idle); flight state at
  hash TAIL (presence u8 + jc_flight_state_hash); HUD flight dict on
  snapshot; content_resolve_sarc_entry (3684687211 + clip name).
- Canopy visuals (game_root, guarded): resolve_record(3863906151) RBMDL ->
  DiffuseAlpha/jc_diffuse path; texture procedural 128x128 checker+seams
  labelled texture_pixels=procedural (equi_10_parachute_1.dds pixels NOT
  decoded); HUD panel GLIDING/FREEFALL + [E] prompt; hidden when inactive.
- Corpus landing vs reference: 54.675 s vs 54.692 s; xz 11.36 m vs ~10.9 m
  past m1_land_point; lands on shore water y=70 (byte-quantized D1 terrain
  under landing 68.88 < 70) — physically correct for byte terrain.
- Deviations: remaster CURRENT N11.0-fit constants used (brief's pre-fit
  list cited); support = terrain + water only (vehicle OBB tops inert);
  clip playback deferred to W4.5 (seam labelled, 12 clip names + durations
  recorded).
- Tests: +25 C++ (controller 19, named point, session flight 4, SARC),
  +8 GDScript.
- Verification: ctest 913/913 (888 + 25); corpus green (913 with JC_GAME_
  ROOT); hygiene 0/0 (285 files); clang-format clean; Godot headless
  import + run_tests 103/103 + smoke + shaders 17/17; exported symbols
  unchanged.
- NEXT: W4.5 water locomotion (also picks up canopy clip playback), then
  W2.2-2.4 terrain/sky/water rendering.

### P1 Step 14 — W4.5 water locomotion (+ W4.4 canopy clip playback)
- Pure water controller src/runtime/water_locomotion.{hpp,cpp} (197+232,
  jc_player_controller): JcWaterState None/Wading/Swimming (native labels);
  jc_water_evaluate (no terrain / terrain >= plane / feet above plane+band
  -> None; depth < 1.0 m -> Wading else Swimming — native fits); jc_water_
  step REUSES decoded 7.15/7.16 buoyancy formulas (jc_buoyancy_sphere_cap/
  lift/drag split, jc_integrate_linear order); per-state speed clamps
  (wade 2.5 / swim 3.0 m/s); non-finite dt rejected; jc_water_state_hash
  FNV-1a.
- Session: phase-3 water tick after on-foot step (skipped while flight
  active); set_water_locomotion override; bilinear terrain sample under
  feet; None -> handback; hash TAIL order: flight, then water (presence
  u8 + hash each); snapshot water dict + flight turn/braking read-outs
  (already inside the flight hash — no hash change).
- Anim: Swim appended at ordinal 15 (16 states; pre-existing ordinals
  unchanged); in_water -> Swim, Swim+grounded -> Idle, flight wins.
- Canopy clip playback (W4.4 seam closed): all 12 census clips resolve
  via content_resolve_sarc_entry(3684687211); FLIGHT_CLIP_BY_PHASE table
  (native); loop policy table (mhfreefall/chute_fwd + held steer/brake
  clips loop; one-shots pullcord/unfolding/land); precedence braking >
  steering > glide; seek from flight.phase_time (wrap/clamp per policy);
  unresolved clip -> once-per-run labelled skip. freefall_trn_*/mhchute/
  chute_detach unreachable until W5 exposes read-outs (documented).
- Corpus: A1M1 drop lands (14683.9, 70, -13800.5) landed_on_water, water
  state swimming, depth 1.118 m — 6584 assertions.
- Tests: +26 C++ (14 controller, 4 anim rows, 7 session, 1 corpus),
  +7 GDScript. test_player_movement: 4 water disables (fixture terrain
  7 m < 70 m plane would clamp pinned speeds).
- Verification: ctest 939/939 (913 + 26); corpus green; hygiene 0/0
  (289 files); clang-format clean; Godot headless import + run_tests
  110/110 (with and without JC_GAME_ROOT) + smoke + shaders 17/17;
  exported symbols unchanged.
- NEXT: W2.2-2.4 terrain/sky/water rendering — closes P1.

### P1 Step 15 — W2.2 terrain rendering
- Pure terrain plan src/extension/terrain_material_plan.{hpp,cpp} (232+471):
  Terrain -> jc_terrain_ps11 (base=chunk DXT1 t0, detail=record 3939513569
  uv x8, weight=chunk DXT5 t3 — all decoded 5.2), TerrainDetailHighEnd ->
  jc_terrain_detail_overlay (overlay=record 1263544629 uv x4 mip2, alpha
  blend decoded 5.6, opt_in policy; shadow_mask white fallback native);
  layer->BGRA offsets {2,1,0,3,6,5,4,7} (5.3); UVs (world-origin)/512
  (5.1); canonical hash.
- SUN/ATMOSPHERE SEAM (W2.3 consumes): jc_terrain_sun_constants (decoded
  5.2 travel/to_sun/diffuse/ambient), jc_sky_atmosphere_constants (native
  5.10: raw sun vector, intensity 0.85, zenith/horizon/ground/sky/mesh
  colours), jc_sky_sun_direction, jc_directional_light_setup (native);
  exposed via terrain_render_report()["sun"], pinned by tests.
- Builder: build_terrain_ps11_material/build_terrain_overlay_material
  (declared uniforms only, shader_has_uniform gate); streaming_bridge
  resolves terrain weight/detail RGBA (cached, DXT5 span decoder added),
  attaches ShaderMaterials; missing weight/detail -> 8x8 checker + note;
  shader load failure -> StandardMaterial3D placeholder + reason.
- Corpus: chunks=24 parsed=24 unmapped=0 both_ok=24; detail record
  3939513569 present (699,178 B, 512^2 A4R4G4B4, 10 mips, level-0 decodes
  exact). Uniform gaps: none (both gdshaders declare every uniform set).
- Deviations (documented): overlay MESH deferred to W2.5 (camera-follow
  runtime geometry, 2x3 tiles); streaming quad geometry stays flat
  (material-only scope); COLOR4 second stream -> uniform fallback;
  shadow-mask light-space UV deferred (diffuse-UV fallback, white bind).
- Bug fixed en route: terrain_material_plan.cpp missing from 4 test
  targets compiling streaming/material_builder (undefined symbol +
  dynamic_lookup = corpus segfault) — added to all four.
- Tests: +14 C++ (939->953), +6 GDScript (110->116), +1 smoke.
- Verification: ctest 953/953; corpus 33/33 (284 s); hygiene 0/0 (293
  files); clang-format clean; Godot headless import + run_tests 116/116
  + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W2.3 sky/atmosphere + W2.4 water render — closes P1.

### P1 Step 16 — W2.3 sky/atmosphere + W2.4 water render (P1 exit)
- Sky (W2.3): consumes W2.2 seam via JCGameBridge.sky_setup_report():
  WorldEnvironment + ProceduralSkyMaterial (zenith 0.16,0.34,0.64; horizon
  0.64,0.71,0.77; ground 0.20,0.19,0.17; ambient colour 0.38,0.44,0.52);
  depth fog begin 1620 / end 3600 (native law at far 4000 m, radius 16384);
  DirectionalLight3D energy 0.85 colour (1.0,0.96,0.88), basis +Z =
  normalize(-0.45,0.85,0.55) so emission (-Z) is sun->scene (documented
  Godot caveat). Gaps documented, no shader edits: sun disc pow(cos,900)*4,
  glow pow(cos,12)*0.16, per-normal ambient mix, sky gradient curve.
  Note: 5.10 raw sun x negative vs 5.2 to-sun positive — seam kept as
  native, terrain shader uses 5.2 decoded.
- Water (W2.4): pure water_render_plan (190+305): decoded 5.5 geometry
  pins (28 strips = 13x572 + 15x44; N=17 within 112 m else 5; 7136/8096
  triangles, 4132 verts, 21,408 indices; clipmap levels 5..12 8x8 window
  -4..+3, 32 m recentre; frame-4230 406 tiles/26,432 tris); level 70
  single-sourced kJCTerrainWaterLevelMeters; texture record 2815089603
  (128^2 A8R8G8B8, world.xz*0.1, mirror-U/clamp-V); jc_water.gdshader sets
  declared uniforms only (texture_detail, water_c8, water_c9,
  reflection_enabled=0); surface = single PlaneMesh 40960 m at y=70
  (native coverage rule; clipmap runtime geometry deferred P2); checker
  fallback; shore foam deferred (no 5.5 rule) with seam; vertex-colour
  gap reported only.
- game_root: _create_sky/_create_water/_free_sky/_free_water; water uses
  booted bridge's water_detail_texture(); shutdown frees nodes; light
  basis applied after add_child.
- Corpus: water record 2815089603 = 65664 B dds, level0 128x128, FNV-1a
  0xa5e49e8e7d31d5d4 (matches reference); 47/47 -R "water|sky" pass.
- Tests: +11 C++ (953->964), +7 GDScript (116->123), +1 smoke.
- Verification: ctest 964/964; corpus green; hygiene 0/0 (297 files);
  clang-format clean; Godot headless import + run_tests 123/123 + smoke
  + shaders 17/17; exported symbols unchanged.
- MILESTONE P1 COMPLETE (frontend user-run: Rico animated walks/runs/
  jumps/lands/camera).
- NEXT: P2 — W5 mission VM wiring (tokens/commands/seams/teleport
  producer), W9.1-9.3 objectives, W10 HUD, W11.1/11.3/11.6.

### P2 Step 17 — W5.3 remaining VM handlers
- MissionRuntime: teleport (CTeleport event -> command with decoded
  position, one-shot, enabled honoured; A1M1 Start fires exact N10.5
  coords 15920.541, 929.603, -13804.529), queue_movie (play enabled /
  stop-skip disabled), capture_checkpoint (memorysave/delayedmemorysave),
  spawn_object (CObjectSpawnPoint shares spawn ids; position payload),
  enable_actor (visibility, native), show_hud + action icons,
  set_invulnerability/set_blindness globals, timer.start_by_name, dialog
  stop/abort (native: same finished transition) + action (inert,
  recorded), spawn.spawned (queued once) / destroyed / killed (row flag +
  enable_actor(false)), token.class.cyclical (cursor advance, loop wrap,
  stop disables), sequencer (start recorded; .seq = W5.4), distance
  trigger (recorded; sampling W5.2), simple_rigid/damageable visibility,
  inert class rows recorded in MissionClassTokenState. token.unmatched.
  unknown stays the retention path.
- WorldCommand payload extended additively (structured fields per kind,
  equality + serialisation stable); consumer/realizer/session apply
  teleport -> apply_teleport + flight, HUD state, flags, checkpoint,
  movie queue; session hash sections 12 -> 18 (documented order).
- Coverage audit: 63 rows 27 handled / 36 named-unhandled -> 62 handled /
  1 named-unhandled (only token.unmatched.unknown); unnamed 0 -> 0.
- A1M1 corpus: this repo's reproducible authored-surface walk pre-W5.3
  probe 313 unhandled -> 154 (all system "unknown"; the plan's 45 route
  figure is not reproducible from this repo). Corpus asserts <= 154,
  one system, identical command stream + VM hash across two runs.
- Deviations: enable_actor requests exposed in snapshot but not yet
  applied to EntityRegistry (registry has no enable state; W5.6 owns it);
  spawn_object reaches spawn path but JCSpawnRealizer skips object
  prototypes (object decode outside W5.3); movie/cyclical/teleport repeat
  rules native readings where jcause has no runtime rule; sound_game has
  no decoded token list (documentation-level disposition).
- Tests: +19 C++ (964 -> 983), +4 GDScript (123 -> 127).
- Verification: ctest 983/983; corpus green; hygiene 0/0 (299 files);
  clang-format clean; Godot headless import + run_tests 127/127 + smoke
  + shaders 17/17; exported symbols unchanged.
- NEXT: W5.4 sequencer runtime, W5.1/W5.2 session loop + trigger decodes,
  W5.5 objectives/flow, W5.6 side effects.

### P2 Step 18 — W5.4 sequencer runtime
- Pure .seq reader + player src/mission/sequencer.{hpp,cpp} (176+529):
  XML-like tree (<object>/<value> with readable and hashed name
  encodings), timeline pairs action index with time in seconds; classes
  CActionMovieCamera (Matrix4x3), CActionFadeScreen, CActionSendEvent,
  CActionPlayDialog. Decoded: container structure + field names (shipped
  text + jcause N9.12/N9.15). Native (labelled): 120 Hz tick conversion
  llround(s*120), ordering (time, authored index), derived durations, end
  tick with fade tails, fade-enable default true, due/stop sampling.
- SequencerPlayer: pure advance(ticks) -> events (camera request, fade
  request with alpha, action token). MissionRuntime owns WHEN (W5.3
  sequencer state); player owns the timeline; events are presentation-
  only (never advance mission state from decode).
- Session: register_sequence(name, bytes) (the Godot bridge resolves
  authored sequence_file from content before start_mission, retrying
  name + ".seq" — A1M1 stores InGame1-Roadblock_01, SARC entry has the
  suffix); sequence starts at the decoded mission event in phase 2;
  camera override + fade fields in the snapshot; hash tail appended only
  while active (inactive sessions keep pre-W5.4 hashes; converges after
  end with a no-timeline twin).
- game_root.gd applies camera override matrix + ColorRect fade.
- Corpus: shipped A1M1 .seq entries=9 cameras=2 fades=4 actions=3
  end_tick=1110.
- Deviations: session does not own JCGameContent (bytes registered via
  the bridge); VM exposes a one-way started flag so the player stops at
  timeline end (mission end events = W5.5); send-event/dialog actions
  recorded, not dispatched (deliberate); camera matrix conversion native,
  projection/FOV undecoded.
- Tests: +7 C++ (983 -> 990), +3 GDScript (127 -> 130).
- Verification: ctest 990/990; corpus green; hygiene 0/0 (302 files);
  clang-format clean; Godot headless import + run_tests 130/130 + smoke
  + shaders 17/17; exported symbols unchanged.
- NEXT: W5.1/W5.2 session loop + trigger volumes, W5.5 objectives/flow,
  W5.6 side effects, then W9 HUD, W10 audio, W11 basics.

### P2 Step 19 — W5.5 objectives & mission flow
- New src/mission/mission_flow.{hpp,cpp} (219+958): MissionOutcome
  playing -> outro -> complete | failed. complete_requested when every
  added objective satisfied (jcause refresh_current rule) or explicit
  request; movie lifecycle observed per CGuiFMVObject row (queued =
  play_count rise, finished = playing->stopped); completion waits while
  a movie plays; mission_complete latches when none plays. Failure:
  native reading of the shipped engine-produced gameover token (A1M1
  consumes it in dialogs/timers/relay extra-disable; ships
  MUSIC_MISSION_FAILED_01) + explicit fail(reason) for W6 death/W11 UI
  (no decoded CObjective fail list exists; none invented).
- HUD derived, not owned: objective rows with CSV English text
  (case-insensitive key match via additive MissionCsvTable::text_or_empty),
  marker world position/icon from CObjective, counter count/target,
  active objective text, outcome.
- Checkpoint: versioned JCMF blob (magic/version/size/FNV hash) carrying
  flow fields + full MissionRuntimeSnapshot; restore validates, atomic;
  save record = JCRecordKind::mission_flow fixed-capacity opaque blob.
  Restore rewinds mission VM/flow only (world/consumer/sequence players
  not rewound; sequence players dropped so a started sequence re-engages
  from timeline start) — documented.
- MissionRuntime: sequencer start/end events + finish_sequence (closes the
  W5.4 one-way flag); capture_state/restore_state; conditional
  sequencer_end hash section. Hash tail order: flight, water, sequencer
  (while active), mission flow (while non-pristine); subsystem sections
  19.
- A1M1 reachability headless: mission load, CSV text, objective
  add/complete/force/next, counters, movie queue/stop, sequencer
  start/end, checkpoint round-trip, 5/5 objectives via the authored token
  walk, mission.complete (corpus: active text "Meet with Sheldon in El
  Rosario", marker (14694.705, 71.658, -13808.998)). Real 5/5 route still
  needs input bot (P3/P4), combat (W6), MG mount (W7), safehouse trigger +
  FMV outro (W11) — documented, not faked.
- Deviations: checkpoint has no player state yet (existing player_state
  record is health/armour/ammo/weapon, W6 owns); mission.complete is a
  flag not an automatic session transition (step() stops at Complete/
  Failed; driver applies); intro/outro share the generic movie lifecycle
  (outro_movie = row playing at completion request).
- Tests: +11 C++ (990 -> 1001), +3 GDScript (130 -> 133).
- Verification: ctest 1001/1001; corpus green (36 tests); hygiene 0/0
  (306 files); clang-format clean; Godot headless import + run_tests
  133/133 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W5.1/W5.2 session loop + trigger volumes, W5.6 side effects, W9
  HUD, W10 audio, W11 basics; P3 combat unlocks the real route.

### P2 Step 20 — W5.2 trigger volumes + producers
- CTrigger geometry DECODED: volume = common 0x0ACAEFB1 Matrix4x3 OBB
  (basis rows = axes, row length = diameter, half extents = length/2,
  centre = translation). Evidence jcause mission.hpp:43-47 + N2.4
  "Triggers" (50/200/1000 m X/Z row lengths 100/400/2000), confirmed in
  A1M1 corpus (117 CTrigger, all with transforms; no sphere kind
  evidenced). New MissionTriggerVolume + volume field (no new .bl ids).
- CDistanceTrigger decoded fields (A1M1 root 952 raw variants):
  0x87F9D3FF range = 75, 0xCF61424B watched = "rico_position",
  0xC840638C reset list.
- Sampling (mission_runtime): OBB projection, boundary inside, entry edge
  fires event then action tokens, one fire per entry, re-arms on exit
  (native rule, documented); starts_enabled at load; enable/relay-disable
  gating unchanged. Distance trigger: range decoded; target resolved in
  root order (marker/transform -> named point, own transform fallback);
  NATIVE exit (> range) fires action, return fires reset and re-arms.
  Session wiring verified (phase-2 sample with player position).
- Checkpoint blob version 1 -> 2 (distance-trigger rows in the snapshot;
  old blobs reject cleanly).
- A1M1 corpus: trigger 1 = mission_complete (Trigger) half extents
  150/25/150; entry fires queue_movie A1M1_fmvoutro_relayed_play; resample
  is not a new edge; re-entry fires again; 11/11 -R A1M1 pass.
- Deviations: mission_flow.cpp touched (snapshot rows + blob version);
  CTrigger 0xCD4EC2FA keeps the W5.3 entry-fire interpretation (jcause
  calls it a disable list; changing it would alter W5.3 behavior, not
  required here); distance-trigger watched stored but sampling uses the
  player position.
- Tests: +6 C++ (1001 -> 1007).
- Verification: ctest 1007/1007; corpus green; hygiene 0/0 (306 files);
  clang-format clean; Godot headless run_tests 133/133 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W5.6 world-command side effects in Godot, W5.1 loop polish, W9
  HUD, W10 audio, W11 basics.

### P2 Step 21 — W5.6 WorldCommand side effects in Godot
- EntityRegistry: enable/disable state (hashed at record tail; no pinned
  hash literals exist, relative determinism tests pass) + translation-only
  set_actor_position. enable_actor commands (with source_object) applied
  via JCGameSession::apply_recorded_enable_actors; spawn destroy/killed
  -> enable_actor(false) via source spawn index. Unresolved requests
  advance the cursor and are counted (enable_actor_unresolved; never
  retried).
- Applied: spawn agent/vehicle (existing), teleport player (existing
  apply_teleport + flight), teleport vehicle (registry actor position;
  native extension — CTeleport carries no target kind, so
  JCWorldCommandTeleportPoint gained target/spawn_index additively),
  checkpoint capture (consumer -> JCCheckpointService; checkpoints_
  pending exposed), play_audio/start_music/stop_music -> AudioDirector
  routing, HUD flags + invulnerability/blindness + movie queue as
  snapshot state.
- Seams (state + label, owner later): movie playback W11 (movie_queue/
  movie_subject/movie_playing), HUD rendering W9, sound content W10
  (bridge-owned JCAudioDirector with labelled silent provider added —
  the Godot path previously had no director), damage/AI honouring
  rico_vulnerable/ai_sighted W6, vehicle body W7 (registry transform is
  the logical placeholder). spawn_object stays skipped
  (object_spawn_not_decoded).
- A1M1 corpus census: consumed=9 spawns=1 hud=1 teleport=3 checkpoint=1
  movie=3 unhandled=0 checkpoints=1.
- Tests: +6 C++ (1007 -> 1013), +2 GDScript (133 -> 135).
- Verification: ctest 1013/1013; corpus 8/8 -R "corpus: A1M1"; hygiene
  0/0 (306 files); clang-format clean; Godot headless import + run_tests
  135/135 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W9 HUD (data/art, nodes, state), W10 audio playback, W11 basics
  (FMV, loading, save/checkpoint integration), then P3 combat.

### P2 Step 22 — W9.1 HUD data/art
- Pure HUD plan src/runtime/hud_plan.{hpp,cpp} (397+1014): 20 elements
  (minimap, minimap_background, minimap_raster, map_icon, compass,
  altimeter, objective_panel, combat_panel, action_panel, subtitle,
  info_text, relations, safehouse_info, equip_panel, aim, zone_text,
  hit_indicator, mission_banner, flight_telemetry, blackscreen); 9
  decoded rect sources (minimap/altitude normalized rects, panel rects,
  compass factors, icon half extents, fade), 11 native with no stored
  numbers; 34 art refs (33 decoded); fonts font_hud_medium (8 rows),
  font_pda_small (3), 10 fontless. Every field carries provenance +
  evidence (decoded rows cite section or gui_pc.bl property id).
- gui_pc.bl parser: CGuiMiniMap (0.874, 0.00995, 0.112, 0.16, padding
  0.035), 25 CGuiMapIconType records (indices 160..179), GUI object
  class/display/asset refs. .abc parser: v5 header, sparse code table,
  n+1 records, atlas size, overflow count (pen/advance rules native).
- Godot bridge src/extension/hud_art_bridge.{hpp,cpp} (103+713): plan ->
  Texture2D/AtlasTexture/FontFile; missing art -> pink placeholder with
  meta provenance=fallback, never crash. game_root loads art only
  (_load_hud_art, hud_texture, hud_font) — nodes are W9.2.
- Corpus census (reference install): 199,902 SARC entries / 17,027 unique
  basenames; gui_pc.bl 43,400 B, 210 roots, 25 icon types, 24 textures
  all present; 82 GUI asset paths 55 present / 27 missing; element art
  25/34 present; font_hud_medium.abc 294 glyphs 256x512 DXT3 (4 authored
  UV rows past v=1.0), font_pda_small.abc 290 glyphs 256x256; hud_art()
  = 60 textures + 2 FontFiles + 9 placeholders + 0 failures.
- Deviations: icons ship as individual DDS files keyed by icon-type
  records (no packed atlas decoded; AtlasTexture supported but unused);
  .abc advance/baseline native (no advance word); content lookup via
  one-pass basename index (same first-match semantics; load 92 s -> 2.5 s);
  mission_banner has no shipped GUI object/texture (native, no art).
- Tests: +12 C++ (1013 -> 1025), +11 GDScript (135 -> 146), +1 smoke.
- Verification: ctest 1025/1025; corpus green; hygiene 0/0 (312 files);
  clang-format clean; Godot headless import + run_tests 146/146 (with and
  without JC_GAME_ROOT) + smoke + shaders 17/17; exported symbols
  unchanged.
- NEXT: W9.2 HUD nodes (HudLayer controls), W9.3 HUD state, W10 audio,
  W11 basics.

### P2 Step 23 — W9.2 HUD nodes + W9.3 HUD state
- godot/scripts/hud_layer.gd (630, new): HudLayer Control with 20 element
  nodes (table order = JcHudElementId): minimap (+background/raster/
  map_icon), compass, altimeter, objective_panel, combat_panel,
  action_panel, subtitle, info_text, relations, safehouse_info,
  equip_panel, aim, zone_text, hit_indicator, mission_banner,
  flight_telemetry, blackscreen. Decoded rects drive positioned elements
  (minimap_norm, altitude_norm, compass factor, four panel rects,
  fullscreen); native elements get anchors only (or the legacy (24,24)
  flight spot) — no invented pixel rects. Art via hud_texture, fonts via
  hud_font.
- State consumption (authoritative state stays in the session snapshot):
  mission objective text + counters + outcome; command_state.hud_visible
  gates elements (hud_subject kept verbatim, no per-element mapping
  decoded); flight telemetry; sequence fade alpha (fade is a screen
  effect, not gated by hide_hud, per the W5.4 contract); objective
  auto-hide at the decoded 3.0 s = 360 ticks on the fixed tick, exact
  boundary tested. Legacy labels/CommandHUD/fade folded into HudLayer
  (lazy build preserves bare-root behaviour).
- Deviations: layout constants mirrored in GDScript (cannot link
  hud_layout.hpp; pinned by tests, C++ header stays source of truth);
  subtitle/dialogue/prompt/health/zone/map_label have no snapshot fields
  yet (slot APIs tested synthetically); no notification queue exists in
  the evidence (mission_banner is the notice surface).
- Tests: +10 GDScript (146 -> 156). ctest unchanged 1025/1025.
- Verification: ctest 1025/1025; hygiene 0/0 (314 files); Godot headless
  import + run_tests 156/156 + smoke + shaders 17/17.
- NEXT: W10 audio playback, W11.1 FMV, W11.3 loading/transition, W11.6
  save/load/checkpoint, then P3 combat.

### P2 Step 24 — W10 audio playback
- W10.1: JCSoundDescriptor carries resolved bank_slot/sample_index;
  JCBankSoundProvider implements JCAudioPcmSource::pcm over SabBank
  payload. New JCAudioClip (name, channels, rate, frames, loops, S16LE,
  provenance, pcm_hash FNV-1a) + JCAudioClipCache (std::map, stable node
  pointers, hit/miss counters, failures never cached). Godot:
  JCGameBridge audio_load_bank/load_sobs/inject_bank/bank_census/attach/
  play/poll/stop_all/set_listener/state; silent provider deleted;
  AudioStreamWAV (FORMAT_16_BITS, mix rate, stereo, forward loop)
  cached per clip key; 2D players per bus + 16-slot AudioStreamPlayer3D
  pool; buses Master/SFX/Music/Dialogue; all playback through the
  director.
- W10.2: audio_poll flushes director events by sequence cursor
  (voice_started -> start/queue; completed/stopped/reclaimed -> retire +
  pull). Music replaces in place; dialogue + 2D SFX FIFO; 3D pool then
  FIFO. Priority/reclaim = director's documented native policy.
- W10.3: AudioListener3D under the camera synced to its transform.
  Attenuation mapping native (min -> unit_size, max -> max_distance,
  inverse distance); decoded rolloff has no Godot parameter (reported,
  not invented).
- W10.4: opt-in name-resolved mapping (key A = .sob name); every unique
  playable .sob object maps at mission start; native routing heuristic
  until the .sob category flag is decoded (mission_* -> Dialogue,
  MUSIC_* -> Music, else SFX).
- Corpus: DLG_ENG_M01.sab, 22050 Hz mono, 92,991 frames / 185,982 bytes,
  PCM FNV-1a 0x7eb07c0bab04181c stable across rebuilds.
- Seams: .sab loads explicitly (archive has no ranged entry reads; shipped
  .sab totals 2.3 GB) — slot-index streaming remains; 3D emitter
  positions are caller input (mission commands carry none); weapon/
  explosion cues wait for W6, vehicle/water for W7/W8; CTF2 sequence
  objects (type 8/9) not scheduled.
- Tests: +5 C++ (1025 -> 1030), +10 GDScript (156 -> 166).
- Verification: ctest 1030/1030; corpus green; hygiene 0/0 (315 files);
  clang-format clean; Godot headless import + run_tests 166/166 + smoke
  + shaders 17/17; exported symbols unchanged.
- NEXT: W11.1 FMV, W11.3 loading/transition, W11.6 save/load/checkpoint
  (basic) -> P2 exit; then P3 combat (W6).

### P2 Step 25 — W11.1 FMV playback
- godot/scripts/movie_layer.gd (520, new): manifest-driven movie layer.
  Timing via the fmv_manifest seam (wall_start always a PARAMETER =
  tick * FIXED_DT; fmv_mission_steps/fmv_frame_due_wall_time/
  fmv_decode_next; documented GDScript mirror only when the bridge is
  unbound). State machine observes the snapshot movie command state
  (starts on play, stops silently when the VM ended it, reports missing
  content once, never restarts from a stale snapshot).
- Invariant "decode never advances mission state": the layer holds no
  mission/bridge mutation path; skip/natural end emit movie_finished
  only. game_root forwards to JCGameBridge.movie_finish ->
  JCGameSession::finish_playing_movie -> MissionRuntime::finish_movie
  (feeds the authored stop/skip token through the normal VM path);
  MissionFlow sees playing -> stopped.
- Video: VideoStreamTheora path for .ogv/.theora; other containers
  labelled unsupported. Audio: one AudioStreamPlayer per manifest track
  (AudioStreamWAV.load_from_file) on W10 bus names. Bridge exposes
  fmv_manifest_summary/mission_steps/frame_due_wall_time/decode_next/
  movie_state/movie_finish.
- tools/convert_mission_fmv.py (120): A1M1 intro/outro conversion driver
  over convert_fmv.py (output stays under build/, untracked).
- Corpus: M01Intro 1280x720, 2470 frames, 2997/100 fps, 82.4157 s, 5
  tracks (all 48 kHz); M01Outro 1280x720, 1563 frames, 52.1522 s, 5
  tracks (48 kHz + 4x44.1 kHz).
- Deviation (labelled): Godot 4.4 ships VideoStreamTheora only (no
  VideoStreamWebm); convert_fmv outputs VP8 webm, so real video playback
  is an unsupported-stream skip today — timing, audio and the finish
  path still run; Theora path implemented for .ogv input. Codec/output
  decision is a follow-up (convert to Theora or add a webm plugin).
- Mission -> .bik mapping is native config (the A1M1 .bl names play/stop
  tokens only, not movie files).
- Tests: +3 C++ (1030 -> 1033), +13 GDScript (166 -> 179).
- Verification: ctest 1033/1033; corpus 2/2 conversion; hygiene 0/0 (318
  files); clang-format clean; Godot headless import + run_tests 179/179
  + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W11.3 loading/transition, W11.6 save/load/checkpoint (basic) ->
  P2 exit, then P3 combat (W6).

### P2 Step 26 — W11.3 loading/transition
- loading_layer.gd (180): full-rect overlay (opaque backdrop, LOADING
  title, progress label + bar); begin_loading/set_progress/finish_loading;
  tick-driven fade-out (24 ticks = 0.2 s at 120 Hz, native); begin_mission
  brackets the synchronous load with 4 progress steps and finishes on
  every return path (including rejection). Layout native (no decoded
  loading art exists in the HUD plan).
- transition_fade.gd (76): linear tick fade from current alpha to target,
  exact snap on the last tick, no wall clock; drives the W9.2 blackscreen
  element; the W5.4 sequence fade wins while active. 24-tick default native.
- pause_menu.gd (118) + game_root: Escape (jc_pause) rising edge toggles
  pause; input_bridge.gated drops axes and all action bits except the
  pause bit; one pause bit sent per toggle so the native session sub-state
  flips in lockstep. SESSION KEEPS STEPPING (pause = input gate, not clock
  stop — cited from game_session.hpp W0.4/W0.6 + WORKLOG W0.6; docs have
  no pause entry). SceneTree.paused is never set. Resume/Quit buttons;
  music duck -12 dB native, restored on resume/shutdown.
- Deviations: jc_pause bound to Escape only (project.godot out of scope);
  loading overlay cannot render mid-call (begin_mission is synchronous) —
  shown from load start, fades after; overlay parent prefers HudLayer
  (CanvasLayer) over MenuLayer (plain Node).
- Tests: +8 GDScript (179 -> 187). ctest unchanged 1033/1033.
- Verification: ctest 1033/1033; hygiene 0/0 (322 files); Godot headless
  import + run_tests 187/187 + smoke + shaders 17/17.
- NEXT: W11.6 save/load/checkpoint (basic) -> P2 exit, then P3 combat.

### P2 Step 27 — W11.6 save/load/checkpoint integration
- Save slots (native container, labelled: the JC26SAVE layout is not
  decoded): <dir>/slot_<n>.jcsave, 40-byte LE prefix (JCSL magic, version
  1, slot, tick, payload size/hash, mission/label/objective sizes) +
  metadata strings + jc_serialize_state_records payload; atomic
  .tmp+rename write; full validation on list/load (invalid files land in
  invalid_slots, never silently dropped); no wall clock. Slot home comes
  from GDScript (user://saves globalized); C++ accepts any directory and
  never writes outside it.
- New JCRecordKind::session_state (appended; reserved id 0xFFFFFFFF) so
  every baseline serialized-set assertion stays byte-identical;
  player_state (health/ammo) stays for W6. game_session gains
  capture_save_state/restore_save_state/restore_save_records.
- Cross-process restore: process A runs 38 ticks (incl. a VM memorysave
  checkpoint), saves slot 4, continues 50; process B = fresh session
  restores slot and continues 50. Both at tick 88: mission hash
  0xb87b6dbeb0a98b18, flow 0x5872739e3517d8a3, anim cursor
  0x87568ffffb2d109a, canonical saved subset 0x213b21998630f36e, player
  state equal. Default gate refusal (restore_not_requested) asserted with
  the session untouched. Whole-session hash not compared (checkpoint
  store, diagnostics counters, sequence players, in-progress flight are
  documented restore bounds).
- UI: save_load_menu.gd (254) modal (slots list, Save/Load/Delete/Close,
  first-free-slot rule), pause menu sub-state gating, loading bracket +
  fade reuse, autosave on new checkpoint.
- Tests: +6 C++ (1033 -> 1039), +5 GDScript (187 -> 192); smoke slot
  section updated from not_wired to a real round trip.
- Verification: ctest 1039/1039; hygiene 0/0 (324 files); clang-format
  clean; Godot headless import + run_tests 192/192 + smoke + shaders
  17/17; exported symbols unchanged.
- MILESTONE P2 COMPLETE (the A1M1 run gate: VM + triggers + spawn +
  objectives via the authored token stream + checkpoint round-trip; the
  intro/outro FMV path runs with the labelled webm codec gap; real 5/5
  route needs P3 combat + input bot; frontend user-run).
- NEXT: P3 combat (W6.1 weapons data -> W6.2 player combat -> W6.3
  health/damage -> W6.4 AI -> W6.5/6.6 as planned).

### P3 Step 28 — W6.1 weapons data decoder
- src/assets/weapon_reader.{hpp,cpp} (323+979): strict text Raw Property
  parser for weapons_pc.bin (root object "weapons", 44 weapon_N records;
  text <object>/<value> grammar, not the binary section reader).
- Typed records: id, name/display, model + stem, weapontype/animtype,
  icon, master_weapon, accuracy/aim ranges ai/player, aim-angle bounds,
  ammo max damage ai/player + range, firerate, magazine, reload, velocity,
  area radius, bulletsper shot, burst, vehicle/ammo flags, recoil/scope/
  silencer, sound ids, effects. Every property retained in document order
  (name, type, text, byte offset, decoded provenance, state
  decoded/duplicate/unknown/invalid). 2,018 authored properties (2,017
  weapon + root weaponcount), 36-51 per weapon, 56 distinct names.
- Native placeholders per record (labelled, resolved=false, no invented
  numbers): projectile_flight, explosion, vehicle_mount, scope_fov,
  aim_cone. Canonical FNV-1a hash over sorted records.
- Prototype reader: named agent field id constants (weapon 0xca3d2419,
  max health 0x721305f0, base behaviour 0x00289e92) reused.
- Corpus: 44 records, ids 1..44, 5 copies, 0 rejected, unknown=1
  (weaponcount, no schema evidence), invalid=0; selected copy 1088724268;
  hash 0xbc65a8fbf9eaea19 stable on reload. Named rows: id 2 Assault Rifle
  ADLER FF M-72 dmg 40 range 100 rate 0.15 mag 30; id 13 1H SMG AVIV
  SCARAB dmg 25; id 12 Revolver mag 6; id 17 Grenade Launcher dmg 1400
  area 10. Census: damage_ai 0..3500, range 0..7000, firerate 0.05..4,
  pellets 1..10, 16 rows area>0, 2 scoped rows.
- Deviations: text grammar (weapons_pc.bin is text); copy selection rule
  most records -> most properties -> lowest id (differs from jcause's
  lowest-id tie-break; copies differ only by optional ammo_explosion_
  effect, shared values agree); weaponcount retained not interpreted
  (43 vs 44); 16 mounted/vehicle rows carry no RBMDL (empty model, not an
  error).
- Tests: +5 C++ (1039 -> 1044). No GDScript (not exposed to Godot yet).
- Verification: ctest 1044/1044; corpus green; hygiene 0/0 (327 files);
  clang-format clean; Godot headless run_tests 192/192 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W6.2 player combat, W6.3 health/damage, W6.4 agent AI, W6.5
  projectiles/explosions, W6.6 ragdoll death.

### P3 Step 29 — W6.2 player combat + W6.3 health/damage core
- Damageable core src/runtime/damageable.{hpp,cpp} (147+195, jc_runtime):
  JcHealth {current,max,armour,max_armour,alive} + JcDamageable {health,
  invulnerable, destroyed_lod, destroyed_effect, death_tokens,
  destroyed_tick}. Sources weapon|explosion|vehicle|fall. Armour absorbs
  first, remainder to health (native, ported from reference apply_damage).
  Invulnerable blocks; dead absorbs; non-finite/negative ignored without
  mutation; death returns died + tokens_emitted. Fall/vehicle-impact/
  explosion curves native. Canonical hash; carried per registry record
  and for the player.
- Combat src/runtime/combat.{hpp,cpp} (396+1024, jc_player_controller):
  JcPlayerCombat (borrowed weapon table, loadout, per-slot magazine,
  cooldown/reload ticks, aim yaw/pitch, splitmix64 spread stream, shot/
  melee counters, last muzzle/sound/hit read-outs). jc_combat_step: aim
  hold, switch cycle (cancels reload/cooldown), reload edge or empty-mag
  auto reload at round(reloadtime*120), fire at max(1, round(firerate*
  120)), click-fire edge, melee edge at native 0.5 s. jc_combat_fire
  traces eye (+0.62 m): nearest hit over terrain (1 m march + 24-step
  bisection), static OBBs, agent capsules, vehicle/object boxes; exact-t
  ties break by kind ordinal then id. Pellets from bulletspershot; spread
  from accuracy_player (native cone scale); projectile rows via
  jc_projectile_trace (semi-implicit Euler, world gravity, fixed dt).
- Session: attach_weapon_table, set_combat_loadout, damage_player,
  damage_actor, configure_actor_damage; phase-3b combat + fall damage;
  spawn damage profiles seeded from the decoded prototype (0x721305f0
  health, 0xa0cc3516 death tokens) in phase 8; killed actors record the
  destroyed .lod and feed death tokens through MissionRuntime::process +
  consumer drain. Player invulnerability = !rico_vulnerable. Snapshot
  combat block; hash tail after mission flow: combat hash, player
  damageable hash, deaths, destroyed count, last destroyed index + .lod.
- HUD: combat panel consumes health/ammo from the snapshot; muzzle flash
  + labelled audio skip in game_root; two new action bits (9/10).
- Native labels: armour split, spread cone, look sensitivity, projectile
  gravity/drag, damage curves, vehicle/object box proxies, default player
  100 HP/0 armour, melee (no melee row in the 44-row table, corpus-
  verified), sound-id mapping, HUD layout.
- Tests: +32 C++ (1044 -> 1076), +5 GDScript (192 -> 197). Corpus: real
  Assault Rifle row -> agent weapon -> 18-tick cooldown -> 10 m actor hit
  for 40 damage.
- Verification: ctest 1076/1076; corpus green; hygiene 0/0 (333 files);
  clang-format clean; Godot headless import + run_tests 197/197 + smoke +
  shaders 17/17; exported symbols unchanged.
- NEXT: W6.4 agent AI (decode .fsm/.bfsm/.spg -> Godot), W6.5 projectiles/
  explosions, W6.6 ragdoll death.

### P3 Step 30 — W6.4b agent AI runtime
- src/runtime/agent_ai.{hpp,cpp} (407+1187): JcFsmMachine over the authored
  graph (reference declarative rule: transitions from the current state
  whose inputs all hold fire in graph order, last target wins; per-state
  timer reset on transition) + JcCookedFsmMachine over the resolved cooked
  graph (cooked order, fired/taken counters, tail records counted skips,
  chain variables, group thresholds). Input classes evaluated: CTimer/
  Vision/Proximity/HasTarget/Health/ActionDone/ActionFailed/Event/
  AgentComms/InterestPoint/ActionPoint/GotPunched/Player; unknown stay
  false and counted; negation from _neg. Action accounting: PlayAnim =
  presentation, others inert counted. Tick order documented (native brain,
  then one graph pass) as NOT original engine tick order.
- Agent brain (port of step_agent_ai's native path): idle/patrol/alert/
  engage/search/dead; senses FOV cone, LOS via jc_combat_trace, detect/
  lose/fire ranges, ai_sighted gate, reaction delay, aim ramp, burst/
  cooldown, magazine/reload, search timeout, cover (authored + opt-in when
  hurt), .spg patrol via nearest/next_edge, squad alert. No hearing (the
  reference agent AI has none). Factions: reference-native policy (3,4,6,7
  hostile to player; 0,1,2,5 not); CRelationControl stays inert (no decoded
  matrix). splitmix64 seeded world_seed ^ (spawn_index+1)*const; world seed
  0 (no shipped constant).
- Session: phase 4 sync + step; kJcAgentPopulationBudget = 31 (A1M1 ships
  31 CAgentSpawnPoint roots), admitted in ascending spawn-index order,
  over-budget spawns inert and counted, slot reuse re-registers the brain.
  Faction seeded from the decoded .epe 0xe2704360 into ActorRecord::
  faction (tail). Behaviour graphs via the attached JCAssetResolver; .spg
  via attach_agent_navigation (the mission carries no .spg name).
  Snapshot JCAgentSnapshot {managed, dead, over_budget, state_counts[6],
  rows, state_hash}; session hash tail appends agent_runtime_hash after
  combat.
- Presentation: game_root agent_presentation_rows/apply_agent_ai_state/
  _drive_agent_ai maps activity onto the shared JcAnimState vocabulary,
  facing yaw + metadata on realized actor nodes. Headless-safe.
- Corpus: A1M1 behaviour graph + nav graph drives a synthetic agent
  deterministically; hash 0x4bb0d14732ce108c, final activity engage.
- Deviations: no hearing; player-only hostility (agent<->agent has no
  decoded matrix; same faction only squad-alerts); cooked tail VM not
  executed (counted); threshold resolution native (documented order);
  explicit nav attach; weapon id from prototype (spawn result has no
  mission override); LOS ignores other actors; cover radius 40 m native.
- Tests: +11 C++ (1097 -> 1108), +3 GDScript (201 -> 204).
- Verification: ctest 1108/1108; corpus green; hygiene 0/0 (346 files);
  clang-format clean; Godot headless import + run_tests 204/204 + smoke +
  shaders 17/17; exported symbols unchanged.
- NEXT: W6.5 projectiles/explosions, W6.6 ragdoll death, then P4 vehicles
  (W7).

### P3 Step 31 — W6.5 projectiles/explosions + W6.6 ragdoll death
- src/runtime/projectiles.{hpp,cpp} (291+525): JcProjectileManager
  (persistent list, monotonic ids, fixed-dt step in id order; spawn/
  refused/impact/explosion/expiry counters). Ballistic semi-implicit
  Euler (world gravity, zero drag, bounded), sweep via jc_combat_trace.
  Placement: timed (grenade/mine, 180-tick fuse), triggered (rocket/
  shell, impact), remote (C4/satchel, stationary until detonator) —
  native classification over decoded name tokens, documented. Thrown
  timed charge rests on first surface, fuse keeps running, one impact
  event (no per-tick spam). Material mapping: JcSurfaceMaterial on
  combat primitives/hits; rock -> bullit_rock, sand -> bullit_sand,
  water -> water_bullet, unknown -> bullet_hit; sound id -1 (no shipped
  material->sound table). Explosion: native linear falloff
  jc_explosion_damage; victim needs clear LOS (terrain + statics only);
  cover blocks splash; direct victim takes full damage through cover;
  actors never block actors.
- Session: explosive rows place on trigger; projectile-delivery player
  rows spawn persistent entities; Use edge detonates remote charges;
  splash damages agents/vehicles/objects/player; grenade_enable/disable
  tokens gate grenade spawns (process_grenade_token). Snapshot + hash
  tail (order: combat, agents, projectiles, ragdolls).
- src/runtime/ragdoll_death.{hpp,cpp} (155+445): JcRagdollInstance (11
  part poses from the decoded model table, optional skeleton layout and
  scale); deterministic PBD solver (gravity, damping, 4 inverse-mass
  joint passes over the 10-joint model, terrain clamp with friction);
  versioned JCRagdollWarmState ("JCRW") capture/serialize/restore; the
  solver reads only warm-state-carried fields so continuation matches.
  Session: agent death spawns a ragdoll keyed by spawn index
  (logical_index = spawn_index % 0x8000), stepped ascending, hashed,
  snapshot part poses. Checkpoint/save append ragdoll_warm_state records;
  restore replaces and re-applies. Optional Jolt mirror at the death
  boundary (off by default; the pure pose is authoritative for hash and
  checkpoint because JCPhysicsWorld has no ragdoll removal API and
  restoring lambdas fails closed).
- Deviations: projectiles not checkpointed (no record kind; snapshot +
  hash only); grenade VM tokens still not routed from the VM (hook at
  manager + session API); no explosion force impulse (damage only);
  agent-fired weapons stay hitscan (persistent projectiles = player-fired
  rows + placement); session ragdolls use the minimal model (ActorRecord
  carries no skeleton); ragdoll bone application is a pose hand-off
  (snapshot 11 named poses), not a Skeleton3D write.
- Tests: +18 C++ (1108 -> 1126), +6 GDScript (204 -> 210).
- Verification: ctest 1126/1126; hygiene 0/0 (352 files); clang-format
  clean; Godot headless import + run_tests 210/210 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: P4 vehicles (W7.x) and P5 water (W8.x); W6 combat/AI set done.

### P4 Step 32 — W7.1 vehicle spawn/visuals + W7.2 seats/mounts
- src/runtime/vehicle_seat.{hpp,cpp} (253+449): JcVehicleSeatTable with
  fixed order driver (0x5796b6e7), gunner (0x316ec15e), back (back_seat).
  Per seat: authored Matrix4x3, translation, yaw = atan2(v[2], v[8]);
  gunner adds gun availability (has_mg gate 0x2f61d80e), authored limits
  (0x9b92cd11/0x29ae9b9d/0x71b9da94/0x9fcd3bc1), named rates, gunner
  clip, pelvis_local. Occupant: seat_world = vehicle_pose x seat;
  occupant = seat_world x translate(-posed_pelvis_local) (gunner pelvis
  0.490 m, docs 7.14). Aim: yaw offset, authored clamp (native fallback
  +/-1.75, +/-0.42..0.70), rate-limited 2.2/1.6 rad/s (authored rates
  win). Canonical hashes.
- Spawn: vehicle records get the seat table + tire .lod child (optional;
  miss labelled, body spawn stands); JCSpawnResult tires/seats; result
  hash covers them; spawn_bridge reports tire/seat/mount data.
- Session: JCVehicleMountState (F-edge toggle, capsule suspension,
  occupant pinning, seat camera, gun aim seam); snapshot vehicle block;
  hash tail. game_root decorates vehicle actors (TireModel child,
  Seat_<i>_<kind> markers); camera_rig seat branch + FOV.
- Corpus census: 100 vehicle prototypes, 100 driver seats, 100 gun
  seats, 27 authored limits, 3 named rates, 24 has_mg; sheldons_jeep
  driver seat translation (-0.4, 0.63, -0.44), basis diag(-1,1,-1).
- Deviations (labelled): exit position native (no decoded exit position —
  seat basis +X x 1.2 m; capsule drops); gunner clip = shipped binding
  using_mtd_gun.anim (not a vehicle .epe field; .as decode deferred 3.4);
  gun rates named-only (rad/s assumption; hashed prototypes keep native
  1.6/2.2); tire .lod is one wheel model unplaced (hardpoints = W7.3);
  driver camera uses vehicle yaw (seat basis is a mirrored seated frame).
- Tests: +15 C++ (1126 -> 1141), +2 GDScript (210 -> 212).
- Verification: ctest 1141/1141; corpus green (A1M1 command stream 6691
  assertions); hygiene 0/0 (355 files); clang-format clean (18.1.8 binary;
  the /tmp/jg_cf wrapper lost its python module); Godot headless import +
  run_tests 212/212 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W7.3 vehicle physics wiring, W7.4 mounted gun, W7.5 route follow.

### P4 Step 33 — W7.3 vehicle physics wiring
- Bridge/session API: JCPhysicsSession + JCPhysicsBridge expose
  add_vehicle, vehicle_count, set_vehicle_input, set_vehicle_engine_state,
  set_vehicle_engine_output, get_vehicle_state (Dictionary mapping of
  every JCPhysicsVehicle* field; malformed keys reject structurally;
  linear_velocity added to the readback + hash tail). World gains
  restore_vehicle_state (pose + velocity + engine) and set_body_transform.
- Session drive: driver-seat mount lazily creates the Jolt chassis
  (native box proxy 1.0/0.4/2.0, 1200 kg, four wheels front-steer/
  rear-drive), steps the pure RPM/clutch model each 1/120 s tick, feeds
  SetDriverInput + half-per-wheel axle torque. move_z throttle, move_x
  steering, crouch brake, jump handbrake. Mount solve reads the chassis
  pose (root = COM - R*(0,lift,0)); occupant pinned to it; exit keeps the
  body and momentum.
- Determinism boundary documented: pure engine model is the authority
  (RPM/clutch/gear/axle force); Jolt integrates the chassis (labelled
  native). Fixed dt, no wall clock.
- Checkpoint: appended record kind vehicle_physics_state (60 B: stable
  index, pose, velocity, RPM/slip/torque/gear), captured and restored
  into registry + attached world. Registry has an additive
  JCVehiclePhysicsState tail field (finite-checked, hashed).
- Deviations (labelled): chassis uses a native box proxy (no decoded
  hull/mass in the registry; the bridge accepts any body dictionary so a
  decoded hull can be supplied); engine curves = decoded Sheldon section
  7.12 row as a native placeholder application; one Jolt vehicle per
  world (decoded single-slot rule); restore into a fresh session
  re-creates the Jolt body on next mount.
- Tests: +6 C++ (1141 -> 1147), +2 GDScript (212 -> 214).
- Verification: ctest 1147/1147; hygiene 0/0 (356 files); clang-format
  clean; Godot headless import + run_tests 214/214 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W7.4 mounted gun (M60: limits, aim, fire, muzzle/impact, gunner
  pose; sheldons_car), W7.5 vehicle route follow (autopilot sheldons_car
  to roadblock/safehouse while the player mans the gun).

### P4 Step 34 — W7.4 mounted gun
- Gun runtime (vehicle_seat + game_session): look drive (look_yaw/pitch
  x native 0.01 rad/unit) through jc_mounted_gun_aim with authored limit
  clamp and named/native rate limiting per fixed tick; fire from the
  masked gun combat (mounted weapon row resolved by the prototype's
  authored mounted_weapon name, native fallback id 5) with cooldown/
  magazine/spread stream/muzzle+sound ids from the row. Shot origin =
  decoded mount pivot (matches the reference mounted_gun_fire_origin),
  direction = clamped aim incl. recoil clamp; hitscan/pellets via
  jc_combat_fire_from (new narrow shared helper) + apply_shot_damage;
  projectile rows spawn persistent entities; explosive rows reuse W6.5
  placement; own vehicle erased from the trace. Recoil +0.014 rad per
  shot, decays 8 rad/s at the next mounted tick (kick survives its
  firing tick). On-foot combat frozen while manning (edge tracker stays
  current).
- Gunner pose: Drive anim input kept; using_mtd_gun.anim binding, native
  drive stand-in, pelvis height, aim/recoil exposed as gunner_pose (no
  new anim state until 3.4).
- sheldons_car pinned (corpus): hashed A1M1 MV sheldons_jeep.epe mount
  (0, 2.45, 2.443164), 180-degree basis, has_mg=1, pitch [-0.37, 0.90],
  yaw [-0.95, 0.95], no named rates, weapon Sheldons M60 (id 34, 80 dmg,
  60 m, 0.075 s, unlimited hitscan); named LAVE_006 limits [-0.30,1.00]/
  [-1.10,1.10], authored rates 1.2/1.9, Mounted M60 (id 5, 100 dmg, 75 m).
- Deviations: fire origin = mount pivot (fireeffectpos is model-local;
  frame relative to mount undecoded); no heat model (no heat column;
  unlimited rows report -1); muzzle/audio minimal native presentation
  (authored particles = W2.7).
- Tests: +7 C++ (1147 -> 1154), +3 GDScript (214 -> 217).
- Verification: ctest 1154/1154; corpus sheldons_car 1/1; hygiene 0/0
  (357 files); clang-format clean; Godot headless import + run_tests
  217/217 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W7.5 vehicle route follow (autopilot sheldons_car along the
  native route to roadblock/safehouse while the player mans the gun).

### P4 Step 35 — W7.5 vehicle route follow (P4 exit)
- Pure follower src/physics/route_follow.{hpp,cpp} (198+300): pose in ->
  drive input out. Waypoint seek 8 m arrival / 6 m loop skip; steering
  +error*1.6 forward / -error*1.2 reverse (+1 = right, native); speed
  tiers 17/9/4 m/s by heading error; DOC 7.13 slope caps 0.60 -> 5 m/s,
  0.38 -> 7 m/s, native descent -0.90 -> 11 m/s; near-goal speed
  max(3, d*0.35) within 45 m; brake 0.8 above target+2.
- Stuck/retry: 2.5 m anchor, 2 s, |v| < 1.5 -> 1.1 s reverse (extends
  while |heading error| > 0.35, DOC); reverse end retry 2 -> skip one
  waypoint, retry 4 -> snap to nearest later waypoint. Recovery ladder
  jc_route_recovery_climb(stucks): 0.9 -> 0.6 at four stucks; beyond the
  4 re-plan budget -> 1.35 fallback + recovery_exhausted + replan_requested.
- Session (phase 3c, seat-independent): start_vehicle_route (explicit
  polyline), start_vehicle_route_to (planner + retry tiers + .rds graph +
  static OBBs), stop, vehicle_route(), completion-token setter, road-graph
  attach. Auto-start while manning the gunner seat once per VM objective
  (marker goal, >= 20 m); objective change stops/re-starts; exit stops
  and re-arms; completion stops and feeds the token through process_token.
  Manual driver input yields to an active route.
- A1M1 plan (corpus): sheldons_car spawn (14634.82, 71.42, -13774.64) ->
  3_a roadblock marker (12063.88, 116.09, -13709.89) = 217 points,
  4335.5 m (road 4298.4, offroad 37.1), retry tier 0, source road.
- Trace hash: FNV-1a per fixed tick over tick/waypoint/flags/pose/yaw/
  speed bits/inputs/heading error/target speed/retries/skips/stucks/
  recovery climb; state hash separate canonical; session hash appends
  route state after the mount hash (tail only).
- Deviations (labelled): route auto-start policy native (no decoded
  route-start token; VM objective marker is the goal, one attempt per
  objective, 20 m min); completion token caller-configured (original
  rule undecoded; in A1M1 the roadblock trigger still fires from the
  player position sampled by the VM while riding); slope caps decoded
  5/7 vs reference drive loop 9/13; single Jolt vehicle slot; corpus
  follow uses a labelled kinematic model, not Jolt.
- Tests: +13 C++ (1154 -> 1167), +1 GDScript (217 -> 218).
- Verification: ctest 1167/1167; corpus green; hygiene 0/0 (360 files);
  clang-format clean; Godot headless import + run_tests 218/218 + smoke
  + shaders 17/17; exported symbols unchanged.
- MILESTONE P4 COMPLETE (vehicle enters/drives, mounted gun, route to
  roadblock; frontend user-run).
- NEXT: P5 water (W8.1 buoyancy integration first).

### P5 Step 36 — W8.1 buoyancy integration
- src/physics/buoyancy_integration.{hpp,cpp} (182+390): floating-body
  model/state/step API + decoded SEVE_008 constants. jc_floating_body_step
  = decoded jc_water_step (Boyancy -> boat -> SeaVehicle tail -> damping
  tail -> Havok integrate order) + NATIVE torque/pose integration; fixed
  field order, FNV-1a output hash, no wall clock. Sphere world transform,
  point velocities, plane gate strict water_level > aabb_min_y + 0.15 (D4;
  caller override else sphere-probe AABB, labelled native).
- Determinism boundary: the pure C++ state is the authority; the Jolt sea
  chassis is presentation/collision, synchronized from the pure state in
  phase 7 after the Jolt step (chosen because W8.1's acceptance is
  deterministic float tests and the project determinism gate needs a pure
  authority; documented). mGravityFactor 9.82/22 applied to both the Jolt
  body and the pure gravity input so the decoded F_lift balance holds.
- Sea chassis (jc_physics_world + physics_bridge): JCPhysicsSeaChassisDesc
  (hull from caller — RBMDL convex hull when resolved, box proxy
  otherwise; OffsetCenterOfMassShape(-shapeCOM); tensor diag 3.2e6
  verbatim; mass 80,000; gravity factor) via add_sea_chassis, main-thread.
- Checkpoint: floating_body_state record appended after vehicle_physics_
  state (60-byte v1 payload; stable-id namespace 0xC0000000; pose/
  rotation/linear+angular velocity/damp_val); restore applies to registry
  and attached body. Configs are not serialized (same bound as W7.3).
- Registry: JCFloatingBodyRuntimeState tail field (hashed). Snapshot
  floating_bodies block. Hash tail after the route state.
- Deviations: Jolt contact response not fed back to the pure state
  (documented bound); PFX body <-> pfxBoyancy association caller-side (no
  decoded link evidence); angular accumulation/pose integration native.
- Tests: +18 C++ (1167 -> 1185), +2 GDScript (218 -> 220).
- Verification: ctest 1185/1185; hygiene 0/0 (363 files); clang-format
  clean; Godot headless import + run_tests 220/220 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W8.3 water contact particles + audio, then P6 (W2.5-2.9, W9.4,
  W10 rest, W11.2 front-end, W11.4, W11.5).

### P5 Step 37 — W8.3 water contact particles + audio (P5 exit)
- src/runtime/water_fx.{hpp,cpp} (169+210): pure per-tick event extraction
  with hashed determinism. Kinds: player_enter (W4.5 edge, gated by
  water_ticks <= 1), player_exit, player_swim, projectile_splash (W6.5
  water impacts only), body_splash (W8.1 row active, sum_volume > 0,
  speed >= 1 m/s), hull_spray (speed >= 4 m/s within 2.5 m of surface).
  Events carry tick, position, intensity, source, seed (FNV of all). Fixed
  emission order; block hash folds count + kind counts + events. Session
  hash tail order: ..., vehicle mount, vehicle route, floating bodies,
  water fx.
- godot/scripts/water_fx.gd (319): data-driven presentation mapping
  (particle_config() returns a plain Dictionary so a P6 authored-effect
  table can replace the native curves). Decoded anchors (5.9): atlases
  water_ring.dds 2679611970 (512x128, 4x1), particle_water.dds 662255893,
  bubble.dds 4190819503; ring lifetime 2.22656 s; bubble 1.5 s + upward
  force 1.398; water_bullet token. Atlases fetched from content by record
  id through the new bridge water_particle_texture (real decoded DDS).
- Native (labelled): all event kinds, thresholds, intensity curves,
  hull-spray rule, kind->atlas mapping, frame choice, particle params and
  audio bank names (water_splash/water_swim/water_spray) — no decoded
  water-contact event or sound table exists. Sound plays only when the
  director resolves the name; otherwise a counted skip.
- Deviations: W8.1 rows carry no plane-gate flag (sum_volume > 0 is the
  contact gate; JcWaterFxBodySample.gated exists for future callers);
  presentation edge tracker not checkpointed (resets on restore; enter
  edge is water_ticks-gated so no spurious re-entry); hitscan water
  impacts are not events (the combat snapshot has no material read-out).
- Tests: +11 C++ (1185 -> 1196), +10 GDScript (220 -> 230).
- Verification: ctest 1196/1196; hygiene 0/0 (368 files); clang-format
  clean; Godot headless import + run_tests 230/230 + smoke + shaders
  17/17; exported symbols unchanged.
- MILESTONE P5 COMPLETE.
- NEXT: P6 full presentation — W2.5 shadows, W2.6 vegetation, W2.7
  particles, W2.8/2.9 material/HUD rest, W9.4, W10 rest, W11.2 front-end,
  W11.4, W11.5; then P7 (W12 all missions, W13 hardening).

### P6 Step 38 — W2.5 shadows
- src/extension/shadow_mask_plan.{hpp,cpp} (297+414): pure plan + hash pin
  0x744714f22b0378c9. DECODED (5.6): 1024^2 X8R8G8B8, white clear, black
  coverage + 41 white writers (99.57% white, 1,312 black, bbox, RGBA FNV),
  receiver u/v/d rows + lengths, extents 238.941x286.699, depth 395.26481,
  c13 to-sun, caster kinds + census 41+41+23+6 = 111, 64 m follow cell,
  captured eye/centre, bilinear clamp tap (no receiver compare), overlay
  term 0.6+0.4*mask, SRCALPHA/INVSRCALPHA/ADD.
- NATIVE (labelled): RGBA8 target mapping, look-at basis construction,
  Camera3D mapping (size 2*half_height, u squeeze 0.83355, eye depth/2,
  near 1, far 396.26481), sun-match tolerance 0.99999, Y composition,
  caster policy rules (base mesh, AABB cull 1 m, alpha-test), placeholder
  caster proxies, HUD multiply composite.
- Godot: mask pass (SubViewport 1024^2, light camera from the basis,
  caster override material, white clear), overlay + A/B toggle, 64 m
  camera-follow (per rendered frame = camera cadence, documented).
  Headless-safe. game_bridge exposes shadow_render_report/
  shadow_follow_centre/shadow_receiver_uv. material_builder gains
  build_shadow_mask_material + shadow_render_report.
- Uniform gap (reported): jc_shadow_mask.gdshader declares only
  coverage_color (no sampler) — the mask consumer tap and overlay
  composite cannot ride it; HUD overlay uses CanvasItemMaterial multiply
  and game_root.shadow_mask_texture() feeds the terrain-detail overlay's
  shadow_mask sampler. Receiver matrix stays in the plan.
- Deviations: overlay node does not carry the jc_shadow_mask shader
  (spatial caster shader with no sampler; gap documented); casters are
  native placeholder proxies (real casters arrive with W3/W6/W7
  instances); no corpus case (captured target 0x202623d0 is a runtime
  render target, not an archive record).
- Tests: +11 C++ (1196 -> 1207), +5 GDScript (230 -> 235), +smoke.
- Verification: ctest 1207/1207; hygiene 0/0 (372 files); clang-format
  clean; Godot headless import + run_tests 235/235 + smoke + shaders
  17/17. Frontend frame diff user-run.
- NEXT: W2.6 vegetation, W2.7 particles, W2.8 pass policy, W2.9 gate,
  W9.4 minimap, W11.2 front-end, W11.5 screens.

### P6 Step 39 — W2.6 vegetation
- src/assets/vegetation_reader.{hpp,cpp} (238+982): XML tables tree_N
  (name, lodfile, radius, bushcount, has_collision, point-sprite UV),
  set_N (weighted tree/bush rows, grass rows, maxslope, minheight,
  far_tree_layer), grass_N (rect, width/height, scale range, spread,
  sway); Land-cover 1024^2 (record 3239023034), TreePoint.dds
  (1557427879), grass sheet.
- src/extension/vegetation_plan.{hpp,cpp} (255+723): DECODED inputs with
  NATIVE placement rules (labelled, never promoted): 7 m cells nearest-
  first, 1,000 m radius, 6,000 tree cap; 4 m cells, 120 m, 1,485 grass
  cap; set choice by height/land colour with tie-break; density 0.10
  beach / 0.62+0.30*g land; slope from maxslope; scale/yaw from a hash
  stream; weighted type draw, jitter, radius clamp, fallback stand-in
  order; card expansion (two crossed quads from the TreePoint rect;
  degenerate rect -> full atlas flagged); fallback list of five hard
  negatives with stand-ins; LOD rules (tree/card 1,000 m, grass 120 m,
  fade self); canonical FNV-1a plan hash. minheight/far_tree_layer not
  applied (decoded fields, meaning not decoded).
- godot/scripts/vegetation_layer.gd (273): MultiMeshInstance3D per type,
  jc_vegetation_* ShaderMaterials (declared uniforms only), distance
  visibility, headless-safe; game_bridge vegetation plan report.
- Corpus census: 30 types / 7 sets / 10 grass, 534 properties, 44
  unknown, 2 invalid (set_2 empty treetype_0/bushtype_0); reduced-space
  plan at anchor (14656,-13696): 400 trees / 200 grass / 400 cards, 0
  fallbacks, hash 2845175636865291711, identical twice; TreePoint 1024^2
  DXT5, land cover 1024^2 DXT1.
- Uniform gaps (reported, no shader edits): jc_vegetation_bump sets
  texture_diffuse/normal, sun_ambient/diffuse/to_world, instance_color;
  rev1w/rev2w/shadow_occlusion stay captured defaults (t2.w shadow tap
  unknown). jc_vegetation_tex1a both uniforms set. VegetationTex1 PS95
  deferred -> StandardMaterial3D. FoliageBillboard has no shader
  (billboard VS unknown) -> cards use jc_vegetation_tex1a (native
  choice). DetailVertexColors -> jc_diffuse (second UV deferred).
- Deviations: vegetation attaches once under World3D at the start
  position (refresh call exposed, not chunk-driven); frontend draws card
  quads not tree .lod meshes (lod names carried); ground Y = terrain
  height (mesh min-Y offset needs mesh bounds); grass.dds decodes
  256^2 DXT3 in all four archive matches vs docs 5.8 DXT5 (reported, not
  promoted); corpus plan test uses reduced radii (default caps covered
  synthetically).
- Tests: +12 C++ (1207 -> 1219), +6 GDScript (235 -> 241).
- Verification: ctest 1219/1219; corpus green; hygiene 0/0 (380 files);
  clang-format clean; Godot headless import + run_tests 241/241 + smoke
  + shaders 17/17; exported symbols unchanged.
- NEXT: W2.7 particles/decals/effects, W2.8 pass policy, W2.9 gate loop,
  W9.4 minimap, W11.2 front-end, W11.5 screens.

### P6 Step 40 — W2.7 particles/decals/effects
- src/assets/particle_reader.{hpp,cpp} (231+779): particles.bl catalog
  (269 resources, wrapper 0x59427258, variants 0x1f8fa9f6/0xef911d14/
  0x6b7d9fdd/0x525a07d4, 807 nodes, 1,076 variants) + XML effect documents
  by evidenced id (size, opacity, damping, force, colour deltas, animation
  begin/end/loop/fps, windows, blend, lifetime, radius, texture path) +
  13 atlas identities (record, size, grid).
- src/extension/particle_plan.{hpp,cpp} (281+847): DECODED catalog/
  documents/atlas joins; NATIVE (labelled) behaviour classification by
  name tokens, material family, event->behaviour and event->atlas
  defaults, seven procedural fallback definitions, decal quad template
  (no shipped decal record exists). Canonical plan hash.
- godot/scripts/particle_layer.gd (389): event-driven one-shots from
  effect definitions (CPUParticles3D/billboard quads), jc_emissive/
  jc_decal materials (declared uniforms only), AtlasTexture frames,
  procedural fallback. Headless-safe. water_fx.gd overlays the decoded
  plan curves additively (their Dictionary contract stays stable).
  game_root scans the 24 MiB non-SARC band at start for the documents
  (PARTICLE_SCAN_DOCUMENTS=false disables).
- Corpus census: catalog 269, docs 301 (2,621 records scanned, 0
  rejected), matched 254, sub-effects 26, fallback 15, atlas resolved
  279 / missing 1, additive 96, animated 126; behaviours muzzle 16,
  shell 2, impact 37, explosion 107, water_ring 6, bubble 2, generic
  125; plan hash 16384287122740309565.
- Uniform gaps (reported, no shader edits): jc_emissive (texture_diffuse,
  tint) lacks blend/additive routing, 0.004 discard, per-frame UV
  animation, curves, billboard transform; jc_decal (texture_diffuse,
  light_color) lacks polygon offset (OPEN), blend routing, fade.
- Deviations: sub-effect docs 26 vs reference 25 (lenient numeric-root
  sniff); sub-effects kept as separate plan rows; particle_atlas_texture
  delegates to the existing water_particle_texture path; game_root
  scans the non-SARC band once at start.
- Tests: +16 C++ (1219 -> 1235), +6 GDScript (241 -> 247).
- Verification: ctest 1235/1235; corpus 16/16 -R particle; hygiene 0/0
  (388 files); clang-format clean; Godot headless import + run_tests
  247/247 + smoke + shaders 17/17; exported symbols unchanged.
- NEXT: W2.8 pass/alpha policy, W2.9 gate loop, W9.4 minimap, W11.2
  front-end, W11.5 screens.

### P6 Step 41 — W2.8 pass/alpha policy
- JcMaterialPassPolicy per family (jc_material_pass_policy_for_name,
  derived from the family row so blend cannot diverge): blend, depth
  write/test, cull, sort layer, render priority, winding, per-aspect
  provenance. All families cull back + depth test on (native default; 5.7
  silent); winding normalized_outward_ccw except *Skinned* = preserved
  (2.4 decoded). Blend/depth/sort per 5.7 decoded: opaque W/T, alpha-test
  W/T, alpha-blend no depth write, additive (AdditiveAlpha) no write,
  priority 1, sort A.
- Applied at runtime where Godot allows: render_priority (p0/p1), mix
  blend default, ALPHA write -> transparent pipeline, cutoff uniform,
  StandardMaterial3D full policy. Deferred (shader-level, reported):
  texture-sorted opaque order, discard < 0.004, blend_add not declared,
  cutoff without uniform, ALPHA-routing mismatches (VegetationBump,
  VegetationTex1A, Window).
- Shadow mask pass (W2.5 consistency): O, W/T, cull back, sort O/prio 0,
  winding N; depth-write provenance decoded 5.6; report mismatches = [].
- Hash pin changed DELIBERATELY: 0xafe7637c4d43a3b5 -> 0x48e62ac794deba4e,
  version v1 -> v2 (now covers every pass-policy field + provenance).
- Deviations: cull native back for every family (5.7 silent; 2.4 gives
  winding only); additive depth/order native (5.7 states factors only);
  terrain/overlay families stay in the W2.2 terrain plan; shadow mask has
  its own W2.5-consistent policy.
- Open for a deliberate .gdshader edit later (outside W2.8): vegetation
  shaders write ALPHA so Godot routes them transparent (needs
  ALPHA_SCISSOR_THRESHOLD or depth_prepass_alpha for the depth-writing
  alpha-test path); jc_emissive declares no blend_add; jc_window writes
  ALPHA despite an opaque policy.
- Tests: +4 C++ (1235 -> 1239), +3 GDScript (247 -> 250).
- Verification: ctest 1239/1239; hygiene 0/0 (388 files); clang-format
  clean; Godot headless import + run_tests 250/250 + smoke + shaders
  17/17; exported symbols unchanged; no .gdshader edited.
- NEXT: W2.9 frame-4230 gate loop, W9.4 minimap, W11.2 front-end, W11.5
  mission complete/fail screens.

### P6 Step 42 — W2.9 frame-4230 gate loop
- Capture mode: game_root --frame4230[=PATH], --frame4230-mission,
  --frame4230-warmup, --frame4230-size, --frame4230-keep-hud,
  --frame4230-keep-player. Camera from JCWorldAssembler.frame_camera_
  params()["transform"] + FOV 65 (same C++ composition as the
  Frame4230Camera node; no duplicated GDScript constants). Default
  640x480, build/frame4230_capture.png, warmup 8 frames, sim frozen.
  Headless = labelled SKIP (prints frontend + gate commands, writes
  nothing, exit 0). Driver tools/capture_frame4230.gd forces the mode.
- Gate reference external (assets untracked): $JC_FRAME4230_REFERENCE or
  <dev-tree>/out/render-origin/oracle-sw-4230.ppm; regeneration pipeline
  documented in the gate docstring.
- APPROX ROI refinement (640x480) from oracle row scans: terrain
  (0,0,640,480) -> (0,0,640,160) (oracle rows y0..159 mean luma 121.8);
  water (0,140,640,20) -> (0,160,640,320) (y160..479 mean luma 53.8; old
  band was the transition); player NEW (240,170,165,310) (decoded m11
  world-mask rect); shadow unchanged (9,49,514,374) now labelled
  diagnostic placeholder (no decoded screen projection; shadows off in
  baseline); hud/beach/interior unchanged; sky none confirmed (pitch
  -49.17 deg, horizon off-screen).
- ctest-able piece: Python gate suite in ctest (frame4230_gate_python):
  identical images pass, shifted/wrong-colour fail, ROI table refined,
  band means + CLI.
- Real run on this desktop (Metal, A1M1, external corpus): capture
  saved; gate vs oracle FAIL, world PSNR 9.95 / SSIM 0.472 / mean_abs
  73.1 — expected (visual parity not done). The loop runs end to end and
  reports honestly.
- Known blocker for PASS (frontend): the water surface is a fixed plane
  at the world origin (_create_water), ~20 km from the frame-4230 eye;
  the water ROI cannot match until coverage is camera/player-relative.
- Tests: +1 ctest python suite, +4 Python (28 -> 32), +3 GDScript
  (250 -> 253).
- Verification: ctest 1240/1240; hygiene 0/0 (390 files); clang-format
  clean; Godot headless import + run_tests 253/253 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W9.4 minimap, W11.2 front-end, W11.5 mission complete/fail
  screens; gate PASS is user-run with a reference render.

### P6 Step 43 — W9.4 minimap
- src/runtime/minimap_plan.{hpp,cpp} (335+715): DECODED (cited): minimap
  rect 0.874, 0.00995, 0.112, 0.16; 25 CGuiMapIconType records (index,
  name, texture, half extents, category, offset, draw order, start-
  enabled); zoom curve z in [0.3,1.3], target clamp(1.3-(hspeed-3)/20),
  rates 1.2/0.1, radius (rect_w/2)*4096/z (reuses JcMinimapZoom); heading-
  up projection + marker policy reused verbatim from hud_layout (objective
  clamps, others skip outside radius); compass factors; north vector
  (-sin h, cos h); ocean colour 107,130,99; world grid origin -16384,
  span 32768 m, 512 texels, 64 m/cell + inverse.
- NATIVE (labelled per field): icon-role name rule; draw-order application
  (stable ascending, shipped-order ties); icon pixel size = half extent
  x rect width; pixel placement (heading-up y-up, north-up unrotated
  y-down); raster rotation pi+heading / 0; arrow angle 0 / pi-heading;
  height-ramp equivalent of the undecodable tile bake (10 stops from
  6.4); road raster use; additive strip blend; actor/vehicle categories
  opt-in OFF (no decoded icon type; the original plots neither).
- JCGameBridge.minimap_state(snapshot): plan hash, draw-ordered icons,
  category policy, raster stack + bounds, art census, provenance counts,
  one frame (icons with world/rel/rect, zoom, rotation, north, compass,
  counters, hash). HudLayer.apply_minimap(frame).
- Corpus: 25 records, indices 160..179, start-enabled 25, textures 25;
  roles objective 1, briefing 1, interest 4, unknown 19; categories
  0:12 1:3 2:10; draw orders -1:5 0:20; frame 4230 z radius 764.585 m,
  25/25 icons placed.
- Deviations: report helper in hud_art_bridge (shares the HUD asset
  index; bound method on JCGameBridge as required); actor/vehicle markers
  modelled but default-off; Godot raster uses the decoded
  hud_minimap_raster.dds strip over the ocean colour (the height-ramp/
  road bake is exposed in C++ but not baked in Godot yet).
- Tests: +15 C++ (1240 -> 1255), +7 GDScript (253 -> 260).
- Verification: ctest 1255/1255; corpus green; hygiene 0/0 (394 files);
  clang-format clean; Godot headless import + run_tests 260/260 + smoke +
  shaders 17/17; exported symbols unchanged.
- NEXT: W11.2 front-end (match original menus), W11.5 mission complete/
  fail screens; then P7 (W12 all missions, W13 hardening).

### P6 Step 44 — W11.2 front-end + W11.5 mission screens
- src/runtime/frontend_plan.{hpp,cpp} (541+1785): frontend_pc.bl parsed via
  Raw Property (177 objects: 7 CGuiMenuWindow, 25 CGuiTextObject, 16
  CGuiRadioBtnGrp, 3 CGuiSpinner, 2 CGuiLoadSave, 11 CGuiAnimatedWindow,
  2 CGuiWindowObject, 13 page containers), frontend.csv join (English
  column, unresolved keys kept raw), 9-page action graph (Main, Options,
  SaveLoad, Missions, General, Hud, Video, Audio, Controls), navigator,
  16:9 fraction math, natural mission order (A1M2 < A1M10), canonical
  FNV-1a hash. Per-field provenance (authored/native/missing); Missions
  page native (no authored page evidence).
- Corpus census: shipped pages 8, logical items 57 (authored rows 31),
  commands 30 mapped / 1 unmapped (Credits), strings 109 resolved / 12
  missing (composite {GUI_...} formats + literals like 640x480), art
  font_pda, font_pda_small, frontend_beta_arrow, terminal_9 all present.
- src/extension/frontend_art_bridge.{hpp,cpp} (91+673): plan report, art
  resolver (largest decoded copy wins; record id/payload/RGBA hashes),
  navigator report, JCFrontendArt (6 textures + 2 FontFiles in Godot).
- godot/scripts/frontend_menu.gd (1069): page renderer from the authored
  fractions, navigation matching the action graph, SaveLoad/Missions
  runtime rows, mission result screens. game_root (262 added) creates the
  front-end and wires W11.5: outcome_name -> menu action once -> result
  overlay (MISSION COMPLETE/FAILED banner, Retry / Next mission /
  Continue; next id from frontend_next_mission in natural order; Retry
  restarts active_mission_id; Continue -> front end Main).
- game_bridge: frontend_plan(), frontend_art(), frontend_navigate(),
  list_missions(), static frontend_next_mission().
- Deviations: Controls page object class differs from the reference
  (shipped CGuiAnimatedWindow, accepted either; row metrics native); the
  second empty CGuiLoadSave parsed but unassigned; parent_fe_startgame
  rows folded into Play/Continue/SaveLoad; settings values are UI-only
  cycling (W11.4 deferred, nothing persisted); arrow is the font glyph
  '>' (shipped arrow texture exposed, not composited); frontend.csv
  first archive match (350 keys) mirroring the reference; oracle shots
  user-run.
- Tests: +9 C++ (1255 -> 1264), +18 GDScript (260 -> 278).
- Verification: ctest 1264/1264; corpus 8/8 -R frontend; hygiene 0/0
  (401 files); clang-format clean; Godot headless import + run_tests
  278/278 + smoke + shaders 17/17; exported symbols unchanged.
- P6 essentially complete (W11.4 settings persistence deferred per
  decision; oracle/frontend comparisons user-run).
- NEXT: P7 — W12 all shipped missions playable (mandatory), W13
  performance/hardening/release.

### P7 Step 45 — W12.1 mission ids/data
- MissionCatalog extended: single 201-row shipped table (21 mission, 123
  activity, 6 area, 22 briefing, 29 global; unique ids ascending) with
  entry metadata, add_shipped/shipped/resolve_mission/census. Display
  names from shipped missions.bl CMission rows (A2M10 keeps the shipped
  label A1M10 verbatim).
- Corpus: total 201, resolved 201, unresolved 0, all 201 parse with
  non-empty bytes. Data-driven start path (game_bridge resolves payload
  from the archive); list_missions() returns the full catalog for the
  front-end Missions page and W11.5 next-mission flow.
- Deviations: A1M25 resolves here (si_cou_intestinofinal.blo, 2/3
  positions) where the reference README says it exercises the fallback
  (same rule; likely fast-path nested-record exclusion) — pinned as a
  report contract, not the reference outcome. A2M10 query/matched 45/44
  vs the reference 16/15 (same nested-record reason); scene, distance
  1.727 and terrain rect x189..204/z232..239 match exactly. Attach table
  unchanged.
- Tests: +7 C++ (1264 -> 1271), +3 GDScript (278 -> 281).
- Verification: ctest 1271/1271; corpus 2/2; hygiene 0/0 (402 files);
  clang-format clean; Godot headless import + run_tests 281/281 + smoke +
  shaders 17/17; exported symbols unchanged.
- NEXT: W12.2 per-mission acceptance (named routes, token gates),
  W12.3 mission-specific classes, W12.4 playability sweep.

### P7 Step 46 — W12.2 per-mission acceptance
- Harness tests/cpp/mission_acceptance_harness.{hpp,cpp} (163+454):
  per-mission route (authored token walk in root order, scripted positions
  at objective markers / trigger volume centres / distance-trigger range
  edges, 600-tick settle, FMV outro end), completion definition, unhandled
  census by system and class, exact retained list, token/command/state
  hashes, two-run evidence, 201-mission aggregation with aggregate hash.
- Token lowering: 32 exact rows + 1 shape class (wanted, world_streaming,
  population, province, hud_message, faction, side_mission, traffic,
  support, inventory, object-scoped {GUID}::event) as documented handled
  dispositions routed to the named engine system (no invented command,
  no VM state effect; each class tested: unhandled empty, no command,
  state hash unchanged). Coverage base table now sized by initializer.
- Census (all 201 missions, two runs identical): unhandled 3561 ->
  1504 (-2057, -57.8%); aggregate hash 71cdca84f4e2e080 ->
  0bc371e9415aa7eb. 123 complete, 0 outro, 67 stopped playing (66
  objective-less), 11 failed (shipped gameover tokens fired by the
  exhaustive walk), objectives 338/349 satisfied, 13444 tokens, 5494
  commands. Remaining classes: mission_local 571, unknown 933 (no engine
  class remains).
- A1M1: route 5/5 complete, unhandled 336 -> 200 (aggregate walk);
  W5.3 narrow walk ceiling 154 -> 77 (deliberate pin update).
- Notes: remaining vocabulary is mission-local (a1m1_*, a2m07_*,
  a3m17_*, m6_*, race/safehouse verbs) + GUID events already routed; the
  decoded consumer lists should be preferred over prefix heuristics.
  MemorySave stays unhandled deliberately (exact case-sensitive matching
  is the decoded rule). 66 objective-less missions need a documented
  mission-complete-token definition before the sweep can call them
  playable; the 11 failures are exhaustive-walk artifacts (fail tokens
  fed), not route failures.
- Tests: +21 C++ (1271 -> 1292).
- Verification: ctest 1292/1292; corpus census green; hygiene 0/0 (405
  files); clang-format clean; Godot headless run_tests 281/281 + smoke +
  shaders 17/17.
- NEXT: W12.3 mission-specific classes, W12.4 playability sweep, W13
  hardening.

### P7 Step 47 — W12.3 mission-specific classes + W12.4 sweep
- W12.3 consumer lowering from the reference mission.cpp lists (not
  prefix heuristics): CTrigger.event_tokens (0xcd4ec2fa) indexed and
  applied as the trigger DISABLE list; trigger entry now fires
  action_tokens only (jcause N2.4, gate_trigger_token). CRelay
  extra_enable/extra_disable (0x39e82511/0x884ed8bb) indexed as consumed
  inputs with a documented INERT disposition (enacting needs a relay
  enabled flag, which changes the pinned checkpoint format in
  mission_flow.cpp — outside scope, W13 item). MemorySave exact spelling
  -> capture_checkpoint (corpus spelling; exact matching kept, no case
  folding).
- Aggregate unhandled 1504 -> 832 (-672); mission_local 571 -> 227,
  unknown 933 -> 605; commands 5494 -> 5278. A1M1 still 5/5 complete
  (acceptance unhandled 200 -> 68; narrow-walk ceiling deliberately
  77 -> 49).
- W12.4 sweep (harness): playable = VM completes under the scripted
  route AND world assembles headlessly (world half = W1.2 mapping report
  + mapped scene payload present + jc_parse_blo with >= 1 top-level
  record; rendering stays frontend, documented; labelled fallback
  reported but not blocking). 201 missions: playable 123, blocked 78,
  vm_complete 123, world mapped 201, resolved 43, fallback worlds 158,
  renderable 201. Report hash 0x945c1c18ce9244ba. Blocked reasons:
  vm_no_objectives 64, vm_failed 11, vm_objectives_active 3,
  vm_missing_tokens 30; missing tokens by class: unknown 232,
  mission_local 11. Every blocked mission prints its exact
  class:token list; no silent skips.
- Remaining 832 missing tokens are mostly producer-only events
  (CTrigger.action 819, CRelay.out 326, CTimerObject.fire 274 origins)
  with NO decoded consumer in the reference either — honest blocked
  vocabulary, not a bug. High-volume undecoded classes for W13:
  CGroupSpawner 2723 roots, CInfoMessage 476, CBookMark 425, CItemPickup
  164, CCreationMsg 141, CCheckPoint 118, CUserInputObject 121,
  CGuiTimerWindow 36, CTrain/CTrainWagon 23, CSplineAnimation 5.
- Notes: the reference matches mission events case-insensitively
  (contains_token); this port matches exactly (a full case rule is a
  deliberate W13 decision). 158 of 201 missions take the labelled W1.2
  fallback scene (revisit the cover rule in W13).
- Tests: +3 C++ (1292 -> 1295).
- Verification: ctest 1295/1295; corpus sweep green (1045 assertions);
  hygiene 0/0 (405 files); clang-format clean; Godot headless run_tests
  281/281 + smoke + shaders 17/17.
- NEXT: W13 hardening/release (performance, determinism audit, docs,
  release checklist).

### P7 Step 48 — W13.1 batching/streaming budgets
- godot/scripts/prop_batch_layer.gd (500): one MultiMeshInstance3D per
  (family, LOD level, budget batch) over ordered static prop nodes
  (WorldInstance_* under the mission world root only; spawn-bridge
  actors stay individual). Family key = batch_family meta > .rbm ref >
  mesh path > per-call unique. Grouping/budget/attach order is the pure
  C++ seam jc_plan_prop_batches (streaming_bridge); GDScript _plan_local
  is the documented no-extension mirror.
- Budget: 1024 instances/batch default (flush on full, next batch in
  item order), max_batches cap 0 = unbounded; overflow counted in
  flushed_batches, cap tail in dropped_batches/dropped_instances. Plan
  digest FNV-1a over family/LOD/batch/item indices.
- Chunk batching: the existing per-chunk shared terrain quad (512 m chunk
  across cells) + per-cell MultiMesh already implement it; this step pins
  drain FIFO = streamer canonical order and exposes counters
  (terrain_chunk_nodes, terrain_shared_cells, instance_multimesh_groups,
  instance_single_groups, drain_batch_limit, last_drain_order).
- Async decode: LOD arithmetic on WorkerThreadPool over main-thread-
  prepared plain arrays; attach strictly main-thread plan order. Mesh/
  material resources never cross threads. Decode-mismatch cross-check
  against the authoritative plan (0 mismatches). Note: add_group_task
  never executed its callable in this headless build, so add_task +
  wait_for_task_completion is used.
- LOD: distance bands 256 m / 1024 m, labelled NATIVE (shared with the
  streaming policy; .lod float semantics unknown per docs 2.3). Chain
  length/meshes decoded when supplied.
- Determinism: async vs sync plan hash, attach order, groups, node
  census identical; simulation state hash unchanged by batching.
- Deviations: batching is a presentation layer over world-assembler
  nodes (originals hide, nodes stay for smoke tests) rather than an edit
  to world_assembler.cpp; same-family items share the first item's
  material (MultiMesh has no per-instance materials; conflicts counted,
  never claimed identical); async covers numeric LOD decode only.
- Tests: +5 C++ (1295 -> 1300), +9 GDScript (281 -> 290).
- Verification: ctest 1300/1300; hygiene 0/0 (407 files); clang-format
  clean; Godot headless import + run_tests 290/290 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W13.2 instrumentation, W13.3 cross-platform Jolt symbols, W13.4
  packaging/docs, W13.5 two full A1M1 runs byte-identical + release gate.

### P7 Step 49 — W13.2 instrumentation
- Diagnostics model (src/runtime/diagnostics, extended): counters in fixed
  enum order (existing 15 + archive_reads, package_cache_misses,
  package_cache_bytes, draws, triangles); JCDiagnosticPhase 12 entries
  (input, mission, player, agents, vehicles, projectiles, physics, apply,
  animation, checkpoint, diagnostics, snapshot) as phase_ticks[12];
  gauges physics_active_bodies (last-write-wins, never summed) +
  mission_state_hash + caller-fed frame samples. Canonical FNV-1a hash
  over domain tag, counters, phase ticks, mission hash, body gauge, frame
  samples; canonical text report in the same order.
- Presentation-only wall timings live OUTSIDE the canonical hash
  (JCDiagnosticsPresentation.phase_wall_ms[12], separate report with
  presentation_only=1, no state_hash line).
- Real feeds: 12 phase ticks per step, mission ticks, physics steps/
  bodies, spawn meshes/instances, audio voices + reclamations as
  underruns, checkpoint bytes; narrow note_instrumentation for archive/
  movie/batching seams; JCGameContent lookup counters; prop batching
  stats (meshes/draws/triangles/dropped/hash).
- The session canonical hash NO LONGER includes the diagnostics hash
  (required by the A/B rule; no baseline test pins a literal session
  hash). A/B: 120 steps with/without instrumentation -> full snapshot
  equality every tick; GDScript 10 steps on two bridges -> state_hash
  equal.
- Deviations: Jolt exposes no island count (physics_islands caller-fed,
  never fabricated); movie drops have no real producer yet (counter +
  note API exist); content_open counters are archive-lookup counters (no
  runtime package byte cache exists).
- Tests: +8 C++ (1300 -> 1308), +5 GDScript (290 -> 295).
- Verification: ctest 1308/1308; hygiene 0/0 (408 files); clang-format
  clean; Godot headless import + run_tests 295/295 + smoke + shaders
  17/17; exported symbols unchanged.
- NEXT: W13.3 cross-platform Jolt symbols, W13.4 packaging/docs, W13.5
  two full A1M1 runs byte-identical + release gate.

### P7 Step 50 — W13.3 cross-platform exported symbols
- cmake/just_godot_exports.linux.map (version script: global
  just_godot_library_init; local *) and cmake/just_godot_exports.windows.def
  (EXPORTS just_godot_library_init), mirroring the macOS list (Mach-O keeps
  the underscore). CMake wires the version script on Linux and the .def on
  Windows (MSVC/clang-cl linker input or -Wl, for MinGW); the macOS branch
  is unchanged.
- tools/check_exported_symbols.py + CTest `exported_symbols` validates all
  three lists against entry_symbol in godot/just_godot.gdextension (extra
  globals like JPH_PhysicsSystem rejected; local clause must be *). It
  compares to the entry symbol rather than literal text because Mach-O
  adds the underscore; the generated macOS list is also checked exactly.
- CI (.github/workflows/ci.yml, +94): hygiene list check, Linux binary
  export check and a macOS/Windows extension-platforms smoke matrix.
  Not executed here (no runner); YAML parsed, jobs unverified in CI.
- Tests: +1 ctest (1308 -> 1309). Extra validation: the Linux map with
  ld.lld and the Windows .def with lld-link both export only the entry
  symbol; release dylib still nm -gU = _just_godot_library_init.
- Verification: ctest 1309/1309; hygiene 0/0 (411 files); Godot headless
  run_tests 295/295 + smoke + shaders 17/17.
- NEXT: W13.4 packaging/user docs, W13.5 two full A1M1 runs byte-identical
  + release gate.

### P7 Step 51 — W13.4 packaging/user docs
- docs/user-guide.md (215, new): running with the original install
  (JC_GAME_ROOT), converted content + cache keys, reading diagnostics,
  user:// saves, playability status (A1M1 + W12 sweep 123 playable / 78
  blocked of 201), labelled gaps (frontend parity user-run, FMV webm
  codec gap, water coverage at frame 4230, ...), troubleshooting.
- Diagnostics output: game_root --diagnostics[=PATH],
  --diagnostics-interval=N, --diagnostics=- (stdout); periodic +
  _exit_tree dump of the canonical text; refuses installation paths.
  Default res://../build/diagnostics.txt.
- Path hygiene: check_hygiene.py now flags absolute source-tree paths
  (/Users/<name>/, /home/<name>/, C:\Users\<name>\) in every file except
  WORKLOG.md (historical install path), itself and its test. Audit:
  no hardcoded paths in shipped code/tools/tests/docs.
- Cache invalidation: package cache key already existed (importer_schema
  _v1 + Godot version); FMV dir is source-hash-keyed and the FFmpeg
  toolchain version now joins the freshness check (convert_fmv refuses
  output inside JC_GAME_ROOT). No on-disk texture cache exists. build/
  and build/import/ confirmed ignored after a corpus run.
- Tests: +4 GDScript (295 -> 299), +14 Python (test_convert_fmv 8,
  test_hygiene 6). ctest count unchanged (Python tests ride the existing
  discovery).
- Verification: ctest 1309/1309; hygiene 0/0 (415 files); Godot headless
  import + run_tests 299/299 + smoke + shaders 17/17.
- NEXT: W13.5 final gate — two full A1M1 runs byte-identical in canonical
  state and stage captures; no known-red gate; save migrations; install
  robustness.

### P7 Step 52 — W13.5 release gate (FINAL PLAN STEP)
- Stage captures: the W12.2 acceptance harness now records six canonical
  route boundaries (start, walk, positions, settle, outro, final), each with
  the mission tick, running token-stream hash, running command-stream hash,
  MissionRuntime state hash and command count, plus a stage-sequence hash.
  The list is part of MissionAcceptanceRun equality, so every existing
  two-run determinism check covers it too.
- Two full A1M1 runs byte-identical (new corpus test): both runs complete
  5/5 with 290 commands and 68 unhandled tokens. Stage list (identical in
  both runs):
  start tick=0 token=cbf29ce484222325 command=d5d7a6c7778930b5 state=10d5277305720ba6 commands=1;
  walk tick=0 token=90e8dd6399dde8f3 command=bc7b115c13de62be state=3a035db18561c457 commands=286;
  positions tick=3750 token=90e8dd6399dde8f3 command=a4f4f011e53ddd64 state=59abc51e161fcf25 commands=290;
  settle/outro/final hold the same hashes at tick=3750.
  Final: token=90e8dd6399dde8f3 command=a4f4f011e53ddd64 state=59abc51e161fcf25
  stage sequence=0d87f914c6fef6e6.
- Known-red gate: docs/known-gaps.txt (28 entries, `gate|owner|reason`) is
  the checked allowlist. The release test requires EXACT set equality with
  the current red list: a new undocumented red fails and a stale entry
  fails; malformed/unsorted/duplicate rows fail; corpus-observed reds are
  subset-checked. Reasons name the concrete evidence, never a vague
  umbrella.
- Save migrations: per-kind version policy over all 13 record kinds (latest
  schema round-trips; schema 0 and latest+1 reject unknown_schema_version;
  payload-size table matches the serialized bytes). Migration path: an old
  checkpoint v1 record still reads and re-serializes at v2. A mission-flow
  v1 inner blob is rejected cleanly (no migration exists). A slot with a
  future inner schema reports `slot_payload_invalid: unknown_schema_version`;
  a read-only slot directory is `slot_write_failed`.
- Install robustness: diagnostics refuses the read-only installation (direct
  and nested path; directory snapshot unchanged), an unwritable output path
  is a labelled `cannot open ...` error, convert_fmv refuses installation
  outputs end to end through main(), slots stay outside the install.
- Tests: +4 C++ (1309 -> 1313: 3 release gate + 1 save version policy),
  +1 GDScript (299 -> 300), +1 Python (8 -> 9).
- Verification: ctest 1313/1313; FULL CORPUS ctest with JC_GAME_ROOT
  1313/1313 (1453.57 s, all 61 corpus cases); hygiene 0/0; clang-format 18
  clean; Godot headless import + run_tests 300/300 + smoke + shaders 17/17;
  exported symbols unchanged (_just_godot_library_init only).
- NEXT: none - the playability plan is complete. Remaining open items are
  all labelled in docs/known-gaps.txt with owners (frontend captures are
  user-run; 78 missions blocked on VM vocabulary; 158 fallback world
  mappings; FMV webm codec; water coverage; minimap tile bake; settings
  values; cross-platform CI unverified on this host).

### Gap plan + Wave A1 — closure protocol and closed registry (docs/known-gaps-plan.md, step A1)
- **Plan** (`docs/known-gaps-plan.md`, commit `14c579b`): classified all 28
  entries of `docs/known-gaps.txt` (16 code-closable headless, 6
  harness-built with a user-run or remote final pass, 6 decision
  re-scopes), gave each a closure card with files, tests and numeric
  acceptance, and fixed the wave order A (plumbing/decisions) -> B
  (determinism/fidelity) -> C (presentation parity) -> D (content
  coverage) -> E (media/platform/settings). The protocol is recorded in
  `docs/playability-plan.md` §7.9.
- **A1 — gate plumbing:** added `docs/known-gaps-closed.txt`
  (`gate|closed-in|evidence`) and extended
  `tests/cpp/test_release_gate.cpp`: strict parse of the closed list,
  full 28-id gap registry, disjointness of open/closed, union equals the
  registry, closed gate still red fails, silent deletion fails, and each
  closed entry must name an existing repository path or a test tag that
  appears under `tests/`. Opening the closed list changes no gap state:
  open list stays 28 entries.
- Tests: +2 C++ (1313 -> 1315: closed-registry invariants and the
  evidence/green-gate negative cases), 0 GDScript, 0 Python.
- Verification: ctest 1315/1315; hygiene 0/0; clang-format clean on
  `tests/cpp/test_release_gate.cpp`; no simulation change, no hash pins
  moved.
- NEXT: Wave A2–A6 (decision closures A2–A5, native island counter A6).

### Wave A2 — close minimap.vehicle_icons by decision (W14.2)
- Removed `minimap.vehicle_icons` from `docs/known-gaps.txt` and recorded it
  in `docs/known-gaps-closed.txt`. Evidence: 25 `CGuiMapIconType` records
  (indices 160..179) carry no vehicle type, the oracle plots no vehicle
  markers, and `src/runtime/minimap_plan.cpp` already labels the vehicle
  rule `native` with `original_plots = false`; the only marker path is the
  opt-in `native_vehicle_markers` flag. Decision text added to
  `docs/playability-plan.md` §7.7.
- Open list: 28 -> 27; closed registry: 0 -> 1. Registry union still 28.
- Verification: ctest 1315/1315; hygiene 0/0; no code or hash change.
- NEXT: Wave A3 (`save.native_layout_undecoded` evidence sweep).

### Wave A3 — close save.native_layout_undecoded by decision (W14.3)
- Evidence sweep: the guest save loader is `FUN_00492320` (16 KiB profile at
  offset 0, slot n at `n*0x14000 + 0x4000`, length `0x14000`); the only
  `JCSaves.sav` in the install is guest-written by our own runs (98,304 B =
  0x4000 + 0x14000), no shipped save sample exists, and the jcause remaster
  decision N6.0 (`remaster/save/save_file.hpp`, `docs/jc2026-remaster.md`)
  explicitly does not read or claim the original `save*.dat` format.
- Recorded as item 9 of `docs/playability-plan.md` §7: the original layout
  is a non-goal; the native versioned format is the fidelity target (per-kind
  schema versions, JCMF blob version policy, clean unknown-schema reject).
- Removed from `docs/known-gaps.txt`, added to `docs/known-gaps-closed.txt`
  (evidence: `src/runtime/save_system.hpp`, `tests/cpp/test_save_system.cpp`).
- Open list: 27 -> 26; closed registry: 1 -> 2.
- Verification: ctest 1315/1315; hygiene 0/0; no code or hash change.
- NEXT: Wave A4 (`frontend.missions_page` evidence sweep).

### Wave A4 — close frontend.missions_page by decision (W14.4)
- Evidence sweep: `frontend_pc.bl` decodes 177 objects / 14 page objects
  (11 `CGuiAnimatedWindow` + 3 `CGuiWindowObject`); none is a mission-select
  page. The jcause remaster's own `SELECT MISSION` page (N2.5) is a native
  addition as well. Our page already labels every row
  `JcFrontendProvenance::native` and its anchor evidence "no authored page"
  (`src/runtime/frontend_plan.cpp:951`, `:1023`, `:1089`).
- Recorded as a decision in `docs/playability-plan.md` §7 item 6; moved the
  entry to `docs/known-gaps-closed.txt` (evidence:
  `src/runtime/frontend_plan.cpp`, `tests/cpp/test_frontend_plan.cpp`).
- Open list: 26 -> 25; closed registry: 2 -> 3.
- Verification: `[known-gaps]` 130 assertions pass; hygiene 0/0; no code or
  hash change.
- NEXT: Wave A5 (`native_policy.values` split: decode-able items vs native
  policy register).

### Wave A5 — close native_policy.values with a register (W14.5)
- Decode check on each named value: `.lod` trailing float semantics are
  unknown and runtime LOD thresholds are computed (`decoding-reference.md`
  §2.3); the Jolt clutch stand-in `max(derived,100)` failed five derived
  forms (§7.12); engine inertia 0.5/damping 0.2 are Jolt defaults (§7.12);
  motion-type byte mapping covers only 4=dynamic and 7=static
  (`src/physics/pfx_shape_mapping.hpp:240`); ragdolls have no shipped
  constraint set (§7.10); vehicle keys default when absent
  (`src/extension/physics_bridge.hpp`); no sky/weather table exists (§5.10);
  FMV bitrate/codec/warm-up are tooling/capture policy
  (`tools/convert_fmv.py`, `tools/capture_frame4230.gd`). No sub-item is
  decodable today.
- New `docs/native-policy-register.md`: one row per value with site,
  current value, why native, and what would promote it to decoded.
  `docs/playability-plan.md` §7 item 10 records the decision;
  `docs/user-guide.md` points at the register.
- Moved `native_policy.values` to `docs/known-gaps-closed.txt`.
  Open list: 25 -> 24; closed registry: 3 -> 4.
- Verification: `[known-gaps]` 128 assertions pass; hygiene 0/0; no code or
  hash change.
- NEXT: Wave A6 (`physics.islands_caller_fed` -> real deterministic island
  producer).

### Wave A6 — real deterministic physics-island producer (W14.6)
- `JCPhysicsWorld` now counts islands itself: `JCPhysicsWorldStats::islands`
  is filled each `step()` by the pure `jc_count_physics_islands` union-find
  over dynamic bodies only (static bodies are never islands and never merge
  components), with edges from a deterministic sweep over the dynamic
  bodies' world-space AABBs after the step plus the joint edges of every
  ragdoll (one island per ragdoll). Vehicle wheels are virtual (ray-cast, not
  bodies), so a vehicle constraint adds no edge. Contact callbacks were
  rejected as the source: Jolt stops processing contacts for sleeping pairs
  and its island builder is internal.
- `JCGameSession` feeds `JCDiagnosticCounter::physics_islands` from
  `physics_->stats().islands` on every stepped physics tick (gated on
  `instrumentation_enabled_` like every other feed); the caller-fed comment
  is gone.
- Tests: +2 C++ (1315 -> 1317): the pure helper (empty, edges, static
  exclusions, self/out-of-range edges ignored, table-size mismatch) and the
  world (empty/static-only = 0, two separated boxes on ground = 2, stacked
  boxes = 1 and identical on a second run). `test_game_session` now expects
  the counter to move from the workload (3 after 3 steps) and adds +2 on the
  synthetic note.
- Verification: ctest 1317/1317; `[known-gaps]` 126 assertions pass;
  A1M1 two-run gate with JC_GAME_ROOT passes unchanged
  (`token=90e8dd6399dde8f3 state=59abc51e161fcf25 stages=0d87f914c6fef6e6`,
  5/5 objectives, 68 unhandled); hygiene 0/0; clang-format clean.
- Closed `physics.islands_caller_fed`: open list 24 -> 23, closed registry
  5 -> 6. `docs/user-guide.md` gap bullet updated.
- NEXT: Wave C (presentation parity), starting with C1 `water.coverage_4230`.

### Wave B1 — ASCII case-insensitive mission token matching (W14.7)
- The mission VM now matches decoded tokens the way the reference
  `MissionRuntime::contains_token` does (`jcause/remaster/gameplay/
  mission.cpp:3515`, `std::tolower` per byte). `src/mission/mission_tokens.hpp`
  adds `jc_token_equals_ascii_ci` (allocation-free ASCII fold; non-ASCII bytes
  compare verbatim) and `jc_token_fold_ascii_ci`.
- `MissionRuntime` keys every decoded bucket in `handled_` by the folded
  token, so case variants reach the same handlers. `list_contains`, the global
  engine-event table lookup (`jc_global_mission_event_system`), and the music
  stop asset compare are ASCII case-insensitive. Objective add/complete/force/
  next, trigger enable/event, relay in/out plus extra lists, timer listen/
  start-by-name, dialog start/finish/stop/abort/action, movie play/stop/skip
  and `{GUID}::event` are covered.
- Deliberate exact-case exception: the native global state table
  (`kGlobalTokenRules`) is not folded. `memorysave`, `delayedmemorysave` and
  `MemorySave` stay distinct documented rows; `MEMORYSAVE`/`Memorysave`/
  `SHOW_HUD` stay unhandled instead of aliasing a different spelling. SARC and
  record lookups stay exact (flat case-sensitive inventory); recorded as
  decision item 11 in `docs/playability-plan.md` §7.
- Tests: +5 C++ cases (1317 -> 1322). Unit cases for the fold helpers; one
  runtime case covering every decoded list kind plus global events and
  `{GUID}::event`; the native global-table exception; a two-run determinism
  case; and movie play/skip/stop variants in `test_mission_vm_handlers.cpp`.
- Corpus pins moved deliberately: unhandled 832 -> 828. The only newly
  matched tokens are `a2m07_objective02_activate` x2 and
  `a2m08_objectivetrain_activate` x2 (A2M07/A2M08 sweep rows). Commands 5278,
  walk tokens 13444, objectives 349/338 and playable 123/201 are unchanged.
  Sweep report hash `0x945c1c18ce9244ba` -> `0x54966079cedcd17e`; census
  aggregate `0x648a63271610a8c9` -> `0x6f97e6120c3bca55` (printed, not pinned).
  A1M1 is unchanged: complete 5/5, 68 unhandled, 290 commands,
  token=`90e8dd6399dde8f3` command=`a4f4f011e53ddd64` state=`59abc51e161fcf25`
  stages=`0d87f914c6fef6e6`; the A1M1 authored-surface ceiling stays 49.
- Verification: ctest 1322/1322 non-corpus; mission corpus 12/12 (1843
  assertions); `[known-gaps]` 124 assertions; hygiene 0/0; clang-format clean.
  Full `JC_GAME_ROOT` ctest: 1322/1322 passed in 1447.22 s.
- Closed `content.case_sensitive_matching`: open list 23 -> 22, closed
  registry 5 -> 6. Evidence: `src/mission/mission_tokens.hpp`,
  `src/mission/mission_runtime.cpp`, `tests/cpp/test_mission_runtime.cpp`,
  `tests/cpp/test_mission_vm_handlers.cpp`.
- NEXT: Wave B2 (`mission.relay_extra_lists` -> relay state machine + save
  migration).

### Wave B2 — relay enable state machine + checkpoint migration (W14.8)
- `MissionRelayState` now carries `enabled` (native default true: the relay
  start flag 0xee2cc81d is not decoded) and `out_fired` (the one-shot in -> out
  bookkeeping, renamed from `fired`). `extra_enable` sets enabled,
  `extra_disable` clears it; a disabled relay never fires its out list, and a
  fired relay never re-fires even after a later enable (one-shot rule, 8.3).
- Per-event order follows the reference `CRelay` (`start_relay_token` in
  `jcause/remaster/gameplay/mission.cpp`): enable, then in/out, then disable.
  This keeps A3M19's `Explode(relay)` alive on the event that is both its in
  and disable token.
- Serialization: JCMF blob `kBlobVersion` 2 -> 3 (`src/mission/mission_flow.cpp`)
  writes relay `enabled` + `out_fired`. The reader accepts v2 and v3: a v2 blob
  restores `enabled = true` (pre-W14.8 behaviour). Inner v1 still rejects (no
  distance-trigger migration). The `mission_flow` save record schema moves
  1 -> 2 in `jc_record_kind_latest_schema_version`; schema 1 stays readable at
  the same fixed payload size, so old saves still load.
- Relay state joins `MissionRuntime::state_hash()` section 4 (enabled then
  out_fired, declaration order): it is simulation state.
- Tests: +6 C++ cases (1322 -> 1328 ctest). Relay gating (disabled inert,
  enable fires, re-enable after fire inert), self-disable in+disable order,
  enable-before-in order, v2 golden-blob restore with enabled=true, v3
  round-trip of enabled/out_fired plus byte-identical re-capture, save record
  schema pins (latest 2, schema 1 reads, schema 3 rejects).
- Corpus pins moved deliberately: unhandled 828 -> 811 (ceiling; the card's
  -160 was the W12.3 inert-era drop, already banked - this step's marginal
  gating drop is 17), commands 5278 -> 5274, sweep report hash
  `0x54966079cedcd17e` -> `0x8ad02188cee817f1`, census aggregate
  `0x6f97e6120c3bca55` -> `0x8563728dc1a200c4` (printed, not pinned). Walk
  tokens 13444, objectives 349/338, playable 123/201 and the status split are
  unchanged.
- A1M1 hashes moved (all six stages; token hash is unchanged):
  start state `10d5277305720ba6` -> `8f46b84452bb3c93`;
  walk command `bc7b115c13de62be` -> `00611f3de9d809d4`, state
  `3a035db18561c457` -> `7991a46663d15bf3`;
  positions/settle/outro/final command `a4f4f011e53ddd64` ->
  `b6d1936c9a790742`, state `59abc51e161fcf25` -> `31d0a053278fb994`;
  stage sequence `0d87f914c6fef6e6` -> `e7bf5cfdaa7773b6`. A1M1 acceptance:
  complete 5/5, 290 commands, unhandled 68 -> 63.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1328/1328; mission corpus 12/12 (1843 assertions); hygiene 0/0;
  clang-format 18 clean; `git diff --check` clean.
- Closed `mission.relay_extra_lists`: open list 22 -> 21, closed registry
  6 -> 7. Evidence: `src/mission/mission_runtime.cpp`,
  `src/mission/mission_flow.cpp`, `tests/cpp/test_mission_runtime.cpp`,
  `tests/cpp/test_mission_flow.cpp`.
- NEXT: continue Wave B (B3 `movie.queue_drops_no_producer`).

### Wave B3 — movie queue-drop producer (W14.9)
- `godot/scripts/movie_layer.gd` now counts `movie_drops`: a queued movie
  that ends before decoding its first frame, i.e. replaced by a new subject,
  skipped by input, or requested while missing. `state_report()` carries the
  count. It is presentation-only instrumentation: the layer still calls only
  the four pure FMV helpers and never a mutating bridge method.
- `godot/scripts/game_root.gd` forwards the count delta to the bridge's narrow
  `diagnostics_note("movie_queue_drops", delta)` accessor, which reaches
  `JCGameSession::note_instrumentation`. Delta-based, once per drop and
  outside the simulation canonical hash. The current-red set in
  `tests/cpp/test_release_gate.cpp` drops the gate.
- Tests: +2 GDScript cases (300 -> 302) in `godot/tests/test_movie_layer.gd`:
  three queued movies with one replaced before its first frame -> one drop
  (a replacement after a decoded frame is not a drop), and a skip before the
  first frame counts while a skip after it does not. The existing
  `godot/tests/test_game_root.gd` FMV case now also proves the root forwards
  exactly one `movie_queue_drops` delta and never repeats it.
- The diagnostics block hash still moves when the counter is fed (it hashes
  every work counter by contract); the canonical simulation hash does not.
  That A/B rule is already pinned by `tests/cpp/test_game_session.cpp` and
  `godot/tests/test_diagnostics.gd` (movie_queue_drops included), so no new
  C++ case was needed.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1328/1328 (no JC_GAME_ROOT, corpus tests skip); Godot headless
  `run_tests.gd` 302/302; hygiene 0/0 (420 files); clang-format clean on
  `tests/cpp/test_release_gate.cpp`; `git diff --check` clean.
- Closed `movie.queue_drops_no_producer`: open list 21 -> 20, closed registry
  7 -> 8. Evidence: `godot/scripts/movie_layer.gd`,
  `godot/scripts/game_root.gd`, `godot/tests/test_movie_layer.gd`,
  `godot/tests/test_game_root.gd`.
- NEXT: Wave B4 (`ai.npc_heading_residual`).

### Wave B4 — NPC heading residual measured against recovered oracle rows (W14.10)
- The documented ~9 degree residual is a measurement-convention artifact, not
  a missing orientation term. The recovered npc-3000 basis row evaluates to
  220.705 degrees with the decoded `atan2(x, z)`; the road fit is 220 degrees
  (0.705 residual). `atan2(z, x)` gives 229.295 degrees: exactly the recorded
  8.589 degree delta.
- The guest minimap reads heading from the camera-chain object's `+0x20`
  vector through `atan2l` (JustCause.exe `0x7521ac`; arguments pushed z then
  x), so the guest uses the same argument order as the decoded Matrix4x3
  forward row (`docs/decoding-reference.md` §2.8).
- A1M1 check: 31 recovered agent forward rows match our spawn yaw within
  rounding (max 0.0284 degrees, mean 0.0141; histogram <0.01: 13,
  0.01-0.02: 13, 0.02-0.03: 5, >0.03: 0). No per-prototype offset exists.
- Code: `jc_actor_transform_yaw` in `src/runtime/entity_registry.cpp` replaces
  the local `basis_yaw` in `src/runtime/game_session.cpp`; the forward-row
  convention and the zero-row guard live in one place.
- Tests: `tests/cpp/test_entity_registry.cpp` pins the npc-3000 row, the
  8.589 degree swapped-order delta and the zero row;
  `tests/cpp/test_mission_world_assembly.cpp` pins per-agent A1M1 headings
  against the 31 reference rows and requires the max residual below 1 degree.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1329/1329; `JC_GAME_ROOT=... ctest -R "agent|minimap|actor transform yaw|A1M1 mission world"` 35/35;
  hygiene 0/0; clang-format clean; `git diff --check` clean.
- Closed `ai.npc_heading_residual`: open list 20 -> 19, closed registry
  8 -> 9. Evidence: `src/runtime/entity_registry.cpp`,
  `tests/cpp/test_entity_registry.cpp`,
  `tests/cpp/test_mission_world_assembly.cpp`.
- NEXT: Wave B5 (`ai.spg_kdtree`).

### Wave B5 — native spatial index for the decoded AI graph (W14.11)
- `JcAiSpatialIndex` in `src/assets/ai_graph_reader.hpp` is a labelled native
  uniform grid over the decoded node XZ positions: cell size from the graph
  extent (`ceil(sqrt(nodes))` cells on the long axis, capped at 64), CSR
  buckets filled by counting sort in node order. `JcAiGraph::spatial_index` is
  derived data and stays out of the canonical hash.
- `nearest` and `nearest_cover` use a deterministic ring search over the grid;
  the (squared distance, node index) order is exactly the linear scan's,
  including the lowest-index tie break. Pruning only when the ring lower bound
  exceeds the current best (with a float margin for equal distances). An empty
  index (hand-built graphs) falls back to the old linear scan. `translate`
  refills the buckets in place, so the index follows a graph shift.
- `next_edge` is unchanged: it is O(1) index arithmetic over the decoded edge
  lists with no spatial candidate search, so there is nothing for the grid to
  accelerate without changing the pinned salt semantics.
- The shipped `KDTREE TYPE/SPLIT` bytes are untouched: still retained byte for
  byte, still length-prefixed FNV-1a hashed, never read by the index.
- Corpus: shipped `.spg` payloads are bundles of AI-GRAPH blobs
  (`sp_gen_camp2.spg` carries 7), so the corpus gate splits at validated magic
  boundaries. 650 `.spg` entries -> 3,072 graph blobs (3 shipped empty
  placeholders), 519,572 nodes. Grid equals the linear scan for 279,327
  nearest queries and 1,117,308 nearest-cover comparisons (same node ids,
  same squared-distance bits); a second parse reproduces every bucket.
- Timing (debug build, this host, measurement only): nearest 398.5 ms linear
  -> 189.2 ms grid (2.1x); nearest-cover 1,479.2 ms -> 654.7 ms (2.3x).
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1332/1332; `JC_GAME_ROOT` `[spg][corpus]` and `jc_agent_ai_tests [corpus]`
  pass; `python3 tools/check_hygiene.py` 0 errors / 0 warnings; clang-format
  18.1.8 clean; `git diff --check` clean.
- Closed `ai.spg_kdtree`: open list 19 -> 18, closed registry 9 -> 10. The
  release-gate red set drops it and the open/closed fixture now uses
  `water.coverage_4230`.
- NEXT: Wave C (`water.coverage_4230`).

### Wave C1 — camera-relative water clipmap (W14.12)
- The decoded §5.5 clipmap is now real geometry, not a report pin:
  `src/extension/water_clipmap.{hpp,cpp}` selects the tile set for one eye
  (8x8 window per level 5..12 = 32..4096 m, window `floor(eye/size)-4..+3`,
  a coarser cell drops only when fully inside a finer footprint, centre or
  inset-corner sea mask, N=17 within 112 m else N=5 by 3D eye distance with
  `dy = sea level - eye.y`), orders tiles deterministically (level, then
  origin Z, then origin X) and hashes the plan and the mesh with FNV-1a.
  The serpentine strip layout (quad bands, rows r and r+1 in the same
  direction, direction alternating per band, two degenerate indices between
  bands) reproduces the decoded `primitive_count = 2N^2-6` exactly:
  2N^2-4 indices, 2(N-1)^2 real triangles, 4(N-2) degenerate row joins.
  For N=17: 574 indices / 572 primitives / 512 real; N=5: 46 / 44 / 32.
- `JCGameBridge.water_clipmap_plan(eye, level, scene_origin_y)` samples the
  attached terrain heightfield (`load_terrain_global` first) for the mask and
  returns the tiles, counts, hashes, `PackedVector3Array` vertices and the
  `PackedInt32Array` strip. `game_root.gd` builds the `ArrayMesh`
  (PRIMITIVE_TRIANGLE_STRIP) with the existing `jc_water` material, recentres
  on 32 m eye crossings, and keeps the single `PlaneMesh` only as the
  labelled `single_plane_fallback` (node meta + `water_geometry`).
- Mission scene-local level: the mission world assembly now reports
  `scene_origin` (centre of the placed instances' union AABB, the reference
  recentre rule; native derivation over decoded placements) and game_root
  feeds its Y to the water mask. A1M1 measures origin
  `(14653.24, 74.4405, -13815.67)` -> scene level -4.4405, against the
  reference's captured origin `(14652.669, 74.217, -13815.869)` -> -4.217:
  a 0.2236 m residual from the differing placed-instance set, reported, not
  tuned. Origin 0 (the global sea level fallback) applies before a mission.
- The captured reference mask compares the scene-local ground height with
  the WORLD level (ground - origin.y < 70 - 0.2), which is what reproduces
  the captured counts; the `scene_origin_y` argument makes that frame
  explicit instead of hiding it.
- Hard headless accept (corpus, `[water][clipmap][corpus]`):
  frame-4230 camera `(14803.628,123.680,-13790.794)` -> **406 tiles /
  26,432 real triangles** (28 high + 378 low, plan hash
  `0xfc976fc3abb608e9`); A1M1 default start
  `(14652.669,81.396,-13815.869)` -> **375 / 31,200** (40 high + 335 low,
  hash `0xc9de23762df0110c`). Two builds agree on both hashes.
- ROI: the no-mission 640x480 window capture reports the water band mean
  luma 66.68 against the oracle's 53.78 (previously out of range); the
  mission capture is a white loading overlay because capture mode freezes
  the overlay fade, so no mission-scene ROI is measurable headlessly. The
  full frame gate still fails on `frontend.frame4230_psnr` (C4, a separate
  open gate); this entry covers coverage only.
- Deliberate hash update: `jc_water_render_plan_hash()` moves because the
  geometry note and the coverage rule text changed (no numeric pin exists;
  the determinism test re-hashes twice).
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1340/1340 (no JC_GAME_ROOT); `JC_GAME_ROOT=... ctest -R "water|clipmap"`
  64/64; Godot headless `run_tests.gd` 302/302; hygiene 423 files 0/0;
  clang-format clean on every changed C++ file; `git diff --check` clean.
- Closed `water.coverage_4230`: open list 18 -> 17, closed registry
  10 -> 11. Evidence: `src/extension/water_clipmap.cpp`,
  `src/extension/game_bridge.cpp`, `godot/scripts/game_root.gd`,
  `tests/cpp/test_water_clipmap.cpp`.
- NEXT: Wave C2 (`shadows.projected_mask`).

### Wave C2 headless part — real shadow casters + A/B contract (W14.13, gate stays open)
- `godot/scripts/shadow_caster_set.gd` collects real casters from world-assembler
  instances with meshes plus agent/vehicle actors, culls them against the light
  frustum with 1 m slack, sorts deterministically and reports an FNV plan hash.
  `game_root.gd` rebuilds the set when the decoded 64 m follow cell changes and
  enables the mask in the frame-4230 capture; placeholder proxies remain only as
  the labelled no-mission fallback.
- Contract pins: 1024^2 decoded X8R8G8B8 (native Godot RGBA8), white clear,
  MSAA off, opaque, non-HDR; receiver UV rows unchanged across the A/B toggle
  and the follow cell; one cell in X moves the centre exactly 64 m.
- A/B: two roots stepped 10 identical ticks with the mask off/on produce the
  same `game_bridge.state_hash()`; toggling mid-run also leaves it unchanged.
- `tools/frame4230_gate.py` labels the shadow ROI diagnostic-only until a screen
  projection is decoded.
- Verification: `ctest --preset debug` 1340/1340; `JC_GAME_ROOT` shadow subset
  12/12; Godot headless 305/305; hygiene 0/0; clang-format clean; gate
  self-test PASS.
- Gate NOT closed: the rendered mask and frame metrics still need a desktop GPU
  capture (`--frame4230` with the mission, then `frame4230_gate.py --rendered`).
  `docs/known-gaps.txt` keeps `shadows.projected_mask`.

### Wave C5 headless part — minimap world-data bake (W14.15, gate stays open)
- New `src/runtime/minimap_bake.{hpp,cpp}` bakes the assembled world data into
  the decoded 512-texel / 64 m grid (origin -16384, span 32768): terrain height
  plus slope shading from GlobalHeights, water coverage, `.rds` roads and
  building footprints from `.blo` instances. Layers carry per-row provenance
  (decoded inputs, native shading rules).
- `minimap_plan` now reports the first raster layer as `world_data_bake`; the
  height-ramp stops remain only as its terrain shading table. The camera-
  relative tile window uses the decoded 8x8 tiles of 4096 m, clamped.
- Determinism: FNV-1a over RGBA bytes and layer rows; two runs are byte-
  identical. Corpus bake hash 4204419379686482571 (roads 4 texels, water
  153345 texels). All 25 icon types still placed at the decoded rect.
- Verification: `ctest --preset debug` 1348/1348; minimap bake + plan corpus
  tests pass; Godot headless 305/305; hygiene 0/0 (427 files); clang-format
  clean; `git diff --check` clean.
- Gate NOT closed: a desktop capture of the minimap rect must be compared with
  the oracle crop (recorded tolerance: per-channel MAE <= 24/255, p95 <= 48/255).
  `docs/known-gaps.txt` keeps `minimap.tile_bake`.
- Follow-up: `--frame4230-minimap[-bake]` composes one minimap frame around the
  decoded frame-4230 eye (HUD raster, or the world-data bake as raster) for the
  oracle-crop compare, pinned in `godot/tests/test_frame4230_capture.gd`.
  Measured against the oracle crop (72x77): HUD MAE 92.45 / p95 188; bake
  MAE 55.22 / p95 134. Both stay above the recorded tolerance, so the gate
  stays open.
- Follow-up 2: the bake window now follows the camera's 2x2 tiles at the guest's
  8 m/texel (not the whole island at 64 m), all decoded `jun<island>.rds` roads
  load when no island is named, water uses the decoded ocean green, and the
  HUD strip is additive/screen-space with a square map composition. New
  `tools/minimap_oracle_compare.py` (crop + MAE/nearest-rank p95, self-test).
  Best bake crop MAE 27.63 / p95 102 (HUD 32.43 / 92) in
  `build/progress_shots/c5_20261222_164510/9`; tolerance MAE 24 / p95 48 is not
  reached. The oracle base is the guest's runtime render-target bake (M79,
  undecodable), so a height ramp cannot reproduce it; the gate stays open.

### Wave C6 headless part — shader pixel harness (W14.16, gate stays open)
- New `godot/scripts/shader_pixel_probe.gd` renders each of the 17 shaders on a
  fixed 256x256 quad with deterministic sampler textures and a fixed uniform
  table, hashes the RGBA with FNV-1a (64-bit, 16 hex digits), runs the coarse
  sanity checks (non-black, coverage, dominant channel) and writes PNGs plus
  `hashes.txt`. `godot/tests/shader_pixels.gd` covers arg parsing, 17/17 shader
  load and uniform coverage, a golden FNV value and the render-or-skip path.
- `game_root.gd` gains `--shader-pixels[=DIR]` beside `--frame4230`: a
  rendering host captures per frame and writes the manifest; the headless
  dummy renderer prints a labelled SKIP.
- Headless result: 17/17 shaders load, 0 rendered / 17 would render (dummy
  renderer). No hashes are fabricated.
- Verification: `ctest --preset debug` 1348/1348; Godot headless 310/310;
  hygiene 0/0 (429 files); `git diff --check` clean.
- Gate NOT closed: the 17/17 pixel render needs a desktop GPU run
  (`Godot --path godot -- --shader-pixels`); `frontend.shader_pixels` stays in
  `docs/known-gaps.txt`.

### Wave C7 narrowing — frontend oracle shots and comparison (W14.17, gate stays open)
- New `tools/capture_frontend.gd` (page arg, deterministic navigation, fixed
  warm-up, capture-or-skip on the dummy renderer) and
  `tools/frontend_oracle_compare.py` (per-page PPM/PNG compare, recorded
  thresholds MAE <= 24 / p95 <= 48, text+JSON report, synthetic self-test).
- Nine pages from the frontend page order: main, options, saveload, missions,
  general, hud, video, audio, controls.
- Oracle shots: 9/9 generated with the jcause SW viewer into the external
  `$TMPDIR/justgodot_frontend_oracle` (640x360 PPM; command recorded in the
  tool docstring). Repeated `main` is byte-identical.
- Captures: 9/9 on this host's Metal renderer (headless Godot skips with a
  labelled reason). Repeated `main` byte-identical.
- Comparison: 9 compared, 0 passed, 9 failed - MAE 63.96..78.29, p95 246..247.
  Visible findings: shipped bitmap-font glyphs and background/layout mismatch.
  The thresholds were not raised.
- Verification: compare self-test 10/10; Godot headless 310/310; ctest
  1348/1348; hygiene 0/0 (431 files); `git diff --check` clean.
- Gate NOT closed (narrowed to the failing pages with numbers):
  `frontend.menu_oracle_shots` stays in `docs/known-gaps.txt` until the pages
  pass the recorded thresholds.

### Wave C4 follow-up — frame-4230 PSNR iteration (W14.14, gate stays open)
- Captures in `build/progress_shots/c4_20261222_175411/1..42b` (final `42a`,
  repeat `42b` byte-identical). World metrics 9.95 -> **16.1017 dB PSNR /
  0.5786 SSIM / 20.5306 mean_abs** vs target 16.3561 / 0.604380 / 19.6193.
- Real fixes: the water clipmap strip emitted collinear slivers and flipped
  band winding (now interleaved rows, per-band alternation; the test checks
  nonzero area and +Y orientation); the streaming chunk material was typed
  `Ref<BaseMaterial3D>`, silently nulling the ShaderMaterial; the capture
  drives the streamer and splits terrain surfaces per chunk with chunk-
  relative UVs; water/terrain shaders convert native display-space output to
  Godot's linear albedo.
- Remaining causes: native water surf/foam and horizon haze (undecoded policy),
  missing near-shore vegetation/player/canopy, the native close-detail unsharp
  branch. Forcing the water plane 3 m lower would pass but has no decoded
  basis and was reverted. A1M1 mission capture is unusable on this host
  (mission start spins in spawn realization, pre-existing).
- Verification: `ctest --preset debug` 1359/1359; Godot headless 339/339;
  hygiene 0/0; clang-format clean; `git diff --check` clean.
- Gate NOT closed: `frontend.frame4230_psnr` stays in `docs/known-gaps.txt`.

### Wave D2 partial — mission VM class decodes (W14.19, gate stays open)
- Unhandled overall 811 -> 763; A1M1 acceptance stays 63; A1M1 token-surface
  ceiling 49 -> 44. Target (<= 300 overall, <= 20 A1M1) is not met.
- Decoded/consumed: CGroupSpawner enable/disable (air enter/exit stays a
  documented no-consumer disposition), CItemPickup model/weapon/pickup list/
  enabled/type, CGuiTimerWindow stop/start, CTrain/CTrainWagon speed/forward/
  backward/stop/stopped/reset, CSplineAnimation start/speeds/abort. Also
  CCounter complete id, CCameraSequence sequencing, CActionIcon command split
  and CSimpleRigidObject show from the reference.
- Named no-consumer classes kept counted: CInfoMessage, CBookMark,
  CCheckPoint, CUserInputObject, plus producer-only origin events. The
  reference does not consume them either; 521 of the 811 unhandled occurrences
  appear only in producer output lists.
- Pins moved deliberately: walk tokens 13444 -> 17250; commands 5274 -> 2658;
  census unhandled 811 -> 763; sweep hash 0x25d3fe5ee7e03592 ->
  0xdbcc70347e6bc372; A1M1 surface ceiling 49 -> 44. A1M1 acceptance command/
  state/stage hashes moved (302 commands, 5/5 objectives complete).
- Verification: `ctest --preset debug` 1354/1354; mission corpus 12/12 (1852
  assertions, two runs identical); release gate 110 assertions; hygiene 0/0;
  clang-format clean; `git diff --check` clean.
- Gate NOT closed: `mission_vm.unhandled_tokens` stays in
  `docs/known-gaps.txt`.

### Wave C3 — ROI rects frozen from oracle row scans (W14.14)
- `tools/frame4230_gate.py` DEFAULT_ROIS: terrain and water lost the APPROX
  label and became `derived`, each provenance naming the scan: rows 0..159
  mean Rec.709 luma 121.84 vs rows 160..479 mean 53.78, boundary y160 = decoded
  m11 interior-band start (shore ramp y140..159 = 100.40, y160..179 = 67.89,
  open water y180..479 = 52.84; steepest single-row drop 4.4, so no sharp luma
  edge exists). The shadow bbox is now `diagnostic`: mask TEXTURE space
  x15..836,y104..900, no decoded screen projection, not a gate input (owned by
  the still-open `shadows.projected_mask`). hud/beach/interior/player stay
  `decoded`, now with their oracle-scan cross-checks: hud bottom edge y112
  (132.10 above vs 59.49 below), beach y20..139 (130.68 vs 90.30 above and
  100.40 below), player top edge y170 (119.52 above vs 48.29 below).
- Rect values unchanged (the scan re-derived the same bands): terrain
  (0,0,640,160), water (0,160,640,320), hud (540,0,100,112), beach
  (0,20,640,120), interior (0,160,640,320), player (240,170,165,310), shadow
  (9,49,514,374) diagnostic-only.
- `tests/python/test_frame4230_gate.py` pins the whole table (name, kind,
  rect_norm, provenance): any rect or provenance change fails the suite
  (mutation-checked: 53.78 -> 53.79 in the terrain provenance fails the pin);
  33/33 frame-4230 tests, 48/48 Python tests.
- `tests/cpp/test_release_gate.cpp`: `frontend.roi_rects` left the red set
  (open 17 -> 16, closed 11 -> 12); the full registry stays 28.
- Verification: `python3 tools/frame4230_gate.py --roi-stats <oracle-sw-4230.ppm>`
  (bands above); `python3 -m unittest discover -s tests/python -v` 48/48;
  `python3 tools/frame4230_gate.py --self-test` PASS; `cmake --build --preset
  debug`; `ctest --preset debug` 1340/1340; `python3 tools/check_hygiene.py`
  424 files 0/0; `git diff --check` clean.

### Wave D1 — world mapping scene selection matches the reference (W14.18, gate closed)
- Root cause: a `CObjective` root without a string key still contributed its
  marker to the position list. The reference skips that root entirely
  (`if (key == nullptr || key->text.empty()) continue;` before the marker is
  read), so A1M25 had 3 query positions here vs the reference's 2. The extra
  position made `si_cou_intestinofinal.blo` cover 2/2 at 2.269 m and resolve;
  with the keyed-only rule it covers 1 and A1M25 takes the labelled
  deterministic fallback, exactly like the reference.
- A2M10: the card's "16/15" came from the stale N2.5 README text. The current
  reference `--mission-list=verbose` prints positions=45, scene_positions=44,
  distance 1.7268 m, scene `we_cou_broadcastcentre.blo`; this port already
  matched that. The reference source's `collect_positions` also includes agent
  spawns (five source classes, not the four the N2.5 prose lists); they stay
  because the reference binary's behaviour is the acceptance target and all
  201 scene selections match with them.
- Per-mission comparison (reference verbose catalog vs a per-mission probe of
  this port over the same archive): 201/201 entries, 129 with keyed
  objectives, coverage objectives=361 triggers=720 vehicles=109 agents=455
  weapons=1, and 0 field mismatches in scene, position count, covered count,
  minimum distance, terrain rect or world rect. The plan card's 356 objectives
  is stale: the current reference prints 361, and this port has 387 raw
  `CObjective` roots of which 26 are unkeyed and skipped like the reference.
- Resolved/fallback before -> after: 43/158 -> 42/159 (same split as the
  reference).
- Deliberate pin updates: `tests/cpp/test_mission_census.cpp` world_resolved
  43 -> 42, fallback_worlds 158 -> 159, sweep report hash
  `0x8ad02188cee817f1` -> `0x25d3fe5ee7e03592`; the A2M10 corpus pin now checks
  45 query / 44 covered / 1.73 m and the A1M25 pin checks the reference
  fallback, 2 positions and terrain `x454..488,z50..65`.
- Docs: `world_mapping.fallback_scene` left `docs/known-gaps.txt` and entered
  `docs/known-gaps-closed.txt`; the user guide's 158 count became 159 and the
  world-mapping bullet left the labelled-gap list.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1348/1348; the three mission world-mapping corpus tests with `JC_GAME_ROOT`
  3/3 (census sweep 1045 assertions); `python3 tools/check_hygiene.py` 431
  files 0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
### Wave D3 — per-category sweep and terminal-token walk mode (W14.20)
- Cause 1 (the 11 `vm_failed`): the exhaustive token walk fed authored
  `gameover` tokens straight from producer lists. A static walk is not the
  mission's state machine asking for a failure. The new
  `MissionAcceptanceOptions::feed_terminal_tokens` (default false) skips them
  and counts them in `MissionAcceptanceRun::terminal_tokens_skipped`; the
  post-route unhandled `gameover` scan now runs only in the legacy mode.
  22 authored gameover feeds were skipped across the corpus: complete
  123 -> 132, failed 11 -> 0, playing 67 -> 69, walk_tokens 17250 -> 17228.
  MissionFlow interprets only `gameover` as terminal, so no other fail-named
  token is hidden: they are still fed and retained with their exact text.
- Cause 2 (per-category completion): the sweep record carries the catalog
  category and a verdict. `mission`/`activity` entries are
  `playable`/`blocked` on the VM completion definition; `area`, `briefing`
  and `global` entries are `not_applicable` (the reference lists objectives=0
  for all 57 and its playable counter is objectives>0). An objective-less
  activity is blocked with `activity_mechanic`, not `vm_no_objectives`: the
  reference has no objective VM for it either, and its completion is a
  world/session mechanic (safehouse capture, race finish, item pickup,
  checkpoint, airstrike/dropoff manager) that this VM does not fake.
- Per-category table (entries/playable/blocked/not_applicable): mission
  21/21/0/0, activity 123/108/15/0, area 6/0/0/6, briefing 22/0/0/22,
  global 29/0/0/29. Total playable 123 -> 129, blocked 78 -> 15,
  not_applicable 57.
- The 129 playable entries are exactly the reference
  `--mission-list=verbose` "has objectives" set (the reference prints
  playable=129: 21 missions + 108 activities). The 15 remaining blocked
  activities are the reference's 15 objective-less activities.
- Deliberate pin updates (`tests/cpp/test_mission_census.cpp`): census
  complete 123 -> 132, playing 67 -> 69, failed 11 -> 0, walk_tokens
  17250 -> 17228; sweep playable 123 -> 129, blocked 78 -> 15, vm_complete
  123 -> 132, report hash 0xdbcc70347e6bc372 -> 0x66d9b40857884f3e; new
  per-category pins. Unchanged: unhandled 763, commands 2658, objectives
  338/349, no_objectives 66, world mapped/resolved/fallback/renderable
  201/42/159/201. A1M1 still completes 5/5 with 302 commands and 63
  unhandled; its stage hashes moved with the walk (token 5d441e7d4605c407,
  state 4e8750797c852149, stages a010b899899a6f32).
- Files: `tests/cpp/mission_acceptance_harness.hpp`,
  `tests/cpp/mission_acceptance_harness.cpp`,
  `tests/cpp/test_mission_census.cpp`.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1355/1355; corpus `[corpus]` 1660 assertions in 12 cases, two seeded runs
  byte-identical; `[known-gaps]` 110 assertions in 4 cases; hygiene 431
  files 0/0; clang-format clean; `git diff --check` clean.
- Gate NOT closed: `mission_vm.blocked_missions` stays in
  `docs/known-gaps.txt`. Remaining blockers are the 15 objective-less
  activities (airstrike/dropoff world mechanics), not the mission VM.
### Wave D3 follow-up — activity verdicts (W14.20)
- Reference evidence (read-only jcause tree): no airstrike, dropoff or
  side-mission completion mechanic is decoded anywhere.
  `MissionRuntime::refresh_current` completes only a non-empty objective set
  (`all_complete = !states_.empty()`, `remaster/gameplay/mission.cpp:5991-6010`);
  the catalog classifies activities by shipped name and derives an object kind
  with no completion rule (`mission_catalog.cpp:63-83`, `:84-96`;
  `playable_count = objectives > 0`, `mission_catalog.hpp:118`);
  `CSideMissionType` (111 roots), `CDropoffManager` (1), `CGarage` (2),
  `CNamedPointFinder` and `CItemDropHandler` (2) are all unhandled classes
  (`docs/asset-coverage.md:133,176,188,192,195`), and side-mission/race scripts
  are explicitly undecoded (`remaster/README.md:5378,5425`). A whole-tree
  search for airstrike/dropoff/sidemission completion code or tokens finds
  only those asset-coverage rows.
- The sweep record now carries activity evidence: the owning manager class
  list in fixed table order, whether its completion rule is decoded, the
  manager object count, and the complete/fail request counts from the decoded
  token lists. `MissionSweepVerdict::activity_complete` is reported only for a
  decoded mechanic with complete requests, no fail request, no retained token
  and an assembled world; none of the 123 activities qualifies.
- Per-category (entries/playable/blocked/not_applicable/activity_complete):
  mission 21/21/0/0/0, activity 123/108/15/0/0, area 6/0/0/6/0, briefing
  22/0/0/22/0, global 29/0/0/29/0. Blocked 15 -> 15.
- Blocked activity mechanics (15, all `decoded=0`): `group_spawner` 6,
  `named_point_finder,group_spawner` 6, `side_mission_type` 1,
  `dropoff_manager` 1, `garage` 1. Authored complete requests 10, fail
  requests 10: every activity with a complete request also has a fail
  request, so the static walk could not pick a completing branch even if one
  mechanic were decoded.
- The 14 retained tokens (3 activities) are unchanged and come from
  already-decoded fields: BENITOSIDEMAIRSTRIKE6 4 (`enable_teleport_button`
  x2, `teleport_here` x2 from `CTrigger` action 0xF647677E; a nested
  `CTeleport` event 0x52A130EB is never fed), SIDEMISSIONDROPOFF 8
  (`waiting_for_mission_complete`, 5 `*_dropoff` names from 0xF647677E,
  `disable_emp_obj` x2 from `CTimerObject` fire 0x2B42CEE8),
  SIDEMISSIONHIJACKDROPOFFLOGIC 2 (`disable_sm_outcar_nag` x2 from 0xF647677E).
- Deliberate pin updates: sweep report hash
  0x66d9b40857884f3e -> 0x43461e3906797f61 (activity evidence mixed into each
  record); new activity pins (activity_complete 0, empty decoded map, the five
  mechanic rows, per-record requests/missing tokens); coverage named-unhandled
  rows 6 -> 10 (CDropoffManager, CGarage, CSideMissionType, CNamedPointFinder).
  Unchanged: playable 129, blocked 15, not_applicable 57, vm_complete 132,
  world mapped/resolved/fallback/renderable 201/42/159/201, acceptance census
  (complete 132, playing 69, failed 0, walk 17228, commands 2658,
  unhandled 763).
- Files: `tests/cpp/mission_acceptance_harness.hpp`,
  `tests/cpp/mission_acceptance_harness.cpp`,
  `tests/cpp/test_mission_census.cpp`, `tests/cpp/test_mission_support.cpp`,
  `src/mission/token_coverage.cpp`, `docs/playability-plan.md`,
  `docs/known-gaps-plan.md`.
- Gate NOT closed: `mission_vm.blocked_missions` stays in
  `docs/known-gaps.txt`. All 15 remaining entries are objective-less
  activities whose managers the reference never decodes; there is no decoded
  completion mechanic to implement.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1368/1368; corpus `[corpus]` 1678 assertions in 12 cases, two seeded runs
  (`--rng-seed 20261222`) byte-identical; `[known-gaps]` 90 assertions in
  4 cases; hygiene 438 files 0/0; clang-format `--dry-run --Werror` clean;
  `git diff --check` clean.

### Wave D4 — close mission.level_hint_semantics by decision (W14.21)
- Evidence sweep over all 201 shipped missions (read-only probe linking
  `jc_parse_mission` + `MissionCatalog::shipped()`): `0x6b7d9fdd` appears on
  1,273 of 23,844 objects (5.3%) in 163 missions, with 23 distinct string
  values. 38 missions carry none; per-mission distinct counts are 1 (62), 2
  (79), 3 (11), 4 (10), 5 (1).
- Values are editor names, not map levels. Most are `<owning class>1`
  (`CParticleResource1` on 269/269 `CParticleResource`, `CGuiMapIcon1` on
  115/116 `CGuiMapIcon`, `CCreationMsg1` on 135/139 `CCreationMsg`,
  `CSideMissionType1` on 58 objects, `CFactionRelationSetter1` on 64, ...);
  the rest are mission-scoped group names (`InGame1-Roadblock_01`,
  `Ladder_arc_3m`, `A2M06_ShowConvoy`, `a3m19_missile`, `give_health_50`).
- Correlations checked: (a) scene - the same value spans unrelated scenes
  (`CCreationMsg1` in 8 mapped scenes, `InGame1-Roadblock_01` in 2), so it is
  not a scene selector; (b) agent spawn heights - in A3M17 the four
  `Ladder_arc_3m` spawns span y 76.3..113.0 and the ten unlevelled spawns
  76.9..88.4 (overlap), and A1M1's 31 `InGame1-Roadblock_01` spawns span
  70.6..121.3, so it is not a spawn tier; (c) class - 44 classes carry it and
  the same id is the particle resource class (`particle_catalog.cpp:16`),
  so it is a generic editor name string.
- Reference consumers checked: the only uses are hint storage/printing -
  `mission.level` from the first trigger level else first objective level
  (`jcause/remaster/gameplay/mission.cpp:1151`, `:1190`), `level_hint` in
  the catalog (`mission_catalog.cpp:352`, printed `:621-622`), the spawn
  report (`mission.cpp:2622`), and the documented fields
  (`mission.hpp:265`, `:659`). No selector exists in the reference.
- Decision recorded as item 13 of `docs/playability-plan.md` §7: keep
  `MissionObject::level` as a retained hint; never use it for scene
  selection or spawn tiering; no runtime consumer is decoded.
- Removed from `docs/known-gaps.txt`, added to `docs/known-gaps-closed.txt`
  (evidence: `docs/playability-plan.md`); the release-gate red set in
  `tests/cpp/test_release_gate.cpp` lost the entry. Open list: 15 -> 14;
  closed registry: 13 -> 14. Registry union still 28.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1355/1355; mission corpus with `JC_GAME_ROOT` `[corpus]` 1660 assertions in
  12 cases; `[known-gaps]` 108 assertions in 4 cases; hygiene 431 files 0/0;
  clang-format 18.1.8 `-i` then `--dry-run --Werror` clean; `git diff --check`
  clean.

### Wave D5 — interior evidence sweep (W14.22)
- New opt-in corpus case `tests/cpp/test_interior_nav.cpp` (in
  `jc_mission_assembly_tests`): every mission objective/trigger position
  (keyed `CObjective` markers, `CTrigger`/`CDistanceTrigger`/`CTeleport`
  positions) tested against every top-level `.blo`/`.cgd` instance whose
  `.lod` chain resolves to a parsed `.rbm`. Horizontal containment in the
  instance-local bounds; Y split into inside / 2 m band / below / above.
  Flat records (<1.5 m) and boxes above 1000 m are rejected. `.spg` graphs
  are censused by Y level (3 m gap, 5-node minimum).
- Corpus: 871 parsed `.blo` scenes, 75,672 top-level records -> 42,027
  footprints from 414 models, plus 36,285 `.cgd` placements; 6,104 `.rbm`
  parsed (67 failed), 2,763 `.lod` parsed (0 failed).
- Result: 1,130 objective/trigger positions, 150 inside a footprint, 9 in
  the 2 m band, 4 below, 18 above (roof/air): 181 horizontal hits in 35 of
  201 missions. Not empty, so the decision branch is unavailable.
- Multi-level `.spg` evidence: 179 graphs, 3 with more than one Y level,
  max 5 levels (`SE_BR_Gorge.spg`, y=199.1..333.5, A2M07) and max span
  134.4 m. Named interior hits include A1M2 17/30 (fortress prison,
  safehouse garage), A2M12 6/14 (train hangar), A2M16 3/17 (lab),
  A3M18 4/9 (presidential cliff), A2M07 2/39 and A3M20 1/12.
- What multi-level nav still needs: per-level `.spg` partition, cross-level
  links (stairs/ramps/ladders/elevators) or `CTeleport` portals, per-level
  floor/ceiling capsule collision, and a non-single-Y-band route planner.
  The distance trigger is already a 3D OBB and works on any level.
- Files: `tests/cpp/test_interior_nav.cpp`,
  `tests/cpp/CMakeLists.txt`, `docs/known-gaps-plan.md`.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1356/1356; mission-assembly corpus with `JC_GAME_ROOT` `[corpus]`
  578 assertions in 2 cases (interior case 419 assertions, summary hash
  `0x4cdccbab9a99cd9b`); hygiene 432 files 0/0; clang-format 18.1.8
  `-i` then `--dry-run --Werror` clean; `git diff --check` clean.
- Gate NOT closed: `navigation.interior_ceiling` stays in
  `docs/known-gaps.txt`. The accept needs one interior mission routing end
  to end; no route exists over the single-level collision/planner yet.

### Wave D6 — static-placement Y rule measured (W14.23, gate closed)
- New opt-in corpus case `tests/cpp/test_terrain_regrounding.cpp` (in
  `jc_mission_assembly_tests`): every catalog mission maps through W1.2
  (`jc_nearest_scene` over one shared `.blo` index; the full
  `jc_map_mission_world` is pinned by the neighbouring assembly case), the
  scenes are de-duplicated, and every top-level `.blo` record whose `.lod`
  chain resolves to a parsed `.rbm` is measured against the assembled
  GlobalHeights heightfield (`jc_build_terrain_plan_from_archive`, Drawn
  slot = kDrawnU16, the authored-placement fit of decision §7.2). The
  residual is authored Y minus terrain height at (x, z); a second residual
  uses the model's world-space minimum Y (bounding-box bottom).
  `jun<island>.rds` control points are measured the same way.
- Corpus: 42/201 missions resolve to 39 unique scenes (159 labelled
  fallbacks), 18 scenes are stub `.blo` entries shorter than the 9-byte
  header (reported, never fabricated), 743 placed instances in the rest,
  408 within 2 m; 99 are building-sized (world vertical extent at least
  5 m) and 63 of those are within 2 m. Five scenes are ground contact
  (median within 2 m and at least 90% of instances within 2 m); one scene
  (the gorge) has 26 stacked instances (same footprint, more than 2 m
  apart in Y). Roads: 31 networks, 28,365 sampled control points, 22,564
  within 2 m, median of the per-network medians 0.0007 m.
- Rule: keep authored. A scene would be a re-ground candidate only when
  its drift is a rigid offset (p95 minus p05 within 2 m) with no stacks;
  none is, because the residual is a mixture of ground-based placements,
  roof/street attachments and multi-level interiors. No switch is
  invented, per decision §7.2. Pinned by
  `choose_static_placement_y_rule(...) == keep_authored` plus per-scene
  pins: beach 56/56 within 2 m (median -0.212), airport 136/136,
  military base 13/18 (median 0.054), gorge median -15.58 with 26 stacked,
  broadcast centre +14.03 (roof-mounted turrets/jumbotron).
- Files: `tests/cpp/test_terrain_regrounding.cpp`, `tests/cpp/CMakeLists.txt`,
  `tests/cpp/test_release_gate.cpp` (the red set loses the gate),
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`.
- No hash-pin updates: no simulation code changed.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1357/1357; regrounding corpus `[regrounding]` 58 assertions in 1 case;
  `[release][known-gaps]` 106 assertions in 4 cases; hygiene 433 files
  0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
- Gate closed: `terrain.regrounding_unproven` moved to
  `docs/known-gaps-closed.txt`.

### Wave E1 headless part — codec-free frame backend (W14.24, gate stays open)
- `tools/convert_fmv.py --frames` decodes every source frame to the
  zero-based JPEG sequence `frames/%05d.jpg` (`-fps_mode passthrough`, no
  scaling: the frames keep the decoded 1280x720 size and the authored
  2997/100 rate) and records in `metadata.json`: `backend: "frames"`,
  `video_output_name: "frames/%05d.jpg"`, the aggregate
  `video_size`/`video_content_hash` over the frame bytes in order and one
  `frame_hashes` entry per frame. The per-frame hashes are FNV-1a-64 in the
  repository encoding. Audio is unchanged: every source track becomes its
  own `audio-<track>.wav`.
- Theora is now the PREFERRED video-container backend when
  `ffmpeg -encoders` lists a Theora encoder (`video.ogv`, Godot 4.4's only
  shipped decoder); VP8 `video.webm` stays the fallback. This host has no
  Theora encoder, so the fallback is what runs here.
- `movie_layer.gd` frame backend: backend `frames` derives the directory and
  `%05d` pattern from the manifest, maps the mission tick to a frame index
  (`floor(elapsed * fps)`, clamped, monotonic), preloads a bounded window of
  N=8 `ImageTexture`s and swaps one `TextureRect`'s texture; the window
  slides with the presented frame, so resident textures never exceed N.
  Skip input still ends the movie through `_end` -> `movie_finished` (the
  mission owner forwards it to `movie_finish`); `wall_start` is still the
  passed mission tick time.
- `src/assets/fmv_manifest.{hpp,cpp}`: optional `backend` and
  `frame_hashes` fields (strict schema, canonical hash, serializer, parser;
  frames backend requires the `%05d.jpg` pattern and one non-zero hash per
  frame). `JCGameBridge.fmv_manifest_summary` exposes both.
- Conversions (ffmpeg 9.0.2, no Theora encoder, `JC_GAME_ROOT` set):
  `M01Intro.bik` -> `build/import/video/9a3f47d9957ec5b3/`: 1280x720,
  2470 frames, 2997/100 fps, 82.41574908241574 s, 158,761,218 B of JPEGs,
  aggregate hash `0xd352687926c0368c`, 2470 frame hashes, 5 audio tracks;
  `M01Outro.bik` -> `build/import/video/e5dbfbd6b8d4ec6e/`: 1563 frames,
  52.152152152152155 s, 126,926,414 B, `0x3bf0621bd235d730`, 5 tracks.
  A second `--frames` run reports "up-to-date (nothing re-encoded)".
- Files: `tools/convert_fmv.py`, `tests/python/test_convert_fmv.py`,
  `src/assets/fmv_manifest.hpp`, `src/assets/fmv_manifest.cpp`,
  `src/extension/game_bridge.{hpp,cpp}`, `tests/cpp/test_fmv_manifest.cpp`,
  `godot/scripts/movie_layer.gd`, `godot/tests/test_movie_layer.gd`,
  `docs/user-guide.md`, `docs/development.md`,
  `docs/native-policy-register.md`.
- No simulation code changed: no hash-pin updates.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 314/314; `python3 -m unittest
  tests/python/test_convert_fmv.py` 14 tests; hygiene 433 files 0/0;
  clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
- Gate NOT closed: `fmv.webm_codec` stays in `docs/known-gaps.txt`. The
  accept needs a desktop run with no codec warning, and the front end has no
  production registration of converted movies under the mission's movie
  subject yet (that subject mapping is native config,
  `tools/convert_mission_fmv.py`). User run: convert with `--frames`,
  register the manifest, start A1M1 on a desktop.

### Wave E2 headless part — FMV playback probe (W14.25, gate closed)
- `godot/tests/test_movie_layer.gd` gains
  `test_converted_movie_playback_probe`: it discovers the untracked
  `build/import/video/<source-hash>/` conversions, picks the shortest
  frames-backend movie and skips with a labelled reason when none exists
  (CI stays green on an empty checkout). Against the real assets it asserts:
  the manifest parses with `backend: "frames"` and one hash per frame, the
  on-disk frame count matches, the tick -> frame mapping is monotonic and
  clamped to the last frame (past the end, and 0 for negative/non-finite),
  every audio track loads as an `AudioStreamWAV`, and the layer reports
  `playing` then finishes naturally on its 120 Hz clock. The existing
  mission-state invariant is re-asserted over real playback with the
  `SpyTiming` helper: only pure FMV helpers are called, never
  `process_token`/`movie_finish`.
- Probe on this host (M01Outro, 1563 frames, 5 tracks): PASS. Visual
  correctness ("it looks right") stays user-run; the probe covers the
  headless data/state contract only.
- `tests/cpp/test_release_gate.cpp`: `fmv.playback_frontend_unverified`
  leaves the current red set (the full gap registry entry stays).
- Files: `godot/tests/test_movie_layer.gd`,
  `tests/cpp/test_release_gate.cpp`, `docs/known-gaps.txt`,
  `docs/known-gaps-closed.txt`.
- No simulation code changed: no hash-pin updates.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 315/315 (was 314/314); hygiene
  433 files 0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
- Gate closed: `fmv.playback_frontend_unverified` moved to
  `docs/known-gaps-closed.txt` with the probe as evidence.

### Wave E3 headless part — audio frontend probe (W14.26, gate closed)
- `godot/tests/test_audio_bridge.gd` gains six probe tests over the real
  bridge routing on Godot's dummy audio driver (the `--headless` default), not
  a parallel mock:
  `test_audio_bus_layout_probe` (the AudioServer carries Master/SFX/Music/
  Dialogue in that order, each category bus sends to the Master root, the
  main scene's Music/Sfx/Dialogue players are reused on their buses, and the
  3D pool has 16 players), `test_audio_resolved_clip_starts_player_on_its_bus`
  (a resolved CSW2 clip starts 2D players on SFX/Music/Dialogue and a 3D pool
  player on SFX, all playing), `test_audio_playback_position_advances_while_playing`
  (a bounded real-time wait proves `playback_position` passes zero and keeps
  advancing while `playing`), `test_audio_music_replacement_retires_previous_voice`
  (the second music start allocates a new voice, leaves one active Music
  player carrying the new stream, and no player carries the retired stream),
  `test_audio_missing_clip_is_a_structured_miss` (an unknown bank slot is
  `miss`/`out_of_range`, allocates no voice/player/stream, is never cached and
  leaves no dangling poll event) and `test_audio_unstartable_voice_is_a_counted_skip`
  (a resolved world voice with no 3D pool starts no player and the poll counts
  it as `skipped: 1`).
- `src/extension/game_bridge.cpp`/`.hpp`: `audio_play` now returns the
  `audio_poll` result of its immediate flush as `poll` (empty on miss/error),
  so a caller can read the started/queued/skipped/retired counts. No playback
  behavior changed.
- Honest limit: a missing clip is rejected by the audio director before any
  player event exists, so it can never reach the poll's `skipped` counter; the
  probe pins the structured miss for it and pins `skipped` with a resolved
  voice that has no player. Audible parity ("it sounds right") stays user-run.
- `tests/cpp/test_release_gate.cpp`: `audio.frontend_unverified` leaves the
  current red set (the full gap registry entry stays).
- Files: `godot/tests/test_audio_bridge.gd`, `src/extension/game_bridge.cpp`,
  `src/extension/game_bridge.hpp`, `tests/cpp/test_release_gate.cpp`,
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`.
- No simulation code changed: no hash-pin updates.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 321/321 (was 315/315); hygiene
  433 files 0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
- Gate closed: `audio.frontend_unverified` moved to
  `docs/known-gaps-closed.txt` with the probe as evidence.

### Wave E4 headless part — front-end settings model and user:// persistence (W14.27, gate closed)
- `godot/scripts/frontend_settings.gd` (new) is the settings model:
  page -> item -> `{type, range, default, provenance}` built from the W11.2
  plan rows. `CGuiRadioBtnGrp` option lists make an enum item, `CGuiSpinner`
  step and value-column width make a range item (0..1, authored step), a row
  with neither is a labelled native item, and the native Options GAME HUD row
  is added as a toggle. Provenance is per aspect: type/range/options
  `decoded`, `default` `native`, `semantics` `native` for every value (the
  shipped layout carries no selected value and the original's effect per
  option is undecoded, so no test can promote one).
- Persistence is one `ConfigFile` at `user://settings.cfg` (never the
  install): `save()`/`load()` clamp to the model range, a missing profile
  keeps the defaults, and every opened path is recorded so the test asserts
  nothing outside `user://` is touched.
- Application targets (native mapping, documented per item): HUD master ->
  HUD visibility, ids 0/1/2 -> SFX/Music/Dialogue bus gains, id 17 Scene
  Complexity -> prop LOD distance scale (`prop_batch_layer.gd`
  `set_lod_distance_scale`), id 20 Post Effects -> the existing shadow A/B
  switch (no authored shadow option exists). `frontend_menu.gd` cycles the
  model and emits the existing `setting_adjusted`/`settings_reset` plus a new
  `hud_toggled`; `game_root.gd` loads the profile once, applies it, and saves
  after every change or reset.
- Tests: `godot/tests/test_frontend_settings.gd` (new, 9 cases: model shape
  and provenance, fresh profile defaults, round trip, user://-only opened
  paths, range clamping, apply dispatch, page/all resets, authored value text,
  LOD/shadow helpers), three new `test_frontend_menu.gd` cases (the cycling
  test now reads the model), one `test_game_root.gd` case (apply + persist to
  an isolated user:// profile), one `test_prop_batching.gd` case (scaled LOD
  bands move the band of a 130 m prop).
- Files: `godot/scripts/frontend_settings.gd`,
  `godot/scripts/frontend_menu.gd`, `godot/scripts/game_root.gd`,
  `godot/scripts/prop_batch_layer.gd`, `godot/tests/run_tests.gd`,
  `godot/tests/test_frontend_settings.gd`,
  `godot/tests/test_frontend_menu.gd`, `godot/tests/test_game_root.gd`,
  `godot/tests/test_prop_batching.gd`, `tests/cpp/test_release_gate.cpp`,
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`.
- No simulation code changed: no hash-pin updates (settings drive
  presentation only).
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 335/335 (was 321/321); hygiene
  435 files 0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror` clean;
  `git diff --check` clean.
- Open gap registry 11 -> 10, closed registry 17 -> 18. Gate closed:
  `frontend.settings_values` moved to `docs/known-gaps-closed.txt` with the
  settings model and its persistence tests as evidence.

### Wave C6 desktop capture — 17-shader pixel probe (W14.16, gate closed)
- `godot/scripts/shader_pixel_probe.gd`, `godot/tests/shader_pixels.gd` and
  the `--shader-pixels[=DIR]` mode of `godot/scripts/game_root.gd` already
  existed; this step ran the capture on the real GPU and recorded the hashes.
- Driver: the Metal backend of Godot 4.4.stable crashes on
  `Cubemap.create_from_images` (`newSliceRange.length(1) must be a multiple of
  (6)`), so the capture ran with `--rendering-driver vulkan` (MoltenVK) on the
  same Apple M1 Pro; cross-GPU variance is out of scope.
- Command: `/Applications/Godot_mono.app/Contents/MacOS/Godot --path godot
  --rendering-driver vulkan -- --shader-pixels` (exit 0; the window quits
  itself after the capture).
- 17/17 rendered at 256x256 RGBA8, 0 sanity failures. Every PNG hash was
  re-derived in Python from the decoded RGBA bytes and matches
  `build/shader_pixels/hashes.txt`:
  - `jc_terrain_ps11.png f0112f7d54e02325`
  - `jc_diffuse.png 920c82ce0f0dcbcd`
  - `jc_diffuse_bump.png 596d8ccc632949cd`
  - `jc_facade.png ead5e15002022325`
  - `jc_facade_bump.png ead5e15002022325`
  - `jc_window.png 1f47db144ae8ce15`
  - `jc_chrome.png 75c1796eaa242325`
  - `jc_carpaint.png 871e4b6cfb89df0d`
  - `jc_specular.png a1e68b51054f6ffb`
  - `jc_vegetation_bump.png 47e8f87c7ff5be81`
  - `jc_vegetation_tex1a.png 61ff4af50e51f205`
  - `jc_decal.png 49942d674a11d875`
  - `jc_skinned.png 920c82ce0f0dcbcd`
  - `jc_emissive.png 3a1637f6f63223cd`
  - `jc_water.png 4d93f25d6ed23c87`
  - `jc_shadow_mask.png a2b99aff04aa2325`
  - `jc_terrain_detail_overlay.png 422fbf3961ef19bd`
- Sanity: non-black and coverage >= 0.5 for all 17; the dominant channel is
  blue for `jc_facade`/`jc_facade_bump`/`jc_chrome` (env cube), blue for
  `jc_emissive` and red for `jc_water`.
- Files: `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`,
  `docs/user-guide.md`, `tests/cpp/test_release_gate.cpp`, `WORKLOG.md`.
- The release-gate test's arbitrary `gaps.size() >= 10` floor became a
  non-empty check: the open registry legitimately reached 9 entries, and the
  exact red-set equality below it is unchanged.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 335/335; hygiene 435 files 0/0;
  `git diff --check` clean.
- Open gap registry 10 -> 9, closed registry 18 -> 19. Gate closed:
  `frontend.shader_pixels` moved to `docs/known-gaps-closed.txt` with the
  pixel probe as evidence.

### Wave E1 follow-up — desktop frame-backend playback (W14.24, gate closed)
- Production registration: `tools/convert_mission_fmv.py` owns the native
  mission subject table (`a1m1_intro_sequence` -> M01Intro;
  `A1M1_fmvoutro_relayed_play` and the safehouse relay `A1M1_fmvoutro_play` ->
  M01Outro) and writes `build/import/video/mission_movies.json` after a
  conversion (or with `--index-only`, from conversions already present).
  `JCGameRoot.register_mission_movies` reads that index in `begin_mission`;
  the subject mapping is never copied into GDScript. A missing index or
  mission is a normal `missing`, a malformed index a structured error.
- Desktop playback on this host (Apple M1 Pro, Godot 4.4 Vulkan/MoltenVK):
  `Godot --path godot --rendering-driver vulkan --script ../tools/play_movie_desktop.gd -- --mission=A1M1 --subject=a1m1_intro_sequence --ticks=600`
  (exit 0). The probe loads the real main scene, registers through the
  production index, drives the snapshot command-state path, and presents
  frames in the window:
  `[PROBE] display=macOS adapter=Apple M1 Pro`
  `[PROBE] registration mission=A1M1 disposition=ok registered=["a1m1_intro_sequence", "A1M1_fmvoutro_play", "A1M1_fmvoutro_relayed_play"] skipped=[]`
  `[PROBE] ticks=600 frames_decoded=150 frame_current=150 texture=true window={ "first": 144, "size": 8, "loaded": 8, "current": 150 } video_state=frames: 8/8 textures in window [0, 8) audio_tracks=5`
  `[PROBE] skip consumed=true playing=false reported=[["a1m1_intro_sequence", true]] movie_finish_calls=[true]`
  `[PROBE] PASS`
  The `video_state` string is the start-time label; `window` is the live
  bounded report (144..151 resident, 8 textures).
- Codec-warning check: both desktop logs contain zero matches for
  `unsupported video stream|theora|video decoder|VideoStreamPlayer|codec`.
  The frame backend never creates a `VideoStreamPlayer`.
- M01Outro probe (`--subject=A1M1_fmvoutro_relayed_play --ticks=300`): exit 0,
  75 frames decoded/presented, window [72, 80) with 8 textures, skip reported
  and forwarded, `[PROBE] PASS`.
- `wall_start` is still tick-derived: `_drive_movie_layer` passes
  `float(tick) * FIXED_DT`; the probe set tick 1500 and asserted 12.5 s, and
  `godot/tests/test_game_root.gd` pins the same. `SpyTiming` in
  `godot/tests/test_movie_layer.gd` now records the due-time arguments and
  asserts `wall_start` reaches `fmv_frame_due_wall_time` unchanged; the frame
  skip test also asserts the layer makes no mission-mutating call.
- Skip ends the movie through the existing path: `movie_finished` ->
  `JCGameRoot._on_movie_finished` -> `JCGameBridge.movie_finish(skipped)`,
  observed in the desktop probe (`movie_finish_calls=[true]`) and in the
  headless tests.
- Files: `tools/convert_mission_fmv.py`, `tools/play_movie_desktop.gd`,
  `tests/python/test_convert_mission_fmv.py`, `godot/scripts/game_root.gd`,
  `godot/tests/test_game_root.gd`, `godot/tests/test_movie_layer.gd`,
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`, `docs/user-guide.md`.
- No simulation code changed: no hash-pin updates.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 336/336 (was 335/335); Python
  `test_convert_mission_fmv.py` 9 tests and `test_convert_fmv.py` 14 tests;
  hygiene 437 files 0/0; `git diff --check` clean.
- Open gap registry 9 -> 8, closed registry 19 -> 20. Gate closed:
  `fmv.webm_codec` moved to `docs/known-gaps-closed.txt` with the desktop
  frame-backend playback and its pinned tests as evidence.

### Wave C2 follow-up — GPU mask capture and closure (W14.13, gate closed)
- `--frame4230-mask[=PATH]` (default `build/frame4230_mask.png`) saves the
  projected shadow-mask SubViewport and prints its contract statistics: size,
  white-clear fraction, the non-white coverage split (black/other), the bbox,
  the RGBA FNV-1a hash, the receiver UV rows and the caster census. The capture
  keeps enabling the mask (A/B) as before.
- GPU capture on this host (Apple M1 Pro, Godot 4.4 Vulkan/MoltenVK):
  `Godot --path godot --rendering-driver vulkan -- --frame4230=res://../build/progress_shots/c2_shadow_w1413/frame4230_shadow.png --frame4230-mask=res://../build/progress_shots/c2_shadow_w1413/frame4230_shadow_mask.png`
- Mask numbers: 1024x1024, white 1,048,155 px = 0.999599, non-white 421 px (all
  black, 0 other), bbox x477..550 y473..544, RGBA FNV-1a `f0ef29a6ea04c3d4`.
  The coverage spans u -8.17..+9.10 m and v -10.92..+9.24 m around the box
  centre, inside the decoded 64 m follow cell (cell `[230, -216]`). An
  independent decode of the saved PNG with the `tools/frame4230_gate.py`
  reader sees exactly two colours (white and black), every non-white pixel
  inside the bbox and every pixel outside it white: the X8R8G8B8 -> RGBA8
  contract. The casters in this no-mission capture are the labelled fallback
  proxies; the real-caster collection is covered headlessly by
  `godot/tests/test_shadow_mask.gd`.
- Receiver UV rows are the pinned §5.6 matrix: u `[0.00361076, 0.0,
  -0.00211607, -81.819]`, v `[0.00148176, -0.00189144, 0.0025284, 13.6147]`,
  d `[-0.000693778, -0.002126, -0.00118383, -5.28847]`; row lengths
  `0.008369007/0.006975948/0.002529949`.
- A/B simulation hash: mask off/on over 10 fixed ticks both
  `-5099009995652363594` (equal); a mid-run off -> on toggle keeps the same
  hash. Pinned by `godot/tests/test_shadow_mask.gd`.
- The shadow ROI stays diagnostic-only: its bbox is in mask TEXTURE space and
  no screen projection is decoded (`tools/frame4230_gate.py`,
  `tests/python/test_frame4230_gate.py`).
- `--frame4230-mission=A1M1` was not used for this evidence: on this host the
  mission start spends minutes in archive resolution and then spins in spawn
  realization (pre-existing, outside this step). The mask contract above is
  the rendered proof; the mission-caster path stays headless-tested.
- Files: `godot/scripts/game_root.gd`, `godot/tests/test_frame4230_capture.gd`,
  `tools/capture_frame4230.gd`, `tests/cpp/test_release_gate.cpp`,
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`, `docs/user-guide.md`,
  `WORKLOG.md`.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 336/336; hygiene 437 files 0/0;
  `git diff --check` clean.
- Open gap registry 8 -> 7, closed registry 20 -> 21. Gate closed:
  `shadows.projected_mask` moved to `docs/known-gaps-closed.txt`.

### Wave C7 closure - front-end oracle parity (W14.17 follow-up)

- Gate `frontend.menu_oracle_shots`: the nine desktop captures now pass the
  recorded thresholds against the unchanged jcause SW-viewer oracle
  (external `$TMPDIR/justgodot_frontend_oracle`, 640x360 PPM; the generation
  command in `tools/frontend_oracle_compare.py` is unchanged). Captures:
  `build/progress_shots/c7_20261222_154050/1`..`5` (one numbered folder per
  iteration, never overwriting an earlier one) with the passing set and its
  text/JSON report in `5/`; `5_repeat/main.png` is byte-identical to
  `5/main.png`; `6/missions.png` reproduces `5/missions.png` byte-identically with the final extension build. The oracle set was regenerated with the docstring command
  into a fresh external directory: all nine PPMs are byte-identical to the
  set used (the viewer `--root` is the Archives directory holding `pc.tab`;
  pointing it at the install root silently yields art-less frames).
- Before -> after MAE/p95 per page (thresholds unchanged, MAE <= 24 and
  p95 <= 48): main 65.5564/247 -> 9.3360/16; options 65.9096/247 ->
  8.7720/16; saveload 65.5213/247 -> 8.8379/16; missions 78.2912/246 ->
  4.2783/16; general 64.8531/247 -> 9.5670/16; hud 65.0068/247 ->
  10.3398/16; video 63.9632/246 -> 11.3280/16; audio 64.4936/247 ->
  9.5471/16; controls 67.3498/247 -> 12.3064/16.
- Causes fixed (real rendering-path defects, no blur or scale tricks):
  - `src/assets/texture_decoder.cpp`: the DXT3 block was decoded
    colour-first. The standard BC2 layout (and the jcause reference,
    `remaster/assets/texture.cpp` decode_dxt3_block) is 8 bytes of explicit
    alpha followed by the DXT1 colour block. The font atlases are DXT3, so
    every glyph sampled the wrong pixels (the visible "garbled glyphs"). The
    synthetic fixture in `tests/cpp/test_texture_decoder.cpp` mirrored the
    wrong order and now writes the standard layout.
  - `src/extension/frontend_art_bridge.cpp`: the asset index kept only the
    first copy of a basename, so the documented largest-decoded-area copy rule
    never saw the other shipped copies. The index is a multimap now and the
    rule applies (archive order on ties).
  - `src/extension/hud_art_bridge.cpp`: glyph atlases were consumed with
    their RGB. The original renderer samples the alpha mask only, so the
    atlas RGB is forced white and Godot modulates the glyph to the requested
    text colour.
  - `godot/scripts/frontend_menu.gd`: the static front-end art is contained
    (aspect fit, centred) and dimmed with the reference 120-alpha overlay
    instead of cover-stretched to the window; Mission Select is the
    reference native composition (centred title, 606x246 panel, 30 px rows,
    selection frame + arrow, 5x7 footer/provenance lines) drawn with an exact
    glyph blitter (reference pen rule: ink height + 1, cell top aligned).
  - `src/extension/game_bridge.cpp`: new `frontend_mission_rows()` returns
    the reference Mission Select catalog (129 rows: id, OBJ/TRG counts,
    resolved scene; category then id order) and `tools/capture_frontend.gd`
    feeds it to the Missions page as `{id, label}` rows.
- Files: `src/assets/texture_decoder.cpp`,
  `src/extension/frontend_art_bridge.cpp`,
  `src/extension/hud_art_bridge.cpp`, `src/extension/game_bridge.cpp`,
  `src/extension/game_bridge.hpp`, `godot/scripts/frontend_menu.gd`,
  `tools/capture_frontend.gd`, `tools/frontend_oracle_compare.py`,
  `tests/cpp/test_texture_decoder.cpp`, `tests/cpp/test_release_gate.cpp`,
  `godot/tests/test_frontend_menu.gd`, `godot/tests/test_game_bridge.gd`,
  `docs/decoding-reference.md`, `docs/known-gaps.txt`,
  `docs/known-gaps-closed.txt`, `docs/known-gaps-plan.md`,
  `docs/user-guide.md`, `WORKLOG.md`.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1359/1359; Godot headless `run_tests.gd` 339/339; hygiene 437 files 0/0;
  `git diff --check` clean.
- Open gap registry 7 -> 6, closed registry 21 -> 22. Gate closed:
  `frontend.menu_oracle_shots` moved to `docs/known-gaps-closed.txt`.

### Wave D5 follow-up — multi-level interior route (W14.22, gate closed)
- `src/assets/ai_graph_reader.hpp/.cpp`: `jc_parse_ai_graph_bundle` decodes
  every AI-GRAPH blob in a bundled `.spg` payload; `JcAiGraph::nearest_3d`
  snaps with a vertical bound (the XZ query returned another floor for 50 of
  A1M2's positions); `jc_partition_ai_graph_levels` splits the graph into
  walkable islands (edges within the 0.6 m capsule step) and keeps the
  steeper edges as cross-level stair/ramp links, with optional `CTeleport`
  portals (`JcAiPortal`; a teleport payload is a position only, so the
  level pairing is labelled native); `jc_plan_ai_graph_route` is the
  deterministic multi-level Dijkstra over graph edges plus level links with
  per-level legs and a canonical plan hash.
- Corpus: 765 `.spg` files, 3,072 bundled blobs (the single-blob census saw
  179 graphs and rejected bundled payloads). The prison payload is 523 + 13 +
  15 nodes; the main blob spans y=71.1..84.9 with floors stacked at the same
  XZ. Four multi-level graphs in total.
- Route proof (`tests/cpp/test_interior_nav.cpp`): A1M2
  `si_prisonfortress.spg` blob 0 (523 nodes, 21 levels, 65 cross-level links)
  from the real `CAgentSpawnPoint` (9793.4, 84.1, -13600.7) -> node 325 level
  20 to the real keyed `CObjective OBJECTIVE_M02_01_b` (9796.6, 72.0,
  -13622.1) -> node 194 level 4: 34 nodes, 8 legs, 7 links used, 121.6 m,
  y=72.8..84.9, plan hash `0xca0f6aa3e2d8caf3` (identical on two runs),
  partition hash `0x7286541126fb805b`. The A1M2 `CTeleport` is 2.4 km from
  the prison graph, so the prison route uses the graph's stair links; the
  portal link path is pinned by the synthetic unit case.
- Capsule (`tests/cpp/test_capsule_controller.cpp`): stacked floor slabs -
  the upper floor supports, its underside clips the jump (no tunnelling) and
  the capsule lands back on the lower floor.
- Unit tests (`tests/cpp/test_ai_graph_reader.cpp`): bundle decode, 3D snap,
  level partition, multi-level route determinism, teleport portal link.
- Files: `src/assets/ai_graph_reader.hpp`, `src/assets/ai_graph_reader.cpp`,
  `tests/cpp/test_ai_graph_reader.cpp`, `tests/cpp/test_interior_nav.cpp`,
  `tests/cpp/test_capsule_controller.cpp`, `tests/cpp/test_release_gate.cpp`,
  `docs/known-gaps.txt`, `docs/known-gaps-closed.txt`,
  `docs/known-gaps-plan.md`, `docs/playability-plan.md`, `WORKLOG.md`.
- Verification: `cmake --build --preset debug`; `ctest --preset debug`
  1366/1366; `[spg]` 4942 assertions in 14 cases (the corpus cases self-skip
  without JC_GAME_ROOT); `[spg][corpus]` with JC_GAME_ROOT 10974 assertions
  in 2 cases; `[interior]` with JC_GAME_ROOT 437 assertions in 2 cases;
  `[release][known-gaps]` with JC_GAME_ROOT 90 assertions in 4 cases;
  hygiene 438 files 0/0; clang-format 18.1.8 `-i` then `--dry-run --Werror`
  clean; `git diff --check` clean. No GDScript changed, so the Godot headless
  suite was not re-run.
- Open gap registry 6 -> 5, closed registry 22 -> 23. Gate closed:
  `navigation.interior_ceiling` moved to `docs/known-gaps-closed.txt`.
