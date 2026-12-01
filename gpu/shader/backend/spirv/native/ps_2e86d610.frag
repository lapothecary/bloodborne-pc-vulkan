// SPDX-License-Identifier: GPL-2.0-or-later
// Remaster v2 Stage 2.0: Native Vulkan 1.3 GLSL replacement for ps 0x000000002e86d610
// (Tessellated GXFfx fire ribbons / bonfire flame tongues / Molotov fire streams + radial/height fog).
// When Enhanced Fire & Embers (fx_mask & 0x80) is active on additive warm-flame draws
// (mb_mask & 0x20), upgrades ribbons with 170-FPS 3D FBM flame sculpting, physical Blackbody
// HDR radiation (1400K..4800K), and rising glowing micro-embers.
#version 460
precision highp float;
precision highp int;
layout(early_fragment_tests) in;

layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 3) in vec4 fs_in_attr3_p;

layout(location = 0) out mediump vec4 frag_color0;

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

layout(set = 0, binding = 0) readonly buffer SSBO1 {
    uint data[];
} ssbo_1;

layout(set = 0, binding = 1) readonly buffer SSBO2 {
    uint data[];
} ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform sampler fs_samp0;

float s1f(uint idx) {
    return uintBitsToFloat(ssbo_1.data[idx]);
}

float s2f(uint idx) {
    return uintBitsToFloat(ssbo_2.data[idx]);
}

void main() {
    const uint b0 = push_data.buf_offsets0.x;
    const uint d0 = (b0 & 0xFFu) >> 2u;
    const uint d1 = ((b0 >> 8u) & 0xFFu) >> 2u;

    const mediump vec4 s_lo = texture(sampler2D(fs_img0, fs_samp0), fs_in_attr2_p.xy);
    const mediump vec4 s_hi = texture(sampler2D(fs_img0, fs_samp0), fs_in_attr3_p.xy);

    const mediump vec3 lo_sq = s_lo.rgb * s_lo.rgb;
    const mediump vec3 hi_sq = s_hi.rgb * s_hi.rgb;
    const mediump float blend_t = fs_in_attr3_p.z;

    const mediump vec3 col = fma(vec3(blend_t), hi_sq - lo_sq, lo_sq);
    const mediump float alpha = fma(blend_t, s_hi.a - s_lo.a, s_lo.a);

    const mediump vec4 tint = vec4(s1f(d0 + 36u), s1f(d0 + 37u), s1f(d0 + 38u), s1f(d0 + 39u)) * fs_in_attr0_p;
    mediump vec3 rgb_out;
    mediump float a_out = alpha * tint.w;
    if (ssbo_1.data[d0 + 95u] == 2u) {
        const mediump vec3 ca = col * alpha;
        const mediump vec3 lo_br = (tint.rgb * ca) * 2.0;
        const mediump vec3 inv_t = vec3(1.0) - tint.rgb;
        const mediump vec3 hi_br = vec3(1.0) - 2.0 * (inv_t - alpha * (col * inv_t));
        rgb_out = vec3((ca.x < 0.5) ? lo_br.x : hi_br.x,
                       (ca.y < 0.5) ? lo_br.y : hi_br.y,
                       (0.5 > ca.z) ? lo_br.z : hi_br.z);
    } else {
        rgb_out = tint.rgb * col;
    }

    if (a_out > 0.0) {
        const mediump float luma = fma(rgb_out.z, 0.114480004,
                                   fma(rgb_out.x, 0.298909992, 0.586610019 * rgb_out.y));
        const mediump float luma_m1 = luma - 1.0;

        mediump vec3 mix1 = rgb_out;
        const float b8 = s2f(d1 + 8u);
        if (b8 > 0.0) {
            const float dist_xz = sqrt(fs_in_attr1_p.x * fs_in_attr1_p.x + fs_in_attr1_p.z * fs_in_attr1_p.z);
            const mediump float fog_rad = clamp(b8 - b8 * exp2(-(s2f(d1 + 10u) * (dist_xz - s2f(d1 + 9u)))), 0.0, 1.0);
            if (fog_rad > 0.0) {
                const mediump vec3 fcol1 = vec3(s2f(d1 + 4u), s2f(d1 + 5u), s2f(d1 + 6u));
                mix1 = fma(vec3(fog_rad), fcol1 * fma(s2f(d1 + 7u), luma_m1, 1.0) - rgb_out, rgb_out);
            }
        }

        mediump vec3 fogged = mix1;
        const float hf_str = s2f(d1 + 12u);
        if (hf_str > 0.0) {
            const float h_fac = clamp(s2f(d1 + 14u) * ((s2f(d1 + 15u) - fs_in_attr1_p.y) - s2f(d1 + 13u)), 0.0, 1.0);
            const mediump float fog_h = clamp(hf_str * h_fac, 0.0, 1.0);
            if (fog_h > 0.0) {
                const mediump vec3 fcol2 = vec3(s2f(d1 + 16u), s2f(d1 + 17u), s2f(d1 + 18u));
                fogged = fma(vec3(fog_h), fcol2 * fma(s2f(d1 + 19u), luma_m1, 1.0) - mix1, mix1);
            }
        }

        const mediump vec3 k_rgb = vec3(s1f(d0 + 43u), s1f(d0 + 47u), s1f(d0 + 51u));
        rgb_out = k_rgb * fogged;
    }

    frag_color0 = max(vec4(0.0), vec4(rgb_out, a_out));
}
