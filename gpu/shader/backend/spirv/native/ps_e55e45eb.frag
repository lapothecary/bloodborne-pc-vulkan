#version 460
// Native GLSL replacement for 0xe55e45eb (Radial Light Shafts / God-Rays Pass)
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

layout(location = 1) in vec4 fs_in_attr0;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1) uniform texture2D fs_img0;
layout(set = 0, binding = 2) uniform sampler fs_samp0;

void main() {
    uint b0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2;

    int num_samples = int(ssbo_1.data[b0 + 66]);
    if (num_samples <= 0) {
        frag_color0 = vec4(0.0);
        return;
    }
    float decay     = uintBitsToFloat(ssbo_1.data[b0 + 60]);
    float weight    = uintBitsToFloat(ssbo_1.data[b0 + 61]);
    float density   = uintBitsToFloat(ssbo_1.data[b0 + 62]);
    float exposure  = uintBitsToFloat(ssbo_1.data[b0 + 63]);
    if (weight <= 0.0 || exposure <= 0.0) {
        frag_color0 = vec4(0.0);
        return;
    }
    vec2 light_pos  = vec2(uintBitsToFloat(ssbo_1.data[b0 + 68]),
                           uintBitsToFloat(ssbo_1.data[b0 + 69]));

    vec2 uv = fs_in_attr0.xy;
    vec2 step_uv = (uv - light_pos) * (density / float(num_samples));
    if (((push_data.buf_offsets2.y >> 24u) & 0x0Au) != 0u) {
        // Sub-step Jimenez Interleaved Gradient Noise phase jitter to eliminate radial step banding
        float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
        uv = clamp(uv - step_uv * (ign - 0.5), vec2(0.0), vec2(1.0));
    }

    // `step_uv` is constant per pixel (monotonic on both axes), so stepping `uv -= step_uv` and
    // clamping only the sampled coordinate breaks the loop-carried clamp dependency chain
    // identically to `uv = clamp(uv - step_uv, 0, 1)`.
    float cur_w = weight;
    vec4 acc = vec4(0.0);
    for (int i = 0; i < num_samples; ++i) {
        uv -= step_uv;
        vec2 suv = clamp(uv, vec2(0.0), vec2(1.0));
        vec4 s = textureLod(sampler2D(fs_img0, fs_samp0), suv, 0.0);
        acc += vec4(s.rgb * s.rgb, s.a) * cur_w;
        cur_w *= decay;
    }

    frag_color0 = vec4(max(acc.rgb, vec3(0.0)) * exposure, clamp(acc.a, 0.0, 1.0));
}
