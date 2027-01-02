// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 (v1.3.8): GPU Compute Skinning + Dynamic/Skinned MDI — Phase A (`VkGpuSkinningPass`).

#include "render/vk_gpu_skinning.h"
#include "render/bb_draw_bisect.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include <xxhash.h>

#include "bbgpu/shaders/gpu_skinning_comp.h"
#include "bbgpu/shaders/shadow_mdi_pcss_frag.h"
#include "bbgpu/shaders/shadow_mdi_vsm_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_cutout_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_cutout_mv_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_mv_vert.h"
#include "bbgpu/shaders/skin_gbuf_mdi_opaque_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_opaque_mv_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_vert.h"
#include "bbgpu/shaders/skin_shadow_cutout_csm_frag.h"
#include "bbgpu/shaders/skin_shadow_cutout_mdi_vert.h"
#include "bbgpu/shaders/skin_shadow_cutout_pcss_frag.h"
#include "bbgpu/shaders/skin_shadow_cutout_vsm_frag.h"
#include "bbgpu/shaders/skin_shadow_mdi_vert.h"
#include "bbgpu/shaders/skin_vel_mdi_frag.h"
#include "bbgpu/shaders/skin_vel_mdi_vert.h"
#include "buffers/buffer_cache.h"
#include "buffers/direct_buffers.h"
#include "gcn/sharps.h"
#include "render/dynamic_state.h"
#include "render/gcn_to_vk.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/static_mesh_registry_types.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gbuf_mdi.h"
#include "render/vk_obj_vel_cull.h"
#include "render/vk_gpu_profiler.h"
#include "shader/resource.h"
#include "shim/bbport_guest_hooks.h"
#include "shim/bbport_portrait_remaster.h"
#include "shim/bbport_settings.h"
#include "textures/image.h"
#include "textures/image_view.h"
#include "textures/texture_cache.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

// ============================================================================
// Sealed Bloodborne GXModelMeshResource / VbEntry / Layout / SkinCache Offsets
// (Class-agnostic: NEVER dereferences caller-specific `obj` fields in `0x224df10`!)
// ============================================================================
constexpr std::size_t kModelResBoneCountOffset = 0x1cu;
constexpr std::size_t kModelResMeshCountOffset = 0xa0u;
constexpr std::size_t kModelResMeshTableOffset = 0xa8u;
constexpr std::size_t kModelResLodBitmaskOffset = 0xb4u;
constexpr std::size_t kModelResIbTableOffset = 0x138u;
constexpr std::size_t kModelResVbTableOffset = 0x170u;
constexpr std::size_t kModelResLayoutCountOffset = 0x190u;
constexpr std::size_t kModelResLayoutTableOffset = 0x198u;
constexpr std::size_t kModelResIsGlobalBoneOffset = 0x200u;
constexpr std::size_t kModelResMaxLodOffset = 0x204u;
constexpr std::size_t kModelResMatTableOffset = 0x220u;
constexpr std::size_t kModelResMatTableEndOffset = 0x228u;
constexpr std::size_t kModelResLayer24FlagOffset = 0x250u;
constexpr std::size_t kModelResGpuReadyOffset = 0x2ccu;

constexpr std::size_t kMeshEntryStride = 0x48u;
constexpr std::size_t kMeshEntryMatIndexOffset = 0x00u;
constexpr std::size_t kMeshEntryGroupSubIdxOffset = 0x02u; // u16 cloth/submesh slot (0xfd4769)
// True per-submesh skinning flags (`eboot.bin` `0x21d10b1`/`0x21d10de`, `gx_csm_shadow_layout.h:324,328`):
//   - `me[0x04] != 0` (`kMeshEntryHasInvBindOffset` = FLVER2 `Mesh::dynamic`), OR
//   - `*(u16*)(me + 0x18) != 0` (`kMeshEntryPaletteCountOffset` = bone palette count).
// IMPORTANT: Do NOT filter skinned submeshes by `resolvedMat[0x1d]` (`flverMat[0xa5]`)!
// Per `eboot.bin` `0x21d0735` vs `0x21d0809`, `mat[0x1d]` only selects dual-SRV bone binding
// (`vtbl[+0x40/+0x48]`, mostly cloth/special materials), while standard skinned characters,
// mobs, and Hunter armor have `mat[0x1d] == 0 && mat[0x2c] == 0` and bind the regular bone CB
// (`*(skin_cache + 0x08)[cur_slot]` via `vtbl[+0x30/+0x38]`).
constexpr std::size_t kMeshEntryHasInvBindOffset = kGpuSkinMeshEntryHasInvBindOffset;
constexpr std::size_t kMeshEntryFlagsOffset = 0x10u;
constexpr std::size_t kMeshEntryLodMaskOffset = 0x14u;
constexpr std::size_t kMeshEntryPaletteCountOffset = kGpuSkinMeshEntryPaletteCountOffset;
constexpr std::size_t kMeshEntryNumIbsOffset = 0x28u;
constexpr std::size_t kMeshEntryNumVbsOffset = 0x2au;
constexpr std::size_t kMeshEntryIbIdxArrOffset = 0x30u;
constexpr std::size_t kMeshEntryVbIdxArrOffset = 0x38u;

constexpr std::size_t kIbEntryStride = 0x20u;
constexpr std::size_t kIbEntryFlagsOffset = 0x00u;
constexpr std::size_t kIbEntryTopologyOffset = 0x04u;
constexpr std::size_t kIbEntryFormatOffset = 0x08u;
constexpr std::size_t kIbEntryCullModeOffset = 0x0cu;
constexpr std::size_t kIbEntryIndexCountOffset = 0x10u;
constexpr std::size_t kIbEntrySubStartIdxOffset = 0x14u;
constexpr std::size_t kIbEntryWrapperPtrOffset = 0x18u;
constexpr std::size_t kIbWrapperBaseStartIdxOffset = 0x08u;
constexpr std::size_t kIbWrapperGpuBufObjOffset = 0x10u;

constexpr std::size_t kVbEntryStride = 0x90u;
constexpr std::size_t kVbEntryLayoutIdxOffset = 0x64u;
constexpr std::size_t kVbEntryVertexStrideOffset = 0x68u;
constexpr std::size_t kVbEntryBaseVertexOffset = 0x6cu;
constexpr std::size_t kVbEntryGpuBufObjOffset = 0x70u;
constexpr std::size_t kVbEntryByteOffsetOffset = 0x78u;
constexpr std::size_t kVbEntryVertexCountOffset = 0x7cu;

constexpr std::size_t kBufferLayoutEntryStride = 0x18u;
constexpr std::size_t kBufferLayoutElemArrayOffset = 0x00u;
constexpr std::size_t kBufferLayoutElemCountOffset = 0x08u;
constexpr std::size_t kVertexElemStride = 0x1cu;
constexpr std::size_t kVertexElemSemanticOffset = 0x00u;
constexpr std::size_t kVertexElemSemIdxOffset = 0x04u;
constexpr std::size_t kVertexElemFormatOffset = 0x08u;
constexpr std::size_t kVertexElemByteOffsetOffset = 0x10u;

constexpr std::size_t kRefBufGpuBaseAddrOffset = 0x20u;
constexpr std::size_t kRefBufRequestedSizeOffset = 0x2cu;
constexpr std::size_t kRefBufIsMutableVbOffset = 0x40u;

constexpr std::size_t kResolvedMatDispMaskOffset = 0x08u;
constexpr std::size_t kResolvedMatFlagsOffset = 0x18u;
constexpr std::size_t kResolvedMatStencilBit2Offset = 0x25u;
constexpr std::size_t kResolvedMatStencilBit4Offset = 0x29u;
constexpr std::size_t kResolvedMatIsTessellatedOffset = 0x30u; // uint8_t (GX04/GX90 HS+DS tessellation; eboot 0x0e5826f)
constexpr std::size_t kResolvedMatShaderMgrOffset = 0x80u;
constexpr std::size_t kResolvedMatFlverMatPtrOffset = 0x88u;
constexpr std::size_t kResolvedMatTexBeginOffset = 0xb8u;
constexpr std::size_t kResolvedMatTexEndOffset = 0xc0u;
constexpr std::size_t kMatTexEntryStride = 0x38u;
constexpr std::size_t kMatTexEntrySlotOffset = 0x00u;
constexpr std::size_t kMatTexEntrySlotObjOffset = 0x08u;
constexpr std::size_t kMatTexEntryTypeOffset = 0x10u;
constexpr std::size_t kMatTexEntryUvScaleXOffset = 0x14u;
constexpr std::size_t kMatTexEntryUvScaleYOffset = 0x18u;
constexpr std::size_t kMatTexEntryWrapUOffset = 0x1cu;
constexpr std::size_t kMatTexEntryWrapVOffset = 0x1du;
constexpr std::size_t kMatTexEntrySemNameOffset = 0x20u;
constexpr std::size_t kMatTexEntryOvrKeyOffset = 0x28u;
constexpr u64 kVmaVtblCgShaderResourceView = 0x0535f460ULL;
constexpr std::size_t kCgSrvTSharpOffset = 0x10u;
constexpr std::size_t kFlverMatSpxStrDataOffset = 0x58u;
constexpr std::size_t kFlverMatSpxStrLenOffset = 0x68u;
constexpr std::size_t kFlverMatSpxStrCapOffset = 0x70u;
constexpr std::size_t kFlverMatAlphaTestFlagOffset = 0x8cu;
constexpr std::size_t kFlverMatNoShadowRecvOffset = 0x90u;
constexpr std::size_t kFlverMatActiveParamBeginOffset = 0xb8u;
constexpr std::size_t kFlverMatActiveParamEndOffset = 0xc0u;
constexpr std::size_t kFlverMatCbStatePtrOffset = 0x128u;
constexpr std::size_t kCbStateDataPtrOffset = 0x08u;
constexpr std::size_t kCbStateRegCountOffset = 0x18u;
constexpr u64 kMatParamVfn10Dispatch = 0x00e4c450ULL;
constexpr u64 kMatParamVfn10ScaledColor = 0x00e4ca90ULL;
constexpr u64 kMatParamVfn10SpecularPower = 0x022f86b0ULL;
constexpr u64 kMatParamVfn10AlphaCutout = 0x022f78b0ULL;
constexpr u64 kMatParamApplyFnBasic = 0x00e4c2e0ULL;
constexpr std::size_t kMatParamApplyCbFnPtrOffset = 0x20u;
constexpr std::size_t kMatParamRegIndexOffset = 0x30u;
constexpr std::size_t kMatParamCompIndexOffset = 0x34u;
constexpr std::size_t kMatParamElemCountOffset = 0x38u;
constexpr std::size_t kMatParamValueVec4Offset = 0x50u;
constexpr std::size_t kMatParamColorScaleOffset = 0x64u;
constexpr std::size_t kMatParamSpecPowerVec3Offset = 0x10u;
constexpr std::size_t kMatParamAlphaRefIntOffset = 0x10u;
constexpr std::size_t kMatParamAlphaDitherIntOffset = 0x14u;
constexpr std::size_t kMatParamAlphaRegIdxOffset = 0x18u;
constexpr std::size_t kMatParamAlphaPassObjOffset = 0x20u;
constexpr std::size_t kEmitParamsModListenerOffset = 0x10u;
constexpr std::size_t kEmitParamsParamOvrOffset = 0x18u;
constexpr std::size_t kEmitParamsCustomHookOffset = 0x20u;
constexpr std::size_t kEmitParamsLightEnvObjOffset = 0x90u;
constexpr std::size_t kEmitParamsTexOvrOffset = 0xa0u;
constexpr std::size_t kDrawParamInstAlphaOffset = 0xecu;
constexpr u64 kVmaPtrLightMgrSingleton = 0x5540dd8ULL;
constexpr u64 kVmaVtblPaintDecalExtraCb = 0x5360540ULL;
constexpr u64 kVmaDefaultEmptyPaintExtraCb = 0x53bf1f0ULL;
// Note: `resolvedMat[0x1d]` (`flverMat[0xa5]`) is dual-SRV bone binding (`0x21d0735`), NOT `is_skinned`.
// `resolvedMat[0x2c]` (`flverMat[0xa6]`) is dual-buffer Motion Blur (`sub_21d0640:2275`), NOT cloth.
// Per-submesh cloth is strictly `ResolveGpuSkinClothVbProviderFromHook`.

constexpr std::size_t kSkinCacheShadowBufArrOffset = 0x20u;
constexpr std::size_t kSkinCacheCurSlotOffset = 0x98u;
constexpr std::size_t kSkinCacheRingCapOffset = 0x9cu;
constexpr std::size_t kSkinCacheOwnerModelOffset = 0xb0u;

constexpr u32 kAuditVerifyMaxVerts = 64u;
constexpr u32 kAuditVerifyMaxSrcBytes = kAuditVerifyMaxVerts * 256u; // Max 256 B stride x 64 verts = 16 KiB
constexpr u32 kMaxSupportedModelBones = 2048u;

struct SkinShadowPushConstants {
    float vp_row0[4];
    float vp_row1[4];
    float vp_row2[4];
    float vp_row3[4];
    float eye_inv_far[4];
};
static_assert(sizeof(SkinShadowPushConstants) == 80u);

std::atomic<bool> g_gpu_skinning_enabled{false};
std::atomic<u8> g_gpu_skinning_mode{static_cast<u8>(GpuSkinningMode::Off)};
std::atomic<bool> g_gpu_skin_shadow_cutout_enabled{true};
std::atomic<bool> g_gpu_skin_vel_env_enabled{false};
std::atomic<bool> g_gpu_skin_gbuf_enabled{false};
std::atomic<u8> g_gpu_skin_gbuf_mode{static_cast<u8>(GpuSkinGbufMode::Off)};
std::atomic<bool> g_gpu_skin_gbuf_bindless_avail{false};
std::atomic<u64> g_cpu1_pending_seq{1ULL};
std::atomic<u32> g_gpu_skinning_max_verts{1'572'864u};
std::atomic<u32> g_gpu_skinning_max_tasks{4'096u};
std::atomic<u32> g_gpu_skinning_max_bones{32'768u};
std::mutex g_gbuf_spx_rej_mutex;
std::unordered_set<std::string> g_gbuf_spx_rej_logged;
u32 g_gbuf_spx_rej_count{0u};

// Set of `mat_key_hash` entries whose Bindless textures are 100% resolved on CPU 3.
// CPU 1 NEVER skips legacy G-Buffer draws until a material has warmed up into this set.
std::mutex g_ready_gbuf_mats_mutex;
std::unordered_set<u64> g_ready_gbuf_mats;

[[nodiscard]] bool IsGbufMatReadyGlobal(u64 mat_key_hash) noexcept {
    if (mat_key_hash == 0ULL) {
        return false;
    }
    std::scoped_lock lk(g_ready_gbuf_mats_mutex);
    return g_ready_gbuf_mats.find(mat_key_hash) != g_ready_gbuf_mats.end();
}

void SetGbufMatReadyGlobal(u64 mat_key_hash, bool ready) noexcept {
    if (mat_key_hash == 0ULL) {
        return;
    }
    std::scoped_lock lk(g_ready_gbuf_mats_mutex);
    if (ready) {
        g_ready_gbuf_mats.insert(mat_key_hash);
    } else {
        g_ready_gbuf_mats.erase(mat_key_hash);
    }
}

void ClearReadyGbufMatsGlobal() noexcept {
    std::scoped_lock lk(g_ready_gbuf_mats_mutex);
    g_ready_gbuf_mats.clear();
}

// Race-free 3-thread LightEnvTable handoff (`CPU 1 seal -> CPU 2 post-0x2219540 resolve -> CPU 3`):
// CPU 1 copies entity `(light_env_handle, fallback_mat_id_u8)` into `g_skin_gbuf_lset_ring` at seal
// time so CPU 2 can resolve live `workerTbl[lo][hi*48+4]` even if CPU 3 already consumed `snap`.
struct SkinGbufLsetRingSlot {
    u64 seq{0u};
    bool valid{false};
    std::vector<u64> handles;
    std::vector<u32> fallback_mat_ids;
};
std::mutex g_skin_gbuf_lset_ring_mutex;
std::array<SkinGbufLsetRingSlot, kGpuSkinningSeqRingSlots> g_skin_gbuf_lset_ring{};

struct SkinGbufFrameRingSlot {
    u64 seq{0u};
    bool valid{false};
    GpuSkinGbufFrameSubmit frame{};
    std::vector<u8> resolved_mat_ids;
};
std::mutex g_skin_gbuf_frame_ring_mutex;
std::array<SkinGbufFrameRingSlot, kGpuSkinningSeqRingSlots> g_skin_gbuf_frame_ring{};

struct SkinVelFrameRingSlot {
    u64 seq{0u};
    bool valid{false};
    GpuSkinVelFrameSubmit frame{};
};
std::mutex g_skin_vel_frame_ring_mutex;
std::array<SkinVelFrameRingSlot, kGpuSkinningSeqRingSlots> g_skin_vel_frame_ring{};

void ClearSkinVelHandoffRingGlobal() noexcept {
    std::scoped_lock lk(g_skin_vel_frame_ring_mutex);
    for (auto& s : g_skin_vel_frame_ring) {
        s.seq = 0u;
        s.valid = false;
        s.frame = {};
    }
}

void ClearSkinGbufHandoffRingsGlobal() noexcept {
    {
        std::scoped_lock lk(g_skin_gbuf_lset_ring_mutex);
        for (auto& s : g_skin_gbuf_lset_ring) {
            s.seq = 0u;
            s.valid = false;
            s.handles.clear();
            s.fallback_mat_ids.clear();
        }
    }
    {
        std::scoped_lock lk(g_skin_gbuf_frame_ring_mutex);
        for (auto& s : g_skin_gbuf_frame_ring) {
            s.seq = 0u;
            s.valid = false;
            s.frame = {};
            s.resolved_mat_ids.clear();
        }
    }
}
// Per-passId armed Skinned Shadow MDI view index (`0` = unarmed, `view_idx + 1` = armed).
std::array<std::atomic<u32>, kMaxGpuSkinShadowViewsPerFrame> g_armed_shadow_view_by_pass{};
// Nesting depth inside `GameEngine_ScenePass_Execute` (`0x0ec4ec0`) so frame sealing defers until
// AFTER `ParFor` (`0x21b6f10`) joins CSM (`sub_229cb70`) and Main Scene (`sub_2297000`).
std::atomic<u32> g_scene_pass_nesting{0u};
// Lock-free counter for non-skinned (rigid `<Obj>`/`<Map>`) models entering armed shadow passes.
std::atomic<u64> g_sh_rej_rigid_mdl{0u};

std::mutex g_skin_telem_mutex;
GpuSkinningGlobalTelemetry g_skin_telem{};

std::mutex g_skin_gbuf_bisect_mutex;
SkinGbufBisectInfo g_skin_gbuf_bisect_info{};
SkinGbufBisectRangeSnapshot g_skin_gbuf_bisect_range{};

// Strictly Audit-only (`BB_GPU_SKINNING == 2`) coverage & unseen-model diagnostics (0 ns in Off/Active).
struct AuditCovState {
    std::mutex mutex;
    // Windowed counters reset every 5s print
    u64 calls_total{0u};
    u64 rej_pass{0u};
    u64 rej_null_res{0u};
    u64 rej_not_ready{0u};
    u64 rej_no_bones{0u};
    u64 rej_dup_model{0u};
    u64 rej_flags1{0u};
    u64 rej_lod{0u};
    u64 rej_disp{0u};
    u64 rej_not_skinned{0u};
    u64 audit_bw_no_dyn{0u};
    u64 nb_not_global{0u};
    u64 nb_null_shadow{0u};
    u64 nb_other{0u};
    u64 vt_gxmodel{0u};
    u64 vt_asm{0u};
    u64 vt_other{0u};
    std::array<u64, 4> vt_other_rvas{};
    u32 vt_other_rva_cnt{0u};

    u64 op3_p0_models{0u};
    u64 op3_p0_submeshes{0u};
    u64 unseen_op3_p0{0u};
    u64 op3_alt_models{0u};
    u64 op3_alt_submeshes{0u};
    u64 unseen_op3_alt{0u};
    u64 inst_calls{0u};
    u64 inst_total_count{0u};
    u64 inst_submeshes{0u};
    u64 unseen_inst{0u};

    // Rolling 3-frame `model_res` seen set so CPU-1 -> CPU-2 1-frame overlap never causes false unseen.
    std::unordered_set<u64> seen_res_cur;
    std::unordered_set<u64> seen_res_last;
    std::unordered_set<u64> seen_res_prev;

    // One-shot per-process unique unseen log (first 5 models) and vfmt log (first 3 submeshes).
    std::unordered_set<u64> unseen_logged_keys;
    u32 unseen_logged_count{0u};
    std::unordered_set<u64> vfmt_logged_keys;
    u32 vfmt_logged_count{0u};

    void RecordOtherVtblRva(u64 rva) noexcept {
        for (u32 i = 0u; i < vt_other_rva_cnt; ++i) {
            if (vt_other_rvas[i] == rva) {
                return;
            }
        }
        if (vt_other_rva_cnt < static_cast<u32>(vt_other_rvas.size())) {
            vt_other_rvas[vt_other_rva_cnt++] = rva;
        }
    }

    void ResetWindowCounters() noexcept {
        calls_total = 0u;
        rej_pass = 0u;
        rej_null_res = 0u;
        rej_not_ready = 0u;
        rej_no_bones = 0u;
        rej_dup_model = 0u;
        rej_flags1 = 0u;
        rej_lod = 0u;
        rej_disp = 0u;
        rej_not_skinned = 0u;
        audit_bw_no_dyn = 0u;
        nb_not_global = 0u;
        nb_null_shadow = 0u;
        nb_other = 0u;
        vt_gxmodel = 0u;
        vt_asm = 0u;
        vt_other = 0u;
        vt_other_rvas = {};
        vt_other_rva_cnt = 0u;
        op3_p0_models = 0u;
        op3_p0_submeshes = 0u;
        unseen_op3_p0 = 0u;
        op3_alt_models = 0u;
        op3_alt_submeshes = 0u;
        unseen_op3_alt = 0u;
        inst_calls = 0u;
        inst_total_count = 0u;
        inst_submeshes = 0u;
        unseen_inst = 0u;
    }

    void ResetAll() {
        ResetWindowCounters();
        seen_res_cur.clear();
        seen_res_last.clear();
        seen_res_prev.clear();
        unseen_logged_keys.clear();
        unseen_logged_count = 0u;
        vfmt_logged_keys.clear();
        vfmt_logged_count = 0u;
    }
};

AuditCovState g_audit_cov;

constexpr u64 kVmaVtblGxModelIns = 0x53a2ac0ULL;
constexpr u64 kVmaVtblAsmModelPart = 0x53a0070ULL;
constexpr u64 kVmaVtblModelMatArray = 0x53a0eb0ULL;
constexpr std::size_t kModelInsMatArrayOffset = 0x460u;
constexpr std::size_t kModelInsRootMatSlotOffset = 0x4ecu;
constexpr std::size_t kMatArrayCountOffset = 0x58u;
constexpr std::size_t kMatArrayDataOffset = 0x60u;
constexpr std::size_t kMeshEntrySingleBoneIdxOffset = 0x16u;
constexpr std::size_t kMeshEntryPalettePtrOffset = 0x20u;
constexpr std::size_t kDrawParamClothActiveOffset = 0xa4u; // `draw_item_ctx+0x144` - `0xa0` (`0xfd4710` bit 0)
constexpr std::size_t kEmitParamsClothMatOffset = 0x30u;   // `transpose3x4(p490+0x50)` (3x4 row-major world)

std::atomic<bool> g_rt_skin_capture_enabled{false};

struct ModelPairKey {
    u64 model_ins{0u};
    u64 model_res{0u};
    bool operator==(const ModelPairKey& o) const noexcept {
        return model_ins == o.model_ins && model_res == o.model_res;
    }
};

struct ModelPairKeyHash {
    std::size_t operator()(const ModelPairKey& k) const noexcept {
        u64 h = k.model_ins * 0x9e3779b97f4a7c15ULL;
        h ^= (k.model_res * 0xbf58476d1ce4e5b9ULL);
        h ^= h >> 30u;
        return static_cast<std::size_t>(h);
    }
};

struct CollectedModelRecord {
    u32 first_task_idx{0u};
    u32 task_count{0u};
};

struct Cpu1StagingState {
    std::mutex mutex;
    u64 pending_seq{1u};
    bool seal_pending{false};
    std::unordered_map<ModelPairKey, CollectedModelRecord, ModelPairKeyHash> seen_models;
    std::unordered_set<u64> seen_shadow_mat_cands;
    std::unordered_map<ModelPairKey, u8, ModelPairKeyHash> rt_seen_models; // b0=shadow, b1=main0x3e
    std::unordered_set<u64> seen_rt_mat_cands;
    std::vector<GpuSkinShadowCpuDraw> scratch_model_draws;
    GpuSkinningCpuSnapshot snap;
};

Cpu1StagingState g_cpu1_stage;
GpuSkinningSeqRing<GpuSkinningCpuSnapshot, kGpuSkinningSeqRingSlots> g_skin_seq_ring;

[[nodiscard]] inline bool IsSaneGuestPtr(const void* p) noexcept {
    const auto u = reinterpret_cast<std::uintptr_t>(p);
    return u >= 0x10000ULL && u < 0x0000800000000000ULL;
}

[[nodiscard]] u64 SteadyNowNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

[[nodiscard]] const char* ModeToString(GpuSkinningMode mode) noexcept {
    switch (mode) {
    case GpuSkinningMode::Off: return "Off";
    case GpuSkinningMode::Active: return "Active";
    case GpuSkinningMode::Audit: return "Audit";
    }
    return "Unknown";
}

[[nodiscard]] const char* GbufModeToString(GpuSkinGbufMode mode) noexcept {
    switch (mode) {
    case GpuSkinGbufMode::Off: return "Off";
    case GpuSkinGbufMode::Active: return "Active(PhaseA-Audit)";
    case GpuSkinGbufMode::Audit: return "Audit";
    }
    return "Unknown";
}

struct ParsedSkinnedVfmt {
    bool valid{false};
    bool has_tangent{false};
    bool bone_idx_u16{false};
    u16 vb0_stride{0u};
    u16 vb1_stride{0u};
    u8 pos_off{0u};
    u8 nrm_off{0u};
    u8 tan_off{0u};
    u8 bi_off{0u};
    u8 bw_off{0u};
    u16 flags{0u};
    GpuSkinGbufVfmt gbuf{};
};

[[nodiscard]] ParsedSkinnedVfmt ParseSkinnedVertexLayout(const u8* layout_table, u32 layout_count,
                                                         u32 vb0_layout_idx, u32 vb0_stride,
                                                         bool has_vb1, u32 vb1_layout_idx,
                                                         u32 vb1_stride) noexcept {
    ParsedSkinnedVfmt out{};
    if (!IsSaneGuestPtr(layout_table) || layout_count == 0u || layout_count > 256u) {
        return out;
    }
    if (vb0_stride < 12u || vb0_stride > 256u || (vb0_stride & 3u) != 0u) {
        return out;
    }
    if (has_vb1 && (vb1_stride < 4u || vb1_stride > 256u || (vb1_stride & 3u) != 0u)) {
        return out;
    }

    bool has_pos = false;
    bool has_nrm = false;
    bool has_bi = false;
    bool has_bw = false;

    auto scan_stream = [&](u32 layout_idx, u32 stream_stride, bool is_stream1) {
        if (layout_idx >= layout_count) {
            return;
        }
        const u8* ble = layout_table + static_cast<std::size_t>(layout_idx) * kBufferLayoutEntryStride;
        const u8* elems = *reinterpret_cast<const u8* const*>(ble + kBufferLayoutElemArrayOffset);
        const u32 elem_count = *reinterpret_cast<const u32*>(ble + kBufferLayoutElemCountOffset);
        if (!IsSaneGuestPtr(elems) || elem_count == 0u || elem_count > 32u) {
            return;
        }
        ScanGpuSkinGbufVertexElems(elems, elem_count, stream_stride, is_stream1, out.gbuf);
        for (u32 ei = 0u; ei < elem_count; ++ei) {
            const u8* ve = elems + static_cast<std::size_t>(ei) * kVertexElemStride;
            const u32 sem = *reinterpret_cast<const u32*>(ve + kVertexElemSemanticOffset);
            const u32 sidx = *reinterpret_cast<const u32*>(ve + kVertexElemSemIdxOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ve + kVertexElemFormatOffset);
            const u32 boff = *reinterpret_cast<const u32*>(ve + kVertexElemByteOffsetOffset);
            if (sidx != 0u || (boff & 3u) != 0u || boff >= stream_stride || boff > 252u) {
                continue;
            }
            if (sem == 0u && !is_stream1 && fmt == kFlverDxgiPosR32G32B32Float &&
                boff + 12u <= stream_stride) {
                has_pos = true;
                out.pos_off = static_cast<u8>(boff);
            } else if (sem == 3u && fmt == kFlverDxgiUintU8x4 && boff + 4u <= stream_stride) {
                has_nrm = true;
                out.nrm_off = static_cast<u8>(boff);
                if (is_stream1) {
                    out.flags |= static_cast<u16>(kGpuSkinFlagNrmStream1);
                } else {
                    out.flags &= static_cast<u16>(~kGpuSkinFlagNrmStream1);
                }
            } else if (sem == 6u && fmt == kFlverDxgiUintU8x4 && boff + 4u <= stream_stride) {
                out.has_tangent = true;
                out.tan_off = static_cast<u8>(boff);
                out.flags |= static_cast<u16>(kGpuSkinFlagHasTangent);
                if (is_stream1) {
                    out.flags |= static_cast<u16>(kGpuSkinFlagTanStream1);
                } else {
                    out.flags &= static_cast<u16>(~kGpuSkinFlagTanStream1);
                }
            } else if (sem == 2u) {
                if (fmt == kFlverDxgiUintU8x4 && boff + 4u <= stream_stride) {
                    has_bi = true;
                    out.bone_idx_u16 = false;
                    out.bi_off = static_cast<u8>(boff);
                    out.flags &= static_cast<u16>(~kGpuSkinFlagBoneIdxU16);
                    if (is_stream1) {
                        out.flags |= static_cast<u16>(kGpuSkinFlagBoneIStream1);
                    } else {
                        out.flags &= static_cast<u16>(~kGpuSkinFlagBoneIStream1);
                    }
                } else if (fmt == kFlverDxgiBoneU16x4 && boff + 8u <= stream_stride) {
                    has_bi = true;
                    out.bone_idx_u16 = true;
                    out.bi_off = static_cast<u8>(boff);
                    out.flags |= static_cast<u16>(kGpuSkinFlagBoneIdxU16);
                    if (is_stream1) {
                        out.flags |= static_cast<u16>(kGpuSkinFlagBoneIStream1);
                    } else {
                        out.flags &= static_cast<u16>(~kGpuSkinFlagBoneIStream1);
                    }
                }
            } else if (sem == 1u && fmt == kFlverDxgiUnormU8x4 && boff + 4u <= stream_stride) {
                has_bw = true;
                out.bw_off = static_cast<u8>(boff);
                if (is_stream1) {
                    out.flags |= static_cast<u16>(kGpuSkinFlagBoneWStream1);
                } else {
                    out.flags &= static_cast<u16>(~kGpuSkinFlagBoneWStream1);
                }
            }
        }
    };

    scan_stream(vb0_layout_idx, vb0_stride, false);
    if (has_vb1) {
        scan_stream(vb1_layout_idx, vb1_stride, true);
    }

    if (has_pos && has_nrm && has_bi && has_bw) {
        out.valid = true;
        out.vb0_stride = static_cast<u16>(vb0_stride);
        out.vb1_stride = has_vb1 ? static_cast<u16>(vb1_stride) : 0u;
    }
    return out;
}

struct ParsedRigidVfmt {
    bool valid{false};
    bool has_nrm{false};
    bool nrm_stream1{false};
    bool has_tangent{false};
    u16 vb0_stride{0u};
    u16 vb1_stride{0u};
    u8 pos_off{0u};
    u8 nrm_off{0u};
    u8 tan_off{0u};
    u16 flags{0u};
    GpuSkinGbufVfmt gbuf{};
};

/// Stage 2B rigid & ClothXPBD vertex layout parser (does not require bone weights/indices).
[[nodiscard]] ParsedRigidVfmt ParseRigidVertexLayout(const u8* layout_table, u32 layout_count,
                                                     u32 vb0_layout_idx, u32 vb0_stride,
                                                     bool has_vb1, u32 vb1_layout_idx,
                                                     u32 vb1_stride) noexcept {
    ParsedRigidVfmt out{};
    if (!IsSaneGuestPtr(layout_table) || layout_count == 0u || layout_count > 256u) {
        return out;
    }
    if (vb0_stride < 12u || vb0_stride > 256u || (vb0_stride & 3u) != 0u) {
        return out;
    }
    if (has_vb1 && (vb1_stride < 4u || vb1_stride > 256u || (vb1_stride & 3u) != 0u)) {
        return out;
    }
    bool has_pos = false;
    auto scan_stream = [&](u32 layout_idx, u32 stream_stride, bool is_stream1) {
        if (layout_idx >= layout_count) {
            return;
        }
        const u8* ble = layout_table + static_cast<std::size_t>(layout_idx) * kBufferLayoutEntryStride;
        const u8* elems = *reinterpret_cast<const u8* const*>(ble + kBufferLayoutElemArrayOffset);
        const u32 elem_count = *reinterpret_cast<const u32*>(ble + kBufferLayoutElemCountOffset);
        if (!IsSaneGuestPtr(elems) || elem_count == 0u || elem_count > 32u) {
            return;
        }
        ScanGpuSkinGbufVertexElems(elems, elem_count, stream_stride, is_stream1, out.gbuf);
        for (u32 ei = 0u; ei < elem_count; ++ei) {
            const u8* ve = elems + static_cast<std::size_t>(ei) * kVertexElemStride;
            const u32 sem = *reinterpret_cast<const u32*>(ve + kVertexElemSemanticOffset);
            const u32 sidx = *reinterpret_cast<const u32*>(ve + kVertexElemSemIdxOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ve + kVertexElemFormatOffset);
            const u32 boff = *reinterpret_cast<const u32*>(ve + kVertexElemByteOffsetOffset);
            if (sidx != 0u || (boff & 3u) != 0u || boff >= stream_stride || boff > 252u) {
                continue;
            }
            if (sem == 0u && !is_stream1 && fmt == kFlverDxgiPosR32G32B32Float &&
                boff + 12u <= stream_stride) {
                has_pos = true;
                out.pos_off = static_cast<u8>(boff);
            } else if (sem == 3u && fmt == kFlverDxgiUintU8x4 && boff + 4u <= stream_stride) {
                out.has_nrm = true;
                out.nrm_off = static_cast<u8>(boff);
                out.nrm_stream1 = is_stream1;
                if (is_stream1) {
                    out.flags |= static_cast<u16>(kGpuSkinFlagNrmStream1);
                } else {
                    out.flags &= static_cast<u16>(~kGpuSkinFlagNrmStream1);
                }
            } else if (sem == 6u && fmt == kFlverDxgiUintU8x4 && boff + 4u <= stream_stride) {
                out.has_tangent = true;
                out.tan_off = static_cast<u8>(boff);
                out.flags |= static_cast<u16>(kGpuSkinFlagHasTangent);
                if (is_stream1) {
                    out.flags |= static_cast<u16>(kGpuSkinFlagTanStream1);
                } else {
                    out.flags &= static_cast<u16>(~kGpuSkinFlagTanStream1);
                }
            }
        }
    };
    scan_stream(vb0_layout_idx, vb0_stride, false);
    if (has_vb1) {
        scan_stream(vb1_layout_idx, vb1_stride, true);
    }
    if (has_pos) {
        out.valid = true;
        out.vb0_stride = static_cast<u16>(vb0_stride);
        out.vb1_stride = has_vb1 ? static_cast<u16>(vb1_stride) : 0u;
    }
    return out;
}

[[nodiscard]] bool CopyFiniteTransform3x4(const float* src, float r0[4], float r1[4],
                                          float r2[4]) noexcept {
    if (!IsSaneGuestPtr(src)) {
        return false;
    }
    for (int i = 0; i < 12; ++i) {
        if (!std::isfinite(src[i])) {
            return false;
        }
    }
    const float n0 = src[0] * src[0] + src[1] * src[1] + src[2] * src[2];
    const float n1 = src[4] * src[4] + src[5] * src[5] + src[6] * src[6];
    const float n2 = src[8] * src[8] + src[9] * src[9] + src[10] * src[10];
    if (n0 < 1e-10f || n1 < 1e-10f || n2 < 1e-10f) {
        return false;
    }
    std::memcpy(r0, src + 0, 16u);
    std::memcpy(r1, src + 4, 16u);
    std::memcpy(r2, src + 8, 16u);
    return true;
}

void ExtractFlverSpxStem(const u8* flver_mat, const char16_t*& out_ptr, std::size_t& out_len,
                         char (&out_ascii)[48]) noexcept;
void ExtractSkinnedGbufMaterialCpu1(const u8* resolved_mat, const u8* flver_mat, void* tex_ovr,
                                    u64 ge_image_base, GpuSkinGbufCpuCandidate& out) noexcept;

/// Stage 2B RT-only dynamic model collector (0.000 ms when `g_rt_skin_capture_enabled == false`).
/// Captures strictly for Hardware RT BVH without altering Shadow/G-Buffer/Velocity MDI:
///   - Skinned submeshes missed by G-Buffer MDI (Hunter SSS face/hands, Hair cutout, `_Df` armor,
///     seated Lady Maria, crucified burning beast, FaceGen mutable VB) + Layer-0 Bindless albedo.
///   - Multi-bone rigid `<Obj>` (`isGlobalBone && boneCount > 1`, `kGpuSkinFlagRigidNrmW` -> live
///     animated doors/gates/Astral Clocktower clockface/standing clock).
///   - Single-bone / non-global rigid `<Obj>` (`snap.rt_rigid_draws`, deduped against StaticMeshRegistry).
///   - Live `ClothXPBD` submeshes (`cloth_begin[group_sub_idx]` -> Dynamic BLAS Refit + `emit_params+0x30`).
void CollectRtModelDrawCpu1(const void* entity_id, const u8* model_res, const u8* skin_cache,
                            const void* custom_hook, u64 cloth_hook_vtbl, u64 disp_lo, u64 disp_hi,
                            u32 pass_id, u64 ge_image_base, u32 requested_lod, u64 vis_lo,
                            u64 vis_hi, const u8* emit_params, const u8* draw_param_src) noexcept {
    if (!g_rt_skin_capture_enabled.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    if (!IsSaneGuestPtr(entity_id) || !IsSaneGuestPtr(model_res) ||
        model_res[kModelResGpuReadyOffset] == 0u || model_res[kModelResLayer24FlagOffset] != 0u) {
        return;
    }
    const bool is_main = (pass_id == 0x3eu);
    const s32 mesh_count = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_count <= 0 || mesh_count > 512) {
        return;
    }
    const u8* mesh_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResMeshTableOffset);
    const u8* vb_table = *reinterpret_cast<const u8* const*>(model_res + kModelResVbTableOffset);
    const u8* ib_table = *reinterpret_cast<const u8* const*>(model_res + kModelResIbTableOffset);
    const u32 layout_count =
        *reinterpret_cast<const u32*>(model_res + kModelResLayoutCountOffset);
    const u8* layout_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResLayoutTableOffset);
    void* const* mat_table =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableOffset);
    void* const* mat_table_end =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableEndOffset);
    if (!IsSaneGuestPtr(mesh_table) || !IsSaneGuestPtr(vb_table) || !IsSaneGuestPtr(ib_table) ||
        !IsSaneGuestPtr(layout_table) || !IsSaneGuestPtr(mat_table) ||
        !IsSaneGuestPtr(mat_table_end) || mat_table_end < mat_table) {
        return;
    }
    const std::size_t mat_table_count = static_cast<std::size_t>(mat_table_end - mat_table);

    const ModelPairKey pair_key{
        reinterpret_cast<u64>(entity_id),
        reinterpret_cast<u64>(model_res),
    };

    struct ExistingTaskRef {
        s32 mesh_idx{0};
        u32 task_idx{0xFFFFFFFFu};
        u32 vfmt_meta{0u};
        u32 strides_packed{0u};
    };
    std::array<ExistingTaskRef, 64> existing_inline{};
    u32 existing_cnt = 0u;
    std::vector<ExistingTaskRef> existing_ovf;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        u8& seen_bits = g_cpu1_stage.rt_seen_models[pair_key];
        if ((seen_bits & 2u) != 0u) {
            return; // Already captured at full Main Scene 0x3e LOD this frame
        }
        if (!is_main && (seen_bits & 1u) != 0u) {
            return; // Already captured from a 360-degree shadow pass this frame
        }
        seen_bits |= is_main ? 2u : 1u;

        if (auto sit = g_cpu1_stage.seen_models.find(pair_key);
            sit != g_cpu1_stage.seen_models.end() && sit->second.task_count > 0u) {
            const u32 tc = sit->second.task_count;
            if (tc > existing_inline.size()) {
                existing_ovf.reserve(tc);
            }
            for (u32 ti = 0u; ti < tc; ++ti) {
                const u32 idx = sit->second.first_task_idx + ti;
                const auto& t = g_cpu1_stage.snap.tasks[idx];
                const ExistingTaskRef ref{
                    .mesh_idx = static_cast<s32>(t.key.mesh_idx),
                    .task_idx = idx,
                    .vfmt_meta = t.gbuf_vfmt_meta,
                    .strides_packed = t.strides_packed,
                };
                if (tc <= existing_inline.size()) {
                    existing_inline[existing_cnt++] = ref;
                } else {
                    existing_ovf.push_back(ref);
                }
            }
        }
    }
    const ExistingTaskRef* existing_ptr =
        existing_ovf.empty() ? existing_inline.data() : existing_ovf.data();
    const u32 existing_n =
        existing_ovf.empty() ? existing_cnt : static_cast<u32>(existing_ovf.size());

    const u32 max_lod = *reinterpret_cast<const u32*>(model_res + kModelResMaxLodOffset);
    const u32 lod_bitmask =
        *reinterpret_cast<const u32*>(model_res + kModelResLodBitmaskOffset);
    const u32 effective_lod = ResolveFlverEffectiveLod(requested_lod, max_lod, lod_bitmask);

    const bool is_global_bone = (model_res[kModelResIsGlobalBoneOffset] != 0u);
    const s32 model_bone_count = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    const float* shadow_buf_bones = nullptr;
    if (is_global_bone && model_bone_count > 0 &&
        model_bone_count <= static_cast<s32>(kMaxSupportedModelBones) &&
        IsSaneGuestPtr(skin_cache)) {
        const u8* owner_model =
            *reinterpret_cast<const u8* const*>(skin_cache + kSkinCacheOwnerModelOffset);
        if (owner_model == model_res) {
            const s32 cur_slot =
                *reinterpret_cast<const s32*>(skin_cache + kSkinCacheCurSlotOffset);
            const s32 ring_cap =
                *reinterpret_cast<const s32*>(skin_cache + kSkinCacheRingCapOffset);
            if (cur_slot >= 0 && cur_slot < ring_cap && cur_slot < 8) {
                const float* sb = *reinterpret_cast<const float* const*>(
                    skin_cache + static_cast<std::size_t>(cur_slot) * 8u +
                    kSkinCacheShadowBufArrOffset);
                if (IsSaneGuestPtr(sb)) {
                    shadow_buf_bones = sb;
                }
            }
        }
    }

    // Optional GXModelIns rigid bone palette fallback (`model_ins+0x460` -> `GXModelMatArray`).
    const float* gx_mat_data = nullptr;
    u32 gx_mat_count = 0u;
    u32 gx_root_slot = 0u;
    if (ge_image_base != 0ULL) {
        const u64 ent_vtbl = *reinterpret_cast<const u64*>(entity_id);
        if (ent_vtbl == ge_image_base + kVmaVtblGxModelIns) {
            const auto* ent_b = static_cast<const u8*>(entity_id);
            const u8* p_mat_arr =
                *reinterpret_cast<const u8* const*>(ent_b + kModelInsMatArrayOffset);
            if (IsSaneGuestPtr(p_mat_arr) &&
                *reinterpret_cast<const u64*>(p_mat_arr) == ge_image_base + kVmaVtblModelMatArray) {
                const u32 mc = *reinterpret_cast<const u32*>(p_mat_arr + kMatArrayCountOffset);
                const float* md =
                    *reinterpret_cast<const float* const*>(p_mat_arr + kMatArrayDataOffset);
                const u32 rs = *reinterpret_cast<const u32*>(ent_b + kModelInsRootMatSlotOffset);
                if (mc > 0u && mc <= kMaxSupportedModelBones && IsSaneGuestPtr(md)) {
                    gx_mat_data = md;
                    gx_mat_count = mc;
                    gx_root_slot = (rs < mc) ? rs : 0u;
                }
            }
        }
    }

    const GpuSkinCustomHookInfo hook_info = ClassifyGpuSkinCustomHook(
        custom_hook, cloth_hook_vtbl,
        [](const void* p) noexcept { return IsSaneGuestPtr(p); });
    const GpuSkinClothVbProvider cloth_provider = hook_info.cloth_provider;
    const bool cloth_active =
        IsSaneGuestPtr(draw_param_src) &&
        ((draw_param_src[kDrawParamClothActiveOffset] & 1u) != 0u);
    void* const tex_ovr =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsTexOvrOffset)
            : nullptr;

    struct PendingRtTask {
        GpuSkinningCpuTask task{};
        std::vector<GpuSkinBone3x4> custom_bones; // Non-empty for per-submesh palette
        bool use_global_bones{true};
    };
    struct LocalRtExtra {
        u32 existing_task_idx{0xFFFFFFFFu}; // Valid when reusing existing `snap.tasks[]`
        u32 pending_task_local_idx{0xFFFFFFFFu};
        GpuSkinRtExtraCpuDraw draw{};
    };
    struct SubIbRec {
        u64 ib_va{0u};
        u32 ib_bytes{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u8 is_u32{0u};
        u8 cull_none{0u};
    };

    std::vector<PendingRtTask> loc_new_tasks;
    std::vector<LocalRtExtra> loc_extras;
    std::vector<GpuSkinRtClothCpuDraw> loc_cloths;
    std::vector<u8> loc_cloth_blob;
    std::vector<GpuSkinRtRigidCpuDraw> loc_rigids;
    std::vector<GpuSkinGbufCpuCandidate> loc_mats;

    for (s32 m = 0; m < mesh_count; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) {
            continue;
        }
        const u16 entry_lod_mask = *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
        if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) {
            continue;
        }
        if (m < 64) {
            if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) continue;
        } else if (m < 128) {
            if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) continue;
        }

        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) continue;
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) continue;
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) continue;

        const u32 mat_flags = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
        if ((mat_flags & 0x85u) == 0u || (mat_flags & 0x42u) != 0u) {
            continue; // Strictly skip alpha-blend (0x02), decals (0x40), and forward/VFX (0x08)
        }
        const u8* flver_mat =
            *reinterpret_cast<const u8* const*>(mat + kResolvedMatFlverMatPtrOffset);
        const u32 info8c =
            IsSaneGuestPtr(flver_mat)
                ? *reinterpret_cast<const u32*>(flver_mat + kFlverMatAlphaTestFlagOffset)
                : 0u;
        const char16_t* spx_ptr = nullptr;
        std::size_t spx_len = 0u;
        char spx_ascii[48]{};
        ExtractFlverSpxStem(flver_mat, spx_ptr, spx_len, spx_ascii);
        if (IsRtExcludedDynamicSpx(spx_ptr, spx_len)) {
            continue;
        }

        // Gather matching FaceSet IBs for `effective_lod`.
        const u16 num_ibs = *reinterpret_cast<const u16*>(me + kMeshEntryNumIbsOffset);
        const s32* ib_idx_arr =
            *reinterpret_cast<const s32* const*>(me + kMeshEntryIbIdxArrOffset);
        if (num_ibs == 0u || num_ibs > 32u || !IsSaneGuestPtr(ib_idx_arr)) {
            continue;
        }
        u32 ib_matched = 0u;
        u8 sub_cull_none = 0u;
        SubIbRec sub_ibs[32]{};
        for (u32 ii = 0u; ii < num_ibs; ++ii) {
            const s32 ib_idx = ib_idx_arr[ii];
            if (ib_idx < 0) continue;
            const u8* ibe = ib_table + (static_cast<std::size_t>(ib_idx) << 5u);
            const s32 ib_flags = *reinterpret_cast<const s32*>(ibe + kIbEntryFlagsOffset);
            if (ib_flags < 0) continue;
            const u32 entry_lod = (static_cast<u32>(ib_flags) >> 24u) & 0xFu;
            if (entry_lod != effective_lod) continue;
            const u32 topo = *reinterpret_cast<const u32*>(ibe + kIbEntryTopologyOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ibe + kIbEntryFormatOffset);
            const u32 cull = *reinterpret_cast<const u32*>(ibe + kIbEntryCullModeOffset);
            const u32 idx_cnt = *reinterpret_cast<const u32*>(ibe + kIbEntryIndexCountOffset);
            const u32 sub_start = *reinterpret_cast<const u32*>(ibe + kIbEntrySubStartIdxOffset);
            const u8* ib_wrap =
                *reinterpret_cast<const u8* const*>(ibe + kIbEntryWrapperPtrOffset);
            if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u) ||
                idx_cnt < 3u || !IsSaneGuestPtr(ib_wrap)) {
                continue;
            }
            const u32 base_start =
                *reinterpret_cast<const u32*>(ib_wrap + kIbWrapperBaseStartIdxOffset);
            const u8* ib_gpu_obj =
                *reinterpret_cast<const u8* const*>(ib_wrap + kIbWrapperGpuBufObjOffset);
            if (!IsSaneGuestPtr(ib_gpu_obj)) continue;
            const u64 ib_gpu_base = reinterpret_cast<u64>(
                *reinterpret_cast<const void* const*>(ib_gpu_obj + kRefBufGpuBaseAddrOffset));
            const u32 ib_req_size =
                *reinterpret_cast<const u32*>(ib_gpu_obj + kRefBufRequestedSizeOffset);
            const u64 byte_end =
                (static_cast<u64>(base_start) + static_cast<u64>(sub_start) +
                 static_cast<u64>(idx_cnt)) *
                ((fmt == 0x2au) ? 4ULL : 2ULL);
            if (ib_gpu_base == 0ULL || ib_req_size == 0u || byte_end > ib_req_size) continue;
            sub_ibs[ib_matched++] = SubIbRec{
                .ib_va = ib_gpu_base,
                .ib_bytes = ib_req_size,
                .first_index = base_start + sub_start,
                .index_count = idx_cnt,
                .is_u32 = static_cast<u8>((fmt == 0x2au) ? 1u : 0u),
                .cull_none = static_cast<u8>((cull == 0u) ? 1u : 0u),
            };
            if (cull == 0u) sub_cull_none = 1u;
        }
        if (ib_matched == 0u) {
            continue;
        }

        const bool is_cutout = ((mat_flags & 4u) != 0u) || (info8c != 0u);
        auto extract_rt_mat = [&]() -> u64 {
            GpuSkinGbufCpuCandidate cand{};
            cand.mat_flags = mat_flags;
            cand.info8c = info8c;
            cand.bucket = static_cast<u8>(
                is_cutout ? GpuSkinGbufBucket::CutoutIbl : GpuSkinGbufBucket::OpaqueIbl);
            cand.cull_none = sub_cull_none;
            cand.inst_alpha = 1.0f;
            std::memcpy(cand.spx_name, spx_ascii, sizeof(cand.spx_name));
            ExtractSkinnedGbufMaterialCpu1(mat, flver_mat, tex_ovr, ge_image_base, cand);
            const u64 h = cand.mat_key_hash;
            if (h != 0ULL) {
                loc_mats.push_back(cand);
            }
            return h;
        };

        const u16 group_sub_idx =
            *reinterpret_cast<const u16*>(me + kMeshEntryGroupSubIdxOffset);
        const bool is_active_cloth_sub =
            cloth_provider.IsSubmeshCloth(group_sub_idx) && cloth_active;

        // Case 1: Reuse already-admitted skinned task (SSS skin/face/hands, Hair cutout, `_Df`
        // armor, seated Lady Maria, crucified burning beast, off-camera 360-degree characters).
        // Never hijack an active `ClothXPBD` submesh with a stale non-cloth skinned task.
        u32 found_existing_idx = 0xFFFFFFFFu;
        u32 found_vfmt_meta = 0u;
        u32 found_strides = 0u;
        if (!is_active_cloth_sub) {
            for (u32 ei = 0u; ei < existing_n; ++ei) {
                if (existing_ptr[ei].mesh_idx == m) {
                    found_existing_idx = existing_ptr[ei].task_idx;
                    found_vfmt_meta = existing_ptr[ei].vfmt_meta;
                    found_strides = existing_ptr[ei].strides_packed;
                    break;
                }
            }
        }
        if (found_existing_idx != 0xFFFFFFFFu) {
            const u64 mhash = extract_rt_mat();
            for (u32 si = 0u; si < ib_matched; ++si) {
                LocalRtExtra ex{};
                ex.existing_task_idx = found_existing_idx;
                ex.draw.task_idx = found_existing_idx;
                ex.draw.mat_key_hash = mhash;
                ex.draw.ib_va = sub_ibs[si].ib_va;
                ex.draw.ib_bytes = sub_ibs[si].ib_bytes;
                ex.draw.first_index = sub_ibs[si].first_index;
                ex.draw.index_count = sub_ibs[si].index_count;
                ex.draw.vfmt_meta = found_vfmt_meta;
                ex.draw.strides_packed = found_strides;
                ex.draw.is_u32 = sub_ibs[si].is_u32;
                ex.draw.is_cutout = static_cast<u8>(is_cutout ? 1u : 0u);
                ex.draw.cull_none = sub_ibs[si].cull_none;
                ex.draw.is_dynamic_prop = 0u;
                ex.draw.from_main = static_cast<u8>(is_main ? 1u : 0u);
                loc_extras.push_back(ex);
            }
            continue;
        }

        // Parse stream 0 (+ optional stream 1) VB descriptors.
        const u16 num_vbs = *reinterpret_cast<const u16*>(me + kMeshEntryNumVbsOffset);
        const s32* vb_idx_arr =
            *reinterpret_cast<const s32* const*>(me + kMeshEntryVbIdxArrOffset);
        if (num_vbs == 0u || num_vbs > 2u || !IsSaneGuestPtr(vb_idx_arr) || vb_idx_arr[0] < 0) {
            continue;
        }
        const u8* vb0 = vb_table + static_cast<std::size_t>(vb_idx_arr[0]) * kVbEntryStride;
        const u32 vb0_layout_idx = *reinterpret_cast<const u32*>(vb0 + kVbEntryLayoutIdxOffset);
        const u32 vb0_stride = *reinterpret_cast<const u32*>(vb0 + kVbEntryVertexStrideOffset);
        const u32 vb0_base_vtx = *reinterpret_cast<const u32*>(vb0 + kVbEntryBaseVertexOffset);
        const u8* vb0_gpu_obj =
            *reinterpret_cast<const u8* const*>(vb0 + kVbEntryGpuBufObjOffset);
        const u32 vb0_byte_off = *reinterpret_cast<const u32*>(vb0 + kVbEntryByteOffsetOffset);
        const u32 vb0_vert_cnt = *reinterpret_cast<const u32*>(vb0 + kVbEntryVertexCountOffset);
        if (!IsSaneGuestPtr(vb0_gpu_obj) || vb0_vert_cnt < 3u) {
            continue;
        }
        const u64 vb0_gpu_base = reinterpret_cast<u64>(
            *reinterpret_cast<const void* const*>(vb0_gpu_obj + kRefBufGpuBaseAddrOffset));
        const u32 vb0_req_size =
            *reinterpret_cast<const u32*>(vb0_gpu_obj + kRefBufRequestedSizeOffset);
        const u64 vb0_folded_off = static_cast<u64>(vb0_byte_off) +
                                   static_cast<u64>(vb0_base_vtx) * static_cast<u64>(vb0_stride);

        const bool has_vb1 = (num_vbs >= 2u && vb_idx_arr[1] >= 0);
        u32 vb1_layout_idx = 0u;
        u32 vb1_stride = 0u;
        u32 vb1_vert_cnt = 0u;
        u64 vb1_va = 0ULL;
        u32 vb1_bytes = 0u;
        if (has_vb1) {
            const u8* vb1 = vb_table + static_cast<std::size_t>(vb_idx_arr[1]) * kVbEntryStride;
            vb1_layout_idx = *reinterpret_cast<const u32*>(vb1 + kVbEntryLayoutIdxOffset);
            vb1_stride = *reinterpret_cast<const u32*>(vb1 + kVbEntryVertexStrideOffset);
            const u32 vb1_base_vtx = *reinterpret_cast<const u32*>(vb1 + kVbEntryBaseVertexOffset);
            const u8* vb1_gpu_obj =
                *reinterpret_cast<const u8* const*>(vb1 + kVbEntryGpuBufObjOffset);
            const u32 vb1_byte_off = *reinterpret_cast<const u32*>(vb1 + kVbEntryByteOffsetOffset);
            vb1_vert_cnt = *reinterpret_cast<const u32*>(vb1 + kVbEntryVertexCountOffset);
            if (!IsSaneGuestPtr(vb1_gpu_obj) || vb1_vert_cnt < 3u) {
                continue;
            }
            const u64 vb1_gpu_base = reinterpret_cast<u64>(
                *reinterpret_cast<const void* const*>(vb1_gpu_obj + kRefBufGpuBaseAddrOffset));
            const u32 vb1_req_size =
                *reinterpret_cast<const u32*>(vb1_gpu_obj + kRefBufRequestedSizeOffset);
            const u64 vb1_folded_off = static_cast<u64>(vb1_byte_off) +
                                       static_cast<u64>(vb1_base_vtx) * static_cast<u64>(vb1_stride);
            const u32 eff_v1 = std::min(vb0_vert_cnt, vb1_vert_cnt);
            const u64 span1 = static_cast<u64>(eff_v1) * static_cast<u64>(vb1_stride);
            if (vb1_gpu_base == 0ULL || span1 == 0ULL || vb1_folded_off + span1 > vb1_req_size) {
                continue;
            }
            vb1_va = vb1_gpu_base + vb1_folded_off;
            vb1_bytes = static_cast<u32>(span1);
        }
        const u32 eff_vert_cnt = has_vb1 ? std::min(vb0_vert_cnt, vb1_vert_cnt) : vb0_vert_cnt;
        const u64 span0 = static_cast<u64>(eff_vert_cnt) * static_cast<u64>(vb0_stride);
        if (vb0_gpu_base == 0ULL || span0 == 0ULL || vb0_folded_off + span0 > vb0_req_size) {
            continue;
        }
        const u64 vb0_va = vb0_gpu_base + vb0_folded_off;
        const u32 vb0_bytes = static_cast<u32>(span0);

        const u8 has_inv_bind = me[kMeshEntryHasInvBindOffset];
        const u16 pal_cnt = *reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset);
        const bool me_is_skinned = (has_inv_bind != 0u) || (pal_cnt != 0u);

        // Case 2 (Class C): Active `ClothXPBD` submesh (`cloth_vb_prov + 0x48` live CPU VB).
        // `CGBufferGnm` (`cloth_begin[group_sub_idx]`) is `usage=2 DYNAMIC` (`pInitData=nullptr`),
        // so its static guest VA at `+0x20` stays all-zero in CPU RAM while Havok/`ClothExp`
        // (`0x1067de0`) writes live simulated positions+normals into `cloth_vb_prov+0x48` `cpu_ptr`
        // every frame (`0x1049860` -> `MapDynamicBuffer_B`). Snapshot `cpu_ptr` synchronously on
        // this thread while `p40` is guaranteed live -> 0 UAF, 0 race, 100% live cloth in RT BVH!
        if (is_active_cloth_sub) {
            const auto* cloth_ref_buf =
                static_cast<const u8*>(cloth_provider.GetSubmeshVb(group_sub_idx));
            const void* cloth_cpu_ptr = nullptr;
            u32 cloth_cpu_bytes = 0u;
            const bool has_cpu_vb =
                cloth_provider.GetSubmeshCpuVb(group_sub_idx, cloth_cpu_ptr, cloth_cpu_bytes) &&
                IsSaneGuestPtr(cloth_cpu_ptr) && span0 <= cloth_cpu_bytes &&
                span0 <= (4ULL << 20);
            u64 cloth_gpu_base = 0ULL;
            u32 cloth_req_size = 0u;
            if (IsSaneGuestPtr(cloth_ref_buf)) {
                cloth_gpu_base = reinterpret_cast<u64>(
                    *reinterpret_cast<const void* const*>(cloth_ref_buf +
                                                          kRefBufGpuBaseAddrOffset));
                cloth_req_size =
                    *reinterpret_cast<const u32*>(cloth_ref_buf + kRefBufRequestedSizeOffset);
            }
            const ParsedRigidVfmt rv = ParseRigidVertexLayout(
                layout_table, layout_count, vb0_layout_idx, vb0_stride, has_vb1,
                vb1_layout_idx, vb1_stride);
            const bool have_valid_src =
                has_cpu_vb || (cloth_gpu_base != 0ULL && span0 <= cloth_req_size);
            if (rv.valid && have_valid_src) {
                u32 local_blob_off = 0xFFFFFFFFu;
                if (has_cpu_vb) {
                    const std::size_t aligned = (loc_cloth_blob.size() + 15u) & ~std::size_t(15u);
                    if (aligned + static_cast<std::size_t>(span0) <= (8u << 20)) {
                        loc_cloth_blob.resize(aligned + static_cast<std::size_t>(span0));
                        std::memcpy(loc_cloth_blob.data() + aligned, cloth_cpu_ptr,
                                    static_cast<std::size_t>(span0));
                        local_blob_off = static_cast<u32>(aligned);
                    }
                }
                float wr0[4]{1.0f, 0.0f, 0.0f, 0.0f};
                float wr1[4]{0.0f, 1.0f, 0.0f, 0.0f};
                float wr2[4]{0.0f, 0.0f, 1.0f, 0.0f};
                if (IsSaneGuestPtr(emit_params)) {
                    (void)CopyFiniteTransform3x4(
                        reinterpret_cast<const float*>(emit_params + kEmitParamsClothMatOffset),
                        wr0, wr1, wr2);
                }
                const u64 mhash = extract_rt_mat();
                const u8 is_player_ent =
                    BbGuestHooks::IsLocalPlayerModelIns(reinterpret_cast<u64>(entity_id)) ? 1u : 0u;
                u64 ekey_h = reinterpret_cast<u64>(entity_id) * 0x9e3779b97f4a7c15ULL;
                ekey_h ^= reinterpret_cast<u64>(model_res) * 0xbf58476d1ce4e5b9ULL;
                ekey_h ^= static_cast<u64>(m) * 0x94d049bb133111ebULL;
                const bool uv_s1 = rv.gbuf.has_uv && rv.gbuf.uv_stream1 && has_vb1;
                for (u32 si = 0u; si < ib_matched; ++si) {
                    GpuSkinRtClothCpuDraw cd{};
                    cd.entity_sub_key = ekey_h;
                    cd.cloth_vb_va = cloth_gpu_base; // Fallback only if `cloth_blob_offset == ~0u`
                    cd.cloth_blob_offset = local_blob_off;
                    cd.cloth_vb_bytes = vb0_bytes;
                    cd.uv_src_va = uv_s1 ? vb1_va : vb0_va;
                    cd.uv_src_bytes = uv_s1 ? vb1_bytes : vb0_bytes;
                    cd.ib_va = sub_ibs[si].ib_va;
                    cd.ib_bytes = sub_ibs[si].ib_bytes;
                    cd.first_index = sub_ibs[si].first_index;
                    cd.index_count = sub_ibs[si].index_count;
                    cd.vertex_count = eff_vert_cnt;
                    cd.mat_key_hash = mhash;
                    cd.vb0_stride = rv.vb0_stride;
                    cd.uv_stride = uv_s1 ? rv.vb1_stride : rv.vb0_stride;
                    cd.pos_off = rv.pos_off;
                    cd.nrm_off = rv.nrm_off;
                    cd.uv_off = rv.gbuf.uv_off;
                    cd.uv_fmt = rv.gbuf.uv_fmt;
                    cd.is_u32 = sub_ibs[si].is_u32;
                    cd.is_cutout = static_cast<u8>(is_cutout ? 1u : 0u);
                    cd.cull_none = sub_ibs[si].cull_none;
                    cd.has_nrm = static_cast<u8>(
                        (rv.has_nrm && !rv.nrm_stream1 && rv.nrm_off >= rv.pos_off) ? 1u : 0u);
                    cd.has_uv = static_cast<u8>(rv.gbuf.has_uv ? 1u : 0u);
                    cd.uv_is_pair = static_cast<u8>(rv.gbuf.uv_is_pair ? 1u : 0u);
                    cd.from_main = static_cast<u8>(is_main ? 1u : 0u);
                    cd.is_player = is_player_ent;
                    std::memcpy(cd.world_row0, wr0, 16u);
                    std::memcpy(cd.world_row1, wr1, 16u);
                    std::memcpy(cd.world_row2, wr2, 16u);
                    loc_cloths.push_back(cd);
                }
                continue;
            }
        }

        // Case 3: Unadmitted Skinned submesh (e.g., `ChrMake/FaceGen` mutable VB / `p498` deform,
        // distant non-active-cloth submesh, or non-global per-submesh palette skinned `<Obj>`).
        if (me_is_skinned) {
            const ParsedSkinnedVfmt sv = ParseSkinnedVertexLayout(
                layout_table, layout_count, vb0_layout_idx, vb0_stride, has_vb1, vb1_layout_idx,
                vb1_stride);
            if (!sv.valid) {
                continue;
            }
            PendingRtTask pt{};
            bool bones_ok = false;
            if (is_global_bone && shadow_buf_bones != nullptr && model_bone_count > 0) {
                pt.use_global_bones = true;
                pt.task.bone_count = static_cast<u32>(model_bone_count);
                bones_ok = true;
            } else if (!is_global_bone && has_inv_bind == 0u && pal_cnt > 0u &&
                       pal_cnt <= 256u && gx_mat_data != nullptr) {
                const s32* pal_indices =
                    *reinterpret_cast<const s32* const*>(me + kMeshEntryPalettePtrOffset);
                if (IsSaneGuestPtr(pal_indices)) {
                    pt.use_global_bones = false;
                    pt.custom_bones.resize(pal_cnt);
                    for (u16 k = 0u; k < pal_cnt; ++k) {
                        const s32 bidx = pal_indices[k];
                        const u32 slot =
                            (bidx >= 0 && static_cast<u32>(bidx) < gx_mat_count)
                                ? static_cast<u32>(bidx)
                                : gx_root_slot;
                        std::memcpy(&pt.custom_bones[k],
                                    gx_mat_data + static_cast<std::size_t>(slot) * 12u,
                                    sizeof(GpuSkinBone3x4));
                    }
                    pt.task.bone_count = pal_cnt;
                    bones_ok = true;
                }
            }
            if (!bones_ok) {
                continue;
            }
            const GpuSkinEntityKey ekey{
                reinterpret_cast<u64>(entity_id),
                reinterpret_cast<u64>(model_res),
                static_cast<u32>(m),
                eff_vert_cnt,
            };
            pt.task.key = ekey;
            pt.task.src_vb0_va = vb0_va;
            pt.task.src_vb1_va = vb1_va;
            pt.task.src_vb0_bytes = vb0_bytes;
            pt.task.src_vb1_bytes = vb1_bytes;
            pt.task.strides_packed = PackGpuSkinStrides(sv.vb0_stride, sv.vb1_stride);
            pt.task.attr_pack0 =
                PackGpuSkinAttr0(sv.pos_off, sv.nrm_off, sv.tan_off, sv.bi_off);
            pt.task.attr_pack1 = PackGpuSkinAttr1(sv.bw_off, sv.flags);
            pt.task.entity_hash_lo = static_cast<u32>(GpuSkinEntityKeyHash{}(ekey));
            pt.task.gbuf_vfmt_meta = PackGpuSkinGbufVfmtMeta(sv.gbuf);
            pt.task.rt_only = 1u;

            const u32 p_idx = static_cast<u32>(loc_new_tasks.size());
            loc_new_tasks.push_back(std::move(pt));
            const u64 mhash = extract_rt_mat();
            for (u32 si = 0u; si < ib_matched; ++si) {
                LocalRtExtra ex{};
                ex.pending_task_local_idx = p_idx;
                ex.draw.mat_key_hash = mhash;
                ex.draw.ib_va = sub_ibs[si].ib_va;
                ex.draw.ib_bytes = sub_ibs[si].ib_bytes;
                ex.draw.first_index = sub_ibs[si].first_index;
                ex.draw.index_count = sub_ibs[si].index_count;
                ex.draw.vfmt_meta = loc_new_tasks[p_idx].task.gbuf_vfmt_meta;
                ex.draw.strides_packed = loc_new_tasks[p_idx].task.strides_packed;
                ex.draw.is_u32 = sub_ibs[si].is_u32;
                ex.draw.is_cutout = static_cast<u8>(is_cutout ? 1u : 0u);
                ex.draw.cull_none = sub_ibs[si].cull_none;
                ex.draw.is_dynamic_prop = 0u;
                ex.draw.from_main = static_cast<u8>(is_main ? 1u : 0u);
                loc_extras.push_back(ex);
            }
            continue;
        }

        // Case 4 (Class B1): Multi-bone rigid `<Obj>` (`isGlobalBone && boneCount > 1` -> each
        // vertex selects its bone via `normal.w`, exact `vs_9da6aacb_gbuf.vert:44` parity: doors,
        // double gates, Astral Clocktower clockface with moving hands, standing clock).
        const ParsedRigidVfmt rv = ParseRigidVertexLayout(
            layout_table, layout_count, vb0_layout_idx, vb0_stride, has_vb1, vb1_layout_idx,
            vb1_stride);
        if (!rv.valid) {
            continue;
        }
        if (is_global_bone && model_bone_count > 1 && shadow_buf_bones != nullptr && rv.has_nrm) {
            const GpuSkinEntityKey ekey{
                reinterpret_cast<u64>(entity_id),
                reinterpret_cast<u64>(model_res),
                static_cast<u32>(m) | 0x40000000u,
                eff_vert_cnt,
            };
            PendingRtTask pt{};
            pt.use_global_bones = true;
            pt.task.key = ekey;
            pt.task.src_vb0_va = vb0_va;
            pt.task.src_vb1_va = vb1_va;
            pt.task.src_vb0_bytes = vb0_bytes;
            pt.task.src_vb1_bytes = vb1_bytes;
            pt.task.bone_count = static_cast<u32>(model_bone_count);
            pt.task.strides_packed = PackGpuSkinStrides(rv.vb0_stride, rv.vb1_stride);
            pt.task.attr_pack0 = PackGpuSkinAttr0(rv.pos_off, rv.nrm_off, rv.tan_off, 0u);
            pt.task.attr_pack1 =
                PackGpuSkinAttr1(0u, static_cast<u16>(rv.flags | kGpuSkinFlagRigidNrmW));
            pt.task.entity_hash_lo = static_cast<u32>(GpuSkinEntityKeyHash{}(ekey));
            pt.task.gbuf_vfmt_meta = PackGpuSkinGbufVfmtMeta(rv.gbuf);
            pt.task.rt_only = 1u;

            const u32 p_idx = static_cast<u32>(loc_new_tasks.size());
            loc_new_tasks.push_back(std::move(pt));
            const u64 mhash = extract_rt_mat();
            for (u32 si = 0u; si < ib_matched; ++si) {
                LocalRtExtra ex{};
                ex.pending_task_local_idx = p_idx;
                ex.draw.mat_key_hash = mhash;
                ex.draw.ib_va = sub_ibs[si].ib_va;
                ex.draw.ib_bytes = sub_ibs[si].ib_bytes;
                ex.draw.first_index = sub_ibs[si].first_index;
                ex.draw.index_count = sub_ibs[si].index_count;
                ex.draw.vfmt_meta = loc_new_tasks[p_idx].task.gbuf_vfmt_meta;
                ex.draw.strides_packed = loc_new_tasks[p_idx].task.strides_packed;
                ex.draw.is_u32 = sub_ibs[si].is_u32;
                ex.draw.is_cutout = static_cast<u8>(is_cutout ? 1u : 0u);
                ex.draw.cull_none = sub_ibs[si].cull_none;
                ex.draw.is_dynamic_prop = 1u;
                ex.draw.from_main = static_cast<u8>(is_main ? 1u : 0u);
                loc_extras.push_back(ex);
            }
            continue;
        }

        // Case 5 (Class B2): Single-bone / non-global rigid `<Obj>` (doors, gates, elevators,
        // rolling barrels, standing clock parts, rigid weapons) -> cached Rigid BLAS + live 3x4.
        const float* rigid_mat = nullptr;
        if (is_global_bone && shadow_buf_bones != nullptr) {
            rigid_mat = shadow_buf_bones;
        } else if (gx_mat_data != nullptr) {
            const u16 single_bone =
                *reinterpret_cast<const u16*>(me + kMeshEntrySingleBoneIdxOffset);
            const u32 slot =
                (!is_global_bone && single_bone < gx_mat_count) ? single_bone : gx_root_slot;
            rigid_mat = gx_mat_data + static_cast<std::size_t>(slot) * 12u;
        }
        float wr0[4]{1.0f, 0.0f, 0.0f, 0.0f};
        float wr1[4]{0.0f, 1.0f, 0.0f, 0.0f};
        float wr2[4]{0.0f, 0.0f, 1.0f, 0.0f};
        if (!CopyFiniteTransform3x4(rigid_mat, wr0, wr1, wr2)) {
            continue;
        }
        const u64 mhash = extract_rt_mat();
        const u8 is_player_ent =
            BbGuestHooks::IsLocalPlayerModelIns(reinterpret_cast<u64>(entity_id)) ? 1u : 0u;
        for (u32 si = 0u; si < ib_matched; ++si) {
            GpuSkinRtRigidCpuDraw rd{};
            rd.vb0_va = vb0_va;
            rd.vb0_bytes = vb0_bytes;
            rd.vb1_va = vb1_va;
            rd.vb1_bytes = vb1_bytes;
            rd.ib_va = sub_ibs[si].ib_va;
            rd.ib_bytes = sub_ibs[si].ib_bytes;
            rd.first_index = sub_ibs[si].first_index;
            rd.index_count = sub_ibs[si].index_count;
            rd.vertex_count = eff_vert_cnt;
            rd.mat_key_hash = mhash;
            rd.vb0_stride = rv.vb0_stride;
            rd.vb1_stride = rv.vb1_stride;
            rd.pos_off = rv.pos_off;
            rd.nrm_off = rv.nrm_off;
            rd.uv_off = rv.gbuf.uv_off;
            rd.uv_fmt = rv.gbuf.uv_fmt;
            rd.is_u32 = sub_ibs[si].is_u32;
            rd.is_cutout = static_cast<u8>(is_cutout ? 1u : 0u);
            rd.cull_none = sub_ibs[si].cull_none;
            rd.has_nrm = static_cast<u8>(rv.has_nrm ? 1u : 0u);
            rd.nrm_stream1 = static_cast<u8>(rv.nrm_stream1 ? 1u : 0u);
            rd.has_uv = static_cast<u8>(rv.gbuf.has_uv ? 1u : 0u);
            rd.uv_is_pair = static_cast<u8>(rv.gbuf.uv_is_pair ? 1u : 0u);
            rd.uv_stream1 = static_cast<u8>(rv.gbuf.uv_stream1 ? 1u : 0u);
            rd.from_main = static_cast<u8>(is_main ? 1u : 0u);
            rd.is_player = is_player_ent;
            std::memcpy(rd.world_row0, wr0, 16u);
            std::memcpy(rd.world_row1, wr1, 16u);
            std::memcpy(rd.world_row2, wr2, 16u);
            loc_rigids.push_back(rd);
        }
    }

    if (loc_extras.empty() && loc_cloths.empty() && loc_rigids.empty()) {
        return;
    }

    // Commit collected RT draws & RT-only tasks under a single short lock.
    std::scoped_lock lk(g_cpu1_stage.mutex);
    const u32 max_verts = g_gpu_skinning_max_verts.load(std::memory_order_relaxed);
    const u32 cpu1_vert_cap = Cpu1SafeVertexBudget(max_verts);
    const u32 max_tasks = g_gpu_skinning_max_tasks.load(std::memory_order_relaxed);
    const u32 max_bones = g_gpu_skinning_max_bones.load(std::memory_order_relaxed);

    bool global_bones_staged = false;
    u32 global_bone_base = 0u;
    u64 global_bone_hash = 0u;
    std::vector<u32> committed_task_ids(loc_new_tasks.size(), 0xFFFFFFFFu);

    for (std::size_t ti = 0u; ti < loc_new_tasks.size(); ++ti) {
        auto& pt = loc_new_tasks[ti];
        if (g_cpu1_stage.snap.tasks.size() >= max_tasks ||
            g_cpu1_stage.snap.total_verts_planned + pt.task.key.vertex_count > cpu1_vert_cap) {
            break;
        }
        if (pt.use_global_bones) {
            if (!global_bones_staged) {
                if (!shadow_buf_bones || model_bone_count <= 0) {
                    continue;
                }
                const u32 bcnt = static_cast<u32>(model_bone_count);
                if (g_cpu1_stage.snap.bones.size() + bcnt > max_bones) {
                    continue;
                }
                global_bone_base = static_cast<u32>(g_cpu1_stage.snap.bones.size());
                const std::size_t bbytes = static_cast<std::size_t>(bcnt) * sizeof(GpuSkinBone3x4);
                g_cpu1_stage.snap.bones.resize(global_bone_base + bcnt);
                std::memcpy(g_cpu1_stage.snap.bones.data() + global_bone_base, shadow_buf_bones,
                            bbytes);
                global_bone_hash = XXH3_64bits(shadow_buf_bones, bbytes);
                if (global_bone_hash == 0u) global_bone_hash = 1u;
                global_bones_staged = true;
            }
            pt.task.bone_base_idx = global_bone_base;
            pt.task.bone_palette_hash = global_bone_hash;
        } else {
            const u32 bcnt = static_cast<u32>(pt.custom_bones.size());
            if (bcnt == 0u || g_cpu1_stage.snap.bones.size() + bcnt > max_bones) {
                continue;
            }
            const u32 base_idx = static_cast<u32>(g_cpu1_stage.snap.bones.size());
            const std::size_t bbytes = static_cast<std::size_t>(bcnt) * sizeof(GpuSkinBone3x4);
            g_cpu1_stage.snap.bones.resize(base_idx + bcnt);
            std::memcpy(g_cpu1_stage.snap.bones.data() + base_idx, pt.custom_bones.data(), bbytes);
            u64 bhash = XXH3_64bits(pt.custom_bones.data(), bbytes);
            if (bhash == 0u) bhash = 1u;
            pt.task.bone_base_idx = base_idx;
            pt.task.bone_palette_hash = bhash;
        }
        const u32 new_idx = static_cast<u32>(g_cpu1_stage.snap.tasks.size());
        g_cpu1_stage.snap.tasks.push_back(pt.task);
        g_cpu1_stage.snap.total_verts_planned += pt.task.key.vertex_count;
        committed_task_ids[ti] = new_idx;
    }

    for (auto& ex : loc_extras) {
        u32 final_tid = ex.existing_task_idx;
        if (final_tid == 0xFFFFFFFFu && ex.pending_task_local_idx < committed_task_ids.size()) {
            final_tid = committed_task_ids[ex.pending_task_local_idx];
        }
        if (final_tid != 0xFFFFFFFFu) {
            ex.draw.task_idx = final_tid;
            g_cpu1_stage.snap.rt_extra_draws.push_back(ex.draw);
        }
    }
    if (!loc_cloths.empty()) {
        constexpr std::size_t kMaxRtClothBlobBytesPerFrame = 16u << 20;
        u32 blob_base = 0xFFFFFFFFu;
        if (!loc_cloth_blob.empty()) {
            auto& dst_blob = g_cpu1_stage.snap.rt_cloth_vb_blob;
            const std::size_t aligned = (dst_blob.size() + 15u) & ~std::size_t(15u);
            if (aligned + loc_cloth_blob.size() <= kMaxRtClothBlobBytesPerFrame) {
                dst_blob.resize(aligned + loc_cloth_blob.size());
                std::memcpy(dst_blob.data() + aligned, loc_cloth_blob.data(), loc_cloth_blob.size());
                blob_base = static_cast<u32>(aligned);
            }
        }
        for (auto& cd : loc_cloths) {
            if (cd.cloth_blob_offset != 0xFFFFFFFFu) {
                cd.cloth_blob_offset =
                    (blob_base != 0xFFFFFFFFu) ? (blob_base + cd.cloth_blob_offset) : 0xFFFFFFFFu;
            }
            g_cpu1_stage.snap.rt_cloth_draws.push_back(cd);
        }
    }
    if (!loc_rigids.empty()) {
        g_cpu1_stage.snap.rt_rigid_draws.insert(g_cpu1_stage.snap.rt_rigid_draws.end(),
                                                loc_rigids.begin(), loc_rigids.end());
    }
    for (auto& mc : loc_mats) {
        if (g_cpu1_stage.seen_rt_mat_cands.emplace(mc.mat_key_hash).second) {
            g_cpu1_stage.snap.rt_mat_candidates.push_back(std::move(mc));
        }
    }
}

void LogAuditUnsupportedVfmt(const u8* model_res, s32 mesh_idx, const char* reason, u16 num_vbs,
                             u32 vb0_layout_idx, u32 vb0_stride, bool has_vb1, u32 vb1_layout_idx,
                             u32 vb1_stride, const u8* layout_table, u32 layout_count) noexcept {
    const u64 key = (reinterpret_cast<u64>(model_res) << 12u) ^ static_cast<u64>(mesh_idx);
    u32 idx = 0u;
    {
        std::scoped_lock alk(g_audit_cov.mutex);
        if (g_audit_cov.vfmt_logged_count >= 3u) {
            return;
        }
        if (!g_audit_cov.vfmt_logged_keys.emplace(key).second) {
            return;
        }
        idx = ++g_audit_cov.vfmt_logged_count;
    }

    auto format_layout = [&](u32 lay_idx) -> std::string {
        if (!IsSaneGuestPtr(layout_table) || lay_idx >= layout_count || layout_count > 256u) {
            return "bad";
        }
        const u8* ble = layout_table + static_cast<std::size_t>(lay_idx) * kBufferLayoutEntryStride;
        const u8* elems = *reinterpret_cast<const u8* const*>(ble + kBufferLayoutElemArrayOffset);
        const u32 elem_count = *reinterpret_cast<const u32*>(ble + kBufferLayoutElemCountOffset);
        if (!IsSaneGuestPtr(elems) || elem_count == 0u || elem_count > 32u) {
            return "empty";
        }
        std::string s;
        for (u32 ei = 0u; ei < elem_count; ++ei) {
            const u8* ve = elems + static_cast<std::size_t>(ei) * kVertexElemStride;
            const u32 sem = *reinterpret_cast<const u32*>(ve + kVertexElemSemanticOffset);
            const u32 sidx = *reinterpret_cast<const u32*>(ve + kVertexElemSemIdxOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ve + kVertexElemFormatOffset);
            const u32 boff = *reinterpret_cast<const u32*>(ve + kVertexElemByteOffsetOffset);
            char buf[40];
            std::snprintf(buf, sizeof(buf), "%s%u:%u:f%u@%u", (ei > 0u) ? "," : "", sem, sidx, fmt,
                          boff);
            s += buf;
        }
        return s;
    };

    const std::string l0 = format_layout(vb0_layout_idx);
    const std::string l1 = has_vb1 ? format_layout(vb1_layout_idx) : "none";
    std::fprintf(
        stderr,
        "[VkGpuSkinning][audit-vfmt] #%u reason=%s model_res=0x%llx mesh=%d num_vbs=%u | "
        "vb0(lay=%u str=%u [%s]) vb1(lay=%u str=%u [%s])\n",
        idx, reason, static_cast<unsigned long long>(reinterpret_cast<u64>(model_res)), mesh_idx,
        static_cast<u32>(num_vbs), vb0_layout_idx, vb0_stride, l0.c_str(), vb1_layout_idx,
        vb1_stride, l1.c_str());
}

// Sealed Step 3.2B-1 helper: extracts UTF-16LE SPX shader stem pointer & ASCII preview from `flverMat`.
void ExtractFlverSpxStem(const u8* flver_mat, const char16_t*& out_ptr, std::size_t& out_len,
                         char (&out_ascii)[48]) noexcept {
    out_ptr = nullptr;
    out_len = 0u;
    out_ascii[0] = '\0';
    if (!IsSaneGuestPtr(flver_mat)) {
        return;
    }
    const u64 len = *reinterpret_cast<const u64*>(flver_mat + kFlverMatSpxStrLenOffset);
    const u64 cap = *reinterpret_cast<const u64*>(flver_mat + kFlverMatSpxStrCapOffset);
    if (len == 0u || len > 256u) {
        return;
    }
    const char16_t* spx =
        (cap >= 8u)
            ? *reinterpret_cast<const char16_t* const*>(flver_mat + kFlverMatSpxStrDataOffset)
            : reinterpret_cast<const char16_t*>(flver_mat + kFlverMatSpxStrDataOffset);
    if (!IsSaneGuestPtr(spx)) {
        return;
    }
    out_ptr = spx;
    out_len = static_cast<std::size_t>(len);
    std::size_t n = 0u;
    while (n + 1u < sizeof(out_ascii) && n < out_len) {
        const u16 ch = static_cast<u16>(spx[n]);
        out_ascii[n++] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
    }
    out_ascii[n] = '\0';
}

void LogGbufSpxRejectedOnce(const char* spx_ascii, u32 mat_flags, u32 info8c,
                            s32 mesh_idx) noexcept {
    const char* stem = (spx_ascii && spx_ascii[0] != '\0') ? spx_ascii : "<empty>";
    u32 idx = 0u;
    {
        std::scoped_lock lk(g_gbuf_spx_rej_mutex);
        if (g_gbuf_spx_rej_count >= 5u) {
            return;
        }
        if (!g_gbuf_spx_rej_logged.emplace(stem).second) {
            return;
        }
        idx = ++g_gbuf_spx_rej_count;
    }
    std::fprintf(stderr,
                 "[VkGpuSkinning][gbuf_spx_rej] #%u spx=\"%s\" mat_flags=0x%x info8c=%u mesh=%d\n",
                 idx, stem, mat_flags, info8c, mesh_idx);
}

template <std::size_t N>
[[nodiscard]] bool U16EqualsAsciiSkin(const char16_t* str, const char (&lit)[N]) noexcept {
    if (!str) {
        return false;
    }
    constexpr std::size_t nlen = N - 1u;
    for (std::size_t i = 0u; i < nlen; ++i) {
        if (static_cast<u16>(str[i]) != static_cast<u8>(lit[i])) {
            return false;
        }
    }
    return str[nlen] == 0u;
}

[[nodiscard]] int MapSkinTextureSemanticToMatSlot(const char16_t* sem_name, u32 tex_type,
                                                  s32 ps_slot) noexcept {
    if (IsSaneGuestPtr(sem_name) && sem_name[0] != 0u) {
        if (U16EqualsAsciiSkin(sem_name, "g_DiffuseTexture") ||
            U16EqualsAsciiSkin(sem_name, "g_Diffuse")) {
            return static_cast<int>(kMatTexDiffuse0);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_BumpmapTexture")) {
            return static_cast<int>(kMatTexNormal0);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_SpecularTexture")) {
            return static_cast<int>(kMatTexSpec0);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_ShininessTexture")) {
            return static_cast<int>(kMatTexShininess0);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_DiffuseTexture2")) {
            return static_cast<int>(kMatTexDiffuse1);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_BumpmapTexture2")) {
            return static_cast<int>(kMatTexNormal1);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_SpecularTexture2")) {
            return static_cast<int>(kMatTexSpec1);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_ShininessTexture2")) {
            return static_cast<int>(kMatTexShininess1);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_BlendMaskTexture")) {
            return static_cast<int>(kMatTexBlendMask);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_DetailBumpmapTexture")) {
            return static_cast<int>(kMatTexDetailBump);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_EmissiveTexture")) {
            return static_cast<int>(kMatTexEmissive);
        }
        if (U16EqualsAsciiSkin(sem_name, "g_EmissiveTexture2")) {
            return static_cast<int>(kMatTexLightmapDol2);
        }
        return -1;
    }
    switch (tex_type) {
    case 1u: return (ps_slot == 0) ? static_cast<int>(kMatTexDiffuse0) : -1;
    case 2u: return (ps_slot == 1) ? static_cast<int>(kMatTexSpec0) : -1;
    case 3u: return (ps_slot == 2) ? static_cast<int>(kMatTexShininess0) : -1;
    case 5u: return (ps_slot == 3) ? static_cast<int>(kMatTexNormal0) : -1;
    case 6u: return (ps_slot == 4) ? static_cast<int>(kMatTexDetailBump) : -1;
    case 9u: return static_cast<int>(kMatTexBlendMask);
    default: return -1;
    }
}

[[nodiscard]] u32 EncodeFlverWrapModeSkin(u8 wrap_u, u8 wrap_v) noexcept {
    if (wrap_u != 0u && wrap_v != 0u) return 0u;
    if (wrap_u == 0u && wrap_v == 0u) return 1u;
    return (wrap_u == 0u) ? 2u : 3u;
}

/// Sealed Step 3.2B-1 material texture + CB extractor (1:1 parity with Module 2 `extractMaterial`
/// + `evalCb[24]` `g_BloodAmount`; uses `PS4_SYSV_ABI` on every guest vtable call!).
void ExtractSkinnedGbufMaterialCpu1(const u8* resolved_mat, const u8* flver_mat, void* tex_ovr,
                                    u64 ge_image_base, GpuSkinGbufCpuCandidate& out) noexcept {
    u64 h = 0xcbf29ce484222325ULL;
    auto mix64 = [&](u64 v) noexcept {
        h ^= v;
        h *= 0x100000001b3ULL;
    };
    auto mix_f32 = [&](float f) noexcept {
        u32 bits = 0u;
        std::memcpy(&bits, &f, 4u);
        mix64(bits);
    };

    mix64(out.bucket);
    mix64(out.mat_flags);
    mix64(out.info8c);
    mix64(out.cull_none);

    // 1. Extract texture VAs, sRGB mask, UV scales, wrap modes & forward raw 8-dword T#s to Bindless.
    bool has_emissive_tex = false;
    if (IsSaneGuestPtr(resolved_mat) && ge_image_base != 0ULL) {
        const u8* base =
            *reinterpret_cast<const u8* const*>(resolved_mat + kResolvedMatTexBeginOffset);
        const u8* end =
            *reinterpret_cast<const u8* const*>(resolved_mat + kResolvedMatTexEndOffset);
        if (IsSaneGuestPtr(base) && IsSaneGuestPtr(end) && end > base) {
            const std::size_t count = static_cast<std::size_t>(end - base) / kMatTexEntryStride;
            if (count > 0u && count <= 32u) {
                const u64 expected_srv_vtbl = ge_image_base + kVmaVtblCgShaderResourceView;
                using GetPtrFn = const u8*(PS4_SYSV_ABI*)(void*);
                using GetTexOvrFn = const u8*(PS4_SYSV_ABI*)(void*, u32);
                u8 group_wrap_set = 0u;
                u32 collected_tsharps[12][8];
                u32 collected_count = 0u;

                for (std::size_t i = 0u; i < count; ++i) {
                    const u8* entry = base + i * kMatTexEntryStride;
                    const s32 ps_slot = *reinterpret_cast<const s32*>(entry + kMatTexEntrySlotOffset);
                    const u32 tex_type = *reinterpret_cast<const u32*>(entry + kMatTexEntryTypeOffset);
                    const char16_t* sem_name = *reinterpret_cast<const char16_t* const*>(
                        entry + kMatTexEntrySemNameOffset);
                    const int dst_idx = MapSkinTextureSemanticToMatSlot(sem_name, tex_type, ps_slot);
                    if (dst_idx < 0 || dst_idx >= static_cast<int>(kMatTexSlotCount)) {
                        continue;
                    }

                    const u32 wrap_mode = EncodeFlverWrapModeSkin(entry[kMatTexEntryWrapUOffset],
                                                                  entry[kMatTexEntryWrapVOffset]);
                    auto set_group_wrap = [&](u32 group, bool force) noexcept {
                        const u8 bit = static_cast<u8>(1u << group);
                        if (force || (group_wrap_set & bit) == 0u) {
                            group_wrap_set |= bit;
                            out.sampler_wrap_pack =
                                (out.sampler_wrap_pack & ~(3u << (group * 2u))) |
                                (wrap_mode << (group * 2u));
                        }
                    };
                    const float sx = *reinterpret_cast<const float*>(entry + kMatTexEntryUvScaleXOffset);
                    const float sy = *reinterpret_cast<const float*>(entry + kMatTexEntryUvScaleYOffset);
                    const bool scale_ok =
                        std::isfinite(sx) && std::isfinite(sy) && sx != 0.0f && sy != 0.0f;
                    if (dst_idx == 0) {
                        set_group_wrap(0u, true);
                        if (scale_ok) { out.uv_scale01[0] = sx; out.uv_scale01[1] = sy; }
                    } else if (dst_idx == 1) {
                        set_group_wrap(0u, false);
                        if (scale_ok) { out.uv_scale23[0] = sx; out.uv_scale23[1] = sy; }
                    } else if (dst_idx == 2 || dst_idx == 3) {
                        set_group_wrap(0u, false);
                    } else if (dst_idx == 4) {
                        set_group_wrap(1u, true);
                        if (scale_ok) { out.uv_scale01[2] = sx; out.uv_scale01[3] = sy; }
                    } else if (dst_idx == 5 || dst_idx == 6 || dst_idx == 7) {
                        set_group_wrap(1u, false);
                    } else if (dst_idx == 8) {
                        set_group_wrap(1u, false);
                        if (scale_ok) { out.uv_scale23[2] = sx; out.uv_scale23[3] = sy; }
                    } else if (dst_idx == 9) {
                        set_group_wrap(2u, true);
                    } else if (dst_idx == static_cast<int>(kMatTexEmissive)) {
                        set_group_wrap(3u, true);
                        has_emissive_tex = true;
                    }

                    const u8* tex_wrap = nullptr;
                    if (IsSaneGuestPtr(tex_ovr)) {
                        const u32 ovr_key =
                            *reinterpret_cast<const u32*>(entry + kMatTexEntryOvrKeyOffset);
                        void* const* ovt = *reinterpret_cast<void* const* const*>(tex_ovr);
                        if (IsSaneGuestPtr(ovt) && IsSaneGuestPtr(ovt[3])) {
                            const u8* w = reinterpret_cast<GetTexOvrFn>(ovt[3])(tex_ovr, ovr_key);
                            if (IsSaneGuestPtr(w)) {
                                tex_wrap = w;
                            }
                        }
                    }
                    if (!tex_wrap) {
                        void* slot_obj =
                            *reinterpret_cast<void* const*>(entry + kMatTexEntrySlotObjOffset);
                        if (!IsSaneGuestPtr(slot_obj)) {
                            continue;
                        }
                        void* const* svt = *reinterpret_cast<void* const* const*>(slot_obj);
                        if (!IsSaneGuestPtr(svt) || !IsSaneGuestPtr(svt[3])) {
                            continue;
                        }
                        tex_wrap = reinterpret_cast<GetPtrFn>(svt[3])(slot_obj);
                        if (!IsSaneGuestPtr(tex_wrap)) {
                            continue;
                        }
                    }
                    void* const* wvt = *reinterpret_cast<void* const* const*>(tex_wrap);
                    if (!IsSaneGuestPtr(wvt) || !IsSaneGuestPtr(wvt[3])) {
                        continue;
                    }
                    const u8* srv =
                        reinterpret_cast<GetPtrFn>(wvt[3])(const_cast<u8*>(tex_wrap));
                    if (!IsSaneGuestPtr(srv) ||
                        *reinterpret_cast<const u64*>(srv) != expected_srv_vtbl) {
                        continue;
                    }
                    const u64 q0 = *reinterpret_cast<const u64*>(srv + kCgSrvTSharpOffset);
                    const u64 q1 = *reinterpret_cast<const u64*>(srv + kCgSrvTSharpOffset + 8u);
                    if (((q1 >> 60u) & 0xFu) != 9u) { // Gcn::ImageType::Color2D
                        continue;
                    }
                    const u64 guest_va = (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
                    if (guest_va == 0ULL) {
                        continue;
                    }
                    const u32 data_fmt = static_cast<u32>((q0 >> 52u) & 0x3Fu);
                    const u32 num_fmt = static_cast<u32>((q0 >> 58u) & 0xFu);
                    const bool is_srgb =
                        (num_fmt == 9u) &&
                        (data_fmt == 1u || data_fmt == 3u || data_fmt == 10u || data_fmt == 35u ||
                         data_fmt == 36u || data_fmt == 37u || data_fmt == 41u);
                    out.tex_guest_addrs[dst_idx] = guest_va;
                    out.tex_present_mask |= static_cast<u16>(1u << dst_idx);
                    if (is_srgb) {
                        out.tex_srgb_mask |= static_cast<u16>(1u << dst_idx);
                    }
                    if (collected_count < 12u) {
                        std::memcpy(collected_tsharps[collected_count], srv + kCgSrvTSharpOffset, 32u);
                        ++collected_count;
                    }
                }
                if (collected_count > 0u) {
                    BindlessRegistry::NoteMaterialTexTSharpsGlobal(&collected_tsharps[0][0],
                                                                   collected_count);
                }
            }
        }
    }

    // 2. Evaluate static `flverMat` CB constants (`diff`, `spec`, `gloss`, `alpha_ref`, `dither`,
    //    `alpha_pass`, `blood_amount = evalCb[24]`, and `g_GlowScale` for PT-2B emissives).
    float extracted_glow_scale = 0.0f;
    if (IsSaneGuestPtr(flver_mat)) {
        const u8* cb_state =
            *reinterpret_cast<const u8* const*>(flver_mat + kFlverMatCbStatePtrOffset);
        if (IsSaneGuestPtr(cb_state)) {
            const float* cb_data =
                *reinterpret_cast<const float* const*>(cb_state + kCbStateDataPtrOffset);
            const u32 reg_count = *reinterpret_cast<const u32*>(cb_state + kCbStateRegCountOffset);
            if (IsSaneGuestPtr(cb_data) && reg_count > 0u && reg_count <= 64u) {
                const u32 dwords = std::min<u32>(reg_count * 4u, 32u);
                const u32 eval_regs = dwords / 4u;
                float eval_cb[32]{};
                std::memcpy(eval_cb, cb_data, static_cast<std::size_t>(dwords) * sizeof(float));

                if (ge_image_base != 0ULL) {
                    void* const* p_begin = *reinterpret_cast<void* const* const*>(
                        flver_mat + kFlverMatActiveParamBeginOffset);
                    void* const* p_end = *reinterpret_cast<void* const* const*>(
                        flver_mat + kFlverMatActiveParamEndOffset);
                    if (IsSaneGuestPtr(p_begin) && IsSaneGuestPtr(p_end) && p_end > p_begin) {
                        const std::size_t param_count = static_cast<std::size_t>(p_end - p_begin);
                        if (param_count <= 256u) {
                            const u64 vfn_scaled = ge_image_base + kMatParamVfn10ScaledColor;
                            const u64 vfn_dispatch = ge_image_base + kMatParamVfn10Dispatch;
                            const u64 vfn_spec = ge_image_base + kMatParamVfn10SpecularPower;
                            const u64 vfn_alpha = ge_image_base + kMatParamVfn10AlphaCutout;
                            const u64 fn_basic = ge_image_base + kMatParamApplyFnBasic;
                            for (std::size_t pi = 0u; pi < param_count; ++pi) {
                                const auto* param = static_cast<const u8*>(p_begin[pi]);
                                if (!IsSaneGuestPtr(param)) continue;
                                const auto* vtbl = *reinterpret_cast<const u64* const*>(param);
                                if (!IsSaneGuestPtr(vtbl)) continue;
                                const u64 vfn10 = vtbl[2];
                                // Sealed (`boot.bin` 0x1d55889): `param + 0x08` -> `nameDesc` ->
                                // `+0x00` UTF-16LE parameter name (`g_GlowScale`).
                                const auto* name_desc =
                                    *reinterpret_cast<const u8* const*>(param + 0x08u);
                                if (IsSaneGuestPtr(name_desc)) {
                                    const char16_t* p_name =
                                        *reinterpret_cast<const char16_t* const*>(name_desc);
                                    if (IsSaneGuestPtr(p_name) &&
                                        U16EqualsAsciiSkin(p_name, "g_GlowScale")) {
                                        const auto* gv = reinterpret_cast<const float*>(
                                            param + kMatParamValueVec4Offset);
                                        if (std::isfinite(gv[0]) && std::isfinite(gv[1]) &&
                                            std::isfinite(gv[2])) {
                                            const float rgb_lum =
                                                0.2126f * gv[0] + 0.7152f * gv[1] + 0.0722f * gv[2];
                                            float mult = 1.0f;
                                            if (vfn10 == vfn_scaled) {
                                                const float sc = *reinterpret_cast<const float*>(
                                                    param + kMatParamColorScaleOffset);
                                                mult = (std::isfinite(sc) && sc > 0.0f) ? sc : 1.0f;
                                            } else if (std::isfinite(gv[3]) && gv[3] > 0.0f) {
                                                mult = gv[3];
                                            }
                                            const float gs = rgb_lum * mult;
                                            if (std::isfinite(gs) && gs > 0.05f) {
                                                extracted_glow_scale = std::min(gs, 8.0f);
                                            }
                                        }
                                    }
                                }
                                if (vfn10 == vfn_scaled) {
                                    const u32 reg_idx = *reinterpret_cast<const u32*>(
                                        param + kMatParamRegIndexOffset);
                                    if (reg_idx < eval_regs) {
                                        const float scale = *reinterpret_cast<const float*>(
                                            param + kMatParamColorScaleOffset);
                                        const auto* vals = reinterpret_cast<const float*>(
                                            param + kMatParamValueVec4Offset);
                                        eval_cb[reg_idx * 4u + 0u] = vals[0] * scale;
                                        eval_cb[reg_idx * 4u + 1u] = vals[1] * scale;
                                        eval_cb[reg_idx * 4u + 2u] = vals[2] * scale;
                                        eval_cb[reg_idx * 4u + 3u] = 1.0f;
                                    }
                                } else if (vfn10 == vfn_spec) {
                                    if (2u < eval_regs) {
                                        const auto* sp = reinterpret_cast<const float*>(
                                            param + kMatParamSpecPowerVec3Offset);
                                        eval_cb[8u] = sp[0];
                                        eval_cb[9u] = sp[1];
                                        eval_cb[10u] = sp[2];
                                        eval_cb[11u] = 0.0f;
                                    }
                                } else if (vfn10 == vfn_alpha) {
                                    const s32 reg_s = *reinterpret_cast<const s32*>(
                                        param + kMatParamAlphaRegIdxOffset);
                                    if (reg_s >= 0 && static_cast<u32>(reg_s) < eval_regs) {
                                        const auto* p20 = *reinterpret_cast<const u8* const*>(
                                            param + kMatParamAlphaPassObjOffset);
                                        const float alpha_pass =
                                            (IsSaneGuestPtr(p20) &&
                                             *reinterpret_cast<const u32*>(p20 + 0x10u) != 0u)
                                                ? 1.0f
                                                : 0.0f;
                                        const u32 p10 = *reinterpret_cast<const u32*>(
                                            param + kMatParamAlphaRefIntOffset);
                                        const u32 p14 = *reinterpret_cast<const u32*>(
                                            param + kMatParamAlphaDitherIntOffset);
                                        const u32 base_dw = static_cast<u32>(reg_s) * 4u;
                                        if (p10 != 0u) {
                                            eval_cb[base_dw + 0u] =
                                                (static_cast<float>(p10) - 0.0001f) / 255.0f;
                                            eval_cb[base_dw + 1u] = static_cast<float>(p14) / 255.0f;
                                        } else {
                                            eval_cb[base_dw + 0u] = -100.0f;
                                            eval_cb[base_dw + 1u] = 0.0f;
                                        }
                                        eval_cb[base_dw + 2u] = alpha_pass;
                                        eval_cb[base_dw + 3u] = 0.0f;
                                    }
                                } else if (vfn10 == vfn_dispatch) {
                                    u64 apply_fn = *reinterpret_cast<const u64*>(
                                        param + kMatParamApplyCbFnPtrOffset);
                                    if ((apply_fn & 1ULL) != 0ULL) {
                                        const std::ptrdiff_t adj =
                                            *reinterpret_cast<const std::ptrdiff_t*>(
                                                param + kMatParamApplyCbFnPtrOffset + 8u);
                                        const auto* adj_obj = param + adj;
                                        if (IsSaneGuestPtr(adj_obj)) {
                                            const auto* adj_vtbl =
                                                *reinterpret_cast<const u64* const*>(adj_obj);
                                            if (IsSaneGuestPtr(adj_vtbl)) {
                                                apply_fn = *reinterpret_cast<const u64*>(
                                                    reinterpret_cast<const u8*>(adj_vtbl) +
                                                    (apply_fn - 1ULL));
                                            }
                                        }
                                    }
                                    if (apply_fn == fn_basic) {
                                        const u32 reg_idx = *reinterpret_cast<const u32*>(
                                            param + kMatParamRegIndexOffset);
                                        const u32 elem_cnt = *reinterpret_cast<const u32*>(
                                            param + kMatParamElemCountOffset);
                                        const auto* vals = reinterpret_cast<const float*>(
                                            param + kMatParamValueVec4Offset);
                                        if (reg_idx < eval_regs) {
                                            if (elem_cnt >= 2u) {
                                                std::memcpy(eval_cb + reg_idx * 4u, vals, 16u);
                                            } else {
                                                const u32 comp = *reinterpret_cast<const u32*>(
                                                    param + kMatParamCompIndexOffset);
                                                if (comp < 4u) {
                                                    eval_cb[reg_idx * 4u + comp] = vals[0];
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                for (u32 i = 0u; i < 3u && i < dwords; ++i) {
                    if (std::isfinite(eval_cb[i])) out.diffuse_tint[i] = eval_cb[i];
                }
                for (u32 i = 0u; i < 3u && (4u + i) < dwords; ++i) {
                    if (std::isfinite(eval_cb[4u + i])) out.spec_tint[i] = eval_cb[4u + i];
                }
                if (8u < dwords && std::isfinite(eval_cb[8u])) {
                    out.gloss_scale = eval_cb[8u] * 0.00390625f;
                }
                if (20u < dwords && std::isfinite(eval_cb[20u])) {
                    out.alpha_ref = eval_cb[20u];
                }
                if (21u < dwords && std::isfinite(eval_cb[21u])) {
                    out.dither_scale = eval_cb[21u];
                }
                if (22u < dwords && std::isfinite(eval_cb[22u])) {
                    out.alpha_pass = eval_cb[22u];
                }
                if (24u < dwords && std::isfinite(eval_cb[24u])) {
                    out.blood_amount = eval_cb[24u];
                }
            }
        }
    }

    const bool spx_has_emi = (std::strstr(out.spx_name, "Emi") != nullptr);
    const bool spx_is_ghost = (std::strstr(out.spx_name, "Ghost") != nullptr);
    if (!spx_is_ghost && (has_emissive_tex || spx_has_emi)) {
        out.is_emissive = 1u;
        out.emissive_glow_scale = (extracted_glow_scale > 0.05f) ? extracted_glow_scale : 1.0f;
    }

    for (u32 i = 0u; i < kMatTexSlotCount; ++i) {
        mix64(out.tex_guest_addrs[i]);
    }
    mix64((static_cast<u64>(out.tex_srgb_mask) << 16u) | out.tex_present_mask);
    mix64(out.sampler_wrap_pack);
    for (u32 i = 0u; i < 4u; ++i) {
        mix_f32(out.uv_scale01[i]);
        mix_f32(out.uv_scale23[i]);
    }
    for (u32 i = 0u; i < 3u; ++i) {
        mix_f32(out.diffuse_tint[i]);
        mix_f32(out.spec_tint[i]);
    }
    mix_f32(out.alpha_pass);
    mix_f32(out.gloss_scale);
    mix_f32(out.alpha_ref);
    mix_f32(out.dither_scale);
    if (out.is_emissive != 0u) {
        mix64(0xE115517EULL);
        mix_f32(out.emissive_glow_scale);
    }
    h ^= h >> 33u;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33u;
    out.mat_key_hash = (h != 0ULL) ? h : 1ULL;
}

// Inline Park-Miller hash + safe Dinkumware bucket lookups (1:1 `game_engine_adhoc_gx.cpp:407-539`,
// read-only and guarded by `IsSaneGuestPtr` so CPU-1 workers never fault on uninitialized banks).
[[nodiscard]] inline u64 SkinDinkumHashU32(u32 key) noexcept {
    const u64 x = static_cast<u64>(key) ^ 0xdeadbeefULL;
    const s64 q = static_cast<s64>(x / 127773ULL);
    const s64 r = static_cast<s64>(x - static_cast<u64>(q) * 127773ULL);
    const s64 d = r * 16807LL - q * 2836LL;
    return (d >= 0) ? static_cast<u64>(d) : static_cast<u64>(d + 0x7fffffffffffffffLL);
}

[[nodiscard]] inline const u8* SkinDinkumBucketFind(const u8* map_base, u32 key) noexcept {
    if (!IsSaneGuestPtr(map_base)) {
        return nullptr;
    }
    const u64 mask = *reinterpret_cast<const u64*>(map_base + 0x40u);
    const u64 maxidx = *reinterpret_cast<const u64*>(map_base + 0x48u);
    if (mask == 0ULL || maxidx == 0ULL || maxidx > 0x100000ULL) {
        return nullptr;
    }
    u64 b = SkinDinkumHashU32(key) & mask;
    if (b >= maxidx) {
        b += ~(mask >> 1u);
    }
    if (b >= maxidx) {
        return nullptr;
    }
    const u8* head = *reinterpret_cast<const u8* const*>(map_base + 0x00u);
    const u8* vec = *reinterpret_cast<const u8* const*>(map_base + 0x20u);
    if (!IsSaneGuestPtr(head) || !IsSaneGuestPtr(vec)) {
        return nullptr;
    }
    const std::size_t off = static_cast<std::size_t>(b) * 48u;
    const u8* node = *reinterpret_cast<const u8* const*>(vec + off + 0x10u);
    if (!IsSaneGuestPtr(node) || node == head) {
        return nullptr;
    }
    const u8* last = *reinterpret_cast<const u8* const*>(vec + off + 0x28u);
    if (!IsSaneGuestPtr(last)) {
        return nullptr;
    }
    const u8* end_node = *reinterpret_cast<const u8* const*>(last);
    for (u32 iter = 0u; iter < 64u && IsSaneGuestPtr(node) && node != end_node; ++iter) {
        const u32 nk = *reinterpret_cast<const u32*>(node + 0x10u);
        if (nk < key) {
            node = *reinterpret_cast<const u8* const*>(node);
            continue;
        }
        if (nk == key) {
            return *reinterpret_cast<const u8* const*>(node + 0x18u);
        }
        break;
    }
    return nullptr;
}

template <std::size_t kOuterOff, std::size_t kFallbackOff>
[[nodiscard]] inline const u8* SkinNestedBankLookup(const u8* host, const u32* key_pair) noexcept {
    if (!IsSaneGuestPtr(host) || !IsSaneGuestPtr(key_pair)) {
        return nullptr;
    }
    u32 k0 = key_pair[0];
    u32 k1 = key_pair[1];
    if (k0 == 0xFFFFFFFFu && k1 == 0xFFFFFFFFu) {
        k0 = 1u;
        k1 = 0u;
    }
    const u8* outer_map = host + kOuterOff;
    if (const u8* inner = SkinDinkumBucketFind(outer_map, k0)) {
        if (const u8* val = SkinDinkumBucketFind(inner + 0x08u, k1)) {
            return val;
        }
    }
    if (k0 != 1u || k1 != 0u) {
        if (const u8* def_inner = SkinDinkumBucketFind(outer_map, 1u)) {
            if (const u8* val = SkinDinkumBucketFind(def_inner + 0x08u, 0u)) {
                return val;
            }
        }
    }
    return host + kFallbackOff;
}

[[nodiscard]] constexpr u64 SkinDinkumHashU64(u64 key) noexcept {
    const u64 x = (key & 0x7fffffffffffffffULL) ^ 0xdeadbeefULL;
    const s64 q = static_cast<s64>(x / 127773ULL);
    const s64 r = static_cast<s64>(x - static_cast<u64>(q) * 127773ULL);
    const s64 d = r * 16807LL - q * 2836LL;
    return (d >= 0) ? static_cast<u64>(d) : static_cast<u64>(d + 0x7fffffffffffffffLL);
}

[[nodiscard]] inline const u8* SkinDinkumBucketFindU64Node(const u8* map_base, u64 key,
                                                           u64 h) noexcept {
    if (!IsSaneGuestPtr(map_base)) {
        return nullptr;
    }
    const u64 mask = *reinterpret_cast<const u64*>(map_base + 0x40u);
    const u64 maxidx = *reinterpret_cast<const u64*>(map_base + 0x48u);
    if (mask == 0ULL || maxidx == 0ULL || maxidx > 0x100000ULL) {
        return nullptr;
    }
    u64 b = h & mask;
    if (b >= maxidx) {
        b += ~(mask >> 1u);
    }
    if (b >= maxidx) {
        return nullptr;
    }
    const u8* head = *reinterpret_cast<const u8* const*>(map_base + 0x00u);
    const u8* vec = *reinterpret_cast<const u8* const*>(map_base + 0x20u);
    if (!IsSaneGuestPtr(head) || !IsSaneGuestPtr(vec)) {
        return nullptr;
    }
    const std::size_t off = static_cast<std::size_t>(b) * 48u;
    const u8* node = *reinterpret_cast<const u8* const*>(vec + off + 0x10u);
    if (!IsSaneGuestPtr(node) || node == head) {
        return nullptr;
    }
    const u8* last = *reinterpret_cast<const u8* const*>(vec + off + 0x28u);
    if (!IsSaneGuestPtr(last)) {
        return nullptr;
    }
    const u8* end_node = *reinterpret_cast<const u8* const*>(last);
    for (u32 iter = 0u; iter < 64u && IsSaneGuestPtr(node) && node != end_node; ++iter) {
        const u64 nk = *reinterpret_cast<const u64*>(node + 0x10u);
        if (nk < key) {
            node = *reinterpret_cast<const u8* const*>(node);
            continue;
        }
        if (nk == key) {
            return node;
        }
        break;
    }
    return nullptr;
}

[[nodiscard]] inline const u8* SkinEnvProbeMapLookup(const u8* map_obj, u64 key) noexcept {
    if (!IsSaneGuestPtr(map_obj)) {
        return nullptr;
    }
    constexpr u64 kHashDef1 = SkinDinkumHashU64(0x0000000100000001ULL);
    constexpr u64 kHashDef2 = SkinDinkumHashU64(0xffffffffffffffffULL);
    const u8* mb = map_obj + 0x10u;
    if (const u8* n = SkinDinkumBucketFindU64Node(mb, key, SkinDinkumHashU64(key))) {
        return *reinterpret_cast<const u8* const*>(n + 0x18u);
    }
    if (const u8* n = SkinDinkumBucketFindU64Node(mb, 0x0000000100000001ULL, kHashDef1)) {
        return *reinterpret_cast<const u8* const*>(n + 0x18u);
    }
    if (const u8* n = SkinDinkumBucketFindU64Node(mb, 0xffffffffffffffffULL, kHashDef2)) {
        return *reinterpret_cast<const u8* const*>(n + 0x18u);
    }
    const u8* head = *reinterpret_cast<const u8* const*>(mb);
    return IsSaneGuestPtr(head) ? *reinterpret_cast<const u8* const*>(head + 0x18u) : nullptr;
}

[[nodiscard]] bool ExtractTextureTSharpFromGuestTexObj(void* tex_obj, u64 expected_srv_vtbl,
                                                       u32 out_tsharp[8]) noexcept {
    if (!IsSaneGuestPtr(tex_obj) || expected_srv_vtbl == 0ULL) {
        return false;
    }
    void* const* vt = *reinterpret_cast<void* const* const*>(tex_obj);
    if (!IsSaneGuestPtr(vt) || !IsSaneGuestPtr(vt[3])) {
        return false;
    }
    using GetSrvFn = const u8*(PS4_SYSV_ABI*)(void*);
    const u8* srv = reinterpret_cast<GetSrvFn>(vt[3])(tex_obj);
    if (!IsSaneGuestPtr(srv) || *reinterpret_cast<const u64*>(srv) != expected_srv_vtbl) {
        return false;
    }
    std::memcpy(out_tsharp, srv + kCgSrvTSharpOffset, 32u);
    const u64 base256 =
        static_cast<u64>(out_tsharp[0]) | (static_cast<u64>(out_tsharp[1] & 0xFFu) << 32u);
    return base256 != 0ULL;
}

[[nodiscard]] bool IsDrawParamVsUvIdentity(const u8* draw_param_src) noexcept {
    if (!IsSaneGuestPtr(draw_param_src)) {
        return true;
    }
    const auto* f = reinterpret_cast<const float*>(draw_param_src);
    constexpr float kDef[8] = {1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    for (int i = 0; i < 8; ++i) {
        if (!std::isfinite(f[i]) || std::fabs(f[i] - kDef[i]) > 1e-4f) {
            return false;
        }
    }
    return true;
}

/// Extracts per-entity L1 SH, `rt1_z`, `env_w`, `inst_alpha`, static `EnvProbeMap` fallback,
/// dual `EnvMap` cubemap T#s (`0x22efbf0` + `0x221eaa0`), and dynamic `PaintTex` blood/mud T#s
/// (`p48_extra_cb`, sealed `0x22102f0..0x221055b`) strictly outside `g_cpu1_stage.mutex`.
void ExtractEntityGbufShadingCpu1(const void* /*entity_id*/, const u8* model_res,
                                  const u8* emit_params, const u8* draw_param_src,
                                  void* p30_light_env, void* p48_extra_cb, u64 ge_image_base,
                                  GpuSkinGbufCpuEntity& out) noexcept {
    out.light_env_handle = reinterpret_cast<u64>(p30_light_env);
    if (IsSaneGuestPtr(draw_param_src)) {
        const float ia = *reinterpret_cast<const float*>(draw_param_src + kDrawParamInstAlphaOffset);
        if (std::isfinite(ia)) {
            out.inst_alpha = ia;
        }
        std::memcpy(out.env_w, draw_param_src + 0x14cu, 16u);
    }
    if (ge_image_base == 0ULL) {
        return;
    }
    const u64 expected_srv_vtbl = ge_image_base + kVmaVtblCgShaderResourceView;
    const u8* light_mgr = *reinterpret_cast<const u8* const*>(
        static_cast<std::uintptr_t>(ge_image_base + kVmaPtrLightMgrSingleton));
    if (IsSaneGuestPtr(light_mgr)) {
        const u8* env_mgr = *reinterpret_cast<const u8* const*>(light_mgr + 0x6070u);
        const u8* bank_host = *reinterpret_cast<const u8* const*>(light_mgr + 0x5880u);

        // 1. L1 Spherical Harmonics + `rt1_z` (1:1 `FillInstancedRowFast` lines 813-875).
        float vec50 = 1.0f;
        float val40 = 1.0f;
        if (IsSaneGuestPtr(env_mgr) && env_mgr[0x1330u] != 0u) {
            std::memcpy(out.sh_r, env_mgr + 0x170u, 16u);
            std::memcpy(out.sh_g, env_mgr + 0x180u, 16u);
            std::memcpy(out.sh_b, env_mgr + 0x190u, 16u);
        } else if (IsSaneGuestPtr(draw_param_src)) {
            const auto* k_a = reinterpret_cast<const u32*>(draw_param_src + 0x108u);
            const auto* k_b = reinterpret_cast<const u32*>(draw_param_src + 0x110u);
            const float blend_t = *reinterpret_cast<const float*>(draw_param_src + 0x118u);
            const u8* d30 =
                IsSaneGuestPtr(emit_params)
                    ? *reinterpret_cast<const u8* const*>(emit_params + kEmitParamsLightEnvObjOffset)
                    : nullptr;
            const u8* cached_a = nullptr;
            const u8* cached_b = nullptr;
            if (IsSaneGuestPtr(d30) && d30[0x170u] != 0u) {
                std::memcpy(out.sh_r, d30 + 0x130u, 16u);
                std::memcpy(out.sh_g, d30 + 0x140u, 16u);
                std::memcpy(out.sh_b, d30 + 0x150u, 16u);
                vec50 = *reinterpret_cast<const float*>(d30 + 0x16cu);
            } else if (IsSaneGuestPtr(bank_host)) {
                cached_a = SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_a);
                cached_b = SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_b);
                if (IsSaneGuestPtr(cached_a) && IsSaneGuestPtr(cached_b)) {
                    const auto* a0 = reinterpret_cast<const float*>(cached_a + 0x250u);
                    const auto* a1 = reinterpret_cast<const float*>(cached_a + 0x260u);
                    const auto* a2 = reinterpret_cast<const float*>(cached_a + 0x270u);
                    const auto* b0 = reinterpret_cast<const float*>(cached_b + 0x250u);
                    const auto* b1 = reinterpret_cast<const float*>(cached_b + 0x260u);
                    const auto* b2 = reinterpret_cast<const float*>(cached_b + 0x270u);
                    for (int c = 0; c < 4; ++c) {
                        out.sh_r[c] = a0[c] + blend_t * (b0[c] - a0[c]);
                        out.sh_g[c] = a1[c] + blend_t * (b1[c] - a1[c]);
                        out.sh_b[c] = a2[c] + blend_t * (b2[c] - a2[c]);
                    }
                }
            }
            if (IsSaneGuestPtr(bank_host)) {
                constexpr float kEps = 1.1920928955078125e-7f;
                if (blend_t <= kEps) {
                    const u8* p = cached_a ? cached_a
                                           : SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_a);
                    if (IsSaneGuestPtr(p)) {
                        val40 = *reinterpret_cast<const float*>(p + 0x280u);
                    }
                } else if (blend_t >= 1.0f) {
                    const u8* p = cached_b ? cached_b
                                           : SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_b);
                    if (IsSaneGuestPtr(p)) {
                        val40 = *reinterpret_cast<const float*>(p + 0x280u);
                    }
                } else {
                    const u8* pa = cached_a ? cached_a
                                            : SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_a);
                    const u8* pb = cached_b ? cached_b
                                            : SkinNestedBankLookup<0x318u, 0x670u>(bank_host, k_b);
                    if (IsSaneGuestPtr(pa) && IsSaneGuestPtr(pb)) {
                        const float fa = *reinterpret_cast<const float*>(pa + 0x280u);
                        const float fb = *reinterpret_cast<const float*>(pb + 0x280u);
                        val40 = fa + blend_t * (fb - fa);
                    }
                }
            }
        }
        const float rt1_z = val40 * (vec50 - 1.0f) + 1.0f;
        out.rt1_z = std::isfinite(rt1_z) ? rt1_z : 1.0f;

        // 2. Static `EnvProbeMap` fallback `mat_id_u8` (`light_mgr[0x5940] == 0` fallback).
        if (IsSaneGuestPtr(bank_host) && IsSaneGuestPtr(draw_param_src)) {
            const u8* probe_map = *reinterpret_cast<const u8* const*>(bank_host + 0x978u);
            const u64 pkey = *reinterpret_cast<const u64*>(draw_param_src + 0x108u);
            const u8* probe = SkinEnvProbeMapLookup(probe_map, pkey);
            if (IsSaneGuestPtr(probe)) {
                out.fallback_mat_id_u8 = *reinterpret_cast<const u32*>(probe + 0x08u) & 0xFFu;
            }
        }

        // 3. Dual `EnvMap` cubemap T#s (`0x22efbf0..0x22efd1b` + `0x221eaa0` read-only lookup).
        const u8* env_bank = *reinterpret_cast<const u8* const*>(light_mgr + 0x5948u);
        void* def_env = IsSaneGuestPtr(env_mgr)
                            ? *reinterpret_cast<void* const*>(env_mgr + 0x158u)
                            : nullptr;
        void* def_env2 = IsSaneGuestPtr(env_mgr)
                             ? *reinterpret_cast<void* const*>(env_mgr + 0x150u)
                             : nullptr;
        void* tex0 = def_env;
        void* tex1 = def_env;
        if (IsSaneGuestPtr(env_bank) && IsSaneGuestPtr(draw_param_src)) {
            if (*reinterpret_cast<const u32*>(draw_param_src + 0x124u) != 0xFFFFFFFFu) {
                const u8* e0 = SkinNestedBankLookup<0x010u, 0x1c8u>(
                    env_bank, reinterpret_cast<const u32*>(draw_param_src + 0x120u));
                if (IsSaneGuestPtr(e0)) {
                    void* t = *reinterpret_cast<void* const*>(e0 + 0x48u);
                    if (IsSaneGuestPtr(t)) {
                        tex0 = t;
                    }
                }
            }
            if (*reinterpret_cast<const u32*>(draw_param_src + 0x12cu) != 0xFFFFFFFFu) {
                const u8* e1 = SkinNestedBankLookup<0x010u, 0x1c8u>(
                    env_bank, reinterpret_cast<const u32*>(draw_param_src + 0x128u));
                if (IsSaneGuestPtr(e1)) {
                    void* t = *reinterpret_cast<void* const*>(e1 + 0x48u);
                    if (IsSaneGuestPtr(t)) {
                        tex1 = t;
                    }
                }
            }
        }
        if (!IsSaneGuestPtr(tex0)) {
            tex0 = IsSaneGuestPtr(def_env) ? def_env : def_env2;
            tex1 = tex0;
        }
        if (!IsSaneGuestPtr(tex1)) {
            tex1 = tex0;
        }
        if (ExtractTextureTSharpFromGuestTexObj(tex0, expected_srv_vtbl, out.env0_tsharp)) {
            out.has_env0 = 1u;
        }
        if (tex1 == tex0 && out.has_env0 != 0u) {
            std::memcpy(out.env1_tsharp, out.env0_tsharp, 32u);
            out.has_env1 = 1u;
        } else if (ExtractTextureTSharpFromGuestTexObj(tex1, expected_srv_vtbl, out.env1_tsharp)) {
            out.has_env1 = 1u;
        }
    }

    // 4. Dynamic `PaintTex` (4-slot `GXPaintDecalTarget::paint_pairs[0..3]` @ `+0x20..+0x38`,
    //    indexed per-material by `*(u32*)(resolved_mat + 0xe4)` `"[PaintDecal] SlotNo"`, sealed
    //    `0x2212350`, `0xe58540`, `0xede050`). Inside EACH `pair` (`pair[0x50] != 0`), `+0x08` is
    //    `PaintAlbedo` (`RGBA8_SRGB`) and `+0x10` is `PaintGlossSpec` (`RGBA8_UNORM`).
    if (IsSaneGuestPtr(p48_extra_cb) &&
        reinterpret_cast<u64>(p48_extra_cb) != (ge_image_base + kVmaDefaultEmptyPaintExtraCb) &&
        *reinterpret_cast<const u64*>(p48_extra_cb) == (ge_image_base + kVmaVtblPaintDecalExtraCb)) {
        const auto* p48_b = static_cast<const u8*>(p48_extra_cb);
        const u8* p_target = *reinterpret_cast<const u8* const*>(p48_b + 0x08u);
        if (IsSaneGuestPtr(p_target)) {
            std::array<const u8*, kMaxGpuSkinPaintSlotsPerEntity> seen_pairs{};
            for (u32 s = 0u; s < kMaxGpuSkinPaintSlotsPerEntity; ++s) {
                const u8* pair =
                    *reinterpret_cast<const u8* const*>(p_target + 0x20u + static_cast<std::size_t>(s) * 8u);
                seen_pairs[s] = pair;
                if (!IsSaneGuestPtr(pair)) {
                    continue;
                }
                // Fast-path dedup for NPCs with `use_shared_rt = 1` (`0x2210486`) where all 4
                // slots point to the exact same `GXPaintTexturePair*`.
                bool copied = false;
                for (u32 prev = 0u; prev < s; ++prev) {
                    if (seen_pairs[prev] == pair) {
                        out.has_paint_alb[s] = out.has_paint_alb[prev];
                        out.has_paint_spec[s] = out.has_paint_spec[prev];
                        if (out.has_paint_alb[s] != 0u) {
                            std::memcpy(out.paint_alb_tsharp[s], out.paint_alb_tsharp[prev], 32u);
                        }
                        if (out.has_paint_spec[s] != 0u) {
                            std::memcpy(out.paint_spec_tsharp[s], out.paint_spec_tsharp[prev], 32u);
                        }
                        copied = true;
                        break;
                    }
                }
                if (copied || pair[0x50u] == 0u) {
                    continue;
                }
                void* tex_alb = *reinterpret_cast<void* const*>(pair + 0x08u);
                if (ExtractTextureTSharpFromGuestTexObj(tex_alb, expected_srv_vtbl,
                                                        out.paint_alb_tsharp[s])) {
                    out.has_paint_alb[s] = 1u;
                }
                void* tex_spec = *reinterpret_cast<void* const*>(pair + 0x10u);
                if (ExtractTextureTSharpFromGuestTexObj(tex_spec, expected_srv_vtbl,
                                                        out.paint_spec_tsharp[s])) {
                    out.has_paint_spec[s] = 1u;
                }
            }
        }
    }
}

} // namespace

bool GpuSkinningEnabledGlobal() noexcept {
    return g_gpu_skinning_enabled.load(std::memory_order_relaxed);
}

GpuSkinningMode GetGpuSkinningMode() noexcept {
    return static_cast<GpuSkinningMode>(g_gpu_skinning_mode.load(std::memory_order_relaxed));
}

bool IsGpuSkinningShadowMdiActiveGlobal() noexcept {
    const auto& s = BbSettings::Get();
    // Honor `dbg_draw_force_legacy_shadows` from any filter so `Copy Pair` forces Skinned Shadow
    // MDI to Legacy cleanly even when invoked from `ALL DRAWS`, `Skinned MDI`, or `All Legacy`.
    const bool bisect_force_legacy =
        BbUnifiedBisect::IsAllEverythingActive(s) ||
        s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed);
    return IsGpuSkinningShadowMdiSkipEffective(
        GetGpuSkinningMode(),
        s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) || bisect_force_legacy);
}

bool GpuSkinGbufAuditEnabledGlobal() noexcept {
    return g_gpu_skin_gbuf_enabled.load(std::memory_order_relaxed);
}

GpuSkinGbufMode GetGpuSkinGbufMode() noexcept {
    return static_cast<GpuSkinGbufMode>(g_gpu_skin_gbuf_mode.load(std::memory_order_relaxed));
}

bool IsGpuSkinGbufMdiActiveGlobal() noexcept {
    const auto& s = BbSettings::Get();
    if (BbUnifiedBisect::IsAllEverythingActive(s)) [[unlikely]] {
        return false;
    }
    return IsGpuSkinGbufMdiSkipEffective(
               GetGpuSkinningMode(), GetGpuSkinGbufMode(),
               s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed),
               s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed)) &&
           g_gpu_skin_gbuf_bindless_avail.load(std::memory_order_acquire);
}

u64 GetCurrentGpuSkinningSnapSeqGlobal() noexcept {
    if (!GpuSkinningEnabledGlobal()) {
        return 0ULL;
    }
    return g_cpu1_pending_seq.load(std::memory_order_acquire);
}

bool SubmitGpuSkinGbufFrameGlobal(const GpuSkinGbufFrameSubmit& frame,
                                  const u8* light_mgr) noexcept {
    if (!GpuSkinGbufAuditEnabledGlobal() || frame.snap_seq == 0ULL) {
        return false;
    }
    std::vector<u64> handles;
    std::vector<u32> fallbacks;
    {
        std::scoped_lock lk(g_skin_gbuf_lset_ring_mutex);
        const auto& slot = g_skin_gbuf_lset_ring[frame.snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
        if (slot.valid && slot.seq == frame.snap_seq) {
            handles = slot.handles;
            fallbacks = slot.fallback_mat_ids;
        }
    }

    const bool use_live_lset = IsSaneGuestPtr(light_mgr) && (light_mgr[0x5940u] != 0u);
    std::vector<u8> resolved_ids(handles.size(), 0u);
    for (std::size_t i = 0u; i < handles.size(); ++i) {
        u8 mid = (i < fallbacks.size()) ? static_cast<u8>(fallbacks[i] & 0xFFu) : 0u;
        if (use_live_lset) {
            const u64 k = handles[i];
            const u32 lo = static_cast<u32>(k);
            const u32 hi = static_cast<u32>(k >> 32u);
            if (lo < 20u && hi < 0x10000u) {
                const u8* tbl = *reinterpret_cast<const u8* const*>(
                    light_mgr + static_cast<std::size_t>(lo) * 8u + 0x58a0u);
                if (IsSaneGuestPtr(tbl)) {
                    mid = static_cast<u8>(
                        *reinterpret_cast<const u32*>(tbl + static_cast<std::size_t>(hi) * 48u +
                                                      0x04u) &
                        0xFFu);
                }
            }
        }
        resolved_ids[i] = mid;
    }

    std::scoped_lock lk(g_skin_gbuf_frame_ring_mutex);
    auto& dst = g_skin_gbuf_frame_ring[frame.snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
    dst.seq = frame.snap_seq;
    dst.frame = frame;
    dst.resolved_mat_ids = std::move(resolved_ids);
    dst.valid = true;
    return true;
}

bool IsGpuSkinVelEnvEnabledGlobal() noexcept {
    return g_gpu_skin_vel_env_enabled.load(std::memory_order_relaxed);
}

bool IsGpuSkinVelMdiActiveGlobal() noexcept {
    const auto& s = BbSettings::Get();
    return IsGpuSkinVelMdiSkipEffective(
        GetGpuSkinningMode(), g_gpu_skin_vel_env_enabled.load(std::memory_order_relaxed),
        BbSettings::NativePostFxActive(),
        s.dbg_skin_vel_force_legacy.load(std::memory_order_relaxed),
        s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed));
}

bool SubmitGpuSkinVelFrameGlobal(const GpuSkinVelFrameSubmit& frame) noexcept {
    if (!g_gpu_skin_vel_env_enabled.load(std::memory_order_relaxed) || frame.snap_seq == 0ULL) {
        return false;
    }
    std::scoped_lock lk(g_skin_vel_frame_ring_mutex);
    auto& dst = g_skin_vel_frame_ring[frame.snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
    dst.seq = frame.snap_seq;
    dst.frame = frame;
    dst.valid = true;
    return true;
}

bool BeginGpuSkinShadowViewGlobal(const GpuSkinShadowViewDesc& desc, u64& out_snap_seq,
                                  u32& out_view_idx) noexcept {
    out_snap_seq = 0ULL;
    out_view_idx = 0u;
    if (!IsGpuSkinningShadowMdiActiveGlobal() || desc.pass_id == 0u ||
        desc.pass_id >= kMaxGpuSkinShadowViewsPerFrame) {
        return false;
    }
    std::scoped_lock lk(g_cpu1_stage.mutex);
    if (g_cpu1_stage.snap.shadow_views.size() >= kMaxGpuSkinShadowViewsPerFrame) {
        return false;
    }
    const u32 view_idx = static_cast<u32>(g_cpu1_stage.snap.shadow_views.size());
    g_cpu1_stage.snap.shadow_views.push_back(desc);
    g_cpu1_stage.snap.shadow_view_draw_counts.push_back(0u);
    out_snap_seq = g_cpu1_stage.pending_seq;
    out_view_idx = view_idx;
    g_armed_shadow_view_by_pass[desc.pass_id].store(view_idx + 1u, std::memory_order_release);
    return true;
}

u32 EndGpuSkinShadowViewGlobal(u32 pass_id, u32 view_idx) noexcept {
    if (pass_id < kMaxGpuSkinShadowViewsPerFrame) {
        g_armed_shadow_view_by_pass[pass_id].store(0u, std::memory_order_release);
    }
    if (!GpuSkinningEnabledGlobal()) {
        return 0u;
    }
    std::scoped_lock lk(g_cpu1_stage.mutex);
    if (view_idx < g_cpu1_stage.snap.shadow_view_draw_counts.size()) {
        return g_cpu1_stage.snap.shadow_view_draw_counts[view_idx];
    }
    return 0u;
}

GpuSkinShadowCollectResult CollectGpuSkinningModelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const void* custom_hook,
    u64 cloth_hook_vtbl, u64 disp_lo, u64 disp_hi, u32 pass_id, u64 ge_image_base,
    u32 requested_lod, u32 shadow_mat_mask, u64 vis_lo, u64 vis_hi, bool allow_mixed_skip,
    const u8* emit_params, const u8* draw_param_src) noexcept {
    GpuSkinShadowCollectResult shadow_res{};
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return shadow_res;
    }
    const bool is_audit = (GetGpuSkinningMode() == GpuSkinningMode::Audit);
    if (is_audit) {
        u64 vtbl_val = 0ULL;
        if (IsSaneGuestPtr(entity_id)) {
            vtbl_val = *reinterpret_cast<const u64*>(entity_id);
        }
        const u64 vtbl_gx = (ge_image_base != 0ULL) ? (ge_image_base + kVmaVtblGxModelIns) : 0ULL;
        const u64 vtbl_asm = (ge_image_base != 0ULL) ? (ge_image_base + kVmaVtblAsmModelPart) : 0ULL;
        std::scoped_lock alk(g_audit_cov.mutex);
        ++g_audit_cov.calls_total;
        if (vtbl_gx != 0ULL && vtbl_val == vtbl_gx) {
            ++g_audit_cov.vt_gxmodel;
        } else if (vtbl_asm != 0ULL && vtbl_val == vtbl_asm) {
            ++g_audit_cov.vt_asm;
        } else {
            ++g_audit_cov.vt_other;
            const u64 rva = (ge_image_base != 0ULL && vtbl_val >= ge_image_base)
                                ? (vtbl_val - ge_image_base)
                                : vtbl_val;
            g_audit_cov.RecordOtherVtblRva(rva);
        }
    }

    // Collect across Main Scene (`0x3e`), CSM DynamicOverlay (`0x3d`), and Shadow pass slots
    // (`1..0x34` for viewIdx 0, plus `64..159` for extended local-shadow viewIdx banks 8/9).
    const bool is_valid_pass_slot =
        (pass_id == 0x3eu || pass_id == 0x3du || (pass_id >= 1u && pass_id <= 0x34u) ||
         (pass_id >= 64u && pass_id < kMaxGpuSkinShadowViewsPerFrame));
    if (!is_valid_pass_slot) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_pass;
        }
        return shadow_res;
    }
    if (!IsSaneGuestPtr(entity_id) || !IsSaneGuestPtr(model_res)) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_null_res;
        }
        return shadow_res;
    }
    if (model_res[kModelResGpuReadyOffset] == 0u) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_not_ready;
        }
        return shadow_res;
    }

    auto note_rigid_if_armed = [&]() noexcept {
        if (shadow_mat_mask != 0u && pass_id < kMaxGpuSkinShadowViewsPerFrame &&
            g_armed_shadow_view_by_pass[pass_id].load(std::memory_order_relaxed) != 0u) {
            g_sh_rej_rigid_mdl.fetch_add(1u, std::memory_order_relaxed);
        }
    };

    // Lock-free fast-reject #1: models without a skin_cache or with bone_count <= 0 exit in ~10 ns.
    const s32 pre_bone_count = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    if (!IsSaneGuestPtr(skin_cache) || pre_bone_count <= 0) {
        note_rigid_if_armed();
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_no_bones;
        }
        if (g_rt_skin_capture_enabled.load(std::memory_order_relaxed)) [[unlikely]] {
            CollectRtModelDrawCpu1(entity_id, model_res, skin_cache, custom_hook, cloth_hook_vtbl,
                                   disp_lo, disp_hi, pass_id, ge_image_base, requested_lod, vis_lo,
                                   vis_hi, emit_params, draw_param_src);
        }
        return shadow_res;
    }

    const s32 mesh_count = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_count <= 0 || mesh_count > 512) {
        return shadow_res;
    }
    const u8* mesh_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResMeshTableOffset);
    const u8* vb_table = *reinterpret_cast<const u8* const*>(model_res + kModelResVbTableOffset);
    const u32 layout_count =
        *reinterpret_cast<const u32*>(model_res + kModelResLayoutCountOffset);
    const u8* layout_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResLayoutTableOffset);
    void* const* mat_table =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableOffset);
    void* const* mat_table_end =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableEndOffset);
    if (!IsSaneGuestPtr(mesh_table) || !IsSaneGuestPtr(vb_table) ||
        !IsSaneGuestPtr(layout_table) || !IsSaneGuestPtr(mat_table) ||
        !IsSaneGuestPtr(mat_table_end) || mat_table_end < mat_table) {
        return shadow_res;
    }
    const std::size_t mat_table_count = static_cast<std::size_t>(mat_table_end - mat_table);

    // Lock-free fast-reject #2: static `<Map` buildings and rigid `<Obj` props (even 1-bone ones)
    // have `me[0x04] == 0 && palCnt == 0` on every submesh, exiting in ~15 ns without a mutex.
    u64 loc_rej_f1 = 0u, loc_rej_lod = 0u, loc_rej_nodyn = 0u, loc_rej_disp = 0u;
    u64 loc_bw_no_dyn = 0u;
    bool any_skinned = false;
    for (s32 m = 0; m < mesh_count; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) {
            if (is_audit && pre_bone_count > 1) ++loc_rej_f1;
            continue;
        }
        if ((*reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset) & 0xFu) == 0u) {
            if (is_audit && pre_bone_count > 1) ++loc_rej_lod;
            continue;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (!me_is_skinned) {
            if (is_audit && pre_bone_count > 1) {
                ++loc_rej_nodyn;
                bool vis_disp = true;
                const u16 mi = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
                if (mi < mat_table_count) {
                    const auto* mm = static_cast<const u8*>(mat_table[mi]);
                    if (IsSaneGuestPtr(mm)) {
                        const u64 mlo =
                            *reinterpret_cast<const u64*>(mm + kResolvedMatDispMaskOffset);
                        const u64 mhi =
                            *reinterpret_cast<const u64*>(mm + kResolvedMatDispMaskOffset + 8u);
                        vis_disp = (((mlo & disp_lo) | (mhi & disp_hi)) != 0ULL);
                    }
                }
                if (vis_disp) {
                    const u16 nv = *reinterpret_cast<const u16*>(me + kMeshEntryNumVbsOffset);
                    const s32* via =
                        *reinterpret_cast<const s32* const*>(me + kMeshEntryVbIdxArrOffset);
                    if (nv >= 1u && nv <= 2u && IsSaneGuestPtr(via) && via[0] >= 0) {
                        const u8* v0 =
                            vb_table + static_cast<std::size_t>(via[0]) * kVbEntryStride;
                        const u32 l0 = *reinterpret_cast<const u32*>(v0 + kVbEntryLayoutIdxOffset);
                        const u32 s0 =
                            *reinterpret_cast<const u32*>(v0 + kVbEntryVertexStrideOffset);
                        const bool hv1 = (nv >= 2u && via[1] >= 0);
                        u32 l1 = 0u, s1 = 0u;
                        if (hv1) {
                            const u8* v1 =
                                vb_table + static_cast<std::size_t>(via[1]) * kVbEntryStride;
                            l1 = *reinterpret_cast<const u32*>(v1 + kVbEntryLayoutIdxOffset);
                            s1 = *reinterpret_cast<const u32*>(v1 + kVbEntryVertexStrideOffset);
                        }
                        if (ParseSkinnedVertexLayout(layout_table, layout_count, l0, s0, hv1, l1,
                                                     s1)
                                .valid) {
                            ++loc_bw_no_dyn;
                        }
                    }
                }
            }
            continue;
        }
        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) {
            if (is_audit) ++loc_rej_disp;
            continue;
        }
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) {
            if (is_audit) ++loc_rej_disp;
            continue;
        }
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) {
            if (is_audit) ++loc_rej_disp;
            continue;
        }
        any_skinned = true;
        if (!is_audit) {
            break;
        }
    }
    if (!any_skinned) {
        note_rigid_if_armed();
        if (is_audit && (loc_rej_f1 || loc_rej_lod || loc_rej_nodyn || loc_rej_disp || loc_bw_no_dyn)) {
            std::scoped_lock alk(g_audit_cov.mutex);
            g_audit_cov.rej_flags1 += loc_rej_f1;
            g_audit_cov.rej_lod += loc_rej_lod;
            g_audit_cov.rej_not_skinned += loc_rej_nodyn;
            g_audit_cov.rej_disp += loc_rej_disp;
            g_audit_cov.audit_bw_no_dyn += loc_bw_no_dyn;
        }
        if (g_rt_skin_capture_enabled.load(std::memory_order_relaxed)) [[unlikely]] {
            CollectRtModelDrawCpu1(entity_id, model_res, skin_cache, custom_hook, cloth_hook_vtbl,
                                   disp_lo, disp_hi, pass_id, ge_image_base, requested_lod, vis_lo,
                                   vis_hi, emit_params, draw_param_src);
        }
        return shadow_res;
    }

    // Check if this shadow pass is actively armed for Skinned Shadow MDI (view-agreement invariant!).
    // Note: `g_armed_shadow_view_by_pass[pass_id]` is only set when `BeginGpuSkinShadowViewGlobal`
    // succeeded, so omitting a live `Force Legacy` re-check here keeps an already-armed cascade
    // atomically consistent even if `Force Legacy` flips mid-frame.
    u32 armed_view_idx = 0xFFFFFFFFu;
    if (shadow_mat_mask != 0u && pass_id < kMaxGpuSkinShadowViewsPerFrame) {
        const u32 enc = g_armed_shadow_view_by_pass[pass_id].load(std::memory_order_acquire);
        if (enc != 0u) {
            armed_view_idx = enc - 1u;
        }
    }
    // Skip CPU-1 bone/task staging cleanly when master Force Legacy A/B is active (no armed
    // shadow view and not in Audit mode), saving both CPU-1 work and GPU compute skinning.
    if (armed_view_idx == 0xFFFFFFFFu && !is_audit &&
        BbSettings::Get().dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed)) {
        return shadow_res;
    }

    const ModelPairKey pair_key{
        reinterpret_cast<u64>(entity_id),
        reinterpret_cast<u64>(model_res),
    };

    struct ShadowTaskMatch {
        s32 mesh_idx{0};
        u32 task_idx{0xFFFFFFFFu};
        u32 vfmt_meta{0u};
        u32 strides_packed{0u};
    };
    bool do_shadow_traverse = false;
    const u8* shadow_ib_table = nullptr;
    u32 shadow_task_count = 0u;
    std::array<ShadowTaskMatch, 64> shadow_tasks_inline{};
    std::vector<ShadowTaskMatch> shadow_tasks_overflow;

    u64 loc_nb_ng = 0u, loc_nb_nsh = 0u, loc_nb_oth = 0u;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        auto [it, inserted] = g_cpu1_stage.seen_models.emplace(pair_key, CollectedModelRecord{});
        if (!inserted) {
            if (is_audit) {
                std::scoped_lock alk(g_audit_cov.mutex);
                ++g_audit_cov.rej_dup_model;
            }
        } else {
            ++g_cpu1_stage.snap.unique_models;
            if (is_audit) {
                std::scoped_lock alk(g_audit_cov.mutex);
                g_audit_cov.seen_res_cur.insert(reinterpret_cast<u64>(model_res));
                g_audit_cov.rej_flags1 += loc_rej_f1;
                g_audit_cov.rej_lod += loc_rej_lod;
                g_audit_cov.rej_not_skinned += loc_rej_nodyn;
                g_audit_cov.rej_disp += loc_rej_disp;
                g_audit_cov.audit_bw_no_dyn += loc_bw_no_dyn;
            }

            const u32 max_verts = g_gpu_skinning_max_verts.load(std::memory_order_relaxed);
            const u32 cpu1_vert_cap = Cpu1SafeVertexBudget(max_verts);
            const u32 max_tasks = g_gpu_skinning_max_tasks.load(std::memory_order_relaxed);
            const u32 max_bones = g_gpu_skinning_max_bones.load(std::memory_order_relaxed);

            // Class-agnostic compatibility guards derived strictly from `emit_params + 0x20`:
            const GpuSkinCustomHookInfo hook_info = ClassifyGpuSkinCustomHook(
                custom_hook, cloth_hook_vtbl,
                [](const void* p) noexcept { return IsSaneGuestPtr(p); });
            const GpuSkinClothVbProvider cloth_provider = hook_info.cloth_provider;
            const bool model_chrmake_morph =
                (hook_info.kind == GpuSkinCustomHookKind::OtherDeform) ||
                BbPortraitRemaster::IsChrMakePreviewActive();

            enum class NoBoneReason : u8 { None = 0, NotGlobal = 1, NullShadow = 2, Other = 3 };
            const bool is_global_bone = (model_res[kModelResIsGlobalBoneOffset] != 0u);
            const s32 model_bone_count = pre_bone_count;
            const float* shadow_buf_bones = nullptr;
            NoBoneReason no_bone_reason = NoBoneReason::None;
            if (!is_global_bone) {
                no_bone_reason = NoBoneReason::NotGlobal;
            } else if (model_bone_count <= 0 ||
                       model_bone_count > static_cast<s32>(kMaxSupportedModelBones) ||
                       !IsSaneGuestPtr(skin_cache)) {
                no_bone_reason = NoBoneReason::Other;
            } else {
                const u8* owner_model =
                    *reinterpret_cast<const u8* const*>(skin_cache + kSkinCacheOwnerModelOffset);
                if (owner_model != model_res) {
                    no_bone_reason = NoBoneReason::Other;
                } else {
                    const s32 cur_slot =
                        *reinterpret_cast<const s32*>(skin_cache + kSkinCacheCurSlotOffset);
                    const s32 ring_cap =
                        *reinterpret_cast<const s32*>(skin_cache + kSkinCacheRingCapOffset);
                    if (cur_slot < 0 || cur_slot >= ring_cap || cur_slot >= 8) {
                        no_bone_reason = NoBoneReason::Other;
                    } else {
                        const float* sb = *reinterpret_cast<const float* const*>(
                            skin_cache + static_cast<std::size_t>(cur_slot) * 8u +
                            kSkinCacheShadowBufArrOffset);
                        if (IsSaneGuestPtr(sb)) {
                            shadow_buf_bones = sb;
                        } else {
                            no_bone_reason = NoBoneReason::NullShadow;
                        }
                    }
                }
            }

            // Deduplicate global bone range across all submeshes of this `(entity_id, model_res)`.
            bool cached_global_bones_valid = false;
            u32 cached_global_bone_base = 0u;
            u32 cached_global_bone_count = 0u;
            u64 cached_global_bone_hash = 0u;
            const u32 first_task_idx = static_cast<u32>(g_cpu1_stage.snap.tasks.size());

            for (s32 m = 0; m < mesh_count; ++m) {
                const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
                if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) {
                    continue;
                }
                if ((*reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset) & 0xFu) == 0u) {
                    continue;
                }
                const bool me_is_skinned =
                    (me[kMeshEntryHasInvBindOffset] != 0u) ||
                    (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
                if (!me_is_skinned) {
                    continue;
                }
                const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
                if (mat_idx >= mat_table_count) {
                    continue;
                }
                const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
                if (!IsSaneGuestPtr(mat)) {
                    continue;
                }
                const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
                const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
                if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) {
                    continue;
                }

                ++g_cpu1_stage.snap.total_skinned_submeshes;

                // Guard 1: Per-submesh Havok / XPBD Cloth (`0xfd4710`).
                const u16 group_sub_idx =
                    *reinterpret_cast<const u16*>(me + kMeshEntryGroupSubIdxOffset);
                if (cloth_provider.IsSubmeshCloth(group_sub_idx)) {
                    ++g_cpu1_stage.snap.fb_xpbd_cloth;
                    continue;
                }
                // Guard 2: ChrMake / FaceGen morph targets.
                if (model_chrmake_morph) {
                    ++g_cpu1_stage.snap.fb_chrmake_morph;
                    continue;
                }

                const u16 num_vbs = *reinterpret_cast<const u16*>(me + kMeshEntryNumVbsOffset);
                const s32* vb_idx_arr =
                    *reinterpret_cast<const s32* const*>(me + kMeshEntryVbIdxArrOffset);
                if (num_vbs == 0u || num_vbs > 2u || !IsSaneGuestPtr(vb_idx_arr) ||
                    vb_idx_arr[0] < 0) {
                    ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                    if (is_audit) {
                        LogAuditUnsupportedVfmt(model_res, m, "bad_num_vbs", num_vbs, 0u, 0u, false,
                                                0u, 0u, layout_table, layout_count);
                    }
                    continue;
                }

                const u8* vb0 = vb_table + static_cast<std::size_t>(vb_idx_arr[0]) * kVbEntryStride;
                const u32 vb0_layout_idx =
                    *reinterpret_cast<const u32*>(vb0 + kVbEntryLayoutIdxOffset);
                const u32 vb0_stride =
                    *reinterpret_cast<const u32*>(vb0 + kVbEntryVertexStrideOffset);
                const u32 vb0_base_vtx =
                    *reinterpret_cast<const u32*>(vb0 + kVbEntryBaseVertexOffset);
                const u8* vb0_gpu_obj =
                    *reinterpret_cast<const u8* const*>(vb0 + kVbEntryGpuBufObjOffset);
                const u32 vb0_byte_off =
                    *reinterpret_cast<const u32*>(vb0 + kVbEntryByteOffsetOffset);
                const u32 vb0_vert_cnt =
                    *reinterpret_cast<const u32*>(vb0 + kVbEntryVertexCountOffset);
                if (!IsSaneGuestPtr(vb0_gpu_obj) || vb0_vert_cnt == 0u) {
                    ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                    if (is_audit) {
                        LogAuditUnsupportedVfmt(model_res, m, "bad_vb0_obj", num_vbs,
                                                vb0_layout_idx, vb0_stride, false, 0u, 0u,
                                                layout_table, layout_count);
                    }
                    continue;
                }
                if (vb0_gpu_obj[kRefBufIsMutableVbOffset] != 0u) {
                    ++g_cpu1_stage.snap.fb_chrmake_morph;
                    continue;
                }
                const u64 vb0_gpu_base = reinterpret_cast<u64>(
                    *reinterpret_cast<const void* const*>(vb0_gpu_obj + kRefBufGpuBaseAddrOffset));
                const u32 vb0_req_size =
                    *reinterpret_cast<const u32*>(vb0_gpu_obj + kRefBufRequestedSizeOffset);
                const u64 vb0_folded_off = static_cast<u64>(vb0_byte_off) +
                                           static_cast<u64>(vb0_base_vtx) *
                                               static_cast<u64>(vb0_stride);

                const bool has_vb1 = (num_vbs >= 2u && vb_idx_arr[1] >= 0);
                u32 vb1_layout_idx = 0u;
                u32 vb1_stride = 0u;
                u32 vb1_vert_cnt = 0u;
                u64 vb1_va = 0u;
                u32 vb1_bytes = 0u;
                if (has_vb1) {
                    const u8* vb1 =
                        vb_table + static_cast<std::size_t>(vb_idx_arr[1]) * kVbEntryStride;
                    vb1_layout_idx =
                        *reinterpret_cast<const u32*>(vb1 + kVbEntryLayoutIdxOffset);
                    vb1_stride =
                        *reinterpret_cast<const u32*>(vb1 + kVbEntryVertexStrideOffset);
                    const u32 vb1_base_vtx =
                        *reinterpret_cast<const u32*>(vb1 + kVbEntryBaseVertexOffset);
                    const u8* vb1_gpu_obj =
                        *reinterpret_cast<const u8* const*>(vb1 + kVbEntryGpuBufObjOffset);
                    const u32 vb1_byte_off =
                        *reinterpret_cast<const u32*>(vb1 + kVbEntryByteOffsetOffset);
                    vb1_vert_cnt = *reinterpret_cast<const u32*>(vb1 + kVbEntryVertexCountOffset);
                    if (!IsSaneGuestPtr(vb1_gpu_obj) || vb1_vert_cnt == 0u) {
                        ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                        if (is_audit) {
                            LogAuditUnsupportedVfmt(model_res, m, "bad_vb1_obj", num_vbs,
                                                    vb0_layout_idx, vb0_stride, true,
                                                    vb1_layout_idx, vb1_stride, layout_table,
                                                    layout_count);
                        }
                        continue;
                    }
                    if (vb1_gpu_obj[kRefBufIsMutableVbOffset] != 0u) {
                        ++g_cpu1_stage.snap.fb_chrmake_morph;
                        continue;
                    }
                    const u64 vb1_gpu_base = reinterpret_cast<u64>(
                        *reinterpret_cast<const void* const*>(vb1_gpu_obj +
                                                              kRefBufGpuBaseAddrOffset));
                    const u32 vb1_req_size =
                        *reinterpret_cast<const u32*>(vb1_gpu_obj + kRefBufRequestedSizeOffset);
                    const u64 vb1_folded_off = static_cast<u64>(vb1_byte_off) +
                                               static_cast<u64>(vb1_base_vtx) *
                                                   static_cast<u64>(vb1_stride);
                    const u32 eff_v1 = std::min(vb0_vert_cnt, vb1_vert_cnt);
                    const u64 span1 = static_cast<u64>(eff_v1) * static_cast<u64>(vb1_stride);
                    if (vb1_gpu_base == 0ULL || span1 == 0ULL ||
                        vb1_folded_off + span1 > vb1_req_size) {
                        ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                        if (is_audit) {
                            LogAuditUnsupportedVfmt(model_res, m, "bad_vb1_span", num_vbs,
                                                    vb0_layout_idx, vb0_stride, true,
                                                    vb1_layout_idx, vb1_stride, layout_table,
                                                    layout_count);
                        }
                        continue;
                    }
                    vb1_va = vb1_gpu_base + vb1_folded_off;
                    vb1_bytes = static_cast<u32>(span1);
                }

                const u32 eff_vert_cnt =
                    has_vb1 ? std::min(vb0_vert_cnt, vb1_vert_cnt) : vb0_vert_cnt;
                const u64 span0 = static_cast<u64>(eff_vert_cnt) * static_cast<u64>(vb0_stride);
                if (vb0_gpu_base == 0ULL || span0 == 0ULL ||
                    vb0_folded_off + span0 > vb0_req_size) {
                    ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                    if (is_audit) {
                        LogAuditUnsupportedVfmt(model_res, m, "bad_vb0_span", num_vbs,
                                                vb0_layout_idx, vb0_stride, has_vb1, vb1_layout_idx,
                                                vb1_stride, layout_table, layout_count);
                    }
                    continue;
                }
                const u64 vb0_va = vb0_gpu_base + vb0_folded_off;
                const u32 vb0_bytes = static_cast<u32>(span0);

                const ParsedSkinnedVfmt vfmt = ParseSkinnedVertexLayout(
                    layout_table, layout_count, vb0_layout_idx, vb0_stride, has_vb1, vb1_layout_idx,
                    vb1_stride);
                if (!vfmt.valid) {
                    ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                    if (is_audit) {
                        LogAuditUnsupportedVfmt(model_res, m, "layout_mismatch", num_vbs,
                                                vb0_layout_idx, vb0_stride, has_vb1, vb1_layout_idx,
                                                vb1_stride, layout_table, layout_count);
                    }
                    continue;
                }

                // STRICT CPU-1 BUDGET INVARIANT: never admit (or skip legacy shadow draws for)
                // any submesh that exceeds the frame's safe vertex/task/bone capacity!
                if (g_cpu1_stage.snap.tasks.size() >= max_tasks ||
                    static_cast<u64>(g_cpu1_stage.snap.total_verts_planned) + eff_vert_cnt >
                        cpu1_vert_cap) {
                    ++g_cpu1_stage.snap.fb_over_budget;
                    continue;
                }

                // Resolve finalized 3x4 bone palette from `skin_cache` `shadow_buf`.
                u32 task_bone_base = 0u;
                u32 task_bone_count = 0u;
                if (shadow_buf_bones == nullptr) {
                    ++g_cpu1_stage.snap.fb_no_bone_palette;
                    if (is_audit) {
                        if (no_bone_reason == NoBoneReason::NotGlobal) {
                            ++loc_nb_ng;
                        } else if (no_bone_reason == NoBoneReason::NullShadow) {
                            ++loc_nb_nsh;
                        } else {
                            ++loc_nb_oth;
                        }
                    }
                    continue;
                }
                const u32 bcnt = static_cast<u32>(model_bone_count);
                if (cached_global_bones_valid) {
                    task_bone_base = cached_global_bone_base;
                    task_bone_count = cached_global_bone_count;
                } else {
                    if (g_cpu1_stage.snap.bones.size() + bcnt > max_bones) {
                        ++g_cpu1_stage.snap.fb_over_budget;
                        continue;
                    }
                    const u32 base_idx = static_cast<u32>(g_cpu1_stage.snap.bones.size());
                    const std::size_t bone_bytes =
                        static_cast<std::size_t>(bcnt) * sizeof(GpuSkinBone3x4);
                    g_cpu1_stage.snap.bones.resize(base_idx + bcnt);
                    std::memcpy(g_cpu1_stage.snap.bones.data() + base_idx, shadow_buf_bones,
                                bone_bytes);
                    u64 bhash = XXH3_64bits(shadow_buf_bones, bone_bytes);
                    if (bhash == 0u) {
                        bhash = 1u;
                    }
                    task_bone_base = base_idx;
                    task_bone_count = bcnt;
                    cached_global_bones_valid = true;
                    cached_global_bone_base = base_idx;
                    cached_global_bone_count = bcnt;
                    cached_global_bone_hash = bhash;
                    ++g_cpu1_stage.snap.shadow_buf_bone_hits;
                }

                const GpuSkinEntityKey ekey{
                    reinterpret_cast<u64>(entity_id),
                    reinterpret_cast<u64>(model_res),
                    static_cast<u32>(m),
                    eff_vert_cnt,
                };
                const u32 ehash_lo = static_cast<u32>(GpuSkinEntityKeyHash{}(ekey));

                GpuSkinningCpuTask cpu_task{};
                cpu_task.key = ekey;
                cpu_task.src_vb0_va = vb0_va;
                cpu_task.src_vb1_va = vb1_va;
                cpu_task.src_vb0_bytes = vb0_bytes;
                cpu_task.src_vb1_bytes = vb1_bytes;
                cpu_task.bone_base_idx = task_bone_base;
                cpu_task.bone_count = task_bone_count;
                cpu_task.strides_packed = PackGpuSkinStrides(vfmt.vb0_stride, vfmt.vb1_stride);
                cpu_task.attr_pack0 =
                    PackGpuSkinAttr0(vfmt.pos_off, vfmt.nrm_off, vfmt.tan_off, vfmt.bi_off);
                cpu_task.attr_pack1 = PackGpuSkinAttr1(vfmt.bw_off, vfmt.flags);
                cpu_task.entity_hash_lo = ehash_lo;
                cpu_task.gbuf_vfmt_meta = PackGpuSkinGbufVfmtMeta(vfmt.gbuf);
                cpu_task.bone_palette_hash = cached_global_bone_hash;

                g_cpu1_stage.snap.tasks.push_back(cpu_task);
                g_cpu1_stage.snap.total_verts_planned += eff_vert_cnt;
                ++g_cpu1_stage.snap.covered_submeshes;
                if (has_vb1) {
                    ++g_cpu1_stage.snap.dual_stream_tasks;
                } else {
                    ++g_cpu1_stage.snap.single_stream_tasks;
                }
                if (vfmt.bone_idx_u16) {
                    ++g_cpu1_stage.snap.u16_bone_idx_tasks;
                }
            }

            it->second.first_task_idx = first_task_idx;
            it->second.task_count =
                static_cast<u32>(g_cpu1_stage.snap.tasks.size()) - first_task_idx;
        }

        // Phase B (Step 3.2A + 3.2C): Copy this model's admitted skinning tasks under lock, then
        // traverse shadow submeshes (both opaque and cutout) strictly LOCK-FREE so cutout
        // `ExtractSkinnedGbufMaterialCpu1` never calls guest vtables while holding `g_cpu1_stage.mutex`.
        const CollectedModelRecord rec = it->second;
        if (shadow_mat_mask != 0u) {
            if (armed_view_idx == 0xFFFFFFFFu ||
                armed_view_idx >= g_cpu1_stage.snap.shadow_views.size()) {
                if (IsGpuSkinningShadowMdiActiveGlobal()) {
                    ++g_cpu1_stage.snap.shadow_rej.unarmed;
                }
            } else if (rec.task_count == 0u) {
                ++g_cpu1_stage.snap.shadow_rej.notask;
            } else if (model_res[kModelResLayer24FlagOffset] != 0u) {
                ++g_cpu1_stage.snap.shadow_rej.layer24;
            } else {
                shadow_ib_table =
                    *reinterpret_cast<const u8* const*>(model_res + kModelResIbTableOffset);
                if (!IsSaneGuestPtr(shadow_ib_table)) {
                    ++g_cpu1_stage.snap.shadow_rej.ib_unsup;
                } else {
                    do_shadow_traverse = true;
                    shadow_task_count = rec.task_count;
                    if (rec.task_count <= shadow_tasks_inline.size()) {
                        for (u32 ti = 0u; ti < rec.task_count; ++ti) {
                            const u32 cand_idx = rec.first_task_idx + ti;
                            const auto& t = g_cpu1_stage.snap.tasks[cand_idx];
                            shadow_tasks_inline[ti] = ShadowTaskMatch{
                                .mesh_idx = static_cast<s32>(t.key.mesh_idx),
                                .task_idx = cand_idx,
                                .vfmt_meta = t.gbuf_vfmt_meta,
                                .strides_packed = t.strides_packed,
                            };
                        }
                    } else {
                        shadow_tasks_overflow.reserve(rec.task_count);
                        for (u32 ti = 0u; ti < rec.task_count; ++ti) {
                            const u32 cand_idx = rec.first_task_idx + ti;
                            const auto& t = g_cpu1_stage.snap.tasks[cand_idx];
                            shadow_tasks_overflow.push_back(ShadowTaskMatch{
                                .mesh_idx = static_cast<s32>(t.key.mesh_idx),
                                .task_idx = cand_idx,
                                .vfmt_meta = t.gbuf_vfmt_meta,
                                .strides_packed = t.strides_packed,
                            });
                        }
                    }
                }
            }
        }
    }

    if (do_shadow_traverse) {
        const u32 max_lod = *reinterpret_cast<const u32*>(model_res + kModelResMaxLodOffset);
        const u32 lod_bitmask =
            *reinterpret_cast<const u32*>(model_res + kModelResLodBitmaskOffset);
        const u32 effective_lod = ResolveFlverEffectiveLod(requested_lod, max_lod, lod_bitmask);

        const ShadowTaskMatch* task_ptr = (shadow_task_count <= shadow_tasks_inline.size())
                                              ? shadow_tasks_inline.data()
                                              : shadow_tasks_overflow.data();

        const bool shadow_cutout_enabled =
            g_gpu_skin_shadow_cutout_enabled.load(std::memory_order_relaxed);
        const bool bindless_avail =
            g_gpu_skin_gbuf_bindless_avail.load(std::memory_order_acquire);
        const void* mod_listener =
            IsSaneGuestPtr(emit_params)
                ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsModListenerOffset)
                : nullptr;
        const void* param_ovr =
            IsSaneGuestPtr(emit_params)
                ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsParamOvrOffset)
                : nullptr;
        const void* tex_ovr =
            IsSaneGuestPtr(emit_params)
                ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsTexOvrOffset)
                : nullptr;
        const bool cutout_entity_ovr_ok =
            IsDrawParamVsUvIdentity(draw_param_src) && (tex_ovr == nullptr) &&
            (param_ovr == nullptr) && (mod_listener == nullptr);

        struct ShadowSubIbRec {
            u64 ib_va{0u};
            u32 ib_bytes{0u};
            u32 first_index{0u};
            u32 index_count{0u};
            u8 is_u32{0u};
            u8 cull_none{0u};
        };

        GpuSkinShadowRejStats loc_rej{};
        std::array<GpuSkinShadowCpuDraw, 64> draws_inline{};
        u32 draws_inline_cnt = 0u;
        std::vector<GpuSkinShadowCpuDraw> draws_overflow;
        auto push_draw = [&](const GpuSkinShadowCpuDraw& d) {
            if (draws_overflow.empty() && draws_inline_cnt < draws_inline.size()) {
                draws_inline[draws_inline_cnt++] = d;
            } else {
                if (draws_overflow.empty()) {
                    draws_overflow.reserve(draws_inline_cnt + 16u);
                    draws_overflow.insert(draws_overflow.end(), draws_inline.begin(),
                                          draws_inline.begin() + draws_inline_cnt);
                }
                draws_overflow.push_back(d);
            }
        };

        std::vector<GpuSkinGbufCpuCandidate> loc_shadow_cands;
        u32 total_vis_shadow_subs = 0u;
        u32 covered_vis_shadow_subs = 0u;
        u64 cov_lo = 0ULL;
        u64 cov_hi = 0ULL;

        for (s32 m = 0; m < mesh_count; ++m) {
            const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
            if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) {
                continue;
            }
            const u16 entry_lod_mask =
                *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
            if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) {
                continue;
            }
            if (m < 64) {
                if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) {
                    continue;
                }
            } else if (m < 128) {
                if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) {
                    continue;
                }
            }
            const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
            if (mat_idx >= mat_table_count) {
                continue;
            }
            const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
            if (!IsSaneGuestPtr(mat)) {
                continue;
            }
            const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
            const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
            if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) {
                continue;
            }
            const u32 mat_flags = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
            if ((mat_flags & shadow_mat_mask) == 0u) {
                continue; // Non-shadow submesh (e.g. forward/additive 0x08 or decal 0x40)
            }
            ++total_vis_shadow_subs;

            if (m >= 128 || mat[kResolvedMatIsTessellatedOffset] != 0u) {
                ++loc_rej.matflg;
                continue;
            }
            const u8* flver_mat =
                *reinterpret_cast<const u8* const*>(mat + kResolvedMatFlverMatPtrOffset);
            if (!IsSaneGuestPtr(flver_mat)) {
                if (mat_flags == 1u || mat_flags == 0x80u) {
                    ++loc_rej.alpha;
                } else {
                    ++loc_rej.matflg;
                }
                continue;
            }
            const u32 info8c =
                *reinterpret_cast<const u32*>(flver_mat + kFlverMatAlphaTestFlagOffset);
            const bool is_opaque = IsGpuSkinShadowOpaqueMaterial(mat_flags, info8c);

            char spx_ascii[48]{};
            if (!is_opaque) {
                const bool is_cutout_flags =
                    (mat_flags == 4u) || ((mat_flags == 1u || mat_flags == 0x80u) && info8c != 0u);
                if (!is_cutout_flags) {
                    ++loc_rej.matflg;
                    continue;
                }
                if (!shadow_cutout_enabled) {
                    if (mat_flags == 4u) {
                        ++loc_rej.matflg;
                    } else {
                        ++loc_rej.alpha;
                    }
                    continue;
                }
                if (!bindless_avail) {
                    ++loc_rej.cut_nobindless;
                    continue;
                }
                const char16_t* spx_ptr = nullptr;
                std::size_t spx_len = 0u;
                ExtractFlverSpxStem(flver_mat, spx_ptr, spx_len, spx_ascii);
                if (!IsGpuSkinShadowCutoutMaterial(spx_ptr, spx_len, mat_flags, info8c)) {
                    ++loc_rej.cut_spx;
                    continue;
                }
            }

            // Locate this submesh's admitted skinning task in the lock-free snapshot.
            u32 found_task_idx = 0xFFFFFFFFu;
            u32 found_vfmt_meta = 0u;
            u32 found_strides_packed = 0u;
            for (u32 ti = 0u; ti < shadow_task_count; ++ti) {
                if (task_ptr[ti].mesh_idx == m) {
                    found_task_idx = task_ptr[ti].task_idx;
                    found_vfmt_meta = task_ptr[ti].vfmt_meta;
                    found_strides_packed = task_ptr[ti].strides_packed;
                    break;
                }
            }
            if (found_task_idx == 0xFFFFFFFFu) {
                ++loc_rej.sub_noskin;
                continue; // Not skinned (cloth / ChrMake / vfmt / bone / over-budget)
            }

            if (!is_opaque) {
                const GpuSkinGbufVfmt uv_vfmt = UnpackGpuSkinGbufVfmtMeta(found_vfmt_meta);
                if (!uv_vfmt.has_uv) {
                    ++loc_rej.cut_uv;
                    continue;
                }
                if (!cutout_entity_ovr_ok) {
                    ++loc_rej.cut_ovr;
                    continue;
                }
            }

            const u16 num_ibs = *reinterpret_cast<const u16*>(me + kMeshEntryNumIbsOffset);
            const s32* ib_idx_arr =
                *reinterpret_cast<const s32* const*>(me + kMeshEntryIbIdxArrOffset);
            if (num_ibs == 0u || num_ibs > 32u || !IsSaneGuestPtr(ib_idx_arr)) {
                ++loc_rej.ib_unsup;
                continue;
            }

            bool sub_unsupported = false;
            u32 sub_ib_matched = 0u;
            u32 sub_indices = 0u;
            u8 sub_cull_none = 0u;
            ShadowSubIbRec sub_ibs[32]{};
            for (u32 ii = 0u; ii < num_ibs; ++ii) {
                const s32 ib_idx = ib_idx_arr[ii];
                if (ib_idx < 0) {
                    continue;
                }
                const u8* ibe = shadow_ib_table + (static_cast<std::size_t>(ib_idx) << 5u);
                const s32 ib_flags = *reinterpret_cast<const s32*>(ibe + kIbEntryFlagsOffset);
                if (ib_flags < 0) {
                    continue; // Edge/debug FaceSet skipped in normal shadow pass (sub_21d0640)
                }
                const u32 entry_lod = (static_cast<u32>(ib_flags) >> 24u) & 0xFu;
                if (entry_lod != effective_lod) {
                    continue;
                }
                const u32 topo = *reinterpret_cast<const u32*>(ibe + kIbEntryTopologyOffset);
                const u32 fmt = *reinterpret_cast<const u32*>(ibe + kIbEntryFormatOffset);
                const u32 cull = *reinterpret_cast<const u32*>(ibe + kIbEntryCullModeOffset);
                const u32 idx_cnt = *reinterpret_cast<const u32*>(ibe + kIbEntryIndexCountOffset);
                const u32 sub_start =
                    *reinterpret_cast<const u32*>(ibe + kIbEntrySubStartIdxOffset);
                const u8* ib_wrap =
                    *reinterpret_cast<const u8* const*>(ibe + kIbEntryWrapperPtrOffset);
                // Only TriangleList (4) + u16 (0x39) / u32 (0x2a) + CullNone (0) / CullBack (2).
                if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u) ||
                    idx_cnt < 3u || !IsSaneGuestPtr(ib_wrap)) {
                    sub_unsupported = true;
                    break;
                }
                const u32 base_start =
                    *reinterpret_cast<const u32*>(ib_wrap + kIbWrapperBaseStartIdxOffset);
                const u8* ib_gpu_obj =
                    *reinterpret_cast<const u8* const*>(ib_wrap + kIbWrapperGpuBufObjOffset);
                if (!IsSaneGuestPtr(ib_gpu_obj)) {
                    sub_unsupported = true;
                    break;
                }
                const u64 ib_gpu_base = reinterpret_cast<u64>(
                    *reinterpret_cast<const void* const*>(ib_gpu_obj + kRefBufGpuBaseAddrOffset));
                const u32 ib_req_size =
                    *reinterpret_cast<const u32*>(ib_gpu_obj + kRefBufRequestedSizeOffset);
                const u32 first_idx = base_start + sub_start;
                const u64 idx_stride = (fmt == 0x2au) ? 4ULL : 2ULL;
                const u64 byte_end =
                    (static_cast<u64>(first_idx) + static_cast<u64>(idx_cnt)) * idx_stride;
                if (ib_gpu_base == 0ULL || ib_req_size == 0u || byte_end > ib_req_size) {
                    sub_unsupported = true;
                    break;
                }
                sub_ibs[sub_ib_matched++] = ShadowSubIbRec{
                    .ib_va = ib_gpu_base,
                    .ib_bytes = ib_req_size,
                    .first_index = first_idx,
                    .index_count = idx_cnt,
                    .is_u32 = static_cast<u8>((fmt == 0x2au) ? 1u : 0u),
                    .cull_none = static_cast<u8>((cull == 0u) ? 1u : 0u),
                };
                sub_indices += idx_cnt;
                if (cull == 0u) {
                    sub_cull_none = 1u;
                }
            }

            if (sub_unsupported) {
                ++loc_rej.ib_unsup;
                continue;
            }
            if (sub_ib_matched == 0u) {
                ++loc_rej.lod_miss;
                continue;
            }

            u64 cutout_mat_hash = 0ULL;
            if (!is_opaque) {
                // Match `CollectGpuSkinningGbufGlobal` hash inputs 1:1 (`CutoutIbl`, `mat_flags`,
                // `info8c`, `sub_cull_none`) so G-Buffer and Cutout Shadows share the exact same
                // Bindless material slot & warmup cache!
                GpuSkinGbufCpuCandidate cand{};
                cand.task_idx = found_task_idx;
                cand.mat_flags = mat_flags;
                cand.info8c = info8c;
                cand.vfmt_meta = found_vfmt_meta;
                cand.index_count = sub_indices;
                cand.bucket = static_cast<u8>(GpuSkinGbufBucket::CutoutIbl);
                cand.cull_none = sub_cull_none;
                std::memcpy(cand.spx_name, spx_ascii, sizeof(cand.spx_name));
                ExtractSkinnedGbufMaterialCpu1(mat, flver_mat, /*tex_ovr=*/nullptr, ge_image_base,
                                               cand);
                cutout_mat_hash = cand.mat_key_hash;
                if (!IsGbufMatReadyGlobal(cutout_mat_hash)) {
                    // Frame-1 warmup: register on CPU 3 and leave on legacy this frame (0 missing shadows).
                    loc_shadow_cands.push_back(std::move(cand));
                    ++loc_rej.cut_pend;
                    continue;
                }
            }

            for (u32 si = 0u; si < sub_ib_matched; ++si) {
                const ShadowSubIbRec& sr = sub_ibs[si];
                GpuSkinShadowCpuDraw sdraw{};
                sdraw.view_idx = armed_view_idx;
                sdraw.task_idx = found_task_idx;
                sdraw.ib_va = sr.ib_va;
                sdraw.ib_bytes = sr.ib_bytes;
                sdraw.first_index = sr.first_index;
                sdraw.index_count = sr.index_count;
                sdraw.mat_key_hash = cutout_mat_hash;
                sdraw.vfmt_meta = is_opaque ? 0u : found_vfmt_meta;
                sdraw.strides_packed = is_opaque ? 0u : found_strides_packed;
                sdraw.is_u32 = sr.is_u32;
                sdraw.cull_none = sr.cull_none;
                sdraw.is_cutout = is_opaque ? 0u : 1u;
                push_draw(sdraw);
            }
            ++covered_vis_shadow_subs;
            if (m < 64) {
                cov_lo |= (1ULL << static_cast<u32>(m));
            } else {
                cov_hi |= (1ULL << static_cast<u32>(m - 64));
            }
        }

        const bool all_covered =
            (total_vis_shadow_subs > 0u) && (covered_vis_shadow_subs == total_vis_shadow_subs);
        const bool partial_covered =
            allow_mixed_skip && (covered_vis_shadow_subs > 0u) && !all_covered;
        if (!all_covered && !partial_covered && covered_vis_shadow_subs > 0u &&
            !allow_mixed_skip) {
            ++loc_rej.not_mixed;
        }

        const GpuSkinShadowCpuDraw* out_draws_ptr =
            draws_overflow.empty() ? draws_inline.data() : draws_overflow.data();
        const u32 out_draws_cnt =
            draws_overflow.empty() ? draws_inline_cnt : static_cast<u32>(draws_overflow.size());
        const bool any_rej =
            (loc_rej.matflg | loc_rej.alpha | loc_rej.sub_noskin | loc_rej.lod_miss |
             loc_rej.ib_unsup | loc_rej.not_mixed | loc_rej.cut_spx | loc_rej.cut_uv |
             loc_rej.cut_ovr | loc_rej.cut_pend | loc_rej.cut_nobindless) != 0u;
        const bool commit_draws = (all_covered || partial_covered) && (out_draws_cnt > 0u);

        if (any_rej || !loc_shadow_cands.empty() || commit_draws) {
            std::scoped_lock lk(g_cpu1_stage.mutex);
            auto& sr = g_cpu1_stage.snap.shadow_rej;
            sr.matflg += loc_rej.matflg;
            sr.alpha += loc_rej.alpha;
            sr.sub_noskin += loc_rej.sub_noskin;
            sr.lod_miss += loc_rej.lod_miss;
            sr.ib_unsup += loc_rej.ib_unsup;
            sr.not_mixed += loc_rej.not_mixed;
            sr.cut_spx += loc_rej.cut_spx;
            sr.cut_uv += loc_rej.cut_uv;
            sr.cut_ovr += loc_rej.cut_ovr;
            sr.cut_pend += loc_rej.cut_pend;
            sr.cut_nobindless += loc_rej.cut_nobindless;

            for (auto& cand : loc_shadow_cands) {
                if (g_cpu1_stage.seen_shadow_mat_cands.emplace(cand.mat_key_hash).second) {
                    g_cpu1_stage.snap.shadow_mat_candidates.push_back(std::move(cand));
                }
            }

            if (commit_draws && armed_view_idx < g_cpu1_stage.snap.shadow_views.size()) {
                g_cpu1_stage.snap.shadow_draws.insert(g_cpu1_stage.snap.shadow_draws.end(),
                                                      out_draws_ptr,
                                                      out_draws_ptr + out_draws_cnt);
                g_cpu1_stage.snap.shadow_view_draw_counts[armed_view_idx] += out_draws_cnt;
                g_cpu1_stage.snap.shadow_draws_recorded += out_draws_cnt;
                g_cpu1_stage.snap.shadow_submeshes_skipped_total += covered_vis_shadow_subs;
                if (all_covered) {
                    ++g_cpu1_stage.snap.shadow_models_skipped_full;
                    shadow_res.skip_entire_shadow_emit = true;
                } else {
                    shadow_res.clear_vis_lo = cov_lo;
                    shadow_res.clear_vis_hi = cov_hi;
                }
            }
        }
    }

    if (is_audit && (loc_nb_ng || loc_nb_nsh || loc_nb_oth)) {
        std::scoped_lock alk(g_audit_cov.mutex);
        g_audit_cov.nb_not_global += loc_nb_ng;
        g_audit_cov.nb_null_shadow += loc_nb_nsh;
        g_audit_cov.nb_other += loc_nb_oth;
    }
    if (g_rt_skin_capture_enabled.load(std::memory_order_relaxed)) [[unlikely]] {
        CollectRtModelDrawCpu1(entity_id, model_res, skin_cache, custom_hook, cloth_hook_vtbl,
                               disp_lo, disp_hi, pass_id, ge_image_base, requested_lod, vis_lo,
                               vis_hi, emit_params, draw_param_src);
    }
    return shadow_res;
}

GpuSkinGbufCollectResult CollectGpuSkinningGbufGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, void* p30_light_env, void* p48_extra_cb, u64 cloth_hook_vtbl,
    u32 pass_mode, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo, u64 vis_hi, u32 requested_lod,
    u64 ge_image_base, bool allow_mixed_skip) noexcept {
    GpuSkinGbufCollectResult ret{};
    if (!GpuSkinGbufAuditEnabledGlobal() || !GpuSkinningEnabledGlobal()) [[likely]] {
        return ret;
    }
    if (!IsSaneGuestPtr(entity_id) || !IsSaneGuestPtr(model_res) ||
        model_res[kModelResGpuReadyOffset] == 0u) {
        return ret;
    }
    // Lock-free fast-reject: rigid `<Map>` / `<Obj>` models exit in ~10 ns without a mutex.
    const s32 pre_bone_count = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    if (!IsSaneGuestPtr(skin_cache) || pre_bone_count <= 0) {
        return ret;
    }
    const s32 mesh_count = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_count <= 0 || mesh_count > 512) {
        return ret;
    }
    const u8* mesh_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResMeshTableOffset);
    const u8* ib_table = *reinterpret_cast<const u8* const*>(model_res + kModelResIbTableOffset);
    void* const* mat_table =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableOffset);
    void* const* mat_table_end =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableEndOffset);
    if (!IsSaneGuestPtr(mesh_table) || !IsSaneGuestPtr(ib_table) || !IsSaneGuestPtr(mat_table) ||
        !IsSaneGuestPtr(mat_table_end) || mat_table_end < mat_table) {
        return ret;
    }
    const std::size_t mat_table_count = static_cast<std::size_t>(mat_table_end - mat_table);

    const u32 max_lod = *reinterpret_cast<const u32*>(model_res + kModelResMaxLodOffset);
    const u32 lod_bitmask = *reinterpret_cast<const u32*>(model_res + kModelResLodBitmaskOffset);
    const u32 effective_lod = ResolveFlverEffectiveLod(requested_lod, max_lod, lod_bitmask);

    // Quick lock-free visible-skinned-submesh count AND total visible `(mat_flags & 5)` count
    // (including rigid/cloth/SkinSSS/Hair/Eye submeshes so `skip_entire_gbuf_emit` NEVER drops
    // any non-covered submesh!).
    u32 vis_skinned_cnt = 0u;
    u32 total_vis_gbuf_m5_subs = 0u;
    for (s32 m = 0; m < mesh_count; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) continue;
        const u16 entry_lod_mask = *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
        if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) continue;
        if (m < 64) {
            if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) continue;
        } else if (m < 128) {
            if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) continue;
        }
        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) continue;
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) continue;
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) continue;
        const u32 mf = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
        if ((mf & 5u) != 0u) {
            ++total_vis_gbuf_m5_subs;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (me_is_skinned) {
            ++vis_skinned_cnt;
        }
    }
    if (vis_skinned_cnt == 0u) {
        return ret;
    }

    // Non-deferred or alpha-faded characters (`layer == 0x25` when `inst_alpha != 1.0`, or
    // `layer == 0x1c / 0x24` / `pass_mode != 2`) stay on legacy forward/alpha passes.
    if (pass_mode != 2u || layer != 2u) {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        g_cpu1_stage.snap.gbuf_audit.gbuf_submeshes_total += vis_skinned_cnt;
        g_cpu1_stage.snap.gbuf_audit.rej_layer += vis_skinned_cnt;
        return ret;
    }

    const void* mod_listener =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsModListenerOffset)
            : nullptr;
    const void* param_ovr =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsParamOvrOffset)
            : nullptr;
    const void* custom_hook =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsCustomHookOffset)
            : nullptr;
    void* tex_ovr = IsSaneGuestPtr(emit_params)
                        ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsTexOvrOffset)
                        : nullptr;
    const float inst_alpha =
        IsSaneGuestPtr(draw_param_src)
            ? *reinterpret_cast<const float*>(draw_param_src + kDrawParamInstAlphaOffset)
            : 1.0f;

    const GpuSkinCustomHookInfo hook_info = ClassifyGpuSkinCustomHook(
        custom_hook, cloth_hook_vtbl, [](const void* p) noexcept { return IsSaneGuestPtr(p); });
    const GpuSkinClothVbProvider cloth_provider = hook_info.cloth_provider;
    const bool model_chrmake_morph =
        (hook_info.kind == GpuSkinCustomHookKind::OtherDeform) ||
        BbPortraitRemaster::IsChrMakePreviewActive();

    const bool active_gbuf_entity_ok =
        IsGpuSkinGbufMdiActiveGlobal() && (param_ovr == nullptr) &&
        IsDrawParamVsUvIdentity(draw_param_src);

    const ModelPairKey pair_key{
        reinterpret_cast<u64>(entity_id),
        reinterpret_cast<u64>(model_res),
    };

    // Look up admitted tasks under lock, then extract material metadata outside lock to avoid
    // calling guest vtables while holding `g_cpu1_stage.mutex`.
    struct TaskMatch {
        s32 mesh_idx{0};
        u32 task_idx{0xFFFFFFFFu};
        u32 vfmt_meta{0u};
        u32 strides_packed{0u};
    };
    std::vector<TaskMatch> model_tasks;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        auto it = g_cpu1_stage.seen_models.find(pair_key);
        if (it != g_cpu1_stage.seen_models.end() && it->second.task_count > 0u) {
            model_tasks.reserve(it->second.task_count);
            for (u32 ti = 0u; ti < it->second.task_count; ++ti) {
                const u32 cand_idx = it->second.first_task_idx + ti;
                const auto& t = g_cpu1_stage.snap.tasks[cand_idx];
                model_tasks.push_back(TaskMatch{
                    .mesh_idx = static_cast<s32>(t.key.mesh_idx),
                    .task_idx = cand_idx,
                    .vfmt_meta = t.gbuf_vfmt_meta,
                    .strides_packed = t.strides_packed,
                });
            }
        }
    }

    struct SubIbRec {
        u64 ib_va{0u};
        u32 ib_bytes{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u8 is_u32{0u};
        u8 cull_none{0u};
    };

    GpuSkinGbufAuditStats loc{};
    std::vector<GpuSkinGbufCpuCandidate> loc_cands;
    loc_cands.reserve(vis_skinned_cnt);
    std::vector<GpuSkinGbufCpuDraw> loc_draws;
    if (active_gbuf_entity_ok) {
        loc_draws.reserve(vis_skinned_cnt);
    }
    u32 covered_gbuf_sub_cnt = 0u;
    u64 covered_mask_lo = 0ULL;
    u64 covered_mask_hi = 0ULL;

    for (s32 m = 0; m < mesh_count; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) continue;
        const u16 entry_lod_mask = *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
        if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) continue;
        if (m < 64) {
            if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) continue;
        } else if (m < 128) {
            if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) continue;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (!me_is_skinned) continue;

        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) continue;
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) continue;
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) continue;

        ++loc.gbuf_submeshes_total;

        // 1. Cloth / ChrMake guards (exact 1:1 with `CollectGpuSkinningModelGlobal`).
        const u16 group_sub_idx =
            *reinterpret_cast<const u16*>(me + kMeshEntryGroupSubIdxOffset);
        if (cloth_provider.IsSubmeshCloth(group_sub_idx)) {
            ++loc.rej_cloth;
            continue;
        }
        if (model_chrmake_morph) {
            ++loc.rej_chrmake;
            continue;
        }

        // 2. Locate admitted skinning task for this submesh.
        u32 found_task_idx = 0xFFFFFFFFu;
        u32 found_vfmt_meta = 0u;
        u32 found_strides_packed = 0u;
        for (const auto& tm : model_tasks) {
            if (tm.mesh_idx == m) {
                found_task_idx = tm.task_idx;
                found_vfmt_meta = tm.vfmt_meta;
                found_strides_packed = tm.strides_packed;
                break;
            }
        }
        if (found_task_idx == 0xFFFFFFFFu) {
            ++loc.rej_noskin_task;
            continue;
        }

        // 3. Verify FLVER2 UV0/UV1 presence (`DXGI 14` or `DXGI 38`, 99.83% of all chr/parts).
        const GpuSkinGbufVfmt uv_vfmt = UnpackGpuSkinGbufVfmtMeta(found_vfmt_meta);
        if (!uv_vfmt.has_uv) {
            ++loc.rej_vfmt_uv;
            continue;
        }

        // 4. Classify `.spx` & `mat_flags` (`OpaqueIbl` = `ps_e21e283a`, `CutoutIbl` = `ps_70bb42af`).
        // Route hardware-tessellated (`GX04`/`GX90`) submeshes to Legacy HS+DS for 1:1 silhouettes.
        if (mat[kResolvedMatIsTessellatedOffset] != 0u) {
            ++loc.rej_mat_unsup;
            continue;
        }
        const u32 mat_flags = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
        const u8* flver_mat =
            *reinterpret_cast<const u8* const*>(mat + kResolvedMatFlverMatPtrOffset);
        const u32 info8c =
            IsSaneGuestPtr(flver_mat)
                ? *reinterpret_cast<const u32*>(flver_mat + kFlverMatAlphaTestFlagOffset)
                : 0u;
        const char16_t* spx_ptr = nullptr;
        std::size_t spx_len = 0u;
        char spx_ascii[48]{};
        ExtractFlverSpxStem(flver_mat, spx_ptr, spx_len, spx_ascii);

        GpuSkinGbufBucket bucket = GpuSkinGbufBucket::Fallback;
        u8 rej_kind = 2u;
        bool is_cm_spx = false;
        ClassifyGpuSkinGbufSpx(spx_ptr, spx_len, mat_flags, info8c, bucket, rej_kind, is_cm_spx);
        if (bucket == GpuSkinGbufBucket::Fallback) {
            if (rej_kind == 1u) {
                ++loc.rej_mat_unsup;
            } else {
                ++loc.rej_spx_unsup;
                LogGbufSpxRejectedOnce(spx_ascii, mat_flags, info8c, m);
            }
            continue;
        }

        // 5. Exact Main Scene G-Buffer stencil_ref (`0x08..0x0f`) via dynamic stencil reference.
        const bool no_shadow_recv =
            IsSaneGuestPtr(flver_mat) && (flver_mat[kFlverMatNoShadowRecvOffset] != 0u);
        const bool mat25 = (mat[kResolvedMatStencilBit2Offset] != 0u);
        const bool mat29 = (mat[kResolvedMatStencilBit4Offset] != 0u);
        const u8 stencil_ref =
            ComputeBloodborneGbufStencilRef(/*recv_shadow_flag=*/true, no_shadow_recv, mat25, mat29);
        if (!IsValidBloodborneGbufStencilRef(stencil_ref)) {
            ++loc.rej_special_stencil;
            continue;
        }

        // 6. Validate FaceSet IBs for `effective_lod` (TriangleList + u16/u32 + CullNone/CullBack).
        const u16 num_ibs = *reinterpret_cast<const u16*>(me + kMeshEntryNumIbsOffset);
        const s32* ib_idx_arr =
            *reinterpret_cast<const s32* const*>(me + kMeshEntryIbIdxArrOffset);
        if (num_ibs == 0u || num_ibs > 32u || !IsSaneGuestPtr(ib_idx_arr)) {
            ++loc.rej_ib_unsup;
            continue;
        }
        bool ib_bad = false;
        u32 ib_matched = 0u;
        u32 sub_indices = 0u;
        u8 sub_cull_none = 0u;
        SubIbRec sub_ibs[32]{};
        for (u32 ii = 0u; ii < num_ibs; ++ii) {
            const s32 ib_idx = ib_idx_arr[ii];
            if (ib_idx < 0) continue;
            const u8* ibe = ib_table + (static_cast<std::size_t>(ib_idx) << 5u);
            const s32 ib_flags = *reinterpret_cast<const s32*>(ibe + kIbEntryFlagsOffset);
            if (ib_flags < 0) continue;
            const u32 entry_lod = (static_cast<u32>(ib_flags) >> 24u) & 0xFu;
            if (entry_lod != effective_lod) continue;
            const u32 topo = *reinterpret_cast<const u32*>(ibe + kIbEntryTopologyOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ibe + kIbEntryFormatOffset);
            const u32 cull = *reinterpret_cast<const u32*>(ibe + kIbEntryCullModeOffset);
            const u32 idx_cnt = *reinterpret_cast<const u32*>(ibe + kIbEntryIndexCountOffset);
            const u32 sub_start = *reinterpret_cast<const u32*>(ibe + kIbEntrySubStartIdxOffset);
            const u8* ib_wrap =
                *reinterpret_cast<const u8* const*>(ibe + kIbEntryWrapperPtrOffset);
            if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u) ||
                idx_cnt < 3u || !IsSaneGuestPtr(ib_wrap)) {
                ib_bad = true;
                break;
            }
            const u32 base_start =
                *reinterpret_cast<const u32*>(ib_wrap + kIbWrapperBaseStartIdxOffset);
            const u8* ib_gpu_obj =
                *reinterpret_cast<const u8* const*>(ib_wrap + kIbWrapperGpuBufObjOffset);
            if (!IsSaneGuestPtr(ib_gpu_obj)) {
                ib_bad = true;
                break;
            }
            const u64 ib_gpu_base = reinterpret_cast<u64>(
                *reinterpret_cast<const void* const*>(ib_gpu_obj + kRefBufGpuBaseAddrOffset));
            const u32 ib_req_size =
                *reinterpret_cast<const u32*>(ib_gpu_obj + kRefBufRequestedSizeOffset);
            const u64 byte_end =
                (static_cast<u64>(base_start) + static_cast<u64>(sub_start) +
                 static_cast<u64>(idx_cnt)) *
                ((fmt == 0x2au) ? 4ULL : 2ULL);
            if (ib_gpu_base == 0ULL || ib_req_size == 0u || byte_end > ib_req_size) {
                ib_bad = true;
                break;
            }
            sub_ibs[ib_matched++] = SubIbRec{
                .ib_va = ib_gpu_base,
                .ib_bytes = ib_req_size,
                .first_index = base_start + sub_start,
                .index_count = idx_cnt,
                .is_u32 = static_cast<u8>((fmt == 0x2au) ? 1u : 0u),
                .cull_none = static_cast<u8>((cull == 0u) ? 1u : 0u),
            };
            sub_indices += idx_cnt;
            if (cull == 0u) sub_cull_none = 1u;
        }
        if (ib_bad || ib_matched == 0u) {
            ++loc.rej_ib_unsup;
            continue;
        }

        // 7. Observe modifier listener (`emit_params + 0x10`) and reject if present (strict safety).
        if (mod_listener != nullptr) {
            ++loc.obs_mod_listener;
            ++loc.rej_mod_override;
            continue;
        }

        GpuSkinGbufCpuCandidate cand{};
        cand.task_idx = found_task_idx;
        cand.mat_flags = mat_flags;
        cand.info8c = info8c;
        cand.vfmt_meta = found_vfmt_meta;
        cand.index_count = sub_indices;
        cand.bucket = static_cast<u8>(bucket);
        cand.stencil_ref = stencil_ref;
        cand.cull_none = sub_cull_none;
        cand.inst_alpha = inst_alpha;
        std::memcpy(cand.spx_name, spx_ascii, sizeof(cand.spx_name));

        ExtractSkinnedGbufMaterialCpu1(mat, flver_mat, tex_ovr, ge_image_base, cand);

        if (is_cm_spx) {
            ++loc.obs_cm_spx;
            cand.obs_flags |= 1u;
        }
        if (std::fabs(cand.blood_amount) > 1e-5f) {
            ++loc.obs_blood_nonzero;
            cand.obs_flags |= 2u;
        }
        if (tex_ovr != nullptr) {
            ++loc.obs_tex_ovr;
            cand.obs_flags |= 4u;
        }
        if (param_ovr != nullptr) {
            ++loc.obs_param_ovr;
            cand.obs_flags |= 8u;
        }

        if (bucket == GpuSkinGbufBucket::OpaqueIbl) {
            ++loc.eligible_opaque;
        } else {
            ++loc.eligible_cutout;
        }
        ++loc.st_hist[static_cast<std::size_t>(stencil_ref - 0x08u)];
        loc_cands.push_back(cand);

        // Step 3.2B-2: Admit to Active Skinned G-Buffer MDI ONLY after Bindless material textures
        // have warmed up (100% resolved on CPU 3, preventing any frame-1 placeholder pop!).
        if (active_gbuf_entity_ok && m < 128 && IsGbufMatReadyGlobal(cand.mat_key_hash)) {
            const u32 raw_pslot =
                *reinterpret_cast<const u32*>(mat + kResolvedMatPaintSlotOffset);
            const u8 paint_slot_idx = SelectGpuSkinPaintSlot(raw_pslot);
            const bool is_two_sided_cutout_prop =
                (bucket == GpuSkinGbufBucket::CutoutIbl) &&
                !GpuSkinU16ContainsAscii(spx_ptr, spx_len, "Bloody") &&
                !GpuSkinU16ContainsAscii(spx_ptr, spx_len, "_BlC");
            for (u32 si = 0u; si < ib_matched; ++si) {
                const SubIbRec& sr = sub_ibs[si];
                GpuSkinGbufCpuDraw dr{};
                dr.task_idx = found_task_idx;
                dr.mat_key_hash = cand.mat_key_hash;
                dr.ib_va = sr.ib_va;
                dr.ib_bytes = sr.ib_bytes;
                dr.first_index = sr.first_index;
                dr.index_count = sr.index_count;
                dr.vfmt_meta = found_vfmt_meta;
                dr.strides_packed = found_strides_packed;
                dr.blood_amount = cand.blood_amount;
                dr.bucket = static_cast<u8>(bucket);
                dr.stencil_ref = stencil_ref;
                dr.cull_none = sr.cull_none;
                dr.is_u32 = sr.is_u32;
                dr.paint_slot_idx = paint_slot_idx;
                dr.two_sided_trans =
                    static_cast<u8>((is_two_sided_cutout_prop && sr.cull_none != 0u) ? 1u : 0u);
                loc_draws.push_back(dr);
            }
            ++covered_gbuf_sub_cnt;
            if (m < 64) {
                covered_mask_lo |= (1ULL << static_cast<u32>(m));
            } else {
                covered_mask_hi |= (1ULL << static_cast<u32>(m - 64));
            }
        }
    }

    const bool full_skip =
        (covered_gbuf_sub_cnt > 0u && covered_gbuf_sub_cnt == total_vis_gbuf_m5_subs);
    const bool can_skip = full_skip || (covered_gbuf_sub_cnt > 0u && allow_mixed_skip);
    GpuSkinGbufCpuEntity ent{};
    const bool emit_active_gbuf = (active_gbuf_entity_ok && can_skip && !loc_draws.empty());
    if (emit_active_gbuf) {
        ExtractEntityGbufShadingCpu1(entity_id, model_res, emit_params, draw_param_src,
                                     p30_light_env, p48_extra_cb, ge_image_base, ent);
    }

    std::scoped_lock lk(g_cpu1_stage.mutex);
    auto& dst = g_cpu1_stage.snap.gbuf_audit;
    dst.gbuf_submeshes_total += loc.gbuf_submeshes_total;
    dst.eligible_opaque += loc.eligible_opaque;
    dst.eligible_cutout += loc.eligible_cutout;
    dst.rej_layer += loc.rej_layer;
    dst.rej_cloth += loc.rej_cloth;
    dst.rej_chrmake += loc.rej_chrmake;
    dst.rej_vfmt_uv += loc.rej_vfmt_uv;
    dst.rej_mat_unsup += loc.rej_mat_unsup;
    dst.rej_spx_unsup += loc.rej_spx_unsup;
    dst.rej_special_stencil += loc.rej_special_stencil;
    dst.rej_mod_override += loc.rej_mod_override;
    dst.rej_ib_unsup += loc.rej_ib_unsup;
    dst.rej_noskin_task += loc.rej_noskin_task;
    dst.obs_cm_spx += loc.obs_cm_spx;
    dst.obs_blood_nonzero += loc.obs_blood_nonzero;
    dst.obs_tex_ovr += loc.obs_tex_ovr;
    dst.obs_param_ovr += loc.obs_param_ovr;
    dst.obs_mod_listener += loc.obs_mod_listener;
    for (std::size_t si = 0u; si < dst.st_hist.size(); ++si) {
        dst.st_hist[si] += loc.st_hist[si];
    }
    if (!loc_cands.empty()) {
        g_cpu1_stage.snap.gbuf_candidates.insert(g_cpu1_stage.snap.gbuf_candidates.end(),
                                                 loc_cands.begin(), loc_cands.end());
    }

    if (emit_active_gbuf) {
        const auto cur_ents = g_cpu1_stage.snap.gbuf_entities.size();
        const auto cur_draws = g_cpu1_stage.snap.gbuf_draws.size();
        if (cur_ents < kMaxGpuSkinGbufEntitiesPerFrame &&
            cur_draws + loc_draws.size() <= kMaxGpuSkinGbufDrawsPerFrame) {
            const u32 ent_idx = static_cast<u32>(cur_ents);
            g_cpu1_stage.snap.gbuf_entities.push_back(ent);
            for (auto& dr : loc_draws) {
                dr.entity_idx = ent_idx;
                g_cpu1_stage.snap.gbuf_draws.push_back(dr);
            }
            g_cpu1_stage.snap.gbuf_draws_recorded += static_cast<u32>(loc_draws.size());
            g_cpu1_stage.snap.gbuf_skip_cpu1_submeshes += covered_gbuf_sub_cnt;
            if (full_skip) {
                ++g_cpu1_stage.snap.gbuf_skip_cpu1_full_models;
            }
            ret.skip_entire_gbuf_emit = full_skip;
            ret.clear_vis_lo = covered_mask_lo;
            ret.clear_vis_hi = covered_mask_hi;
        }
    }
    return ret;
}

GpuSkinVelCollectResult CollectGpuSkinningVelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, u64 cloth_hook_vtbl, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo,
    u64 vis_hi, u32 requested_lod, bool allow_mixed_skip) noexcept {
    GpuSkinVelCollectResult ret{};
    if (!IsGpuSkinVelMdiActiveGlobal() || !IsSaneGuestPtr(model_res) ||
        !IsSaneGuestPtr(skin_cache) || layer != 2u ||
        model_res[kModelResGpuReadyOffset] == 0u) {
        return ret;
    }

    const s32 pre_bone_count = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    if (pre_bone_count <= 0) {
        return ret;
    }
    const s32 mesh_count = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_count <= 0 || mesh_count > 512) {
        return ret;
    }

    const void* mod_listener =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsModListenerOffset)
            : nullptr;
    if (mod_listener != nullptr) {
        return ret;
    }
    const void* custom_hook =
        IsSaneGuestPtr(emit_params)
            ? *reinterpret_cast<void* const*>(emit_params + kEmitParamsCustomHookOffset)
            : nullptr;
    const GpuSkinCustomHookInfo hook_info = ClassifyGpuSkinCustomHook(
        custom_hook, cloth_hook_vtbl, [](const void* p) noexcept { return IsSaneGuestPtr(p); });
    if (hook_info.kind == GpuSkinCustomHookKind::OtherDeform ||
        BbPortraitRemaster::IsChrMakePreviewActive()) {
        return ret;
    }
    const GpuSkinClothVbProvider cloth_provider = hook_info.cloth_provider;

    const u8* mesh_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResMeshTableOffset);
    const u8* ib_table = *reinterpret_cast<const u8* const*>(model_res + kModelResIbTableOffset);
    void* const* mat_table =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableOffset);
    void* const* mat_table_end =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableEndOffset);
    if (!IsSaneGuestPtr(mesh_table) || !IsSaneGuestPtr(ib_table) || !IsSaneGuestPtr(mat_table) ||
        !IsSaneGuestPtr(mat_table_end) || mat_table_end < mat_table) {
        return ret;
    }
    const std::size_t mat_table_count = static_cast<std::size_t>(mat_table_end - mat_table);
    const u32 max_lod = *reinterpret_cast<const u32*>(model_res + kModelResMaxLodOffset);
    const u32 lod_bitmask = *reinterpret_cast<const u32*>(model_res + kModelResLodBitmaskOffset);
    const u32 effective_lod = ResolveFlverEffectiveLod(requested_lod, max_lod, lod_bitmask);

    // Lock-free pass #1: count total visible `b_vel` submeshes (ALL `mat_flags` bits `0xff`,
    // including rigid/cloth/translucent submeshes so `skip_entire_vel_emit` NEVER drops an
    // uncovered submesh!) and fast-exit if zero visible skinned submeshes exist.
    u32 vis_skinned_cnt = 0u;
    u32 total_vis_vel_subs = 0u;
    for (s32 m = 0; m < mesh_count; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) continue;
        const u16 entry_lod_mask = *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
        if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) continue;
        if (m < 64) {
            if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) continue;
        } else if (m < 128) {
            if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) continue;
        }
        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) continue;
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) continue;
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) continue;
        const u32 mf = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
        if ((mf & 0xFFu) != 0u) {
            ++total_vis_vel_subs;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (me_is_skinned) {
            ++vis_skinned_cnt;
        }
    }
    if (vis_skinned_cnt == 0u || total_vis_vel_subs == 0u) {
        return ret;
    }

    const ModelPairKey pair_key{
        reinterpret_cast<u64>(entity_id),
        reinterpret_cast<u64>(model_res),
    };
    struct VelTaskMatch {
        s32 mesh_idx{0};
        u32 task_idx{0xFFFFFFFFu};
    };
    // B6-2: Stack inline scratch avoids 2 per-character heap allocs on CPU 1 GXWorker threads.
    std::array<VelTaskMatch, 64u> model_tasks_inline{};
    u32 model_tasks_cnt = 0u;
    std::vector<VelTaskMatch> model_tasks_ovf;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        auto it = g_cpu1_stage.seen_models.find(pair_key);
        if (it != g_cpu1_stage.seen_models.end() && it->second.task_count > 0u) {
            const u32 tc = it->second.task_count;
            if (tc > model_tasks_inline.size()) {
                model_tasks_ovf.reserve(tc);
            }
            for (u32 ti = 0u; ti < tc; ++ti) {
                const u32 cand_idx = it->second.first_task_idx + ti;
                const auto& t = g_cpu1_stage.snap.tasks[cand_idx];
                const VelTaskMatch vm{
                    .mesh_idx = static_cast<s32>(t.key.mesh_idx),
                    .task_idx = cand_idx,
                };
                if (tc <= model_tasks_inline.size()) {
                    model_tasks_inline[model_tasks_cnt++] = vm;
                } else {
                    model_tasks_ovf.push_back(vm);
                }
            }
        }
    }
    const VelTaskMatch* model_tasks_ptr =
        model_tasks_ovf.empty() ? model_tasks_inline.data() : model_tasks_ovf.data();
    const u32 model_tasks_n =
        model_tasks_ovf.empty() ? model_tasks_cnt : static_cast<u32>(model_tasks_ovf.size());
    if (model_tasks_n == 0u) {
        return ret;
    }

    (void)draw_param_src;
    std::array<GpuSkinVelCpuDraw, 128u> loc_draws_inline{};
    u32 loc_draws_cnt = 0u;
    std::vector<GpuSkinVelCpuDraw> loc_draws_ovf;
    auto push_loc_draw = [&](const GpuSkinVelCpuDraw& d) {
        if (loc_draws_ovf.empty() && loc_draws_cnt < loc_draws_inline.size()) {
            loc_draws_inline[loc_draws_cnt++] = d;
        } else {
            if (loc_draws_ovf.empty()) {
                loc_draws_ovf.assign(loc_draws_inline.begin(),
                                     loc_draws_inline.begin() + loc_draws_cnt);
            }
            loc_draws_ovf.push_back(d);
        }
    };
    u32 covered_vel_sub_cnt = 0u;
    u64 covered_mask_lo = 0ULL;
    u64 covered_mask_hi = 0ULL;

    for (s32 m = 0; m < mesh_count && m < 128; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) continue;
        const u16 entry_lod_mask = *reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset);
        if (effective_lod >= 16u || ((entry_lod_mask >> effective_lod) & 1u) == 0u) continue;
        if (m < 64) {
            if (((vis_lo >> static_cast<u32>(m)) & 1ULL) == 0ULL) continue;
        } else {
            if (((vis_hi >> static_cast<u32>(m - 64)) & 1ULL) == 0ULL) continue;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (!me_is_skinned) continue;

        const u16 group_sub_idx =
            *reinterpret_cast<const u16*>(me + kMeshEntryGroupSubIdxOffset);
        if (cloth_provider.IsSubmeshCloth(group_sub_idx)) {
            continue;
        }

        u32 found_task_idx = 0xFFFFFFFFu;
        for (u32 ti = 0u; ti < model_tasks_n; ++ti) {
            if (model_tasks_ptr[ti].mesh_idx == m) {
                found_task_idx = model_tasks_ptr[ti].task_idx;
                break;
            }
        }
        if (found_task_idx == 0xFFFFFFFFu) {
            continue;
        }

        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) continue;
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) continue;
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) continue;

        const void* smgr = *reinterpret_cast<void* const*>(mat + kResolvedMatShaderMgrOffset);
        const u8* flver_mat =
            *reinterpret_cast<const u8* const*>(mat + kResolvedMatFlverMatPtrOffset);
        if (!IsSaneGuestPtr(smgr) || !IsSaneGuestPtr(flver_mat) ||
            mat[kResolvedMatIsTessellatedOffset] != 0u) {
            continue;
        }
        const u32 mat_flags = *reinterpret_cast<const u32*>(mat + kResolvedMatFlagsOffset);
        const char16_t* spx_ptr = nullptr;
        std::size_t spx_len = 0u;
        char spx_ascii[48]{};
        ExtractFlverSpxStem(flver_mat, spx_ptr, spx_len, spx_ascii);
        if (!IsGpuSkinVelMaterial(spx_ptr, spx_len, mat_flags)) {
            continue;
        }

        const u16 num_ibs = *reinterpret_cast<const u16*>(me + kMeshEntryNumIbsOffset);
        const s32* ib_idx_arr =
            *reinterpret_cast<const s32* const*>(me + kMeshEntryIbIdxArrOffset);
        if (num_ibs == 0u || num_ibs > 32u || !IsSaneGuestPtr(ib_idx_arr)) {
            continue;
        }
        bool ib_bad = false;
        u32 ib_matched = 0u;
        GpuSkinVelCpuDraw sub_ibs[32]{};
        for (u32 ii = 0u; ii < num_ibs; ++ii) {
            const s32 ib_idx = ib_idx_arr[ii];
            if (ib_idx < 0) continue;
            const u8* ibe = ib_table + (static_cast<std::size_t>(ib_idx) << 5u);
            const s32 ib_flags = *reinterpret_cast<const s32*>(ibe + kIbEntryFlagsOffset);
            if (ib_flags < 0) continue;
            const u32 entry_lod = (static_cast<u32>(ib_flags) >> 24u) & 0xFu;
            if (entry_lod != effective_lod) continue;
            const u32 topo = *reinterpret_cast<const u32*>(ibe + kIbEntryTopologyOffset);
            const u32 fmt = *reinterpret_cast<const u32*>(ibe + kIbEntryFormatOffset);
            const u32 cull = *reinterpret_cast<const u32*>(ibe + kIbEntryCullModeOffset);
            const u32 idx_cnt = *reinterpret_cast<const u32*>(ibe + kIbEntryIndexCountOffset);
            const u32 sub_start = *reinterpret_cast<const u32*>(ibe + kIbEntrySubStartIdxOffset);
            const u8* ib_wrap =
                *reinterpret_cast<const u8* const*>(ibe + kIbEntryWrapperPtrOffset);
            if (topo != 4u || (fmt != 0x39u && fmt != 0x2au) || (cull != 0u && cull != 2u) ||
                idx_cnt < 3u || !IsSaneGuestPtr(ib_wrap)) {
                ib_bad = true;
                break;
            }
            const u32 base_start =
                *reinterpret_cast<const u32*>(ib_wrap + kIbWrapperBaseStartIdxOffset);
            const u8* ib_gpu_obj =
                *reinterpret_cast<const u8* const*>(ib_wrap + kIbWrapperGpuBufObjOffset);
            if (!IsSaneGuestPtr(ib_gpu_obj)) {
                ib_bad = true;
                break;
            }
            const u64 ib_gpu_base = reinterpret_cast<u64>(
                *reinterpret_cast<const void* const*>(ib_gpu_obj + kRefBufGpuBaseAddrOffset));
            const u32 ib_req_size =
                *reinterpret_cast<const u32*>(ib_gpu_obj + kRefBufRequestedSizeOffset);
            const u64 byte_end =
                (static_cast<u64>(base_start) + static_cast<u64>(sub_start) +
                 static_cast<u64>(idx_cnt)) *
                ((fmt == 0x2au) ? 4ULL : 2ULL);
            if (ib_gpu_base == 0ULL || ib_req_size == 0u || byte_end > ib_req_size) {
                ib_bad = true;
                break;
            }
            sub_ibs[ib_matched++] = GpuSkinVelCpuDraw{
                .task_idx = found_task_idx,
                .ib_va = ib_gpu_base,
                .ib_bytes = ib_req_size,
                .first_index = base_start + sub_start,
                .index_count = idx_cnt,
                .cull_none = static_cast<u8>((cull == 0u) ? 1u : 0u),
                .is_u32 = static_cast<u8>((fmt == 0x2au) ? 1u : 0u),
            };
        }
        if (ib_bad || ib_matched == 0u) {
            continue;
        }
        for (u32 si = 0u; si < ib_matched; ++si) {
            push_loc_draw(sub_ibs[si]);
        }
        ++covered_vel_sub_cnt;
        if (m < 64) {
            covered_mask_lo |= (1ULL << static_cast<u32>(m));
        } else {
            covered_mask_hi |= (1ULL << static_cast<u32>(m - 64));
        }
    }

    const GpuSkinVelCpuDraw* final_draws_ptr =
        loc_draws_ovf.empty() ? loc_draws_inline.data() : loc_draws_ovf.data();
    const u32 final_draws_cnt =
        loc_draws_ovf.empty() ? loc_draws_cnt : static_cast<u32>(loc_draws_ovf.size());
    const bool full_skip =
        (covered_vel_sub_cnt > 0u && covered_vel_sub_cnt == total_vis_vel_subs);
    const bool can_skip = full_skip || (covered_vel_sub_cnt > 0u && allow_mixed_skip);
    if (!can_skip || final_draws_cnt == 0u) {
        return ret;
    }

    std::scoped_lock lk(g_cpu1_stage.mutex);
    if (g_cpu1_stage.snap.vel_draws.size() + final_draws_cnt <= kMaxGpuSkinVelDrawsPerFrame) {
        g_cpu1_stage.snap.vel_draws.insert(g_cpu1_stage.snap.vel_draws.end(), final_draws_ptr,
                                           final_draws_ptr + final_draws_cnt);
        g_cpu1_stage.snap.vel_draws_recorded += final_draws_cnt;
        g_cpu1_stage.snap.vel_skip_cpu1_submeshes += covered_vel_sub_cnt;
        if (full_skip) {
            ++g_cpu1_stage.snap.vel_skip_cpu1_full_models;
        }
        ret.skip_entire_vel_emit = full_skip;
        ret.clear_vis_lo = covered_mask_lo;
        ret.clear_vis_hi = covered_mask_hi;
    }
    return ret;
}

namespace {

// B6-2: Capacity-preserving `GpuSkinningCpuSnapshot` recycler (0 per-frame malloc/free across all
// 10 snapshot vectors on CPU 1 <-> CPU 3 handoff).
std::mutex g_skin_recycle_mutex;
std::vector<GpuSkinningCpuSnapshot> g_skin_recycled_snaps;

void ResetGpuSkinningSnapKeepCap(GpuSkinningCpuSnapshot& s) noexcept {
    s.seq = 0u;
    s.total_skinned_submeshes = 0u;
    s.covered_submeshes = 0u;
    s.total_verts_planned = 0u;
    s.fb_xpbd_cloth = 0u;
    s.fb_chrmake_morph = 0u;
    s.fb_unsupported_vfmt = 0u;
    s.fb_no_bone_palette = 0u;
    s.fb_over_budget = 0u;
    s.single_stream_tasks = 0u;
    s.dual_stream_tasks = 0u;
    s.u16_bone_idx_tasks = 0u;
    s.unique_models = 0u;
    s.shadow_buf_bone_hits = 0u;
    s.mat_array_bone_fallbacks = 0u;
    s.shadow_draws_recorded = 0u;
    s.shadow_models_skipped_full = 0u;
    s.shadow_submeshes_skipped_total = 0u;
    s.gbuf_draws_recorded = 0u;
    s.gbuf_skip_cpu1_submeshes = 0u;
    s.gbuf_skip_cpu1_full_models = 0u;
    s.vel_draws_recorded = 0u;
    s.vel_skip_cpu1_submeshes = 0u;
    s.vel_skip_cpu1_full_models = 0u;
    s.shadow_rej = GpuSkinShadowRejStats{};
    s.gbuf_audit = GpuSkinGbufAuditStats{};
    s.tasks.clear();
    s.bones.clear();
    s.shadow_views.clear();
    s.shadow_view_draw_counts.clear();
    s.shadow_draws.clear();
    s.shadow_mat_candidates.clear();
    s.gbuf_candidates.clear();
    s.gbuf_entities.clear();
    s.gbuf_draws.clear();
    s.vel_draws.clear();
    s.rt_extra_draws.clear();
    s.rt_cloth_draws.clear();
    s.rt_cloth_vb_blob.clear();
    s.rt_rigid_draws.clear();
    s.rt_mat_candidates.clear();
}

void RecycleGpuSkinningSnap(GpuSkinningCpuSnapshot&& s) noexcept {
    ResetGpuSkinningSnapKeepCap(s);
    std::scoped_lock lk(g_skin_recycle_mutex);
    if (g_skin_recycled_snaps.size() < 4u) {
        g_skin_recycled_snaps.push_back(std::move(s));
    }
}

[[nodiscard]] GpuSkinningCpuSnapshot AcquireRecycledGpuSkinningSnap() noexcept {
    std::scoped_lock lk(g_skin_recycle_mutex);
    if (!g_skin_recycled_snaps.empty()) {
        GpuSkinningCpuSnapshot s = std::move(g_skin_recycled_snaps.back());
        g_skin_recycled_snaps.pop_back();
        return s;
    }
    return GpuSkinningCpuSnapshot{};
}

[[nodiscard]] u64 SealCpu1StageLocked(GpuSkinningCpuSnapshot& out_sealed) noexcept {
    for (auto& slot : g_armed_shadow_view_by_pass) {
        slot.store(0u, std::memory_order_release);
    }
    const u64 seq = g_cpu1_stage.pending_seq++;
    if (g_cpu1_stage.pending_seq == 0ULL) {
        g_cpu1_stage.pending_seq = 1ULL;
    }
    g_cpu1_pending_seq.store(g_cpu1_stage.pending_seq, std::memory_order_release);
    g_cpu1_stage.seal_pending = false;
    g_cpu1_stage.snap.shadow_rej.rigid_mdl +=
        g_sh_rej_rigid_mdl.exchange(0u, std::memory_order_relaxed);

    // Publish entity LightEnvTable handles into the race-free side ring BEFORE CPU 3 can consume
    // `out_sealed`, so CPU 2 (`SubmitGpuSkinGbufFrameGlobal`) always sees exact handles post-`0x2219540`.
    if (g_gpu_skin_gbuf_enabled.load(std::memory_order_relaxed)) {
        std::scoped_lock llk(g_skin_gbuf_lset_ring_mutex);
        auto& lslot = g_skin_gbuf_lset_ring[seq & (kGpuSkinningSeqRingSlots - 1u)];
        lslot.seq = seq;
        lslot.handles.resize(g_cpu1_stage.snap.gbuf_entities.size());
        lslot.fallback_mat_ids.resize(g_cpu1_stage.snap.gbuf_entities.size());
        for (std::size_t i = 0u; i < g_cpu1_stage.snap.gbuf_entities.size(); ++i) {
            lslot.handles[i] = g_cpu1_stage.snap.gbuf_entities[i].light_env_handle;
            lslot.fallback_mat_ids[i] = g_cpu1_stage.snap.gbuf_entities[i].fallback_mat_id_u8;
        }
        lslot.valid = true;
    }

    out_sealed = std::move(g_cpu1_stage.snap);
    g_cpu1_stage.snap = AcquireRecycledGpuSkinningSnap();
    g_cpu1_stage.seen_models.clear();
    g_cpu1_stage.seen_shadow_mat_cands.clear();
    g_cpu1_stage.rt_seen_models.clear();
    g_cpu1_stage.seen_rt_mat_cands.clear();
    return seq;
}

void RotateAuditSeenSets() noexcept {
    std::scoped_lock alk(g_audit_cov.mutex);
    g_audit_cov.seen_res_prev = std::move(g_audit_cov.seen_res_last);
    g_audit_cov.seen_res_last = std::move(g_audit_cov.seen_res_cur);
    g_audit_cov.seen_res_cur.clear();
}

} // namespace

void EnterScenePassExecuteGlobal() noexcept {
    g_scene_pass_nesting.fetch_add(1u, std::memory_order_acq_rel);
}

u64 LeaveScenePassExecuteAndSealIfPendingGlobal() noexcept {
    u32 prev = g_scene_pass_nesting.load(std::memory_order_acquire);
    while (prev > 0u &&
           !g_scene_pass_nesting.compare_exchange_weak(prev, prev - 1u, std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {}
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return 0ULL;
    }
    GpuSkinningCpuSnapshot sealed{};
    u64 seq = 0ULL;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        if (!g_cpu1_stage.seal_pending) {
            return 0ULL;
        }
        seq = SealCpu1StageLocked(sealed);
    }
    if (GetGpuSkinningMode() == GpuSkinningMode::Audit) {
        RotateAuditSeenSets();
    }
    return g_skin_seq_ring.PublishWithSeq(seq, std::move(sealed));
}

u64 SealOrReserveGpuSkinningFrameGlobal() noexcept {
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return 0ULL;
    }
    if (g_scene_pass_nesting.load(std::memory_order_acquire) == 0u) {
        return SealGpuSkinningFrameGlobal();
    }
    GpuSkinningCpuSnapshot prior_sealed{};
    u64 prior_seq = 0ULL;
    u64 reserved_seq = 0ULL;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        if (g_cpu1_stage.seal_pending) {
            // Failsafe if a prior ScenePass exited without sealing.
            prior_seq = SealCpu1StageLocked(prior_sealed);
        }
        g_cpu1_stage.seal_pending = true;
        reserved_seq = g_cpu1_stage.pending_seq;
    }
    if (prior_seq != 0ULL) {
        if (GetGpuSkinningMode() == GpuSkinningMode::Audit) {
            RotateAuditSeenSets();
        }
        (void)g_skin_seq_ring.PublishWithSeq(prior_seq, std::move(prior_sealed));
    }
    return reserved_seq;
}

u64 SealGpuSkinningFrameGlobal() noexcept {
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return 0ULL;
    }
    GpuSkinningCpuSnapshot sealed{};
    u64 seq = 0ULL;
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        seq = SealCpu1StageLocked(sealed);
    }
    if (GetGpuSkinningMode() == GpuSkinningMode::Audit) {
        RotateAuditSeenSets();
    }
    return g_skin_seq_ring.PublishWithSeq(seq, std::move(sealed));
}

std::optional<GpuSkinningCpuSnapshot> FetchGpuSkinningSnapshotForTest(u64 seq) {
    return g_skin_seq_ring.FetchBySeq(seq);
}

void AuditObservePlaybackDrawGlobal(GpuSkinAuditDrawSrc src, const u8* model_res,
                                    u64 entity_vtbl_rva, s32 pass_type, u32 count, u64 disp_lo,
                                    u64 disp_hi) noexcept {
    if (GetGpuSkinningMode() != GpuSkinningMode::Audit) [[likely]] {
        return;
    }
    if (!IsSaneGuestPtr(model_res)) {
        // Still record `op3_alt` calls even if `alt` had no direct `model_res` pointer!
        if (src == GpuSkinAuditDrawSrc::Op3Alt) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.op3_alt_models;
            ++g_audit_cov.unseen_op3_alt;
            const u64 log_key = (static_cast<u64>(src) << 56u) ^ entity_vtbl_rva;
            if (g_audit_cov.unseen_logged_count < 5u &&
                g_audit_cov.unseen_logged_keys.emplace(log_key).second) {
                const u32 idx = ++g_audit_cov.unseen_logged_count;
                std::fprintf(
                    stderr,
                    "[VkGpuSkinning][audit-unseen] #%u src=op3_alt model_res=0x0 vtbl_rva=0x%llx "
                    "pass_type=%d count=%u | disp=0x%016llx:0x%016llx\n",
                    idx, static_cast<unsigned long long>(entity_vtbl_rva), pass_type, count,
                    static_cast<unsigned long long>(disp_lo),
                    static_cast<unsigned long long>(disp_hi));
            }
        }
        return;
    }

    const s32 bone_cnt = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    const s32 mesh_cnt = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_cnt <= 0 || mesh_cnt > 512) {
        return;
    }
    const u8* mesh_table =
        *reinterpret_cast<const u8* const*>(model_res + kModelResMeshTableOffset);
    void* const* mat_table =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableOffset);
    void* const* mat_table_end =
        *reinterpret_cast<void* const* const*>(model_res + kModelResMatTableEndOffset);
    if (!IsSaneGuestPtr(mesh_table) || !IsSaneGuestPtr(mat_table) ||
        !IsSaneGuestPtr(mat_table_end) || mat_table_end < mat_table) {
        return;
    }
    const std::size_t mat_table_count = static_cast<std::size_t>(mat_table_end - mat_table);

    u32 skinned_cnt = 0u;
    u32 streams_1s = 0u;
    u32 streams_2s = 0u;
    for (s32 m = 0; m < mesh_cnt; ++m) {
        const u8* me = mesh_table + static_cast<std::size_t>(m) * kMeshEntryStride;
        if ((*reinterpret_cast<const u32*>(me + kMeshEntryFlagsOffset) & 1u) == 0u) {
            continue;
        }
        if ((*reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset) & 0x7u) == 0u) {
            continue;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (!me_is_skinned) {
            continue;
        }
        const u16 mat_idx = *reinterpret_cast<const u16*>(me + kMeshEntryMatIndexOffset);
        if (mat_idx >= mat_table_count) {
            continue;
        }
        const auto* mat = static_cast<const u8*>(mat_table[mat_idx]);
        if (!IsSaneGuestPtr(mat)) {
            continue;
        }
        const u64 mlo = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset);
        const u64 mhi = *reinterpret_cast<const u64*>(mat + kResolvedMatDispMaskOffset + 8u);
        if (((mlo & disp_lo) | (mhi & disp_hi)) == 0ULL) {
            continue;
        }
        ++skinned_cnt;
        const u16 num_vbs = *reinterpret_cast<const u16*>(me + kMeshEntryNumVbsOffset);
        if (num_vbs >= 2u) {
            ++streams_2s;
        } else if (num_vbs == 1u) {
            ++streams_1s;
        }
    }

    // Ignore rigid static map/prop draws (`skinned_cnt == 0 && bone_cnt <= 1`).
    if (skinned_cnt == 0u) {
        return;
    }

    const u64 res_u64 = reinterpret_cast<u64>(model_res);
    std::scoped_lock alk(g_audit_cov.mutex);
    const bool seen = (g_audit_cov.seen_res_cur.count(res_u64) != 0u) ||
                      (g_audit_cov.seen_res_last.count(res_u64) != 0u) ||
                      (g_audit_cov.seen_res_prev.count(res_u64) != 0u);
    const u32 eff_cnt = std::max(1u, count);
    switch (src) {
    case GpuSkinAuditDrawSrc::Op3P0:
        ++g_audit_cov.op3_p0_models;
        g_audit_cov.op3_p0_submeshes += skinned_cnt;
        if (!seen) ++g_audit_cov.unseen_op3_p0;
        break;
    case GpuSkinAuditDrawSrc::Op3Alt:
        ++g_audit_cov.op3_alt_models;
        g_audit_cov.op3_alt_submeshes += skinned_cnt;
        if (!seen) ++g_audit_cov.unseen_op3_alt;
        break;
    case GpuSkinAuditDrawSrc::Instanced:
        ++g_audit_cov.inst_calls;
        g_audit_cov.inst_total_count += eff_cnt;
        g_audit_cov.inst_submeshes += static_cast<u64>(skinned_cnt) * eff_cnt;
        if (!seen) ++g_audit_cov.unseen_inst;
        break;
    }

    if (!seen && g_audit_cov.unseen_logged_count < 5u) {
        const u64 log_key = (static_cast<u64>(src) << 56u) ^ res_u64;
        if (g_audit_cov.unseen_logged_keys.emplace(log_key).second) {
            const u32 idx = ++g_audit_cov.unseen_logged_count;
            const char* src_name = (src == GpuSkinAuditDrawSrc::Op3P0)   ? "op3_p0"
                                   : (src == GpuSkinAuditDrawSrc::Op3Alt) ? "op3_alt"
                                                                          : "inst";
            const u32 is_glob = (model_res[kModelResIsGlobalBoneOffset] != 0u) ? 1u : 0u;
            std::fprintf(
                stderr,
                "[VkGpuSkinning][audit-unseen] #%u src=%s model_res=0x%llx vtbl_rva=0x%llx "
                "pass_type=%d count=%u | mesh=%d skinned_cnt=%u bone_cnt=%d(glob=%u) "
                "streams(1s=%u 2s=%u) disp=0x%016llx:0x%016llx\n",
                idx, src_name, static_cast<unsigned long long>(res_u64),
                static_cast<unsigned long long>(entity_vtbl_rva), pass_type, eff_cnt, mesh_cnt,
                skinned_cnt, bone_cnt, is_glob, streams_1s, streams_2s,
                static_cast<unsigned long long>(disp_lo),
                static_cast<unsigned long long>(disp_hi));
        }
    }
}

// ============================================================================
// VkGpuSkinningPass (CPU 3 Vulkan Compute Executor)
// ============================================================================

VkGpuSkinningPass::VkGpuSkinningPass(const Instance& instance_, Scheduler& scheduler_,
                                     Runtime& runtime_, BindlessRegistry* bindless,
                                     PipelineCache* pipeline_cache)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, bindless_{bindless},
      pipeline_cache_{pipeline_cache} {
    const GpuSkinningMode requested = ParseGpuSkinningModeEnv();
    const GpuSkinGbufMode requested_gbuf = ParseGpuSkinGbufModeEnv();
    shadow_cutout_enabled_ = ParseGpuSkinShadowCutoutEnv();
    vel_env_enabled_ = ParseGpuSkinVelEnv();
    periodic_log_enabled_ = ParseGpuSkinLogEnv();
    const bool tight_vram = instance.IsTightVramDevice();
    pool_ = ComputeGpuSkinningPoolProfile(tight_vram);

    if (requested == GpuSkinningMode::Off) {
        mode_ = GpuSkinningMode::Off;
        gbuf_mode_ = GpuSkinGbufMode::Off;
        g_gpu_skinning_enabled.store(false, std::memory_order_release);
        g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
        g_gpu_skin_shadow_cutout_enabled.store(false, std::memory_order_release);
        g_gpu_skin_vel_env_enabled.store(false, std::memory_order_release);
        g_gpu_skin_gbuf_enabled.store(false, std::memory_order_release);
        g_gpu_skin_gbuf_mode.store(static_cast<u8>(GpuSkinGbufMode::Off), std::memory_order_release);
        PublishTelemetry();
        return;
    }

    if (!instance.IsGpuDrivenMdiSupported()) {
        std::fprintf(stderr,
                     "[VkGpuSkinning] GPU-Driven MDI/BDA unsupported on this device -> fallback Off\n");
        mode_ = GpuSkinningMode::Off;
        gbuf_mode_ = GpuSkinGbufMode::Off;
        g_gpu_skinning_enabled.store(false, std::memory_order_release);
        g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
        g_gpu_skin_shadow_cutout_enabled.store(false, std::memory_order_release);
        g_gpu_skin_vel_env_enabled.store(false, std::memory_order_release);
        g_gpu_skin_gbuf_enabled.store(false, std::memory_order_release);
        g_gpu_skin_gbuf_mode.store(static_cast<u8>(GpuSkinGbufMode::Off), std::memory_order_release);
        PublishTelemetry();
        return;
    }

    mode_ = requested;
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    if (!has_bindless) {
        if (requested_gbuf != GpuSkinGbufMode::Off ||
            (mode_ == GpuSkinningMode::Active && shadow_cutout_enabled_)) {
            std::fprintf(stderr,
                         "[VkGpuSkinning] BindlessRegistry unavailable -> Skinned G-Buffer & "
                         "Cutout Shadow MDI fallback Off (Opaque Shadows + Velocity MDI active)\n");
        }
        gbuf_mode_ = GpuSkinGbufMode::Off;
    } else {
        gbuf_mode_ = requested_gbuf;
    }
    g_gpu_skin_shadow_cutout_enabled.store(
        mode_ == GpuSkinningMode::Active && shadow_cutout_enabled_, std::memory_order_release);
    g_gpu_skin_vel_env_enabled.store(
        mode_ == GpuSkinningMode::Active && vel_env_enabled_, std::memory_order_release);
    slot_allocator_.Reset(pool_.max_vertices, pool_.retire_grace_frames);
    if (mode_ == GpuSkinningMode::Audit) {
        std::scoped_lock alk(g_audit_cov.mutex);
        g_audit_cov.ResetAll();
    }
    if (gbuf_mode_ != GpuSkinGbufMode::Off) {
        std::scoped_lock slk(g_gbuf_spx_rej_mutex);
        g_gbuf_spx_rej_logged.clear();
        g_gbuf_spx_rej_count = 0u;
    }
    for (auto& s : g_armed_shadow_view_by_pass) {
        s.store(0u, std::memory_order_release);
    }
    g_scene_pass_nesting.store(0u, std::memory_order_release);
    g_sh_rej_rigid_mdl.store(0u, std::memory_order_relaxed);
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        g_cpu1_stage.seal_pending = false;
        g_cpu1_stage.seen_models.clear();
        g_cpu1_stage.seen_shadow_mat_cands.clear();
        g_cpu1_stage.rt_seen_models.clear();
        g_cpu1_stage.seen_rt_mat_cands.clear();
        g_cpu1_stage.snap = GpuSkinningCpuSnapshot{};
        g_cpu1_stage.scratch_model_draws.reserve(64u);
    }
    g_gpu_skinning_max_verts.store(pool_.max_vertices, std::memory_order_release);
    g_gpu_skinning_max_tasks.store(pool_.max_tasks, std::memory_order_release);
    g_gpu_skinning_max_bones.store(pool_.max_bones, std::memory_order_release);
    g_cpu1_pending_seq.store(g_cpu1_stage.pending_seq, std::memory_order_release);
    ClearReadyGbufMatsGlobal();
    ClearSkinGbufHandoffRingsGlobal();
    ClearSkinVelHandoffRingGlobal();
    ClearSkinGbufBisectState();
    g_gpu_skin_gbuf_bindless_avail.store(bindless_ != nullptr && bindless_->IsAvailable(),
                                         std::memory_order_release);
    g_gpu_skinning_mode.store(static_cast<u8>(mode_), std::memory_order_release);
    g_gpu_skinning_enabled.store(true, std::memory_order_release);
    g_gpu_skin_gbuf_mode.store(static_cast<u8>(gbuf_mode_), std::memory_order_release);
    g_gpu_skin_gbuf_enabled.store(gbuf_mode_ != GpuSkinGbufMode::Off, std::memory_order_release);
    PublishTelemetry();

    std::fprintf(stderr,
                 "[VkGpuSkinning] initialized (mode=%s, cutout=%s, gbuf=%s, vel=%s, profile=%s, "
                 "max_verts=%u [cpu1_cap=%u], max_tasks=%u, max_bones=%u, vram=%.1f MiB "
                 "[pingpong=%.1f MiB DeviceLocal, ring=%.1f MiB Stream], %s)\n",
                 ModeToString(mode_),
                 (mode_ == GpuSkinningMode::Active && shadow_cutout_enabled_ && has_bindless)
                     ? "Active"
                     : "Off",
                 GbufModeToString(gbuf_mode_),
                 (mode_ == GpuSkinningMode::Active && vel_env_enabled_) ? "Active" : "Off",
                 pool_.tight_vram ? "compact(<=6.5GiB)" : "full", pool_.max_vertices,
                 Cpu1SafeVertexBudget(pool_.max_vertices), pool_.max_tasks, pool_.max_bones,
                 static_cast<double>(pool_.TotalBudgetBytes()) / (1024.0 * 1024.0),
                 static_cast<double>(pool_.PingPongVramBytes()) / (1024.0 * 1024.0),
                 static_cast<double>(pool_.StreamRingBytes()) / (1024.0 * 1024.0),
                 (mode_ == GpuSkinningMode::Active && gbuf_mode_ == GpuSkinGbufMode::Active)
                     ? "Skinned Shadow/Cutout + G-Buffer + Velocity MDI active (live A/B in God Menu)"
                     : (mode_ == GpuSkinningMode::Active)
                           ? "Skinned Shadow + Velocity MDI active (live A/B in God Menu)"
                           : "Phase A dry-run audit — legacy draws untouched");
}

VkGpuSkinningPass::~VkGpuSkinningPass() {
    g_gpu_skinning_enabled.store(false, std::memory_order_release);
    g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
    g_gpu_skin_shadow_cutout_enabled.store(false, std::memory_order_release);
    g_gpu_skin_vel_env_enabled.store(false, std::memory_order_release);
    g_gpu_skin_gbuf_enabled.store(false, std::memory_order_release);
    g_gpu_skin_gbuf_mode.store(static_cast<u8>(GpuSkinGbufMode::Off), std::memory_order_release);
    g_gpu_skin_gbuf_bindless_avail.store(false, std::memory_order_release);
    ClearReadyGbufMatsGlobal();
    ClearSkinGbufHandoffRingsGlobal();
    ClearSkinVelHandoffRingGlobal();
    ClearSkinGbufBisectState();
    for (auto& s : g_armed_shadow_view_by_pass) {
        s.store(0u, std::memory_order_release);
    }
    g_scene_pass_nesting.store(0u, std::memory_order_release);
    g_sh_rej_rigid_mdl.store(0u, std::memory_order_relaxed);
    g_rt_skin_capture_enabled.store(false, std::memory_order_release);
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        g_cpu1_stage.seal_pending = false;
        g_cpu1_stage.seen_models.clear();
        g_cpu1_stage.seen_shadow_mat_cands.clear();
        g_cpu1_stage.rt_seen_models.clear();
        g_cpu1_stage.seen_rt_mat_cands.clear();
        g_cpu1_stage.snap = GpuSkinningCpuSnapshot{};
    }
    g_skin_seq_ring.Clear();

    if (mode_ != GpuSkinningMode::Off && stats_.frames_dispatched > 0u) {
        DrainCompletedReadbacks(false);
        const double cov_pct =
            (stats_.total_submeshes > 0u)
                ? (100.0 * static_cast<double>(stats_.covered_submeshes) /
                   static_cast<double>(stats_.total_submeshes))
                : 0.0;
        const double prev_pct =
            (stats_.covered_submeshes > 0u)
                ? (100.0 * static_cast<double>(stats_.prev_valid_submeshes) /
                   static_cast<double>(stats_.covered_submeshes))
                : 0.0;
        std::fprintf(
            stderr,
            "[VkGpuSkinning][shutdown] frames=%llu (empty=%llu) | seq_sync=%llu/%llu drop=%llu "
            "ring_waits=%llu | cov=%llu/%llu (%.1f%%) prev_valid=%.1f%% | "
            "sh_mdi(draws=%llu cut=%llu rec=%llu skip_cpu1=%llu[full=%llu] views=%llu tgt_miss=%llu pipes=%zu+%zu) | "
            "sh_drop(ib=%llu vtx=%llu unexec_v=%llu unexec_d=%llu seq=%llu) | "
            "gb_mdi(draws=%llu rec=%llu skip_cpu1=%llu[full=%llu] rt7=%llu tgt_miss=%llu pipes=%zu) | "
            "gb_drop(ib=%llu vtx=%llu pipe=%llu unexec=%llu seq=%llu) | "
            "vel_mdi(draws=%llu rec=%llu skip_cpu1=%llu[full=%llu] pipes=%zu) | "
            "vel_drop(ib=%llu vtx=%llu tgt=%llu unexec=%llu seq=%llu) | "
            "fb(xpbd=%llu chrmake=%llu vfmt=%llu bone=%llu budget=%llu unres_vb=%llu) | "
            "peak(verts=%u tasks=%u bones=%u) slots(alloc=%llu retire=%llu live=%u)\n",
            static_cast<unsigned long long>(stats_.frames_dispatched),
            static_cast<unsigned long long>(stats_.empty_frames),
            static_cast<unsigned long long>(stats_.seq_ok),
            static_cast<unsigned long long>(stats_.seq_miss),
            static_cast<unsigned long long>(stats_.seq_miss),
            static_cast<unsigned long long>(stats_.ring_waits),
            static_cast<unsigned long long>(stats_.covered_submeshes),
            static_cast<unsigned long long>(stats_.total_submeshes), cov_pct, prev_pct,
            static_cast<unsigned long long>(stats_.shadow_mdi_draws),
            static_cast<unsigned long long>(stats_.shadow_mdi_cutout_draws),
            static_cast<unsigned long long>(stats_.shadow_draws_recorded),
            static_cast<unsigned long long>(stats_.shadow_skip_cpu1_submeshes),
            static_cast<unsigned long long>(stats_.shadow_skip_cpu1_full_models),
            static_cast<unsigned long long>(stats_.shadow_mdi_views),
            static_cast<unsigned long long>(stats_.shadow_target_misses), shadow_pipelines_.size(),
            shadow_cutout_pipelines_.size(),
            static_cast<unsigned long long>(stats_.sh_drop_ib),
            static_cast<unsigned long long>(stats_.sh_drop_vtx),
            static_cast<unsigned long long>(stats_.sh_drop_unexec_views),
            static_cast<unsigned long long>(stats_.sh_drop_unexec_draws),
            static_cast<unsigned long long>(stats_.sh_drop_seq),
            static_cast<unsigned long long>(stats_.gbuf_mdi_draws),
            static_cast<unsigned long long>(stats_.gbuf_draws_recorded),
            static_cast<unsigned long long>(stats_.gbuf_skip_cpu1_submeshes),
            static_cast<unsigned long long>(stats_.gbuf_skip_cpu1_full_models),
            static_cast<unsigned long long>(stats_.gbuf_mdi_rt7_frames),
            static_cast<unsigned long long>(stats_.gbuf_target_misses),
            gbuf_pipelines_.size() * 4u,
            static_cast<unsigned long long>(stats_.gb_drop_ib),
            static_cast<unsigned long long>(stats_.gb_drop_vtx),
            static_cast<unsigned long long>(stats_.gb_drop_pipe),
            static_cast<unsigned long long>(stats_.gb_drop_unexec),
            static_cast<unsigned long long>(stats_.gb_drop_seq),
            static_cast<unsigned long long>(stats_.vel_mdi_draws),
            static_cast<unsigned long long>(stats_.vel_draws_recorded),
            static_cast<unsigned long long>(stats_.vel_skip_cpu1_submeshes),
            static_cast<unsigned long long>(stats_.vel_skip_cpu1_full_models),
            vel_pipelines_.size(),
            static_cast<unsigned long long>(stats_.vel_drop_ib),
            static_cast<unsigned long long>(stats_.vel_drop_vtx),
            static_cast<unsigned long long>(stats_.vel_drop_tgt),
            static_cast<unsigned long long>(stats_.vel_drop_unexec),
            static_cast<unsigned long long>(stats_.vel_drop_seq),
            static_cast<unsigned long long>(stats_.fb_xpbd_cloth),
            static_cast<unsigned long long>(stats_.fb_chrmake_morph),
            static_cast<unsigned long long>(stats_.fb_unsupported_vfmt),
            static_cast<unsigned long long>(stats_.fb_no_bone_palette),
            static_cast<unsigned long long>(stats_.fb_over_budget),
            static_cast<unsigned long long>(stats_.fb_unresolved_vb), stats_.peak_frame_verts,
            stats_.peak_frame_tasks, stats_.peak_frame_bones,
            static_cast<unsigned long long>(slot_allocator_.TotalAllocs()),
            static_cast<unsigned long long>(slot_allocator_.TotalRetires()),
            slot_allocator_.ActiveSlotCount());
        if (gbuf_mode_ != GpuSkinGbufMode::Off) {
            LogGbufAuditStats("shutdown");
        }
    }

    RetireStaleGbufMaterials(/*release_all=*/true);
    if (gpu_ready_ || shadow_base_ready_ || shadow_cutout_res_ready_ || gbuf_res_ready_ ||
        vel_res_ready_) {
        scheduler.Finish();
    }
    active_vel_draws_.clear();
    vel_pipelines_.clear();
    for (auto& vslot : vel_ring_) {
        vslot.draws_buf.reset();
        vslot.ubo_buf.reset();
        vslot.set0 = VK_NULL_HANDLE;
    }
    vel_fs_mod_.reset();
    vel_vs_mod_.reset();
    vel_pipe_layout_.reset();
    vel_desc_pool_.reset();
    vel_set0_dsl_.reset();
    active_shadow_cutout_valid_ = false;
    shadow_cutout_pipelines_.clear();
    for (auto& cslot : shadow_cutout_ring_) {
        cslot.descs_buf.reset();
        cslot.set0 = VK_NULL_HANDLE;
    }
    shadow_cutout_fs_vsm_mod_.reset();
    shadow_cutout_fs_pcss_mod_.reset();
    shadow_cutout_fs_csm_mod_.reset();
    shadow_cutout_vs_mod_.reset();
    shadow_cutout_pipe_layout_.reset();
    shadow_cutout_desc_pool_.reset();
    shadow_cutout_set1_empty_set_ = VK_NULL_HANDLE;
    shadow_cutout_set1_empty_dsl_.reset();
    shadow_cutout_set0_dsl_.reset();
    active_gbuf_draws_.clear();
    active_gbuf_entities_.clear();
    gbuf_pipelines_.clear();
    for (auto& gslot : gbuf_ring_) {
        gslot.draws_buf.reset();
        gslot.entities_buf.reset();
        gslot.ubo_buf.reset();
        gslot.set0 = VK_NULL_HANDLE;
    }
    gbuf_paint_spec_fallback_view_.reset();
    gbuf_paint_alb_fallback_view_.reset();
    gbuf_env_fallback_view_.reset();
    gbuf_paint_spec_fallback_img_.Destroy();
    gbuf_paint_alb_fallback_img_.Destroy();
    gbuf_env_fallback_img_.Destroy();
    gbuf_fs_cut_mv_mod_.reset();
    gbuf_fs_cut_mod_.reset();
    gbuf_fs_op_mv_mod_.reset();
    gbuf_fs_op_mod_.reset();
    gbuf_vs_mv_mod_.reset();
    gbuf_vs_mod_.reset();
    gbuf_env_paint_sampler_.reset();
    gbuf_pipe_layout_.reset();
    gbuf_desc_pool_.reset();
    gbuf_set1_empty_set_ = VK_NULL_HANDLE;
    gbuf_set1_empty_dsl_.reset();
    gbuf_set0_dsl_.reset();
    active_shadow_views_.clear();
    shadow_pipelines_.clear();
    shadow_fs_vsm_mod_.reset();
    shadow_fs_pcss_mod_.reset();
    shadow_vs_mod_.reset();
    shadow_pipe_layout_.reset();
    audit_src1_rb_buf_.reset();
    audit_src0_rb_buf_.reset();
    audit_verify_rb_buf_.reset();
    for (auto& slot : ring_) {
        slot.tasks_buf.reset();
        slot.bones_buf.reset();
        slot.wg_map_buf.reset();
        slot.stats_dev_buf.reset();
        slot.stats_rb_buf.reset();
    }
    vb_pool_[0].reset();
    vb_pool_[1].reset();
    compute_pipeline_.reset();
    pipe_layout_.reset();
    dsl_.reset();
}

void VkGpuSkinningPass::OnFrameStart() noexcept {
    // Always clear per-frame RT dynamic/rigid/cloth BDA snapshots at frame start so loading
    // screens or non-skinning frames NEVER feed stale/freed guest `VkDeviceAddress` pointers into
    // `VkRtAccelManager::BuildFrame()` across map unloads or warps.
    active_rt_skinned_.clear();
    active_rt_cloth_.clear();
    active_rt_cloth_vb_blob_.clear();
    active_rt_rigid_.clear();
    active_rt_direct_erase_gen_ = 0u;
    if (mode_ == GpuSkinningMode::Off) {
        return;
    }
    DrainCompletedReadbacks(false);
}

bool VkGpuSkinningPass::EnsureGpuResources() {
    if (gpu_ready_) {
        return true;
    }
    if (gpu_init_failed_ || mode_ == GpuSkinningMode::Off) {
        return false;
    }

    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        gpu_init_failed_ = true;
        return false;
    }

    // Strictly Set 0 push descriptors ONLY (never touches Set 1 Character MV or Set 2 Bindless).
    const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    dsl_ = Check(dev.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));

    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(GpuSkinPushConstants),
    };
    const vk::DescriptorSetLayout dsl = *dsl_;
    pipe_layout_ = Check(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    }));

    const vk::ShaderModule mod = CompileSPV(GPU_SKINNING_COMP, dev);
    if (!mod) {
        std::fprintf(stderr, "[VkGpuSkinning] ERROR: failed to compile gpu_skinning.comp\n");
        gpu_init_failed_ = true;
        return false;
    }
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    compute_pipeline_ = Check(dev.createComputePipelineUnique(
        vk_cache, vk::ComputePipelineCreateInfo{
                      .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                .module = mod,
                                .pName = "main"},
                      .layout = *pipe_layout_,
                  }));
    dev.destroyShaderModule(mod);
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }

    const u64 vb_bank_bytes = static_cast<u64>(pool_.max_vertices) * sizeof(GpuSkinnedVertex);
    vb_pool_[0] = std::make_unique<VideoCore::Buffer>(
        instance, 0, vb_bank_bytes, VideoCore::MemoryType::DeviceLocal, "GpuSkinnedVbBank0");
    vb_pool_[1] = std::make_unique<VideoCore::Buffer>(
        instance, 0, vb_bank_bytes, VideoCore::MemoryType::DeviceLocal, "GpuSkinnedVbBank1");

    const u64 tasks_bytes = static_cast<u64>(pool_.max_tasks) * sizeof(GpuSkinDispatchTask);
    const u64 bones_bytes = static_cast<u64>(pool_.max_bones) * sizeof(GpuSkinBone3x4);
    const u64 wg_map_bytes = static_cast<u64>(pool_.MaxWgMapEntries()) * sizeof(u32);
    const u64 stats_bytes = sizeof(GpuSkinStatsGpu);

    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.tasks_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, tasks_bytes, VideoCore::MemoryType::Stream, "GpuSkinTasksSSBO");
        slot.bones_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, bones_bytes, VideoCore::MemoryType::Stream, "GpuSkinBonesSSBO");
        slot.wg_map_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, wg_map_bytes, VideoCore::MemoryType::Stream, "GpuSkinWgMapSSBO");
        slot.stats_dev_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, stats_bytes, VideoCore::MemoryType::DeviceLocal, "GpuSkinStatsDev");
        slot.stats_rb_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, stats_bytes, VideoCore::MemoryType::HostCached, "GpuSkinStatsReadback");
        slot.last_used_tick = 0u;
        slot.pending_readback = false;
    }

    if (mode_ == GpuSkinningMode::Audit) {
        audit_verify_rb_buf_ = std::make_unique<VideoCore::Buffer>(
            instance, 0, static_cast<u64>(kAuditVerifyMaxVerts) * sizeof(GpuSkinnedVertex),
            VideoCore::MemoryType::HostCached, "GpuSkinAuditVerifyReadback");
        audit_src0_rb_buf_ = std::make_unique<VideoCore::Buffer>(
            instance, 0, kAuditVerifyMaxSrcBytes, VideoCore::MemoryType::HostCached,
            "GpuSkinAuditSrc0Readback");
        audit_src1_rb_buf_ = std::make_unique<VideoCore::Buffer>(
            instance, 0, kAuditVerifyMaxSrcBytes, VideoCore::MemoryType::HostCached,
            "GpuSkinAuditSrc1Readback");
    }

    gpu_ready_ = true;
    return true;
}

void VkGpuSkinningPass::DrainCompletedReadbacks(bool force_wait) {
    if (!gpu_ready_) {
        return;
    }
    for (auto& slot : ring_) {
        if (!slot.pending_readback || !slot.stats_rb_buf) {
            continue;
        }
        if (force_wait && slot.last_used_tick != 0u && !scheduler.IsFree(slot.last_used_tick)) {
            scheduler.Wait(slot.last_used_tick);
        }
        if (slot.last_used_tick == 0u || scheduler.IsFree(slot.last_used_tick)) {
            slot.stats_rb_buf->Invalidate(0u, sizeof(GpuSkinStatsGpu));
            GpuSkinStatsGpu s{};
            std::memcpy(&s, slot.stats_rb_buf->mapped_data.data(), sizeof(s));
            stats_.last_gpu_tasks = s.tasks_dispatched;
            stats_.last_gpu_verts = s.verts_written;
            stats_.last_gpu_oob_clamps = s.oob_bone_clamps;
            stats_.last_gpu_zero_weights = s.zero_weight_verts;
            slot.pending_readback = false;
        }
    }

    // Complete one-shot CPU-ref vs GPU accuracy verification readback without stalling the frame.
    if (pending_verify_.active && audit_verify_rb_buf_ && audit_src0_rb_buf_) {
        if (force_wait && pending_verify_.gpu_tick != 0u &&
            !scheduler.IsFree(pending_verify_.gpu_tick)) {
            scheduler.Wait(pending_verify_.gpu_tick);
        }
        if (pending_verify_.gpu_tick == 0u || scheduler.IsFree(pending_verify_.gpu_tick)) {
            const u32 n = pending_verify_.sample_vtx_count;
            const u64 out_bytes = static_cast<u64>(n) * sizeof(GpuSkinnedVertex);
            audit_verify_rb_buf_->Invalidate(0u, out_bytes);
            audit_src0_rb_buf_->Invalidate(0u, pending_verify_.src0_bytes);
            if (pending_verify_.has_vb1 && audit_src1_rb_buf_) {
                audit_src1_rb_buf_->Invalidate(0u, pending_verify_.src1_bytes);
            }
            const auto* gpu_verts =
                reinterpret_cast<const GpuSkinnedVertex*>(audit_verify_rb_buf_->mapped_data.data());
            const u8* vb0_ptr = audit_src0_rb_buf_->mapped_data.data();
            const u8* vb1_ptr =
                (pending_verify_.has_vb1 && audit_src1_rb_buf_)
                    ? audit_src1_rb_buf_->mapped_data.data()
                    : nullptr;

            float max_pos_err = 0.0f;
            float max_nrm_err = 0.0f;
            float max_tan_err = 0.0f;
            u32 sign_mismatches = 0u;

            for (u32 i = 0u; i < n; ++i) {
                const GpuSkinnedVertex ref_v = SkinVertexReferenceCpu(
                    vb0_ptr, vb1_ptr, i, pending_verify_.task, pending_verify_.bones.data(),
                    static_cast<u32>(pending_verify_.bones.size()));

                float gp[3], gn[3], gt[4], rp[3], rn[3], rt[4];
                bool g_ht = false, r_ht = false;
                UnpackGpuSkinnedVertexCpu(gpu_verts[i], gp, gn, gt, g_ht);
                UnpackGpuSkinnedVertexCpu(ref_v, rp, rn, rt, r_ht);

                const float pe = std::sqrt((gp[0] - rp[0]) * (gp[0] - rp[0]) +
                                           (gp[1] - rp[1]) * (gp[1] - rp[1]) +
                                           (gp[2] - rp[2]) * (gp[2] - rp[2]));
                const float ne = std::sqrt((gn[0] - rn[0]) * (gn[0] - rn[0]) +
                                           (gn[1] - rn[1]) * (gn[1] - rn[1]) +
                                           (gn[2] - rn[2]) * (gn[2] - rn[2]));
                max_pos_err = std::max(max_pos_err, pe);
                max_nrm_err = std::max(max_nrm_err, ne);
                if (r_ht) {
                    const float te = std::sqrt((gt[0] - rt[0]) * (gt[0] - rt[0]) +
                                               (gt[1] - rt[1]) * (gt[1] - rt[1]) +
                                               (gt[2] - rt[2]) * (gt[2] - rt[2]));
                    max_tan_err = std::max(max_tan_err, te);
                    if (g_ht != r_ht || gt[3] != rt[3]) {
                        ++sign_mismatches;
                    }
                }
            }

            const u32 tflags = pending_verify_.task.attr_pack1 >> 16u;
            const bool pass = (max_pos_err < 1e-4f) && (max_nrm_err < 1e-4f) &&
                              (max_tan_err < 1e-4f) && (sign_mismatches == 0u);
            std::fprintf(
                stderr,
                "[VkGpuSkinning][audit-verify] verts=%u (streams=%u bone_idx=%s has_tan=%u "
                "bones=%u) | max_pos_err=%.6e max_nrm_err=%.6e max_tan_err=%.6e sign_err=%u -> "
                "%s\n",
                n, pending_verify_.has_vb1 ? 2u : 1u,
                (tflags & kGpuSkinFlagBoneIdxU16) ? "u16x4" : "u8x4",
                (tflags & kGpuSkinFlagHasTangent) ? 1u : 0u, pending_verify_.task.bone_count,
                max_pos_err, max_nrm_err, max_tan_err, sign_mismatches, pass ? "PASS" : "FAIL");

            if (pending_verify_.has_vb1) {
                audit_verify_2s_done_ = true;
            } else {
                audit_verify_1s_done_ = true;
            }
            pending_verify_ = PendingAuditVerify{};
        }
    }
}

bool VkGpuSkinningPass::ExecuteCompute(u64 snap_seq,
                                       VideoCore::DirectBuffers::Manager& direct_buffers,
                                       VideoCore::BufferCache& buffer_cache) {
    if (mode_ == GpuSkinningMode::Off) {
        return false;
    }

    auto opt_snap = g_skin_seq_ring.FetchBySeq(snap_seq);
    if (!opt_snap.has_value()) {
        ++stats_.seq_miss;
        PublishTelemetry();
        return false;
    }
    ++stats_.seq_ok;
    struct SnapRecyclerGuard {
        GpuSkinningCpuSnapshot& s;
        ~SnapRecyclerGuard() { RecycleGpuSkinningSnap(std::move(s)); }
    } snap_recycler{*opt_snap};
    const GpuSkinningCpuSnapshot& snap = *opt_snap;
    const u64 rt_pre_db_erase_gen = CombineRtMemoryEpoch(
        direct_buffers.EraseGeneration(), VideoCore::BufferCache::CurrentResidencyGeneration());

    // Audit any unexecuted non-empty shadow views from the previous frame before clearing.
    for (u32 vi = 0u; vi < static_cast<u32>(active_shadow_views_.size()); ++vi) {
        const auto& rv = active_shadow_views_[vi];
        if (!rv.executed && !rv.draws.empty()) {
            ++stats_.sh_drop_unexec_views;
            stats_.sh_drop_unexec_draws += rv.draws.size();
            if (unexec_drop_logged_ < 3u) {
                ++unexec_drop_logged_;
                std::fprintf(
                    stderr,
                    "[VkGpuSkinning][sh_drop_unexec] prev_seq=%llu view_idx=%u pass_id=%u "
                    "kind=%u cascade=%u draws=%zu\n",
                    static_cast<unsigned long long>(active_snap_seq_), vi, rv.desc.pass_id,
                    rv.desc.kind, rv.desc.cascade_idx, rv.draws.size());
            }
        }
    }

    // Audit any unexecuted non-empty Skinned G-Buffer draws from the previous frame before clearing.
    if (!active_gbuf_executed_ && !active_gbuf_draws_.empty()) {
        stats_.gb_drop_unexec += active_gbuf_draws_.size();
    }
    active_gbuf_snap_seq_ = 0u;
    active_gbuf_executed_ = false;
    active_gbuf_entities_.clear();
    active_gbuf_draws_.clear();

    // Audit any unexecuted non-empty 720p Skinned Velocity draws from the previous frame.
    if (!active_vel_executed_ && !active_vel_draws_.empty()) {
        stats_.vel_drop_unexec += active_vel_draws_.size();
    }
    active_vel_snap_seq_ = 0u;
    active_vel_executed_ = false;
    active_vel_draws_.clear();

    // Accumulate CPU-1 coverage & fallback telemetry even on empty frames.
    active_snap_seq_ = 0u;
    active_shadow_cutout_valid_ = false;
    active_shadow_views_.clear();
    stats_.total_submeshes += snap.total_skinned_submeshes;
    stats_.fb_xpbd_cloth += snap.fb_xpbd_cloth;
    stats_.fb_chrmake_morph += snap.fb_chrmake_morph;
    stats_.fb_unsupported_vfmt += snap.fb_unsupported_vfmt;
    stats_.fb_no_bone_palette += snap.fb_no_bone_palette;
    stats_.fb_over_budget += snap.fb_over_budget;
    stats_.single_stream_tasks += snap.single_stream_tasks;
    stats_.dual_stream_tasks += snap.dual_stream_tasks;
    stats_.u16_bone_idx_tasks += snap.u16_bone_idx_tasks;
    stats_.shadow_buf_hits += snap.shadow_buf_bone_hits;
    stats_.mat_array_fallbacks += snap.mat_array_bone_fallbacks;
    stats_.shadow_draws_recorded += snap.shadow_draws_recorded;
    stats_.shadow_skip_cpu1_submeshes += snap.shadow_submeshes_skipped_total;
    stats_.shadow_skip_cpu1_full_models += snap.shadow_models_skipped_full;
    stats_.gbuf_draws_recorded += snap.gbuf_draws_recorded;
    stats_.gbuf_skip_cpu1_submeshes += snap.gbuf_skip_cpu1_submeshes;
    stats_.gbuf_skip_cpu1_full_models += snap.gbuf_skip_cpu1_full_models;
    stats_.vel_draws_recorded += snap.vel_draws_recorded;
    stats_.vel_skip_cpu1_submeshes += snap.vel_skip_cpu1_submeshes;
    stats_.vel_skip_cpu1_full_models += snap.vel_skip_cpu1_full_models;
    stats_.sh_rej.unarmed += snap.shadow_rej.unarmed;
    stats_.sh_rej.notask += snap.shadow_rej.notask;
    stats_.sh_rej.layer24 += snap.shadow_rej.layer24;
    stats_.sh_rej.matflg += snap.shadow_rej.matflg;
    stats_.sh_rej.alpha += snap.shadow_rej.alpha;
    stats_.sh_rej.sub_noskin += snap.shadow_rej.sub_noskin;
    stats_.sh_rej.lod_miss += snap.shadow_rej.lod_miss;
    stats_.sh_rej.ib_unsup += snap.shadow_rej.ib_unsup;
    stats_.sh_rej.not_mixed += snap.shadow_rej.not_mixed;
    stats_.sh_rej.rigid_mdl += snap.shadow_rej.rigid_mdl;
    stats_.sh_rej.cut_spx += snap.shadow_rej.cut_spx;
    stats_.sh_rej.cut_uv += snap.shadow_rej.cut_uv;
    stats_.sh_rej.cut_ovr += snap.shadow_rej.cut_ovr;
    stats_.sh_rej.cut_pend += snap.shadow_rej.cut_pend;
    stats_.sh_rej.cut_nobindless += snap.shadow_rej.cut_nobindless;
    if (gbuf_mode_ != GpuSkinGbufMode::Off) {
        auto& ga = stats_.gbuf_audit;
        const auto& sa = snap.gbuf_audit;
        ga.gbuf_submeshes_total += sa.gbuf_submeshes_total;
        ga.eligible_opaque += sa.eligible_opaque;
        ga.eligible_cutout += sa.eligible_cutout;
        ga.rej_layer += sa.rej_layer;
        ga.rej_cloth += sa.rej_cloth;
        ga.rej_chrmake += sa.rej_chrmake;
        ga.rej_vfmt_uv += sa.rej_vfmt_uv;
        ga.rej_mat_unsup += sa.rej_mat_unsup;
        ga.rej_spx_unsup += sa.rej_spx_unsup;
        ga.rej_special_stencil += sa.rej_special_stencil;
        ga.rej_mod_override += sa.rej_mod_override;
        ga.rej_ib_unsup += sa.rej_ib_unsup;
        ga.rej_noskin_task += sa.rej_noskin_task;
        ga.obs_cm_spx += sa.obs_cm_spx;
        ga.obs_blood_nonzero += sa.obs_blood_nonzero;
        ga.obs_tex_ovr += sa.obs_tex_ovr;
        ga.obs_param_ovr += sa.obs_param_ovr;
        ga.obs_mod_listener += sa.obs_mod_listener;
        for (std::size_t si = 0u; si < ga.st_hist.size(); ++si) {
            ga.st_hist[si] += sa.st_hist[si];
        }
    }

    ++skin_frame_idx_;
    curr_bank_ = static_cast<u32>(skin_frame_idx_ & 1ULL);

    // Fix 3.2: Skip `gpu_skinning.comp` (`0.00 ms` GPU) when master Force Legacy A/B is active
    // and no in-flight MDI shadow/gbuf/vel draws remain in this snapshot (Audit mode always runs).
    {
        const bool master_force_legacy =
            BbSettings::Get().dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed);
        const bool snap_has_mdi_draws =
            !snap.shadow_draws.empty() || !snap.gbuf_draws.empty() || !snap.vel_draws.empty() ||
            (rt_capture_enabled_ && (!snap.rt_extra_draws.empty() || !snap.rt_cloth_draws.empty() ||
                                     !snap.rt_rigid_draws.empty()));
        if (ShouldSkipGpuSkinningCompute(mode_, master_force_legacy, IsGpuSkinGbufMdiActiveGlobal(),
                                         IsGpuSkinVelMdiActiveGlobal(), snap_has_mdi_draws)) {
            active_rt_skinned_.clear();
            active_rt_cloth_.clear();
            active_rt_cloth_vb_blob_.clear();
            active_rt_rigid_.clear();
            active_rt_direct_erase_gen_ = 0u;
            const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
            if (mode_ == GpuSkinningMode::Active || gbuf_mode_ != GpuSkinGbufMode::Off) {
                g_gpu_skin_gbuf_bindless_avail.store(has_bindless, std::memory_order_release);
            }
            if (has_bindless &&
                (gbuf_mode_ != GpuSkinGbufMode::Off || mode_ == GpuSkinningMode::Active)) {
                RetireStaleGbufMaterials(/*release_all=*/false);
            }
            if (slot_allocator_.ActiveSlotCount() > 0u) {
                slot_allocator_.Reset(pool_.max_vertices, pool_.retire_grace_frames);
            }
            prev_gbuf_cam_valid_ = false;
            prev_vel_cam_valid_ = false;
            ++stats_.empty_frames;
            PublishTelemetry();
            MaybeLogPeriodicStats(SteadyNowNs());
            return false;
        }
    }

    const bool has_rt_non_skin_draws =
        rt_capture_enabled_ && (!snap.rt_cloth_draws.empty() || !snap.rt_rigid_draws.empty() ||
                                !snap.rt_mat_candidates.empty());
    if ((snap.tasks.empty() || snap.bones.empty()) && !has_rt_non_skin_draws) {
        active_rt_skinned_.clear();
        active_rt_cloth_.clear();
        active_rt_cloth_vb_blob_.clear();
        active_rt_rigid_.clear();
        active_rt_direct_erase_gen_ = 0u;
        const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
        if (mode_ == GpuSkinningMode::Active || gbuf_mode_ != GpuSkinGbufMode::Off) {
            g_gpu_skin_gbuf_bindless_avail.store(has_bindless, std::memory_order_release);
        }
        if (gbuf_mode_ != GpuSkinGbufMode::Off) {
            stats_.gbuf_audit.rej_budget += snap.gbuf_candidates.size();
            active_gbuf_snap_seq_ = snap_seq;
            if (!snap.gbuf_draws.empty()) {
                stats_.gb_drop_vtx += snap.gbuf_draws.size();
            }
        }
        if (has_bindless && (gbuf_mode_ != GpuSkinGbufMode::Off || mode_ == GpuSkinningMode::Active)) {
            RetireStaleGbufMaterials(/*release_all=*/false);
        }
        if (!snap.shadow_views.empty()) {
            active_shadow_views_.resize(snap.shadow_views.size());
            for (std::size_t v = 0u; v < snap.shadow_views.size(); ++v) {
                active_shadow_views_[v].desc = snap.shadow_views[v];
                active_shadow_views_[v].draws.clear();
                active_shadow_views_[v].executed = false;
            }
            active_snap_seq_ = snap_seq;
        }
        if (!snap.shadow_draws.empty()) {
            stats_.sh_drop_vtx += snap.shadow_draws.size();
        }
        ++stats_.empty_frames;
        slot_allocator_.RetireStale(skin_frame_idx_);
        PublishTelemetry();
        MaybeLogPeriodicStats(SteadyNowNs());
        return false;
    }

    if (!EnsureGpuResources()) {
        if (!snap.shadow_draws.empty()) {
            stats_.sh_drop_vtx += snap.shadow_draws.size();
        }
        if (!snap.gbuf_draws.empty()) {
            stats_.gb_drop_vtx += snap.gbuf_draws.size();
        }
        return false;
    }

    if (direct_buffers.HasPendingWritebacks()) {
        direct_buffers.FlushPendingWritebacks();
    }

    struct ResolvedSrcVb {
        vk::Buffer handle{VK_NULL_HANDLE};
        u64 offset{0u};
        u64 bda{0u};
        bool is_transient_stream{false};
    };
    struct GuestVbCacheEntry {
        u64 va{0u};
        u32 bytes{0u};
        ResolvedSrcVb res{};
    };
    // Per-frame L1 direct-mapped VB cache (B3-2): avoids repeated DirectBuffers / BufferCache
    // probes when multiple submeshes of the same character share a guest VB allocation.
    std::array<GuestVbCacheEntry, 256u> vb_cache{};
    auto resolve_guest_vb = [&](u64 va, u32 bytes) -> ResolvedSrcVb {
        ResolvedSrcVb out{};
        if (va == 0ULL || bytes == 0u) {
            return out;
        }
        const u32 slot = static_cast<u32>(((va >> 6u) ^ (va >> 18u)) & 255u);
        GuestVbCacheEntry& ce = vb_cache[slot];
        if (ce.va == va && ce.bytes == bytes) {
            return ce.res;
        }
        VideoCore::DirectBuffers::StaticDeviceBufInfo info{};
        if (direct_buffers.TryResolveStaticDeviceBuffer(va, bytes, info) ==
                VideoCore::DirectBuffers::StaticDeviceBufResult::Resolved &&
            info.handle && info.device_address != 0u) {
            out.handle = info.handle;
            out.offset = info.offset;
            out.bda = static_cast<u64>(info.device_address);
            out.is_transient_stream = false;
            ce.va = va;
            ce.bytes = bytes;
            ce.res = out;
            return out;
        }
        auto [buf, offset] = buffer_cache.ObtainBuffer(va, bytes, /*is_written=*/false);
        if (buf && buf->Handle() && buf->buffer.bda_addr != 0u) {
            out.handle = buf->Handle();
            out.offset = offset;
            out.bda = static_cast<u64>(buf->buffer.bda_addr) + offset;
            out.is_transient_stream = (buf == &buffer_cache.GetStreamBuffer());
        }
        ce.va = va;
        ce.bytes = bytes;
        ce.res = out;
        return out;
    };

    struct ResolvedGuestIb {
        vk::Buffer handle{VK_NULL_HANDLE};
        u64 offset{0u};
        u64 bda{0u};
        bool is_transient_stream{false};
        bool full_coverage{false};
    };
    struct GuestIbCacheEntry {
        u64 va{0u};
        u32 bytes{0u};
        ResolvedGuestIb res{};
    };
    // Per-frame L1 direct-mapped IB cache (B3-3): collapses ~659 repeated `resolve_guest_ib`
    // lookups across GBuf/Vel/Shadow MDI down to ~35–50 unique guest IB resolutions per frame.
    std::array<GuestIbCacheEntry, 256u> ib_cache{};

    // Dedicated index-buffer resolver: `vkCmdBindIndexBuffer` only needs `(VkBuffer, offset)` and
    // NEVER requires `bda_addr != 0` (also handles DirectBuffers `stream_override_buf` / dynamic
    // entries via `TryResolveReadClamped` and non-BDA external host buffers via `ObtainBuffer`).
    auto resolve_guest_ib = [&](u64 va, u32 bytes) -> ResolvedGuestIb {
        ResolvedGuestIb out{};
        if (va == 0ULL || bytes == 0u) {
            return out;
        }
        const u32 slot = static_cast<u32>(((va >> 6u) ^ (va >> 18u)) & 255u);
        GuestIbCacheEntry& ce = ib_cache[slot];
        if (ce.va == va && ce.bytes == bytes) {
            return ce.res;
        }
        const VideoCore::Buffer* const stream_buf_ptr = &buffer_cache.GetStreamBuffer();
        u64 clamped = bytes;
        const auto [dbuf, doff] = direct_buffers.TryResolveReadClamped(va, clamped, nullptr);
        const bool direct_is_stream = (dbuf == stream_buf_ptr);
        const u64 direct_h =
            (dbuf && dbuf->Handle())
                ? static_cast<u64>(reinterpret_cast<std::uintptr_t>(
                      static_cast<VkBuffer>(dbuf->Handle())))
                : 0u;
        const u64 direct_bda =
            (dbuf && dbuf->buffer.bda_addr != 0u) ? (static_cast<u64>(dbuf->buffer.bda_addr) + doff)
                                                  : 0ULL;
        u64 cache_h = 0u;
        u64 cache_off = 0u;
        u64 cache_bda = 0u;
        bool cache_is_stream = false;
        if (direct_h == 0u || clamped < bytes) {
            const auto [cbuf, coff] = buffer_cache.ObtainBuffer(va, bytes, /*is_written=*/false);
            if (cbuf && cbuf->Handle()) {
                cache_h = static_cast<u64>(
                    reinterpret_cast<std::uintptr_t>(static_cast<VkBuffer>(cbuf->Handle())));
                cache_off = coff;
                cache_is_stream = (cbuf == stream_buf_ptr);
                if (cbuf->buffer.bda_addr != 0u) {
                    cache_bda = static_cast<u64>(cbuf->buffer.bda_addr) + coff;
                }
            }
        }
        const GpuSkinResolvedIbHandle sel =
            SelectGpuSkinIndexBuffer(direct_h, doff, clamped, bytes, cache_h, cache_off);
        if (sel.handle != 0u) {
            const bool use_direct = (sel.handle == direct_h && direct_bda != 0ULL);
            out.handle = vk::Buffer{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(sel.handle))};
            out.offset = sel.offset;
            out.bda = use_direct ? direct_bda : cache_bda;
            out.is_transient_stream = use_direct ? direct_is_stream : cache_is_stream;
            out.full_coverage = use_direct ? (clamped >= bytes) : (cache_h != 0u);
        }
        ce.va = va;
        ce.bytes = bytes;
        ce.res = out;
        return out;
    };

    // B3-2 Active-reference task pruning: in Active mode, only skin submeshes actually consumed
    // by at least one live Shadow / G-Buffer / Velocity MDI draw this frame (Audit mode skins all).
    std::vector<u8> task_referenced(snap.tasks.size(), 0u);
    const bool audit_any =
        (mode_ == GpuSkinningMode::Audit) || (gbuf_mode_ == GpuSkinGbufMode::Audit);
    if (audit_any) {
        std::fill(task_referenced.begin(), task_referenced.end(), 1u);
    } else {
        for (const GpuSkinShadowCpuDraw& sd : snap.shadow_draws) {
            if (sd.task_idx < task_referenced.size()) {
                task_referenced[sd.task_idx] = 1u;
            }
        }
        if (gbuf_mode_ == GpuSkinGbufMode::Active) {
            for (const GpuSkinGbufCpuDraw& gd : snap.gbuf_draws) {
                if (gd.task_idx < task_referenced.size()) {
                    task_referenced[gd.task_idx] = 1u;
                }
            }
        }
        if (vel_env_enabled_) {
            for (const GpuSkinVelCpuDraw& vd : snap.vel_draws) {
                if (vd.task_idx < task_referenced.size()) {
                    task_referenced[vd.task_idx] = 1u;
                }
            }
        }
        if (rt_capture_enabled_) {
            for (const GpuSkinRtExtraCpuDraw& rd : snap.rt_extra_draws) {
                if (rd.task_idx < task_referenced.size()) {
                    task_referenced[rd.task_idx] = 1u;
                }
            }
        }
    }

    // Resolve guest VB BDAs and acquire deterministic curr/prev vertex slots.
    std::vector<GpuSkinDispatchTask> gpu_tasks;
    gpu_tasks.reserve(std::min<std::size_t>(snap.tasks.size(), pool_.max_tasks));
    std::vector<u32> wg_map;
    wg_map.reserve(std::min<std::size_t>(
        pool_.MaxWgMapEntries(),
        snap.tasks.size() + (snap.total_verts_planned / kGpuSkinningWorkgroupSize) + 16u));
    std::vector<u32> task_vtx_offsets(snap.tasks.size(), 0xFFFFFFFFu);
    std::vector<u32> task_slot_ids(snap.tasks.size(), 0xFFFFFFFFu);
    std::vector<u8> task_prev_valid(snap.tasks.size(), 0u);
    std::vector<u32> task_stationary_frames(snap.tasks.size(), 0u);
    std::vector<u64> task_vb0_bda(snap.tasks.size(), 0u);
    std::vector<u64> task_vb1_bda(snap.tasks.size(), 0u);
    std::vector<u64> task_rt_vb0_bda(snap.tasks.size(), 0u);
    std::vector<u64> task_rt_vb1_bda(snap.tasks.size(), 0u);

    u32 total_verts = 0u;
    u32 frame_prev_valid = 0u;
    u32 frame_stationary_skipped = 0u;
    u32 frame_unresolved_vb = 0u;
    u32 frame_over_budget = 0u;

    s32 verify_gpu_task_idx = -1;
    ResolvedSrcVb verify_src0{};
    ResolvedSrcVb verify_src1{};
    const bool want_verify_1s = !audit_verify_1s_done_;
    const bool want_verify_2s = !audit_verify_2s_done_;
    const bool want_verify_this_frame =
        (mode_ == GpuSkinningMode::Audit) && (want_verify_1s || want_verify_2s) &&
        !pending_verify_.active && audit_verify_rb_buf_ != nullptr && audit_src0_rb_buf_ != nullptr;

    const u32 max_wg_entries = pool_.MaxWgMapEntries();

    for (u32 i = 0u; !snap.bones.empty() && i < static_cast<u32>(snap.tasks.size()); ++i) {
        if (task_referenced[i] == 0u) {
            // Unreferenced this frame (e.g., offscreen/non-MDI or 1-frame Bindless warmup).
            // Deliberately skip `Acquire()` so `prev_valid` accurately resets when re-entering.
            continue;
        }
        const GpuSkinningCpuTask& ct = snap.tasks[i];
        const ResolvedSrcVb r0 = resolve_guest_vb(ct.src_vb0_va, ct.src_vb0_bytes);
        if (r0.bda == 0ULL) {
            ++frame_unresolved_vb;
            continue;
        }
        ResolvedSrcVb r1{};
        if (ct.src_vb1_va != 0ULL) {
            r1 = resolve_guest_vb(ct.src_vb1_va, ct.src_vb1_bytes);
            if (r1.bda == 0ULL) {
                ++frame_unresolved_vb;
                continue;
            }
        }

        const u64 state_hash = ComputeGpuSkinStateHash(
            ct.bone_palette_hash, r0.bda, r1.bda, ct.strides_packed, ct.attr_pack0, ct.attr_pack1,
            ct.bone_count);
        const auto acq = slot_allocator_.Acquire(ct.key, skin_frame_idx_, state_hash);
        if (!acq.ok) {
            ++frame_over_budget;
            continue;
        }
        if (acq.prev_valid) {
            ++frame_prev_valid;
        }

        task_vtx_offsets[i] = acq.vtx_offset;
        task_slot_ids[i] = acq.slot_id;
        task_prev_valid[i] = acq.prev_valid ? 1u : 0u;
        task_stationary_frames[i] = acq.stationary_frames;
        task_vb0_bda[i] = r0.bda;
        task_vb1_bda[i] = r1.bda;
        task_rt_vb0_bda[i] = r0.is_transient_stream ? 0ULL : r0.bda;
        task_rt_vb1_bda[i] = r1.is_transient_stream ? 0ULL : r1.bda;

        // B3-2 Double-Bank Stationary Compute Skip: once a submesh has had bit-identical bones &
        // source VBs for >= 2 consecutive frames, BOTH `vb_pool_[0]` and `vb_pool_[1]` already
        // hold identical exact skinned vertices at `acq.vtx_offset` — skip re-skinning completely!
        if (!audit_any && acq.prev_valid && acq.stationary_frames >= 2u) {
            ++frame_stationary_skipped;
            continue;
        }

        const u32 task_wgs =
            (ct.key.vertex_count + kGpuSkinningWorkgroupSize - 1u) / kGpuSkinningWorkgroupSize;
        if (gpu_tasks.size() >= pool_.max_tasks || wg_map.size() + task_wgs > max_wg_entries) {
            task_vtx_offsets[i] = 0xFFFFFFFFu;
            ++frame_over_budget;
            continue;
        }

        const u32 gpu_task_idx = static_cast<u32>(gpu_tasks.size());
        GpuSkinDispatchTask dt{};
        dt.src_vb0_bda = r0.bda;
        dt.src_vb1_bda = r1.bda;
        dt.first_global_vtx = total_verts;
        dt.vertex_count = ct.key.vertex_count;
        dt.dst_curr_vtx_off = acq.vtx_offset;
        dt.bone_base_idx = ct.bone_base_idx;
        dt.bone_count = ct.bone_count;
        dt.strides_packed = ct.strides_packed;
        dt.attr_pack0 = ct.attr_pack0;
        dt.attr_pack1 = ct.attr_pack1;
        dt.slot_id = acq.slot_id;
        dt.entity_hash_lo = ct.entity_hash_lo;

        if (want_verify_this_frame && verify_gpu_task_idx < 0) {
            const bool task_is_2s = (r1.handle && r1.bda != 0ULL && (dt.strides_packed >> 16u) > 0u);
            if ((!task_is_2s && want_verify_1s) || (task_is_2s && want_verify_2s)) {
                verify_gpu_task_idx = static_cast<s32>(gpu_task_idx);
                verify_src0 = r0;
                verify_src1 = r1;
            }
        }
        gpu_tasks.push_back(dt);
        for (u32 c = 0u; c < task_wgs; ++c) {
            wg_map.push_back(PackGpuSkinWgMap(gpu_task_idx, c));
        }
        total_verts += ct.key.vertex_count;
    }

    // Retire unseen character/part slots after grace period (0 VRAM leaks on warp/despawn).
    slot_allocator_.RetireStale(skin_frame_idx_);

    // Step 3.2B-1/2 + Step 3.2C: Unified Bindless material warmup (shared across Skinned G-Buffer
    // and Skinned Cutout Shadows), audit metrics, and Active Skinned G-Buffer MDI draw prep.
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    if (mode_ == GpuSkinningMode::Active || gbuf_mode_ != GpuSkinGbufMode::Off) {
        g_gpu_skin_gbuf_bindless_avail.store(has_bindless, std::memory_order_release);
    }
    bool any_new_bindless_mat = false;

    if (gbuf_mode_ != GpuSkinGbufMode::Off) {
        if (!snap.gbuf_candidates.empty() && first_gbuf_seen_frame_ == 0u) {
            first_gbuf_seen_frame_ = skin_frame_idx_;
        }
        for (const GpuSkinGbufCpuCandidate& cand : snap.gbuf_candidates) {
            const bool valid_task_idx = (cand.task_idx < task_vtx_offsets.size());
            const bool was_referenced =
                valid_task_idx && (task_referenced[cand.task_idx] != 0u);
            if (!valid_task_idx || (was_referenced && task_vtx_offsets[cand.task_idx] == 0xFFFFFFFFu)) {
                ++stats_.gbuf_audit.rej_budget;
                continue;
            }
            if (was_referenced && task_prev_valid[cand.task_idx] != 0u) {
                ++stats_.gbuf_audit.prev_valid_eligible;
            }
            stats_.gbuf_total_indices += cand.index_count;

            if (!has_bindless) {
                continue;
            }
            // Always warm up Bindless materials on first-seen frames even if compute skinning was
            // pruned for this candidate while waiting for material readiness!
            WarmupBindlessMaterial(cand, /*is_gbuf_audit=*/true, any_new_bindless_mat);
        }

        // Step 3.2B-2: Resolve Active Skinned G-Buffer draws + sort by `(bucket, cull_none,
        // stencil_ref, ib_handle, ib_offset, is_u32)` for minimal state changes in ExecuteGbufMdi.
        active_gbuf_snap_seq_ = snap_seq;
        if (gbuf_mode_ == GpuSkinGbufMode::Active && has_bindless && !snap.gbuf_draws.empty()) {
            active_gbuf_entities_ = snap.gbuf_entities;
            active_gbuf_draws_.reserve(snap.gbuf_draws.size());
            for (const GpuSkinGbufCpuDraw& gd : snap.gbuf_draws) {
                if (gd.task_idx >= task_vtx_offsets.size() ||
                    gd.entity_idx >= active_gbuf_entities_.size()) {
                    ++stats_.gb_drop_vtx;
                    continue;
                }
                const u32 vtx_off = task_vtx_offsets[gd.task_idx];
                const u64 vb0_bda = task_vb0_bda[gd.task_idx];
                if (vtx_off == 0xFFFFFFFFu || vb0_bda == 0ULL) {
                    ++stats_.gb_drop_vtx;
                    continue;
                }
                const ResolvedGuestIb rib = resolve_guest_ib(gd.ib_va, gd.ib_bytes);
                if (!rib.handle) {
                    ++stats_.gb_drop_ib;
                    continue;
                }
                u32 mat_id = kBindlessDefaultMaterialSlot;
                if (auto mit = gbuf_mat_cache_.find(gd.mat_key_hash); mit != gbuf_mat_cache_.end()) {
                    mit->second.last_used_frame = skin_frame_idx_;
                    if (mit->second.retired_unlisted_frame != 0ULL) {
                        mit->second.retired_unlisted_frame = 0ULL;
                        SetGbufMatReadyGlobal(gd.mat_key_hash, true);
                    }
                    mat_id = mit->second.bindless_mat_id;
                }
                const GpuSkinEntityKey& ekey = snap.tasks[gd.task_idx].key;
                ResolvedGbufDraw rd{};
                rd.ib_handle = rib.handle;
                rd.ib_offset = rib.offset;
                rd.is_u32 = gd.is_u32;
                rd.bucket = gd.bucket;
                rd.cull_none = gd.cull_none;
                rd.stencil_ref = gd.stencil_ref;
                rd.paint_slot_idx = gd.paint_slot_idx;
                rd.bisect_skip = 0u;
                rd.bisect_key = MakeGpuSkinGbufBisectKey(
                    ekey.model_ins_ptr, gd.mat_key_hash, ekey.mesh_idx, gd.first_index,
                    gd.index_count, gd.bucket, gd.cull_none, gd.stencil_ref);

                GpuSkinGbufDrawDesc& dd = rd.gpu_desc;
                dd.src_vb0_bda = vb0_bda;
                dd.src_vb1_bda = task_vb1_bda[gd.task_idx];
                dd.skinned_vtx_off = vtx_off;
                dd.entity_cb_idx = gd.entity_idx;
                dd.bindless_mat_id = mat_id;
                dd.vfmt_meta = gd.vfmt_meta;
                dd.draw_flags =
                    (task_prev_valid[gd.task_idx] ? 1u : 0u) |
                    (gd.cull_none ? 2u : 0u) |
                    ((gd.bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl)) ? 4u : 0u) |
                    ((std::fabs(gd.blood_amount) > 1e-5f) ? 8u : 0u) |
                    (gd.two_sided_trans ? 16u : 0u) |
                    (static_cast<u32>(gd.stencil_ref) << 8u);
                dd.index_count = gd.index_count;
                dd.first_index = gd.first_index;
                dd.base_vertex = 0;
                dd.vb_strides_packed = gd.strides_packed;
                dd.env_cube_pair = 0u;
                dd.paint_tex_pair = (1u << 16u); // slot 0 = alb no-op, slot 1 = spec no-op
                dd.blood_amount = gd.blood_amount;
                active_gbuf_draws_.push_back(rd);
            }
            if (active_gbuf_draws_.size() > 1u) {
                std::sort(active_gbuf_draws_.begin(), active_gbuf_draws_.end(),
                          [](const ResolvedGbufDraw& a, const ResolvedGbufDraw& b) noexcept {
                              const GpuSkinGbufSortKey ka{
                                  .bucket = a.bucket,
                                  .cull_none = a.cull_none,
                                  .stencil_ref = a.stencil_ref,
                                  .is_u32 = a.is_u32,
                                  .ib_handle_raw = static_cast<u64>(
                                      reinterpret_cast<std::uintptr_t>(
                                          static_cast<VkBuffer>(a.ib_handle))),
                                  .ib_offset = a.ib_offset,
                              };
                              const GpuSkinGbufSortKey kb{
                                  .bucket = b.bucket,
                                  .cull_none = b.cull_none,
                                  .stencil_ref = b.stencil_ref,
                                  .is_u32 = b.is_u32,
                                  .ib_handle_raw = static_cast<u64>(
                                      reinterpret_cast<std::uintptr_t>(
                                          static_cast<VkBuffer>(b.ib_handle))),
                                  .ib_offset = b.ib_offset,
                              };
                              return GpuSkinGbufSortLess(ka, kb);
                          });
            }
        }
    }

    // Step 3.2C: Warm up any off-camera / shadow-only cutout materials even if `BB_GPU_SKIN_GBUF=0`.
    if (mode_ == GpuSkinningMode::Active && has_bindless && !snap.shadow_mat_candidates.empty()) {
        for (const GpuSkinGbufCpuCandidate& cand : snap.shadow_mat_candidates) {
            WarmupBindlessMaterial(cand, /*is_gbuf_audit=*/false, any_new_bindless_mat);
        }
    }

    // Step 3.2D: Resolve 720p Skinned Velocity MDI draws (`Pass 0x2e` / `subPass=0x2f`) strictly
    // independently of `BB_GPU_SKIN_GBUF` and sorted by `(cull_none, ib_handle, ib_offset, is_u32)`.
    // B3-1: Stationary Object-Velocity Culling parity with Legacy `ObjectVelocityCuller`
    // (`vk_obj_vel_cull.h`): when finalized world-space bone matrices are bit-identical across
    // consecutive frames (`stationary_frames >= 1`) and silhouette/radial blur is inactive,
    // `velWrap` stays at cleared `Alpha = 0.0` so Yebis 2 reconstructs exact camera velocity
    // from downsampled G-Buffer depth (`0.000 ms` GPU for stationary corpses/idle NPCs!).
    active_vel_snap_seq_ = snap_seq;
    if (mode_ == GpuSkinningMode::Active && vel_env_enabled_ && !snap.vel_draws.empty()) {
        const bool cull_stationary_vel =
            ObjectVelocityCuller::Enabled() && !ObjectVelocityCuller::IsSilhouetteMaskActive();
        active_vel_draws_.reserve(snap.vel_draws.size());
        for (const GpuSkinVelCpuDraw& vd : snap.vel_draws) {
            if (vd.task_idx >= task_vtx_offsets.size()) {
                ++stats_.vel_drop_vtx;
                continue;
            }
            const u32 vtx_off = task_vtx_offsets[vd.task_idx];
            if (vtx_off == 0xFFFFFFFFu) {
                ++stats_.vel_drop_vtx;
                continue;
            }
            if (cull_stationary_vel && task_stationary_frames[vd.task_idx] >= 1u) {
                continue;
            }
            const ResolvedGuestIb rib = resolve_guest_ib(vd.ib_va, vd.ib_bytes);
            if (!rib.handle) {
                ++stats_.vel_drop_ib;
                continue;
            }
            ResolvedVelDraw rd{};
            rd.ib_handle = rib.handle;
            rd.ib_offset = rib.offset;
            rd.first_index = vd.first_index;
            rd.index_count = vd.index_count;
            rd.is_u32 = vd.is_u32;
            rd.cull_none = vd.cull_none;
            rd.gpu_desc.skinned_vtx_off = vtx_off;
            rd.gpu_desc.draw_flags = task_prev_valid[vd.task_idx] ? 1u : 0u;
            active_vel_draws_.push_back(rd);
        }
        if (active_vel_draws_.size() > 1u) {
            std::sort(active_vel_draws_.begin(), active_vel_draws_.end(),
                      [](const ResolvedVelDraw& a, const ResolvedVelDraw& b) noexcept {
                          const GpuSkinVelSortKey ka{
                              .cull_none = a.cull_none,
                              .is_u32 = a.is_u32,
                              .ib_handle_raw = static_cast<u64>(
                                  reinterpret_cast<std::uintptr_t>(
                                      static_cast<VkBuffer>(a.ib_handle))),
                              .ib_offset = a.ib_offset,
                          };
                          const GpuSkinVelSortKey kb{
                              .cull_none = b.cull_none,
                              .is_u32 = b.is_u32,
                              .ib_handle_raw = static_cast<u64>(
                                  reinterpret_cast<std::uintptr_t>(
                                      static_cast<VkBuffer>(b.ib_handle))),
                              .ib_offset = b.ib_offset,
                          };
                          return GpuSkinVelSortLess(ka, kb);
                      });
        }
    }

    // Stage 2B RT: Warm up Layer-0 Bindless materials for RT-only draws (Hunter SSS skin/face/hands,
    // Hair cutout, ClothXPBD, animated/multi-bone `<Obj>`) WITHOUT marking G-Buffer MDI ready!
    if (rt_capture_enabled_ && has_bindless && !snap.rt_mat_candidates.empty()) {
        for (const GpuSkinGbufCpuCandidate& cand : snap.rt_mat_candidates) {
            WarmupBindlessMaterial(cand, /*is_gbuf_audit=*/false, any_new_bindless_mat,
                                   /*register_gbuf_ready=*/false);
        }
    }

    // Stage 2 / 2B RT: Export deduplicated per-frame Dynamic Skinned, ClothXPBD, and Rigid `<Obj>`
    // BLAS draw inputs ONLY when HW RT capture is active (strictly 0.000 ms / 0 allocs when RT Off).
    active_rt_skinned_.clear();
    active_rt_cloth_.clear();
    active_rt_cloth_vb_blob_.clear();
    active_rt_rigid_.clear();
    active_rt_direct_erase_gen_ = 0u;
    if (rt_capture_enabled_) {
        auto lookup_rt_mat = [&](u64 mat_key_hash, u8& out_is_emissive) noexcept -> u32 {
            out_is_emissive = 0u;
            if (mat_key_hash == 0ULL) {
                return 0u;
            }
            if (auto mit = gbuf_mat_cache_.find(mat_key_hash); mit != gbuf_mat_cache_.end()) {
                mit->second.last_used_frame = skin_frame_idx_;
                out_is_emissive = mit->second.is_emissive;
                return mit->second.bindless_mat_id;
            }
            return 0u;
        };

        std::unordered_set<u64> seen_rt_keys;
        seen_rt_keys.reserve(snap.gbuf_draws.size() + snap.rt_extra_draws.size() +
                             snap.vel_draws.size() + 32u);
        auto make_rt_key = [](u32 slot_id, u64 ib_bda, u32 first_index, u32 index_count) noexcept {
            u64 h = static_cast<u64>(slot_id) * 0x9e3779b97f4a7c15ULL;
            h ^= ib_bda * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(first_index) << 32u) | static_cast<u64>(index_count);
            h ^= h >> 30u;
            h *= 0x94d049bb133111ebULL;
            return h ^ (h >> 27u);
        };
        auto emit_rt = [&](u32 task_idx, u64 ib_va, u32 ib_bytes, u32 first_index, u32 index_count,
                           u8 is_u32, u8 is_cutout, u8 cull_none, u32 mat_id, u8 is_emissive,
                           u32 vfmt_meta, u32 strides_packed, u8 is_dynamic_prop) {
            if (task_idx >= task_vtx_offsets.size() || index_count < 3u) {
                return;
            }
            const u32 vtx_off = task_vtx_offsets[task_idx];
            const u32 slot_id = task_slot_ids[task_idx];
            const u32 vtx_cnt = snap.tasks[task_idx].key.vertex_count;
            if (vtx_off == 0xFFFFFFFFu || slot_id == 0xFFFFFFFFu || vtx_cnt < 3u) {
                return;
            }
            const ResolvedGuestIb rib = resolve_guest_ib(ib_va, ib_bytes);
            if (!rib.handle || rib.bda == 0ULL || rib.is_transient_stream || !rib.full_coverage) {
                return;
            }
            const u64 k = make_rt_key(slot_id, rib.bda, first_index, index_count);
            if (!seen_rt_keys.insert(k).second) {
                return;
            }
            RtSkinnedMeshDraw d{};
            d.slot_id = slot_id;
            d.vtx_off = vtx_off;
            d.vertex_count = vtx_cnt;
            d.ib_bda = rib.bda;
            d.first_index = first_index;
            d.index_count = index_count;
            d.src_vb0_bda = task_rt_vb0_bda[task_idx];
            d.src_vb1_bda = task_rt_vb1_bda[task_idx];
            d.vfmt_meta = vfmt_meta;
            d.strides_packed = strides_packed;
            d.bindless_mat_id = mat_id;
            d.is_u32 = is_u32;
            d.is_cutout = is_cutout;
            d.cull_none = cull_none;
            d.is_dynamic_prop = is_dynamic_prop;
            d.is_player =
                BbGuestHooks::IsLocalPlayerModelIns(snap.tasks[task_idx].key.model_ins_ptr)
                    ? 1u
                    : 0u;
            d.is_emissive = is_emissive;
            active_rt_skinned_.push_back(d);
        };

        // 1. G-Buffer MDI skinned draws (full Bindless material + cutout + UV0).
        for (const GpuSkinGbufCpuDraw& gd : snap.gbuf_draws) {
            u8 is_em = 0u;
            const u32 mid = lookup_rt_mat(gd.mat_key_hash, is_em);
            emit_rt(gd.task_idx, gd.ib_va, gd.ib_bytes, gd.first_index, gd.index_count, gd.is_u32,
                    static_cast<u8>(gd.bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl) ? 1u
                                                                                                : 0u),
                    gd.cull_none, mid, is_em, gd.vfmt_meta, gd.strides_packed, 0u);
        }
        // 2. Stage 2B RT extra draws (Main Scene first, then 360-degree Shadow): SSS skin/face,
        //    Hair cutout, `_Df` armor, seated Lady Maria, crucified beast, multi-bone rigid `<Obj>`.
        for (u8 pass_want = 1u; pass_want <= 2u; ++pass_want) {
            const u8 want_main = (pass_want == 1u) ? 1u : 0u;
            for (const GpuSkinRtExtraCpuDraw& ed : snap.rt_extra_draws) {
                if (ed.from_main != want_main) continue;
                u8 is_em = 0u;
                const u32 mid = lookup_rt_mat(ed.mat_key_hash, is_em);
                emit_rt(ed.task_idx, ed.ib_va, ed.ib_bytes, ed.first_index, ed.index_count,
                        ed.is_u32, ed.is_cutout, ed.cull_none, mid, is_em, ed.vfmt_meta,
                        ed.strides_packed, ed.is_dynamic_prop);
            }
        }
        // 3. Fallback coverage from vel_draws & shadow_draws if anything remained uncaptured.
        for (const GpuSkinVelCpuDraw& vd : snap.vel_draws) {
            const u32 ti = vd.task_idx;
            const u32 vfmt = (ti < snap.tasks.size()) ? snap.tasks[ti].gbuf_vfmt_meta : 0u;
            const u32 str = (ti < snap.tasks.size()) ? snap.tasks[ti].strides_packed : 0u;
            emit_rt(ti, vd.ib_va, vd.ib_bytes, vd.first_index, vd.index_count, vd.is_u32, 0u,
                    vd.cull_none, 0u, 0u, vfmt, str, 0u);
        }
        for (const GpuSkinShadowCpuDraw& sd : snap.shadow_draws) {
            u8 is_em = 0u;
            const u32 mat_id = (sd.is_cutout != 0u) ? lookup_rt_mat(sd.mat_key_hash, is_em) : 0u;
            emit_rt(sd.task_idx, sd.ib_va, sd.ib_bytes, sd.first_index, sd.index_count, sd.is_u32,
                    sd.is_cutout, sd.cull_none, mat_id, is_em, sd.vfmt_meta, sd.strides_packed, 0u);
        }

        // 4. Class C: `ClothXPBD` live override VB draws (Main Scene first, deduplicated).
        if (!snap.rt_cloth_draws.empty()) {
            active_rt_cloth_vb_blob_.assign(snap.rt_cloth_vb_blob.begin(),
                                            snap.rt_cloth_vb_blob.end());
            std::unordered_set<u64> seen_cloth;
            seen_cloth.reserve(snap.rt_cloth_draws.size() + 8u);
            active_rt_cloth_.reserve(snap.rt_cloth_draws.size());
            for (u8 pass_want = 1u; pass_want <= 2u; ++pass_want) {
                const u8 want_main = (pass_want == 1u) ? 1u : 0u;
                for (const GpuSkinRtClothCpuDraw& cd : snap.rt_cloth_draws) {
                    if (cd.from_main != want_main || cd.index_count < 3u || cd.vertex_count < 3u) {
                        continue;
                    }
                    const bool has_live_blob =
                        (cd.cloth_blob_offset != 0xFFFFFFFFu) &&
                        (static_cast<u64>(cd.cloth_blob_offset) +
                             static_cast<u64>(cd.cloth_vb_bytes) <=
                         active_rt_cloth_vb_blob_.size());
                    const ResolvedSrcVb cvb =
                        has_live_blob ? ResolvedSrcVb{}
                                      : resolve_guest_vb(cd.cloth_vb_va, cd.cloth_vb_bytes);
                    const ResolvedGuestIb rib = resolve_guest_ib(cd.ib_va, cd.ib_bytes);
                    if ((!has_live_blob && (cvb.bda == 0ULL || cvb.is_transient_stream)) ||
                        !rib.handle || rib.bda == 0ULL || rib.is_transient_stream ||
                        !rib.full_coverage) {
                        continue;
                    }
                    u64 ck = cd.entity_sub_key ^ (rib.bda * 0xbf58476d1ce4e5b9ULL);
                    ck ^= (static_cast<u64>(cd.first_index) << 32u) | cd.index_count;
                    if (!seen_cloth.insert(ck).second) {
                        continue;
                    }
                    const ResolvedSrcVb uvb =
                        (cd.has_uv != 0u) ? resolve_guest_vb(cd.uv_src_va, cd.uv_src_bytes)
                                          : ResolvedSrcVb{};
                    const u64 safe_uv_bda = uvb.is_transient_stream ? 0ULL : uvb.bda;
                    RtClothMeshDraw out{};
                    out.entity_sub_key = cd.entity_sub_key;
                    out.cloth_vb_bda = cvb.bda;
                    out.cloth_blob_offset = has_live_blob ? cd.cloth_blob_offset : 0xFFFFFFFFu;
                    out.cloth_vb_bytes = cd.cloth_vb_bytes;
                    out.uv_src_bda = safe_uv_bda;
                    out.ib_bda = rib.bda;
                    out.first_index = cd.first_index;
                    out.index_count = cd.index_count;
                    out.vertex_count = cd.vertex_count;
                    u8 cloth_is_em = 0u;
                    out.bindless_mat_id = lookup_rt_mat(cd.mat_key_hash, cloth_is_em);
                    out.is_emissive = cloth_is_em;
                    out.vb0_stride = cd.vb0_stride;
                    out.uv_stride = cd.uv_stride;
                    out.pos_off = cd.pos_off;
                    out.nrm_off = cd.nrm_off;
                    out.uv_off = cd.uv_off;
                    out.uv_fmt = cd.uv_fmt;
                    out.is_u32 = cd.is_u32;
                    out.is_cutout = cd.is_cutout;
                    out.cull_none = cd.cull_none;
                    out.has_nrm = cd.has_nrm;
                    out.has_uv = (cd.has_uv != 0u && safe_uv_bda != 0ULL) ? 1u : 0u;
                    out.uv_is_pair = cd.uv_is_pair;
                    out.is_player = cd.is_player;
                    std::memcpy(out.world_row0, cd.world_row0, 16u);
                    std::memcpy(out.world_row1, cd.world_row1, 16u);
                    std::memcpy(out.world_row2, cd.world_row2, 16u);
                    active_rt_cloth_.push_back(out);
                }
            }
        }

        // 5. Class B2: Single-bone / non-global rigid `<Obj>` draws (Main Scene first, deduplicated).
        if (!snap.rt_rigid_draws.empty()) {
            std::unordered_set<u64> seen_rigid;
            seen_rigid.reserve(snap.rt_rigid_draws.size() + 16u);
            active_rt_rigid_.reserve(snap.rt_rigid_draws.size());
            for (u8 pass_want = 1u; pass_want <= 2u; ++pass_want) {
                const u8 want_main = (pass_want == 1u) ? 1u : 0u;
                for (const GpuSkinRtRigidCpuDraw& rd : snap.rt_rigid_draws) {
                    if (rd.from_main != want_main || rd.index_count < 3u || rd.vertex_count < 3u) {
                        continue;
                    }
                    const ResolvedSrcVb r0 = resolve_guest_vb(rd.vb0_va, rd.vb0_bytes);
                    const ResolvedGuestIb rib = resolve_guest_ib(rd.ib_va, rd.ib_bytes);
                    if (r0.bda == 0ULL || r0.is_transient_stream || !rib.handle ||
                        rib.bda == 0ULL || rib.is_transient_stream || !rib.full_coverage) {
                        continue;
                    }
                    const u64 elem_sz = rd.is_u32 ? 4ULL : 2ULL;
                    const u64 ib_at_first = rib.bda + static_cast<u64>(rd.first_index) * elem_sz;
                    const s32 qx = static_cast<s32>(std::lround(rd.world_row0[3] * 4.0f));
                    const s32 qy = static_cast<s32>(std::lround(rd.world_row1[3] * 4.0f));
                    const s32 qz = static_cast<s32>(std::lround(rd.world_row2[3] * 4.0f));
                    u64 rk = r0.bda * 0x9e3779b97f4a7c15ULL;
                    rk ^= ib_at_first * 0xbf58476d1ce4e5b9ULL;
                    rk ^= (static_cast<u64>(rd.index_count) << 32u) ^
                          (static_cast<u64>(static_cast<u32>(qx)) * 73856093ULL) ^
                          (static_cast<u64>(static_cast<u32>(qy)) * 19349663ULL) ^
                          (static_cast<u64>(static_cast<u32>(qz)) * 83492791ULL);
                    if (!seen_rigid.insert(rk).second) {
                        continue;
                    }
                    ResolvedSrcVb r1{};
                    if (rd.vb1_va != 0ULL && rd.vb1_bytes != 0u) {
                        r1 = resolve_guest_vb(rd.vb1_va, rd.vb1_bytes);
                    }
                    const u64 safe_vb1_bda = r1.is_transient_stream ? 0ULL : r1.bda;
                    RtRigidMeshDraw out{};
                    out.vb0_bda = r0.bda;
                    out.vb1_bda = safe_vb1_bda;
                    out.ib_bda = rib.bda;
                    out.first_index = rd.first_index;
                    out.index_count = rd.index_count;
                    out.vertex_count = rd.vertex_count;
                    u8 rigid_is_em = 0u;
                    out.bindless_mat_id = lookup_rt_mat(rd.mat_key_hash, rigid_is_em);
                    out.is_emissive = rigid_is_em;
                    out.vb0_stride = rd.vb0_stride;
                    out.vb1_stride = rd.vb1_stride;
                    out.pos_off = rd.pos_off;
                    out.nrm_off = rd.nrm_off;
                    out.uv_off = rd.uv_off;
                    out.uv_fmt = rd.uv_fmt;
                    out.is_u32 = rd.is_u32;
                    out.is_cutout = rd.is_cutout;
                    out.cull_none = rd.cull_none;
                    out.has_nrm = rd.has_nrm;
                    out.nrm_stream1 = rd.nrm_stream1;
                    out.has_uv =
                        (rd.has_uv != 0u && (rd.uv_stream1 == 0u || safe_vb1_bda != 0ULL)) ? 1u : 0u;
                    out.uv_is_pair = rd.uv_is_pair;
                    out.uv_stream1 = rd.uv_stream1;
                    out.is_player = rd.is_player;
                    std::memcpy(out.world_row0, rd.world_row0, 16u);
                    std::memcpy(out.world_row1, rd.world_row1, 16u);
                    std::memcpy(out.world_row2, rd.world_row2, 16u);
                    active_rt_rigid_.push_back(out);
                }
            }
        }
        const u64 rt_post_db_erase_gen = CombineRtMemoryEpoch(
            direct_buffers.EraseGeneration(), VideoCore::BufferCache::CurrentResidencyGeneration());
        if (rt_post_db_erase_gen == rt_pre_db_erase_gen) {
            active_rt_direct_erase_gen_ = rt_pre_db_erase_gen;
        } else {
            // DirectBuffers retired guest memory mid-ExecuteCompute; drop dynamic RT BDAs for this
            // frame so `VkRtAccelManager` can never dereference a reclaimed `VkBuffer` address.
            active_rt_skinned_.clear();
            active_rt_cloth_.clear();
            active_rt_cloth_vb_blob_.clear();
            active_rt_rigid_.clear();
            active_rt_direct_erase_gen_ = 0u;
        }
    }

    // Resolve Skinned Shadow MDI views & per-draw guest index buffers for this exact `snap_seq`.
    // Populate `active_shadow_views_` whenever `!snap.shadow_views.empty()` (even with 0 draws)
    // so empty-cascade CSM `DirectSkinShadowMdiDraw` hits benign `rv.draws.empty()` (`sh_drop_seq=0`).
    std::vector<GpuSkinShadowCutoutDrawDesc> frame_cutout_descs;
    if (!snap.shadow_views.empty()) {
        active_shadow_views_.resize(snap.shadow_views.size());
        for (std::size_t v = 0u; v < snap.shadow_views.size(); ++v) {
            active_shadow_views_[v].desc = snap.shadow_views[v];
            active_shadow_views_[v].draws.clear();
            active_shadow_views_[v].executed = false;
        }
        bool any_cutout_in_snap = false;
        for (const GpuSkinShadowCpuDraw& sd : snap.shadow_draws) {
            if (sd.is_cutout != 0u) {
                any_cutout_in_snap = true;
                break;
            }
        }
        const bool cutout_res_ok =
            (any_cutout_in_snap && has_bindless) ? EnsureShadowCutoutResources() : false;
        if (any_cutout_in_snap) {
            frame_cutout_descs.reserve(std::min<std::size_t>(
                snap.shadow_draws.size(), static_cast<std::size_t>(kMaxGpuSkinShadowCutoutDrawsPerFrame)));
        }
        for (const GpuSkinShadowCpuDraw& sd : snap.shadow_draws) {
            if (sd.view_idx >= active_shadow_views_.size() ||
                sd.task_idx >= task_vtx_offsets.size()) {
                ++stats_.sh_drop_vtx;
                continue;
            }
            const u32 vtx_off = task_vtx_offsets[sd.task_idx];
            if (vtx_off == 0xFFFFFFFFu) {
                ++stats_.sh_drop_vtx;
                continue;
            }
            const ResolvedGuestIb rib = resolve_guest_ib(sd.ib_va, sd.ib_bytes);
            if (!rib.handle) {
                ++stats_.sh_drop_ib;
                continue;
            }
            ResolvedShadowDraw rd{};
            rd.ib_handle = rib.handle;
            rd.ib_offset = rib.offset;
            rd.first_index = sd.first_index;
            rd.index_count = sd.index_count;
            rd.is_u32 = sd.is_u32;
            rd.cull_none = sd.cull_none;
            if (sd.is_cutout != 0u) {
                const u64 vb0_bda = task_vb0_bda[sd.task_idx];
                auto mit = gbuf_mat_cache_.find(sd.mat_key_hash);
                if (!cutout_res_ok || vb0_bda == 0ULL || mit == gbuf_mat_cache_.end() ||
                    frame_cutout_descs.size() >= kMaxGpuSkinShadowCutoutDrawsPerFrame) {
                    ++stats_.sh_drop_vtx;
                    continue;
                }
                // Keep off-camera cutout shadow casters alive in `gbuf_mat_cache_` past 600 frames
                // (and seamlessly revive if touched during Phase 1 retirement tombstone).
                mit->second.last_used_frame = skin_frame_idx_;
                if (mit->second.retired_unlisted_frame != 0ULL) {
                    mit->second.retired_unlisted_frame = 0ULL;
                    SetGbufMatReadyGlobal(sd.mat_key_hash, true);
                }
                GpuSkinShadowCutoutDrawDesc cd{};
                cd.src_vb0_bda = vb0_bda;
                cd.src_vb1_bda = task_vb1_bda[sd.task_idx];
                cd.skinned_vtx_off = vtx_off;
                cd.bindless_mat_id = mit->second.bindless_mat_id;
                cd.vfmt_meta = sd.vfmt_meta;
                cd.vb_strides_packed = sd.strides_packed;
                cd.draw_flags = sd.cull_none ? 1u : 0u;
                rd.is_cutout = 1u;
                rd.cutout_desc_idx = static_cast<u32>(frame_cutout_descs.size());
                rd.vertex_offset = 0;
                frame_cutout_descs.push_back(cd);
            } else {
                rd.is_cutout = 0u;
                rd.cutout_desc_idx = 0u;
                rd.vertex_offset = static_cast<s32>(vtx_off);
            }
            active_shadow_views_[sd.view_idx].draws.push_back(rd);
        }
        for (auto& rv : active_shadow_views_) {
            if (rv.draws.size() > 1u) {
                std::sort(rv.draws.begin(), rv.draws.end(),
                          [](const ResolvedShadowDraw& a, const ResolvedShadowDraw& b) noexcept {
                              const GpuSkinShadowSortKey ka{
                                  .is_cutout = a.is_cutout,
                                  .cull_none = a.cull_none,
                                  .is_u32 = a.is_u32,
                                  .ib_handle_raw = static_cast<u64>(
                                      reinterpret_cast<std::uintptr_t>(
                                          static_cast<VkBuffer>(a.ib_handle))),
                                  .ib_offset = a.ib_offset,
                              };
                              const GpuSkinShadowSortKey kb{
                                  .is_cutout = b.is_cutout,
                                  .cull_none = b.cull_none,
                                  .is_u32 = b.is_u32,
                                  .ib_handle_raw = static_cast<u64>(
                                      reinterpret_cast<std::uintptr_t>(
                                          static_cast<VkBuffer>(b.ib_handle))),
                                  .ib_offset = b.ib_offset,
                              };
                              return GpuSkinShadowDrawSortLess(ka, kb);
                          });
            }
        }
        if (!frame_cutout_descs.empty() && cutout_res_ok) {
            const u32 cslot_idx = shadow_cutout_ring_cursor_ % kGpuSkinningFramesInFlight;
            shadow_cutout_ring_cursor_ =
                (shadow_cutout_ring_cursor_ + 1u) % kGpuSkinningFramesInFlight;
            auto& cslot = shadow_cutout_ring_[cslot_idx];
            if (cslot.last_used_tick != 0u && !scheduler.IsFree(cslot.last_used_tick)) {
                ++stats_.ring_waits;
                scheduler.Wait(cslot.last_used_tick);
            }
            const u64 desc_bytes =
                static_cast<u64>(frame_cutout_descs.size()) * sizeof(GpuSkinShadowCutoutDrawDesc);
            std::memcpy(cslot.descs_buf->mapped_data.data(), frame_cutout_descs.data(), desc_bytes);
            cslot.descs_buf->Flush(0u, desc_bytes);

            // Update `cslot.set0` (`curr_vb` + `descs_buf`) ONCE per frame (0 updates per shadow view).
            const std::array<vk::DescriptorBufferInfo, 2> c_bufs{{
                {vb_pool_[curr_bank_]->Handle(), 0u, VK_WHOLE_SIZE},
                {cslot.descs_buf->Handle(), 0u, VK_WHOLE_SIZE},
            }};
            const std::array<vk::WriteDescriptorSet, 2> c_writes{{
                {
                    .dstSet = cslot.set0,
                    .dstBinding = 0u,
                    .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &c_bufs[0],
                },
                {
                    .dstSet = cslot.set0,
                    .dstBinding = 1u,
                    .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &c_bufs[1],
                },
            }};
            instance.GetDevice().updateDescriptorSets(c_writes, {});
            active_shadow_cutout_slot_ = cslot_idx;
            active_shadow_cutout_valid_ = true;
        }
        active_snap_seq_ = snap_seq;
    } else if (!snap.shadow_draws.empty()) {
        stats_.sh_drop_vtx += snap.shadow_draws.size();
    }

    // CRITICAL #1 (Step 3.2C): Flush dirty `Set 2` `GpuMaterialEntry` patches BEFORE the first
    // `ExecuteShadowMdi` (shadows execute earlier in the frame than `VkGbufMdiPass`).
    if (has_bindless &&
        (any_new_bindless_mat || !frame_cutout_descs.empty() || !snap.shadow_mat_candidates.empty())) {
        bindless_->FlushPendingMaterialPatches();
    }
    if (has_bindless &&
        (gbuf_mode_ != GpuSkinGbufMode::Off || mode_ == GpuSkinningMode::Active)) {
        RetireStaleGbufMaterials(/*release_all=*/false);
    }

    stats_.fb_unresolved_vb += frame_unresolved_vb;
    stats_.fb_over_budget += frame_over_budget;
    stats_.covered_submeshes += gpu_tasks.size() + frame_stationary_skipped;
    stats_.prev_valid_submeshes += frame_prev_valid;

    if (gpu_tasks.empty() || total_verts == 0u || wg_map.empty()) {
        DrainCompletedReadbacks(false);
        ++stats_.empty_frames;
        PublishTelemetry();
        MaybeLogPeriodicStats(SteadyNowNs());
        return false;
    }

    const u32 upload_bones =
        std::min<u32>(static_cast<u32>(snap.bones.size()), pool_.max_bones);
    const u32 upload_tasks = static_cast<u32>(gpu_tasks.size());
    const u32 groups_x = static_cast<u32>(wg_map.size());

    stats_.peak_frame_verts = std::max(stats_.peak_frame_verts, total_verts);
    stats_.peak_frame_tasks = std::max(stats_.peak_frame_tasks, upload_tasks);
    stats_.peak_frame_bones = std::max(stats_.peak_frame_bones, upload_bones);
    stats_.total_verts_skinned += total_verts;
    stats_.total_bones_uploaded += upload_bones;
    stats_.total_models_collected += snap.unique_models;
    ++stats_.frames_dispatched;

    DrainCompletedReadbacks(false);

    FrameRingSlot& slot = ring_[ring_cursor_ % kGpuSkinningFramesInFlight];
    ring_cursor_ = (ring_cursor_ + 1u) % kGpuSkinningFramesInFlight;
    if (slot.last_used_tick != 0u && !scheduler.IsFree(slot.last_used_tick)) {
        ++stats_.ring_waits;
        scheduler.Wait(slot.last_used_tick);
        DrainCompletedReadbacks(false);
    }

    const u64 tasks_bytes = static_cast<u64>(upload_tasks) * sizeof(GpuSkinDispatchTask);
    const u64 bones_bytes = static_cast<u64>(upload_bones) * sizeof(GpuSkinBone3x4);
    const u64 wg_map_bytes = static_cast<u64>(groups_x) * sizeof(u32);
    std::memcpy(slot.tasks_buf->mapped_data.data(), gpu_tasks.data(), tasks_bytes);
    slot.tasks_buf->Flush(0u, tasks_bytes);
    std::memcpy(slot.bones_buf->mapped_data.data(), snap.bones.data(), bones_bytes);
    slot.bones_buf->Flush(0u, bones_bytes);
    std::memcpy(slot.wg_map_buf->mapped_data.data(), wg_map.data(), wg_map_bytes);
    slot.wg_map_buf->Flush(0u, wg_map_bytes);

    const u64 now_ns = SteadyNowNs();
    const bool need_rb_copy = (mode_ == GpuSkinningMode::Audit) || (last_rb_copy_ns_ == 0u) ||
                              (now_ns - last_rb_copy_ns_ >= 1'500'000'000ULL);
    if (need_rb_copy) {
        last_rb_copy_ns_ = now_ns;
    }

    const bool do_verify_copy = (verify_gpu_task_idx >= 0);
    u64 verify_src_off_bytes = 0u;
    u64 verify_copy_bytes = 0u;
    u64 verify_src0_copy_bytes = 0u;
    u64 verify_src1_copy_bytes = 0u;
    bool verify_has_vb1 = false;
    if (do_verify_copy) {
        const GpuSkinDispatchTask& vt = gpu_tasks[static_cast<std::size_t>(verify_gpu_task_idx)];
        const u32 sample_n = std::min(kAuditVerifyMaxVerts, vt.vertex_count);
        const u32 stride0 = vt.strides_packed & 0xFFFFu;
        const u32 stride1 = vt.strides_packed >> 16u;
        verify_src_off_bytes = static_cast<u64>(vt.dst_curr_vtx_off) * sizeof(GpuSkinnedVertex);
        verify_copy_bytes = static_cast<u64>(sample_n) * sizeof(GpuSkinnedVertex);
        verify_src0_copy_bytes = static_cast<u64>(sample_n) * static_cast<u64>(stride0);
        verify_has_vb1 = (verify_src1.handle && stride1 > 0u);
        verify_src1_copy_bytes =
            verify_has_vb1 ? (static_cast<u64>(sample_n) * static_cast<u64>(stride1)) : 0ULL;

        pending_verify_.active = true;
        pending_verify_.has_vb1 = verify_has_vb1;
        pending_verify_.sample_vtx_count = sample_n;
        pending_verify_.src0_bytes = verify_src0_copy_bytes;
        pending_verify_.src1_bytes = verify_src1_copy_bytes;
        pending_verify_.task = vt;
        pending_verify_.bones.assign(snap.bones.begin(),
                                     snap.bones.begin() + static_cast<std::ptrdiff_t>(upload_bones));
    }

    GpuSkinPushConstants pc{};
    pc.task_count = upload_tasks;
    pc.total_vertices = total_verts;
    pc.max_output_verts = pool_.max_vertices;
    pc.max_bones = upload_bones;
    pc.flags = need_rb_copy ? 1u : 0u;
    pc.total_workgroups = groups_x;

    scheduler.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A730D01ULL, [] { return std::string{"GpuSkinning:Compute [VULKAN-NATIVE]"}; });
    }

    const vk::Buffer tasks_h = slot.tasks_buf->Handle();
    const vk::Buffer bones_h = slot.bones_buf->Handle();
    const vk::Buffer wg_map_h = slot.wg_map_buf->Handle();
    const vk::Buffer dst_vb_h = vb_pool_[curr_bank_]->Handle();
    const vk::Buffer stats_dev_h = slot.stats_dev_buf->Handle();
    const vk::Buffer stats_rb_h = slot.stats_rb_buf->Handle();
    const vk::Buffer verify_rb_h =
        do_verify_copy ? audit_verify_rb_buf_->Handle() : vk::Buffer{VK_NULL_HANDLE};
    const vk::Buffer verify_src0_rb_h =
        do_verify_copy ? audit_src0_rb_buf_->Handle() : vk::Buffer{VK_NULL_HANDLE};
    const vk::Buffer verify_src1_rb_h =
        (do_verify_copy && verify_has_vb1 && audit_src1_rb_buf_) ? audit_src1_rb_buf_->Handle()
                                                                 : vk::Buffer{VK_NULL_HANDLE};
    const vk::Pipeline pipe = *compute_pipeline_;
    const vk::PipelineLayout layout = *pipe_layout_;

    scheduler.RecordCrumb({.name = "GpuSkinning:Compute"}, [=](vk::CommandBuffer cmdbuf) {
        if (need_rb_copy) {
            cmdbuf.fillBuffer(stats_dev_h, 0u, sizeof(GpuSkinStatsGpu), 0u);
        }

        // Pre-compute Sync2 barrier (B3-2 targeted):
        //  1) Narrow `eTransferWrite -> eComputeShader` memory barrier covers any guest VB upload
        //     read via BDA plus optional `fillBuffer(stats_dev_h)` without stalling graphics stages.
        //  2) Targeted buffer barrier on `dst_vb_h` guarantees prior-frame reads finish before write.
        const vk::MemoryBarrier2 xfer_to_compute{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        const vk::BufferMemoryBarrier2 dst_pre_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eVertexAttributeInput |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eVertexAttributeRead |
                             vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eTransferRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = dst_vb_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &xfer_to_compute,
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &dst_pre_barrier,
        });

        const std::array<vk::DescriptorBufferInfo, 5> buf_infos{{
            {tasks_h, 0u, VK_WHOLE_SIZE},
            {bones_h, 0u, VK_WHOLE_SIZE},
            {dst_vb_h, 0u, VK_WHOLE_SIZE},
            {stats_dev_h, 0u, sizeof(GpuSkinStatsGpu)},
            {wg_map_h, 0u, VK_WHOLE_SIZE},
        }};
        std::array<vk::WriteDescriptorSet, 5> writes{};
        for (u32 b = 0u; b < 5u; ++b) {
            writes[b] = {
                .dstBinding = b,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[b],
            };
        }

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0u, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
        cmdbuf.dispatch(groups_x, 1u, 1u);

        // Post-compute Sync2 barrier (B3-2 targeted): makes `dst_vb_h` visible to Shadows,
        // G-Buffer, Character MV, and optional verify readback without flushing unrelated buffers.
        const bool any_copy = need_rb_copy || do_verify_copy;
        std::array<vk::BufferMemoryBarrier2, 2> post_buf_barriers{};
        u32 post_buf_count = 1u;
        post_buf_barriers[0] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexAttributeInput |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            (do_verify_copy ? vk::PipelineStageFlagBits2::eTransfer
                                            : vk::PipelineStageFlagBits2::eNone),
            .dstAccessMask = vk::AccessFlagBits2::eVertexAttributeRead |
                             vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderStorageRead |
                             (do_verify_copy ? vk::AccessFlagBits2::eTransferRead
                                             : vk::AccessFlagBits2::eNone),
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = dst_vb_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        if (need_rb_copy) {
            post_buf_barriers[post_buf_count++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = stats_dev_h,
                .offset = 0u,
                .size = sizeof(GpuSkinStatsGpu),
            };
        }
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = post_buf_count,
            .pBufferMemoryBarriers = post_buf_barriers.data(),
        });

        if (any_copy) {
            if (need_rb_copy) {
                const vk::BufferCopy stats_copy{0u, 0u, sizeof(GpuSkinStatsGpu)};
                cmdbuf.copyBuffer(stats_dev_h, stats_rb_h, 1u, &stats_copy);
            }
            if (do_verify_copy) {
                const vk::BufferCopy verify_copy{verify_src_off_bytes, 0u, verify_copy_bytes};
                cmdbuf.copyBuffer(dst_vb_h, verify_rb_h, 1u, &verify_copy);
                const vk::BufferCopy src0_copy{verify_src0.offset, 0u, verify_src0_copy_bytes};
                cmdbuf.copyBuffer(verify_src0.handle, verify_src0_rb_h, 1u, &src0_copy);
                if (verify_has_vb1 && verify_src1_rb_h) {
                    const vk::BufferCopy src1_copy{verify_src1.offset, 0u, verify_src1_copy_bytes};
                    cmdbuf.copyBuffer(verify_src1.handle, verify_src1_rb_h, 1u, &src1_copy);
                }
            }
            const vk::MemoryBarrier2 post_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1u,
                .pMemoryBarriers = &post_copy,
            });
        }
    });

    scheduler.BumpDescriptorStateEpoch();

    const u64 cur_tick = scheduler.CurrentTick();
    slot.last_used_tick = cur_tick;
    slot.pending_readback = need_rb_copy;
    if (do_verify_copy) {
        pending_verify_.gpu_tick = cur_tick;
    }

    if (!audit_banner_logged_) {
        audit_banner_logged_ = true;
        std::fprintf(
            stderr,
            "[VkGpuSkinning][audit] first dispatch: seq=%llu tasks=%u verts=%u bones=%u "
            "(models=%u 1s=%u 2s=%u u16b=%u sb_hits=%u mat_fb=%u) | "
            "fb(xpbd=%u chrmake=%u vfmt=%u bone=%u budget=%u unres_vb=%u) | "
            "pool=%u/%u verts (%.2f/%.1f MiB)\n",
            static_cast<unsigned long long>(snap_seq), upload_tasks, total_verts, upload_bones,
            snap.unique_models, snap.single_stream_tasks, snap.dual_stream_tasks,
            snap.u16_bone_idx_tasks, snap.shadow_buf_bone_hits, snap.mat_array_bone_fallbacks,
            snap.fb_xpbd_cloth, snap.fb_chrmake_morph, snap.fb_unsupported_vfmt,
            snap.fb_no_bone_palette, snap.fb_over_budget + frame_over_budget, frame_unresolved_vb,
            slot_allocator_.UsedVertices(), pool_.max_vertices,
            static_cast<double>(slot_allocator_.UsedVertices() * sizeof(GpuSkinnedVertex) * 2ULL) /
                (1024.0 * 1024.0),
            static_cast<double>(pool_.PingPongVramBytes()) / (1024.0 * 1024.0));
    }

    PublishTelemetry();
    MaybeLogPeriodicStats(now_ns);
    return true;
}

void VkGpuSkinningPass::SetRtCaptureEnabled(bool enabled) noexcept {
    rt_capture_enabled_ = enabled;
    g_rt_skin_capture_enabled.store(enabled, std::memory_order_release);
    if (!enabled) {
        active_rt_skinned_.clear();
        active_rt_cloth_.clear();
        active_rt_cloth_vb_blob_.clear();
        active_rt_cloth_vb_blob_.shrink_to_fit();
        active_rt_rigid_.clear();
        active_rt_direct_erase_gen_ = 0u;
    }
}

void VkGpuSkinningPass::WarmupBindlessMaterial(const GpuSkinGbufCpuCandidate& cand,
                                               bool is_gbuf_audit, bool& out_acquired_new,
                                               bool register_gbuf_ready) {
    if (!bindless_ || !bindless_->IsAvailable()) {
        return;
    }
    u32 mat_id = kBindlessDefaultMaterialSlot;
    u64 mat_first_seen = skin_frame_idx_;
    auto mit = gbuf_mat_cache_.find(cand.mat_key_hash);
    if (mit != gbuf_mat_cache_.end()) {
        mit->second.last_used_frame = skin_frame_idx_;
        if (mit->second.retired_unlisted_frame != 0ULL) {
            mit->second.retired_unlisted_frame = 0ULL;
        }
        mat_id = mit->second.bindless_mat_id;
        mat_first_seen = mit->second.first_seen_frame;
        if (is_gbuf_audit) {
            ++stats_.gbuf_mat_cache_hits;
        }
    } else {
        GpuMaterialEntry base = MakeDefaultGpuMaterialEntry();
        const bool is_cutout = (cand.bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl));
        base.flags = static_cast<u32>(is_cutout ? GbufPsoBucket::AlphaCutout1L
                                                : GbufPsoBucket::Opaque1Layer) |
                     (is_cutout ? kGpuMatFlagAlphaTest : 0u) |
                     (cand.cull_none ? kGpuMatFlagCullNone : 0u) |
                     ((cand.is_emissive != 0u) ? kGpuMatFlagEmissive : 0u);
        base.flver_mat_flags = cand.mat_flags;
        base.mat_key_hash = static_cast<u32>(cand.mat_key_hash);
        base.alpha_cutoff = cand.alpha_ref;
        base.albedo_scale[0] = cand.diffuse_tint[0];
        base.albedo_scale[1] = cand.diffuse_tint[1];
        base.albedo_scale[2] = cand.diffuse_tint[2];
        base.albedo_scale[3] = cand.alpha_pass;
        base.spec_rough_params[0] = cand.spec_tint[0];
        base.spec_rough_params[1] = cand.spec_tint[1];
        base.spec_rough_params[2] = cand.spec_tint[2];
        base.spec_rough_params[3] = cand.gloss_scale;
        for (u32 i = 0u; i < 4u; ++i) {
            base.uv_scale01[i] = cand.uv_scale01[i];
            base.uv_scale23[i] = cand.uv_scale23[i];
            base.sampler_slots[i] =
                static_cast<u16>((cand.sampler_wrap_pack >> (i * 2u)) & 3u);
        }
        if (cand.is_emissive != 0u) {
            base.extra_params[0] =
                (cand.emissive_glow_scale > 0.05f) ? cand.emissive_glow_scale : 1.0f;
        }
        base.extra_params[3] = cand.dither_scale;

        mat_id = bindless_->AcquireMaterial(base, cand.tex_guest_addrs, cand.tex_srgb_mask,
                                            cand.tex_present_mask);
        if (mat_id != kBindlessDefaultMaterialSlot) {
            gbuf_mat_cache_.emplace(
                cand.mat_key_hash,
                CachedGbufMaterial{mat_id, skin_frame_idx_, skin_frame_idx_, 0u, cand.is_emissive});
            out_acquired_new = true;
        }
        if (is_gbuf_audit) {
            ++stats_.gbuf_mat_cache_misses;
        }
    }

    const BindlessMaterialInspectInfo info = bindless_->InspectMaterialSlots(mat_id);
    u32 present_cnt = 0u;
    u32 resolved_cnt = 0u;
    if (info.valid) {
        for (u32 s = 0u; s < kMatTexSlotCount; ++s) {
            if (((cand.tex_present_mask >> s) & 1u) != 0u) {
                ++present_cnt;
                if (info.entry.tex_slots[s] >= kBindlessReservedTextureSlots) {
                    ++resolved_cnt;
                }
            }
        }
    }
    const bool mat_is_ready =
        (mat_id != kBindlessDefaultMaterialSlot && present_cnt > 0u &&
         resolved_cnt == present_cnt);
    if (register_gbuf_ready) {
        SetGbufMatReadyGlobal(cand.mat_key_hash, mat_is_ready);
    }
    if (!is_gbuf_audit) {
        return;
    }

    ++stats_.gbuf_mat_checked;
    stats_.gbuf_tex_resolved += resolved_cnt;
    stats_.gbuf_tex_pending += (present_cnt - resolved_cnt);
    if (mat_is_ready) {
        ++stats_.gbuf_mat_ready;
    } else if (present_cnt > 0u) {
        ++stats_.gbuf_audit.rej_bindless_pend;
    }

    // One-shot post-warmup dump of up to 5 unique skinned materials (waits for Bindless
    // texture materialization or 10 frames fallback, and reserves priority slots for 60
    // frames from first G-Buffer frame so `st=0x0c/0x0d`, `blood_nz`, or `tex_ovr` show up).
    const bool warmed_up = mat_is_ready || (skin_frame_idx_ >= mat_first_seen + 10ULL);
    const bool is_special_blood = ((cand.obs_flags & 2u) != 0u) && !gbuf_mat_logged_blood_;
    const bool is_special_ovr = ((cand.obs_flags & 4u) != 0u) && !gbuf_mat_logged_tex_ovr_;
    const bool is_special_st0c = ((cand.stencil_ref & 0x04u) != 0u) && !gbuf_mat_logged_st0c_;
    const bool want_log_mat =
        ShouldLogVerboseDiagnostics() && warmed_up &&
        (gbuf_mat_logged_count_ < 3u ||
         (gbuf_mat_logged_count_ < 5u &&
          (is_special_blood || is_special_ovr || is_special_st0c)) ||
         (gbuf_mat_logged_count_ < 5u && first_gbuf_seen_frame_ != 0u &&
          skin_frame_idx_ >= first_gbuf_seen_frame_ + 60ULL));
    if (want_log_mat && gbuf_mat_logged_keys_.emplace(cand.mat_key_hash).second) {
        if ((cand.obs_flags & 2u) != 0u) gbuf_mat_logged_blood_ = true;
        if ((cand.obs_flags & 4u) != 0u) gbuf_mat_logged_tex_ovr_ = true;
        if ((cand.stencil_ref & 0x04u) != 0u) gbuf_mat_logged_st0c_ = true;
        const u32 idx = ++gbuf_mat_logged_count_;
        const GpuSkinGbufVfmt vf = UnpackGpuSkinGbufVfmtMeta(cand.vfmt_meta);
        const char* bname = (cand.bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl))
                                ? "CutoutIbl"
                                : "OpaqueIbl";
        std::fprintf(
            stderr,
            "[VkGpuSkinning][gbuf_mat #%u] spx=\"%s\" bucket=%s mat_id=%u matFlags=0x%x "
            "info8c=%u st=0x%02x cull_none=%u | vfmt(uv=%s@%u[s%u] col=%s@%u[s%u,idx%u]) | "
            "tex(diff=%u[%ux%u] nrm=%u spc=%u shi=%u det=%u present=0x%03x srgb=0x%03x "
            "res=%u/%u) | cb(diff=(%.2f,%.2f,%.2f) spec=(%.2f,%.2f,%.2f) gloss=%.4f "
            "aref=%.3f dith=%.3f blood=%.3f alpha=%.2f) | ovr(tex=%u param=%u)\n",
            idx, cand.spx_name, bname, mat_id, cand.mat_flags, cand.info8c,
            static_cast<u32>(cand.stencil_ref), static_cast<u32>(cand.cull_none),
            vf.uv_is_pair ? "S16x4" : "S16x2", static_cast<u32>(vf.uv_off),
            vf.uv_stream1 ? 1u : 0u, vf.has_color ? "U8x4" : "none",
            static_cast<u32>(vf.color_off), vf.color_stream1 ? 1u : 0u,
            static_cast<u32>(vf.color_sidx), static_cast<u32>(info.entry.tex_slots[0]),
            info.slot_meta[0].width, info.slot_meta[0].height,
            static_cast<u32>(info.entry.tex_slots[1]),
            static_cast<u32>(info.entry.tex_slots[2]),
            static_cast<u32>(info.entry.tex_slots[3]),
            static_cast<u32>(info.entry.tex_slots[9]),
            static_cast<u32>(cand.tex_present_mask), static_cast<u32>(cand.tex_srgb_mask),
            resolved_cnt, present_cnt, cand.diffuse_tint[0], cand.diffuse_tint[1],
            cand.diffuse_tint[2], cand.spec_tint[0], cand.spec_tint[1], cand.spec_tint[2],
            cand.gloss_scale, cand.alpha_ref, cand.dither_scale, cand.blood_amount,
            cand.inst_alpha, (cand.obs_flags & 4u) ? 1u : 0u, (cand.obs_flags & 8u) ? 1u : 0u);
    }
}

bool VkGpuSkinningPass::EnsureShadowBasePipelines() {
    if (shadow_base_ready_) {
        return true;
    }
    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        return false;
    }
    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0u,
        .size = sizeof(SkinShadowPushConstants),
    };
    shadow_pipe_layout_ = Check<"skin shadow mdi pipe layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 0u,
        .pSetLayouts = nullptr,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    }));

    const vk::ShaderModule vs = CompileSPV(SKIN_SHADOW_MDI_VERT, dev);
    const vk::ShaderModule fs_pcss = CompileSPV(SHADOW_MDI_PCSS_FRAG, dev);
    const vk::ShaderModule fs_vsm = CompileSPV(SHADOW_MDI_VSM_FRAG, dev);
    if (!vs || !fs_pcss || !fs_vsm) {
        if (vs) dev.destroyShaderModule(vs);
        if (fs_pcss) dev.destroyShaderModule(fs_pcss);
        if (fs_vsm) dev.destroyShaderModule(fs_vsm);
        return false;
    }
    shadow_vs_mod_ = vk::UniqueShaderModule(vs, dev);
    shadow_fs_pcss_mod_ = vk::UniqueShaderModule(fs_pcss, dev);
    shadow_fs_vsm_mod_ = vk::UniqueShaderModule(fs_vsm, dev);
    shadow_base_ready_ = true;
    return true;
}

vk::Pipeline VkGpuSkinningPass::GetOrCreateShadowPipeline(vk::Format color_fmt,
                                                          vk::Format depth_fmt, bool has_stencil,
                                                          ShadowMode mode, bool cull_none) {
    const ShadowPipeKey key{
        .color_fmt = (mode == ShadowMode::CsmDepth) ? vk::Format::eUndefined : color_fmt,
        .depth_fmt = depth_fmt,
        .mode = static_cast<u8>(mode),
        .cull_none = static_cast<u8>(cull_none ? 1u : 0u),
        .has_stencil = static_cast<u8>(has_stencil ? 1u : 0u),
    };
    if (auto it = shadow_pipelines_.find(key); it != shadow_pipelines_.end()) {
        return *it->second;
    }

    const vk::Device dev = instance.GetDevice();
    const bool has_color = (mode != ShadowMode::CsmDepth);

    vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = has_color ? 1u : 0u,
        .pColorAttachmentFormats = has_color ? &color_fmt : nullptr,
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = has_stencil ? depth_fmt : vk::Format::eUndefined,
    };

    std::array<vk::PipelineShaderStageCreateInfo, 2> stages{};
    u32 stage_count = 1u;
    stages[0] = {
        .stage = vk::ShaderStageFlagBits::eVertex,
        .module = *shadow_vs_mod_,
        .pName = "main",
    };
    if (has_color) {
        stages[1] = {
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = (mode == ShadowMode::LocalPcss) ? *shadow_fs_pcss_mod_ : *shadow_fs_vsm_mod_,
            .pName = "main",
        };
        stage_count = 2u;
    }

    const vk::VertexInputBindingDescription vb_binding{
        .binding = 0u,
        .stride = sizeof(GpuSkinnedVertex),
        .inputRate = vk::VertexInputRate::eVertex,
    };
    const vk::VertexInputAttributeDescription vb_attr{
        .location = 0u,
        .binding = 0u,
        .format = vk::Format::eR32G32B32Sfloat,
        .offset = offsetof(GpuSkinnedVertex, pos),
    };
    const vk::PipelineVertexInputStateCreateInfo vi{
        .vertexBindingDescriptionCount = 1u,
        .pVertexBindingDescriptions = &vb_binding,
        .vertexAttributeDescriptionCount = 1u,
        .pVertexAttributeDescriptions = &vb_attr,
    };
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineRasterizationStateCreateInfo rs{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
        .frontFace = vk::FrontFace::eCounterClockwise, // 1:1 with VkShadowMdiPass & sub_2178550
        .depthBiasEnable = (mode == ShadowMode::CsmDepth) ? VK_TRUE : VK_FALSE,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = vk::CompareOp::eLessOrEqual, // Standard-Z [0..1] (depth clear = 1.0f)
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::ColorComponentFlags color_mask =
        (mode == ShadowMode::LocalPcss)
            ? vk::ColorComponentFlagBits::eR
            : (vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG);
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = color_mask,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = has_color ? 1u : 0u,
        .pAttachments = has_color ? &cb_att : nullptr,
    };
    const std::array<vk::DynamicState, 3> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
        vk::DynamicState::eDepthBias,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    auto pipe = Check<"skin shadow mdi gfx pipe">(dev.createGraphicsPipelineUnique(
        vk_cache, {
                      .pNext = &rend,
                      .stageCount = stage_count,
                      .pStages = stages.data(),
                      .pVertexInputState = &vi,
                      .pInputAssemblyState = &ia,
                      .pViewportState = &vp,
                      .pRasterizationState = &rs,
                      .pMultisampleState = &ms,
                      .pDepthStencilState = &ds,
                      .pColorBlendState = &cb,
                      .pDynamicState = &dyn,
                      .layout = *shadow_pipe_layout_,
                  }));
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    const char* name = "skin_shadow_vsm_back";
    if (mode == ShadowMode::LocalPcss) {
        name = cull_none ? "skin_shadow_pcss_none" : "skin_shadow_pcss_back";
    } else if (mode == ShadowMode::CsmDepth) {
        name = cull_none ? "skin_shadow_csm_none" : "skin_shadow_csm_back";
    } else if (cull_none) {
        name = "skin_shadow_vsm_none";
    }
    SetObjectName(dev, *pipe, name);
    const vk::Pipeline handle = *pipe;
    shadow_pipelines_.emplace(key, std::move(pipe));
    return handle;
}

bool VkGpuSkinningPass::EnsureShadowCutoutResources() {
    if (shadow_cutout_res_ready_) {
        return true;
    }
    if (shadow_cutout_res_failed_ || mode_ != GpuSkinningMode::Active || !bindless_ ||
        !bindless_->IsAvailable()) {
        return false;
    }
    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        shadow_cutout_res_failed_ = true;
        return false;
    }

    // Set 0: binding 0 = curr_skinned_vb (SSBO, VS), binding 1 = draw_descs (SSBO, VS).
    // Set 1: reserved empty layout (Character MV 16 B UBO compatibility, Vulkan §14.2.2).
    // Set 2: BindlessRegistry (FS).
    const std::array<vk::DescriptorSetLayoutBinding, 2> set0_bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eVertex},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eVertex},
    }};
    auto [r0, dsl0] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = static_cast<u32>(set0_bindings.size()),
        .pBindings = set0_bindings.data(),
    });
    auto [r1, dsl1] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = 0u,
        .pBindings = nullptr,
    });
    if (r0 != vk::Result::eSuccess || r1 != vk::Result::eSuccess) {
        shadow_cutout_res_failed_ = true;
        return false;
    }
    shadow_cutout_set0_dsl_ = std::move(dsl0);
    shadow_cutout_set1_empty_dsl_ = std::move(dsl1);

    const vk::DescriptorPoolSize pool_size{
        vk::DescriptorType::eStorageBuffer,
        2u * kGpuSkinningFramesInFlight,
    };
    auto [rpool, dpool] = dev.createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo{
        .maxSets = kGpuSkinningFramesInFlight + 1u,
        .poolSizeCount = 1u,
        .pPoolSizes = &pool_size,
    });
    if (rpool != vk::Result::eSuccess) {
        shadow_cutout_res_failed_ = true;
        return false;
    }
    shadow_cutout_desc_pool_ = std::move(dpool);

    std::array<vk::DescriptorSetLayout, kGpuSkinningFramesInFlight + 1u> alloc_layouts{};
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        alloc_layouts[i] = *shadow_cutout_set0_dsl_;
    }
    alloc_layouts[kGpuSkinningFramesInFlight] = *shadow_cutout_set1_empty_dsl_;
    std::array<vk::DescriptorSet, kGpuSkinningFramesInFlight + 1u> alloc_sets{};
    const vk::DescriptorSetAllocateInfo alloc_ci{
        .descriptorPool = *shadow_cutout_desc_pool_,
        .descriptorSetCount = static_cast<u32>(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    };
    if (dev.allocateDescriptorSets(&alloc_ci, alloc_sets.data()) != vk::Result::eSuccess) {
        shadow_cutout_res_failed_ = true;
        return false;
    }
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        shadow_cutout_ring_[i].set0 = alloc_sets[i];
    }
    shadow_cutout_set1_empty_set_ = alloc_sets[kGpuSkinningFramesInFlight];

    const std::array<vk::DescriptorSetLayout, 3> pipe_set_layouts{
        *shadow_cutout_set0_dsl_,
        *shadow_cutout_set1_empty_dsl_,
        bindless_->SetLayout(),
    };
    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0u,
        .size = sizeof(SkinShadowPushConstants),
    };
    auto [rpl, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
        .setLayoutCount = static_cast<u32>(pipe_set_layouts.size()),
        .pSetLayouts = pipe_set_layouts.data(),
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    });
    if (rpl != vk::Result::eSuccess) {
        shadow_cutout_res_failed_ = true;
        return false;
    }
    shadow_cutout_pipe_layout_ = std::move(pl);

    auto make_mod = [&](std::span<const u32> spv) -> vk::UniqueShaderModule {
        const vk::ShaderModule m = CompileSPV(spv, dev);
        return m ? vk::UniqueShaderModule{m, dev} : vk::UniqueShaderModule{};
    };
    shadow_cutout_vs_mod_ = make_mod(SKIN_SHADOW_CUTOUT_MDI_VERT);
    shadow_cutout_fs_csm_mod_ = make_mod(SKIN_SHADOW_CUTOUT_CSM_FRAG);
    shadow_cutout_fs_pcss_mod_ = make_mod(SKIN_SHADOW_CUTOUT_PCSS_FRAG);
    shadow_cutout_fs_vsm_mod_ = make_mod(SKIN_SHADOW_CUTOUT_VSM_FRAG);
    if (!shadow_cutout_vs_mod_ || !shadow_cutout_fs_csm_mod_ || !shadow_cutout_fs_pcss_mod_ ||
        !shadow_cutout_fs_vsm_mod_) {
        std::fprintf(stderr,
                     "[VkGpuSkinning][ERR] Failed to compile Skinned Cutout Shadow MDI shaders!\n");
        shadow_cutout_res_failed_ = true;
        return false;
    }

    const u64 descs_bytes = static_cast<u64>(kMaxGpuSkinShadowCutoutDrawsPerFrame) *
                            sizeof(GpuSkinShadowCutoutDrawDesc);
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        shadow_cutout_ring_[i].descs_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, descs_bytes, VideoCore::MemoryType::Stream, "GpuSkinShadowCutoutDescs");
        shadow_cutout_ring_[i].last_used_tick = 0u;
    }

    shadow_cutout_res_ready_ = true;
    return true;
}

vk::Pipeline VkGpuSkinningPass::GetOrCreateShadowCutoutPipeline(vk::Format color_fmt,
                                                                vk::Format depth_fmt,
                                                                bool has_stencil, ShadowMode mode,
                                                                bool cull_none) {
    if (!EnsureShadowCutoutResources()) {
        return VK_NULL_HANDLE;
    }
    const ShadowPipeKey key{
        .color_fmt = (mode == ShadowMode::CsmDepth) ? vk::Format::eUndefined : color_fmt,
        .depth_fmt = depth_fmt,
        .mode = static_cast<u8>(mode),
        .cull_none = static_cast<u8>(cull_none ? 1u : 0u),
        .has_stencil = static_cast<u8>(has_stencil ? 1u : 0u),
    };
    if (auto it = shadow_cutout_pipelines_.find(key); it != shadow_cutout_pipelines_.end()) {
        return *it->second;
    }

    const vk::Device dev = instance.GetDevice();
    const bool has_color = (mode != ShadowMode::CsmDepth);

    vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = has_color ? 1u : 0u,
        .pColorAttachmentFormats = has_color ? &color_fmt : nullptr,
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = has_stencil ? depth_fmt : vk::Format::eUndefined,
    };

    vk::ShaderModule fs_mod = *shadow_cutout_fs_vsm_mod_;
    if (mode == ShadowMode::CsmDepth) {
        fs_mod = *shadow_cutout_fs_csm_mod_;
    } else if (mode == ShadowMode::LocalPcss) {
        fs_mod = *shadow_cutout_fs_pcss_mod_;
    }
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *shadow_cutout_vs_mod_,
            .pName = "main",
        },
        {
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = fs_mod,
            .pName = "main",
        },
    }};

    // Zero vertex input bindings: VS pulls `pos` from `curr_skinned_vb` SSBO + `uv0` via BDA.
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineRasterizationStateCreateInfo rs{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .depthBiasEnable = (mode == ShadowMode::CsmDepth) ? VK_TRUE : VK_FALSE,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = vk::CompareOp::eLessOrEqual,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::ColorComponentFlags color_mask =
        (mode == ShadowMode::LocalPcss)
            ? vk::ColorComponentFlagBits::eR
            : (vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG);
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = color_mask,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = has_color ? 1u : 0u,
        .pAttachments = has_color ? &cb_att : nullptr,
    };
    const std::array<vk::DynamicState, 3> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
        vk::DynamicState::eDepthBias,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    auto pipe = Check<"skin shadow cutout mdi gfx pipe">(dev.createGraphicsPipelineUnique(
        vk_cache, {
                      .pNext = &rend,
                      .stageCount = static_cast<u32>(stages.size()),
                      .pStages = stages.data(),
                      .pVertexInputState = &vi,
                      .pInputAssemblyState = &ia,
                      .pViewportState = &vp,
                      .pRasterizationState = &rs,
                      .pMultisampleState = &ms,
                      .pDepthStencilState = &ds,
                      .pColorBlendState = &cb,
                      .pDynamicState = &dyn,
                      .layout = *shadow_cutout_pipe_layout_,
                  }));
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    const char* name = "skin_shadow_cutout_vsm_back";
    if (mode == ShadowMode::LocalPcss) {
        name = cull_none ? "skin_shadow_cutout_pcss_none" : "skin_shadow_cutout_pcss_back";
    } else if (mode == ShadowMode::CsmDepth) {
        name = cull_none ? "skin_shadow_cutout_csm_none" : "skin_shadow_cutout_csm_back";
    } else if (cull_none) {
        name = "skin_shadow_cutout_vsm_none";
    }
    SetObjectName(dev, *pipe, name);
    const vk::Pipeline handle = *pipe;
    shadow_cutout_pipelines_.emplace(key, std::move(pipe));
    return handle;
}

bool VkGpuSkinningPass::ExecuteShadowMdi(u64 snap_seq, u32 view_idx,
                                         VideoCore::Image* csm_live_img,
                                         VideoCore::Image* local_color_img, u32 local_color_layer,
                                         VideoCore::Image* local_depth_img, u32 local_depth_layer,
                                         bool is_pcss_mode) {
    // Note: check `mode_ == Active` (NOT live `Force Legacy`), so toggling `Force Legacy` mid-frame
    // never drops in-flight views whose legacy shadow draws were already skipped on CPU 1!
    if (mode_ != GpuSkinningMode::Active || !gpu_ready_ || !vb_pool_[curr_bank_]) {
        return false;
    }
    if (snap_seq == 0ULL || snap_seq != active_snap_seq_ ||
        view_idx >= active_shadow_views_.size()) {
        if (snap_seq != 0ULL) {
            ++stats_.sh_drop_seq;
            PublishTelemetry();
        }
        return false;
    }
    auto& rv = active_shadow_views_[view_idx];
    if (rv.executed || rv.draws.empty()) {
        return false;
    }
    if (!EnsureShadowBasePipelines()) {
        return false;
    }

    const GpuSkinShadowViewDesc& desc = rv.desc;
    const auto kind = static_cast<GpuSkinShadowViewKind>(desc.kind);
    const bool is_local = (kind == GpuSkinShadowViewKind::LocalShadow);
    const bool use_csm_dyn_atlas =
        (kind == GpuSkinShadowViewKind::CsmDynAtlas) && runtime.IsCsmDynamicRedirectActive() &&
        static_cast<bool>(runtime.CsmDynamicAtlasView());

    const auto pipe_reqs = ComputeGpuSkinShadowViewPipelineReqs(rv.draws, is_local);
    const bool has_back = pipe_reqs.need_back;
    const bool has_none = pipe_reqs.need_none;
    const bool has_opaque = has_back || has_none;
    const bool has_cut_back = pipe_reqs.need_cutout_back;
    const bool has_cut_none = pipe_reqs.need_cutout_none;
    const bool has_cutout = has_cut_back || has_cut_none;
    const u64 view_indices = pipe_reqs.total_indices;

    if (has_cutout && (!active_shadow_cutout_valid_ || !shadow_cutout_res_ready_ || !bindless_ ||
                       !bindless_->IsAvailable())) {
        return false;
    }

    vk::Viewport vp{};
    vk::Rect2D sc{};
    float db_const = 0.0f;
    float db_clamp = 0.0f;
    float db_slope = 0.0f;
    vk::Pipeline pipe_back{};
    vk::Pipeline pipe_none{};
    vk::Pipeline cutout_pipe_back{};
    vk::Pipeline cutout_pipe_none{};
    bool reuse_open_pass = false;

    if (is_local) {
        if (!local_color_img || !local_depth_img || !local_color_img->backing ||
            !local_depth_img->backing) {
            ++stats_.shadow_target_misses;
            return false;
        }
        const u32 dim = desc.viewport_dim;
        if (dim == 0u || local_color_img->info.size.width != dim ||
            local_color_img->info.size.height != dim || local_depth_img->info.size.width != dim ||
            local_depth_img->info.size.height != dim) {
            ++stats_.shadow_target_misses;
            return false;
        }

        const vk::Format color_fmt = local_color_img->backing->image.image_ci.format;
        const vk::Format depth_fmt = local_depth_img->backing->image.image_ci.format;
        const bool has_stencil =
            (local_depth_img->aspect_mask & vk::ImageAspectFlagBits::eStencil) !=
            vk::ImageAspectFlags{};
        const ShadowMode smode = is_pcss_mode ? ShadowMode::LocalPcss : ShadowMode::LocalVsm;
        if (has_back) {
            pipe_back = GetOrCreateShadowPipeline(color_fmt, depth_fmt, has_stencil, smode, false);
        }
        if (has_none) {
            pipe_none = GetOrCreateShadowPipeline(color_fmt, depth_fmt, has_stencil, smode, true);
        }
        if (has_cut_back) {
            cutout_pipe_back =
                GetOrCreateShadowCutoutPipeline(color_fmt, depth_fmt, has_stencil, smode, false);
        }
        if (has_cut_none) {
            cutout_pipe_none =
                GetOrCreateShadowCutoutPipeline(color_fmt, depth_fmt, has_stencil, smode, true);
        }
        if ((has_back && !pipe_back) || (has_none && !pipe_none) ||
            (has_cut_back && !cutout_pipe_back) || (has_cut_none && !cutout_pipe_none)) {
            return false;
        }

        const VideoCore::SubresourceRange color_range{
            .base = {.level = 0u, .layer = local_color_layer},
            .extent = {.levels = 1u, .layers = 1u},
        };
        const VideoCore::SubresourceRange depth_range{
            .base = {.level = 0u, .layer = local_depth_layer},
            .extent = {.levels = 1u, .layers = 1u},
        };
        VideoCore::ImageViewInfo color_vi{};
        color_vi.type = Gcn::ImageType::Color2D;
        color_vi.format = color_fmt;
        color_vi.range = color_range;
        const vk::ImageView color_view = *local_color_img->FindView(color_vi).image_view;

        VideoCore::ImageViewInfo depth_vi{};
        depth_vi.type = Gcn::ImageType::Color2D;
        depth_vi.format = depth_fmt;
        depth_vi.range = depth_range;
        depth_vi.is_storage = true; // Matches FindDepthTarget & VkShadowMdiPass 1:1
        const vk::ImageView depth_view = *local_depth_img->FindView(depth_vi).image_view;
        if (!color_view || !depth_view) {
            ++stats_.shadow_target_misses;
            return false;
        }

        const vk::ImageLayout depth_layout = has_stencil
                                                 ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                 : vk::ImageLayout::eDepthAttachmentOptimal;
        RenderState rs{};
        rs.color_attachments[0].image_view = color_view;
        rs.color_attachments[0].image_layout = vk::ImageLayout::eColorAttachmentOptimal;
        rs.color_attachments[0].is_clear = 0u;
        rs.depth_stencil_attachment.image_view = depth_view;
        rs.depth_stencil_attachment.image_layout = depth_layout;
        rs.depth_stencil_attachment.has_depth = true;
        rs.depth_stencil_attachment.depth_clear = false;
        rs.depth_stencil_attachment.has_stencil = has_stencil;
        rs.depth_stencil_attachment.stencil_clear = false;
        rs.width = static_cast<u16>(dim);
        rs.height = static_cast<u16>(dim);
        rs.num_layers = 1u;
        rs.num_color_attachments = 1u;
        rs.secondary_contents = 0u;

        const bool has_pending_c = local_color_img->backing->pending_clear.kind !=
                                   VideoCore::Image::BackingImage::PendingClear::Kind::None;
        const bool has_pending_d = local_depth_img->backing->pending_clear.kind !=
                                   VideoCore::Image::BackingImage::PendingClear::Kind::None;
        const bool c_in_layout =
            (local_color_img->GetSubresourceState(0u, local_color_layer).layout ==
             vk::ImageLayout::eColorAttachmentOptimal);
        const bool d_in_layout =
            (local_depth_img->GetSubresourceState(0u, local_depth_layer).layout == depth_layout);
        reuse_open_pass =
            !has_pending_c && !has_pending_d && c_in_layout && d_in_layout &&
            scheduler.IsRenderingWith(rs);

        if (!reuse_open_pass) {
            scheduler.EndRendering();
            bool fold_color_clear = false;
            std::array<u32, 4> color_clear_val{};
            if (auto& pc = local_color_img->backing->pending_clear;
                pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
                pc.base_level == 0u && pc.base_layer == local_color_layer &&
                pc.level_count == 1u && pc.layer_count == 1u) {
                fold_color_clear = true;
                color_clear_val = pc.color;
                pc = {};
            } else {
                runtime.FlushPendingClear(local_color_img);
            }
            bool fold_depth_clear = false;
            bool fold_stencil_clear = false;
            std::array<u32, 4> depth_clear_val{};
            if (auto& pc = local_depth_img->backing->pending_clear;
                pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil &&
                pc.base_level == 0u && pc.base_layer == local_depth_layer &&
                pc.level_count == 1u && pc.layer_count == 1u) {
                fold_depth_clear = (pc.ds_aspect_mask & 1u) != 0u;
                fold_stencil_clear = has_stencil && ((pc.ds_aspect_mask & 2u) != 0u);
                depth_clear_val[0] = std::bit_cast<u32>(pc.depth);
                depth_clear_val[1] = pc.stencil;
                pc = {};
            } else {
                runtime.FlushPendingClear(local_depth_img);
            }
            runtime.Transit(local_color_img, vk::ImageLayout::eColorAttachmentOptimal,
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                            vk::AccessFlagBits2::eColorAttachmentRead |
                                vk::AccessFlagBits2::eColorAttachmentWrite,
                            color_range);
            runtime.Transit(local_depth_img, depth_layout,
                            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits2::eLateFragmentTests,
                            vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                            depth_range);
            runtime.FlushImageBarriers();
            rs.color_attachments[0].clear_value = color_clear_val;
            rs.color_attachments[0].is_clear = fold_color_clear ? 1u : 0u;
            rs.depth_stencil_attachment.clear_value = depth_clear_val;
            rs.depth_stencil_attachment.depth_clear = fold_depth_clear;
            rs.depth_stencil_attachment.stencil_clear = fold_stencil_clear;
        }

        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            const u64 pkey = 0x9A730D10ULL + (is_pcss_mode ? 0ULL : 1ULL) +
                             (static_cast<u64>(dim) << 8u);
            auto lbl = [dim, is_pcss_mode] {
                return fmt::format("GpuSkinning:ShadowLocal ({}x{}, {}) [VULKAN-NATIVE]", dim, dim,
                                   is_pcss_mode ? "PCSS" : "VSM");
            };
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->MarkInline(pkey, std::move(lbl));
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->Mark(pkey, std::move(lbl));
            }
        } else {
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            }
        }
        if (!reuse_open_pass) {
            scheduler.BeginRendering(rs);
        }

        vp = vk::Viewport{0.0f, static_cast<float>(dim), static_cast<float>(dim),
                          -static_cast<float>(dim), 0.0f, 1.0f};
        sc = vk::Rect2D{{0, 0}, {dim, dim}};
    } else if (use_csm_dyn_atlas) {
        const u32 cascade_idx = desc.cascade_idx & 3u;
        const u32 host_w = runtime.CsmDynamicAtlasWidth();
        const u32 host_h = runtime.CsmDynamicAtlasHeight();
        const u32 qw = host_w >> 1u;
        const u32 qh = host_h >> 1u;
        if (qw == 0u || qh == 0u) {
            ++stats_.shadow_target_misses;
            return false;
        }
        const u32 qx = (cascade_idx & 1u) ? qw : 0u;
        const u32 qy = (cascade_idx >= 2u) ? qh : 0u;

        const vk::Format depth_fmt = vk::Format::eD32Sfloat;
        if (has_back) {
            pipe_back = GetOrCreateShadowPipeline(vk::Format::eUndefined, depth_fmt, false,
                                                  ShadowMode::CsmDepth, false);
        }
        if (has_none) {
            pipe_none = GetOrCreateShadowPipeline(vk::Format::eUndefined, depth_fmt, false,
                                                  ShadowMode::CsmDepth, true);
        }
        if (has_cut_back) {
            cutout_pipe_back = GetOrCreateShadowCutoutPipeline(
                vk::Format::eUndefined, depth_fmt, false, ShadowMode::CsmDepth, false);
        }
        if (has_cut_none) {
            cutout_pipe_none = GetOrCreateShadowCutoutPipeline(
                vk::Format::eUndefined, depth_fmt, false, ShadowMode::CsmDepth, true);
        }
        if ((has_back && !pipe_back) || (has_none && !pipe_none) ||
            (has_cut_back && !cutout_pipe_back) || (has_cut_none && !cutout_pipe_none)) {
            return false;
        }

        RenderState rs{};
        rs.depth_stencil_attachment.image_view = runtime.CsmDynamicAtlasView();
        rs.depth_stencil_attachment.image_layout = vk::ImageLayout::eDepthAttachmentOptimal;
        rs.depth_stencil_attachment.has_depth = true;
        rs.depth_stencil_attachment.depth_clear = false;
        rs.depth_stencil_attachment.has_stencil = false;
        rs.depth_stencil_attachment.stencil_clear = false;
        rs.width = static_cast<u16>(host_w);
        rs.height = static_cast<u16>(host_h);
        rs.num_layers = 1u;
        rs.num_color_attachments = 0u;
        rs.secondary_contents = 0u;

        reuse_open_pass = scheduler.IsRenderingWith(rs);
        if (!reuse_open_pass) {
            scheduler.EndRendering();
            runtime.TransitCsmDynamicForWrite();
        }
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            const u64 pkey =
                0x9A730D20ULL + (static_cast<u64>(cascade_idx) << 4u) + (static_cast<u64>(qw) << 8u);
            auto lbl = [cascade_idx, qw, qh] {
                return fmt::format("GpuSkinning:ShadowCsmDyn (Q{}, {}x{}) [VULKAN-NATIVE]",
                                   cascade_idx, qw, qh);
            };
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->MarkInline(pkey, std::move(lbl));
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->Mark(pkey, std::move(lbl));
            }
        } else {
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            }
        }
        if (!reuse_open_pass) {
            scheduler.BeginRendering(rs);
        }

        const float guest_w = static_cast<float>(
            std::max<u32>(csm_live_img ? csm_live_img->info.size.width : desc.viewport_dim, 1u));
        const float target_scale_x = static_cast<float>(host_w) / guest_w;
        bool db_en = (desc.depth_bias_slope != 0.0f || desc.depth_bias_const != 0.0f);
        db_const = desc.depth_bias_const;
        db_slope = desc.depth_bias_slope;
        ApplyCsmDepthBias(true, target_scale_x, true, db_en, db_const, db_clamp, db_slope);
        if (!instance.IsDepthBiasClampSupported()) {
            db_clamp = 0.0f;
        }
        vp = vk::Viewport{static_cast<float>(qx), static_cast<float>(qy + qh),
                          static_cast<float>(qw), -static_cast<float>(qh), 0.0f, 1.0f};
        sc = vk::Rect2D{{static_cast<s32>(qx), static_cast<s32>(qy)}, {qw, qh}};
    } else {
        // Directional CSM quadrant `0..3` in `live_csm_atlas` (or OOM fallback from CsmDynAtlas).
        const u32 cascade_idx = desc.cascade_idx & 3u;
        if (!csm_live_img || !csm_live_img->backing) {
            ++stats_.shadow_target_misses;
            return false;
        }
        const u32 host_w = csm_live_img->backing->image.image_ci.extent.width;
        const u32 host_h = csm_live_img->backing->image.image_ci.extent.height;
        const u32 qw = host_w >> 1u;
        const u32 qh = host_h >> 1u;
        if (qw == 0u || qh == 0u) {
            ++stats_.shadow_target_misses;
            return false;
        }
        const u32 qx = (cascade_idx & 1u) ? qw : 0u;
        const u32 qy = (cascade_idx >= 2u) ? qh : 0u;

        const vk::Format depth_fmt = csm_live_img->backing->image.image_ci.format;
        const bool has_stencil =
            (csm_live_img->aspect_mask & vk::ImageAspectFlagBits::eStencil) !=
            vk::ImageAspectFlags{};
        if (has_back) {
            pipe_back = GetOrCreateShadowPipeline(vk::Format::eUndefined, depth_fmt, has_stencil,
                                                  ShadowMode::CsmDepth, false);
        }
        if (has_none) {
            pipe_none = GetOrCreateShadowPipeline(vk::Format::eUndefined, depth_fmt, has_stencil,
                                                  ShadowMode::CsmDepth, true);
        }
        if (has_cut_back) {
            cutout_pipe_back = GetOrCreateShadowCutoutPipeline(
                vk::Format::eUndefined, depth_fmt, has_stencil, ShadowMode::CsmDepth, false);
        }
        if (has_cut_none) {
            cutout_pipe_none = GetOrCreateShadowCutoutPipeline(
                vk::Format::eUndefined, depth_fmt, has_stencil, ShadowMode::CsmDepth, true);
        }
        if ((has_back && !pipe_back) || (has_none && !pipe_none) ||
            (has_cut_back && !cutout_pipe_back) || (has_cut_none && !cutout_pipe_none)) {
            return false;
        }

        const VideoCore::SubresourceRange depth_range{
            .base = {.level = 0u, .layer = 0u},
            .extent = {.levels = 1u, .layers = 1u},
        };
        VideoCore::ImageViewInfo depth_vi{};
        depth_vi.type = Gcn::ImageType::Color2D;
        depth_vi.format = depth_fmt;
        depth_vi.range = depth_range;
        depth_vi.is_storage = true;
        const vk::ImageView depth_view = *csm_live_img->FindView(depth_vi).image_view;
        if (!depth_view) {
            ++stats_.shadow_target_misses;
            return false;
        }

        const vk::ImageLayout depth_layout = has_stencil
                                                 ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                 : vk::ImageLayout::eDepthAttachmentOptimal;
        RenderState rs{};
        rs.depth_stencil_attachment.image_view = depth_view;
        rs.depth_stencil_attachment.image_layout = depth_layout;
        rs.depth_stencil_attachment.has_depth = true;
        rs.depth_stencil_attachment.depth_clear = false;
        rs.depth_stencil_attachment.has_stencil = has_stencil;
        rs.depth_stencil_attachment.stencil_clear = false;
        rs.width = static_cast<u16>(host_w);
        rs.height = static_cast<u16>(host_h);
        rs.num_layers = 1u;
        rs.num_color_attachments = 0u;
        rs.secondary_contents = 0u;

        const bool has_pending_clear = csm_live_img->backing->pending_clear.kind !=
                                       VideoCore::Image::BackingImage::PendingClear::Kind::None;
        const bool already_in_layout =
            (csm_live_img->GetSubresourceState(0u, 0u).layout == depth_layout);
        reuse_open_pass = !has_pending_clear && already_in_layout && scheduler.IsRenderingWith(rs);

        if (!reuse_open_pass) {
            scheduler.EndRendering();
            runtime.FlushPendingClear(csm_live_img);
            runtime.Transit(csm_live_img, depth_layout,
                            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits2::eLateFragmentTests,
                            vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                            depth_range);
            runtime.FlushImageBarriers();
        }
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            const u64 pkey =
                0x9A730D30ULL + (static_cast<u64>(cascade_idx) << 4u) + (static_cast<u64>(qw) << 8u);
            auto lbl = [cascade_idx, qw, qh] {
                return fmt::format("GpuSkinning:ShadowCSM (Q{}, {}x{}) [VULKAN-NATIVE]",
                                   cascade_idx, qw, qh);
            };
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->MarkInline(pkey, std::move(lbl));
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
                prof->Mark(pkey, std::move(lbl));
            }
        } else {
            if (reuse_open_pass) {
                GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            } else {
                GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
            }
        }
        if (!reuse_open_pass) {
            scheduler.BeginRendering(rs);
        }

        const float guest_w = static_cast<float>(std::max<u32>(csm_live_img->info.size.width, 1u));
        const float target_scale_x = static_cast<float>(host_w) / guest_w;
        bool db_en = (desc.depth_bias_slope != 0.0f || desc.depth_bias_const != 0.0f);
        db_const = desc.depth_bias_const;
        db_slope = desc.depth_bias_slope;
        ApplyCsmDepthBias(true, target_scale_x, true, db_en, db_const, db_clamp, db_slope);
        if (!instance.IsDepthBiasClampSupported()) {
            db_clamp = 0.0f;
        }
        vp = vk::Viewport{static_cast<float>(qx), static_cast<float>(qy + qh),
                          static_cast<float>(qw), -static_cast<float>(qh), 0.0f, 1.0f};
        sc = vk::Rect2D{{static_cast<s32>(qx), static_cast<s32>(qy)}, {qw, qh}};
    }

    SkinShadowPushConstants pc{};
    std::memcpy(pc.vp_row0, desc.vp_row0, 16u);
    std::memcpy(pc.vp_row1, desc.vp_row1, 16u);
    std::memcpy(pc.vp_row2, desc.vp_row2, 16u);
    std::memcpy(pc.vp_row3, desc.vp_row3, 16u);
    std::memcpy(pc.eye_inv_far, desc.eye_inv_far, 16u);

    const vk::Buffer curr_vb = vb_pool_[curr_bank_]->Handle();
    const vk::PipelineLayout layout = *shadow_pipe_layout_;
    const vk::PipelineLayout cutout_layout =
        has_cutout ? *shadow_cutout_pipe_layout_ : vk::PipelineLayout{VK_NULL_HANDLE};
    const std::array<vk::DescriptorSet, 3> cutout_sets012 =
        has_cutout ? std::array<vk::DescriptorSet, 3>{
                         shadow_cutout_ring_[active_shadow_cutout_slot_].set0,
                         shadow_cutout_set1_empty_set_,
                         bindless_->DescriptorSet(),
                     }
                   : std::array<vk::DescriptorSet, 3>{};
    const u32 draw_count = static_cast<u32>(rv.draws.size());
    rv.executed = true;
    // Move draws by value into closure for 100% safety under threaded recording (`scheduler.h:311`).
    std::vector<ResolvedShadowDraw> owned_draws = std::move(rv.draws);

    scheduler.RecordCrumb({.name = "GpuSkinning:ShadowMDI"},
                          [=, draws = std::move(owned_draws)](vk::CommandBuffer cmdbuf) {
        cmdbuf.setViewport(0u, 1u, &vp);
        cmdbuf.setScissor(0u, 1u, &sc);
        cmdbuf.setDepthBias(db_const, db_clamp, db_slope);
        if (has_opaque) {
            const vk::DeviceSize zero_off = 0u;
            cmdbuf.bindVertexBuffers(0u, 1u, &curr_vb, &zero_off);
            cmdbuf.pushConstants(
                layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0u,
                sizeof(pc), &pc);
        }

        vk::Pipeline bound_pipe{VK_NULL_HANDLE};
        vk::Buffer bound_ib{VK_NULL_HANDLE};
        u64 bound_ib_off = ~0ULL;
        u8 bound_is_u32 = 255u;
        bool cutout_bound = false;

        for (const auto& d : draws) {
            if (d.is_cutout != 0u) {
                if (!cutout_bound) {
                    cutout_bound = true;
                    // Strictly bind Set 0 -> Set 1 -> Set 2 in ascending order (Vulkan §14.2.2).
                    cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, cutout_layout, 0u,
                                              cutout_sets012, {});
                    cmdbuf.pushConstants(
                        cutout_layout,
                        vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0u,
                        sizeof(pc), &pc);
                }
                const vk::Pipeline want_pipe = d.cull_none ? cutout_pipe_none : cutout_pipe_back;
                if (!want_pipe) [[unlikely]] {
                    continue;
                }
                if (want_pipe != bound_pipe) {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, want_pipe);
                    bound_pipe = want_pipe;
                }
                if (d.ib_handle != bound_ib || d.ib_offset != bound_ib_off ||
                    d.is_u32 != bound_is_u32) {
                    cmdbuf.bindIndexBuffer(d.ib_handle, d.ib_offset,
                                           d.is_u32 ? vk::IndexType::eUint32
                                                    : vk::IndexType::eUint16);
                    bound_ib = d.ib_handle;
                    bound_ib_off = d.ib_offset;
                    bound_is_u32 = d.is_u32;
                }
                // `vertexOffset = 0`: `gl_VertexIndex` indexes source VB0/VB1 directly, while
                // `dd.skinned_vtx_off + gl_VertexIndex` addresses `curr_skinned_vb`.
                cmdbuf.drawIndexed(d.index_count, 1u, d.first_index, 0, d.cutout_desc_idx);
                continue;
            }

            const vk::Pipeline want_pipe = d.cull_none ? pipe_none : pipe_back;
            if (!want_pipe) [[unlikely]] {
                continue;
            }
            if (want_pipe != bound_pipe) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, want_pipe);
                bound_pipe = want_pipe;
            }
            if (d.ib_handle != bound_ib || d.ib_offset != bound_ib_off ||
                d.is_u32 != bound_is_u32) {
                cmdbuf.bindIndexBuffer(d.ib_handle, d.ib_offset,
                                       d.is_u32 ? vk::IndexType::eUint32
                                                : vk::IndexType::eUint16);
                bound_ib = d.ib_handle;
                bound_ib_off = d.ib_offset;
                bound_is_u32 = d.is_u32;
            }
            cmdbuf.drawIndexed(d.index_count, 1u, d.first_index, d.vertex_offset, 0u);
            if (IsTorchHandleLocalShadowOverlay(is_local, d.cull_none, d.index_count))
                [[unlikely]] {
                // Exact parity with `LookupTorchHandleLocalShadowOverlay`: two-sided torch handle.
                if (pipe_none) {
                    if (bound_pipe != pipe_none) {
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe_none);
                        bound_pipe = pipe_none;
                    }
                    if (d.index_count == 3306u) {
                        cmdbuf.drawIndexed(96u, 1u, d.first_index + 864u, d.vertex_offset, 0u);
                        cmdbuf.drawIndexed(66u, 1u, d.first_index + 3240u, d.vertex_offset, 0u);
                    } else {
                        cmdbuf.drawIndexed(96u, 1u, d.first_index + 96u, d.vertex_offset, 0u);
                        cmdbuf.drawIndexed(66u, 1u, d.first_index + 642u, d.vertex_offset, 0u);
                    }
                }
            }
        }
    });

    // Leave RenderPass OPEN for following legacy shadow draws; invalidate dynamic state per
    // Invariant #5 and bump descriptor/push-constant epochs so legacy draws cleanly rebind.
    scheduler.GetDynamicState().Invalidate();
    scheduler.BumpDescriptorStateEpoch();

    const u64 cur_tick = scheduler.CurrentTick();
    if (has_cutout) {
        shadow_cutout_ring_[active_shadow_cutout_slot_].last_used_tick = cur_tick;
    }
    if (is_local) {
        local_color_img->gpu_write_tick = cur_tick;
        local_depth_img->gpu_write_tick = cur_tick;
    } else if (use_csm_dyn_atlas) {
        // CRITICAL: ensures `CsmDynamicOverlayReady()` is true even when 0 legacy draws remain!
        runtime.NoteCsmDynamicDraw();
    } else if (csm_live_img) {
        csm_live_img->gpu_write_tick = cur_tick;
    }

    ++stats_.shadow_mdi_views;
    stats_.shadow_mdi_draws += draw_count;
    stats_.shadow_mdi_cutout_draws += pipe_reqs.cutout_draws;
    stats_.shadow_mdi_indices += view_indices;
    PublishTelemetry();
    return true;
}

bool VkGpuSkinningPass::EnsureGbufResources() {
    if (gbuf_res_ready_) {
        return true;
    }
    if (gbuf_res_failed_ || mode_ != GpuSkinningMode::Active ||
        gbuf_mode_ != GpuSkinGbufMode::Active || !bindless_ || !bindless_->IsAvailable()) {
        return false;
    }

    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        gbuf_res_failed_ = true;
        return false;
    }

    // 1. Set 0 layout (8 bindings: curr_vb, prev_vb, draw_descs, entity_cbs, frame_ubo,
    //    env_paint_sampler, env_cubes[32], paint_texs[64]).
    const std::array<vk::DescriptorSetLayoutBinding, 8> set0_bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eVertex},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eVertex},
        {2u, vk::DescriptorType::eStorageBuffer, 1u,
         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eUniformBuffer, 1u,
         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {6u, vk::DescriptorType::eSampledImage, kMaxGpuSkinEnvCubeSlots,
         vk::ShaderStageFlagBits::eFragment},
        {7u, vk::DescriptorType::eSampledImage, kMaxGpuSkinPaintTexSlots,
         vk::ShaderStageFlagBits::eFragment},
    }};
    auto [r0, dsl0] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = static_cast<u32>(set0_bindings.size()),
        .pBindings = set0_bindings.data(),
    });
    auto [r1, dsl1] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = 0u,
        .pBindings = nullptr,
    });
    if (r0 != vk::Result::eSuccess || r1 != vk::Result::eSuccess) {
        gbuf_res_failed_ = true;
        return false;
    }
    gbuf_set0_dsl_ = std::move(dsl0);
    gbuf_set1_empty_dsl_ = std::move(dsl1);

    const std::array<vk::DescriptorPoolSize, 4> pool_sizes{{
        {vk::DescriptorType::eStorageBuffer, 4u * kGpuSkinningFramesInFlight},
        {vk::DescriptorType::eUniformBuffer, kGpuSkinningFramesInFlight + 1u},
        {vk::DescriptorType::eSampler, kGpuSkinningFramesInFlight},
        {vk::DescriptorType::eSampledImage,
         (kMaxGpuSkinEnvCubeSlots + kMaxGpuSkinPaintTexSlots) * kGpuSkinningFramesInFlight},
    }};
    auto [rpool, dpool] = dev.createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo{
        .maxSets = kGpuSkinningFramesInFlight + 1u,
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });
    if (rpool != vk::Result::eSuccess) {
        gbuf_res_failed_ = true;
        return false;
    }
    gbuf_desc_pool_ = std::move(dpool);

    // Allocate 1 empty Set 1 + `kGpuSkinningFramesInFlight` Set 0 ring descriptor sets.
    std::array<vk::DescriptorSetLayout, kGpuSkinningFramesInFlight + 1u> alloc_layouts{};
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        alloc_layouts[i] = *gbuf_set0_dsl_;
    }
    alloc_layouts[kGpuSkinningFramesInFlight] = *gbuf_set1_empty_dsl_;
    std::array<vk::DescriptorSet, kGpuSkinningFramesInFlight + 1u> alloc_sets{};
    const vk::DescriptorSetAllocateInfo alloc_ci{
        .descriptorPool = *gbuf_desc_pool_,
        .descriptorSetCount = static_cast<u32>(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    };
    if (dev.allocateDescriptorSets(&alloc_ci, alloc_sets.data()) != vk::Result::eSuccess) {
        gbuf_res_failed_ = true;
        return false;
    }
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        gbuf_ring_[i].set0 = alloc_sets[i];
    }
    gbuf_set1_empty_set_ = alloc_sets[kGpuSkinningFramesInFlight];

    // 2. Pipeline layout: Set 0 (ring) + Set 1 (reserved empty CharMV) + Set 2 (Bindless).
    const std::array<vk::DescriptorSetLayout, 3> pipe_set_layouts{
        *gbuf_set0_dsl_,
        *gbuf_set1_empty_dsl_,
        bindless_->SetLayout(),
    };
    auto [rpl, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
        .setLayoutCount = static_cast<u32>(pipe_set_layouts.size()),
        .pSetLayouts = pipe_set_layouts.data(),
        .pushConstantRangeCount = 0u,
        .pPushConstantRanges = nullptr,
    });
    if (rpl != vk::Result::eSuccess) {
        gbuf_res_failed_ = true;
        return false;
    }
    gbuf_pipe_layout_ = std::move(pl);

    // 3. Linear ClampToEdge sampler for dual EnvMap cubemaps & PaintTex.
    auto [rsmp, smp] = dev.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .mipLodBias = 0.0f,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0f,
        .compareEnable = VK_FALSE,
        .minLod = 0.0f,
        .maxLod = VK_LOD_CLAMP_NONE,
        .unnormalizedCoordinates = VK_FALSE,
    });
    if (rsmp != vk::Result::eSuccess) {
        gbuf_res_failed_ = true;
        return false;
    }
    gbuf_env_paint_sampler_ = std::move(smp);

    // 4. Permanent 1x1x6 black fallback cubemap + 1x1 PaintTex algebraic no-op textures.
    auto create_fallback_img = [&](VideoCore::HostImage& img, vk::UniqueImageView& view,
                                   u32 layers, vk::ImageViewType vtype) -> bool {
        img = VideoCore::HostImage(dev, instance.GetAllocator());
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent = vk::Extent3D{1u, 1u, 1u},
            .mipLevels = 1u,
            .arrayLayers = layers,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        auto [rv, iv] = dev.createImageViewUnique(vk::ImageViewCreateInfo{
            .image = img,
            .viewType = vtype,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, layers},
        });
        if (rv != vk::Result::eSuccess) {
            img.Destroy();
            return false;
        }
        view = std::move(iv);
        return true;
    };
    if (!create_fallback_img(gbuf_env_fallback_img_, gbuf_env_fallback_view_, 6u,
                             vk::ImageViewType::e2DArray) ||
        !create_fallback_img(gbuf_paint_alb_fallback_img_, gbuf_paint_alb_fallback_view_, 1u,
                             vk::ImageViewType::e2D) ||
        !create_fallback_img(gbuf_paint_spec_fallback_img_, gbuf_paint_spec_fallback_view_, 1u,
                             vk::ImageViewType::e2D)) {
        gbuf_res_failed_ = true;
        return false;
    }
    gbuf_fallbacks_initialized_ = false;

    // 5. Compile all 6 SPIR-V shader modules (base 6-MRT + MV 7-MRT `0xBF`).
    auto make_mod = [&](std::span<const u32> spv) -> vk::UniqueShaderModule {
        const vk::ShaderModule m = CompileSPV(spv, dev);
        return m ? vk::UniqueShaderModule{m, dev} : vk::UniqueShaderModule{};
    };
    gbuf_vs_mod_ = make_mod(SKIN_GBUF_MDI_VERT);
    gbuf_vs_mv_mod_ = make_mod(SKIN_GBUF_MDI_MV_VERT);
    gbuf_fs_op_mod_ = make_mod(SKIN_GBUF_MDI_OPAQUE_FRAG);
    gbuf_fs_op_mv_mod_ = make_mod(SKIN_GBUF_MDI_OPAQUE_MV_FRAG);
    gbuf_fs_cut_mod_ = make_mod(SKIN_GBUF_MDI_CUTOUT_FRAG);
    gbuf_fs_cut_mv_mod_ = make_mod(SKIN_GBUF_MDI_CUTOUT_MV_FRAG);
    if (!gbuf_vs_mod_ || !gbuf_vs_mv_mod_ || !gbuf_fs_op_mod_ || !gbuf_fs_op_mv_mod_ ||
        !gbuf_fs_cut_mod_ || !gbuf_fs_cut_mv_mod_) {
        std::fprintf(stderr, "[VkGpuSkinning][ERR] Failed to compile Skinned G-Buffer MDI shaders!\n");
        gbuf_res_failed_ = true;
        return false;
    }

    // 6. Per-frame-in-flight Stream ring buffers (~1.4 MiB total across 4 slots).
    const u64 draws_bytes =
        static_cast<u64>(kMaxGpuSkinGbufDrawsPerFrame) * sizeof(GpuSkinGbufDrawDesc);
    const u64 ents_bytes =
        static_cast<u64>(kMaxGpuSkinGbufEntitiesPerFrame) * sizeof(GpuSkinGbufEntityCb);
    const u64 ubo_bytes = 256ULL;
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        auto& gslot = gbuf_ring_[i];
        gslot.draws_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, draws_bytes, VideoCore::MemoryType::Stream, "GpuSkinGbufDrawDescs");
        gslot.entities_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, ents_bytes, VideoCore::MemoryType::Stream, "GpuSkinGbufEntityCbs");
        gslot.ubo_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, ubo_bytes, VideoCore::MemoryType::Stream, "GpuSkinGbufFrameUbo");
        gslot.last_used_tick = 0u;
        gslot.fallbacks_written = false;
        gslot.prev_env_count = 0u;
        gslot.prev_paint_count = 0u;
    }

    gbuf_res_ready_ = true;
    return true;
}

const VkGpuSkinningPass::GbufPipeSet* VkGpuSkinningPass::GetOrCreateGbufPipelines(
    const std::array<vk::Format, 6>& color_fmts, vk::Format depth_fmt, bool motion_mrt) {
    if (!EnsureGbufResources() || depth_fmt == vk::Format::eUndefined) {
        return nullptr;
    }
    const GbufPipeKey key{color_fmts, depth_fmt, motion_mrt};
    if (auto it = gbuf_pipelines_.find(key); it != gbuf_pipelines_.end()) {
        return &it->second;
    }

    const vk::Device dev = instance.GetDevice();
    const bool has_stencil = (depth_fmt == vk::Format::eD32SfloatS8Uint ||
                              depth_fmt == vk::Format::eD24UnormS8Uint ||
                              depth_fmt == vk::Format::eD16UnormS8Uint);
    std::array<u32, 6> base_fmts_raw{};
    for (u32 i = 0u; i < 6u; ++i) {
        base_fmts_raw[i] = static_cast<u32>(color_fmts[i]);
    }
    auto layout_spec = BuildGbufMdiAttachmentLayout(
        base_fmts_raw, motion_mrt, static_cast<u32>(vk::Format::eR32G32Uint));
    // CRITICAL: Unlike static world geometry (which leaves slot 7 masked), skinned characters
    // write deterministic per-vertex `RG32UI` Character Motion Vectors to slot 7 (`eR | eG`)!
    if (motion_mrt) {
        layout_spec.color_write_masks[7] = 0x3u;
    }
    std::array<vk::Format, 8> rendering_fmts{};
    for (u32 i = 0u; i < layout_spec.color_attachment_count; ++i) {
        rendering_fmts[i] = static_cast<vk::Format>(layout_spec.color_formats_raw[i]);
    }
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .colorAttachmentCount = layout_spec.color_attachment_count,
        .pColorAttachmentFormats = rendering_fmts.data(),
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = has_stencil ? depth_fmt : vk::Format::eUndefined,
    };

    // Zero vertex input bindings: `skin_gbuf_mdi.vert` pulls skinned attributes from SSBO + BDA.
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::StencilOpState stencil_op{
        .failOp = vk::StencilOp::eKeep,
        .passOp = vk::StencilOp::eReplace,
        .depthFailOp = vk::StencilOp::eKeep,
        .compareOp = vk::CompareOp::eAlways,
        .compareMask = 0xFFu,
        .writeMask = 0xFFu,
        .reference = 0x09u,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = vk::CompareOp::eLessOrEqual, // Forward-Z (clear = 1.0)
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = has_stencil ? VK_TRUE : VK_FALSE,
        .front = stencil_op,
        .back = stencil_op,
    };
    std::array<vk::PipelineColorBlendAttachmentState, 8> blend_atts{};
    for (u32 i = 0u; i < layout_spec.color_attachment_count; ++i) {
        const u8 mask = layout_spec.color_write_masks[i];
        vk::ColorComponentFlags vk_mask{};
        if (mask & 1u) vk_mask |= vk::ColorComponentFlagBits::eR;
        if (mask & 2u) vk_mask |= vk::ColorComponentFlagBits::eG;
        if (mask & 4u) vk_mask |= vk::ColorComponentFlagBits::eB;
        if (mask & 8u) vk_mask |= vk::ColorComponentFlagBits::eA;
        blend_atts[i] = {.blendEnable = VK_FALSE, .colorWriteMask = vk_mask};
    }
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = layout_spec.color_attachment_count,
        .pAttachments = blend_atts.data(),
    };
    const std::array<vk::DynamicState, 5> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
        vk::DynamicState::eStencilCompareMask,
        vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilReference,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    const vk::ShaderModule vs_mod = motion_mrt ? *gbuf_vs_mv_mod_ : *gbuf_vs_mod_;
    const vk::ShaderModule fs_op = motion_mrt ? *gbuf_fs_op_mv_mod_ : *gbuf_fs_op_mod_;
    const vk::ShaderModule fs_cut = motion_mrt ? *gbuf_fs_cut_mv_mod_ : *gbuf_fs_cut_mod_;

    auto build_one = [&](vk::ShaderModule fs_mod, bool cull_none,
                         const char* dbg_name) -> vk::UniquePipeline {
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {.stage = vk::ShaderStageFlagBits::eVertex, .module = vs_mod, .pName = "main"},
            {.stage = vk::ShaderStageFlagBits::eFragment, .module = fs_mod, .pName = "main"},
        }};
        const vk::PipelineRasterizationStateCreateInfo rs{
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
            .frontFace = vk::FrontFace::eCounterClockwise, // Y-flipped GCN viewport
            .depthBiasEnable = VK_FALSE,
            .lineWidth = 1.0f,
        };
        const vk::GraphicsPipelineCreateInfo ci{
            .pNext = &rendering_ci,
            .stageCount = static_cast<u32>(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pDepthStencilState = &ds,
            .pColorBlendState = &cb,
            .pDynamicState = &dyn,
            .layout = *gbuf_pipe_layout_,
        };
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [res, pipe] = dev.createGraphicsPipelineUnique(vk_cache, ci);
        if (res != vk::Result::eSuccess) {
            return {};
        }
        Vulkan::SetObjectName(dev, *pipe, dbg_name);
        return std::move(pipe);
    };

    GbufPipeSet set{};
    set.opaque_back = build_one(fs_op, false, "SkinGbufMdi_OpaqueIbl_CullBack");
    set.opaque_none = build_one(fs_op, true, "SkinGbufMdi_OpaqueIbl_CullNone");
    set.cutout_back = build_one(fs_cut, false, "SkinGbufMdi_CutoutIbl_CullBack");
    set.cutout_none = build_one(fs_cut, true, "SkinGbufMdi_CutoutIbl_CullNone");
    if (!set.opaque_back || !set.opaque_none || !set.cutout_back || !set.cutout_none) {
        std::fprintf(stderr, "[VkGpuSkinning][ERR] Failed to create Skinned G-Buffer MDI PSOs!\n");
        return nullptr;
    }
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    std::fprintf(stderr,
                 "[VkGpuSkinning] Compiled 4 native %s Skinned G-Buffer MDI PSOs "
                 "(OpaqueIbl/CutoutIbl x CullBack/CullNone | depth_fmt=%u stencil=%u)\n",
                 motion_mrt ? "7-MRT Motion (0xBF)" : "6-MRT (0x3F)",
                 static_cast<unsigned>(depth_fmt), has_stencil ? 1u : 0u);
    auto [it, _] = gbuf_pipelines_.emplace(key, std::move(set));
    return &it->second;
}

void VkGpuSkinningPass::ClearActiveGbufState() noexcept {
    active_gbuf_snap_seq_ = 0u;
    active_gbuf_executed_ = true;
    active_gbuf_entities_.clear();
    active_gbuf_draws_.clear();
    prev_gbuf_cam_valid_ = false;
    if (skin_bisect_was_enabled_ &&
        !BbSettings::Get().dbg_skin_gbuf_bisect_enable.load(std::memory_order_relaxed)) {
        ClearSkinGbufBisectState();
    }
}

VkGpuSkinningPass::PreparedGbufMdi VkGpuSkinningPass::PrepareGbufMdi(
    u64 snap_seq, const GbufMdiRenderTargets& render_targets,
    VideoCore::TextureCache& texture_cache) {
    PreparedGbufMdi prep{};
    auto& settings = BbSettings::Get();
    const bool bisect_on = settings.dbg_skin_gbuf_bisect_enable.load(std::memory_order_relaxed);
    if (!bisect_on && skin_bisect_was_enabled_) [[unlikely]] {
        ClearSkinGbufBisectState();
    }
    if (mode_ != GpuSkinningMode::Active || gbuf_mode_ != GpuSkinGbufMode::Active ||
        !render_targets.ready || !bindless_ || !bindless_->IsAvailable()) {
        return prep;
    }

    // Consume CPU-2 camera + PS CB9 + post-`0x2219540` live LightEnvTable `mat_id_u8`s.
    bool frame_found = false;
    GpuSkinGbufFrameSubmit fsub{};
    std::vector<u8> resolved_mat_ids;
    {
        std::scoped_lock lk(g_skin_gbuf_frame_ring_mutex);
        auto& slot = g_skin_gbuf_frame_ring[snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
        if (slot.valid && slot.seq == snap_seq) {
            fsub = slot.frame;
            resolved_mat_ids = std::move(slot.resolved_mat_ids);
            slot.valid = false;
            frame_found = true;
        }
    }

    if (snap_seq == 0ULL || active_gbuf_snap_seq_ != snap_seq) {
        if (!active_gbuf_draws_.empty()) {
            ++stats_.gb_drop_seq;
        }
        prev_gbuf_cam_valid_ = false;
        PublishTelemetry();
        return prep;
    }

    if (active_gbuf_draws_.empty()) {
        if (bisect_on) [[unlikely]] {
            const bool want_refresh =
                !skin_bisect_was_enabled_ ||
                settings.dbg_skin_gbuf_bisect_refresh.exchange(false, std::memory_order_acq_rel);
            skin_bisect_was_enabled_ = true;
            if (want_refresh) {
                skin_bisect_snapshot_keys_.clear();
                skin_bisect_published_lo_ = 0u;
                skin_bisect_published_hi_ = 0u;
                skin_bisect_range_refresh_ticks_ = 0u;
                skin_bisect_published_valid_ = false;
                PublishSkinGbufBisectInfoGlobal(SkinGbufBisectInfo{});
                PublishSkinGbufBisectRangeGlobal(SkinGbufBisectRangeSnapshot{});
            }
        }
        active_gbuf_executed_ = true;
        if (frame_found) {
            std::memcpy(prev_gbuf_vp_row0_, fsub.vp_row0, 16u);
            std::memcpy(prev_gbuf_vp_row1_, fsub.vp_row1, 16u);
            std::memcpy(prev_gbuf_vp_row2_, fsub.vp_row2, 16u);
            std::memcpy(prev_gbuf_vp_row3_, fsub.vp_row3, 16u);
            std::memcpy(prev_gbuf_eye_, fsub.eye_xyz, 12u);
            prev_gbuf_skin_frame_idx_ = skin_frame_idx_;
            prev_gbuf_cam_valid_ = true;
        }
        return prep;
    }

    if (!frame_found) {
        ++stats_.gb_drop_seq;
        active_gbuf_executed_ = true;
        prev_gbuf_cam_valid_ = false;
        PublishTelemetry();
        return prep;
    }

    if (!EnsureGpuResources() || !EnsureGbufResources()) {
        stats_.gb_drop_pipe += active_gbuf_draws_.size();
        active_gbuf_executed_ = true;
        PublishTelemetry();
        return prep;
    }

    const GbufPipeSet* pipes = GetOrCreateGbufPipelines(
        render_targets.color_formats, render_targets.depth_format, render_targets.motion_mrt);
    if (!pipes || !pipes->opaque_back || !pipes->opaque_none || !pipes->cutout_back ||
        !pipes->cutout_none) {
        stats_.gb_drop_pipe += active_gbuf_draws_.size();
        active_gbuf_executed_ = true;
        PublishTelemetry();
        return prep;
    }

    const vk::Buffer curr_vb = CurrSkinnedVb();
    const vk::Buffer prev_vb = PrevSkinnedVb();
    if (!curr_vb || !prev_vb) {
        stats_.gb_drop_vtx += active_gbuf_draws_.size();
        active_gbuf_executed_ = true;
        PublishTelemetry();
        return prep;
    }

    // 1. Resolve per-entity dual EnvMap cubemaps (slots 1..31; slot 0 = 1x1x6 black fallback)
    //    and PaintTex 2D render targets (slots 2..63; slot 0 = (0,0,0,1) alb, slot 1 = (0,0,0,0) spec).
    std::array<vk::DescriptorImageInfo, kMaxGpuSkinEnvCubeSlots> env_infos{};
    std::array<vk::DescriptorImageInfo, kMaxGpuSkinPaintTexSlots> paint_infos{};
    const vk::ImageView env_fb_view = *gbuf_env_fallback_view_;
    const vk::ImageView paint_alb_fb_view = *gbuf_paint_alb_fallback_view_;
    const vk::ImageView paint_spec_fb_view = *gbuf_paint_spec_fallback_view_;
    for (u32 i = 0u; i < kMaxGpuSkinEnvCubeSlots; ++i) {
        env_infos[i] = {VK_NULL_HANDLE, env_fb_view, vk::ImageLayout::eShaderReadOnlyOptimal};
    }
    paint_infos[0] = {VK_NULL_HANDLE, paint_alb_fb_view, vk::ImageLayout::eShaderReadOnlyOptimal};
    for (u32 i = 1u; i < kMaxGpuSkinPaintTexSlots; ++i) {
        paint_infos[i] = {VK_NULL_HANDLE, paint_spec_fb_view,
                          vk::ImageLayout::eShaderReadOnlyOptimal};
    }

    std::array<std::array<u32, 8>, kMaxGpuSkinEnvCubeSlots> env_keys{};
    std::array<u16, kMaxGpuSkinEnvCubeSlots> env_dims{};
    env_dims.fill(1u); // slot 0 = 1x1x6 black fallback
    u32 env_count = 1u; // slot 0 reserved for fallback
    std::array<std::array<u32, 8>, kMaxGpuSkinPaintTexSlots> paint_keys{};
    u32 paint_count = 2u; // slots 0, 1 reserved for alb/spec no-op fallbacks
    bool any_tex_transit = false;

    auto resolve_raw_tsharp = [&](const u32 raw[8], bool is_cube,
                                  u16* out_dim = nullptr) -> vk::ImageView {
        static_assert(static_cast<u32>(Gcn::CompSwizzle::Alpha) == 7u);
        Gcn::Image tsharp{};
        std::memcpy(&tsharp, raw, 32u);
        reinterpret_cast<u32*>(&tsharp)[7] = 0u;
        if (!tsharp.Valid() || tsharp.Address() == 0u ||
            tsharp.GetType() == Gcn::ImageType::Invalid || tsharp.IsMsaa()) {
            return VK_NULL_HANDLE;
        }
        if (!IsValidGcnCompSwizzle(static_cast<u32>(tsharp.dst_sel_x)) ||
            !IsValidGcnCompSwizzle(static_cast<u32>(tsharp.dst_sel_y)) ||
            !IsValidGcnCompSwizzle(static_cast<u32>(tsharp.dst_sel_z)) ||
            !IsValidGcnCompSwizzle(static_cast<u32>(tsharp.dst_sel_w))) {
            return VK_NULL_HANDLE;
        }
        if (GcnToVk::TrySurfaceFormat(tsharp.GetDataFmt(), tsharp.GetNumberFmt()) ==
            vk::Format::eUndefined) {
            return VK_NULL_HANDLE;
        }
        Shader::ImageResource res{};
        res.is_array = is_cube;
        VideoCore::TextureCache::ImageDesc desc{tsharp, res};
        if (desc.info.guest_address == 0u || desc.info.guest_size == 0u) {
            return VK_NULL_HANDLE;
        }
        const VideoCore::ImageId img_id = texture_cache.FindImage(desc);
        if (!img_id) {
            return VK_NULL_HANDLE;
        }
        VideoCore::Image& img = texture_cache.GetImage(img_id);
        VideoCore::ImageView& view = texture_cache.FindTexture(img_id, desc, nullptr, true);
        if (!view.image_view) {
            return VK_NULL_HANDLE;
        }
        const Gcn::ImageType expected_ty =
            is_cube ? Gcn::ImageType::Color2DArray : Gcn::ImageType::Color2D;
        if (view.info.type != expected_ty) {
            return VK_NULL_HANDLE;
        }
        if (runtime.Transit(&img, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eFragmentShader,
                            vk::AccessFlagBits2::eShaderSampledRead)) {
            any_tex_transit = true;
        }
        if (out_dim != nullptr) {
            const u32 mip_w = std::max<u32>(1u, img.info.size.width >> view.info.range.base.level);
            *out_dim = static_cast<u16>(std::clamp<u32>(mip_w, 1u, 16384u));
        }
        return *view.image_view;
    };

    auto intern_env = [&](const u32 raw[8], u8 has_flag) -> u16 {
        if (has_flag == 0u) {
            return 0u;
        }
        std::array<u32, 8> k{};
        std::memcpy(k.data(), raw, 32u);
        for (u32 i = 1u; i < env_count; ++i) {
            if (env_keys[i] == k) {
                return static_cast<u16>(i);
            }
        }
        if (env_count >= kMaxGpuSkinEnvCubeSlots) {
            ++stats_.gbuf_env_fb;
            return 0u;
        }
        u16 dim = 1u;
        const vk::ImageView iv = resolve_raw_tsharp(raw, /*is_cube=*/true, &dim);
        if (!iv) {
            ++stats_.gbuf_env_fb;
            return 0u;
        }
        ++stats_.gbuf_env_ok;
        const u32 slot = env_count++;
        env_keys[slot] = k;
        env_dims[slot] = dim;
        env_infos[slot].imageView = iv;
        return static_cast<u16>(slot);
    };

    auto intern_paint = [&](const u32 raw[8], u8 has_flag, u16 fallback_slot,
                            bool is_spec) -> u16 {
        if (has_flag == 0u) {
            return fallback_slot;
        }
        std::array<u32, 8> k{};
        std::memcpy(k.data(), raw, 32u);
        for (u32 i = 2u; i < paint_count; ++i) {
            if (paint_keys[i] == k) {
                return static_cast<u16>(i);
            }
        }
        if (paint_count >= kMaxGpuSkinPaintTexSlots) {
            ++stats_.gbuf_paint_fb;
            return fallback_slot;
        }
        const vk::ImageView iv = resolve_raw_tsharp(raw, /*is_cube=*/false);
        if (!iv) {
            ++stats_.gbuf_paint_fb;
            return fallback_slot;
        }
        if (is_spec) {
            ++stats_.gbuf_paint_spec_ok;
        } else {
            ++stats_.gbuf_paint_alb_ok;
        }
        const u32 slot = paint_count++;
        paint_keys[slot] = k;
        paint_infos[slot].imageView = iv;
        return static_cast<u16>(slot);
    };

    const u32 ent_count = std::min<u32>(static_cast<u32>(active_gbuf_entities_.size()),
                                        kMaxGpuSkinGbufEntitiesPerFrame);
    const u32 draw_count =
        std::min<u32>(static_cast<u32>(active_gbuf_draws_.size()), kMaxGpuSkinGbufDrawsPerFrame);

    std::vector<u32> ent_env_pairs(ent_count, 0u);
    std::vector<u32> ent_paint_pairs(
        static_cast<std::size_t>(ent_count) * kMaxGpuSkinPaintSlotsPerEntity,
        kGpuSkinPaintNoopPair);
    std::vector<GpuSkinGbufEntityCb> gpu_ents(ent_count);
    for (u32 e = 0u; e < ent_count; ++e) {
        const GpuSkinGbufCpuEntity& ce = active_gbuf_entities_[e];
        const u16 e0 = intern_env(ce.env0_tsharp, ce.has_env0);
        const u16 e1 = intern_env(ce.env1_tsharp, ce.has_env1);
        ent_env_pairs[e] = static_cast<u32>(e0) | (static_cast<u32>(e1) << 16u);
        for (u32 s = 0u; s < kMaxGpuSkinPaintSlotsPerEntity; ++s) {
            const u16 pa = intern_paint(ce.paint_alb_tsharp[s], ce.has_paint_alb[s], 0u, false);
            const u16 ps = intern_paint(ce.paint_spec_tsharp[s], ce.has_paint_spec[s], 1u, true);
            ent_paint_pairs[static_cast<std::size_t>(e) * kMaxGpuSkinPaintSlotsPerEntity + s] =
                static_cast<u32>(pa) | (static_cast<u32>(ps) << 16u);
        }

        GpuSkinGbufEntityCb& ge = gpu_ents[e];
        std::memcpy(ge.sh_r, ce.sh_r, 16u);
        std::memcpy(ge.sh_g, ce.sh_g, 16u);
        std::memcpy(ge.sh_b, ce.sh_b, 16u);
        std::memcpy(ge.env_w, ce.env_w, 16u);
        ge.blood_alpha_rt1z_dith[0] = 0.0f;
        ge.blood_alpha_rt1z_dith[1] = ce.inst_alpha;
        ge.blood_alpha_rt1z_dith[2] = ce.rt1_z;
        ge.blood_alpha_rt1z_dith[3] = 0.0f;
        ge.mat_id_u8 = (e < resolved_mat_ids.size()) ? static_cast<u32>(resolved_mat_ids[e])
                                                     : (ce.fallback_mat_id_u8 & 0xFFu);
        ge.stencil_ref = 0x09u;
        ge.flags = 0u;
        ge.env_dims_packed =
            static_cast<u32>(env_dims[e0]) | (static_cast<u32>(env_dims[e1]) << 16u);
    }

    if (any_tex_transit) {
        runtime.FlushImageBarriers();
    }

    // 2. Acquire per-frame-in-flight Set 0 ring slot (safe before vkUpdateDescriptorSets).
    const u32 gslot_idx = gbuf_ring_cursor_ % kGpuSkinningFramesInFlight;
    GbufRingSlot& gslot = gbuf_ring_[gslot_idx];
    gbuf_ring_cursor_ = (gbuf_ring_cursor_ + 1u) % kGpuSkinningFramesInFlight;
    if (gslot.last_used_tick != 0u && !scheduler.IsFree(gslot.last_used_tick)) {
        ++stats_.ring_waits;
        scheduler.Wait(gslot.last_used_tick);
    }

    // 3. Upload Entity CBs, Draw Descs, and Frame UBO.
    const u64 ents_bytes = static_cast<u64>(ent_count) * sizeof(GpuSkinGbufEntityCb);
    if (ents_bytes > 0u) {
        std::memcpy(gslot.entities_buf->mapped_data.data(), gpu_ents.data(), ents_bytes);
        gslot.entities_buf->Flush(0u, ents_bytes);
    }

    const bool bypass_paint = settings.dbg_bypass_paint_tex.load(std::memory_order_relaxed);
    u32 bisect_total_vis = 0u;
    int bisect_raw_min = 0;
    int bisect_raw_max = 0;
    bool bisect_range_active = false;
    u32 bisect_lo = 0u;
    u32 bisect_hi = 0u;
    u32 bisect_take = 0u;
    std::array<s32, kMaxSkinGbufBisectRangeDraws> bisect_match_di{};
    std::array<u32, kMaxSkinGbufBisectRangeDraws> bisect_match_paint_pair{};
    std::array<float, kMaxSkinGbufBisectRangeDraws> bisect_match_blood{};
    std::vector<GpuSkinGbufPinEntry> bisect_active_pins;
    if (bisect_on) [[unlikely]] {
        if (GetSkinGbufPinCountGlobal() > 0u) {
            bisect_active_pins = SnapshotSkinGbufPinsGlobal();
        }
        const bool want_refresh =
            !skin_bisect_was_enabled_ ||
            settings.dbg_skin_gbuf_bisect_refresh.exchange(false, std::memory_order_acq_rel);
        skin_bisect_was_enabled_ = true;
        if (want_refresh) {
            skin_bisect_snapshot_keys_.clear();
            skin_bisect_snapshot_keys_.reserve(draw_count);
            for (u32 di = 0u; di < draw_count; ++di) {
                skin_bisect_snapshot_keys_.push_back(active_gbuf_draws_[di].bisect_key);
            }
            std::sort(skin_bisect_snapshot_keys_.begin(), skin_bisect_snapshot_keys_.end(),
                      GpuSkinGbufBisectKeyLess);
            skin_bisect_snapshot_keys_.erase(
                std::unique(skin_bisect_snapshot_keys_.begin(), skin_bisect_snapshot_keys_.end()),
                skin_bisect_snapshot_keys_.end());
            skin_bisect_published_lo_ = 0u;
            skin_bisect_published_hi_ = 0u;
            skin_bisect_range_refresh_ticks_ = 0u;
            skin_bisect_published_valid_ = false;
            SkinGbufBisectInfo hdr{};
            hdr.total_visible = static_cast<u32>(skin_bisect_snapshot_keys_.size());
            PublishSkinGbufBisectInfoGlobal(hdr);
            SkinGbufBisectRangeSnapshot empty_rng{};
            empty_rng.total_visible = hdr.total_visible;
            PublishSkinGbufBisectRangeGlobal(std::move(empty_rng));
        }
        bisect_total_vis = static_cast<u32>(skin_bisect_snapshot_keys_.size());
        bisect_raw_min = settings.dbg_skin_gbuf_bisect_min.load(std::memory_order_relaxed);
        bisect_raw_max = settings.dbg_skin_gbuf_bisect_max.load(std::memory_order_relaxed);
        bisect_range_active =
            (bisect_total_vis > 0u && bisect_raw_min >= 1 && bisect_raw_max >= bisect_raw_min);
        if (bisect_range_active) {
            bisect_lo = std::clamp<u32>(static_cast<u32>(bisect_raw_min), 1u, bisect_total_vis);
            bisect_hi = std::clamp<u32>(static_cast<u32>(bisect_raw_max), bisect_lo, bisect_total_vis);
            bisect_take = std::min<u32>((bisect_hi - bisect_lo) + 1u, kMaxSkinGbufBisectRangeDraws);
            bisect_match_di.fill(-1);
            bisect_match_paint_pair.fill(kGpuSkinPaintNoopPair);
            bisect_match_blood.fill(0.0f);
        }
    }

    u64 frame_indices = 0u;
    auto* dst_descs =
        reinterpret_cast<GpuSkinGbufDrawDesc*>(gslot.draws_buf->mapped_data.data());
    for (u32 di = 0u; di < draw_count; ++di) {
        GpuSkinGbufDrawDesc dd = active_gbuf_draws_[di].gpu_desc;
        if (dd.entity_cb_idx < ent_count) {
            dd.env_cube_pair = ent_env_pairs[dd.entity_cb_idx];
            dd.paint_tex_pair = ResolveGpuSkinPaintPairForSlot(
                &ent_paint_pairs[static_cast<std::size_t>(dd.entity_cb_idx) *
                                 kMaxGpuSkinPaintSlotsPerEntity],
                active_gbuf_draws_[di].paint_slot_idx);
        }
        const u32 resolved_paint_pair = dd.paint_tex_pair;
        const float orig_blood_amount = dd.blood_amount;
        ApplyGpuSkinPaintTexBypass(dd, bypass_paint);
        dst_descs[di] = dd;
        if (bisect_on) [[unlikely]] {
            const u32 ord = FindGpuSkinGbufBisectOrdinal(skin_bisect_snapshot_keys_,
                                                         active_gbuf_draws_[di].bisect_key);
            const bool skip_this =
                ShouldSkipGpuSkinGbufBisectOrdinal(ord, bisect_total_vis, bisect_raw_min,
                                                   bisect_raw_max) ||
                (!bisect_active_pins.empty() &&
                 IsGpuSkinGbufKeyPinned(bisect_active_pins.data(), bisect_active_pins.size(),
                                        active_gbuf_draws_[di].bisect_key));
            active_gbuf_draws_[di].bisect_skip = skip_this ? 1u : 0u;
            if (bisect_range_active && ord >= bisect_lo && ord < bisect_lo + bisect_take) {
                const u32 off = ord - bisect_lo;
                if (bisect_match_di[off] < 0) {
                    bisect_match_di[off] = static_cast<s32>(di);
                    bisect_match_paint_pair[off] = resolved_paint_pair;
                    bisect_match_blood[off] = orig_blood_amount;
                }
            }
            if (!skip_this) {
                frame_indices += dd.index_count;
            }
        } else {
            frame_indices += dd.index_count;
        }
    }
    if (bisect_on) [[unlikely]] {
        auto build_for_off = [&](u32 off) -> SkinGbufBisectInfo {
            const u32 ord = bisect_lo + off;
            const GpuSkinGbufBisectKey& key = skin_bisect_snapshot_keys_[ord - 1u];
            const s32 mdi = bisect_match_di[off];
            if (mdi >= 0) {
                const ResolvedGbufDraw& rd = active_gbuf_draws_[static_cast<u32>(mdi)];
                const bool ent_ok = (rd.gpu_desc.entity_cb_idx < ent_count);
                const GpuSkinGbufEntityCb* ent_cb =
                    ent_ok ? &gpu_ents[rd.gpu_desc.entity_cb_idx] : nullptr;
                const GpuSkinGbufCpuEntity* cpu_ent =
                    ent_ok ? &active_gbuf_entities_[rd.gpu_desc.entity_cb_idx] : nullptr;
                const u32 env_pair = ent_ok ? ent_env_pairs[rd.gpu_desc.entity_cb_idx] : 0u;
                const u32 e0_slot = env_pair & 0xFFFFu;
                const u32 e1_slot = (env_pair >> 16u) & 0xFFFFu;
                const u64 e0_iv = (e0_slot < kMaxGpuSkinEnvCubeSlots)
                                      ? reinterpret_cast<u64>(static_cast<VkImageView>(
                                            env_infos[e0_slot].imageView))
                                      : 0u;
                const u64 e1_iv = (e1_slot < kMaxGpuSkinEnvCubeSlots)
                                      ? reinterpret_cast<u64>(static_cast<VkImageView>(
                                            env_infos[e1_slot].imageView))
                                      : 0u;
                return BuildSkinGbufBisectInfo(ord, bisect_total_vis, key, &rd, ent_cb, cpu_ent,
                                               env_pair, e0_iv, e1_iv, fsub.eye_xyz,
                                               fsub.global_spec_scale,
                                               render_targets.mip_lod_bias,
                                               bisect_match_paint_pair[off],
                                               bisect_match_blood[off], bypass_paint,
                                               texture_cache);
            }
            return BuildSkinGbufBisectInfo(ord, bisect_total_vis, key, nullptr, nullptr, nullptr,
                                           0u, 0u, 0u, fsub.eye_xyz, fsub.global_spec_scale,
                                           render_targets.mip_lod_bias, kGpuSkinPaintNoopPair, 0.0f,
                                           bypass_paint, texture_cache);
        };
        if (bisect_range_active) {
            if (bisect_lo == bisect_hi) {
                const SkinGbufBisectInfo info = build_for_off(0u);
                PublishSkinGbufBisectInfoGlobal(info);
                SkinGbufBisectRangeSnapshot rng{};
                rng.total_visible = bisect_total_vis;
                rng.range_min = bisect_lo;
                rng.range_max = bisect_hi;
                rng.draws.push_back(info);
                PublishSkinGbufBisectRangeGlobal(std::move(rng));
                skin_bisect_published_lo_ = bisect_lo;
                skin_bisect_published_hi_ = bisect_hi;
                skin_bisect_published_valid_ = true;
            } else {
                if (skin_bisect_published_valid_) {
                    SkinGbufBisectInfo hdr{};
                    hdr.total_visible = bisect_total_vis;
                    PublishSkinGbufBisectInfoGlobal(hdr);
                    skin_bisect_published_valid_ = false;
                }
                const bool range_changed =
                    (bisect_lo != skin_bisect_published_lo_ ||
                     bisect_hi != skin_bisect_published_hi_);
                if (range_changed || (++skin_bisect_range_refresh_ticks_ >= 30u)) {
                    skin_bisect_range_refresh_ticks_ = 0u;
                    skin_bisect_published_lo_ = bisect_lo;
                    skin_bisect_published_hi_ = bisect_hi;
                    const u32 span = (bisect_hi - bisect_lo) + 1u;
                    SkinGbufBisectRangeSnapshot rng{};
                    rng.total_visible = bisect_total_vis;
                    rng.range_min = bisect_lo;
                    rng.range_max = bisect_hi;
                    rng.truncated = (span > kMaxSkinGbufBisectRangeDraws);
                    rng.draws.reserve(bisect_take);
                    for (u32 off = 0u; off < bisect_take; ++off) {
                        rng.draws.push_back(build_for_off(off));
                    }
                    PublishSkinGbufBisectRangeGlobal(std::move(rng));
                }
            }
        } else if (skin_bisect_published_valid_ || skin_bisect_published_lo_ != 0u ||
                   skin_bisect_published_hi_ != 0u) {
            SkinGbufBisectInfo hdr{};
            hdr.total_visible = bisect_total_vis;
            PublishSkinGbufBisectInfoGlobal(hdr);
            SkinGbufBisectRangeSnapshot empty_rng{};
            empty_rng.total_visible = bisect_total_vis;
            PublishSkinGbufBisectRangeGlobal(std::move(empty_rng));
            skin_bisect_published_lo_ = 0u;
            skin_bisect_published_hi_ = 0u;
            skin_bisect_range_refresh_ticks_ = 0u;
            skin_bisect_published_valid_ = false;
        }
    }
    const u64 draws_bytes = static_cast<u64>(draw_count) * sizeof(GpuSkinGbufDrawDesc);
    gslot.draws_buf->Flush(0u, draws_bytes);

    if (BbDrawBisect::g_frame_pass_dump_active.load(std::memory_order_relaxed)) [[unlikely]] {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "draw_count=%u ent_count=%u", draw_count, ent_count);
        BbDrawBisect::RecordFramePassEvent("SKIN_GBUF_MDI", buf);
    }

    if (BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed)) [[unlikely]] {
        std::vector<std::string> real_lines;
        std::vector<std::string> info_lines;
        static constexpr const char* kSkinTexNames[4] = {"Diff0", "Norm0", "Spec0", "Shin0"};
        for (u32 di = 0u; di < draw_count; ++di) {
            const ResolvedGbufDraw& rd = active_gbuf_draws_[di];
            const bool ent_ok = (rd.gpu_desc.entity_cb_idx < ent_count);
            const GpuSkinGbufEntityCb* ent_cb =
                ent_ok ? &gpu_ents[rd.gpu_desc.entity_cb_idx] : nullptr;
            const GpuSkinGbufCpuEntity* cpu_ent =
                ent_ok ? &active_gbuf_entities_[rd.gpu_desc.entity_cb_idx] : nullptr;
            const u32 env_pair = ent_ok ? ent_env_pairs[rd.gpu_desc.entity_cb_idx] : 0u;
            const u32 e0_slot = env_pair & 0xFFFFu;
            const u32 e1_slot = (env_pair >> 16u) & 0xFFFFu;
            const u64 e0_iv = (e0_slot < kMaxGpuSkinEnvCubeSlots)
                                  ? reinterpret_cast<u64>(
                                        static_cast<VkImageView>(env_infos[e0_slot].imageView))
                                  : 0u;
            const u64 e1_iv = (e1_slot < kMaxGpuSkinEnvCubeSlots)
                                  ? reinterpret_cast<u64>(
                                        static_cast<VkImageView>(env_infos[e1_slot].imageView))
                                  : 0u;
            const auto info = BuildSkinGbufBisectInfo(
                di + 1u, draw_count, rd.bisect_key, &rd, ent_cb, cpu_ent, env_pair, e0_iv, e1_iv,
                fsub.eye_xyz, fsub.global_spec_scale, render_targets.mip_lod_bias,
                rd.gpu_desc.paint_tex_pair, rd.gpu_desc.blood_amount, bypass_paint, texture_cache);
            for (u32 ti = 0u; ti < 4u; ++ti) {
                const auto& t = info.mat_tex[ti];
                if (t.slot == 0xFFFFu ||
                    (t.slot < kBindlessReservedTextureSlots && t.guest_va == 0u)) {
                    continue;
                }
                const bool bad_live = (t.live == 0u);
                const bool bad_rt = (t.is_gpu_rt != 0u);
                const bool bad_lk = (t.lookup_slot != 0xFFFFu && t.lookup_slot != t.slot);
                const bool bad_view = (t.view_match == 0u);
                if (!bad_live && !bad_rt && !bad_lk && !bad_view) {
                    continue;
                }
                char line[384];
                const bool is_info_only =
                    (!bad_live && !bad_rt && !bad_lk && bad_view && t.same_backing != 0u);
                std::snprintf(
                    line, sizeof(line),
                    "[SkinMDI %s] #%u model=0x%llx mesh=%u idx=%u mat=%u %s "
                    "slot=%u va=0x%llx %ux%u fmt=%u srgb=%u live=%u rt=%u lk=%u(d=%u) "
                    "tc_n=%u view=%s same_img=%u",
                    is_info_only ? "INFO" : "REAL", di + 1u,
                    static_cast<unsigned long long>(info.model_ins_ptr), info.mesh_idx,
                    info.index_count, info.mat_id, kSkinTexNames[ti], unsigned(t.slot),
                    static_cast<unsigned long long>(t.guest_va), t.width, t.height, t.vk_format,
                    unsigned(t.is_srgb), unsigned(t.live), unsigned(t.is_gpu_rt),
                    unsigned(t.lookup_slot), unsigned(t.lookup_depth), unsigned(t.cache_overlaps),
                    (t.view_match == 0u) ? "MISMATCH" : ((t.view_match == 1u) ? "EQ" : "NA"),
                    unsigned(t.same_backing));
                if (is_info_only) {
                    info_lines.emplace_back(line);
                } else {
                    real_lines.emplace_back(line);
                }
            }
        }
        BbDrawBisect::RecordMismatchScanSkinMdi(draw_count, std::move(real_lines),
                                                std::move(info_lines));
    }

    // Consecutive-frame + teleport guard (< 50 m eye jump) for Character Motion Vectors.
    const float edx = fsub.eye_xyz[0] - prev_gbuf_eye_[0];
    const float edy = fsub.eye_xyz[1] - prev_gbuf_eye_[1];
    const float edz = fsub.eye_xyz[2] - prev_gbuf_eye_[2];
    const float eye_jump_sq = edx * edx + edy * edy + edz * edz;
    const bool prev_cam_ok =
        prev_gbuf_cam_valid_ && (prev_gbuf_skin_frame_idx_ + 1ULL == skin_frame_idx_) &&
        (eye_jump_sq < 2500.0f);

    GpuSkinGbufFrameUbo ubo{};
    std::memcpy(ubo.cur_vp_row0, fsub.vp_row0, 16u);
    std::memcpy(ubo.cur_vp_row1, fsub.vp_row1, 16u);
    std::memcpy(ubo.cur_vp_row2, fsub.vp_row2, 16u);
    std::memcpy(ubo.cur_vp_row3, fsub.vp_row3, 16u);
    if (prev_cam_ok) {
        std::memcpy(ubo.prev_vp_row0, prev_gbuf_vp_row0_, 16u);
        std::memcpy(ubo.prev_vp_row1, prev_gbuf_vp_row1_, 16u);
        std::memcpy(ubo.prev_vp_row2, prev_gbuf_vp_row2_, 16u);
        std::memcpy(ubo.prev_vp_row3, prev_gbuf_vp_row3_, 16u);
        ubo.prev_eye_valid[0] = prev_gbuf_eye_[0];
        ubo.prev_eye_valid[1] = prev_gbuf_eye_[1];
        ubo.prev_eye_valid[2] = prev_gbuf_eye_[2];
        ubo.prev_eye_valid[3] = 1.0f;
    } else {
        std::memcpy(ubo.prev_vp_row0, fsub.vp_row0, 16u);
        std::memcpy(ubo.prev_vp_row1, fsub.vp_row1, 16u);
        std::memcpy(ubo.prev_vp_row2, fsub.vp_row2, 16u);
        std::memcpy(ubo.prev_vp_row3, fsub.vp_row3, 16u);
        ubo.prev_eye_valid[0] = fsub.eye_xyz[0];
        ubo.prev_eye_valid[1] = fsub.eye_xyz[1];
        ubo.prev_eye_valid[2] = fsub.eye_xyz[2];
        ubo.prev_eye_valid[3] = 0.0f;
    }
    ubo.cur_eye_spec[0] = fsub.eye_xyz[0];
    ubo.cur_eye_spec[1] = fsub.eye_xyz[1];
    ubo.cur_eye_spec[2] = fsub.eye_xyz[2];
    ubo.cur_eye_spec[3] =
        (std::isfinite(fsub.global_spec_scale) && fsub.global_spec_scale >= 0.0f)
            ? fsub.global_spec_scale
            : 1.0f;
    const u32 w = render_targets.width;
    const u32 h = render_targets.height;
    ubo.screen_lod_mv[0] = static_cast<float>(w) * 0.5f;
    ubo.screen_lod_mv[1] = -static_cast<float>(h) * 0.5f; // GCN Y-flipped viewport
    // Raw `mip_lod_bias` in `.z` and `exp2(mip_lod_bias)` gradient scale in `.w` (`1.0f` at
    // native, `< 1.0f` when DLSS/FSR/XeSS is active) for uniform-CF `textureGrad` (#105).
    const float mip_bias = render_targets.mip_lod_bias;
    ubo.screen_lod_mv[2] = mip_bias;
    ubo.screen_lod_mv[3] =
        (std::isfinite(mip_bias) && mip_bias != 0.0f) ? std::exp2(mip_bias) : 1.0f;
    std::memcpy(gslot.ubo_buf->mapped_data.data(), &ubo, sizeof(ubo));
    gslot.ubo_buf->Flush(0u, sizeof(ubo));

    // 4. Update Set 0 ring descriptor set BEFORE recording / BeginRendering.
    //    B3-3: On first use of each ring slot, initialize all 8 bindings (incl. 32 env & 64 paint
    //    fallback descriptors). On subsequent frames, update ONLY ping-pong VBs (bindings 0..1)
    //    plus the active `[1..max(env_count, prev_env_count))` and `[2..max(paint_count,
    //    prev_paint_count))` descriptor slices (~4-8 descriptors instead of 102/frame!).
    const vk::Device dev = instance.GetDevice();
    const vk::DescriptorBufferInfo bi_curr{curr_vb, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo bi_prev{prev_vb, 0u, VK_WHOLE_SIZE};
    if (!gslot.fallbacks_written) {
        const vk::DescriptorBufferInfo bi_draws{gslot.draws_buf->Handle(), 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo bi_ents{gslot.entities_buf->Handle(), 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo bi_ubo{gslot.ubo_buf->Handle(), 0u,
                                              sizeof(GpuSkinGbufFrameUbo)};
        const vk::DescriptorImageInfo ii_samp{*gbuf_env_paint_sampler_, VK_NULL_HANDLE,
                                              vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 8> writes{{
            {.dstSet = gslot.set0, .dstBinding = 0u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_curr},
            {.dstSet = gslot.set0, .dstBinding = 1u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_prev},
            {.dstSet = gslot.set0, .dstBinding = 2u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_draws},
            {.dstSet = gslot.set0, .dstBinding = 3u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_ents},
            {.dstSet = gslot.set0, .dstBinding = 4u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &bi_ubo},
            {.dstSet = gslot.set0, .dstBinding = 5u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &ii_samp},
            {.dstSet = gslot.set0, .dstBinding = 6u, .descriptorCount = kMaxGpuSkinEnvCubeSlots,
             .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = env_infos.data()},
            {.dstSet = gslot.set0, .dstBinding = 7u, .descriptorCount = kMaxGpuSkinPaintTexSlots,
             .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = paint_infos.data()},
        }};
        dev.updateDescriptorSets(writes, {});
        gslot.fallbacks_written = true;
    } else {
        std::array<vk::WriteDescriptorSet, 4> writes{};
        u32 nw = 0u;
        writes[nw++] = {
            .dstSet = gslot.set0, .dstBinding = 0u, .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_curr};
        writes[nw++] = {
            .dstSet = gslot.set0, .dstBinding = 1u, .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi_prev};
        const u32 env_hi = std::max(env_count, gslot.prev_env_count);
        if (env_hi > 1u) {
            writes[nw++] = {
                .dstSet = gslot.set0, .dstBinding = 6u, .dstArrayElement = 1u,
                .descriptorCount = env_hi - 1u,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = env_infos.data() + 1u};
        }
        const u32 paint_hi = std::max(paint_count, gslot.prev_paint_count);
        if (paint_hi > 2u) {
            writes[nw++] = {
                .dstSet = gslot.set0, .dstBinding = 7u, .dstArrayElement = 2u,
                .descriptorCount = paint_hi - 2u,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = paint_infos.data() + 2u};
        }
        dev.updateDescriptorSets(nw, writes.data(), 0u, nullptr);
    }
    gslot.prev_env_count = env_count;
    gslot.prev_paint_count = paint_count;

    // 5. One-time clear & transition of permanent fallback images strictly outside RenderPass.
    scheduler.EndRendering();
    if (!gbuf_fallbacks_initialized_) {
        const vk::Image img_env = gbuf_env_fallback_img_;
        const vk::Image img_pa = gbuf_paint_alb_fallback_img_;
        const vk::Image img_ps = gbuf_paint_spec_fallback_img_;
        scheduler.Record([img_env, img_pa, img_ps](vk::CommandBuffer cmdbuf) {
            const std::array<vk::ImageMemoryBarrier2, 3> to_dst{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = img_env,
                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 6u}},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = img_pa,
                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u}},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = img_ps,
                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u}},
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = static_cast<u32>(to_dst.size()),
                .pImageMemoryBarriers = to_dst.data(),
            });
            const vk::ClearColorValue blk_a1{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
            const vk::ClearColorValue zeros{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            const vk::ImageSubresourceRange rng6{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 6u};
            const vk::ImageSubresourceRange rng1{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            cmdbuf.clearColorImage(img_env, vk::ImageLayout::eTransferDstOptimal, &blk_a1, 1u,
                                   &rng6);
            cmdbuf.clearColorImage(img_pa, vk::ImageLayout::eTransferDstOptimal, &blk_a1, 1u,
                                   &rng1);
            cmdbuf.clearColorImage(img_ps, vk::ImageLayout::eTransferDstOptimal, &zeros, 1u,
                                   &rng1);
            const std::array<vk::ImageMemoryBarrier2, 3> to_ro{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = img_env,
                 .subresourceRange = rng6},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = img_pa,
                 .subresourceRange = rng1},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = img_ps,
                 .subresourceRange = rng1},
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = static_cast<u32>(to_ro.size()),
                .pImageMemoryBarriers = to_ro.data(),
            });
        });
        gbuf_fallbacks_initialized_ = true;
    }

    prep.valid = true;
    prep.slot_idx = gslot_idx;
    prep.draw_count = draw_count;
    prep.frame_indices = frame_indices;
    prep.width = w;
    prep.height = h;
    prep.jitter_x = render_targets.jitter[0];
    prep.jitter_y = render_targets.jitter[1];
    prep.stencil_compare_mask = render_targets.stencil_compare_mask;
    prep.stencil_write_mask = render_targets.stencil_write_mask;
    prep.layout = *gbuf_pipe_layout_;
    prep.sets012 = {
        gslot.set0,
        gbuf_set1_empty_set_,
        bindless_->DescriptorSet(),
    };
    prep.p_op_back = *pipes->opaque_back;
    prep.p_op_none = *pipes->opaque_none;
    prep.p_cut_back = *pipes->cutout_back;
    prep.p_cut_none = *pipes->cutout_none;
    prep.fsub = fsub;
    prep.draws.assign(active_gbuf_draws_.begin(), active_gbuf_draws_.begin() + draw_count);
    return prep;
}

void VkGpuSkinningPass::RecordPreparedGbufMdiInline(PreparedGbufMdi& prep) {
    if (!prep.valid) {
        return;
    }
    // Inline markers ONLY: caller already has the 6/7-MRT G-Buffer Dynamic Rendering pass open!
    GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->MarkInline(0x9A720C14ULL, [] {
            return std::string{"GpuSkinning:GBufMdi [VULKAN-NATIVE]"};
        });
    }

    const vk::PipelineLayout layout = prep.layout;
    const auto sets012 = prep.sets012;
    const vk::Pipeline p_op_back = prep.p_op_back;
    const vk::Pipeline p_op_none = prep.p_op_none;
    const vk::Pipeline p_cut_back = prep.p_cut_back;
    const vk::Pipeline p_cut_none = prep.p_cut_none;
    const u32 w = prep.width;
    const u32 h = prep.height;
    const float jitter_x = prep.jitter_x;
    const float jitter_y = prep.jitter_y;
    const u32 s_cmask = prep.stencil_compare_mask;
    const u32 s_wmask = prep.stencil_write_mask;

    scheduler.RecordCrumb({.name = "GpuSkinning:GbufMDI"},
                          [layout, sets012, p_op_back, p_op_none, p_cut_back, p_cut_none, w, h,
                           jitter_x, jitter_y, s_cmask, s_wmask,
                           draws = std::move(prep.draws)](vk::CommandBuffer cmdbuf) {
        const vk::Viewport vp{jitter_x, static_cast<float>(h) + jitter_y,
                              static_cast<float>(w), -static_cast<float>(h), 0.0f, 1.0f};
        const vk::Rect2D sc{{0, 0}, {w, h}};
        cmdbuf.setViewport(0u, 1u, &vp);
        cmdbuf.setScissor(0u, 1u, &sc);
        cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack, s_cmask);
        cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, s_wmask);

        // Strictly bind sets 0 -> 1 -> 2 in ascending order (Vulkan Spec §14.2.2).
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0u, sets012, {});

        vk::Pipeline bound_pipe{VK_NULL_HANDLE};
        vk::Buffer bound_ib{VK_NULL_HANDLE};
        u64 bound_ib_off = ~0ULL;
        u8 bound_is_u32 = 255u;
        u32 bound_st_ref = 0xFFFFFFFFu;

        for (u32 di = 0u; di < static_cast<u32>(draws.size()); ++di) {
            const ResolvedGbufDraw& d = draws[di];
            if (d.bisect_skip != 0u) [[unlikely]] {
                continue;
            }
            const bool is_cutout = (d.bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl));
            const vk::Pipeline want_pipe =
                is_cutout ? (d.cull_none ? p_cut_none : p_cut_back)
                          : (d.cull_none ? p_op_none : p_op_back);
            if (!want_pipe) [[unlikely]] {
                continue;
            }
            if (want_pipe != bound_pipe) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, want_pipe);
                bound_pipe = want_pipe;
            }
            if (static_cast<u32>(d.stencil_ref) != bound_st_ref) {
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, d.stencil_ref);
                bound_st_ref = d.stencil_ref;
            }
            if (d.ib_handle != bound_ib || d.ib_offset != bound_ib_off ||
                d.is_u32 != bound_is_u32) {
                cmdbuf.bindIndexBuffer(d.ib_handle, d.ib_offset,
                                       d.is_u32 ? vk::IndexType::eUint32
                                                : vk::IndexType::eUint16);
                bound_ib = d.ib_handle;
                bound_ib_off = d.ib_offset;
                bound_is_u32 = d.is_u32;
            }
            // `vertexOffset = 0`: `gl_VertexIndex` indexes source VB0/VB1 directly, while
            // `dd.skinned_vtx_off + gl_VertexIndex` addresses `curr_skinned_vb` / `prev_skinned_vb`.
            cmdbuf.drawIndexed(d.gpu_desc.index_count, 1u, d.gpu_desc.first_index, 0, di);
        }
    });
}

void VkGpuSkinningPass::FinalizePreparedGbufMdi(const PreparedGbufMdi& prep, bool motion_mrt) {
    if (!prep.valid) {
        return;
    }
    gbuf_ring_[prep.slot_idx].last_used_tick = scheduler.CurrentTick();
    std::memcpy(prev_gbuf_vp_row0_, prep.fsub.vp_row0, 16u);
    std::memcpy(prev_gbuf_vp_row1_, prep.fsub.vp_row1, 16u);
    std::memcpy(prev_gbuf_vp_row2_, prep.fsub.vp_row2, 16u);
    std::memcpy(prev_gbuf_vp_row3_, prep.fsub.vp_row3, 16u);
    std::memcpy(prev_gbuf_eye_, prep.fsub.eye_xyz, 12u);
    prev_gbuf_skin_frame_idx_ = skin_frame_idx_;
    prev_gbuf_cam_valid_ = true;
    active_gbuf_executed_ = true;

    stats_.gbuf_mdi_draws += prep.draw_count;
    stats_.gbuf_mdi_indices += prep.frame_indices;
    if (motion_mrt) {
        ++stats_.gbuf_mdi_rt7_frames;
    }
    PublishTelemetry();
}

bool VkGpuSkinningPass::ExecutePreparedGbufMdiStandalone(PreparedGbufMdi& prep,
                                                         const GbufMdiRenderTargets& render_targets,
                                                         bool already_cleared) {
    if (!prep.valid) {
        return false;
    }
    // Defense-in-depth: flush any pending Set 2 material patches even when Static G-Buffer MDI is
    // disabled or skipped so `material_ssbo_` never lags behind `material_table_`.
    if (bindless_ && bindless_->IsAvailable()) {
        bindless_->FlushPendingMaterialPatches();
    }
    RenderState rs = render_targets.render_state;
    if (already_cleared) {
        for (auto& ca : rs.color_attachments) {
            ca.is_clear = 0u;
        }
        rs.depth_stencil_attachment.depth_clear = false;
        rs.depth_stencil_attachment.stencil_clear = false;
    }
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A720C14ULL, [] {
            return std::string{"GpuSkinning:GBufMdi [VULKAN-NATIVE]"};
        });
    }
    scheduler.BeginRendering(rs);
    RecordPreparedGbufMdiInline(prep);
    scheduler.EndRendering();
    scheduler.GetDynamicState().Invalidate();
    FinalizePreparedGbufMdi(prep, render_targets.motion_mrt);
    return true;
}

bool VkGpuSkinningPass::ExecuteGbufMdi(u64 snap_seq, const GbufMdiRenderTargets& render_targets,
                                       bool already_cleared,
                                       VideoCore::TextureCache& texture_cache) {
    PreparedGbufMdi prep = PrepareGbufMdi(snap_seq, render_targets, texture_cache);
    return ExecutePreparedGbufMdiStandalone(prep, render_targets, already_cleared);
}

bool VkGpuSkinningPass::EnsureVelResources() {
    if (vel_res_ready_) {
        return true;
    }
    if (vel_res_failed_ || mode_ != GpuSkinningMode::Active || !vel_env_enabled_) {
        return false;
    }
    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        vel_res_failed_ = true;
        return false;
    }

    // Set 0 ONLY (1 static UBO binding at slot 3; curr/prev positions use hardware Vertex Input
    // bindings 0 & 1 -> 0 SSBO fetches, 0 per-frame vkUpdateDescriptorSets, 24 B/vtx vs 64 B!).
    const std::array<vk::DescriptorSetLayoutBinding, 1> set0_bindings{{
        {3u, vk::DescriptorType::eUniformBuffer, 1u,
         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment},
    }};
    auto [r0, dsl0] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = static_cast<u32>(set0_bindings.size()),
        .pBindings = set0_bindings.data(),
    });
    if (r0 != vk::Result::eSuccess) {
        vel_res_failed_ = true;
        return false;
    }
    vel_set0_dsl_ = std::move(dsl0);

    const std::array<vk::DescriptorPoolSize, 1> pool_sizes{{
        {vk::DescriptorType::eUniformBuffer, kGpuSkinningFramesInFlight},
    }};
    auto [rpool, dpool] = dev.createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo{
        .maxSets = kGpuSkinningFramesInFlight,
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });
    if (rpool != vk::Result::eSuccess) {
        vel_res_failed_ = true;
        return false;
    }
    vel_desc_pool_ = std::move(dpool);

    std::array<vk::DescriptorSetLayout, kGpuSkinningFramesInFlight> alloc_layouts{};
    alloc_layouts.fill(*vel_set0_dsl_);
    std::array<vk::DescriptorSet, kGpuSkinningFramesInFlight> alloc_sets{};
    const vk::DescriptorSetAllocateInfo alloc_ci{
        .descriptorPool = *vel_desc_pool_,
        .descriptorSetCount = static_cast<u32>(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    };
    if (dev.allocateDescriptorSets(&alloc_ci, alloc_sets.data()) != vk::Result::eSuccess) {
        vel_res_failed_ = true;
        return false;
    }
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        vel_ring_[i].set0 = alloc_sets[i];
    }

    const vk::DescriptorSetLayout set0_layout = *vel_set0_dsl_;
    auto [rpl, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
        .setLayoutCount = 1u,
        .pSetLayouts = &set0_layout,
        .pushConstantRangeCount = 0u,
        .pPushConstantRanges = nullptr,
    });
    if (rpl != vk::Result::eSuccess) {
        vel_res_failed_ = true;
        return false;
    }
    vel_pipe_layout_ = std::move(pl);

    auto make_mod = [&](std::span<const u32> spv) -> vk::UniqueShaderModule {
        const vk::ShaderModule m = CompileSPV(spv, dev);
        return m ? vk::UniqueShaderModule{m, dev} : vk::UniqueShaderModule{};
    };
    vel_vs_mod_ = make_mod(SKIN_VEL_MDI_VERT);
    vel_fs_mod_ = make_mod(SKIN_VEL_MDI_FRAG);
    if (!vel_vs_mod_ || !vel_fs_mod_) {
        std::fprintf(stderr,
                     "[VkGpuSkinning][ERR] Failed to compile 720p Skinned Velocity MDI shaders!\n");
        vel_res_failed_ = true;
        return false;
    }

    const u64 ubo_bytes = 256ULL;
    std::array<vk::DescriptorBufferInfo, kGpuSkinningFramesInFlight> ubo_infos{};
    std::array<vk::WriteDescriptorSet, kGpuSkinningFramesInFlight> ubo_writes{};
    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        auto& vslot = vel_ring_[i];
        vslot.draws_buf.reset();
        vslot.ubo_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, ubo_bytes, VideoCore::MemoryType::Stream, "GpuSkinVelFrameUbo");
        vslot.last_used_tick = 0u;
        ubo_infos[i] =
            vk::DescriptorBufferInfo{vslot.ubo_buf->Handle(), 0u, sizeof(GpuSkinVelFrameUbo)};
        ubo_writes[i] = {
            .dstSet = vslot.set0,
            .dstBinding = 3u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .pBufferInfo = &ubo_infos[i],
        };
    }
    dev.updateDescriptorSets(ubo_writes, {});

    vel_res_ready_ = true;
    return true;
}

vk::Pipeline VkGpuSkinningPass::GetOrCreateVelPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                                       bool has_stencil, bool cull_none) {
    if (!EnsureVelResources() || color_fmt == vk::Format::eUndefined ||
        depth_fmt == vk::Format::eUndefined) {
        return VK_NULL_HANDLE;
    }
    const VelPipeKey key{
        .color_fmt = color_fmt,
        .depth_fmt = depth_fmt,
        .cull_none = static_cast<u8>(cull_none ? 1u : 0u),
        .has_stencil = static_cast<u8>(has_stencil ? 1u : 0u),
    };
    if (auto it = vel_pipelines_.find(key); it != vel_pipelines_.end()) {
        return *it->second;
    }

    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *vel_vs_mod_,
            .pName = "main",
        },
        {
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = *vel_fs_mod_,
            .pName = "main",
        },
    }};
    const std::array<vk::VertexInputBindingDescription, 2> vi_bindings{{
        {0u, sizeof(GpuSkinnedVertex), vk::VertexInputRate::eVertex},
        {1u, sizeof(GpuSkinnedVertex), vk::VertexInputRate::eVertex},
    }};
    const std::array<vk::VertexInputAttributeDescription, 2> vi_attrs{{
        {0u, 0u, vk::Format::eR32G32B32Sfloat, 0u},
        {1u, 1u, vk::Format::eR32G32B32Sfloat, 0u},
    }};
    const vk::PipelineVertexInputStateCreateInfo vi{
        .vertexBindingDescriptionCount = static_cast<u32>(vi_bindings.size()),
        .pVertexBindingDescriptions = vi_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(vi_attrs.size()),
        .pVertexAttributeDescriptions = vi_attrs.data(),
    };
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
        .primitiveRestartEnable = VK_FALSE,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineRasterizationStateCreateInfo rs{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .depthBiasEnable = VK_FALSE,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
        .sampleShadingEnable = VK_FALSE,
    };
    // Exact Pass 0x2e depth-stencil parity (`GXStatePresetCache` Preset 1 -> `sub_e573d0` `0x6598`,
    // matching `ps_e820ee9d` 2x2 MIN depth downsample): Forward-Z `eLessOrEqual`, depth write ON,
    // stencil test OFF (scratch `halfDepth` stencil is never consumed downstream).
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = vk::CompareOp::eLessOrEqual,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::PipelineColorBlendAttachmentState blend_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .logicOpEnable = VK_FALSE,
        .attachmentCount = 1u,
        .pAttachments = &blend_att,
    };
    const std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_fmt,
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = has_stencil ? depth_fmt : vk::Format::eUndefined,
    };
    const vk::GraphicsPipelineCreateInfo pci{
        .pNext = &rend,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = *vel_pipe_layout_,
    };
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    auto [res, pipe] = instance.GetDevice().createGraphicsPipelineUnique(vk_cache, pci);
    if (res != vk::Result::eSuccess) {
        std::fprintf(stderr,
                     "[VkGpuSkinning][ERR] Failed to build Velocity MDI pipeline (cfmt=%u dfmt=%u "
                     "st=%u cull_none=%u)\n",
                     static_cast<unsigned>(color_fmt), static_cast<unsigned>(depth_fmt),
                     has_stencil ? 1u : 0u, cull_none ? 1u : 0u);
        return VK_NULL_HANDLE;
    }
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    const vk::Pipeline handle = *pipe;
    vel_pipelines_.emplace(key, std::move(pipe));
    return handle;
}

void VkGpuSkinningPass::PrewarmPipelines(bool motion_mrt) {
    if (!IsEnabled()) {
        return;
    }
    if (!EnsureGpuResources()) {
        return;
    }
    if (mode_ != GpuSkinningMode::Active) {
        return;
    }
    if (EnsureShadowBasePipelines()) {
        for (bool cull_none : {false, true}) {
            (void)GetOrCreateShadowPipeline(vk::Format::eUndefined, vk::Format::eD32Sfloat, false,
                                            ShadowMode::CsmDepth, cull_none);
            (void)GetOrCreateShadowPipeline(vk::Format::eR16G16Sfloat, vk::Format::eD32Sfloat,
                                            false, ShadowMode::LocalPcss, cull_none);
            (void)GetOrCreateShadowPipeline(vk::Format::eR16G16Sfloat, vk::Format::eD32Sfloat,
                                            false, ShadowMode::LocalVsm, cull_none);
        }
    }
    if (shadow_cutout_enabled_ && bindless_ && bindless_->IsAvailable() &&
        EnsureShadowCutoutResources()) {
        for (bool cull_none : {false, true}) {
            (void)GetOrCreateShadowCutoutPipeline(vk::Format::eUndefined, vk::Format::eD32Sfloat,
                                                  false, ShadowMode::CsmDepth, cull_none);
            (void)GetOrCreateShadowCutoutPipeline(vk::Format::eR16G16Sfloat,
                                                  vk::Format::eD32Sfloat, false,
                                                  ShadowMode::LocalPcss, cull_none);
            (void)GetOrCreateShadowCutoutPipeline(vk::Format::eR16G16Sfloat,
                                                  vk::Format::eD32Sfloat, false,
                                                  ShadowMode::LocalVsm, cull_none);
        }
    }
    if (gbuf_mode_ == GpuSkinGbufMode::Active && bindless_ && bindless_->IsAvailable() &&
        EnsureGbufResources()) {
        static constexpr std::array<vk::Format, 6> kMainGbufFormats = {
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eR8G8B8A8Srgb,
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eB10G11R11UfloatPack32,
            vk::Format::eR16G16B16A16Sfloat,
        };
        (void)GetOrCreateGbufPipelines(kMainGbufFormats, vk::Format::eD32SfloatS8Uint, motion_mrt);
    }
    if (vel_env_enabled_ && EnsureVelResources()) {
        for (bool cull_none : {false, true}) {
            (void)GetOrCreateVelPipeline(vk::Format::eR16G16B16A16Sfloat,
                                         vk::Format::eD32SfloatS8Uint, true, cull_none);
        }
    }
}

void VkGpuSkinningPass::ClearActiveVelState() noexcept {
    active_vel_snap_seq_ = 0u;
    active_vel_executed_ = true;
    active_vel_draws_.clear();
    prev_vel_cam_valid_ = false;
}

bool VkGpuSkinningPass::PeekVelTargetsForSeq(u64 snap_seq,
                                             GpuSkinVelRawTargets& out) const noexcept {
    out = GpuSkinVelRawTargets{};
    if (snap_seq == 0ULL) {
        return false;
    }
    std::scoped_lock lk(g_skin_vel_frame_ring_mutex);
    const auto& slot = g_skin_vel_frame_ring[snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
    if (!slot.valid || slot.seq != snap_seq) {
        return false;
    }
    std::memcpy(out.vel_rt_regs, slot.frame.vel_rt_regs, sizeof(out.vel_rt_regs));
    std::memcpy(out.depth_rt_regs, slot.frame.depth_rt_regs, sizeof(out.depth_rt_regs));
    out.scene_width = slot.frame.scene_width;
    out.scene_height = slot.frame.scene_height;
    out.valid = (slot.frame.targets_valid != 0u);
    return true;
}

void VkGpuSkinningPass::ConsumeEmptyVelFrame(u64 snap_seq) noexcept {
    bool frame_found = false;
    GpuSkinVelFrameSubmit fsub{};
    {
        std::scoped_lock lk(g_skin_vel_frame_ring_mutex);
        auto& slot = g_skin_vel_frame_ring[snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
        if (slot.valid && slot.seq == snap_seq) {
            fsub = slot.frame;
            slot.valid = false;
            frame_found = true;
        }
    }
    if (snap_seq != 0ULL && active_vel_snap_seq_ == snap_seq) {
        active_vel_executed_ = true;
    }
    if (frame_found) {
        std::memcpy(prev_vel_vp_row0_, fsub.vp_row0, 16u);
        std::memcpy(prev_vel_vp_row1_, fsub.vp_row1, 16u);
        std::memcpy(prev_vel_vp_row2_, fsub.vp_row2, 16u);
        std::memcpy(prev_vel_vp_row3_, fsub.vp_row3, 16u);
        std::memcpy(prev_vel_eye_, fsub.eye_xyz, 12u);
        prev_vel_skin_frame_idx_ = skin_frame_idx_;
        prev_vel_cam_valid_ = true;
    } else {
        prev_vel_cam_valid_ = false;
    }
}

bool VkGpuSkinningPass::ExecuteVelMdi(u64 snap_seq, const GpuSkinVelRenderTargets& rt) {
    if (mode_ != GpuSkinningMode::Active || !vel_env_enabled_) {
        return false;
    }

    bool frame_found = false;
    GpuSkinVelFrameSubmit fsub{};
    {
        std::scoped_lock lk(g_skin_vel_frame_ring_mutex);
        auto& slot = g_skin_vel_frame_ring[snap_seq & (kGpuSkinningSeqRingSlots - 1u)];
        if (slot.valid && slot.seq == snap_seq) {
            fsub = slot.frame;
            slot.valid = false;
            frame_found = true;
        }
    }

    if (snap_seq == 0ULL || active_vel_snap_seq_ != snap_seq) {
        if (!active_vel_draws_.empty()) {
            ++stats_.vel_drop_seq;
        }
        prev_vel_cam_valid_ = false;
        PublishTelemetry();
        return false;
    }

    if (active_vel_draws_.empty()) {
        active_vel_executed_ = true;
        if (frame_found) {
            std::memcpy(prev_vel_vp_row0_, fsub.vp_row0, 16u);
            std::memcpy(prev_vel_vp_row1_, fsub.vp_row1, 16u);
            std::memcpy(prev_vel_vp_row2_, fsub.vp_row2, 16u);
            std::memcpy(prev_vel_vp_row3_, fsub.vp_row3, 16u);
            std::memcpy(prev_vel_eye_, fsub.eye_xyz, 12u);
            prev_vel_skin_frame_idx_ = skin_frame_idx_;
            prev_vel_cam_valid_ = true;
        }
        return false;
    }

    if (!frame_found) {
        ++stats_.vel_drop_seq;
        active_vel_executed_ = true;
        prev_vel_cam_valid_ = false;
        PublishTelemetry();
        return false;
    }

    if (!rt.valid || rt.width == 0u || rt.height == 0u || !rt.color_view || !rt.depth_view) {
        ++stats_.vel_drop_tgt;
        active_vel_executed_ = true;
        PublishTelemetry();
        return false;
    }

    if (!EnsureGpuResources() || !EnsureVelResources()) {
        ++stats_.vel_drop_tgt;
        active_vel_executed_ = true;
        PublishTelemetry();
        return false;
    }

    const vk::Buffer curr_vb = CurrSkinnedVb();
    const vk::Buffer prev_vb = PrevSkinnedVb();
    if (!curr_vb || !prev_vb) {
        stats_.vel_drop_vtx += active_vel_draws_.size();
        active_vel_executed_ = true;
        PublishTelemetry();
        return false;
    }

    const u32 draw_count = static_cast<u32>(std::min<std::size_t>(
        active_vel_draws_.size(), static_cast<std::size_t>(kMaxGpuSkinVelDrawsPerFrame)));
    bool need_back = false;
    bool need_none = false;
    u64 frame_indices = 0u;
    for (u32 i = 0u; i < draw_count; ++i) {
        if (active_vel_draws_[i].cull_none != 0u) {
            need_none = true;
        } else {
            need_back = true;
        }
        frame_indices += active_vel_draws_[i].index_count;
    }

    const vk::Pipeline p_back =
        need_back ? GetOrCreateVelPipeline(rt.color_format, rt.depth_format, rt.has_stencil, false)
                  : VK_NULL_HANDLE;
    const vk::Pipeline p_none =
        need_none ? GetOrCreateVelPipeline(rt.color_format, rt.depth_format, rt.has_stencil, true)
                  : VK_NULL_HANDLE;
    if ((need_back && !p_back) || (need_none && !p_none)) {
        ++stats_.vel_drop_tgt;
        active_vel_executed_ = true;
        PublishTelemetry();
        return false;
    }

    // 1. Acquire next frame-in-flight Stream ring slot.
    const u32 slot_idx = vel_ring_cursor_ % kGpuSkinningFramesInFlight;
    vel_ring_cursor_ = (vel_ring_cursor_ + 1u) % kGpuSkinningFramesInFlight;
    VelRingSlot& vslot = vel_ring_[slot_idx];
    if (vslot.last_used_tick != 0u && !scheduler.IsFree(vslot.last_used_tick)) {
        ++stats_.ring_waits;
        scheduler.Wait(vslot.last_used_tick);
    }

    // 2. Upload 176-byte `GpuSkinVelFrameUbo` (0 draws_buf upload & 0 vkUpdateDescriptorSets/f!).
    const float edx = fsub.eye_xyz[0] - prev_vel_eye_[0];
    const float edy = fsub.eye_xyz[1] - prev_vel_eye_[1];
    const float edz = fsub.eye_xyz[2] - prev_vel_eye_[2];
    const float eye_jump_sq = edx * edx + edy * edy + edz * edz;
    const bool cam_prev_ok =
        prev_vel_cam_valid_ && (prev_vel_skin_frame_idx_ + 1u == skin_frame_idx_) &&
        (eye_jump_sq < 2500.0f);
    GpuSkinVelFrameUbo ubo{};
    std::memcpy(ubo.cur_vp_row0, fsub.vp_row0, 16u);
    std::memcpy(ubo.cur_vp_row1, fsub.vp_row1, 16u);
    std::memcpy(ubo.cur_vp_row2, fsub.vp_row2, 16u);
    std::memcpy(ubo.cur_vp_row3, fsub.vp_row3, 16u);
    if (cam_prev_ok) {
        std::memcpy(ubo.prev_vp_row0, prev_vel_vp_row0_, 16u);
        std::memcpy(ubo.prev_vp_row1, prev_vel_vp_row1_, 16u);
        std::memcpy(ubo.prev_vp_row2, prev_vel_vp_row2_, 16u);
        std::memcpy(ubo.prev_vp_row3, prev_vel_vp_row3_, 16u);
        ubo.prev_eye_valid[0] = prev_vel_eye_[0];
        ubo.prev_eye_valid[1] = prev_vel_eye_[1];
        ubo.prev_eye_valid[2] = prev_vel_eye_[2];
        ubo.prev_eye_valid[3] = 1.0f;
    } else {
        std::memcpy(ubo.prev_vp_row0, fsub.vp_row0, 16u);
        std::memcpy(ubo.prev_vp_row1, fsub.vp_row1, 16u);
        std::memcpy(ubo.prev_vp_row2, fsub.vp_row2, 16u);
        std::memcpy(ubo.prev_vp_row3, fsub.vp_row3, 16u);
        ubo.prev_eye_valid[0] = fsub.eye_xyz[0];
        ubo.prev_eye_valid[1] = fsub.eye_xyz[1];
        ubo.prev_eye_valid[2] = fsub.eye_xyz[2];
        ubo.prev_eye_valid[3] = 0.0f;
    }
    ubo.cur_eye_pad[0] = fsub.eye_xyz[0];
    ubo.cur_eye_pad[1] = fsub.eye_xyz[1];
    ubo.cur_eye_pad[2] = fsub.eye_xyz[2];
    ubo.cur_eye_pad[3] = 0.0f;
    const float obj_fps_scale = DecodeMbFpsScaleFromQ4(rt.mb_fps_q4);
    ubo.vel_params[0] = 4.0f;
    ubo.vel_params[1] = 4.0f;
    ubo.vel_params[2] = obj_fps_scale;
    ubo.vel_params[3] = 0.0f;
    std::memcpy(vslot.ubo_buf->mapped_data.data(), &ubo, sizeof(ubo));
    vslot.ubo_buf->Flush(0u, sizeof(ubo));

    // 3. Execute inside Dynamic Rendering (`velWrap` folds clear if armed; `halfDepth` strictly LOAD).
    RenderState rs{};
    rs.width = static_cast<u16>(rt.width);
    rs.height = static_cast<u16>(rt.height);
    rs.num_layers = 1u;
    rs.num_color_attachments = 1u;
    rs.secondary_contents = 0u;
    rs.color_attachments[0].image_view = rt.color_view;
    rs.color_attachments[0].image_layout = rt.color_layout;
    rs.color_attachments[0].clear_value = rt.color_clear_value.uint32;
    rs.color_attachments[0].is_clear = rt.color_is_clear ? 1u : 0u;
    rs.depth_stencil_attachment.image_view = rt.depth_view;
    rs.depth_stencil_attachment.image_layout = rt.depth_layout;
    rs.depth_stencil_attachment.has_depth = true;
    rs.depth_stencil_attachment.depth_clear = false;
    rs.depth_stencil_attachment.has_stencil = rt.has_stencil;
    rs.depth_stencil_attachment.stencil_clear = false;

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Post_MotionBlur);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A720C15ULL, [] {
            return std::string{"GpuSkinning:VelMdi [VULKAN-NATIVE]"};
        });
    }

    const vk::PipelineLayout layout = *vel_pipe_layout_;
    const vk::DescriptorSet set0 = vslot.set0;
    const u32 w = rt.width;
    const u32 h = rt.height;
    std::vector<ResolvedVelDraw> draws_copy(active_vel_draws_.begin(),
                                            active_vel_draws_.begin() + draw_count);

    scheduler.BeginRendering(rs);
    scheduler.RecordCrumb({.name = "GpuSkinning:VelMDI"},
                          [layout, set0, curr_vb, prev_vb, p_back, p_none, w, h,
                           draws = std::move(draws_copy)](vk::CommandBuffer cmdbuf) {
        // Unjittered GCN Y-flipped viewport (`Pass 0x2e` runs with jitter = 0, matching `vs 855f61b6`).
        const vk::Viewport vp{0.0f, static_cast<float>(h), static_cast<float>(w),
                              -static_cast<float>(h), 0.0f, 1.0f};
        const vk::Rect2D sc{{0, 0}, {w, h}};
        cmdbuf.setViewport(0u, 1u, &vp);
        cmdbuf.setScissor(0u, 1u, &sc);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0u, 1u, &set0, 0u,
                                  nullptr);
        const std::array<vk::Buffer, 2> vbs{curr_vb, prev_vb};
        const std::array<vk::DeviceSize, 2> vb_offs{0u, 0u};
        cmdbuf.bindVertexBuffers(0u, vbs, vb_offs);

        vk::Pipeline bound_pipe{VK_NULL_HANDLE};
        vk::Buffer bound_ib{VK_NULL_HANDLE};
        u64 bound_ib_off = ~0ULL;
        u8 bound_is_u32 = 255u;

        for (u32 di = 0u; di < static_cast<u32>(draws.size()); ++di) {
            const ResolvedVelDraw& d = draws[di];
            const vk::Pipeline want_pipe = (d.cull_none != 0u) ? p_none : p_back;
            if (!want_pipe) [[unlikely]] {
                continue;
            }
            if (want_pipe != bound_pipe) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, want_pipe);
                bound_pipe = want_pipe;
            }
            if (d.ib_handle != bound_ib || d.ib_offset != bound_ib_off ||
                d.is_u32 != bound_is_u32) {
                cmdbuf.bindIndexBuffer(d.ib_handle, d.ib_offset,
                                       d.is_u32 ? vk::IndexType::eUint32
                                                : vk::IndexType::eUint16);
                bound_ib = d.ib_handle;
                bound_ib_off = d.ib_offset;
                bound_is_u32 = d.is_u32;
            }
            // Hardware Vertex Input: `vertexOffset = skinned_vtx_off` fetches exact `R32G32B32`
            // from both `curr_vb` and `prev_vb`, and `firstInstance = prev_valid ? 1 : 0`.
            cmdbuf.drawIndexed(d.index_count, 1u, d.first_index,
                               static_cast<s32>(d.gpu_desc.skinned_vtx_off),
                               d.gpu_desc.draw_flags & 1u);
        }
    });
    scheduler.EndRendering();
    scheduler.GetDynamicState().Invalidate();

    vslot.last_used_tick = scheduler.CurrentTick();
    std::memcpy(prev_vel_vp_row0_, fsub.vp_row0, 16u);
    std::memcpy(prev_vel_vp_row1_, fsub.vp_row1, 16u);
    std::memcpy(prev_vel_vp_row2_, fsub.vp_row2, 16u);
    std::memcpy(prev_vel_vp_row3_, fsub.vp_row3, 16u);
    std::memcpy(prev_vel_eye_, fsub.eye_xyz, 12u);
    prev_vel_skin_frame_idx_ = skin_frame_idx_;
    prev_vel_cam_valid_ = true;
    active_vel_executed_ = true;

    stats_.vel_mdi_draws += draw_count;
    stats_.vel_mdi_indices += frame_indices;
    PublishTelemetry();
    return true;
}

GpuSkinningGlobalTelemetry VkGpuSkinningPass::SnapshotTelemetryGlobal() noexcept {
    std::scoped_lock lk(g_skin_telem_mutex);
    return g_skin_telem;
}

void VkGpuSkinningPass::PublishSkinGbufBisectInfoGlobal(const SkinGbufBisectInfo& info) noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    g_skin_gbuf_bisect_info = info;
}

SkinGbufBisectInfo VkGpuSkinningPass::SnapshotSkinGbufBisectInfoGlobal() noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    return g_skin_gbuf_bisect_info;
}

void VkGpuSkinningPass::PublishSkinGbufBisectRangeGlobal(
    SkinGbufBisectRangeSnapshot range) noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    g_skin_gbuf_bisect_range = std::move(range);
}

SkinGbufBisectRangeSnapshot VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal() noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    return g_skin_gbuf_bisect_range;
}

namespace {
std::vector<GpuSkinGbufPinEntry> g_skin_gbuf_pins;
std::atomic<u32> g_skin_gbuf_pin_count{0u};
} // namespace

bool VkGpuSkinningPass::PinSkinGbufDrawGlobal(const GpuSkinGbufPinEntry& entry) noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    for (const auto& existing : g_skin_gbuf_pins) {
        if (existing.key == entry.key) {
            return false;
        }
    }
    if (g_skin_gbuf_pins.size() >= kMaxGpuSkinGbufPinnedDraws) {
        return false;
    }
    g_skin_gbuf_pins.push_back(entry);
    g_skin_gbuf_pin_count.store(static_cast<u32>(g_skin_gbuf_pins.size()),
                                std::memory_order_release);
    return true;
}

bool VkGpuSkinningPass::UnpinSkinGbufDrawGlobal(const GpuSkinGbufBisectKey& key) noexcept {
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    for (auto it = g_skin_gbuf_pins.begin(); it != g_skin_gbuf_pins.end(); ++it) {
        if (it->key == key) {
            g_skin_gbuf_pins.erase(it);
            g_skin_gbuf_pin_count.store(static_cast<u32>(g_skin_gbuf_pins.size()),
                                        std::memory_order_release);
            return true;
        }
    }
    return false;
}

void VkGpuSkinningPass::ClearSkinGbufPinsGlobal() noexcept {
    if (g_skin_gbuf_pin_count.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    g_skin_gbuf_pins.clear();
    g_skin_gbuf_pin_count.store(0u, std::memory_order_release);
}

u32 VkGpuSkinningPass::GetSkinGbufPinCountGlobal() noexcept {
    return g_skin_gbuf_pin_count.load(std::memory_order_acquire);
}

std::vector<GpuSkinGbufPinEntry> VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal() noexcept {
    if (g_skin_gbuf_pin_count.load(std::memory_order_acquire) == 0u) {
        return {};
    }
    std::scoped_lock lk(g_skin_gbuf_bisect_mutex);
    return g_skin_gbuf_pins;
}

void VkGpuSkinningPass::ClearSkinGbufBisectState() noexcept {
    skin_bisect_was_enabled_ = false;
    skin_bisect_snapshot_keys_.clear();
    skin_bisect_published_lo_ = 0u;
    skin_bisect_published_hi_ = 0u;
    skin_bisect_range_refresh_ticks_ = 0u;
    skin_bisect_published_valid_ = false;
    ClearSkinGbufPinsGlobal();
    PublishSkinGbufBisectInfoGlobal(SkinGbufBisectInfo{});
    PublishSkinGbufBisectRangeGlobal(SkinGbufBisectRangeSnapshot{});
}

SkinGbufBisectInfo VkGpuSkinningPass::BuildSkinGbufBisectInfo(
    u32 selected_ordinal, u32 total_visible, const GpuSkinGbufBisectKey& key,
    const ResolvedGbufDraw* live_draw, const GpuSkinGbufEntityCb* ent_cb,
    const GpuSkinGbufCpuEntity* cpu_ent, u32 env_cube_pair, u64 env0_iv, u64 env1_iv,
    const float eye_xyz[3], float global_spec_scale, float mip_bias, u32 resolved_paint_pair,
    float orig_blood_amount, bool paint_bypassed,
    VideoCore::TextureCache& texture_cache) const noexcept {
    SkinGbufBisectInfo info{};
    info.valid = true;
    info.in_current_frame = (live_draw != nullptr);
    info.total_visible = total_visible;
    info.selected_ordinal = selected_ordinal;
    info.model_ins_ptr = key.model_ins_ptr;
    info.mat_key_hash = key.mat_key_hash;
    info.mesh_idx = key.mesh_idx;
    info.index_count = key.index_count;
    info.first_index = key.first_index;
    const u8 bucket = static_cast<u8>(key.stable_flags & 0xFFu);
    info.is_cutout = (bucket == static_cast<u8>(GpuSkinGbufBucket::CutoutIbl)) ? 1u : 0u;
    info.cull_none = ((key.stable_flags >> 8u) & 1u) != 0u ? 1u : 0u;
    info.stencil_ref = static_cast<u8>((key.stable_flags >> 16u) & 0xFFu);
    info.paint_bypassed = paint_bypassed ? 1u : 0u;
    info.global_spec_scale = global_spec_scale;
    info.mip_bias = mip_bias;
    if (eye_xyz) {
        info.eye_xyz = {eye_xyz[0], eye_xyz[1], eye_xyz[2]};
    }

    if (live_draw) {
        info.mat_id = live_draw->gpu_desc.bindless_mat_id;
        info.lset = ent_cb ? ent_cb->mat_id_u8 : 0u;
        info.paint_slot_idx = live_draw->paint_slot_idx;
        info.paint_alb_slot = static_cast<u16>(resolved_paint_pair & 0xFFFFu);
        info.paint_spec_slot = static_cast<u16>((resolved_paint_pair >> 16u) & 0xFFFFu);
        info.blood_amount = orig_blood_amount;
        if (ent_cb) {
            info.has_shade = true;
            info.inst_alpha = ent_cb->blood_alpha_rt1z_dith[1];
            info.rt1_z = ent_cb->blood_alpha_rt1z_dith[2];
            std::memcpy(info.env_w.data(), ent_cb->env_w, 16u);
            std::memcpy(info.sh_r.data(), ent_cb->sh_r, 16u);
            std::memcpy(info.sh_g.data(), ent_cb->sh_g, 16u);
            std::memcpy(info.sh_b.data(), ent_cb->sh_b, 16u);
            info.env0_slot = static_cast<u16>(env_cube_pair & 0xFFFFu);
            info.env1_slot = static_cast<u16>((env_cube_pair >> 16u) & 0xFFFFu);
            info.env0_dim = static_cast<u16>(ent_cb->env_dims_packed & 0xFFFFu);
            info.env1_dim = static_cast<u16>((ent_cb->env_dims_packed >> 16u) & 0xFFFFu);
            info.env0_view_handle = env0_iv;
            info.env1_view_handle = env1_iv;
        }
        if (cpu_ent) {
            if (cpu_ent->has_env0) {
                Gcn::Image ts{};
                std::memcpy(&ts, cpu_ent->env0_tsharp, 32u);
                info.env0_va = ts.Address();
            }
            if (cpu_ent->has_env1) {
                Gcn::Image ts{};
                std::memcpy(&ts, cpu_ent->env1_tsharp, 32u);
                info.env1_va = ts.Address();
            }
        }
    } else {
        info.mat_id = kBindlessDefaultMaterialSlot;
        if (auto mit = gbuf_mat_cache_.find(key.mat_key_hash); mit != gbuf_mat_cache_.end()) {
            info.mat_id = mit->second.bindless_mat_id;
        }
        info.paint_alb_slot = 0u;
        info.paint_spec_slot = 1u;
    }

    if (bindless_) {
        const auto minsp = bindless_->InspectMaterialSlots(info.mat_id);
        if (minsp.valid) {
            info.mat_dirty_pending = minsp.material_dirty_pending ? 1u : 0u;
            info.alpha_cutoff = minsp.entry.alpha_cutoff;
            info.dither_scale = minsp.entry.extra_params[3];
            info.alb = {minsp.entry.albedo_scale[0], minsp.entry.albedo_scale[1],
                        minsp.entry.albedo_scale[2]};
            info.alpha_pass = minsp.entry.albedo_scale[3];
            info.spec = {minsp.entry.spec_rough_params[0], minsp.entry.spec_rough_params[1],
                         minsp.entry.spec_rough_params[2]};
            info.gloss_scale = minsp.entry.spec_rough_params[3];
            info.uv_diff0 = {minsp.entry.uv_scale01[0], minsp.entry.uv_scale01[1]};
            info.uv_norm0 = {minsp.entry.uv_scale23[0], minsp.entry.uv_scale23[1]};
            info.samp_slot = minsp.entry.sampler_slots[0];
            static constexpr std::array<u32, 4> kSkinTexMap = {
                kMatTexDiffuse0, kMatTexNormal0, kMatTexSpec0, kMatTexShininess0,
            };
            for (u32 i = 0u; i < 4u; ++i) {
                const u32 ti = kSkinTexMap[i];
                const BindlessTexSlotMeta& m = minsp.slot_meta[ti];
                SkinGbufBisectTexInfo& t = info.mat_tex[i];
                t.slot = minsp.entry.tex_slots[ti];
                t.guest_va = (m.guest_addr != 0u) ? m.guest_addr : minsp.key.tex_guest_addrs[ti];
                t.width = m.width;
                t.height = m.height;
                t.vk_format = m.vk_format;
                t.is_srgb = m.is_srgb;
                t.is_gpu_rt = m.is_gpu_rt;
                t.live = m.live;
                t.lookup_slot = minsp.lookup_active_slot[ti];
                t.lookup_depth = static_cast<u16>(std::min<u32>(minsp.lookup_depth[ti], 65535u));
                const bool ksrgb = ((minsp.key.tex_srgb_mask >> ti) & 1u) != 0u;
                if (t.guest_va != 0u) {
                    const auto diag = texture_cache.InspectDirectAssetForBindlessDiag(
                        t.guest_va, ksrgb, m.vk_view_handle);
                    t.cache_overlaps = static_cast<u16>(std::min<u32>(diag.overlap_count, 65535u));
                    t.same_backing = diag.query_view_same_backing ? 1u : 0u;
                    if (diag.found && diag.vk_view_handle != 0u && m.vk_view_handle != 0u) {
                        t.view_match = (diag.vk_view_handle == m.vk_view_handle) ? 1u : 0u;
                    } else {
                        t.view_match = 2u;
                    }
                }
            }
        }
    }
    return info;
}

void VkGpuSkinningPass::ObserveLiveGbufTargets(const GpuSkinGbufTargetAudit& audit) noexcept {
    gbuf_target_audit_ = audit;
    ++stats_.gbuf_tgt_frames;
    if (audit.obj_motion_active) {
        ++stats_.gbuf_tgt_motion_frames;
    }
    if (!audit.live_stencil_enable || audit.live_stencil_wmask != 0xFFu) {
        ++stats_.gbuf_tgt_stencil_bad;
    }
}

void VkGpuSkinningPass::RetireStaleGbufMaterials(bool release_all) noexcept {
    if (!bindless_ || gbuf_mat_cache_.empty()) {
        if (release_all) {
            gbuf_mat_cache_.clear();
        }
        return;
    }
    // Drain retired material IDs signalled by `BindlessRegistry::NoteGuestTextureRangeRetired` /
    // `RepatchMaterialsForTexKeyLocked` so skinned materials whose GARLIC textures were freed
    // enter Phase 1 tombstone immediately instead of waiting 600 frames.
    if (!release_all && bindless_->HasRetiredSkinMatIds()) {
        bindless_->DrainRetiredSkinMatIds(scratch_retired_skin_mat_ids_);
        if (!scratch_retired_skin_mat_ids_.empty()) {
            std::sort(scratch_retired_skin_mat_ids_.begin(), scratch_retired_skin_mat_ids_.end());
            scratch_retired_skin_mat_ids_.erase(
                std::unique(scratch_retired_skin_mat_ids_.begin(),
                            scratch_retired_skin_mat_ids_.end()),
                scratch_retired_skin_mat_ids_.end());
            for (auto& [khash, entry] : gbuf_mat_cache_) {
                if (entry.retired_unlisted_frame == 0ULL &&
                    std::binary_search(scratch_retired_skin_mat_ids_.begin(),
                                       scratch_retired_skin_mat_ids_.end(),
                                       entry.bindless_mat_id)) {
                    SetGbufMatReadyGlobal(khash, false);
                    entry.retired_unlisted_frame = skin_frame_idx_;
                }
            }
        }
    }
    const u64 tick = scheduler.CurrentTick();
    for (auto it = gbuf_mat_cache_.begin(); it != gbuf_mat_cache_.end();) {
        const GpuSkinMatRetireAction action = EvaluateGpuSkinMatRetireStep(
            skin_frame_idx_, it->second.last_used_frame, it->second.retired_unlisted_frame,
            release_all, kGpuSkinMatRetireGraceFrames, kGpuSkinMatTombstoneDrainFrames);
        if (action == GpuSkinMatRetireAction::UnlistPhase1) {
            // Phase 1: unlist from CPU-1 ready set so future frames stop referencing this key,
            // while preserving the cache entry & Bindless slot for 4 frames until in-flight
            // CPU-1/CPU-2 snapshots drain cleanly (zero `sh_drop(vtx)` race!).
            SetGbufMatReadyGlobal(it->first, false);
            it->second.retired_unlisted_frame = skin_frame_idx_;
            ++it;
        } else if (action == GpuSkinMatRetireAction::ReleasePhase2) {
            if (release_all || it->second.retired_unlisted_frame == 0ULL) {
                SetGbufMatReadyGlobal(it->first, false);
            }
            bindless_->ReleaseMaterial(it->second.bindless_mat_id, tick);
            ++stats_.gbuf_mat_retired;
            it = gbuf_mat_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void VkGpuSkinningPass::LogGbufAuditStats(const char* tag) const {
    const auto& ga = stats_.gbuf_audit;
    const u64 elig_total = ga.eligible_opaque + ga.eligible_cutout;
    const double elig_pct =
        (ga.gbuf_submeshes_total > 0u)
            ? (100.0 * static_cast<double>(elig_total) /
               static_cast<double>(ga.gbuf_submeshes_total))
            : 0.0;
    const double prev_pct =
        (elig_total > 0u)
            ? (100.0 * static_cast<double>(ga.prev_valid_eligible) /
               static_cast<double>(elig_total))
            : 0.0;
    const u64 frames = std::max<u64>(1u, stats_.frames_dispatched + stats_.empty_frames);
    const double elig_per_f = static_cast<double>(elig_total) / static_cast<double>(frames);
    const double kidx_per_f =
        static_cast<double>(stats_.gbuf_total_indices) / (1000.0 * static_cast<double>(frames));
    const u64 tex_total = stats_.gbuf_tex_resolved + stats_.gbuf_tex_pending;
    const double tex_pct =
        (tex_total > 0u)
            ? (100.0 * static_cast<double>(stats_.gbuf_tex_resolved) / static_cast<double>(tex_total))
            : 0.0;
    const auto& t = gbuf_target_audit_;

    std::fprintf(
        stderr,
        "[VkGpuSkinning][gbuf_audit][%s] elig=%llu/%llu (%.1f%% | %.1f/f %.1fkIdx/f | "
        "OpaqueIbl=%llu CutoutIbl=%llu) prev_valid=%.1f%% | "
        "st_hist(8=%llu 9=%llu a=%llu b=%llu c=%llu d=%llu e=%llu f=%llu) | "
        "bindless(avail=%u mat_ready=%llu/%llu tex=%llu/%llu[%.1f%% pend=%llu] "
        "cache=%zu hit=%llu miss=%llu ret=%llu) | "
        "tgt(%ux%u proxy=%u mrt=0x%02x c=%u d=%u s=%u rt7_mv=%u[%llu/%llu] "
        "st=0x%02x/0x%02x en=%u bad=%llu) | "
        "env(ok=%llu fb=%llu) paint(alb=%llu spec=%llu fb=%llu) | "
        "obs(cm=%llu blood_nz=%llu tex_ovr=%llu param_ovr=%llu mod_lst=%llu)\n"
        "[VkGpuSkinning][gbuf_rej][%s] layer=%llu cloth=%llu chrmake=%llu noskin=%llu "
        "vfmt_uv=%llu mat=%llu spx=%llu stencil=%llu mod=%llu ib=%llu bud=%llu bind_pend=%llu\n",
        tag, static_cast<unsigned long long>(elig_total),
        static_cast<unsigned long long>(ga.gbuf_submeshes_total), elig_pct, elig_per_f, kidx_per_f,
        static_cast<unsigned long long>(ga.eligible_opaque),
        static_cast<unsigned long long>(ga.eligible_cutout), prev_pct,
        static_cast<unsigned long long>(ga.st_hist[0]),
        static_cast<unsigned long long>(ga.st_hist[1]),
        static_cast<unsigned long long>(ga.st_hist[2]),
        static_cast<unsigned long long>(ga.st_hist[3]),
        static_cast<unsigned long long>(ga.st_hist[4]),
        static_cast<unsigned long long>(ga.st_hist[5]),
        static_cast<unsigned long long>(ga.st_hist[6]),
        static_cast<unsigned long long>(ga.st_hist[7]),
        (bindless_ && bindless_->IsAvailable()) ? 1u : 0u,
        static_cast<unsigned long long>(stats_.gbuf_mat_ready),
        static_cast<unsigned long long>(stats_.gbuf_mat_checked),
        static_cast<unsigned long long>(stats_.gbuf_tex_resolved),
        static_cast<unsigned long long>(tex_total), tex_pct,
        static_cast<unsigned long long>(stats_.gbuf_tex_pending), gbuf_mat_cache_.size(),
        static_cast<unsigned long long>(stats_.gbuf_mat_cache_hits),
        static_cast<unsigned long long>(stats_.gbuf_mat_cache_misses),
        static_cast<unsigned long long>(stats_.gbuf_mat_retired), t.width, t.height,
        t.proxy_active ? 1u : 0u, t.mrt_mask, t.color_count, t.has_depth ? 1u : 0u,
        t.has_stencil ? 1u : 0u, t.obj_motion_active ? 1u : 0u,
        static_cast<unsigned long long>(stats_.gbuf_tgt_motion_frames),
        static_cast<unsigned long long>(stats_.gbuf_tgt_frames),
        static_cast<u32>(t.live_stencil_ref), static_cast<u32>(t.live_stencil_wmask),
        t.live_stencil_enable ? 1u : 0u,
        static_cast<unsigned long long>(stats_.gbuf_tgt_stencil_bad),
        static_cast<unsigned long long>(stats_.gbuf_env_ok),
        static_cast<unsigned long long>(stats_.gbuf_env_fb),
        static_cast<unsigned long long>(stats_.gbuf_paint_alb_ok),
        static_cast<unsigned long long>(stats_.gbuf_paint_spec_ok),
        static_cast<unsigned long long>(stats_.gbuf_paint_fb),
        static_cast<unsigned long long>(ga.obs_cm_spx),
        static_cast<unsigned long long>(ga.obs_blood_nonzero),
        static_cast<unsigned long long>(ga.obs_tex_ovr),
        static_cast<unsigned long long>(ga.obs_param_ovr),
        static_cast<unsigned long long>(ga.obs_mod_listener), tag,
        static_cast<unsigned long long>(ga.rej_layer),
        static_cast<unsigned long long>(ga.rej_cloth),
        static_cast<unsigned long long>(ga.rej_chrmake),
        static_cast<unsigned long long>(ga.rej_noskin_task),
        static_cast<unsigned long long>(ga.rej_vfmt_uv),
        static_cast<unsigned long long>(ga.rej_mat_unsup),
        static_cast<unsigned long long>(ga.rej_spx_unsup),
        static_cast<unsigned long long>(ga.rej_special_stencil),
        static_cast<unsigned long long>(ga.rej_mod_override),
        static_cast<unsigned long long>(ga.rej_ib_unsup),
        static_cast<unsigned long long>(ga.rej_budget),
        static_cast<unsigned long long>(ga.rej_bindless_pend));
}

void VkGpuSkinningPass::PublishTelemetry() const noexcept {
    std::scoped_lock lk(g_skin_telem_mutex);
    g_skin_telem.mode = mode_;
    g_skin_telem.gbuf_mode = gbuf_mode_;
    g_skin_telem.frames_dispatched = stats_.frames_dispatched;
    g_skin_telem.empty_frames = stats_.empty_frames;
    g_skin_telem.total_submeshes = stats_.total_submeshes;
    g_skin_telem.covered_submeshes = stats_.covered_submeshes;
    g_skin_telem.prev_valid_submeshes = stats_.prev_valid_submeshes;
    g_skin_telem.total_verts_skinned = stats_.total_verts_skinned;
    g_skin_telem.total_bones_uploaded = stats_.total_bones_uploaded;
    g_skin_telem.single_stream_tasks = stats_.single_stream_tasks;
    g_skin_telem.dual_stream_tasks = stats_.dual_stream_tasks;
    g_skin_telem.u16_bone_idx_tasks = stats_.u16_bone_idx_tasks;
    g_skin_telem.fb_xpbd_cloth = stats_.fb_xpbd_cloth;
    g_skin_telem.fb_chrmake_morph = stats_.fb_chrmake_morph;
    g_skin_telem.fb_unsupported_vfmt = stats_.fb_unsupported_vfmt;
    g_skin_telem.fb_no_bone_palette = stats_.fb_no_bone_palette;
    g_skin_telem.fb_over_budget = stats_.fb_over_budget;
    g_skin_telem.fb_unresolved_vb = stats_.fb_unresolved_vb;
    g_skin_telem.seq_ok = stats_.seq_ok;
    g_skin_telem.seq_miss = stats_.seq_miss;
    g_skin_telem.ring_waits = stats_.ring_waits;
    g_skin_telem.shadow_mdi_views = stats_.shadow_mdi_views;
    g_skin_telem.shadow_mdi_draws = stats_.shadow_mdi_draws;
    g_skin_telem.shadow_mdi_cutout_draws = stats_.shadow_mdi_cutout_draws;
    g_skin_telem.shadow_mdi_indices = stats_.shadow_mdi_indices;
    g_skin_telem.shadow_draws_recorded = stats_.shadow_draws_recorded;
    g_skin_telem.shadow_skip_cpu1_submeshes = stats_.shadow_skip_cpu1_submeshes;
    g_skin_telem.shadow_skip_cpu1_full_models = stats_.shadow_skip_cpu1_full_models;
    g_skin_telem.shadow_target_misses = stats_.shadow_target_misses;
    g_skin_telem.sh_drop_ib = stats_.sh_drop_ib;
    g_skin_telem.sh_drop_vtx = stats_.sh_drop_vtx;
    g_skin_telem.sh_drop_unexec_views = stats_.sh_drop_unexec_views;
    g_skin_telem.sh_drop_unexec_draws = stats_.sh_drop_unexec_draws;
    g_skin_telem.sh_drop_seq = stats_.sh_drop_seq;
    g_skin_telem.gbuf_mdi_draws = stats_.gbuf_mdi_draws;
    g_skin_telem.gbuf_mdi_indices = stats_.gbuf_mdi_indices;
    g_skin_telem.gbuf_mdi_rt7_frames = stats_.gbuf_mdi_rt7_frames;
    g_skin_telem.gbuf_draws_recorded = stats_.gbuf_draws_recorded;
    g_skin_telem.gbuf_skip_cpu1_submeshes = stats_.gbuf_skip_cpu1_submeshes;
    g_skin_telem.gbuf_skip_cpu1_full_models = stats_.gbuf_skip_cpu1_full_models;
    g_skin_telem.gbuf_target_misses = stats_.gbuf_target_misses;
    g_skin_telem.gb_drop_ib = stats_.gb_drop_ib;
    g_skin_telem.gb_drop_vtx = stats_.gb_drop_vtx;
    g_skin_telem.gb_drop_pipe = stats_.gb_drop_pipe;
    g_skin_telem.gb_drop_unexec = stats_.gb_drop_unexec;
    g_skin_telem.gb_drop_seq = stats_.gb_drop_seq;
    g_skin_telem.vel_mdi_draws = stats_.vel_mdi_draws;
    g_skin_telem.vel_mdi_indices = stats_.vel_mdi_indices;
    g_skin_telem.vel_draws_recorded = stats_.vel_draws_recorded;
    g_skin_telem.vel_skip_cpu1_submeshes = stats_.vel_skip_cpu1_submeshes;
    g_skin_telem.vel_skip_cpu1_full_models = stats_.vel_skip_cpu1_full_models;
    g_skin_telem.vel_drop_ib = stats_.vel_drop_ib;
    g_skin_telem.vel_drop_vtx = stats_.vel_drop_vtx;
    g_skin_telem.vel_drop_tgt = stats_.vel_drop_tgt;
    g_skin_telem.vel_drop_unexec = stats_.vel_drop_unexec;
    g_skin_telem.vel_drop_seq = stats_.vel_drop_seq;
    g_skin_telem.used_verts = slot_allocator_.UsedVertices();
    g_skin_telem.max_verts = pool_.max_vertices;
    g_skin_telem.active_slots = slot_allocator_.ActiveSlotCount();
}

void VkGpuSkinningPass::MaybeLogPeriodicStats(u64 now_ns) {
    if (!ShouldLogVerboseDiagnostics()) {
        return;
    }
    if (stats_.last_log_ns == 0u) {
        stats_.last_log_ns = now_ns;
        return;
    }
    if (now_ns - stats_.last_log_ns < 5'000'000'000ULL) {
        return;
    }
    stats_.last_log_ns = now_ns;

    const double cov_pct =
        (stats_.total_submeshes > 0u)
            ? (100.0 * static_cast<double>(stats_.covered_submeshes) /
               static_cast<double>(stats_.total_submeshes))
            : 0.0;
    const double prev_pct =
        (stats_.covered_submeshes > 0u)
            ? (100.0 * static_cast<double>(stats_.prev_valid_submeshes) /
               static_cast<double>(stats_.covered_submeshes))
            : 0.0;
    const double avg_models =
        (stats_.frames_dispatched > 0u)
            ? (static_cast<double>(stats_.total_models_collected) /
               static_cast<double>(stats_.frames_dispatched))
            : 0.0;
    const double avg_verts =
        (stats_.frames_dispatched > 0u)
            ? (static_cast<double>(stats_.total_verts_skinned) /
               static_cast<double>(stats_.frames_dispatched))
            : 0.0;
    const double avg_bones =
        (stats_.frames_dispatched > 0u)
            ? (static_cast<double>(stats_.total_bones_uploaded) /
               static_cast<double>(stats_.frames_dispatched))
            : 0.0;
    const double used_mib =
        static_cast<double>(slot_allocator_.UsedVertices() * sizeof(GpuSkinnedVertex) * 2ULL) /
        (1024.0 * 1024.0);
    const double cap_mib = static_cast<double>(pool_.PingPongVramBytes()) / (1024.0 * 1024.0);

    std::fprintf(
        stderr,
        "[VkGpuSkinning][5s] frames=%llu (empty=%llu) | cov=%llu/%llu (%.1f%%) "
        "prev_valid=%.1f%% | models/f=%.1f avg_verts=%.0f avg_bones=%.0f (1s=%llu 2s=%llu u16b=%llu) | "
        "sh_mdi(draws=%llu cut=%llu rec=%llu skip_cpu1=%llu views=%llu tgt_miss=%llu) | "
        "sh_drop(ib=%llu vtx=%llu unexec_v=%llu unexec_d=%llu seq=%llu) | "
        "gb_mdi(draws=%llu rec=%llu skip_cpu1=%llu[full=%llu] rt7=%llu tgt_miss=%llu) | "
        "gb_drop(ib=%llu vtx=%llu pipe=%llu unexec=%llu seq=%llu) | "
        "vel_mdi(draws=%llu rec=%llu skip_cpu1=%llu[full=%llu]) | "
        "vel_drop(ib=%llu vtx=%llu tgt=%llu unexec=%llu seq=%llu) | "
        "fb(xpbd=%llu chrmake=%llu vfmt=%llu bone=%llu budget=%llu unres_vb=%llu) | "
        "pool=%.2f/%.1f MiB (slots=%u alloc=%llu ret=%llu) | "
        "gpu_rb(t=%u v=%u oob=%u zw=%u) | seq_sync=%llu/%llu drop=%llu ring_waits=%llu\n"
        "[VkGpuSkinning][sh_rej] unarmed=%llu notask=%llu layer24=%llu matflg=%llu alpha=%llu "
        "sub_noskin=%llu lod_miss=%llu ib_unsup=%llu not_mixed=%llu rigid_mdl=%llu "
        "cut_spx=%llu cut_uv=%llu cut_ovr=%llu cut_pend=%llu cut_nobindless=%llu\n",
        static_cast<unsigned long long>(stats_.frames_dispatched),
        static_cast<unsigned long long>(stats_.empty_frames),
        static_cast<unsigned long long>(stats_.covered_submeshes),
        static_cast<unsigned long long>(stats_.total_submeshes), cov_pct, prev_pct, avg_models,
        avg_verts, avg_bones, static_cast<unsigned long long>(stats_.single_stream_tasks),
        static_cast<unsigned long long>(stats_.dual_stream_tasks),
        static_cast<unsigned long long>(stats_.u16_bone_idx_tasks),
        static_cast<unsigned long long>(stats_.shadow_mdi_draws),
        static_cast<unsigned long long>(stats_.shadow_mdi_cutout_draws),
        static_cast<unsigned long long>(stats_.shadow_draws_recorded),
        static_cast<unsigned long long>(stats_.shadow_skip_cpu1_submeshes),
        static_cast<unsigned long long>(stats_.shadow_mdi_views),
        static_cast<unsigned long long>(stats_.shadow_target_misses),
        static_cast<unsigned long long>(stats_.sh_drop_ib),
        static_cast<unsigned long long>(stats_.sh_drop_vtx),
        static_cast<unsigned long long>(stats_.sh_drop_unexec_views),
        static_cast<unsigned long long>(stats_.sh_drop_unexec_draws),
        static_cast<unsigned long long>(stats_.sh_drop_seq),
        static_cast<unsigned long long>(stats_.gbuf_mdi_draws),
        static_cast<unsigned long long>(stats_.gbuf_draws_recorded),
        static_cast<unsigned long long>(stats_.gbuf_skip_cpu1_submeshes),
        static_cast<unsigned long long>(stats_.gbuf_skip_cpu1_full_models),
        static_cast<unsigned long long>(stats_.gbuf_mdi_rt7_frames),
        static_cast<unsigned long long>(stats_.gbuf_target_misses),
        static_cast<unsigned long long>(stats_.gb_drop_ib),
        static_cast<unsigned long long>(stats_.gb_drop_vtx),
        static_cast<unsigned long long>(stats_.gb_drop_pipe),
        static_cast<unsigned long long>(stats_.gb_drop_unexec),
        static_cast<unsigned long long>(stats_.gb_drop_seq),
        static_cast<unsigned long long>(stats_.vel_mdi_draws),
        static_cast<unsigned long long>(stats_.vel_draws_recorded),
        static_cast<unsigned long long>(stats_.vel_skip_cpu1_submeshes),
        static_cast<unsigned long long>(stats_.vel_skip_cpu1_full_models),
        static_cast<unsigned long long>(stats_.vel_drop_ib),
        static_cast<unsigned long long>(stats_.vel_drop_vtx),
        static_cast<unsigned long long>(stats_.vel_drop_tgt),
        static_cast<unsigned long long>(stats_.vel_drop_unexec),
        static_cast<unsigned long long>(stats_.vel_drop_seq),
        static_cast<unsigned long long>(stats_.fb_xpbd_cloth),
        static_cast<unsigned long long>(stats_.fb_chrmake_morph),
        static_cast<unsigned long long>(stats_.fb_unsupported_vfmt),
        static_cast<unsigned long long>(stats_.fb_no_bone_palette),
        static_cast<unsigned long long>(stats_.fb_over_budget),
        static_cast<unsigned long long>(stats_.fb_unresolved_vb), used_mib, cap_mib,
        slot_allocator_.ActiveSlotCount(),
        static_cast<unsigned long long>(slot_allocator_.TotalAllocs()),
        static_cast<unsigned long long>(slot_allocator_.TotalRetires()), stats_.last_gpu_tasks,
        stats_.last_gpu_verts, stats_.last_gpu_oob_clamps, stats_.last_gpu_zero_weights,
        static_cast<unsigned long long>(stats_.seq_ok),
        static_cast<unsigned long long>(stats_.seq_miss),
        static_cast<unsigned long long>(stats_.seq_miss),
        static_cast<unsigned long long>(stats_.ring_waits),
        static_cast<unsigned long long>(stats_.sh_rej.unarmed),
        static_cast<unsigned long long>(stats_.sh_rej.notask),
        static_cast<unsigned long long>(stats_.sh_rej.layer24),
        static_cast<unsigned long long>(stats_.sh_rej.matflg),
        static_cast<unsigned long long>(stats_.sh_rej.alpha),
        static_cast<unsigned long long>(stats_.sh_rej.sub_noskin),
        static_cast<unsigned long long>(stats_.sh_rej.lod_miss),
        static_cast<unsigned long long>(stats_.sh_rej.ib_unsup),
        static_cast<unsigned long long>(stats_.sh_rej.not_mixed),
        static_cast<unsigned long long>(stats_.sh_rej.rigid_mdl),
        static_cast<unsigned long long>(stats_.sh_rej.cut_spx),
        static_cast<unsigned long long>(stats_.sh_rej.cut_uv),
        static_cast<unsigned long long>(stats_.sh_rej.cut_ovr),
        static_cast<unsigned long long>(stats_.sh_rej.cut_pend),
        static_cast<unsigned long long>(stats_.sh_rej.cut_nobindless));

    if (gbuf_mode_ != GpuSkinGbufMode::Off) {
        LogGbufAuditStats("5s");
    }

    if (mode_ == GpuSkinningMode::Audit) {
        u64 calls_tot, r_pass, r_null, r_rdy, r_bone, r_dup, r_f1, r_lod, r_disp, r_nodyn;
        u64 bw_nodyn, nb_ng, nb_nsh, nb_oth;
        u64 vt_gx, vt_asm, vt_oth;
        std::array<u64, 4> rvas{};
        u32 rva_cnt = 0u;
        u64 p0_m, p0_s, p0_u, alt_m, alt_s, alt_u, in_c, in_cnt, in_s, in_u;
        {
            std::scoped_lock alk(g_audit_cov.mutex);
            calls_tot = g_audit_cov.calls_total;
            r_pass = g_audit_cov.rej_pass;
            r_null = g_audit_cov.rej_null_res;
            r_rdy = g_audit_cov.rej_not_ready;
            r_bone = g_audit_cov.rej_no_bones;
            r_dup = g_audit_cov.rej_dup_model;
            r_f1 = g_audit_cov.rej_flags1;
            r_lod = g_audit_cov.rej_lod;
            r_disp = g_audit_cov.rej_disp;
            r_nodyn = g_audit_cov.rej_not_skinned;
            bw_nodyn = g_audit_cov.audit_bw_no_dyn;
            nb_ng = g_audit_cov.nb_not_global;
            nb_nsh = g_audit_cov.nb_null_shadow;
            nb_oth = g_audit_cov.nb_other;
            vt_gx = g_audit_cov.vt_gxmodel;
            vt_asm = g_audit_cov.vt_asm;
            vt_oth = g_audit_cov.vt_other;
            rvas = g_audit_cov.vt_other_rvas;
            rva_cnt = g_audit_cov.vt_other_rva_cnt;
            p0_m = g_audit_cov.op3_p0_models;
            p0_s = g_audit_cov.op3_p0_submeshes;
            p0_u = g_audit_cov.unseen_op3_p0;
            alt_m = g_audit_cov.op3_alt_models;
            alt_s = g_audit_cov.op3_alt_submeshes;
            alt_u = g_audit_cov.unseen_op3_alt;
            in_c = g_audit_cov.inst_calls;
            in_cnt = g_audit_cov.inst_total_count;
            in_s = g_audit_cov.inst_submeshes;
            in_u = g_audit_cov.unseen_inst;
            g_audit_cov.ResetWindowCounters();
        }
        std::fprintf(
            stderr,
            "[VkGpuSkinning][audit-cov] calls=%llu | vtbl(gx=%llu asm=%llu other=%llu "
            "[0x%llx,0x%llx,0x%llx,0x%llx](%u)) | rej(pass=%llu null=%llu rdy=%llu bones=%llu "
            "dup=%llu f1=%llu lod=%llu disp=%llu nodyn=%llu) | nb(ng=%llu nsh=%llu oth=%llu) "
            "bw_nodyn=%llu\n"
            "[VkGpuSkinning][audit-cov] playback(GBuf): op3_p0=%llu(sub=%llu unseen=%llu) "
            "op3_alt=%llu(sub=%llu unseen=%llu) inst=%llu(cnt=%llu sub=%llu unseen=%llu)\n",
            static_cast<unsigned long long>(calls_tot), static_cast<unsigned long long>(vt_gx),
            static_cast<unsigned long long>(vt_asm), static_cast<unsigned long long>(vt_oth),
            static_cast<unsigned long long>(rvas[0]), static_cast<unsigned long long>(rvas[1]),
            static_cast<unsigned long long>(rvas[2]), static_cast<unsigned long long>(rvas[3]),
            rva_cnt, static_cast<unsigned long long>(r_pass),
            static_cast<unsigned long long>(r_null), static_cast<unsigned long long>(r_rdy),
            static_cast<unsigned long long>(r_bone), static_cast<unsigned long long>(r_dup),
            static_cast<unsigned long long>(r_f1), static_cast<unsigned long long>(r_lod),
            static_cast<unsigned long long>(r_disp), static_cast<unsigned long long>(r_nodyn),
            static_cast<unsigned long long>(nb_ng), static_cast<unsigned long long>(nb_nsh),
            static_cast<unsigned long long>(nb_oth), static_cast<unsigned long long>(bw_nodyn),
            static_cast<unsigned long long>(p0_m), static_cast<unsigned long long>(p0_s),
            static_cast<unsigned long long>(p0_u), static_cast<unsigned long long>(alt_m),
            static_cast<unsigned long long>(alt_s), static_cast<unsigned long long>(alt_u),
            static_cast<unsigned long long>(in_c), static_cast<unsigned long long>(in_cnt),
            static_cast<unsigned long long>(in_s), static_cast<unsigned long long>(in_u));
    }
}

} // namespace Vulkan
