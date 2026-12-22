// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: AMD FSR 3.1.6 analytical Frame Generation (optical flow + frame interpolation)
// through the bundled portable Vulkan module (gpu/third_party/fsr-vulkan). Two-frame
// presentation only: one generated frame per real frame.

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"

namespace Vulkan {

class Instance;
class Scheduler;

class Fsr3FrameGen {
public:
    enum class Result {
        Failed = 0,
        ResetDispatched, ///< first/reset dispatch: history established, present only the real frame
        Generated,       ///< generated frame written into the supplied display-sized output image
    };

    struct Inputs {
        vk::Image color_image{};
        vk::ImageView color_view{};
        vk::Format color_format{};
        u32 width{0}, height{0}; ///< display/final-frame size (includes UI)
        /// gow3 FSR 3.1.6 hudless mode: final presentation colour without UI (same display size,
        /// same format/colour domain as color_image, e.g. the presenter's hudless_image). Zero
        /// image/view = legacy full-frame input. The bridge runs optical flow on it and passes it
        /// as the interpolation source with currentBackBuffer_HUDLess while color stays the final
        /// backbuffer, so FSR extracts/preserves UI itself.
        vk::Image hudless_image{};
        vk::ImageView hudless_view{};
        vk::Format hudless_format{};
        vk::Image depth_image{};
        vk::ImageView depth_view{};
        vk::Format depth_format{};
        vk::Image motion_image{};
        vk::ImageView motion_view{};
        u32 render_width{0}, render_height{0};
        Dlss::FrameGenCamera camera;
        bool hdr{false};
        float frame_ms{16.6667f};
        float max_luminance{1.0f};
    };

    Fsr3FrameGen(const Instance& instance, Scheduler& scheduler);
    ~Fsr3FrameGen();

    Fsr3FrameGen(const Fsr3FrameGen&) = delete;
    Fsr3FrameGen& operator=(const Fsr3FrameGen&) = delete;

    /// Records FSR 3 optical flow + frame interpolation (and the input/output conversions)
    /// into `cmdbuf`. On Result::Generated, `output_image` holds the display-ready generated
    /// frame in TransferSrcOptimal layout and `output_layout` is updated to match.
    Result Record(vk::CommandBuffer cmdbuf, const Inputs& inputs, vk::Image output_image,
                  vk::ImageView output_view, vk::Format output_format,
                  vk::ImageLayout& output_layout, u64 frame_id, bool reset);

    /// Release the temporary bridge image views retained for `completed_frame_id` after the
    /// matching GPU submission fence has signaled.
    void RetireFrame(u64 completed_frame_id);

    /// Release the FSR 3 context and its persistent conversion images once Frame Generation is
    /// switched off or to another provider. Waits for work already submitted to the GPU.
    void Release();

    /// Last failure description (empty when none).
    [[nodiscard]] const std::string& LastError() const;

    /// Whether an FSR 3 context currently exists (diagnostics/tests).
    [[nodiscard]] bool HasContext() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
