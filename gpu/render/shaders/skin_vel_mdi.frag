// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2D): 720p Skinned Motion Blur / Object-Velocity Pass MDI Fragment Shader.
// Exact 1:1 math parity with `ps_749e4f9e.frag` and `ps_b25e4fae.frag` (D4 M2-8 solid silhouette,
// zero texture fetches, zero alpha-discard, exact per-frame quantized `obj_fps_scale`).
#version 460

layout(set = 0, binding = 3, std140) uniform SkinVelFrameUbo {
    vec4 cur_vp_row0;
    vec4 cur_vp_row1;
    vec4 cur_vp_row2;
    vec4 cur_vp_row3;
    vec4 prev_vp_row0;
    vec4 prev_vp_row1;
    vec4 prev_vp_row2;
    vec4 prev_vp_row3;
    vec4 cur_eye_pad;    // xyz = cur_eye, w = 0
    vec4 prev_eye_valid; // xyz = prev_eye, w = prev_cam_valid (1.0 / 0.0)
    vec4 vel_params;     // xy = enc_scale, z = obj_fps_scale, w = 0
} frame_ubo;

layout(location = 0) in vec3 in_cur_xyw;
layout(location = 1) in vec3 in_prev_xyw;

layout(location = 0) out vec4 frag_color0;

void main() {
    const vec2 enc_scale = frame_ubo.vel_params.xy;
    const float obj_fps_scale = frame_ubo.vel_params.z;

    const vec2 cur_ndc = (in_cur_xyw.z > 1e-5) ? (in_cur_xyw.xy / in_cur_xyw.z) : vec2(0.0);
    const vec2 prev_ndc = (in_prev_xyw.z > 1e-5) ? (in_prev_xyw.xy / in_prev_xyw.z) : cur_ndc;
    const vec2 vel =
        clamp((enc_scale * (cur_ndc - prev_ndc) * obj_fps_scale) * 0.5 + 0.5, 0.0, 1.0);
    const float depth_norm = in_cur_xyw.z / (10.0 + in_cur_xyw.z);

    frag_color0 = vec4(vel, depth_norm, 1.0);
}
