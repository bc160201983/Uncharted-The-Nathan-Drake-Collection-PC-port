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
    // GPU movie FSR 1 effective source: a presented 2560x1600 movie (2560x1440 picture)
    // downscales to 1920x1200 (1920x1080 picture, bars kept) before EASU to the window; a 4K
    // presentation reduces to 1920x1080; stretched movies reduce to native size; a presentation
    // already at native picture scale needs no downsample.
    int eff_w = 0, eff_h = 0;
    assert(G::MovieEffectiveSource(1920, 1080, 2560, 1600, false, eff_w, eff_h) &&
           eff_w == 1920 && eff_h == 1200);
    assert(G::MovieEffectiveSource(1920, 1080, 3840, 2160, false, eff_w, eff_h) &&
           eff_w == 1920 && eff_h == 1080);
    assert(G::MovieEffectiveSource(1920, 1080, 2560, 1600, true, eff_w, eff_h) &&
           eff_w == 1920 && eff_h == 1080);
    assert(!G::MovieEffectiveSource(1920, 1080, 1920, 1080, false, eff_w, eff_h));
    assert(!G::MovieEffectiveSource(1920, 1080, 1920, 1200, false, eff_w, eff_h));
    assert(!G::MovieEffectiveSource(0, 1080, 2560, 1600, false, eff_w, eff_h));
    // The movie pass runs when the source is smaller than the window (EASU), or at the same
    // size only for movie RCAS; global FSR 1 upscaling the final frame takes precedence.
    assert(G::MovieFsrRuns(true, true, false, 1920, 1200, 2560, 1600, false));
    assert(!G::MovieFsrRuns(false, true, false, 1920, 1200, 2560, 1600, false));
    assert(!G::MovieFsrRuns(true, false, false, 1920, 1200, 2560, 1600, false));
    assert(!G::MovieFsrRuns(true, true, true, 1920, 1200, 2560, 1600, false));
    assert(!G::MovieFsrRuns(true, true, false, 1920, 1080, 1920, 1080, false));
    assert(G::MovieFsrRuns(true, true, false, 1920, 1080, 1920, 1080, true));
    assert(!G::MovieFsrRuns(true, true, false, 2560, 1600, 1920, 1080, true));
    assert(G::EffectiveFps(0, 120) == 120 && G::EffectiveFps(240, 120) == 120 && G::EffectiveFps(60, 240) == 60);
    // Presentation is capped independently from the engine's simulation rate.
    assert(G::PresentLimit(120) == 120 && G::PresentLimit(240) == G::MaxFpsLimit);
    assert(G::PresentLimit(0) == G::MaxFpsLimit);
    assert(G::PresentLimit(G::MaxFpsLimit + 1) == G::MaxFpsLimit);
    assert(G::PresentLimit(30) == 30);

    const char* path = "graphics-settings-test.ini";
    {
        std::ofstream out(path);
        out << "display_mode=borderless\nvsync=0\nfps_limit=240\nasync_shaders=0\n"
               "render_resolution=1440p\nengine_fps=240\ndeferred_readback=0\nstale_readback=1\n"
               "fsr1=1\nmovie_fsr1=1\nrcas=0\nrcas_strength=40\nmovie_rcas=0\n"
               "movie_rcas_strength=50\nframes_queued=2\n";
    }
    SetTestEnv("GOW3_CONFIG", path);
    SetTestEnv("GOW3_ASYNC_SHADERS", "");
    auto& v = Gow3Settings::Get();
    assert(!Gow3Settings::MovieDetectionActive());
    Gow3Settings::Load();
    assert(v.display_mode == G::Borderless && !v.vsync && v.fps_limit == G::MaxFpsLimit && !v.async_shaders);
    assert(v.render_resolution == 3 && v.engine_fps == 240 && !v.deferred_readback && v.stale_readback);
    assert(v.fsr1 && v.movie_fsr1 && !v.rcas && v.rcas_strength == 40 && !v.movie_rcas &&
           v.movie_rcas_strength == 50 && v.frames_queued == 2);
    assert(Gow3Settings::MovieDetectionActive());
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
    for (const char* line : {"display_mode=borderless\n", "vsync=0\n", "fps_limit=60\n", "async_shaders=0\n",
                             "render_resolution=1440p\n", "engine_fps=240\n", "deferred_readback=0\n",
                             "stale_readback=1\n", "fsr1=1\n", "movie_fsr1=1\n", "rcas=0\n", "rcas_strength=40\n",
                             "movie_rcas=0\n", "movie_rcas_strength=50\n", "frames_queued=2\n"}) {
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
    // Movie-only FSR 1 is independent of the game's upscaler (a temporal upscaler does not
    // clear it); GOW3_MOVIE_FSR1 / GOW3_MOVIE_FSR override the ini at start.
    {
        std::ofstream out(path);
        out << "movie_fsr1=0\nupscaler=fsr3\nfsr1=0\n";
    }
    SetTestEnv("GOW3_MOVIE_FSR1", "");
    SetTestEnv("GOW3_MOVIE_FSR", "");
    Gow3Settings::Load();
    assert(!v.movie_fsr1 && !Gow3Settings::MovieDetectionActive() &&
           v.upscaler == Gow3Settings::UpscalerFsr3);
    SetTestEnv("GOW3_MOVIE_FSR1", "1");
    Gow3Settings::Load();
    assert(v.movie_fsr1 && Gow3Settings::MovieDetectionActive() &&
           v.upscaler == Gow3Settings::UpscalerFsr3);
    SetTestEnv("GOW3_MOVIE_FSR1", "0");
    Gow3Settings::Load();
    assert(!v.movie_fsr1 && !Gow3Settings::MovieDetectionActive());
    SetTestEnv("GOW3_MOVIE_FSR1", "");
    SetTestEnv("GOW3_MOVIE_FSR", "1");
    Gow3Settings::Load();
    assert(v.movie_fsr1 && Gow3Settings::MovieDetectionActive());
    SetTestEnv("GOW3_MOVIE_FSR", "");
    Gow3Settings::Load();  // file still says 0, and no override now
    assert(!v.movie_fsr1 && !Gow3Settings::MovieDetectionActive());
    v.movie_fsr1 = true;   // a menu change after the load
    Gow3Settings::Save();
    assert(Read(path).find("movie_fsr1=1\n") != std::string::npos);
    // Movie sharpening (movie RCAS) is separate from gameplay/final-image RCAS.
    {
        std::ofstream out(path);
        out << "rcas=0\nrcas_strength=40\nmovie_rcas=1\nmovie_rcas_strength=25\n";
    }
    SetTestEnv("GOW3_MOVIE_RCAS", "");
    SetTestEnv("GOW3_MOVIE_RCAS_STRENGTH", "");
    Gow3Settings::Load();
    assert(!v.rcas && v.rcas_strength == 40 && v.movie_rcas && v.movie_rcas_strength == 25);
    SetTestEnv("GOW3_MOVIE_RCAS", "0");
    SetTestEnv("GOW3_MOVIE_RCAS_STRENGTH", "125");
    Gow3Settings::Load();
    assert(!v.movie_rcas && v.movie_rcas_strength == 75);
    SetTestEnv("GOW3_MOVIE_RCAS", "");
    SetTestEnv("GOW3_MOVIE_RCAS_STRENGTH", "");
    std::remove(path);
    std::puts("PASS: graphics settings");
}
