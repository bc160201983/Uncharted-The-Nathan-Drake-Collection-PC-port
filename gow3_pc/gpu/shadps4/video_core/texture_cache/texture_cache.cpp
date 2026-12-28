// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <xxhash.h>
#include <bit>
#include <cstdlib>
#include <thread>
#include "video_core/amdgpu/liverpool.h"

#include "gow3_toggles.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_wait_diagnostics.h"
#include "video_core/texture_cache/aliasing.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "gow3_prompts.h"
#include "video_core/texture_cache/tile_manager.h"

// src/runtime_videodec.c: the last decoded video frame buffer (diagnostics).
extern "C" volatile unsigned long long runtime_video_frame_lo, runtime_video_frame_hi;

namespace VideoCore {

// gow3 2 Nov 2026 (GOW3_HTILE_KEEP_CLEARS): set while UnmapMemory (guest threads) frees images.
static thread_local bool unmapping_images = false;

// gow3: the live texture cache whose allocations ask for memory reclaim on OOM. The callback
// wrapper in image.cpp serializes registration/removal against in-flight callbacks.
static std::atomic<TextureCache*> g_active_texture_cache{nullptr};

static constexpr u64 PageShift = 12;
static constexpr u64 NumFramesBeforeRemoval = 32;

// gow3 24 Oct 2026 (GitHub #140): GOW3_MIP_TRACE=1 logs, once per image and case (400 at most),
// single-level images inside a mip chain that are not taken as one of its mips (with the chain's
// layout), and with GOW3_MIP_TARGETS=1 the render targets moved into a mip and the mips kept over a
// later chance overlap.
static bool MipTraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("GOW3_MIP_TRACE");
        return value && value[0] == '1';
    }();
    return enabled;
}

static void TraceMip(const char* what, const ImageInfo& image, const ImageInfo& chain, s32 mip,
                     s32 slice) {
    {
        static std::mutex trace_mutex;
        static std::unordered_set<u64> seen;
        const u64 key = reinterpret_cast<u64>(what) ^ image.guest_address * 31 ^
                        u64{image.size.width} << 48 ^ u64{image.size.height} << 32 ^
                        chain.guest_address * 0x9E3779B97F4A7C15ull;
        std::scoped_lock lock{trace_mutex};
        if (seen.size() >= 400 || !seen.insert(key).second) {
            return;
        }
    }
    char layout[384] = {};
    size_t used = 0;
    for (u32 m = 0; m < chain.resources.levels && m < 7 && used + 48 < sizeof(layout); ++m) {
        const auto& level = chain.mips_layout[m];
        const int n = std::snprintf(layout + used, sizeof(layout) - used,
                                    " [%u +%#x pitch %u size %#x]", m, level.offset, level.pitch,
                                    level.size);
        used += n > 0 ? size_t(n) : 0;
    }
    std::printf("Mip trace: %s: %#llx %ux%u %s pitch %u tile %u layers %u bytes %#x; chain %#llx "
                "%ux%u pitch %u tile %u pow2 %u levels %u layers %u; mip %d slice %d;%s\n",
                what, static_cast<unsigned long long>(image.guest_address), image.size.width,
                image.size.height, vk::to_string(image.pixel_format).c_str(), image.pitch,
                u32(image.tile_mode), image.resources.layers, image.guest_size,
                static_cast<unsigned long long>(chain.guest_address), chain.size.width,
                chain.size.height, chain.pitch, u32(chain.tile_mode), u32(chain.props.is_pow2),
                chain.resources.levels, chain.resources.layers, mip, slice, layout);
    std::fflush(stdout);
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    g_active_texture_cache.store(this, std::memory_order_release);
    SetGpuMemoryReclaimCallback([] {
        TextureCache* cache = g_active_texture_cache.load(std::memory_order_acquire);
        return cache && cache->ReclaimForAllocation();
    });
    std::printf("GPU: deferred image readback %s (64 copies, 64 MiB pending limit)%s\n",
                deferred_readbacks ? "enabled" : "disabled",
                stale_readbacks ? "; CPU reads use the previous frame's copy" : "");
    if (ImageInfo::MipTargetsEnabled()) {
        std::printf("GPU: render targets at a mip of a larger image draw into that mip "
                    "(GOW3_MIP_TARGETS)\n");
    }

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters. These are thresholds for the texture cache's own
    // memory (cache_used_memory); GarbageCollectImages derives them from the device-wide budget
    // while leaving room for the non-image allocations (buffers, arenas, staging).
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        global_trigger_gc_memory = trigger_gc_memory;
        global_pressure_gc_memory = pressure_gc_memory;
        global_critical_gc_memory = critical_gc_memory;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    gc_budget = static_cast<u64>(std::max<s64>(device_local_memory, 0));
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    global_pressure_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      DEFAULT_PRESSURE_GC_MEMORY));
    global_critical_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      DEFAULT_CRITICAL_GC_MEMORY));
    global_trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
    trigger_gc_memory = global_trigger_gc_memory;
    pressure_gc_memory = global_pressure_gc_memory;
    critical_gc_memory = global_critical_gc_memory;
}

TextureCache::~TextureCache() {
    // Clear the callback first (it serializes against an in-flight callback on another thread),
    // then drop the owner pointer.
    if (g_active_texture_cache.load(std::memory_order_acquire) == this) {
        SetGpuMemoryReclaimCallback(nullptr);
        g_active_texture_cache.store(nullptr, std::memory_order_release);
    }
    if (deferred_readbacks) {
        scheduler.Finish();
        std::scoped_lock lock{readback_mutex};
        RetireReadbacks();
    }
}

template <bool track>
void TextureCache::WatchReadback(VAddr address, u64 size) {
    if (stale_readbacks) {
        tracker.UpdatePageWatchers<track, false>(address, size);
    } else {
        tracker.UpdatePageWatchers<track, true>(address, size);
    }
}

void TextureCache::RetireReadbacks() {
    pending_readbacks.Retire([this](u64 tick) { return scheduler.IsFree(tick); },
        [this](auto& entry) {
            if (entry.valid) {
                entry.payload.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(entry.address),
                    entry.payload.mapped, entry.size);
                if (entry.watched) WatchReadback<false>(entry.address, entry.size);
                ++readbacks_completed;
            }
            runtime.GetStagingPool().FreeDeferred(entry.payload);
        });
    has_pending_readbacks.store(pending_readbacks.Bytes() != 0, std::memory_order_release);
}

bool TextureCache::ResolveReadbacks(VAddr address, u64 size, bool assume_locks,
                                    ReadbackSource source) {
    if (!deferred_readbacks || !has_pending_readbacks.load(std::memory_order_acquire)) return false;
    {
        std::scoped_lock lock{readback_mutex};
        // Stale mode, byte rule: God of War III writes every frame to the page that holds a
        // 1x1 exposure copy, but not to its bytes. That write need not wait for the GPU: the
        // copy only stops protecting its page and is still published when the GPU is done.
        if (stale_readbacks && source == ReadbackSource::CpuWrite) {
            readbacks_released += pending_readbacks.ReleaseOutside(address, size, 64_KB,
                [this](auto& entry) { WatchReadback<false>(entry.address, entry.size); });
        }
        if (!pending_readbacks.RequiredTick(address, size)) return false;
    }
    const auto resolve = [this, address, size, source] {
        const bool diag = Vulkan::WaitDiagnostics::Enabled();
        std::scoped_lock lock{readback_mutex};
        bool waited = false;
        u64 wait_ns = 0;
        if (diag && (source == ReadbackSource::CpuRead || source == ReadbackSource::CpuWrite)) {
            // Which copied image the CPU touched while its copy was pending.
            for (auto& image : readback_images) {
                if (image.copies && address < image.address + image.Bytes() && image.address < address + size) {
                    ++image.cpu_accesses;
                }
            }
        }
        Gow3Stats::Timer readback_timer{Gow3Stats::t_readback_wait};
        if (const u64 tick = pending_readbacks.RequiredTick(address, size)) {
            ++readbacks_waited;
            waited = !scheduler.IsFree(tick);
            const auto start = diag ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
            scheduler.Wait(tick);
            if (diag) {
                wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - start).count();
            }
            RetireReadbacks();
        }
        if (diag) readback_sources.Record(source, waited, wait_ns, size);
    };
    if (assume_locks) resolve();
    else liverpool->SendCommand<true>(resolve);
    return true;
}

void TextureCache::CancelReadbacks(VAddr address, u64 size) {
    if (!deferred_readbacks) return;
    std::scoped_lock lock{readback_mutex};
    pending_readbacks.Cancel(address, size, [this](auto& entry) {
        if (entry.watched) WatchReadback<false>(entry.address, entry.size);
        ++readbacks_canceled;
    });
}

// gow3: every copy is recorded first and the GPU is waited for once. A wait per image (as
// before) left the GPU mostly idle in God of War III's gameplay, at about 2 FPS.
bool TextureCache::IsTinyReadbackImage(const Image& image) const {
    // One row of texels, linear (or a single texel): its guest bytes are then contiguous and in
    // texel order (a tiled image's texels are swizzled within its tiles).
    if (!tiny_readbacks || image.info.guest_address == 0 || image.info.props.is_depth ||
        image.info.size.height != 1 || image.info.size.depth != 1 ||
        image.info.resources.layers != 1 || (image.info.props.is_tiled && image.info.size.width > 1)) {
        return false;
    }
    const u64 bytes = u64{image.info.size.width} * (image.info.num_bits / 8);
    return bytes != 0 && bytes <= 4096;
}

void TextureCache::QueueTinyReadback(ImageId image_id, const Image& image) {
    if (!IsTinyReadbackImage(image)) {
        return;
    }
    std::unique_lock lk{download_images_mutex};
    tiny_downloads.emplace(image_id);
}

void TextureCache::CancelTinyReadbacks(VAddr, u64) {
    // The copies go through the buffer cache (GPU-written range, end-of-pipe readback), which
    // handles CPU writes and unmaps of the range itself.
}

std::vector<std::pair<VAddr, u64>> TextureCache::TakeTinyReadbacks() {
    std::scoped_lock lock{tiny_mutex};
    return std::exchange(tiny_ranges, {});
}

// gow3 16 Oct: the image's texels are copied into the buffer cache's copy of its guest bytes
// (marked GPU-written there), and the range joins the end-of-pipe readbacks of the rasterizer
// (Rasterizer::ReadBackEopResults, unprotected): the fence after it is written once the bytes
// are in guest memory. Landing on its own after the fence (the first version), a copy could
// overwrite memory the game had already reused after seeing that fence (U2 asserted
// m_gfxEopTick after skipping a movie).
void TextureCache::ProcessTinyReadbacks() {
    if (!tiny_readbacks) {
        return;
    }
    std::unordered_set<ImageId> ids;
    {
        std::unique_lock lk{download_images_mutex};
        if (tiny_downloads.empty()) {
            return;
        }
        ids.swap(tiny_downloads);
    }
    for (const ImageId image_id : ids) {
        if (!slot_images.is_allocated(image_id)) {
            continue;
        }
        Image& image = slot_images[image_id];
        if (False(image.flags & ImageFlagBits::Registered) ||
            False(image.flags & ImageFlagBits::GpuModified) || !IsTinyReadbackImage(image)) {
            continue;
        }
        const u32 bytes_per_texel = image.info.num_bits / 8;
        const u32 bytes = image.info.size.width * bytes_per_texel;
        const VAddr address = image.info.guest_address;
        const auto [buffer, offset] = buffer_cache.ObtainBuffer(address, bytes, true, false);
        if (offset % bytes_per_texel != 0) {
            continue;
        }
        const vk::BufferImageCopy copy = {
            .bufferOffset = offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            .imageOffset = {0, 0, 0},
            .imageExtent = {image.info.size.width, 1, 1},
        };
        runtime.DownloadImage(&image, buffer, std::span{&copy, 1});
        std::scoped_lock lock{tiny_mutex};
        if (tiny_ranges.size() < 64) {
            tiny_ranges.emplace_back(address, bytes);
        }
        ++tiny_landed;
        tiny_last_address = address;
    }
    std::scoped_lock lock{tiny_mutex};
    const auto now = std::chrono::steady_clock::now();
    if (tiny_landed && now - tiny_report >= std::chrono::seconds(5)) {
        std::printf("Tiny image readbacks (5 s): %u copied (last %#llx)\n", tiny_landed,
                    static_cast<unsigned long long>(tiny_last_address));
        std::fflush(stdout);
        tiny_landed = 0;
        tiny_report = now;
    }
}

void TextureCache::ProcessDownloadImages() {
    ProcessTinyReadbacks();
    if (deferred_readbacks) {
        // Upload workers must finish reading RAM before these pages become inaccessible.
        scheduler.WaitHostCopies();
        std::scoped_lock readback_lock{readback_mutex};
        RetireReadbacks();
        std::unique_lock lock{download_images_mutex};
        for (const ImageId image_id : download_images) {
            const auto& image = slot_images[image_id];
            if (False(image.flags & ImageFlagBits::GpuModified)) continue;
            const u64 size = u64{image.info.pitch} * image.info.size.height *
                image.info.size.depth * image.info.resources.layers * (image.info.num_bits / 8);
            if (!pending_readbacks.CanFit(size)) {
                ++readbacks_waited;
                scheduler.Finish();
                RetireReadbacks();
            }
            if (auto copy = RecordImageDownload(image_id)) {
                if (!pending_readbacks.CanFit(copy->size)) {
                    scheduler.Finish();
                    copy->staging.Invalidate();
                    Core::Memory::Instance()->TryWriteBacking(
                        std::bit_cast<u8*>(copy->guest_address), copy->staging.mapped, copy->size);
                    runtime.GetStagingPool().FreeDeferred(copy->staging);
                } else {
                    if (Vulkan::WaitDiagnostics::Enabled()) {
                        // Which images go back to RAM each frame (the report lists the busiest).
                        auto* slot = std::ranges::find(readback_images, image.info.guest_address,
                                                       &ReadbackImageStat::address);
                        if (slot == readback_images.end()) {
                            slot = std::ranges::find(readback_images, VAddr{0}, &ReadbackImageStat::address);
                        }
                        if (slot != readback_images.end()) {
                            *slot = {image.info.guest_address, image.info.size.width,
                                     image.info.size.height, image.info.num_bits, slot->copies + 1,
                                     slot->cpu_accesses, image.info.pixel_format};
                        }
                    }
                    // Publish the pending readback and flag before arming page protection so a
                    // faulting guest thread never observes has_pending_readbacks == false.
                    pending_readbacks.Push(copy->guest_address, copy->size,
                        scheduler.CurrentTick(), copy->staging);
                    has_pending_readbacks.store(true, std::memory_order_release);
                    WatchReadback<true>(copy->guest_address, copy->size);
                    ++readbacks_queued;
                    readbacks_peak_bytes = std::max(readbacks_peak_bytes, pending_readbacks.Bytes());
                }
            }
        }
        download_images.clear();
        if (Vulkan::WaitDiagnostics::Enabled()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - readback_report >= std::chrono::seconds(5)) {
                std::printf("Readback profile: queued %llu, completed %llu, demand/budget waits %llu, canceled %llu, pending %.2f MiB, peak %.2f MiB\n",
                    static_cast<unsigned long long>(readbacks_queued),
                    static_cast<unsigned long long>(readbacks_completed),
                    static_cast<unsigned long long>(readbacks_waited),
                    static_cast<unsigned long long>(readbacks_canceled),
                    pending_readbacks.Bytes() / 1048576.0, readbacks_peak_bytes / 1048576.0);
                readbacks_queued = readbacks_completed = readbacks_waited = readbacks_canceled = 0;
                readbacks_peak_bytes = pending_readbacks.Bytes();
                readback_sources.Report(stdout);
                if (stale_readbacks) {
                    std::printf("Readback byte rule: %llu CPU writes went on without waiting\n",
                                static_cast<unsigned long long>(readbacks_released));
                    readbacks_released = 0;
                }
                std::ranges::sort(readback_images, std::greater{}, &ReadbackImageStat::copies);
                for (u32 i = 0; i < 4 && readback_images[i].copies; ++i) {
                    const auto& r = readback_images[i];
                    std::printf("Readback image %#llx: %ux%u, %u bits, %s, %u copies, %u CPU accesses "
                                "while pending\n",
                                static_cast<unsigned long long>(r.address), r.width, r.height, r.bits,
                                vk::to_string(r.format).c_str(), r.copies, r.cpu_accesses);
                }
                readback_images = {};
                readback_report = now;
            }
        }
        return;
    }
    std::unique_lock lk{download_images_mutex};
    boost::container::small_vector<PendingDownload, 16> pending;
    for (const ImageId image_id : download_images) {
        if (auto download = RecordImageDownload(image_id)) {
            pending.push_back(*download);
        }
    }
    download_images.clear();
    if (pending.empty()) {
        return;
    }
    scheduler.Finish();
    for (const PendingDownload& download : pending) {
        download.staging.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(download.guest_address),
                                                  download.staging.mapped, download.size);
        runtime.GetStagingPool().FreeDeferred(download.staging);
    }
}

std::optional<TextureCache::PendingDownload> TextureCache::RecordImageDownload(ImageId image_id) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return std::nullopt;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, true);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    return PendingDownload{image.info.guest_address, download_size, download};
}

// gow3: images sharing guest memory (aliases), ported from cuesta4/shadPS4 (eltutz) commit
// 189ca3b6. A write to one is copied into the others before they are read, as on the PS4,
// where they are the same memory.
static bool Covers(const Extent3D& extent, const ImageInfo& info) {
    return extent.width == info.size.width && extent.height == info.size.height &&
           extent.depth == info.size.depth;
}

static bool CanAlias(const Image& lhs, const Image& rhs) {
    return GetAliasCopyExtent(lhs.info, rhs.info) || GetAliasCopyExtent(rhs.info, lhs.info);
}

template <typename Func>
void TextureCache::ForEachAlias(const Image& image, Func&& func) {
    const auto page = page_table.find(image.info.guest_address >> Traits::PageBits);
    if (page == nullptr) {
        return;
    }
    for (const ImageId candidate_id : *page) {
        Image& candidate = slot_images[candidate_id];
        if (&candidate != &image && candidate.info.guest_address == image.info.guest_address &&
            CanAlias(candidate, image)) {
            func(candidate_id, candidate);
        }
    }
}

void TextureCache::SynchronizeAlias(ImageId image_id) {
    Image& dst = slot_images[image_id];
    if (False(dst.flags & ImageFlagBits::Aliased)) {
        return;
    }
    const auto state_it = alias_states.find(dst.info.guest_address);
    if (state_it == alias_states.end()) {
        return;
    }
    AliasState& state = state_it.value();
    if (!IsLiveImage(state.backing, state.backing_uid)) {
        if (!IsLiveImage(state.writer, state.writer_uid)) {
            state.ResetAuthority();
            return;
        }
        state.backing = state.writer, state.backing_uid = state.writer_uid;
        state.writer = {}, state.writer_uid = 0;
    }
    if (state.writer == image_id && state.writer_uid == dst.image_uid) {
        return;
    }
    if (!CommitAliasWriter(state)) {
        state.ResetAuthority();
        return;
    }
    Image& current = slot_images[state.backing];
    const std::optional extent = GetAliasCopyExtent(current.info, dst.info);
    if (state.backing == image_id || current.alias_generation <= dst.alias_generation || !extent) {
        return;
    }
    CopyAlias(state.backing, image_id, *extent);
    dst.alias_generation = current.alias_generation;
    const std::optional reverse = GetAliasCopyExtent(dst.info, current.info);
    if (reverse && Covers(*reverse, current.info) && !Covers(*extent, dst.info)) {
        state.backing = image_id, state.backing_uid = dst.image_uid;
    }
}

bool TextureCache::CommitAliasWriter(AliasState& state) {
    if (!state.writer) {
        return true;
    }
    if (!IsLiveImage(state.writer, state.writer_uid) ||
        !IsLiveImage(state.backing, state.backing_uid)) {
        return false;
    }
    Image& writer = slot_images[state.writer];
    Image& backing = slot_images[state.backing];
    if (state.writer != state.backing && writer.alias_generation > backing.alias_generation) {
        const std::optional extent = GetAliasCopyExtent(writer.info, backing.info);
        if (!extent) {
            return false;
        }
        CopyAlias(state.writer, state.backing, *extent);
        backing.alias_generation = writer.alias_generation;
    }
    state.writer = {}, state.writer_uid = 0;
    return true;
}

void TextureCache::CopyAlias(ImageId src_id, ImageId dst_id, const Extent3D& extent) {
    Image& dst = slot_images[dst_id];
    runtime.CopyAliasImage(&slot_images[src_id], &dst, {extent.width, extent.height, extent.depth});
    dst.flags |= ImageFlagBits::GpuModified;
    dst.flags &= ~ImageFlagBits::Dirty;
}

void TextureCache::PublishAliasWrite(ImageId image_id) {
    Image& image = slot_images[image_id];
    image.alias_generation = ++alias_generation;
    if (False(image.flags & ImageFlagBits::Aliased)) {
        return;
    }
    std::scoped_lock lock{mutex};
    AliasState& state = alias_states[image.info.guest_address];
    if (IsLiveImage(state.backing, state.backing_uid) &&
        !CanAlias(image, slot_images[state.backing])) {
        state.ResetAuthority();
    }
    state.members = std::max(state.members, 2u);
    if (state.writer == image_id && state.writer_uid == image.image_uid) {
        return;
    }
    if (IsLiveImage(state.backing, state.backing_uid)) {
        const ImageInfo& backing = slot_images[state.backing].info;
        const std::optional extent = GetAliasCopyExtent(image.info, backing);
        if (extent && Covers(*extent, backing)) {
            state.backing = image_id, state.backing_uid = image.image_uid;
        } else {
            state.writer = image_id, state.writer_uid = image.image_uid;
        }
    } else {
        state.backing = image_id, state.backing_uid = image.image_uid;
    }
}

void TextureCache::InvalidateAlias(Image& image) {
    image.alias_generation = 0;
    if (True(image.flags & ImageFlagBits::Aliased)) {
        if (const auto it = alias_states.find(image.info.guest_address); it != alias_states.end()) {
            it.value().ResetAuthority();
        }
    }
}

// spartanport: every page of the image is still write-protected.
static bool FullyTracked(const Image& image) {
    return image.track_addr == image.info.guest_address &&
           image.track_addr_end == image.info.guest_address + image.info.guest_size;
}

// spartanport: marking and refresh must hash identical bytes. Unmapped images still upload
// through sparse memory; a missing hash must never turn that upload into a cache hit.
// A GPU-dirty image's guest pages may be read-protected (SPARTAN_READBACKS=2): reading them
// would force a synchronous download, and its contents come from the buffer anyway.
std::optional<u64> TextureCache::MaybeDirtyHash(const Image& image) {
    if (True(image.flags & ImageFlagBits::GpuDirty)) {
        return std::nullopt;
    }
    const auto address = image.info.guest_address;
    const auto size = image.info.guest_size;
    if (Core::Memory::Instance()->ClampRangeSize(address, size) != size) {
        return std::nullopt;
    }
    return XXH3_64bits(std::bit_cast<const u8*>(address), size);
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    // spartanport: a full upload changes the reference; refresh it before the next CPU write.
    // Once a boundary page is unprotected, writes there no longer fault: keep the reference
    // UntrackImageHead/Tail recorded while the whole image was watched.
    const bool clean = False(image.flags & ImageFlagBits::Dirty);
    if (FullyTracked(image) && (image.hash == 0 || clean)) {
        image.hash = MaybeDirtyHash(image).value_or(0);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    // A CPU write: a tiny readback still on its way must not overwrite it.
    CancelTinyReadbacks(addr, size);
    std::scoped_lock lock{mutex};
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);
    ForEachImageInRegion(pages_start, pages_end - pages_start, [&](ImageId image_id, Image& image) {
        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            InvalidateAlias(image);
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    });
}

size_t TextureCache::DebugInvalidateAll() {
    std::scoped_lock lock{mutex};
    size_t count = 0;
    for (u32 index = 0; index < slot_images.capacity(); ++index) {
        ImageId image_id{};
        image_id.index = index;
        if (!slot_images.is_allocated(image_id)) {
            continue;
        }
        Image& image = slot_images[image_id];
        if (False(image.flags & ImageFlagBits::Registered) ||
            True(image.flags & ImageFlagBits::GpuModified)) {
            continue;
        }
        InvalidateAlias(image);
        image.flags |= ImageFlagBits::CpuDirty;
        if (image.IsTracked()) {
            UntrackImage(image_id);
        }
        ++count;
    }
    return count;
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    // Partial buffer writes still need the image's untouched bytes in guest memory.
    ResolveReadbacks(address, max_size, true, ReadbackSource::GpuPartialWrite);
    std::scoped_lock lock{mutex};
    ForEachImageInRegion(address, max_size, [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // Ensure image is reuploaded when accessed again.
        InvalidateAlias(image);
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    CancelReadbacks(cpu_addr, size);
    CancelTinyReadbacks(cpu_addr, size);
    std::scoped_lock lk{mutex};

    ImageIds deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    // gow3 2 Nov 2026 (GOW3_HTILE_KEEP_CLEARS): unmapped memory keeps no HTILE (and this runs on
    // guest threads, which must not touch the GPU thread's retired_htiles).
    unmapping_images = true;
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
    unmapping_images = false;
    // gow3 (Mevlock 89d43eb4): unmapped memory holds no depth array any more.
    for (auto it = depth_array_layers.begin(); it != depth_array_layers.end();) {
        it = it->first >= cpu_addr && it->first < cpu_addr + size ? depth_array_layers.erase(it)
                                                                  : std::next(it);
    }
}

bool TextureCache::ReclaimForAllocation(ImageId protect_a, ImageId protect_b) {
    // Emergency reclaim must run on the command thread only; other threads never mutate the
    // cache/page table/LRU. It does not submit or wait while holding the cache lock.
    if (command_thread == std::thread::id{} || command_thread != std::this_thread::get_id()) {
        return false;
    }
    u32 evicted = 0;
    {
        std::scoped_lock lock{mutex};
        lru_cache.ForEachItemBelow(gc_tick, [&](ImageId image_id) -> bool {
            if (evicted >= 64) {
                return true;
            }
            if (image_id == protect_a || image_id == protect_b) {
                return false;
            }
            if (!slot_images.is_allocated(image_id)) {
                return false;
            }
            Image& image = slot_images[image_id];
            if (!(image.flags & ImageFlagBits::Registered)) {
                return false;
            }
            if (image.binding.is_bound || image.binding.is_target || image.binding.needs_rebind ||
                image.lru_touched_tick == gc_tick) {
                return false;
            }
            // Never drop GPU-written contents (render targets, storage results) here: regular GC
            // also keeps unresolved GPU images, and a render target losing its contents is worse
            // than a clean out-of-memory error.
            if (True(image.flags & ImageFlagBits::GpuModified) || image.SafeToDownload()) {
                return false;
            }
            // Only erase immediately when the GPU has finished every tick that used this image;
            // deferred destruction would not return memory before the retry.
            if (!scheduler.IsFree(image.last_used_tick)) {
                return false;
            }
            ++evicted;
            FreeImage(image_id, true);
            return evicted >= 64;
        });
    }
    if (evicted == 0 && scheduler.InSubmitCallback()) {
        return false;
    }
    u64 arena_freed = 0;
    if (!scheduler.InSubmitCallback()) {
        // Waits for previously submitted work only (does not submit the current command buffer),
        // so sparse unbinds submitted by an earlier ReclaimArenaMemory are complete.
        scheduler.WaitSubmitted();
        arena_freed = buffer_cache.FreeReleasedArenaMemory();
    }
    const u64 staging_freed = runtime.TrimStagingForPressure();
    if (evicted > 0 || arena_freed > 0 || staging_freed > 0) {
        std::printf("GPU: out of memory reclaim: %u images, %llu MiB arena, %llu MiB staging\n",
                    evicted, static_cast<unsigned long long>(arena_freed >> 20),
                    static_cast<unsigned long long>(staging_freed >> 20));
        std::fflush(stdout);
    }
    return evicted > 0 || arena_freed > 0 || staging_freed > 0;
}

ImageId TextureCache::CreateImageWithReclaim(const ImageInfo& info, ImageId protect_a,
                                             ImageId protect_b) {
    VkResult last_error = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const ImageId image_id = slot_images.insert(instance, runtime, slot_image_views, info);
        Image& image = slot_images[image_id];
        if (image.IsValid()) {
            return image_id;
        }
        last_error = image.allocation_error;
        // The insert has completed; the invalid slot was never registered or referenced.
        slot_images.erase(image_id);
        const bool out_of_memory = last_error == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
                                   last_error == VK_ERROR_OUT_OF_HOST_MEMORY;
        if (!out_of_memory) {
            break;
        }
        std::printf("GPU: image allocation failed (%s); reclaiming memory (attempt %d)\n",
                    vk::to_string(vk::Result{last_error}).c_str(), attempt + 1);
        std::fflush(stdout);
        if (!ReclaimForAllocation(protect_a, protect_b)) {
            break;
        }
    }
    LOG_CRITICAL(Render_Vulkan,
                 "Failed allocating a {}x{}x{} {} image with {} layers: {}",
                 info.size.width, info.size.height, info.size.depth,
                 vk::to_string(info.pixel_format), info.resources.layers,
                 vk::to_string(vk::Result{last_error}));
    char reason[192];
    std::snprintf(reason, sizeof(reason),
                  "Vulkan image allocation failed: %s (%ux%ux%u layers %u %s)",
                  vk::to_string(vk::Result{last_error}).c_str(), info.size.width,
                  info.size.height, info.size.depth, info.resources.layers,
                  vk::to_string(info.pixel_format).c_str());
    std::fflush(stdout);
    std::fflush(stderr);
    Vulkan::ReportGraphicsFailure(reason);
    std::fflush(nullptr);
    std::_Exit(23);
    return {};
}

// gow3 (Mevlock 670bf18f, 33de4f47): U2/U3 keep all their point-light shadow maps as one depth
// array (16 layers) at a fixed address and switch the whole array's size as the camera turns.
// A new image of the other size used to start with one layer and be recreated, copied, once for
// every further layer drawn that frame: the layers drawn earlier were lost, so those lights lost
// their shadows and dropped out for a frame. A depth image made at an address that has held a
// deeper array gets all those layers at once; the game redraws every layer each frame.
// The padding stays within twice the bytes a request at the address covered: U2 later keeps a
// single 4096x4096 shadow map at an address that held a 16-layer array (16 layers would cover
// 1 GiB of the game's CPU data and force whole-image checks). U3's 1024/1280 switch stays below
// that cap.
void TextureCache::PadDepthLayers(ImageInfo& info, const ImageInfo& requested) {
    static const bool pad = [] {
        const char* env = std::getenv("GOW3_DEPTH_ARRAY_PAD");
        return !(env && env[0] == '0');
    }();
    if (!pad || !info.props.is_depth) {
        return;
    }
    auto& seen = depth_array_layers[info.guest_address];
    seen.layers = std::max(seen.layers, requested.resources.layers);
    seen.bytes = std::max<u64>(seen.bytes, requested.guest_size);
    const u64 slice = info.guest_size / std::max(1u, info.resources.layers);
    const u32 fits = slice ? static_cast<u32>(std::min<u64>(2 * seen.bytes / slice, 2048)) : 0;
    const u32 cap = std::max(requested.resources.layers, fits);
    const u32 wanted =
        std::min(std::max(info.resources.layers, seen.layers), cap);
    // Round the layer capacity up to a power of two (still bounded by the 2x guest-bytes cap):
    // U2/U3 grow their shadow array one layer at a time, and reallocating the whole image (and
    // copying/staging it) for every added layer exhausted memory on integrated GPUs.
    const u32 grown = std::min<u32>(std::bit_ceil(wanted), cap);
    const u32 layers = std::max(requested.resources.layers, grown);
    if (layers != info.resources.layers) {
        info.resources.layers = layers;
        info.UpdateSize();
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    // gow3 (Mevlock 890b34b2): enough levels AND layers (shadPS4 #5524).
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        // Each dimension on its own (zorde23): the max of the pair could drop the other's layers.
        new_info.resources.levels =
            std::max(requested_info.resources.levels, cache_image.info.resources.levels);
        new_info.resources.layers =
            std::max(requested_info.resources.layers, cache_image.info.resources.layers);
        new_info.UpdateSize();
        PadDepthLayers(new_info, requested_info);
        const auto new_image_id = CreateImageWithReclaim(new_info, cache_image_id);
        RegisterImage(new_image_id);
        // gow3 18 Oct 2026: the insert moves every image when the slot vector grows (Reserve), so
        // `cache_image` may point into freed memory now: both are fetched again.
        auto& old_image = slot_images[cache_image_id];

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = old_image.usage;
        // spartanport: initialize added layers/mips before copying; track before uploading.
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > old_image.info.resources.layers ||
             new_info.resources.levels > old_image.info.resources.levels)) {
            TrackImage(new_image_id);
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&old_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NumFramesBeforeRemoval;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool guest_size_only =
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || guest_size_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        UNREACHABLE_MSG("Encountered unresolvable image overlap with equal memory address.");
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }
        // gow3 24 Oct 2026 (GitHub #140): GOW3_MIP_TRACE=1.
        if (MipTraceEnabled() && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels > 1 && image_info.IsCompatible(cache_image.info)) {
            const s32 mip = image_info.MipOf(cache_image.info);
            TraceMip("not a mip of its chain", image_info, cache_image.info, mip,
                     mip >= 0 ? image_info.SliceOf(cache_image.info, mip) : -1);
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        // gow3 24 Oct 2026 (GitHub #140): GOW3_MIP_TRACE=1 (here: the image may be freed below).
        if (MipTraceEnabled() && cache_image.info.resources.levels == 1 &&
            image_info.resources.levels > 1 && cache_image.info.IsCompatible(image_info)) {
            const s32 mip = cache_image.info.MipOf(image_info);
            const s32 slice = mip >= 0 ? cache_image.info.SliceOf(image_info, mip) : -1;
            if (slice < 0) {
                TraceMip("inside a new chain, not a mip of it", cache_image.info, image_info, mip,
                         slice);
            }
        }
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // spartanport: create the parent now so GPU-written child texels survive;
                // creating it later from guest memory would lose those texels.
                if (!merged_image_id) {
                    merged_image_id =
                        CreateImageWithReclaim(image_info, cache_image_id, merged_image_id);
                    RegisterImage(merged_image_id);
                    // Track before the upload reads guest memory, as UpdateImage does, so a
                    // CPU write during the upload marks the parent dirty.
                    TrackImage(merged_image_id);
                    RefreshImage(slot_images[merged_image_id]);
                }
                auto& merged_image = slot_images[merged_image_id];
                // gow3 (Mevlock a36e6ea7 / upstream PR #742 by marks-jhojan): the insert above
                // can move every image when the slot vector grows, so the child reference
                // taken at the top of this function may point at freed storage now: look it
                // up again before reading or handing its address on.
                Image& child_image = slot_images[cache_image_id];
                // spartanport: preserve a maybe-dirty child only if its guest bytes are unchanged.
                if (True(child_image.flags & ImageFlagBits::MaybeCpuDirty)) {
                    const auto hash = MaybeDirtyHash(child_image);
                    if (hash && child_image.hash == *hash) {
                        child_image.flags &= ~ImageFlagBits::MaybeCpuDirty;
                    }
                }
                // spartanport: copy only GPU-written child texels the parent's fresh upload
                // lacks; a dirty or CPU-only child would overwrite it with stale data. A
                // multisampled child is never uploaded (it stays Dirty); its texels are GPU-only.
                if (child_image.SafeToDownload() || child_image.info.num_samples > 1) {
                    // spartanport: large parents may not have upload hashes yet. Record the
                    // copied mip's mapped guest baseline before preserving GPU-only child data.
                    if (merged_image.mip_hashes[mip] == 0) {
                        const auto& layout = merged_image.info.mips_layout[mip];
                        const VAddr address = merged_image.info.guest_address + layout.offset;
                        if (Core::Memory::Instance()->ClampRangeSize(address, layout.size) ==
                            layout.size) {
                            merged_image.mip_hashes[mip] =
                                XXH3_64bits(std::bit_cast<const u8*>(address), layout.size);
                        }
                    }
                    runtime.CopyMip(&child_image, &merged_image, mip, slice);
                }
                FreeImage(cache_image_id);
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = CreateImageWithReclaim(info, image_id);
    RegisterImage(new_image_id);
    // spartanport: protect guest bytes before validating the untracked maybe-dirty source.
    TrackImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    // spartanport: a neighboring CPU write may leave the source's GPU-only texels valid.
    if (True(src_image.flags & ImageFlagBits::MaybeCpuDirty)) {
        const auto hash = MaybeDirtyHash(src_image);
        if (hash && src_image.hash == *hash) {
            src_image.flags &= ~ImageFlagBits::MaybeCpuDirty;
        }
    }
    // spartanport: a CPU write to one mip marks the whole image dirty. Refreshing a GPU-written
    // source uploads only the mips whose guest bytes changed and keeps the other GPU-written
    // mips, so the source becomes clean and its full copy below loses none of them.
    if (True(src_image.flags & ImageFlagBits::GpuModified)) {
        RefreshImage(src_image);
    }
    // spartanport: copy only GPU-written data absent from guest memory; a dirty source would
    // overwrite the replacement's fresh upload with stale texels. RefreshImage never uploads a
    // multisampled image (it stays Dirty), so its only contents are the GPU copy.
    const bool src_has_gpu_data = src_image.SafeToDownload() || src_image.info.num_samples > 1;
    RefreshImage(new_image);
    if (src_has_gpu_data) {
        runtime.CopyImage(&src_image, &new_image);
    }

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    std::scoped_lock lock{mutex};

    u64 key_hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
                   u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
                   u64(exact_fmt) << 63;
    key_hash = (key_hash ^ key_hash >> 33) * 0xFF51AFD7ED558CCDull;
    key_hash = (key_hash ^ key_hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    key_hash ^= key_hash >> 33;
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    const auto still_exact = [&] {
        if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id) {
            return false;
        }
        const Image& image = slot_images[cached.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               image.info.guest_address == info.guest_address &&
               image.info.guest_size == info.guest_size && image.info.size == info.size &&
               image.info.pixel_format == info.pixel_format;
    };
    if ((cached.generation == registry_generation.load(std::memory_order_relaxed) || still_exact()) &&
        cached.address == info.guest_address &&
        cached.size == info.guest_size && cached.extent == info.size &&
        cached.format == info.pixel_format && cached.type == info.type &&
        cached.exact_fmt == exact_fmt && cached.binding == desc.type &&
        cached.levels == info.resources.levels && cached.layers == info.resources.layers &&
        !Gow3Toggle::Disabled(Gow3Toggle::FindImageCache)) {
        Image& image = slot_images[cached.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        if (cached.view_mip > 0) {
            desc.view_info.range.base.level = cached.view_mip;
        }
        if (cached.view_slice > 0) {
            desc.view_info.range.base.layer = cached.view_slice;
        }
        return cached.image_id;
    }

    ImageIds image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        // gow3 (Mevlock 670bf18f): a depth array made with more layers answers a request for
        // fewer layers of the same size and format.
        const bool deeper_depth_array =
            info.props.is_depth && cache_image.info.props.is_depth &&
            cache_image.info.resources.levels == info.resources.levels &&
            cache_image.info.resources.layers >= info.resources.layers &&
            cache_image.info.guest_size >= info.guest_size;
        if (cache_image.info.guest_size != info.guest_size && !deeper_depth_array) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    // gow3 24 Oct 2026 (GitHub #140, GOW3_MIP_TARGETS=1): a render target that already has an
    // image of its own (made before MipOf took such targets) while it is exactly one mip of a
    // larger image goes into that mip: its contents are copied there and it is dropped, so this
    // draw and the later ones write the mip the game's shaders sample (Uncharted 3 bloom mip 1).
    // Tiny targets keep their own image (QueueTinyReadback copies it back for the CPU); a chain
    // with pending uploads is taken at a later draw, once its next use has refreshed it.
    if (image_id && desc.type == BindingType::RenderTarget && info.resources.levels == 1 &&
        (ImageInfo::MipTargetsEnabled() || MipTraceEnabled())) {
        for (const auto& cache_id : image_ids) {
            Image& chain = slot_images[cache_id];
            if (cache_id == image_id || chain.info.resources.levels <= 1 ||
                chain.info.guest_address > info.guest_address || !info.IsCompatible(chain.info) ||
                (exact_fmt && chain.info.pixel_format != info.pixel_format)) {
                continue;
            }
            const s32 mip = info.MipOf(chain.info);
            const s32 slice = mip >= 0 ? info.SliceOf(chain.info, mip) : -1;
            if (slice < 0 || !ImageInfo::MipTargetsEnabled()) {
                if (MipTraceEnabled()) {
                    TraceMip(slice < 0 ? "target with an image of its own, not a mip of"
                                       : "target with an image of its own, at a mip of",
                             info, chain.info, mip, slice);
                }
                continue;
            }
            Image& target = slot_images[image_id];
            if (IsTinyReadbackImage(target) || True(chain.flags & ImageFlagBits::Dirty)) {
                break;
            }
            const bool copy = target.SafeToDownload();
            if (copy) {
                runtime.CopyMip(&target, &chain, mip, slice);
            }
            if (target.binding.is_bound || target.binding.is_target) {
                target.binding.needs_rebind = 1u;
            }
            if (MipTraceEnabled()) {
                TraceMip(copy ? "target moved (contents copied) into" : "target moved into", info,
                         chain.info, mip, slice);
            }
            FreeImage(image_id);
            image_id = cache_id;
            view_mip = mip;
            view_slice = slice;
            break;
        }
    }
    if (!image_id) {
        // gow3 24 Oct 2026 (GitHub #140, GOW3_MIP_TARGETS=1): a later image that only overlaps by
        // chance leaves the image found as it is, without a view, and that reset the mip found
        // before: the target was drawn into the corner of mip 0 (Uncharted 3: a 512x512 light
        // table at 0x1145620000 shares memory with bloom mips 1 and 2). That mip is kept now.
        const bool keep_view = ImageInfo::MipTargetsEnabled();
        for (const auto& cache_id : image_ids) {
            const ImageId found_id = image_id;
            const int found_mip = view_mip;
            const int found_slice = view_slice;
            view_mip = -1;
            view_slice = -1;

            // gow3 4 Nov 2026: a copy, not a reference into slot_images: ResolveOverlap can insert
            // an image (ExpandImage, ResolveDepthOverlap), which moves every image when the slot
            // vector grows, and the reference would then read freed memory.
            const ImageInfo merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
            if (keep_view && found_id && image_id == found_id && view_mip < 0 &&
                view_slice < 0 && (found_mip > 0 || found_slice > 0)) {
                view_mip = found_mip;
                view_slice = found_slice;
                if (MipTraceEnabled()) {
                    TraceMip("mip kept over a chance overlap, in", info,
                             slot_images[image_id].info, view_mip, view_slice);
                }
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
        // gow3 24 Oct 2026: the new image made below has no mip or slice of the one dropped here.
        if (!image_id) {
            view_mip = -1;
            view_slice = -1;
        }
    }
    // Create and register a new image
    if (!image_id) {
        auto new_info = info;
        if (desc.type == BindingType::DepthTarget) {
            PadDepthLayers(new_info, info);
        }
        image_id = CreateImageWithReclaim(new_info);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // gow3 diagnostics: images the game reads from the last decoded video frame (wrong-format
    // reuse of an older image there shows as a garbled movie).
    if (const u64 lo = runtime_video_frame_lo, hi = runtime_video_frame_hi;
        lo && info.guest_address < hi && info.guest_address + info.guest_size > lo) {
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 24) {
            const auto& got = image.info;
            std::printf("Video frame image: asked %#llx size %llu %ux%u fmt %s tile %u pitch %u; "
                        "got %#llx size %llu %ux%u fmt %s tile %u pitch %u%s\n",
                        (unsigned long long)info.guest_address, (unsigned long long)info.guest_size,
                        info.size.width, info.size.height, vk::to_string(info.pixel_format).c_str(),
                        u32(info.tile_mode), info.pitch, (unsigned long long)got.guest_address,
                        (unsigned long long)got.guest_size, got.size.width, got.size.height,
                        vk::to_string(got.pixel_format).c_str(), u32(got.tile_mode), got.pitch,
                        view_mip > 0 || view_slice > 0 ? " (view)" : "");
            std::fflush(stdout);
        }
    }

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    cached = FindImageCacheEntry{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .generation = registry_generation.load(std::memory_order_relaxed),
        .image_id = image_id,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    ImageIds image_ids;
    // Matches only images starting at `address`, so scanning only the first page is sufficient
    // (shadPS4 v0.20 optimization: avoids walking thousands of pages for large buffers).
    ForEachImageInRegion(address, 1, [&](ImageId image_id, Image& image) {
        if (image.info.guest_address != address) {
            return;
        }
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        } else {
            QueueTinyReadback(image_id, image);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (desc.type == BindingType::Storage) {
        PublishAliasWrite(image_id);
    }
    if (memo && !Gow3Toggle::Disabled(Gow3Toggle::TextureViewMemo)) {
        if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id) {
            return slot_image_views[memo->view_id];
        }
        ImageView& view = image.FindView(desc.view_info);
        const auto& ids = image.backing->image_view_ids;
        const u32 last = image.backing->last_view;
        memo->image_id = image_id;
        memo->backing = image.backing;
        memo->view_id = last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last]
                                                                                    : ids.back();
        return view;
    }
    return image.FindView(desc.view_info);
}

// Adapted from shadps4-emu/shadPS4 PR #5801 (Marcello Barnaba): keep a metadata clear when
// another image takes over the same surface, and only remove a surface owned by the freed image.
void TextureCache::RegisterMeta(VAddr address, MetaDataInfo info) {
    std::unique_lock lock{metas_mutex};
    auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        surface_metas.emplace(address, info);
        return;
    }

    auto& registered = it.value();
    if (registered.type != info.type) {
        registered = info;
        return;
    }

    // A clear seen before another image took the surface still applies to the shared HTILE.
    if (registered.owner_uid != info.owner_uid) {
        registered.owner_uid = info.owner_uid;
        registered.clear_mask |= info.clear_mask;
    }
    registered.owner_id = info.owner_id;
    registered.num_samples = info.num_samples;
}

bool TextureCache::UnregisterMeta(VAddr address, u64 owner_uid) {
    std::unique_lock lock{metas_mutex};
    auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        return false;
    }
    if (it.value().owner_uid != owner_uid) {
        return false;
    }
    surface_metas.erase(it);
    return true;
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    } else {
        QueueTinyReadback(image_id, image);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);
    PublishAliasWrite(image_id);

    // Register meta data for this color buffer
    const VAddr cmask_addr = desc.info.meta_info.cmask_addr;
    if (image.info.meta_info.cmask_addr != cmask_addr) {
        UnregisterMeta(image.info.meta_info.cmask_addr, image.image_uid);
        image.info.meta_info.cmask_addr = cmask_addr;
    }
    if (cmask_addr) {
        RegisterMeta(cmask_addr, MetaDataInfo{.type = MetaType::CMask,
                                              .owner_id = image_id,
                                              .owner_uid = image.image_uid,
                                              .num_samples = image.info.num_samples});
    }

    const VAddr fmask_addr = desc.info.meta_info.fmask_addr;
    if (image.info.meta_info.fmask_addr != fmask_addr) {
        UnregisterMeta(image.info.meta_info.fmask_addr, image.image_uid);
        image.info.meta_info.fmask_addr = fmask_addr;
    }
    if (fmask_addr) {
        RegisterMeta(fmask_addr, MetaDataInfo{.type = MetaType::FMask,
                                              .owner_id = image_id,
                                              .owner_uid = image.image_uid,
                                              .num_samples = image.info.num_samples});
    }

    return image.FindView(desc.view_info, false);
}

// gow3 2 Nov 2026 (GitHub #161, Uncharted 1 water without reflections). Uncharted 1 renders its
// water reflection (pass of ~630 draws into a 1280x720 RGBA16F target at 1280x720 with a D32S8
// depth buffer) into a depth buffer whose memory a compute shader uses as an RGBA8 image earlier
// in the frame (cs 99086cd4 / 302d11fa). It clears that depth buffer through its HTILE only (a
// fill shader, cs e8746089, on the HTILE right before the pass). Here the compute image took the
// memory first, which freed the depth image and with it its HTILE registration, so the fill was
// not seen as a clear; the depth image made again from the compute image's bytes was not cleared
// (ResolveDepthOverlap), the reflection's depth test failed on that garbage and the reflection
// stayed ~98% black: flat dark water. GOW3_HTILE_KEEP_CLEARS=1 (tools/probe_uncharted.py, all
// three games) remembers the HTILE addresses of freed depth images; a fill there counts as a
// clear for the depth image that comes back with that HTILE.
bool TextureCache::KeepHtileClears() {
    static const bool enabled = [] {
        const char* value = std::getenv("GOW3_HTILE_KEEP_CLEARS");
        return value && value[0] == '1';
    }();
    return enabled;
}

bool TextureCache::ClearRetiredMeta(VAddr address) {
    if (retired_htiles.empty()) {
        return false;
    }
    const auto it = retired_htiles.find(address);
    if (it == retired_htiles.end()) {
        return false;
    }
    it.value().cleared = true;
    return true;
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    const VAddr htile_addr = desc.info.meta_info.htile_addr;
    if (image.info.meta_info.htile_addr != htile_addr) {
        UnregisterMeta(image.info.meta_info.htile_addr, image.image_uid);
        image.info.meta_info.htile_addr = htile_addr;
    }
    if (htile_addr) {
        s32 clear_mask = image.info.meta_info.htile_clear_mask;
        // gow3 2 Nov 2026 (GOW3_HTILE_KEEP_CLEARS): the game cleared this HTILE (a shader fill)
        // while the depth image was gone; the depth image made again (through an overlap with the
        // image that took its memory, which does not clear it) starts cleared, as on the PS4.
        if (!retired_htiles.empty()) {
            const auto it = retired_htiles.find(htile_addr);
            if (it != retired_htiles.end()) {
                const bool apply = it->second.cleared &&
                                   it->second.depth_address == image.info.guest_address &&
                                   !IsMeta(htile_addr);
                retired_htiles.erase(it);
                if (apply) {
                    clear_mask = -1;
                    static std::atomic<int> lines{0};
                    if (lines.fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::printf("GPU: HTILE clear kept for depth %s %ux%u at %#llx (HTILE %#llx; "
                                    "the depth image was freed when its memory was reused; "
                                    "GOW3_HTILE_KEEP_CLEARS)\n",
                                    vk::to_string(image.info.pixel_format).c_str(),
                                    image.info.size.width, image.info.size.height,
                                    (unsigned long long)image.info.guest_address,
                                    (unsigned long long)htile_addr);
                        std::fflush(stdout);
                    }
                }
            }
        }
        RegisterMeta(htile_addr, MetaDataInfo{.type = MetaType::HTile,
                                               .owner_id = image_id,
                                               .owner_uid = image.image_uid,
                                               .num_samples = image.info.num_samples,
                                               .clear_mask = clear_mask});
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        // Only an 8-bit image (or the format-less placeholder created below) stands for the
        // stencil plane. Games reuse memory: a color texture that later starts at this address
        // must not be redirected to the depth-stencil image (Uncharted: an RGBA8 960x540
        // texture sampled as the D32S8 buffer read past its memory, GPU page fault).
        const ImageId depth_id = image_id;
        ImageId stencil_id{};
        ForEachImageInRegion(desc.info.stencil_addr, desc.info.stencil_size,
                             [&](ImageId candidate_id, Image& candidate) {
                                 if (candidate_id != depth_id &&
                                     candidate.info.guest_address == desc.info.stencil_addr &&
                                     IsStencilProxyCandidate(candidate)) {
                                     stencil_id = candidate_id;
                                 }
                             });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = CreateImageWithReclaim(info, depth_id);
            RegisterImage(stencil_id);
        }
        // gow3 18 Oct 2026: the insert above moves every image when the slot vector grows
        // (Reserve), so `image` may point into freed memory: fetched again (the user's U2 crash
        // after 38 minutes, a read of image_uid here).
        Image& depth_image = slot_images[image_id];
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, depth_image.image_uid);
        return depth_image.FindView(desc.view_info, false);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    ResolveReadbacks(image.info.guest_address, image.info.guest_size, true,
                     ReadbackSource::ImageRefresh);
    Gow3Stats::Timer timer{Gow3Stats::t_refresh};

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // spartanport: compare the whole small image, matching its pre-write reference.
        const auto hash = MaybeDirtyHash(image);
        // spartanport: unchanged guest bytes cannot rule out pending GPU buffer writes.
        if (hash && image.hash == *hash && False(image.flags & ImageFlagBits::GpuDirty)) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash.value_or(0);
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);

    Gow3Stats::image_upload_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    boost::container::small_vector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];

        // spartanport: record a reference on uploads that may later hold GPU-written texels.
        // Hash only fully mapped mips, matching the sparse upload's treatment of missing pages.
        // A GPU-dirty upload comes from the buffer and its guest pages may be read-protected
        // (MaybeDirtyHash): drop the reference instead of reading them.
        const u8* mip_addr = std::bit_cast<const u8*>(image.info.guest_address) + mip_offset;
        if (is_gpu_dirty) {
            image.mip_hashes[m] = 0;
        }
        const bool track =
            !is_gpu_dirty &&
            (is_gpu_modified || mip_size <= 64_KB || image.usage.storage ||
             image.usage.render_target || image.usage.depth_target) &&
            Core::Memory::Instance()->ClampRangeSize(VAddr(mip_addr), mip_size) == mip_size;
        if (track) {
            const u64 mip_hash = XXH3_64bits(mip_addr, mip_size);
            if (is_gpu_modified && image.mip_hashes[m] == mip_hash) {
                continue;
            }
            image.mip_hashes[m] = mip_hash;
        }

        const u32 extent_width = mip_pitch ? std::min(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    // gow3: keyboard, mouse and controller button prompts (gow3_prompts.cpp): the games' button
    // icon atlas and button pictures upload redrawn (linear texels) while their icons show.
    const bool bc1 = image.info.pixel_format == vk::Format::eBc1RgbaUnormBlock ||
                     image.info.pixel_format == vk::Format::eBc1RgbaSrgbBlock;
    const u32 w = image.info.size.width, h = image.info.size.height;
    if (num_layers == 1 && !is_gpu_modified &&
        ((w == 512 && h == 512 && image.info.num_bits == 32 && num_mips == 1) ||
         (bc1 && w >= 64 && w <= 512 && h >= 64 && h <= 512))) {
        if (const auto texels = Gow3Prompts::Replacement(
                image.info.guest_address, image.info.guest_size, image.info.mips_layout[0].size, w, h,
                num_mips, bc1, static_cast<u32>(image.info.tile_mode));
            texels && texels->mips.size() >= num_mips) {
            const auto staging =
                runtime.GetStagingPool().Request(texels->data.size(), MemoryType::HostUncached, 16);
            std::memcpy(staging.mapped, texels->data.data(), texels->data.size());
            staging.Flush();
            for (auto& copy : image_copies) {
                const auto& mip = texels->mips[copy.imageSubresource.mipLevel];
                copy.bufferOffset = staging.offset + mip.offset;
                copy.bufferRowLength = mip.row;
                copy.bufferImageHeight = mip.height;
            }
            runtime.UploadImage(&image, staging.buffer, image_copies);
            return;
        }
    }

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias) {
    // Compare and plain uses of one S# need separate samplers; so do extra LOD biases.
    const u64 hash = HashCombine(
        HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                    u64(std::bit_cast<u32>(extra_lod_bias))),
        u64(is_depth ? sampler_compare_override.load(std::memory_order_relaxed) : 0));

    std::scoped_lock lock{samplers_mutex};
    const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                        is_depth, extra_lod_bias);
    if (new_sampler) {
        samplers.at(hash).lru_id = sampler_lru_cache.Insert(hash, gc_tick);
    } else {
        sampler_lru_cache.Touch(it->second.lru_id, gc_tick);
    }

    return it->second.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    Gow3Stats::images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    ++registry_generation;
    u64 image_bytes = image.AllocatedBytes();
    if (image_bytes == 0) {
        image_bytes = Common::AlignUp(image.info.guest_size, 1024);
    }
    total_used_memory += image_bytes;
    cache_used_memory += image_bytes;
    Gow3Stats::image_bytes += image_bytes;
    ++Gow3Stats::images_live;
    image.lru_id = lru_cache.Insert(image_id, gc_tick);
    image.lru_touched_tick = gc_tick;

    AliasState* state{};
    u32 aliases{};
    bool inserted{};
    ForEachAlias(image, [&](ImageId candidate_id, Image& candidate) {
        if (!state) {
            auto result = alias_states.try_emplace(image.info.guest_address);
            state = std::addressof(result.first.value());
            inserted = result.second;
        }
        ++aliases;
        candidate.flags |= ImageFlagBits::Aliased;
        if (!IsLiveImage(state->backing, state->backing_uid) ||
            slot_images[state->backing].alias_generation < candidate.alias_generation) {
            state->backing = candidate_id, state->backing_uid = candidate.image_uid;
        }
    });
    if (state) {
        image.flags |= ImageFlagBits::Aliased;
        state->members = inserted ? aliases + 1 : state->members + 1;
    }

    ForEachPage(image.info.guest_address, image.info.guest_size,
                [this, image_id](u64 page) { page_table[page].push_back(image_id); });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    ++registry_generation;
    lru_cache.Free(image.lru_id);
    u64 image_bytes = image.AllocatedBytes();
    if (image_bytes == 0) {
        image_bytes = Common::AlignUp(image.info.guest_size, 1024);
    }
    total_used_memory = total_used_memory >= image_bytes ? total_used_memory - image_bytes : 0;
    cache_used_memory = cache_used_memory >= image_bytes ? cache_used_memory - image_bytes : 0;
    Gow3Stats::image_bytes = Gow3Stats::image_bytes >= image_bytes
                                 ? Gow3Stats::image_bytes - image_bytes
                                 : 0;
    --Gow3Stats::images_live;
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        if (page_it == nullptr) {
            UNREACHABLE_MSG("Unregistering unregistered page=0x{:x}", page << PageShift);
            return;
        }
        auto& image_ids = *page_it;
        const auto vector_it = std::ranges::find(image_ids, image_id);
        if (vector_it == image_ids.end()) {
            ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}", page << PageShift);
            return;
        }
        image_ids.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    if (!image.IsTracked()) {
        // Re-track the whole image
        image.track_addr = image_begin;
        image.track_addr_end = image_end;
        tracker.UpdatePageWatchers<1>(image_begin, image.info.guest_size);
    } else {
        if (image_begin < image.track_addr) {
            TrackImageHead(image_id);
        }
        if (image.track_addr_end < image_end) {
            TrackImageTail(image_id);
        }
    }
}

void TextureCache::TrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    if (image_begin == image.track_addr) {
        return;
    }
    ASSERT(image.track_addr != 0 && image_begin < image.track_addr);
    const auto size = image.track_addr - image_begin;
    image.track_addr = image_begin;
    tracker.UpdatePageWatchers<1>(image_begin, size);
}

void TextureCache::TrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_end == image.track_addr_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0 && image.track_addr_end < image_end);
    const auto addr = image.track_addr_end;
    const auto size = image_end - image.track_addr_end;
    image.track_addr_end = image_end;
    tracker.UpdatePageWatchers<1>(addr, size);
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!image.IsTracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    image.track_addr = 0;
    image.track_addr_end = 0;
    if (size != 0) {
        tracker.UpdatePageWatchers<false>(addr, size);
    }
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (!image.IsTracked() || image_begin < image.track_addr) {
        return;
    }
    // spartanport: on a two-page image, unprotecting the first boundary page lets later CPU
    // writes there in without a fault, and untracking the other page marks it maybe-dirty;
    // record the reference while every byte of the clean image is watched.
    if (FullyTracked(image) && False(image.flags & ImageFlagBits::Dirty) &&
        tracker.GetNextPageAddr(image.info.guest_address) ==
            tracker.GetPageAddr(image.info.guest_address + image.info.guest_size)) {
        image.hash = MaybeDirtyHash(image).value_or(0);
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(image_begin, size);
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (!image.IsTracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    // spartanport: on a two-page image, unprotecting the first boundary page lets later CPU
    // writes there in without a fault, and untracking the other page marks it maybe-dirty;
    // record the reference while every byte of the clean image is watched.
    if (FullyTracked(image) && False(image.flags & ImageFlagBits::Dirty) &&
        tracker.GetNextPageAddr(image.info.guest_address) ==
            tracker.GetPageAddr(image.info.guest_address + image.info.guest_size)) {
        image.hash = MaybeDirtyHash(image).value_or(0);
    }
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(addr, size);
}

void TextureCache::GarbageCollectImages() {
    Gow3Stats::Timer gc_timer{Gow3Stats::t_gc};
    // gow3 20 Oct 2026 (idle CPU): the usage and the budget below were read from the driver
    // (two vkGetPhysicalDeviceMemoryProperties2 calls, each a kernel query) on every submission.
    // While the last reading was below the trigger level they are now read at most every 100 ms;
    // in between the usage is that reading plus the images allocated and freed since (as
    // total_used_memory counts them). Once that estimate reaches the trigger level, or while the
    // last reading was at or above it, they are read on every call as before: the collector
    // only ever runs on a fresh reading and decides the same evictions.
    // GOW3_GC_BUDGET_CACHE=0: read on every call.
    static const bool cache_readings = [] {
        const char* env = std::getenv("GOW3_GC_BUDGET_CACHE");
        const bool on = !(env && env[0] == '0');
        std::printf("Texture cache: memory budget read %s\n",
                    on ? "every 100 ms below the collection level "
                         "(GOW3_GC_BUDGET_CACHE=0: every submission)"
                       : "every submission (GOW3_GC_BUDGET_CACHE=0)");
        return on;
    }();
    static auto next_reading = std::chrono::steady_clock::time_point{};
    static auto next_staging_trim = std::chrono::steady_clock::time_point{};
    static bool reading_above_trigger = true;
    bool read_usage = instance.CanReportMemoryUsage();
    if (read_usage && cache_readings && !reading_above_trigger &&
        cache_used_memory < trigger_gc_memory &&
        std::chrono::steady_clock::now() < next_reading) {
        read_usage = false;
    }
    if (read_usage) {
        const auto now = std::chrono::steady_clock::now();
        u64 current_budget = 0;
        instance.GetDeviceMemoryUsageAndBudget(total_used_memory, current_budget);
        // gow3: on integrated GPUs (Steam Deck) the usage covers system-memory heaps holding
        // much more than images (buffers backing guest memory), and the startup budget left
        // ~1 GB after its 8 GB system reserve: usage stayed above the critical mark, so the
        // collector evicted images used two or three frames ago on every submission and wrote
        // GPU-written ones back. Compare with the driver's current budget instead.
        // GOW3_GC_BUDGET_MB=N: this rule with a fixed budget on any GPU (tests on a desktop).
        // gow3: discrete GPUs use it too (18 Oct, RTX 5060 Laptop, 8 GB): the startup rule put
        // the pressure mark at 40% of an 8 GB budget (2495 of ~6240 MiB) and the usage counts
        // the buffer arenas in device-local memory, so U2 at ~3 GB evicted up to 500 images per
        // 5 s and re-registered ~200 of them (~225 MB of uploads) in one frame every ~15 s
        // (75-80 ms frames). GOW3_GC_STARTUP_RULE=1: the startup rule on discrete GPUs again.
        static const u64 forced_budget = [] {
            const char* env = std::getenv("GOW3_GC_BUDGET_MB");
            return env ? std::strtoull(env, nullptr, 10) << 20 : 0;
        }();
        static const bool startup_rule = [] {
            const char* env = std::getenv("GOW3_GC_STARTUP_RULE");
            return env && env[0] == '1';
        }();
        if (instance.IsIntegrated() || forced_budget || !startup_rule) {
            const u64 budget = forced_budget ? forced_budget : current_budget;
            if (budget != 0) {
                gc_budget = budget;
                global_trigger_gc_memory = budget / 10 * 7;
                global_pressure_gc_memory = budget / 100 * 85;
                global_critical_gc_memory = budget / 100 * 95;
            }
        }
        // gow3: the thresholds above are device-wide, but eviction can only free texture-cache
        // images. Buffers, arenas and staging hold a fixed few GiB on an 8 GB card; comparing
        // the whole device usage against the cache thresholds kept the usage permanently above
        // the critical mark (e.g. 6834 of 6760 MiB) and evicted every image older than the LRU
        // age on every submission. Derive thresholds for the cache's own usage by leaving the
        // non-image part out, with a floor that keeps a working set.
        const u64 budget = gc_budget ? gc_budget : global_critical_gc_memory;
        const u64 min_cache = std::clamp<u64>(budget / 16, 64_MB, 512_MB);
        const u64 non_image =
            total_used_memory > cache_used_memory ? total_used_memory - cache_used_memory : 0;
        const auto available_level = [&](u64 global_level) {
            return global_level > non_image ? global_level - non_image : 0;
        };
        critical_gc_memory = std::max(available_level(global_critical_gc_memory), min_cache);
        // Never collapse trigger/pressure/critical to the same floor: only critical has the
        // floor, pressure/trigger stay distinct fractions of it.
        pressure_gc_memory =
            std::min(critical_gc_memory,
                     std::max(available_level(global_pressure_gc_memory),
                              critical_gc_memory * 85 / 95));
        trigger_gc_memory =
            std::min(pressure_gc_memory,
                     std::max(available_level(global_trigger_gc_memory),
                              critical_gc_memory * 70 / 95));
        reading_above_trigger = cache_used_memory >= trigger_gc_memory;
        if (cache_readings) {
            next_reading = now + std::chrono::milliseconds(100);
        }
        // Under sustained device-wide pressure release idle staging too, so evicting cached
        // images is not the only memory valve on 8 GB and integrated GPUs. Rate-limited so a
        // cold staging buffer is not torn down and re-created on every collection pass.
        if (total_used_memory >= global_pressure_gc_memory && now >= next_staging_trim) {
            next_staging_trim = now + std::chrono::seconds(2);
            const u64 staging_freed = runtime.TrimIdleStagingForPressure();
            if (staging_freed) {
                std::printf("Staging: released %llu MiB idle buffers under memory pressure\n",
                            static_cast<unsigned long long>(staging_freed >> 20));
                std::fflush(stdout);
            }
        }
    }
    if (cache_used_memory < trigger_gc_memory) {
        return;
    }
    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;
    // gow3: bound work even when most old images cannot be evicted.
    u32 visited = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = cache_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && cache_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
        // gow3: each pass has its own visit limit and kept-image report.
        visited = 0;
        gc_kept = gc_kept_bytes = 0;
    };
    const auto clean_up = [&](ImageId image_id) {
        // gow3: stop at the deletion budget or the visit limit.
        if (num_deletions == 0 || ++visited > 256) {
            return true;
        }
        auto& image = slot_images[image_id];
        // Never evict an image referenced by the draw/dispatch being recorded, or used in this
        // GC period: its descriptors/layout state may still be needed by pending GPU work.
        if (image.binding.is_bound || image.binding.is_target || image.binding.needs_rebind ||
            image.lru_touched_tick == gc_tick) {
            return false;
        }
        ResolveReadbacks(image.info.guest_address, image.info.guest_size, true,
                         ReadbackSource::CacheCleanup);
        const bool download = image.SafeToDownload();
        // gow3: a neighboring CPU write can leave the only valid contents on the GPU.
        // GPU-dirty images are not kept; their data is in the buffer cache.
        // Keep unresolved images below critical; test usage so the first pass can free them too.
        const bool gpu_contents_unresolved =
            True(image.flags & ImageFlagBits::GpuModified) && !download &&
            False(image.flags & ImageFlagBits::GpuDirty) &&
            False(image.flags & ImageFlagBits::CpuDirty) && cache_used_memory < critical_gc_memory;
        if (download || gpu_contents_unresolved) {
            // gow3: GPU-written images stay, reported and moved behind evictable entries.
            // Writing a linear one back before evicting it corrupted textures across the game
            // under memory pressure (#1059: reproduced with a 1500 MiB budget, gone when kept).
            ++gc_kept;
            gc_kept_bytes += image.info.guest_size;
            lru_cache.Touch(image.lru_id, gc_tick);
            return false;
        }
        // gow3: only actual evictions spend the deletion budget.
        --num_deletions;
        ++gc_evictions;
        FreeImage(image_id);
        if (cache_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && cache_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (cache_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
    // gow3: evictions under memory pressure, at most every 5 s (GOW3_FRAME_STATS or not).
    if (pressured) {
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            // gow3: show both the device-wide usage and the cache's own part/limits.
            std::printf("Texture cache: memory pressure, cache %llu of %llu MiB (critical %llu), "
                        "device %llu MiB (pressure mark %llu MiB): "
                        "%llu images evicted since the last report; "
                        "%llu old GPU-written images kept (%llu MiB)\n",
                        (unsigned long long)(cache_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20),
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(global_pressure_gc_memory >> 20),
                        (unsigned long long)gc_evictions,
                        (unsigned long long)gc_kept, (unsigned long long)(gc_kept_bytes >> 20));
            gc_report_time = now;
            gc_evictions = 0;
        }
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](u64 hash) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        auto& sampler = samplers.at(hash);
        const size_t lru_id = sampler.lru_id;
        // Submitted commands may still use the sampler: destroy it once the GPU passed them.
        auto doomed = std::make_shared<Sampler>(std::move(sampler));
        scheduler.DeferOperation([doomed] {});
        samplers.erase(hash);
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::printf("GPU: sampler cache full (%zu samplers), evicting old samplers\n",
                        size_t(total_used_samplers));
        }
        sampler_lru_cache.Free(lru_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::RunGarbageCollector() {
    command_thread = std::this_thread::get_id();
    SCOPE_EXIT {
        ++gc_tick;
    };

    GarbageCollectImages();
    GarbageCollectSamplers();
}

void TextureCache::TouchImage(const Image& image) {
    image.last_used_tick = scheduler.CurrentTick();
    if (image.lru_touched_tick == gc_tick) {
        return;
    }
    image.lru_touched_tick = gc_tick;
    lru_cache.Touch(image.lru_id, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id, bool immediate) {
    Image& image = slot_images[image_id];
    CancelReadbacks(image.info.guest_address, image.info.guest_size);
    CancelTinyReadbacks(image.info.guest_address, image.info.guest_size);
    if (tiny_readbacks) {
        std::unique_lock lk{download_images_mutex};
        tiny_downloads.erase(image_id);
    }
    ASSERT_MSG(!image.IsTracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    const auto alias_it = True(image.flags & ImageFlagBits::Aliased)
                              ? alias_states.find(image.info.guest_address)
                              : alias_states.end();
    if (alias_it != alias_states.end()) {
        AliasState& state = alias_it.value();
        // ponytail: no copy here (DeleteImage also runs on guest threads through UnmapMemory,
        // which must not record commands); the aliases then re-read guest memory.
        if ((state.writer == image_id && state.writer_uid == image.image_uid) ||
            (state.backing == image_id && state.backing_uid == image.image_uid)) {
            state.ResetAuthority();
        }
        if (state.members <= 2) {
            ForEachAlias(image, [](ImageId, Image& candidate) {
                candidate.flags &= ~ImageFlagBits::Aliased;
            });
            alias_states.erase(alias_it);
        } else {
            --state.members;
        }
    }

    // Remove any registered meta areas owned by this image. Another live image may still own
    // the same surface after a same-address resize; leave its registration and clear state alone.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        UnregisterMeta(meta_info.cmask_addr, image.image_uid);
    }
    if (meta_info.fmask_addr) {
        UnregisterMeta(meta_info.fmask_addr, image.image_uid);
    }
    if (meta_info.htile_addr) {
        const bool was_owner = UnregisterMeta(meta_info.htile_addr, image.image_uid);
        // gow3 2 Nov 2026 (GOW3_HTILE_KEEP_CLEARS): the HTILE address of a freed depth image is
        // kept (see ClearRetiredMeta). Bounded: games free a few depth images per frame at most.
        if (KeepHtileClears() && image.info.props.is_depth && !unmapping_images &&
            (was_owner || !IsMeta(meta_info.htile_addr))) {
            if (retired_htiles.size() >= 256) {
                retired_htiles.clear();
            }
            retired_htiles[meta_info.htile_addr] = {image.info.guest_address, false};
        }
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    // Diagnostics: GOW3_KEEP_FREED_IMAGES=1 never destroys them (use-after-free checks).
    static const bool keep_freed = [] {
        const char* value = std::getenv("GOW3_KEEP_FREED_IMAGES");
        return value && value[0] == '1';
    }();
    if (keep_freed) {
        return;
    }
    const u64 image_uid = image.image_uid;
    auto erase_slot = [this, image_id, image_uid] {
        if (!slot_images.is_allocated(image_id)) {
            return;
        }
        Image& image = slot_images[image_id];
        if (image.image_uid != image_uid) {
            return;
        }
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                if (slot_image_views.is_allocated(image_view_id)) {
                    slot_image_views.erase(image_view_id);
                }
            }
        }
        slot_images.erase(image_id);
    };
    if (immediate) {
        erase_slot();
    } else {
        // UniqueFunction deduces Functor& for an lvalue and would store a dangling reference
        // to this local lambda; move it so the closure captures live inside the callback.
        scheduler.DeferOperation(std::move(erase_slot));
    }
}

} // namespace VideoCore
