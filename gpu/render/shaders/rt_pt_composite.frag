// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Full-Res Joint-Bilateral Upsample & Energy-Conserving Bloodborne PBR
// Path Tracing Composite (+ Standalone X-Ray & Split Debug Modes).
//
// Composites denoised half-res Path-Traced Diffuse Indirect + GGX VNDF Specular Reflections onto
// full-res linear HDR (pure additive `ONE + ONE`, because `ps_3fe9e964` stripped 100% of baked
// diffuse lightmaps AND 100% of flat 2015 specular cubemaps!).
// Multiplies Diffuse by full-res `albedo` and Specular by exact Bloodborne Schlick Fresnel
// `F_spec = spec_sq + ((-spec_sq * fresnel + fresnel) * gloss_sq)` so 100% of 1440p surface
// textures, runes, cobblestone cracks, and character armor details stay razor-sharp!
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D tex_diff_final;
layout(set = 0, binding = 1) uniform texture2D tex_spec_final;
layout(set = 0, binding = 2) uniform utexture2D tex_half_gbuf;
layout(set = 0, binding = 3) uniform texture2D tex_depth;
layout(set = 0, binding = 4) uniform texture2D tex_normal;
layout(set = 0, binding = 5) uniform texture2D tex_mat;
layout(set = 0, binding = 6) uniform texture2D tex_g0;
layout(set = 0, binding = 7) uniform texture2D tex_g2;
layout(set = 0, binding = 8) uniform sampler samp_point;
layout(set = 0, binding = 9) uniform sampler samp_linear;

layout(push_constant) uniform CompPush {
    vec4 cur_inv_view_row0;
    vec4 cur_inv_view_row1;
    vec4 cur_inv_view_row2;
    vec4 cur_proj;
    float inv_half_w;
    float inv_half_h;
    float jitter_x;
    float jitter_y;
    float bounce_intensity;
    float max_dist;
    float dark_floor;
    uint flags; // bit0=SplitRight, bits[4:1]=debug_mode (0..5), bit5=HasDepth, bits[15:8]=spec_gloss_min_u8, bits[23:16]=spec_scale_pct, bit24=HasSpecScale
} pc;

const uint kCompFlagSplitRight   = 1u << 0u;
const uint kCompFlagHasDepth     = 1u << 5u;
const uint kCompFlagHasSpecScale = 1u << 24u;

float safe_linear_z(float d_raw) {
    const float denom = min(d_raw - pc.cur_proj.z, -1e-8);
    return pc.cur_proj.w / denom;
}

vec3 view_to_world_pos(vec3 pos_v) {
    const vec4 pv = vec4(pos_v, 1.0);
    return vec3(dot(pc.cur_inv_view_row0, pv),
                dot(pc.cur_inv_view_row1, pv),
                dot(pc.cur_inv_view_row2, pv));
}

vec3 oct16_decode(uint bits16) {
    const vec2 f = vec2(float(bits16 & 255u), float((bits16 >> 8u) & 255u)) * (2.0 / 255.0) - 1.0;
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    const float l2 = dot(n, n);
    return (l2 > 1e-12) ? (n * inversesqrt(l2)) : vec3(0.0, 1.0, 0.0);
}

bool unpack_gbuf(uvec2 packed, out float out_z, out vec3 out_n) {
    out_z = uintBitsToFloat(packed.x);
    if (!(out_z > 0.01) || isnan(out_z) || isinf(out_z)) {
        out_z = 0.0;
        out_n = vec3(0.0, 1.0, 0.0);
        return false;
    }
    out_n = oct16_decode(packed.y & 0xFFFFu);
    return true;
}

void main() {
    const uint dbg_mode = (pc.flags >> 1u) & 0x0Fu;
    const bool is_xray = (dbg_mode >= 2u);
    const bool has_depth = (pc.flags & kCompFlagHasDepth) != 0u;

    if (!is_xray && (pc.flags & kCompFlagSplitRight) != 0u && uv.x < 0.5) {
        discard;
    }

    if (is_xray && !has_depth) {
        const vec4 dv = textureLod(sampler2D(tex_diff_final, samp_linear), uv, 0.0);
        const vec4 sv = textureLod(sampler2D(tex_spec_final, samp_linear), uv, 0.0);
        vec3 col = vec3(0.0);
        if (dbg_mode == 2u) {
            col = max(dv.rgb, vec3(0.0)) * pc.bounce_intensity;
        } else if (dbg_mode == 3u) {
            col = max(sv.rgb, vec3(0.0));
        } else if (dbg_mode == 4u) {
            col = max(dv.rgb, vec3(0.0)) * pc.bounce_intensity + max(sv.rgb, vec3(0.0)) * 0.5;
        } else {
            const float tag = textureLod(sampler2D(tex_diff_final, samp_point), uv, 0.0).a;
            if (tag > 2.5) col = vec3(0.95, 0.85, 0.15);      // Yellow = Sky Dome
            else if (tag > 1.5) col = vec3(0.15, 0.92, 0.30); // Green = Hash Grid Multi-Bounce!
            else if (tag > 0.5) col = vec3(0.20, 0.52, 0.98); // Blue = 1st-Bounce Direct
        }
        frag_color0 = vec4(col, 1.0);
        return;
    }

    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (!(d_c > 0.0 && d_c < 0.99995)) {
        if (is_xray) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        discard;
    }
    const float z_c = safe_linear_z(d_c);
    const float dist_fade = 1.0 - smoothstep(pc.max_dist * 0.78, pc.max_dist, z_c);
    if (dist_fade <= 0.001) {
        if (is_xray) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        discard;
    }

    vec3 N_c = vec3(0.0, 1.0, 0.0);
    if (!is_xray) {
        const vec3 nr = textureLod(sampler2D(tex_normal, samp_point), uv, 0.0).rgb * 2.0 - 1.0;
        const float nl2 = dot(nr, nr);
        N_c = (nl2 > 1e-8) ? (nr * inversesqrt(nl2)) : vec3(0.0, 1.0, 0.0);
    }

    // 4-tap Full-Res Depth + Normal Joint-Bilateral Upsample (0 OpImageFetch)
    const vec2 inv_h = vec2(pc.inv_half_w, pc.inv_half_h);
    const vec2 half_sz = 1.0 / max(inv_h, vec2(1e-6));
    const vec2 hf = uv * half_sz - 0.5;
    const vec2 h0 = floor(hf);
    const vec2 f = clamp(hf - h0, vec2(0.0), vec2(1.0));
    const vec2 h_max = half_sz - vec2(1.0);

    const vec2 hpts[4] = vec2[4](
        clamp(h0 + vec2(0.0, 0.0), vec2(0.0), h_max),
        clamp(h0 + vec2(1.0, 0.0), vec2(0.0), h_max),
        clamp(h0 + vec2(0.0, 1.0), vec2(0.0), h_max),
        clamp(h0 + vec2(1.0, 1.0), vec2(0.0), h_max)
    );
    const float bw[4] = float[4](
        (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
        (1.0 - f.x) * f.y,         f.x * f.y
    );

    vec3 acc_d = vec3(0.0);
    vec3 acc_s = vec3(0.0);
    vec3 acc_n = vec3(0.0);
    float w_sum = 0.0;
    float best_score = 1e9;
    vec3 best_d = vec3(0.0);
    vec3 best_s = vec3(0.0);
    float best_tag = 0.0;

    for (int i = 0; i < 4; ++i) {
        const vec2 huv = (hpts[i] + 0.5) * inv_h;
        const vec4 vd4 = textureLod(sampler2D(tex_diff_final, samp_point), huv, 0.0);
        const vec3 vd = max(vd4.rgb, vec3(0.0));
        const vec3 vs = max(textureLod(sampler2D(tex_spec_final, samp_point), huv, 0.0).rgb, vec3(0.0));
        const uvec2 hg = textureLod(usampler2D(tex_half_gbuf, samp_point), huv, 0.0).rg;
        float z_s;
        vec3 N_s;
        if (!unpack_gbuf(hg, z_s, N_s)) {
            continue;
        }
        const float rel_dz = abs(z_s - z_c) / max(z_c, 0.25);
        float nw = 1.0;
        if (!is_xray) {
            const float nd = max(dot(N_c, N_s), 0.0);
            nw = max(nd * nd, 0.08);
        }
        const float score = rel_dz + (1.0 - nw) * 0.20;
        if (score < best_score) {
            best_score = score;
            best_d = vd;
            best_s = vs;
            best_tag = vd4.a;
        }
        const float w_z = exp(-rel_dz * rel_dz * (is_xray ? 100.0 : 72.0));
        const float w = bw[i] * w_z * nw;
        acc_d += vd * w;
        acc_s += vs * w;
        acc_n += N_s * w;
        w_sum += w;
    }

    const vec3 diff_irrad = (w_sum > 1e-4) ? (acc_d / w_sum) : best_d;
    const vec3 spec_rad = (w_sum > 1e-4) ? (acc_s / w_sum) : best_s;
    const float n_macro_l2 = dot(acc_n, acc_n);
    const vec3 N_macro = (w_sum > 1e-4 && n_macro_l2 > 1e-8) ? (acc_n * inversesqrt(n_macro_l2)) : N_c;

    if (is_xray) {
        vec3 xcol = vec3(0.0);
        if (dbg_mode == 2u) {
            xcol = diff_irrad * (pc.bounce_intensity * dist_fade);
        } else if (dbg_mode == 3u) {
            xcol = spec_rad * dist_fade;
        } else if (dbg_mode == 4u) {
            xcol = (diff_irrad * pc.bounce_intensity + spec_rad * 0.5) * dist_fade;
        } else {
            // Mode 5: Hash Multi-Bounce & Source Visualizer
            if (best_tag > 2.5) xcol = vec3(0.95, 0.85, 0.15);      // Yellow = Sky Dome
            else if (best_tag > 1.5) xcol = vec3(0.15, 0.92, 0.30); // Green = Hash Grid Multi-Bounce!
            else if (best_tag > 0.5) xcol = vec3(0.20, 0.52, 0.98); // Blue = 1st-Bounce Direct
            xcol *= (0.35 + 0.65 * clamp(dot(diff_irrad, vec3(0.3, 0.6, 0.1)) * 1.5, 0.0, 1.0));
        }
        frag_color0 = vec4(max(xcol, vec3(0.0)), 1.0);
        return;
    }

    // Full-Res Bloodborne PBR Specular `sqrt(F0)` (`tex_g0`) + Diffuse Albedo (`tex_g2`) Modulation
    const vec3 tex_spec = max(textureLod(sampler2D(tex_g0, samp_point), uv, 0.0).rgb, vec3(0.0));
    const vec3 raw_albedo = max(textureLod(sampler2D(tex_g2, samp_point), uv, 0.0).rgb, vec3(0.0));
    const float gloss_x = clamp(textureLod(sampler2D(tex_mat, samp_point), uv, 0.0).x, 0.0, 1.0);

    const vec2 ndc = (uv - vec2(pc.jitter_x, pc.jitter_y)) * 2.0 - 1.0;
    const vec3 P_ws = view_to_world_pos(vec3(ndc.x * z_c / pc.cur_proj.x,
                                             ndc.y * z_c / pc.cur_proj.y, z_c));
    const vec3 cam_pos = vec3(pc.cur_inv_view_row0.w, pc.cur_inv_view_row1.w, pc.cur_inv_view_row2.w);
    const vec3 V_ws = normalize(cam_pos - P_ws);
    const float NdotV = clamp(dot(N_c, V_ws), 0.0, 1.0);

    // Exact ps_3fe9e964.frag Schlick Fresnel curve (squared sRGB F0 + gloss^2 grazing term)
    // and Bloodborne (1 - F0) diffuse energy conservation (matches ps_d92266b9_pbr & RT-GI/ReSTIR DI).
    const float om = 1.0 - NdotV;
    const float om2 = om * om;
    const float fresnel = om2 * om2 * om;
    const vec3 spec_sq = tex_spec * tex_spec;
    const float gloss_sq = gloss_x * gloss_x;
    const vec3 spec_fresnel = spec_sq + ((-spec_sq * fresnel + fresnel) * gloss_sq);
    const vec3 diff_albedo = max(raw_albedo * max(vec3(1.0) - spec_sq, vec3(0.0)), vec3(0.0));

    // Subtle dark-tunnel navigation floor (0.8% of albedo) so pitch-black unlit caves remain legible.
    // Smoothly blend matte/rough specular lobes into ReSTIR GI irradiance using the exact
    // `spec_gloss_min` (packed in pc.flags[15:8]) and `f_spec_peak` culling cutoffs from
    // `rt_pt_trace.comp` so culled rough/matte pixels never exhibit a black specular seam.
    const uint gloss_min_u8 = (pc.flags >> 8u) & 0xFFu;
    const float gloss_lo = (gloss_min_u8 > 0u) ? (float(gloss_min_u8) * (1.0 / 255.0)) : 0.24;
    const float f_spec_peak = max(spec_fresnel.r, max(spec_fresnel.g, spec_fresnel.b));
    const float spec_traced_w =
        smoothstep(gloss_lo, min(gloss_lo + 0.16, 0.95), gloss_x) *
        smoothstep(0.018, 0.032, f_spec_peak);
    const float spec_scale =
        ((pc.flags & kCompFlagHasSpecScale) != 0u)
            ? (float((pc.flags >> 16u) & 0xFFu) * 0.01)
            : 1.0;
    // Full-res normal-map micro-relief modulation on both diffuse & specular upsampled lobes:
    // restores crisp carved-stone, brick-mortar, iron-filigree, and cobblestone bevel contrast
    // at native 1440p even inside full shadow where half-res diffuse GI has no sub-pixel normal!
    const float diff_micro = clamp(1.0 + (N_c.y - N_macro.y) * 0.45, 0.70, 1.30);
    const vec3 R_full = reflect(-V_ws, N_c);
    const float r_up = clamp(R_full.y * 0.5 + 0.5, 0.0, 1.0);
    const float spec_micro = mix(0.62, 1.48, r_up * r_up);
    const float spec_micro_eff = mix(spec_micro, 1.0, spec_traced_w * 0.50);
    const vec3 eff_spec_rad = mix(diff_irrad * pc.bounce_intensity, spec_rad, spec_traced_w);
    const vec3 diff_contrib =
        diff_albedo * (diff_irrad * (pc.bounce_intensity * diff_micro) + vec3(pc.dark_floor));
    const vec3 spec_contrib = spec_fresnel * eff_spec_rad * (spec_scale * spec_micro_eff);
    const vec3 final_hdr = max((diff_contrib + spec_contrib) * dist_fade, vec3(0.0));

    frag_color0 = vec4(final_hdr, 0.0);
}
