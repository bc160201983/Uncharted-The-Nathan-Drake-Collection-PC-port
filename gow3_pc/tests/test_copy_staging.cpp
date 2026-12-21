// SPDX-License-Identifier: GPL-2.0-or-later
// Focused tests for the overflow-checked byte size used to request depth/colour copy staging.
#include "video_core/renderer_vulkan/vk_copy_staging.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>

using Vulkan::BufferImageCopyBytes;
using u64 = std::uint64_t;

static void expect(u64 width, u64 height, u64 depth, u64 layers, u64 block_width,
                   u64 block_height, u64 block_bytes, u64 row_length, u64 buffer_height,
                   u64 expected) {
    const auto bytes = BufferImageCopyBytes(width, height, depth, layers, block_width,
                                            block_height, block_bytes, row_length, buffer_height);
    assert(bytes && *bytes == expected);
}

int main() {
    // Common depth/colour targets: tightly packed rows and slices.
    expect(3840, 2160, 1, 1, 1, 1, 4, 0, 0, UINT64_C(33177600)); // 4K RGBA8
    // 8K D32S8 is 265,420,800 bytes: more than the old fixed 128 MiB (134,217,728) staging
    // buffer, so the old path wrote past it. The computed size must stay exact in 64 bits.
    expect(7680, 4320, 1, 1, 1, 1, 8, 0, 0, UINT64_C(265420800));
    // 4 GiB exactly: a 32-bit size wrapped to zero.
    expect(32768, 32768, 1, 1, 1, 1, 4, 0, 0, UINT64_C(1) << 32);
    expect(65536, 32768, 1, 1, 1, 1, 4, 0, 0, UINT64_C(1) << 33);

    // 3D depth and array layers: depth * layers slices.
    expect(4, 4, 2, 3, 1, 1, 4, 0, 0, UINT64_C(384));
    // Block-compressed format: BC7, 4x4 blocks of 16 bytes.
    expect(128, 128, 1, 1, 4, 4, 16, 0, 0, UINT64_C(16384));

    // Non-tight bufferRowLength/bufferImageHeight keep the old pitch formula.
    expect(16, 4, 1, 1, 1, 1, 4, 256, 0, UINT64_C(3136));
    expect(3, 2, 1, 1, 1, 1, 4, 4, 4, UINT64_C(28));
    expect(16, 4, 1, 1, 1, 1, 4, 0, 8, UINT64_C(256));

    // Empty regions copy zero bytes.
    assert(BufferImageCopyBytes(0, 16, 1, 1, 1, 1, 4) == u64{0});
    assert(BufferImageCopyBytes(16, 0, 1, 1, 1, 1, 4) == u64{0});
    assert(BufferImageCopyBytes(16, 16, 0, 1, 1, 1, 4) == u64{0});
    assert(BufferImageCopyBytes(16, 16, 1, 0, 1, 1, 4) == u64{0});

    // Impossible block shapes are rejected, never divided by.
    assert(!BufferImageCopyBytes(16, 16, 1, 1, 0, 1, 4));
    assert(!BufferImageCopyBytes(16, 16, 1, 1, 1, 0, 4));
    assert(!BufferImageCopyBytes(16, 16, 1, 1, 1, 1, 0));

    // Overflow in any factor or in the final sum is reported as nullopt, not wrapped.
    const u64 max = std::numeric_limits<u64>::max();
    assert(!BufferImageCopyBytes(max, max, 1, 1, 1, 1, 1));          // row * height
    assert(!BufferImageCopyBytes(1, 1, max, 2, 1, 1, 1));            // depth * layers
    assert(!BufferImageCopyBytes(UINT64_C(1) << 62, 1, 2, 1, 1, 1, 2)); // final addition
    assert(!BufferImageCopyBytes(max, 1, 1, 1, 1, 1, max));           // last row * block size
    assert(!BufferImageCopyBytes(1, max, 1, 1, 1, 1, max));           // slice pitch * rows

    // The largest representable single region is accepted exactly.
    expect(max, 1, 1, 1, 1, 1, 1, 0, 0, max);

    std::puts("PASS: buffer/image copy staging size arithmetic");
    return 0;
}
