// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2A): Skinned Shadow MDI Vertex Shader.
// Reads already-skinned world-space `GpuSkinnedVertex.pos` directly from `curr_skinned_vb`
// (binding 0, stride 32 B, R32G32B32_SFLOAT @ offset 0, `baseVertex = dst_curr_vtx_off`) —
// zero bone reads, zero descriptor sets, and exact camera-relative subtraction matching
// `shadow_mdi.vert` & `shadow_mdi_{pcss,vsm}.frag` 1:1.
#version 450

layout(location = 0) in vec3 in_world_pos;

layout(push_constant) uniform SkinShadowMdiPush {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_inv_far; // xyz = eye/light world position (0 for ortho CSM), w = 1.0 / farZ
} pc;

layout(location = 0) out float out_linear_depth;

void main() {
    const vec3 d = in_world_pos - pc.eye_inv_far.xyz;
    const vec4 clip = d.x * pc.vp_row0 + d.y * pc.vp_row1 + d.z * pc.vp_row2 + pc.vp_row3;
    out_linear_depth = clip.w;
    gl_Position = clip;
}
