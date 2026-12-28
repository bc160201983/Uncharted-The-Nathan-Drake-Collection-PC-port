// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <format>
#include <string>

#include <algorithm>
#include <array>
#include <atomic>
#include "video_core/texture_cache/readback_queue.h"
#include "video_core/texture_cache/readback_sources.h"
#include <chrono>
#include "gow3_toggles.h"
#include "common/srw_shared_mutex.h"
#include <optional>
#include <cstdlib>
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <boost/container/small_vector.hpp>
#include <deque>
#include <queue>
#include <tsl/robin_map.h>

#include "common/lru_cache.h"
#include "common/slot_vector.h"
#include "shader_recompiler/resource.h"
#include "video_core/multi_level_page_table.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/texture_cache/tile_manager.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {
class Runtime;
}

namespace VideoCore {

class BufferCache;
class PageManager;

class TextureCache {
    // Default values for garbage collection
    static constexpr s64 DEFAULT_PRESSURE_GC_MEMORY = 1_GB + 512_MB;
    static constexpr s64 DEFAULT_CRITICAL_GC_MEMORY = 3_GB;
    static constexpr s64 TARGET_GC_THRESHOLD = 8_GB;

    using ImageIds = boost::container::small_vector<ImageId, 16>;

    struct Traits {
        using Entry = ImageIds;
        static constexpr size_t AddressSpaceBits = 40;
        static constexpr size_t FirstLevelBits = 10;
        static constexpr size_t PageBits = 20;
    };
    using PageTable = MultiLevelPageTable<Traits>;

public:
    enum class BindingType : u32 {
        Texture,
        Storage,
        RenderTarget,
        DepthTarget,
        VideoOut,
    };

    struct ImageDesc {
        ImageInfo info;
        ImageViewInfo view_info;
        BindingType type{BindingType::Texture};

        ImageDesc() = default;
        ImageDesc(const AmdGpu::Image& image, const Shader::ImageResource& desc)
            : info{image, desc}, view_info{image, desc},
              type{desc.is_written ? BindingType::Storage : BindingType::Texture} {}
        ImageDesc(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint)
            : info{buffer, hint}, view_info{buffer}, type{BindingType::RenderTarget} {}
        ImageDesc(const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
                  AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint,
                  bool write_buffer = false)
            : info{buffer, view.NumSlices(), htile_address, hint, write_buffer},
              view_info{buffer, view, ctl}, type{BindingType::DepthTarget} {}
        ImageDesc(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address)
            : info{group, cpu_address}, type{BindingType::VideoOut} {}
    };

public:
    TextureCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                 Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool, BufferCache& buffer_cache,
                 PageManager& tracker);
    ~TextureCache();

    /// gow3: changes whenever an image is registered or unregistered.
    [[nodiscard]] u64 RegistryGeneration() const noexcept {
        return registry_generation.load(std::memory_order_acquire);
    }

    /// gow3: FindImage's access tick for an image found by a memoized lookup. The LRU touch
    /// FindImage also does happens in UpdateImage (FindTexture), which every binding reaches.
    void MarkFound(ImageId image_id) {
        const u64 tick = scheduler.CurrentTick();
        Image& image = slot_images[image_id];
        image.tick_accessed_last = tick;
        image.last_used_tick = tick;
    }

    TileManager& GetTileManager() noexcept {
        return tile_manager;
    }

    /// Invalidates any image in the logical page range.
    void InvalidateMemory(VAddr addr, size_t size);

    /// Diagnostics: re-read every texture not written by the GPU from guest memory on its
    /// next use (as if the CPU had written all of them). Returns the number of images.
    size_t DebugInvalidateAll();

    /// Marks an image as dirty if it exists at the provided address.
    void InvalidateMemoryFromGPU(VAddr address, size_t max_size);

    /// Evicts any images that overlap the unmapped range.
    void UnmapMemory(VAddr cpu_addr, size_t size);

    /// Schedules a copy of pending images for download back to CPU memory.
    void ProcessDownloadImages();
    /// gow3: guest ranges of tiny images copied into the buffer cache since the last call; the
    /// rasterizer reads them back with the next end-of-pipe fence.
    std::vector<std::pair<VAddr, u64>> TakeTinyReadbacks();
    bool ResolveReadbacks(VAddr address, u64 size, bool assume_locks = true,
                          ReadbackSource source = ReadbackSource::Unknown);
    void CancelReadbacks(VAddr address, u64 size);

    /// Retrieves the image handle of the image with the provided attributes.
    [[nodiscard]] ImageId FindImage(ImageDesc& desc, bool exact_fmt = false);

    /// Retrieves image whose address matches provided
    [[nodiscard]] ImageId FindImageFromRange(VAddr address, size_t size, bool ensure_valid = true);

    /// gow3: a FindView result remembered by the caller for the same image and view info.
    struct ViewMemo {
        ImageId image_id{};
        const void* backing = nullptr;
        ImageViewId view_id{};
    };

    /// Retrieves an image view with the properties of the specified image id.
    /// `refresh` false: an image found out of date is used as is (the texture binding helper
    /// checked it beforehand; only a guest write racing with the draw can make it so).
    [[nodiscard]] ImageView& FindTexture(ImageId image_id, const ImageDesc& desc,
                                         ViewMemo* memo = nullptr, bool refresh = true);

    /// Retrieves the render target with specified properties
    [[nodiscard]] ImageView& FindRenderTarget(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the depth target with specified properties
    [[nodiscard]] ImageView& FindDepthTarget(ImageId image_id, const ImageDesc& desc);

    /// gow3: whether UpdateImage has nothing to do for this image (its fast path).
    [[nodiscard]] bool IsUpToDate(ImageId image_id) const {
        const Image& image = slot_images[image_id];
        const u32 flags = std::atomic_ref<u32>(const_cast<u32&>(reinterpret_cast<const u32&>(image.flags)))
                              .load(std::memory_order_acquire);
        constexpr u32 Dirty = static_cast<u32>(ImageFlagBits::Dirty);
        constexpr u32 Registered = static_cast<u32>(ImageFlagBits::Registered);
        constexpr u32 Aliased = static_cast<u32>(ImageFlagBits::Aliased);
        return (flags & (Dirty | Registered | Aliased)) == Registered &&
               image.track_addr == image.guest_begin && image.track_addr_end == image.guest_end &&
               image.lru_touched_tick == gc_tick;
    }

    /// gow3 debugging: guest address and size of every registered image of this size.
    std::vector<std::pair<VAddr, u32>> DebugImagesOfSize(u32 width, u32 height) {
        return DebugImagesWhere(width, width, height, height, 0, ~VAddr{0});
    }
    /// gow3 debugging: every registered image within these sizes and guest addresses.
    std::vector<std::pair<VAddr, u32>> DebugImagesWhere(u32 min_w, u32 max_w, u32 min_h, u32 max_h, VAddr lo,
                                                        VAddr hi) {
        std::scoped_lock lock{mutex};
        std::vector<std::pair<VAddr, u32>> found;
        for (u32 index = 0; index < slot_images.capacity(); ++index) {
            ImageId id{};
            id.index = index;
            if (!slot_images.is_allocated(id)) {
                continue;
            }
            const Image& image = slot_images[id];
            const u32 w = image.info.size.width, h = image.info.size.height;
            if (True(image.flags & ImageFlagBits::Registered) && w >= min_w && w <= max_w && h >= min_h &&
                h <= max_h && image.info.guest_address >= lo && image.info.guest_address < hi) {
                found.emplace_back(image.info.guest_address, image.info.guest_size);
            }
        }
        return found;
    }

    /// gow3 statistics: sizes of the cache's containers (growth over time).
    std::string DebugSizes() {
        std::scoped_lock lock{mutex};
        std::size_t images = 0, backings = 0, views = 0, max_views = 0;
        for (u32 index = 0; index < slot_images.capacity(); ++index) {
            ImageId id{};
            id.index = index;
            if (!slot_images.is_allocated(id)) {
                continue;
            }
            const Image& image = slot_images[id];
            ++images;
            for (const auto& backing : image.backing_images) {
                ++backings;
                views += backing.image_view_ids.size();
                max_views = std::max<std::size_t>(max_views, backing.image_view_ids.size());
            }
        }
        return std::format("{} images ({} backings, {} views, at most {} per backing), {} view "
                           "slots, {} samplers, {} alias states, {} surface metas",
                           images, backings, views, max_views, slot_image_views.size(),
                           samplers.size(), alias_states.size(), MetaCount());
    }

    /// Updates image contents if it was modified by CPU.
    void UpdateImage(ImageId image_id) {
        // gow3: a clean image already tracked and touched in this GC period needs nothing.
        // Every texture binding comes here; the mutex (shared with the fault handlers of the
        // guest threads) was ~3% of the GPU thread. Flags are read atomically: an invalidation
        // racing with this check races the same way with the locked path.
        if (!Gow3Toggle::Disabled(Gow3Toggle::UpdateImageFastPath)) {
            const Image& image = slot_images[image_id];
            const u32 flags = std::atomic_ref<u32>(const_cast<u32&>(reinterpret_cast<const u32&>(image.flags)))
                                  .load(std::memory_order_acquire);
            constexpr u32 Dirty = static_cast<u32>(ImageFlagBits::Dirty);
            constexpr u32 Registered = static_cast<u32>(ImageFlagBits::Registered);
            // Images sharing memory with another take the locked path: SynchronizeAlias.
            constexpr u32 Aliased = static_cast<u32>(ImageFlagBits::Aliased);
            if ((flags & (Dirty | Registered | Aliased)) == Registered &&
                image.track_addr == image.guest_begin && image.track_addr_end == image.guest_end &&
                image.lru_touched_tick == gc_tick) {
                return;
            }
        }
        std::scoped_lock lock{mutex};
        Image& image = slot_images[image_id];
        TrackImage(image_id);
        TouchImage(image);
        RefreshImage(image);
        SynchronizeAlias(image_id);
    }

    /// gow3: a GPU write to the image (render target, storage): images sharing its memory
    /// copy from it before their next read. From cuesta4/shadPS4 (eltutz), which fixed God of
    /// War III's exposure: it is measured into a small image and read through an alias.
    void PublishAliasWrite(ImageId image_id);

    /// Resolves overlap between existing cache image and pending merged image
    [[nodiscard]] std::tuple<ImageId, int, int> ResolveOverlap(const ImageInfo& info,
                                                               BindingType binding,
                                                               ImageId cache_img_id,
                                                               ImageId merged_image_id);

    /// Resolves depth overlap and either re-creates the image or returns existing one
    [[nodiscard]] ImageId ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                              ImageId cache_img_id);

    /// Creates a new image with provided image info and copies subresources from image_id
    [[nodiscard]] ImageId ExpandImage(const ImageInfo& info, ImageId image_id);

    /// Reuploads image contents.
    void RefreshImage(Image& image);

    /// Retrieves the sampler that matches the provided S# descriptor.
    /// extra_lod_bias: gow3, added to the S#'s bias (reduced scene rendering).
    [[nodiscard]] vk::Sampler GetSampler(const AmdGpu::Sampler& sampler,
                                         AmdGpu::BorderColorBuffer border_color_base,
                                         bool is_depth, float extra_lod_bias = 0.0f);

    /// Retrieves the image with the specified id.
    Image* TryGetImage(ImageId id, u64 uid) {
        if (!slot_images.is_allocated(id)) return nullptr;
        auto& image = slot_images[id];
        return !uid || image.image_uid == uid ? &image : nullptr;
    }
    [[nodiscard]] Image& GetImage(ImageId id) {
        auto& image = slot_images[id];
        TouchImage(image);
        return image;
    }

    /// Retrieves the image view with the specified id.
    [[nodiscard]] ImageView& GetImageView(ImageId id) {
        return slot_image_views[id];
    }

    /// Whether `image` can stand for a depth buffer's stencil plane: the format-less placeholder
    /// FindDepthTarget creates, or an 8-bit texture of the stencil.
    static bool IsStencilProxyCandidate(const Image& image) {
        return image.info.pixel_format == vk::Format::eUndefined || image.info.num_bits == 8;
    }

    /// Get the associated depth stencil image if it is still valid.
    ImageId GetAssociatedDepth(Image& image) {
        if (!image.depth_id) {
            return {};
        }
        if (!IsStencilProxyCandidate(image)) {
            // A color texture reusing the stencil's memory reads its own data.
            image.DisassociateDepth();
            return {};
        }
        if (slot_images.is_allocated(image.depth_id)) {
            auto& depth_image = slot_images[image.depth_id];
            if (depth_image.image_uid == image.depth_uid &&
                depth_image.flags & ImageFlagBits::Registered) {
                return image.depth_id;
            }
        }
        // The linked depth image is no longer valid, disassociate it.
        image.DisassociateDepth();
        return {};
    }

    enum class MetaType {
        CMask,
        FMask,
        HTile,
    };

    struct MetaDataInfo {
        MetaType type;
        ImageId owner_id{};
        u64 owner_uid = 0;
        u32 num_samples = 1;
        s32 clear_mask = -1;
    };

    /// Registers (or rebinds) a metadata surface owner. A clear recorded while another
    /// image owned the same surface is preserved for the new owner.
    void RegisterMeta(VAddr address, MetaDataInfo info);
    /// Removes a metadata surface only if it is still owned by the given image.
    bool UnregisterMeta(VAddr address, u64 owner_uid);

    /// Returns meta type if the specified address is a metadata surface.
    std::optional<MetaType> IsMeta(VAddr address) const {
        std::shared_lock lock{metas_mutex};
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.type;
        }
        return std::nullopt;
    }

    /// Returns true if a slice of the specified metadata surface has been cleared.
    bool IsMetaCleared(VAddr address, u32 slice) const {
        std::shared_lock lock{metas_mutex};
        const auto& it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it.value().clear_mask & (1u << slice);
        }
        return false;
    }

    /// Clears all slices of the specified metadata surface.
    bool ClearMeta(VAddr address) {
        std::unique_lock lock{metas_mutex};
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            it.value().clear_mask = u32(-1);
            return true;
        }
        return false;
    }

    /// gow3 2 Nov 2026 (GitHub #161, Uncharted 1 water without reflections): HTILE clears of
    /// depth images that were freed when another image took their memory (GOW3_HTILE_KEEP_CLEARS,
    /// texture_cache.cpp). Whether it is on.
    static bool KeepHtileClears();

    /// gow3 (GOW3_HTILE_KEEP_CLEARS): a shader fill of the HTILE surface of a depth image freed
    /// since (no live metadata there). The clear is kept for the depth image that comes back with
    /// the same HTILE address. True when the address was such an HTILE surface.
    bool ClearRetiredMeta(VAddr address);

    /// Updates the state of a slice of the specified metadata surface.
    bool TouchMeta(VAddr address, u32 slice, bool is_clear) {
        std::unique_lock lock{metas_mutex};
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            if (is_clear) {
                it.value().clear_mask |= 1u << slice;
            } else {
                it.value().clear_mask &= ~(1u << slice);
            }
            return true;
        }
        return false;
    }

    /// Runs the garbage collector.
    void RunGarbageCollector();

    template <typename Func>
    void ForEachImageInRegion(VAddr cpu_addr, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        ImageIds images;
        ForEachPage(cpu_addr, size, [this, &images, cpu_addr, size, func](u64 page) {
            const auto it = page_table.find(page);
            if (it == nullptr) {
                if constexpr (BOOL_BREAK) {
                    return false;
                } else {
                    return;
                }
            }
            for (const ImageId image_id : *it) {
                Image& image = slot_images[image_id];
                if (image.flags & ImageFlagBits::Picked) {
                    continue;
                }
                if (!image.Overlaps(cpu_addr, size)) {
                    continue;
                }
                image.flags |= ImageFlagBits::Picked;
                images.push_back(image_id);
                if constexpr (BOOL_BREAK) {
                    if (func(image_id, image)) {
                        return true;
                    }
                } else {
                    func(image_id, image);
                }
            }
            if constexpr (BOOL_BREAK) {
                return false;
            }
        });
        for (const ImageId image_id : images) {
            slot_images[image_id].flags &= ~ImageFlagBits::Picked;
        }
    }

private:
    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachPage(PAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> Traits::PageBits;
        for (u64 page = addr >> Traits::PageBits; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    /// gow3: a recorded image-to-staging copy, written to guest memory after a GPU wait.
    struct PendingDownload {
        VAddr guest_address;
        u32 size;
        Vulkan::StagingBufferRef staging;
    };
    /// Records the copy of a GPU-modified image into a deferred staging allocation.
    std::optional<PendingDownload> RecordImageDownload(ImageId image_id);

    /// gow3 16 Oct: tiny GPU-written images (one row of at most 4 KiB, linear or a single texel)
    /// go back to guest memory with the next end-of-pipe fence (ProcessTinyReadbacks). Uncharted 2
    /// reads its aim focus distance from a 1x1 R32F render target; never copied back, it stayed 0
    /// and everything behind Nate was blurred while aiming. The general deferred image readback
    /// (GOW3_READBACK_LINEAR + GOW3_DEFERRED_READBACK) fixed it too, but a CPU read of a pending
    /// copy made the game thread wait for the GPU (~50 times a second) and U2 asserted
    /// m_gfxEopTick in FrameBegin. GOW3_TINY_IMAGE_READBACK=1: on (set for U2 by the launcher).
    [[nodiscard]] bool IsTinyReadbackImage(const Image& image) const;
    void QueueTinyReadback(ImageId image_id, const Image& image);
    void ProcessTinyReadbacks();
    void CancelTinyReadbacks(VAddr address, u64 size);

    /// Thread function for copying downloaded images out to CPU memory.
    void DownloadedImagesThread(const std::stop_token& token);

    /// Create an image from the given parameters
    [[nodiscard]] ImageId InsertImage(const ImageInfo& info, VAddr cpu_addr);

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageId image_id);
    void TrackImageHead(ImageId image_id);
    void TrackImageTail(ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageId image_id);
    void UntrackImageHead(ImageId image_id);
    void UntrackImageTail(ImageId image_id);

    // spartanport: use the same mapped guest range when marking and checking a small image.
    static std::optional<u64> MaybeDirtyHash(const Image& image);

    void MarkAsMaybeDirty(ImageId image_id, Image& image);

    /// Removes the image and any views/surface metas that reference it. immediate erases the
    /// slot now (only when the caller proved the GPU finished using the image).
    void DeleteImage(ImageId image_id, bool immediate = false);

    /// gow3: evicts unused cached images that the GPU has finished with, and releases idle
    /// staging/arena memory, at a caller-safe point before a retried insertion. protect_a/b are
    /// live image ids the caller still holds and must not be evicted. Returns true if anything
    /// was returned to the driver.
    bool ReclaimForAllocation(ImageId protect_a = {}, ImageId protect_b = {});

    /// gow3: inserts an image, reclaiming and retrying on out-of-memory after the failed slot
    /// was discarded. Final failure reports the actual VkResult and stops cleanly.
    [[nodiscard]] ImageId CreateImageWithReclaim(const ImageInfo& info,
                                                 ImageId protect_a = {}, ImageId protect_b = {});

    /// Touch the image in the LRU cache.
    void TouchImage(const Image& image);

    void FreeImage(ImageId image_id, bool immediate = false) {
        const auto& image = slot_images[image_id];
        ResolveReadbacks(image.info.guest_address, image.info.guest_size, true,
                         ReadbackSource::ImageFree);
        UntrackImage(image_id);
        UnregisterImage(image_id);
        DeleteImage(image_id, immediate);
    }

    void GarbageCollectImages();
    void GarbageCollectSamplers();

private:
    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    AmdGpu::Liverpool* liverpool;
    BufferCache& buffer_cache;
    PageManager& tracker;
    BlitHelper blit_helper;
    TileManager tile_manager;
    Common::SlotVector<Image> slot_images;
    Common::SlotVector<ImageView> slot_image_views;
    tsl::robin_map<u64, Sampler> samplers;
    std::unordered_set<ImageId> download_images;
    std::unordered_set<ImageId> tiny_downloads; ///< gow3: under download_images_mutex
    std::vector<std::pair<VAddr, u64>> tiny_ranges; ///< gow3: under tiny_mutex (TakeTinyReadbacks)
    std::mutex tiny_mutex;
    u32 tiny_landed = 0; ///< gow3: 5 s statistics (under tiny_mutex)
    VAddr tiny_last_address = 0;
    std::chrono::steady_clock::time_point tiny_report{};
    const bool tiny_readbacks = [] {
        const char* value = std::getenv("GOW3_TINY_IMAGE_READBACK");
        return value && value[0] == '1'; // on for Uncharted 2 (tools/probe_uncharted.py)
    }();
    u64 total_used_memory = 0;
    /// gow3: memory held by the texture cache itself (the sum of registered images), separate
    /// from total_used_memory (the driver's usage of every allocation on the device).
    u64 cache_used_memory = 0;
    u64 gc_evictions = 0; ///< gow3: pressure report
    // gow3: count old GPU-written images retained by the latest pass for pressure diagnostics.
    u64 gc_kept = 0, gc_kept_bytes = 0;
    std::chrono::steady_clock::time_point gc_report_time{};
    u64 trigger_gc_memory = 0;
    u64 pressure_gc_memory = 0;
    u64 critical_gc_memory = 0;
    /// gow3: device-wide memory levels the cache thresholds below are derived from.
    u64 global_trigger_gc_memory = 0;
    u64 global_pressure_gc_memory = 0;
    u64 global_critical_gc_memory = 0;
    u64 gc_budget = 0;
    std::thread::id command_thread{};
    u64 total_used_samplers = 0;
    u64 trigger_gc_samplers = 0;
    u64 pressure_gc_samplers = 0;
    u64 critical_gc_samplers = 0;
    u64 gc_tick = 0;
    Common::LeastRecentlyUsedCache<ImageId, u64> lru_cache;
    Common::LeastRecentlyUsedCache<u64, u64> sampler_lru_cache;
    const bool readback_linear_images;
    const bool deferred_readbacks = [] {
        const char* value = std::getenv("GOW3_DEFERRED_READBACK");
        return value && value[0] == '1';
    }();
    /// gow3: GOW3_STALE_READBACK=1 (needs deferred readbacks). A pending copy only blocks CPU
    /// writes: CPU reads see the version the GPU published last (one frame late) instead of
    /// waiting for the GPU. Writes still wait, so no byte is lost.
    const bool stale_readbacks = deferred_readbacks && [] {
        const char* value = std::getenv("GOW3_STALE_READBACK");
        return value && value[0] == '1';
    }();
    template <bool track>
    void WatchReadback(VAddr address, u64 size);
    struct ReadbackImageStat {
        VAddr address;
        u32 width, height, bits, copies, cpu_accesses;
        vk::Format format;
        u64 Bytes() const { return u64{width} * height * bits / 8; }
    };
    std::array<ReadbackImageStat, 16> readback_images{};
    u64 readbacks_released = 0;
    ReadbackQueue<Vulkan::StagingBufferRef> pending_readbacks;
    std::mutex readback_mutex;
    std::atomic<bool> has_pending_readbacks{false};
    u64 readbacks_queued = 0, readbacks_completed = 0, readbacks_waited = 0;
    u64 readbacks_canceled = 0, readbacks_peak_bytes = 0;
    std::chrono::steady_clock::time_point readback_report = std::chrono::steady_clock::now();
    ReadbackSourceStats readback_sources;
    void RetireReadbacks();
    PageTable page_table;
    /// gow3: recursive so an out-of-memory reclaim can run from inside an image insertion
    /// that already holds the cache lock (same thread).
    std::recursive_mutex mutex;
    /// gow3: images with the same guest address (guarded by `mutex`). `backing` holds the
    /// complete contents; `writer` is a newer write not yet copied into it.
    struct AliasState {
        u64 backing_uid{};
        u64 writer_uid{};
        ImageId backing{};
        ImageId writer{};
        u32 members{};
        void ResetAuthority() {
            const u32 count = members;
            *this = {};
            members = count;
        }
    };
    tsl::robin_map<VAddr, AliasState> alias_states;
    std::atomic<u64> alias_generation{};
    [[nodiscard]] bool IsLiveImage(ImageId image_id, u64 image_uid) const {
        return image_id && slot_images.is_allocated(image_id) &&
               slot_images[image_id].image_uid == image_uid;
    }
    template <typename Func>
    void ForEachAlias(const Image& image, Func&& func);
    void SynchronizeAlias(ImageId image_id);
    [[nodiscard]] bool CommitAliasWriter(AliasState& state);
    void CopyAlias(ImageId src_id, ImageId dst_id, const Extent3D& extent);
    void InvalidateAlias(Image& image);
    // gow3: FindImage results for unchanged image registrations (guarded by `mutex`).
    struct FindImageCacheEntry {
        VAddr address = 0;
        u64 size = 0;
        Extent3D extent{};
        vk::Format format{};
        AmdGpu::ImageType type{};
        bool exact_fmt = false;
        BindingType binding{};
        u32 levels = 0;
        u32 layers = 0;
        u64 generation = ~0ULL;
        ImageId image_id{};
        int view_mip = -1;
        int view_slice = -1;
    };
    std::array<FindImageCacheEntry, 1024> find_image_cache{};
    std::atomic<u64> registry_generation{0};
    std::mutex samplers_mutex;
    std::mutex download_images_mutex;
    tsl::robin_map<VAddr, MetaDataInfo> surface_metas;
    /// gow3 5 Nov 2026: guards surface_metas. FreeImage erases entries on guest threads (unmaps,
    /// under the cache mutex) while the GPU command thread looks them up per draw and dispatch
    /// without that mutex; a robin map moves entries on erase, so a lookup could read a moved slot.
    mutable Common::SrwSharedMutex metas_mutex;
    size_t MetaCount() const {
        std::shared_lock lock{metas_mutex};
        return surface_metas.size();
    }
    /// gow3 (GOW3_HTILE_KEEP_CLEARS): HTILE surfaces of freed depth images, by HTILE address.
    struct RetiredHtile {
        VAddr depth_address;
        bool cleared;
    };
    tsl::robin_map<VAddr, RetiredHtile> retired_htiles;
    /// gow3 (Mevlock 670bf18f, 33de4f47): most layers, and most bytes, a request for a depth
    /// array at an address asked for (PadDepthLayers).
    struct DepthArraySeen {
        u32 layers = 0;
        u64 bytes = 0;
    };
    tsl::robin_map<VAddr, DepthArraySeen> depth_array_layers;
    void PadDepthLayers(ImageInfo& info, const ImageInfo& requested);
};

} // namespace VideoCore
