// SPDX-FileCopyrightText: Copyright 2026 IFreemz, gow3 contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>

#include "video_core/renderer_vulkan/vk_dlss.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winver.h>
#include "gow3_settings.h"
#include "../../../dlss_bridge/gow3_dlss_bridge.h"
#endif

namespace Vulkan {

int Dlss::QualityForScale(float scale) {
    // DLAA only for equal sizes: any real upscale needs at least the Quality mode.
    return scale >= 2.9f ? 4 : scale >= 1.95f ? 3 : scale >= 1.65f ? 2 : scale > 1.01f ? 1 : 0;
}

#ifdef _WIN32

namespace {
constexpr wchar_t BridgeName[] = L"gow3_dlss.dll";
constexpr wchar_t NgxName[] = L"nvngx_dlss.dll";

struct FileVersion {
    unsigned major{}, minor{}, patch{}, build{};
    bool known{};
};

FileVersion ReadFileVersion(const std::filesystem::path& path) {
    FileVersion result;
    DWORD ignored{};
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!size) {
        return result;
    }
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
        return result;
    }
    VS_FIXEDFILEINFO* fixed{};
    UINT length{};
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&fixed), &length) ||
        !fixed || length < sizeof(VS_FIXEDFILEINFO) || fixed->dwSignature != 0xFEEF04BD) {
        return result;
    }
    result.major = HIWORD(fixed->dwFileVersionMS);
    result.minor = LOWORD(fixed->dwFileVersionMS);
    result.patch = HIWORD(fixed->dwFileVersionLS);
    result.build = LOWORD(fixed->dwFileVersionLS);
    result.known = true;
    return result;
}

std::filesystem::path ExecutableDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    path.resize(length);
    return std::filesystem::path{path}.parent_path();
}

void BridgeLog(int warning, const char* message) {
    std::printf("DLSS: %s%s\n", warning ? "warning: " : "", message);
}

bool CollectExtensions(const VkExtensionProperties* required, u32 count,
                       const std::vector<vk::ExtensionProperties>& available,
                       std::vector<std::string>& storage, std::vector<const char*>& enabled) {
    storage.clear();
    for (u32 i = 0; i < count; ++i) {
        const auto& request = required[i];
        const auto match = std::ranges::find_if(available, [&](const auto& extension) {
            return std::strcmp(extension.extensionName.data(), request.extensionName) == 0 &&
                   extension.specVersion >= request.specVersion;
        });
        if (match == available.end()) {
            std::printf("DLSS: missing Vulkan extension %s\n", request.extensionName);
            return false;
        }
        storage.emplace_back(request.extensionName);
    }
    for (const auto& name : storage) {
        if (std::ranges::none_of(enabled, [&](const char* current) { return name == current; })) {
            enabled.push_back(name.c_str());
        }
    }
    return true;
}
} // namespace

struct Dlss::Impl {
    HMODULE module{};
    const Gow3DlssApi* api{};
    std::vector<std::string> instance_extensions, device_extensions;
    std::optional<FeatureDesc> feature;
    std::optional<FrameGenDesc> frame_gen;
    std::optional<FrameGenDesc> frame_gen_requested;
    std::string problem;
    FileVersion version;
    bool dlss45{};
    bool eligible{true}, instance_ready{}, device_ready{}, initialized{}, available{};
    bool frame_gen_available{};
    int frame_gen_max_frames{};

    void Disable(std::string_view reason) {
        eligible = available = false;
        problem = reason;
        std::printf("DLSS: unavailable (%.*s)\n", int(reason.size()), reason.data());
    }
};

Dlss* Dlss::Get() {
    static Dlss* const dlss = []() -> Dlss* {
        const char* setting = std::getenv("GOW3_DLSS");
        if (setting && setting[0] == '0') {
            return nullptr;
        }
        const auto directory = ExecutableDirectory();
        if (!std::filesystem::is_regular_file(directory / BridgeName) ||
            !std::filesystem::is_regular_file(directory / NgxName)) {
            return nullptr;
        }
        auto* created = new Dlss;
        // The process may end through quick_exit/_exit paths: release NGX first when it can.
        std::atexit([] {
            if (Dlss* live = Get()) {
                live->Shutdown();
            }
        });
        return created;
    }();
    return dlss;
}

Dlss::Dlss() : impl{std::make_unique<Impl>()} {
    const auto directory = ExecutableDirectory();
    impl->version = ReadFileVersion(directory / NgxName);
    impl->dlss45 = impl->version.known &&
                   Gow3Settings::IsDlss45Version(impl->version.major);
    if (impl->version.known) {
        std::printf("DLSS: nvngx_dlss.dll %u.%u.%u.%u%s\n", impl->version.major,
                    impl->version.minor, impl->version.patch, impl->version.build,
                    impl->dlss45 ? " (DLSS 4.5)" : "");
    }
    impl->module = LoadLibraryW((directory / BridgeName).c_str());
    const auto get_api =
        impl->module ? reinterpret_cast<Gow3DlssGetApiFn>(GetProcAddress(impl->module, "Gow3DlssGetApi"))
                     : nullptr;
    impl->api = get_api ? get_api() : nullptr;
    if (!impl->api || impl->api->abi != GOW3_DLSS_BRIDGE_ABI) {
        impl->Disable("gow3_dlss.dll is missing or from another version");
        return;
    }
    // NGX writes its logs and model updates here: beside the saves and shader caches.
    std::filesystem::path data = directory / "dlss";
    if (const char* user = std::getenv("GOW3_GPU_USER_DIR"); user && user[0]) {
        data = std::filesystem::path{user} / "dlss";
    }
    std::error_code error;
    std::filesystem::create_directories(data, error);
    if (!impl->api->Configure(directory.c_str(), data.c_str(), BridgeLog)) {
        impl->Disable("bridge configuration failed");
    }
}

Dlss::~Dlss() {
    Shutdown();
}

void Dlss::AppendInstanceExtensions(std::vector<const char*>& enabled) {
    if (!impl->eligible) {
        return;
    }
    u32 count{};
    const VkExtensionProperties* required{};
    if (!impl->api->InstanceExtensions(&count, &required)) {
        return impl->Disable("instance extension query failed");
    }
    const auto [result, extensions] = vk::enumerateInstanceExtensionProperties();
    if (result != vk::Result::eSuccess ||
        !CollectExtensions(required, count, extensions, impl->instance_extensions, enabled)) {
        return impl->Disable("required Vulkan instance extensions are missing");
    }
    impl->instance_ready = true;
}

void Dlss::AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                  std::vector<const char*>& enabled) {
    if (!impl->eligible || !impl->instance_ready) {
        return;
    }
    const auto properties = physical.getProperties();
    if (properties.vendorID != 0x10de) {
        return impl->Disable("not an NVIDIA GPU");
    }
    u32 count{};
    const VkExtensionProperties* required{};
    if (!impl->api->DeviceExtensions(instance, physical, &count, &required)) {
        return impl->Disable("this GPU or driver does not support DLSS (GeForce RTX needed)");
    }
    const auto [result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (result != vk::Result::eSuccess ||
        !CollectExtensions(required, count, extensions, impl->device_extensions, enabled)) {
        return impl->Disable("required Vulkan device extensions are missing");
    }
    impl->device_ready = true;
}

void Dlss::Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device) {
    if (!impl->eligible || !impl->device_ready || impl->initialized) {
        return;
    }
    impl->initialized = true;
    if (!impl->api->Initialize(instance, physical, device,
                               VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                               VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr)) {
        return impl->Disable("NVIDIA NGX initialization failed (update the GPU driver)");
    }
    impl->available = true;
    impl->frame_gen_available = impl->api->FrameGenAvailable() != 0;
    impl->frame_gen_max_frames = impl->frame_gen_available ? impl->api->FrameGenMaxFrames() : 0;
    if (impl->frame_gen_available && impl->frame_gen_max_frames < 1) {
        impl->frame_gen_available = false;
    }
    std::printf("DLSS: ready\n");
    if (impl->frame_gen_available) {
        std::printf("DLSS Frame Generation: ready (%dx max)\n", impl->frame_gen_max_frames + 1);
    } else {
        std::printf("DLSS Frame Generation: not available\n");
    }
}

bool Dlss::Available() const {
    return impl->available;
}

std::string Dlss::Problem() const {
    return impl->problem;
}

bool Dlss::IsDlss45() const {
    return impl->dlss45;
}

std::string Dlss::LibraryVersion() const {
    if (!impl->version.known) {
        return {};
    }
    char text[48];
    std::snprintf(text, sizeof(text), "%u.%u.%u", impl->version.major, impl->version.minor,
                  impl->version.patch);
    if (impl->version.build != 0) {
        std::snprintf(text + std::strlen(text), sizeof(text) - std::strlen(text), ".%u",
                      impl->version.build);
    }
    return text;
}

bool Dlss::HasFeature(const FeatureDesc& desc) const {
    return impl->feature && *impl->feature == desc;
}

bool Dlss::CreateFeature(vk::CommandBuffer command, const FeatureDesc& desc) {
    if (!impl->available) {
        return false;
    }
    impl->feature.reset();
    const Gow3DlssFeature feature{desc.input_width,  desc.input_height, desc.output_width,
                                desc.output_height, desc.quality,      0,
                                desc.preset,        desc.hdr ? 1 : 0};
    if (!impl->api->CreateFeature(command, &feature)) {
        return false;
    }
    impl->feature = desc;
    return true;
}

bool Dlss::Evaluate(vk::CommandBuffer command, const Frame& frame) {
    if (!impl->available || !impl->feature) {
        return false;
    }
    const auto image = [](const Resource& r) {
        const vk::ImageSubresourceRange range{r.aspect, 0, 1, 0, 1};
        return Gow3DlssImage{r.image,
                           r.view,
                           static_cast<VkImageSubresourceRange>(range),
                           static_cast<VkFormat>(r.format),
                           r.width,
                           r.height};
    };
    const Gow3DlssEvaluate parameters{image(frame.color),  image(frame.depth), image(frame.motion),
                                    image(frame.output), frame.jitter_x,     frame.jitter_y,
                                    frame.reset ? 1 : 0, frame.frame_ms,     frame.sharpness};
    return impl->api->Evaluate(command, &parameters) != 0;
}

void Dlss::ReleaseFeature() {
    impl->feature.reset();
    if (impl->api) {
        impl->api->ReleaseFeature();
    }
}

bool Dlss::FrameGenAvailable() const {
    return impl->available && impl->frame_gen_available;
}

std::string Dlss::FrameGenProblem() const {
    if (!impl->available || impl->frame_gen_available) {
        return {};
    }
    if (!std::filesystem::is_regular_file(ExecutableDirectory() / L"nvngx_dlssg.dll")) {
        return "nvngx_dlssg.dll is not installed (download the NVIDIA DLSS runtime in the launcher)";
    }
    return "not supported on this GPU or driver";
}

int Dlss::FrameGenMaxFrames() const {
    return FrameGenAvailable() ? impl->frame_gen_max_frames : 0;
}

bool Dlss::HasFrameGen(const FrameGenDesc& desc) const {
    // Compare against what was requested: when the runtime refused UIR, the stored feature is the
    // non-UIR fallback and must not be recreated for every UIR frame.
    return impl->frame_gen && impl->frame_gen_requested && *impl->frame_gen_requested == desc;
}

bool Dlss::CreateFrameGen(vk::CommandBuffer command, const FrameGenDesc& desc) {
    if (!FrameGenAvailable()) {
        return false;
    }
    impl->frame_gen.reset();
    impl->frame_gen_requested.reset();
    const auto create = [&](const FrameGenDesc& requested) {
        const Gow3DlssgFeature feature{requested.width, requested.height,
                                       requested.render_width, requested.render_height,
                                       static_cast<VkFormat>(requested.format),
                                       requested.multi_frame_count, requested.ui_recomposition ? 1 : 0};
        if (!impl->api->CreateFrameGen(command, &feature)) {
            return false;
        }
        impl->frame_gen = requested;
        return true;
    };
    if (desc.ui_recomposition) {
        if (!create(desc)) {
            // Older nvngx_dlssg/driver runtimes may reject the UIR creation parameter. Keep
            // generating frames with the previous non-UIR evaluation rather than disabling FG or
            // pausing it for UI.
            FrameGenDesc fallback = desc;
            fallback.ui_recomposition = false;
            if (!create(fallback)) {
                return false;
            }
            std::printf("DLSS Frame Generation: User Interface Recomposition not accepted by the "
                        "runtime; using the standard (non-UIR) evaluation\n");
            std::fflush(stdout);
        }
    } else if (!create(desc)) {
        return false;
    }
    impl->frame_gen_requested = desc;
    return true;
}

bool Dlss::EvaluateFrameGen(vk::CommandBuffer command, const FrameGenFrame& frame) {
    if (!FrameGenAvailable() || !impl->frame_gen) {
        return false;
    }
    const auto image = [](const Resource& r) {
        const vk::ImageSubresourceRange range{r.aspect, 0, 1, 0, 1};
        return Gow3DlssImage{r.image,
                             r.view,
                             static_cast<VkImageSubresourceRange>(range),
                             static_cast<VkFormat>(r.format),
                             r.width,
                             r.height};
    };
    Gow3DlssgEvaluate evaluate{};
    evaluate.color = image(frame.color);
    evaluate.depth = image(frame.depth);
    evaluate.motion = image(frame.motion);
    evaluate.output = image(frame.output);
    // UIR inputs only when the created feature actually uses User Interface Recomposition (the
    // wrapper may have fallen back to a standard feature on a runtime that rejected the UIR
    // creation parameter).
    if (impl->frame_gen->ui_recomposition) {
        if (frame.hudless.image) {
            evaluate.hudless = image(frame.hudless);
        }
        if (frame.ui.image) {
            evaluate.ui = image(frame.ui);
        }
        if (frame.ui_alpha.image) {
            evaluate.ui_alpha = image(frame.ui_alpha);
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            evaluate.camera_view_to_clip[r][c] = frame.camera.view_to_clip[r][c];
            evaluate.clip_to_camera_view[r][c] = frame.camera.clip_to_view[r][c];
            evaluate.clip_to_lens_clip[r][c] = frame.camera.clip_to_lens_clip[r][c];
            evaluate.clip_to_prev_clip[r][c] = frame.camera.clip_to_prev_clip[r][c];
            evaluate.prev_clip_to_clip[r][c] = frame.camera.prev_clip_to_clip[r][c];
        }
    }
    evaluate.jitter_x = frame.camera.jitter[0];
    evaluate.jitter_y = frame.camera.jitter[1];
    evaluate.mvec_scale_x = frame.camera.mvec_scale[0];
    evaluate.mvec_scale_y = frame.camera.mvec_scale[1];
    evaluate.camera_pinhole_offset_x = frame.camera.pinhole_offset[0];
    evaluate.camera_pinhole_offset_y = frame.camera.pinhole_offset[1];
    for (int i = 0; i < 3; ++i) {
        evaluate.camera_pos[i] = frame.camera.pos[i];
        evaluate.camera_up[i] = frame.camera.up[i];
        evaluate.camera_right[i] = frame.camera.right[i];
        evaluate.camera_fwd[i] = frame.camera.fwd[i];
    }
    evaluate.camera_near = frame.camera.near_plane;
    evaluate.camera_far = frame.camera.far_plane;
    evaluate.camera_fov = frame.camera.fov;
    evaluate.camera_aspect_ratio = frame.camera.aspect_ratio;
    evaluate.hdr = frame.camera.hdr ? 1 : 0;
    evaluate.depth_inverted = frame.camera.depth_inverted ? 1 : 0;
    evaluate.camera_motion_included = frame.camera.camera_motion_included ? 1 : 0;
    evaluate.reset = frame.reset ? 1 : 0;
    evaluate.frame_count = frame.frame_count;
    evaluate.frame_index = frame.frame_index;
    evaluate.not_rendering_game_frames = frame.not_rendering_game_frames ? 1u : 0u;
    evaluate.backbuffer_frame_id = frame.backbuffer_frame_id;
    return impl->api->EvaluateFrameGen(command, &evaluate) != 0;
}

void Dlss::ReleaseFrameGen() {
    impl->frame_gen.reset();
    impl->frame_gen_requested.reset();
    if (impl->api) {
        impl->api->ReleaseFrameGen();
    }
}

void Dlss::Shutdown() {
    impl->available = false;
    impl->frame_gen_available = false;
    impl->feature.reset();
    impl->frame_gen.reset();
    impl->frame_gen_requested.reset();
    if (impl->api && impl->initialized) {
        impl->api->Shutdown();
        impl->initialized = false;
    }
}

#else

struct Dlss::Impl {};
Dlss::Dlss() = default;
Dlss::~Dlss() = default;
Dlss* Dlss::Get() {
    return nullptr;
}
void Dlss::AppendInstanceExtensions(std::vector<const char*>&) {}
void Dlss::AppendDeviceExtensions(vk::Instance, vk::PhysicalDevice, std::vector<const char*>&) {}
void Dlss::Initialize(vk::Instance, vk::PhysicalDevice, vk::Device) {}
void Dlss::Shutdown() {}
bool Dlss::Available() const {
    return false;
}
std::string Dlss::Problem() const {
    return {};
}
bool Dlss::IsDlss45() const {
    return false;
}
std::string Dlss::LibraryVersion() const {
    return {};
}
bool Dlss::HasFeature(const FeatureDesc&) const {
    return false;
}
bool Dlss::CreateFeature(vk::CommandBuffer, const FeatureDesc&) {
    return false;
}
bool Dlss::Evaluate(vk::CommandBuffer, const Frame&) {
    return false;
}
void Dlss::ReleaseFeature() {}
bool Dlss::FrameGenAvailable() const {
    return false;
}
std::string Dlss::FrameGenProblem() const {
    return "DLSS is not available on this platform";
}
int Dlss::FrameGenMaxFrames() const {
    return 0;
}
bool Dlss::HasFrameGen(const FrameGenDesc&) const {
    return false;
}
bool Dlss::CreateFrameGen(vk::CommandBuffer, const FrameGenDesc&) {
    return false;
}
bool Dlss::EvaluateFrameGen(vk::CommandBuffer, const FrameGenFrame&) {
    return false;
}
void Dlss::ReleaseFrameGen() {}

#endif

} // namespace Vulkan
