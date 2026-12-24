#version 460
// Zero-Copy Dual-Atlas CSM Dynamic Shadow Overlay — Fragment Shader.
// Evaluates dynamic-only Chr/Obj shadows from the 2048x2048 CsmDynamicAtlas (bound at fs_img1)
// strictly for Cascades 1..3 whose static geometry stays cached in-place inside live_csm_atlas.
// Blended into ps_f55643de's RT0 alpha channel via VK_BLEND_OP_MIN (colorWriteMask = eA),
// leaving RGB packed scene depth and Cascade 0 100% untouched.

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
layout(set = 0, binding = 3) uniform texture2D fs_img1; // CsmDynamicAtlas (2048x2048)
layout(set = 0, binding = 4) uniform sampler fs_samp0;
layout(set = 0, binding = 5) uniform samplerShadow fs_samp1;

void main() {
    const uint fx_bits = push_data.buf_offsets2.y >> 24u;
    if ((fx_bits & 0x40u) != 0u) {
        discard;
    }
    const uint dyn_mask = push_data.buf_offsets2.x & 0x0Cu;
    if (dyn_mask == 0u) {
        discard;
    }

    uint b0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2;
    uint b1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2;

    float d = textureLod(sampler2D(fs_img0, fs_samp0), fs_in_attr1.xy, 0.0).r;
    if (d >= 0.999999) {
        discard;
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
    float vz = (r2.x * in_x + (r2.y * in_y + (r2.z * d + r2.w))) * inv_w;

    float split0 = uintBitsToFloat(ssbo_1.data[b0 + 80u]);
    float split1 = uintBitsToFloat(ssbo_1.data[b0 + 81u]);
    float split2 = uintBitsToFloat(ssbo_1.data[b0 + 82u]);
    float band1  = max(0.08 * split1, min(0.20 * (split1 - split0), 1.25));
    if (vz <= (split1 - band1)) {
        discard; // Cascades 0 & 1 render 100% live full-res into live_csm_atlas
    }
    uint cascade = (vz > split2) ? 3u : 2u;
    if ((dyn_mask & (1u << cascade)) == 0u) {
        discard;
    }

    float vx = (r0.x * in_x + (r0.y * in_y + (r0.z * d + r0.w))) * inv_w;
    float vy = (r1.x * in_x + (r1.y * in_y + (r1.z * d + r1.w))) * inv_w;
    float dist = sqrt(vx * vx + (vy * vy + vz * vz));
    float fade_end   = uintBitsToFloat(ssbo_2.data[b1 + 72u]);
    float fade_scale = uintBitsToFloat(ssbo_2.data[b1 + 73u]);
    float fade = clamp((fade_end - dist) * fade_scale, 0.0, 1.0);
    if (fade <= 0.0) {
        discard;
    }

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
    float u_c = sx * inv_sw;
    float v_c = sy * inv_sw;
    float dref = sz * inv_sw;

    // Quadrant clamp matching live_csm_atlas 2x2 layout (Q1=[0.5,1]x[0,0.5], Q2=[0,0.5]x[0.5,1], Q3=[0.5,1]x[0.5,1]).
    const float qx0 = ((cascade & 1u) != 0u) ? 0.5 : 0.0;
    const float qy0 = ((cascade & 2u) != 0u) ? 0.5 : 0.0;
    const float texel = 1.0 / 2048.0;
    const float pad = 1.5 * texel;
    if (u_c < (qx0 + pad) || u_c > (qx0 + 0.5 - pad) ||
        v_c < (qy0 + pad) || v_c > (qy0 + 0.5 - pad) ||
        dref <= 0.0 || dref >= 1.0) {
        discard;
    }

    // Fast 4-tap rotated hardware bilinear PCF on 2048x2048 dynamic shadow atlas with tight
    // receiver bias to prevent grazing self-shadowing on distant 1024x1024 dynamic casters.
    const float dyn_dref = max(dref - 0.00018, 0.0);
    const float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    const float ang = ign * 6.28318530718;
    const float s = sin(ang);
    const float c = cos(ang);
    const float r = 0.85 * texel;
    const vec2 o0 = vec2( c * r,  s * r);
    const vec2 o1 = vec2(-s * r,  c * r);
    float pcf = 0.25 * (
        textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(u_c + o0.x, v_c + o0.y, dyn_dref), 0.0) +
        textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(u_c - o0.x, v_c - o0.y, dyn_dref), 0.0) +
        textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(u_c + o1.x, v_c + o1.y, dyn_dref), 0.0) +
        textureLod(sampler2DShadow(fs_img1, fs_samp1), vec3(u_c - o1.x, v_c - o1.y, dyn_dref), 0.0));
    if (pcf >= 0.999) {
        discard; // Fast reject: unshadowed by dynamic casters -> keep static shadow untouched
    }

    float enter_t = (vz < split1 && band1 > 1e-3)
                        ? smoothstep(split1 - band1, split1 - 0.45 * band1, vz)
                        : 1.0;
    float out_a = 1.0 - fade * enter_t * (1.0 - pcf);
    frag_color0 = vec4(0.0, 0.0, 0.0, out_a);
}
