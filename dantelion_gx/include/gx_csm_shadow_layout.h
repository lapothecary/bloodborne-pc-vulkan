#pragma once

#include <cstddef>
#include <cstdint>

namespace gx_csm {

// ============================================================================
// Sealed C++20 Layouts for FromSoftware Dantelion GX 4-Cascade Directional CSM
// Extracted from PS4 Bloodborne eboot.bin (CUSA03173 v1.09):
//   - sub_0eac210 (VMA 0x0eac210): CsmManager::ConfigureFromShadowParams
//   - sub_0eac540 (VMA 0x0eac540): CsmManager::SliceCameraForCascade
//   - sub_0eac680 (VMA 0x0eac680): CsmManager::RecordCascadeRenderPass
//   - sub_0eaca30 (VMA 0x0eaca30): CsmManager::BindForScreenSpaceShadowEval
//   - sub_0eacb30 (VMA 0x0eacb30): CsmManager::ExecuteQueueCommand (ops 0..5)
//   - sub_0eb0d90 (VMA 0x0eb0d90): CsmCascadeProjector::PrepareMatricesAndClear
//   - sub_0eb2840 (VMA 0x0eb2840): CsmCascadeProjector::BuildBiasedShadowMatrix
//   - sub_0eb2d70 (VMA 0x0eb2d70): CsmCascadeProjector::ExportCascadeEvalData
//   - sub_22f0600 (VMA 0x22f0600): SceneConstantBuffer::ComposeInvViewProjWithCsm
// ============================================================================

/// Camera parameter block passed to `sub_229cb70`, `sub_eac540`, and `sub_2291c30` (0x84 bytes).
struct alignas(16) GXCsmCameraParams {
    float    camToWorld[4][4]; // +0x00..0x3f: Row0=Right, Row1=Up, Row2=Forward, Row3=EyeWorldPos
    float    upOrTarget[4];    // +0x40..0x4f
    float    fovY;             // +0x50
    float    nearZ;            // +0x54 (overwritten per cascade by sub_eac540)
    float    farZ;             // +0x58 (overwritten per cascade by sub_eac540)
    uint32_t viewportWidth;    // +0x5c
    uint32_t viewportHeight;   // +0x60
    float    aspectOverride;   // +0x64
    uint32_t pad68;            // +0x68
    float    orthoScale;       // +0x6c
    uint8_t  extra70[0x10];    // +0x70..0x7f
    uint32_t flags80;          // +0x80
    uint8_t  pad84[0x0c];      // +0x84..0x8f (stack alignment pad)
};
static_assert(offsetof(GXCsmCameraParams, camToWorld) == 0x00);
static_assert(offsetof(GXCsmCameraParams, fovY) == 0x50);
static_assert(offsetof(GXCsmCameraParams, nearZ) == 0x54);
static_assert(offsetof(GXCsmCameraParams, farZ) == 0x58);
static_assert(offsetof(GXCsmCameraParams, viewportWidth) == 0x5c);
static_assert(offsetof(GXCsmCameraParams, flags80) == 0x80);

/// Per-cascade projector / shadow-map state (`[pCsmMgr + 0x130 + cascadeIdx * 8]`, VMA 0xeb0d90).
struct GXCsmCascadeProjector {
    void*    vtbl;              // +0x00
    uint32_t projectionMode;    // +0x08 (0 = fixed box sub_eb1030, non-zero = frustum-fit sub_eb1ef0)
    uint32_t flags0c;           // +0x0c
    uint8_t  cfgBytes10[0x0c];  // +0x10..0x1b
    float    normalOffsetScale; // +0x1c (multiplies -lightDir in sub_eb2840)
    float    depthBiasOffset;   // +0x20 (added to clip Z in sub_eb2840)
    uint32_t pad24;             // +0x24
    float    orthoHalfExtent;   // +0x28
    float    frustumFitParam;   // +0x2c
    float    shadowStrength;    // +0x30
    uint8_t  cfgBytes34[0x05];  // +0x34..0x38
    uint8_t  stabilizeSnap;     // +0x39 (texel stabilization flag passed as r9d to sub_eb1ef0)
    uint8_t  pad3a[0x02];       // +0x3a..0x3b
    float    filterParam0;      // +0x3c
    float    filterParam1;      // +0x40
    float    filterParam2;      // +0x44
    float    pcfFilterRadius;   // +0x48
    uint8_t  cfgBytes4c[0x08];  // +0x4c..0x53
    uint32_t shadowColorRgba8;  // +0x54
    uint8_t  pad58[0x08];       // +0x58..0x5f
    float    lightView[4][4];   // +0x60..0x9f (World -> Light View, written in sub_eb0d90)
    float    lightProj[4][4];   // +0xa0..0xdf (Light View -> Light Clip, written in sub_eb0d90)
    float    lightDir[4];       // +0xe0..0xef
    uint32_t atlasWidth;        // +0xf0 (4096)
    uint32_t atlasHeight;       // +0xf4 (4096)
    float    scaleF8;           // +0xf8
    uint32_t padFc;             // +0xfc
    void*    pDepthTexture;     // +0x100 (GXDepthStencilResource*, 0x219f700 -> DSV)
    uint8_t  unk108[0x10];      // +0x108..0x117
    uint8_t  clearFullAtlas;    // +0x118 (set to `cascadeIdx == 0` at 0xeacbe5)
    uint8_t  resolutionShift;   // +0x119 (1 for 2x2 quadrant -> 4096 >> 1 = 2048)
    uint8_t  pad11a[0x06];      // +0x11a..0x11f
};
static_assert(offsetof(GXCsmCascadeProjector, projectionMode) == 0x08);
static_assert(offsetof(GXCsmCascadeProjector, normalOffsetScale) == 0x1c);
static_assert(offsetof(GXCsmCascadeProjector, shadowColorRgba8) == 0x54);
static_assert(offsetof(GXCsmCascadeProjector, lightView) == 0x60);
static_assert(offsetof(GXCsmCascadeProjector, lightProj) == 0xa0);
static_assert(offsetof(GXCsmCascadeProjector, lightDir) == 0xe0);
static_assert(offsetof(GXCsmCascadeProjector, atlasWidth) == 0xf0);
static_assert(offsetof(GXCsmCascadeProjector, pDepthTexture) == 0x100);
static_assert(offsetof(GXCsmCascadeProjector, clearFullAtlas) == 0x118);
static_assert(offsetof(GXCsmCascadeProjector, resolutionShift) == 0x119);

/// Per-cascade configuration entry inside `GXCsmManagerLayout` (`0x50` bytes each at `+0x550`).
struct GXCsmCascadeConfig {
    uint8_t  bytes[0x24];       // +0x00..0x23
    float    cullRadius;        // +0x24 (+0x574 in CsmManager)
    uint32_t pad28;             // +0x28
    float    slopeScaleDepthBias; // +0x2c (+0x57c in CsmManager)
    uint8_t  casterMaskFlag;    // +0x30 (+0x580 in CsmManager)
    uint8_t  rest[0x1b];        // +0x31..0x4b
    uint32_t shadowColorRgba8;  // +0x4c (+0x59c in CsmManager)
};
static_assert(sizeof(GXCsmCascadeConfig) == 0x50);
static_assert(offsetof(GXCsmCascadeConfig, cullRadius) == 0x24);
static_assert(offsetof(GXCsmCascadeConfig, slopeScaleDepthBias) == 0x2c);
static_assert(offsetof(GXCsmCascadeConfig, casterMaskFlag) == 0x30);
static_assert(offsetof(GXCsmCascadeConfig, shadowColorRgba8) == 0x4c);

/// Embedded 4-Cascade CSM Manager at `viewBytes + 0x1320` (`0x868` bytes, VMA 0xeac210..0xeacb30).
/// Note: `worldToAtlasMatrices[0..3]` at `+0x750..+0x84f` are pure WORLD-SPACE -> 2x2 Atlas UV+Z
/// matrices; `sub_22f0600` (VMA 0x22f1450) multiplies them by the current frame's `InvCameraViewProj`
/// every frame, so retaining `worldToAtlasMatrices[2..3]` across frames produces zero camera-rotation
/// shadow swimming.
struct GXCsmManagerLayout {
    uint8_t                baseHeader[0x130];          // +0x000..0x12f
    GXCsmCascadeProjector* projectors[4];              // +0x130..0x14f
    alignas(16) uint8_t    cullVolumes[4][0x100];      // +0x150..0x54f
    GXCsmCascadeConfig     cascadeConfigs[4];          // +0x550..0x68f
    void*                  pCsmParamCBuffer;           // +0x690
    void*                  cascadeRasterizerStates[4]; // +0x698..0x6b7
    uint8_t                unk6b8[0x08];               // +0x6b8..0x6bf
    float                  cachedLightDir[4];          // +0x6c0..0x6cf
    float                  splitNear;                  // +0x6d0
    float                  splitFarOffset;             // +0x6d4
    float                  fadeDistance;               // +0x6d8
    float                  split0;                     // +0x6dc (Cascade 0 -> 1 split Z)
    float                  split1;                     // +0x6e0 (Cascade 1 -> 2 split Z)
    float                  split2;                     // +0x6e4 (Cascade 2 -> 3 split Z)
    uint8_t                pad6e8[0x08];               // +0x6e8..0x6ef
    float                  fadeAndTexelParams[4];      // +0x6f0..0x6ff
    float                  packedSplits[4];            // +0x700..0x70f (split0, split1, split2, 0)
    float                  shadowColorUnpacked[4];     // +0x710..0x71f
    float                  filterParamsA[4];           // +0x720..0x72f
    float                  invAtlasAndRadius[4];       // +0x730..0x73f
    float                  cascadeTransitionRatios[4]; // +0x740..0x74f
    float                  worldToAtlasMatrices[4][16];// +0x750..0x84f (World -> Quadrant UV+Z)
    void*                  pBoundDepthSrv;             // +0x850
    uint8_t                unk858[0x08];               // +0x858..0x85f
    uint32_t               atlasWidth;                 // +0x860 (default 4096)
    uint32_t               atlasHeight;                // +0x864 (default 4096)
};
static_assert(offsetof(GXCsmManagerLayout, projectors) == 0x130);
static_assert(offsetof(GXCsmManagerLayout, cullVolumes) == 0x150);
static_assert(offsetof(GXCsmManagerLayout, cascadeConfigs) == 0x550);
static_assert(offsetof(GXCsmManagerLayout, pCsmParamCBuffer) == 0x690);
static_assert(offsetof(GXCsmManagerLayout, cascadeRasterizerStates) == 0x698);
static_assert(offsetof(GXCsmManagerLayout, cachedLightDir) == 0x6c0);
static_assert(offsetof(GXCsmManagerLayout, splitNear) == 0x6d0);
static_assert(offsetof(GXCsmManagerLayout, split0) == 0x6dc);
static_assert(offsetof(GXCsmManagerLayout, split1) == 0x6e0);
static_assert(offsetof(GXCsmManagerLayout, split2) == 0x6e4);
static_assert(offsetof(GXCsmManagerLayout, fadeAndTexelParams) == 0x6f0);
static_assert(offsetof(GXCsmManagerLayout, packedSplits) == 0x700);
static_assert(offsetof(GXCsmManagerLayout, worldToAtlasMatrices) == 0x750);
static_assert(offsetof(GXCsmManagerLayout, pBoundDepthSrv) == 0x850);
static_assert(offsetof(GXCsmManagerLayout, atlasWidth) == 0x860);
static_assert(offsetof(GXCsmManagerLayout, atlasHeight) == 0x864);
static_assert(sizeof(GXCsmManagerLayout) == 0x870);

// ============================================================================
// Sealed Scene Graph & Draw-Category Layouts for Split Static/Dynamic CSM
// Extracted from PS4 Bloodborne eboot.bin (CUSA03173 v1.09):
//   - SprjFD4ModelDispEntity (vtable 0x053a0820):
//       +0x000: vtbl, +0x020: drawMask64, +0x040..0x05f: worldAabb (32 B),
//       +0x088: circular doubly-linked ModelIns list sentinel (entry+0x10 = ModelIns*),
//       +0x214: categoryMask[4] (16 B), +0x224: mapDrawGroup[8] (32 B)
//   - GXModelIns (vtable 0x053a2ac0, 0x540 B, sub_1d6e380 / Draw sub_1d6f9d0):
//       +0x458: flags458 (u8), +0x460: GXModelMatArray* (vtable 0x053a0eb0),
//       +0x468: extraMat*, +0x490: pCloth*, +0x498: pExtraDeform*,
//       +0x4ec: rootMatSlot (u32), +0x530: isVisible (u8)
//   - GXModelMatArray (vtable 0x053a0eb0, 0x68 B, sub_1d2d370):
//       +0x058: matrixCount (u32), +0x060: float* matrices (matrixCount * 48 B, 3x4)
//   - g_drawCategoryMasks_53bef20 (VMA 0x053bef20 -> 0x05588cc0):
//       +0x10: immutable MapPiece category mask (sub_158a900 / sub_1ca12e0 ONLY)
//       +0x20: Obj (static props like lampposts/statues/tombstones/fences + doors/breakables)
//       +0x30: Chr (Hunter, mobs, bosses, weapons, armor, cloth)
//   - g_stageRend_5540298 (VMA 0x05540298 -> [+0x10] -> +0x4e0):
//       32-byte active Map DrawGroup visibility mask (room/area transitions)
//   - SceneListener BVH (vtable 0x05360d20, StageRend +0x328) vs Flat (0x05360d80)
//   - SceneVisitor (sub_0ec5450):
//       +0x008: uint64_t drawMask64 (bit 0=GBuf, bit 1=CSM, bit 2=VSM)
//       +0x010: uint8_t  isOccEnabled (checked by vtbl[+0x30] = 0x2948890)
//       +0x080: void*    pPassCtx
//       +0x0b8: GXSceneDrawJobList*
//   - GXSceneDrawJobList (sub_0ec5970 / sub_2948990):
//       +0x010: void**    nodesBegin
//       +0x018: void**    nodesEnd
//       +0x038: uint32_t* visFlagsBegin
//       +0x040: uint32_t* visFlagsEnd
// ============================================================================
constexpr uint64_t kVmaVtblSprjModelDispEntity   = 0x053a0820ULL; // categoryMask at +0x214
constexpr uint64_t kVmaVtblMapClusterA           = 0x053a02f0ULL; // categoryMask at +0x70
constexpr uint64_t kVmaVtblMapClusterB           = 0x053a0940ULL; // categoryMask at +0x70
constexpr uint64_t kVmaVtblModelIns              = 0x053a2ac0ULL; // 0x540 B drawable in DispEntity+0x88 list
constexpr uint64_t kVmaVtblModelMatArray         = 0x053a0eb0ULL; // 0x68 B 3x4 matrix array at ModelIns+0x460
constexpr uint64_t kVmaVtblSceneBvhListener      = 0x05360d20ULL;
constexpr uint64_t kVmaVtblFlatListener          = 0x05360d80ULL; // +0x18..+0x20 entity ptrs, +0x38/+0x3c drawMask
constexpr uint64_t kVmaVtblBvhTreeA              = 0x05360de0ULL; // +0x30 = sub_227e230 (children +0x50..+0x58, leaves +0x28..+0x30)
constexpr uint64_t kVmaVtblBvhTreeB              = 0x05360e40ULL; // +0x30 = sub_2280ce0 (childTree +0x110, leaves +0x28..+0x30)
constexpr uint64_t kVmaVtblJobListSceneVisitor   = 0x052e9e60ULL; // 0xc0 B (sub_ec5450, [0x513ad1c] != 0)
constexpr uint64_t kVmaVtblImmediateSceneVisitor = 0x052e9f50ULL; // 0x90 B (sub_ec60e0, retail [0x513ad1c] == 0)
constexpr uint64_t kVmaFnImmediateVisitNode      = 0x00ec6380ULL; // vtbl 0x52e9f50[+0x58]
constexpr uint64_t kVmaFnImmediateSubClone       = 0x00ec6420ULL; // vtbl 0x52e9f50[+0x68]
constexpr uint64_t kVmaFnInstMgrMerge            = 0x0225a220ULL; // InstancingManager::MergeFrom(dst, src) (1,314 B)
constexpr uint64_t kVmaFnInstMgrInsertNode       = 0x0225c1d0ULL; // InstancingManager RB-tree insert existing 0x38 B node
constexpr uint64_t kVmaFnOcclusionTest           = 0x02283800ULL; // OcclusionProxy::IsVisible (27 B)
constexpr uint64_t kVmaDebugDisableFrustumCull   = 0x054b0874ULL; // byte checked in sub_0ec6380
constexpr uint64_t kVmaDebugDisableDrawEmit      = 0x054b0875ULL; // byte checked in sub_0ec6380
constexpr uint64_t kVmaPtrDrawCategoryMasks      = 0x053bef20ULL;
constexpr uint64_t kVmaPtrStageRendSingleton     = 0x05540298ULL;
constexpr uint64_t kVmaPtrGlobalHeap5540680      = 0x05540680ULL; // Heap freeing InstancingManager in sub_22d5480
constexpr uint64_t kVmaPtrGlobalHeap5540688      = 0x05540688ULL; // Heap freeing InstBucketVec in sub_2259df0

constexpr size_t kImmediateVisitorVtblSlots = 17u; // +0x00 .. +0x80 inclusive

// Sealed ImmediateSceneVisitor / SubPassCtx / InstancingManager offsets (0x0ec6320, 0x22d5480, 0x2259b80):
constexpr size_t kVisitorOwnedPassCtxOffset      = 0x88u; // Cloned subPassCtx* destroyed in 0x0ec6320
constexpr size_t kPassCtxParentRefOffset         = 0x840u; // Non-zero skips sub_225b3a0 flush in 0x22d557a
constexpr size_t kPassCtxInstMgrOffset           = 0x858u; // Private InstancingManager* flushed in 0x22d5584
constexpr size_t kInstMgrTreeSizeOffset          = 0x18u; // uint64_t RB-tree bucket count (0x2259bf0 / 0x225b3c4)

// Sealed BvhTreeA (0x5360de0) / BvhTreeB (0x5360e40) / FlatListener (0x5360d80) field offsets:
constexpr size_t kBvhListenerRootOffset         = 0x48u;
constexpr size_t kBvhListenerExtraOffset        = 0x50u;
constexpr size_t kBvhOccOffset                  = 0x18u;
constexpr size_t kBvhLeavesBeginOffset          = 0x28u;
constexpr size_t kBvhLeavesEndOffset            = 0x30u;
constexpr size_t kBvhChildrenBeginOffset        = 0x50u;
constexpr size_t kBvhChildrenEndOffset          = 0x58u;
constexpr size_t kBvhLeafAabbOffset             = 0x90u;
constexpr size_t kBvhSubtreeAabbOffset          = 0xb0u;
constexpr size_t kBvhLeafMaskOffset             = 0xe0u;
constexpr size_t kBvhSubtreeMaskOffset          = 0xe8u;
constexpr size_t kBvhHasChildrenOffset          = 0xf4u;
constexpr size_t kBvhTreeBChildTreeOffset       = 0x110u;
constexpr size_t kFlatListenerBeginOffset       = 0x18u;
constexpr size_t kFlatListenerEndOffset         = 0x20u;
constexpr size_t kFlatListenerDrawMaskOffset    = 0x38u;

constexpr size_t kModelDispDrawMaskOffset       = 0x20u;
constexpr size_t kModelDispAabbOffset           = 0x40u;
constexpr size_t kModelDispListHeadOffset       = 0x88u;
constexpr size_t kModelDispCategoryMaskOffset   = 0x214u;
constexpr size_t kMapClusterCategoryMaskOffset  = 0x70u;
constexpr size_t kMapClusterBWindHandleOffset   = 0x628u; // 0x01d24a17: != -1 -> calls sub_2313870 foliage wind
constexpr size_t kModelInsFlags458Offset        = 0x458u;
constexpr size_t kModelInsMatArrayOffset        = 0x460u;
constexpr size_t kModelInsExtraMatOffset        = 0x468u;
constexpr size_t kModelInsClothOffset           = 0x490u;
constexpr size_t kModelInsExtraDeformOffset     = 0x498u;
constexpr size_t kModelInsWindHandleOffset      = 0x4a0u; // 0x01d6fdc2: != -1 -> calls sub_2313870 foliage wind
constexpr size_t kModelInsRootMatSlotOffset     = 0x4ecu;
constexpr size_t kModelInsVisibleOffset         = 0x530u;
constexpr size_t kMatArrayCountOffset           = 0x58u;
constexpr size_t kMatArrayDataOffset            = 0x60u;
constexpr uint32_t kMaxStaticObjMatrices        = 64u;
constexpr size_t kDrawCategoryMapPieceOffset    = 0x10u;
constexpr size_t kDrawCategoryObjOffset         = 0x20u;
constexpr size_t kStageRendActiveDrawGroupOff   = 0x4e0u;

struct GXSceneDrawJobList {
    uint8_t   pad00[0x10];
    void**    nodesBegin;    // +0x10
    void**    nodesEnd;      // +0x18
    void**    nodesCap;      // +0x20
    uint8_t   pad28[0x10];
    uint32_t* visFlagsBegin; // +0x38
    uint32_t* visFlagsEnd;   // +0x40
    uint32_t* visFlagsCap;   // +0x48
};
static_assert(offsetof(GXSceneDrawJobList, nodesBegin) == 0x10);
static_assert(offsetof(GXSceneDrawJobList, nodesEnd) == 0x18);
static_assert(offsetof(GXSceneDrawJobList, visFlagsBegin) == 0x38);
static_assert(offsetof(GXSceneDrawJobList, visFlagsEnd) == 0x40);

enum CsmStaticFilterMode : uint32_t {
    kCsmFilterFull           = 0u,
    kCsmFilterStaticOnly     = 1u,
    kCsmFilterDynamicOnly    = 2u,
    kCsmFilterDynamicOverlay = 3u,
};

} // namespace gx_csm

extern "C" {
// Cross-TU hooks (Linux ELF + Windows COFF64 hidden visibility) pairing a CSM DepthRenderTarget
// (`dsvBase + 0x10`) with packed masks: bits 0..3 = clear_mask, bits 4..7 = restore_mask.
__attribute__((visibility("hidden"))) void bb_gx_set_csm_quadrant_clear(const void* depth_target, uint32_t packed_masks) noexcept;
__attribute__((visibility("hidden"))) uint32_t bb_gx_consume_csm_quadrant_clear(const void* depth_target) noexcept;
// Emits a zero-copy DirectVk dynamic-CSM redirect marker (bit 24 = begin, bit 25 = end).
__attribute__((visibility("hidden"))) void bb_gx_emit_csm_dyn_redirect(void* pRenderCtx, bool enable) noexcept;
// Scopes split Static/Dynamic jobList filtering in sub_2295500 / sub_22956b0 (zero TLS, passCtx-keyed).
__attribute__((visibility("hidden"))) void bb_gx_begin_csm_scene_filter(const void* pPassCtx, uint32_t filterMode, uint32_t cascadeIdx) noexcept;
__attribute__((visibility("hidden"))) void bb_gx_end_csm_scene_filter() noexcept;
// Returns true once if a DynamicOnly HIT frame observed a changed static MapPiece node set in BVH.
__attribute__((visibility("hidden"))) bool bb_gx_consume_csm_static_hash_mismatch(uint32_t cascadeIdx) noexcept;
// Accumulates & fetches telemetry counters for [CSM-Static] periodic logging.
__attribute__((visibility("hidden"))) void bb_gx_read_csm_static_filter_stats(uint64_t* outStaticSkipped, uint64_t* outDynKept, uint64_t* outStaticBuilt) noexcept;
// Non-destructive monotonic counter of static MapPiece nodes built in CSM StaticOnly passes.
__attribute__((visibility("hidden"))) uint64_t bb_gx_peek_csm_static_built_total() noexcept;
// Advances per-frame monotonic counter & resets rigid-Obj transform motion tracker on area/light change.
__attribute__((visibility("hidden"))) void bb_gx_advance_csm_static_frame() noexcept;
__attribute__((visibility("hidden"))) void bb_gx_reset_csm_static_tracker() noexcept;
// Step C (Split Static/Dynamic Local Shadow Cubemaps):
// Emits Op::LocalShadowStaticOp on the active render-thread GNM context.
__attribute__((visibility("hidden"))) void bb_gx_emit_local_shadow_static_op(void* pRenderCtx, uint64_t packedMeta, uint64_t camHash) noexcept;
// Synchronously flushes passCtx->InstancingManager into passCtx with optional subPass range remap.
__attribute__((visibility("hidden"))) bool bb_gx_flush_instancing_sync(void* pInstMgr, uint8_t* passCtx, uint32_t subPassMin, uint32_t subPassMax) noexcept;
// Per-frame tick called once from main scene view (passId == 0x3eu) so indoor rigid-Obj tracking advances even when CSM is inactive.
__attribute__((visibility("hidden"))) void bb_gx_tick_local_shadow_frame() noexcept;
}
