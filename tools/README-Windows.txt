Uncharted: The Nathan Drake Collection - PC port (beta)
=============================================================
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
   Low: 720p + FSR 1 at 60 FPS (weak GPUs). Medium: 1080p 60 (as on PS4).
   High: 1440p 60. Ultra: 4K at up to 120 FPS (fast GPUs; Uncharted 1
   draws at 1620p and upscales).
   In game, Insert or LT + R3 opens the menu (display, anti-aliasing, frame rate, overlay,
   controls); both shortcuts can be changed in its Controls tab.
5. Keyboard and mouse work out of the box (WASD move, mouse look, right mouse aim, left mouse
   fire, Space jump, Left Ctrl cover, F melee, R reload). Change them per game in the launcher's
   CONTROLS tab. Alt+Tab or Insert frees the mouse.

Notes
- Upscaler DLLs: the package ships the port's DLSS bridge (gow3_dlss.dll) but not NVIDIA's
  vendor DLLs. When DLSS/DLAA is selected, the launcher checks the installed nvngx_dlss.dll
  (and nvngx_dlssg.dll for DLSS Frame Generation where the runtime supports it); if they are
  missing or out of date it shows a single warning in the footer with an Update/Download
  button. The automatic startup check runs only for the DLL role(s) the selected upscaler
  needs and checks only those components. Advanced -> Upscaler DLLs has one Check for DLL
  updates button and one short status line; a manual check covers every DLL this launcher can
  load (NVIDIA DLSS and Frame Generation), never the inactive XeSS entry. The DLLs come from
  NVIDIA's official DLSS SDK files on GitHub, are size/SHA-256 verified when published, and
  are replaced atomically with rollback. No download or online check is required to open the
  launcher; it falls back to the built-in catalog, and failures are reported. Close the game
  while updating. AMD FSR (FSR 1, FSR 3.1 and FSR 4) is compiled into the runtime and needs
  no AMD DLLs. This build does not use NVIDIA Streamline (sl.*). The manifest also carries
  Intel's official XeSS SDK libxess.dll entry for the separate XeSS runtime PR; this build's
  launcher does not offer XeSS, so it never checks, downloads or warns about libxess.dll.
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

Credits
- Port, launcher and game fixes: BilalReloaded.
- DLAA uses NVIDIA DLSS technology (DLSS SDK 310.9.16). NVIDIA, RTX and DLSS are trademarks
  of NVIDIA Corporation. nvngx_dlss.dll and nvngx_dlssg.dll are downloaded by the launcher
  from NVIDIA's official DLSS SDK release, not bundled here; NVIDIA's license for them:
  licenses\nvidia-dlss\LICENSE.txt.
- AMD FidelityFX Super Resolution (FSR 1, FSR 3.1, FSR 4) by AMD; the FSR 4 model as built by
  Q2RTX from AMD's MIT-licensed source.
- Uncharted's camera motion for anti-aliasing: after SuperMedo's Uncharted port.
- Runtime from the gow3_pc project and the shadPS4 video core.

License
GNU GPL v2 or later (LICENSE.txt); the source is at the address above. The licenses of the
bundled libraries are in licenses\ (THIRD-PARTY.txt lists every DLL package, its version,
license and source). Not affiliated with Sony, Naughty Dog or Bluepoint Games.
