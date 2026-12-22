#version 460
#extension GL_EXT_samplerless_texture_functions : require
precision highp float;
precision highp int;
// ps_bd1d09f0 — Clean vectorized forward-lit 1-MRT transparent/foliage PBR shader

layout(early_fragment_tests) in;

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 3) in vec4 fs_in_attr3_p;
layout(location = 4) in vec4 fs_in_attr4_p;
layout(location = 5) in vec4 fs_in_attr5_p;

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
layout(set = 0, binding = 2, std430) readonly buffer ssbo_3_buf { float data[]; } ssbo_3;
layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_buf { uint data[]; } ssbo_4;
layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_buf { uint data[]; } ssbo_5;
layout(set = 0, binding = 5, std430) readonly buffer ssbo_6_buf { uint data[]; } ssbo_6;

layout(set = 0, binding = 6) uniform texture2D fs_img0;
layout(set = 0, binding = 7) uniform texture2D fs_img1;
layout(set = 0, binding = 8) uniform texture2D fs_img2;
layout(set = 0, binding = 9) uniform texture2D fs_img3;
layout(set = 0, binding = 10) uniform texture2DArray fs_img4;
layout(set = 0, binding = 11) uniform texture2D fs_img5;
layout(set = 0, binding = 12) uniform texture2DArray fs_img6;
layout(set = 0, binding = 13) uniform texture2D fs_img7;
layout(set = 0, binding = 14) uniform sampler fs_samp0;
layout(set = 0, binding = 15) uniform sampler fs_samp1;
layout(set = 0, binding = 16) uniform sampler fs_samp2;
layout(set = 0, binding = 17) uniform sampler fs_samp3;
layout(set = 0, binding = 18) uniform sampler fs_samp4;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
float s4f(uint i) { return uintBitsToFloat(ssbo_4.data[i]); }
float s5f(uint i) { return uintBitsToFloat(ssbo_5.data[i]); }
float s6f(uint i) { return uintBitsToFloat(ssbo_6.data[i]); }
vec3 s4v3(uint i) { return vec3(s4f(i), s4f(i + 1u), s4f(i + 2u)); }

float safe_rsq(float x) { return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0; }
vec3 safe_norm(vec3 v) { return v * safe_rsq(dot(v, v)); }
mediump float schlick5(mediump float cos_theta) {
    mediump float t = 1.0 - clamp(cos_theta, 0.0, 1.0);
    mediump float t2 = t * t;
    return t2 * t2 * t;
}
vec2 xform_uv(uint off, vec2 uv) {
    return vec2(uv.x * s1f(off) + s1f(off + 2u), uv.y * s1f(off + 1u) + s1f(off + 3u));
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
mediump float eval_sh(uint base, mediump vec3 n, bool is_front) {
    mediump float d = n.z * ssbo_3.data[base + 2u] + (n.x * ssbo_3.data[base] + n.y * ssbo_3.data[base + 1u]);
    mediump float c = ssbo_3.data[base + 3u];
    // DO NOT REMOVE: Two-sided forward grass/foliage underside translucency fix
    // (GXFlver_GrassSpcBump_Fwd.ppo). Gated strictly to !is_front so front faces stay
    // 100% PS4 parity while grass undersides do not turn pitch black from below.
    return is_front ? max(0.0, c + d) : max(0.0, max(c + d, (c - d) * 0.85));
}

void main() {
    uvec4 bo0 = push_data.buf_offsets0;
    uint d0 = (bo0.x >> 2u) & 0x3Fu;
    uint d1 = (bo0.x >> 10u) & 0x3Fu;
    uint d2 = (bo0.x >> 18u) & 0x3Fu;
    uint d3 = (bo0.x >> 26u) & 0x3Fu;
    uint d4 = (bo0.y >> 2u) & 0x3Fu;
    uint d5 = (bo0.y >> 10u) & 0x3Fu;

    bool is_front = gl_FrontFacing;

    float inv_w = 1.0 / fs_in_attr3_p.w;
    vec2 screen_uv = vec2(fma(0.5, fs_in_attr3_p.x * inv_w, 0.5), fma(-0.5, fs_in_attr3_p.y * inv_w, 0.5));
    vec4 tex0 = texture(sampler2D(fs_img0, fs_samp0), xform_uv(d0 + 12u, fs_in_attr5_p.xy));
    vec4 tex1 = texture(sampler2D(fs_img1, fs_samp1), xform_uv(d0 + 8u, fs_in_attr5_p.xy));
    mediump vec4 tex2 = texture(sampler2D(fs_img2, fs_samp1), xform_uv(d0 + 4u, fs_in_attr5_p.xy));
    mediump vec4 tex3 = textureLod(sampler2D(fs_img3, fs_samp2), screen_uv, 0.0);
    mediump vec4 tex7 = texture(sampler2D(fs_img7, fs_samp4), xform_uv(d0, fs_in_attr5_p.xy));

    vec3 n_unit = safe_norm(fs_in_attr0_p.xyz);
    vec3 N_vert = is_front ? n_unit : -n_unit;
    vec3 T_vert = safe_norm(fs_in_attr1_p.xyz);
    vec3 B_vert = safe_norm(cross(fs_in_attr0_p.xyz, fs_in_attr1_p.xyz)) * fs_in_attr1_p.w;

    float nx = fma(2.0, tex0.x, -1.0) * fma(2.0, tex0.w, -1.0);
    float ny = fma(2.0, tex0.y, -1.0);
    float nz = sqrt(1.0 - clamp(nx * nx + ny * ny, 0.0, 1.0));
    vec3 N = safe_norm(B_vert * nx + (T_vert * ny + N_vert * nz));

    vec3 V = safe_norm(fs_in_attr4_p.xyz);
    float NdotV = dot(N, V);
    vec3 R = -V + N * (NdotV * 2.0);

    float gloss = tex1.x * (s2f(d1 + 8u) * 0.00390625);

    uint inst_off = uint(fs_in_attr0_p.w * 1.00001526) * 13u;
    uint sh_base = (inst_off + 8u) * 4u + d2;
    mediump float sh_shadow = ssbo_3.data[(inst_off + 12u) * 4u + d2];
    mediump float ao = ((0.0 != fs_in_attr2_p.x) ? fs_in_attr2_p.x : 1.0) * ((s2f(d1 + 12u) * tex3.x + 1.0) - s2f(d1 + 12u));

    bool mono_spec = (tex2.z == 0.0) && (tex2.y == 0.0);
    mediump vec3 spec = vec3(tex2.x, mono_spec ? tex2.x : tex2.y, mono_spec ? tex2.x : tex2.z);

    mediump vec3 env_rgb = vec3(0.0);
    mediump vec3 spec_fres = vec3(0.0);
    if (ao > 0.0) {
        mediump float mip_lod = min(6.0, 6.5 - gloss * 6.5);
        mediump vec4 ssr = textureLod(sampler2D(fs_img5, fs_samp3), screen_uv, mip_lod);
        mediump float horizon = clamp(dot(R, N_vert) + 1.0, 0.0, 1.0);
        mediump float env_mask = ao * ((horizon * horizon) * (1.0 - ssr.w));
        mediump float e_w0 = ssbo_3.data[sh_base];
        mediump float e_w1 = ssbo_3.data[sh_base + 1u];
        mediump float e_w2 = ssbo_3.data[sh_base + 2u];
        mediump float c_env0 = e_w0 * e_w2;
        mediump float c_env1 = fma(-e_w0, e_w1, e_w1);
        mediump vec3 env_acc = vec3(0.0);
        if (env_mask > 0.0 && (c_env0 != 0.0 || c_env1 != 0.0)) {
            vec3 c_uv = cube_uv(R);
            if (c_env0 != 0.0) {
                vec2 ht0 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img4, fs_samp2), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env0 * textureLod(sampler2DArray(fs_img4, fs_samp2), vec3(clamp(c_uv.xy, ht0, vec2(1.0) - ht0), c_uv.z), mip_lod).rgb;
            }
            if (c_env1 != 0.0) {
                vec2 ht1 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img6, fs_samp2), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env1 * textureLod(sampler2DArray(fs_img6, fs_samp2), vec3(clamp(c_uv.xy, ht1, vec2(1.0) - ht1), c_uv.z), mip_lod).rgb;
            }
        }
        env_rgb = ao * ssr.xyz + env_acc * env_mask;
        mediump float fres = schlick5(NdotV) * clamp(((NdotV + ao) * (NdotV + ao) + ao) - 1.0, 0.0, 1.0);
        spec_fres = (fres - spec * fres) * (gloss * gloss) + spec;
    }
    mediump vec3 sh_rgb = vec3(eval_sh(sh_base + 4u, N, is_front), eval_sh(sh_base + 8u, N, is_front), eval_sh(sh_base + 12u, N, is_front));

    vec3 L0 = s4v3(d3);
    vec3 L1 = s4v3(d3 + 4u);
    mediump float nl0 = dot(L0, N);
    mediump float nl1 = dot(L1, N);
    // DO NOT REMOVE: Forward grass/foliage underside directional transmission (!is_front ONLY).
    mediump float nl0_c = clamp(is_front ? nl0 : max(nl0, -nl0 * 0.85), 0.0, 1.0);
    mediump float nl1_c = clamp(is_front ? nl1 : max(nl1, -nl1 * 0.85), 0.0, 1.0);
    mediump vec3 diff_acc = (s4v3(d3 + 16u) * sh_shadow) * ((-spec) * nl0_c + nl0_c)
                  + s4v3(d3 + 20u) * ((-spec) * nl1_c + nl1_c);

    float spec_exp_raw = exp2(13.0 * gloss);
    float spec_denom_bias = spec_exp_raw * 0.0100021362;
    mediump vec3 spec_acc = vec3(0.0);
    mediump float h_fade0 = clamp(nl0 * 16.0, 0.0, 1.0);
    if (h_fade0 > 0.0) {
        vec3 H0 = safe_norm(V + L0);
        float nh0_c = clamp(dot(H0, N), 0.0, 1.0);
        if (nh0_c > 0.0) {
            float exp0 = max(1.0, (s4f(d3 + 3u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s4f(d3 + 3u))));
            float nh0 = exp2(exp0 * log2(nh0_c)) * (0.125 * exp0 + 0.25);
            mediump float vh0 = schlick5(dot(V, H0));
            spec_acc += (h_fade0 * (nh0 * (s4v3(d3 + 32u) * sh_shadow))) * ((-spec) * vh0 + (spec + vh0));
        }
    }
    mediump float h_fade1 = clamp(nl1 * 16.0, 0.0, 1.0);
    if (h_fade1 > 0.0) {
        vec3 H1 = safe_norm(V + L1);
        float nh1_c = clamp(dot(H1, N), 0.0, 1.0);
        if (nh1_c > 0.0) {
            float exp1 = max(1.0, (s4f(d3 + 7u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s4f(d3 + 7u))));
            float nh1 = exp2(exp1 * log2(nh1_c)) * (exp1 * 0.125 + 0.25);
            mediump float vh1 = schlick5(dot(V, H1));
            spec_acc += ((-spec) * vh1 + (spec + vh1)) * (h_fade1 * (nh1 * s4v3(d3 + 36u)));
        }
    }

    if (ssbo_4.data[d3 + 64u] > 0u) {
        vec3 L2 = s4v3(d3 + 8u);
        mediump float hw2 = fma(0.5, dot(L2, N), 0.5);
        mediump float c2 = clamp(hw2 * hw2, 0.0, 1.0);
        diff_acc = s4v3(d3 + 24u) * ((-spec) * c2 + c2) + diff_acc;
        vec3 H2 = safe_norm(V + L2);
        float nh2_c = clamp(dot(H2, N), 0.0, 1.0);
        if (nh2_c > 0.0) {
            float exp2_v = max(1.0, (s4f(d3 + 11u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s4f(d3 + 11u))));
            float nh2 = exp2(exp2_v * log2(nh2_c)) * (0.125 * exp2_v + 0.25);
            mediump float vh2 = schlick5(dot(V, H2));
            spec_acc += (nh2 * s4v3(d3 + 40u)) * ((-spec) * vh2 + (spec + vh2));
        }
    }
    if (ssbo_4.data[d3 + 65u] > 0u) {
        vec3 L3 = s4v3(d3 + 12u);
        mediump float hw3 = fma(0.5, dot(L3, N), 0.5);
        mediump float c3 = clamp(hw3 * hw3, 0.0, 1.0);
        diff_acc = s4v3(d3 + 28u) * ((-spec) * c3 + c3) + diff_acc;
        vec3 H3 = safe_norm(V + L3);
        float nh3_c = clamp(dot(H3, N), 0.0, 1.0);
        if (nh3_c > 0.0) {
            float exp3_v = max(1.0, (s4f(d3 + 15u) * spec_exp_raw) * (1.0 / (spec_denom_bias + s4f(d3 + 15u))));
            float nh3 = exp2(exp3_v * log2(nh3_c)) * (0.125 * exp3_v + 0.25);
            mediump float vh3 = schlick5(dot(V, H3));
            spec_acc += (nh3 * s4v3(d3 + 44u)) * ((-spec) * vh3 + (spec + vh3));
        }
    }

    mediump vec3 alb = vec3(s2f(d1), s2f(d1 + 1u), s2f(d1 + 2u)) * tex7.xyz;
    mediump vec3 env_tint = vec3(s2f(d1 + 4u), s2f(d1 + 5u), s2f(d1 + 6u)) * s5f(d4 + 12u);
    mediump vec3 lit = alb * (ao * ((-spec) * sh_rgb + sh_rgb) + diff_acc) + (spec_fres * env_rgb + spec_acc) * env_tint;

    uint tint_base = (inst_off + 7u) * 4u + d2;
    mediump vec3 inst_tint = vec3(ssbo_3.data[tint_base], ssbo_3.data[tint_base + 1u], ssbo_3.data[tint_base + 2u]);
    mediump vec3 col_tinted = lit * inst_tint;
    mediump float luma_bias = -1.0 + (col_tinted.z * 0.114480004 + (col_tinted.x * 0.298909992 + 0.586610019 * col_tinted.y));

    mediump vec3 col_rad = col_tinted;
    float df_str = s6f(d5 + 8u);
    if (df_str > 0.0) {
        float dist_xz = sqrt(fs_in_attr4_p.x * fs_in_attr4_p.x + fs_in_attr4_p.z * fs_in_attr4_p.z);
        mediump float fog_rad = clamp(df_str + df_str * (-exp2(-(s6f(d5 + 10u) * (dist_xz - s6f(d5 + 9u))))), 0.0, 1.0);
        if (fog_rad > 0.0) {
            col_rad = fog_rad * (-col_tinted + vec3(s6f(d5 + 4u), s6f(d5 + 5u), s6f(d5 + 6u)) * (s6f(d5 + 7u) * luma_bias + 1.0)) + col_tinted;
        }
    }

    mediump vec3 col_final = col_rad;
    float hf_str = s6f(d5 + 12u);
    if (hf_str > 0.0) {
        mediump float fog_h = clamp(hf_str * clamp(s6f(d5 + 14u) * ((s6f(d5 + 15u) - fs_in_attr4_p.y) - s6f(d5 + 13u)), 0.0, 1.0), 0.0, 1.0);
        if (fog_h > 0.0) {
            col_final = fog_h * (vec3(s6f(d5 + 16u), s6f(d5 + 17u), s6f(d5 + 18u)) * (s6f(d5 + 19u) * luma_bias + 1.0) - col_rad) + col_rad;
        }
    }

    frag_color0 = vec4(col_final, (tex7.w * fs_in_attr2_p.w) * ssbo_3.data[tint_base + 3u]);
}
