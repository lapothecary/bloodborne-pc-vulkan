// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 (v1.3.8): GPU Compute Skinning + Dynamic/Skinned MDI — Phase A (`VkGpuSkinningPass`).
//
// Phase A (Step 3.1):
//   - Collects all visible skinned character/enemy/boss/weapon FLVER2 submeshes on CPU 1 inside
//     `GameEngine_MapModelObj_EmitToPass` (`0x1d6f9d0`), deduplicated per-frame by deterministic
//     `(GXModelIns*, GXModelMeshResource*, meshIdx)` identity with bone-palette deduplication per
//     `(GXModelIns*, GXModelMeshResource*)`.
//   - Enforces ironclad compatibility guards for `ClothXPBD` (`GXModelIns+0x490` -> `+0x40` /
//     `resolvedMat[0x2c]`) and `ChrMake / FaceGen` morphs (`GXModelIns+0x498`, mutable VB
//     `vbGpuObj[0x40] != 0`, or active Character Creator preview).
//   - Seals the per-frame snapshot into a 16-slot `seq`-indexed ring (`GpuSkinningSeqRing<16>`)
//     and emits `DirectVk::Op::GpuSkinningDispatch = 43u` at `(viewIdx=0, passId=0, subPass=0,
//     phase=1)` so CPU 3 executes `gpu_skinning.comp` strictly ONCE per frame BEFORE Shadows,
//     G-Buffer, and Velocity (`drop=0`, `lag=0`).
//   - Manages a persistent DeviceLocal ping-pong vertex pool (`curr/prev`, 32 B `GpuSkinnedVertex`
//     with `pos` at offset 0 for G-Buffer, Shadows, Character MV, and `v1.3.9` Dynamic RT BLAS)
//     via `GpuSkinSlotAllocator` with clean frame-age retirement (zero VRAM leaks on warp/despawn).
//   - Strictly `Set 0` push descriptors ONLY — never touches `Set 1` (Character MV) or `Set 2` (Bindless).
//   - Default in Step 3.1: `BB_GPU_SKINNING=0` (0 B VRAM, 0.000 ms CPU/GPU, 0 legacy changes).
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "buffers/buffer.h"
#include "common/types.h"
#include "render/bindless_registry_types.h"
#include "render/gpu_skinning_types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
class BufferCache;
class Image;
class TextureCache;
namespace DirectBuffers {
class Manager;
} // namespace DirectBuffers
} // namespace VideoCore

namespace Vulkan {

class BindlessRegistry;
struct GbufMdiRenderTargets;
class Instance;
class PipelineCache;
class Runtime;
class Scheduler;

/// CPU-1 captured skinned submesh entry awaiting CPU-3 BDA resolution & slot assignment.
struct GpuSkinningCpuTask {
    GpuSkinEntityKey key{};
    u64 src_vb0_va{0u};
    u64 src_vb1_va{0u};
    u32 src_vb0_bytes{0u};
    u32 src_vb1_bytes{0u};
    u32 bone_base_idx{0u};
    u32 bone_count{0u};
    u32 strides_packed{0u};
    u32 attr_pack0{0u};
    u32 attr_pack1{0u};
    u32 entity_hash_lo{0u};
    u32 gbuf_vfmt_meta{0u}; ///< Packed `GpuSkinGbufVfmt` (UV0/UV1 + Color BDA pulling metadata)
    u64 bone_palette_hash{0u}; ///< Non-zero XXH3_64bits of finalized world-space `shadow_buf_bones` (B3-1)
    u8 rt_only{0u}; ///< Stage 2B: 1 = RT-only task (rigid multi-bone `<Obj>`, FaceGen/mutable VB); ignored by raster MDI
};

/// Stage 2B RT-only CPU-1 captured extra skinned / multi-bone rigid `<Obj>` draw (empty when RT Off).
struct GpuSkinRtExtraCpuDraw {
    u32 task_idx{0u};
    u64 mat_key_hash{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u32 vfmt_meta{0u};
    u32 strides_packed{0u};
    u8 is_u32{0u};
    u8 is_cutout{0u};
    u8 cull_none{0u};
    u8 is_dynamic_prop{0u}; ///< 1 = multi-bone rigid `<Obj>` (`RtInstanceMask::DynamicProp`), 0 = Skinned
    u8 from_main{0u};
};

/// Stage 2B RT-only CPU-1 captured `ClothXPBD` draw (`cloth_begin[group_sub_idx]` override VB).
struct GpuSkinRtClothCpuDraw {
    u64 entity_sub_key{0u};
    u64 cloth_vb_va{0u};
    u32 cloth_blob_offset{0xFFFFFFFFu}; ///< 16B-aligned offset into `rt_cloth_vb_blob` (`0xFFFFFFFF` = fallback `cloth_vb_va`)
    u32 cloth_vb_bytes{0u};
    u64 uv_src_va{0u};
    u32 uv_src_bytes{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u32 vertex_count{0u};
    u64 mat_key_hash{0u};
    u16 vb0_stride{0u};
    u16 uv_stride{0u};
    u8 pos_off{0u};
    u8 nrm_off{0u};
    u8 uv_off{0u};
    u8 uv_fmt{0u};
    u8 is_u32{0u};
    u8 is_cutout{0u};
    u8 cull_none{0u};
    u8 has_nrm{0u};
    u8 has_uv{0u};
    u8 uv_is_pair{0u};
    u8 from_main{0u};
    u8 is_player{0u};
    float world_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float world_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
    float world_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
};

/// Stage 2B RT-only CPU-1 captured single-bone / non-global rigid `<Obj>` draw (empty when RT Off).
struct GpuSkinRtRigidCpuDraw {
    u64 vb0_va{0u};
    u32 vb0_bytes{0u};
    u64 vb1_va{0u};
    u32 vb1_bytes{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u32 vertex_count{0u};
    u64 mat_key_hash{0u};
    u16 vb0_stride{0u};
    u16 vb1_stride{0u};
    u8 pos_off{0u};
    u8 nrm_off{0u};
    u8 uv_off{0u};
    u8 uv_fmt{0u};
    u8 is_u32{0u};
    u8 is_cutout{0u};
    u8 cull_none{0u};
    u8 has_nrm{0u};
    u8 nrm_stream1{0u};
    u8 has_uv{0u};
    u8 uv_is_pair{0u};
    u8 uv_stream1{0u};
    u8 from_main{0u};
    u8 is_player{0u};
    float world_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float world_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
    float world_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
};

/// CPU-1 captured eligible Skinned G-Buffer candidate for Step 3.2B-1 Dry-Run Audit (zero legacy skip).
struct GpuSkinGbufCpuCandidate {
    u32 task_idx{0u};
    u64 mat_key_hash{0u};
    u64 tex_guest_addrs[kMatTexSlotCount]{};
    u16 tex_srgb_mask{0u};
    u16 tex_present_mask{0u};
    u32 sampler_wrap_pack{0u};
    float uv_scale01[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float uv_scale23[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float diffuse_tint[3]{1.0f, 1.0f, 1.0f};
    float alpha_pass{0.0f};
    float spec_tint[3]{1.0f, 1.0f, 1.0f};
    float gloss_scale{0.0f};
    float alpha_ref{0.0f};
    float dither_scale{0.0f};
    float blood_amount{0.0f};
    float inst_alpha{1.0f};
    float emissive_glow_scale{0.0f}; ///< PT-2B: extracted `g_GlowScale` for dynamic Emi materials
    u32 mat_flags{0u};
    u32 info8c{0u};
    u32 vfmt_meta{0u};
    u32 index_count{0u};
    u8 bucket{0u};      ///< `GpuSkinGbufBucket`
    u8 stencil_ref{0x09u};
    u8 cull_none{0u};
    u8 obs_flags{0u};   ///< b0=cm_spx b1=blood_nz b2=tex_ovr b3=param_ovr b4=mod_lst
    u8 is_emissive{0u}; ///< 1 = non-ghost Emi SPX / `g_EmissiveTexture` in slot 10 (PT-2B)
    char spx_name[48]{};
};

/// Step 3.2B-2: CPU-1 captured per-entity shading data for active Skinned G-Buffer MDI.
struct GpuSkinGbufCpuEntity {
    float sh_r[4]{};
    float sh_g[4]{};
    float sh_b[4]{};
    float env_w[4]{0.0f, 1.0f, 1.0f, 1.0f};
    float inst_alpha{1.0f};
    float rt1_z{1.0f};
    u64 light_env_handle{0ULL}; ///< `bundle.p30_light_env` (`{lo, hi}` for post-`0x2219540` resolve)
    u32 fallback_mat_id_u8{0u}; ///< Static `EnvProbeMap` fallback `probe+0x08`
    u32 env0_tsharp[8]{};
    u32 env1_tsharp[8]{};
    u32 paint_alb_tsharp[kMaxGpuSkinPaintSlotsPerEntity][8]{};
    u32 paint_spec_tsharp[kMaxGpuSkinPaintSlotsPerEntity][8]{};
    u8 has_env0{0u};
    u8 has_env1{0u};
    u8 has_paint_alb[kMaxGpuSkinPaintSlotsPerEntity]{};
    u8 has_paint_spec[kMaxGpuSkinPaintSlotsPerEntity]{};
};

/// Step 3.2B-2: CPU-1 captured per-FaceSet Skinned G-Buffer MDI draw referencing `snap.gbuf_entities`
/// and `snap.tasks`.
struct GpuSkinGbufCpuDraw {
    u32 entity_idx{0u};
    u32 task_idx{0u};
    u64 mat_key_hash{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u32 vfmt_meta{0u};
    u32 strides_packed{0u};
    float blood_amount{0.0f};
    u8 bucket{0u};        ///< `GpuSkinGbufBucket`
    u8 stencil_ref{0x09u};
    u8 cull_none{0u};
    u8 is_u32{0u};
    u8 paint_slot_idx{0u};  ///< `SelectGpuSkinPaintSlot(*(u32*)(resolved_mat + 0xe4))`
    u8 two_sided_trans{0u}; ///< Non-bloody `CutoutIbl` + `cull_none` (`ps_0f54e5f9` backface parity)
};

/// Step 3.2D: CPU-1 captured per-FaceSet 720p Skinned Velocity MDI draw (`Pass 0x2e` / `0x2f`).
struct GpuSkinVelCpuDraw {
    u32 task_idx{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u8 cull_none{0u};
    u8 is_u32{0u};
};

/// Resolved CPU-3 render targets passed from `Rasterizer::DirectSkinVelMdiDraw` to `ExecuteVelMdi`.
struct GpuSkinVelRenderTargets {
    vk::ImageView color_view{VK_NULL_HANDLE};
    vk::ImageLayout color_layout{vk::ImageLayout::eColorAttachmentOptimal};
    vk::Format color_format{vk::Format::eUndefined};
    vk::ClearColorValue color_clear_value{};
    bool color_is_clear{false};

    vk::ImageView depth_view{VK_NULL_HANDLE};
    vk::ImageLayout depth_layout{vk::ImageLayout::eDepthStencilAttachmentOptimal};
    vk::Format depth_format{vk::Format::eUndefined};
    bool has_stencil{false};

    u32 width{0u};
    u32 height{0u};
    u8 mb_fps_q4{16u};
    bool native_postfx{true};
    bool valid{false};
};

/// Complete CPU-1 per-frame skinned submesh snapshot passed via `GpuSkinningSeqRing<16>`.
struct GpuSkinningCpuSnapshot {
    u64 seq{0u};
    u32 total_skinned_submeshes{0u};
    u32 covered_submeshes{0u};
    u32 total_verts_planned{0u};
    u32 fb_xpbd_cloth{0u};
    u32 fb_chrmake_morph{0u};
    u32 fb_unsupported_vfmt{0u};
    u32 fb_no_bone_palette{0u};
    u32 fb_over_budget{0u};
    u32 single_stream_tasks{0u};
    u32 dual_stream_tasks{0u};
    u32 u16_bone_idx_tasks{0u};
    u32 unique_models{0u};
    u32 shadow_buf_bone_hits{0u};
    u32 mat_array_bone_fallbacks{0u};
    u32 shadow_draws_recorded{0u};
    u32 shadow_models_skipped_full{0u};
    u32 shadow_submeshes_skipped_total{0u};
    u32 gbuf_draws_recorded{0u};
    u32 gbuf_skip_cpu1_submeshes{0u};
    u32 gbuf_skip_cpu1_full_models{0u};
    u32 vel_draws_recorded{0u};
    u32 vel_skip_cpu1_submeshes{0u};
    u32 vel_skip_cpu1_full_models{0u};
    GpuSkinShadowRejStats shadow_rej{};
    GpuSkinGbufAuditStats gbuf_audit{};

    std::vector<GpuSkinningCpuTask> tasks;
    std::vector<GpuSkinBone3x4> bones;
    std::vector<GpuSkinShadowViewDesc> shadow_views;
    std::vector<u32> shadow_view_draw_counts;
    std::vector<GpuSkinShadowCpuDraw> shadow_draws;
    std::vector<GpuSkinGbufCpuCandidate> shadow_mat_candidates;
    std::vector<GpuSkinGbufCpuCandidate> gbuf_candidates;
    std::vector<GpuSkinGbufCpuEntity> gbuf_entities;
    std::vector<GpuSkinGbufCpuDraw> gbuf_draws;
    std::vector<GpuSkinVelCpuDraw> vel_draws;
    // Stage 2B RT-only capture arrays (strictly empty / 0 B when RT is Off).
    std::vector<GpuSkinRtExtraCpuDraw> rt_extra_draws;
    std::vector<GpuSkinRtClothCpuDraw> rt_cloth_draws;
    std::vector<u8> rt_cloth_vb_blob; ///< 16B-aligned live CPU `ClothXPBD` vertex bytes (`cloth_vb_prov+0x48`)
    std::vector<GpuSkinRtRigidCpuDraw> rt_rigid_draws;
    std::vector<GpuSkinGbufCpuCandidate> rt_mat_candidates;
};

/// Fast atomic queries for CPU-1 guest hooks (~1 ns when Off).
[[nodiscard]] bool GpuSkinningEnabledGlobal() noexcept;
[[nodiscard]] GpuSkinningMode GetGpuSkinningMode() noexcept;
/// True iff `BB_GPU_SKINNING == 1` (Active) AND live God Menu `Force Legacy (A/B)` is unchecked.
[[nodiscard]] bool IsGpuSkinningShadowMdiActiveGlobal() noexcept;
/// True iff `BB_GPU_SKINNING >= 1` AND `BB_GPU_SKIN_GBUF >= 1` (Audit or Active).
[[nodiscard]] bool GpuSkinGbufAuditEnabledGlobal() noexcept;
[[nodiscard]] GpuSkinGbufMode GetGpuSkinGbufMode() noexcept;
/// True iff `BB_GPU_SKINNING == 1`, `BB_GPU_SKIN_GBUF == 1`, Bindless is available, AND live God
/// Menu `Skinned G-Buffer: Force Legacy (A/B)` is unchecked.
[[nodiscard]] bool IsGpuSkinGbufMdiActiveGlobal() noexcept;
/// Returns the current CPU-1 staging `snap_seq` so `0x2295500` emits `DirectVk::Op::SkinGbufMdiDraw`
/// paired 1:1 with `DirectVk::Op::GpuSkinningDispatch(snap_seq)`.
[[nodiscard]] u64 GetCurrentGpuSkinningSnapSeqGlobal() noexcept;
/// Invoked on CPU 2 (`bb_gx_emit_skin_gbuf_mdi_draw`) right after `0x2219540`
/// (`LightEnvTable::CompactAndAssignIndices`) to capture camera + PS CB9 + live `mat_id_u8`s.
[[nodiscard]] bool SubmitGpuSkinGbufFrameGlobal(const GpuSkinGbufFrameSubmit& frame,
                                                const u8* light_mgr) noexcept;

/// True iff `BB_GPU_SKINNING == 1`, `BB_GPU_SKIN_VEL != 0`, NativePostFX is active, AND live
/// God Menu `Skinned Velocity: Force Legacy (A/B)` is unchecked. Independent of `BB_GPU_SKIN_GBUF`.
[[nodiscard]] bool IsGpuSkinVelMdiActiveGlobal() noexcept;
/// True iff `BB_GPU_SKIN_VEL` env kill-switch is enabled (regardless of live Force Legacy toggle).
[[nodiscard]] bool IsGpuSkinVelEnvEnabledGlobal() noexcept;
/// Invoked on CPU 2 (`bb_gx_emit_skin_vel_mdi_draw`) at `(subPass=0x2f, phase=1)` to capture the
/// frame's camera CB independently of Skinned G-Buffer MDI.
[[nodiscard]] bool SubmitGpuSkinVelFrameGlobal(const GpuSkinVelFrameSubmit& frame) noexcept;

/// Step 3.2D: CPU-1 720p Skinned Velocity MDI collector & safe selective legacy skip invoked from
/// `GameEngine_ModelDraw_FilterAndDispatch` (`0x224df10:7057`) strictly on Main Scene (`pass_id ==
/// 0x3e`, `view_idx == 0`, `pass_ctx[0x52d] != 0`). Returns full/partial skip masks for
/// `b_vel{0x2fu, 7u, 0xffu}` while keeping Havok cloth, hybrid meshes, and rigid props on legacy.
[[nodiscard]] GpuSkinVelCollectResult CollectGpuSkinningVelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, u64 cloth_hook_vtbl, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo,
    u64 vis_hi, u32 requested_lod, bool allow_mixed_skip) noexcept;

/// Step 3.2B-2: CPU-1 Skinned G-Buffer MDI collector & Audit observer invoked from
/// `GameEngine_ModelDraw_FilterAndDispatch` (`0x224df10`) strictly on Main Scene (`pass_id == 0x3e`,
/// `view_idx == 0`). Returns legacy skip masks ONLY in Active mode (`BB_GPU_SKIN_GBUF=1` and not
/// Force Legacy) for covered `{4,5,1}/{4,5,4}/{4,5,5}` submeshes whose Bindless materials are ready.
[[nodiscard]] GpuSkinGbufCollectResult CollectGpuSkinningGbufGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, void* p30_light_env, void* p48_extra_cb, u64 cloth_hook_vtbl,
    u32 pass_mode, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo, u64 vis_hi, u32 requested_lod,
    u64 ge_image_base, bool allow_mixed_skip) noexcept;

/// Arms a shadow view (`passId` in `1..0x34` or `0x3d`) on CPU 1 so `CollectGpuSkinningModelGlobal`
/// records opaque skinned shadow draws for this exact pass. Returns false if disabled/full.
[[nodiscard]] bool BeginGpuSkinShadowViewGlobal(const GpuSkinShadowViewDesc& desc,
                                                u64& out_snap_seq, u32& out_view_idx) noexcept;

/// Unarms `pass_id` after scene traversal and returns how many skinned shadow draws were recorded
/// for `view_idx` (0 means caller skips emitting `DirectVk::Op::SkinShadowMdiDraw`).
[[nodiscard]] u32 EndGpuSkinShadowViewGlobal(u32 pass_id, u32 view_idx) noexcept;

/// CPU-1 thread-safe class-agnostic collector invoked from `GameEngine_ModelDraw_FilterAndDispatch`
/// (`0x224df10`), covering `0x1d6f9d0` (`GXModelIns`), `0x1d181c0` (`SprjAsmModelDrawEntity`),
/// and all other callers WITHOUT ever dereferencing caller-specific `entity_id` struct offsets.
/// When `pass_id` is armed for Skinned Shadow MDI, also emits shadow draws for covered opaque
/// skinned submeshes and returns exact legacy skip masks (`skip_entire_shadow_emit` / `clear_vis`).
[[nodiscard]] GpuSkinShadowCollectResult CollectGpuSkinningModelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const void* custom_hook,
    u64 cloth_hook_vtbl, u64 disp_lo, u64 disp_hi, u32 pass_id, u64 ge_image_base,
    u32 requested_lod = 0u, u32 shadow_mat_mask = 0u, u64 vis_lo = ~0ULL, u64 vis_hi = ~0ULL,
    bool allow_mixed_skip = false, const u8* emit_params = nullptr,
    const u8* draw_param_src = nullptr) noexcept;

/// Playback source identifier for Audit-only (`BB_GPU_SKINNING == 2`) coverage comparison.
enum class GpuSkinAuditDrawSrc : u8 {
    Op3P0 = 0,
    Op3Alt = 1,
    Instanced = 2,
};

/// Audit-only (`BB_GPU_SKINNING == 2`) observer invoked from `SingleModelDraw_Op3` (`0x2250690`)
/// and `InstancedDraw_RecordPass` (`0x2254a10`) for G-Buffer draws to detect any skinned model
/// bypassing `0x224df10` or filtered before `total_skinned_submeshes`. Zero cost in Off/Active.
void AuditObservePlaybackDrawGlobal(GpuSkinAuditDrawSrc src, const u8* model_res,
                                    u64 entity_vtbl_rva, s32 pass_type, u32 count, u64 disp_lo,
                                    u64 disp_hi) noexcept;

/// Marks entry/exit of `GameEngine_ScenePass_Execute` (`0x0ec4ec0`) on CPU 1. Because `ParFor`
/// (`0x21b6f10`) executes CSM (`sub_229cb70`) and Main Scene (`sub_2297000`) concurrently on
/// separate workers, deferring the actual frame seal until AFTER `ParFor` joins guarantees zero
/// race on `pending_seq` and `g_armed_shadow_view_by_pass[1..4, 0x3d]`.
void EnterScenePassExecuteGlobal() noexcept;
[[nodiscard]] u64 LeaveScenePassExecuteAndSealIfPendingGlobal() noexcept;

/// Called from `sub_2297000` (`passId == 0x3e && !isChildView`): when inside `ScenePass_Execute`,
/// reserves the current `pending_seq` (marking `seal_pending = true`) so all parallel CSM/local
/// shadow workers keep sharing the exact same `seq` until `ParFor` joins; outside `ScenePass_Execute`
/// (e.g. unit tests), seals immediately.
[[nodiscard]] u64 SealOrReserveGpuSkinningFrameGlobal() noexcept;

/// Seals the CPU-1 frame snapshot into `GpuSkinningSeqRing<16>` and returns its monotonic `snap_seq`
/// (`>= 1`, or `0` when `BB_GPU_SKINNING == 0`).
[[nodiscard]] u64 SealGpuSkinningFrameGlobal() noexcept;

/// Consumes a sealed snapshot by `snap_seq` for unit testing (`test_gpu_skinning.cpp`).
[[nodiscard]] std::optional<GpuSkinningCpuSnapshot> FetchGpuSkinningSnapshotForTest(u64 seq);

/// Thread-safe monotonic telemetry snapshot exported for God Menu & `[AB-SNAPSHOT]`.
struct GpuSkinningGlobalTelemetry {
    GpuSkinningMode mode{GpuSkinningMode::Off};
    GpuSkinGbufMode gbuf_mode{GpuSkinGbufMode::Off};
    u64 frames_dispatched{0u};
    u64 empty_frames{0u};
    u64 total_submeshes{0u};
    u64 covered_submeshes{0u};
    u64 prev_valid_submeshes{0u};
    u64 total_verts_skinned{0u};
    u64 total_bones_uploaded{0u};
    u64 single_stream_tasks{0u};
    u64 dual_stream_tasks{0u};
    u64 u16_bone_idx_tasks{0u};
    u64 fb_xpbd_cloth{0u};
    u64 fb_chrmake_morph{0u};
    u64 fb_unsupported_vfmt{0u};
    u64 fb_no_bone_palette{0u};
    u64 fb_over_budget{0u};
    u64 fb_unresolved_vb{0u};
    u64 seq_ok{0u};
    u64 seq_miss{0u};
    u64 ring_waits{0u};
    u64 shadow_mdi_views{0u};
    u64 shadow_mdi_draws{0u};
    u64 shadow_mdi_cutout_draws{0u};
    u64 shadow_mdi_indices{0u};
    u64 shadow_draws_recorded{0u};
    u64 shadow_skip_cpu1_submeshes{0u};
    u64 shadow_skip_cpu1_full_models{0u};
    u64 shadow_target_misses{0u};
    u64 sh_drop_ib{0u};
    u64 sh_drop_vtx{0u};
    u64 sh_drop_unexec_views{0u};
    u64 sh_drop_unexec_draws{0u};
    u64 sh_drop_seq{0u};
    u64 gbuf_mdi_draws{0u};
    u64 gbuf_mdi_indices{0u};
    u64 gbuf_mdi_rt7_frames{0u};
    u64 gbuf_draws_recorded{0u};
    u64 gbuf_skip_cpu1_submeshes{0u};
    u64 gbuf_skip_cpu1_full_models{0u};
    u64 gbuf_target_misses{0u};
    u64 gb_drop_ib{0u};
    u64 gb_drop_vtx{0u};
    u64 gb_drop_pipe{0u};
    u64 gb_drop_unexec{0u};
    u64 gb_drop_seq{0u};
    u64 vel_mdi_draws{0u};
    u64 vel_mdi_indices{0u};
    u64 vel_draws_recorded{0u};
    u64 vel_skip_cpu1_submeshes{0u};
    u64 vel_skip_cpu1_full_models{0u};
    u64 vel_drop_ib{0u};
    u64 vel_drop_vtx{0u};
    u64 vel_drop_tgt{0u};
    u64 vel_drop_unexec{0u};
    u64 vel_drop_seq{0u};
    u32 used_verts{0u};
    u32 max_verts{0u};
    u32 active_slots{0u};
};

struct SkinGbufBisectTexInfo {
    u16 slot{0xFFFFu};
    u64 guest_va{0u};
    u32 width{0u};
    u32 height{0u};
    u32 vk_format{0u};
    u8 is_srgb{0u};
    u8 is_gpu_rt{0u};
    u8 live{0u};
    /// Live Set 2 vs Legacy TextureCache consistency diagnostic (populated strictly while bisecting):
    u16 lookup_slot{0xFFFFu};
    u16 lookup_depth{0u};
    u16 cache_overlaps{0u};
    u8 view_match{2u}; ///< 1 = Set 2 VkImageView matches direct_assets_by_addr, 0 = MISMATCH, 2 = n/a
    u8 same_backing{0u};
};

struct SkinGbufBisectInfo {
    bool valid{false};
    bool in_current_frame{false};
    u32 total_visible{0u};
    u32 selected_ordinal{0u}; ///< 1-based ordinal in the frozen snapshot
    u64 model_ins_ptr{0u};
    u64 mat_key_hash{0u};
    u32 mesh_idx{0u};
    u32 index_count{0u};
    u32 first_index{0u};
    u32 mat_id{0u};
    u32 lset{0u};
    u16 paint_alb_slot{0u};
    u16 paint_spec_slot{1u};
    float blood_amount{0.0f};
    float alpha_cutoff{0.0f};
    float dither_scale{0.0f};
    u8 is_cutout{0u};
    u8 cull_none{0u};
    u8 stencil_ref{0x09u};
    u8 paint_slot_idx{0u};
    u8 paint_bypassed{0u};
    u8 mat_dirty_pending{0u};
    /// [0]=Diff0, [1]=Norm0, [2]=Spec0, [3]=Shin0
    std::array<SkinGbufBisectTexInfo, 4> mat_tex{};
    /// Exact runtime shading inputs for side-by-side comparison against `[LegacyDrawBisect]`.
    bool has_shade{false};
    std::array<float, 3> alb{};
    std::array<float, 3> spec{};
    float gloss_scale{0.0f};
    float alpha_pass{0.0f};
    float global_spec_scale{0.0f};
    float rt1_z{0.0f};
    float inst_alpha{0.0f};
    float mip_bias{0.0f};
    u16 samp_slot{0u};
    u16 env0_slot{0u};
    u16 env1_slot{0u};
    u16 env0_dim{0u};
    u16 env1_dim{0u};
    u64 env0_va{0u};
    u64 env1_va{0u};
    u64 env0_view_handle{0u};
    u64 env1_view_handle{0u};
    std::array<float, 4> env_w{};
    std::array<float, 4> sh_r{};
    std::array<float, 4> sh_g{};
    std::array<float, 4> sh_b{};
    std::array<float, 2> uv_diff0{};
    std::array<float, 2> uv_norm0{};
    std::array<float, 3> eye_xyz{};
};

inline constexpr u32 kMaxSkinGbufBisectRangeDraws = 32u;

struct SkinGbufBisectRangeSnapshot {
    u32 total_visible{0u};
    u32 range_min{0u}; ///< 1-based inclusive
    u32 range_max{0u}; ///< 1-based inclusive
    bool truncated{false};
    std::vector<SkinGbufBisectInfo> draws;
};

/// CPU-3 Vulkan executor for Stage 3 GPU Compute Skinning (Phase A compute + Phase B Skinned Shadow MDI).
class VkGpuSkinningPass {
public:
    VkGpuSkinningPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                      BindlessRegistry* bindless = nullptr,
                      PipelineCache* pipeline_cache = nullptr);
    ~VkGpuSkinningPass();

    VkGpuSkinningPass(const VkGpuSkinningPass&) = delete;
    VkGpuSkinningPass& operator=(const VkGpuSkinningPass&) = delete;

    /// Startup PSO prewarm (invoked on `bb:PsoPrewarm` before gameplay; safe no-op when Off).
    void PrewarmPipelines(bool motion_mrt);

    [[nodiscard]] bool IsEnabled() const noexcept { return mode_ != GpuSkinningMode::Off; }
    [[nodiscard]] GpuSkinningMode Mode() const noexcept { return mode_; }
    [[nodiscard]] bool IsGbufAuditEnabled() const noexcept {
        return mode_ != GpuSkinningMode::Off && gbuf_mode_ != GpuSkinGbufMode::Off;
    }
    [[nodiscard]] GpuSkinGbufMode GbufMode() const noexcept { return gbuf_mode_; }
    [[nodiscard]] const GpuSkinningPoolProfile& PoolProfile() const noexcept { return pool_; }

    /// Records the live 6-MRT / 7-MRT (`0xBF` ObjectMotion) G-Buffer target state observed on CPU 3.
    void ObserveLiveGbufTargets(const GpuSkinGbufTargetAudit& audit) noexcept;

    /// Called once at the start of every rendered frame on CPU 3.
    void OnFrameStart() noexcept;

    /// Executes `gpu_skinning.comp` once for the exact CPU-1 `snap_seq` delivered in-band by
    /// `DirectVk::Op::GpuSkinningDispatch = 43u` BEFORE Shadows, G-Buffer, and Velocity.
    bool ExecuteCompute(u64 snap_seq, VideoCore::DirectBuffers::Manager& direct_buffers,
                        VideoCore::BufferCache& buffer_cache);

    /// Draws all covered opaque skinned shadow submeshes for `(snap_seq, view_idx)` straight out
    /// of `curr_skinned_vb` inside the active CSM (`live_csm_atlas` / `CsmDynamicAtlas`) or Local
    /// Shadow (`VSM` / `PCSS`) pass with zero redundant bone skinning or extra RenderPass breaks.
    bool ExecuteShadowMdi(u64 snap_seq, u32 view_idx, VideoCore::Image* csm_live_img,
                          VideoCore::Image* local_color_img, u32 local_color_layer,
                          VideoCore::Image* local_depth_img, u32 local_depth_layer,
                          bool is_pcss_mode);

    struct ResolvedGbufDraw {
        vk::Buffer ib_handle{VK_NULL_HANDLE};
        u64 ib_offset{0u};
        u8 is_u32{0u};
        u8 bucket{0u};
        u8 cull_none{0u};
        u8 stencil_ref{0x09u};
        u8 paint_slot_idx{0u};
        u8 bisect_skip{0u};
        GpuSkinGbufBisectKey bisect_key{};
        GpuSkinGbufDrawDesc gpu_desc{};
    };

    /// B6-3: Pre-built Skinned G-Buffer MDI draw packet prepared strictly OUTSIDE Dynamic
    /// Rendering so `VkGbufMdiPass` can record Static + Skinned G-Buffer MDI in ONE RenderPass!
    struct PreparedGbufMdi {
        bool valid{false};
        u32 slot_idx{0u};
        u32 draw_count{0u};
        u64 frame_indices{0u};
        u32 width{0u};
        u32 height{0u};
        float jitter_x{0.0f};
        float jitter_y{0.0f};
        u32 stencil_compare_mask{0xFFu};
        u32 stencil_write_mask{0xFFu};
        vk::PipelineLayout layout{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> sets012{};
        vk::Pipeline p_op_back{VK_NULL_HANDLE};
        vk::Pipeline p_op_none{VK_NULL_HANDLE};
        vk::Pipeline p_cut_back{VK_NULL_HANDLE};
        vk::Pipeline p_cut_none{VK_NULL_HANDLE};
        GpuSkinGbufFrameSubmit fsub{};
        std::vector<ResolvedGbufDraw> draws;
    };

    /// B6-3 Phase 1: Resolves EnvMap/PaintTex + flushes image layout transitions + uploads UBO/
    /// SSBOs + updates Set 0 strictly OUTSIDE RenderPass.
    [[nodiscard]] PreparedGbufMdi PrepareGbufMdi(u64 snap_seq,
                                                 const GbufMdiRenderTargets& render_targets,
                                                 VideoCore::TextureCache& texture_cache);

    /// B6-3 Phase 2a: Records Skinned G-Buffer MDI draws INLINE inside an ALREADY-OPEN G-Buffer
    /// Dynamic Rendering pass (0 RenderPass breaks, 0 ROP flush).
    void RecordPreparedGbufMdiInline(PreparedGbufMdi& prep);

    /// B6-3 Phase 2b: Standalone fallback when Static G-Buffer MDI did not render or could not
    /// host inline draws (opens/closes its own Dynamic Rendering pass cleanly).
    bool ExecutePreparedGbufMdiStandalone(PreparedGbufMdi& prep,
                                          const GbufMdiRenderTargets& render_targets,
                                          bool already_cleared);

    /// B6-3 Phase 3: Stamps ring fence tick, saves `prev_gbuf_*` camera state, updates telemetry.
    void FinalizePreparedGbufMdi(const PreparedGbufMdi& prep, bool motion_mrt);

    /// Step 3.2B-2: Convenience standalone entry point (`PrepareGbufMdi` + `Standalone`).
    bool ExecuteGbufMdi(u64 snap_seq, const GbufMdiRenderTargets& render_targets,
                        bool already_cleared, VideoCore::TextureCache& texture_cache);

    /// Clears queued Skinned G-Buffer draws cleanly on live Force-Legacy toggle (no false drops).
    void ClearActiveGbufState() noexcept;

    /// Thread-safe global snapshot exchange for the Unified Draw & MDI Bisector (Skinned G-Buffer).
    static void PublishSkinGbufBisectInfoGlobal(const SkinGbufBisectInfo& info) noexcept;
    [[nodiscard]] static SkinGbufBisectInfo SnapshotSkinGbufBisectInfoGlobal() noexcept;
    static void PublishSkinGbufBisectRangeGlobal(SkinGbufBisectRangeSnapshot range) noexcept;
    [[nodiscard]] static SkinGbufBisectRangeSnapshot SnapshotSkinGbufBisectRangeGlobal() noexcept;
    static bool PinSkinGbufDrawGlobal(const GpuSkinGbufPinEntry& entry) noexcept;
    static bool UnpinSkinGbufDrawGlobal(const GpuSkinGbufBisectKey& key) noexcept;
    static void ClearSkinGbufPinsGlobal() noexcept;
    [[nodiscard]] static u32 GetSkinGbufPinCountGlobal() noexcept;
    [[nodiscard]] static std::vector<GpuSkinGbufPinEntry> SnapshotSkinGbufPinsGlobal() noexcept;

    /// Step 3.2D: Draws all covered 720p Skinned Motion Blur / Object-Velocity submeshes (`Pass 0x2e`
    /// / `subPass=0x2f`) immediately inside `Rasterizer::DirectSkinVelMdiDraw` directly from
    /// `curr_skinned_vb` & `prev_skinned_vb` (0 textures, 0 Set 1/2, <= 2 PSO binds).
    bool ExecuteVelMdi(u64 snap_seq, const GpuSkinVelRenderTargets& render_targets);

    /// Fast query before resolving targets in `DirectSkinVelMdiDraw` (preserves pending clears when 0 draws).
    [[nodiscard]] bool HasVelDrawsForSeq(u64 snap_seq) const noexcept {
        return snap_seq != 0ULL && active_vel_snap_seq_ == snap_seq && !active_vel_draws_.empty();
    }

    /// Peeks the explicit Pass `0x2e` `velWrap`/`halfDepth` raw GNM registers submitted on CPU 2
    /// for `snap_seq` without consuming the ring slot (`ExecuteVelMdi` / `ConsumeEmptyVelFrame`
    /// consumes it). Returns false if no matching frame packet is queued.
    [[nodiscard]] bool PeekVelTargetsForSeq(u64 snap_seq, GpuSkinVelRawTargets& out) const noexcept;

    /// Consumes an empty velocity frame's camera CB (`prev_vel_*` tracking) without touching render targets.
    void ConsumeEmptyVelFrame(u64 snap_seq) noexcept;

    /// Clears queued Skinned Velocity draws cleanly on live Force-Legacy toggle (no false drops).
    void ClearActiveVelState() noexcept;

    void NoteShadowTargetMiss() noexcept { ++stats_.shadow_target_misses; }
    void NoteGbufTargetMiss() noexcept { ++stats_.gbuf_target_misses; }
    void NoteVelTargetMiss() noexcept {
        ++stats_.vel_drop_tgt;
        PublishTelemetry();
    }

    /// Read-only accessors for Phase B consumers (G-Buffer / Shadows / MV / RT BLAS).
    struct RtSkinnedMeshDraw {
        u32 slot_id{0u};
        u32 vtx_off{0u};
        u32 vertex_count{0u};
        u64 ib_bda{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u64 src_vb0_bda{0u};
        u64 src_vb1_bda{0u};
        u32 vfmt_meta{0u};
        u32 strides_packed{0u};
        u32 bindless_mat_id{0u};
        u8 is_u32{0u};
        u8 is_cutout{0u};
        u8 cull_none{0u};
        u8 is_dynamic_prop{0u}; ///< 1 = multi-bone rigid `<Obj>` (`RtInstanceMask::DynamicProp`)
        u8 is_player{0u};       ///< 1 = local PlayerIns body/weapon (`RtInstanceMask::Player`, #33)
        u8 is_emissive{0u};     ///< 1 = dynamic Emi material (`kRtMetaFlagEmissive`, PT-2B)
    };

    /// Stage 2B: Resolved CPU-simulated `ClothXPBD` draw ready for Dynamic BLAS Refit (`eUpdate`).
    struct RtClothMeshDraw {
        u64 entity_sub_key{0u};
        u64 cloth_vb_bda{0u};
        u32 cloth_blob_offset{0xFFFFFFFFu}; ///< 16B-aligned offset into `ActiveRtClothVbBlob()`
        u32 cloth_vb_bytes{0u};
        u64 uv_src_bda{0u};
        u64 ib_bda{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u32 vertex_count{0u};
        u32 bindless_mat_id{0u};
        u16 vb0_stride{0u};
        u16 uv_stride{0u};
        u8 pos_off{0u};
        u8 nrm_off{0u};
        u8 uv_off{0u};
        u8 uv_fmt{0u};
        u8 is_u32{0u};
        u8 is_cutout{0u};
        u8 cull_none{0u};
        u8 has_nrm{0u};
        u8 has_uv{0u};
        u8 uv_is_pair{0u};
        u8 is_player{0u}; ///< 1 = local PlayerIns cloth (`RtInstanceMask::Player`, #33)
        u8 is_emissive{0u}; ///< 1 = dynamic cloth Emi material (`kRtMetaFlagEmissive`, PT-2B)
        float world_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
        float world_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
        float world_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
    };

    /// Stage 2B: Resolved animated / non-MDI rigid `<Obj>` draw ready for cached Rigid BLAS + live TLAS transform.
    struct RtRigidMeshDraw {
        u64 vb0_bda{0u};
        u64 vb1_bda{0u};
        u64 ib_bda{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u32 vertex_count{0u};
        u32 bindless_mat_id{0u};
        u16 vb0_stride{0u};
        u16 vb1_stride{0u};
        u8 pos_off{0u};
        u8 nrm_off{0u};
        u8 uv_off{0u};
        u8 uv_fmt{0u};
        u8 is_u32{0u};
        u8 is_cutout{0u};
        u8 cull_none{0u};
        u8 has_nrm{0u};
        u8 nrm_stream1{0u};
        u8 has_uv{0u};
        u8 uv_is_pair{0u};
        u8 uv_stream1{0u};
        u8 is_player{0u}; ///< 1 = local PlayerIns rigid weapon/attire (`RtInstanceMask::Player`, #33)
        u8 is_emissive{0u}; ///< 1 = dynamic rigid `<Obj>` Emi material (`kRtMetaFlagEmissive`, PT-2B)
        float world_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
        float world_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
        float world_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
    };

    void SetRtCaptureEnabled(bool enabled) noexcept;
    [[nodiscard]] const std::vector<RtSkinnedMeshDraw>& ActiveRtSkinnedDraws() const noexcept {
        return active_rt_skinned_;
    }
    [[nodiscard]] const std::vector<RtClothMeshDraw>& ActiveRtClothDraws() const noexcept {
        return active_rt_cloth_;
    }
    [[nodiscard]] const std::vector<u8>& ActiveRtClothVbBlob() const noexcept {
        return active_rt_cloth_vb_blob_;
    }
    [[nodiscard]] const std::vector<RtRigidMeshDraw>& ActiveRtRigidDraws() const noexcept {
        return active_rt_rigid_;
    }
    [[nodiscard]] u64 ActiveRtDirectEraseGen() const noexcept {
        return active_rt_direct_erase_gen_;
    }
    [[nodiscard]] static u64 CombineRtMemoryEpoch(u64 db_erase_gen, u64 bc_residency_gen) noexcept {
        const u64 h = (db_erase_gen * 0x9e3779b97f4a7c15ULL) ^
                      (bc_residency_gen * 0xbf58476d1ce4e5b9ULL) ^ 0x94d049bb133111ebULL;
        return (h != 0u) ? h : 1u;
    }
    [[nodiscard]] u64 SkinFrameIdx() const noexcept { return skin_frame_idx_; }

    [[nodiscard]] vk::Buffer CurrSkinnedVb() const noexcept {
        return vb_pool_[curr_bank_] ? vb_pool_[curr_bank_]->Handle() : VK_NULL_HANDLE;
    }
    [[nodiscard]] vk::Buffer PrevSkinnedVb() const noexcept {
        return vb_pool_[curr_bank_ ^ 1u] ? vb_pool_[curr_bank_ ^ 1u]->Handle() : VK_NULL_HANDLE;
    }
    [[nodiscard]] vk::DeviceAddress CurrSkinnedVbBda() const noexcept {
        return vb_pool_[curr_bank_] ? vb_pool_[curr_bank_]->buffer.bda_addr : 0u;
    }
    [[nodiscard]] vk::DeviceAddress PrevSkinnedVbBda() const noexcept {
        return vb_pool_[curr_bank_ ^ 1u] ? vb_pool_[curr_bank_ ^ 1u]->buffer.bda_addr : 0u;
    }

    [[nodiscard]] static GpuSkinningGlobalTelemetry SnapshotTelemetryGlobal() noexcept;

private:
    struct FrameRingSlot {
        std::unique_ptr<VideoCore::Buffer> tasks_buf;     ///< Stream: `GpuSkinDispatchTask[max_tasks]`
        std::unique_ptr<VideoCore::Buffer> bones_buf;     ///< Stream: `GpuSkinBone3x4[max_bones]`
        std::unique_ptr<VideoCore::Buffer> wg_map_buf;    ///< Stream: `u32[MaxWgMapEntries]`
        std::unique_ptr<VideoCore::Buffer> stats_dev_buf; ///< DeviceLocal: `GpuSkinStatsGpu` (32 B)
        std::unique_ptr<VideoCore::Buffer> stats_rb_buf;  ///< HostCached: throttled stats readback
        u64 last_used_tick{0u};
        bool pending_readback{false};
    };

    struct PendingAuditVerify {
        bool active{false};
        bool has_vb1{false};
        u64 gpu_tick{0u};
        u32 sample_vtx_count{0u};
        u64 src0_bytes{0u};
        u64 src1_bytes{0u};
        GpuSkinDispatchTask task{};
        std::vector<GpuSkinBone3x4> bones;
    };

    enum class ShadowMode : u8 {
        LocalPcss = 0u,
        LocalVsm = 1u,
        CsmDepth = 2u,
    };

    struct ShadowPipeKey {
        vk::Format color_fmt{vk::Format::eUndefined};
        vk::Format depth_fmt{vk::Format::eUndefined};
        u8 mode{0u};
        u8 cull_none{0u};
        u8 has_stencil{0u};
        bool operator==(const ShadowPipeKey& o) const noexcept = default;
    };

    struct ShadowPipeKeyHash {
        std::size_t operator()(const ShadowPipeKey& k) const noexcept {
            u64 h = static_cast<u64>(static_cast<u32>(k.color_fmt)) * 0x9e3779b97f4a7c15ULL;
            h ^= static_cast<u64>(static_cast<u32>(k.depth_fmt)) * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(k.mode) << 8u) | (static_cast<u64>(k.cull_none) << 4u) |
                 k.has_stencil;
            return static_cast<std::size_t>(h ^ (h >> 27u));
        }
    };

    struct ResolvedShadowDraw {
        vk::Buffer ib_handle{VK_NULL_HANDLE};
        u64 ib_offset{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        s32 vertex_offset{0};
        u32 cutout_desc_idx{0u};
        u8 is_u32{0u};
        u8 cull_none{0u};
        u8 is_cutout{0u};
        u8 pad{0u};
    };

    struct ShadowCutoutRingSlot {
        std::unique_ptr<VideoCore::Buffer> descs_buf; ///< Stream: `GpuSkinShadowCutoutDrawDesc[16384]`
        vk::DescriptorSet set0{VK_NULL_HANDLE};
        u64 last_used_tick{0u};
    };

    struct ResolvedShadowView {
        GpuSkinShadowViewDesc desc{};
        std::vector<ResolvedShadowDraw> draws;
        bool executed{false};
    };

    struct GbufRingSlot {
        std::unique_ptr<VideoCore::Buffer> draws_buf;    ///< Stream: `GpuSkinGbufDrawDesc[4096]`
        std::unique_ptr<VideoCore::Buffer> entities_buf; ///< Stream: `GpuSkinGbufEntityCb[1024]`
        std::unique_ptr<VideoCore::Buffer> ubo_buf;      ///< Stream: `GpuSkinGbufFrameUbo` (176 B)
        vk::DescriptorSet set0{VK_NULL_HANDLE};
        u64 last_used_tick{0u};
        bool fallbacks_written{false};
        u32 prev_env_count{0u};
        u32 prev_paint_count{0u};
    };

    struct GbufPipeKey {
        std::array<vk::Format, 6> color_fmts{};
        vk::Format depth_fmt{vk::Format::eUndefined};
        bool motion_mrt{false};
        bool operator==(const GbufPipeKey& o) const noexcept = default;
    };

    struct GbufPipeKeyHash {
        std::size_t operator()(const GbufPipeKey& k) const noexcept {
            u64 h = static_cast<u64>(static_cast<u32>(k.depth_fmt)) * 0x9e3779b97f4a7c15ULL;
            for (vk::Format f : k.color_fmts) {
                h ^= static_cast<u64>(static_cast<u32>(f)) * 0xbf58476d1ce4e5b9ULL;
                h = (h << 11u) | (h >> 53u);
            }
            if (k.motion_mrt) {
                h ^= 0x94d049bb133111ebULL;
            }
            return static_cast<std::size_t>(h ^ (h >> 27u));
        }
    };

    struct GbufPipeSet {
        vk::UniquePipeline opaque_back;
        vk::UniquePipeline opaque_none;
        vk::UniquePipeline cutout_back;
        vk::UniquePipeline cutout_none;
    };

    // Step 3.2D: 720p Skinned Velocity MDI ring, pipeline cache, and resolved draw structs.
    struct VelRingSlot {
        std::unique_ptr<VideoCore::Buffer> draws_buf; ///< Stream: `GpuSkinVelDrawDesc[4096]`
        std::unique_ptr<VideoCore::Buffer> ubo_buf;   ///< Stream: `GpuSkinVelFrameUbo` (176 B)
        vk::DescriptorSet set0{VK_NULL_HANDLE};
        u64 last_used_tick{0u};
    };

    struct VelPipeKey {
        vk::Format color_fmt{vk::Format::eUndefined};
        vk::Format depth_fmt{vk::Format::eUndefined};
        u8 cull_none{0u};
        u8 has_stencil{0u};
        bool operator==(const VelPipeKey& o) const noexcept = default;
    };

    struct VelPipeKeyHash {
        std::size_t operator()(const VelPipeKey& k) const noexcept {
            u64 h = static_cast<u64>(static_cast<u32>(k.color_fmt)) * 0x9e3779b97f4a7c15ULL;
            h ^= static_cast<u64>(static_cast<u32>(k.depth_fmt)) * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(k.cull_none) << 1u) | static_cast<u64>(k.has_stencil);
            return static_cast<std::size_t>(h ^ (h >> 27u));
        }
    };

    struct ResolvedVelDraw {
        vk::Buffer ib_handle{VK_NULL_HANDLE};
        u64 ib_offset{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u8 is_u32{0u};
        u8 cull_none{0u};
        GpuSkinVelDrawDesc gpu_desc{};
    };

    struct Telemetry {
        u64 frames_dispatched{0u};
        u64 empty_frames{0u};
        u64 seq_ok{0u};
        u64 seq_miss{0u};
        u64 ring_waits{0u};
        u64 total_submeshes{0u};
        u64 covered_submeshes{0u};
        u64 prev_valid_submeshes{0u};
        u64 fb_xpbd_cloth{0u};
        u64 fb_chrmake_morph{0u};
        u64 fb_unsupported_vfmt{0u};
        u64 fb_no_bone_palette{0u};
        u64 fb_over_budget{0u};
        u64 fb_unresolved_vb{0u};
        u64 total_verts_skinned{0u};
        u64 total_bones_uploaded{0u};
        u64 total_models_collected{0u};
        u64 single_stream_tasks{0u};
        u64 dual_stream_tasks{0u};
        u64 u16_bone_idx_tasks{0u};
        u64 shadow_buf_hits{0u};
        u64 mat_array_fallbacks{0u};
        u64 shadow_mdi_views{0u};
        u64 shadow_mdi_draws{0u};
        u64 shadow_mdi_cutout_draws{0u};
        u64 shadow_mdi_indices{0u};
        u64 shadow_draws_recorded{0u};
        u64 shadow_skip_cpu1_submeshes{0u};
        u64 shadow_skip_cpu1_full_models{0u};
        u64 shadow_target_misses{0u};
        u64 sh_drop_ib{0u};
        u64 sh_drop_vtx{0u};
        u64 sh_drop_unexec_views{0u};
        u64 sh_drop_unexec_draws{0u};
        u64 sh_drop_seq{0u};
        u64 gbuf_mdi_draws{0u};
        u64 gbuf_mdi_indices{0u};
        u64 gbuf_mdi_rt7_frames{0u};
        u64 gbuf_draws_recorded{0u};
        u64 gbuf_skip_cpu1_submeshes{0u};
        u64 gbuf_skip_cpu1_full_models{0u};
        u64 gbuf_target_misses{0u};
        u64 gb_drop_ib{0u};
        u64 gb_drop_vtx{0u};
        u64 gb_drop_pipe{0u};
        u64 gb_drop_unexec{0u};
        u64 gb_drop_seq{0u};
        u64 vel_mdi_draws{0u};
        u64 vel_mdi_indices{0u};
        u64 vel_draws_recorded{0u};
        u64 vel_skip_cpu1_submeshes{0u};
        u64 vel_skip_cpu1_full_models{0u};
        u64 vel_drop_ib{0u};
        u64 vel_drop_vtx{0u};
        u64 vel_drop_tgt{0u};
        u64 vel_drop_unexec{0u};
        u64 vel_drop_seq{0u};
        GpuSkinShadowRejStats sh_rej{};
        GpuSkinGbufAuditStats gbuf_audit{};
        u64 gbuf_mat_checked{0u};
        u64 gbuf_mat_ready{0u};
        u64 gbuf_tex_resolved{0u};
        u64 gbuf_tex_pending{0u};
        u64 gbuf_mat_cache_hits{0u};
        u64 gbuf_mat_cache_misses{0u};
        u64 gbuf_mat_retired{0u};
        u64 gbuf_tgt_frames{0u};
        u64 gbuf_tgt_motion_frames{0u};
        u64 gbuf_tgt_stencil_bad{0u};
        u64 gbuf_total_indices{0u};
        u64 gbuf_env_ok{0u};
        u64 gbuf_env_fb{0u};
        u64 gbuf_paint_alb_ok{0u};
        u64 gbuf_paint_spec_ok{0u};
        u64 gbuf_paint_fb{0u};
        u32 last_gpu_tasks{0u};
        u32 last_gpu_verts{0u};
        u32 last_gpu_oob_clamps{0u};
        u32 last_gpu_zero_weights{0u};
        u32 peak_frame_verts{0u};
        u32 peak_frame_tasks{0u};
        u32 peak_frame_bones{0u};
        u64 last_log_ns{0u};
    };

    bool EnsureGpuResources();
    bool EnsureShadowBasePipelines();
    vk::Pipeline GetOrCreateShadowPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                           bool has_stencil, ShadowMode mode, bool cull_none);
    bool EnsureShadowCutoutResources();
    vk::Pipeline GetOrCreateShadowCutoutPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                                 bool has_stencil, ShadowMode mode,
                                                 bool cull_none);
    void WarmupBindlessMaterial(const GpuSkinGbufCpuCandidate& cand, bool is_gbuf_audit,
                                bool& out_acquired_new, bool register_gbuf_ready = true);
    bool EnsureGbufResources();
    const GbufPipeSet* GetOrCreateGbufPipelines(const std::array<vk::Format, 6>& color_fmts,
                                                vk::Format depth_fmt, bool motion_mrt);
    bool EnsureVelResources();
    vk::Pipeline GetOrCreateVelPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                        bool has_stencil, bool cull_none);
    void DrainCompletedReadbacks(bool force_wait);
    void MaybeLogPeriodicStats(u64 now_ns);
    void LogGbufAuditStats(const char* tag) const;
    void RetireStaleGbufMaterials(bool release_all) noexcept;
    void ClearSkinGbufBisectState() noexcept;
    [[nodiscard]] SkinGbufBisectInfo BuildSkinGbufBisectInfo(
        u32 selected_ordinal, u32 total_visible, const GpuSkinGbufBisectKey& key,
        const ResolvedGbufDraw* live_draw, const GpuSkinGbufEntityCb* ent_cb,
        const GpuSkinGbufCpuEntity* cpu_ent, u32 env_cube_pair, u64 env0_iv, u64 env1_iv,
        const float eye_xyz[3], float global_spec_scale, float mip_bias, u32 resolved_paint_pair,
        float orig_blood_amount, bool paint_bypassed,
        VideoCore::TextureCache& texture_cache) const noexcept;
    void PublishTelemetry() const noexcept;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};
    GpuSkinningMode mode_{GpuSkinningMode::Off};
    GpuSkinGbufMode gbuf_mode_{GpuSkinGbufMode::Off};
    GpuSkinningPoolProfile pool_{};

    struct CachedGbufMaterial {
        u32 bindless_mat_id{0u};
        u64 first_seen_frame{0u};
        u64 last_used_frame{0u};
        u64 retired_unlisted_frame{0u}; ///< Step 3.2E: non-zero during 4-frame Phase 1 tombstone
        u8 is_emissive{0u};
    };
    std::unordered_map<u64, CachedGbufMaterial> gbuf_mat_cache_;
    std::vector<u32> scratch_retired_skin_mat_ids_;
    std::unordered_set<u64> gbuf_mat_logged_keys_;
    u32 gbuf_mat_logged_count_{0u};
    bool gbuf_mat_logged_blood_{false};
    bool gbuf_mat_logged_tex_ovr_{false};
    bool gbuf_mat_logged_st0c_{false};
    u64 first_gbuf_seen_frame_{0u};
    GpuSkinGbufTargetAudit gbuf_target_audit_{};

    [[nodiscard]] bool ShouldLogVerboseDiagnostics() const noexcept {
        return mode_ == GpuSkinningMode::Audit || gbuf_mode_ == GpuSkinGbufMode::Audit ||
               periodic_log_enabled_;
    }

    bool gpu_ready_{false};
    bool gpu_init_failed_{false};
    bool rt_capture_enabled_{false};
    std::vector<RtSkinnedMeshDraw> active_rt_skinned_;
    std::vector<RtClothMeshDraw> active_rt_cloth_;
    std::vector<u8> active_rt_cloth_vb_blob_;
    std::vector<RtRigidMeshDraw> active_rt_rigid_;
    bool periodic_log_enabled_{false};
    bool shadow_base_ready_{false};
    bool shadow_cutout_enabled_{true};
    bool shadow_cutout_res_ready_{false};
    bool shadow_cutout_res_failed_{false};
    bool gbuf_res_ready_{false};
    bool gbuf_res_failed_{false};
    bool vel_env_enabled_{true};
    bool vel_res_ready_{false};
    bool vel_res_failed_{false};
    bool gbuf_fallbacks_initialized_{false};
    bool audit_banner_logged_{false};
    bool audit_verify_1s_done_{false};
    bool audit_verify_2s_done_{false};

    vk::UniqueDescriptorSetLayout dsl_;
    vk::UniquePipelineLayout pipe_layout_;
    vk::UniquePipeline compute_pipeline_;

    // Skinned Shadow MDI graphics layout & pipeline cache (0 descriptor sets, 80 B push constants).
    vk::UniquePipelineLayout shadow_pipe_layout_;
    vk::UniqueShaderModule shadow_vs_mod_;
    vk::UniqueShaderModule shadow_fs_pcss_mod_;
    vk::UniqueShaderModule shadow_fs_vsm_mod_;
    std::unordered_map<ShadowPipeKey, vk::UniquePipeline, ShadowPipeKeyHash> shadow_pipelines_;

    // Step 3.2C: Skinned Cutout Shadow MDI layout & 4-slot descriptor/SSBO ring (Set 0 -> 1 -> 2).
    vk::UniqueDescriptorSetLayout shadow_cutout_set0_dsl_;
    vk::UniqueDescriptorSetLayout shadow_cutout_set1_empty_dsl_;
    vk::UniqueDescriptorPool shadow_cutout_desc_pool_;
    vk::DescriptorSet shadow_cutout_set1_empty_set_{VK_NULL_HANDLE};
    vk::UniquePipelineLayout shadow_cutout_pipe_layout_;
    vk::UniqueShaderModule shadow_cutout_vs_mod_;
    vk::UniqueShaderModule shadow_cutout_fs_csm_mod_;
    vk::UniqueShaderModule shadow_cutout_fs_pcss_mod_;
    vk::UniqueShaderModule shadow_cutout_fs_vsm_mod_;
    std::unordered_map<ShadowPipeKey, vk::UniquePipeline, ShadowPipeKeyHash>
        shadow_cutout_pipelines_;
    std::array<ShadowCutoutRingSlot, kGpuSkinningFramesInFlight> shadow_cutout_ring_{};
    u32 shadow_cutout_ring_cursor_{0u};
    u32 active_shadow_cutout_slot_{0u};
    bool active_shadow_cutout_valid_{false};

    // Step 3.2B-2: Skinned G-Buffer MDI graphics layout (Set 0 ring, Set 1 empty, Set 2 Bindless).
    vk::UniqueDescriptorSetLayout gbuf_set0_dsl_;
    vk::UniqueDescriptorSetLayout gbuf_set1_empty_dsl_;
    vk::UniqueDescriptorPool gbuf_desc_pool_;
    vk::DescriptorSet gbuf_set1_empty_set_{VK_NULL_HANDLE};
    vk::UniquePipelineLayout gbuf_pipe_layout_;
    vk::UniqueSampler gbuf_env_paint_sampler_;
    vk::UniqueShaderModule gbuf_vs_mod_;
    vk::UniqueShaderModule gbuf_vs_mv_mod_;
    vk::UniqueShaderModule gbuf_fs_op_mod_;
    vk::UniqueShaderModule gbuf_fs_op_mv_mod_;
    vk::UniqueShaderModule gbuf_fs_cut_mod_;
    vk::UniqueShaderModule gbuf_fs_cut_mv_mod_;
    std::unordered_map<GbufPipeKey, GbufPipeSet, GbufPipeKeyHash> gbuf_pipelines_;
    VideoCore::HostImage gbuf_env_fallback_img_{};
    vk::UniqueImageView gbuf_env_fallback_view_;
    VideoCore::HostImage gbuf_paint_alb_fallback_img_{};
    vk::UniqueImageView gbuf_paint_alb_fallback_view_;
    VideoCore::HostImage gbuf_paint_spec_fallback_img_{};
    vk::UniqueImageView gbuf_paint_spec_fallback_view_;
    std::array<GbufRingSlot, kGpuSkinningFramesInFlight> gbuf_ring_{};
    u32 gbuf_ring_cursor_{0u};

    u64 active_snap_seq_{0u};
    std::vector<ResolvedShadowView> active_shadow_views_;
    u32 unexec_drop_logged_{0u};

    u64 active_gbuf_snap_seq_{0u};
    bool active_gbuf_executed_{false};
    std::vector<GpuSkinGbufCpuEntity> active_gbuf_entities_;
    std::vector<ResolvedGbufDraw> active_gbuf_draws_;
    float prev_gbuf_vp_row0_[4]{};
    float prev_gbuf_vp_row1_[4]{};
    float prev_gbuf_vp_row2_[4]{};
    float prev_gbuf_vp_row3_[4]{};
    float prev_gbuf_eye_[3]{};
    u64 prev_gbuf_skin_frame_idx_{0u};
    bool prev_gbuf_cam_valid_{false};

    // Unified Draw & MDI Bisector state for Skinned G-Buffer MDI (zero overhead when OFF).
    bool skin_bisect_was_enabled_{false};
    std::vector<GpuSkinGbufBisectKey> skin_bisect_snapshot_keys_;
    u32 skin_bisect_published_lo_{0u};
    u32 skin_bisect_published_hi_{0u};
    u32 skin_bisect_range_refresh_ticks_{0u};
    bool skin_bisect_published_valid_{false};

    // Step 3.2D: 720p Skinned Velocity MDI layout (Set 0 ONLY: curr_vb, prev_vb, draws, ubo).
    vk::UniqueDescriptorSetLayout vel_set0_dsl_;
    vk::UniqueDescriptorPool vel_desc_pool_;
    vk::UniquePipelineLayout vel_pipe_layout_;
    vk::UniqueShaderModule vel_vs_mod_;
    vk::UniqueShaderModule vel_fs_mod_;
    std::unordered_map<VelPipeKey, vk::UniquePipeline, VelPipeKeyHash> vel_pipelines_;
    std::array<VelRingSlot, kGpuSkinningFramesInFlight> vel_ring_{};
    u32 vel_ring_cursor_{0u};
    u64 active_vel_snap_seq_{0u};
    bool active_vel_executed_{false};
    std::vector<ResolvedVelDraw> active_vel_draws_;
    float prev_vel_vp_row0_[4]{};
    float prev_vel_vp_row1_[4]{};
    float prev_vel_vp_row2_[4]{};
    float prev_vel_vp_row3_[4]{};
    float prev_vel_eye_[3]{};
    u64 prev_vel_skin_frame_idx_{0u};
    bool prev_vel_cam_valid_{false};

    // Persistent DeviceLocal ping-pong skinned vertex pool (`curr` = `curr_bank_`, `prev` = `curr_bank_^1`).
    std::array<std::unique_ptr<VideoCore::Buffer>, 2> vb_pool_{};
    std::array<FrameRingSlot, kGpuSkinningFramesInFlight> ring_{};
    std::unique_ptr<VideoCore::Buffer> audit_verify_rb_buf_;
    std::unique_ptr<VideoCore::Buffer> audit_src0_rb_buf_;
    std::unique_ptr<VideoCore::Buffer> audit_src1_rb_buf_;

    GpuSkinSlotAllocator slot_allocator_;
    u64 active_rt_direct_erase_gen_{0u};
    u64 skin_frame_idx_{0u};
    u32 curr_bank_{0u};
    u32 ring_cursor_{0u};
    u64 last_rb_copy_ns_{0u};

    PendingAuditVerify pending_verify_{};
    Telemetry stats_{};
};

} // namespace Vulkan
