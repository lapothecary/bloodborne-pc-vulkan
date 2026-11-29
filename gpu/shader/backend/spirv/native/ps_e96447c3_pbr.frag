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

float eval_cube_vsm(uint base, vec3 pos_v) {
    vec3 sv = -pos_v + load_s2_v3(base + 20u);
    vec2 sm = textureLod(sampler2DArray(fs_img5, fs_samp1), cube_uv_face_e9(sv), 0.0).xy;

    float far_d = (-s2f(base + 17u)) / (s2f(base + 16u) + -1.0);
    float dist_n = max(abs(sv.z), max(abs(sv.x), abs(sv.y))) / far_d;
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    const bool pcss_vsm = (fx_bits & 0x10u) != 0u;
    float penumbra = 0.0;
    if (pcss_vsm) {
        const float gap = clamp((dist_n - sm.x) / max(sm.x, 0.04), 0.0, 1.0);
        penumbra = sqrt(gap);
        const float sv_len = length(sv);
        if (sv_len > 1e-4) {
            const vec3 d_dir = sv / sv_len;
            const vec3 up_ref = (abs(d_dir.y) < 0.92) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
            const vec3 t_axis = normalize(cross(up_ref, d_dir));
            const vec3 b_axis = cross(d_dir, t_axis);
            const float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
            const float ang0 = ign * 6.28318530718;
            const float cone = mix(0.004, 0.038, penumbra) * sv_len;
            vec2 mom = sm;
            for (uint k = 0u; k < 4u; ++k) {
                float a = ang0 + float(k) * 1.57079633;
                vec3 tap_v = sv + (t_axis * cos(a) + b_axis * sin(a)) * cone;
                mom += textureLod(sampler2DArray(fs_img5, fs_samp1), cube_uv_face_e9(tap_v), 0.0).xy;
            }
            sm = mom * 0.2;
        }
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

    vec3 L_vec = -pos_v + load_s2_v3(d1 + 0u);
    float d2 = dot(L_vec, L_vec);
    float inv_r2 = s2f(d1 + 3u);
    if (inv_r2 * d2 >= 1.0) {
        demote;
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    mediump vec4 t_norm = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0);
    mediump vec4 t_mat  = textureLod(sampler2D(fs_img4, fs_samp0), uv, 0.0);

    mediump vec3 n_raw = fma(vec3(2.0), t_norm.xyz, vec3(-1.0));
    mediump vec3 n_ts = n_raw * safe_rsq(dot(n_raw, n_raw));
    mediump vec3 N = vec3(
        dot(load_s1_v3(d0 + 16u), n_ts),
        dot(load_s1_v3(d0 + 20u), n_ts),
        dot(load_s1_v3(d0 + 24u), n_ts)
    );

    mediump vec3 neg_V = pos_v * safe_rsq(dot(pos_v, pos_v));
    mediump vec3 R_v = neg_V - N * (2.0 * dot(N, neg_V));
    mediump vec3 L_dir = L_vec * safe_rsq(d2);
    mediump float NdotL = dot(N, L_dir);
    mediump float trans = 10.0 * t_mat.y;
    float RdotL_c = clamp(float(dot(R_v, L_dir)), 0.0, 1.0);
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
    mediump float shadow = eval_cube_vsm(d1, pos_v);

    mediump vec3 d_col = load_s2_v3(d1 + 4u);
    mediump vec3 s_col = load_s2_v3(d1 + 8u);
    mediump float rim_scale = s2f(d1 + 12u);
    float rim_pow = s2f(d1 + 13u);

    mediump float trans_denom = fma(2.0, trans, 1.0);

    mediump vec3 acc_diff;
    if (trans == 0.0) {
        acc_diff = shadow * (d_col * (atten * NdotL_c));
    } else {
        float LdotNegV_c = clamp(float(dot(L_dir, neg_V)), 0.0, 1.0);
        mediump float back_pow = (LdotNegV_c > 0.0) ? exp2((rim_pow * 32.0) * log2(LdotNegV_c)) : 0.0;
        mediump float wrap = (atten * shadow) * (max(0.0, trans + NdotL) / trans_denom) + trans * (atten * (back_pow * (rim_scale * rim_base)));
        acc_diff = d_col * wrap;
    }

    mediump vec3 acc_spec = vec3(0.0);
    if (RdotL_c > 0.0) {
        float exp_g = exp2(13.0 * float(t_mat.x));
        float l_exp = s2f(d1 + 7u);
        float spec_exp = max(1.0, (l_exp * exp_g) / (exp_g * 0.0100021362 + l_exp));
        mediump float spec_pow = exp2((0.25 * spec_exp) * log2(RdotL_c)) * (0.125 * spec_exp + 0.25);
        acc_spec = shadow * (atten * (s_col * spec_pow));
    }

    mediump vec3 f0 = t_spec.xyz * t_spec.xyz;
    frag_color1 = vec4(f0 * (t_mask.x * acc_spec), 1.0);
    frag_color0 = vec4(t_mask.x * (acc_diff - (f0 * acc_diff) * 0.5), 1.0);
}
