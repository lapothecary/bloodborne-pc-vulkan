// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer MDI Vertex Shader.
// Pulls vertices directly from `DirectImmutableBuf` via BDA (`0 B` extra VB VRAM), matching
// `vs_9da6aacb_gbuf.vert` (1L / Cutout1L), `vs_7620368b_gbuf_uv2.vert` (2LAlb DirtMask), and
// `vs_c829ee58` (2LFull MulMaskDOL) 1:1.
//
// Descriptor Set Contract (strictly preserved across Tier 2 and Stage 2 RT):
//   - Set 0: VkGbufMdiPass push descriptors (MeshesHot, MeshesCold, Instances, VisibleInstIds,
//            EntityGbufCold, GbufMdiFrameUbo).
//   - Set 1: Reserved empty layout for Character Motion Vectors 16 B UBO (untouched).
//   - Set 2: BindlessRegistry (used in fragment stage).
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_ARB_shader_draw_parameters : require

// kVertexMode: 0 = 1L / Cutout1L, 1 = 2LAlb (DirtMask), 2 = 2LFull (MulMaskDOL + Tan1 + 4 UV pairs)
layout(constant_id = 0) const uint kVertexMode = 0u;

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer Vec3Ptr {
    vec3 v;
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer UintPtr {
    uint v;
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

struct GpuStaticMeshCold {
    uint64_t ib_bda;
    uint64_t vb2_bda;
    uint max_vertex;
    uint vb2_stride_nrm_off;   // low16 = vb2_stride, high16 = normal_offset
    uint tan_uv0_off;          // low16 = tangent_offset, high16 = uv0_offset
    uint uv1_fmts;             // low16 = uv1_offset, bits 16..23 = normal_fmt, bits 24..31 = uv_fmt
    uint pso_bucket_id;
    uint material_id;
    uint blas_id;
    uint ib_first_idx_orig;
    uint flver_mat_flags;
    uint chunk_gen;
    uint reserved_lo;          // bits 0..7 = color_offset (0xFF=absent), bits 8..23 = tan1_offset, bits 24..31 = mat_flags_extra
    uint reserved_hi;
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

struct GpuStaticEntityGbufCold {
    vec4 lm_uv_scale_off;      // +0x00: (sx, sy, ox, oy)
    vec4 lm_tint_amb;          // +0x10: xyz = DOL tint, w = amb_w (RT5.w)
    uint dol_slots_packed;     // +0x20: low16 = dol1_slot, high16 = dol2_slot (0xFFFF = use material)
    uint mat_id_u8;            // +0x24: G-Buffer RT3.w lighting/probe ID [0..255]
    float inst_alpha;          // +0x28: item_env+0xec per-instance alpha
    uint flags;                // +0x2c: bit0=has_dol1, bit1=has_dol2, bit2=has_tint, bit3=valid
};

layout(set = 0, binding = 0, scalar) readonly buffer MeshesHotBuf {
    GpuStaticMeshHot meshes_hot[];
};

layout(set = 0, binding = 1, scalar) readonly buffer MeshesColdBuf {
    GpuStaticMeshCold meshes_cold[];
};

layout(set = 0, binding = 2, scalar) readonly buffer InstancesBuf {
    GpuStaticInstance instances[];
};

layout(set = 0, binding = 3, scalar) readonly buffer VisibleInstIdsBuf {
    uint visible_inst_ids[];
};

layout(set = 0, binding = 4, scalar) readonly buffer EntityGbufColdBuf {
    GpuStaticEntityGbufCold entity_cold[];
};

layout(set = 0, binding = 5, std140) uniform GbufMdiFrameUbo {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 inv_proj_row0;
    vec4 inv_proj_row1;
    vec4 inv_proj_row2;
    vec4 inv_proj_row3;
    vec4 eye_xyz_pad;
    vec4 gparam_lm;
    vec4 default_lm_tint_spec;
    vec4 screen_size_pad;
} frame_ubo;

layout(location = 0) out vec3 out_normal;
layout(location = 1) out vec4 out_tangent;
layout(location = 2) out vec4 out_color;
layout(location = 3) out vec4 out_uv0_lm;
layout(location = 4) out vec3 out_cam_rel;
layout(location = 5) out vec2 out_uv_mask;
layout(location = 6) flat out uvec2 out_mat_ent;
layout(location = 7) out vec4 out_tangent1;
layout(location = 8) out vec2 out_uv1;

invariant gl_Position;

vec4 unpack_u8x4(uint w) {
    return vec4(
        float(w & 0xFFu),
        float((w >> 8u) & 0xFFu),
        float((w >> 16u) & 0xFFu),
        float((w >> 24u) & 0xFFu));
}

vec2 unpack_s16x2_uv(uint w) {
    const int sx = bitfieldExtract(int(w), 0, 16);
    const int sy = bitfieldExtract(int(w), 16, 16);
    return vec2(float(sx), float(sy)) * 0.00048828125;
}

void main() {
    const uint vis_word = visible_inst_ids[uint(gl_BaseInstanceARB)];
    const uint inst_id = vis_word & 0x00FFFFFFu;
    const uint live_mid = vis_word >> 24u;
    const GpuStaticInstance inst = instances[inst_id];
    const uint mesh_id = inst.mesh_id;
    const uint entity_slot = inst.entity_slot;

    const GpuStaticMeshHot mh = meshes_hot[mesh_id];
    const GpuStaticMeshCold mc = meshes_cold[mesh_id];
    const GpuStaticEntityGbufCold ec = entity_cold[entity_slot];
    const uint resolved_mat_id = (live_mid != 0xFFu) ? live_mid : (ec.mat_id_u8 & 0xFFu);

    const uint vb_stride = mh.vb_stride_pos_offset & 0xFFFFu;
    const uint pos_off = mh.vb_stride_pos_offset >> 16u;
    const uint nrm_off = mc.vb2_stride_nrm_off >> 16u;
    const uint tan_off = mc.tan_uv0_off & 0xFFFFu;
    const uint uv0_off = mc.tan_uv0_off >> 16u;
    const uint uv1_off = mc.uv1_fmts & 0xFFFFu;
    const uint uv0_fmt = mc.uv1_fmts >> 24u;
    const uint col_off = mc.reserved_lo & 0xFFu;

    const uint64_t vbase = mh.vb_bda + uint64_t(uint(gl_VertexIndex)) * uint64_t(vb_stride);

    // 1. Position (DXGI_FORMAT_R32G32B32_FLOAT = 6)
    const vec3 pos_in = Vec3Ptr(vbase + uint64_t(pos_off)).v;

    // 2. Normal & Tangent (DXGI_FORMAT_R8G8B8A8_UINT = 30 -> (u8 - 127.0) / 127.0)
    const vec4 nrm_u = unpack_u8x4(UintPtr(vbase + uint64_t(nrm_off)).v);
    const vec3 n_in = (nrm_u.xyz - 127.0) * 0.00787401572;

    vec4 t_in = vec4(1.0, 0.0, 0.0, 1.0);
    if (tan_off != 0xFFFFu) {
        const vec4 tan_u = unpack_u8x4(UintPtr(vbase + uint64_t(tan_off)).v);
        t_in = (tan_u - 127.0) * 0.00787401572;
    }

    // 3. Vertex Color (DXGI_FORMAT_R8G8B8A8_UNORM = 28 -> u8 / 255.0)
    vec4 col_in = vec4(1.0);
    if (col_off != 0xFFu) {
        col_in = unpack_u8x4(UintPtr(vbase + uint64_t(col_off)).v) * (1.0 / 255.0);
    }

    // 4. UV unpacking:
    //    - Mode 0/1 (1L, Cutout1L, 2LAlb): uv0_off (fmt=14) = {uv0.xy, uv_lm.xy} (or fmt=38 uv0 only);
    //      uv1_off (mode 1) = {uv_mask.xy}.
    //    - Mode 2 (2LFull MulMaskDOL, sealed from `vs_c829ee58`):
    //      uv0_off (fmt=14, 8 B) = {uv0.xy, uv1.xy}; uv1_off (fmt=14, 8 B) = {uv_lm.xy, uv_mask.xy}.
    const vec2 uv0 = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv0_off)).v);
    vec2 uv_lm_raw = vec2(0.0);
    vec2 uv_mask = uv0;
    vec2 uv1 = uv0;
    vec4 t1_in = vec4(1.0, 0.0, 0.0, 1.0);
    if (kVertexMode == 2u) {
        uv1 = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv0_off + 4u)).v);
        if (uv1_off != 0xFFFFu) {
            uv_lm_raw = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv1_off)).v);
            uv_mask = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv1_off + 4u)).v);
        }
        const uint tan1_off = (mc.reserved_lo >> 8u) & 0xFFFFu;
        if (tan1_off != 0xFFFFu) {
            const vec4 tan1_u = unpack_u8x4(UintPtr(vbase + uint64_t(tan1_off)).v);
            t1_in = (tan1_u - 127.0) * 0.00787401572;
        }
    } else {
        if (uv0_fmt == 14u) {
            uv_lm_raw = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv0_off + 4u)).v);
        }
        if (kVertexMode == 1u && uv1_off != 0xFFFFu) {
            uv_mask = unpack_s16x2_uv(UintPtr(vbase + uint64_t(uv1_off)).v);
        }
    }
    const vec2 uv_lm = fma(uv_lm_raw, ec.lm_uv_scale_off.xy, ec.lm_uv_scale_off.zw);

    // 5. World transform (row-major 3x4)
    const vec4 m0 = inst.world_row0;
    const vec4 m1 = inst.world_row1;
    const vec4 m2 = inst.world_row2;

    const float wx = fma(pos_in.x, m0.x, fma(pos_in.y, m0.y, fma(pos_in.z, m0.z, m0.w)));
    const float wy = fma(pos_in.x, m1.x, fma(pos_in.y, m1.y, fma(pos_in.z, m1.z, m1.w)));
    const float wz = fma(pos_in.x, m2.x, fma(pos_in.y, m2.y, fma(pos_in.z, m2.z, m2.w)));

    const vec3 n_world = vec3(
        fma(n_in.x, m0.x, fma(n_in.y, m0.y, n_in.z * m0.z)),
        fma(n_in.x, m1.x, fma(n_in.y, m1.y, n_in.z * m1.z)),
        fma(n_in.x, m2.x, fma(n_in.y, m2.y, n_in.z * m2.z)));

    const vec3 t_world = vec3(
        fma(t_in.x, m0.x, fma(t_in.y, m0.y, t_in.z * m0.z)),
        fma(t_in.x, m1.x, fma(t_in.y, m1.y, t_in.z * m1.z)),
        fma(t_in.x, m2.x, fma(t_in.y, m2.y, t_in.z * m2.z)));

    vec4 t1_world = vec4(1.0, 0.0, 0.0, 1.0);
    if (kVertexMode == 2u) {
        t1_world = vec4(
            fma(t1_in.x, m0.x, fma(t1_in.y, m0.y, t1_in.z * m0.z)),
            fma(t1_in.x, m1.x, fma(t1_in.y, m1.y, t1_in.z * m1.z)),
            fma(t1_in.x, m2.x, fma(t1_in.y, m2.y, t1_in.z * m2.z)),
            t1_in.w);
    }

    // 6. Camera-relative ViewProj (exact parity with vs_9da6aacb_gbuf.vert:74-83, incl. TAA jitter)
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

    const vec4 clip_pos = vec4(cx, cy, cz, cw);

    out_normal = n_world;
    out_tangent = vec4(t_world, t_in.w);
    out_color = col_in;
    out_uv0_lm = vec4(uv0, uv_lm);
    out_cam_rel = vec3(rx, ry, rz);
    out_uv_mask = uv_mask;
    out_mat_ent = uvec2(mc.material_id, (entity_slot & 0xFFFFu) | ((resolved_mat_id & 0xFFu) << 16u));
    out_tangent1 = t1_world;
    out_uv1 = uv1;
    gl_Position = clip_pos;
}
