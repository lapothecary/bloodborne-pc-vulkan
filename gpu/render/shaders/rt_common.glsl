// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Shared Hardware Ray Tracing GLSL Helpers.
//
// Consumed by `rt_bvh_debug.comp` (Stage 2) and reused unchanged across Stage 3A-3D
// (RT Shadows, RT Reflections, RTAO, Hybrid RT-GI).
//
// Invariants:
//   - Strictly 0 `OpImageFetch` (`texelFetch`): all Bindless Set 2 sampling uses normalized
//     `textureLod(sampler2D(...), uv, 0.0)` for 100% proxy-res DLSS/FSR/XeSS & HDR10 safety.
//   - Zero 16-bit storage buffer extension required: `u16` indices are fetched via 4-byte aligned
//     32-bit BDA loads with bit extraction.
//   - Exact 64-byte `RtInstanceMeta` ABI match with `gpu/render/rt_accel_types.h`.
//   - Built-in Estevez / Chiang / Kulla (2019) Shadow Terminator Geometry Offset.

#ifndef BB_RT_COMMON_GLSL
#define BB_RT_COMMON_GLSL

const uint RT_MASK_STATIC_OPAQUE = 0x01u;
const uint RT_MASK_STATIC_CUTOUT = 0x02u;
const uint RT_MASK_SKINNED       = 0x04u;
const uint RT_MASK_DYNAMIC_PROP  = 0x08u;
const uint RT_MASK_PLAYER        = 0x10u;
const uint RT_MASK_ALL           = 0x1Fu;

const uint RT_META_FLAG_INDEX_U32         = 1u << 0;
const uint RT_META_FLAG_SKINNED           = 1u << 1;
const uint RT_META_FLAG_CUTOUT            = 1u << 2;
const uint RT_META_FLAG_CULL_NONE         = 1u << 3;
const uint RT_META_FLAG_HAS_SMOOTH_NORMAL = 1u << 4;
const uint RT_META_FLAG_HAS_UV            = 1u << 5;
const uint RT_META_FLAG_UV_PAIR           = 1u << 6;
const uint RT_META_FLAG_UV_STREAM1        = 1u << 7;
const uint RT_META_FLAG_EMISSIVE          = 1u << 8;

const uint RT_MAT_FLAG_EMISSIVE           = 1u << 14;

const uint RT_NORMAL_FMT_FLVER_U8X4 = 30u;
const uint RT_NORMAL_FMT_SKIN_SN16  = 255u;

// Specialization constant (`constant_id = 7`, 0 = OMM off, 1 = VK_EXT_opacity_micromap active).
// NVIDIA's Vulkan driver disk cache (`GLCache`/`DXCache`) omits the device-level OMM feature bit
// from its compute pipeline cache key; specializing every `rayQueryEXT` trace shader on OMM state
// (via a compile-time-folded `tMin` delta of 0 vs 1e-6 m -> 0 runtime ALU cost) guarantees stale
// pre-OMM SASS entries never silently disable Ada hardware OMM traversal and `BB_RT_OMM=0/1`
// toggles never poison each other's cached pipelines.
layout(constant_id = 7) const uint kRtOmmActive = 0u;

float rt_omm_ray_tmin(float tmin) {
    return (kRtOmmActive != 0u) ? tmin : (tmin + 1e-6);
}

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer RtUintPtr {
    uint v;
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer RtUvec2Ptr {
    uvec2 v;
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer RtVec3Ptr {
    vec3 v;
};

struct RtInstanceMeta {
    uint64_t vb_bda;        // +0x00
    uint64_t ib_bda;        // +0x08
    uint64_t vb2_bda;       // +0x10
    uint index_offset;      // +0x18
    int vertex_offset;      // +0x1c
    uint vb_strides_packed; // +0x20: low16 = vb_stride, high16 = vb2_stride
    uint nrm_uv0_off;       // +0x24: low16 = normal_offset, high16 = uv0_offset
    uint fmts_source;       // +0x28: [7:0]=normal_fmt, [15:8]=uv_fmt, [31:16]=source_kind
    uint material_id;       // +0x2c
    uint flags;             // +0x30
    uint max_vertex;        // +0x34
    uint mask_and_alpha;    // +0x38: [7:0]=mask, [31:16]=inst_alpha_unorm16
    uint reserved;          // +0x3c
};

struct RtGpuMaterialEntry {
    uint tex_slots_p[6];     // 12 x u16 packed into 6 x u32
    uint sampler_slots_p[2]; // 4 x u16 packed into 2 x u32
    uint flags;
    uint flver_mat_flags;
    uint mat_key_hash;
    float alpha_cutoff;
    vec4 albedo_scale;       // xyz = diffuse_tint, w = alpha_pass
    vec4 spec_rough_params;  // xyz = spec_tint, w = gloss_scale
    vec4 uv_scale01;         // xy = diff0_uv_scale, zw = diff1_uv_scale
    vec4 uv_scale23;         // xy = norm0_uv_scale, zw = mask_uv_scale
    vec4 extra_params;       // x = subsurf, y = mask_scale, z = mask_offset, w = dither_scale
};

struct RtHitSurface {
    vec3 world_pos;
    vec3 geom_normal;
    vec3 smooth_normal;
    vec2 uv0;
    vec3 terminator_offset;
    float terminator_len;
    bool has_smooth_normal;
};

vec3 rt_safe_normalize(vec3 v) {
    const float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : vec3(0.0, 1.0, 0.0);
}

vec4 rt_unpack_u8x4(uint w) {
    return vec4(
        float(w & 0xFFu),
        float((w >> 8u) & 0xFFu),
        float((w >> 16u) & 0xFFu),
        float((w >> 24u) & 0xFFu));
}

vec2 rt_unpack_s16x2_uv(uint w) {
    const int sx = bitfieldExtract(int(w), 0, 16);
    const int sy = bitfieldExtract(int(w), 16, 16);
    return vec2(float(sx), float(sy)) * 0.00048828125;
}

uint rt_read_u16_bda(uint64_t byte_addr) {
    const uint64_t aligned = byte_addr & ~uint64_t(3ul);
    const uint shift = uint(byte_addr & uint64_t(2ul)) * 8u;
    return (RtUintPtr(aligned).v >> shift) & 0xFFFFu;
}

uvec3 rt_fetch_tri_indices(RtInstanceMeta m, uint prim_id) {
    if (m.ib_bda == 0ul) {
        return uvec3(0u);
    }
    const uint base_idx = m.index_offset + prim_id * 3u;
    uvec3 idx;
    if ((m.flags & RT_META_FLAG_INDEX_U32) != 0u) {
        const uint64_t b = m.ib_bda + uint64_t(base_idx) * 4ul;
        idx.x = RtUintPtr(b + 0ul).v;
        idx.y = RtUintPtr(b + 4ul).v;
        idx.z = RtUintPtr(b + 8ul).v;
    } else {
        const uint64_t b = m.ib_bda + uint64_t(base_idx) * 2ul;
        idx.x = rt_read_u16_bda(b + 0ul);
        idx.y = rt_read_u16_bda(b + 2ul);
        idx.z = rt_read_u16_bda(b + 4ul);
    }
    if (m.vertex_offset != 0) {
        idx = uvec3(max(ivec3(idx) + ivec3(m.vertex_offset), ivec3(0)));
    }
    if (m.max_vertex > 0u) {
        idx = min(idx, uvec3(m.max_vertex));
    }
    return idx;
}

vec3 rt_fetch_vtx_pos(RtInstanceMeta m, uint vidx) {
    const uint stride = m.vb_strides_packed & 0xFFFFu;
    if (m.vb_bda == 0ul || stride < 12u) {
        return vec3(0.0);
    }
    const uint64_t addr = m.vb_bda + uint64_t(vidx) * uint64_t(stride);
    return RtVec3Ptr(addr).v;
}

vec3 rt_fetch_vtx_normal(RtInstanceMeta m, uint vidx) {
    const uint stride = m.vb_strides_packed & 0xFFFFu;
    const uint nrm_off = m.nrm_uv0_off & 0xFFFFu;
    const uint nrm_fmt = m.fmts_source & 0xFFu;
    if (m.vb_bda == 0ul || stride < 16u || nrm_off + 4u > stride) {
        return vec3(0.0, 1.0, 0.0);
    }
    const uint64_t addr = m.vb_bda + uint64_t(vidx) * uint64_t(stride) + uint64_t(nrm_off);
    if (nrm_fmt == RT_NORMAL_FMT_SKIN_SN16) {
        // `GpuSkinnedVertex`: nrm_xy at +0x10, nrm_z_tan_x at +0x14 (world space).
        const uvec2 nw = RtUvec2Ptr(addr).v;
        const vec2 nxy = unpackSnorm2x16(nw.x);
        const vec2 nztx = unpackSnorm2x16(nw.y);
        return rt_safe_normalize(vec3(nxy.x, nxy.y, nztx.x));
    }
    // Bloodborne FLVER2 static/rigid normal: DXGI 30 (`R8G8B8A8_UINT`, `(u8 - 127) / 127`).
    const uint w = RtUintPtr(addr).v;
    return rt_safe_normalize((rt_unpack_u8x4(w).xyz - 127.0) * 0.00787401572);
}

vec2 rt_fetch_vtx_uv0(RtInstanceMeta m, uint vidx) {
    if ((m.flags & RT_META_FLAG_HAS_UV) == 0u) {
        return vec2(0.0);
    }
    const bool use_stream1 = (m.flags & RT_META_FLAG_UV_STREAM1) != 0u;
    const uint64_t base = use_stream1 ? m.vb2_bda : m.vb_bda;
    const uint stride = use_stream1 ? (m.vb_strides_packed >> 16u) : (m.vb_strides_packed & 0xFFFFu);
    const uint uv_off = m.nrm_uv0_off >> 16u;
    if (base == 0ul || stride < 4u || uv_off + 4u > stride) {
        return vec2(0.0);
    }
    // Both DXGI 14 (`S16x4` = {uv0, uv1}) and DXGI 38 (`S16x2` = {uv0}) store `uv0` in dword 0.
    const uint64_t addr = base + uint64_t(vidx) * uint64_t(stride) + uint64_t(uv_off);
    return rt_unpack_s16x2_uv(RtUintPtr(addr).v);
}

/// Estevez / Chiang / Kulla (2019) Shadow Terminator Geometry Offset ("Hacking the Shadow
/// Terminator", Ray Tracing Gems II Ch. 4). Pushes ray origins on convex low-poly curved triangles
/// outward toward the smooth limit surface while staying strictly 0 on flat surfaces, vertices,
/// and concave valleys.
vec3 rt_shadow_terminator_offset(vec3 hit_p, vec3 p0, vec3 p1, vec3 p2,
                                 vec3 n0, vec3 n1, vec3 n2, vec3 bary, float alpha) {
    const float d0 = max(0.0, dot(p0 - hit_p, n0));
    const float d1 = max(0.0, dot(p1 - hit_p, n1));
    const float d2 = max(0.0, dot(p2 - hit_p, n2));
    const vec3 off = bary.x * (d0 * n0) + bary.y * (d1 * n1) + bary.z * (d2 * n2);
    return clamp(alpha, 0.0, 1.0) * off;
}

RtHitSurface rt_eval_hit_surface(RtInstanceMeta m, uint prim_id, vec2 bary_uv,
                                 mat4x3 obj_to_world, vec3 ray_dir, float terminator_alpha) {
    RtHitSurface s;
    const uvec3 idx = rt_fetch_tri_indices(m, prim_id);
    const vec3 bary = vec3(1.0 - bary_uv.x - bary_uv.y, bary_uv.x, bary_uv.y);

    vec3 p0 = rt_fetch_vtx_pos(m, idx.x);
    vec3 p1 = rt_fetch_vtx_pos(m, idx.y);
    vec3 p2 = rt_fetch_vtx_pos(m, idx.z);

    const bool is_skinned = (m.flags & RT_META_FLAG_SKINNED) != 0u;
    if (!is_skinned) {
        p0 = obj_to_world * vec4(p0, 1.0);
        p1 = obj_to_world * vec4(p1, 1.0);
        p2 = obj_to_world * vec4(p2, 1.0);
    }

    s.world_pos = bary.x * p0 + bary.y * p1 + bary.z * p2;
    vec3 ng = rt_safe_normalize(cross(p1 - p0, p2 - p0));
    // Orient geometric normal toward the incoming ray for consistent shading & terminator projection.
    const float flip_sign = (dot(ng, ray_dir) > 0.0) ? -1.0 : 1.0;
    ng *= flip_sign;
    s.geom_normal = ng;

    s.has_smooth_normal = (m.flags & RT_META_FLAG_HAS_SMOOTH_NORMAL) != 0u;
    if (s.has_smooth_normal) {
        vec3 n0 = rt_fetch_vtx_normal(m, idx.x);
        vec3 n1 = rt_fetch_vtx_normal(m, idx.y);
        vec3 n2 = rt_fetch_vtx_normal(m, idx.z);
        if (!is_skinned) {
            // Exact cofactor normal matrix `(M^-1)^T * sign(det)`: handles non-uniform scale and
            // mirrored static map pieces (`det < 0`) cleanly with zero division by zero.
            const vec3 c0 = obj_to_world[0];
            const vec3 c1 = obj_to_world[1];
            const vec3 c2 = obj_to_world[2];
            const mat3 adj = mat3(cross(c1, c2), cross(c2, c0), cross(c0, c1));
            const float det = dot(c0, adj[0]);
            const mat3 nrm_mat = (abs(det) > 1e-12)
                                     ? (adj * ((det < 0.0) ? -1.0 : 1.0))
                                     : mat3(c0, c1, c2);
            n0 = rt_safe_normalize(nrm_mat * n0);
            n1 = rt_safe_normalize(nrm_mat * n1);
            n2 = rt_safe_normalize(nrm_mat * n2);
        }
        vec3 sn = rt_safe_normalize(bary.x * n0 + bary.y * n1 + bary.z * n2);
        if ((m.flags & RT_META_FLAG_CULL_NONE) != 0u) {
            // Double-sided meshes (ground ash/debris sheets, foliage, cloth capes) can author
            // vertex normals opposite to triangle winding `ng`. Always orient `sn` toward the
            // incoming ray (`dot(sn, -ray_dir) >= 0`) and align vertex normals with `ng`.
            if (dot(sn, ray_dir) > 0.0) {
                sn = -sn;
                n0 = -n0;
                n1 = -n1;
                n2 = -n2;
            }
            if (dot(n0, ng) < 0.0) n0 = -n0;
            if (dot(n1, ng) < 0.0) n1 = -n1;
            if (dot(n2, ng) < 0.0) n2 = -n2;
        }
        s.smooth_normal = sn;
        s.terminator_offset =
            rt_shadow_terminator_offset(s.world_pos, p0, p1, p2, n0, n1, n2, bary, terminator_alpha);
        s.terminator_len = length(s.terminator_offset);
    } else {
        s.smooth_normal = ng;
        s.terminator_offset = vec3(0.0);
        s.terminator_len = 0.0;
    }

    if ((m.flags & RT_META_FLAG_HAS_UV) != 0u) {
        const vec2 uv0_a = rt_fetch_vtx_uv0(m, idx.x);
        const vec2 uv0_b = rt_fetch_vtx_uv0(m, idx.y);
        const vec2 uv0_c = rt_fetch_vtx_uv0(m, idx.z);
        s.uv0 = bary.x * uv0_a + bary.y * uv0_b + bary.z * uv0_c;
    } else {
        s.uv0 = vec2(0.0);
    }
    return s;
}

uint rt_mat_tex_slot(RtGpuMaterialEntry mat, uint idx) {
    return (mat.tex_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

uint rt_mat_sampler_slot(RtGpuMaterialEntry mat, uint idx) {
    return (mat.sampler_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

vec2 rt_xform_uv(vec2 s, vec2 uv) {
    return fma(uv, s, (vec2(1.0) - s) * 0.5);
}

#endif // BB_RT_COMMON_GLSL
