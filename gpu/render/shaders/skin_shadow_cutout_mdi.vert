// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2C): GPU-Driven Skinned Cutout Shadow MDI Vertex Shader.
// Pulls already-skinned world-space `pos` from `curr_skinned_vb` (`Set 0, binding 0`) and `uv0`
// directly via BDA from `src_vb0_bda` / `src_vb1_bda` using `GpuSkinShadowCutoutDrawDesc`
// (`Set 0, binding 1`, 48 B), preserving `GpuSkinnedVertex` strictly at 32 B.
//
// Descriptor Set Contract (strictly 0 -> 1 -> 2, Vulkan §14.2.2):
//   - Set 0: binding 0 = curr_skinned_vb (SSBO), binding 1 = draw_descs (SSBO)
//   - Set 1: Reserved empty layout (Character MV 16 B UBO compatibility)
//   - Set 2: BindlessRegistry (used in fragment stage)
//
// Draw call convention: `vkCmdDrawIndexed(idx_cnt, 1, first_idx, vertexOffset=0, firstInstance=cutout_desc_idx)`
// so `gl_VertexIndex` indexes source VB0/VB1 directly while `dd.skinned_vtx_off + gl_VertexIndex`
// addresses `curr_verts[]`.
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_ARB_shader_draw_parameters : require

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer UintPtr {
    uint v;
};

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

struct GpuSkinShadowCutoutDrawDesc {
    uint64_t src_vb0_bda;
    uint64_t src_vb1_bda;
    uint skinned_vtx_off;
    uint bindless_mat_id;
    uint vfmt_meta;         // PackGpuSkinGbufVfmtMeta
    uint vb_strides_packed; // low16=vb0_stride, high16=vb1_stride
    uint draw_flags;
    uint pad0;
    uint pad1;
    uint pad2;
};

layout(set = 0, binding = 0, std430) readonly buffer CurrSkinnedVbBuf {
    GpuSkinnedVertex curr_verts[];
};

layout(set = 0, binding = 1, std430) readonly buffer SkinShadowCutoutDrawDescBuf {
    GpuSkinShadowCutoutDrawDesc draw_descs[];
};

layout(push_constant) uniform SkinShadowMdiPush {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_inv_far; // xyz = eye/light world position (0 for ortho CSM), w = 1.0 / farZ
} pc;

layout(location = 0) out vec2 out_uv0;
layout(location = 1) out float out_linear_depth;
layout(location = 2) flat out uint out_mat_id;

vec2 unpack_s16x2_uv(uint w) {
    const int sx = bitfieldExtract(int(w), 0, 16);
    const int sy = bitfieldExtract(int(w), 16, 16);
    return vec2(float(sx), float(sy)) * 0.00048828125;
}

void main() {
    const uint draw_idx = uint(gl_BaseInstanceARB);
    const GpuSkinShadowCutoutDrawDesc dd = draw_descs[draw_idx];

    const uint local_vtx = uint(gl_VertexIndex);
    const GpuSkinnedVertex cv = curr_verts[dd.skinned_vtx_off + local_vtx];

    const uint stride0 = dd.vb_strides_packed & 0xFFFFu;
    const uint stride1 = dd.vb_strides_packed >> 16u;
    const uint uv_off = dd.vfmt_meta & 0xFFu;
    const uint vflags = (dd.vfmt_meta >> 16u) & 0xFFu;
    const bool has_uv = (vflags & 1u) != 0u;
    const bool uv_stream1 = (vflags & 4u) != 0u;

    vec2 uv0 = vec2(0.0);
    if (has_uv && uv_off != 0xFFu) {
        const uint64_t uv_base = uv_stream1 ? dd.src_vb1_bda : dd.src_vb0_bda;
        const uint uv_stride = uv_stream1 ? stride1 : stride0;
        if (uv_base != 0ul && uv_stride != 0u) {
            const uint64_t uv_addr =
                uv_base + uint64_t(local_vtx) * uint64_t(uv_stride) + uint64_t(uv_off);
            uv0 = unpack_s16x2_uv(UintPtr(uv_addr).v);
        }
    }

    const vec3 cur_world = vec3(cv.pos_x, cv.pos_y, cv.pos_z);
    const vec3 d = cur_world - pc.eye_inv_far.xyz;
    const vec4 clip = d.x * pc.vp_row0 + d.y * pc.vp_row1 + d.z * pc.vp_row2 + pc.vp_row3;

    out_uv0 = uv0;
    out_linear_depth = clip.w;
    out_mat_id = dd.bindless_mat_id;
    gl_Position = clip;
}
