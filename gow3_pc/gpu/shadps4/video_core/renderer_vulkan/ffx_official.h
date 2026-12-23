// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: official AMD FidelityFX SDK 2.4.0 Vulkan providers through the signed public FFX API.
// The signed effect DLLs (amd_fidelityfx_upscaler_vk.dll and
// amd_fidelityfx_framegeneration_vk.dll) are installed next to the executable by the launcher
// and loaded at runtime; they are not bundled in the release. The FSR 4 Lite on-demand path
// uses a confined in-memory adapter-identity shim for the provider's capability query (see
// ffx_official.cpp), never modifying the signed file on disk.

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

namespace FfxOfficial {

struct Version {
    u64 id = 0;
    std::string name;
};

struct Image {
    vk::Image image;
    vk::ImageView view;
    vk::Format format;
    u32 width = 0, height = 0;
};

/// True when the signed DLL for the upscaler or frame-generation provider is installed next to
/// the executable (or the GOW3_FFX_* path override).
bool Installed(bool framegen = false);
/// Short user-facing guidance when a DLL is missing.
std::string InstallHint(bool framegen = false);

/// Query the official upscale providers. `force_lite` selects the provider's INT8 Lite network
/// even on GPUs AMD's own capability check does not list for it. Queries are cached per loaded
/// module state; switching force_lite unloads/reloads the DLL when no context is live.
std::vector<Version> QueryUpscaleVersions(const Instance& instance, bool force_lite,
                                          std::string* problem = nullptr);
/// Query the separately bundled MIT-licensed DittoSR Vulkan provider (dittosr_vk.dll).
std::vector<Version> QueryDittoVersions(const Instance& instance,
                                        std::string* problem = nullptr);
std::vector<Version> QueryFrameGenVersions(const Instance& instance,
                                           std::string* problem = nullptr);

/// Whether any provider of the requested major version exists in `versions`.
bool HasMajor(const std::vector<Version>& versions, int major);

/// A single official FFX upscaler context (FSR 3.1.6 or FSR 4.1.2, including auto-selected
/// FSR 4 Lite/native/full INT8/FP8 networks). Created lazily on the first Record. The caller
/// passes images in layout General; Record transitions the inputs for FFX and restores them.
class Upscaler final {
public:
    enum class Role {
        Fsr3,
        Fsr4,
        Fsr4Lite,
        Ditto,
    };

    struct Frame {
        vk::CommandBuffer cmdbuf;
        Image color, depth, motion, output;
        u32 render_width = 0, render_height = 0;
        std::array<float, 2> jitter{};
        float frame_ms = 16.6667f;
        float near_plane = 0.1f, far_plane = 3000.0f, vertical_fov = 1.0f;
        float sharpness = 0.0f;
        bool sharpen = false;
        bool reset = false;
        bool auto_exposure = false;
        bool hdr = false;
        bool non_linear_srgb = false;
        Image reactive;
    };

    Upscaler(const Instance& instance, Scheduler& scheduler, Role role);
    ~Upscaler();

    Upscaler(const Upscaler&) = delete;
    Upscaler& operator=(const Upscaler&) = delete;

    bool Record(const Frame& frame);
    [[nodiscard]] const char* Problem() const noexcept;
    [[nodiscard]] bool Fatal() const noexcept;
    [[nodiscard]] bool HasContext() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

/// A single official FFX frame-generation context (FSR Frame Generation 3.1.6 or 4.0.2).
/// Manual dispatch path (FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY): the renderer's
/// existing presenter/world ownership stays intact, including HUDless input and the generated
/// output image.
class FrameGen final {
public:
    enum class Version {
        Auto,
        Fsr3,
        Fsr4,
    };

    struct Frame {
        vk::CommandBuffer cmdbuf;
        Image color;    ///< display-sized current final colour
        Image hudless;  ///< optional display-sized current colour without UI
        Image depth;    ///< render-sized depth (any depth format)
        Image motion;   ///< render-sized motion vectors (RG16F, render pixels)
        Image output;   ///< display-sized generated-frame target
        u32 display_width = 0, display_height = 0;
        u32 render_width = 0, render_height = 0;
        std::array<float, 2> jitter{};
        std::array<float, 3> camera_position{}, camera_up{}, camera_right{}, camera_forward{};
        float frame_ms = 16.6667f;
        float near_plane = 0.1f, far_plane = 3000.0f, vertical_fov = 1.0f;
        float max_luminance = 1.0f;
        u64 frame_id = 0;
        bool hdr = false;
        bool reset = false;
    };

    FrameGen(const Instance& instance, Scheduler& scheduler, Version version);
    ~FrameGen();

    FrameGen(const FrameGen&) = delete;
    FrameGen& operator=(const FrameGen&) = delete;

    /// Records the automatic configuration + Prepare + Generate dispatches. Returns true when a
    /// generated frame was recorded, false on reset/cancel; check Problem().
    bool Record(const Frame& frame);
    [[nodiscard]] const char* Problem() const noexcept;
    [[nodiscard]] bool Fatal() const noexcept;
    [[nodiscard]] bool HasContext() const noexcept;
    /// Kept for API compatibility with the old bridge: the official provider retires its own
    /// queued frame data internally.
    void RetireFrame(u64) noexcept {}
    void Release();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace FfxOfficial
} // namespace Vulkan
