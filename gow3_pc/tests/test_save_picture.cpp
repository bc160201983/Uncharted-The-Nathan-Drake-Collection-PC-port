// SPDX-License-Identifier: GPL-2.0-or-later
// Save list pictures: a captured frame is cropped, centred, to the picture's aspect ratio so
// scaling it into Width x Height does not stretch it.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "../gpu/shim/gow3_thumbnail.h"

using Gow3Thumbnail::CentreCrop;
using Gow3Thumbnail::Crop;

static void expect(uint32_t frame_width, uint32_t frame_height, uint32_t x, uint32_t y,
                   uint32_t width, uint32_t height) {
    const Crop crop = CentreCrop(frame_width, frame_height);
    if (crop.x != x || crop.y != y || crop.width != width || crop.height != height) {
        std::printf("save-picture-test: %ux%u cropped to %u,%u %ux%u, expected %u,%u %ux%u\n",
                    frame_width, frame_height, crop.x, crop.y, crop.width, crop.height, x, y, width,
                    height);
        std::abort();
    }
}

int main() {
    static_assert(Gow3Thumbnail::Width == 456 && Gow3Thumbnail::Height == 256);
    // Already the picture's shape (57:32): every pixel is used.
    expect(456, 256, 0, 0, 456, 256);
    expect(228, 128, 0, 0, 228, 128);
    expect(912, 512, 0, 0, 912, 512);

    // Wider than the picture (ultrawide): keep the full height, trim equally at the left and right.
    expect(3440, 1440, 437, 0, 2565, 1440); // 21:9, exact width at the picture's ratio
    expect(5120, 1440, 1277, 0, 2565, 1440); // 32:9, odd remainder: one more column on the right
    expect(2560, 1080, 318, 0, 1924, 1080);  // 1923.75 columns rounded to the nearest
    expect(3840, 1080, 958, 0, 1924, 1080);

    // Taller than the picture (16:10, 4:3, 5:4): keep the full width, trim equally top and bottom.
    expect(1920, 1200, 0, 61, 1920, 1078);
    expect(2560, 1600, 0, 81, 2560, 1437); // 1437.19 rows rounded to the nearest
    expect(1024, 768, 0, 96, 1024, 575);
    expect(1280, 1024, 0, 152, 1280, 719);

    // Even 16:9 is a hair narrower than the 57:32 picture: trim the rows outside the centred band.
    expect(1920, 1080, 0, 1, 1920, 1078);
    expect(1280, 720, 0, 0, 1280, 719);
    expect(3840, 2160, 0, 2, 3840, 2156);

    // Portrait frames keep their full width and use a centred band of rows.
    expect(1080, 1920, 0, 657, 1080, 606);

    // Degenerate sizes produce no region instead of dividing by zero.
    expect(0, 1080, 0, 0, 0, 0);
    expect(1920, 0, 0, 0, 0, 0);
    expect(0, 0, 0, 0, 0, 0);

    std::puts("save-picture-test: PASS (centred crop matches the save picture's aspect ratio)");
    return 0;
}
