#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_demote_to_helper_invocation : require
precision highp float;
precision highp int;

// Bloodborne Native GLSL 460 — 0x0ef50047 (4-Point-Light Phong PBR + Cubemap VSM Shadow)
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
    uint motion_param;
    uint scene_size;
} push_data;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform texture2D fs_img2;
layout(set = 0, binding = 5) uniform texture2D fs_img3;
layout(set = 0, binding = 6) uniform texture2D fs_img4;
layout(set = 0, binding = 7) uniform texture2DArray fs_img5;
layout(set = 0, binding = 8) uniform texture2DArray fs_img6;
layout(set = 0, binding = 9) uniform texture2DArray fs_img7;
layout(set = 0, binding = 10) uniform texture2DArray fs_img8;
layout(set = 0, binding = 11) uniform sampler fs_samp0;
layout(set = 0, binding = 12) uniform sampler fs_samp1;

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

float s1f(uint idx) { return uintBitsToFloat(ssbo_1.data[idx]); }
float s2f(uint idx) { return uintBitsToFloat(ssbo_2.data[idx]); }
vec3 s1_v3(uint idx) { return vec3(s1f(idx), s1f(idx + 1u), s1f(idx + 2u)); }
vec4 s1_v4(uint idx) { return vec4(s1f(idx), s1f(idx + 1u), s1f(idx + 2u), s1f(idx + 3u)); }
vec3 s2_v3(uint idx) { return vec3(s2f(idx), s2f(idx + 1u), s2f(idx + 2u)); }

vec3 cube_uv_face(vec3 sv) {
    vec3 d = -sv;
    vec3 ad = abs(d);
    bool is_z = (ad.z >= ad.x) && (ad.z >= ad.y);
    bool is_y = (ad.y >= ad.x);
    float face = is_z ? ((d.z < 0.0) ? 5.0 : 4.0)
               : (is_y ? ((d.y < 0.0) ? 3.0 : 2.0)
                       : ((d.x < 0.0) ? 1.0 : 0.0));
    float inv_2m = 1.0 / max(abs(is_z ? (sv.z * -2.0) : (is_y ? (sv.y * -2.0) : (sv.x * -2.0))), 1e-30);
    float u = (is_z ? ((d.z < 0.0) ? sv.x : -sv.x)
             : (is_y ? -sv.x : ((d.x < 0.0) ? -sv.z : sv.z))) * inv_2m + 0.5;
    float v = (is_z ? sv.y
             : (is_y ? ((d.y < 0.0) ? sv.z : -sv.z) : sv.y)) * inv_2m + 0.5;
    float layer = fma(floor(face * 0.125), -2.0, face);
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
        vec3 c_uv = cube_uv_face(sv_b);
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
            vec3 c_uv = cube_uv_face(tap_sv);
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
        vec3 c_uv = cube_uv_face(tap_sv);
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
        vec3 c_uv = cube_uv_face(tap_sv);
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

vec2 sample_vsm_pcss(texture2DArray sm_tex, vec3 sv, float sh_dist, out float out_penumbra) {
    // Bloodborne's local VSM cubemaps are already pre-filtered with a 13-tap Gaussian blur
    // (`ps_0f61fd27` / `vsm_blur_to_scratch.comp`), and this deferred PBR pass writes directly
    // into the HDR lighting buffer with no downstream shadow denoiser. Keep a single clean
    // hardware-filtered cubemap fetch and apply analytical receiver-distance contact-hardening
    // light-bleeding reduction instead of wide-cone IGN moment averaging (which inflated VSM
    // variance -> shadow light-bleeding, raw 1-px black stipple dots, and pixel-by-pixel wall
    // shaking under TAA / DLAA subpixel unjitter).
    // Clamp cubemap face UVs to [0.5/W, 1 - 0.5/W] so SS_WrapLinear never wraps across a
    // Color2DArray face border into the opposite 90-degree edge (1-px bright shadow seam, #50).
    vec3 c_uv = cube_uv_face(sv);
    const vec2 half_tx = 0.5 / max(vec2(textureSize(sampler2DArray(sm_tex, fs_samp1), 0).xy), vec2(1.0));
    c_uv.xy = clamp(c_uv.xy, half_tx, vec2(1.0) - half_tx);
    const vec2 vsm = textureLod(sampler2DArray(sm_tex, fs_samp1), c_uv, 0.0).xy;
    out_penumbra = 0.0;
    if (((push_data.buf_offsets2.y >> 24u) & 0x10u) != 0u) {
        const float gap = clamp((sh_dist - vsm.x) / max(vsm.x, 0.04), 0.0, 1.0);
        out_penumbra = sqrt(gap);
    }
    return vsm;
}

mediump mat2x3 eval_vsm_point_light(uint base, vec3 L_vec, float d2, texture2DArray sm_tex, vec3 pos, vec3 N, vec3 V_dir, vec3 R_v, float exp_13, mediump float trans, mediump float rim_factor) {
    vec3 L = L_vec * safe_rsq(d2);
    float NdotL = dot(N, L);
    float RdotL_c = clamp(dot(R_v, L), 0.0, 1.0);
    if (NdotL <= 0.0 && trans == 0.0 && RdotL_c <= 0.0) {
        return mat2x3(vec3(0.0), vec3(0.0));
    }

    mediump float att = 1.0 - sqrt(clamp(s2f(base + 3u) * d2, 0.0, 1.0));
    if (att <= 0.001) {
        return mat2x3(vec3(0.0), vec3(0.0));
    }
    mediump float att2 = att * att;

    vec3 sv = s2_v3(base + 20u) - pos;
    float sh_range = (-s2f(base + 17u)) / (s2f(base + 16u) - 1.0);
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    float p_max;
    if ((fx_bits & 0x80u) != 0u) {
        p_max = (s2f(base + 19u) <= 0.001) ? 1.0 : eval_cube_depth_pcss(sm_tex, pos, sv, N, NdotL, sh_range);
    } else {
        if ((fx_bits & 0x04u) != 0u) {
            sv = g_v2w0 * sv.x + g_v2w1 * sv.y + g_v2w2 * sv.z;
        }
        float sh_dist = max(abs(sv.z), max(abs(sv.x), abs(sv.y))) / sh_range;
        float penumbra = 0.0;
        vec2 sm = sample_vsm_pcss(sm_tex, sv, sh_dist, penumbra);
        float var = max(0.00100000005 / sh_range, (-sm.x * sm.x) + sm.y);
        p_max = max((sm.x >= sh_dist) ? 1.0 : 0.0, var / ((sh_dist - sm.x) * (sh_dist - sm.x) + var));
        if ((fx_bits & 0x10u) != 0u) {
            p_max = smoothstep(mix(0.32, 0.14, penumbra), 1.0, p_max);
        } else if ((fx_bits & 0x02u) != 0u) {
            p_max = smoothstep(0.18, 1.0, p_max);
        }
    }
    mediump float sh_factor = s2f(base + 19u) * (p_max - 1.0) + 1.0;

    mediump vec3 spec_contrib = vec3(0.0);
    if (RdotL_c > 0.0) {
        float l_exp = s2f(base + 7u);
        float spec_pow = max(1.0, (l_exp * exp_13) / (exp_13 * 0.0100021362 + l_exp));
        float spec_brdf = exp2((0.25 * spec_pow) * log2(RdotL_c)) * (0.125 * spec_pow + 0.25);
        spec_contrib = (att2 * sh_factor) * (s2_v3(base + 8u) * spec_brdf);
    }

    mediump vec3 light_col = s2_v3(base + 4u);
    mediump vec3 diff_contrib;
    if (trans == 0.0) {
        diff_contrib = sh_factor * (light_col * (att2 * clamp(NdotL, 0.0, 1.0)));
    } else {
        mediump float wrap = (att2 * sh_factor) * (max(0.0, trans + NdotL) / fma(2.0, trans, 1.0));
        float lv_c = clamp(dot(L, V_dir), 0.0, 1.0);
        mediump float trans_spec = ((lv_c > 0.0) ? exp2((s2f(base + 13u) * 32.0) * log2(lv_c)) : 0.0) * (s2f(base + 12u) * rim_factor);
        diff_contrib = light_col * (wrap + trans * (att2 * trans_spec));
    }
    return mat2x3(diff_contrib, spec_contrib);
}

void main() {
    uint d0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2u;

    vec2 uv = fs_in_attr1_p.xy;
    float depth = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0).x;
    if (depth >= 0.999999) {
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        demote;
        return;
    }
    uint tile_v4 = uint(fs_in_attr1_p.z + 0.5);
    if (tile_v4 > 0u) {
        uint thdr = d1 + ((tile_v4 - 1u) << 2u);
        if (depth < s2f(thdr) || depth > s2f(thdr + 1u)) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
            demote;
            return;
        }
        d1 = thdr + 4u;
    }

    vec4 clip_p = vec4(fs_in_attr0_p.xy, depth, 1.0);
    float inv_w = 1.0 / dot(s1_v4(d0 + 12u), clip_p);
    vec3 pos = vec3(
        dot(s1_v4(d0 + 0u), clip_p),
        dot(s1_v4(d0 + 4u), clip_p),
        dot(s1_v4(d0 + 8u), clip_p)
    ) * inv_w;
    {
        vec3 _gn = cross(dFdx(pos), dFdy(pos));
        float _gl2 = dot(_gn, _gn);
        g_geo_n = (_gl2 > 1e-12) ? (_gn * inversesqrt(_gl2)) : vec3(0.0);
        if (dot(g_geo_n, -pos) < 0.0) g_geo_n = -g_geo_n;
    }

    vec3 L_vec0 = s2_v3(d1 + 0u)  - pos;
    vec3 L_vec1 = s2_v3(d1 + 24u) - pos;
    vec3 L_vec2 = s2_v3(d1 + 48u) - pos;
    vec3 L_vec3 = s2_v3(d1 + 72u) - pos;
    float d2_0 = dot(L_vec0, L_vec0);
    float d2_1 = dot(L_vec1, L_vec1);
    float d2_2 = dot(L_vec2, L_vec2);
    float d2_3 = dot(L_vec3, L_vec3);

    bool in0 = (s2f(d1 + 3u)  * d2_0) < 1.0;
    bool in1 = (s2f(d1 + 27u) * d2_1) < 1.0;
    bool in2 = (s2f(d1 + 51u) * d2_2) < 1.0;
    bool in3 = (s2f(d1 + 75u) * d2_3) < 1.0;
    if (!in0 && !in1 && !in2 && !in3) {
        demote;
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    vec4 t_norm = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0);
    vec3 n_raw = fma(vec3(2.0), t_norm.xyz, vec3(-1.0));
    vec3 n_ts = n_raw * safe_rsq(dot(n_raw, n_raw));
    g_v2w0 = s1_v3(d0 + 16u);
    g_v2w1 = s1_v3(d0 + 20u);
    g_v2w2 = s1_v3(d0 + 24u);
    vec3 N = vec3(
        dot(g_v2w0, n_ts),
        dot(g_v2w1, n_ts),
        dot(g_v2w2, n_ts)
    );

    vec3 V_dir = pos * safe_rsq(dot(pos, pos));
    vec3 R_v = V_dir - N * (2.0 * dot(N, V_dir));
    mediump float rim = max(0.0, 1.0 + dot(-V_dir, N));
    mediump float rim_factor = 0.25 * (rim * rim);

    mediump float ao = textureLod(sampler2D(fs_img2, fs_samp1), uv, 0.0).x;
    mediump vec3 albedo = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0).xyz;
    mediump vec3 albedo2 = albedo * albedo;
    vec4 t_mat = textureLod(sampler2D(fs_img4, fs_samp0), uv, 0.0);

    float exp_13 = exp2(13.0 * t_mat.x);
    mediump float trans = 10.0 * t_mat.y;

    mediump vec3 diff_acc = vec3(0.0);
    mediump vec3 spec_acc = vec3(0.0);
    if (in0) {
        mediump mat2x3 r0 = eval_vsm_point_light(d1 + 0u, L_vec0, d2_0, fs_img5, pos, N, V_dir, R_v, exp_13, trans, rim_factor);
        diff_acc += r0[0];
        spec_acc += r0[1];
    }
    if (in1) {
        mediump mat2x3 r1 = eval_vsm_point_light(d1 + 24u, L_vec1, d2_1, fs_img6, pos, N, V_dir, R_v, exp_13, trans, rim_factor);
        diff_acc += r1[0];
        spec_acc += r1[1];
    }
    if (in2) {
        mediump mat2x3 r2 = eval_vsm_point_light(d1 + 48u, L_vec2, d2_2, fs_img7, pos, N, V_dir, R_v, exp_13, trans, rim_factor);
        diff_acc += r2[0];
        spec_acc += r2[1];
    }
    if (in3) {
        mediump mat2x3 r3 = eval_vsm_point_light(d1 + 72u, L_vec3, d2_3, fs_img8, pos, N, V_dir, R_v, exp_13, trans, rim_factor);
        diff_acc += r3[0];
        spec_acc += r3[1];
    }

    frag_color1 = vec4(albedo2 * (ao * spec_acc), 1.0);
    frag_color0 = vec4(ao * (diff_acc - (albedo2 * diff_acc) * 0.5), 1.0);
}
