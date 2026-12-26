// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2D): 720p Skinned Motion Blur / Object-Velocity Pass MDI Vertex Shader
// (`Pass 0x2e` / `subPass=0x2f`, replacing legacy `vs 855f61b6` -> `ps_749e4f9e` / `ps_b25e4fae`).
//
// Pulls world-space current & previous positions directly from `VkGpuSkinningPass`'s existing
// `curr_skinned_vb` and `prev_skinned_vb` (ZERO redundant bone skinning, ZERO BDA vertex pulls,
// ZERO textures, ZERO Set 1 / Set 2 descriptors).
#version 460
#extension GL_ARB_shader_draw_parameters : require

struct GpuSkinnedVertex {
    float pos_x;
    float pos_y;
    float pos_z;
    uint meta;
    uint nrm_xy;
    uint nrm_z_tan_x;
    uint tan_yz;
    uint reserved;
};

struct GpuSkinVelDrawDesc {
    uint skinned_vtx_off;
    uint draw_flags; // bit 0 = prev_valid
    uint pad0;
    uint pad1;
};

layout(set = 0, binding = 0, std430) readonly buffer CurrSkinnedVbBuf {
    GpuSkinnedVertex curr_verts[];
};

layout(set = 0, binding = 1, std430) readonly buffer PrevSkinnedVbBuf {
    GpuSkinnedVertex prev_verts[];
};

layout(set = 0, binding = 2, std430) readonly buffer SkinVelDrawDescBuf {
    GpuSkinVelDrawDesc draw_descs[];
};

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

layout(location = 0) out vec4 out_cur_clip;
layout(location = 1) out vec4 out_prev_clip;

vec4 project_rel(vec3 rel, vec4 r0, vec4 r1, vec4 r2, vec4 r3) {
    return vec4(
        dot(rel, r0.xyz) + r0.w,
        dot(rel, r1.xyz) + r1.w,
        dot(rel, r2.xyz) + r2.w,
        dot(rel, r3.xyz) + r3.w
    );
}

void main() {
    const uint draw_idx = uint(gl_BaseInstanceARB);
    const GpuSkinVelDrawDesc dd = draw_descs[draw_idx];

    const uint skinned_idx = dd.skinned_vtx_off + uint(gl_VertexIndex);
    const GpuSkinnedVertex cv = curr_verts[skinned_idx];

    const vec3 cur_world = vec3(cv.pos_x, cv.pos_y, cv.pos_z);
    const vec3 cur_rel = cur_world - frame_ubo.cur_eye_pad.xyz;
    const vec4 cur_clip = project_rel(cur_rel, frame_ubo.cur_vp_row0, frame_ubo.cur_vp_row1,
                                      frame_ubo.cur_vp_row2, frame_ubo.cur_vp_row3);

    vec4 prev_clip = cur_clip;
    if ((dd.draw_flags & 1u) != 0u && frame_ubo.prev_eye_valid.w > 0.5) {
        const GpuSkinnedVertex pv = prev_verts[skinned_idx];
        const vec3 prev_world = vec3(pv.pos_x, pv.pos_y, pv.pos_z);
        const vec3 prev_rel = prev_world - frame_ubo.prev_eye_valid.xyz;
        const vec4 cand_prev = project_rel(prev_rel, frame_ubo.prev_vp_row0, frame_ubo.prev_vp_row1,
                                           frame_ubo.prev_vp_row2, frame_ubo.prev_vp_row3);
        if (cand_prev.w > 1e-5) {
            prev_clip = cand_prev;
        }
    }

    out_cur_clip = cur_clip;
    out_prev_clip = prev_clip;
    gl_Position = cur_clip;
}
