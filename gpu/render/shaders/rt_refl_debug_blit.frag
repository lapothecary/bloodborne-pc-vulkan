// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Developer Debug Visualization Blit for Hardware RT Reflections.
//   - debug_mode == 2: RT Reflections Only (denoised HDR reflection radiance; dark slate on dry)
//   - debug_mode == 3: Hit Distance & Fallback Mask:
//       * Cyan   = Hybrid SSR Hit (0 rayQueryEXT fired)
//       * Green  = Hardware RT Hit -> Smart Screen-Space HDR Reuse
//       * Orange = Hardware RT Hit -> Off-Screen / Disoccluded Analytical P_hit Shading
//       * Blue   = Sky / Moon Miss
//       * Brightness modulated by hit distance (brighter = close contact, darker = far)
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform texture2D tex_refl_final; // B10G11R11F
layout(set = 0, binding = 1) uniform texture2D tex_hist_curr;  // RGBA16F (.a = hit_dist_m)
layout(set = 0, binding = 2) uniform utexture2D tex_raw_aux;   // R8Uint ([7:6] = source tag)
layout(set = 0, binding = 3) uniform utexture2D tex_tile_mask; // R8Uint
layout(set = 0, binding = 4) uniform sampler samp_point;
layout(set = 0, binding = 5) uniform sampler samp_linear;

layout(push_constant) uniform RtReflDebugPush {
    uint debug_mode;       // 2 = Reflections Only, 3 = Hit Distance & Fallback Mask
    uint tile_dims_packed; // low16 = tile_w, high16 = tile_h
    float inv_w;
    float inv_h;
} pc;

void main() {
    const vec2 tile_dims = max(vec2(pc.tile_dims_packed & 0xFFFFu, pc.tile_dims_packed >> 16u), vec2(1.0));
    const vec2 px_f = floor(uv / max(vec2(pc.inv_w, pc.inv_h), vec2(1e-6)));
    const vec2 tile_uv = (floor(px_f * 0.0625) + 0.5) / tile_dims;
    const uint tile_cls = textureLod(usampler2D(tex_tile_mask, samp_point), tile_uv, 0.0).r;

    if (pc.debug_mode == 2u) {
        if (tile_cls == 0u) {
            out_color = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        // Pure denoised HDR reflection buffer (uniform black on dry pixels -> zero 16x16 tile blocks).
        const vec3 refl = max(textureLod(sampler2D(tex_refl_final, samp_linear), uv, 0.0).rgb, vec3(0.0));
        out_color = vec4(refl, 1.0);
        return;
    }

    if (tile_cls == 0u) {
        out_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    // Mode 3: Hit Distance & Fallback Mask.
    const float hit_dist = textureLod(sampler2D(tex_hist_curr, samp_point), uv, 0.0).a;
    if (hit_dist <= 0.001) {
        out_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    uint aux = textureLod(usampler2D(tex_raw_aux, samp_point), uv, 0.0).r;
    if (aux == 0u && hit_dist < 95.0) {
        const uint aux_r = textureLod(usampler2D(tex_raw_aux, samp_point),
                                      uv + vec2(pc.inv_w, 0.0), 0.0).r;
        const uint aux_d = textureLod(usampler2D(tex_raw_aux, samp_point),
                                      uv + vec2(0.0, pc.inv_h), 0.0).r;
        const uint aux_u = textureLod(usampler2D(tex_raw_aux, samp_point),
                                      uv - vec2(0.0, pc.inv_h), 0.0).r;
        aux = (aux_r != 0u) ? aux_r : ((aux_d != 0u) ? aux_d : aux_u);
    }

    const uint src_tag = (hit_dist >= 95.0) ? 0u : ((aux >> 6u) & 3u);
    vec3 col;
    if (src_tag == 1u) {
        col = vec3(0.04, 0.78, 0.92); // Cyan: Hybrid SSR Hit
    } else if (src_tag == 2u) {
        col = vec3(0.10, 0.88, 0.32); // Emerald Green: RT Hit -> Smart Screen-Space HDR Reuse
    } else if (src_tag == 3u) {
        col = vec3(0.95, 0.42, 0.06); // Warm Orange: RT Hit -> Off-Screen Analytical Shaded
    } else {
        col = vec3(0.16, 0.36, 0.92); // Royal Blue: Sky / Moon Miss
    }

    // Distance shade: close contact hits glow brighter, distant hits darken smoothly.
    const float dist_shade = 0.25 + 0.75 * clamp(1.0 - log2(1.0 + hit_dist) * (1.0 / 6.0), 0.0, 1.0);
    // Keep linear scale modest (~0.45 max) so NativePostFX auto-exposure & bloom never blow out.
    out_color = vec4(col * (dist_shade * 0.45), 1.0);
}
