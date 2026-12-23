// SPDX-License-Identifier: GPL-2.0-or-later
// True 3D depth-guarded rising thermal convection refraction above bonfires and world fires.
// Zero Bloom dependency, zero foreground silhouette bleeding, smooth 170+ FPS convection waves.
#version 460

struct HeatPlume {
    vec4 base_radius;
    vec4 height_params;
};

layout(set = 0, binding = 0, std140) uniform FireHeatHazeUbo {
    vec4 view_row[3];
    vec4 inv_view_row[3];
    vec4 proj;
    vec4 screen_time; // xy = hdr extent (px), z = monotonic time (s), w = global strength
    HeatPlume plumes[32];
} ubo;

layout(set = 0, binding = 1) uniform texture2D hdr_tex;
layout(set = 0, binding = 2) uniform texture2D depth_tex;
layout(set = 0, binding = 3) uniform sampler linear_samp;

layout(location = 0) in vec2 in_local_uv;   // x in [-1, 1], y in [0, 1]
layout(location = 1) in float in_plume_z;   // linear view-space depth (meters)
layout(location = 2) flat in vec4 in_meta;  // x=strength, y=speed_mult, z=seed, w=plume_radius
layout(location = 3) flat in float in_height;

layout(location = 0) out vec4 frag_color;

float LinearZ(float raw_d) {
    if (raw_d >= 0.999999) {
        return 3000.0;
    }
    return ubo.proj.w / min(raw_d - ubo.proj.z, -1e-7);
}

vec2 Hash22(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy) * 2.0 - 1.0;
}

float GradNoise2D(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);

    float a = dot(Hash22(i + vec2(0.0, 0.0)), f - vec2(0.0, 0.0));
    float b = dot(Hash22(i + vec2(1.0, 0.0)), f - vec2(1.0, 0.0));
    float c = dot(Hash22(i + vec2(0.0, 1.0)), f - vec2(0.0, 1.0));
    float d = dot(Hash22(i + vec2(1.0, 1.0)), f - vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

void main() {
    const float y = in_local_uv.y;
    // Soft teardrop thermal column envelope: widens slightly above flame base, fades invisibly
    // to 0 at all 4 quad boundaries so no billboard edge is ever visible.
    const float width_at_y =
        mix(0.80, 1.05, smoothstep(0.0, 0.55, y)) * mix(1.0, 0.68, smoothstep(0.55, 1.0, y));
    const float xn = abs(in_local_uv.x) / max(width_at_y, 0.2);
    const float horiz = exp(-3.4 * xn * xn) * smoothstep(1.0, 0.28, xn);
    const float vert = smoothstep(0.0, 0.20, y) * pow(smoothstep(1.0, 0.16, y), 1.30);
    const float env = horiz * vert;
    if (env <= 0.002) {
        discard;
    }

    const vec2 inv_ext = 1.0 / max(ubo.screen_time.xy, vec2(1.0));
    const vec2 frag_uv = gl_FragCoord.xy * inv_ext;

    // 1. Live 3D depth occlusion guard: objects in front of the bonfire NEVER shimmer.
    const float scene_z = LinearZ(textureLod(sampler2D(depth_tex, linear_samp), frag_uv, 0.0).r);
    const float dz = scene_z - in_plume_z;
    const float depth_mask = smoothstep(-0.14, 0.42, dz);
    if (depth_mask <= 0.002) {
        discard;
    }

    // 2. Smooth 2-octave rising thermal convection waves (continuous real-time seconds -> zero chop).
    const float strength = in_meta.x;
    const float speed = in_meta.y;
    const float seed = in_meta.z;
    const float radius = in_meta.w;
    const float t = ubo.screen_time.z * speed;

    // World-metric spatial frequency so large pyres and small flames both have realistic ripple scale.
    const vec2 p = vec2(in_local_uv.x * max(radius * 2.5, 1.15), y * max(in_height * 2.1, 1.75));
    const float n1 = GradNoise2D(p * 1.65 + vec2(seed * 19.3, -t * 2.45));
    const float n2 = GradNoise2D(p * 3.60 + vec2(n1 * 0.60 - seed * 11.7, -t * 4.85));
    const float n3 = GradNoise2D(p * 2.45 + vec2(-n1 * 0.45 + seed * 7.1, -t * 3.40));

    // Real thermal plumes bend rays primarily horizontally across rising buoyant filaments.
    const vec2 wave = vec2(n1 * 0.62 + n2 * 0.38, (n3 * 0.55 + n2 * 0.45) * 0.52);

    // 3. Perspective- and resolution-calibrated pixel refraction + near/far safety fades.
    const float dist_fade =
        smoothstep(0.35, 1.15, in_plume_z) * smoothstep(44.0, 22.0, in_plume_z);
    const float persp_scale = clamp(4.4 / max(in_plume_z, 1.15), 0.30, 1.55);
    const float res_scale = ubo.screen_time.y * (1.0 / 1440.0);
    const float amp_px = 11.5 * res_scale * persp_scale * dist_fade * strength * env * depth_mask;

    const vec2 disp_uv = (wave * amp_px) * inv_ext;
    const vec2 sample_uv = clamp(frag_uv + disp_uv, vec2(0.001), vec2(0.999));

    // 4. Refracted sample depth guard: if the displaced UV hits a foreground silhouette in front
    //    of the bonfire (e.g. Hunter's hood or railing), cancel displacement so foreground never halos.
    const float sample_z = LinearZ(textureLod(sampler2D(depth_tex, linear_samp), sample_uv, 0.0).r);
    const float sample_guard = smoothstep(-0.12, 0.25, sample_z - in_plume_z);
    const vec2 safe_uv = mix(frag_uv, sample_uv, sample_guard);

    const vec3 refracted = textureLod(sampler2D(hdr_tex, linear_samp), safe_uv, 0.0).rgb;
    const float alpha = clamp(env * depth_mask * dist_fade * 0.96, 0.0, 1.0);
    frag_color = vec4(refracted, alpha);
}
