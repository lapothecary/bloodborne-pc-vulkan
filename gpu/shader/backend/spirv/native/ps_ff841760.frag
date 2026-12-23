// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 GLSL replacement for ps 0x00000000ff841760
// (Alpha-tested VSM depth-moment (d, d^2 + 0.25*(dx^2 + dy^2)) with vertex alpha and
// separate UV / depth attributes; eliminates lingering BaryCoordKHR and 6 u32<->f32 bitcasts).
#version 460
#extension GL_KHR_shader_subgroup_quad : require
#extension GL_EXT_demote_to_helper_invocation : require
precision highp float;
precision highp int;

#if defined(HAS_CLDIST)
layout(location = 0) in vec4 cldist_attr0;
layout(location = 1) in vec4 fs_in_attr0;
layout(location = 2) in vec2 fs_in_attr1;
layout(location = 3) in float fs_in_depth;
#else
layout(location = 0) in vec4 fs_in_attr0;
layout(location = 1) in vec2 fs_in_attr1;
layout(location = 2) in float fs_in_depth;
#endif

layout(location = 0) out vec4 frag_color0;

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
layout(set = 0, binding = 2) readonly buffer SSBO3 { uint data[]; } ssbo_3;
layout(set = 0, binding = 3) uniform texture2D fs_img0;
layout(set = 0, binding = 4) uniform sampler fs_samp0;

void main() {
    const uint packed_offs = push_data.buf_offsets0.x;
    const uint d0 = (packed_offs & 0xFFu) >> 2u;
    const uint d1 = ((packed_offs >> 8u) & 0xFFu) >> 2u;
    const uint d2 = ((packed_offs >> 16u) & 0xFFu) >> 2u;

#if defined(HAS_CLDIST)
    if (any(lessThan(cldist_attr0, vec4(0.0)))) {
        demote;
    }
#endif

    const vec2 uv_scale = vec2(uintBitsToFloat(ssbo_1.data[d0 + 0u]),
                               uintBitsToFloat(ssbo_1.data[d0 + 1u]));
    const vec2 uv_bias = vec2(uintBitsToFloat(ssbo_1.data[d0 + 2u]),
                              uintBitsToFloat(ssbo_1.data[d0 + 3u]));
    const vec2 uv = fma(fs_in_attr1, uv_scale, uv_bias);
    const float alpha = texture(sampler2D(fs_img0, fs_samp0), uv).w * fs_in_attr0.w;

    const float thresh = uintBitsToFloat(ssbo_2.data[d1 + 20u]);
    const float bias = uintBitsToFloat(ssbo_2.data[d1 + 21u]);
    if (thresh > fma(bias, -0.5, alpha) || alpha == 0.0) {
        demote;
    }

    // Evaluate depth uniformly across all 4 quad lanes (including demoted helpers) so
    // subgroupQuadBroadcast computes valid finite geometric derivatives along foliage edges.
    const float d_raw = uintBitsToFloat(ssbo_3.data[d2 + 1u]) * fs_in_depth;
    const float d = (isnan(d_raw) || isinf(d_raw)) ? 0.0 : clamp(d_raw, -255.0, 255.0);
    const float d_q0 = subgroupQuadBroadcast(d, 0u);
    const float dy = subgroupQuadBroadcast(d, 2u) - d_q0;
    const float dx = subgroupQuadBroadcast(d, 1u) - d_q0;
    const float m2_raw = fma(0.25, fma(dx, dx, dy * dy), d * d);
    const float m2 = (isnan(m2_raw) || isinf(m2_raw)) ? 65000.0 : clamp(m2_raw, 0.0, 65000.0);
    frag_color0 = vec4(d, m2, 0.0, clamp(alpha, -65504.0, 65504.0));
}
