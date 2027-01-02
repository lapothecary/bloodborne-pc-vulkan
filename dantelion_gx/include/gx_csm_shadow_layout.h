#pragma once

#include <bit>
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
constexpr size_t kModelDispLodPtrOffset         = 0x208u; // *(u8**)(ent+0x208) -> i32 lodOffset (0x1d6f9d0)
constexpr size_t kModelDispVisFlagsOffset       = 0x210u; // (ent[0x210] & 7) == 7 -> visible (0x1d213c0)
constexpr size_t kModelDispCategoryMaskOffset   = 0x214u;
constexpr size_t kModelDispDrawGroupOffset      = 0x224u; // uint32_t mapDrawGroup[8] (32 B, 0x1d2143e)
constexpr size_t kMapClusterCategoryMaskOffset  = 0x70u;
constexpr size_t kMapClusterDrawGroupOffset     = 0x80u;  // uint32_t mapDrawGroup[8] (32 B, 0x1d24528)
constexpr size_t kMapClusterBModelHolderOffset  = 0xb8u;  // *(node+0xb8) -> +0x08 = GXModelMeshResource* (0x1d24688)
constexpr size_t kMapClusterBWindHandleOffset   = 0x628u; // 0x01d24a17: != -1 -> calls sub_2313870 foliage wind
constexpr size_t kMapClusterBMatPtrBaseOffset   = 0x6f8u; // *(node + ((node[0x830]>>4)&1)*24 + 0x6f8) = float[12] (0x1d246eb)
constexpr size_t kMapClusterBLodPtrOffset       = 0x770u; // *(const int32_t**)(node + 0x770) + *(int32_t*)0x5587d20 clamped [0,2] (0x1d24877)
constexpr size_t kMapClusterBFlagsOffset        = 0x830u; // bit0=visible, bit4=active matrix bank (0x1d244c0)
constexpr size_t kMapClusterAFlagsOffset        = 0x828u; // bit0=visible (0x1d1b184)
constexpr size_t kModelInsModelResOffset          = 0x50u;  // GXModelMeshResource* (0x1d6f9d0)
constexpr size_t kModelInsDispMaskPtrOffset       = 0x440u; // *(m+0x440) -> +0x170/+0x178 128-bit dispMask (0x1d700fd)
constexpr size_t kModelInsFlags458Offset          = 0x458u;
constexpr size_t kModelInsMatArrayOffset          = 0x460u;
constexpr size_t kModelInsExtraMatOffset          = 0x468u;
constexpr size_t kModelInsClothOffset             = 0x490u;
constexpr size_t kModelInsExtraDeformOffset       = 0x498u;
constexpr size_t kModelInsWindHandleOffset        = 0x4a0u; // 0x01d6fdc2: != -1 -> calls sub_2313870 foliage wind
constexpr size_t kModelInsCustomMatResolverOffset = 0x4b0u; // *(m+0x4b0) -> +0x91 != 0 custom materialResolver (0x1d6fd96)
constexpr size_t kModelInsRootMatSlotOffset       = 0x4ecu;
constexpr size_t kModelInsVisibleOffset           = 0x530u;
constexpr size_t kDispMaskLoOffset                = 0x170u; // uint64_t ModelDispMask lo (0x1d70109)
constexpr size_t kDispMaskHiOffset                = 0x178u; // uint64_t ModelDispMask hi (0x1d70110)
constexpr size_t kCustomMatResolverActiveOffset   = 0x91u;  // uint8_t != 0 -> overrides ovr via *(p4b0+0x30) (0x1d6fd9a)
constexpr size_t kCustomMatResolverOvrPtrOffset   = 0x30u;  // void* ovr passed to Material_BindTexturesOvr (0x1d6fda3)
constexpr size_t kMatArrayCountOffset           = 0x58u;
constexpr size_t kMatArrayDataOffset            = 0x60u;
constexpr uint32_t kMaxStaticObjMatrices        = 64u;
constexpr size_t kDrawCategoryMapPieceOffset    = 0x10u;
constexpr size_t kDrawCategoryObjOffset         = 0x20u;
constexpr size_t kStageRendMainCamCullVolOff    = 0x50u;  // Main GXCullVolume (0x1d41de5, fallback 0x5590c80)
constexpr size_t kStageRendActiveDrawGroupOff   = 0x4e0u;
constexpr size_t kStageRendGlobalLodBiasOff     = 0x530u; // int32_t copied into 0x5587d20 every frame (0x1d41da0)
constexpr size_t kCullVolCamWorldPosOffset      = 0x80u;  // vec4 world eye pos read by LodEntry::UpdateLod (0x1d42f0d)
constexpr size_t kCullVolLodDistScaleOffset     = 0x150u; // float lodScale = (tan(fovY/2)/tan(0.47996554)) / (min(h,1080)/720) (0x2291c30 / 0x1d42f9b)
constexpr uint64_t kVmaGlobalLodBiasInt32       = 0x05587d20ULL; // Added to *(i32*)(*(u8**)(ent+0x208))
constexpr uint64_t kVmaFallbackMainCamCullVol   = 0x05590c80ULL; // Fallback GXCullVolume when StageRend==null (0x1d41de9)

// Sealed Bloodborne `LodEntry` (`size = 0x90 B`, pointed to by DispEntity+0x208 / MapClusterB+0x770,
// ctor `0x1d42aa0`, update `0x1d42ef0`) and `LOD_BANK` row (`default_drawparam.parambnd.dcx`, 20 B):
constexpr size_t kLodEntryCurLodOffset          = 0x00u; // int32_t curLod in [0..2]
constexpr size_t kLodEntryParamIdOffset         = 0x04u; // int32_t lodParamId (-1 = none -> rawLod=0)
constexpr size_t kLodEntryParamPtrOffset        = 0x08u; // const LodBankRow*
constexpr size_t kLodEntryHalfExtentsOffset     = 0x10u; // float[4] OBB/AABB half-extents (0x1d217ec / 0x1d24816)
constexpr size_t kLodEntryAxisXOffset           = 0x20u; // float[4] unit axis X (identity (1,0,0,0) for DispEntity/MapClusterB)
constexpr size_t kLodEntryAxisYOffset           = 0x30u; // float[4] unit axis Y (identity (0,1,0,0))
constexpr size_t kLodEntryAxisZOffset           = 0x40u; // float[4] unit axis Z (identity (0,0,1,0))
constexpr size_t kLodEntryWorldCenterOffset     = 0x50u; // float[4] world box center (0x1d21843 / 0x1d2486d)
constexpr size_t kLodBankLv01BorderOffset       = 0x00u; // float lv01_BorderDist (0x1d42fa8)
constexpr size_t kLodBankLv01PlayOffset         = 0x04u; // float lv01_PlayDist   (0x1d42fac)
constexpr size_t kLodBankLv12BorderOffset       = 0x08u; // float lv12_BorderDist (0x1d42fb7)
constexpr size_t kLodBankLv12PlayOffset         = 0x0cu; // float lv12_PlayDist   (0x1d42fbc)

constexpr uint32_t kEntityLodFlagValid          = 1u << 8;  // LodEntry AABB/center populated (identity axes)
constexpr uint32_t kEntityLodFlagHasParam       = 1u << 9;  // Valid LodBankRow thresholds (0 -> rawLod=0)
constexpr uint32_t kEntityLodFlagHasMaxDist     = 1u << 10; // Finite max_draw_dist_sq (0 -> unbounded FLT_MAX)

// Sealed GXModelMeshResource / MeshEntry / IbEntry / VbEntry / GXRefCountedBufferResource offsets
// Extracted directly from decompiled sub_21cfb30 / sub_21d0640 / sub_21d1080 / sub_21cf3c0 / sub_e4efb0 / sub_e52950:
constexpr size_t kModelResBoneCountOffset       = 0x1cu;  // int32_t boneCount (sub_21d1080:2139)
constexpr size_t kModelResMeshCountOffset       = 0xa0u;  // int32_t meshEntryCount
constexpr size_t kModelResMeshTableOffset       = 0xa8u;  // uint8_t* meshTable (stride 0x48)
constexpr size_t kModelResLodBitmaskOffset      = 0xb4u;  // uint32_t lodBitmask (bits 0..2)
constexpr size_t kModelResSubAabbBeginOffset    = 0xd0u;  // float[6] per submesh (24 B stride)
constexpr size_t kModelResSubAabbEndOffset      = 0xd8u;
constexpr size_t kModelResIbTableOffset         = 0x138u; // uint8_t* ibTable (stride 0x20)
constexpr size_t kModelResVbTableOffset         = 0x170u; // uint8_t* vbTable (stride 0x90)
constexpr size_t kModelResLayoutCountOffset     = 0x190u; // uint32_t bufferLayoutCount (boot.bin sub_e4faa0)
constexpr size_t kModelResLayoutTableOffset     = 0x198u; // uint8_t* bufferLayoutTable (stride 0x18, sub_e4faa0)
constexpr size_t kModelResIsGlobalBoneOffset    = 0x200u; // uint8_t != 0 when FLVER hdr[0x68] & 0x04 (sub_21d1080:2138)
constexpr size_t kModelResMaxLodOffset          = 0x204u; // uint32_t maxLod
constexpr size_t kModelResMatTableOffset        = 0x220u; // void** matTable (`model + 0x210 + 0x10`)
constexpr size_t kModelResMatTableEndOffset     = 0x228u; // void** matTableEnd (`model + 0x210 + 0x18`)
constexpr size_t kModelResMatMaskOrOffset       = 0x248u; // uint32_t OR of resolvedMat+0x18
constexpr size_t kModelResLayer24FlagOffset     = 0x250u; // uint8_t special layer 0x24 (skipped in shadows)
constexpr size_t kModelResGpuReadyOffset        = 0x2ccu; // uint8_t 1 when GPU buffers uploaded
constexpr size_t kModelResTexOvrLod2Offset      = 0x378u; // void* ovr when (m[0x458]&2)!=0 && lod>=2 (0x1d6fc54)
constexpr size_t kModelResTexOvrLod01Offset     = 0x380u; // void* ovr when (m[0x458]&2)!=0 && lod<=1 (0x1d6fc4b)

constexpr size_t kMeshEntryStride               = 0x48u;
constexpr size_t kMeshEntryMatIndexOffset       = 0x00u;  // uint16_t matIndex
constexpr size_t kMeshEntryHasInvBindOffset     = 0x04u;  // uint8_t  != 0 -> multiplies bonePalette * invBindBase
constexpr size_t kMeshEntryFlagsOffset          = 0x10u;  // uint32_t entryFlags
constexpr size_t kMeshEntryLodMaskOffset        = 0x14u;  // uint16_t entryLodMask
constexpr size_t kMeshEntrySingleBoneIdxOffset  = 0x16u;  // uint16_t singleBoneIdx when paletteCount == 0
constexpr size_t kMeshEntryPaletteCountOffset   = 0x18u;  // uint16_t paletteCount (0 = single rigid bone)
constexpr size_t kMeshEntryNumIbsOffset         = 0x28u;  // uint16_t numIbs
constexpr size_t kMeshEntryNumVbsOffset         = 0x2au;  // uint16_t numVbs
constexpr size_t kMeshEntryIbIdxArrOffset       = 0x30u;  // const int32_t*
constexpr size_t kMeshEntryVbIdxArrOffset       = 0x38u;  // const int32_t*

constexpr size_t kIbEntryStride                 = 0x20u;
constexpr size_t kIbEntryFlagsOffset            = 0x00u;  // int32_t (bits 24..27 = LOD, sign bit = special)
constexpr size_t kIbEntryTopologyOffset         = 0x04u;  // uint32_t (4 = TriangleList, 5 = TriangleStrip)
constexpr size_t kIbEntryFormatOffset           = 0x08u;  // uint32_t (0x39 = R16_UINT, 0x2a = R32_UINT)
constexpr size_t kIbEntryCullModeOffset         = 0x0cu;  // uint32_t (0 = CullNone, 1 = CullFront, 2 = CullBack)
constexpr size_t kIbEntryIndexCountOffset       = 0x10u;  // uint32_t indexCount
constexpr size_t kIbEntrySubStartIdxOffset      = 0x14u;  // uint32_t subStartIndex
constexpr size_t kIbEntryWrapperPtrOffset       = 0x18u;  // uint8_t* ibBufferWrapper
constexpr size_t kIbWrapperBaseStartIdxOffset   = 0x08u;  // uint32_t baseStartIndex
constexpr size_t kIbWrapperGpuBufObjOffset      = 0x10u;  // GXRefCountedBufferResource*

constexpr size_t kVbEntryStride                 = 0x90u;
constexpr size_t kVbEntryLayoutIdxOffset        = 0x64u;  // uint32_t layoutIndex into model+0x198 (sub_e4faa0)
constexpr size_t kVbEntryVertexStrideOffset     = 0x68u;  // uint32_t vertex byte stride
constexpr size_t kVbEntryBaseVertexOffset       = 0x6cu;  // uint32_t baseVertex (vertOff)
constexpr size_t kVbEntryGpuBufObjOffset        = 0x70u;  // GXRefCountedBufferResource*
constexpr size_t kVbEntryByteOffsetOffset       = 0x78u;  // uint32_t byteOff
constexpr size_t kVbEntryVertexCountOffset      = 0x7cu;  // uint32_t vertexCount (max_vertex)

constexpr size_t kBufferLayoutEntryStride       = 0x18u;  // +0x00 elemArray*, +0x08 elemCount (sub_e4faa0/e52950)
constexpr size_t kBufferLayoutElemArrayOffset   = 0x00u;
constexpr size_t kBufferLayoutElemCountOffset   = 0x08u;
constexpr size_t kVertexElemStride              = 0x1cu;  // +0x00 sem, +0x04 idx, +0x08 fmt, +0x0c stream, +0x10 off
constexpr size_t kVertexElemSemanticOffset      = 0x00u;
constexpr size_t kVertexElemSemIdxOffset        = 0x04u;
constexpr size_t kVertexElemFormatOffset        = 0x08u;
constexpr size_t kVertexElemStreamOffset        = 0x0cu;
constexpr size_t kVertexElemByteOffsetOffset    = 0x10u;

constexpr size_t kRefBufGpuBaseAddrOffset       = 0x20u;  // +0x18 (hwResource) + 0x08 (gpuBaseAddr)
constexpr size_t kRefBufRequestedSizeOffset     = 0x2cu;  // +0x18 (hwResource) + 0x14 (requestedSize)

constexpr size_t kResolvedMatDispMaskOffset     = 0x08u;  // uint64_t[2] 128-bit matMask128 vs ModelDispMask (sub_21cfb30:2997)
constexpr size_t kResolvedMatFlagsOffset        = 0x18u;  // uint32_t (1=opaque, 4=alpha-test, 2/8/0x40/0x80=special)
constexpr size_t kResolvedMatIsSkinnedOffset     = 0x1du;  // uint8_t (0=rigid, !=0=skinned)
constexpr size_t kResolvedMatDualSkinOffset      = 0x2cu;  // uint8_t (0=rigid)
constexpr size_t kResolvedMatIsTessellatedOffset = 0x30u;  // uint8_t (0=flat, 1=GX04/GX90 HS+DS tessellated; ctor 0x0e56f1e, LoadGx 0x0e5826f/0x0e58293)
constexpr size_t kResolvedMatTessModeOffset      = 0x34u;  // uint32_t (0=none, 1..4 from GX04/GX90 mat+0x1b0/+0x1b4; 0x0e56f17, 0x0e582b5, 0x0e571f8)
constexpr size_t kResolvedMatFlverMatPtrOffset   = 0x88u;  // uint8_t* GXFlverMaterial*
constexpr size_t kResolvedMatTexListOffset      = 0xb0u;  // GXMaterialTextureList (sub_0e553b0)
constexpr size_t kResolvedMatTexBeginOffset     = 0xb8u;  // const uint8_t* texEntry[count] (stride 0x38)
constexpr size_t kResolvedMatTexEndOffset       = 0xc0u;  // const uint8_t* texEntryEnd
constexpr size_t kMatTexEntryStride             = 0x38u;  // Sealed from 0x0e553b0 Material_BindTextures & 0x0e55c70 AddTextureEntry
constexpr size_t kMatTexEntrySlotOffset         = 0x00u;  // int32_t PS SRV slot (shader-specific; fallback only)
constexpr size_t kMatTexEntrySlotObjOffset      = 0x08u;  // void* slot_obj -> vtbl[0x18] -> tex_wrap -> vtbl[0x18] -> srv
constexpr size_t kMatTexEntryTypeOffset         = 0x10u;  // uint32_t tex_type (1=Dif,2=Spc,3=Shi,5=Bump,6=Det,8=LM,9=Blend)
constexpr size_t kMatTexEntryUvScaleXOffset     = 0x14u;  // float UV scale X
constexpr size_t kMatTexEntryUvScaleYOffset     = 0x18u;  // float UV scale Y
constexpr size_t kMatTexEntryWrapUOffset        = 0x1cu;  // uint8_t FLVER2 wrapU (0x0e55eb7 [rbp-0x4c]: 1=Repeat, 0=Clamp)
constexpr size_t kMatTexEntryWrapVOffset        = 0x1du;  // uint8_t FLVER2 wrapV (0x0e55ebd [rbp-0x4b]: 1=Repeat, 0=Clamp)
constexpr size_t kMatTexEntrySemNameOffset      = 0x20u;  // const char16_t* semanticName (0x0e55ec4 [rbp-0x48], from 0x5360720/0x0e44d40)
constexpr size_t kMatTexEntryOvrKeyOffset       = 0x28u;  // uint32_t ovrKey passed to ovr->vtbl[3](ovr, ovrKey) (0x0e557f0)
constexpr uint64_t kVmaVtblCgShaderResourceView = 0x0535f460ULL; // Sealed from 0x2166ad8 GXDevice::CreateShaderResourceView (0x21669a0, bindFlags&0x08)
constexpr uint64_t kVmaVtblCgUnorderedAccessView = 0x0535f480ULL; // Sealed from 0x2166c99 GXDevice::CreateUnorderedAccessView (0x2166b60, bindFlags&0x80)
constexpr size_t kCgSrvTSharpOffset             = 0x10u;  // 8-dword GCN T# inside CGShaderResourceView (0x2166afb / CGShaderResourceBinderGnm:1635)
constexpr uint64_t kVmaPtrGxDeviceSingleton     = 0x055406c8ULL; // GXDevice* singleton (eboot 0x2256547 / GXDeviceSingletonAndCameraFrustum.cpp)
constexpr size_t kGxDeviceDefaultTexObjOffset   = 0x248u; // Global default placeholder slotObj (vtbl 0x535fe40 -> 1x1 white pTex0)
constexpr size_t kFlverMatSpxStrDataOffset      = 0x58u;  // inline char16_t[8] or const char16_t* if cap >= 8
constexpr size_t kFlverMatSpxStrLenOffset       = 0x68u;  // uint64_t
constexpr size_t kFlverMatSpxStrCapOffset       = 0x70u;  // uint64_t
constexpr size_t kFlverMatAlphaTestFlagOffset   = 0x8cu;  // uint32_t != 0 -> alpha-test cutout
constexpr size_t kFlverMatNoShadowRecvOffset    = 0x90u;  // uint8_t != 0 -> clears stencil bit 0 (0x0e573d0:4690)
constexpr size_t kFlverMatCbStatePtrOffset      = 0x128u; // GXMaterialCBState* (+0x08 float* cbData, +0x18 u32 regCount)
constexpr size_t kFlverMatCbSlotOffset          = 0x138u; // uint32_t PS CB slot (typically 3)
constexpr size_t kCbStateDataPtrOffset          = 0x08u;
constexpr size_t kCbStateRegCountOffset         = 0x18u;

// Sealed Tier 2 Static G-Buffer CB / DOL / Lightmap / Stencil contract
// Extracted from eboot.bin `0x22d32d0`, `0x22d45e0`, `0x0edccc0`, `0x2253650`, `0x2253970`,
// `0x1d6f9d0`, `0x1d245f0`, `0x0e573d0`, and native SPIR-V shaders (`ps_bb10e440`/`ps_8aba0ecd`/`ps_1c3953c6`):
constexpr size_t kPassCtxCameraCbOffset         = 0x15d0u; // 0x360 B (216 floats) -> VS/PS CB8
constexpr size_t kPassCtxExtraCb2b8Offset       = 0x1930u; // 0x0b4 B -> cb_table+0x2b8 (NOT PS CB9!)
// True PS CB9 (`pEnvCBuffer = *(pSubMgr6070 + 0x290)`): uploaded once per frame in
// `GXFeedBackBlurRenderPass.cpp:634` (`lightEnvCBufferData[12]` & `[40..43]`).
constexpr uint32_t kCamCbScreenSizeDw           = 4u;      // dw 4..5: width, height
constexpr uint32_t kCamCbInvProjDw              = 20u;     // dw 20..35: 4x4 row-major inv_proj
constexpr uint32_t kCamCbEyeXDw                 = 183u;    // +0x18ac: camera world X
constexpr uint32_t kCamCbEyeYDw                 = 187u;    // +0x18bc: camera world Y
constexpr uint32_t kCamCbEyeZDw                 = 191u;    // +0x18cc: camera world Z
constexpr uint32_t kCamCbViewProjDw             = 200u;    // dw 200..215: camera-relative ViewProj (incl. TAA jitter)
constexpr uint32_t kGparamCbGlobalSpecScaleDw   = 12u;     // dw 12: global_spec_scale (lightEnvCBufferData[12])
constexpr uint32_t kGparamCbLmPowMinDw          = 40u;     // dw 40: lm_spec_pow_min (cbOut[0])
constexpr uint32_t kGparamCbLmDirBiasDw         = 41u;     // dw 41: lm_dir_bias (cbOut[1])
constexpr uint32_t kGparamCbLmPowExpDw          = 42u;     // dw 42: lm_spec_pow_exp (cbOut[2])
constexpr uint32_t kGparamCbLmIntScaleDw        = 43u;     // dw 43: lm_intensity_scale (cbOut[3])

// Sealed `GXFlverMaterial` active param vector (`sub_21c3f60` 0x21c3f60, `0x0e4c1e0`, `0x0e4c2e0`,
// `0x0e4c450`, `0x0e4c880`, `0x0e4ca90`, `0x22f8460`/`0x22f86b0`, `0x22f78b0`): at load time
// `sub_e4aed0` zero-initializes `cbData`, and instanced draws evaluate params into a stack CB
// without mutating `cbData`, so we evaluate static `GXMaterialParam` entries directly into a local
// CB snapshot at material registration time.
constexpr size_t   kFlverMatActiveParamBeginOffset = 0xb8u;       // void** active param begin
constexpr size_t   kFlverMatActiveParamEndOffset   = 0xc0u;       // void** active param end
constexpr uint64_t kMatParamVfn10Dispatch          = 0x00e4c450ULL; // vtable[+0x10]: calls [param+0x20]
constexpr uint64_t kMatParamVfn10ScaledColor       = 0x00e4ca90ULL; // vtable[+0x10]: rgb * scale, w = 1.0f
constexpr uint64_t kMatParamVfn10SpecularPower     = 0x022f86b0ULL; // vtbl 0x53b8dd0 [+0x10]: reg 2 (dw 8..10) = *(float*)(+0x10..+0x18), default 256.0f
constexpr uint64_t kMatParamVfn10AlphaCutout       = 0x022f78b0ULL; // vtbl 0x53b8c50 [+0x10]: reg [+0x18] = {alphaRef, dither, alphaPass, 0}
constexpr uint64_t kMatParamApplyFnBasic           = 0x00e4c2e0ULL; // [param+0x20]: vec4 / scalar write
constexpr size_t   kMatParamApplyCbFnPtrOffset     = 0x20u;       // uintptr_t member fn ptr
constexpr size_t   kMatParamRegIndexOffset         = 0x30u;       // uint32_t CB vec4 register index
constexpr size_t   kMatParamCompIndexOffset        = 0x34u;       // uint32_t scalar component [0..3]
constexpr size_t   kMatParamElemCountOffset        = 0x38u;       // uint32_t >=2 -> vec4, <2 -> scalar
constexpr size_t   kMatParamValueVec4Offset        = 0x50u;       // float[4] default MTD value
constexpr size_t   kMatParamColorScaleOffset       = 0x64u;       // float multiplier for ScaledColor
constexpr size_t   kMatParamSpecPowerVec3Offset    = 0x10u;       // float[3] {g_SpecularPower, +0x14, +0x18}
constexpr size_t   kMatParamAlphaRefIntOffset      = 0x10u;       // uint32_t alpha_ref [0..255]
constexpr size_t   kMatParamAlphaDitherIntOffset   = 0x14u;       // uint32_t dither_scale [0..255]
constexpr size_t   kMatParamAlphaRegIdxOffset      = 0x18u;       // int32_t CB vec4 register index
constexpr size_t   kMatParamAlphaPassObjOffset     = 0x20u;       // ptr -> *(u32*)(p + 0x10) != 0 -> alpha_pass = 1.0f

constexpr uint64_t kVmaPtrLightMgrSingleton     = 0x05540dd8ULL; // Global GXLightManager*
constexpr size_t kLightMgrEnvHostPtrOffset      = 0x5880u; // -> +0x978 = EnvProbeMap*
constexpr size_t kEnvHostProbeMapPtrOffset      = 0x978u;
constexpr size_t kLightMgrLightEnvTableOffset   = 0x5898u; // LightEnvTable object (passed to 0x22193d0)
constexpr size_t kLightMgrEnvTableBaseOffset    = 0x58a0u; // void* tbl[8] -> +hi*48+4 = live mat_id (0..223)
constexpr size_t kLightMgrLightEnvCountOffset   = 0x58e0u; // uint32_t count[8] per worker
constexpr size_t kLightMgrLightEnvUniqueArrOff  = 0x5920u; // lightMgr+0x5898+0x88: const uint8_t* compacted unique[<=224] (stride 0x30)
constexpr size_t kLightMgrLightEnvUniqueCntOff  = 0x5928u; // lightMgr+0x5898+0x90: uint32_t uniqueCnt (0x2219540 epilogue 0x295af1f)
constexpr size_t kLightMgrUseEnvTableFlagOffset = 0x5940u; // u8 != 0 -> LightEnvTable else EnvProbeMap
constexpr size_t kLightMgrDefaultTintCbWrapOff  = 0x5a38u; // void* wrap -> [+0x00] = CGBuffer* (PS CB0 tint)
constexpr uint64_t kVmaFnLightEnvTableFindOrInsert = 0x022193d0ULL; // uint64_t (void* tbl, const void* p108, p110, p120, p128, float f118, f130)
constexpr uint64_t kVmaGlobalLightEnvUniqueCount   = 0x056c3d44ULL; // uint32_t mirror written at end of 0x2219540
constexpr uint32_t kLightEnvEntryStride            = 0x30u;         // 48 B per worker/unique entry
constexpr uint32_t kLightEnvMaxUnique              = 224u;          // 0xe0 hard hardware/CB cap

constexpr uint8_t kEntityGbufFlagPureStep32    = 1u << 4; // Entity is 100% covered by active G-Buffer MDI buckets {1L,2LAlb,2LFull,Cutout1L} (CPU 1 early-skip)
constexpr uint8_t kEntityGbufFlagPureAll       = kEntityGbufFlagPureStep32;
constexpr uint8_t kEntityGbufFlagInRtGbufTable = 1u << 5; // Entity is registered in Render-Thread g_rt_gbuf_skip_table

constexpr uint32_t kInstFlagNoRealDol          = 1u << 7; // Matches Vulkan::kInstFlagNoRealDol: missing/1x1 placeholder DOL1 or DOL2 -> draw after real-DOL meshes

constexpr uint8_t kLsetSrcDirect = 0u; // Direct per-frame hit from workerTbl[wid][hi]+0x04
constexpr uint8_t kLsetSrcExact  = 1u; // Exact 6-tuple fallback match in uniqueArr[]
constexpr uint8_t kLsetSrcScored = 2u; // Deterministic scored partial fallback (k0..k3, closest f0/f1)
constexpr uint8_t kLsetSrcMiss   = 3u; // No key match in uniqueArr[] (clamped to 0 when uniqueCnt > 0)

inline bool LightEnvEntryKeysEqual(const uint8_t* a, const uint8_t* b) noexcept {
    uint64_t ak0 = 0ULL, ak1 = 0ULL, ak2 = 0ULL, ak3 = 0ULL;
    uint64_t bk0 = 0ULL, bk1 = 0ULL, bk2 = 0ULL, bk3 = 0ULL;
    float af0 = 0.0f, af1 = 0.0f, bf0 = 0.0f, bf1 = 0.0f;
    std::memcpy(&ak0, a + 0x08u, 8u);
    std::memcpy(&bk0, b + 0x08u, 8u);
    if (ak0 != bk0) {
        return false;
    }
    std::memcpy(&ak1, a + 0x10u, 8u);
    std::memcpy(&bk1, b + 0x10u, 8u);
    if (ak1 != bk1) {
        return false;
    }
    std::memcpy(&af0, a + 0x28u, 4u);
    std::memcpy(&bf0, b + 0x28u, 4u);
    if (!(af0 == bf0)) { // Matches PS4 vucomiss (jne/jp: NaN != NaN)
        return false;
    }
    std::memcpy(&ak2, a + 0x18u, 8u);
    std::memcpy(&bk2, b + 0x18u, 8u);
    if (ak2 != bk2) {
        return false;
    }
    std::memcpy(&ak3, a + 0x20u, 8u);
    std::memcpy(&bk3, b + 0x20u, 8u);
    if (ak3 != bk3) {
        return false;
    }
    std::memcpy(&af1, a + 0x2cu, 4u);
    std::memcpy(&bf1, b + 0x2cu, 4u);
    return (af1 == bf1);
}

inline bool LightEnvEntryKeysLess(const uint8_t* a, const uint8_t* b) noexcept {
    uint64_t ak0 = 0ULL, bk0 = 0ULL;
    std::memcpy(&ak0, a + 0x08u, 8u);
    std::memcpy(&bk0, b + 0x08u, 8u);
    if (ak0 != bk0) {
        return ak0 < bk0;
    }
    uint64_t ak1 = 0ULL, bk1 = 0ULL;
    std::memcpy(&ak1, a + 0x10u, 8u);
    std::memcpy(&bk1, b + 0x10u, 8u);
    if (ak1 != bk1) {
        return ak1 < bk1;
    }
    uint64_t ak2 = 0ULL, bk2 = 0ULL;
    std::memcpy(&ak2, a + 0x18u, 8u);
    std::memcpy(&bk2, b + 0x18u, 8u);
    if (ak2 != bk2) {
        return ak2 < bk2;
    }
    uint64_t ak3 = 0ULL, bk3 = 0ULL;
    std::memcpy(&ak3, a + 0x20u, 8u);
    std::memcpy(&bk3, b + 0x20u, 8u);
    if (ak3 != bk3) {
        return ak3 < bk3;
    }
    uint32_t af0 = 0u, bf0 = 0u;
    std::memcpy(&af0, a + 0x28u, 4u);
    std::memcpy(&bf0, b + 0x28u, 4u);
    if (af0 != bf0) {
        return af0 < bf0;
    }
    uint32_t af1 = 0u, bf1 = 0u;
    std::memcpy(&af1, a + 0x2cu, 4u);
    std::memcpy(&bf1, b + 0x2cu, 4u);
    return af1 < bf1;
}

struct LightEnvSeed6Tuple {
    uint64_t k0;
    uint64_t k1;
    uint64_t k2;
    uint64_t k3;
    float    f0;
    float    f1;
};

inline bool IsValidLightEnvSeed(const LightEnvSeed6Tuple& s) noexcept {
    return (s.k0 != 0ULL) &&
           (s.f0 == s.f0) && (s.f0 >= 0.0f) && (s.f0 <= 1.0f) &&
           (s.f1 == s.f1) && (s.f1 >= 0.0f) && (s.f1 <= 1.0f);
}

// Pure C++20 implementation of `0x02219540` (`LightEnvTable::CompactAndAssignIndices`, 910 B).
// Fixes FromSoftware's inverted jump bug in Loop 1 (0x22195e6..0x22196a3), seeds any missing
// valid live G-Buffer MDI 6-tuples into free slots up to `maxUnique` (224), canonically sorts
// `uniqueArr[0..uniqueCnt)` by `(k0, k1, k2, k3, f0_bits, f1_bits)` BEFORE Loop 2 (so worker
// scheduling order never permutes `mat_id` indices or `uniqueArr[0]`), and writes `0u` on
// overflow/NaN in Loop 2 so stale prior-frame `mat_id` garbage never leaks.
inline uint32_t CompactLightEnvTablePure(uint8_t* const workerTbls[8],
                                         const uint32_t workerCounts[8],
                                         uint8_t* uniqueArr,
                                         uint32_t maxUnique = kLightEnvMaxUnique,
                                         const LightEnvSeed6Tuple* extraSeeds = nullptr,
                                         uint32_t extraSeedCount = 0u) noexcept {
    uint32_t uniqueCnt = 0u;
    if (uniqueArr != nullptr && maxUnique > 0u) {
        for (uint32_t w = 0u; w < 8u && uniqueCnt < maxUnique; ++w) {
            uint8_t* const tbl = workerTbls[w];
            const uint32_t cnt = workerCounts[w];
            if (tbl == nullptr || cnt == 0u) {
                continue;
            }
            for (uint32_t i = 0u; i < cnt && uniqueCnt < maxUnique; ++i) {
                const uint8_t* const src = tbl + static_cast<size_t>(i) * kLightEnvEntryStride;
                bool exists = false;
                for (uint32_t u = 0u; u < uniqueCnt; ++u) {
                    if (LightEnvEntryKeysEqual(
                            uniqueArr + static_cast<size_t>(u) * kLightEnvEntryStride, src)) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    std::memcpy(uniqueArr + static_cast<size_t>(uniqueCnt) * kLightEnvEntryStride,
                                src, kLightEnvEntryStride);
                    ++uniqueCnt;
                }
            }
        }

        // Seed missing valid live MDI 6-tuples into remaining slots (0x2218d60 reads only +0x08..+0x2f
        // and falls back safely inside 0xe2e460 if any key is absent from current EnvProbeMap).
        if (extraSeeds != nullptr && extraSeedCount > 0u && uniqueCnt < maxUnique) {
            uint8_t seedEntry[kLightEnvEntryStride];
            for (uint32_t s = 0u; s < extraSeedCount && uniqueCnt < maxUnique; ++s) {
                const auto& seed = extraSeeds[s];
                if (!IsValidLightEnvSeed(seed)) {
                    continue;
                }
                std::memset(seedEntry, 0, sizeof(seedEntry));
                std::memcpy(seedEntry + 0x08u, &seed.k0, 8u);
                std::memcpy(seedEntry + 0x10u, &seed.k1, 8u);
                std::memcpy(seedEntry + 0x18u, &seed.k2, 8u);
                std::memcpy(seedEntry + 0x20u, &seed.k3, 8u);
                std::memcpy(seedEntry + 0x28u, &seed.f0, 4u);
                std::memcpy(seedEntry + 0x2cu, &seed.f1, 4u);
                bool exists = false;
                for (uint32_t u = 0u; u < uniqueCnt; ++u) {
                    if (LightEnvEntryKeysEqual(
                            uniqueArr + static_cast<size_t>(u) * kLightEnvEntryStride, seedEntry)) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    std::memcpy(uniqueArr + static_cast<size_t>(uniqueCnt) * kLightEnvEntryStride,
                                seedEntry, kLightEnvEntryStride);
                    ++uniqueCnt;
                }
            }
        }

        // Canonical insertion sort (`uniqueCnt <= 224`, 0 heap allocs, 0 CRT calls): ensures
        // `uniqueArr[0..uniqueCnt)` indices are 100% invariant to worker thread ordering.
        uint8_t tmp[kLightEnvEntryStride];
        for (uint32_t i = 1u; i < uniqueCnt; ++i) {
            std::memcpy(tmp, uniqueArr + static_cast<size_t>(i) * kLightEnvEntryStride,
                        kLightEnvEntryStride);
            uint32_t j = i;
            while (j > 0u && LightEnvEntryKeysLess(
                                 tmp, uniqueArr + static_cast<size_t>(j - 1u) * kLightEnvEntryStride)) {
                std::memcpy(uniqueArr + static_cast<size_t>(j) * kLightEnvEntryStride,
                            uniqueArr + static_cast<size_t>(j - 1u) * kLightEnvEntryStride,
                            kLightEnvEntryStride);
                --j;
            }
            if (j != i) {
                std::memcpy(uniqueArr + static_cast<size_t>(j) * kLightEnvEntryStride, tmp,
                            kLightEnvEntryStride);
            }
        }
    }

    for (uint32_t w = 0u; w < 8u; ++w) {
        uint8_t* const tbl = workerTbls[w];
        const uint32_t cnt = workerCounts[w];
        if (tbl == nullptr || cnt == 0u) {
            continue;
        }
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint8_t* const entry = tbl + static_cast<size_t>(i) * kLightEnvEntryStride;
            uint32_t assigned = 0u;
            if (uniqueArr != nullptr) {
                for (uint32_t u = 0u; u < uniqueCnt; ++u) {
                    if (LightEnvEntryKeysEqual(
                            uniqueArr + static_cast<size_t>(u) * kLightEnvEntryStride, entry)) {
                        assigned = u;
                        break;
                    }
                }
            }
            std::memcpy(entry + 0x04u, &assigned, 4u);
        }
    }
    return uniqueCnt;
}

struct LightEnvFallbackMatch {
    uint8_t mat_id;
    uint8_t src; // kLsetSrcExact (1), kLsetSrcScored (2), or kLsetSrcMiss (3)
};

// Deterministic, permutation-invariant fallback lookup over `uniqueArr[0..uniqueCnt)` for live
// G-Buffer MDI entities not visited by CPU 1 on the current frame (e.g., occluded on CPU 1 prior
// to Module 4 Hi-Z). Tier priority:
//   4: exact 6-tuple `(k0, k1, k2, k3, f0, f1)`         -> src = kLsetSrcExact
//   3: `(k0, k1, k2, k3)` minimizing `|ef0-f0|+|ef1-f1|` -> src = kLsetSrcScored
//   2: `(k0, k1)` minimizing `|ef0-f0|+|ef1-f1|`         -> src = kLsetSrcScored
//   1: `(k0)` minimizing `|ef0-f0|+|ef1-f1|`             -> src = kLsetSrcScored
// Ties are broken strictly on canonical entry content `(ek1, ek2, ek3, ef0_bits, ef1_bits)` so
// reordering `uniqueArr` across worker threads never flickers the selected lighting zone.
// On miss while `uniqueCnt > 0`, returns safe in-bounds `0u` (NEVER `0xFF -> EnvProbeMap st`).
inline LightEnvFallbackMatch ResolveLightEnvFallbackEntry(
    const uint8_t* uniqueArr, uint32_t uniqueCnt,
    uint64_t k0, uint64_t k1, uint64_t k2, uint64_t k3,
    float f0, float f1) noexcept {
    if (uniqueArr == nullptr || uniqueCnt == 0u) {
        return LightEnvFallbackMatch{0xFFu, kLsetSrcMiss};
    }
    const uint32_t limit = (uniqueCnt <= kLightEnvMaxUnique) ? uniqueCnt : kLightEnvMaxUnique;

    uint32_t bestTier = 0u;
    uint32_t bestIdx = 0u;
    float bestDist = 3.402823466e+38f;
    uint64_t bestK1 = ~0ULL;
    uint64_t bestK2 = ~0ULL;
    uint64_t bestK3 = ~0ULL;
    uint32_t bestF0Bits = ~0u;
    uint32_t bestF1Bits = ~0u;

    for (uint32_t u = 0u; u < limit; ++u) {
        const uint8_t* const e = uniqueArr + static_cast<size_t>(u) * kLightEnvEntryStride;
        uint64_t ek0 = 0ULL, ek1 = 0ULL, ek2 = 0ULL, ek3 = 0ULL;
        float ef0 = 0.0f, ef1 = 0.0f;
        std::memcpy(&ek0, e + 0x08u, 8u);
        if (ek0 != k0) {
            continue;
        }
        std::memcpy(&ek1, e + 0x10u, 8u);
        std::memcpy(&ek2, e + 0x18u, 8u);
        std::memcpy(&ek3, e + 0x20u, 8u);
        std::memcpy(&ef0, e + 0x28u, 4u);
        std::memcpy(&ef1, e + 0x2cu, 4u);

        uint32_t tier = 1u;
        if (ek1 == k1) {
            tier = 2u;
            if (ek2 == k2 && ek3 == k3) {
                tier = (ef0 == f0 && ef1 == f1) ? 4u : 3u;
            }
        }
        if (tier == 4u) {
            return LightEnvFallbackMatch{static_cast<uint8_t>(u & 0xFFu), kLsetSrcExact};
        }
        if (tier < bestTier) {
            continue;
        }
        float d0 = ef0 - f0;
        if (d0 < 0.0f) {
            d0 = -d0;
        }
        float d1 = ef1 - f1;
        if (d1 < 0.0f) {
            d1 = -d1;
        }
        const float dist = (d0 == d0 && d1 == d1) ? (d0 + d1) : 3.402823466e+38f;
        uint32_t ef0Bits = 0u, ef1Bits = 0u;
        std::memcpy(&ef0Bits, &ef0, 4u);
        std::memcpy(&ef1Bits, &ef1, 4u);

        bool better = false;
        if (tier > bestTier) {
            better = true;
        } else if (dist < bestDist) {
            better = true;
        } else if (dist == bestDist) {
            if (ek1 != bestK1) {
                better = (ek1 < bestK1);
            } else if (ek2 != bestK2) {
                better = (ek2 < bestK2);
            } else if (ek3 != bestK3) {
                better = (ek3 < bestK3);
            } else if (ef0Bits != bestF0Bits) {
                better = (ef0Bits < bestF0Bits);
            } else if (ef1Bits != bestF1Bits) {
                better = (ef1Bits < bestF1Bits);
            }
        }
        if (better) {
            bestTier = tier;
            bestIdx = u;
            bestDist = dist;
            bestK1 = ek1;
            bestK2 = ek2;
            bestK3 = ek3;
            bestF0Bits = ef0Bits;
            bestF1Bits = ef1Bits;
        }
    }

    if (bestTier > 0u) {
        return LightEnvFallbackMatch{static_cast<uint8_t>(bestIdx & 0xFFu), kLsetSrcScored};
    }
    return LightEnvFallbackMatch{0u, kLsetSrcMiss};
}

constexpr size_t kModelInsLightEnvObjOffset     = 0x60u;   // d30 (ModelIns + 0x60, 0x1d6f9d0:5161)
constexpr size_t kMapClusterBLightEnvObjOffset  = 0x230u;  // d30 (MapClusterB + 0x230, 0x1d247dc)
constexpr size_t kModelDispDrawParamOffset      = 0xa0u;   // item_env (DispEntity + 0xa0, 0x1d6f9d0:5321)
constexpr size_t kMapClusterBDrawParamOffset    = 0xd0u;   // item_env (MapClusterB + 0xd0, 0x1d24a63)
constexpr size_t kLightEnvObjDol1WrapOffset     = 0xb0u;   // DOL1 texture wrapper (vtbl[3]=SRV, vtbl[15]=tint CGBuffer)
constexpr size_t kLightEnvObjDol2WrapOffset     = 0xb8u;   // DOL2 texture wrapper (vtbl[3]=SRV)
constexpr size_t kLightEnvObjLmUvOffset         = 0xc0u;   // float[4] lm_uv_scale_off (sx, sy, ox, oy)
constexpr size_t kLightEnvObjFlagD0Offset       = 0xd0u;   // u8 != 0 -> force identity lm_uv
constexpr size_t kLightEnvObjFlagD1Offset       = 0xd1u;   // u8 != 0 -> force identity lm_uv & skip per-entity DOL
constexpr size_t kDrawParamInstAlphaOffset      = 0xecu;   // float inst_alpha (item_env+0xe0 vec4.w)
constexpr size_t kDrawParamLightEnvKeyOffset    = 0x100u;  // uint64_t (lo, hi) key into LightEnvTable
constexpr size_t kDrawParamProbeKeyOffset       = 0x108u;  // uint64_t k0 (also EnvProbeMap key)
constexpr size_t kDrawParamLightEnvK1Offset     = 0x110u;  // uint64_t k1
constexpr size_t kDrawParamLightEnvF0Offset     = 0x118u;  // float f0
constexpr size_t kDrawParamLightEnvK2Offset     = 0x120u;  // uint64_t k2
constexpr size_t kDrawParamLightEnvK3Offset     = 0x128u;  // uint64_t k3
constexpr size_t kDrawParamLightEnvF1Offset     = 0x130u;  // float f1
constexpr size_t kDrawParamAmbWOffset           = 0x158u;  // float amb_w (item_env+0x14c vec4.w -> RT5.w)

constexpr size_t kResolvedMatParamBlkOffset     = 0xe0u;   // r12 in sub_0edccc0 (VS/PS/GS CB2 overrides)
constexpr size_t kMatParamMaskFlagAOffset       = 0x08u;   // u8 != 0 -> mask_scale active
constexpr size_t kMatParamSubsurfFlagOffset     = 0x0cu;   // u8 != 0 -> subsurf_scale active
constexpr size_t kMatParamMaskFlagBOffset       = 0x14u;   // u8 != 0 -> mask_scale active
constexpr size_t kMatParamMaskScaleOffset       = 0x1cu;   // float mask_scale (mask_offset = mask_scale * -0.5f)
constexpr size_t kMatParamSubsurfScaleOffset    = 0x2cu;   // float subsurf_scale
constexpr uint32_t kMatCbRegDiffuseTintDw       = 0u;      // dw 0..2: g_DiffuseMapColor
constexpr uint32_t kMatCbRegSpecTintDw          = 4u;      // dw 4..6: g_SpecularMapColor
constexpr uint32_t kMatCbRegGlossRawDw          = 8u;      // dw 8: g_SpecularPower (* 0.00390625)
constexpr uint32_t kMatCbRegAlphaRefDw          = 20u;     // dw 20: g_AlphaRef (cutout)
constexpr uint32_t kMatCbRegDitherScaleDw       = 21u;     // dw 21: dither_scale (cutout)
constexpr uint32_t kMatCbRegAlphaPassDw         = 22u;     // dw 22: alpha_pass
constexpr uint8_t kGbufStencilRefDefault        = 0x09u;   // pass_kind==0xf (bit3=8) | recv_shadow (bit0=1)
constexpr uint8_t kMatExtraEmissive             = 16u;     // Bit 4 of mat_flags_extra: emissive material (Emi SPX / g_EmissiveTexture in slot 10)

// ABI-exact mirrors of `Vulkan::StaticSubmeshRegDesc` / `Vulkan::StaticEntityRegHeader`
// (byte-for-byte static_assert verified in `gpu/shim/bb_golden_engine.cpp`).
struct GxStaticSubmeshRegDesc {
    uint64_t vb_va;
    uint64_t vb2_va;
    uint64_t ib_va;
    uint32_t ib_first_idx;
    uint32_t index_count;
    int32_t  vertex_offset;
    uint32_t max_vertex;
    uint32_t submesh_idx;
    uint32_t flver_mat_flags;
    uint16_t vb_stride;
    uint16_t vb2_stride;
    uint16_t pos_offset;
    uint16_t normal_offset;
    uint16_t tangent_offset;
    uint16_t uv0_offset;
    uint16_t uv1_offset;
    uint16_t tan1_offset;
    uint8_t  normal_fmt;
    uint8_t  uv_fmt;
    uint8_t  lod_level;
    uint8_t  is_u32_index;
    uint8_t  cull_mode;
    uint8_t  is_alpha_test;
    uint8_t  is_shadow_caster;
    uint8_t  has_custom_world;
    uint8_t  color_offset;
    uint8_t  pso_bucket_id;
    uint8_t  gbuf_fallback_reason;
    uint8_t  mat_flags_extra;
    uint32_t mat_key_hash;
    float    local_aabb_min[3];
    float    local_aabb_max[3];
    float    custom_world_row0[4];
    float    custom_world_row1[4];
    float    custom_world_row2[4];
    float    mat_cb_reg0[4];            // {diffuse_tint.r, g, b, alpha_pass}
    float    mat_cb_reg1[4];            // {spec_tint.r, g, b, gloss_raw * 0.00390625f}
    float    mat_uv_scale01[4];         // {diff0_sx, diff0_sy, diff1_sx, diff1_sy}
    float    mat_uv_scale23[4];         // {norm0_sx, norm0_sy, mask_sx, mask_sy}
    float    mat_extra_params[4];       // {subsurf_scale, mask_scale, mask_offset, dither_scale}
    float    mat_alpha_ref;             // cbData[20] alpha_ref (0.0f for opaque)
    float    mat_pad0;
    uint64_t tex_guest_addrs[12];
    uint16_t tex_srgb_mask;
    uint16_t tex_present_mask;
    uint32_t tex_sampler_wrap_pack; // 4 x 2-bit sampler modes [0..3] (base/layer2/detail/lightmap)
};

struct GxStaticEntityRegHeader {
    uint64_t node_ptr;
    uint64_t model_res_ptr;
    uint64_t draw_mask64;
    uint32_t draw_group[8];
    float    world_row0[4];
    float    world_row1[4];
    float    world_row2[4];
    float    world_aabb_min[3];
    float    world_aabb_max[3];
    uint32_t entity_slot;
    uint32_t entity_gen;
    uint32_t entity_flags;
    uint32_t lod_bitmask;
    uint8_t  entity_class;
    uint8_t  initial_lod;
    uint16_t fallback_submesh_count;
    uint16_t total_submesh_count;
    uint16_t wind_or_skin_submeshes;
    uint16_t cutout_gbuf_submeshes;
    uint16_t bone_obj_fb_submeshes;
    uint16_t gbuf_hdr_pad0;
    // Tier 2 Static G-Buffer per-entity cold metadata (`d30` + `item_env`) & skip masks:
    uint64_t entity_dol_addrs[2];       // Per-entity DOL1/DOL2 GPU VA from d30+0xb0/+0xb8 (0 if absent)
    uint64_t gbuf_skip_mask_lo;         // Submesh indices 0..63 eligible for Tier 2 G-Buffer MDI
    uint64_t gbuf_skip_mask_hi;         // Submesh indices 64..127 eligible for Tier 2 G-Buffer MDI
    float    lm_uv_scale_off[4];        // d30+0xc0 (sx, sy, ox, oy); identity {1,1,0,0} if d30[0xd0/0xd1]!=0
    float    lm_tint[3];                // d30+0xb0 -> vtbl[0x78] tint RGB (default {1,1,1})
    float    amb_w;                     // item_env+0x158 (RT5.w ambient weight)
    float    inst_alpha;                // item_env+0xec (per-instance alpha)
    uint32_t mat_id_u8;                 // G-Buffer RT3.w lighting/probe ID [0..255]
    uint8_t  entity_dol_srgb_mask;      // Bit 0=DOL1 sRGB, Bit 1=DOL2 sRGB
    uint8_t  entity_gbuf_flags;         // Bit 0=has_dol1, 1=has_dol2, 2=has_tint, 3=valid
    uint8_t  gbuf_bucket_mask;          // Bit b set if entity has submesh in GbufPsoBucket(b)
    uint8_t  initial_raw_lod;           // Raw LodEntry+0x00 curLod [0..2] before globalLodBias/lodBitmask
    // Module 4 Step 4.2: Sealed per-entity LodEntry / LodBankRow parameters (0x1d42aa0 / 0x1d42ef0).
    float    lod_box_center[3];         // LodEntry+0x50 world box center (or world AABB center fallback)
    float    lv01_border;               // LodBankRow+0x00 lv01_BorderDist
    float    lod_box_half_ext[3];       // LodEntry+0x10 box half-extents (or world AABB half-ext fallback)
    float    lv01_play;                 // LodBankRow+0x04 lv01_PlayDist
    float    lv12_border;               // LodBankRow+0x08 lv12_BorderDist
    float    lv12_play;                 // LodBankRow+0x0c lv12_PlayDist
    float    max_draw_dist_sq;          // FLT_MAX when unbounded (Bloodborne static map default)
    uint32_t lod_desc_flags;            // kEntityLodFlag* (bits 8..10; bits 0..2 populated from lod_bitmask)
};

struct alignas(16) GxGbufCullViewPod {
    float frustum_planes[6][4];         // +0x00 (96 B): 6 inward-pointing world frustum planes
    float eye_xyz_near_sq[4];           // +0x60 (16 B): xyz = camera world pos, w = Early-Z near dist^2 (256.0 = 16m^2)
    uint32_t active_draw_group[8];      // +0x70 (32 B): 256-bit active Map DrawGroup mask
    uint64_t vis_mask64;                // +0x90 (8 B):  Main scene 0x3e dual-32-bit visMask64
    uint32_t view_flags;                // +0x98 (4 B):  bit0=has_draw_group, bit1=enable_near_earlyz, bit2=enable_cutout, bit3=enable_gpu_lod
    uint32_t max_draws_per_bucket;      // +0x9c (4 B):  Per-bucket draw capacity clamp
    uint32_t bucket_enable_mask;        // +0xa0 (4 B):  Bitmask of enabled GbufPsoBuckets (bits 1..4)
    float cam_dist_scale;               // +0xa4 (4 B):  Live StageRend+0x50+0x150 FOV/res LOD scale (0x1d42f9b)
    int32_t global_lod_bias;            // +0xa8 (4 B):  Live *(int32_t*)0x5587d20 global LOD bias (0x1d41da6)
    float lod_dist_scale;               // +0xac (4 B):  User draw-distance LOD multiplier (1.0f = 1:1 parity)
    // Module 4 Step 4.1: Two-Phase Forward-Z Max-Z Hi-Z fields (populated on CPU 3 by VkGbufMdiPass).
    float hiz_vp_row0[4];               // +0xb0 (16 B)
    float hiz_vp_row1[4];               // +0xc0 (16 B)
    float hiz_vp_row2[4];               // +0xd0 (16 B)
    float hiz_vp_row3[4];               // +0xe0 (16 B)
    float hiz_eye_xyz_valid[4];         // +0xf0 (16 B): xyz = Hi-Z eye pos, w = 1.0 active / 0.0 skip
    uint32_t hiz_dims_mips[4];          // +0x100 (16 B): mip0_w, mip0_h, max_mip, phase_flags
    // Module 4 Step 4.2: LodManager main-camera world pos (StageRend+0x50+0x80) + draw_dist_scale (1.0f).
    float lod_cam_xyz_draw_scale[4];    // +0x110 (16 B): xyz = LodManager cam pos, w = draw_dist_scale
};
static_assert(sizeof(GxGbufCullViewPod) == 288u);

struct alignas(16) GxGbufMdiFrameSubmit {
    GxGbufCullViewPod cull;             // +0x000 (288 B)
    float vp_row0[4];                   // +0x120 (16 B): Camera-relative ViewProj row 0 (incl. TAA jitter)
    float vp_row1[4];                   // +0x130 (16 B)
    float vp_row2[4];                   // +0x140 (16 B)
    float vp_row3[4];                   // +0x150 (16 B)
    float inv_proj_row0[4];             // +0x160 (16 B): pass_ctx+0x15d0 dw 20..35
    float inv_proj_row1[4];             // +0x170 (16 B)
    float inv_proj_row2[4];             // +0x180 (16 B)
    float inv_proj_row3[4];             // +0x190 (16 B)
    float gparam_lm[4];                 // +0x1A0 (16 B): {lm_spec_pow_min, lm_dir_bias, lm_spec_pow_exp, lm_intensity_scale}
    float default_lm_tint_spec[4];      // +0x1B0 (16 B): {def_tint.rgb, global_spec_scale}
    float screen_size[2];               // +0x1C0 (8 B):  pass_ctx+0x15d0 dw 4..5
    uint32_t frame_id;                  // +0x1C8 (4 B)
    uint32_t stencil_ref;               // +0x1Cc (4 B):  default 0x09 (G-Buffer main scene)
    uint32_t pass_id;                   // +0x1D0 (4 B):  0x3e
    uint32_t view_idx;                  // +0x1D4 (4 B):  0 (primary main view)
    uint32_t flags;                     // +0x1D8 (4 B)
    uint32_t pad_1dc;                   // +0x1Dc (4 B)
};
static_assert(sizeof(GxGbufMdiFrameSubmit) == 480u);
static_assert(offsetof(GxGbufMdiFrameSubmit, vp_row0) == 0x120u);
static_assert(offsetof(GxGbufMdiFrameSubmit, gparam_lm) == 0x1A0u);
static_assert(offsetof(GxGbufMdiFrameSubmit, frame_id) == 0x1C8u);

struct GxSkinGbufFrameSubmit {
    uint64_t snap_seq;                  // +0x00 (8 B)
    float vp_row0[4];                   // +0x08 (16 B)
    float vp_row1[4];                   // +0x18 (16 B)
    float vp_row2[4];                   // +0x28 (16 B)
    float vp_row3[4];                   // +0x38 (16 B)
    float eye_xyz[3];                   // +0x48 (12 B)
    float global_spec_scale;            // +0x54 (4 B)
    float screen_size[2];               // +0x58 (8 B)
    uint32_t flags;                     // +0x60 (4 B)
    uint32_t pad;                       // +0x64 (4 B)
};
static_assert(sizeof(GxSkinGbufFrameSubmit) == 104u);

struct GxSkinVelFrameSubmit {
    uint64_t snap_seq;                  // +0x00 (8 B)
    float vp_row0[4];                   // +0x08 (16 B)
    float vp_row1[4];                   // +0x18 (16 B)
    float vp_row2[4];                   // +0x28 (16 B)
    float vp_row3[4];                   // +0x38 (16 B)
    float eye_xyz[3];                   // +0x48 (12 B)
    uint32_t flags;                     // +0x54 (4 B)
    uint32_t scene_width;               // +0x58 (4 B) main scene width from camCb dw 4
    uint32_t scene_height;              // +0x5c (4 B) main scene height from camCb dw 5
    uint32_t vel_rt_regs[11];           // +0x60 (44 B) Gnm::RenderTarget at *(viewBytes+0xd10)+0x10
    uint32_t depth_rt_regs[13];         // +0x8c (52 B) Gnm::DepthRenderTarget at *(viewBytes+0xd20)+0x10
    uint32_t targets_valid;             // +0xc0 (4 B) 1 when both velWrap & halfDepth descriptors valid
    uint32_t pad0;                      // +0xc4 (4 B)
};
static_assert(sizeof(GxSkinVelFrameSubmit) == 200u);
static_assert(offsetof(GxSkinVelFrameSubmit, vel_rt_regs) == 0x60u);
static_assert(offsetof(GxSkinVelFrameSubmit, depth_rt_regs) == 0x8cu);
static_assert(offsetof(GxSkinVelFrameSubmit, targets_valid) == 0xc0u);

struct alignas(16) GxShadowCullViewPod {
    float frustum_planes[6][4];
    float light_pos_range[4];
    uint32_t active_draw_group[8];
    uint64_t vis_mask64;
    uint32_t view_flags;
    float min_angular_rad;
    uint32_t max_draws_per_bucket;
    uint32_t output_view_idx;
    float local_cull_scale_sq;
    int32_t global_lod_bias;            // +0xac: live *(int32_t*)0x5587d20
    float lod_cam_xyz_dist_scale[4];    // +0xb0: xyz = main camera world pos, w = cam_dist_scale (+0x150)
    float lod_dist_scale;               // +0xc0: 1.0f default (future slider)
    float draw_dist_scale;              // +0xc4: 1.0f default (future slider)
    uint32_t pad_c8[2];                 // +0xc8
};
static_assert(sizeof(GxShadowCullViewPod) == 208u);

struct alignas(16) GxShadowMdiViewSubmit {
    GxShadowCullViewPod cull;
    float vp_row0[4];
    float vp_row1[4];
    float vp_row2[4];
    float vp_row3[4];
    float eye_inv_far[4];
    uint32_t viewport_dim;
    uint32_t pass_kind;
    float depth_bias_const;
    float depth_bias_slope;
};
static_assert(sizeof(GxShadowMdiViewSubmit) == 304u);
static_assert(offsetof(GxShadowMdiViewSubmit, vp_row0) == 0xD0u);
static_assert(offsetof(GxShadowMdiViewSubmit, eye_inv_far) == 0x110u);
static_assert(offsetof(GxShadowMdiViewSubmit, viewport_dim) == 0x120u);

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
    kCsmFilterFullMdi        = 4u,
};

// Render-Thread (sub_ec6f80 playback) MixedMdi opaque-submesh skip table (zero PT_TLS).
// Keyed strictly by `modelRes` for immutable `<Map` MixedMdi entities (never `<Obj`/`<Chr`).
// Active ONLY between serial shadow MDI start `(subPass=0, phase=4)` and pass end `(0x1f/0x3f, 0)`.
constexpr uint32_t kRtMixedSkipSlots = 4096u; // Power-of-two open-addressed table

struct GxRtMixedSkipEntry {
    uintptr_t modelResPtr;    // 0 = empty, 1 = tombstone; published RELEASE after skipMaskLo/Hi
    uint64_t  skipMaskLo;     // meshIdx 0..63 rendered by GPU MDI
    uint64_t  skipMaskHi;     // meshIdx 64..127 rendered by GPU MDI
    uint32_t  state;          // bits 0..14 = totalOwners, bits 15..29 = readyOwners, bit 30 = poisoned
    uint32_t  lastReadyFrame; // monotonic frame when a ready <Map MixedMdi owner was last synced
    uint32_t  retireHoldFrame;// monotonic frame of most recent owner retirement (0 = none; refs #103)
    uint32_t  _pad0;
};

// ============================================================================
// Extended Local Shadow Face Addressing (Phase 1: 48 -> 144 Faces / 24 Cubemaps)
// ============================================================================
// Vanilla Bloodborne packs `GxCmdHeader24::packedWord` as:
//   [31:28] viewIdx (4 bits) | [27:22] passId (6 bits) | [21:16] subPass | [15:0] phase
// Stock `sub_22b5b10` maps faceIdx 0..47 -> (viewIdx=0, passId=5..0x34).
// Extended banks reuse unused high viewIdx values 8 and 9 for faceIdx 48..95 and 96..143,
// keeping passId strictly in [5..0x34] so every per-pass mask/layout stays 100% intact.
// `GXRenderJobQueue_SortJobsByKey` rotates viewIdx 8/9 local-shadow jobs right before
// `sortKey >= 0x0D400000u` (passId=0x35 reflections / 0x3d CSM overlay / 0x3e main scene).
inline constexpr uint32_t kLocalShadowExtViewBank1 = 8u;
inline constexpr uint32_t kLocalShadowExtViewBank2 = 9u;
inline constexpr uint32_t kMaxLocalShadowFaces = 144u;
inline constexpr uint32_t kMaxShadowPassSlots = 160u;

[[nodiscard]] inline constexpr bool IsLocalShadowViewPass(uint32_t viewIdx,
                                                          uint32_t passId) noexcept {
    return passId >= 5u && passId <= 0x34u &&
           (viewIdx == 0u || viewIdx == kLocalShadowExtViewBank1 ||
            viewIdx == kLocalShadowExtViewBank2);
}

[[nodiscard]] inline constexpr uint32_t LocalShadowFaceIndex(uint32_t viewIdx,
                                                             uint32_t passId) noexcept {
    if (passId < 5u || passId > 0x34u) {
        return 0xFFFFFFFFu;
    }
    if (viewIdx == 0u) {
        return passId - 5u;
    }
    if (viewIdx == kLocalShadowExtViewBank1) {
        return 48u + (passId - 5u);
    }
    if (viewIdx == kLocalShadowExtViewBank2) {
        return 96u + (passId - 5u);
    }
    return 0xFFFFFFFFu;
}

[[nodiscard]] inline constexpr uint32_t ShadowPassSlotIndex(uint32_t viewIdx,
                                                            uint32_t passId) noexcept {
    if (viewIdx == 0u && passId < 64u) {
        return passId;
    }
    if (viewIdx == kLocalShadowExtViewBank1 && passId >= 5u && passId <= 0x34u) {
        return 64u + (passId - 5u);
    }
    if (viewIdx == kLocalShadowExtViewBank2 && passId >= 5u && passId <= 0x34u) {
        return 112u + (passId - 5u);
    }
    return 0xFFFFFFFFu;
}

[[nodiscard]] inline constexpr bool EncodeLocalShadowFaceViewPass(
    uint32_t faceIdx, uint32_t inViewIdx, uint32_t& outViewIdx, uint32_t& outPassId) noexcept {
    if (faceIdx < 48u) {
        outViewIdx = inViewIdx;
        outPassId = faceIdx + 5u;
        return true;
    }
    if (inViewIdx == 0u && faceIdx < kMaxLocalShadowFaces) {
        const uint32_t bank = faceIdx / 48u; // 1 -> view 8, 2 -> view 9
        outViewIdx = 7u + bank;
        outPassId = 5u + (faceIdx % 48u);
        return true;
    }
    return false;
}

[[nodiscard]] inline constexpr bool ShouldUpdateRenderJobHighestSortKey(uint32_t sortKey) noexcept {
    return (sortKey >> 28u) < kLocalShadowExtViewBank1;
}

// Hand Lantern player self-shadow exclusion constants & pure predicates (mirrored in
// `gpu/shim/bbport_dyn_shadow_policy.h` and cross-checked via `static_assert` in `bb_golden_engine.cpp`).
inline constexpr uint32_t kLocalShadowFlagHasPlayerPos = 1u << 0;
inline constexpr uint32_t kLocalShadowFlagHasPlayerTorch = 1u << 1;
inline constexpr uint32_t kLocalShadowFlagShadowBisectBypass = 1u << 2;
inline constexpr uint32_t kLocalShadowFlagForceLegacyMdi = 1u << 3;
inline constexpr uint32_t kLocalShadowFlagHasPlayerLantern = 1u << 4;

inline constexpr uint32_t kMaxNpcLanternCarriers = 4u;
inline constexpr uint32_t kMaxPlayerLanternExtraDispEntities = 24u;

[[nodiscard]] inline constexpr bool MatchesExtraCarrierDispEntity(
    uint64_t entityAddr, const uint64_t* extraDispEntities, uint32_t extraCount) noexcept {
    if (entityAddr == 0ULL || extraDispEntities == nullptr) {
        return false;
    }
    const uint32_t cnt = (extraCount <= kMaxPlayerLanternExtraDispEntities)
                             ? extraCount
                             : kMaxPlayerLanternExtraDispEntities;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (extraDispEntities[i] == entityAddr) {
            return true;
        }
    }
    return false;
}

inline constexpr float kHandLanternFaceMatchRadiusM = 0.35f;
inline constexpr float kHandLanternPlayerMaxHorizM = 0.55f;
inline constexpr float kHandLanternPlayerMinDyM = -0.35f;
inline constexpr float kHandLanternPlayerMaxDyM = 2.20f;
inline constexpr float kHandLanternPlayerMaxHalfExtentM = 1.50f;

[[nodiscard]] inline constexpr bool IsPointNearHandLanternPos(
    const float lightPos[3], const float lanternPos[3]) noexcept {
    const float dx = lightPos[0] - lanternPos[0];
    const float dy = lightPos[1] - lanternPos[1];
    const float dz = lightPos[2] - lanternPos[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    return d2 <= (kHandLanternFaceMatchRadiusM * kHandLanternFaceMatchRadiusM);
}

[[nodiscard]] inline constexpr bool IsHandLanternShadowFace(uint32_t tsFlags,
                                                            const float lightPos[3],
                                                            const float lanternPos[3]) noexcept {
    if ((tsFlags & kLocalShadowFlagHasPlayerLantern) == 0u) {
        return false;
    }
    return IsPointNearHandLanternPos(lightPos, lanternPos);
}

[[nodiscard]] inline constexpr bool IsCarrierSelfCasterAabbForHandLantern(
    uint64_t entityAddr, uint64_t carrierDispEntity, bool isMapOrObj, bool hasCarrierPos,
    const float carrierPos[3], const float aabbMin[3], const float aabbMax[3]) noexcept {
    if (carrierDispEntity != 0ULL && entityAddr == carrierDispEntity) {
        return true;
    }
    if (isMapOrObj || !hasCarrierPos) {
        return false;
    }
    const float ex = 0.5f * (aabbMax[0] - aabbMin[0]);
    const float ey = 0.5f * (aabbMax[1] - aabbMin[1]);
    const float ez = 0.5f * (aabbMax[2] - aabbMin[2]);
    if (ex < 0.0f || ey < 0.0f || ez < 0.0f) {
        return false;
    }
    if (ex > kHandLanternPlayerMaxHalfExtentM || ey > kHandLanternPlayerMaxHalfExtentM ||
        ez > kHandLanternPlayerMaxHalfExtentM) {
        return false;
    }
    const float cx = 0.5f * (aabbMin[0] + aabbMax[0]);
    const float cy = 0.5f * (aabbMin[1] + aabbMax[1]);
    const float cz = 0.5f * (aabbMin[2] + aabbMax[2]);
    const float dx = cx - carrierPos[0];
    const float dz = cz - carrierPos[2];
    const float dhSq = dx * dx + dz * dz;
    return (dhSq <= (kHandLanternPlayerMaxHorizM * kHandLanternPlayerMaxHorizM)) &&
           (cy >= carrierPos[1] + kHandLanternPlayerMinDyM) &&
           (cy <= carrierPos[1] + kHandLanternPlayerMaxDyM);
}

[[nodiscard]] inline constexpr bool IsPlayerSelfCasterAabbForHandLantern(
    uint64_t entityAddr, uint64_t playerDispEntity, bool isMapOrObj, bool hasPlayerPos,
    const float playerPos[3], const float aabbMin[3], const float aabbMax[3]) noexcept {
    return IsCarrierSelfCasterAabbForHandLantern(entityAddr, playerDispEntity, isMapOrObj,
                                                 hasPlayerPos, playerPos, aabbMin, aabbMax);
}

__attribute__((visibility("hidden"))) extern GxRtMixedSkipEntry g_rt_mixed_skip_table[kRtMixedSkipSlots];
// Per-pass-slot max subPass allowed for Render-Thread MixedMdi skipping (0 = disabled, 0x1e = Build static, 0x3e = Normal/CSM).
// Indexed via `ShadowPassSlotIndex(rtViewIdx, rtPassId)` (0..159) so parallel GXWorkers across
// viewIdx 0 / 8 / 9 never race with each other or G-Buffer (0x3e).
__attribute__((visibility("hidden"))) extern uint32_t g_rt_pass_mdi_max_subpass[kMaxShadowPassSlots];
__attribute__((visibility("hidden"))) extern uint32_t g_rt_mixed_cur_frame;
__attribute__((visibility("hidden"))) extern uint64_t g_rt_mixed_submeshes_skipped;

// Render-Thread Tier 2 Static G-Buffer MDI (`passId == 0x3e, viewIdx == 0, passMode == 0x0f`)
// per-submesh skip table strictly for Step 3.2 buckets `{Opaque1Layer (1), Opaque2LayerAlb (2)}`
// on `<Map` entities that have remaining non-Step-3.2 submeshes (never `<Obj`/`<Chr`).
__attribute__((visibility("hidden"))) extern GxRtMixedSkipEntry g_rt_gbuf_skip_table[kRtMixedSkipSlots];
__attribute__((visibility("hidden"))) extern uint32_t g_rt_gbuf_mdi_skip_armed;
__attribute__((visibility("hidden"))) extern uint32_t g_rt_gbuf_mdi_diag_enabled;
__attribute__((visibility("hidden"))) extern uint64_t g_cpu1_gbuf_submeshes_skipped;
__attribute__((visibility("hidden"))) extern uint64_t g_rt_gbuf_submeshes_skipped;
// Diagnostic breakdown for `sub_21cfb30` Tier 2 G-Buffer RT skip (passId == 0x3e, viewIdx == 0):
//   [0]=hit, [1]=miss, [2]=poison, [3]=notReady, [4]=stale, [5]=badPassMode, [6]=badMask, [7]=badPtr
__attribute__((visibility("hidden"))) extern uint64_t g_rt_gbuf_skip_diag[8];
// TPF placeholder-texture tracking & re-sync counters for Tier 2 G-Buffer MDI:
__attribute__((visibility("hidden"))) extern uint64_t g_gbuf_placeholder_ents_active;
__attribute__((visibility("hidden"))) extern uint64_t g_gbuf_placeholder_ents_total;
__attribute__((visibility("hidden"))) extern uint64_t g_gbuf_placeholder_resynced;

inline uint64_t RtSkipHashPtr(uintptr_t key) noexcept {
    uint64_t h = static_cast<uint64_t>(key);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

inline uint32_t RtSkipPackState(uint32_t total, uint32_t ready, uint32_t poisoned) noexcept {
    return (total & 0x7FFFu) | ((ready & 0x7FFFu) << 15u) | ((poisoned & 1u) << 30u);
}

inline bool RtSkipTableOnRegister(GxRtMixedSkipEntry* table, uintptr_t key, uint64_t maskLo,
                                  uint64_t maskHi, uint32_t curFrame,
                                  bool forbidMismatchPoison = false) noexcept {
    if (key <= 1u || (maskLo | maskHi) == 0ULL) {
        return false;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    int emptySlot = -1;
    int freeSlot = -1;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        const uint32_t idx = (base + probe) & mask;
        auto& e = table[idx];
        if (e.modelResPtr == key) {
            const uint32_t st = e.state;
            uint32_t total = st & 0x7FFFu;
            uint32_t ready = (st >> 15u) & 0x7FFFu;
            uint32_t poisoned = (st >> 30u) & 1u;
            // NEVER reset `total` back to 1 on frame-age staleness while live owners still hold
            // `total > 0`: a building outside the frustum for >64 frames still lives in `g_mdi_table`,
            // and dropping its ownership count would allow RT to skip its legacy draw when unready.
            if (total == 0u) {
                __atomic_store_n(&e.state, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&e.skipMaskLo, maskLo, __ATOMIC_RELAXED);
                __atomic_store_n(&e.skipMaskHi, maskHi, __ATOMIC_RELAXED);
                __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
                __atomic_store_n(&e.retireHoldFrame, 0u, __ATOMIC_RELAXED);
                __atomic_store_n(&e.state, RtSkipPackState(1u, 0u, 0u), __ATOMIC_RELEASE);
                return true;
            }
            if ((e.skipMaskLo | e.skipMaskHi) == 0ULL) {
                // Slot was created first by an unready placeholder owner; adopt real mask cleanly.
                __atomic_store_n(&e.skipMaskLo, maskLo, __ATOMIC_RELAXED);
                __atomic_store_n(&e.skipMaskHi, maskHi, __ATOMIC_RELAXED);
            } else if (e.skipMaskLo != maskLo || e.skipMaskHi != maskHi) {
                if (forbidMismatchPoison) {
                    // Caller (`gbufPureStep32`) already skips on CPU 1: refuse to poison an
                    // existing Mixed sibling sharing `modelRes` with a distinct `dispMask`.
                    return false;
                }
                poisoned = 1u;
            } else if (forbidMismatchPoison && poisoned != 0u) {
                return false;
            }
            if (total < 0x7FFEu) {
                ++total;
            }
            __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
            __atomic_store_n(&e.state, RtSkipPackState(total, ready, poisoned), __ATOMIC_RELEASE);
            return true;
        }
        if (e.modelResPtr == 0u || e.modelResPtr == 1u) {
            if (emptySlot < 0) {
                emptySlot = static_cast<int>(idx);
            }
            if (e.modelResPtr == 0u) {
                break;
            }
        } else if (freeSlot < 0 && (e.state & 0x7FFFu) == 0u) {
            freeSlot = static_cast<int>(idx);
        }
    }
    const int ins = (emptySlot >= 0) ? emptySlot : freeSlot;
    if (ins < 0) {
        return false;
    }
    auto& e = table[ins];
    __atomic_store_n(&e.state, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&e.modelResPtr, static_cast<uintptr_t>(1u), __ATOMIC_RELEASE);
    __atomic_store_n(&e.skipMaskLo, maskLo, __ATOMIC_RELAXED);
    __atomic_store_n(&e.skipMaskHi, maskHi, __ATOMIC_RELAXED);
    __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
    __atomic_store_n(&e.retireHoldFrame, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&e.state, RtSkipPackState(1u, 0u, 0u), __ATOMIC_RELEASE);
    __atomic_store_n(&e.modelResPtr, key, __ATOMIC_RELEASE);
    return true;
}

// Registers a placeholder/unready owner for `key` (`total += 1`, `ready` unchanged) so Render Thread
// NEVER skips legacy draws for `key` while any placeholder sibling exists — in EITHER registration
// order — yet cleanly recovers full MDI skip once the placeholder sibling retires/resyncs.
inline void RtSkipTableOnRegisterUnready(GxRtMixedSkipEntry* table, uintptr_t key,
                                         uint32_t curFrame) noexcept {
    if (key <= 1u) {
        return;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    int emptySlot = -1;
    int freeSlot = -1;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        const uint32_t idx = (base + probe) & mask;
        auto& e = table[idx];
        if (e.modelResPtr == key) {
            const uint32_t st = e.state;
            uint32_t total = st & 0x7FFFu;
            const uint32_t ready = (st >> 15u) & 0x7FFFu;
            const uint32_t poisoned = (st >> 30u) & 1u;
            if (total < 0x7FFEu) {
                ++total;
            }
            __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
            __atomic_store_n(&e.state, RtSkipPackState(total, ready, poisoned), __ATOMIC_RELEASE);
            return;
        }
        if (e.modelResPtr == 0u || e.modelResPtr == 1u) {
            if (emptySlot < 0) {
                emptySlot = static_cast<int>(idx);
            }
            if (e.modelResPtr == 0u) {
                break;
            }
        } else if (freeSlot < 0 && (e.state & 0x7FFFu) == 0u) {
            freeSlot = static_cast<int>(idx);
        }
    }
    const int ins = (emptySlot >= 0) ? emptySlot : freeSlot;
    if (ins < 0) {
        return;
    }
    auto& e = table[ins];
    __atomic_store_n(&e.state, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&e.modelResPtr, static_cast<uintptr_t>(1u), __ATOMIC_RELEASE);
    __atomic_store_n(&e.skipMaskLo, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&e.skipMaskHi, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
    __atomic_store_n(&e.retireHoldFrame, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&e.state, RtSkipPackState(1u, 0u, 0u), __ATOMIC_RELEASE);
    __atomic_store_n(&e.modelResPtr, key, __ATOMIC_RELEASE);
}

inline void RtSkipTableOnReady(GxRtMixedSkipEntry* table, uintptr_t key,
                               uint32_t curFrame) noexcept {
    if (key <= 1u) {
        return;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        auto& e = table[(base + probe) & mask];
        if (e.modelResPtr == 0u) {
            return;
        }
        if (e.modelResPtr == key) {
            const uint32_t st = e.state;
            const uint32_t total = st & 0x7FFFu;
            uint32_t ready = (st >> 15u) & 0x7FFFu;
            const uint32_t poisoned = (st >> 30u) & 1u;
            if (ready < total) {
                ++ready;
            }
            __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
            __atomic_store_n(&e.state, RtSkipPackState(total, ready, poisoned), __ATOMIC_RELEASE);
            return;
        }
    }
}

inline void RtSkipTableTouchFrame(GxRtMixedSkipEntry* table, uintptr_t key,
                                  uint32_t curFrame) noexcept {
    if (key <= 1u) {
        return;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        auto& e = table[(base + probe) & mask];
        if (e.modelResPtr == 0u) {
            return;
        }
        if (e.modelResPtr == key) {
            __atomic_store_n(&e.lastReadyFrame, curFrame, __ATOMIC_RELAXED);
            return;
        }
    }
}

inline void RtSkipTableOnRetire(GxRtMixedSkipEntry* table, uintptr_t key,
                                bool wasReadyPublished, uint32_t curFrame = 0u) noexcept {
    if (key <= 1u) {
        return;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        auto& e = table[(base + probe) & mask];
        if (e.modelResPtr == 0u) {
            return;
        }
        if (e.modelResPtr == key) {
            const uint32_t st = e.state;
            uint32_t total = st & 0x7FFFu;
            uint32_t ready = (st >> 15u) & 0x7FFFu;
            const uint32_t poisoned = (st >> 30u) & 1u;
            if (total > 0u) {
                --total;
            }
            if (wasReadyPublished && ready > 0u) {
                --ready;
            }
            if (ready > total) {
                ready = total;
            }
            if (total == 0u) {
                __atomic_store_n(&e.retireHoldFrame, 0u, __ATOMIC_RELAXED);
                __atomic_store_n(&e.state, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&e.modelResPtr, static_cast<uintptr_t>(1u), __ATOMIC_RELEASE);
            } else {
                // Shared `modelResPtr` 3-frame retire hold (refs #103): when one instance retires
                // back to Legacy while another ready sibling keeps `ready == total > 0`, hold
                // Render-Thread skipping for `curFrame..curFrame+3` so the retiring instance's
                // in-flight Legacy draw is NEVER skipped while MDI has already released it.
                if (curFrame != 0u) {
                    __atomic_store_n(&e.retireHoldFrame, curFrame, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&e.state, RtSkipPackState(total, ready, poisoned),
                                 __ATOMIC_RELEASE);
            }
            return;
        }
    }
}

inline void RtSkipTablePoisonIfPresent(GxRtMixedSkipEntry* table, uintptr_t key) noexcept {
    if (key <= 1u) {
        return;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        auto& e = table[(base + probe) & mask];
        if (e.modelResPtr == 0u) {
            return;
        }
        if (e.modelResPtr == key) {
            const uint32_t st = e.state;
            __atomic_store_n(&e.state, st | (1u << 30u), __ATOMIC_RELEASE);
            return;
        }
    }
}

inline bool LookupRtSkipTableAtFrame(const GxRtMixedSkipEntry* table,
                                     const void* modelRes,
                                     uint32_t curFrame,
                                     uint64_t& outMaskLo,
                                     uint64_t& outMaskHi,
                                     uint32_t* outDiagReason = nullptr) noexcept {
    if (outDiagReason) {
        *outDiagReason = 1u; // miss
    }
    const uintptr_t key = reinterpret_cast<uintptr_t>(modelRes);
    if (key <= 1u) {
        return false;
    }
    constexpr uint32_t mask = kRtMixedSkipSlots - 1u;
    const uint32_t base = static_cast<uint32_t>(RtSkipHashPtr(key)) & mask;
    for (uint32_t probe = 0u; probe < 32u; ++probe) {
        const auto& e = table[(base + probe) & mask];
        const uintptr_t cur = __atomic_load_n(&e.modelResPtr, __ATOMIC_ACQUIRE);
        if (cur == 0u) {
            return false;
        }
        if (cur == key) {
            const uint32_t st = __atomic_load_n(&e.state, __ATOMIC_ACQUIRE);
            const uint32_t total = st & 0x7FFFu;
            const uint32_t ready = (st >> 15u) & 0x7FFFu;
            const uint32_t poisoned = (st >> 30u) & 1u;
            const uint32_t lastF = __atomic_load_n(&e.lastReadyFrame, __ATOMIC_RELAXED);
            const uint32_t holdF = __atomic_load_n(&e.retireHoldFrame, __ATOMIC_ACQUIRE);
            const bool inRetireHold =
                (holdF != 0u) &&
                (static_cast<uint32_t>(curFrame - holdF) <= 3u ||
                 static_cast<uint32_t>(holdF - curFrame) <= 2u);
            const bool fresh = (static_cast<uint32_t>(curFrame - lastF) <= 32u) ||
                               (static_cast<uint32_t>(lastF - curFrame) <= 2u);
            if (poisoned == 0u && !inRetireHold && total > 0u && ready == total && fresh) {
                const uint64_t lo = __atomic_load_n(&e.skipMaskLo, __ATOMIC_RELAXED);
                const uint64_t hi = __atomic_load_n(&e.skipMaskHi, __ATOMIC_RELAXED);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&e.modelResPtr, __ATOMIC_RELAXED) == key &&
                    __atomic_load_n(&e.state, __ATOMIC_RELAXED) == st &&
                    __atomic_load_n(&e.retireHoldFrame, __ATOMIC_RELAXED) == holdF) {
                    outMaskLo = lo;
                    outMaskHi = hi;
                    if ((lo | hi) != 0ULL) {
                        if (outDiagReason) {
                            *outDiagReason = 0u; // hit
                        }
                        return true;
                    }
                    return false;
                }
            }
            if (outDiagReason) {
                if (poisoned != 0u) {
                    *outDiagReason = 2u; // poison
                } else if (total == 0u || ready != total || inRetireHold) {
                    *outDiagReason = 3u; // notReady
                } else if (!fresh) {
                    *outDiagReason = 4u; // stale
                }
            }
            return false;
        }
    }
    return false;
}

inline bool LookupRtSkipTableLockFree(const GxRtMixedSkipEntry* table,
                                      const void* modelRes,
                                      uint64_t& outMaskLo,
                                      uint64_t& outMaskHi,
                                      uint32_t* outDiagReason = nullptr) noexcept {
    const uint32_t curFrame = __atomic_load_n(&g_rt_mixed_cur_frame, __ATOMIC_RELAXED);
    return LookupRtSkipTableAtFrame(table, modelRes, curFrame, outMaskLo, outMaskHi,
                                    outDiagReason);
}

inline bool LookupRtMixedSkipLockFree(const void* modelRes,
                                      uint64_t& outMaskLo,
                                      uint64_t& outMaskHi) noexcept {
    return LookupRtSkipTableLockFree(g_rt_mixed_skip_table, modelRes, outMaskLo, outMaskHi);
}

inline bool LookupRtGbufSkipLockFree(const void* modelRes,
                                     uint64_t& outMaskLo,
                                     uint64_t& outMaskHi,
                                     uint32_t* outDiagReason = nullptr) noexcept {
    return LookupRtSkipTableLockFree(g_rt_gbuf_skip_table, modelRes, outMaskLo, outMaskHi,
                                     outDiagReason);
}

// Lock-free seqlock snapshot of true PS CB9 (`lightEnvCBufferData[12]` & `[40..43]`),
// published once per frame in `GXFeedBackBlurRenderPass.cpp:634` right when uploading
// `pEnvCBuffer = *(pSubMgr6070 + 0x290)` and read in `bb_gx_emit_gbuf_mdi_draw`.
struct GparamCb9Cache {
    uint32_t seq;
    uint32_t valid;
    float    global_spec_scale;
    float    lm_pow_min;
    float    lm_dir_bias;
    float    lm_pow_exp;
    float    lm_int_scale;
    uint32_t pad0;
};

__attribute__((visibility("hidden"))) extern GparamCb9Cache g_last_gparam_cb9;

// Captured on CPU 1 right before `sub_22a0a30` for the primary main scene view
// (`passId == 0x3eu && !isChildView`): exact `velWrap` (`*(viewBytes+0xd10)`) and
// `halfDepth` (`*(viewBytes+0xd20)`) target objects (nullptr when Pass 0x2e is inactive).
// Accessed strictly via `__atomic_store_n(..., __ATOMIC_RELEASE)` / `__atomic_load_n(..., __ATOMIC_ACQUIRE)`.
__attribute__((visibility("hidden"))) extern const void* g_main_scene_vel_rtv;
__attribute__((visibility("hidden"))) extern const void* g_main_scene_vel_dsv;

static inline void PublishGparamCb9(float globalSpecScale, float lmPowMin, float lmDirBias,
                                    float lmPowExp, float lmIntScale) noexcept {
    const uint32_t s = __atomic_load_n(&g_last_gparam_cb9.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_gparam_cb9.seq, s + 1u, __ATOMIC_RELEASE);
    g_last_gparam_cb9.global_spec_scale = globalSpecScale;
    g_last_gparam_cb9.lm_pow_min = lmPowMin;
    g_last_gparam_cb9.lm_dir_bias = lmDirBias;
    g_last_gparam_cb9.lm_pow_exp = lmPowExp;
    g_last_gparam_cb9.lm_int_scale = lmIntScale;
    __atomic_store_n(&g_last_gparam_cb9.valid, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_gparam_cb9.seq, s + 2u, __ATOMIC_RELEASE);
}

static inline void ReadGparamCb9(float& outSpecScale, float outLm[4]) noexcept {
    outSpecScale = 1.0f;
    outLm[0] = 0.5f;
    outLm[1] = 0.0f;
    outLm[2] = 1.25f;
    outLm[3] = 1.0f;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t s0 = __atomic_load_n(&g_last_gparam_cb9.seq, __ATOMIC_ACQUIRE);
        if ((s0 & 1u) != 0u) {
            continue;
        }
        if (__atomic_load_n(&g_last_gparam_cb9.valid, __ATOMIC_RELAXED) == 0u) {
            return;
        }
        const float ss = g_last_gparam_cb9.global_spec_scale;
        const float l0 = g_last_gparam_cb9.lm_pow_min;
        const float l1 = g_last_gparam_cb9.lm_dir_bias;
        const float l2 = g_last_gparam_cb9.lm_pow_exp;
        const float l3 = g_last_gparam_cb9.lm_int_scale;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_last_gparam_cb9.seq, __ATOMIC_RELAXED) == s0) {
            outSpecScale = ss;
            outLm[0] = l0;
            outLm[1] = l1;
            outLm[2] = l2;
            outLm[3] = l3;
            return;
        }
    }
}

static inline bool U16ContainsAscii(const char16_t* s, size_t len, const char* needle) noexcept {
    if (!s || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = 0u;
    while (needle[nlen] != '\0') {
        ++nlen;
    }
    if (nlen == 0u || nlen > len) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= len; ++i) {
        bool ok = true;
        for (size_t j = 0u; j < nlen; ++j) {
            if (s[i + j] != static_cast<char16_t>(static_cast<uint8_t>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return true;
        }
    }
    return false;
}

// Classifies a FLVER2 `.spx` shader stem into a Tier 2 Static G-Buffer MDI PSO bucket:
//   - `1` (`Opaque1Layer`): strictly `ColDifSpcBump` + `DOL` + !cutout (`ps_bb10e440_gbuf`)
//   - `2` (`Opaque2LayerAlb`): strictly `ColDifSpcBump` + `DirtMask` + `DOL` + !cutout + valid UV1 (`ps_8aba0ecd_gbuf`)
//   - `3` (`Opaque2LayerFull`): strictly `ColDifSpcBump` + `MulMask` + `DOL` + !cutout + valid UV0/UV1/Tan1 (`ps_dbb222eb` / `vs_c829ee58`)
//   - `4` (`AlphaCutout1L`): strictly `ColDifSpcBump` + `DOL` + cutout (`ps_1c3953c6_gbuf`)
// Non-Mask `ColDifSpcBumpMulDOL` (stride=40, uv1Fmt=38, vertex-alpha blend without blend mask)
// and `Ibl`, `Detail`, `GI`, `Env`, `FRPG_`, or non-`DOL` materials fall back cleanly (`fb=1`).
// Cutout on 2-layer `DirtMask`/`MulMask` falls back (`fb=2`, AlphaOrTranslucent) because 2L PSOs
// enable `early_fragment_tests` without discard.
static inline void ClassifyFlverSpxGbufBucket(const char16_t* spx, size_t slen,
                                              bool attrsValidFor2LAlb,
                                              bool attrsValidFor2LFull,
                                              uint16_t uv1Offset,
                                              bool isCutout, uint8_t& outBucket,
                                              uint8_t& outFbReason,
                                              uint8_t& outFlagsExtra) noexcept {
    outBucket = 0u;
    outFbReason = 1u; // UnsupportedSpx
    outFlagsExtra = 0u;
    if (!spx || slen == 0u) {
        return;
    }
    const bool isSpecial =
        U16ContainsAscii(spx, slen, "Grass") || U16ContainsAscii(spx, slen, "Cloth") ||
        U16ContainsAscii(spx, slen, "Water") || U16ContainsAscii(spx, slen, "Displacement") ||
        U16ContainsAscii(spx, slen, "SOPos") || U16ContainsAscii(spx, slen, "Hair") ||
        U16ContainsAscii(spx, slen, "Snow") || U16ContainsAscii(spx, slen, "Pom") ||
        U16ContainsAscii(spx, slen, "Emi") || U16ContainsAscii(spx, slen, "Glow") ||
        U16ContainsAscii(spx, slen, "Bloody") || U16ContainsAscii(spx, slen, "Ghost") ||
        U16ContainsAscii(spx, slen, "Eye") || U16ContainsAscii(spx, slen, "SSS") ||
        U16ContainsAscii(spx, slen, "Skin") || U16ContainsAscii(spx, slen, "TrIbl") ||
        U16ContainsAscii(spx, slen, "Ibl") || U16ContainsAscii(spx, slen, "Detail") ||
        U16ContainsAscii(spx, slen, "GI") || U16ContainsAscii(spx, slen, "Env") ||
        U16ContainsAscii(spx, slen, "FRPG_");
    if (isSpecial || !U16ContainsAscii(spx, slen, "ColDifSpcBump")) {
        outFbReason = 1u; // UnsupportedSpx
        return;
    }
    const bool hasDol = U16ContainsAscii(spx, slen, "DOL");
    if (hasDol) {
        outFlagsExtra |= 1u; // HasLightmap
    }
    if (uv1Offset != 0xFFFFu) {
        outFlagsExtra |= 8u; // HasUV1
    }
    if (U16ContainsAscii(spx, slen, "DirtMask")) {
        if (!hasDol) {
            outFbReason = 1u; // UnsupportedSpx (2LAlb MDI implements DOL contract)
        } else if (isCutout) {
            outFbReason = 2u; // AlphaOrTranslucent (2LAlb PSO uses early_fragment_tests)
        } else if (attrsValidFor2LAlb) {
            outFlagsExtra |= 4u; // TwoLayer
            outBucket = 2u;      // GbufPsoBucket::Opaque2LayerAlb
            outFbReason = 0u;
        } else {
            outFbReason = 5u; // MissingAttrs (requires packed s16 UV1)
        }
    } else if (U16ContainsAscii(spx, slen, "Mul")) {
        if (!hasDol || !U16ContainsAscii(spx, slen, "MulMask")) {
            // Strictly restrict bucket 3 to `ColDifSpcBumpMulMaskDOL` (`ps_dbb222eb` / `vs_c829ee58`);
            // non-Mask `ColDifSpcBumpMulDOL` uses stride=40 / uv1Fmt=38 with no blend mask texture.
            outFbReason = 1u; // UnsupportedSpx
        } else if (isCutout) {
            outFbReason = 2u; // AlphaOrTranslucent (2LFull PSO uses early_fragment_tests)
        } else if (attrsValidFor2LFull) {
            outFlagsExtra |= 4u; // TwoLayer
            outBucket = 3u;      // GbufPsoBucket::Opaque2LayerFull
            outFbReason = 0u;
        } else {
            outFbReason = 5u; // MissingAttrs (requires fmt=14 UV0/UV1 + fmt=30 Tan1)
        }
    } else if (!hasDol) {
        outFbReason = 1u; // UnsupportedSpx (1L/Cutout1L MDI implements DOL contract)
    } else {
        outBucket = isCutout ? 4u : 1u; // Cutout1L or Opaque1Layer
        outFbReason = 0u;
    }
}

// Decouples Tier 2 G-Buffer CPU 1 early-skip purity (`gbufPureAll`) from Tier 1 ShadowMDI purity
// (`cls == 1`): static `<Map` entities composed 100% of `{1L, 2LAlb, 2LFull, Cutout1L}` submeshes
// (e.g., foliage/grate walls with `Cutout1L` that stay `Mixed`/`Fallback` for ShadowMDI) still get
// full CPU 1 early-skip in pass `0x3e` whenever `gbufFallbackSubCount == 0`.
[[nodiscard]] static inline bool ComputeEntityGbufPureAll(
    bool hasPlaceholderTex, bool isObj, uint32_t dispModelCnt,
    uint32_t gbufFallbackSubCount, uint64_t gbufMaskLo, uint64_t gbufMaskHi,
    uint8_t gbufBucketMask) noexcept {
    (void)dispModelCnt;
    return !hasPlaceholderTex && !isObj &&
           (gbufFallbackSubCount == 0u) &&
           ((gbufMaskLo | gbufMaskHi) != 0ULL) &&
           ((gbufBucketMask & static_cast<uint8_t>(~0x1Eu)) == 0u);
}

static constexpr uint64_t kModelTexVaHashSeed = 0xcbf29ce484222325ULL;

static inline uint64_t MixGbufTexVaHashStep(uint64_t h, uint32_t subIdx, uint64_t diff0Va,
                                            uint64_t norm0Va, uint64_t diff1Va = 0ULL,
                                            uint64_t spec0Va = 0ULL, uint64_t shin0Va = 0ULL,
                                            uint64_t maskVa = 0ULL, uint64_t norm1Va = 0ULL,
                                            uint64_t spec1Va = 0ULL, uint64_t shin1Va = 0ULL) noexcept {
    auto mix = [](uint64_t v) noexcept -> uint64_t {
        v ^= v >> 30u;
        v *= 0xbf58476d1ce4e5b9ULL;
        v ^= v >> 27u;
        v *= 0x94d049bb133111ebULL;
        v ^= v >> 31u;
        return v;
    };
    h ^= mix(static_cast<uint64_t>(subIdx) + 0x9e3779b97f4a7c15ULL);
    h = (h * 0x100000001b3ULL) ^ mix(diff0Va);
    h = (h * 0x100000001b3ULL) ^ mix(norm0Va);
    h = (h * 0x100000001b3ULL) ^ mix(diff1Va);
    if (spec0Va != 0ULL || shin0Va != 0ULL || maskVa != 0ULL) {
        h = (h * 0x100000001b3ULL) ^ mix(spec0Va);
        h = (h * 0x100000001b3ULL) ^ mix(shin0Va);
        h = (h * 0x100000001b3ULL) ^ mix(maskVa);
    }
    if (norm1Va != 0ULL || spec1Va != 0ULL || shin1Va != 0ULL) {
        h = (h * 0x100000001b3ULL) ^ mix(norm1Va);
        h = (h * 0x100000001b3ULL) ^ mix(spec1Va);
        h = (h * 0x100000001b3ULL) ^ mix(shin1Va);
    }
    return (h != 0ULL) ? h : 1ULL;
}

static constexpr uint64_t MixGbufDolStateHash(uint8_t flagD0, uint8_t flagD1,
                                              uint64_t dol1Va, uint64_t dol2Va,
                                              const float lmUv[4],
                                              const float lmTint[3]) noexcept {
    auto mix = [](uint64_t v) noexcept -> uint64_t {
        v ^= v >> 30u;
        v *= 0xbf58476d1ce4e5b9ULL;
        v ^= v >> 27u;
        v *= 0x94d049bb133111ebULL;
        v ^= v >> 31u;
        return v;
    };
    const uint64_t flagsWord =
        static_cast<uint64_t>(flagD0) | (static_cast<uint64_t>(flagD1) << 8u);
    uint64_t h = kModelTexVaHashSeed ^ mix(flagsWord + 0x9e3779b97f4a7c15ULL);
    h = (h * 0x100000001b3ULL) ^ mix(dol1Va);
    h = (h * 0x100000001b3ULL) ^ mix(dol2Va);
    if (lmUv != nullptr) {
        const uint64_t uv01 = static_cast<uint64_t>(std::bit_cast<uint32_t>(lmUv[0])) |
                              (static_cast<uint64_t>(std::bit_cast<uint32_t>(lmUv[1])) << 32u);
        const uint64_t uv23 = static_cast<uint64_t>(std::bit_cast<uint32_t>(lmUv[2])) |
                              (static_cast<uint64_t>(std::bit_cast<uint32_t>(lmUv[3])) << 32u);
        h = (h * 0x100000001b3ULL) ^ mix(uv01);
        h = (h * 0x100000001b3ULL) ^ mix(uv23);
    }
    if (lmTint != nullptr) {
        const uint64_t t01 = static_cast<uint64_t>(std::bit_cast<uint32_t>(lmTint[0])) |
                             (static_cast<uint64_t>(std::bit_cast<uint32_t>(lmTint[1])) << 32u);
        const uint64_t t2 = static_cast<uint64_t>(std::bit_cast<uint32_t>(lmTint[2]));
        h = (h * 0x100000001b3ULL) ^ mix(t01);
        h = (h * 0x100000001b3ULL) ^ mix(t2);
    }
    return (h != 0ULL) ? h : 1ULL;
}

static constexpr bool IsDolPlaceholderVa(uint8_t flagD1, uint64_t dol1Va, uint64_t dol2Va,
                                         uint64_t defaultTexVa) noexcept {
    if (flagD1 != 0u) {
        return false;
    }
    if (dol1Va == 0ULL || dol2Va == 0ULL) {
        return true;
    }
    return (defaultTexVa != 0ULL) &&
           (dol1Va == defaultTexVa || dol2Va == defaultTexVa);
}

// Stage 3 Phase B (Step 3.2A): Plain-data per-view descriptor matching `Vulkan::GpuSkinShadowViewDesc`.
struct GxGpuSkinShadowViewDesc {
    float vp_row0[4]{};
    float vp_row1[4]{};
    float vp_row2[4]{};
    float vp_row3[4]{};
    float eye_inv_far[4]{};
    float depth_bias_const{0.0f};
    float depth_bias_slope{0.0f};
    uint32_t viewport_dim{0u};
    uint32_t pass_id{0u};
    uint32_t cascade_idx{0u};
    uint32_t kind{0u}; // 0 = LocalShadow, 1 = CsmLive, 2 = CsmDynAtlas
};
static_assert(sizeof(GxGpuSkinShadowViewDesc) == 104u, "GxGpuSkinShadowViewDesc ABI match");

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
// Emits Op::ShadowMdiDraw on the active render-thread GNM context.
__attribute__((visibility("hidden"))) void bb_gx_emit_shadow_mdi_draw(void* pRenderCtx, uint64_t packedBatchView, uint64_t packedDimFlags) noexcept;
// Phase 2B (CSM GPU-Driven MDI):
// Returns the exact 64-bit visitor drawMask captured synchronously in sub_2295500 for cascade `c`.
__attribute__((visibility("hidden"))) uint64_t bb_gx_get_csm_last_vis_mask(uint32_t cascadeIdx) noexcept;
// CPU 1 read-only cascade matrix solver (`sub_eb0f00` twin of `sub_eb0d90`): computes bit-identical
// `lightView` & `lightProj` from CPU-1-owned `cascadeConfigs[c]` + immutable projector dims without
// racing against CPU 2 `sub_eacb30 op=0`.
__attribute__((visibility("hidden"))) bool bb_gx_compute_csm_cascade_matrices(
    const void* pCsmMgr, const uint8_t* passCtx, const float lightDirArr[4], uint32_t cascadeIdx,
    float outView[4][4], float outProj[4][4]) noexcept;
// CPU 1 batched CSM shadow view enqueue (pass_kind=1): coalesces all active cascades (Q0..Q3) of
// a frame into 1 deterministic `shadow_cull.comp` dispatch before CPU 2 begins replaying passId=1.
__attribute__((visibility("hidden"))) bool bb_gx_enqueue_csm_shadow_mdi_view(
    uint32_t csmFrameId, const void* pCsmMgr, const float lightView[4][4],
    const float lightProj[4][4], uint32_t cascadeIdx, uint64_t visMask64,
    uint32_t* outBatchId, uint32_t* outViewIdx) noexcept;
// Render-thread (CPU 1) serial barrier at end of static shadow subPass (0x1f,0 / 0x3f,0): disables
// Render-Thread MixedMdi opaque-submesh skipping and flushes skipped submesh telemetry to GPU registry.
__attribute__((visibility("hidden"))) void bb_gx_end_shadow_mdi_skip(void* pRenderCtx, uint64_t unused0, uint64_t unused1) noexcept;
// Synchronously flushes passCtx->InstancingManager into passCtx with optional subPass range remap.
__attribute__((visibility("hidden"))) bool bb_gx_flush_instancing_sync(void* pInstMgr, uint8_t* passCtx, uint32_t subPassMin, uint32_t subPassMax) noexcept;
// Per-frame tick called once from main scene view (passId == 0x3eu) so indoor rigid-Obj tracking advances even when CSM is inactive.
__attribute__((visibility("hidden"))) void bb_gx_tick_local_shadow_frame() noexcept;
// Shared helper reading the active 256-bit Map DrawGroup mask (StageRend +0x4e0 | observed area masks).
__attribute__((visibility("hidden"))) uint32_t bb_gx_fill_active_draw_group(uint32_t outDg[8]) noexcept;
// Shared helper reading sealed Bloodborne LodManager main-camera LOD parameters
// (`0x1d41d82..0x1d41dfe`, `0x2291c30`): StageRend+0x50+0x80 (eye), +0x150 (camDistScale),
// and `*(int32_t*)0x5587d20` (globalLodBias). Returns true if main camera position is valid.
__attribute__((visibility("hidden"))) bool bb_gx_read_main_cam_lod_params(
    float outCamPos[3], float& outCamDistScale, int32_t& outGlobalLodBias) noexcept;
// Tier 2 Static G-Buffer MDI Render-Thread callback at main scene (passId=0x3e, subPass=4, phase=1):
// captures live Camera CB (+0x15d0), true PS CB9 (g_last_gparam_cb9), default tint CB, frustum planes,
// and emits Op::GbufMdiDraw (deferred on CPU 3 until the first 6-MRT G-Buffer draw of pass 0x3e).
__attribute__((visibility("hidden"))) void bb_gx_emit_gbuf_mdi_draw(void* pRenderCtx, uint64_t visMask64, uint64_t packedFrameFlags) noexcept;
// Stage 2 (v1.3.8): Render-Thread callback at main scene (passId=0x3e, subPass=0x0e, phase=0x01)
// emitting `DirectVk::Op::ClusteredLightBind(snapSeq)` right before the frame's `LightAcc` draws.
__attribute__((visibility("hidden"))) void bb_gx_emit_clustered_light_bind(void* pRenderCtx, uint64_t snapSeq, uint64_t unused) noexcept;
// Stage 3 (v1.3.8): Serial pre-frame Render-Thread callback at (viewIdx=0, passId=0, subPass=0,
// phase=1) emitting `DirectVk::Op::GpuSkinningDispatch(snapSeq)` BEFORE Shadows, G-Buffer & MV.
__attribute__((visibility("hidden"))) void bb_gx_emit_gpu_skinning_dispatch(void* pRenderCtx, uint64_t snapSeq, uint64_t unused) noexcept;
// Stage 3 Phase B (Step 3.2A): Serial Render-Thread callback emitting `DirectVk::Op::SkinShadowMdiDraw`.
__attribute__((visibility("hidden"))) void bb_gx_emit_skin_shadow_mdi_draw(void* pRenderCtx, uint64_t snapSeq, uint64_t packedViewFlags) noexcept;
// Stage 3 Phase B (Step 3.2B-2): Serial Render-Thread callback at (viewIdx=0, passId=0x3e, subPass=4,
// phase=1) submitting live camera + PS CB9 + post-0x2219540 LightEnvTable and emitting `SkinGbufMdiDraw`.
__attribute__((visibility("hidden"))) void bb_gx_emit_skin_gbuf_mdi_draw(void* pRenderCtx, uint64_t snapSeq, uint64_t flags) noexcept;
// Stage 3 Phase B (Step 3.2D): Serial Render-Thread callback at (viewIdx=0, passId=0x3e,
// subPass=0x2f, phase=1) submitting live camera CB and emitting `SkinVelMdiDraw` (independent of SkinGbuf).
__attribute__((visibility("hidden"))) void bb_gx_emit_skin_vel_mdi_draw(void* pRenderCtx, uint64_t snapSeq, uint64_t flags) noexcept;
// Resolves per-frame compacted `LightEnvTable` indices (`0..223`, `0xFF` = static fallback when
// `uniqueCnt == 0`) + 2-bit source tags (`0=dir, 1=ex, 2=k0, 3=miss`) for all live static G-Buffer
// MDI entities. `outStats7` = `{active, resolved, sample_id, fb_exact, fb_k0, miss, unique_cnt}`.
__attribute__((visibility("hidden"))) uint32_t bb_gx_resolve_gbuf_live_mat_ids(
    uint32_t frameId, uint8_t* outIds, uint8_t* outSrcs, uint32_t maxIds,
    uint32_t outStats7[7]) noexcept;
// Phase 1 (144-face extended local shadows): rotates already-sorted extended local-shadow
// GXRenderJobEntry jobs (`viewIdx in {8, 9}`, `passId in [5..0x34]`) right before
// `sortKey >= 0x0D400000u` (passId 0x35 reflections / 0x3d CSM / 0x3e main scene).
__attribute__((visibility("hidden"))) void bb_gx_rotate_ext_local_shadow_jobs(
    void* firstEntry, int64_t count) noexcept;
#if defined(_WIN32) || defined(GX_TARGET_WINDOWS_MINGW)
// Opens an accelerated DOL1/DOL2 d30 lightmap change-detection burst window (SysV ABI for
// cross-ABI Win64 host -> COFF64 dantelion_gx calls after Moon Phase / TimeZone reloads).
__attribute__((visibility("hidden"))) void __attribute__((sysv_abi))
bb_gx_note_dol_stream_burst(uint32_t frames) noexcept;
#else
// Opens an accelerated DOL1/DOL2 d30 lightmap change-detection burst window after Moon Phase /
// TimeZone reloads so async .btab lightmap swaps update G-Buffer MDI without full-map stalls.
__attribute__((visibility("hidden"))) void bb_gx_note_dol_stream_burst(uint32_t frames) noexcept;
#endif
}
