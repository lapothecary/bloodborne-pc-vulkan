#version 460
#extension GL_EXT_samplerless_texture_functions : require
// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Smooth Normal-Offset Cascaded Shadow Pass (replaces ps_f55643de on main scene).
// Binds the current frame's smooth G-Buffer world-space normal (binding 6, g_GBuffer2) alongside
// cbPerScene (ssbo_1) and cbSceneParam (ssbo_2: FC_MatrixView at b1+8..19, FC_MatrixProj at b1+52..67)
// to compute analytical Smooth Normal-Offset Shadow Bias + Smooth Tangent-Plane RPDB:
//   - Eliminates low-poly Shadow Terminator sawtooth waves on grazing cloth/armor/characters
//     with ZERO flat-polygon quad checkerboard artifacts and ZERO 4-neighbor depth fetches.
//   - Preserves 100% of PS4 depth packing (RGB), 4-cascade ultrawide quadrant promotion (#46),
//     PCSS blocker-distance contact hardening, seamless cascade blending, and contact micro-shadows.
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
layout(set = 0, binding = 2) uniform texture2D fs_img0;      // g_DepthTexture
layout(set = 0, binding = 3) uniform texture2D fs_img1;      // live_csm_atlas
layout(set = 0, binding = 4) uniform sampler fs_samp0;       // SS_ClampPoint
layout(set = 0, binding = 5) uniform samplerShadow fs_samp1; // SS_Shadow
layout(set = 0, binding = 6) uniform texture2D fs_gbuf_norm; // g_GBuffer2 (smooth world-space normal)
layout(set = 0, binding = 7) uniform texture2D fs_csm_dyn;   // CsmDynamicAtlas (2048x2048, Q2/Q3)
layout(set = 0, binding = 8) uniform texture2D fs_rt_moon_vis; // Stage 3A denoised Moon RT vis (RG16F)

// Precomputed 16-tap Vogel disk unit pattern (r_i = sqrt((i + 0.5) / 16), theta_i = i * 2.39996323).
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

float s1f(uint idx) { return uintBitsToFloat(ssbo_1.data[idx]); }
float s2f(uint idx) { return uintBitsToFloat(ssbo_2.data[idx]); }

vec4 load_s1_v4(uint idx) {
    return vec4(s1f(idx), s1f(idx + 1u), s1f(idx + 2u), s1f(idx + 3u));
}

vec4 load_s2_v4(uint idx) {
    return vec4(s2f(idx), s2f(idx + 1u), s2f(idx + 2u), s2f(idx + 3u));
}

// Compute analytical Smooth Normal-Offset shadow UV/depth shift and smooth tangent-plane slope
// (dz/du, dz/dv) directly from the orthographic M_view2csm = M_clip2csm * FC_MatrixProj product.
bool ComputeSmoothNormalOffset(vec3 N_vs,
                               vec4 sm0, vec4 sm1, vec4 sm2, vec4 sm3,
                               mat4 M_proj_rows,
                               uint cascade,
                               float texel,
                               float k_world_m,
                               float k_texel_scale,
                               out vec2 out_duv,
                               out float out_dz,
                               out vec2 out_dz_duv,
                               out float out_cos_theta,
                               out float out_sin_theta) {
    out_duv = vec2(0.0);
    out_dz = 0.0;
    out_dz_duv = vec2(0.0);
    out_cos_theta = 1.0;
    out_sin_theta = 0.0;

    // GLSL mat4(c0..c3) constructs column-major; transpose() puts sm0..sm3 and pr0..pr3 in rows.
    const mat4 M_c2s = transpose(mat4(sm0, sm1, sm2, sm3));
    const mat4 M_v2s = M_c2s * M_proj_rows;
    const vec4 vr0 = vec4(M_v2s[0][0], M_v2s[1][0], M_v2s[2][0], M_v2s[3][0]);
    const vec4 vr1 = vec4(M_v2s[0][1], M_v2s[1][1], M_v2s[2][1], M_v2s[3][1]);
    const vec4 vr2 = vec4(M_v2s[0][2], M_v2s[1][2], M_v2s[2][2], M_v2s[3][2]);
    const vec4 vr3 = vec4(M_v2s[0][3], M_v2s[1][3], M_v2s[2][3], M_v2s[3][3]);

    if (abs(vr3.w) < 1e-6 || length(vr3.xyz) > 0.05 * abs(vr3.w)) {
        return false;
    }

    const float inv_w0 = 1.0 / vr3.w;
    const vec3 u_row = vr0.xyz * inv_w0;
    const vec3 v_row = vr1.xyz * inv_w0;
    const vec3 z_row = vr2.xyz * inv_w0;

    const float u_len = length(u_row);
    const float v_len = length(v_row);
    const float z_len = length(z_row);
    if (u_len < 1e-6 || v_len < 1e-6 || z_len < 1e-6) {
        return false;
    }

    // Shadow depth increases AWAY from the sun -> L_vs = -z_row / z_len.
    const float cos_theta = clamp(-dot(N_vs, z_row) / z_len, -1.0, 1.0);
    const float sin_theta = sqrt(max(0.0, 1.0 - cos_theta * cos_theta));
    out_cos_theta = cos_theta;
    out_sin_theta = sin_theta;

    const float texel_m = texel / u_len;
    const float max_cascade_m = (cascade == 0u) ? 0.10
                              : ((cascade == 1u) ? 0.22
                              : ((cascade == 2u) ? 0.35 : 0.50));
    const float base_m = max(k_world_m, k_texel_scale * texel_m);
    const float offset_m = min(base_m * sin_theta, max_cascade_m);

    out_duv = vec2(dot(u_row, N_vs), dot(v_row, N_vs)) * offset_m;
    // On lit/grazing faces dot(z_row, N_vs) <= 0 (pushes receiver slightly closer to sun);
    // clamp <= 0 so back-facing translucent foliage is never pushed deeper into shadow.
    const float dz_n = min(dot(z_row, N_vs), 0.0) * offset_m;
    // Tiny constant lift (0.35 texel) on sun-facing slopes to absorb shadow-texel rounding cleanly.
    const float dz_flat = -0.35 * texel_m * z_len * max(cos_theta, 0.0);
    out_dz = dz_n + dz_flat;

    // Smooth analytical tangent-plane slope (dz/du, dz/dv) from smooth G-Buffer normal:
    // completely free of flat low-poly triangle edge discontinuities.
    const float nu = dot(N_vs, u_row) / u_len;
    const float nv = dot(N_vs, v_row) / v_len;
    const float nz_safe = -max(cos_theta, 0.30);
    vec2 grad = vec2(-(nu / nz_safe) * (z_len / u_len),
                     -(nv / nz_safe) * (z_len / v_len));
    grad *= smoothstep(-0.05, 0.10, cos_theta);
    const float max_grad = 0.0022 / max(texel, 1e-6);
    const float g_len = length(grad);
    if (g_len > max_grad) {
        grad *= (max_grad / g_len);
    }
    out_dz_duv = grad;
    return true;
}

// Evaluates dynamic-only Chr/Obj casters in CsmDynamicAtlas (2048x2048, Q2/Q3) with matching
// Smooth Normal-Offset bias & tangent-plane RPDB so Cascade 1 -> 2 and 2 -> 3 blending stays
// mathematically identical to full unsplit CSM with zero horizontal seam at split1/split2.
float SampleCsmDynamic(uint c_idx,
                       vec2 raw_uv,
                       float raw_dref,
                       bool has_smooth_n,
                       vec3 N_vs,
                       vec4 m0, vec4 m1, vec4 m2, vec4 m3,
                       mat4 M_proj_rows,
                       float k_world_m,
                       float k_texel_scale,
                       float rot_ca,
                       float rot_sa) {
    const vec2 dq_base = vec2(float(c_idx & 1u) * 0.5, float(c_idx >> 1u) * 0.5);
    const float dyn_texel = 1.0 / 2048.0;
    const float dyn_pad = 1.5 * dyn_texel;
    const vec2 dq_min = dq_base + vec2(dyn_pad);
    const vec2 dq_max = dq_base + vec2(0.5 - dyn_pad);
    if (raw_uv.x < dq_min.x || raw_uv.x > dq_max.x ||
        raw_uv.y < dq_min.y || raw_uv.y > dq_max.y ||
        raw_dref <= 0.0 || raw_dref >= 1.0) {
        return 1.0;
    }
    vec2 duv_c = raw_uv;
    float ddref_c = max(raw_dref - 0.00018, 0.0);
    vec2 d_grad = vec2(0.0);
    if (has_smooth_n) {
        vec2 d_duv;
        float d_dz;
        float dc_c, dc_s;
        if (ComputeSmoothNormalOffset(N_vs, m0, m1, m2, m3, M_proj_rows, c_idx,
                                      dyn_texel, k_world_m, k_texel_scale, d_duv,
                                      d_dz, d_grad, dc_c, dc_s)) {
            duv_c = clamp(raw_uv + d_duv, dq_min, dq_max);
            ddref_c = clamp(raw_dref + d_dz, 0.0, 1.0);
        }
    }
    const float r = 0.85 * dyn_texel;
    const vec2 o0 = vec2( rot_ca * r,  rot_sa * r);
    const vec2 o1 = vec2(-rot_sa * r,  rot_ca * r);
    const vec2 p0 = clamp(duv_c + o0, dq_min, dq_max);
    const vec2 p1 = clamp(duv_c - o0, dq_min, dq_max);
    const vec2 p2 = clamp(duv_c + o1, dq_min, dq_max);
    const vec2 p3 = clamp(duv_c - o1, dq_min, dq_max);
    return 0.25 * (
        textureLod(sampler2DShadow(fs_csm_dyn, fs_samp1), vec3(p0, clamp(ddref_c + clamp(dot(d_grad, p0 - duv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0) +
        textureLod(sampler2DShadow(fs_csm_dyn, fs_samp1), vec3(p1, clamp(ddref_c + clamp(dot(d_grad, p1 - duv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0) +
        textureLod(sampler2DShadow(fs_csm_dyn, fs_samp1), vec3(p2, clamp(ddref_c + clamp(dot(d_grad, p2 - duv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0) +
        textureLod(sampler2DShadow(fs_csm_dyn, fs_samp1), vec3(p3, clamp(ddref_c + clamp(dot(d_grad, p3 - duv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0));
}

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

    vec4 r0 = load_s1_v4(b0 + 0u);
    vec4 r1 = load_s1_v4(b0 + 4u);
    vec4 r2 = load_s1_v4(b0 + 8u);
    vec4 r3 = load_s1_v4(b0 + 12u);

    float inv_w = 1.0 / (r3.x * in_x + (r3.y * in_y + (r3.z * d + r3.w)));
    float vx = (r0.x * in_x + (r0.y * in_y + (r0.z * d + r0.w))) * inv_w;
    float vy = (r1.x * in_x + (r1.y * in_y + (r1.z * d + r1.w))) * inv_w;
    float vz = (r2.x * in_x + (r2.y * in_y + (r2.z * d + r2.w))) * inv_w;
    float dist = sqrt(vx * vx + (vy * vy + vz * vz));

    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    const uint rt_moon_bits = (push_data.buf_offsets2.y >> 8u) & 0xFFu;
    const uint dbg_mode = push_data.buf_offsets2.y & 0xFFu;
    const uint csm_dyn_mask = push_data.buf_offsets2.x & 0x0Cu;
    const uint world_mm_raw = (push_data.buf_offsets2.x >> 16u) & 0xFFu;
    const uint texel_sc_raw = (push_data.buf_offsets2.x >> 24u) & 0xFFu;
    const float k_world_m = (world_mm_raw == 0u) ? 0.022 : (float(world_mm_raw - 1u) * 0.001);
    const float k_texel_scale = (texel_sc_raw == 0u) ? 2.2 : (float(texel_sc_raw - 1u) * 0.1);

    const bool shadows_off = (fx_bits & 0x40u) != 0u;
    const bool rt_moon_enabled = !shadows_off && ((rt_moon_bits & 0x01u) != 0u);
    const bool rt_moon_split = (rt_moon_bits & 0x02u) != 0u;
    const bool rt_moon_active = rt_moon_enabled && (!rt_moon_split || fs_in_attr1.x >= 0.5);
    const bool rt_moon_full_only = rt_moon_active && (dbg_mode < 2u) && (dist <= 172.0);
    const bool enhanced_shadows = !shadows_off && ((fx_bits & 0x02u) != 0u);
    const bool pcss_shadows = !shadows_off && ((fx_bits & 0x10u) != 0u);

    // Hardware RT Moon Shadows own the full 0..172 m range directly: never clip RT shadows at
    // Bloodborne's 2015 GPARAM CSM `fade_end` (which can be as short as ~13-18 m inside rooms
    // like Oedon Chapel, otherwise causing indoor walls beyond fade_end to light up with Moonlight!).
    if (rt_moon_full_only && d < 0.9999) {
        const float rt_vis =
            clamp(textureLod(sampler2D(fs_rt_moon_vis, fs_samp0), fs_in_attr1.xy, 0.0).r, 0.0, 1.0);
        float f255   = fract(d * 255.0);
        float f65025 = fract(d * 65025.0);
        frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, rt_vis);
        return;
    }

    float fade_end   = s2f(b1 + 72u);
    float fade_scale = s2f(b1 + 73u);
    float fade = clamp((fade_end - dist) * fade_scale, 0.0, 1.0);
    if (fade <= 0.0 && !(rt_moon_active && dbg_mode < 2u && dist < 190.0)) {
        float f255   = fract(d * 255.0);
        float f65025 = fract(d * 65025.0);
        frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, 1.0);
        return;
    }

    float split0 = s1f(b0 + 80u);
    float split1 = s1f(b0 + 81u);
    float split2 = s1f(b0 + 82u);
    uint cascade = (split0 < vz ? 1u : 0u) + (vz > split1 ? 1u : 0u) + (vz > split2 ? 1u : 0u);

    uint c_base = b0 + ((cascade << 2u) + 4u) * 4u;
    vec4 sm0 = load_s1_v4(c_base + 0u);
    vec4 sm1 = load_s1_v4(c_base + 4u);
    vec4 sm2 = load_s1_v4(c_base + 8u);
    vec4 sm3 = load_s1_v4(c_base + 12u);

    float sx = sm0.x * in_x + (sm0.y * in_y + (sm0.z * d + sm0.w));
    float sy = sm1.x * in_x + (sm1.y * in_y + (sm1.z * d + sm1.w));
    float sz = sm2.x * in_x + (sm2.y * in_y + (sm2.z * d + sm2.w));
    float sw = sm3.x * in_x + (sm3.y * in_y + (sm3.z * d + sm3.w));

    float inv_sw = 1.0 / sw;
    float dref = sz * inv_sw;
    float k74 = s2f(b1 + 74u);
    float k75 = s2f(b1 + 75u);
    float da = sw * k74;
    float db = sw * k75;
    const vec2 csm_tex_size = vec2(textureSize(fs_img1, 0));
    const float csm_texel = 1.0 / max(csm_tex_size.x, 1.0);
    const float pcf_res_scale = 4096.0 * csm_texel;
    float uv_pad = (abs(k74) + abs(k75)) * pcf_res_scale + (1.5 * csm_texel);
    float u_c = sx * inv_sw;
    float v_c = sy * inv_sw;

    // Full 4-cascade 2x2 CSM quadrant bounds guard with automatic promotion (0 -> 1 -> 2 -> 3) (#46).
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
        sm0 = load_s1_v4(c_base + 0u);
        sm1 = load_s1_v4(c_base + 4u);
        sm2 = load_s1_v4(c_base + 8u);
        sm3 = load_s1_v4(c_base + 12u);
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

    // Reconstruct smooth view-space normal and FC_MatrixProj once for current & cascade-blend taps.
    bool has_smooth_n = false;
    float vis_cos = 1.0;
    vec3 N_vs = vec3(0.0, 0.0, 1.0);
    mat4 M_proj_rows = mat4(1.0);
    if (!csm_outside && !shadows_off && !rt_moon_full_only && dbg_mode != 1u && d < 0.9999) {
        const vec3 n_raw = textureLod(sampler2D(fs_gbuf_norm, fs_samp0), fs_in_attr1.xy, 0.0).rgb;
        const vec3 n_ws_u = n_raw * 2.0 - 1.0;
        const float n_len2 = dot(n_ws_u, n_ws_u);
        if (n_len2 > 0.01) {
            const vec3 N_ws = n_ws_u * inversesqrt(n_len2);
            const vec3 vm0 = vec3(s2f(b1 + 8u),  s2f(b1 + 9u),  s2f(b1 + 10u));
            const vec3 vm1 = vec3(s2f(b1 + 12u), s2f(b1 + 13u), s2f(b1 + 14u));
            const vec3 vm2 = vec3(s2f(b1 + 16u), s2f(b1 + 17u), s2f(b1 + 18u));
            const vec3 nv_u = vec3(dot(vm0, N_ws), dot(vm1, N_ws), dot(vm2, N_ws));
            const float nv_l2 = dot(nv_u, nv_u);
            if (nv_l2 > 0.01) {
                N_vs = nv_u * inversesqrt(nv_l2);
                const vec4 pr0 = load_s2_v4(b1 + 52u);
                const vec4 pr1 = load_s2_v4(b1 + 56u);
                const vec4 pr2 = load_s2_v4(b1 + 60u);
                const vec4 pr3 = load_s2_v4(b1 + 64u);
                M_proj_rows = transpose(mat4(pr0, pr1, pr2, pr3));
                has_smooth_n = true;
            }
        }
    }

    if (!csm_outside && !shadows_off && !rt_moon_full_only) {
        const vec2 tex_size = csm_tex_size;
        const float texel = csm_texel;
        const float da_s = da * pcf_res_scale;
        const float db_s = db * pcf_res_scale;
        const vec2 q_base = vec2(float(cascade & 1u) * 0.5, float(cascade >> 1u) * 0.5);
        const vec2 q_min = q_base + vec2(texel);
        const vec2 q_max = q_base + vec2(0.5 - texel);
        vec2 uv_c = vec2(u_c, v_c);
        float dref_c = dref;
        vec2 dz_duv = vec2(0.0);
        vis_cos = 0.0;
        float vis_sin = 0.0;

        if (has_smooth_n) {
            vec2 duv_n;
            float dz_n;
            if (ComputeSmoothNormalOffset(N_vs, sm0, sm1, sm2, sm3, M_proj_rows, cascade, texel,
                                          k_world_m, k_texel_scale, duv_n, dz_n, dz_duv, vis_cos,
                                          vis_sin)) {
                uv_c = clamp(uv_c + duv_n, q_min, q_max);
                dref_c = clamp(dref + dz_n, 0.0, 1.0);
            } else {
                has_smooth_n = false;
            }
        }

        if (dbg_mode == 2u) {
            // Visualize max(N.L, 0): verifies FC_MatrixView + G-Buffer normal aligns 1:1 with Sun.
            pcf_avg = has_smooth_n ? clamp(vis_cos, 0.0, 1.0) : 0.0;
        } else if (dbg_mode == 3u) {
            // Visualize sin(theta) grazing terminator mask.
            pcf_avg = has_smooth_n ? clamp(vis_sin, 0.0, 1.0) : 0.0;
        } else if (pcss_shadows && d < 0.9999) {
            const float c_scale = (cascade == 0u) ? 1.0
                                : ((cascade == 1u) ? 0.48
                                : ((cascade == 2u) ? 0.24 : 0.13));
            const float min_r = 0.75 * texel;
            const float max_r = max(min_r, (3.2 / 4096.0) * c_scale);
            const float search_r = max(min_r * 1.5, (4.0 / 4096.0) * c_scale);

            const uint blocker_taps = (cascade < 2u) ? 12u : 8u;
            const float b_rad = search_r * ((cascade < 2u) ? 1.15470054 : 1.41421356);
            const mat2 rot_b = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * b_rad;
            const float dref_occ = max(dref_c - 0.00024, 0.0);
            float blocker_sum = 0.0;
            float blocker_count = 0.0;
            for (uint i = 0u; i < blocker_taps; ++i) {
                vec2 suv = clamp(uv_c + rot_b * kVogel16[i], q_min, q_max);
                float z_occ = texelFetch(fs_img1, ivec2(suv * tex_size), 0).r;
                float rpdb_b = clamp(dot(dz_duv, suv - uv_c), -0.0025, 0.0025);
                if (z_occ < max(dref_occ + rpdb_b, 0.0)) {
                    blocker_sum += (z_occ - rpdb_b);
                    blocker_count += 1.0;
                }
            }

            if (blocker_count >= float(blocker_taps) - 0.5 &&
                (dref_c - (blocker_sum / blocker_count)) > 0.0008) {
                pcf_avg = 0.0;
            } else if (blocker_count > 0.5) {
                const float avg_blocker = blocker_sum / blocker_count;
                const float blocker_dist = max(dref_c - avg_blocker, 0.0);
                const float penumbra_t = clamp(blocker_dist * 22.0, 0.0, 1.0);
                const float filter_r = mix(min_r, max_r, penumbra_t);
                const float z_bias = clamp((filter_r - min_r) * 0.12, 0.0, 0.00024);
                const float dref_pcss = max(dref_c - z_bias, 0.0);
                const uint pcf_taps = (cascade < 2u) ? 16u : 10u;
                const float inv_ptaps = (cascade < 2u) ? (1.0 / 16.0) : (1.0 / 10.0);
                const float p_scale = filter_r * ((cascade < 2u) ? 0.70710678 : 0.89442719);
                const float ca45 = (rot_ca - rot_sa) * p_scale;
                const float sa45 = (rot_sa + rot_ca) * p_scale;
                const mat2 rot_p = mat2(ca45, sa45, -sa45, ca45);
                float pcss_sum = 0.0;
                for (uint i = 0u; i < pcf_taps; ++i) {
                    vec2 puv = clamp(uv_c + rot_p * kVogel16[i], q_min, q_max);
                    float rpdb_p = clamp(dot(dz_duv, puv - uv_c), -0.0025, 0.0025);
                    pcss_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1),
                                           vec3(puv, clamp(dref_pcss + rpdb_p, 0.0, 1.0)), 0.0);
                }
                pcf_avg = pcss_sum * inv_ptaps;
            } else {
                const float du_a = da_s * inv_sw;
                const float du_b = db_s * inv_sw;
                vec2 p0 = clamp(uv_c + vec2( du_b, -du_a), q_min, q_max);
                vec2 p1 = clamp(uv_c + vec2( du_a,  du_b), q_min, q_max);
                vec2 p2 = clamp(uv_c + vec2(-du_a, -du_b), q_min, q_max);
                vec2 p3 = clamp(uv_c + vec2(-du_b,  du_a), q_min, q_max);
                float s0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p0, clamp(dref_c + clamp(dot(dz_duv, p0 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
                float s1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p1, clamp(dref_c + clamp(dot(dz_duv, p1 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
                float s2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p2, clamp(dref_c + clamp(dot(dz_duv, p2 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
                float s3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p3, clamp(dref_c + clamp(dot(dz_duv, p3 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
                pcf_avg = (s0 + s1 + s2 + s3) * 0.25;
            }
        } else {
            const float du_a = da_s * inv_sw;
            const float du_b = db_s * inv_sw;
            vec2 p0 = clamp(uv_c + vec2( du_b, -du_a), q_min, q_max);
            vec2 p1 = clamp(uv_c + vec2( du_a,  du_b), q_min, q_max);
            vec2 p2 = clamp(uv_c + vec2(-du_a, -du_b), q_min, q_max);
            vec2 p3 = clamp(uv_c + vec2(-du_b,  du_a), q_min, q_max);
            float s0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p0, clamp(dref_c + clamp(dot(dz_duv, p0 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
            float s1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p1, clamp(dref_c + clamp(dot(dz_duv, p1 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
            float s2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p2, clamp(dref_c + clamp(dot(dz_duv, p2 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
            float s3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(p3, clamp(dref_c + clamp(dot(dz_duv, p3 - uv_c), -0.0025, 0.0025), 0.0, 1.0)), 0.0);
            pcf_avg = (s0 + s1 + s2 + s3) * 0.25;
            if (enhanced_shadows && d < 0.9999) {
                const float rad_step = length(vec2(du_a, du_b));
                if (rad_step > 0.0) {
                    const mat2 rot_e = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * (rad_step * 1.41421356);
                    float vogel_sum = pcf_avg * 4.0;
                    for (uint i = 0u; i < 8u; ++i) {
                        vec2 puv = clamp(uv_c + rot_e * kVogel16[i], q_min, q_max);
                        float rpdb_e = clamp(dot(dz_duv, puv - uv_c), -0.0025, 0.0025);
                        vogel_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1),
                                                vec3(puv, clamp(dref_c + rpdb_e, 0.0, 1.0)), 0.0);
                    }
                    pcf_avg = vogel_sum * (1.0 / 12.0);
                }
            }
        }

        // Merge dynamic-only Chr/Obj casters from CsmDynamicAtlas into cached Q2/Q3 BEFORE cascade
        // blending so dynamic shadows in C2/C3 never snap or wash out across split1/split2.
        if (dbg_mode < 2u && d < 0.9999 && (csm_dyn_mask & (1u << cascade)) != 0u &&
            pcf_avg > 0.001) {
            const float dyn_pcf = SampleCsmDynamic(
                cascade, vec2(u_c, v_c), dref, has_smooth_n, N_vs, sm0, sm1, sm2, sm3,
                M_proj_rows, k_world_m, k_texel_scale, rot_ca, rot_sa);
            pcf_avg = min(pcf_avg, dyn_pcf);
        }

        // Smooth cascade-boundary blending (with matching Smooth Normal-Offset Bias on next_c).
        if (dbg_mode < 2u && cascade < 3u && d < 0.9999) {
            const float c_far  = (cascade == 0u) ? split0 : ((cascade == 1u) ? split1 : split2);
            const float c_near = (cascade == 0u) ? 0.1    : ((cascade == 1u) ? split0 : split1);
            const float band   = max(0.08 * c_far, min(0.20 * (c_far - c_near), 1.25));
            if (band > 1e-3 && vz > (c_far - band)) {
                const float blend_t = smoothstep(c_far - band, c_far, vz);
                if (blend_t > 0.001) {
                    const uint next_c = cascade + 1u;
                    const uint n_base = b0 + ((next_c << 2u) + 4u) * 4u;
                    const vec4 n0 = load_s1_v4(n_base + 0u);
                    const vec4 n1 = load_s1_v4(n_base + 4u);
                    const vec4 n2 = load_s1_v4(n_base + 8u);
                    const vec4 n3 = load_s1_v4(n_base + 12u);
                    const float nsx = n0.x * in_x + (n0.y * in_y + (n0.z * d + n0.w));
                    const float nsy = n1.x * in_x + (n1.y * in_y + (n1.z * d + n1.w));
                    const float nsz = n2.x * in_x + (n2.y * in_y + (n2.z * d + n2.w));
                    const float nsw = n3.x * in_x + (n3.y * in_y + (n3.z * d + n3.w));
                    const float inv_nsw = 1.0 / nsw;
                    const vec2 raw_nuv = vec2(nsx * inv_nsw, nsy * inv_nsw);
                    const float raw_ndref = nsz * inv_nsw;
                    vec2 nuv = raw_nuv;
                    float ndref = raw_ndref;
                    const vec2 nq_base = vec2(float(next_c & 1u) * 0.5, float(next_c >> 1u) * 0.5);
                    const vec2 nq_min = nq_base + vec2(uv_pad);
                    const vec2 nq_max = nq_base + vec2(0.5 - uv_pad);
                    if (nuv.x > nq_min.x && nuv.x < nq_max.x && nuv.y > nq_min.y && nuv.y < nq_max.y &&
                        ndref > 0.0 && ndref < 1.0) {
                        if (has_smooth_n) {
                            vec2 n_duv;
                            float n_dz;
                            vec2 n_grad;
                            float nc_c, nc_s;
                            if (ComputeSmoothNormalOffset(N_vs, n0, n1, n2, n3, M_proj_rows, next_c,
                                                          texel, k_world_m, k_texel_scale, n_duv,
                                                          n_dz, n_grad, nc_c, nc_s)) {
                                nuv = clamp(nuv + n_duv, nq_min, nq_max);
                                ndref = clamp(ndref + n_dz, 0.0, 1.0);
                            }
                        }
                        const float nda = k74 * pcf_res_scale;
                        const float ndb = k75 * pcf_res_scale;
                        float ns0 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(nuv + vec2( ndb, -nda), nq_min, nq_max), ndref), 0.0);
                        float ns1 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(nuv + vec2( nda,  ndb), nq_min, nq_max), ndref), 0.0);
                        float ns2 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(nuv + vec2(-nda, -ndb), nq_min, nq_max), ndref), 0.0);
                        float ns3 = textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(clamp(nuv + vec2(-ndb,  nda), nq_min, nq_max), ndref), 0.0);
                        float next_pcf = (ns0 + ns1 + ns2 + ns3) * 0.25;
                        if (pcss_shadows || enhanced_shadows) {
                            const float n_rad = (next_c == 1u) ? (1.6 / 4096.0)
                                              : ((next_c == 2u) ? (0.9 / 4096.0) : (0.5 / 4096.0));
                            const mat2 rot_n = mat2(rot_ca, rot_sa, -rot_sa, rot_ca) * max(n_rad, 0.85 * csm_texel);
                            float v_sum = next_pcf * 4.0;
                            for (uint i = 0u; i < 4u; ++i) {
                                vec2 puv = clamp(nuv + rot_n * kVogel16[i * 2u], nq_min, nq_max);
                                v_sum += textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(puv, ndref), 0.0);
                            }
                            next_pcf = v_sum * (1.0 / 8.0);
                        }
                        if ((csm_dyn_mask & (1u << next_c)) != 0u && next_pcf > 0.001) {
                            const float next_dyn_pcf = SampleCsmDynamic(
                                next_c, raw_nuv, raw_ndref, has_smooth_n, N_vs, n0, n1, n2, n3,
                                M_proj_rows, k_world_m, k_texel_scale, rot_ca, rot_sa);
                            next_pcf = min(next_pcf, next_dyn_pcf);
                        }
                        const float margin = min(min(nuv.x - nq_min.x, nq_max.x - nuv.x),
                                                 min(nuv.y - nq_min.y, nq_max.y - nuv.y));
                        const float edge_ok = smoothstep(0.0, 4.0 * csm_texel, margin);
                        pcf_avg = mix(pcf_avg, next_pcf, blend_t * edge_ok);
                    }
                }
            }
        }
    }

    if (dbg_mode < 2u && enhanced_shadows && !rt_moon_active && d < 0.9999) {
        float contact_fade = 1.0 - smoothstep(10.0, 22.0, dist);
        if (has_smooth_n) {
            contact_fade *= smoothstep(0.06, 0.20, vis_cos);
        }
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
    if (rt_moon_active && dbg_mode < 2u && d < 0.9999 && dist < 190.0) {
        const float rt_vis =
            clamp(textureLod(sampler2D(fs_rt_moon_vis, fs_samp0), fs_in_attr1.xy, 0.0).r, 0.0, 1.0);
        out_a = mix(rt_vis, out_a, smoothstep(172.0, 190.0, dist));
    }

    float f255   = fract(d * 255.0);
    float f65025 = fract(d * 65025.0);
    frag_color0 = vec4(f65025, f255 - f65025 * 0.00392156886, d - f255 * 0.00392156886, out_a);
}
