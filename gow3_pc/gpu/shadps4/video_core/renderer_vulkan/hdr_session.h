// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

// gow3: the HDR10 session's start-up choices, without Vulkan (tests/test_hdr_session.cpp).
namespace Vulkan::HdrSession {

// The SDR swapchain format: an 8-bit one in sRGB nonlinear, another 8-bit one only if the
// surface offers none. With the color space extension a surface may list the 8-bit formats in
// other color spaces too. Null when there is no 8-bit format.
template <typename SurfaceFormat, typename Format, typename ColorSpace>
const SurfaceFormat* PickSdrFormat(std::span<const SurfaceFormat> formats,
                                   std::initializer_list<Format> eight_bit, ColorSpace srgb) {
    const auto usable = [&](const SurfaceFormat& f) {
        return std::find(eight_bit.begin(), eight_bit.end(), f.format) != eight_bit.end();
    };
    for (const bool srgb_only : {true, false}) {
        for (const SurfaceFormat& f : formats) {
            if (usable(f) && (!srgb_only || f.colorSpace == srgb)) {
                return &f;
            }
        }
    }
    return nullptr;
}

// The launcher's 1:1 composite path for HDR at the game's own size (GOW3_COMPOSITE_NATIVE=1)
// stays only with HDR output.
inline bool DropNativeComposite(const char* native, bool hdr_output) {
    return !hdr_output && native && native[0] == '1';
}

// The variables to remove then: those the launcher listed (GOW3_COMPOSITE_NATIVE_ENV, comma
// separated) and GOW3_COMPOSITE_NATIVE itself.
inline std::vector<std::string> NativeCompositeVariables(const char* listed) {
    std::vector<std::string> names;
    const std::string text = std::string(listed ? listed : "") + ",GOW3_COMPOSITE_NATIVE";
    for (size_t start = 0; start <= text.size();) {
        const size_t end = std::min(text.find(',', start), text.size());
        if (end > start) {
            names.push_back(text.substr(start, end - start));
        }
        start = end + 1;
    }
    return names;
}

// The tone pass replacement is the shader as translated with manual interpolation: the NVIDIA
// driver's profile with VK_KHR_fragment_shader_barycentric (PipelineCache,
// needs_manual_interpolation). Elsewhere the scene stays SDR inside HDR10 output.
constexpr bool ShadowShaderUsable(bool fragment_shader_barycentric, bool nvidia_driver) {
    return fragment_shader_barycentric && nvidia_driver;
}

// The HDR10 float HUD / display chain is only active for a composite frame when the user
// enabled HDR, the display offers HDR10 and the HDR pipelines are available (on a live toggle
// the presenter sets hdr_pipelines when HDR output actually starts). An SDR session keeps the
// whole chain off (no float images, compute transfers or barriers).
constexpr bool HdrChainActive(bool composite_frames, bool hdr_setting, bool hdr_supported,
                              bool hdr_pipelines) {
    return composite_frames && hdr_setting && hdr_supported && hdr_pipelines;
}

// The output the presenter asks the swapchain for, from the guest's own HDR request, the menu's
// HDR setting and whether the display/OS offers HDR10 now. An SDR guest with the menu setting is
// encoded to HDR10 by the presentation pass; a guest that renders PQ itself is passed through.
struct HdrOutputPlan {
    bool output_hdr = false;
    bool encode = false;
    bool guest_pq = false;
};
constexpr HdrOutputPlan ChooseHdrOutput(bool guest_hdr, bool hdr_setting, bool hdr_supported) {
    if (!hdr_supported) {
        return {};
    }
    if (guest_hdr) {
        return {.output_hdr = true, .encode = false, .guest_pq = true};
    }
    if (hdr_setting) {
        return {.output_hdr = true, .encode = true, .guest_pq = false};
    }
    return {};
}

// The HDR setting is switched off when HDR10 is not available on the current display/OS (or
// HDR output is not allowed): while it is on but unavailable, the setting would otherwise look
// enabled and remain on, only to come back automatically later. Turning it off also persists
// that state for the launcher/config. It never turns itself back on when HDR10 returns.
constexpr bool DisableHdrWhenUnavailable(bool hdr_setting, bool hdr10_supported) {
    return hdr_setting && !hdr10_supported;
}

// Whether the surface offers HDR10 (Rec. 2020 PQ). Re-queried when Windows HDR or the display
// changes while the game runs.
template <typename Range, typename Format, typename ColorSpace>
constexpr bool HasHdr10Format(const Range& formats, Format hdr_format, ColorSpace hdr_color_space) {
    for (const auto& format : formats) {
        if (format.format == hdr_format && format.colorSpace == hdr_color_space) {
            return true;
        }
    }
    return false;
}

// VK_EXT_hdr_metadata only matters for an HDR swapchain; the Rec.2020/D65 metadata is resent
// when the peak brightness changes by at least half a nit.
inline bool HdrMetadataNeeded(bool hdr_output, bool metadata_supported, float peak_nits,
                              float last_peak) {
    return hdr_output && metadata_supported && peak_nits > 0.0f &&
           !(last_peak > 0.0f && std::abs(last_peak - peak_nits) < 0.5f);
}

// Movie AutoHDR is only for the HDR10 encode of the game's SDR image (HdrEncode) while a
// prerecorded movie frame is being presented; SDR and guest-PQ sessions stay untouched.
constexpr bool MovieAutoHdrEnabled(bool hdr_encode, bool movie_active) {
    return hdr_encode && movie_active;
}

} // namespace Vulkan::HdrSession
