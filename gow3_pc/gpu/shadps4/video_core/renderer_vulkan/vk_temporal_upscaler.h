// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: temporal upscaling of the HDR scene color (docs/upscaler.md). Off for God of War III
// until its scene color, depth and camera constants are found (run.py). GOW3_UPSCALER=fsr3
// runs FSR 3.1 (FireBurn/FSR-Vulkan, native Vulkan) on the scene color right before the
// post-processing combine pass, with the scene depth and camera motion vectors, and writes the
// result back so the game's own post, tonemap and UI continue unchanged (Native AA preset).
//
// Without GOW3_RENDER_RES the guest stays at its native output size/aspect and the host scene
// targets are reduced live by the Quality preset (scene proxies, shader coordinates mapped
// back to native space). GOW3_COMPOSITE_NATIVE extends the same live proxies through the HDR10
// native-composite chain (scene/post/tone draws, HDR shadows and the HDR upscale); the fixed
// GOW3_RENDER_RES path retains startup-patched guest resolution or the fixed HDR composite.

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/ffx_official.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_fsr4.h"
#include "video_core/renderer_vulkan/vk_xess.h"
#include "video_core/texture_cache/image.h"

struct FfxVkPortableUpscaleContext;

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class CameraMotion;
class SceneTargets;

class TemporalUpscaler {
public:
    TemporalUpscaler(const Instance& instance, Scheduler& scheduler,
                     VideoCore::TextureCache& texture_cache, Runtime& runtime,
                     CameraMotion& camera_motion, SceneTargets& scene_targets);
    ~TemporalUpscaler();

    [[nodiscard]] bool Enabled() const noexcept {
        return enabled;
    }

    /// A draw into a full-size RGBA16F target with the scene depth: the scene color.
    void OnSceneColor(VideoCore::ImageId color);

    /// A blended (transparent) draw into the scene color that is not a full-screen pass: the
    /// first one of a frame snapshots the opaque scene for the reactive mask.
    void OnBlendedSceneDraw();

    /// A full-screen pass into the scene color: after a snapshot, the reactive mask is taken
    /// before it (the fog composite rewrites every pixel).
    void OnSceneComposite();

    /// Before a compute dispatch: the post-processing combine shader triggers the upscale.
    void OnDispatch(u64 cs_hash);

    /// Start of a frame in the command stream (display pass).
    bool OnFrameStart();
    bool RasterScaling() const;
    /// gow3 Frame Generation UI coverage-alpha layer: sets whether the draw being set up redirects
    /// to the post-upscale UI layer (HUD over the upscaled scene, or menu/3D UI drawn into the
    /// host display after the frame copy). RedirectColor updates it; the rasterizer replays such
    /// draws into the R8Unorm coverage target (ONE / ONE_MINUS_SRC_ALPHA alpha accumulation).
    /// Colour domain of the post-upscale UI target a redirected draw is rendered into.
    enum class UiReplayDomain : u8 {
        None = 0,
        SdrStored8 = 1, ///< ui_image / SDR host display: 8-bit stored sRGB values
        HdrLinear = 2,  ///< ui_hdr_image or the HDR10 sRGB-view display temp: linear RGBA16F
    };
    void SetDrawRedirectsToUi(bool value) noexcept {
        draw_redirects_ui = value;
        if (!value) {
            draw_ui_domain = UiReplayDomain::None;
            draw_ui_view_format = vk::Format{};
        }
    }
    [[nodiscard]] bool DrawRedirectsToUi() const noexcept {
        return draw_redirects_ui;
    }
    [[nodiscard]] UiReplayDomain DrawUiReplayDomain() const noexcept {
        return draw_ui_domain;
    }
    [[nodiscard]] vk::Format DrawUiViewFormat() const noexcept {
        return draw_ui_view_format;
    }
    /// RenderState memo hits skip RedirectColor: restore its per-draw classification.
    void RestoreDrawRedirect(bool ui, UiReplayDomain domain, vk::Format view_format) noexcept {
        draw_redirects_ui = ui;
        draw_ui_domain = domain;
        draw_ui_view_format = view_format;
    }
    /// gow3 Frame Generation: a post-upscale 3D UI geometry draw is replayed into the HUDless
    /// scene colour so it is interpolated as scene content, not recomposed as a UI overlay.
    /// Returns the view to render it into (same format as the main target's view); empty when no
    /// replay target is available for `domain`/`view_format` (the draw then stays UI overlay).
    /// Marks the frame as having replayed 3D UI geometry (extended FG depth/motion at finalize).
    [[nodiscard]] vk::ImageView UiSceneReplayView(UiReplayDomain domain, vk::Format view_format);
    /// Presenter, after all UI draws of the frame and before consuming the HUDless snapshot:
    /// encodes the HDR10 linear replay (clean scene + replayed 3D UI) into the stored-domain
    /// snapshot; if 3D UI geometry was replayed, blits the output-size UI depth (scene depth +
    /// 3D UI depth) into a render-size FG depth image and recomputes FG motion from that depth
    /// (camera reprojection, including the 3D UI depth). Updates the captured depth/motion
    /// handles in place. Returns false when there is no current HUDless capture.
    bool FinalizeFrameGen(vk::CommandBuffer cmd);
    struct UiCoverage {
        vk::ImageView view{};
        vk::Format format{};
        u32 width = 0, height = 0;
        [[nodiscard]] bool Valid() const noexcept {
            return view && width && height;
        }
    };
    /// The output-size UI coverage-alpha target (DLSS-G User Interface Recomposition), or an
    /// empty target when it is not allocated (FG off, FSR 3 provider or UIR disabled).
    [[nodiscard]] UiCoverage UiCoverageTarget() const noexcept;
    /// gow3: LOD bias for scene materials, log2(render / output) while a reduced scene is
    /// upscaled (0 at native size, for TAA and without an upscaler).
    [[nodiscard]] float SceneMipBias() const;
    /// gow3: the state RedirectColor/RedirectDepth/RasterScaling depend on, for memoizing a
    /// draw's render state (Rasterizer::BeginRendering).
    [[nodiscard]] u64 RedirectState() const noexcept {
        return u64(ui_phase) | u64(display_redirect) << 1 | u64(done_this_frame) << 2 |
               u64(ui_display_depth) << 3 |
               u64(ui_color.index) << 8 | u64(ui_depth.index) << 36;
    }


    /// This frame's sub-pixel jitter in pixels (screen x right, y down); zero when off and after
    /// the upscale (post and UI are not jittered).
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept {
        return done_this_frame ? std::array<float, 2>{} : jitter;
    }

    // Scaled presets.

    /// After identifying this draw's targets, before drawing any UI pixels. Menus use
    /// spatial background copy and native UI, without needing scene depth or FSR history.
    void OnDraw(u64 vs_hash, VideoCore::ImageId color, VideoCore::ImageId depth,
                bool native_viewport);

    /// A pass's first color target: the last render-size RGBA8 target before the UI is the
    /// game's finished frame.
    void OnColorTarget(VideoCore::ImageId color);

    struct Target {
        vk::ImageView view;
        vk::ImageLayout layout;
        u32 width, height;
        bool native_ui = false;
    };
    /// Render target redirection (UI passes, display pass): false when not redirected.
    /// `view` is the game's view of the image: redirected views mirror its format (sRGB) and,
    /// for sampling, its channel swizzle.
    bool RedirectColor(VideoCore::ImageId color, const VideoCore::ImageViewInfo& view,
                       Target& target);
    /// gow3: the last RedirectColor sent the draw to an RGBA16F image of the HDR10 chain: it
    /// must use the pipeline's float-target variant.
    [[nodiscard]] bool RedirectedToFloat() const noexcept {
        return redirected_float;
    }

    /// gow3: HDR10 scene (Stage 3). The tone pass is drawn again with its RenoDX replacement
    /// into the Tone shadow (HDR, gamma 2.2 encoded where the game writes its graded value);
    /// the pass after it (GOW3_UI_TONEMAP_PS) again with that shadow as its input into the
    /// Scene shadow (linear HDR, with the game's distortion and overlays). The upscalers read
    /// it instead of the game's 8-bit frame (RunScaled, UpscaleToUi).
    enum class HdrShadow { Tone, Scene };
    struct ShadowTarget {
        vk::Image image;
        vk::ImageView view;
    };
    [[nodiscard]] bool HdrChain() const noexcept {
        return hdr_chain;
    }
    /// GOW3_HDR_STAGE (diagnostics): 1 = the Tone shadow only, 2 = also the Scene shadow,
    /// 3 (default) = also the upscale (DLSS, FSR 3/4, TAA or the stretch) from it.
    [[nodiscard]] static int HdrStage() {
        static const int stage = [] {
            const char* env = std::getenv("GOW3_HDR_STAGE");
            return env && *env ? std::atoi(env) : 3;
        }();
        return stage;
    }
    /// The shadow's RGBA16F image at w x h (made or resized here), for this frame's draw.
    ShadowTarget HdrShadowTarget(HdrShadow which, u32 w, u32 h);
    void HdrShadowDrawn(HdrShadow which) {
        (which == HdrShadow::Tone ? tone_shadow : scene_shadow).drawn = true;
    }
    /// The pass after the tone pass, with a Tone shadow drawn this frame to read.
    [[nodiscard]] bool HdrPostPass(u64 ps_hash) const noexcept {
        return hdr_chain && tonemap_ps && ps_hash == tonemap_ps && tone_shadow.drawn &&
               HdrStage() >= 2;
    }
    [[nodiscard]] vk::ImageView ToneShadowView() const noexcept {
        return *tone_shadow.view;
    }
    bool RedirectDepth(VideoCore::ImageId depth, Target& target, bool color_redirected = false);
    /// A sampled image replaced by the upscaled frame (the display pass).
    bool RedirectSampled(VideoCore::ImageId image, const VideoCore::ImageViewInfo& info,
                         vk::ImageView& view, vk::ImageLayout& layout);
    /// Whether RedirectSampled would replace `image` (it may record a barrier then).
    [[nodiscard]] bool RedirectsSampled(VideoCore::ImageId image) const {
        return display_redirect && image == ui_color;
    }

    /// Presenter: the output-size display buffer standing in for the guest one at `address`.
    struct Display {
        vk::Image image;
        vk::Format format;
        u32 width, height;
        float white_nits = 0.0f; ///< encoding white of a rebased HDR composition
    };
    bool DisplayOverride(VAddr address, Display& display);

    /// DLSS Frame Generation inputs captured by the last upscale (the camera pass data is
    /// cleared at the display pass, before the presenter reads them).
    struct FrameGenInputs {
        vk::Image depth_image{}, motion_image{};
        vk::ImageView depth_view{}, motion_view{};
        vk::Format depth_format{};
        u32 render_width = 0, render_height = 0;
        Dlss::FrameGenCamera camera;
        bool reset = true;
        bool valid = false;
        u64 serial = 0;
        /// gow3 Frame Generation HUDless snapshot: the clean scene colour after the upscale and
        /// before any post-upscale UI draw, in the presented colour domain.
        vk::Image hudless_image{};
        vk::Format hudless_format{};
        u32 hudless_width = 0, hudless_height = 0;
        bool hudless_valid = false;
        bool hudless_stored_float = false; ///< HDR10 chain: RGBA16F stored sRGB values
        u64 hudless_serial = 0;
        /// UI coverage-alpha layer (R8Unorm, output size) written by the redirected UI draws that
        /// follow the HUDless snapshot. Filled by the rasterizer replay; valid for one serial.
        vk::Image ui_alpha_image{};
        vk::ImageView ui_alpha_view{};
        vk::Format ui_alpha_format{};
        u32 ui_alpha_width = 0, ui_alpha_height = 0;
        bool ui_alpha_valid = false;
        u64 ui_alpha_serial = 0;
        /// Captured on the composite-frames chain: the HUDless snapshot is mandatory for that
        /// frame (skip generated frames if it failed). Native non-composite captures leave it
        /// false and keep the legacy full-frame evaluation.
        bool composite = false;
    };
    [[nodiscard]] bool GetFrameGenInputs(FrameGenInputs& out) const;

    /// gow3: Uncharted drawn below the output size (velocity mode, GOW3_RENDER_RES smaller than
    /// GOW3_OUTPUT_RES, GOW3_UI_COMPOSITE_PS). The game copies its finished frame back into the
    /// display buffer with that pixel shader and draws the HUD and menus over it. That copy is
    /// replaced by the upscale into a host display buffer of the output size; the HUD and menu
    /// draws after it go there at the output resolution. True: skip the guest's draw, and the
    /// next frame starts here (the rasterizer calls OnFrameStart).
    bool OnComposite(u64 ps_hash, VideoCore::ImageId color);
    /// gow3 26 Oct 2026 (#237/#243/#222): a compute shader writes the display buffer at
    /// `address` (Uncharted 3's movie player: cs 3e242626 puts the movie frame and the subtitle
    /// layer together straight into it). Such a frame has no composite pass: it is shown from the
    /// guest buffer, and the UI phase of the last upscaled frame ends here.
    void OnDisplayStorageWrite(VAddr address);
    [[nodiscard]] bool CompositeFrames() const noexcept {
        return composite_frames;
    }
    /// The final output image size for the scaled presets; {0, 0} when the game's own target is
    /// the output (the host image and UI are composed at target_width x target_height).
    [[nodiscard]] std::array<u32, 2> OutputSize() const;

private:
    /// gow3: views of guest images the upscaler reads, kept across frames: FSR 4 registers
    /// images by view in a registry of eight (a new view per frame filled it at Native AA).
    vk::ImageView CachedView(const VideoCore::Image& image, vk::Format format,
                             vk::ImageAspectFlags aspect);
    struct ViewEntry {
        vk::Image image;
        u64 uid = 0;
        vk::Format format{};
        vk::ImageAspectFlags aspect{};
        vk::ImageView view;
        u64 last_use = 0;
    };
    std::array<ViewEntry, 6> view_cache{};
    u64 view_uses = 0;

    void Run();
    void RunScaled();
    void RunUiOnly(VideoCore::ImageId color, VideoCore::ImageId depth);
    void EnsureUiResources(u32 width, u32 height, vk::Format color, vk::Format depth);
    /// gow3 Frame Generation: allocate/release the UI coverage-alpha target as the provider/UIR
    /// setting requires (called once per upscaled frame, before any UI draw of that frame).
    void EnsureUiCoverage();
    void PrepareUiDepth(VideoCore::ImageId depth);
    /// Render size below the scaled-preset output size (the resolution patch is on).
    [[nodiscard]] bool Scaled() const;
    /// A target of the patched render size: the game allocates it with aligned dimensions
    /// (a 1916x1078 scene in 1916x1080 targets).
    [[nodiscard]] bool RenderTarget(u32 w, u32 h) const {
        if (!scaled_session || live_composite) return w == base_width && h == base_height;
        return w >= render_width && h >= render_height && w < render_width + 8 &&
               h < render_height + 8;
    }
    /// The scene's size inside a `w` x `h` render target: the game's viewport.
    [[nodiscard]] std::array<u32, 2> SceneSize(u32 w, u32 h) const;
    // The scene color is drawn into a reduced SceneTargets proxy (live presets).
    [[nodiscard]] bool ReducedScene(const VideoCore::Image& color) const;
    /// Available and switched on (menu setting, toggle 1 << 24).
    [[nodiscard]] bool Active() const;
    [[nodiscard]] bool ReactiveOn() const;
    bool EnsureResources(u32 width, u32 height, u32 out_width, u32 out_height, bool hdr);
    void CreatePipelines();
    /// Records the reactive mask pass; false when there is no snapshot this frame.
    bool RecordReactive(vk::ImageView color_view);
    /// FSR 4 is selected, possible in this session (not GOW3_RENDER_RES) and has not failed.
    [[nodiscard]] bool UseFsr4() const;
    /// gow3: DLSS selected and the bridge is ready (NVIDIA RTX, gow3_dlss.dll).
    [[nodiscard]] bool UseDlss() const;
    /// gow3: XeSS selected and libxess.dll is ready (XeSS-SR, Vulkan).
    [[nodiscard]] bool UseXess() const;
    /// Records DLSS into `cmdbuf` (output in General). `hdr`: linear scene color input.
    bool RecordDlss(vk::CommandBuffer cmdbuf, const Dlss::Resource& color,
                    const Dlss::Resource& depth, u32 w, u32 h, u32 ow, u32 oh, float frame_ms,
                    bool hdr);
    /// Records XeSS into `output` (General layout) and restores the input layouts to General.
    bool RecordXess(vk::CommandBuffer cmdbuf, const Xess::Resource& color,
                    const Xess::Resource& depth, const Xess::Resource& output, u32 w, u32 h,
                    float frame_ms, bool hdr);
    /// Records FSR 4 into output_image; on a permanent failure FSR 3 takes over.
    bool RecordFsr4(vk::CommandBuffer cmdbuf, Fsr4Upscaler::Image color, Fsr4Upscaler::Image depth,
                    u32 w, u32 h, u32 ow, u32 oh, float frame_ms);
    /// Official FFX SDK provider (FSR 3.1.6 / 4.1.2 / 4.1.2 Lite) dispatch into `output`.
    bool RecordOfficialUpscaler(vk::CommandBuffer cmdbuf, FfxOfficial::Image color,
                                FfxOfficial::Image depth, FfxOfficial::Image output, u32 w, u32 h,
                                float frame_ms, bool hdr, bool non_linear_srgb,
                                bool reset_frame);
    void RecordTaa(vk::CommandBuffer cmdbuf, vk::ImageView color, vk::ImageView depth);
    /// Sharpness above 1 for FSR 3/4 (their RCAS stops at 1): one more RCAS pass over the target
    /// (output_image, or the 8-bit UI image with ldr) in General layout after the upscaler.
    void ExtraSharpen(vk::CommandBuffer cmdbuf, vk::Image target, bool ldr, u32 w, u32 h);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    CameraMotion& camera_motion;
    SceneTargets& scene_targets;
    int applied_preset = -1;
    int applied_render_percent = 100;
    int applied_upscaler = -1;
    bool dispatched_last_frame = false;
    bool last_active = false, last_jitter = false;


    bool enabled = false;
    bool failed = false;
    u64 trigger_hash = 0x9a9cf8a9;
    VideoCore::ImageId scene_color{};
    bool done_this_frame = false;
    u32 preset_file_frames = 0; ///< GOW3_PRESET_FILE polling
    int applied_output = -1;
    bool snapshot_taken = false;
    bool opaque_valid = false;
    bool mask_ready = false;
    std::array<float, 2> jitter{};
    u32 jitter_index = 0;
    bool reset = true;
    u64 frame_id = 0;
    std::chrono::steady_clock::time_point last_frame{};

    u32 width = 0, height = 0;             ///< render size
    u32 out_width = 0, out_height = 0;     ///< output size of the context
    bool context_hdr = true;
    u32 target_width = 1920, target_height = 1080; ///< output size of scaled presets
    u32 base_width = 1920, base_height = 1080; ///< native guest scene size (live proxies)
    u64 ui_trigger_vs = 0x34e8a281;
    VideoCore::ImageId ldr_target{};
    VideoCore::ImageId ui_color{}, ui_depth{};
    bool ui_phase = false;         ///< from the upscale to the next display pass
    bool display_redirect = false; ///< the display pass of an upscaled frame
    bool ui_display_depth = false; ///< ui_depth refilled for draws after the composite
    bool ui_read_barrier = false;
    VideoCore::UniqueImage ui_image;
    VideoCore::UniqueImage ui_depth_image;
    vk::UniqueImageView ui_view;
    vk::UniqueImageView ui_depth_view;
    bool depth_blit = false;
    bool scaled_session = false;
    u32 ui_width = 0, ui_height = 0;
    /// The output-size UI depth (`ui_depth_image`) currently holds the scene depth copied at the
    /// upscale plus whatever post-upscale 3D UI geometry drew into it. False after a different
    /// render-size depth target was adopted (its contents replace the scene depth), in which case
    /// the UI depth alone is not a full-scene FG depth.
    bool ui_depth_from_scene = false;
    u32 render_width = 0, render_height = 0;
    vk::Format ui_format = vk::Format::eUndefined;
    vk::Format ui_depth_format = vk::Format::eUndefined;
    /// Views of the port's images in the formats/swizzles the game's views use.
    struct MirrorView {
        vk::Format format;
        vk::ComponentMapping mapping;
        vk::UniqueImageView view;
    };
    vk::ImageView Mirror(vk::Image image, std::vector<MirrorView>& views, vk::Format format,
                         vk::ComponentMapping mapping);
    std::vector<MirrorView> ui_views;
    struct DisplayImage {
        VideoCore::UniqueImage image;
        std::vector<MirrorView> views;
        float white_nits = 0.0f;
        vk::UniqueImageView storage_view; ///< RGBA16F (HDR10 chain): the composite's encode
        vk::Format format{};
        u32 width = 0, height = 0;
        bool valid = false;
    };
    std::mutex display_mutex;
    std::unordered_map<VAddr, DisplayImage> displays;
    /// The host buffer for a display buffer at ui_width x ui_height (display_mutex held).
    DisplayImage& HostDisplay(VAddr address, vk::Format format);
    /// Upscales source (the finished frame at the render size) into ui_image; draws into source
    /// go to ui_image after it.
    void UpscaleToUi(VideoCore::ImageId source);
    void CaptureFrameGen(u32 w, u32 h, vk::Image depth_image, vk::ImageView depth_view,
                         vk::Format depth_format, bool composite);
    /// gow3 Frame Generation: after the clean upscale has finished writing ui_image/ui_hdr_image
    /// and before any post-upscale UI draw, copy (SDR stored values) or encode (HDR10 chain
    /// RGBA16F stored values) the clean scene into the persistent HUDless snapshot and clear the
    /// UI coverage-alpha layer. Records its metadata into the captured FrameGenInputs.
    void CaptureFrameGenHudless(vk::CommandBuffer cmd);
    /// Drop the HUDless/UI-alpha validity of the captured inputs (fallback stretch/RunUiOnly).
    void InvalidateFrameGenHudless();
    /// Drop the captured FG inputs: their depth view belongs to the current SceneTargets
    /// proxy generation (or the old upscale context) and must not be presented after a resize.
    void InvalidateFrameGenInputs();

    /// gow3: HDR10 output (the menu's HDR setting) of composite frames, latched each frame. The
    /// HUD is drawn into ui_hdr_image (RGBA16F, linear: its draws blend through sRGB views) and
    /// the display buffers are RGBA16F (stored values: their draws use UNORM views).
    bool hdr_chain = false;
    float hdr_ui_white = 203.0f;
    bool redirected_float = false;
    struct ShadowImage {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
        u32 width = 0, height = 0;
        bool drawn = false; ///< this frame
    };
    ShadowImage tone_shadow, scene_shadow;
    bool hdr_output = false;     ///< this frame's upscaled output_image is the HDR scene
    mutable std::mutex frame_gen_mutex;
    FrameGenInputs frame_gen_inputs;
    u64 frame_gen_serial = 0;
    /// gow3 Frame Generation HUDless snapshot (SDR: 8-bit stored copy of ui_image; HDR10 chain:
    /// RGBA16F Encode of the clean linear ui_hdr_image).
    VideoCore::UniqueImage fg_hudless_image;
    vk::UniqueImageView fg_hudless_view;         ///< SDR: optional sampler view (own format)
    vk::UniqueImageView fg_hudless_storage_view; ///< HDR stored: RGBA16F storage view
    /// HDR10 chain: clean linear ui_hdr_image copy that receives the replayed 3D UI draws; encoded
    /// into fg_hudless_image by FinalizeFrameGen after the frame's post-copy 3D UI draws.
    VideoCore::UniqueImage fg_hudless_linear;
    vk::UniqueImageView fg_hudless_linear_view;         ///< RGBA16F colour attachment / sampled
    vk::UniqueImageView fg_hudless_linear_storage_view; ///< RGBA16F storage (encode source)
    u32 fg_hudless_linear_width = 0, fg_hudless_linear_height = 0;
    /// gow3 Frame Generation: render-size depth built from the output-size UI depth (scene depth
    /// plus post-upscale 3D UI geometry depth) and used as the FG depth/motion input when 3D UI
    /// geometry was replayed this frame.
    VideoCore::UniqueImage fg_depth_image;
    vk::UniqueImageView fg_depth_view;
    vk::Format fg_depth_format{};
    u32 fg_depth_width = 0, fg_depth_height = 0;
    /// gow3 Frame Generation: output-size depth snapshots for the own-depth 3D UI pass merge.
    /// `fg_scene_depth_image` is the scene depth copied at the upscale (before any UI depth test);
    /// `fg_ui_bg_depth_image` is the initial content of an adopted separate UI depth target
    /// (before the 3D UI draws write to it). FinalizeFrameGen merges ui_depth over the scene depth
    /// where it differs from the background snapshot.
    VideoCore::UniqueImage fg_scene_depth_image;
    vk::UniqueImageView fg_scene_depth_view;
    vk::Format fg_scene_depth_format{};
    u32 fg_scene_depth_width = 0, fg_scene_depth_height = 0;
    VideoCore::UniqueImage fg_ui_bg_depth_image;
    vk::UniqueImageView fg_ui_bg_depth_view;
    vk::Format fg_ui_bg_depth_format{};
    u32 fg_ui_bg_depth_width = 0, fg_ui_bg_depth_height = 0;
    bool fg_scene_depth_valid = false;
    bool fg_ui_bg_valid = false;
    /// Depth-only overscan of ui_depth_image (depth aspect) for sampling in the depth merge pass.
    vk::UniqueImageView ui_depth_sample_view;
    vk::UniqueDescriptorSetLayout fg_depth_merge_desc_layout;
    vk::UniquePipelineLayout fg_depth_merge_pipeline_layout;
    vk::UniquePipeline fg_depth_merge_pipeline;
    vk::UniqueSampler fg_depth_merge_sampler;
    vk::Format fg_depth_merge_format{};
    void CreateDepthMergePipeline();
    /// Copies ui_depth_image (output-size depth, General layout) into an output-size depth snapshot.
    void RecordUiDepthCopy(vk::CommandBuffer cmd, VideoCore::UniqueImage& image,
                           vk::UniqueImageView& view, vk::Format& format, u32& width, u32& height);
    /// Snapshots the contents an adopted separate UI depth target starts with (fg_ui_bg_valid).
    void CaptureUiDepthBackground();
    bool ui_scene_replayed = false; ///< a 3D UI draw was replayed into the HUDless scene this frame
    vk::Format fg_hudless_format{};
    u32 fg_hudless_width = 0, fg_hudless_height = 0;
    /// gow3 Frame Generation UI coverage-alpha layer (R8Unorm, output size) for DLSS-G UIR.
    VideoCore::UniqueImage ui_alpha_image;
    vk::UniqueImageView ui_alpha_view;
    u32 ui_alpha_width = 0, ui_alpha_height = 0;
    bool draw_redirects_ui = false; ///< the draw being set up goes to the post-upscale UI layer
    UiReplayDomain draw_ui_domain = UiReplayDomain::None;
    vk::Format draw_ui_view_format{};
    bool last_hdr_input = false; ///< the upscalers' input domain of the last frame (history)
    u32 hdr_logged = 0;          ///< LogHdrUpscale: upscalers (bits) already logged
    void LogHdrUpscale(bool hdr, const char* name = nullptr);
    VideoCore::UniqueImage ui_hdr_image;
    std::vector<MirrorView> ui_hdr_views;
    std::vector<MirrorView> fg_hudless_views; ///< SDR replay views (main target's view format)
    vk::UniqueImageView ui_hdr_storage_view;
    vk::UniqueImageView ui_decode_view; ///< ui_image as RGBA8 UNORM storage
    u32 ui_hdr_width = 0, ui_hdr_height = 0;
    vk::UniqueDescriptorSetLayout hdr_transfer_desc_layout;
    vk::UniquePipelineLayout hdr_transfer_pipeline_layout;
    vk::UniquePipeline hdr_decode_pipeline, hdr_encode_pipeline;
    /// Starts the HUD phase of the HDR10 chain: ui_image (General, upscaled) decoded into
    /// ui_hdr_image. Turns the chain off for the frame when it cannot.
    /// With `hdr_scene` (the upscalers' HDR output or the Scene shadow, linear, General) that
    /// is written instead, from linear: its top-left scene_w x scene_h (0: the output size),
    /// stretched to the output size.
    void DecodeToHdrUi(vk::CommandBuffer cmd, vk::ImageView hdr_scene = {}, u32 scene_w = 0,
                       u32 scene_h = 0);
    /// The HDR scene this frame's upscale reads instead of the game's 8-bit frame of size
    /// iw x ih: the Scene shadow, drawn this frame at that size.
    [[nodiscard]] bool HdrSceneInput(u32 iw, u32 ih) const noexcept {
        return hdr_chain && scene_shadow.drawn && HdrStage() >= 3 && scene_shadow.width == iw &&
               scene_shadow.height == ih;
    }
    /// Decode: RGBA8 stored values -> linear (with the game/UI-white rebase);
    /// Encode: linear -> stored sRGB values; FromLinear: linear scene -> linear UI white;
    /// DecodeFloat: RGBA16F stored sRGB values -> linear, no rebase.
    enum class HdrTransfer { Decode, Encode, FromLinear, DecodeFloat };
    void RecordHdrTransfer(vk::CommandBuffer cmd, HdrTransfer mode, vk::ImageView source,
                           vk::ImageView target, u32 w, u32 h, float stored_scale = 1.0f,
                           u32 source_w = 0, u32 source_h = 0);
    vk::UniquePipeline hdr_from_linear_pipeline, hdr_decode_float_pipeline;
    /// An sRGB-view draw into the HDR10 chain's float display buffer (the Treasures screen's
    /// 3D model): the guest sRGB target would encode its linear output, which the RGBA16F
    /// view cannot. The display buffer's stored values are decoded into this linear image
    /// while such draws run, and encoded back before any other draw of the buffer or the
    /// display pass. `srgb_display_address` is the display buffer it currently holds.
    VideoCore::UniqueImage srgb_display_image;
    vk::UniqueImageView srgb_display_view;
    u32 srgb_display_width = 0, srgb_display_height = 0;
    VAddr srgb_display_address = 0;
    /// Callers hold display_mutex.
    void BeginSrgbDisplay(VAddr address);
    void FlushSrgbDisplay();
    u64 composite_ps = 0;
    u64 tonemap_ps = 0;               ///< the draw finishing the frame (GOW3_UI_TONEMAP_PS)
    VideoCore::ImageId tonemap_target{};
    bool tonemap_pending = false;     ///< the next draw upscales tonemap_target
    bool composite_frames = false;  ///< OnComposite replaces the frame's display copy
    /// gow3: launched with the native-composite HDR chain possible but HDR off (GOW3_HDR_NATIVE_
    /// CAPABLE): composite_frames/live_composite turn on and off with the HDR output at frame
    /// boundaries, so enabling HDR in the game reaches the scene without a restart.
    bool hdr_live_native = false;
    /// The HDR native 1:1 composite session (GOW3_COMPOSITE_NATIVE): the guest keeps its
    /// output-size targets while scene/post/tone draws and HDR shadows use live reduced
    /// SceneTargets proxies, and RunScaled upscales the HDR scene shadow to the output size.
    bool live_composite = false;
    bool composite_done = false;    ///< this frame's OnComposite ran: its UI draws follow
    HostPasses::FsrPass fsr1_pass;  ///< FSR 1 (EASU) at OnComposite without a temporal upscale
    bool fsr1_created = false;
    FfxVkPortableUpscaleContext* context = nullptr;
    bool resources_ready = false; ///< images below match width/height/out size
    bool resources_fsr4 = false;  ///< made for FSR 4 (no FSR 3 context)
    bool resources_taa = false;
    int resources_upscaler = -1;  ///< settings.upscaler the shared resources were made for
    bool fsr3_official = false;   ///< use AMD's signed FSR 3.1.6 provider instead of portable
    std::unique_ptr<FfxOfficial::Upscaler> official_upscaler;
    std::unique_ptr<Fsr4Upscaler> fsr4;
    bool fsr4_failed = false;
    bool dlss_failed = false;
    bool xess_failed = false;
    VideoCore::UniqueImage motion_image;
    VideoCore::UniqueImage output_image;
    vk::UniqueImageView motion_view;
    vk::UniqueImageView output_view;
    VideoCore::UniqueImage opaque_image;   ///< scene color before the blended draws
    VideoCore::UniqueImage reactive_image; ///< R8 reactive mask
    vk::UniqueImageView opaque_view;
    vk::UniqueImageView reactive_view;
    vk::UniqueDescriptorSetLayout reactive_desc_layout;
    vk::UniquePipelineLayout reactive_pipeline_layout;
    vk::UniquePipeline reactive_pipeline;
    vk::UniqueDescriptorSetLayout merge_desc_layout;
    vk::UniquePipelineLayout merge_pipeline_layout;
    vk::UniquePipeline merge_pipeline;
    std::array<VideoCore::UniqueImage, 2> taa_history;
    std::array<vk::UniqueImageView, 2> taa_history_views;
    u32 taa_next = 0;
    bool taa_history_ready = false; ///< both history images have been transitioned to General
    bool diagnostic_image_general = false; ///< diagnostic output transitioned from Undefined
    vk::UniqueSampler taa_sampler;
    vk::UniqueDescriptorSetLayout taa_desc_layout;
    vk::UniquePipelineLayout taa_pipeline_layout;
    vk::UniquePipeline taa_pipeline;
    vk::UniqueDescriptorSetLayout taa_sharpen_desc_layout;
    vk::UniquePipelineLayout taa_sharpen_pipeline_layout;
    vk::UniquePipeline taa_sharpen_pipeline;
    vk::UniquePipeline taa_sharpen_ldr_pipeline;
    // ExtraSharpen: a copy of the upscaled frame (RCAS reads neighbours) and the target views.
    VideoCore::UniqueImage extra_sharpen_image;
    vk::UniqueImageView extra_sharpen_view;
    u32 extra_sharpen_width = 0, extra_sharpen_height = 0;
    vk::UniqueImageView ui_storage_view;
};

} // namespace Vulkan
