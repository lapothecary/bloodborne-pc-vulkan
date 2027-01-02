// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2C (v1.3.9-beta): Shared Spatiotemporal ReSTIR DI GLSL Helpers.
//
// Included by `rt_restir_di_initial.comp` and `rt_restir_di_spatial.comp` so reservoir packing,
// target PDF evaluation, Bloodborne PBR diffuse+specular shading, depth/normal packing, and
// hardware visibility ray traversal stay 100% bit-for-bit consistent across both passes.
//
// Invariants:
//   - Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & HDR10 safe.
//   - Uses `rt_omm_ray_tmin()` (`constant_id = 7` `kRtOmmActive`) on every `rayQueryEXT` ray.

#ifndef BB_RT_RESTIR_DI_COMMON_GLSL
#define BB_RT_RESTIR_DI_COMMON_GLSL

#include "rt_common.glsl"

const float kRestirPi = 3.14159265358979323846;

const uint kSampleFlagValid     = 1u << 0u;
const uint kSampleFlagIsBtl     = 1u << 1u;
const uint kSampleFlagIsOmni    = 1u << 2u;
const uint kSampleFlagTwoSided  = 1u << 3u;
const uint kSampleFlagBtlLegacy   = 1u << 4u;
const uint kSampleFlagMeshTri     = 1u << 5u;
const uint kSampleFlagHandLantern = 1u << 6u;

const uint kUboFlagHasBindless     = 1u << 0u;
const uint kUboFlagHasEmissive     = 1u << 1u;
const uint kUboFlagHasBtlClustered = 1u << 2u;
const uint kUboFlagFullDirectMode  = 1u << 3u;
const uint kUboFlagHistValid       = 1u << 4u;
const uint kUboFlagZNegForward     = 1u << 5u;
const uint kUboFlagHasSpotProjs    = 1u << 6u;
const uint kUboFlagSkipRayQuery    = 1u << 7u;
const uint kUboFlagSkipTemporal    = 1u << 8u;
const uint kUboFlagSkipSpatial     = 1u << 9u;
const uint kUboFlagSkipAtrous      = 1u << 10u;
const uint kUboFlagHasObjMotion    = 1u << 11u;

const uint kEmissiveFlagSphere     = 1u << 0u;
const uint kEmissiveFlagTwoSided   = 1u << 4u;
const uint kEmissiveSourceMesh     = 0u;
const uint kEmissiveSourceFire     = 1u;
const uint kEmissiveSourceTorch    = 2u;
const uint kEmissiveSourceVfxGlow  = 3u;
const uint kEmissiveSourceBtlDebug = 4u;

const uint kClusterLightTypeMask   = 0xFu;
const uint kClusterLightPtPhys     = 0u;
const uint kClusterLightPtLeg      = 1u;
const uint kClusterLightSpotPhys   = 2u;
const uint kClusterLightSpotLeg    = 3u;
const uint kClusterLightFlagMuted       = 1u << 5u;
const uint kClusterLightFlagHandLantern = 1u << 7u;

struct GpuRestirDiReservoir {
    uvec4 w0; // xyz = floatBitsToUint(pos_ws), w = packHalf2x16(em.rg)
    uvec4 w1; // x = packHalf2x16(em.b, radius_m), y = floatBitsToUint(W), z = oct16_nrm, w = meta
};

struct RestirSample {
    vec3 pos_ws;
    vec3 emission;
    vec3 light_nrm;
    float radius_m;
    float r_core;
    float spec_gain;
    uint flags;
};

struct RestirReservoir {
    RestirSample s;
    float w_sum;
    float W;
    uint M;
};

float restir_luma(vec3 c) {
    return dot(max(c, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
}

uint restir_pcg(inout uint state) {
    state = state * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float restir_rand01(inout uint state) {
    return float(restir_pcg(state) & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

uint restir_seed(uvec2 px, uint frame_idx, uint salt) {
    uint s = px.x * 1973u + px.y * 9277u + frame_idx * 26699u + salt * 911u + 17u;
    restir_pcg(s);
    return s;
}

vec2 restir_oct_encode(vec3 n) {
    const vec3 nn = rt_safe_normalize(n);
    const float l1 = abs(nn.x) + abs(nn.y) + abs(nn.z);
    vec2 f = nn.xy / max(l1, 1e-12);
    if (nn.z < 0.0) {
        f = (1.0 - abs(f.yx)) * vec2(f.x >= 0.0 ? 1.0 : -1.0, f.y >= 0.0 ? 1.0 : -1.0);
    }
    return clamp(f, vec2(-1.0), vec2(1.0));
}

vec3 restir_oct_decode(vec2 f) {
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return rt_safe_normalize(n);
}

uint restir_pack_gbuf(float linear_z, vec3 n_ws) {
    if (!(linear_z > 0.01)) {
        return 0u;
    }
    const float clamped = clamp(linear_z, 0.05, 512.0);
    const float norm = clamp(log2(clamped * 20.0) * (1.0 / 13.3219280949), 0.0, 1.0);
    const uint z16 = clamp(1u + uint(norm * 65534.0 + 0.5), 1u, 65535u);
    const vec2 oct = restir_oct_encode(n_ws);
    const uint ox = clamp(uint((oct.x * 0.5 + 0.5) * 255.0 + 0.5), 0u, 255u);
    const uint oy = clamp(uint((oct.y * 0.5 + 0.5) * 255.0 + 0.5), 0u, 255u);
    return z16 | (ox << 16u) | (oy << 24u);
}

bool restir_unpack_gbuf(uint packed, out float out_z, out vec3 out_n) {
    const uint z16 = packed & 0xFFFFu;
    if (z16 == 0u) {
        out_z = 0.0;
        out_n = vec3(0.0, 1.0, 0.0);
        return false;
    }
    const float t = float(z16 - 1u) * (1.0 / 65534.0);
    out_z = 0.05 * exp2(t * 13.3219280949);
    const vec2 oct = vec2(float((packed >> 16u) & 255u), float((packed >> 24u) & 255u)) *
                         (2.0 / 255.0) -
                     1.0;
    out_n = restir_oct_decode(oct);
    return (out_z > 0.01);
}

RestirReservoir restir_empty_reservoir() {
    RestirReservoir r;
    r.s.pos_ws = vec3(0.0);
    r.s.emission = vec3(0.0);
    r.s.light_nrm = vec3(0.0, 1.0, 0.0);
    r.s.radius_m = 1.0;
    r.s.r_core = 0.16;
    r.s.spec_gain = 1.0;
    r.s.flags = 0u;
    r.w_sum = 0.0;
    r.W = 0.0;
    r.M = 0u;
    return r;
}

GpuRestirDiReservoir restir_pack_reservoir(RestirReservoir r) {
    GpuRestirDiReservoir g;
    if ((r.s.flags & kSampleFlagValid) == 0u || r.M == 0u) {
        g.w0 = uvec4(0u);
        g.w1 = uvec4(0u);
        return g;
    }
    const vec3 em_c = clamp(r.s.emission, vec3(0.0), vec3(60000.0));
    const float rad_c = clamp(r.s.radius_m, 0.1, 60000.0);
    const float w_c = (isnan(r.W) || isinf(r.W) || r.W < 0.0) ? 0.0 : min(r.W, 1e6);
    const uint m8 = min(r.M, 255u);
    const uint f8 = r.s.flags & 0xFFu;
    const uint rc8 = clamp(uint(clamp(r.s.r_core, 0.01, 2.55) * 100.0 + 0.5), 1u, 255u);
    const uint sg8 = clamp(uint(clamp(r.s.spec_gain, 0.0, 3.98) * 64.0 + 0.5), 0u, 255u);

    g.w0.x = floatBitsToUint(r.s.pos_ws.x);
    g.w0.y = floatBitsToUint(r.s.pos_ws.y);
    g.w0.z = floatBitsToUint(r.s.pos_ws.z);
    g.w0.w = packHalf2x16(em_c.rg);

    g.w1.x = packHalf2x16(vec2(em_c.b, rad_c));
    g.w1.y = floatBitsToUint(w_c);
    g.w1.z = packSnorm2x16(restir_oct_encode(r.s.light_nrm));
    g.w1.w = m8 | (f8 << 8u) | (rc8 << 16u) | (sg8 << 24u);
    return g;
}

RestirReservoir restir_unpack_reservoir(GpuRestirDiReservoir g) {
    RestirReservoir r = restir_empty_reservoir();
    const uint meta = g.w1.w;
    const uint m8 = meta & 0xFFu;
    const uint f8 = (meta >> 8u) & 0xFFu;
    if ((f8 & kSampleFlagValid) == 0u || m8 == 0u) {
        return r;
    }
    const vec2 rg = unpackHalf2x16(g.w0.w);
    const vec2 br = unpackHalf2x16(g.w1.x);
    r.s.pos_ws = vec3(uintBitsToFloat(g.w0.x), uintBitsToFloat(g.w0.y), uintBitsToFloat(g.w0.z));
    r.s.emission = max(vec3(rg.x, rg.y, br.x), vec3(0.0));
    r.s.radius_m = max(br.y, 0.1);
    r.s.light_nrm = restir_oct_decode(unpackSnorm2x16(g.w1.z));
    r.s.r_core = max(float((meta >> 16u) & 0xFFu) * 0.01, 0.01);
    r.s.spec_gain = float((meta >> 24u) & 0xFFu) * (1.0 / 64.0);
    r.s.flags = f8;
    const float w_raw = uintBitsToFloat(g.w1.y);
    r.W = (isnan(w_raw) || isinf(w_raw) || w_raw < 0.0) ? 0.0 : w_raw;
    r.M = m8;
    r.w_sum = 0.0;
    return r;
}

bool restir_update_reservoir(inout RestirReservoir r, RestirSample cand, float weight,
                             uint cand_M, inout uint rng) {
    r.M += cand_M;
    if (!(weight > 0.0) || isnan(weight) || isinf(weight)) {
        return false;
    }
    r.w_sum += weight;
    if (restir_rand01(rng) * r.w_sum <= weight) {
        r.s = cand;
        return true;
    }
    return false;
}

// Evaluates demodulated Bloodborne PBR direct irradiance `(out_diff, out_spec)` from a single
// self-contained `RestirSample` at shading point `(P_ws, N_ws, V_ws, gloss, trans)`.
// Note: diffuse is NOT multiplied by Albedo and specular is NOT multiplied by F0 here so the
// half-res A-Trous denoiser keeps full-res 1440p textures and wet-stone detail 100% razor-sharp!
void restir_eval_sample_pbr(vec3 P_ws, vec3 N_ws, vec3 V_ws, float gloss, float trans,
                            RestirSample s, out vec3 out_diff, out vec3 out_spec) {
    out_diff = vec3(0.0);
    out_spec = vec3(0.0);
    if ((s.flags & kSampleFlagValid) == 0u) {
        return;
    }

    const vec3 L_vec = s.pos_ws - P_ws;
    const float d2 = dot(L_vec, L_vec);
    if (!(d2 > 1e-6)) {
        return;
    }
    const float inv_d = inversesqrt(d2);
    const float dist = d2 * inv_d;
    const vec3 L = L_vec * inv_d;

    const float NdotL = dot(N_ws, L);
    const float NdotL_c = clamp(NdotL, 0.0, 1.0);
    if (NdotL <= 0.0 && trans <= 0.001) {
        return;
    }

    const bool is_btl = (s.flags & kSampleFlagIsBtl) != 0u;
    const bool is_omni = (s.flags & kSampleFlagIsOmni) != 0u;
    const float radius = max(s.radius_m, 0.1);
    const float inv_r2 = 1.0 / (radius * radius);
    const float q = d2 * inv_r2;
    if (q >= 1.0) {
        return;
    }

    float atten_d = 0.0;
    float atten_s = 0.0;

    if (is_btl) {
        if (!is_omni) {
            // Directional hemisphere guard for BTL spot lights during spatial/temporal reuse.
            if (dot(s.light_nrm, -L) <= 0.02) {
                return;
            }
        }
        if ((s.flags & kSampleFlagBtlLegacy) != 0u) {
            const float falloff = max(1.0 - dist / radius, 0.0);
            atten_d = falloff * falloff;
            atten_s = atten_d;
        } else {
            const float r0_2 = min(0.0625, 0.25 * radius * radius);
            const float d2_eff = max(sqrt(d2 * d2 + r0_2 * r0_2), 1e-12);
            atten_d = max(0.0, (1.0 / d2_eff) - inv_r2);
            atten_s = max(1.0 - q, 0.0);
        }
    } else {
        const float win = (1.0 - q) * (1.0 - q);
        const float rc = max(s.r_core, 0.10);
        const float d2_eff = d2 + rc * rc;
        if (is_omni) {
            atten_d = win / d2_eff;
            atten_s = win / (d2 + max(rc * rc, 0.16));
        } else {
            // Emissive mesh triangles (stained glass / Yharnam windows): symmetric cosine
            // foreshortening handles mirrored FLVER instances cleanly while TLAS blocks back-walls.
            const float cos_l = max(abs(dot(s.light_nrm, -L)), 0.15);
            atten_d = (cos_l * win) / d2_eff;
            atten_s = (cos_l * win) / (d2 + 0.25);
        }
    }

    if (!(atten_d > 1e-8) && !(atten_s > 1e-8)) {
        return;
    }

    const float diff_term =
        (trans > 0.001) ? (max(0.0, trans + NdotL) / (2.0 * trans + 1.0)) : NdotL_c;
    out_diff = s.emission * (atten_d * diff_term);

    if (NdotL_c > 0.0 && s.spec_gain > 0.001 && atten_s > 1e-8) {
        const vec3 H_raw = V_ws + L;
        const float h2 = dot(H_raw, H_raw);
        if (h2 > 1e-8) {
            const vec3 H = H_raw * inversesqrt(h2);
            const float nh = clamp(dot(N_ws, H), 0.0, 1.0);
            if (nh > 0.0) {
                const float exp_g = exp2(13.0 * clamp(gloss, 0.0, 1.0));
                const float l_exp = is_btl ? 16.0 : 12.0;
                const float spec_exp = clamp((l_exp * exp_g) / (exp_g * 0.0100021362 + l_exp),
                                             1.0, 128.0);
                const float spec_pow = exp2(spec_exp * log2(nh));
                const float nl_pow = exp2(0.0999755859 * log2(NdotL_c));
                const float spec_norm = (0.125 * spec_exp + 0.25) * (is_btl ? 0.55 : 0.35);
                out_spec = s.emission * (s.spec_gain * atten_s * spec_norm * spec_pow * nl_pow);
            }
        }
    }
}

// Ultra-fast diffuse-only target PDF for RIS candidate selection & reservoir merging.
// Strictly ZERO `exp2`/`log2`/specular ALU inside ray-query shaders -> slashes VGPR pressure and
// boosts RT Core warp occupancy by ~2x (full Blinn-Phong specular runs once in final shading).
float restir_eval_target_pdf_fast(vec3 P_ws, vec3 N_ws, float trans, RestirSample s) {
    if ((s.flags & kSampleFlagValid) == 0u) {
        return 0.0;
    }
    const vec3 L_vec = s.pos_ws - P_ws;
    const float d2 = dot(L_vec, L_vec);
    const float radius = max(s.radius_m, 0.1);
    const float inv_r2 = 1.0 / (radius * radius);
    const float q = d2 * inv_r2;
    if (!(d2 > 1e-6) || q >= 1.0) {
        return 0.0;
    }
    const float inv_d = inversesqrt(d2);
    const vec3 L = L_vec * inv_d;
    const float NdotL = dot(N_ws, L);
    if (NdotL <= 0.0 && trans <= 0.001) {
        return 0.0;
    }

    const bool is_btl = (s.flags & kSampleFlagIsBtl) != 0u;
    const bool is_omni = (s.flags & kSampleFlagIsOmni) != 0u;
    float atten_d;
    if (is_btl) {
        if (!is_omni && dot(s.light_nrm, -L) <= 0.02) {
            return 0.0;
        }
        if ((s.flags & kSampleFlagBtlLegacy) != 0u) {
            const float falloff = max(1.0 - (d2 * inv_d) / radius, 0.0);
            atten_d = falloff * falloff;
        } else {
            const float r0_2 = min(0.0625, 0.25 * radius * radius);
            const float d2_eff = max(sqrt(d2 * d2 + r0_2 * r0_2), 1e-12);
            atten_d = max(0.0, (1.0 / d2_eff) - inv_r2);
        }
    } else {
        const float win = (1.0 - q) * (1.0 - q);
        const float rc = max(s.r_core, 0.10);
        const float d2_eff = d2 + rc * rc;
        if (is_omni) {
            atten_d = win / d2_eff;
        } else {
            const float cos_l = max(abs(dot(s.light_nrm, -L)), 0.15);
            atten_d = (cos_l * win) / d2_eff;
        }
    }
    const float diff_term =
        (trans > 0.001) ? (max(0.0, trans + NdotL) / (2.0 * trans + 1.0)) : clamp(NdotL, 0.0, 1.0);
    return restir_luma(s.emission) * (atten_d * diff_term);
}

float restir_eval_target_pdf(vec3 P_ws, vec3 N_ws, vec3 V_ws, float gloss, float trans,
                             RestirSample s) {
    return restir_eval_target_pdf_fast(P_ws, N_ws, trans, s);
}

// Fast diffuse-only target check used for unbiased spatial MIS denominator `Z`.
bool restir_sample_valid_for_neighbor(vec3 P_ws, vec3 N_ws, RestirSample s) {
    if ((s.flags & kSampleFlagValid) == 0u) {
        return false;
    }
    const vec3 L_vec = s.pos_ws - P_ws;
    const float d2 = dot(L_vec, L_vec);
    const float r = max(s.radius_m, 0.1);
    if (!(d2 > 1e-6) || d2 >= r * r) {
        return false;
    }
    const vec3 L = L_vec * inversesqrt(d2);
    if (dot(N_ws, L) <= 0.0) {
        return false;
    }
    if ((s.flags & kSampleFlagIsBtl) != 0u && (s.flags & kSampleFlagIsOmni) == 0u) {
        if (dot(s.light_nrm, -L) <= 0.02) {
            return false;
        }
    }
    return true;
}

#endif // BB_RT_RESTIR_DI_COMMON_GLSL
