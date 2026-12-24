// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 1 Local Shadow Fragment Shader — Default VSM Mode.
// Matches ps_1ae03d75_vsm_moment.frag exact (d, d^2 + 0.25*(dx^2 + dy^2)) with FP16 finite
// saturation for R16G16Sfloat cubemaps.
#version 450
#extension GL_KHR_shader_subgroup_quad : require

layout(early_fragment_tests) in;

layout(location = 0) in float in_linear_depth;
layout(location = 0) out vec4 frag_color0;

layout(push_constant) uniform ShadowMdiPush {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_inv_far;
} pc;

void main() {
    const float d_raw = pc.eye_inv_far.w * in_linear_depth;
    const float d = (isnan(d_raw) || isinf(d_raw)) ? 0.0 : clamp(d_raw, -255.0, 255.0);
    const float d_q0 = subgroupQuadBroadcast(d, 0u);
    const float dy = subgroupQuadBroadcast(d, 2u) - d_q0;
    const float dx = subgroupQuadBroadcast(d, 1u) - d_q0;
    const float m2_raw = fma(0.25, fma(dx, dx, dy * dy), d * d);
    const float m2 = (isnan(m2_raw) || isinf(m2_raw)) ? 65000.0 : clamp(m2_raw, 0.0, 65000.0);
    frag_color0 = vec4(d, m2, 0.0, 0.0);
}
