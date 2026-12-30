#version 460
#extension GL_EXT_samplerless_texture_functions : require
precision highp float;
precision highp int;

// Bloodborne Native GLSL 460 — 0xd92266b9 (Deferred 4-Directional-Light PBR + Translucency + Cloud/Shadow Tint)
layout(early_fragment_tests) in;
layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;

layout(location = 0) out mediump vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;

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

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { float data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;
layout(set = 0, binding = 2, std430) readonly buffer ssbo_3_buf { uint data[]; } ssbo_3;

layout(set = 0, binding = 3) uniform texture2D fs_img0;
layout(set = 0, binding = 4) uniform texture2D fs_img1;
layout(set = 0, binding = 5) uniform texture2D fs_img2;
layout(set = 0, binding = 6) uniform texture2D fs_img3;
layout(set = 0, binding = 7) uniform texture2D fs_img4;
layout(set = 0, binding = 8) uniform sampler fs_samp0;
layout(set = 0, binding = 9) uniform sampler fs_samp1;

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
float s3f(uint i) { return uintBitsToFloat(ssbo_3.data[i]); }
vec4 load_s1_v4(uint i) { return vec4(ssbo_1.data[i], ssbo_1.data[i + 1u], ssbo_1.data[i + 2u], ssbo_1.data[i + 3u]); }
vec4 load_s2_v4(uint i) { return vec4(s2f(i), s2f(i + 1u), s2f(i + 2u), s2f(i + 3u)); }

mediump float schlick5(mediump float cos_theta) {
    mediump float t = 1.0 - clamp(cos_theta, 0.0, 1.0);
    mediump float t2 = t * t;
    return t2 * t2 * t;
}

mediump float pow32_clamped(mediump float x) {
    mediump float p = clamp(x, 0.0, 1.0);
    p *= p;
    p *= p;
    p *= p;
    p *= p;
    return p * p;
}

void main() {
    vec2 uv = fs_in_attr1_p.xy;
    float depth = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0).x;
    if (depth >= 0.999999) {
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    uint u0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(u0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(u0, 8, 8) >> 2u;
    uint d2 = bitfieldExtract(u0, 16, 8) >> 2u;

    vec4 tex_spec = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0);
    vec4 tex_nrm  = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0);
    vec4 tex_mat  = textureLod(sampler2D(fs_img2, fs_samp0), uv, 0.0);
    mediump vec4 tex_sh   = textureLod(sampler2D(fs_img4, fs_samp1), uv, 0.0);

    vec3 N_unorm = fma(vec3(2.0), tex_nrm.xyz, vec3(-1.0));
    vec3 N = N_unorm * safe_rsq(dot(N_unorm, N_unorm));

    vec4 clip_p = vec4(fs_in_attr0_p.xy, depth, 1.0);
    float inv_w = 1.0 / dot(load_s2_v4(d1 + 12u), clip_p);
    vec3 pos_v = vec3(
        dot(load_s2_v4(d1 + 0u), clip_p),
        dot(load_s2_v4(d1 + 4u), clip_p),
        dot(load_s2_v4(d1 + 8u), clip_p)
    ) * inv_w;

    vec3 r0 = vec3(s2f(d1 + 32u), s2f(d1 + 33u), s2f(d1 + 34u));
    vec3 r1 = vec3(s2f(d1 + 36u), s2f(d1 + 37u), s2f(d1 + 38u));
    vec3 r2 = vec3(s2f(d1 + 40u), s2f(d1 + 41u), s2f(d1 + 42u));
    vec3 view_vec = -vec3(dot(r0, pos_v), dot(r1, pos_v), dot(r2, pos_v));
    vec3 V = view_vec * safe_rsq(dot(view_vec, view_vec));

    uint lset_idx = uint(int(255.0 * tex_spec.w));
    uint lbase = lset_idx * 18u;
    uint sb1 = lset_idx * 72u + d0;

    vec4 L0 = load_s1_v4(sb1 + 0u);
    vec4 L1 = load_s1_v4((lbase + 1u) * 4u + d0);
    vec3 L0_dir = L0.xyz;
    vec3 L1_dir = L1.xyz;
    mediump vec3 D0 = load_s1_v4((lbase + 4u) * 4u + d0).xyz;
    mediump vec3 D1 = load_s1_v4((lbase + 5u) * 4u + d0).xyz;
    mediump vec4 sh_w = load_s1_v4((lbase + 17u) * 4u + d0);

    // Byte 0 of buf_offsets2.y (`buf_offsets[36]`): dev test baked/fill light attenuation
    // (0 = 100% vanilla default; 255 = 0% unshadowed L1..L3 fill lights while keeping real L0 Moon/Sun).
    const mediump float baked_scale =
        1.0 - float(push_data.buf_offsets2.y & 0xFFu) * (1.0 / 255.0);
    mediump float sh0 = fma(sh_w.x, -1.0 + tex_sh.x, 1.0);
    mediump float sh1 = fma(sh_w.y, -1.0 + sh0, 1.0) * baked_scale;
    mediump float sh2 = fma(sh_w.z, -1.0 + sh0, 1.0) * baked_scale;
    mediump float sh3 = fma(sh_w.w, -1.0 + sh0, 1.0) * baked_scale;

    mediump vec3 c_mod = vec3(s3f(d2 + 76u), s3f(d2 + 77u), s3f(d2 + 78u));
    // Bit 5 of buf_offsets[38] (bit 21 of buf_offsets2.y): upstream Sun/Moon alignment active.
    // Release stale 2015 baked DOL1.w static sun shadow (`tex_sh.z`) wherever live aligned CSM /
    // RT Moon Shadow (`tex_sh.w`) is lit, while keeping `tex_sh.z` intact inside shadowed regions
    // (preserves deep dark indoor roofs with zero light leak and keeps SSAO/RTAO + Baked AO intact).
    const bool align_sun_moon = ((push_data.buf_offsets2.y >> 21u) & 1u) != 0u;
    const mediump float eff_baked_z = align_sun_moon ? mix(tex_sh.z, 1.0, tex_sh.w) : tex_sh.z;
    mediump vec3 sh_mod = eff_baked_z * (tex_sh.w * c_mod + (vec3(1.0) - c_mod));

    mediump vec3 spec_rgb = tex_spec.xyz;
    mediump vec3 spec_sq = spec_rgb * spec_rgb;
    mediump float trans = 10.0 * tex_mat.y;
    mediump float ndotl0_raw = dot(L0_dir, N);
    mediump float ndotl1_raw = dot(L1_dir, N);

    mediump vec3 diff_acc;
    if (trans > 0.0) {
        mediump float rim = max(0.0, 1.0 + dot(V, N));
        mediump float rim_term = 0.25 * (rim * rim);
        mediump float inv_wrap = 1.0 / fma(2.0, trans, 1.0);
        mediump float w0 = max(0.0, trans + ndotl0_raw) * inv_wrap;
        mediump float w1 = max(0.0, trans + ndotl1_raw) * inv_wrap;
        mediump vec3 base_d = (sh0 * (D0 * w0)) * sh_mod + sh1 * (D1 * w1);
        mediump float b0 = pow32_clamped(dot(L0_dir, -V)) * rim_term;
        mediump float b1 = pow32_clamped(dot(L1_dir, -V)) * rim_term;
        // Gate backlit sun/sky transmission by CSM shadow + cave/AO occlusion (`tex_sh.x` / `sh_mod`)
        // so flowers and foliage in shadowed caves do not glow bright orange when looking up toward the sky.
        mediump float back_sh0 = sh0 * tex_sh.x;
        mediump float back_sh1 = sh1 * tex_sh.z;
        diff_acc = ((trans * (D1 * b1)) * back_sh1) + ((((trans * (D0 * b0)) * back_sh0) * sh_mod) + base_d);
    } else {
        mediump float nl0 = clamp(ndotl0_raw, 0.0, 1.0);
        mediump float nl1 = clamp(ndotl1_raw, 0.0, 1.0);
        diff_acc = (((-spec_sq * nl0) + nl0) * (D0 * sh0)) * sh_mod
                 + (D1 * sh1) * ((-spec_sq * nl1) + nl1);
    }

    mediump float h_fade0 = clamp(ndotl0_raw * 16.0, 0.0, 1.0);
    mediump float h_fade1 = clamp(ndotl1_raw * 16.0, 0.0, 1.0);
    uint mask_base = (lbase + 16u) * 4u + d0;
    bool has_l2 = (0u < floatBitsToUint(ssbo_1.data[mask_base]));
    bool has_l3 = (0u < floatBitsToUint(ssbo_1.data[mask_base + 1u]));

    float exp_g = 1.0;
    float exp_g_s = 0.0100021362;
    if ((h_fade0 > 0.0 && sh0 > 0.0) || (h_fade1 > 0.0 && sh1 > 0.0) || has_l2 || has_l3) {
        exp_g = exp2(13.0 * tex_mat.x);
        exp_g_s = exp_g * 0.0100021362;
    }

    mediump vec3 spec_acc = vec3(0.0);
    if (h_fade0 > 0.0 && sh0 > 0.0) {
        vec3 H0_raw = V + L0_dir;
        vec3 H0 = H0_raw * safe_rsq(dot(H0_raw, H0_raw));
        float nh0 = clamp(dot(H0, N), 0.0, 1.0);
        if (nh0 > 0.0) {
            mediump vec3 S0 = load_s1_v4((lbase + 8u) * 4u + d0).xyz;
            float sp_e0 = max(1.0, (L0.w * exp_g) * (1.0 / (exp_g_s + L0.w)));
            float bl0 = exp2(sp_e0 * log2(nh0)) * (sp_e0 * 0.125 + 0.25);
            mediump float fr0 = schlick5(dot(V, H0));
            spec_acc += (sh_mod * (h_fade0 * (bl0 * (sh0 * S0)))) * ((-fr0 * spec_sq) + (spec_sq + fr0));
        }
    }
    if (h_fade1 > 0.0 && sh1 > 0.0) {
        vec3 H1_raw = V + L1_dir;
        vec3 H1 = H1_raw * safe_rsq(dot(H1_raw, H1_raw));
        float nh1 = clamp(dot(H1, N), 0.0, 1.0);
        if (nh1 > 0.0) {
            mediump vec3 S1 = load_s1_v4((lbase + 9u) * 4u + d0).xyz;
            float sp_e1 = max(1.0, (L1.w * exp_g) * (1.0 / (exp_g_s + L1.w)));
            float bl1 = exp2(sp_e1 * log2(nh1)) * (0.125 * sp_e1 + 0.25);
            mediump float fr1 = schlick5(dot(V, H1));
            spec_acc += ((-fr1 * spec_sq) + (spec_sq + fr1)) * (h_fade1 * (bl1 * (sh1 * S1)));
        }
    }

    if (has_l2) {
        vec4 L2 = load_s1_v4((lbase + 2u) * 4u + d0);
        vec3 L2_dir = L2.xyz;
        mediump vec3 D2 = load_s1_v4((lbase + 6u) * 4u + d0).xyz;
        mediump float hemi2 = fma(0.5, dot(L2_dir, N), 0.5);
        mediump float nl2 = clamp(hemi2 * hemi2, 0.0, 1.0);
        diff_acc += (sh2 * D2) * ((-spec_sq * nl2) + nl2);

        if (sh2 > 0.0) {
            vec3 H2_raw = V + L2_dir;
            vec3 H2 = H2_raw * safe_rsq(dot(H2_raw, H2_raw));
            float nh2 = clamp(dot(H2, N), 0.0, 1.0);
            if (nh2 > 0.0) {
                mediump vec3 S2 = load_s1_v4((lbase + 10u) * 4u + d0).xyz;
                float sp_e2 = max(1.0, (exp_g * L2.w) * (1.0 / (exp_g_s + L2.w)));
                float bl2 = exp2(sp_e2 * log2(nh2)) * (0.125 * sp_e2 + 0.25);
                mediump float fr2 = schlick5(dot(V, H2));
                spec_acc += (bl2 * (sh2 * S2)) * ((-fr2 * spec_sq) + (spec_sq + fr2));
            }
        }
    }

    if (has_l3) {
        vec4 L3 = load_s1_v4((lbase + 3u) * 4u + d0);
        vec3 L3_dir = L3.xyz;
        mediump vec3 D3 = load_s1_v4((lbase + 7u) * 4u + d0).xyz;
        mediump float hemi3 = fma(0.5, dot(L3_dir, N), 0.5);
        mediump float nl3 = clamp(hemi3 * hemi3, 0.0, 1.0);
        diff_acc += (sh3 * D3) * ((-spec_sq * nl3) + nl3);

        if (sh3 > 0.0) {
            vec3 H3_raw = V + L3_dir;
            vec3 H3 = H3_raw * safe_rsq(dot(H3_raw, H3_raw));
            float nh3 = clamp(dot(H3, N), 0.0, 1.0);
            if (nh3 > 0.0) {
                mediump vec3 S3 = load_s1_v4((lbase + 11u) * 4u + d0).xyz;
                float sp_e3 = max(1.0, (exp_g * L3.w) * (1.0 / (exp_g_s + L3.w)));
                float bl3 = exp2(sp_e3 * log2(nh3)) * (0.125 * sp_e3 + 0.25);
                mediump float fr3 = schlick5(dot(V, H3));
                spec_acc += (bl3 * (sh3 * S3)) * ((-fr3 * spec_sq) + (spec_sq + fr3));
            }
        }
    }

    if (dot(spec_acc, spec_acc) > 0.0 && ((push_data.buf_offsets2.y >> 24u) & 0x01u) != 0u) {
        // Lagarde / Frostbite Specular Micro-Occlusion for directional sun/moon lighting
        float raw_ao = clamp(float(eff_baked_z), 0.0, 1.0);
        float ndotv = clamp(dot(V, N), 0.0, 1.0);
        float spec_ao = clamp(exp2(log2(max(ndotv + raw_ao, 1e-6)) * exp2(fma(16.0, tex_mat.x, -17.0))) - 1.0 + raw_ao, 0.0, 1.0);
        mediump float ao_scale = mix(1.0, spec_ao / max(raw_ao, 1e-4), 0.80);
        spec_acc *= ao_scale;
    }

    frag_color1 = vec4(spec_acc, 1.0);
    frag_color0 = vec4(diff_acc, 1.0);
}
