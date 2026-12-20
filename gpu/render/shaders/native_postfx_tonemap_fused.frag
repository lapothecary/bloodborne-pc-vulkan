// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Post-Process — Fused 3-in-1 Full-Res Pass:
// MotionBlur (Bilateral IGN) + DoF Bilateral Composite + Tonemap + Bloom + 3D LUT +
// Vignette + Auto-Exposure + True Black + IGN Dither in a single full-res pass.
// Eliminates two 29.5 MiB full-res FP16 intermediate targets (mb_color_img, dof_color_img),
// ~118 MiB/frame of VRAM bandwidth, and 2 full-screen barriers with 100% crisp pixel parity.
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
layout(set = 0, binding = 6) uniform texture2D vel_map;
layout(set = 0, binding = 7) uniform texture2D tile_max_tex;
layout(set = 0, binding = 8) uniform texture2D depth_tex;
layout(set = 0, binding = 9) uniform texture2D bokeh_tex;
layout(set = 0, binding = 10) uniform texture2D coc_tex;

layout(set = 0, binding = 11, std140) uniform DofUbo {
    vec4 clip_phys;   // x=nearZ, y=farZ, z=focusDist, w=physCocFactor
    vec4 near_params; // x=nearStart, y=nearEnd, z=nearCocUv, w=negCocScale
    vec4 far_params;  // x=farStart,  y=farEnd,  z=farCocUv,  w=posCocScale
    vec4 misc_params; // x=farCutoff, y=maxCocUv, z=aspect, w=dofScale
    uvec4 dims_flags; // x=half_w, y=half_h, z=full_w, w=full_h
    uvec4 mode_flags; // x=flags (bit0=custom, bit1=nearCust, bit2=farCust, bit3=autoFocus, bit4=trueDist), y=frame_index, z=0, w=0
    vec4 depth_jitter; // xy=render-pixel jitter of depth_tex, z=dof_dist_scale (1.0=Original), w=dof_strength
} dof_u;

layout(push_constant) uniform FusedPostPush {
    uint width;
    uint height;
    float inv_vel_w;
    float inv_vel_h;
} pc;

// flags bits:
//  bit 0: kLut3dEnabled
//  bit 1: kAutoExposureEnabled
//  bit 2: kCaEnabled (fused with DoF when mb_on == false)
//  bit 3: kTrueBlackEnabled
//  bit 4: kBgraExport
//  bit 5: kBloomEnabled
//  bit 6: kMbFused
//  bit 7: kDofFused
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

float LinearizeDepth(float d_raw) {
    const float n = dof_u.clip_phys.x;
    const float f = dof_u.clip_phys.y;
    const float denom = max(f - clamp(d_raw, 0.0, 1.0) * (f - n), 1e-4);
    return (n * f) / denom;
}

float ResolveFocusDistance(float static_focus) {
    if ((dof_u.mode_flags.x & 8u) == 0u) {
        return static_focus;
    }
    const ivec2 dim = textureSize(sampler2D(depth_tex, linear_samp), 0);
    const ivec2 dmax = max(dim - ivec2(1), ivec2(0));
    const ivec2 c = dim / 2;
    const ivec2 off = max(dim / 40, ivec2(1));
    float z0 = LinearizeDepth(texelFetch(sampler2D(depth_tex, linear_samp), clamp(c, ivec2(0), dmax), 0).r);
    float z1 = LinearizeDepth(texelFetch(sampler2D(depth_tex, linear_samp), clamp(c + ivec2(-off.x, 0), ivec2(0), dmax), 0).r);
    float z2 = LinearizeDepth(texelFetch(sampler2D(depth_tex, linear_samp), clamp(c + ivec2( off.x, 0), ivec2(0), dmax), 0).r);
    float z3 = LinearizeDepth(texelFetch(sampler2D(depth_tex, linear_samp), clamp(c + ivec2(0, -off.y), ivec2(0), dmax), 0).r);
    float z4 = LinearizeDepth(texelFetch(sampler2D(depth_tex, linear_samp), clamp(c + ivec2(0,  off.y), ivec2(0), dmax), 0).r);
    float t;
    t = min(z0, z1); z1 = max(z0, z1); z0 = t;
    t = min(z2, z3); z3 = max(z2, z3); z2 = t;
    t = min(z0, z2); z2 = max(z0, z2); z0 = t;
    t = min(z1, z3); z3 = max(z1, z3); z1 = t;
    t = min(z1, z4); z4 = max(z1, z4); z1 = t;
    t = min(z1, z2); z2 = max(z1, z2); z1 = t;
    return clamp(min(z2, z4), 0.5, 500.0);
}

float EvalSignedCocAtLinearZ(float linear_z, float focus, float phys_factor) {
    const uint flags = dof_u.mode_flags.x;
    const bool custom_on = (flags & 1u) != 0u;
    const bool near_cust = (flags & 2u) != 0u;
    const bool far_cust  = (flags & 4u) != 0u;

    const float base_coc = phys_factor * (linear_z - focus) / max(linear_z, 0.05);

    float coc = base_coc;
    if (custom_on) {
        if (!near_cust) {
            coc = far_cust ? min(base_coc, 0.0) : base_coc;
            if (coc < 0.0) {
                coc *= dof_u.near_params.w;
            }
        } else {
            coc = 0.0;
            if (linear_z < dof_u.near_params.y) {
                const float span = max(dof_u.near_params.y - dof_u.near_params.x, 1e-4);
                const float t_near = clamp((linear_z - dof_u.near_params.x) / span, 0.0, 1.0);
                coc = -((1.0 - t_near) * dof_u.near_params.z) * dof_u.near_params.w;
            }
        }
        if (far_cust && linear_z > dof_u.far_params.x) {
            const float span = max(dof_u.far_params.y - dof_u.far_params.x, 1e-4);
            const float t_far = clamp((linear_z - dof_u.far_params.x) / span, 0.0, 1.0);
            coc = t_far * dof_u.far_params.z;
        }
        if (coc > 0.0) {
            coc *= dof_u.far_params.w;
        }
        if (dof_u.misc_params.x > 0.0 && linear_z > dof_u.misc_params.x) {
            coc = 0.0;
        }
    }
    return clamp(coc, -dof_u.misc_params.y, dof_u.misc_params.y);
}

float ComputeSignedCocFromRawDepth(float d_raw, float focus, float phys_factor) {
    const uint flags = dof_u.mode_flags.x;
    const float dist_scale = max(dof_u.depth_jitter.z, 0.05);
    if ((flags & 1u) == 0u || (flags & 16u) != 0u) {
        return EvalSignedCocAtLinearZ(LinearizeDepth(d_raw) / dist_scale, focus, phys_factor);
    }
    // Exact PS4 Yebis2 2048-entry raw-Z CustomDof LUT (`eboot.bin` GXYebisPostProcessDirector).
    float d_eff = clamp(d_raw, 0.0, 1.0);
    if (abs(dist_scale - 1.0) > 1e-4) {
        const float n = dof_u.clip_phys.x;
        const float f = dof_u.clip_phys.y;
        const float z_eff = clamp(LinearizeDepth(d_eff) / dist_scale, n, f);
        d_eff = clamp((f * (z_eff - n)) / max(z_eff * (f - n), 1e-5), 0.0, 1.0);
    }
    const float idx_f = d_eff * 2047.0;
    const float i0 = floor(idx_f);
    const float i1 = min(i0 + 1.0, 2047.0);
    const float frac = idx_f - i0;
    const float nd0 = (i0 > 2045.5) ? 1.0 : (i0 * (1.0 / 2047.0));
    const float nd1 = (i1 > 2045.5) ? 1.0 : (i1 * (1.0 / 2047.0));
    const float c0 = EvalSignedCocAtLinearZ(LinearizeDepth(nd0), focus, phys_factor);
    const float c1 = EvalSignedCocAtLinearZ(LinearizeDepth(nd1), focus, phys_factor);
    return mix(c0, c1, frac);
}

mediump vec3 EvalMotionBlur(vec2 sample_uv, ivec2 sample_px, bool use_uv_filter, bool mb_on) {
    const mediump vec3 center_rgb = use_uv_filter
        ? max(textureLod(sampler2D(hdr_scene, linear_samp), sample_uv, 0.0).rgb, vec3(0.0))
        : max(texelFetch(sampler2D(hdr_scene, linear_samp), sample_px, 0).rgb, vec3(0.0));
    if (!mb_on) {
        return center_rgb;
    }

    // Exact 3x3 32x32-tile max velocity via 4 L1-cached hardware textureGather calls.
    // All threads in a 32x32 tile read identical values -> zero warp divergence on static tiles!
    const ivec2 tile_dim = textureSize(sampler2D(tile_max_tex, linear_samp), 0);
    const vec2 inv_tile = 1.0 / max(vec2(tile_dim), vec2(1.0));
    const vec2 bt = vec2(sample_px >> 5);
    const vec4 g0 = textureGather(sampler2D(tile_max_tex, linear_samp), bt * inv_tile, 0);
    const vec4 g1 = textureGather(sampler2D(tile_max_tex, linear_samp), (bt + vec2(1.0, 0.0)) * inv_tile, 0);
    const vec4 g2 = textureGather(sampler2D(tile_max_tex, linear_samp), (bt + vec2(0.0, 1.0)) * inv_tile, 0);
    const vec4 g3 = textureGather(sampler2D(tile_max_tex, linear_samp), (bt + vec2(1.0, 1.0)) * inv_tile, 0);
    const vec4 gm = max(max(g0, g1), max(g2, g3));
    const float tile_max_v = max(max(gm.x, gm.y), max(gm.z, gm.w));
    if (tile_max_v < 0.40) {
        return center_rgb;
    }

    const vec2 res = vec2(float(pc.width), float(pc.height));
    const vec4 center_v = textureLod(sampler2D(vel_map, linear_samp), sample_uv, 0.0);
    const vec2 v_center = center_v.xy;
    const float d_center = center_v.z;
    const float center_px_len = length(v_center * res);

    vec2 v_dom = v_center;
    float d_dom = d_center;
    float obj_dom = center_v.w;
    if (tile_max_v > center_px_len + 0.5) {
        float max_len_sq = dot(v_center, v_center);
        const vec2 dilate_step = vec2(pc.inv_vel_w, pc.inv_vel_h) * 4.0;
        const vec2 kCross[4] = vec2[4](
            vec2(-1.0,  0.0), vec2(1.0, 0.0), vec2(0.0, -1.0), vec2(0.0, 1.0)
        );
        for (int k = 0; k < 4; ++k) {
            const vec4 n = textureLod(sampler2D(vel_map, linear_samp),
                                      clamp(sample_uv + kCross[k] * dilate_step, 0.0, 1.0), 0.0);
            const float l2 = dot(n.xy, n.xy);
            if (l2 > max_len_sq) {
                max_len_sq = l2;
                v_dom = n.xy;
                d_dom = n.z;
                obj_dom = n.w;
            }
        }
    }

    const float dom_px_len = length(v_dom * res);
    if (dom_px_len < 0.45) {
        return center_rgb;
    }

    vec2 blur_vel = v_center;
    if (dom_px_len > center_px_len + 0.5) {
        if (obj_dom > 0.5 && (d_dom <= d_center + 0.0025)) {
            blur_vel = v_dom;
        } else if (d_dom <= d_center + 0.0008) {
            blur_vel = v_dom;
        }
    }

    const float blur_px_len = length(blur_vel * res);
    if (blur_px_len < 0.45) {
        return center_rgb;
    }

    const float jitter = IgnNoise(vec2(sample_px), u.flags_misc.w) - 0.5;
    const int kHalfTaps = (blur_px_len < 3.0) ? 2
                        : (blur_px_len < 7.0) ? 4
                        : (blur_px_len < 14.0) ? 6
                                               : 8;
    const float inv_taps = 1.0 / float(kHalfTaps);

    mediump vec3 accum = center_rgb * 0.5;
    mediump float w_sum = 0.5;

    for (int i = 0; i < kHalfTaps; ++i) {
        const float t = (float(i) + 0.5 + jitter) * inv_taps;
        const vec2 off = blur_vel * (0.5 * t);
        const float t_blur = t * blur_px_len;
        const mediump float center_covers = clamp((center_px_len - t_blur) * 0.5 + 1.0, 0.0, 1.0);

        {
            const vec2 suv = clamp(sample_uv + off, 0.0, 1.0);
            const vec4 sv = textureLod(sampler2D(vel_map, linear_samp), suv, 0.0);
            const mediump vec3 sc = max(textureLod(sampler2D(hdr_scene, linear_samp), suv, 0.0).rgb, vec3(0.0));
            const float s_len = length(sv.xy * res);
            const mediump float fg = clamp((d_center - sv.z) * 400.0 + 1.0, 0.0, 1.0);
            const mediump float bg = clamp((sv.z - d_center) * 400.0 + 1.0, 0.0, 1.0);
            const mediump float sample_covers = clamp((s_len - t_blur) * 0.5 + 1.0, 0.0, 1.0);
            const mediump float w = max(fg * sample_covers, bg * center_covers);
            accum += sc * w;
            w_sum += w;
        }
        {
            const vec2 suv = clamp(sample_uv - off, 0.0, 1.0);
            const vec4 sv = textureLod(sampler2D(vel_map, linear_samp), suv, 0.0);
            const mediump vec3 sc = max(textureLod(sampler2D(hdr_scene, linear_samp), suv, 0.0).rgb, vec3(0.0));
            const float s_len = length(sv.xy * res);
            const mediump float fg = clamp((d_center - sv.z) * 400.0 + 1.0, 0.0, 1.0);
            const mediump float bg = clamp((sv.z - d_center) * 400.0 + 1.0, 0.0, 1.0);
            const mediump float sample_covers = clamp((s_len - t_blur) * 0.5 + 1.0, 0.0, 1.0);
            const mediump float w = max(fg * sample_covers, bg * center_covers);
            accum += sc * w;
            w_sum += w;
        }
    }
    return accum / max(w_sum, 1e-4);
}

mediump vec3 EvalDofComposite(vec2 sample_uv, ivec2 sample_px, mediump vec3 sharp_rgb, bool dof_on) {
    if (!dof_on) {
        return sharp_rgb;
    }

    const ivec2 depth_dim = textureSize(sampler2D(depth_tex, linear_samp), 0);
    const ivec2 depth_max = max(depth_dim - ivec2(1), ivec2(0));
    const bool reduced_or_jittered =
        (depth_dim.x < int(dof_u.dims_flags.z)) || (depth_dim.y < int(dof_u.dims_flags.w)) ||
        (dot(dof_u.depth_jitter.xy, dof_u.depth_jitter.xy) > 1e-6);

    const float static_focus = max(dof_u.clip_phys.z, 0.05);
    const float eff_focus = ResolveFocusDistance(static_focus);
    const float eff_phys_factor = dof_u.clip_phys.w * (static_focus / max(eff_focus, 0.25));

    float full_coc;
    float coc_closest;
    float coc_max;
    if (!reduced_or_jittered) {
        const float d_raw = texelFetch(sampler2D(depth_tex, linear_samp), sample_px, 0).r;
        full_coc = ComputeSignedCocFromRawDepth(d_raw, eff_focus, eff_phys_factor);
        coc_closest = full_coc;
        coc_max = full_coc;
    } else {
        const vec2 dpos = sample_uv * vec2(depth_dim) + dof_u.depth_jitter.xy - 0.5;
        const ivec2 d0 = clamp(ivec2(floor(dpos)), ivec2(0), depth_max);
        const ivec2 d1 = min(d0 + ivec2(1, 0), depth_max);
        const ivec2 d2 = min(d0 + ivec2(0, 1), depth_max);
        const ivec2 d3 = min(d0 + ivec2(1, 1), depth_max);
        const vec2 df = clamp(dpos - vec2(d0), 0.0, 1.0);
        const float dw0 = (1.0 - df.x) * (1.0 - df.y);
        const float dw1 = df.x * (1.0 - df.y);
        const float dw2 = (1.0 - df.x) * df.y;
        const float dw3 = df.x * df.y;
        const float rd0 = texelFetch(sampler2D(depth_tex, linear_samp), d0, 0).r;
        const float rd1 = texelFetch(sampler2D(depth_tex, linear_samp), d1, 0).r;
        const float rd2 = texelFetch(sampler2D(depth_tex, linear_samp), d2, 0).r;
        const float rd3 = texelFetch(sampler2D(depth_tex, linear_samp), d3, 0).r;
        const float dc0 = ComputeSignedCocFromRawDepth(rd0, eff_focus, eff_phys_factor);
        const float dc1 = ComputeSignedCocFromRawDepth(rd1, eff_focus, eff_phys_factor);
        const float dc2 = ComputeSignedCocFromRawDepth(rd2, eff_focus, eff_phys_factor);
        const float dc3 = ComputeSignedCocFromRawDepth(rd3, eff_focus, eff_phys_factor);
        full_coc = dc0 * dw0 + dc1 * dw1 + dc2 * dw2 + dc3 * dw3;
        coc_max = max(max(dc0, dc1), max(dc2, dc3));
        float d_min_raw = min(min(rd0, rd1), min(rd2, rd3));
        if (coc_max > 0.00090 &&
            (depth_dim.x < int(dof_u.dims_flags.z) || depth_dim.y < int(dof_u.dims_flags.w))) {
            const ivec2 dc = clamp(ivec2(round(dpos)), ivec2(0), depth_max);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2(-1,  0), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 1,  0), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 0, -1), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 0,  1), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2(-2,  0), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 2,  0), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 0, -2), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 0,  2), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2(-1, -1), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 1, -1), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2(-1,  1), ivec2(0), depth_max), 0).r);
            d_min_raw = min(d_min_raw, texelFetch(sampler2D(depth_tex, linear_samp), clamp(dc + ivec2( 1,  1), ivec2(0), depth_max), 0).r);
        }
        coc_closest = ComputeSignedCocFromRawDepth(d_min_raw, eff_focus, eff_phys_factor);
    }

    if (full_coc > -0.00018 && full_coc < 0.00018 &&
        !(reduced_or_jittered && coc_max > 0.00090)) {
        const float near_bleed_probe = textureLod(sampler2D(bokeh_tex, linear_samp), sample_uv, 0.0).a;
        if (near_bleed_probe < 1e-4) {
            return sharp_rgb;
        }
    }

    const vec2 half_pos = sample_uv * vec2(dof_u.dims_flags.xy) - 0.5;
    const ivec2 half_max = ivec2(int(dof_u.dims_flags.x) - 1, int(dof_u.dims_flags.y) - 1);
    const ivec2 h0 = clamp(ivec2(floor(half_pos)), ivec2(0), half_max);
    const ivec2 h1 = min(h0 + ivec2(1, 0), half_max);
    const ivec2 h2 = min(h0 + ivec2(0, 1), half_max);
    const ivec2 h3 = min(h0 + ivec2(1, 1), half_max);
    const vec2 f = clamp(half_pos - vec2(h0), 0.0, 1.0);
    const float b0 = (1.0 - f.x) * (1.0 - f.y);
    const float b1 = f.x * (1.0 - f.y);
    const float b2 = (1.0 - f.x) * f.y;
    const float b3 = f.x * f.y;

    const mediump vec4 bk0 = texelFetch(sampler2D(bokeh_tex, linear_samp), h0, 0);
    const mediump vec4 bk1 = texelFetch(sampler2D(bokeh_tex, linear_samp), h1, 0);
    const mediump vec4 bk2 = texelFetch(sampler2D(bokeh_tex, linear_samp), h2, 0);
    const mediump vec4 bk3 = texelFetch(sampler2D(bokeh_tex, linear_samp), h3, 0);

    const float c0 = texelFetch(sampler2D(coc_tex, linear_samp), h0, 0).a;
    const float c1 = texelFetch(sampler2D(coc_tex, linear_samp), h1, 0).a;
    const float c2 = texelFetch(sampler2D(coc_tex, linear_samp), h2, 0).a;
    const float c3 = texelFetch(sampler2D(coc_tex, linear_samp), h3, 0).a;

    const mediump float cov0 = exp(-abs(c0 - full_coc) * 1800.0);
    const mediump float cov1 = exp(-abs(c1 - full_coc) * 1800.0);
    const mediump float cov2 = exp(-abs(c2 - full_coc) * 1800.0);
    const mediump float cov3 = exp(-abs(c3 - full_coc) * 1800.0);
    const mediump float far_cov = b0 * cov0 + b1 * cov1 + b2 * cov2 + b3 * cov3;

    const mediump float w0 = b0 * max(float(bk0.a), float(cov0));
    const mediump float w1 = b1 * max(float(bk1.a), float(cov1));
    const mediump float w2 = b2 * max(float(bk2.a), float(cov2));
    const mediump float w3 = b3 * max(float(bk3.a), float(cov3));
    const mediump float w_sum = w0 + w1 + w2 + w3;
    const mediump vec4 bokeh = (w_sum > 1e-4)
        ? ((bk0 * w0 + bk1 * w1 + bk2 * w2 + bk3 * w3) / w_sum)
        : (bk0 * b0 + bk1 * b1 + bk2 * b2 + bk3 * b3);

    if (reduced_or_jittered && (coc_max - coc_closest) > 0.00045 &&
        coc_closest > -0.00035 && coc_closest < 0.00065 && coc_max > 0.00090) {
        const mediump vec3 bk_rgb = max(bokeh.rgb, vec3(0.0));
        const mediump float l_sharp = dot(sharp_rgb, vec3(0.2126, 0.7152, 0.0722));
        const mediump float l_bokeh = dot(bk_rgb, vec3(0.2126, 0.7152, 0.0722));
        const mediump float col_diff = length(sharp_rgb - bk_rgb) / max(max(l_sharp, l_bokeh), 0.04);
        const float fg_snap = smoothstep(0.14, 0.36, float(col_diff));
        full_coc = mix(full_coc, coc_closest, fg_snap);
    }

    const mediump float far_blend =
        smoothstep(0.00018, 0.00145, max(full_coc, 0.0)) * smoothstep(0.02, 0.25, far_cov);
    const mediump float near_self = smoothstep(0.00018, 0.00135, max(-full_coc, 0.0));
    const mediump float blend = clamp(max(far_blend, max(near_self, bokeh.a)), 0.0, 1.0);
    return mix(sharp_rgb, max(bokeh.rgb, vec3(0.0)), blend);
}

vec2 ComputeCaHalfShift(vec2 base_uv, bool ca_on, bool ca_classic,
                        vec2 lat_disp, vec2 uni_disp,
                        float ca_intensity, float ca_falloff) {
    if (!ca_on || ca_intensity <= 1e-4 || (dot(lat_disp, lat_disp) + dot(uni_disp, uni_disp) < 1e-10)) {
        return vec2(0.0);
    }
    vec2 total_disp;
    if (ca_classic) {
        total_disp = ((base_uv - vec2(0.5)) * lat_disp + uni_disp) * ca_intensity;
    } else {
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
            const float mag_h = (0.5 * lat_mag * 1.7777778 * 0.85) * weight * ca_intensity;
            radial_disp = vec2(dir_px.x / aspect, dir_px.y) * mag_h;
        }
        total_disp = radial_disp + uni_disp * ca_intensity;
    }
    const vec2 half_shift = total_disp * 0.5;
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

    const vec2 shift_h = vec2(half_shift.x * u.scene_vig.w, half_shift.y);
    const float shift_h2 = dot(shift_h, shift_h);
    const float inv_h2 = u.bloom_params.w * u.bloom_params.w;

    if (shift_h2 < (1.3225 * inv_h2)) {
        const mediump float r = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv + half_shift, 0.0, 1.0), 0.0).r;
        const mediump float g = textureLod(sampler2D(hdr_scene, linear_samp), base_uv, 0.0).g;
        const mediump float b = textureLod(sampler2D(hdr_scene, linear_samp), clamp(base_uv - half_shift, 0.0, 1.0), 0.0).b;
        return max(vec3(r, g, b), vec3(0.0));
    }

    if (shift_h2 < (20.25 * inv_h2)) {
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
    const float hue = cc.x;
    const float sat = cc.y;
    const float val = cc.z;
    const float contrast = cc.w;

    if (abs(hue) > 1e-4) {
        const float cosH = cos(hue);
        const float sinH = sin(hue);
        const vec3 k = vec3(0.57735027);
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
    const bool mb_on = (flags & 64u) != 0u;
    const bool dof_on = (flags & 128u) != 0u;
    const bool has_depth = (flags & 256u) != 0u;
    const bool ca_classic = (flags & 512u) != 0u;

    const ivec2 max_px = ivec2(int(pc.width) - 1, int(pc.height) - 1);
    const ivec2 center_px = clamp(ivec2(gl_FragCoord.xy), ivec2(0), max_px);

    // 1. Optional Convective Fire Heat Haze displacement.
    vec2 scene_uv = uv;
    const float heat_str = u.bloom_params.y;
    if (bloom_on && heat_str > 0.001) {
        const float h1 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.016), 0.0, 1.0), 0.0).a;
        const float h2 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.048), 0.0, 1.0), 0.0).a;
        const float h3 = textureLod(sampler2D(bloom_tex, linear_samp), clamp(uv + vec2(0.0, 0.088), 0.0, 1.0), 0.0).a;
        const float h_src = h1 * 0.45 + h2 * 0.35 + h3 * 0.20;
        float h_energy = smoothstep(0.04, 0.40, h_src);
        if (h_energy > 0.005 && has_depth) {
            // Physical sky/distance gate: Sun/Moon/God-Rays sit on the infinite skybox (>65m),
            // whereas real fires/torches/braziers (even held up against the sky) always have a
            // solid emitter within ~35-65m at or directly beneath the rising heat plume.
            const float d0 = textureLod(sampler2D(depth_tex, linear_samp), uv, 0.0).r;
            const float d1 = textureLod(sampler2D(depth_tex, linear_samp), clamp(uv + vec2(0.0, 0.025), 0.0, 1.0), 0.0).r;
            const float d2 = textureLod(sampler2D(depth_tex, linear_samp), clamp(uv + vec2(0.0, 0.060), 0.0, 1.0), 0.0).r;
            const float z_min = LinearizeDepth(min(d0, min(d1, d2)));
            h_energy *= (1.0 - smoothstep(32.0, 65.0, z_min));
            if (d0 >= 0.9997 && z_min > 35.0) {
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

    const bool haze_displaced = (scene_uv != uv);
    const ivec2 sample_px = haze_displaced
        ? clamp(ivec2(scene_uv * vec2(float(pc.width), float(pc.height))), ivec2(0), max_px)
        : center_px;

    const vec2 ca_half_shift = (!mb_on && ca_on)
        ? ComputeCaHalfShift(scene_uv, true, ca_classic, u.ca_params.xy, u.ca_params.zw,
                             u.bloom_extra.z, u.bloom_extra.w)
        : vec2(0.0);
    const mediump vec3 base_rgb = (!mb_on && ca_on)
        ? SampleSceneWithCA(scene_uv, ca_half_shift, ca_classic, u.flags_misc.z)
        : EvalMotionBlur(scene_uv, sample_px, haze_displaced, mb_on);
    mediump vec3 scene_rgb = EvalDofComposite(scene_uv, sample_px, base_rgb, dof_on);
    if (dof_on && dot(ca_half_shift, ca_half_shift) > 0.0) {
        // Apply lightweight 2-tap spectral fringe to the soft half-res bokeh layer at screen edges.
        const mediump vec3 bk_c = max(textureLod(sampler2D(bokeh_tex, linear_samp), scene_uv, 0.0).rgb, vec3(0.0));
        const mediump float bk_r = max(textureLod(sampler2D(bokeh_tex, linear_samp), clamp(scene_uv + ca_half_shift, 0.0, 1.0), 0.0).r, 0.0);
        const mediump float bk_b = max(textureLod(sampler2D(bokeh_tex, linear_samp), clamp(scene_uv - ca_half_shift, 0.0, 1.0), 0.0).b, 0.0);
        const mediump float coc_abs = abs(textureLod(sampler2D(coc_tex, linear_samp), scene_uv, 0.0).a);
        const mediump float bk_w = smoothstep(0.00025, 0.00140, coc_abs);
        scene_rgb = max(scene_rgb + vec3(bk_r - bk_c.r, 0.0, bk_b - bk_c.b) * bk_w, vec3(0.0));
    }

    if (haze_displaced) {
        const mediump float l_dist = dot(scene_rgb, vec3(0.299, 0.587, 0.114));
        // Since orig_rgb >= 0, l_orig * 2.2 + 0.45 >= 0.45 always; skip second eval on dark/mid pixels.
        if (l_dist > 0.45) {
            const mediump vec3 orig_rgb = EvalDofComposite(
                uv, center_px, EvalMotionBlur(uv, center_px, false, mb_on), dof_on);
            const mediump float l_orig = dot(orig_rgb, vec3(0.299, 0.587, 0.114));
            if (l_dist > l_orig * 2.2 + 0.45) {
                scene_rgb = orig_rgb;
            }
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

    // 3. Exposure * SceneLuminanceScale * Vignette.
    const float exposure = (auto_exp_on && exp_state.initialized != 0u)
                               ? exp_state.adapted_exposure
                               : u.tone_params.x;
    const vec3 hdr = max(vec3(scene_rgb) * (exposure * u.scene_vig.x * vig), vec3(0.0));

    // 4. Exact Yebis2 Tone Mapping Curve.
    const uint tone_type = u.flags_misc.y;
    vec3 tm;
    if (tone_type == 0u) {
        tm = clamp(hdr, 0.0, 1.0);
    } else if (tone_type == 1u) {
        tm = hdr / (vec3(1.0) + hdr);
    } else {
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

    // 5. GPARAM HSV & Contrast Color Correction.
    tm = ApplyHueSatValContrast(tm, u.color_corr);

    // 6. Gamma Encode.
    vec3 c = mix(vec3(0.0), exp2(u.tone_params.y * log2(max(tm, vec3(2.38418579e-07)))),
                 greaterThan(tm, vec3(0.0)));

    // 7. Original FromSoftware 16x16x16 Biome 3D LUT.
    if (lut3d_on) {
        const vec3 lut_uv = fma(clamp(c, 0.0, 1.0), vec3(0.9375), vec3(0.03125));
        c = max(textureLod(sampler3D(lut3d_tex, linear_samp), lut_uv, 0.0).rgb, vec3(0.0));
    }

    // 8. True Black / OLED Shadow De-Haze + Filmic S-Contrast + Skin/Blood-Safe Vibrance.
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

    // 9. Triangular IGN Dither (skip on pure black fade frames).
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
