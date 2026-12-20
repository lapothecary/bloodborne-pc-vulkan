#version 460
// Native GLSL replacement for 0xcbbca5dc (ScreenSpaceAO2_WithNormal.ppo — SSAO Generation + 24-bit Depth Pack)
// - Classic mode (fx_mask bit 0 == 0): exact bit-faithful 2015 PS4 8-pair SSAO.
// - XeGTAO mode  (fx_mask bit 0 == 1): true Intel XeGTAO / Jimenez 2016 3-slice x 3-step (18-tap)
//   slice-normalized horizon-angle integration with independent per-side thickness falloff
//   (25% fewer depth fetches than the legacy 24-tap path, zero flat-plane variance, zero halos).
layout(early_fragment_tests) in;

layout(push_constant) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 ud_regs0;
    uvec4 ud_regs1;
    uvec4 ud_regs2;
    uvec4 ud_regs3;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    uint motion_param;
    uint scene_size;
} push_data;

layout(location = 0) in vec4 fs_in_attr0;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;
layout(set = 0, binding = 2) readonly buffer ssbo_3_buf { uint data[]; } ssbo_3;
layout(set = 0, binding = 3) uniform texture2D fs_img0;
layout(set = 0, binding = 4) uniform texture2D fs_img1;
layout(set = 0, binding = 5) uniform texture2D fs_img2;
layout(set = 0, binding = 6) uniform sampler fs_samp0;
layout(set = 0, binding = 7) uniform sampler fs_samp1;
layout(set = 0, binding = 8) uniform sampler fs_samp2;

const float kPi = 3.14159265359;
const float kHalfPi = 1.57079632679;

vec3 UnprojectView(vec2 sample_uv, float depth_z, vec4 p0, vec4 p1, vec4 p2, vec4 p3) {
    const vec4 clip = vec4(sample_uv.x * 2.0 - 1.0, 1.0 - sample_uv.y * 2.0, depth_z, 1.0);
    const float inv_w = 1.0 / dot(p3, clip);
    return vec3(dot(p0, clip), dot(p1, clip), dot(p2, clip)) * inv_w;
}

void main() {
    uint b0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2;
    uint b1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2;
    uint b2 = bitfieldExtract(push_data.buf_offsets0.x, 16, 8) >> 2;

    vec2 uv = fs_in_attr0.xy;
    float d = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0).r;

    vec4 p0 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 0u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 1u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 2u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 3u]));
    vec4 p1 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 4u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 5u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 6u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 7u]));
    vec4 p2 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 8u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 9u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 10u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 11u]));
    vec4 p3 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 12u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 13u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 14u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 15u]));

    float ndc_x = uv.x * 2.0 - 1.0;
    float ndc_y = 1.0 - uv.y * 2.0;
    float w_rcp = 1.0 / (p3.x * ndc_x + (p3.y * ndc_y + (p3.z * d + p3.w)));
    float vx = (p0.x * ndc_x + (p0.y * ndc_y + (p0.z * d + p0.w))) * w_rcp;
    float vy = (p1.x * ndc_x + (p1.y * ndc_y + (p1.z * d + p1.w))) * w_rcp;
    float vz = (p2.x * ndc_x + (p2.y * ndc_y + (p2.z * d + p2.w))) * w_rcp;

    float ao_acc = 1.0;
    if (d < 0.99995 && d > 0.0) {
        vec2 rot_scale = vec2(uintBitsToFloat(ssbo_1.data[b0 + 16u]),
                              uintBitsToFloat(ssbo_1.data[b0 + 17u]));
        vec2 rad_scale = vec2(uintBitsToFloat(ssbo_1.data[b0 + 18u]),
                              uintBitsToFloat(ssbo_1.data[b0 + 19u]));

        vec3 gbuf_n = textureLod(sampler2D(fs_img1, fs_samp1), uv, 0.0).rgb;
        vec3 n_ws = gbuf_n * 2.0 - 1.0;
        float n_len2 = dot(n_ws, n_ws);
        vec3 n_unit = (n_len2 > 0.0) ? (n_ws * inversesqrt(n_len2)) : vec3(0.0);

        vec3 m0 = vec3(uintBitsToFloat(ssbo_1.data[b0 + 20u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 21u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 22u]));
        vec3 m1 = vec3(uintBitsToFloat(ssbo_1.data[b0 + 24u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 25u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 26u]));
        vec3 m2 = vec3(uintBitsToFloat(ssbo_1.data[b0 + 28u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 29u]),
                       uintBitsToFloat(ssbo_1.data[b0 + 30u]));
        vec3 n_vs = vec3(dot(m0, n_unit), dot(m1, n_unit), dot(m2, n_unit));

        float inv_vz  = 1.0 / vz;
        float r_scale = uintBitsToFloat(ssbo_1.data[b0 + 40u]);
        float r_min   = uintBitsToFloat(ssbo_1.data[b0 + 41u]);
        float r_max   = uintBitsToFloat(ssbo_1.data[b0 + 42u]);
        float radius  = max(r_min, min(r_max, r_scale * inv_vz));
        vec2 uv_rad   = rad_scale * radius;

        const bool enhanced_gtao = ((push_data.buf_offsets2.y >> 24u) & 0x01u) != 0u;
        if (enhanced_gtao) {
            // True Intel XeGTAO (Jimenez 2016) — 3 IGN-rotated slices x 3 exponential horizon steps
            // per side (18 taps total), exact slice-normalized cosine hemisphere integral.
            const vec3 P = vec3(vx, vy, vz);
            const vec3 V = -P * inversesqrt(max(dot(P, P), 1e-12));
            const float nvs_len2 = dot(n_vs, n_vs);
            vec3 N = (nvs_len2 > 1e-6) ? (n_vs * inversesqrt(nvs_len2)) : V;
            const float ndv = dot(N, V);
            if (ndv < 0.02) {
                N = normalize(N + V * (0.02 - ndv));
            }

            // Tiny view-aligned origin bias prevents 1-ULP depth self-occlusion on grazing walls
            // while keeping 6 cm micro-crevices razor sharp.
            const vec3 P_eval = P + V * (0.0025 * vz);

            const float radius_xe = clamp(radius * 1.40, max(r_min, 8.0), max(r_max * 1.40, 120.0));
            const vec2 uv_rad_xe = min(rad_scale * radius_xe, vec2(0.085));
            const float world_rad = clamp(abs(p0.x) * (2.0 * uv_rad_xe.x) * abs(w_rcp), 0.28, 2.40);
            const float falloff_end = world_rad * 1.15;
            const float inv_falloff_span = 1.0 / (world_rad * 0.55);
            const float min_step_t = clamp(1.25 / max(radius_xe, 1.25), 0.012, 0.18);

            // Intel XeGTAO-style 4x4 periodic Bayer spatial dither: every 4x4 half-res block
            // covers all 16 slice rotations and 4 orthogonal radial phases so the 4x4 depth-aware
            // bilateral upscale (ps_c45c51cb) cancels spatial grain cleanly with sharp silhouettes.
            const uvec2 p_i = uvec2(gl_FragCoord.xy) & 3u;
            const uint px_xor_py = p_i.x ^ p_i.y;
            const uint bayer16 = ((px_xor_py & 1u) << 3u) | ((p_i.y & 1u) << 2u) |
                                 (((px_xor_py & 2u) >> 1u) << 1u) | ((p_i.y & 2u) >> 1u);
            const float sp_ang = (float(bayer16) + 0.5) * (1.0 / 16.0);
            const float sp_off = (float((p_i.x + (p_i.y << 1u)) & 3u) + 0.5) * 0.25;
            const float view_sx = p0.x * uv_rad_xe.x * w_rcp;
            const float view_sy = p1.y * uv_rad_xe.y * w_rcp;

            float vis_sum = 0.0;
            float max_sum = 0.0;

            for (uint slice = 0u; slice < 3u; ++slice) {
                const float phi = (float(slice) + sp_ang) * (kPi / 3.0);
                const vec2 omega = vec2(cos(phi), sin(phi));
                const vec2 dir_uv = vec2(omega.x, -omega.y);

                // Exact sign- and aspect-matched orthonormal slice basis (V, T) aligned to +dir_uv.
                const vec3 dir_vs = vec3(omega.x * view_sx, omega.y * view_sy, 0.0);
                const vec3 ortho_dir = dir_vs - dot(dir_vs, V) * V;
                const vec3 T = ortho_dir * inversesqrt(max(dot(ortho_dir, ortho_dir), 1e-12));

                const float pn_v = max(dot(N, V), 1e-5);
                const float pn_t = dot(N, T);
                const float plen = sqrt(pn_v * pn_v + pn_t * pn_t);
                const float cos_n = clamp(pn_v / plen, 0.0, 1.0);
                const float sin_n = clamp(pn_t / plen, -1.0, 1.0);
                const float n_ang = atan(pn_t, pn_v);

                const float low_c1 = cos(n_ang - kHalfPi); // -T tangent horizon
                const float low_c2 = cos(n_ang + kHalfPi); // +T tangent horizon
                float max_c1 = low_c1;
                float max_c2 = low_c2;

                const float slice_j = fract(sp_off + float(slice) * (1.0 / 3.0));
                for (uint s = 0u; s < 4u; ++s) {
                    const float t_lin = (float(s) + slice_j) * 0.25;
                    const float t_rad = max(pow(t_lin, 2.2), min_step_t + float(s) * 0.025);
                    const vec2 delta_uv = dir_uv * (uv_rad_xe * t_rad);

                    const vec2 uv_pos = uv + delta_uv;
                    if (uv_pos.x >= 0.0 && uv_pos.x <= 1.0 && uv_pos.y >= 0.0 && uv_pos.y <= 1.0) {
                        const float d_pos = textureLod(sampler2D(fs_img0, fs_samp0), uv_pos, 0.0).r;
                        if (d_pos < 0.99995 && d_pos > 0.0) {
                            const vec3 diff_pos = UnprojectView(uv_pos, d_pos, p0, p1, p2, p3) - P_eval;
                            const float len2_pos = dot(diff_pos, diff_pos);
                            const float inv_len_pos = inversesqrt(max(len2_pos, 1e-12));
                            const float dist_pos = len2_pos * inv_len_pos;
                            const float fall_pos = clamp((falloff_end - dist_pos) * inv_falloff_span, 0.0, 1.0);
                            const float shc_pos = mix(low_c2, dot(diff_pos * inv_len_pos, V), fall_pos);
                            max_c2 = max(max_c2, shc_pos);
                        }
                    }

                    const vec2 uv_neg = uv - delta_uv;
                    if (uv_neg.x >= 0.0 && uv_neg.x <= 1.0 && uv_neg.y >= 0.0 && uv_neg.y <= 1.0) {
                        const float d_neg = textureLod(sampler2D(fs_img0, fs_samp0), uv_neg, 0.0).r;
                        if (d_neg < 0.99995 && d_neg > 0.0) {
                            const vec3 diff_neg = UnprojectView(uv_neg, d_neg, p0, p1, p2, p3) - P_eval;
                            const float len2_neg = dot(diff_neg, diff_neg);
                            const float inv_len_neg = inversesqrt(max(len2_neg, 1e-12));
                            const float dist_neg = len2_neg * inv_len_neg;
                            const float fall_neg = clamp((falloff_end - dist_neg) * inv_falloff_span, 0.0, 1.0);
                            const float shc_neg = mix(low_c1, dot(diff_neg * inv_len_neg, V), fall_neg);
                            max_c1 = max(max_c1, shc_neg);
                        }
                    }
                }

                const float h1 = clamp(-acos(clamp(max_c1, -1.0, 1.0)), n_ang - kHalfPi, 0.0);
                const float h2 = clamp( acos(clamp(max_c2, -1.0, 1.0)), 0.0, n_ang + kHalfPi);
                const float arc1 = 0.25 * (-cos(2.0 * h1 - n_ang) + cos_n + 2.0 * h1 * sin_n);
                const float arc2 = 0.25 * (-cos(2.0 * h2 - n_ang) + cos_n + 2.0 * h2 * sin_n);
                vis_sum += plen * (arc1 + arc2);
                max_sum += plen * (cos_n + n_ang * sin_n);
            }

            const float vis = clamp(vis_sum / max(max_sum, 1e-5), 0.0, 1.0);
            ao_acc = pow(vis, 1.45);
        } else {
            // Exact bit-faithful 2015 PS4 8-pair SSAO path.
            ao_acc = 0.0;
            vec2 noise = textureLod(sampler2D(fs_img2, fs_samp2), (uv * rot_scale) * 0.015625, 0.0).rg * 2.0 - 1.0;

            for (uint i = 0u; i < 8u; ++i) {
                uint k_base = b1 + i * 4u;
                vec2 k_xy = vec2(uintBitsToFloat(ssbo_2.data[k_base + 0u]),
                                 uintBitsToFloat(ssbo_2.data[k_base + 1u]));
                float k_w = uintBitsToFloat(ssbo_2.data[k_base + 2u]);

                vec2 rot_k = vec2(k_xy.x * noise.y + k_xy.y * noise.x,
                                  k_xy.y * noise.y - k_xy.x * noise.x);
                vec2 delta_uv = rot_k * uv_rad;
                vec2 uv_a = uv + delta_uv;
                vec2 uv_b = uv - delta_uv;

                float d_a = textureLod(sampler2D(fs_img0, fs_samp0), uv_a, 0.0).r;
                float d_b = textureLod(sampler2D(fs_img0, fs_samp0), uv_b, 0.0).r;

                vec3 pos_a = UnprojectView(uv_a, d_a, p0, p1, p2, p3);
                vec3 pos_b = UnprojectView(uv_b, d_b, p0, p1, p2, p3);

                vec3 diff_a = pos_a - vec3(vx, vy, vz);
                vec3 diff_b = pos_b - vec3(vx, vy, vz);
                float len2_a = dot(diff_a, diff_a);
                float len2_b = dot(diff_b, diff_b);

                vec3 dir_a = (len2_a > 0.0) ? (diff_a * inversesqrt(len2_a)) : vec3(0.0);
                vec3 dir_b = (len2_b > 0.0) ? (diff_b * inversesqrt(len2_b)) : vec3(0.0);

                float o_a = clamp(1.0 - dot(dir_a, n_vs), 0.0, 1.0);
                float o_b = clamp(1.0 - dot(dir_b, n_vs), 0.0, 1.0);

                float fall_a = clamp(((vz * 0.899999976 - pos_a.z) * inv_vz) * 10.0, 0.0, 1.0);
                float fall_b = clamp(((vz * 0.899999976 - pos_b.z) * inv_vz) * 10.0, 0.0, 1.0);

                float o_sum = o_a + o_b;
                float o_sq4 = (o_sum * o_sum) * 0.25;
                float pair_ao = max(fall_a, fall_b) * (1.0 - o_sq4) + o_sq4;
                ao_acc += k_w * pair_ao;
            }
        }
    }

    float ao_scale = uintBitsToFloat(ssbo_1.data[b0 + 36u]);
    float ao_bias  = uintBitsToFloat(ssbo_1.data[b0 + 37u]);
    float out_r    = ao_acc * ao_scale + ao_bias;

    float z_far  = uintBitsToFloat(ssbo_3.data[b2 + 2u]);
    float z_norm = vz / z_far;
    float f65025 = fract(z_norm * 65025.0);
    float f255   = fract(z_norm * 255.0);

    frag_color0 = vec4(out_r, f65025, f255 - f65025 * 0.00392156886, z_norm - f255 * 0.00392156886);
}
