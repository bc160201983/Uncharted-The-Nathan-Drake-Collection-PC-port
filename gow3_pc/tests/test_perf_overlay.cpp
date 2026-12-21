#include "test_environment.h"
// Performance overlay text and settings (gow3_perf_stats.h, gow3_settings.cpp).
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "gow3_perf_stats.h"
#include "gow3_settings.h"

namespace P = Gow3PerfStats;

static std::string Read(const char* path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    assert(P::CpuPercent(50, 100, 1) == 50.0f);
    assert(P::CpuPercent(400, 100, 8) == 50.0f);
    assert(P::CpuPercent(5000, 100, 4) == 100.0f);
    assert(P::CpuPercent(10, 0, 4) < 0.0f && P::CpuPercent(10, 100, 0) < 0.0f);

    P::Sample s;
    s.fps = 238.4f;
    s.frame_ms = 4.19f;
    s.upscaler = "FSR 3.1";
    s.gpu_name = "RTX 4070";
    s.gpu_percent = 87.2f;
    s.gpu_temp_c = 61.4f;
    s.cpu_percent = 34.0f;
    s.cpu_temp_c = 64.2f;
    s.ram_used_gb = 6.12;
    s.ram_total_gb = 31.9;
    s.vram_used_gb = 5.4;
    s.vram_total_gb = 12.0;
    assert(P::Format(s, P::DefaultItems, true) == "238 FPS   4.2 ms   FSR 3.1");
    // The card shows as "GPU" and its use carries the temperature (24 Oct 2026).
    assert(P::Format(s, P::AllItems, false) ==
           "238 FPS\n4.2 ms\nFSR 3.1\nGPU 87% 61\xc2\xb0" "C\nCPU 34% 64\xc2\xb0" "C\nRAM 6.1 GB\n"
           "VRAM 5.4 / 12.0 GB");
    assert(P::Format(s, P::Cpu | P::Vram, true) == "CPU 34% 64\xc2\xb0" "C   VRAM 5.4 / 12.0 GB");
    assert(P::Format(s, 0, true).empty());
    // Upscaler detail: active quality preset and render -> output size follow the upscaler name.
    s.upscaler_detail = "Quality 1280x720 -> 1920x1080";
    assert(P::Format(s, P::Upscaler, true) == "FSR 3.1 Quality 1280x720 -> 1920x1080");

    // Frame Generation: total FPS carries the real/generated split; the Frame Generation item
    // names the provider and multiplier and carries the counts itself when FPS is not shown.
    P::Sample fg;
    fg.fps = 120.0f;
    fg.frame_ms = 8.3f;
    fg.real_fps = 60.0f;
    fg.generated_fps = 60.0f;
    fg.frame_gen_active = true;
    fg.frame_gen = "DLSS FG 2x";
    assert(P::Format(fg, P::Fps, true) == "120 FPS (60 real + 60 generated)");
    assert(P::Format(fg, P::Fps | P::FrameGen, false) ==
           "120 FPS (60 real + 60 generated)\nDLSS FG 2x");
    assert(P::Format(fg, P::FrameGen, true) == "DLSS FG 2x (60 real + 60 generated)");
    // HDR10 and low-latency items only appear when active.
    assert(P::Format(fg, P::Hdr | P::Latency, true).empty());
    fg.hdr_enabled = true;
    fg.hdr_supported = true;
    fg.hdr_peak_nits = 1000;
    assert(P::Format(fg, P::Hdr, true) == "HDR10 1000 nits");
    fg.hdr_supported = false;
    assert(P::Format(fg, P::Hdr, true) == "HDR10 unavailable");
    fg.hdr_enabled = false;
    assert(P::Format(fg, P::Hdr, true).empty());
    fg.latency = "NVIDIA Reflex (forced by Frame Generation)";
    assert(P::Format(fg, P::Latency, true) == "NVIDIA Reflex (forced by Frame Generation)");

    // Presented-frame rate: total, frame time and the real/generated split come from the
    // presentation counters, so the split adds up to the total.
    std::vector<P::PresentEvent> mixed;
    for (int i = 0; i < 120; ++i) {
        mixed.push_back({int64_t(i) * 8'333'333, (i % 2) == 1});
    }
    P::FrameRates mixed_rates =
        P::FrameRatesFromPresentEvents(mixed.data(), mixed.size(), mixed.back().time_ns);
    assert(mixed_rates.valid);
    assert(std::fabs(mixed_rates.fps - 120.0f) < 0.2f);
    assert(std::fabs(mixed_rates.real_fps - 60.0f) < 0.2f);
    assert(std::fabs(mixed_rates.generated_fps - 60.0f) < 0.2f);
    assert(std::fabs(mixed_rates.real_fps + mixed_rates.generated_fps - mixed_rates.fps) < 0.001f);
    assert(std::fabs(mixed_rates.frame_ms - 8.333f) < 0.01f);
    std::vector<P::PresentEvent> real_only;
    for (int i = 0; i < 60; ++i) {
        real_only.push_back({int64_t(i) * 16'666'667, false});
    }
    P::FrameRates real_rates =
        P::FrameRatesFromPresentEvents(real_only.data(), real_only.size(), real_only.back().time_ns);
    assert(real_rates.valid && std::fabs(real_rates.fps - 60.0f) < 0.2f);
    assert(std::fabs(real_rates.real_fps - real_rates.fps) < 0.001f);
    assert(real_rates.generated_fps == 0.0f);
    assert(std::fabs(real_rates.frame_ms - 16.667f) < 0.01f);
    // Old samples fall out of the one-second window.
    const std::vector<P::PresentEvent> old_and_new = {
        {0, false}, {16'666'667, true}, {2'000'000'000, false}, {2'008'333'333, true}};
    P::FrameRates trimmed =
        P::FrameRatesFromPresentEvents(old_and_new.data(), old_and_new.size(), 2'008'333'333);
    assert(trimmed.valid && std::fabs(trimmed.fps - 120.0f) < 0.2f);
    assert(std::fabs(trimmed.real_fps - 60.0f) < 0.2f);
    assert(std::fabs(trimmed.generated_fps - 60.0f) < 0.2f);
    assert(!P::FrameRatesFromPresentEvents(nullptr, 0, 1'000'000'000).valid);
    assert(!P::FrameRatesFromPresentEvents(old_and_new.data(), 1, 1'000'000'000).valid);
    assert(!P::FrameRatesFromPresentEvents(mixed.data(), mixed.size(), 0).valid);

    P::Sample unknown;
    unknown.upscaler = "";
    assert(P::Format(unknown, P::Upscaler | P::Gpu | P::Cpu | P::Ram | P::Vram, false) ==
           "Native\nGPU n/a\nCPU n/a\nRAM n/a\nVRAM n/a");
    unknown.ram_used_gb = 2.0;
    assert(P::Format(unknown, P::Ram, true) == "RAM 2.0 GB");
    // No sensor: the use alone, without a made-up temperature.
    unknown.gpu_percent = 12.0f;
    unknown.cpu_percent = 5.0f;
    assert(P::Format(unknown, P::Gpu | P::Cpu, true) == "GPU 12%   CPU 5%");

    const char* path = "perf-overlay-test.ini";
    {
        std::ofstream out(path);
        out << "show_fps=1\noverlay_fps=0\noverlay_frametime=1\noverlay_upscaler=0\noverlay_gpu=1\n"
               "overlay_cpu=1\noverlay_ram=0\noverlay_vram=1\noverlay_scale=400\noverlay_corner=2\n"
               "overlay_opacity=-5\noverlay_layout=1\nmenu_tab=3\n";
    }
    SetTestEnv("GOW3_CONFIG", path);
    auto& v = Gow3Settings::Get();
    assert(v.overlay_items == P::DefaultItems && v.overlay_scale == 100 && v.overlay_corner == 1);
    Gow3Settings::Load();
    // Keys absent from an older config keep the new items' default (on; they show only when active).
    assert(v.overlay_items == (P::FrameTime | P::Gpu | P::Cpu | P::Vram | P::FrameGen | P::Hdr |
                               P::Latency));
    assert(v.overlay_scale == 300 && v.overlay_corner == 2 && v.overlay_opacity == 0);
    assert(v.overlay_layout == 1 && v.menu_tab == 3);
    v.overlay_items = P::Fps | P::Ram;
    v.overlay_scale = 150;
    v.overlay_opacity = 70;
    v.menu_tab = 1;
    Gow3Settings::Save();
    const std::string saved = Read(path);
    for (const char* line : {"overlay_fps=1\n", "overlay_frametime=0\n", "overlay_ram=1\n", "overlay_vram=0\n",
                             "overlay_frame_gen=0\n", "overlay_hdr=0\n", "overlay_latency=0\n",
                             "overlay_scale=150\n", "overlay_corner=2\n", "overlay_opacity=70\n",
                             "overlay_layout=1\n", "menu_tab=1\n"}) {
        assert(saved.find(line) != std::string::npos);
    }
    {
        std::ofstream out(path);
        out << "overlay_fps=1\noverlay_frametime=0\noverlay_upscaler=0\noverlay_gpu=0\n"
               "overlay_cpu=0\noverlay_ram=0\noverlay_vram=0\noverlay_frame_gen=0\n"
               "overlay_hdr=1\noverlay_latency=0\n";
    }
    Gow3Settings::Load();
    assert(v.overlay_items == (P::Fps | P::Hdr));
    {
        std::ofstream out(path);
        out << "overlay_corner=9\nmenu_tab=-1\noverlay_scale=10\n";
    }
    Gow3Settings::Load();
    assert(v.overlay_corner == 1 && v.menu_tab == 0 && v.overlay_scale == 50);
    std::remove(path);
    std::puts("PASS: performance overlay");
}
