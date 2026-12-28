// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string_view>

#include "common/alignment.h"
#include "common/assert.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"

#include <vk_mem_alloc.h>

namespace VideoCore {
void RecordGpuAllocation(u64 handle, const VmaAllocationInfo& info, const char* what);
void RecordGpuFree(u64 handle);

[[noreturn]] void GpuBufferAllocationStop(const char* what) {
    std::fprintf(stderr, "STOP: Vulkan out of memory: %s\n", what);
    std::fflush(stdout);
    std::fflush(stderr);
    Vulkan::ReportGraphicsFailure(what);
    std::fflush(nullptr);
    std::_Exit(23);
}

std::string_view BufferTypeName(MemoryType type) {
    switch (type) {
    case MemoryType::HostUncached:
        return "HostUncached";
    case MemoryType::HostCached:
        return "HostCached";
    case MemoryType::Stream:
        return "Stream";
    case MemoryType::DeviceLocal:
        return "DeviceLocal";
    case MemoryType::Sparse:
        return "Sparse";
    default:
        return "Invalid";
    }
}

/// gow3: where the stream buffer lives (GOW3_STREAM_MEMORY). Every draw copies its small
/// read-only buffers from guest memory into it on the Vulkan recording thread. "device"
/// (shadPS4's choice) is VRAM written through the PCIe BAR: cheap with AMD Smart Access Memory
/// on a desktop, but on a laptop NVIDIA GPU these writes took half of that thread's time and
/// it limited the frame rate. "cached" (default) is cached system memory the GPU reads over
/// PCIe instead; "host" is uncached system memory.
enum class StreamPlacement { Device, Host, Cached };
static StreamPlacement StreamMemory() {
    static const StreamPlacement placement = [] {
        const char* env = std::getenv("GOW3_STREAM_MEMORY");
        const std::string_view value = env ? env : "cached";
        if (value == "device") {
            return StreamPlacement::Device;
        }
        return value == "host" ? StreamPlacement::Host : StreamPlacement::Cached;
    }();
    return placement;
}

[[nodiscard]] VkMemoryPropertyFlags MemoryUsagePreferredVmaFlags(MemoryType type) {
    if (type == MemoryType::Stream && StreamMemory() == StreamPlacement::Cached) {
        return VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    }
    return type != MemoryType::DeviceLocal ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                           : VkMemoryPropertyFlagBits{};
}

[[nodiscard]] VmaAllocationCreateFlags MemoryUsageVmaFlags(MemoryType type) {
    if (type == MemoryType::Stream && StreamMemory() == StreamPlacement::Cached) {
        return VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    }
    switch (type) {
    case MemoryType::HostUncached:
    case MemoryType::Stream:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT |
               VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    case MemoryType::HostCached:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    case MemoryType::DeviceLocal:
    default:
        return {};
    }
}

[[nodiscard]] VmaMemoryUsage MemoryUsageVma(MemoryType type) {
    if (type == MemoryType::Stream && StreamMemory() != StreamPlacement::Device) {
        return VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    }
    switch (type) {
    case MemoryType::DeviceLocal:
    case MemoryType::Stream:
        return VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    case MemoryType::HostUncached:
    case MemoryType::HostCached:
        return VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    default:
        return VMA_MEMORY_USAGE_UNKNOWN;
    }
}

UniqueBuffer::UniqueBuffer(vk::Device device_, VmaAllocator allocator_)
    : device{device_}, allocator{allocator_} {}

UniqueBuffer::~UniqueBuffer() {
    Destroy();
}

void UniqueBuffer::Destroy() {
    if (allocation) {
        RecordGpuFree(u64(VkBuffer(buffer)));
        vmaDestroyBuffer(allocator, buffer, allocation);
    } else if (buffer) {
        device.destroyBuffer(buffer);
    }
    buffer = VK_NULL_HANDLE;
    allocation = VK_NULL_HANDLE;
    bda_addr = 0;
}

bool UniqueBuffer::Create(vk::BufferCreateInfo& buffer_ci, MemoryType mem_type,
                          VmaAllocationInfo* out_alloc_info) {
    if (buffer) {
        Destroy();
    }
    const bool with_bda = bool(buffer_ci.usage & vk::BufferUsageFlagBits::eShaderDeviceAddress);
    if (mem_type != MemoryType::Sparse) {
        const VmaAllocationCreateFlags bda_flag =
            with_bda ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
        const VmaAllocationCreateInfo alloc_ci = {
            .flags =
                VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | bda_flag | MemoryUsageVmaFlags(mem_type),
            .usage = MemoryUsageVma(mem_type),
            .requiredFlags = 0,
            .preferredFlags = MemoryUsagePreferredVmaFlags(mem_type),
            .pool = VK_NULL_HANDLE,
            .pUserData = nullptr,
        };

        const VkBufferCreateInfo buffer_ci_unsafe = static_cast<VkBufferCreateInfo>(buffer_ci);
        VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        for (int attempt = 0; attempt < 4; ++attempt) {
            VkBuffer unsafe_buffer{};
            VmaAllocation local_allocation{};
            VmaAllocationInfo local_info{};
            result = vmaCreateBuffer(allocator, &buffer_ci_unsafe, &alloc_ci, &unsafe_buffer,
                                     &local_allocation, out_alloc_info ? out_alloc_info : &local_info);
            if (result == VK_SUCCESS) {
                buffer = vk::Buffer{unsafe_buffer};
                allocation = local_allocation;
                break;
            }
            allocation = {};
            buffer = VK_NULL_HANDLE;
            const bool out_of_memory = result == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
                                       result == VK_ERROR_OUT_OF_HOST_MEMORY;
            if (!out_of_memory) {
                break;
            }
            if (GpuMemoryReclaimInProgress()) {
                break;
            }
            std::printf("GPU: buffer allocation failed (%s), reclaiming memory (attempt %d)\n",
                        vk::to_string(vk::Result{result}).c_str(), attempt + 1);
            std::fflush(stdout);
            if (!ReclaimGpuMemoryForAllocation()) {
                break;
            }
        }
        if (!buffer) {
            std::printf("GPU: failed allocating buffer %llu bytes (%s): %s\n",
                        (unsigned long long)buffer_ci.size, BufferTypeName(mem_type).data(),
                        vk::to_string(vk::Result{result}).c_str());
            std::fflush(stdout);
            return false;
        }
        VmaAllocationInfo placed{};
        vmaGetAllocationInfo(allocator, allocation, &placed);
        if (out_alloc_info) {
            *out_alloc_info = placed;
        }
        char what[96];
        std::snprintf(what, sizeof(what), "buffer size %#llx usage %#x",
                      (unsigned long long)buffer_ci.size, u32(buffer_ci.usage));
        RecordGpuAllocation(u64(VkBuffer(buffer)), placed, what);
    } else {
        buffer_ci.flags |=
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency;
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto [result, created] = device.createBuffer(buffer_ci);
            if (result == vk::Result::eSuccess) {
                buffer = created;
                allocation = {};
                break;
            }
            if (result != vk::Result::eErrorOutOfDeviceMemory &&
                result != vk::Result::eErrorOutOfHostMemory) {
                std::printf("GPU: failed creating sparse buffer %llu bytes: %s\n",
                            (unsigned long long)buffer_ci.size,
                            vk::to_string(result).c_str());
                return false;
            }
            if (GpuMemoryReclaimInProgress()) {
                break;
            }
            std::printf("GPU: sparse buffer allocation failed (%s), reclaiming memory "
                        "(attempt %d)\n",
                        vk::to_string(result).c_str(), attempt + 1);
            std::fflush(stdout);
            if (!ReclaimGpuMemoryForAllocation()) {
                break;
            }
        }
        if (!buffer) {
            std::printf("GPU: failed allocating sparse buffer %llu bytes\n",
                        (unsigned long long)buffer_ci.size);
            return false;
        }
    }

    if (with_bda) {
        const vk::BufferDeviceAddressInfo bda_info = {
            .buffer = buffer,
        };
        auto bda_result = device.getBufferAddress(bda_info);
        if (bda_result == 0) {
            std::printf("GPU: failed to get buffer device address\n");
            Destroy();
            return false;
        }
        bda_addr = bda_result;
    }
    return true;
}

Buffer::Buffer(const Vulkan::Instance& instance, VAddr cpu_addr_, u64 size_bytes_,
               MemoryType mem_type_, std::string_view debug_name)
    : cpu_addr{cpu_addr_}, size_bytes{size_bytes_}, mem_type{mem_type_},
      buffer{instance.GetDevice(), instance.GetAllocator()} {

    // gow3 (TLOU port 4c7bfc9e): concurrent when the copy queue is of another family.
    const auto families = instance.BufferQueueFamilies();
    vk::BufferCreateInfo buffer_ci = {
        .size = size_bytes,
        .usage = AllFlags,
        .sharingMode =
            families.empty() ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent,
        .queueFamilyIndexCount = static_cast<u32>(families.size()),
        .pQueueFamilyIndices = families.data(),
    };
    VmaAllocationInfo alloc_info{};
    if (!buffer.Create(buffer_ci, mem_type, &alloc_info)) {
        // Leave the Buffer invalid (IsValid() false). Required callers stop cleanly via
        // GpuBufferAllocationStop; optional users (e.g. camera overlay) fall back.
        return;
    }

    const auto device = instance.GetDevice();
    if (!debug_name.empty()) {
        Vulkan::SetObjectName(device, Handle(), debug_name);
    } else {
        Vulkan::SetObjectName(device, Handle(), "Buffer {:#x}:{:#x}", cpu_addr, size_bytes);
    }

    if (mem_type != MemoryType::Sparse) {
        VkMemoryPropertyFlags property_flags{};
        vmaGetAllocationMemoryProperties(instance.GetAllocator(), buffer.allocation,
                                         &property_flags);
        if (alloc_info.pMappedData) {
            mapped_data = std::span<u8>{std::bit_cast<u8*>(alloc_info.pMappedData), size_bytes};
        }
        is_coherent = property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
}

void Buffer::Flush(u64 offset, u64 size) {
    if (mapped_data.empty() || is_coherent) {
        return;
    }
    vmaFlushAllocation(buffer.allocator, buffer.allocation, offset, size);
}

void Buffer::Invalidate(u64 offset, u64 size) {
    if (mapped_data.empty() || is_coherent) {
        return;
    }
    vmaInvalidateAllocation(buffer.allocator, buffer.allocation, offset, size);
}

constexpr u64 WATCHES_INITIAL_RESERVE = 0x100;
constexpr u64 WATCHES_RESERVE_CHUNK = 0x100;

StreamBuffer::StreamBuffer(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler_,
                           MemoryType mem_type, u64 size_bytes)
    : Buffer{instance, 0, size_bytes, mem_type}, scheduler{scheduler_},
      non_coherent_atom_size{instance.NonCoherentAtomSize()} {
    if (!IsValid()) {
        return;
    }
    ReserveWatches(current_watches, WATCHES_INITIAL_RESERVE);
    ReserveWatches(previous_watches, WATCHES_INITIAL_RESERVE);
    Vulkan::SetObjectName(instance.GetDevice(), Handle(), "StreamBuffer({}):{:#x}",
                          BufferTypeName(mem_type), size_bytes);
}

bool StreamBuffer::PrepareMap(u64 size, u64 alignment, bool allow_wait) {
    if (!IsValid()) {
        return false;
    }
    if (!mapped_data.empty() && !is_coherent) {
        size = Common::AlignUp(size, non_coherent_atom_size);
        alignment =
            alignment > 0 ? std::lcm(alignment, non_coherent_atom_size) : non_coherent_atom_size;
    }

    if (size > this->size_bytes) {
        return false;
    }

    if (alignment > 0) {
        offset = Common::AlignUp(offset, alignment);
    }

    if (offset + size > this->size_bytes) {
        // The buffer would overflow, save the amount of used watches and reset the state.
        ++wraps;
        invalidation_mark = current_watch_cursor;
        current_watch_cursor = 0;
        offset = 0;

        // Swap watches and reset waiting cursors.
        std::swap(previous_watches, current_watches);
        wait_cursor = 0;
        wait_bound = 0;
    }

    if (!WaitPendingOperations(offset + size, allow_wait)) {
        return false;
    }

    mapped_size = size;
    return true;
}

std::pair<u8*, u64> StreamBuffer::Map(u64 size, u64 alignment, bool allow_wait) {
    if (!PrepareMap(size, alignment, allow_wait)) {
        return {nullptr, 0};
    }
    u8* const data = mapped_data.empty() ? nullptr : mapped_data.data() + offset;
    return {data, offset};
}

void StreamBuffer::Commit() {
    if (mem_type == MemoryType::HostCached) {
        Invalidate(offset, mapped_size);
    } else {
        Flush(offset, mapped_size);
    }
    AdvanceAndWatch();
}

std::optional<u64> StreamBuffer::Reserve(u64 size, u64 alignment, bool allow_wait) {
    if (!PrepareMap(size, alignment, allow_wait)) {
        return std::nullopt;
    }
    const u64 reserved_offset = offset;
    AdvanceAndWatch();
    return reserved_offset;
}

void StreamBuffer::AdvanceAndWatch() {
    offset += mapped_size;
    const u64 tick = scheduler.CurrentTick();
    last_tick = tick;

    // Extend the last watch if it belongs to the same tick.
    if (current_watch_cursor != 0 && current_watches[current_watch_cursor - 1].tick == tick) {
        current_watches[current_watch_cursor - 1].upper_bound = offset;
        return;
    }

    if (current_watch_cursor + 1 >= current_watches.size()) {
        // Ensure that there are enough watches.
        ReserveWatches(current_watches, WATCHES_RESERVE_CHUNK);
    }

    auto& watch = current_watches[current_watch_cursor++];
    watch.upper_bound = offset;
    watch.tick = tick;
}

void StreamBuffer::ReserveWatches(std::vector<Watch>& watches, std::size_t grow_size) {
    watches.resize(watches.size() + grow_size);
}

bool StreamBuffer::WaitPendingOperations(u64 requested_upper_bound, bool allow_wait) {
    if (!invalidation_mark) {
        return true;
    }
    while (requested_upper_bound > wait_bound && wait_cursor < *invalidation_mark) {
        auto& watch = previous_watches[wait_cursor];
        if (!scheduler.IsFree(watch.tick) && !allow_wait) {
            return false;
        }
        scheduler.Wait(watch.tick);
        wait_bound = watch.upper_bound;
        ++wait_cursor;
    }
    return true;
}

} // namespace VideoCore
