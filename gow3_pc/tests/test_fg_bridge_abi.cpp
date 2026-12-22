// SPDX-License-Identifier: GPL-2.0-or-later
// ABI / layout checks for the gow3 DLSS bridge header (ABI 5: DLSS-G User Interface
// Recomposition). Compiled with the downloaded Vulkan headers; not part of the renderer build.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include "gow3_dlss_bridge.h"

static_assert(GOW3_DLSS_BRIDGE_ABI == 5, "bridge ABI must be bumped for the UIR fields");
// Append-only: existing fields keep their offsets, new fields come after them.
static_assert(offsetof(Gow3DlssgFeature, ui_recomposition) >
              offsetof(Gow3DlssgFeature, multi_frame_count));
static_assert(sizeof(Gow3DlssgFeature) == offsetof(Gow3DlssgFeature, ui_recomposition) +
                                              sizeof(int32_t));
static_assert(offsetof(Gow3DlssgEvaluate, hudless) ==
              offsetof(Gow3DlssgEvaluate, backbuffer_frame_id) +
                  sizeof(((Gow3DlssgEvaluate*)0)->backbuffer_frame_id));
static_assert(offsetof(Gow3DlssgEvaluate, ui) ==
              offsetof(Gow3DlssgEvaluate, hudless) + sizeof(Gow3DlssImage));
static_assert(offsetof(Gow3DlssgEvaluate, ui_alpha) ==
              offsetof(Gow3DlssgEvaluate, ui) + sizeof(Gow3DlssImage));
static_assert(sizeof(Gow3DlssgEvaluate) ==
              offsetof(Gow3DlssgEvaluate, ui_alpha) + sizeof(Gow3DlssImage));

int main() {
    // Value-initialisation leaves optional UIR resources absent (zero handles = not provided).
    Gow3DlssgEvaluate evaluate{};
    if (evaluate.hudless.image || evaluate.hudless.view || evaluate.ui.image ||
        evaluate.ui_alpha.image || evaluate.ui_alpha.view) {
        return 1;
    }
    // The feature flag is the last field and carries 0/1.
    Gow3DlssgFeature feature{};
    feature.ui_recomposition = 1;
    if (feature.ui_recomposition != 1) {
        return 2;
    }
    // A HUDless resource is described by the same Gow3DlssImage layout as the backbuffer.
    Gow3DlssImage image{};
    image.width = 2560;
    image.height = 1440;
    evaluate.hudless = image;
    evaluate.ui_alpha = image;
    if (evaluate.hudless.width != evaluate.color.width + 2560 ||
        evaluate.ui_alpha.height != 1440) {
        return 3;
    }
    std::puts("DLSS bridge ABI 5: PASS (UIR feature flag + HUDless/UI/UIAlpha appended, zero = absent)");
    return 0;
}
