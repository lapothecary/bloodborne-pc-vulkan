// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2D + Wave 3): 720p Skinned Motion Blur / Object-Velocity Pass MDI VS
// (`Pass 0x2e` / `subPass=0x2f`, replacing legacy `vs 855f61b6` -> `ps_749e4f9e` / `ps_b25e4fae`).
//
// Uses fixed-function hardware Vertex Input (`R32G32B32_SFLOAT` at offset 0, stride 32 B on
// `curr_skinned_vb` & `prev_skinned_vb` = 24 B/vtx instead of 64 B SSBO loads), zero SSBOs,
// zero per-frame descriptor updates, and compact 6-float `xyw` interpolators.
#version 460
#extension GL_ARB_shader_draw_parameters : require

layout(location = 0) in vec3 in_cur_pos;
layout(location = 1) in vec3 in_prev_pos;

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

layout(location = 0) out vec3 out_cur_xyw;
layout(location = 1) out vec3 out_prev_xyw;

vec4 project_rel(vec3 rel, vec4 r0, vec4 r1, vec4 r2, vec4 r3) {
    return vec4(
        dot(rel, r0.xyz) + r0.w,
        dot(rel, r1.xyz) + r1.w,
        dot(rel, r2.xyz) + r2.w,
        dot(rel, r3.xyz) + r3.w
    );
}

void main() {
    const vec3 cur_rel = in_cur_pos - frame_ubo.cur_eye_pad.xyz;
    const vec4 cur_clip = project_rel(cur_rel, frame_ubo.cur_vp_row0, frame_ubo.cur_vp_row1,
                                      frame_ubo.cur_vp_row2, frame_ubo.cur_vp_row3);

    vec3 prev_xyw = cur_clip.xyw;
    if ((uint(gl_BaseInstanceARB) & 1u) != 0u && frame_ubo.prev_eye_valid.w > 0.5) {
        const vec3 prev_rel = in_prev_pos - frame_ubo.prev_eye_valid.xyz;
        const float pw = dot(prev_rel, frame_ubo.prev_vp_row3.xyz) + frame_ubo.prev_vp_row3.w;
        if (pw > 1e-5) {
            const float px = dot(prev_rel, frame_ubo.prev_vp_row0.xyz) + frame_ubo.prev_vp_row0.w;
            const float py = dot(prev_rel, frame_ubo.prev_vp_row1.xyz) + frame_ubo.prev_vp_row1.w;
            prev_xyw = vec3(px, py, pw);
        }
    }

    out_cur_xyw = cur_clip.xyw;
    out_prev_xyw = prev_xyw;
    gl_Position = cur_clip;
}
