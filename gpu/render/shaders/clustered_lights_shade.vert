// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): Single-Pass Clustered Deferred Lighting — Fullscreen Triangle VS.
// Strictly Set 0 push constants only; supports both Vulkan flipped (`viewport.height < 0`,
// `kShadeFlagYFlip = 1`) and standard positive-height viewports while always passing D3D
// clip-space `v_clip_xy` (`+1` top at `uv.y = 0`, `-1` bottom at `uv.y = 1`) matching `InvProj`.
#version 460
precision highp float;
precision highp int;

layout(push_constant) uniform ShadePushConstants {
    uint tiles_x;
    uint tiles_y;
    uint slices_z;
    uint unsh_light_count;
    uint d0_dword_offset;
    uint flags;
    uint spot_proj_count;
    uint reserved0;
    float z_near;
    float inv_log_far_over_near;
    float jitter_ndc_x;
    float jitter_ndc_y;
} pc;

const uint kShadeFlagYFlip = 1u << 0u;

layout(location = 0) out vec2 v_clip_xy;
layout(location = 1) out vec2 v_uv;

void main() {
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    float clip_x = uv.x * 2.0 - 1.0;
    float clip_y_d3d = 1.0 - uv.y * 2.0;
    float pos_y = ((pc.flags & kShadeFlagYFlip) != 0u) ? clip_y_d3d : -clip_y_d3d;
    v_clip_xy = vec2(clip_x + pc.jitter_ndc_x, clip_y_d3d + pc.jitter_ndc_y);
    v_uv = uv;
    gl_Position = vec4(clip_x, pos_y, 0.0, 1.0);
}
