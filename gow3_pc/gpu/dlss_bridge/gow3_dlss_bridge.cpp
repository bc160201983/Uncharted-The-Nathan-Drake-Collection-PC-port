// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), gow3 contributors
// SPDX-License-Identifier: MIT
//
// gow3_dlss.dll: the only part of the project that uses the NVIDIA DLSS (NGX) SDK. Built with
// MSVC (the SDK's libraries are MSVC only); the port loads it at run time.
// Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR (dlss_bridge).

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "gow3_dlss_bridge.h" // Vulkan first: the NGX headers expect its types

#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_helpers_dlssg_vk.h>

namespace {

constexpr char ProjectId[] = "42359704-c9f3-4806-9fb5-d469000fdb8a";
constexpr char EngineVersion[] = "gow3-windows";

struct State {
    Gow3DlssLogFn log{};
    std::wstring dll_directory;
    std::wstring data_directory;
    const wchar_t* dll_path{};
    NVSDK_NGX_FeatureCommonInfo common{};
    NVSDK_NGX_FeatureDiscoveryInfo discovery{};
    NVSDK_NGX_FeatureDiscoveryInfo discovery_fg{};
    NVSDK_NGX_Parameter* capabilities{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    NVSDK_NGX_Parameter* fg_parameters{};
    NVSDK_NGX_Handle* fg_feature{};
    std::vector<VkExtensionProperties> instance_extensions;
    std::vector<VkExtensionProperties> device_extensions;
    bool fg_dll{};
    bool fg_device_ready{};
    bool fg_available{};
    bool fg_ui_recomposition{};
    int fg_max_frames{1};
    uint32_t fg_created_frames{1};
    Gow3DlssFeature feature_desc{};
    VkDevice device{};
    bool configured{};
    bool initialized{};
} state;

template <typename... Args>
void Log(int warning, const char* format, Args... args) {
    if (!state.log)
        return;
    std::array<char, 1024> text{};
    std::snprintf(text.data(), text.size(), format, args...);
    state.log(warning, text.data());
}

bool Check(const char* operation, NVSDK_NGX_Result result) {
    if (NVSDK_NGX_FAILED(result)) {
        Log(1, "%s failed: 0x%08x", operation, static_cast<unsigned>(result));
        return false;
    }
    return true;
}

bool HasDll(const wchar_t* name) {
    std::wstring path = state.dll_directory;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path += L'\\';
    }
    path += name;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

void AppendExtensions(std::vector<VkExtensionProperties>& out, const VkExtensionProperties* required,
                      uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto& extension = required[i];
        const auto existing = std::find_if(out.begin(), out.end(), [&](const auto& current) {
            return std::string_view(current.extensionName) == extension.extensionName;
        });
        if (existing == out.end()) {
            out.push_back(extension);
        }
    }
}

void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    Log(0, "NGX: %s", message ? message : "");
}

int32_t Configure(const wchar_t* dll_directory, const wchar_t* data_directory, Gow3DlssLogFn log) {
    state.log = log;
    state.dll_directory = dll_directory ? dll_directory : L".";
    state.data_directory = data_directory ? data_directory : L".";
    state.dll_path = state.dll_directory.c_str();
    state.common.PathListInfo = {&state.dll_path, 1};
    state.common.LoggingInfo = {NgxLog, NVSDK_NGX_LOGGING_LEVEL_OFF, false};
    state.discovery.SDKVersion = NVSDK_NGX_Version_API;
    state.discovery.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    state.discovery.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    state.discovery.Identifier.v.ProjectDesc = {ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                EngineVersion};
    state.discovery.ApplicationDataPath = state.data_directory.c_str();
    state.discovery.FeatureInfo = &state.common;
    state.discovery_fg = state.discovery;
    state.discovery_fg.FeatureID = NVSDK_NGX_Feature_FrameGeneration;
    state.fg_dll = HasDll(L"nvngx_dlssg.dll");
    state.configured = true;
    return 1;
}

int32_t InstanceExtensions(uint32_t* count, const VkExtensionProperties** extensions) {
    if (!state.configured || !count || !extensions)
        return 0;
    state.instance_extensions.clear();
    VkExtensionProperties* required{};
    uint32_t required_count{};
    if (!Check("Instance extension query",
               NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&state.discovery,
                                                                       &required_count, &required)))
        return 0;
    AppendExtensions(state.instance_extensions, required, required_count);
    if (state.fg_dll) {
        required = nullptr;
        required_count = 0;
        if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(
                &state.discovery_fg, &required_count, &required))) {
            AppendExtensions(state.instance_extensions, required, required_count);
        } else {
            Log(1, "DLSS Frame Generation instance extension query failed");
        }
    }
    *count = uint32_t(state.instance_extensions.size());
    *extensions = state.instance_extensions.data();
    return 1;
}

int32_t DeviceExtensions(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                         const VkExtensionProperties** extensions) {
    if (!state.configured || !count || !extensions)
        return 0;
    NVSDK_NGX_FeatureRequirement support{};
    if (!Check("Feature requirement query",
               NVSDK_NGX_VULKAN_GetFeatureRequirements(instance, physical, &state.discovery,
                                                       &support)))
        return 0;
    if (support.FeatureSupported != NVSDK_NGX_FeatureSupportResult_Supported) {
        Log(1, "DLSS is not supported on this GPU or driver (code 0x%x)",
            static_cast<unsigned>(support.FeatureSupported));
        return 0;
    }
    state.device_extensions.clear();
    VkExtensionProperties* required{};
    uint32_t required_count{};
    if (!Check("Device extension query",
               NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(
                   instance, physical, &state.discovery, &required_count, &required)))
        return 0;
    AppendExtensions(state.device_extensions, required, required_count);
    state.fg_device_ready = false;
    if (state.fg_dll) {
        NVSDK_NGX_FeatureRequirement fg_support{};
        if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureRequirements(
                instance, physical, &state.discovery_fg, &fg_support)) &&
            fg_support.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported) {
            required = nullptr;
            required_count = 0;
            if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(
                    instance, physical, &state.discovery_fg, &required_count, &required))) {
                AppendExtensions(state.device_extensions, required, required_count);
                state.fg_device_ready = true;
            } else {
                Log(1, "DLSS Frame Generation device extension query failed");
            }
        } else {
            Log(1, "DLSS Frame Generation is not supported on this GPU or driver (code 0x%x)",
                static_cast<unsigned>(fg_support.FeatureSupported));
        }
    }
    *count = uint32_t(state.device_extensions.size());
    *extensions = state.device_extensions.data();
    return 1;
}

int32_t Initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                   PFN_vkGetInstanceProcAddr get_instance_proc,
                   PFN_vkGetDeviceProcAddr get_device_proc) {
    if (!state.configured || state.initialized)
        return 0;
    if (!Check("NGX initialization",
               NVSDK_NGX_VULKAN_Init_with_ProjectID(
                   ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, EngineVersion,
                   state.data_directory.c_str(), instance, physical, device, get_instance_proc,
                   get_device_proc, &state.common)))
        return 0;
    state.initialized = true;
    state.device = device;
    if (!Check("Capability query", NVSDK_NGX_VULKAN_GetCapabilityParameters(&state.capabilities)))
        return 0;
    int available{}, needs_driver{};
    NVSDK_NGX_Parameter_GetI(state.capabilities, NVSDK_NGX_Parameter_SuperSampling_Available,
                             &available);
    NVSDK_NGX_Parameter_GetI(state.capabilities,
                             NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver);
    if (needs_driver) {
        Log(1, "DLSS needs a newer NVIDIA driver");
        return 0;
    }
    if (!available) {
        Log(1, "DLSS Super Resolution is not available on this system");
        return 0;
    }
    state.fg_available = false;
    if (state.fg_dll && state.fg_device_ready) {
        int fg_available{}, fg_needs_driver{};
        NVSDK_NGX_Parameter_GetI(state.capabilities, NVSDK_NGX_Parameter_FrameGeneration_Available,
                                 &fg_available);
        NVSDK_NGX_Parameter_GetI(state.capabilities,
                                 NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver,
                                 &fg_needs_driver);
        if (fg_needs_driver) {
            Log(1, "DLSS Frame Generation needs a newer NVIDIA driver");
        } else if (fg_available) {
            state.fg_available = true;
            unsigned int max_frames = 1;
            if (NVSDK_NGX_Parameter_GetUI(state.capabilities,
                                          NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax,
                                          &max_frames) != NVSDK_NGX_Result_Success) {
                int legacy_max = 1;
                if (NVSDK_NGX_Parameter_GetI(state.capabilities,
                                              NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax,
                                              &legacy_max) == NVSDK_NGX_Result_Success) {
                    max_frames = legacy_max > 0 ? unsigned(legacy_max) : 1u;
                }
            }
            // MultiFrameCountMax is the generated-frame count (5 = 6x on the current RTX 50
            // runtime). The presenter's 7 generated-frame slots and the 8x setting are the cap.
            state.fg_max_frames = std::clamp(int(max_frames), 1, 7);
            Log(0, "DLSS Frame Generation is available (%dx max)", state.fg_max_frames + 1);
        } else {
            Log(1, "DLSS Frame Generation is not available on this GPU");
        }
    }
    return 1;
}

void ReleaseFeature() {
    if (state.feature) {
        NVSDK_NGX_VULKAN_ReleaseFeature(state.feature);
        state.feature = nullptr;
    }
    if (state.parameters) {
        NVSDK_NGX_VULKAN_DestroyParameters(state.parameters);
        state.parameters = nullptr;
    }
}

void ReleaseFrameGen() {
    state.fg_created_frames = 1;
    state.fg_ui_recomposition = false;
    if (state.fg_feature) {
        NVSDK_NGX_VULKAN_ReleaseFeature(state.fg_feature);
        state.fg_feature = nullptr;
    }
    if (state.fg_parameters) {
        NVSDK_NGX_VULKAN_DestroyParameters(state.fg_parameters);
        state.fg_parameters = nullptr;
    }
}

int32_t CreateFeature(VkCommandBuffer command, const Gow3DlssFeature* desc) {
    if (!state.initialized || !state.capabilities || !desc)
        return 0;
    ReleaseFeature();
    if (!Check("Parameter allocation", NVSDK_NGX_VULKAN_AllocateParameters(&state.parameters)))
        return 0;
    for (const char* key : {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
                            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality})
        NVSDK_NGX_Parameter_SetUI(state.parameters, key, desc->preset);
    static constexpr std::array qualities{
        NVSDK_NGX_PerfQuality_Value_DLAA, NVSDK_NGX_PerfQuality_Value_MaxQuality,
        NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf,
        NVSDK_NGX_PerfQuality_Value_UltraPerformance};
    NVSDK_NGX_DLSS_Create_Params settings{};
    settings.Feature.InWidth = desc->input_width;
    settings.Feature.InHeight = desc->input_height;
    settings.Feature.InTargetWidth = desc->output_width;
    settings.Feature.InTargetHeight = desc->output_height;
    settings.Feature.InPerfQualityValue = qualities[std::clamp(desc->quality, 0, 4)];
    settings.InFeatureCreateFlags =
        NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
        (desc->depth_inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0) |
        (desc->hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure
                   : 0);
    const auto result = NGX_VULKAN_CREATE_DLSS_EXT1(state.device, command, 1, 1, &state.feature,
                                                   state.parameters, &settings);
    if (!Check("DLSS feature creation", result) || !state.feature) {
        state.feature = nullptr;
        return 0;
    }
    state.feature_desc = *desc;
    Log(0, "DLSS %ux%u -> %ux%u, quality %d, preset %u%s", desc->input_width, desc->input_height,
        desc->output_width, desc->output_height, desc->quality, desc->preset,
        desc->hdr ? ", HDR input" : "");
    return 1;
}

NVSDK_NGX_Resource_VK Wrap(const Gow3DlssImage& image, bool writable) {
    return NVSDK_NGX_Create_ImageView_Resource_VK(image.view, image.image, image.range,
                                                  image.format, image.width, image.height,
                                                  writable);
}

int32_t Evaluate(VkCommandBuffer command, const Gow3DlssEvaluate* evaluate) {
    if (!state.feature || !state.parameters || !evaluate)
        return 0;
    auto color = Wrap(evaluate->color, false);
    auto depth = Wrap(evaluate->depth, false);
    auto motion = Wrap(evaluate->motion, false);
    auto output = Wrap(evaluate->output, true);
    NVSDK_NGX_VK_DLSS_Eval_Params parameters{};
    parameters.Feature.pInColor = &color;
    parameters.Feature.pInOutput = &output;
    parameters.Feature.InSharpness = evaluate->sharpness;
    parameters.pInDepth = &depth;
    parameters.pInMotionVectors = &motion;
    parameters.InRenderSubrectDimensions = {state.feature_desc.input_width,
                                            state.feature_desc.input_height};
    parameters.InJitterOffsetX = evaluate->jitter_x;
    parameters.InJitterOffsetY = evaluate->jitter_y;
    parameters.InReset = evaluate->reset;
    parameters.InMVScaleX = parameters.InMVScaleY = 1.0f;
    parameters.InPreExposure = parameters.InExposureScale = 1.0f;
    parameters.InFrameTimeDeltaInMsec = evaluate->frame_ms;
    return Check("DLSS evaluation", NGX_VULKAN_EVALUATE_DLSS_EXT(command, state.feature,
                                                                state.parameters, &parameters))
               ? 1
               : 0;
}

int32_t FrameGenAvailable() {
    return state.initialized && state.fg_available ? 1 : 0;
}

int32_t FrameGenMaxFrames() {
    return state.initialized && state.fg_available ? state.fg_max_frames : 0;
}

int32_t CreateFrameGen(VkCommandBuffer command, const Gow3DlssgFeature* desc) {
    if (!state.initialized || !state.capabilities || !state.fg_available || !desc ||
        !desc->width || !desc->height || !desc->render_width || !desc->render_height)
        return 0;
    ReleaseFrameGen();
    if (!Check("Frame Generation parameter allocation",
               NVSDK_NGX_VULKAN_AllocateParameters(&state.fg_parameters)))
        return 0;
    NVSDK_NGX_DLSSG_Create_Params settings{};
    settings.Width = desc->width;
    settings.Height = desc->height;
    settings.NativeBackbufferFormat = static_cast<unsigned int>(desc->format);
    settings.RenderWidth = desc->render_width;
    settings.RenderHeight = desc->render_height;
    settings.DynamicResolutionScaling = false;
    // NGX_VK_CREATE_DLSSG only forwards the generic Width/Height keys. Current runtimes
    // prefer the DLSSG-specific pair (and flag the generic ones as deprecated), so set both.
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_Width, desc->width);
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_Height,
                              desc->height);
    const uint32_t multi_frame_count = std::clamp<uint32_t>(
        desc->multi_frame_count ? desc->multi_frame_count : 1u, 1u,
        static_cast<uint32_t>(std::max(state.fg_max_frames, 1)));
    // This is an input parameter; NGX reads it from the create parameter map as well as the
    // per-evaluate options. Without it a 3x/4x feature is created as 2x (generated frames can
    // duplicate/hold the real frame).
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount,
                              multi_frame_count);
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_InternalWidth,
                              desc->render_width);
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_InternalHeight,
                              desc->render_height);
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
    // User Interface Recomposition (DLSS 4+ runtimes): created with the HUDless + UIAlpha
    // resources provided on every evaluation (the presenter only enables UIR with both valid).
    const bool ui_recomposition = desc->ui_recomposition != 0;
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters,
                              NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled,
                              ui_recomposition ? 1u : 0u);
    uint32_t always_provided = NVSDK_NGX_DLSSG_ResourceFlags_Backbuffer |
                               NVSDK_NGX_DLSSG_ResourceFlags_MVecs |
                               NVSDK_NGX_DLSSG_ResourceFlags_Depth |
                               NVSDK_NGX_DLSSG_ResourceFlags_OutputInterpolated;
    uint32_t never_provided = NVSDK_NGX_DLSSG_ResourceFlags_BidirectionalDistortionField |
                              NVSDK_NGX_DLSSG_ResourceFlags_OutputReal |
                              NVSDK_NGX_DLSSG_ResourceFlags_OutputDisableInterpolation;
    if (ui_recomposition) {
        // HUDless and UIAlpha are passed on every evaluation; the four-channel UI layer is not
        // used (UIAlpha alone is a valid choice: backbuffer = UI + (1 - alpha) * HUDless).
        always_provided |= NVSDK_NGX_DLSSG_ResourceFlags_HUDLess |
                           NVSDK_NGX_DLSSG_ResourceFlags_UIAlpha;
        never_provided |= NVSDK_NGX_DLSSG_ResourceFlags_UI;
    } else {
        never_provided |= NVSDK_NGX_DLSSG_ResourceFlags_HUDLess |
                          NVSDK_NGX_DLSSG_ResourceFlags_UI |
                          NVSDK_NGX_DLSSG_ResourceFlags_UIAlpha;
    }
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters,
                              NVSDK_NGX_DLSSG_Parameter_ResourceAlwaysProvided_Flags,
                              always_provided);
    NVSDK_NGX_Parameter_SetUI(state.fg_parameters,
                              NVSDK_NGX_DLSSG_Parameter_ResourceNeverProvided_Flags,
                              never_provided);
    const auto result = NGX_VK_CREATE_DLSSG(command, 1, 1, &state.fg_feature, state.fg_parameters,
                                            &settings);
    if (!Check("DLSS Frame Generation feature creation", result) || !state.fg_feature) {
        state.fg_feature = nullptr;
        ReleaseFrameGen();
        return 0;
    }
    state.fg_created_frames = multi_frame_count;
    state.fg_ui_recomposition = ui_recomposition;
    Log(0, "DLSS Frame Generation %ux%u from %ux%u, format %d, %ux total", desc->width,
        desc->height, desc->render_width, desc->render_height, static_cast<int>(desc->format),
        multi_frame_count + 1);
    return 1;
}

int32_t EvaluateFrameGen(VkCommandBuffer command, const Gow3DlssgEvaluate* evaluate) {
    if (!state.fg_feature || !state.fg_parameters || !evaluate)
        return 0;
    auto backbuffer = Wrap(evaluate->color, false);
    auto depth = Wrap(evaluate->depth, false);
    auto motion = Wrap(evaluate->motion, false);
    auto output = Wrap(evaluate->output, true);
    // UIR resources: only passed when the feature was created with User Interface Recomposition.
    // NGX expects both the HUDless backbuffer and one of UI/UIAlpha on every evaluation in UIR
    // mode; evaluate without them (and report the failure) rather than silently mixing modes.
    const bool has_hudless = evaluate->hudless.image && evaluate->hudless.view;
    const bool has_ui = evaluate->ui.image && evaluate->ui.view;
    const bool has_ui_alpha = evaluate->ui_alpha.image && evaluate->ui_alpha.view;
    if (state.fg_ui_recomposition && (!has_hudless || (!has_ui && !has_ui_alpha))) {
        Log(1, "DLSS Frame Generation: User Interface Recomposition needs HUDless and UI/UIAlpha");
        return 0;
    }
    std::optional<NVSDK_NGX_Resource_VK> hudless;
    std::optional<NVSDK_NGX_Resource_VK> ui;
    std::optional<NVSDK_NGX_Resource_VK> ui_alpha;
    if (state.fg_ui_recomposition) {
        hudless = Wrap(evaluate->hudless, false);
        if (has_ui) {
            ui = Wrap(evaluate->ui, false);
        }
        if (has_ui_alpha) {
            ui_alpha = Wrap(evaluate->ui_alpha, false);
        }
    }
    NVSDK_NGX_VK_DLSSG_Eval_Params parameters{};
    parameters.pBackbuffer = &backbuffer;
    parameters.pDepth = &depth;
    parameters.pMVecs = &motion;
    parameters.pOutputInterpFrame = &output;
    parameters.pHudless = hudless ? &*hudless : nullptr;
    parameters.pUI = ui ? &*ui : nullptr;
    parameters.pUIAlpha = ui_alpha ? &*ui_alpha : nullptr;
    NVSDK_NGX_DLSSG_Opt_Eval_Params options{};
    const uint32_t created_frames = std::max(state.fg_created_frames, 1u);
    options.multiFrameCount = std::clamp(evaluate->frame_count ? evaluate->frame_count : 1u, 1u,
                                         std::min(created_frames, unsigned(state.fg_max_frames)));
    options.multiFrameIndex = std::clamp(evaluate->frame_index ? evaluate->frame_index : 1u, 1u,
                                         options.multiFrameCount);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            options.cameraViewToClip[r][c] = evaluate->camera_view_to_clip[r][c];
            options.clipToCameraView[r][c] = evaluate->clip_to_camera_view[r][c];
            options.clipToLensClip[r][c] = evaluate->clip_to_lens_clip[r][c];
            options.clipToPrevClip[r][c] = evaluate->clip_to_prev_clip[r][c];
            options.prevClipToClip[r][c] = evaluate->prev_clip_to_clip[r][c];
        }
    }
    options.jitterOffset[0] = evaluate->jitter_x;
    options.jitterOffset[1] = evaluate->jitter_y;
    options.mvecScale[0] = evaluate->mvec_scale_x;
    options.mvecScale[1] = evaluate->mvec_scale_y;
    options.cameraPinholeOffset[0] = evaluate->camera_pinhole_offset_x;
    options.cameraPinholeOffset[1] = evaluate->camera_pinhole_offset_y;
    for (int i = 0; i < 3; ++i) {
        options.cameraPos[i] = evaluate->camera_pos[i];
        options.cameraUp[i] = evaluate->camera_up[i];
        options.cameraRight[i] = evaluate->camera_right[i];
        options.cameraFwd[i] = evaluate->camera_fwd[i];
    }
    options.cameraNear = evaluate->camera_near;
    options.cameraFar = evaluate->camera_far;
    options.cameraFOV = evaluate->camera_fov;
    options.cameraAspectRatio = evaluate->camera_aspect_ratio;
    options.colorBuffersHDR = evaluate->hdr != 0;
    options.depthInverted = evaluate->depth_inverted != 0;
    options.cameraMotionIncluded = evaluate->camera_motion_included != 0;
    // Reset is only meaningful for the first intermediate frame of a pair; the SDK ignores it
    // for later indices (and passing it on every inner frame can break MFG history).
    options.reset = evaluate->reset != 0 && options.multiFrameIndex == 1;
    options.notRenderingGameFrames = evaluate->not_rendering_game_frames != 0;
    // 0 is a valid static-pixel motion vector; mark invalid pixels with a real sentinel so
    // DLSS-G can distinguish them instead of trusting zero as optical-flow input.
    options.motionVectorsInvalidValue = std::numeric_limits<float>::max();
    options.motionVectorsDilated = false;
    options.menuDetectionEnabled = false;
    NVSDK_NGX_Parameter_SetULL(state.fg_parameters, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID,
                               evaluate->backbuffer_frame_id);
    return Check("DLSS Frame Generation evaluation",
                 NGX_VK_EVALUATE_DLSSG(command, state.fg_feature, state.fg_parameters, &parameters,
                                       &options))
               ? 1
               : 0;
}

void Shutdown() {
    ReleaseFeature();
    ReleaseFrameGen();
    if (state.capabilities) {
        NVSDK_NGX_VULKAN_DestroyParameters(state.capabilities);
        state.capabilities = nullptr;
    }
    if (state.initialized) {
        NVSDK_NGX_VULKAN_Shutdown1(state.device);
        state.initialized = false;
        state.device = VK_NULL_HANDLE;
    }
}

const Gow3DlssApi api{GOW3_DLSS_BRIDGE_ABI, Configure,      InstanceExtensions, DeviceExtensions,
                    Initialize,             CreateFeature,  Evaluate,           ReleaseFeature,
    Shutdown,               FrameGenAvailable, FrameGenMaxFrames,
    CreateFrameGen,         EvaluateFrameGen,  ReleaseFrameGen};

} // namespace

extern "C" __declspec(dllexport) const Gow3DlssApi* Gow3DlssGetApi() {
    return &api;
}
