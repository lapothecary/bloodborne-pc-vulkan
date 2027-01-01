// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Shared Path Tracer + ReSTIR GI + GGX VNDF GLSL Helpers.
//
// Included by `rt_pt_{trace,restir_gi_temporal,restir_gi_spatial,denoise_temporal,denoise_atrous}.comp`.
// Invariants:
//   - Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & HDR10 safe.
//   - Uses `rt_omm_ray_tmin()` (`constant_id = 7` `kRtOmmActive`) on every `rayQueryEXT` ray.
//   - Exact 32-byte `GpuRestirGiReservoir` ABI match with `gpu/render/rt_path_tracer_types.h`.

#ifndef BB_RT_PT_COMMON_GLSL
#define BB_RT_PT_COMMON_GLSL

const float kPtPi = 3.14159265358979323846;

const uint kPtFlagHasBindless      = 1u << 0u;
const uint kPtFlagHasDirLight      = 1u << 1u;
const uint kPtFlagHasFogCb         = 1u << 2u;
const uint kPtFlagHasClusterLights = 1u << 3u;
const uint kPtFlagHasHashGridRead  = 1u << 4u;
const uint kPtFlagHasHashGridWrite = 1u << 5u;
const uint kPtFlagHistValid        = 1u << 6u;
const uint kPtFlagMoonShadowBounce = 1u << 7u;
const uint kPtFlagTwoCandDiffRis   = 1u << 8u;
const uint kPtFlagCheckerSpec      = 1u << 9u;
const uint kPtFlagSkipRayQuery     = 1u << 10u;
const uint kPtFlagCutoutOpaque     = 1u << 11u;
const uint kPtFlagHasObjMotion     = 1u << 12u;
const uint kPtFlagDebugSourceTag   = 1u << 13u;
const uint kPtFlagHasFullHdr       = 1u << 14u;

const uint kGiSampleFlagValid   = 1u << 0u;
const uint kGiSampleFlagSkyMiss = 1u << 1u;
const uint kGiSampleFlagHashHit = 1u << 2u;

const float kPtSrcEmpty      = 0.0;
const float kPtSrcDirectHit  = 1.0;
const float kPtSrcHashBounce = 2.0;
const float kPtSrcSkyDome    = 3.0;

struct GpuRestirGiReservoir {
    uvec4 w0; // xyz = floatBitsToUint(pos_or_dir_ws), w = packHalf2x16(Lo.rg)
    uvec4 w1; // x = packHalf2x16(Lo.b, M), y = floatBitsToUint(W), z = oct16(N_s)|(flags<<16), w = floatBitsToUint(hit_t)
};

struct PtGiSample {
    vec3 pos_ws;  // world-space hit position x_s (or ray direction if is_sky)
    vec3 nrm_ws;  // world-space surface normal N_s at x_s
    vec3 Lo;      // outgoing radiance at x_s towards shading point
    float hit_t;  // ray hit distance (or 1000.0 for sky)
    uint flags;   // bit0=valid, bit1=sky, bit2=hash_hit
};

struct PtGiReservoir {
    PtGiSample s;
    float w_sum;
    float W;
    float M;
};

vec3 pt_safe_normalize(vec3 v) {
    const float l2 = dot(v, v);
    return (l2 > 1e-20) ? (v * inversesqrt(l2)) : vec3(0.0, 1.0, 0.0);
}

float pt_luma(vec3 c) {
    return dot(max(c, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
}

// Karis/Reinhard luminance tone-map for firefly-safe temporal variance clamping & blending.
vec3 pt_tm_fwd(vec3 c) {
    const vec3 p = max(c, vec3(0.0));
    return p / (1.0 + pt_luma(p));
}

vec3 pt_tm_inv(vec3 c) {
    const vec3 p = max(c, vec3(0.0));
    return p / max(1.0 - pt_luma(p), 0.035);
}

uint pt_pcg(inout uint state) {
    state = state * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float pt_rand01(inout uint state) {
    return float(pt_pcg(state) & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

uint pt_seed(uvec2 px, uint frame_idx, uint salt) {
    uint s = px.x * 1973u + px.y * 9277u + frame_idx * 26699u + salt * 911u + 37u;
    pt_pcg(s);
    return s;
}

vec2 pt_blue_noise_2d(uvec2 p, uint frame_idx, uint salt) {
    uvec2 v = p * 1664525u + (1013904223u + salt * 374761393u);
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= (v >> 16u);
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= (v >> 16u);
    const vec2 base = vec2(v & 0x00FFFFFFu) * (1.0 / 16777216.0);
    const float t = float((frame_idx + salt * 13u) & 63u);
    return vec2(fract(base.x + t * 0.7548776662466927),
                fract(base.y + t * 0.5698402909980532));
}

void pt_build_onb(vec3 n, out vec3 b1, out vec3 b2) {
    const float s = (n.z >= 0.0) ? 1.0 : -1.0;
    const float a = -1.0 / (s + n.z);
    const float b = n.x * n.y * a;
    b1 = vec3(1.0 + s * n.x * n.x * a, s * b, -s * n.x);
    b2 = vec3(b, s + n.y * n.y * a, -n.y);
}

uint pt_oct16_encode(vec3 n) {
    const vec3 nn = pt_safe_normalize(n);
    const float l1 = abs(nn.x) + abs(nn.y) + abs(nn.z);
    vec2 f = nn.xy / max(l1, 1e-12);
    if (nn.z < 0.0) {
        f = (1.0 - abs(f.yx)) * vec2(f.x >= 0.0 ? 1.0 : -1.0, f.y >= 0.0 ? 1.0 : -1.0);
    }
    const uvec2 q = uvec2(clamp(floor((f * 0.5 + 0.5) * 255.0 + 0.5), 0.0, 255.0));
    return (q.x & 255u) | ((q.y & 255u) << 8u);
}

vec3 pt_oct16_decode(uint bits16) {
    const vec2 f = vec2(float(bits16 & 255u), float((bits16 >> 8u) & 255u)) * (2.0 / 255.0) - 1.0;
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return pt_safe_normalize(n);
}

// RG32Uint packed half-res G-Buffer snapshot:
//   .x = floatBitsToUint(linear_z) (0.0 for sky/empty)
//   .y = oct16(N_ws) | (gloss_u8 << 16) | (lset_u8 << 24)
uvec2 pt_pack_gbuf(float linear_z, vec3 n_ws, float gloss_x, uint lset) {
    if (!(linear_z > 0.01)) {
        return uvec2(0u, 0u);
    }
    const uint n16 = pt_oct16_encode(n_ws);
    const uint g8 = uint(clamp(floor(gloss_x * 255.0 + 0.5), 0.0, 255.0));
    const uint l8 = lset & 63u;
    return uvec2(floatBitsToUint(linear_z), n16 | (g8 << 16u) | (l8 << 24u));
}

bool pt_unpack_gbuf(uvec2 packed, out float out_z, out vec3 out_n, out float out_gloss, out uint out_lset) {
    out_z = uintBitsToFloat(packed.x);
    if (!(out_z > 0.01) || isnan(out_z) || isinf(out_z)) {
        out_z = 0.0;
        out_n = vec3(0.0, 1.0, 0.0);
        out_gloss = 0.0;
        out_lset = 0u;
        return false;
    }
    out_n = pt_oct16_decode(packed.y & 0xFFFFu);
    out_gloss = float((packed.y >> 16u) & 255u) * (1.0 / 255.0);
    out_lset = (packed.y >> 24u) & 63u;
    return true;
}

GpuRestirGiReservoir pt_pack_reservoir(PtGiReservoir r) {
    GpuRestirGiReservoir g;
    if ((r.s.flags & kGiSampleFlagValid) == 0u || !(r.M > 0.0)) {
        g.w0 = uvec4(0u);
        g.w1 = uvec4(0u);
        return g;
    }
    const vec3 lo = clamp(max(r.s.Lo, vec3(0.0)), vec3(0.0), vec3(32.0));
    const float w_safe = (isnan(r.W) || isinf(r.W)) ? 0.0 : clamp(r.W, 0.0, 64.0);
    const float m_safe = clamp(r.M, 0.0, 2048.0);
    g.w0 = uvec4(floatBitsToUint(r.s.pos_ws.x),
                 floatBitsToUint(r.s.pos_ws.y),
                 floatBitsToUint(r.s.pos_ws.z),
                 packHalf2x16(lo.rg));
    g.w1 = uvec4(packHalf2x16(vec2(lo.b, m_safe)),
                 floatBitsToUint(w_safe),
                 (pt_oct16_encode(r.s.nrm_ws) & 0xFFFFu) | ((r.s.flags & 0xFFFFu) << 16u),
                 floatBitsToUint(clamp(r.s.hit_t, 0.0, 2000.0)));
    return g;
}

PtGiReservoir pt_unpack_reservoir(GpuRestirGiReservoir g) {
    PtGiReservoir r;
    r.s.pos_ws = vec3(uintBitsToFloat(g.w0.x), uintBitsToFloat(g.w0.y), uintBitsToFloat(g.w0.z));
    const vec2 lo_rg = unpackHalf2x16(g.w0.w);
    const vec2 lo_bm = unpackHalf2x16(g.w1.x);
    r.s.Lo = max(vec3(lo_rg.x, lo_rg.y, lo_bm.x), vec3(0.0));
    r.M = max(lo_bm.y, 0.0);
    r.W = uintBitsToFloat(g.w1.y);
    r.s.nrm_ws = pt_oct16_decode(g.w1.z & 0xFFFFu);
    r.s.flags = (g.w1.z >> 16u) & 0xFFFFu;
    r.s.hit_t = uintBitsToFloat(g.w1.w);
    r.w_sum = 0.0;
    if ((r.s.flags & kGiSampleFlagValid) == 0u || !(r.M > 0.0) ||
        any(isnan(r.s.Lo)) || any(isinf(r.s.Lo)) || isnan(r.W) || isinf(r.W)) {
        r.s.flags = 0u;
        r.s.Lo = vec3(0.0);
        r.M = 0.0;
        r.W = 0.0;
    }
    return r;
}

// Cosine-weighted hemisphere sampling in world space.
vec3 pt_sample_cosine_hemisphere(vec3 N, vec2 xi) {
    const float phi = 2.0 * kPtPi * xi.x;
    const float r = sqrt(clamp(xi.y, 0.0, 0.99999));
    const float x = r * cos(phi);
    const float y = r * sin(phi);
    const float z = sqrt(max(1.0 - xi.y, 1e-5));
    vec3 T, B;
    pt_build_onb(N, T, B);
    return pt_safe_normalize(T * x + B * y + N * z);
}

// Exact Heitz (2018) GGX Visible Normal Distribution Function (VNDF) sampling.
// Returns world-space microfacet half-vector `H` (zero wasted below-horizon rays!).
vec3 pt_sample_ggx_vndf(vec3 N, vec3 V_ws, float alpha, vec2 xi) {
    vec3 T, B;
    pt_build_onb(N, T, B);
    const vec3 Ve = vec3(dot(V_ws, T), dot(V_ws, B), max(dot(V_ws, N), 0.002));
    const vec3 Vh = pt_safe_normalize(vec3(alpha * Ve.x, alpha * Ve.y, Ve.z));
    const float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    const vec3 T1 = (lensq > 1e-7) ? (vec3(-Vh.y, Vh.x, 0.0) * inversesqrt(lensq))
                                   : vec3(1.0, 0.0, 0.0);
    const vec3 T2 = cross(Vh, T1);
    const float r = sqrt(clamp(xi.x, 0.0, 0.9999));
    const float phi = 2.0 * kPtPi * xi.y;
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    const float s = 0.5 * (1.0 + Vh.z);
    t2 = (1.0 - s) * sqrt(max(1.0 - t1 * t1, 0.0)) + s * t2;
    const vec3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
    const vec3 Ne = pt_safe_normalize(vec3(alpha * Nh.x, alpha * Nh.y, max(0.0, Nh.z)));
    return pt_safe_normalize(T * Ne.x + B * Ne.y + N * Ne.z);
}

// Physically bounded 2015 Bloodborne dark-albedo bounce calibration (`<= 0.88` energy conservation).
vec3 pt_calibrate_bounce_albedo(vec3 raw_alb) {
    const vec3 c = clamp(raw_alb, vec3(0.0), vec3(1.0));
    return clamp(pow(max(c, vec3(1e-5)), vec3(0.82)) * 1.25, vec3(0.0), vec3(0.88));
}

// Smooth luminance soft-knee for atmospheric skylight across all 16 Bloodborne maps and all 4
// times of day: preserves linear nocturnal moonlight in dark Yharnam/Chalice zones (`luma <= 0.08`)
// while preventing bright morning/overcast/snow fog (`Hunter's Dream Morning`, `Cainhurst`,
// `Nightmare Frontier`) from washing out open-sky indirect shadows into flat daylight.
vec3 pt_compress_sky_luma(vec3 c, float knee) {
    const vec3 p = max(c, vec3(0.0));
    const float lum = pt_luma(p);
    if (lum <= 1e-5) {
        return vec3(0.0);
    }
    const float comp = lum / (1.0 + lum / max(knee, 1e-3));
    return p * (comp / lum);
}

// Diffuse Indirect Sky Dome (`rt_pt_trace.comp`): pure atmospheric skylight WITHOUT direct
// Sun/Moon disc double-counting (direct L0 is already shaded by `ps_d92266b9` + RT Moon Shadows).
vec3 pt_eval_sky_dome_diffuse(vec3 dir_ws, vec3 L0_dir, vec3 D0_col, vec3 fog_sky_col,
                              float sky_scale) {
    const float up = clamp(dir_ws.y, -0.25, 1.0);
    const float zenith_t = smoothstep(-0.08, 0.72, up);
    const vec3 horizon = max(fog_sky_col * 0.85, vec3(0.014, 0.020, 0.032));
    const vec3 zenith = max(fog_sky_col * 1.05 + D0_col * 0.08, vec3(0.030, 0.044, 0.068));
    const float moon_cos = max(dot(dir_ws, L0_dir), 0.0);
    const float m2 = moon_cos * moon_cos;
    const vec3 raw_sky = mix(horizon, zenith, zenith_t) + D0_col * (0.04 * m2);
    return max(pt_compress_sky_luma(raw_sky, 0.46) * sky_scale, vec3(0.0));
}

// Specular Reflection Sky Dome (`rt_pt_trace_spec.comp`): retains crisp moonlit sky gradient and
// tight Moon/Sun disc glint (`m32`) for puddles, wet stone, armor, and wrought iron while keeping
// a high atmospheric soft-knee so bright morning/snow maps stay balanced without neon sheen.
vec3 pt_eval_sky_dome_specular(vec3 dir_ws, vec3 L0_dir, vec3 D0_col, vec3 fog_sky_col,
                               float sky_scale) {
    const float up = clamp(dir_ws.y, -0.25, 1.0);
    const float zenith_t = smoothstep(-0.08, 0.72, up);
    const vec3 horizon = max(fog_sky_col * 0.90, vec3(0.018, 0.026, 0.042));
    const vec3 zenith = max(fog_sky_col * 1.10 + D0_col * 0.10, vec3(0.042, 0.062, 0.095));
    vec3 raw_sky = mix(horizon, zenith, zenith_t);
    const float moon_cos = max(dot(dir_ws, L0_dir), 0.0);
    const float m2 = moon_cos * moon_cos;
    const float m8 = m2 * m2 * m2 * m2;
    const float m32 = m8 * m8 * m8 * m8;
    raw_sky += D0_col * (m32 * 0.55 + m8 * 0.20 + m2 * 0.04);
    return max(pt_compress_sky_luma(raw_sky, 1.25) * sky_scale, vec3(0.0));
}

// Target PDF `p_hat(s | P, N)` for ReSTIR GI (Ouyang et al. 2021):
// Evaluates outgoing radiance weighted by Lambertian cosine at the receiver `(P, N)`.
float pt_gi_target_pdf(PtGiSample s, vec3 P_ws, vec3 N_ws) {
    if ((s.flags & kGiSampleFlagValid) == 0u) {
        return 0.0;
    }
    vec3 dir;
    if ((s.flags & kGiSampleFlagSkyMiss) != 0u) {
        dir = pt_safe_normalize(s.pos_ws);
    } else {
        const vec3 to_s = s.pos_ws - P_ws;
        const float d2 = dot(to_s, to_s);
        if (d2 < 1e-4) {
            return 0.0;
        }
        dir = to_s * inversesqrt(d2);
    }
    const float ndl = max(dot(N_ws, dir), 0.0);
    if (ndl <= 1e-4) {
        return 0.0;
    }
    return pt_luma(s.Lo) * ndl;
}

// Solid-angle geometric Jacobian `|d omega_q / d omega_r|` when reusing neighbor `q`'s hit `x_s`
// at receiver `r` (`P_cur`): `|cos(theta_s_cur)| / |cos(theta_s_nbr)| * (d_nbr^2 / d_cur^2)`.
// Rejects < 15 cm close-contact folds (skinned cloth / chains) and clamps `[0.15, 3.0]` for 0 fireflies.
float pt_gi_jacobian(PtGiSample s, vec3 P_cur, vec3 P_nbr) {
    if ((s.flags & kGiSampleFlagSkyMiss) != 0u) {
        return 1.0; // Infinite sky dome direction has unit Jacobian
    }
    const vec3 v_cur = P_cur - s.pos_ws;
    const vec3 v_nbr = P_nbr - s.pos_ws;
    const float d2_cur = dot(v_cur, v_cur);
    const float d2_nbr = dot(v_nbr, v_nbr);
    if (d2_cur < 0.0225 || d2_nbr < 0.0225) {
        return 0.0; // Reject ultra-close corner/cloth contacts (< 15 cm) to prevent fireflies
    }
    const float inv_d_cur = inversesqrt(d2_cur);
    const float inv_d_nbr = inversesqrt(d2_nbr);
    const float cos_cur = dot(s.nrm_ws, v_cur * inv_d_cur);
    const float cos_nbr = dot(s.nrm_ws, v_nbr * inv_d_nbr);
    if (cos_cur <= 0.06 || cos_nbr <= 0.06) {
        return 0.0; // Backface or grazing rejection
    }
    const float j = (cos_cur / cos_nbr) * (d2_nbr / d2_cur);
    if (isnan(j) || isinf(j) || j <= 0.03 || j > 10.0) {
        return 0.0;
    }
    return clamp(j, 0.15, 3.0);
}

vec3 pt_compress_firefly(vec3 c, float max_lum) {
    if (any(isnan(c)) || any(isinf(c))) {
        return vec3(0.0);
    }
    c = max(c, vec3(0.0));
    const float lum = pt_luma(c);
    if (lum > max_lum) {
        const float comp = max_lum * (1.0 + log2(1.0 + (lum - max_lum) / max_lum) * 0.22);
        c *= (comp / lum);
    }
    return min(c, vec3(32.0));
}

#endif // BB_RT_PT_COMMON_GLSL
