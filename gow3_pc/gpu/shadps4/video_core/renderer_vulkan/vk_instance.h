// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdlib>
#include <span>
#include <unordered_map>

#include "video_core/renderer_vulkan/vk_platform.h"

#define TRACY_VK_USE_SYMBOL_TABLE
#include <tracy/TracyVulkan.hpp>

namespace Frontend {
class WindowSDL;
struct WindowSystemInfo;
}

VK_DEFINE_HANDLE(VmaAllocator)

namespace Vulkan {

/// gow3 1 Nov 2026: Instance::IsLowVideoMemory() for code without the instance (image.cpp).
extern bool g_low_video_memory;

class Instance {
public:
    explicit Instance(bool validation = false, bool crash_diagnostic = false);
    explicit Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                      bool enable_validation = false, bool enable_crash_diagnostic = false);
    /// Headless logical device for renderer regression tests (no window or game).
    explicit Instance(s32 physical_device_index, bool enable_validation);
    ~Instance();
    bool HasGpuCheckpoints() const { return gpu_checkpoints; }
    bool HasDeviceFault() const { return device_fault; }

    /// Returns a formatted string for the driver version
    std::string GetDriverVersionName();

    /// Gets a compatibility format if the format is not supported.
    [[nodiscard]] vk::Format GetSupportedFormat(vk::Format format,
                                                vk::FormatFeatureFlags2 flags) const;

    /// Returns the Vulkan instance
    vk::Instance GetInstance() const {
        return *instance;
    }

    /// Returns the current physical device
    /// gow3: device features the temporal upscaler reports as enabled.
    bool IsStorageImageWriteWithoutFormatEnabled() const {
        return features.shaderStorageImageWriteWithoutFormat;
    }
    bool IsShaderFloat16Enabled() const {
        return vk12_features.shaderFloat16;
    }
    bool IsSubgroupSizeControlEnabled() const {
        return vk13_features.subgroupSizeControl;
    }

    /// Largest VkBuffer the driver allows (2 GiB on AMD's Windows driver).
    u64 GetMaxBufferSize() const {
        return vk13_props.maxBufferSize;
    }

    vk::PhysicalDevice GetPhysicalDevice() const {
        return physical_device;
    }

    /// Returns the Vulkan device
    vk::Device GetDevice() const {
        return *device;
    }

    const vk::PipelineBinaryKeyKHR& GetPipelineBinaryGlobalKey() const {
        return pipeline_binary_global_key;
    }

    /// Returns the VMA allocator handle
    VmaAllocator GetAllocator() const {
        return allocator;
    }

    /// Returns a list of the available physical devices
    std::span<const vk::PhysicalDevice> GetPhysicalDevices() const {
        return physical_devices;
    }

    /// Retrieve queue information
    u32 GetGraphicsQueueFamilyIndex() const {
        return queue_family_index;
    }

    u32 GetPresentQueueFamilyIndex() const {
        return queue_family_index;
    }

    /// gow3: a second queue of the graphics family, or of a transfer family when the graphics
    /// family has one queue (null if neither). TLOU port 4c7bfc9e.
    vk::Queue GetCopyQueue() const {
        return copy_queue;
    }

    u32 GetCopyQueueFamilyIndex() const {
        return copy_queue_family_index;
    }

    /// The queue families buffers are shared between (concurrent sharing): the graphics family
    /// and the copy queue's, when they differ; empty otherwise (exclusive).
    std::span<const u32> BufferQueueFamilies() const {
        return copy_queue_family_index != queue_family_index
                   ? std::span<const u32>{buffer_queue_families}
                   : std::span<const u32>{};
    }

    vk::Queue GetGraphicsQueue() const {
        return graphics_queue;
    }

    /// gow3 (Supermedo/uncharted_pc #94): the queue sparse binds go to; the graphics queue when
    /// its family supports them (NVIDIA, AMD on Windows), else one of a family that does (RADV).
    vk::Queue GetSparseQueue() const {
        return sparse_queue;
    }

    /// Array layers one image may have (Vulkan guarantees 256; 2048 on most GPUs).
    u32 GetMaxImageArrayLayers() const {
        return properties.limits.maxImageArrayLayers;
    }

    /// Work groups one dispatch may have along X (Vulkan guarantees 65535).
    u32 GetMaxComputeWorkGroupCountX() const {
        return properties.limits.maxComputeWorkGroupCount[0];
    }

    vk::Queue GetPresentQueue() const {
        return present_queue;
    }

    /// gow3 20 Oct 2026: presents go to a third queue of the graphics family (when it has one),
    /// so a blocking present does not hold the graphics queue's submit lock.
    bool SeparatePresentQueue() const {
        return present_queue != graphics_queue;
    }

    TracyVkCtx GetProfilerContext() const {
        return profiler_context;
    }

    /// Returns true if anisotropic filtering is supported
    bool IsAnisotropicFilteringSupported() const {
        return features.samplerAnisotropy;
    }

    /// Returns true if depth bounds testing is supported
    bool IsDepthBoundsSupported() const {
        return features.depthBounds;
    }

    /// Returns true if 16-bit floats are supported in shaders
    bool IsShaderFloat16Supported() const {
        return vk12_features.shaderFloat16;
    }

    /// Returns true if 64-bit floats are supported in shaders
    bool IsShaderFloat64Supported() const {
        return features.shaderFloat64;
    }

    /// Returns true if 64-bit ints are supported in shaders
    bool IsShaderInt64Supported() const {
        return features.shaderInt64;
    }

    /// Returns true if 16-bit ints are supported in shaders
    bool IsShaderInt16Supported() const {
        return features.shaderInt16;
    }

    /// Returns true if 8-bit ints are supported in shaders
    bool IsShaderInt8Supported() const {
        return vk12_features.shaderInt8;
    }

    /// Returns true if VK_KHR_maintenance8 is supported
    bool IsMaintenance8Supported() const {
        return maintenance_8;
    }

    bool IsHdrMetadataSupported() const {
        return hdr_metadata;
    }

    bool IsLowLatency2Supported() const {
        return low_latency_2;
    }

    /// Returns true if VK_AMD_anti_lag and its antiLag feature are enabled.
    bool IsAntiLagSupported() const {
        return amd_anti_lag;
    }

    /// Returns true if VK_EXT_attachment_feedback_loop_layout is supported
    bool IsAttachmentFeedbackLoopLayoutSupported() const {
        return attachment_feedback_loop;
    }

    /// Returns true when VK_EXT_custom_border_color is supported
    bool IsCustomBorderColorSupported() const {
        return custom_border_color;
    }

    /// Returns true when VK_EXT_shader_stencil_export is supported
    bool IsShaderStencilExportSupported() const {
        return shader_stencil_export;
    }

    /// Returns true when VK_EXT_depth_clip_control is supported
    bool IsDepthClipControlSupported() const {
        return depth_clip_control;
    }

    /// Returns true when VK_EXT_depth_clip_enable is supported
    bool IsDepthClipEnableSupported() const {
        return depth_clip_enable;
    }

    /// Returns true when VK_EXT_depth_range_unrestricted is supported
    bool IsDepthRangeUnrestrictedSupported() const {
        return depth_range_unrestricted;
    }

    /// Returns true when VK_EXT_extended_dynamic_state3 is supported
    bool IsExtendedDynamicState3Supported() const {
        return dynamic_state_3;
    }

    /// Returns true when the extendedDynamicState3ColorWriteMask feature of
    /// VK_EXT_extended_dynamic_state3 is supported.
    bool IsDynamicColorWriteMaskSupported() const {
        return dynamic_state_3 && dynamic_state_3_features.extendedDynamicState3ColorWriteMask;
    }

    /// Returns true when VK_EXT_vertex_input_dynamic_state is supported.
    bool IsVertexInputDynamicState() const {
        return vertex_input_dynamic_state;
    }

    /// Returns true when VK_KHR_fragment_shader_barycentric is supported.
    bool IsFragmentShaderBarycentricSupported() const {
        return fragment_shader_barycentric;
    }

    /// Returns true when VK_AMD_shader_explicit_vertex_parameter is supported.
    bool IsAmdShaderExplicitVertexParameterSupported() const {
        return amd_shader_explicit_vertex_parameter;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for regular lists.
    bool IsListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyListRestart;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for patch lists.
    bool IsPatchListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyPatchListRestart;
    }

    /// Returns true when VK_EXT_provoking_vertex is supported.
    bool IsProvokingVertexSupported() const {
        return provoking_vertex;
    }

    /// Returns true when VK_AMD_shader_image_load_store_lod is supported.
    bool IsImageLoadStoreLodSupported() const {
        return image_load_store_lod;
    }

    /// Returns true when VK_AMD_gcn_shader is supported.
    bool IsAmdGcnShaderSupported() const {
        return amd_gcn_shader;
    }

    /// Returns true when VK_AMD_shader_trinary_minmax is supported.
    bool IsAmdShaderTrinaryMinMaxSupported() const {
        return amd_shader_trinary_minmax;
    }

    /// Returns true when the shaderBufferFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatBuffer32MinMaxSupported() const {
        return shader_atomic_float2 &&
               shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax;
    }

    /// Returns true when the shaderImageFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatImage32MinMaxSupported() const {
        return shader_atomic_float2 && shader_atomic_float2_features.shaderImageFloat32AtomicMinMax;
    }

    /// Returns true if 64-bit integer atomic operations can be used on buffers
    bool IsBufferInt64AtomicsSupported() const {
        return vk12_features.shaderBufferInt64Atomics;
    }

    /// Returns true if 64-bit integer atomic operations can be used on shared memory
    bool IsSharedInt64AtomicsSupported() const {
        return vk12_features.shaderSharedInt64Atomics;
    }

    /// Returns true if the subgroup size can be set to match guest subgroup size
    bool IsSubgroupSize64Supported() const {
        return vk13_features.subgroupSizeControl && vk13_props.maxSubgroupSize >= 64;
    }

    /// gow3 (Mevlock 9faefc9d): a stage can be required to run with 64-lane subgroups only
    /// when the device has them and lists that stage in requiredSubgroupSizeStages.
    /// VUID-VkPipelineShaderStageCreateInfo-pNext-02755 forbids it on an unlisted stage.
    bool CanRequireSubgroupSize64(vk::ShaderStageFlagBits stage) const {
        return IsSubgroupSize64Supported() &&
               static_cast<bool>(vk13_props.requiredSubgroupSizeStages & stage);
    }

    /// gow3 1 Nov 2026 (#328): the subgroup size compute shaders must be given where the driver
    /// may pick another one per shader (Intel: 8, 16 or 32), 0 where it cannot (NVIDIA: always
    /// 32) or 64 is used (IsSubgroupSize64Supported). The recompiler splits the guest's 64-lane
    /// waves by SubgroupSize(), so a shader the driver built narrower ran its wave work (ballots,
    /// lane reads, LDS hand-offs) on the wrong lanes. GOW3_SUBGROUP_FIXED=0: off.
    u32 FixedComputeSubgroupSize() const {
        static const bool enabled = [] {
            const char* env = std::getenv("GOW3_SUBGROUP_FIXED");
            return !(env && env[0] == '0');
        }();
        const u32 size = vk11_props.subgroupSize;
        if (!enabled || IsSubgroupSize64Supported() || !vk13_features.subgroupSizeControl ||
            !(vk13_props.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute) ||
            vk13_props.minSubgroupSize >= size || size > vk13_props.maxSubgroupSize) {
            return 0;
        }
        return size;
    }

    /// Returns true when VK_KHR_workgroup_memory_explicit_layout is supported.
    bool IsWorkgroupMemoryExplicitLayoutSupported() const {
        return workgroup_memory_explicit_layout &&
               workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess;
    }

    /// Returns true if VK_NV_framebuffer_mixed_samples or
    /// VK_AMD_mixed_attachment_samples is supported
    bool IsMixedDepthSamplesSupported() const {
        return nv_framebuffer_mixed_samples || amd_mixed_attachment_samples;
    }

    /// Returns true if VK_AMD_mixed_attachment_samples is supported
    bool IsMixedAnySamplesSupported() const {
        return amd_mixed_attachment_samples;
    }

    /// Returns true when geometry shaders are supported by the device
    bool IsGeometryStageSupported() const {
        return features.geometryShader;
    }

    /// Returns true when tessellation is supported by the device
    bool IsTessellationSupported() const {
        return features.tessellationShader;
    }

    /// Returns true when the shaderSubgroupClock feature of
    /// gow3: the FSR 4 v07 INT8/DOT4 shaders can run (Float16, Int8, Int16, packed int8 dot
    /// products, linear compute derivatives, extended storage image formats).
    bool IsFsr4Int8Supported() const {
        return vk12_features.shaderFloat16 && vk12_features.shaderInt8 && features.shaderInt16 &&
               vk13_features.shaderIntegerDotProduct && compute_shader_derivatives &&
               compute_shader_derivatives_features.computeDerivativeGroupLinear &&
               features.shaderStorageImageExtendedFormats;
    }

    /// gow3: FSR 4.1.1 (INT8 model passes and VK_VALVE_shader_mixed_float_dot_product).
    bool IsFsr411Supported() const {
        return IsFsr4Int8Supported() && mixed_float_dot_product;
    }

    /// gow3: AMD FSR 3.1.6 analytical Frame Generation (bundled ffx-vulkan module): its
    /// compute shaders need compute derivative groups and formatless storage-image writes.
    bool IsFsr3FrameGenSupported() const {
        return IsStorageImageWriteWithoutFormatEnabled() && compute_shader_derivatives &&
               compute_shader_derivatives_features.computeDerivativeGroupLinear;
    }

    /// VK_KHR_shader_clock is supported.
    bool IsShaderSubgroupClockSupported() const {
        return shader_clock && shader_clock_features.shaderSubgroupClock;
    }

    /// Returns the vendor ID of the physical device
    u32 GetVendorID() const {
        return properties.vendorID;
    }

    /// Returns the device ID of the physical device
    u32 GetDeviceID() const {
        return properties.deviceID;
    }

    /// Returns the driver ID.
    vk::DriverId GetDriverID() const {
        return driver_id;
    }

    /// Returns the current driver version provided in Vulkan-formatted version numbers.
    u32 GetDriverVersion() const {
        return properties.driverVersion;
    }

    /// Returns the current Vulkan API version provided in Vulkan-formatted version numbers.
    u32 ApiVersion() const {
        return properties.apiVersion;
    }

    /// Returns the vendor name reported from Vulkan.
    std::string_view GetVendorName() const {
        return vendor_name;
    }

    /// Returns the list of available extensions.
    std::span<const std::string> GetAvailableExtensions() const {
        return available_extensions;
    }

    /// Returns the device name.
    std::string_view GetModelName() const {
        return properties.deviceName;
    }

    /// Returns if the device is an integrated GPU.
    bool IsIntegrated() const {
        return properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu;
    }

    /// gow3 1 Nov 2026 (2 GB cards, experimental): GOW3_LOW_VRAM=1, or =auto on a discrete card
    /// with at most 4.5 GiB of video memory; off otherwise. Memory reserves kept for speed are smaller.
    bool IsLowVideoMemory() const {
        return low_video_memory;
    }

    /// gow3 1 Nov 2026: shader reads of sparse memory that is not bound return zeros.
    bool IsSparseResidencyStrict() const {
        return properties.sparseProperties.residencyNonResidentStrict;
    }

    /// Returns the pipeline cache unique identifier
    const auto GetPipelineCacheUUID() const {
        return properties.pipelineCacheUUID;
    }

    /// Returns the minimum required alignment for uniforms
    vk::DeviceSize UniformMinAlignment() const {
        return properties.limits.minUniformBufferOffsetAlignment;
    }

    /// gow3 21 Dec 2026: the largest range a uniform buffer descriptor may cover (the uniform
    /// block shader constants of FlatbufUniform / ConstBufferUniform need 64 KiB).
    u32 MaxUniformBufferRange() const {
        return properties.limits.maxUniformBufferRange;
    }

    /// gow3 21 Dec 2026: whether uniform blocks may use the std430 layout with 4-byte array
    /// strides, as FlatbufUniform's uint[] block does.
    bool IsUniformBufferStandardLayoutSupported() const {
        return vk12_features.uniformBufferStandardLayout;
    }

    /// Returns the minimum required alignment for storage buffers
    vk::DeviceSize StorageMinAlignment() const {
        return properties.limits.minStorageBufferOffsetAlignment;
    }

    /// Returns the minimum alignment required for accessing host-mapped device memory
    vk::DeviceSize NonCoherentAtomSize() const {
        return properties.limits.nonCoherentAtomSize;
    }

    /// Returns the subgroup size of the selected physical device.
    u32 SubgroupSize() const {
        return vk11_props.subgroupSize;
    }

    /// Returns the maximum size of compute shared memory.
    u32 MaxComputeSharedMemorySize() const {
        return properties.limits.maxComputeSharedMemorySize;
    }

    /// Returns the maximum sampler LOD bias.
    float MaxSamplerLodBias() const {
        return properties.limits.maxSamplerLodBias;
    }

    /// Returns the maximum sampler anisotropy.
    float MaxSamplerAnisotropy() const {
        return properties.limits.maxSamplerAnisotropy;
    }

    /// Returns the maximum number of push descriptors.
    u32 MaxPushDescriptors() const {
        return push_descriptor_props.maxPushDescriptors;
    }

    /// Returns the maximum size of a single VkDeviceMemory
    vk::DeviceSize MaxMemoryAllocationSize() const {
        return vk11_props.maxMemoryAllocationSize;
    }

    /// Returns the vulkan 1.2 physical device properties.
    const vk::PhysicalDeviceVulkan12Properties& GetVk12Properties() const noexcept {
        return vk12_props;
    }

    /// Returns the memory properties of the physical device.
    const vk::PhysicalDeviceMemoryProperties& GetMemoryProperties() const noexcept {
        return memory_properties;
    }

    /// Returns true if shaders can declare the ClipDistance attribute
    bool IsShaderClipDistanceSupported() const {
        return features.shaderClipDistance;
    }

    /// Returns the maximim viewport width.
    u32 GetMaxViewportWidth() const {
        return properties.limits.maxViewportDimensions[0];
    }

    /// Returns the maximum viewport height.
    u32 GetMaxViewportHeight() const {
        return properties.limits.maxViewportDimensions[1];
    }

    /// Returns the maximum render area width.
    u32 GetMaxFramebufferWidth() const {
        return properties.limits.maxFramebufferWidth;
    }

    /// Returns the maximum render area height.
    u32 GetMaxFramebufferHeight() const {
        return properties.limits.maxFramebufferHeight;
    }

    /// Returns the maximum number of samplers that can be allocated at once.
    u32 GetMaxSamplerAllocationCount() const {
        if (driver_id == vk::DriverId::eMesaKosmickrisp) {
            // FIXME: KosmicKrisp has an internal 1024 unique sampler limit before
            // vkCreateSampler starts returning VK_ERROR_OUT_OF_HOST_MEMORY. Work
            // around this for now by reducing the value to 1024.
            return 1024;
        }
        return properties.limits.maxSamplerAllocationCount;
    }

    /// Returns the sample count flags supported by color buffers.
    vk::SampleCountFlags GetColorSampleCounts() const {
        return properties.limits.framebufferColorSampleCounts;
    }

    /// Returns the sample count flags supported by depth buffer.
    vk::SampleCountFlags GetDepthSampleCounts() const {
        return properties.limits.framebufferDepthSampleCounts &
               properties.limits.framebufferStencilSampleCounts;
    }

    /// Returns true if logic ops are supported by the device.
    bool IsLogicOpSupported() const {
        return features.logicOp;
    }

    /// Returns whether VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT is supported on compressed
    /// images.
    bool IsBlockTexelViewSupported() const {
        return supports_block_texel_view;
    }

    /// Returns whether VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT is supported on 3D images
    bool Is2dViewOf3dSupported() const {
        return image_2d_view_of_3d && image_2d_view_of_3d_features.image2DViewOf3D &&
               image_2d_view_of_3d_features.sampler2DViewOf3D;
    }

    /// Returns whether VK_EXT_image_view_min_lod is supported.
    bool IsImageViewMinLodSupported() const {
        return image_view_min_lod;
    }

    /// Returns whether the device can report memory usage.
    bool CanReportMemoryUsage() const {
        return supports_memory_budget;
    }

    /// Returns the amount of memory used.
    [[nodiscard]] u64 GetDeviceMemoryUsage() const;

    /// gow3: the driver's current budget of the heaps GetDeviceMemoryUsage counts
    /// (VK_EXT_memory_budget: what this process can use now, other processes included).
    [[nodiscard]] u64 GetDeviceMemoryBudgetNow() const;

    /// gow3 1 Nov 2026 (2 GB cards): GOW3_VRAM_REPORT=<file>: what the VMA allocator holds in
    /// video memory (blocks vs allocations, per memory type) printed, and its full allocation
    /// list (vmaBuildStatsString) written to <file>. A test aid.
    void ReportAllocatorMemory() const;

    /// Returns the total memory budget available to the device.
    [[nodiscard]] u64 GetTotalMemoryBudget() const {
        return total_memory_budget;
    }

    /// Determines if a format is supported for a set of feature flags.
    [[nodiscard]] bool IsFormatSupported(vk::Format format, vk::FormatFeatureFlags2 flags) const;

private:
    Instance(const Frontend::WindowSystemInfo&, s32, bool, bool);
    /// Creates the logical device opportunistically enabling extensions
    bool CreateDevice();

    /// Creates the VMA allocator handle
    void CreateAllocator();
    void HogVideoMemoryForTests();

    /// Collects various information from the device.
    void CollectDeviceParameters();
    void CollectPhysicalMemoryInfo();
    void CollectImageFormatInfo();
    void CollectToolingInfo() const;

    /// Gets the supported feature flags for a format.
    [[nodiscard]] vk::FormatFeatureFlags2 GetFormatFeatureFlags(vk::Format format) const;

private:
    vk::UniqueInstance instance;
    vk::PhysicalDevice physical_device;
    vk::UniqueDevice device;
    vk::PhysicalDeviceProperties properties;
    vk::PhysicalDeviceMemoryProperties memory_properties;
    vk::PhysicalDeviceVulkan11Properties vk11_props;
    vk::PhysicalDeviceVulkan12Properties vk12_props;
    vk::PhysicalDeviceVulkan13Properties vk13_props;
    vk::PhysicalDevicePushDescriptorPropertiesKHR push_descriptor_props;
    vk::PhysicalDeviceFeatures features;
    vk::PhysicalDeviceVulkan12Features vk12_features;
    vk::PhysicalDeviceVulkan13Features vk13_features;
    vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT dynamic_state_3_features;
    vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT shader_atomic_float2_features;
    vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR
        workgroup_memory_explicit_layout_features;
    vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT image_2d_view_of_3d_features;
    vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT list_restart_features;
    vk::PhysicalDeviceShaderClockFeaturesKHR shader_clock_features;
    vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR compute_shader_derivatives_features;
    vk::DriverIdKHR driver_id;
    vk::UniqueDebugUtilsMessengerEXT debug_callback{};
    std::string vendor_name;
    VmaAllocator allocator{};
    vk::Queue present_queue;
    vk::Queue graphics_queue;
    vk::Queue copy_queue;
    vk::Queue sparse_queue;
    u32 sparse_queue_family_index{0};
    u32 copy_queue_family_index{0};
    std::array<u32, 2> buffer_queue_families{};
    std::vector<vk::PhysicalDevice> physical_devices;
    std::vector<std::string> available_extensions;
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    TracyVkCtx profiler_context{};
    u32 queue_family_index{0};
    bool custom_border_color{};
    bool fragment_shader_barycentric{};
    bool amd_shader_explicit_vertex_parameter{};
    bool depth_clip_control{};
    bool depth_clip_enable{};
    bool dynamic_state_3{};
    bool depth_range_unrestricted{};
    bool vertex_input_dynamic_state{};
    bool list_restart{};
    bool provoking_vertex{};
    bool shader_stencil_export{};
    bool image_load_store_lod{};
    bool amd_gcn_shader{};
    bool amd_shader_trinary_minmax{};
    bool nv_framebuffer_mixed_samples{};
    bool amd_mixed_attachment_samples{};
    bool shader_atomic_float{};
    bool shader_atomic_float2{};
    bool workgroup_memory_explicit_layout{};
    bool maintenance_5{};
    bool gpu_checkpoints{};
    bool device_fault{};
    bool memory_priority{};
    bool pageable_device_memory{};
    bool low_video_memory{};
    bool address_binding_report{};
    bool pipeline_binaries{};
    vk::PipelineBinaryKeyKHR pipeline_binary_global_key{};
    bool maintenance_8{};
    bool attachment_feedback_loop{};
    bool hdr_metadata{};
    bool low_latency_2{};
    bool amd_anti_lag{}; // gow3: VK_AMD_anti_lag (AMD Anti-Lag)
    bool image_2d_view_of_3d{};
    bool image_view_min_lod{};
    bool shader_clock{};
    bool compute_shader_derivatives{};
    bool mixed_float_dot_product{}; // gow3: VK_VALVE_shader_mixed_float_dot_product (FSR 4.1.1)
    bool supports_memory_budget{};
    bool supports_block_texel_view{};
    u64 total_memory_budget{};
    std::vector<size_t> valid_heaps;
};

} // namespace Vulkan
