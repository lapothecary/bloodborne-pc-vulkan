// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 1 Local Shadow Fragment Shader — Enhanced Depth-PCSS Mode.
// Writes linear normalized depth `d = clip.w * (1.0 / farZ)` to R16G16Sfloat `.r`, skipping
// subgroupQuadBroadcast variance ALU (Enhanced PCSS only samples channel `.r`).
#version 450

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
    frag_color0 = vec4(d, 0.0, 0.0, 0.0);
}
