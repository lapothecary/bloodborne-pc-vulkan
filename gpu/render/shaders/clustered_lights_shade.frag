// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): Single-Pass Clustered Deferred Point/Spot PBR Lighting.
//
// Evaluates ALL unshadowed local lights (`0 .. pc.unsh_light_count - 1`) in a single fullscreen
// additive pass (`ONE + ONE` into `RT0` B10G11R11 diffuse + `RT1` R8G8B8A8 specular) inside
// `ps_3fe9e964`'s already-open 2-MRT HDR RenderPass (0 extra RenderPass breaks, 0 image layout
// transitions, strictly Set 0 push descriptors only).
//
// 100% bit-exact PBR formula parity with Bloodborne's native LightAcc shaders:
//   - Type 0 (`PointPhysical`, 0x65): 1:1 with `ps_370174f7.frag`
//   - Type 1 (`PointLegacy`,   0x6a): 1:1 with `ps_7cc2c044_pbr.frag`
//   - Type 2 (`SpotPhysical`,  0x67): 1:1 with `ps_bae5454e_pbr.frag` / `ps_896e7242.frag` (`s2[15]>0`)
//   - Type 3 (`SpotLegacy`,    0x6c): 1:1 with `ps_bae5454e_pbr.frag` / `ps_896e7242.frag` (`else`)
#version 460
precision highp float;
precision highp int;

const uint kLightTypeMask = 0xFu;
const uint kLightTypePointPhysical = 0u;
const uint kLightTypePointLegacy = 1u;
const uint kLightTypeSpotPhysical = 2u;
const uint kLightTypeSpotLegacy = 3u;
const uint kLightFlagRtShadow = 1u << 6u;

const uint kShadeFlagYFlip = 1u << 0u;
const uint kShadeFlagZNegForward = 1u << 1u;
const uint kShadeFlagUseRtLocalShadows = 1u << 2u;
const uint kShadeFlagRtLocalSplitRight = 1u << 3u;

struct GpuClusteredLight {
    vec4 pos_view_radius;      // .xyz = View-space pos, .w = radius
    vec4 pos_world_inv_r2;     // .xyz = World-space pos, .w = 1 / r^2
    vec4 diff_color_spec_exp;  // .rgb = diffuse, .w = spec_power
    vec4 spec_color_rim_scale; // .rgb = specular, .w = rim_scale
    vec4 spot_dir_cos;         // .xyz = spot axis (View), .w = cos(outer_half)
    uvec4 meta;                // .x = type|flags|bucket|spotIdx|shSlot, .y = rim_pow_bits, .z = sh_dens, .w = key
};

struct GpuClusteredSpotProj {
    vec4 row0;
    vec4 row1;
    vec4 row2;
    vec4 row3;
};

layout(location = 0) in vec2 v_clip_xy;
layout(location = 1) in vec2 v_uv;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out vec4 frag_color1;

layout(push_constant) uniform ShadePushConstants {
    uint tiles_x;
    uint tiles_y;
    uint slices_z;
    uint unsh_light_count;
    uint d0_dword_offset;
    uint flags;
    uint spot_proj_count;
    uint reserved0;
    float z_near;
    float inv_log_far_over_near;
    float jitter_ndc_x;
    float jitter_ndc_y;
} pc;

layout(set = 0, binding = 0, std430) readonly buffer LightsBuffer {
    GpuClusteredLight lights[];
} lights_buf;

layout(set = 0, binding = 1, std430) readonly buffer ClusterGridBuffer {
    uvec2 cluster_grid[];
} grid_buf;

layout(set = 0, binding = 2, std430) readonly buffer ClusterLightIndicesBuffer {
    uint cluster_light_indices[];
} indices_buf;

layout(set = 0, binding = 3, std430) readonly buffer SpotProjBuffer {
    GpuClusteredSpotProj spot_projs[];
} spot_proj_buf;

layout(set = 0, binding = 4, std430) readonly buffer SceneCbBuffer {
    uint data[];
} ssbo_1;

layout(set = 0, binding = 5) uniform texture2D tex_depth;
layout(set = 0, binding = 6) uniform texture2D tex_normal;
layout(set = 0, binding = 7) uniform texture2D tex_mat;
layout(set = 0, binding = 8) uniform texture2D tex_spec;
layout(set = 0, binding = 9) uniform texture2D tex_ao;
layout(set = 0, binding = 10) uniform sampler samp_point;
layout(set = 0, binding = 11) uniform sampler samp_linear;
layout(set = 0, binding = 12) uniform texture2D tex_rt_local_vis;
layout(set = 0, binding = 13) uniform texture2D tex_rt_local_reserved;

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

float s1f(uint i) {
    return uintBitsToFloat(ssbo_1.data[i]);
}

vec4 load_s1_v4(uint i) {
    return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u));
}

vec3 load_s1_v3(uint i) {
    return vec3(s1f(i), s1f(i + 1u), s1f(i + 2u));
}

void main() {
    vec2 uv = v_uv;
    // Always sample G-Buffer textures via normalized `uv` + point sampler (`eNearest`, LOD 0):
    // under DLSS/FSR/XeSS reduced proxy scaling, `LightAcc` may render at proxy resolution while
    // G-Buffer attachments (e.g. after vanilla `AO=Default` `ps_cbbca5dc`) are native full-res.
    // Raw `texelFetch(ivec2(gl_FragCoord.xy))` would sample only the top-left `1/scale` corner!
    float depth = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).x;
    if (depth >= 0.999999) {
        discard;
    }

    uint d0 = pc.d0_dword_offset;
    vec4 clip_p = vec4(v_clip_xy, depth, 1.0);
    float w_denom = dot(load_s1_v4(d0 + 12u), clip_p);
    float inv_w = 1.0 / w_denom;
    vec3 pos_v = vec3(
        dot(load_s1_v4(d0 + 0u), clip_p),
        dot(load_s1_v4(d0 + 4u), clip_p),
        dot(load_s1_v4(d0 + 8u), clip_p)
    ) * inv_w;

    float view_z = ((pc.flags & kShadeFlagZNegForward) != 0u) ? -pos_v.z : pos_v.z;
    uint tx = min(uint(clamp(uv.x, 0.0, 0.999999) * float(pc.tiles_x)), pc.tiles_x - 1u);
    uint ty = min(uint(clamp(uv.y, 0.0, 0.999999) * float(pc.tiles_y)), pc.tiles_y - 1u);
    uint tz = 0u;
    if (view_z > pc.z_near) {
        float t = log(view_z / pc.z_near) * pc.inv_log_far_over_near;
        if (t > 0.0) {
            tz = min(uint(floor(t * float(pc.slices_z))), pc.slices_z - 1u);
        }
    }

    uint cidx = (tz * pc.tiles_y + ty) * pc.tiles_x + tx;
    uvec2 cluster = grid_buf.cluster_grid[cidx];
    if (cluster.y == 0u) {
        discard;
    }

    // Packed 2x u16 per word in ascending order: inspect light 0 before reading G-Buffer textures.
    uint first_word = indices_buf.cluster_light_indices[cluster.x];
    if ((first_word & 0xFFFFu) >= pc.unsh_light_count) {
        discard;
    }

    vec4 t_norm = textureLod(sampler2D(tex_normal, samp_point), uv, 0.0);
    vec4 t_mat  = textureLod(sampler2D(tex_mat, samp_point), uv, 0.0);
    vec4 t_spec = textureLod(sampler2D(tex_spec, samp_point), uv, 0.0);
    // Keep `tex_ao` on bilinear `textureLod` because `ao_view` may be 1x1 white fallback or half-res SSAO.
    float ao    = textureLod(sampler2D(tex_ao, samp_linear), uv, 0.0).x;

    vec3 n_raw = fma(vec3(2.0), t_norm.xyz, vec3(-1.0));
    vec3 n_ts = n_raw * safe_rsq(dot(n_raw, n_raw));
    vec3 N = vec3(
        dot(load_s1_v3(d0 + 16u), n_ts),
        dot(load_s1_v3(d0 + 20u), n_ts),
        dot(load_s1_v3(d0 + 24u), n_ts)
    );

    vec3 neg_V = pos_v * safe_rsq(dot(pos_v, pos_v));
    vec3 R_v = neg_V - N * (2.0 * dot(N, neg_V));
    float rim = max(0.0, 1.0 + dot(-neg_V, N));
    float rim_base = 0.25 * (rim * rim);

    float exp_g = exp2(13.0 * t_mat.x);
    float exp_g_scaled = exp_g * 0.0100021362;
    float trans = 10.0 * t_mat.y;
    float trans_denom = fma(2.0, trans, 1.0);
    vec4 pos4 = vec4(pos_v, 1.0);

    const bool use_rt_local = (pc.flags & kShadeFlagUseRtLocalShadows) != 0u;
    vec3 acc_diff = vec3(0.0);
    vec3 acc_spec = vec3(0.0);
    vec3 rt_diff = vec3(0.0);
    vec3 rt_spec = vec3(0.0);

    uint packed_word = first_word;
    for (uint k = 0u; k < cluster.y; ++k) {
        if ((k & 1u) == 0u && k > 0u) {
            packed_word = indices_buf.cluster_light_indices[cluster.x + (k >> 1u)];
        }
        uint lidx = ((k & 1u) == 0u) ? (packed_word & 0xFFFFu) : (packed_word >> 16u);
        if (lidx >= pc.unsh_light_count) {
            break;
        }

        // B4-2: Avoid copying the entire 96 B `GpuClusteredLight` before distance/cone rejection.
        // Load only the 4 B header + 20 B sphere bounds up front; fetch colors/rim only on hit!
        uint m0 = lights_buf.lights[lidx].meta.x;
        const bool is_rt_light = use_rt_local && ((m0 & kLightFlagRtShadow) != 0u);
        uint ltype = m0 & kLightTypeMask;
        vec3 ldiff = vec3(0.0);
        vec3 lspec = vec3(0.0);

        if (ltype == kLightTypePointPhysical) {
            vec3 lpos = lights_buf.lights[lidx].pos_view_radius.xyz;
            float inv_r2 = lights_buf.lights[lidx].pos_world_inv_r2.w;
            vec3 L_vec = lpos - pos_v;
            float d2 = dot(L_vec, L_vec);
            if (d2 * inv_r2 >= 1.0) {
                continue;
            }
            vec3 L_dir = L_vec * safe_rsq(d2);
            float NdotL = dot(N, L_dir);
            if (NdotL <= 0.0 && trans == 0.0) {
                continue;
            }

            float r0_2 = min(0.0625, 0.25 / max(inv_r2, 1e-6));
            float d2_eff = max(sqrt(d2 * d2 + r0_2 * r0_2), 1e-30);
            float atten_d = max(0.0, (1.0 / d2_eff) - inv_r2);
            float NdotL_c = clamp(NdotL, 0.0, 1.0);
            vec4 diff_exp = lights_buf.lights[lidx].diff_color_spec_exp;
            vec3 d_col = diff_exp.rgb;

            if (trans == 0.0) {
                ldiff = atten_d * (d_col * NdotL_c);
            } else {
                float rim_scale = lights_buf.lights[lidx].spec_color_rim_scale.w;
                float rim_pow = uintBitsToFloat(lights_buf.lights[lidx].meta.y);
                float LdotNegV_c = clamp(dot(L_dir, neg_V), 0.0, 1.0);
                float back_pow = (LdotNegV_c > 0.0) ? exp2((rim_pow * 32.0) * log2(LdotNegV_c)) : 0.0;
                float wrap = atten_d * (max(0.0, trans + NdotL) / trans_denom) +
                             trans * (atten_d * (back_pow * (rim_scale * rim_base)));
                ldiff = d_col * wrap;
            }

            if (NdotL_c > 0.0) {
                vec3 H_raw = -neg_V + L_dir;
                vec3 H = H_raw * safe_rsq(dot(H_raw, H_raw));
                float nh = clamp(dot(H, N), 0.0, 1.0);
                if (nh > 0.0) {
                    float l_exp = diff_exp.w;
                    vec3 s_col = lights_buf.lights[lidx].spec_color_rim_scale.rgb;
                    float atten_s = 1.0 - clamp(inv_r2 * d2, 0.0, 1.0);
                    float spec_exp = max(1.0, (l_exp * exp_g) / (exp_g_scaled + l_exp));
                    float spec_pow = exp2(spec_exp * log2(nh));
                    float nl_pow = exp2(0.0999755859 * log2(NdotL_c));
                    float spec_norm = 0.125 * spec_exp + 0.25;
                    lspec = spec_norm * (atten_s * ((s_col * spec_pow) * nl_pow));
                }
            }
        } else if (ltype == kLightTypePointLegacy) {
            vec3 lpos = lights_buf.lights[lidx].pos_view_radius.xyz;
            float inv_r2 = lights_buf.lights[lidx].pos_world_inv_r2.w;
            vec3 L_vec = lpos - pos_v;
            float d2 = dot(L_vec, L_vec);
            if (d2 * inv_r2 >= 1.0) {
                continue;
            }
            vec3 L_dir = L_vec * safe_rsq(d2);
            float NdotL = dot(N, L_dir);
            float RdotL_c = clamp(dot(R_v, L_dir), 0.0, 1.0);
            if (NdotL <= 0.0 && trans == 0.0 && RdotL_c <= 0.0) {
                continue;
            }

            float falloff = 1.0 - sqrt(clamp(inv_r2 * d2, 0.0, 1.0));
            float atten = falloff * falloff;
            float NdotL_c = clamp(NdotL, 0.0, 1.0);
            vec4 diff_exp = lights_buf.lights[lidx].diff_color_spec_exp;
            vec3 d_col = diff_exp.rgb;

            if (trans == 0.0) {
                ldiff = d_col * (atten * NdotL_c);
            } else {
                float rim_scale = lights_buf.lights[lidx].spec_color_rim_scale.w;
                float rim_pow = uintBitsToFloat(lights_buf.lights[lidx].meta.y);
                float LdotNegV_c = clamp(dot(L_dir, neg_V), 0.0, 1.0);
                float back_pow = (LdotNegV_c > 0.0) ? exp2((rim_pow * 32.0) * log2(LdotNegV_c)) : 0.0;
                float wrap = atten * (max(0.0, trans + NdotL) / trans_denom) +
                             trans * (atten * (back_pow * (rim_scale * rim_base)));
                ldiff = d_col * wrap;
            }

            if (RdotL_c > 0.0) {
                float l_exp = diff_exp.w;
                vec3 s_col = lights_buf.lights[lidx].spec_color_rim_scale.rgb;
                float spec_exp = max(1.0, (l_exp * exp_g) / (exp_g_scaled + l_exp));
                float spec_pow = exp2((0.25 * spec_exp) * log2(RdotL_c)) * (0.125 * spec_exp + 0.25);
                lspec = atten * (s_col * spec_pow);
            }
        } else if (pc.spot_proj_count > 0u &&
                   (ltype == kLightTypeSpotPhysical || ltype == kLightTypeSpotLegacy)) {
            uint sp_idx = (m0 >> 16u) & 0xFFu;
            if (sp_idx >= pc.spot_proj_count) {
                continue;
            }
            GpuClusteredSpotProj sp = spot_proj_buf.spot_projs[sp_idx];
            float pz = dot(sp.row2, pos4);
            if (0.0 >= pz) {
                continue;
            }
            float px = dot(sp.row0, pos4);
            float py = dot(sp.row1, pos4);
            float pw = dot(sp.row3, pos4);
            if ((px * px + py * py) >= (pw * pw)) {
                continue;
            }

            vec4 pos_r = lights_buf.lights[lidx].pos_view_radius;
            vec3 L_vec = pos_r.xyz - pos_v;
            float d2 = dot(L_vec, L_vec);
            vec3 L_dir = L_vec * safe_rsq(d2);
            float NdotL = dot(L_dir, N);
            float NdotL_c = clamp(NdotL, 0.0, 1.0);

            float inv_pw = 1.0 / pw;
            float nx = px * inv_pw;
            float ny = py * inv_pw;
            float cone_c = clamp(1.0 - (ny * ny + nx * nx), 0.0, 1.0);

            float r = pos_r.w;
            float inv_r2 = lights_buf.lights[lidx].pos_world_inv_r2.w;
            vec4 diff_exp = lights_buf.lights[lidx].diff_color_spec_exp;
            vec4 spec_rim = lights_buf.lights[lidx].spec_color_rim_scale;
            vec3 d_col = diff_exp.rgb;
            float l_exp = diff_exp.w;
            vec3 s_col = spec_rim.rgb;
            float spec_exp = max(1.0, (l_exp * exp_g) / (exp_g_scaled + l_exp));
            float spec_norm = 0.125 * spec_exp + 0.25;

            float atten_d;
            if (ltype == kLightTypeSpotPhysical) {
                float r0_2 = min(0.0625, 0.25 / max(inv_r2, 1e-6));
                float d2_eff = max(sqrt(d2 * d2 + r0_2 * r0_2), 1e-30);
                atten_d = max(0.0, (1.0 / d2_eff) - inv_r2) * cone_c;
                float atten_s = (1.0 - clamp(d2 * inv_r2, 0.0, 1.0)) * cone_c;
                if (NdotL_c > 0.0 && atten_s > 0.0) {
                    vec3 H_raw = -neg_V + L_dir;
                    vec3 H = H_raw * safe_rsq(dot(H_raw, H_raw));
                    float nh = clamp(dot(H, N), 0.0, 1.0);
                    if (nh > 0.0) {
                        float spec_pow = exp2(spec_exp * log2(nh));
                        float nl_pow = exp2(0.0999755859 * log2(NdotL_c));
                        lspec = spec_norm * (atten_s * (nl_pow * (s_col * spec_pow)));
                    }
                }
            } else {
                float z_c = clamp(1.0 - pw * (1.0 / r), 0.0, 1.0);
                atten_d = (cone_c * cone_c) * (z_c * z_c);
                if (atten_d > 0.0) {
                    float RdotL_c = clamp(dot(L_dir, R_v), 0.0, 1.0);
                    if (RdotL_c > 0.0) {
                        float spec_pow = exp2((0.25 * spec_exp) * log2(RdotL_c)) * spec_norm;
                        lspec = atten_d * (s_col * spec_pow);
                    }
                }
            }

            if (trans == 0.0) {
                ldiff = atten_d * (d_col * NdotL_c);
            } else {
                float rim_scale = spec_rim.w;
                float rim_pow = uintBitsToFloat(lights_buf.lights[lidx].meta.y);
                float LdotNegV_c = clamp(dot(L_dir, neg_V), 0.0, 1.0);
                float back_pow = (LdotNegV_c > 0.0) ? exp2((rim_pow * 32.0) * log2(LdotNegV_c)) : 0.0;
                float wrap = atten_d * (max(0.0, trans + NdotL) / trans_denom) +
                             trans * (atten_d * (rim_scale * rim_base * back_pow));
                ldiff = d_col * wrap;
            }
        }

        if (is_rt_light) {
            rt_diff += ldiff;
            rt_spec += lspec;
        } else {
            acc_diff += ldiff;
            acc_spec += lspec;
        }
    }

    if (use_rt_local) {
        const bool split_left =
            ((pc.flags & kShadeFlagRtLocalSplitRight) != 0u) && (uv.x < 0.5);
        const float rt_vis =
            split_left
                ? 1.0
                : clamp(textureLod(sampler2D(tex_rt_local_vis, samp_point), uv, 0.0).r, 0.0, 1.0);
        acc_diff += rt_diff * rt_vis;
        acc_spec += rt_spec * rt_vis;
    }

    if (dot(acc_diff, acc_diff) + dot(acc_spec, acc_spec) <= 0.0) {
        discard;
    }

    vec3 f0 = t_spec.xyz * t_spec.xyz;
    frag_color0 = vec4(ao * (acc_diff - (f0 * acc_diff) * 0.5), 1.0);
    frag_color1 = vec4(f0 * (ao * acc_spec), 1.0);
}
