// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the last pass before the swapchain.
// - SDR (hdr == 0): linear color encoded with the sRGB curve shifted by user gamma.
// - Passthrough PQ (hdr == 1): guest HDR10 buffer passed through verbatim.
// - ITMO HDR10 (hdr == 2): pure-2.2 OLED EOTF + highlight boost + logarithmic top-30% peak
//   roll-off into Rec.2020 ST.2084 PQ (used for legacy Yebis2, non-native HDR, or FrameGen interps).
// - True Pre-Tonemap Native HDR10 (hdr == 3, NATIVE_HDR_INPUT=1): combines NativePostFX's unclipped
//   16-bit FP16 Rec.709 Linear HDR scene (binding 2) with exact pixelwise Scaleform HUD isolation
//   against the pre-HUD SDR snapshot (binding 3, captured after FXAA/SMAA/RCAS) so HUD/text stays
//   locked at paper_white while 3D highlights preserve true 16-bit pre-tonemap chromaticity & bloom
//   through Highlight Boost + logarithmic top-30% soft peak roll-off into Rec.2020 ST.2084 PQ.
// - Paper-White SDR-in-HDR10 (hdr == 4): genuine Title/Menu/Loading screens without 3D scene locked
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
    float hdr_highlight_boost;
    uint hdr_flags;
    float hdr_ui_nits;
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

vec3 LinearToPQ(vec3 L) {
    const vec3 Lm1 = pow(clamp(L, 0.0, 1.0), vec3(kPqM1));
    return pow((kPqC1 + kPqC2 * Lm1) / (1.0 + kPqC3 * Lm1), vec3(kPqM2));
}

// Pure 2.2 power EOTF decode for HDR10 PQ output: eliminates piecewise sRGB's linear toe (e/12.92),
// which lifts Bloodborne's dark shadows by ~3.7x into grey haze on OLED/Mini-LED panels.
vec3 DecodeGamma22(vec3 encoded) {
    return pow(clamp(encoded, 0.0, 1.0), vec3(2.2));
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

// The inverse of Encode at gamma 1 (used strictly for SDR output).
vec3 Decode(vec3 encoded) {
    const vec3 curve = pow(max(encoded + Offset, 0.0) / Scale, vec3(2.4));
    return mix(curve, encoded / Slope, lessThan(encoded, vec3(Slope * Knee)));
}

// Converts an HDR-mode input pixel to pure-2.2 linear Rec.709 (preserving OLED black depth even
// when Vulkan sampled an sRGB view with hardware piecewise-sRGB decode).
vec3 ToHdrLinear22(vec3 raw_rgb) {
    if (settings.srgb_input != 0u) {
        return DecodeGamma22(raw_rgb);
    }
    return DecodeGamma22(EncodeSrgbExact(raw_rgb));
}

// C1-continuous, strictly monotonic scene-referred highlight expansion in linear/power space:
// - Below knee (0.45 linear 2.2): 100% untouched FromSoftware midtones & shadows.
// - Above knee: smoothly expands true 16-bit FP16 highlights into the display's HDR headroom
//   proportional to hdr_highlight_boost (0.0 = reference, 1.0 = High, 1.5 = Max) while
//   preserving exact Rec.709 chromaticity.
vec3 ExpandNativeHdrHighlights(vec3 linear709, float boost, float paper_white, float peak_nits) {
    const vec3 c = max(linear709, vec3(0.0));
    const float peak_ratio = max(peak_nits / max(paper_white, 80.0), 1.0);
    if (boost <= 1e-4 || peak_ratio <= 1.01) {
        return c;
    }
    const float m = max(c.r, max(c.g, c.b));
    const float knee = 0.45;
    if (m <= knee) {
        return c;
    }
    const float head_scale = clamp(log2(peak_ratio) / log2(5.0), 0.0, 1.25);
    const float gamma_hi = 1.0 + boost * (0.25 + 0.95 * head_scale);
    const float w = smoothstep(knee, 1.0, m);
    const float exp_eff = mix(1.0, gamma_hi, w);
    const float m_exp = knee * pow(m / knee, exp_eff);
    return c * (m_exp / m);
}

// Upgraded ITMO highlight expansion (hdr == 2: legacy Yebis2, hdr_native=0, or FrameGen interps).
// Tuned to match Native HDR10 brightness so FrameGen interpolated frames never flicker.
vec3 ExpandItmoHighlights(vec3 linear709, float boost, float paper_white, float peak_nits) {
    vec3 c = max(linear709, vec3(0.0));
    const float peak_ratio = max(peak_nits / max(paper_white, 80.0), 1.0);
    if (boost <= 1e-4 || peak_ratio <= 1.01) {
        return c;
    }
    const float max_c = max(c.r, max(c.g, c.b));
    const float min_c = min(c.r, min(c.g, c.b));
    const float sat = (max_c > 1e-4) ? ((max_c - min_c) / max_c) : 0.0;
    const float hi = smoothstep(0.45, 1.0, max_c);
    if (hi <= 0.0) {
        return c;
    }
    const float eff_boost = clamp(boost, 0.0, 1.5);
    const float sat_extra = mix(0.75, 1.25, smoothstep(0.10, 0.50, sat));
    const float target_peak = 1.0 + (peak_ratio - 1.0) * clamp(0.68 * eff_boost * sat_extra, 0.0, 1.45);
    const float gain = 1.0 + (target_peak - 1.0) * pow(hi, 1.85);
    const float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = max(mix(vec3(luma), c, 1.0 + 0.08 * hi), vec3(0.0)) * gain;
    return c;
}

// Maps linear Rec.709 radiance (1.0 = paper_white) to Rec.2020 nits with C1-continuous
// logarithmic top-30% soft shoulder roll-off into display peak_nits (zero early mid-highlight
// crushing, zero hard clipping, exact Rec.2020 chromaticity preservation).
vec3 MapLinear709ToRec2020Nits(vec3 linear709, float paper_white, float peak_nits) {
    vec3 c = max(linear709, vec3(0.0));
    if (abs(settings.gamma - 1.0) > 1e-4) {
        const float g_exp = 2.4 / max(3.4 - settings.gamma, 0.5);
        const float m_c = max(c.r, max(c.g, c.b));
        if (m_c > 1e-5) {
            const float mapped_m = (m_c <= 1.0) ? pow(m_c, g_exp) : m_c;
            c *= (mapped_m / m_c);
        }
    }
    const float pw = max(paper_white, 80.0);
    const float pk = max(peak_nits, pw);
    vec3 rec2020_nits = max(kRec709ToRec2020 * c, vec3(0.0)) * pw;
    const float L_max = max(rec2020_nits.r, max(rec2020_nits.g, rec2020_nits.b));
    if (L_max <= 1e-6) {
        return vec3(0.0);
    }
    if (L_max > pw && pk > pw + 1e-3) {
        const float max_stops = log2(pk / pw);
        const float knee_stops = 0.70 * max_stops;
        const float s = log2(L_max / pw);
        if (s > knee_stops) {
            const float rem = max(max_stops - knee_stops, 1e-4);
            const float d = s - knee_stops;
            const float s_out = knee_stops + rem * (d / (d + rem));
            const float dst_nits = pw * exp2(s_out);
            rec2020_nits *= (dst_nits / L_max);
        }
    } else if (L_max > pk) {
        rec2020_nits *= (pk / L_max);
    }
    return min(rec2020_nits, vec3(pk));
}

vec3 EncodeRec2020NitsToPQ(vec3 rec2020_nits) {
    vec3 pq = LinearToPQ(max(rec2020_nits, vec3(0.0)) / 10000.0);
    // Triangular 10-bit IGN dither (+/- 0.5 / 1023) eliminates OLED shadow banding in dark cathedrals.
    const float n1 = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    const float n2 = fract(52.9829189 * fract(dot(gl_FragCoord.xy + vec2(17.0, 31.0),
                                                  vec2(0.06711056, 0.00583715))));
    pq += vec3((n1 - n2) * (0.5 / 1023.0));
    return clamp(pq, 0.0, 1.0);
}

// Finalizes HDR10 PQ output with independent Paper White (3D scene) & UI Brightness (HUD/menus),
// plus optional live Compare Split (bit 0) and Nit Heatmap Debug (bit 1).
// Verified translucent dark menu scrim pixels (`scrim_mask`) use strictly their darkened `hud_lin`
// scaled by `paper_white` (`scrim_nits`) rather than blending raw `hdr_scene`, so fractional
// scrim transitions on textured menus can NEVER leak bright 3D highlights (Moon/fires, refs #98).
vec3 FinalizeHdr10PQ(vec3 hdr_scene_lin709, vec3 hud_lin709, float ui_mask,
                     float scrim_mask, uint mode_tag) {
    const float pw = max(settings.hdr_paper_white, 80.0);
    const float pk = max(settings.hdr_peak_nits, pw);
    const float ui_pw = min(max(settings.hdr_ui_nits, 80.0), pk);
    const float scrim_w = clamp(scrim_mask, 0.0, 1.0);
    const vec3 scene_nits = MapLinear709ToRec2020Nits(hdr_scene_lin709, pw, pk);
    const vec3 hud_clamped = clamp(hud_lin709, 0.0, 1.0);
    const vec3 hud_nits = MapLinear709ToRec2020Nits(hud_clamped, ui_pw, pk);
    const vec3 scrim_nits = MapLinear709ToRec2020Nits(hud_clamped, pw, pk);
    const vec3 ui_nits = mix(hud_nits, scrim_nits, scrim_w);
    const vec3 out_nits = mix(scene_nits, ui_nits, ui_mask);

    // Bit 1: Live HDR Nit Heatmap diagnostic view (BB_HDR_DEBUG=1 or Insert checkbox).
    if ((settings.hdr_flags & 2u) != 0u) {
        // Top-left 16x16 status indicator: green=Pre-Tonemap FP16, blue=ITMO, orange=UI Paper-White.
        if (gl_FragCoord.x < 16.0 && gl_FragCoord.y < 16.0) {
            vec3 tag_col = vec3(1.0, 0.45, 0.05);
            if (mode_tag == 3u) {
                tag_col = vec3(0.10, 0.90, 0.25);
            } else if (mode_tag == 2u) {
                tag_col = vec3(0.15, 0.55, 1.0);
            }
            return EncodeRec2020NitsToPQ(kRec709ToRec2020 * tag_col * ui_pw);
        }
        const float L = max(out_nits.r, max(out_nits.g, out_nits.b));
        const float base_luma = clamp(dot(hud_lin709, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
        const float hud_vis = ui_mask * (1.0 - scrim_w);
        vec3 vis = vec3(base_luma * 0.35);
        if (hud_vis > 0.25) {
            vis = mix(vis, vec3(0.85, 0.10, 0.85), hud_vis);
        } else if (L > pw * 1.03) {
            const float t = clamp((L - pw) / max(pk - pw, 1.0), 0.0, 1.0);
            vec3 heat;
            if (t < 0.33) {
                heat = mix(vec3(0.10, 0.45, 1.0), vec3(0.10, 0.90, 0.35), t / 0.33);
            } else if (t < 0.75) {
                heat = mix(vec3(0.10, 0.90, 0.35), vec3(1.0, 0.90, 0.10), (t - 0.33) / 0.42);
            } else {
                heat = mix(vec3(1.0, 0.90, 0.10), vec3(1.0, 0.12, 0.10), (t - 0.75) / 0.25);
            }
            vis = heat;
        }
        return EncodeRec2020NitsToPQ(kRec709ToRec2020 * vis * pw);
    }

    // Bit 0: Live Compare Split (left half = pure-2.2 SDR at paper_white, right half = HDR10).
    if ((settings.hdr_flags & 1u) != 0u) {
        const float dx = abs(uv.x - 0.5);
        const float px_w = max(fwidth(uv.x), 0.0005);
        if (dx < px_w * 1.25) {
            return EncodeRec2020NitsToPQ(vec3(pw * 0.55));
        }
        if (uv.x < 0.5) {
            const vec3 sdr_scene_nits = MapLinear709ToRec2020Nits(hud_clamped, pw, pw);
            const vec3 sdr_ui_nits = mix(hud_nits, sdr_scene_nits, scrim_w);
            return EncodeRec2020NitsToPQ(mix(sdr_scene_nits, sdr_ui_nits, ui_mask));
        }
    }

    return EncodeRec2020NitsToPQ(out_nits);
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
// without post-tonemap AA/upscaling; full 0..2 range matching taa_sharpen.comp, never touches HUD).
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

// Transfers smooth FXAA/SMAA/RCAS antialiasing from `pre_lin` onto `hdr_scene` so post-tonemap
// AA works seamlessly with True 16-bit Pre-Tonemap FP16 HDR (zero jaggies, zero highlight loss).
vec3 BlendPostAaIntoNativeHdr(vec3 hdr_scene, vec3 pre_lin) {
    const float m_hdr = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
    if (m_hdr <= 0.35) {
        return pre_lin;
    }
    const float l_pre = dot(pre_lin, vec3(0.2126, 0.7152, 0.0722));
    const float l_raw = dot(min(hdr_scene, vec3(1.0)), vec3(0.2126, 0.7152, 0.0722));
    const float aa_cov = clamp((l_pre + 1e-3) / (l_raw + 1e-3), 0.25, 1.60);
    const float cov_w = 1.0 - smoothstep(1.2, 3.0, m_hdr);
    const vec3 hdr_aa = hdr_scene * mix(1.0, aa_cov, cov_w);
    return mix(pre_lin, hdr_aa, smoothstep(0.35, 0.72, m_hdr));
}

vec3 SamplePostHudSrgbAt(vec2 sample_uv) {
    const vec3 s = textureLod(source, sample_uv, 0.0).rgb;
#ifdef FUSE_GAMMA_LUT
    return clamp(s, 0.0, 1.0);
#else
    return (settings.srgb_input != 0u) ? clamp(s, 0.0, 1.0) : EncodeSrgbExact(s);
#endif
}

float HudDiffAt(vec2 sample_uv) {
    const vec2 q = clamp(sample_uv, vec2(0.0), vec2(1.0));
    const vec3 q_post = SamplePostHudSrgbAt(q);
    const vec3 q_pre = clamp(textureLod(pre_hud_sdr_tex, q, 0.0).rgb, 0.0, 1.0);
    const vec3 d = abs(q_post - q_pre);
    return max(d.r, max(d.g, d.b));
}

// Closes thin 1D iso-contour rings inside opaque menus / pulsing selection highlights where a
// glowing UI gradient coincidentally crosses the exact RGB of the hidden 3D scene (`post ~= pre`,
// refs #98). Strictly requires BOTH opposite sides along X or Y to be solid UI, so open 3D
// gameplay pixels right next to HUD edges stay 100% untouched (`enc == 0`).
float CloseEnclosedUiMask(float base_ui_mask) {
    if (base_ui_mask >= 0.99) {
        return 1.0;
    }
    const vec2 tex_sz = max(vec2(textureSize(pre_hud_sdr_tex, 0)), vec2(1.0));
    const float res_s = max(tex_sz.y / 1080.0, 0.75);
    const vec2 s1 = (6.0 * res_s) / tex_sz;
    const float d_r1 = HudDiffAt(uv + vec2( s1.x, 0.0));
    const float d_l1 = HudDiffAt(uv + vec2(-s1.x, 0.0));
    const float d_d1 = HudDiffAt(uv + vec2(0.0,  s1.y));
    const float d_u1 = HudDiffAt(uv + vec2(0.0, -s1.y));
    const float any_inner = max(max(d_r1, d_l1), max(d_d1, d_u1));
    if (any_inner <= 2.5 / 255.0) {
        return base_ui_mask;
    }
    const vec2 s2 = (16.0 * res_s) / tex_sz;
    const float d_r2 = HudDiffAt(uv + vec2( s2.x, 0.0));
    const float d_l2 = HudDiffAt(uv + vec2(-s2.x, 0.0));
    const float d_d2 = HudDiffAt(uv + vec2(0.0,  s2.y));
    const float d_u2 = HudDiffAt(uv + vec2(0.0, -s2.y));
    const float enc_x = min(max(d_r1, d_r2), max(d_l1, d_l2));
    const float enc_y = min(max(d_d1, d_d2), max(d_u1, d_u2));
    const float enc = smoothstep(4.0 / 255.0, 10.0 / 255.0, max(enc_x, enc_y));
    return max(base_ui_mask, enc);
}

// Spatially verified translucent dark menu scrim detector (`post(q) ~= k * pre(q)` across a 4-tap
// neighborhood with uniform scalar attenuation `k in [0.18, 0.985]` and zero brightening):
// - Pure 3D gameplay pixels (`ui_mask == 0`) return 0 immediately (zero neighbor taps).
// - Uniform translucent dark veils behind `System -> Display` keep scaling live with
//   `HDR Paper White` via `scrim_nits` (strictly anchored to `hud_lin`, NEVER blending `hdr_scene`).
float ComputeMenuScrimMask(vec3 post_hud_srgb, vec3 pre_hud_srgb, float ui_mask) {
    if (ui_mask <= 0.0) {
        return 0.0;
    }
    const float pre_max = max(pre_hud_srgb.r, max(pre_hud_srgb.g, pre_hud_srgb.b));
    if (pre_max <= 0.02) {
        return 0.0;
    }
    const float pre_dot = dot(pre_hud_srgb, pre_hud_srgb);
    const float scrim_s = clamp(dot(post_hud_srgb, pre_hud_srgb) / max(pre_dot, 1e-5), 0.0, 1.0);
    if (scrim_s <= 0.18 || scrim_s >= 0.998) {
        return 0.0;
    }
    const vec3 scrim_res = abs(post_hud_srgb - pre_hud_srgb * scrim_s);
    const float scrim_err = max(scrim_res.r, max(scrim_res.g, scrim_res.b));
    float max_brighten = max(post_hud_srgb.r - pre_hud_srgb.r,
                             max(post_hud_srgb.g - pre_hud_srgb.g,
                                 post_hud_srgb.b - pre_hud_srgb.b));
    if (scrim_err >= 8.0 / 255.0 || max_brighten >= 4.0 / 255.0) {
        return 0.0;
    }

    const vec2 tex_sz = max(vec2(textureSize(pre_hud_sdr_tex, 0)), vec2(1.0));
    const vec2 step_uv = (6.0 * max(tex_sz.y / 1080.0, 0.75)) / tex_sz;
    const vec2 offsets[4] = vec2[4](
        vec2(step_uv.x, 0.0), vec2(-step_uv.x, 0.0),
        vec2(0.0, step_uv.y), vec2(0.0, -step_uv.y)
    );
    float nb_err = 0.0;
    for (int i = 0; i < 4; ++i) {
        const vec2 q_uv = clamp(uv + offsets[i], vec2(0.0), vec2(1.0));
        const vec3 q_post = SamplePostHudSrgbAt(q_uv);
        const vec3 q_pre = clamp(textureLod(pre_hud_sdr_tex, q_uv, 0.0).rgb, 0.0, 1.0);
        const vec3 q_res = abs(q_post - q_pre * scrim_s);
        nb_err = max(nb_err, max(q_res.r, max(q_res.g, q_res.b)));
        max_brighten = max(max_brighten, max(q_post.r - q_pre.r,
                                             max(q_post.g - q_pre.g, q_post.b - q_pre.b)));
    }

    return smoothstep(0.02, 0.05, pre_max) *
           smoothstep(0.18, 0.28, scrim_s) *
           (1.0 - smoothstep(0.985, 0.998, scrim_s)) *
           (1.0 - smoothstep(1.5 / 255.0, 4.0 / 255.0, max_brighten)) *
           (1.0 - smoothstep(3.0 / 255.0, 8.0 / 255.0, scrim_err)) *
           (1.0 - smoothstep(4.0 / 255.0, 10.0 / 255.0, nb_err));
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

        // Pixelwise Scaleform HUD / menu separation: pure 3D scene matches pre_hud bit-for-bit
        // (even after FXAA/SMAA/RCAS/blit, because pre_hud_sdr_tex is snapshotted right before HUD).
        const vec3 hud_diff = abs(post_hud_srgb - pre_hud_srgb);
        const float max_diff = max(hud_diff.r, max(hud_diff.g, hud_diff.b));
        const float raw_ui_mask = smoothstep(1.5 / 255.0, 5.0 / 255.0, max_diff);
        const float ui_mask = CloseEnclosedUiMask(raw_ui_mask);
        const float is_scrim = ComputeMenuScrimMask(post_hud_srgb, pre_hud_srgb, raw_ui_mask);

        const vec3 post_lut_srgb = ApplyGammaLut(post_hud_srgb);
        const vec3 hud_lin = DecodeGamma22(post_lut_srgb);

        const vec3 pre_lut_srgb = ApplyGammaLut(pre_hud_srgb);
        const vec3 pre_lin = DecodeGamma22(pre_hud_srgb);
        const vec3 pre_lut_lin = DecodeGamma22(pre_lut_srgb);

        // If FXAA/SMAA/RCAS ran downstream into pre_hud_sdr_tex, transfer exact AA coverage cleanly.
        if ((settings.hdr_flags & 4u) != 0u) {
            hdr_scene = BlendPostAaIntoNativeHdr(hdr_scene, pre_lin);
        } else if (settings.sharpen > 0.0) {
            // Sharpen strictly from pre_hud_sdr_tex onto hdr_scene; Scaleform HUD stays untouched.
            const vec3 pre_sharp_srgb = RcasPerceptualPreHud(pre_hud_srgb);
            const float l_orig = max(dot(pre_hud_srgb, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
            const float l_sharp = max(dot(pre_sharp_srgb, vec3(0.2126, 0.7152, 0.0722)), 0.0);
            const float rcas_gain = clamp(pow(l_sharp / l_orig, 2.2), 0.5, 2.0);
            const float m_hdr_rcas = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
            hdr_scene *= mix(rcas_gain, 1.0, smoothstep(1.5, 4.5, m_hdr_rcas));
        }

        // Apply Bloodborne's 1D Display Gamma LUT (in-game Brightness 0..10) to shadows & midtones,
        // while protecting emissive HDR highlights (>0.55) from being crushed when Brightness < 5
        // (e.g. OLED players using Brightness = 0 for deep blacks still get full 1000-nit Moon/fire!).
        const float l_pre = max(dot(pre_lin, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
        const float l_lut = max(dot(pre_lut_lin, vec3(0.2126, 0.7152, 0.0722)), 0.0);
        const float m_hdr = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
        const vec3 ch_ratio = clamp(pre_lut_lin / max(pre_lin, vec3(1e-4)), vec3(0.25), vec3(4.0));
        const float lum_ratio = clamp(l_lut / l_pre, 0.40, 2.0);
        const float hi_t = smoothstep(0.50, 1.10, m_hdr);
        const float hi_lum_scale = mix(lum_ratio, max(lum_ratio, 1.0), smoothstep(0.55, 1.15, m_hdr));
        const vec3 lut_scale = mix(ch_ratio, vec3(mix(hi_lum_scale, 1.0, smoothstep(1.5, 3.5, m_hdr))), hi_t);
        const float nz = smoothstep(0.0, 0.002, m_hdr);
        hdr_scene = mix(pre_lut_lin, hdr_scene * lut_scale, nz);

        // Expand true 16-bit FP16 highlights cleanly into display headroom via HDR Highlight Boost.
        hdr_scene = ExpandNativeHdrHighlights(hdr_scene, settings.hdr_highlight_boost,
                                              settings.hdr_paper_white, settings.hdr_peak_nits);

        color = vec4(FinalizeHdr10PQ(hdr_scene, hud_lin, ui_mask, is_scrim, 3u), 1.0);
        return;
    }
#endif
    if (settings.sharpen > 0.0) {
        texel.rgb = RcasPerceptual(clamp(texel.rgb, 0.0, 1.0));
    }
    texel.rgb = ApplyGammaLut(texel.rgb);
    if (settings.hdr == 2u) {
        const vec3 lin22 = DecodeGamma22(texel.rgb);
        const vec3 expanded = ExpandItmoHighlights(lin22, settings.hdr_highlight_boost,
                                                   settings.hdr_paper_white, settings.hdr_peak_nits);
        color = vec4(FinalizeHdr10PQ(expanded, lin22, 0.0, 0.0, 2u), 1.0);
        return;
    }
    if (settings.hdr == 4u) {
        const vec3 lin22 = DecodeGamma22(texel.rgb);
        color = vec4(FinalizeHdr10PQ(lin22, lin22, 1.0, 0.0, 4u), 1.0);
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
        const vec3 post_hud_srgb =
            (settings.srgb_input != 0u) ? clamp(texel.rgb, 0.0, 1.0) : EncodeSrgbExact(texel.rgb);
        const vec3 pre_hud_srgb = clamp(texture(pre_hud_sdr_tex, uv).rgb, 0.0, 1.0);
        vec3 hdr_scene = max(texture(native_hdr_tex, uv).rgb, vec3(0.0));

        const vec3 hud_diff = abs(post_hud_srgb - pre_hud_srgb);
        const float max_diff = max(hud_diff.r, max(hud_diff.g, hud_diff.b));
        const float raw_ui_mask = smoothstep(1.5 / 255.0, 5.0 / 255.0, max_diff);
        const float ui_mask = CloseEnclosedUiMask(raw_ui_mask);
        const float is_scrim = ComputeMenuScrimMask(post_hud_srgb, pre_hud_srgb, raw_ui_mask);

        const vec3 hud_lin = DecodeGamma22(post_hud_srgb);
        const vec3 pre_lin = DecodeGamma22(pre_hud_srgb);

        if ((settings.hdr_flags & 4u) != 0u) {
            hdr_scene = BlendPostAaIntoNativeHdr(hdr_scene, pre_lin);
        } else if (settings.sharpen > 0.0) {
            const vec3 pre_sharp_srgb = RcasPerceptualPreHud(pre_hud_srgb);
            const float l_orig = max(dot(pre_hud_srgb, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
            const float l_sharp = max(dot(pre_sharp_srgb, vec3(0.2126, 0.7152, 0.0722)), 0.0);
            const float rcas_gain = clamp(pow(l_sharp / l_orig, 2.2), 0.5, 2.0);
            const float m_hdr_rcas = max(hdr_scene.r, max(hdr_scene.g, hdr_scene.b));
            hdr_scene *= mix(rcas_gain, 1.0, smoothstep(1.5, 4.5, m_hdr_rcas));
        }

        hdr_scene = ExpandNativeHdrHighlights(hdr_scene, settings.hdr_highlight_boost,
                                              settings.hdr_paper_white, settings.hdr_peak_nits);

        color = vec4(FinalizeHdr10PQ(hdr_scene, hud_lin, ui_mask, is_scrim, 3u), 1.0);
        return;
    }
#endif
    if (settings.hdr == 2u) {
        vec3 lin22 = ToHdrLinear22(texel.rgb);
        if (settings.sharpen > 0.0) {
            lin22 = clamp(Rcas(clamp(lin22, 0.0, 1.0)), 0.0, 1.0);
        }
        const vec3 expanded = ExpandItmoHighlights(lin22, settings.hdr_highlight_boost,
                                                   settings.hdr_paper_white, settings.hdr_peak_nits);
        color = vec4(FinalizeHdr10PQ(expanded, lin22, 0.0, 0.0, 2u), texel.a);
        return;
    }
    if (settings.hdr == 4u) {
        const vec3 lin22 = ToHdrLinear22(texel.rgb);
        color = vec4(FinalizeHdr10PQ(lin22, lin22, 1.0, 0.0, 4u), texel.a);
        return;
    }
    texel.rgb = Linear(texel.rgb);
    if (settings.sharpen > 0.0) {
        texel.rgb = Rcas(clamp(texel.rgb, 0.0, 1.0));
    }
    color = vec4(Encode(texel.rgb), texel.a);
#endif
}
