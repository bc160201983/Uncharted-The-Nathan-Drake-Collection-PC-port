Uncharted: The Nathan Drake Collection - PC port
================================================
By BilalReloaded - https://github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port

Requirements
- Windows 10 or 11, 64-bit.
- A GPU with Vulkan 1.3 support and an up-to-date driver (NVIDIA, AMD or Intel).
- Your own copy of the game: the CUSA02344 folder with eboot.bin and sce_sys
  (the same files for all three games). No game files are included here.

How to play
1. Extract this whole folder anywhere (keep everything together).
2. Start "Uncharted Launcher.exe".
3. On first Play, select your game folder (CUSA02344). The launcher remembers it.
   Recommended: the 1.02 update (stability and visual fixes). Extract it next to the game folder,
   named like it plus "-patch" (e.g. CUSA02344-patch, with or without its uroot folder). The
   launcher shows the version it uses under Advanced.
4. Pick a game card and a preset, then press PLAY.
   iGPU: 1080p via FSR 1 Ultra Performance, Performance or Quality, chosen for the card
        (30-60 FPS integrated graphics).
   Low: 1080p output from 960x540 with FSR 1 Performance, 60 FPS (weak GPUs).
   Medium: 1080p output from 1280x720 with Quality temporal upscaling, 60 FPS (most PCs).
   High: 1440p output from 1712x960 with Quality temporal upscaling, 60 FPS (fast GPUs).
   Ultra: 4K output from 2560x1440 with Quality temporal upscaling, up to 120 FPS
        (very fast GPUs; Uncharted 1 draws at most 1620p and scales up).
   Medium, High and Ultra use DLSS on RTX, FSR 4.1.2 on Radeon RX 9000, XeSS on discrete
   Intel Arc, bundled FSR 4.1.2 Lite where available, and FSR 3.1.6 otherwise or as a
   fallback. You can change the upscaler or
   quality in the Display tab.
   In game, Insert or LT + R3 opens the menu (display, anti-aliasing, frame rate, overlay,
   controls); both shortcuts can be changed in its Controls tab.
5. Keyboard and mouse work out of the box (WASD move, mouse look, right mouse aim, left mouse
   fire, Space jump, Left Ctrl cover, F melee, R reload). Change them per game in the launcher's
   CONTROLS tab. Alt+Tab or Insert frees the mouse.

Notes
- Upscaler DLLs: the package ships the port's DLSS bridge (gow3_dlss.dll) but not NVIDIA's
  vendor DLLs. When DLSS/DLAA or DLSS Frame Generation is selected, the launcher checks the
  installed nvngx_dlss.dll and nvngx_dlssg.dll; if they are missing or out of date it shows a
  single warning in the footer with an Update/Download button. The automatic startup check
  only checks the DLL role(s) the selected setting needs: NVIDIA DLSS/Frame Generation when
  DLSS or DLSS Frame Generation is selected, Intel XeSS when XeSS is selected, and nothing
  for Off/FSR selections. Advanced -> Upscaler DLLs has one Check for DLL updates button and
  one short status line; a manual check covers every DLL this build can load (NVIDIA DLSS/
  Frame Generation and Intel XeSS). The DLLs come from NVIDIA's official DLSS SDK files on
  GitHub, are size/SHA-256 verified when published, and are replaced atomically with rollback.
  No download or online check is required to open the launcher; it falls back to the
  built-in catalog, and failures are reported. Close the game while updating.
  AMD FSR is bundled: official FidelityFX SDK v2.4.0 Vulkan providers for FSR 3.1.6 / 4.1.2 /
  4.1.2 Lite and Frame Generation 3.1.6 / 4.0.2, plus the unofficial FSR 4.0 INT8 fallback
  model and the optional MIT-licensed DittoSR 0.7.1 Vulkan upscaler. Only NVIDIA DLSS and
  Intel XeSS runtimes are launcher downloads. On a game's first
  start the launcher offers to download the best DLSS/XeSS runtime for the detected GPU and
  selects it with the Native AA preset before the game starts; a selected vendor runtime that
  is missing or out of date is also offered for download.
  Intel XeSS Super Resolution is loaded from libxess.dll (official Intel XeSS SDK 2.x/3.x):
  the launcher downloads/updates the default libxess.dll from Intel's official release and shows
  a missing/outdated warning when XeSS is selected. Its installed version is shown in the
  Upscaling selector (for example "XeSS 3.0.2"). This build does not use NVIDIA Streamline (sl.*).
  The footer warning or Advanced -> Upscaler DLLs shows the check status.
- The first start of each game prepares files and compiles shaders: expect a slow first load
  and some stutter until the shader cache has filled.
- Settings are kept per game. Saves and logs are kept in analysis\ next to the launcher.
- Logs for troubleshooting: Advanced tab -> Open log folder (boot.log).
- Render resolutions above 1080p are new: if a game crashes there, choose Medium (1080p).
- Low-end PCs and laptops: keep Idle game threads (Performance tab) on Sleep (the default): with
  Spin the games' six job threads keep their cores busy while waiting for work and take a 4-6
  core CPU. Also turn on Multithreaded rendering (per game) and
  keep Frames queued at 1. The GPU commands then use a second CPU core; on fast desktop CPUs it makes
  no difference. With a weak GPU also pick the Low preset. If a game hangs while loading, turn it
  off again. (Experimental: with 2 frames queued Uncharted 2 can crash.)
- Changes: CHANGELOG.md.

System requirements and the lowest PC that plays
- Windows 10 or 11 (64-bit); Intel 4th-generation Core (Haswell) or newer, or any AMD Ryzen;
  a GPU with Vulkan 1.3 and a current driver; about 6 GB of free RAM (16 GB in the PC).
- Weakest GPU tested: the integrated AMD Radeon graphics of a Ryzen 7000/9000 CPU. 720p:
  Uncharted 3 27-39 FPS, Uncharted 2 27, Drake's Fortune 24; 540p: Uncharted 3 33 FPS.
  Use the Low preset, 540p or 720p with FSR 1, anti-aliasing off.
- 4 CPU cores: 60 FPS in Drake's Fortune and Uncharted 3 with Idle game threads: Sleep.
- Players report: Core i5-10400F + RTX 3050 6 GB plays Uncharted 2 and 3.

Known issues
- The heaviest Uncharted 2 scenes run at about 50 FPS at any resolution (the PS4's GPU commands
  are processed on one CPU core). Lighter scenes reach 60.
- Frames queued 2 is faster in heavy scenes, but GPU results reach the game a frame later
  (Uncharted 2's NPCs float, Nate's feet sink into the floor): keep it at 1.
- Multithreaded rendering is experimental (see the low-end tip above): keep Frames queued at 1
  with it.
- Recording with OBS Game Capture: if OBS keeps losing and re-hooking the game, the game's memory
  use grows. With an NVIDIA card set NVIDIA Control Panel -> Manage 3D settings -> Program settings
  -> Uncharted.exe -> Vulkan/OpenGL present method: Prefer native, or use OBS Window Capture.
- Uncharted 1 renders at most 2880x1620 and upscales to 4K (turn on FSR 1).
- Frame rates above 120 are not offered: the games' movement breaks.
- Frame Generation is experimental and off by default: it generates in-between frames from
  the final HDR/SDR picture, depth and camera motion. Clean-scene HUDless capture and HUD/menu
  recomposition keep the UI out of the interpolation, and cutscene movies never generate
  frames. The launcher and in-game Image tab choose Off, NVIDIA DLSS, AMD FSR 3.1.6,
  AMD FSR 4.0.2
  and a separate multiplier (2x-8x; clamped to what the selected provider supports).
  * NVIDIA DLSS Frame Generation needs an RTX 40/50 GPU and works with any upscaler/AA
    choice, including Off (where the existing TAA temporal path supplies the inputs).
    2x is available on RTX 40/50 and higher multipliers need an RTX 50-series GPU
    (Multi Frame Generation) as supported by the driver (or a runtime mod).
  * AMD FSR Frame Generation uses the bundled official FidelityFX SDK v2.4.0 Vulkan providers
    (3.1.6, or selectable 4.0.2 where offered for the GPU; 2x only: one generated frame per
    rendered frame). It works with any temporal upscaler/AA or Off (using TAA for the temporal
    inputs when needed) on Vulkan GPUs supporting the provider. SDR and HDR10 output are
    supported.
  The port enables NVIDIA Reflex low latency (VK_NV_low_latency2) when the driver offers it,
  paces generated frames between rendered frames, and leaves VSync available while Frame
  Generation is on (VSync can be chosen on or off). While a Frame Generation provider is
  selected, NVIDIA Reflex is forced on and its control is locked; turn Frame Generation off
  to toggle Reflex. Reflex low latency can also be enabled or disabled on its own in the
  launcher and in-game Image tab for regular non-Frame-Generation play.
- Latency: one row in the launcher and in-game Image tab shows the GPU vendor's API only:
  NVIDIA cards offer NVIDIA Reflex (VK_NV_low_latency2), AMD cards offer AMD Anti-Lag
  (VK_AMD_anti_lag, off by default, when the driver exposes the extension and its antiLag
  feature). Frame Generation forces Reflex on automatically when available.
- Upscaling: the launcher and in-game Image tab have one Upscaling picker (Off, FSR 1,
  FSR 3.1.6, FSR 4.1.2, FSR 4.1.2 Lite, unofficial FSR 4.0 INT8, DLSS, XeSS, DittoSR), with the
  Quality preset directly below it. FSR ships with the package; DLSS and XeSS runtimes are
  downloaded by the launcher. The picker shows the installed runtime versions (for example
  `DLSS 4.5 (310.9.16)`, `XeSS 3.0.2`) and hides choices the detected GPU cannot run. When
  DLSS is selected, a DLSS preset selector offers Default, legacy CNN presets E/F and
  Transformer presets J/K/L/M.
  The launcher writes its Quality preset to the runtime `preset` setting; for SDR and HDR
  temporal upscalers the in-game Image tab changes the scene render resolution live at frame
  boundaries and the GUI stays synced with the launcher. In HDR the live scene proxies also
  drive the HDR10 tone/scene shadows, upscale and float HUD chain. FSR 1's preset applies at
  launch; Off/FSR 1/TAA under HDR keep the fixed composite path.
  A separate Anti-aliasing picker (Off/TAA) is enabled only with Off/FSR 1. Temporal
  upscalers include their own anti-aliasing (DLSS at Native AA quality is DLAA) and force
  TAA and game-native AA off. AA sharpening and RCAS are off/0 while DLSS 4.5 (DLSS SDK
  310.x) is selected. Intel XeSS Super Resolution uses the optional official libxess.dll
  (XeSS SDK 2.x/3.x). XeSS stays in the launcher and in-game picker before the runtime is
  installed; without libxess.dll the log reports why
  and the game falls back to FSR 3.1 at start.
  FSR 1 for movies (launcher Display and in-game Image tab, off by default; gow3.ini
  movie_fsr1=1 or GOW3_MOVIE_FSR1=1) runs a GPU FSR 1 pass on movie frames independently of
  the game's Upscaling picker. A movie frame already at window size is first reduced on the GPU
  to an effective source matching the native decoded movie picture (e.g. 2560x1600 -> 1920x1200
  with the fitted 1080p picture and bars kept), then EASU-upscaled to the window; a 4K
  presentation reduces to 1920x1080 first. Movie-only RCAS (Movie sharpening, on by default at
  75%, gow3.ini movie_rcas / movie_rcas_strength or GOW3_MOVIE_RCAS / GOW3_MOVIE_RCAS_STRENGTH)
  is separate from gameplay/final-image Sharpening and not disabled by DLSS 4.5. If the
  presented movie image is already smaller than the window, it is upscaled directly; the pass
  runs before HDR Movie AutoHDR, does nothing when off, and Frame Generation never generates
  movie frames. Embedded subtitles/UI in the movie frame are resampled with it. FSR 1 is an
  edge-directed upscale/sharpen and cannot restore detail lost to a low-bitrate source.
  GOW3_XESS=0 disables XeSS; GOW3_XESS_DLL=<file> overrides the selected runtime for a run.
- HDR10 output uses the RenoDX-style scene tone mapping (Peak brightness, Paper white,
  Game brightness and UI brightness; 203 nits is the BT.2408 HDR reference/paper white)
  with a selectable Tone mapper (RenoDX RenoDRT, ACES or Vanilla), and sends Rec.2020
  PQ HDR10 metadata to the display when VK_EXT_hdr_metadata is available. HDR can be
  toggled on and off live in the in-game Image tab (no restart): the SDR/HDR10 swapchain,
  HDR metadata, scene HDR chain and HUD switch at frame boundaries. It needs HDR turned
  on in Windows display settings and an HDR10 display; the display state is re-checked
  while the game runs and HDR10 falls back to SDR when it is not offered or refused.
  HDR also switches itself off (and saves that setting) when HDR10 is unavailable, rather
  than staying enabled; it does not turn itself back on automatically.
  Pre-rendered cutscene movies (SDR video) get RenoDX's video AutoHDR automatically while
  HDR10 output is on: BT.2446a inverse tone mapping in the final HDR10 encode with SDR
  video white at 500 nits, capped at Peak brightness; black stays black, and SDR output,
  non-movie frames, HUD brightness and the port's own overlay are unchanged. It applies
  while the movie decoder has produced a frame in the last 300 ms (a paused/held frame
  without decoding returns to the SDR mapping). **Movie AutoHDR** (`hdr_movie_autohdr`,
  default on) and **Movie brightness** (`hdr_movie_nits`, 100-4000, default 500; env
  `GOW3_HDR_MOVIE_AUTOHDR`, `GOW3_HDR_MOVIE_NITS`) are on the launcher HDR page and in the
  in-game Image tab.
- 16:10 displays: the games' 16:9 UI, HUD and title/menu screens are fitted to a centred
  16:9 area instead of being stretched vertically, while the 3D rendering fills 16:10
   and shows more above and below.

Credits
- Port, launcher and original game fixes: BilalReloaded.
- moistman7: HDR10 output, Uncharted 2 scene HDR, ultrawide movie/reflection fixes and DLSS
  display-change fixes (PR #156).
- Ferosnow95 and Ali: Uncharted 3 ultrawide HUD placement, reticles and pickup rings, light
  shafts and lamp cones past 16:9, and per-game HUD options (PR #423, PR #424).
- thfrench: optional portable launcher.json (PR #443).
- SandeMC (GillianMC): unified upscaling/AA UI, Intel XeSS, Frame Generation, Reflex and
  Anti-Lag, movie FSR 1, 16:10 HUD fitting, controller gyro aiming, launcher-managed vendor
  DLLs, package data preservation, the 0.9.0 hardening work and release preparation
  (PRs #444, #445, #447-#452).
- Ender Arrieta: parallel shader warm-up, automatic low-VRAM mode, Start-Uncharted.cmd fixes,
  update-folder handling, clean Stop and removal of stale views.
- Mevlock and Supermedo: many ported Vulkan, shader-recompiler, texture-cache, runtime,
  audio, threading and guest-memory fixes.
- Guistevan and Caio Magalhaes (ravencaio): the ambient-occlusion center-texel fix for RTX
  stripes (TLOU Remastered PR #232, integrated by Caio/ravencaio).
- abdullaho21: Gravity Rush port fixes (FSR 4.1.1 resource waits, draw/shader-module
  cleanup, readback protection, worker vertex-fault recovery and runtime races).
- afkarxyz: PistonPort fixes (safer file reads during GPU texture tracking and HTILE
  stencil clear handling).
- Aedan Lawrence: TLOU Remastered fixes adapted here (edge-flicker padding, live TAA switch
  stability and single-queue copy-queue support).
- Felipe Prado, Chris Chreece, johulk, BeneausVillach, sourama, Jgamrot, Mahdi Akbari
  Zarkesh, Devran Cosmo Uenal, marks-jhojan and the other shadPS4 and community contributors:
  upstream texture-cache, memory, GPU, shader and portability fixes. Individual authors and
  PRs are recorded in CHANGELOG.md and the commit history.
- Uncharted's temporal anti-aliasing camera motion: after SuperMedo's Uncharted port.
- Runtime foundations: the gow3_pc project and the shadPS4 video core.

Licenses
- The port is licensed under GNU GPL v2 or later (LICENSE.txt); the source is at the address
  above. The package's licenses\ folder contains the notices of every bundled component, and
  licenses\THIRD-PARTY.txt lists each bundled MSYS2 DLL package with version, license and URL.
- NVIDIA DLSS, DLAA, DLSS Frame Generation and Reflex: use NVIDIA DLSS technology; NVIDIA,
  RTX and DLSS are trademarks of NVIDIA Corporation. gow3_dlss.dll is adapted from
  IFreemz/shadPS4-Bloodborne-DLSS-FSR (MIT; licenses\gow3-dlss-bridge\). NVIDIA's SDK license
  is in licenses\nvidia-dlss\. Vendor DLLs (nvngx_dlss.dll, nvngx_dlssg.dll and Streamline)
  are not bundled; the launcher downloads official NVIDIA files into your installation.
- AMD FSR and FidelityFX: FSR 1, FSR 3.1.6, FSR 4.1.2, FSR 4.1.2 Lite, FSR Frame Generation
  3.1.6 / 4.0.2 and
  Anti-Lag support uses AMD FidelityFX technology; AMD and FidelityFX are trademarks of
  Advanced Micro Devices, Inc. AMD's official FidelityFX SDK v2.4.0 signed Vulkan providers
  are bundled under the FidelityFX SDK license (licenses\ffx_api\). The portable FSR-Vulkan
  provider is based on Q2RTX's FSR Vulkan work and AMD's MIT-licensed FidelityFX SDK sources
  (licenses\fsr-vulkan\). The unofficial FSR 4.0 INT8 fallback uses the v07 model as
  built by Q2RTX from AMD's MIT-licensed FidelityFX source (licenses\fsr4\). No FSR component
  is a launcher download.
- Intel XeSS: uses Intel XeSS technology; Intel, Intel Arc and XeSS are trademarks of Intel
  Corporation. The optional official libxess.dll is not bundled; the launcher downloads and
  updates it from Intel's official XeSS SDK release. The integration notice is in
  licenses\xess\; installed Intel DLLs remain under Intel's license.
- DittoSR (https://github.com/Vancete/DittoSR): lightweight FFX Vulkan upscaler by Vancete,
  MIT licensed; its license, third-party notices and included third-party licenses are in
  licenses\dittosr\.
- RenoDX HDR: HDR tone-mapping shaders include code from clshortfuse/renodx commit
  b6b32f47789ff9d0e640a0e0db6c9421b5397f34 under the MIT license; see
  licenses\renodx\LICENSE and licenses\renodx\SOURCE.txt.
- Other bundled third-party code: FSR-Vulkan, AMD FidelityFX notices, FFmpeg, SDL3, imgui,
  magic_enum, miniz, Xbyak, half, sirit, LibAtrac9, DejaVu fonts, GCN headers, liborbispkg,
  Python and Pillow. Their license files are in licenses\ (and python\LICENSE.txt).
- Not affiliated with Sony, Naughty Dog or Bluepoint Games.
