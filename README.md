# Uncharted: The Nathan Drake Collection — PC port

Run the PS4 version of **Uncharted: The Nathan Drake Collection** (CUSA02344: *Drake's Fortune*, *Among
Thieves* and *Drake's Deception*) natively on PC.

By **BilalReloaded** ([YouTube](https://www.youtube.com/@BilalReloaded/videos),
[GitHub](https://github.com/bc160201983)).

> **No game files are in this repository or its builds.** You need your own copy of the game.
> This project is not affiliated with Sony, Naughty Dog or Bluepoint Games.

## System requirements

This port requires:

- Windows 10 or 11 (64-bit);
- 4th generation Intel CPU from or newer, or any AMD Ryzen (the games need AVX, F16C, BMI1, MOVBE and LZCNT);
- GPU with **Vulkan 1.3** support and a current driver;
- 16GB RAM (at least 6GB free).

On a 4-6 core CPU also try **Multithreaded rendering** (per game) and keep **Frames queued at 1**.


## Playing

1. Download **Uncharted-windows.zip** from the latest release on the
   [Releases](../../releases) page (or a newer build from the
   [Actions](../../actions/workflows/build-windows.yml) tab, latest successful run → Artifacts),
   or build it yourself. Extract it anywhere.
2. Start **Uncharted Launcher.exe**. On the first Play, select your game folder: the dumped
   `CUSA02344` folder (the one holding `eboot.bin` and `sce_sys`, often called `uroot`).
3. **Recommended: update 1.02** (Bluepoint's stability, movie, audio and gameplay fixes). Extract
   the update next to the game folder, named like it plus `-patch` (for example `CUSA02344-patch`,
   with or without its `uroot` folder). The launcher's Advanced tab shows the version in use.
4. Pick a game and a preset, press **PLAY**. The first start of each game prepares files and
   compiles shaders: expect a slow first load and some stutter until the cache has filled.

**Updates**: the launcher checks the releases when it starts and shows
**UPDATE TO x.y.z** when there is a newer one.

**In game:** `Insert` or `LT + R3` opens the menu (display, upscaling/anti-aliasing, draw distance, frame rate,
overlay, controls). Both shortcuts can be changed in its Controls tab (any key; any one or two
controller buttons).

## Features

**Launcher** (`Uncharted Launcher.exe`)
- A card per game; settings are kept **per game**.
- Quality presets:

  | Preset | Output | Upscaling | Frame rate | For |
  |---|---|---|---|---|
  | iGPU | 1080p | FSR 1 Ultra Performance / Performance / Quality, chosen for the card | 30-60 | integrated graphics |
  | Low | 1080p | FSR 1 Performance (draws 960x540) | 60 | weak GPUs |
  | Medium | 1080p | Quality: draws 1280x720 | 60 | most PCs |
  | High | 1440p | Quality: draws 1712x960 | 60 | fast GPUs |
  | Ultra | 4K | Quality: draws 2560x1440 | up to 120 (experimental) | very fast GPUs |

  Every preset queues 1 frame. 2 frames queued is faster in heavy scenes, but GPU results
  reach the game a frame later: keep it at 1.

  **Medium, High and Ultra upscale instead of rendering at the output resolution natively.**
  They use DLSS on NVIDIA RTX cards, FSR 4.1.2 on Radeon RX 9000 cards, XeSS on discrete Intel Arc
  cards, bundled FSR 4.1.2 Lite where available, and FSR 3.1.6 otherwise (also if the preferred
  upscaler is unavailable). You can pick
  another upscaler or quality level in the Display tab; Low and the iGPU preset use FSR 1 for
  the oldest and weakest GPUs.

  **Low-end PCs and laptops:** keep **Idle game threads** (launcher, **Performance** tab) on
  **Sleep** (the default). With **Spin** the games' six job threads keep their cores busy while
  they wait for work, as on the PS4 where each has its own core; on a 4-6 core CPU that took
  nearly all of it (a 4-core test: 19-27 FPS on the title screen, 60 with Sleep). Also turn on **Multithreaded rendering** (per game) and keep **Frames queued at 1**. The PS4's
  GPU commands are otherwise processed on one CPU core, which limits slower CPUs; with this option
  the Vulkan command recording runs on a second core. On fast desktop CPUs it makes no difference.
  If a game hangs while loading, turn that option off again. With a weak GPU also pick the **Low**
  preset (FSR 1 Performance at 1080p); integrated GPUs: the **iGPU** preset picks FSR 1
  Ultra Performance, Performance or Quality for the card.

- **Display:** windowed, borderless or exclusive fullscreen; resolution 540p, 720p, 900p, 1080p,
  1440p, 1620p or 4K; aspect ratio 16:10, 16:9, 21:9, 32:9;
- **Upscaling** picker with Off, FSR 1, FSR 3.1.6, FSR 4.1.2, FSR 4.1.2 Lite, the unofficial
  FSR 4.0 INT8 fallback, NVIDIA DLSS, Intel XeSS or DittoSR and the quality preset directly below it
  (FSR ships with the package; DLSS and XeSS runtimes are downloaded by the launcher). The
  picker shows installed runtime versions (e.g. DLSS 4.5 (310.9.16), XeSS 3.0.2) and hides
  providers the detected GPU cannot run. With DLSS selected, a DLSS preset selector offers
  Default, legacy CNN presets E/F and Transformer presets J/K/L/M.
- A separate **FSR 1 for movies** switch
- **HDR10 output**: RenoDX-style scene tone mapping (Peak brightness, Paper white, Game brightness, UI brightness and tone mapper)
  with Rec.2020 PQ HDR metadata. Pre-rendered cutscene movies (SDR video) get RenoDX's video
   AutoHDR automatically: BT.2446a inverse tone mapping with SDR video white at 500 nits, capped
   at Peak brightness;
- **Performance:** frame rate limit 30 / 40 / 45 / 50 / 55 / 60 / 75 / 90 / 100 / 120 (60 is the
  PS4's; above 60 is experimental, and faster than 120 breaks the games' movement, so it is not
  offered
- **Keyboard and mouse:** mouse look (sensitivity, invert Y), right mouse aim, left mouse fire, WASD,
  and every action remappable per game in the **Controls** tab (two bindings per action, keys or
  mouse buttons). Controllers (DualSense, DualShock 4, Xbox) work at the same time.
- **Gyro aiming**: tilt the controller to aim, only while aiming with a gun;
- **Language** (Advanced tab): any of the 22 languages the games have text for; each game's main
  menu then offers it next to English (Square). Voices: the languages in your copy of the game.
- **Unlock all chapters** (Advanced tab, off by default): every chapter and the Brutal difficulty
  from the start in all three games; saves are untouched.
- **Game update 1.02** is used automatically when it sits next to the game folder.
- Log and save folders, desktop shortcut, shader cache reset etc.

**Under the hood**
- Native execution of the three game executables; the Collection's game switching (LoadExec).
- shadPS4-derived Vulkan renderer with a persistent shader/pipeline cache, asynchronous shader
  compilation, and fixes for this game: GPU-written constants synced back to the CPU, MUBUF
  ADDR64 loads (character shadows), direct memory access for the tiled lighting, depth/stencil
  aliasing, CPU writes next to GPU data without stalls, GPU ray-cast results returned to the game
  (Drake's Fortune's bullet impacts, blood and decals), tolerant handling of garbage descriptors.
- Render resolution patch: the games' display settings and memory map are rewritten for the chosen
  resolution; cutscene movies are scaled to it and their conversion shader adjusted.
- FFmpeg-based video decoding (Videodec2), ATRAC9 audio (LibAtrac9), SDL3 window and controllers.

## Known issues

## Known Issues

- **Uncharted 2, chapter 22: the graphics card stops** (#373, #106) is still being looked at. Please attach `boot.log` with the breadcrumbs on and a save from just before it.
- **Movie cutscenes freezing while the sound continues** (#226, #262, #270, #177) is not confirmed fixed yet. Attach the `hang-*.txt` report written next to `boot.log` if it happens.
- **Uncharted 3, chapter 8 "The Citadel": crash** (#247, #296 and others).
- **Uncharted 3 reflections** are broken.
- **Uncharted 2 framerate and death issues** (#379, #394, #415)
- **Startup logos** (#55) - cannot find any quick way to restore them.
- **Inability to import PS4 save files** (#370)
- **NVIDIA "device lost" after some time in Uncharted 2/3** (#316, #314, #76, #224, #249): The new patches may help, but please attach `boot.log` with breadcrumbs if it still happens.
- **Drake's Fortune renders at most 2880×1620** (upscaled to the chosen output above that). Frame rates above 120 are not offered because the games' movement breaks. Multithreaded rendering remains experimental; keep Frames queued at 1.
- **Uncharted 1 and 3 has had less play testing than 2.** Please report crashes with the log from **Advanced → Open log folder**.
- **Uncharted 2's black screen-wipe into a loading screen can show an uneven diagonal edge** at 16:10 and ultrawide. One wipe band is being fitted with the HUD while its pair is not; the exact draw still needs a runtime trace before fixing it safely. Cosmetic only.
- **Slower CPUs:** the PS4's GPU commands are processed on one CPU core (3,000-5,600 draws per frame
  in the heaviest scenes); on older CPUs those scenes can drop below 60 FPS.
- **Recording with OBS Game Capture:** if OBS keeps losing and re-hooking the game, the game's
  memory use grows (each hook creates DirectX devices in the game). With an NVIDIA card set
  NVIDIA Control Panel -> Manage 3D settings -> Program settings -> Uncharted.exe ->
  **Vulkan/OpenGL present method: Prefer native**, or use OBS **Window Capture**.
- **Frames queued 2** is faster in heavy scenes, but GPU results reach the game a frame later
  (Uncharted 2's NPCs float, Nate's feet sink into the floor): keep it at 1 (every preset does).
- Frame rates above 120 are not offered: the games' movement breaks (Drake's Fortune at 160 FPS
  dropped Nate through the world).

## Building

GitHub Actions builds every push to `main` ([build-windows.yml](.github/workflows/build-windows.yml)).
To build locally, from an MSYS2 **CLANG64** shell:

```bash
pacman -S --needed git patch \
  mingw-w64-clang-x86_64-{toolchain,cmake,ninja,pkgconf,python} \
  mingw-w64-clang-x86_64-{vulkan-headers,vulkan-loader,vulkan-memory-allocator,glslang} \
  mingw-w64-clang-x86_64-{sdl3,fmt,boost,robin-map,xxhash,ffmpeg,zydis} \
  mingw-w64-clang-x86_64-{spirv-tools,spirv-headers,spirv-cross}
git clone --recursive https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port.git
cd Uncharted-The-Nathan-Drake-Collection-PC-port
gow3_pc/build.sh                 # the runtime: gow3_pc/out/gow3-probe.exe
tools/package_windows.sh         # dist/Uncharted-windows(.zip); needs a Windows Python 3.10+
                                 # with Pillow (PYTHON_HOME)
```

Rebuilding replaces the program files in `dist/Uncharted-windows`; the player's saves, settings,
logs, caches and vendor DLL state under `dist/Uncharted-windows/analysis/` are kept. The zip
never contains them.

To run from the source tree: `Start-Uncharted.cmd` (launcher), or
`python tools/probe_uncharted.py --boot --seconds 0 --game <game folder>`.

## Repository layout

| Path | Contents |
|---|---|
| `launcher/` | The Uncharted launcher (Tkinter + Pillow). |
| `tools/probe_uncharted.py` | Prepares a game executable (patches, render resolution, update) and starts the runtime. |
| `tools/package_windows.sh` | Builds the Windows package; `tools/windows_starter/` its `.exe`. |
| `tools/release.sh`, `tools/release-notes/` | Publishes a release (see above). |
| `gow3_pc/` | The runtime: C runtime (`src/`), GPU library (`gpu/`: shadPS4 video core and shims), preparation scripts (`scripts/`). |
| `analysis/` | Compatibility notes (`STATUS.md`) and the plan (`PLAN.md`). |

## Credits and licenses

### Credits

- **Uncharted port, launcher and original game fixes: BilalReloaded**
  ([YouTube](https://www.youtube.com/@BilalReloaded/videos),
  [GitHub](https://github.com/bc160201983)), 2026. The fixes and their dates are listed in
  [CHANGELOG.md](CHANGELOG.md); the commit history shows each change.
- **moistman7** — HDR10 output, Uncharted 2 scene HDR, ultrawide movie/reflection fixes and DLSS
  display-change fixes ([PR #156](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/156)).
- **Ferosnow95 and Ali** — Uncharted 3 ultrawide HUD placement, reticles and pickup rings, light
  shafts and lamp cones past 16:9, and per-game HUD options
  ([PR #423](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/423),
  [PR #424](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/424)).
- **thfrench** — optional portable `launcher.json` in `analysis/uncharted-user`
  ([PR #443](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/443)).
- **SandeMC (GillianMC)** — unified upscaling/AA UI, Intel XeSS, Frame Generation, Reflex and
  Anti-Lag, movie FSR 1, 16:10 HUD fitting, controller gyro aiming, launcher-managed vendor DLLs,
  package data preservation, the 0.9.0 hardening work and release preparation
  ([PR #444](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/444),
  [PR #445](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/445),
  [PR #447](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/447),
  [PR #448](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/448),
  [PR #449](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/449),
  [PR #450](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/450),
  [PR #451](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/451),
  [PR #452](https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port/pull/452)).
- **Ender Arrieta** — parallel shader warm-up, automatic low-VRAM mode, `Start-Uncharted.cmd`
  fixes, update-folder handling, clean Stop and removal of stale views.
- **Mevlock** — ported Vulkan, shader-recompiler, texture-cache, runtime, audio and threading
  fixes (tiled-light and SSAO correctness, resource lifetimes, guest memory, registration races,
  shader correctness and more).
- **Supermedo** — ported shader and runtime fixes (64-bit shader operations, EXEC divergence,
  V_MOVREL tiling, texture tracking, PS4 floating-point state and more).
- **Guistevan and Caio Magalhaes (ravencaio)** — the ambient-occlusion center-texel fix for RTX
  stripes ([TLOU PR #232](https://github.com/ravencaio/tlou-remastered-pc/pull/232), integrated
  by Caio/ravencaio).
- **abdullaho21** — Gravity Rush port fixes: FSR 4.1.1 resource waits, draw and shader-module
  cleanup, readback protection, worker vertex-fault recovery and runtime audio/thread races.
- **afkarxyz** — PistonPort fixes: safer file reads during GPU texture tracking and HTILE
  stencil clear handling.
- **Aedan Lawrence** — TLOU Remastered fixes adapted here: edge-flicker padding, live TAA switch
  stability and single-queue copy-queue support.
- **Felipe Prado, Chris Chreece, johulk, BeneausVillach, sourama, Jgamrot, Mahdi Akbari Zarkesh,
  Devran Cosmo Uenal, marks-jhojan** and the other
  [shadPS4](https://github.com/shadps4-emu/shadPS4) and community contributors — upstream
  texture-cache, memory, GPU, shader and portability fixes, with individual authors and PRs in
  the commit history and [CHANGELOG.md](CHANGELOG.md).

### Licenses

- **License of the port:** GNU GPL v2 or later (see `gow3_pc/LICENSE` and `LICENSE.txt`). The
  Windows package carries `LICENSE.txt` and a `licenses/` folder with the license texts of every
  bundled component. `licenses/THIRD-PARTY.txt` lists each bundled MSYS2 DLL by package name,
  version, license and source URL; it is regenerated when the package is built.
- **Runtime foundations:** the runtime started from the
  [gow3_pc](https://github.com/FelipePrado0/gow3_pc) project (whose internal names, such as
  `GOW3_*` settings, it keeps) and the
  [shadPS4](https://github.com/shadps4-emu/shadPS4) video core. Temporal anti-aliasing for
  Uncharted takes the camera from the games' motion-blur velocity pass after
  [Supermedo's Uncharted port](https://github.com/Supermedo/uncharted_pc) (GPL v2).
- **NVIDIA DLSS, DLAA, DLSS Frame Generation and Reflex:** DLAA, DLSS and DLSS Frame Generation
  use NVIDIA DLSS technology; NVIDIA, RTX and DLSS are trademarks of NVIDIA Corporation. The
  port's `gow3_dlss.dll` bridge is adapted from
  [IFreemz/shadPS4-Bloodborne-DLSS-FSR](https://github.com/IFreemz/shadPS4-Bloodborne-DLSS-FSR)
  (MIT) and its notice is in `licenses/gow3-dlss-bridge/`. NVIDIA's DLSS SDK license is in
  `licenses/nvidia-dlss/`. NVIDIA vendor DLLs (`nvngx_dlss.dll`, `nvngx_dlssg.dll` and
  Streamline's `sl.*.dll`) are **not bundled**; the launcher downloads official NVIDIA files
  into your installation with the launcher's `vendor_dlls.json` pins and checks.
- **AMD FSR and FidelityFX:** FSR 1, FSR 3.1.6, FSR 4.1.2, FSR 4.1.2 Lite, FSR Frame Generation
  3.1.6 / 4.0.2 and
  Anti-Lag support uses AMD FidelityFX technology; AMD and FidelityFX are trademarks of Advanced
  Micro Devices, Inc. AMD's official FidelityFX SDK v2.4.0 signed Vulkan providers are bundled
  under the FidelityFX SDK license (`licenses/ffx_api/`). The portable FSR-Vulkan provider is
  based on Q2RTX's FSR Vulkan work and AMD's MIT-licensed FidelityFX SDK sources; notices are in
  `licenses/fsr-vulkan/`. The unofficial FSR 4.0 INT8 (unofficial) fallback uses the v07 model assets as
  built by [Q2RTX](https://github.com/FireBurn/Q2RTX) from AMD's MIT-licensed FidelityFX source,
  with the notice in `licenses/fsr4/`. No FSR component is a launcher download.
- **DittoSR:** lightweight FFX Vulkan upscaler by [Vancete](https://github.com/Vancete/DittoSR),
  MIT licensed. Its license, third-party notices and included third-party licenses are in
  `licenses/dittosr/`.
- **Intel XeSS:** XeSS Super Resolution uses Intel XeSS technology; Intel, Intel Arc and XeSS
  are trademarks of Intel Corporation. The optional official `libxess.dll` is **not bundled**;
  the launcher can download and update it from Intel's official XeSS SDK releases. The
  integration notice is in `licenses/xess/`, and installed Intel DLLs remain under Intel's
  license.
- **RenoDX HDR:** the HDR tone-mapping shaders include code from
  [clshortfuse/renodx](https://github.com/clshortfuse/renodx) at commit
  `b6b32f47789ff9d0e640a0e0db6c9421b5397f34` under the MIT license; see
  `licenses/renodx/LICENSE` and `licenses/renodx/SOURCE.txt`.
- **Other bundled third-party code:** FSR-Vulkan, AMD FidelityFX notices, FFmpeg, SDL3, imgui,
  magic_enum, miniz, Xbyak, half, sirit, LibAtrac9, DejaVu fonts, GCN headers, liborbispkg,
  Python and Pillow. Their license files are in `licenses/` (and `python/LICENSE.txt` for
  Python). The liborbispkg/PkgTool source notice is in `licenses/liborbispkg/`.

### Reusing this work

You are welcome to use these fixes in your own port. The GPL asks that you keep the copyright and
license notices and publish your source code under the same license when you distribute your
build. Beyond that, a request: **credit this project and link back to it**
(`https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port`, by BilalReloaded) in your README or release
notes, so people can find where a fix came from.
