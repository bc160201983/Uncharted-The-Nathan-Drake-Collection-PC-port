# Runtime

The runtime that runs the Uncharted executables on Windows (see the [main README](../README.md)).
It started from the gow3_pc project, whose names it keeps internally (`gow3-probe.exe`, `GOW3_*`
settings, `gow3_*` files).

| Path | Contents |
|---|---|
| `src/` | The C runtime: loader (`probe.c`) and the PS4 system libraries the games use: memory, threads, files, save data, audio (ATRAC9, MP3), pad, video decoding, services. |
| `gpu/` | The GPU library: the shadPS4 video core (command processor, shader recompiler, Vulkan renderer, buffer and texture caches) and `gpu/shim/` (window, settings, in-game menu, fibers, Videodec2, movie scaling). |
| `scripts/` | Preparation of a game executable (`prepare.py`, `link_modules.py`, `content_profile.py`) and the update view (`game_update.py`). |
| `tests/` | Unit tests of runtime and GPU parts (CMake targets, built on demand). |

Build: `./build.sh` from an MSYS2 CLANG64 shell (packages: [packaging/windows/README.md](packaging/windows/README.md)).
The result is `out/gow3-probe.exe`; `tools/probe_uncharted.py` starts it with a prepared game.

Useful settings (environment, for diagnostics; the launcher sets the usual ones):

| Variable | Effect |
|---|---|
| `GOW3_GPU_ID=<n>` | Vulkan device to use (index in the log's GPU list). |
| `GOW3_ASYNC_READBACK=1` | GPU readbacks without waiting for the frame (launcher: Faster GPU readbacks). |
| `GOW3_FRAME_STATS=1`, `GOW3_FAULT_STATS=1`, `GOW3_PERF_DIAG=1` | Frame, fault and wait statistics every 5 s in the log. |
| `GOW3_GPU_PROFILE=1` | GPU time per render pass (slows rendering). |
| `GOW3_FAULT_TRACE=1` | The first 64 access violations, written straight to the log. |
| `GOW3_DUMP_SHADERS=1` | Shader binaries, IR and SPIR-V to the shader dump folder. |
| `GOW3_GYRO=1` | Gyro aiming on a controller with a gyro sensor, only while aiming with a gun (holding the aim action: L2/LT by default or its binding in Controls); off by default and the launcher and in-game Controls tab have it too. Also `GOW3_GYRO_SENS` (0.25..5.0 = 25..500%; 100% is four times the controller's own turn, the old 400%), `GOW3_GYRO_VERTICAL` (0.25..3.0 = 25..300%), `GOW3_GYRO_INVERT=1`, `GOW3_GYRO_DEADZONE` (0..0.5236 rad/s = 0..30 deg/s, default 0.035), `GOW3_GYRO_SMOOTHING` (0..0.9 = 0..90%, default 0.2). |

Gyro aiming enables SDL3's gamepad gyro sensor only while `gyro` is on. A controller without a gyro
sensor (most Xbox pads) is unaffected: the log says `Runtime: gyro aiming: <controller> has no gyro
sensor; gyro has no effect`. If SDL cannot enable the sensor, the log says `Runtime: gyro aiming:
cannot enable the gyro sensor: <SDL error>` once and the controller's normal controls keep working.
