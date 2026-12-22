// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), gow3 contributors
// SPDX-License-Identifier: MIT
//
// C interface between gow3 and gow3_dlss.dll. The port contains no NVIDIA code: it loads the
// bridge at run time when it is present (next to gow3-probe.exe, with nvngx_dlss.dll) and keeps
// its other upscalers when it is absent. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR.

#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GOW3_DLSS_BRIDGE_ABI 5

typedef void (*Gow3DlssLogFn)(int warning, const char* message);

typedef struct Gow3DlssImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width;
    uint32_t height;
} Gow3DlssImage;

typedef struct Gow3DlssFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality; // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;
    uint32_t preset; // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = driver default
    int32_t hdr;     // 1: linear HDR colour with automatic exposure, 0: tonemapped colour
} Gow3DlssFeature;

typedef struct Gow3DlssEvaluate {
    Gow3DlssImage color;  // sampled
    Gow3DlssImage depth;  // sampled, hardware depth
    Gow3DlssImage motion; // sampled, render-resolution pixels, current to previous
    Gow3DlssImage output; // storage, general layout
    float jitter_x;
    float jitter_y;
    int32_t reset;
    float frame_ms;
    float sharpness; // 0..1; 0 leaves the output unsharpened
} Gow3DlssEvaluate;

typedef struct Gow3DlssgFeature {
    uint32_t width;         // output/backbuffer width
    uint32_t height;        // output/backbuffer height
    uint32_t render_width;  // scene/depth/motion vector width
    uint32_t render_height; // scene/depth/motion vector height
    VkFormat format;        // display-ready color format (SDR 8-bit or HDR10 10-bit)
    uint32_t multi_frame_count; // generated frames per rendered frame: N+1 x, e.g. 1=2x, 5=6x
    // 1: enable DLSS-G User Interface Recomposition (HUDless + UI/UIAlpha supplied per evaluate).
    int32_t ui_recomposition;
} Gow3DlssgFeature;

typedef struct Gow3DlssgEvaluate {
    Gow3DlssImage color;  // final display-ready backbuffer, sampled
    Gow3DlssImage depth;  // depth at render_width x render_height, sampled
    Gow3DlssImage motion; // motion vectors at render_width x render_height, sampled
    Gow3DlssImage output; // interpolated display-ready frame, storage
    float camera_view_to_clip[4][4];
    float clip_to_camera_view[4][4];
    float clip_to_lens_clip[4][4];
    float clip_to_prev_clip[4][4];
    float prev_clip_to_clip[4][4];
    float jitter_x, jitter_y;
    float mvec_scale_x, mvec_scale_y;
    float camera_pinhole_offset_x, camera_pinhole_offset_y;
    float camera_pos[3];
    float camera_up[3];
    float camera_right[3];
    float camera_fwd[3];
    float camera_near;
    float camera_far;
    float camera_fov;
    float camera_aspect_ratio;
    int32_t hdr;
    int32_t depth_inverted;
    int32_t camera_motion_included;
    int32_t reset;
    uint32_t frame_count;    // generated frames for this rendered frame: 1=2x, 2=3x, 3=4x
    uint32_t frame_index;    // 1..frame_count
    uint32_t not_rendering_game_frames;
    uint64_t backbuffer_frame_id;
    // gow3 ABI 5: optional User Interface Recomposition resources (zero image = absent).
    // `hudless`: scene colour before any UI/HUD, same format/size as `color`.
    // `ui`: four-channel premultiplied UI colour + opacity, or
    // `ui_alpha`: single-channel UI opacity (R8/R16 normalized), same size as `color`.
    // One of `ui`/`ui_alpha` is required together with `hudless` when UIR is enabled.
    Gow3DlssImage hudless;
    Gow3DlssImage ui;
    Gow3DlssImage ui_alpha;
} Gow3DlssgEvaluate;

typedef struct Gow3DlssApi {
    uint32_t abi;
    // UTF-16 paths: the directory with nvngx_dlss.dll, and a writable data directory.
    int32_t (*Configure)(const wchar_t* dll_directory, const wchar_t* data_directory,
                         Gow3DlssLogFn log);
    // Vulkan extensions NGX needs. The arrays stay valid until Shutdown.
    int32_t (*InstanceExtensions)(uint32_t* count, const VkExtensionProperties** extensions);
    int32_t (*DeviceExtensions)(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                                const VkExtensionProperties** extensions);
    int32_t (*Initialize)(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr get_instance_proc,
                          PFN_vkGetDeviceProcAddr get_device_proc);
    int32_t (*CreateFeature)(VkCommandBuffer command, const Gow3DlssFeature* feature);
    int32_t (*Evaluate)(VkCommandBuffer command, const Gow3DlssEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*ReleaseFeature)(void);
    void (*Shutdown)(void);
    // DLSS Frame Generation (nvngx_dlssg.dll, RTX 40/50). The caller must wait for the GPU
    // before releasing or recreating the feature.
    int32_t (*FrameGenAvailable)(void);
    // Maximum generated frames per rendered frame (1 for 2x, 5 for 6x; 0 when unavailable).
    int32_t (*FrameGenMaxFrames)(void);
    int32_t (*CreateFrameGen)(VkCommandBuffer command, const Gow3DlssgFeature* feature);
    int32_t (*EvaluateFrameGen)(VkCommandBuffer command, const Gow3DlssgEvaluate* evaluate);
    void (*ReleaseFrameGen)(void);
} Gow3DlssApi;

typedef const Gow3DlssApi* (*Gow3DlssGetApiFn)(void);

#ifdef __cplusplus
}
#endif
