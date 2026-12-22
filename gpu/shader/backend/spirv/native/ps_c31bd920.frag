#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_demote_to_helper_invocation : require
precision highp float;
precision highp int;
// ps_c31bd920 — Clean vectorized forward-lit 1-MRT lightmapped + IBL/SSR PBR shader with 4-tap CSM, wrap/SSS, and dither cutout
// Early cutout demote + helperInvocationEXT() exit skips 4-tap 4K CSM, 2 IBL cubemaps, SSR, lightmap spec, wrap/SSS, 4 lights, and fog.

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 3) in vec4 fs_in_attr3_p;
layout(location = 5) in vec4 fs_in_attr4_p;
layout(location = 6) in vec4 fs_in_attr5_p;

layout(location = 0) out mediump vec4 frag_color0;

layout(push_constant) uniform AuxData {
    float xoffset, yoffset, xscale, yscale;
    uvec4 ud_regs0, ud_regs1, ud_regs2, ud_regs3;
    uvec4 buf_offsets0, buf_offsets1;
    uvec2 buf_offsets2;
    uint motion_param, scene_size;
} push_data;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;
layout(set = 0, binding = 2, std430) readonly buffer ssbo_3_buf { uint data[]; } ssbo_3;
layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_buf { uint data[]; } ssbo_4;
layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_buf { float data[]; } ssbo_5;
layout(set = 0, binding = 5, std430) readonly buffer ssbo_6_buf { uint data[]; } ssbo_6;
layout(set = 0, binding = 6, std430) readonly buffer ssbo_7_buf { uint data[]; } ssbo_7;
layout(set = 0, binding = 7, std430) readonly buffer ssbo_8_buf { uint data[]; } ssbo_8;
layout(set = 0, binding = 8, std430) readonly buffer ssbo_9_buf { uint data[]; } ssbo_9;
layout(set = 0, binding = 9, std430) readonly buffer srt_flatbuf_buf { uint data[]; } srt_flatbuf;

layout(set = 0, binding = 10) uniform texture2D fs_img0;
layout(set = 0, binding = 11) uniform texture2D fs_img1;
layout(set = 0, binding = 12) uniform texture2D fs_img2;
layout(set = 0, binding = 13) uniform texture2D fs_img3;
layout(set = 0, binding = 14) uniform texture2D fs_img4;
layout(set = 0, binding = 15) uniform texture2D fs_img5;
layout(set = 0, binding = 16) uniform texture2D fs_img6;
layout(set = 0, binding = 17) uniform texture2D fs_img7;
layout(set = 0, binding = 18) uniform texture2DArray fs_img8;
layout(set = 0, binding = 19) uniform texture2D fs_img9;
layout(set = 0, binding = 20) uniform texture2DArray fs_img10;
layout(set = 0, binding = 21) uniform texture2D fs_img11;
layout(set = 0, binding = 22) uniform sampler fs_samp0;
layout(set = 0, binding = 23) uniform sampler fs_samp1;
layout(set = 0, binding = 24) uniform sampler fs_samp2;
layout(set = 0, binding = 25) uniform sampler fs_samp3;
layout(set = 0, binding = 26) uniform samplerShadow fs_samp4;
layout(set = 0, binding = 27) uniform sampler fs_samp5;
layout(set = 0, binding = 28) uniform sampler fs_samp6;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
float s3f(uint i) { return uintBitsToFloat(ssbo_3.data[i]); }
float s4f(uint i) { return uintBitsToFloat(ssbo_4.data[i]); }
float s6f(uint i) { return uintBitsToFloat(ssbo_6.data[i]); }
float s7f(uint i) { return uintBitsToFloat(ssbo_7.data[i]); }
float s8f(uint i) { return uintBitsToFloat(ssbo_8.data[i]); }
float s9f(uint i) { return uintBitsToFloat(ssbo_9.data[i]); }
vec4 s1v4(uint i) { return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u)); }
vec3 s6v3(uint i) { return vec3(s6f(i), s6f(i + 1u), s6f(i + 2u)); }
vec3 s8v3(uint i) { return vec3(s8f(i), s8f(i + 1u), s8f(i + 2u)); }

float safe_rsq(float x) { return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0; }
vec3 safe_norm(vec3 v) { return v * safe_rsq(dot(v, v)); }
mediump float schlick5(mediump float cos_theta) {
    mediump float t = 1.0 - clamp(cos_theta, 0.0, 1.0);
    mediump float t2 = t * t;
    return t2 * t2 * t;
}
mediump float pow32_clamped(mediump float x) {
    mediump float p = clamp(x, 0.0, 1.0);
    p *= p; p *= p; p *= p; p *= p;
    return p * p;
}
vec2 xform_uv(uint off, vec2 uv) {
    return vec2(uv.x * s3f(off) + s3f(off + 2u), uv.y * s3f(off + 1u) + s3f(off + 3u));
}
vec3 cube_uv(vec3 r) {
    bool iz = (abs(r.z) >= abs(r.x)) && (abs(r.z) >= abs(r.y));
    bool iy = (abs(r.y) >= abs(r.x));
    float ma = iz ? (r.z * 2.0) : (iy ? (r.y * 2.0) : (r.x * 2.0));
    float inv_ma = 1.0 / max(abs(ma), 1e-30);
    float face = iz ? ((r.z < 0.0) ? 5.0 : 4.0)
                    : (iy ? ((r.y < 0.0) ? 3.0 : 2.0) : ((r.x < 0.0) ? 1.0 : 0.0));
    float sc = iz ? ((r.z < 0.0) ? -r.x : r.x)
                  : (iy ? r.x : ((r.x < 0.0) ? r.z : -r.z));
    float tc = iz ? -r.y : (iy ? ((r.y < 0.0) ? -r.z : r.z) : -r.y);
    return vec3(sc * inv_ma + 0.5, tc * inv_ma + 0.5, fma(floor(face * 0.125), -2.0, face));
}

void main() {
    uvec4 bo0 = push_data.buf_offsets0;
    // Reference binding 9 (srt_flatbuf) so pre-opt interface matches raw PS4 SPV (29 descs);
    // spirv-opt folds `(& 0u)` away so zero runtime SSBO load is emitted.
    uint d0 = ((bo0.x >> 2u) & 0x3Fu) | (srt_flatbuf.data[0] & 0u);
    uint d1 = (bo0.x >> 10u) & 0x3Fu;
    uint d2 = (bo0.x >> 18u) & 0x3Fu;
    uint d3 = (bo0.x >> 26u) & 0x3Fu;
    uint d4 = (bo0.y >> 2u) & 0x3Fu;
    uint d5 = (bo0.y >> 10u) & 0x3Fu;
    uint d6 = (bo0.y >> 18u) & 0x3Fu;
    uint d7 = (bo0.y >> 26u) & 0x3Fu;
    uint d8 = (bo0.z >> 2u) & 0x3Fu;

    // Cutout alpha + uniform-gated dither FIRST, then 2x2 quad-alive early-exit
    // before the 5 remaining anisotropic material fetches (preserving exact quad derivatives).
    vec4 tex10 = texture(sampler2D(fs_img11, fs_samp6), xform_uv(d2, fs_in_attr3_p.xy));
    uint inst_off = uint(fs_in_attr0_p.w * 1.00001526) * 13u;
    uint tint_base = (inst_off + 7u) * 4u + d4;
    float alpha_base = tex10.w * fs_in_attr2_p.w;
    float out_alpha = alpha_base * ssbo_5.data[tint_base + 3u];
    float dither_scale = s4f(d3 + 21u);
    float alpha_cmp = alpha_base;
    if (dither_scale != 0.0) {
        float inv_w_d = 1.0 / fs_in_attr4_p.w;
        vec2 scr_uv_d = vec2(fma(0.5 * fs_in_attr4_p.x, inv_w_d, 0.5), fma(-0.5 * fs_in_attr4_p.y, inv_w_d, 0.5));
        vec2 dither_uv = vec2(0.25 * s1f(d0 + 4u) * scr_uv_d.x, 0.25 * s1f(d0 + 5u) * scr_uv_d.y);
        float dither_w = texture(sampler2D(fs_img0, fs_samp0), dither_uv).w;
        alpha_cmp += dither_scale * (dither_w - 0.5);
    }
    bool do_demote = (s4f(d3 + 20u) > alpha_cmp) || (out_alpha == 0.0);
    if (do_demote) {
        demote;
    }
    const float keep = (do_demote || helperInvocationEXT()) ? 0.0 : 1.0;
    const float row_alive = float((keep + abs(dFdxFine(keep))) > 0.0);
    if ((row_alive + abs(dFdyFine(row_alive))) == 0.0) {
        return;
    }

    vec4 tex1 = texture(sampler2D(fs_img1, fs_samp1), xform_uv(d2 + 12u, fs_in_attr3_p.xy));
    mediump vec4 tex2 = texture(sampler2D(fs_img2, fs_samp2), xform_uv(d2 + 8u, fs_in_attr3_p.xy));
    vec4 tex3 = texture(sampler2D(fs_img3, fs_samp3), fs_in_attr3_p.zw);
    mediump vec4 tex4 = texture(sampler2D(fs_img4, fs_samp2), xform_uv(d2 + 4u, fs_in_attr3_p.xy));
    mediump vec4 tex6 = texture(sampler2D(fs_img7, fs_samp3), fs_in_attr3_p.zw);
    if (keep == 0.0) {
        return;
    }

    float inv_w = 1.0 / fs_in_attr4_p.w;
    vec3 ndc = fs_in_attr4_p.xyz * inv_w;
    vec2 screen_uv = vec2(fma(0.5, ndc.x, 0.5), fma(-0.5, ndc.y, 0.5));
    mediump float ao_w = s4f(d3 + 12u);
    mediump float ao_tex_x = (ao_w != 0.0) ? textureLod(sampler2D(fs_img5, fs_samp0), screen_uv, 0.0).x : 0.0;

    vec3 n_unit = safe_norm(fs_in_attr0_p.xyz);
    vec3 N_vert = gl_FrontFacing ? n_unit : -n_unit;
    vec3 T_vert = safe_norm(fs_in_attr1_p.xyz);
    vec3 B_vert = safe_norm(cross(fs_in_attr0_p.xyz, fs_in_attr1_p.xyz) * fs_in_attr1_p.w);

    float nx = fma(2.0, float(tex1.x), -1.0) * fma(2.0, float(tex1.w), -1.0);
    float ny = fma(2.0, float(tex1.y), -1.0);
    float nz = sqrt(1.0 - clamp(nx * nx + ny * ny, 0.0, 1.0));
    vec3 N = safe_norm(B_vert * nx + (T_vert * ny + N_vert * nz));
    vec3 V = safe_norm(fs_in_attr5_p.xyz);
    float NdotV = dot(N, V);

    // View-space position & gated 4-tap CSM shadow lookup
    vec4 ndc4 = vec4(ndc, 1.0);
    float inv_vw = 1.0 / dot(s1v4(d0 + 48u), ndc4);
    vec3 view_pos = vec3(dot(s1v4(d0 + 36u), ndc4), dot(s1v4(d0 + 40u), ndc4), dot(s1v4(d0 + 44u), ndc4)) * inv_vw;

    uint sh_base = (inst_off + 8u) * 4u + d4;
    mediump float sh_inst = ssbo_5.data[(inst_off + 12u) * 4u + d4];
    mediump float shadow_fade = sh_inst * clamp(s1f(d0 + 73u) * (s1f(d0 + 72u) - length(view_pos)), 0.0, 1.0);
    mediump float pcf = 1.0;
    if (shadow_fade > 0.0) {
        float view_z = view_pos.z;
        uint c_idx = ((s1f(d0 + 176u) < view_z) ? 1u : 0u)
                   + ((view_z > s1f(d0 + 177u)) ? 1u : 0u)
                   + ((view_z > s1f(d0 + 178u)) ? 1u : 0u);
        uint c_base = c_idx << 2u;
        float sx = dot(s1v4((c_base + 28u) * 4u + d0), ndc4);
        float sy = dot(s1v4((c_base + 29u) * 4u + d0), ndc4);
        float sz = dot(s1v4((c_base + 30u) * 4u + d0), ndc4);
        float sw = dot(s1v4((c_base + 31u) * 4u + d0), ndc4);
        float inv_sw = 1.0 / sw;
        float dref = sz * inv_sw;
        float pcf_o0 = s1f(d0 + 74u);
        float pcf_o1 = s1f(d0 + 75u);
        mediump float sh0 = textureLod(sampler2DShadow(fs_img6, fs_samp4), vec3((sx + sw * pcf_o1) * inv_sw, (sy - sw * pcf_o0) * inv_sw, dref), 0.0);
        mediump float sh1 = textureLod(sampler2DShadow(fs_img6, fs_samp4), vec3((sx + sw * pcf_o0) * inv_sw, (sy + sw * pcf_o1) * inv_sw, dref), 0.0);
        mediump float sh2 = textureLod(sampler2DShadow(fs_img6, fs_samp4), vec3((sx - sw * pcf_o0) * inv_sw, (sy - sw * pcf_o1) * inv_sw, dref), 0.0);
        mediump float sh3 = textureLod(sampler2DShadow(fs_img6, fs_samp4), vec3((sx - sw * pcf_o1) * inv_sw, (sy + sw * pcf_o0) * inv_sw, dref), 0.0);
        pcf = 0.25 * (sh3 + (sh2 + (sh1 + sh0)));
    }

    mediump float gloss = tex2.x * (s4f(d3 + 8u) * 0.00390625);
    mediump float e_w0 = ssbo_5.data[sh_base];
    mediump float e_w1 = ssbo_5.data[sh_base + 1u];
    mediump float e_w2 = ssbo_5.data[sh_base + 2u];
    mediump float e_w3 = ssbo_5.data[sh_base + 3u];
    mediump float ao = ((fs_in_attr2_p.x != 0.0) ? fs_in_attr2_p.x : 1.0) * ((ao_w * ao_tex_x + 1.0) - ao_w);

    mediump vec3 shadow_rgb = (pcf - 1.0) * (vec3(s1f(d0 + 76u), s1f(d0 + 77u), s1f(d0 + 78u)) * shadow_fade) + vec3(sh_inst);
    mediump vec3 env_sh_shadow = sh_inst * fma(vec3(e_w3), shadow_rgb - 1.0, vec3(1.0));
    mediump vec3 shadow_lm = tex6.w * shadow_rgb;

    bool mono_spec = (tex4.z == 0.0) && (tex4.y == 0.0);
    mediump vec3 spec = vec3(tex4.x, mono_spec ? tex4.x : tex4.y, mono_spec ? tex4.x : tex4.z);
    float spec_exp_raw = exp2(13.0 * float(gloss));
    float spec_denom_bias = spec_exp_raw * 0.0100021362;

    // Environment cubemap + SSR reflection (uniform env_weight & per-pixel weight gated)
    mediump float env_weight = s7f(d6 + 36u);
    mediump vec3 env_spec_term = vec3(0.0);
    if (env_weight != 0.0 && ao > 0.0) {
        mediump vec3 R = -V + N * (NdotV * 2.0);
        mediump float mip_lod = min(6.0, 6.5 - gloss * 6.5);
        mediump vec4 ssr = textureLod(sampler2D(fs_img9, fs_samp5), screen_uv, mip_lod);
        mediump float horizon = clamp(dot(R, N_vert) + 1.0, 0.0, 1.0);
        mediump float env_mask = ao * ((horizon * horizon) * (1.0 - ssr.w));
        mediump float c_env0 = e_w0 * e_w2;
        mediump float c_env1 = fma(-e_w0, e_w1, e_w1);
        mediump vec3 env_acc = vec3(0.0);
        if (env_mask > 0.0 && (c_env0 != 0.0 || c_env1 != 0.0)) {
            vec3 c_uv = cube_uv(R);
            if (c_env0 != 0.0) {
                vec2 ht0 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img8, fs_samp0), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env0 * textureLod(sampler2DArray(fs_img8, fs_samp0), vec3(clamp(c_uv.xy, ht0, vec2(1.0) - ht0), c_uv.z), mip_lod).rgb;
            }
            if (c_env1 != 0.0) {
                vec2 ht1 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img10, fs_samp0), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env1 * textureLod(sampler2DArray(fs_img10, fs_samp0), vec3(clamp(c_uv.xy, ht1, vec2(1.0) - ht1), c_uv.z), mip_lod).rgb;
            }
        }
        mediump vec3 env_rgb = ao * ssr.xyz + env_acc * env_mask;
        mediump float fres = schlick5(NdotV) * clamp(((NdotV + ao) * (NdotV + ao) + ao) - 1.0, 0.0, 1.0);
        mediump vec3 spec_fres = (fres - spec * fres) * (gloss * gloss) + spec;
        env_spec_term = (env_weight * spec_fres) * env_rgb;
    }

    // Directional lightmap diffuse & specular (blended with IBL via env_weight)
    vec3 lm_dir = safe_norm(fma(vec3(2.0), vec3(tex3.xyz), vec3(-1.0)));
    float lm_factor = clamp(s2f(d1 + 41u) + float(tex3.w), 0.0, 1.0);
    mediump vec3 lm_col = s2f(d1 + 43u) * (tex6.xyz * (s6v3(d5) * tex6.xyz));
    mediump float lm_factor_m = lm_factor;
    mediump vec3 lm_dir_col = lm_factor_m * lm_col;
    mediump vec3 lm_amb_col = lm_col - lm_dir_col;
    mediump float lm_nl = clamp(dot(lm_dir, N), 0.0, 1.0);
    mediump vec3 lm_diff_raw = ((-spec) * lm_nl + lm_nl) * lm_dir_col + lm_amb_col;
    mediump vec3 lm_diff = ao * ((-spec) * lm_diff_raw + lm_diff_raw);

    mediump vec3 lm_spec = vec3(0.0);
    mediump float lm_spec_w = ao * (1.0 - env_weight);
    if (lm_spec_w != 0.0 && lm_factor > 0.0) {
        vec3 H_lm = safe_norm(V + lm_dir);
        float lm_nh_c = clamp(dot(H_lm, N), 0.0, 1.0);
        if (lm_nh_c > 0.0) {
            float lm_area = max(0.00100000005, exp2(s2f(d1 + 42u) * log2(lm_factor))) * (100.0 - s2f(d1 + 40u)) + s2f(d1 + 40u);
            float lm_exp = max(1.0, (spec_exp_raw * lm_area) * (1.0 / (spec_denom_bias + lm_area)));
            float lm_spec_scale = (exp2(lm_exp * log2(lm_nh_c)) * (0.125 * lm_exp + 0.25)) * float(lm_spec_w);
            mediump float lm_vh = schlick5(dot(V, H_lm));
            lm_spec = ((-spec) * lm_vh + (spec + lm_vh)) * (lm_dir_col * lm_spec_scale);
        }
    }
    mediump vec3 env_plus_lm_spec = env_spec_term + lm_spec;

    // Direct Lights 0 & 1 (standard or subsurface-wrap)
    vec3 L0 = s8v3(d7);
    vec3 L1 = s8v3(d7 + 4u);
    mediump float wrap = s7f(d6 + 4u) * fs_in_attr2_p.y;
    mediump float ndotl0 = dot(L0, N);
    mediump float ndotl1 = dot(L1, N);
    mediump vec3 diff_acc;
    if (wrap == 0.0) {
        mediump float nl0 = clamp(ndotl0, 0.0, 1.0);
        mediump float nl1 = clamp(ndotl1, 0.0, 1.0);
        diff_acc = (s8v3(d7 + 16u) * shadow_lm) * ((-spec) * nl0 + nl0)
                 + s8v3(d7 + 20u) * ((-spec) * nl1 + nl1);
    } else {
        mediump float inv_wrap = 1.0 / fma(2.0, wrap, 1.0);
        mediump float w0 = max(0.0, wrap + ndotl0) * inv_wrap;
        mediump float w1 = max(0.0, wrap + ndotl1) * inv_wrap;
        diff_acc = (s8v3(d7 + 16u) * shadow_lm) * w0 + s8v3(d7 + 20u) * w1;
    }

    mediump vec3 spec_acc = vec3(0.0);
    mediump float h_fade0 = clamp(ndotl0 * 16.0, 0.0, 1.0);
    if (h_fade0 > 0.0) {
        vec3 H0 = safe_norm(V + L0);
        float nh0_c = clamp(dot(H0, N), 0.0, 1.0);
        if (nh0_c > 0.0) {
            float exp0 = max(1.0, (s8f(d7 + 3u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s8f(d7 + 3u))));
            float nh0 = exp2(exp0 * log2(nh0_c)) * (exp0 * 0.125 + 0.25);
            mediump float vh0 = schlick5(dot(V, H0));
            spec_acc += (h_fade0 * (nh0 * (s8v3(d7 + 32u) * shadow_lm))) * ((-spec) * vh0 + (spec + vh0));
        }
    }
    mediump float h_fade1 = clamp(ndotl1 * 16.0, 0.0, 1.0);
    if (h_fade1 > 0.0) {
        vec3 H1 = safe_norm(V + L1);
        float nh1_c = clamp(dot(H1, N), 0.0, 1.0);
        if (nh1_c > 0.0) {
            float exp1 = max(1.0, (s8f(d7 + 7u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s8f(d7 + 7u))));
            float nh1 = exp2(exp1 * log2(nh1_c)) * (0.125 * exp1 + 0.25);
            mediump float vh1 = schlick5(dot(V, H1));
            spec_acc += ((-spec) * vh1 + (spec + vh1)) * (h_fade1 * (nh1 * s8v3(d7 + 36u)));
        }
    }

    if (ssbo_8.data[d7 + 64u] > 0u) {
        vec3 L2 = s8v3(d7 + 8u);
        mediump float hw2 = fma(0.5, dot(L2, N), 0.5);
        mediump float c2 = clamp(hw2 * hw2, 0.0, 1.0);
        diff_acc = s8v3(d7 + 24u) * ((-spec) * c2 + c2) + diff_acc;
        vec3 H2 = safe_norm(V + L2);
        float nh2_c = clamp(dot(H2, N), 0.0, 1.0);
        if (nh2_c > 0.0) {
            float exp2_v = max(1.0, (s8f(d7 + 11u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s8f(d7 + 11u))));
            float nh2 = exp2(exp2_v * log2(nh2_c)) * (0.125 * exp2_v + 0.25);
            mediump float vh2 = schlick5(dot(V, H2));
            spec_acc += (nh2 * s8v3(d7 + 40u)) * ((-spec) * vh2 + (spec + vh2));
        }
    }
    if (ssbo_8.data[d7 + 65u] > 0u) {
        vec3 L3 = s8v3(d7 + 12u);
        mediump float hw3 = fma(0.5, dot(L3, N), 0.5);
        mediump float c3 = clamp(hw3 * hw3, 0.0, 1.0);
        diff_acc = s8v3(d7 + 28u) * ((-spec) * c3 + c3) + diff_acc;
        vec3 H3 = safe_norm(V + L3);
        float nh3_c = clamp(dot(H3, N), 0.0, 1.0);
        if (nh3_c > 0.0) {
            float exp3_v = max(1.0, (s8f(d7 + 15u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s8f(d7 + 15u))));
            float nh3 = exp2(exp3_v * log2(nh3_c)) * (0.125 * exp3_v + 0.25);
            mediump float vh3 = schlick5(dot(V, H3));
            spec_acc += (nh3 * s8v3(d7 + 44u)) * ((-spec) * vh3 + (spec + vh3));
        }
    }

    // Backlit forward-scatter subsurface translucency when wrap > 0
    // Gate direct sun/sky backlit transmission by baked lightmap & CSM shadow (`shadow_lm` / `tex6.w`)
    // so translucent flowers/foliage inside dark caves cannot catch sun backlight through solid rock.
    if (wrap > 0.0) {
        mediump float ndv = max(0.0, 1.0 + NdotV);
        mediump float sss_scale = 0.25 * (ndv * ndv);
        mediump float b0 = pow32_clamped(dot(L0, -V)) * sss_scale;
        mediump float b1 = pow32_clamped(dot(L1, -V)) * sss_scale;
        diff_acc += wrap * ((s8v3(d7 + 16u) * shadow_lm) * b0 + (s8v3(d7 + 20u) * tex6.w) * b1);
    }

    mediump vec3 alb = vec3(s4f(d3), s4f(d3 + 1u), s4f(d3 + 2u)) * tex10.xyz;
    mediump vec3 env_tint = vec3(s4f(d3 + 4u), s4f(d3 + 5u), s4f(d3 + 6u)) * s2f(d1 + 12u);
    mediump vec3 lit = alb * (lm_diff * env_sh_shadow + diff_acc)
             + env_tint * (env_plus_lm_spec * env_sh_shadow + spec_acc);

    mediump vec3 inst_tint = vec3(ssbo_5.data[tint_base], ssbo_5.data[tint_base + 1u], ssbo_5.data[tint_base + 2u]);
    mediump vec3 col_tinted = lit * inst_tint;
    mediump float luma_bias = -1.0 + (col_tinted.z * 0.114480004 + (col_tinted.x * 0.298909992 + 0.586610019 * col_tinted.y));

    mediump vec3 col_rad = col_tinted;
    float df_str = s9f(d8 + 8u);
    if (df_str > 0.0) {
        float dist_xz = sqrt(fs_in_attr5_p.x * fs_in_attr5_p.x + fs_in_attr5_p.z * fs_in_attr5_p.z);
        mediump float fog_rad = clamp(df_str + df_str * (-exp2(-(s9f(d8 + 10u) * (dist_xz - s9f(d8 + 9u))))), 0.0, 1.0);
        if (fog_rad > 0.0) {
            col_rad = fog_rad * (-col_tinted + vec3(s9f(d8 + 4u), s9f(d8 + 5u), s9f(d8 + 6u)) * (s9f(d8 + 7u) * luma_bias + 1.0)) + col_tinted;
        }
    }

    mediump vec3 col_final = col_rad;
    float hf_str = s9f(d8 + 12u);
    if (hf_str > 0.0) {
        mediump float fog_h = clamp(hf_str * clamp(s9f(d8 + 14u) * ((s9f(d8 + 15u) - fs_in_attr5_p.y) - s9f(d8 + 13u)), 0.0, 1.0), 0.0, 1.0);
        if (fog_h > 0.0) {
            col_final = fog_h * (vec3(s9f(d8 + 16u), s9f(d8 + 17u), s9f(d8 + 18u)) * (s9f(d8 + 19u) * luma_bias + 1.0) - col_rad) + col_rad;
        }
    }

    frag_color0 = vec4(col_final, out_alpha);
}
