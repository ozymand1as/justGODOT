# Development

How to configure, build, test and lint justGODOT on a workstation and in CI.
Read [implementation-plan.md](implementation-plan.md) section 13 before
sending changes. For running the game, saves, diagnostics and current
playability, see [user-guide.md](user-guide.md).

**M0 status.** The repository is a scaffold: C++20 GDExtension skeleton,
empty Godot project, C++ and GDScript test harnesses, tooling and CI. It does
not contain runner logic or original game assets. Nothing in the base build,
test or CI path needs an original Just Cause installation.

## Prerequisites

Needed for every checkout:

- **Git**
- **CMake** >= 3.25 and **Ninja** (or Makefiles)
- **C++20 compiler**: Apple Clang 15+ (macOS), Clang 17+ or GCC 13+ (Linux)
- **Python** 3.11+ (tooling only; standard library only)
- **Godot 4.4 stable**: on the macOS dev host
  `/Applications/Godot_mono.app/Contents/MacOS/Godot`
  (`4.4.stable.mono.official.4c311cbee`, see
  [`godot-version.txt`](../godot-version.txt))

Optional, only for the checks/features you touch:

- **clang-format 18** and **clang-tidy 18** (C++ style; tidy is local-only)
- **gdtoolkit 4.3.3** (`pip install "setuptools<81" "gdtoolkit==4.3.3"`) for
  `gdlint`/`gdformat` (setuptools < 81 keeps `pkg_resources`, which gdtoolkit
  4.3.3 imports)
- **FFmpeg 9.0.2** for offline Bink-to-OGV/WAV conversion (not linked into
  the runtime and not needed for base tests)

Example install on macOS:

```sh
brew install cmake ninja python clang-format ffmpeg
python3 -m pip install --user "setuptools<81" "gdtoolkit==4.3.3"
```

Linux CI (Ubuntu 24.04) installs `cmake ninja-build clang-format-18 python3`,
`setuptools<81` + `gdtoolkit==4.3.3`, and downloads the pinned Godot standard Linux build.
Exact pins and rationale live in [toolchain.md](toolchain.md).

The first CMake configure downloads the pinned `godot-cpp` (and Catch2)
dependency. It needs network access and takes a few minutes; subsequent
configures reuse `build/`.

## Repository map

| Path | Purpose |
|---|---|
| `src/` | C++20 GDExtension and `JC` domain libraries |
| `tests/cpp/` | Catch2 unit tests |
| `tests/fixtures/` | small **synthetic** binary fixtures (tracked) |
| `tests/corpus/` | optional full-installation tests, opt-in only |
| `godot/` | Godot project (`project.godot`, scenes, scripts, tests) |
| `godot/bin/` | staged native libraries (ignored) |
| `tools/` | offline tools: hygiene, extension staging, future converters |
| `docs/` | plan, decoding reference, toolchain and this guide |
| `build/`, `out/` | disposable build output and captures (ignored) |
| `game/` | original installation, if placed here (ignored; never committed) |

## Build and test C++

The CMake presets in `CMakePresets.json` configure Ninja builds under
`build/debug/` and `build/release/`, export `compile_commands.json`, and wrap
CTest:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

For a release build, use `release` with every command (`cmake --preset
release`, `cmake --build --preset release`, `ctest --preset release`; CI uses
this). The CMake project requires CMake >= 3.25 and pins godot-cpp and Catch2
through `FetchContent` (`JC_GODOT_CPP_COMMIT`, `JC_CATCH2_TAG`). A clean
rebuild is `rm -rf build` (nothing inside is tracked).

The build emits the GDExtension library straight into `godot/bin/` under the
name declared in `godot/just_godot.gdextension`
(`libjust_godot.linux.so` on Linux, `libjust_godot.macos.dylib` on macOS).
`godot/bin/` is ignored by git.

The library exports one symbol only: the GDExtension entry point. Each
platform restricts its export table with a list that mirrors the others:
`-exported_symbols_list` on macOS (generated in the build directory),
`cmake/just_godot_exports.linux.map` (ELF version script) on Linux, and
`cmake/just_godot_exports.windows.def` on Windows. This keeps the
statically linked JoltPhysics private, so Godot's own JoltPhysics cannot
interleave with it. `tools/check_exported_symbols.py` (CTest
`exported_symbols`) verifies that all lists agree with the `entry_symbol`
in `godot/just_godot.gdextension`.

When Godot is found (`godot`/`godot4` on `PATH`, or the macOS app bundles),
CTest also runs an `extension_smoke` test that loads the built library in a
headless probe project; it is skipped when no Godot executable is present.

## Stage or verify the extension, and run GDScript tests

Godot loads native code from the `res://bin/...` paths declared in
`godot/*.gdextension`. Normally the CMake build already writes there, so
staging is a verification/fallback step for build layouts that leave the
library under `build/`:

```sh
python3 tools/stage_extension.py --build-dir build --godot-dir godot
```

The script parses the `.gdextension` `[libraries]` section and applies entries
for the host platform (CI passes `--platform linux`). It copies a matching
built library from `--build-dir` when one is newer than the destination, and
otherwise reports an already-present destination as up to date. If a matching
entry is declared but neither a built library nor the destination exists, it
exits non-zero.

Run the GDScript harness headless (exit status is non-zero on test failure,
which is what CI reads):

```sh
# macOS dev host
/Applications/Godot_mono.app/Contents/MacOS/Godot \
  --headless --path godot --script res://tests/run_tests.gd

# Linux with `godot` on PATH
godot --headless --path godot --script res://tests/run_tests.gd
```

If the project autoloads the extension, build and stage first; otherwise the
autoload logs a missing-extension error. Opening the project in the editor is
`godot --path godot --editor` (interactive; not used in CI). Do not commit
`.godot/` or `godot/bin/`.

## Diagnostics dump

The W13.2 instrumentation (counters, per-phase work ticks, presentation-only
wall timings, state hashes) has a canonical text form. Dump it from a running
session with a user argument:

```sh
# build/diagnostics.txt, every 120 ticks, plus one dump at boot and on exit
godot --headless --path godot -- --diagnostics

# explicit path / cadence (0 = boot and exit only) / stdout
godot --headless --path godot -- --diagnostics=res://../build/run1.txt --diagnostics-interval=600
godot --headless --path godot -- --diagnostics=-
```

The dump contains `jc_diagnostics` (hashed counters and work ticks),
`jc_diagnostics_presentation` (labelled `presentation_only=1`, never hashed)
and a content census line with the package cache key. Compare
`simulation_hash`, `state_hash`, counters and `phase_<name>_ticks`; never
compare `phase_<name>_wall_ms`. The dump refuses paths inside the original
installation and is covered by `godot/tests/test_diagnostics_output.gd`.
[user-guide.md](user-guide.md) explains every field.

## Original installation manifest and `JC_GAME_ROOT`

Original game content is **never committed**. To run optional corpus tests or
imports against a real installation, point an environment variable at the
directory that holds `pc.tab` and `pc*.arc`:

```sh
export JC_GAME_ROOT="/path/to/Just Cause"   # directory containing pc.tab
```

`godot/scripts/asset_manifest.gd` selects that installation and records the
paths, file sizes and content hashes of `pc.tab` and every `pc*.arc`, plus the
asset-format schema version. It only reads the installation and never writes
to it. Cache identity (plan section 4.1) is:

```text
cache_key = hash(pc.tab bytes + ordered pc*.arc sizes/hashes + importer_schema + Godot version)
```

`build/import/` is disposable and ignored. If `JC_GAME_ROOT` is unset,
corpus-dependent tests skip cleanly and only synthetic fixtures run. Base CI
never sets `JC_GAME_ROOT` and never downloads original data. Do not commit
local manifests, absolute personal paths or captured original bytes.

Converted-content caches use the same discipline: FMV output is
`build/import/video/<source-hash>/` (untracked) and its `metadata.json`
records the schema and FFmpeg toolchain versions, so the invalidation key is
source content hash + schema version + tool version. One output directory
holds one FMV backend: a video container (`video.ogv` Theora when FFmpeg can
encode it, else `video.webm`) or, with `--frames`, the codec-free
`frames/%05d.jpg` sequence with per-frame hashes in the manifest. The package
cache key formula is above; the runtime content service pins it with the
importer schema and the engine version.
[user-guide.md](user-guide.md) documents both keys and where each cache
lives.

## Fixture and corpus policy

- `tests/fixtures/` holds only small, synthetic, deterministic bytes generated
  by committed scripts, including malformed and boundary cases. See
  [tests/fixtures/README.md](../tests/fixtures/README.md) for layout and
  naming.
- `tests/corpus/` holds opt-in tests guarded by `JC_GAME_ROOT`; they record
  counts and hashes, not content, and skip in CI.
- Captures go to ignored `out/`; converted video/audio goes to ignored
  `build/import/`. Neither directory is committed.
- `.gitignore` excludes `game/`, `build/`, `out/`, `godot/bin/`,
  `godot/.godot/`, captures, dumps, caches and OS noise. Synthetic fixtures
  and `docs/` stay trackable.

## Hygiene and style checks

Run everything available on this machine:

```sh
tools/check_style.sh
```

Individual checks:

```sh
# Never-commit guard: forbidden dirs, large files, asset types, CRLF,
# godot-version.txt and .gitignore probes
python3 tools/check_hygiene.py

# C++ formatting (C++ files only; never run clang-format on CMake lists)
clang-format -i src/**/*.hpp src/**/*.cpp
clang-format --dry-run --Werror src/**/*.hpp src/**/*.cpp

# Static analysis (advisory, local; needs build/compile_commands.json)
clang-tidy -p build src/**/*.cpp

# GDScript (gdlint is the CI gate; gdformat is optional and not gated, so
# check formatting only for files you changed)
gdlint godot
gdformat --check godot/scripts/<changed_file>.gd
```

Configuration lives in [`.editorconfig`](../.editorconfig) (line endings and
indentation), [`.clang-format`](../.clang-format) (reference: clang-format
18), [`.clang-tidy`](../.clang-tidy) (advisory; reference clang-tidy 18) and
[`.gdlintrc`](../.gdlintrc) (gdtoolkit 4.3.3; 140-column limit and
`duplicated-load` disabled, both justified in the file). Formatting tools are
version-sensitive; CI pins clang-format 18 and gdtoolkit 4.3.3 (+ setuptools
< 81).

`tools/check_hygiene.py` checks the set of files git would commit. It exits 0
with a short summary when clean and lists each violation as
`error: path: reason` with exit status 1 otherwise. Besides forbidden
directories, oversized files, asset types, CRLF and ignore probes, it rejects
hardcoded personal/source-tree absolute paths in text files: a POSIX home
directory under `/Users` or `/home`, or a Windows `C:` profile directory.
Shipped code, tools, tests and docs must use `JC_GAME_ROOT`, a relative path
or a placeholder. The rule and its self-check live in
`tools/check_hygiene.py` and `tests/python/test_hygiene.py`.

## Release checklist (W13.5)

The final plan step is the release gate. Run the per-change checks above plus
the four items below. The numbers in parentheses are the last recorded run on
the macOS dev host with the original installation at `JC_GAME_ROOT`.

1. **Two full A1M1 runs byte-identical.**
   `ctest --preset debug -R "two full A1M1"` with `JC_GAME_ROOT` set runs the
   W12.2 acceptance route twice from scratch and prints the six canonical stage
   captures (`start`, `walk`, `positions`, `settle`, `outro`, `final`) for both
   runs. It fails on any stage-state difference, any command-stream hash
   difference or a final-hash difference. Last run: A1M1 `complete` 5/5,
   290 commands, 63 unhandled tokens, stage sequence
   `e7bf5cfdaa7773b6`.
2. **No known-red gate.** [`known-gaps.txt`](known-gaps.txt) is the checked
   allowlist: one exact gate id per line with an owner decision and a reason.
   `ctest --preset debug -R "release gate:"` fails when a red is undocumented
   (not in the file) or an entry is stale (no longer red). Do not add a vague
   umbrella entry: name the exact gate.
3. **Save migrations.** The save/checkpoint version policy is tested per record
   kind: the latest schema round-trips, schema 0 and latest+1 reject with
   `unknown_schema_version`, an older checkpoint schema still reads and
   re-serializes at the latest version, and a slot carrying a future inner
   schema fails as `slot_payload_invalid: unknown_schema_version`.
4. **Install robustness.** Missing `JC_GAME_ROOT`: corpus tests self-skip and
   the content bridge returns a labelled `invalid_argument`. Invalid path: a
   structured error, never a crash. Installation writes: diagnostics refuses
   any path inside the install (a read-only install is modelled in the test and
   its directory snapshot must not change), `convert_fmv` refuses an output
   directory inside the install before invoking FFmpeg, and save slots live
   under `user://` only. Diagnostics to an unwritable path is a labelled
   `cannot open ...` error, not a crash.

The final gate is the whole suite with the original installation mounted:

```sh
JC_GAME_ROOT="/path/to/Just Cause" ctest --preset debug
```

Last recorded run: **1313/1313 passed** (1453.57 s), including all 61 corpus
cases. Without `JC_GAME_ROOT` the same suite passes with the corpus cases
self-skipping.

## Continuous integration

`.github/workflows/ci.yml` runs on pushes and pull requests on Linux
(`ubuntu-24.04`) only; macOS runners are not used. Three jobs:

1. **hygiene** — `tools/check_hygiene.py`, `gdlint godot`, and
   `clang-format --dry-run --Werror` on C++ sources are all blocking. Run
   `clang-format-18 -i` over `src/` and `tests/cpp/` before pushing. The
   GDScript and C++ steps skip cleanly when no matching files exist yet.
2. **cpp** — `cmake --preset release`, build, `ctest --preset release`, and
   upload of `godot/bin/*.so` as an artifact. No Godot is installed here, so
   the Godot-dependent `extension_smoke` CTest is skipped.
3. **gdscript** — downloads pinned Godot `4.4-stable`, restores the **cpp**
   artifact into `godot/bin/`, verifies it with `tools/stage_extension.py
   --platform linux`, and runs
   `godot --headless --path godot --script res://tests/run_tests.gd`.

`gdformat --check <file>` is available as an optional local formatter check
for files you change; CI currently gates on `gdlint` only so whole-tree
formatting churn does not hide behavioral failures.

No job needs `JC_GAME_ROOT` or original assets. Reproduce the Linux flow
locally where possible:

```sh
sudo apt-get install -y cmake ninja-build clang-format-18
python3 -m pip install "setuptools<81" "gdtoolkit==4.3.3"
python3 tools/check_hygiene.py
clang-format-18 --dry-run --Werror $(find src tests/cpp -name '*.cpp' -o -name '*.hpp')
gdlint godot
cmake --preset release
cmake --build --preset release --parallel
ctest --preset release
python3 tools/stage_extension.py --platform linux
godot --headless --path godot --script res://tests/run_tests.gd
```

## Troubleshooting

- **`Godot version mismatch` / engine warns about the extension** — check
  `godot-version.txt` and `godot --version`; Godot and godot-cpp pins move
  together (see [toolchain.md](toolchain.md)).
- **Godot reports a missing GDExtension library** — rebuild, then run
  `python3 tools/stage_extension.py --platform all` and confirm the
  `.gdextension` paths match what staging printed.
- **`ctest` runs no tests** — the test targets were not built; check that
  configure enabled tests (see CMake output) and rebuild.
- **Corpus tests skip** — expected. Base checkout and CI have no original
  installation; set `JC_GAME_ROOT` to opt in locally.
- **clang-format reformats differently than CI** — install clang-format 18.
