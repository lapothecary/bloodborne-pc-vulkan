// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2C): Skinned Cutout Shadow MDI — Local Shadow Enhanced Depth-PCSS Fragment.
// 1:1 alpha-test parity with `ps_1f654729` / `ps_9ce84451` + `shadow_mdi_pcss.frag` linear depth output.
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_demote_to_helper_invocation : require

precision highp float;
precision highp int;

// Intentionally NO `layout(early_fragment_tests) in;` — required for alpha-test demote!

struct GpuMaterialEntry {
    uint tex_slots_p[6];
    uint sampler_slots_p[2];
    uint flags;
    uint flver_mat_flags;
    uint mat_key_hash;
    float alpha_cutoff;
    vec4 albedo_scale;
    vec4 spec_rough_params;
    vec4 uv_scale01;
    vec4 uv_scale23;
    vec4 extra_params; // w = alpha dither/bias scale (evalCb[21])
};

layout(push_constant) uniform SkinShadowMdiPush {
    vec4 vp_row0;
    vec4 vp_row1;
    vec4 vp_row2;
    vec4 vp_row3;
    vec4 eye_inv_far;
} pc;

// Set 2: BindlessRegistry (Set 0 = vertex buffers, Set 1 = reserved empty).
layout(set = 2, binding = 0) uniform texture2D g_bindless_textures[];
layout(set = 2, binding = 1) uniform sampler g_bindless_samplers[];
layout(set = 2, binding = 2, std430) readonly buffer GpuMaterialTableBuf {
    GpuMaterialEntry materials[];
};

layout(location = 0) in vec2 in_uv0;
layout(location = 1) in float in_linear_depth;
layout(location = 2) flat in uint in_mat_id;
layout(location = 0) out vec4 frag_color0;

uint mat_tex_slot(const GpuMaterialEntry m, uint idx) {
    return (m.tex_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

uint mat_sampler_slot(const GpuMaterialEntry m, uint idx) {
    return (m.sampler_slots_p[idx >> 1u] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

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
    const GpuMaterialEntry mat = materials[in_mat_id];
    const uint diff0_slot = mat_tex_slot(mat, 0u);
    const uint samp_base = mat_sampler_slot(mat, 0u);

    const vec2 uv = fma(in_uv0, mat.uv_scale01.xy, (vec2(1.0) - mat.uv_scale01.xy) * 0.5);
    const vec2 ddx = dFdx(uv);
    const vec2 ddy = dFdy(uv);
    const float alpha = sample_bindless_grad(diff0_slot, samp_base, uv, ddx, ddy).w;

    const float thresh = mat.alpha_cutoff;
    const float bias = mat.extra_params.w;
    if (thresh > fma(bias, -0.5, alpha) || alpha == 0.0) {
        demote;
        return;
    }

    const float d_raw = pc.eye_inv_far.w * in_linear_depth;
    const float d = (isnan(d_raw) || isinf(d_raw)) ? 0.0 : clamp(d_raw, -255.0, 255.0);
    frag_color0 = vec4(d, 0.0, 0.0, 0.0);
}
