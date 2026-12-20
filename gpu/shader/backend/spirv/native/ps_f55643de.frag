#version 460
#extension GL_EXT_samplerless_texture_functions : require
// Native GLSL replacement for 0xf55643de (Screen-Space Cascaded Shadow + Depth Packing Pass)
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
layout(location = 1) in vec4 fs_in_attr1;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;
layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform sampler fs_samp0;
layout(set = 0, binding = 5) uniform samplerShadow fs_samp1;

// Precomputed 16-tap Vogel disk unit pattern (r_i = sqrt((i + 0.5) / 16), theta_i = i * 2.39996323).
// Any N-tap prefix shares identical directions scaled by sqrt(16.0 / N), eliminating ~82 per-pixel
// SFU sqrt/cos/sin instructions in favor of a single per-pixel 2x2 rotation matrix.
const vec2 kVogel16[16] = vec2[16](
    vec2(+0.17677670, +0.00000000), vec2(-0.22577219, +0.20682582),
    vec2(+0.03455805, -0.39377118), vec2(+0.28457122, +0.37117276),
    vec2(-0.52222319, -0.09237393), vec2(+0.49469539, -0.31468471),
    vec2(-0.16546593, +0.61552500), vec2(-0.31556147, -0.60759440),
    vec2(+0.68464216, +0.25003022), vec2(-0.71225609, +0.29400896),
    vec2(+0.34335450, -0.73372862), vec2(+0.25373024, +0.80893199),
    vec2(-0.76474589, -0.44318588), vec2(+0.89713398, -0.19723239),
    vec2(-0.54750691, +0.77877223), vec2(-0.12648677, -0.97608970)
);

void main() {
    uint b0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2;
    uint b1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2;

    float d = textureLod(sampler2D(fs_img0, fs_samp0), fs_in_attr1.xy, 0.0).r;
    if (d >= 0.999999) {
        float f255   = fract(d * 255.0);
        float f65025 = fract(d * 65025.0);
        frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, 1.0);
        return;
    }
    float in_x = fs_in_attr0.x;
    float in_y = fs_in_attr0.y;

    vec4 r0 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 0u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 1u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 2u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 3u]));
    vec4 r1 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 4u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 5u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 6u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 7u]));
    vec4 r2 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 8u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 9u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 10u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 11u]));
    vec4 r3 = vec4(uintBitsToFloat(ssbo_1.data[b0 + 12u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 13u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 14u]),
                   uintBitsToFloat(ssbo_1.data[b0 + 15u]));

    float inv_w = 1.0 / (r3.x * in_x + (r3.y * in_y + (r3.z * d + r3.w)));
    float vx = (r0.x * in_x + (r0.y * in_y + (r0.z * d + r0.w))) * inv_w;
    float vy = (r1.x * in_x + (r1.y * in_y + (r1.z * d + r1.w))) * inv_w;
    float vz = (r2.x * in_x + (r2.y * in_y + (r2.z * d + r2.w))) * inv_w;
    float dist = sqrt(vx * vx + (vy * vy + vz * vz));

    float fade_end   = uintBitsToFloat(ssbo_2.data[b1 + 72u]);
    float fade_scale = uintBitsToFloat(ssbo_2.data[b1 + 73u]);
    float fade = clamp((fade_end - dist) * fade_scale, 0.0, 1.0);
    if (fade <= 0.0) {
        float f255   = fract(d * 255.0);
        float f65025 = fract(d * 65025.0);
        frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, 1.0);
        return;
    }

    float split0 = uintBitsToFloat(ssbo_1.data[b0 + 80u]);
    float split1 = uintBitsToFloat(ssbo_1.data[b0 + 81u]);
    float split2 = uintBitsToFloat(ssbo_1.data[b0 + 82u]);
    uint cascade = (split0 < vz ? 1u : 0u) + (vz > split1 ? 1u : 0u) + (vz > split2 ? 1u : 0u);

    uint c_base = b0 + ((cascade << 2u) + 4u) * 4u;
    vec4 sm0 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 0u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 1u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 2u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 3u]));
    vec4 sm1 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 4u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 5u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 6u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 7u]));
    vec4 sm2 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 8u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 9u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 10u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 11u]));
    vec4 sm3 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 12u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 13u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 14u]),
                    uintBitsToFloat(ssbo_1.data[c_base + 15u]));

    float sx = sm0.x * in_x + (sm0.y * in_y + (sm0.z * d + sm0.w));
    float sy = sm1.x * in_x + (sm1.y * in_y + (sm1.z * d + sm1.w));
    float sz = sm2.x * in_x + (sm2.y * in_y + (sm2.z * d + sm2.w));
    float sw = sm3.x * in_x + (sm3.y * in_y + (sm3.z * d + sm3.w));

    float inv_sw = 1.0 / sw;
    float dref = sz * inv_sw;
    float k74 = uintBitsToFloat(ssbo_2.data[b1 + 74u]);
    float k75 = uintBitsToFloat(ssbo_2.data[b1 + 75u]);
    float da = sw * k74;
    float db = sw * k75;
    const vec2 csm_tex_size = vec2(textureSize(fs_img1, 0));
    const float csm_texel = 1.0 / max(csm_tex_size.x, 1.0);
    const float pcf_res_scale = 4096.0 * csm_texel;
    float uv_pad = (abs(k74) + abs(k75)) * pcf_res_scale + (1.5 * csm_texel);
    float u_c = sx * inv_sw;
    float v_c = sy * inv_sw;

    // Full 4-cascade 2x2 CSM quadrant bounds guard with automatic promotion (0 -> 1 -> 2 -> 3):
    // On ultrawide 21:9 / 32:9 displays (aspect up to 3.56+) or wide FOVs, screen-edge pixels in
    // tighter near cascades can project outside their atlas quadrant; promoting to the next wider
    // cascade eliminates cross-quadrant bleeding and camera-angle edge shadow artifacts (refs #46).
    bool csm_outside = false;
    for (int step = 0; step < 4; ++step) {
        const vec2 q_base_chk = vec2(float(cascade & 1u) * 0.5, float(cascade >> 1u) * 0.5);
        const bool out_q =
            (u_c < (q_base_chk.x + uv_pad) || u_c > (q_base_chk.x + 0.5 - uv_pad) ||
             v_c < (q_base_chk.y + uv_pad) || v_c > (q_base_chk.y + 0.5 - uv_pad) ||
             dref <= 0.0 || dref >= 1.0);
        if (!out_q) {
            break;
        }
        if (cascade >= 3u) {
            csm_outside = true;
            break;
        }
        cascade += 1u;
        c_base = b0 + ((cascade << 2u) + 4u) * 4u;
        sm0 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 0u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 1u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 2u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 3u]));
        sm1 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 4u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 5u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 6u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 7u]));
        sm2 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 8u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 9u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 10u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 11u]));
        sm3 = vec4(uintBitsToFloat(ssbo_1.data[c_base + 12u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 13u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 14u]),
                   uintBitsToFloat(ssbo_1.data[c_base + 15u]));
        sx = sm0.x * in_x + (sm0.y * in_y + (sm0.z * d + sm0.w));
        sy = sm1.x * in_x + (sm1.y * in_y + (sm1.z * d + sm1.w));
        sz = sm2.x * in_x + (sm2.y * in_y + (sm2.z * d + sm2.w));
        sw = sm3.x * in_x + (sm3.y * in_y + (sm3.z * d + sm3.w));
        inv_sw = 1.0 / sw;
        dref = sz * inv_sw;
        da = sw * k74;
        db = sw * k75;
        u_c = sx * inv_sw;
        v_c = sy * inv_sw;
    }

    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    const bool shadows_off = (fx_bits & 0x40u) != 0u;
    const bool enhanced_shadows = !shadows_off && ((fx_bits & 0x02u) != 0u);
    const bool pcss_shadows = !shadows_off && ((fx_bits & 0x10u) != 0u);

    float pcf_avg = 1.0;
    float ign = 0.0;
    float rot_ca = 1.0;
    float rot_sa = 0.0;
    // Only apply per-pixel IGN rotation when PCSS soft shadows are enabled; when PCSS=Off,
    // keep Vogel PCF fixed-angle so there is zero 1x1 checkerboard grain even with AA=Off.
    if (pcss_shadows && d < 0.9999) {
        ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
        const float base_ang = ign * 6.28318530718;
        rot_ca = cos(base_ang);
        rot_sa = sin(base_ang);
    }

    if (!csm_outside && !shadows_off) {
        const vec2 tex_size = csm_tex_size;
        const float texel = csm_texel;
        const float da_s = da * pcf_res_scale;
        const float db_s = db * pcf_res_scale;
        const vec2 q_base = vec2(float(cascade & 1u) * 0.5, float(cascade >> 1u) * 0.5);
        const vec2 q_min = q_base + vec2(texel);
        const vec2 q_max = q_base + vec2(0.5 - texel);
        const vec2 uv_c = vec2(u_c, v_c);
        if (pcss_shadows && d < 0.9999) {
            const float c_scale = (cascade == 0u) ? 1.0
                                : ((cascade == 1u) ? 0.48
                                : ((cascade == 2u) ? 0.24 : 0.13));
            const float min_r = 0.75 * texel;
            const float max_r = max(min_r, (3.2 / 4096.0) * c_scale);
            const float search_r = max(min_r * 1.5, (4.0 / 4096.0) * c_scale);

            // Step 1: IGN-rotated Vogel disk blocker search in raw CSM depth (12 taps near, 8 taps far).
            const uint blocker_taps = (cascade < 2u) ? 12u : 8u;
            const float b_rad = search_r * ((cascade < 2u) ? 1.15470054 : 1.41421356);
            const mat2 rot_b = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * b_rad;
            const float dref_occ = dref - 0.00028;
            float blocker_sum = 0.0;
            float blocker_count = 0.0;
            for (uint i = 0u; i < blocker_taps; ++i) {
                vec2 suv = clamp(uv_c + rot_b * kVogel16[i], q_min, q_max);
                float z_occ = texelFetch(fs_img1, ivec2(suv * tex_size), 0).r;
                if (z_occ < dref_occ) {
                    blocker_sum += z_occ;
                    blocker_count += 1.0;
                }
            }

            if (blocker_count >= float(blocker_taps) - 0.5 &&
                (dref - (blocker_sum / blocker_count)) > 0.0008) {
                // Umbra early-out: every tap across the wider blocker search disk is strictly occluded
                // -> 100% deep shadow; skip the 16-tap PCF loop and contact raymarch cleanly!
                pcf_avg = 0.0;
            } else if (blocker_count > 0.5) {
                // Step 2: Physically linear blocker-distance penumbra + IGN-rotated hardware PCF.
                const float avg_blocker = blocker_sum / blocker_count;
                const float blocker_dist = max(dref - avg_blocker, 0.0);
                const float penumbra_t = clamp(blocker_dist * 22.0, 0.0, 1.0);
                const float filter_r = mix(min_r, max_r, penumbra_t);
                const float z_bias = clamp((filter_r - min_r) * 0.12, 0.0, 0.00024);
                const float dref_pcss = max(dref - z_bias, 0.0);
                const uint pcf_taps = (cascade < 2u) ? 16u : 10u;
                const float inv_ptaps = (cascade < 2u) ? (1.0 / 16.0) : (1.0 / 10.0);
                // Rotate by +pi/4 without extra cos/sin: cos(a+pi/4) = (ca-sa)*sqrt(0.5), sin = (sa+ca)*sqrt(0.5).
                const float p_scale = filter_r * ((cascade < 2u) ? 0.70710678 : 0.89442719);
                const float ca45 = (rot_ca - rot_sa) * p_scale;
                const float sa45 = (rot_sa + rot_ca) * p_scale;
                const mat2 rot_p = mat2(ca45, sa45, -sa45, ca45);
                float pcss_sum = 0.0;
                for (uint i = 0u; i < pcf_taps; ++i) {
                    vec2 puv = clamp(uv_c + rot_p * kVogel16[i], q_min, q_max);
                    pcss_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(puv, dref_pcss), 0.0);
                }
                pcf_avg = pcss_sum * inv_ptaps;
            } else {
                // Keep tight 4-tap contact check so ultra-close (<5 cm) contact shadows are never missed.
                const float du_a = da_s * inv_sw;
                const float du_b = db_s * inv_sw;
                float s0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2( du_b, -du_a), q_min, q_max), dref), 0.0);
                float s1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2( du_a,  du_b), q_min, q_max), dref), 0.0);
                float s2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2(-du_a, -du_b), q_min, q_max), dref), 0.0);
                float s3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2(-du_b,  du_a), q_min, q_max), dref), 0.0);
                pcf_avg = (s0 + s1 + s2 + s3) * 0.25;
            }
        } else {
            const float du_a = da_s * inv_sw;
            const float du_b = db_s * inv_sw;
            float s0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2( du_b, -du_a), q_min, q_max), dref), 0.0);
            float s1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2( du_a,  du_b), q_min, q_max), dref), 0.0);
            float s2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2(-du_a, -du_b), q_min, q_max), dref), 0.0);
            float s3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(uv_c + vec2(-du_b,  du_a), q_min, q_max), dref), 0.0);
            pcf_avg = (s0 + s1 + s2 + s3) * 0.25;
            if (enhanced_shadows && d < 0.9999) {
                const float rad_step = length(vec2(du_a, du_b));
                if (rad_step > 0.0) {
                    const mat2 rot_e = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * (rad_step * 1.41421356);
                    float vogel_sum = pcf_avg * 4.0;
                    for (uint i = 0u; i < 8u; ++i) {
                        vec2 puv = clamp(uv_c + rot_e * kVogel16[i], q_min, q_max);
                        vogel_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(puv, dref), 0.0);
                    }
                    pcf_avg = vogel_sum * (1.0 / 12.0);
                }
            }
        }

        // Smooth cascade-boundary blending: eliminates the sharp resolution cut line between
        // adjacent CSM cascades (only evaluated for the ~10% of pixels inside the transition band,
        // strictly guarded against quadrant bleed via margin edge_ok).
        if (cascade < 3u && d < 0.9999) {
            const float c_far  = (cascade == 0u) ? split0 : ((cascade == 1u) ? split1 : split2);
            const float c_near = (cascade == 0u) ? 0.1    : ((cascade == 1u) ? split0 : split1);
            const float band   = max(0.08 * c_far, min(0.20 * (c_far - c_near), 1.25));
            if (band > 1e-3 && vz > (c_far - band)) {
                const float blend_t = smoothstep(c_far - band, c_far, vz);
                if (blend_t > 0.001) {
                    const uint next_c = cascade + 1u;
                    const uint n_base = b0 + ((next_c << 2u) + 4u) * 4u;
                    const vec4 n0 = vec4(uintBitsToFloat(ssbo_1.data[n_base + 0u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 1u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 2u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 3u]));
                    const vec4 n1 = vec4(uintBitsToFloat(ssbo_1.data[n_base + 4u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 5u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 6u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 7u]));
                    const vec4 n2 = vec4(uintBitsToFloat(ssbo_1.data[n_base + 8u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 9u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 10u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 11u]));
                    const vec4 n3 = vec4(uintBitsToFloat(ssbo_1.data[n_base + 12u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 13u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 14u]),
                                         uintBitsToFloat(ssbo_1.data[n_base + 15u]));
                    const float nsx = n0.x * in_x + (n0.y * in_y + (n0.z * d + n0.w));
                    const float nsy = n1.x * in_x + (n1.y * in_y + (n1.z * d + n1.w));
                    const float nsz = n2.x * in_x + (n2.y * in_y + (n2.z * d + n2.w));
                    const float nsw = n3.x * in_x + (n3.y * in_y + (n3.z * d + n3.w));
                    const float inv_nsw = 1.0 / nsw;
                    const float nu = nsx * inv_nsw;
                    const float nv = nsy * inv_nsw;
                    const float ndref = nsz * inv_nsw;
                    const vec2 nq_base = vec2(float(next_c & 1u) * 0.5, float(next_c >> 1u) * 0.5);
                    const vec2 nq_min = nq_base + vec2(uv_pad);
                    const vec2 nq_max = nq_base + vec2(0.5 - uv_pad);
                    if (nu > nq_min.x && nu < nq_max.x && nv > nq_min.y && nv < nq_max.y &&
                        ndref > 0.0 && ndref < 1.0) {
                        const float nda = k74 * pcf_res_scale;
                        const float ndb = k75 * pcf_res_scale;
                        float ns0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(nu + ndb, nv - nda, ndref), 0.0);
                        float ns1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(nu + nda, nv + ndb, ndref), 0.0);
                        float ns2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(nu - nda, nv - ndb, ndref), 0.0);
                        float ns3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(nu - ndb, nv + nda, ndref), 0.0);
                        float next_pcf = (ns0 + ns1 + ns2 + ns3) * 0.25;
                        if (pcss_shadows || enhanced_shadows) {
                            const float n_rad = (next_c == 1u) ? (1.6 / 4096.0)
                                              : ((next_c == 2u) ? (0.9 / 4096.0) : (0.5 / 4096.0));
                            const mat2 rot_n = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * max(n_rad, 0.85 * csm_texel);
                            float v_sum = next_pcf * 4.0;
                            for (uint i = 0u; i < 4u; ++i) {
                                vec2 puv = clamp(vec2(nu, nv) + rot_n * kVogel16[i * 2u], nq_min, nq_max);
                                v_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(puv, ndref), 0.0);
                            }
                            next_pcf = v_sum * (1.0 / 8.0);
                        }
                        const float margin = min(min(nu - nq_min.x, nq_max.x - nu),
                                                 min(nv - nq_min.y, nq_max.y - nv));
                        const float edge_ok = smoothstep(0.0, 4.0 * csm_texel, margin);
                        pcf_avg = mix(pcf_avg, next_pcf, blend_t * edge_ok);
                    }
                }
            }
        }
    }

    if (enhanced_shadows && d < 0.9999) {

        // Perspective- and cascade-atlas-invariant screen-space contact micro-shadows:
        // Quotient-rule gradients of (u = sx/sw, v = sy/sw, dref = sz/sw) cancel out both
        // perspective w (sm3) and per-cascade shadow-atlas quadrant offsets, eliminating
        // any seam at cascade split boundaries while preserving stone/cobblestone micro-shadows.
        const float contact_fade = 1.0 - smoothstep(10.0, 22.0, dist);
        if (contact_fade > 0.001 && pcf_avg > 0.01) {
            const float u_sh = sx * inv_sw;
            const float v_sh = sy * inv_sw;
            const vec3 gu = sm0.xyz - u_sh * sm3.xyz;
            const vec3 gv = sm1.xyz - v_sh * sm3.xyz;
            const vec3 gz = sm2.xyz - dref * sm3.xyz;
            vec3 l_ray = cross(gu, gv);
            float l_dz = dot(l_ray, gz);
            if (l_dz > 0.0) {
                l_ray = -l_ray;
                l_dz = -l_dz;
            }
            vec2 uv_dir = vec2(l_ray.x * 0.5, -l_ray.y * 0.5);
            float uv_len = length(uv_dir);
            if (uv_len > 1e-6 && abs(l_dz) > 1e-7) {
                // Zero-IGN exact 1.0-pixel screen-space DDA (eliminates 1x1 IGN checkerboard &
                // grazing stone-step self-intersection under AA=Off / FXAA).
                const vec2 depth_dim = max(vec2(textureSize(sampler2D(fs_img0, fs_samp0), 0)), vec2(1.0));
                const vec2 px_dir_raw = uv_dir * depth_dim;
                const float px_dir_len = length(px_dir_raw);
                const float max_px = min(depth_dim.x * 0.009, 22.0);
                if (px_dir_len > 1e-5) {
                    const float scale_1px = 1.0 / px_dir_len;
                    const vec2 step_px = px_dir_raw * scale_1px;
                    const float step_d = l_ray.z * scale_1px;
                    const float slope_b = abs(step_d) * 2.3;
                    const float const_b = 0.000040 / max(dist, 0.6) + 0.000018;
                    const float thickness = max(abs(step_d) * 8.0, 0.00042 / max(dist, 1.0));
                    const int steps = clamp(int(ceil(max_px)), 1, 22);
                    const float inv_steps = 1.0 / float(steps);
                    const vec2 max_bound = depth_dim - vec2(1.0);
                    vec2 cur_px = fs_in_attr1.xy * depth_dim;
                    float cur_d = d;
                    float contact_occ = 0.0;
                    for (int s = 1; s <= steps; ++s) {
                        cur_px += step_px;
                        cur_d += step_d;
                        if (cur_px.x < 1.0 || cur_px.x >= max_bound.x ||
                            cur_px.y < 1.0 || cur_px.y >= max_bound.y) {
                            break;
                        }
                        const float scene_d = texelFetch(sampler2D(fs_img0, fs_samp0), ivec2(cur_px), 0).r;
                        const float diff = cur_d - scene_d;
                        const float min_b = slope_b * float(s) + const_b;
                        if (diff > min_b && diff < thickness) {
                            const float w_lo = smoothstep(min_b, min_b * 2.0, diff);
                            const float w_hi = 1.0 - smoothstep(thickness * 0.65, thickness, diff);
                            const float w_s  = 1.0 - smoothstep(0.45, 1.0, float(s) * inv_steps);
                            contact_occ = max(contact_occ, 0.72 * w_lo * w_hi * w_s);
                            if (contact_occ >= 0.70) {
                                break;
                            }
                        }
                    }
                    pcf_avg *= (1.0 - contact_occ * contact_fade);
                }
            }
        }
    }

    float out_a = 1.0 - (fade + fade * (-pcf_avg));

    float f255   = fract(d * 255.0);
    float f65025 = fract(d * 65025.0);
    frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, out_a);
}
