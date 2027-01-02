// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer MDI 2-Layer Full Blend (`MulMaskDOL`) Fragment Shader.
// 1:1 PBR / 6-MRT mathematical parity with `ps_dbb222eb.frag` (dual TBN, 2-layer normal/gloss/spec/albedo
// with per-layer monochrome spec expansion and smoothstep blend mask), reading textures/samplers/materials
// directly from Set 2 BindlessRegistry (Set 1 remains strictly reserved for Character Motion Vectors).
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require

precision highp float;
precision highp int;

layout(early_fragment_tests) in;

struct GpuStaticEntityGbufCold {
    vec4 lm_uv_scale_off;
    vec4 lm_tint_amb;          // xyz = DOL tint, w = amb_w (RT5.w)
    uint dol_slots_packed;     // low16 = dol1_slot, high16 = dol2_slot (0xFFFF = use material)
    uint mat_id_u8;            // RT3.w lighting/probe ID [0..255]
    float inst_alpha;          // item_env+0xec
    uint flags;                // bit0=has_dol1, bit1=has_dol2, bit2=has_tint, bit3=valid
};

struct GpuMaterialEntry {
    uint tex_slots_p[6];       // 12 x uint16 packed into 6 x uint32
    uint sampler_slots_p[2];   // 4 x uint16 packed into 2 x uint32 ([0]=base, [1]=layer2, [2]=detail, [3]=lm)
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

layout(set = 0, binding = 4, scalar) readonly buffer EntityGbufColdBuf {
    GpuStaticEntityGbufCold entity_cold[];
};

layout(set = 0, binding = 5, std140) uniform GbufMdiFrameUbo {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_xyz_pad;
    vec4 gparam_lm;            // {lm_spec_pow_min, lm_dir_bias, lm_spec_pow_exp, lm_intensity_scale}
    vec4 default_lm_tint_spec; // {def_tint.rgb, global_spec_scale}
    vec4 screen_size_pad;      // {w, h, mip_lod_bias, exp2(mip_lod_bias)}
} frame_ubo;

// Set 1 intentionally unbound/reserved for Character Motion Vectors 16 B UBO.

layout(set = 2, binding = 0) uniform texture2D g_bindless_textures[];
layout(set = 2, binding = 1) uniform sampler g_bindless_samplers[];
layout(set = 2, binding = 2, std430) readonly buffer GpuMaterialTableBuf {
    GpuMaterialEntry materials[];
};

layout(location = 0) in vec3 in_normal;
layout(location = 1) in vec4 in_tangent;
layout(location = 2) in vec4 in_color;
layout(location = 3) in vec4 in_uv0_lm;
layout(location = 4) in vec3 in_cam_rel;
layout(location = 5) in vec2 in_uv_mask;
layout(location = 6) flat in uvec2 in_mat_ent;
layout(location = 7) in vec4 in_tangent1;
layout(location = 8) in vec2 in_uv1;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;
layout(location = 2) out mediump vec4 frag_color2;
layout(location = 3) out mediump vec4 frag_color3;
layout(location = 4) out mediump vec4 frag_color4;
layout(location = 5) out mediump vec4 frag_color5;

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

vec4 sample_mat_grad(uint tex_slot, uint samp_idx, vec2 uv, vec2 ddx, vec2 ddy, bool u_group) {
    const uint safe_slot = (tex_slot < 16384u) ? tex_slot : 0u;
    if (u_group) {
        const uint ut = subgroupBroadcastFirst(safe_slot);
        const uint us = subgroupBroadcastFirst(samp_idx) & 3u;
        if (us == 0u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[0]), uv, ddx, ddy);
        }
        if (us == 1u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[1]), uv, ddx, ddy);
        }
        if (us == 2u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[2]), uv, ddx, ddy);
        }
        return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[3]), uv, ddx, ddy);
    }
    if (subgroupAll(samp_idx == 0u)) {
        return textureGrad(
            sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)], g_bindless_samplers[0]),
            uv, ddx, ddy);
    }
    return textureGrad(
        sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)],
                  g_bindless_samplers[nonuniformEXT(samp_idx & 3u)]),
        uv, ddx, ddy);
}

vec4 sample_lm_grad(uint tex_slot, uint samp_idx, vec2 uv, vec2 ddx, vec2 ddy, bool u_group) {
    const uint safe_slot = (tex_slot < 16384u) ? tex_slot : 2u;
    if (u_group) {
        const uint ut = subgroupBroadcastFirst(safe_slot);
        const uint us = subgroupBroadcastFirst(samp_idx) & 3u;
        if (us == 1u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[1]), uv, ddx, ddy);
        }
        if (us == 0u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[0]), uv, ddx, ddy);
        }
        if (us == 2u) {
            return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[2]), uv, ddx, ddy);
        }
        return textureGrad(sampler2D(g_bindless_textures[ut], g_bindless_samplers[3]), uv, ddx, ddy);
    }
    if (subgroupAll(samp_idx == 1u)) {
        return textureGrad(
            sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)], g_bindless_samplers[1]),
            uv, ddx, ddy);
    }
    return textureGrad(
        sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)],
                  g_bindless_samplers[nonuniformEXT(samp_idx & 3u)]),
        uv, ddx, ddy);
}

void main() {
    // Compute ALL quad derivatives in 100% uniform control flow strictly BEFORE any subgroup ops (#105).
    const vec2 uv0 = in_uv0_lm.xy;
    const vec2 uv_lm = in_uv0_lm.zw;
    const float lod_scale = (frame_ubo.screen_size_pad.w > 0.0) ? frame_ubo.screen_size_pad.w : 1.0;
    const vec2 ddx_uv0 = dFdx(uv0) * lod_scale;
    const vec2 ddy_uv0 = dFdy(uv0) * lod_scale;
    const vec2 ddx_uv1 = dFdx(in_uv1) * lod_scale;
    const vec2 ddy_uv1 = dFdy(in_uv1) * lod_scale;
    const vec2 ddx_mask = dFdx(in_uv_mask) * lod_scale;
    const vec2 ddy_mask = dFdy(in_uv_mask) * lod_scale;
    const vec2 ddx_lm = dFdx(uv_lm);
    const vec2 ddy_lm = dFdy(uv_lm);

    const bool u_mat = subgroupAllEqual(in_mat_ent.x);
    const bool u_ent = subgroupAllEqual(in_mat_ent.y);
    const bool u_mat_ent = u_mat && u_ent;
    const uint mat_idx = u_mat ? subgroupBroadcastFirst(in_mat_ent.x) : in_mat_ent.x;
    const uint ent_word = u_ent ? subgroupBroadcastFirst(in_mat_ent.y) : in_mat_ent.y;
    const uint ent_slot = ent_word & 0xFFFFu;
    const uint live_mat_id = (ent_word >> 16u) & 0xFFu;

    const uint diff0_slot = mat_tex_slot(mat_idx, 0u);
    const uint norm0_slot = mat_tex_slot(mat_idx, 1u);
    const uint spec0_slot = mat_tex_slot(mat_idx, 2u);
    const uint shin0_slot = mat_tex_slot(mat_idx, 3u);
    const uint diff1_slot = mat_tex_slot(mat_idx, 4u);
    const uint norm1_slot = mat_tex_slot(mat_idx, 5u);
    const uint spec1_slot = mat_tex_slot(mat_idx, 6u);
    const uint shin1_slot = mat_tex_slot(mat_idx, 7u);
    const uint mask_slot = mat_tex_slot(mat_idx, 8u);
    const uint dol_packed = entity_cold[ent_slot].dol_slots_packed;
    uint dol1_slot = dol_packed & 0xFFFFu;
    uint dol2_slot = dol_packed >> 16u;
    if (dol1_slot == 0xFFFFu) dol1_slot = mat_tex_slot(mat_idx, 10u);
    if (dol2_slot == 0xFFFFu) dol2_slot = mat_tex_slot(mat_idx, 11u);

    const uint samp_base = mat_sampler_slot(mat_idx, 0u);
    const uint samp_l2 = mat_sampler_slot(mat_idx, 1u);
    const uint samp_lm = mat_sampler_slot(mat_idx, 3u);

    const vec4 uv_scale01 = materials[mat_idx].uv_scale01;
    const vec4 uv_scale23 = materials[mat_idx].uv_scale23;
    const vec4 extra_params = materials[mat_idx].extra_params;
    const vec2 uv_diff1 = xform_uv(uv_scale01.zw, in_uv1);
    const vec2 ddx_diff1 = ddx_uv1 * uv_scale01.zw;
    const vec2 ddy_diff1 = ddy_uv1 * uv_scale01.zw;

    // Stage 1: Blend Mask smoothstep + Dual Normal Maps -> Dual TBN -> N
    // (exact parity with `ps_dbb222eb.frag:99-126`)
    const vec2 uv_mask_x = xform_uv(uv_scale23.zw, in_uv_mask);
    const mediump float tex_mask_x = sample_mat_grad(
        mask_slot, samp_l2, uv_mask_x, ddx_mask * uv_scale23.zw, ddy_mask * uv_scale23.zw, u_mat).x;
    const mediump float mask_val = extra_params.y * tex_mask_x + extra_params.z;
    const mediump float mask_t = clamp(
        (0.0 < mask_val) ? (mask_val * in_color.w + in_color.w)
                         : (mask_val * (1.0 - in_color.w) + in_color.w),
        0.0, 1.0);
    const mediump float blend_w = (mask_t * mask_t) * (3.0 - 2.0 * mask_t);

    const vec2 uv_norm0 = xform_uv(uv_scale23.xy, uv0);
    const vec4 tex_n0 = sample_mat_grad(
        norm0_slot, samp_base, uv_norm0, ddx_uv0 * uv_scale23.xy, ddy_uv0 * uv_scale23.xy, u_mat);
    const vec4 tex_n1 = sample_mat_grad(norm1_slot, samp_l2, uv_diff1, ddx_diff1, ddy_diff1, u_mat);

    const vec3 n_unit = safe_norm(in_normal);
    const vec3 N_vert = gl_FrontFacing ? n_unit : -n_unit;

    const vec3 T0 = safe_norm(in_tangent.xyz);
    const vec3 B0 = safe_norm(cross(in_normal, in_tangent.xyz) * in_tangent.w);
    const float nx0 = fma(2.0, tex_n0.x, -1.0) * fma(2.0, tex_n0.w, -1.0);
    const float ny0 = fma(2.0, tex_n0.y, -1.0);
    const float nz0 = sqrt(1.0 - clamp(nx0 * nx0 + ny0 * ny0, 0.0, 1.0));
    const vec3 N0 = B0 * nx0 + (T0 * ny0 + N_vert * nz0);

    const vec3 T1 = safe_norm(in_tangent1.xyz);
    const vec3 B1 = safe_norm(cross(in_normal, in_tangent1.xyz) * in_tangent1.w);
    const float nx1 = fma(2.0, tex_n1.x, -1.0) * fma(2.0, tex_n1.w, -1.0);
    const float ny1 = fma(2.0, tex_n1.y, -1.0);
    const float nz1 = sqrt(1.0 - clamp(nx1 * nx1 + ny1 * ny1, 0.0, 1.0));
    const vec3 N1 = B1 * nx1 + (T1 * ny1 + N_vert * nz1);

    const vec3 N = safe_norm(float(blend_w) * (N1 - N0) + N0);

    // Stage 2: Lightmap direction (`dol2_slot`) + 2-Layer Gloss (`ps_dbb222eb.frag:130-163`)
    const vec2 uv_diff0 = xform_uv(uv_scale01.xy, uv0);
    const vec2 ddx_diff0 = ddx_uv0 * uv_scale01.xy;
    const vec2 ddy_diff0 = ddy_uv0 * uv_scale01.xy;
    vec4 tex_lm_dir = vec4(0.0);
    if (dol2_slot != 2u) {
        tex_lm_dir = sample_lm_grad(dol2_slot, samp_lm, uv_lm, ddx_lm, ddy_lm, u_mat_ent);
    }
    const mediump float tex_rgh0_x =
        sample_mat_grad(shin0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0, u_mat).x;
    const mediump float tex_rgh1_x =
        sample_mat_grad(shin1_slot, samp_l2, uv_diff1, ddx_diff1, ddy_diff1, u_mat).x;
    const vec4 spec_rough = materials[mat_idx].spec_rough_params;
    const mediump float gloss_scale = spec_rough.w;
    const mediump float gloss = (blend_w * (tex_rgh1_x - tex_rgh0_x) + tex_rgh0_x) * gloss_scale;

    const float lm_w = (dol2_slot != 2u) ? clamp(frame_ubo.gparam_lm.y + tex_lm_dir.w, 0.0, 1.0) : 0.0;
    mediump float vh_fres = 0.0;
    float nh_spec = 0.0;
    mediump float nl_wrap = 0.0;
    if (lm_w > 0.0) {
        const vec3 V = safe_norm(-in_cam_rel);
        const vec3 L_dir = safe_norm(fma(vec3(2.0), tex_lm_dir.xyz, vec3(-1.0)));
        nl_wrap = clamp(dot(L_dir, N), 0.0, 1.0);
        const vec3 H_dir = safe_norm(V + L_dir);
        const float ndoth = clamp(dot(H_dir, N), 0.0, 1.0);
        if (ndoth > 0.0) {
            const float lm_pow =
                max(0.00100000005, exp2(frame_ubo.gparam_lm.z * log2(lm_w))) *
                    (100.0 - frame_ubo.gparam_lm.x) +
                frame_ubo.gparam_lm.x;
            vh_fres = schlick5(1.0 - clamp(dot(V, H_dir), 0.0, 1.0));
            const float spec_exp_raw = exp2(13.0 * float(gloss));
            const float spec_exp =
                max(1.0, (spec_exp_raw * lm_pow) * (1.0 / (spec_exp_raw * 0.0100021362 + lm_pow)));
            nh_spec = exp2(spec_exp * log2(ndoth)) * (0.125 * spec_exp + 0.25);
        }
    }

    // Stage 3: Lightmap color + AO (`dol1_slot`) + 2-Layer Specular (per-layer mono expansion!)
    // + 2-Layer Albedo -> 6-MRT export (`ps_dbb222eb.frag:166-198`)
    mediump vec4 tex_lm_col = vec4(0.0, 0.0, 0.0, 1.0);
    if (dol1_slot != 2u) {
        tex_lm_col = sample_lm_grad(dol1_slot, samp_lm, uv_lm, ddx_lm, ddy_lm, u_mat_ent);
    }
    const mediump vec3 tex_spec0 =
        sample_mat_grad(spec0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0, u_mat).rgb;
    const mediump vec3 tex_spec1 =
        sample_mat_grad(spec1_slot, samp_l2, uv_diff1, ddx_diff1, ddy_diff1, u_mat).rgb;
    const mediump vec4 tex_alb0 =
        sample_mat_grad(diff0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0, u_mat);
    const mediump vec4 tex_alb1 =
        sample_mat_grad(diff1_slot, samp_l2, uv_diff1, ddx_diff1, ddy_diff1, u_mat);

    const bool mono0 = (tex_spec0.z == 0.0) && (tex_spec0.y == 0.0);
    const bool mono1 = (tex_spec1.z == 0.0) && (tex_spec1.y == 0.0);
    const mediump vec3 sp0 = mono0 ? vec3(tex_spec0.x) : tex_spec0;
    const mediump vec3 sp1 = mono1 ? vec3(tex_spec1.x) : tex_spec1;
    const mediump vec3 spec = blend_w * (sp1 - sp0) + sp0;

    const vec4 ec_lm_tint_amb = entity_cold[ent_slot].lm_tint_amb;
    const uint ec_flags = entity_cold[ent_slot].flags;
    const float ec_inst_alpha = entity_cold[ent_slot].inst_alpha;
    const mediump vec3 lm_tint =
        ((ec_flags & 4u) != 0u) ? ec_lm_tint_amb.rgb : frame_ubo.default_lm_tint_spec.rgb;
    const mediump vec3 lm_rgb =
        frame_ubo.gparam_lm.w * (tex_lm_col.xyz * (lm_tint * tex_lm_col.xyz));
    const mediump vec3 lm_dir_rgb = lm_w * lm_rgb;
    const mediump vec3 dir_spec = ((-spec) * vh_fres + (spec + vh_fres)) * (lm_dir_rgb * nh_spec);
    const mediump vec3 env_tint = spec_rough.rgb * frame_ubo.default_lm_tint_spec.w;

    const vec4 alb_scale = materials[mat_idx].albedo_scale;
    // Exact alpha parity with `ps_dbb222eb.frag:182-183`: NO `* in_color.w` (vertex alpha drives blend mask).
    const mediump vec4 alb_blend = blend_w * (tex_alb1 - tex_alb0) + tex_alb0;
    const mediump float alpha_val = alb_blend.w * ec_inst_alpha;
    const bool alpha_pass = (alb_scale.w != 0.0);
    const mediump float alpha_zero = alpha_pass ? alpha_val : 0.0;
    const mediump float mat_id = 0.00392156886 * float(live_mat_id);

    frag_color5 = vec4(dir_spec * env_tint, alpha_pass ? alpha_val : ec_lm_tint_amb.w);
    frag_color4 = vec4((((-spec) * nl_wrap + nl_wrap) * lm_dir_rgb + (lm_rgb - lm_dir_rgb)) * (1.0 - spec),
                       alpha_pass ? alpha_val : 1.0);
    frag_color3 = vec4(sqrt(max(spec, vec3(0.0))), alpha_pass ? alpha_val : mat_id);
    frag_color2 = vec4(alb_scale.rgb * alb_blend.xyz, alpha_val);
    frag_color1 = vec4(gloss_scale * gloss, 0.100000001 * (extra_params.x * in_color.y),
                       tex_lm_col.w, alpha_zero);
    frag_color0 = vec4(fma(vec3(0.5), N, vec3(0.500488758)), alpha_zero);
}
