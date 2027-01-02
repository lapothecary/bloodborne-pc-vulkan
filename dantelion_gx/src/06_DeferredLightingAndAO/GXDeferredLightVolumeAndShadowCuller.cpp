// ============================================================================
// Bloodborne Engine Decompilation Project (CUSA03173 v1.09 eboot.bin)
// Module 06: 06_DeferredLightingAndAO
// File: GXDeferredLightVolumeAndShadowCuller.cpp
// VMA Range: 0x2290000 .. 0x2297000 (89 functions, 29,387 bytes)
// ============================================================================

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cmath>
#include <initializer_list>
#include <immintrin.h>

#include "gx_csm_shadow_layout.h"
#include "gx_direct_vulkan.h"
#include "gx_adhoc_opt.h"

extern "C" {
uint8_t* sub_2ba2b10();
void sub_20b55b0(const char* file, uint32_t line, const char* fmt, ...);
__attribute__((visibility("hidden"))) bool GX_SYSV_ABI gx_worker_pool_submit_fast_c0(void* pool, void* task) noexcept;
__attribute__((visibility("hidden"))) uint32_t GX_SYSV_ABI gx_worker_pool_current_slot() noexcept;
void (*g_bb_sub_2293060_record)(uint64_t fn_va, uint64_t cycles, uint32_t kind, uint32_t count) noexcept = nullptr;
}

namespace gx_csm {
__attribute__((visibility("hidden"))) constinit GxRtMixedSkipEntry g_rt_mixed_skip_table[kRtMixedSkipSlots] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_rt_pass_mdi_max_subpass[gx_csm::kMaxShadowPassSlots] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_rt_mixed_cur_frame = 1u;
__attribute__((visibility("hidden"))) constinit uint64_t g_rt_mixed_submeshes_skipped = 0ULL;
__attribute__((visibility("hidden"))) constinit GxRtMixedSkipEntry g_rt_gbuf_skip_table[kRtMixedSkipSlots] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_rt_gbuf_mdi_skip_armed = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_rt_gbuf_mdi_diag_enabled = 0u;
__attribute__((visibility("hidden"))) constinit uint64_t g_cpu1_gbuf_submeshes_skipped = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_rt_gbuf_submeshes_skipped = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_rt_gbuf_skip_diag[8] = {};
__attribute__((visibility("hidden"))) constinit uint64_t g_gbuf_placeholder_ents_active = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_gbuf_placeholder_ents_total = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_gbuf_placeholder_resynced = 0ULL;
} // namespace gx_csm

namespace {

// ============================================================================
// Sprint 3: Zero-TLS, PassCtx-Keyed Split Static/Dynamic CSM Node Filter
// Supports BOTH retail ImmediateSceneVisitor (vtable 0x52e9f50, 0x90 B, [0x513ad1c] == 0)
// via static shadow-vtable hook on vtbl[+0x58]/[+0x68], and JobListSceneVisitor (0x52e9e60, 0xc0 B).
// ============================================================================
struct CsmSceneFilterState {
    const void* activePassCtx;
    uint32_t    filterMode;
    uint32_t    cascadeIdx;
};

struct alignas(64) CsmVisitAccum {
    uint64_t staticXor;
    uint64_t staticCount;
    uint64_t skipCount;
    uint64_t dynCount;
};

static constexpr uint32_t kMaxBvhSubtreesPerJob  = 8u;
static constexpr uint32_t kMaxBvhLeafHostsPerJob = 8u;
static constexpr uint32_t kMaxBvhSplitJobs       = 12u;
static constexpr uint32_t kMaxFlatSplitJobs      = 6u;
static constexpr uint32_t kMaxBvhSplitGroups     = 32u;

struct alignas(64) BvhSplitGroup {
    uint32_t inUse;
    uint32_t remaining;
    uint32_t jobCount;
    uint32_t filterMode;
    uint32_t cascadeIdx;
    uint32_t hasCsmSig;
    uint64_t staticXor;
    uint64_t staticCount;
    uint64_t skipCount;
    uint64_t dynCount;
    void*    instMgrs[kMaxBvhSplitJobs];
};

__attribute__((visibility("hidden"))) constinit CsmSceneFilterState g_csm_scene_filter = {};
__attribute__((visibility("hidden"))) constinit CsmVisitAccum g_csm_worker_accum[16] = {};
__attribute__((visibility("hidden"))) constinit BvhSplitGroup g_bvh_split_groups[kMaxBvhSplitGroups] = {};
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_built_static_sig[4] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_static_hash_mismatch[4] = {};
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_stat_static_skipped = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_stat_dyn_kept = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_stat_static_built = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_stat_static_built_total = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_cached_map_mask_lo = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_cached_map_mask_hi = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_cached_obj_mask_lo = 0ULL;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_cached_obj_mask_hi = 0ULL;
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_cached_map_mask_ready = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_static_frame = 1u;
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_frame_advanced_by_main = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_local_shadow_frame = 1u;
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_sub2295500_active = 0u;
// Lock-free 2-way associative rigid-Obj transform tracker (4096 slots = 32 KiB, zero TLS).
// Entry bit layout:
//   bits  0..27: matHash28 (28-bit transform/AABB/visibility hash across all ModelIns matrices)
//   bits 28..47: nodeTag20 (non-zero 20-bit upper pointer tag)
//   bits 48..61: lastFrame14 (14-bit monotonic frame counter of last state/matrix transition)
//   bits 62..63: state2 (0=STATIONARY, 1=SETTLING[3f], 2=MOVING[60f], 3=PROMOTING[1f])
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_rigid_tracker[4096] = {};
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_shadow_vtbl[16][gx_csm::kImmediateVisitorVtblSlots] = {};
__attribute__((visibility("hidden"))) constinit uint64_t g_gbuf_main_immediate_vtbl[gx_csm::kImmediateVisitorVtblSlots] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_shadow_vtbl_state = 0u;
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_last_vis_mask[4] = {};

static inline uint64_t mix64(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static inline uint64_t mixPtr64(uintptr_t ptr) noexcept {
    return mix64(static_cast<uint64_t>(ptr));
}

static inline bool isSaneGuestPtr(const void* p) noexcept {
    const uintptr_t u = reinterpret_cast<uintptr_t>(p);
    return u >= 0x10000ULL && u != 0x2a2a2a2a2a2a2a2aULL;
}

static inline uint64_t hashMem64(uint64_t seed, const void* ptr, size_t numQwords) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(ptr);
    uint64_t h = seed;
    for (size_t i = 0; i < numQwords; ++i) {
        uint64_t w = 0ULL;
        std::memcpy(&w, p + i * 8u, 8u);
        h = (h ^ w) * 0x9e3779b97f4a7c15ULL;
        h ^= h >> 29;
    }
    return mix64(h);
}

static inline bool resolveStaticCategoryMasks(uint64_t& mapLo, uint64_t& mapHi,
                                              uint64_t& objLo, uint64_t& objHi) noexcept {
    if (__atomic_load_n(&g_csm_cached_map_mask_ready, __ATOMIC_ACQUIRE) != 0u) {
        mapLo = g_csm_cached_map_mask_lo;
        mapHi = g_csm_cached_map_mask_hi;
        objLo = g_csm_cached_obj_mask_lo;
        objHi = g_csm_cached_obj_mask_hi;
        return true;
    }
    const uint8_t* const* ppCatTable =
        reinterpret_cast<const uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrDrawCategoryMasks));
    const uint8_t* pCatTable = (ppCatTable != nullptr) ? *ppCatTable : nullptr;
    if (!isSaneGuestPtr(pCatTable)) {
        return false;
    }
    const uint8_t* candMap = pCatTable + gx_csm::kDrawCategoryMapPieceOffset;
    const uint8_t* candObj = pCatTable + gx_csm::kDrawCategoryObjOffset;
    uint64_t mLo = 0ULL, mHi = 0ULL, oLo = 0ULL, oHi = 0ULL;
    std::memcpy(&mLo, candMap, 8);
    std::memcpy(&mHi, candMap + 8, 8);
    std::memcpy(&oLo, candObj, 8);
    std::memcpy(&oHi, candObj + 8, 8);
    if (mLo == oLo && mHi == oHi) {
        return false;
    }
    g_csm_cached_map_mask_lo = mLo;
    g_csm_cached_map_mask_hi = mHi;
    g_csm_cached_obj_mask_lo = oLo;
    g_csm_cached_obj_mask_hi = oHi;
    __atomic_store_n(&g_csm_cached_map_mask_ready, 1u, __ATOMIC_RELEASE);
    mapLo = mLo;
    mapHi = mHi;
    objLo = oLo;
    objHi = oHi;
    return true;
}

struct CsmNodeClass {
    bool     inStaticSet; // Counts toward static signature & renders in StaticOnly Pass A
    bool     skipDraw;    // Skipped in DynamicOnly & DynamicOverlay Pass B
    uint64_t sigHash;     // 64-bit identity + transform/visibility hash for auto-invalidation
};

// ============================================================================
// GPU-Driven Tier 1/2 + RT Foundation: CPU 1 Static Entity Registry Tracker
// Zero static PT_TLS; zero overhead when `BB_GPU_SHADOW_MDI == 0`.
// ============================================================================
static constexpr uint32_t kMdiTableSlots = 16384u; // Power-of-two open-addressed table

struct GxMdiEntityRecord {
    uintptr_t nodePtr;
    uintptr_t modelResPtr;
    uint64_t  drawMask64;
    uint64_t  skipMaskLo;
    uint64_t  skipMaskHi;
    uint64_t  gbufSkipMaskLo;
    uint64_t  gbufSkipMaskHi;
    uint64_t  dispMaskLo;
    uint64_t  dispMaskHi;
    uintptr_t texOvr01Ptr;         // Active ModelIns ovr pointer for LOD 0/1 (0 if none)
    uintptr_t texOvr2Ptr;          // Active ModelIns ovr pointer for LOD 2 (0 if none)
    uintptr_t placeholderModelResPtr; // ModelRes that triggered `hasPlaceholderTex` (handles multi-ModelIns)
    uint64_t  placeholderTexVa;    // VA of detected TPF placeholder texture (0 if none)
    uint64_t  regTexVaHash;        // Hash of (subIdx, Diff0/Norm0/Diff1 VA) for in-place TPF hi-res swap detection
    uint64_t  regDolStateHash;     // Hash of d30 (flagD0, flagD1, DOL1/DOL2 VA, lmUv, lmTint) for async .btab DOL swap detection
    uint64_t  leK0;                // Saved LightEnvTable 6-tuple (itemEnv +0x108/+0x110/+0x120/+0x128)
    uint64_t  leK1;
    uint64_t  leK2;
    uint64_t  leK3;
    float     leF0;                // itemEnv +0x118
    float     leF1;                // itemEnv +0x130
    uint32_t  entitySlot;
    uint32_t  entityGen;
    uint32_t  lodBitmask;
    uint32_t  readySinceFrame;
    uint32_t  regFrame;            // Frame when this entity record was registered
    uint32_t  lastTexReprobeFrame; // Frame of last 15-frame TPF texture re-probe
    uint32_t  lastDolReprobeFrame; // Frame of last d30 DOL lightmap state re-probe
    uint32_t  lastTouchFrame;      // Last frame RT skip tables were touched (avoids repeat re-locks)
    uint16_t  placeholderSubIdx;   // First submesh index that hit placeholder texture
    uint8_t   hasPlaceholderTex;   // 1 iff any G-Buffer-eligible submesh hit placeholder tex
    uint8_t   placeholderUsesLod2; // 1 iff placeholder came from `ovrLod2` instead of `ovrLod01`
    uint8_t   placeholderModelIdx; // ModelIns index [0..3] that hit placeholder tex
    uint8_t   hasPlaceholderDol;   // 1 iff d30 had placeholder/zero DOL1 or DOL2 at registration (never disables MDI)
    uint8_t   hasLightEnvKey;      // 1 iff leK0..leF1 valid
    uint8_t   entityClass; // 1=PureOpaqueMdi, 2=MixedMdi, 3=Fallback
    uint8_t   lastLod;
    uint8_t   lastRawLod;
    uint8_t   lastActive;
    uint8_t   everReady;
    uint8_t   rtReadyPublished;
    uint8_t   rtGbufReadyPublished;
    uint8_t   inRtGbufTable;
    uint8_t   gbufPureAll;      // 1 iff 100% of entity submeshes are active G-Buffer MDI buckets {1L,2LAlb,2LFull,Cutout1L}
    uint8_t   gbufCoveredSubs;  // Count of G-Buffer MDI submeshes (telemetry on early entity skip)
    uint8_t   isObj;
    uint8_t   nodeKind;         // 1=DispEntity, 2=MapClusterB, 3=MapClusterA
    uint8_t   visibleModelMask; // Bitmask (bits 0..3) of visible ModelIns slots at registration
    uint8_t   gbufBucketMask;   // Bitmask (bits 1..4) of Tier 2 GbufPsoBuckets on this entity
};

struct GxMdiSyncResult {
    uint8_t     action;          // 0=Legacy, 1=SkipAll(PureOpaqueMdi), 2=MixedMdiReady(RT skip)
    uint8_t     gbufSkipAll;     // 1 iff pure G-Buffer MDI entity is ready+visible for early 0x3e skip
    uint16_t    gbufCoveredSubs; // Submesh count for skipped_legacy telemetry
    const void* modelRes;
    uint64_t    skipMaskLo;
    uint64_t    skipMaskHi;
};

__attribute__((visibility("hidden"))) static uint32_t g_mdi_table_lock = 0u;
__attribute__((visibility("hidden"))) static GxMdiEntityRecord g_mdi_table[kMdiTableSlots];
// Static BSS scratch for periodic tombstone-compacting rehash (0 stack / 0 PT_TLS / 0 CRT guard).
__attribute__((visibility("hidden"))) static GxMdiEntityRecord g_mdi_rehash_tmp[kMdiTableSlots];
__attribute__((visibility("hidden"))) static uint32_t g_mdi_table_live_count = 0u;
__attribute__((visibility("hidden"))) static uint32_t g_mdi_dol_burst_until_frame = 0u;
__attribute__((visibility("hidden"))) static uint32_t g_mdi_table_tombstone_count = 0u;
// Reverse O(1) lookup (`eslot -> g_mdi_table index + 1`, `0` = unmapped) maintained under `g_mdi_table_lock`.
__attribute__((visibility("hidden"))) static uint16_t g_mdi_eslot_to_table_idx[kMdiTableSlots] = {};
__attribute__((visibility("hidden"))) static uint64_t g_mdi_map_cluster_a_seen = 0ULL;
// Double-buffered per-frame OR-union of live map-area drawGroup masks (`*(ent+0x70)+0x08..0x27`).
// Populated strictly from live DispEntity instances visited this frame (zero cached pointers -> 0 UAF).
__attribute__((visibility("hidden"))) static uint32_t g_mdi_area_dg_or[2][8] = {};
__attribute__((visibility("hidden"))) static uint32_t g_mdi_area_dg_bank = 0u;
__attribute__((visibility("hidden"))) static uint8_t  g_shadow_bisect_force_legacy = 0u;
__attribute__((visibility("hidden"))) static uint8_t  g_gbuf_mdi_frame_skip_active = 0u;
__attribute__((visibility("hidden"))) static uint32_t g_gbuf_mdi_cur_frame_id = 0u;
// Lock-free per-entity LightEnvTable handle recorded strictly on Main Scene (passId 0x3e, viewIdx 0):
// bits [0..31]  = gbuf frameId
// bits [32..34] = worker id (0..7)
// bits [35..63] = entry index inside worker table (`hi`)
__attribute__((visibility("hidden"))) static uint64_t g_mdi_entity_light_env[kMdiTableSlots] = {};
// Compact 2 KiB atomic bitset of live `eslot`s with valid LightEnvTable state (P1-11: replaces
// monotonic high-water scan so `sub_2219540` & `bb_gx_resolve_gbuf_live_mat_ids` stay O(live)).
static constexpr uint32_t kMdiLeBitsetWords = kMdiTableSlots / 64u;
__attribute__((visibility("hidden"))) static uint64_t g_mdi_active_le_bits[kMdiLeBitsetWords] = {};

// Dense `eslot`-indexed 6-tuple cache so entities occluded/unvisited by CPU 1 BVH on frame F still
// resolve to their exact live compacted `LightEnvTable` index (`lightMgr + 0x5920/0x5928`).
struct GxMdiEntityLeTuple {
    uint64_t k0;
    uint64_t k1;
    uint64_t k2;
    uint64_t k3;
    float    f0;
    float    f1;
    uint32_t valid;
    uint32_t pad0;
};
__attribute__((visibility("hidden"))) static GxMdiEntityLeTuple g_mdi_entity_le_tuple[kMdiTableSlots] = {};

struct GxStaticCategoryMasks {
    uint64_t mapLo;
    uint64_t mapHi;
    uint64_t objLo;
    uint64_t objHi;
};

static inline void storeEntityLeTuple(uint32_t eslot, uint64_t k0, uint64_t k1, uint64_t k2,
                                      uint64_t k3, float f0, float f1) noexcept {
    if (eslot >= kMdiTableSlots) {
        return;
    }
    auto& dst = g_mdi_entity_le_tuple[eslot];
    dst.k0 = k0;
    dst.k1 = k1;
    dst.k2 = k2;
    dst.k3 = k3;
    dst.f0 = f0;
    dst.f1 = f1;
    __atomic_store_n(&dst.valid, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&g_mdi_active_le_bits[eslot >> 6u], 1ULL << (eslot & 63u), __ATOMIC_RELEASE);
}

static inline void clearEntityLeTuple(uint32_t eslot) noexcept {
    if (eslot >= kMdiTableSlots) {
        return;
    }
    __atomic_fetch_and(&g_mdi_active_le_bits[eslot >> 6u], ~(1ULL << (eslot & 63u)),
                       __ATOMIC_RELEASE);
    __atomic_store_n(&g_mdi_entity_le_tuple[eslot].valid, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mdi_entity_light_env[eslot], 0ULL, __ATOMIC_RELEASE);
}

struct GxMdiLightEnvFallback {
    uint64_t k0;
    uint64_t k1;
    uint64_t k2;
    uint64_t k3;
    float    f0;
    float    f1;
    uint8_t  valid;
};

static inline bool readEntityLightEnv6Tuple(const uint8_t* ent, uint8_t nodeKind,
                                            uint64_t& k0, uint64_t& k1,
                                            uint64_t& k2, uint64_t& k3,
                                            float& f0, float& f1) noexcept {
    if (!isSaneGuestPtr(ent) || (nodeKind != 1u && nodeKind != 2u)) {
        return false;
    }
    const size_t off = (nodeKind == 1u) ? gx_csm::kModelDispDrawParamOffset
                                        : gx_csm::kMapClusterBDrawParamOffset;
    const uint8_t* itemEnv = ent + off;
    k0 = *reinterpret_cast<const uint64_t*>(itemEnv + gx_csm::kDrawParamProbeKeyOffset);
    k1 = *reinterpret_cast<const uint64_t*>(itemEnv + gx_csm::kDrawParamLightEnvK1Offset);
    f0 = *reinterpret_cast<const float*>(itemEnv + gx_csm::kDrawParamLightEnvF0Offset);
    k2 = *reinterpret_cast<const uint64_t*>(itemEnv + gx_csm::kDrawParamLightEnvK2Offset);
    k3 = *reinterpret_cast<const uint64_t*>(itemEnv + gx_csm::kDrawParamLightEnvK3Offset);
    f1 = *reinterpret_cast<const float*>(itemEnv + gx_csm::kDrawParamLightEnvF1Offset);
    return true;
}

static inline void noteEntityLightEnvForMainScene(uint32_t eslot,
                                                  const uint8_t* ent,
                                                  uint8_t nodeKind,
                                                  const GxMdiLightEnvFallback* fallback) noexcept {
    if (eslot >= kMdiTableSlots) {
        return;
    }
    const uint32_t curGbufFid = __atomic_load_n(&g_gbuf_mdi_cur_frame_id, __ATOMIC_ACQUIRE);
    if (curGbufFid == 0u) {
        return;
    }
    uint8_t* lightMgr =
        *reinterpret_cast<uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrLightMgrSingleton));
    if (!isSaneGuestPtr(lightMgr) ||
        lightMgr[gx_csm::kLightMgrUseEnvTableFlagOffset] == 0u) {
        return;
    }
    const uint8_t* curWorker =
        *reinterpret_cast<const uint8_t* const*>(gx_guest_tls_slot(0x53e4658ULL));
    if (!isSaneGuestPtr(curWorker)) {
        return;
    }
    const uint32_t tlsWid = *reinterpret_cast<const uint32_t*>(curWorker + 0xa0u);
    if (tlsWid >= 8u) {
        return;
    }
    const uint8_t* workerTbl = *reinterpret_cast<const uint8_t* const*>(
        lightMgr + gx_csm::kLightMgrEnvTableBaseOffset + static_cast<size_t>(tlsWid) * 8u);
    if (!isSaneGuestPtr(workerTbl)) {
        return;
    }
    uint64_t k0 = 0ULL, k1 = 0ULL, k2 = 0ULL, k3 = 0ULL;
    float f0 = 0.0f, f1 = 0.0f;
    bool haveTuple = readEntityLightEnv6Tuple(ent, nodeKind, k0, k1, k2, k3, f0, f1);
    if (!haveTuple && fallback != nullptr && fallback->valid != 0u) {
        k0 = fallback->k0;
        k1 = fallback->k1;
        k2 = fallback->k2;
        k3 = fallback->k3;
        f0 = fallback->f0;
        f1 = fallback->f1;
        haveTuple = true;
    }
    if (!haveTuple) {
        return;
    }
    storeEntityLeTuple(eslot, k0, k1, k2, k3, f0, f1);
    using FindOrInsertFn = uint64_t (GX_SYSV_ABI *)(void*, const void*, const void*,
                                                    const void*, const void*, float, float);
    auto fn = reinterpret_cast<FindOrInsertFn>(GX_VMA(gx_csm::kVmaFnLightEnvTableFindOrInsert));
    const uint64_t handle =
        fn(lightMgr + gx_csm::kLightMgrLightEnvTableOffset, &k0, &k1, &k2, &k3, f0, f1);
    const uint64_t wid = handle & 0xFFFFFFFFULL;
    const uint64_t hi = handle >> 32u;
    if (wid >= 8ULL || hi >= 0x20000000ULL) {
        return;
    }
    const uint64_t packed = static_cast<uint64_t>(curGbufFid) | (wid << 32u) | (hi << 35u);
    __atomic_store_n(&g_mdi_entity_light_env[eslot], packed, __ATOMIC_RELEASE);
}

static inline void noteLiveAreaDrawGroupMask(const uint32_t* mask8) noexcept {
    const uint32_t bank = __atomic_load_n(&g_mdi_area_dg_bank, __ATOMIC_RELAXED) & 1u;
    for (uint32_t w = 0u; w < 8u; ++w) {
        const uint32_t bits = mask8[w];
        if (bits != 0u) {
            __atomic_fetch_or(&g_mdi_area_dg_or[bank][w], bits, __ATOMIC_RELAXED);
        }
    }
}

static inline void rotateLiveAreaDrawGroupBank() noexcept {
    const uint32_t nextBank = (__atomic_load_n(&g_mdi_area_dg_bank, __ATOMIC_RELAXED) ^ 1u) & 1u;
    for (uint32_t w = 0u; w < 8u; ++w) {
        __atomic_store_n(&g_mdi_area_dg_or[nextBank][w], 0u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_mdi_area_dg_bank, nextBank, __ATOMIC_RELEASE);
}

static inline bool hasAnyBitOverlap256(const uint32_t* a, const uint32_t* b) noexcept {
    uint32_t acc = 0u;
    for (uint32_t w = 0u; w < 8u; ++w) {
        acc |= (a[w] & b[w]);
    }
    return acc != 0u;
}

static inline const uint32_t* getStageRendActiveDrawGroupPtr() noexcept {
    const auto* ppStageRend =
        reinterpret_cast<uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrStageRendSingleton));
    if (ppStageRend != nullptr) {
        const uint8_t* pStageRend = *ppStageRend;
        if (isSaneGuestPtr(pStageRend)) {
            const uint8_t* pInner = *reinterpret_cast<uint8_t* const*>(pStageRend + 0x10u);
            if (isSaneGuestPtr(pInner)) {
                return reinterpret_cast<const uint32_t*>(
                    pInner + gx_csm::kStageRendActiveDrawGroupOff);
            }
        }
    }
    return nullptr;
}

// Mirrors eboot.bin DispEntity::EmitToPass (0x1d213c0..0x1d214b8) 1:1:
// Checks `(ent[0x210] & 7) == 7`, then tests 256-bit overlap of `ent+0x224` against
// `*(ent+0x70)+0x08` (when non-null) or `g_stageRend_5540298->[+0x10]+0x4e0`.
static inline bool isDispEntityVisibleAndNoteAreaDg(const uint8_t* ent) noexcept {
    if ((ent[gx_csm::kModelDispVisFlagsOffset] & 7u) != 7u) {
        return false;
    }
    const auto* entDg = reinterpret_cast<const uint32_t*>(ent + gx_csm::kModelDispDrawGroupOffset);
    const uint8_t* pAreaDg = *reinterpret_cast<const uint8_t* const*>(ent + 0x70u);
    if (isSaneGuestPtr(pAreaDg)) {
        const auto* areaMask = reinterpret_cast<const uint32_t*>(pAreaDg + 0x08u);
        if (!hasAnyBitOverlap256(areaMask, entDg)) {
            return false;
        }
        noteLiveAreaDrawGroupMask(areaMask);
        return true;
    }
    if (const uint32_t* stageDg = getStageRendActiveDrawGroupPtr()) {
        return hasAnyBitOverlap256(stageDg, entDg);
    }
    return true;
}

static inline uint32_t fillActiveShadowDrawGroup(uint32_t outDg[8]) noexcept {
    uint32_t anyBits = 0u;
    const uint32_t* stageDg = getStageRendActiveDrawGroupPtr();
    for (uint32_t w = 0u; w < 8u; ++w) {
        const uint32_t s = stageDg ? stageDg[w] : 0u;
        const uint32_t a0 = __atomic_load_n(&g_mdi_area_dg_or[0][w], __ATOMIC_RELAXED);
        const uint32_t a1 = __atomic_load_n(&g_mdi_area_dg_or[1][w], __ATOMIC_RELAXED);
        const uint32_t combined = s | a0 | a1;
        outDg[w] = combined;
        anyBits |= combined;
    }
    if (anyBits != 0u) {
        return (1u << 2); // kCullViewFlagHasDrawGroup
    }
    std::memset(outDg, 0xFF, 32u);
    return 0u;
}

// Render-Thread skip table writers (shared by Shadow MixedMdi and G-Buffer MDI tables;
// ALWAYS called under `lockMdiTable()`). Delegates to sealed helpers in `gx_csm_shadow_layout.h`
// so production code and standalone unit tests exercise identical state transitions.
static inline void rtMixedSkipOnRegisterLocked(uintptr_t key, uint64_t maskLo, uint64_t maskHi,
                                               uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableOnRegister(gx_csm::g_rt_mixed_skip_table, key, maskLo, maskHi, curFrame);
}
static inline void rtMixedSkipOnReadyLocked(uintptr_t key, uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableOnReady(gx_csm::g_rt_mixed_skip_table, key, curFrame);
}
static inline void rtMixedSkipTouchFrameLocked(uintptr_t key, uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableTouchFrame(gx_csm::g_rt_mixed_skip_table, key, curFrame);
}
static inline void rtMixedSkipOnRetireLocked(uintptr_t key, bool wasReadyPublished) noexcept {
    uint32_t curF = __atomic_load_n(&gx_csm::g_rt_mixed_cur_frame, __ATOMIC_RELAXED);
    if (curF == 0u) {
        curF = 1u;
    }
    gx_csm::RtSkipTableOnRetire(gx_csm::g_rt_mixed_skip_table, key, wasReadyPublished, curF);
}
static inline void rtMixedSkipPoisonIfPresentLocked(uintptr_t key) noexcept {
    gx_csm::RtSkipTablePoisonIfPresent(gx_csm::g_rt_mixed_skip_table, key);
}
static inline bool rtGbufSkipOnRegisterLocked(uintptr_t key, uint64_t maskLo, uint64_t maskHi,
                                              uint32_t curFrame,
                                              bool forbidMismatchPoison = false) noexcept {
    return gx_csm::RtSkipTableOnRegister(gx_csm::g_rt_gbuf_skip_table, key, maskLo, maskHi,
                                         curFrame, forbidMismatchPoison);
}
static inline void rtGbufSkipOnRegisterUnreadyLocked(uintptr_t key, uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableOnRegisterUnready(gx_csm::g_rt_gbuf_skip_table, key, curFrame);
}
static inline void rtGbufSkipOnReadyLocked(uintptr_t key, uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableOnReady(gx_csm::g_rt_gbuf_skip_table, key, curFrame);
}
static inline void rtGbufSkipTouchFrameLocked(uintptr_t key, uint32_t curFrame) noexcept {
    gx_csm::RtSkipTableTouchFrame(gx_csm::g_rt_gbuf_skip_table, key, curFrame);
}
static inline void rtGbufSkipOnRetireLocked(uintptr_t key, bool wasReadyPublished) noexcept {
    uint32_t curF = __atomic_load_n(&gx_csm::g_rt_mixed_cur_frame, __ATOMIC_RELAXED);
    if (curF == 0u) {
        curF = 1u;
    }
    gx_csm::RtSkipTableOnRetire(gx_csm::g_rt_gbuf_skip_table, key, wasReadyPublished, curF);
}
static inline void rtGbufSkipPoisonIfPresentLocked(uintptr_t key) noexcept {
    gx_csm::RtSkipTablePoisonIfPresent(gx_csm::g_rt_gbuf_skip_table, key);
}

static inline void lockMdiTable() noexcept {
    uint32_t spins = 0u;
    while (__atomic_exchange_n(&g_mdi_table_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        if ((++spins & 255u) == 0u) {
            __gx_sysv_yield();
        } else {
            __builtin_ia32_pause();
        }
    }
}

static inline void unlockMdiTable() noexcept {
    __atomic_store_n(&g_mdi_table_lock, 0u, __ATOMIC_RELEASE);
}

static inline void tombstoneMdiTableSlotLocked(GxMdiEntityRecord& rec) noexcept {
    if (rec.nodePtr > 1u && g_mdi_table_live_count > 0u) {
        --g_mdi_table_live_count;
    }
    if (rec.nodePtr != 1u) {
        ++g_mdi_table_tombstone_count;
    }
    rec = {};
    rec.nodePtr = 1u; // Tombstone: preserves probe chain while allowing reuse
    rec.entitySlot = 0xFFFFFFFFu;
}

static inline int findMdiTableSlotLocked(uintptr_t key, uint32_t hidx, int hintSlot = -1) noexcept {
    constexpr uint32_t mask = kMdiTableSlots - 1u;
    if (hintSlot >= 0 && static_cast<uint32_t>(hintSlot) < kMdiTableSlots &&
        g_mdi_table[hintSlot].nodePtr == key) {
        return hintSlot;
    }
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        const uint32_t idx = (hidx + probe) & mask;
        if (g_mdi_table[idx].nodePtr == key) {
            return static_cast<int>(idx);
        }
        if (g_mdi_table[idx].nodePtr == 0u) {
            break;
        }
    }
    return -1;
}

// Periodic tombstone compaction for long-running 10+h sessions (P1-11): whenever tombstones reach
// >= 12.5% (`2048`) of `g_mdi_table`, compact all live records back into optimal probe-0 slots
// under `g_mdi_table_lock` (called once per Main-Scene `0x3e` entry after draining retires).
static void maybeRehashMdiTableIfHighTombstones() noexcept {
    if (__atomic_load_n(&g_mdi_table_tombstone_count, __ATOMIC_RELAXED) < (kMdiTableSlots / 8u)) {
        return;
    }
    uint32_t droppedSlots[64];
    uint32_t droppedGens[64];
    uint32_t droppedCount = 0u;
    uint64_t phDropSub = 0ULL;

    lockMdiTable();
    if (g_mdi_table_tombstone_count >= (kMdiTableSlots / 8u)) {
        uint32_t kept = 0u;
        for (uint32_t i = 0u; i < kMdiTableSlots; ++i) {
            if (g_mdi_table[i].nodePtr > 1u) {
                g_mdi_rehash_tmp[kept++] = g_mdi_table[i];
            }
        }
        std::memset(g_mdi_table, 0, sizeof(g_mdi_table));
        std::memset(g_mdi_eslot_to_table_idx, 0, sizeof(g_mdi_eslot_to_table_idx));
        g_mdi_table_live_count = 0u;
        g_mdi_table_tombstone_count = 0u;
        constexpr uint32_t mask = kMdiTableSlots - 1u;
        for (uint32_t i = 0u; i < kept; ++i) {
            const auto& r = g_mdi_rehash_tmp[i];
            const uint32_t hidx = static_cast<uint32_t>(mixPtr64(r.nodePtr)) & mask;
            bool placed = false;
            for (uint32_t probe = 0u; probe < 16u; ++probe) {
                const uint32_t idx = (hidx + probe) & mask;
                if (g_mdi_table[idx].nodePtr == 0u) {
                    g_mdi_table[idx] = r;
                    if (r.entitySlot < kMdiTableSlots) {
                        g_mdi_eslot_to_table_idx[r.entitySlot] = static_cast<uint16_t>(idx + 1u);
                    }
                    ++g_mdi_table_live_count;
                    placed = true;
                    break;
                }
            }
            if (!placed) {
                if (r.isObj == 0u && r.entityClass == 2u) {
                    rtMixedSkipOnRetireLocked(r.modelResPtr, r.rtReadyPublished != 0u);
                }
                if (r.inRtGbufTable != 0u) {
                    rtGbufSkipOnRetireLocked(r.modelResPtr, r.rtGbufReadyPublished != 0u);
                }
                if (r.hasPlaceholderTex != 0u) {
                    ++phDropSub;
                }
                if (r.entitySlot != 0xFFFFFFFFu && r.entityGen != 0u && droppedCount < 64u) {
                    droppedSlots[droppedCount] = r.entitySlot;
                    droppedGens[droppedCount] = r.entityGen;
                    ++droppedCount;
                }
            }
        }
    }
    unlockMdiTable();

    if (phDropSub != 0ULL) {
        __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, phDropSub, __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0u; i < droppedCount; ++i) {
        clearEntityLeTuple(droppedSlots[i]);
        gx_direct_vk::StaticMeshReleaseSlot(droppedSlots[i], droppedGens[i]);
    }
}

static inline uint8_t resolveGxModelLod(uint8_t reqLod, uint32_t lodBitmask) noexcept {
    const uint32_t req = (reqLod <= 2u) ? static_cast<uint32_t>(reqLod) : 2u;
    if (req == 0u || ((lodBitmask >> req) & 1u) != 0u) {
        return static_cast<uint8_t>(req);
    }
    for (uint32_t p = req; p > 0u; --p) {
        if (((lodBitmask >> (p - 1u)) & 1u) != 0u) {
            return static_cast<uint8_t>(p - 1u);
        }
    }
    return 0u;
}

static inline uint8_t packLiveLodArg(uint8_t resolvedLod, uint8_t rawLod) noexcept {
    const uint8_t r = (resolvedLod <= 2u) ? resolvedLod : 2u;
    const uint8_t raw = (rawLod <= 2u) ? rawLod : 2u;
    return static_cast<uint8_t>(r | ((raw & 0x3u) << 2u) | 0x10u);
}

static inline uint8_t queryDispEntityLod(const uint8_t* ent, uint32_t lodBitmask,
                                         uint8_t* outRawLod = nullptr) noexcept {
    int32_t globalBias = 0;
    const auto* pGlobalBias = reinterpret_cast<const int32_t*>(GX_VMA(gx_csm::kVmaGlobalLodBiasInt32));
    if (isSaneGuestPtr(pGlobalBias)) {
        globalBias = *pGlobalBias;
    }
    int32_t rawCurLod = 0;
    const auto* pLodOff = *reinterpret_cast<const int32_t* const*>(ent + gx_csm::kModelDispLodPtrOffset);
    if (isSaneGuestPtr(pLodOff)) {
        rawCurLod = *pLodOff;
    }
    if (outRawLod) {
        *outRawLod = (rawCurLod <= 0) ? 0u : ((rawCurLod >= 2) ? 2u : static_cast<uint8_t>(rawCurLod));
    }
    const int32_t lodRaw = globalBias + rawCurLod;
    const uint8_t clamped = (lodRaw <= 0) ? 0u : ((lodRaw >= 2) ? 2u : static_cast<uint8_t>(lodRaw));
    return resolveGxModelLod(clamped, lodBitmask);
}

// Sealed from eboot.bin `0x1d24877..0x1d24898` (`MapClusterB::EmitToPass`):
// `lod = clamp(*(int32_t*)(*(void**)(ent + 0x770)) + *(int32_t*)0x5587d20, 0, 2)`.
static inline uint8_t queryMapClusterBLod(const uint8_t* ent, uint32_t lodBitmask,
                                          uint8_t* outRawLod = nullptr) noexcept {
    int32_t globalBias = 0;
    const auto* pGlobalBias = reinterpret_cast<const int32_t*>(GX_VMA(gx_csm::kVmaGlobalLodBiasInt32));
    if (isSaneGuestPtr(pGlobalBias)) {
        globalBias = *pGlobalBias;
    }
    int32_t rawCurLod = 0;
    const auto* pLodOff = *reinterpret_cast<const int32_t* const*>(ent + gx_csm::kMapClusterBLodPtrOffset);
    if (isSaneGuestPtr(pLodOff)) {
        rawCurLod = *pLodOff;
    }
    if (outRawLod) {
        *outRawLod = (rawCurLod <= 0) ? 0u : ((rawCurLod >= 2) ? 2u : static_cast<uint8_t>(rawCurLod));
    }
    const int32_t lodRaw = globalBias + rawCurLod;
    const uint8_t clamped = (lodRaw <= 0) ? 0u : ((lodRaw >= 2) ? 2u : static_cast<uint8_t>(lodRaw));
    return resolveGxModelLod(clamped, lodBitmask);
}

// Sealed from `LodManager::Update` (`0x1d41d82..0x1d41dfe`) & `GXCullVolume::UpdateFromCamera` (`0x2291c30`):
// Reads main-camera world position (`StageRend+0x50+0x80`), FOV/resolution LOD scale (`+0x150`),
// and live global LOD bias (`*(int32_t*)0x5587d20`).
static inline bool readMainCamLodParams(float outCamPos[3], float& outCamDistScale,
                                        int32_t& outGlobalLodBias) noexcept {
    outCamPos[0] = 0.0f;
    outCamPos[1] = 0.0f;
    outCamPos[2] = 0.0f;
    outCamDistScale = 1.0f;
    outGlobalLodBias = 0;
    const auto* pGlobalBias =
        reinterpret_cast<const int32_t*>(GX_VMA(gx_csm::kVmaGlobalLodBiasInt32));
    if (isSaneGuestPtr(pGlobalBias)) {
        outGlobalLodBias = *pGlobalBias;
    }
    const uint8_t* pCam = nullptr;
    const auto* pRootPtr =
        reinterpret_cast<const uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrStageRendSingleton));
    if (isSaneGuestPtr(pRootPtr)) {
        const uint8_t* pRoot = *pRootPtr;
        if (isSaneGuestPtr(pRoot)) {
            const uint8_t* pStageRend = *reinterpret_cast<const uint8_t* const*>(pRoot + 0x10u);
            if (isSaneGuestPtr(pStageRend)) {
                pCam = pStageRend + gx_csm::kStageRendMainCamCullVolOff;
            }
        }
    }
    if (!isSaneGuestPtr(pCam)) {
        const uint8_t* pFallback =
            reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaFallbackMainCamCullVol));
        if (isSaneGuestPtr(pFallback)) {
            pCam = pFallback;
        }
    }
    if (!isSaneGuestPtr(pCam)) {
        return false;
    }
    const auto* pos = reinterpret_cast<const float*>(pCam + gx_csm::kCullVolCamWorldPosOffset);
    const float distScale = *reinterpret_cast<const float*>(pCam + gx_csm::kCullVolLodDistScaleOffset);
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2]) ||
        !std::isfinite(distScale) || distScale <= 0.0f || distScale > 100.0f) {
        return false;
    }
    outCamPos[0] = pos[0];
    outCamPos[1] = pos[1];
    outCamPos[2] = pos[2];
    outCamDistScale = distScale;
    return true;
}

// Sealed from `LodEntry` (`0x1d42aa0` / `0x1d42ef0`), `DispEntity::UpdateLodCenter` (`0x1d217d0`),
// and `MapClusterB::EmitToPass` (`0x1d247e7`): extracts exact per-entity LOD box & `LOD_BANK`
// hysteresis thresholds into `GxStaticEntityRegHeader` for GPU LOD evaluation in `gbuf_cull.comp`
// and `shadow_cull.comp`. Falls back cleanly to CPU `entity_states & 3u` (`lod_desc_flags = 0`)
// if `LodEntry` is null or uses non-identity rotated OBB axes.
static inline void extractEntityLodDesc(const uint8_t* ent, uint8_t nodeKind,
                                        gx_csm::GxStaticEntityRegHeader& hdr) noexcept {
    hdr.lod_box_center[0] = 0.0f;
    hdr.lod_box_center[1] = 0.0f;
    hdr.lod_box_center[2] = 0.0f;
    hdr.lod_box_half_ext[0] = 0.0f;
    hdr.lod_box_half_ext[1] = 0.0f;
    hdr.lod_box_half_ext[2] = 0.0f;
    hdr.lv01_border = 1e9f;
    hdr.lv01_play = 0.0f;
    hdr.lv12_border = 1e9f;
    hdr.lv12_play = 0.0f;
    hdr.max_draw_dist_sq = 3.402823466e+38f; // FLT_MAX: Bloodborne static maps have no per-entity maxDrawDist
    hdr.lod_desc_flags = 0u;

    const size_t lodPtrOff =
        (nodeKind == 1u) ? gx_csm::kModelDispLodPtrOffset
                         : ((nodeKind == 2u) ? gx_csm::kMapClusterBLodPtrOffset : 0u);
    if (lodPtrOff == 0u || !isSaneGuestPtr(ent)) {
        return;
    }
    const uint8_t* pLod = *reinterpret_cast<const uint8_t* const*>(ent + lodPtrOff);
    if (!isSaneGuestPtr(pLod)) {
        return;
    }

    const auto* half = reinterpret_cast<const float*>(pLod + gx_csm::kLodEntryHalfExtentsOffset);
    const auto* ax = reinterpret_cast<const float*>(pLod + gx_csm::kLodEntryAxisXOffset);
    const auto* ay = reinterpret_cast<const float*>(pLod + gx_csm::kLodEntryAxisYOffset);
    const auto* az = reinterpret_cast<const float*>(pLod + gx_csm::kLodEntryAxisZOffset);
    const auto* ctr = reinterpret_cast<const float*>(pLod + gx_csm::kLodEntryWorldCenterOffset);

    const bool halfFinite = std::isfinite(half[0]) && std::isfinite(half[1]) && std::isfinite(half[2]) &&
                            half[0] >= 0.0f && half[1] >= 0.0f && half[2] >= 0.0f;
    const bool ctrFinite = std::isfinite(ctr[0]) && std::isfinite(ctr[1]) && std::isfinite(ctr[2]);
    const bool axesIdentity =
        std::isfinite(ax[0]) && std::isfinite(ax[1]) && std::isfinite(ax[2]) &&
        std::isfinite(ay[0]) && std::isfinite(ay[1]) && std::isfinite(ay[2]) &&
        std::isfinite(az[0]) && std::isfinite(az[1]) && std::isfinite(az[2]) &&
        std::fabs(ax[0] - 1.0f) < 1e-3f && std::fabs(ax[1]) < 1e-3f && std::fabs(ax[2]) < 1e-3f &&
        std::fabs(ay[0]) < 1e-3f && std::fabs(ay[1] - 1.0f) < 1e-3f && std::fabs(ay[2]) < 1e-3f &&
        std::fabs(az[0]) < 1e-3f && std::fabs(az[1]) < 1e-3f && std::fabs(az[2] - 1.0f) < 1e-3f;
    const bool axesZero =
        (ax[0] == 0.0f && ax[1] == 0.0f && ax[2] == 0.0f &&
         ay[0] == 0.0f && ay[1] == 0.0f && ay[2] == 0.0f &&
         az[0] == 0.0f && az[1] == 0.0f && az[2] == 0.0f);

    if (axesIdentity && halfFinite && ctrFinite &&
        (half[0] + half[1] + half[2] > 1e-4f || ctr[0] != 0.0f || ctr[1] != 0.0f || ctr[2] != 0.0f)) {
        hdr.lod_box_center[0] = ctr[0];
        hdr.lod_box_center[1] = ctr[1];
        hdr.lod_box_center[2] = ctr[2];
        hdr.lod_box_half_ext[0] = half[0];
        hdr.lod_box_half_ext[1] = half[1];
        hdr.lod_box_half_ext[2] = half[2];
    } else if (axesIdentity || axesZero) {
        // Fallback for MapClusterB before first EmitToPass populates LodEntry+0x10/+0x50:
        // exact same formula as 0x1d247fe..0x1d2486d / 0x1d217d0..0x1d21843.
        bool aabbOk = true;
        for (int i = 0; i < 3; ++i) {
            if (!std::isfinite(hdr.world_aabb_min[i]) || !std::isfinite(hdr.world_aabb_max[i]) ||
                hdr.world_aabb_max[i] < hdr.world_aabb_min[i]) {
                aabbOk = false;
                break;
            }
            hdr.lod_box_center[i] = 0.5f * (hdr.world_aabb_min[i] + hdr.world_aabb_max[i]);
            hdr.lod_box_half_ext[i] = 0.5f * (hdr.world_aabb_max[i] - hdr.world_aabb_min[i]);
        }
        if (!aabbOk) {
            return;
        }
    } else {
        // Non-identity rotated OBB axes -> fall back safely to CPU-resolved `entity_states & 3u`.
        return;
    }

    uint32_t descFlags = gx_csm::kEntityLodFlagValid;
    const uint8_t* pParam =
        *reinterpret_cast<const uint8_t* const*>(pLod + gx_csm::kLodEntryParamPtrOffset);
    if (isSaneGuestPtr(pParam)) {
        const float b01 = *reinterpret_cast<const float*>(pParam + gx_csm::kLodBankLv01BorderOffset);
        const float p01 = *reinterpret_cast<const float*>(pParam + gx_csm::kLodBankLv01PlayOffset);
        const float b12 = *reinterpret_cast<const float*>(pParam + gx_csm::kLodBankLv12BorderOffset);
        const float p12 = *reinterpret_cast<const float*>(pParam + gx_csm::kLodBankLv12PlayOffset);
        if (std::isfinite(b01) && std::isfinite(p01) && std::isfinite(b12) && std::isfinite(p12) &&
            b01 >= 0.0f && p01 >= 0.0f && b12 >= 0.0f && p12 >= 0.0f) {
            hdr.lv01_border = b01;
            hdr.lv01_play = p01;
            hdr.lv12_border = b12;
            hdr.lv12_play = p12;
            descFlags |= gx_csm::kEntityLodFlagHasParam;
        } else {
            return;
        }
    }
    hdr.lod_desc_flags = descFlags;
}

static void deactivateMdiTrackedEntity(const void* pNode) noexcept {
    if ((gx_direct_vk::GpuShadowMdiMode() == 0u && gx_direct_vk::GpuGbufMdiMode() == 0u) ||
        pNode == nullptr) {
        return;
    }
    const uintptr_t key = reinterpret_cast<uintptr_t>(pNode);
    const uint32_t mask = kMdiTableSlots - 1u;
    uint32_t idx = static_cast<uint32_t>(mixPtr64(key)) & mask;
    lockMdiTable();
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        auto& rec = g_mdi_table[(idx + probe) & mask];
        if (rec.nodePtr == 0u) {
            break;
        }
        if (rec.nodePtr == key) {
            if (rec.isObj == 0u && rec.entityClass == 2u) {
                rtMixedSkipOnRetireLocked(rec.modelResPtr, rec.rtReadyPublished != 0u);
            }
            if (rec.inRtGbufTable != 0u) {
                rtGbufSkipOnRetireLocked(rec.modelResPtr, rec.rtGbufReadyPublished != 0u);
            }
            if (rec.hasPlaceholderTex != 0u) {
                __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, 1ULL, __ATOMIC_RELAXED);
            }
            if (rec.entitySlot != 0xFFFFFFFFu && rec.entityGen != 0u) {
                if (rec.entitySlot < kMdiTableSlots) {
                    g_mdi_eslot_to_table_idx[rec.entitySlot] = 0u;
                }
                clearEntityLeTuple(rec.entitySlot);
                gx_direct_vk::StaticMeshReleaseSlot(rec.entitySlot, rec.entityGen);
            }
            tombstoneMdiTableSlotLocked(rec);
            break;
        }
    }
    unlockMdiTable();
}

// Reactive generation-safe retire bridge (`BindlessRegistry` / `StaticMeshRegistry` -> CPU 1):
// immediately retires & tombstones live MDI entities whose material/DOL textures, VB/IB buffers,
// or duplicate `<Map` replacements were retired on CPU 3. Checks `rec.entityGen <= reqGen` BEFORE
// mutating `g_mdi_eslot_to_table_idx` or `rec` so a delayed bit can never clobber a freshly
// recycled occupant in the same `eslot`.
static void retireMdiEntitiesByEslots(const uint32_t* eslots, const uint32_t* gens,
                                      uint32_t count) noexcept {
    if (!eslots || count == 0u) {
        return;
    }
    uint32_t relSlots[128];
    uint32_t relGens[128];
    uint32_t relCount = 0u;
    uint64_t phSub = 0ULL;
    uint64_t resyncAdd = 0ULL;

    lockMdiTable();
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t eslot = eslots[i];
        const uint32_t reqGen = gens ? gens[i] : 0u;
        if (eslot >= kMdiTableSlots) {
            continue;
        }
        const uint16_t packedIdx = g_mdi_eslot_to_table_idx[eslot];
        if (packedIdx == 0u) {
            continue;
        }
        const uint32_t tidx = static_cast<uint32_t>(packedIdx - 1u);
        if (tidx >= kMdiTableSlots) {
            g_mdi_eslot_to_table_idx[eslot] = 0u;
            continue;
        }
        auto& rec = g_mdi_table[tidx];
        if (rec.nodePtr <= 1u || rec.entitySlot != eslot) {
            g_mdi_eslot_to_table_idx[eslot] = 0u;
            continue;
        }
        // Generation guard: never clobber a newer recycled occupant in `eslot`.
        if (reqGen != 0u && rec.entityGen > reqGen) {
            continue;
        }
        g_mdi_eslot_to_table_idx[eslot] = 0u;
        if (rec.isObj == 0u && rec.entityClass == 2u) {
            rtMixedSkipOnRetireLocked(rec.modelResPtr, rec.rtReadyPublished != 0u);
        }
        if (rec.inRtGbufTable != 0u) {
            rtGbufSkipOnRetireLocked(rec.modelResPtr, rec.rtGbufReadyPublished != 0u);
        }
        if (rec.hasPlaceholderTex != 0u) {
            ++phSub;
        }
        ++resyncAdd;
        if (rec.entityGen != 0u && relCount < 128u) {
            relSlots[relCount] = eslot;
            relGens[relCount] = rec.entityGen;
            ++relCount;
        }
        tombstoneMdiTableSlotLocked(rec);
    }
    unlockMdiTable();

    if (phSub != 0ULL) {
        __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, phSub, __ATOMIC_RELAXED);
    }
    if (resyncAdd != 0ULL) {
        __atomic_fetch_add(&gx_csm::g_gbuf_placeholder_resynced, resyncAdd, __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0u; i < relCount; ++i) {
        clearEntityLeTuple(relSlots[i]);
        gx_direct_vk::StaticMeshReleaseSlot(relSlots[i], relGens[i]);
    }
}

static void drainRetiredTexEntitiesOnce() noexcept {
    uint32_t batch[128];
    uint32_t gens[128];
    for (uint32_t iter = 0u; iter < 128u; ++iter) {
        const uint32_t n = gx_direct_vk::StaticMeshDrainRetiredTexEntities(batch, gens, 128u);
        if (n == 0u) {
            break;
        }
        retireMdiEntitiesByEslots(batch, gens, n);
        if (n < 128u) {
            break;
        }
    }
}

template <size_t N>
static inline bool u16ContainsAscii(const char16_t* str, size_t len, const char (&needle)[N]) noexcept {
    constexpr size_t nlen = N - 1u;
    if (str == nullptr || nlen == 0u || nlen > len) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= len; ++i) {
        bool match = true;
        for (size_t j = 0u; j < nlen; ++j) {
            if (static_cast<uint16_t>(str[i + j]) != static_cast<uint8_t>(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static inline bool isAnimatedOrSpecialFlverSpx(const uint8_t* flverMat) noexcept {
    if (!isSaneGuestPtr(flverMat)) {
        return false;
    }
    const uint64_t len = *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrLenOffset);
    const uint64_t cap = *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrCapOffset);
    if (len == 0u || len > 256u) {
        return false;
    }
    const char16_t* spx = (cap >= 8u)
                              ? *reinterpret_cast<const char16_t* const*>(
                                    flverMat + gx_csm::kFlverMatSpxStrDataOffset)
                              : reinterpret_cast<const char16_t*>(
                                    flverMat + gx_csm::kFlverMatSpxStrDataOffset);
    if (!isSaneGuestPtr(spx)) {
        return false;
    }
    // Sealed from all 71 unique .spx shaders in allmaterialbnd.mtdbnd.dcx:
    // keep wind/foliage, cloth, water, displacement/tessellation, stream-out, and hair on legacy path.
    return u16ContainsAscii(spx, static_cast<size_t>(len), "Grass") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Cloth") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Water") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Displacement") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "SOPos") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Hair");
}

// Stage 2B RT-only static material exclusion filter:
// Keep low swaying ground grass (`Grass`), translucent `Water`, CPU-simulated `Cloth`,
// stream-out `SOPos`, and `Hair` out of Static RT BLAS (preserving RT traversal speed & zero noise),
// while admitting solid displaced/snow/tessellated architecture (`Displacement`, `Snow`, PN-Triangle
// tree trunks) as RT-only (`is_shadow_caster = 0`, `pso_bucket_id = 0`) so Shadow & G-Buffer MDI
// stay 100% untouched on legacy shaders.
static inline bool isRtExcludedStaticFlverSpx(const uint8_t* flverMat) noexcept {
    if (!isSaneGuestPtr(flverMat)) {
        return false;
    }
    const uint64_t len = *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrLenOffset);
    const uint64_t cap = *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrCapOffset);
    if (len == 0u || len > 256u) {
        return false;
    }
    const char16_t* spx = (cap >= 8u)
                              ? *reinterpret_cast<const char16_t* const*>(
                                    flverMat + gx_csm::kFlverMatSpxStrDataOffset)
                              : reinterpret_cast<const char16_t*>(
                                    flverMat + gx_csm::kFlverMatSpxStrDataOffset);
    if (!isSaneGuestPtr(spx)) {
        return false;
    }
    return u16ContainsAscii(spx, static_cast<size_t>(len), "Grass") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Cloth") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Water") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "SOPos") ||
           u16ContainsAscii(spx, static_cast<size_t>(len), "Hair");
}

template <size_t N>
static inline bool u16EqualsAscii(const char16_t* str, const char (&lit)[N]) noexcept {
    if (str == nullptr) {
        return false;
    }
    constexpr size_t nlen = N - 1u;
    for (size_t i = 0u; i < nlen; ++i) {
        if (static_cast<uint16_t>(str[i]) != static_cast<uint8_t>(lit[i])) {
            return false;
        }
    }
    return str[nlen] == 0u;
}

// Sealed from eboot.bin `0x0e55c70` (`AddTextureEntry`: `entry + 0x20` = `semanticName`, `entry + 0x10` = `texType`),
// `0x5360720` (35-entry semantic->slot table), and 1,500 real map `.flver.dcx` files (85,594 textures):
// maps a material texture entry strictly by semantic name first (because `.spx` shaders bind shader-specific
// `psSlot` indices via `0x0e44d40`), falling back to `(texType, psSlot)` only when `semanticName` is null/empty.
static inline int mapTextureSemanticToMatSlot(const char16_t* semName,
                                              uint32_t texType,
                                              int32_t psSlot) noexcept {
    if (isSaneGuestPtr(semName) && semName[0] != 0u) {
        if (u16EqualsAscii(semName, "g_DiffuseTexture") || u16EqualsAscii(semName, "g_Diffuse")) {
            return 0; // kMatTexDiffuse0
        }
        if (u16EqualsAscii(semName, "g_BumpmapTexture")) {
            return 1; // kMatTexNormal0
        }
        if (u16EqualsAscii(semName, "g_SpecularTexture")) {
            return 2; // kMatTexSpec0
        }
        if (u16EqualsAscii(semName, "g_ShininessTexture")) {
            return 3; // kMatTexShininess0
        }
        if (u16EqualsAscii(semName, "g_DiffuseTexture2")) {
            return 4; // kMatTexDiffuse1
        }
        if (u16EqualsAscii(semName, "g_BumpmapTexture2")) {
            return 5; // kMatTexNormal1
        }
        if (u16EqualsAscii(semName, "g_SpecularTexture2")) {
            return 6; // kMatTexSpec1
        }
        if (u16EqualsAscii(semName, "g_ShininessTexture2")) {
            return 7; // kMatTexShininess1
        }
        if (u16EqualsAscii(semName, "g_BlendMaskTexture")) {
            return 8; // kMatTexBlendMask
        }
        if (u16EqualsAscii(semName, "g_DetailBumpmapTexture")) {
            return 9; // kMatTexDetailBump
        }
        if (u16EqualsAscii(semName, "g_DOLTexture1") || u16EqualsAscii(semName, "g_GITexture") ||
            u16EqualsAscii(semName, "g_RNMTexture1") ||
            u16EqualsAscii(semName, "g_EmissiveTexture")) {
            return 10; // kMatTexLightmapDol1 (aliased to kMatTexEmissive on Emi materials; 0/47 emissive MTDs use DOL)
        }
        if (u16EqualsAscii(semName, "g_DOLTexture2") || u16EqualsAscii(semName, "g_RNMTexture2") ||
            u16EqualsAscii(semName, "g_EmissiveTexture2")) {
            return 11; // kMatTexLightmapDol2 (aliased to layer-2 emissive on M[ARSN]_m_em.mtd)
        }
        return -1; // Intentionally unmapped auxiliary texture (Displacement, Detail2, BloodMask, etc.)
    }

    // Fallback when `semanticName == nullptr` (missing-texture default entry from `0x2256524`/`0x2256590`).
    switch (texType) {
    case 1u: // Diffuse
        if (psSlot == 0) return 0;
        if (psSlot == 7) return 4;
        return -1;
    case 2u: // Specular
        if (psSlot == 1) return 2;
        if (psSlot == 8) return 6;
        return -1;
    case 3u: // Shininess
        if (psSlot == 2) return 3;
        if (psSlot == 9) return 7;
        return -1;
    case 5u: // Bumpmap
        if (psSlot == 3) return 1;
        if (psSlot == 10) return 5;
        return -1;
    case 6u: // DetailBumpmap
        return (psSlot == 4) ? 9 : -1;
    case 8u: // Lightmap (DOL / GI / RNM)
        if (psSlot == 26) return 10;
        if (psSlot == 27) return 11;
        return -1;
    case 9u: // BlendMask
        return 8;
    default:
        return -1;
    }
}

static inline uint32_t encodeFlverWrapMode(uint8_t wrapU, uint8_t wrapV) noexcept {
    if (wrapU != 0u && wrapV != 0u) {
        return 0u; // Repeat / Repeat
    }
    if (wrapU == 0u && wrapV == 0u) {
        return 1u; // Clamp / Clamp
    }
    return (wrapU == 0u) ? 2u : 3u; // 2 = ClampU/RepeatV, 3 = RepeatU/ClampV
}

// One-shot fast-path flag: set to 1 once BindlessRegistry finishes collecting the first 8 unique
// `sem_miss` semantic names (or when BB_GPU_BINDLESS != 2), keeping steady-state overhead 0 ns.
__attribute__((visibility("hidden"))) constinit uint32_t g_bindless_sem_miss_done = 0u;

// Sealed from eboot.bin `0x2256547` (`file 0x225a547`) and `GXDeviceSingletonAndCameraFrustum.cpp:3040-3067`:
// global default placeholder `slotObj` (`GXFlverDoubleBufferedSlot`, vtbl `0x535fe40`, wrapping 1x1 white `pTex0`)
// bound to material texture slots before `.tpf` streaming completes.
static inline const void* getDefaultPlaceholderTexObj() noexcept {
    const auto* dev = *reinterpret_cast<const uint8_t* const*>(
        GX_VMA(gx_csm::kVmaPtrGxDeviceSingleton));
    if (!isSaneGuestPtr(dev)) {
        return nullptr;
    }
    const void* obj = *reinterpret_cast<void* const*>(dev + gx_csm::kGxDeviceDefaultTexObjOffset);
    return isSaneGuestPtr(obj) ? obj : nullptr;
}

static inline uint64_t getDefaultPlaceholderTexVa(const void* defaultTexObj) noexcept {
    if (!isSaneGuestPtr(defaultTexObj)) {
        return 0ULL;
    }
    using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
    void* const* svt = *reinterpret_cast<void* const* const*>(defaultTexObj);
    if (!isSaneGuestPtr(svt) || !isSaneGuestPtr(svt[3])) {
        return 0ULL;
    }
    const uint8_t* texWrap = reinterpret_cast<GetPtrFn>(svt[3])(const_cast<void*>(defaultTexObj));
    if (!isSaneGuestPtr(texWrap)) {
        return 0ULL;
    }
    void* const* wvt = *reinterpret_cast<void* const* const*>(texWrap);
    if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
        return 0ULL;
    }
    const uint8_t* srv = reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(texWrap));
    const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
    if (!isSaneGuestPtr(srv) || *reinterpret_cast<const uintptr_t*>(srv) != expectedSrvVtbl) {
        return 0ULL;
    }
    const uint64_t q0 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
    const uint64_t q1 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
    if (((q1 >> 60u) & 0xFu) != 9u) {
        return 0ULL;
    }
    return (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
}

// Sealed from eboot.bin `0x0e553b0` (`Material_BindTextures`), `0x0e55c70` (`AddTextureEntry`),
// `0x5360720` (semantic table), and `0x2166ad8` (`GXDevice::CreateShaderResourceView` vtable `0x535f460`, T# at `+0x10`):
// extracts up to 12 real GPU texture base VAs + sRGB mask + UV0/1 scale + 4-group wrap sampler modes
// from `resolvedMat + 0xb0`, forwards raw 8-dword `T#` descriptors to `BindlessRegistry` for
// self-sufficient TextureCache materialization, detects unstreamed TPF placeholder textures,
// and records per-gate failure counts into `ioDiag[8]`.
static inline void extractMaterialTexturesFromResolvedMat(
    const uint8_t* resolvedMat,
    void* ovr,
    uint64_t outTexAddrs[12],
    uint16_t& outSrgbMask,
    uint16_t& outPresentMask,
    float outUvScale01[4],
    float outUvScale23[4],
    uint32_t& outSamplerWrapPack,
    uint32_t ioDiag[8],
    bool& outHasPlaceholder,
    uint64_t& outPlaceholderVa,
    bool& outUvScaleMismatchL0,
    bool& outUvScaleMismatchL1,
    bool& outHasEmissiveTex) noexcept {
    for (int i = 0; i < 12; ++i) {
        outTexAddrs[i] = 0ULL;
    }
    outSrgbMask = 0u;
    outPresentMask = 0u;
    outUvScale01[0] = 1.0f;
    outUvScale01[1] = 1.0f;
    outUvScale01[2] = 1.0f;
    outUvScale01[3] = 1.0f;
    outUvScale23[0] = 1.0f;
    outUvScale23[1] = 1.0f;
    outUvScale23[2] = 1.0f;
    outUvScale23[3] = 1.0f;
    outSamplerWrapPack = 0u; // Default all 4 groups to Repeat/Repeat (slot 0)
    outHasPlaceholder = false;
    outPlaceholderVa = 0ULL;
    outUvScaleMismatchL0 = false;
    outUvScaleMismatchL1 = false;
    outHasEmissiveTex = false;
    if (!isSaneGuestPtr(resolvedMat)) {
        ++ioDiag[0]; // bad_mat
        return;
    }
    const auto* base = *reinterpret_cast<const uint8_t* const*>(
        resolvedMat + gx_csm::kResolvedMatTexBeginOffset);
    const auto* end = *reinterpret_cast<const uint8_t* const*>(
        resolvedMat + gx_csm::kResolvedMatTexEndOffset);
    if (!isSaneGuestPtr(base) || !isSaneGuestPtr(end) || end <= base) {
        ++ioDiag[1]; // empty_list
        return;
    }
    const size_t diff = static_cast<size_t>(end - base);
    const size_t count = diff / gx_csm::kMatTexEntryStride;
    if (count == 0u || count > 32u) {
        ++ioDiag[1]; // empty_list
        return;
    }
    const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
    const void* defaultTexObj = getDefaultPlaceholderTexObj();
    const uint64_t defaultTexVa = getDefaultPlaceholderTexVa(defaultTexObj);
    using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
    uint8_t groupWrapSetMask = 0u;
    uint32_t collectedTSharps[12][8];
    uint32_t collectedTSharpCount = 0u;
    bool diff0HitDefault = false;
    float slotUvScale[12][2]{};
    uint16_t slotUvSetMask = 0u;

    for (size_t i = 0u; i < count; ++i) {
        const uint8_t* entry = base + i * gx_csm::kMatTexEntryStride;
        const int32_t psSlot =
            *reinterpret_cast<const int32_t*>(entry + gx_csm::kMatTexEntrySlotOffset);
        const uint32_t texType =
            *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryTypeOffset);
        const auto* semName =
            *reinterpret_cast<const char16_t* const*>(entry + gx_csm::kMatTexEntrySemNameOffset);
        const int dstIdx = mapTextureSemanticToMatSlot(semName, texType, psSlot);
        const bool isEmissiveSem =
            isSaneGuestPtr(semName) &&
            (u16EqualsAscii(semName, "g_EmissiveTexture") ||
             u16EqualsAscii(semName, "g_EmissiveTexture2"));
        if (dstIdx < 0) {
            ++ioDiag[2]; // sem_miss
            if (__atomic_load_n(&g_bindless_sem_miss_done, __ATOMIC_RELAXED) == 0u) {
                char ascii[48];
                size_t n = 0u;
                if (isSaneGuestPtr(semName) && semName[0] != 0u) {
                    while (n + 1u < sizeof(ascii) && semName[n] != 0u) {
                        const uint16_t ch = static_cast<uint16_t>(semName[n]);
                        ascii[n++] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
                    }
                    ascii[n] = '\0';
                } else {
                    ascii[0] = '<'; ascii[1] = 'n'; ascii[2] = 'u'; ascii[3] = 'l';
                    ascii[4] = 'l'; ascii[5] = '>'; ascii[6] = '\0';
                }
                if (gx_direct_vk::BindlessNoteSemMiss(ascii, texType, psSlot) != 0) {
                    __atomic_store_n(&g_bindless_sem_miss_done, 1u, __ATOMIC_RELAXED);
                }
            }
            continue;
        }
        const uint8_t wrapU = entry[gx_csm::kMatTexEntryWrapUOffset];
        const uint8_t wrapV = entry[gx_csm::kMatTexEntryWrapVOffset];
        const uint32_t wrapMode = encodeFlverWrapMode(wrapU, wrapV);
        auto setGroupWrap = [&](uint32_t group, bool force) noexcept {
            const uint8_t bit = static_cast<uint8_t>(1u << group);
            if (force || (groupWrapSetMask & bit) == 0u) {
                groupWrapSetMask |= bit;
                outSamplerWrapPack =
                    (outSamplerWrapPack & ~(3u << (group * 2u))) | (wrapMode << (group * 2u));
            }
        };
        const float entrySx =
            *reinterpret_cast<const float*>(entry + gx_csm::kMatTexEntryUvScaleXOffset);
        const float entrySy =
            *reinterpret_cast<const float*>(entry + gx_csm::kMatTexEntryUvScaleYOffset);
        const bool entryScaleValid =
            std::isfinite(entrySx) && std::isfinite(entrySy) && entrySx != 0.0f && entrySy != 0.0f;
        if (entryScaleValid) {
            slotUvScale[dstIdx][0] = entrySx;
            slotUvScale[dstIdx][1] = entrySy;
            slotUvSetMask |= static_cast<uint16_t>(1u << dstIdx);
        }
        if (dstIdx == 0) {
            setGroupWrap(0u, true);
            if (entryScaleValid) {
                outUvScale01[0] = entrySx;
                outUvScale01[1] = entrySy;
            }
        } else if (dstIdx == 1) {
            setGroupWrap(0u, false);
            if (entryScaleValid) {
                outUvScale23[0] = entrySx;
                outUvScale23[1] = entrySy;
            }
        } else if (dstIdx == 2 || dstIdx == 3) {
            setGroupWrap(0u, false);
        } else if (dstIdx == 4) {
            setGroupWrap(1u, true);
            if (entryScaleValid) {
                outUvScale01[2] = entrySx;
                outUvScale01[3] = entrySy;
            }
        } else if (dstIdx == 5 || dstIdx == 6 || dstIdx == 7) {
            setGroupWrap(1u, false);
        } else if (dstIdx == 8) {
            setGroupWrap(1u, false);
            if (entryScaleValid) {
                outUvScale23[2] = entrySx;
                outUvScale23[3] = entrySy;
            }
        } else if (dstIdx == 9) {
            setGroupWrap(2u, true);
        } else if (dstIdx == 10) {
            setGroupWrap(3u, true);
            if (isEmissiveSem && entryScaleValid && ((slotUvSetMask & 1u) == 0u)) {
                outUvScale01[0] = entrySx;
                outUvScale01[1] = entrySy;
            }
        }
        // Match `GameEngine_Material_BindTexturesOvr` (0x0e557f0): when `ovr != nullptr`, resolve
        // `ovr->vtbl[3](ovr, *(u32*)(entry + 0x28))` first, falling back to `slotObj -> svt[3]`
        // only when `ovr` returns nullptr.
        const uint8_t* texWrap = nullptr;
        bool isDefaultObj = false;
        if (ovr != nullptr) {
            using GetTexOvrFn = const uint8_t* (GX_SYSV_ABI *)(void*, uint32_t);
            const uint32_t ovrKey =
                *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryOvrKeyOffset);
            void* const* ovt = *reinterpret_cast<void* const* const*>(ovr);
            if (isSaneGuestPtr(ovt) && isSaneGuestPtr(ovt[3])) {
                const uint8_t* w = reinterpret_cast<GetTexOvrFn>(ovt[3])(ovr, ovrKey);
                if (isSaneGuestPtr(w)) {
                    texWrap = w;
                }
            }
        }
        if (texWrap == nullptr) {
            void* slotObj = *reinterpret_cast<void* const*>(entry + gx_csm::kMatTexEntrySlotObjOffset);
            if (!isSaneGuestPtr(slotObj)) {
                ++ioDiag[3]; // bad_slotObj
                continue;
            }
            isDefaultObj = (defaultTexObj != nullptr && slotObj == defaultTexObj);
            void* const* svt = *reinterpret_cast<void* const* const*>(slotObj);
            if (!isSaneGuestPtr(svt) || !isSaneGuestPtr(svt[3])) {
                ++ioDiag[3]; // bad_slotObj
                continue;
            }
            texWrap = reinterpret_cast<GetPtrFn>(svt[3])(slotObj);
            if (!isSaneGuestPtr(texWrap)) {
                ++ioDiag[4]; // bad_texWrap
                continue;
            }
        }
        void* const* wvt = *reinterpret_cast<void* const* const*>(texWrap);
        if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
            ++ioDiag[4]; // bad_texWrap
            continue;
        }
        const uint8_t* srv = reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(texWrap));
        if (!isSaneGuestPtr(srv) || *reinterpret_cast<const uintptr_t*>(srv) != expectedSrvVtbl) {
            ++ioDiag[5]; // bad_srvVtbl
            continue;
        }
        const uint64_t q0 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
        const uint64_t q1 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
        const uint64_t imgType = (q1 >> 60u) & 0xFu;
        if (imgType != 9u) { // Gcn::ImageType::Color2D == 9
            ++ioDiag[6]; // bad_imgType
            continue;
        }
        const uint64_t guestVa = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
        if (guestVa == 0ULL) {
            ++ioDiag[7]; // zero_va
            continue;
        }
        if (dstIdx == 0 && (isDefaultObj || (defaultTexVa != 0ULL && guestVa == defaultTexVa))) {
            diff0HitDefault = true;
            if (outPlaceholderVa == 0ULL) {
                outPlaceholderVa = guestVa;
            }
        }
        const uint32_t dataFmt = static_cast<uint32_t>((q0 >> 52u) & 0x3Fu);
        const uint32_t numFmt = static_cast<uint32_t>((q0 >> 58u) & 0xFu);
        // Match Gcn::RemapNumberFormat + GcnToVk::TrySurfaceFormat (only 7 GCN formats have a
        // Vulkan sRGB equivalent: Format8=1, Format8_8=3, Format8_8_8_8=10, Bc1=35, Bc2=36,
        // Bc3=37, Bc7=41). BC4 (38), BC5 (39), and BC6 (40) remap NumberFormat::Srgb -> Unorm.
        const bool isSrgb =
            (numFmt == 9u) && (dataFmt == 1u || dataFmt == 3u || dataFmt == 10u ||
                               dataFmt == 35u || dataFmt == 36u || dataFmt == 37u || dataFmt == 41u);
        outTexAddrs[dstIdx] = guestVa;
        outPresentMask |= static_cast<uint16_t>(1u << dstIdx);
        if (isEmissiveSem) {
            outHasEmissiveTex = true;
        }
        if (isSrgb) {
            outSrgbMask |= static_cast<uint16_t>(1u << dstIdx);
        }
        if (collectedTSharpCount < 12u) {
            std::memcpy(collectedTSharps[collectedTSharpCount],
                        srv + gx_csm::kCgSrvTSharpOffset, 32u);
            ++collectedTSharpCount;
        }
    }
    const uint64_t d0 = outTexAddrs[0];
    const uint64_t n0 = outTexAddrs[1];
    const uint64_t s0 = outTexAddrs[2];
    const bool dupAllThree = (d0 != 0ULL && n0 != 0ULL && s0 != 0ULL && d0 == n0 && d0 == s0);
    if (diff0HitDefault || dupAllThree) {
        outHasPlaceholder = true;
        if (outPlaceholderVa == 0ULL) {
            outPlaceholderVa = d0;
        }
    }
    // Sealed UV scale parity check (zero GpuMaterialEntry growth):
    // Layer 0 (`spec0`/`shin0`) shares `diff0` UV scale in MDI shaders; Layer 1 (`norm1`/`spec1`/
    // `shin1` in 2LFull) shares `diff1` UV scale. Flag mismatches so rare outlier materials stay on Legacy.
    auto scalesDiffer = [](float ax, float ay, float bx, float by) noexcept -> bool {
        return (std::fabs(ax - bx) > 1e-4f) || (std::fabs(ay - by) > 1e-4f);
    };
    if ((((slotUvSetMask >> 2) & 1u) != 0u &&
         scalesDiffer(slotUvScale[2][0], slotUvScale[2][1], outUvScale01[0], outUvScale01[1])) ||
        (((slotUvSetMask >> 3) & 1u) != 0u &&
         scalesDiffer(slotUvScale[3][0], slotUvScale[3][1], outUvScale01[0], outUvScale01[1]))) {
        outUvScaleMismatchL0 = true;
    }
    if ((((slotUvSetMask >> 5) & 1u) != 0u &&
         scalesDiffer(slotUvScale[5][0], slotUvScale[5][1], outUvScale01[2], outUvScale01[3])) ||
        (((slotUvSetMask >> 6) & 1u) != 0u &&
         scalesDiffer(slotUvScale[6][0], slotUvScale[6][1], outUvScale01[2], outUvScale01[3])) ||
        (((slotUvSetMask >> 7) & 1u) != 0u &&
         scalesDiffer(slotUvScale[7][0], slotUvScale[7][1], outUvScale01[2], outUvScale01[3]))) {
        outUvScaleMismatchL1 = true;
    }
    if (collectedTSharpCount > 0u) {
        gx_direct_vk::BindlessNoteTexTSharps(&collectedTSharps[0][0], collectedTSharpCount);
    }
}

// Fast read-only re-probe called every ~15 frames for entities registered while `.tpf` streaming
// was incomplete: checks whether `resolvedMat + 0xb0` of `subIdx` now resolves to real distinct
// non-placeholder diffuse/normal textures. Must be called WITHOUT holding `g_mdi_table_lock`.
static inline uint64_t computeModelGbufTexVaHash(uintptr_t modelResAddr,
                                                 uint64_t gbufMaskLo,
                                                 uint64_t gbufMaskHi,
                                                 void* ovr) noexcept {
    if ((gbufMaskLo | gbufMaskHi) == 0ULL) {
        return 0ULL;
    }
    const auto* model = reinterpret_cast<const uint8_t*>(modelResAddr);
    if (!isSaneGuestPtr(model) || model[gx_csm::kModelResGpuReadyOffset] == 0u) {
        return 0ULL;
    }
    const int32_t meshCount =
        *reinterpret_cast<const int32_t*>(model + gx_csm::kModelResMeshCountOffset);
    if (meshCount <= 0 || meshCount > 512) {
        return 0ULL;
    }
    const uint8_t* meshTable =
        *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResMeshTableOffset);
    void* const* matTable =
        *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableOffset);
    void* const* matTableEnd =
        *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableEndOffset);
    if (!isSaneGuestPtr(meshTable) || !isSaneGuestPtr(matTable) || !isSaneGuestPtr(matTableEnd) ||
        matTableEnd <= matTable) {
        return 0ULL;
    }
    const size_t matTableCount = static_cast<size_t>(matTableEnd - matTable);
    const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
    using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
    using GetTexOvrFn = const uint8_t* (GX_SYSV_ABI *)(void*, uint32_t);

    uint64_t hash = gx_csm::kModelTexVaHashSeed;
    bool anyHashed = false;
    for (int wordIdx = 0; wordIdx < 2; ++wordIdx) {
        uint64_t bits = (wordIdx == 0) ? gbufMaskLo : gbufMaskHi;
        const uint32_t baseSub = static_cast<uint32_t>(wordIdx * 64);
        while (bits != 0ULL) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= (bits - 1ULL);
            const uint32_t subIdx = baseSub + bit;
            if (static_cast<int32_t>(subIdx) >= meshCount) {
                continue;
            }
            const uint8_t* me = meshTable + static_cast<size_t>(subIdx) * gx_csm::kMeshEntryStride;
            const uint16_t matIdx =
                *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryMatIndexOffset);
            if (matIdx >= matTableCount) {
                continue;
            }
            const auto* resolvedMat = static_cast<const uint8_t*>(matTable[matIdx]);
            if (!isSaneGuestPtr(resolvedMat)) {
                continue;
            }
            const auto* base = *reinterpret_cast<const uint8_t* const*>(
                resolvedMat + gx_csm::kResolvedMatTexBeginOffset);
            const auto* end = *reinterpret_cast<const uint8_t* const*>(
                resolvedMat + gx_csm::kResolvedMatTexEndOffset);
            if (!isSaneGuestPtr(base) || !isSaneGuestPtr(end) || end <= base) {
                continue;
            }
            const size_t count = static_cast<size_t>(end - base) / gx_csm::kMatTexEntryStride;
            if (count == 0u || count > 32u) {
                continue;
            }
            uint64_t diff0Va = 0ULL;
            uint64_t norm0Va = 0ULL;
            uint64_t spec0Va = 0ULL;
            uint64_t shin0Va = 0ULL;
            uint64_t diff1Va = 0ULL;
            uint64_t norm1Va = 0ULL;
            uint64_t spec1Va = 0ULL;
            uint64_t shin1Va = 0ULL;
            uint64_t maskVa  = 0ULL;
            for (size_t i = 0u; i < count; ++i) {
                const uint8_t* entry = base + i * gx_csm::kMatTexEntryStride;
                const int32_t psSlot =
                    *reinterpret_cast<const int32_t*>(entry + gx_csm::kMatTexEntrySlotOffset);
                const uint32_t texType =
                    *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryTypeOffset);
                const auto* semName = *reinterpret_cast<const char16_t* const*>(
                    entry + gx_csm::kMatTexEntrySemNameOffset);
                const int dstIdx = mapTextureSemanticToMatSlot(semName, texType, psSlot);
                if (dstIdx < 0 || dstIdx > 8) {
                    continue;
                }
                const uint8_t* texWrap = nullptr;
                if (ovr != nullptr) {
                    const uint32_t ovrKey =
                        *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryOvrKeyOffset);
                    void* const* ovt = *reinterpret_cast<void* const* const*>(ovr);
                    if (isSaneGuestPtr(ovt) && isSaneGuestPtr(ovt[3])) {
                        const uint8_t* w = reinterpret_cast<GetTexOvrFn>(ovt[3])(ovr, ovrKey);
                        if (isSaneGuestPtr(w)) {
                            texWrap = w;
                        }
                    }
                }
                if (texWrap == nullptr) {
                    void* slotObj =
                        *reinterpret_cast<void* const*>(entry + gx_csm::kMatTexEntrySlotObjOffset);
                    if (!isSaneGuestPtr(slotObj)) {
                        continue;
                    }
                    void* const* svt = *reinterpret_cast<void* const* const*>(slotObj);
                    if (!isSaneGuestPtr(svt) || !isSaneGuestPtr(svt[3])) {
                        continue;
                    }
                    texWrap = reinterpret_cast<GetPtrFn>(svt[3])(slotObj);
                    if (!isSaneGuestPtr(texWrap)) {
                        continue;
                    }
                }
                void* const* wvt = *reinterpret_cast<void* const* const*>(texWrap);
                if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
                    continue;
                }
                const uint8_t* srv =
                    reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(texWrap));
                if (!isSaneGuestPtr(srv) || *reinterpret_cast<const uintptr_t*>(srv) != expectedSrvVtbl) {
                    continue;
                }
                const uint64_t q0 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
                const uint64_t q1 =
                    *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
                if (((q1 >> 60u) & 0xFu) != 9u) {
                    continue;
                }
                const uint64_t guestVa = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
                if (guestVa == 0ULL) {
                    continue;
                }
                if (dstIdx == 0) {
                    diff0Va = guestVa;
                } else if (dstIdx == 1) {
                    norm0Va = guestVa;
                } else if (dstIdx == 2) {
                    spec0Va = guestVa;
                } else if (dstIdx == 3) {
                    shin0Va = guestVa;
                } else if (dstIdx == 4) {
                    diff1Va = guestVa;
                } else if (dstIdx == 5) {
                    norm1Va = guestVa;
                } else if (dstIdx == 6) {
                    spec1Va = guestVa;
                } else if (dstIdx == 7) {
                    shin1Va = guestVa;
                } else if (dstIdx == 8) {
                    maskVa = guestVa;
                }
            }
            if (diff0Va != 0ULL || norm0Va != 0ULL || spec0Va != 0ULL || shin0Va != 0ULL ||
                diff1Va != 0ULL || norm1Va != 0ULL || spec1Va != 0ULL || shin1Va != 0ULL ||
                maskVa != 0ULL) {
                hash = gx_csm::MixGbufTexVaHashStep(hash, subIdx, diff0Va, norm0Va, diff1Va,
                                                    spec0Va, shin0Va, maskVa, norm1Va, spec1Va,
                                                    shin1Va);
                anyHashed = true;
            }
        }
    }
    return anyHashed ? hash : 0ULL;
}

static inline bool probeModelSubmeshTexturesReady(uintptr_t modelResAddr,
                                                  uint16_t subIdx,
                                                  uint64_t placeholderVa,
                                                  void* ovr) noexcept {
    const auto* model = reinterpret_cast<const uint8_t*>(modelResAddr);
    if (!isSaneGuestPtr(model) || model[gx_csm::kModelResGpuReadyOffset] == 0u) {
        return false;
    }
    const int32_t meshCount =
        *reinterpret_cast<const int32_t*>(model + gx_csm::kModelResMeshCountOffset);
    if (meshCount <= 0 || static_cast<int32_t>(subIdx) >= meshCount) {
        return false;
    }
    const uint8_t* meshTable =
        *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResMeshTableOffset);
    void* const* matTable =
        *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableOffset);
    void* const* matTableEnd =
        *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableEndOffset);
    if (!isSaneGuestPtr(meshTable) || !isSaneGuestPtr(matTable) || !isSaneGuestPtr(matTableEnd) ||
        matTableEnd <= matTable) {
        return false;
    }
    const size_t matTableCount = static_cast<size_t>(matTableEnd - matTable);
    const uint8_t* me = meshTable + static_cast<size_t>(subIdx) * gx_csm::kMeshEntryStride;
    const uint16_t matIdx = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryMatIndexOffset);
    if (matIdx >= matTableCount) {
        return false;
    }
    const auto* resolvedMat = static_cast<const uint8_t*>(matTable[matIdx]);
    if (!isSaneGuestPtr(resolvedMat)) {
        return false;
    }
    const auto* base = *reinterpret_cast<const uint8_t* const*>(
        resolvedMat + gx_csm::kResolvedMatTexBeginOffset);
    const auto* end = *reinterpret_cast<const uint8_t* const*>(
        resolvedMat + gx_csm::kResolvedMatTexEndOffset);
    if (!isSaneGuestPtr(base) || !isSaneGuestPtr(end) || end <= base) {
        return false;
    }
    const size_t count = static_cast<size_t>(end - base) / gx_csm::kMatTexEntryStride;
    if (count == 0u || count > 32u) {
        return false;
    }
    const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
    const void* defaultTexObj = getDefaultPlaceholderTexObj();
    const uint64_t defaultTexVa = getDefaultPlaceholderTexVa(defaultTexObj);
    using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
    uint64_t diff0Va = 0ULL;
    uint64_t norm0Va = 0ULL;
    uint64_t spec0Va = 0ULL;
    for (size_t i = 0u; i < count; ++i) {
        const uint8_t* entry = base + i * gx_csm::kMatTexEntryStride;
        const int32_t psSlot =
            *reinterpret_cast<const int32_t*>(entry + gx_csm::kMatTexEntrySlotOffset);
        const uint32_t texType =
            *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryTypeOffset);
        const auto* semName =
            *reinterpret_cast<const char16_t* const*>(entry + gx_csm::kMatTexEntrySemNameOffset);
        const int dstIdx = mapTextureSemanticToMatSlot(semName, texType, psSlot);
        if (dstIdx != 0 && dstIdx != 1 && dstIdx != 2) {
            continue;
        }
        const uint8_t* texWrap = nullptr;
        if (ovr != nullptr) {
            using GetTexOvrFn = const uint8_t* (GX_SYSV_ABI *)(void*, uint32_t);
            const uint32_t ovrKey =
                *reinterpret_cast<const uint32_t*>(entry + gx_csm::kMatTexEntryOvrKeyOffset);
            void* const* ovt = *reinterpret_cast<void* const* const*>(ovr);
            if (isSaneGuestPtr(ovt) && isSaneGuestPtr(ovt[3])) {
                const uint8_t* w = reinterpret_cast<GetTexOvrFn>(ovt[3])(ovr, ovrKey);
                if (isSaneGuestPtr(w)) {
                    texWrap = w;
                }
            }
        }
        if (texWrap == nullptr) {
            void* slotObj = *reinterpret_cast<void* const*>(entry + gx_csm::kMatTexEntrySlotObjOffset);
            if (!isSaneGuestPtr(slotObj)) {
                if (dstIdx == 0) {
                    return false;
                }
                continue;
            }
            if (dstIdx == 0 && defaultTexObj != nullptr && slotObj == defaultTexObj) {
                return false; // Primary diffuse still points to global default placeholder
            }
            void* const* svt = *reinterpret_cast<void* const* const*>(slotObj);
            if (!isSaneGuestPtr(svt) || !isSaneGuestPtr(svt[3])) {
                if (dstIdx == 0) {
                    return false;
                }
                continue;
            }
            texWrap = reinterpret_cast<GetPtrFn>(svt[3])(slotObj);
            if (!isSaneGuestPtr(texWrap)) {
                if (dstIdx == 0) {
                    return false;
                }
                continue;
            }
        }
        void* const* wvt = *reinterpret_cast<void* const* const*>(texWrap);
        if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
            if (dstIdx == 0) {
                return false;
            }
            continue;
        }
        const uint8_t* srv = reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(texWrap));
        if (!isSaneGuestPtr(srv) || *reinterpret_cast<const uintptr_t*>(srv) != expectedSrvVtbl) {
            if (dstIdx == 0) {
                return false;
            }
            continue;
        }
        const uint64_t q0 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
        const uint64_t q1 = *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
        if (((q1 >> 60u) & 0xFu) != 9u) {
            if (dstIdx == 0) {
                return false;
            }
            continue;
        }
        const uint64_t guestVa = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
        if (dstIdx == 0) {
            if (guestVa == 0ULL || (defaultTexVa != 0ULL && guestVa == defaultTexVa) ||
                (placeholderVa != 0ULL && guestVa == placeholderVa)) {
                return false; // Primary diffuse still pointing to placeholder VA
            }
            diff0Va = guestVa;
        } else if (dstIdx == 1) {
            norm0Va = guestVa;
        } else if (dstIdx == 2) {
            spec0Va = guestVa;
        }
    }
    if (diff0Va == 0ULL) {
        return false;
    }
    if (norm0Va != 0ULL && spec0Va != 0ULL && diff0Va == norm0Va && diff0Va == spec0Va) {
        return false;
    }
    return true;
}

static inline bool isEligibleCutoutGbufMaterial(const uint8_t* flverMat,
                                                uint32_t matFlags,
                                                uint32_t info8c) noexcept {
    // Strictly exclude alpha-blend (`matFlags == 2u`) and special layers (`0x08/0x40/0x80`).
    const bool isCutoutMat = (matFlags == 4u) || (matFlags == 1u && info8c != 0u);
    if (!isCutoutMat || !isSaneGuestPtr(flverMat)) {
        return false;
    }
    const uint64_t len =
        *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrLenOffset);
    const uint64_t cap =
        *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrCapOffset);
    if (len == 0u || len > 256u) {
        return false;
    }
    const char16_t* spx =
        (cap >= 8u)
            ? *reinterpret_cast<const char16_t* const*>(flverMat + gx_csm::kFlverMatSpxStrDataOffset)
            : reinterpret_cast<const char16_t*>(flverMat + gx_csm::kFlverMatSpxStrDataOffset);
    if (!isSaneGuestPtr(spx)) {
        return false;
    }
    // Single source of truth via `ClassifyFlverSpxGbufBucket` (automatically rejects `Ibl`,
    // `Detail`, `GI`, `Env`, `FRPG_`, `DirtMask`, `Mul`, and non-`DOL` materials).
    uint8_t bkt = 0u;
    uint8_t fb = 0u;
    uint8_t extra = 0u;
    gx_csm::ClassifyFlverSpxGbufBucket(spx, static_cast<size_t>(len),
                                       /*attrsValidFor2LAlb=*/false,
                                       /*attrsValidFor2LFull=*/false,
                                       /*uv1Offset=*/0xFFFFu,
                                       /*isCutout=*/true, bkt, fb, extra);
    return bkt == 4u;
}

// Sealed from all 71 unique .spx shaders in allmaterialbnd.mtdbnd.dcx, `sub_0edccc0`, and
// `flverMat + 0x128`: classifies static submesh into Tier 2 `GbufPsoBucket` (0..4) +
// `GbufFallbackReason` (0..7), packs exact 128 B GpuMaterialEntry CB scalars, and computes
// a deterministic content-only material hash (no raw guest pointers -> cross-FLVER dedup!).
static inline void classifyFlverGbufMaterial(
    const uint8_t* resolvedMat,
    const uint8_t* flverMat,
    uint32_t matFlags,
    uint32_t info8c,
    uint16_t numVbs,
    bool hasNormal,
    bool hasTangent,
    bool hasUv0,
    bool attrsValidFor1L,
    bool attrsValidFor2LAlb,
    bool attrsValidFor2LFull,
    uint16_t uv1Offset,
    bool uvScaleMismatchL0,
    bool uvScaleMismatchL1,
    const uint64_t texAddrs[12],
    uint16_t texSrgbMask,
    uint16_t texPresentMask,
    uint32_t texSamplerWrapPack,
    const float uvScale01[4],
    const float uvScale23[4],
    bool hasEmissiveTex,
    uint8_t& outBucket,
    uint8_t& outFbReason,
    uint8_t& outFlagsExtra,
    uint32_t& outMatKeyHash,
    float outCbReg0[4],
    float outCbReg1[4],
    float outExtraParams[4],
    float& outAlphaRef) noexcept {
    outBucket = 0u;      // GbufPsoBucket::Fallback
    outFbReason = 7u;    // GbufFallbackReason::Other
    outFlagsExtra = 0u;
    outMatKeyHash = 0u;
    outCbReg0[0] = 1.0f; outCbReg0[1] = 1.0f; outCbReg0[2] = 1.0f; outCbReg0[3] = 0.0f;
    outCbReg1[0] = 1.0f; outCbReg1[1] = 1.0f; outCbReg1[2] = 1.0f; outCbReg1[3] = 0.0f;
    outExtraParams[0] = 0.0f; outExtraParams[1] = 0.0f; outExtraParams[2] = 0.0f; outExtraParams[3] = 0.0f;
    outAlphaRef = 0.0f;

    uint64_t h = 0xcbf29ce484222325ULL;
    auto mix64 = [&h](uint64_t v) noexcept {
        h ^= v;
        h *= 0x100000001b3ULL;
    };
    auto mixFloat = [&mix64](float v) noexcept {
        uint32_t bits = 0u;
        std::memcpy(&bits, &v, sizeof(bits));
        mix64(bits);
    };
    mix64((static_cast<uint64_t>(matFlags) << 32u) | static_cast<uint64_t>(info8c));
    for (int i = 0; i < 12; ++i) {
        mix64(texAddrs[i]);
    }
    mix64((static_cast<uint64_t>(texSamplerWrapPack) << 32u) |
          (static_cast<uint64_t>(texPresentMask) << 16u) | static_cast<uint64_t>(texSrgbMask));
    for (int i = 0; i < 4; ++i) {
        mixFloat(uvScale01[i]);
        mixFloat(uvScale23[i]);
    }

    // Sealed param-override CB (`sub_0edccc0`, `resolvedMat + 0xe0` -> VS/PS/GS CB2):
    //   extra_params[0] = subsurf_scale, [1] = mask_scale, [2] = mask_offset (-0.5 * mask_scale).
    if (isSaneGuestPtr(resolvedMat)) {
        const uint8_t* pBlk = resolvedMat + gx_csm::kResolvedMatParamBlkOffset;
        if (pBlk[gx_csm::kMatParamSubsurfFlagOffset] != 0u) {
            const float ss = *reinterpret_cast<const float*>(pBlk + gx_csm::kMatParamSubsurfScaleOffset);
            if (std::isfinite(ss)) {
                outExtraParams[0] = ss;
            }
        }
        if (pBlk[gx_csm::kMatParamMaskFlagAOffset] != 0u ||
            pBlk[gx_csm::kMatParamMaskFlagBOffset] != 0u) {
            const float ms = *reinterpret_cast<const float*>(pBlk + gx_csm::kMatParamMaskScaleOffset);
            if (std::isfinite(ms)) {
                outExtraParams[1] = ms;
                outExtraParams[2] = ms * -0.5f;
            }
        }
    }

    bool hasGlowScaleParam = false;
    float extractedGlowScale = 0.0f;
    if (isSaneGuestPtr(flverMat)) {
        const auto* cbState = *reinterpret_cast<const uint8_t* const*>(
            flverMat + gx_csm::kFlverMatCbStatePtrOffset);
        if (isSaneGuestPtr(cbState)) {
            const auto* cbData =
                *reinterpret_cast<const float* const*>(cbState + gx_csm::kCbStateDataPtrOffset);
            const uint32_t regCount =
                *reinterpret_cast<const uint32_t*>(cbState + gx_csm::kCbStateRegCountOffset);
            if (regCount > 0u && regCount <= 256u) {
                constexpr uint32_t kEvalMaxRegs = 32u;
                const uint32_t evalRegs = (regCount < kEvalMaxRegs) ? regCount : kEvalMaxRegs;
                const uint32_t dwords = evalRegs * 4u;
                float evalCb[kEvalMaxRegs * 4u]{};
                if (isSaneGuestPtr(cbData)) {
                    std::memcpy(evalCb, cbData, static_cast<size_t>(dwords) * sizeof(float));
                }

                // Sealed (`sub_21c3f60` 0x21c3f60, `0x0e4c2e0`, `0x0e4c450`, `0x0e4ca90`):
                // `sub_e4aed0` zero-initializes `cbData`, and instanced draws evaluate params into
                // a stack CB without ever writing back to `cbData`. Evaluate static `GXMaterialParam`
                // entries directly into `evalCb` so 1L / 2LAlb / 2LFull / Cutout materials always
                // carry exact PS4 diffuse/spec/gloss/cutout constants even before their first draw!
                void* const* pBegin = *reinterpret_cast<void* const* const*>(
                    flverMat + gx_csm::kFlverMatActiveParamBeginOffset);
                void* const* pEnd = *reinterpret_cast<void* const* const*>(
                    flverMat + gx_csm::kFlverMatActiveParamEndOffset);
                if (isSaneGuestPtr(pBegin) && isSaneGuestPtr(pEnd) && pEnd > pBegin) {
                    const size_t paramCount = static_cast<size_t>(pEnd - pBegin);
                    if (paramCount <= 256u) {
                        const uintptr_t vfnScaledColor = GX_VMA(gx_csm::kMatParamVfn10ScaledColor);
                        const uintptr_t vfnDispatch = GX_VMA(gx_csm::kMatParamVfn10Dispatch);
                        const uintptr_t vfnSpecPower = GX_VMA(gx_csm::kMatParamVfn10SpecularPower);
                        const uintptr_t vfnAlphaCutout = GX_VMA(gx_csm::kMatParamVfn10AlphaCutout);
                        const uintptr_t fnApplyBasic = GX_VMA(gx_csm::kMatParamApplyFnBasic);
                        for (size_t pi = 0u; pi < paramCount; ++pi) {
                            const auto* param = static_cast<const uint8_t*>(pBegin[pi]);
                            if (!isSaneGuestPtr(param)) {
                                continue;
                            }
                            const auto* vtbl = *reinterpret_cast<const uintptr_t* const*>(param);
                            if (!isSaneGuestPtr(vtbl)) {
                                continue;
                            }
                            const uintptr_t vfn10 = vtbl[2]; // vtable[+0x10]
                            // Sealed (`boot.bin` 0x1d55889): `param + 0x08` -> `nameDesc` -> `+0x00`
                            // UTF-16LE parameter name. Capture exact `g_GlowScale` (`float4` RGBA/W)
                            // for PT-2B emissive flux calibration across all `Emi` materials.
                            const auto* nameDesc =
                                *reinterpret_cast<const uint8_t* const*>(param + 0x08u);
                            if (isSaneGuestPtr(nameDesc)) {
                                const char16_t* pName =
                                    *reinterpret_cast<const char16_t* const*>(nameDesc);
                                if (isSaneGuestPtr(pName) && u16EqualsAscii(pName, "g_GlowScale")) {
                                    const auto* gv = reinterpret_cast<const float*>(
                                        param + gx_csm::kMatParamValueVec4Offset);
                                    if (std::isfinite(gv[0]) && std::isfinite(gv[1]) &&
                                        std::isfinite(gv[2])) {
                                        const float rgbLum =
                                            0.2126f * gv[0] + 0.7152f * gv[1] + 0.0722f * gv[2];
                                        float mult = 1.0f;
                                        if (vfn10 == vfnScaledColor) {
                                            const float sc = *reinterpret_cast<const float*>(
                                                param + gx_csm::kMatParamColorScaleOffset);
                                            mult = (std::isfinite(sc) && sc > 0.0f) ? sc : 1.0f;
                                        } else if (std::isfinite(gv[3]) && gv[3] > 0.0f) {
                                            mult = gv[3];
                                        }
                                        const float gs = rgbLum * mult;
                                        if (std::isfinite(gs) && gs > 0.05f) {
                                            extractedGlowScale = (gs < 8.0f) ? gs : 8.0f;
                                            hasGlowScaleParam = true;
                                        }
                                    }
                                }
                            }
                            if (vfn10 == vfnScaledColor) {
                                const uint32_t regIdx = *reinterpret_cast<const uint32_t*>(
                                    param + gx_csm::kMatParamRegIndexOffset);
                                if (regIdx < evalRegs) {
                                    const float scale = *reinterpret_cast<const float*>(
                                        param + gx_csm::kMatParamColorScaleOffset);
                                    const auto* vals = reinterpret_cast<const float*>(
                                        param + gx_csm::kMatParamValueVec4Offset);
                                    evalCb[regIdx * 4u + 0u] = vals[0] * scale;
                                    evalCb[regIdx * 4u + 1u] = vals[1] * scale;
                                    evalCb[regIdx * 4u + 2u] = vals[2] * scale;
                                    evalCb[regIdx * 4u + 3u] = 1.0f;
                                }
                            } else if (vfn10 == vfnSpecPower) {
                                // Sealed (`0x22f8460` / `0x22f86b0`, vtbl `0x53b8dd0`):
                                // Writes reg 2 (dw 8..11) = {g_SpecularPower, +0x14, +0x18, 0.0f}.
                                if (2u < evalRegs) {
                                    const auto* sp = reinterpret_cast<const float*>(
                                        param + gx_csm::kMatParamSpecPowerVec3Offset);
                                    evalCb[8u] = sp[0];
                                    evalCb[9u] = sp[1];
                                    evalCb[10u] = sp[2];
                                    evalCb[11u] = 0.0f;
                                }
                            } else if (vfn10 == vfnAlphaCutout) {
                                // Sealed (`0x22f78b0`, vtbl `0x53b8c50`):
                                // Writes reg `[+0x18]` = {alpha_ref, dither_scale, alpha_pass, 0}.
                                const int32_t regIdxS = *reinterpret_cast<const int32_t*>(
                                    param + gx_csm::kMatParamAlphaRegIdxOffset);
                                if (regIdxS >= 0 && static_cast<uint32_t>(regIdxS) < evalRegs) {
                                    const auto* p20 = *reinterpret_cast<const uint8_t* const*>(
                                        param + gx_csm::kMatParamAlphaPassObjOffset);
                                    const float alphaPass =
                                        (isSaneGuestPtr(p20) &&
                                         *reinterpret_cast<const uint32_t*>(p20 + 0x10u) != 0u)
                                            ? 1.0f
                                            : 0.0f;
                                    const uint32_t p10 = *reinterpret_cast<const uint32_t*>(
                                        param + gx_csm::kMatParamAlphaRefIntOffset);
                                    const uint32_t p14 = *reinterpret_cast<const uint32_t*>(
                                        param + gx_csm::kMatParamAlphaDitherIntOffset);
                                    const uint32_t baseDw = static_cast<uint32_t>(regIdxS) * 4u;
                                    if (p10 != 0u) {
                                        evalCb[baseDw + 0u] =
                                            (static_cast<float>(p10) - 0.0001f) / 255.0f;
                                        evalCb[baseDw + 1u] = static_cast<float>(p14) / 255.0f;
                                    } else {
                                        evalCb[baseDw + 0u] = -100.0f;
                                        evalCb[baseDw + 1u] = 0.0f;
                                    }
                                    evalCb[baseDw + 2u] = alphaPass;
                                    evalCb[baseDw + 3u] = 0.0f;
                                }
                            } else if (vfn10 == vfnDispatch) {
                                uintptr_t applyFn = *reinterpret_cast<const uintptr_t*>(
                                    param + gx_csm::kMatParamApplyCbFnPtrOffset);
                                if ((applyFn & 1u) != 0u) {
                                    // Virtual member-function pointer (Itanium C++ ABI, eboot 0x0e4c458).
                                    const ptrdiff_t thisAdj = *reinterpret_cast<const ptrdiff_t*>(
                                        param + gx_csm::kMatParamApplyCbFnPtrOffset + 8u);
                                    const auto* adjObj = param + thisAdj;
                                    if (isSaneGuestPtr(adjObj)) {
                                        const auto* adjVtbl =
                                            *reinterpret_cast<const uintptr_t* const*>(adjObj);
                                        if (isSaneGuestPtr(adjVtbl)) {
                                            applyFn = *reinterpret_cast<const uintptr_t*>(
                                                reinterpret_cast<const uint8_t*>(adjVtbl) +
                                                (applyFn - 1u));
                                        }
                                    }
                                }
                                if (applyFn == fnApplyBasic) {
                                    const uint32_t regIdx = *reinterpret_cast<const uint32_t*>(
                                        param + gx_csm::kMatParamRegIndexOffset);
                                    const uint32_t elemCnt = *reinterpret_cast<const uint32_t*>(
                                        param + gx_csm::kMatParamElemCountOffset);
                                    const auto* vals = reinterpret_cast<const float*>(
                                        param + gx_csm::kMatParamValueVec4Offset);
                                    if (regIdx < evalRegs) {
                                        if (elemCnt >= 2u) {
                                            std::memcpy(evalCb + regIdx * 4u, vals, 16u);
                                        } else {
                                            const uint32_t compIdx = *reinterpret_cast<const uint32_t*>(
                                                param + gx_csm::kMatParamCompIndexOffset);
                                            if (compIdx < 4u) {
                                                evalCb[regIdx * 4u + compIdx] = vals[0];
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                const uint32_t hashRegs = (evalRegs < 8u) ? evalRegs : 8u;
                for (uint32_t r = 0u; r < hashRegs; ++r) {
                    const uint64_t lo = *reinterpret_cast<const uint64_t*>(evalCb + r * 4u);
                    const uint64_t hi = *reinterpret_cast<const uint64_t*>(evalCb + r * 4u + 2u);
                    mix64(lo);
                    mix64(hi);
                }
                // dw 0..2: diffuse_tint_rgb (`g_DiffuseMapColor`)
                for (uint32_t i = 0u; i < 3u && (gx_csm::kMatCbRegDiffuseTintDw + i) < dwords; ++i) {
                    const float v = evalCb[gx_csm::kMatCbRegDiffuseTintDw + i];
                    if (std::isfinite(v)) {
                        outCbReg0[i] = v;
                    }
                }
                // dw 4..6: spec_tint_rgb (`g_SpecularMapColor`)
                for (uint32_t i = 0u; i < 3u && (gx_csm::kMatCbRegSpecTintDw + i) < dwords; ++i) {
                    const float v = evalCb[gx_csm::kMatCbRegSpecTintDw + i];
                    if (std::isfinite(v)) {
                        outCbReg1[i] = v;
                    }
                }
                // dw 8: gloss_raw (`g_SpecularPower` -> gloss_scale = gloss_raw * 0.00390625f)
                if (gx_csm::kMatCbRegGlossRawDw < dwords) {
                    const float g = evalCb[gx_csm::kMatCbRegGlossRawDw];
                    if (std::isfinite(g)) {
                        outCbReg1[3] = g * 0.00390625f;
                    }
                }
                // dw 20..22: alpha_ref, dither_scale, alpha_pass (cutout `ps_1c3953c6`)
                if (gx_csm::kMatCbRegAlphaRefDw < dwords) {
                    const float ar = evalCb[gx_csm::kMatCbRegAlphaRefDw];
                    if (std::isfinite(ar)) {
                        outAlphaRef = ar;
                    }
                }
                if (gx_csm::kMatCbRegDitherScaleDw < dwords) {
                    const float ds = evalCb[gx_csm::kMatCbRegDitherScaleDw];
                    if (std::isfinite(ds)) {
                        outExtraParams[3] = ds;
                    }
                }
                if (gx_csm::kMatCbRegAlphaPassDw < dwords) {
                    const float ap = evalCb[gx_csm::kMatCbRegAlphaPassDw];
                    if (std::isfinite(ap)) {
                        outCbReg0[3] = ap;
                    }
                }
            }
        }
    }
    for (int i = 0; i < 4; ++i) {
        mixFloat(outExtraParams[i]);
    }
    mixFloat(outAlphaRef);

    // Unconditionally resolve SPX string so PT-2B emissive tagging (`kMatExtraEmissive`) catches
    // every glowing map/prop shader (`GXFlver_ColDifSpcBumpEmiIblGlow.spx`, `GXFlver_EmiGlow.spx`,
    // `GXFlver_ColDifSpcBumpEmiMulIblGlow.spx`) even when `M[A]_em.mtd` omits tangents or uses
    // special stencil/layer flags, while leaving Tier 2 G-Buffer bucket classification untouched.
    const char16_t* spxStr = nullptr;
    size_t spxLen = 0u;
    if (isSaneGuestPtr(flverMat)) {
        const uint64_t len =
            *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrLenOffset);
        const uint64_t cap =
            *reinterpret_cast<const uint64_t*>(flverMat + gx_csm::kFlverMatSpxStrCapOffset);
        const char16_t* cand =
            (len > 0u && len <= 256u)
                ? ((cap >= 8u)
                       ? *reinterpret_cast<const char16_t* const*>(
                             flverMat + gx_csm::kFlverMatSpxStrDataOffset)
                       : reinterpret_cast<const char16_t*>(
                             flverMat + gx_csm::kFlverMatSpxStrDataOffset))
                : nullptr;
        if (isSaneGuestPtr(cand)) {
            spxStr = cand;
            spxLen = static_cast<size_t>(len);
        }
    }
    const bool isEmissiveMat =
        hasEmissiveTex || (spxStr != nullptr && u16ContainsAscii(spxStr, spxLen, "Emi"));
    if (isEmissiveMat) {
        outFlagsExtra |= gx_csm::kMatExtraEmissive;
        if (hasGlowScaleParam) {
            outExtraParams[0] = extractedGlowScale;
        } else if (!(outExtraParams[0] > 0.05f && std::isfinite(outExtraParams[0]))) {
            outExtraParams[0] = 1.0f; // Default linear emissive glow multiplier for PT-2B
        }
        mix64(0xE115517EULL);
        mixFloat(outExtraParams[0]);
    }

    // Sealed (`0x0e573d0` game_engine_adhoc_gx.cpp:4689-4699): normal opaque Main Scene G-Buffer
    // meshes write stencil 0x09 (0x08 | 0x01). Keep materials with custom stencil bits
    // (`resolvedMat[0x25/0x29] != 0` -> 0x02/0x04, or `flverMat[0x90] != 0` -> clears bit 0 -> 0x08)
    // cleanly on legacy for 100% 1:1 stencil parity.
    const bool isCutoutMat = (matFlags == 4u) || (matFlags == 1u && info8c != 0u);
    const bool isOpaqueOrCutoutMat = (matFlags == 1u) || (matFlags == 4u);
    const bool specialStencilMat =
        (isSaneGuestPtr(resolvedMat) && (resolvedMat[0x25u] != 0u || resolvedMat[0x29u] != 0u)) ||
        (isSaneGuestPtr(flverMat) && flverMat[gx_csm::kFlverMatNoShadowRecvOffset] != 0u);
    if (!isOpaqueOrCutoutMat) {
        outFbReason = 2u; // AlphaOrTranslucent (strictly blocks matFlags == 2 alpha-blend / decals)
    } else if (numVbs > 1u) {
        outFbReason = 4u; // MultiVbStream
    } else if (!hasNormal || !hasUv0 || !hasTangent || !attrsValidFor1L) {
        outFbReason = 5u; // MissingAttrs
    } else if (specialStencilMat) {
        outFbReason = 7u; // Special per-material stencil bits (stay on legacy)
    } else if (!spxStr) {
        outFbReason = 1u; // UnsupportedSpx
    } else {
        for (size_t i = 0u; i < spxLen; ++i) {
            mix64(static_cast<uint16_t>(spxStr[i]));
        }
        uint8_t spxFlagsExtra = 0u;
        gx_csm::ClassifyFlverSpxGbufBucket(spxStr, spxLen, attrsValidFor2LAlb, attrsValidFor2LFull,
                                           uv1Offset, isCutoutMat, outBucket, outFbReason,
                                           spxFlagsExtra);
        outFlagsExtra |= spxFlagsExtra;
        if ((outBucket >= 1u && outBucket <= 4u && uvScaleMismatchL0) ||
            (outBucket == 3u && uvScaleMismatchL1)) {
            outBucket = 0u;
            outFbReason = 7u; // Other (independent spec/shin/norm1 UV scale -> stay on legacy)
        }
    }

    h ^= h >> 33u;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33u;
    outMatKeyHash = static_cast<uint32_t>(h ^ (h >> 32u));
}

struct GxExtractFailCounts {
    uint32_t alpha{0u};
    uint32_t bone{0u};
    uint32_t cull{0u};
    uint32_t other{0u};
    uint32_t cutoutGbuf{0u};
};

// Sealed from GXModelIns::SubmitDraw (VMA 0x1d700fd, boot.bin 0x24b1765..0x24b1783):
// when *(m + 0x440) != nullptr, loads 128-bit visibility mask from +0x170/+0x178;
// otherwise defaults to all-ones (~0ULL, ~0ULL).
static inline void readModelInsDispMask(const uint8_t* m, uint64_t& outLo, uint64_t& outHi) noexcept {
    outLo = ~0ULL;
    outHi = ~0ULL;
    const auto* pDisp =
        *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsDispMaskPtrOffset);
    if (isSaneGuestPtr(pDisp)) {
        outLo = *reinterpret_cast<const uint64_t*>(pDisp + gx_csm::kDispMaskLoOffset);
        outHi = *reinterpret_cast<const uint64_t*>(pDisp + gx_csm::kDispMaskHiOffset);
    }
}

// Sealed from GXModelIns::EmitToPass (VMA 0x1d6fd96, boot.bin 0x24b13f6..0x24b140f):
// when *(m + 0x4b0) != nullptr && p[0x91] != 0, engine substitutes a custom materialResolver.
static inline bool hasModelInsCustomMatResolver(const uint8_t* m) noexcept {
    const auto* pResolver =
        *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsCustomMatResolverOffset);
    return isSaneGuestPtr(pResolver) &&
           (pResolver[gx_csm::kCustomMatResolverActiveOffset] != 0u);
}

// Sealed from GXModelIns::EmitToPass (`0x1d6fc29..0x1d6fdab`, game_engine_adhoc_gx.cpp:5296-5301,
// 5341-5345): resolves the exact `ovr` texture-override pointers passed to `Material_BindTexturesOvr`
// for LOD 0/1 (`modelRes + 0x380`) and LOD 2 (`modelRes + 0x378`), with `p4b0[0x91] != 0` overriding
// both to `*(p4b0 + 0x30)`.
static inline void readModelInsTexOvr(const uint8_t* m, const uint8_t* modelRes,
                                      void*& outOvrLod01, void*& outOvrLod2) noexcept {
    outOvrLod01 = nullptr;
    outOvrLod2 = nullptr;
    if (!isSaneGuestPtr(m)) {
        return;
    }
    if ((m[gx_csm::kModelInsFlags458Offset] & 2u) != 0u && isSaneGuestPtr(modelRes)) {
        void* o01 = *reinterpret_cast<void* const*>(modelRes + gx_csm::kModelResTexOvrLod01Offset);
        void* o2  = *reinterpret_cast<void* const*>(modelRes + gx_csm::kModelResTexOvrLod2Offset);
        if (isSaneGuestPtr(o01)) {
            outOvrLod01 = o01;
        }
        if (isSaneGuestPtr(o2)) {
            outOvrLod2 = o2;
        }
    }
    const auto* p4b0 =
        *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsCustomMatResolverOffset);
    if (isSaneGuestPtr(p4b0) && p4b0[gx_csm::kCustomMatResolverActiveOffset] != 0u) {
        void* op = *reinterpret_cast<void* const*>(p4b0 + gx_csm::kCustomMatResolverOvrPtrOffset);
        outOvrLod01 = isSaneGuestPtr(op) ? op : nullptr;
        outOvrLod2 = outOvrLod01;
    }
}

static inline bool inspectDispEntityLiveState(const uint8_t* ent,
                                              uint64_t& outDispLo,
                                              uint64_t& outDispHi,
                                              uint8_t& outVisMask,
                                              uintptr_t& outOvr01,
                                              uintptr_t& outOvr2,
                                              bool& outCustomOrMismatch) noexcept {
    outDispLo = ~0ULL;
    outDispHi = ~0ULL;
    outVisMask = 0u;
    outOvr01 = 0u;
    outOvr2 = 0u;
    outCustomOrMismatch = false;
    const void* pHead = *reinterpret_cast<void* const*>(ent + gx_csm::kModelDispListHeadOffset);
    if (!isSaneGuestPtr(pHead)) {
        return false;
    }
    const void* pCur = *reinterpret_cast<void* const*>(pHead);
    if (!isSaneGuestPtr(pCur) || pCur == pHead) {
        return false;
    }
    const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
    uint32_t idx = 0u;
    bool hasFirst = false;
    while (isSaneGuestPtr(pCur) && pCur != pHead && idx < 4u) {
        const auto* entryBytes = static_cast<const uint8_t*>(pCur);
        const auto* m = *reinterpret_cast<const uint8_t* const*>(entryBytes + 0x10u);
        pCur = *reinterpret_cast<void* const*>(entryBytes);
        if (isSaneGuestPtr(m) && *reinterpret_cast<const uintptr_t*>(m) == modelInsVtbl &&
            m[gx_csm::kModelInsVisibleOffset] != 0u) {
            outVisMask |= static_cast<uint8_t>(1u << idx);
            uint64_t dLo = ~0ULL, dHi = ~0ULL;
            readModelInsDispMask(m, dLo, dHi);
            const auto* mres =
                *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsModelResOffset);
            void* ovr01 = nullptr;
            void* ovr2 = nullptr;
            readModelInsTexOvr(m, mres, ovr01, ovr2);
            if (!hasFirst) {
                outDispLo = dLo;
                outDispHi = dHi;
                outOvr01 = reinterpret_cast<uintptr_t>(ovr01);
                outOvr2 = reinterpret_cast<uintptr_t>(ovr2);
                hasFirst = true;
            } else if (dLo != outDispLo || dHi != outDispHi) {
                outCustomOrMismatch = true;
                return true;
            }
        }
        ++idx;
    }
    if (pCur != pHead) {
        outCustomOrMismatch = true;
    }
    return hasFirst;
}

// Sealed from `0x2253650`, `0x2253970`, `0x1d6f9d0`, and `0x1d245f0`: extracts per-entity
// lightmap UV scale/offset (`d30+0xc0`), per-entity DOL1/DOL2 SRV T# (`d30+0xb0/+0xb8`),
// DOL1 tint CB (`d30+0xb0 -> vtbl[0x78]`), `inst_alpha` (`item_env+0xec`), `amb_w`
// (`item_env+0x158`), and G-Buffer RT3.w `mat_id_u8` (`LightEnvTable` / `EnvProbeMap`).
static inline uint64_t dinkumHashU64(uint64_t key) noexcept {
    const uint64_t x = (key & 0x7fffffffffffffffULL) ^ 0xdeadbeefULL;
    const int64_t q = static_cast<int64_t>(x / 127773ULL);
    const int64_t r = static_cast<int64_t>(x - static_cast<uint64_t>(q) * 127773ULL);
    const int64_t d = r * 16807LL - q * 2836LL;
    return (d >= 0) ? static_cast<uint64_t>(d)
                    : static_cast<uint64_t>(d + 0x7fffffffffffffffLL);
}

static inline const uint8_t* dinkumBucketFindU64Safe(const uint8_t* mapBase,
                                                     uint64_t key, uint64_t h) noexcept {
    if (!isSaneGuestPtr(mapBase)) {
        return nullptr;
    }
    const uint64_t mask = *reinterpret_cast<const uint64_t*>(mapBase + 0x40u);
    const uint64_t maxidx = *reinterpret_cast<const uint64_t*>(mapBase + 0x48u);
    if (mask == 0ULL || maxidx == 0ULL || maxidx > 0x100000ULL) {
        return nullptr;
    }
    uint64_t b = h & mask;
    if (b >= maxidx) {
        b += ~(mask >> 1u);
    }
    if (b >= maxidx) {
        return nullptr;
    }
    const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(mapBase + 0x00u);
    const uint8_t* vec  = *reinterpret_cast<const uint8_t* const*>(mapBase + 0x20u);
    if (!isSaneGuestPtr(head) || !isSaneGuestPtr(vec)) {
        return nullptr;
    }
    const size_t off = static_cast<size_t>(b) * 48u;
    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(vec + off + 0x10u);
    if (!isSaneGuestPtr(node) || node == head) {
        return nullptr;
    }
    const uint8_t* last = *reinterpret_cast<const uint8_t* const*>(vec + off + 0x28u);
    if (!isSaneGuestPtr(last)) {
        return nullptr;
    }
    const uint8_t* endNode = *reinterpret_cast<const uint8_t* const*>(last);
    for (uint32_t guard = 0u; guard < 256u && isSaneGuestPtr(node) && node != endNode; ++guard) {
        const uint64_t nk = *reinterpret_cast<const uint64_t*>(node + 0x10u);
        if (nk < key) {
            node = *reinterpret_cast<const uint8_t* const*>(node);
            continue;
        }
        if (nk == key) {
            return node;
        }
        break;
    }
    return nullptr;
}

static inline void extractEntityGbufColdData(const uint8_t* d30,
                                             const uint8_t* itemEnv,
                                             gx_csm::GxStaticEntityRegHeader& hdr,
                                             uint64_t* outDolStateHash = nullptr,
                                             bool* outHasPlaceholderDol = nullptr) noexcept {
    hdr.entity_dol_addrs[0] = 0ULL;
    hdr.entity_dol_addrs[1] = 0ULL;
    hdr.lm_uv_scale_off[0] = 1.0f;
    hdr.lm_uv_scale_off[1] = 1.0f;
    hdr.lm_uv_scale_off[2] = 0.0f;
    hdr.lm_uv_scale_off[3] = 0.0f;
    hdr.lm_tint[0] = 1.0f;
    hdr.lm_tint[1] = 1.0f;
    hdr.lm_tint[2] = 1.0f;
    hdr.amb_w = 0.0f; // Sealed `kModelDrawParam160Defaults[0x158/4] == 0.0f` (`game_engine_adhoc_gx.cpp:6041`)
    hdr.inst_alpha = 1.0f;
    hdr.mat_id_u8 = 0u;
    hdr.entity_dol_srgb_mask = 0u;
    hdr.entity_gbuf_flags = 0u;
    if (outDolStateHash != nullptr) {
        *outDolStateHash = 0ULL;
    }
    if (outHasPlaceholderDol != nullptr) {
        *outHasPlaceholderDol = false;
    }

    const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
    using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
    uint32_t dolTSharps[2][8];
    uint32_t dolTSharpCount = 0u;

    if (isSaneGuestPtr(d30)) {
        const uint8_t flagD0 = d30[gx_csm::kLightEnvObjFlagD0Offset];
        const uint8_t flagD1 = d30[gx_csm::kLightEnvObjFlagD1Offset];
        if (flagD0 == 0u && flagD1 == 0u) {
            const auto* uv = reinterpret_cast<const float*>(d30 + gx_csm::kLightEnvObjLmUvOffset);
            if (std::isfinite(uv[0]) && std::isfinite(uv[1]) &&
                std::isfinite(uv[2]) && std::isfinite(uv[3])) {
                std::memcpy(hdr.lm_uv_scale_off, uv, 16u);
            }
        }
        if (flagD1 == 0u) {
            auto extractDolSlot = [&](const uint8_t* wrap, uint32_t idx) noexcept {
                if (!isSaneGuestPtr(wrap)) {
                    return;
                }
                void* const* wvt = *reinterpret_cast<void* const* const*>(wrap);
                if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
                    return;
                }
                const uint8_t* srv = reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(wrap));
                if (isSaneGuestPtr(srv) &&
                    *reinterpret_cast<const uintptr_t*>(srv) == expectedSrvVtbl) {
                    const uint64_t q0 =
                        *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
                    const uint64_t q1 =
                        *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
                    const uint64_t imgType = (q1 >> 60u) & 0xFu;
                    const uint64_t va = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
                    if (imgType == 9u && va != 0ULL) {
                        const uint32_t dfmt = static_cast<uint32_t>((q0 >> 52u) & 0x3Fu);
                        const uint32_t nfmt = static_cast<uint32_t>((q0 >> 58u) & 0xFu);
                        const bool isSrgb =
                            (nfmt == 9u) && (dfmt == 1u || dfmt == 3u || dfmt == 10u ||
                                             dfmt == 35u || dfmt == 36u || dfmt == 37u || dfmt == 41u);
                        hdr.entity_dol_addrs[idx] = va;
                        hdr.entity_gbuf_flags |= static_cast<uint8_t>(1u << idx);
                        if (isSrgb) {
                            hdr.entity_dol_srgb_mask |= static_cast<uint8_t>(1u << idx);
                        }
                        if (dolTSharpCount < 2u) {
                            std::memcpy(dolTSharps[dolTSharpCount],
                                        srv + gx_csm::kCgSrvTSharpOffset, 32u);
                            ++dolTSharpCount;
                        }
                    }
                }
                if (idx == 0u && isSaneGuestPtr(wvt[15])) {
                    const uint8_t* cbRes =
                        reinterpret_cast<GetPtrFn>(wvt[15])(const_cast<uint8_t*>(wrap));
                    if (isSaneGuestPtr(cbRes)) {
                        const uint32_t reqSz = *reinterpret_cast<const uint32_t*>(
                            cbRes + gx_csm::kRefBufRequestedSizeOffset);
                        const auto* pTint = *reinterpret_cast<const float* const*>(
                            cbRes + gx_csm::kRefBufGpuBaseAddrOffset);
                        if (reqSz >= 12u && isSaneGuestPtr(pTint) &&
                            std::isfinite(pTint[0]) && std::isfinite(pTint[1]) &&
                            std::isfinite(pTint[2])) {
                            hdr.lm_tint[0] = pTint[0];
                            hdr.lm_tint[1] = pTint[1];
                            hdr.lm_tint[2] = pTint[2];
                            hdr.entity_gbuf_flags |= (1u << 2u);
                        }
                    }
                }
            };
            const auto* dol1Wrap = *reinterpret_cast<const uint8_t* const*>(
                d30 + gx_csm::kLightEnvObjDol1WrapOffset);
            const auto* dol2Wrap = *reinterpret_cast<const uint8_t* const*>(
                d30 + gx_csm::kLightEnvObjDol2WrapOffset);
            extractDolSlot(dol1Wrap, 0u);
            extractDolSlot(dol2Wrap, 1u);
        }
        if (outHasPlaceholderDol != nullptr) {
            const uint64_t defaultTexVa = getDefaultPlaceholderTexVa(getDefaultPlaceholderTexObj());
            *outHasPlaceholderDol = gx_csm::IsDolPlaceholderVa(
                flagD1, hdr.entity_dol_addrs[0], hdr.entity_dol_addrs[1], defaultTexVa);
        }
        if (outDolStateHash != nullptr) {
            *outDolStateHash = gx_csm::MixGbufDolStateHash(
                flagD0, flagD1, hdr.entity_dol_addrs[0], hdr.entity_dol_addrs[1],
                hdr.lm_uv_scale_off, hdr.lm_tint);
        }
    }
    if (dolTSharpCount > 0u) {
        gx_direct_vk::BindlessNoteTexTSharps(&dolTSharps[0][0], dolTSharpCount);
    }

    if (isSaneGuestPtr(itemEnv)) {
        const float ia = *reinterpret_cast<const float*>(itemEnv + gx_csm::kDrawParamInstAlphaOffset);
        if (std::isfinite(ia)) {
            hdr.inst_alpha = ia;
        }
        const float aw = *reinterpret_cast<const float*>(itemEnv + gx_csm::kDrawParamAmbWOffset);
        if (std::isfinite(aw)) {
            hdr.amb_w = aw;
        }
        // Sealed (`0x224df10:6602`, `0x224f120:6149`, `0x2253970:3144`):
        // On the live entity (`draw_param_src = ent+0xa0 / ent+0xd0`), `+0x100` is unpopulated
        // (it is only filled per-draw on the temporary `param_buf` via `LightEnvTable_FindOrInsert`
        // from `+0x108`). Always resolve `mat_id` directly from `EnvProbeMap` using `pkey = *(itemEnv+0x108)`.
        const uint8_t* lightMgr =
            *reinterpret_cast<const uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrLightMgrSingleton));
        if (isSaneGuestPtr(lightMgr)) {
            const uint8_t* host =
                *reinterpret_cast<const uint8_t* const*>(lightMgr + gx_csm::kLightMgrEnvHostPtrOffset);
            if (isSaneGuestPtr(host)) {
                const uint8_t* probeMap = *reinterpret_cast<const uint8_t* const*>(
                    host + gx_csm::kEnvHostProbeMapPtrOffset);
                if (isSaneGuestPtr(probeMap)) {
                    const uint64_t pkey =
                        *reinterpret_cast<const uint64_t*>(itemEnv + gx_csm::kDrawParamProbeKeyOffset);
                    const uint8_t* mb = probeMap + 0x10u;
                    const uint8_t* node = dinkumBucketFindU64Safe(mb, pkey, dinkumHashU64(pkey));
                    if (!node) {
                        node = dinkumBucketFindU64Safe(mb, 0x0000000100000001ULL,
                                                       dinkumHashU64(0x0000000100000001ULL));
                    }
                    if (!node) {
                        node = dinkumBucketFindU64Safe(mb, 0xffffffffffffffffULL,
                                                       dinkumHashU64(0xffffffffffffffffULL));
                    }
                    const uint8_t* probe = nullptr;
                    if (isSaneGuestPtr(node)) {
                        probe = *reinterpret_cast<const uint8_t* const*>(node + 0x18u);
                    } else {
                        const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(mb);
                        if (isSaneGuestPtr(head)) {
                            probe = *reinterpret_cast<const uint8_t* const*>(head + 0x18u);
                        }
                    }
                    if (isSaneGuestPtr(probe)) {
                        hdr.mat_id_u8 = *reinterpret_cast<const uint32_t*>(probe + 0x08u) & 0xFFu;
                    }
                }
            }
        }
    }
    hdr.entity_gbuf_flags |= (1u << 3u); // Valid
}

// Resolves the live `d30` GXLightEnvObj address without caching raw pointers in GxMdiEntityRecord:
//   - MapClusterB (`nodeKind == 2`): `ent + kMapClusterBLightEnvObjOffset (0x230)`
//   - SprjFD4ModelDispEntity (`nodeKind == 1`): first eligible visible ModelIns + 0x60
static inline const uint8_t* resolveEntityD30Ptr(const uint8_t* ent,
                                                 uint8_t nodeKind,
                                                 uint8_t visibleModelMask) noexcept {
    if (!isSaneGuestPtr(ent)) {
        return nullptr;
    }
    if (nodeKind == 2u) {
        return ent + gx_csm::kMapClusterBLightEnvObjOffset;
    }
    if (nodeKind != 1u) {
        return nullptr;
    }
    const void* pHead = *reinterpret_cast<void* const*>(ent + gx_csm::kModelDispListHeadOffset);
    if (!isSaneGuestPtr(pHead)) {
        return nullptr;
    }
    const void* pCur = *reinterpret_cast<void* const*>(pHead);
    if (!isSaneGuestPtr(pCur) || pCur == pHead) {
        return nullptr;
    }
    const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
    const uintptr_t matArrayVtbl = GX_VMA(gx_csm::kVmaVtblModelMatArray);
    uint32_t modelCnt = 0u;
    while (isSaneGuestPtr(pCur) && pCur != pHead && modelCnt < 4u) {
        const uint32_t curIdx = modelCnt++;
        const auto* entryBytes = static_cast<const uint8_t*>(pCur);
        const auto* m = *reinterpret_cast<const uint8_t* const*>(entryBytes + 0x10u);
        pCur = *reinterpret_cast<void* const*>(entryBytes);
        if (!isSaneGuestPtr(m) || *reinterpret_cast<const uintptr_t*>(m) != modelInsVtbl) {
            continue;
        }
        if (m[gx_csm::kModelInsVisibleOffset] == 0u) {
            continue;
        }
        if (visibleModelMask != 0u && ((visibleModelMask >> curIdx) & 1u) == 0u) {
            continue;
        }
        if (*reinterpret_cast<void* const*>(m + gx_csm::kModelInsClothOffset) != nullptr ||
            *reinterpret_cast<void* const*>(m + gx_csm::kModelInsExtraDeformOffset) != nullptr) {
            continue;
        }
        const auto* pMatArr = *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsMatArrayOffset);
        if (!isSaneGuestPtr(pMatArr) || *reinterpret_cast<const uintptr_t*>(pMatArr) != matArrayVtbl) {
            continue;
        }
        const uint32_t matCount = *reinterpret_cast<const uint32_t*>(pMatArr + gx_csm::kMatArrayCountOffset);
        const auto* pMatData = *reinterpret_cast<const float* const*>(pMatArr + gx_csm::kMatArrayDataOffset);
        const uint32_t rootSlot = *reinterpret_cast<const uint32_t*>(m + gx_csm::kModelInsRootMatSlotOffset);
        if (matCount == 0u || rootSlot >= matCount || !isSaneGuestPtr(pMatData)) {
            continue;
        }
        const auto* modelRes = *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsModelResOffset);
        if (!isSaneGuestPtr(modelRes)) {
            continue;
        }
        return m + gx_csm::kModelInsLightEnvObjOffset;
    }
    return nullptr;
}

// Resolves the exact live `(modelRes, ovr)` pair for a placeholder-textured submesh re-probe:
// avoids false-positive 15-frame infinite resync loops when the placeholder belongs to `ovrLod2`
// (different from `ovrLod01`) or to a secondary `ModelIns` on a multi-ModelIns entity.
static inline void resolveEntityPlaceholderTarget(const uint8_t* ent,
                                                  uint8_t nodeKind,
                                                  uint8_t modelIdx,
                                                  uint8_t usesLod2,
                                                  uintptr_t fallbackModelRes,
                                                  uintptr_t liveOvr01,
                                                  uintptr_t liveOvr2,
                                                  uintptr_t& outModelRes,
                                                  void*& outOvr) noexcept {
    outModelRes = fallbackModelRes;
    outOvr = reinterpret_cast<void*>(usesLod2 != 0u ? liveOvr2 : liveOvr01);
    if (nodeKind != 1u || modelIdx == 0u || !isSaneGuestPtr(ent)) {
        return;
    }
    const void* pHead = *reinterpret_cast<void* const*>(ent + gx_csm::kModelDispListHeadOffset);
    if (!isSaneGuestPtr(pHead)) {
        return;
    }
    const void* pCur = *reinterpret_cast<void* const*>(pHead);
    const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
    uint32_t curIdx = 0u;
    while (isSaneGuestPtr(pCur) && pCur != pHead && curIdx < 4u) {
        const auto* entryBytes = static_cast<const uint8_t*>(pCur);
        const auto* m = *reinterpret_cast<const uint8_t* const*>(entryBytes + 0x10u);
        pCur = *reinterpret_cast<void* const*>(entryBytes);
        if (curIdx == modelIdx) {
            if (isSaneGuestPtr(m) && *reinterpret_cast<const uintptr_t*>(m) == modelInsVtbl &&
                m[gx_csm::kModelInsVisibleOffset] != 0u) {
                const auto* mr = *reinterpret_cast<const uint8_t* const*>(
                    m + gx_csm::kModelInsModelResOffset);
                if (isSaneGuestPtr(mr)) {
                    void* ovr01 = nullptr;
                    void* ovr2 = nullptr;
                    readModelInsTexOvr(m, mr, ovr01, ovr2);
                    outModelRes = reinterpret_cast<uintptr_t>(mr);
                    outOvr = (usesLod2 != 0u) ? ovr2 : ovr01;
                }
            }
            return;
        }
        ++curIdx;
    }
}

// Replicates `extractEntityGbufColdData`'s safe d30 reads to detect async `.btab` DOL1/DOL2 swaps
// (1x1 placeholder -> real BC7, Night BC7 -> Blood Moon BC7, or lmUv/lmTint/flag updates).
static inline uint64_t computeEntityDolStateHash(const uint8_t* d30,
                                                 uint64_t defaultTexVa,
                                                 bool& outHasPlaceholderDol) noexcept {
    outHasPlaceholderDol = false;
    if (!isSaneGuestPtr(d30)) {
        return 0ULL;
    }
    const uint8_t flagD0 = d30[gx_csm::kLightEnvObjFlagD0Offset];
    const uint8_t flagD1 = d30[gx_csm::kLightEnvObjFlagD1Offset];
    float lmUv[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    float lmTint[3] = {1.0f, 1.0f, 1.0f};
    uint64_t dolVa[2] = {0ULL, 0ULL};
    if (flagD0 == 0u && flagD1 == 0u) {
        const auto* uv = reinterpret_cast<const float*>(d30 + gx_csm::kLightEnvObjLmUvOffset);
        if (std::isfinite(uv[0]) && std::isfinite(uv[1]) &&
            std::isfinite(uv[2]) && std::isfinite(uv[3])) {
            std::memcpy(lmUv, uv, 16u);
        }
    }
    if (flagD1 == 0u) {
        const uintptr_t expectedSrvVtbl = GX_VMA(gx_csm::kVmaVtblCgShaderResourceView);
        using GetPtrFn = const uint8_t* (GX_SYSV_ABI *)(void*);
        auto readDolSlot = [&](const uint8_t* wrap, uint32_t idx) noexcept {
            if (!isSaneGuestPtr(wrap)) {
                return;
            }
            void* const* wvt = *reinterpret_cast<void* const* const*>(wrap);
            if (!isSaneGuestPtr(wvt) || !isSaneGuestPtr(wvt[3])) {
                return;
            }
            const uint8_t* srv = reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<uint8_t*>(wrap));
            if (isSaneGuestPtr(srv) &&
                *reinterpret_cast<const uintptr_t*>(srv) == expectedSrvVtbl) {
                const uint64_t q0 =
                    *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset);
                const uint64_t q1 =
                    *reinterpret_cast<const uint64_t*>(srv + gx_csm::kCgSrvTSharpOffset + 8u);
                const uint64_t imgType = (q1 >> 60u) & 0xFu;
                const uint64_t va = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
                if (imgType == 9u && va != 0ULL) {
                    dolVa[idx] = va;
                }
            }
            if (idx == 0u && isSaneGuestPtr(wvt[15])) {
                const uint8_t* cbRes =
                    reinterpret_cast<GetPtrFn>(wvt[15])(const_cast<uint8_t*>(wrap));
                if (isSaneGuestPtr(cbRes)) {
                    const uint32_t reqSz = *reinterpret_cast<const uint32_t*>(
                        cbRes + gx_csm::kRefBufRequestedSizeOffset);
                    const auto* pTint = *reinterpret_cast<const float* const*>(
                        cbRes + gx_csm::kRefBufGpuBaseAddrOffset);
                    if (reqSz >= 12u && isSaneGuestPtr(pTint) &&
                        std::isfinite(pTint[0]) && std::isfinite(pTint[1]) &&
                        std::isfinite(pTint[2])) {
                        lmTint[0] = pTint[0];
                        lmTint[1] = pTint[1];
                        lmTint[2] = pTint[2];
                    }
                }
            }
        };
        const auto* dol1Wrap = *reinterpret_cast<const uint8_t* const*>(
            d30 + gx_csm::kLightEnvObjDol1WrapOffset);
        const auto* dol2Wrap = *reinterpret_cast<const uint8_t* const*>(
            d30 + gx_csm::kLightEnvObjDol2WrapOffset);
        readDolSlot(dol1Wrap, 0u);
        readDolSlot(dol2Wrap, 1u);
    }
    outHasPlaceholderDol = gx_csm::IsDolPlaceholderVa(flagD1, dolVa[0], dolVa[1], defaultTexVa);
    return gx_csm::MixGbufDolStateHash(flagD0, flagD1, dolVa[0], dolVa[1], lmUv, lmTint);
}

static bool extractSubmeshesFromModelRes(
    const uint8_t* model,
    const float* pMatData,
    uint32_t matCount,
    uint32_t expectedBoneSlot,
    uint64_t dispMaskLo,
    uint64_t dispMaskHi,
    void* ovrLod01,
    void* ovrLod2,
    gx_csm::GxStaticSubmeshRegDesc* outSubs,
    uint32_t maxSubs,
    uint32_t& outSubCount,
    uint32_t& outShadowOpaqueCount,
    uint32_t& outFallbackCount,
    uint32_t& outWindOrSkinCount,
    uint32_t& outTotalShadowSubs,
    uint64_t& outOpaqueMeshMaskLo,
    uint64_t& outOpaqueMeshMaskHi,
    uint64_t& outGbufSkipMaskLo,
    uint64_t& outGbufSkipMaskHi,
    uint8_t& outGbufBucketMask,
    uint32_t& outGbufCoveredSubCount,
    uint32_t& outGbufFallbackCount,
    bool& outHasPlaceholderTex,
    uint16_t& outPlaceholderSubIdx,
    uint64_t& outPlaceholderTexVa,
    bool& outPlaceholderUsesLod2,
    GxExtractFailCounts& outFails,
    bool forceRtOnly = false,
    bool forceGbufOnly = false) noexcept {
    if (!isSaneGuestPtr(model)) {
        return false;
    }
    if (model[gx_csm::kModelResGpuReadyOffset] == 0u) {
        return false; // GPU buffers not uploaded yet; retry next frame
    }
    if (model[gx_csm::kModelResLayer24FlagOffset] != 0u) {
        outFallbackCount = 1u;
        ++outGbufFallbackCount;
        ++outFails.other;
        return true; // Special layer 0x24 -> skipped in shadow passes / fallback
    }
    const uint32_t matMaskOr = *reinterpret_cast<const uint32_t*>(model + gx_csm::kModelResMatMaskOrOffset);
    if ((matMaskOr & 0x87u) == 0u) {
        if (matMaskOr != 0u) {
            // Non-shadow Main Scene layer (e.g. 0x08 forward/additive or 0x40 decal): keep ShadowMDI
            // untouched, but block CPU 1 G-Buffer early-skip if combined on a multi-ModelIns entity.
            ++outGbufFallbackCount;
        }
        return true; // Zero shadow-casting materials
    }

    const int32_t meshCount = *reinterpret_cast<const int32_t*>(model + gx_csm::kModelResMeshCountOffset);
    if (meshCount <= 0 || meshCount > 512) {
        return true;
    }
    const uint8_t* meshTable = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResMeshTableOffset);
    const uint8_t* ibTable   = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResIbTableOffset);
    const uint8_t* vbTable   = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResVbTableOffset);
    const uint32_t layoutCount = *reinterpret_cast<const uint32_t*>(model + gx_csm::kModelResLayoutCountOffset);
    const uint8_t* layoutTable = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResLayoutTableOffset);
    void* const* matTable    = *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableOffset);
    void* const* matTableEnd = *reinterpret_cast<void* const* const*>(model + gx_csm::kModelResMatTableEndOffset);
    if (!isSaneGuestPtr(meshTable) || !isSaneGuestPtr(ibTable) || !isSaneGuestPtr(vbTable) ||
        !isSaneGuestPtr(matTable) || !isSaneGuestPtr(matTableEnd) || matTableEnd < matTable) {
        return false;
    }
    const size_t matTableCount = static_cast<size_t>(matTableEnd - matTable);

    const uint8_t* subAabbBegin = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResSubAabbBeginOffset);
    const uint8_t* subAabbEnd   = *reinterpret_cast<const uint8_t* const*>(model + gx_csm::kModelResSubAabbEndOffset);
    const size_t subAabbCount =
        (isSaneGuestPtr(subAabbBegin) && isSaneGuestPtr(subAabbEnd) && subAabbEnd > subAabbBegin)
            ? static_cast<size_t>(subAabbEnd - subAabbBegin) / 24u
            : 0u;

    uint32_t localTexDiag[8]{};
    for (int32_t m = 0; m < meshCount; ++m) {
        const uint8_t* me = meshTable + static_cast<size_t>(m) * gx_csm::kMeshEntryStride;
        const uint32_t entryFlags = *reinterpret_cast<const uint32_t*>(me + gx_csm::kMeshEntryFlagsOffset);
        if ((entryFlags & 1u) == 0u) {
            continue; // Matches sub_21cfb30: edge-only / non-standard submesh skipped in shadow passes
        }
        const uint16_t entryLodMask = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryLodMaskOffset);
        if ((entryLodMask & 0x7u) == 0u) {
            continue; // Matches sub_21cfb30:2981: submesh disabled across all LOD 0..2
        }
        const uint16_t matIdx = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryMatIndexOffset);
        if (matIdx >= matTableCount) {
            ++outFallbackCount;
            ++outGbufFallbackCount;
            ++outFails.other;
            continue;
        }
        const auto* mat = static_cast<const uint8_t*>(matTable[matIdx]);
        if (!isSaneGuestPtr(mat)) {
            ++outFallbackCount;
            ++outGbufFallbackCount;
            ++outFails.other;
            continue;
        }
        // Exact 1:1 parity with sub_21cfb30:2997 (`_mm_testz_si128(ctxMask128, matMask128)`):
        // skip submeshes hidden by the instance's ModelDispMask (broken/alternate prop parts)
        // BEFORE checking matFlags so hidden non-shadow parts do not count against ShadowMDI or gbufPureAll.
        const uint64_t matMaskLo =
            *reinterpret_cast<const uint64_t*>(mat + gx_csm::kResolvedMatDispMaskOffset);
        const uint64_t matMaskHi =
            *reinterpret_cast<const uint64_t*>(mat + gx_csm::kResolvedMatDispMaskOffset + 8u);
        if (((matMaskLo & dispMaskLo) | (matMaskHi & dispMaskHi)) == 0ULL) {
            continue;
        }
        const uint32_t matFlags = *reinterpret_cast<const uint32_t*>(mat + gx_csm::kResolvedMatFlagsOffset);
        if ((matFlags & 0x87u) == 0u) {
            if (matFlags != 0u) {
                // Visible non-shadow Main Scene submesh (e.g. 0x08 forward/additive or 0x40 decal):
                // leave ShadowMDI untouched, but forbid CPU 1 G-Buffer early-skip so pass 0x3e still emits it!
                ++outGbufFallbackCount;
            }
            continue; // Does not cast shadows (e.g. non-shadow layer)
        }
        ++outTotalShadowSubs;

        const uint8_t isSkinned     = mat[gx_csm::kResolvedMatIsSkinnedOffset];
        const uint8_t dualSkin      = mat[gx_csm::kResolvedMatDualSkinOffset];
        const uint8_t isTessellated = mat[gx_csm::kResolvedMatIsTessellatedOffset];
        const uint8_t* flverMat = *reinterpret_cast<const uint8_t* const*>(mat + gx_csm::kResolvedMatFlverMatPtrOffset);
        const uint32_t info8c   = isSaneGuestPtr(flverMat)
                                      ? *reinterpret_cast<const uint32_t*>(flverMat + gx_csm::kFlverMatAlphaTestFlagOffset)
                                      : 0u;
        // Hardware tessellation / displacement (`GX04` 0x0edb6c0 / `GX90` 0x0edb740 -> `mat[0x30]`,
        // 0.60% of map materials such as Forbidden Woods PN-Triangle tree trunks `m009001..m009007`
        // that share `GXFlver_ColDifSpcBumpDOL.spx` with untessellated walls): route to Legacy HS+DS
        // so both G-Buffer silhouettes and shadows match PS4 1:1.
        // Stage 2B: admit solid tessellated/displaced/snow/non-DOL-cutout static meshes as strictly
        // RT-only (`is_shadow_caster = 0`, `pso_bucket_id = 0`) while keeping Grass/Water/Cloth/
        // translucent/decal layers excluded from RT BVH.
        const bool isTranslucentOrDecal = ((matFlags & 0x42u) != 0u);
        const bool isSolidRtLayer = ((matFlags & 0x85u) != 0u) && !isTranslucentOrDecal;
        if (isSkinned != 0u || dualSkin != 0u) {
            ++outFallbackCount;
            ++outGbufFallbackCount;
            ++outWindOrSkinCount;
            continue;
        }
        bool isRtOnlySubmesh = forceRtOnly;
        if (isTessellated != 0u || isAnimatedOrSpecialFlverSpx(flverMat)) {
            ++outFallbackCount;
            ++outGbufFallbackCount;
            ++outWindOrSkinCount;
            if (!isSolidRtLayer || isRtExcludedStaticFlverSpx(flverMat)) {
                continue;
            }
            isRtOnlySubmesh = true;
        } else if (forceRtOnly) {
            ++outFallbackCount;
            ++outGbufFallbackCount;
            ++outWindOrSkinCount;
            if (!isSolidRtLayer || isRtExcludedStaticFlverSpx(flverMat)) {
                continue;
            }
        }
        // Support rigid single-bone submeshes (hasInvBind == 0 && palCnt == 0): when a rigid
        // stationary `<Obj` (e.g. Hunter's Dream shelves/furniture o214001..o214007) binds a
        // submesh to a distinct rigid bone slot, capture its exact 3x4 world matrix per-submesh.
        const uint8_t hasInvBind = me[gx_csm::kMeshEntryHasInvBindOffset];
        const uint16_t palCnt = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryPaletteCountOffset);
        const uint16_t singleBone = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntrySingleBoneIdxOffset);
        if (hasInvBind != 0u || palCnt != 0u) {
            if (!isRtOnlySubmesh) {
                ++outFallbackCount;
                ++outGbufFallbackCount;
                ++outWindOrSkinCount;
            }
            ++outFails.bone;
            continue;
        }
        bool useCustomWorld = false;
        const float* customMat = nullptr;
        // Sealed sub_21d1080 (L2138-2147): when model[0x200] != 0 (`isGlobalBone`, set on 100% of
        // map FLVERs via hdr[0x68] & 0x04) and group[0x04] == 0 (`hasInvBind == 0`), the engine
        // NEVER reads `group + 0x16` (`singleBoneIdx`) and uploads `bonePalette[0..boneCount-1]`
        // directly. When `boneCount <= 1` and `expectedBoneSlot == 0`, there is only bonePalette[0]
        // (100% map FLVERs). Multi-bone global-bone models (`boneCount > 1` or non-zero root) must
        // fall back rather than substituting `pMatData[singleBone]`.
        const bool isGlobalBone = (model[gx_csm::kModelResIsGlobalBoneOffset] != 0u);
        const int32_t boneCount =
            *reinterpret_cast<const int32_t*>(model + gx_csm::kModelResBoneCountOffset);
        if (isGlobalBone) {
            if (boneCount > 1 || expectedBoneSlot != 0u) {
                if (!isRtOnlySubmesh) {
                    ++outFallbackCount;
                    ++outGbufFallbackCount;
                }
                ++outFails.bone;
                continue;
            }
        } else if (singleBone != expectedBoneSlot) {
            // Sealed sub_21d1080 (L2203-2212): when model[0x200] == 0 && hasInvBind == 0 && palCnt == 0,
            // the engine binds `bonePalette + singleBone * 12` (identical 3x4 row-major world matrix).
            if (pMatData != nullptr && singleBone < matCount) {
                const float* boneMat = pMatData + static_cast<size_t>(singleBone) * 12u;
                const bool sameMat =
                    (expectedBoneSlot < matCount &&
                     std::memcmp(boneMat,
                                 pMatData + static_cast<size_t>(expectedBoneSlot) * 12u,
                                 12u * sizeof(float)) == 0);
                if (!sameMat) {
                    useCustomWorld = true;
                    customMat = boneMat;
                }
            } else {
                if (!isRtOnlySubmesh) {
                    ++outFallbackCount;
                    ++outGbufFallbackCount;
                }
                ++outFails.bone;
                continue;
            }
        }
        bool isCutoutGbufOnly = false;
        if (!isRtOnlySubmesh && (matFlags != 1u || info8c != 0u)) {
            ++outFallbackCount;
            ++outFails.alpha;
            // Honest Tier 2 G-Buffer coverage: rigid 1-layer cutout submeshes (`AlphaCutout1L`)
            // remain Shadow Fallbacks (`is_shadow_caster = 0`), and when `BB_GPU_GBUF_MDI != 0`
            // are registered into StaticMeshRegistry so `gbuf_cull.comp` culls bucket 4.
            if (isEligibleCutoutGbufMaterial(flverMat, matFlags, info8c)) {
                ++outFails.cutoutGbuf;
                if (gx_direct_vk::GpuGbufMdiMode() != 0u) {
                    isCutoutGbufOnly = true;
                }
            }
            if (!isCutoutGbufOnly) {
                ++outGbufFallbackCount;
                if (isSolidRtLayer && !isRtExcludedStaticFlverSpx(flverMat)) {
                    isRtOnlySubmesh = true;
                } else {
                    continue;
                }
            }
        }
        if (m >= 128) {
            if (!isRtOnlySubmesh) {
                if (!isCutoutGbufOnly) {
                    ++outFallbackCount;
                }
                ++outGbufFallbackCount;
                isCutoutGbufOnly = false;
                isRtOnlySubmesh = true;
            }
        }

        const uint16_t numIbs = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryNumIbsOffset);
        const uint16_t numVbs = *reinterpret_cast<const uint16_t*>(me + gx_csm::kMeshEntryNumVbsOffset);
        if (numIbs == 0u || numVbs == 0u) {
            continue;
        }
        const auto* ibIdxArr = *reinterpret_cast<const int32_t* const*>(me + gx_csm::kMeshEntryIbIdxArrOffset);
        const auto* vbIdxArr = *reinterpret_cast<const int32_t* const*>(me + gx_csm::kMeshEntryVbIdxArrOffset);
        if (!isSaneGuestPtr(ibIdxArr) || !isSaneGuestPtr(vbIdxArr) || vbIdxArr[0] < 0) {
            if (!isCutoutGbufOnly) {
                ++outFallbackCount;
                ++outFails.other;
            }
            ++outGbufFallbackCount;
            continue;
        }

        const uint8_t* vb0 = vbTable + static_cast<size_t>(vbIdxArr[0]) * gx_csm::kVbEntryStride;
        const uint32_t vbLayoutIdx = *reinterpret_cast<const uint32_t*>(vb0 + gx_csm::kVbEntryLayoutIdxOffset);
        const uint32_t vbStride   = *reinterpret_cast<const uint32_t*>(vb0 + gx_csm::kVbEntryVertexStrideOffset);
        const uint32_t vbBaseVtx  = *reinterpret_cast<const uint32_t*>(vb0 + gx_csm::kVbEntryBaseVertexOffset);
        const uint8_t* vbGpuObj   = *reinterpret_cast<const uint8_t* const*>(vb0 + gx_csm::kVbEntryGpuBufObjOffset);
        const uint32_t vbByteOff  = *reinterpret_cast<const uint32_t*>(vb0 + gx_csm::kVbEntryByteOffsetOffset);
        const uint32_t vbMaxVert  = *reinterpret_cast<const uint32_t*>(vb0 + gx_csm::kVbEntryVertexCountOffset);
        if (!isSaneGuestPtr(vbGpuObj) || vbStride < 12u || vbStride > 256u) {
            if (!isCutoutGbufOnly) {
                ++outFallbackCount;
                ++outFails.other;
            }
            ++outGbufFallbackCount;
            continue;
        }
        // Parse sealed GXModelMeshResource BufferLayoutEntry (`model+0x198` -> `GXVertexElement[]`)
        // to populate exact Tier 2 G-Buffer compressed attribute offsets & formats.
        uint16_t attrPosOff = 0u;
        uint16_t attrNrmOff = 0xFFFFu;
        uint16_t attrTanOff = 0xFFFFu;
        uint16_t attrTan1Off = 0xFFFFu;
        uint16_t attrUv0Off = 0xFFFFu;
        uint16_t attrUv1Off = 0xFFFFu;
        uint8_t attrColOff = 0xFFu;
        uint8_t attrNrmFmt = 0u;
        uint8_t attrUvFmt = 0u;
        uint8_t attrPosFmt = 0u;
        uint8_t attrTanFmt = 0u;
        uint8_t attrTan1Fmt = 0u;
        uint8_t attrColFmt = 0u;
        uint8_t attrUv1Fmt = 0u;
        bool hasNormal = false;
        bool hasTangent = false;
        bool hasUv0 = false;
        if (isSaneGuestPtr(layoutTable) && vbLayoutIdx < layoutCount && layoutCount <= 256u) {
            const uint8_t* ble =
                layoutTable + static_cast<size_t>(vbLayoutIdx) * gx_csm::kBufferLayoutEntryStride;
            const uint8_t* elems = *reinterpret_cast<const uint8_t* const*>(
                ble + gx_csm::kBufferLayoutElemArrayOffset);
            const uint32_t elemCount =
                *reinterpret_cast<const uint32_t*>(ble + gx_csm::kBufferLayoutElemCountOffset);
            if (isSaneGuestPtr(elems) && elemCount > 0u && elemCount <= 32u) {
                for (uint32_t ei = 0u; ei < elemCount; ++ei) {
                    const uint8_t* ve = elems + static_cast<size_t>(ei) * gx_csm::kVertexElemStride;
                    const uint32_t sem =
                        *reinterpret_cast<const uint32_t*>(ve + gx_csm::kVertexElemSemanticOffset);
                    const uint32_t sidx =
                        *reinterpret_cast<const uint32_t*>(ve + gx_csm::kVertexElemSemIdxOffset);
                    const uint32_t fmt =
                        *reinterpret_cast<const uint32_t*>(ve + gx_csm::kVertexElemFormatOffset);
                    const uint32_t stream =
                        *reinterpret_cast<const uint32_t*>(ve + gx_csm::kVertexElemStreamOffset);
                    const uint32_t boff =
                        *reinterpret_cast<const uint32_t*>(ve + gx_csm::kVertexElemByteOffsetOffset);
                    if (stream != 0u || boff >= vbStride) {
                        continue;
                    }
                    if (sem == 0u && sidx == 0u) {
                        attrPosOff = static_cast<uint16_t>(boff);
                        attrPosFmt = static_cast<uint8_t>(fmt & 0xFFu);
                    } else if (sem == 3u && sidx == 0u) {
                        attrNrmOff = static_cast<uint16_t>(boff);
                        attrNrmFmt = static_cast<uint8_t>(fmt & 0xFFu);
                        hasNormal = true;
                    } else if (sem == 6u && sidx == 0u) {
                        attrTanOff = static_cast<uint16_t>(boff);
                        attrTanFmt = static_cast<uint8_t>(fmt & 0xFFu);
                        hasTangent = true;
                    } else if (sem == 6u && sidx == 1u) {
                        attrTan1Off = static_cast<uint16_t>(boff);
                        attrTan1Fmt = static_cast<uint8_t>(fmt & 0xFFu);
                    } else if (sem == 9u && (attrColOff == 0xFFu || sidx == 1u)) {
                        attrColOff = static_cast<uint8_t>(boff & 0xFFu);
                        attrColFmt = static_cast<uint8_t>(fmt & 0xFFu);
                    } else if (sem == 5u && sidx == 0u) {
                        attrUv0Off = static_cast<uint16_t>(boff);
                        attrUvFmt = static_cast<uint8_t>(fmt & 0xFFu);
                        hasUv0 = true;
                    } else if (sem == 5u && sidx == 1u) {
                        attrUv1Off = static_cast<uint16_t>(boff);
                        attrUv1Fmt = static_cast<uint8_t>(fmt & 0xFFu);
                    }
                }
            }
        }
        // Sealed DXGI_FORMAT values from eboot.bin `sub_e4faa0` table (file 0x472ea80):
        //   Pos=6 (R32G32B32_FLOAT), Nrm/Tan/Tan1=30 (R8G8B8A8_UINT), Col=28 (R8G8B8A8_UNORM),
        //   UV=14 (R16G16B16A16_SINT) or 38 (R16G16_SINT). All BDA pulls require 4-byte alignment.
        // Sealed `vs_c829ee58` + 1,306 map `MulMaskDOL` FLVERs:
        //   `2LFull` strictly requires fmt=14 UV0 (`uv0+uv1`), fmt=14 UV1 (`uv_lm+uv_mask`), and fmt=30 Tan1.
        const bool attrsValidFor1L =
            ((vbStride & 3u) == 0u) &&
            (attrPosFmt == 6u && (attrPosOff & 3u) == 0u && attrPosOff + 12u <= vbStride) &&
            (attrNrmFmt == 30u && (attrNrmOff & 3u) == 0u && attrNrmOff + 4u <= vbStride) &&
            (attrTanFmt == 30u && (attrTanOff & 3u) == 0u && attrTanOff + 4u <= vbStride) &&
            ((attrUvFmt == 14u && (attrUv0Off & 3u) == 0u && attrUv0Off + 8u <= vbStride) ||
             (attrUvFmt == 38u && (attrUv0Off & 3u) == 0u && attrUv0Off + 4u <= vbStride)) &&
            (attrColOff == 0xFFu ||
             (attrColFmt == 28u && (attrColOff & 3u) == 0u && static_cast<uint32_t>(attrColOff) + 4u <= vbStride));
        const bool attrsValidFor2LAlb =
            attrsValidFor1L && (attrUv1Off != 0xFFFFu) &&
            (attrUv1Fmt == 38u || attrUv1Fmt == 14u) &&
            ((attrUv1Off & 3u) == 0u) && (attrUv1Off + 4u <= vbStride);
        const bool attrsValidFor2LFull =
            attrsValidFor1L &&
            (attrUvFmt == 14u && (attrUv0Off & 3u) == 0u && attrUv0Off + 8u <= vbStride) &&
            (attrUv1Off != 0xFFFFu && attrUv1Fmt == 14u && (attrUv1Off & 3u) == 0u &&
             attrUv1Off + 8u <= vbStride) &&
            (attrTan1Off != 0xFFFFu && attrTan1Fmt == 30u && (attrTan1Off & 3u) == 0u &&
             attrTan1Off + 4u <= vbStride);
        uint64_t matTexAddrs[12]{};
        uint16_t matTexSrgbMask = 0u;
        uint16_t matTexPresentMask = 0u;
        float matUvScale01[4]{1.0f, 1.0f, 1.0f, 1.0f};
        float matUvScale23[4]{1.0f, 1.0f, 1.0f, 1.0f};
        uint32_t matSamplerWrapPack = 0u;
        bool matHasPlaceholder = false;
        uint64_t matPlaceholderVa = 0ULL;
        bool matUvMismatchL0 = false;
        bool matUvMismatchL1 = false;
        bool matHasEmissiveTex = false;
        extractMaterialTexturesFromResolvedMat(mat, ovrLod01, matTexAddrs, matTexSrgbMask,
                                               matTexPresentMask, matUvScale01, matUvScale23,
                                               matSamplerWrapPack, localTexDiag,
                                               matHasPlaceholder, matPlaceholderVa,
                                               matUvMismatchL0, matUvMismatchL1,
                                               matHasEmissiveTex);
        uint8_t gbufBucket = 0u;
        uint8_t gbufFbReason = 0u;
        uint8_t matFlagsExtra = 0u;
        uint32_t matKeyHash = 0u;
        float matCbReg0[4]{1.0f, 1.0f, 1.0f, 0.0f};
        float matCbReg1[4]{1.0f, 1.0f, 1.0f, 0.0f};
        float matExtraParams[4]{0.0f, 0.0f, 0.0f, 0.0f};
        float matAlphaRef = 0.0f;
        classifyFlverGbufMaterial(mat, flverMat, matFlags, info8c, numVbs, hasNormal, hasTangent,
                                  hasUv0, attrsValidFor1L, attrsValidFor2LAlb, attrsValidFor2LFull,
                                  attrUv1Off, matUvMismatchL0, matUvMismatchL1,
                                  matTexAddrs, matTexSrgbMask, matTexPresentMask,
                                  matSamplerWrapPack, matUvScale01, matUvScale23,
                                  matHasEmissiveTex, gbufBucket,
                                  gbufFbReason, matFlagsExtra, matKeyHash, matCbReg0, matCbReg1,
                                  matExtraParams, matAlphaRef);
        // Lazy LOD 2 texture-override snapshot (only evaluated when `ovrLod2 != ovrLod01` and
        // an `entryLod >= 2` FaceSet actually exists on this submesh).
        bool lod2MatReady = false;
        uint64_t matTexAddrs2[12]{};
        uint16_t matTexSrgbMask2 = 0u;
        uint16_t matTexPresentMask2 = 0u;
        float matUvScale01_2[4]{1.0f, 1.0f, 1.0f, 1.0f};
        float matUvScale23_2[4]{1.0f, 1.0f, 1.0f, 1.0f};
        uint32_t matSamplerWrapPack2 = 0u;
        uint8_t gbufBucket2 = 0u;
        uint8_t gbufFbReason2 = 0u;
        uint8_t matFlagsExtra2 = 0u;
        uint32_t matKeyHash2 = 0u;
        float matCbReg0_2[4]{1.0f, 1.0f, 1.0f, 0.0f};
        float matCbReg1_2[4]{1.0f, 1.0f, 1.0f, 0.0f};
        float matExtraParams2[4]{0.0f, 0.0f, 0.0f, 0.0f};
        float matAlphaRef2 = 0.0f;
        if (matHasPlaceholder && !isRtOnlySubmesh && gbufBucket >= 1u && gbufBucket <= 4u &&
            !outHasPlaceholderTex) {
            outHasPlaceholderTex = true;
            outPlaceholderSubIdx = static_cast<uint16_t>(m);
            outPlaceholderTexVa = matPlaceholderVa;
            outPlaceholderUsesLod2 = false;
        }
        const bool noShadow = isCutoutGbufOnly || isRtOnlySubmesh || forceGbufOnly;
        if (forceGbufOnly && !isRtOnlySubmesh && !isCutoutGbufOnly) {
            ++outFallbackCount;
        }
        if (isRtOnlySubmesh) {
            gbufBucket = 0u;
            if (attrPosFmt != 6u || (attrPosOff & 3u) != 0u || attrPosOff + 12u > vbStride) {
                continue;
            }
        } else if (isCutoutGbufOnly && gbufBucket != 4u) {
            ++outGbufFallbackCount;
            continue;
        } else if (forceGbufOnly && (gbufBucket < 1u || gbufBucket > 4u)) {
            ++outGbufFallbackCount;
            continue;
        }
        const uint64_t vbGpuBase = reinterpret_cast<uint64_t>(
            *reinterpret_cast<const void* const*>(vbGpuObj + gx_csm::kRefBufGpuBaseAddrOffset));
        const uint32_t vbReqSize =
            *reinterpret_cast<const uint32_t*>(vbGpuObj + gx_csm::kRefBufRequestedSizeOffset);
        const uint64_t vbFoldedOff = static_cast<uint64_t>(vbByteOff) +
                                     static_cast<uint64_t>(vbBaseVtx) * static_cast<uint64_t>(vbStride);
        if (vbGpuBase == 0ULL || vbFoldedOff + vbStride > vbReqSize) {
            if (!isRtOnlySubmesh) {
                if (!noShadow) {
                    ++outFallbackCount;
                    ++outFails.other;
                }
                ++outGbufFallbackCount;
            }
            continue;
        }

        uint64_t vb2Va = 0ULL;
        uint16_t vb2Stride = 0u;
        if (numVbs >= 2u && vbIdxArr[1] >= 0) {
            const uint8_t* vb1 = vbTable + static_cast<size_t>(vbIdxArr[1]) * gx_csm::kVbEntryStride;
            const uint32_t s1 = *reinterpret_cast<const uint32_t*>(vb1 + gx_csm::kVbEntryVertexStrideOffset);
            const uint32_t v1 = *reinterpret_cast<const uint32_t*>(vb1 + gx_csm::kVbEntryBaseVertexOffset);
            const uint8_t* obj1 = *reinterpret_cast<const uint8_t* const*>(vb1 + gx_csm::kVbEntryGpuBufObjOffset);
            const uint32_t off1 = *reinterpret_cast<const uint32_t*>(vb1 + gx_csm::kVbEntryByteOffsetOffset);
            if (isSaneGuestPtr(obj1) && s1 > 0u && s1 <= 256u) {
                const uint64_t base1 = reinterpret_cast<uint64_t>(
                    *reinterpret_cast<const void* const*>(obj1 + gx_csm::kRefBufGpuBaseAddrOffset));
                if (base1 != 0ULL) {
                    vb2Va = base1 + off1 + static_cast<uint64_t>(v1) * s1;
                    vb2Stride = static_cast<uint16_t>(s1);
                }
            }
        }

        const uint32_t prevSubCount = outSubCount;
        const uint32_t prevShadowCount = outShadowOpaqueCount;
        bool subOk = false;
        bool hadCandidateIb = false;
        bool subUnsupported = false;
        bool subCullFail = false;
        for (uint32_t ii = 0u; !subUnsupported && ii < numIbs; ++ii) {
            if (ibIdxArr[ii] < 0) {
                continue;
            }
            const uint8_t* ibe = ibTable + (static_cast<size_t>(ibIdxArr[ii]) << 5);
            const int32_t ibFlags = *reinterpret_cast<const int32_t*>(ibe + gx_csm::kIbEntryFlagsOffset);
            if (ibFlags < 0) {
                continue; // Non-standard edge/debug FaceSet
            }
            const uint32_t entryLod = (static_cast<uint32_t>(ibFlags) >> 24) & 0xFu;
            if (entryLod > 2u || ((entryLodMask >> entryLod) & 1u) == 0u) {
                continue; // Matches sub_21cfb30:2981: IB LOD out of range or masked out by entryLodMask
            }
            hadCandidateIb = true;
            const uint32_t topo = *reinterpret_cast<const uint32_t*>(ibe + gx_csm::kIbEntryTopologyOffset);
            const uint32_t fmt  = *reinterpret_cast<const uint32_t*>(ibe + gx_csm::kIbEntryFormatOffset);
            const uint32_t cull = *reinterpret_cast<const uint32_t*>(ibe + gx_csm::kIbEntryCullModeOffset);
            const uint32_t idxCnt = *reinterpret_cast<const uint32_t*>(ibe + gx_csm::kIbEntryIndexCountOffset);
            const uint32_t subStart = *reinterpret_cast<const uint32_t*>(ibe + gx_csm::kIbEntrySubStartIdxOffset);
            const uint8_t* ibWrap = *reinterpret_cast<const uint8_t* const*>(ibe + gx_csm::kIbEntryWrapperPtrOffset);
            // Only TriangleList + u16/u32 + CullNone(0) / CullBack(2) enter GPU MDI buckets;
            // CullFront(1) stays on legacy fallback so winding is never inverted.
            if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u) ||
                idxCnt < 3u || !isSaneGuestPtr(ibWrap)) {
                subUnsupported = true;
                if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u)) {
                    subCullFail = true;
                }
                continue;
            }
            const uint32_t baseStart = *reinterpret_cast<const uint32_t*>(ibWrap + gx_csm::kIbWrapperBaseStartIdxOffset);
            const uint8_t* ibGpuObj = *reinterpret_cast<const uint8_t* const*>(ibWrap + gx_csm::kIbWrapperGpuBufObjOffset);
            if (!isSaneGuestPtr(ibGpuObj)) {
                subUnsupported = true;
                continue;
            }
            const uint64_t ibGpuBase = reinterpret_cast<uint64_t>(
                *reinterpret_cast<const void* const*>(ibGpuObj + gx_csm::kRefBufGpuBaseAddrOffset));
            if (ibGpuBase == 0ULL) {
                subUnsupported = true;
                continue;
            }
            if (outSubCount >= maxSubs) {
                subUnsupported = true;
                break;
            }

            auto& dst = outSubs[outSubCount++];
            if (!noShadow) {
                ++outShadowOpaqueCount;
            }
            dst = {};
            dst.vb_va = vbGpuBase + vbFoldedOff;
            dst.vb2_va = vb2Va;
            dst.ib_va = ibGpuBase;
            dst.ib_first_idx = baseStart + subStart;
            dst.index_count = idxCnt;
            dst.vertex_offset = 0; // Base vertex folded directly into vb_va
            dst.max_vertex = vbMaxVert;
            dst.submesh_idx = static_cast<uint32_t>(m);
            dst.flver_mat_flags = matFlags;
            dst.vb_stride = static_cast<uint16_t>(vbStride);
            dst.vb2_stride = vb2Stride;
            dst.pos_offset = attrPosOff;
            dst.normal_offset = attrNrmOff;
            dst.tangent_offset = attrTanOff;
            dst.uv0_offset = attrUv0Off;
            dst.uv1_offset = attrUv1Off;
            dst.tan1_offset = attrTan1Off;
            dst.normal_fmt = attrNrmFmt;
            dst.uv_fmt = attrUvFmt;
            dst.lod_level = static_cast<uint8_t>(entryLod);
            dst.is_u32_index = (fmt == 0x2au) ? 1u : 0u;
            dst.cull_mode = static_cast<uint8_t>(cull);
            const bool isAlphaCutoutMat = ((matFlags & 4u) != 0u) || (info8c != 0u);
            dst.is_alpha_test = (isCutoutGbufOnly || (isRtOnlySubmesh && isAlphaCutoutMat)) ? 1u : 0u;
            dst.is_shadow_caster = noShadow ? 0u : 1u;
            dst.has_custom_world = useCustomWorld ? 1u : 0u;
            const bool useLod2Ovr = (entryLod >= 2u && ovrLod2 != ovrLod01);
            if (useLod2Ovr && !lod2MatReady) {
                bool lod2Ph = false;
                uint64_t lod2PhVa = 0ULL;
                bool lod2UvMismatchL0 = false;
                bool lod2UvMismatchL1 = false;
                bool lod2HasEmissiveTex = false;
                extractMaterialTexturesFromResolvedMat(mat, ovrLod2, matTexAddrs2, matTexSrgbMask2,
                                                       matTexPresentMask2, matUvScale01_2,
                                                       matUvScale23_2, matSamplerWrapPack2,
                                                       localTexDiag, lod2Ph, lod2PhVa,
                                                       lod2UvMismatchL0, lod2UvMismatchL1,
                                                       lod2HasEmissiveTex);
                classifyFlverGbufMaterial(
                    mat, flverMat, matFlags, info8c, numVbs, hasNormal, hasTangent, hasUv0,
                    attrsValidFor1L, attrsValidFor2LAlb, attrsValidFor2LFull, attrUv1Off,
                    lod2UvMismatchL0, lod2UvMismatchL1, matTexAddrs2, matTexSrgbMask2,
                    matTexPresentMask2, matSamplerWrapPack2, matUvScale01_2, matUvScale23_2,
                    lod2HasEmissiveTex, gbufBucket2, gbufFbReason2, matFlagsExtra2, matKeyHash2,
                    matCbReg0_2, matCbReg1_2, matExtraParams2, matAlphaRef2);
                if (isRtOnlySubmesh) {
                    gbufBucket2 = 0u;
                } else if (lod2Ph && gbufBucket2 >= 1u && gbufBucket2 <= 4u && !outHasPlaceholderTex) {
                    outHasPlaceholderTex = true;
                    outPlaceholderSubIdx = static_cast<uint16_t>(m);
                    outPlaceholderTexVa = lod2PhVa;
                    outPlaceholderUsesLod2 = true;
                }
                lod2MatReady = true;
            }
            dst.color_offset = attrColOff;
            dst.pso_bucket_id = isRtOnlySubmesh ? 0u : (useLod2Ovr ? gbufBucket2 : gbufBucket);
            dst.gbuf_fallback_reason = useLod2Ovr ? gbufFbReason2 : gbufFbReason;
            dst.mat_flags_extra = useLod2Ovr ? matFlagsExtra2 : matFlagsExtra;
            dst.mat_key_hash = useLod2Ovr ? matKeyHash2 : matKeyHash;
            if (useCustomWorld && customMat != nullptr) {
                std::memcpy(dst.custom_world_row0, customMat + 0, 16u);
                std::memcpy(dst.custom_world_row1, customMat + 4, 16u);
                std::memcpy(dst.custom_world_row2, customMat + 8, 16u);
            }
            std::memcpy(dst.mat_cb_reg0, useLod2Ovr ? matCbReg0_2 : matCbReg0, 16u);
            std::memcpy(dst.mat_cb_reg1, useLod2Ovr ? matCbReg1_2 : matCbReg1, 16u);
            std::memcpy(dst.mat_uv_scale01, useLod2Ovr ? matUvScale01_2 : matUvScale01, 16u);
            std::memcpy(dst.mat_uv_scale23, useLod2Ovr ? matUvScale23_2 : matUvScale23, 16u);
            std::memcpy(dst.mat_extra_params, useLod2Ovr ? matExtraParams2 : matExtraParams, 16u);
            dst.mat_alpha_ref = useLod2Ovr ? matAlphaRef2 : matAlphaRef;
            std::memcpy(dst.tex_guest_addrs, useLod2Ovr ? matTexAddrs2 : matTexAddrs,
                        sizeof(matTexAddrs));
            dst.tex_srgb_mask = useLod2Ovr ? matTexSrgbMask2 : matTexSrgbMask;
            dst.tex_present_mask = useLod2Ovr ? matTexPresentMask2 : matTexPresentMask;
            dst.tex_sampler_wrap_pack = useLod2Ovr ? matSamplerWrapPack2 : matSamplerWrapPack;
            if (static_cast<size_t>(m) < subAabbCount) {
                const auto* ab = reinterpret_cast<const float*>(subAabbBegin + static_cast<size_t>(m) * 24u);
                dst.local_aabb_min[0] = ab[0]; dst.local_aabb_min[1] = ab[1]; dst.local_aabb_min[2] = ab[2];
                dst.local_aabb_max[0] = ab[3]; dst.local_aabb_max[1] = ab[4]; dst.local_aabb_max[2] = ab[5];
            }
            subOk = true;
        }
        if (subUnsupported) {
            outSubCount = prevSubCount;
            outShadowOpaqueCount = prevShadowCount;
            if (!isRtOnlySubmesh) {
                ++outGbufFallbackCount;
                if (!noShadow) {
                    ++outFallbackCount;
                    if (subCullFail) {
                        ++outFails.cull;
                    } else {
                        ++outFails.other;
                    }
                }
            }
        } else if (!subOk) {
            if (hadCandidateIb && !isRtOnlySubmesh) {
                ++outGbufFallbackCount;
                if (!noShadow) {
                    ++outFallbackCount;
                    ++outFails.other;
                }
            }
        } else if (!isRtOnlySubmesh) {
            if (!noShadow) {
                if (m < 64) {
                    outOpaqueMeshMaskLo |= (1ULL << static_cast<uint32_t>(m));
                } else {
                    outOpaqueMeshMaskHi |= (1ULL << static_cast<uint32_t>(m - 64));
                }
            }
            const bool allLodsGbufCovered =
                (gbufBucket >= 1u && gbufBucket <= 4u) &&
                (!lod2MatReady || (gbufBucket2 >= 1u && gbufBucket2 <= 4u));
            if (allLodsGbufCovered) {
                outGbufBucketMask |= static_cast<uint8_t>(1u << gbufBucket);
                if (lod2MatReady && gbufBucket2 >= 1u && gbufBucket2 <= 4u) {
                    outGbufBucketMask |= static_cast<uint8_t>(1u << gbufBucket2);
                }
                // Wave 1 Step 3.3a: active G-Buffer MDI covers all 4 static buckets
                // `{Opaque1Layer (1), Opaque2LayerAlb (2), Opaque2LayerFull (3), AlphaCutout1L (4)}`.
                if (m < 64) {
                    outGbufSkipMaskLo |= (1ULL << static_cast<uint32_t>(m));
                } else {
                    outGbufSkipMaskHi |= (1ULL << static_cast<uint32_t>(m - 64));
                }
                ++outGbufCoveredSubCount;
            } else {
                if (forceGbufOnly) {
                    outSubCount = prevSubCount;
                    outShadowOpaqueCount = prevShadowCount;
                }
                ++outGbufFallbackCount;
            }
        }
    }
    uint32_t diagAny = 0u;
    for (int d = 0; d < 8; ++d) {
        diagAny |= localTexDiag[d];
    }
    if (diagAny != 0u) {
        gx_direct_vk::StaticMeshNoteTexExtractDiag(localTexDiag);
    }
    return true;
}

static inline bool insertMdiTableRecordLocked(uintptr_t key, uint32_t hidx,
                                              const GxMdiEntityRecord& rec,
                                              int* outInsSlot = nullptr) noexcept {
    constexpr uint32_t mask = kMdiTableSlots - 1u;
    int dupSlot = -1;
    int insSlot = -1;
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        const uint32_t idx = (hidx + probe) & mask;
        if (g_mdi_table[idx].nodePtr == key) {
            dupSlot = static_cast<int>(idx);
            break;
        }
        if (g_mdi_table[idx].nodePtr <= 1u && insSlot < 0) {
            insSlot = static_cast<int>(idx);
        }
        if (g_mdi_table[idx].nodePtr == 0u) {
            break;
        }
    }
    if (dupSlot >= 0 || insSlot < 0) {
        return false;
    }
    if (g_mdi_table[insSlot].nodePtr == 1u && g_mdi_table_tombstone_count > 0u) {
        --g_mdi_table_tombstone_count;
    }
    g_mdi_table[insSlot] = rec;
    ++g_mdi_table_live_count;
    if (rec.entitySlot < kMdiTableSlots) {
        g_mdi_eslot_to_table_idx[rec.entitySlot] = static_cast<uint16_t>(insSlot + 1u);
    }
    if (outInsSlot) {
        *outInsSlot = insSlot;
    }
    return true;
}

static GxMdiSyncResult syncStaticEntityForMdi(
    uint8_t* ent, bool isMainScene = false,
    const GxStaticCategoryMasks* preMasks = nullptr) noexcept {
    const uint32_t mdiMode = gx_direct_vk::GpuShadowMdiMode();
    const uint32_t gbufMode = gx_direct_vk::GpuGbufMdiMode();
    if ((mdiMode == 0u && gbufMode == 0u) || !isSaneGuestPtr(ent)) {
        return {};
    }
    const uintptr_t key = reinterpret_cast<uintptr_t>(ent);
    const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(ent);
    const uintptr_t dispVtbl = GX_VMA(gx_csm::kVmaVtblSprjModelDispEntity);
    const uintptr_t clusBVtbl = GX_VMA(gx_csm::kVmaVtblMapClusterB);
    const uintptr_t clusAVtbl = GX_VMA(gx_csm::kVmaVtblMapClusterA);

    uint8_t nodeKind = 0u;
    if (vtbl == dispVtbl) {
        nodeKind = 1u;
    } else if (vtbl == clusBVtbl) {
        nodeKind = 2u;
    } else if (vtbl == clusAVtbl) {
        nodeKind = 3u;
    } else {
        return {};
    }

    const uint32_t mask = kMdiTableSlots - 1u;
    const uint32_t hidx = static_cast<uint32_t>(mixPtr64(key)) & mask;

    // P1-11: Ultra-short critical section (~15 ns hash probe + snapshot copy). All read-only
    // guest inspections (`inspectDispEntityLiveState`, `queryDispEntityLod`,
    // `isDispEntityVisibleAndNoteAreaDg`, `StaticMeshIsReady`) execute completely UNLOCKED.
    lockMdiTable();
    GxMdiEntityRecord* tbl = g_mdi_table;
    int matchSlot = -1;
    int emptySlot = -1;
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        const uint32_t idx = (hidx + probe) & mask;
        if (tbl[idx].nodePtr == key) {
            matchSlot = static_cast<int>(idx);
            break;
        }
        if ((tbl[idx].nodePtr == 0u || tbl[idx].nodePtr == 1u) && emptySlot < 0) {
            emptySlot = static_cast<int>(idx);
        }
        if (tbl[idx].nodePtr == 0u) {
            break;
        }
    }
    const uint32_t curFrame = __atomic_load_n(&gx_csm::g_rt_mixed_cur_frame, __ATOMIC_RELAXED);

    if (matchSlot >= 0) {
        if (tbl[matchSlot].entityClass == 3u && tbl[matchSlot].entitySlot == 0xFFFFFFFFu) {
            unlockMdiTable();
            return {}; // Already classified as Fallback with no G-Buffer MDI submeshes
        }
        const GxMdiEntityRecord snap = tbl[matchSlot];
        unlockMdiTable();

        // Unlocked read-only guest inspection: detect runtime ModelDispMask / ModelIns visibility
        // or custom materialResolver mutations (breaking props / hidden map parts).
        uintptr_t liveOvr01 = 0u;
        uintptr_t liveOvr2 = 0u;
        if (snap.nodeKind == 1u) {
            uint64_t liveDispLo = ~0ULL;
            uint64_t liveDispHi = ~0ULL;
            uint8_t liveVisMask = 0u;
            bool liveBad = false;
            const bool liveOk = inspectDispEntityLiveState(ent, liveDispLo, liveDispHi, liveVisMask,
                                                           liveOvr01, liveOvr2, liveBad);
            if (!liveOk || liveBad || liveVisMask != snap.visibleModelMask ||
                liveDispLo != snap.dispMaskLo || liveDispHi != snap.dispMaskHi ||
                liveOvr01 != snap.texOvr01Ptr || liveOvr2 != snap.texOvr2Ptr) {
                uint32_t oldSlot = 0xFFFFFFFFu;
                uint32_t oldGen = 0u;
                bool hadPh = false;
                bool retiredMut = false;
                lockMdiTable();
                const int liveIdx = findMdiTableSlotLocked(key, hidx, matchSlot);
                if (liveIdx >= 0) {
                    auto& rec = tbl[liveIdx];
                    if (rec.entitySlot == snap.entitySlot && rec.entityGen == snap.entityGen) {
                        oldSlot = rec.entitySlot;
                        oldGen = rec.entityGen;
                        hadPh = (rec.hasPlaceholderTex != 0u);
                        if (rec.isObj == 0u && rec.entityClass == 2u) {
                            rtMixedSkipOnRetireLocked(rec.modelResPtr, rec.rtReadyPublished != 0u);
                        }
                        if (rec.inRtGbufTable != 0u) {
                            rtGbufSkipOnRetireLocked(rec.modelResPtr,
                                                     rec.rtGbufReadyPublished != 0u);
                        }
                        if (oldSlot < kMdiTableSlots) {
                            g_mdi_eslot_to_table_idx[oldSlot] = 0u;
                        }
                        tombstoneMdiTableSlotLocked(rec);
                        retiredMut = true;
                    }
                }
                unlockMdiTable();
                if (retiredMut) {
                    if (hadPh) {
                        __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, 1ULL,
                                           __ATOMIC_RELAXED);
                    }
                    if (oldSlot != 0xFFFFFFFFu && oldGen != 0u) {
                        clearEntityLeTuple(oldSlot);
                        gx_direct_vk::StaticMeshReleaseSlot(oldSlot, oldGen);
                    }
                    __atomic_store_n(&g_csm_static_hash_mismatch[2], 1u, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_csm_static_hash_mismatch[3], 1u, __ATOMIC_RELEASE);
                }
                return {};
            }
        }

        uint8_t curRawLod = 0u;
        const uint8_t curLod =
            (snap.nodeKind == 1u)
                ? queryDispEntityLod(ent, snap.lodBitmask, &curRawLod)
                : ((snap.nodeKind == 2u) ? queryMapClusterBLod(ent, snap.lodBitmask, &curRawLod) : 0u);
        const bool visible = (snap.nodeKind == 1u)
                                 ? isDispEntityVisibleAndNoteAreaDg(ent)
                                 : ((ent[gx_csm::kMapClusterBFlagsOffset] & 1u) != 0u);
        const uint32_t eslot = snap.entitySlot;
        const uint32_t egen  = snap.entityGen;
        const uint8_t ecls   = snap.entityClass;
        const uintptr_t mres = snap.modelResPtr;
        const uint64_t smLo  = snap.skipMaskLo;
        const uint64_t smHi  = snap.skipMaskHi;
        const uint8_t gbufPure = snap.gbufPureAll;
        const uint16_t gbufSubCnt = snap.gbufCoveredSubs;
        const uint8_t hasPhTex = snap.hasPlaceholderTex;
        const uint8_t recIsObj = snap.isObj;
        const uint8_t recNodeKind = snap.nodeKind;
        const uint64_t savedGbufLo = snap.gbufSkipMaskLo;
        const uint64_t savedGbufHi = snap.gbufSkipMaskHi;
        const uint64_t savedTexVaHash = snap.regTexVaHash;
        const uint64_t savedDolStateHash = snap.regDolStateHash;
        const uint32_t savedRegFrame = snap.regFrame;
        const uint8_t hasPhDol = snap.hasPlaceholderDol;
        const uint8_t savedVisModelMask = snap.visibleModelMask;
        const GxMdiLightEnvFallback savedLe{
            snap.leK0, snap.leK1, snap.leK2, snap.leK3, snap.leF0, snap.leF1, snap.hasLightEnvKey};

        const bool ready = gx_direct_vk::StaticMeshIsReady(eslot, egen);
        const uint32_t dolBurstUntil =
            __atomic_load_n(&g_mdi_dol_burst_until_frame, __ATOMIC_RELAXED);
        const bool inDolBurst =
            (dolBurstUntil != 0u && static_cast<int32_t>(dolBurstUntil - curFrame) >= 0);
        const bool candTexReprobe =
            (hasPhTex != 0u && mres != 0u &&
             static_cast<uint32_t>(curFrame - snap.lastTexReprobeFrame) >= 15u);
        const bool candTexSwapProbe =
            (!candTexReprobe && hasPhTex == 0u && visible && mres != 0u &&
             savedTexVaHash != 0ULL && (savedGbufLo | savedGbufHi) != 0ULL &&
             (((eslot ^ curFrame) & 63u) == 0u) &&
             static_cast<uint32_t>(curFrame - snap.lastTexReprobeFrame) >= 64u);
        const bool candDolFastPlaceholder =
            (hasPhDol != 0u &&
             static_cast<uint32_t>(curFrame - savedRegFrame) <= 300u &&
             static_cast<uint32_t>(curFrame - snap.lastDolReprobeFrame) >= 15u);
        const bool candDolBurst =
            (inDolBurst && (((eslot ^ curFrame) & 7u) == 0u) &&
             static_cast<uint32_t>(curFrame - snap.lastDolReprobeFrame) >= 8u);
        const bool candDolReprobe =
            (!candTexReprobe && !candTexSwapProbe && hasPhTex == 0u && visible &&
             savedDolStateHash != 0ULL && (savedGbufLo | savedGbufHi) != 0ULL &&
             (candDolFastPlaceholder || candDolBurst));
        const bool wantRtMixedTouch =
            (ready && recIsObj == 0u && ecls == 2u &&
             (snap.rtReadyPublished == 0u || snap.lastTouchFrame != curFrame));
        const bool wantRtGbufTouch =
            (ready && snap.inRtGbufTable != 0u && hasPhTex == 0u &&
             (snap.rtGbufReadyPublished == 0u || snap.lastTouchFrame != curFrame));
        const bool stateChanged =
            (snap.lastLod != curLod || snap.lastRawLod != curRawLod ||
             snap.lastActive != (visible ? 1u : 0u));
        const bool needMutationLock =
            (!ready && snap.everReady != 0u) || (ready && snap.everReady == 0u) || stateChanged ||
            candTexReprobe || candTexSwapProbe || candDolReprobe || wantRtMixedTouch ||
            wantRtGbufTouch;

        bool gbufReadyGraced =
            ready && snap.everReady != 0u &&
            (static_cast<uint32_t>(curFrame - snap.readySinceFrame) >= 1u);
        bool needTexReprobe = false;
        bool needTexSwapProbe = false;
        bool needDolReprobe = false;
        uint16_t reprobeSubIdx = snap.placeholderSubIdx;
        uint64_t reprobePhVa = snap.placeholderTexVa;
        bool commitStateChanged = stateChanged;

        if (needMutationLock) {
            bool retiredOnUnready = false;
            bool hadPh = false;
            lockMdiTable();
            const int liveIdx = findMdiTableSlotLocked(key, hidx, matchSlot);
            if (liveIdx >= 0) {
                auto& rec = tbl[liveIdx];
                if (rec.entitySlot == eslot && rec.entityGen == egen) {
                    if (candTexReprobe && rec.hasPlaceholderTex != 0u &&
                        static_cast<uint32_t>(curFrame - rec.lastTexReprobeFrame) >= 15u) {
                        rec.lastTexReprobeFrame = curFrame;
                        needTexReprobe = true;
                        reprobeSubIdx = rec.placeholderSubIdx;
                        reprobePhVa = rec.placeholderTexVa;
                    } else if (candTexSwapProbe && rec.hasPlaceholderTex == 0u &&
                               static_cast<uint32_t>(curFrame - rec.lastTexReprobeFrame) >= 64u) {
                        rec.lastTexReprobeFrame = curFrame;
                        rec.lastDolReprobeFrame = curFrame;
                        needTexSwapProbe = true;
                    } else if (candDolReprobe && rec.hasPlaceholderTex == 0u &&
                               rec.regDolStateHash != 0ULL) {
                        const bool liveFastPh =
                            (rec.hasPlaceholderDol != 0u &&
                             static_cast<uint32_t>(curFrame - rec.regFrame) <= 300u &&
                             static_cast<uint32_t>(curFrame - rec.lastDolReprobeFrame) >= 15u);
                        const bool liveBurst =
                            (inDolBurst &&
                             static_cast<uint32_t>(curFrame - rec.lastDolReprobeFrame) >= 8u);
                        if (liveFastPh || liveBurst) {
                            rec.lastDolReprobeFrame = curFrame;
                            needDolReprobe = true;
                        }
                    }
                    if (ready) {
                        if (rec.everReady == 0u) {
                            rec.everReady = 1u;
                            rec.readySinceFrame = curFrame;
                        }
                        const bool graced =
                            (static_cast<uint32_t>(curFrame - rec.readySinceFrame) >= 1u);
                        gbufReadyGraced = graced;
                        bool touchedAny = false;
                        if (rec.isObj == 0u && ecls == 2u) {
                            if (rec.rtReadyPublished == 0u) {
                                if (graced) {
                                    rec.rtReadyPublished = 1u;
                                    rtMixedSkipOnReadyLocked(mres, curFrame);
                                    touchedAny = true;
                                }
                            } else if (rec.lastTouchFrame != curFrame) {
                                rtMixedSkipTouchFrameLocked(mres, curFrame);
                                touchedAny = true;
                            }
                        }
                        if (rec.inRtGbufTable != 0u && hasPhTex == 0u) {
                            if (rec.rtGbufReadyPublished == 0u) {
                                if (graced) {
                                    rec.rtGbufReadyPublished = 1u;
                                    rtGbufSkipOnReadyLocked(mres, curFrame);
                                    touchedAny = true;
                                }
                            } else if (rec.lastTouchFrame != curFrame) {
                                rtGbufSkipTouchFrameLocked(mres, curFrame);
                                touchedAny = true;
                            }
                        }
                        if (touchedAny) {
                            rec.lastTouchFrame = curFrame;
                        }
                    } else if (rec.everReady != 0u) {
                        // Buffer retired on GPU (map unload/reload at same address): place tombstone.
                        if (rec.isObj == 0u && ecls == 2u) {
                            rtMixedSkipOnRetireLocked(mres, rec.rtReadyPublished != 0u);
                        }
                        if (rec.inRtGbufTable != 0u) {
                            rtGbufSkipOnRetireLocked(mres, rec.rtGbufReadyPublished != 0u);
                        }
                        hadPh = (rec.hasPlaceholderTex != 0u);
                        if (eslot < kMdiTableSlots) {
                            g_mdi_eslot_to_table_idx[eslot] = 0u;
                        }
                        tombstoneMdiTableSlotLocked(rec);
                        retiredOnUnready = true;
                    }
                    if (!retiredOnUnready) {
                        commitStateChanged =
                            (rec.lastLod != curLod || rec.lastRawLod != curRawLod ||
                             rec.lastActive != (visible ? 1u : 0u));
                        if (commitStateChanged) {
                            rec.lastLod = curLod;
                            rec.lastRawLod = curRawLod;
                            rec.lastActive = visible ? 1u : 0u;
                        }
                    }
                }
            }
            unlockMdiTable();
            if (retiredOnUnready) {
                if (hadPh) {
                    __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, 1ULL,
                                       __ATOMIC_RELAXED);
                }
                if (eslot != 0xFFFFFFFFu) {
                    clearEntityLeTuple(eslot);
                }
                return {};
            }
        }

        // Periodically (~every 15 frames for placeholders, or amortized 1/64 visible entities/frame
        // >= 64 frames for hi-res TPF streaming swaps) verify/retire & tombstone so the entity
        // drops back to Legacy and re-registers with fresh TPF VAs. Bindless/buffer retirements
        // are drained once per frame at Main Scene `0x3e` entry (`drainRetiredTexEntitiesOnce`),
        // avoiding a per-entity cross-DLL call on this hot path (P1-11).
        bool wantResync = false;
        bool resyncViaDol = false;
        if (needTexReprobe) {
            uintptr_t reprobeModelRes =
                (snap.placeholderModelResPtr != 0u) ? snap.placeholderModelResPtr : mres;
            void* reprobeOvr = nullptr;
            resolveEntityPlaceholderTarget(ent, recNodeKind, snap.placeholderModelIdx,
                                           snap.placeholderUsesLod2, reprobeModelRes, liveOvr01,
                                           liveOvr2, reprobeModelRes, reprobeOvr);
            wantResync = probeModelSubmeshTexturesReady(reprobeModelRes, reprobeSubIdx, reprobePhVa,
                                                        reprobeOvr);
        } else if (needTexSwapProbe) {
            const uint64_t liveHash = computeModelGbufTexVaHash(
                mres, savedGbufLo, savedGbufHi, reinterpret_cast<void*>(liveOvr01));
            wantResync = (liveHash != 0ULL && liveHash != savedTexVaHash);
            if (!wantResync && savedDolStateHash != 0ULL) {
                const uint8_t* liveD30 = resolveEntityD30Ptr(ent, recNodeKind, savedVisModelMask);
                if (liveD30 != nullptr) {
                    const uint64_t defaultTexVa =
                        getDefaultPlaceholderTexVa(getDefaultPlaceholderTexObj());
                    bool livePhDol = false;
                    const uint64_t liveDolHash =
                        computeEntityDolStateHash(liveD30, defaultTexVa, livePhDol);
                    if (liveDolHash != 0ULL && liveDolHash != savedDolStateHash) {
                        wantResync = true;
                        resyncViaDol = true;
                    }
                }
            }
        } else if (needDolReprobe) {
            const uint8_t* liveD30 = resolveEntityD30Ptr(ent, recNodeKind, savedVisModelMask);
            if (liveD30 != nullptr) {
                const uint64_t defaultTexVa =
                    getDefaultPlaceholderTexVa(getDefaultPlaceholderTexObj());
                bool livePhDol = false;
                const uint64_t liveDolHash =
                    computeEntityDolStateHash(liveD30, defaultTexVa, livePhDol);
                if (liveDolHash != 0ULL && liveDolHash != savedDolStateHash) {
                    wantResync = true;
                    resyncViaDol = true;
                }
            }
        }
        if (wantResync) {
            bool retiredForResync = false;
            bool wasPlaceholder = false;
            lockMdiTable();
            const int liveIdx = findMdiTableSlotLocked(key, hidx, matchSlot);
            if (liveIdx >= 0) {
                auto& live = tbl[liveIdx];
                if (live.entitySlot == eslot && live.entityGen == egen &&
                    (needTexReprobe ? (live.hasPlaceholderTex != 0u)
                                    : (resyncViaDol ? (live.regDolStateHash == savedDolStateHash)
                                                    : (live.regTexVaHash == savedTexVaHash)))) {
                    wasPlaceholder = (live.hasPlaceholderTex != 0u);
                    if (live.isObj == 0u && live.entityClass == 2u) {
                        rtMixedSkipOnRetireLocked(live.modelResPtr, live.rtReadyPublished != 0u);
                    }
                    if (live.inRtGbufTable != 0u) {
                        rtGbufSkipOnRetireLocked(live.modelResPtr, live.rtGbufReadyPublished != 0u);
                    }
                    if (eslot < kMdiTableSlots) {
                        g_mdi_eslot_to_table_idx[eslot] = 0u;
                    }
                    tombstoneMdiTableSlotLocked(live);
                    retiredForResync = true;
                }
            }
            unlockMdiTable();
            if (retiredForResync) {
                if (wasPlaceholder) {
                    __atomic_fetch_sub(&gx_csm::g_gbuf_placeholder_ents_active, 1ULL,
                                       __ATOMIC_RELAXED);
                }
                __atomic_fetch_add(&gx_csm::g_gbuf_placeholder_resynced, 1ULL, __ATOMIC_RELAXED);
                if (eslot != 0xFFFFFFFFu && egen != 0u) {
                    clearEntityLeTuple(eslot);
                    gx_direct_vk::StaticMeshReleaseSlot(eslot, egen);
                }
                return {};
            }
        }
        if (commitStateChanged) {
            gx_direct_vk::StaticMeshNoteLiveState(eslot, egen, visible,
                                                  packLiveLodArg(curLod, curRawLod));
        }
        if (visible && eslot < kMdiTableSlots &&
            recIsObj == 0u && hasPhTex == 0u && (savedGbufLo | savedGbufHi) != 0ULL) {
            if (isMainScene) {
                noteEntityLightEnvForMainScene(eslot, ent, recNodeKind, &savedLe);
            } else {
                uint64_t lk0 = 0ULL, lk1 = 0ULL, lk2 = 0ULL, lk3 = 0ULL;
                float lf0 = 0.0f, lf1 = 0.0f;
                if (readEntityLightEnv6Tuple(ent, recNodeKind, lk0, lk1, lk2, lk3, lf0, lf1)) {
                    storeEntityLeTuple(eslot, lk0, lk1, lk2, lk3, lf0, lf1);
                }
            }
        }
        const uint8_t gbufSkipAll =
            (gbufMode == 1u && gbufReadyGraced && visible && gbufPure != 0u && hasPhTex == 0u)
                ? 1u
                : 0u;
        if (mdiMode == 1u && ready && visible) {
            if (ecls == 1u) {
                return GxMdiSyncResult{1u, gbufSkipAll, gbufSubCnt, nullptr, 0ULL, 0ULL};
            }
            if (ecls == 2u && mres != 0u && (smLo | smHi) != 0ULL) {
                return GxMdiSyncResult{2u, gbufSkipAll, gbufSubCnt,
                                       reinterpret_cast<const void*>(mres), smLo, smHi};
            }
        }
        return GxMdiSyncResult{0u, gbufSkipAll, gbufSubCnt, nullptr, 0ULL, 0ULL};
    }
    if (emptySlot < 0) {
        unlockMdiTable();
        return {};
    }
    unlockMdiTable();

    // Cold path: extract submeshes & classify entity (PureOpaqueMdi / MixedMdi / Fallback).
    // Stage 2B: Lock-free 8-slot static `.bss` scratch pool (256 submeshes/slot, 0 B TLS,
    // 0 B stack bloat, 0 libc `calloc`/`free` imports so Windows SysV COFF64 links cleanly).
    constexpr uint32_t kMaxRegSubs = 256u;
    constexpr uint32_t kSubsPoolSlots = 8u;
    alignas(64) static gx_csm::GxStaticSubmeshRegDesc g_reg_subs_pool[kSubsPoolSlots][kMaxRegSubs];
    static uint32_t g_reg_subs_pool_mask = 0u;
    struct ScopedSubsBuf {
        gx_csm::GxStaticSubmeshRegDesc* ptr{nullptr};
        uint32_t bit{0u};
        ScopedSubsBuf() noexcept {
            for (;;) {
                uint32_t cur = __atomic_load_n(&g_reg_subs_pool_mask, __ATOMIC_RELAXED);
                const uint32_t avail = (~cur) & ((1u << kSubsPoolSlots) - 1u);
                if (avail == 0u) {
                    _mm_pause();
                    continue;
                }
                const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(avail));
                const uint32_t want = 1u << slot;
                if (__atomic_compare_exchange_n(&g_reg_subs_pool_mask, &cur, cur | want, true,
                                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                    ptr = g_reg_subs_pool[slot];
                    bit = want;
                    return;
                }
            }
        }
        ~ScopedSubsBuf() noexcept {
            if (bit != 0u) {
                __atomic_fetch_and(&g_reg_subs_pool_mask, ~bit, __ATOMIC_RELEASE);
            }
        }
    };
    ScopedSubsBuf subsBuf;
    gx_csm::GxStaticSubmeshRegDesc* const subs = subsBuf.ptr;
    gx_csm::GxStaticEntityRegHeader hdr{};
    uint32_t totalSubsOut = 0u;
    uint32_t opaqueCnt = 0u;
    uint32_t fallbackCnt = 0u;
    uint32_t windOrSkinCnt = 0u;
    uint32_t totalShadowCnt = 0u;
    uint64_t opaqueMaskLo = 0ULL;
    uint64_t opaqueMaskHi = 0ULL;
    uint64_t gbufMaskLo = 0ULL;
    uint64_t gbufMaskHi = 0ULL;
    uint8_t gbufBucketMask = 0u;
    uint32_t gbufCoveredSubCount = 0u;
    uint32_t gbufFallbackCnt = 0u;
    bool entityHasPlaceholderTex = false;
    uint16_t entityPlaceholderSubIdx = 0u;
    uint64_t entityPlaceholderTexVa = 0ULL;
    bool entityPlaceholderUsesLod2 = false;
    uintptr_t entityPlaceholderModelRes = 0u;
    uint8_t entityPlaceholderModelIdx = 0u;
    uint32_t dispModelCnt = 0u;
    uintptr_t modelResAddr = 0u;
    uint32_t lodBitmask = 1u;
    uint8_t initLod = 0u;
    uint8_t initRawLod = 0u;
    uint64_t regDispMaskLo = ~0ULL;
    uint64_t regDispMaskHi = ~0ULL;
    uintptr_t regTexOvr01 = 0u;
    uintptr_t regTexOvr2 = 0u;
    uint8_t regVisModelMask = 0u;
    const uint8_t* chosenModelIns = nullptr;
    uint64_t regDolStateHash = 0ULL;
    bool regHasPlaceholderDol = false;
    bool isObj = false;
    uint32_t fbReason = 0u; // 1=mapA, 2=wind, 3=objMix, 4=multiIns, 5=alpha, 6=noMat, 7=bone, 8=cull, 9=other
    GxExtractFailCounts failCounts{};

    if (nodeKind == 3u) {
        // MapClusterA: counted honestly in dry-run audit as Fallback until sub-item extraction is needed.
        __atomic_fetch_add(&g_mdi_map_cluster_a_seen, 1ULL, __ATOMIC_RELAXED);
        GxMdiEntityRecord fbRec{};
        fbRec.nodePtr = key;
        fbRec.dispMaskLo = ~0ULL;
        fbRec.dispMaskHi = ~0ULL;
        fbRec.entitySlot = 0xFFFFFFFFu;
        fbRec.lodBitmask = 1u;
        fbRec.entityClass = 3u;
        fbRec.nodeKind = 3u;
        lockMdiTable();
        const bool inserted = insertMdiTableRecordLocked(key, hidx, fbRec);
        unlockMdiTable();
        if (inserted) {
            gx_direct_vk::StaticMeshNoteFallback(1u, (1u << 16u));
        }
        return {};
    } else if (nodeKind == 2u) {
        // MapClusterB: single map cluster piece
        if ((ent[gx_csm::kMapClusterBFlagsOffset] & 1u) == 0u) {
            return {};
        }
        const uint8_t* pHolder = *reinterpret_cast<const uint8_t* const*>(ent + gx_csm::kMapClusterBModelHolderOffset);
        if (!isSaneGuestPtr(pHolder)) {
            return {};
        }
        const uint8_t* modelRes = *reinterpret_cast<const uint8_t* const*>(pHolder + 0x08u);
        if (!isSaneGuestPtr(modelRes)) {
            return {};
        }
        const uint64_t windH = *reinterpret_cast<const uint64_t*>(ent + gx_csm::kMapClusterBWindHandleOffset);
        const bool hasWindB = (windH != 0xFFFFFFFFFFFFFFFFULL);
        const bool windGbufOnlyB = (hasWindB && gbufMode != 0u);
        const bool windRtOnlyB = (hasWindB && !windGbufOnlyB);
        if (hasWindB) {
            // Mixed wind+solid `<Map` piece (642 map FLVERs mix grass + rigid `ColDifSpcBump`):
            // keep ShadowMDI 100% Legacy and force `gbufPureAll = false` so CPU 1 still updates
            // wind timers (`sub_2313870`) & draws Legacy grass, while rigid terrain submeshes draw
            // in G-Buffer MDI (and RT BLAS, refs #45).
            ++fallbackCnt;
            ++gbufFallbackCnt;
            ++windOrSkinCnt;
        }
        if (!extractSubmeshesFromModelRes(modelRes, nullptr, 1u, 0u, ~0ULL, ~0ULL, nullptr, nullptr,
                                          subs, kMaxRegSubs, totalSubsOut, opaqueCnt, fallbackCnt,
                                          windOrSkinCnt, totalShadowCnt, opaqueMaskLo, opaqueMaskHi,
                                          gbufMaskLo, gbufMaskHi, gbufBucketMask,
                                          gbufCoveredSubCount, gbufFallbackCnt,
                                          entityHasPlaceholderTex,
                                          entityPlaceholderSubIdx, entityPlaceholderTexVa,
                                          entityPlaceholderUsesLod2, failCounts,
                                          /*forceRtOnly=*/windRtOnlyB,
                                          /*forceGbufOnly=*/windGbufOnlyB)) {
            return {}; // GPU buffers not ready yet -> retry next frame
        }
        modelResAddr = reinterpret_cast<uintptr_t>(modelRes);
        if (entityHasPlaceholderTex) {
            entityPlaceholderModelRes = modelResAddr;
            entityPlaceholderModelIdx = 0u;
        }
        if (hasWindB && totalSubsOut == 0u) {
            GxMdiEntityRecord fbRec{};
            fbRec.nodePtr = key;
            fbRec.modelResPtr = modelResAddr;
            fbRec.dispMaskLo = ~0ULL;
            fbRec.dispMaskHi = ~0ULL;
            fbRec.entitySlot = 0xFFFFFFFFu;
            fbRec.lodBitmask = 1u;
            fbRec.entityClass = 3u;
            fbRec.nodeKind = 2u;
            lockMdiTable();
            rtMixedSkipPoisonIfPresentLocked(modelResAddr);
            rtGbufSkipPoisonIfPresentLocked(modelResAddr);
            const bool inserted = insertMdiTableRecordLocked(key, hidx, fbRec);
            unlockMdiTable();
            if (inserted) {
                gx_direct_vk::StaticMeshNoteFallback(1u, 1u | (2u << 16u));
            }
            return {};
        }
        lodBitmask = *reinterpret_cast<const uint32_t*>(modelRes + gx_csm::kModelResLodBitmaskOffset);
        initLod = queryMapClusterBLod(ent, lodBitmask, &initRawLod);
        const uint32_t matBank = (ent[gx_csm::kMapClusterBFlagsOffset] >> 4u) & 1u;
        const float* pMat = *reinterpret_cast<const float* const*>(
            ent + gx_csm::kMapClusterBMatPtrBaseOffset + static_cast<size_t>(matBank) * 24u);
        if (!isSaneGuestPtr(pMat)) {
            return {};
        }
        std::memcpy(hdr.world_row0, pMat + 0, 16u);
        std::memcpy(hdr.world_row1, pMat + 4, 16u);
        std::memcpy(hdr.world_row2, pMat + 8, 16u);
        std::memcpy(hdr.draw_group, ent + gx_csm::kMapClusterDrawGroupOffset, 32u);
        hdr.draw_mask64 = *reinterpret_cast<const uint64_t*>(ent + gx_csm::kModelDispDrawMaskOffset);
        auto* eVtbl = *reinterpret_cast<void** const*>(ent);
        const auto* aabb = reinterpret_cast<const float*>(
            reinterpret_cast<const void* (GX_SYSV_ABI *)(void*)>(eVtbl[0x28 / 8])(ent));
        if (!isSaneGuestPtr(aabb)) {
            return {};
        }
        hdr.world_aabb_min[0] = aabb[0]; hdr.world_aabb_min[1] = aabb[1]; hdr.world_aabb_min[2] = aabb[2];
        hdr.world_aabb_max[0] = aabb[4]; hdr.world_aabb_max[1] = aabb[5]; hdr.world_aabb_max[2] = aabb[6];
        hdr.entity_flags = (1u << 1) | (1u << 5); // kInstFlagMapPiece | kInstFlagMapClusterB
        if (gbufMode != 0u) {
            extractEntityGbufColdData(ent + gx_csm::kMapClusterBLightEnvObjOffset,
                                      ent + gx_csm::kMapClusterBDrawParamOffset, hdr,
                                      &regDolStateHash, &regHasPlaceholderDol);
        }
    } else {
        // SprjFD4ModelDispEntity (<Map or stationary rigid <Obj)
        if (!isDispEntityVisibleAndNoteAreaDg(ent)) {
            return {};
        }
        uint64_t mapLo = 0ULL, mapHi = 0ULL, objLo = 0ULL, objHi = 0ULL;
        if (preMasks != nullptr) {
            mapLo = preMasks->mapLo;
            mapHi = preMasks->mapHi;
            objLo = preMasks->objLo;
            objHi = preMasks->objHi;
        } else if (!resolveStaticCategoryMasks(mapLo, mapHi, objLo, objHi)) {
            return {};
        }
        uint64_t catLo = 0ULL, catHi = 0ULL;
        std::memcpy(&catLo, ent + gx_csm::kModelDispCategoryMaskOffset, 8u);
        std::memcpy(&catHi, ent + gx_csm::kModelDispCategoryMaskOffset + 8u, 8u);
        isObj = (catLo == objLo && catHi == objHi);

        const void* pHead = *reinterpret_cast<void* const*>(ent + gx_csm::kModelDispListHeadOffset);
        if (!isSaneGuestPtr(pHead)) {
            return {};
        }
        const void* pCur = *reinterpret_cast<void* const*>(pHead);
        if (!isSaneGuestPtr(pCur) || pCur == pHead) {
            return {};
        }
        const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
        const uintptr_t matArrayVtbl = GX_VMA(gx_csm::kVmaVtblModelMatArray);

        uint32_t modelCnt = 0u;
        const float* chosenMat = nullptr;
        while (isSaneGuestPtr(pCur) && pCur != pHead && modelCnt < 4u) {
            const uint32_t curIdx = modelCnt++;
            const auto* entryBytes = static_cast<const uint8_t*>(pCur);
            const auto* m = *reinterpret_cast<const uint8_t* const*>(entryBytes + 0x10u);
            pCur = *reinterpret_cast<void* const*>(entryBytes);
            if (!isSaneGuestPtr(m) || *reinterpret_cast<const uintptr_t*>(m) != modelInsVtbl) {
                ++fallbackCnt;
                ++gbufFallbackCnt;
                continue;
            }
            if (m[gx_csm::kModelInsVisibleOffset] == 0u) {
                continue;
            }
            regVisModelMask |= static_cast<uint8_t>(1u << curIdx);
            const bool hasWind =
                (*reinterpret_cast<const uint64_t*>(m + gx_csm::kModelInsWindHandleOffset) !=
                 0xFFFFFFFFFFFFFFFFULL);
            if (*reinterpret_cast<void* const*>(m + gx_csm::kModelInsClothOffset) != nullptr ||
                *reinterpret_cast<void* const*>(m + gx_csm::kModelInsExtraDeformOffset) != nullptr) {
                ++fallbackCnt;
                ++gbufFallbackCnt;
                ++windOrSkinCnt;
                continue;
            }
            const bool windGbufOnly = (hasWind && !isObj && gbufMode != 0u);
            const bool windRtOnly = (hasWind && !windGbufOnly);
            if (hasWind) {
                // Static `<Map` entity mixing grass (`GXFlver_Grass*`) with rigid `ColDifSpcBump`
                // geometry (e.g. `m002561` in Iosefka's Clinic + 641 map FLVERs): keep ShadowMDI
                // Legacy and force `gbufPureAll = false` so CPU 1 runs wind timers & Legacy grass
                // while rigid terrain submeshes join G-Buffer MDI & RT BLAS (refs #45).
                ++fallbackCnt;
                ++gbufFallbackCnt;
                ++windOrSkinCnt;
            }
            const auto* pMatArr = *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsMatArrayOffset);
            if (!isSaneGuestPtr(pMatArr) || *reinterpret_cast<const uintptr_t*>(pMatArr) != matArrayVtbl) {
                ++fallbackCnt;
                ++gbufFallbackCnt;
                continue;
            }
            const uint32_t matCount = *reinterpret_cast<const uint32_t*>(pMatArr + gx_csm::kMatArrayCountOffset);
            const auto* pMatData = *reinterpret_cast<const float* const*>(pMatArr + gx_csm::kMatArrayDataOffset);
            const uint32_t rootSlot = *reinterpret_cast<const uint32_t*>(m + gx_csm::kModelInsRootMatSlotOffset);
            if (matCount == 0u || rootSlot >= matCount || !isSaneGuestPtr(pMatData)) {
                ++fallbackCnt;
                ++gbufFallbackCnt;
                continue;
            }
            const auto* modelRes = *reinterpret_cast<const uint8_t* const*>(m + gx_csm::kModelInsModelResOffset);
            if (!isSaneGuestPtr(modelRes)) {
                continue;
            }
            uint64_t curDispLo = ~0ULL;
            uint64_t curDispHi = ~0ULL;
            readModelInsDispMask(m, curDispLo, curDispHi);
            void* curOvr01 = nullptr;
            void* curOvr2 = nullptr;
            readModelInsTexOvr(m, modelRes, curOvr01, curOvr2);
            const float* curMat = pMatData + static_cast<size_t>(rootSlot) * 12u;
            const uint32_t curLodMask =
                *reinterpret_cast<const uint32_t*>(modelRes + gx_csm::kModelResLodBitmaskOffset);
            if (chosenMat != nullptr &&
                (std::memcmp(curMat, chosenMat, 12u * sizeof(float)) != 0 ||
                 curLodMask != lodBitmask ||
                 curDispLo != regDispMaskLo || curDispHi != regDispMaskHi)) {
                // Secondary ModelIns uses a distinct transform, LOD bitmask, or ModelDispMask -> keep on fallback.
                ++fallbackCnt;
                ++gbufFallbackCnt;
                continue;
            }
            const bool hadPhBefore = entityHasPlaceholderTex;
            if (!extractSubmeshesFromModelRes(modelRes, pMatData, matCount, rootSlot,
                                              curDispLo, curDispHi, curOvr01, curOvr2, subs,
                                              kMaxRegSubs,
                                              totalSubsOut, opaqueCnt, fallbackCnt, windOrSkinCnt,
                                              totalShadowCnt, opaqueMaskLo, opaqueMaskHi,
                                              gbufMaskLo, gbufMaskHi, gbufBucketMask,
                                              gbufCoveredSubCount, gbufFallbackCnt,
                                              entityHasPlaceholderTex,
                                              entityPlaceholderSubIdx, entityPlaceholderTexVa,
                                              entityPlaceholderUsesLod2, failCounts,
                                              /*forceRtOnly=*/windRtOnly,
                                              /*forceGbufOnly=*/windGbufOnly)) {
                return {}; // GPU buffers not ready yet
            }
            if (!hadPhBefore && entityHasPlaceholderTex) {
                entityPlaceholderModelRes = reinterpret_cast<uintptr_t>(modelRes);
                entityPlaceholderModelIdx = static_cast<uint8_t>(curIdx);
            }
            if (chosenMat == nullptr) {
                chosenMat = curMat;
                chosenModelIns = m;
                modelResAddr = reinterpret_cast<uintptr_t>(modelRes);
                lodBitmask = curLodMask;
                regDispMaskLo = curDispLo;
                regDispMaskHi = curDispHi;
                regTexOvr01 = reinterpret_cast<uintptr_t>(curOvr01);
                regTexOvr2 = reinterpret_cast<uintptr_t>(curOvr2);
            }
        }
        dispModelCnt = modelCnt;
        if (pCur != pHead) {
            ++fallbackCnt;     // More than 4 ModelIns on one entity -> stay Fallback
            ++gbufFallbackCnt;
        }
        // Render-Thread MixedMdi skip is strictly `<Map`-only and 1:1 (single modelRes -> meshIdx mask).
        // Keep multi-ModelIns mixed entities and mixed `<Obj` props cleanly on legacy Fallback for
        // ShadowMDI, while allowing multi-ModelIns `<Map` entities with 0 G-Buffer fallbacks (e.g.
        // 1L + Cutout1L across 2 identical-transform ModelIns) to keep G-Buffer MDI `gbufPureAll`.
        if ((modelCnt > 1u || isObj) && fallbackCnt > 0u) {
            if (opaqueCnt > 0u) {
                fbReason = (modelCnt > 1u) ? 4u : 3u;
                fallbackCnt += opaqueCnt;
            }
            opaqueCnt = 0u;
            opaqueMaskLo = 0ULL;
            opaqueMaskHi = 0ULL;
            if (isObj || gbufFallbackCnt > 0u) {
                // Stage 2B: Keep extracted static submeshes strictly RT-only (never wipe to 0)
                // while clearing Shadow/G-Buffer MDI flags so legacy raster stays 100% unchanged!
                for (uint32_t si = 0u; si < totalSubsOut; ++si) {
                    subs[si].is_shadow_caster = 0u;
                    subs[si].pso_bucket_id = 0u;
                }
                gbufMaskLo = 0ULL;
                gbufMaskHi = 0ULL;
                gbufBucketMask = 0u;
                gbufCoveredSubCount = 0u;
            } else {
                for (uint32_t si = 0u; si < totalSubsOut; ++si) {
                    subs[si].is_shadow_caster = 0u;
                }
            }
        }
        if (chosenMat == nullptr) {
            if (fallbackCnt > 0u) {
                const uint32_t r = (windOrSkinCnt > 0u) ? 2u : 6u;
                GxMdiEntityRecord fbRec{};
                fbRec.nodePtr = key;
                fbRec.dispMaskLo = ~0ULL;
                fbRec.dispMaskHi = ~0ULL;
                fbRec.entitySlot = 0xFFFFFFFFu;
                fbRec.lodBitmask = 1u;
                fbRec.entityClass = 3u;
                fbRec.isObj = static_cast<uint8_t>(isObj ? 1u : 0u);
                fbRec.nodeKind = 1u;
                lockMdiTable();
                const bool inserted = insertMdiTableRecordLocked(key, hidx, fbRec);
                unlockMdiTable();
                if (inserted) {
                    gx_direct_vk::StaticMeshNoteFallback(
                fallbackCnt,
                (windOrSkinCnt & 0xFFFFu) | ((r & 0xFu) << 16u) |
                    ((failCounts.cutoutGbuf & 0xFFFu) << 20u));
                }
            }
            return {};
        }
        std::memcpy(hdr.world_row0, chosenMat + 0, 16u);
        std::memcpy(hdr.world_row1, chosenMat + 4, 16u);
        std::memcpy(hdr.world_row2, chosenMat + 8, 16u);
        // Always store the real 256-bit mapDrawGroup (`ent + 0x224`) so room-culling works
        // accurately in `shadow_cull.comp` (per-area masks from `*(ent+0x70)+0x08` are OR'd
        // into `vsub.cull.active_draw_group` without destroying per-entity drawGroup diversity).
        std::memcpy(hdr.draw_group, ent + gx_csm::kModelDispDrawGroupOffset, 32u);
        hdr.draw_mask64 = *reinterpret_cast<const uint64_t*>(ent + gx_csm::kModelDispDrawMaskOffset);
        const auto* aabb = reinterpret_cast<const float*>(ent + gx_csm::kModelDispAabbOffset);
        hdr.world_aabb_min[0] = aabb[0]; hdr.world_aabb_min[1] = aabb[1]; hdr.world_aabb_min[2] = aabb[2];
        hdr.world_aabb_max[0] = aabb[4]; hdr.world_aabb_max[1] = aabb[5]; hdr.world_aabb_max[2] = aabb[6];
        hdr.entity_flags = (isObj ? (1u << 2) : (1u << 1)) | (1u << 6); // MapPiece|RigidObj + DispEntity
        initLod = queryDispEntityLod(ent, lodBitmask, &initRawLod);
        if (gbufMode != 0u && chosenModelIns != nullptr) {
            extractEntityGbufColdData(chosenModelIns + gx_csm::kModelInsLightEnvObjOffset,
                                      ent + gx_csm::kModelDispDrawParamOffset, hdr,
                                      &regDolStateHash, &regHasPlaceholderDol);
        }
    }

    const uint8_t cls = (opaqueCnt == 0u) ? 3u : ((fallbackCnt == 0u) ? 1u : 2u);
    if (cls == 3u && totalSubsOut == 0u) {
        GxMdiEntityRecord fbRec{};
        fbRec.nodePtr = key;
        fbRec.modelResPtr = modelResAddr;
        fbRec.drawMask64 = hdr.draw_mask64;
        fbRec.dispMaskLo = regDispMaskLo;
        fbRec.dispMaskHi = regDispMaskHi;
        fbRec.entitySlot = 0xFFFFFFFFu;
        fbRec.lodBitmask = lodBitmask;
        fbRec.entityClass = 3u;
        fbRec.lastLod = initLod;
        fbRec.isObj = static_cast<uint8_t>(isObj ? 1u : 0u);
        fbRec.nodeKind = nodeKind;
        fbRec.visibleModelMask = regVisModelMask;
        lockMdiTable();
        if (modelResAddr != 0u) {
            rtMixedSkipPoisonIfPresentLocked(modelResAddr);
            rtGbufSkipPoisonIfPresentLocked(modelResAddr);
        }
        const bool inserted = insertMdiTableRecordLocked(key, hidx, fbRec);
        unlockMdiTable();
        if (inserted) {
            uint32_t r = fbReason;
            if (r == 0u) {
                if (failCounts.bone > 0u) {
                    r = 7u;
                } else if (windOrSkinCnt > 0u) {
                    r = 2u;
                } else if (failCounts.alpha > 0u) {
                    r = 5u;
                } else if (failCounts.cull > 0u) {
                    r = 8u;
                } else {
                    r = 9u;
                }
            }
            gx_direct_vk::StaticMeshNoteFallback(
                fallbackCnt,
                (windOrSkinCnt & 0xFFFFu) | ((r & 0xFu) << 16u) |
                    ((failCounts.cutoutGbuf & 0xFFFu) << 20u));
        }
        return {};
    }

    uint32_t egen = 0u;
    const uint32_t eslot = gx_direct_vk::StaticMeshAllocSlot(egen);
    if (eslot == 0xFFFFFFFFu || egen == 0u) {
        return {};
    }

    // Wave 1 Step 3.3a purity check (decoupled from ShadowMDI `cls == 1`):
    // 100% of entity submeshes belong strictly to active G-Buffer MDI buckets `{1L, 2LAlb, 2LFull,
    // Cutout1L}` with 0 uncovered G-Buffer/Main-Scene submeshes (`gbufFallbackCnt == 0`).
    // Static `<Map` entities mixing `1L + Cutout1L` stay `Mixed` (`cls == 2`) or `Fallback` (`cls == 3`)
    // for ShadowMDI, yet still earn early CPU 1 skip in pass `0x3e`!
    // Keep `<Obj` props, non-pure multi-ModelIns entities, and placeholder-textured entities strictly
    // on Legacy G-Buffer while leaving Tier 1 Shadow MDI intact.
    bool gbufPureAll = gx_csm::ComputeEntityGbufPureAll(
        entityHasPlaceholderTex, isObj, dispModelCnt, gbufFallbackCnt,
        gbufMaskLo, gbufMaskHi, gbufBucketMask);
    if (gbufMode == 1u &&
        (entityHasPlaceholderTex || isObj || (dispModelCnt > 1u && !gbufPureAll))) {
        for (uint32_t si = 0u; si < totalSubsOut; ++si) {
            subs[si].pso_bucket_id = 0u;
        }
        gbufPureAll = false;
        gbufMaskLo = 0ULL;
        gbufMaskHi = 0ULL;
        gbufBucketMask = 0u;
        gbufCoveredSubCount = 0u;
    }
    // Register ALL single-ModelIns static `<Map` G-Buffer MDI entities (including `gbufPureAll == 1`)
    // into `g_rt_gbuf_skip_table` as a 100% Render-Thread safety net: if any pure entity ever reaches
    // Render Thread without CPU 1 early-skip (e.g., JobListSceneVisitor / grace boundary), RT still
    // skips its `{1L, 2LAlb, 2LFull, Cutout1L}` submeshes so it can NEVER double-draw on top of MDI.
    const bool registerInRtGbufTable =
        (!entityHasPlaceholderTex && !isObj && dispModelCnt <= 1u &&
         modelResAddr != 0u && (gbufMaskLo | gbufMaskHi) != 0ULL);
    const bool registerUnreadyPlaceholderInRtGbuf =
        (entityHasPlaceholderTex && !isObj && dispModelCnt <= 1u && modelResAddr != 0u);

    if (cls == 2u) {
        hdr.entity_flags |= (1u << 3); // kInstFlagMixedEntity
    }
    if (gbufMode != 0u &&
        (regHasPlaceholderDol || hdr.entity_dol_addrs[0] == 0ULL ||
         hdr.entity_dol_addrs[1] == 0ULL)) {
        // Missing or 1x1 placeholder DOL lightmap (e.g. unbaked duplicate floor meshes on
        // grass-carrier FLVERs like `m002561`): draw strictly AFTER real-DOL meshes so `eLess`
        // depth testing preserves real baked night lighting with 0 Z-fighting (refs #45).
        hdr.entity_flags |= gx_csm::kInstFlagNoRealDol;
    }
    if (gbufPureAll) {
        hdr.entity_gbuf_flags |= gx_csm::kEntityGbufFlagPureAll;
    }
    if (registerInRtGbufTable) {
        hdr.entity_gbuf_flags |= gx_csm::kEntityGbufFlagInRtGbufTable;
    }
    hdr.node_ptr = static_cast<uint64_t>(key);
    hdr.model_res_ptr = static_cast<uint64_t>(modelResAddr);
    hdr.entity_slot = eslot;
    hdr.entity_gen = egen;
    hdr.lod_bitmask = lodBitmask;
    hdr.entity_class = cls;
    hdr.initial_lod = initLod;
    hdr.initial_raw_lod = initRawLod;
    extractEntityLodDesc(ent, nodeKind, hdr);
    hdr.fallback_submesh_count = static_cast<uint16_t>(fallbackCnt);
    hdr.total_submesh_count = static_cast<uint16_t>(totalShadowCnt);
    hdr.wind_or_skin_submeshes = static_cast<uint16_t>(windOrSkinCnt);
    hdr.cutout_gbuf_submeshes = static_cast<uint16_t>(failCounts.cutoutGbuf);
    hdr.bone_obj_fb_submeshes = static_cast<uint16_t>(failCounts.bone);
    hdr.gbuf_skip_mask_lo = gbufMaskLo;
    hdr.gbuf_skip_mask_hi = gbufMaskHi;
    hdr.gbuf_bucket_mask = gbufBucketMask;

    const uint64_t regTexVaHash =
        (gbufMode != 0u && modelResAddr != 0u && (gbufMaskLo | gbufMaskHi) != 0ULL)
            ? computeModelGbufTexVaHash(modelResAddr, gbufMaskLo, gbufMaskHi,
                                        reinterpret_cast<void*>(regTexOvr01))
            : 0ULL;
    const bool trackDolState = (gbufMode != 0u && (gbufMaskLo | gbufMaskHi) != 0ULL);

    GxMdiEntityRecord liveRec{};
    liveRec.nodePtr = key;
    liveRec.modelResPtr = modelResAddr;
    liveRec.drawMask64 = hdr.draw_mask64;
    liveRec.skipMaskLo = opaqueMaskLo;
    liveRec.skipMaskHi = opaqueMaskHi;
    liveRec.gbufSkipMaskLo = gbufMaskLo;
    liveRec.gbufSkipMaskHi = gbufMaskHi;
    liveRec.dispMaskLo = regDispMaskLo;
    liveRec.dispMaskHi = regDispMaskHi;
    liveRec.texOvr01Ptr = regTexOvr01;
    liveRec.texOvr2Ptr = regTexOvr2;
    liveRec.placeholderModelResPtr = entityPlaceholderModelRes;
    liveRec.placeholderTexVa = entityPlaceholderTexVa;
    liveRec.regTexVaHash = regTexVaHash;
    liveRec.regDolStateHash = trackDolState ? regDolStateHash : 0ULL;
    liveRec.hasLightEnvKey =
        readEntityLightEnv6Tuple(ent, nodeKind, liveRec.leK0, liveRec.leK1, liveRec.leK2,
                                 liveRec.leK3, liveRec.leF0, liveRec.leF1)
            ? 1u
            : 0u;
    liveRec.entitySlot = eslot;
    liveRec.entityGen = egen;
    liveRec.lodBitmask = lodBitmask;
    liveRec.regFrame = curFrame;
    liveRec.lastTexReprobeFrame = curFrame;
    liveRec.lastDolReprobeFrame = curFrame;
    liveRec.placeholderSubIdx = entityPlaceholderSubIdx;
    liveRec.hasPlaceholderTex = entityHasPlaceholderTex ? 1u : 0u;
    liveRec.placeholderUsesLod2 = entityPlaceholderUsesLod2 ? 1u : 0u;
    liveRec.placeholderModelIdx = entityPlaceholderModelIdx;
    liveRec.hasPlaceholderDol = (trackDolState && regHasPlaceholderDol) ? 1u : 0u;
    liveRec.entityClass = cls;
    liveRec.lastLod = initLod;
    liveRec.lastRawLod = initRawLod;
    liveRec.lastActive = 1u;
    liveRec.inRtGbufTable =
        (registerInRtGbufTable || registerUnreadyPlaceholderInRtGbuf) ? 1u : 0u;
    liveRec.gbufPureAll = gbufPureAll ? 1u : 0u;
    liveRec.gbufCoveredSubs =
        static_cast<uint8_t>((gbufCoveredSubCount < 255u) ? gbufCoveredSubCount : 255u);
    liveRec.isObj = static_cast<uint8_t>(isObj ? 1u : 0u);
    liveRec.nodeKind = nodeKind;
    liveRec.visibleModelMask = regVisModelMask;
    liveRec.gbufBucketMask = gbufBucketMask;
    lockMdiTable();
    int insSlot = -1;
    const bool stored = insertMdiTableRecordLocked(key, hidx, liveRec, &insSlot);
    bool registeredInRt = false;
    if (stored) {
        if (entityHasPlaceholderTex) {
            __atomic_fetch_add(&gx_csm::g_gbuf_placeholder_ents_active, 1ULL, __ATOMIC_RELAXED);
            __atomic_fetch_add(&gx_csm::g_gbuf_placeholder_ents_total, 1ULL, __ATOMIC_RELAXED);
        }
        if (isObj) {
            if (modelResAddr != 0u) {
                rtMixedSkipPoisonIfPresentLocked(modelResAddr);
                rtGbufSkipPoisonIfPresentLocked(modelResAddr);
            }
        } else {
            if (cls == 2u) {
                rtMixedSkipOnRegisterLocked(modelResAddr, opaqueMaskLo, opaqueMaskHi, curFrame);
            } else if (cls == 3u && modelResAddr != 0u) {
                rtMixedSkipPoisonIfPresentLocked(modelResAddr);
            }
            if (registerInRtGbufTable) {
                registeredInRt = rtGbufSkipOnRegisterLocked(
                    modelResAddr, gbufMaskLo, gbufMaskHi, curFrame,
                    /*forbidMismatchPoison=*/gbufPureAll);
                if (!registeredInRt && insSlot >= 0) {
                    g_mdi_table[insSlot].inRtGbufTable = 0u;
                }
            } else if (registerUnreadyPlaceholderInRtGbuf) {
                // Placeholder entity cleared `pso_bucket_id=0` so MDI does not draw it: register as
                // an unready owner (`total += 1`, `ready` unchanged) so RT NEVER skips `modelResAddr`
                // while this sibling waits for TPF streaming, and cleanly recovers once it resyncs.
                rtGbufSkipOnRegisterUnreadyLocked(modelResAddr, curFrame);
            } else if (!gbufPureAll && modelResAddr != 0u) {
                rtGbufSkipPoisonIfPresentLocked(modelResAddr);
            }
        }
    }
    unlockMdiTable();

    if (!stored) {
        gx_direct_vk::StaticMeshReleaseSlot(eslot, egen);
        return {};
    }
    if (registerInRtGbufTable && !registeredInRt) {
        hdr.entity_gbuf_flags &= static_cast<uint8_t>(~gx_csm::kEntityGbufFlagInRtGbufTable);
    }
    gx_direct_vk::StaticMeshRegister(&hdr, subs, totalSubsOut);
    const bool isGbufMdiEntity =
        (!isObj && !entityHasPlaceholderTex && (gbufMaskLo | gbufMaskHi) != 0ULL);
    if (isGbufMdiEntity && eslot < kMdiTableSlots && liveRec.hasLightEnvKey != 0u) {
        storeEntityLeTuple(eslot, liveRec.leK0, liveRec.leK1, liveRec.leK2, liveRec.leK3,
                           liveRec.leF0, liveRec.leF1);
    }
    if (isMainScene && isGbufMdiEntity && eslot < kMdiTableSlots) {
        const GxMdiLightEnvFallback fb{liveRec.leK0, liveRec.leK1, liveRec.leK2, liveRec.leK3,
                                       liveRec.leF0, liveRec.leF1, liveRec.hasLightEnvKey};
        noteEntityLightEnvForMainScene(eslot, ent, nodeKind, &fb);
    }
    // Freshly queued to CPU 3: keep on legacy path until `entity_ready_gen` publishes (0-frame flicker).
    return {};
}

static inline uint64_t packRigidTrackerEntry(uint64_t matHash28, uint64_t nodeTag20,
                                             uint32_t frame14, uint64_t state2) noexcept {
    return (matHash28 & 0x0FFFFFFFULL) |
           ((nodeTag20 & 0xFFFFFULL) << 28) |
           ((static_cast<uint64_t>(frame14) & 0x3FFFULL) << 48) |
           ((state2 & 0x3ULL) << 62);
}

/// Evaluates whether a rigid non-cloth `<Obj` (`SprjFD4ModelDispEntity`) has remained
/// transform-stationary across frames via a lock-free 4-state atomic FSM:
///   0=STATIONARY (cached static), 1=SETTLING (3f grace for freshly spawned debris),
///   2=MOVING (60f dynamic cooldown on transform change -> zero rebuild thrash),
///   3=PROMOTING (1f overlap: joins static signature to trigger rebuild while still drawing dynamically).
static inline CsmNodeClass trackStationaryRigidObj(const void* pNode, uint64_t matHash,
                                                   uint32_t curFrame,
                                                   uint8_t* outRejReason = nullptr) noexcept {
    const uint64_t hNode = mixPtr64(reinterpret_cast<uintptr_t>(pNode));
    const uint32_t baseSlot = static_cast<uint32_t>(hNode & 0xFFEu);
    const uint64_t nodeTag20 = ((hNode >> 20) & 0xFFFFFULL) | 1ULL;
    const uint64_t matHash28 = (matHash ^ (matHash >> 28)) & 0x0FFFFFFFULL;
    const uint32_t f14 = curFrame & 0x3FFFu;
    const uint64_t sigHash = hNode ^ mix64(matHash);

    for (int attempt = 0; attempt < 4; ++attempt) {
        int matchIdx = -1;
        int emptyIdx = -1;
        uint64_t matchVal = 0ULL;
        for (uint32_t way = 0u; way < 2u; ++way) {
            const uint32_t idx = baseSlot | way;
            const uint64_t val = __atomic_load_n(&g_csm_rigid_tracker[idx], __ATOMIC_ACQUIRE);
            if (val == 0ULL) {
                if (emptyIdx < 0) {
                    emptyIdx = static_cast<int>(idx);
                }
            } else if (((val >> 28) & 0xFFFFFULL) == nodeTag20) {
                matchIdx = static_cast<int>(idx);
                matchVal = val;
                break;
            }
        }

        if (matchIdx >= 0) {
            const uint64_t oldMat28 = matchVal & 0x0FFFFFFFULL;
            const uint32_t oldF14   = static_cast<uint32_t>((matchVal >> 48) & 0x3FFFULL);
            const uint64_t oldState = (matchVal >> 62) & 0x3ULL;

            if (oldMat28 != matHash28) {
                // Transform, AABB, or visibility changed -> switch to MOVING (60f dynamic cooldown)
                // and immediately deactivate in GPU StaticMeshRegistry (0-frame ghost prevention).
                deactivateMdiTrackedEntity(pNode);
                uint64_t expected = matchVal;
                const uint64_t nextVal = packRigidTrackerEntry(matHash28, nodeTag20, f14, 2ULL);
                if (__atomic_compare_exchange_n(&g_csm_rigid_tracker[matchIdx], &expected, nextVal,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    if (oldState == 0ULL) {
                        __atomic_store_n(&g_csm_static_hash_mismatch[2], 1u, __ATOMIC_RELEASE);
                        __atomic_store_n(&g_csm_static_hash_mismatch[3], 1u, __ATOMIC_RELEASE);
                    }
                    if (outRejReason) *outRejReason = 6u;
                    return {false, false, 0ULL};
                }
                continue;
            }

            if (oldState == 0ULL) {
                return {true, true, sigHash};
            }
            if (oldState == 3ULL) {
                if (oldF14 == f14) {
                    return {true, false, sigHash};
                }
                uint64_t expected = matchVal;
                const uint64_t nextVal = packRigidTrackerEntry(matHash28, nodeTag20, f14, 0ULL);
                if (__atomic_compare_exchange_n(&g_csm_rigid_tracker[matchIdx], &expected, nextVal,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    return {true, true, sigHash};
                }
                continue;
            }
            const uint32_t age = (f14 - oldF14) & 0x3FFFu;
            const uint32_t grace = (oldState == 1ULL) ? 3u : 60u;
            if (age >= grace) {
                uint64_t expected = matchVal;
                const uint64_t nextVal = packRigidTrackerEntry(matHash28, nodeTag20, f14, 3ULL);
                if (__atomic_compare_exchange_n(&g_csm_rigid_tracker[matchIdx], &expected, nextVal,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    return {true, false, sigHash};
                }
                continue;
            }
            if (outRejReason) *outRejReason = 6u;
            return {false, false, 0ULL};
        }

        if (emptyIdx >= 0) {
            uint64_t expected = 0ULL;
            const uint64_t nextVal = packRigidTrackerEntry(matHash28, nodeTag20, f14, 1ULL);
            if (__atomic_compare_exchange_n(&g_csm_rigid_tracker[emptyIdx], &expected, nextVal,
                                            true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (outRejReason) *outRejReason = 6u;
                return {false, false, 0ULL};
            }
            continue;
        }

        // Both associative ways occupied by other nodes: stay conservatively dynamic.
        if (outRejReason) *outRejReason = 7u;
        return {false, false, 0ULL};
    }
    if (outRejReason) *outRejReason = 7u;
    return {false, false, 0ULL};
}

/// Classifies a CSM shadow caster node into static (cached in-place in `live_csm_atlas` Q1-Q3)
/// vs dynamic (rendered every frame into `CsmDynamicAtlas`):
///   - `<Map` (`categoryMask == *g_53bef20 + 0x10`): always immutable static architecture.
///   - `<Obj` (`categoryMask == *g_53bef20 + 0x20`): static ONLY when every attached `GXModelIns`
///     (vtable 0x53a2ac0) has no Havok cloth (`+0x490 == nullptr`), no extra deform (`+0x498 == nullptr`),
///     no extra matrix (`+0x468 == nullptr`), `1..8` rigid 3x4 matrices (`+0x460` vtable 0x53a0eb0),
///     and all matrices/AABB/visibility have stayed bit-identical in `g_csm_rigid_tracker`.
///   - `<Chr` (Hunter, mobs, weapons, cloth), high-bone skeletons (corpses), moving/breaking props,
///     and unknown node classes always return dynamic (`inStaticSet = false, skipDraw = false`).
static inline CsmNodeClass classifyCsmCasterNode(
    const void* pNode, uint32_t curFrame, uint8_t* outRejReason = nullptr,
    const GxStaticCategoryMasks* preMasks = nullptr) noexcept {
    if (!isSaneGuestPtr(pNode)) {
        if (outRejReason) *outRejReason = 1u;
        return {false, false, 0ULL};
    }
    uint64_t mapLo = 0ULL, mapHi = 0ULL, objLo = 0ULL, objHi = 0ULL;
    if (preMasks != nullptr) {
        mapLo = preMasks->mapLo;
        mapHi = preMasks->mapHi;
        objLo = preMasks->objLo;
        objHi = preMasks->objHi;
    } else if (!resolveStaticCategoryMasks(mapLo, mapHi, objLo, objHi)) {
        if (outRejReason) *outRejReason = 1u;
        return {false, false, 0ULL};
    }

    const uint8_t* nodeBytes = static_cast<const uint8_t*>(pNode);
    const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(nodeBytes);
    const uintptr_t modelDispVtbl = GX_VMA(gx_csm::kVmaVtblSprjModelDispEntity);

    if (vtbl == GX_VMA(gx_csm::kVmaVtblMapClusterA) ||
        vtbl == GX_VMA(gx_csm::kVmaVtblMapClusterB)) {
        uint64_t lo = 0ULL, hi = 0ULL;
        std::memcpy(&lo, nodeBytes + gx_csm::kMapClusterCategoryMaskOffset, 8);
        std::memcpy(&hi, nodeBytes + gx_csm::kMapClusterCategoryMaskOffset + 8, 8);
        if (lo == mapLo && hi == mapHi) {
            return {true, true, mixPtr64(reinterpret_cast<uintptr_t>(pNode))};
        }
        if (outRejReason) *outRejReason = 2u;
        return {false, false, 0ULL};
    }

    if (vtbl != modelDispVtbl) {
        if (outRejReason) *outRejReason = 1u;
        return {false, false, 0ULL};
    }

    uint64_t catLo = 0ULL, catHi = 0ULL;
    std::memcpy(&catLo, nodeBytes + gx_csm::kModelDispCategoryMaskOffset, 8);
    std::memcpy(&catHi, nodeBytes + gx_csm::kModelDispCategoryMaskOffset + 8, 8);

    if (catLo == mapLo && catHi == mapHi) {
        uint64_t h = hashMem64(mixPtr64(reinterpret_cast<uintptr_t>(pNode)),
                               nodeBytes + gx_csm::kModelDispAabbOffset, 4u);
        uint64_t dm = 0ULL;
        std::memcpy(&dm, nodeBytes + gx_csm::kModelDispDrawMaskOffset, 8);
        h ^= mix64(dm);
        // Fold primary ModelIns ModelDispMask so hidden/toggled map parts invalidate staticSig immediately.
        const void* pMapHead = *reinterpret_cast<void* const*>(nodeBytes + gx_csm::kModelDispListHeadOffset);
        if (isSaneGuestPtr(pMapHead)) {
            const void* pMapFirst = *reinterpret_cast<void* const*>(pMapHead);
            if (isSaneGuestPtr(pMapFirst) && pMapFirst != pMapHead) {
                const auto* m0 = *reinterpret_cast<const uint8_t* const*>(
                    static_cast<const uint8_t*>(pMapFirst) + 0x10u);
                if (isSaneGuestPtr(m0) &&
                    *reinterpret_cast<const uintptr_t*>(m0) == GX_VMA(gx_csm::kVmaVtblModelIns)) {
                    uint64_t dLo = ~0ULL, dHi = ~0ULL;
                    readModelInsDispMask(m0, dLo, dHi);
                    h ^= mix64(dLo ^ static_cast<uint64_t>(m0[gx_csm::kModelInsVisibleOffset])) ^
                         mix64(dHi);
                }
            }
        }
        return {true, true, h};
    }

    if (catLo != objLo || catHi != objHi) {
        if (outRejReason) *outRejReason = 2u;
        return {false, false, 0ULL};
    }

    // `<Obj` candidate: inspect attached `GXModelIns` list at SprjFD4ModelDispEntity+0x88.
    const void* pHead = *reinterpret_cast<void* const*>(nodeBytes + gx_csm::kModelDispListHeadOffset);
    if (!isSaneGuestPtr(pHead)) {
        if (outRejReason) *outRejReason = 3u;
        return {false, false, 0ULL};
    }
    const void* pCur = *reinterpret_cast<void* const*>(pHead);
    if (!isSaneGuestPtr(pCur) || pCur == pHead) {
        if (outRejReason) *outRejReason = 3u;
        return {false, false, 0ULL};
    }

    const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
    const uintptr_t matArrayVtbl = GX_VMA(gx_csm::kVmaVtblModelMatArray);
    uint64_t matHash = hashMem64(0x243f6a8885a308d3ULL,
                                 nodeBytes + gx_csm::kModelDispAabbOffset, 4u);
    uint64_t dm = 0ULL;
    std::memcpy(&dm, nodeBytes + gx_csm::kModelDispDrawMaskOffset, 8);
    matHash ^= mix64(dm);

    uint32_t modelCount = 0u;
    while (pCur != pHead) {
        if (++modelCount > 4u) {
            if (outRejReason) *outRejReason = 3u;
            return {false, false, 0ULL};
        }
        const uint8_t* entryBytes = static_cast<const uint8_t*>(pCur);
        const void* pModel = *reinterpret_cast<void* const*>(entryBytes + 0x10);
        if (pModel != nullptr) {
            if (!isSaneGuestPtr(pModel)) {
                if (outRejReason) *outRejReason = 3u;
                return {false, false, 0ULL};
            }
            const uint8_t* mb = static_cast<const uint8_t*>(pModel);
            if (*reinterpret_cast<const uintptr_t*>(mb) != modelInsVtbl) {
                if (outRejReason) *outRejReason = 3u;
                return {false, false, 0ULL};
            }
            if (*reinterpret_cast<void* const*>(mb + gx_csm::kModelInsClothOffset) != nullptr ||
                *reinterpret_cast<void* const*>(mb + gx_csm::kModelInsExtraDeformOffset) != nullptr) {
                if (outRejReason) *outRejReason = 4u;
                return {false, false, 0ULL};
            }
            const void* pMatArray = *reinterpret_cast<void* const*>(mb + gx_csm::kModelInsMatArrayOffset);
            if (!isSaneGuestPtr(pMatArray)) {
                if (outRejReason) *outRejReason = 3u;
                return {false, false, 0ULL};
            }
            const uint8_t* ab = static_cast<const uint8_t*>(pMatArray);
            if (*reinterpret_cast<const uintptr_t*>(ab) != matArrayVtbl) {
                if (outRejReason) *outRejReason = 3u;
                return {false, false, 0ULL};
            }
            const uint32_t matCount = *reinterpret_cast<const uint32_t*>(ab + gx_csm::kMatArrayCountOffset);
            const void* pMatData = *reinterpret_cast<void* const*>(ab + gx_csm::kMatArrayDataOffset);
            if (matCount == 0u || matCount > gx_csm::kMaxStaticObjMatrices || !isSaneGuestPtr(pMatData)) {
                if (outRejReason) *outRejReason = 5u;
                return {false, false, 0ULL};
            }
            const uint32_t rootSlot = *reinterpret_cast<const uint32_t*>(mb + gx_csm::kModelInsRootMatSlotOffset);
            uint64_t dispLo = ~0ULL, dispHi = ~0ULL;
            readModelInsDispMask(mb, dispLo, dispHi);
            const uint64_t customMatBit = hasModelInsCustomMatResolver(mb) ? 1ULL : 0ULL;
            const uint64_t meta = (static_cast<uint64_t>(mb[gx_csm::kModelInsFlags458Offset])) |
                                  (static_cast<uint64_t>(mb[gx_csm::kModelInsVisibleOffset]) << 8) |
                                  (static_cast<uint64_t>(matCount) << 16) |
                                  (static_cast<uint64_t>(rootSlot) << 32) |
                                  (customMatBit << 63);
            matHash ^= mixPtr64(reinterpret_cast<uintptr_t>(pModel)) ^ mix64(meta) ^
                       mix64(dispLo) ^ mix64(dispHi);
            matHash = hashMem64(matHash, pMatData, static_cast<size_t>(matCount) * 6u);

            // Optional secondary matrix array (`ModelIns + 0x468`, sub_1d70c80, same GXModelMatArray layout):
            // hash all its 3x4 matrices as well so any bone/override update triggers immediate invalidation.
            const void* pExtraMat = *reinterpret_cast<void* const*>(mb + gx_csm::kModelInsExtraMatOffset);
            if (pExtraMat != nullptr) {
                if (!isSaneGuestPtr(pExtraMat)) {
                    if (outRejReason) *outRejReason = 3u;
                    return {false, false, 0ULL};
                }
                const uint8_t* eb = static_cast<const uint8_t*>(pExtraMat);
                if (*reinterpret_cast<const uintptr_t*>(eb) != matArrayVtbl) {
                    if (outRejReason) *outRejReason = 3u;
                    return {false, false, 0ULL};
                }
                const uint32_t extraCount = *reinterpret_cast<const uint32_t*>(eb + gx_csm::kMatArrayCountOffset);
                const void* pExtraData = *reinterpret_cast<void* const*>(eb + gx_csm::kMatArrayDataOffset);
                if (extraCount == 0u || extraCount > gx_csm::kMaxStaticObjMatrices || !isSaneGuestPtr(pExtraData)) {
                    if (outRejReason) *outRejReason = 5u;
                    return {false, false, 0ULL};
                }
                matHash = hashMem64(matHash ^ mix64(extraCount), pExtraData, static_cast<size_t>(extraCount) * 6u);
            }
        }
        pCur = *reinterpret_cast<void* const*>(entryBytes);
        if (!isSaneGuestPtr(pCur)) {
            if (outRejReason) *outRejReason = 3u;
            return {false, false, 0ULL};
        }
    }

    return trackStationaryRigidObj(pNode, matHash, curFrame, outRejReason);
}

static inline uint32_t csmShadowVtblSlot(uint32_t filterMode, uint32_t cascadeIdx) noexcept {
    return (filterMode - 1u) * 4u + cascadeIdx;
}

template <uint32_t FilterMode, uint32_t CascadeIdx>
static void GX_SYSV_ABI csmImmediateVisitNode(void* pVisitor, void* pNode) {
    // 1. Exact frustum test BEFORE classifyCsmCasterNode (mirrors sub_0ec6380 0x0ec638d..0x0ec63ba):
    //    rejects out-of-frustum <Obj props in ~5 ns before walking GXModelIns & hashing 3x4 matrices,
    //    and eliminates a duplicate frustum check when emitting kept dynamic nodes.
    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    const bool frustumActive =
        (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableFrustumCull)) == 0u);
    int32_t visResult = 2;
    if (frustumActive && *reinterpret_cast<const int32_t*>(visBytes + 0x24) <= 0) {
        auto* nodeVtbl = *reinterpret_cast<void** const*>(pNode);
        void* pBounds = reinterpret_cast<void* (GX_SYSV_ABI *)(void*)>(nodeVtbl[0x28 / 8])(pNode);
        void* pFrustum = *reinterpret_cast<void* const*>(visBytes + 0x18);
        auto* frVtbl = *reinterpret_cast<void** const*>(pFrustum);
        visResult = reinterpret_cast<int32_t (GX_SYSV_ABI *)(void*, void*)>(
            frVtbl[0x10 / 8])(pFrustum, pBounds);
        if (visResult == 0) {
            return;
        }
    }

    const uint32_t curFrame = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    const CsmNodeClass cls = classifyCsmCasterNode(pNode, curFrame);
    const uint32_t slot = gx_worker_pool_current_slot();
    CsmVisitAccum& acc = g_csm_worker_accum[slot];
    GxMdiSyncResult mdiRes{};

    if constexpr (FilterMode == gx_csm::kCsmFilterStaticOnly) {
        if (!cls.inStaticSet) {
            return;
        }
        acc.staticXor ^= cls.sigHash;
        acc.staticCount += 1ULL;
        if (const bool shadowMdiSkip =
                gx_direct_vk::IsShadowMdiSkipAllowed() &&
                __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u;
            shadowMdiSkip ||
            (gx_direct_vk::GpuShadowMdiMode() == 2u &&
             __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u)) {
            mdiRes = syncStaticEntityForMdi(static_cast<uint8_t*>(pNode));
            if (shadowMdiSkip && mdiRes.action == 1u) {
                return;
            }
        }
    } else if constexpr (FilterMode == gx_csm::kCsmFilterDynamicOnly) {
        if (cls.inStaticSet) {
            if ((gx_direct_vk::IsShadowMdiSkipAllowed() || gx_direct_vk::GpuShadowMdiMode() == 2u) &&
                __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u) {
                (void)syncStaticEntityForMdi(static_cast<uint8_t*>(pNode));
            }
            acc.staticXor ^= cls.sigHash;
            acc.staticCount += 1ULL;
        }
        if (cls.skipDraw) {
            acc.skipCount += 1ULL;
            return;
        }
        acc.dynCount += 1ULL;
    } else if constexpr (FilterMode == gx_csm::kCsmFilterDynamicOverlay) {
        if (cls.skipDraw) {
            return;
        }
    } else if constexpr (FilterMode == gx_csm::kCsmFilterFullMdi) {
        const bool shadowMdiSkip =
            gx_direct_vk::IsShadowMdiSkipAllowed() &&
            __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u;
        if (cls.inStaticSet &&
            (shadowMdiSkip ||
             (gx_direct_vk::GpuShadowMdiMode() == 2u &&
              __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u))) {
            mdiRes = syncStaticEntityForMdi(static_cast<uint8_t*>(pNode));
            if (shadowMdiSkip && mdiRes.action == 1u) {
                return;
            }
        }
    }

    // 2. Direct emission matching sub_0ec6380 tail (0x0ec63bc..0x0ec641d) — zero duplicate frustum test.
    auto* passCtx = *reinterpret_cast<uint8_t**>(visBytes + 0x80);
    if (frustumActive) {
        *reinterpret_cast<int32_t*>(passCtx + 0x490) = visResult;
    }
    auto* visVtbl = *reinterpret_cast<void** const*>(visBytes);
    if (reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*)>(visVtbl[0x30 / 8])(pVisitor) != 0u) {
        void* pOcc = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(pNode) + 0x68);
        if (pOcc != nullptr &&
            reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*)>(
                GX_VMA(gx_csm::kVmaFnOcclusionTest))(pOcc) == 0u) {
            return;
        }
    }
    if (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableDrawEmit)) != 0u) {
        return;
    }
    auto* nodeVtbl = *reinterpret_cast<void** const*>(pNode);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(nodeVtbl[0x10 / 8])(pNode, passCtx);
}

template <uint32_t FilterMode, uint32_t CascadeIdx>
static void* GX_SYSV_ABI csmImmediateSubClone(void* pVisitor, void* pArg1, void* pAlloc) {
    void* pChild = reinterpret_cast<void* (GX_SYSV_ABI *)(void*, void*, void*)>(
        GX_VMA(gx_csm::kVmaFnImmediateSubClone))(pVisitor, pArg1, pAlloc);
    if (pChild != nullptr) {
        constexpr uint32_t slot = (FilterMode - 1u) * 4u + CascadeIdx;
        *reinterpret_cast<const void**>(pChild) = &g_csm_shadow_vtbl[slot][0];
    }
    return pChild;
}

static bool syncStaticEntityForGbufMainPass(uint8_t* entity, uint32_t curFrame) noexcept;

// Dedicated ImmediateSceneVisitor vtable hook for Main Scene (`passId == 0x3e, viewIdx == 0`):
// ensures 100% of visible entities traversed via stock BVH/BvhTreeB/listener fallbacks still run
// through `syncStaticEntityForGbufMainPass` (`src=dir`, `needTexSwapProbe`, `rtGbufSkip` touch,
// and early CPU 1 skip for `gbufPureStep32 == 1`).
static void GX_SYSV_ABI gbufMainImmediateVisitNode(void* pVisitor, void* pNode) {
    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    const bool frustumActive =
        (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableFrustumCull)) == 0u);
    int32_t visResult = 2;
    if (frustumActive && *reinterpret_cast<const int32_t*>(visBytes + 0x24) <= 0) {
        auto* nodeVtbl = *reinterpret_cast<void** const*>(pNode);
        void* pBounds = reinterpret_cast<void* (GX_SYSV_ABI *)(void*)>(nodeVtbl[0x28 / 8])(pNode);
        void* pFrustum = *reinterpret_cast<void* const*>(visBytes + 0x18);
        auto* frVtbl = *reinterpret_cast<void** const*>(pFrustum);
        visResult = reinterpret_cast<int32_t (GX_SYSV_ABI *)(void*, void*)>(
            frVtbl[0x10 / 8])(pFrustum, pBounds);
        if (visResult == 0) {
            return;
        }
    }

    const uint32_t curFrame = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    if (syncStaticEntityForGbufMainPass(static_cast<uint8_t*>(pNode), curFrame)) {
        return;
    }

    auto* passCtx = *reinterpret_cast<uint8_t**>(visBytes + 0x80);
    if (frustumActive) {
        *reinterpret_cast<int32_t*>(passCtx + 0x490) = visResult;
    }
    auto* visVtbl = *reinterpret_cast<void** const*>(visBytes);
    if (reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*)>(visVtbl[0x30 / 8])(pVisitor) != 0u) {
        void* pOcc = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(pNode) + 0x68);
        if (pOcc != nullptr &&
            reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*)>(
                GX_VMA(gx_csm::kVmaFnOcclusionTest))(pOcc) == 0u) {
            return;
        }
    }
    if (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableDrawEmit)) != 0u) {
        return;
    }
    auto* nodeVtbl = *reinterpret_cast<void** const*>(pNode);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(nodeVtbl[0x10 / 8])(pNode, passCtx);
}

static void* GX_SYSV_ABI gbufMainImmediateSubClone(void* pVisitor, void* pArg1, void* pAlloc) {
    void* pChild = reinterpret_cast<void* (GX_SYSV_ABI *)(void*, void*, void*)>(
        GX_VMA(gx_csm::kVmaFnImmediateSubClone))(pVisitor, pArg1, pAlloc);
    if (pChild != nullptr) {
        *reinterpret_cast<const void**>(pChild) = &g_gbuf_main_immediate_vtbl[0];
    }
    return pChild;
}

static void initCsmShadowVtablesOnce() noexcept {
    if (__atomic_load_n(&g_csm_shadow_vtbl_state, __ATOMIC_ACQUIRE) == 2u) {
        return;
    }
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&g_csm_shadow_vtbl_state, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const auto* srcVtbl =
            reinterpret_cast<const uint64_t*>(GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
        for (uint32_t s = 0u; s < 16u; ++s) {
            std::memcpy(g_csm_shadow_vtbl[s], srcVtbl,
                        gx_csm::kImmediateVisitorVtblSlots * sizeof(uint64_t));
        }
        std::memcpy(g_gbuf_main_immediate_vtbl, srcVtbl,
                    gx_csm::kImmediateVisitorVtblSlots * sizeof(uint64_t));
        g_gbuf_main_immediate_vtbl[11] =
            reinterpret_cast<uintptr_t>(&gbufMainImmediateVisitNode);    // +0x58
        g_gbuf_main_immediate_vtbl[13] =
            reinterpret_cast<uintptr_t>(&gbufMainImmediateSubClone);     // +0x68
        auto patch = [&](uint32_t mode, uint32_t c, void (GX_SYSV_ABI *visitFn)(void*, void*),
                         void* (GX_SYSV_ABI *subCloneFn)(void*, void*, void*)) {
            const uint32_t s = csmShadowVtblSlot(mode, c);
            g_csm_shadow_vtbl[s][11] = reinterpret_cast<uintptr_t>(visitFn);    // +0x58
            g_csm_shadow_vtbl[s][13] = reinterpret_cast<uintptr_t>(subCloneFn); // +0x68
        };
        patch(1u, 0u, &csmImmediateVisitNode<1u, 0u>, &csmImmediateSubClone<1u, 0u>);
        patch(1u, 1u, &csmImmediateVisitNode<1u, 1u>, &csmImmediateSubClone<1u, 1u>);
        patch(1u, 2u, &csmImmediateVisitNode<1u, 2u>, &csmImmediateSubClone<1u, 2u>);
        patch(1u, 3u, &csmImmediateVisitNode<1u, 3u>, &csmImmediateSubClone<1u, 3u>);
        patch(2u, 0u, &csmImmediateVisitNode<2u, 0u>, &csmImmediateSubClone<2u, 0u>);
        patch(2u, 1u, &csmImmediateVisitNode<2u, 1u>, &csmImmediateSubClone<2u, 1u>);
        patch(2u, 2u, &csmImmediateVisitNode<2u, 2u>, &csmImmediateSubClone<2u, 2u>);
        patch(2u, 3u, &csmImmediateVisitNode<2u, 3u>, &csmImmediateSubClone<2u, 3u>);
        patch(3u, 0u, &csmImmediateVisitNode<3u, 0u>, &csmImmediateSubClone<3u, 0u>);
        patch(3u, 1u, &csmImmediateVisitNode<3u, 1u>, &csmImmediateSubClone<3u, 1u>);
        patch(3u, 2u, &csmImmediateVisitNode<3u, 2u>, &csmImmediateSubClone<3u, 2u>);
        patch(3u, 3u, &csmImmediateVisitNode<3u, 3u>, &csmImmediateSubClone<3u, 3u>);
        patch(4u, 0u, &csmImmediateVisitNode<4u, 0u>, &csmImmediateSubClone<4u, 0u>);
        patch(4u, 1u, &csmImmediateVisitNode<4u, 1u>, &csmImmediateSubClone<4u, 1u>);
        patch(4u, 2u, &csmImmediateVisitNode<4u, 2u>, &csmImmediateSubClone<4u, 2u>);
        patch(4u, 3u, &csmImmediateVisitNode<4u, 3u>, &csmImmediateSubClone<4u, 3u>);
        __atomic_store_n(&g_csm_shadow_vtbl_state, 2u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_csm_shadow_vtbl_state, __ATOMIC_ACQUIRE) != 2u) {
            _mm_pause();
        }
    }
}

static inline void commitCsmStaticSignature(uint32_t filterMode, uint32_t cascadeIdx,
                                            uint64_t staticXor, uint64_t staticCount,
                                            uint64_t skipCount, uint64_t dynCount) noexcept {
    if (cascadeIdx >= 4u) {
        return;
    }
    const uint64_t sig = (staticXor ^ (staticCount << 32)) | 1ULL;
    if (filterMode == gx_csm::kCsmFilterStaticOnly) {
        __atomic_store_n(&g_csm_built_static_sig[cascadeIdx], sig, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_csm_stat_static_built, staticCount, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_csm_stat_static_built_total, staticCount, __ATOMIC_RELAXED);
    } else if (filterMode == gx_csm::kCsmFilterDynamicOnly) {
        const uint64_t builtSig =
            __atomic_load_n(&g_csm_built_static_sig[cascadeIdx], __ATOMIC_ACQUIRE);
        if (builtSig != 0ULL && builtSig != sig) {
            __atomic_store_n(&g_csm_static_hash_mismatch[cascadeIdx], 1u, __ATOMIC_RELEASE);
        }
        __atomic_fetch_add(&g_csm_stat_static_skipped, skipCount, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_csm_stat_dyn_kept, dynCount, __ATOMIC_RELAXED);
    }
}

static void filterCsmVisitorJobList(void* pVisitor, uint32_t filterMode, uint32_t cascadeIdx) noexcept {
    if (pVisitor == nullptr || filterMode == gx_csm::kCsmFilterFull ||
        filterMode == gx_csm::kCsmFilterFullMdi) {
        return;
    }
    if (*reinterpret_cast<const uintptr_t*>(pVisitor) != GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        return;
    }
    auto* pJobList = *reinterpret_cast<gx_csm::GXSceneDrawJobList**>(
        static_cast<uint8_t*>(pVisitor) + 0xb8);
    if (pJobList == nullptr || pJobList->nodesBegin == nullptr || pJobList->nodesEnd == nullptr ||
        pJobList->visFlagsBegin == nullptr || pJobList->visFlagsEnd == nullptr) {
        return;
    }
    void** nodes = pJobList->nodesBegin;
    uint32_t* vis = pJobList->visFlagsBegin;
    const ptrdiff_t nNodes = pJobList->nodesEnd - nodes;
    const ptrdiff_t nVis = pJobList->visFlagsEnd - vis;
    if (nNodes <= 0 || nNodes != nVis) {
        commitCsmStaticSignature(filterMode, cascadeIdx, 0ULL, 0ULL, 0ULL, 0ULL);
        return;
    }

    const uint32_t curFrame = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    const bool keepStatic = (filterMode == gx_csm::kCsmFilterStaticOnly);

    size_t out = 0;
    uint64_t staticXor = 0ULL;
    uint64_t staticCount = 0ULL;
    uint64_t skipCount = 0ULL;
    uint64_t dynCount = 0ULL;
    const size_t total = static_cast<size_t>(nNodes);
    for (size_t i = 0; i < total; ++i) {
        void* node = nodes[i];
        const CsmNodeClass cls = classifyCsmCasterNode(node, curFrame);
        if (cls.inStaticSet) {
            staticXor ^= cls.sigHash;
            ++staticCount;
        }
        const bool keep = keepStatic ? cls.inStaticSet : !cls.skipDraw;
        if (!keepStatic) {
            if (cls.skipDraw) {
                ++skipCount;
            } else {
                ++dynCount;
            }
        }
        if (keep) {
            if (out != i) {
                nodes[out] = node;
                vis[out] = vis[i];
            }
            ++out;
        }
    }
    pJobList->nodesEnd = nodes + out;
    pJobList->visFlagsEnd = vis + out;
    commitCsmStaticSignature(filterMode, cascadeIdx, staticXor, staticCount, skipCount, dynCount);
}

static inline uint8_t allocBvhSplitGroup(uint32_t jobCount, uint32_t filterMode,
                                         uint32_t cascadeIdx, bool hasCsmSig) noexcept {
    if (jobCount <= 1u || jobCount > kMaxBvhSplitJobs) {
        return 0xFFu;
    }
    for (uint32_t i = 0u; i < kMaxBvhSplitGroups; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&g_bvh_split_groups[i].inUse, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            BvhSplitGroup& g = g_bvh_split_groups[i];
            g.remaining = jobCount;
            g.jobCount = jobCount;
            g.filterMode = filterMode;
            g.cascadeIdx = cascadeIdx;
            g.hasCsmSig = hasCsmSig ? 1u : 0u;
            g.staticXor = 0ULL;
            g.staticCount = 0ULL;
            g.skipCount = 0ULL;
            g.dynCount = 0ULL;
            for (uint32_t j = 0u; j < kMaxBvhSplitJobs; ++j) {
                g.instMgrs[j] = nullptr;
            }
            return static_cast<uint8_t>(i);
        }
    }
    return 0xFFu;
}

static inline void accumBvhSplitGroupCsmStats(uint8_t groupIdx, const CsmVisitAccum& local) noexcept {
    if (groupIdx >= kMaxBvhSplitGroups) {
        return;
    }
    BvhSplitGroup& g = g_bvh_split_groups[groupIdx];
    __atomic_fetch_xor(&g.staticXor, local.staticXor, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g.staticCount, local.staticCount, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g.skipCount, local.skipCount, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g.dynCount, local.dynCount, __ATOMIC_RELAXED);
}

static inline void destroyAndFreeInstancingManager(void* pInstMgr) noexcept {
    if (pInstMgr == nullptr) {
        return;
    }
    void* pHeap = *reinterpret_cast<void**>(GX_VMA(gx_csm::kVmaPtrGlobalHeap5540680));
    void* vtbl = *reinterpret_cast<void**>(pInstMgr);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*)>(
        *reinterpret_cast<void**>(vtbl))(pInstMgr);
    void* heapVtbl = *reinterpret_cast<void**>(pHeap);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(
        *reinterpret_cast<void**>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pInstMgr);
}

// Sealed from 0x22d5195..0x22d51c4 (GXPassContext ctor allocates 0x30 B InstancingManager up front
// via sub_2259b80) & 0x22d55b2..0x22d55d0 (vtbl[0] is non-deleting destructor): resets the existing
// InstancingManager in-place between Build Phase 1 (static) and Phase 3 (dynamic) so *(passCtx+0x858)
// stays non-null for Phase 3 model/character emitters (which silently skip when +0x858 == nullptr!).
static inline void resetInstancingManagerInPlace(void* pInstMgr) noexcept {
    if (pInstMgr == nullptr) {
        return;
    }
    void* vtbl = *reinterpret_cast<void**>(pInstMgr);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*)>(
        *reinterpret_cast<void**>(vtbl))(pInstMgr);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*)>(
        GX_VMA(0x2259b80ULL))(pInstMgr);
}

// Sealed InstancingManager RB-tree node (0x38 B, g_heap_5540670) & bucket vector (0x28 B, g_heap_5540688)
// verified against sub_2259b80 / sub_2259df0 / sub_225a220 / sub_225c1d0.
struct InstBucketVec {
    uint64_t header00;  // +0x00
    void**   begin;     // +0x08
    void**   end;       // +0x10
    void**   cap;       // +0x18
    void*    alloc;     // +0x20
};
static_assert(offsetof(InstBucketVec, begin) == 0x08);
static_assert(offsetof(InstBucketVec, end)   == 0x10);
static_assert(offsetof(InstBucketVec, cap)   == 0x18);
static_assert(offsetof(InstBucketVec, alloc) == 0x20);
static_assert(sizeof(InstBucketVec) == 0x28);

struct InstRbNode {
    InstRbNode*    left;    // +0x00
    InstRbNode*    parent;  // +0x08
    InstRbNode*    right;   // +0x10
    uint8_t        color;   // +0x18 (0=RED, 1=BLACK)
    uint8_t        is_nil;  // +0x19 (1=sentinel)
    uint8_t        pad1a[6];// +0x1a..+0x1f
    uint64_t       key_hi;  // +0x20 (unsigned compare)
    int16_t        key_lo;  // +0x28 (signed compare)
    uint8_t        pad2a[6];// +0x2a..+0x2f
    InstBucketVec* vec;     // +0x30
};
static_assert(offsetof(InstRbNode, is_nil) == 0x19);
static_assert(offsetof(InstRbNode, key_hi) == 0x20);
static_assert(offsetof(InstRbNode, key_lo) == 0x28);
static_assert(offsetof(InstRbNode, vec)    == 0x30);
static_assert(sizeof(InstRbNode) == 0x38);

static inline void freeGuestHeapBlock(void* pHeap, void* ptr) noexcept {
    if (pHeap != nullptr && ptr != nullptr) {
        void* vtbl = *reinterpret_cast<void**>(pHeap);
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(
            *reinterpret_cast<void**>(static_cast<uint8_t*>(vtbl) + 0x70))(pHeap, ptr);
    }
}

static inline void* allocGuestHeapBlock(void* pHeap, uint64_t bytes, uint64_t align) noexcept {
    void* vtbl = *reinterpret_cast<void**>(pHeap);
    return reinterpret_cast<void* (GX_SYSV_ABI *)(void*, uint64_t, uint64_t)>(
        *reinterpret_cast<void**>(static_cast<uint8_t*>(vtbl) + 0x58))(pHeap, bytes, align);
}

// Zero-copy node-stealing replacement for PS4 `sub_225a220` (`InstancingManager::MergeFrom`):
// steals non-colliding RB-tree nodes & bucket vectors directly into `dst` via `sub_225c1d0`
// (zero heap alloc/copy/free on global mutexed heaps 0x5540670/0x5540688), and appends
// colliding bucket vectors directly via memcpy.
static void mergeInstancingManagersZeroCopy(void* dstInst, void* srcInst) noexcept {
    auto* dstBytes = static_cast<uint8_t*>(dstInst);
    auto* srcBytes = static_cast<uint8_t*>(srcInst);
    const uint64_t srcSize = *reinterpret_cast<const uint64_t*>(srcBytes + gx_csm::kInstMgrTreeSizeOffset);
    if (srcSize == 0ULL) {
        return;
    }
    void* dstHeap = *reinterpret_cast<void**>(dstBytes + 0x20);
    void* srcHeap = *reinterpret_cast<void**>(srcBytes + 0x20);
    constexpr uint32_t kMaxStealNodes = 512u;
    if (dstHeap == nullptr || dstHeap != srcHeap || srcSize > kMaxStealNodes) {
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(
            GX_VMA(gx_csm::kVmaFnInstMgrMerge))(dstInst, srcInst);
        return;
    }

    auto* srcHead = *reinterpret_cast<InstRbNode**>(srcBytes + 0x10);
    auto* dstHead = *reinterpret_cast<InstRbNode**>(dstBytes + 0x10);

    // Flatten src RB-tree in-order before unlinking any node.
    InstRbNode* nodes[kMaxStealNodes];
    uint32_t nodeCount = 0u;
    InstRbNode* cur = srcHead->left;
    while (cur != srcHead && cur != nullptr && cur->is_nil == 0u && nodeCount < kMaxStealNodes) {
        nodes[nodeCount++] = cur;
        if (cur->right->is_nil == 0u) {
            cur = cur->right;
            while (cur->left->is_nil == 0u) {
                cur = cur->left;
            }
        } else {
            InstRbNode* p = cur->parent;
            while (p->is_nil == 0u && cur == p->right) {
                cur = p;
                p = p->parent;
            }
            cur = p;
        }
    }
    if (nodeCount != srcSize) {
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(
            GX_VMA(gx_csm::kVmaFnInstMgrMerge))(dstInst, srcInst);
        return;
    }

    // Empty src tree immediately so all stolen nodes are exclusively owned by dst or freed below.
    srcHead->left = srcHead;
    srcHead->parent = srcHead;
    srcHead->right = srcHead;
    *reinterpret_cast<uint64_t*>(srcBytes + gx_csm::kInstMgrTreeSizeOffset) = 0ULL;

    void* pVecHeap = *reinterpret_cast<void**>(GX_VMA(gx_csm::kVmaPtrGlobalHeap5540688));
    auto insertNodeFn = reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*, const void*, void*)>(
        GX_VMA(gx_csm::kVmaFnInstMgrInsertNode));

    for (uint32_t i = 0u; i < nodeCount; ++i) {
        InstRbNode* sn = nodes[i];
        const uint64_t kHi = sn->key_hi;
        const int16_t kLo = sn->key_lo;

        // Exact lower_bound lookup in dst matching sub_225a395..0x225a3fd.
        InstRbNode* x = dstHead->parent;
        InstRbNode* found = nullptr;
        while (x != nullptr && x->is_nil == 0u) {
            if (kHi < x->key_hi || (kHi == x->key_hi && kLo < x->key_lo)) {
                x = x->left;
            } else if (kHi > x->key_hi || kLo > x->key_lo) {
                x = x->right;
            } else {
                found = x;
                break;
            }
        }

        if (found == nullptr) {
            // Zero-copy steal: relink sn + sn->vec directly into dst's RB-tree!
            sn->left = dstHead;
            sn->parent = dstHead;
            sn->right = dstHead;
            sn->color = 0u;
            sn->is_nil = 0u;
            alignas(16) uint8_t outPair[32];
            insertNodeFn(outPair, dstBytes + 0x08, &sn->key_hi, sn);
            continue;
        }

        // Colliding bucket key: append sn->vec pointers into found->vec and free sn.
        InstBucketVec* srcVec = sn->vec;
        InstBucketVec* dstVec = found->vec;
        if (srcVec != nullptr) {
            if (dstVec == nullptr) {
                found->vec = srcVec;
                srcVec = nullptr;
            } else {
                const size_t nSrc =
                    (srcVec->end > srcVec->begin) ? static_cast<size_t>(srcVec->end - srcVec->begin) : 0u;
                if (nSrc > 0u) {
                    const size_t nDst =
                        (dstVec->end > dstVec->begin) ? static_cast<size_t>(dstVec->end - dstVec->begin) : 0u;
                    const size_t capDst =
                        (dstVec->cap > dstVec->begin) ? static_cast<size_t>(dstVec->cap - dstVec->begin) : 0u;
                    if (nDst == 0u && dstVec->alloc == srcVec->alloc) {
                        void** oldBegin = dstVec->begin;
                        void** oldEnd = dstVec->end;
                        void** oldCap = dstVec->cap;
                        dstVec->begin = srcVec->begin;
                        dstVec->end = srcVec->end;
                        dstVec->cap = srcVec->cap;
                        srcVec->begin = oldBegin;
                        srcVec->end = oldEnd;
                        srcVec->cap = oldCap;
                    } else if (nDst + nSrc <= capDst) {
                        std::memcpy(dstVec->end, srcVec->begin, nSrc * sizeof(void*));
                        dstVec->end += nSrc;
                    } else {
                        size_t newCap = capDst * 2u;
                        if (newCap < nDst + nSrc) {
                            newCap = nDst + nSrc;
                        }
                        auto** newBuf = static_cast<void**>(
                            allocGuestHeapBlock(dstVec->alloc, newCap * sizeof(void*), 8u));
                        if (newBuf != nullptr) {
                            if (nDst > 0u) {
                                std::memcpy(newBuf, dstVec->begin, nDst * sizeof(void*));
                            }
                            std::memcpy(newBuf + nDst, srcVec->begin, nSrc * sizeof(void*));
                            freeGuestHeapBlock(dstVec->alloc, dstVec->begin);
                            dstVec->begin = newBuf;
                            dstVec->end = newBuf + nDst + nSrc;
                            dstVec->cap = newBuf + newCap;
                        }
                    }
                }
                freeGuestHeapBlock(srcVec->alloc, srcVec->begin);
                freeGuestHeapBlock(pVecHeap, srcVec);
            }
        }
        freeGuestHeapBlock(srcHeap, sn);
    }
}

// Called on every worker in a split listener group right before EndRenderContext (sub_22d5480).
// Collects each worker's private InstancingManager ([subPassCtx+0x858]) so the final worker
// merges all smaller RB-trees into the largest one via zero-copy node stealing and flushes
// sub_225b3a0 ONCE (zero instancing fragmentation, zero redundant GXCmdQueues).
static void* finishBvhSplitGroupJob(uint8_t groupIdx, uint8_t jobSlot, void* myInstMgr) noexcept {
    if (groupIdx >= kMaxBvhSplitGroups) {
        return myInstMgr;
    }
    BvhSplitGroup& g = g_bvh_split_groups[groupIdx];
    if (jobSlot < kMaxBvhSplitJobs) {
        g.instMgrs[jobSlot] = myInstMgr;
    } else if (myInstMgr != nullptr) {
        destroyAndFreeInstancingManager(myInstMgr);
    }
    if (__atomic_sub_fetch(&g.remaining, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return nullptr;
    }

    const uint32_t count = g.jobCount;
    const bool doCsmSig = (g.hasCsmSig != 0u);
    const uint32_t mode = g.filterMode;
    const uint32_t cidx = g.cascadeIdx;
    const uint64_t sx = __atomic_load_n(&g.staticXor, __ATOMIC_RELAXED);
    const uint64_t sc = __atomic_load_n(&g.staticCount, __ATOMIC_RELAXED);
    const uint64_t sk = __atomic_load_n(&g.skipCount, __ATOMIC_RELAXED);
    const uint64_t dc = __atomic_load_n(&g.dynCount, __ATOMIC_RELAXED);
    void* localInsts[kMaxBvhSplitJobs];
    for (uint32_t i = 0u; i < count && i < kMaxBvhSplitJobs; ++i) {
        localInsts[i] = g.instMgrs[i];
        g.instMgrs[i] = nullptr;
    }
    __atomic_store_n(&g.inUse, 0u, __ATOMIC_RELEASE);

    if (doCsmSig) {
        commitCsmStaticSignature(mode, cidx, sx, sc, sk, dc);
    }

    uint32_t bestIdx = count;
    uint64_t bestSize = 0ULL;
    for (uint32_t i = 0u; i < count && i < kMaxBvhSplitJobs; ++i) {
        if (localInsts[i] != nullptr) {
            const uint64_t sz = *reinterpret_cast<const uint64_t*>(
                static_cast<const uint8_t*>(localInsts[i]) + gx_csm::kInstMgrTreeSizeOffset);
            if (bestIdx == count || sz > bestSize) {
                bestIdx = i;
                bestSize = sz;
            }
        }
    }
    if (bestIdx >= count) {
        return nullptr;
    }
    void* dstInst = localInsts[bestIdx];
    for (uint32_t i = 0u; i < count && i < kMaxBvhSplitJobs; ++i) {
        if (i == bestIdx || localInsts[i] == nullptr) {
            continue;
        }
        void* srcInst = localInsts[i];
        const uint64_t sz = *reinterpret_cast<const uint64_t*>(
            static_cast<const uint8_t*>(srcInst) + gx_csm::kInstMgrTreeSizeOffset);
        if (sz > 0ULL) {
            mergeInstancingManagersZeroCopy(dstInst, srcInst);
        }
        destroyAndFreeInstancingManager(srcInst);
    }
    if (bestSize == 0ULL) {
        destroyAndFreeInstancingManager(dstInst);
        return nullptr;
    }
    return dstInst;
}

// ============================================================================
// Native Parallel BVH Subtree & FlatListener Range Splitting (0x2295500/0x22956b0)
// Eliminates the PS4 single-threaded BVH straggler (`MainSpin oth = 0.80 ms`)
// in prop-dense interiors (Iosefka's Clinic, Lecture Building) and outdoor vistas
// by expanding the top 1..12 BVH levels on MOMainThread (read-only frustum/mask
// pruning) and distributing visible subtrees across GXWorker:0..5.
// ============================================================================

enum DeferredJobKind : uint8_t {
    kJobKindFullListener = 0u,
    kJobKindBvhBatch     = 1u,
    kJobKindFlatRange    = 2u,
    kJobKindBvhLeafRange = 3u,
};

struct DeferredListenerJob {
    uint64_t vtbl;                                  // +0x00: GX_VMA(0x5361010ULL)
    void*    pTarget;                               // +0x08: listener (kind 0 / 2)
    void*    pClonedCtx;                            // +0x10: cloned ImmediateSceneVisitor
    uint32_t csmFilterMode;                         // +0x18
    uint32_t csmCascadeIdx;                         // +0x1c
    uint8_t  jobKind;                               // +0x20: DeferredJobKind
    uint8_t  splitGroupIdx;                         // +0x21: 0xFF or 0..31
    uint8_t  subtreeCount;                          // +0x22: for kJobKindBvhBatch
    uint8_t  leafHostCount;                         // +0x23: for kJobKindBvhBatch
    uint32_t rangeStart;                            // +0x24: for kJobKindFlatRange / LeafRange
    uint32_t rangeEnd;                              // +0x28: for kJobKindFlatRange / LeafRange
    uint8_t  splitJobSlot;                          // +0x2c: 0..7 slot in BvhSplitGroup
    uint8_t  pad2d[3];                              // +0x2d..+0x2f
    void*    pExtraTarget;                          // +0x30: SceneBvhListener+0x50
    void*    subtrees[kMaxBvhSubtreesPerJob];       // +0x38..+0x67
    void*    leafHosts[kMaxBvhLeafHostsPerJob];     // +0x68..+0x97
};

static inline bool bvhNodePassesReadOnlyFilters(const uint8_t* node, uint64_t visMask,
                                                bool occEnabled, const uint8_t* visBytes) noexcept {
    if (node == nullptr) {
        return false;
    }
    if (node[gx_csm::kBvhHasChildrenOffset] == 0u &&
        *reinterpret_cast<void* const*>(node + gx_csm::kBvhLeavesEndOffset) ==
            *reinterpret_cast<void* const*>(node + gx_csm::kBvhLeavesBeginOffset)) {
        return false;
    }
    if ((*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhSubtreeMaskOffset) &
         static_cast<uint32_t>(visMask)) == 0u) {
        return false;
    }
    if ((*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhSubtreeMaskOffset + 4u) &
         static_cast<uint32_t>(visMask >> 32)) == 0u) {
        return false;
    }
    if (occEnabled) {
        const uint8_t* occ = *reinterpret_cast<const uint8_t* const*>(node + gx_csm::kBvhOccOffset);
        if (occ != nullptr) {
            const int32_t occFrame = *reinterpret_cast<const int32_t*>(occ + 0x4c);
            const uint8_t* mgr = *reinterpret_cast<const uint8_t* const*>(occ + 0x18);
            if (occFrame <= *reinterpret_cast<const int32_t*>(mgr + 0x178) &&
                *reinterpret_cast<const int32_t*>(occ + 0x88) < 3) {
                return false;
            }
        }
    }
    if (*reinterpret_cast<const int32_t*>(visBytes + 0x24) <= 0) {
        void* pFrustum = *reinterpret_cast<void* const*>(visBytes + 0x18);
        if (pFrustum != nullptr) {
            auto* frVtbl = *reinterpret_cast<void** const*>(pFrustum);
            const int32_t vis = reinterpret_cast<int32_t (GX_SYSV_ABI *)(void*, const void*)>(
                frVtbl[0x10 / 8])(pFrustum, node + gx_csm::kBvhSubtreeAabbOffset);
            if (vis == 0) {
                return false;
            }
        }
    }
    return true;
}

// Visits a slice `[rangeStart .. rangeEnd)` of a BvhTreeA / BvhTreeB node's own leaves
// `[+0x28 .. +0x30)` (mirrors 0x227e3a7..0x227e445).
static inline bool isLocalShadowSolidCasterEntity(const uint8_t* entity,
                                                  const float lightPos[3],
                                                  float cullScaleSq) noexcept {
    // 1. Entities carrying vanilla VSM local-shadow bit 2 (0x4) always pass unchanged.
    const uint64_t entMask = *reinterpret_cast<const uint64_t*>(entity + 0x20);
    if ((entMask & 0x4ULL) != 0ULL) {
        return true;
    }
    const uintptr_t ev = *reinterpret_cast<const uintptr_t*>(entity);
    // 2. Wind-animated foliage (flowers, grass beds, bushes) MUST NEVER enter expanded local
    //    shadow passes (bit 0 or bit 1):
    //    - MapClusterB::vtbl[+0x90] (0x01d24a17, handle at +0x628 != -1) and GXModelIns::emitFn
    //      (0x01d6fdc2, handle at +0x4a0 != -1) unconditionally call sub_02313870 on every pass,
    //      advancing per-cluster wind timers [r14+0x610/0x620] by dt_half once per cubemap face
    //      (~18x foliage speedup in Hunter's Dream!), breaking VsmShadowMemo on stationary lights
    //      every frame, and burning massive alpha-cutout overdraw across 18-24 cubemap faces.
    if (ev == GX_VMA(gx_csm::kVmaVtblMapClusterB)) {
        if (*reinterpret_cast<const uint64_t*>(entity + gx_csm::kMapClusterBWindHandleOffset) !=
            0xffffffffffffffffULL) {
            return false;
        }
        return true;
    }
    if (ev == GX_VMA(gx_csm::kVmaVtblMapClusterA)) {
        return true;
    }
    if (ev == GX_VMA(gx_csm::kVmaVtblSprjModelDispEntity)) {
        const void* pHead =
            *reinterpret_cast<void* const*>(entity + gx_csm::kModelDispListHeadOffset);
        if (isSaneGuestPtr(pHead)) {
            const void* pCur = *reinterpret_cast<void* const*>(pHead);
            const uintptr_t modelInsVtbl = GX_VMA(gx_csm::kVmaVtblModelIns);
            uint32_t steps = 0u;
            while (isSaneGuestPtr(pCur) && pCur != pHead && ++steps <= 16u) {
                const auto* entryBytes = static_cast<const uint8_t*>(pCur);
                const void* pModel = *reinterpret_cast<void* const*>(entryBytes + 0x10);
                if (isSaneGuestPtr(pModel)) {
                    const auto* mb = static_cast<const uint8_t*>(pModel);
                    if (*reinterpret_cast<const uintptr_t*>(mb) == modelInsVtbl &&
                        *reinterpret_cast<const uint64_t*>(
                            mb + gx_csm::kModelInsWindHandleOffset) != 0xffffffffffffffffULL) {
                        return false;
                    }
                }
                pCur = *reinterpret_cast<void* const*>(entryBytes);
            }
        }
        // Resolution-aware sub-texel angular prop culling for local shadow cubemaps:
        // - Large architecture/furniture/statues (diam >= 1.6 m) NEVER cull.
        // - On 512px hero cubemaps (cullScaleSq >= 60000, Torch + closest room lamp):
        //   keep ALL bit-1 props within 3.5 m or >= 0.8 m diam (crisp bottles, hats, urns,
        //   candlesticks), culling only tiny distant (< 3.5 texel) specks; bit-0-only decorative
        //   props keep existing < 3.5 texel cull beyond 1.2 m (diam < 1.2 m).
        // - On 256px secondary cubemaps (cullScaleSq < 60000): keep ALL props >= 1.6 m diam or
        //   within 2.0 m of that lamp, culling distant small clutter projecting to < 6.0 texels.
        if (cullScaleSq > 0.0f) {
            const float* mn = reinterpret_cast<const float*>(entity + gx_csm::kModelDispAabbOffset);
            const float* mx =
                reinterpret_cast<const float*>(entity + gx_csm::kModelDispAabbOffset + 0x10u);
            const float ex = mx[0] - mn[0];
            const float ey = mx[1] - mn[1];
            const float ez = mx[2] - mn[2];
            const float diamSq = ex * ex + ey * ey + ez * ez;
            const bool isHero512 = (cullScaleSq >= 60000.0f);
            const bool isCsmBit1 = ((entMask & 0x2ULL) != 0ULL);
            const float maxCullDiamSq = isHero512 ? (isCsmBit1 ? 0.64f : 1.44f) : 2.56f;
            if (diamSq > 0.0f && diamSq < maxCullDiamSq) {
                const float cx = 0.5f * (mn[0] + mx[0]) - lightPos[0];
                const float cy = 0.5f * (mn[1] + mx[1]) - lightPos[1];
                const float cz = 0.5f * (mn[2] + mx[2]) - lightPos[2];
                const float distSq = cx * cx + cy * cy + cz * cz;
                const float minCullDistSq = isHero512 ? (isCsmBit1 ? 12.25f : 1.44f) : 4.00f;
                const float texelThreshSq = isHero512 ? 12.25f : 36.0f;
                if (distSq > minCullDistSq && (diamSq * cullScaleSq) < (texelThreshSq * distSq)) {
                    return false;
                }
            }
        }
        return true;
    }
    // Non-mesh entities: only allow if they carry vanilla CSM bit 1 (0x2); reject bit-0-only
    // decals, VFX proxies, fog volumes, and sky planes.
    return (entMask & 0x2ULL) != 0ULL;
}

static inline const uint8_t* resolveLocalShadowFaceEntry(uint32_t viewIdx, uint32_t passId) noexcept {
    const uint32_t faceIdx = gx_csm::LocalShadowFaceIndex(viewIdx, passId);
    if (faceIdx >= gx_csm::kMaxLocalShadowFaces) {
        return nullptr;
    }
    const auto* ppSceneMgr = reinterpret_cast<uint8_t* const*>(GX_VMA(0x5540dd8ULL));
    if (ppSceneMgr == nullptr) {
        return nullptr;
    }
    const uint8_t* pSceneMgr = *ppSceneMgr;
    if (!isSaneGuestPtr(pSceneMgr)) {
        return nullptr;
    }
    const uint8_t* pLightQueue = *reinterpret_cast<uint8_t* const*>(pSceneMgr + 0x5878);
    if (!isSaneGuestPtr(pLightQueue)) {
        return nullptr;
    }
    const uint8_t* entriesBegin = *reinterpret_cast<uint8_t* const*>(pLightQueue + 0x168);
    const uint8_t* entriesEnd   = *reinterpret_cast<uint8_t* const*>(pLightQueue + 0x170);
    if (!isSaneGuestPtr(entriesBegin) || entriesEnd <= entriesBegin) {
        return nullptr;
    }
    const size_t byteOff = static_cast<size_t>(faceIdx) * 0x680ULL;
    const uint8_t* entry = entriesBegin + byteOff;
    if (entry + 0x680ULL > entriesEnd) {
        return nullptr;
    }
    return entry;
}

struct LocalShadowPassFilter {
    bool filterLocalBit0 = false;
    bool skipLanternCarrier = false;
    bool isPlayerLantern = false;
    bool hasCarrierPos = false;
    bool hasTsInfo = false;
    bool catMasksReady = false;
    float lightPos[3] = {0.0f, 0.0f, 0.0f};
    float carrierPos[3] = {0.0f, 0.0f, 0.0f};
    float cullScaleSq = 0.0f;
    uint64_t carrierDispEntity = 0ULL;
    uint64_t mapLo = 0ULL;
    uint64_t mapHi = 0ULL;
    uint64_t objLo = 0ULL;
    uint64_t objHi = 0ULL;
    gx_direct_vk::LocalShadowTimeSliceInfo tsInfo{};

    [[nodiscard]] inline bool active() const noexcept {
        return filterLocalBit0 || skipLanternCarrier;
    }
};

static inline void initLocalShadowPassFilter(const uint8_t* visBytes, uint64_t visMask,
                                             LocalShadowPassFilter& out) noexcept {
    out = {};
    if (visBytes == nullptr) {
        return;
    }
    const uint8_t* passCtx = *reinterpret_cast<const uint8_t* const*>(visBytes + 0x80);
    if (passCtx == nullptr) {
        return;
    }
    const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(passCtx + 0x110);
    const uint32_t passId  = *reinterpret_cast<const uint32_t*>(passCtx + 0x114);
    if (!gx_csm::IsLocalShadowViewPass(viewIdx, passId)) {
        return;
    }
    out.filterLocalBit0 = ((visMask & 0x3ULL) != 0ULL);
    // Sealed from sub_22b5b10 (0x22b5b52..0x22b5b6e): passCtx+0x3f8 holds the MAIN camera;
    // the actual per-face local shadow camera (0x680 B) is at pLightQueue+0x168 + faceIdx*0x680
    // where faceIdx = LocalShadowFaceIndex(viewIdx, passId) in [0..143].
    bool hasCubemapFacePos = false;
    const uint8_t* pFaceCam = resolveLocalShadowFaceEntry(viewIdx, passId);
    if (pFaceCam != nullptr) {
        const uint32_t faceType = *reinterpret_cast<const uint32_t*>(pFaceCam + 0x378);
        const uint32_t vpW = *reinterpret_cast<const uint32_t*>(pFaceCam + 0x5c);
        const uint32_t vpH = *reinterpret_cast<const uint32_t*>(pFaceCam + 0x60);
        if (vpW >= 64u && vpW <= 2048u && vpW == vpH) {
            out.lightPos[0] = *reinterpret_cast<const float*>(pFaceCam + 0x30);
            out.lightPos[1] = *reinterpret_cast<const float*>(pFaceCam + 0x34);
            out.lightPos[2] = *reinterpret_cast<const float*>(pFaceCam + 0x38);
            const float halfW = static_cast<float>(vpW) * 0.5f;
            out.cullScaleSq = halfW * halfW;
            hasCubemapFacePos = (faceType != 6u);
        }
    }
    gx_direct_vk::GetLocalShadowTimeSliceInfo(out.tsInfo);
    out.hasTsInfo = true;
    if (hasCubemapFacePos) {
        if (gx_csm::IsHandLanternShadowFace(out.tsInfo.flags, out.lightPos,
                                            out.tsInfo.player_lantern_pos)) {
            out.skipLanternCarrier = true;
            out.isPlayerLantern = true;
            out.hasCarrierPos = (out.tsInfo.flags & gx_csm::kLocalShadowFlagHasPlayerPos) != 0u;
            out.carrierPos[0] = out.tsInfo.player_pos[0];
            out.carrierPos[1] = out.tsInfo.player_pos[1];
            out.carrierPos[2] = out.tsInfo.player_pos[2];
            out.carrierDispEntity = out.tsInfo.player_disp_entity;
        } else {
            const uint32_t npcCnt =
                (out.tsInfo.npc_lantern_count <= gx_direct_vk::kMaxNpcLanternCarriers)
                    ? out.tsInfo.npc_lantern_count
                    : gx_direct_vk::kMaxNpcLanternCarriers;
            for (uint32_t ni = 0u; ni < npcCnt; ++ni) {
                const auto& nc = out.tsInfo.npc_lanterns[ni];
                if (gx_csm::IsPointNearHandLanternPos(out.lightPos, nc.lantern_pos)) {
                    out.skipLanternCarrier = true;
                    out.hasCarrierPos = true;
                    out.carrierPos[0] = nc.chr_pos[0];
                    out.carrierPos[1] = nc.chr_pos[1];
                    out.carrierPos[2] = nc.chr_pos[2];
                    out.carrierDispEntity = nc.disp_entity;
                    break;
                }
            }
        }
        if (out.skipLanternCarrier) {
            out.catMasksReady = resolveStaticCategoryMasks(out.mapLo, out.mapHi, out.objLo, out.objHi);
        }
    }
}

static inline bool isCarrierSelfCasterForHandLantern(
    const uint8_t* entity, const LocalShadowPassFilter& filter) noexcept {
    if (!filter.skipLanternCarrier || entity == nullptr) {
        return false;
    }
    // 1. Only filter SprjFD4ModelDispEntity (never MapClusterA / MapClusterB).
    const uintptr_t ev = *reinterpret_cast<const uintptr_t*>(entity);
    if (ev != GX_VMA(gx_csm::kVmaVtblSprjModelDispEntity)) {
        return false;
    }
    const uint64_t entAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entity));
    // 2. Exact pointer match against this lantern carrier's root SprjFD4ModelDispEntity*
    //    AND (for the local player) all 24 equipped weapon/attire SprjFD4ModelDispEntity* slots
    //    so long weapons (Tonitrus, Amygdalan Arm, Hunter Axe, etc.) never cast shadows into
    //    the hip Hand Lantern cubemap even when extended > 0.55 m from player center (#33).
    if (filter.carrierDispEntity != 0ULL && entAddr == filter.carrierDispEntity) {
        return true;
    }
    if (filter.isPlayerLantern &&
        gx_csm::MatchesExtraCarrierDispEntity(entAddr, filter.tsInfo.player_extra_disp_entities,
                                              filter.tsInfo.player_extra_disp_count)) {
        return true;
    }
    // 3. Never skip Map or Obj (walls, tables, books, doors, pillars, bottles).
    if (!filter.catMasksReady) {
        return false;
    }
    uint64_t catLo = 0ULL, catHi = 0ULL;
    std::memcpy(&catLo, entity + gx_csm::kModelDispCategoryMaskOffset, 8u);
    std::memcpy(&catHi, entity + gx_csm::kModelDispCategoryMaskOffset + 8u, 8u);
    const bool isMapOrObj =
        (catLo == filter.mapLo && catHi == filter.mapHi) ||
        (catLo == filter.objLo && catHi == filter.objHi);
    if (isMapOrObj) {
        return false;
    }
    // 4. Non-Map/non-Obj Chr/equipment/lantern-cage DispEntity attached around this carrier's pos
    //    (size guard <= 3.0 m full extent preserves giant bosses towering over the carrier).
    const float* mn = reinterpret_cast<const float*>(entity + gx_csm::kModelDispAabbOffset);
    const float* mx = reinterpret_cast<const float*>(entity + gx_csm::kModelDispAabbOffset + 0x10u);
    return gx_csm::IsCarrierSelfCasterAabbForHandLantern(
        entAddr, filter.carrierDispEntity, /*isMapOrObj=*/false,
        filter.hasCarrierPos, filter.carrierPos, mn, mx);
}

static inline bool allowLocalShadowCaster(const uint8_t* entity,
                                          const LocalShadowPassFilter& filter) noexcept {
    // CRITICAL ORDER: Hand Lantern carrier self-caster exclusion MUST run BEFORE the early
    // `entMask & 0x4` pass-through in `isLocalShadowSolidCasterEntity`, and even when `visMask`
    // contains only `0x4` (`!filter.filterLocalBit0`), because Chr entities carry vanilla bit 0x4.
    if (filter.skipLanternCarrier) [[unlikely]] {
        if (isCarrierSelfCasterForHandLantern(entity, filter)) {
            static uint32_t s_lantern_filter_logged = 0u;
            if (__atomic_load_n(&s_lantern_filter_logged, __ATOMIC_RELAXED) == 0u &&
                __atomic_exchange_n(&s_lantern_filter_logged, 1u, __ATOMIC_RELAXED) == 0u) {
                gx_direct_vk::NoteHandLanternPlayerFilterActive();
            }
            return false;
        }
    }
    if (filter.filterLocalBit0 &&
        !isLocalShadowSolidCasterEntity(entity, filter.lightPos, filter.cullScaleSq)) {
        return false;
    }
    return true;
}

static void visitBvhOwnLeavesRange(uint8_t* node, uint8_t* visitor,
                                   uint32_t rangeStart, uint32_t rangeEnd) {
    void** leafBegin = *reinterpret_cast<void***>(node + gx_csm::kBvhLeavesBeginOffset);
    void** leafEnd = *reinterpret_cast<void***>(node + gx_csm::kBvhLeavesEndOffset);
    if (leafBegin >= leafEnd) {
        return;
    }
    const uint32_t count = static_cast<uint32_t>(leafEnd - leafBegin);
    const uint32_t stop = (rangeEnd < count) ? rangeEnd : count;
    if (rangeStart >= stop) {
        return;
    }
    const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visitor + 0x08);
    if ((*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhLeafMaskOffset) &
         static_cast<uint32_t>(visMask)) == 0u ||
        (*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhLeafMaskOffset + 4u) &
         static_cast<uint32_t>(visMask >> 32)) == 0u) {
        return;
    }
    auto* visVtbl = *reinterpret_cast<void** const*>(visitor);
    if (reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*, const void*)>(visVtbl[0x20 / 8])(
            visitor, node + gx_csm::kBvhLeafAabbOffset) == 0u) {
        return;
    }
    LocalShadowPassFilter localFilter{};
    initLocalShadowPassFilter(visitor, visMask, localFilter);
    const bool localFilterActive = localFilter.active();
    for (uint32_t i = rangeStart; i < stop; ++i) {
        uint8_t** pEntry = *reinterpret_cast<uint8_t***>(leafBegin + i);
        uint8_t* entity = *pEntry;
        const uint64_t m = *reinterpret_cast<const uint64_t*>(entity + 0x20) & visMask;
        if (static_cast<uint32_t>(m) != 0u && static_cast<uint32_t>(m >> 32) != 0u) {
            if (localFilterActive && !allowLocalShadowCaster(entity, localFilter)) {
                continue;
            }
            visVtbl = *reinterpret_cast<void** const*>(visitor);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(visVtbl[0x58 / 8])(
                visitor, entity);
        }
    }
    visVtbl = *reinterpret_cast<void** const*>(visitor);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*)>(visVtbl[0x28 / 8])(visitor);
}

static inline void visitBvhOwnLeaves(uint8_t* node, uint8_t* visitor) {
    visitBvhOwnLeavesRange(node, visitor, 0u, 0xFFFFFFFFu);
}

// Fast zero-alloc, zero-PushAabb/PopAabb native C++20 BVH subtree traverser for
// `ImmediateSceneVisitor` (`0x52e9f50`). Replaces raw PS4 `sub_227e230` (579 B) +
// `sub_0ee0280`/`sub_0ee04c0` (heap std::vector<AABB> push/pop on every octree node) +
// `sub_0ec6380` (159 B) + `sub_0ee0500` + `sub_2283800` (27 B).
struct LocalShadowCollectBuf {
    static constexpr uint32_t kMaxStatic = 1536u;
    static constexpr uint32_t kMaxDyn    = 384u;
    uint8_t* staticEnts[kMaxStatic];
    uint8_t  staticFlags[kMaxStatic]; // bits[1:0] = visResult (1/2), bit 2 = fromFlat
    uint8_t* dynEnts[kMaxDyn];
    uint8_t  dynFlags[kMaxDyn];
    uint32_t staticCount = 0u;
    uint32_t dynCount    = 0u;
    uint32_t rejCounts[8] = {};
    uint64_t sampleRejVtbl = 0ULL;
    uint64_t staticXor   = 0ULL;
    bool     overflow    = false;
};

struct FastBvhTraverseCtx {
    uint8_t* visBytes;
    uint8_t* passCtx;
    void*    pFrustum;
    int32_t  (GX_SYSV_ABI *frustumTestFn)(void*, const void*);
    uint64_t visMask;
    uintptr_t bvhAVtbl;
    uintptr_t bvhBVtbl;
    uint32_t csmFilterMode;
    uint32_t csmCascadeIdx;
    uint32_t curFrame;
    uint32_t workerSlot;
    bool     occEnabled;
    bool     disableFrustum;
    bool     disableDrawEmit;
    bool     syncGbufMdi;
    LocalShadowPassFilter localFilter;
    bool     xrayOn;
    GxAdhocOptCounters::XRayRecordFn xrayFn;
    uint64_t cycEmitTotal;
    uintptr_t imgBase;
    LocalShadowCollectBuf* localCollect;
};

// Fast Main-Scene (`passId == 0x3e, viewIdx == 0`) static `<Map` / stationary rigid `<Obj` sync:
// ensures distant, non-shadow, and cached static architecture is registered into `StaticMeshRegistry`
// and keeps `EntityLiveState` (active + main-camera `resolved_lod`) up to date for `gbuf_cull.comp`.
// Returns true iff this entity is 100% covered by Step 3.2 `{1L, 2LAlb}` GPU MDI and may skip
// legacy `EmitToPass` early on CPU 1 (saving `sub_21c3f60` / CB upload / command packing).
static bool syncStaticEntityForGbufMainPass(uint8_t* entity, uint32_t curFrame) noexcept {
    if (!isSaneGuestPtr(entity)) {
        return false;
    }
    const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(entity);
    const uintptr_t dispVtbl = GX_VMA(gx_csm::kVmaVtblSprjModelDispEntity);
    const uintptr_t clusBVtbl = GX_VMA(gx_csm::kVmaVtblMapClusterB);
    if (vtbl != dispVtbl && vtbl != clusBVtbl) {
        return false;
    }
    GxStaticCategoryMasks catMasks{};
    if (!resolveStaticCategoryMasks(catMasks.mapLo, catMasks.mapHi, catMasks.objLo,
                                    catMasks.objHi)) {
        return false;
    }
    const bool allowSkip =
        (__atomic_load_n(&g_gbuf_mdi_frame_skip_active, __ATOMIC_ACQUIRE) != 0u);
    if (vtbl == clusBVtbl) {
        uint64_t lo = 0ULL, hi = 0ULL;
        std::memcpy(&lo, entity + gx_csm::kMapClusterCategoryMaskOffset, 8u);
        std::memcpy(&hi, entity + gx_csm::kMapClusterCategoryMaskOffset + 8u, 8u);
        if (lo == catMasks.mapLo && hi == catMasks.mapHi) {
            const GxMdiSyncResult res =
                syncStaticEntityForMdi(entity, /*isMainScene=*/true, &catMasks);
            if (allowSkip && res.gbufSkipAll != 0u) {
                __atomic_fetch_add(&gx_csm::g_cpu1_gbuf_submeshes_skipped,
                                   static_cast<uint64_t>(res.gbufCoveredSubs), __ATOMIC_RELAXED);
                return true;
            }
        }
        return false;
    }
    uint64_t catLo = 0ULL, catHi = 0ULL;
    std::memcpy(&catLo, entity + gx_csm::kModelDispCategoryMaskOffset, 8u);
    std::memcpy(&catHi, entity + gx_csm::kModelDispCategoryMaskOffset + 8u, 8u);
    if (catLo == catMasks.mapLo && catHi == catMasks.mapHi) {
        const GxMdiSyncResult res =
            syncStaticEntityForMdi(entity, /*isMainScene=*/true, &catMasks);
        if (allowSkip && res.gbufSkipAll != 0u) {
            __atomic_fetch_add(&gx_csm::g_cpu1_gbuf_submeshes_skipped,
                               static_cast<uint64_t>(res.gbufCoveredSubs), __ATOMIC_RELAXED);
            return true;
        }
    } else if (catLo == catMasks.objLo && catHi == catMasks.objHi) {
        // Keep stationary `<Obj` props strictly on Legacy G-Buffer (never early-skip on CPU 1 so
        // IBL/SH or custom `<Obj` draw_group/bone props never vanish), while preserving Tier 1
        // Shadow MDI registration intact.
        const CsmNodeClass cls = classifyCsmCasterNode(entity, curFrame, nullptr, &catMasks);
        if (cls.inStaticSet) {
            (void)syncStaticEntityForMdi(entity, /*isMainScene=*/true, &catMasks);
        }
    }
    return false;
}

static void filterGbufVisitorJobList(void* pVisitor) noexcept {
    if (pVisitor == nullptr || gx_direct_vk::GpuGbufMdiMode() == 0u) {
        return;
    }
    if (*reinterpret_cast<const uintptr_t*>(pVisitor) !=
        GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        return;
    }
    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    const uint8_t* passCtx = *reinterpret_cast<const uint8_t* const*>(visBytes + 0x80);
    if (!isSaneGuestPtr(passCtx) ||
        *reinterpret_cast<const uint32_t*>(passCtx + 0x114) != 0x3eu ||
        *reinterpret_cast<const uint32_t*>(passCtx + 0x110) != 0u) {
        return;
    }
    auto* pJobList = *reinterpret_cast<gx_csm::GXSceneDrawJobList**>(visBytes + 0xb8);
    if (pJobList == nullptr || pJobList->nodesBegin == nullptr || pJobList->nodesEnd == nullptr ||
        pJobList->visFlagsBegin == nullptr || pJobList->visFlagsEnd == nullptr) {
        return;
    }
    void** nodes = pJobList->nodesBegin;
    uint32_t* vis = pJobList->visFlagsBegin;
    const ptrdiff_t nNodes = pJobList->nodesEnd - nodes;
    const ptrdiff_t nVis = pJobList->visFlagsEnd - vis;
    if (nNodes <= 0 || nNodes != nVis) {
        return;
    }
    const uint32_t curFrame = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    size_t out = 0u;
    const size_t total = static_cast<size_t>(nNodes);
    for (size_t i = 0u; i < total; ++i) {
        void* node = nodes[i];
        if (syncStaticEntityForGbufMainPass(static_cast<uint8_t*>(node), curFrame)) {
            continue;
        }
        if (out != i) {
            nodes[out] = node;
            vis[out] = vis[i];
        }
        ++out;
    }
    pJobList->nodesEnd = nodes + out;
    pJobList->visFlagsEnd = vis + out;
}

static inline void visitImmediateEntityFast(FastBvhTraverseCtx& tc, uint8_t* entity,
                                            bool insideFrustum) noexcept {
    if (tc.localFilter.active() && !allowLocalShadowCaster(entity, tc.localFilter)) {
        return;
    }
    int32_t visResult = 2;
    if (!tc.disableFrustum) {
        if (!insideFrustum && tc.frustumTestFn != nullptr) {
            auto* entVtbl = *reinterpret_cast<void** const*>(entity);
            const void* aabb =
                reinterpret_cast<const void* (GX_SYSV_ABI *)(void*)>(entVtbl[0x28 / 8])(entity);
            visResult = tc.frustumTestFn(tc.pFrustum, aabb);
            if (visResult == 0) {
                return;
            }
        }
    }

    if (tc.syncGbufMdi) {
        if (syncStaticEntityForGbufMainPass(entity, tc.curFrame)) {
            return;
        }
    }

    GxMdiSyncResult mdiRes{};
    if (tc.csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
        tc.csmFilterMode <= gx_csm::kCsmFilterFullMdi &&
        tc.csmCascadeIdx < 4u) {
        const CsmNodeClass cls = classifyCsmCasterNode(entity, tc.curFrame);
        CsmVisitAccum& acc = g_csm_worker_accum[tc.workerSlot];
        if (tc.csmFilterMode == gx_csm::kCsmFilterStaticOnly) {
            if (!cls.inStaticSet) {
                return;
            }
            acc.staticXor ^= cls.sigHash;
            acc.staticCount += 1ULL;
            if (const bool shadowMdiSkip =
                    gx_direct_vk::IsShadowMdiSkipAllowed() &&
                    __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u;
                shadowMdiSkip ||
                (gx_direct_vk::GpuShadowMdiMode() == 2u &&
                 __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u)) {
                mdiRes = syncStaticEntityForMdi(entity);
                if (shadowMdiSkip && mdiRes.action == 1u) {
                    return;
                }
            }
        } else if (tc.csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            if (cls.inStaticSet) {
                if ((gx_direct_vk::IsShadowMdiSkipAllowed() ||
                     gx_direct_vk::GpuShadowMdiMode() == 2u) &&
                    __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u) {
                    (void)syncStaticEntityForMdi(entity);
                }
                acc.staticXor ^= cls.sigHash;
                acc.staticCount += 1ULL;
            }
            if (cls.skipDraw) {
                acc.skipCount += 1ULL;
                return;
            }
            acc.dynCount += 1ULL;
        } else if (tc.csmFilterMode == gx_csm::kCsmFilterFullMdi) {
            const bool shadowMdiSkip =
                gx_direct_vk::IsShadowMdiSkipAllowed() &&
                __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u;
            if (cls.inStaticSet &&
                (shadowMdiSkip ||
                 (gx_direct_vk::GpuShadowMdiMode() == 2u &&
                  __atomic_load_n(&g_shadow_bisect_force_legacy, __ATOMIC_RELAXED) == 0u))) {
                mdiRes = syncStaticEntityForMdi(entity);
                if (shadowMdiSkip && mdiRes.action == 1u) {
                    return;
                }
            }
        } else {
            if (cls.skipDraw) {
                return;
            }
        }
    }

    if (!tc.disableFrustum) {
        *reinterpret_cast<int32_t*>(tc.passCtx + 0x490) = visResult;
    }

    if (tc.occEnabled) {
        // Inlined sub_2283800 (27 B): culled iff (occ->frame <= mgr->178 && occ->visCount <= 1).
        const uint8_t* pOcc = *reinterpret_cast<const uint8_t* const*>(entity + 0x68);
        if (pOcc != nullptr) {
            const uint8_t* occMgr = *reinterpret_cast<const uint8_t* const*>(pOcc);
            if (*reinterpret_cast<const int32_t*>(pOcc + 0x80) <=
                    *reinterpret_cast<const int32_t*>(occMgr + 0x178) &&
                *reinterpret_cast<const int32_t*>(pOcc + 0x40) <= 1) {
                return;
            }
        }
    }

    if (tc.disableDrawEmit) {
        return;
    }

    if (tc.localCollect != nullptr) {
        uint8_t rejReason = 0u;
        const CsmNodeClass cls = classifyCsmCasterNode(entity, tc.curFrame, &rejReason);
        const uint8_t flags = static_cast<uint8_t>(visResult & 3);
        if (cls.inStaticSet) {
            tc.localCollect->staticXor ^= cls.sigHash;
            if (tc.localCollect->staticCount < LocalShadowCollectBuf::kMaxStatic) {
                const uint32_t idx = tc.localCollect->staticCount++;
                tc.localCollect->staticEnts[idx] = entity;
                tc.localCollect->staticFlags[idx] = flags;
            } else {
                tc.localCollect->overflow = true;
            }
        } else {
            ++tc.localCollect->rejCounts[rejReason & 7u];
            if (rejReason == 1u && tc.localCollect->sampleRejVtbl == 0ULL && isSaneGuestPtr(entity)) {
                const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(entity);
                const uintptr_t base = GX_VMA(0ULL);
                tc.localCollect->sampleRejVtbl =
                    (vt >= base && (vt - base) < 0x08000000ULL) ? static_cast<uint64_t>(vt - base)
                                                                : static_cast<uint64_t>(vt);
            }
            if (tc.localCollect->dynCount < LocalShadowCollectBuf::kMaxDyn) {
                const uint32_t idx = tc.localCollect->dynCount++;
                tc.localCollect->dynEnts[idx] = entity;
                tc.localCollect->dynFlags[idx] = flags;
            } else {
                tc.localCollect->overflow = true;
            }
        }
        return;
    }

    auto* entVtbl = *reinterpret_cast<void** const*>(entity);
    void* emitFn = entVtbl[0x10 / 8];
    auto callEmit = [&]() noexcept {
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(emitFn)(entity, tc.passCtx);
    };
    if (tc.xrayOn) [[unlikely]] {
        const uint64_t te0 = gx_adhoc_opt::ReadTsc();
        callEmit();
        const uint64_t te1 = gx_adhoc_opt::ReadTsc();
        if (te1 >= te0) {
            const uint64_t dt = te1 - te0;
            tc.cycEmitTotal += dt;
            const uintptr_t fnAddr = reinterpret_cast<uintptr_t>(emitFn);
            const uint64_t fnOff =
                (tc.imgBase != 0u && fnAddr >= tc.imgBase && (fnAddr - tc.imgBase) < 0x08000000ULL)
                    ? static_cast<uint64_t>(fnAddr - tc.imgBase)
                    : (static_cast<uint64_t>(fnAddr) & 0x00FFFFFFFFFFFFFFULL);
            tc.xrayFn((0xF4ULL << 56u) | fnOff, dt << 3u);
        }
    } else {
        callEmit();
    }
}

static inline void visitBvhNodeLeavesFast(FastBvhTraverseCtx& tc, uint8_t* node,
                                          bool parentInside, uint32_t rangeStart,
                                          uint32_t rangeEnd) noexcept {
    void** leafBegin = *reinterpret_cast<void***>(node + gx_csm::kBvhLeavesBeginOffset);
    void** leafEnd = *reinterpret_cast<void***>(node + gx_csm::kBvhLeavesEndOffset);
    if (leafBegin >= leafEnd) {
        return;
    }
    const uint32_t count = static_cast<uint32_t>(leafEnd - leafBegin);
    const uint32_t stop = (rangeEnd < count) ? rangeEnd : count;
    if (rangeStart >= stop) {
        return;
    }
    if ((*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhLeafMaskOffset) &
         static_cast<uint32_t>(tc.visMask)) == 0u ||
        (*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhLeafMaskOffset + 4u) &
         static_cast<uint32_t>(tc.visMask >> 32)) == 0u) {
        return;
    }
    bool leafInside = parentInside;
    if (!leafInside && tc.frustumTestFn != nullptr) {
        const int32_t lvis = tc.frustumTestFn(tc.pFrustum, node + gx_csm::kBvhLeafAabbOffset);
        if (lvis == 0) {
            return;
        }
        if (lvis == 2) {
            leafInside = true;
        }
    }
    for (uint32_t i = rangeStart; i < stop; ++i) {
        uint8_t** pEntry = *reinterpret_cast<uint8_t***>(leafBegin + i);
        uint8_t* entity = *pEntry;
        const uint64_t m = *reinterpret_cast<const uint64_t*>(entity + 0x20) & tc.visMask;
        if (static_cast<uint32_t>(m) != 0u && static_cast<uint32_t>(m >> 32) != 0u) {
            visitImmediateEntityFast(tc, entity, leafInside);
        }
    }
}

static void traverseBvhTreeAFast(FastBvhTraverseCtx& tc, uint8_t* node, bool parentInside) noexcept {
    if (node[gx_csm::kBvhHasChildrenOffset] == 0u &&
        *reinterpret_cast<void* const*>(node + gx_csm::kBvhLeavesEndOffset) ==
            *reinterpret_cast<void* const*>(node + gx_csm::kBvhLeavesBeginOffset)) {
        return;
    }
    if ((*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhSubtreeMaskOffset) &
         static_cast<uint32_t>(tc.visMask)) == 0u ||
        (*reinterpret_cast<const uint32_t*>(node + gx_csm::kBvhSubtreeMaskOffset + 4u) &
         static_cast<uint32_t>(tc.visMask >> 32)) == 0u) {
        return;
    }
    if (tc.occEnabled) {
        const uint8_t* occ = *reinterpret_cast<const uint8_t* const*>(node + gx_csm::kBvhOccOffset);
        if (occ != nullptr) {
            const uint8_t* mgr = *reinterpret_cast<const uint8_t* const*>(occ + 0x18);
            if (*reinterpret_cast<const int32_t*>(occ + 0x4c) <=
                    *reinterpret_cast<const int32_t*>(mgr + 0x178) &&
                *reinterpret_cast<const int32_t*>(occ + 0x88) < 3) {
                return;
            }
        }
    }
    bool nodeInside = parentInside;
    if (!nodeInside && tc.frustumTestFn != nullptr) {
        const int32_t vis = tc.frustumTestFn(tc.pFrustum, node + gx_csm::kBvhSubtreeAabbOffset);
        if (vis == 0) {
            return;
        }
        if (vis == 2) {
            nodeInside = true;
        }
    }

    void** chBegin = *reinterpret_cast<void***>(node + gx_csm::kBvhChildrenBeginOffset);
    void** chEnd = *reinterpret_cast<void***>(node + gx_csm::kBvhChildrenEndOffset);
    for (void** cp = chBegin; cp < chEnd; ++cp) {
        uint8_t* ch = static_cast<uint8_t*>(*cp);
        if (*reinterpret_cast<const uintptr_t*>(ch) == tc.bvhAVtbl) {
            traverseBvhTreeAFast(tc, ch, nodeInside);
        } else if (tc.localCollect != nullptr) {
            tc.localCollect->overflow = true;
            return;
        } else if (tc.syncGbufMdi && *reinterpret_cast<const uintptr_t*>(ch) == tc.bvhBVtbl) {
            void* pChildTree = *reinterpret_cast<void**>(ch + gx_csm::kBvhTreeBChildTreeOffset);
            if (pChildTree != nullptr) {
                if (*reinterpret_cast<const uintptr_t*>(pChildTree) == tc.bvhAVtbl) {
                    traverseBvhTreeAFast(tc, static_cast<uint8_t*>(pChildTree), nodeInside);
                } else {
                    const int32_t savedInside = *reinterpret_cast<const int32_t*>(tc.visBytes + 0x24);
                    *reinterpret_cast<int32_t*>(tc.visBytes + 0x24) = nodeInside ? 1 : 0;
                    const uintptr_t savedVisVtbl = *reinterpret_cast<const uintptr_t*>(tc.visBytes);
                    initCsmShadowVtablesOnce();
                    *reinterpret_cast<const void**>(tc.visBytes) = &g_gbuf_main_immediate_vtbl[0];
                    auto* chVtbl = *reinterpret_cast<void** const*>(pChildTree);
                    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(
                        pChildTree, tc.visBytes);
                    *reinterpret_cast<uintptr_t*>(tc.visBytes) = savedVisVtbl;
                    *reinterpret_cast<int32_t*>(tc.visBytes + 0x24) = savedInside;
                }
            }
            visitBvhNodeLeavesFast(tc, ch, nodeInside, 0u, 0xFFFFFFFFu);
        } else {
            const int32_t savedInside = *reinterpret_cast<const int32_t*>(tc.visBytes + 0x24);
            *reinterpret_cast<int32_t*>(tc.visBytes + 0x24) = nodeInside ? 1 : 0;
            const uintptr_t savedVisVtbl = *reinterpret_cast<const uintptr_t*>(tc.visBytes);
            if (tc.syncGbufMdi) {
                initCsmShadowVtablesOnce();
                *reinterpret_cast<const void**>(tc.visBytes) = &g_gbuf_main_immediate_vtbl[0];
            }
            auto* chVtbl = *reinterpret_cast<void** const*>(ch);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(ch, tc.visBytes);
            if (tc.syncGbufMdi) {
                *reinterpret_cast<uintptr_t*>(tc.visBytes) = savedVisVtbl;
            }
            *reinterpret_cast<int32_t*>(tc.visBytes + 0x24) = savedInside;
        }
    }

    visitBvhNodeLeavesFast(tc, node, nodeInside, 0u, 0xFFFFFFFFu);
}

static inline FastBvhTraverseCtx makeFastBvhTraverseCtx(uint8_t* visBytes, uint32_t csmFilterMode,
                                                        uint32_t csmCascadeIdx, uint32_t workerSlot,
                                                        bool xrayOn,
                                                        GxAdhocOptCounters::XRayRecordFn xrayFn) noexcept {
    FastBvhTraverseCtx tc{};
    tc.visBytes = visBytes;
    tc.passCtx = *reinterpret_cast<uint8_t**>(visBytes + 0x80);
    tc.pFrustum = *reinterpret_cast<void**>(visBytes + 0x18);
    if (tc.pFrustum != nullptr) {
        auto* frVtbl = *reinterpret_cast<void** const*>(tc.pFrustum);
        tc.frustumTestFn =
            reinterpret_cast<int32_t (GX_SYSV_ABI *)(void*, const void*)>(frVtbl[0x10 / 8]);
    }
    tc.visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
    tc.bvhAVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeA);
    tc.bvhBVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeB);
    tc.csmFilterMode = csmFilterMode;
    tc.csmCascadeIdx = csmCascadeIdx;
    tc.syncGbufMdi =
        (csmFilterMode == gx_csm::kCsmFilterFull) &&
        (gx_direct_vk::GpuGbufMdiMode() != 0u) &&
        isSaneGuestPtr(tc.passCtx) &&
        (*reinterpret_cast<const uint32_t*>(tc.passCtx + 0x114) == 0x3eu) &&
        (*reinterpret_cast<const uint32_t*>(tc.passCtx + 0x110) == 0u);
    tc.curFrame = (csmFilterMode != gx_csm::kCsmFilterFull || tc.syncGbufMdi)
        ? __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED)
        : 0u;
    tc.workerSlot = workerSlot;
    auto* visVtbl = *reinterpret_cast<void** const*>(visBytes);
    tc.occEnabled =
        (reinterpret_cast<uint8_t (GX_SYSV_ABI *)(void*)>(visVtbl[0x30 / 8])(visBytes) != 0u);
    tc.disableFrustum =
        (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableFrustumCull)) != 0u);
    tc.disableDrawEmit =
        (*reinterpret_cast<const uint8_t*>(GX_VMA(gx_csm::kVmaDebugDisableDrawEmit)) != 0u);
    initLocalShadowPassFilter(visBytes, tc.visMask, tc.localFilter);
    tc.xrayOn = xrayOn && (xrayFn != nullptr);
    tc.xrayFn = xrayFn;
    tc.cycEmitTotal = 0ULL;
    tc.imgBase = GX_VMA(0ULL);
    tc.localCollect = nullptr;
    return tc;
}

static void executeBvhLeafRangeWithCsmFilter(const DeferredListenerJob* job, void* pVisitor,
                                             bool xrayOn, GxAdhocOptCounters::XRayRecordFn xrayFn) {
    const uint32_t csmFilterMode = job->csmFilterMode;
    const uint32_t csmCascadeIdx = job->csmCascadeIdx;
    const bool filterBvh =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterFullMdi &&
         csmCascadeIdx < 4u && pVisitor != nullptr);
    const uintptr_t origVtbl = pVisitor ? *reinterpret_cast<const uintptr_t*>(pVisitor) : 0ULL;
    const bool isImmediate =
        (pVisitor != nullptr && origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
    const bool hookImmediate = filterBvh && isImmediate;
    const uint32_t workerSlot = gx_worker_pool_current_slot();

    if (hookImmediate) {
        initCsmShadowVtablesOnce();
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            g_csm_worker_accum[workerSlot] = {};
        }
        const uint32_t slot = csmShadowVtblSlot(csmFilterMode, csmCascadeIdx);
        *reinterpret_cast<const void**>(pVisitor) = &g_csm_shadow_vtbl[slot][0];
    }

    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    visBytes[0x13] = 1u;
    if (isImmediate) {
        FastBvhTraverseCtx tc = makeFastBvhTraverseCtx(visBytes, csmFilterMode, csmCascadeIdx,
                                                       workerSlot, xrayOn, xrayFn);
        const bool startInside = (*reinterpret_cast<const int32_t*>(visBytes + 0x24) > 0);
        const uint64_t tb0 = tc.xrayOn ? gx_adhoc_opt::ReadTsc() : 0ULL;
        if (job->pTarget != nullptr) {
            visitBvhNodeLeavesFast(tc, static_cast<uint8_t*>(job->pTarget), startInside,
                                   job->rangeStart, job->rangeEnd);
        }
        if (job->pExtraTarget != nullptr) {
            visitImmediateEntityFast(tc, static_cast<uint8_t*>(job->pExtraTarget) + 0x10, startInside);
        }
        if (tc.xrayOn) [[unlikely]] {
            const uint64_t tb1 = gx_adhoc_opt::ReadTsc();
            if (tb1 >= tb0) {
                const uint64_t tot = tb1 - tb0;
                const uint64_t treeOnly = (tot > tc.cycEmitTotal) ? (tot - tc.cycEmitTotal) : 0ULL;
                if (treeOnly > 0ULL) {
                    tc.xrayFn((0x05ULL << 56u) | 0x227e001ULL, treeOnly << 3u);
                }
            }
        }
    } else {
        if (job->pTarget != nullptr) {
            visitBvhOwnLeavesRange(static_cast<uint8_t*>(job->pTarget), visBytes,
                                   job->rangeStart, job->rangeEnd);
        }
        if (job->pExtraTarget != nullptr) {
            auto* visVtbl = *reinterpret_cast<void** const*>(pVisitor);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(visVtbl[0x58 / 8])(
                pVisitor, static_cast<uint8_t*>(job->pExtraTarget) + 0x10);
        }
    }

    if (hookImmediate) {
        *reinterpret_cast<uintptr_t*>(pVisitor) = origVtbl;
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            const CsmVisitAccum local = g_csm_worker_accum[workerSlot];
            if (job->splitGroupIdx < kMaxBvhSplitGroups) {
                accumBvhSplitGroupCsmStats(job->splitGroupIdx, local);
            } else {
                commitCsmStaticSignature(csmFilterMode, csmCascadeIdx, local.staticXor,
                                         local.staticCount, local.skipCount, local.dynCount);
            }
        }
    } else if (filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterCsmVisitorJobList(pVisitor, csmFilterMode, csmCascadeIdx);
    } else if (!filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterGbufVisitorJobList(pVisitor);
    }
}

static void executeBvhBatchWithCsmFilter(const DeferredListenerJob* job, void* pVisitor,
                                         bool xrayOn, GxAdhocOptCounters::XRayRecordFn xrayFn) {
    const uint32_t csmFilterMode = job->csmFilterMode;
    const uint32_t csmCascadeIdx = job->csmCascadeIdx;
    const bool filterBvh =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterFullMdi &&
         csmCascadeIdx < 4u && pVisitor != nullptr);
    const uintptr_t origVtbl = pVisitor ? *reinterpret_cast<const uintptr_t*>(pVisitor) : 0ULL;
    const bool isImmediate =
        (pVisitor != nullptr && origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
    const bool hookImmediate = filterBvh && isImmediate;
    const uint32_t workerSlot = gx_worker_pool_current_slot();

    if (hookImmediate) {
        initCsmShadowVtablesOnce();
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            g_csm_worker_accum[workerSlot] = {};
        }
        const uint32_t slot = csmShadowVtblSlot(csmFilterMode, csmCascadeIdx);
        *reinterpret_cast<const void**>(pVisitor) = &g_csm_shadow_vtbl[slot][0];
    }

    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    visBytes[0x13] = 1u;

    if (isImmediate) {
        FastBvhTraverseCtx tc = makeFastBvhTraverseCtx(visBytes, csmFilterMode, csmCascadeIdx,
                                                       workerSlot, xrayOn, xrayFn);
        const bool startInside = (*reinterpret_cast<const int32_t*>(visBytes + 0x24) > 0);
        const uint64_t tb0 = tc.xrayOn ? gx_adhoc_opt::ReadTsc() : 0ULL;
        for (uint32_t i = 0u; i < job->subtreeCount; ++i) {
            uint8_t* st = static_cast<uint8_t*>(job->subtrees[i]);
            if (st != nullptr) {
                if (*reinterpret_cast<const uintptr_t*>(st) == tc.bvhAVtbl) {
                    traverseBvhTreeAFast(tc, st, startInside);
                } else if (tc.syncGbufMdi && *reinterpret_cast<const uintptr_t*>(st) == tc.bvhBVtbl) {
                    void* pChildTree = *reinterpret_cast<void**>(st + gx_csm::kBvhTreeBChildTreeOffset);
                    if (pChildTree != nullptr) {
                        if (*reinterpret_cast<const uintptr_t*>(pChildTree) == tc.bvhAVtbl) {
                            traverseBvhTreeAFast(tc, static_cast<uint8_t*>(pChildTree), startInside);
                        } else {
                            const uintptr_t savedVisVtbl = *reinterpret_cast<const uintptr_t*>(pVisitor);
                            initCsmShadowVtablesOnce();
                            *reinterpret_cast<const void**>(pVisitor) = &g_gbuf_main_immediate_vtbl[0];
                            auto* chVtbl = *reinterpret_cast<void** const*>(pChildTree);
                            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(
                                pChildTree, pVisitor);
                            *reinterpret_cast<uintptr_t*>(pVisitor) = savedVisVtbl;
                        }
                    }
                    visitBvhNodeLeavesFast(tc, st, startInside, 0u, 0xFFFFFFFFu);
                } else {
                    const uintptr_t savedVisVtbl = *reinterpret_cast<const uintptr_t*>(pVisitor);
                    if (tc.syncGbufMdi) {
                        initCsmShadowVtablesOnce();
                        *reinterpret_cast<const void**>(pVisitor) = &g_gbuf_main_immediate_vtbl[0];
                    }
                    auto* stVtbl = *reinterpret_cast<void** const*>(st);
                    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(stVtbl[0x30 / 8])(st, pVisitor);
                    if (tc.syncGbufMdi) {
                        *reinterpret_cast<uintptr_t*>(pVisitor) = savedVisVtbl;
                    }
                }
            }
        }
        for (uint32_t i = 0u; i < job->leafHostCount; ++i) {
            uint8_t* lh = static_cast<uint8_t*>(job->leafHosts[i]);
            if (lh != nullptr) {
                visitBvhNodeLeavesFast(tc, lh, startInside, 0u, 0xFFFFFFFFu);
            }
        }
        if (job->pExtraTarget != nullptr) {
            visitImmediateEntityFast(tc, static_cast<uint8_t*>(job->pExtraTarget) + 0x10, startInside);
        }
        if (tc.xrayOn) [[unlikely]] {
            const uint64_t tb1 = gx_adhoc_opt::ReadTsc();
            if (tb1 >= tb0) {
                const uint64_t tot = tb1 - tb0;
                const uint64_t treeOnly = (tot > tc.cycEmitTotal) ? (tot - tc.cycEmitTotal) : 0ULL;
                if (treeOnly > 0ULL) {
                    tc.xrayFn((0x05ULL << 56u) | 0x227e001ULL, treeOnly << 3u);
                }
            }
        }
    } else {
        for (uint32_t i = 0u; i < job->subtreeCount; ++i) {
            void* st = job->subtrees[i];
            if (st != nullptr) {
                auto* stVtbl = *reinterpret_cast<void** const*>(st);
                reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(stVtbl[0x30 / 8])(st, pVisitor);
            }
        }
        for (uint32_t i = 0u; i < job->leafHostCount; ++i) {
            void* lh = job->leafHosts[i];
            if (lh != nullptr) {
                visitBvhOwnLeaves(static_cast<uint8_t*>(lh), visBytes);
            }
        }
        if (job->pExtraTarget != nullptr) {
            auto* visVtbl = *reinterpret_cast<void** const*>(pVisitor);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(visVtbl[0x58 / 8])(
                pVisitor, static_cast<uint8_t*>(job->pExtraTarget) + 0x10);
        }
    }

    if (hookImmediate) {
        *reinterpret_cast<uintptr_t*>(pVisitor) = origVtbl;
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            const CsmVisitAccum local = g_csm_worker_accum[workerSlot];
            if (job->splitGroupIdx < kMaxBvhSplitGroups) {
                accumBvhSplitGroupCsmStats(job->splitGroupIdx, local);
            } else {
                commitCsmStaticSignature(csmFilterMode, csmCascadeIdx, local.staticXor,
                                         local.staticCount, local.skipCount, local.dynCount);
            }
        }
    } else if (filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterCsmVisitorJobList(pVisitor, csmFilterMode, csmCascadeIdx);
    } else if (!filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterGbufVisitorJobList(pVisitor);
    }
}

static void executeFlatListenerRange(const DeferredListenerJob* job, void* pVisitor) {
    auto* lisBytes = static_cast<uint8_t*>(job->pTarget);
    auto* visBytes = static_cast<uint8_t*>(pVisitor);
    const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
    if ((*reinterpret_cast<const uint32_t*>(lisBytes + gx_csm::kFlatListenerDrawMaskOffset) &
         static_cast<uint32_t>(visMask)) == 0u ||
        (*reinterpret_cast<const uint32_t*>(lisBytes + gx_csm::kFlatListenerDrawMaskOffset + 4u) &
         static_cast<uint32_t>(visMask >> 32)) == 0u) {
        return;
    }

    const uint32_t csmFilterMode = job->csmFilterMode;
    const uint32_t csmCascadeIdx = job->csmCascadeIdx;
    const bool filterFlat =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterFullMdi &&
         csmCascadeIdx < 4u && pVisitor != nullptr);
    const uintptr_t origVtbl = pVisitor ? *reinterpret_cast<const uintptr_t*>(pVisitor) : 0ULL;
    const bool hookImmediate =
        filterFlat && (origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
    const uint32_t workerSlot = gx_worker_pool_current_slot();

    if (hookImmediate) {
        initCsmShadowVtablesOnce();
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            g_csm_worker_accum[workerSlot] = {};
        }
        const uint32_t slot = csmShadowVtblSlot(csmFilterMode, csmCascadeIdx);
        *reinterpret_cast<const void**>(pVisitor) = &g_csm_shadow_vtbl[slot][0];
    }

    visBytes[0x13] = 0u;
    void** base = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerBeginOffset);
    void** endPtr = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerEndOffset);
    const uint32_t curCount = (endPtr > base) ? static_cast<uint32_t>(endPtr - base) : 0u;
    const uint32_t stop = (job->rangeEnd < curCount) ? job->rangeEnd : curCount;
    LocalShadowPassFilter localFilter{};
    initLocalShadowPassFilter(visBytes, visMask, localFilter);
    const bool localFilterActive = localFilter.active();
    const uint8_t* flatPassCtx =
        (origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor))
            ? *reinterpret_cast<const uint8_t* const*>(visBytes + 0x80)
            : nullptr;
    const bool syncGbufMdi =
        (csmFilterMode == gx_csm::kCsmFilterFull) &&
        (gx_direct_vk::GpuGbufMdiMode() != 0u) &&
        isSaneGuestPtr(flatPassCtx) &&
        (*reinterpret_cast<const uint32_t*>(flatPassCtx + 0x114) == 0x3eu) &&
        (*reinterpret_cast<const uint32_t*>(flatPassCtx + 0x110) == 0u);
    const uint32_t gbufCurFrame =
        syncGbufMdi ? __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED) : 0u;
    for (uint32_t i = job->rangeStart; i < stop; ++i) {
        uint8_t* ent = static_cast<uint8_t*>(base[i]);
        const uint64_t m = *reinterpret_cast<const uint64_t*>(ent + 0x20) & visMask;
        if (static_cast<uint32_t>(m) != 0u && static_cast<uint32_t>(m >> 32) != 0u) {
            if (localFilterActive && !allowLocalShadowCaster(ent, localFilter)) {
                continue;
            }
            if (syncGbufMdi) {
                if (syncStaticEntityForGbufMainPass(ent, gbufCurFrame)) {
                    continue;
                }
            }
            auto* eVtbl = *reinterpret_cast<void** const*>(ent);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(eVtbl[0x18 / 8])(ent, pVisitor);
        }
    }

    if (hookImmediate) {
        *reinterpret_cast<uintptr_t*>(pVisitor) = origVtbl;
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            const CsmVisitAccum local = g_csm_worker_accum[workerSlot];
            if (job->splitGroupIdx < kMaxBvhSplitGroups) {
                accumBvhSplitGroupCsmStats(job->splitGroupIdx, local);
            }
            // Keep BvhListener as the sole owner of g_csm_built_static_sig[csmCascadeIdx]
            // (multiple FlatListeners exist per scene); still record accurate skip/dyn/built stats.
            if (csmFilterMode == gx_csm::kCsmFilterStaticOnly) {
                __atomic_fetch_add(&g_csm_stat_static_built, local.staticCount, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_csm_stat_static_built_total, local.staticCount, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&g_csm_stat_static_skipped, local.skipCount, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_csm_stat_dyn_kept, local.dynCount, __ATOMIC_RELAXED);
            }
        }
    } else if (filterFlat && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterCsmVisitorJobList(pVisitor, csmFilterMode, csmCascadeIdx);
    } else if (!filterFlat && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterGbufVisitorJobList(pVisitor);
    }
}

static bool executeLocalShadowBvhSync(void* pListener, uint8_t* visBytes) noexcept {
    auto* lisBytes = static_cast<uint8_t*>(pListener);
    void* pRoot = *reinterpret_cast<void**>(lisBytes + gx_csm::kBvhListenerRootOffset);
    void* pExtra = *reinterpret_cast<void**>(lisBytes + gx_csm::kBvhListenerExtraOffset);
    const uintptr_t bvhAVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeA);
    const uintptr_t bvhBVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeB);
    if (pRoot != nullptr) {
        const uintptr_t rVtbl = *reinterpret_cast<const uintptr_t*>(pRoot);
        if (rVtbl != bvhAVtbl && rVtbl != bvhBVtbl) {
            return false;
        }
    }
    visBytes[0x13] = 1u;
    FastBvhTraverseCtx tc = makeFastBvhTraverseCtx(
        visBytes, gx_csm::kCsmFilterFull, 0u, gx_worker_pool_current_slot(), false, nullptr);
    const bool startInside = (*reinterpret_cast<const int32_t*>(visBytes + 0x24) > 0);
    if (pRoot != nullptr) {
        auto* rb = static_cast<uint8_t*>(pRoot);
        if (*reinterpret_cast<const uintptr_t*>(rb) == bvhBVtbl) {
            void* pChildTree = *reinterpret_cast<void**>(rb + gx_csm::kBvhTreeBChildTreeOffset);
            if (pChildTree != nullptr) {
                if (*reinterpret_cast<const uintptr_t*>(pChildTree) == bvhAVtbl) {
                    traverseBvhTreeAFast(tc, static_cast<uint8_t*>(pChildTree), startInside);
                } else {
                    const uintptr_t savedVisVtbl = *reinterpret_cast<const uintptr_t*>(visBytes);
                    if (tc.syncGbufMdi) {
                        initCsmShadowVtablesOnce();
                        *reinterpret_cast<const void**>(visBytes) = &g_gbuf_main_immediate_vtbl[0];
                    }
                    auto* chVtbl = *reinterpret_cast<void** const*>(pChildTree);
                    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(
                        pChildTree, visBytes);
                    if (tc.syncGbufMdi) {
                        *reinterpret_cast<uintptr_t*>(visBytes) = savedVisVtbl;
                    }
                }
            }
            visitBvhNodeLeavesFast(tc, rb, startInside, 0u, 0xFFFFFFFFu);
        } else {
            traverseBvhTreeAFast(tc, rb, startInside);
        }
    }
    if (pExtra != nullptr) {
        visitImmediateEntityFast(tc, static_cast<uint8_t*>(pExtra) + 0x10, startInside);
    }
    return true;
}

// ============================================================================
// Step C: Split Static / Dynamic Local Shadow Cubemap Cache (Zero-TLS, Lock-Guarded)
// ============================================================================
struct LocalShadowStaticSlot {
    uint64_t camHash;
    uint64_t cachedStaticSig;
    uint32_t dim;
    uint32_t lastUsedFrame;
    bool     allocated;
    bool     hasGpuBackup;
};

struct LocalShadowRecentCam {
    uint64_t camHash;
    uint32_t lastFrame;
    uint32_t stableFrames;
};

struct LocalShadowStaticTelemetry {
    uint64_t faces;
    uint64_t hits;
    uint64_t zeroDynHits;
    uint64_t builds;
    uint64_t movingPasses;
    uint64_t aborts;
    uint64_t invalidations;
    uint64_t staticSkipped;
    uint64_t dynKept;
    uint64_t staticBuilt;
    uint64_t sp0Remapped;
    uint64_t rejCounts[8];
    uint64_t sampleRejVtbl;
};

struct LocalShadowFullSlot {
    uint64_t camHash;
    uint64_t cachedStaticSig;
    uint32_t dim;
    uint32_t savedFrame;
    uint32_t lastUsedFrame;
    bool     allocated;
    bool     hasGpuBackup;
};

constexpr uint32_t kMaxLocalShadowSlots = 192u;
constexpr uint32_t kMaxLocalFullSlots   = 192u;
constexpr uint32_t kMaxLocalRecentCams  = 256u;
constexpr uint32_t kMaxLocalBuildsPerFrame = 32u;

__attribute__((visibility("hidden"))) constinit uint32_t g_local_static_lock = 0u;
__attribute__((visibility("hidden"))) constinit LocalShadowStaticSlot g_local_static_slots[kMaxLocalShadowSlots] = {};
__attribute__((visibility("hidden"))) constinit LocalShadowFullSlot g_local_full_slots[kMaxLocalFullSlots] = {};
__attribute__((visibility("hidden"))) constinit LocalShadowRecentCam g_local_recent_cams[kMaxLocalRecentCams] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_local_recent_cursor = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_local_static_last_epoch = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_local_builds_frame = 0u;
__attribute__((visibility("hidden"))) constinit uint32_t g_local_builds_count = 0u;
__attribute__((visibility("hidden"))) constinit LocalShadowStaticTelemetry g_local_static_stats = {};
__attribute__((visibility("hidden"))) constinit uint8_t g_local_static_logged = 0u;

static inline void lockLocalStatic() noexcept {
    while (__atomic_exchange_n(&g_local_static_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&g_local_static_lock, __ATOMIC_RELAXED) != 0u) {
            _mm_pause();
        }
    }
}

static inline void unlockLocalStatic() noexcept {
    __atomic_store_n(&g_local_static_lock, 0u, __ATOMIC_RELEASE);
}

struct GxCmdHeader24 {
    uint32_t packedWord;
    uint32_t pad04;
    void*    pPayload;
    uint8_t  bFlag0;
    uint8_t  bFlag1;
    uint8_t  pad12[6];
};
static_assert(sizeof(GxCmdHeader24) == 24);

static inline uint32_t packLocalCmdKey(uint32_t viewIdx, uint32_t passId,
                                       uint32_t subPass, uint32_t phase) noexcept {
    return (viewIdx << 28) | ((passId & 0x3fu) << 22) |
           ((subPass & 0x3fu) << 16) | (phase & 0xffffu);
}

static inline void emitLocalShadowStaticPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                               gx_direct_vk::LocalShadowStaticAction action,
                                               uint32_t slotId, uint32_t dim, uint32_t flags,
                                               uint64_t camHash) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // bFlag1 = 0, bFlag0 = 0 -> serial main-loop packet strictly sorted by (passId, subPass, phase)
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;

    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        const uint64_t packedMeta =
            (static_cast<uint64_t>(static_cast<uint32_t>(action)) & 0xFFULL) |
            ((static_cast<uint64_t>(slotId) & 0xFFULL) << 8) |
            ((static_cast<uint64_t>(dim) & 0xFFFFULL) << 16) |
            (static_cast<uint64_t>(flags) << 32);
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_local_shadow_static_op);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = packedMeta;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = camHash;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitShadowMdiDrawPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                           uint32_t batchId, uint32_t viewIdx, uint32_t dim,
                                           uint32_t flags) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // Serial main-loop packet strictly sorted by (passId, subPass, phase)
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;

    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        const uint64_t packedBatchView =
            static_cast<uint64_t>(batchId) | (static_cast<uint64_t>(viewIdx) << 32);
        const uint64_t packedDimFlags =
            static_cast<uint64_t>(dim) | (static_cast<uint64_t>(flags) << 32);
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_shadow_mdi_draw);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = packedBatchView;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = packedDimFlags;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitSkinShadowMdiDrawPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                               uint64_t snapSeq, uint32_t viewIdx,
                                               uint32_t flags) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // Serial main-loop packet strictly sorted by (passId, subPass, phase)
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;

    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        const uint64_t packedViewFlags =
            static_cast<uint64_t>(viewIdx) | (static_cast<uint64_t>(flags) << 32u);
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_skin_shadow_mdi_draw);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = snapSeq;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = packedViewFlags;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitGbufMdiDrawPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                         uint64_t visMask64, uint64_t packedFrameFlags) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // Serial main-loop packet sorted strictly by (passId=0x3e, subPass=4, phase=1)
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;

    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_gbuf_mdi_draw);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = visMask64;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = packedFrameFlags;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitSkinGbufMdiDrawPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                             uint64_t snapSeq, uint64_t flags) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr || snapSeq == 0ULL) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;
    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_skin_gbuf_mdi_draw);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = snapSeq;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = flags;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitSkinVelMdiDrawPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                            uint64_t snapSeq, uint64_t flags) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr || snapSeq == 0ULL) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // Serial main-loop barrier packet
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;
    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_emit_skin_vel_mdi_draw);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = snapSeq;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = flags;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void emitShadowMdiSkipEndPacket(uint8_t* passCtx, uint32_t subPass, uint32_t phase,
                                              bool clearPass) noexcept {
    using FnAllocPkt  = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnCommitHdr = void (GX_SYSV_ABI *)(void*, const void*);
    auto* fnAlloc  = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fnCommit = reinterpret_cast<FnCommitHdr>(GX_VMA(0x2289ca0ULL));

    void* pCmdQueue = *reinterpret_cast<void**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return;
    }
    passCtx[0x400] = 1u;
    passCtx[0x401] = 1u;
    passCtx[0x402] = 0u;
    passCtx[0x403] = 0u; // Serial main-loop barrier packet
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = subPass;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = phase;

    auto* pPkt = static_cast<uint8_t*>(fnAlloc(pCmdQueue, 4u, 0x18u, 4u));
    const uint8_t bFlag = passCtx[0x401];
    if (pPkt != nullptr) {
        if (bFlag != 0u) {
            GxCmdHeader24 hdr{};
            hdr.packedWord = packLocalCmdKey(
                *reinterpret_cast<const uint32_t*>(passCtx + 0x110),
                *reinterpret_cast<const uint32_t*>(passCtx + 0x114),
                subPass, phase);
            hdr.bFlag0 = 0u;
            hdr.bFlag1 = 0u;
            hdr.pPayload = pPkt;
            fnCommit(pCmdQueue, &hdr);
            passCtx[0x401] = 0u;
        }
        uint8_t* pSlot = pPkt + pPkt[1] + 4u;
        *reinterpret_cast<uint64_t*>(pSlot + 0x00) =
            reinterpret_cast<uintptr_t>(&bb_gx_end_shadow_mdi_skip);
        *reinterpret_cast<uint64_t*>(pSlot + 0x08) = clearPass ? 1ULL : 0ULL;
        *reinterpret_cast<uint64_t*>(pSlot + 0x10) = 0ULL;
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
    } else {
        passCtx[0x400] = 0u;
        passCtx[0x403] = 0u;
        passCtx[0x402] = 0u;
        if (bFlag == 0u) {
            fnAlloc(pCmdQueue, 0xffu, 0u, 4u);
        }
    }
    *reinterpret_cast<uint32_t*>(passCtx + 0x118) = 0u;
    *reinterpret_cast<uint32_t*>(passCtx + 0x11c) = 0u;
}

static inline void flushCmdQueueIfNearlyFull(uint8_t* pCmdQueue) noexcept {
    if (pCmdQueue == nullptr) {
        return;
    }
    auto* buf = *reinterpret_cast<GxCmdHeader24**>(pCmdQueue + 0x70);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
    if (buf == nullptr || count < 32u) {
        return;
    }
    // Insertion sort by packedWord ascending (exact match to sub_2289e50 for <= 64 entries).
    for (uint32_t i = 1u; i < count; ++i) {
        const GxCmdHeader24 cur = buf[i];
        uint32_t j = i;
        while (j > 0u && cur.packedWord < buf[j - 1u].packedWord) {
            buf[j] = buf[j - 1u];
            --j;
        }
        buf[j] = cur;
    }
    void* owner = *reinterpret_cast<void**>(pCmdQueue + 0x00);
    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*, uint32_t)>(GX_VMA(0x228c820ULL))(
        owner, buf, count);
    *reinterpret_cast<void**>(pCmdQueue + 0x70) = nullptr;
    *reinterpret_cast<uint32_t*>(pCmdQueue + 0x78) = 0u;
    *reinterpret_cast<uint32_t*>(pCmdQueue + 0x7c) = 0u;
}

static inline void remapCmdQueueSubPass(uint8_t* pCmdQueue, const void* beforeBuf,
                                        uint32_t beforeCount, uint32_t viewIdx, uint32_t passId,
                                        uint32_t subPassMin, uint32_t subPassMax,
                                        bool& splitAborted, uint64_t& sp0Remapped) noexcept {
    if (pCmdQueue == nullptr) {
        return;
    }
    auto* curBuf = *reinterpret_cast<GxCmdHeader24**>(pCmdQueue + 0x70);
    const uint32_t curCount = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
    if (curBuf == nullptr || curCount == 0u) {
        return;
    }
    // Strictly thread-local check: never compare global owner+0xa0 which is mutated concurrently
    // by all other scene workers! With flushCmdQueueIfNearlyFull flushing at >=32, any single
    // shadow entity (1..4 headers) stays inside the active 64-entry chunk.
    if (beforeBuf != nullptr && (curBuf != beforeBuf || curCount < beforeCount)) {
        splitAborted = true;
        return;
    }
    const uint32_t startIdx = (beforeBuf != nullptr) ? beforeCount : 0u;
    const uint32_t span = subPassMax - subPassMin;
    for (uint32_t i = startIdx; i < curCount; ++i) {
        GxCmdHeader24& h = curBuf[i];
        if (h.bFlag1 != 0u) {
            continue;
        }
        const uint32_t hView = (h.packedWord >> 28) & 0xFu;
        const uint32_t hPass = (h.packedWord >> 22) & 0x3fu;
        if (hView != viewIdx || hPass != passId) {
            continue;
        }
        const uint32_t origSp = (h.packedWord >> 16) & 0x3fu;
        if (origSp == 0x3fu) {
            continue;
        }
        if (origSp == 0u) {
            ++sp0Remapped;
        }
        const uint32_t mappedSp = subPassMin + ((origSp <= span) ? origSp : span);
        h.packedWord = (h.packedWord & ~(0x3fu << 16)) | ((mappedSp & 0x3fu) << 16);
    }
}

static inline uint64_t computeLocalFaceCamHash(const uint8_t* pCam, uint64_t visMask,
                                               uint32_t dim) noexcept {
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(dim) << 32) ^ (visMask & 0x3FULL);
    const auto* f = reinterpret_cast<const uint32_t*>(pCam);
    // 16 matrix floats (+0x00..0x3f) + fovY/nearZ/farZ/vpW/vpH (+0x50..0x63)
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t bits = (f[i] == 0x80000000u) ? 0u : f[i]; // canonicalize -0.0f
        h = mix64(h ^ (static_cast<uint64_t>(bits) + (static_cast<uint64_t>(i) << 32)));
    }
    for (uint32_t i = 20u; i < 25u; ++i) {
        const uint32_t bits = (f[i] == 0x80000000u) ? 0u : f[i];
        h = mix64(h ^ (static_cast<uint64_t>(bits) + (static_cast<uint64_t>(i) << 32)));
    }
    h = mix64(h ^ static_cast<uint64_t>(gx_direct_vk::GetShadowQuality()));
    const auto* ppStageRend =
        reinterpret_cast<uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrStageRendSingleton));
    if (ppStageRend != nullptr) {
        const uint8_t* pStageRend = *ppStageRend;
        if (isSaneGuestPtr(pStageRend)) {
            const uint8_t* pInner = *reinterpret_cast<uint8_t* const*>(pStageRend + 0x10);
            if (isSaneGuestPtr(pInner)) {
                const auto* dg = reinterpret_cast<const uint64_t*>(
                    pInner + gx_csm::kStageRendActiveDrawGroupOff);
                h = mix64(h ^ dg[0]);
                h = mix64(h ^ dg[1]);
                h = mix64(h ^ dg[2]);
                h = mix64(h ^ dg[3]);
            }
        }
    }
    return (h != 0ULL) ? h : 1ULL;
}

static bool tryExecuteLocalShadowSplitPass(uint8_t* selfBytes, uint8_t* visBytes,
                                           uint8_t* passCtx, uint32_t viewIdx,
                                           uint32_t passId) noexcept {
    if (!gx_direct_vk::LocalShadowStaticCacheAllowed() || visBytes == nullptr ||
        passCtx == nullptr ||
        *reinterpret_cast<const uintptr_t*>(visBytes) !=
            GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor) ||
        visBytes[0x12] != 0u) {
        return false;
    }
    // Sealed from sub_22b5b10 (0x22b5b52..0x22b5b6e, 0x22b637c):
    //   - lightEntry = *(pLightQueue + 0x168) + faceIdx * 0x680 (faceIdx in 0..143 via viewIdx 0/8/9)
    //   - lightEntry+0x00..0x84 = face GXCsmCameraParams (camToWorld, fovY=pi/2, nearZ, farZ, vpW, vpH)
    //   - lightEntry+0x378 != 6 -> sub_2266b40 (emits ClearColor+ClearDepth with bFlag1=0 at subPass=0, phase=3)
    const uint8_t* pCam = resolveLocalShadowFaceEntry(viewIdx, passId);
    if (!isSaneGuestPtr(pCam)) {
        return false;
    }
    const uint32_t faceType = *reinterpret_cast<const uint32_t*>(pCam + 0x378);
    const uint32_t vpW = *reinterpret_cast<const uint32_t*>(pCam + 0x5c);
    const uint32_t vpH = *reinterpret_cast<const uint32_t*>(pCam + 0x60);
    const float fovY   = *reinterpret_cast<const float*>(pCam + 0x50);
    if (faceType == 6u || vpW != vpH ||
        (vpW != 512u && vpW != 256u && vpW != 128u && vpW != 64u) ||
        std::fabs(fovY - 1.5707963f) > 0.05f) {
        return false;
    }
    auto* pCmdQueue = *reinterpret_cast<uint8_t**>(passCtx + 0x450);
    if (pCmdQueue == nullptr) {
        return false;
    }

    const uintptr_t bvhLisVtbl  = GX_VMA(gx_csm::kVmaVtblSceneBvhListener);
    const uintptr_t flatLisVtbl = GX_VMA(gx_csm::kVmaVtblFlatListener);
    const uintptr_t bvhAVtbl    = GX_VMA(gx_csm::kVmaVtblBvhTreeA);
    const uintptr_t bvhBVtbl    = GX_VMA(gx_csm::kVmaVtblBvhTreeB);

    void** pBegin = *reinterpret_cast<void***>(selfBytes + 0x18);
    void** pEnd   = *reinterpret_cast<void***>(selfBytes + 0x20);
    // Pre-check that every SceneBvhListener root has a recognized vtable before collecting.
    for (void** it = pBegin; it != pEnd; ++it) {
        void* pListener = *it;
        if (pListener == nullptr) {
            continue;
        }
        const uintptr_t lv = *reinterpret_cast<const uintptr_t*>(pListener);
        if (lv == bvhLisVtbl) {
            auto* lb = static_cast<uint8_t*>(pListener);
            void* pRoot = *reinterpret_cast<void**>(lb + gx_csm::kBvhListenerRootOffset);
            if (pRoot != nullptr) {
                const uintptr_t rv = *reinterpret_cast<const uintptr_t*>(pRoot);
                if (rv != bvhAVtbl && rv != bvhBVtbl) {
                    return false;
                }
                if (rv == bvhBVtbl) {
                    void* pChild = *reinterpret_cast<void**>(
                        static_cast<uint8_t*>(pRoot) + gx_csm::kBvhTreeBChildTreeOffset);
                    if (pChild != nullptr && *reinterpret_cast<const uintptr_t*>(pChild) != bvhAVtbl) {
                        return false;
                    }
                }
            }
        }
    }

    const uint32_t curFrame = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    const uint32_t localFrame = __atomic_load_n(&g_local_shadow_frame, __ATOMIC_RELAXED);

    LocalShadowCollectBuf collect{};
    FastBvhTraverseCtx tc = makeFastBvhTraverseCtx(
        visBytes, gx_csm::kCsmFilterFull, 0u, gx_worker_pool_current_slot(), false, nullptr);
    tc.curFrame = curFrame;
    tc.localCollect = &collect;
    const bool startInside = (*reinterpret_cast<const int32_t*>(visBytes + 0x24) > 0);
    visBytes[0x13] = 1u;

    for (void** it = pBegin; it != pEnd; ++it) {
        void* pListener = *it;
        if (pListener == nullptr) {
            continue;
        }
        const uintptr_t lv = *reinterpret_cast<const uintptr_t*>(pListener);
        if (lv == bvhLisVtbl) {
            auto* lb = static_cast<uint8_t*>(pListener);
            void* pRoot = *reinterpret_cast<void**>(lb + gx_csm::kBvhListenerRootOffset);
            void* pExtra = *reinterpret_cast<void**>(lb + gx_csm::kBvhListenerExtraOffset);
            if (pRoot != nullptr) {
                auto* rb = static_cast<uint8_t*>(pRoot);
                if (*reinterpret_cast<const uintptr_t*>(rb) == bvhBVtbl) {
                    void* pChild = *reinterpret_cast<void**>(rb + gx_csm::kBvhTreeBChildTreeOffset);
                    if (pChild != nullptr) {
                        traverseBvhTreeAFast(tc, static_cast<uint8_t*>(pChild), startInside);
                    }
                    visitBvhNodeLeavesFast(tc, rb, startInside, 0u, 0xFFFFFFFFu);
                } else {
                    traverseBvhTreeAFast(tc, rb, startInside);
                }
            }
            if (pExtra != nullptr) {
                visitImmediateEntityFast(tc, static_cast<uint8_t*>(pExtra) + 0x10, startInside);
            }
        } else if (lv == flatLisVtbl) {
            auto* lb = static_cast<uint8_t*>(pListener);
            if ((*reinterpret_cast<const uint32_t*>(lb + gx_csm::kFlatListenerDrawMaskOffset) &
                 static_cast<uint32_t>(tc.visMask)) == 0u ||
                (*reinterpret_cast<const uint32_t*>(lb + gx_csm::kFlatListenerDrawMaskOffset + 4u) &
                 static_cast<uint32_t>(tc.visMask >> 32)) == 0u) {
                continue;
            }
            void** base = *reinterpret_cast<void***>(lb + gx_csm::kFlatListenerBeginOffset);
            void** endPtr = *reinterpret_cast<void***>(lb + gx_csm::kFlatListenerEndOffset);
            const uint32_t cnt = (endPtr > base) ? static_cast<uint32_t>(endPtr - base) : 0u;
            for (uint32_t i = 0u; i < cnt; ++i) {
                auto* ent = static_cast<uint8_t*>(base[i]);
                const uint64_t m = *reinterpret_cast<const uint64_t*>(ent + 0x20) & tc.visMask;
                if (static_cast<uint32_t>(m) == 0u || static_cast<uint32_t>(m >> 32) == 0u) {
                    continue;
                }
                if (tc.localFilter.active() && !allowLocalShadowCaster(ent, tc.localFilter)) {
                    continue;
                }
                // Frustum-cull FlatListener entities so off-face <Chr>/<Obj> don't force depth copies.
                int32_t visRes = 2;
                if (!tc.disableFrustum && !startInside && tc.frustumTestFn != nullptr) {
                    auto* eVtbl = *reinterpret_cast<void** const*>(ent);
                    const void* aabb =
                        reinterpret_cast<const void* (GX_SYSV_ABI *)(void*)>(eVtbl[0x28 / 8])(ent);
                    if (aabb != nullptr) {
                        visRes = tc.frustumTestFn(tc.pFrustum, aabb);
                        if (visRes == 0) {
                            continue;
                        }
                    }
                }
                if (tc.disableDrawEmit) {
                    continue;
                }
                uint8_t rejReason = 0u;
                const CsmNodeClass cls = classifyCsmCasterNode(ent, curFrame, &rejReason);
                const uint8_t flags = static_cast<uint8_t>((visRes & 3) | 4u);
                if (cls.inStaticSet) {
                    collect.staticXor ^= cls.sigHash;
                    if (collect.staticCount < LocalShadowCollectBuf::kMaxStatic) {
                        const uint32_t idx = collect.staticCount++;
                        collect.staticEnts[idx] = ent;
                        collect.staticFlags[idx] = flags;
                    } else {
                        collect.overflow = true;
                    }
                } else {
                    ++collect.rejCounts[rejReason & 7u];
                    if (collect.dynCount < LocalShadowCollectBuf::kMaxDyn) {
                        const uint32_t idx = collect.dynCount++;
                        collect.dynEnts[idx] = ent;
                        collect.dynFlags[idx] = flags;
                    } else {
                        collect.overflow = true;
                    }
                }
            }
        }
    }

    if (collect.overflow) {
        return false; // Fall back cleanly to stock traversal with zero truncation.
    }

    // Reuse live time-slice & shadow-bisector state fetched once for this face.
    gx_direct_vk::LocalShadowTimeSliceInfo tsInfo{};
    if (tc.localFilter.hasTsInfo) {
        tsInfo = tc.localFilter.tsInfo;
    } else {
        gx_direct_vk::GetLocalShadowTimeSliceInfo(tsInfo);
    }
    const bool shadowBisectBypass = (tsInfo.flags & 4u) != 0u;
    const bool shadowBisectForceLegacy = (tsInfo.flags & 8u) != 0u;
    __atomic_store_n(&g_shadow_bisect_force_legacy, shadowBisectForceLegacy ? 1u : 0u, __ATOMIC_RELAXED);

    uint8_t staticMdiReady[LocalShadowCollectBuf::kMaxStatic] = {};
    uint32_t mdiReadyCount = 0u;
    const bool shadowMdiSkipAllowed =
        !shadowBisectForceLegacy && gx_direct_vk::IsShadowMdiSkipAllowed();
    const uint32_t mdiMode =
        shadowMdiSkipAllowed
            ? 1u
            : ((!shadowBisectForceLegacy && gx_direct_vk::GpuShadowMdiMode() == 2u) ? 2u : 0u);
    if (mdiMode != 0u) {
        for (uint32_t i = 0u; i < collect.staticCount; ++i) {
            const GxMdiSyncResult res = syncStaticEntityForMdi(collect.staticEnts[i]);
            if (res.action != 0u) {
                staticMdiReady[i] = res.action;
                ++mdiReadyCount;
            }
        }
    }

    const uint64_t camHash = computeLocalFaceCamHash(pCam, tc.visMask, vpW);
    const uint64_t staticSig = collect.staticXor ^ mix64(static_cast<uint64_t>(collect.staticCount));
    const uint32_t gpuEpoch = gx_direct_vk::LocalShadowStaticEpoch();
    const uint32_t globalFaceIdx = gx_csm::LocalShadowFaceIndex(viewIdx, passId);
    const uint32_t faceIdx = (globalFaceIdx < gx_csm::kMaxLocalShadowFaces) ? (globalFaceIdx % 6u) : 0u;

    // Staggered ~60 Hz time-slicing eligibility (strict safety guards):
    //   - OFF when BB_LOCAL_SHADOW_TIMESLICE=0, Shadow Bisector active, or FPS < ~87 (stride == 1)
    //   - NEVER time-slice player-held Torch / Hand Lantern or ANY light within <= 4.5 m of player
    bool canTimeSlice = false;
    if (!shadowBisectBypass && tsInfo.stride > 1u && (tsInfo.flags & 1u) != 0u) {
        const auto* eye = reinterpret_cast<const float*>(pCam + 0x3b0u + 0x80u);
        const float pdx = eye[0] - tsInfo.player_pos[0];
        const float pdy = eye[1] - tsInfo.player_pos[1];
        const float pdz = eye[2] - tsInfo.player_pos[2];
        const float dPlayerSq = pdx * pdx + pdy * pdy + pdz * pdz;
        bool isPlayerTorch = false;
        if ((tsInfo.flags & gx_csm::kLocalShadowFlagHasPlayerTorch) != 0u) {
            const float tdx = eye[0] - tsInfo.player_torch_pos[0];
            const float tdy = eye[1] - tsInfo.player_torch_pos[1];
            const float tdz = eye[2] - tsInfo.player_torch_pos[2];
            isPlayerTorch = ((tdx * tdx + tdy * tdy + tdz * tdz) <= (0.65f * 0.65f));
        }
        const bool isHandLanternFace =
            tc.localFilter.skipLanternCarrier ||
            gx_csm::IsHandLanternShadowFace(tsInfo.flags, eye, tsInfo.player_lantern_pos);
        canTimeSlice = (!isPlayerTorch && !isHandLanternFace && dPlayerSq > (4.5f * 4.5f));
    }

    auto emitEntity = [&](uint8_t* ent, uint8_t flags) noexcept {
        auto* eVtbl = *reinterpret_cast<void** const*>(ent);
        if ((flags & 4u) != 0u) {
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(eVtbl[0x18 / 8])(ent, visBytes);
        } else {
            if (!tc.disableFrustum) {
                *reinterpret_cast<int32_t*>(passCtx + 0x490) = static_cast<int32_t>(flags & 3u);
            }
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(eVtbl[0x10 / 8])(ent, passCtx);
        }
    };

    enum class Decision : uint32_t { FullHit, Hit, Build, Normal };
    Decision decision = Decision::Normal;
    uint32_t chosenSlot = 0u;
    uint32_t chosenFullSlot = 0u;
    bool wantSaveFull = false;

    auto allocLocalFullSlotLocked = [&](int existingFullIdx) noexcept -> int {
        if (existingFullIdx >= 0) {
            auto& fs = g_local_full_slots[existingFullIdx];
            fs.lastUsedFrame = localFrame;
            fs.dim = vpW;
            fs.hasGpuBackup = false;
            return existingFullIdx;
        }
        int freeFull = -1;
        int lruFull = -1;
        uint32_t bestFullAge = 0u;
        for (uint32_t i = 0u; i < kMaxLocalFullSlots; ++i) {
            if (!g_local_full_slots[i].allocated) {
                freeFull = static_cast<int>(i);
                break;
            }
            const uint32_t age = localFrame - g_local_full_slots[i].lastUsedFrame;
            if (age >= 2u && age > bestFullAge) {
                bestFullAge = age;
                lruFull = static_cast<int>(i);
            }
        }
        const int picked = (freeFull >= 0) ? freeFull : lruFull;
        if (picked >= 0) {
            g_local_full_slots[picked] = {
                camHash, 0ULL, vpW, 0u, localFrame, true, false
            };
        }
        return picked;
    };

    lockLocalStatic();
    if (g_local_static_last_epoch != gpuEpoch) {
        g_local_static_last_epoch = gpuEpoch;
        for (auto& s : g_local_static_slots) {
            s = {};
        }
        for (auto& fs : g_local_full_slots) {
            fs = {};
        }
        for (auto& r : g_local_recent_cams) {
            r = {};
        }
        ++g_local_static_stats.invalidations;
    }
    if (g_local_builds_frame != localFrame) {
        g_local_builds_frame = localFrame;
        g_local_builds_count = 0u;
    }

    int matchSlot = -1;
    for (uint32_t i = 0u; i < kMaxLocalShadowSlots; ++i) {
        if (g_local_static_slots[i].allocated && g_local_static_slots[i].camHash == camHash) {
            matchSlot = static_cast<int>(i);
            break;
        }
    }
    int fullMatch = -1;
    for (uint32_t i = 0u; i < kMaxLocalFullSlots; ++i) {
        if (g_local_full_slots[i].allocated && g_local_full_slots[i].camHash == camHash) {
            fullMatch = static_cast<int>(i);
            break;
        }
    }
    const bool fullValidFresh =
        (fullMatch >= 0 && g_local_full_slots[fullMatch].hasGpuBackup &&
         g_local_full_slots[fullMatch].dim == vpW &&
         g_local_full_slots[fullMatch].cachedStaticSig == staticSig &&
         (localFrame - g_local_full_slots[fullMatch].savedFrame) > 0u &&
         (localFrame - g_local_full_slots[fullMatch].savedFrame) < tsInfo.stride);

    if (shadowBisectBypass) {
        // Live Draw Call Bisector on Shadow Passes: bypass LocalShadowStaticCache & FullFaceCache
        // without churning VMA cache allocations so every shadow face renders fresh every frame.
        decision = Decision::Normal;
        wantSaveFull = false;
    } else if (collect.staticCount == 0u && collect.dynCount == 0u) {
        // Completely empty face (0 static + 0 dyn): skip all caching (clear is free).
        if (matchSlot >= 0) {
            g_local_static_slots[matchSlot].hasGpuBackup = false;
            g_local_static_slots[matchSlot].allocated = false;
        }
        if (fullMatch >= 0) {
            g_local_full_slots[fullMatch].hasGpuBackup = false;
            g_local_full_slots[fullMatch].allocated = false;
        }
        decision = Decision::Normal;
    } else if (matchSlot >= 0 && collect.staticCount > 0u) {
        auto& s = g_local_static_slots[matchSlot];
        s.lastUsedFrame = localFrame;
        chosenSlot = static_cast<uint32_t>(matchSlot);
        if (s.hasGpuBackup && s.dim == vpW && s.cachedStaticSig == staticSig) {
            if (canTimeSlice && collect.dynCount > 0u) {
                const bool updateFaceNow = (((localFrame + faceIdx) % tsInfo.stride) == 0u);
                if (!updateFaceNow && fullValidFresh) {
                    decision = Decision::FullHit;
                    chosenFullSlot = static_cast<uint32_t>(fullMatch);
                    g_local_full_slots[fullMatch].lastUsedFrame = localFrame;
                } else {
                    decision = Decision::Hit;
                    const int fslot = allocLocalFullSlotLocked(fullMatch);
                    if (fslot >= 0) {
                        chosenFullSlot = static_cast<uint32_t>(fslot);
                        wantSaveFull = true;
                    }
                }
            } else {
                decision = Decision::Hit;
            }
        } else {
            // Static signature changed (e.g. broken urn/bottle or promoted Obj): rebuild immediately (0-frame lag).
            s.hasGpuBackup = false;
            s.dim = vpW;
            if (fullMatch >= 0) {
                g_local_full_slots[fullMatch].hasGpuBackup = false;
            }
            decision = Decision::Build;
            ++g_local_builds_count;
            if (canTimeSlice && collect.dynCount > 0u) {
                const int fslot = allocLocalFullSlotLocked(fullMatch);
                if (fslot >= 0) {
                    chosenFullSlot = static_cast<uint32_t>(fslot);
                    wantSaveFull = true;
                }
            }
        }
    } else if (canTimeSlice && fullValidFresh) {
        // Moving enemy torch (> 4.5 m) or freshly spawned distant light on an intermediate hold frame:
        // replay cached full color face (0 static draws, 0 skinned draws, 0 ShadowMdi, 0 ClearDepth)
        // WITHOUT promoting the moving torch into the heavy static color+depth cache!
        decision = Decision::FullHit;
        chosenFullSlot = static_cast<uint32_t>(fullMatch);
        g_local_full_slots[fullMatch].lastUsedFrame = localFrame;
    } else {
        if (matchSlot >= 0 && collect.staticCount == 0u) {
            g_local_static_slots[matchSlot].hasGpuBackup = false;
            g_local_static_slots[matchSlot].allocated = false;
        }
        // Check recent stationary camera ring so moving lights (sprinting Torch / patrolling enemies)
        // never waste static backing slots.
        bool promotedToBuild = false;
        if (collect.staticCount > 0u) {
            int recentIdx = -1;
            for (uint32_t i = 0u; i < kMaxLocalRecentCams; ++i) {
                if (g_local_recent_cams[i].camHash == camHash) {
                    recentIdx = static_cast<int>(i);
                    break;
                }
            }
            bool isStationary = false;
            if (recentIdx >= 0) {
                auto& r = g_local_recent_cams[recentIdx];
                const uint32_t delta = localFrame - r.lastFrame;
                if (delta >= 1u && delta <= 4u) {
                    ++r.stableFrames;
                } else if (delta > 4u) {
                    r.stableFrames = 0u;
                }
                r.lastFrame = localFrame;
                isStationary = (r.stableFrames >= 1u);
            } else {
                const uint32_t w = g_local_recent_cursor++ & (kMaxLocalRecentCams - 1u);
                g_local_recent_cams[w] = {camHash, localFrame, 0u};
            }

            if (isStationary && g_local_builds_count < kMaxLocalBuildsPerFrame) {
                int freeSlot = -1;
                int lruSlot = -1;
                uint32_t bestAge = 0u;
                for (uint32_t i = 0u; i < kMaxLocalShadowSlots; ++i) {
                    if (!g_local_static_slots[i].allocated) {
                        freeSlot = static_cast<int>(i);
                        break;
                    }
                    const uint32_t age = localFrame - g_local_static_slots[i].lastUsedFrame;
                    if (age >= 2u && age > bestAge) {
                        bestAge = age;
                        lruSlot = static_cast<int>(i);
                    }
                }
                const int allocSlot = (freeSlot >= 0) ? freeSlot : lruSlot;
                if (allocSlot >= 0) {
                    chosenSlot = static_cast<uint32_t>(allocSlot);
                    g_local_static_slots[allocSlot] = {
                        camHash, 0ULL, vpW, localFrame, true, false
                    };
                    decision = Decision::Build;
                    ++g_local_builds_count;
                    promotedToBuild = true;
                }
            }
        }
        if (canTimeSlice && (!promotedToBuild || collect.dynCount > 0u)) {
            const int fslot = allocLocalFullSlotLocked(fullMatch);
            if (fslot >= 0) {
                chosenFullSlot = static_cast<uint32_t>(fslot);
                wantSaveFull = true;
            }
        }
    }

    ++g_local_static_stats.faces;
    for (uint32_t r = 1u; r < 8u; ++r) {
        g_local_static_stats.rejCounts[r] += collect.rejCounts[r];
    }
    if (g_local_static_stats.sampleRejVtbl == 0ULL && collect.sampleRejVtbl != 0ULL) {
        g_local_static_stats.sampleRejVtbl = collect.sampleRejVtbl;
    }
    if (decision == Decision::FullHit) {
        ++g_local_static_stats.hits;
        ++g_local_static_stats.zeroDynHits;
        g_local_static_stats.staticSkipped += collect.staticCount;
    } else if (decision == Decision::Hit) {
        ++g_local_static_stats.hits;
        if (collect.dynCount == 0u) {
            ++g_local_static_stats.zeroDynHits;
        }
        g_local_static_stats.staticSkipped += collect.staticCount;
        g_local_static_stats.dynKept += collect.dynCount;
    } else if (decision == Decision::Build) {
        ++g_local_static_stats.builds;
        g_local_static_stats.staticBuilt += collect.staticCount;
        g_local_static_stats.dynKept += collect.dynCount;
    } else {
        ++g_local_static_stats.movingPasses;
    }

    uint64_t logSnap[19] = {};
    bool shouldLog = false;
    if ((g_local_static_logged == 0u && g_local_static_stats.faces >= 1800ULL) ||
        (g_local_static_logged == 1u && g_local_static_stats.faces >= 10000ULL)) {
        ++g_local_static_logged;
        logSnap[0]  = g_local_static_stats.faces;
        logSnap[1]  = g_local_static_stats.hits;
        logSnap[2]  = g_local_static_stats.zeroDynHits;
        logSnap[3]  = g_local_static_stats.builds;
        logSnap[4]  = g_local_static_stats.movingPasses;
        logSnap[5]  = g_local_static_stats.aborts;
        logSnap[6]  = g_local_static_stats.invalidations;
        logSnap[7]  = g_local_static_stats.staticSkipped;
        logSnap[8]  = g_local_static_stats.dynKept;
        logSnap[9]  = g_local_static_stats.staticBuilt;
        logSnap[10] = g_local_static_stats.sp0Remapped;
        for (uint32_t r = 1u; r < 8u; ++r) {
            logSnap[10u + r] = g_local_static_stats.rejCounts[r];
        }
        logSnap[18] = g_local_static_stats.sampleRejVtbl;
        shouldLog = true;
    }
    unlockLocalStatic();

    if (shouldLog) {
        gx_direct_vk::LogLocalShadowStaticStats(logSnap);
    }

    if (decision == Decision::FullHit) {
        // Color-only FullFaceCache replay: replaces ClearColor, skips ClearDepth, ShadowMdi & all draws!
        emitLocalShadowStaticPacket(passCtx, 0u, 2u,
                                    gx_direct_vk::LocalShadowStaticAction::LoadFull,
                                    chosenFullSlot, vpW, 0u, camHash);
        return true;
    }

    const uint32_t passViewIdx = viewIdx;
    const uint32_t passSlot = gx_csm::ShadowPassSlotIndex(passViewIdx, passId);
    auto armLocalSkinShadowView = [&](uint64_t& outSeq, uint32_t& outViewIdx) noexcept -> bool {
        outSeq = 0ULL;
        outViewIdx = 0u;
        if (!gx_csm::IsLocalShadowViewPass(passViewIdx, passId) ||
            passSlot >= gx_csm::kMaxShadowPassSlots || collect.dynCount == 0u ||
            !gx_direct_vk::GpuSkinShadowActive()) {
            return false;
        }
        const uint8_t* pCullVol = pCam + 0x3b0u;
        const float farZ = *reinterpret_cast<const float*>(pCam + 0x58u);
        if (!(farZ > 1e-4f && std::isfinite(farZ))) {
            return false;
        }
        const auto* eye = reinterpret_cast<const float*>(pCullVol + 0x80u);
        gx_csm::GxGpuSkinShadowViewDesc sv{};
        std::memcpy(sv.vp_row0, pCullVol + 0xd0u, 16u);
        std::memcpy(sv.vp_row1, pCullVol + 0xe0u, 16u);
        std::memcpy(sv.vp_row2, pCullVol + 0xf0u, 16u);
        std::memcpy(sv.vp_row3, pCullVol + 0xc0u, 16u);
        sv.eye_inv_far[0] = eye[0];
        sv.eye_inv_far[1] = eye[1];
        sv.eye_inv_far[2] = eye[2];
        sv.eye_inv_far[3] = 1.0f / farZ;
        sv.depth_bias_const = 0.0f;
        sv.depth_bias_slope = 0.0f;
        sv.viewport_dim = vpW;
        sv.pass_id = passSlot;
        sv.cascade_idx = 0u;
        sv.kind = 0u; // LocalShadow
        return gx_direct_vk::GpuSkinShadowBeginView(&sv, outSeq, outViewIdx) && outSeq != 0ULL;
    };

    if (decision == Decision::Hit) {
        const uint32_t loadFlags = (collect.dynCount > 0u) ? 1u : 0u;
        emitLocalShadowStaticPacket(passCtx, 0u, 2u,
                                    gx_direct_vk::LocalShadowStaticAction::LoadStatic,
                                    chosenSlot, vpW, loadFlags, camHash);
        bool hitAborted = false;
        uint64_t localSp0 = 0ULL;
        uint64_t hitSkinSeq = 0ULL;
        uint32_t hitSkinViewIdx = 0u;
        const bool hitSkinArmed = armLocalSkinShadowView(hitSkinSeq, hitSkinViewIdx);
        for (uint32_t i = 0u; i < collect.dynCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passViewIdx, passId,
                                 1u, 0x3du, hitAborted, localSp0);
        }
        if (hitSkinArmed) {
            if (gx_direct_vk::GpuSkinShadowEndView(passSlot, hitSkinViewIdx) > 0u) {
                emitSkinShadowMdiDrawPacket(passCtx, 0u, 6u, hitSkinSeq, hitSkinViewIdx,
                                            vpW & 0xFFFFu);
            }
        }
        if (void* pDynInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            if (!bb_gx_flush_instancing_sync(pDynInst, passCtx, 1u, 0x3du)) {
                hitAborted = true;
            }
            destroyAndFreeInstancingManager(pDynInst);
            *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
        }
        if (wantSaveFull && !hitAborted) {
            emitLocalShadowStaticPacket(passCtx, 0x3eu, 0u,
                                        gx_direct_vk::LocalShadowStaticAction::SaveFull,
                                        chosenFullSlot, vpW, 0u, camHash);
        }
        if (localSp0 != 0ULL || wantSaveFull) {
            lockLocalStatic();
            g_local_static_stats.sp0Remapped += localSp0;
            if (wantSaveFull && g_local_full_slots[chosenFullSlot].allocated &&
                g_local_full_slots[chosenFullSlot].camHash == camHash) {
                if (!hitAborted) {
                    g_local_full_slots[chosenFullSlot].cachedStaticSig = staticSig;
                    g_local_full_slots[chosenFullSlot].savedFrame = localFrame;
                    g_local_full_slots[chosenFullSlot].hasGpuBackup = true;
                } else {
                    g_local_full_slots[chosenFullSlot].hasGpuBackup = false;
                }
            }
            unlockLocalStatic();
        }
        return true;
    }

    // Phase 2A: Enqueue this face into the frame's batched `shadow_cull.comp` wave when GPU MDI
    // is active (`BB_GPU_SHADOW_MDI=1`) and at least one PureOpaque static caster is GPU-ready.
    bool mdiActiveOnFace = false;
    uint32_t mdiBatchId = 0u;
    uint32_t mdiViewIdx = 0u;
    if (mdiMode == 1u && mdiReadyCount > 0u &&
        decision != Decision::Hit && decision != Decision::FullHit) {
        const uint8_t* pCullVol = pCam + 0x3b0u; // Populated by sub_2291c30 before this pass
        const float farZ = *reinterpret_cast<const float*>(pCam + 0x58u);
        if (farZ > 1e-4f && std::isfinite(farZ)) {
            gx_csm::GxShadowMdiViewSubmit vsub{};
            // Negate game's outward-pointing world planes (+0x160..+0x1bf) -> inward-pointing normals.
            for (uint32_t p = 0u; p < 6u; ++p) {
                const auto* pl = reinterpret_cast<const float*>(pCullVol + 0x160u + p * 0x10u);
                vsub.cull.frustum_planes[p][0] = -pl[0];
                vsub.cull.frustum_planes[p][1] = -pl[1];
                vsub.cull.frustum_planes[p][2] = -pl[2];
                vsub.cull.frustum_planes[p][3] = -pl[3];
            }
            const auto* eye = reinterpret_cast<const float*>(pCullVol + 0x80u);
            vsub.cull.light_pos_range[0] = eye[0];
            vsub.cull.light_pos_range[1] = eye[1];
            vsub.cull.light_pos_range[2] = eye[2];
            vsub.cull.light_pos_range[3] = farZ;

            uint32_t vflags = fillActiveShadowDrawGroup(vsub.cull.active_draw_group);
            if (tc.localFilter.filterLocalBit0) {
                vflags |= (1u << 3); // kCullViewFlagFilterLocalBit0 (exact isLocalShadowSolidCasterEntity parity)
            }
            float lodCamPos[3]{0.0f, 0.0f, 0.0f};
            float lodCamScale = 1.0f;
            int32_t lodGlobalBias = 0;
            if (readMainCamLodParams(lodCamPos, lodCamScale, lodGlobalBias)) {
                vflags |= (1u << 5); // kCullViewFlagGpuLod
            }
            vsub.cull.vis_mask64 = tc.visMask;
            vsub.cull.view_flags = vflags;
            vsub.cull.min_angular_rad = 0.0f; // Exact 1:1 parity on initial 2A rollout
            vsub.cull.local_cull_scale_sq = tc.localFilter.cullScaleSq;
            vsub.cull.global_lod_bias = lodGlobalBias;
            vsub.cull.lod_cam_xyz_dist_scale[0] = lodCamPos[0];
            vsub.cull.lod_cam_xyz_dist_scale[1] = lodCamPos[1];
            vsub.cull.lod_cam_xyz_dist_scale[2] = lodCamPos[2];
            vsub.cull.lod_cam_xyz_dist_scale[3] = lodCamScale;
            vsub.cull.lod_dist_scale = 1.0f;
            vsub.cull.draw_dist_scale = 1.0f;

            // Camera-relative ViewProj: rows 0..2 = viewProj[0..2] (+0xd0..+0xff), row 3 = proj[3] (+0xc0).
            std::memcpy(vsub.vp_row0, pCullVol + 0xd0u, 16u);
            std::memcpy(vsub.vp_row1, pCullVol + 0xe0u, 16u);
            std::memcpy(vsub.vp_row2, pCullVol + 0xf0u, 16u);
            std::memcpy(vsub.vp_row3, pCullVol + 0xc0u, 16u);
            vsub.eye_inv_far[0] = eye[0];
            vsub.eye_inv_far[1] = eye[1];
            vsub.eye_inv_far[2] = eye[2];
            vsub.eye_inv_far[3] = 1.0f / farZ;
            vsub.viewport_dim = vpW;
            vsub.pass_kind = 0u; // LocalShadow (VSM/PCSS)
            vsub.depth_bias_const = 0.0f;
            vsub.depth_bias_slope = 0.0f;

            if (gx_direct_vk::StaticMeshEnqueueCullView(localFrame, &vsub, mdiBatchId, mdiViewIdx) &&
                mdiBatchId != 0u) {
                mdiActiveOnFace = true;
            }
        }
    }

    if (decision == Decision::Build) {
        bool splitAborted = false;
        uint64_t localSp0 = 0ULL;
        emitLocalShadowStaticPacket(passCtx, 0u, 2u,
                                    gx_direct_vk::LocalShadowStaticAction::BeginBuild,
                                    chosenSlot, vpW, 0u, camHash);
        if (mdiActiveOnFace) {
            // Strictly after ClearColor+ClearDepth (0, 3) and before fallback static draws (1..0x1e) & SaveStatic (0x1f, 0).
            emitShadowMdiDrawPacket(passCtx, 0u, 4u, mdiBatchId, mdiViewIdx, vpW, 1u);
        }

        // Phase 1: Static casters in subPass [1..0x1e] (PureOpaque skipped here; MixedMdi opaque submeshes skipped on Render Thread)
        for (uint32_t i = 0u; i < collect.staticCount; ++i) {
            const uint8_t mAct = mdiActiveOnFace ? staticMdiReady[i] : 0u;
            if (mAct == 1u) {
                continue;
            }
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.staticEnts[i], collect.staticFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passViewIdx, passId,
                                 1u, 0x1eu, splitAborted, localSp0);
        }
        if (void* pStaticInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            if (!bb_gx_flush_instancing_sync(pStaticInst, passCtx, 1u, 0x1eu)) {
                splitAborted = true;
            }
            // CRITICAL: Reset InstancingManager IN-PLACE instead of freeing & nulling +0x858!
            // GXPassContext ctor (0x22d5195..0x22d51c4) allocates +0x858 up front, and model/Chr
            // emitters silently drop all draws if *(passCtx + 0x858) == nullptr during Phase 3!
            resetInstancingManagerInPlace(pStaticInst);
        }

        // Phase 2: Snapshot static (color + depth) at (subPass=0x1f, phase=0)
        // SaveStatic also flushes skipped submesh telemetry; dynamic [0x20..0x3d] stays excluded by maxSubPass=0x1e.
        if (!splitAborted) {
            emitLocalShadowStaticPacket(passCtx, 0x1fu, 0u,
                                        gx_direct_vk::LocalShadowStaticAction::SaveStatic,
                                        chosenSlot, vpW, 0u, camHash);
        } else if (mdiActiveOnFace) {
            emitShadowMdiSkipEndPacket(passCtx, 0x1fu, 0u, /*clearPass=*/false);
        }

        // Phase 3: Dynamic casters in subPass [0x20..0x3d]
        // Arm strictly AFTER SaveStatic (0x1f, 0) so moving characters are NEVER baked into static cache!
        uint64_t buildSkinSeq = 0ULL;
        uint32_t buildSkinViewIdx = 0u;
        const bool buildSkinArmed = armLocalSkinShadowView(buildSkinSeq, buildSkinViewIdx);
        for (uint32_t i = 0u; i < collect.dynCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passViewIdx, passId,
                                 0x20u, 0x3du, splitAborted, localSp0);
        }
        if (buildSkinArmed) {
            if (gx_direct_vk::GpuSkinShadowEndView(passSlot, buildSkinViewIdx) > 0u) {
                emitSkinShadowMdiDrawPacket(passCtx, 0x1fu, 1u, buildSkinSeq, buildSkinViewIdx,
                                            vpW & 0xFFFFu);
            }
        }
        if (void* pDynInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            if (!bb_gx_flush_instancing_sync(pDynInst, passCtx, 0x20u, 0x3du)) {
                splitAborted = true;
            }
            destroyAndFreeInstancingManager(pDynInst);
            *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
        }

        if (wantSaveFull && !splitAborted) {
            emitLocalShadowStaticPacket(passCtx, 0x3eu, 0u,
                                        gx_direct_vk::LocalShadowStaticAction::SaveFull,
                                        chosenFullSlot, vpW, 0u, camHash);
        }

        lockLocalStatic();
        g_local_static_stats.sp0Remapped += localSp0;
        if (!splitAborted && g_local_static_slots[chosenSlot].allocated &&
            g_local_static_slots[chosenSlot].camHash == camHash) {
            g_local_static_slots[chosenSlot].cachedStaticSig = staticSig;
            g_local_static_slots[chosenSlot].hasGpuBackup = true;
        } else if (splitAborted) {
            ++g_local_static_stats.aborts;
            if (g_local_static_slots[chosenSlot].camHash == camHash) {
                g_local_static_slots[chosenSlot].hasGpuBackup = false;
            }
        }
        if (wantSaveFull && g_local_full_slots[chosenFullSlot].allocated &&
            g_local_full_slots[chosenFullSlot].camHash == camHash) {
            if (!splitAborted) {
                g_local_full_slots[chosenFullSlot].cachedStaticSig = staticSig;
                g_local_full_slots[chosenFullSlot].savedFrame = localFrame;
                g_local_full_slots[chosenFullSlot].hasGpuBackup = true;
            } else {
                g_local_full_slots[chosenFullSlot].hasGpuBackup = false;
            }
        }
        unlockLocalStatic();
        return true;
    }

    // Normal full pass (moving light, brand-new face, or empty static face)
    if (mdiActiveOnFace) {
        emitShadowMdiDrawPacket(passCtx, 0u, 4u, mdiBatchId, mdiViewIdx, vpW, 0u);
        emitShadowMdiSkipEndPacket(passCtx, 0x3fu, 0u, /*clearPass=*/false);
    } else if (gx_direct_vk::GpuShadowMdiMode() == 1u) {
        emitShadowMdiSkipEndPacket(passCtx, 0u, 4u, /*clearPass=*/true);
    }
    if (wantSaveFull) {
        bool saveFullAborted = false;
        uint64_t localSp0 = 0ULL;
        for (uint32_t i = 0u; i < collect.staticCount; ++i) {
            const uint8_t mAct = mdiActiveOnFace ? staticMdiReady[i] : 0u;
            if (mAct == 1u) {
                continue;
            }
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.staticEnts[i], collect.staticFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passViewIdx, passId,
                                 1u, 0x3du, saveFullAborted, localSp0);
        }
        uint64_t normSkinSeq = 0ULL;
        uint32_t normSkinViewIdx = 0u;
        const bool normSkinArmed = armLocalSkinShadowView(normSkinSeq, normSkinViewIdx);
        for (uint32_t i = 0u; i < collect.dynCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passViewIdx, passId,
                                 1u, 0x3du, saveFullAborted, localSp0);
        }
        if (normSkinArmed) {
            if (gx_direct_vk::GpuSkinShadowEndView(passSlot, normSkinViewIdx) > 0u) {
                emitSkinShadowMdiDrawPacket(passCtx, 0u, 6u, normSkinSeq, normSkinViewIdx,
                                            vpW & 0xFFFFu);
            }
        }
        if (void* pInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            if (!bb_gx_flush_instancing_sync(pInst, passCtx, 1u, 0x3du)) {
                saveFullAborted = true;
            }
            destroyAndFreeInstancingManager(pInst);
            *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
        }
        if (!saveFullAborted) {
            emitLocalShadowStaticPacket(passCtx, 0x3eu, 0u,
                                        gx_direct_vk::LocalShadowStaticAction::SaveFull,
                                        chosenFullSlot, vpW, 0u, camHash);
        }
        lockLocalStatic();
        g_local_static_stats.sp0Remapped += localSp0;
        if (g_local_full_slots[chosenFullSlot].allocated &&
            g_local_full_slots[chosenFullSlot].camHash == camHash) {
            if (!saveFullAborted) {
                g_local_full_slots[chosenFullSlot].cachedStaticSig = staticSig;
                g_local_full_slots[chosenFullSlot].savedFrame = localFrame;
                g_local_full_slots[chosenFullSlot].hasGpuBackup = true;
            } else {
                g_local_full_slots[chosenFullSlot].hasGpuBackup = false;
            }
        }
        unlockLocalStatic();
        return true;
    }
    for (uint32_t i = 0u; i < collect.staticCount; ++i) {
        const uint8_t mAct = mdiActiveOnFace ? staticMdiReady[i] : 0u;
        if (mAct == 1u) {
            continue;
        }
        emitEntity(collect.staticEnts[i], collect.staticFlags[i]);
    }
    uint64_t plainSkinSeq = 0ULL;
    uint32_t plainSkinViewIdx = 0u;
    const bool plainSkinArmed = armLocalSkinShadowView(plainSkinSeq, plainSkinViewIdx);
    for (uint32_t i = 0u; i < collect.dynCount; ++i) {
        emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
    }
    if (plainSkinArmed) {
        if (gx_direct_vk::GpuSkinShadowEndView(passSlot, plainSkinViewIdx) > 0u) {
            emitSkinShadowMdiDrawPacket(passCtx, 0u, 6u, plainSkinSeq, plainSkinViewIdx,
                                        vpW & 0xFFFFu);
        }
    }
    return true;
}

static void invokeBvhListenerWithCsmFilter(void* pListener, void* pVisitor,
                                           uint32_t csmFilterMode, uint32_t csmCascadeIdx) {
    const uintptr_t lisVtblAddr = pListener ? *reinterpret_cast<const uintptr_t*>(pListener) : 0ULL;
    const bool isBvhLis = (lisVtblAddr == GX_VMA(gx_csm::kVmaVtblSceneBvhListener));
    const bool isFlatLis = (lisVtblAddr == GX_VMA(gx_csm::kVmaVtblFlatListener));
    const bool filterBvh =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterFullMdi &&
         csmCascadeIdx < 4u &&
         pListener != nullptr && pVisitor != nullptr &&
         (isBvhLis || isFlatLis));
    const uintptr_t origVtbl = pVisitor ? *reinterpret_cast<const uintptr_t*>(pVisitor) : 0ULL;
    const bool hookImmediate =
        filterBvh && (origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
    bool hookGbufMainImmediate = false;
    if (!filterBvh && !hookImmediate && gx_direct_vk::GpuGbufMdiMode() != 0u &&
        pVisitor != nullptr && origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor)) {
        const uint8_t* visPassCtx =
            *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(pVisitor) + 0x80);
        if (isSaneGuestPtr(visPassCtx) &&
            *reinterpret_cast<const uint32_t*>(visPassCtx + 0x114) == 0x3eu &&
            *reinterpret_cast<const uint32_t*>(visPassCtx + 0x110) == 0u) {
            hookGbufMainImmediate = true;
        }
    }
    const uint32_t workerSlot = gx_worker_pool_current_slot();
    const bool nestedParPossible =
        (*reinterpret_cast<const uint8_t*>(GX_VMA(0x513ad1bULL)) == 0u);

    if (hookImmediate) {
        initCsmShadowVtablesOnce();
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            if (nestedParPossible) {
                for (uint32_t s = 0u; s < 16u; ++s) {
                    g_csm_worker_accum[s] = {};
                }
            } else {
                g_csm_worker_accum[workerSlot] = {};
            }
        }
        const uint32_t slot = csmShadowVtblSlot(csmFilterMode, csmCascadeIdx);
        *reinterpret_cast<const void**>(pVisitor) = &g_csm_shadow_vtbl[slot][0];
    } else if (hookGbufMainImmediate) {
        initCsmShadowVtablesOnce();
        *reinterpret_cast<const void**>(pVisitor) = &g_gbuf_main_immediate_vtbl[0];
    }

    void* lisVtbl = *reinterpret_cast<void**>(pListener);
    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(static_cast<uint8_t*>(lisVtbl) + 0x10))(pListener, pVisitor);

    if (hookGbufMainImmediate) {
        *reinterpret_cast<uintptr_t*>(pVisitor) = origVtbl;
    } else if (hookImmediate) {
        *reinterpret_cast<uintptr_t*>(pVisitor) = origVtbl;
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
            csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            uint64_t sx = 0ULL, sc = 0ULL, sk = 0ULL, dc = 0ULL;
            if (nestedParPossible) {
                for (uint32_t s = 0u; s < 16u; ++s) {
                    sx ^= g_csm_worker_accum[s].staticXor;
                    sc += g_csm_worker_accum[s].staticCount;
                    sk += g_csm_worker_accum[s].skipCount;
                    dc += g_csm_worker_accum[s].dynCount;
                }
            } else {
                sx = g_csm_worker_accum[workerSlot].staticXor;
                sc = g_csm_worker_accum[workerSlot].staticCount;
                sk = g_csm_worker_accum[workerSlot].skipCount;
                dc = g_csm_worker_accum[workerSlot].dynCount;
            }
            if (isBvhLis) {
                commitCsmStaticSignature(csmFilterMode, csmCascadeIdx, sx, sc, sk, dc);
            } else if (csmFilterMode == gx_csm::kCsmFilterStaticOnly) {
                __atomic_fetch_add(&g_csm_stat_static_built, sc, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_csm_stat_static_built_total, sc, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&g_csm_stat_static_skipped, sk, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_csm_stat_dyn_kept, dc, __ATOMIC_RELAXED);
            }
        }
    } else if (filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterCsmVisitorJobList(pVisitor, csmFilterMode, csmCascadeIdx);
    } else if (!filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterGbufVisitorJobList(pVisitor);
    }
}

static inline void removePointerFromVector(uint8_t* pVecObj, void* targetPtr, size_t beginOff = 0x08, size_t endOff = 0x10) {
    if (pVecObj == nullptr) {
        return;
    }
    void** pBegin = *reinterpret_cast<void***>(pVecObj + beginOff);
    void** pEnd = *reinterpret_cast<void***>(pVecObj + endOff);
    void** pCur = pBegin;
    while (pCur != pEnd) {
        void** pNext = pCur + 1;
        if (*pCur == targetPtr) {
            size_t tailBytes = reinterpret_cast<uint8_t*>(pEnd) - reinterpret_cast<uint8_t*>(pNext);
            if (tailBytes > 0) {
                std::memmove(pCur, pNext, tailBytes);
            }
            *reinterpret_cast<uint8_t**>(pVecObj + endOff) -= 8;
            break;
        }
        pCur = pNext;
    }
}

static inline void releaseRefCountOnlySlot(uint8_t* pOwner, size_t slotOffset) {
    uint8_t* pObj = *reinterpret_cast<uint8_t**>(pOwner + slotOffset);
    if (pObj == nullptr) {
        return;
    }
    uint32_t oldRef = *reinterpret_cast<uint32_t*>(pObj + 0x08);
    uint32_t decStrong = oldRef + 0x7fffu;
    uint32_t newStrong = (oldRef & 0xffff8000u) | (decStrong & 0x7fffu);
    *reinterpret_cast<uint32_t*>(pObj + 0x8) = newStrong;
    if ((decStrong & 0x7fffu) == 0 && (oldRef & 0x40000000u) != 0) {
        void* vtbl1 = *reinterpret_cast<void**>(pObj);
        (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(vtbl1) + 0x18))(pObj);
        newStrong = *reinterpret_cast<uint32_t*>(pObj + 0x08) & 0xbfffffffu;
        *reinterpret_cast<uint32_t*>(pObj + 0x08) = newStrong;
    }
    uint32_t decWeak = (newStrong >> 15) + 0x7fffu;
    uint32_t newWeak = (newStrong & 0xc0007fffu) | ((decWeak & 0x7fffu) << 15);
    *reinterpret_cast<uint32_t*>(pObj + 0x08) = newWeak;
    if ((decWeak & 0x7fffu) == 0) {
        *reinterpret_cast<uint32_t*>(pObj + 0x08) = newStrong | 0x3fff8000u;
        void* vtbl2 = *reinterpret_cast<void**>(pObj);
        (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(vtbl2) + 0x20))(pObj);
    }
    *reinterpret_cast<void**>(pOwner + slotOffset) = nullptr;
}

static inline void releaseTargetAndRefCountSlot(uint8_t* pOwner, size_t slotOffset) {
    uint8_t* pObj = *reinterpret_cast<uint8_t**>(pOwner + slotOffset);
    if (pObj == nullptr) {
        return;
    }
    void* vtbl0 = *reinterpret_cast<void**>(pObj);
    (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(vtbl0) + 0x18))(pObj);
    pObj[0x0b] &= 0xbfu;
    releaseRefCountOnlySlot(pOwner, slotOffset);
}

static inline uint8_t* getDefaultContainerHeap() {
    uint8_t* pHeap = *reinterpret_cast<uint8_t**>(GX_VMA(0x5540670ULL));
    if (pHeap == nullptr) {
        pHeap = sub_2ba2b10();
        *reinterpret_cast<uint8_t**>(GX_VMA(0x5540670ULL)) = pHeap;
    }
    void* vtbl = *reinterpret_cast<void**>(pHeap);
    uint8_t flagsBuf[8] = {};
    (*reinterpret_cast<void (**)(void*, void*, uint32_t)>(static_cast<uint8_t*>(vtbl) + 0x20))(flagsBuf, pHeap, 0);
    if ((flagsBuf[0] & 0x20) == 0) {
        sub_20b55b0(nullptr, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }
    return pHeap;
}

} // namespace

extern "C" {

void sub_eaac10(void* pObj);
void sub_ea8d10(void* pObj);
void sub_22c5a60(void* pSubTarget, uint32_t flag);
void sub_2192660(void* pResource);
void* sub_207b720(void* pMemory);
void sub_21cad60(void* pObj);
void sub_221b290(void* pSub5860);
void sub_e30b30(void* pSub440);
void sub_e46450(void* pSub78c8);
void sub_21a6a00(void* pTexture2D);
void sub_21a7c20(void* pStructuredBuffer);
void sub_221a630(void* pSub5860);
void sub_22c2e10(void* pSubTarget);
void sub_2bbe588(void* pMemory);
uint8_t* sub_2ba2b10();
void sub_20b55b0(const char* file, uint32_t line, const char* fmt, ...);
void sub_22c1050(void* pSubTarget, void* pArg2);
void sub_221a2b0(void* pSub5860, void* pArg2);
void sub_e46410(void* pSub78c8);
void sub_2bbe978(void* pExceptionObj, uint32_t flag);
void sub_e47ab0(void* pQueue, void* pJob);

static inline void freeConstantBufferSlot(uint8_t* selfBytes, size_t slotOffset) {
    uint8_t* pWrapper = *reinterpret_cast<uint8_t**>(selfBytes + slotOffset);
    if (pWrapper == nullptr) {
        return;
    }
    void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    void* pRes = *reinterpret_cast<void**>(pWrapper);
    if (pRes != nullptr) {
        sub_2192660(pRes);
        *reinterpret_cast<void**>(pWrapper) = nullptr;
    }
    void* heapVtbl = *reinterpret_cast<void**>(pHeap);
    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pWrapper);
    *reinterpret_cast<void**>(selfBytes + slotOffset) = nullptr;
}

static inline void freeViaLookupAllocatorSlot(uint8_t* selfBytes, size_t slotOffset) {
    void* pObj = *reinterpret_cast<void**>(selfBytes + slotOffset);
    if (pObj == nullptr) {
        return;
    }
    void* pAlloc = sub_207b720(pObj);
    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pObj);
    *reinterpret_cast<void**>(selfBytes + slotOffset) = nullptr;
}

static inline void freeShaderLayoutHolderSlot(uint8_t* selfBytes, size_t slotOffset) {
    uint8_t* pHolder = *reinterpret_cast<uint8_t**>(selfBytes + slotOffset);
    if (pHolder == nullptr) {
        return;
    }
    void* pMainAlloc = sub_207b720(pHolder);
    void* pPtr18 = *reinterpret_cast<void**>(pHolder + 0x18);
    if (pPtr18 != nullptr) {
        void* pAlloc0 = *reinterpret_cast<void**>(pHolder + 0x00);
        void* vtbl0 = *reinterpret_cast<void**>(pAlloc0);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vtbl0) + 0x70))(pAlloc0, pPtr18);
        *reinterpret_cast<void**>(pHolder + 0x18) = nullptr;
    }
    void* pPtr10 = *reinterpret_cast<void**>(pHolder + 0x10);
    if (pPtr10 != nullptr) {
        void* pAlloc8 = *reinterpret_cast<void**>(pHolder + 0x08);
        void* vtbl8 = *reinterpret_cast<void**>(pAlloc8);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vtbl8) + 0x70))(pAlloc8, pPtr10);
        *reinterpret_cast<void**>(pHolder + 0x10) = nullptr;
    }
    void* mainVtbl = *reinterpret_cast<void**>(pMainAlloc);
    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(mainVtbl) + 0x70))(pMainAlloc, pHolder);
    *reinterpret_cast<void**>(selfBytes + slotOffset) = nullptr;
}

// ============================================================================
// 0x2296aa0: sub_2296aa0 (3,845 bytes)
// Shuts down and releases all deferred lighting, state, and texture resources
// ============================================================================
void sub_2296aa0(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    removePointerFromVector(*reinterpret_cast<uint8_t**>(pGlobal6c8 + 0x5f8), selfBytes + 0x08);

    releaseRefCountOnlySlot(selfBytes, 0x7988);
    releaseTargetAndRefCountSlot(selfBytes, 0x7970);
    releaseTargetAndRefCountSlot(selfBytes, 0x7978);
    releaseTargetAndRefCountSlot(selfBytes, 0x7948);
    releaseTargetAndRefCountSlot(selfBytes, 0x7950);
    releaseTargetAndRefCountSlot(selfBytes, 0x7958);
    releaseTargetAndRefCountSlot(selfBytes, 0x7960);
    releaseTargetAndRefCountSlot(selfBytes, 0x7968);

    void* pSub6088 = *reinterpret_cast<void**>(selfBytes + 0x6088);
    if (pSub6088 != nullptr) {
        void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        sub_eaac10(pSub6088);
        void* heapVtbl = *reinterpret_cast<void**>(pHeap);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pSub6088);
        *reinterpret_cast<void**>(selfBytes + 0x6088) = nullptr;
    }

    void* pSub6080 = *reinterpret_cast<void**>(selfBytes + 0x6080);
    if (pSub6080 != nullptr) {
        void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        sub_ea8d10(pSub6080);
        void* heapVtbl = *reinterpret_cast<void**>(pHeap);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pSub6080);
        *reinterpret_cast<void**>(selfBytes + 0x6080) = nullptr;
    }

    if (selfBytes[0xb0] != 0 || selfBytes[0xb2] != 0 || selfBytes[0xb3] != 0) {
        pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
        removePointerFromVector(*reinterpret_cast<uint8_t**>(pGlobal6c8 + 0x5f8), selfBytes + 0x68);
    }
    sub_22c5a60(selfBytes + 0x60, 0);

    if (selfBytes[0x2cb0] != 0 || selfBytes[0x2cb2] != 0 || selfBytes[0x2cb3] != 0) {
        pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
        removePointerFromVector(*reinterpret_cast<uint8_t**>(pGlobal6c8 + 0x5f8), selfBytes + 0x2c68);
    }
    sub_22c5a60(selfBytes + 0x2c60, 0);

    for (size_t i = 0; i < 12; ++i) {
        freeConstantBufferSlot(selfBytes, 0x6688 + i * 8);
    }
    for (size_t i = 0; i < 12; ++i) {
        freeConstantBufferSlot(selfBytes, 0x6618 + i * 8);
    }
    freeConstantBufferSlot(selfBytes, 0x66e8);
    freeConstantBufferSlot(selfBytes, 0x6678);
    freeConstantBufferSlot(selfBytes, 0x6680);

    freeViaLookupAllocatorSlot(selfBytes, 0x65d0);
    freeViaLookupAllocatorSlot(selfBytes, 0x65c8);
    freeViaLookupAllocatorSlot(selfBytes, 0x65c0);
    freeViaLookupAllocatorSlot(selfBytes, 0x65b8);
    freeViaLookupAllocatorSlot(selfBytes, 0x65b0);
    freeViaLookupAllocatorSlot(selfBytes, 0x65a8);
    freeViaLookupAllocatorSlot(selfBytes, 0x65a0);
    freeViaLookupAllocatorSlot(selfBytes, 0x6598);

    freeViaLookupAllocatorSlot(selfBytes, 0x6600);
    freeViaLookupAllocatorSlot(selfBytes, 0x65f8);
    freeViaLookupAllocatorSlot(selfBytes, 0x65f0);
    freeViaLookupAllocatorSlot(selfBytes, 0x65e8);
    freeViaLookupAllocatorSlot(selfBytes, 0x65e0);
    freeViaLookupAllocatorSlot(selfBytes, 0x65d8);
    freeViaLookupAllocatorSlot(selfBytes, 0x6608);
    freeViaLookupAllocatorSlot(selfBytes, 0x6610);

    for (size_t i = 0; i < 256; ++i) {
        freeViaLookupAllocatorSlot(selfBytes, 0x6e70 + i * 8);
    }
    *reinterpret_cast<uint64_t*>(GX_VMA(0x56a6cf0ULL)) = 0;

    uint8_t* pSub6090 = *reinterpret_cast<uint8_t**>(selfBytes + 0x6090);
    if (pSub6090 != nullptr) {
        void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        void* pInner = *reinterpret_cast<void**>(pSub6090);
        if (pInner != nullptr) {
            sub_21cad60(pInner);
            void* heapVtbl = *reinterpret_cast<void**>(pHeap);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pInner);
            *reinterpret_cast<void**>(pSub6090) = nullptr;
        }
        void* heapVtbl = *reinterpret_cast<void**>(pHeap);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pSub6090);
        *reinterpret_cast<void**>(selfBytes + 0x6090) = nullptr;
    }

    sub_221b290(selfBytes + 0x5860);
    freeShaderLayoutHolderSlot(selfBytes, 0x60a8);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6570) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6568) = 0;
    std::memset(selfBytes + 0x60a0, 0, 0x4b8);

    uint8_t* pSub6070 = *reinterpret_cast<uint8_t**>(selfBytes + 0x6070);
    if (pSub6070 != nullptr) {
        removePointerFromVector(pSub6070, selfBytes, 0x10, 0x18);
        pSub6070 = *reinterpret_cast<uint8_t**>(selfBytes + 0x6070);
        *reinterpret_cast<uint64_t*>(GX_VMA(0x56a6ce8ULL)) = 0;
        void* pSub440 = *reinterpret_cast<void**>(pSub6070 + 0x440);
        if (pSub440 != nullptr) {
            void* pAlloc440 = sub_207b720(pSub440);
            sub_e30b30(pSub440);
            void* vtbl440 = *reinterpret_cast<void**>(pAlloc440);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vtbl440) + 0x70))(pAlloc440, pSub440);
            *reinterpret_cast<void**>(pSub6070 + 0x440) = nullptr;
            pSub6070 = *reinterpret_cast<uint8_t**>(selfBytes + 0x6070);
        }
        if (pSub6070 != nullptr) {
            void* pAlloc6070 = sub_207b720(pSub6070);
            void* vtbl6070 = *reinterpret_cast<void**>(pSub6070);
            (*reinterpret_cast<void (**)(void*)>(vtbl6070))(pSub6070);
            void* allocVtbl = *reinterpret_cast<void**>(pAlloc6070);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc6070, pSub6070);
            *reinterpret_cast<void**>(selfBytes + 0x6070) = nullptr;
        }
    }

    void** pNodeCur = *reinterpret_cast<void***>(selfBytes + 0x30);
    void** pNodeEnd = *reinterpret_cast<void***>(selfBytes + 0x38);
    if (pNodeCur != pNodeEnd) {
        while (pNodeCur != pNodeEnd) {
            void* pNode = *pNodeCur;
            if (pNode != nullptr) {
                void* pAllocNode = sub_207b720(pNode);
                void* nodeVtbl = *reinterpret_cast<void**>(pNode);
                (*reinterpret_cast<void (**)(void*)>(nodeVtbl))(pNode);
                void* allocVtbl = *reinterpret_cast<void**>(pAllocNode);
                (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAllocNode, pNode);
                pNodeEnd = *reinterpret_cast<void***>(selfBytes + 0x38);
            }
            ++pNodeCur;
        }
        pNodeCur = *reinterpret_cast<void***>(selfBytes + 0x30);
    }
    *reinterpret_cast<void***>(selfBytes + 0x38) = pNodeCur;

    void* pNode20 = *reinterpret_cast<void**>(selfBytes + 0x20);
    if (pNode20 != nullptr) {
        void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        void* nodeVtbl = *reinterpret_cast<void**>(pNode20);
        (*reinterpret_cast<void (**)(void*)>(nodeVtbl))(pNode20);
        void* heapVtbl = *reinterpret_cast<void**>(pHeap);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap, pNode20);
        *reinterpret_cast<void**>(selfBytes + 0x20) = nullptr;
    }

    void* pSub6078 = *reinterpret_cast<void**>(selfBytes + 0x6078);
    if (pSub6078 != nullptr) {
        void* pAlloc6078 = sub_207b720(pSub6078);
        void* vtbl6078 = *reinterpret_cast<void**>(pSub6078);
        (*reinterpret_cast<void (**)(void*)>(vtbl6078))(pSub6078);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc6078);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc6078, pSub6078);
        *reinterpret_cast<void**>(selfBytes + 0x6078) = nullptr;
    }

    for (size_t i = 0; i < 4; ++i) {
        uint8_t* pDitherTex = selfBytes + 0x7720 + i * 0x60;
        void* texVtbl = *reinterpret_cast<void**>(pDitherTex);
        (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(texVtbl) + 0x90))(pDitherTex);
    }

    uint8_t* pObj78a0 = *reinterpret_cast<uint8_t**>(selfBytes + 0x78a0);
    if (pObj78a0 != nullptr) {
        int32_t oldCount = __atomic_fetch_sub(
            reinterpret_cast<int32_t*>(pObj78a0 + 0x08), 1, __ATOMIC_ACQ_REL);
        if (oldCount <= 1) {
            void* vtbl = *reinterpret_cast<void**>(pObj78a0);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pObj78a0);
        }
        *reinterpret_cast<void**>(selfBytes + 0x78a0) = nullptr;
    }
}

// ============================================================================
// 0x2296a90: sub_2296a90 (9 bytes)
// Non-virtual thunk to sub_2296130 (adjusts this by -8)
// ============================================================================
void sub_2296130(void* pSelf);

void sub_2296a90(void* pSelf) {
    sub_2296130(static_cast<uint8_t*>(pSelf) - 8);
}

// ============================================================================
// 0x2296130: sub_2296130 (2,393 bytes)
// Base destructor of GXDeferredLightingManager
// ============================================================================
static inline void destroyEmbeddedTexture2D(uint8_t* pTexObj) {
    *reinterpret_cast<uint64_t*>(pTexObj) = GX_VMA(0x53b6a20ULL);
    sub_21a6a00(pTexObj);
    uint8_t* pShared = *reinterpret_cast<uint8_t**>(pTexObj + 0x40);
    if (pShared != nullptr) {
        if (__sync_fetch_and_add(reinterpret_cast<int32_t*>(pShared + 0x10), -1) == 1) {
            void* vtbl = *reinterpret_cast<void**>(pShared);
            void* pAlloc = *reinterpret_cast<void**>(pShared + 0x08);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pShared);
            void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pShared);
        }
        *reinterpret_cast<void**>(pTexObj + 0x40) = nullptr;
    }
    *reinterpret_cast<uint64_t*>(pTexObj) = GX_VMA(0x53b6b00ULL);
    void* pRes = *reinterpret_cast<void**>(pTexObj + 0x30);
    if (pRes != nullptr) {
        sub_2192660(pRes);
        *reinterpret_cast<void**>(pTexObj + 0x30) = nullptr;
    }
}

void sub_2296130(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x00) = GX_VMA(0x53b8040ULL);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x08) = GX_VMA(0x53b8070ULL);

    sub_2296aa0(selfBytes);

    if (*reinterpret_cast<uint64_t*>(selfBytes + 0x79b8) >= 8) {
        void* pStrBuf = *reinterpret_cast<void**>(selfBytes + 0x79a0);
        void* pStrAlloc = *reinterpret_cast<void**>(selfBytes + 0x79c0);
        void* allocVtbl = *reinterpret_cast<void**>(pStrAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pStrAlloc, pStrBuf);
    }
    *reinterpret_cast<uint64_t*>(selfBytes + 0x79b8) = 7;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x79b0) = 0;
    *reinterpret_cast<uint16_t*>(selfBytes + 0x79a0) = 0;

    releaseRefCountOnlySlot(selfBytes, 0x7988);
    releaseRefCountOnlySlot(selfBytes, 0x7978);
    releaseRefCountOnlySlot(selfBytes, 0x7970);
    releaseRefCountOnlySlot(selfBytes, 0x7968);
    releaseRefCountOnlySlot(selfBytes, 0x7960);
    releaseRefCountOnlySlot(selfBytes, 0x7958);
    releaseRefCountOnlySlot(selfBytes, 0x7950);
    releaseRefCountOnlySlot(selfBytes, 0x7948);

    sub_e46450(selfBytes + 0x78c8);

    uint8_t* pObj78a0 = *reinterpret_cast<uint8_t**>(selfBytes + 0x78a0);
    if (pObj78a0 != nullptr) {
        int32_t oldCount = __atomic_fetch_sub(
            reinterpret_cast<int32_t*>(pObj78a0 + 0x08), 1, __ATOMIC_ACQ_REL);
        if (oldCount <= 1) {
            void* vtbl = *reinterpret_cast<void**>(pObj78a0);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pObj78a0);
        }
        *reinterpret_cast<void**>(selfBytes + 0x78a0) = nullptr;
    }

    destroyEmbeddedTexture2D(selfBytes + 0x7840);
    destroyEmbeddedTexture2D(selfBytes + 0x77e0);
    destroyEmbeddedTexture2D(selfBytes + 0x7780);
    destroyEmbeddedTexture2D(selfBytes + 0x7720);

    uint8_t* pBuf76b0 = selfBytes + 0x76b0;
    *reinterpret_cast<uint64_t*>(pBuf76b0) = GX_VMA(0x53b6ba0ULL);
    sub_21a7c20(pBuf76b0);
    uint8_t* pShared76f0 = *reinterpret_cast<uint8_t**>(selfBytes + 0x76f0);
    if (pShared76f0 != nullptr) {
        if (__sync_fetch_and_add(reinterpret_cast<int32_t*>(pShared76f0 + 0x10), -1) == 1) {
            void* vtbl = *reinterpret_cast<void**>(pShared76f0);
            void* pAlloc = *reinterpret_cast<void**>(pShared76f0 + 0x08);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pShared76f0);
            void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pShared76f0);
        }
        *reinterpret_cast<void**>(selfBytes + 0x76f0) = nullptr;
    }
    *reinterpret_cast<uint64_t*>(pBuf76b0) = GX_VMA(0x53b6b00ULL);
    void* pRes76e0 = *reinterpret_cast<void**>(selfBytes + 0x76e0);
    if (pRes76e0 != nullptr) {
        sub_2192660(pRes76e0);
        *reinterpret_cast<void**>(selfBytes + 0x76e0) = nullptr;
    }

    void* pVec7690 = *reinterpret_cast<void**>(selfBytes + 0x7690);
    if (pVec7690 != nullptr) {
        void* pAlloc = *reinterpret_cast<void**>(selfBytes + 0x76a8);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pVec7690);
        *reinterpret_cast<uint64_t*>(selfBytes + 0x76a0) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x7698) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x7690) = 0;
    }

    freeShaderLayoutHolderSlot(selfBytes, 0x6590);
    *reinterpret_cast<void**>(selfBytes + 0x6590) = nullptr;
    freeShaderLayoutHolderSlot(selfBytes, 0x60a8);
    *reinterpret_cast<void**>(selfBytes + 0x60a8) = nullptr;

    sub_221a630(selfBytes + 0x5860);
    sub_22c2e10(selfBytes + 0x2c60);
    sub_22c2e10(selfBytes + 0x60);

    void* pVec30 = *reinterpret_cast<void**>(selfBytes + 0x30);
    if (pVec30 != nullptr) {
        void* pAlloc = *reinterpret_cast<void**>(selfBytes + 0x48);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pVec30);
        *reinterpret_cast<uint64_t*>(selfBytes + 0x40) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x38) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x30) = 0;
    }
}

// ============================================================================
// 0x2296100: sub_2296100 (35 bytes)
// Non-virtual deleting destructor thunk (adjusts this by -8)
// ============================================================================
void sub_2296100(void* pSelf) {
    uint8_t* base = static_cast<uint8_t*>(pSelf) - 8;
    sub_2296130(base);
    sub_2bbe588(base);
}

// ============================================================================
// 0x22960e0: sub_22960e0 (28 bytes)
// Deleting destructor of GXDeferredLightingManager
// ============================================================================
void sub_22960e0(void* pSelf) {
    sub_2296130(pSelf);
    sub_2bbe588(pSelf);
}

// ============================================================================
// 0x22958d0: sub_22958d0 (2,056 bytes)
// Constructor of GXDeferredLightingManager
// ============================================================================
void sub_22958d0(void* pSelf, void* pOwner) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x00) = GX_VMA(0x53b8040ULL);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x08) = GX_VMA(0x53b8070ULL);
    *reinterpret_cast<void**>(selfBytes + 0x10) = pOwner;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x18) = 0xff003020u;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x20) = 0;

    uint8_t* pHeap0 = getDefaultContainerHeap();
    *reinterpret_cast<uint64_t*>(selfBytes + 0x40) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x38) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x30) = 0;
    *reinterpret_cast<uint8_t**>(selfBytes + 0x48) = pHeap0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x50) = 0;

    sub_22c1050(selfBytes + 0x60, pOwner);
    sub_22c1050(selfBytes + 0x2c60, pOwner);
    sub_221a2b0(selfBytes + 0x5860, pOwner);

    selfBytes[0x6098] = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6090) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6088) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6080) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6078) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6070) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x66e8) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6680) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x6678) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x60a8) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x60a0) = 0;

    std::memset(selfBytes + 0x6530, 0, 0xe8);
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7670) = 0x41300000u;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7674) = 0xbba3d70a00000000ULL;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x767c) = 0xbf4ccccdc1200000ULL;

    uint8_t* pHeap1 = getDefaultContainerHeap();
    *reinterpret_cast<uint64_t*>(selfBytes + 0x76a0) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7698) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7690) = 0;
    *reinterpret_cast<uint8_t**>(selfBytes + 0x76a8) = pHeap1;

    const __m128 oneVec = _mm_set1_ps(1.0f);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x76b0) = GX_VMA(0x53b6ba0ULL);
    *reinterpret_cast<uint32_t*>(selfBytes + 0x76b8) = 0;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x76c0) = 0x3f800000u;
    _mm_storeu_ps(reinterpret_cast<float*>(selfBytes + 0x76d0), oneVec);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x76e0) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x76f0) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x76f8) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7700) = 0;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7708) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7710) = 0;

    for (size_t i = 0; i < 4; ++i) {
        uint8_t* pTex = selfBytes + 0x7720 + i * 0x60;
        *reinterpret_cast<uint64_t*>(pTex + 0x00) = GX_VMA(0x53b6a20ULL);
        *reinterpret_cast<uint32_t*>(pTex + 0x08) = 0;
        *reinterpret_cast<uint32_t*>(pTex + 0x10) = 0x3f800000u;
        _mm_storeu_ps(reinterpret_cast<float*>(pTex + 0x20), oneVec);
        *reinterpret_cast<uint64_t*>(pTex + 0x30) = 0;
        *reinterpret_cast<uint64_t*>(pTex + 0x40) = 0;
        *reinterpret_cast<uint64_t*>(pTex + 0x48) = 0;
        *reinterpret_cast<uint64_t*>(pTex + 0x50) = 0;
        *reinterpret_cast<uint32_t*>(pTex + 0x58) = 0;
    }

    uint32_t lightGridW = 0x80u;
    uint32_t lightGridH = 0x80u;
    gx_direct_vk::GetLightGridOverride(&lightGridW, &lightGridH);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x78a0) = 0;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x78a8) = lightGridW;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x78ac) = lightGridH;
    selfBytes[0x78b0] = 0;
    selfBytes[0x78b1] = 1;
    selfBytes[0x78b2] = 1;
    selfBytes[0x78b3] = 0;
    selfBytes[0x78b4] = 1;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x78b8) = 0;
    selfBytes[0x78bc] = 0;
    {
        // Stock PS4 sets `+0x78bd = 0` (static render-queue chunks, ~48 chunks / ~240 Stage A/B
        // tasks in Cathedral Ward; MainSpin on `0x294a400` is already 0.05 ms). Enabling task
        // stealing globally (`+0x78bd = 1`) nearly doubles `0x294a400` chunk/TLSF contexts
        // (48 -> 88) and Stage A/B task count (240 -> 359), turning Stage A/B into the uncapped
        // bottleneck on 6-core CPUs (`GnmWait` 0.21 -> 1.31 ms). Keep stock `0` by default (giant
        // `0x3e/0` and `0x3e/5` tail runs >= 40 items are still split cleanly into static chunks by
        // `GameEngine_RenderQueue_Partition`), and allow `BB_GX_TASK_STEALING=1` for A/B testing.
        const char* env_steal = std::getenv("BB_GX_TASK_STEALING");
        selfBytes[0x78bd] = (env_steal && env_steal[0] == '1') ? 1 : 0;
    }
    *reinterpret_cast<uint32_t*>(selfBytes + 0x78be) = 0x01010101u;
    *reinterpret_cast<uint16_t*>(selfBytes + 0x78c2) = 0x0100u;

    sub_e46410(selfBytes + 0x78c8);
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7908) = 0;
    *reinterpret_cast<uint16_t*>(selfBytes + 0x7980) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7978) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7970) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7968) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7960) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7958) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7950) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7948) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7990) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7988) = 0;

    uint8_t* pHeap2 = getDefaultContainerHeap();
    *reinterpret_cast<uint8_t**>(selfBytes + 0x79c0) = pHeap2;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x79b8) = 7;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x79b0) = 0;
    *reinterpret_cast<uint16_t*>(selfBytes + 0x79a0) = 0;
    selfBytes[0x79c8] = 1;
    selfBytes[0x79d0] = 0;

    for (size_t i = 0; i < 12; ++i) {
        *reinterpret_cast<uint64_t*>(selfBytes + 0x6618 + i * 8) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x6688 + i * 8) = 0;
    }
    std::memset(selfBytes + 0x60b0, 0, 0x480);
    std::memset(selfBytes + 0x6e70, 0, 0x800);

    *reinterpret_cast<uint64_t*>(selfBytes + 0x7910) = 0x200000ULL;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7918) = 0x2710u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x791c) = 0x5dcu;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7920) = 0x400u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7924) = 0x100u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7928) = 0x200u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x792c) = 0;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7930) = 0x3d8600u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x7934) = 0x400u;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7938) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x7940) = 0x1000000ULL;

    static const uint32_t kDebugColorPalette64[64] = {
        0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
        0x3f800000u, 0x00000000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x00000000u, 0x3f800000u, 0x3f800000u,
        0x3f000000u, 0x3f000000u, 0x3f000000u, 0x3f800000u,
        0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x3f800000u, 0x00000000u, 0x3f800000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
        0x3e4ccccdu, 0x3e4ccccdu, 0x3e4ccccdu, 0x3f800000u,
        0x3f800000u, 0x3f000000u, 0x00000000u, 0x3f800000u,
        0x3f800000u, 0x00000000u, 0x3f000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x3f000000u, 0x3f800000u,
        0x3f000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x3f000000u, 0x00000000u, 0x3f800000u, 0x3f800000u,
        0x00000000u, 0x3f000000u, 0x3f800000u, 0x3f800000u,
        0x00000000u, 0x00000000u, 0x00000000u, 0x3f800000u
    };
    std::memcpy(selfBytes + 0x7a20, kDebugColorPalette64, sizeof(kDebugColorPalette64));
    *reinterpret_cast<void**>(GX_VMA(0x5540dd8ULL)) = selfBytes;
}

// ============================================================================
// 0x2295770: sub_2295770 (350 bytes)
// Reallocates intrusive ref-counted listener pointer vector to newCapacity
// ============================================================================
void sub_2295770(void* pVec, size_t newCapacity) {
    uint8_t* vecBytes = static_cast<uint8_t*>(pVec);
    void* pAlloc = *reinterpret_cast<void**>(vecBytes + 0x20);
    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
    uint8_t** pNewBuf = static_cast<uint8_t**>(
        (*reinterpret_cast<void* (**)(void*, size_t, size_t)>(static_cast<uint8_t*>(allocVtbl) + 0x58))(
            pAlloc, newCapacity * 8, 8));
    if (pNewBuf == nullptr) {
        uint64_t fsBase = 0;
        fsBase = gx_guest_tls_base();
        if (*reinterpret_cast<uint32_t*>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4318ULL))) != 0) {
            sub_2bbe978(reinterpret_cast<void*>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4320ULL))), 1);
            return;
        }
        sub_20b55b0(nullptr, 0x109, reinterpret_cast<const char*>(GX_VMA(0x4737d80ULL)));
    }

    uint8_t** pOldBegin = *reinterpret_cast<uint8_t***>(vecBytes + 0x08);
    uint8_t** pOldEnd = *reinterpret_cast<uint8_t***>(vecBytes + 0x10);
    if (pOldBegin != pOldEnd) {
        uint8_t** pSrc = pOldBegin;
        uint8_t** pDst = pNewBuf;
        while (pSrc != pOldEnd) {
            if (pDst != nullptr) {
                uint8_t* pItem = *pSrc;
                *pDst = pItem;
                if (pItem != nullptr) {
                    __atomic_add_fetch(reinterpret_cast<uint32_t*>(pItem + 0x08), 1u, __ATOMIC_ACQ_REL);
                }
            }
            ++pDst;
            ++pSrc;
        }
    }

    if (pOldBegin != nullptr) {
        for (uint8_t** pCur = pOldBegin; pCur != pOldEnd; ++pCur) {
            uint8_t* pItem = *pCur;
            if (pItem != nullptr) {
                if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pItem + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
                    void* pItemAlloc = sub_207b720(pItem);
                    void* itemVtbl = *reinterpret_cast<void**>(pItem);
                    (*reinterpret_cast<void (**)(void*)>(itemVtbl))(pItem);
                    void* itemAllocVtbl = *reinterpret_cast<void**>(pItemAlloc);
                    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(itemAllocVtbl) + 0x70))(pItemAlloc, pItem);
                }
                *pCur = nullptr;
            }
        }
        pAlloc = *reinterpret_cast<void**>(vecBytes + 0x20);
        allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pOldBegin);
    }

    ptrdiff_t count = pOldEnd - pOldBegin;
    *reinterpret_cast<uint8_t***>(vecBytes + 0x18) = pNewBuf + newCapacity;
    *reinterpret_cast<uint8_t***>(vecBytes + 0x10) = pNewBuf + count;
    *reinterpret_cast<uint8_t***>(vecBytes + 0x08) = pNewBuf;
}

// ============================================================================
// 0x2295760, 0x2295750, 0x2295740: virtual stubs returning 0 (3 bytes each)
// ============================================================================
uint32_t sub_2295760() { return 0; }
uint32_t sub_2295750() { return 0; }
uint32_t sub_2295740() { return 0; }

__attribute__((visibility("hidden"))) void bb_gx_begin_csm_scene_filter(const void* pPassCtx, uint32_t filterMode, uint32_t cascadeIdx) noexcept {
    if (cascadeIdx < 4u) {
        __atomic_store_n(&g_csm_last_vis_mask[cascadeIdx], 0ULL, __ATOMIC_RELEASE);
    }
    if (filterMode == gx_csm::kCsmFilterStaticOnly && cascadeIdx < 4u) {
        __atomic_store_n(&g_csm_built_static_sig[cascadeIdx], 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_csm_static_hash_mismatch[cascadeIdx], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_csm_scene_filter.filterMode, filterMode, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_scene_filter.cascadeIdx, cascadeIdx, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_scene_filter.activePassCtx, pPassCtx, __ATOMIC_RELEASE);
}

__attribute__((visibility("hidden"))) uint32_t bb_gx_fill_active_draw_group(uint32_t outDg[8]) noexcept {
    return fillActiveShadowDrawGroup(outDg);
}

__attribute__((visibility("hidden"))) bool bb_gx_read_main_cam_lod_params(
    float outCamPos[3], float& outCamDistScale, int32_t& outGlobalLodBias) noexcept {
    return readMainCamLodParams(outCamPos, outCamDistScale, outGlobalLodBias);
}

// ============================================================================
// 0x02219540: LightEnvTable::CompactAndAssignIndices (910 B, sole caller 0x22b0cdb)
// Fixes FromSoftware's inverted jump bug in Loop 1 (`0x22195e6..0x22196a3`) that broke
// cross-worker deduplication once `uniqueCnt >= 2`, flooding `uniqueArr[224]` with duplicates,
// and fixes Loop 2 (`0x2219730..0x22198a0`) so overflow entries write `0u` instead of leaking
// stale prior-frame `mat_id` values from `workerTbl[w][i] + 0x04`.
// ============================================================================
extern "C" void sub_2219540(void* pSelf) {
    auto* self = static_cast<uint8_t*>(pSelf);
    if (!isSaneGuestPtr(self)) {
        return;
    }
    uint8_t* workerTbls[8];
    uint32_t workerCounts[8];
    for (uint32_t w = 0u; w < 8u; ++w) {
        uint8_t* tbl = *reinterpret_cast<uint8_t**>(self + 0x08u + static_cast<size_t>(w) * 8u);
        workerTbls[w] = isSaneGuestPtr(tbl) ? tbl : nullptr;
        workerCounts[w] =
            *reinterpret_cast<const uint32_t*>(self + 0x48u + static_cast<size_t>(w) * 4u);
    }
    uint8_t* uniqueArr = *reinterpret_cast<uint8_t**>(self + 0x88u);
    if (!isSaneGuestPtr(uniqueArr)) {
        uniqueArr = nullptr;
    }
    // Single-threaded post-worker-join compaction (`0x22b0cdb`): collect deduplicated valid live
    // G-Buffer MDI 6-tuples into static BSS scratch (0 stack / 0 PT_TLS) so missing lighting zones
    // for occluded/unvisited static MDI buildings are seeded into free slots of `uniqueArr[<=224]`
    // and canonically sorted before Loop 2 -> `miss -> 0` and zero worker-order flicker.
    static gx_csm::LightEnvSeed6Tuple s_mdi_seeds[gx_csm::kLightEnvMaxUnique];
    uint32_t seedCount = 0u;
    if (uniqueArr != nullptr && gx_direct_vk::GpuGbufMdiMode() != 0u) {
        // P1-11: Iterate strictly active `eslot`s from the 2 KiB `g_mdi_active_le_bits` bitset
        // (O(live) instead of monotonic high-water scan) and deduplicate via O(1) `k0` hash chain.
        uint16_t k0Head[512];
        uint16_t seedNext[gx_csm::kLightEnvMaxUnique];
        std::memset(k0Head, 0xFF, sizeof(k0Head));
        for (uint32_t w = 0u; w < kMdiLeBitsetWords && seedCount < gx_csm::kLightEnvMaxUnique; ++w) {
            uint64_t bits = __atomic_load_n(&g_mdi_active_le_bits[w], __ATOMIC_ACQUIRE);
            while (bits != 0ULL && seedCount < gx_csm::kLightEnvMaxUnique) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1ULL;
                const uint32_t i = (w << 6u) | bit;
                if (__atomic_load_n(&g_mdi_entity_le_tuple[i].valid, __ATOMIC_ACQUIRE) == 0u) {
                    continue;
                }
                const auto& t = g_mdi_entity_le_tuple[i];
                const gx_csm::LightEnvSeed6Tuple cand{t.k0, t.k1, t.k2, t.k3, t.f0, t.f1};
                if (!gx_csm::IsValidLightEnvSeed(cand)) {
                    continue;
                }
                const uint32_t h =
                    static_cast<uint32_t>(((cand.k0 ^ (cand.k0 >> 32u)) * 2654435761ULL) >> 23u) &
                    511u;
                bool dup = false;
                for (uint16_t s = k0Head[h]; s != 0xFFFFu; s = seedNext[s]) {
                    if (s_mdi_seeds[s].k0 == cand.k0 && s_mdi_seeds[s].k1 == cand.k1 &&
                        s_mdi_seeds[s].k2 == cand.k2 && s_mdi_seeds[s].k3 == cand.k3 &&
                        s_mdi_seeds[s].f0 == cand.f0 && s_mdi_seeds[s].f1 == cand.f1) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    seedNext[seedCount] = k0Head[h];
                    k0Head[h] = static_cast<uint16_t>(seedCount);
                    s_mdi_seeds[seedCount++] = cand;
                }
            }
        }
    }
    const uint32_t uniqueCnt = gx_csm::CompactLightEnvTablePure(
        workerTbls, workerCounts, uniqueArr, gx_csm::kLightEnvMaxUnique,
        (seedCount > 0u) ? s_mdi_seeds : nullptr, seedCount);
    *reinterpret_cast<uint32_t*>(self + 0x90u) = uniqueCnt;
    *reinterpret_cast<uint32_t*>(GX_VMA(gx_csm::kVmaGlobalLightEnvUniqueCount)) = uniqueCnt;
}

extern "C" void* sub_2bbe658(void* dst, const void* src, size_t len);

// ============================================================================
// 0x0227af20: GXSceneBvhListener::RemoveEntity (436 B, vtbl 0x05360d20 +0x40)
// Exact 1:1 C++20 match of eboot.bin `0x227af20..0x227b0d3` + immediate
// `deactivateMdiTrackedEntity(pNode)` so streaming chunk unloads / area hides
// retire GPU-Driven MDI entities on the exact frame they leave the scene BVH.
// ============================================================================
extern "C" uint8_t sub_227af20(void* pSelf, void* pNode) {
    if (pNode == nullptr) {
        return 0u;
    }
    deactivateMdiTrackedEntity(pNode);

    auto* self = static_cast<uint8_t*>(pSelf);
    auto* node = static_cast<uint8_t*>(pNode);
    const uint64_t bucketIdx = reinterpret_cast<uintptr_t>(pNode) % 13ULL;
    uint8_t* buckets = *reinterpret_cast<uint8_t**>(self + 0x90u);
    uint8_t* bucket = buckets + bucketIdx * 40ULL;

    void** it = *reinterpret_cast<void***>(bucket + 0x08u);
    void*** pEnd = reinterpret_cast<void***>(bucket + 0x10u);
    void** end = *pEnd;

    bool found = false;
    while (it != end) {
        void* cur = *it;
        ++it;
        if (cur == pNode) {
            found = true;
            break;
        }
    }
    if (!found) {
        return 0u;
    }

    // Remove `&node[+0x28]` from its owning BVH leaf (`node[+0x30]`) via swap-and-pop.
    uint8_t* leaf = *reinterpret_cast<uint8_t**>(node + 0x30u);
    if (leaf != nullptr) {
        void* const targetElem = node + 0x28u;
        void** lBeg = *reinterpret_cast<void***>(leaf + 0x28u);
        void** lEnd = *reinterpret_cast<void***>(leaf + 0x30u);
        void** lIt = lBeg;
        while (lIt != lEnd) {
            void* elem = *lIt;
            ++lIt;
            if (elem == targetElem) {
                void** matchPos = lIt - 1;
                if (lIt != lEnd) {
                    *matchPos = lEnd[-1];
                    lBeg = *reinterpret_cast<void***>(leaf + 0x28u);
                    lEnd = *reinterpret_cast<void***>(leaf + 0x30u);
                    if (lBeg != lEnd) {
                        *reinterpret_cast<void***>(leaf + 0x30u) = lEnd - 1;
                    }
                } else {
                    if (lBeg != lEnd) {
                        *reinterpret_cast<void***>(leaf + 0x30u) = matchPos;
                    }
                }
                *reinterpret_cast<void**>(node + 0x30u) = nullptr;
                void* const* lvt = *reinterpret_cast<void* const* const*>(leaf);
                reinterpret_cast<void (GX_SYSV_ABI*)(void*)>(lvt[0x40u / 8u])(leaf);
                end = *pEnd;
                break;
            }
        }
    }
    *reinterpret_cast<void**>(node + 0x18u) = nullptr;

    // Shift intrusive refcounted pointers `[it, end)` left by 1, preserving exact dtor/free order.
    while (it != end) {
        uint8_t* oldObj = static_cast<uint8_t*>(it[-1]);
        uint8_t* nextObj = static_cast<uint8_t*>(it[0]);
        if (oldObj != nextObj) {
            if (oldObj != nullptr) {
                auto* refCnt = reinterpret_cast<int32_t*>(oldObj + 0x08u);
                if (--(*refCnt) == 0) {
                    void* alloc = sub_207b720(oldObj);
                    void* const* ovt = *reinterpret_cast<void* const* const*>(oldObj);
                    reinterpret_cast<void (GX_SYSV_ABI*)(void*)>(ovt[0])(oldObj);
                    void* const* avt = *reinterpret_cast<void* const* const*>(alloc);
                    reinterpret_cast<void (GX_SYSV_ABI*)(void*, void*)>(avt[0x70u / 8u])(
                        alloc, oldObj);
                    nextObj = static_cast<uint8_t*>(it[0]);
                }
                it[-1] = nullptr;
            }
            it[-1] = nextObj;
            if (nextObj != nullptr) {
                ++(*reinterpret_cast<int32_t*>(nextObj + 0x08u));
            }
        }
        ++it;
    }

    // Pop final duplicated slot from `*pEnd`.
    void** tailEnd = *pEnd;
    uint8_t* tailObj = static_cast<uint8_t*>(tailEnd[-1]);
    if (tailObj != nullptr) {
        auto* refCnt = reinterpret_cast<int32_t*>(tailObj + 0x08u);
        void** curEnd = tailEnd;
        if (--(*refCnt) == 0) {
            void* alloc = sub_207b720(tailObj);
            void* const* ovt = *reinterpret_cast<void* const* const*>(tailObj);
            reinterpret_cast<void (GX_SYSV_ABI*)(void*)>(ovt[0])(tailObj);
            void* const* avt = *reinterpret_cast<void* const* const*>(alloc);
            reinterpret_cast<void (GX_SYSV_ABI*)(void*, void*)>(avt[0x70u / 8u])(alloc, tailObj);
            curEnd = *pEnd;
        }
        tailEnd[-1] = nullptr;
        tailEnd = curEnd;
    }
    *pEnd = tailEnd - 1;
    return 1u;
}

// ============================================================================
// 0x02282d10: GXSceneEntity::~GXSceneEntity (260 B, common base dtor called by
// BOTH SprjModelDispEntity::~SprjModelDispEntity `0x1d21010` AND
// MapClusterB::~MapClusterB `0x1d24040`). Immediately deactivates any tracked
// MDI slot (catching flat-listener / MapClusterB unloads that bypass SceneBvh).
// ============================================================================
extern "C" void sub_2282d10(void* pSelf) {
    if (pSelf == nullptr) {
        return;
    }
    deactivateMdiTrackedEntity(pSelf);

    auto* self = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uintptr_t*>(self + 0x00u) = GX_VMA(0x053b7e00ULL);
    *reinterpret_cast<uintptr_t*>(self + 0x10u) = GX_VMA(0x053b7e48ULL);

    void* const p68 = *reinterpret_cast<void**>(self + 0x68u);
    uint8_t* const p60 = *reinterpret_cast<uint8_t**>(self + 0x60u);
    if (p68 != nullptr && p60 != nullptr) {
        void** it150 = *reinterpret_cast<void***>(p60 + 0x150u);
        void** end150 = *reinterpret_cast<void***>(p60 + 0x158u);
        while (it150 != end150) {
            void* cur = *it150;
            ++it150;
            if (cur == p68) {
                const size_t tailBytes =
                    static_cast<size_t>(reinterpret_cast<const uint8_t*>(end150) -
                                        reinterpret_cast<const uint8_t*>(it150));
                sub_2bbe658(it150 - 1, it150, tailBytes);
                *reinterpret_cast<void***>(p60 + 0x158u) = end150 - 1;
                break;
            }
        }

        void** it128 = *reinterpret_cast<void***>(p60 + 0x128u);
        void** end128 = *reinterpret_cast<void***>(p60 + 0x130u);
        while (it128 != end128) {
            void* cur = *it128;
            ++it128;
            if (cur == p68) {
                void* const alloc = *reinterpret_cast<void**>(p60 + 0x80u);
                reinterpret_cast<void (GX_SYSV_ABI*)(void*)>(GX_VMA(0x02283290ULL))(p68);
                void* const* avt = *reinterpret_cast<void* const* const*>(alloc);
                reinterpret_cast<void (GX_SYSV_ABI*)(void*, void*)>(avt[0x70u / 8u])(alloc, p68);
                void** curEnd128 = *reinterpret_cast<void***>(p60 + 0x130u);
                const size_t tailBytes =
                    static_cast<size_t>(reinterpret_cast<const uint8_t*>(curEnd128) -
                                        reinterpret_cast<const uint8_t*>(it128));
                sub_2bbe658(it128 - 1, it128, tailBytes);
                *reinterpret_cast<void***>(p60 + 0x130u) = curEnd128 - 1;
                break;
            }
        }

        *reinterpret_cast<void**>(self + 0x68u) = nullptr;
        *reinterpret_cast<void**>(self + 0x60u) = nullptr;
    }

    *reinterpret_cast<uintptr_t*>(self + 0x00u) = GX_VMA(0x053b7cf0ULL);
}

__attribute__((visibility("hidden"))) uint32_t bb_gx_resolve_gbuf_live_mat_ids(
    uint32_t frameId, uint8_t* outIds, uint8_t* outSrcs, uint32_t maxIds,
    uint32_t outStats7[7]) noexcept {
    if (outStats7) {
        outStats7[0] = 0u;
        outStats7[1] = 0u;
        outStats7[2] = 0xFFu;
        outStats7[3] = 0u;
        outStats7[4] = 0u;
        outStats7[5] = 0u;
        outStats7[6] = 0u;
    }
    if (!outIds || maxIds == 0u || frameId == 0u) {
        return 0u;
    }
    const uint8_t* lightMgr =
        *reinterpret_cast<const uint8_t* const*>(GX_VMA(gx_csm::kVmaPtrLightMgrSingleton));
    if (!isSaneGuestPtr(lightMgr) ||
        lightMgr[gx_csm::kLightMgrUseEnvTableFlagOffset] == 0u) {
        return 0u;
    }
    if (outStats7) {
        outStats7[0] = 1u;
    }
    // P1-11: Compute exact live high-water from the 2 KiB `g_mdi_active_le_bits` bitset (shrinks
    // immediately after warps/unloads) and iterate ONLY active bits via `__builtin_ctzll`.
    const uint32_t clampedMax = (maxIds < kMdiTableSlots) ? maxIds : kMdiTableSlots;
    const uint32_t maxWords = (clampedMax + 63u) >> 6u;
    uint32_t liveWords = 0u;
    for (uint32_t w = maxWords; w > 0u; --w) {
        if (__atomic_load_n(&g_mdi_active_le_bits[w - 1u], __ATOMIC_ACQUIRE) != 0ULL) {
            liveWords = w;
            break;
        }
    }
    if (liveWords == 0u) {
        return 0u;
    }
    const uint32_t hw = (liveWords << 6u) < clampedMax ? (liveWords << 6u) : clampedMax;
    const uint8_t* workerTbls[8];
    uint32_t workerCounts[8];
    for (uint32_t w = 0u; w < 8u; ++w) {
        const uint8_t* tbl = *reinterpret_cast<const uint8_t* const*>(
            lightMgr + gx_csm::kLightMgrEnvTableBaseOffset + static_cast<size_t>(w) * 8u);
        workerTbls[w] = isSaneGuestPtr(tbl) ? tbl : nullptr;
        workerCounts[w] = *reinterpret_cast<const uint32_t*>(
            lightMgr + gx_csm::kLightMgrLightEnvCountOffset + static_cast<size_t>(w) * 4u);
    }
    // Sealed from eboot.bin `0x2219540..0x22198cd`: compacted unique LightEnvTable array
    // (`lightMgr + 0x5920`, stride 0x30) and count (`lightMgr + 0x5928`, <= 224).
    const uint8_t* uniqueArr = *reinterpret_cast<const uint8_t* const*>(
        lightMgr + gx_csm::kLightMgrLightEnvUniqueArrOff);
    uint32_t uniqueCnt =
        *reinterpret_cast<const uint32_t*>(lightMgr + gx_csm::kLightMgrLightEnvUniqueCntOff);
    if (!isSaneGuestPtr(uniqueArr)) {
        uniqueArr = nullptr;
        uniqueCnt = 0u;
    } else if (uniqueCnt > 224u) {
        uniqueCnt = 224u;
    }

    std::memset(outIds, 0xFF, hw);
    if (outSrcs) {
        std::memset(outSrcs, gx_csm::kLsetSrcMiss, hw);
    }

    uint32_t resolvedCount = 0u;
    uint32_t sampleId = 0xFFu;
    uint32_t fbExactCount = 0u;
    uint32_t fbK0Count = 0u;
    uint32_t missCount = 0u;
    for (uint32_t w = 0u; w < liveWords; ++w) {
        uint64_t bits = __atomic_load_n(&g_mdi_active_le_bits[w], __ATOMIC_ACQUIRE);
        while (bits != 0ULL) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= bits - 1ULL;
            const uint32_t i = (w << 6u) | bit;
            if (i >= hw) {
                break;
            }
            const uint64_t packed = __atomic_load_n(&g_mdi_entity_light_env[i], __ATOMIC_ACQUIRE);
            const uint32_t recFid = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
            if (recFid == frameId) {
                const uint32_t wid = static_cast<uint32_t>((packed >> 32u) & 7ULL);
                const uint32_t hi = static_cast<uint32_t>(packed >> 35u);
                const uint8_t* tbl = workerTbls[wid];
                if (tbl != nullptr && hi < workerCounts[wid]) {
                    const uint32_t mid =
                        *reinterpret_cast<const uint32_t*>(
                            tbl + static_cast<size_t>(hi) * 48u + 0x04u) &
                        0xFFu;
                    outIds[i] = static_cast<uint8_t>(mid);
                    if (outSrcs) {
                        outSrcs[i] = gx_csm::kLsetSrcDirect;
                    }
                    ++resolvedCount;
                    if (sampleId == 0xFFu) {
                        sampleId = mid;
                    }
                    continue;
                }
            }
            // Deterministic, permutation-invariant fallback for live G-Buffer MDI entities occluded
            // or unvisited by CPU 1 on this frame: exact 6-tuple -> scored `(k0..k3, closest f0/f1)` ->
            // `(k0, k1)` -> `k0`; on miss with `uniqueCnt > 0`, clamps to `0u` (never OOB EnvProbeMap).
            if (__atomic_load_n(&g_mdi_entity_le_tuple[i].valid, __ATOMIC_ACQUIRE) != 0u) {
                const auto& t = g_mdi_entity_le_tuple[i];
                const gx_csm::LightEnvFallbackMatch m = gx_csm::ResolveLightEnvFallbackEntry(
                    uniqueArr, uniqueCnt, t.k0, t.k1, t.k2, t.k3, t.f0, t.f1);
                outIds[i] = m.mat_id;
                if (outSrcs) {
                    outSrcs[i] = m.src;
                }
                if (m.src == gx_csm::kLsetSrcExact) {
                    ++fbExactCount;
                    if (sampleId == 0xFFu) {
                        sampleId = m.mat_id;
                    }
                } else if (m.src == gx_csm::kLsetSrcScored) {
                    ++fbK0Count;
                    if (sampleId == 0xFFu) {
                        sampleId = m.mat_id;
                    }
                } else {
                    ++missCount;
                }
            }
        }
    }
    if (outStats7) {
        outStats7[1] = resolvedCount;
        outStats7[2] = sampleId;
        outStats7[3] = fbExactCount;
        outStats7[4] = fbK0Count;
        outStats7[5] = missCount;
        outStats7[6] = uniqueCnt;
    }
    return hw;
}

__attribute__((visibility("hidden"))) uint64_t bb_gx_get_csm_last_vis_mask(uint32_t cascadeIdx) noexcept {
    if (cascadeIdx >= 4u) {
        return 0ULL;
    }
    return __atomic_load_n(&g_csm_last_vis_mask[cascadeIdx], __ATOMIC_ACQUIRE);
}

__attribute__((visibility("hidden"))) bool bb_gx_compute_csm_cascade_matrices(
    const void* pCsmMgr, const uint8_t* passCtx, const float lightDirArr[4], uint32_t cascadeIdx,
    float outView[4][4], float outProj[4][4]) noexcept {
    if (cascadeIdx >= 4u || !isSaneGuestPtr(pCsmMgr) || !passCtx || !lightDirArr ||
        !outView || !outProj) {
        return false;
    }
    const auto* csm = reinterpret_cast<const gx_csm::GXCsmManagerLayout*>(pCsmMgr);
    const gx_csm::GXCsmCascadeProjector* proj = csm->projectors[cascadeIdx];
    if (!isSaneGuestPtr(proj) || proj->atlasWidth == 0u) {
        return false;
    }
    // Build a stack-local projector reading ONLY CPU-1-owned `cascadeConfigs[c]` (written by
    // `sub_eac210` earlier on this thread) + immutable projector dimensions (`atlasWidth`,
    // `resolutionShift`). Zero overlap with fields written by CPU 2 `sub_eacb30 op=0` -> 0 race!
    gx_csm::GXCsmCascadeProjector tmpProj{};
    std::memcpy(reinterpret_cast<uint8_t*>(&tmpProj) + 0x08u,
                &csm->cascadeConfigs[cascadeIdx], 0x13u * 4u);
    tmpProj.shadowColorRgba8 = csm->cascadeConfigs[cascadeIdx].shadowColorRgba8;
    tmpProj.atlasWidth = proj->atlasWidth;
    tmpProj.resolutionShift = proj->resolutionShift;

    alignas(16) float alignedLightDir[4] = {
        lightDirArr[0], lightDirArr[1], lightDirArr[2], lightDirArr[3],
    };
    alignas(16) float tmpView[4][4]{};
    alignas(16) float tmpProjMat[4][4]{};
    using FnCalcProj = void (GX_SYSV_ABI*)(const void*, void*, void*, const void*, const void*);
    reinterpret_cast<FnCalcProj>(GX_VMA(0xeb0f00ULL))(
        &tmpProj, tmpView, tmpProjMat, passCtx + 0x120u, alignedLightDir);
    std::memcpy(outView, tmpView, sizeof(tmpView));
    std::memcpy(outProj, tmpProjMat, sizeof(tmpProjMat));
    return true;
}

__attribute__((visibility("hidden"))) bool bb_gx_enqueue_csm_shadow_mdi_view(
    uint32_t csmFrameId, const void* pCsmMgr, const float lightView[4][4],
    const float lightProj[4][4], uint32_t cascadeIdx, uint64_t visMask64,
    uint32_t* outBatchId, uint32_t* outViewIdx) noexcept {
    if (outBatchId) *outBatchId = 0u;
    if (outViewIdx) *outViewIdx = 0u;
    if (csmFrameId == 0u || cascadeIdx >= 4u || visMask64 == 0ULL ||
        !isSaneGuestPtr(pCsmMgr) || !lightView || !lightProj ||
        gx_direct_vk::GpuShadowMdiMode() != 1u) {
        return false;
    }
    gx_direct_vk::LocalShadowTimeSliceInfo tsInfo{};
    gx_direct_vk::GetLocalShadowTimeSliceInfo(tsInfo);
    const bool bisectForceLegacy = (tsInfo.flags & 8u) != 0u;
    __atomic_store_n(&g_shadow_bisect_force_legacy, bisectForceLegacy ? 1u : 0u, __ATOMIC_RELAXED);
    if (bisectForceLegacy || !gx_direct_vk::IsShadowMdiSkipAllowed()) {
        return false;
    }
    const auto* csm = reinterpret_cast<const gx_csm::GXCsmManagerLayout*>(pCsmMgr);

    // Multiply exact `lightView * lightProj` (matches sub_22911b0 row-vector convention 1:1).
    float vp[4][4];
    for (int r = 0; r < 4; ++r) {
        const float a0 = lightView[r][0];
        const float a1 = lightView[r][1];
        const float a2 = lightView[r][2];
        const float a3 = lightView[r][3];
        for (int c = 0; c < 4; ++c) {
            vp[r][c] = a0 * lightProj[0][c] +
                       a1 * lightProj[1][c] +
                       a2 * lightProj[2][c] +
                       a3 * lightProj[3][c];
        }
    }

    gx_csm::GxShadowMdiViewSubmit vsub{};
    // Extract exact 6 inward-pointing world frustum planes directly from `vp` columns (Standard-Z [0..1]).
    for (int k = 0; k < 4; ++k) {
        const float c0 = vp[k][0];
        const float c1 = vp[k][1];
        const float c2 = vp[k][2];
        const float c3 = vp[k][3];
        vsub.cull.frustum_planes[0][k] = c3 + c0; // Left:   clip.x >= -clip.w
        vsub.cull.frustum_planes[1][k] = c3 - c0; // Right:  clip.x <= +clip.w
        vsub.cull.frustum_planes[2][k] = c3 + c1; // Bottom: clip.y >= -clip.w
        vsub.cull.frustum_planes[3][k] = c3 - c1; // Top:    clip.y <= +clip.w
        vsub.cull.frustum_planes[4][k] = c2;      // Near:   clip.z >=  0
        vsub.cull.frustum_planes[5][k] = c3 - c2; // Far:    clip.z <= +clip.w
    }
    // Ortho directional light: w == 0 disables point-light range sphere cull in shadow_cull.comp.
    vsub.cull.light_pos_range[0] = 0.0f;
    vsub.cull.light_pos_range[1] = 0.0f;
    vsub.cull.light_pos_range[2] = 0.0f;
    vsub.cull.light_pos_range[3] = 0.0f;

    uint32_t vflags = (1u << 0) | fillActiveShadowDrawGroup(vsub.cull.active_draw_group);
    float lodCamPos[3]{0.0f, 0.0f, 0.0f};
    float lodCamScale = 1.0f;
    int32_t lodGlobalBias = 0;
    if (readMainCamLodParams(lodCamPos, lodCamScale, lodGlobalBias)) {
        vflags |= (1u << 5); // kCullViewFlagGpuLod
    }
    vsub.cull.vis_mask64 = visMask64;
    vsub.cull.view_flags = vflags;
    vsub.cull.min_angular_rad = 0.0f;
    vsub.cull.local_cull_scale_sq = 0.0f;
    vsub.cull.global_lod_bias = lodGlobalBias;
    vsub.cull.lod_cam_xyz_dist_scale[0] = lodCamPos[0];
    vsub.cull.lod_cam_xyz_dist_scale[1] = lodCamPos[1];
    vsub.cull.lod_cam_xyz_dist_scale[2] = lodCamPos[2];
    vsub.cull.lod_cam_xyz_dist_scale[3] = lodCamScale;
    vsub.cull.lod_dist_scale = 1.0f;
    vsub.cull.draw_dist_scale = 1.0f;

    std::memcpy(vsub.vp_row0, vp[0], 16u);
    std::memcpy(vsub.vp_row1, vp[1], 16u);
    std::memcpy(vsub.vp_row2, vp[2], 16u);
    std::memcpy(vsub.vp_row3, vp[3], 16u);
    vsub.eye_inv_far[0] = 0.0f;
    vsub.eye_inv_far[1] = 0.0f;
    vsub.eye_inv_far[2] = 0.0f;
    vsub.eye_inv_far[3] = 0.0f;
    vsub.viewport_dim = csm->atlasWidth;
    vsub.pass_kind = 1u; // CsmDepth (all active Q0..Q3 coalesce into 1 CPU-1-sealed batch!)
    vsub.depth_bias_const = 0.0f;
    vsub.depth_bias_slope = csm->cascadeConfigs[cascadeIdx].slopeScaleDepthBias;

    uint32_t batchId = 0u;
    uint32_t viewIdx = 0u;
    if (!gx_direct_vk::StaticMeshEnqueueCullView(csmFrameId, &vsub, batchId, viewIdx) ||
        batchId == 0u) {
        return false;
    }
    if (outBatchId) *outBatchId = batchId;
    if (outViewIdx) *outViewIdx = viewIdx;
    return true;
}

__attribute__((visibility("hidden"))) void bb_gx_end_csm_scene_filter() noexcept {
    __atomic_store_n(&g_csm_scene_filter.activePassCtx, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_csm_scene_filter.filterMode, gx_csm::kCsmFilterFull, __ATOMIC_RELAXED);
}

__attribute__((visibility("hidden"))) bool bb_gx_consume_csm_static_hash_mismatch(uint32_t cascadeIdx) noexcept {
    if (cascadeIdx >= 4u) {
        return false;
    }
    return __atomic_exchange_n(&g_csm_static_hash_mismatch[cascadeIdx], 0u, __ATOMIC_ACQ_REL) != 0u;
}

__attribute__((visibility("hidden"))) void bb_gx_read_csm_static_filter_stats(uint64_t* outStaticSkipped, uint64_t* outDynKept, uint64_t* outStaticBuilt) noexcept {
    if (outStaticSkipped) {
        *outStaticSkipped = __atomic_exchange_n(&g_csm_stat_static_skipped, 0ULL, __ATOMIC_RELAXED);
    }
    if (outDynKept) {
        *outDynKept = __atomic_exchange_n(&g_csm_stat_dyn_kept, 0ULL, __ATOMIC_RELAXED);
    }
    if (outStaticBuilt) {
        *outStaticBuilt = __atomic_exchange_n(&g_csm_stat_static_built, 0ULL, __ATOMIC_RELAXED);
    }
}

__attribute__((visibility("hidden"))) uint64_t bb_gx_peek_csm_static_built_total() noexcept {
    return __atomic_load_n(&g_csm_stat_static_built_total, __ATOMIC_RELAXED);
}

// Freeze the just-completed CPU 1 frame's `entity_live_state[]` snapshot BEFORE Frame F+1
// shadow passes, `drainRetiredTexEntitiesOnce()`, or `wantResync` can zero/retire slots while
// Render Thread is still executing Frame F's `bb_gx_emit_gbuf_mdi_draw(prevFid)` (refs #103).
static inline void freezeCompletedGbufEntityStates() noexcept {
    static uint32_t s_last_frozen_gbuf_fid = 0u;
    const uint32_t prevFid = __atomic_load_n(&g_gbuf_mdi_cur_frame_id, __ATOMIC_ACQUIRE);
    if (prevFid != 0u &&
        __atomic_exchange_n(&s_last_frozen_gbuf_fid, prevFid, __ATOMIC_ACQ_REL) != prevFid) {
        gx_direct_vk::GbufMdiFreezeEntityStates(prevFid);
    }
}

__attribute__((visibility("hidden"))) void bb_gx_advance_csm_static_frame() noexcept {
    if (__atomic_exchange_n(&g_csm_frame_advanced_by_main, 0u, __ATOMIC_ACQ_REL) == 0u) {
        freezeCompletedGbufEntityStates();
        const uint32_t f = __atomic_add_fetch(&g_csm_static_frame, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gx_csm::g_rt_mixed_cur_frame, f, __ATOMIC_RELAXED);
        rotateLiveAreaDrawGroupBank();
    }
}

__attribute__((visibility("hidden"))) void bb_gx_tick_local_shadow_frame() noexcept {
    // Freeze prior frame's G-Buffer MDI entity state snapshot before Frame F+1 passes run.
    freezeCompletedGbufEntityStates();
    // Seal any previous frame's open Local Shadow batch before advancing the frame counter.
    gx_direct_vk::StaticMeshSealActiveCullBatchByKind(0u);
    __atomic_fetch_add(&g_local_shadow_frame, 1u, __ATOMIC_RELAXED);
    const uint32_t f = __atomic_add_fetch(&g_csm_static_frame, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gx_csm::g_rt_mixed_cur_frame, f, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_frame_advanced_by_main, 1u, __ATOMIC_RELEASE);
    rotateLiveAreaDrawGroupBank();
}

__attribute__((visibility("hidden"))) void bb_gx_reset_csm_static_tracker() noexcept {
    for (uint32_t i = 0u; i < 4096u; ++i) {
        __atomic_store_n(&g_csm_rigid_tracker[i], 0ULL, __ATOMIC_RELAXED);
    }
    for (uint32_t c = 0u; c < 4u; ++c) {
        __atomic_store_n(&g_csm_built_static_sig[c], 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_csm_static_hash_mismatch[c], 0u, __ATOMIC_RELAXED);
    }
}

__attribute__((visibility("hidden"))) void GX_SYSV_ABI
bb_gx_note_dol_stream_burst(uint32_t frames) noexcept {
    if (frames == 0u) {
        return;
    }
    const uint32_t clamped = (frames > 3600u) ? 3600u : frames;
    const uint32_t cur = __atomic_load_n(&g_csm_static_frame, __ATOMIC_RELAXED);
    uint32_t target = cur + clamped;
    if (target == 0u) {
        target = 1u;
    }
    uint32_t prev = __atomic_load_n(&g_mdi_dol_burst_until_frame, __ATOMIC_RELAXED);
    while (prev == 0u || static_cast<int32_t>(target - prev) > 0) {
        if (__atomic_compare_exchange_n(&g_mdi_dol_burst_until_frame, &prev, target, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

// ============================================================================
// 0x22956b0: sub_22956b0 (133 bytes)
// Executes deferred listener command task (vtable 0x5361010) and frees self
// ============================================================================
void sub_22956b0(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    void* pHeap688 = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
    uint32_t csmFilterMode = gx_csm::kCsmFilterFull;
    uint32_t csmCascadeIdx = 0u;
    uint8_t jobKind = kJobKindFullListener;
    uint8_t splitGroupIdx = 0xFFu;
    uint8_t splitJobSlot = 0xFFu;
    // Guard against partial BB_GX_SKIP bisection skipping 0x2295500 (guest allocates 0x18-byte job
    // without +0x18..+0x97 extended fields) while 0x22956b0 stays native.
    if (__atomic_load_n(&g_csm_sub2295500_active, __ATOMIC_ACQUIRE) != 0u) {
        const auto* job = reinterpret_cast<const DeferredListenerJob*>(selfBytes);
        csmFilterMode = job->csmFilterMode;
        csmCascadeIdx = job->csmCascadeIdx;
        jobKind = job->jobKind;
        splitGroupIdx = job->splitGroupIdx;
        splitJobSlot = job->splitJobSlot;
    }

    const auto xray_fn = gx_adhoc_opt::XRayRecorder();
    const bool xray_on = (xray_fn != nullptr) && gx_adhoc_opt::ShouldSampleXRay1of8();

    void* pCtx10 = *reinterpret_cast<void**>(selfBytes + 0x10);
    void* vtbl10 = *reinterpret_cast<void**>(pCtx10);
    const uint64_t t0 = xray_on ? gx_adhoc_opt::ReadTsc() : 0ULL;
    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(static_cast<uint8_t*>(vtbl10) + 0x78))(pCtx10);
    const uint64_t t1 = xray_on ? gx_adhoc_opt::ReadTsc() : 0ULL;

    void* pArg10 = *reinterpret_cast<void**>(selfBytes + 0x10);
    uint64_t xray_visit_tag = (0x05ULL << 56u) | 0x2295002ULL;
    if (jobKind == kJobKindBvhBatch) {
        xray_visit_tag = (0x05ULL << 56u) | 0x2295100ULL;
        executeBvhBatchWithCsmFilter(reinterpret_cast<const DeferredListenerJob*>(selfBytes),
                                     pArg10, xray_on, xray_fn);
    } else if (jobKind == kJobKindBvhLeafRange) {
        xray_visit_tag = (0x05ULL << 56u) | 0x2295101ULL;
        executeBvhLeafRangeWithCsmFilter(reinterpret_cast<const DeferredListenerJob*>(selfBytes),
                                         pArg10, xray_on, xray_fn);
    } else if (jobKind == kJobKindFlatRange) {
        xray_visit_tag = (0x05ULL << 56u) | 0x2295102ULL;
        executeFlatListenerRange(reinterpret_cast<const DeferredListenerJob*>(selfBytes), pArg10);
    } else {
        void* pTarget08 = *reinterpret_cast<void**>(selfBytes + 0x08);
        if (xray_on && pTarget08 != nullptr) [[unlikely]] {
            const uintptr_t vt_addr = *reinterpret_cast<const uintptr_t*>(pTarget08);
            const uintptr_t img_base = GX_VMA(0ULL);
            const uint64_t vt_off =
                (img_base != 0u && vt_addr >= img_base && (vt_addr - img_base) < 0x08000000ULL)
                    ? static_cast<uint64_t>(vt_addr - img_base)
                    : (static_cast<uint64_t>(vt_addr) & 0x00FFFFFFFFFFFFFFULL);
            xray_visit_tag = (0xF3ULL << 56u) | vt_off;
        }
        bool handledGbufFull = false;
        if (csmFilterMode == gx_csm::kCsmFilterFull && gx_direct_vk::GpuGbufMdiMode() != 0u &&
            pTarget08 != nullptr && pArg10 != nullptr &&
            *reinterpret_cast<const uintptr_t*>(pArg10) ==
                GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor)) {
            const uint8_t* jobPassCtx =
                *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(pArg10) + 0x80);
            if (isSaneGuestPtr(jobPassCtx) &&
                *reinterpret_cast<const uint32_t*>(jobPassCtx + 0x114) == 0x3eu &&
                *reinterpret_cast<const uint32_t*>(jobPassCtx + 0x110) == 0u) {
                const uintptr_t tVtbl = *reinterpret_cast<const uintptr_t*>(pTarget08);
                if (tVtbl == GX_VMA(gx_csm::kVmaVtblSceneBvhListener)) {
                    handledGbufFull =
                        executeLocalShadowBvhSync(pTarget08, static_cast<uint8_t*>(pArg10));
                } else if (tVtbl == GX_VMA(gx_csm::kVmaVtblFlatListener)) {
                    DeferredListenerJob syncJob{};
                    syncJob.pTarget = pTarget08;
                    syncJob.rangeStart = 0u;
                    syncJob.rangeEnd = 0xFFFFFFFFu;
                    executeFlatListenerRange(&syncJob, pArg10);
                    handledGbufFull = true;
                }
            }
        }
        if (!handledGbufFull) {
            invokeBvhListenerWithCsmFilter(pTarget08, pArg10, csmFilterMode, csmCascadeIdx);
        }
    }
    const uint64_t t2 = xray_on ? gx_adhoc_opt::ReadTsc() : 0ULL;

    pCtx10 = *reinterpret_cast<void**>(selfBytes + 0x10);
    vtbl10 = *reinterpret_cast<void**>(pCtx10);
    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(static_cast<uint8_t*>(vtbl10) + 0x80))(pCtx10);
    const uint64_t t3 = xray_on ? gx_adhoc_opt::ReadTsc() : 0ULL;

    pCtx10 = *reinterpret_cast<void**>(selfBytes + 0x10);
    if (splitGroupIdx < kMaxBvhSplitGroups) {
        void* myInstMgr = nullptr;
        uint8_t* subPassCtx = nullptr;
        if (pCtx10 != nullptr) {
            subPassCtx = *reinterpret_cast<uint8_t**>(
                static_cast<uint8_t*>(pCtx10) + gx_csm::kVisitorOwnedPassCtxOffset);
            if (subPassCtx != nullptr &&
                *reinterpret_cast<uint64_t*>(subPassCtx + gx_csm::kPassCtxParentRefOffset) == 0ULL) {
                myInstMgr = *reinterpret_cast<void**>(subPassCtx + gx_csm::kPassCtxInstMgrOffset);
                *reinterpret_cast<void**>(subPassCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
            }
        }
        void* mergedInstMgr = finishBvhSplitGroupJob(splitGroupIdx, splitJobSlot, myInstMgr);
        if (mergedInstMgr != nullptr) {
            if (subPassCtx != nullptr &&
                *reinterpret_cast<uint64_t*>(subPassCtx + gx_csm::kPassCtxParentRefOffset) == 0ULL) {
                *reinterpret_cast<void**>(subPassCtx + gx_csm::kPassCtxInstMgrOffset) = mergedInstMgr;
            } else {
                destroyAndFreeInstancingManager(mergedInstMgr);
            }
        }
    }
    const uint64_t t4 = xray_on ? gx_adhoc_opt::ReadTsc() : 0ULL;
    if (pCtx10 != nullptr) {
        vtbl10 = *reinterpret_cast<void**>(pCtx10);
        (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(vtbl10))(pCtx10);
        void* heapVtbl = *reinterpret_cast<void**>(pHeap688);
        (*reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap688, pCtx10);
        *reinterpret_cast<void**>(selfBytes + 0x10) = nullptr;
    }
    if (xray_on) [[unlikely]] {
        const uint64_t t5 = gx_adhoc_opt::ReadTsc();
        if (t1 >= t0) xray_fn((0x05ULL << 56u) | 0x2295001ULL, (t1 - t0) << 3u);
        if (t2 >= t1) xray_fn(xray_visit_tag, (t2 - t1) << 3u);
        if (t3 >= t2) xray_fn((0x05ULL << 56u) | 0x2295003ULL, (t3 - t2) << 3u);
        if (t4 >= t3) xray_fn((0x05ULL << 56u) | 0x2295004ULL, (t4 - t3) << 3u);
        if (t5 >= t4) xray_fn((0x05ULL << 56u) | 0x2295005ULL, (t5 - t4) << 3u);
    }

    void* pFreeHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x5361010ULL);
    void* freeVtbl = *reinterpret_cast<void**>(pFreeHeap);
    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(static_cast<uint8_t*>(freeVtbl) + 0x70))(pFreeHeap, selfBytes);
}

// ============================================================================
// 0x2295500: sub_2295500 (276 bytes)
// Dispatches render callback across registered listeners [pSelf+0x18 .. +0x20)
// ============================================================================
void sub_2295500(void* pSelf, void* pContext) {
    if (__atomic_load_n(&g_csm_sub2295500_active, __ATOMIC_RELAXED) == 0u) {
        __atomic_store_n(&g_csm_sub2295500_active, 1u, __ATOMIC_RELEASE);
    }
    const uintptr_t ctxVtblAddr =
        isSaneGuestPtr(pContext) ? *reinterpret_cast<const uintptr_t*>(pContext) : 0ULL;
    const bool isSceneVisitor =
        (ctxVtblAddr == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor) ||
         ctxVtblAddr == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor));

    uint32_t csmFilterMode = gx_csm::kCsmFilterFull;
    uint32_t csmCascadeIdx = 0u;
    const void* activePassCtx = __atomic_load_n(&g_csm_scene_filter.activePassCtx, __ATOMIC_ACQUIRE);
    if (activePassCtx != nullptr && isSceneVisitor) {
        const void* visitorPassCtx =
            *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(pContext) + 0x80);
        if (visitorPassCtx == activePassCtx) {
            csmFilterMode = __atomic_load_n(&g_csm_scene_filter.filterMode, __ATOMIC_RELAXED);
            csmCascadeIdx = __atomic_load_n(&g_csm_scene_filter.cascadeIdx, __ATOMIC_RELAXED);
            if (csmFilterMode == gx_csm::kCsmFilterDynamicOverlay) {
                // passId=0x3d entered the default G-Buffer branch in sub_22f8a80 (mask|=0x1, occ=1).
                // Restore the exact CSM shadow-caster mask (0x2) and disable occlusion culling BEFORE
                // sub_2295500 clones pContext for parallel listener workers.
                uint8_t* visBytes = static_cast<uint8_t*>(pContext);
                uint64_t& drawMask = *reinterpret_cast<uint64_t*>(visBytes + 0x08);
                drawMask = (drawMask & ~0x3FULL) | 0x2ULL;
                visBytes[0x10] = 0u;
            } else if ((csmFilterMode == gx_csm::kCsmFilterStaticOnly ||
                        csmFilterMode == gx_csm::kCsmFilterFullMdi) &&
                       csmCascadeIdx < 4u) {
                const uint64_t csmVis = *reinterpret_cast<const uint64_t*>(
                    static_cast<const uint8_t*>(pContext) + 0x08);
                __atomic_store_n(&g_csm_last_vis_mask[csmCascadeIdx], csmVis, __ATOMIC_RELEASE);
            }
        }
    }

    const bool bvhSplitOn = gx_adhoc_opt::BvhSplitEnabled();
    auto submitDeferredJob = [](DeferredListenerJob* job) noexcept {
        uint8_t* pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
        if (!gx_worker_pool_submit_fast_c0(pGlobal6c8 + 0x278, job)) {
            uint8_t* pQueueOwner = *reinterpret_cast<uint8_t**>(pGlobal6c8 + 0x278);
            sub_e47ab0(pQueueOwner + 0x18, job);
        }
        if (pGlobal6c8[0x2e0] != 0) {
            *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) = 1;
        }
        pGlobal6c8[0x2a9] = 1;
    };

    // Guard against non-SceneVisitor callers (e.g. GXDecalManager_SpawnDecal passing a Decal
    // query visitor whose +0x80 is NOT a GXPassContext*): only inspect +0x80 on verified SceneVisitors.
    uint8_t* visitorPassCtx = isSceneVisitor
        ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pContext) + 0x80)
        : nullptr;
    const uint32_t visitorViewIdx = isSaneGuestPtr(visitorPassCtx)
        ? *reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x110)
        : 0u;
    const uint32_t passId = isSaneGuestPtr(visitorPassCtx)
        ? *reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x114)
        : 0u;
    const bool isLocalShadowPass = isSceneVisitor && isSaneGuestPtr(visitorPassCtx) &&
                                   gx_csm::IsLocalShadowViewPass(visitorViewIdx, passId);
    if (csmFilterMode != gx_csm::kCsmFilterFull) {
        gx_direct_vk::LocalShadowTimeSliceInfo tsInfo{};
        gx_direct_vk::GetLocalShadowTimeSliceInfo(tsInfo);
        __atomic_store_n(&g_shadow_bisect_force_legacy, ((tsInfo.flags & 8u) != 0u) ? 1u : 0u,
                         __ATOMIC_RELAXED);
    }

    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    if (isLocalShadowPass &&
        tryExecuteLocalShadowSplitPass(selfBytes, static_cast<uint8_t*>(pContext),
                                       visitorPassCtx, visitorViewIdx, passId)) {
        return;
    }
    if (isLocalShadowPass && gx_direct_vk::GpuShadowMdiMode() == 1u &&
        resolveLocalShadowFaceEntry(visitorViewIdx, passId) != nullptr) {
        // Non-split local shadow pass (e.g. spotlight faceType==6 or collect overflow):
        // clear per-passId RT MixedMdi skip state before any draws of this pass run.
        emitShadowMdiSkipEndPacket(visitorPassCtx, 0u, 4u, /*clearPass=*/true);
    }
    // Tier 2 Static G-Buffer MDI (Step 3.1 Phase A): when BB_GPU_GBUF_MDI != 0, emit strictly
    // ONE serial Render-Thread callback per main-scene frame on `passId == 0x3e, viewIdx == 0`
    // at `(subPass=4, phase=1)` — strictly AFTER `(3, 3)` `OMSetRenderTargets` and BEFORE `(4, 5)` draws.
    const bool isMainSceneGbufSync =
        isSceneVisitor && isSaneGuestPtr(visitorPassCtx) && passId == 0x3eu &&
        (*reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x110) == 0u) &&
        gx_direct_vk::GpuGbufMdiMode() != 0u;
    if (isMainSceneGbufSync) {
        static uint32_t s_gbuf_mdi_frame_seq = 0u;
        static uint32_t s_gbuf_mdi_last_main_frame = 0u;
        const uint32_t curMainFrame =
            __atomic_load_n(&gx_csm::g_rt_mixed_cur_frame, __ATOMIC_ACQUIRE);
        if (__atomic_exchange_n(&s_gbuf_mdi_last_main_frame, curMainFrame, __ATOMIC_ACQ_REL) !=
            curMainFrame) {
            freezeCompletedGbufEntityStates();
            drainRetiredTexEntitiesOnce();
            maybeRehashMdiTableIfHighTombstones();
            uint32_t fid = __atomic_add_fetch(&s_gbuf_mdi_frame_seq, 1u, __ATOMIC_RELAXED);
            if (fid == 0u) {
                fid = __atomic_add_fetch(&s_gbuf_mdi_frame_seq, 1u, __ATOMIC_RELAXED);
            }
            __atomic_store_n(&g_gbuf_mdi_cur_frame_id, fid, __ATOMIC_RELEASE);
            const bool gbufActiveNow = (gx_direct_vk::GpuGbufMdiMode() == 1u) &&
                                       gx_direct_vk::IsGbufMdiSkipAllowed();
            __atomic_store_n(&g_gbuf_mdi_frame_skip_active, gbufActiveNow ? 1u : 0u, __ATOMIC_RELEASE);
            const uint64_t gbufVisMask =
                *reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(pContext) + 0x08);
            if (gbufVisMask != 0ULL) {
                const uint64_t packedFrameFlags =
                    static_cast<uint64_t>(fid) | (gbufActiveNow ? (1ULL << 33u) : 0ULL);
                emitGbufMdiDrawPacket(visitorPassCtx, 4u, 1u, gbufVisMask, packedFrameFlags);
            }
        }
    }
    // Stage 3 Phase B (Step 3.2B-2): Independent Skinned G-Buffer MDI packet on Main Scene
    // (`passId == 0x3e, viewIdx == 0`, works even when `BB_GPU_GBUF_MDI=0`!). Fires once per frame
    // at `(subPass=4, phase=1)` right after `0x2219540` (`LightEnvTable::CompactAndAssignIndices`).
    const bool isMainSceneSkinGbuf =
        isSceneVisitor && isSaneGuestPtr(visitorPassCtx) && passId == 0x3eu &&
        (*reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x110) == 0u) &&
        gx_direct_vk::GpuSkinGbufActive();
    if (isMainSceneSkinGbuf) {
        static uint64_t s_skin_gbuf_last_seq = 0ULL;
        const uint64_t curSkinSeq = gx_direct_vk::GpuSkinCurrentSnapSeq();
        if (curSkinSeq != 0ULL &&
            __atomic_exchange_n(&s_skin_gbuf_last_seq, curSkinSeq, __ATOMIC_ACQ_REL) != curSkinSeq) {
            emitSkinGbufMdiDrawPacket(visitorPassCtx, 4u, 1u, curSkinSeq, 1ULL);
        }
    }
    // Stage 3 Phase B (Step 3.2D): Independent 720p Skinned Velocity MDI packet on Main Scene
    // (`passId == 0x3e, viewIdx == 0, subPass=0x2f, phase=1`, 100% independent of `BB_GPU_SKIN_GBUF`).
    // Executes right after `(0x2e, 1..5)` (clear velWrap + bind RT0/DB + depth downsample + viewport)
    // and strictly before `(0x30, 0)` `sub_e64430` consumer.
    const bool isMainSceneSkinVel =
        isSceneVisitor && isSaneGuestPtr(visitorPassCtx) && passId == 0x3eu &&
        (*reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x110) == 0u) &&
        (visitorPassCtx[0x52d] != 0u) &&
        gx_direct_vk::GpuSkinVelActive();
    if (isMainSceneSkinVel) {
        static uint64_t s_skin_vel_last_seq = 0ULL;
        const uint64_t curSkinSeq = gx_direct_vk::GpuSkinCurrentSnapSeq();
        if (curSkinSeq != 0ULL &&
            __atomic_exchange_n(&s_skin_vel_last_seq, curSkinSeq, __ATOMIC_ACQ_REL) != curSkinSeq) {
            emitSkinVelMdiDrawPacket(visitorPassCtx, 0x2fu, 1u, curSkinSeq, 1ULL);
        }
    }
    void** pCur = *reinterpret_cast<void***>(selfBytes + 0x18);
    void** pEnd = *reinterpret_cast<void***>(selfBytes + 0x20);
    while (pCur != pEnd) {
        void* pListener = *pCur;
        const uintptr_t lisVtbl = pListener ? *reinterpret_cast<const uintptr_t*>(pListener) : 0ULL;
        const bool isBvhListener = (lisVtbl == GX_VMA(gx_csm::kVmaVtblSceneBvhListener));
        const bool isFlatListener = (lisVtbl == GX_VMA(gx_csm::kVmaVtblFlatListener));
        // StaticOnly pass builds the immutable MapPiece / stationary rigid Obj static CSM quadrant:
        // include BOTH SceneBvhListener and FlatListener (which also hosts static Map/Obj props),
        // skipping only non-geometry SFX / decal / sky listeners.
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly && !isBvhListener && !isFlatListener) {
            ++pCur;
            continue;
        }
        // Local shadow passes (passId 5..0x34, cubemaps & spotlights) only cast shadows from
        // 3D scene geometry (SceneBvhListener + FlatListener). Never run SFX / FFX particle,
        // light-shaft, sky, or decal listeners in local shadow passes when bit 0 is enabled!
        if (isLocalShadowPass && !isBvhListener && !isFlatListener) {
            ++pCur;
            continue;
        }
        void* ctxVtbl = *reinterpret_cast<void**>(pContext);
        uint8_t mode = (*reinterpret_cast<uint8_t (GX_SYSV_ABI **)(void*)>(static_cast<uint8_t*>(ctxVtbl) + 0x48))(pContext);
        if (mode == 1 && *reinterpret_cast<uint8_t*>(GX_VMA(0x513ad19ULL)) != 0 && *reinterpret_cast<uint8_t*>(GX_VMA(0x513ad1bULL)) != 0) {
            if (csmFilterMode == gx_csm::kCsmFilterStaticOnly) {
                // Execute Pass A (StaticOnly) synchronously using the exact same cloned-visitor
                // lifecycle as sub_22956b0 so Pass A finishes reading csm->cullVolumes[c] BEFORE
                // Pass B (DynamicOverlay, passId=0x3d) calls sub_eac680 for the same cascade.
                void* pHeap688 = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                ctxVtbl = *reinterpret_cast<void**>(pContext);
                void* pClonedCtx = (*reinterpret_cast<void* (GX_SYSV_ABI **)(void*, void*)>(
                    static_cast<uint8_t*>(ctxVtbl) + 0x70))(pContext, pHeap688);
                if (pClonedCtx != nullptr) {
                    void* clonedVtbl = *reinterpret_cast<void**>(pClonedCtx);
                    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(static_cast<uint8_t*>(clonedVtbl) + 0x78))(pClonedCtx);
                    invokeBvhListenerWithCsmFilter(pListener, pClonedCtx, csmFilterMode, csmCascadeIdx);
                    clonedVtbl = *reinterpret_cast<void**>(pClonedCtx);
                    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(static_cast<uint8_t*>(clonedVtbl) + 0x80))(pClonedCtx);
                    clonedVtbl = *reinterpret_cast<void**>(pClonedCtx);
                    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*)>(clonedVtbl))(pClonedCtx);
                    void* heapVtbl = *reinterpret_cast<void**>(pHeap688);
                    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(static_cast<uint8_t*>(heapVtbl) + 0x70))(pHeap688, pClonedCtx);
                }
                ++pCur;
                continue;
            }

            const bool isImmediateVisitor =
                (pContext != nullptr &&
                 *reinterpret_cast<const uintptr_t*>(pContext) ==
                     GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
            bool dispatched = false;

            // 1. Parallel SceneBvhListener subtree splitting (eliminates single-thread BVH straggler)
            if (bvhSplitOn && isBvhListener && isImmediateVisitor) {
                auto* lisBytes = static_cast<uint8_t*>(pListener);
                auto* visBytes = static_cast<uint8_t*>(pContext);
                void* pRoot = *reinterpret_cast<void**>(lisBytes + gx_csm::kBvhListenerRootOffset);
                void* pExtra = *reinterpret_cast<void**>(lisBytes + gx_csm::kBvhListenerExtraOffset);
                const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
                const bool occEnabled =
                    ((*reinterpret_cast<uint8_t (GX_SYSV_ABI **)(void*)>(
                          static_cast<uint8_t*>(ctxVtbl) + 0x30))(pContext) != 0u);
                const uintptr_t bvhAVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeA);
                const uintptr_t bvhBVtbl = GX_VMA(gx_csm::kVmaVtblBvhTreeB);
                const uint32_t maxJobs =
                    (csmFilterMode == gx_csm::kCsmFilterFull ||
                     csmFilterMode == gx_csm::kCsmFilterFullMdi)
                        ? kMaxBvhSplitJobs
                        : 8u;

                constexpr uint32_t kFrontierCap = 64u;
                void* frontier[kFrontierCap];
                uint32_t frontierCount = 0u;
                void* leafHosts[kFrontierCap];
                uint32_t leafHostCount = 0u;
                bool recognizedRoot = false;

                if (pRoot != nullptr) {
                    const uintptr_t rVtbl = *reinterpret_cast<const uintptr_t*>(pRoot);
                    if (rVtbl == bvhBVtbl) {
                        recognizedRoot = true;
                        auto* rb = static_cast<uint8_t*>(pRoot);
                        void* pChildTree = *reinterpret_cast<void**>(rb + gx_csm::kBvhTreeBChildTreeOffset);
                        if (pChildTree != nullptr) {
                            frontier[frontierCount++] = pChildTree;
                        }
                        if (bvhNodePassesReadOnlyFilters(rb, visMask, occEnabled, visBytes) &&
                            *reinterpret_cast<void**>(rb + gx_csm::kBvhLeavesEndOffset) !=
                                *reinterpret_cast<void**>(rb + gx_csm::kBvhLeavesBeginOffset)) {
                            leafHosts[leafHostCount++] = pRoot;
                        }
                    } else if (rVtbl == bvhAVtbl) {
                        recognizedRoot = true;
                        frontier[frontierCount++] = pRoot;
                    }
                }

                if (recognizedRoot) {
                    // Bloodborne's Yharnam octree splits down to 3 entities (0x513ad2c=3), so indoor
                    // rooms (Iosefka's Clinic, Lecture Building) sit 4..8 levels deep inside a single
                    // outer octant. Descend up to 12 BFS waves until the frontier reaches ~48 visible
                    // subtrees so LPT scheduling spreads dense room subtrees evenly across 12 workers.
                    const uint32_t targetFrontier = (maxJobs >= 10u) ? 48u : (maxJobs * 3u);
                    for (uint32_t wave = 0u; wave < 12u && frontierCount > 0u && frontierCount < targetFrontier; ++wave) {
                        void* nextFrontier[kFrontierCap];
                        uint32_t nextCount = 0u;
                        bool expandedAny = false;
                        for (uint32_t i = 0u; i < frontierCount; ++i) {
                            auto* nb = static_cast<uint8_t*>(frontier[i]);
                            if (*reinterpret_cast<const uintptr_t*>(nb) != bvhAVtbl) {
                                if (nextCount < kFrontierCap) {
                                    nextFrontier[nextCount++] = nb;
                                }
                                continue;
                            }
                            if (!bvhNodePassesReadOnlyFilters(nb, visMask, occEnabled, visBytes)) {
                                continue; // Pruned by mask, occlusion, or frustum
                            }
                            void** chBegin = *reinterpret_cast<void***>(nb + gx_csm::kBvhChildrenBeginOffset);
                            void** chEnd = *reinterpret_cast<void***>(nb + gx_csm::kBvhChildrenEndOffset);
                            const uint32_t chCount =
                                (chEnd > chBegin) ? static_cast<uint32_t>(chEnd - chBegin) : 0u;
                            const bool hasLeaves =
                                (*reinterpret_cast<void**>(nb + gx_csm::kBvhLeavesEndOffset) !=
                                 *reinterpret_cast<void**>(nb + gx_csm::kBvhLeavesBeginOffset)) &&
                                ((*reinterpret_cast<const uint32_t*>(nb + gx_csm::kBvhLeafMaskOffset) &
                                  static_cast<uint32_t>(visMask)) != 0u) &&
                                ((*reinterpret_cast<const uint32_t*>(nb + gx_csm::kBvhLeafMaskOffset + 4u) &
                                  static_cast<uint32_t>(visMask >> 32)) != 0u);
                            const uint32_t rem = frontierCount - 1u - i;
                            if (chCount > 0u && nextCount + chCount + rem <= kFrontierCap &&
                                (!hasLeaves || leafHostCount < kFrontierCap)) {
                                if (hasLeaves) {
                                    leafHosts[leafHostCount++] = nb;
                                }
                                for (uint32_t c = 0u; c < chCount; ++c) {
                                    void* ch = chBegin[c];
                                    if (ch == nullptr) {
                                        continue;
                                    }
                                    if (*reinterpret_cast<const uintptr_t*>(ch) == bvhAVtbl &&
                                        !bvhNodePassesReadOnlyFilters(static_cast<const uint8_t*>(ch),
                                                                      visMask, occEnabled, visBytes)) {
                                        continue;
                                    }
                                    nextFrontier[nextCount++] = ch;
                                }
                                expandedAny = true;
                            } else if (chCount == 0u && hasLeaves && leafHostCount < kFrontierCap) {
                                leafHosts[leafHostCount++] = nb;
                                expandedAny = true;
                            } else if (nextCount < kFrontierCap) {
                                nextFrontier[nextCount++] = nb;
                            }
                        }
                        frontierCount = nextCount;
                        for (uint32_t i = 0u; i < nextCount; ++i) {
                            frontier[i] = nextFrontier[i];
                        }
                        if (!expandedAny) {
                            break;
                        }
                    }

                    // Special case: if expansion reduced to 0 subtrees and a single huge leafHost
                    // (e.g., an indoor room whose props sit in one BVH leaf node >= 32 entities),
                    // split that leaf node's `[+0x28 .. +0x30)` array by range across up to 6 workers.
                    if (frontierCount == 0u && leafHostCount == 1u) {
                        auto* lh = static_cast<uint8_t*>(leafHosts[0]);
                        void** lb = *reinterpret_cast<void***>(lh + gx_csm::kBvhLeavesBeginOffset);
                        void** le = *reinterpret_cast<void***>(lh + gx_csm::kBvhLeavesEndOffset);
                        const uint32_t lcnt = (le > lb) ? static_cast<uint32_t>(le - lb) : 0u;
                        if (lcnt >= 32u) {
                            uint32_t numJobs = (lcnt + 15u) / 16u;
                            if (numJobs > 6u) {
                                numJobs = 6u;
                            }
                            const uint32_t chunk = (lcnt + numJobs - 1u) / numJobs;
                            const uint32_t actualJobs = (lcnt + chunk - 1u) / chunk;
                            const bool hasCsmSig =
                                (csmFilterMode == gx_csm::kCsmFilterDynamicOnly && csmCascadeIdx < 4u);
                            uint8_t splitGroupIdx = 0xFFu;
                            bool groupOk = true;
                            if (actualJobs > 1u) {
                                splitGroupIdx = allocBvhSplitGroup(actualJobs, csmFilterMode, csmCascadeIdx, hasCsmSig);
                                if (hasCsmSig && splitGroupIdx >= kMaxBvhSplitGroups) {
                                    groupOk = false;
                                }
                            }
                            if (groupOk) {
                                void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                                void* heapVtbl = *reinterpret_cast<void**>(pHeap);
                                auto allocFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, uint64_t, uint64_t)>(
                                    static_cast<uint8_t*>(heapVtbl) + 0x58);
                                auto cloneFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, void*)>(
                                    static_cast<uint8_t*>(ctxVtbl) + 0x70);
                                DeferredListenerJob* jobs[6] = {};
                                uint32_t created = 0u;
                                bool allOk = true;
                                for (uint32_t start = 0u; start < lcnt; start += chunk) {
                                    const uint32_t stop = (start + chunk < lcnt) ? (start + chunk) : lcnt;
                                    auto* job = static_cast<DeferredListenerJob*>(
                                        allocFn(pHeap, sizeof(DeferredListenerJob), 8));
                                    if (job == nullptr) {
                                        allOk = false;
                                        break;
                                    }
                                    std::memset(job, 0, sizeof(DeferredListenerJob));
                                    job->vtbl = GX_VMA(0x5361010ULL);
                                    job->pTarget = lh;
                                    job->csmFilterMode = csmFilterMode;
                                    job->csmCascadeIdx = csmCascadeIdx;
                                    job->jobKind = kJobKindBvhLeafRange;
                                    job->splitGroupIdx = splitGroupIdx;
                                    job->splitJobSlot = static_cast<uint8_t>(created);
                                    job->rangeStart = start;
                                    job->rangeEnd = stop;
                                    jobs[created++] = job;
                                }
                                if (allOk && created == actualJobs) {
                                    jobs[0]->pExtraTarget = pExtra;
                                    for (uint32_t j = 0u; j < created; ++j) {
                                        jobs[j]->pClonedCtx = cloneFn(pContext, pHeap);
                                        submitDeferredJob(jobs[j]);
                                    }
                                    dispatched = true;
                                } else {
                                    auto freeFn = *reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(
                                        static_cast<uint8_t*>(heapVtbl) + 0x70);
                                    for (uint32_t j = 0u; j < created; ++j) {
                                        if (jobs[j] != nullptr) {
                                            freeFn(pHeap, jobs[j]);
                                        }
                                    }
                                    if (splitGroupIdx < kMaxBvhSplitGroups) {
                                        __atomic_store_n(&g_bvh_split_groups[splitGroupIdx].inUse, 0u, __ATOMIC_RELEASE);
                                    }
                                }
                            }
                        }
                    }

                    if (!dispatched && frontierCount == 0u && leafHostCount == 0u && pExtra == nullptr) {
                        if (csmFilterMode == gx_csm::kCsmFilterDynamicOnly && csmCascadeIdx < 4u) {
                            commitCsmStaticSignature(csmFilterMode, csmCascadeIdx, 0ULL, 0ULL, 0ULL, 0ULL);
                        }
                        dispatched = true;
                    } else if (!dispatched) {
                        const uint32_t totalUnits = frontierCount + leafHostCount;
                        uint32_t numJobs = (frontierCount >= 2u) ? frontierCount : ((totalUnits >= 2u) ? totalUnits : 1u);
                        if (numJobs > maxJobs) {
                            numJobs = maxJobs;
                        }
                        const uint32_t minJobsForSubtrees =
                            (frontierCount + kMaxBvhSubtreesPerJob - 1u) / kMaxBvhSubtreesPerJob;
                        const uint32_t minJobsForLeaves =
                            (leafHostCount + kMaxBvhLeafHostsPerJob - 1u) / kMaxBvhLeafHostsPerJob;
                        if (numJobs < minJobsForSubtrees) {
                            numJobs = minJobsForSubtrees;
                        }
                        if (numJobs < minJobsForLeaves) {
                            numJobs = minJobsForLeaves;
                        }
                        if (numJobs <= maxJobs) {
                            const bool hasCsmSig =
                                (csmFilterMode == gx_csm::kCsmFilterDynamicOnly && csmCascadeIdx < 4u);
                            uint8_t splitGroupIdx = 0xFFu;
                            bool groupOk = true;
                            if (numJobs > 1u) {
                                splitGroupIdx = allocBvhSplitGroup(numJobs, csmFilterMode, csmCascadeIdx, hasCsmSig);
                                if (hasCsmSig && splitGroupIdx >= kMaxBvhSplitGroups) {
                                    groupOk = false;
                                }
                            }
                            if (groupOk) {
                                void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                                void* heapVtbl = *reinterpret_cast<void**>(pHeap);
                                auto allocFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, uint64_t, uint64_t)>(
                                    static_cast<uint8_t*>(heapVtbl) + 0x58);
                                auto cloneFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, void*)>(
                                    static_cast<uint8_t*>(ctxVtbl) + 0x70);

                                DeferredListenerJob* jobs[kMaxBvhSplitJobs] = {};
                                bool allAllocated = true;
                                for (uint32_t j = 0u; j < numJobs; ++j) {
                                    auto* job = static_cast<DeferredListenerJob*>(
                                        allocFn(pHeap, sizeof(DeferredListenerJob), 8));
                                    if (job == nullptr) {
                                        allAllocated = false;
                                        break;
                                    }
                                    std::memset(job, 0, sizeof(DeferredListenerJob));
                                    job->vtbl = GX_VMA(0x5361010ULL);
                                    job->pTarget = pListener;
                                    job->csmFilterMode = csmFilterMode;
                                    job->csmCascadeIdx = csmCascadeIdx;
                                    job->jobKind = kJobKindBvhBatch;
                                    job->splitGroupIdx = splitGroupIdx;
                                    job->splitJobSlot = static_cast<uint8_t>(j);
                                    jobs[j] = job;
                                }
                                if (allAllocated) {
                                    // LPT weighted bin-packing: estimate each subtree/leafHost weight
                                    // from its immediate children & leaf count so dense rooms never
                                    // stack onto one straggler worker (`MainSpin oth`).
                                    uint32_t jobLoad[kMaxBvhSplitJobs] = {};
                                    struct WeightedItem {
                                        void* ptr;
                                        uint32_t w;
                                    };
                                    WeightedItem fItems[kFrontierCap];
                                    for (uint32_t i = 0u; i < frontierCount; ++i) {
                                        auto* nb = static_cast<uint8_t*>(frontier[i]);
                                        uint32_t w = 2u;
                                        if (*reinterpret_cast<const uintptr_t*>(nb) == bvhAVtbl) {
                                            void** cb = *reinterpret_cast<void***>(nb + gx_csm::kBvhChildrenBeginOffset);
                                            void** ce = *reinterpret_cast<void***>(nb + gx_csm::kBvhChildrenEndOffset);
                                            void** lb = *reinterpret_cast<void***>(nb + gx_csm::kBvhLeavesBeginOffset);
                                            void** le = *reinterpret_cast<void***>(nb + gx_csm::kBvhLeavesEndOffset);
                                            const uint32_t cc = (ce > cb) ? static_cast<uint32_t>(ce - cb) : 0u;
                                            const uint32_t lc = (le > lb) ? static_cast<uint32_t>(le - lb) : 0u;
                                            w = cc * 4u + lc + 1u;
                                        }
                                        fItems[i] = {frontier[i], w};
                                    }
                                    // Insertion-sort descending by weight (N <= 64).
                                    for (uint32_t i = 1u; i < frontierCount; ++i) {
                                        const WeightedItem key = fItems[i];
                                        uint32_t j = i;
                                        while (j > 0u && fItems[j - 1u].w < key.w) {
                                            fItems[j] = fItems[j - 1u];
                                            --j;
                                        }
                                        fItems[j] = key;
                                    }
                                    for (uint32_t i = 0u; i < frontierCount; ++i) {
                                        uint32_t best = 0u;
                                        uint32_t bestLoad = 0xFFFFFFFFu;
                                        for (uint32_t j = 0u; j < numJobs; ++j) {
                                            if (jobs[j]->subtreeCount < kMaxBvhSubtreesPerJob &&
                                                jobLoad[j] < bestLoad) {
                                                bestLoad = jobLoad[j];
                                                best = j;
                                            }
                                        }
                                        jobs[best]->subtrees[jobs[best]->subtreeCount++] = fItems[i].ptr;
                                        jobLoad[best] += fItems[i].w;
                                    }
                                    for (uint32_t i = 0u; i < leafHostCount; ++i) {
                                        auto* nb = static_cast<uint8_t*>(leafHosts[i]);
                                        void** lb = *reinterpret_cast<void***>(nb + gx_csm::kBvhLeavesBeginOffset);
                                        void** le = *reinterpret_cast<void***>(nb + gx_csm::kBvhLeavesEndOffset);
                                        const uint32_t lw = (le > lb) ? static_cast<uint32_t>(le - lb) + 1u : 1u;
                                        uint32_t best = 0u;
                                        uint32_t bestLoad = 0xFFFFFFFFu;
                                        for (uint32_t j = 0u; j < numJobs; ++j) {
                                            if (jobs[j]->leafHostCount < kMaxBvhLeafHostsPerJob &&
                                                jobLoad[j] < bestLoad) {
                                                bestLoad = jobLoad[j];
                                                best = j;
                                            }
                                        }
                                        jobs[best]->leafHosts[jobs[best]->leafHostCount++] = leafHosts[i];
                                        jobLoad[best] += lw;
                                    }
                                    jobs[0]->pExtraTarget = pExtra;
                                    for (uint32_t j = 0u; j < numJobs; ++j) {
                                        jobs[j]->pClonedCtx = cloneFn(pContext, pHeap);
                                        submitDeferredJob(jobs[j]);
                                    }
                                    dispatched = true;
                                } else {
                                    // Extremely rare OOM: clean up partial allocations and fall back.
                                    auto freeFn = *reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(
                                        static_cast<uint8_t*>(heapVtbl) + 0x70);
                                    for (uint32_t j = 0u; j < numJobs; ++j) {
                                        if (jobs[j] != nullptr) {
                                            freeFn(pHeap, jobs[j]);
                                        }
                                    }
                                    if (splitGroupIdx < kMaxBvhSplitGroups) {
                                        __atomic_store_n(&g_bvh_split_groups[splitGroupIdx].inUse, 0u, __ATOMIC_RELEASE);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 2. Parallel FlatListener range splitting (skip masked/empty; split >= 48 entities)
            if (!dispatched && bvhSplitOn && isFlatListener && isImmediateVisitor) {
                auto* lisBytes = static_cast<uint8_t*>(pListener);
                auto* visBytes = static_cast<uint8_t*>(pContext);
                const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
                if ((*reinterpret_cast<const uint32_t*>(lisBytes + gx_csm::kFlatListenerDrawMaskOffset) &
                     static_cast<uint32_t>(visMask)) == 0u ||
                    (*reinterpret_cast<const uint32_t*>(lisBytes + gx_csm::kFlatListenerDrawMaskOffset + 4u) &
                     static_cast<uint32_t>(visMask >> 32)) == 0u) {
                    dispatched = true; // DrawMask rejects entire FlatListener
                } else {
                    void** base = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerBeginOffset);
                    void** endPtr = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerEndOffset);
                    const uint32_t count = (endPtr > base) ? static_cast<uint32_t>(endPtr - base) : 0u;
                    if (count == 0u) {
                        dispatched = true;
                    } else if (count >= 24u || (isLocalShadowPass && (visMask & 0x3ULL) != 0ULL) ||
                               isMainSceneGbufSync) {
                        uint32_t numJobs = (count + 15u) / 16u;
                        if (numJobs > kMaxFlatSplitJobs) {
                            numJobs = kMaxFlatSplitJobs;
                        }
                        const uint32_t chunk = (count + numJobs - 1u) / numJobs;
                        uint32_t actualJobs = (count + chunk - 1u) / chunk;
                        uint8_t splitGroupIdx = (actualJobs > 1u)
                            ? allocBvhSplitGroup(actualJobs, csmFilterMode, csmCascadeIdx, false)
                            : 0xFFu;
                        void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                        void* heapVtbl = *reinterpret_cast<void**>(pHeap);
                        auto allocFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, uint64_t, uint64_t)>(
                            static_cast<uint8_t*>(heapVtbl) + 0x58);
                        auto cloneFn = *reinterpret_cast<void* (GX_SYSV_ABI **)(void*, void*)>(
                            static_cast<uint8_t*>(ctxVtbl) + 0x70);
                        DeferredListenerJob* jobs[kMaxFlatSplitJobs] = {};
                        uint32_t created = 0u;
                        bool allOk = true;
                        for (uint32_t start = 0u; start < count; start += chunk) {
                            const uint32_t stop = (start + chunk < count) ? (start + chunk) : count;
                            auto* job = static_cast<DeferredListenerJob*>(
                                allocFn(pHeap, sizeof(DeferredListenerJob), 8));
                            if (job == nullptr) {
                                allOk = false;
                                break;
                            }
                            std::memset(job, 0, sizeof(DeferredListenerJob));
                            job->vtbl = GX_VMA(0x5361010ULL);
                            job->pTarget = pListener;
                            job->csmFilterMode = csmFilterMode;
                            job->csmCascadeIdx = csmCascadeIdx;
                            job->jobKind = kJobKindFlatRange;
                            job->splitGroupIdx = splitGroupIdx;
                            job->splitJobSlot = static_cast<uint8_t>(created);
                            job->rangeStart = start;
                            job->rangeEnd = stop;
                            jobs[created++] = job;
                        }
                        if (allOk && created == actualJobs) {
                            for (uint32_t j = 0u; j < created; ++j) {
                                jobs[j]->pClonedCtx = cloneFn(pContext, pHeap);
                                submitDeferredJob(jobs[j]);
                            }
                            dispatched = true;
                        } else {
                            auto freeFn = *reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(
                                static_cast<uint8_t*>(heapVtbl) + 0x70);
                            for (uint32_t j = 0u; j < created; ++j) {
                                if (jobs[j] != nullptr) {
                                    freeFn(pHeap, jobs[j]);
                                }
                            }
                            if (splitGroupIdx < kMaxBvhSplitGroups) {
                                __atomic_store_n(&g_bvh_split_groups[splitGroupIdx].inUse, 0u, __ATOMIC_RELEASE);
                            }
                        }
                    }
                }
            }

            // 3. Stock unsplit listener job fallback
            if (!dispatched) {
                void* pHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                void* heapVtbl = *reinterpret_cast<void**>(pHeap);
                auto* job = static_cast<DeferredListenerJob*>(
                    (*reinterpret_cast<void* (GX_SYSV_ABI **)(void*, uint64_t, uint64_t)>(
                        static_cast<uint8_t*>(heapVtbl) + 0x58))(pHeap, sizeof(DeferredListenerJob), 8));
                if (job != nullptr) {
                    std::memset(job, 0, sizeof(DeferredListenerJob));
                    job->vtbl = GX_VMA(0x5361010ULL);
                    job->pTarget = pListener;
                    void* pCloneHeap = *reinterpret_cast<void**>(GX_VMA(0x5540688ULL));
                    ctxVtbl = *reinterpret_cast<void**>(pContext);
                    job->pClonedCtx = (*reinterpret_cast<void* (GX_SYSV_ABI **)(void*, void*)>(
                        static_cast<uint8_t*>(ctxVtbl) + 0x70))(pContext, pCloneHeap);
                    job->csmFilterMode = csmFilterMode;
                    job->csmCascadeIdx = csmCascadeIdx;
                    job->jobKind = kJobKindFullListener;
                    job->splitGroupIdx = 0xFFu;
                    submitDeferredJob(job);
                }
            }
        } else {
            // Local shadow passes (passId 5..0x34, 0x22f8ad4) always set ImmediateSceneVisitor+0x12=0
            // (mode == 0, synchronous) because cubemap faces already execute in parallel on worker
            // threads. Route SceneBvhListener & FlatListener through our zero-alloc native C++20
            // traversers here so Enhanced local shadows (drawMask 0x7 / 0x6) ALWAYS apply wind-foliage
            // exclusion, solid-mesh filtering, and tiny-prop angular culling!
            bool handledLocalShadowSync = false;
            if ((isLocalShadowPass || isMainSceneGbufSync) && pContext != nullptr &&
                *reinterpret_cast<const uintptr_t*>(pContext) ==
                    GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor)) {
                auto* visBytes = static_cast<uint8_t*>(pContext);
                const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
                if (isMainSceneGbufSync || (visMask & 0x3ULL) != 0ULL) {
                    if (isBvhListener) {
                        handledLocalShadowSync = executeLocalShadowBvhSync(pListener, visBytes);
                    } else if (isFlatListener) {
                        DeferredListenerJob syncJob{};
                        syncJob.pTarget = pListener;
                        syncJob.rangeStart = 0u;
                        syncJob.rangeEnd = 0xFFFFFFFFu;
                        executeFlatListenerRange(&syncJob, pContext);
                        handledLocalShadowSync = true;
                    }
                }
            }
            if (!handledLocalShadowSync) {
                invokeBvhListenerWithCsmFilter(pListener, pContext, csmFilterMode, csmCascadeIdx);
            }
        }
        ++pCur;
    }
}

// ============================================================================
// 0x22953f0: sub_22953f0 (269 bytes)
// Unregisters a ref-counted listener from [pSelf+0x18 .. +0x20)
// ============================================================================
bool sub_22953f0(void* pSelf, void* pListener) {
    if (pListener == nullptr) {
        return false;
    }
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t** pCur = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
    uint8_t** pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
    while (pCur != pEnd) {
        uint8_t** pNext = pCur + 1;
        if (*pCur == pListener) {
            pCur = pNext;
            while (pCur != pEnd) {
                uint8_t* pPrevObj = pCur[-1];
                uint8_t* pNextObj = pCur[0];
                if (pPrevObj != pNextObj) {
                    if (pPrevObj != nullptr) {
                        if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pPrevObj + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
                            void* pAlloc = sub_207b720(pPrevObj);
                            void* vtbl = *reinterpret_cast<void**>(pPrevObj);
                            (*reinterpret_cast<void (**)(void*)>(vtbl))(pPrevObj);
                            void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
                            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pPrevObj);
                            pNextObj = pCur[0];
                        }
                        pCur[-1] = nullptr;
                    }
                    pCur[-1] = pNextObj;
                    if (pNextObj != nullptr) {
                        __atomic_add_fetch(reinterpret_cast<uint32_t*>(pNextObj + 0x08), 1u, __ATOMIC_ACQ_REL);
                    }
                }
                ++pCur;
            }
            pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
            uint8_t* pTailObj = pEnd[-1];
            if (pTailObj != nullptr) {
                if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pTailObj + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
                    void* pAlloc = sub_207b720(pTailObj);
                    void* vtbl = *reinterpret_cast<void**>(pTailObj);
                    (*reinterpret_cast<void (**)(void*)>(vtbl))(pTailObj);
                    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
                    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pTailObj);
                }
                pEnd[-1] = nullptr;
                pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
            }
            *reinterpret_cast<uint8_t***>(selfBytes + 0x20) = pEnd - 1;
            return true;
        }
        pCur = pNext;
    }
    return false;
}

// ============================================================================
// 0x2295260: sub_2295260 (394 bytes)
// Registers a unique ref-counted listener into [pSelf+0x18 .. +0x20)
// ============================================================================
bool sub_2295260(void* pSelf, void* pListener) {
    if (pListener == nullptr) {
        return false;
    }
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t** pBegin = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
    uint8_t** pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
    for (uint8_t** pCur = pBegin; pCur != pEnd; ++pCur) {
        if (*pCur == pListener) {
            return false;
        }
    }

    uint8_t* pLisBytes = static_cast<uint8_t*>(pListener);
    __atomic_add_fetch(reinterpret_cast<uint32_t*>(pLisBytes + 0x08), 1u, __ATOMIC_ACQ_REL);

    uint8_t** pCap = *reinterpret_cast<uint8_t***>(selfBytes + 0x28);
    if (pEnd == pCap) {
        size_t oldSize = static_cast<size_t>(pEnd - pBegin);
        size_t half = oldSize >> 1;
        size_t maxCap = 0x1fffffffffffffffULL;
        size_t newCap = (maxCap - half >= oldSize) ? (oldSize + half) : 0;
        if (newCap < oldSize + 1) {
            newCap = oldSize + 1;
        }
        sub_2295770(selfBytes + 0x10, newCap);
        pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
    }

    if (pEnd != nullptr) {
        *pEnd = pLisBytes;
        __atomic_add_fetch(reinterpret_cast<uint32_t*>(pLisBytes + 0x08), 1u, __ATOMIC_ACQ_REL);
    }
    *reinterpret_cast<uint8_t***>(selfBytes + 0x20) = pEnd + 1;

    if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pLisBytes + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
        void* pAlloc = sub_207b720(pLisBytes);
        void* vtbl = *reinterpret_cast<void**>(pLisBytes);
        (*reinterpret_cast<void (**)(void*)>(vtbl))(pLisBytes);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pLisBytes);
    }
    return true;
}

// ============================================================================
// 0x2295190: sub_2295190 (194 bytes)
// Base destructor of listener container (vtable 0x53b8010)
// ============================================================================
void sub_2295190(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x53b8010ULL);
    uint8_t** pBegin = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
    if (pBegin != nullptr) {
        uint8_t** pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
        for (uint8_t** pCur = pBegin; pCur != pEnd; ++pCur) {
            uint8_t* pItem = *pCur;
            if (pItem != nullptr) {
                if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pItem + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
                    void* pAlloc = sub_207b720(pItem);
                    void* vtbl = *reinterpret_cast<void**>(pItem);
                    (*reinterpret_cast<void (**)(void*)>(vtbl))(pItem);
                    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
                    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pItem);
                }
                *pCur = nullptr;
            }
        }
        pBegin = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
        void* pVecAlloc = *reinterpret_cast<void**>(selfBytes + 0x30);
        void* vecAllocVtbl = *reinterpret_cast<void**>(pVecAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vecAllocVtbl) + 0x70))(pVecAlloc, pBegin);
        *reinterpret_cast<uint64_t*>(selfBytes + 0x28) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x20) = 0;
        *reinterpret_cast<uint64_t*>(selfBytes + 0x18) = 0;
    }
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x53b7cf0ULL);
}

// ============================================================================
// 0x22950e0: sub_22950e0 (165 bytes)
// Deleting destructor of listener container (vtable 0x53b8010)
// ============================================================================
void sub_22950e0(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x53b8010ULL);
    uint8_t** pBegin = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
    if (pBegin != nullptr) {
        uint8_t** pEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x20);
        for (uint8_t** pCur = pBegin; pCur != pEnd; ++pCur) {
            uint8_t* pItem = *pCur;
            if (pItem != nullptr) {
                if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pItem + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
                    void* pAlloc = sub_207b720(pItem);
                    void* vtbl = *reinterpret_cast<void**>(pItem);
                    (*reinterpret_cast<void (**)(void*)>(vtbl))(pItem);
                    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
                    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pItem);
                }
                *pCur = nullptr;
            }
        }
        pBegin = *reinterpret_cast<uint8_t***>(selfBytes + 0x18);
        void* pVecAlloc = *reinterpret_cast<void**>(selfBytes + 0x30);
        void* vecAllocVtbl = *reinterpret_cast<void**>(pVecAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vecAllocVtbl) + 0x70))(pVecAlloc, pBegin);
    }
    sub_2bbe588(selfBytes);
}

// ============================================================================
// 0x22950d0 .. 0x2295050: Wrapper forwarding methods
// ============================================================================
void sub_22950d0() {}

uint64_t sub_22950c0(void* pSelf, void* a2, void* a3, void* a4) {
    void* pInner = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x10);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x28))(pInner, a2, a3, a4);
}

uint64_t sub_22950a0(void* pSelf, void* a2, void* a3) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    void* pInner = *reinterpret_cast<void**>(selfBytes + 0x10);
    void* pArg4 = *reinterpret_cast<void**>(selfBytes + 0x18);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x20))(pInner, a2, a3, pArg4);
}

uint64_t sub_2295090(void* pSelf, void* a2, void* a3, void* a4) {
    void* pInner = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x10);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x38))(pInner, a2, a3, a4);
}

uint64_t sub_2295080(void* pSelf, void* a2, void* a3, void* a4) {
    void* pInner = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x10);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x30))(pInner, a2, a3, a4);
}

uint32_t sub_2295070() {
    return 0;
}

uint64_t sub_2295060(void* pSelf, void* a2, void* a3, void* a4) {
    void* pInner = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x10);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x18))(pInner, a2, a3, a4);
}

uint64_t sub_2295050(void* pSelf, void* a2, void* a3, void* a4) {
    void* pInner = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x10);
    void* vtbl = *reinterpret_cast<void**>(pInner);
    return (*reinterpret_cast<uint64_t (**)(void*, void*, void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x10))(pInner, a2, a3, a4);
}

// ============================================================================
// 0x2294f30: sub_2294f30 (144 bytes)
// Base destructor of wrapper object (vtable 0x5360fb0)
// ============================================================================
void sub_2294f30(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x5360fb0ULL);
    for (size_t off : { static_cast<size_t>(0x10), static_cast<size_t>(0x18) }) {
        void* pSub = *reinterpret_cast<void**>(selfBytes + off);
        if (pSub != nullptr) {
            void* pAlloc = sub_207b720(pSub);
            void* vtbl = *reinterpret_cast<void**>(pSub);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pSub);
            void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pSub);
            *reinterpret_cast<void**>(selfBytes + off) = nullptr;
        }
    }
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x53b7cf0ULL);
}

// ============================================================================
// 0x2294ea0: sub_2294ea0 (133 bytes)
// Deleting destructor of wrapper object (vtable 0x5360fb0)
// ============================================================================
void sub_2294ea0(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes) = GX_VMA(0x5360fb0ULL);
    void* pSub10 = *reinterpret_cast<void**>(selfBytes + 0x10);
    if (pSub10 != nullptr) {
        void* pAlloc = sub_207b720(pSub10);
        void* vtbl = *reinterpret_cast<void**>(pSub10);
        (*reinterpret_cast<void (**)(void*)>(vtbl))(pSub10);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pSub10);
        *reinterpret_cast<void**>(selfBytes + 0x10) = nullptr;
    }
    void* pSub18 = *reinterpret_cast<void**>(selfBytes + 0x18);
    if (pSub18 != nullptr) {
        void* pAlloc = sub_207b720(pSub18);
        void* vtbl = *reinterpret_cast<void**>(pSub18);
        (*reinterpret_cast<void (**)(void*)>(vtbl))(pSub18);
        void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pSub18);
    }
    sub_2bbe588(selfBytes);
}

// ============================================================================
// 0x2294e90: sub_2294e90 (4 bytes)
// Returns uint32_t field at +0x0c
// ============================================================================
uint32_t sub_2294e90(const void* pSelf) {
    return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(pSelf) + 0x0c);
}

// ============================================================================
// 0x2294d40: sub_2294d40 (334 bytes)
// Copies 0x84-byte camera/cull state block into primary (+0x00) and prev (+0x90)
// ============================================================================
void sub_2294d40(void* pDst, const void* pSrc) {
    uint8_t* dst = static_cast<uint8_t*>(pDst);
    const uint8_t* src = static_cast<const uint8_t*>(pSrc);

    auto copyBlock = [](uint8_t* d, const uint8_t* s) {
        _mm_store_ps(reinterpret_cast<float*>(d + 0x00), _mm_load_ps(reinterpret_cast<const float*>(s + 0x00)));
        _mm_store_ps(reinterpret_cast<float*>(d + 0x10), _mm_load_ps(reinterpret_cast<const float*>(s + 0x10)));
        _mm_store_ps(reinterpret_cast<float*>(d + 0x20), _mm_load_ps(reinterpret_cast<const float*>(s + 0x20)));
        _mm_store_ps(reinterpret_cast<float*>(d + 0x30), _mm_load_ps(reinterpret_cast<const float*>(s + 0x30)));
        _mm_store_ps(reinterpret_cast<float*>(d + 0x40), _mm_load_ps(reinterpret_cast<const float*>(s + 0x40)));
        *reinterpret_cast<float*>(d + 0x50) = *reinterpret_cast<const float*>(s + 0x50);
        *reinterpret_cast<float*>(d + 0x54) = *reinterpret_cast<const float*>(s + 0x54);
        *reinterpret_cast<float*>(d + 0x58) = *reinterpret_cast<const float*>(s + 0x58);
        *reinterpret_cast<uint32_t*>(d + 0x5c) = *reinterpret_cast<const uint32_t*>(s + 0x5c);
        *reinterpret_cast<uint32_t*>(d + 0x60) = *reinterpret_cast<const uint32_t*>(s + 0x60);
        *reinterpret_cast<float*>(d + 0x64) = *reinterpret_cast<const float*>(s + 0x64);
        *reinterpret_cast<float*>(d + 0x6c) = *reinterpret_cast<const float*>(s + 0x6c);
        _mm_storeu_ps(reinterpret_cast<float*>(d + 0x70), _mm_loadu_ps(reinterpret_cast<const float*>(s + 0x70)));
        *reinterpret_cast<uint32_t*>(d + 0x80) = *reinterpret_cast<const uint32_t*>(s + 0x80);
    };

    copyBlock(dst, src);
    if (*reinterpret_cast<const uint8_t*>(GX_VMA(0x5540dd4ULL)) == 0) {
        copyBlock(dst + 0x90, src);
    }
}

// ============================================================================
// 0x2294b30: sub_2294b30 (513 bytes)
// Merges two sorted runs of 16-byte (uint32_t key, uint64_t payload) items
// into the temporary buffer at *(void**)(pOutHolder + 0x20)
// ============================================================================
struct GXLightSortItem16 {
    uint32_t key;
    uint32_t pad;
    uint64_t payload;
};

void* sub_2294b30(void* pRetStorage,
                  const GXLightSortItem16* pFirst1, const GXLightSortItem16* pLast1,
                  const GXLightSortItem16* pFirst2, const GXLightSortItem16* pLast2,
                  void* pOutHolder) {
    uint8_t* pBufDesc = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pOutHolder) + 0x20);
    bool bSecondEmpty = (pFirst2 == pLast2);

    auto pushItem = [&pBufDesc, pOutHolder](const GXLightSortItem16* src, bool reloadHolder) {
        GXLightSortItem16* pWrite = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
        GXLightSortItem16* pEnd = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10);
        if (pWrite < pEnd) {
            *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pWrite + 1;
            pWrite->key = src->key;
            pWrite->payload = src->payload;
        } else {
            GXLightSortItem16* pNext = nullptr;
            if (pWrite != nullptr) {
                uint32_t k = src->key;
                uint32_t pd = src->pad;
                uint64_t w1 = src->payload;
                pWrite->payload = w1;
                pWrite->key = k;
                pWrite->pad = pd;
                if (reloadHolder) {
                    pBufDesc = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pOutHolder) + 0x20);
                }
                pNext = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
            }
            pNext += 1;
            *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pNext;
            *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10) = pNext;
        }
    };

    while (pFirst1 != pLast1 && pFirst2 != pLast2) {
        if (pFirst2->key < pFirst1->key) {
            pushItem(pFirst2, true);
            ++pFirst2;
            bSecondEmpty = (pFirst2 == pLast2);
        } else {
            pushItem(pFirst1, true);
            ++pFirst1;
        }
    }

    while (pFirst1 != pLast1) {
        pushItem(pFirst1, false);
        ++pFirst1;
    }

    *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pOutHolder) + 0x20) = pBufDesc;
    if (!bSecondEmpty) {
        while (pFirst2 != pLast2) {
            pushItem(pFirst2, false);
            ++pFirst2;
        }
    }

    uint8_t* retBytes = static_cast<uint8_t*>(pRetStorage);
    *reinterpret_cast<uint64_t*>(retBytes + 0x18) = 0;
    *reinterpret_cast<uint64_t*>(retBytes + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(retBytes + 0x08) = 0;
    *reinterpret_cast<uint64_t*>(retBytes + 0x00) = 0;
    *reinterpret_cast<uint8_t**>(retBytes + 0x20) = pBufDesc;
    return pRetStorage;
}

void* sub_2bc08b8(size_t byteSize, void* pAllocatorTag);
void sub_2bbf188();
void sub_2948330(void* pOutIter, void* pVec, void* pArg3, void* pArg4, void* pErasePos);
void sub_2948240(void* pVec, const void* pItemPtr);
void sub_207d250();
void sub_2194340(void* pDeviceRoot, void* pSubTarget, uint32_t encodedCount);
uint32_t sub_e4a6b0(const void* pVolume, const void* pPlane);
bool sub_20b01c0(const void* pAABB, const void* pVolume);
void sub_2668a30(const void* pPlanes, void* pOutEdges);
float sub_20ad260(const void* pVolume, const void* pEdge, uint32_t a3, uint32_t a4, uint32_t a5);
uint32_t sub_1dd8ad0(const void* pPlanes, __m128 v0, __m128 v1);
uint32_t sub_20b26f0(const void* pPlanes, const void* pSphere);
uint32_t sub_20b2c40(const void* pPlanes, const void* pVolume);
float sub_2bbe648(float x);
void sub_21aa6c0(void* pOutProjMat, const void* pCameraDesc);
void sub_2668760(const void* pPlanes, void* pOutCorners8);

namespace {

static inline void invertMatrix4x4Culler(const __m128* src, __m128* dst) {
    __m128 r0 = src[0];
    __m128 r1 = src[1];
    __m128 r2 = src[2];
    __m128 r3 = src[3];

    __m128 t0 = _mm_movelh_ps(r0, r1);
    __m128 t1 = _mm_movehl_ps(r1, r0);
    __m128 t2 = _mm_movelh_ps(r2, r3);
    __m128 t3 = _mm_movehl_ps(r3, r2);

    __m128 c0 = _mm_shuffle_ps(t0, t2, 0x88);
    __m128 c1 = _mm_shuffle_ps(t0, t2, 0xdd);
    __m128 c2 = _mm_shuffle_ps(t1, t3, 0x88);
    __m128 c3 = _mm_shuffle_ps(t1, t3, 0xdd);

    __m128 p0 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c2, c2, 0x50), _mm_movehl_ps(c3, c3)),
        _mm_mul_ps(_mm_movehl_ps(c2, c2), _mm_shuffle_ps(c3, c3, 0x50)));
    __m128 p1 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c0, c0, 0x50), _mm_movehl_ps(c1, c1)),
        _mm_mul_ps(_mm_movehl_ps(c0, c0), _mm_shuffle_ps(c1, c1, 0x50)));
    __m128 p2 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c2, c0, 0x88), _mm_shuffle_ps(c3, c1, 0xdd)),
        _mm_mul_ps(_mm_shuffle_ps(c2, c0, 0xdd), _mm_shuffle_ps(c3, c1, 0x88)));

    __m128 s0 = _mm_shuffle_ps(p0, p2, 0x5d);
    __m128 s1 = _mm_shuffle_ps(p1, p2, 0xfd);
    __m128 s2 = _mm_shuffle_ps(p0, p2, 0x04);
    __m128 s3 = _mm_shuffle_ps(p1, p2, 0xa4);

    __m128 m0 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c1, c1, 0x49), _mm_shuffle_ps(s0, p0, 0x32)),
        _mm_mul_ps(_mm_shuffle_ps(c1, c1, 0x9e), _mm_shuffle_ps(p0, s2, 0x93)));
    __m128 m1 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c0, c0, 0x12), _mm_shuffle_ps(s0, p0, 0x99)),
        _mm_mul_ps(_mm_shuffle_ps(c0, c0, 0x7b), _mm_shuffle_ps(p0, s2, 0x26)));
    __m128 m2 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c3, c3, 0x49), _mm_shuffle_ps(s1, p1, 0x32)),
        _mm_mul_ps(_mm_shuffle_ps(c3, c3, 0x9e), _mm_shuffle_ps(p1, s3, 0x93)));
    __m128 m3 = _mm_sub_ps(
        _mm_mul_ps(_mm_shuffle_ps(c2, c2, 0x12), _mm_shuffle_ps(s1, p1, 0x99)),
        _mm_mul_ps(_mm_shuffle_ps(c2, c2, 0x7b), _mm_shuffle_ps(p1, s3, 0x26)));

    __m128 u0 = _mm_castsi128_ps(_mm_alignr_epi8(_mm_castps_si128(p2), _mm_castps_si128(p0), 8));
    __m128 u1 = _mm_shuffle_ps(p0, p2, 0x4c);
    __m128 u2 = _mm_movehl_ps(p2, p1);
    __m128 u3 = _mm_shuffle_ps(p1, p2, 0xec);

    __m128 q0 = _mm_mul_ps(_mm_shuffle_ps(c1, c1, 0x33), _mm_shuffle_ps(u0, u0, 0x2c));
    __m128 q1 = _mm_mul_ps(_mm_shuffle_ps(c0, c0, 0x8d), _mm_shuffle_ps(u1, u1, 0x93));
    __m128 q2 = _mm_mul_ps(_mm_shuffle_ps(c3, c3, 0x33), _mm_shuffle_ps(u2, u2, 0x2c));
    __m128 q3 = _mm_mul_ps(_mm_shuffle_ps(c2, c2, 0x8d), _mm_shuffle_ps(u3, u3, 0x93));

    __m128 a0 = _mm_shuffle_ps(_mm_add_ps(q0, m0), _mm_sub_ps(m0, q0), 0xd8);
    __m128 a1 = _mm_shuffle_ps(_mm_sub_ps(m1, q1), _mm_add_ps(q1, m1), 0xd8);
    __m128 a2 = _mm_shuffle_ps(_mm_add_ps(q2, m2), _mm_sub_ps(m2, q2), 0xd8);
    __m128 a3 = _mm_shuffle_ps(_mm_sub_ps(m3, q3), _mm_add_ps(q3, m3), 0xd8);

    a0 = _mm_shuffle_ps(a0, a0, 0xd8);
    a1 = _mm_shuffle_ps(a1, a1, 0xd8);
    a2 = _mm_shuffle_ps(a2, a2, 0xd8);
    a3 = _mm_shuffle_ps(a3, a3, 0xd8);

    __m128 det = _mm_mul_ps(c0, a0);
    det = _mm_hadd_ps(det, det);
    det = _mm_hadd_ps(det, det);
    __m128 invDet = _mm_div_ps(_mm_set1_ps(1.0f), det);

    dst[0] = _mm_mul_ps(invDet, a0);
    dst[1] = _mm_mul_ps(invDet, a1);
    dst[2] = _mm_mul_ps(invDet, a2);
    dst[3] = _mm_mul_ps(invDet, a3);
}

static inline void ensureTempBufferAllocated(uint8_t* pHolder) {
    uint8_t* pBufDesc = *reinterpret_cast<uint8_t**>(pHolder + 0x20);
    void* pBase = *reinterpret_cast<void**>(pBufDesc + 0x00);
    int64_t reqCap = *reinterpret_cast<int64_t*>(pBufDesc + 0x18);
    if (pBase != nullptr || reqCap <= 0) {
        return;
    }
    if ((static_cast<uint64_t>(reqCap) >> 60) != 0) {
        sub_2bbf188();
    }
    void* pNew = nullptr;
    int64_t curCap = reqCap;
    for (;;) {
        pNew = sub_2bc08b8(static_cast<size_t>(curCap) << 4, *reinterpret_cast<void**>(GX_VMA(0x53e4558ULL)));
        if (pNew != nullptr) {
            break;
        }
        int64_t half = curCap / 2;
        if (curCap <= 1) {
            curCap = half;
            break;
        }
        curCap = half;
    }
    pBufDesc = *reinterpret_cast<uint8_t**>(pHolder + 0x20);
    *reinterpret_cast<void**>(pBufDesc + 0x00) = pNew;
    *reinterpret_cast<void**>(pBufDesc + 0x08) = pNew;
    *reinterpret_cast<void**>(pBufDesc + 0x10) = pNew;
    *reinterpret_cast<int64_t*>(pBufDesc + 0x18) = curCap;
}

} // namespace

// ============================================================================
// 0x22940b0: sub_22940b0 (2,677 bytes)
// Buffered merge of two sorted GXLightSortItem16 runs [pFirst, pMid) and [pMid, pLast)
// ============================================================================
void sub_22940b0(GXLightSortItem16* pFirst, GXLightSortItem16* pMid, GXLightSortItem16* pLast,
                 int64_t count1, int64_t count2, void* pTempHolder) {
    uint8_t* holderBytes = static_cast<uint8_t*>(pTempHolder);
    while (count1 + count2 != 2) {
        uint8_t* pBufDesc = *reinterpret_cast<uint8_t**>(holderBytes + 0x20);
        if (count1 <= count2) {
            ensureTempBufferAllocated(holderBytes);
            pBufDesc = *reinterpret_cast<uint8_t**>(holderBytes + 0x20);
            int64_t cap = *reinterpret_cast<int64_t*>(pBufDesc + 0x18);
            if (cap >= count1) {
                GXLightSortItem16* pTmpBase = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x00);
                *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pTmpBase;
                for (GXLightSortItem16* p = pFirst; p != pMid; ++p) {
                    GXLightSortItem16* pW = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
                    pW->key = p->key;
                    pW->payload = p->payload;
                    *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pW + 1;
                    if (pW >= *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10)) {
                        *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10) = pW + 1;
                    }
                }
                GXLightSortItem16* pTmpCur = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x00);
                GXLightSortItem16* pTmpEnd = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
                GXLightSortItem16* pRight = pMid;
                GXLightSortItem16* pOut = pFirst;
                while (pTmpCur != pTmpEnd && pRight != pLast) {
                    if (pRight->key < pTmpCur->key) {
                        pOut->key = pRight->key;
                        pOut->payload = pRight->payload;
                        ++pRight;
                    } else {
                        pOut->key = pTmpCur->key;
                        pOut->payload = pTmpCur->payload;
                        ++pTmpCur;
                    }
                    ++pOut;
                }
                while (pTmpCur != pTmpEnd) {
                    pOut->key = pTmpCur->key;
                    pOut->payload = pTmpCur->payload;
                    ++pTmpCur;
                    ++pOut;
                }
                while (pRight != pLast) {
                    pOut->key = pRight->key;
                    pOut->payload = pRight->payload;
                    ++pRight;
                    ++pOut;
                }
                return;
            }
        }

        ensureTempBufferAllocated(holderBytes);
        pBufDesc = *reinterpret_cast<uint8_t**>(holderBytes + 0x20);
        int64_t cap = *reinterpret_cast<int64_t*>(pBufDesc + 0x18);
        if (cap >= count2) {
            GXLightSortItem16* pTmpBase = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x00);
            *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pTmpBase;
            for (GXLightSortItem16* p = pMid; p != pLast; ++p) {
                GXLightSortItem16* pW = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
                pW->key = p->key;
                pW->payload = p->payload;
                *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pW + 1;
                if (pW >= *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10)) {
                    *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10) = pW + 1;
                }
            }
            GXLightSortItem16* pTmpStart = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x00);
            GXLightSortItem16* pTmpCur = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
            GXLightSortItem16* pLeftCur = pMid;
            GXLightSortItem16* pOut = pLast;
            while (pLeftCur != pFirst && pTmpCur != pTmpStart) {
                if (pTmpCur[-1].key < pLeftCur[-1].key) {
                    --pLeftCur;
                    --pOut;
                    pOut->key = pLeftCur->key;
                    pOut->payload = pLeftCur->payload;
                } else {
                    --pTmpCur;
                    --pOut;
                    pOut->key = pTmpCur->key;
                    pOut->payload = pTmpCur->payload;
                }
            }
            while (pLeftCur != pFirst) {
                --pLeftCur;
                --pOut;
                pOut->key = pLeftCur->key;
                pOut->payload = pLeftCur->payload;
            }
            while (pTmpCur != pTmpStart) {
                --pTmpCur;
                --pOut;
                pOut->key = pTmpCur->key;
                pOut->payload = pTmpCur->payload;
            }
            return;
        }

        int64_t left1 = 0;
        int64_t left2 = 0;
        GXLightSortItem16* pMid1 = nullptr;
        GXLightSortItem16* pMid2 = nullptr;
        if (count1 > count2) {
            left1 = count1 / 2;
            pMid1 = pFirst + left1;
            int64_t lo = 0;
            int64_t hi = count2;
            while (hi > 0) {
                int64_t half = hi / 2;
                if (pMid[lo + half].key < pMid1->key) {
                    lo += half + 1;
                    hi -= half + 1;
                } else {
                    hi = half;
                }
            }
            left2 = lo;
            pMid2 = pMid + left2;
        } else {
            left2 = count2 / 2;
            pMid2 = pMid + left2;
            int64_t lo = 0;
            int64_t hi = count1;
            while (hi > 0) {
                int64_t half = hi / 2;
                if (pMid2->key < pFirst[lo + half].key) {
                    hi = half;
                } else {
                    lo += half + 1;
                    hi -= half + 1;
                }
            }
            left1 = lo;
            pMid1 = pFirst + left1;
        }

        int64_t right1 = count1 - left1;
        GXLightSortItem16* pNewMid = nullptr;
        if (pMid1 == pMid) {
            pNewMid = pMid2;
        } else if (pMid2 == pMid) {
            pNewMid = pMid1;
        } else {
            int64_t totalRot = (pMid2 - pMid1);
            int64_t shift = (pMid - pMid1);
            int64_t a = totalRot;
            int64_t b = shift;
            while (b != 0) {
                int64_t t = a % b;
                a = b;
                b = t;
            }
            for (int64_t c = a; c > 0; ) {
                --c;
                GXLightSortItem16 tmp = pMid1[c];
                int64_t cur = c;
                int64_t next = c + shift;
                if (next == totalRot) next = 0;
                while (next != c) {
                    pMid1[cur].key = pMid1[next].key;
                    pMid1[cur].payload = pMid1[next].payload;
                    cur = next;
                    int64_t rem = totalRot - next;
                    next = (shift >= rem) ? (shift - rem) : (next + shift);
                }
                pMid1[cur].key = tmp.key;
                pMid1[cur].payload = tmp.payload;
            }
            pNewMid = pMid1 + left2;
        }

        sub_22940b0(pFirst, pMid1, pNewMid, left1, left2, holderBytes);
        pFirst = pNewMid;
        pMid = pMid2;
        count1 = right1;
        count2 -= left2;
    }

    if (pMid->key < pFirst->key) {
        uint64_t p0 = pFirst->payload;
        uint64_t p1 = pMid->payload;
        uint32_t k0 = pFirst->key;
        uint32_t k1 = pMid->key;
        pFirst->key = k1;
        pFirst->payload = p1;
        pMid->key = k0;
        pMid->payload = p0;
    }
}

// ============================================================================
// 0x2293900: sub_2293900 (1,968 bytes)
// Chunked insertion sort (32-item chunks) and bottom-up merge pass
// ============================================================================
static inline void insertionSortLightItems(GXLightSortItem16* pFirst, GXLightSortItem16* pLast) {
    if (pFirst == pLast) {
        return;
    }
    for (GXLightSortItem16* pCur = pFirst + 1; pCur != pLast; ++pCur) {
        uint32_t key = pCur->key;
        uint64_t payload = pCur->payload;
        if (key < pFirst->key) {
            for (GXLightSortItem16* pShift = pCur; pShift != pFirst; --pShift) {
                pShift[0].key = pShift[-1].key;
                pShift[0].payload = pShift[-1].payload;
            }
            pFirst->key = key;
            pFirst->payload = payload;
        } else {
            GXLightSortItem16* pIns = pCur;
            while (key < pIns[-1].key) {
                pIns[0].key = pIns[-1].key;
                pIns[0].payload = pIns[-1].payload;
                --pIns;
            }
            pIns->key = key;
            pIns->payload = payload;
        }
    }
}

void sub_2293900(GXLightSortItem16* pFirst, GXLightSortItem16* pLast, int64_t count, void* pTempHolder) {
    GXLightSortItem16* pRem = pFirst;
    if (count >= 32) {
        int64_t rem = count;
        GXLightSortItem16* pChunk = pFirst;
        while (rem > 31) {
            insertionSortLightItems(pChunk, pChunk + 32);
            pChunk += 32;
            rem -= 32;
        }
        pRem = pFirst + (count & ~int64_t(31));
    }
    insertionSortLightItems(pRem, pLast);

    if (count < 33) {
        return;
    }

    uint8_t* holderBytes = static_cast<uint8_t*>(pTempHolder);
    uint8_t* pBufDesc = *reinterpret_cast<uint8_t**>(holderBytes + 0x20);
    GXLightSortItem16* pTmpBase = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x00);

    for (int64_t step = 32; step < count; ) {
        *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pTmpBase;
        int64_t twoStep = step * 2;
        int64_t rem = count;
        GXLightSortItem16* pCur = pFirst;

        alignas(32) uint8_t localHolder[0x28] = {};
        *reinterpret_cast<uint8_t**>(localHolder + 0x20) = pBufDesc;
        alignas(16) uint8_t dummyRet[0x28] = {};

        while (rem >= twoStep) {
            sub_2294b30(dummyRet, pCur, pCur + step, pCur + step, pCur + twoStep, localHolder);
            pCur += twoStep;
            rem -= twoStep;
        }
        if (rem > step) {
            sub_2294b30(dummyRet, pCur, pCur + step, pCur + step, pLast, localHolder);
        } else {
            while (pCur != pLast) {
                GXLightSortItem16* pW = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
                pW->key = pCur->key;
                pW->payload = pCur->payload;
                *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08) = pW + 1;
                if (pW >= *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10)) {
                    *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x10) = pW + 1;
                }
                ++pCur;
            }
        }

        GXLightSortItem16* pTmpEnd = *reinterpret_cast<GXLightSortItem16**>(pBufDesc + 0x08);
        int64_t fourStep = step * 4;
        rem = count;
        GXLightSortItem16* pSrc = pTmpBase;
        GXLightSortItem16* pDst = pFirst;
        step = twoStep;

        while (rem >= fourStep) {
            GXLightSortItem16* pL = pSrc;
            GXLightSortItem16* pMid = pSrc + twoStep;
            GXLightSortItem16* pM = pMid;
            GXLightSortItem16* pR = pSrc + fourStep;
            while (pL != pMid && pM != pR) {
                if (pM->key < pL->key) {
                    pDst->key = pM->key;
                    pDst->payload = pM->payload;
                    ++pM;
                } else {
                    pDst->key = pL->key;
                    pDst->payload = pL->payload;
                    ++pL;
                }
                ++pDst;
            }
            while (pL != pMid) {
                pDst->key = pL->key;
                pDst->payload = pL->payload;
                ++pL;
                ++pDst;
            }
            while (pM != pR) {
                pDst->key = pM->key;
                pDst->payload = pM->payload;
                ++pM;
                ++pDst;
            }
            pSrc += fourStep;
            rem -= fourStep;
        }

        if (rem > twoStep) {
            GXLightSortItem16* pL = pSrc;
            GXLightSortItem16* pM = pSrc + twoStep;
            GXLightSortItem16* pR = pTmpEnd;
            while (pL != pSrc + twoStep && pM != pR) {
                if (pM->key < pL->key) {
                    pDst->key = pM->key;
                    pDst->payload = pM->payload;
                    ++pM;
                } else {
                    pDst->key = pL->key;
                    pDst->payload = pL->payload;
                    ++pL;
                }
                ++pDst;
            }
            while (pL != pSrc + twoStep) {
                pDst->key = pL->key;
                pDst->payload = pL->payload;
                ++pL;
                ++pDst;
            }
            while (pM != pR) {
                pDst->key = pM->key;
                pDst->payload = pM->payload;
                ++pM;
                ++pDst;
            }
        } else {
            while (pSrc != pTmpEnd) {
                pDst->key = pSrc->key;
                pDst->payload = pSrc->payload;
                ++pSrc;
                ++pDst;
            }
        }
        step = fourStep;
    }
}

// ============================================================================
// 0x2293710: sub_2293710 (483 bytes)
// Recursive stable sort entry point for GXLightSortItem16 [pFirst, pLast)
// ============================================================================
void sub_2293710(GXLightSortItem16* pFirst, GXLightSortItem16* pLast, int64_t count, void* pTempHolder) {
    if (count <= 32) {
        insertionSortLightItems(pFirst, pLast);
        return;
    }
    uint8_t* holderBytes = static_cast<uint8_t*>(pTempHolder);
    ensureTempBufferAllocated(holderBytes);
    uint8_t* pBufDesc = *reinterpret_cast<uint8_t**>(holderBytes + 0x20);
    int64_t cap = *reinterpret_cast<int64_t*>(pBufDesc + 0x18);
    int64_t half = (count + 1) / 2;
    GXLightSortItem16* pMid = pFirst + half;
    if (half > cap) {
        sub_2293710(pFirst, pMid, half, holderBytes);
        sub_2293710(pMid, pLast, count - half, holderBytes);
    } else {
        sub_2293900(pFirst, pMid, half, holderBytes);
        sub_2293900(pMid, pLast, count - half, holderBytes);
    }
    sub_22940b0(pFirst, pMid, pLast, half, count - half, holderBytes);
}

// ============================================================================
// 0x22935c0: sub_22935c0 (325 bytes)
// Grows capacity of a GXLightSortItem16 vector ([+0x08..+0x18), alloc at +0x20)
// ============================================================================
void sub_22935c0(void* pVec) {
    uint8_t* vecBytes = static_cast<uint8_t*>(pVec);
    GXLightSortItem16* pBegin = *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x08);
    GXLightSortItem16* pEnd = *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x10);
    GXLightSortItem16* pCap = *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x18);
    if (pEnd != pCap) {
        return;
    }
    size_t oldCount = static_cast<size_t>(pEnd - pBegin);
    size_t half = oldCount >> 1;
    size_t maxCount = 0x0fffffffffffffffULL;
    size_t newCount = (maxCount - half >= oldCount) ? (oldCount + half) : 0;
    if (newCount < oldCount + 1) {
        newCount = oldCount + 1;
    }

    void* pAlloc = *reinterpret_cast<void**>(vecBytes + 0x20);
    void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
    size_t byteCap = newCount << 4;
    uint8_t* pNewMem = static_cast<uint8_t*>(
        (*reinterpret_cast<void* (**)(void*, size_t, size_t)>(static_cast<uint8_t*>(allocVtbl) + 0x58))(
            pAlloc, byteCap, 8));
    if (pNewMem == nullptr) {
        uint64_t fsBase = 0;
        fsBase = gx_guest_tls_base();
        if (*reinterpret_cast<uint32_t*>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4318ULL))) != 0) {
            sub_2bbe978(reinterpret_cast<void*>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4320ULL))), 1);
            return;
        }
        sub_20b55b0(nullptr, 0x109, reinterpret_cast<const char*>(GX_VMA(0x4737d80ULL)));
    }

    GXLightSortItem16* pSrcBegin = *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x08);
    GXLightSortItem16* pSrcEnd = *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x10);
    GXLightSortItem16* pDst = reinterpret_cast<GXLightSortItem16*>(pNewMem);
    for (GXLightSortItem16* pCur = pSrcBegin; pCur != pSrcEnd; ++pCur, ++pDst) {
        if (pDst != nullptr) {
            uint64_t w0 = *reinterpret_cast<const uint64_t*>(pCur);
            uint64_t w1 = pCur->payload;
            pDst->payload = w1;
            *reinterpret_cast<uint64_t*>(pDst) = w0;
        }
    }

    ptrdiff_t count = pSrcEnd - pSrcBegin;
    if (pSrcBegin != nullptr) {
        pAlloc = *reinterpret_cast<void**>(vecBytes + 0x20);
        allocVtbl = *reinterpret_cast<void**>(pAlloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pSrcBegin);
    }

    *reinterpret_cast<uint8_t**>(vecBytes + 0x18) = pNewMem + byteCap;
    *reinterpret_cast<GXLightSortItem16**>(vecBytes + 0x10) = reinterpret_cast<GXLightSortItem16*>(pNewMem) + count;
    *reinterpret_cast<uint8_t**>(vecBytes + 0x08) = pNewMem;
}

// ============================================================================
// 0x2293450: sub_2293450 (209 bytes)
// Removes a ref-counted light/shadow node from [pSelf+0x08 .. +0x10)
// ============================================================================
bool sub_2293450(void* pSelf, void* pItem) {
    if (pItem == nullptr) {
        return false;
    }
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    void** pCur = *reinterpret_cast<void***>(selfBytes + 0x08);
    void** pEnd = *reinterpret_cast<void***>(selfBytes + 0x10);
    while (pCur != pEnd) {
        void** pNext = pCur + 1;
        if (*pCur == pItem) {
            uint8_t outIter[0x18] = {};
            sub_2948330(outIter, selfBytes, nullptr, nullptr, pCur);
            return true;
        }
        pCur = pNext;
    }
    return false;
}

// ============================================================================
// 0x2293390: sub_2293390 (187 bytes)
// Inserts a unique ref-counted light/shadow node into [pSelf+0x08 .. +0x10)
// ============================================================================
bool sub_2293390(void* pSelf, void* pItem) {
    if (pItem == nullptr) {
        return false;
    }
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    void** pBegin = *reinterpret_cast<void***>(selfBytes + 0x08);
    void** pEnd = *reinterpret_cast<void***>(selfBytes + 0x10);
    for (void** pCur = pBegin; pCur != pEnd; ++pCur) {
        if (*pCur == pItem) {
            return false;
        }
    }

    uint8_t* itemBytes = static_cast<uint8_t*>(pItem);
    __atomic_add_fetch(reinterpret_cast<uint32_t*>(itemBytes + 0x08), 1u, __ATOMIC_ACQ_REL);
    void* localHolder = itemBytes;
    sub_2948240(selfBytes, &localHolder);

    uint8_t* pHeld = static_cast<uint8_t*>(localHolder);
    if (pHeld != nullptr) {
        if (__atomic_sub_fetch(reinterpret_cast<uint32_t*>(pHeld + 0x08), 1u, __ATOMIC_ACQ_REL) == 0u) {
            void* pAlloc = sub_207b720(pHeld);
            void* vtbl = *reinterpret_cast<void**>(pHeld);
            (*reinterpret_cast<void (**)(void*)>(vtbl))(pHeld);
            void* allocVtbl = *reinterpret_cast<void**>(pAlloc);
            (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(allocVtbl) + 0x70))(pAlloc, pHeld);
        }
    }
    return true;
}

// ============================================================================
// 0x2293060: sub_2293060 (815 bytes)
// Collects active light/shadow items, sorts them by inverted priority (~+0x0c),
// and executes their vtable+0x20 / vtable+0x38 callbacks
// ============================================================================
void sub_2293060(void* pSelf, void* pRenderCtx) {
    uint64_t fsBase = 0;
    fsBase = gx_guest_tls_base();
    uint8_t* pTlsBlock = *reinterpret_cast<uint8_t**>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL)));
    if (pTlsBlock == nullptr) {
        sub_207d250();
        fsBase = gx_guest_tls_base();
        pTlsBlock = *reinterpret_cast<uint8_t**>(fsBase + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL)));
    }
    uint8_t* pTlsAlloc = pTlsBlock + 0x28;
    void* tlsVtbl = *reinterpret_cast<void**>(pTlsAlloc);
    uint8_t flagsBuf[8] = {};
    (*reinterpret_cast<void (**)(void*, void*, uint32_t)>(static_cast<uint8_t*>(tlsVtbl) + 0x20))(flagsBuf, pTlsAlloc, 0);
    if ((flagsBuf[0] & 0x20) == 0) {
        sub_20b55b0(nullptr, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }

    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t** pItemCur = *reinterpret_cast<uint8_t***>(selfBytes + 0x08);
    uint8_t** pItemEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x10);
    const size_t initialCount = static_cast<size_t>(pItemEnd - pItemCur);

    GXLightSortItem16 inlineSortBuf[128];
    bool usingInlineSortBuf = (initialCount > 0 && initialCount <= 128);

    struct LocalSortVec {
        uint64_t pad00;
        GXLightSortItem16* begin;
        GXLightSortItem16* end;
        GXLightSortItem16* cap;
        uint8_t* alloc;
    } sortVec = {
        0,
        usingInlineSortBuf ? inlineSortBuf : nullptr,
        usingInlineSortBuf ? inlineSortBuf : nullptr,
        usingInlineSortBuf ? (inlineSortBuf + 128) : nullptr,
        pTlsAlloc
    };

    while (pItemCur != pItemEnd) {
        uint8_t* pObj = *pItemCur;
        if (sortVec.end == sortVec.cap) {
            if (usingInlineSortBuf) {
                sortVec.begin = nullptr;
                sortVec.end = nullptr;
                sortVec.cap = nullptr;
                usingInlineSortBuf = false;
                for (size_t k = 0; k < 128; ++k) {
                    if (sortVec.end == sortVec.cap) {
                        sub_22935c0(&sortVec);
                    }
                    if (sortVec.end != nullptr) {
                        *sortVec.end = inlineSortBuf[k];
                    }
                    ++sortVec.end;
                }
            }
            sub_22935c0(&sortVec);
        }
        if (sortVec.end != nullptr) {
            sortVec.end->key = ~(*reinterpret_cast<uint32_t*>(pObj + 0x0c));
            sortVec.end->pad = 0;
            sortVec.end->payload = reinterpret_cast<uint64_t>(pObj);
        }
        ++sortVec.end;
        pItemCur += 1;
        pItemEnd = *reinterpret_cast<uint8_t***>(selfBytes + 0x10);
    }

    uint32_t encodedCount = 0;
    GXLightSortItem16* pFirst = sortVec.begin;
    GXLightSortItem16* pLast = sortVec.end;
    if (pFirst != pLast) {
        int64_t count = static_cast<int64_t>(pLast - pFirst);
        struct TempBufferDesc {
            void* base;
            void* cur;
            void* end;
            int64_t cap;
            void* descPtr;
        } tempDesc = { nullptr, nullptr, nullptr, (count + 1) / 2, nullptr };
        tempDesc.descPtr = &tempDesc;

        auto* const rec = g_bb_sub_2293060_record;
        const uint64_t t_sort0 = rec ? __rdtsc() : 0ULL;
        sub_2293710(pFirst, pLast, count, &tempDesc);
        if (tempDesc.base != nullptr) {
            sub_2bbe588(tempDesc.base);
        }
        if (rec) {
            rec(0x2293710ULL, __rdtsc() - t_sort0, 3u, static_cast<uint32_t>(count));
        }

        for (GXLightSortItem16* p = pFirst; p != pLast; ++p) {
            void* pObj = reinterpret_cast<void*>(p->payload);
            void* vtbl = *reinterpret_cast<void**>(pObj);
            auto fn20 = *reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl) + 0x20);
            const uint64_t t0 = rec ? __rdtsc() : 0ULL;
            void* pSub = fn20(pObj);
            if (pSub != nullptr) {
                void* subVtbl = *reinterpret_cast<void**>(pSub);
                (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(subVtbl) + 0x10))(pSub);
            }
            if (rec) {
                rec(reinterpret_cast<uint64_t>(fn20), __rdtsc() - t0, 1u,
                    static_cast<uint32_t>(count));
            }
        }

        uint32_t idx = 0;
        for (GXLightSortItem16* p = pFirst; p != pLast; ++p, ++idx) {
            void* pObj = reinterpret_cast<void*>(p->payload);
            void* vtbl = *reinterpret_cast<void**>(pObj);
            auto fn38 = *reinterpret_cast<void (**)(void*, void*, uint32_t)>(static_cast<uint8_t*>(vtbl) + 0x38);
            const uint64_t t0 = rec ? __rdtsc() : 0ULL;
            fn38(pObj, pRenderCtx, idx);
            if (rec) {
                rec(reinterpret_cast<uint64_t>(fn38), __rdtsc() - t0, 2u,
                    static_cast<uint32_t>(count));
            }
        }
        encodedCount = (static_cast<uint32_t>(count) << 28) & 0xf0000000u;
    }

    uint8_t* pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    void* pSubTarget = (pGlobal6c8[0x84] != 0)
        ? *reinterpret_cast<void**>(pGlobal6c8 + 0x78)
        : *reinterpret_cast<void**>(pGlobal6c8 + 0x10);
    auto* const rec_sub = g_bb_sub_2293060_record;
    const uint64_t t_sub0 = rec_sub ? __rdtsc() : 0ULL;
    sub_2194340(pGlobal6c8, pSubTarget, encodedCount);
    if (rec_sub) {
        rec_sub(0x2194340ULL, __rdtsc() - t_sub0, 4u, 0u);
    }

    if (sortVec.begin != nullptr && !usingInlineSortBuf) {
        void* vtbl = *reinterpret_cast<void**>(sortVec.alloc);
        (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x70))(sortVec.alloc, sortVec.begin);
    }
}

// ============================================================================
// 0x2292f20: sub_2292f20 (167 bytes)
// Tests bounding volume against 6 frustum planes at pSelf + 0x160..0x1b0
// Returns 0 = outside, 1 = intersecting, 2 = inside
// ============================================================================
uint32_t sub_2292f20(const void* pSelf, const void* pVolume) {
    const uint8_t* planesBase = static_cast<const uint8_t*>(pSelf) + 0x160;
    uint32_t hasIntersect = 0;
    for (uint32_t i = 0; i < 6; ++i) {
        alignas(16) __m128 plane = _mm_load_ps(reinterpret_cast<const float*>(planesBase + i * 0x10));
        uint32_t res = sub_e4a6b0(pVolume, &plane);
        if (res == 0) {
            return 0;
        }
        if (res == 1) {
            hasIntersect = 1;
        }
    }
    return (hasIntersect == 1) ? 1u : 2u;
}

// ============================================================================
// 0x2292dc0: sub_2292dc0 (340 bytes)
// Tests capsule/sphere/OBB light volume against frustum AABB, 12 edges, and planes
// ============================================================================
uint32_t sub_2292dc0(const void* pSelf, const void* pVolume) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    if (!sub_20b01c0(selfBytes + 0x220, pVolume)) {
        return 0;
    }
    const uint8_t* planesBase = selfBytes + 0x160;
    struct CachedFrustumEdges {
        alignas(16) uint8_t planes[0x60];
        alignas(16) __m128  edges[36];
        uintptr_t           owner_tcb;
        bool                valid;
    };
    static CachedFrustumEdges s_edgeCaches[64]{};
    const uintptr_t cur_tcb = gx_guest_tls_base();
    CachedFrustumEdges& s_edgeCache = s_edgeCaches[((cur_tcb >> 12) ^ (cur_tcb >> 20)) & 63u];
    if (!s_edgeCache.valid || s_edgeCache.owner_tcb != cur_tcb ||
        std::memcmp(s_edgeCache.planes, planesBase, 0x60) != 0) {
        std::memcpy(s_edgeCache.planes, planesBase, 0x60);
        sub_2668a30(planesBase, s_edgeCache.edges);

        const __m128 signFlipXY = _mm_setr_ps(-1.0f, -1.0f, 1.0f, 1.0f);
        const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
        const __m128 unitW = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

        for (size_t i = 0; i < 36; i += 3) {
            s_edgeCache.edges[i + 0] = _mm_or_ps(_mm_and_ps(_mm_mul_ps(signFlipXY, s_edgeCache.edges[i + 0]), maskXYZ), unitW);
            s_edgeCache.edges[i + 1] = _mm_and_ps(_mm_mul_ps(signFlipXY, s_edgeCache.edges[i + 1]), maskXYZ);
            s_edgeCache.edges[i + 2] = _mm_and_ps(_mm_mul_ps(signFlipXY, s_edgeCache.edges[i + 2]), maskXYZ);
        }
        s_edgeCache.owner_tcb = cur_tcb;
        s_edgeCache.valid = true;
    }

    const uint8_t* volBytes = static_cast<const uint8_t*>(pVolume);
    float radius = *reinterpret_cast<const float*>(volBytes + 0x20);
    float radiusSq = radius * radius;
    for (uint32_t i = 0; i < 12; ++i) {
        float distSq = sub_20ad260(pVolume, &s_edgeCache.edges[i * 3], 0, 0, 0);
        if (radiusSq > distSq) {
            return 1;
        }
    }

    __m128 v0 = _mm_load_ps(reinterpret_cast<const float*>(volBytes + 0x00));
    __m128 v1 = _mm_load_ps(reinterpret_cast<const float*>(volBytes + 0x10));
    uint32_t planeRes = sub_1dd8ad0(planesBase, v0, v1);
    return (planeRes == 2) ? 2u : 0u;
}

// ============================================================================
// 0x2292d50: sub_2292d50 (111 bytes)
// Tests bounding sphere [cx, cy, cz, radius] against frustum AABB and 6 planes
// ============================================================================
uint32_t sub_2292d50(const void* pSelf, const void* pSphere) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    __m128 sph = _mm_load_ps(static_cast<const float*>(pSphere));
    __m128 rad = _mm_shuffle_ps(sph, sph, 0xff);
    __m128 sMin = _mm_sub_ps(sph, rad);
    __m128 sMax = _mm_add_ps(sph, rad);

    const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 unitW = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

    sMin = _mm_or_ps(_mm_and_ps(sMin, maskXYZ), unitW);
    sMax = _mm_or_ps(_mm_and_ps(sMax, maskXYZ), unitW);

    __m128 fMin = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x220));
    __m128 fMax = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x230));

    __m128 cmp0 = _mm_cmplt_ps(fMax, sMin);
    __m128 cmp1 = _mm_cmplt_ps(sMax, fMin);
    __m128 outMask = _mm_and_ps(_mm_or_ps(cmp0, cmp1), maskXYZ);
    __m128 eqZero = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(outMask), _mm_setzero_si128()));
    if (_mm_movemask_ps(eqZero) == 0x0f) {
        return sub_20b26f0(selfBytes + 0x160, pSphere);
    }
    return 0;
}

// ============================================================================
// 0x2292ca0: sub_2292ca0 (167 bytes)
// Tests bounding volume against 6 frustum planes at pSelf + 0x160..0x1b0
// ============================================================================
uint32_t sub_2292ca0(const void* pSelf, const void* pVolume) {
    return sub_2292f20(pSelf, pVolume);
}

// ============================================================================
// 0x2292b80: sub_2292b80 (284 bytes)
// Pure SIMD Point vs Frustum AABB + 6-Plane test (returns 2 if inside, 0 if outside)
// ============================================================================
uint32_t sub_2292b80(const void* pSelf, const void* pPoint) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    __m128 pt = _mm_load_ps(static_cast<const float*>(pPoint));
    __m128 fMin = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x220));
    __m128 fMax = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x230));

    __m128 cMin = _mm_cmplt_ps(pt, fMin);
    __m128 cMax = _mm_cmplt_ps(fMax, pt);
    __m128 cOr = _mm_or_ps(cMin, cMax);
    __m128 cXYZ = _mm_shuffle_ps(cOr, cOr, 0x24);
    __m128 eqZ = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(cXYZ), _mm_setzero_si128()));
    if (_mm_movemask_ps(eqZ) != 0x0f) {
        return 0;
    }

    const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 unitW = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    __m128 pt4 = _mm_or_ps(_mm_and_ps(pt, maskXYZ), unitW);
    const __m128 zero = _mm_setzero_ps();

    static const size_t kPlaneOffsets[6] = { 0x160, 0x170, 0x190, 0x180, 0x1b0, 0x1a0 };
    for (size_t i = 0; i < 6; ++i) {
        __m128 pl = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + kPlaneOffsets[i]));
        __m128 prod = _mm_mul_ps(pt4, pl);
        __m128 shuf = _mm_movehdup_ps(prod);
        __m128 sums = _mm_add_ps(prod, shuf);
        shuf = _mm_movehl_ps(shuf, sums);
        prod = _mm_add_ss(sums, shuf);
        if (!_mm_comilt_ss(prod, zero)) {
            return 0;
        }
    }
    return 2;
}

// ============================================================================
// 0x2292a20: sub_2292a20 (340 bytes)
// Tests capsule/sphere/OBB light volume against frustum AABB, 12 edges, and planes
// ============================================================================
uint32_t sub_2292a20(const void* pSelf, const void* pVolume) {
    return sub_2292dc0(pSelf, pVolume);
}

// ============================================================================
// 0x22929b0: sub_22929b0 (111 bytes)
// Tests bounding sphere [cx, cy, cz, radius] against frustum AABB and 6 planes
// ============================================================================
uint32_t sub_22929b0(const void* pSelf, const void* pSphere) {
    return sub_2292d50(pSelf, pSphere);
}

// ============================================================================
// 0x22929a0: sub_22929a0 (12 bytes)
// Forwards frustum planes (+0x160) and volume to sub_20b2c40
// ============================================================================
uint32_t sub_22929a0(const void* pSelf, const void* pVolume) {
    return sub_20b2c40(static_cast<const uint8_t*>(pSelf) + 0x160, pVolume);
}

// ============================================================================
// 0x22928a0: sub_22928a0 (247 bytes)
// Pure SIMD AABB [minVec, maxVec] vs Frustum AABB + 6-Plane P/N-vertex test
// Returns 0 = outside, 1 = intersecting, 2 = completely inside
// ============================================================================
uint32_t sub_22928a0(const void* pSelf, const void* pAABB) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    const float* boxFloats = static_cast<const float*>(pAABB);

    __m128 fMin = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x220));
    __m128 fMax = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x230));
    __m128 bMin = _mm_load_ps(boxFloats + 0);
    __m128 bMax = _mm_load_ps(boxFloats + 4);

    const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 unitW = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    const __m128 zero = _mm_setzero_ps();

    __m128 sep = _mm_and_ps(_mm_or_ps(_mm_cmplt_ps(fMax, bMin), _mm_cmplt_ps(bMax, fMin)), maskXYZ);
    __m128 eqZ = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(sep), _mm_setzero_si128()));
    if (_mm_movemask_ps(eqZ) != 0x0f) {
        return 0;
    }

    bMin = _mm_or_ps(_mm_and_ps(bMin, maskXYZ), unitW);
    bMax = _mm_or_ps(_mm_and_ps(bMax, maskXYZ), unitW);

    const uint8_t* planes = selfBytes + 0x160;
#if defined(__AVX2__)
    if (gx_adhoc_opt::Enabled()) [[likely]] {
        gx_adhoc_opt::AddFrustumAvx2Calls(1ULL);
        const __m256 bMin256 = _mm256_insertf128_ps(_mm256_castps128_ps256(bMin), bMin, 1);
        const __m256 bMax256 = _mm256_insertf128_ps(_mm256_castps128_ps256(bMax), bMax, 1);
        const __m256 maskXYZ256 = _mm256_insertf128_ps(_mm256_castps128_ps256(maskXYZ), maskXYZ, 1);
        const __m256 zero256 = _mm256_setzero_ps();
        __m256 nOutAny = zero256;

        auto testPlanePair = [&](const float* p2) noexcept -> bool {
            const __m256 pl = _mm256_loadu_ps(p2);
            const __m256 geZero = _mm256_cmp_ps(zero256, _mm256_and_ps(pl, maskXYZ256), _CMP_LE_OQ);

            const __m256 pVert = _mm256_blendv_ps(bMax256, bMin256, geZero);
            const __m256 pMul  = _mm256_mul_ps(pl, pVert);
            const __m256 pSums = _mm256_add_ps(pMul, _mm256_movehdup_ps(pMul));
            const __m256 pDot  = _mm256_add_ps(pSums, _mm256_permute_ps(pSums, 0x4E));
            if ((_mm256_movemask_ps(_mm256_cmp_ps(zero256, pDot, _CMP_LT_OQ)) & 0x11) != 0) {
                return false;
            }

            const __m256 nVert = _mm256_blendv_ps(bMin256, bMax256, geZero);
            const __m256 nMul  = _mm256_mul_ps(pl, nVert);
            const __m256 nSums = _mm256_add_ps(nMul, _mm256_movehdup_ps(nMul));
            const __m256 nDot  = _mm256_add_ps(nSums, _mm256_permute_ps(nSums, 0x4E));
            nOutAny = _mm256_or_ps(nOutAny, _mm256_cmp_ps(zero256, nDot, _CMP_LT_OQ));
            return true;
        };

        if (!testPlanePair(reinterpret_cast<const float*>(planes + 0x00)) ||
            !testPlanePair(reinterpret_cast<const float*>(planes + 0x20)) ||
            !testPlanePair(reinterpret_cast<const float*>(planes + 0x40))) {
            return 0;
        }
        const uint32_t anyIntersect = ((_mm256_movemask_ps(nOutAny) & 0x11) != 0) ? 1u : 0u;
        return 2u - anyIntersect;
    }
#endif

    const __m128 allOnes = _mm_castsi128_ps(_mm_set1_epi32(-1));
    uint32_t anyIntersect = 0;
    for (int i = 0; i < 6; ++i) {
        __m128 pl = _mm_load_ps(reinterpret_cast<const float*>(planes + i * 0x10));
        __m128 geZero = _mm_cmple_ps(zero, _mm_and_ps(pl, maskXYZ));

        __m128 pVert = _mm_or_ps(_mm_and_ps(bMin, geZero), _mm_andnot_ps(geZero, bMax));
        __m128 pDot = _mm_mul_ps(pl, pVert);
        __m128 pShuf = _mm_movehdup_ps(pDot);
        __m128 pSums = _mm_add_ps(pDot, pShuf);
        pShuf = _mm_movehl_ps(pShuf, pSums);
        pDot = _mm_add_ss(pSums, pShuf);
        if (_mm_comilt_ss(zero, pDot)) {
            return 0;
        }

        __m128 nVert = _mm_or_ps(_mm_and_ps(bMax, geZero), _mm_and_ps(bMin, _mm_xor_ps(geZero, allOnes)));
        __m128 nDot = _mm_mul_ps(pl, nVert);
        __m128 nShuf = _mm_movehdup_ps(nDot);
        __m128 nSums = _mm_add_ps(nDot, nShuf);
        nShuf = _mm_movehl_ps(nShuf, nSums);
        nDot = _mm_add_ss(nSums, nShuf);
        if (_mm_comilt_ss(zero, nDot)) {
            anyIntersect = 1;
        }
    }
    return 2u - (anyIntersect & 1u);
}

// ============================================================================
// 0x2292840: sub_2292840 (95 bytes)
// Computes far-plane corner distance from camera origin:
// sqrt(farZ^2 + (farZ * tan(fovY*0.5))^2 + (farZ * tan(fovY*0.5) * aspect)^2)
// ============================================================================
float sub_2292840(const void* pSelf) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    float fovY = *reinterpret_cast<const float*>(selfBytes + 0x140);
    float farZ = *reinterpret_cast<const float*>(selfBytes + 0x144);
    float tanHalf = sub_2bbe648(fovY * 0.5f);
    float aspect = *reinterpret_cast<const float*>(selfBytes + 0x14c);
    float halfW = farZ * (tanHalf * aspect);
    float halfH = farZ * tanHalf;
    return std::sqrt(farZ * farZ + (halfH * halfH + halfW * halfW));
}

// ============================================================================
// 0x22926f0: sub_22926f0 (331 bytes)
// Computes the 8 view-space frustum corner points (4 near + 4 far) into pOutCorners8
// ============================================================================
void sub_22926f0(const void* pSelf, void* pOutCorners8) {
    const uint8_t* selfBytes = static_cast<const uint8_t*>(pSelf);
    float fovY = *reinterpret_cast<const float*>(selfBytes + 0x140);
    float farZ = *reinterpret_cast<const float*>(selfBytes + 0x144);
    float nearZ = *reinterpret_cast<const float*>(selfBytes + 0x148);
    float tanHalf = sub_2bbe648(fovY * 0.5f);
    float aspect = *reinterpret_cast<const float*>(selfBytes + 0x14c);

    float tanAspect = tanHalf * aspect;
    float farX = farZ * tanAspect;
    float nearX = nearZ * tanAspect;
    float farY = farZ * tanHalf;
    float nearY = nearZ * tanHalf;

    __m128* out = static_cast<__m128*>(pOutCorners8);
    out[0] = _mm_setr_ps(nearX, nearY, nearZ, 0.0f);
    out[1] = _mm_setr_ps(-nearX, nearY, nearZ, 0.0f);
    out[2] = _mm_setr_ps(nearX, -nearY, nearZ, 0.0f);
    out[3] = _mm_setr_ps(-nearX, -nearY, nearZ, 0.0f);
    out[4] = _mm_setr_ps(farX, farY, farZ, 0.0f);
    out[5] = _mm_setr_ps(-farX, farY, farZ, 0.0f);
    out[6] = _mm_setr_ps(farX, -farY, farZ, 0.0f);
    out[7] = _mm_setr_ps(-farX, -farY, farZ, 0.0f);
}

// ============================================================================
// 0x2291c30: sub_2291c30 (2,742 bytes)
// Updates GXCullVolume matrices, 6 world-space frustum planes, 8 corners,
// and world-space frustum AABB from a camera descriptor
// ============================================================================
void sub_2291c30(void* pSelf, const void* pCameraDesc) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    const uint8_t* camBytes = static_cast<const uint8_t*>(pCameraDesc);

    uint32_t width = *reinterpret_cast<const uint32_t*>(camBytes + 0x5c);
    uint32_t height = *reinterpret_cast<const uint32_t*>(camBytes + 0x60);
    *reinterpret_cast<uint32_t*>(selfBytes + 0x110) = width;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x114) = height;

    float fovY = *reinterpret_cast<const float*>(camBytes + 0x50);
    float farZ = *reinterpret_cast<const float*>(camBytes + 0x54);
    float nearZ = *reinterpret_cast<const float*>(camBytes + 0x58);
    *reinterpret_cast<float*>(selfBytes + 0x140) = fovY;
    *reinterpret_cast<float*>(selfBytes + 0x144) = farZ;
    *reinterpret_cast<float*>(selfBytes + 0x148) = nearZ;
    const float aspectOverride = *reinterpret_cast<const float*>(camBytes + 0x64);
    const float fallbackAspect =
        (height != 0u) ? (static_cast<float>(static_cast<int64_t>(width)) /
                          static_cast<float>(static_cast<int64_t>(height)))
                       : (16.0f / 9.0f);
    *reinterpret_cast<float*>(selfBytes + 0x14c) =
        (aspectOverride > 0.0f && std::isfinite(aspectOverride)) ? aspectOverride : fallbackAspect;

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x240), _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x00)));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x250), _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x10)));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x260), _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x20)));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x270), _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x30)));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x280), _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x40)));
    *reinterpret_cast<float*>(selfBytes + 0x290) = fovY;
    *reinterpret_cast<float*>(selfBytes + 0x294) = farZ;
    *reinterpret_cast<float*>(selfBytes + 0x298) = nearZ;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x29c) = width;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x2a0) = height;
    *reinterpret_cast<float*>(selfBytes + 0x2a4) = *reinterpret_cast<const float*>(camBytes + 0x64);
    *reinterpret_cast<float*>(selfBytes + 0x2ac) = *reinterpret_cast<const float*>(camBytes + 0x6c);
    _mm_storeu_ps(reinterpret_cast<float*>(selfBytes + 0x2b0), _mm_loadu_ps(reinterpret_cast<const float*>(camBytes + 0x70)));
    *reinterpret_cast<uint32_t*>(selfBytes + 0x2c0) = *reinterpret_cast<const uint32_t*>(camBytes + 0x80);

    alignas(16) __m128 invCamCols[4];
    invertMatrix4x4Culler(reinterpret_cast<const __m128*>(camBytes), invCamCols);

    alignas(16) __m128 projRows[4];
    sub_21aa6c0(projRows, camBytes);

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x10), invCamCols[0]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x20), invCamCols[1]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x30), invCamCols[2]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x40), invCamCols[3]);

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x90), projRows[0]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xa0), projRows[1]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xb0), projRows[2]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xc0), projRows[3]);

    __m128 hi01 = _mm_unpackhi_ps(invCamCols[0], invCamCols[1]);
    __m128 sh0 = _mm_shuffle_ps(hi01, invCamCols[2], 0x24);
    __m128 hl = _mm_movehl_ps(sh0, invCamCols[3]);
    __m128 camAxisZ = _mm_shuffle_ps(sh0, hl, 0x24);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x130), camAxisZ);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x120), camAxisZ);

    float tanHalfFov = sub_2bbe648(*reinterpret_cast<const float*>(selfBytes + 0x140) * 0.5f);
    float tanRef = sub_2bbe648(0.47996554f); // 0x3ef5be0b
    const uint32_t rawHeight = *reinterpret_cast<uint32_t*>(selfBytes + 0x114);
    const uint32_t lodRefHeight = (rawHeight > 1080u) ? 1080u : rawHeight;
    float heightScale = static_cast<float>(static_cast<int64_t>(lodRefHeight)) / 720.0f;
    float lodScale = (tanHalfFov / tanRef) / heightScale;
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x130), _mm_mul_ps(camAxisZ, _mm_set1_ps(lodScale)));
    *reinterpret_cast<float*>(selfBytes + 0x150) = lodScale;

    for (int i = 0; i < 4; ++i) {
        __m128 r = invCamCols[i];
        __m128 m = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), projRows[0]),
                       _mm_mul_ps(_mm_shuffle_ps(r, r, 0xaa), projRows[2])),
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), projRows[1]),
                       _mm_mul_ps(_mm_shuffle_ps(r, r, 0xff), projRows[3])));
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xd0 + i * 0x10), m);
    }

    alignas(16) __m128 viewWorldCols[4] = {
        _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x00)),
        _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x10)),
        _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x20)),
        _mm_load_ps(reinterpret_cast<const float*>(camBytes + 0x30))
    };
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x50), viewWorldCols[0]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x60), viewWorldCols[1]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x70), viewWorldCols[2]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x80), viewWorldCols[3]);

    __m128 pt0 = _mm_movelh_ps(projRows[0], projRows[1]);
    __m128 pt1 = _mm_movehl_ps(projRows[1], projRows[0]);
    __m128 pt2 = _mm_movelh_ps(projRows[2], projRows[3]);
    __m128 pt3 = _mm_movehl_ps(projRows[3], projRows[2]);

    __m128 pc0 = _mm_shuffle_ps(pt0, pt2, 0x88);
    __m128 pc1 = _mm_shuffle_ps(pt0, pt2, 0xdd);
    __m128 pc2 = _mm_shuffle_ps(pt1, pt3, 0x88);
    __m128 pc3 = _mm_shuffle_ps(pt1, pt3, 0xdd);
    const __m128 zero = _mm_setzero_ps();

    __m128 vPlanes[6];
    vPlanes[0] = _mm_sub_ps(zero, _mm_add_ps(pc3, pc0));
    vPlanes[1] = _mm_sub_ps(zero, _mm_sub_ps(pc3, pc0));
    vPlanes[2] = _mm_sub_ps(zero, _mm_add_ps(pc3, pc1));
    vPlanes[3] = _mm_sub_ps(zero, _mm_sub_ps(pc3, pc1));
    vPlanes[4] = _mm_sub_ps(zero, pc2);
    vPlanes[5] = _mm_sub_ps(zero, _mm_sub_ps(pc3, pc2));

    for (int i = 0; i < 6; ++i) {
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x1c0 + i * 0x10), vPlanes[i]);
    }

    __m128 vt0 = _mm_movelh_ps(invCamCols[0], invCamCols[1]);
    __m128 vt1 = _mm_movehl_ps(invCamCols[1], invCamCols[0]);
    __m128 vt2 = _mm_movelh_ps(invCamCols[2], invCamCols[3]);
    __m128 vt3 = _mm_movehl_ps(invCamCols[3], invCamCols[2]);

    __m128 vc0 = _mm_shuffle_ps(vt0, vt2, 0x88);
    __m128 vc1 = _mm_shuffle_ps(vt0, vt2, 0xdd);
    __m128 vc2 = _mm_shuffle_ps(vt1, vt3, 0x88);
    __m128 vc3 = _mm_shuffle_ps(vt1, vt3, 0xdd);

    const size_t kWorldPlaneWriteOrder[6] = { 0x160, 0x170, 0x180, 0x190, 0x1b0, 0x1a0 };
    const int kViewPlaneSrcIdx[6] = { 0, 1, 2, 3, 5, 4 };
    for (int i = 0; i < 6; ++i) {
        __m128 vp = vPlanes[kViewPlaneSrcIdx[i]];
        __m128 wp = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(vp, vp, 0x00), vc0),
                       _mm_mul_ps(_mm_shuffle_ps(vp, vp, 0x55), vc1)),
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(vp, vp, 0xaa), vc2),
                       _mm_mul_ps(_mm_shuffle_ps(vp, vp, 0xff), vc3)));
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + kWorldPlaneWriteOrder[i]), wp);
    }

    alignas(16) __m128 corners[8];
    sub_2668760(selfBytes + 0x1c0, corners);

    __m128 aabbMin = _mm_castsi128_ps(_mm_setr_epi32(0x7f7fffff, 0x7f7fffff, 0x7f7fffff, 0x3f800000));
    __m128 aabbMax = _mm_castsi128_ps(_mm_setr_epi32(static_cast<int32_t>(0xff7fffffu),
                                                     static_cast<int32_t>(0xff7fffffu),
                                                     static_cast<int32_t>(0xff7fffffu),
                                                     0x3f800000));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x220), aabbMin);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x230), aabbMax);

    const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 unitW = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

    for (int i = 0; i < 8; ++i) {
        __m128 c = _mm_add_ps(_mm_and_ps(corners[i], maskXYZ), unitW);
        __m128 wc = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(viewWorldCols[0], _mm_shuffle_ps(c, c, 0x00)),
                       _mm_mul_ps(viewWorldCols[1], _mm_shuffle_ps(c, c, 0x55))),
            _mm_add_ps(_mm_mul_ps(viewWorldCols[2], _mm_shuffle_ps(c, c, 0xaa)),
                       _mm_mul_ps(viewWorldCols[3], _mm_shuffle_ps(c, c, 0xff))));
        corners[i] = wc;
        aabbMax = _mm_max_ps(aabbMax, wc);
        aabbMin = _mm_min_ps(aabbMin, wc);
    }

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x230), aabbMax);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x220), aabbMin);
}

// ============================================================================
// 0x2291c20: sub_2291c20 (1 byte)
// Base destructor of GXCullVolume (no-op)
// ============================================================================
void sub_2291c20(void* /*pSelf*/) {}

// ============================================================================
// 0x2291c10: sub_2291c10 (5 bytes)
// Deleting destructor of GXCullVolume
// ============================================================================
void sub_2291c10(void* pSelf) {
    sub_2bbe588(pSelf);
}

// ============================================================================
// 0x22919c0: sub_22919c0 (578 bytes)
// Constructor of GXCullVolume (vtable 0x5360f40)
// ============================================================================
void sub_22919c0(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x00) = GX_VMA(0x5360f40ULL);

    const __m128 id0 = _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f);
    const __m128 id1 = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
    const __m128 id2 = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
    const __m128 id3 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

    for (size_t base : { static_cast<size_t>(0x10), static_cast<size_t>(0x50),
                         static_cast<size_t>(0x90), static_cast<size_t>(0xd0) }) {
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x00), id0);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x10), id1);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x20), id2);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x30), id3);
    }

    *reinterpret_cast<uint64_t*>(selfBytes + 0x110) = 0x000002d000000500ULL;
    const __m128 zero = _mm_setzero_ps();
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x130), zero);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x120), zero);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x140) = 0x3f75be0bULL;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x148) = 0;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x150) = 0x3f800000u;

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x240), id0);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x250), id1);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x260), id2);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x270), id3);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x290) = 0x3dcccccd3f75be0bULL;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x298) = 0x459c4000u;
    *reinterpret_cast<uint32_t*>(selfBytes + 0x2a4) = 0;

    uint8_t* pGlobal6c8 = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    if (pGlobal6c8 != nullptr) {
        uint8_t* pDev90 = *reinterpret_cast<uint8_t**>(pGlobal6c8 + 0x90);
        *reinterpret_cast<uint32_t*>(selfBytes + 0x29c) = *reinterpret_cast<uint32_t*>(pDev90 + 0x80);
        *reinterpret_cast<uint32_t*>(selfBytes + 0x2a0) = *reinterpret_cast<uint32_t*>(pDev90 + 0x84);
    } else {
        *reinterpret_cast<uint64_t*>(selfBytes + 0x29c) = 0;
    }

    selfBytes[0x2a8] = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x2bc) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x2b4) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x2ac) = 0;

    std::memset(selfBytes + 0x160, 0, 0xc0);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x220),
                 _mm_castsi128_ps(_mm_setr_epi32(0x7f7fffff, 0x7f7fffff, 0x7f7fffff, 0x3f800000)));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x230),
                 _mm_castsi128_ps(_mm_setr_epi32(static_cast<int32_t>(0xff7fffffu),
                                                 static_cast<int32_t>(0xff7fffffu),
                                                 static_cast<int32_t>(0xff7fffffu),
                                                 0x3f800000)));
}

void sub_21aa290(void* pOutProjMat, void* pCameraOrVolume);
void sub_2168b60(void* pCtx, const void* a2, void* res0, uint32_t a4, void* res1, uint32_t a6, uint32_t fmt);
void sub_21bb550(void* pSubTarget, void* a2, void* a3);
void sub_2168880(void* pCtx, void* a2, void* a3, uint32_t a4, uint32_t a5, uint32_t a6,
                 uint32_t a7, void* a8, uint32_t a9, void* a10);
void sub_2168660(void* pCtx, void* a2, void* a3, void* a4);
void sub_26b4ef0(void* pCtx, void* pTarget, void* pDesc, const float* rgba);
void sub_26af700(void* pCtxSub);
void sub_26b5f50(void* pCtx, void* pTarget, void* pDesc, uint32_t stencilVal, uint32_t flags, float depthVal);
uint8_t* sub_2289bb0(void* pCmdBuf, uint32_t type, uint32_t size, uint32_t align);
void sub_2289ca0(void* pCmdBuf, const void* pHeaderDesc);
void* sub_e45560(void* pArena, uint32_t size, uint32_t align);

// ============================================================================
// 0x2291530: sub_2291530 (1,010 bytes)
// Copies GXCullContext state (+0x10 .. +0x3f8) from pSrc to pDst
// ============================================================================
void sub_2291530(void* pDst, const void* pSrc) {
    uint8_t* dstBytes = static_cast<uint8_t*>(pDst);
    const uint8_t* srcBytes = static_cast<const uint8_t*>(pSrc);

    for (size_t off = 0x10; off <= 0x100; off += 0x10) {
        _mm_store_ps(reinterpret_cast<float*>(dstBytes + off),
                     _mm_load_ps(reinterpret_cast<const float*>(srcBytes + off)));
    }

    *reinterpret_cast<uint32_t*>(dstBytes + 0x110) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x110);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x114) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x114);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x118) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x118);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x11c) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x11c);

    for (size_t off = 0x130; off <= 0x220; off += 0x10) {
        _mm_store_ps(reinterpret_cast<float*>(dstBytes + off),
                     _mm_load_ps(reinterpret_cast<const float*>(srcBytes + off)));
    }

    std::memcpy(dstBytes + 0x230, srcBytes + 0x230, 0x11 * sizeof(uint32_t));

    for (size_t off = 0x280; off <= 0x3a0; off += 0x10) {
        _mm_store_ps(reinterpret_cast<float*>(dstBytes + off),
                     _mm_load_ps(reinterpret_cast<const float*>(srcBytes + off)));
    }

    *reinterpret_cast<float*>(dstBytes + 0x3b0) = *reinterpret_cast<const float*>(srcBytes + 0x3b0);
    *reinterpret_cast<float*>(dstBytes + 0x3b4) = *reinterpret_cast<const float*>(srcBytes + 0x3b4);
    *reinterpret_cast<float*>(dstBytes + 0x3b8) = *reinterpret_cast<const float*>(srcBytes + 0x3b8);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x3bc) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x3bc);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x3c0) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x3c0);
    *reinterpret_cast<float*>(dstBytes + 0x3c4) = *reinterpret_cast<const float*>(srcBytes + 0x3c4);
    *reinterpret_cast<float*>(dstBytes + 0x3cc) = *reinterpret_cast<const float*>(srcBytes + 0x3cc);
    _mm_storeu_ps(reinterpret_cast<float*>(dstBytes + 0x3d0),
                  _mm_loadu_ps(reinterpret_cast<const float*>(srcBytes + 0x3d0)));
    *reinterpret_cast<uint32_t*>(dstBytes + 0x3e0) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x3e0);
    *reinterpret_cast<uint64_t*>(dstBytes + 0x3f0) = *reinterpret_cast<const uint64_t*>(srcBytes + 0x3f0);
    *reinterpret_cast<uint64_t*>(dstBytes + 0x3f8) = *reinterpret_cast<const uint64_t*>(srcBytes + 0x3f8);
}

// ============================================================================
// 0x22911b0: sub_22911b0 (884 bytes)
// Updates GXCullContext view (+0x10), proj (+0x50), viewProj (+0x90), invView (+0xd0)
// ============================================================================
void sub_22911b0(void* pSelf, const __m128* pViewMat, const __m128* pProjMat) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);

    __m128 v0 = pViewMat[0];
    __m128 v1 = pViewMat[1];
    __m128 v2 = pViewMat[2];
    __m128 v3 = pViewMat[3];
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x10), v0);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x20), v1);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x30), v2);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x40), v3);

    __m128 p0 = pProjMat[0];
    __m128 p1 = pProjMat[1];
    __m128 p2 = pProjMat[2];
    __m128 p3 = pProjMat[3];
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x50), p0);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x60), p1);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x70), p2);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x80), p3);

    auto mulRow = [&](__m128 r) -> __m128 {
        __m128 t0 = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), p0),
                               _mm_mul_ps(_mm_shuffle_ps(r, r, 0xaa), p2));
        __m128 t1 = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), p1),
                               _mm_mul_ps(_mm_shuffle_ps(r, r, 0xff), p3));
        return _mm_add_ps(t0, t1);
    };

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x90), mulRow(v0));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xa0), mulRow(v1));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xb0), mulRow(v2));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xc0), mulRow(v3));

    invertMatrix4x4Culler(pViewMat, reinterpret_cast<__m128*>(selfBytes + 0xd0));
}

// ============================================================================
// 0x2290dd0: sub_2290dd0 (987 bytes)
// Updates GXCullContext from a world/camera volume object
// ============================================================================
void sub_2290dd0(void* pSelf, void* pCameraVolume) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    const __m128* camCols = static_cast<const __m128*>(pCameraVolume);

    invertMatrix4x4Culler(camCols, reinterpret_cast<__m128*>(selfBytes + 0x10));

    alignas(16) __m128 projCols[4];
    sub_21aa290(projCols, pCameraVolume);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x50), projCols[0]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x60), projCols[1]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x70), projCols[2]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x80), projCols[3]);

    __m128 v0 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x10));
    __m128 v1 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x20));
    __m128 v2 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x30));
    __m128 v3 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x40));

    __m128 p0 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x50));
    __m128 p1 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x60));
    __m128 p2 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x70));
    __m128 p3 = _mm_load_ps(reinterpret_cast<const float*>(selfBytes + 0x80));

    auto mulRow = [&](__m128 r) -> __m128 {
        __m128 t0 = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), p0),
                               _mm_mul_ps(_mm_shuffle_ps(r, r, 0xaa), p2));
        __m128 t1 = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), p1),
                               _mm_mul_ps(_mm_shuffle_ps(r, r, 0xff), p3));
        return _mm_add_ps(t0, t1);
    };

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x90), mulRow(v0));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xa0), mulRow(v1));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xb0), mulRow(v2));
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xc0), mulRow(v3));

    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xd0), camCols[0]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xe0), camCols[1]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0xf0), camCols[2]);
    _mm_store_ps(reinterpret_cast<float*>(selfBytes + 0x100), camCols[3]);

    sub_2291c30(selfBytes + 0x120, pCameraVolume);
    *reinterpret_cast<void**>(selfBytes + 0x3f8) = pCameraVolume;
}

// ============================================================================
// 0x2290dc0: sub_2290dc0 (11 bytes)
// Base destructor of GXCullContext (vtable 0x53b7fe0)
// ============================================================================
void sub_2290dc0(void* pSelf) {
    *reinterpret_cast<uint64_t*>(pSelf) = GX_VMA(0x53b7fe0ULL);
}

// ============================================================================
// 0x2290db0: sub_2290db0 (5 bytes)
// Deleting destructor of GXCullContext
// ============================================================================
void sub_2290db0(void* pSelf) {
    sub_2bbe588(pSelf);
}

// ============================================================================
// 0x2290c80: sub_2290c80 (296 bytes)
// Constructor of GXCullContext (vtable 0x53b7fe0)
// ============================================================================
void sub_2290c80(void* pSelf, void* pCullVolumeOverride) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x00) = GX_VMA(0x53b7fe0ULL);

    const __m128 id0 = _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f);
    const __m128 id1 = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
    const __m128 id2 = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
    const __m128 id3 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

    for (size_t base : { static_cast<size_t>(0x10), static_cast<size_t>(0x50),
                         static_cast<size_t>(0x90), static_cast<size_t>(0xd0) }) {
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x00), id0);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x10), id1);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x20), id2);
        _mm_store_ps(reinterpret_cast<float*>(selfBytes + base + 0x30), id3);
    }

    *reinterpret_cast<uint64_t*>(selfBytes + 0x118) = 0;
    *reinterpret_cast<uint64_t*>(selfBytes + 0x110) = 0;
    sub_22919c0(selfBytes + 0x120);
    *reinterpret_cast<uint64_t*>(selfBytes + 0x3f8) = 0;
    *reinterpret_cast<void**>(selfBytes + 0x3f0) =
        (pCullVolumeOverride != nullptr) ? pCullVolumeOverride : (selfBytes + 0x120);
}

// ============================================================================
// 0x2290c70: sub_2290c70 (11 bytes)
// Sets boolean flag at pSelf + 0x6f8
// ============================================================================
void sub_2290c70(void* pSelf, uint64_t flag) {
    static_cast<uint8_t*>(pSelf)[0x6f8] = (flag != 0) ? 1 : 0;
}

// ============================================================================
// 0x2290c60: sub_2290c60 (9 bytes)
// Updates GXCullContext matrices from contiguous [viewMat, projMat] pair
// ============================================================================
void sub_2290c60(void* pSelf, const __m128* pViewAndProjMats) {
    sub_22911b0(pSelf, pViewAndProjMats, pViewAndProjMats + 4);
}

// ============================================================================
// 0x2290c20: sub_2290c20 (64 bytes)
// Binds a single resource via vtable + 0x68
// ============================================================================
void sub_2290c20(void* pSelf, uint32_t slot, void* pResource) {
    void* localRes = pResource;
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    (*reinterpret_cast<void (**)(void*, uint32_t, uint32_t, void**)>(static_cast<uint8_t*>(vtbl) + 0x68))(
        pSelf, slot, 1, &localRes);
}

// ============================================================================
// 0x2290c10: sub_2290c10 (13 bytes)
// Stores 16-byte vector at pSelf + 0x710
// ============================================================================
void sub_2290c10(void* pSelf, const __m128* pVec) {
    _mm_store_ps(reinterpret_cast<float*>(static_cast<uint8_t*>(pSelf) + 0x710), *pVec);
}

// ============================================================================
// 0x2290c00: sub_2290c00 (9 bytes)
// ============================================================================
uint64_t sub_2290c00(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x60))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290bf0: sub_2290bf0 (6 bytes)
// ============================================================================
uint64_t sub_2290bf0(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x58))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290be0: sub_2290be0 (6 bytes)
// ============================================================================
uint64_t sub_2290be0(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x50))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290bd0: sub_2290bd0 (9 bytes)
// ============================================================================
uint64_t sub_2290bd0(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x48))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290bc0: sub_2290bc0 (6 bytes)
// ============================================================================
uint64_t sub_2290bc0(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x40))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290bb0: sub_2290bb0 (6 bytes)
// ============================================================================
uint64_t sub_2290bb0(void* pSelf, uint64_t a2, uint64_t a3, uint64_t a4) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    return (*reinterpret_cast<uint64_t (**)(void*, uint64_t, uint64_t, uint64_t)>(static_cast<uint8_t*>(vtbl) + 0x38))(
        pSelf, a2, a3, a4);
}

// ============================================================================
// 0x2290ab0: sub_2290ab0 (245 bytes)
// Copies/resolves render targets and depth targets via pSelf + 0x438 / +0x440
// ============================================================================
void sub_2290ab0(void* pSelf, void* pDesc) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* descBytes = static_cast<uint8_t*>(pDesc);
    uint8_t* pObj10 = *reinterpret_cast<uint8_t**>(descBytes + 0x10);

    if (pObj10 != nullptr) {
        uint8_t* pObj00 = *reinterpret_cast<uint8_t**>(descBytes + 0x00);
        if (pObj00 != nullptr &&
            *reinterpret_cast<void**>(descBytes + 0x08) != nullptr &&
            *reinterpret_cast<void**>(descBytes + 0x18) != nullptr) {
            void* vtbl0 = *reinterpret_cast<void**>(pObj00);
            uint8_t* pSub48 = *reinterpret_cast<uint8_t**>(pObj00 + 0x48);
            uint32_t fmt = *reinterpret_cast<uint32_t*>(pSub48 + 0x30);
            void* pCtx = *reinterpret_cast<void**>(selfBytes + 0x438);
            void* res0 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl0) + 0x28))(pObj00);
            pObj10 = *reinterpret_cast<uint8_t**>(descBytes + 0x10);
            void* vtbl1 = *reinterpret_cast<void**>(pObj10);
            void* res1 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl1) + 0x28))(pObj10);
            sub_2168b60(pCtx, pDesc, res0, 0, res1, 0, fmt);
            sub_21bb550(selfBytes + 0x440,
                        *reinterpret_cast<void**>(descBytes + 0x08),
                        *reinterpret_cast<void**>(descBytes + 0x18));
            return;
        }
    }

    void* pObj08 = *reinterpret_cast<void**>(descBytes + 0x08);
    if (pObj08 != nullptr) {
        void* pObj18 = *reinterpret_cast<void**>(descBytes + 0x18);
        if (pObj18 != nullptr) {
            sub_21bb550(selfBytes + 0x440, pObj08, pObj18);
            return;
        }
    }

    if (pObj10 != nullptr) {
        uint8_t* pObj00 = *reinterpret_cast<uint8_t**>(descBytes + 0x00);
        if (pObj00 != nullptr) {
            void* vtbl0 = *reinterpret_cast<void**>(pObj00);
            uint8_t* pSub48 = *reinterpret_cast<uint8_t**>(pObj00 + 0x48);
            uint32_t fmt = *reinterpret_cast<uint32_t*>(pSub48 + 0x30);
            void* pCtx = *reinterpret_cast<void**>(selfBytes + 0x438);
            void* res0 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl0) + 0x28))(pObj00);
            pObj10 = *reinterpret_cast<uint8_t**>(descBytes + 0x10);
            void* vtbl1 = *reinterpret_cast<void**>(pObj10);
            void* res1 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl1) + 0x28))(pObj10);
            sub_2168b60(pCtx, nullptr, res0, 0, res1, 0, fmt);
        }
    }
}

// ============================================================================
// 0x2290a80: sub_2290a80 (46 bytes)
// Dispatches copy/blit command packet via sub_2168b60
// ============================================================================
void sub_2290a80(void* pSelf, const void* pCmd) {
    const uint8_t* cmd = static_cast<const uint8_t*>(pCmd);
    void* pCtx = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x438);
    sub_2168b60(pCtx,
                pCmd,
                *reinterpret_cast<void* const*>(cmd + 0x00),
                *reinterpret_cast<const uint32_t*>(cmd + 0x08),
                *reinterpret_cast<void* const*>(cmd + 0x10),
                *reinterpret_cast<const uint32_t*>(cmd + 0x18),
                *reinterpret_cast<const uint32_t*>(cmd + 0x1c));
}

// ============================================================================
// 0x2290a00: sub_2290a00 (122 bytes)
// Dispatches surface copy if format is neither 0x15 nor 0x2e
// ============================================================================
void sub_2290a00(void* pSelf, void* pDesc) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* descBytes = static_cast<uint8_t*>(pDesc);
    if (*reinterpret_cast<void**>(descBytes + 0x08) == nullptr) {
        return;
    }
    uint8_t* pObj00 = *reinterpret_cast<uint8_t**>(descBytes + 0x00);
    if (pObj00 == nullptr) {
        return;
    }
    void* vtbl0 = *reinterpret_cast<void**>(pObj00);
    uint32_t fmt = (*reinterpret_cast<uint32_t (**)(void*)>(static_cast<uint8_t*>(vtbl0) + 0x38))(pObj00);
    if (fmt == 0x15u || fmt == 0x2eu) {
        return;
    }
    void* pCtx = *reinterpret_cast<void**>(selfBytes + 0x438);
    pObj00 = *reinterpret_cast<uint8_t**>(descBytes + 0x00);
    vtbl0 = *reinterpret_cast<void**>(pObj00);
    void* res0 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl0) + 0x28))(pObj00);

    uint8_t* pObj08 = *reinterpret_cast<uint8_t**>(descBytes + 0x08);
    void* vtbl1 = *reinterpret_cast<void**>(pObj08);
    void* res1 = (*reinterpret_cast<void* (**)(void*)>(static_cast<uint8_t*>(vtbl1) + 0x28))(pObj08);

    sub_2168b60(pCtx, pDesc, res0, 0, res1, 0, fmt);
}

// ============================================================================
// 0x22909b0: sub_22909b0 (73 bytes)
// Dispatches region copy command via sub_2168880
// ============================================================================
void sub_22909b0(void* pSelf, const void* pCmd) {
    const uint8_t* cmd = static_cast<const uint8_t*>(pCmd);
    void* pCtx = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x438);
    void* arg28 = *reinterpret_cast<void* const*>(cmd + 0x28);
    sub_2168880(pCtx,
                arg28,
                *reinterpret_cast<void* const*>(cmd + 0x00),
                *reinterpret_cast<const uint32_t*>(cmd + 0x08),
                *reinterpret_cast<const uint32_t*>(cmd + 0x0c),
                *reinterpret_cast<const uint32_t*>(cmd + 0x10),
                *reinterpret_cast<const uint32_t*>(cmd + 0x14),
                *reinterpret_cast<void* const*>(cmd + 0x18),
                *reinterpret_cast<const uint32_t*>(cmd + 0x20),
                arg28);
}

// ============================================================================
// 0x2290990: sub_2290990 (21 bytes)
// Forwards command to sub_2168660
// ============================================================================
void sub_2290990(void* pSelf, void* a2, void* a3) {
    void* pCtx = *reinterpret_cast<void**>(static_cast<uint8_t*>(pSelf) + 0x438);
    sub_2168660(pCtx, a2, a2, a3);
}

// ============================================================================
// 0x2290960: sub_2290960 (43 bytes)
// Calls vtbl + 0x28 then tail-calls vtbl + 0x30
// ============================================================================
void sub_2290960(void* pSelf, const void* pCmd) {
    const uint8_t* cmd = static_cast<const uint8_t*>(pCmd);
    void* vtbl0 = *reinterpret_cast<void**>(pSelf);
    (*reinterpret_cast<void (**)(void*, uint32_t, const void*, void*)>(static_cast<uint8_t*>(vtbl0) + 0x28))(
        pSelf,
        *reinterpret_cast<const uint32_t*>(cmd + 0x00),
        cmd + 0x08,
        *reinterpret_cast<void* const*>(cmd + 0x48));
    void* vtbl1 = *reinterpret_cast<void**>(pSelf);
    (*reinterpret_cast<void (**)(void*)>(static_cast<uint8_t*>(vtbl1) + 0x30))(pSelf);
}

// ============================================================================
// 0x2290950: sub_2290950 (6 bytes)
// ============================================================================
void sub_2290950(void* pSelf, void* a2) {
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    (*reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x20))(pSelf, a2);
}

// ============================================================================
// 0x2290930: sub_2290930 (22 bytes)
// Unpacks command and tail-calls vtbl + 0x18
// ============================================================================
void sub_2290930(void* pSelf, const void* pCmd) {
    const uint8_t* cmd = static_cast<const uint8_t*>(pCmd);
    void* vtbl = *reinterpret_cast<void**>(pSelf);
    (*reinterpret_cast<void (**)(void*, uint32_t, const void*, void*)>(static_cast<uint8_t*>(vtbl) + 0x18))(
        pSelf,
        *reinterpret_cast<const uint32_t*>(cmd + 0x00),
        cmd + 0x08,
        *reinterpret_cast<void* const*>(cmd + 0x48));
}

// ============================================================================
// 0x2290810: sub_2290810 (276 bytes)
// Executes render target color clear and depth/stencil clear packet
// ============================================================================
void sub_2290810(void* pSelf, const void* pCmd) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    const uint8_t* cmd = static_cast<const uint8_t*>(pCmd);

    uint8_t* pColorTarget = *reinterpret_cast<uint8_t* const*>(cmd + 0x00);
    if (pColorTarget != nullptr) {
        uint32_t packedColor = *reinterpret_cast<const uint32_t*>(cmd + 0x14);
        const float inv255 = 1.0f / 255.0f;
        alignas(16) float rgba[4];
        rgba[0] = static_cast<float>((packedColor >> 16) & 0xffu) * inv255;
        rgba[1] = static_cast<float>((packedColor >> 8) & 0xffu) * inv255;
        rgba[2] = static_cast<float>(packedColor & 0xffu) * inv255;
        rgba[3] = static_cast<float>(packedColor >> 24) * inv255;

        uint8_t* pCtx = *reinterpret_cast<uint8_t**>(selfBytes + 0x438);
        uint8_t* pDesc = *reinterpret_cast<uint8_t**>(pColorTarget + 0x08);
        sub_26b4ef0(pCtx, pColorTarget + 0x10, pDesc + 0x18, rgba);
        sub_26af700(pCtx + 0x10);
    }

    uint8_t* pDepthTarget = *reinterpret_cast<uint8_t* const*>(cmd + 0x08);
    if (pDepthTarget != nullptr) {
        uint8_t* pCtx = *reinterpret_cast<uint8_t**>(selfBytes + 0x438);
        uint32_t clearFlags = *reinterpret_cast<const uint32_t*>(cmd + 0x10);
        float depthVal = *reinterpret_cast<const float*>(cmd + 0x18);
        uint32_t stencilVal = cmd[0x1c];
        uint8_t* pDesc = *reinterpret_cast<uint8_t**>(pDepthTarget + 0x08);
        sub_26b5f50(pCtx, pDepthTarget + 0x10, pDesc + 0x18, stencilVal, clearFlags, depthVal);
        sub_26af700(pCtx + 0x10);
    }
}

// ============================================================================
// 0x2290800: sub_2290800 (7 bytes)
// ============================================================================
void sub_2290800(void* pSelf, uint32_t val) {
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(pSelf) + 0x700) = val;
}

// ============================================================================
// 0x22907f0: sub_22907f0 (7 bytes)
// ============================================================================
void sub_22907f0(void* pSelf, uint32_t val) {
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(pSelf) + 0x6fc) = val;
}

// ============================================================================
// 0x22907e0: sub_22907e0 (3 bytes)
// ============================================================================
uint32_t sub_22907e0() {
    return 0;
}

// ============================================================================
// 0x22907d0: sub_22907d0 (1 byte)
// ============================================================================
void sub_22907d0() {}

// ============================================================================
// 0x22907c0: sub_22907c0 (3 bytes)
// ============================================================================
uint32_t sub_22907c0() {
    return 0;
}

// ============================================================================
// 0x22907b0: sub_22907b0 (4 bytes)
// ============================================================================
void* sub_22907b0(void* pSelf) {
    return pSelf;
}

// ============================================================================
// 0x2290660: sub_2290660 (182 bytes)
// Copies extended GXCommandContext state (+0x10 .. +0x44c)
// ============================================================================
void sub_2290660(void* pDst, const void* pSrc) {
    uint8_t* dstBytes = static_cast<uint8_t*>(pDst);
    const uint8_t* srcBytes = static_cast<const uint8_t*>(pSrc);

    sub_2291530(dstBytes, srcBytes);
    dstBytes[0x400] = srcBytes[0x400];
    dstBytes[0x401] = srcBytes[0x401];
    dstBytes[0x402] = srcBytes[0x402];
    dstBytes[0x403] = srcBytes[0x403];
    dstBytes[0x404] = srcBytes[0x404];

    __m128 u0 = _mm_loadu_ps(reinterpret_cast<const float*>(srcBytes + 0x405));
    __m128 u1 = _mm_loadu_ps(reinterpret_cast<const float*>(srcBytes + 0x415));
    __m128 u2 = _mm_loadu_ps(reinterpret_cast<const float*>(srcBytes + 0x425));
    __m128 u3 = _mm_loadu_ps(reinterpret_cast<const float*>(srcBytes + 0x435));
    _mm_storeu_ps(reinterpret_cast<float*>(dstBytes + 0x405), u0);
    _mm_storeu_ps(reinterpret_cast<float*>(dstBytes + 0x415), u1);
    _mm_storeu_ps(reinterpret_cast<float*>(dstBytes + 0x425), u2);
    _mm_storeu_ps(reinterpret_cast<float*>(dstBytes + 0x435), u3);

    *reinterpret_cast<uint32_t*>(dstBytes + 0x448) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x448);
    *reinterpret_cast<uint32_t*>(dstBytes + 0x44c) = *reinterpret_cast<const uint32_t*>(srcBytes + 0x44c);
}

// ============================================================================
// 0x2290640: sub_2290640 (18 bytes)
// Returns head pointer of command buffer at pSelf + 0x450
// ============================================================================
void* sub_2290640(const void* pSelf) {
    void* const* pCmdBuf = *reinterpret_cast<void* const* const*>(static_cast<const uint8_t*>(pSelf) + 0x450);
    return (pCmdBuf != nullptr) ? *pCmdBuf : nullptr;
}

// ============================================================================
// 0x2290570: sub_2290570 (199 bytes)
// Allocates a 0xf8-type command packet and commits pending sort key header
// ============================================================================
void sub_2290570(void* pSelf) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pPacket = sub_2289bb0(*reinterpret_cast<void**>(selfBytes + 0x450), 0xf8u, 0x08u, 0x04u);
    if (pPacket != nullptr && selfBytes[0x401] != 0) {
        uint32_t packedKey = (*reinterpret_cast<uint32_t*>(selfBytes + 0x110) << 28) |
                             ((*reinterpret_cast<uint32_t*>(selfBytes + 0x114) & 0x3fu) << 22) |
                             ((*reinterpret_cast<uint32_t*>(selfBytes + 0x118) & 0x3fu) << 16) |
                             static_cast<uint32_t>(*reinterpret_cast<uint16_t*>(selfBytes + 0x11c));
        struct PacketCommitDesc {
            uint32_t key;
            uint32_t pad;
            void* pPacket;
            uint8_t flag0;
            uint8_t flag1;
            uint8_t padTail[6];
        } desc = {};
        desc.key = packedKey;
        desc.pPacket = pPacket;
        uint8_t f1 = selfBytes[0x403];
        desc.flag0 = (f1 != 0) ? 0 : ((selfBytes[0x402] != 0) ? 1 : 0);
        desc.flag1 = f1;
        sub_2289ca0(*reinterpret_cast<void**>(selfBytes + 0x450), &desc);
        selfBytes[0x401] = 0;
    }
}

// ============================================================================
// 0x2290470: sub_2290470 (248 bytes)
// Enqueues a command packet for sub_2290c70 (set flag at +0x6f8)
// ============================================================================
void sub_2290470(void* pSelf, uint8_t flagVal) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pPacket = sub_2289bb0(*reinterpret_cast<void**>(selfBytes + 0x450), 0x04u, 0x18u, 0x04u);
    uint8_t* pPayload = nullptr;
    if (pPacket != nullptr) {
        if (selfBytes[0x401] != 0) {
            uint32_t packedKey = (*reinterpret_cast<uint32_t*>(selfBytes + 0x110) << 28) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x114) & 0x3fu) << 22) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x118) & 0x3fu) << 16) |
                                 static_cast<uint32_t>(*reinterpret_cast<uint16_t*>(selfBytes + 0x11c));
            struct PacketCommitDesc {
                uint32_t key;
                uint32_t pad;
                void* pPacket;
                uint8_t flag0;
                uint8_t flag1;
                uint8_t padTail[6];
            } desc = {};
            desc.key = packedKey;
            desc.pPacket = pPacket;
            uint8_t f1 = selfBytes[0x403];
            desc.flag0 = (f1 != 0) ? 0 : ((selfBytes[0x402] != 0) ? 1 : 0);
            desc.flag1 = f1;
            sub_2289ca0(*reinterpret_cast<void**>(selfBytes + 0x450), &desc);
            selfBytes[0x401] = 0;
        }
        pPayload = pPacket + pPacket[1] + 4;
        *reinterpret_cast<uint64_t*>(pPayload + 0x00) = GX_VMA(0x2290c70ULL);
        *reinterpret_cast<uint64_t*>(pPayload + 0x08) = static_cast<uint64_t>(flagVal);
        *reinterpret_cast<uint64_t*>(pPayload + 0x10) = 0;
    }
}

// ============================================================================
// 0x22902d0: sub_22902d0 (412 bytes)
// Enqueues a command packet for sub_2290c60 and updates GXCullContext matrices
// ============================================================================
void sub_22902d0(void* pSelf, const __m128* pViewMat, const __m128* pProjMat) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pCmdBuf = *reinterpret_cast<uint8_t**>(selfBytes + 0x450);
    __m128* pArenaMats = static_cast<__m128*>(sub_e45560(pCmdBuf + 0x38, 0x80u, 0x10u));
    pArenaMats[0] = pViewMat[0];
    pArenaMats[1] = pViewMat[1];
    pArenaMats[2] = pViewMat[2];
    pArenaMats[3] = pViewMat[3];
    pArenaMats[4] = pProjMat[0];
    pArenaMats[5] = pProjMat[1];
    pArenaMats[6] = pProjMat[2];
    pArenaMats[7] = pProjMat[3];

    uint8_t* pPacket = sub_2289bb0(*reinterpret_cast<void**>(selfBytes + 0x450), 0x04u, 0x18u, 0x04u);
    uint8_t* pPayload = nullptr;
    if (pPacket != nullptr) {
        if (selfBytes[0x401] != 0) {
            uint32_t packedKey = (*reinterpret_cast<uint32_t*>(selfBytes + 0x110) << 28) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x114) & 0x3fu) << 22) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x118) & 0x3fu) << 16) |
                                 static_cast<uint32_t>(*reinterpret_cast<uint16_t*>(selfBytes + 0x11c));
            struct PacketCommitDesc {
                uint32_t key;
                uint32_t pad;
                void* pPacket;
                uint8_t flag0;
                uint8_t flag1;
                uint8_t padTail[6];
            } desc = {};
            desc.key = packedKey;
            desc.pPacket = pPacket;
            uint8_t f1 = selfBytes[0x403];
            desc.flag0 = (f1 != 0) ? 0 : ((selfBytes[0x402] != 0) ? 1 : 0);
            desc.flag1 = f1;
            sub_2289ca0(*reinterpret_cast<void**>(selfBytes + 0x450), &desc);
            selfBytes[0x401] = 0;
        }
        pPayload = pPacket + pPacket[1] + 4;
        *reinterpret_cast<uint64_t*>(pPayload + 0x00) = GX_VMA(0x2290c60ULL);
        *reinterpret_cast<__m128**>(pPayload + 0x08) = pArenaMats;
        *reinterpret_cast<uint64_t*>(pPayload + 0x10) = 0;
    }

    sub_22911b0(selfBytes, pViewMat, pProjMat);
}

// ============================================================================
// 0x22901d0: sub_22901d0 (252 bytes)
// Enqueues a command packet for sub_2290c20 (bind resource slot)
// ============================================================================
void sub_22901d0(void* pSelf, uint32_t slot, void* pResource) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pPacket = sub_2289bb0(*reinterpret_cast<void**>(selfBytes + 0x450), 0x04u, 0x18u, 0x04u);
    uint8_t* pPayload = nullptr;
    if (pPacket != nullptr) {
        if (selfBytes[0x401] != 0) {
            uint32_t packedKey = (*reinterpret_cast<uint32_t*>(selfBytes + 0x110) << 28) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x114) & 0x3fu) << 22) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x118) & 0x3fu) << 16) |
                                 static_cast<uint32_t>(*reinterpret_cast<uint16_t*>(selfBytes + 0x11c));
            struct PacketCommitDesc {
                uint32_t key;
                uint32_t pad;
                void* pPacket;
                uint8_t flag0;
                uint8_t flag1;
                uint8_t padTail[6];
            } desc = {};
            desc.key = packedKey;
            desc.pPacket = pPacket;
            uint8_t f1 = selfBytes[0x403];
            desc.flag0 = (f1 != 0) ? 0 : ((selfBytes[0x402] != 0) ? 1 : 0);
            desc.flag1 = f1;
            sub_2289ca0(*reinterpret_cast<void**>(selfBytes + 0x450), &desc);
            selfBytes[0x401] = 0;
        }
        pPayload = pPacket + pPacket[1] + 4;
        *reinterpret_cast<uint64_t*>(pPayload + 0x00) = GX_VMA(0x2290c20ULL);
        *reinterpret_cast<uint64_t*>(pPayload + 0x08) = static_cast<uint64_t>(slot);
        *reinterpret_cast<void**>(pPayload + 0x10) = pResource;
    }
}

// ============================================================================
// 0x22900a0: sub_22900a0 (299 bytes)
// Enqueues a command packet for sub_2290c10 (store 16-byte vector + int at +0x10)
// ============================================================================
void sub_22900a0(void* pSelf, uint32_t extraVal, const __m128* pVec) {
    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    uint8_t* pCmdBuf = *reinterpret_cast<uint8_t**>(selfBytes + 0x450);
    uint8_t* pArenaBlock = static_cast<uint8_t*>(sub_e45560(pCmdBuf + 0x38, 0x20u, 0x10u));
    *reinterpret_cast<uint32_t*>(pArenaBlock + 0x10) = extraVal;
    _mm_store_ps(reinterpret_cast<float*>(pArenaBlock + 0x00), *pVec);

    uint8_t* pPacket = sub_2289bb0(*reinterpret_cast<void**>(selfBytes + 0x450), 0x04u, 0x18u, 0x04u);
    uint8_t* pPayload = nullptr;
    if (pPacket != nullptr) {
        if (selfBytes[0x401] != 0) {
            uint32_t packedKey = (*reinterpret_cast<uint32_t*>(selfBytes + 0x110) << 28) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x114) & 0x3fu) << 22) |
                                 ((*reinterpret_cast<uint32_t*>(selfBytes + 0x118) & 0x3fu) << 16) |
                                 static_cast<uint32_t>(*reinterpret_cast<uint16_t*>(selfBytes + 0x11c));
            struct PacketCommitDesc {
                uint32_t key;
                uint32_t pad;
                void* pPacket;
                uint8_t flag0;
                uint8_t flag1;
                uint8_t padTail[6];
            } desc = {};
            desc.key = packedKey;
            desc.pPacket = pPacket;
            uint8_t f1 = selfBytes[0x403];
            desc.flag0 = (f1 != 0) ? 0 : ((selfBytes[0x402] != 0) ? 1 : 0);
            desc.flag1 = f1;
            sub_2289ca0(*reinterpret_cast<void**>(selfBytes + 0x450), &desc);
            selfBytes[0x401] = 0;
        }
        pPayload = pPacket + pPacket[1] + 4;
        *reinterpret_cast<uint64_t*>(pPayload + 0x00) = GX_VMA(0x2290c10ULL);
        *reinterpret_cast<uint8_t**>(pPayload + 0x08) = pArenaBlock;
        *reinterpret_cast<uint64_t*>(pPayload + 0x10) = 0;
    }
}

} // extern "C"
