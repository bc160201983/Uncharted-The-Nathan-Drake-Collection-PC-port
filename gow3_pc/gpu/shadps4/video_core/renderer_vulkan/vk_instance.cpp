// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <mutex>
#include <optional>
#include <vector>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#endif
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/types.h"
#include "core/emulator_settings.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_xess.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"

#include <vk_mem_alloc.h>

namespace VideoCore {
void DescribeGpuMemory(u64 memory, u64 offset);
void FlushImageReaper(); // texture_cache/image.cpp
}
namespace Vulkan {

namespace {
// Diagnostics (GOW3_GPU_CHECKPOINTS): every GPU virtual address range the driver binds or
// unbinds, so a device fault address names its object even after the object was destroyed.
struct AddressBinding {
    u64 base, size, handle;
    vk::ObjectType type;
    bool bound;
    u64 sequence;
};
std::mutex address_bindings_mutex;
std::vector<AddressBinding> address_bindings;
u64 address_binding_sequence = 0;

VKAPI_ATTR VkBool32 VKAPI_CALL AddressBindingCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (!(type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) || !data) {
        return VK_FALSE;
    }
    for (auto* next = static_cast<const VkBaseInStructure*>(data->pNext); next; next = next->pNext) {
        if (next->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) {
            continue;
        }
        const auto* binding = reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(next);
        const u64 handle = data->objectCount ? data->pObjects[0].objectHandle : 0;
        const auto object_type = data->objectCount ? vk::ObjectType(data->pObjects[0].objectType)
                                                   : vk::ObjectType::eUnknown;
        std::scoped_lock lock{address_bindings_mutex};
        if (address_bindings.size() >= 1u << 20) {
            address_bindings.erase(address_bindings.begin(), address_bindings.begin() + (1u << 19));
        }
        address_bindings.push_back({binding->baseAddress, binding->size, handle, object_type,
                                    binding->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT,
                                    ++address_binding_sequence});
    }
    return VK_FALSE;
}
} // namespace

/// Prints the recorded bindings of GPU virtual address ranges containing `address`.
void DescribeBoundAddress(u64 address) {
    std::scoped_lock lock{address_bindings_mutex};
    int printed = 0;
    for (auto it = address_bindings.rbegin(); it != address_bindings.rend() && printed < 12; ++it) {
        if (address < it->base || address >= it->base + it->size) {
            continue;
        }
        ++printed;
        std::fprintf(stderr, "GPU address %#llx: %s %s %#llx range %#llx+%#llx (event %llu of %llu)\n",
                     (unsigned long long)address, it->bound ? "bound to" : "UNBOUND from",
                     vk::to_string(it->type).c_str(), (unsigned long long)it->handle,
                     (unsigned long long)it->base, (unsigned long long)it->size,
                     (unsigned long long)it->sequence, (unsigned long long)address_binding_sequence);
    }
    // Nearest ranges below and above the address (same address space check).
    const AddressBinding* below = nullptr;
    const AddressBinding* above = nullptr;
    for (const auto& b : address_bindings) {
        if (b.base + b.size <= address && (!below || b.base + b.size > below->base + below->size)) {
            below = &b;
        }
        if (b.base > address && (!above || b.base < above->base)) {
            above = &b;
        }
    }
    for (const auto* b : {below, above}) {
        if (b) {
            if (b->type == vk::ObjectType::eDeviceMemory) {
                VideoCore::DescribeGpuMemory(b->handle, address - b->base);
            }
            std::fprintf(stderr, "GPU address %#llx: nearest %s %s %#llx range %#llx+%#llx\n",
                         (unsigned long long)address, b->bound ? "bound" : "unbound",
                         vk::to_string(b->type).c_str(), (unsigned long long)b->handle,
                         (unsigned long long)b->base, (unsigned long long)b->size);
        }
    }
    if (!printed) {
        std::fprintf(stderr, "GPU address %#llx: no recorded binding (%zu events)\n",
                     (unsigned long long)address, address_bindings.size());
    }
}

bool g_low_video_memory = false;

namespace {

std::vector<vk::PhysicalDevice> EnumeratePhysicalDevices(vk::UniqueInstance& instance) {
    auto [devices_result, devices] = instance->enumeratePhysicalDevices();
    ASSERT_MSG(devices_result == vk::Result::eSuccess, "Failed to enumerate physical devices: {}",
               vk::to_string(devices_result));
    return std::move(devices);
}

std::vector<std::string> GetSupportedExtensions(vk::PhysicalDevice physical) {
    const auto [extensions_result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (extensions_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not query supported extensions: {}",
                  vk::to_string(extensions_result));
        return {};
    }
    std::vector<std::string> supported_extensions;
    supported_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        supported_extensions.emplace_back(extension.extensionName.data());
    }
    return supported_extensions;
}

vk::FormatProperties3 GetFormatProperties(vk::PhysicalDevice physical, vk::Format format) {
    vk::FormatProperties3 properties3{};
    vk::FormatProperties2 properties2 = {
        .pNext = &properties3,
    };
    physical.getFormatProperties2(format, &properties2);
    return properties3;
}

std::unordered_map<vk::Format, vk::FormatProperties3> GetFormatProperties(
    vk::PhysicalDevice physical) {
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    for (const auto& format_info : LiverpoolToVK::SurfaceFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    for (const auto& format_info : LiverpoolToVK::DepthFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    // Other miscellaneous formats, e.g. for color buffers, swizzles, or compatibility
    static constexpr std::array misc_formats = {
        vk::Format::eA2R10G10B10UnormPack32,
        vk::Format::eB8G8R8A8Unorm,
        vk::Format::eB8G8R8A8Srgb,
        vk::Format::eD24UnormS8Uint,
    };
    for (const auto& format : misc_formats) {
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    return format_properties;
}

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

} // Anonymous namespace

Instance::Instance(bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(Frontend::WindowSystemType::Headless, enable_validation,
                              enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {}

Instance::Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                   bool enable_validation /*= false*/, bool enable_crash_diagnostic /*= false*/)
    : Instance(window.GetWindowInfo(), physical_device_index, enable_validation, enable_crash_diagnostic) {}

Instance::Instance(s32 index, bool validation)
    : Instance(Frontend::WindowSystemInfo{}, index, validation, false) {}

Instance::Instance(const Frontend::WindowSystemInfo& window_info, s32 physical_device_index,
                   bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(window_info.type, enable_validation, enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {
    if (enable_validation) {
        debug_callback = CreateDebugCallback(*instance);
    } else if (const char* diag = std::getenv("GOW3_GPU_CHECKPOINTS"); diag && diag[0] != '0') {
        const vk::DebugUtilsMessengerCreateInfoEXT binding_ci = {
            .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
            .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eDeviceAddressBinding,
            .pfnUserCallback = reinterpret_cast<vk::PFN_DebugUtilsMessengerCallbackEXT>(
                &AddressBindingCallback),
        };
        auto [result, messenger] = instance->createDebugUtilsMessengerEXTUnique(binding_ci);
        if (result == vk::Result::eSuccess) {
            debug_callback = std::move(messenger);
        }
        std::printf("GPU address binding log: %s\n", vk::to_string(result).c_str());
    }
    const std::size_t num_physical_devices = static_cast<u16>(physical_devices.size());
    ASSERT_MSG(num_physical_devices > 0, "No physical devices found");
    LOG_INFO(Render_Vulkan, "Found {} physical devices", num_physical_devices);
    // gow3: the device list in the game log tells a missing driver apart from a wrong choice.
    for (std::size_t i = 0; i < num_physical_devices; ++i) {
        const auto props = physical_devices[i].getProperties();
        std::printf("GPU %zu: %s (%s)\n", i, props.deviceName.data(),
                    vk::to_string(props.deviceType).c_str());
    }
    // gow3: a saved choice can outlive its GPU (removed card, new driver order).
    if (physical_device_index >= static_cast<s32>(num_physical_devices)) {
        std::printf("GPU: selected GPU %d is not in the device list; choosing automatically\n",
                    physical_device_index);
        physical_device_index = -1;
    }

    if (physical_device_index < 0) {
        std::vector<
            std::tuple<size_t, vk::PhysicalDeviceProperties2, vk::PhysicalDeviceMemoryProperties>>
            properties2{};
        for (auto const& physical : physical_devices) {
            properties2.emplace_back(properties2.size(), physical.getProperties2(),
                                     physical.getMemoryProperties());
        }
        std::sort(properties2.begin(), properties2.end(), [](const auto& left, const auto& right) {
            const vk::PhysicalDeviceProperties& left_prop = std::get<1>(left).properties;
            const vk::PhysicalDeviceProperties& right_prop = std::get<1>(right).properties;
            const bool left_supports_api = left_prop.apiVersion >= TargetVulkanApiVersion;
            const bool right_supports_api = right_prop.apiVersion >= TargetVulkanApiVersion;
            if (left_supports_api != right_supports_api) {
                return left_supports_api;
            }

            const bool left_is_discrete =
                left_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            const bool right_is_discrete =
                right_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            if (left_is_discrete != right_is_discrete) {
                return left_is_discrete;
            }

            // Software renderers advertise system memory as device local, so they
            // would win the memory comparison below against real hardware.
            const bool left_is_cpu = left_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            const bool right_is_cpu = right_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            if (left_is_cpu != right_is_cpu) {
                return right_is_cpu;
            }

            constexpr auto get_mem = [](const vk::PhysicalDeviceMemoryProperties& mem) -> size_t {
                size_t max = 0;
                for (u32 i = 0; i < mem.memoryHeapCount; i++) {
                    const vk::MemoryHeap& heap = mem.memoryHeaps[i];
                    if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal && heap.size > max) {
                        max = heap.size;
                    }
                }
                return max;
            };
            size_t left_mem_size = get_mem(std::get<2>(left));
            size_t right_mem_size = get_mem(std::get<2>(right));
            return left_mem_size > right_mem_size;
        });
        physical_device = physical_devices[std::get<0>(properties2[0])];
    } else {
        physical_device = physical_devices[physical_device_index];
    }
    std::printf("GPU: using %s\n", physical_device.getProperties().deviceName.data());

    available_extensions = GetSupportedExtensions(physical_device);
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CreateDevice();
    CollectPhysicalMemoryInfo();
    CollectImageFormatInfo();
    CollectToolingInfo();
}

Instance::~Instance() {
    ImGui::Core::Shutdown(GetDevice());
    VideoCore::FlushImageReaper();
    vmaDestroyAllocator(allocator);
}

std::string Instance::GetDriverVersionName() {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = properties.driverVersion;
    if (driver_id == vk::DriverId::eNvidiaProprietary) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (driver_id == vk::DriverId::eIntelProprietaryWindows) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

namespace {
// gow3 24 Oct 2026: off unless GOW3_PIPELINE_BINARIES=1. A pipeline made from a binary kept the
// driver's copy of the binary (~2 MB on NVIDIA) in memory: Uncharted 2 used 15.5 GB of RAM with
// them, 7.0 GB without; the handles and captured data are released here, so the retained memory
// is the driver's. The store is now bounded per pipeline and in total (vk_pipeline_binary_guard.h:
// 256 KiB and 256 MiB by default, GOW3_PIPELINE_BINARY_MAX_KB / _MAX_MB override), so drivers
// with small binaries (AMD, ~4.5 KB) keep the startup benefit and large ones fall back to their
// own shader cache instead of inflating RAM.
bool PipelineBinaryCacheRequested() {
    // Same reading as the presenter's binary_cache flag (EmulatorSettingsImpl::Flag), so the
    // device extension and the warm-up decision cannot disagree on "yes"/"true"/"0".
    return EmulatorSettingsImpl::Flag("GOW3_PIPELINE_BINARIES", false);
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
// NVIDIA drivers clobber callee-saved registers during the global pipeline key query
// (vkGetPipelineKeyKHR(device, nullptr, key)): rbx on Linux 595.x (Henrique Possatto, #1352)
// and rdi on Windows (found by fremanhl21, Mahdi Akbari Zarkesh). Save/restore the Win64
// callee-saved set around this one call so the caller's key pointer stays intact.
[[gnu::noinline]] VkResult GetGlobalPipelineKeyKeepingRegisters(VkDevice device,
                                                                VkPipelineBinaryKeyKHR* key) {
    const VkResult result = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPipelineKeyKHR(device, nullptr, key);
    asm volatile("" ::
                     : "rbx", "rsi", "rdi", "r12", "r13", "r14", "r15", "xmm6", "xmm7", "xmm8",
                       "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    return result;
}
#endif
}

bool InitializePipelineBinaryCache(vk::Device device, bool supported,
                                   vk::PipelineBinaryKeyKHR& global_key) {
    global_key = vk::PipelineBinaryKeyKHR{};
    if (!PipelineBinaryCacheRequested()) {
        LOG_INFO(Render_Vulkan, "Pipeline binary cache off (GOW3_PIPELINE_BINARIES=1 turns it on); using normal compilation");
        return false;
    }
    if (!supported) {
        LOG_INFO(Render_Vulkan, "Pipeline binary cache unsupported; using normal compilation");
        return false;
    }
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    if (!dispatch.vkGetPipelineKeyKHR || !dispatch.vkCreatePipelineBinariesKHR ||
        !dispatch.vkGetPipelineBinaryDataKHR || !dispatch.vkDestroyPipelineBinaryKHR ||
        !dispatch.vkReleaseCapturedPipelineDataKHR) {
        LOG_WARNING(Render_Vulkan, "Pipeline binary cache functions unavailable; using normal compilation");
        return false;
    }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    const auto result = vk::Result{GetGlobalPipelineKeyKeepingRegisters(
        static_cast<VkDevice>(device), reinterpret_cast<VkPipelineBinaryKeyKHR*>(&global_key))};
#else
    const auto result = device.getPipelineKeyKHR(nullptr, &global_key);
#endif
    if (result != vk::Result::eSuccess || !global_key.keySize ||
        global_key.keySize > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR) {
        const auto key_size = global_key.keySize;
        global_key = vk::PipelineBinaryKeyKHR{};
        LOG_WARNING(Render_Vulkan,
                    "Pipeline binary cache key unavailable (result {}, size {}); using normal compilation",
                    vk::to_string(result), key_size);
        return false;
    }
    LOG_INFO(Render_Vulkan, "Pipeline binary disk cache enabled");
    return true;
}

bool Instance::CreateDevice() {
    const vk::StructureChain feature_chain = physical_device.getFeatures2<
        vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
        vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
        vk::PhysicalDeviceRobustness2FeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT, vk::PhysicalDeviceShaderClockFeaturesKHR,
        vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR,
        vk::PhysicalDevicePipelineBinaryFeaturesKHR,
        vk::PhysicalDeviceMaintenance5FeaturesKHR, vk::PhysicalDeviceMemoryPriorityFeaturesEXT,
        vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT,
        vk::PhysicalDeviceAntiLagFeaturesAMD>();
    features = feature_chain.get().features;

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    LOG_INFO(Render_Vulkan, "Physical device subgroup size {}", vk11_props.subgroupSize);

    if (available_extensions.empty()) {
        LOG_CRITICAL(Render_Vulkan, "No extensions supported by device.");
        return false;
    }

    boost::container::static_vector<const char*, 64> enabled_extensions;
    // gow3 26 Oct 2026 (diagnostics, GitHub #236): GOW3_HIDE_EXTENSIONS=<name>[,<name>...] treats
    // these device extensions as unavailable (a part of the name is enough, e.g.
    // vertex_input_dynamic_state), to run a newer driver with an older driver's feature set.
    static const std::string hidden_extensions = [] {
        const char* env = std::getenv("GOW3_HIDE_EXTENSIONS");
        return std::string(env ? env : "");
    }();
    const auto add_extension = [&](std::string_view extension) -> bool {
        for (size_t start = 0; start < hidden_extensions.size();) {
            const size_t end = std::min(hidden_extensions.find(',', start), hidden_extensions.size());
            const std::string_view part =
                std::string_view(hidden_extensions).substr(start, end - start);
            if (!part.empty() && extension.find(part) != std::string_view::npos) {
                std::printf("GPU: extension %s hidden (GOW3_HIDE_EXTENSIONS)\n", extension.data());
                LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
                return false;
            }
            start = end + 1;
        }
        const auto result =
            std::find_if(available_extensions.begin(), available_extensions.end(),
                         [&](const std::string& name) { return name == extension; });

        if (result != available_extensions.end()) {
            LOG_INFO(Render_Vulkan, "Enabling extension: {}", extension);
            enabled_extensions.push_back(extension.data());
            return true;
        }

        LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
        return false;
    };

    // Required
    ASSERT_MSG(add_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}",
               VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

    const auto robustness2_features = feature_chain.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    ASSERT_MSG(robustness2_features.robustBufferAccess2,
               "Required Vulkan feature unavailable: robustBufferAccess2");
    ASSERT_MSG(robustness2_features.robustImageAccess2,
               "Required Vulkan feature unavailable: robustImageAccess2");
    ASSERT_MSG(robustness2_features.nullDescriptor,
               "Required Vulkan feature unavailable: nullDescriptor");

    // Optional
    const char* diag=std::getenv("GOW3_GPU_CHECKPOINTS");
    const bool diag_on=diag && (diag[0]=='1' || diag[0]=='2');
    if (diag_on) {
        gpu_checkpoints=add_extension(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        std::printf("GPU checkpoints enabled: %d\n",int(gpu_checkpoints));
        address_binding_report=add_extension(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
    }
    // gow3 24 Oct 2026: players' device-loss logs (#130, #132, #142) said nothing about the
    // fault. The report costs nothing until the device is lost: on whenever the driver has it
    // (GOW3_DEVICE_FAULT=0: off).
    // gow3 1 Nov 2026 (#285, #211): GeForce GTX 10-series cards (Pascal) crash at start with it
    // since 0.6.0 (a GTX 1070 starts with GOW3_DEVICE_FAULT=0), so NVIDIA cards older than Turing
    // (device IDs below 0x1e00) leave it off, checkpoints too; GOW3_DEVICE_FAULT=1: on anyway.
    const char* fault_env=std::getenv("GOW3_DEVICE_FAULT");
    const bool fault_safe=!(GetVendorID()==0x10de && GetDeviceID()<0x1e00);
    if ((fault_env && fault_env[0]=='1') || (fault_safe && (diag_on || !(fault_env && fault_env[0]=='0')))) {
        device_fault=add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        std::printf("GPU device fault reports: %s\n",device_fault ? "on" : "not supported");
    } else if (!fault_safe) {
        std::printf("GPU device fault reports: off on NVIDIA cards older than Turing (GOW3_DEVICE_FAULT=1: on)\n");
    }
    if (const u32 size=FixedComputeSubgroupSize()) {
        std::printf("GPU: compute shaders built with %u-lane subgroups (the driver could pick %u..%u; "
                    "GOW3_SUBGROUP_FIXED=0: its choice)\n",size,vk13_props.minSubgroupSize,vk13_props.maxSubgroupSize);
    }
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    pipeline_binaries = PipelineBinaryCacheRequested() && maintenance_5 &&
        feature_chain.get<vk::PhysicalDeviceMaintenance5FeaturesKHR>().maintenance5 &&
        feature_chain.get<vk::PhysicalDevicePipelineBinaryFeaturesKHR>().pipelineBinaries &&
        add_extension(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    // Diagnostics: GOW3_FEEDBACK_LOOP_LAYOUT=0 samples render targets in the general layout.
    const char* feedback_env = std::getenv("GOW3_FEEDBACK_LOOP_LAYOUT");
    attachment_feedback_loop = !(feedback_env && feedback_env[0] == '0') &&
        add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (attachment_feedback_loop) {
        attachment_feedback_loop =
            add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
        if (!attachment_feedback_loop) {
            // We want both extensions so remove the first if the second isn't available
            enabled_extensions.pop_back();
        }
    }
    depth_range_unrestricted = add_extension(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    dynamic_state_3 = add_extension(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    if (dynamic_state_3) {
        dynamic_state_3_features =
            feature_chain.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- extendedDynamicState3ColorWriteMask: {}",
                 dynamic_state_3_features.extendedDynamicState3ColorWriteMask);
    }
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    // gow3 20 Oct 2026 (GitHub #81, a 2 GB card): without this, NVIDIA refuses device-local memory
    // once the card's own memory is used up (ErrorOutOfDeviceMemory at 15,360 MiB on a 16 GB RTX
    // 5080), and the buffer arenas, which only take device-local memory, stopped the game. With
    // it the driver moves memory to system RAM instead (24 GiB allocated on the same card): slower
    // when the card is full, but the game goes on. GOW3_PAGEABLE_MEMORY=0: off.
    {
        static const bool wanted = [] {
            const char* env = std::getenv("GOW3_PAGEABLE_MEMORY");
            return !(env && env[0] == '0');
        }();
        if (wanted &&
            feature_chain.get<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>().memoryPriority &&
            feature_chain.get<vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>()
                .pageableDeviceLocalMemory) {
            memory_priority = add_extension(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
            pageable_device_memory =
                memory_priority && add_extension(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
        }
        std::printf("GPU: pageable video memory %s\n",
                    pageable_device_memory
                        ? "on (when the card is full, the driver moves memory to system RAM)"
                        : wanted ? "not supported by this driver" : "off (GOW3_PAGEABLE_MEMORY=0)");
    }
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    vertex_input_dynamic_state = add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    list_restart = add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    amd_shader_explicit_vertex_parameter =
        add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    if (!amd_shader_explicit_vertex_parameter) {
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod = add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax = add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    nv_framebuffer_mixed_samples = add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples = add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    shader_atomic_float = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    shader_atomic_float2 = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    if (shader_atomic_float2) {
        shader_atomic_float2_features =
            feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- shaderBufferFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax);
        LOG_INFO(Render_Vulkan, "- shaderImageFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderImageFloat32AtomicMinMax);
    }
    workgroup_memory_explicit_layout =
        add_extension(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    if (workgroup_memory_explicit_layout) {
        workgroup_memory_explicit_layout_features =
            feature_chain.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayout: {}",
                 workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout);
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayoutScalarBlockLayout: {}",
                 workgroup_memory_explicit_layout_features
                     .workgroupMemoryExplicitLayoutScalarBlockLayout);
        LOG_INFO(
            Render_Vulkan, "- workgroupMemoryExplicitLayout16BitAccess: {}",
            workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess);
    }
    image_2d_view_of_3d = add_extension(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (image_2d_view_of_3d) {
        image_2d_view_of_3d_features =
            feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- image2DViewOf3D: {}",
                 image_2d_view_of_3d_features.image2DViewOf3D);
        LOG_INFO(Render_Vulkan, "- sampler2DViewOf3D: {}",
                 image_2d_view_of_3d_features.sampler2DViewOf3D);
    }
    image_view_min_lod = add_extension(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    hdr_metadata = add_extension(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    // NVIDIA Reflex via the Vulkan extension when the driver exposes it. present_id is a
    // dependency of VK_NV_low_latency2's frame attribution rules.
    add_extension(VK_KHR_PRESENT_ID_EXTENSION_NAME);
    add_extension(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
    low_latency_2 = add_extension(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    // gow3: AMD Anti-Lag (VK_AMD_anti_lag) is a device-level extension with its own feature.
    // It is independent of NVIDIA Reflex and only enabled when the driver reports both.
    amd_anti_lag =
        feature_chain.get<vk::PhysicalDeviceAntiLagFeaturesAMD>().antiLag == VK_TRUE &&
        add_extension(VK_AMD_ANTI_LAG_EXTENSION_NAME);
    supports_memory_budget = add_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // gow3: FSR 4 v07 INT8 (vk_temporal_upscaler): quad derivatives in compute shaders.
    compute_shader_derivatives = add_extension(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    if (compute_shader_derivatives) {
        compute_shader_derivatives_features =
            feature_chain.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    }
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    const bool calibrated_timestamps =
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;

    const auto family_properties = physical_device.getQueueFamilyProperties();
    if (family_properties.empty()) {
        LOG_CRITICAL(Render_Vulkan, "Physical device reported no queues.");
        return false;
    }

    bool graphics_queue_found = false;
    for (std::size_t i = 0; i < family_properties.size(); i++) {
        const u32 index = static_cast<u32>(i);
        if (family_properties[i].queueFlags & vk::QueueFlagBits::eGraphics) {
            queue_family_index = index;
            graphics_queue_found = true;
        }
    }

    if (!graphics_queue_found) {
        LOG_CRITICAL(Render_Vulkan, "Unable to find graphics and/or present queues.");
        return false;
    }

    // gow3 17 Oct 2026: a second queue of the same family for small urgent copies of finished GPU
    // data (BufferCache::CopyFinishedGpuPage): they wait for the work that wrote the data only,
    // not for the frame queued behind it on the main queue.
    // gow3 20 Oct 2026: and a third one for presents (Swapchain::Present). Presenting on the
    // graphics queue had to hold the submit lock, and on a hybrid laptop (NVIDIA GPU renders, the
    // Radeon 780M drives the screen, the frame is copied across) a present that blocked held up
    // every submission of the GPU command thread: 0.3-0.8 s freezes in Uncharted 1 and 3, the
    // thread neither idle nor in any counted wait. GOW3_PRESENT_QUEUE=0: presents on the
    // graphics queue, as before.
    // gow3 25 Oct 2026 (GitHub #127, #128): RivaTuner's on-screen display flickers with presents on
    // their own queue: in gameplay with DLSS at a 120 FPS limit it was missing from 5 of 60
    // window captures, against 0 of 60 on the graphics queue. With its hooks in the process
    // (RTSSHooks64.dll) presents stay on the graphics queue; GOW3_PRESENT_QUEUE=1 keeps the own
    // queue anyway.
    static const bool present_queue_wanted = [] {
        const char* env = std::getenv("GOW3_PRESENT_QUEUE");
        if (env && env[0]) {
            return env[0] != '0';
        }
#ifdef _WIN32
        if (GetModuleHandleW(L"RTSSHooks64.dll")) {
            std::fputs("GPU: RivaTuner overlay found: presents on the graphics queue\n", stdout);
            return false;
        }
#endif
        return true;
    }();
    static constexpr std::array queue_priorities = {1.0f, 1.0f, 1.0f};
    // gow3 26 Oct 2026 (diagnostics, GitHub #236): GOW3_MAX_QUEUES=1 uses one queue of the
    // graphics family, as on AMD's drivers that offer only one (no copy or present queue).
    static const u32 max_queues = [] {
        const char* env = std::getenv("GOW3_MAX_QUEUES");
        return env && env[0] >= '1' && env[0] <= '3' ? u32(env[0] - '0') : 3u;
    }();
    const u32 queue_count =
        std::min<u32>(std::min<u32>(present_queue_wanted ? 3u : 2u, max_queues),
                      family_properties[queue_family_index].queueCount);
    std::vector<vk::DeviceQueueCreateInfo> queue_infos = {vk::DeviceQueueCreateInfo{
        .queueFamilyIndex = queue_family_index,
        .queueCount = queue_count,
        .pQueuePriorities = queue_priorities.data(),
    }};
    // gow3 19 Oct 2026, from Supermedo/uncharted_pc #94: sparse binds (buffer arenas) need a
    // queue whose family supports them. On Steam Deck (RADV) the graphics family does not, and
    // vkQueueBindSparse there was invalid (device lost). A family that does gets a queue of its
    // own; without one, the graphics queue is used as before.
    sparse_queue_family_index = queue_family_index;
    if (!(family_properties[queue_family_index].queueFlags & vk::QueueFlagBits::eSparseBinding)) {
        for (u32 i = 0; i < family_properties.size(); ++i) {
            if (family_properties[i].queueCount &&
                (family_properties[i].queueFlags & vk::QueueFlagBits::eSparseBinding)) {
                sparse_queue_family_index = i;
                queue_infos.push_back(vk::DeviceQueueCreateInfo{
                    .queueFamilyIndex = i,
                    .queueCount = 1,
                    .pQueuePriorities = queue_priorities.data(),
                });
                break;
            }
        }
        std::printf("GPU: sparse binds on queue family %u (the graphics family %u has none)\n",
                    sparse_queue_family_index, queue_family_index);
    }
    // gow3 21 Nov 2026 (TLOU port 4c7bfc9e by Aedan Lawrence; Arc B580): Intel's Windows driver
    // gives the graphics family one queue (AMD's too), so there was no copy queue: no batched
    // window fetch, and GOW3_FETCH_NO_BLOCK and GOW3_SHARE_UNFINISHED_WRITES did nothing. Every
    // write fault into GPU data was a one-page read on the GPU command thread (a level load:
    // ~6,000 in 5 s, frames of 160-500 ms). A queue of another family takes the copies then, a
    // transfer-only family first (the copy engine), and buffers are shared between the two
    // families (concurrent sharing). GOW3_COPY_FAMILY=0: no copy queue, as before.
    // gow3: GOW3_MAX_QUEUES=1 (diagnostic, #236) still means no extra queue.
    copy_queue_family_index = queue_family_index;
    static const bool copy_family_wanted = [] {
        const char* env = std::getenv("GOW3_COPY_FAMILY");
        return !(env && env[0] == '0');
    }();
    if (queue_count < 2 && max_queues > 1 && copy_family_wanted) {
        std::optional<u32> copy_family;
        for (u32 i = 0; i < family_properties.size(); ++i) {
            const auto flags = family_properties[i].queueFlags;
            if (i == queue_family_index || i == sparse_queue_family_index ||
                !family_properties[i].queueCount ||
                !(flags & (vk::QueueFlagBits::eTransfer | vk::QueueFlagBits::eCompute))) {
                continue;
            }
            const bool transfer_only =
                !(flags & (vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute));
            if (!copy_family ||
                (transfer_only && (family_properties[*copy_family].queueFlags &
                                   vk::QueueFlagBits::eCompute))) {
                copy_family = i;
            }
        }
        if (copy_family) {
            copy_queue_family_index = *copy_family;
            buffer_queue_families = {queue_family_index, *copy_family};
            queue_infos.push_back(vk::DeviceQueueCreateInfo{
                .queueFamilyIndex = *copy_family,
                .queueCount = 1,
                .pQueuePriorities = queue_priorities.data(),
            });
            std::printf("GPU: urgent copies on queue family %u (the graphics family %u has one "
                        "queue; GOW3_COPY_FAMILY=0: none)\n",
                        *copy_family, queue_family_index);
        }
    }

    const auto vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    // gow3: DLSS (optional bridge DLL) needs its own device extensions on NVIDIA GPUs.
    std::vector<const char*> dlss_extensions;
    if (Dlss* dlss = Dlss::Get()) {
        dlss->AppendDeviceExtensions(*instance, physical_device, dlss_extensions);
        for (const char* name : dlss_extensions) {
            if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                             [&](const char* e) { return std::string_view{e} == name; }) &&
                enabled_extensions.size() < enabled_extensions.capacity()) {
                enabled_extensions.push_back(name);
            }
        }
    }
    // gow3: Intel XeSS (optional libxess.dll) needs its own device extensions and features.
    std::vector<const char*> xess_extensions;
    if (Xess* xess = Xess::Get()) {
        xess->AppendDeviceExtensions(*instance, physical_device, xess_extensions);
        for (const char* name : xess_extensions) {
            if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                             [&](const char* e) { return std::string_view{e} == name; })) {
                if (enabled_extensions.size() < enabled_extensions.capacity()) {
                    enabled_extensions.push_back(name);
                } else {
                    xess->DisableForRun("not enough Vulkan device extension slots for XeSS");
                    break;
                }
            }
        }
    }
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = static_cast<u32>(queue_infos.size()),
            .pQueueCreateInfos = queue_infos.data(),
            .enabledExtensionCount = static_cast<u32>(enabled_extensions.size()),
            .ppEnabledExtensionNames = enabled_extensions.data(),
        },
        vk::PhysicalDeviceFeatures2{
            .features{
                .robustBufferAccess = features.robustBufferAccess,
                .imageCubeArray = features.imageCubeArray,
                .independentBlend = features.independentBlend,
                .geometryShader = features.geometryShader,
                .tessellationShader = features.tessellationShader,
                .sampleRateShading = features.sampleRateShading,
                .dualSrcBlend = features.dualSrcBlend,
                .logicOp = features.logicOp,
                .multiDrawIndirect = features.multiDrawIndirect,
                .depthClamp = features.depthClamp,
                .depthBiasClamp = features.depthBiasClamp,
                .fillModeNonSolid = features.fillModeNonSolid,
                .depthBounds = features.depthBounds,
                .wideLines = features.wideLines,
                .multiViewport = features.multiViewport,
                .samplerAnisotropy = features.samplerAnisotropy,
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                // gow3: required by the FSR 3 accumulate shaders (vk_temporal_upscaler).
                .shaderStorageImageWriteWithoutFormat =
                    features.shaderStorageImageWriteWithoutFormat,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            .variablePointersStorageBuffer = vk11_features.variablePointersStorageBuffer,
            .variablePointers = vk11_features.variablePointers,
            .shaderDrawParameters = vk11_features.shaderDrawParameters,
        },
        vk::PhysicalDeviceVulkan12Features{
            .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
            .drawIndirectCount = vk12_features.drawIndirectCount,
            .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
            .uniformAndStorageBuffer8BitAccess =
                vk12_features.uniformAndStorageBuffer8BitAccess,
            .storagePushConstant8 = vk12_features.storagePushConstant8,
            .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
            .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
            .shaderFloat16 = vk12_features.shaderFloat16,
            .shaderInt8 = vk12_features.shaderInt8,
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .shaderSubgroupExtendedTypes = vk12_features.shaderSubgroupExtendedTypes,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            // AMD's official FSR 4.1.2 / FSR 4.1.2 Lite Vulkan shaders use these
            // Vulkan 1.2 features (as their SPIR-V capability declarations require).
            .vulkanMemoryModel = vk12_features.vulkanMemoryModel,
            .vulkanMemoryModelDeviceScope = vk12_features.vulkanMemoryModelDeviceScope,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
            .computeFullSubgroups = vk13_features.computeFullSubgroups,
            .synchronization2 = vk13_features.synchronization2,
            .dynamicRendering = vk13_features.dynamicRendering,
            .shaderIntegerDotProduct = vk13_features.shaderIntegerDotProduct,
            .maintenance4 = vk13_features.maintenance4,
        },
        // Extensions
        vk::PhysicalDeviceCustomBorderColorFeaturesEXT{
            .customBorderColors = true,
            .customBorderColorWithoutFormat = true,
        },
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT{
            .extendedDynamicState3ColorWriteMask =
                dynamic_state_3_features.extendedDynamicState3ColorWriteMask,
        },
        vk::PhysicalDeviceDepthClipControlFeaturesEXT{
            .depthClipControl = true,
        },
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
            .depthClipEnable = true,
        },
        vk::PhysicalDeviceRobustness2FeaturesEXT{
            .robustBufferAccess2 = true,
            .robustImageAccess2 = true,
            .nullDescriptor = true,
        },
        vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
            .vertexInputDynamicState = true,
        },
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT{
            .primitiveTopologyListRestart = list_restart_features.primitiveTopologyListRestart,
            .primitiveTopologyPatchListRestart =
                list_restart_features.primitiveTopologyPatchListRestart,
        },
        vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR{
            .fragmentShaderBarycentric = true,
        },
        vk::PhysicalDeviceProvokingVertexFeaturesEXT{
            .provokingVertexLast = true,
        },
        vk::PhysicalDeviceVertexAttributeDivisorFeatures{
            .vertexAttributeInstanceRateDivisor = true,
        },
        vk::PhysicalDeviceMaintenance5FeaturesKHR{
            .maintenance5 = true,
        },
        vk::PhysicalDevicePipelineBinaryFeaturesKHR{
            .pipelineBinaries = true,
        },
        vk::PhysicalDeviceMaintenance8FeaturesKHR{
            .maintenance8 = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT{
            .attachmentFeedbackLoopLayout = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT{
            .attachmentFeedbackLoopDynamicState = true,
        },
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT{
            .shaderBufferFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax,
            .shaderImageFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderImageFloat32AtomicMinMax,
        },
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR{
            .workgroupMemoryExplicitLayout =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout,
            .workgroupMemoryExplicitLayoutScalarBlockLayout =
                workgroup_memory_explicit_layout_features
                    .workgroupMemoryExplicitLayoutScalarBlockLayout,
            .workgroupMemoryExplicitLayout16BitAccess =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess,
        },
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT{
            .image2DViewOf3D = image_2d_view_of_3d_features.image2DViewOf3D,
            .sampler2DViewOf3D = image_2d_view_of_3d_features.sampler2DViewOf3D,
        },
        vk::PhysicalDeviceImageViewMinLodFeaturesEXT{
            .minLod = true,
        },
        vk::PhysicalDeviceShaderClockFeaturesKHR{
            .shaderSubgroupClock = shader_clock_features.shaderSubgroupClock,
        },
        vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR{
            .computeDerivativeGroupQuads =
                compute_shader_derivatives_features.computeDerivativeGroupQuads,
            .computeDerivativeGroupLinear =
                compute_shader_derivatives_features.computeDerivativeGroupLinear,
        },
        vk::PhysicalDeviceFaultFeaturesEXT{
            .deviceFault = true,
        },
        vk::PhysicalDeviceAddressBindingReportFeaturesEXT{
            .reportAddressBinding = true,
        },
        vk::PhysicalDeviceMemoryPriorityFeaturesEXT{
            .memoryPriority = true,
        },
        vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT{
            .pageableDeviceLocalMemory = true,
        },
        vk::PhysicalDeviceAntiLagFeaturesAMD{
            .antiLag = true,
        },
    };

    if (!custom_border_color) {
        device_chain.unlink<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
    }
    if (!dynamic_state_3) {
        device_chain.unlink<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    }
    if (!depth_clip_control) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipControlFeaturesEXT>();
    }
    if (!depth_clip_enable) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
    }
    if (!vertex_input_dynamic_state) {
        device_chain.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
    }
    if (!list_restart) {
        device_chain.unlink<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    }
    if (!fragment_shader_barycentric) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR>();
    }
    if (!provoking_vertex) {
        device_chain.unlink<vk::PhysicalDeviceProvokingVertexFeaturesEXT>();
    }
    if (!maintenance_5) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance5FeaturesKHR>();
    }
    if (!pipeline_binaries) {
        device_chain.unlink<vk::PhysicalDevicePipelineBinaryFeaturesKHR>();
    }
    if (!maintenance_8) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance8FeaturesKHR>();
    }
    if (!attachment_feedback_loop) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>();
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>();
    }
    if (!shader_atomic_float2) {
        device_chain.unlink<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    }
    if (!workgroup_memory_explicit_layout) {
        device_chain.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    }
    if (!image_2d_view_of_3d) {
        device_chain.unlink<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    }
    if (!image_view_min_lod) {
        device_chain.unlink<vk::PhysicalDeviceImageViewMinLodFeaturesEXT>();
    }
    if (!shader_clock) {
        device_chain.unlink<vk::PhysicalDeviceShaderClockFeaturesKHR>();
    }
    if (!compute_shader_derivatives) {
        device_chain.unlink<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    }
    if (!device_fault) {
        device_chain.unlink<vk::PhysicalDeviceFaultFeaturesEXT>();
    }
    if (!address_binding_report) {
        device_chain.unlink<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>();
    }
    if (!memory_priority) {
        device_chain.unlink<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>();
    }
    if (!pageable_device_memory) {
        device_chain.unlink<vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>();
    }
    if (!amd_anti_lag) {
        device_chain.unlink<vk::PhysicalDeviceAntiLagFeaturesAMD>();
    }

    if (Xess* xess = Xess::Get()) {
        xess->AppendDeviceFeatures(
            reinterpret_cast<VkPhysicalDeviceFeatures2*>(
                &device_chain.get<vk::PhysicalDeviceFeatures2>()));
    }
    auto [device_result, dev] = physical_device.createDeviceUnique(device_chain.get());
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        return false;
    }
    device = std::move(dev);

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
    pipeline_binaries =
        InitializePipelineBinaryCache(*device, pipeline_binaries, pipeline_binary_global_key);
    if (Dlss* dlss = Dlss::Get()) {
        dlss->Initialize(*instance, physical_device, *device);
    }
    if (Xess* xess = Xess::Get()) {
        xess->Initialize(*instance, physical_device, *device);
    }

    graphics_queue = device->getQueue(queue_family_index, 0);
    present_queue = device->getQueue(queue_family_index, queue_count > 2 ? 2 : 0);
    if (queue_count > 1) {
        copy_queue = device->getQueue(queue_family_index, 1);
    } else if (copy_queue_family_index != queue_family_index) {
        copy_queue = device->getQueue(copy_queue_family_index, 0);
    }
    std::printf("GPU: presents on %s\n",
                queue_count > 2 ? "their own queue (GOW3_PRESENT_QUEUE=0: the graphics queue)"
                : present_queue_wanted ? "the graphics queue (the family has no third queue)"
                                       : "the graphics queue (GOW3_PRESENT_QUEUE=0)");
    sparse_queue = sparse_queue_family_index == queue_family_index
                       ? graphics_queue
                       : device->getQueue(sparse_queue_family_index, 0);

    if (calibrated_timestamps) {
        const auto [time_domains_result, time_domains] =
            physical_device.getCalibrateableTimeDomainsEXT();
        if (time_domains_result == vk::Result::eSuccess) {
#if _WIN64
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eQueryPerformanceCounter) != time_domains.cend();
#elif __linux__
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eClockMonotonicRaw) != time_domains.cend();
#else
            // Tracy limitation means only Windows and Linux can use host time domain.
            // https://github.com/shadps4-emu/tracy/blob/c6d779d78508514102fbe1b8eb28bda10d95bb2a/public/tracy/TracyVulkan.hpp#L384-L389
            const bool has_host_time_domain = false;
#endif
            if (has_host_time_domain) {
                static constexpr std::string_view context_name{"vk_rasterizer"};
                profiler_context = TracyVkContextHostCalibrated(
                    *instance, physical_device, *device,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
                TracyVkContextName(profiler_context, context_name.data(), context_name.size());
            }
        } else {
            LOG_WARNING(Render_Vulkan, "Could not query calibrated time domains for profiling: {}",
                        vk::to_string(time_domains_result));
        }
    }

    HogVideoMemoryForTests();
    CreateAllocator();
    return true;
}

// gow3 20 Oct 2026 test knob: GOW3_TEST_VRAM_HOG_MB=N takes N MiB of device-local memory at
// start and never uses it (memory priority 0 where supported, so with pageable memory the driver
// moves it out first): a 16 GB card then runs out like a small one (GitHub #81 tests).
void Instance::HogVideoMemoryForTests() {
    const char* env = std::getenv("GOW3_TEST_VRAM_HOG_MB");
    const u64 total = env ? std::strtoull(env, nullptr, 10) << 20 : 0;
    if (total == 0) {
        return;
    }
    const auto props = physical_device.getMemoryProperties();
    u32 type = ~0u;
    for (u32 i = 0; i < props.memoryTypeCount; ++i) {
        if (props.memoryTypes[i].propertyFlags == vk::MemoryPropertyFlagBits::eDeviceLocal) {
            type = i;
            break;
        }
    }
    if (type == ~0u) {
        return;
    }
    const vk::MemoryPriorityAllocateInfoEXT priority{.priority = 0.0f};
    u64 held = 0;
    while (held < total) {
        const vk::MemoryAllocateInfo info{
            .pNext = memory_priority ? &priority : nullptr,
            .allocationSize = std::min<u64>(u64{256} << 20, total - held),
            .memoryTypeIndex = type,
        };
        auto [result, memory] = device->allocateMemory(info);
        if (result != vk::Result::eSuccess) {
            break;
        }
        held += info.allocationSize;
    }
    std::printf("GPU: test: %llu MiB of video memory held (GOW3_TEST_VRAM_HOG_MB)\n",
                static_cast<unsigned long long>(held >> 20));
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };

    // gow3 1 Nov 2026 (2 GB cards): a 2 GB card's budget is ~1.7 GB while U2 at 720p used
    // 2.1 GB, and what did not fit was moved to system RAM (23-31 FPS in the simulation). With
    // low video memory the reserves kept for speed are smaller: VMA blocks of 64 MiB (not 256,
    // less unused room per block), the arena chunk reserve (buffer_cache.cpp), the spare image
    // block (image.cpp) and idle staging buffers (vk_staging_buffer_pool.cpp).
    {
        u64 largest_local = 0;
        for (u32 i = 0; i < memory_properties.memoryHeapCount; ++i) {
            if (memory_properties.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
                largest_local = std::max<u64>(largest_local, memory_properties.memoryHeaps[i].size);
            }
        }
        // 1 Nov 2026 (0.8.0, experimental): GOW3_LOW_VRAM=1: on, =0: off. Unset or =auto: on a
        // discrete card of 4.5 GiB or less. 24 Nov 2026 (local): that was the default only when the
        // question was asked, so a 4 GB laptop kept the reserves written for 8 GB cards; now the
        // small card gets it without being told.
        const char* env = std::getenv("GOW3_LOW_VRAM");
        const bool small_discrete = !IsIntegrated() && largest_local <= (u64{4608} << 20);
        low_video_memory = (env && env[0] == '1') ||
                           ((!env || !env[0] || std::string_view{env} == "auto") && small_discrete);
        g_low_video_memory = low_video_memory;
        if (low_video_memory) {
            std::printf("GPU: low video memory mode on (%llu MiB card): smaller memory reserves "
                        "(GOW3_LOW_VRAM=0 turns it off)\n",
                        static_cast<unsigned long long>(largest_local >> 20));
        }
    }
    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
        .physicalDevice = physical_device,
        .device = *device,
        .preferredLargeHeapBlockSize = low_video_memory ? VkDeviceSize{64} << 20 : 0,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = vmaCreateAllocator(&allocator_info, &allocator);
    if (result != VK_SUCCESS) {
        UNREACHABLE_MSG("Failed to initialize VMA with error {}",
                        vk::to_string(vk::Result{result}));
    }
}

void Instance::CollectDeviceParameters() {
    const vk::StructureChain property_chain =
        physical_device
            .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
    const vk::PhysicalDeviceDriverProperties driver =
        property_chain.get<vk::PhysicalDeviceDriverProperties>();

    driver_id = driver.driverID;
    vendor_name = driver.driverName.data();

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

    LOG_INFO(Render_Vulkan, "GPU_Vendor: {}", vendor_name);
    LOG_INFO(Render_Vulkan, "GPU_Model: {}", model_name);
    LOG_INFO(Render_Vulkan, "GPU_Integrated: {}", IsIntegrated() ? "Yes" : "No");
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Version: {}", api_version);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Extensions: {}", extensions);
}

void Instance::CollectPhysicalMemoryInfo() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &budget : nullptr,
    };
    physical_device.getMemoryProperties2(&props);
    const auto& memory_props = props.memoryProperties;
    const size_t num_props = memory_props.memoryHeapCount;
    total_memory_budget = 0;
    u64 device_initial_usage = 0;
    u64 local_memory = 0;
    for (size_t i = 0; i < num_props; ++i) {
        const bool is_device_local =
            (memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) !=
            vk::MemoryHeapFlags{};
        if (!IsIntegrated() && !is_device_local) {
            // Ignore non-device local memory on discrete GPUs.
            continue;
        }
        valid_heaps.push_back(i);
        if (is_device_local) {
            local_memory += memory_props.memoryHeaps[i].size;
        }
        if (supports_memory_budget) {
            device_initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
            continue;
        }
        // If memory budget is not supported, use the size of the heap as the budget.
        total_memory_budget += memory_props.memoryHeaps[i].size;
    }
    if (!IsIntegrated()) {
        // We reserve some memory for the system.
        const u64 system_memory = std::min<u64>(total_memory_budget / 8, 1_GB);
        total_memory_budget -= system_memory;
        return;
    }
    // Leave at least 8 GB for the system on integrated GPUs.
    const s64 available_memory = static_cast<s64>(total_memory_budget - device_initial_usage);
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(local_memory)));
}

void Instance::CollectImageFormatInfo() {
    // Check for block texel view support using basic image format info.
    const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    };
    const auto block_texel_view_props =
        physical_device.getImageFormatProperties2(block_texel_view_info);
    supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
    LOG_INFO(Render_Vulkan, "Block Texel View support: {}",
             supports_block_texel_view ? "Yes" : "No");

    // Check and log format support details.
    for (const auto& format : LiverpoolToVK::SurfaceFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Surface format data_format={}, number_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.data_format),
                        static_cast<u32>(format.number_format), vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
    for (const auto& format : LiverpoolToVK::DepthFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Depth format z_format={}, stencil_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.z_format), static_cast<u32>(format.stencil_format),
                        vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
}

void Instance::CollectToolingInfo() const {
    if (driver_id == vk::DriverId::eAmdProprietary ||
        driver_id == vk::DriverId::eIntelProprietaryWindows) {
        // AMD: Causes issues with Reshade.
        // Intel: Causes crash on start.
        return;
    }
    const auto [tools_result, tools] = physical_device.getToolProperties();
    if (tools_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not get Vulkan tool properties: {}",
                  vk::to_string(tools_result));
        return;
    }
    for (const vk::PhysicalDeviceToolProperties& tool : tools) {
        const std::string_view name = tool.name;
        LOG_INFO(Render_Vulkan, "Attached debugging tool: {}", name);
    }
}

void Instance::ReportAllocatorMemory() const {
    const char* path = std::getenv("GOW3_VRAM_REPORT");
    if (!path || !path[0] || !allocator) {
        return;
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(allocator, &stats);
    const auto props = physical_device.getMemoryProperties();
    for (u32 type = 0; type < props.memoryTypeCount; ++type) {
        const VmaStatistics& s = stats.memoryType[type].statistics;
        if (s.blockBytes == 0) {
            continue;
        }
        std::printf("VRAM report: VMA type %u (heap %u%s): %u blocks %llu MiB, %u allocations %llu "
                    "MiB, largest free range %llu MiB\n",
                    type, props.memoryTypes[type].heapIndex,
                    props.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal
                        ? ", device-local" : "",
                    s.blockCount, static_cast<unsigned long long>(s.blockBytes >> 20), s.allocationCount,
                    static_cast<unsigned long long>(s.allocationBytes >> 20),
                    static_cast<unsigned long long>(stats.memoryType[type].unusedRangeSizeMax >> 20));
    }
    char* json = nullptr;
    vmaBuildStatsString(allocator, &json, VK_TRUE);
    if (json) {
        if (FILE* file = std::fopen(path, "wb")) {
            std::fputs(json, file);
            std::fclose(file);
        }
        vmaFreeStatsString(allocator, json);
    }
    std::fflush(stdout);
}

void Instance::GetDeviceMemoryUsageAndBudget(u64& usage, u64& budget) const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &memory_budget_props : nullptr,
    };
    physical_device.getMemoryProperties2(&props);

    usage = 0;
    budget = 0;
    for (const size_t heap : valid_heaps) {
        if (supports_memory_budget) {
            usage += memory_budget_props.heapUsage[heap];
            budget += memory_budget_props.heapBudget[heap];
        } else {
            budget += props.memoryProperties.memoryHeaps[heap].size;
        }
    }
}

u64 Instance::GetDeviceMemoryUsage() const {
    u64 usage = 0, budget = 0;
    GetDeviceMemoryUsageAndBudget(usage, budget);
    return usage;
}

u64 Instance::GetDeviceMemoryBudgetNow() const {
    u64 usage = 0, budget = 0;
    GetDeviceMemoryUsageAndBudget(usage, budget);
    return budget;
}

vk::FormatFeatureFlags2 Instance::GetFormatFeatureFlags(vk::Format format) const {
    const auto it = format_properties.find(format);
    if (it == format_properties.end()) {
        UNIMPLEMENTED_MSG("Properties of format {} have not been queried.", vk::to_string(format));
    }

    return it->second.optimalTilingFeatures | it->second.bufferFeatures;
}

bool Instance::IsFormatSupported(const vk::Format format,
                                 const vk::FormatFeatureFlags2 flags) const {
    if (format == vk::Format::eUndefined) [[unlikely]] {
        return true;
    }
    return (GetFormatFeatureFlags(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(const vk::Format format,
                                        const vk::FormatFeatureFlags2 flags) const {
    if (!IsFormatSupported(format, flags)) [[unlikely]] {
        switch (format) {
        case vk::Format::eD16UnormS8Uint:
            if (IsFormatSupported(vk::Format::eD24UnormS8Uint, flags)) {
                return vk::Format::eD24UnormS8Uint;
            }
            if (IsFormatSupported(vk::Format::eD32SfloatS8Uint, flags)) {
                return vk::Format::eD32SfloatS8Uint;
            }
            break;
        case vk::Format::eR8Srgb:
            if (IsFormatSupported(vk::Format::eR8Unorm, flags)) {
                return vk::Format::eR8Unorm;
            }
            break;
        case vk::Format::eR8G8Srgb:
            if (IsFormatSupported(vk::Format::eR8G8Unorm, flags)) {
                return vk::Format::eR8G8Unorm;
            }
            break;
        default:
            break;
        }
    }
    return format;
}

} // namespace Vulkan
