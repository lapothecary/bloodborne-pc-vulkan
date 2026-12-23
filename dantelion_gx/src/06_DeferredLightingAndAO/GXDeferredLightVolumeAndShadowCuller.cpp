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
__attribute__((visibility("hidden"))) constinit uint64_t g_csm_shadow_vtbl[12][gx_csm::kImmediateVisitorVtblSlots] = {};
__attribute__((visibility("hidden"))) constinit uint32_t g_csm_shadow_vtbl_state = 0u;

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
                // Transform, AABB, or visibility changed -> switch to MOVING (60f dynamic cooldown).
                uint64_t expected = matchVal;
                const uint64_t nextVal = packRigidTrackerEntry(matHash28, nodeTag20, f14, 2ULL);
                if (__atomic_compare_exchange_n(&g_csm_rigid_tracker[matchIdx], &expected, nextVal,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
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
static inline CsmNodeClass classifyCsmCasterNode(const void* pNode, uint32_t curFrame,
                                                 uint8_t* outRejReason = nullptr) noexcept {
    if (!isSaneGuestPtr(pNode)) {
        if (outRejReason) *outRejReason = 1u;
        return {false, false, 0ULL};
    }
    uint64_t mapLo = 0ULL, mapHi = 0ULL, objLo = 0ULL, objHi = 0ULL;
    if (!resolveStaticCategoryMasks(mapLo, mapHi, objLo, objHi)) {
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
            const uint64_t meta = (static_cast<uint64_t>(mb[gx_csm::kModelInsFlags458Offset])) |
                                  (static_cast<uint64_t>(mb[gx_csm::kModelInsVisibleOffset]) << 8) |
                                  (static_cast<uint64_t>(matCount) << 16) |
                                  (static_cast<uint64_t>(rootSlot) << 32);
            matHash ^= mixPtr64(reinterpret_cast<uintptr_t>(pModel)) ^ mix64(meta);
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

    if constexpr (FilterMode == gx_csm::kCsmFilterStaticOnly) {
        if (!cls.inStaticSet) {
            return;
        }
        acc.staticXor ^= cls.sigHash;
        acc.staticCount += 1ULL;
    } else if constexpr (FilterMode == gx_csm::kCsmFilterDynamicOnly) {
        if (cls.inStaticSet) {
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

static void initCsmShadowVtablesOnce() noexcept {
    if (__atomic_load_n(&g_csm_shadow_vtbl_state, __ATOMIC_ACQUIRE) == 2u) {
        return;
    }
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&g_csm_shadow_vtbl_state, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const auto* srcVtbl =
            reinterpret_cast<const uint64_t*>(GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
        for (uint32_t s = 0u; s < 12u; ++s) {
            std::memcpy(g_csm_shadow_vtbl[s], srcVtbl,
                        gx_csm::kImmediateVisitorVtblSlots * sizeof(uint64_t));
        }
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
    if (pVisitor == nullptr || filterMode == gx_csm::kCsmFilterFull) {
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

static inline const uint8_t* resolveLocalShadowFaceEntry(uint32_t passId) noexcept {
    if (passId < 5u || passId > 0x34u) {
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
    const size_t byteOff = static_cast<size_t>(passId - 5u) * 0x680ULL;
    const uint8_t* entry = entriesBegin + byteOff;
    if (entry + 0x680ULL > entriesEnd) {
        return nullptr;
    }
    return entry;
}

static inline bool isLocalShadowBit0Pass(const uint8_t* visBytes, uint64_t visMask,
                                         float outLightPos[3], float& outCullScaleSq) noexcept {
    outCullScaleSq = 0.0f;
    if ((visMask & 0x3ULL) == 0ULL || visBytes == nullptr) {
        return false;
    }
    const uint8_t* passCtx = *reinterpret_cast<const uint8_t* const*>(visBytes + 0x80);
    if (passCtx == nullptr) {
        return false;
    }
    const uint32_t passId = *reinterpret_cast<const uint32_t*>(passCtx + 0x114);
    if (passId < 5u || passId > 0x34u) {
        return false;
    }
    // Sealed from sub_22b5b10 (0x22b5b52..0x22b5b6e): passCtx+0x3f8 holds the MAIN camera;
    // the actual per-face local shadow camera (0x680 B) is at pLightQueue+0x168 + (passId-5)*0x680.
    const uint8_t* pFaceCam = resolveLocalShadowFaceEntry(passId);
    if (pFaceCam != nullptr) {
        const uint32_t vpW = *reinterpret_cast<const uint32_t*>(pFaceCam + 0x5c);
        const uint32_t vpH = *reinterpret_cast<const uint32_t*>(pFaceCam + 0x60);
        if (vpW >= 64u && vpW <= 2048u && vpW == vpH) {
            outLightPos[0] = *reinterpret_cast<const float*>(pFaceCam + 0x30);
            outLightPos[1] = *reinterpret_cast<const float*>(pFaceCam + 0x34);
            outLightPos[2] = *reinterpret_cast<const float*>(pFaceCam + 0x38);
            const float halfW = static_cast<float>(vpW) * 0.5f;
            outCullScaleSq = halfW * halfW;
        }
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
    float localLightPos[3] = {0.0f, 0.0f, 0.0f};
    float localCullScaleSq = 0.0f;
    const bool filterLocalBit0 = isLocalShadowBit0Pass(visitor, visMask, localLightPos, localCullScaleSq);
    for (uint32_t i = rangeStart; i < stop; ++i) {
        uint8_t** pEntry = *reinterpret_cast<uint8_t***>(leafBegin + i);
        uint8_t* entity = *pEntry;
        const uint64_t m = *reinterpret_cast<const uint64_t*>(entity + 0x20) & visMask;
        if (static_cast<uint32_t>(m) != 0u && static_cast<uint32_t>(m >> 32) != 0u) {
            if (filterLocalBit0 && !isLocalShadowSolidCasterEntity(entity, localLightPos, localCullScaleSq)) {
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
    uint32_t csmFilterMode;
    uint32_t csmCascadeIdx;
    uint32_t curFrame;
    uint32_t workerSlot;
    bool     occEnabled;
    bool     disableFrustum;
    bool     disableDrawEmit;
    bool     filterLocalBit0;
    float    localLightPos[3];
    float    localCullScaleSq;
    bool     xrayOn;
    GxAdhocOptCounters::XRayRecordFn xrayFn;
    uint64_t cycEmitTotal;
    uintptr_t imgBase;
    LocalShadowCollectBuf* localCollect;
};

static inline void visitImmediateEntityFast(FastBvhTraverseCtx& tc, uint8_t* entity,
                                            bool insideFrustum) noexcept {
    if (tc.filterLocalBit0 &&
        !isLocalShadowSolidCasterEntity(entity, tc.localLightPos, tc.localCullScaleSq)) {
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

    if (tc.csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
        tc.csmFilterMode <= gx_csm::kCsmFilterDynamicOverlay &&
        tc.csmCascadeIdx < 4u) {
        const CsmNodeClass cls = classifyCsmCasterNode(entity, tc.curFrame);
        CsmVisitAccum& acc = g_csm_worker_accum[tc.workerSlot];
        if (tc.csmFilterMode == gx_csm::kCsmFilterStaticOnly) {
            if (!cls.inStaticSet) {
                return;
            }
            acc.staticXor ^= cls.sigHash;
            acc.staticCount += 1ULL;
        } else if (tc.csmFilterMode == gx_csm::kCsmFilterDynamicOnly) {
            if (cls.inStaticSet) {
                acc.staticXor ^= cls.sigHash;
                acc.staticCount += 1ULL;
            }
            if (cls.skipDraw) {
                acc.skipCount += 1ULL;
                return;
            }
            acc.dynCount += 1ULL;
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
    if (tc.xrayOn) [[unlikely]] {
        const uint64_t te0 = gx_adhoc_opt::ReadTsc();
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(emitFn)(entity, tc.passCtx);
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
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(emitFn)(entity, tc.passCtx);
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
        } else {
            const int32_t savedInside = *reinterpret_cast<const int32_t*>(tc.visBytes + 0x24);
            *reinterpret_cast<int32_t*>(tc.visBytes + 0x24) = nodeInside ? 1 : 0;
            auto* chVtbl = *reinterpret_cast<void** const*>(ch);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(ch, tc.visBytes);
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
    tc.csmFilterMode = csmFilterMode;
    tc.csmCascadeIdx = csmCascadeIdx;
    tc.curFrame = (csmFilterMode != gx_csm::kCsmFilterFull)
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
    tc.filterLocalBit0 =
        isLocalShadowBit0Pass(visBytes, tc.visMask, tc.localLightPos, tc.localCullScaleSq);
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
         csmFilterMode <= gx_csm::kCsmFilterDynamicOverlay &&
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
    }
}

static void executeBvhBatchWithCsmFilter(const DeferredListenerJob* job, void* pVisitor,
                                         bool xrayOn, GxAdhocOptCounters::XRayRecordFn xrayFn) {
    const uint32_t csmFilterMode = job->csmFilterMode;
    const uint32_t csmCascadeIdx = job->csmCascadeIdx;
    const bool filterBvh =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterDynamicOverlay &&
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
                } else {
                    auto* stVtbl = *reinterpret_cast<void** const*>(st);
                    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(stVtbl[0x30 / 8])(st, pVisitor);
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
    visBytes[0x13] = 0u;
    void** base = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerBeginOffset);
    void** endPtr = *reinterpret_cast<void***>(lisBytes + gx_csm::kFlatListenerEndOffset);
    const uint32_t curCount = (endPtr > base) ? static_cast<uint32_t>(endPtr - base) : 0u;
    const uint32_t stop = (job->rangeEnd < curCount) ? job->rangeEnd : curCount;
    float localLightPos[3] = {0.0f, 0.0f, 0.0f};
    float localCullScaleSq = 0.0f;
    const bool filterLocalBit0 =
        isLocalShadowBit0Pass(visBytes, visMask, localLightPos, localCullScaleSq);
    for (uint32_t i = job->rangeStart; i < stop; ++i) {
        uint8_t* ent = static_cast<uint8_t*>(base[i]);
        const uint64_t m = *reinterpret_cast<const uint64_t*>(ent + 0x20) & visMask;
        if (static_cast<uint32_t>(m) != 0u && static_cast<uint32_t>(m >> 32) != 0u) {
            if (filterLocalBit0 &&
                !isLocalShadowSolidCasterEntity(ent, localLightPos, localCullScaleSq)) {
                continue;
            }
            auto* eVtbl = *reinterpret_cast<void** const*>(ent);
            reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(eVtbl[0x18 / 8])(ent, pVisitor);
        }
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
                    auto* chVtbl = *reinterpret_cast<void** const*>(pChildTree);
                    reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*)>(chVtbl[0x30 / 8])(
                        pChildTree, visBytes);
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

constexpr uint32_t kMaxLocalShadowSlots = 96u;
constexpr uint32_t kMaxLocalRecentCams  = 128u;
constexpr uint32_t kMaxLocalBuildsPerFrame = 18u;

__attribute__((visibility("hidden"))) constinit uint32_t g_local_static_lock = 0u;
__attribute__((visibility("hidden"))) constinit LocalShadowStaticSlot g_local_static_slots[kMaxLocalShadowSlots] = {};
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
                                        uint32_t beforeCount, uint32_t passId,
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
        const uint32_t hPass = (h.packedWord >> 22) & 0x3fu;
        if (hPass != passId) {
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
                                           uint8_t* passCtx, uint32_t passId) noexcept {
    if (!gx_direct_vk::LocalShadowStaticCacheAllowed() || visBytes == nullptr ||
        passCtx == nullptr ||
        *reinterpret_cast<const uintptr_t*>(visBytes) !=
            GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor) ||
        visBytes[0x12] != 0u) {
        return false;
    }
    // Sealed from sub_22b5b10 (0x22b5b52..0x22b5b6e, 0x22b637c):
    //   - lightEntry = *(pLightQueue + 0x168) + (passId - 5) * 0x680
    //   - lightEntry+0x00..0x84 = face GXCsmCameraParams (camToWorld, fovY=pi/2, nearZ, farZ, vpW, vpH)
    //   - lightEntry+0x378 != 6 -> sub_2266b40 (emits ClearColor+ClearDepth with bFlag1=0 at subPass=0, phase=3)
    const uint8_t* pCam = resolveLocalShadowFaceEntry(passId);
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
                if (tc.filterLocalBit0 &&
                    !isLocalShadowSolidCasterEntity(ent, tc.localLightPos, tc.localCullScaleSq)) {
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

    const uint64_t camHash = computeLocalFaceCamHash(pCam, tc.visMask, vpW);
    const uint64_t staticSig = collect.staticXor ^ mix64(static_cast<uint64_t>(collect.staticCount));
    const uint32_t gpuEpoch = gx_direct_vk::LocalShadowStaticEpoch();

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

    enum class Decision : uint32_t { Hit, Build, Normal };
    Decision decision = Decision::Normal;
    uint32_t chosenSlot = 0u;

    lockLocalStatic();
    if (g_local_static_last_epoch != gpuEpoch) {
        g_local_static_last_epoch = gpuEpoch;
        for (auto& s : g_local_static_slots) {
            s = {};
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

    if (collect.staticCount == 0u) {
        // Empty static face: skip caching (normal clear is faster & saves backing slots).
        if (matchSlot >= 0) {
            g_local_static_slots[matchSlot].hasGpuBackup = false;
            g_local_static_slots[matchSlot].allocated = false;
        }
        decision = Decision::Normal;
    } else if (matchSlot >= 0) {
        auto& s = g_local_static_slots[matchSlot];
        s.lastUsedFrame = localFrame;
        chosenSlot = static_cast<uint32_t>(matchSlot);
        if (s.hasGpuBackup && s.dim == vpW && s.cachedStaticSig == staticSig) {
            decision = Decision::Hit;
        } else {
            // Static signature changed (e.g. broken urn/bottle or promoted Obj): rebuild immediately (0-frame lag).
            s.hasGpuBackup = false;
            s.dim = vpW;
            decision = Decision::Build;
            ++g_local_builds_count;
        }
    } else {
        // Check recent stationary camera ring so moving lights (sprinting Torch) never waste backing slots.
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
    if (decision == Decision::Hit) {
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

    if (decision == Decision::Hit) {
        const uint32_t loadFlags = (collect.dynCount > 0u) ? 1u : 0u;
        emitLocalShadowStaticPacket(passCtx, 0u, 2u,
                                    gx_direct_vk::LocalShadowStaticAction::LoadStatic,
                                    chosenSlot, vpW, loadFlags, camHash);
        bool hitAborted = false;
        uint64_t localSp0 = 0ULL;
        for (uint32_t i = 0u; i < collect.dynCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passId,
                                 1u, 0x3eu, hitAborted, localSp0);
        }
        if (void* pDynInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            bb_gx_flush_instancing_sync(pDynInst, passCtx, 1u, 0x3eu);
            destroyAndFreeInstancingManager(pDynInst);
            *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
        }
        if (localSp0 != 0ULL) {
            lockLocalStatic();
            g_local_static_stats.sp0Remapped += localSp0;
            unlockLocalStatic();
        }
        return true;
    }

    if (decision == Decision::Build) {
        bool splitAborted = false;
        uint64_t localSp0 = 0ULL;
        emitLocalShadowStaticPacket(passCtx, 0u, 2u,
                                    gx_direct_vk::LocalShadowStaticAction::BeginBuild,
                                    chosenSlot, vpW, 0u, camHash);

        // Phase 1: Static casters in subPass [1..0x1e]
        for (uint32_t i = 0u; i < collect.staticCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.staticEnts[i], collect.staticFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passId,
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
        if (!splitAborted) {
            emitLocalShadowStaticPacket(passCtx, 0x1fu, 0u,
                                        gx_direct_vk::LocalShadowStaticAction::SaveStatic,
                                        chosenSlot, vpW, 0u, camHash);
        }

        // Phase 3: Dynamic casters in subPass [0x20..0x3d]
        for (uint32_t i = 0u; i < collect.dynCount; ++i) {
            flushCmdQueueIfNearlyFull(pCmdQueue);
            void* beforeBuf = *reinterpret_cast<void**>(pCmdQueue + 0x70);
            const uint32_t beforeCnt = *reinterpret_cast<const uint32_t*>(pCmdQueue + 0x7c);
            emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
            remapCmdQueueSubPass(pCmdQueue, beforeBuf, beforeCnt, passId,
                                 0x20u, 0x3du, splitAborted, localSp0);
        }
        if (void* pDynInst = *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset)) {
            if (!bb_gx_flush_instancing_sync(pDynInst, passCtx, 0x20u, 0x3du)) {
                splitAborted = true;
            }
            destroyAndFreeInstancingManager(pDynInst);
            *reinterpret_cast<void**>(passCtx + gx_csm::kPassCtxInstMgrOffset) = nullptr;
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
        unlockLocalStatic();
        return true;
    }

    // Normal full pass (moving light, brand-new face, or empty static face)
    for (uint32_t i = 0u; i < collect.staticCount; ++i) {
        emitEntity(collect.staticEnts[i], collect.staticFlags[i]);
    }
    for (uint32_t i = 0u; i < collect.dynCount; ++i) {
        emitEntity(collect.dynEnts[i], collect.dynFlags[i]);
    }
    return true;
}

static void invokeBvhListenerWithCsmFilter(void* pListener, void* pVisitor,
                                           uint32_t csmFilterMode, uint32_t csmCascadeIdx) {
    const bool filterBvh =
        (csmFilterMode >= gx_csm::kCsmFilterStaticOnly &&
         csmFilterMode <= gx_csm::kCsmFilterDynamicOverlay &&
         csmCascadeIdx < 4u &&
         pListener != nullptr && pVisitor != nullptr &&
         *reinterpret_cast<const uintptr_t*>(pListener) == GX_VMA(gx_csm::kVmaVtblSceneBvhListener));
    const uintptr_t origVtbl = pVisitor ? *reinterpret_cast<const uintptr_t*>(pVisitor) : 0ULL;
    const bool hookImmediate =
        filterBvh && (origVtbl == GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor));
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
    }

    void* lisVtbl = *reinterpret_cast<void**>(pListener);
    (*reinterpret_cast<void (GX_SYSV_ABI **)(void*, void*)>(static_cast<uint8_t*>(lisVtbl) + 0x10))(pListener, pVisitor);

    if (hookImmediate) {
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
            commitCsmStaticSignature(csmFilterMode, csmCascadeIdx, sx, sc, sk, dc);
        }
    } else if (filterBvh && origVtbl == GX_VMA(gx_csm::kVmaVtblJobListSceneVisitor)) {
        filterCsmVisitorJobList(pVisitor, csmFilterMode, csmCascadeIdx);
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
    if (filterMode == gx_csm::kCsmFilterStaticOnly && cascadeIdx < 4u) {
        __atomic_store_n(&g_csm_built_static_sig[cascadeIdx], 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_csm_static_hash_mismatch[cascadeIdx], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_csm_scene_filter.filterMode, filterMode, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_scene_filter.cascadeIdx, cascadeIdx, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_scene_filter.activePassCtx, pPassCtx, __ATOMIC_RELEASE);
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

__attribute__((visibility("hidden"))) void bb_gx_advance_csm_static_frame() noexcept {
    if (__atomic_exchange_n(&g_csm_frame_advanced_by_main, 0u, __ATOMIC_ACQ_REL) == 0u) {
        __atomic_fetch_add(&g_csm_static_frame, 1u, __ATOMIC_RELAXED);
    }
}

__attribute__((visibility("hidden"))) void bb_gx_tick_local_shadow_frame() noexcept {
    __atomic_fetch_add(&g_local_shadow_frame, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_csm_static_frame, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_csm_frame_advanced_by_main, 1u, __ATOMIC_RELEASE);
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
        invokeBvhListenerWithCsmFilter(pTarget08, pArg10, csmFilterMode, csmCascadeIdx);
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
    uint32_t csmFilterMode = gx_csm::kCsmFilterFull;
    uint32_t csmCascadeIdx = 0u;
    const void* activePassCtx = __atomic_load_n(&g_csm_scene_filter.activePassCtx, __ATOMIC_ACQUIRE);
    if (activePassCtx != nullptr && pContext != nullptr) {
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

    uint8_t* visitorPassCtx = pContext
        ? *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(pContext) + 0x80)
        : nullptr;
    const uint32_t passId = visitorPassCtx
        ? *reinterpret_cast<const uint32_t*>(visitorPassCtx + 0x114)
        : 0u;
    const bool isLocalShadowPass = (passId >= 5u && passId <= 0x34u);

    uint8_t* selfBytes = static_cast<uint8_t*>(pSelf);
    if (isLocalShadowPass &&
        tryExecuteLocalShadowSplitPass(selfBytes, static_cast<uint8_t*>(pContext),
                                       visitorPassCtx, passId)) {
        return;
    }
    void** pCur = *reinterpret_cast<void***>(selfBytes + 0x18);
    void** pEnd = *reinterpret_cast<void***>(selfBytes + 0x20);
    while (pCur != pEnd) {
        void* pListener = *pCur;
        const uintptr_t lisVtbl = pListener ? *reinterpret_cast<const uintptr_t*>(pListener) : 0ULL;
        const bool isBvhListener = (lisVtbl == GX_VMA(gx_csm::kVmaVtblSceneBvhListener));
        const bool isFlatListener = (lisVtbl == GX_VMA(gx_csm::kVmaVtblFlatListener));
        // StaticOnly pass builds the immutable MapPiece static CSM quadrant: skip dynamic flat
        // lists (Listener2) and SFX listeners completely.
        if (csmFilterMode == gx_csm::kCsmFilterStaticOnly && !isBvhListener) {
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
                const uint32_t maxJobs = (csmFilterMode == gx_csm::kCsmFilterFull) ? kMaxBvhSplitJobs : 8u;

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
                    } else if (count >= 24u || (isLocalShadowPass && (visMask & 0x3ULL) != 0ULL)) {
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
            if (isLocalShadowPass && pContext != nullptr &&
                *reinterpret_cast<const uintptr_t*>(pContext) ==
                    GX_VMA(gx_csm::kVmaVtblImmediateSceneVisitor)) {
                auto* visBytes = static_cast<uint8_t*>(pContext);
                const uint64_t visMask = *reinterpret_cast<const uint64_t*>(visBytes + 0x08);
                if ((visMask & 0x3ULL) != 0ULL) {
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
