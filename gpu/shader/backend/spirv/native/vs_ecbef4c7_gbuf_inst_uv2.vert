#version 460
// Native Vulkan 1.3 GLSL adaptation of VS 0x00000000ecbef4c7 (G-Buffer instanced 2-UV/blend mesh VS, 50 draws/frame)

layout(location = 0) in vec4 vs_in_attr0;
layout(location = 1) in uvec4 vs_in_attr1;
layout(location = 2) in uvec4 vs_in_attr2;
layout(location = 3) in vec4 vs_in_attr3;
layout(location = 4) in ivec4 vs_in_attr4;
layout(location = 5) in ivec4 vs_in_attr5;

layout(location = 0) out vec4 out_attr0;
layout(location = 1) out vec4 out_attr1;
layout(location = 2) out vec4 out_attr2;
layout(location = 3) out vec4 out_attr3;
layout(location = 4) out vec4 out_attr4;
layout(location = 5) out vec4 out_attr5;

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

layout(set = 0, binding = 0, std430) readonly buffer ssbo_8_buf { uint data[]; } ssbo_8;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_9_buf { float data[]; } ssbo_9;
layout(set = 0, binding = 2, std430) readonly buffer ssbo_10_buf { float data[]; } ssbo_10;
layout(set = 0, binding = 3, std430) readonly buffer ssbo_11_buf { uint data[]; } ssbo_11;

void main() {
    const uint inst_idx = uint(gl_InstanceIndex);
    const vec4 pos_in = vs_in_attr0;
    const uvec4 nrm_u = vs_in_attr1;
    const uvec4 tan_u = vs_in_attr2;
    const vec4 col_in = vs_in_attr3;
    const vec4 uv_in = vec4(vs_in_attr4) * 0.00048828125;
    const vec2 uv2_in = vec2(vs_in_attr5.xy) * 0.00048828125;

    const vec3 n_in = (vec3(nrm_u.xyz) - 127.0) * 0.00787401572;
    const vec4 t_in = (vec4(tan_u) - 127.0) * 0.00787401572;

    const uvec4 bo0 = push_data.buf_offsets0;
    const uint d7 = (bo0.y >> 24u) >> 2u;
    const uint d8 = (bo0.z & 0xFFu) >> 2u;
    const uint d9 = ((bo0.z >> 8u) & 0xFFu) >> 2u;
    const uint d10 = ((bo0.z >> 16u) & 0xFFu) >> 2u;

    const uint i13 = inst_idx * 13u;
    const uint base_bone = floatBitsToUint(ssbo_9.data[(i13 + 5u) * 4u + d8]);
    const uint bone = nrm_u.w + base_bone;
    const uint r0 = bone * 12u + d9;
    const uint r1 = (bone * 3u + 1u) * 4u + d9;
    const uint r2 = (bone * 3u + 2u) * 4u + d9;

    const vec4 m0 = vec4(ssbo_10.data[r0 + 0u], ssbo_10.data[r0 + 1u], ssbo_10.data[r0 + 2u], ssbo_10.data[r0 + 3u]);
    const vec4 m1 = vec4(ssbo_10.data[r1 + 0u], ssbo_10.data[r1 + 1u], ssbo_10.data[r1 + 2u], ssbo_10.data[r1 + 3u]);
    const vec4 m2 = vec4(ssbo_10.data[r2 + 0u], ssbo_10.data[r2 + 1u], ssbo_10.data[r2 + 2u], ssbo_10.data[r2 + 3u]);

    const float wx = ((pos_in.x * m0.x) + (pos_in.y * m0.y)) + (pos_in.z * m0.z) + m0.w;
    const float wy = ((pos_in.x * m1.x) + (pos_in.y * m1.y)) + (pos_in.z * m1.z) + m1.w;
    const float wz = ((pos_in.x * m2.x) + (pos_in.y * m2.y)) + (pos_in.z * m2.z) + m2.w;

    const float nx = (n_in.x * m0.x) + (n_in.y * m0.y) + (n_in.z * m0.z);
    const float ny = (n_in.x * m1.x) + (n_in.y * m1.y) + (n_in.z * m1.z);
    const float nz = (n_in.x * m2.x) + (n_in.y * m2.y) + (n_in.z * m2.z);

    const float tx = (t_in.x * m0.x) + (t_in.y * m0.y) + (t_in.z * m0.z);
    const float ty = (t_in.x * m1.x) + (t_in.y * m1.y) + (t_in.z * m1.z);
    const float tz = (t_in.x * m2.x) + (t_in.y * m2.y) + (t_in.z * m2.z);

    const float rx = wx - uintBitsToFloat(ssbo_8.data[d7 + 183u]);
    const float ry = wy - uintBitsToFloat(ssbo_8.data[d7 + 187u]);
    const float rz = wz - uintBitsToFloat(ssbo_8.data[d7 + 191u]);

    const float cx = (rx * uintBitsToFloat(ssbo_8.data[d7 + 200u])) + ((ry * uintBitsToFloat(ssbo_8.data[d7 + 201u])) + ((rz * uintBitsToFloat(ssbo_8.data[d7 + 202u])) + uintBitsToFloat(ssbo_8.data[d7 + 203u])));
    const float cy = (rx * uintBitsToFloat(ssbo_8.data[d7 + 204u])) + ((ry * uintBitsToFloat(ssbo_8.data[d7 + 205u])) + ((rz * uintBitsToFloat(ssbo_8.data[d7 + 206u])) + uintBitsToFloat(ssbo_8.data[d7 + 207u])));
    const float cz = (rx * uintBitsToFloat(ssbo_8.data[d7 + 208u])) + ((ry * uintBitsToFloat(ssbo_8.data[d7 + 209u])) + ((rz * uintBitsToFloat(ssbo_8.data[d7 + 210u])) + uintBitsToFloat(ssbo_8.data[d7 + 211u])));
    const float cw = (rx * uintBitsToFloat(ssbo_8.data[d7 + 212u])) + ((ry * uintBitsToFloat(ssbo_8.data[d7 + 213u])) + ((rz * uintBitsToFloat(ssbo_8.data[d7 + 214u])) + uintBitsToFloat(ssbo_8.data[d7 + 215u])));

    vec4 clip_pos = vec4(cx, cy, cz, cw);

    const float u0 = (uv_in.x * uintBitsToFloat(ssbo_11.data[d10 + 0u])) + uintBitsToFloat(ssbo_11.data[d10 + 2u]);
    const float v0 = (uv_in.y * uintBitsToFloat(ssbo_11.data[d10 + 1u])) + uintBitsToFloat(ssbo_11.data[d10 + 3u]);

    const uint uv_base = (i13 + 3u) * 4u + d8;
    const float u1 = fma(uv_in.z, ssbo_9.data[uv_base + 0u], ssbo_9.data[uv_base + 2u]);
    const float v1 = fma(uv_in.w, ssbo_9.data[uv_base + 1u], ssbo_9.data[uv_base + 3u]);
    const float u2 = (uv2_in.x * uintBitsToFloat(ssbo_11.data[d10 + 12u])) + uintBitsToFloat(ssbo_11.data[d10 + 14u]);
    const float v2 = (uv2_in.y * uintBitsToFloat(ssbo_11.data[d10 + 13u])) + uintBitsToFloat(ssbo_11.data[d10 + 15u]);

    out_attr0 = vec4(nx, ny, nz, float(inst_idx));
    out_attr1 = vec4(tx, ty, tz, t_in.w);
    out_attr2 = col_in;
    out_attr3 = vec4(u0, v0, u2, v2);
    out_attr4 = clip_pos;
    out_attr5 = vec4(u1, v1, 0.0, 1.0);

    const uint mp = push_data.motion_param;
    if (mp != 0u) {
        const float lim_x = float(mp >> 16u) * 1.52590219e-05;
        const float lim_y = float((mp & 65532u) >> 2u) * 6.10388818e-05;
        const bool full_band = (mp & 2u) != 0u;
        const bool flip_y = (mp & 1u) != 0u;
        const float abs_w = abs(clip_pos.w);
        const float sy = flip_y ? clip_pos.y : -clip_pos.y;
        const bool cond_y_gt = sy > (abs_w * (full_band ? -0.95 : -0.30));
        const float abs_y = abs(clip_pos.y);
        const bool out_y = abs_y >= (abs_w * (lim_y - 0.003));
        const float abs_x = abs(clip_pos.x);
        const bool out_x = abs_x >= (abs_w * (lim_x - 0.003));
        const bool both_out = out_x && out_y;
        const bool in_x_max = abs_x <= (abs_w * (lim_x + 0.008));
        if (both_out || (cond_y_gt && out_x && in_x_max)) {
            clip_pos.x = (clip_pos.x * abs_w) / abs_x;
        }
        if (both_out) {
            clip_pos.y = (clip_pos.y * abs_w) / abs_y;
        }
    }
    gl_Position = clip_pos;
}
