// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the last pass before the swapchain.
// - SDR (hdr == 0): linear color encoded with the sRGB curve shifted by user gamma.
// - Passthrough PQ (hdr == 1): guest HDR10 buffer passed through verbatim.
// - ITMO HDR10 (hdr == 2): Rec.709 -> Rec.2020 highlight expansion + ITU-R BT.2390 EETF PQ ST.2084
//   (used when Pre-Tonemap Native HDR is disabled, in legacy Yebis2, or for FrameGen interp frames).
// - True Pre-Tonemap Native HDR10 (hdr == 3, NATIVE_HDR_INPUT=1): combines NativePostFX's unclipped
//   FP16 Rec.709 Linear HDR scene (binding 2) with exact pixelwise Scaleform HUD isolation against
//   pre-HUD canonical RGB (binding 3) so HUD/text stays locked at paper_white while 3D highlights
//   preserve true pre-tonemap chromaticity through ITU-R BT.2390 EETF PQ ST.2084.
// - Paper-White SDR-in-HDR10 (hdr == 4): Title/Menu/Loading screens without 3D NativePostFX locked
//   cleanly to 1.0x paper_white in Rec.2020 ST.2084 PQ (zero blinding white logos).
#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(binding = 0) uniform sampler2D source;
#ifdef FUSE_GAMMA_LUT
layout(binding = 1) uniform sampler1DArray gamma_lut1d;
#endif
#ifdef NATIVE_HDR_INPUT
layout(binding = 2) uniform sampler2D native_hdr_tex;
layout(binding = 3) uniform sampler2D pre_hud_sdr_tex;
#endif

layout(push_constant) uniform Settings {
    float gamma;
    uint hdr;
    uint srgb_input;
    float sharpen;
    float hdr_peak_nits;
    float hdr_paper_white;
} settings;

// The sRGB curve's constants: linear below the knee, a power above it.
const float Knee = 0.0031308;
const float Scale = 1.055;
const float Offset = 0.055;
const float Slope = 12.92;

// ITU-R BT.2087 exact Rec.709 Linear -> Rec.2020 Linear matrix (GLSL column-major).
const mat3 kRec709ToRec2020 = mat3(
    vec3(0.6274040, 0.0690970, 0.0163916),
    vec3(0.3292820, 0.9195400, 0.0880132),
    vec3(0.0433136, 0.0113612, 0.8955950)
);

const float kPqM1 = 0.1593017578125;
const float kPqM2 = 78.84375;
const float kPqC1 = 0.8359375;
const float kPqC2 = 18.8515625;
const float kPqC3 = 18.6875;

float LinearToPQScalar(float L) {
    const float Lm1 = pow(clamp(L, 0.0, 1.0), kPqM1);
    return pow((kPqC1 + kPqC2 * Lm1) / (1.0 + kPqC3 * Lm1), kPqM2);
}

float PQToLinearScalar(float p) {
    const float pm = pow(clamp(p, 0.0, 1.0), 1.0 / kPqM2);
    return pow(max(pm - kPqC1, 0.0) / max(kPqC2 - kPqC3 * pm, 1e-6), 1.0 / kPqM1);
}

vec3 LinearToPQ(vec3 L) {
    const vec3 Lm1 = pow(clamp(L, 0.0, 1.0), vec3(kPqM1));
    return pow((kPqC1 + kPqC2 * Lm1) / (1.0 + kPqC3 * Lm1), vec3(kPqM2));
}

// ITU-R BT.2390 EETF Hermite roll-off in ST.2084 PQ space evaluated on the peak Rec.2020 channel
// (preserves exact Rec.2020 chromaticity up to display peak_nits with zero hard clipping).
vec3 EncodeBT2390PQ(vec3 linear709) {
    vec3 c = max(linear709, vec3(0.0));
    if (abs(settings.gamma - 1.0) > 1e-4) {
        const float g_exp = 2.4 / max(3.4 - settings.gamma, 0.5);
        const float m_c = max(c.r, max(c.g, c.b));
        if (m_c > 1e-5) {
            const float mapped_m = (m_c <= 1.0) ? pow(m_c, g_exp) : m_c;
            c *= (mapped_m / m_c);
        }
    }
    const float paper_white = max(settings.hdr_paper_white, 80.0);
    const float peak_nits = max(settings.hdr_peak_nits, paper_white);
    const vec3 rec2020_nits = max(kRec709ToRec2020 * c, vec3(0.0)) * paper_white;
    const float L_max = max(rec2020_nits.r, max(rec2020_nits.g, rec2020_nits.b));
    if (L_max <= 1e-6) {
        return vec3(0.0);
    }
    const float max_pq = LinearToPQScalar(peak_nits / 10000.0);
    const float paper_pq = LinearToPQScalar(paper_white / 10000.0);
    const float src_pq = LinearToPQScalar(L_max / 10000.0);
    // Keep the BT.2390 shoulder knee at or above paper_white on HDR400/HDR600 monitors so HUD and
    // SDR midtones are never dimmed, while 1000+ nit OLEDs use the exact 1.5*max_pq - 0.5 standard.
    const float ks = max(1.5 * max_pq - 0.5, min(paper_pq, max_pq * 0.92));
    float dst_pq = src_pq;
    if (src_pq > ks) {
        const float t = clamp((src_pq - ks) / max(1.0 - ks, 1e-5), 0.0, 1.0);
        const float t2 = t * t;
        const float t3 = t2 * t;
        dst_pq = (2.0 * t3 - 3.0 * t2 + 1.0) * ks +
                 (t3 - 2.0 * t2 + t) * (1.0 - ks) +
                 (-2.0 * t3 + 3.0 * t2) * max_pq;
    }
    const float dst_nits = PQToLinearScalar(dst_pq) * 10000.0;
    const vec3 final_nits = rec2020_nits * (dst_nits / L_max);
    vec3 pq = LinearToPQ(final_nits / 10000.0);
    // Triangular 10-bit IGN dither (+/- 0.5 / 1023) eliminates OLED shadow banding in dark cathedrals.
    const float n1 = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    const float n2 = fract(52.9829189 * fract(dot(gl_FragCoord.xy + vec2(17.0, 31.0),
                                                  vec2(0.06711056, 0.00583715))));
    pq += vec3((n1 - n2) * (0.5 / 1023.0));
    return clamp(pq, 0.0, 1.0);
}

// Upgraded BT.2390 ITMO fallback (used for hdr == 2: non-native HDR toggle, legacy Yebis2, or FG).
vec3 EncodeHdr10ItmoPQ(vec3 linear709) {
    vec3 c = max(linear709, vec3(0.0));
    const float paper_white = max(settings.hdr_paper_white, 80.0);
    const float peak_ratio = max(settings.hdr_peak_nits / paper_white, 1.0);
    const float max_c = max(c.r, max(c.g, c.b));
    const float min_c = min(c.r, min(c.g, c.b));
    const float sat = (max_c > 1e-4) ? ((max_c - min_c) / max_c) : 0.0;
    const float target_ratio = mix(min(peak_ratio, 1.85), peak_ratio * 1.45, smoothstep(0.08, 0.45, sat));
    const float hi = smoothstep(0.32, 1.0, max_c);
    const float boost = 1.0 + (target_ratio - 1.0) * pow(hi, 2.1);
    const float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = max(mix(vec3(luma), c, 1.0 + 0.10 * hi), vec3(0.0)) * boost;
    return EncodeBT2390PQ(c);
}

vec3 Encode(vec3 linear) {
    const float exponent = 1.0 / (3.4 - settings.gamma);
    const vec3 curve = Scale * pow(linear, vec3(exponent)) - Offset;
    return mix(curve, Slope * linear / settings.gamma, lessThan(linear, vec3(Knee)));
}

vec3 EncodeSrgbExact(vec3 linear) {
    const vec3 l = max(linear, vec3(0.0));
    const vec3 curve = Scale * pow(l, vec3(1.0 / 2.4)) - Offset;
    return clamp(mix(curve, Slope * l, lessThan(l, vec3(Knee))), 0.0, 1.0);
}

// The inverse of Encode at gamma 1.
vec3 Decode(vec3 encoded) {
    const vec3 curve = pow(max(encoded + Offset, 0.0) / Scale, vec3(2.4));
    return mix(curve, encoded / Slope, lessThan(encoded, vec3(Slope * Knee)));
}

#ifdef FUSE_GAMMA_LUT
vec3 ApplyGammaLut(vec3 rgb) {
    const float r = textureLod(gamma_lut1d, vec2(rgb.r, 0.0), 0.0).r;
    const float g = textureLod(gamma_lut1d, vec2(rgb.g, 1.0), 0.0).r;
    const float b = textureLod(gamma_lut1d, vec2(rgb.b, 2.0), 0.0).r;
    return vec3(r, g, b);
}

// Perceptual-space RCAS (AMD FSR1 spec): runs directly on source before the single per-pixel
// 1DArray gamma LUT lookup, avoiding 12 redundant LUT fetches and 15 redundant pow() calls.
vec3 RcasPerceptual(vec3 e) {
    const vec2 texel_size = 1.0 / vec2(textureSize(source, 0));
    const vec3 b = clamp(texture(source, uv + vec2(0.0, -texel_size.y)).rgb, 0.0, 1.0);
    const vec3 d = clamp(texture(source, uv + vec2(-texel_size.x, 0.0)).rgb, 0.0, 1.0);
    const vec3 f = clamp(texture(source, uv + vec2(texel_size.x, 0.0)).rgb, 0.0, 1.0);
    const vec3 h = clamp(texture(source, uv + vec2(0.0, texel_size.y)).rgb, 0.0, 1.0);
    const vec3 mn4 = min(min(b, d), min(f, h));
    const vec3 mx4 = max(max(b, d), max(f, h));
    const vec3 hit_min = mn4 / max(4.0 * mx4, 1e-4);
    const vec3 hit_max = (1.0 - mx4) / min(4.0 * mn4 - 4.0, -1e-4);
    const vec3 lobe_rgb = max(-hit_min, hit_max);
    const float lobe = max(-0.1875, min(max(lobe_rgb.r, max(lobe_rgb.g, lobe_rgb.b)), 0.0)) *
                       min(settings.sharpen, 1.0);
    return clamp((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 0.0, 1.0);
}
#else
vec3 Linear(vec3 rgb) {
    return (settings.srgb_input != 0u) ? Decode(rgb) : rgb;
}

// RCAS: the most negative lobe that keeps the result within the neighbours' range (no ringing),
// at most 3/16, scaled by the strength (1: AMD's strongest).
vec3 Rcas(vec3 e) {
    const vec2 texel_size = 1.0 / vec2(textureSize(source, 0));
    const vec3 b = clamp(Linear(texture(source, uv + vec2(0.0, -texel_size.y)).rgb), 0.0, 1.0);
    const vec3 d = clamp(Linear(texture(source, uv + vec2(-texel_size.x, 0.0)).rgb), 0.0, 1.0);
    const vec3 f = clamp(Linear(texture(source, uv + vec2(texel_size.x, 0.0)).rgb), 0.0, 1.0);
    const vec3 h = clamp(Linear(texture(source, uv + vec2(0.0, texel_size.y)).rgb), 0.0, 1.0);
    const vec3 mn4 = min(min(b, d), min(f, h));
    const vec3 mx4 = max(max(b, d), max(f, h));
    const vec3 hit_min = mn4 / max(4.0 * mx4, 1e-4);
    const vec3 hit_max = (1.0 - mx4) / min(4.0 * mn4 - 4.0, -1e-4);
    const vec3 lobe_rgb = max(-hit_min, hit_max);
    const float lobe = max(-0.1875, min(max(lobe_rgb.r, max(lobe_rgb.g, lobe_rgb.b)), 0.0)) *
                       min(settings.sharpen, 1.0);
    return (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
}
#endif

#ifdef NATIVE_HDR_INPUT
// Perceptual-space RCAS strictly on the UI-free `pre_hud_sdr_tex` (used only for Native HDR10
// without a temporal upscaler; full 0..2 range matching taa_sharpen.comp, never touches HUD).
vec3 RcasPerceptualPreHud(vec3 e) {
    const float amount = clamp(settings.sharpen, 0.0, 2.0);
    const vec2 texel_size = 1.0 / vec2(textureSize(pre_hud_sdr_tex, 0));
    const vec3 b = clamp(texture(pre_hud_sdr_tex, uv + vec2(0.0, -texel_size.y)).rgb, 0.0, 1.0);
    const vec3 d = clamp(texture(pre_hud_sdr_tex, uv + vec2(-texel_size.x, 0.0)).rgb, 0.0, 1.0);
    const vec3 f = clamp(texture(pre_hud_sdr_tex, uv + vec2(texel_size.x, 0.0)).rgb, 0.0, 1.0);
    const vec3 h = clamp(texture(pre_hud_sdr_tex, uv + vec2(0.0, texel_size.y)).rgb, 0.0, 1.0);
    const vec3 mn4 = min(min(b, d), min(f, h));
    const vec3 mx4 = max(max(b, d), max(f, h));
    const vec3 hit_min = mn4 / max(4.0 * mx4, 1e-4);
    const vec3 hit_max = (1.0 - mx4) / min(4.0 * mn4 - 4.0, -1e-4);
    const vec3 lobe_rgb = max(-hit_min, hit_max);
    const float lobe = max(-0.1875, min(max(lobe_rgb.r, max(lobe_rgb.g, lobe_rgb.b)), 0.0)) *
                       min(amount, 1.0);
    const vec3 rcas1 = clamp((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 0.0, 1.0);
    return clamp(mix(e, rcas1, max(amount, 1.0)), 0.0, 1.0);
}
#endif

void main() {
    vec4 texel = texture(source, uv);
#ifdef FUSE_GAMMA_LUT
    // Match Presenter's unfused ImageViewInfo (mapping.a = eOne): display frames must be opaque.
    texel.a = 1.0;
    if (settings.hdr == 1u) {
        color = texel;
        return;
    }
#ifdef NATIVE_HDR_INPUT
    if (settings.hdr == 3u) {
        const vec3 post_hud_srgb = clamp(texel.rgb, 0.0, 1.0);
        const vec3 pre_hud_srgb = clamp(texture(pre_hud_sdr_tex, uv).rgb, 0.0, 1.0);
        vec3 hdr_scene = max(texture(native_hdr_tex, uv).rgb, vec3(0.0));

        // Pixelwise Scaleform HUD / menu separation: pure 3D scene matches pre_hud bit-for-bit.
        const vec3 hud_diff = abs(post_hud_srgb - pre_hud_srgb);
        const float max_diff = max(hud_diff.r, max(hud_diff.g, hud_diff.b));
        const float ui_mask = smoothstep(1.5 / 255.0, 6.0 / 255.0, max_diff);

        // Sharpen strictly from pre_hud_sdr_tex onto hdr_scene; Scaleform HUD stays untouched.
        if (settings.sharpen > 0.0) {
            const vec3 pre_sharp_srgb = RcasPerceptualPreHud(pre_hud_srgb);
            const float l_orig = max(dot(pre_hud_srgb, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
            const float l_sharp = max(dot(pre_sharp_srgb, vec3(0.2126, 0.7152, 0.0722)), 0.0);
            const float rcas_gain = clamp(pow(l_sharp / l_orig, 2.2), 0.5, 2.0);
            const float m_hdr_rcas = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
            hdr_scene *= mix(rcas_gain, 1.0, smoothstep(1.5, 4.5, m_hdr_rcas));
        }

        // Apply Bloodborne's 1D Display Gamma LUT (in-game Brightness slider) to HUD and midtones
        // without clipping > 1.0 FP16 HDR highlights.
        const vec3 post_lut_srgb = ApplyGammaLut(post_hud_srgb);
        const vec3 hud_lin = (settings.srgb_input != 0u) ? Decode(post_lut_srgb) : post_lut_srgb;

        const vec3 pre_lut_srgb = ApplyGammaLut(pre_hud_srgb);
        const vec3 pre_lin = (settings.srgb_input != 0u) ? Decode(pre_hud_srgb) : pre_hud_srgb;
        const vec3 pre_lut_lin = (settings.srgb_input != 0u) ? Decode(pre_lut_srgb) : pre_lut_srgb;
        const float l_pre = max(dot(pre_lin, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
        const float l_lut = max(dot(pre_lut_lin, vec3(0.2126, 0.7152, 0.0722)), 0.0);
        const float m_hdr = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
        const vec3 ch_ratio = clamp(pre_lut_lin / max(pre_lin, vec3(1e-4)), vec3(0.25), vec3(4.0));
        const float lum_ratio = clamp(l_lut / l_pre, 0.5, 2.0);
        const float hi_t = smoothstep(0.65, 1.35, m_hdr);
        const vec3 lut_scale = mix(ch_ratio, vec3(mix(lum_ratio, 1.0, smoothstep(1.5, 4.0, m_hdr))), hi_t);
        const float nz = smoothstep(0.0, 0.002, m_hdr);
        hdr_scene = mix(pre_lut_lin, hdr_scene * lut_scale, nz);

        const vec3 final_lin709 = mix(hdr_scene, hud_lin, ui_mask);
        color = vec4(EncodeBT2390PQ(final_lin709), 1.0);
        return;
    }
#endif
    if (settings.sharpen > 0.0) {
        texel.rgb = RcasPerceptual(clamp(texel.rgb, 0.0, 1.0));
    }
    texel.rgb = ApplyGammaLut(texel.rgb);
    if (settings.hdr == 2u) {
        const vec3 lin = (settings.srgb_input != 0u) ? Decode(texel.rgb) : texel.rgb;
        color = vec4(EncodeHdr10ItmoPQ(lin), 1.0);
        return;
    }
    if (settings.hdr == 4u) {
        const vec3 lin = (settings.srgb_input != 0u) ? Decode(texel.rgb) : texel.rgb;
        color = vec4(EncodeBT2390PQ(lin), 1.0);
        return;
    }
    // SDR fast-path: when input is already sRGB-encoded (cb0 Unorm) and user gamma == 1.0,
    // Encode(Decode(x)) == x identically -> skip all 6 pow() calls!
    if (settings.srgb_input != 0u && abs(settings.gamma - 1.0) <= 1e-4) {
        color = vec4(texel.rgb, 1.0);
        return;
    }
    const vec3 lin = (settings.srgb_input != 0u) ? Decode(texel.rgb) : texel.rgb;
    color = vec4(Encode(lin), 1.0);
#else
    if (settings.hdr == 1u) {
        color = texel;
        return;
    }
#ifdef NATIVE_HDR_INPUT
    if (settings.hdr == 3u) {
        const vec3 post_lin = Linear(texel.rgb);
        const vec3 post_hud_srgb =
            (settings.srgb_input != 0u) ? clamp(texel.rgb, 0.0, 1.0) : EncodeSrgbExact(post_lin);
        const vec3 pre_hud_srgb = clamp(texture(pre_hud_sdr_tex, uv).rgb, 0.0, 1.0);
        vec3 hdr_scene = max(texture(native_hdr_tex, uv).rgb, vec3(0.0));

        const vec3 hud_diff = abs(post_hud_srgb - pre_hud_srgb);
        const float max_diff = max(hud_diff.r, max(hud_diff.g, hud_diff.b));
        const float ui_mask = smoothstep(1.5 / 255.0, 6.0 / 255.0, max_diff);

        const vec3 hud_lin = post_lin;
        if (settings.sharpen > 0.0) {
            const vec3 pre_sharp_srgb = RcasPerceptualPreHud(pre_hud_srgb);
            const float l_orig = max(dot(pre_hud_srgb, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
            const float l_sharp = max(dot(pre_sharp_srgb, vec3(0.2126, 0.7152, 0.0722)), 0.0);
            const float rcas_gain = clamp(pow(l_sharp / l_orig, 2.2), 0.5, 2.0);
            const float m_hdr_rcas = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
            hdr_scene *= mix(rcas_gain, 1.0, smoothstep(1.5, 4.5, m_hdr_rcas));
        }

        const vec3 final_lin709 = mix(hdr_scene, hud_lin, ui_mask);
        color = vec4(EncodeBT2390PQ(final_lin709), 1.0);
        return;
    }
#endif
    texel.rgb = Linear(texel.rgb);
    if (settings.sharpen > 0.0) {
        texel.rgb = Rcas(clamp(texel.rgb, 0.0, 1.0));
    }
    if (settings.hdr == 2u) {
        color = vec4(EncodeHdr10ItmoPQ(texel.rgb), texel.a);
        return;
    }
    if (settings.hdr == 4u) {
        color = vec4(EncodeBT2390PQ(texel.rgb), texel.a);
        return;
    }
    color = vec4(Encode(texel.rgb), texel.a);
#endif
}
