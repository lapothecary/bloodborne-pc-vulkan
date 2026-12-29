// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 Phase B (Step 3.2C): Skinned Cutout Shadow MDI — Local Shadow Enhanced Depth-PCSS Fragment.
// 1:1 alpha-test parity with `ps_1f654729` / `ps_9ce84451` + `shadow_mdi_pcss.frag` linear depth output.
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_demote_to_helper_invocation : require
#extension GL_KHR_shader_subgroup_vote : require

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

vec4 sample_mat(uint tex_slot, uint samp_idx, vec2 uv) {
    const uint safe_slot = (tex_slot < 16384u) ? tex_slot : 0u;
    if (subgroupAll(samp_idx == 0u)) {
        return texture(
            sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)], g_bindless_samplers[0]),
            uv);
    }
    return texture(
        sampler2D(g_bindless_textures[nonuniformEXT(safe_slot)],
                  g_bindless_samplers[nonuniformEXT(samp_idx & 3u)]),
        uv);
}

void main() {
    const uint mat_idx = in_mat_id;
    const uint diff0_slot = materials[mat_idx].tex_slots_p[0] & 0xFFFFu;
    const uint samp_base = materials[mat_idx].sampler_slots_p[0] & 0xFFFFu;
    const vec2 uv_s = materials[mat_idx].uv_scale01.xy;

    // 100% uniform control flow strictly BEFORE `demote; return;`: full-rate implicit `texture()`.
    const vec2 uv = fma(in_uv0, uv_s, (vec2(1.0) - uv_s) * 0.5);
    const float alpha = sample_mat(diff0_slot, samp_base, uv).w;

    const float thresh = materials[mat_idx].alpha_cutoff;
    const float bias = materials[mat_idx].extra_params.w;
    if (thresh > fma(bias, -0.5, alpha) || alpha == 0.0) {
        demote;
        return;
    }

    const float d_raw = pc.eye_inv_far.w * in_linear_depth;
    const float d = (isnan(d_raw) || isinf(d_raw)) ? 0.0 : clamp(d_raw, -255.0, 255.0);
    frag_color0 = vec4(d, 0.0, 0.0, 0.0);
}
