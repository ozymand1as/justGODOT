# Toolchain pins

Every entry here is a version the repository is allowed to depend on. Pins are
deliberate: the game formats and the deterministic simulation depend on exact
parser, physics and engine behavior, so an unpinned tool is a silent variable.
See [implementation-plan.md](implementation-plan.md) sections 2 and 14 for the
rationale behind each dependency.

## Pinned versions

| Component | Pin | Recorded in | Why this pin |
|---|---|---|---|
| Godot | `4.4.stable.mono.official.4c311cbee` | [`godot-version.txt`](../godot-version.txt) | Exact stable 4.4 build installed on the dev host (`/Applications/Godot_mono.app`). Mono build supersets standard; this project uses only GDScript + C++ GDExtension, so the same release's standard Linux build is used in CI. Never track `master` or an unreleased 4.5 API. |
| godot-cpp | tag `godot-4.4-stable`, commit `714c9e2c165db2dcb7e6ea57e62a04204d3cfbfa` | CMake dependency checkout (PR1 CMake work) and this table | GDExtension bindings must match the Godot minor exactly. Pin the tag *and* commit: tags can move, commits cannot. |
| Catch2 | `v3.7.1` | CMake test dependency (PR1 CMake work) and this table | Unit-test framework for C++20 `JC` libraries. v3 is the maintained line; header-only amalgam or `FetchContent` both work. |
| Jolt | `v5.7.0`, commit `cf16769bb0ede9c45d57d06068ff0689e9702f5c` | C++ physics dependency and this table | Chosen rigid-body substrate (plan 7.1). Keep this exact source pin available for the ordering/determinism patch reference until the integrated version is decided. |
| FFmpeg | `9.0.2` | installed dev-host tool; recorded here | Offline Bink decode and conversion to `.ogv`/WebM + WAV (plan 2.4). Not linked into the runtime. |
| CMake | `>= 3.25` (CI Ubuntu 24.04 ships 3.28; dev host 4.x) | `CMakeLists.txt`, `CMakePresets.json` | Preset schema v6, `FetchContent` overrides and `FILE_SET` support; nothing newer is required without agreement. |
| Ninja | any recent (1.11+) | developer/CI build tool | Fast, no generator noise; Makefiles also work. |
| C++ compiler | C++20: Apple Clang 15+, Clang 17+, GCC 13+ | `.clang-format` (`Standard: c++20`) | Plan 2.2 mandates C++20 for the GDExtension. |
| clang-format | 18 (reference version) | [`.clang-format`](../.clang-format) | Style output is version-sensitive; 18 is what Ubuntu 24.04 CI installs and what config keys here target. |
| clang-tidy | 18 (reference version) | [`.clang-tidy`](../.clang-tidy) | Local advisory tool only; `.clang-tidy` uses `ExcludeHeaderFilterRegex`, which needs 17+. |
| gdtoolkit (`gdlint`, `gdformat`) | `4.3.3` with `setuptools<81` | [`.gdlintrc`](../.gdlintrc), CI workflow | Lint/format GDScript against Godot conventions. `setuptools<81` is required because gdtoolkit 4.3.3 still imports `pkg_resources`, removed in setuptools 81. Optional locally. |
| Python | 3.11+ (dev host 3.15, CI 3.12) | `tools/*.py` | Tooling only, standard library only. Never part of the runtime. |

`godot-version.txt` holds exactly one line: the full version string printed by
`godot --version`, terminated by a single newline. `tools/check_hygiene.py`
rejects a malformed file.

## Verification commands

```sh
# Godot (macOS dev host)
/Applications/Godot_mono.app/Contents/MacOS/Godot --version
# expect: 4.4.stable.mono.official.4c311cbee
cat godot-version.txt

# FFmpeg
ffmpeg -version | head -n 1
# expect: ffmpeg version 9.0.2 ...

# CMake / Ninja
cmake --version | head -n 1
ninja --version

# Style tools (optional locally)
clang-format --version
gdlint --version
```

Dependency checkouts under `build/` are not tracked; the pinned tag/commit is
recorded in the CMake configuration and in this table. If a dependency is added
as a git submodule later, check it out at the exact commit above.

## Changing a pin

Bump one dependency per change, with its evidence:

1. Update the pin in the build wiring (`godot-version.txt`, CMake clone/FetchContent
   tag/commit) **and** the table above in the same change.
2. Update CI if the download URL, tool package or cache key changes.
3. Run the C++ build/CTest suite, the GDScript headless harness and
   `tools/check_style.sh` locally; paste the versions actually used into the
   change description.
4. Godot and godot-cpp versions move together. Jolt moves only with a physics
   determinism check (two identical runs, same fixed-step hash).

## Notes

- **Mono vs standard Godot.** The dev host runs the Mono build
  (`4.4.stable.mono.official.4c311cbee`). CI downloads the standard Linux
  `4.4-stable` build of the same release for headless GDScript tests because
  nothing in this project uses C#, and the standard archive avoids a .NET SDK
  install. Both are the same 4.4-stable engine for GDScript and GDExtension.
- **FFmpeg is a tool, not a library.** Converted FMV outputs go to ignored
  `build/import/` / `out/`; FFmpeg license and build configuration are recorded
  in generated video metadata by the offline converter (plan 2.4).
- **Original game data is not a dependency of this table.** It is external,
  untracked and optional (see [development.md](development.md)).
