# User guide

How to run justGODOT against an original Just Cause installation, where it
writes converted content and saves, how to read diagnostics, and what is
currently playable.

justGODOT is a clean-room Godot 4 runtime for the original PC game data. It
never ships or copies original assets: the installation stays where you
installed it and is read-only to every tool here.

## Requirements

- **Godot 4.4 stable** (mono build on the macOS dev host; the exact pin is in
  [`godot-version.txt`](../godot-version.txt)).
- **An original Just Cause PC installation** for anything beyond the base
  tests and CI: the directory holding `pc.tab` and `pc0.arc`, `pc1.arc`, ...
- **FFmpeg 9.0.2** (optional) for offline Bink movie conversion.

Build the native extension first (see [development.md](development.md)):

```sh
cmake --preset debug
cmake --build --preset debug
```

## Running with the original installation

Point `JC_GAME_ROOT` at the installation. Both forms are accepted:

```sh
# the directory that contains pc.tab and pc*.arc
export JC_GAME_ROOT="/path/to/JustCause/Archives"

# or its parent; Archives/ is resolved when it holds pc.tab
export JC_GAME_ROOT="/path/to/JustCause"
```

Then run the project:

```sh
/Applications/Godot_mono.app/Contents/MacOS/Godot --path godot
# Linux: godot --path godot
```

`JC_GAME_ROOT` is the only supported way to name an installation. Do not edit
a path into the code or a scene: the game root resolves `JC_GAME_ROOT` (or an
explicit `installation_root` / `initialize()` argument used by tests). The
same variable opts corpus tests in; without it they skip cleanly and only
synthetic fixtures run.

The installation is opened read-only: every reader only opens files for
reading, and the writers refuse a known installation path (the diagnostics
dump and the FMV converter). Saves always go to `user://`. Never point an
output flag at the installation.

## Where converted content goes

Converted media is disposable and **untracked**: it lives under `build/`,
which `.gitignore` excludes. Never commit it.

- FMV: `build/import/video/<source-hash>/` with `video.ogv` (Theora,
  preferred when FFmpeg can encode it) or `video.webm`, `audio-<track>.wav`
  (one per source track) and `metadata.json`. With `--frames` the video is
  instead the codec-free sequence `frames/%05d.jpg` (zero-based, source
  size and frame rate), so playback needs no video decoder.
  - `<source-hash>` is the 16-hex FNV-1a-64 hash of the source `.bik` bytes.
  - `metadata.json` records the schema version, the source facts, the output
    sizes and content hashes, the FFmpeg toolchain version and, for the
    frames backend, `backend: "frames"` plus one hash per frame.
  - Cache invalidation key: **source content hash + manifest schema version +
    FFmpeg toolchain version**. A changed source, a newer manifest schema or a
    different encoder re-converts; an intact up-to-date recording is never
    re-encoded (`tools/convert_fmv.py`).
- Package/archive cache key (the plan's formula, pinned by
  `godot/scripts/asset_manifest.gd` and `src/archive/package_cache.hpp`):

  ```text
  cache_key = hash(pc.tab bytes + ordered pc*.arc names/sizes/content hashes
                   + importer schema + Godot version)
  ```

  The runtime content service hashes `pc.tab` bytes and the ordered arc
  names/sizes. Content-hashing multi-gigabyte `pc*.arc` volumes on every open
  is the packaging pipeline's job, so the runtime entries carry a labelled
  zero hash; the layout is identical and the key still covers the index and
  every volume's identity.
- Textures are decoded from the archives at runtime. There is no on-disk
  texture cache, so there is nothing to invalidate or clean.

Convert a mission's movies (A1M1 intro/outro):

```sh
export JC_GAME_ROOT="/path/to/JustCause"
python3 tools/convert_mission_fmv.py --mission A1M1
```

The same command writes `build/import/video/mission_movies.json`: the mission
subject -> converted manifest index the game reads at mission start. Use
`--index-only` to refresh it from conversions that already exist without
re-encoding anything.

On an FFmpeg without a Theora encoder, pass `--frames` to
`tools/convert_fmv.py` to write the codec-free JPEG sequence instead (the
movie layer plays it without a video decoder):

```sh
python3 tools/convert_fmv.py --source "$JC_GAME_ROOT/PC/FMV/M01Intro.bik" --frames
```

## Diagnostics

The native instrumentation (W13.2) is exposed as a canonical text report.
Dump it from the running game with:

```sh
# default: build/diagnostics.txt, every 120 fixed ticks (1 s), plus boot/exit
godot --path godot -- --diagnostics

# explicit path and cadence (0 = boot and exit only)
godot --path godot -- --diagnostics=res://../build/run1.txt --diagnostics-interval=600

# print to stdout instead of a file
godot --path godot -- --diagnostics=-
```

Flags go after `--` (Godot user arguments). Relative paths resolve against
the Godot project directory (`godot/`), so use `res://../build/...` (or an
absolute path) to write into the repository build tree. The dump is
headless-safe and never enters simulation state.

Reading the file, top to bottom:

```text
jc_diagnostics_dump
tick=120                       last completed fixed tick
disposition=ok                 ok with a session, unavailable without the extension
flow=playing                   the session flow state
enabled=1                      the instrumentation switch
simulation_hash=-123...        the session canonical hash (the determinism gate)
presentation_only=1            marks the wall timings below as never hashed
content record_count=... arc_count=... cache_key=0x... lookups=... hits=...
        misses=... errors=... bytes=...   archive census + package cache key

jc_diagnostics
<counter>=<value>              one line per counter, fixed enum order
phase_<name>_ticks=<value>      12 simulation phases, WORK ticks (hashed)
mission_state_hash=0x...        the mission VM state hash
physics_active_bodies=...      last physics solve's active bodies (a gauge)
frame_p50_ms=...               caller-fed frame samples (0 until fed)
...
state_hash=0x...               canonical hash of this diagnostics block

jc_diagnostics_presentation
presentation_only=1
phase_<name>_wall_ms=...        per-phase wall time; NEVER part of any hash
```

Two rules matter when comparing runs:

1. `state_hash` is the diagnostics block's own hash; `simulation_hash` is the
   game session's. Instrumentation is passive: `simulation_hash` must be
   identical with instrumentation on or off.
2. `phase_<name>_wall_ms` is presentation-only (wall clock is not
   reproducible). Compare `phase_<name>_ticks`, counters and `state_hash`,
   never wall time.

## Save locations

Saves use Godot's `user://` space, never the installation:

- in-game: `user://saves`
- macOS: `~/Library/Application Support/Godot/app_userdata/justGODOT/saves`
- Linux: `~/.local/share/godot/app_userdata/justGODOT/saves`
- Windows: `%APPDATA%\Godot\app_userdata\justGODOT\saves`

Slot 0 is the autosave written at mission checkpoints; numbered slots are the
manual save/load menu entries. Deleting these files resets progress; the
original installation is untouched.

## Current playability status

- **A1M1 is playable end to end headlessly**: the intro FMV seam, mission
  start, objectives 1-5, checkpoint round-trip and the outro flow run under
  the deterministic route. Pixel presentation is verified by the user on the
  frontend, not in headless CI.
- **W12 sweep over all shipped missions**: 201 missions, **123 playable**,
  **78 blocked**. Every mission's world maps and parses (`world mapped 201`,
  `renderable 201`); of the 123 that run their VM to completion, 42 resolve
  their world directly and 159 use the labelled W1.2 fallback mapping (the
  same split the reference reports).
  Blocked reasons: `vm_no_objectives` 64, `vm_failed` 11,
  `vm_objectives_active` 3, `vm_missing_tokens` 30. Every blocked mission
  prints its exact `class:token` list; nothing is silently skipped.
- The remaining 811 unhandled VM tokens are mostly producer-only events with
  no decoded consumer in the reference either (`CTrigger.action`,
  `CRelay.out`, `CTimerObject.fire` origins). High-volume undecoded classes
  are listed in the W12 worklog entry.
- **Release gate (W13.5):** two complete A1M1 acceptance runs are
  byte-identical across all six canonical stage captures (stage sequence
  `e7bf5cfdaa7773b6`), and the full suite passes with the original
  installation mounted (1313/1313, all 61 corpus cases included). Every
  known-red item is listed with an owner and a reason in
  [`known-gaps.txt`](known-gaps.txt).

## Known labelled gaps

These are honest, documented gaps - not hidden failures. The checked,
machine-readable list is [`known-gaps.txt`](known-gaps.txt): the release gate
(`ctest -R "release gate:"`) fails when a red item is missing from it or an
entry is stale, so a new gap cannot appear silently.

- **Frontend parity is machine-verified on a desktop GPU host.** Headless CI
  cannot present a frame, so the frame-4230 gate and the menu captures need a
  desktop GPU run. The nine menu pages are captured by
  `tools/capture_frontend.gd` and compared against the external jcause
  SW-viewer oracle by `tools/frontend_oracle_compare.py`: all nine pass the
  recorded thresholds (MAE <= 24, p95 <= 48) on this host.
- **Shadows** stay A/B. The projected mask pass feeds real world-assembly
  instances, agent and vehicle actors through the decoded 64 m follow cell, and
  the frame-4230 capture enables it. The rendered mask is verified on a desktop
  GPU (`--frame4230-mask` writes the mask and its statistics); the frame
  comparison stays user-run, and the gate's shadow ROI is diagnostic-only until
  a screen projection is decoded.
- **78 missions blocked** by mission-VM tokens (see above).
- **Minimap** is a labelled equivalent (ramp + raster + roads); the guest 8x8
  tile bake is not implemented.
- Physics islands are counted natively from the dynamic bodies' world-space
  bounds plus ragdoll joint edges (`JCPhysicsWorldStats::islands`).
- Several values are labelled **native** policy (bitrate, codec, warm-up
  frames, LOD distances, clutch floor, ragdoll defaults, sky/atmosphere)
  because no decoded value exists; they are indexed in
  [`native-policy-register.md`](native-policy-register.md).

## Troubleshooting

- `installation manifest unavailable` - `JC_GAME_ROOT` is unset or wrong;
  the root must be a directory with `pc.tab` and at least one `pc*.arc`.
- `missing GDExtension library` - rebuild, then run
  `python3 tools/stage_extension.py` and check the `.gdextension` paths.
- Corpus tests skip - expected: set `JC_GAME_ROOT` to opt in.
- Diagnostics file not written - check the path is outside the installation
  and that the parent directory is writable; the dump prints a labelled SKIP
  with the reason otherwise.
