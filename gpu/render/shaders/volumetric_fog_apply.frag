// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1.5 (v1.3.9-beta): Native Volumetric Froxel Fog — Pass 3 (HDR Scene Composite).
//
// Paired with `FULLSCREEN_VERT` (`location 0`: normalized `v_uv` in `[0, 1]`).
// Hardware premultiplied transmittance blend (`srcColor=ONE, dstColor=SRC_ALPHA, OP=ADD`; alpha untouched):
//   `hdr_rgb = inscatter.rgb + hdr_rgb * transmittance`
// Resolution-independent & DLSS/FSR/XeSS proxy-safe (strictly normalized UV sampling; 0 OpImageFetch!).
// Continuous across distant geometry <-> sky (`sky_inscatter_scale = 1.0`) so distant pillars, trees,
// and cathedral spires never exhibit cutout seams against the skybox.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture3D integrated_vol;
layout(set = 0, binding = 1) uniform texture2D depth_tex;
layout(set = 0, binding = 2) uniform sampler linear_samp;
layout(set = 0, binding = 3) uniform sampler point_samp;

layout(push_constant) uniform VolFogApplyPush {
    float proj_z_scale;
    float proj_z_offset;
    float near_z;
    float far_z;
    float inv_log_ratio;
    float sky_inscatter_scale;
    float sky_transmittance_weight;
    uint flags;
} pc;

void main() {
    const float depth = textureLod(sampler2D(depth_tex, point_samp), v_uv, 0.0).r;

    if (depth >= 0.999999) {
        // Sky pixels: continuous far-slice volumetric shafts/mist matching distant spires seamlessly.
        const vec4 fog = textureLod(sampler3D(integrated_vol, linear_samp), vec3(v_uv, 1.0), 0.0);
        const vec3 inscatter = max(fog.rgb, vec3(0.0)) * pc.sky_inscatter_scale;
        const float T = mix(1.0, clamp(fog.a, 0.0, 1.0), pc.sky_transmittance_weight);
        frag_color0 = vec4(inscatter, T);
        return;
    }

    // Exact CameraMotion linear view Z reconstruction (`d < proj_z_scale` in front -> z_v > 0).
    const float denom = min(depth - pc.proj_z_scale, -1e-8);
    const float z_v = pc.proj_z_offset / denom;
    if (!(z_v > 0.0)) {
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    float w = (z_v <= pc.near_z)
        ? 0.0
        : clamp(log(min(z_v, pc.far_z) / pc.near_z) * pc.inv_log_ratio, 0.0, 1.0);
    // Subtle sub-slice IGN Z-dither eliminates logarithmic slice banding on smooth slopes/floors.
    const float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    w = clamp(w + (ign - 0.5) * (0.35 / 64.0), 0.0, 1.0);

    const vec4 fog = textureLod(sampler3D(integrated_vol, linear_samp), vec3(v_uv, w), 0.0);

    // Smooth near-camera ramp prevents hard cutoff on geometry closer than `near_z` (`0.25m`).
    const float near_ramp = smoothstep(0.0, pc.near_z, z_v);
    const vec3 inscatter = max(fog.rgb, vec3(0.0)) * near_ramp;
    const float T = mix(1.0, clamp(fog.a, 0.0, 1.0), near_ramp);
    frag_color0 = vec4(inscatter, T);
}
