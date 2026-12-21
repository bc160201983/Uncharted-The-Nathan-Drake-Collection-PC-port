#include "test_environment.h"
// gow3.ini graphics keys (gow3_settings.cpp, gow3_graphics.h).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include "gow3_graphics.h"
#include "gow3_settings.h"

namespace G = Gow3Graphics;

static std::string Read(const char* path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    assert(G::ParseDisplayMode("borderless") == G::Borderless && G::ParseDisplayMode("bogus") == G::Windowed);
    assert(G::ParseFpsLimit(240) == G::MaxFpsLimit && G::ParseFpsLimit(75) == 75);
    assert(G::ParseResolution("1440p") == 3 && G::ParseResolution("8K") == 0);
    assert(G::ParseEngineFps(240) == 240 && G::ParseEngineFps(90) == 120);
    assert(G::ParseFramesQueued(2) == 2 && G::ParseFramesQueued(0) == 0 && G::ParseFramesQueued(5) == 1);
    assert(G::ParseRcasStrength(100) == 100 && G::ParseRcasStrength(101) == 75 && G::ParseRcasStrength(-1) == 75);
    assert(G::RcasAttenuation(100) == 0.0f && G::RcasAttenuation(0) == 2.0f && G::RcasAttenuation(75) == 0.5f);
    assert(G::FsrPassRuns(true, false, 1280, 720, 2560, 1440) && !G::FsrPassRuns(false, false, 1280, 720, 2560, 1440));
    assert(G::FsrPassRuns(false, true, 1920, 1080, 1920, 1080) && !G::FsrPassRuns(true, false, 1920, 1080, 1920, 1080));
    assert(!G::FsrPassRuns(true, true, 2560, 1440, 1920, 1080));  // larger image: regular scaling
    assert(G::EffectiveFps(0, 120) == 120 && G::EffectiveFps(240, 120) == 120 && G::EffectiveFps(60, 240) == 60);
    // Presentation is capped independently from the engine's simulation rate.
    assert(G::PresentLimit(120) == 120 && G::PresentLimit(240) == G::MaxFpsLimit);
    assert(G::PresentLimit(0) == G::MaxFpsLimit);
    assert(G::PresentLimit(G::MaxFpsLimit + 1) == G::MaxFpsLimit);
    assert(G::PresentLimit(30) == 30);

    const char* path = "graphics-settings-test.ini";
    {
        std::ofstream out(path);
        out << "display_mode=borderless\nvsync=0\nanti_lag=1\nfps_limit=240\nasync_shaders=0\n"
               "render_resolution=1440p\nengine_fps=240\ndeferred_readback=0\nstale_readback=1\n"
               "fsr1=1\nrcas=0\nrcas_strength=40\nframes_queued=2\n";
    }
    SetTestEnv("GOW3_CONFIG", path);
    SetTestEnv("GOW3_ASYNC_SHADERS", "");
    auto& v = Gow3Settings::Get();
    Gow3Settings::Load();
    assert(v.display_mode == G::Borderless && !v.vsync && v.anti_lag && v.fps_limit == G::MaxFpsLimit && !v.async_shaders);
    assert(v.render_resolution == 3 && v.engine_fps == 240 && !v.deferred_readback && v.stale_readback);
    assert(v.fsr1 && !v.rcas && v.rcas_strength == 40 && v.frames_queued == 2);
    assert(!Gow3Settings::GraphicsNeedRestart());
    assert(v.applied_engine_fps == 240);  // no GOW3_ENGINE_FPS: the configured rate
    SetTestEnv("GOW3_ENGINE_FPS", "60");    // run.py: the frame rate patch did not apply
    Gow3Settings::Load();
    assert(v.engine_fps == 240 && v.applied_engine_fps == 60 && !Gow3Settings::GraphicsNeedRestart());
    SetTestEnv("GOW3_ENGINE_FPS", "");
    v.engine_fps = 120;
    assert(!Gow3Settings::GraphicsNeedRestart());
    v.deferred_readback = true;
    assert(Gow3Settings::GraphicsNeedRestart());
    v.deferred_readback = false;
    v.fps_limit = 60;  // live: no restart because of it
    v.engine_fps = 240;
    assert(!Gow3Settings::GraphicsNeedRestart());

    Gow3Settings::Save();
    const std::string saved = Read(path);
    for (const char* line : {"display_mode=borderless\n", "vsync=0\n", "anti_lag=1\n", "fps_limit=60\n", "async_shaders=0\n",
                             "render_resolution=1440p\n", "engine_fps=240\n", "deferred_readback=0\n",
                             "stale_readback=1\n", "fsr1=1\n", "rcas=0\n", "rcas_strength=40\n",
                             "frames_queued=2\n"}) {
        assert(saved.find(line) != std::string::npos);
    }

    {
        std::ofstream out(path);
        out << "display_mode=huge\nfps_limit=7\nrender_resolution=8K\nengine_fps=1\n"
               "rcas_strength=250\nframes_queued=9\n";
    }
    SetTestEnv("GOW3_ASYNC_SHADERS", "1");  // the environment still wins at start
    v.async_shaders = false;
    Gow3Settings::Load();
    assert(v.display_mode == G::Windowed && v.fps_limit == 60 && v.render_resolution == 0 && v.engine_fps == 120);
    assert(v.rcas_strength == 75 && v.frames_queued == 1);
    assert(v.async_shaders);
    {
        std::ofstream out(path);
        out << "cheat_double_jumps=1\ncheat_very_hard=1\n";
    }
    Gow3Settings::Load();
    Gow3Settings::Save();
    const std::string cheats = Read(path);
    assert(cheats.find("cheat_double_jumps=1\n") != std::string::npos);
    assert(cheats.find("cheat_very_hard=1\n") != std::string::npos);
    // Temporal upscalers are TAA-equivalent: a stale fsr1=1 is cleared on load.
    {
        std::ofstream out(path);
        out << "upscaler=fsr3\nfsr1=1\ntaa=1\n";
    }
    SetTestEnv("GOW3_UPSCALER", "");
    SetTestEnv("GOW3_FSR1", "");
    Gow3Settings::Load();
    assert(v.upscaler == Gow3Settings::UpscalerFsr3 && !v.fsr1);
    // Unified Upscaling picker state: temporal upscalers clear FSR 1/TAA; TAA combines with
    // Off or FSR 1 only.
    Gow3Settings::ApplyUpscaling(true, Gow3Settings::UpscalerDlss);
    assert(v.upscaler == Gow3Settings::UpscalerDlss && !v.fsr1);
    Gow3Settings::ApplyUpscaling(true, Gow3Settings::UpscalerTaa);
    assert(v.upscaler == Gow3Settings::UpscalerTaa && v.fsr1);
    Gow3Settings::ApplyUpscaling(false, Gow3Settings::UpscalerTaa);
    assert(v.upscaler == Gow3Settings::UpscalerTaa && !v.fsr1);
    Gow3Settings::ApplyUpscaling(true, Gow3Settings::UpscalerOff);
    assert(v.upscaler == Gow3Settings::UpscalerOff && v.fsr1);
    Gow3Settings::ApplyUpscaling(true, Gow3Settings::UpscalerFsr3);
    assert(v.upscaler == Gow3Settings::UpscalerFsr3 && !v.fsr1);
    // DLSS 4.5 (file version 310.x): AA sharpening and RCAS are effectively off/0 while DLSS
    // is selected, and stored preferences return for other upscalers.
    assert(Gow3Settings::IsDlss45Version(310) && !Gow3Settings::IsDlss45Version(3));
    v.upscaler = Gow3Settings::UpscalerDlss;
    v.sharpen = true;
    v.sharpness = 0.3f;
    v.rcas = true;
    v.rcas_strength = 75;
    Gow3Settings::ConfigureDlssSupport(true, nullptr, true);
    // AA sharpening applies to temporal upscalers only: TAA, FSR 1 and Off have none.
    for (int upscaler : {Gow3Settings::UpscalerOff, Gow3Settings::UpscalerTaa}) {
        v.upscaler = upscaler;
        v.fsr1 = true;  // FSR 1 + TAA/Off: the spatial FSR 1 leg has no AA sharpening
        assert(!Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.0f);
        v.fsr1 = false;
    }
    v.upscaler = Gow3Settings::UpscalerFsr3;
    assert(Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.3f);
    v.upscaler = Gow3Settings::UpscalerFsr4;
    assert(Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.3f);
    v.upscaler = Gow3Settings::UpscalerFsr411;
    assert(Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.3f);
    v.upscaler = Gow3Settings::UpscalerDlss;
    assert(Gow3Settings::Dlss45Active());
    assert(!Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.0f);
    assert(!Gow3Settings::RcasActive() && Gow3Settings::EffectiveRcasStrength() == 0);
    v.upscaler = Gow3Settings::UpscalerFsr4;
    assert(!Gow3Settings::Dlss45Active());
    assert(Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.3f);
    assert(Gow3Settings::RcasActive() && Gow3Settings::EffectiveRcasStrength() == 75);
    v.upscaler = Gow3Settings::UpscalerDlss;
    Gow3Settings::ConfigureDlssSupport(true, nullptr, false);
    assert(!Gow3Settings::Dlss45Active());
    assert(Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.3f);
    assert(Gow3Settings::RcasActive() && Gow3Settings::EffectiveRcasStrength() == 75);
    v.sharpen = false;
    v.rcas = false;
    assert(!Gow3Settings::SharpenActive() && Gow3Settings::EffectiveSharpness() == 0.0f);
    assert(!Gow3Settings::RcasActive() && Gow3Settings::EffectiveRcasStrength() == 0);
    // A saved reflex=0 plus an active Frame Generation provider still enables Reflex; the
    // control unlocks when Frame Generation is turned off.
    {
        std::ofstream out(path);
        out << "reflex=0\nframe_gen=1\nupscaler=dlss\n";
    }
    Gow3Settings::Load();
    assert(!v.reflex && v.frame_gen == Gow3Settings::FrameGenDlss);
    assert(Gow3Settings::FrameGenSelected());
    Gow3Settings::ConfigureFrameGenSupport(true, nullptr, 3);
    assert(Gow3Settings::FrameGenActive() && Gow3Settings::ReflexActive());
    v.frame_gen = Gow3Settings::FrameGenOff;
    assert(!Gow3Settings::FrameGenSelected() && !Gow3Settings::ReflexActive());
    // Gyro options: same ranges as the launcher and the in-game Controls tab (gow3_settings.h).
    {
        std::ofstream out(path);
        out << "gyro_sens=9.0\ngyro_vertical=5.0\ngyro_deadzone=1.0\ngyro_smoothing=1.5\n";
    }
    SetTestEnv("GOW3_GYRO_SENS", "");
    SetTestEnv("GOW3_GYRO_VERTICAL", "");
    Gow3Settings::Load();
    assert(v.gyro_sens == Gow3Settings::GyroSensMax);
    assert(v.gyro_vertical == Gow3Settings::GyroVerticalMax);
    assert(v.gyro_deadzone == Gow3Settings::GyroDeadzoneMax);
    assert(v.gyro_smoothing == Gow3Settings::GyroSmoothingMax);
    SetTestEnv("GOW3_GYRO_SENS", "0.01");
    SetTestEnv("GOW3_GYRO_VERTICAL", "0.01");
    Gow3Settings::Load();
    assert(v.gyro_sens == Gow3Settings::GyroSensMin);
    assert(v.gyro_vertical == Gow3Settings::GyroVerticalMin);
    SetTestEnv("GOW3_GYRO_SENS", "");
    SetTestEnv("GOW3_GYRO_VERTICAL", "");
    std::remove(path);
    std::puts("PASS: graphics settings");
}
