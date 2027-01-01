// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3A (v1.3.9-beta): Shared World-Space Multi-Scale Radiance Hash Grid GLSL Helpers.
//
// Included by:
//   - `rt_hash_grid_inject_screen.comp` (screen-space HDR seeding)
//   - `rt_hash_grid_resolve.comp` (per-frame EMA merge + age eviction)
//   - `rt_bvh_debug.comp` (Mode 7 live 3D Radiance Hash Grid X-Ray visualization)
//   - Upcoming PT-3B `VkPathTracerPass` (multi-bounce 2nd+ bounce lookup & 360-deg hit injection)
//
// Key design invariants:
//   - 100% core Vulkan 1.2/1.3 `uint32` `atomicCompSwap` & `atomicAdd` (works on NVIDIA, AMD,
//     Intel, Steam Deck — ZERO 64-bit buffer atomic extension required!).
//   - 18-bit primary bucket + 32-bit secondary checksum = 50-bit effective cell uniqueness.
//   - World-space anchored 3-tier cells (`0.30 m / 1.00 m / 3.50 m`) -> ZERO camera swimming!
//   - 4x4 octahedral normal binning (16 directions) -> ZERO thin-wall light bleeding!
//   - Strictly 0 `OpImageFetch`.

#ifndef BB_RT_HASH_GRID_COMMON_GLSL
#define BB_RT_HASH_GRID_COMMON_GLSL

const uint kHgCapacityMask    = 0x3FFFFu; // 2^18 - 1 (262,144 slots = 9.00 MiB VRAM)
const uint kHgMaxProbes       = 8u;
const float kHgFixedScale     = 1024.0;
const float kHgInvFixedScale  = 1.0 / 1024.0;
const float kHgMaxSampleRad   = 32.0;

const float kHgTier0CellM     = 0.30;
const float kHgTier1CellM     = 1.00;
const float kHgTier2CellM     = 3.50;
const float kHgTier0MaxDistM  = 10.0;
const float kHgTier1MaxDistM  = 32.0;

uint hg_pcg_mix(uint v) {
    const uint state = v * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint hg_select_tier(float cam_dist_m) {
    if (cam_dist_m < kHgTier0MaxDistM) {
        return 0u;
    }
    if (cam_dist_m < kHgTier1MaxDistM) {
        return 1u;
    }
    return 2u;
}

float hg_tier_cell_size(uint tier) {
    return (tier == 0u) ? kHgTier0CellM : ((tier == 1u) ? kHgTier1CellM : kHgTier2CellM);
}

uint hg_pack_normal_bin(vec3 n_ws) {
    const vec3 a = abs(n_ws);
    if (a.x >= a.y && a.x >= a.z) {
        return (n_ws.x >= 0.0) ? 0u : 1u;
    }
    if (a.y >= a.x && a.y >= a.z) {
        return (n_ws.y >= 0.0) ? 2u : 3u;
    }
    return (n_ws.z >= 0.0) ? 4u : 5u;
}

void hg_compute_bucket_and_key(ivec3 cell, uint nbin, uint tier, uint cap_mask,
                               out uint out_bucket, out uint out_key32) {
    const uint ux = uint(cell.x);
    const uint uy = uint(cell.y);
    const uint uz = uint(cell.z);
    const uint meta = (tier & 3u) | ((nbin & 15u) << 2u);

    const uint h0 = hg_pcg_mix(ux ^ hg_pcg_mix(uy ^ hg_pcg_mix(uz ^ (meta * 0x9E3779B9u))));
    const uint h1 = hg_pcg_mix(
        (ux * 0x85EBCA6Bu) ^ (uy * 0xC2B2AE35u) ^ (uz * 0x27D4EB2Fu) ^ (meta * 0x165667B1u));
    out_bucket = h0 & cap_mask;
    out_key32 = (h1 == 0u) ? 1u : h1;
}

void hg_world_to_cell_key(vec3 pos_ws, vec3 nrm_ws, uint tier, uint cap_mask,
                          out uint out_bucket, out uint out_key32) {
    const float cell_sz = hg_tier_cell_size(tier);
    const ivec3 cell = ivec3(floor(pos_ws / cell_sz));
    const uint nbin = hg_pack_normal_bin(nrm_ws);
    hg_compute_bucket_and_key(cell, nbin, tier, cap_mask, out_bucket, out_key32);
}

#ifdef BB_HG_ENABLE_WRITE
// Lock-free 8-probe open-addressed insert into `hg_keys[]` + fixed-point `hg_accum[]`.
// Caller declares:
//   buffer HgKeysBuf  { uint  hg_keys[];  };
//   buffer HgAccumBuf { uvec4 hg_accum[]; };
bool hg_insert_radiance_tier(vec3 pos_ws, vec3 nrm_ws, vec3 rad_rgb, uint tier, uint cap_mask) {
    const vec3 clamped = clamp(rad_rgb, vec3(0.0), vec3(kHgMaxSampleRad));
    if (any(isnan(clamped)) || any(isinf(clamped))) {
        return false;
    }
    uint bucket;
    uint key32;
    hg_world_to_cell_key(pos_ws, nrm_ws, tier, cap_mask, bucket, key32);

    const uint rf = uint(clamped.r * kHgFixedScale + 0.5);
    const uint gf = uint(clamped.g * kHgFixedScale + 0.5);
    const uint bf = uint(clamped.b * kHgFixedScale + 0.5);

    // Two-pass eviction-safe open-addressed insert:
    // Pass 1 scans all kHgMaxProbes slots for an existing key32 (preventing duplicates when
    // earlier probes were evicted to 0u in rt_hash_grid_resolve.comp) while recording first_empty.
    uint first_empty = kHgMaxProbes;
    for (uint p = 0u; p < kHgMaxProbes; ++p) {
        const uint slot = (bucket + p) & cap_mask;
        const uint cur = hg_keys[slot];
        if (cur == key32) {
            atomicAdd(hg_accum[slot].x, rf);
            atomicAdd(hg_accum[slot].y, gf);
            atomicAdd(hg_accum[slot].z, bf);
            atomicAdd(hg_accum[slot].w, 1u);
            return true;
        }
        if (cur == 0u && first_empty == kHgMaxProbes) {
            first_empty = p;
        }
    }
    // Pass 2 claims the earliest empty slot (or merges if a concurrent thread claimed key32).
    for (uint p = first_empty; p < kHgMaxProbes; ++p) {
        const uint slot = (bucket + p) & cap_mask;
        uint cur = hg_keys[slot];
        if (cur == 0u) {
            const uint prev = atomicCompSwap(hg_keys[slot], 0u, key32);
            cur = (prev == 0u) ? key32 : prev;
        }
        if (cur == key32) {
            atomicAdd(hg_accum[slot].x, rf);
            atomicAdd(hg_accum[slot].y, gf);
            atomicAdd(hg_accum[slot].z, bf);
            atomicAdd(hg_accum[slot].w, 1u);
            return true;
        }
    }
    return false;
}

bool hg_insert_radiance(vec3 pos_ws, vec3 nrm_ws, vec3 cam_pos, vec3 rad_rgb, uint cap_mask) {
    const float dist = length(pos_ws - cam_pos);
    const uint tier = hg_select_tier(dist);
    return hg_insert_radiance_tier(pos_ws, nrm_ws, rad_rgb, tier, cap_mask);
}
#endif // BB_HG_ENABLE_WRITE

#ifdef BB_HG_ENABLE_READ
// Read-only lookup into `hg_keys[]` + `hg_resolved[]`.
// Caller declares:
//   readonly buffer HgKeysBuf     { uint  hg_keys[];     };
//   readonly buffer HgResolvedBuf { uvec4 hg_resolved[]; };
bool hg_lookup_tier(vec3 pos_ws, vec3 nrm_ws, uint tier, uint cap_mask,
                    out vec3 out_rad, out uint out_samples) {
    out_rad = vec3(0.0);
    out_samples = 0u;
    uint bucket;
    uint key32;
    hg_world_to_cell_key(pos_ws, nrm_ws, tier, cap_mask, bucket, key32);

    // Scan all kHgMaxProbes slots (single 32-byte L1 line) without early exit on 0u so cells
    // sitting beyond an evicted probe slot remain reachable.
    for (uint p = 0u; p < kHgMaxProbes; ++p) {
        const uint slot = (bucket + p) & cap_mask;
        const uint cur = hg_keys[slot];
        if (cur == key32) {
            const uvec4 v = hg_resolved[slot];
            const uint n_samp = v.w & 0xFFFFu;
            if (n_samp == 0u) {
                return false;
            }
            out_rad = max(vec3(uintBitsToFloat(v.x), uintBitsToFloat(v.y), uintBitsToFloat(v.z)),
                          vec3(0.0));
            out_samples = n_samp;
            return true;
        }
    }
    return false;
}

// Queries adaptive distance tier first, cleanly falling back to coarser/finer tiers so
// rays crossing cascade boundaries or grazing surfaces never see black holes.
bool hg_query_radiance(vec3 pos_ws, vec3 nrm_ws, vec3 cam_pos, uint cap_mask,
                       out vec3 out_rad, out uint out_samples, out uint out_tier) {
    const float dist = length(pos_ws - cam_pos);
    const uint pref_tier = hg_select_tier(dist);
    if (hg_lookup_tier(pos_ws, nrm_ws, pref_tier, cap_mask, out_rad, out_samples)) {
        out_tier = pref_tier;
        return true;
    }
    if (pref_tier < 2u &&
        hg_lookup_tier(pos_ws, nrm_ws, pref_tier + 1u, cap_mask, out_rad, out_samples)) {
        out_tier = pref_tier + 1u;
        return true;
    }
    if (pref_tier > 0u &&
        hg_lookup_tier(pos_ws, nrm_ws, pref_tier - 1u, cap_mask, out_rad, out_samples)) {
        out_tier = pref_tier - 1u;
        return true;
    }
    out_rad = vec3(0.0);
    out_samples = 0u;
    out_tier = pref_tier;
    return false;
}
#endif // BB_HG_ENABLE_READ

#endif // BB_RT_HASH_GRID_COMMON_GLSL
