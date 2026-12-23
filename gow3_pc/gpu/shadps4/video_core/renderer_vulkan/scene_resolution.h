// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace Vulkan::SceneResolution {
struct Size {
    uint32_t width = 1920, height = 1080;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // Even dimensions for half-resolution effects; match the preset labels exactly.
    constexpr std::array<double, 5> scales{1.0, 1.5, 1.7, 2.0, 3.0};
    const double scale = scales[std::clamp(preset, 0, 4)];
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 2)) * 2),
            uint32_t(std::max(1l, std::lround(output.height / scale / 2)) * 2)};
}
inline Size ForPercent(int percent, Size output = {}) {
    const double scale = std::clamp(percent, 20, 100) / 100.0;
    return {uint32_t(std::max(1l, std::lround(output.width * scale / 2.0)) * 2),
            uint32_t(std::max(1l, std::lround(output.height * scale / 2.0)) * 2)};
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
constexpr Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
/// Fixed-point proxy/native ratio per axis in 16 bits each (Q0.16): the shader maps a
/// reduced framebuffer's FragCoord to the game's native coordinate space. Zero means the
/// framebuffer is native and coordinates stay unchanged.
inline uint32_t PackScale(Size proxy, Size base) {
    if (proxy == base) return 0;
    const auto ratio = [](uint32_t reduced, uint32_t native) {
        const uint64_t scaled = (uint64_t(reduced) * 65536u + native / 2) / native;
        return uint32_t(std::clamp<uint64_t>(scaled, 1u, 65535u));
    };
    return ratio(proxy.width, base.width) | (ratio(proxy.height, base.height) << 16);
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution
