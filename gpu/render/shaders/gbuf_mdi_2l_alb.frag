// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer MDI 2-Layer Albedo DirtMask Fragment Shader.
// 1:1 PBR / 6-MRT mathematical parity with `ps_8aba0ecd_gbuf.frag`, reading textures/samplers/materials
// directly from Set 2 BindlessRegistry (Set 1 remains strictly reserved for Character Motion Vectors).
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_samplerless_texture_functions : require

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
    vec4 inv_proj_row0;
    vec4 inv_proj_row1;
    vec4 inv_proj_row2;
    vec4 inv_proj_row3;
    vec4 eye_xyz_pad;
    vec4 gparam_lm;            // {lm_spec_pow_min, lm_dir_bias, lm_spec_pow_exp, lm_intensity_scale}
    vec4 default_lm_tint_spec; // {def_tint.rgb, global_spec_scale}
    vec4 screen_size_pad;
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

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;
layout(location = 2) out mediump vec4 frag_color2;
layout(location = 3) out mediump vec4 frag_color3;
layout(location = 4) out mediump vec4 frag_color4;
layout(location = 5) out mediump vec4 frag_color5;

uint mat_tex_slot(const GpuMaterialEntry m, uint idx) {
    return (m.tex_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

uint mat_sampler_slot(const GpuMaterialEntry m, uint idx) {
    return (m.sampler_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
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

// Constant-index sampler dispatch over the 4 immutable wrap samplers (0=RR, 1=CC, 2=CR, 3=RC)
// with explicit `textureGrad` gradients computed in uniform control flow before any non-uniform
// branch (100% SPIR-V uniform-control-flow compliant on NVIDIA/AMD/Intel, zero second waterfall).
vec4 sample_bindless_grad(uint tex_slot, uint samp_idx, vec2 uv, vec2 ddx, vec2 ddy) {
    if (samp_idx == 0u) {
        return textureGrad(sampler2D(g_bindless_textures[nonuniformEXT(tex_slot)], g_bindless_samplers[0]), uv, ddx, ddy);
    } else if (samp_idx == 1u) {
        return textureGrad(sampler2D(g_bindless_textures[nonuniformEXT(tex_slot)], g_bindless_samplers[1]), uv, ddx, ddy);
    } else if (samp_idx == 2u) {
        return textureGrad(sampler2D(g_bindless_textures[nonuniformEXT(tex_slot)], g_bindless_samplers[2]), uv, ddx, ddy);
    } else {
        return textureGrad(sampler2D(g_bindless_textures[nonuniformEXT(tex_slot)], g_bindless_samplers[3]), uv, ddx, ddy);
    }
}

void main() {
    const GpuMaterialEntry mat = materials[in_mat_ent.x];
    const uint ent_slot = in_mat_ent.y & 0xFFFFu;
    const uint live_mat_id = (in_mat_ent.y >> 16u) & 0xFFu;
    const GpuStaticEntityGbufCold ec = entity_cold[ent_slot];

    const uint diff0_slot = mat_tex_slot(mat, 0u);
    const uint norm0_slot = mat_tex_slot(mat, 1u);
    const uint spec0_slot = mat_tex_slot(mat, 2u);
    const uint shin0_slot = mat_tex_slot(mat, 3u);
    const uint diff1_slot = mat_tex_slot(mat, 4u);
    const uint mask_slot = mat_tex_slot(mat, 8u);
    uint dol1_slot = ec.dol_slots_packed & 0xFFFFu;
    uint dol2_slot = ec.dol_slots_packed >> 16u;
    if (dol1_slot == 0xFFFFu) dol1_slot = mat_tex_slot(mat, 10u);
    if (dol2_slot == 0xFFFFu) dol2_slot = mat_tex_slot(mat, 11u);

    const uint samp_base = mat_sampler_slot(mat, 0u);
    const uint samp_l2 = mat_sampler_slot(mat, 1u);
    const uint samp_lm = mat_sampler_slot(mat, 3u);

    const vec2 uv0 = in_uv0_lm.xy;
    const vec2 uv_lm = in_uv0_lm.zw;

    // Compute base UV0 derivatives ONCE in uniform control flow and scale linearly by per-map
    // `mat.uv_scale` (`d/dx xform_uv(s, uv) == d/dx(uv) * s`) to minimize live VGPRs.
    const float lod_scale = (frame_ubo.screen_size_pad.z > 0.0) ? frame_ubo.screen_size_pad.z : 1.0;
    const vec2 ddx_uv0 = dFdx(uv0) * lod_scale;
    const vec2 ddy_uv0 = dFdy(uv0) * lod_scale;

    // Stage 1: DirtMask smoothstep blend + Normal map -> TBN -> N (exact parity with ps_8aba0ecd_gbuf.frag:84-99)
    const vec2 uv_mask_x = xform_uv(mat.uv_scale23.zw, in_uv_mask);
    const vec2 mask_grad_scale = mat.uv_scale23.zw * lod_scale;
    const mediump float tex0_x = sample_bindless_grad(
        mask_slot, samp_l2, uv_mask_x, dFdx(in_uv_mask) * mask_grad_scale,
        dFdy(in_uv_mask) * mask_grad_scale).x;
    const mediump float mask_bias = mat.extra_params.y * tex0_x + mat.extra_params.z;
    const mediump float mask_lin = clamp(
        (0.0 < mask_bias) ? (mask_bias * in_color.w + in_color.w)
                          : (mask_bias * (1.0 - in_color.w) + in_color.w),
        0.0, 1.0);
    const mediump float blend_w = (mask_lin * mask_lin) * (3.0 - 2.0 * mask_lin);

    const vec2 uv_norm0 = xform_uv(mat.uv_scale23.xy, uv0);
    const vec4 tex1 = sample_bindless_grad(norm0_slot, samp_base, uv_norm0,
                                           ddx_uv0 * mat.uv_scale23.xy,
                                           ddy_uv0 * mat.uv_scale23.xy);
    const vec3 n_unit = safe_norm(in_normal);
    const vec3 N_vert = gl_FrontFacing ? n_unit : -n_unit;
    const vec3 T_vert = safe_norm(in_tangent.xyz);
    const vec3 B_vert = safe_norm(cross(in_normal, in_tangent.xyz) * in_tangent.w);

    const float nx = fma(2.0, tex1.x, -1.0) * fma(2.0, tex1.w, -1.0);
    const float ny = fma(2.0, tex1.y, -1.0);
    const float nz = sqrt(1.0 - clamp(nx * nx + ny * ny, 0.0, 1.0));
    const vec3 N = safe_norm(B_vert * nx + (T_vert * ny + N_vert * nz));

    // Stage 2: Lightmap direction (`dol2_slot` = PS T# slot 27 = `g_DOLTexture2`, sealed from
    // `GXFlver_ColDifSpcBumpDirtMaskDOL_Gbuf.ppo` `s_load_dwordx16 off=0xd0`) + Gloss (`ps_8aba0ecd_gbuf.frag:102-129`)
    // Uniform control flow (no discard in shader): compute `uv_lm` gradients directly before Stage 2.
    const vec2 ddx_lm = dFdx(uv_lm);
    const vec2 ddy_lm = dFdy(uv_lm);
    const vec2 uv_diff0 = xform_uv(mat.uv_scale01.xy, uv0);
    const vec2 ddx_diff0 = ddx_uv0 * mat.uv_scale01.xy;
    const vec2 ddy_diff0 = ddy_uv0 * mat.uv_scale01.xy;
    const vec4 tex2 =
        (dol2_slot != 2u) ? sample_bindless_grad(dol2_slot, samp_lm, uv_lm, ddx_lm, ddy_lm) : vec4(0.0);
    const mediump float tex4_x =
        sample_bindless_grad(shin0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0).x;
    const mediump float gloss_scale = mat.spec_rough_params.w;
    const mediump float gloss = tex4_x * gloss_scale;

    const float lm_w = (dol2_slot != 2u) ? clamp(frame_ubo.gparam_lm.y + tex2.w, 0.0, 1.0) : 0.0;
    mediump float vh_fres = 0.0;
    float nh_spec = 0.0;
    mediump float nl_wrap = 0.0;
    if (lm_w > 0.0) {
        const vec3 V = safe_norm(-in_cam_rel);
        const vec3 L_dir = safe_norm(fma(vec3(2.0), tex2.xyz, vec3(-1.0)));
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

    // Stage 3: Lightmap color + AO (`dol1_slot` = PS T# slot 26 = `g_DOLTexture1`, sealed from
    // `GXFlver_ColDifSpcBumpDirtMaskDOL_Gbuf.ppo`) + Specular + 2-Layer Albedo (`ps_8aba0ecd_gbuf.frag:132-156`)
    const mediump vec4 tex3 = (dol1_slot != 2u)
                                  ? sample_bindless_grad(dol1_slot, samp_lm, uv_lm, ddx_lm, ddy_lm)
                                  : vec4(0.0, 0.0, 0.0, 1.0);
    const mediump vec3 tex5_rgb =
        sample_bindless_grad(spec0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0).rgb;
    const mediump vec4 tex6 =
        sample_bindless_grad(diff0_slot, samp_base, uv_diff0, ddx_diff0, ddy_diff0);
    const vec2 uv_diff1 = xform_uv(mat.uv_scale01.zw, uv0);
    const mediump vec4 tex7 = sample_bindless_grad(diff1_slot, samp_l2, uv_diff1,
                                                   ddx_uv0 * mat.uv_scale01.zw,
                                                   ddy_uv0 * mat.uv_scale01.zw);

    const bool mono_spec = (tex5_rgb.z == 0.0) && (tex5_rgb.y == 0.0);
    const mediump vec3 spec = mono_spec ? vec3(tex5_rgb.x) : tex5_rgb;
    const mediump vec3 lm_tint =
        ((ec.flags & 4u) != 0u) ? ec.lm_tint_amb.rgb : frame_ubo.default_lm_tint_spec.rgb;
    const mediump vec3 lm_rgb = frame_ubo.gparam_lm.w * (tex3.xyz * (lm_tint * tex3.xyz));
    const mediump vec3 lm_dir_rgb = lm_w * lm_rgb;
    const mediump vec3 dir_spec = ((-spec) * vh_fres + (spec + vh_fres)) * (lm_dir_rgb * nh_spec);
    const mediump vec3 env_tint = mat.spec_rough_params.rgb * frame_ubo.default_lm_tint_spec.w;

    const mediump vec4 alb_blend = blend_w * (tex7 - tex6) + tex6;
    const mediump float alpha_val = alb_blend.w * ec.inst_alpha;
    const bool alpha_pass = (mat.albedo_scale.w != 0.0);
    const mediump float alpha_zero = alpha_pass ? alpha_val : 0.0;
    const mediump float mat_id = 0.00392156886 * float(live_mat_id);

    frag_color5 = vec4(dir_spec * env_tint, alpha_pass ? alpha_val : ec.lm_tint_amb.w);
    frag_color4 = vec4((((-spec) * nl_wrap + nl_wrap) * lm_dir_rgb + (lm_rgb - lm_dir_rgb)) * (1.0 - spec),
                       alpha_pass ? alpha_val : 1.0);
    frag_color3 = vec4(sqrt(max(spec, vec3(0.0))), alpha_pass ? alpha_val : mat_id);
    frag_color2 = vec4(mat.albedo_scale.rgb * alb_blend.xyz, alpha_val);
    frag_color1 = vec4(gloss_scale * gloss, 0.100000001 * (mat.extra_params.x * in_color.y), tex3.w, alpha_zero);
    frag_color0 = vec4(fma(vec3(0.5), N, vec3(0.500488758)), alpha_zero);
}
