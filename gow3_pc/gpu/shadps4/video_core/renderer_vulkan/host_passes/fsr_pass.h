//  SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan::HostPasses {

class FsrPass {
public:
    struct Settings {
        bool enable{true};
        bool use_rcas{true};
        float rcas_attenuation{0.25f};
    };

    void Create(vk::Device device, VmaAllocator allocator, u32 num_images);

    /// input_size is the part read, from the top-left of an input image of input_image_size
    /// (the same when empty). The output (R16G16B16A16Sfloat) is left shader-read-only.
    vk::ImageView Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Extent2D input_size,
                         vk::Extent2D output_size, Settings settings, bool hdr,
                         vk::Extent2D input_image_size = {});
    /// Movie frames already presented at the output size: downsample the presented image
    /// (`input`, `input_size`) on the GPU into a same-format intermediate of `effective_size`
    /// (the displayed picture fitted to the native decoded movie size), then EASU / RCAS from
    /// that effective source to `output_size`. No CPU pixel work.
    vk::ImageView RenderMovie(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Image input_image,
                              vk::Format input_format, vk::Extent2D input_size,
                              vk::Extent2D effective_size, vk::Extent2D output_size,
                              Settings settings, bool hdr);

    /// The image behind the view the last Render returned.
    vk::Image LastOutput() const {
        return last_output;
    }

private:
    struct Img {
        u8 id{};
        bool dirty{true};

        VideoCore::UniqueImage intermediary_image;
        vk::UniqueImageView intermediary_image_view;

        VideoCore::UniqueImage output_image;
        vk::UniqueImageView output_image_view;
    };

    void ResizeAndInvalidate(u32 width, u32 height);
    void CreateImages(Img& img) const;
    struct SourceImg {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
        vk::Format format{};
        vk::Extent2D size{};
        vk::ImageLayout layout{vk::ImageLayout::eUndefined};
        bool dirty{true};
    };
    void CreateSource(SourceImg& source, vk::Format format, vk::Extent2D size) const;

    vk::Device device{};
    VmaAllocator allocator{};
    u32 num_images{};

    vk::UniqueDescriptorSetLayout descriptor_set_layout{};
    vk::UniqueDescriptorSet easu_descriptor_set{};
    vk::UniqueDescriptorSet rcas_descriptor_set{};
    vk::UniqueSampler sampler{};
    vk::UniquePipelineLayout pipeline_layout{};
    vk::UniquePipeline easu_pipeline{};
    vk::UniquePipeline rcas_pipeline{};

    vk::Extent2D cur_size{};
    u32 cur_image{};
    vk::Image last_output{};
    std::vector<Img> available_imgs;
    std::vector<SourceImg> movie_sources;
    u32 cur_movie_source{};
};

} // namespace Vulkan::HostPasses
