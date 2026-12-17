// SPDX-License-Identifier: GPL-2.0-or-later
//
// gow3: Intel XeSS Super Resolution (XeSS-SR) through the optional libxess.dll from Intel's
// XeSS SDK, loaded at run time from next to gow3-probe.exe. The port contains no Intel code;
// when the DLL is absent or the GPU/driver does not meet XeSS's Vulkan requirements nothing
// changes and the menu reports why. XeSS's Frame Generation and XeLL are DirectX 12-only in
// the public SDK and are not available in this Vulkan renderer.

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Xess {
public:
    /// The process-wide instance. Available() is false (Problem() says why) when libxess.dll
    /// is missing, disabled with GOW3_XESS=0, or the GPU/driver cannot run XeSS.
    static Xess* Get();
    ~Xess();

    /// Instance and device creation: add the Vulkan extensions and features XeSS requires.
    void AppendInstanceExtensions(std::vector<const char*>& enabled);
    void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                std::vector<const char*>& enabled);
    /// Patches the real device feature chain after all other extensions are set up.
    bool AppendDeviceFeatures(VkPhysicalDeviceFeatures2* features2);
    /// After the device exists.
    void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
    /// Called by the backend if there is no room for XeSS's extensions.
    void DisableForRun(const char* reason);
    void Shutdown();

    [[nodiscard]] bool Available() const;
    /// Why XeSS cannot run on this system (empty when it can, or before device creation).
    [[nodiscard]] std::string Problem() const;
    /// Side-by-side official XeSS SDK runtimes next to gow3-probe.exe: Default (libxess.dll)
    /// first, then installed libxess-<version>.dll files (highest version first).
    struct DllChoice {
        std::string file;  ///< empty = Default (libxess.dll)
        std::string label;
    };
    [[nodiscard]] static std::vector<DllChoice> InstalledDlls();
    /// The library file loaded for this run and its reported xessGetVersion text ("3.0.2").
    [[nodiscard]] std::string LibraryFile() const;
    [[nodiscard]] std::string LibraryVersion() const;

    struct Resource {
        vk::Image image;
        vk::ImageView view;
        vk::Format format;
        vk::ImageAspectFlags aspect;
        u32 width, height;
    };
    struct FeatureDesc {
        u32 input_width, input_height, output_width, output_height;
        int quality;
        bool hdr;
        bool operator==(const FeatureDesc&) const = default;
    };
    struct Frame {
        Resource color, depth, motion, output;
        float jitter_x, jitter_y;
        bool reset;
        float exposure;
    };

    /// XeSS quality setting (xess_quality_settings_t) for an output/input scale.
    static int QualityForScale(float scale);

    [[nodiscard]] bool HasFeature(const FeatureDesc& desc) const;
    /// Re-initializes XeSS for a new input/output size, quality or colour domain. The caller
    /// must have made sure the GPU is done with the previous initialization before calling.
    bool CreateFeature(const FeatureDesc& desc);
    bool Evaluate(vk::CommandBuffer command, const Frame& frame);
    void ReleaseFeature();

private:
    Xess();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
