#include "test_environment.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Saved FSR 4 choices must be safe before the first rendered frame on older GPUs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include "gow3_settings.h"

int main() {
    using namespace Gow3Settings;
    const char* path = "upscaler-support-test.ini";
    SetTestEnv("GOW3_CONFIG", path);
    SetTestEnv("GOW3_UPSCALER", nullptr);
    SetTestEnv("GOW3_UPSCALE_PRESET", nullptr);
    SetTestEnv("GOW3_RENDER_RES", nullptr);
    auto& s = Get();
    // Anti-aliasing sharpening applies to every temporal provider except TAA/Off, XeSS included.
    assert(!UpscalerSharpens(UpscalerOff));
    assert(!UpscalerSharpens(UpscalerTaa));
    assert(UpscalerSharpens(UpscalerFsr3));
    assert(UpscalerSharpens(UpscalerFsr4));
    assert(UpscalerSharpens(UpscalerFsr411));
    assert(UpscalerSharpens(UpscalerDlss));
    assert(UpscalerSharpens(UpscalerXess));
    // Shared XeSS DLL name validation (settings and loader agree on the accepted names and limit).
    assert(IsXessDllName("libxess.dll") && IsXessDllName("libxess-3.0.2.dll"));
    assert(IsVersionedXessDllName("libxess-3.0.2.dll") && !IsVersionedXessDllName("libxess.dll"));
    assert(!IsXessDllName("libxess_fg.dll") && !IsXessDllName("../evil.dll") &&
           !IsXessDllName("sub/libxess-3.0.2.dll"));
    const std::string too_long = "libxess-" + std::string(70, '1') + ".dll";
    assert(too_long.size() > 80 && !IsXessDllName(too_long) && !IsVersionedXessDllName(too_long));
    s.upscaler = UpscalerTaa;
    s.preset = Performance;
    assert(RenderPreset() == NativeAA && s.preset == Performance);
    Save();
    s.upscaler = UpscalerOff;
    Load();
    assert(s.upscaler == UpscalerTaa && s.preset == Performance);
    assert(RenderPreset() == NativeAA && !ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr3;
    assert(RenderPreset() == Performance);
    for (bool fsr4 : {false, true}) {
        for (bool fsr411 : {false, true}) {
            for (int requested = 0; requested < UpscalerCount; ++requested) {
                FILE* config = std::fopen(path, "w");
                assert(config);
                std::fprintf(config, "upscaler=%s\npreset=3\noutput_res=2560x1440\n",
                             UpscalerName(requested));
                std::fclose(config);
                s.fsr4_problem = nullptr;
                Load();
                assert(s.upscaler == requested);
                ConfigureUpscalerSupport(fsr4, fsr411, "no model files", "no captured assets");
                const bool unsupported = (requested == UpscalerFsr4 && !fsr4) ||
                    (requested == UpscalerFsr411 && !fsr411);
                assert(s.upscaler == (unsupported ? UpscalerFsr3 : requested));
                assert(s.fsr4_supported == fsr4);
                assert(s.fsr411_supported == fsr411);
                assert(bool(s.fsr4_problem.load()) == unsupported);
                if (requested == UpscalerFsr4 && !fsr4) {
                    assert(std::string(s.fsr4_problem.load()).find("no model files") != std::string::npos);
                }
                if (requested == UpscalerFsr411 && !fsr411) {
                    assert(std::string(s.fsr4_problem.load()).find("no captured assets") != std::string::npos);
                }
                assert(s.preset == Performance && s.output_res == 2);
                // Startup patch settings still describe the already applied guest patches.
                assert(s.startup_upscaler == requested);
                ConfigureUpscalerSupport(fsr4, fsr411, "no model files", "no captured assets");
                assert(s.upscaler == (unsupported ? UpscalerFsr3 : requested));
            }
        }
    }
    s.startup_preset = Quality;
    s.startup_upscaler = UpscalerFsr3;
    s.upscaler = UpscalerFsr3;
    s.preset = Performance;
    assert(RenderPreset() == Performance && !ResolutionNeedsRestart());
    SetTestEnv("GOW3_RENDER_RES", "1706x960");
    assert(RenderPreset() == Quality && ResolutionNeedsRestart());
    s.preset = Quality;
    assert(!ResolutionNeedsRestart());
    s.upscaler = UpscalerOff;
    assert(ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr4;
    assert(!ResolutionNeedsRestart()); // provider change at the same patched size is live
    s.upscaler = UpscalerTaa;          // TAA needs native guest targets
    assert(ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr4;
    const int output = s.startup_output_res;
    s.output_res = (output + 1) % OutputCount;
    assert(ResolutionNeedsRestart());
    s.output_res = output;
    SetTestEnv("GOW3_RENDER_RES", "");
    assert(!FixedRenderSession() && !ResolutionNeedsRestart());
    SetTestEnv("GOW3_RENDER_RES", nullptr);

    // XeSS: a saved choice falls back to FSR 3.1 without libxess.dll/features, and stays when
    // supported. The XeSS runtime/model picker persists a side-by-side libxess-<version>.dll.
    {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "upscaler=xess\npreset=1\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerXess);
        assert(std::strcmp(UpscalerName(UpscalerXess), "xess") == 0);
        ConfigureXessSupport(false, "libxess.dll missing");
        assert(s.upscaler == UpscalerFsr3 && !s.xess_supported);
        assert(s.xess_problem.load() && std::strcmp(s.xess_problem.load(), "libxess.dll missing") == 0);
        Load();
        assert(s.upscaler == UpscalerXess);
        ConfigureXessSupport(true, nullptr);
        assert(s.upscaler == UpscalerXess && s.xess_supported && !s.xess_problem.load());
        FILE* xess = std::fopen(path, "w");
        assert(xess);
        std::fprintf(xess, "xess_dll=libxess-2.1.1.dll\n");
        std::fclose(xess);
        Load();
        assert(s.xess_dll == "libxess-2.1.1.dll" && s.startup_xess_dll == s.xess_dll);
        SetTestEnv("GOW3_XESS_DLL", "libxess-3.0.2.dll");
        Load();
        assert(s.xess_dll == "libxess-3.0.2.dll");
        SetTestEnv("GOW3_XESS_DLL", nullptr);
        xess = std::fopen(path, "w");
        assert(xess);
        std::fprintf(xess, "xess_dll=../evil.dll\n");
        std::fclose(xess);
        Load();
        assert(s.xess_dll == "libxess-3.0.2.dll");  // invalid name ignored
        xess = std::fopen(path, "w");
        assert(xess);
        std::fprintf(xess, "xess_dll=default\n");
        std::fclose(xess);
        Load();
        assert(s.xess_dll.empty());
        xess = std::fopen(path, "w");
        assert(xess);
        std::fprintf(xess, "xess_dll=libxess_fg.dll\n");
        std::fclose(xess);
        Load();
        assert(s.xess_dll.empty());  // Frame Generation/XeLL DLLs are not selectable as SR
    // Frame Generation is a provider picker (0 Off, 1 DLSS, 2 FSR 3), off by default; old
    // frame_gen=1 means DLSS, the multiplier is 2..8 and capped by the provider.
    {
        assert(FrameGenOff == 0 && FrameGenDlss == 1 && FrameGenFsr3 == 2);
        s.frame_gen = FrameGenOff;
        s.frame_gen_multiplier = 2;
        s.upscaler = UpscalerDlss;
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "frame_gen=1\nframe_gen_multiplier=8\nupscaler=dlss\n");
        std::fclose(config);
        Load();
        assert(s.frame_gen == FrameGenDlss && s.frame_gen_multiplier == 8);
        ConfigureFrameGenSupport(true, nullptr, 3);
        assert(s.dlss_frame_gen_supported && s.dlss_frame_gen_max_multiplier == 4);
        assert(s.frame_gen_multiplier == 4);  // clamped to what the provider supports
        assert(FrameGenActive());
        ConfigureFrameGenSupport(false, "missing", 0);
        assert(s.frame_gen == FrameGenOff && !FrameGenSelected());
        // AMD FSR 3 Frame Generation is a 2x provider: it needs an upscaler/AA other than Off
        // and forces the multiplier to 2.
        config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "frame_gen=fsr3\nframe_gen_multiplier=8\nupscaler=fsr3\n");
        std::fclose(config);
        ConfigureFsr3FrameGenSupport(true, nullptr);
        Load();
        assert(s.frame_gen == FrameGenFsr3 && s.frame_gen_multiplier == 2);
        assert(ActiveFrameGenProvider() == FrameGenFsr3 && FrameGenActive());
        s.upscaler = UpscalerOff;
        assert(ActiveFrameGenProvider() < 0 && !FrameGenActive());
        s.upscaler = UpscalerTaa;
        assert(ActiveFrameGenProvider() == FrameGenFsr3);
        // Without an available FSR 3 Frame Generation the setting is switched off.
        ConfigureFsr3FrameGenSupport(false, "not supported on this GPU");
        assert(s.frame_gen == FrameGenOff && !FrameGenActive());
        // The provider names round-trip, and the old numeric values still parse.
        assert(ParseFrameGenProvider("dlss") == FrameGenDlss &&
               ParseFrameGenProvider("fsr3") == FrameGenFsr3 &&
               ParseFrameGenProvider("off") == FrameGenOff);
        assert(std::strcmp(FrameGenProviderName(FrameGenDlss), "dlss") == 0 &&
               std::strcmp(FrameGenProviderName(FrameGenFsr3), "fsr3") == 0);
        config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "frame_gen=0\nframe_gen_multiplier=1\n");
        std::fclose(config);
        Load();
        assert(s.frame_gen == FrameGenOff && s.frame_gen_multiplier == 2);
        config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "frame_gen=1\nframe_gen_multiplier=99\n");
        std::fclose(config);
        Load();
        assert(s.frame_gen == FrameGenDlss && s.frame_gen_multiplier == 8);
        // Reflex is on by default and forced on while a Frame Generation provider is selected;
        // Anti-Lag is off by default and not forced. Turning Frame Generation off unlocks Reflex.
        s.reflex = false;
        s.upscaler = UpscalerDlss;
        ConfigureFrameGenSupport(true, nullptr, 3);
        s.frame_gen = FrameGenDlss;
        assert(FrameGenSelected() && ReflexActive());
        s.frame_gen = FrameGenOff;
        assert(!FrameGenSelected() && !ReflexActive());
        s.frame_gen = FrameGenFsr3;
        s.upscaler = UpscalerOff;
        assert(FrameGenSelected() && !FrameGenActive() && ReflexActive());
        s.frame_gen = FrameGenOff;
        assert(!FrameGenSelected() && !ReflexActive());
        s.reflex = true;
        assert(ReflexActive());
        assert(!Get().anti_lag && !Get().anti_lag_supported);
    }
    std::remove(path);
    std::puts("Upscaler support: saved choices and FSR 3.1 fallback PASS");
}
