#version 460
#extension GL_EXT_samplerless_texture_functions : require

layout(early_fragment_tests) in;

// Auxiliary data block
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

// G-Buffer Foliage (2-layer blend, dual TBN, detail + color bias + AO) — hash 0x52738b8a
layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;
layout(location = 2) in vec4 fs_in_attr2_p;
layout(location = 4) in vec4 fs_in_attr3_p;
layout(location = 5) in vec4 fs_in_attr4_p;
layout(location = 6) in vec4 fs_in_attr5_p;
layout(location = 7) in vec4 fs_in_attr6_p;
layout(location = 8) in vec4 fs_in_attr7_p;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out vec4 frag_color1;
layout(location = 2) out vec4 frag_color2;
layout(location = 3) out vec4 frag_color3;
layout(location = 4) out vec4 frag_color4;
layout(location = 5) out vec4 frag_color5;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;
layout(set = 0, binding = 2, std430) readonly buffer ssbo_3_buf { uint data[]; } ssbo_3;
layout(set = 0, binding = 3, std430) readonly buffer ssbo_4_buf { float data[]; } ssbo_4;
layout(set = 0, binding = 4, std430) readonly buffer ssbo_5_buf { uint data[]; } ssbo_5;
layout(set = 0, binding = 5, std430) readonly buffer ssbo_6_buf { uint data[]; } ssbo_6;
layout(set = 0, binding = 6, std430) readonly buffer ssbo_7_buf { uint data[]; } ssbo_7;

layout(set = 0, binding = 7) uniform texture2D fs_img0;
layout(set = 0, binding = 8) uniform texture2D fs_img1;
layout(set = 0, binding = 9) uniform texture2D fs_img2;
layout(set = 0, binding = 10) uniform texture2D fs_img3;
layout(set = 0, binding = 11) uniform texture2D fs_img4;
layout(set = 0, binding = 12) uniform texture2D fs_img5;
layout(set = 0, binding = 13) uniform texture2D fs_img6;
layout(set = 0, binding = 14) uniform texture2D fs_img7;
layout(set = 0, binding = 15) uniform texture2D fs_img8;
layout(set = 0, binding = 16) uniform texture2D fs_img9;
layout(set = 0, binding = 17) uniform texture2DArray fs_img10;
layout(set = 0, binding = 18) uniform texture2DArray fs_img11;
layout(set = 0, binding = 19) uniform texture2D fs_img12;
layout(set = 0, binding = 20) uniform sampler fs_samp0;
layout(set = 0, binding = 21) uniform sampler fs_samp1;
layout(set = 0, binding = 22) uniform sampler fs_samp2;
layout(set = 0, binding = 23) uniform sampler fs_samp3;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
float s3f(uint i) { return uintBitsToFloat(ssbo_3.data[i]); }
float s5f(uint i) { return uintBitsToFloat(ssbo_5.data[i]); }
float s6f(uint i) { return uintBitsToFloat(ssbo_6.data[i]); }
float s7f(uint i) { return uintBitsToFloat(ssbo_7.data[i]); }

vec4 load_s1_v4(uint i) { return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u)); }
vec4 load_s4_v4(uint i) { return vec4(ssbo_4.data[i], ssbo_4.data[i + 1u], ssbo_4.data[i + 2u], ssbo_4.data[i + 3u]); }

vec3 safe_normalize(vec3 v) {
    float l2 = dot(v, v);
    float rsq = (l2 > 0.0 && l2 <= 3.40282347e+38) ? inversesqrt(clamp(l2, 1.17549435e-38, 3.40282347e+38)) : 0.0;
    return v * rsq;
}
float schlick5(float x) { float x2 = x * x; return x2 * x2 * x; }

vec2 xform_uv2(uint base, vec2 uv) {
    return vec2(uv.x * s2f(base) + s2f(base + 2u), uv.y * s2f(base + 1u) + s2f(base + 3u));
}

vec3 cubemap_coords(vec3 r) {
    vec3 ar = abs(r);
    bool z_maj = (ar.z >= ar.x) && (ar.z >= ar.y);
    bool y_maj = (ar.y >= ar.x);
    float ma = z_maj ? (r.z * 2.0) : (y_maj ? (r.y * 2.0) : (r.x * 2.0));
    float inv_ma = 1.0 / max(abs(ma), 1e-30);
    float sc = z_maj ? ((r.z < 0.0) ? -r.x : r.x) : (y_maj ? r.x : ((r.x < 0.0) ? r.z : -r.z));
    float tc = z_maj ? -r.y : (y_maj ? ((r.y < 0.0) ? -r.z : r.z) : -r.y);
    float face = z_maj ? ((r.z < 0.0) ? 5.0 : 4.0) : (y_maj ? ((r.y < 0.0) ? 3.0 : 2.0) : ((r.x < 0.0) ? 1.0 : 0.0));
    float layer = fma(floor(face * 0.125), -2.0, face);
    return vec3(sc * inv_ma + 0.5, tc * inv_ma + 0.5, layer);
}

void main() {
    uint u0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(u0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(u0, 8, 8) >> 2u;
    uint d2 = bitfieldExtract(u0, 16, 8) >> 2u;
    uint d3 = bitfieldExtract(u0, 24, 8) >> 2u;
    uint u1 = push_data.buf_offsets0.y;
    uint d4 = bitfieldExtract(u1, 0, 8) >> 2u;
    uint d5 = bitfieldExtract(u1, 8, 8) >> 2u;
    uint d6 = bitfieldExtract(u1, 16, 8) >> 2u;

    vec2 uv0 = fs_in_attr4_p.xy;
    vec2 uv1 = fs_in_attr4_p.zw;
    float blend_w = fs_in_attr3_p.w;

    // Stage 1: Dual Normal maps -> Dual TBN -> N
    vec4 tex_nrm0 = texture(sampler2D(fs_img1, fs_samp1), xform_uv2(d1 + 12u, uv0));
    vec4 tex_nrm1 = texture(sampler2D(fs_img2, fs_samp1), xform_uv2(d1 + 40u, uv1));

    vec3 N_raw = safe_normalize(fs_in_attr0_p.xyz);
    bool front = gl_FrontFacing;
    vec3 N_vert = N_raw * (front ? 1.0 : -1.0);

    vec3 T0 = safe_normalize(fs_in_attr1_p.xyz);
    vec3 B0 = safe_normalize(cross(N_raw, T0) * fs_in_attr1_p.w);
    vec3 T1 = safe_normalize(fs_in_attr2_p.xyz);
    vec3 B1 = safe_normalize(cross(N_raw, T1) * fs_in_attr2_p.w);

    float nx0 = fma(2.0, tex_nrm0.x, -1.0) * fma(2.0, tex_nrm0.w, -1.0);
    float ny0 = fma(2.0, tex_nrm0.y, -1.0);
    float nz0 = sqrt(1.0 - clamp(nx0 * nx0 + ny0 * ny0, 0.0, 1.0));
    vec3 N0 = B0 * nx0 + T0 * ny0 + N_vert * nz0;

    float nx1 = fma(2.0, tex_nrm1.x, -1.0) * fma(2.0, tex_nrm1.w, -1.0);
    float ny1 = fma(2.0, tex_nrm1.y, -1.0);
    float nz1 = sqrt(1.0 - clamp(nx1 * nx1 + ny1 * ny1, 0.0, 1.0));
    vec3 N1 = B1 * nx1 + T1 * ny1 + N_vert * nz1;

    vec3 N = safe_normalize(blend_w * (N1 - N0) + N0);

    // Stage 2: View + Detail + Gloss + Cubemap IBL
    float inv_w = 1.0 / dot(load_s1_v4(d0 + 32u), fs_in_attr6_p);
    vec3 cam_pos = vec3(s1f(d0 + 183u), s1f(d0 + 187u), s1f(d0 + 191u));
    vec3 view_vec = vec3(
        -dot(load_s1_v4(d0 + 20u), fs_in_attr6_p) * inv_w + cam_pos.x,
        -dot(load_s1_v4(d0 + 24u), fs_in_attr6_p) * inv_w + cam_pos.y,
        -dot(load_s1_v4(d0 + 28u), fs_in_attr6_p) * inv_w + cam_pos.z
    );
    vec3 V = safe_normalize(view_vec);
    float NdotV = dot(N, V);
    vec3 R = -V + N * (NdotV * 2.0);
    float horizon = clamp(dot(R, N_vert) + 1.0, 0.0, 1.0);

    float detail_w = s3f(d2 + 24u);
    vec4 tex_detail0 = vec4(0.0, 0.0, 0.0, 1.0);
    vec2 tex_detail5 = vec2(0.0);
    if (detail_w != 0.0) {
        tex_detail0 = texture(sampler2D(fs_img0, fs_samp0), fs_in_attr7_p.xy);
        tex_detail5 = texture(sampler2D(fs_img5, fs_samp2), fs_in_attr7_p.xy).xy;
    }
    float tex_rgh0_x = texture(sampler2D(fs_img3, fs_samp2), xform_uv2(d1 + 8u, uv0)).x;
    float tex_rgh1_x = texture(sampler2D(fs_img4, fs_samp2), xform_uv2(d1 + 36u, uv1)).x;

    float rgh_mix = blend_w * (tex_rgh1_x - tex_rgh0_x) + tex_rgh0_x;
    float gloss_scale = s3f(d2 + 8u) * 0.00390625;
    float gloss = (detail_w * ((rgh_mix * tex_detail0.w + tex_detail5.x) - rgh_mix) + rgh_mix) * gloss_scale;

    uint inst_base = uint(fs_in_attr0_p.w * 1.00001526) * 13u;
    vec4 env_w = load_s4_v4((inst_base + 8u) * 4u + d3);
    float c_env0 = env_w.x * env_w.z;
    float c_env1 = fma(-env_w.x, env_w.y, env_w.y);
    vec3 env_col = vec3(0.0);
    if (horizon > 0.0 && (c_env0 != 0.0 || c_env1 != 0.0)) {
        float mip = min(6.0, 6.5 - gloss * 6.5);
        vec3 cube_tc = cubemap_coords(R);
        vec3 env0 = vec3(0.0);
        if (c_env0 != 0.0) {
            vec2 ht0 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img10, fs_samp3), 0).xy) * exp2(-ceil(clamp(mip, 0.0, 10.0))), vec2(1.0));
            env0 = textureLod(sampler2DArray(fs_img10, fs_samp3), vec3(clamp(cube_tc.xy, ht0, vec2(1.0) - ht0), cube_tc.z), mip).rgb;
        }
        vec3 env1 = vec3(0.0);
        if (c_env1 != 0.0) {
            vec2 ht1 = 0.5 / max(vec2(textureSize(sampler2DArray(fs_img11, fs_samp3), 0).xy) * exp2(-ceil(clamp(mip, 0.0, 10.0))), vec2(1.0));
            env1 = textureLod(sampler2DArray(fs_img11, fs_samp3), vec3(clamp(cube_tc.xy, ht1, vec2(1.0) - ht1), cube_tc.z), mip).rgb;
        }
        env_col = fma(vec3(c_env0), env0, c_env1 * env1) * (horizon * horizon);
    }

    // Stage 3: Specular + 2-Layer Albedo + Uniform-gated AO -> 6-MRT export
    vec2 uv_alb0 = xform_uv2(d1 + 0u, uv0);
    vec3 tex_spec0 = texture(sampler2D(fs_img6, fs_samp2), xform_uv2(d1 + 4u, uv0)).rgb;
    vec3 tex_spec1 = texture(sampler2D(fs_img7, fs_samp2), xform_uv2(d1 + 32u, uv1)).rgb;
    vec3 tex_alb1 = texture(sampler2D(fs_img8, fs_samp0), xform_uv2(d1 + 28u, uv1)).rgb;
    vec3 tex_alb0 = texture(sampler2D(fs_img9, fs_samp0), uv_alb0).rgb;
    bool use_alpha = (s3f(d2 + 22u) != 0.0);
    float tex_ao_x = use_alpha ? 0.0 : texture(sampler2D(fs_img12, fs_samp3), uv_alb0).x;

    bool mono0 = (tex_spec0.z == 0.0) && (tex_spec0.y == 0.0);
    bool mono1 = (tex_spec1.z == 0.0) && (tex_spec1.y == 0.0);
    vec3 spec0 = mono0 ? vec3(tex_spec0.x) : tex_spec0;
    vec3 spec1 = mono1 ? vec3(tex_spec1.x) : tex_spec1;
    vec3 spec_mix = blend_w * (spec1 - spec0) + spec0;
    float det5_sq = tex_detail5.y * tex_detail5.y;
    vec3 spec_col = detail_w * ((spec_mix * tex_detail0.w + det5_sq) - spec_mix) + spec_mix;

    float fresnel = clamp((1.0 + NdotV) * (1.0 + NdotV), 0.0, 1.0) * schlick5(1.0 - clamp(NdotV, 0.0, 1.0));
    vec3 spec_fresnel = (fresnel - fresnel * spec_col) * (gloss * gloss) + spec_col;
    vec3 spec_scale = vec3(s3f(d2 + 4u), s3f(d2 + 5u), s3f(d2 + 6u)) * s7f(d6 + 12u);

    vec4 sh_r = load_s4_v4((inst_base + 9u) * 4u + d3);
    vec4 sh_g = load_s4_v4((inst_base + 10u) * 4u + d3);
    vec4 sh_b = load_s4_v4((inst_base + 11u) * 4u + d3);
    float dr = dot(N, sh_r.xyz);
    float dg = dot(N, sh_g.xyz);
    float db = dot(N, sh_b.xyz);
    vec3 sh_amb = vec3(
        max(0.0, sh_r.w + dr),
        max(0.0, sh_g.w + dg),
        max(0.0, sh_b.w + db)
    );

    vec3 col_bias = vec3(s6f(d5 + 24u), s6f(d5 + 25u), s6f(d5 + 26u));
    vec3 alb0_sqrt = clamp(sqrt(tex_alb0) + col_bias, 0.0, 1.0);
    vec3 alb1_sqrt = clamp(col_bias + sqrt(tex_alb1), 0.0, 1.0);
    vec3 alb0_sq = alb0_sqrt * alb0_sqrt;
    vec3 alb1_sq = alb1_sqrt * alb1_sqrt;
    vec3 alb_mix = blend_w * (-alb0_sq + alb1_sq) + alb0_sq;
    vec3 albedo_tint = vec3(s3f(d2 + 0u), s3f(d2 + 1u), s3f(d2 + 2u));
    vec3 albedo = albedo_tint * ((detail_w * ((tex_detail0.w * alb_mix + tex_detail0.xyz) - alb_mix) + alb_mix) * fs_in_attr5_p.xyz);

    float alpha_out = ssbo_4.data[(inst_base + 7u) * 4u + 3u + d3];

    frag_color0 = vec4(fma(vec3(0.5), N, vec3(0.500488758)), use_alpha ? alpha_out : 0.0);
    frag_color1 = vec4(
        gloss_scale * gloss,
        0.100000001 * (s5f(d4 + 4u) * fs_in_attr3_p.y),
        ssbo_4.data[(inst_base + 12u) * 4u + d3],
        use_alpha ? alpha_out : (s3f(d2 + 56u) * 0.00392156886)
    );
    frag_color2 = vec4(albedo, use_alpha ? alpha_out : tex_ao_x);
    frag_color3 = vec4(
        sqrt(spec_col),
        use_alpha ? alpha_out : (0.00392156886 * float(floatBitsToUint(ssbo_4.data[(inst_base + 6u) * 4u + d3])))
    );
    frag_color4 = vec4(-spec_col * sh_amb + sh_amb, use_alpha ? alpha_out : 1.0);
    frag_color5 = vec4((spec_fresnel * env_col) * spec_scale, use_alpha ? alpha_out : env_w.w);
}
