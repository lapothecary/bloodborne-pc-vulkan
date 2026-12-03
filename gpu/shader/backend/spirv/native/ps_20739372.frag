// SPDX-License-Identifier: GPL-2.0-or-later
// Remaster v2 Stage 2.0: Native Vulkan 1.3 GLSL replacement for ps 0x0000000020739372
// (2-MRT half-res soft-particle flipbook VFX + fog, blend_t = fs_in_attr5_p.z — twin of ps_d729c469).
#version 460
#extension GL_EXT_samplerless_texture_functions : require
precision highp float;
precision highp int;
layout(early_fragment_tests) in;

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

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 3) in vec4 fs_in_attr3_p;
layout(location = 4) in vec4 fs_in_attr4_p;
layout(location = 5) in vec4 fs_in_attr5_p;

layout(location = 0) out mediump vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform sampler fs_samp0;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }

void main() {
    uint u0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(u0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(u0, 8, 8) >> 2u;

    mediump vec4 tex1 = texture(sampler2D(fs_img0, fs_samp0), fs_in_attr5_p.xy);
    mediump vec4 tex0 = texture(sampler2D(fs_img0, fs_samp0), fs_in_attr4_p.xy);
    mediump float blend_w = fs_in_attr5_p.z;

    mediump vec3 sq0 = tex0.xyz * tex0.xyz;
    mediump vec3 sq1 = tex1.xyz * tex1.xyz;
    mediump vec3 tex_rgb = blend_w * (-sq0 + sq1) + sq0;
    mediump float tex_a = blend_w * (tex1.w - tex0.w) + tex0.w;

    bool mode2 = (ssbo_1.data[d0 + 95u] == 2u);
    mediump vec3 c_mod = vec3(s1f(d0 + 36u), s1f(d0 + 37u), s1f(d0 + 38u));
    mediump vec3 base_rgb;
    if (mode2) {
        mediump vec3 v_mod = c_mod * fs_in_attr0_p.xyz;
        mediump vec3 inv_v = -v_mod + 1.0;
        mediump vec3 ta = tex_rgb * tex_a;
        base_rgb = vec3(
            (ta.x < 0.5) ? ((v_mod.x * ta.x) * 2.0) : (1.0 - 2.0 * (inv_v.x - tex_a * (tex_rgb.x * inv_v.x))),
            (ta.y < 0.5) ? ((v_mod.y * ta.y) * 2.0) : (1.0 - 2.0 * (inv_v.y - tex_a * (tex_rgb.y * inv_v.y))),
            (0.5 > ta.z) ? ((v_mod.z * ta.z) * 2.0) : (1.0 - 2.0 * (inv_v.z - tex_a * (tex_rgb.z * inv_v.z)))
        );
    } else {
        base_rgb = c_mod * (tex_rgb * fs_in_attr0_p.xyz);
    }

    float inv_w = 1.0 / fs_in_attr2_p.w;
    vec2 screen_uv = vec2(fma(0.5, fs_in_attr2_p.x * inv_w, 0.5), fma(-0.5, fs_in_attr2_p.y * inv_w, 0.5));
    float tex_depth = textureLod(sampler2D(fs_img1, fs_samp0), screen_uv, 0.0).x;
    float lin_z = (-s1f(d0 + 16u)) * (1.0 / (s1f(d0 + 17u) * tex_depth - s1f(d0 + 18u)));
    mediump float soft_fade = max(0.0, min(fs_in_attr1_p.w, lin_z - fs_in_attr1_p.z));
    mediump float alpha_raw = (s1f(d0 + 39u) * (tex_a * fs_in_attr0_p.w)) * soft_fade;

    mediump vec3 out_rgb = base_rgb;
    if (alpha_raw > 0.0) {
        mediump vec3 col_scale = vec3(s1f(d0 + 43u), s1f(d0 + 47u), s1f(d0 + 51u));
        mediump vec3 lit_rgb = col_scale * base_rgb;
        mediump float luma_bias = -1.0 + (lit_rgb.z * 0.114480004 + (lit_rgb.x * 0.298909992 + 0.586610019 * lit_rgb.y));

        mediump vec3 after_rad = lit_rgb;
        float b8 = s2f(d1 + 8u);
        if (b8 > 0.0) {
            float dist_xz = sqrt(fs_in_attr3_p.x * fs_in_attr3_p.x + fs_in_attr3_p.z * fs_in_attr3_p.z);
            mediump float fog_rad = clamp(b8 + b8 * (-exp2(-(s2f(d1 + 10u) * (dist_xz - s2f(d1 + 9u))))), 0.0, 1.0);
            if (fog_rad > 0.0) {
                mediump float rad_mod = s2f(d1 + 7u) * luma_bias + 1.0;
                mediump vec3 rad_col = vec3(s2f(d1 + 4u), s2f(d1 + 5u), s2f(d1 + 6u)) * rad_mod;
                after_rad = fog_rad * (rad_col - lit_rgb) + lit_rgb;
            }
        }

        out_rgb = after_rad;
        float b12 = s2f(d1 + 12u);
        if (b12 > 0.0) {
            mediump float fog_hgt = clamp(b12 * clamp(s2f(d1 + 14u) * ((s2f(d1 + 15u) - fs_in_attr3_p.y) - s2f(d1 + 13u)), 0.0, 1.0), 0.0, 1.0);
            if (fog_hgt > 0.0) {
                mediump float hgt_mod = s2f(d1 + 19u) * luma_bias + 1.0;
                mediump vec3 hgt_col = vec3(s2f(d1 + 16u), s2f(d1 + 17u), s2f(d1 + 18u)) * hgt_mod;
                out_rgb = fog_hgt * (hgt_col - after_rad) + after_rad;
            }
        }
    }

    mediump vec3 final_rgb = max(vec3(0.0), out_rgb);
    mediump float final_a = max(0.0, alpha_raw);

    mediump vec4 out0 = vec4(final_rgb, final_a);
    mediump vec4 mrt1_scale = vec4(s1f(d0 + 88u), s1f(d0 + 89u), s1f(d0 + 90u), s1f(d0 + 91u));
    frag_color1 = mrt1_scale * out0;
    frag_color0 = out0;
}
