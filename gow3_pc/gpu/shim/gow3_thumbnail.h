// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: a small picture of the game for the save list. The presenter crops a game frame to the
// picture's aspect ratio and scales it down about once a second while the game plays (its camera
// hooks run: not in the pause menu or a cutscene), before the overlay is drawn; a save then gets
// the last one as thumb.png.

#pragma once

#include <cstdint>

namespace Gow3Thumbnail {

constexpr uint32_t Width = 456, Height = 256; // twice the save list's 228x128 picture

/// The part of a game frame that fills the picture without stretching it: the largest rectangle
/// with the picture's aspect ratio, centred in the frame. Wider frames lose columns at the sides,
/// taller frames lose rows at the top and bottom; the result is scaled to Width x Height.
struct Crop {
    uint32_t x = 0, y = 0, width = 0, height = 0;
};

/// Empty for a zero-sized frame.
constexpr Crop CentreCrop(uint32_t frame_width, uint32_t frame_height) {
    if (frame_width == 0 || frame_height == 0) {
        return {};
    }
    // Compare the frame's and the picture's aspect ratios by cross multiplication.
    const uint64_t frame_scaled = uint64_t(frame_width) * Height;
    const uint64_t picture_scaled = uint64_t(Width) * frame_height;
    if (frame_scaled > picture_scaled) {
        // Wider than the picture: keep every row and take a centred band of columns. Round to
        // the nearest column count so the band's aspect ratio differs from the picture's by
        // under half a pixel.
        uint64_t columns = (uint64_t(frame_height) * Width + Height / 2) / Height;
        if (columns > frame_width) {
            columns = frame_width;
        }
        const uint32_t width = uint32_t(columns);
        return {(frame_width - width) / 2, 0, width, frame_height};
    }
    if (frame_scaled < picture_scaled) {
        // Taller than the picture: keep every column and take a centred band of rows.
        uint64_t rows = (uint64_t(frame_width) * Height + Width / 2) / Width;
        if (rows > frame_height) {
            rows = frame_height;
        }
        const uint32_t height = uint32_t(rows);
        return {0, (frame_height - height) / 2, frame_width, height};
    }
    return {0, 0, frame_width, frame_height};
}

/// Present thread: whether to capture this frame (a second since the last request, and the
/// game's camera hooks ran in between).
bool Wanted();
/// Present thread: the captured picture, Width x Height RGBA8 rows top to bottom.
void Store(const unsigned char* rgba);
/// The game's save list ("Save game") was shown: the next save written within two minutes gets
/// the picture from before the pause menu (gow3gpu_thumbnail_pause).
void NoteSaveList();

} // namespace Gow3Thumbnail
