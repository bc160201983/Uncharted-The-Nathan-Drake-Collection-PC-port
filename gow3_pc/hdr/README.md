# Uncharted Collection HDR tone replacement

Experimental HDR scene path for the Vulkan port. All three games use tone hash
`3371ae8d` and post-tone hash `484cdbf5`. The HDR output setting must be enabled.
DLSS/DLAA, FSR 3/4, TAA and the stretch with upscaling off receive the HDR scene.
At native resolution the launcher enables the same composition path at 1:1, and the
renderer drops it again when the display offers no HDR10. Temporal upscalers in HDR use
that native-composite session with live reduced scene/post proxies: the HDR tone and
scene shadows, the upscale and the HUD follow the live Quality preset (or switch in game)
while the guest keeps its output-size targets; Off/FSR 1/TAA keep the fixed composite path.
`UNCHARTED_HDR_NATIVE=0` opts out.

The display chain follows RenoDX's model: scene linear values are tone mapped (selectable
Tone mapper: RenoDX/RenoDRT, ACES or Vanilla) for `Peak brightness`, with `Game brightness`
controlling scene exposure independently, and `Paper white` (RenoDX ToneMapGameNits; 203 nits =
ITU-R BT.2408 reference white) giving the game's 100% white and the reference for
`UI brightness` (RenoDX UI Brightness). Values are stored sRGB-encoded for the float HUD/display
storage, and finally decoded to linear, clamped to the configured peak and encoded as
Rec.2020 PQ HDR10. The final display pass and the menu overlay use the same sRGB decode/PQ
encode. When `VK_EXT_hdr_metadata` is available the swapchain sends Rec.2020/D65 primaries and
the peak/content light levels to the display; changing the peak brightness updates the
metadata live.

Nothing of this is built with HDR off: SDR sessions create no HDR pipelines. Pipelines
built while HDR is off keep only their small HDR-candidate construction state and
create the float-target/tone-shadow variants lazily when HDR is enabled (`hdr_pipelines`
is live). Toggling HDR in the in-game Image tab switches SDR and HDR10 output, the
Rec.2020 PQ swapchain and metadata, the scene HDR chain and the float HUD/display chain
at frame boundaries without restarting the game; the probe marks a native-composite
session as live-capable so this also works from an SDR launch. HDR10 output requires
HDR turned on in Windows display settings and an HDR10 display: the display state is
re-queried while the game runs, and HDR10 falls back to SDR if it is not offered or the
HDR10 swapchain cannot be created. The HDR setting is switched off automatically (and saved
to the config) when HDR10 is unavailable, so it does not look enabled while the display cannot
output HDR; it is not switched back on automatically when HDR10 returns.

Pre-rendered (SDR) cutscene movies use the same HDR10 presentation pass. While the Videodec2
decoder has produced a frame in the last 300 ms, the HDR10 encode replaces the flat SDR
expansion for that frame with RenoDX's SDR-video AutoHDR (`draw::UpscaleVideoPass`):
BT.1886 decode, BT.709 -> BT.2020 and BT.2446a inverse tone mapping, with SDR video white at
500 nits capped at Peak brightness. The in-game Image tab and launcher HDR page have a
**Movie AutoHDR** toggle (`hdr_movie_autohdr`, default on; off keeps movies as flat SDR) and
**Movie brightness** (`hdr_movie_nits`, 100-4000, default 500; env `GOW3_HDR_MOVIE_NITS`,
`GOW3_HDR_MOVIE_AUTOHDR`). This is done at presentation on the
stored SDR values, so it covers U1/U2 movies drawn through the float display chain and U3's
movie compute shader that writes the guest display buffer directly, and composes after any
movie upscaling pass. Black stays black, non-movie HDR frames, SDR output, the HUD/menu
brightness and the port's own overlay are unchanged. The decoder stamps each frame only while
decoding, so a static last frame held without further decodes returns to the SDR mapping after
the 300 ms window.

The replacement matches the tone pass as translated for NVIDIA's driver (manual
interpolation through fragment shader barycentrics); on other GPUs, and on NVIDIA
GPUs without barycentrics (GTX 10xx), the scene stays SDR inside HDR10 output.

`fs_3371ae8d_hdr.spv` is the checked-in runtime asset. `gow3_pc/build.sh` copies it
next to the Windows executable under `out/hdr/`. The Windows package carries only that
`.spv`, and the RenoDX license under `licenses/renodx/`. `GOW3_HDR_SHADER_DIR` overrides
the runtime asset directory. Shader files are read once per process.

The replacement keeps guest descriptor bindings 0-11, push constants and stage I/O.
The current tone pipeline has 12 native descriptors (the replacement uses 0-9).
Binding 12 is a read-only byte-address buffer containing four floats: peak nits at
byte 0, paper-white/game-white nits at byte 4, the RenoDX tone mapper type at byte 8
(0 Vanilla, 2 ACES, 3 RenoDRT) and the game-brightness exposure scale at byte 12.
The port uploads current slider values for each tone draw, so no restart or pipeline
rebuild is required for tone mapping or brightness.
Do not mix the old specialization-constant shader with this runtime.

Rebuild from PowerShell with an existing DirectX Shader Compiler:

```powershell
./gow3_pc/hdr/build.ps1 -Dxc C:/path/to/dxc.exe
```

The `renodx/` directory is the local quoted-include dependency closure of
`draw.hlsl`, unchanged, from the commit recorded in `renodx/SOURCE.txt`.
It carries the original MIT license. No external checkout or download is needed
to rebuild the shader. The decompiled game tone pass and anchored extension are
in `fs_3371ae8d_hdr.hlsl` (its header says what it is derived from); the entry point
is `main_hdr_shadow`.

Diagnostic staging: `GOW3_HDR_STAGE=1` draws the tone shadow; `2` adds the scene
shadow; `3` (default) also sends it through the selected upscaler or stretch.
`GOW3_HDR_TRACE=1` logs composition formats. U1/U3 gameplay, movies and display
changes still need validation; title-screen captures alone do not cover them.
