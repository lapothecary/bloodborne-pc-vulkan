// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2B-2): GPU-Driven Skinned G-Buffer MDI Vertex Shader.
// Pulls skinned world-space `pos/nrm/tan` from `curr_skinned_vb`, previous-frame world `pos` from
// `prev_skinned_vb` (for deterministic per-vertex Character Motion Vectors in RT7 `0xBF`, zero
// occurrence collisions), and `uv0/uv1/color` directly via BDA from `src_vb0_bda` / `src_vb1_bda`
// (`0 B` added to 32 B `GpuSkinnedVertex`).
//
// Descriptor Set Contract (strictly preserved across Tier 2 and Stage 2 RT):
//   - Set 0: VkGpuSkinningPass per-frame ring descriptor set (curr/prev skinned VBs, draw descs,
//            entity CBs, frame UBO, env/paint sampler, env_cubes[32], paint_texs[64]).
//   - Set 1: Reserved empty layout for legacy Character Motion Vectors 16 B UBO (untouched).
//   - Set 2: BindlessRegistry (used in fragment stage).
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_ARB_shader_draw_parameters : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer UintPtr {
    uint v;
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer Uvec2Ptr {
    uvec2 v;
};

struct GpuSkinnedVertex {
    float pos_x;
    float pos_y;
    float pos_z;
    uint meta;        // bit 0 = has_tangent, bit 1 = bitangent_sign_neg (< 0)
    uint nrm_xy;      // packSnorm2x16(nrm.xy)
    uint nrm_z_tan_x; // packSnorm2x16(vec2(nrm.z, tan.x))
    uint tan_yz;      // packSnorm2x16(tan.yz)
    uint reserved;
};

struct GpuSkinGbufDrawDesc {
    uint64_t src_vb0_bda;
    uint64_t src_vb1_bda;
    uint skinned_vtx_off;
    uint entity_cb_idx;
    uint bindless_mat_id;
    uint vfmt_meta;         // PackGpuSkinGbufVfmtMeta
    uint draw_flags;        // b0=prev_valid b1=cull_none b2=cutout b3=blood [8:15]=st_ref [16:23]=mat_id
    uint index_count;
    uint first_index;
    int base_vertex;
    uint vb_strides_packed; // low16=vb0_stride, high16=vb1_stride
    uint env_cube_pair;     // low16=env0_idx, high16=env1_idx
    uint paint_tex_pair;    // low16=paint_alb_slot, high16=paint_spec_slot
    float blood_amount;     // evalCb[24] (g_BloodAmount)
};

layout(set = 0, binding = 0, std430) readonly buffer CurrSkinnedVbBuf {
    GpuSkinnedVertex curr_verts[];
};

layout(set = 0, binding = 1, std430) readonly buffer PrevSkinnedVbBuf {
    GpuSkinnedVertex prev_verts[];
};

layout(set = 0, binding = 2, std430) readonly buffer SkinGbufDrawDescBuf {
    GpuSkinGbufDrawDesc draw_descs[];
};

layout(set = 0, binding = 4, std140) uniform SkinGbufFrameUbo {
    vec4 cur_vp_row0;
    vec4 cur_vp_row1;
    vec4 cur_vp_row2;
    vec4 cur_vp_row3;
    vec4 prev_vp_row0;
    vec4 prev_vp_row1;
    vec4 prev_vp_row2;
    vec4 prev_vp_row3;
    vec4 cur_eye_spec;     // xyz = cur_eye, w = global_spec_scale (PS CB9 dw 12)
    vec4 prev_eye_valid;   // xyz = prev_eye, w = prev_cam_valid (1.0 / 0.0)
    vec4 screen_lod_mv;    // x = xscale (+w*0.5), y = yscale (-h*0.5), z = exp2(SceneMipBias), w = 0
} frame_ubo;

layout(location = 0) out vec3 out_normal;
layout(location = 1) out vec4 out_tangent;
layout(location = 2) out vec4 out_color;
layout(location = 3) out vec4 out_uv0_uv1;
layout(location = 4) out vec3 out_cam_rel;
layout(location = 5) flat out uint out_draw_idx;
#if defined(WRITE_OBJ_MOTION) && (WRITE_OBJ_MOTION != 0)
layout(location = 6) out vec4 out_cur_clip;
layout(location = 7) out vec4 out_prev_clip;
#endif

vec2 unpack_s16x2_uv(uint w) {
    const int sx = bitfieldExtract(int(w), 0, 16);
    const int sy = bitfieldExtract(int(w), 16, 16);
    return vec2(float(sx), float(sy)) * 0.00048828125;
}

vec4 project_rel(vec3 rel, vec4 r0, vec4 r1, vec4 r2, vec4 r3) {
    return vec4(
        dot(rel, r0.xyz) + r0.w,
        dot(rel, r1.xyz) + r1.w,
        dot(rel, r2.xyz) + r2.w,
        dot(rel, r3.xyz) + r3.w
    );
}

void main() {
    const uint raw_di = uint(gl_BaseInstanceARB);
    const uint draw_idx = subgroupAllEqual(raw_di) ? subgroupBroadcastFirst(raw_di) : raw_di;
    const uint skinned_vtx_off = draw_descs[draw_idx].skinned_vtx_off;
    const uint vb_strides_packed = draw_descs[draw_idx].vb_strides_packed;
    const uint vfmt_meta = draw_descs[draw_idx].vfmt_meta;

    const uint local_vtx = uint(gl_VertexIndex);
    const uint skinned_idx = skinned_vtx_off + local_vtx;
    const GpuSkinnedVertex cv = curr_verts[skinned_idx];

    const vec3 cur_world = vec3(cv.pos_x, cv.pos_y, cv.pos_z);
    const vec3 cur_rel = cur_world - frame_ubo.cur_eye_spec.xyz;
    const vec4 cur_clip = project_rel(cur_rel, frame_ubo.cur_vp_row0, frame_ubo.cur_vp_row1,
                                      frame_ubo.cur_vp_row2, frame_ubo.cur_vp_row3);

    const vec2 nxy = unpackSnorm2x16(cv.nrm_xy);
    const vec2 nztx = unpackSnorm2x16(cv.nrm_z_tan_x);
    const vec2 tyz = unpackSnorm2x16(cv.tan_yz);
    const vec3 n_world = vec3(nxy.x, nxy.y, nztx.x);
    const float t_sign = ((cv.meta & 2u) != 0u) ? -1.0 : 1.0;
    const vec4 t_world = ((cv.meta & 1u) != 0u) ? vec4(nztx.y, tyz.x, tyz.y, t_sign)
                                                : vec4(1.0, 0.0, 0.0, 1.0);

    const uint stride0 = vb_strides_packed & 0xFFFFu;
    const uint stride1 = vb_strides_packed >> 16u;
    const uint uv_off = vfmt_meta & 0xFFu;
    const uint col_off = (vfmt_meta >> 8u) & 0xFFu;
    const uint vflags = (vfmt_meta >> 16u) & 0xFFu;
    const bool has_uv = (vflags & 1u) != 0u;
    const bool uv_is_pair = (vflags & 2u) != 0u;
    const bool uv_stream1 = (vflags & 4u) != 0u;
    const bool has_color = (vflags & 8u) != 0u;
    const bool color_stream1 = (vflags & 16u) != 0u;

    vec2 uv0 = vec2(0.0);
    vec2 uv1 = vec2(0.0);
    if (has_uv && uv_off != 0xFFu) {
        const uint64_t uv_base =
            uv_stream1 ? draw_descs[draw_idx].src_vb1_bda : draw_descs[draw_idx].src_vb0_bda;
        const uint uv_stride = uv_stream1 ? stride1 : stride0;
        if (uv_base != 0ul && uv_stride != 0u) {
            const uint64_t uv_addr =
                uv_base + uint64_t(local_vtx) * uint64_t(uv_stride) + uint64_t(uv_off);
            if (uv_is_pair) {
                const uvec2 uvp = Uvec2Ptr(uv_addr).v;
                uv0 = unpack_s16x2_uv(uvp.x);
                uv1 = unpack_s16x2_uv(uvp.y);
            } else {
                uv0 = unpack_s16x2_uv(UintPtr(uv_addr).v);
            }
        }
    }

    vec4 vert_col = vec4(1.0);
    if (has_color && col_off != 0xFFu) {
        const uint64_t col_base =
            color_stream1 ? draw_descs[draw_idx].src_vb1_bda : draw_descs[draw_idx].src_vb0_bda;
        const uint col_stride = color_stream1 ? stride1 : stride0;
        if (col_base != 0ul && col_stride != 0u) {
            const uint64_t col_addr =
                col_base + uint64_t(local_vtx) * uint64_t(col_stride) + uint64_t(col_off);
            vert_col = unpackUnorm4x8(UintPtr(col_addr).v);
        }
    }

    out_normal = n_world;
    out_tangent = t_world;
    out_color = vert_col;
    out_uv0_uv1 = vec4(uv0, uv1);
    out_cam_rel = cur_rel;
    out_draw_idx = draw_idx;

#if defined(WRITE_OBJ_MOTION) && (WRITE_OBJ_MOTION != 0)
    out_cur_clip = cur_clip;
    if ((draw_descs[draw_idx].draw_flags & 1u) != 0u && frame_ubo.prev_eye_valid.w > 0.5) {
        const GpuSkinnedVertex pv = prev_verts[skinned_idx];
        const vec3 prev_world = vec3(pv.pos_x, pv.pos_y, pv.pos_z);
        const vec3 prev_rel = prev_world - frame_ubo.prev_eye_valid.xyz;
        out_prev_clip = project_rel(prev_rel, frame_ubo.prev_vp_row0, frame_ubo.prev_vp_row1,
                                    frame_ubo.prev_vp_row2, frame_ubo.prev_vp_row3);
    } else {
        out_prev_clip = vec4(0.0);
    }
#endif

    gl_Position = cur_clip;
}
