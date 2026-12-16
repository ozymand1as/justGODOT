# justGODOT

A Godot-based, native-asset Just Cause runner. The goal is to load the original PC game files and run their world, missions, physics, animation, audio and presentation inside Godot — not to write another game engine, and not to re-author the game.

This repository currently contains the implementation plan and the reverse-engineering reference needed to start it. No runner code or original game assets are included yet.

## Documents

- [Implementation plan](docs/implementation-plan.md) — architecture, Godot conventions, import/runtime pipeline, milestones, acceptance, performance and testing.
- [Asset decoding reference](docs/decoding-reference.md) — models, physics, textures and supporting formats recovered by the `jcause` / `jcause-rework` worklogs, with current corrections and unresolved items.

Read the implementation plan first. Keep the decoding reference open while implementing each importer; do not replace its field-level rules with guesses from memory.

## Direction and constraints

- **Godot 4.x**, with an exact stable version pinned when the project is bootstrapped. Use Godot resources, scenes, `ArrayMesh`, `Animation`, `Skeleton3D`, `MultiMesh`, `Control`, `SubViewport`, `AnimationTree`, `WorkerThreadPool` and engine audio/video support before adding custom infrastructure.
- **Readable and refactorable first.** Small importers, typed intermediate data, independent runtime services and deterministic tests. No monolithic `viewer_main.cpp` and no global God object.
- **One shared parser library** for editor import and runtime streaming. The editor must not become a second, subtly different asset implementation.
- **Use existing open software.** FFmpeg performs offline Bink decode. Godot plays the resulting standard video/audio. Jolt handles the physics substrate, with a separate exact-behavior layer where stock APIs are insufficient. Existing original parsers are evidence, not code to copy wholesale.
- **Original behavior before approximation.** Every fallback is labelled, optional until accepted, and covered by A/B tests. No silent fitted constants, road art, physics parameters or mission shortcuts.
- **Original assets stay external and untracked.** `game/`, `out/`, captures, dumps, converted videos, binaries and import caches are not committed. A manifest points to the user's original installation.
- **Determinism is a release blocker.** Fixed-step mission/gameplay simulation, stable identities, explicit RNG state, stable physics ordering, versioned saves and reproducible asset hashes. No failure is hidden by rerunning a test.

## Reference baseline: the full game already runs

The original `jcause` tree is not an unfinished prototype. Before any remaster/rework work, the **full retail game was technically playable** through the original engine code on two paths:

- the **software oracle** (AOT/JIT emulation + Win32/D3D9 shims), and
- the **native runner** (`native_image_n3`, whole-image static recompilation of `JustCause.exe` to arm64 plus the same platform shims).

Both paths run the original engine, original assets, original mission scripts and original saves. The original baseline includes frontend, intro, freefall, landing, on-foot combat, vehicles, audio, Bink FMV, long free traversal and non-A1M1 mission progress (for example Los Miraoles objectives). Later `jcause-rework` A1M1 milestones are additional evidence on a separate native viewer, not the first playability.

Important caveats, kept in [the plan's baseline section](docs/implementation-plan.md#17-reference-baseline-the-original-paths-already-run-the-full-game):

- The inspected documents prove **full-engine/content operability**, not a completed 21-mission campaign, all 123 activities or a final credits run.
- Original saves (`JCSaves.sav`) are a different format from any remaster save.
- The original baseline is the behavioral reference. A Godot reimplementation inherits its *evidence*, not its *code* or its *parity claims*.

This baseline is why the plan prefers original engine data and semantics over newly authored mission systems: the original content already runs; the Godot project's job is to reproduce that behavior on a modern engine.

## Initial implementation order

1. Repository/toolchain and original-installation manifest.
2. Archive + Raw Property readers, hash-only corpus tests.
3. Texture and model import into Godot resources.
4. Terrain/world scenes and first A1M1 beach frame.
5. Character/animation, mission VM and A1M1 playable slice.
6. Physics/vehicles/water/ragdolls and checkpoint continuation.
7. Audio/video/HUD parity work.
8. Remaining missions, performance and broader acceptance.

Each milestone has explicit evidence requirements in the plan. A rendering milestone is not accepted merely because an image appears; a gameplay milestone is not accepted merely because a route reaches its end once.

## Development

Build, test, fixture and style instructions are in [docs/development.md](docs/development.md). Pinned tool versions and commits are in [docs/toolchain.md](docs/toolchain.md).

Quick start on the macOS dev host (Linux and CI equivalents are in the guide):

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
python3 tools/stage_extension.py
/Applications/Godot_mono.app/Contents/MacOS/Godot --headless --path godot --script res://tests/run_tests.gd
tools/check_style.sh
```

No original Just Cause installation is needed for the base build, tests or CI. Original game files are never committed; optional corpus tests are enabled by setting `JC_GAME_ROOT` to your installation.
