#include "test_environment.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Saved FSR 4 choices must be safe before the first rendered frame on older GPUs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "gow3_settings.h"

int main() {
    using namespace Gow3Settings;
    const char* path = "upscaler-support-test.ini";
    SetTestEnv("GOW3_CONFIG", path);
    SetTestEnv("GOW3_UPSCALER", nullptr);
    SetTestEnv("GOW3_UPSCALE_PRESET", nullptr);
    SetTestEnv("GOW3_RENDER_RES", nullptr);
    auto& s = Get();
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
                ConfigureUpscalerSupport(fsr4, fsr411);
                const bool unsupported = (requested == UpscalerFsr4 && !fsr4) ||
                    (requested == UpscalerFsr411 && !(fsr4 && fsr411));
                assert(s.upscaler == (unsupported ? UpscalerFsr3 : requested));
                assert(s.fsr4_supported == fsr4);
                assert(s.fsr411_supported == (fsr4 && fsr411));
                assert(bool(s.fsr4_problem.load()) == unsupported);
                assert(s.preset == Performance && s.output_res == 2);
                // Startup patch settings still describe the already applied guest patches.
                assert(s.startup_upscaler == requested);
                ConfigureUpscalerSupport(fsr4, fsr411);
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
