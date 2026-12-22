# Native policy register

Closure record for the `native_policy.values` gap (W14.5, see
`docs/playability-plan.md` §7 item 10 and `docs/known-gaps-closed.txt`).

A value is **native policy** when the shipped data carries no usable decoded
source for it. This register is the single index of those values: where each
one lives, what it is set to, why it is native rather than decoded, and what
evidence would promote it to decoded. A value never leaves this register by
being renamed "decoded": promotion needs a cited decoding source and a
round-trip test through the shipped files.

Other `native` labels elsewhere in the source (camera clamps, capsule
thresholds, input quantization, pause/clock policy) stay documented at their
own declaration sites; this register covers the values named by the gap.

| # | value | site | current value | why native | what would decode it |
|---|---|---|---|---|---|
| 1 | FMV container / codec | `tools/convert_fmv.py` (docstring: "container/codec choices, bitrate and hash scheme are NATIVE tooling policy") | Theora `.ogv` via FFmpeg `libtheora` when the encoder exists (preferred), else VP8 `.webm` via `libvpx`; `--frames` writes the codec-free `frames/%05d.jpg` sequence (W14.24) | Shipped video is Bink `.bik`, a codec Godot does not decode; frame size/count, authored fps and the audio-track list are the decoded facts | A Bink playback path, or an engine video backend for a decoded container |
| 2 | FMV video bitrate | `tools/convert_fmv.py` `--video-bitrate` (default 1500 kbit/s) | 1500 | No decoded bitrate exists for a re-encode into a different codec | Not decodable; tooling policy only |
| 3 | FMV manifest hash scheme | `tools/convert_fmv.py`, `src/assets/fmv_manifest.cpp` | content hash + manifest schema version + FFmpeg toolchain version | Cache invalidation key, not a shipped fact | Not decodable; tooling policy only |
| 4 | Capture warm-up frames | `tools/capture_frame4230.gd` `--frame4230-warmup` (default 8) | 8 rendered frames before the capture | Presentation capture harness constant; the oracle camera is decoded, the warm-up is not | A decoded frame-capture schedule (none exists) |
| 5 | LOD distances | `godot/scripts/prop_batch_layer.gd` `NATIVE_LOD_NEAR_METERS` / `NATIVE_LOD_FAR_METERS` | 256 m / 1024 m | `.lod` lists mesh paths plus an optional trailing float whose semantics are unknown; the runtime screen-pixel thresholds are computed, not read from that float (`docs/decoding-reference.md` §2.3) | The guest LOD selection formula or the meaning of the `.lod` float |
| 6 | Jolt clutch floor | `src/physics/jc_physics_world.hpp` (`max(derived, 100)`; torque cap and lock-up off) | strength 100, `mMaxClutchTorque = 0`, `mClutchLockSlipOmega = 0` | Five derived Havok forms failed (viscous stall, cap overshoot 32–36 s, saturated grade stall, implicit and locked wedges); `docs/decoding-reference.md` §7.12 says reopen only with new evidence | Havok lock evidence or a torque trace |
| 7 | Engine inertia and damping | `docs/decoding-reference.md` §7.12 ("Engine inertia 0.5 and damping 0.2 are Jolt defaults, not authored") | 0.5 / 0.2 | The authored engine `0x28` record carries no inertia/damping field | Authored inertia bytes in the engine record, if a variant carries them |
| 8 | Gravity-compensation clamp | `src/physics/jc_physics_world.hpp` (springs scaled by `max(1, abs(g)/9.81)` clamped `[1, 3]`) | `[1, 3]` | Scene gravity is 22; the clamp compensates an arcade gravity mismatch, not a Havok unit claim | Havok spring-unit evidence under scene gravity 22 |
| 9 | Motion-type byte mapping | `src/physics/pfx_shape_mapping.hpp` (`kPfxMotionTypeDynamic = 4`, `kPfxMotionTypeStatic = 7`, `jc_pfx_motion_kind`) | 4 dynamic, 7 static; every other byte unmapped | Only bytes 4 and 7 have a decoded consumer; the remaining values are unmapped and reported by name | A consumer trace for the other motion-type bytes |
| 10 | Ragdoll mass / damping / friction / restitution | `src/physics/ragdoll.hpp`, `src/physics/ragdoll.cpp` (11-part / 10-joint Jolt model) | labelled defaults | Shipped assets contain no ragdoll constraint set (`docs/decoding-reference.md` §7.10); construction is runtime policy | A shipped constraint set or decoded ragdoll runtime constants |
| 11 | Vehicle struct defaults | `src/extension/physics_bridge.hpp` (`add_vehicle`, `JCPhysicsVehicleDesc` defaults for missing keys) | struct defaults | Absent authored fields have no byte to read; present keys with a wrong type are rejected, never coerced | Authored defaults for the absent fields (documented absent) |
| 12 | Sky / atmosphere constants | `src/extension/terrain_material_plan.cpp` `jc_sky_atmosphere_constants` (`docs/decoding-reference.md` §5.10) | sun direction/intensity, zenith/horizon/ground/sky ambient, sun colour | No shipped day/weather/time-of-day table exists | A shipped weather/time-of-day table |

Status: closed by recorded decision. The values stay labelled `native` at
their sites and in every report; none is promoted to `decoded`.
