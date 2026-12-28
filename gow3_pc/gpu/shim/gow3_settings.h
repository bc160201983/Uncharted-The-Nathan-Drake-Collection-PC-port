// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: user settings changed at run time from the in-game menu (gow3_overlay.h) and kept
// in gow3.ini (GOW3_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once

#include "../../src/cheat_hook.h"
#include "gow3_perf_stats.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Gow3Settings {

/// Upscaler selection. `fsr4` is the official AMD FidelityFX SDK 4.1.2 provider,
/// `fsr4lite` its on-demand INT8 Lite selection, `fsr4v07` the unofficial INT8 FSR 4.0
/// fallback. Old `fsr411` configs migrate to `fsr4`.
enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr4Lite = 3,
                      UpscalerFsr4V07 = 4, UpscalerTaa = 5, UpscalerDlss = 6, UpscalerXess = 7,
                      UpscalerDitto = 8, UpscalerTaau = 9, UpscalerCount };
/// Frame Generation provider setting (the `frame_gen` ini key): 0 off (default), 1 NVIDIA
/// DLSS, 2 AMD FSR 3.1.6, 4 AMD FSR 4.0.2. Old `frame_gen=1` configs therefore mean enabled
/// with DLSS; legacy `frame_gen=3`/XeSS Frame Generation configs remain safely Off.
enum FrameGenProvider : int { FrameGenOff = 0, FrameGenDlss = 1, FrameGenFsr3 = 2,
                              FrameGenFsr4 = 4, FrameGenProviderCount = 5 };
/// Live state of the selected Frame Generation provider, set by the presenter every frame so
/// the overlay can say whether generated frames are actually being produced and why not.
enum FrameGenRuntimeStatus : int {
    FrameGenRuntimeOff = 0,
    FrameGenRuntimeWaiting = 1,
    FrameGenRuntimeActive = 2,
    FrameGenRuntimeNoHudless = 3,
    FrameGenRuntimeNoUiAlpha = 4,
    FrameGenRuntimeCreateFailed = 5,
    FrameGenRuntimeEvalFailed = 6,
    FrameGenRuntimeProviderFailed = 7,
};
/// FSR 4 (official 4.1.2 / Lite) and the unofficial FSR 4.0 v07 fallback share inputs/placement.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr4Lite ||
           upscaler == UpscalerFsr4V07;
}
/// Anti-aliasing sharpening applies to the temporal providers (not TAA/Off/FSR 1).
inline bool UpscalerSharpens(int upscaler) {
    return upscaler == UpscalerFsr3 || IsFsr4(upscaler) || upscaler == UpscalerDlss ||
           upscaler == UpscalerXess || upscaler == UpscalerDitto;
}
/// A runtime file name accepted for xess_dll: libxess.dll or libxess-<version>.dll.
/// No paths, no other DLLs (libxess_fg.dll etc.) and at most 80 characters.
inline bool IsXessDllName(std::string_view name) {
    if (name.size() > 80 || name.find('/') != std::string_view::npos ||
        name.find('\\') != std::string_view::npos || name.find("..") != std::string_view::npos) {
        return false;
    }
    if (name == "libxess.dll") return true;
    return name.starts_with("libxess-") && name.ends_with(".dll") && name.size() > 12;
}
inline bool IsVersionedXessDllName(std::string_view name) {
    return name != "libxess.dll" && IsXessDllName(name);
}
/// Temporal upscalers include their own TAA-equivalent history; TAA/FSR 1 cannot combine.
inline bool IsTemporalUpscaler(int upscaler) {
    return upscaler == UpscalerFsr3 || IsFsr4(upscaler) || upscaler == UpscalerDlss ||
           upscaler == UpscalerXess || upscaler == UpscalerDitto || upscaler == UpscalerTaau;
}
inline bool UpscalerIncludesTemporalAA(int upscaler) { return IsTemporalUpscaler(upscaler); }
/// NVIDIA DLSS SDK 310.x is the DLSS 4.5 family (310.9.16 ships DLSS 4.5).
inline bool IsDlss45Version(unsigned major) {
    return major == 310;
}
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };
/// RenoDX tone mapper type; values match the HLSL draw.hlsl TONE_MAP_TYPE constants for the
/// options exposed here (RenoDRT = 3, ACES = 2, Vanilla = 0).
enum HdrToneMapper : int { HdrToneMapperRenoDrt = 0, HdrToneMapperAces = 1, HdrToneMapperVanilla = 2,
                           HdrToneMapperCount };
/// Scene exposure slider range (percent; 100 = authored brightness). Shared by the config
/// clamp, the environment override and the in-game Image tab.
inline constexpr int HdrGameBrightnessMin = 25;
inline constexpr int HdrGameBrightnessMax = 400;

/// Live output resolutions: the upscaler's output and the UI host targets.
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160};
inline constexpr int OutputCount = 4;
inline constexpr int OutputDefault = 1; ///< 1920x1080, the game's own size

/// NVIDIA DLSS render preset hints (NVSDK_NGX_DLSS_Hint_Render_Preset values).
/// A/B/C/D were removed from the 310.x SDK; E/F are the remaining legacy CNN presets, and
/// J/K/L/M are the Transformer-model presets (J/K first generation, L/M second generation).
inline constexpr int DlssPresetDefault = 0;
inline constexpr int DlssPresetE = 5;
inline constexpr int DlssPresetF = 6;
inline constexpr int DlssPresetJ = 10;
inline constexpr int DlssPresetK = 11;
inline constexpr int DlssPresetL = 12;
inline constexpr int DlssPresetM = 13;

/// Gyro aiming option ranges shared by the settings clamps, the in-game Controls tab and the
/// launcher's Controls tab. Sensitivity 25..500%, up/down 25..300%, noise threshold 0..30 deg/s,
/// smoothing 0..90%.
inline constexpr float GyroSensMin = 0.25f, GyroSensMax = 5.0f;
inline constexpr int GyroSensMinPercent = 25, GyroSensMaxPercent = 500;
inline constexpr float GyroVerticalMin = 0.25f, GyroVerticalMax = 3.0f;
inline constexpr int GyroVerticalMinPercent = 25, GyroVerticalMaxPercent = 300;
inline constexpr float GyroDeadzoneMax = 0.5235988f; ///< 30 degrees per second
inline constexpr int GyroDeadzoneMaxDegPerSec = 30;
inline constexpr float GyroSmoothingMax = 0.9f;
inline constexpr int GyroSmoothingMaxPercent = 90;

struct Values {
    // Default: official FSR 4.1.2 Lite when the GPU supports it (fallback FSR 3.1.6 in
    // ConfigureUpscalerSupport), never plain FSR 3.1.6 merely because it is the baseline.
    std::atomic<int> upscaler{UpscalerFsr4Lite};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    /// Trophy names and descriptions in the Trophies tab and earned popups (gow3_trophies.cpp):
    /// on by default, live in the Trophies tab. Off shows pictures only; the probe still prepares
    /// the optional names cache so the checkbox can show names immediately. Saved as trophy_names
    /// in the settings file; GOW3_TROPHY_NAMES_SHOW overrides it at start (the cache path itself
    /// is GOW3_TROPHY_NAMES, a different variable).
    std::atomic<bool> trophy_names{true};
    /// Performance overlay (gow3_perf_stats.h): items shown, font size and background opacity
    /// in percent, corner (0 top left, 1 top right, 2 bottom left, 3 bottom right), layout
    /// (0 one line, 1 one item per line). menu_tab: the menu's last tab.
    std::atomic<unsigned> overlay_items{Gow3PerfStats::DefaultItems};
    std::atomic<int> overlay_scale{100}, overlay_corner{1}, overlay_opacity{50}, overlay_layout{0};
    std::atomic<int> menu_tab{0};
    std::atomic<float> red_orb_multiplier{1.0f};
    std::atomic<bool> red_orbs_supported{false};
    /// Damage and orb pickup multipliers (src/damage_hook.h, src/orb_hook.h), 0.1x to 100x.
    /// The game's code reads these floats directly.
    std::atomic<float> damage_dealt{1.0f}, damage_taken{1.0f};
    std::atomic<float> green_orb_multiplier{1.0f}, blue_orb_multiplier{1.0f}, gold_orb_multiplier{1.0f};
    std::atomic<bool> damage_supported{false}, orb_pickup_supported{false};
    std::atomic<bool> cheats[GOW3_CHEAT_COUNT]{};
    std::atomic<uint32_t> cheats_supported{0};
    /// Damage hook (src/actor_hook.h): enemy health bar, off by default.
    std::atomic<bool> enemy_health_bar{false};
    std::atomic<bool> actor_watch_supported{false};
    // Graphics (gow3_graphics.h). Live: applied on the next frame.
    std::atomic<int> display_mode{0};
    std::atomic<bool> vsync{true};
    /// VRR optimization (off by default): one opt-in toggle next to VSync. While on, VSync is
    /// forced on and the present limiter uses the lower of fps_limit and the VRR-friendly cap
    /// (Special K formula, displays up to 120 Hz). See gow3_vrr.h.
    std::atomic<bool> vrr{false};
    /// Set by the swapchain: detected presentation flip mode (Gow3Vrr::FlipMode).
    std::atomic<int> flip_mode{0};
    /// NVIDIA Reflex low-latency sleep (VK_NV_low_latency2), also usable with Frame Generation off.
    /// While a Frame Generation provider is selected Reflex is forced on (ReflexActive), and its
    /// control is locked until Frame Generation is turned off.
    std::atomic<bool> reflex{true};
    /// Set by the renderer when the swapchain has VK_NV_low_latency2 and its entry points.
    std::atomic<bool> reflex_supported{false};
    /// AMD Anti-Lag (VK_AMD_anti_lag) through the driver extension. Off by default and never
    /// enabled automatically by Frame Generation, unlike Reflex.
    std::atomic<bool> anti_lag{false};
    /// Set by the renderer when VK_AMD_anti_lag, its antiLag feature and the entry point exist.
    std::atomic<bool> anti_lag_supported{false};
    std::atomic<int> fps_limit{60};
    std::atomic<bool> async_shaders{true};
    std::atomic<bool> fsr1{false};
    /// FSR 1 for prerecorded movie frames only (EASU upscaling to the window and RCAS, at the
    /// presenter before post-processing): independent of the game's upscaler selection.
    std::atomic<bool> movie_fsr1{false};
    /// Movie-only RCAS (FSR 1 for movies): separate from the gameplay/final-image sharpening.
    std::atomic<bool> movie_rcas{true};
    std::atomic<int> movie_rcas_strength{75};
    std::atomic<bool> rcas{true};
    std::atomic<int> rcas_strength{75};
    /// Set by the presenter: sharpening ran on the last frame (it needs FSR 1 when the game's
    /// image is smaller than the window).
    std::atomic<bool> rcas_applied{false};
    /// Set by the presenter: the movie-only FSR 1 pass upscaled the last presented movie frame.
    std::atomic<bool> movie_fsr1_applied{false};
    /// Set by the presenter: the game's image and the window it is shown in, in pixels.
    std::atomic<int> image_width{0}, image_height{0}, window_width{0}, window_height{0};
    std::atomic<int> frames_queued{1};
    /// HDR10 output (Rec. 2020 PQ swapchain), live. Brightness in nits: the peak the image may
    /// reach, the game's diffuse white (SDR 1.0) and the HUD/menus.
    std::atomic<bool> hdr{false};
    std::atomic<int> hdr_peak_nits{1000};
    /// The diffuse/reference white in nits (RenoDX ToneMapGameNits; called paper white).
    std::atomic<int> hdr_game_nits{203};
    /// Scene exposure percent, independent of paper white (does not scale UI/HUD).
    std::atomic<int> hdr_game_brightness{100};
    std::atomic<int> hdr_ui_nits{203};
    std::atomic<int> hdr_tone_mapper{HdrToneMapperRenoDrt};
    /// Movie AutoHDR (HDR10 output only): pre-rendered SDR cutscene movies get RenoDX's
    /// BT.2446a inverse tone mapping, with SDR video white at hdr_movie_nits (capped at peak).
    std::atomic<bool> hdr_movie_autohdr{true};
    std::atomic<int> hdr_movie_nits{500};
    /// Set by the presenter: the display accepts HDR10 (the swapchain offers Rec. 2020 PQ).
    std::atomic<bool> hdr_supported{false};
    /// Set by the presenter: HDR output is active and the display accepts HDR10. The scene HDR
    /// chain and the HDR10 pipeline variants follow it live; pipelines built while HDR is off
    /// create their float-target/tone-pass-shadow variants on first use (no restart).
    std::atomic<bool> hdr_pipelines{false};
    // Startup: run.py turns them into patches and environment variables; "Apply and restart".
    std::atomic<int> render_resolution{0};
    std::atomic<int> engine_fps{120};
    std::atomic<bool> deferred_readback{true};
    std::atomic<bool> stale_readback{true};
    /// Set before an "Apply and restart"; cleared once the new launch shows the game. run.py
    /// restores the previous startup options when a launch never cleared it.
    std::atomic<bool> restart_unconfirmed{false};
    int startup_render_resolution = 0, startup_engine_fps = 120;
    /// The engine rate this launch really runs at (run.py's GOW3_ENGINE_FPS): 60 when the frame
    /// rate patch does not apply to this game build.
    std::atomic<int> applied_engine_fps{120};
    bool startup_deferred_readback = true, startup_stale_readback = true;
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    /// 20..100% live scene render resolution for Off/TAA/TAAU (the non-provider paths).
    std::atomic<int> render_percent{100};
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr4lite_supported{false},
        fsr4v07_supported{false};
    /// DLSS (gow3_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};
    /// An RTX GPU is present but the NVIDIA runtime DLLs are missing: the overlay tells the
    /// player they can be downloaded in the launcher.
    std::atomic<bool> dlss_download_hint{false};
    /// The detected GPU is an NVIDIA RTX model (DLSS may be usable once its runtime is installed).
    std::atomic<bool> dlss_rtx_gpu{false};
    /// Intel XeSS Super Resolution (libxess.dll) is ready, or why not.
    std::atomic<bool> xess_supported{false};
    std::atomic<const char*> xess_problem{nullptr};
    /// XeSS is unavailable because its runtime is missing/unusable; download it in the launcher.
    std::atomic<bool> xess_download_hint{false};
    /// DittoSR (dittosr_vk.dll, MIT) is ready, or why not. It is an optional FSR-3.1-API
    /// style provider bundled beside the runtime and independent of AMD's official DLL.
    std::atomic<bool> ditto_supported{false};
    std::atomic<const char*> ditto_problem{nullptr};
    /// XeSS runtime selected for the next launch: empty = Default (libxess.dll), or an installed
    /// libxess-<version>.dll beside gow3-probe.exe (official XeSS SDK 2.x/3.x DLLs).
    std::string xess_dll;
    std::string startup_xess_dll;
    /// The installed nvngx_dlss.dll is version 310.x (DLSS 4.5): AA sharpening and RCAS are
    /// effectively off/0 while DLSS is selected.
    std::atomic<bool> dlss45{false};
    /// NVIDIA DLSS driver preset hint (DlssPreset*); 0 follows the driver's default model.
    std::atomic<int> dlss_preset{DlssPresetDefault};
    /// Frame Generation provider (FrameGenProvider enum; off by default): NVIDIA DLSS
    /// (nvngx_dlssg.dll, RTX 40/50) or AMD FSR Frame Generation, both independent of the
    /// temporal upscaler/AA choice.
    std::atomic<int> frame_gen{FrameGenOff};
    std::atomic<int> frame_gen_multiplier{2}; // total output multiplier: 2..8 (FSR 3: 2 only)
    std::atomic<int> frame_gen_status{FrameGenRuntimeOff};
    std::atomic<int> frame_gen_generated{0}; // generated frames produced for the last presented frame
    std::atomic<bool> dlss_frame_gen_supported{false};
    std::atomic<int> dlss_frame_gen_max_multiplier{2};
    std::atomic<const char*> dlss_frame_gen_problem{nullptr};
    /// AMD FSR 3.1.6 analytical Frame Generation (built-in Vulkan compute; needs an upscaler/AA
    /// other than Off so the temporal inputs are captured).
    std::atomic<bool> fsr3_frame_gen_supported{false};
    std::atomic<const char*> fsr3_frame_gen_problem{nullptr};
    std::atomic<bool> fsr4_frame_gen_supported{false};
    std::atomic<const char*> fsr4_frame_gen_problem{nullptr};
    /// Set by the renderer: temporal anti-aliasing can run in this game (Uncharted: the camera
    /// from the motion blur's velocity pass; off with UNCHARTED_TEMPORAL_AA=0).
    std::atomic<bool> temporal_aa_available{false};

    /// Controls (gow3gpu.h Gow3Controls; the menu's Controls tab). The maps are guarded by
    /// ControlsMutex(); a change calls ControlsChanged() so the pad reapplies them.
    std::string pad_map, key_map, mouse_map;
    std::atomic<bool> mouse{true}, mouse_invert{false}, mouse_invert_x{false};
    // Controller vibration (GitHub #166, 24 Oct 2026): off stops every rumble the game asks for.
    std::atomic<bool> vibration{true};
    std::atomic<float> mouse_sens{1.0f}, stick_speed{1.0f};
    /// gow3 20 Oct 2026: mouse sensitivity while aiming (times mouse_sens) and up/down speed
    /// compared with left/right.
    std::atomic<float> mouse_aim_sens{1.0f}, mouse_vertical{1.0f};
    /// Gyro aiming (src/runtime_gyro.h, runtime_pad.c): a controller's gyro adds to the right
    /// stick only while aiming with a gun (the Aim action's button from Controls, L2/LT by
    /// default). Off by default; gyro_sens 0.25..5.0 (1.0 = 100% = 4x base, old 400%);
    /// gyro_vertical 0.25..3.0 (25..300%); deadzone 0..30 deg/s (0..0.5235988 rad/s);
    /// smoothing 0..0.9 (time constant = * 100 ms).
    std::atomic<bool> gyro{false}, gyro_invert{false};
    std::atomic<float> gyro_sens{1.0f}, gyro_vertical{1.0f}, gyro_deadzone{0.035f}, gyro_smoothing{0.2f};
    std::atomic<int> prompts{-1};
    std::atomic<unsigned> controls_generation{0};
    /// The controller shortcut for the in-game menu (GitHub #15: LT + R3 is also the sniper
    /// zoom): 0 LT + right stick click, 1 View + Menu together, 2 none (Insert on the keyboard).
    std::atomic<int> menu_shortcut{0};
    /// gow3 18 Oct (GitHub #15, #19): menu_shortcut 3 = this custom controller shortcut, one or
    /// two SDL gamepad button names ("lefttrigger"/"righttrigger" for the triggers) joined by
    /// '+'; and the keyboard key that opens the menu (SDL key name). Guarded by ControlsMutex().
    std::string menu_pad = "lefttrigger+rightstick", menu_key = "Insert";
    /// gow3 1 Nov 2026 (user): closes the game when L1 + R1 + View + Menu (controller) or
    /// Ctrl + Shift + Q (keyboard) are held for 2 seconds (gow3_overlay.cpp CloseShortcut).
    std::atomic<bool> close_shortcut{true};
    /// The games' own draw distances in percent (Uncharted 2 and 3, src/runtime_gamesettings.c):
    /// object fade distance, sun and point/spot light shadow distances.
    std::atomic<int> fade_distance{100}, sun_shadow_distance{100}, light_shadow_distance{100};

    /// Startup settings for the explicit GOW3_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
};

Values& Get();

/// The provider that will run for the current settings and upscaler: FrameGenDlss or
/// FrameGenFsr3, or -1 when Frame Generation is off or the selected provider cannot run.
int ActiveFrameGenProvider();
/// Whether Frame Generation is actually requested and available this frame.
bool FrameGenActive();
/// Whether a Frame Generation provider is selected (not Off), regardless of current availability.
bool FrameGenSelected();
/// Whether Reflex low latency should be active (manual toggle, or forced by Frame Generation).
bool ReflexActive();
/// Stores a unified Upscaling selection (Off/TAA/FSR 1/FSR 1 + TAA, or one temporal upscaler).
/// Temporal upscalers clear `fsr1`; TAA only combines with Off/FSR 1.
void ApplyUpscaling(bool fsr1, int upscaler);
/// Launcher/config name and HLSL constant for an HdrToneMapper.
const char* HdrToneMapperName(int mapper);
float HdrToneMapType(int mapper);

/// Guards the control maps (pad_map, key_map, mouse_map).
std::mutex& ControlsMutex();
/// After a change to the controls: the pad reapplies them on its next read.
void ControlsChanged();
/// The prompts setting as the file holds it ("auto", "keyboard", ...) and parsed (-1 auto).
const char* PromptsName(int prompts);
int ParsePrompts(const std::string& value);

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr4lite, bool fsr4v07,
                              const char* fsr4_reason = nullptr,
                              const char* fsr4lite_reason = nullptr,
                              const char* fsr4v07_reason = nullptr);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem, bool dlss45 = false);
/// After device creation: Intel XeSS Super Resolution availability; falls back to FSR 3.1.
void ConfigureXessSupport(bool available, const char* problem);
void ConfigureDittoSupport(bool available, const char* problem);
/// After device creation: DLSS Frame Generation availability.
void ConfigureFrameGenSupport(bool available, const char* problem, int max_frames);
/// After device creation: native AMD FSR 3.1.6 Frame Generation availability.
    void ConfigureFsr3FrameGenSupport(bool available, const char* problem);
    void ConfigureFsr4FrameGenSupport(bool available, const char* problem);
/// DLSS 4.5 is the selected upscaler on an installed 310.x nvngx_dlss.dll.
bool Dlss45Active();
/// Effective anti-aliasing sharpening: off/0 for DLSS 4.5, else the stored setting.
bool SharpenActive();
float EffectiveSharpness();
/// True when either movie consumer needs shared movie-frame classification: optional FSR 1
/// for movies or Movie AutoHDR with HDR output enabled.
bool MovieDetectionActive();
/// Effective RCAS: off/0 for DLSS 4.5, else the stored setting.
bool RcasActive();
int EffectiveRcasStrength();
/// Startup-patched guest scene dimensions cannot change until run.sh prepares a new image;
/// the HDR native-composite session (GOW3_COMPOSITE_NATIVE=1) keeps live host proxies and is
/// not a fixed render session.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// A startup graphics option differs from the one this launch started with.
bool GraphicsNeedRestart();
/// Writes the file (menu changes).
/// Key and value lines as the settings file holds them.
using KeyValues = std::vector<std::pair<std::string, std::string>>;
/// The current settings as file lines.
KeyValues Current();
void Save();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);
const char* DlssPresetName(int preset);
int ParseDlssPreset(const std::string& value);
const char* FrameGenProviderName(int provider);
int ParseFrameGenProvider(const std::string& value);

} // namespace Gow3Settings
