#version 460
#extension GL_EXT_samplerless_texture_functions : require
precision highp float;
precision highp int;
// ps_ca7226ec — Clean vectorized G-Buffer foliage/cloth shader (opaque two-sided + lightmap/Blinn-Phong)

layout(early_fragment_tests) in;

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 3) in vec4 fs_in_attr3_p;
layout(location = 4) in vec4 fs_in_attr4_p;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;
layout(location = 2) out mediump vec4 frag_color2;
layout(location = 3) out mediump vec4 frag_color3;
layout(location = 4) out mediump vec4 frag_color4;
layout(location = 5) out mediump vec4 frag_color5;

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

layout(set = 0, binding = 7) uniform texture2D fs_img0;
layout(set = 0, binding = 8) uniform texture2D fs_img1;
layout(set = 0, binding = 9) uniform texture2D fs_img2;
layout(set = 0, binding = 10) uniform texture2D fs_img3;
layout(set = 0, binding = 11) uniform texture2D fs_img4;
layout(set = 0, binding = 12) uniform texture2DArray fs_img5;
layout(set = 0, binding = 13) uniform texture2DArray fs_img6;
layout(set = 0, binding = 14) uniform texture2D fs_img7;
layout(set = 0, binding = 15) uniform sampler fs_samp0;
layout(set = 0, binding = 16) uniform sampler fs_samp1;
layout(set = 0, binding = 17) uniform sampler fs_samp2;
layout(set = 0, binding = 18) uniform sampler fs_samp3;
layout(set = 0, binding = 19) uniform sampler fs_samp4;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
float s3f(uint i) { return uintBitsToFloat(ssbo_3.data[i]); }
float s4f(uint i) { return uintBitsToFloat(ssbo_4.data[i]); }
float s6f(uint i) { return uintBitsToFloat(ssbo_6.data[i]); }
float s7f(uint i) { return uintBitsToFloat(ssbo_7.data[i]); }

float safe_rsq(float x) { return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0; }
vec3 safe_norm(vec3 v) { return v * safe_rsq(dot(v, v)); }
mediump float schlick5(mediump float x) { mediump float x2 = x * x; return x2 * x2 * x; }
float s1_row_dot(uint off, vec4 v) {
    return s1f(off) * v.x + (s1f(off + 1u) * v.y + (s1f(off + 2u) * v.z + s1f(off + 3u) * v.w));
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
    uint d0 = (bo0.x >> 2u) & 0x3Fu;
    uint d1 = (bo0.x >> 10u) & 0x3Fu;
    uint d2 = (bo0.x >> 18u) & 0x3Fu;
    uint d3 = (bo0.x >> 26u) & 0x3Fu;
    uint d4 = (bo0.y >> 2u) & 0x3Fu;
    uint d5 = (bo0.y >> 10u) & 0x3Fu;
    uint d6 = (bo0.y >> 18u) & 0x3Fu;

    bool is_front = gl_FrontFacing;
    vec2 uv0 = fs_in_attr3_p.xy;

    // Stage 1: Normal map -> TBN -> N
    vec4 tex0 = texture(sampler2D(fs_img0, fs_samp0), xform_uv(d2 + 12u, uv0));
    vec3 n_unit = safe_norm(fs_in_attr0_p.xyz);
    vec3 N_vert = is_front ? n_unit : -n_unit;
    vec3 T_vert = safe_norm(fs_in_attr1_p.xyz);
    vec3 B_vert = safe_norm(cross(fs_in_attr0_p.xyz, fs_in_attr1_p.xyz) * fs_in_attr1_p.w);

    float nx = fma(2.0, float(tex0.x), -1.0) * fma(2.0, float(tex0.w), -1.0);
    float ny = fma(2.0, float(tex0.y), -1.0);
    float nz = sqrt(1.0 - clamp(nx * nx + ny * ny, 0.0, 1.0));
    vec3 N = safe_norm(B_vert * nx + (T_vert * ny + N_vert * nz));

    // Stage 2: Gloss, Specular, Lightmap & Uniform-gated Cubemap IBL
    mediump float tex1_x = texture(sampler2D(fs_img1, fs_samp1), xform_uv(d2 + 8u, uv0)).x;
    mediump vec3 tex3_rgb = texture(sampler2D(fs_img3, fs_samp1), xform_uv(d2 + 4u, uv0)).rgb;
    vec4 tex2 = texture(sampler2D(fs_img2, fs_samp2), fs_in_attr3_p.zw);
    mediump vec4 tex4 = texture(sampler2D(fs_img4, fs_samp2), fs_in_attr3_p.zw);
    mediump vec4 tex7 = texture(sampler2D(fs_img7, fs_samp4), xform_uv(d2, uv0));

    mediump float gloss_scale = s4f(d3 + 8u) * 0.00390625;
    mediump float gloss = tex1_x * gloss_scale;
    bool mono_spec = (tex3_rgb.z == 0.0) && (0.0 == tex3_rgb.y);
    mediump vec3 spec = mono_spec ? vec3(tex3_rgb.x) : tex3_rgb;

    uint inst_off = uint(fs_in_attr0_p.w * 1.00001526) * 13u;
    uint sh_base = (inst_off + 8u) * 4u + d4;
    mediump float env_weight = s7f(d6 + 36u);
    float lm_w = clamp(s2f(d1 + 41u) + float(tex2.w), 0.0, 1.0);
    bool need_v = (env_weight != 0.0) || (lm_w > 0.0 && env_weight != 1.0);

    vec3 V = vec3(0.0);
    if (need_v) {
        float inv_proj_w = 1.0 / s1_row_dot(d0 + 32u, fs_in_attr4_p);
        V = safe_norm(vec3(
            -s1_row_dot(d0 + 20u, fs_in_attr4_p) * inv_proj_w + s1f(d0 + 183u),
            -s1_row_dot(d0 + 24u, fs_in_attr4_p) * inv_proj_w + s1f(d0 + 187u),
            -s1_row_dot(d0 + 28u, fs_in_attr4_p) * inv_proj_w + s1f(d0 + 191u)
        ));
    }

    mediump vec3 env_spec_term = vec3(0.0);
    if (env_weight != 0.0) {
        float NdotV = dot(N, V);
        mediump vec3 R = -V + N * (NdotV * 2.0);
        mediump float e_w0 = ssbo_5.data[sh_base];
        mediump float e_w1 = ssbo_5.data[sh_base + 1u];
        mediump float e_w2 = ssbo_5.data[sh_base + 2u];
        mediump float c_env0 = e_w0 * e_w2;
        mediump float c_env1 = fma(-e_w0, e_w1, e_w1);
        mediump float horizon = clamp(dot(R, N_vert) + 1.0, 0.0, 1.0);
        if (horizon > 0.0 && (c_env0 != 0.0 || c_env1 != 0.0)) {
            mediump float mip_lod = min(6.0, 6.5 - gloss * 6.5);
            vec3 c_uv = cube_uv(R);
            mediump vec3 env_acc = vec3(0.0);
            if (c_env0 != 0.0) {
                vec2 ht0 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img5, fs_samp3), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env0 * textureLod(sampler2DArray(fs_img5, fs_samp3), vec3(clamp(c_uv.xy, ht0, vec2(1.0) - ht0), c_uv.z), mip_lod).rgb;
            }
            if (c_env1 != 0.0) {
                vec2 ht1 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img6, fs_samp3), 0).xy) * exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0))), vec2(1.0));
                env_acc += c_env1 * textureLod(sampler2DArray(fs_img6, fs_samp3), vec3(clamp(c_uv.xy, ht1, vec2(1.0) - ht1), c_uv.z), mip_lod).rgb;
            }
            mediump vec3 env_blend = (horizon * horizon) * (env_weight * env_acc);
            mediump float fres = clamp((1.0 + NdotV) * (1.0 + NdotV), 0.0, 1.0) * schlick5(1.0 - clamp(NdotV, 0.0, 1.0));
            mediump vec3 spec_fres = (fres - spec * fres) * (gloss * gloss) + spec;
            env_spec_term = env_blend * spec_fres;
        }
    }

    // Stage 3: Lightmap + Albedo -> 6-MRT export
    mediump vec3 lm_rgb = s2f(d1 + 43u) * (tex4.xyz * (vec3(s6f(d5), s6f(d5 + 1u), s6f(d5 + 2u)) * tex4.xyz));
    mediump vec3 dir_spec = vec3(0.0);
    mediump vec3 diff_lm = lm_rgb * (1.0 - spec);
    if (lm_w > 0.0) {
        vec3 L_dir = safe_norm(fma(vec3(2.0), vec3(tex2.xyz), vec3(-1.0)));
        mediump float lm_w_m = lm_w;
        mediump vec3 lm_dir_rgb = lm_w_m * lm_rgb;
        mediump float nl_wrap = clamp(dot(L_dir, N), 0.0, 1.0);
        diff_lm = (((-spec) * nl_wrap + nl_wrap) * lm_dir_rgb + (lm_rgb - lm_dir_rgb)) * (1.0 - spec);
        if (env_weight != 1.0) {
            vec3 H_dir = safe_norm(V + L_dir);
            float ndoth = clamp(dot(H_dir, N), 0.0, 1.0);
            if (ndoth > 0.0) {
                float lm_pow = max(0.00100000005, exp2(s2f(d1 + 42u) * log2(lm_w))) * (100.0 - s2f(d1 + 40u)) + s2f(d1 + 40u);
                mediump float vh_fres = schlick5(1.0 - clamp(dot(V, H_dir), 0.0, 1.0));
                float spec_exp_raw = exp2(13.0 * float(gloss));
                float spec_exp = max(1.0, (spec_exp_raw * lm_pow) * (1.0 / (spec_exp_raw * 0.0100021362 + lm_pow)));
                float nh_spec = exp2(spec_exp * log2(ndoth)) * ((0.125 * spec_exp + 0.25) * (1.0 - float(env_weight)));
                dir_spec = ((-spec) * vh_fres + (spec + vh_fres)) * (lm_dir_rgb * nh_spec);
            }
        }
    }
    mediump vec3 env_tint = vec3(s4f(d3 + 4u), s4f(d3 + 5u), s4f(d3 + 6u)) * s2f(d1 + 12u);

    mediump float alpha_val = (tex7.w * fs_in_attr2_p.w) * ssbo_5.data[(inst_off + 7u) * 4u + 3u + d4];
    bool alpha_pass = (s4f(d3 + 22u) != 0.0);
    mediump float alpha_zero = alpha_pass ? alpha_val : 0.0;
    mediump float mat_id = 0.00392156886 * float(floatBitsToUint(ssbo_5.data[(inst_off + 6u) * 4u + d4]));

    frag_color5 = vec4((env_spec_term + dir_spec) * env_tint, alpha_pass ? alpha_val : ssbo_5.data[sh_base + 3u]);
    frag_color4 = vec4(diff_lm, alpha_pass ? alpha_val : 1.0);
    frag_color3 = vec4(sqrt(max(spec, vec3(0.0))), alpha_pass ? alpha_val : mat_id);
    frag_color2 = vec4(vec3(s4f(d3), s4f(d3 + 1u), s4f(d3 + 2u)) * tex7.xyz, alpha_val);
    frag_color1 = vec4(gloss_scale * gloss, 0.100000001 * (s7f(d6 + 4u) * fs_in_attr2_p.y), tex4.w, alpha_zero);
    frag_color0 = vec4(fma(vec3(0.5), N, vec3(0.500488758)), alpha_zero);
}
