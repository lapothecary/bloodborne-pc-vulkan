// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer MDI Opaque Depth Pre-Pass Vertex Shader.
// Ultra-minimal position-only BDA vertex puller (`0` UV/normal/tangent/color/entity_cold loads,
// null fragment shader) with `invariant gl_Position` matching `gbuf_mdi.vert` bit-for-bit so the
// subsequent 6/7-MRT color pass executes opaque buckets with `depthCompareOp = eEqual` and
// `depthWriteEnable = VK_FALSE` (eliminating 1440p fragment overdraw across unordered MDI buckets).
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_ARB_shader_draw_parameters : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer Vec3Ptr {
    vec3 v;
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

layout(set = 0, binding = 0, scalar) readonly buffer MeshesHotBuf {
    GpuStaticMeshHot meshes_hot[];
};

layout(set = 0, binding = 2, scalar) readonly buffer InstancesBuf {
    GpuStaticInstance instances[];
};

layout(set = 0, binding = 3, scalar) readonly buffer VisibleInstIdsBuf {
    uint visible_inst_ids[];
};

layout(set = 0, binding = 5, std140) uniform GbufMdiFrameUbo {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_xyz_pad;
    vec4 gparam_lm;
    vec4 default_lm_tint_spec;
    vec4 screen_size_pad;
} frame_ubo;

invariant gl_Position;

void main() {
    const uint raw_bi = uint(gl_BaseInstanceARB);
    const uint bi = subgroupAllEqual(raw_bi) ? subgroupBroadcastFirst(raw_bi) : raw_bi;
    const uint vis_word = visible_inst_ids[bi];
    const uint inst_id = vis_word & 0x00FFFFFFu;
    const uint mesh_id = instances[inst_id].mesh_id;
    const uint64_t vb_bda = meshes_hot[mesh_id].vb_bda;
    const uint vb_stride_pos_offset = meshes_hot[mesh_id].vb_stride_pos_offset;

    const uint vb_stride = vb_stride_pos_offset & 0xFFFFu;
    if (vb_bda == 0ul || vb_stride == 0u) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
    const uint pos_off = vb_stride_pos_offset >> 16u;
    const uint64_t vbase = vb_bda + uint64_t(uint(gl_VertexIndex)) * uint64_t(vb_stride);

    // 1. Position (DXGI_FORMAT_R32G32B32_FLOAT = 6)
    const vec3 pos_in = Vec3Ptr(vbase + uint64_t(pos_off)).v;

    // 2. World transform (bit-exact fma order matching gbuf_mdi.vert)
    const vec4 m0 = instances[inst_id].world_row0;
    const vec4 m1 = instances[inst_id].world_row1;
    const vec4 m2 = instances[inst_id].world_row2;

    const float wx = fma(pos_in.x, m0.x, fma(pos_in.y, m0.y, fma(pos_in.z, m0.z, m0.w)));
    const float wy = fma(pos_in.x, m1.x, fma(pos_in.y, m1.y, fma(pos_in.z, m1.z, m1.w)));
    const float wz = fma(pos_in.x, m2.x, fma(pos_in.y, m2.y, fma(pos_in.z, m2.z, m2.w)));

    // 3. Camera-relative ViewProj (bit-exact fma order matching gbuf_mdi.vert)
    const float rx = wx - frame_ubo.eye_xyz_pad.x;
    const float ry = wy - frame_ubo.eye_xyz_pad.y;
    const float rz = wz - frame_ubo.eye_xyz_pad.z;

    const float cx = fma(rx, frame_ubo.vp_row0.x,
                         fma(ry, frame_ubo.vp_row0.y, fma(rz, frame_ubo.vp_row0.z, frame_ubo.vp_row0.w)));
    const float cy = fma(rx, frame_ubo.vp_row1.x,
                         fma(ry, frame_ubo.vp_row1.y, fma(rz, frame_ubo.vp_row1.z, frame_ubo.vp_row1.w)));
    const float cz = fma(rx, frame_ubo.vp_row2.x,
                         fma(ry, frame_ubo.vp_row2.y, fma(rz, frame_ubo.vp_row2.z, frame_ubo.vp_row2.w)));
    const float cw = fma(rx, frame_ubo.vp_row3.x,
                         fma(ry, frame_ubo.vp_row3.y, fma(rz, frame_ubo.vp_row3.z, frame_ubo.vp_row3.w)));

    gl_Position = vec4(cx, cy, cz, cw);
}
