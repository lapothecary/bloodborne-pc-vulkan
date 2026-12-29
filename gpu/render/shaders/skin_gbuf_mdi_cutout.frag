// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2B-2): GPU-Driven Skinned G-Buffer MDI Alpha-Cutout Fragment Shader.
// 1:1 PBR / 6-MRT (+ optional 7-MRT `0xBF` deterministic Character Motion Vectors) mathematical
// parity with `ps_70bb42af.frag` (`GXFlver_ColDifSpcBumpIbl*` cutout / tattered cloth / feathers),
// including uniform-control-flow `textureGrad` + `exp2(SceneMipBias)`, exact PS4 4x4 Bayer dither,
// `demote` + 2x2 quad-helper early-out, dynamic `PaintTex` blood/mud, and dual `EnvMap` cubemaps.
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_demote_to_helper_invocation : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require

precision highp float;
precision highp int;

// Intentionally NO `layout(early_fragment_tests) in;` — required for alpha-test demote!

struct GpuSkinGbufDrawDesc {
    uint64_t src_vb0_bda;
    uint64_t src_vb1_bda;
    uint skinned_vtx_off;
    uint entity_cb_idx;
    uint bindless_mat_id;
    uint vfmt_meta;
    uint draw_flags;
    uint index_count;
    uint first_index;
    int base_vertex;
    uint vb_strides_packed;
    uint env_cube_pair;     // low16=env0_idx, high16=env1_idx
    uint paint_tex_pair;    // low16=paint_alb_slot, high16=paint_spec_slot
    float blood_amount;     // evalCb[24] (g_BloodAmount)
};

struct GpuSkinGbufEntityCb {
    vec4 sh_r;
    vec4 sh_g;
    vec4 sh_b;
    vec4 env_w;                 // {blend, env0_s, env1_s, RT5.w}
    vec4 blood_alpha_rt1z_dith; // {blood_amt, inst_alpha, rt1_z, dither_scale}
    uint mat_id_u8;             // live LightEnvTable compacted index [0..255]
    uint stencil_ref;
    uint flags;
    uint env_dims_packed;       // low16=env0_dim, high16=env1_dim (eliminates per-pixel TXQ textureSize)
};

struct GpuMaterialEntry {
    uint tex_slots_p[6];       // 12 x uint16 packed into 6 x uint32
    uint sampler_slots_p[2];   // 4 x uint16 packed into 2 x uint32
    uint flags;
    uint flver_mat_flags;
    uint mat_key_hash;
    float alpha_cutoff;
    vec4 albedo_scale;         // xyz = diffuse_tint, w = alpha_pass
    vec4 spec_rough_params;    // xyz = spec_tint, w = gloss_scale (gloss_raw * 0.00390625)
    vec4 uv_scale01;           // xy = diff0_uv_scale, zw = diff1_uv_scale
    vec4 uv_scale23;           // xy = norm0_uv_scale, zw = mask_uv_scale
    vec4 extra_params;         // x = subsurf_scale, y = mask_scale, z = mask_offset, w = dither_scale
};

layout(set = 0, binding = 2, std430) readonly buffer SkinGbufDrawDescBuf {
    GpuSkinGbufDrawDesc draw_descs[];
};

layout(set = 0, binding = 3, std430) readonly buffer SkinGbufEntityCbBuf {
    GpuSkinGbufEntityCb entity_cbs[];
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
    vec4 screen_lod_mv;    // x = xscale (+w*0.5), y = yscale (-h*0.5), z = SceneMipBias, w = 0
} frame_ubo;

layout(set = 0, binding = 5) uniform sampler env_paint_samp;
layout(set = 0, binding = 6) uniform texture2DArray env_cubes[32];
layout(set = 0, binding = 7) uniform texture2D paint_texs[64];

// Set 1 intentionally unbound/reserved for legacy Character Motion Vectors 16 B UBO.

layout(set = 2, binding = 0) uniform texture2D g_bindless_textures[];
layout(set = 2, binding = 1) uniform sampler g_bindless_samplers[];
layout(set = 2, binding = 2, std430) readonly buffer GpuMaterialTableBuf {
    GpuMaterialEntry materials[];
};

layout(location = 0) in vec3 in_normal;
layout(location = 1) in vec4 in_tangent;
layout(location = 2) in vec4 in_color;
layout(location = 3) in vec4 in_uv0_uv1;
layout(location = 4) in vec3 in_cam_rel;
layout(location = 5) flat in uint in_draw_idx;
#if defined(WRITE_OBJ_MOTION) && (WRITE_OBJ_MOTION != 0)
layout(location = 6) in vec4 in_cur_clip;
layout(location = 7) in vec4 in_prev_clip;
#endif

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;
layout(location = 2) out mediump vec4 frag_color2;
layout(location = 3) out mediump vec4 frag_color3;
layout(location = 4) out mediump vec4 frag_color4;
layout(location = 5) out mediump vec4 frag_color5;
#if defined(WRITE_OBJ_MOTION) && (WRITE_OBJ_MOTION != 0)
layout(location = 7) out uvec2 frag_motion;
#endif

uint mat_tex_slot(uint mat_idx, uint idx) {
    return (materials[mat_idx].tex_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

uint mat_sampler_slot(uint mat_idx, uint idx) {
    return (materials[mat_idx].sampler_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

vec3 safe_norm(vec3 v) {
    return v * safe_rsq(dot(v, v));
}

mediump float schlick5(mediump float x) {
    mediump float x2 = x * x;
    return x2 * x2 * x;
}

vec2 xform_uv(vec2 s, vec2 uv) {
    return fma(uv, s, (vec2(1.0) - s) * 0.5);
}

vec3 cube_uv(vec3 r) {
    const vec3 ar = abs(r);
    const bool z_max = (ar.z >= ar.x) && (ar.z >= ar.y);
    const bool y_max = (ar.y >= ar.x);
    const float inv_2a =
        1.0 / max(abs(z_max ? (r.z * 2.0) : (y_max ? (r.y * 2.0) : (r.x * 2.0))), 1e-30);
    const float u_num =
        z_max ? ((r.z < 0.0) ? -r.x : r.x) : (y_max ? r.x : ((r.x < 0.0) ? r.z : -r.z));
    const float v_num = z_max ? -r.y : (y_max ? ((r.y < 0.0) ? -r.z : r.z) : -r.y);
    const float face = z_max ? ((r.z < 0.0) ? 5.0 : 4.0)
                             : (y_max ? ((r.y < 0.0) ? 3.0 : 2.0) : ((r.x < 0.0) ? 1.0 : 0.0));
    return vec3(u_num * inv_2a + 0.5, v_num * inv_2a + 0.5, fma(floor(face * 0.125), -2.0, face));
}

vec4 sample_mat(uint tex_slot, uint samp_idx, vec2 uv, float bias, bool u_group) {
    const uint safe_slot = (tex_slot < 16384u) ? tex_slot : 0u;
    if (u_group) {
        const uint ut = subgroupBroadcastFirst(safe_slot);
        const uint us = subgroupBroadcastFirst(samp_idx) & 3u;
        if (us == 0u) {
            return texture(sampler2D(g_bindless_textures[ut], g_bindless_samplers[0]), uv, bias);
        }
        if (us == 1u) {
            return texture(sampler2D(g_bindless_textures[ut], g_bindless_samplers[1]), uv, bias);
        }
        if (us == 2u) {
            return texture(sampler2D(g_bindless_textures[ut], g_bindless_samplers[2]), uv, bias);
        }
        return texture(sampler2D(g_bindless_textures[ut], g_bindless_samplers[3]), uv, bias);
    }
    if (subgroupAll(samp_idx == 0u)) {
        return texture(
            sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)], g_bindless_samplers[0]),
            uv, bias);
    }
    return texture(
        sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)],
                  g_bindless_samplers[nonuniformEXT(samp_idx & 3u)]),
        uv, bias);
}

vec4 sample_paint(uint tex_slot, uint samp_idx, vec2 uv, float bias, bool u_group) {
    if (u_group) {
        const uint ut = subgroupBroadcastFirst(tex_slot);
        const uint us = subgroupBroadcastFirst(samp_idx) & 3u;
        if (us == 0u) {
            return texture(sampler2D(paint_texs[ut], g_bindless_samplers[0]), uv, bias);
        }
        if (us == 1u) {
            return texture(sampler2D(paint_texs[ut], g_bindless_samplers[1]), uv, bias);
        }
        if (us == 2u) {
            return texture(sampler2D(paint_texs[ut], g_bindless_samplers[2]), uv, bias);
        }
        return texture(sampler2D(paint_texs[ut], g_bindless_samplers[3]), uv, bias);
    }
    if (subgroupAll(samp_idx == 0u)) {
        return texture(
            sampler2D(paint_texs[nonuniformEXT(tex_slot)], g_bindless_samplers[0]),
            uv, bias);
    }
    return texture(
        sampler2D(paint_texs[nonuniformEXT(tex_slot)],
                  g_bindless_samplers[nonuniformEXT(samp_idx & 3u)]),
        uv, bias);
}

void main() {
    // Evaluate subgroup uniformity BEFORE `demote` / dead-quad early return so any surviving
    // subset of lanes still shares one identical draw descriptor (`subgroupBroadcastFirst` safe).
    const bool u_draw = subgroupAllEqual(in_draw_idx);
    const uint draw_idx = u_draw ? subgroupBroadcastFirst(in_draw_idx) : in_draw_idx;
    const uint ent_cb_idx = draw_descs[draw_idx].entity_cb_idx;
    const uint mat_idx = draw_descs[draw_idx].bindless_mat_id;
    const uint env_cube_pair = draw_descs[draw_idx].env_cube_pair;
    const uint paint_tex_pair = draw_descs[draw_idx].paint_tex_pair;
    const mediump float det_w = draw_descs[draw_idx].blood_amount;
    const GpuSkinGbufEntityCb ec = entity_cbs[ent_cb_idx];

    const vec2 uv0 = in_uv0_uv1.xy;
    const vec2 uv1 = in_uv0_uv1.zw;
    const float mip_bias = frame_ubo.screen_lod_mv.z;
    const vec2 uv_diff0 = xform_uv(materials[mat_idx].uv_scale01.xy, uv0);

    const uint diff0_slot = mat_tex_slot(mat_idx, 0u);
    const uint samp_base = mat_sampler_slot(mat_idx, 0u);

    // Stage 0: Early Alpha-Cutout + PS4 4x4 Bayer Dither + 2x2 quad-helper guard (1:1 ps_70bb42af.frag)
    const mediump vec4 base_tex = sample_mat(diff0_slot, samp_base, uv_diff0, mip_bias, u_draw);
    const float alpha_raw = float(base_tex.w) * in_color.w;
    const float out_alpha = alpha_raw * ec.blood_alpha_rt1z_dith.y;
    const float alpha_ref = materials[mat_idx].alpha_cutoff;
    const float dither_scale = materials[mat_idx].extra_params.w;
    float alpha_cmp = alpha_raw;
    if (dither_scale != 0.0) {
        const float kBayer4x4[16] = float[16](
            0.0 / 15.0,  8.0 / 15.0,  2.0 / 15.0, 10.0 / 15.0,
           12.0 / 15.0,  4.0 / 15.0, 14.0 / 15.0,  6.0 / 15.0,
            3.0 / 15.0, 11.0 / 15.0,  1.0 / 15.0,  9.0 / 15.0,
           15.0 / 15.0,  7.0 / 15.0, 13.0 / 15.0,  5.0 / 15.0);
        const ivec2 px = ivec2(gl_FragCoord.xy) & 3;
        const float dither_a = kBayer4x4[(px.y << 2) | px.x] - 0.5;
        alpha_cmp += dither_scale * dither_a;
    }
    const bool alpha_fail = (out_alpha == 0.0) || (alpha_ref > alpha_cmp);
    if (alpha_fail) {
        demote;
    }
    const float keep = (alpha_fail || helperInvocationEXT()) ? 0.0 : 1.0;
    const float row_alive = float((keep + abs(dFdxFine(keep))) > 0.0);
    if ((row_alive + abs(dFdyFine(row_alive))) == 0.0) {
        return;
    }

    const uint norm0_slot = mat_tex_slot(mat_idx, 1u);
    const uint spec0_slot = mat_tex_slot(mat_idx, 2u);
    const uint shin0_slot = mat_tex_slot(mat_idx, 3u);

    // Stage 1: Issue ALL remaining implicit `texture()` fetches while 2x2 quad helpers are intact
    // (keeping `paint_texs` inside subgroup-uniform `subgroupAny(has_paint)` control flow).
    const uint paint_alb_slot = min(paint_tex_pair & 0xFFFFu, 63u);
    const uint paint_spec_slot = min(paint_tex_pair >> 16u, 63u);
    const bool has_paint = (det_w != 0.0) && (paint_alb_slot != 0u || paint_spec_slot != 1u);
    mediump vec4 det_alb = vec4(0.0, 0.0, 0.0, 1.0);
    mediump vec2 det_gs = vec2(0.0);
    if (subgroupAny(has_paint)) {
        const mediump vec4 raw_alb = sample_paint(paint_alb_slot, samp_base, uv1, mip_bias, u_draw);
        const mediump vec2 raw_gs = sample_paint(paint_spec_slot, samp_base, uv1, mip_bias, u_draw).xy;
        det_alb = has_paint ? raw_alb : vec4(0.0, 0.0, 0.0, 1.0);
        det_gs = has_paint ? raw_gs : vec2(0.0);
    }

    const vec2 uv_norm0 = xform_uv(materials[mat_idx].uv_scale23.xy, uv0);
    const vec4 nrm_tex = sample_mat(norm0_slot, samp_base, uv_norm0, mip_bias, u_draw);
    const mediump float shin_x = sample_mat(shin0_slot, samp_base, uv_diff0, mip_bias, u_draw).x;
    const mediump vec3 spec_raw = sample_mat(spec0_slot, samp_base, uv_diff0, mip_bias, u_draw).rgb;

    // All implicit derivatives complete — demoted lanes in edge quads exit before TBN/SH/EnvMap ALU.
    if (keep == 0.0) {
        return;
    }

    const vec3 n_unit = safe_norm(in_normal);
    const vec3 N_vert = gl_FrontFacing ? n_unit : -n_unit;
    const vec3 T_vert = safe_norm(in_tangent.xyz);
    const vec3 B_vert = safe_norm(cross(in_normal, in_tangent.xyz) * in_tangent.w);

    const float nx = fma(2.0, nrm_tex.x, -1.0) * fma(2.0, nrm_tex.w, -1.0);
    const float ny = fma(2.0, nrm_tex.y, -1.0);
    const float nz = sqrt(1.0 - clamp(nx * nx + ny * ny, 0.0, 1.0));
    const vec3 N = safe_norm(B_vert * nx + (T_vert * ny + N_vert * nz));

    // Stage 2: View, Gloss, L1 SH & Dual EnvMap Cubemaps (1:1 ps_70bb42af.frag:132-175)
    const mediump vec3 V = safe_norm(-in_cam_rel);
    const mediump float NdotV = dot(N, V);
    const mediump vec3 R = -V + N * (2.0 * NdotV);
    const vec4 spec_rough = materials[mat_idx].spec_rough_params;
    const mediump float gloss_scale = spec_rough.w;
    const mediump float gloss =
        ((det_w != 0.0) ? (det_w * ((det_alb.w * shin_x + det_gs.x) - shin_x) + shin_x) : shin_x) *
        gloss_scale;

    const mediump vec3 sh_rgb = max(
        vec3(0.0),
        vec3(ec.sh_r.w, ec.sh_g.w, ec.sh_b.w) +
            vec3(dot(N, ec.sh_r.xyz), dot(N, ec.sh_g.xyz), dot(N, ec.sh_b.xyz)));

    const mediump float r_occ = clamp(dot(R, N_vert) + 1.0, 0.0, 1.0);
    // Sealed from eboot.bin 0x22efbf0 -> 0x22f3c40..0x22f3d14 + GXFlver_ColDifSpcBumpIbl_Bloody_Gbuf_[A].ppo:
    // T#30 (env0, primary zone cubemap) uses (1 - blend) * scale0 (env_w.y);
    // T#31 (env1, secondary/default cubemap) uses blend * scale1 (env_w.z).
    const mediump float c_env0 = fma(-ec.env_w.x, ec.env_w.y, ec.env_w.y);
    const mediump float c_env1 = ec.env_w.x * ec.env_w.z;
    mediump vec3 env_blend = vec3(0.0);
    if (r_occ > 0.0 && (c_env0 != 0.0 || c_env1 != 0.0)) {
        const mediump float mip_lod = min(6.0, 6.5 - gloss * 6.5);
        const float mip_scale = exp2(-ceil(clamp(float(mip_lod), 0.0, 10.0)));
        const vec3 c_uv = cube_uv(R);
        const uint env0_idx = min(env_cube_pair & 0xFFFFu, 31u);
        const uint env1_idx = min(env_cube_pair >> 16u, 31u);
        mediump vec3 env0 = vec3(0.0);
        if (c_env0 != 0.0) {
            const float sz0 = max(float(ec.env_dims_packed & 0xFFFFu), 1.0);
            const float ht0 = 0.5 / max(sz0 * mip_scale, 1.0);
            const vec3 uvw0 = vec3(clamp(c_uv.xy, vec2(ht0), vec2(1.0 - ht0)), c_uv.z);
            env0 = u_draw
                       ? textureLod(sampler2DArray(env_cubes[subgroupBroadcastFirst(env0_idx)], env_paint_samp),
                                    uvw0, mip_lod).rgb
                       : textureLod(sampler2DArray(env_cubes[nonuniformEXT(env0_idx)], env_paint_samp),
                                    uvw0, mip_lod).rgb;
        }
        mediump vec3 env1 = vec3(0.0);
        if (c_env1 != 0.0) {
            const float sz1 = max(float(ec.env_dims_packed >> 16u), 1.0);
            const float ht1 = 0.5 / max(sz1 * mip_scale, 1.0);
            const vec3 uvw1 = vec3(clamp(c_uv.xy, vec2(ht1), vec2(1.0 - ht1)), c_uv.z);
            env1 = u_draw
                       ? textureLod(sampler2DArray(env_cubes[subgroupBroadcastFirst(env1_idx)], env_paint_samp),
                                    uvw1, mip_lod).rgb
                       : textureLod(sampler2DArray(env_cubes[nonuniformEXT(env1_idx)], env_paint_samp),
                                    uvw1, mip_lod).rgb;
        }
        env_blend = fma(vec3(c_env0), env0, c_env1 * env1) * (r_occ * r_occ);
    }

    const bool mono_spec = (spec_raw.z == 0.0) && (spec_raw.y == 0.0);
    const mediump vec3 F0_base = mono_spec ? vec3(spec_raw.x) : spec_raw;
    const mediump vec3 F0 =
        (det_w != 0.0) ? (det_w * ((det_alb.w * F0_base + vec3(det_gs.y * det_gs.y)) - F0_base) + F0_base)
                       : F0_base;
    const mediump float fres =
        clamp((1.0 + NdotV) * (1.0 + NdotV), 0.0, 1.0) * schlick5(1.0 - clamp(NdotV, 0.0, 1.0));
    const mediump vec3 spec_fres = (fres - fres * F0) * (gloss * gloss) + F0;
    const mediump vec3 env_tint = spec_rough.xyz * frame_ubo.cur_eye_spec.w;

    const vec4 alb_scale = materials[mat_idx].albedo_scale;
    const mediump vec3 alb_mix =
        (det_w != 0.0) ? (det_w * ((det_alb.w * base_tex.rgb + det_alb.rgb) - base_tex.rgb) + base_tex.rgb)
                       : base_tex.rgb;
    const bool blend_alpha = (alb_scale.w != 0.0);
    const mediump float a01 = blend_alpha ? out_alpha : 0.0;
    const mediump float mat_id_f = 0.00392156886 * float(ec.mat_id_u8 & 0xFFu);

    frag_color0 = vec4(fma(vec3(0.5), N, vec3(0.500488758)), a01);
    frag_color1 = vec4(gloss_scale * gloss, 0.0, ec.blood_alpha_rt1z_dith.z, a01);
    frag_color2 = vec4(alb_scale.xyz * alb_mix, out_alpha);
    frag_color3 = vec4(sqrt(max(F0, vec3(0.0))), blend_alpha ? out_alpha : mat_id_f);
    frag_color4 = vec4(-F0 * sh_rgb + sh_rgb, blend_alpha ? out_alpha : 1.0);
    frag_color5 = vec4((spec_fres * env_blend) * env_tint, blend_alpha ? out_alpha : ec.env_w.w);

#if defined(WRITE_OBJ_MOTION) && (WRITE_OBJ_MOTION != 0)
    const bool mv_valid = ((draw_descs[draw_idx].draw_flags & 1u) != 0u) && (frame_ubo.prev_eye_valid.w > 0.5) &&
                          (in_cur_clip.w > 1e-5) && (in_prev_clip.w > 1e-5);
    if (mv_valid) {
        const vec2 ndc_c = in_cur_clip.xy / in_cur_clip.w;
        const vec2 ndc_p = in_prev_clip.xy / in_prev_clip.w;
        const vec2 mv_px = (ndc_p - ndc_c) * frame_ubo.screen_lod_mv.xy;
        frag_motion = uvec2(packHalf2x16(mv_px), floatBitsToUint(gl_FragCoord.z));
    } else {
        frag_motion = uvec2(0u, 0xBF800000u);
    }
#endif
}
