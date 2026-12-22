"""Static wiring checks for the HUDless + UI coverage-alpha Frame Generation pipeline.

These tests read the sources (no renderer build/GPU needed) and pin the ABI/plumbing
invariants that cannot be exercised without hardware:
- DLSS bridge ABI 5 with User Interface Recomposition (create parameter, resource flags,
  HUDless/UI/UIAlpha evaluation resources) and the matching vk_dlss wrapper;
- FSR 3.1.6 hudlessColor in the bridge and the FSR 3 frame generation wrapper;
- HUDless snapshot + post pass and the UI coverage-alpha replay;
- no pause-on-UI Frame Generation policy anywhere in the renderer (movies only).
Run from the repository: python -m unittest discover -s gow3_pc/tests -p test_hudless_pipeline.py
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parent.parent
RENDERER = ROOT / 'gpu/shadps4/video_core/renderer_vulkan'
BRIDGE = ROOT / 'gpu/dlss_bridge'
FSR = ROOT / 'gpu/third_party/fsr-vulkan'


def read(path):
    return path.read_text(encoding='utf-8')


class UiPausePolicyTests(unittest.TestCase):
    def test_no_ui_frame_generation_pause_remains(self):
        for path in (*RENDERER.glob('*.h'), *RENDERER.glob('*.cpp')):
            text = read(path)
            self.assertNotIn('UiBlocksFrameGeneration', text, path.name)
            self.assertNotIn('BlockFrameGenerationForUi', text, path.name)
            self.assertNotIn('frame_gen_blocked', text, path.name)
            self.assertNotIn('paused for post-upscale UI', text, path.name)

    def test_policy_is_movie_only_and_used(self):
        policy = read(RENDERER / 'fg_hudless_policy.h')
        self.assertIn('return inputs_valid && !movie;', policy)
        upscaler = read(RENDERER / 'vk_temporal_upscaler.cpp')
        presenter = read(RENDERER / 'vk_presenter.cpp')
        self.assertIn('return out.valid;', upscaler)
        # Movies are still the only unconditional FG suppression in the presenter.
        self.assertIn('if (frame->movie) {', presenter)
        self.assertIn('Prerecorded movie frames have no scene depth/motion', presenter)
        self.assertIn('SkipForMissingHudless(inputs.composite, hudless_ok)', presenter)
        self.assertIn('HudlessFresh(inputs.valid, inputs.serial, inputs.hudless_valid',
                      presenter)
        self.assertIn('HudlessDomain(', policy)
        self.assertIn('CoverageOver(', policy)


class DlssUirTests(unittest.TestCase):
    def test_bridge_abi_bumped_and_fields_appended(self):
        header = read(BRIDGE / 'gow3_dlss_bridge.h')
        self.assertIn('#define GOW3_DLSS_BRIDGE_ABI 5', header)
        feature = header[header.index('typedef struct Gow3DlssgFeature'):]
        self.assertIn('int32_t ui_recomposition;', feature.split('} Gow3DlssgFeature;')[0])
        evaluate = header[header.index('typedef struct Gow3DlssgEvaluate'):]
        evaluate = evaluate.split('} Gow3DlssgEvaluate;')[0]
        self.assertIn('Gow3DlssImage hudless;', evaluate)
        self.assertIn('Gow3DlssImage ui;', evaluate)
        self.assertIn('Gow3DlssImage ui_alpha;', evaluate)
        # append-only: the new resources come after the existing frame id field
        self.assertGreater(evaluate.index('Gow3DlssImage hudless;'),
                           evaluate.index('uint64_t backbuffer_frame_id;'))

    def test_bridge_create_sets_uir_and_resource_flags(self):
        source = read(BRIDGE / 'gow3_dlss_bridge.cpp')
        self.assertIn('NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled', source)
        self.assertIn('ui_recomposition ? 1u : 0u', source)
        flat = ' '.join(source.split())
        self.assertIn('always_provided |= NVSDK_NGX_DLSSG_ResourceFlags_HUDLess | '
                      'NVSDK_NGX_DLSSG_ResourceFlags_UIAlpha;', flat)
        self.assertIn('never_provided |= NVSDK_NGX_DLSSG_ResourceFlags_HUDLess |', flat)
        self.assertIn('state.fg_ui_recomposition = ui_recomposition;', source)

    def test_bridge_evaluate_passes_uir_resources(self):
        source = read(BRIDGE / 'gow3_dlss_bridge.cpp')
        self.assertIn('parameters.pHudless = hudless ? &*hudless : nullptr;', source)
        self.assertIn('parameters.pUI = ui ? &*ui : nullptr;', source)
        self.assertIn('parameters.pUIAlpha = ui_alpha ? &*ui_alpha : nullptr;', source)
        self.assertIn('Wrap(evaluate->hudless, false)', source)
        self.assertIn('Wrap(evaluate->ui_alpha, false)', source)
        self.assertIn('if (state.fg_ui_recomposition && (!has_hudless || (!has_ui && !has_ui_alpha)))',
                      source)

    def test_vk_dlss_wrapper_plumbs_uir(self):
        header = read(RENDERER / 'vk_dlss.h')
        self.assertIn('bool ui_recomposition = false;', header)
        self.assertIn('Resource hudless, ui, ui_alpha;', header)
        source = read(RENDERER / 'vk_dlss.cpp')
        self.assertIn('requested.ui_recomposition ? 1 : 0', source)
        self.assertIn('User Interface Recomposition not accepted', source)
        self.assertIn('impl->frame_gen_requested = desc;', source)
        self.assertIn('if (impl->frame_gen->ui_recomposition) {', source)
        self.assertIn('evaluate.hudless = image(frame.hudless);', source)
        self.assertIn('evaluate.ui_alpha = image(frame.ui_alpha);', source)

    def test_presenter_enables_uir_only_with_hudless_and_alpha(self):
        presenter = read(RENDERER / 'vk_presenter.cpp')
        self.assertIn('DlssUirRequested()', presenter)
        self.assertIn('GOW3_DLSS_FG_UIR', presenter)
        self.assertIn('frame_gen.hudless = {frame->hudless_image, frame->hudless_view, format,',
                      presenter)
        self.assertIn('frame_gen.ui_alpha = {inputs.ui_alpha_image, inputs.ui_alpha_view,',
                      presenter)
        self.assertIn('format, generated, dlss_uir};', presenter)
        self.assertIn('FgHudless::UiRecompositionEligible', presenter)


class HudlessCaptureTests(unittest.TestCase):
    def test_upscaler_snapshots_before_ui_and_clears_alpha(self):
        header = read(RENDERER / 'vk_temporal_upscaler.h')
        self.assertIn('void CaptureFrameGenHudless(vk::CommandBuffer cmd);', header)
        self.assertIn('void EnsureUiCoverage();', header)
        self.assertIn('struct UiCoverage', header)
        source = read(RENDERER / 'vk_temporal_upscaler.cpp')
        # both upscale exits (TAA/FSR4/DLSS/XeSS branch and FSR3 branch) capture the HUDless
        self.assertGreaterEqual(source.count('CaptureFrameGenHudless(cmdbuf);'), 2)
        self.assertIn('HdrTransfer::Encode', source)
        self.assertIn('cmd.copyImage(vk::Image(ui_image), vk::ImageLayout::eGeneral,', source)
        self.assertIn('vk::Format::eR8Unorm', source)
        self.assertIn('cmd.clearColorImage(vk::Image(ui_alpha_image)', source)
        self.assertIn('InvalidateFrameGenHudless();', source)
        self.assertIn('Gow3Settings::ActiveFrameGenProvider() == Gow3Settings::FrameGenDlss',
                      source)
        # HUDless/UI metadata only after the clean scene is complete: check the TAA branch.
        taa = source.index('DecodeToHdrUi(cmdbuf, hdr_output ? *output_view : vk::ImageView{}, tw, th);')
        self.assertGreater(source.index('CaptureFrameGenHudless(cmdbuf);', taa), taa)

    def test_coverage_replay_in_rasterizer_and_pipeline_variant(self):
        raster = read(RENDERER / 'vk_rasterizer.cpp')
        self.assertNotIn('UiBlocksFrameGeneration', raster)
        self.assertIn('BeginUiCoverage(*pipeline, state, coverage_handle)', raster)
        self.assertIn('scheduler.BeginRendering(alpha);', raster)
        self.assertIn('scheduler.BeginRendering(state);', raster)
        self.assertIn('upscaler->SetDrawRedirectsToUi(false);', raster)
        self.assertIn('begin_memo.ui_layer', raster)
        pipeline = read(RENDERER / 'vk_graphics_pipeline.cpp')
        self.assertIn('GraphicsPipeline::EnsureCoverageVariant() const', pipeline)
        self.assertIn('vk::Format::eR8Unorm, vk::ShaderModule{}, true', pipeline)
        self.assertIn('vk::BlendFactor::eOneMinusSrcAlpha', pipeline)
        self.assertIn('vk::ColorComponentFlagBits::eR', pipeline)
        upscaler = read(RENDERER / 'vk_temporal_upscaler.cpp')
        self.assertIn('draw_redirects_ui = true;', upscaler)
        self.assertIn('SetDrawRedirectsToUi', read(RENDERER / 'vk_temporal_upscaler.h'))

    def test_presenter_posts_hudless_and_uses_double_fsr_ring(self):
        header = read(RENDERER / 'vk_presenter.h')
        self.assertIn('vk::Image hudless_image{};', header)
        self.assertIn('void PrepareFrameGenHudless(', header)
        source = read(RENDERER / 'vk_presenter.cpp')
        self.assertIn('fsr_pass.Create(device, instance.GetAllocator(), num_images * 2);', source)
        self.assertIn('PrepareFrameGenHudless(frame, cmdbuf, image_size, view_info.format, render_settings,',
                      source)
        self.assertIn('hudless_pp.movie = 0u;', source)
        self.assertIn('frame->hudless_valid = true;', source)
        self.assertIn('hudless_view = fsr_pass.Render(cmdbuf, source_view, image_size,', source)
        self.assertIn('pp_pass.Render(cmdbuf, hudless_view, image_size, hudless_frame, hudless_pp);',
                      source)
        # per-frame HUDless image uses the swapchain format of frame->image and is released
        self.assertIn('DestroyFrameHudless(frame);', source)
        self.assertIn('PrepareBlankFrame', source)


class Fsr3HudlessTests(unittest.TestCase):
    def test_bridge_header_has_hudless_on_prepare_and_dispatch(self):
        header = read(FSR / 'include/ffx_vk_fsr3_3_1_5_bridge.h')
        prepare = header[header.index('typedef struct FfxVkFsr3_3_1_6FrameGenerationPrepareInfo'):
                         header.index('} FfxVkFsr3_3_1_6FrameGenerationPrepareInfo;')]
        dispatch = header[header.index('typedef struct FfxVkFsr3_3_1_6FrameGenerationDispatchInfo'):
                          header.index('} FfxVkFsr3_3_1_6FrameGenerationDispatchInfo;')]
        self.assertIn('FfxVkFsr3_3_1_6FrameGenerationImage hudlessColor;', prepare)
        self.assertIn('FfxVkFsr3_3_1_6FrameGenerationImage hudlessColor;', dispatch)

    def test_bridge_uses_hudless_for_optical_flow_and_dispatch(self):
        source = read(FSR / 'src/ffx_vk_fsr3_3_1_6_framegen.cpp')
        self.assertIn('flow.color = hasHudless ? hudlessResource : context->color;', source)
        self.assertIn('dispatch.currentBackBuffer = context->color;', source)
        self.assertIn('dispatch.currentBackBuffer_HUDLess = context->hudless;', source)
        self.assertIn('context->preparedHudlessImage', source)
        self.assertIn('info->hudlessColor.image != context->preparedHudlessImage', source)
        self.assertIn('context->pendingImports.push_back(hudless);', source)
        self.assertIn('info->output.image == context->preparedHudlessImage', source)
        # both Prepare and Dispatch validate the optional hudless image
        self.assertGreaterEqual(source.count('!valid_image(info->hudlessColor, context->colorFormat'), 2)

    def test_fsr3_framegen_converts_and_passes_hudless(self):
        header = read(RENDERER / 'vk_fsr3_framegen.h')
        self.assertIn('vk::Image hudless_image{};', header)
        self.assertIn('vk::ImageView hudless_view{};', header)
        source = read(RENDERER / 'vk_fsr3_framegen.cpp')
        self.assertIn('vk::Image hudless_input{};', source)
        self.assertIn('!CreateImage(color_format, display_width, display_height, fsr_usage, hudless_input,',
                      source)
        self.assertIn('prepare.hudlessColor = hudless_desc;', source)
        self.assertIn('dispatch.hudlessColor = hudless_desc;', source)
        self.assertIn('inputs.hudless_format != inputs.color_format', source)
        self.assertIn('m.hudless_input_view', source)
        presenter = read(RENDERER / 'vk_presenter.cpp')
        self.assertIn('fsr_inputs.hudless_image = frame->hudless_image;', presenter)
        self.assertIn('GOW3_FSR3_FG_HUDLESS', presenter)


class Ui3DDepthMotionTests(unittest.TestCase):
    def test_3d_ui_geometry_is_replayed_into_the_hudless_scene_and_not_ui_alpha(self):
        raster = read(RENDERER / 'vk_rasterizer.cpp')
        self.assertIn('FgHudless::UiIsSceneGeometry(upscaler->DrawRedirectsToUi(), depth_tested, screen_effect)',
                      ' '.join(raster.split()))
        self.assertIn('if (!record_ui_scene_replay()) {', raster)
        self.assertIn('BeginUiSceneReplay(replay_view, state)', raster)
        self.assertIn('scheduler.Record(record_draw);\n        EndUiSceneReplay(state);', raster)
        self.assertIn('Rasterizer::BeginUiSceneReplay(vk::ImageView target_view, const RenderState& state)',
                      raster)
        # indirect draws use the same scene replay before falling back to coverage alpha
        self.assertIn('scheduler.Record(record_indirect_draw);\n            EndUiSceneReplay(state);',
                      raster)
        # RenderState memo restores the per-draw UI domain and view format too
        self.assertIn('RestoreDrawRedirect(', raster)
        self.assertIn('begin_memo.ui_domain', raster)

    def test_upscaler_replay_targets_and_finalize(self):
        header = read(RENDERER / 'vk_temporal_upscaler.h')
        self.assertIn('enum class UiReplayDomain', header)
        self.assertIn('vk::ImageView UiSceneReplayView(UiReplayDomain domain, vk::Format view_format);',
                      header)
        self.assertIn('bool FinalizeFrameGen(vk::CommandBuffer cmd);', header)
        self.assertIn('VideoCore::UniqueImage fg_hudless_linear;', header)
        self.assertIn('VideoCore::UniqueImage fg_depth_image;', header)
        source = read(RENDERER / 'vk_temporal_upscaler.cpp')
        self.assertIn('TemporalUpscaler::UiSceneReplayView(UiReplayDomain domain, vk::Format view_format)',
                      source)
        self.assertIn('TemporalUpscaler::FinalizeFrameGen(vk::CommandBuffer cmd)', source)
        # RedirectColor classifies the replay domain for each redirected UI target
        self.assertIn('draw_ui_domain = UiReplayDomain::HdrLinear;', source)
        self.assertIn('draw_ui_domain = UiReplayDomain::SdrStored8;', source)
        # HDR10 linear replay image is a copy of the clean linear ui_hdr_image before HUD draws
        self.assertIn('vk::Image(fg_hudless_linear), vk::ImageLayout::eTransferDstOptimal,', source)
        # SDR replay target is the snapshot itself (including colour-attachment usage)
        self.assertIn('vk::ImageUsageFlagBits::eColorAttachment,\n                    .initialLayout = vk::ImageLayout::eUndefined,',
                      source)
        # Finalize encodes the HDR linear replay into the stored-domain snapshot
        self.assertIn('RecordHdrTransfer(cmd, HdrTransfer::Encode, *fg_hudless_linear_storage_view,', source)
        # Finalize extends FG depth (render-size depth from the output-size UI depth) and recomputes
        # motion from that depth with the camera reprojection pass
        self.assertIn('cmd.blitImage(vk::Image(ui_depth_image), vk::ImageLayout::eTransferSrcOptimal,', source)
        self.assertIn('camera_motion.RecordVelocity(cmd, *fg_depth_view, *motion_view, rw, rh);', source)
        self.assertIn('frame_gen_inputs.depth_image = vk::Image(fg_depth_image);', source)
        self.assertIn('frame_gen_inputs.depth_view = *fg_depth_view;', source)
        self.assertIn('frame_gen_inputs.motion_image = vk::Image(motion_image);', source)

    def test_presenter_finalizes_before_consuming_inputs(self):
        presenter = read(RENDERER / 'vk_presenter.cpp')
        finalize = presenter.index('FinalizeFrameGen(cmdbuf)')
        hudless_read = presenter.index('vk::Format source_format =', finalize)
        record = presenter.index('RecordFrameGen(frame, cmdbuf);', finalize)
        self.assertLess(finalize, hudless_read)
        self.assertLess(finalize, record)
        self.assertIn('if (!rasterizer->GetUpscaler().FinalizeFrameGen(cmdbuf)) {', presenter)
        # The presenter reads the updated depth/motion inputs again in RecordFrameGen.
        self.assertIn('rasterizer->GetUpscaler().GetFrameGenInputs(inputs)', presenter)
        self.assertIn('FgHudless::SkipForMissingHudless(inputs.composite, hudless_ok)', presenter)


if __name__ == '__main__':
    unittest.main()
