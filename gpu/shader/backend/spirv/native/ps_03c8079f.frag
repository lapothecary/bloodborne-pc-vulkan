// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 GLSL replacement for ps 0x0000000003c8079f
// (CSM/spot/cube alpha-tested shadow depth pass with vertex alpha: packed RGB8 depth,
// depth-only noclip, and clip-distance cldist permutations _0.._2).
#version 460
#extension GL_EXT_demote_to_helper_invocation : require
precision highp float;
precision highp int;

#if defined(HAS_CLDIST)
layout(location = 0) in vec4 cldist_attr0;
layout(location = 1) in vec4 fs_in_attr0;
layout(location = 2) in vec4 fs_in_attr1;
#else
layout(location = 0) in vec4 fs_in_attr0;
layout(location = 1) in vec4 fs_in_attr1;
#endif

#if defined(PACK_DEPTH)
layout(location = 0) out vec4 frag_color0;
#endif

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

layout(set = 0, binding = 0) readonly buffer SSBO1 { uint data[]; } ssbo_1;
layout(set = 0, binding = 1) readonly buffer SSBO2 { uint data[]; } ssbo_2;
layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform sampler fs_samp0;

void main() {
    const uint packed_offs = push_data.buf_offsets0.x;
    const uint d0 = (packed_offs & 0xFFu) >> 2u;
    const uint d1 = ((packed_offs >> 8u) & 0xFFu) >> 2u;

#if defined(HAS_CLDIST)
    if (any(lessThan(cldist_attr0, vec4(0.0)))) {
        demote;
    }
#endif

    const vec2 uv_scale = vec2(uintBitsToFloat(ssbo_1.data[d0 + 0u]),
                               uintBitsToFloat(ssbo_1.data[d0 + 1u]));
    const vec2 uv_bias = vec2(uintBitsToFloat(ssbo_1.data[d0 + 2u]),
                              uintBitsToFloat(ssbo_1.data[d0 + 3u]));
    const vec2 uv = fma(fs_in_attr1.zw, uv_scale, uv_bias);
    const float alpha = texture(sampler2D(fs_img0, fs_samp0), uv).w * fs_in_attr0.w;

    const float thresh = uintBitsToFloat(ssbo_2.data[d1 + 20u]);
    const float bias = uintBitsToFloat(ssbo_2.data[d1 + 21u]);
    if (thresh > fma(bias, -0.5, alpha) || alpha == 0.0) {
        demote;
#if defined(PACK_DEPTH)
        return;
#endif
    }

#if defined(PACK_DEPTH)
    const float d = fs_in_attr1.x / fs_in_attr1.y;
    const float r = fract(d * 65025.0);
    const float g = fract(d * 255.0);
    const float kInv255 = 0.00392156886;
    frag_color0 = clamp(vec4(r, fma(r, -kInv255, g), fma(g, -kInv255, d), alpha),
                        vec4(-65504.0), vec4(65504.0));
#endif
}
