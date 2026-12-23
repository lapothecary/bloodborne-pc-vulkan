// SPDX-License-Identifier: GPL-2.0-or-later
// Block 8, Step 8.2: Native Vulkan 1.3 GLSL replacement for ps 0x000000006b42fc89
// (3-Point-Light + VSM Cube-Array Shadow Deferred PBR Lighting pass).
#version 460
#extension GL_EXT_demote_to_helper_invocation : require
layout(early_fragment_tests) in;

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out vec4 frag_color1;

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
    uint motion_param;
    uint scene_size;
} push_data;

layout(set = 0, binding = 0, std430) readonly buffer SSBO1 {
    uint data[];
} ssbo_1;

layout(set = 0, binding = 1, std430) readonly buffer SSBO2 {
    uint data[];
} ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform texture2D fs_img2;
layout(set = 0, binding = 5) uniform texture2D fs_img3;
layout(set = 0, binding = 6) uniform texture2D fs_img4;
layout(set = 0, binding = 7) uniform texture2DArray fs_img5;
layout(set = 0, binding = 8) uniform texture2DArray fs_img6;
layout(set = 0, binding = 9) uniform texture2DArray fs_img7;
layout(set = 0, binding = 10) uniform sampler fs_samp0;
layout(set = 0, binding = 11) uniform sampler fs_samp1;

float safe_inversesqrt(float x) {
    const float clamped = min(max(x, 1.17549435e-38), 3.40282347e+38);
    return (x > 0.0 && x <= 3.40282347e+38) ? inversesqrt(clamped) : 0.0;
}

float s1f(uint idx) {
    return uintBitsToFloat(ssbo_1.data[idx]);
}

float s2f(uint idx) {
    return uintBitsToFloat(ssbo_2.data[idx]);
}

vec3 cube_array_uv(vec3 d) {
    const vec3 nd = -d;
    const vec3 ad = abs(nd);
    const bool z_max = (ad.z >= ad.y) && (ad.z >= ad.x);
    const bool y_max = (ad.y >= ad.x);

    const float sel_y_neg = (nd.y < 0.0) ? d.z : nd.z;
    const float v_num = z_max ? d.y : (y_max ? sel_y_neg : d.y);

    const float sel_x_neg = (nd.x < 0.0) ? nd.z : d.z;
    const float sel_z_neg = (nd.z < 0.0) ? d.x : nd.x;
    const float u_num = z_max ? sel_z_neg : (y_max ? nd.x : sel_x_neg);

    const vec3 m2 = d * -2.0;
    const float denom = abs(z_max ? m2.z : (y_max ? m2.y : m2.x));
    const float inv_denom = 1.0 / denom;

    const float face_x = (nd.x < 0.0) ? 1.0 : 0.0;
    const float face_y = (nd.y < 0.0) ? 3.0 : 2.0;
    const float face_z = (nd.z < 0.0) ? 5.0 : 4.0;
    const float face = z_max ? face_z : (y_max ? face_y : face_x);

    const float u = (u_num * inv_denom) + 0.5;
    const float v = (v_num * inv_denom) + 0.5;
    const float layer = fma(floor(face * 0.125), -2.0, face);
    return vec3(u, v, layer);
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

float eval_cube_depth_pcss(texture2DArray sm_tex, vec3 pos_v, vec3 sv, vec3 N, float NdotL, float far_d) {
    const float dim = max(float(textureSize(sampler2DArray(sm_tex, fs_samp1), 0).x), 1.0);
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
        vec3 c_uv = cube_array_uv(sv_b);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 f = fract(tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(sm_tex, fs_samp1), vec3(g_uv, c_uv.z), 0);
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
            vec3 c_uv = cube_array_uv(tap_sv);
            vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
            vec2 f = fract(tc);
            vec2 g_uv = (floor(tc) + 1.0) / dim;
            vec4 d4 = textureGather(sampler2DArray(sm_tex, fs_samp1), vec3(g_uv, c_uv.z), 0);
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
        vec3 c_uv = cube_array_uv(tap_sv);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(sm_tex, fs_samp1), vec3(g_uv, c_uv.z), 0);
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
        vec3 c_uv = cube_array_uv(tap_sv);
        vec2 tc = clamp(c_uv.xy * dim - 0.5, vec2(0.0), max_tc);
        vec2 f = fract(tc);
        vec2 g_uv = (floor(tc) + 1.0) / dim;
        vec4 d4 = textureGather(sampler2DArray(sm_tex, fs_samp1), vec3(g_uv, c_uv.z), 0);
        vec4 lit4 = vec4(greaterThanEqual(d4, vec4(tap_cmp)));
        float top = mix(lit4.w, lit4.z, f.x);
        float bot = mix(lit4.x, lit4.y, f.x);
        vis_sum += mix(top, bot, f.y);
    }
    float vis = vis_sum * 0.125;
    return vis;
}

float eval_vsm_pcss(texture2DArray sm_tex, vec3 pos_v, vec3 sh_vec, float sh_dist, float sh_scale,
                    bool enh_vsm, bool pcss_vsm, bool depth_pcss, vec3 N, float ndotl) {
    if (depth_pcss) {
        return eval_cube_depth_pcss(sm_tex, pos_v, sh_vec, N, ndotl, sh_scale);
    }
    if (((push_data.buf_offsets2.y >> 24u) & 0x04u) != 0u) {
        sh_vec = g_v2w0 * sh_vec.x + g_v2w1 * sh_vec.y + g_v2w2 * sh_vec.z;
        sh_dist = max(abs(sh_vec.z), max(abs(sh_vec.x), abs(sh_vec.y))) / sh_scale;
    }
    // Single clean hardware-filtered fetch on Bloodborne's 13-tap Gaussian-blurred VSM cubemap
    // with analytical contact-hardening light-bleeding reduction (no wide-cone IGN moment
    // averaging, avoiding VSM light-bleeding, 1-px black stipple, and TAA/DLAA pixel shimmer).
    // Clamp cubemap face UVs to [0.5/W, 1 - 0.5/W] so SS_WrapLinear never wraps across a
    // Color2DArray face border into the opposite 90-degree edge (1-px bright shadow seam, #50).
    vec3 c_uv = cube_array_uv(sh_vec);
    const vec2 half_tx = 0.5 / max(vec2(textureSize(sampler2DArray(sm_tex, fs_samp1), 0).xy), vec2(1.0));
    c_uv.xy = clamp(c_uv.xy, half_tx, vec2(1.0) - half_tx);
    const vec2 vsm = textureLod(sampler2DArray(sm_tex, fs_samp1), c_uv, 0.0).xy;
    float penumbra = 0.0;
    if (pcss_vsm) {
        const float gap = clamp((sh_dist - vsm.x) / max(vsm.x, 0.04), 0.0, 1.0);
        penumbra = sqrt(gap);
    }
    const float cmp = (vsm.x >= sh_dist) ? 1.0 : 0.0;
    const float var = max(0.00100000005 / sh_scale, (-vsm.x) * vsm.x + vsm.y);
    const float diff = sh_dist - vsm.x;
    const float raw = max(cmp, var / (diff * diff + var));
    if (pcss_vsm) {
        const float lbr = mix(0.32, 0.14, penumbra);
        return smoothstep(lbr, 1.0, raw);
    }
    return enh_vsm ? smoothstep(0.18, 1.0, raw) : raw;
}

void main() {
    const uint bo0 = push_data.buf_offsets0.x;
    const uint buf0_dword_off = bitfieldExtract(bo0, 0, 8) >> 2u;
    uint buf1_dword_off = bitfieldExtract(bo0, 8, 8) >> 2u;

    const vec2 uv = fs_in_attr1_p.xy;
    const vec2 ndc = fs_in_attr0_p.xy;

    const float depth = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0).x;
    if (depth >= 0.999999) {
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        demote;
        return;
    }
    const uint tile_v4 = uint(fs_in_attr1_p.z + 0.5);
    if (tile_v4 > 0u) {
        const uint thdr = buf1_dword_off + ((tile_v4 - 1u) << 2u);
        if (depth < s2f(thdr) || depth > s2f(thdr + 1u)) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
            demote;
            return;
        }
        buf1_dword_off = thdr + 4u;
    }

    const vec4 col0 = vec4(s1f(0u + buf0_dword_off), s1f(4u + buf0_dword_off), s1f(8u + buf0_dword_off), s1f(12u + buf0_dword_off));
    const vec4 col1 = vec4(s1f(1u + buf0_dword_off), s1f(5u + buf0_dword_off), s1f(9u + buf0_dword_off), s1f(13u + buf0_dword_off));
    const vec4 col2 = vec4(s1f(2u + buf0_dword_off), s1f(6u + buf0_dword_off), s1f(10u + buf0_dword_off), s1f(14u + buf0_dword_off));
    const vec4 col3 = vec4(s1f(3u + buf0_dword_off), s1f(7u + buf0_dword_off), s1f(11u + buf0_dword_off), s1f(15u + buf0_dword_off));

    const vec4 clip_p = col0 * ndc.x + (col1 * ndc.y + (col2 * depth + col3));
    const float inv_w = 1.0 / clip_p.w;
    const vec3 pos = clip_p.xyz * inv_w;
    {
        vec3 _gn = cross(dFdx(pos), dFdy(pos));
        float _gl2 = dot(_gn, _gn);
        g_geo_n = (_gl2 > 1e-12) ? (_gn * inversesqrt(_gl2)) : vec3(0.0);
        if (dot(g_geo_n, -pos) < 0.0) g_geo_n = -g_geo_n;
    }
    const vec3 neg_pos = -pos;

    const vec3 l0_vec = neg_pos + vec3(s2f(0u + buf1_dword_off), s2f(1u + buf1_dword_off), s2f(2u + buf1_dword_off));
    const float l0_dist2 = dot(l0_vec, l0_vec);
    const float l0_norm2 = s2f(3u + buf1_dword_off) * l0_dist2;
    const bool in0 = l0_norm2 < 1.0;

    const vec3 l1_vec = neg_pos + vec3(s2f(24u + buf1_dword_off), s2f(25u + buf1_dword_off), s2f(26u + buf1_dword_off));
    const float l1_dist2 = dot(l1_vec, l1_vec);
    const float l1_norm2 = s2f(27u + buf1_dword_off) * l1_dist2;
    const bool in1 = l1_norm2 < 1.0;

    const vec3 l2_vec = neg_pos + vec3(s2f(48u + buf1_dword_off), s2f(49u + buf1_dword_off), s2f(50u + buf1_dword_off));
    const float l2_dist2 = dot(l2_vec, l2_vec);
    const float l2_norm2 = s2f(51u + buf1_dword_off) * l2_dist2;
    const bool in2 = l2_norm2 < 1.0;

    if (!in0 && !in1 && !in2) {
        frag_color0 = vec4(0.0);
        frag_color1 = vec4(0.0);
        demote;
        return;
    }

    const vec3 nrm_tex = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0).xyz;

    const vec3 n_raw = fma(vec3(2.0), nrm_tex, vec3(-1.0));
    const float n_len2 = dot(n_raw, n_raw);
    const vec3 n_vs = n_raw * safe_inversesqrt(n_len2);

    g_v2w0 = vec3(s1f(16u + buf0_dword_off), s1f(17u + buf0_dword_off), s1f(18u + buf0_dword_off));
    g_v2w1 = vec3(s1f(20u + buf0_dword_off), s1f(21u + buf0_dword_off), s1f(22u + buf0_dword_off));
    g_v2w2 = vec3(s1f(24u + buf0_dword_off), s1f(25u + buf0_dword_off), s1f(26u + buf0_dword_off));
    const vec3 N = vec3(
        dot(g_v2w0, n_vs),
        dot(g_v2w1, n_vs),
        dot(g_v2w2, n_vs)
    );

    const float pos_len2 = dot(pos, pos);
    const vec3 V = pos * safe_inversesqrt(pos_len2);

    const float ndotv_2 = dot(N, V) * 2.0;
    const vec3 R = V - N * ndotv_2;

    const float ao_mask = textureLod(sampler2D(fs_img2, fs_samp1), uv, 0.0).x;
    const vec3 spec_col = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0).xyz;
    const vec2 gbuf4 = textureLod(sampler2D(fs_img4, fs_samp0), uv, 0.0).xy;

    const vec3 spec_sq = spec_col * spec_col;
    const float trans_k = 10.0 * gbuf4.y;
    const float gloss_exp = exp2(13.0 * gbuf4.x);
    const bool no_trans = (trans_k == 0.0);
    const float trans_denom = fma(2.0, trans_k, 1.0);
    const float gloss_scaled = gloss_exp * 0.0100021362;
    const float rim_clamp = no_trans ? 0.0 : max(0.0, 1.0 - dot(N, V));
    const float rim_term = 0.25 * (rim_clamp * rim_clamp);
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    const bool enh_vsm = (fx_bits & 0x02u) != 0u;
    const bool pcss_vsm = (fx_bits & 0x10u) != 0u;
    const bool depth_pcss = (fx_bits & 0x80u) != 0u;

    vec3 total_diff = vec3(0.0);
    vec3 total_spec = vec3(0.0);

    // --- Light 0 ---
    if (in0) {
        const vec3 L0 = l0_vec * safe_inversesqrt(l0_dist2);
        const float ndotl0 = dot(N, L0);
        const float rdotl0 = clamp(dot(R, L0), 0.0, 1.0);
        const float att0_t = 1.0 - sqrt(clamp(l0_norm2, 0.0, 1.0));
        if (att0_t > 0.001 && (ndotl0 > 0.0 || !no_trans || rdotl0 > 0.0)) {
            const float att0 = att0_t * att0_t;

            const vec3 sh0_vec = neg_pos + vec3(s2f(20u + buf1_dword_off), s2f(21u + buf1_dword_off), s2f(22u + buf1_dword_off));
            const float sh0_max = max(abs(sh0_vec.z), max(abs(sh0_vec.x), abs(sh0_vec.y)));
            const float sh0_scale = (-s2f(17u + buf1_dword_off)) * (1.0 / (s2f(16u + buf1_dword_off) - 1.0));
            const float sh0_dist = sh0_max * (1.0 / sh0_scale);

            const float vsm0_p = eval_vsm_pcss(fs_img5, pos, sh0_vec, sh0_dist, sh0_scale, enh_vsm, pcss_vsm, depth_pcss, N, ndotl0);
            const float sh0 = s2f(19u + buf1_dword_off) * (vsm0_p - 1.0) + 1.0;

            if (rdotl0 > 0.0 && sh0 > 0.0) {
                const float sp0_k = s2f(7u + buf1_dword_off);
                const float sp0_pow = max(1.0, (sp0_k * gloss_exp) / (gloss_scaled + sp0_k));
                const float sp0_val = exp2((0.25 * sp0_pow) * log2(rdotl0)) * (0.125 * sp0_pow + 0.25);
                total_spec += vec3(s2f(8u + buf1_dword_off), s2f(9u + buf1_dword_off), s2f(10u + buf1_dword_off)) * (sp0_val * att0 * sh0);
            }

            const vec3 l0_diff_col = vec3(s2f(4u + buf1_dword_off), s2f(5u + buf1_dword_off), s2f(6u + buf1_dword_off));
            if (no_trans) {
                total_diff += l0_diff_col * (att0 * clamp(ndotl0, 0.0, 1.0) * sh0);
            } else {
                const float wrap0 = max(0.0, trans_k + ndotl0) / trans_denom;
                const float vdotl0 = clamp(dot(V, L0), 0.0, 1.0);
                const float tr0_spec = (vdotl0 > 0.0)
                                           ? (exp2((s2f(13u + buf1_dword_off) * 32.0) * log2(vdotl0)) * (s2f(12u + buf1_dword_off) * rim_term))
                                           : 0.0;
                total_diff += l0_diff_col * ((att0 * sh0) * wrap0 + trans_k * (att0 * tr0_spec));
            }
        }
    }

    // --- Light 1 ---
    if (in1) {
        const vec3 L1 = l1_vec * safe_inversesqrt(l1_dist2);
        const float ndotl1 = dot(N, L1);
        const float rdotl1 = clamp(dot(R, L1), 0.0, 1.0);
        const float att1_t = 1.0 - sqrt(clamp(l1_norm2, 0.0, 1.0));
        if (att1_t > 0.001 && (ndotl1 > 0.0 || !no_trans || rdotl1 > 0.0)) {
            const float att1 = att1_t * att1_t;

            const vec3 sh1_vec = neg_pos + vec3(s2f(44u + buf1_dword_off), s2f(45u + buf1_dword_off), s2f(46u + buf1_dword_off));
            const float sh1_max = max(abs(sh1_vec.z), max(abs(sh1_vec.x), abs(sh1_vec.y)));
            const float sh1_scale = (-s2f(41u + buf1_dword_off)) * (1.0 / (s2f(40u + buf1_dword_off) - 1.0));
            const float sh1_dist = sh1_max * (1.0 / sh1_scale);

            const float vsm1_p = eval_vsm_pcss(fs_img6, pos, sh1_vec, sh1_dist, sh1_scale, enh_vsm, pcss_vsm, depth_pcss, N, ndotl1);
            const float sh1 = s2f(43u + buf1_dword_off) * (vsm1_p - 1.0) + 1.0;

            if (rdotl1 > 0.0 && sh1 > 0.0) {
                const float sp1_k = s2f(31u + buf1_dword_off);
                const float sp1_pow = max(1.0, (sp1_k * gloss_exp) / (gloss_scaled + sp1_k));
                const float sp1_val = exp2((0.25 * sp1_pow) * log2(rdotl1)) * (0.125 * sp1_pow + 0.25);
                total_spec += vec3(s2f(32u + buf1_dword_off), s2f(33u + buf1_dword_off), s2f(34u + buf1_dword_off)) * (sp1_val * att1 * sh1);
            }

            const vec3 l1_diff_col = vec3(s2f(28u + buf1_dword_off), s2f(29u + buf1_dword_off), s2f(30u + buf1_dword_off));
            if (no_trans) {
                total_diff += l1_diff_col * (att1 * clamp(ndotl1, 0.0, 1.0) * sh1);
            } else {
                const float wrap1 = max(0.0, trans_k + ndotl1) / trans_denom;
                const float vdotl1 = clamp(dot(V, L1), 0.0, 1.0);
                const float tr1_spec = (vdotl1 > 0.0)
                                           ? (exp2((s2f(37u + buf1_dword_off) * 32.0) * log2(vdotl1)) * (s2f(36u + buf1_dword_off) * rim_term))
                                           : 0.0;
                total_diff += l1_diff_col * ((att1 * sh1) * wrap1 + trans_k * (att1 * tr1_spec));
            }
        }
    }

    // --- Light 2 ---
    if (in2) {
        const vec3 L2 = l2_vec * safe_inversesqrt(l2_dist2);
        const float ndotl2 = dot(N, L2);
        const float rdotl2 = clamp(dot(R, L2), 0.0, 1.0);
        const float att2_t = 1.0 - sqrt(clamp(l2_norm2, 0.0, 1.0));
        if (att2_t > 0.001 && (ndotl2 > 0.0 || !no_trans || rdotl2 > 0.0)) {
            const float att2 = att2_t * att2_t;

            const vec3 sh2_vec = neg_pos + vec3(s2f(68u + buf1_dword_off), s2f(69u + buf1_dword_off), s2f(70u + buf1_dword_off));
            const float sh2_max = max(abs(sh2_vec.z), max(abs(sh2_vec.x), abs(sh2_vec.y)));
            const float sh2_scale = (-s2f(65u + buf1_dword_off)) * (1.0 / (s2f(64u + buf1_dword_off) - 1.0));
            const float sh2_dist = sh2_max * (1.0 / sh2_scale);

            const float vsm2_p = eval_vsm_pcss(fs_img7, pos, sh2_vec, sh2_dist, sh2_scale, enh_vsm, pcss_vsm, depth_pcss, N, ndotl2);
            const float sh2 = s2f(67u + buf1_dword_off) * (vsm2_p - 1.0) + 1.0;

            if (rdotl2 > 0.0 && sh2 > 0.0) {
                const float sp2_k = s2f(55u + buf1_dword_off);
                const float sp2_pow = max(1.0, (sp2_k * gloss_exp) / (gloss_scaled + sp2_k));
                const float sp2_val = exp2((0.25 * sp2_pow) * log2(rdotl2)) * (0.125 * sp2_pow + 0.25);
                total_spec += vec3(s2f(56u + buf1_dword_off), s2f(57u + buf1_dword_off), s2f(58u + buf1_dword_off)) * (sp2_val * att2 * sh2);
            }

            const vec3 l2_diff_col = vec3(s2f(52u + buf1_dword_off), s2f(53u + buf1_dword_off), s2f(54u + buf1_dword_off));
            if (no_trans) {
                total_diff += l2_diff_col * (att2 * clamp(ndotl2, 0.0, 1.0) * sh2);
            } else {
                const float wrap2 = max(0.0, trans_k + ndotl2) / trans_denom;
                const float vdotl2 = clamp(dot(V, L2), 0.0, 1.0);
                const float tr2_spec = (vdotl2 > 0.0)
                                           ? (exp2((s2f(61u + buf1_dword_off) * 32.0) * log2(vdotl2)) * (s2f(60u + buf1_dword_off) * rim_term))
                                           : 0.0;
                total_diff += l2_diff_col * ((att2 * sh2) * wrap2 + trans_k * (att2 * tr2_spec));
            }
        }
    }

    const vec3 diff_energy = total_diff - (spec_sq * total_diff) * 0.5;
    frag_color1 = vec4(spec_sq * (ao_mask * total_spec), 1.0);
    frag_color0 = vec4(ao_mask * diff_energy, 1.0);
}
