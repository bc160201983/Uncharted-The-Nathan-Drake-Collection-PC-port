// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: HDR10 output helpers shared by the post process and the HDR overlay pass.

const mat3 BT709_TO_BT2020 = mat3(
    0.6274040, 0.0690970, 0.0163916,
    0.3292820, 0.9195400, 0.0880132,
    0.0433136, 0.0113612, 0.8955950);

// SMPTE ST 2084 inverse EOTF: absolute nits -> PQ signal.
vec3 PqFromNits(vec3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}

// The game's 8-bit values are display-referred for a gamma 2.2 monitor (sign kept above 1.0,
// where the HDR scene goes past SDR white).
vec3 LinearFromGamma22(vec3 encoded) {
    return sign(encoded) * pow(abs(encoded), vec3(2.2));
}

vec3 SrgbEncode(vec3 linear) {
    return mix(1.055 * pow(max(linear, 0.0), vec3(1.0 / 2.4)) - 0.055, linear * 12.92,
               lessThan(linear, vec3(0.0031308)));
}

vec3 SrgbDecode(vec3 encoded) {
    return mix(pow((max(encoded, 0.0) + 0.055) / 1.055, vec3(2.4)), encoded / 12.92,
               lessThanEqual(encoded, vec3(0.04045)));
}

// Rec. 709 linear, 1.0 = `white_nits` -> HDR10 signal.
vec3 Hdr10FromLinear(vec3 linear, float white_nits, float peak_nits) {
    const vec3 nits = max(BT709_TO_BT2020 * (linear * white_nits), 0.0);
    return PqFromNits(min(nits, vec3(max(peak_nits, 1.0))));
}

// BT.2446 Method A inverse tone mapping (SDR -> HDR), as in RenoDX
// (renodx::tonemap::inverse::bt2446a::BT2020): Rec.2020 linear in at 1.0 = `sdr_nits`
// (BT.1886 2.4), Rec.2020 linear nits out with 1.0 = `target_nits` SDR white.
vec3 Bt2446aInverse(vec3 color, float sdr_nits, float target_nits) {
    const float inverse_gamma = 2.4;
    const float gamma = 1.0 / inverse_gamma;
    const vec3 bt2020_luma = vec3(0.2627002120, 0.6779980715, 0.0593017165);
    color = pow(max(color, 0.0), vec3(gamma));
    const float y_tmo = dot(color, bt2020_luma);
    const vec3 chromas_bt2020 = 2.0 - 2.0 * bt2020_luma;
    const vec3 chromas_sdr = (color - y_tmo) / chromas_bt2020;
    const float y_sdr = y_tmo + max(0.1 * chromas_sdr.r, 0.0);
    const float p_sdr = 1.0 + 32.0 * pow(sdr_nits / 10000.0, gamma);
    const float y_c = log(y_sdr * (p_sdr - 1.0) + 1.0) / log(p_sdr);
    const float y_p_0 = y_c / 1.0770;
    const float y_p_2 = (y_c - 0.5000) / 0.5000;
    const float y_p_1 = (-2.7811 + sqrt(max(4.83307641 - 4.604 * y_c, 0.0))) / -2.302;
    float y_p;
    if (y_p_0 <= 0.7399) {
        y_p = y_p_0;
    } else if (y_p_1 > 0.7399 && y_p_1 < 0.9909) {
        y_p = y_p_1;
    } else if (y_p_2 >= 0.9909) {
        y_p = y_p_2;
    } else {
        y_p = y_p_1;
    }
    const float p_hdr = 1.0 + 32.0 * pow(target_nits / 10000.0, gamma);
    const float y_ = (pow(p_hdr, y_p) - 1.0) / (p_hdr - 1.0);
    const float col_scale = y_ > 0.0 ? y_sdr / (1.1 * y_) : 1.0;
    color = (chromas_bt2020 * chromas_sdr) / col_scale + y_;
    color = pow(clamp(color, 0.0, 1.0), vec3(inverse_gamma));
    return color * target_nits;
}

// Linear BT.709 SDR movie light -> HDR10 PQ (Rec.2020). RenoDX's SDR-video AutoHDR
// (draw::UpscaleVideoPass): BT.709 -> BT.2020 and BT.2446a inverse tone mapping with SDR white
// at `video_nits`, capped at `peak_nits`.
vec3 Hdr10MovieFromStoredLinear(vec3 linear709, float video_nits, float peak_nits) {
    const float peak = max(peak_nits, 1.0);
    const float target = min(max(video_nits, 1.0), peak);
    const vec3 nits = Bt2446aInverse(BT709_TO_BT2020 * max(linear709, 0.0), 100.0, target);
    return PqFromNits(clamp(nits, 0.0, peak));
}

// SDR movie pixels from the display buffer's stored sRGB values -> HDR10 PQ (Rec.2020).
// The display buffer stores sRGB-encoded values (see hdr_transfer.comp), so decode with the
// exact sRGB transfer before the inverse tone mapping; a gamma 2.4 decode darkened movie
// midtones compared with both the SDR path and RenoDX's video response.
vec3 Hdr10MovieFromStored(vec3 stored, float video_nits, float peak_nits) {
    return Hdr10MovieFromStoredLinear(SrgbDecode(clamp(stored, 0.0, 1.0)), video_nits, peak_nits);
}
