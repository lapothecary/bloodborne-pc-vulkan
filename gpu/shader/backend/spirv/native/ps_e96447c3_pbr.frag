#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_demote_to_helper_invocation : require
precision highp float;
precision highp int;

layout(early_fragment_tests) in;
layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 0) out mediump vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;

layout(push_constant) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 ud_regs0;
    uvec4 ud_regs1;
    uvec4 ud_regs2;
    uvec4 ud_regs3;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    uint vsharp_base_offset;
    uint tsharp_base_offset;
} push_data;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform texture2D fs_img2;
layout(set = 0, binding = 5) uniform texture2D fs_img3;
layout(set = 0, binding = 6) uniform texture2D fs_img4;
layout(set = 0, binding = 7) uniform texture2DArray fs_img5;
layout(set = 0, binding = 8) uniform sampler fs_samp0;
layout(set = 0, binding = 9) uniform sampler fs_samp1;

float safe_rsq(float x) { return (x > 0.0) ? inversesqrt(x) : 0.0; }
float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }

vec4 load_s1_v4(uint i) { return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u)); }
vec3 load_s1_v3(uint i) { return vec3(s1f(i), s1f(i + 1u), s1f(i + 2u)); }
vec3 load_s2_v3(uint i) { return vec3(s2f(i), s2f(i + 1u), s2f(i + 2u)); }

vec3 cube_uv_face_e9(vec3 sv) {
    vec3 nsv = -sv;
    bool is_z = (abs(nsv.z) >= abs(nsv.x)) && (abs(nsv.z) >= abs(nsv.y));
    bool is_y = (abs(nsv.y) >= abs(nsv.x));
    float face = is_z ? ((nsv.z < 0.0) ? 5.0 : 4.0)
               : (is_y ? ((nsv.y < 0.0) ? 3.0 : 2.0)
                       : ((nsv.x < 0.0) ? 1.0 : 0.0));
    float inv_ma = 1.0 / max(abs(is_z ? (sv.z * -2.0) : (is_y ? (sv.y * -2.0) : (sv.x * -2.0))), 1e-30);
    float sc = is_z ? ((nsv.z < 0.0) ? sv.x : -sv.x)
             : (is_y ? -sv.x : ((nsv.x < 0.0) ? -sv.z : sv.z));
    float tc = is_z ? sv.y : (is_y ? ((nsv.y < 0.0) ? sv.z : -sv.z) : sv.y);
    float layer = fma(floor(face * 0.125), -2.0, face);
    return vec3(sc * inv_ma + 0.5, tc * inv_ma + 0.5, layer);
}

vec3 g_geo_n = vec3(0.0, 0.0, 1.0);
vec3 g_v2w0 = vec3(1.0, 0.0, 0.0);
vec3 g_v2w1 = vec3(0.0, 1.0, 0.0);
vec3 g_v2w2 = vec3(0.0, 0.0, 1.0);

vec3 safe_geo_normal(vec3 N, vec3 gn) {
    const float gn_dot = dot(gn, N);
    if (gn_dot > 0.35) {
        return normalize(mix(N, gn, smoothstep(0.35, 0.65, gn_dot)));
    }
    return N;
}

float eval_cube_depth_pcss(vec3 pos_v, vec3 sv, vec3 N, float NdotL, float far_d) {
    const float dim = max(float(textureSize(sampler2DArray(fs_img5, fs_samp1), 0).x), 1.0);
    const vec2 max_tc = vec2(dim - 1.0001);
    // Rotate from camera View space to World space so World-aligned cubemaps stay invariant on mouse rotation.
    sv = g_v2w0 * sv.x + g_v2w1 * sv.y + g_v2w2 * sv.z;
    N = g_v2w0 * N.x + g_v2w1 * N.y + g_v2w2 * N.z;
    const vec3 gn_w = g_v2w0 * g_geo_n.x + g_v2w1 * g_geo_n.y + g_v2w2 * g_geo_n.z;
    const float inv_far = 1.0 / max(far_d, 1e-4);
    const float max_abs = max(abs(sv.z), max(abs(sv.x), abs(sv.y)));
    if (max_abs >= far_d * 0.998) {
        return 1.0;
    }
    const float texel_world = (2.0 * max_abs) / dim;

    const vec3 N_geo = safe_geo_normal(N, gn_w);
    const vec3 N_face = (dot(N_geo, sv) >= 0.0) ? N_geo : -N_geo;
    const float sv_raw_len = max(length(sv), 1e-4);
    const float ndotl_c = clamp(abs(dot(N_face, sv)) / sv_raw_len, 0.0, 1.0);
    const float sin_theta = sqrt(max(0.0, 1.0 - ndotl_c * ndotl_c));
    const float normal_bias_m = min(texel_world * (0.65 + 1.50 * sin_theta), 0.14);
    const vec3 sv_b = sv - N_face * normal_bias_m;

    const float max_abs_b = max(abs(sv_b.z), max(abs(sv_b.x), abs(sv_b.y)));
    const float receiver_d = max_abs_b * inv_far;
    const float depth_bias = max(0.0008, (texel_world * 0.45) * inv_far);

    const float sv_len = max(length(sv_b), 1e-4);
    const vec3 L_ray = sv_b / sv_len;
    const vec3 up_ref = (abs(L_ray.y) < 0.92) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    const vec3 T = normalize(cross(up_ref, L_ray));
    const vec3 B = cross(L_ray, T);
    const float sv_dot_n = max(dot(sv_b, N_face), 0.0);

    if (NdotL <= 0.0) {
        // Back-lit translucent foliage/subsurface petal (trans > 0): 1 bilinear gather tap (12x faster).
        vec3 c_uv = cube_uv_face_e9(sv_b);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 f = fract(tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(fs_img5, fs_samp1), vec3(g_uv, c_uv.z), 0);
        vec4 lit4 = vec4(greaterThanEqual(d4, vec4(receiver_d - depth_bias)));
        return mix(mix(lit4.w, lit4.z, f.x), mix(lit4.x, lit4.y, f.x), f.y);
    }

    const bool pcss_soft = ((push_data.buf_offsets2.y >> 24u) & 0x10u) != 0u;
    if (!pcss_soft || dim <= 128.0) {
        // Razor-crisp, anti-aliased fixed 4-tap rotated-grid PCF (PCSS=Off: 0 IGN noise, 2x faster).
        const float pcf_r = texel_world * 0.55;
        const vec2 kRot4[4] = vec2[4](
            vec2( 0.3827,  0.9239), vec2(-0.9239,  0.3827),
            vec2(-0.3827, -0.9239), vec2( 0.9239, -0.3827)
        );
        float vis_sum = 0.0;
        for (int k = 0; k < 4; ++k) {
            vec3 tap_sv = sv_b + (T * kRot4[k].x + B * kRot4[k].y) * pcf_r;
            float tap_dot_n = dot(tap_sv, N_face);
            float t_plane = (sv_dot_n > 1e-4 && tap_dot_n > 0.15 * sv_len)
                                ? clamp(sv_dot_n / tap_dot_n, 0.85, 1.12)
                                : 1.0;
            float tap_cmp = max(abs(tap_sv.z), max(abs(tap_sv.x), abs(tap_sv.y))) * t_plane * inv_far - depth_bias;
            vec3 c_uv = cube_uv_face_e9(tap_sv);
            vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
            vec2 f = fract(tc);
            vec2 g_uv = (floor(tc) + 1.0) / dim;
            vec4 d4 = textureGather(sampler2DArray(fs_img5, fs_samp1), vec3(g_uv, c_uv.z), 0);
            vec4 lit4 = vec4(greaterThanEqual(d4, vec4(tap_cmp)));
            float top = mix(lit4.w, lit4.z, f.x);
            float bot = mix(lit4.x, lit4.y, f.x);
            vis_sum += mix(top, bot, f.y);
        }
        float vis = vis_sum * 0.25;
        return vis;
    }

    const float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    const float base_angle = ign * 6.2831853;

    // Realistic flame light size (~2.5-5.5 cm radius) for crisp contact shadows and natural far penumbra.
    const float light_size_m = clamp(far_d * 0.0055, 0.025, 0.055);
    const float search_m = clamp(texel_world * 3.6, 0.025, 0.095);

    float blocker_sum = 0.0;
    float blocker_cnt = 0.0;
    for (int i = 0; i < 4; ++i) {
        float r = (i == 0) ? 0.0 : (sqrt(float(i) * (1.0 / 3.0)) * search_m);
        float a = float(i) * 2.39996323 + base_angle;
        vec3 tap_sv = sv_b + (T * cos(a) + B * sin(a)) * r;
        float tap_dot_n = dot(tap_sv, N_face);
        float t_plane = (sv_dot_n > 1e-4 && tap_dot_n > 0.15 * sv_len)
                            ? clamp(sv_dot_n / tap_dot_n, 0.85, 1.12)
                            : 1.0;
        float tap_cmp = max(abs(tap_sv.z), max(abs(tap_sv.x), abs(tap_sv.y))) * t_plane * inv_far - depth_bias;
        vec3 c_uv = cube_uv_face_e9(tap_sv);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(fs_img5, fs_samp1), vec3(g_uv, c_uv.z), 0);
        vec4 occ = vec4(lessThan(d4, vec4(tap_cmp)));
        blocker_sum += dot(d4, occ);
        blocker_cnt += dot(occ, vec4(1.0));
    }
    if (blocker_cnt < 0.5) {
        return 1.0;
    }

    const float avg_blocker = blocker_sum / blocker_cnt;
    const float gap_ratio = max(0.0, receiver_d - avg_blocker) / max(avg_blocker, 0.015);
    const float min_pen_m = texel_world * 0.65;
    const float max_pen_m = min(texel_world * 2.6, 0.070);
    const float penumbra_m = clamp(light_size_m * gap_ratio, min_pen_m, max_pen_m);

    if (blocker_cnt >= 15.5 && penumbra_m <= search_m * 0.80) {
        return 0.0;
    }

    float vis_sum = 0.0;
    // Suppress IGN rotation on tight near-contact penumbras so crisp edges have zero FXAA speckle.
    const float rot_scale = smoothstep(texel_world * 1.15, texel_world * 2.1, penumbra_m);
    const float pcf_angle = 0.5 + base_angle * rot_scale;
    for (int k = 0; k < 8; ++k) {
        float r = sqrt((float(k) + 0.5) * (1.0 / 8.0)) * penumbra_m;
        float a = float(k) * 2.39996323 + pcf_angle;
        vec3 tap_sv = sv_b + (T * cos(a) + B * sin(a)) * r;
        float tap_dot_n = dot(tap_sv, N_face);
        float t_plane = (sv_dot_n > 1e-4 && tap_dot_n > 0.15 * sv_len)
                            ? clamp(sv_dot_n / tap_dot_n, 0.85, 1.12)
                            : 1.0;
        float tap_cmp = max(abs(tap_sv.z), max(abs(tap_sv.x), abs(tap_sv.y))) * t_plane * inv_far - depth_bias;
        vec3 c_uv = cube_uv_face_e9(tap_sv);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 f = fract(tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(fs_img5, fs_samp1), vec3(g_uv, c_uv.z), 0);
        vec4 lit4 = vec4(greaterThanEqual(d4, vec4(tap_cmp)));
        float top = mix(lit4.w, lit4.z, f.x);
        float bot = mix(lit4.x, lit4.y, f.x);
        vis_sum += mix(top, bot, f.y);
    }
    float vis = vis_sum * 0.125;
    return vis;
}

float eval_cube_vsm(uint base, vec3 pos_v, vec3 N, float NdotL) {
    vec3 sv = -pos_v + load_s2_v3(base + 20u);
    float far_d = (-s2f(base + 17u)) / (s2f(base + 16u) + -1.0);
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    if ((fx_bits & 0x80u) != 0u) {
        const float s_dens = s2f(base + 19u);
        if (s_dens <= 0.001) {
            return 1.0;
        }
        float vis = eval_cube_depth_pcss(pos_v, sv, N, NdotL, far_d);
        return s_dens * (-1.0 + vis) + 1.0;
    }
    if ((fx_bits & 0x04u) != 0u) {
        sv = g_v2w0 * sv.x + g_v2w1 * sv.y + g_v2w2 * sv.z;
    }
    // Single clean hardware-filtered fetch on Bloodborne's 13-tap Gaussian-blurred VSM cubemap
    // with analytical contact-hardening light-bleeding reduction (no wide-cone IGN moment
    // averaging, avoiding VSM light-bleeding, 1-px black stipple, and TAA/DLAA pixel shimmer).
    // Clamp cubemap face UVs to [0.5/W, 1 - 0.5/W] so SS_WrapLinear never wraps across a
    // Color2DArray face border into the opposite 90-degree edge (1-px bright shadow seam, #50).
    vec3 c_uv = cube_uv_face_e9(sv);
    const vec2 half_tx = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img5, fs_samp1), 0).xy), vec2(1.0));
    c_uv.xy = clamp(c_uv.xy, half_tx, vec2(1.0) - half_tx);
    const vec2 sm = textureLod(sampler2DArray(fs_img5, fs_samp1), c_uv, 0.0).xy;

    float dist_n = max(abs(sv.z), max(abs(sv.x), abs(sv.y))) / far_d;
    const bool pcss_vsm = (fx_bits & 0x10u) != 0u;
    float penumbra = 0.0;
    if (pcss_vsm) {
        const float gap = clamp((dist_n - sm.x) / max(sm.x, 0.04), 0.0, 1.0);
        penumbra = sqrt(gap);
    }
    float lit = (sm.x >= dist_n) ? 1.0 : 0.0;
    float var = max(0.00100000005 / far_d, (-sm.x) * sm.x + sm.y);
    float diff_d = dist_n - sm.x;
    float p_max = max(lit, var / (diff_d * diff_d + var));
    if (pcss_vsm) {
        p_max = smoothstep(mix(0.32, 0.14, penumbra), 1.0, p_max);
    } else if ((fx_bits & 0x02u) != 0u) {
        p_max = smoothstep(0.18, 1.0, p_max);
    }
    return s2f(base + 19u) * (-1.0 + p_max) + 1.0;
}

void main() {
    uint bo0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(bo0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(bo0, 8, 8) >> 2u;

    vec2 uv = fs_in_attr1_p.xy;
    vec4 t_depth = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0);
    if (t_depth.x >= 0.999999) {
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        demote;
        return;
    }
    uint tile_v4 = uint(fs_in_attr1_p.z + 0.5);
    if (tile_v4 > 0u) {
        uint thdr = d1 + ((tile_v4 - 1u) << 2u);
        if (t_depth.x < s2f(thdr) || t_depth.x > s2f(thdr + 1u)) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
            demote;
            return;
        }
        d1 = thdr + 4u;
    }
    vec4 clip_p = vec4(fs_in_attr0_p.xy, t_depth.x, 1.0);
    float inv_w = 1.0 / dot(load_s1_v4(d0 + 12u), clip_p);
    vec3 pos_v = vec3(
        dot(load_s1_v4(d0 + 0u), clip_p),
        dot(load_s1_v4(d0 + 4u), clip_p),
        dot(load_s1_v4(d0 + 8u), clip_p)
    ) * inv_w;
    {
        vec3 _gn = cross(dFdx(pos_v), dFdy(pos_v));
        float _gl2 = dot(_gn, _gn);
        g_geo_n = (_gl2 > 1e-12) ? (_gn * inversesqrt(_gl2)) : vec3(0.0);
        if (dot(g_geo_n, -pos_v) < 0.0) g_geo_n = -g_geo_n;
    }

    vec3 L_vec = -pos_v + load_s2_v3(d1 + 0u);
    float d2 = dot(L_vec, L_vec);
    float inv_r2 = s2f(d1 + 3u);
    if (inv_r2 * d2 >= 1.0) {
        demote;
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    vec4 t_norm = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0);
    vec4 t_mat  = textureLod(sampler2D(fs_img4, fs_samp0), uv, 0.0);

    vec3 n_raw = fma(vec3(2.0), t_norm.xyz, vec3(-1.0));
    vec3 n_ts = n_raw * safe_rsq(dot(n_raw, n_raw));
    g_v2w0 = load_s1_v3(d0 + 16u);
    g_v2w1 = load_s1_v3(d0 + 20u);
    g_v2w2 = load_s1_v3(d0 + 24u);
    vec3 N = vec3(
        dot(g_v2w0, n_ts),
        dot(g_v2w1, n_ts),
        dot(g_v2w2, n_ts)
    );

    vec3 neg_V = pos_v * safe_rsq(dot(pos_v, pos_v));
    vec3 R_v = neg_V - N * (2.0 * dot(N, neg_V));
    vec3 L_dir = L_vec * safe_rsq(d2);
    float NdotL = dot(N, L_dir);
    mediump float trans = 10.0 * t_mat.y;
    float RdotL_c = clamp(dot(R_v, L_dir), 0.0, 1.0);
    if (NdotL <= 0.0 && trans == 0.0 && RdotL_c <= 0.0) {
        demote;
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    mediump vec4 t_mask = textureLod(sampler2D(fs_img2, fs_samp1), uv, 0.0);
    mediump vec4 t_spec = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0);

    mediump float rim = max(0.0, 1.0 + dot(-neg_V, N));
    mediump float rim_base = 0.25 * (rim * rim);

    mediump float NdotL_c = clamp(NdotL, 0.0, 1.0);
    mediump float falloff = 1.0 - sqrt(clamp(inv_r2 * d2, 0.0, 1.0));
    mediump float atten = falloff * falloff;
    mediump float shadow = eval_cube_vsm(d1, pos_v, N, NdotL);

    mediump vec3 d_col = load_s2_v3(d1 + 4u);
    mediump vec3 s_col = load_s2_v3(d1 + 8u);
    mediump float rim_scale = s2f(d1 + 12u);
    float rim_pow = s2f(d1 + 13u);

    mediump float trans_denom = fma(2.0, trans, 1.0);

    mediump vec3 acc_diff;
    if (trans == 0.0) {
        acc_diff = shadow * (d_col * (atten * NdotL_c));
    } else {
        float LdotNegV_c = clamp(dot(L_dir, neg_V), 0.0, 1.0);
        mediump float back_pow = (LdotNegV_c > 0.0) ? exp2((rim_pow * 32.0) * log2(LdotNegV_c)) : 0.0;
        mediump float wrap = (atten * shadow) * ((max(0.0, trans + NdotL) / trans_denom) + trans * (back_pow * (rim_scale * rim_base)));
        acc_diff = d_col * wrap;
    }

    mediump vec3 acc_spec = vec3(0.0);
    if (RdotL_c > 0.0) {
        float exp_g = exp2(13.0 * t_mat.x);
        float l_exp = s2f(d1 + 7u);
        float spec_exp = max(1.0, (l_exp * exp_g) / (exp_g * 0.0100021362 + l_exp));
        float spec_pow = exp2((0.25 * spec_exp) * log2(RdotL_c)) * (0.125 * spec_exp + 0.25);
        acc_spec = shadow * (atten * (s_col * spec_pow));
    }

    mediump vec3 f0 = t_spec.xyz * t_spec.xyz;
    frag_color1 = vec4(f0 * (t_mask.x * acc_spec), 1.0);
    frag_color0 = vec4(t_mask.x * (acc_diff - (f0 * acc_diff) * 0.5), 1.0);
}
