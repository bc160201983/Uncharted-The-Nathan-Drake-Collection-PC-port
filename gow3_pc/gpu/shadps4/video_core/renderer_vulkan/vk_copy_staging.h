// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: 64-bit, overflow-checked byte size of one tightly packed vk::BufferImageCopy region.
// Depth/colour copies size their staging buffer with this (SpartanPort d698ec9, Felipe Prado,
// 2026-11-11) instead of requesting a fixed range that larger copies write past.

#pragma once

#include <limits>
#include <optional>

#include "common/types.h"

namespace Vulkan {

namespace CopyStagingDetail {

constexpr std::optional<u64> CheckedMul(u64 a, u64 b) {
    if (a != 0 && b > std::numeric_limits<u64>::max() / a) {
        return std::nullopt;
    }
    return a * b;
}

constexpr std::optional<u64> CheckedAdd(u64 a, u64 b) {
    if (b > std::numeric_limits<u64>::max() - a) {
        return std::nullopt;
    }
    return a + b;
}

} // namespace CopyStagingDetail

/// Number of bytes vkCmdCopyImageToBuffer / vkCmdCopyBufferToImage access for one region.
/// width, height and depth are the imageExtent, layers is imageSubresource.layerCount, and
/// block_width, block_height and block_bytes come from vk::blockExtent and vk::blockSize of the
/// image format. buffer_row_length and buffer_image_height are the corresponding fields of
/// vk::BufferImageCopy (0 selects tightly packed rows/slices).
/// Returns nullopt if the size does not fit in 64 bits or a block dimension is zero; an empty
/// region (any extent or layer count zero) is zero bytes.
[[nodiscard]] constexpr std::optional<u64> BufferImageCopyBytes(
    u64 width, u64 height, u64 depth, u64 layers, u64 block_width, u64 block_height,
    u64 block_bytes, u64 buffer_row_length = 0, u64 buffer_image_height = 0) {
    if (width == 0 || height == 0 || depth == 0 || layers == 0) {
        return u64{0};
    }
    if (block_width == 0 || block_height == 0 || block_bytes == 0) {
        return std::nullopt;
    }
    const u64 row_length = buffer_row_length ? buffer_row_length : width;
    const u64 pitch_height = buffer_image_height ? buffer_image_height : height;
    // Same layout as shadPS4's BufferImageCopySize, with 64-bit checked arithmetic: rows and
    // slices advance by the buffer row/height fields, copied texels by the image extent.
    const auto row_pitch = CopyStagingDetail::CheckedMul(row_length / block_width, block_bytes);
    if (!row_pitch) {
        return std::nullopt;
    }
    const auto slice_pitch =
        CopyStagingDetail::CheckedMul(pitch_height / block_height, *row_pitch);
    if (!slice_pitch) {
        return std::nullopt;
    }
    const u64 width_in_blocks = width / block_width + (width % block_width != 0);
    const u64 height_in_blocks = height / block_height + (height % block_height != 0);
    const auto slices = CopyStagingDetail::CheckedMul(depth, layers);
    if (!slices) {
        return std::nullopt;
    }
    const auto leading_slices = CopyStagingDetail::CheckedMul(*slices - 1, *slice_pitch);
    if (!leading_slices) {
        return std::nullopt;
    }
    const auto leading_rows =
        CopyStagingDetail::CheckedMul(height_in_blocks - 1, *row_pitch);
    if (!leading_rows) {
        return std::nullopt;
    }
    const auto last_row = CopyStagingDetail::CheckedMul(width_in_blocks, block_bytes);
    if (!last_row) {
        return std::nullopt;
    }
    const auto leading = CopyStagingDetail::CheckedAdd(*leading_slices, *leading_rows);
    if (!leading) {
        return std::nullopt;
    }
    return CopyStagingDetail::CheckedAdd(*leading, *last_row);
}

} // namespace Vulkan
