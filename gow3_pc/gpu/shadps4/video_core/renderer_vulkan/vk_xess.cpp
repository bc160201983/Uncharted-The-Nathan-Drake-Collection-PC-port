// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "gow3_settings.h"
#include "video_core/renderer_vulkan/vk_xess.h"

#include "xess/xess_vk.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Vulkan {

namespace {

#ifdef _WIN32
constexpr wchar_t LibraryName[] = L"libxess.dll";

/// Dotted version numbers from a versioned runtime file name, for numeric ordering of the picker.
std::vector<unsigned> VersionParts(std::string_view name) {
    if (!Gow3Settings::IsVersionedXessDllName(name)) {
        return {};
    }
    std::string_view version = name;
    version.remove_prefix(std::string_view{"libxess-"}.size());
    version.remove_suffix(std::string_view{".dll"}.size());
    std::vector<unsigned> parts;
    while (!version.empty()) {
        const size_t dot = version.find('.');
        const std::string_view part = version.substr(0, dot);
        if (part.empty() || part.size() > 9) {
            return {};
        }
        unsigned value = 0;
        for (const char c : part) {
            if (c < '0' || c > '9') {
                return {};
            }
            value = value * 10 + unsigned(c - '0');
        }
        parts.push_back(value);
        if (dot == std::string_view::npos) {
            break;
        }
        version.remove_prefix(dot + 1);
    }
    return parts;
}

std::wstring Widen(std::string_view text) {
    return std::wstring{text.begin(), text.end()};
}

std::filesystem::path ExecutableDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    path.resize(length);
    return std::filesystem::path{path}.parent_path();
}

void XessLog(const char* message, xess_logging_level_t level) {
    if (level >= XESS_LOGGING_LEVEL_WARNING) {
        std::printf("XeSS: %s: %s\n", level >= XESS_LOGGING_LEVEL_ERROR ? "error" : "warning",
                    message ? message : "");
        std::fflush(stdout);
    }
}
#endif

} // namespace

struct Xess::Impl {
#ifdef _WIN32
    HMODULE module{};
#endif
    struct Api {
        decltype(&xessGetVersion) get_version{};
        decltype(&xessVKGetRequiredInstanceExtensions) get_instance_extensions{};
        decltype(&xessVKGetRequiredDeviceExtensions) get_device_extensions{};
        decltype(&xessVKGetRequiredDeviceFeatures) get_device_features{};
        decltype(&xessVKCreateContext) create_context{};
        decltype(&xessVKInit) init{};
        decltype(&xessVKExecute) execute{};
        decltype(&xessDestroyContext) destroy_context{};
        decltype(&xessSetLoggingCallback) set_logging_callback{};
        decltype(&xessIsOptimalDriver) is_optimal_driver{};
        decltype(&xessGetIntelXeFXVersion) get_xefx_version{};
    } api;
    std::string problem;
    std::string library_file{"libxess.dll"};
    std::string library_version;
    bool eligible{true};
    bool instance_ready{};
    bool device_ready{};
    bool features_applied{};
    bool initialized{};
    bool available{};
    vk::Instance instance{};
    vk::PhysicalDevice physical{};
    vk::Device device{};
    xess_context_handle_t context{};
    std::optional<FeatureDesc> feature;

    void Disable(std::string_view reason, bool log = true) {
        eligible = false;
        available = false;
        problem.assign(reason.data(), reason.size());
        if (log) {
            std::printf("XeSS: unavailable (%.*s)\n", static_cast<int>(reason.size()),
                        reason.data());
            std::fflush(stdout);
        }
    }
};

Xess* Xess::Get() {
    static Xess* const xess = []() -> Xess* {
        auto* created = new Xess;
        // Release the XeSS context before the library's own static destructors run (and never
        // unload libxess.dll while the Vulkan device still holds feature structures it added).
        std::atexit([] {
            if (Xess* live = Get()) {
                live->Shutdown();
            }
        });
        return created;
    }();
    return xess;
}

Xess::Xess() : impl{std::make_unique<Impl>()} {
#ifdef _WIN32
    const char* setting = std::getenv("GOW3_XESS");
    if (setting && std::strcmp(setting, "0") == 0) {
        impl->Disable("disabled by GOW3_XESS=0", false);
        return;
    }
    const auto directory = ExecutableDirectory();
    std::string selected = Gow3Settings::Get().xess_dll;
    if (const char* env = std::getenv("GOW3_XESS_DLL"); env && env[0]) {
        selected = env;
    }
    if (selected == "default") {
        selected.clear();
    }
    std::filesystem::path library_path = directory / LibraryName;
    if (!selected.empty()) {
        const bool valid = Gow3Settings::IsXessDllName(selected);
        const auto candidate = directory / Widen(selected);
        std::error_code error;
        if (valid && std::filesystem::is_regular_file(candidate, error)) {
            library_path = candidate;
            impl->library_file = selected;
        } else if (valid) {
            std::printf("XeSS: selected version %s is not installed; using libxess.dll\n",
                        selected.c_str());
            std::fflush(stdout);
        } else {
            std::printf("XeSS: ignoring invalid xess_dll name '%s'; using libxess.dll\n",
                        selected.c_str());
            std::fflush(stdout);
        }
    }
    impl->module = LoadLibraryW(library_path.c_str());
    if (!impl->module) {
        impl->Disable(impl->library_file + " was not found next to gow3-probe.exe", false);
        return;
    }

#define XESS_REQUIRED(field, name)                                                            \
    impl->api.field = reinterpret_cast<decltype(impl->api.field)>(GetProcAddress(impl->module, name)); \
    if (!impl->api.field) {                                                                   \
        impl->Disable("libxess.dll is missing the XeSS Vulkan entry points (need SDK 2.x/3.x)"); \
        return;                                                                               \
    }
#define XESS_OPTIONAL(field, name) \
    impl->api.field = reinterpret_cast<decltype(impl->api.field)>(GetProcAddress(impl->module, name))
    XESS_REQUIRED(get_version, "xessGetVersion");
    XESS_REQUIRED(get_instance_extensions, "xessVKGetRequiredInstanceExtensions");
    XESS_REQUIRED(get_device_extensions, "xessVKGetRequiredDeviceExtensions");
    XESS_REQUIRED(get_device_features, "xessVKGetRequiredDeviceFeatures");
    XESS_REQUIRED(create_context, "xessVKCreateContext");
    XESS_REQUIRED(init, "xessVKInit");
    XESS_REQUIRED(execute, "xessVKExecute");
    XESS_REQUIRED(destroy_context, "xessDestroyContext");
    XESS_OPTIONAL(set_logging_callback, "xessSetLoggingCallback");
    XESS_OPTIONAL(is_optimal_driver, "xessIsOptimalDriver");
    XESS_OPTIONAL(get_xefx_version, "xessGetIntelXeFXVersion");
#undef XESS_REQUIRED
#undef XESS_OPTIONAL

    xess_version_t version{};
    if (impl->api.get_version(&version) != XESS_RESULT_SUCCESS) {
        impl->Disable("libxess.dll cannot report its version");
        return;
    }
    if (version.major < 2 || version.major > 3) {
        impl->Disable("unsupported libxess.dll version (need XeSS SDK 2.x or 3.x)");
        return;
    }
    std::printf("XeSS: libxess.dll %u.%u.%u\n", unsigned(version.major), unsigned(version.minor),
                unsigned(version.patch));
    char version_text[32];
    std::snprintf(version_text, sizeof(version_text), "%u.%u.%u", unsigned(version.major),
                  unsigned(version.minor), unsigned(version.patch));
    impl->library_version = version_text;
    if (impl->library_file != "libxess.dll") {
        std::printf("XeSS: loaded selected runtime %s\n", impl->library_file.c_str());
    }
    std::fflush(stdout);
#else
    impl->Disable("XeSS is a Windows library (libxess.dll)", false);
#endif
}

Xess::~Xess() {
    Shutdown();
}

void Xess::AppendInstanceExtensions(std::vector<const char*>& enabled) {
#ifdef _WIN32
    if (!impl->eligible || impl->instance_ready) {
        return;
    }
    uint32_t count = 0;
    const char* const* names = nullptr;
    uint32_t min_api = 0;
    const xess_result_t result =
        impl->api.get_instance_extensions(&count, &names, &min_api);
    if (result != XESS_RESULT_SUCCESS) {
        impl->Disable("this GPU driver does not meet XeSS's Vulkan instance requirements");
        return;
    }
    const auto [available_result, available] = vk::enumerateInstanceExtensionProperties();
    if (available_result != vk::Result::eSuccess) {
        impl->Disable("could not query the Vulkan instance extensions");
        return;
    }
    std::vector<const char*> missing_checked;
    missing_checked.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const char* name = names[i];
        const bool supported = std::ranges::any_of(available, [&](const auto& extension) {
            return std::strcmp(extension.extensionName.data(), name) == 0;
        });
        if (!supported) {
            impl->Disable(std::string{"required Vulkan instance extension "} + name +
                          " is missing");
            return;
        }
        missing_checked.push_back(name);
    }
    (void)min_api;
    for (const char* name : missing_checked) {
        const bool present = std::ranges::any_of(enabled, [&](const char* current) {
            return std::strcmp(current, name) == 0;
        });
        if (!present) {
            enabled.push_back(name);
        }
    }
    impl->instance_ready = true;
#endif
}

void Xess::AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                  std::vector<const char*>& enabled) {
#ifdef _WIN32
    if (!impl->eligible || !impl->instance_ready || impl->device_ready) {
        return;
    }
    uint32_t count = 0;
    const char* const* names = nullptr;
    const xess_result_t result =
        impl->api.get_device_extensions(static_cast<VkInstance>(instance),
                                        static_cast<VkPhysicalDevice>(physical), &count, &names);
    if (result != XESS_RESULT_SUCCESS) {
        impl->Disable("this GPU or driver does not support XeSS");
        return;
    }
    const auto [available_result, available] = physical.enumerateDeviceExtensionProperties();
    if (available_result != vk::Result::eSuccess) {
        impl->Disable("could not query the Vulkan device extensions");
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const char* name = names[i];
        const bool supported = std::ranges::any_of(available, [&](const auto& extension) {
            return std::strcmp(extension.extensionName.data(), name) == 0;
        });
        if (!supported) {
            impl->Disable(std::string{"required Vulkan device extension "} + name + " is missing");
            return;
        }
    }
    // Fail early when the device cannot satisfy the features XeSS asks for. The returned chain
    // is owned by XeSS and is not used: AppendDeviceFeatures patches the real device chain.
    void* probe_chain = nullptr;
    if (impl->api.get_device_features(static_cast<VkInstance>(instance),
                                      static_cast<VkPhysicalDevice>(physical),
                                      &probe_chain) != XESS_RESULT_SUCCESS) {
        impl->Disable("this GPU or driver does not meet XeSS's Vulkan feature requirements");
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const char* name = names[i];
        const bool present = std::ranges::any_of(enabled, [&](const char* current) {
            return std::strcmp(current, name) == 0;
        });
        if (!present) {
            enabled.push_back(name);
        }
    }
    impl->instance = instance;
    impl->physical = physical;
    impl->device_ready = true;
#else
    (void)instance;
    (void)physical;
    (void)enabled;
#endif
}

bool Xess::AppendDeviceFeatures(VkPhysicalDeviceFeatures2* features2) {
#ifdef _WIN32
    if (!impl->eligible || !impl->device_ready || !features2) {
        return false;
    }
    if (impl->features_applied) {
        return true;
    }
    // libxess finds or appends its feature structures by sType. Structures it appends are owned
    // by the library and stay valid while it is loaded (this port never unloads libxess.dll).
    void* chain = features2;
    const xess_result_t result =
        impl->api.get_device_features(static_cast<VkInstance>(impl->instance),
                                      static_cast<VkPhysicalDevice>(impl->physical), &chain);
    if (result != XESS_RESULT_SUCCESS) {
        impl->Disable("XeSS device feature setup failed");
        return false;
    }
    impl->features_applied = true;
    return true;
#else
    (void)features2;
    return false;
#endif
}

void Xess::Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device) {
#ifdef _WIN32
    if (!impl->eligible || !impl->device_ready || !impl->features_applied || impl->initialized) {
        return;
    }
    impl->initialized = true;
    impl->instance = instance;
    impl->physical = physical;
    impl->device = device;
    xess_context_handle_t context = nullptr;
    const xess_result_t result =
        impl->api.create_context(static_cast<VkInstance>(instance),
                                 static_cast<VkPhysicalDevice>(physical),
                                 static_cast<VkDevice>(device), &context);
    if (result != XESS_RESULT_SUCCESS || !context) {
        impl->Disable("XeSS context creation failed (the device lacks XeSS's Vulkan features)");
        return;
    }
    impl->context = context;
    if (impl->api.set_logging_callback) {
        impl->api.set_logging_callback(context, XESS_LOGGING_LEVEL_WARNING, XessLog);
    }
    if (impl->api.is_optimal_driver &&
        impl->api.is_optimal_driver(context) == XESS_RESULT_WARNING_OLD_DRIVER) {
        std::printf("XeSS: warning: the installed graphics driver is older than Intel recommends "
                    "for XeSS\n");
    }
    if (impl->api.get_xefx_version) {
        xess_version_t xefx{};
        if (impl->api.get_xefx_version(context, &xefx) == XESS_RESULT_SUCCESS &&
            (xefx.major || xefx.minor || xefx.patch)) {
            std::printf("XeSS: Intel XeFX runtime %u.%u.%u\n", unsigned(xefx.major),
                        unsigned(xefx.minor), unsigned(xefx.patch));
        }
    }
    impl->available = true;
    std::printf("XeSS: ready\n");
    std::fflush(stdout);
#else
    (void)instance;
    (void)physical;
    (void)device;
#endif
}

void Xess::DisableForRun(const char* reason) {
    impl->Disable(reason ? reason : "unavailable");
}

void Xess::Shutdown() {
#ifdef _WIN32
    if (impl->context && impl->api.destroy_context) {
        impl->api.destroy_context(impl->context);
    }
#endif
    impl->context = nullptr;
    impl->available = false;
    impl->feature.reset();
    impl->initialized = false;
}

bool Xess::Available() const {
    return impl->available;
}

std::string Xess::Problem() const {
    return impl->problem;
}

std::string Xess::LibraryFile() const {
    return impl->library_file;
}

std::string Xess::LibraryVersion() const {
    return impl->library_version;
}

std::vector<Xess::DllChoice> Xess::InstalledDlls() {
    std::vector<DllChoice> choices;
    choices.push_back({"", "Default (libxess.dll)"});
#ifdef _WIN32
    const auto directory = ExecutableDirectory();
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        if (error) {
            break;
        }
        std::error_code file_error;
        if (!entry.is_regular_file(file_error)) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (!Gow3Settings::IsVersionedXessDllName(name)) {
            continue;
        }
        const std::string version = name.substr(8, name.size() - 8 - 4);
        choices.push_back({name, "XeSS " + version});
    }
    std::sort(choices.begin() + 1, choices.end(), [](const DllChoice& a, const DllChoice& b) {
        const auto a_parts = VersionParts(a.file);
        const auto b_parts = VersionParts(b.file);
        if (a_parts != b_parts) {
            return a_parts > b_parts;
        }
        return a.file > b.file;
    });
#endif
    return choices;
}

int Xess::QualityForScale(float scale) {
    // XeSS 1.3+ scale factors: 1.0 Ultra Quality Plus 1.3, Ultra Quality 1.5, Quality 1.7,
    // Balanced 2.0, Performance 2.3, Ultra Performance 3.0. Pick the setting whose input range
    // holds the actual render/output ratio chosen by the port's presets.
    if (scale >= 2.65f) {
        return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    }
    if (scale >= 2.15f) {
        return XESS_QUALITY_SETTING_PERFORMANCE;
    }
    if (scale >= 1.85f) {
        return XESS_QUALITY_SETTING_BALANCED;
    }
    if (scale >= 1.60f) {
        return XESS_QUALITY_SETTING_QUALITY;
    }
    if (scale >= 1.40f) {
        return XESS_QUALITY_SETTING_ULTRA_QUALITY;
    }
    if (scale > 1.01f) {
        return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
    }
    return XESS_QUALITY_SETTING_AA;
}

bool Xess::HasFeature(const FeatureDesc& desc) const {
    return impl->feature && *impl->feature == desc;
}

bool Xess::CreateFeature(const FeatureDesc& desc) {
    if (!impl->available || !impl->context) {
        return false;
    }
    if (impl->feature && *impl->feature == desc) {
        return true;
    }
    xess_vk_init_params_t params{};
    params.outputResolution = {desc.output_width, desc.output_height};
    params.qualitySetting = static_cast<xess_quality_settings_t>(desc.quality);
    params.initFlags = desc.hdr ? XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE
                                : XESS_INIT_FLAG_LDR_INPUT_COLOR;
    params.creationNodeMask = 0;
    params.visibleNodeMask = 0;
    params.tempBufferHeap = VK_NULL_HANDLE;
    params.bufferHeapOffset = 0;
    params.tempTextureHeap = VK_NULL_HANDLE;
    params.textureHeapOffset = 0;
    params.pipelineCache = VK_NULL_HANDLE;
    const xess_result_t result = impl->api.init(impl->context, &params);
    if (result != XESS_RESULT_SUCCESS) {
        impl->feature.reset();
        std::printf("XeSS: initialization failed (%d) for %ux%u -> %ux%u, quality %d, %s colour\n",
                    int(result), desc.input_width, desc.input_height, desc.output_width,
                    desc.output_height, desc.quality, desc.hdr ? "HDR" : "LDR");
        std::fflush(stdout);
        return false;
    }
    impl->feature = desc;
    if (desc.input_width == desc.output_width && desc.input_height == desc.output_height) {
        std::printf("XeSS: Native AA at %ux%u (%s colour)\n", desc.output_width,
                    desc.output_height, desc.hdr ? "HDR" : "LDR");
    } else {
        std::printf("XeSS: %ux%u -> %ux%u (%.2fx), quality setting %d, %s colour\n",
                    desc.input_width, desc.input_height, desc.output_width, desc.output_height,
                    double(desc.output_width) / double(desc.input_width), desc.quality,
                    desc.hdr ? "HDR" : "LDR");
    }
    std::fflush(stdout);
    return true;
}

bool Xess::Evaluate(vk::CommandBuffer command, const Frame& frame) {
    if (!impl->available || !impl->context || !impl->feature) {
        return false;
    }
    const auto view = [](const Resource& resource) {
        xess_vk_image_view_info out{};
        out.imageView = static_cast<VkImageView>(resource.view);
        out.image = static_cast<VkImage>(resource.image);
        out.subresourceRange = {static_cast<VkImageAspectFlags>(resource.aspect), 0, 1, 0, 1};
        out.format = static_cast<VkFormat>(resource.format);
        out.width = resource.width;
        out.height = resource.height;
        return out;
    };
    xess_vk_execute_params_t params{};
    params.colorTexture = view(frame.color);
    params.velocityTexture = view(frame.motion);
    params.depthTexture = view(frame.depth);
    params.outputTexture = view(frame.output);
    params.jitterOffsetX = frame.jitter_x;
    params.jitterOffsetY = frame.jitter_y;
    params.exposureScale = frame.exposure;
    params.resetHistory = frame.reset ? 1u : 0u;
    params.inputWidth = impl->feature->input_width;
    params.inputHeight = impl->feature->input_height;
    const xess_result_t result = impl->api.execute(impl->context,
                                                   static_cast<VkCommandBuffer>(command), &params);
    if (result != XESS_RESULT_SUCCESS) {
        static u32 reported;
        if (reported++ < 3) {
            std::printf("XeSS: execution failed (%d)\n", int(result));
            std::fflush(stdout);
        }
        return false;
    }
    return true;
}

void Xess::ReleaseFeature() {
    impl->feature.reset();
}

} // namespace Vulkan
