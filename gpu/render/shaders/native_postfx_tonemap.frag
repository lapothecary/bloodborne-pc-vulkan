// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Post-Process — Step 1: Unified Tonemap + Original 3D LUT +
// True Black & Vibrance + Chromatic Aberration + Vignette + Auto-Exposure.
#version 460
precision highp float;
precision highp int;
layout(early_fragment_tests) in;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;
#ifdef BB_NATIVE_HDR_OUT
layout(location = 1) out vec4 frag_hdr1;
layout(location = 2) out vec4 frag_pre_hud2;
#endif

layout(set = 0, binding = 0) uniform texture2D hdr_scene;
layout(set = 0, binding = 1) uniform texture3D lut3d_tex;
layout(set = 0, binding = 2) uniform sampler linear_samp;
layout(set = 0, binding = 3, std430) readonly buffer ExposureStateBuffer {
    float adapted_exposure;
    float adapted_luma;
    float target_exposure;
    uint initialized;
} exp_state;

// Packed uniform block pushed via small stream/UBO binding 4 so push constants stay <= 128B.
layout(set = 0, binding = 4, std140) uniform PostFxParams {
    vec4 tone_params;     // x=exposure, y=inv_gamma, z=tone_factor, w=filmic_contrast
    vec4 scene_vig;       // x=inv_scene_lum_scale, y=vig_power, z=vig_tan_half_fov, w=aspect
    vec4 color_corr;      // x=hue_rad, y=saturation, z=value_scale, w=contrast
    vec4 ca_params;       // xy=lat_disp, zw=uni_disp
    vec4 bloom_params;    // x=bloom_intensity, y=heat_haze_str, z=time_sec, w=inv_out_h
    uvec4 flags_misc;     // x=flags, y=tone_type, z=ca_samples, w=frame_index
    vec4 hdr_params;      // x=x_anchor, y=slope_anchor, z=color_preserve, w=y_anchor
    vec4 bloom_extra;     // x=inv_luma_gamma (1/BloomLuminanceGamma), y=bloom_user_scale, z=ca_intensity, w=ca_falloff
} u;

layout(set = 0, binding = 5) uniform texture2D bloom_tex;
layout(set = 0, binding = 6) uniform texture2D depth_tex;

// flags bits:
//  bit 0: kLut3dEnabled
//  bit 1: kAutoExposureEnabled
//  bit 2: kCaEnabled
//  bit 3: kTrueBlackEnabled
//  bit 4: kBgraExport
//  bit 5: kBloomEnabled
//  bit 8: kHasDepth
//  bit 9: kCaClassicMode

float IgnNoise(vec2 px, uint frame_idx) {
    const vec2 p = px + vec2(float(frame_idx & 63u) * 5.588238, float(frame_idx & 63u) * 7.131917);
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

vec3 SampleBloomBicubic(vec2 uv_in) {
    // 4-tap fast GPU Cubic B-Spline (Sigg & Hadwiger, C2-continuous, strictly non-negative):
    // mathematically exact 16-tap cubic B-spline reconstruction in 4 hardware bilinear fetches,
    // eliminating blocky 4x4/2x2 diamond staircases along high-contrast silhouettes (hat vs Moon).
    const vec2 tex_size = max(vec2(textureSize(sampler2D(bloom_tex, linear_samp), 0)), vec2(1.0));
    const vec2 inv_size = 1.0 / tex_size;
    const vec2 tc = uv_in * tex_size - 0.5;
    const vec2 i0 = floor(tc);
    const vec2 f = tc - i0;
    const vec2 f2 = f * f;
    const vec2 f3 = f2 * f;

    const vec2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) * (1.0 / 6.0);
    const vec2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) * (1.0 / 6.0);
    const vec2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) * (1.0 / 6.0);
    const vec2 w3 = f3 * (1.0 / 6.0);

    const vec2 s0 = w0 + w1;
    const vec2 s1 = w2 + w3;
    const vec2 uv0 = clamp((i0 - 0.5 + w1 / s0) * inv_size, vec2(0.0), vec2(1.0));
    const vec2 uv1 = clamp((i0 + 1.5 + w3 / s1) * inv_size, vec2(0.0), vec2(1.0));

    const vec3 c00 = max(textureLod(sampler2D(bloom_tex, linear_samp), vec2(uv0.x, uv0.y), 0.0).rgb, vec3(0.0));
    const vec3 c10 = max(textureLod(sampler2D(bloom_tex, linear_samp), vec2(uv1.x, uv0.y), 0.0).rgb, vec3(0.0));
    const vec3 c01 = max(textureLod(sampler2D(bloom_tex, linear_samp), vec2(uv0.x, uv1.y), 0.0).rgb, vec3(0.0));
    const vec3 c11 = max(textureLod(sampler2D(bloom_tex, linear_samp), vec2(uv1.x, uv1.y), 0.0).rgb, vec3(0.0));
    return (c00 * s0.x + c10 * s1.x) * s0.y + (c01 * s0.x + c11 * s1.x) * s1.y;
}

vec2 ComputeCaHalfShift(vec2 base_uv, bool ca_on, bool ca_classic,
                        vec2 lat_disp, vec2 uni_disp,
                        float ca_intensity, float ca_falloff) {
    if (!ca_on || ca_intensity <= 1e-4 || (dot(lat_disp, lat_disp) + dot(uni_disp, uni_disp) < 1e-10)) {
        return vec2(0.0);
    }
    vec2 total_disp;
    if (ca_classic) {
        // Classic PS4 Yebis2 formula (boot.bin 0xc2ac90..0xc2b390) scaled by user intensity.
        total_disp = ((base_uv - vec2(0.5)) * lat_disp + uni_disp) * ca_intensity;
    } else {
        // Modern Optical Spectral Lens CA:
        // - Paraxial dead-zone in screen center (1-tap fast-path across ~60-65% of screen at default 0.55)
        // - Smooth radial lens power curve (t^power) from dead-zone edge to screen corners
        // - Aspect-invariant & ultrawide-safe (21:9 / 32:9 keep identical physical prism width to 16:9)
        // - Preserves scripted cutscene/frenzy uniform dispersion (uni_disp).
        const vec2 ndc = (base_uv - vec2(0.5)) * 2.0;
        const float r = length(ndc);
        const float falloff = clamp(ca_falloff, 0.0, 1.0);
        const float r_dead = mix(0.05, 0.58, falloff);
        const float power = mix(1.20, 3.20, falloff);
        const float lat_mag = max(abs(lat_disp.x), abs(lat_disp.y));
        vec2 radial_disp = vec2(0.0);
        if (r > r_dead && lat_mag > 1e-6) {
            const float t = clamp((r - r_dead) / max(1.0 - r_dead, 0.05), 0.0, 1.25);
            const float weight = pow(t, power);
            const float aspect = max(u.scene_vig.w, 0.5);
            const vec2 p_screen = vec2(ndc.x * aspect, ndc.y);
            const vec2 dir_px = p_screen / max(length(p_screen), 1e-4);
            // 16:9 physical edge baseline (0.85x of Yebis2 edge spread at 100%, invariant to aspect).
            const float mag_h = (0.5 * lat_mag * 1.7777778 * 0.85) * weight * ca_intensity;
            radial_disp = vec2(dir_px.x / aspect, dir_px.y) * mag_h;
        }
        total_disp = radial_disp + uni_disp * ca_intensity;
    }
    const vec2 half_shift = total_disp * 0.5;
    // Center-screen / sub-pixel CA fast-path (< 0.20 px half-shift -> 1 tap, zero visible difference).
    const vec2 shift_h = vec2(half_shift.x * u.scene_vig.w, half_shift.y);
    const float inv_h = u.bloom_params.w;
    if (dot(shift_h, shift_h) < (0.04 * inv_h * inv_h)) {
        return vec2(0.0);
    }
    return half_shift;
}

mediump vec3 SampleSceneWithCA(vec2 base_uv, vec2 half_shift, bool ca_classic, uint wave_samples) {
    if (dot(half_shift, half_shift) <= 0.0) {
        return max(textureLod(sampler2D(hdr_scene, linear_samp), base_uv, 0.0).rgb, vec3(0.0));
    }

    if (ca_classic) {
        // Exact PS4 Yebis2 3/5/7-tap spectral weight tables (boot.bin 0xc2ae44..0xc2af9f, sum == 1.0).
        if (wave_samples <= 3u) {
            const mediump float r = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).r;
            const mediump float g = textureLod(sampler2D(hdr_scene, linear_samp), base_uv, 0.0).g;
            const mediump float b = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).b;
            return max(vec3(r, g, b), vec3(0.0));
        }

        if (wave_samples < 7u) {
            const vec2 q_shift = half_shift * 0.5;
            const mediump vec3 s0 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
            const mediump vec3 s1 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
            const mediump vec3 s2 = max(textureLod(sampler2D(hdr_scene, linear_samp), base_uv,                               0.0).rgb, vec3(0.0));
            const mediump vec3 s3 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
            const mediump vec3 s4 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
            return vec3(
                s0.r * 0.5833333 + s1.r * 0.4166667,
                s1.g * 0.1666667 + s2.g * 0.6666667 + s3.g * 0.1666667,
                s3.b * 0.3333333 + s4.b * 0.6666667
            );
        }

        const vec2 q_shift = half_shift * 0.5;
        const vec2 t3_shift = half_shift * 1.5;
        const mediump vec3 s0 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + t3_shift,   0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s1 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s2 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s3 = max(textureLod(sampler2D(hdr_scene, linear_samp), base_uv,                               0.0).rgb, vec3(0.0));
        const mediump vec3 s4 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s5 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s6 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - t3_shift,   0.0, 1.0), 0.0).rgb, vec3(0.0));
        return vec3(
            s0.r * 0.1625 + s1.r * 0.5625 + s2.r * 0.25 + s6.r * 0.025,
            s2.g * 0.25   + s3.g * 0.50   + s4.g * 0.25,
            s4.b * 0.25   + s5.b * 0.50   + s6.b * 0.25
        );
    }

    // Modern Optical Lens adaptive continuous spectral prism (3 -> 5 -> 7 taps by exact pixel shift).
    // Channel weight sums == (1.0, 1.0, 1.0) for exact energy & white-balance preservation.
    const vec2 shift_h = vec2(half_shift.x * u.scene_vig.w, half_shift.y);
    const float shift_h2 = dot(shift_h, shift_h);
    const float inv_h2 = u.bloom_params.w * u.bloom_params.w;

    if (shift_h2 < (1.3225 * inv_h2)) {
        // Sub-pixel / ~1 px band: hardware bilinear makes 3-tap seamless, saving 2-4 texture fetches.
        const mediump float r = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).r;
        const mediump float g = textureLod(sampler2D(hdr_scene, linear_samp), base_uv, 0.0).g;
        const mediump float b = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).b;
        return max(vec3(r, g, b), vec3(0.0));
    }

    if (shift_h2 < (20.25 * inv_h2)) {
        // 5-tap continuous spectral prism (Red -> Orange -> Green -> Cyan -> Blue-Violet).
        const vec2 q_shift = half_shift * 0.5;
        const mediump vec3 s0 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s1 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s2 = max(textureLod(sampler2D(hdr_scene, linear_samp), base_uv,                               0.0).rgb, vec3(0.0));
        const mediump vec3 s3 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - q_shift,    0.0, 1.0), 0.0).rgb, vec3(0.0));
        const mediump vec3 s4 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
        return vec3(
            s0.r * 0.50 + s1.r * 0.42 + s2.r * 0.08,
            s1.g * 0.25 + s2.g * 0.50 + s3.g * 0.25,
            s2.b * 0.08 + s3.b * 0.42 + s4.b * 0.50
        );
    }

    // 7-tap continuous spectral prism for far corners / high intensity / cutscene frenzy (> 4.5 px).
    const vec2 s1_off = half_shift * (2.0 / 3.0);
    const vec2 s2_off = half_shift * (1.0 / 3.0);
    const mediump vec3 s0 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
    const mediump vec3 s1 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + s1_off,     0.0, 1.0), 0.0).rgb, vec3(0.0));
    const mediump vec3 s2 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + s2_off,     0.0, 1.0), 0.0).rgb, vec3(0.0));
    const mediump vec3 s3 = max(textureLod(sampler2D(hdr_scene, linear_samp), base_uv,                               0.0).rgb, vec3(0.0));
    const mediump vec3 s4 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - s2_off,     0.0, 1.0), 0.0).rgb, vec3(0.0));
    const mediump vec3 s5 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - s1_off,     0.0, 1.0), 0.0).rgb, vec3(0.0));
    const mediump vec3 s6 = max(textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).rgb, vec3(0.0));
    return vec3(
        s0.r * 0.34 + s1.r * 0.36 + s2.r * 0.22 + s3.r * 0.08,
        s1.g * 0.10 + s2.g * 0.25 + s3.g * 0.30 + s4.g * 0.25 + s5.g * 0.10,
        s3.b * 0.08 + s4.b * 0.22 + s5.b * 0.36 + s6.b * 0.34
    );
}

vec3 ApplyHueSatValContrast(vec3 c, vec4 cc) {
    // Only pay ALU cost when GPARAM actually deviates from identity (hue=0, sat=1, val=1, contrast=1).
    const float hue = cc.x;
    const float sat = cc.y;
    const float val = cc.z;
    const float contrast = cc.w;

    if (abs(hue) > 1e-4) {
        const float cosH = cos(hue);
        const float sinH = sin(hue);
        const vec3 k = vec3(0.57735027); // 1/sqrt(3)
        c = c * cosH + cross(k, c) * sinH + k * dot(k, c) * (1.0 - cosH);
    }
    if (abs(sat - 1.0) > 1e-4) {
        const float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
        c = mix(vec3(luma), c, sat);
    }
    if (abs(val - 1.0) > 1e-4) {
        c *= val;
    }
    if (abs(contrast - 1.0) > 1e-4) {
        c = (c - 0.5) * contrast + 0.5;
    }
    return clamp(c, 0.0, 1.0);
}

#ifdef BB_NATIVE_HDR_OUT
vec3 DecodeSrgb(vec3 encoded) {
    const vec3 e = clamp(encoded, 0.0, 1.0);
    const vec3 curve = pow(max(e + vec3(0.055), vec3(0.0)) / 1.055, vec3(2.4));
    return mix(curve, e / 12.92, lessThan(e, vec3(0.04045)));
}

vec3 GradeToSrgb(vec3 tm_in, bool lut3d_on, bool true_black_on) {
    vec3 tm_cc = ApplyHueSatValContrast(tm_in, u.color_corr);
    vec3 c = mix(vec3(0.0), exp2(u.tone_params.y * log2(max(tm_cc, vec3(2.38418579e-07)))),
                 greaterThan(tm_cc, vec3(0.0)));
    if (lut3d_on) {
        const vec3 lut_uv = fma(clamp(c, 0.0, 1.0), vec3(0.9375), vec3(0.03125));
        c = max(textureLod(sampler3D(lut3d_tex, linear_samp), lut_uv, 0.0).rgb, vec3(0.0));
    }
    if (true_black_on) {
        const float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
        const float shadow_weight = 1.0 - smoothstep(0.0, 0.22, luma);
        const float toe = 0.011 * shadow_weight;
        c = max(c - vec3(toe), vec3(0.0)) / max(1.0 - toe, 1e-4);
        const vec3 s_curve = c * c * (3.0 - 2.0 * c);
        c = mix(c, s_curve, 0.12);
        const float luma2 = dot(c, vec3(0.2126, 0.7152, 0.0722));
        const float max_c = max(c.r, max(c.g, c.b));
        const float min_c = min(c.r, min(c.g, c.b));
        const float sat = max_c - min_c;
        c = clamp(mix(vec3(luma2), c, 1.0 + 0.14 * (1.0 - sat)), 0.0, 1.0);
    }
    return clamp(c, 0.0, 1.0);
}

vec3 EvalUnclippedYebis(vec3 x, uint tone_type) {
    const float x_a = u.hdr_params.x;
    const float slope = u.hdr_params.y;
    const float y_a = u.hdr_params.w;
    vec3 t_val;
    if (tone_type == 0u) {
        t_val = max(x, vec3(0.0));
        return t_val;
    } else if (tone_type == 1u) {
        t_val = x / (vec3(1.0) + x);
    } else {
        const float tone_factor = max(u.tone_params.z, 1e-3);
        const float filmic_c = clamp(u.tone_params.w, 0.0, 1.0);
        const vec3 ex = exp2((-1.44269502 * tone_factor) * max(vec3(0.0), x));
        const vec3 tm_base = fma(vec3(-filmic_c), ex, vec3(1.0));
        t_val = clamp((tm_base * tm_base) * (vec3(1.0) - ex), 0.0, 1.0);
    }
    const vec3 lin_cont = vec3(y_a) + slope * (x - vec3(x_a));
    return mix(t_val, lin_cont, greaterThan(x, vec3(x_a)));
}
#endif

void main() {
    const uint flags = u.flags_misc.x;
    const bool lut3d_on = (flags & 1u) != 0u;
    const bool auto_exp_on = (flags & 2u) != 0u;
    const bool ca_on = (flags & 4u) != 0u;
    const bool true_black_on = (flags & 8u) != 0u;
    const bool bgra_export = (flags & 16u) != 0u;
    const bool bloom_on = (flags & 32u) != 0u;
    const bool has_depth = (flags & 256u) != 0u;
    const bool ca_classic = (flags & 512u) != 0u;

    // 1. Sample linear HDR scene (with optional Stage 2.1 Convective Fire Heat Haze + CA).
    vec2 scene_uv = uv;
    const float heat_str = u.bloom_params.y;
    if (bloom_on && heat_str > 0.001) {
        // Sample pure GXFfx fire-emission mask (bloom_tex.a = post-VFX HDR minus pre-VFX HDR)
        // strictly BELOW current pixel (heat rises UPWARD in UV -Y!).
        // Wet cobblestones, puddles, walls, and Sun/Moon skybox -> 0.0 -> 0% false distortion!
        const float h1 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.016), 0.0, 1.0), 0.0).a;
        const float h2 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.048), 0.0, 1.0), 0.0).a;
        const float h3 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.088), 0.0, 1.0), 0.0).a;
        const float h_src = h1 * 0.45 + h2 * 0.35 + h3 * 0.20;
        float h_energy = smoothstep(0.04, 0.40, h_src);
        if (h_energy > 0.005 && has_depth) {
            const float d0 = textureLod(sampler2D(depth_tex, linear_samp), uv, 0.0).r;
            const float d1 = textureLod(sampler2D(depth_tex, linear_samp), clamp(uv + vec2(0.0, 0.025), 0.0, 1.0), 0.0).r;
            const float d2 = textureLod(sampler2D(depth_tex, linear_samp), clamp(uv + vec2(0.0, 0.060), 0.0, 1.0), 0.0).r;
            const float d_min = min(d0, min(d1, d2));
            h_energy *= (1.0 - smoothstep(0.9975, 0.9994, d_min));
            if (d0 >= 0.9997 && d_min >= 0.9980) {
                h_energy = 0.0;
            }
        }
        if (h_energy > 0.005) {
            const float t_hh = u.bloom_params.z;
            const vec2 wp = vec2(uv.x * u.scene_vig.w * 26.0, uv.y * 22.0 + t_hh * 5.8);
            const float w1 = sin(wp.y + sin(wp.x * 0.75 + t_hh * 2.4) * 1.35);
            const float w2 = cos(wp.x * 1.35 + wp.y * 0.80 - t_hh * 3.3);
            const vec2 disp = vec2(w1 * 0.72 + w2 * 0.28, w2 * 0.32) * (h_energy * heat_str * 0.0018);
            scene_uv = clamp(uv + disp, 0.0, 1.0);
        }
    }
    const vec2 ca_half_shift = ComputeCaHalfShift(
        scene_uv, ca_on, ca_classic, u.ca_params.xy, u.ca_params.zw,
        u.bloom_extra.z, u.bloom_extra.w);
    mediump vec3 scene_rgb = SampleSceneWithCA(scene_uv, ca_half_shift, ca_classic, u.flags_misc.z);
    if (scene_uv != uv) {
        // Anti-bleed guard: prevent hot fire core pixels from smearing onto dark foreground silhouettes.
        const mediump vec3 orig_rgb = max(textureLod(sampler2D(hdr_scene, linear_samp), uv, 0.0).rgb, vec3(0.0));
        const mediump float l_orig = dot(orig_rgb, vec3(0.299, 0.587, 0.114));
        const mediump float l_dist = dot(scene_rgb, vec3(0.299, 0.587, 0.114));
        if (l_dist > l_orig * 2.2 + 0.45) {
            scene_rgb = orig_rgb;
        }
    }

    // 2. Exact PS4 Yebis2 Optical Vignette (natural cos^4(theta) = 1 / (1 + |d|^2)^2,
    //    u.scene_vig.z = vig_power * (tan(pi/8)*(1-fovDep) + fovDep*tan(fovY/2))).
    float vig = 1.0;
    if (u.scene_vig.y > 1e-4) {
        const vec2 ndc = uv * 2.0 - 1.0;
        const vec2 d = vec2(ndc.x * u.scene_vig.w, ndc.y) * u.scene_vig.z;
        const float inv_r2 = 1.0 / (1.0 + dot(d, d));
        vig = inv_r2 * inv_r2;
    }

    // 3. Exposure (true-dt Auto-Exposure SSBO or manual GPARAM exposure) * SceneLuminanceScale.
    const float exposure = (auto_exp_on && exp_state.initialized != 0u)
                               ? exp_state.adapted_exposure
                               : u.tone_params.x;
    const vec3 hdr = max(vec3(scene_rgb) * (exposure * u.scene_vig.x * vig), vec3(0.0));

    // 4. Exact Yebis2 Tone Mapping Curve (matches ps_5e67d866.frag / ps_5c02eaf8.frag).
    const uint tone_type = u.flags_misc.y;
    vec3 tm;
    if (tone_type == 0u) {
        // Linear
        tm = clamp(hdr, 0.0, 1.0);
    } else if (tone_type == 1u) {
        // Reinhard
        tm = hdr / (vec3(1.0) + hdr);
    } else {
        // Yebis2 Filmic / S-Curve Exponential (Bloodborne default):
        //   ex = exp(-tone_factor * max(hdr, 6.1035e-5))
        //   tm = (1 - filmic_contrast * ex)^2 * (1 - ex)
        const float tone_factor = max(u.tone_params.z, 1e-3);
        const float filmic_c = clamp(u.tone_params.w, 0.0, 1.0);
        const vec3 ex = exp2((-1.44269502 * tone_factor) * max(vec3(0.0), hdr));
        const vec3 tm_base = fma(vec3(-filmic_c), ex, vec3(1.0));
        tm = clamp((tm_base * tm_base) * (vec3(1.0) - ex), 0.0, 1.0);
    }

    // 4b. Exact PS4 Yebis2 Bloom Composite (DrawRectGPU_MadLumGammaTn, eboot.bin 0xc26ce0..0xc26f36
    //     & PS_MadLumGammaTn) followed by Post-Tonemap Screen-Blend (ps_5e67d866.frag:62-63 /
    //     ps_5c02eaf8.frag:79-80) with C2 Cubic B-Spline upsample (zero blocky halo steps).
    vec3 bloom_raw = vec3(0.0);
    if (bloom_on && u.bloom_params.x > 1e-5) {
        vec3 bloom_sum = SampleBloomBicubic(uv) * u.bloom_params.x;
        const float inv_blm_gamma = u.bloom_extra.x;
        if (abs(inv_blm_gamma - 1.0) > 1e-3) {
            const float blm_lum = (bloom_sum.r + bloom_sum.g + bloom_sum.b) * 0.333333343;
            if (blm_lum > 0.0) {
                const float lum_c = min(blm_lum, 64000.0);
                const float new_lum = exp2(log2(lum_c) * inv_blm_gamma);
                bloom_sum *= (new_lum / (blm_lum + 2.38418579e-7));
            }
        }
        bloom_raw = bloom_sum * (u.bloom_extra.y * vig);
        const vec3 blm = clamp(bloom_raw, 0.0, 1.0);
        tm = clamp(fma(-tm, blm, tm + blm), 0.0, 1.0);
    }
#ifdef BB_NATIVE_HDR_OUT
    const float tm_pre_cc_max = max(max(tm.r, tm.g), max(tm.b, 1e-4));
#endif

    // 5. Optional GPARAM HSV & Contrast Color Correction (applied before gamma, like Yebis2).
    tm = ApplyHueSatValContrast(tm, u.color_corr);

    // 6. Gamma Encode (pow(tm, 1.0 / gamma) matching ps_5e67d866.frag; highp guards dark shadows).
    vec3 c = mix(vec3(0.0), exp2(u.tone_params.y * log2(max(tm, vec3(2.38418579e-07)))),
                 greaterThan(tm, vec3(0.0)));

    // 7. Original FromSoftware 16x16x16 Biome 3D LUT (fused from Part D1 / ps_ed4c7668_lut3d.frag).
    if (lut3d_on) {
        const vec3 lut_uv = fma(clamp(c, 0.0, 1.0), vec3(0.9375), vec3(0.03125));
        c = max(textureLod(sampler3D(lut3d_tex, linear_samp), lut_uv, 0.0).rgb, vec3(0.0));
    }

    // 8. True Black / OLED Shadow De-Haze + Filmic S-Contrast + Skin/Blood-Safe Vibrance
    //    (1:1 with ps_ed4c7668_lut3d.frag).
    if (true_black_on) {
        const float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
        const float shadow_weight = 1.0 - smoothstep(0.0, 0.22, luma);
        const float toe = 0.011 * shadow_weight;
        c = max(c - vec3(toe), vec3(0.0)) / max(1.0 - toe, 1e-4);
        const vec3 s_curve = c * c * (3.0 - 2.0 * c);
        c = mix(c, s_curve, 0.12);
        const float luma2 = dot(c, vec3(0.2126, 0.7152, 0.0722));
        const float max_c = max(c.r, max(c.g, c.b));
        const float min_c = min(c.r, min(c.g, c.b));
        const float sat = max_c - min_c;
        c = clamp(mix(vec3(luma2), c, 1.0 + 0.14 * (1.0 - sat)), 0.0, 1.0);
    }

    // 9. Triangular Interleaved Gradient Noise Dither (+/- 0.5/255) to eliminate 8-bit shadow banding.
    const float n1 = IgnNoise(gl_FragCoord.xy, u.flags_misc.w);
    const float n2 = IgnNoise(gl_FragCoord.xy + vec2(17.0, 31.0), u.flags_misc.w + 1u);
    const float tri_dither = (n1 - n2) * (0.5 / 255.0);
    const vec3 c_out = mix(vec3(0.0), clamp(c + vec3(tri_dither), 0.0, 1.0),
                           greaterThan(c, vec3(0.0)));

    frag_color0 = vec4(bgra_export ? c_out.bgr : c_out, 1.0);

#ifdef BB_NATIVE_HDR_OUT
    frag_pre_hud2 = vec4(c_out, 1.0);
    const vec3 sdr_lin = DecodeSrgb(c);
    const vec3 hdr_c1 = EvalUnclippedYebis(hdr + bloom_raw, tone_type);
    const float m_c1 = max(hdr_c1.r, max(hdr_c1.g, hdr_c1.b));
    const float x_a = u.hdr_params.x;
    vec3 hdr_lin709 = sdr_lin;
    if (m_c1 > x_a + 1e-4) {
        const float gain = max(m_c1 / tm_pre_cc_max, 1.0);
        const vec3 scaled_sdr = sdr_lin * gain;
        const float norm_scale = max(m_c1, 1.0);
        const vec3 norm_lin = clamp(hdr_c1 / norm_scale, 0.0, 1.0);
        vec3 chroma_hdr = DecodeSrgb(GradeToSrgb(norm_lin, lut3d_on, true_black_on)) * norm_scale;
        // Gentle optical incandescent core desaturation only for extreme >6x paper-white cores.
        const float incand = clamp((m_c1 - 6.0) / 24.0, 0.0, 0.30);
        const float c_luma = dot(chroma_hdr, vec3(0.2126, 0.7152, 0.0722));
        chroma_hdr = mix(chroma_hdr, vec3(max(c_luma, m_c1 * 0.55)), incand);
        const float w_hi = smoothstep(x_a, x_a + 0.55, m_c1);
        const float cp = clamp(u.hdr_params.z, 0.0, 1.0) * w_hi;
        hdr_lin709 = clamp(mix(scaled_sdr, chroma_hdr, cp), vec3(0.0), vec3(1000.0));
    }
    frag_hdr1 = vec4(hdr_lin709, 1.0);
#endif
}
