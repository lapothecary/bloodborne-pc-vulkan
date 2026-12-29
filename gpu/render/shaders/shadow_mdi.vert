// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 1 Shadow MDI Vertex Shader (Zero extra VB VRAM via BDA vertex pulling).
// Uses exact camera-relative world subtraction before ViewProj multiply to preserve float32
// precision on far-origin maps (e.g. Fishing Hamlet, Nightmare Frontier).
#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_ARB_shader_draw_parameters : require

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer VertexPosPtr {
    vec3 pos;
};

struct GpuStaticMeshHot {
    uint64_t vb_bda;
    uint mega_ib_first_idx;
    uint index_count;
    int vertex_offset;
    uint vb_stride_pos_offset; // low16 = vb_stride, high16 = pos_offset
    uint flags_lod_bucket;
    uint chunk_gen;
    vec4 local_sphere;
    uint submesh_idx;
    uint model_uid;
    uint reserved0;
    uint reserved1;
};

struct GpuStaticInstance {
    vec4 world_row0;
    vec4 world_row1;
    vec4 world_row2;
    vec4 sphere_xyz_r;
    vec3 aabb_min;
    uint mesh_id;
    vec3 aabb_max;
    uint flags;
    uint64_t draw_mask64;
    uint draw_group_slot;
    uint entity_slot;
    uint chunk_gen;
    uint lod_level;
    uint bucket_id;
    uint entity_gen;
};

layout(push_constant) uniform ShadowMdiPush {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_inv_far; // xyz = eye/light world position, w = 1.0 / farZ
} pc;

layout(set = 0, binding = 0, scalar) readonly buffer MeshesHotBuf {
    GpuStaticMeshHot meshes_hot[];
};

layout(set = 0, binding = 1, scalar) readonly buffer InstancesBuf {
    GpuStaticInstance instances[];
};

layout(set = 0, binding = 2, scalar) readonly buffer VisibleInstIdsBuf {
    uint visible_inst_ids[];
};

layout(location = 0) out float out_linear_depth;

void main() {
    const uint inst_id = visible_inst_ids[uint(gl_BaseInstanceARB)];
    const uint mesh_id = instances[inst_id].mesh_id;
    const vec4 r0 = instances[inst_id].world_row0;
    const vec4 r1 = instances[inst_id].world_row1;
    const vec4 r2 = instances[inst_id].world_row2;

    const uint64_t vb_bda = meshes_hot[mesh_id].vb_bda;
    const uint stride_pos = meshes_hot[mesh_id].vb_stride_pos_offset;
    const uint vb_stride = stride_pos & 0xFFFFu;
    if (vb_bda == 0ul || vb_stride == 0u) {
        out_linear_depth = 0.0;
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
    const uint pos_offset = stride_pos >> 16u;
    const uint64_t vaddr =
        vb_bda + uint64_t(uint(gl_VertexIndex)) * uint64_t(vb_stride) + uint64_t(pos_offset);
    const vec3 p = VertexPosPtr(vaddr).pos;

    const vec3 w = vec3(
        fma(r0.x, p.x, fma(r0.y, p.y, fma(r0.z, p.z, r0.w))),
        fma(r1.x, p.x, fma(r1.y, p.y, fma(r1.z, p.z, r1.w))),
        fma(r2.x, p.x, fma(r2.y, p.y, fma(r2.z, p.z, r2.w))));

    const vec3 d = w - pc.eye_inv_far.xyz;
    const vec4 clip = d.x * pc.vp_row0 + d.y * pc.vp_row1 + d.z * pc.vp_row2 + pc.vp_row3;

    out_linear_depth = clip.w;
    gl_Position = clip;
}
