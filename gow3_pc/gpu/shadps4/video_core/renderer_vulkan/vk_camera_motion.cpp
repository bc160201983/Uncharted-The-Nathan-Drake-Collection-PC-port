// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "shader_recompiler/runtime_info.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gow3_toggles.h"

#include "video_core/host_shaders/camera_motion_comp.h"
#include "video_core/host_shaders/camera_motion_debug_comp.h"
#include "video_core/renderer_vulkan/frame_gen_math.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_object_motion.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

struct PushConstants {
    std::array<float, 12> reproject;
    std::array<float, 4> proj;
    std::array<float, 4> prev_proj;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    std::array<float, 2> previous_jitter;
    u32 mode;
};

/// a * b for 3x4 affine matrices (rows [R | t]).
std::array<float, 12> Multiply(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    std::array<float, 12> out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float v = c == 3 ? a[r * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = v;
        }
    }
    return out;
}

using Mat4 = std::array<std::array<float, 4>, 4>;

Mat4 Multiply4(const Mat4& a, const Mat4& b) {
    Mat4 out{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            for (int k = 0; k < 4; ++k) {
                out[r][c] += a[r][k] * b[k][c];
            }
        }
    }
    return out;
}

Mat4 From3x4(const std::array<float, 12>& m) {
    return {{{m[0], m[1], m[2], m[3]},
             {m[4], m[5], m[6], m[7]},
             {m[8], m[9], m[10], m[11]},
             {0.0f, 0.0f, 0.0f, 1.0f}}};
}

Mat4 Projection(const std::array<float, 4>& proj) {
    return {{{proj[0], 0.0f, 0.0f, 0.0f},
             {0.0f, proj[1], 0.0f, 0.0f},
             {0.0f, 0.0f, proj[2], proj[3]},
             {0.0f, 0.0f, 1.0f, 0.0f}}};
}

Mat4 Identity4() {
    return {{{1.0f, 0.0f, 0.0f, 0.0f},
             {0.0f, 1.0f, 0.0f, 0.0f},
             {0.0f, 0.0f, 1.0f, 0.0f},
             {0.0f, 0.0f, 0.0f, 1.0f}}};
}

bool Inverse4(const Mat4& in, Mat4& out) {
    std::array<std::array<double, 8>, 4> a{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = in[r][c];
        }
        a[r][r + 4] = 1.0;
    }
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::abs(a[r][col]) > std::abs(a[pivot][col])) {
                pivot = r;
            }
        }
        if (std::abs(a[pivot][col]) < 1e-12) {
            return false;
        }
        std::swap(a[pivot], a[col]);
        const double d = a[col][col];
        for (int c = 0; c < 8; ++c) {
            a[col][c] /= d;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) {
                continue;
            }
            const double f = a[r][col];
            if (f == 0.0) {
                continue;
            }
            for (int c = 0; c < 8; ++c) {
                a[r][c] -= f * a[col][c];
            }
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r][c] = float(a[r][c + 4]);
        }
    }
    return true;
}

} // namespace

CameraMotion::CameraMotion(const Instance& instance_, Scheduler& scheduler_,
                           VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_}, runtime{runtime_} {
    const char* env = std::getenv("GOW3_DEBUG_MOTION");
    debug_overlay = env && env[0] == '1';
    const char* upscaler = std::getenv("GOW3_UPSCALER");
    // The upscaler can be switched on from the menu at any time: the camera is always tracked
    // unless GOW3_UPSCALER=none.
    for_upscaler = !(upscaler && std::strcmp(upscaler, "none") == 0);
    for (const char* list = std::getenv("GOW3_VELOCITY_PS"); list && *list;) {
        char* end = nullptr;
        const u64 hash = std::strtoull(list, &end, 16);
        if (end == list) {
            break;
        }
        velocity_shaders.push_back(u64(u32(hash)));
        list = *end == ',' ? end + 1 : end;
    }
    velocity_mode = for_upscaler && !velocity_shaders.empty();
    if (const char* size = std::getenv("GOW3_SCENE_SIZE")) {
        u32 w = 0, h = 0;
        if (std::sscanf(size, "%ux%u", &w, &h) == 2 && w && h) {
            scene_width = w;
            scene_height = h;
        }
    }
    if (velocity_mode) {
        std::printf("Camera motion: from the game's velocity pass (%zu shaders), scene %ux%u\n",
                    velocity_shaders.size(), scene_width, scene_height);
        // Characters' own motion (skinning, animation) from their vertices: GOW3_CHARACTER_MOTION=0
        // leaves them the camera's motion.
        const char* characters = std::getenv("GOW3_CHARACTER_MOTION");
        Shader::MotionVectors::stencil_gate = !(characters && characters[0] == '0');
        std::printf("Camera motion: character motion vectors %s\n",
                    Shader::MotionVectors::stencil_gate ? "on" : "off (GOW3_CHARACTER_MOTION=0)");
    }
    const auto device = instance.GetDevice();
    if (for_upscaler) {
        const std::array<vk::DescriptorSetLayoutBinding, 3> motion_bindings = {{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        motion_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(motion_bindings.size()),
            .pBindings = motion_bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = sizeof(PushConstants)};
        motion_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*motion_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto motion_module = CompileSPV(CAMERA_MOTION_COMP, device);
        motion_pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = motion_module,
                              .pName = "main"},
                    .layout = *motion_pipeline_layout,
                }));
        device.destroyShaderModule(motion_module);
    }
    if (!debug_overlay) {
        return;
    }
    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings = {{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 2,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 3,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PushConstants),
    };
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(CAMERA_MOTION_DEBUG_COMP, device);
    overlay_pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
    for (auto& frame : frames) {
        frame = std::make_unique<VideoCore::Buffer>(instance, 0, 3840ull * 2160 * 4,
                                                    VideoCore::MemoryType::DeviceLocal);
        if (!frame->IsValid()) {
            // The debug overlay is optional: disable it instead of keeping an invalid buffer.
            for (auto& f : frames) {
                f.reset();
            }
            debug_overlay = false;
            std::printf("GPU: camera motion debug overlay disabled (buffer allocation failed)\n");
            return;
        }
    }
    std::printf("GPU: camera motion debug overlay on\n");
}

CameraMotion::~CameraMotion() = default;

float CameraMotion::VerticalFov() const noexcept {
    if (velocity_mode && velocity_camera.valid && velocity_camera.uv_to_view[1] != 0.0f) {
        // gow3: view y = z (b v + d) over v in 0..1: tan(fov / 2) = |b| / 2.
        return 2.0f * std::atan(0.5f * std::abs(velocity_camera.uv_to_view[1]));
    }
    if (current.proj[1] == 0.0f) {
        return 1.0f; // no camera constants (velocity mode): a typical 57 degrees
    }
    return 2.0f * std::atan(1.0f / current.proj[1]);
}

float CameraMotion::Near() const noexcept {
    if (velocity_mode && velocity_camera.valid && velocity_camera.depth_to_z[0] != 0.0f) {
        // gow3: z = y / (depth - x) at depth 0.
        return std::abs(velocity_camera.depth_to_z[1] / velocity_camera.depth_to_z[0]);
    }
    if (current.proj[2] == 0.0f) {
        return 0.1f;
    }
    // depth = zs + zo / z is 0 at the near plane.
    return -current.proj[3] / current.proj[2];
}

std::array<std::array<float, 4>, 3> CameraMotion::TaaDepthParameters() const noexcept {
    // No usable camera pair: identity depth (expected previous depth == current depth, same
    // screen position). Zeroed projection parameters would make the TAA shader divide by zero
    // and reject every non-sky pixel's history; no motion is already what camera_motion.comp
    // writes for an invalid velocity camera, so history can still accumulate.
    const std::array<std::array<float, 4>, 3> identity{
        std::array<float, 4>{1.0f, 1.0f, 0.0f, 1.0f},
        std::array<float, 4>{1.0f, 1.0f, 0.0f, 1.0f},
        std::array<float, 4>{0.0f, 0.0f, 1.0f, 0.0f}};
    if (velocity_mode) {
        // gow3: the velocity pass's camera in taa.comp's terms: view z = w / (depth - z) and view
        // xy = ndc xy z / proj xy (the frustum is centred: c0 / 2 + c2 = 0), the previous view z
        // is the previous clip w row, and the projection's depth terms stay the same.
        const auto& camera = velocity_camera;
        if (!camera.valid || camera.uv_to_view[0] == 0.0f || camera.uv_to_view[1] == 0.0f) {
            return identity;
        }
        const std::array<float, 4> proj{2.0f / camera.uv_to_view[0],
                                        -2.0f / camera.uv_to_view[1], camera.depth_to_z[0],
                                        camera.depth_to_z[1]};
        return {proj, proj,
                {camera.to_previous_clip[8], camera.to_previous_clip[9],
                 camera.to_previous_clip[10], camera.to_previous_clip[11]}};
    }
    if (!current.valid || !previous.valid) {
        return identity;
    }
    const auto transform = Multiply(previous.view, current.inv_view);
    return {current.proj, previous.proj,
                {transform[8], transform[9], transform[10], transform[11]}};
}

Dlss::FrameGenCamera CameraMotion::FrameGenCameraState(u32 width, u32 height,
                                                        bool hdr) const noexcept {
    Dlss::FrameGenCamera out{};
    out.hdr = hdr;
    out.depth_inverted = false;
    out.camera_motion_included = true;
    out.jitter = jitter;
    // camera_motion.comp writes render-pixel displacements; DLSS-G's mvecScale normalizes them
    // to [-1, 1] (Streamline's pixel-space form is {1 / renderWidth, 1 / renderHeight}).
    out.mvec_scale = FrameGenMath::MvecScale(width, height);
    out.near_plane = Near();
    out.far_plane = 3000.0f;
    out.fov = VerticalFov();
    out.aspect_ratio = height ? float(width) / float(height) : 16.0f / 9.0f;
    if (velocity_mode) {
        const auto& camera = velocity_camera;
        if (!camera.valid || camera.uv_to_view[0] == 0.0f || camera.uv_to_view[1] == 0.0f) {
            return out;
        }
        const std::array<float, 4> proj{2.0f / camera.uv_to_view[0],
                                        -2.0f / camera.uv_to_view[1],
                                        camera.depth_to_z[0], camera.depth_to_z[1]};
        const Mat4 projection = Projection(proj);
        Mat4 projection_inv{};
        if (!Inverse4(projection, projection_inv)) {
            return out;
        }
        const Mat4 view_to_prev_clip{{
            {camera.to_previous_clip[0], camera.to_previous_clip[1],
             camera.to_previous_clip[2], camera.to_previous_clip[3]},
            {camera.to_previous_clip[4], camera.to_previous_clip[5],
             camera.to_previous_clip[6], camera.to_previous_clip[7]},
            {proj[2] * camera.to_previous_clip[8], proj[2] * camera.to_previous_clip[9],
             proj[2] * camera.to_previous_clip[10],
             proj[2] * camera.to_previous_clip[11] + proj[3]},
            {camera.to_previous_clip[8], camera.to_previous_clip[9],
             camera.to_previous_clip[10], camera.to_previous_clip[11]},
        }};
        out.view_to_clip = projection;
        out.clip_to_view = projection_inv;
        out.clip_to_lens_clip = Identity4();
        out.clip_to_prev_clip = Multiply4(view_to_prev_clip, projection_inv);
        if (!Inverse4(out.clip_to_prev_clip, out.prev_clip_to_clip)) {
            return out;
        }
        out.pos = camera.pos;
        out.up = camera.up;
        out.right = camera.right;
        out.fwd = camera.fwd;
        // depth = zs + zo / z, so depth 1 is the far plane: z_far = zo / (1 - zs).
        const float far_denom = 1.0f - camera.depth_to_z[0];
        if (std::abs(far_denom) > 1e-6f) {
            const float z_far = camera.depth_to_z[1] / far_denom;
            if (std::isfinite(z_far) && std::abs(z_far) > out.near_plane &&
                std::abs(z_far) < 1e7f) {
                out.far_plane = std::abs(z_far);
            }
        }
        out.valid = true;
        return out;
    }
    if (!current.valid || !previous.valid) {
        return out;
    }
    const Mat4 view = From3x4(current.view);
    const Mat4 inverse_view = From3x4(current.inv_view);
    const Mat4 prev_view = From3x4(previous.view);
    const Mat4 prev_inverse_view = From3x4(previous.inv_view);
    const Mat4 projection = Projection(current.proj);
    const Mat4 prev_projection = Projection(previous.proj);
    Mat4 projection_inv{}, prev_projection_inv{};
    if (!Inverse4(projection, projection_inv) ||
        !Inverse4(prev_projection, prev_projection_inv)) {
        return out;
    }
    const Mat4 view_to_clip = Multiply4(projection, view);
    const Mat4 prev_view_to_clip = Multiply4(prev_projection, prev_view);
    const Mat4 clip_to_view = Multiply4(inverse_view, projection_inv);
    const Mat4 prev_clip_to_view = Multiply4(prev_inverse_view, prev_projection_inv);
    out.view_to_clip = view_to_clip;
    out.clip_to_view = clip_to_view;
    out.clip_to_lens_clip = Identity4();
    out.clip_to_prev_clip = Multiply4(prev_view_to_clip, clip_to_view);
    out.prev_clip_to_clip = Multiply4(view_to_clip, prev_clip_to_view);
    out.pos = {current.inv_view[3], current.inv_view[7], current.inv_view[11]};
    out.right = {current.inv_view[0], current.inv_view[4], current.inv_view[8]};
    out.up = {current.inv_view[1], current.inv_view[5], current.inv_view[9]};
    out.fwd = {current.inv_view[2], current.inv_view[6], current.inv_view[10]};
    out.valid = true;
    return out;
}

vk::ImageView CameraMotion::ObjectMotionView() const noexcept {
    return object_motion && object_motion->Enabled() ? object_motion->View() : vk::ImageView{};
}

vk::Image CameraMotion::ObjectMotionImage(u32 width, u32 height) const noexcept {
    return object_motion && object_motion->Enabled() ? object_motion->Image(width, height)
                                                      : vk::Image{};
}

void CameraMotion::RecordMotion(vk::CommandBuffer cmdbuf, vk::ImageView depth_view,
                                vk::ImageView motion_view, u32 width, u32 height) {
    bool object_valid = false;
    const vk::ImageView object_view = object_motion && object_motion->Enabled()
        ? object_motion->PrepareRead(cmdbuf, width, height, object_valid) : depth_view;
    const PushConstants push{
        .reproject = Multiply(previous.view, current.inv_view),
        .proj = current.proj,
        .prev_proj = previous.proj,
        .size = {float(width), float(height)},
        .jitter = jitter,
        .previous_jitter = previous_jitter,
        .mode = object_valid ? 1u : 0u,
    };
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo motion_info{.imageView = motion_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo object_info{.imageView = object_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 3> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &motion_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &object_info},
    }};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*motion_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

bool CameraMotion::IsVelocityShader(u64 ps_hash) const noexcept {
    return std::find(velocity_shaders.begin(), velocity_shaders.end(), u64(u32(ps_hash))) !=
           velocity_shaders.end();
}

// gow3: the heading (degrees) of the camera the game last rendered with, and when (seconds,
// steady clock).
static std::atomic<float> shown_camera_yaw{0.0f};
static std::atomic<double> shown_camera_time{0.0};

extern "C" int gow3gpu_camera_yaw(float* yaw_degrees, double* age_seconds) {
    const double t = shown_camera_time.load(std::memory_order_acquire);
    if (t == 0.0) {
        return 0;
    }
    *yaw_degrees = shown_camera_yaw.load(std::memory_order_relaxed);
    *age_seconds = std::chrono::duration<double>(
                       std::chrono::steady_clock::now().time_since_epoch()).count() - t;
    return 1;
}

void CameraMotion::OnVelocityConstants(const float* c, u32 dwords) {
    // Uncharted's camera velocity pass (its pixel shader, read from the shader dump):
    //   z = c9 / (depth - c8), view = (z (c0 u + c2), z (c1 v + c3), z)
    //   p = M view + t (M, t: rows c12..c23; pixels with stencil bits 0xc0 add c56..c58)
    //   previous clip x, y, w = rows c40..c43, c44..c47, c52..c55 applied to (p, 1)
    //   previous uv = (0.5 x / w + 0.5, 0.5 - 0.5 y / w)
    if (dwords < 60) {
        return;
    }
    auto& camera = velocity_camera;
    const float* rows[3] = {c + 40, c + 44, c + 52};
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 4; ++col) {
            float v = col == 3 ? rows[r][3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += rows[r][k] * c[12 + k * 4 + col];
            }
            camera.to_previous_clip[r * 4 + col] = v;
        }
    }
    camera.uv_to_view = {c[0], c[1], c[2], c[3]};
    camera.depth_to_z = {c[8], c[9]};
    // c[12..23] is the 3x4 view-to-world matrix [M|t] the velocity pass applies (p = M view + t).
    camera.right = {c[12], c[16], c[20]};
    camera.up = {c[13], c[17], c[21]};
    camera.fwd = {c[14], c[18], c[22]};
    camera.pos = {c[15], c[19], c[23]};
    camera.valid = c[9] != 0.0f &&
                   std::all_of(camera.to_previous_clip.begin(), camera.to_previous_clip.end(),
                               [](float v) { return std::isfinite(v); });
    // The shown camera's heading for the mouse controls (gow3gpu_camera_yaw: which game camera is on
    // screen), and with GOW3_CAMERA_LOG=1 its direction every frame, for measuring how the game turns
    // the camera from the right stick.
    const float fx = c[14], fy = c[18], fz = c[22];
    const double t = std::chrono::duration<double>(
                         std::chrono::steady_clock::now().time_since_epoch()).count();
    if (std::isfinite(fx) && std::isfinite(fz) && (fx != 0.0f || fz != 0.0f)) {
        shown_camera_yaw.store(std::atan2(fx, fz) * 57.29578f, std::memory_order_relaxed);
        shown_camera_time.store(t, std::memory_order_release);
    }
    static const bool camera_log = std::getenv("GOW3_CAMERA_LOG") != nullptr;
    if (camera_log) {
        std::printf("Camera: t=%.4f yaw=%.3f pitch=%.3f\n", t,
                    std::atan2(fx, fz) * 57.29578f,
                    std::asin(std::clamp(fy / std::sqrt(fx * fx + fy * fy + fz * fz), -1.0f, 1.0f)) * 57.29578f);
    }
    // The extra motion of stencil-marked pixels is not reproduced: say when it is used.
    static bool reported = false;
    if (!reported && (c[56] != 0.0f || c[57] != 0.0f || c[58] != 0.0f)) {
        reported = true;
        std::printf("Camera motion: the velocity pass moves stencil-marked pixels by "
                    "(%g, %g, %g); not reproduced\n", c[56], c[57], c[58]);
    }
}

void CameraMotion::RecordVelocity(vk::CommandBuffer cmdbuf, vk::ImageView depth_view,
                                  vk::ImageView motion_view, u32 width, u32 height,
                                  bool with_objects) {
    const auto& camera = velocity_camera;
    // Mode 4: the characters' own motion (ObjectMotion, Shader::MotionVectors::stencil_gate)
    // where it was written this frame; the camera's elsewhere.
    bool objects = false;
    vk::ImageView object_view = depth_view;
    if (with_objects && camera.valid && Shader::MotionVectors::stencil_gate && object_motion &&
        object_motion->Enabled()) {
        object_view = object_motion->PrepareRead(cmdbuf, width, height, objects);
        if (!objects) {
            object_view = depth_view;
        }
    }
    const PushConstants push{
        .reproject = camera.to_previous_clip,
        .proj = camera.uv_to_view,
        .prev_proj = {camera.depth_to_z[0], camera.depth_to_z[1], 0.0f, 0.0f},
        .size = {float(width), float(height)},
        .jitter = jitter,
        .previous_jitter = previous_jitter,
        .mode = objects ? 4u : camera.valid ? 2u : 3u,
    };
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo motion_info{.imageView = motion_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    // Binding 2: the object motion in mode 4 (not read in the others).
    const vk::DescriptorImageInfo velocity_info{.imageView = object_view,
                                                .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 3> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &motion_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &velocity_info},
    }};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*motion_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

void CameraMotion::OnConstants(const float* data) {
    // Scene constants: far plane 3000, 1/far, and the render size.
    if (data[0] != 3000.0f || data[4] < 64.0f || data[5] < 64.0f ||
        std::abs(data[1] * data[0] - 1.0f) > 1e-3f) {
        return;
    }
    if (frame_has_camera) {
        return; // the first one of a frame is the main camera
    }
    previous = current;
    std::memcpy(current.view.data(), data + 8, 12 * sizeof(float));
    std::memcpy(current.inv_view.data(), data + 180, 12 * sizeof(float));
    current.proj = {data[52], data[57], data[62], data[63]};
    current.valid = current.proj[0] != 0.0f && current.proj[1] != 0.0f;
    const std::array<u32, 2> size{u32(data[4]), u32(data[5])};
    if (size != render_size) {
        std::printf("Camera motion: scene render size %ux%u\n", size[0], size[1]);
        render_size = size;
    }
    frame_has_camera = true;
}

void CameraMotion::OnGBufferPass(VideoCore::ImageId depth) {
    depth_id = depth;
}

void CameraMotion::OnDisplayPass(VideoCore::ImageId frame) {
    if (debug_overlay && frame && depth_id && current.valid && previous.valid) {
        Overlay(frame);
    }
    if (!frame_has_camera) InvalidateHistory();
    frame_has_camera = false;
    depth_id = {};
    velocity_camera.valid = false;
}

void CameraMotion::Overlay(VideoCore::ImageId frame) {
    auto& depth = texture_cache.GetImage(depth_id);
    auto& color = texture_cache.GetImage(frame);
    const auto depth_format = depth.info.pixel_format;
    if ((depth_format != vk::Format::eD32Sfloat && depth_format != vk::Format::eD32SfloatS8Uint) ||
        color.info.pixel_format != vk::Format::eR8G8B8A8Unorm ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eStorage) ||
        color.info.size.width != depth.info.size.width ||
        color.info.size.height != depth.info.size.height) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::printf("Camera motion: overlay skipped (depth %s, frame %s %ux%u)\n",
                        vk::to_string(depth_format).c_str(),
                        vk::to_string(color.info.pixel_format).c_str(), color.info.size.width,
                        color.info.size.height);
        }
        return;
    }
    const auto device = instance.GetDevice();
    const auto depth_view = Check(device.createImageView({
        .image = vk::Image(depth.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = depth_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
    }));
    const auto color_view = Check(device.createImageView({
        .image = vk::Image(color.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    scheduler.EndRendering();
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    runtime.FlushBarriers();

    const PushConstants push{
        .reproject = Multiply(previous.view, current.inv_view),
        .proj = current.proj,
        .prev_proj = previous.proj,
        .size = {float(color.info.size.width), float(color.info.size.height)},
        .jitter = jitter,
        .previous_jitter = previous_jitter,
        .mode = Gow3Toggle::Disabled(1u << 20)   ? 1u
                : Gow3Toggle::Disabled(1u << 21) ? 2u
                : Gow3Toggle::Disabled(1u << 22) ? 3u
                : Gow3Toggle::Disabled(1u << 23) ? 4u
                                               : 0u,
    };
    static u32 log_counter = 0;
    if (++log_counter % 200 == 0) {
        const auto& m = push.reproject;
        std::printf("Camera motion: proj %g %g %g %g prev %g %g %g %g\n"
                    "  view  %8.4f %8.4f %8.4f %9.3f | %8.4f %8.4f %8.4f %9.3f | %8.4f %8.4f %8.4f %9.3f\n"
                    "  reproj %8.4f %8.4f %8.4f %9.4f | %8.4f %8.4f %8.4f %9.4f | %8.4f %8.4f %8.4f %9.4f\n"
                    "  depth %s %ux%u, frame %ux%u\n",
                    push.proj[0], push.proj[1], push.proj[2], push.proj[3], push.prev_proj[0],
                    push.prev_proj[1], push.prev_proj[2], push.prev_proj[3], current.view[0],
                    current.view[1], current.view[2], current.view[3], current.view[4],
                    current.view[5], current.view[6], current.view[7], current.view[8],
                    current.view[9], current.view[10], current.view[11], m[0], m[1], m[2], m[3],
                    m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11],
                    vk::to_string(depth_format).c_str(), depth.info.size.width,
                    depth.info.size.height, color.info.size.width, color.info.size.height);
    }
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo color_info{.imageView = color_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const auto& prev_frame = *frames[frame_index ^ 1];
    const auto& next_frame = *frames[frame_index];
    frame_index ^= 1;
    const vk::DescriptorBufferInfo prev_info{prev_frame.Handle(), 0, prev_frame.SizeBytes()};
    const vk::DescriptorBufferInfo next_info{next_frame.Handle(), 0, next_frame.SizeBytes()};
    const std::array<vk::WriteDescriptorSet, 4> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &color_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &prev_info},
        {.dstBinding = 3,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &next_info},
    }};
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *overlay_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    // The previous frame buffer was written by the last dispatch.
    const vk::MemoryBarrier2 frame_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &frame_barrier});
    cmdbuf.dispatch((color.info.size.width + 7) / 8, (color.info.size.height + 7) / 8, 1);

    scheduler.DeferOperation([device, depth_view, color_view] {
        device.destroyImageView(depth_view);
        device.destroyImageView(color_view);
    });
}

} // namespace Vulkan
