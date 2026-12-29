// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Include the vulkan platform specific header
#if defined(ANDROID)
#define VK_USE_PLATFORM_ANDROID_KHR
#elif defined(_WIN64)
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__APPLE__)
#define VK_USE_PLATFORM_METAL_EXT
#else
#define VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_XLIB_KHR
#endif

#include <algorithm>
#include <vector>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_xess.h"

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace Vulkan {

static const char* const VALIDATION_LAYER_NAME = "VK_LAYER_KHRONOS_validation";
static const char* const CRASH_DIAGNOSTIC_LAYER_NAME = "VK_LAYER_LUNARG_crash_diagnostic";

static VKAPI_ATTR VkBool32 VKAPI_CALL DebugUtilsCallback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT severity, vk::DebugUtilsMessageTypeFlagsEXT type,
    const vk::DebugUtilsMessengerCallbackDataEXT* callback_data, void* user_data) {

    spdlog::level level{};
    switch (severity) {
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eError:
        level = spdlog::level::err;
        break;
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning:
        level = spdlog::level::info;
        break;
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo:
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose:
        level = spdlog::level::debug;
        break;
    default:
        level = spdlog::level::info;
    }

    LOG_GENERIC(Common::Log::Class::Render_Vulkan, level, "{}: {}",
                callback_data->pMessageIdName ? callback_data->pMessageIdName : "<null>",
                callback_data->pMessage ? callback_data->pMessage : "<null>");

    return VK_FALSE;
}

vk::SurfaceKHR CreateSurface(vk::Instance instance, const Frontend::WindowSDL& emu_window) {
    const auto& window_info = emu_window.GetWindowInfo();
    vk::SurfaceKHR surface{};

#if defined(VK_USE_PLATFORM_WIN32_KHR)
    if (window_info.type == Frontend::WindowSystemType::Windows) {
        const auto hwnd = static_cast<HWND>(window_info.render_surface);
        // Win32 WSI requires the instance that owns this window, not a null
        // placeholder (VUID-VkWin32SurfaceCreateInfoKHR-hinstance-01307).
        const auto hinstance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
        ASSERT_MSG(hwnd && hinstance, "Invalid Win32 window or instance for Vulkan surface");
        const vk::Win32SurfaceCreateInfoKHR win32_ci = {
            .hinstance = hinstance,
            .hwnd = hwnd,
        };

        if (instance.createWin32SurfaceKHR(&win32_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_CRITICAL(Render_Vulkan, "Failed to initialize Win32 surface");
            UNREACHABLE();
        }
    }
#elif defined(VK_USE_PLATFORM_XLIB_KHR) || defined(VK_USE_PLATFORM_WAYLAND_KHR)
    if (window_info.type == Frontend::WindowSystemType::X11) {
        const vk::XlibSurfaceCreateInfoKHR xlib_ci = {
            .dpy = static_cast<Display*>(window_info.display_connection),
            .window = reinterpret_cast<Window>(window_info.render_surface),
        };

        if (instance.createXlibSurfaceKHR(&xlib_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Xlib surface");
            UNREACHABLE();
        }
    } else if (window_info.type == Frontend::WindowSystemType::Wayland) {
        if (EmulatorSettings.IsRenderdocEnabled()) {
            LOG_ERROR(Render_Vulkan,
                      "RenderDoc is not compatible with Wayland, use an X11 window instead.");
        }

        const vk::WaylandSurfaceCreateInfoKHR wayland_ci = {
            .display = static_cast<wl_display*>(window_info.display_connection),
            .surface = static_cast<wl_surface*>(window_info.render_surface),
        };

        if (instance.createWaylandSurfaceKHR(&wayland_ci, nullptr, &surface) !=
            vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Wayland surface");
            UNREACHABLE();
        }
    }
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    if (window_info.type == Frontend::WindowSystemType::Metal) {
        const vk::MetalSurfaceCreateInfoEXT macos_ci = {
            .pLayer = static_cast<const CAMetalLayer*>(window_info.render_surface),
        };

        if (instance.createMetalSurfaceEXT(&macos_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_CRITICAL(Render_Vulkan, "Failed to initialize MacOS surface");
            UNREACHABLE();
        }
    }
#endif

    if (!surface) {
        LOG_CRITICAL(Render_Vulkan, "Presentation not supported on this platform");
        UNREACHABLE();
    }

    return surface;
}

static auto GetLayerExtensions(std::vector<const char*>&& extensions,
                               const std::vector<const char*>& layers) {
    auto all_missing_vk_settings = true;

    for (const auto& layer_name : layers) {
        const auto [layer_properties_result, layer_extensions] =
            vk::enumerateInstanceExtensionProperties(std::string(layer_name));
        if (layer_properties_result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to query extension properties of {}: {}", layer_name,
                      vk::to_string(layer_properties_result));
        }
        auto found = false;
        for (const auto& extension : layer_extensions) {
            if (extension.extensionName == std::string_view(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) {
                found = true;
                all_missing_vk_settings = false;
                break;
            }
        }
        if (!found) {
            LOG_ERROR(Render_Vulkan, "Settings for layer {} not available.", layer_name);
        }
    }

    if (!all_missing_vk_settings) {
        extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
    }

    return extensions;
}

std::vector<const char*> GetInstanceExtensions(Frontend::WindowSystemType window_type,
                                               bool enable_debug_utils) {
    const auto [properties_result, properties] = vk::enumerateInstanceExtensionProperties();
    if (properties_result != vk::Result::eSuccess || properties.empty()) {
        LOG_ERROR(Render_Vulkan, "Failed to query extension properties: {}",
                  vk::to_string(properties_result));
        return {};
    }

    // Add the windowing system specific extension
    std::vector<const char*> extensions;
    extensions.reserve(7);

    switch (window_type) {
    case Frontend::WindowSystemType::Headless:
        break;
#if defined(VK_USE_PLATFORM_WIN32_KHR)
    case Frontend::WindowSystemType::Windows:
        extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
        break;
#elif defined(VK_USE_PLATFORM_XLIB_KHR) || defined(VK_USE_PLATFORM_WAYLAND_KHR)
    case Frontend::WindowSystemType::X11:
        extensions.push_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
        break;
    case Frontend::WindowSystemType::Wayland:
        extensions.push_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
        break;
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    case Frontend::WindowSystemType::Metal:
        extensions.push_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
        break;
#endif
    default:
        LOG_ERROR(Render_Vulkan, "Presentation not supported on this platform");
        break;
    }

    if (window_type != Frontend::WindowSystemType::Headless) {
        extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    }

    if (EmulatorSettings.IsHdrAllowed()) {
        extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }

    if (enable_debug_utils) {
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    // Sanitize extension list
    std::erase_if(extensions, [&](const char* extension) -> bool {
        const auto it =
            std::find_if(properties.begin(), properties.end(), [extension](const auto& prop) {
                return std::strcmp(extension, prop.extensionName) == 0;
            });

        if (it == properties.end()) {
            LOG_INFO(Render_Vulkan, "Candidate instance extension {} is not available", extension);
            return true;
        }
        return false;
    });

    return extensions;
}

std::vector<const char*> GetInstanceLayers(bool enable_validation, bool enable_crash_diagnostic) {
    const auto [properties_result, properties] = vk::enumerateInstanceLayerProperties();
    if (properties_result != vk::Result::eSuccess || properties.empty()) {
        LOG_ERROR(Render_Vulkan, "Failed to query layer properties: {}",
                  vk::to_string(properties_result));
        return {};
    }

    std::vector<const char*> layers;
    layers.reserve(2);

    if (enable_validation) {
        layers.push_back(VALIDATION_LAYER_NAME);
    }
    if (enable_crash_diagnostic) {
        layers.push_back(CRASH_DIAGNOSTIC_LAYER_NAME);
    }

    // Sanitize layer list
    std::erase_if(layers, [&](const char* layer) -> bool {
        const auto it = std::ranges::find_if(properties, [layer](const auto& prop) {
            return std::strcmp(layer, prop.layerName) == 0;
        });
        if (it == properties.end()) {
            LOG_ERROR(Render_Vulkan, "Requested layer {} is not available", layer);
            return true;
        }
        return false;
    });

    return layers;
}

vk::UniqueInstance CreateInstance(Frontend::WindowSystemType window_type, bool enable_validation,
                                  bool enable_crash_diagnostic) {
    LOG_INFO(Render_Vulkan, "Creating vulkan instance");

#if defined(__APPLE__)
    // Initialize the environment with the path to the included ICD, so that the loader will
    // find it.
    static const auto icd_path = [] {
        char path[PATH_MAX];
        u32 length = PATH_MAX;
        _NSGetExecutablePath(path, &length);
        return std::filesystem::path(path).parent_path();
    }();
    setenv("VK_DRIVER_FILES", icd_path.c_str(), true);
#endif

    static vk::detail::DynamicLoader dl;
    VULKAN_HPP_DEFAULT_DISPATCHER.init(
        dl.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));

    const auto [available_version_result, available_version] =
        VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateInstanceVersion
            ? vk::enumerateInstanceVersion()
            : vk::ResultValue(vk::Result::eSuccess, VK_API_VERSION_1_0);
    ASSERT_MSG(available_version_result == vk::Result::eSuccess,
               "Failed to query Vulkan API version: {}", vk::to_string(available_version_result));
    ASSERT_MSG(available_version >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but the Vulkan loader only supports {}.{}! "
               "Update the Vulkan runtime and GPU driver.",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(available_version), VK_VERSION_MINOR(available_version));
    // Loaders can advertise a newer API version than the installed GPU driver supports.
    // Requesting the loader's maximum (e.g. 1.4 on a 1.3 driver) makes vkCreateInstance fail
    // with VK_ERROR_INCOMPATIBLE_DRIVER, so request the API version this renderer targets.
    const u32 requested_api_version =
        available_version < TargetVulkanApiVersion ? available_version : TargetVulkanApiVersion;

    const auto layers = GetInstanceLayers(enable_validation, enable_crash_diagnostic);
    auto extensions = GetLayerExtensions(GetInstanceExtensions(window_type, true), layers);
    // gow3: DLSS (optional bridge DLL) needs its own instance extensions.
    if (Dlss* dlss = Dlss::Get()) {
        dlss->AppendInstanceExtensions(extensions);
    }
    // gow3: Intel XeSS Super Resolution (optional libxess.dll) needs its instance extensions too.
    if (Xess* xess = Xess::Get()) {
        xess->AppendInstanceExtensions(extensions);
    }

    const vk::ApplicationInfo application_info = {
        .pApplicationName = "shadPS4",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "shadPS4 Vulkan",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = requested_api_version,
    };

    const std::string extensions_string = fmt::format("{}", fmt::join(extensions, ", "));
    const std::string layers_string = fmt::format("{}", fmt::join(layers, ", "));
    LOG_INFO(Render_Vulkan, "Vulkan API versions: loader {}.{}, requested {}.{}, target {}.{}",
             VK_VERSION_MAJOR(available_version), VK_VERSION_MINOR(available_version),
             VK_VERSION_MAJOR(requested_api_version), VK_VERSION_MINOR(requested_api_version),
             VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion));
    LOG_INFO(Render_Vulkan, "Enabled instance extensions: {}", extensions_string);
    LOG_INFO(Render_Vulkan, "Enabled instance layers: {}", layers_string);

    // Layer settings are only valid when VK_EXT_layer_settings is enabled and the settings name
    // layers that are actually enabled. Attaching LayerSettingsCreateInfoEXT unconditionally (or
    // naming absent layers) can make vkCreateInstance fail.
    const bool layer_settings_extension_enabled =
        std::any_of(extensions.begin(), extensions.end(), [](const char* extension) {
            return std::strcmp(extension, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME) == 0;
        });
    const auto has_layer = [&layers](const char* name) {
        return std::any_of(layers.begin(), layers.end(), [name](const char* layer) {
            return std::strcmp(layer, name) == 0;
        });
    };
    const bool validation_layer_enabled = has_layer(VALIDATION_LAYER_NAME);
    const bool crash_diagnostic_layer_enabled = has_layer(CRASH_DIAGNOSTIC_LAYER_NAME);

    // Validation settings
    vk::Bool32 enable_core = EmulatorSettings.IsVkValidationCoreEnabled() ? vk::True : vk::False;
    vk::Bool32 enable_sync = EmulatorSettings.IsVkValidationSyncEnabled() ? vk::True : vk::False;
    vk::Bool32 enable_gpuav = EmulatorSettings.IsVkValidationGpuEnabled() ? vk::True : vk::False;

    // Crash diagnostics settings
    static const auto crash_diagnostic_path =
        Common::FS::GetUserPathString(Common::FS::PathType::LogDir);
    const char* log_path = crash_diagnostic_path.c_str();
    vk::Bool32 enable_force_barriers = vk::True;

    std::vector<vk::LayerSettingEXT> layer_settings;
    if (layer_settings_extension_enabled) {
        if (validation_layer_enabled) {
            layer_settings.insert(
                layer_settings.end(),
                {
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "validate_core",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_core,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "validate_sync",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_sync,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "syncval_submit_time_validation",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_sync,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_enable",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_descriptor_checks",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_buffers_validation",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_indirect_draws_buffers",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_indirect_dispatches_buffers",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_indirect_trace_rays_buffers",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                    vk::LayerSettingEXT{
                        .pLayerName = VALIDATION_LAYER_NAME,
                        .pSettingName = "gpuav_buffer_copies",
                        .type = vk::LayerSettingTypeEXT::eBool32,
                        .valueCount = 1,
                        .pValues = &enable_gpuav,
                    },
                });
        }
        if (crash_diagnostic_layer_enabled) {
            layer_settings.push_back(vk::LayerSettingEXT{
                .pLayerName = "lunarg_crash_diagnostic",
                .pSettingName = "output_path",
                .type = vk::LayerSettingTypeEXT::eString,
                .valueCount = 1,
                .pValues = &log_path,
            });
            layer_settings.push_back(vk::LayerSettingEXT{
                .pLayerName = "lunarg_crash_diagnostic",
                .pSettingName = "sync_after_commands",
                .type = vk::LayerSettingTypeEXT::eBool32,
                .valueCount = 1,
                .pValues = &enable_force_barriers,
            });
        }
    }

    vk::InstanceCreateInfo instance_ci = {
        .pApplicationInfo = &application_info,
        .enabledLayerCount = static_cast<u32>(layers.size()),
        .ppEnabledLayerNames = layers.data(),
        .enabledExtensionCount = static_cast<u32>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    vk::LayerSettingsCreateInfoEXT layer_settings_ci{};
    if (!layer_settings.empty()) {
        layer_settings_ci.settingCount = static_cast<u32>(layer_settings.size());
        layer_settings_ci.pSettings = layer_settings.data();
        instance_ci.pNext = &layer_settings_ci;
    }

    const auto create_instance = [&](bool with_layer_settings) {
        instance_ci.pNext =
            with_layer_settings && !layer_settings.empty() ? &layer_settings_ci : nullptr;
        return vk::createInstanceUnique(instance_ci);
    };
    auto result_value = create_instance(true);
    if (result_value.result != vk::Result::eSuccess && instance_ci.pNext != nullptr) {
        LOG_WARNING(Render_Vulkan,
                    "Failed to create instance with layer settings: {}; retrying without layer "
                    "settings",
                    vk::to_string(result_value.result));
        result_value = create_instance(false);
    }

    if (result_value.result != vk::Result::eSuccess) {
        const vk::Result failure_result = result_value.result;
        std::string advice =
            "Check that a Vulkan driver is installed and up to date and that its ICD is loadable.";
        if (failure_result == vk::Result::eErrorIncompatibleDriver) {
            advice = fmt::format(
                "No compatible Vulkan {}.{} driver was found. Update or reinstall the GPU driver "
                "(and Vulkan runtime) so it supports Vulkan {}.{}.",
                VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
                VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion));
        } else if (failure_result == vk::Result::eErrorExtensionNotPresent) {
            advice = "An enabled instance extension is not supported by the Vulkan loader/driver.";
        } else if (failure_result == vk::Result::eErrorLayerNotPresent) {
            advice = "An enabled instance layer is not available to the Vulkan loader.";
        }
        ASSERT_MSG(result_value.result == vk::Result::eSuccess,
                   "Failed to create instance: {}\n"
                   "Requested API version {}.{}, loader API version {}.{}, target {}.{}\n"
                   "Enabled extensions: [{}]\n"
                   "Enabled layers: [{}]\n"
                   "{}",
                   vk::to_string(failure_result), VK_VERSION_MAJOR(requested_api_version),
                   VK_VERSION_MINOR(requested_api_version), VK_VERSION_MAJOR(available_version),
                   VK_VERSION_MINOR(available_version), VK_VERSION_MAJOR(TargetVulkanApiVersion),
                   VK_VERSION_MINOR(TargetVulkanApiVersion), extensions_string, layers_string,
                   advice);
    }

    auto instance = std::move(result_value.value);
    VULKAN_HPP_DEFAULT_DISPATCHER.init(*instance);

    return instance;
}

vk::UniqueDebugUtilsMessengerEXT CreateDebugCallback(vk::Instance instance) {
    const vk::DebugUtilsMessengerCreateInfoEXT msg_ci = {
        .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eError |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose,
        .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
        .pfnUserCallback = DebugUtilsCallback,
    };
    auto [messenger_result, messenger] = instance.createDebugUtilsMessengerEXTUnique(msg_ci);
    ASSERT_MSG(messenger_result == vk::Result::eSuccess, "Failed to create debug callback: {}",
               vk::to_string(messenger_result));
    return std::move(messenger);
}

} // namespace Vulkan
