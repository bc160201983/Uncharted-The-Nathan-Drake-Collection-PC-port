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
    // NVIDIA DLSS driver preset hints: only the current valid E/F CNN and J/K/L/M Transformer
    // SDK values; unknown names revert to the driver default.
    assert(DlssPresetE == 5 && DlssPresetF == 6 && DlssPresetJ == 10 && DlssPresetK == 11 &&
           DlssPresetL == 12 && DlssPresetM == 13);
    assert(std::strcmp(DlssPresetName(ParseDlssPreset("e")), "e") == 0);
    assert(ParseDlssPreset("f") == DlssPresetF && ParseDlssPreset("j") == DlssPresetJ);
    assert(ParseDlssPreset("k") == DlssPresetK && ParseDlssPreset("l") == DlssPresetL);
    assert(ParseDlssPreset("m") == DlssPresetM);
    assert(ParseDlssPreset("K") == DlssPresetK && ParseDlssPreset("11") == DlssPresetK);
    assert(ParseDlssPreset("bad") == DlssPresetDefault);
    SetTestEnv("GOW3_DLSS_PRESET", "k");
    Load();
    assert(s.dlss_preset == DlssPresetK);
    SetTestEnv("GOW3_DLSS_PRESET", nullptr);
    // Anti-aliasing sharpening applies to every temporal provider except TAA/Off, XeSS included.
    assert(!UpscalerSharpens(UpscalerOff));
    assert(!UpscalerSharpens(UpscalerTaa));
    assert(UpscalerSharpens(UpscalerFsr3));
    assert(UpscalerSharpens(UpscalerFsr4));
    assert(UpscalerSharpens(UpscalerFsr4Lite));
    assert(UpscalerSharpens(UpscalerFsr4V07));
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
    assert(RenderPreset() == Performance && s.preset == Performance);
    Save();
    s.upscaler = UpscalerOff;
    Load();
    assert(s.upscaler == UpscalerTaa && s.preset == Performance);
    assert(RenderPreset() == Performance && !ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr3;
    assert(RenderPreset() == Performance);
    s.render_percent = 65;
    Save();
    s.render_percent = 100;
    Load();
    assert(s.render_percent == 65);
    assert(RenderPreset() == Performance);
    s.render_percent = 100;
    Save();
    assert(RenderPreset() == Performance);
    for (bool fsr4 : {false, true}) {
        for (bool fsr4lite : {false, true}) {
            for (bool fsr4v07 : {false, true}) {
            for (int requested = 0; requested < UpscalerCount; ++requested) {
                FILE* config = std::fopen(path, "w");
                assert(config);
                std::fprintf(config, "upscaler=%s\npreset=3\noutput_res=2560x1440\n",
                             UpscalerName(requested));
                std::fclose(config);
                s.fsr4_problem = nullptr;
                Load();
                assert(s.upscaler == requested);
                ConfigureUpscalerSupport(fsr4, fsr4lite, fsr4v07, "official FSR unavailable",
                                         "Lite unavailable", "no model files");
                const bool unsupported =
                    (requested == UpscalerFsr4 && !fsr4) ||
                    (requested == UpscalerFsr4Lite && !fsr4lite) ||
                    (requested == UpscalerFsr4V07 && !fsr4v07);
                assert(s.upscaler == (unsupported ? (fsr4lite ? UpscalerFsr4Lite : UpscalerFsr3)
                                                  : requested));
                assert(s.fsr4_supported == fsr4);
                assert(s.fsr4lite_supported == fsr4lite);
                assert(s.fsr4v07_supported == fsr4v07);
                assert(bool(s.fsr4_problem.load()) == unsupported);
                if (requested == UpscalerFsr4 && !fsr4) {
                    assert(std::string(s.fsr4_problem.load()).find("official FSR unavailable") !=
                           std::string::npos);
                }
                if (requested == UpscalerFsr4Lite && !fsr4lite) {
                    assert(std::string(s.fsr4_problem.load()).find("Lite unavailable") !=
                           std::string::npos);
                }
                if (requested == UpscalerFsr4V07 && !fsr4v07) {
                    assert(std::string(s.fsr4_problem.load()).find("no model files") !=
                           std::string::npos);
                }
                assert(s.preset == Performance && s.output_res == 2);
                // Startup patch settings still describe the already applied guest patches.
                assert(s.startup_upscaler == requested);
                ConfigureUpscalerSupport(fsr4, fsr4lite, fsr4v07, "official FSR unavailable",
                                         "Lite unavailable", "no model files");
                assert(s.upscaler == (unsupported ? (fsr4lite ? UpscalerFsr4Lite : UpscalerFsr3)
                                                  : requested));
            }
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
    // HDR native-composite live proxies keep the guest native; the preset is live too.
    s.preset = Performance;
    SetTestEnv("GOW3_COMPOSITE_NATIVE", "1");
    assert(!FixedRenderSession() && RenderPreset() == Performance && !ResolutionNeedsRestart());
    SetTestEnv("GOW3_COMPOSITE_NATIVE", nullptr);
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
        assert(s.upscaler == (s.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3) &&
               !s.xess_supported);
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
        assert(s.xess_dll.empty());  // Frame Generation DLLs are not selectable as SR
    }

    // DittoSR is an optional FFX-API provider bundled beside the runtime: a saved choice
    // survives loading, falls back when its DLL is absent, and otherwise stays selected.
    {
        assert(std::strcmp(UpscalerName(UpscalerDitto), "ditto") == 0);
        assert(IsTemporalUpscaler(UpscalerDitto));
        assert(UpscalerSharpens(UpscalerDitto));
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "upscaler=ditto\npreset=1\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerDitto);
        ConfigureDittoSupport(false, "dittosr_vk.dll is not installed");
        assert(s.upscaler == (s.fsr4lite_supported ? UpscalerFsr4Lite : UpscalerFsr3));
        assert(!s.ditto_supported.load() && s.ditto_problem.load() &&
               std::strcmp(s.ditto_problem.load(), "dittosr_vk.dll is not installed") == 0);
        Load();
        assert(s.upscaler == UpscalerDitto);
        ConfigureDittoSupport(true, nullptr);
        assert(s.upscaler == UpscalerDitto && s.ditto_supported && !s.ditto_problem.load());
    }

    // Unified upscaling mutual exclusion: FSR 3.1.6/4.1.2/Lite/v07, DLSS and XeSS include temporal AA
    // and force TAA/FSR 1 off; TAA may only combine with Off or FSR 1.
    {
        FILE* config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "upscaler=dlss\nfsr1=1\npreset=3\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerDlss && !s.fsr1);
        for (int temporal : {int(UpscalerFsr3), int(UpscalerFsr4), int(UpscalerFsr4Lite),
                             int(UpscalerFsr4V07),
                             int(UpscalerDlss), int(UpscalerXess), int(UpscalerDitto)}) {
            ApplyUpscaling(true, temporal);
            assert(s.upscaler == temporal && !s.fsr1);
        }
        ApplyUpscaling(true, UpscalerTaa);
        assert(s.upscaler == UpscalerTaa && s.fsr1);  // FSR 1 + TAA
        ApplyUpscaling(true, UpscalerOff);
        assert(s.upscaler == UpscalerOff && s.fsr1);
        ApplyUpscaling(false, UpscalerOff);
        assert(s.upscaler == UpscalerOff && !s.fsr1);
        ApplyUpscaling(false, UpscalerTaa);
        assert(s.upscaler == UpscalerTaa && !s.fsr1);
        // TAA + FSR 1 is a valid saved combination.
        config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "upscaler=taa\nfsr1=1\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerTaa && s.fsr1);
        // Temporal upscaler saved with fsr1=1 is normalized to temporal only.
        config = std::fopen(path, "w");
        assert(config);
        std::fprintf(config, "upscaler=xess\nfsr1=1\n");
        std::fclose(config);
        Load();
        assert(s.upscaler == UpscalerXess && !s.fsr1);
    }

    // Frame Generation is a provider picker (0 Off, 1 DLSS, 2 FSR 3.1.6, 4 FSR 4.0.2), off by default; old
    // frame_gen=1 means DLSS, the multiplier is 2..8 and capped by the provider; legacy XeSS
    // Frame Generation values become Off.
    {
        assert(FrameGenOff == 0 && FrameGenDlss == 1 && FrameGenFsr3 == 2 && FrameGenFsr4 == 4);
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
        // Reported driver cap is recorded, but the chosen multiplier stays available so MFG
        // mods on older GPUs can request 3x+ even when stock NGX reports only 2x.
        assert(s.frame_gen_multiplier == 8);
        assert(FrameGenActive() && FrameGenSelected());
        ConfigureFrameGenSupport(false, "missing", 0);
        assert(s.frame_gen == FrameGenOff && !FrameGenActive() && !FrameGenSelected());
        // Legacy XeSS Frame Generation values become Off and never activate.
        for (const char* legacy : {"frame_gen=3\n", "frame_gen=xess\n", "frame_gen=xefg\n"}) {
            config = std::fopen(path, "w");
            assert(config);
            std::fputs(legacy, config);
            std::fclose(config);
            Load();
            assert(s.frame_gen == FrameGenOff && !FrameGenActive() && !FrameGenSelected());
            assert(ParseFrameGenProvider("xess") == FrameGenOff &&
                   ParseFrameGenProvider("xefg") == FrameGenOff);
        }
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
        // Reflex cannot be turned off while a Frame Generation provider is selected; turning
        // Frame Generation off unlocks it again. AMD Anti-Lag is not forced.
        s.reflex = false;
        s.anti_lag = false;
        s.upscaler = UpscalerDlss;
        ConfigureFrameGenSupport(true, nullptr, 3);
        s.frame_gen = FrameGenDlss;
        assert(FrameGenSelected() && ReflexActive());
        s.frame_gen = FrameGenOff;
        assert(!FrameGenSelected() && !ReflexActive());
        s.frame_gen = FrameGenFsr3;
        s.upscaler = UpscalerOff;
        assert(FrameGenSelected() && ReflexActive());
        assert(!s.anti_lag);
        s.frame_gen = FrameGenOff;
        assert(!FrameGenSelected() && !ReflexActive());
        s.reflex = true;
        assert(ReflexActive());

        // ActiveFrameGenProvider follows the support flags only: Frame Generation is independent
        // of the upscaler/AA choice, including Off.
        ConfigureFrameGenSupport(true, nullptr, 3);
        ConfigureFsr3FrameGenSupport(true, nullptr);
        s.frame_gen = FrameGenDlss;
        for (int temporal : {int(UpscalerOff), int(UpscalerFsr3), int(UpscalerFsr4), int(UpscalerFsr4Lite),
                             int(UpscalerFsr4V07), int(UpscalerTaa), int(UpscalerDlss),
                             int(UpscalerXess), int(UpscalerDitto)}) {
            s.upscaler = temporal;
            assert(ActiveFrameGenProvider() == FrameGenDlss && FrameGenActive());
        }
        s.frame_gen = FrameGenFsr3;
        for (int temporal : {int(UpscalerOff), int(UpscalerFsr3), int(UpscalerFsr4), int(UpscalerFsr4Lite),
                             int(UpscalerFsr4V07),
                             int(UpscalerTaa), int(UpscalerDlss), int(UpscalerXess),
                             int(UpscalerDitto)}) {
            s.upscaler = temporal;
            assert(ActiveFrameGenProvider() == FrameGenFsr3 && FrameGenActive());
        }
        // FSR 3 is 2x only: enabling support clamps a larger multiplier.
        s.frame_gen_multiplier = 6;
        ConfigureFsr3FrameGenSupport(true, nullptr);
        assert(s.frame_gen == FrameGenFsr3 && s.frame_gen_multiplier == 2);
        // Unsupported FSR 3 switches the provider off and exposes the reason; supported keeps
        // the selection and clears the problem.
        ConfigureFsr3FrameGenSupport(false, "no compute derivatives");
        assert(s.frame_gen == FrameGenOff && !FrameGenSelected() && !s.fsr3_frame_gen_supported);
        assert(s.fsr3_frame_gen_problem.load() &&
               std::strcmp(s.fsr3_frame_gen_problem.load(), "no compute derivatives") == 0);
        s.frame_gen = FrameGenFsr3;
        s.frame_gen_multiplier = 8;
        ConfigureFsr3FrameGenSupport(true, nullptr);
        assert(s.frame_gen == FrameGenFsr3 && s.frame_gen_multiplier == 2 &&
               !s.fsr3_frame_gen_problem.load());
        // Environment overrides map to the same settings; FSR3 support setup clamps to 2x and
        // Frame Generation forces Reflex on even when the stored Reflex toggle is off.
        SetTestEnv("GOW3_FRAME_GEN", "fsr3");
        SetTestEnv("GOW3_FRAME_GEN_MULTIPLIER", "7");
        SetTestEnv("GOW3_REFLEX", "0");
        SetTestEnv("GOW3_ANTI_LAG", "1");
        Load();
        assert(s.frame_gen == FrameGenFsr3 && s.frame_gen_multiplier == 7);
        ConfigureFsr3FrameGenSupport(true, nullptr);
        assert(s.frame_gen == FrameGenFsr3 && s.frame_gen_multiplier == 2);
        assert(!s.reflex && s.anti_lag && ReflexActive());
        s.frame_gen_multiplier = 2;
        SetTestEnv("GOW3_FRAME_GEN", nullptr);
        SetTestEnv("GOW3_FRAME_GEN_MULTIPLIER", nullptr);
        SetTestEnv("GOW3_REFLEX", nullptr);
        SetTestEnv("GOW3_ANTI_LAG", nullptr);
        s.frame_gen = FrameGenOff;
        s.upscaler = UpscalerFsr3;
        s.reflex = true;
        s.anti_lag = false;
    }
    std::remove(path);
    std::puts("Upscaler support: saved choices and FSR 3.1 fallback PASS");
}
