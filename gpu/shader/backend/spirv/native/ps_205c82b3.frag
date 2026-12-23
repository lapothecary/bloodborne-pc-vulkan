#version 460
#extension GL_EXT_demote_to_helper_invocation : require
#extension GL_EXT_samplerless_texture_functions : require

// Auxiliary data block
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

// Deferred 4-Point-Light Omnidirectional Depth-PCSS / VSM Cubemap Shadow PBR 2-MRT — ps_205c82b3
layout(early_fragment_tests) in;
layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out vec4 frag_color1;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform texture2DArray fs_img2;
layout(set = 0, binding = 5) uniform texture2D fs_img3;
layout(set = 0, binding = 6) uniform texture2D fs_img4;
layout(set = 0, binding = 7) uniform texture2D fs_img5;
layout(set = 0, binding = 8) uniform texture2DArray fs_img6;
layout(set = 0, binding = 9) uniform texture2DArray fs_img7;
layout(set = 0, binding = 10) uniform texture2DArray fs_img8;
layout(set = 0, binding = 11) uniform sampler fs_samp0;
layout(set = 0, binding = 12) uniform sampler fs_samp1;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
vec4 load_s1_v4(uint i) { return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u)); }

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

vec3 shadow_cube_coords(vec3 v) {
    vec3 nr = -v;
    vec3 ar = abs(nr);
    bool z_maj = (ar.z >= ar.x) && (ar.z >= ar.y);
    bool y_maj = (ar.y >= ar.x);
    float ma = z_maj ? (v.z * -2.0) : (y_maj ? (v.y * -2.0) : (v.x * -2.0));
    float inv_ma = 1.0 / max(abs(ma), 1e-30);
    float sc = z_maj ? ((nr.z < 0.0) ? v.x : -v.x) : (y_maj ? -v.x : ((nr.x < 0.0) ? -v.z : v.z));
    float tc = z_maj ? v.y : (y_maj ? ((nr.y < 0.0) ? v.z : -v.z) : v.y);
    float face = z_maj ? ((nr.z < 0.0) ? 5.0 : 4.0) : (y_maj ? ((nr.y < 0.0) ? 3.0 : 2.0) : ((nr.x < 0.0) ? 1.0 : 0.0));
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
        vec3 c_uv = shadow_cube_coords(sv_b);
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
            vec3 c_uv = shadow_cube_coords(tap_sv);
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
        vec3 c_uv = shadow_cube_coords(tap_sv);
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
        vec3 c_uv = shadow_cube_coords(tap_sv);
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

void eval_shadowed_point_light(
    uint base, texture2DArray sh_img, vec3 sh_vec,
    vec3 pos_v, vec3 V, vec3 neg_V, vec3 N,
    float gloss, float exp_g, float trans, float rim_term,
    out vec3 out_diff, out vec3 out_spec
) {
    vec3 L_vec = -pos_v + vec3(s2f(base + 0u), s2f(base + 1u), s2f(base + 2u));
    float d2 = dot(L_vec, L_vec);
    float inv_r2 = s2f(base + 3u);
    float r0_2 = min(0.0625, 0.25 / max(inv_r2, 1e-6));
    float d2_eff = max(sqrt(d2 * d2 + r0_2 * r0_2), 1e-30);
    float atten_d = max(0.0, (1.0 / d2_eff) - inv_r2);
    float atten_s = 1.0 - clamp(s2f(base + 3u) * d2, 0.0, 1.0);
    vec3 L_dir = L_vec * safe_rsq(d2);
    float NdotL = dot(N, L_dir);
    float NdotL_c = clamp(NdotL, 0.0, 1.0);

    if ((NdotL <= 0.0 && trans == 0.0) || (atten_d <= 0.0 && atten_s <= 0.0)) {
        out_diff = vec3(0.0);
        out_spec = vec3(0.0);
        return;
    }

    float sh_scale = (-s2f(base + 17u)) * (1.0 / (s2f(base + 16u) + -1.0));
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    float cheb;
    if ((fx_bits & 0x80u) != 0u) {
        cheb = (s2f(base + 19u) <= 0.001) ? 1.0 : eval_cube_depth_pcss(sh_img, pos_v, sh_vec, N, NdotL, sh_scale);
    } else {
        if ((fx_bits & 0x04u) != 0u) {
            sh_vec = g_v2w0 * sh_vec.x + g_v2w1 * sh_vec.y + g_v2w2 * sh_vec.z;
        }
        vec3 sh_c = shadow_cube_coords(sh_vec);
        const vec2 sh_ht = 0.5 / max(vec2(textureSize(sampler2DArray(sh_img, fs_samp1), 0).xy), vec2(1.0));
        sh_c.xy = clamp(sh_c.xy, sh_ht, vec2(1.0) - sh_ht);
        vec4 sh_tex = textureLod(sampler2DArray(sh_img, fs_samp1), sh_c, 0.0);
        float sh_var = max(0.00100000005 / sh_scale, (-sh_tex.x) * sh_tex.x + sh_tex.y);
        float sh_dist = max(abs(sh_vec.z), max(abs(sh_vec.x), abs(sh_vec.y))) * (1.0 / sh_scale);
        cheb = max((sh_tex.x >= sh_dist) ? 1.0 : 0.0, sh_var * (1.0 / ((sh_dist - sh_tex.x) * (sh_dist - sh_tex.x) + sh_var)));
        if ((fx_bits & 0x10u) != 0u) {
            const float penumbra = sqrt(clamp((sh_dist - sh_tex.x) / max(sh_tex.x, 0.04), 0.0, 1.0));
            cheb = smoothstep(mix(0.32, 0.14, penumbra), 1.0, cheb);
        } else if ((fx_bits & 0x02u) != 0u) {
            cheb = smoothstep(0.18, 1.0, cheb);
        }
    }
    float shadow = s2f(base + 19u) * (-1.0 + cheb) + 1.0;

    vec3 l_col = vec3(s2f(base + 4u), s2f(base + 5u), s2f(base + 6u));
    if (trans == 0.0) {
        out_diff = atten_d * (shadow * (l_col * NdotL_c));
    } else {
        float wrap = (atten_d * shadow) * (max(0.0, trans + NdotL) * (1.0 / fma(2.0, trans, 1.0)));
        float back_cos = clamp(dot(L_dir, neg_V), 0.0, 1.0);
        float back_pow = (back_cos > 0.0) ? exp2((s2f(base + 13u) * 32.0) * log2(back_cos)) : 0.0;
        float back = trans * (atten_d * (back_pow * (s2f(base + 12u) * rim_term)));
        out_diff = l_col * (wrap + back);
    }

    out_spec = vec3(0.0);
    if (NdotL_c > 0.0 && atten_s > 0.0) {
        vec3 H = (V + L_dir) * safe_rsq(dot(V + L_dir, V + L_dir));
        float NdotH_c = clamp(dot(H, N), 0.0, 1.0);
        if (NdotH_c > 0.0) {
            float l_pow = s2f(base + 7u);
            float spec_exp = max(1.0, (l_pow * exp_g) * (1.0 / (exp_g * 0.0100021362 + l_pow)));
            float blinn = exp2(spec_exp * log2(NdotH_c));
            float nrm_fade = exp2(0.0999755859 * log2(NdotL_c));
            vec3 s_col = vec3(s2f(base + 8u), s2f(base + 9u), s2f(base + 10u));
            out_spec = (atten_s * (shadow * ((s_col * blinn) * nrm_fade))) * (0.125 * spec_exp + 0.25);
        }
    }
}

void main() {
    uint u0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(u0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(u0, 8, 8) >> 2u;

    vec2 uv = fs_in_attr1_p.xy;
    vec4 tex_depth = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0);
    if (tex_depth.x >= 0.999999) {
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        demote;
        return;
    }
    uint tile_v4 = uint(fs_in_attr1_p.z + 0.5);
    if (tile_v4 > 0u) {
        uint thdr = d1 + ((tile_v4 - 1u) << 2u);
        if (tex_depth.x < s2f(thdr) || tex_depth.x > s2f(thdr + 1u)) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
            demote;
            return;
        }
        d1 = thdr + 4u;
    }
    vec4 tex_nrm   = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0);

    vec4 clip_p = vec4(fs_in_attr0_p.xy, tex_depth.x, 1.0);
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

    vec4 tex_mat  = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0);
    vec4 tex_spec = textureLod(sampler2D(fs_img4, fs_samp0), uv, 0.0);
    vec4 tex_ao   = textureLod(sampler2D(fs_img5, fs_samp1), uv, 0.0);

    vec3 N_w = fma(vec3(2.0), tex_nrm.xyz, vec3(-1.0));
    N_w *= safe_rsq(dot(N_w, N_w));
    g_v2w0 = load_s1_v4(d0 + 16u).xyz;
    g_v2w1 = load_s1_v4(d0 + 20u).xyz;
    g_v2w2 = load_s1_v4(d0 + 24u).xyz;
    vec3 N = vec3(
        dot(g_v2w0, N_w),
        dot(g_v2w1, N_w),
        dot(g_v2w2, N_w)
    );

    float pos_rsq = safe_rsq(dot(pos_v, pos_v));
    vec3 V = (-pos_v) * pos_rsq;
    vec3 neg_V = pos_v * pos_rsq;

    float rim = max(0.0, 1.0 + dot(-neg_V, N));
    float rim_term = 0.25 * (rim * rim);
    float exp_g = exp2(13.0 * tex_mat.x);
    float trans = 10.0 * tex_mat.y;

    vec3 sh_vec0 = -pos_v + vec3(s2f(d1 + 20u), s2f(d1 + 21u), s2f(d1 + 22u));
    vec3 sh_vec1 = -pos_v + vec3(s2f(d1 + 44u), s2f(d1 + 45u), s2f(d1 + 46u));
    vec3 sh_vec2 = -pos_v + vec3(s2f(d1 + 68u), s2f(d1 + 69u), s2f(d1 + 70u));
    vec3 sh_vec3 = -pos_v + vec3(s2f(d1 + 92u), s2f(d1 + 93u), s2f(d1 + 94u));

    vec3 diff0, spec0, diff1, spec1, diff2, spec2, diff3, spec3;
    eval_shadowed_point_light(d1 + 0u,  fs_img2, sh_vec0, pos_v, V, neg_V, N, tex_mat.x, exp_g, trans, rim_term, diff0, spec0);
    eval_shadowed_point_light(d1 + 24u, fs_img6, sh_vec1, pos_v, V, neg_V, N, tex_mat.x, exp_g, trans, rim_term, diff1, spec1);
    eval_shadowed_point_light(d1 + 48u, fs_img7, sh_vec2, pos_v, V, neg_V, N, tex_mat.x, exp_g, trans, rim_term, diff2, spec2);
    eval_shadowed_point_light(d1 + 72u, fs_img8, sh_vec3, pos_v, V, neg_V, N, tex_mat.x, exp_g, trans, rim_term, diff3, spec3);

    vec3 diff_sum = diff0 + diff1 + diff2 + diff3;
    vec3 spec_sum = spec0 + spec1 + spec2 + spec3;
    vec3 spec_sq = tex_spec.xyz * tex_spec.xyz;

    frag_color1 = vec4(spec_sq * (tex_ao.x * spec_sum), 1.0);
    frag_color0 = vec4(tex_ao.x * (diff_sum - (spec_sq * diff_sum) * 0.5), 1.0);
}
