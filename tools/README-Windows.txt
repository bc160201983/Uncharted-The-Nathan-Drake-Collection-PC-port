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
  the final SDR picture, depth and camera motion, so the HUD and menus can shimmer in
  generated frames. The launcher and in-game Image tab choose Off, NVIDIA DLSS or AMD FSR 3,
  and a separate multiplier (2x-8x; clamped to what the selected provider supports).
  * NVIDIA DLSS Frame Generation needs an RTX 40/50 GPU and NVIDIA DLSS selected as the
    upscaler or anti-aliasing; 2x is available on RTX 40/50 and higher multipliers need an
    RTX 50-series GPU (Multi Frame Generation) as supported by the driver.
  * AMD FSR 3 Frame Generation is the built-in native Vulkan optical-flow/frame-interpolation
    path (2x only: one generated frame per rendered frame). It works with FSR 3.1, FSR 4,
    TAA or DLSS selected as the upscaler/anti-aliasing (not Off) on Vulkan GPUs supporting
    compute derivative groups and formatless storage-image writes. SDR output is supported.
  The port enables NVIDIA Reflex low latency (VK_NV_low_latency2) when the driver offers it,
  paces generated frames between rendered frames, and leaves VSync available while Frame
  Generation is on (VSync can be chosen on or off). While a Frame Generation provider is
  selected, NVIDIA Reflex is forced on and its control is locked; turn Frame Generation off
  to toggle Reflex. Reflex low latency can also be enabled or disabled on its own in the
  launcher and in-game Image tab for regular non-Frame-Generation play.
- Latency: one row in the launcher and in-game Image tab shows the GPU vendor's API only:
  NVIDIA cards offer NVIDIA Reflex (VK_NV_low_latency2) and AMD cards offer AMD Anti-Lag
  (VK_AMD_anti_lag, off by default, when the driver exposes the extension and its antiLag
  feature). Frame Generation forces Reflex on automatically when available. Other GPUs show
  that no vendor low-latency API is available.

Credits
- Port, launcher and game fixes: BilalReloaded.
- DLAA and DLSS Frame Generation use NVIDIA DLSS technology (DLSS SDK 310.9.16). NVIDIA, RTX
  and DLSS are trademarks of NVIDIA Corporation.
  NVIDIA's license for nvngx_dlss.dll and nvngx_dlssg.dll: licenses\nvidia-dlss\LICENSE.txt.
- AMD FidelityFX Super Resolution (FSR 1, FSR 3.1, FSR 4, FSR 3 Frame Generation) by AMD;
  the FSR 3 Frame Generation and FSR 4 providers use the MIT-licensed ffx-vulkan portable
  module by Q2RTX/FSR-Vulkan, built from AMD's MIT-licensed source.
- Uncharted's camera motion for anti-aliasing: after SuperMedo's Uncharted port.
- Runtime from the gow3_pc project and the shadPS4 video core.

License
GNU GPL v2 or later (LICENSE.txt); the source is at the address above. The licenses of the
bundled libraries are in licenses\ (THIRD-PARTY.txt lists every DLL package, its version,
license and source). Not affiliated with Sony, Naughty Dog or Bluepoint Games.
