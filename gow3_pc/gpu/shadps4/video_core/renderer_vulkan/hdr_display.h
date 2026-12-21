// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <vulkan/vulkan.h>

// gow3: the HDR10 chain's float display buffer (tests/test_hdr_session.cpp).
namespace Vulkan::HdrDisplay {

// Guest color-buffer view formats whose writes the hardware sRGB-encodes: the fragment
// shader outputs linear light and the store converts it to sRGB-encoded values. The HDR10
// chain's RGBA16F display buffer has no sRGB view format, so a draw with one of these views
// (the Treasures screen's 3D menu model) must run on a linear image and be encoded after
// (TemporalUpscaler::BeginSrgbDisplay / FlushSrgbDisplay). UNORM views (the UI) write their
// already sRGB-encoded values directly.
inline bool IsSrgbViewFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_SRGB:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R8G8B8_SRGB:
    case VK_FORMAT_B8G8R8_SRGB:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return true;
    default:
        return false;
    }
}

} // namespace Vulkan::HdrDisplay
