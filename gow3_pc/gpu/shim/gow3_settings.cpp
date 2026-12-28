// SPDX-License-Identifier: GPL-2.0-or-later
#include "gow3_settings.h"
#include "gow3_orbs.h"
#include "gow3_graphics.h"
#include "../gow3gpu.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Gow3Settings {

namespace {

const char* Path() {
    const char* env = std::getenv("GOW3_CONFIG");
    return env && env[0] ? env : "gow3.ini";
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

void Set(Values& v, const std::string& key, const std::string& value) {
    const float f = float(std::atof(value.c_str()));
    const int i = std::atoi(value.c_str());
    static const char* const overlay_keys[] = {
        "overlay_fps",   "overlay_frametime", "overlay_upscaler", "overlay_gpu",     "overlay_cpu",
        "overlay_ram",   "overlay_vram",      "overlay_frame_gen", "overlay_hdr",   "overlay_latency"};
    for (unsigned item = 0; item < 10; ++item) {
        if (key == overlay_keys[item]) {
            const unsigned bit = 1u << item;
            v.overlay_items = i ? (v.overlay_items | bit) : (v.overlay_items & ~bit);
            return;
        }
    }
    if (key == "overlay_scale") {
        v.overlay_scale = std::clamp(i, 50, 300);
        return;
    }
    if (key == "overlay_corner") {
        v.overlay_corner = i >= 0 && i <= 3 ? i : 1;
        return;
    }
    if (key == "overlay_opacity") {
        v.overlay_opacity = std::clamp(i, 0, 100);
        return;
    }
    if (key == "overlay_layout") {
        v.overlay_layout = i == 1 ? 1 : 0;
        return;
    }
    if (key == "menu_tab") {
        v.menu_tab = i >= 0 && i <= 3 ? i : 0;
        return;
    }
    if (key == "pad_map" || key == "key_map" || key == "mouse_map") {
        std::scoped_lock lock{ControlsMutex()};
        (key == "pad_map" ? v.pad_map : key == "key_map" ? v.key_map : v.mouse_map) = value;
        return;
    }
    if (key == "menu_pad" || key == "menu_key") {
        if (!value.empty()) {
            std::scoped_lock lock{ControlsMutex()};
            (key == "menu_pad" ? v.menu_pad : v.menu_key) = value;
        }
        return;
    }
    if (key == "mouse" || key == "mouse_invert" || key == "mouse_invert_x") {
        (key == "mouse" ? v.mouse : key == "mouse_invert" ? v.mouse_invert : v.mouse_invert_x) = i != 0;
        return;
    }
    if (key == "vibration") {
        v.vibration = i != 0;
        return;
    }
    if (key == "mouse_aim_sens" || key == "mouse_vertical") {
        (key == "mouse_aim_sens" ? v.mouse_aim_sens : v.mouse_vertical) =
            f > 0.0f ? Clamp(f, 0.1f, 10.0f) : 1.0f;
        return;
    }
    if (key == "gyro" || key == "gyro_invert") {
        (key == "gyro" ? v.gyro : v.gyro_invert) = i != 0;
        return;
    }
    if (key == "gyro_sens") {
        /* 100% is the 4x base (old 400%); the slider goes up to 500% (old 2000%). */
        v.gyro_sens = f > 0.0f ? Clamp(f, GyroSensMin, GyroSensMax) : 1.0f;
        return;
    }
    if (key == "gyro_vertical") {
        v.gyro_vertical = f > 0.0f ? Clamp(f, GyroVerticalMin, GyroVerticalMax) : 1.0f;
        return;
    }
    if (key == "gyro_deadzone") {
        v.gyro_deadzone = f >= 0.0f ? Clamp(f, 0.0f, GyroDeadzoneMax) : 0.035f;
        return;
    }
    if (key == "gyro_smoothing") {
        v.gyro_smoothing = f >= 0.0f ? Clamp(f, 0.0f, GyroSmoothingMax) : 0.2f;
        return;
    }
    if (key == "mouse_sens") {
        v.mouse_sens = f > 0.0f ? Clamp(f, 0.1f, 10.0f) : 1.0f;
        return;
    }
    if (key == "stick_speed") {
        v.stick_speed = f > 0.0f ? Clamp(f, 0.25f, 4.0f) : 1.0f;
        return;
    }
    if (key == "prompts") {
        v.prompts = ParsePrompts(value);
        return;
    }
    if (key == "fade_distance") {
        v.fade_distance = std::clamp(i, 100, 400);
        return;
    }
    if (key == "sun_shadow_distance" || key == "light_shadow_distance") {
        (key == "sun_shadow_distance" ? v.sun_shadow_distance : v.light_shadow_distance) = std::clamp(i, 100, 300);
        return;
    }
    if (key == "menu_shortcut") {
        v.menu_shortcut = value == "view_menu" ? 1 : value == "keyboard" ? 2 : value == "custom" ? 3 : 0;
        return;
    }
    const char* cheat_keys[] = {"cheat_health", "cheat_magic", "cheat_item", "cheat_rage", "cheat_orbs",
                                "cheat_very_hard", "cheat_double_jumps"};
    for (unsigned cheat = 0; cheat < GOW3_CHEAT_COUNT; ++cheat) {
        if (key == cheat_keys[cheat]) {
            v.cheats[cheat] = i != 0;
            return;
        }
    }
    if (key == "upscaler") {
        if (value == "fsr411") {
            // Removed unofficial capture: migrate to AMD's official latest FSR 4.
            v.upscaler = UpscalerFsr4;
        }
        for (int u = 0; u < UpscalerCount; ++u) {
            if (value == UpscalerName(u)) {
                v.upscaler = u;
            }
        }
    } else if (key == "preset") {
        v.preset = std::clamp(i, 0, PresetCount - 1);
    } else if (key == "dlss_preset") {
        v.dlss_preset = ParseDlssPreset(value);
    } else if (key == "sharpen") {
        v.sharpen = i != 0;
    } else if (key == "sharpness") {
        v.sharpness = Clamp(f, 0.0f, 2.0f);
    } else if (key == "jitter") {
        v.jitter = i != 0;
    } else if (key == "reactive") {
        v.reactive = i != 0;
    } else if (key == "object_motion") {
        v.object_motion = i != 0;
    } else if (key == "reactive_scale") {
        v.reactive_scale = Clamp(f, 0.0f, 16.0f);
    } else if (key == "reactive_threshold") {
        v.reactive_threshold = Clamp(f, 0.0f, 1.0f);
    } else if (key == "reactive_max") {
        v.reactive_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "debug_view") {
        v.debug_view = std::clamp(i, 0, DebugViewCount - 1);
    } else if (key == "show_fps") {
        v.show_fps = i != 0;
    } else if (key == "trophy_names") {
        v.trophy_names = i != 0;
    } else if (key == "close_shortcut") {
        v.close_shortcut = i != 0;
    } else if (key == "display_mode") {
        v.display_mode = Gow3Graphics::ParseDisplayMode(value);
    } else if (key == "vsync") {
        v.vsync = i != 0;
    } else if (key == "vrr") {
        v.vrr = i != 0;
    } else if (key == "reflex") {
        v.reflex = i != 0;
    } else if (key == "anti_lag") {
        v.anti_lag = i != 0;
    } else if (key == "fps_limit") {
        v.fps_limit = Gow3Graphics::ParseFpsLimit(i);
    } else if (key == "async_shaders") {
        v.async_shaders = i != 0;
    } else if (key == "fsr1") {
        v.fsr1 = i != 0;
    } else if (key == "movie_fsr1") {
        v.movie_fsr1 = i != 0;
    } else if (key == "movie_rcas") {
        v.movie_rcas = i != 0;
    } else if (key == "movie_rcas_strength") {
        v.movie_rcas_strength = Gow3Graphics::ParseRcasStrength(value.empty() ? -1 : i);
    } else if (key == "rcas") {
        v.rcas = i != 0;
    } else if (key == "rcas_strength") {
        v.rcas_strength = Gow3Graphics::ParseRcasStrength(value.empty() ? -1 : i);
    } else if (key == "frames_queued") {
        v.frames_queued = Gow3Graphics::ParseFramesQueued(value.empty() ? -1 : i);
    } else if (key == "hdr") {
        v.hdr = i != 0;
    } else if (key == "hdr_peak_nits") {
        v.hdr_peak_nits = std::clamp(i, 48, 4000);
    } else if (key == "hdr_game_nits" || key == "hdr_paper_white_nits") {
        v.hdr_game_nits = std::clamp(i, 48, 500);
    } else if (key == "hdr_game_brightness") {
        v.hdr_game_brightness =
            std::clamp(i, HdrGameBrightnessMin, HdrGameBrightnessMax);
    } else if (key == "hdr_ui_nits") {
        v.hdr_ui_nits = std::clamp(i, 48, 500);
    } else if (key == "hdr_tone_mapper") {
        v.hdr_tone_mapper = value == "vanilla" || value == "0" ? HdrToneMapperVanilla
                            : value == "aces" || value == "2" ? HdrToneMapperAces
                                                                : HdrToneMapperRenoDrt;
    } else if (key == "hdr_movie_autohdr") {
        v.hdr_movie_autohdr = i != 0;
    } else if (key == "hdr_movie_nits") {
        v.hdr_movie_nits = std::clamp(i, 100, 4000);
    } else if (key == "frame_gen") {
        // Provider enum. Old bool configs (0 off, 1 on) remain valid: 1 means DLSS.
        int provider = FrameGenOff;
        if (value == "dlss") {
            provider = FrameGenDlss;
        } else if (value == "fsr3") {
            provider = FrameGenFsr3;
        } else if (value == "fsr4") {
            provider = FrameGenFsr4;
        } else if (value == "off") {
            provider = FrameGenOff;
        } else {
            provider = i == 1 ? FrameGenDlss
                     : i == 2 ? FrameGenFsr3
                     : i == 4 ? FrameGenFsr4
                              : FrameGenOff;
        }
        v.frame_gen = provider;
        if (provider == FrameGenFsr3 || provider == FrameGenFsr4) {
            v.frame_gen_multiplier = 2; // AMD FSR Frame Generation is 2x only
        }
    } else if (key == "frame_gen_multiplier") {
        v.frame_gen_multiplier = std::clamp(i, 2, 8);
    } else if (key == "xess_dll") {
        if (value.empty() || value == "default") {
            v.xess_dll.clear();
        } else if (IsXessDllName(value)) {
            v.xess_dll = value;
        }
    } else if (key == "render_resolution") {
        v.render_resolution = Gow3Graphics::ParseResolution(value);
    } else if (key == "engine_fps") {
        v.engine_fps = Gow3Graphics::ParseEngineFps(i);
    } else if (key == "deferred_readback") {
        v.deferred_readback = i != 0;
    } else if (key == "stale_readback") {
        v.stale_readback = i != 0;
    } else if (key == "restart_unconfirmed") {
        v.restart_unconfirmed = i != 0;
    } else if (key == "enemy_health_bar") {
        v.enemy_health_bar = i != 0;
    } else if (key == "red_orb_multiplier") {
        v.red_orb_multiplier = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "damage_dealt") {
        v.damage_dealt = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "damage_taken") {
        v.damage_taken = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "green_orb_multiplier") {
        v.green_orb_multiplier = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "blue_orb_multiplier") {
        v.blue_orb_multiplier = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "gold_orb_multiplier") {
        v.gold_orb_multiplier = Gow3Orbs::ClampMultiplier(f);
    } else if (key == "fsr4_auto_exposure") {
        v.fsr4_auto_exposure = i != 0;
    } else if (key == "fsr4_invert_jitter") {
        v.fsr4_invert_jitter = i != 0;
    } else if (key == "live_resolution") {
        v.live_resolution = value == "auto" ? -1 : std::clamp(i, 0, 1);
    } else if (key == "render_percent") {
        v.render_percent = std::clamp(i, 20, 100);
    } else if (key == "output_res") {
        for (int r = 0; r < OutputCount; ++r) {
            if (value == std::to_string(OutputWidths[r]) + "x" + std::to_string(OutputHeights[r])) {
                v.output_res = r;
            }
        }
    }
}

} // namespace

Values& Get() {
    static Values values;
    return values;
}

int ActiveFrameGenProvider() {
    const auto& v = Get();
    const int provider = v.frame_gen.load();
    if (provider == FrameGenOff) {
        return -1;
    }
    const int upscaler = v.upscaler.load();
    // Frame Generation is independent of the upscaler/AA choice: when no temporal upscaler is
    // selected (Off / FSR 1), TemporalUpscaler runs its TAA path to supply the temporal inputs.
    const bool dlss_ready = v.dlss_frame_gen_supported.load();
    const bool fsr3_ready = v.fsr3_frame_gen_supported.load();
    const bool fsr4_ready = v.fsr4_frame_gen_supported.load();
    switch (provider) {
    case FrameGenDlss:
        return dlss_ready ? FrameGenDlss : -1;
    case FrameGenFsr3:
        return fsr3_ready ? FrameGenFsr3 : -1;
    case FrameGenFsr4:
        return fsr4_ready ? FrameGenFsr4 : -1;
    default:
        return -1;
    }
}

bool FrameGenActive() {
    return ActiveFrameGenProvider() >= 0;
}

bool FrameGenSelected() {
    const int provider = Get().frame_gen.load();
    return provider == FrameGenDlss || provider == FrameGenFsr3 || provider == FrameGenFsr4;
}

bool ReflexActive() {
    return FrameGenSelected() || Get().reflex.load();
}

void ApplyUpscaling(bool fsr1, int upscaler) {
    auto& v = Get();
    if (upscaler != UpscalerOff && upscaler != UpscalerTaa &&
        !UpscalerIncludesTemporalAA(upscaler)) {
        upscaler = UpscalerOff;
    }
    v.upscaler = upscaler;
    v.fsr1 = fsr1 && (upscaler == UpscalerOff || upscaler == UpscalerTaa);
}

const char* HdrToneMapperName(int mapper) {
    switch (mapper) {
    case HdrToneMapperRenoDrt: return "renodx";
    case HdrToneMapperAces: return "aces";
    case HdrToneMapperVanilla: return "vanilla";
    default: return "renodx";
    }
}

float HdrToneMapType(int mapper) {
    switch (mapper) {
    case HdrToneMapperVanilla: return 0.0f;
    case HdrToneMapperAces: return 2.0f;
    case HdrToneMapperRenoDrt:
    default: return 3.0f;
    }
}

namespace {
/// The settings as the game last read or wrote them (see Save).
KeyValues synced;
} // namespace

std::mutex& ControlsMutex() {
    static std::mutex mutex;
    return mutex;
}

void ControlsChanged() {
    ++Get().controls_generation;
}

const char* PromptsName(int prompts) {
    switch (prompts) {
    case 0: return "playstation";
    case 1: return "keyboard";
    case 2: return "xbox";
    case 3: return "controller";
    default: return "auto";
    }
}

int ParsePrompts(const std::string& value) {
    // "1" and "0" are GOW3_PROMPTS's older values: keyboard, and the controller's own.
    if (value == "keyboard" || value == "1") return 1;
    if (value == "playstation") return 0;
    if (value == "xbox") return 2;
    if (value == "controller" || value == "gamepad" || value == "0") return 3;
    return -1;
}

void Load() {
    auto& v = Get();
    bool upscaler_configured = false;
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[4096]; // the control maps are long lines
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            const std::string key = text.substr(0, eq);
            if (key == "upscaler") {
                upscaler_configured = true;
            }
            Set(v, key, text.substr(eq + 1));
        }
        std::fclose(file);
        std::printf("Settings: %s\n", Path());
    }
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("GOW3_UPSCALER"); env && env[0]) {
        upscaler_configured = true;
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"GOW3_FSR_SHARPNESS", "sharpness"},        {"GOW3_JITTER", "jitter"},
        {"GOW3_REACTIVE", "reactive"},              {"GOW3_REACTIVE_SCALE", "reactive_scale"},
        {"GOW3_REACTIVE_THRESHOLD", "reactive_threshold"}, {"GOW3_REACTIVE_MAX", "reactive_max"},
        {"GOW3_UPSCALE_PRESET", "preset"},            {"GOW3_OBJECT_MOTION", "object_motion"},
        {"GOW3_TROPHY_NAMES_SHOW", "trophy_names"},
        {"GOW3_ASYNC_SHADERS", "async_shaders"},      {"GOW3_DEFERRED_READBACK", "deferred_readback"},
        {"GOW3_STALE_READBACK", "stale_readback"},     {"GOW3_FSR1", "fsr1"},
        {"GOW3_MOVIE_FSR1", "movie_fsr1"},             {"GOW3_MOVIE_FSR", "movie_fsr1"},
        {"GOW3_MOVIE_RCAS", "movie_rcas"},             {"GOW3_MOVIE_RCAS_STRENGTH", "movie_rcas_strength"},
        {"GOW3_RCAS", "rcas"},                        {"GOW3_FRAMES_AHEAD", "frames_queued"},
        {"GOW3_HDR_OUTPUT", "hdr"},                    {"GOW3_FRAME_GEN", "frame_gen"},
        {"GOW3_FRAME_GEN_MULTIPLIER", "frame_gen_multiplier"},
        {"GOW3_HDR_PEAK_NITS", "hdr_peak_nits"},       {"GOW3_HDR_GAME_NITS", "hdr_game_nits"},
        {"GOW3_HDR_GAME_BRIGHTNESS", "hdr_game_brightness"},
        {"GOW3_HDR_UI_NITS", "hdr_ui_nits"},           {"GOW3_HDR_TONE_MAPPER", "hdr_tone_mapper"},
        {"GOW3_HDR_MOVIE_AUTOHDR", "hdr_movie_autohdr"}, {"GOW3_HDR_MOVIE_NITS", "hdr_movie_nits"},
        {"GOW3_REFLEX", "reflex"},                      {"GOW3_ANTI_LAG", "anti_lag"},
        {"GOW3_VRR", "vrr"},
        {"GOW3_XESS_DLL", "xess_dll"},
        {"GOW3_DLSS_PRESET", "dlss_preset"},
        {"GOW3_RENDER_PERCENT", "render_percent"},
        {"GOW3_PAD_MAP", "pad_map"},                  {"GOW3_KEY_MAP", "key_map"},
        {"GOW3_MOUSE_MAP", "mouse_map"},              {"GOW3_MOUSE", "mouse"},
        {"GOW3_MOUSE_SENS", "mouse_sens"},            {"GOW3_MOUSE_INVERT", "mouse_invert"},
        {"GOW3_MOUSE_AIM_SENS", "mouse_aim_sens"},    {"GOW3_MOUSE_VERTICAL", "mouse_vertical"},
        {"GOW3_MOUSE_INVERT_X", "mouse_invert_x"},    {"GOW3_VIBRATION", "vibration"},
        {"GOW3_GYRO", "gyro"},                        {"GOW3_GYRO_SENS", "gyro_sens"},
        {"GOW3_GYRO_VERTICAL", "gyro_vertical"},      {"GOW3_GYRO_INVERT", "gyro_invert"},
        {"GOW3_GYRO_DEADZONE", "gyro_deadzone"},      {"GOW3_GYRO_SMOOTHING", "gyro_smoothing"},
        {"GOW3_PROMPTS", "prompts"},                  {"GOW3_STICK_SPEED", "stick_speed"},
    };
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env); value && value[0]) {
            Set(v, key, value);
        }
    }
    // Temporal upscalers include TAA-equivalent history and own AA: old configs that combined
    // them with FSR 1/TAA are normalized to the single Upscaling + Anti-aliasing model.
    if (IsTemporalUpscaler(v.upscaler.load())) {
        v.fsr1 = false;
    }
    v.startup_preset = v.preset;
    v.startup_upscaler = v.upscaler;
    v.startup_xess_dll = v.xess_dll;
    v.startup_object_motion = v.object_motion;
    v.startup_output_res = v.output_res;
    v.startup_live_resolution = v.live_resolution;
    v.startup_render_resolution = v.render_resolution;
    v.startup_engine_fps = v.engine_fps;
    const char* applied = std::getenv("GOW3_ENGINE_FPS");
    v.applied_engine_fps = applied && applied[0] ? Gow3Graphics::ParseEngineFps(std::atoi(applied))
                                                 : v.engine_fps.load();
    v.startup_deferred_readback = v.deferred_readback;
    v.startup_stale_readback = v.stale_readback;
    synced = Current();
    ControlsChanged();
}

bool GraphicsNeedRestart() {
    const auto& v = Get();
    return v.deferred_readback != v.startup_deferred_readback ||
           v.stale_readback != v.startup_stale_readback;
}

void ConfigureUpscalerSupport(bool fsr4, bool fsr4lite, bool fsr4v07,
                              const char* fsr4_reason, const char* fsr4lite_reason,
                              const char* fsr4v07_reason) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr4lite_supported = fsr4lite;
    v.fsr4v07_supported = fsr4v07;
    static std::string fsr4_kept, fsr4lite_kept, fsr4v07_kept;
    fsr4_kept = fsr4_reason ? fsr4_reason : "";
    fsr4lite_kept = fsr4lite_reason ? fsr4lite_reason : "";
    fsr4v07_kept = fsr4v07_reason ? fsr4v07_reason : "";
    const int requested = v.upscaler;
    const bool fsr4_missing = requested == UpscalerFsr4 && !v.fsr4_supported;
    const bool fsr4lite_missing = requested == UpscalerFsr4Lite && !v.fsr4lite_supported;
    const bool fsr4v07_missing = requested == UpscalerFsr4V07 && !v.fsr4v07_supported;
    const int fallback = v.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3;
    const char* fallback_name = UpscalerName(fallback);
    if (fsr4_missing || fsr4lite_missing || fsr4v07_missing) {
        static std::string problem;
        const std::string& reason = fsr4_missing     ? fsr4_kept
                                    : fsr4lite_missing ? fsr4lite_kept
                                                       : fsr4v07_kept;
        const char* what = fsr4_missing       ? "FSR 4.1.2"
                           : fsr4lite_missing ? "FSR 4.1.2 Lite"
                                              : "FSR 4.0 INT8 v07 (unofficial)";
        problem = std::string{what} +
                  (reason.empty() ? " is not supported on this GPU; using "
                                  : " unavailable (" + reason + "); using ") +
                  fallback_name;
        v.fsr4_problem = problem.c_str();
        std::printf("Upscaler: %s unsupported on this GPU; falling back to %s before the first frame\n",
                    UpscalerName(requested), fallback_name);
        v.upscaler = fallback;
    } else {
        v.fsr4_problem = nullptr;
    }
}

void ConfigureDlssSupport(bool available, const char* problem, bool dlss45) {
    auto& v = Get();
    v.dlss_supported = available;
    v.dlss45 = dlss45;
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        const int fallback = v.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3;
        std::printf("Upscaler: DLSS unavailable (%s); falling back to %s\n",
                    kept.empty() ? "gow3_dlss.dll or nvngx_dlss.dll missing" : kept.c_str(),
                    UpscalerName(fallback));
        v.upscaler = fallback;
    }
}

void ConfigureXessSupport(bool available, const char* problem) {
    auto& v = Get();
    v.xess_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.xess_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerXess && !available) {
        const int fallback = v.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3;
        std::printf("Upscaler: XeSS unavailable (%s); falling back to %s\n",
                    kept.empty() ? "libxess.dll missing or GPU/driver unsupported" : kept.c_str(),
                    UpscalerName(fallback));
        v.upscaler = fallback;
    }
}

void ConfigureDittoSupport(bool available, const char* problem) {
    auto& v = Get();
    v.ditto_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.ditto_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDitto && !available) {
        const int fallback = v.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3;
        std::printf("Upscaler: DittoSR unavailable (%s); falling back to %s\n",
                    kept.empty() ? "dittosr_vk.dll missing or unsupported" : kept.c_str(),
                    UpscalerName(fallback));
        v.upscaler = fallback;
    }
}

bool Dlss45Active() {
    const auto& v = Get();
    return v.dlss45.load() && v.upscaler.load() == UpscalerDlss;
}

bool SharpenActive() {
    const auto& v = Get();
    return v.sharpen.load() && UpscalerSharpens(v.upscaler.load()) && !Dlss45Active();
}

bool MovieDetectionActive() {
    const auto& v = Get();
    return v.movie_fsr1.load() || (v.hdr.load() && v.hdr_movie_autohdr.load());
}

float EffectiveSharpness() {
    return SharpenActive() ? Get().sharpness.load() : 0.0f;
}

bool RcasActive() {
    return Get().rcas.load() && !Dlss45Active();
}

int EffectiveRcasStrength() {
    return RcasActive() ? Get().rcas_strength.load() : 0;
}

void ConfigureFrameGenSupport(bool available, const char* problem, int max_frames) {
    auto& v = Get();
    v.dlss_frame_gen_supported = available;
    v.dlss_frame_gen_max_multiplier = available ? std::clamp(max_frames + 1, 2, 8) : 0;
    // Keep the player's selected multiplier (2x..8x) intact even when the driver reports 2x:
    // Multi Frame Generation can be enabled on older GPUs by mods, and the runtime/Bridge must
    // pass the requested frame count through rather than silently clamping it to the stock cap.
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_frame_gen_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.frame_gen.load() == FrameGenDlss && !available) {
        std::printf("Frame Generation: DLSS unavailable (%s); switched off\n",
                    kept.empty() ? "nvngx_dlssg.dll missing or GPU/driver unsupported"
                                 : kept.c_str());
        v.frame_gen = FrameGenOff;
    }
}

void ConfigureFsr3FrameGenSupport(bool available, const char* problem) {
    auto& v = Get();
    v.fsr3_frame_gen_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.fsr3_frame_gen_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.frame_gen.load() == FrameGenFsr3 && !available) {
        std::printf("Frame Generation: unavailable (%s); switched off\n",
                    kept.empty() ? "FSR 3 Frame Generation is not supported on this GPU"
                                 : kept.c_str());
        v.frame_gen = FrameGenOff;
    }
    if (v.frame_gen.load() == FrameGenFsr3) {
        v.frame_gen_multiplier = 2;
    }
}

void ConfigureFsr4FrameGenSupport(bool available, const char* problem) {
    auto& v = Get();
    v.fsr4_frame_gen_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.fsr4_frame_gen_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.frame_gen.load() == FrameGenFsr4 && !available) {
        std::printf("Frame Generation: FSR 4.0.2 unavailable (%s)\n",
                    kept.empty() ? "not supported on this GPU" : kept.c_str());
        v.frame_gen = v.fsr3_frame_gen_supported.load() ? FrameGenFsr3 : FrameGenOff;
    }
    if (v.frame_gen.load() == FrameGenFsr4) {
        v.frame_gen_multiplier = 2;
    }
}

bool FixedRenderSession() {
    const char* size = std::getenv("GOW3_RENDER_RES");
    if (!size || !size[0]) {
        return false;
    }
    // The HDR native-composite session keeps the guest at the output size and changes only
    // host scene proxies at frame boundaries (GOW3_COMPOSITE_NATIVE=1), so its Quality preset
    // is live like the SDR scene-proxy session.
    const char* native = std::getenv("GOW3_COMPOSITE_NATIVE");
    return !(native && native[0] == '1');
}

int RenderPreset() {
    const auto& v = Get();
    return FixedRenderSession() ? v.startup_preset : v.preset.load();
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    // TAA needs the live path (native guest targets): run.sh selects it on restart.
    return FixedRenderSession() &&
        (v.preset != v.startup_preset || v.output_res != v.startup_output_res ||
         (v.upscaler == UpscalerOff) != (v.startup_upscaler == UpscalerOff) ||
         ((v.upscaler == UpscalerTaa || v.upscaler == UpscalerTaau) !=
          (v.startup_upscaler == UpscalerTaa || v.startup_upscaler == UpscalerTaau)));
}

namespace {

void Append(std::string& out, const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (n > 0) {
        out.append(buffer, std::min<size_t>(size_t(n), sizeof(buffer) - 1));
    }
}

const std::string* Find(const KeyValues& values, const std::string& key) {
    for (const auto& [k, value] : values) {
        if (k == key) return &value;
    }
    return nullptr;
}

KeyValues ReadFile() {
    KeyValues values;
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[4096];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (!text.empty() && text[0] != '#' && eq != std::string::npos) {
                values.emplace_back(text.substr(0, eq), text.substr(eq + 1));
            }
        }
        std::fclose(file);
    }
    return values;
}

} // namespace

KeyValues Current() {
    const auto& v = Get();
    std::string text;
    Append(text,
                 "upscaler=%s\npreset=%d\nsharpen=%d\nsharpness=%.2f\njitter=%d\n"
                 "reactive=%d\nobject_motion=%d\nreactive_scale=%.2f\nreactive_threshold=%.2f\nreactive_max=%.2f\n"
                 "debug_view=%d\nshow_fps=%d\ntrophy_names=%d\nfsr4_auto_exposure=%d\nfsr4_invert_jitter=%d\n",
                 UpscalerName(v.upscaler), v.preset.load(), int(v.sharpen.load()),
                 v.sharpness.load(), int(v.jitter.load()), int(v.reactive.load()),
                 int(v.object_motion.load()),
                 v.reactive_scale.load(), v.reactive_threshold.load(), v.reactive_max.load(),
                 v.debug_view.load(), int(v.show_fps.load()), int(v.trophy_names.load()),
                 int(v.fsr4_auto_exposure.load()), int(v.fsr4_invert_jitter.load()));
    Append(text, "output_res=%dx%d\n", OutputWidths[v.output_res], OutputHeights[v.output_res]);
    Append(text,
                 "overlay_fps=%d\noverlay_frametime=%d\noverlay_upscaler=%d\noverlay_gpu=%d\n"
                 "overlay_cpu=%d\noverlay_ram=%d\noverlay_vram=%d\noverlay_frame_gen=%d\n"
                 "overlay_hdr=%d\noverlay_latency=%d\noverlay_scale=%d\noverlay_corner=%d\n"
                 "overlay_opacity=%d\noverlay_layout=%d\nmenu_tab=%d\n",
                 int(v.overlay_items >> 0 & 1), int(v.overlay_items >> 1 & 1), int(v.overlay_items >> 2 & 1),
                 int(v.overlay_items >> 3 & 1), int(v.overlay_items >> 4 & 1), int(v.overlay_items >> 5 & 1),
                 int(v.overlay_items >> 6 & 1), int(v.overlay_items >> 7 & 1), int(v.overlay_items >> 8 & 1),
                 int(v.overlay_items >> 9 & 1), v.overlay_scale.load(), v.overlay_corner.load(),
                 v.overlay_opacity.load(), v.overlay_layout.load(), v.menu_tab.load());
    Append(text,
                 "display_mode=%s\nvsync=%d\nvrr=%d\nreflex=%d\nanti_lag=%d\nfps_limit=%d\nasync_shaders=%d\n"
                 "fsr1=%d\nmovie_fsr1=%d\nrcas=%d\nrcas_strength=%d\n"
                 "movie_rcas=%d\nmovie_rcas_strength=%d\nframes_queued=%d\n"
                 "deferred_readback=%d\nstale_readback=%d\n"
                 "restart_unconfirmed=%d\n",
                 Gow3Graphics::DisplayModeKeys[std::clamp(v.display_mode.load(), 0, 2)].data(),
                 int(v.vsync.load()), int(v.vrr.load()), int(v.reflex.load()), int(v.anti_lag.load()),
                 v.fps_limit.load(), int(v.async_shaders.load()),
                 int(v.fsr1.load()), int(v.movie_fsr1.load()), int(v.rcas.load()),
                 v.rcas_strength.load(), int(v.movie_rcas.load()), v.movie_rcas_strength.load(),
                 v.frames_queued.load(),
                 int(v.deferred_readback.load()), int(v.stale_readback.load()),
                 int(v.restart_unconfirmed.load()));
    Append(text, "hdr=%d\nhdr_peak_nits=%d\nhdr_game_nits=%d\nhdr_game_brightness=%d\n"
                 "hdr_ui_nits=%d\nhdr_tone_mapper=%s\nhdr_movie_autohdr=%d\nhdr_movie_nits=%d\n",
           int(v.hdr.load()), v.hdr_peak_nits.load(), v.hdr_game_nits.load(),
           v.hdr_game_brightness.load(), v.hdr_ui_nits.load(),
           HdrToneMapperName(v.hdr_tone_mapper.load()), int(v.hdr_movie_autohdr.load()),
           v.hdr_movie_nits.load());
    Append(text, "frame_gen=%d\nframe_gen_multiplier=%d\nxess_dll=%s\ndlss_preset=%s\n",
           int(v.frame_gen.load()), v.frame_gen_multiplier.load(), v.xess_dll.c_str(),
           DlssPresetName(v.dlss_preset.load()));
    Append(text, "render_percent=%d\n", v.render_percent.load());
    // Read by run.sh at start.
    Append(text, "live_resolution=%s\n", v.live_resolution < 0 ? "auto"
                                                  : v.live_resolution ? "1" : "0");
    static const char* const shortcuts[] = {"lt_r3", "view_menu", "keyboard", "custom"};
    Append(text, "menu_shortcut=%s\n", shortcuts[std::clamp(v.menu_shortcut.load(), 0, 3)]);
    Append(text, "close_shortcut=%d\n", int(v.close_shortcut.load()));
    Append(text, "fade_distance=%d\nsun_shadow_distance=%d\nlight_shadow_distance=%d\n", v.fade_distance.load(),
           v.sun_shadow_distance.load(), v.light_shadow_distance.load());
    Append(text, "mouse=%d\nmouse_sens=%.2f\nmouse_invert=%d\nprompts=%s\nstick_speed=%.2f\n",
           int(v.mouse.load()), v.mouse_sens.load(), int(v.mouse_invert.load()), PromptsName(v.prompts),
           v.stick_speed.load());
    Append(text, "mouse_aim_sens=%.2f\nmouse_vertical=%.2f\nmouse_invert_x=%d\nvibration=%d\n",
           v.mouse_aim_sens.load(), v.mouse_vertical.load(), int(v.mouse_invert_x.load()),
           int(v.vibration.load()));
    Append(text, "gyro=%d\ngyro_sens=%.2f\ngyro_vertical=%.2f\ngyro_invert=%d\n"
                 "gyro_deadzone=%.3f\ngyro_smoothing=%.2f\n",
           int(v.gyro.load()), v.gyro_sens.load(), v.gyro_vertical.load(), int(v.gyro_invert.load()),
           v.gyro_deadzone.load(), v.gyro_smoothing.load());
    {
        std::scoped_lock lock{ControlsMutex()};
        text += "pad_map=" + v.pad_map + "\nkey_map=" + v.key_map + "\nmouse_map=" + v.mouse_map + "\n";
        text += "menu_pad=" + v.menu_pad + "\nmenu_key=" + v.menu_key + "\n";
    }
    KeyValues values;
    for (size_t at = 0; at < text.size();) {
        const size_t line_end = text.find('\n', at);
        const std::string line = text.substr(at, line_end - at);
        const size_t eq = line.find('=');
        values.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        at = line_end + 1;
    }
    return values;
}

void Save() {
    // Keys the in-game menu left alone since the game last read or wrote the file keep the
    // file's value: the launcher may have changed them while the game ran (it used to be
    // overwritten with the game's older value, e.g. a 165 FPS limit after choosing 60).
    const KeyValues ours = Current();
    const KeyValues file_values = ReadFile();
    std::string text = "# Uncharted settings (launcher and in-game menu: Insert / R3+L2)\n";
    for (const auto& [key, value] : ours) {
        const std::string* base = Find(synced, key);
        const std::string* theirs = Find(file_values, key);
        text += key + "=" + (base && *base == value && theirs ? *theirs : value) + "\n";
    }
    for (const auto& [key, value] : file_values) {
        if (!Find(ours, key)) {
            text += key + "=" + value + "\n";
        }
    }
    // gow3 (Supermedo/uncharted_pc #605, poncho-ajmv): the launcher and the in-game menu can
    // read this file while it is written. Write a complete sibling temporary file, then replace
    // the destination; on any failure the previous settings stay intact and no temporary file is
    // left behind. A unique name avoids a collision between two saves or processes.
    const std::string path = Path();
    static std::atomic<unsigned> save_serial{0};
#ifdef _WIN32
    const unsigned long process_id = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long process_id = static_cast<unsigned long>(getpid());
#endif
    const std::string temporary =
        path + ".tmp." + std::to_string(process_id) + "." +
        std::to_string(save_serial.fetch_add(1, std::memory_order_relaxed));
    FILE* file = std::fopen(temporary.c_str(), "wb");
    if (!file) {
        std::printf("Settings: cannot write %s\n", path.c_str());
        return;
    }
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool closed = std::fclose(file) == 0;
    if (!written || !closed) {
        std::remove(temporary.c_str());
        std::printf("Settings: cannot write %s\n", path.c_str());
        return;
    }
#ifdef _WIN32
    if (!MoveFileExA(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const unsigned long error = static_cast<unsigned long>(GetLastError());
        DeleteFileA(temporary.c_str());
        std::printf("Settings: cannot replace %s (error %lu)\n", path.c_str(), error);
        return;
    }
#else
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
        std::remove(temporary.c_str());
        std::printf("Settings: cannot replace %s\n", path.c_str());
        return;
    }
#endif
    synced = ours;
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {"Native AA", "Quality", "Balanced",
                                                       "Performance", "Ultra Performance"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {
        "off", "fsr3", "fsr4", "fsr4lite", "fsr4v07", "taa", "dlss", "xess", "ditto", "taau"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

const char* DlssPresetName(int preset) {
    switch (preset) {
    case DlssPresetE: return "e";
    case DlssPresetF: return "f";
    case DlssPresetJ: return "j";
    case DlssPresetK: return "k";
    case DlssPresetL: return "l";
    case DlssPresetM: return "m";
    default: return "default";
    }
}

int ParseDlssPreset(const std::string& value) {
    std::string text = value;
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    if (text == "e" || text == "5") return DlssPresetE;
    if (text == "f" || text == "6") return DlssPresetF;
    if (text == "j" || text == "10") return DlssPresetJ;
    if (text == "k" || text == "11") return DlssPresetK;
    if (text == "l" || text == "12") return DlssPresetL;
    if (text == "m" || text == "13") return DlssPresetM;
    return DlssPresetDefault;
}

const char* FrameGenProviderName(int provider) {
    static constexpr const char* names[FrameGenProviderCount] = {"off", "dlss", "fsr3", "off",
                                                                  "fsr4"};
    return names[std::clamp(provider, 0, FrameGenProviderCount - 1)];
}

int ParseFrameGenProvider(const std::string& value) {
    if (value == "dlss") return FrameGenDlss;
    if (value == "fsr3") return FrameGenFsr3;
    if (value == "fsr4") return FrameGenFsr4;
    return FrameGenOff;
}

} // namespace Gow3Settings

extern "C" unsigned gow3gpu_controls_generation(void) {
    return Gow3Settings::Get().controls_generation;
}

extern "C" void gow3gpu_controls_get(Gow3Controls* out) {
    const auto& v = Gow3Settings::Get();
    {
        std::scoped_lock lock{Gow3Settings::ControlsMutex()};
        std::snprintf(out->pad_map, sizeof(out->pad_map), "%s", v.pad_map.c_str());
        std::snprintf(out->key_map, sizeof(out->key_map), "%s", v.key_map.c_str());
        std::snprintf(out->mouse_map, sizeof(out->mouse_map), "%s", v.mouse_map.c_str());
    }
    out->mouse = v.mouse ? 1 : 0;
    out->mouse_invert = v.mouse_invert ? 1 : 0;
    out->prompts = v.prompts;
    out->mouse_sens = v.mouse_sens;
    out->stick_speed = v.stick_speed;
    out->gyro = v.gyro ? 1 : 0;
    out->gyro_invert = v.gyro_invert ? 1 : 0;
    out->gyro_sens = v.gyro_sens;
    out->gyro_vertical = v.gyro_vertical;
    out->gyro_deadzone = v.gyro_deadzone;
    out->gyro_smoothing = v.gyro_smoothing;
}

extern "C" float gow3gpu_controls_mouse_sens(void) {
    return Gow3Settings::Get().mouse_sens;
}

extern "C" int gow3gpu_controls_mouse_invert(void) {
    return Gow3Settings::Get().mouse_invert ? 1 : 0;
}

extern "C" float gow3gpu_controls_mouse_aim_sens(void) {
    return Gow3Settings::Get().mouse_aim_sens;
}

extern "C" float gow3gpu_controls_mouse_vertical(void) {
    return Gow3Settings::Get().mouse_vertical;
}

extern "C" int gow3gpu_controls_mouse_invert_x(void) {
    return Gow3Settings::Get().mouse_invert_x ? 1 : 0;
}

extern "C" int gow3gpu_controls_vibration(void) {
    return Gow3Settings::Get().vibration ? 1 : 0;
}

extern "C" float gow3gpu_controls_stick_speed(void) {
    return Gow3Settings::Get().stick_speed;
}

extern "C" int gow3gpu_settings_fade_distance(void) {
    return Gow3Settings::Get().fade_distance;
}

extern "C" int gow3gpu_settings_sun_shadow_distance(void) {
    return Gow3Settings::Get().sun_shadow_distance;
}

extern "C" int gow3gpu_settings_light_shadow_distance(void) {
    return Gow3Settings::Get().light_shadow_distance;
}
