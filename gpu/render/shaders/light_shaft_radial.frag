// SPDX-License-Identifier: GPL-2.0-or-later
// Pack #6: Half-Resolution FP16 Radial Light-Shaft Fragment Pass (`GXFfxLightShaftTexture.ppo`,
// ps 0xe55e45eb Pass 2).
// Runs purely on the Graphics pipeline (zero Graphics->Compute->Graphics queue WFI and full
// framebuffer DCC preservation), evaluating the exact N-tap radial blur at native input resolution
// (`1280x720` instead of 4x oversampling at `2560x1440`) with full unclipped FP16 HDR radiance.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 frag_color0;

layout(push_constant) uniform LightShaftPush {
    int num_samples;
    uint ign_enable;
    float decay;
    float weight;
    float density;
    float exposure;
    vec2 light_pos;
} pc;

layout(set = 0, binding = 0) uniform texture2D src_tex;
layout(set = 0, binding = 1) uniform sampler linear_clamp;

void main() {
    vec2 uv = in_uv;
    const vec2 step_uv = (uv - pc.light_pos) * (pc.density / float(pc.num_samples));
    if (pc.ign_enable != 0u) {
        const float ign =
            fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
        uv = clamp(uv - step_uv * (ign - 0.5), vec2(0.0), vec2(1.0));
    }

    // `step_uv` is constant per pixel (monotonic on both axes), so `linear_clamp` (ClampToEdge)
    // matches `uv = clamp(uv - step_uv, 0, 1)` bit-for-bit without a loop-carried clamp chain.
    float cur_w = pc.weight;
    vec4 acc = vec4(0.0);
    for (int i = 0; i < pc.num_samples; ++i) {
        uv -= step_uv;
        const vec4 s = textureLod(sampler2D(src_tex, linear_clamp), uv, 0.0);
        acc += vec4(s.rgb * s.rgb, s.a) * cur_w;
        cur_w *= pc.decay;
    }

    const float out_a = clamp(acc.a, 0.0, 1.0);
    const vec3 out_rgb = max(acc.rgb, vec3(0.0)) * (pc.exposure * out_a);
    frag_color0 = vec4(out_rgb, out_a);
}
