#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "gx_runtime_flags.h"
#include "gx_runtime_vma_and_tls.h"

extern "C" {
GX_HOST_IMPORT uint32_t bb_direct_vk_register_color_target(
    const void* gnm_rt_11dw,
    const void* parent_tsharp_8dw,
    uint32_t mip_level,
    uint32_t first_slice,
    uint32_t slice_count) noexcept;

GX_HOST_IMPORT uint32_t bb_direct_vk_register_depth_target(
    const void* gnm_dt_13dw,
    const void* parent_tsharp_8dw,
    uint32_t mip_level,
    uint32_t first_slice,
    uint32_t slice_count) noexcept;

GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_color_target_uid(const void* gnm_rt_11dw) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_depth_target_uid(const void* gnm_dt_13dw) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_raster_state_id(const void* rs_obj) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_blend_state_id(const void* bs_obj) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_ds_state_id(const void* ds_obj) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_lookup_ps_usage_id(const void* vs_exports_raw,
                                                        uint32_t num_vs_exports,
                                                        const void* ps_inputs_raw,
                                                        uint32_t num_ps_inputs) noexcept;

GX_HOST_IMPORT void bb_direct_vk_prepare_texture_write(const void* gpu_addr,
                                                       uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_unwatch_texture_range(const void* gpu_addr,
                                                       uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_retire_gpu_range(const void* gpu_addr,
                                                  uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_register_asset_texture(uint32_t resource_id,
                                                        const void* tsharp_8dw,
                                                        uint32_t raw_byte_size,
                                                        uint32_t alloc_byte_size,
                                                        uint32_t is_immutable) noexcept;

// V3.3: Direct DEVICE_LOCAL VkBuffer lifecycle, zero-fault allocator/loader notifications
GX_HOST_IMPORT void bb_direct_vk_note_fresh_gpu_range(const void* gpu_addr,
                                                      uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_prepare_buffer_write(const void* gpu_addr,
                                                      uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_asset_buffer_write(const void* gpu_addr,
                                                         uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_register_immutable_buffer(uint32_t resource_id,
                                                           const void* gpu_addr,
                                                           uint32_t raw_byte_size,
                                                           uint32_t alloc_byte_size,
                                                           uint32_t bind_flags) noexcept;
GX_HOST_IMPORT void bb_direct_vk_register_native_buffer(uint32_t resource_id,
                                                        const void* gpu_addr,
                                                        uint32_t raw_byte_size,
                                                        uint32_t alloc_byte_size,
                                                        uint32_t bind_flags,
                                                        uint32_t usage_type,
                                                        uint32_t has_initial_data) noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_exact_buffer_alloc(const void* gpu_addr,
                                                         uint32_t raw_byte_size,
                                                         uint32_t alloc_byte_size,
                                                         uint32_t is_native_owned) noexcept;
GX_HOST_IMPORT void bb_direct_vk_retire_buffer_range(const void* gpu_addr,
                                                     uint64_t byte_size) noexcept;

// V4.1: Direct 752-shader SPIR-V manifest & lock-free guest shader binary registry
GX_HOST_IMPORT void bb_direct_vk_register_shader_binary(const void* gpu_ucode_addr,
                                                        uint32_t ucode_alloc_bytes,
                                                        const void* shdr_container,
                                                        uint32_t container_bytes,
                                                        uint32_t shader_type) noexcept;
GX_HOST_IMPORT void bb_direct_vk_retire_shader_range(const void* gpu_addr,
                                                     uint64_t byte_size) noexcept;

// V5.1: Native C++20 PC PostFX, Resolution, Heap & Hardware Fix Controls
GX_HOST_IMPORT int bb_direct_vk_is_effect_enabled(uint32_t effect_index) noexcept;
GX_HOST_IMPORT int bb_direct_vk_shadow_quality() noexcept;
GX_HOST_IMPORT float bb_direct_vk_camera_distance_scale() noexcept;
GX_HOST_IMPORT int bb_direct_vk_csm_cadence_allowed() noexcept;
GX_HOST_IMPORT int bb_direct_vk_csm_static_cache_allowed() noexcept;
GX_HOST_IMPORT void bb_direct_vk_log_csm_static_stats(const uint64_t* stats12) noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_csm_frame(uint32_t packed_events,
                                                uint32_t static_nodes_built) noexcept;
GX_HOST_IMPORT int bb_direct_vk_local_shadow_static_cache_allowed() noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_local_shadow_static_epoch() noexcept;
GX_HOST_IMPORT void bb_direct_vk_local_shadow_timeslice_info(void* out_pod) noexcept;
GX_HOST_IMPORT void bb_direct_vk_log_local_shadow_static_stats(const uint64_t* stats19) noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_ext_shadow_rotate(uint32_t kind, uint64_t val) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_motion_blur_scales(float* out_time_scale,
                                                        float* out_obj_vel_scale,
                                                        float* out_max_len_scale,
                                                        float* out_cam_thresh_scale) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_gx_command_heap_bytes() noexcept;
GX_HOST_IMPORT int bb_direct_vk_intel_tonemap_fix() noexcept;
GX_HOST_IMPORT int bb_direct_vk_light_grid_override(uint32_t* out_w, uint32_t* out_h) noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_gpu_allocator(const void* alloc,
                                                    uint64_t live_ranges,
                                                    uint64_t live_bytes) noexcept;
// Batch C (C7a/C7b): Immediate CPU zero of 128B occlusion query block & 1-step GPU catch-up
GX_HOST_IMPORT void bb_direct_vk_clear_occlusion_cpu(void* gpu_buf, uint32_t bytes) noexcept;
GX_HOST_IMPORT int bb_direct_vk_wait_one_gpu_step() noexcept;

// V5.2a: Async Full-Frame Pipeline & Thread-Safe Yebis2 Deferred Texture/RT Unregister
GX_HOST_IMPORT void bb_direct_vk_yebis_scene_enter() noexcept;
GX_HOST_IMPORT void bb_direct_vk_yebis_scene_leave() noexcept;
GX_HOST_IMPORT void bb_direct_vk_note_release_check(uint32_t hr) noexcept;

// V6.1 / N2.5: Zero-fault transient GX cueHeap & DCB/CCB/Yebis command ring registration
GX_HOST_IMPORT void bb_direct_vk_register_transient_cue_heap(const void* gpu_addr,
                                                             uint64_t byte_size) noexcept;
GX_HOST_IMPORT void bb_direct_vk_register_transient_cpu_ring(const void* gpu_addr,
                                                             uint64_t byte_size) noexcept;

// N2.1: Direct Native VkSampler & VkImageView (SRV/UAV) descriptor registration
GX_HOST_IMPORT void bb_direct_vk_register_native_sampler(void* ssharp_4dw) noexcept;
GX_HOST_IMPORT void bb_direct_vk_register_native_srv(void* tsharp_8dw,
                                                     uint32_t resource_id,
                                                     uint32_t is_immutable) noexcept;

// Phase 4 (Path 2A): Direct Multi-Threaded Vulkan 1.3 Secondary Command Buffer Recorder
GX_HOST_IMPORT int bb_direct_vk_mt_mode() noexcept;
GX_HOST_IMPORT int bb_direct_vk_mt_worker_begin_pass(uint32_t worker_id,
                                                     const void* pass_desc_raw) noexcept;
GX_HOST_IMPORT uint64_t bb_direct_vk_mt_worker_end_pass(uint32_t worker_id) noexcept;
GX_HOST_IMPORT void bb_direct_vk_mt_execute_secondaries(const uint64_t* cmd_handles,
                                                        uint32_t count) noexcept;
GX_HOST_IMPORT int bb_direct_vk_mt_try_compile_cmd_list(const void* ctx_base,
                                                        void* cmd_list_impl) noexcept;
GX_HOST_IMPORT void bb_direct_vk_mt_note_copy_batch(const void* raw_regions,
                                                    uint32_t count) noexcept;
GX_HOST_IMPORT void bb_direct_vk_mt_invalidate_copy_shadow(uint64_t dst_va,
                                                           uint64_t byte_size) noexcept;

// Remaster v2: Native Vulkan 1.3 Post-Process pipeline (live A/B switch vs Yebis2)
GX_HOST_IMPORT int bb_direct_vk_native_postfx_enabled() noexcept;
GX_HOST_IMPORT float bb_direct_vk_frame_dt_sec() noexcept;
GX_HOST_IMPORT int bb_direct_vk_true_black_enabled() noexcept;

// GPU-Driven Tier 1/2 + RT Foundation: StaticMeshRegistry CPU 1 -> CPU 3 bridge
GX_HOST_IMPORT uint32_t bb_direct_vk_static_mesh_alloc_slot(uint32_t* out_gen) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_release_slot(uint32_t entity_slot,
                                                          uint32_t expected_gen) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_register(const void* hdr_pod,
                                                      const void* submeshes_pod,
                                                      uint32_t submesh_count) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_note_fallback(uint32_t fallback_submeshes,
                                                           uint32_t wind_or_skin_submeshes) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_note_tex_diag(const uint32_t diag8[8]) noexcept;
GX_HOST_IMPORT void bb_direct_vk_bindless_note_tex_tsharps(const uint32_t* tsharps_8dw,
                                                           uint32_t count) noexcept;
GX_HOST_IMPORT int bb_direct_vk_bindless_note_sem_miss(const char* name,
                                                       uint32_t tex_type,
                                                       int32_t ps_slot) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_note_rt_skipped(uint64_t skipped_submeshes) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_note_live_state(uint32_t entity_slot,
                                                             uint32_t expected_gen,
                                                             uint32_t is_active,
                                                             uint32_t resolved_lod) noexcept;
GX_HOST_IMPORT int bb_direct_vk_static_mesh_is_ready(uint32_t entity_slot,
                                                     uint32_t expected_gen) noexcept;
GX_HOST_IMPORT int bb_direct_vk_static_mesh_enqueue_cull_view(uint32_t frame_id,
                                                              const void* view_pod,
                                                              uint32_t* out_batch_id,
                                                              uint32_t* out_view_idx) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_seal_cull_batch(uint32_t batch_id) noexcept;
GX_HOST_IMPORT void bb_direct_vk_static_mesh_seal_cull_batch_kind(uint32_t pass_kind) noexcept;
GX_HOST_IMPORT uint64_t bb_direct_vk_consume_last_clustered_light_seq() noexcept;
GX_HOST_IMPORT uint64_t bb_direct_vk_seal_gpu_skinning_frame() noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_gpu_skin_shadow_active() noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_gpu_skin_shadow_begin_view(const void* desc_pod,
                                                               uint64_t* out_seq,
                                                               uint32_t* out_view_idx) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_gpu_skin_shadow_end_view(uint32_t pass_id,
                                                              uint32_t view_idx) noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_gpu_skin_gbuf_active() noexcept;
GX_HOST_IMPORT uint64_t bb_direct_vk_gpu_skin_current_snap_seq() noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_skin_gbuf_submit_frame(const void* frame_pod,
                                                           const void* light_mgr) noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_skin_vel_mdi_active() noexcept;
GX_HOST_IMPORT int32_t bb_direct_vk_skin_vel_submit_frame(const void* frame_pod) noexcept;
GX_HOST_IMPORT void bb_direct_vk_gbuf_mdi_freeze_entity_states(uint32_t frame_id) noexcept;
GX_HOST_IMPORT int bb_direct_vk_gbuf_mdi_submit_frame(const void* frame_pod) noexcept;
GX_HOST_IMPORT int bb_direct_vk_shadow_mdi_skip_enabled() noexcept;
GX_HOST_IMPORT int bb_direct_vk_gbuf_mdi_skip_enabled() noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_gbuf_mdi_diag_flags() noexcept;
GX_HOST_IMPORT void bb_direct_vk_gbuf_mdi_note_skipped(uint64_t cpu1_skipped,
                                                       uint64_t rt_skipped,
                                                       const uint64_t* diag8) noexcept;
GX_HOST_IMPORT void bb_direct_vk_gbuf_mdi_note_placeholder_stats(uint64_t active_ents,
                                                                 uint64_t total_ents,
                                                                 uint64_t resynced_ents) noexcept;
GX_HOST_IMPORT void bb_direct_vk_gbuf_mdi_set_live_mat_ids(uint32_t frame_id,
                                                           const uint8_t* ids,
                                                           const uint8_t* srcs,
                                                           uint32_t count,
                                                           const uint32_t* stats7) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_static_mesh_drain_retired_tex_entities(
    uint32_t* out_eslots, uint32_t* out_gens, uint32_t max_count) noexcept;
GX_HOST_IMPORT int bb_direct_vk_static_mesh_consume_retired_tex_entity(
    uint32_t entity_slot, uint32_t expected_gen) noexcept;
GX_HOST_IMPORT int bb_direct_vk_align_csm_sun_dir(float dir4[4]) noexcept;
}

namespace gx_direct_vk {

// Per-module bitmask for A/B runtime verification via BB_DIRECT_VULKAN and BB_DIRECT_VULKAN_MASK:
//   BB_DIRECT_VULKAN=0            -> disables all Direct Vulkan paths (100% fallback to PS4 GNM)
//   BB_DIRECT_VULKAN_MASK=0x1     -> enables only selected Direct Vulkan modules (V1..V6)
inline constexpr uint32_t kModuleV1_BufferCopyFill = 1u << 0; // Native vkCmdCopyBuffer / vkCmdFillBuffer (replaces PS4 g_EmbeddedCS_BufferCopy/ScatterCopy/ClearUint4)
inline constexpr uint32_t kModuleV2_DrawDispatch   = 1u << 1; // Direct Draw / Dispatch / State stream
inline constexpr uint32_t kModuleV3_ResourceViews  = 1u << 2; // Direct Texture / Buffer / RT lifecycle
inline constexpr uint32_t kModuleV4_NativeShaders  = 1u << 3; // Direct 752-shader SPIR-V pipeline cache
inline constexpr uint32_t kModuleV5_NativePcFx     = 1u << 4; // Native C++ PC effect toggles
inline constexpr uint32_t kModuleV6_FastPipeline   = 1u << 5; // V6: Zero-fault cueHeap staging & Stage-A/Stage-B/Barrier fast-paths
inline constexpr uint32_t kModuleV7_ZeroOverhead   = 1u << 6; // V7: Exact cueHeap V# bounds, EndQuery case 0 fast-path, Stage-A CB & RenderPass copy batching

inline uint32_t ActiveMask() noexcept {
    return GetGxRuntimeFlags().active_mask;
}

inline bool EnabledV1() noexcept {
    return (ActiveMask() & kModuleV1_BufferCopyFill) != 0u;
}

inline constexpr uint32_t kV1Sub_SingleCopy          = 1u << 0; // 0x26b2670
inline constexpr uint32_t kV1Sub_ScatterGather       = 1u << 1; // 0x26b2810
inline constexpr uint32_t kV1Sub_UploadCpuToGpu      = 1u << 2; // 0x26b1c40
inline constexpr uint32_t kV1Sub_CopyRegion          = 1u << 3; // 0x26b2d30
inline constexpr uint32_t kV1Sub_ClearBufferSurf     = 1u << 4; // 0x26b5380
inline constexpr uint32_t kV1Sub_ClearHtileUnaligned = 1u << 5;  // 0x26b5f50 (unaligned HTILE)
inline constexpr uint32_t kV1Sub_ClearColorImage     = 1u << 6;  // 0x26b4ef0
inline constexpr uint32_t kV1Sub_CopyTextureRegion   = 1u << 7;  // 0x26b2f40
inline constexpr uint32_t kV1Sub_DecompressDepth     = 1u << 8;  // 0x26b6810
inline constexpr uint32_t kV1Sub_EliminateFastClear  = 1u << 9;  // 0x26b5a70
inline constexpr uint32_t kV1Sub_ResolveColor        = 1u << 10; // 0x26b55a0 (CB_COLOR_CONTROL.MODE = Resolve)
inline constexpr uint32_t kV1Sub_ResolveMsaaShader   = 1u << 11; // reserved (0x26b6cb0 is Swapchain Gamma-LUT Present Pass -> V3.3)
inline constexpr uint32_t kV1Sub_UploadTextureCpu    = 1u << 12; // 0x26b35e0 / 0x26b4230
inline constexpr uint32_t kV1Sub_ClearDepthDraw      = 1u << 13; // 0x26b5f50 (depth/stencil draw clear)

inline uint32_t ActiveV1SubMask() noexcept {
    return GetGxRuntimeFlags().v1_eff_mask;
}

inline bool EnabledV1Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v1_eff_mask & bit) != 0u;
}

inline bool EnabledV2() noexcept {
    return (ActiveMask() & kModuleV2_DrawDispatch) != 0u;
}

inline constexpr uint32_t kV2Sub_IndexAndPrim       = 1u << 0; // 0x26bba30 (CGIndexBufferCacheGnm_BindToGfxContext)
inline constexpr uint32_t kV2Sub_DrawDirect         = 1u << 1; // 0x21696c0 / 0x2169780 / 0x2169840 / 0x2169900
inline constexpr uint32_t kV2Sub_DrawIndirect       = 1u << 2; // 0x21699d0 / 0x2169ab0
inline constexpr uint32_t kV2Sub_Dispatch           = 1u << 3; // 0x21695c0 / 0x2169640 / 0x21a2270 / 0x21a2320
inline constexpr uint32_t kV2Sub_YebisDrawDispatch  = 1u << 4; // 0x21d5f80 (Yebis PostFX DrawIndex2 & LUT Dispatches)
inline constexpr uint32_t kV2Sub_SkipShaderPrefetch = 1u << 5; // CGShaderResourceBinderGnm: skip dummy 0x1073f50 DMA_DATA L2 prefetch (0x3022C)
inline constexpr uint32_t kV2Sub_NativeVsharp       = 1u << 6; // CGShaderResourceBinderGnm: native C++20 V# descriptors, active stages & PS usage
inline constexpr uint32_t kV2Sub_StageUserData      = 1u << 7; // CGShaderResourceBinderGnm: coalesced bitmasked stage SGPR packet (0 Razor NOPs)
inline constexpr uint32_t kV2Sub_RasterState        = 1u << 8;  // CGRasterizerCacheGnm: coalesced Rasterizer, Viewport 0..15, Scissor 0..15 & Guardband batch
inline constexpr uint32_t kV2Sub_BlendDsState       = 1u << 9;  // CGOutputMergerCacheGnm: coalesced Blend, DepthStencil, StencilRef, DepthBounds & Clear batch
inline constexpr uint32_t kV2Sub_RenderTargets      = 1u << 10; // CGOutputMergerCacheGnm: single-packet RTV/DSV binding with embedded extent hints
inline constexpr uint32_t kV2Sub_CommandStream      = 1u << 11; // V2.4: CGCommandStreamPlayerGnm direct inlined opcode switch (zero boot.bin table jumps)
inline constexpr uint32_t kV2Sub_NativeSyncAndDcb   = 1u << 12; // V2.4: Native DrawCommandBuffer::init & coalesced ReleaseLabelsBatch EOP batching

inline uint32_t ActiveV2SubMask() noexcept {
    return GetGxRuntimeFlags().v2_eff_mask;
}

inline bool EnabledV2Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v2_eff_mask & bit) != 0u;
}

inline bool EnabledV3() noexcept {
    return (ActiveMask() & kModuleV3_ResourceViews) != 0u;
}

inline constexpr uint32_t kV3Sub_DirectTargets       = 1u << 0; // V3.1: Direct RenderTarget & DepthTarget Registration + O(1) UID binding
inline constexpr uint32_t kV3Sub_DirectAssetTextures = 1u << 1; // V3.2: Direct .tpf/.gnf Asset Texture Upload to VRAM VkImage & 0-trap lifecycle
inline constexpr uint32_t kV3Sub_DirectBuffers       = 1u << 2; // V3.3: Direct DEVICE_LOCAL VkBuffer lifecycle (FLVER VB/IB + VRAM promotion)
inline constexpr uint32_t kV3Sub_DirectSwapQuery     = 1u << 3; // V3.3: Direct Swapchain Present/Gamma & 0-break VkQueryPool OcclusionQuery

inline uint32_t ActiveV3SubMask() noexcept {
    return GetGxRuntimeFlags().v3_eff_mask;
}

inline bool EnabledV3Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v3_eff_mask & bit) != 0u;
}

inline uint32_t RegisterDirectColorTarget(const void* gnm_rt_11dw,
                                          const void* parent_tsharp_8dw,
                                          uint32_t mip_level,
                                          uint32_t first_slice,
                                          uint32_t slice_count) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectTargets) || !bb_direct_vk_register_color_target) {
        return 0u;
    }
    return bb_direct_vk_register_color_target(
        gnm_rt_11dw, parent_tsharp_8dw, mip_level, first_slice, slice_count);
}

inline uint32_t RegisterDirectDepthTarget(const void* gnm_dt_13dw,
                                          const void* parent_tsharp_8dw,
                                          uint32_t mip_level,
                                          uint32_t first_slice,
                                          uint32_t slice_count) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectTargets) || !bb_direct_vk_register_depth_target) {
        return 0u;
    }
    return bb_direct_vk_register_depth_target(
        gnm_dt_13dw, parent_tsharp_8dw, mip_level, first_slice, slice_count);
}

inline uint32_t LookupDirectColorTargetUid(const void* gnm_rt_11dw) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectTargets) || !bb_direct_vk_lookup_color_target_uid) {
        return 0u;
    }
    return bb_direct_vk_lookup_color_target_uid(gnm_rt_11dw) & 0xFFFu;
}

inline uint32_t LookupDirectDepthTargetUid(const void* gnm_dt_13dw) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectTargets) || !bb_direct_vk_lookup_depth_target_uid) {
        return 0u;
    }
    return bb_direct_vk_lookup_depth_target_uid(gnm_dt_13dw) & 0xFFFu;
}

inline bool NativeStreamEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_NativeStream) != 0u;
}

inline uint32_t GpuShadowMdiMode() noexcept {
    return __atomic_load_n(&GetGxRuntimeFlags().gpu_shadow_mdi_mode, __ATOMIC_RELAXED);
}

inline uint32_t GpuGbufMdiMode() noexcept {
    return __atomic_load_n(&GetGxRuntimeFlags().gpu_gbuf_mdi_mode, __ATOMIC_RELAXED);
}

inline uint32_t StaticMeshAllocSlot(uint32_t& out_gen) noexcept {
    if (!bb_direct_vk_static_mesh_alloc_slot) {
        out_gen = 0u;
        return 0xFFFFFFFFu;
    }
    return bb_direct_vk_static_mesh_alloc_slot(&out_gen);
}

inline void StaticMeshReleaseSlot(uint32_t entity_slot, uint32_t expected_gen) noexcept {
    if (bb_direct_vk_static_mesh_release_slot) {
        bb_direct_vk_static_mesh_release_slot(entity_slot, expected_gen);
    }
}

inline void StaticMeshRegister(const void* hdr_pod, const void* submeshes_pod,
                               uint32_t submesh_count) noexcept {
    if (bb_direct_vk_static_mesh_register && hdr_pod) {
        bb_direct_vk_static_mesh_register(hdr_pod, submeshes_pod, submesh_count);
    }
}

inline void StaticMeshNoteFallback(uint32_t fallback_submeshes,
                                   uint32_t wind_or_skin_submeshes) noexcept {
    if (bb_direct_vk_static_mesh_note_fallback) {
        bb_direct_vk_static_mesh_note_fallback(fallback_submeshes, wind_or_skin_submeshes);
    }
}

inline void StaticMeshNoteTexExtractDiag(const uint32_t diag8[8]) noexcept {
    if (bb_direct_vk_static_mesh_note_tex_diag && diag8 != nullptr) {
        bb_direct_vk_static_mesh_note_tex_diag(diag8);
    }
}

inline void BindlessNoteTexTSharps(const uint32_t* tsharps_8dw, uint32_t count) noexcept {
    if (bb_direct_vk_bindless_note_tex_tsharps && tsharps_8dw != nullptr && count > 0u) {
        bb_direct_vk_bindless_note_tex_tsharps(tsharps_8dw, count);
    }
}

inline int BindlessNoteSemMiss(const char* name, uint32_t tex_type, int32_t ps_slot) noexcept {
    if (bb_direct_vk_bindless_note_sem_miss && name != nullptr) {
        return bb_direct_vk_bindless_note_sem_miss(name, tex_type, ps_slot);
    }
    return 1;
}

inline void StaticMeshNoteRtMixedSkipped(uint64_t skipped_submeshes) noexcept {
    if (bb_direct_vk_static_mesh_note_rt_skipped && skipped_submeshes != 0ULL) {
        bb_direct_vk_static_mesh_note_rt_skipped(skipped_submeshes);
    }
}

inline void StaticMeshNoteLiveState(uint32_t entity_slot, uint32_t expected_gen, bool is_active,
                                    uint8_t resolved_lod) noexcept {
    if (bb_direct_vk_static_mesh_note_live_state) {
        bb_direct_vk_static_mesh_note_live_state(entity_slot, expected_gen, is_active ? 1u : 0u,
                                                 static_cast<uint32_t>(resolved_lod));
    }
}

inline bool StaticMeshIsReady(uint32_t entity_slot, uint32_t expected_gen) noexcept {
    return bb_direct_vk_static_mesh_is_ready &&
           bb_direct_vk_static_mesh_is_ready(entity_slot, expected_gen) != 0;
}

inline bool StaticMeshEnqueueCullView(uint32_t frame_id, const void* view_pod,
                                      uint32_t& out_batch_id, uint32_t& out_view_idx) noexcept {
    out_batch_id = 0u;
    out_view_idx = 0u;
    if (!bb_direct_vk_static_mesh_enqueue_cull_view || !view_pod) {
        return false;
    }
    return bb_direct_vk_static_mesh_enqueue_cull_view(frame_id, view_pod, &out_batch_id,
                                                      &out_view_idx) != 0;
}

inline void StaticMeshSealCullBatch(uint32_t batch_id) noexcept {
    if (batch_id != 0u && bb_direct_vk_static_mesh_seal_cull_batch) {
        bb_direct_vk_static_mesh_seal_cull_batch(batch_id);
    }
}

inline void StaticMeshSealActiveCullBatchByKind(uint32_t pass_kind) noexcept {
    if (bb_direct_vk_static_mesh_seal_cull_batch_kind) {
        bb_direct_vk_static_mesh_seal_cull_batch_kind(pass_kind);
    }
}

inline uint64_t ConsumeLastClusteredLightSnapSeq() noexcept {
    return bb_direct_vk_consume_last_clustered_light_seq
               ? bb_direct_vk_consume_last_clustered_light_seq()
               : 0ULL;
}

inline uint64_t SealGpuSkinningFrame() noexcept {
    return bb_direct_vk_seal_gpu_skinning_frame
               ? bb_direct_vk_seal_gpu_skinning_frame()
               : 0ULL;
}

inline bool GpuSkinShadowActive() noexcept {
    return bb_direct_vk_gpu_skin_shadow_active && (bb_direct_vk_gpu_skin_shadow_active() != 0);
}

inline bool GpuSkinShadowBeginView(const void* desc_pod, uint64_t& out_seq,
                                   uint32_t& out_view_idx) noexcept {
    if (!bb_direct_vk_gpu_skin_shadow_begin_view || !desc_pod) {
        out_seq = 0ULL;
        out_view_idx = 0u;
        return false;
    }
    return bb_direct_vk_gpu_skin_shadow_begin_view(desc_pod, &out_seq, &out_view_idx) != 0;
}

inline uint32_t GpuSkinShadowEndView(uint32_t pass_id, uint32_t view_idx) noexcept {
    return bb_direct_vk_gpu_skin_shadow_end_view
               ? bb_direct_vk_gpu_skin_shadow_end_view(pass_id, view_idx)
               : 0u;
}

inline bool GpuSkinGbufActive() noexcept {
    return bb_direct_vk_gpu_skin_gbuf_active && (bb_direct_vk_gpu_skin_gbuf_active() != 0);
}

inline uint64_t GpuSkinCurrentSnapSeq() noexcept {
    return bb_direct_vk_gpu_skin_current_snap_seq ? bb_direct_vk_gpu_skin_current_snap_seq() : 0ULL;
}

inline bool SkinGbufSubmitFrame(const void* frame_pod, const void* light_mgr) noexcept {
    if (!bb_direct_vk_skin_gbuf_submit_frame || !frame_pod) {
        return false;
    }
    return bb_direct_vk_skin_gbuf_submit_frame(frame_pod, light_mgr) != 0;
}

inline bool GpuSkinVelActive() noexcept {
    return bb_direct_vk_skin_vel_mdi_active && (bb_direct_vk_skin_vel_mdi_active() != 0);
}

inline bool SkinVelSubmitFrame(const void* frame_pod) noexcept {
    if (!bb_direct_vk_skin_vel_submit_frame || !frame_pod) {
        return false;
    }
    return bb_direct_vk_skin_vel_submit_frame(frame_pod) != 0;
}

inline void GbufMdiFreezeEntityStates(uint32_t frame_id) noexcept {
    if (bb_direct_vk_gbuf_mdi_freeze_entity_states && frame_id != 0u) {
        bb_direct_vk_gbuf_mdi_freeze_entity_states(frame_id);
    }
}

inline bool GbufMdiSubmitFrame(const void* frame_pod) noexcept {
    if (!bb_direct_vk_gbuf_mdi_submit_frame || !frame_pod) {
        return false;
    }
    return bb_direct_vk_gbuf_mdi_submit_frame(frame_pod) != 0;
}

inline bool IsShadowMdiSkipAllowed() noexcept {
    return bb_direct_vk_shadow_mdi_skip_enabled && (bb_direct_vk_shadow_mdi_skip_enabled() != 0);
}

inline bool IsGbufMdiSkipAllowed() noexcept {
    return bb_direct_vk_gbuf_mdi_skip_enabled && (bb_direct_vk_gbuf_mdi_skip_enabled() != 0);
}

inline uint32_t GbufMdiDiagFlags() noexcept {
    return bb_direct_vk_gbuf_mdi_diag_flags ? bb_direct_vk_gbuf_mdi_diag_flags() : 0u;
}

inline void StaticMeshNoteGbufLegacySkipped(uint64_t cpu1_skipped, uint64_t rt_skipped,
                                            const uint64_t* diag8) noexcept {
    if (bb_direct_vk_gbuf_mdi_note_skipped &&
        (cpu1_skipped != 0ULL || rt_skipped != 0ULL || diag8 != nullptr)) {
        bb_direct_vk_gbuf_mdi_note_skipped(cpu1_skipped, rt_skipped, diag8);
    }
}

inline void StaticMeshNoteGbufPlaceholderStats(uint64_t active_ents, uint64_t total_ents,
                                               uint64_t resynced_ents) noexcept {
    if (bb_direct_vk_gbuf_mdi_note_placeholder_stats) {
        bb_direct_vk_gbuf_mdi_note_placeholder_stats(active_ents, total_ents, resynced_ents);
    }
}

inline void StaticMeshSetGbufLiveMatIds(uint32_t frame_id, const uint8_t* ids,
                                        const uint8_t* srcs, uint32_t count,
                                        const uint32_t stats7[7]) noexcept {
    if (bb_direct_vk_gbuf_mdi_set_live_mat_ids && frame_id != 0u) {
        bb_direct_vk_gbuf_mdi_set_live_mat_ids(frame_id, ids, srcs, count, stats7);
    }
}

inline uint32_t StaticMeshDrainRetiredTexEntities(uint32_t* out_eslots,
                                                  uint32_t* out_gens,
                                                  uint32_t max_count) noexcept {
    if (!bb_direct_vk_static_mesh_drain_retired_tex_entities || !out_eslots || max_count == 0u) {
        return 0u;
    }
    return bb_direct_vk_static_mesh_drain_retired_tex_entities(out_eslots, out_gens, max_count);
}

inline bool StaticMeshConsumeRetiredTexEntity(uint32_t entity_slot,
                                              uint32_t expected_gen = 0u) noexcept {
    if (!bb_direct_vk_static_mesh_consume_retired_tex_entity) {
        return false;
    }
    return bb_direct_vk_static_mesh_consume_retired_tex_entity(entity_slot, expected_gen) != 0;
}

inline uint16_t LookupDirectRasterStateId(const void* rs_obj) noexcept {
    if (!rs_obj || !bb_direct_vk_lookup_raster_state_id) {
        return 0u;
    }
    return static_cast<uint16_t>(bb_direct_vk_lookup_raster_state_id(rs_obj) & 0x3FFu);
}

inline uint16_t LookupDirectBlendStateId(const void* bs_obj) noexcept {
    if (!bs_obj || !bb_direct_vk_lookup_blend_state_id) {
        return 0u;
    }
    return static_cast<uint16_t>(bb_direct_vk_lookup_blend_state_id(bs_obj) & 0x3FFu);
}

inline uint16_t LookupDirectDepthStencilStateId(const void* ds_obj) noexcept {
    if (!ds_obj || !bb_direct_vk_lookup_ds_state_id) {
        return 0u;
    }
    return static_cast<uint16_t>(bb_direct_vk_lookup_ds_state_id(ds_obj) & 0x3FFu);
}

inline void SetTSharpBaseAddress(void* tsharp_8dw, const void* gpu_addr) noexcept {
    auto* qw = static_cast<uint64_t*>(tsharp_8dw);
    const uint64_t addr256 = (reinterpret_cast<uint64_t>(gpu_addr) >> 8) & 0x3FFFFFFFFFULL;
    qw[0] = (qw[0] & ~0x3FFFFFFFFFULL) | addr256;
}

inline void PrepareDirectTextureWrite(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectAssetTextures) || !bb_direct_vk_prepare_texture_write ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_prepare_texture_write(gpu_addr, byte_size);
}

inline void UnwatchDirectTextureRange(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectAssetTextures) || !bb_direct_vk_unwatch_texture_range ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_unwatch_texture_range(gpu_addr, byte_size);
}

inline void RetireDirectGpuRange(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!gpu_addr || byte_size == 0) {
        return;
    }
    if (EnabledV3Sub(kV3Sub_DirectAssetTextures) && bb_direct_vk_retire_gpu_range) {
        bb_direct_vk_retire_gpu_range(gpu_addr, byte_size);
    }
    if (EnabledV3Sub(kV3Sub_DirectBuffers) && bb_direct_vk_retire_buffer_range) {
        bb_direct_vk_retire_buffer_range(gpu_addr, byte_size);
    }
}

inline void RegisterDirectAssetTexture(uint32_t resource_id,
                                       const void* tsharp_8dw,
                                       uint32_t raw_byte_size,
                                       uint32_t alloc_byte_size,
                                       uint32_t is_immutable) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectAssetTextures) || !bb_direct_vk_register_asset_texture ||
        !tsharp_8dw || raw_byte_size == 0) {
        return;
    }
    bb_direct_vk_register_asset_texture(
        resource_id, tsharp_8dw, raw_byte_size, alloc_byte_size, is_immutable);
}

inline void NoteDirectFreshGpuRange(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !bb_direct_vk_note_fresh_gpu_range ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_note_fresh_gpu_range(gpu_addr, byte_size);
}

inline void PrepareDirectBufferWrite(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !bb_direct_vk_prepare_buffer_write ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_prepare_buffer_write(gpu_addr, byte_size);
}

inline void PrepareDirectSwapQueryWrite(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectSwapQuery) || !bb_direct_vk_prepare_buffer_write ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_prepare_buffer_write(gpu_addr, byte_size);
}

inline void NoteDirectAssetBufferWrite(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !bb_direct_vk_note_asset_buffer_write ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_note_asset_buffer_write(gpu_addr, byte_size);
}

inline void RegisterDirectImmutableBuffer(uint32_t resource_id,
                                          const void* gpu_addr,
                                          uint32_t raw_byte_size,
                                          uint32_t alloc_byte_size,
                                          uint32_t bind_flags) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !bb_direct_vk_register_immutable_buffer ||
        !gpu_addr || raw_byte_size == 0) {
        return;
    }
    bb_direct_vk_register_immutable_buffer(
        resource_id, gpu_addr, raw_byte_size, alloc_byte_size, bind_flags);
}

inline void RetireDirectBufferRange(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !bb_direct_vk_retire_buffer_range ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_retire_buffer_range(gpu_addr, byte_size);
}

inline bool EnabledV4() noexcept {
    return (ActiveMask() & kModuleV4_NativeShaders) != 0u;
}

inline constexpr uint32_t kV4Sub_DirectShaderManifest = 1u << 0; // V4.1: Direct 752-shader SPIR-V manifest & O(1) Stage-A/DrawPrep shader registry
inline constexpr uint32_t kV4Sub_PrewarmedPipelines   = 1u << 1; // V4.2: Prewarmed Graphics & Compute VkPipelineCache

inline uint32_t ActiveV4SubMask() noexcept {
    return GetGxRuntimeFlags().v4_eff_mask;
}

inline bool EnabledV4Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v4_eff_mask & bit) != 0u;
}

inline void RegisterDirectShaderBinary(const void* gpu_ucode_addr,
                                       uint32_t ucode_alloc_bytes,
                                       const void* shdr_container,
                                       uint32_t container_bytes,
                                       uint32_t shader_type) noexcept {
    if (!EnabledV4Sub(kV4Sub_DirectShaderManifest) || !bb_direct_vk_register_shader_binary ||
        !gpu_ucode_addr) {
        return;
    }
    bb_direct_vk_register_shader_binary(
        gpu_ucode_addr, ucode_alloc_bytes, shdr_container, container_bytes, shader_type);
}

inline void RetireDirectShaderRange(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!gpu_addr || byte_size == 0) {
        return;
    }
    if (EnabledV3Sub(kV3Sub_DirectBuffers) && bb_direct_vk_retire_buffer_range) {
        bb_direct_vk_retire_buffer_range(gpu_addr, byte_size);
    }
    if (!EnabledV4Sub(kV4Sub_DirectShaderManifest) || !bb_direct_vk_retire_shader_range) {
        return;
    }
    bb_direct_vk_retire_shader_range(gpu_addr, byte_size);
}

inline bool EnabledV5() noexcept {
    return (ActiveMask() & kModuleV5_NativePcFx) != 0u;
}

inline constexpr uint32_t kV5Sub_NativePostFx          = 1u << 0; // V5.1: Live C++20 PostFX toggles (CA/DoF/Bloom in 0x229e990 & 0x21d5f80, zero binary patches)
inline constexpr uint32_t kV5Sub_NativeHeapsAndFixes   = 1u << 1; // V5.1: Native 1 MiB GX command heaps, Intel Tonemap Fix, Light Grid override & GPU heap telemetry
inline constexpr uint32_t kV5Sub_AsyncFramePipeline    = 1u << 2; // V5.2a: Thread-safe Yebis2 deferred texture unregister (sub_bb5f10/sub_bb5e40) + safe double-buffered overlap
inline constexpr uint32_t kV5Sub_DecommissionLegacyPm4 = 1u << 3; // V5.2b: Coalesced 32-bit EoP block-free batch (ReleaseU32LabelsBatch) + non-CeRam ConstEngine fast-path

// Effect indices matching BbSettings::Effects in gpu/shim/bbport_settings.h
inline constexpr uint32_t kEffectChromaticAberration = 0u;
inline constexpr uint32_t kEffectDof                 = 1u;
inline constexpr uint32_t kEffectMotionBlur          = 2u;
inline constexpr uint32_t kEffectSsao                = 3u;
inline constexpr uint32_t kEffectGameAa              = 4u;
inline constexpr uint32_t kEffectDynamicShadows      = 5u;
inline constexpr uint32_t kEffectReflections         = 6u;
inline constexpr uint32_t kEffectBloom               = 7u;

inline uint32_t ActiveV5SubMask() noexcept {
    return GetGxRuntimeFlags().v5_eff_mask;
}

inline bool EnabledV5Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v5_eff_mask & bit) != 0u;
}

inline bool IsEffectEnabled(uint32_t effect_index) noexcept {
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_is_effect_enabled) {
        return true;
    }
    return bb_direct_vk_is_effect_enabled(effect_index) != 0;
}

inline uint32_t GetMotionBlurScales(float& out_time_scale,
                                    float& out_obj_vel_scale,
                                    float& out_max_len_scale,
                                    float& out_cam_thresh_scale) noexcept {
    out_time_scale = 1.0f;
    out_obj_vel_scale = 1.0f;
    out_max_len_scale = 1.0f;
    out_cam_thresh_scale = 1.0f;
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_motion_blur_scales) {
        return 3u; // Default PS4: Camera + Object
    }
    return bb_direct_vk_motion_blur_scales(
        &out_time_scale, &out_obj_vel_scale, &out_max_len_scale, &out_cam_thresh_scale);
}

inline uint32_t GetMotionBlurFlags() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_motion_blur_scales) {
        return 3u;
    }
    return bb_direct_vk_motion_blur_scales(nullptr, nullptr, nullptr, nullptr);
}

inline int GetShadowQuality() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_shadow_quality) {
        return 2; // Default (4K CSM)
    }
    return bb_direct_vk_shadow_quality();
}

inline float GetCameraDistanceScale() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_camera_distance_scale) {
        return 1.0f;
    }
    return bb_direct_vk_camera_distance_scale();
}

inline bool AlignCsmSunDir(float dir4[4]) noexcept {
    if (!bb_direct_vk_align_csm_sun_dir || !dir4) {
        return false;
    }
    return bb_direct_vk_align_csm_sun_dir(dir4) != 0;
}

inline bool CsmCadenceAllowed() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativePostFx) || !bb_direct_vk_csm_cadence_allowed) {
        return true;
    }
    return bb_direct_vk_csm_cadence_allowed() != 0;
}

inline bool CsmStaticCacheAllowed() noexcept {
    if (!EnabledV1Sub(kV1Sub_ClearDepthDraw) || !EnabledV5Sub(kV5Sub_NativePostFx) ||
        !bb_direct_vk_csm_static_cache_allowed) {
        return false;
    }
    return bb_direct_vk_csm_static_cache_allowed() != 0;
}

inline void LogCsmStaticStats(const uint64_t stats12[12]) noexcept {
    if (bb_direct_vk_log_csm_static_stats && stats12) {
        bb_direct_vk_log_csm_static_stats(stats12);
    }
}

inline void NoteCsmFrame(uint32_t packed_events, uint32_t static_nodes_built) noexcept {
    if (bb_direct_vk_note_csm_frame) {
        bb_direct_vk_note_csm_frame(packed_events, static_nodes_built);
    }
}

inline bool LocalShadowStaticCacheAllowed() noexcept {
    if (!EnabledV1Sub(kV1Sub_ClearDepthDraw) || !bb_direct_vk_local_shadow_static_cache_allowed) {
        return false;
    }
    return bb_direct_vk_local_shadow_static_cache_allowed() != 0;
}

inline uint32_t LocalShadowStaticEpoch() noexcept {
    return bb_direct_vk_local_shadow_static_epoch ? bb_direct_vk_local_shadow_static_epoch() : 0u;
}

inline constexpr uint32_t kMaxNpcLanternCarriers = 4u;
inline constexpr uint32_t kMaxPlayerLanternExtraDispEntities = 24u;

struct NpcLanternCarrier {
    float lantern_pos[3];
    float chr_pos[3];
    uint64_t disp_entity; // SprjFD4ModelDispEntity* of NPC carrier (0 if unavailable)
};
static_assert(sizeof(NpcLanternCarrier) == 32, "NpcLanternCarrier is 32 B");
static_assert(offsetof(NpcLanternCarrier, chr_pos) == 12, "NpcLanternCarrier chr_pos offset");
static_assert(offsetof(NpcLanternCarrier, disp_entity) == 24,
              "NpcLanternCarrier disp_entity offset");

struct LocalShadowTimeSliceInfo {
    float player_pos[3];
    float player_torch_pos[3];
    uint32_t stride; // 1 = off / <87 FPS, 2 = 87..145 FPS, 3 = >145 FPS
    uint32_t flags;  // bit 0 = has_player_pos, bit 1 = has_player_torch, bit 2 = shadow_bisect_bypass, bit 3 = force_legacy_mdi, bit 4 = has_player_lantern
    float player_lantern_pos[3];
    uint32_t npc_lantern_count; // 0..kMaxNpcLanternCarriers active waist-lantern NPCs
    uint64_t player_disp_entity; // SprjFD4ModelDispEntity* of local PlayerIns (0 if unavailable)
    NpcLanternCarrier npc_lanterns[kMaxNpcLanternCarriers];
    uint32_t player_extra_disp_count; // 0..kMaxPlayerLanternExtraDispEntities equipped weapons/attire (#33)
    uint32_t player_extra_disp_pad;
    uint64_t player_extra_disp_entities[kMaxPlayerLanternExtraDispEntities];
};
static_assert(sizeof(LocalShadowTimeSliceInfo) == 384, "LocalShadowTimeSliceInfo is 384 B");
static_assert(offsetof(LocalShadowTimeSliceInfo, player_torch_pos) == 12,
              "LocalShadowTimeSliceInfo player_torch_pos offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, stride) == 24,
              "LocalShadowTimeSliceInfo stride offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, flags) == 28,
              "LocalShadowTimeSliceInfo flags offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, player_lantern_pos) == 32,
              "LocalShadowTimeSliceInfo player_lantern_pos offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, npc_lantern_count) == 44,
              "LocalShadowTimeSliceInfo npc_lantern_count offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, player_disp_entity) == 48,
              "LocalShadowTimeSliceInfo player_disp_entity offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, npc_lanterns) == 56,
              "LocalShadowTimeSliceInfo npc_lanterns offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, player_extra_disp_count) == 184,
              "LocalShadowTimeSliceInfo player_extra_disp_count offset");
static_assert(offsetof(LocalShadowTimeSliceInfo, player_extra_disp_entities) == 192,
              "LocalShadowTimeSliceInfo player_extra_disp_entities offset");

inline void GetLocalShadowTimeSliceInfo(LocalShadowTimeSliceInfo& out) noexcept {
    if (bb_direct_vk_local_shadow_timeslice_info) {
        bb_direct_vk_local_shadow_timeslice_info(&out);
    } else {
        out = {};
        out.stride = 1u;
    }
}

inline void LogLocalShadowStaticStats(const uint64_t stats19[19]) noexcept {
    if (bb_direct_vk_log_local_shadow_static_stats && stats19) {
        bb_direct_vk_log_local_shadow_static_stats(stats19);
    }
}

inline void NoteExtShadowRotate(uint32_t kind, uint64_t val) noexcept {
    if (bb_direct_vk_note_ext_shadow_rotate) {
        bb_direct_vk_note_ext_shadow_rotate(kind, val);
    }
}

inline void NoteHandLanternPlayerFilterActive() noexcept {
    NoteExtShadowRotate(2u, 0ULL);
}

inline uint32_t GxCommandHeapBytes() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativeHeapsAndFixes) || !bb_direct_vk_gx_command_heap_bytes) {
        return 0x40000u; // Original PS4 256 KiB
    }
    const uint32_t bytes = bb_direct_vk_gx_command_heap_bytes();
    return (bytes >= 0x40000u) ? bytes : 0x40000u;
}

inline bool IntelTonemapFixEnabled() noexcept {
    if (!EnabledV5Sub(kV5Sub_NativeHeapsAndFixes) || !bb_direct_vk_intel_tonemap_fix) {
        return false;
    }
    return bb_direct_vk_intel_tonemap_fix() != 0;
}

inline bool GetLightGridOverride(uint32_t* out_w, uint32_t* out_h) noexcept {
    if (!EnabledV5Sub(kV5Sub_NativeHeapsAndFixes) || !bb_direct_vk_light_grid_override ||
        !out_w || !out_h) {
        return false;
    }
    return bb_direct_vk_light_grid_override(out_w, out_h) != 0;
}

inline void NoteGpuAllocator(const void* alloc,
                             uint64_t live_ranges,
                             uint64_t live_bytes) noexcept {
    if (!EnabledV5Sub(kV5Sub_NativeHeapsAndFixes) || !bb_direct_vk_note_gpu_allocator || !alloc) {
        return;
    }
    bb_direct_vk_note_gpu_allocator(alloc, live_ranges, live_bytes);
}

inline void NoteReleaseCheck(uint32_t hr) noexcept {
    if (bb_direct_vk_note_release_check) {
        bb_direct_vk_note_release_check(hr);
    }
}

struct YebisSceneScope {
    bool active = false;

    explicit YebisSceneScope(bool enter_now = true) noexcept {
        if (enter_now) {
            Enter();
        }
    }

    void Enter() noexcept {
        if (!active && EnabledV5Sub(kV5Sub_AsyncFramePipeline) && bb_direct_vk_yebis_scene_enter) {
            bb_direct_vk_yebis_scene_enter();
            active = true;
        }
    }

    void Leave() noexcept {
        if (active) {
            active = false;
            if (bb_direct_vk_yebis_scene_leave) {
                bb_direct_vk_yebis_scene_leave();
            }
        }
    }

    ~YebisSceneScope() noexcept {
        Leave();
    }

    YebisSceneScope(const YebisSceneScope&) = delete;
    YebisSceneScope& operator=(const YebisSceneScope&) = delete;
};

inline bool EnabledV6() noexcept {
    return (ActiveMask() & kModuleV6_FastPipeline) != 0u;
}

inline constexpr uint32_t kV6Sub_ZeroFaultCueStaging = 1u << 0; // V6.1: Direct batched Host->VRAM staging for transient cueHeap (0 mprotect faults, 0 512 MiB mirror)
inline constexpr uint32_t kV6Sub_StageARingBypass    = 1u << 1; // V6.2: Stage-A CollectRingBindings & PostDraw bypass for non-CeRam draws
inline constexpr uint32_t kV6Sub_StageBFastBind      = 1u << 2; // V6.3: Stage-B persistent frame-arena buffer memo & direct bind fast-path
inline constexpr uint32_t kV6Sub_GpuBarrierCoalesce  = 1u << 3; // V6.4: GPU transfer/barrier coalescing & redundant sync elimination

inline uint32_t ActiveV6SubMask() noexcept {
    return GetGxRuntimeFlags().v6_eff_mask;
}

inline bool EnabledV6Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v6_eff_mask & bit) != 0u;
}

inline bool EnabledV7() noexcept {
    return (ActiveMask() & kModuleV7_ZeroOverhead) != 0u;
}

inline constexpr uint32_t kV7Sub_BoundedCueAndQueries  = 1u << 0; // V7.1: O(1) cueHeap V# block-end bounding (0 SIGSEGV) & EndQuery case 0 direct zero-kick signal
inline constexpr uint32_t kV7Sub_StageAFastConstAndPrep = 1u << 1; // V7.2: Non-CeRam <=16 KiB CB Stage-A fast-path, in-pass small copy shadow & DrawPrep worker diet
inline constexpr uint32_t kV7Sub_HudFullBreakdown      = 1u << 2; // V7.3: Complete HUD Stage-B accounting, Faults/s + EoP/f & GPU Busy ms

inline uint32_t ActiveV7SubMask() noexcept {
    return GetGxRuntimeFlags().v7_eff_mask;
}

inline bool EnabledV7Sub(uint32_t bit) noexcept {
    return (GetGxRuntimeFlags().v7_eff_mask & bit) != 0u;
}

// ============================================================================
// Stage N (N1..N4): True Native Vulkan Engine (PS4 Emulator Demolition)
// ============================================================================
inline constexpr uint32_t kN1_NativeBuffers   = 1u << 0; // N1: Global 16 GiB NativeAllocDirectory + Direct VkBuffer VB/IB/CB/SRV/Texel resolution + 0-break in-pass transfers
inline constexpr uint32_t kN2_NativeTextures  = 1u << 1; // N2: Direct VkImageView / VkSampler handles on C++20 CGTextureGnm / CGRenderTargetGnm
inline constexpr uint32_t kN3_NativeCmdStream = 1u << 2; // N3: Direct VkCommandBuffer recording without PS4 DCB/PM4/Gcn::Context/Stage A
inline constexpr uint32_t kN4_NativeTimeline  = 1u << 3; // N4: Vulkan Timeline Semaphores replacing PS4 guest EoP memory polling

inline uint32_t ActiveNativeVkMask() noexcept {
    return GetGxRuntimeFlags().native_vk_mask;
}

inline bool EnabledNativeVk(uint32_t bit) noexcept {
    return (ActiveNativeVkMask() & bit) != 0u;
}

inline void NoteDirectExactBufferAlloc(const void* gpu_addr,
                                       uint32_t raw_byte_size,
                                       uint32_t alloc_byte_size,
                                       uint32_t is_native_owned) noexcept {
    if (!EnabledNativeVk(kN1_NativeBuffers) || !bb_direct_vk_note_exact_buffer_alloc ||
        !gpu_addr || alloc_byte_size == 0) {
        return;
    }
    bb_direct_vk_note_exact_buffer_alloc(
        gpu_addr, raw_byte_size, alloc_byte_size, is_native_owned);
}

inline void RegisterDirectNativeBuffer(uint32_t resource_id,
                                       const void* gpu_addr,
                                       uint32_t raw_byte_size,
                                       uint32_t alloc_byte_size,
                                       uint32_t bind_flags,
                                       uint32_t usage_type,
                                       uint32_t has_initial_data) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectBuffers) || !EnabledNativeVk(kN1_NativeBuffers) ||
        !bb_direct_vk_register_native_buffer || !gpu_addr || raw_byte_size == 0) {
        return;
    }
    bb_direct_vk_register_native_buffer(resource_id, gpu_addr, raw_byte_size, alloc_byte_size,
                                         bind_flags, usage_type, has_initial_data);
}

inline void RegisterTransientCueHeap(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV6Sub(kV6Sub_ZeroFaultCueStaging) || !bb_direct_vk_register_transient_cue_heap ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_register_transient_cue_heap(gpu_addr, byte_size);
}

inline void RegisterTransientCpuRing(const void* gpu_addr, uint64_t byte_size) noexcept {
    if (!EnabledV6Sub(kV6Sub_ZeroFaultCueStaging) || !bb_direct_vk_register_transient_cpu_ring ||
        !gpu_addr || byte_size == 0) {
        return;
    }
    bb_direct_vk_register_transient_cpu_ring(gpu_addr, byte_size);
}

inline void RegisterDirectNativeSampler(void* ssharp_4dw) noexcept {
    if (!EnabledNativeVk(kN2_NativeTextures) || !bb_direct_vk_register_native_sampler ||
        !ssharp_4dw) {
        return;
    }
    bb_direct_vk_register_native_sampler(ssharp_4dw);
}

inline void RegisterDirectNativeSrv(void* tsharp_8dw,
                                    uint32_t resource_id,
                                    uint32_t is_immutable) noexcept {
    if (!EnabledNativeVk(kN2_NativeTextures) || !bb_direct_vk_register_native_srv ||
        !tsharp_8dw) {
        return;
    }
    bb_direct_vk_register_native_srv(tsharp_8dw, resource_id, is_immutable);
}

// Type-3 Op::Nop (0x10) host-stream tag recognized by BbCp::CommandProcessor -> Vulkan::Rasterizer
inline constexpr uint32_t kNopPayloadTag = 0xBB564B00u; // 'BBVK'

enum class Op : uint32_t {
    CopyBufferBatch          = 1u,
    FillBuffer               = 2u,
    ClearColorImage          = 3u,
    CopyTextureRegion        = 4u,
    DecompressDepth          = 5u,
    EliminateFastClear       = 6u,
    ResolveColor             = 7u,
    UploadTextureSubresource = 8u,
    ClearDepthStencil        = 9u,
    // V2.1: Direct Index/Topology State, Direct/Indirect Draw & Dispatch stream
    SetIndexState            = 10u,
    DrawIndexed              = 11u,
    DrawIndexAddr            = 12u,
    DrawAuto                 = 13u,
    DrawIndirect             = 14u,
    DispatchDirect           = 15u,
    DispatchIndirect         = 16u,
    // V2.2: Coalesced bitmasked stage user-data SGPR packet
    SetStageUserData         = 17u,
    // V2.3: Coalesced context-register state batch & single-packet RTV/DSV binding
    SetContextRegsPacked     = 18u,
    SetRenderTarget          = 19u,
    SetDepthRenderTarget     = 20u,
    // V2.4: Coalesced End-of-Pipe 64-bit zero label release batch (up to 32 chunk/query labels per packet)
    ReleaseLabelsBatch       = 21u,
    // V3.3: Direct VkQueryPool OcclusionQuery (replaces 0x1077660 DMA_DATA + WAIT_REG_MEM + 2x EVENT_WRITE)
    OcclusionQuery           = 22u,
    // V5.2b: Coalesced End-of-Pipe 32-bit value label release batch (replaces ~533/frame 0x26aa5a0 EventWriteEop)
    ReleaseU32LabelsBatch    = 23u,
    // V6.2: Direct Timestamp / TimestampDisjoint Query (replaces ~339/frame 0x2169ec0/0x216a070 EventWriteEop + KickRecording)
    TimestampQuery           = 24u,
    // Block 4 Step 3.2: Single-packet VS & PS shader bind (replaces 6-packet / 29-dw VsShader and 9-packet / 40-dw PsShader)
    BindVsShader             = 25u,
    BindPsShader             = 26u,
    // Block 6 Step 6.1: Single-packet CS/ES/GS/HS/LS shader bind, HwInit, and VGT control
    BindCsShader             = 27u,
    BindEsShader             = 28u,
    BindGsShader             = 29u,
    BindHsShader             = 30u,
    BindLsShader             = 31u,
    InitDefaultHardwareState = 32u,
    SetVgtControl            = 33u,
    // Phase 3 Step 3.3: Fused DirectVk state + draw super-packet
    DrawBundle               = 34u,
    // Phase 4 Step 4.2: Execute pre-compiled GXWorker secondary VkCommandBuffer inside Dynamic Rendering
    ExecuteSecondaryCmds     = 35u,
    // Remaster v2: Native Vulkan 1.3 Post-Process pipeline (replaces Yebis2 black-box when enabled)
    NativePostProcess        = 36u,
    // Phase 2 (v1.2.4): Single-Pass Downsampler (SPD) in LDS for SSR glossy mip pyramid
    GenerateMipsSpd          = 37u,
    // Stage 3B (Stage A elimination): Direct dense 10-bit Raster/Blend/DS state IDs
    SetDirectStateIds        = 38u,
    // Step C: Split Static/Dynamic Local Shadow Cubemap save/load markers
    LocalShadowStaticOp      = 39u,
    // GPU-Driven Tier 1: Batched Shadow MDI compute cull + vkCmdDrawIndexedIndirectCount
    ShadowMdiDraw            = 40u,
    // GPU-Driven Tier 2: Main-Scene Static G-Buffer compute cull + MDI
    GbufMdiDraw              = 41u,
    // Stage 2 (v1.3.8): Bind exact per-frame CPU-1 clustered-light snapshot `snap_seq` on CPU 3
    ClusteredLightBind       = 42u,
    // Stage 3 (v1.3.8): Execute per-frame GPU Compute Skinning `snap_seq` BEFORE Shadows & G-Buffer
    GpuSkinningDispatch      = 43u,
    // Stage 3 Phase B (v1.3.8): Draw covered opaque skinned shadow submeshes from `curr_skinned_vb`
    SkinShadowMdiDraw        = 44u,
    // Stage 3 Phase B (v1.3.8): Draw covered skinned G-Buffer submeshes + RT7 Character MV
    SkinGbufMdiDraw          = 45u,
    // Stage 3 Phase B (Step 3.2D): Draw covered skinned 720p Object-Velocity submeshes (`Pass 0x2e`)
    SkinVelMdiDraw           = 46u,
};

// Stage 3C-1 / 4C: Flag bit in `Op::SetStageUserData` `pkt[2]` (`op_word`) proving that this
// stage's user-data update preserved all shader-specialization-relevant descriptor fields:
// - Vertex buffer V# tables (checked independently by `want_vsharps` before `SpecWordCheck`),
// - CBs (`dw2 != 0`, `dw1 & 0xBFFF0000`, `dw3 & 0xC07FFFFF`),
// - Sampled T# SRVs (valid bit, `dw3[31:28]` type, and exact `(nfmt, dfmt)` or common fast `nfmt`),
// - Buffer V# SRVs (valid bit, `dw1 & 0xBFFF0000`, `dw3 & 0xC07FFFFF`),
// - Samplers (`dw0 & 0x00108000`).
inline constexpr uint32_t kUdFlagSpecInvariant = 1u << 16;

// Stage 4C: Exact mirror of `Vulkan::DirectPso::kExcludedDfmtMaskByNfmt` (compile-time verified
// via `static_assert` in `tests/test_scene_resolution.cpp`).
inline constexpr uint64_t kExcludedDfmtMaskByNfmt[16] = {
    (1ULL << 4) | (1ULL << 11) | (1ULL << 13) | (1ULL << 14), // 0: Unorm (Format32..Format32_32_32_32)
    0ULL,                                                      // 1: Snorm
    0ULL,                                                      // 2: Uscaled
    0ULL,                                                      // 3: Sscaled
    0ULL,                                                      // 4: Uint
    0ULL,                                                      // 5: Sint
    ~0ULL,                                                     // 6: SnormNz
    (1ULL << 1),                                               // 7: Float (Format8)
    ~0ULL,                                                     // 8: Reserved
    (1ULL << 38) | (1ULL << 39) | (1ULL << 40),                // 9: Srgb (BC4/BC5/BC6)
    0ULL,                                                      // 10: Ubnorm
    ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL,                         // 11..15: Reserved
};

[[gnu::always_inline]] inline bool SrvSharpSpecEquivalent(
    const uint32_t* old_dw, const uint32_t* new_dw) noexcept
{
    const uint32_t o3 = old_dw[3];
    const uint32_t n3 = new_dw[3];
    const uint32_t o1 = old_dw[1];
    const uint32_t n1 = new_dw[1];
    if (((o3 | n3) & 0x80000000u) != 0u) [[likely]] {
        // Sampled T# Image (`ImageType` 8..15 sets dw3 bit 31; Buffer V# always has dw3[31:30]==0).
        if ((o3 & 0xF0000000u) != (n3 & 0xF0000000u)) {
            return false;
        }
        const bool o_valid = (old_dw[0] | (o1 & 0x3Fu)) != 0u;
        const bool n_valid = (new_dw[0] | (n1 & 0x3Fu)) != 0u;
        if (o_valid != n_valid) {
            return false;
        }
        if (!o_valid) {
            return true;
        }
        const uint32_t d1 = o1 ^ n1;
        if ((d1 & 0x3FF00000u) == 0u) [[likely]] {
            return true;
        }
        if ((d1 & 0x3C000000u) != 0u) {
            return false;
        }
        const uint32_t nf = (n1 >> 26) & 0xFu;
        const uint64_t bad = kExcludedDfmtMaskByNfmt[nf];
        return ((bad >> ((o1 >> 20) & 0x3Fu)) & 1ULL) == 0ULL &&
               ((bad >> ((n1 >> 20) & 0x3Fu)) & 1ULL) == 0ULL;
    }
    // Buffer SRV V# (`dw3[31] == 0`; bits 29:27 are `mtype`, bits 31:30 are `type == 0` for valid V#).
    const bool o_valid = (old_dw[2] != 0u) && ((o3 & 0xC0000000u) == 0u);
    const bool n_valid = (new_dw[2] != 0u) && ((n3 & 0xC0000000u) == 0u);
    if (o_valid != n_valid) {
        return false;
    }
    if (!o_valid) {
        return (old_dw[2] == 0u) == (new_dw[2] == 0u) &&
               ((o3 ^ n3) & 0xC0000000u) == 0u &&
               ((old_dw[0] | (o1 & 0x3Fu)) == 0u) == ((new_dw[0] | (n1 & 0x3Fu)) == 0u);
    }
    return ((o1 ^ n1) & 0xBFFF0000u) == 0u && ((o3 ^ n3) & 0xC07FFFFFu) == 0u;
}

// Tag stored in `CopyRegion::reserved` / `CopyRecord::reserved` when the C++20 engine itself
// populated `src_va` via CPU `memcpy` / `MapDynamicBuffer_B` / `StagingPool_Suballocate64K`,
// allowing `StageNativeCpuCopyBatch` & `DirectCopyBuffers` to bypass false-positive 4 KiB-page
// `IsRegionGpuModified` flags on shared `cueHeap` / `dcbHeap` pages.
inline constexpr uint32_t kCopyFlagKnownCpuSource = 0x43505531u; // 'CPU1'
// Tag used exclusively for `MtGuestCopyShadowCache` when `MapDynamicBuffer_B` maps a live staging
// node on the immediate context whose CPU bytes are populated between `Map` and `GXWorker` launch.
inline constexpr uint32_t kCopyFlagLiveStagingPtr = 0x4C495645u; // 'LIVE'

struct ExecuteSecondaryArgs {
    uint32_t worker_and_draws; // [0..7] = worker_id, [8..31] = recorded_draws
    uint32_t occ_and_flags;    // [0..15] = occ_query_block_id (0xFFFF = none), [16..31] = reserved
    uint64_t cmd_seq;
};
static_assert(sizeof(ExecuteSecondaryArgs) == 16, "ExecuteSecondaryArgs is 4 dwords");

struct CopyRegion {
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t byte_size;
    uint32_t reserved;
};
static_assert(sizeof(CopyRegion) == 24, "CopyRegion matches CoreGraphics2 CopyRecord (6 dwords)");

struct FillArgs {
    uint64_t dst_va;
    uint32_t byte_size;
    uint32_t fill_value;
};
static_assert(sizeof(FillArgs) == 16, "FillArgs is 4 dwords");

struct ClearColorArgs {
    uint64_t dst_va;
    uint32_t byte_size;
    uint32_t num_bits;
    uint32_t clear_rgba[4];
    uint64_t tsharp[4];
};
static_assert(sizeof(ClearColorArgs) == 64, "ClearColorArgs is 16 dwords");

struct CopyTextureRegionArgs {
    uint64_t srv_tsharp[4];
    uint64_t uav_tsharp[4];
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t dst_byte_size;
    uint32_t src_byte_size;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_z;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t dst_z;
    uint32_t copy_w;
    uint32_t copy_h;
    uint32_t copy_d;
    uint32_t reserved;
};
static_assert(sizeof(CopyTextureRegionArgs) == 128, "CopyTextureRegionArgs is 32 dwords");

struct DecompressDepthArgs {
    uint64_t dst_va;
    uint32_t dst_byte_size;
    uint32_t db_view;
    uint32_t db_regs[8];
    uint32_t htile_data_base;
    uint32_t htile_surface;
    uint32_t cb_db_extent;
    uint32_t first_slice;
    uint32_t slice_count;
    uint32_t reserved;
};
static_assert(sizeof(DecompressDepthArgs) == 72, "DecompressDepthArgs is 18 dwords");

struct EliminateFastClearArgs {
    uint64_t dst_va;
    uint32_t dst_byte_size;
    uint32_t first_slice;
    uint32_t slice_count;
    uint32_t cb_regs[11];
};
static_assert(sizeof(EliminateFastClearArgs) == 64, "EliminateFastClearArgs is 16 dwords");

struct ResolveColorArgs {
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t dst_byte_size;
    uint32_t src_byte_size;
    uint32_t src_cb_regs[11];
    uint32_t dst_cb_regs[11];
};
static_assert(sizeof(ResolveColorArgs) == 112, "ResolveColorArgs is 28 dwords");

struct UploadTextureArgs {
    uint64_t real_tsharp[4];
    uint64_t src_stage_va;
    uint64_t dst_va;
    uint32_t src_byte_size;
    uint32_t dst_byte_size;
    uint32_t offset_x;
    uint32_t offset_y;
    uint32_t offset_z;
    uint32_t extent_w;
    uint32_t extent_h;
    uint32_t extent_d;
    uint32_t buf_row_len;
    uint32_t buf_img_height;
    uint32_t reserved0;
    uint32_t reserved1;
};
static_assert(sizeof(UploadTextureArgs) == 96, "UploadTextureArgs is 24 dwords");

struct ClearDepthStencilArgs {
    uint64_t dst_va;
    uint32_t dst_byte_size;
    uint32_t db_view;
    uint32_t db_regs[8];
    uint32_t htile_data_base;
    uint32_t cb_db_extent;
    uint32_t first_slice;
    uint32_t slice_count;
    float    depth_clear;
    uint32_t stencil_and_flags;
};
static_assert(sizeof(ClearDepthStencilArgs) == 72, "ClearDepthStencilArgs is 18 dwords");

// Reserves `needed_dwords` in a Gnm DrawCommandBuffer (`+0x08` endptr, `+0x10` cmdptr, `+0x18` reserveCb, `+0x20` userData).
inline uint32_t* ReserveDcbDwords(void* dcb_raw, uint32_t needed_dwords) noexcept {
    auto* dcb = static_cast<uint8_t*>(dcb_raw);
    uintptr_t end_ptr = *reinterpret_cast<uintptr_t*>(dcb + 0x08);
    uintptr_t cmd_ptr = *reinterpret_cast<uintptr_t*>(dcb + 0x10);
    if (cmd_ptr > end_ptr || ((end_ptr - cmd_ptr) >> 2) < static_cast<uintptr_t>(needed_dwords)) {
        using ReserveFn = bool (*)(void*, uint32_t, void*);
        auto fn = *reinterpret_cast<ReserveFn*>(dcb + 0x18);
        if (!fn || !fn(dcb, needed_dwords, *reinterpret_cast<void**>(dcb + 0x20))) {
            return nullptr;
        }
        end_ptr = *reinterpret_cast<uintptr_t*>(dcb + 0x08);
        cmd_ptr = *reinterpret_cast<uintptr_t*>(dcb + 0x10);
        if (cmd_ptr > end_ptr || ((end_ptr - cmd_ptr) >> 2) < static_cast<uintptr_t>(needed_dwords)) {
            return nullptr;
        }
    }
    *reinterpret_cast<uintptr_t*>(dcb + 0x10) = cmd_ptr + (static_cast<uintptr_t>(needed_dwords) << 2);
    return reinterpret_cast<uint32_t*>(cmd_ptr);
}

inline constexpr uint32_t MakeNopHeader(uint32_t body_dwords) noexcept {
    // Type 3 (3 << 30) | ((body_dwords - 1) << 16) | (Op::Nop (0x10) << 8)
    return 0xC0001000u | ((body_dwords - 1u) << 16);
}

inline bool IsImmediateGfxDcb(const void* dcb_raw) noexcept {
    if (!dcb_raw) {
        return false;
    }
    const auto* dcb_bytes = static_cast<const uint8_t*>(dcb_raw);
    const auto* outer_ctx = *reinterpret_cast<const uint8_t* const*>(dcb_bytes + 0xB490);
    return outer_ctx && (outer_ctx + 0x10 == dcb_bytes) &&
           (*reinterpret_cast<const uint32_t*>(outer_ctx + 0xB510) == 0u);
}

// Emits batched GPU buffer copies directly to Vulkan::Rasterizer::DirectCopyBuffers (up to 32 regions per packet = 195 dwords).
inline bool EmitCopyBufferBatch(void* dcb_raw, const CopyRegion* regions, uint32_t count) noexcept {
    if (!dcb_raw || !regions || count == 0u) {
        return true;
    }
    if (bb_direct_vk_mt_note_copy_batch && IsImmediateGfxDcb(dcb_raw)) {
        bb_direct_vk_mt_note_copy_batch(regions, count);
    }
    constexpr uint32_t kMaxRegionsPerPacket = 32u;
    uint32_t offset = 0u;
    while (offset < count) {
        uint32_t batch = ((count - offset) < kMaxRegionsPerPacket) ? (count - offset) : kMaxRegionsPerPacket;
        uint32_t body_dwords = 2u + batch * 6u; // [0]=kNopPayloadTag, [1]=Op|(batch<<16), [2..]=CopyRegion[batch]
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + body_dwords);
        while (!pkt && batch > 1u) {
            // Shrink packet size down to 1 region (9 dwords) so a nearly-full DCB chunk
            // does not needlessly fall back to the legacy fefebf9f compute copy shader.
            batch >>= 1;
            body_dwords = 2u + batch * 6u;
            pkt = ReserveDcbDwords(dcb_raw, 1u + body_dwords);
        }
        if (!pkt) {
            return false;
        }
        pkt[0] = MakeNopHeader(body_dwords);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::CopyBufferBatch) | (batch << 16);
        std::memcpy(&pkt[3], &regions[offset], static_cast<size_t>(batch) * sizeof(CopyRegion));
        offset += batch;
    }
    return true;
}

inline bool EmitCopyBuffer(void* dcb_raw,
                           uint64_t dst_va,
                           uint64_t src_va,
                           uint64_t byte_size,
                           uint32_t flags = 0u) noexcept {
    if (!dcb_raw || !dst_va || !src_va || byte_size == 0ULL) {
        return true;
    }
    // Split multi-GiB transfers into 256 MiB regions so uint32_t byte_size never overflows.
    constexpr uint64_t kMaxChunk = 0x10000000ULL;
    while (byte_size != 0ULL) {
        const uint32_t chunk = (byte_size > kMaxChunk) ? static_cast<uint32_t>(kMaxChunk) : static_cast<uint32_t>(byte_size);
        const CopyRegion reg{dst_va, src_va, chunk, flags};
        if (!EmitCopyBufferBatch(dcb_raw, &reg, 1u)) {
            return false;
        }
        dst_va    += chunk;
        src_va    += chunk;
        byte_size -= chunk;
    }
    return true;
}

inline bool EmitCopyBufferFromCpu(void* dcb_raw,
                                  uint64_t dst_va,
                                  uint64_t src_va,
                                  uint64_t byte_size) noexcept {
    return EmitCopyBuffer(dcb_raw, dst_va, src_va, byte_size, kCopyFlagKnownCpuSource);
}

inline bool EmitFillBuffer(void* dcb_raw, uint64_t dst_va, uint64_t byte_size, uint32_t fill_value) noexcept {
    if (!dcb_raw || !dst_va || byte_size == 0ULL) {
        return true;
    }
    if (bb_direct_vk_mt_invalidate_copy_shadow && IsImmediateGfxDcb(dcb_raw)) {
        bb_direct_vk_mt_invalidate_copy_shadow(dst_va, byte_size);
    }
    constexpr uint64_t kMaxChunk = 0x10000000ULL;
    while (byte_size != 0ULL) {
        const uint32_t chunk = (byte_size > kMaxChunk) ? static_cast<uint32_t>(kMaxChunk) : static_cast<uint32_t>(byte_size);
        constexpr uint32_t kBodyDwords = 2u + 4u; // [0]=tag, [1]=Op::FillBuffer, [2..5]=FillArgs
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + kBodyDwords);
        if (!pkt) {
            return false;
        }
        pkt[0] = MakeNopHeader(kBodyDwords);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::FillBuffer);
        const FillArgs args{dst_va, chunk, fill_value};
        std::memcpy(&pkt[3], &args, sizeof(FillArgs));
        dst_va    += chunk;
        byte_size -= chunk;
    }
    return true;
}

inline bool EmitClearColorImage(void* dcb_raw, const ClearColorArgs& args) noexcept {
    if (!dcb_raw || !args.dst_va || args.byte_size == 0u) {
        return true;
    }
    constexpr uint32_t kBodyDwords = 2u + 16u; // [0]=tag, [1]=Op::ClearColorImage, [2..17]=ClearColorArgs
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + kBodyDwords);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(kBodyDwords);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::ClearColorImage);
    std::memcpy(&pkt[3], &args, sizeof(ClearColorArgs));
    return true;
}

inline bool EmitCopyTextureRegion(void* dcb_raw, const CopyTextureRegionArgs& args) noexcept {
    if (!dcb_raw || args.copy_w == 0u || args.copy_h == 0u || args.copy_d == 0u) {
        return true;
    }
    constexpr uint32_t kBodyDwords = 2u + 32u; // [0]=tag, [1]=Op::CopyTextureRegion, [2..33]=CopyTextureRegionArgs
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + kBodyDwords);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(kBodyDwords);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::CopyTextureRegion);
    std::memcpy(&pkt[3], &args, sizeof(CopyTextureRegionArgs));
    return true;
}

template <Op kOp, typename ArgsT>
inline bool EmitFixedPacket(void* dcb_raw, const ArgsT& args) noexcept {
    static_assert((sizeof(ArgsT) % 4u) == 0u, "ArgsT must be dword-aligned");
    if (!dcb_raw) {
        return false;
    }
    constexpr uint32_t kBodyDwords = 2u + static_cast<uint32_t>(sizeof(ArgsT) / 4u);
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + kBodyDwords);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(kBodyDwords);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(kOp);
    std::memcpy(&pkt[3], &args, sizeof(ArgsT));
    return true;
}

inline bool EmitDecompressDepth(void* dcb_raw, const DecompressDepthArgs& args) noexcept {
    return EmitFixedPacket<Op::DecompressDepth>(dcb_raw, args);
}

inline bool EmitEliminateFastClear(void* dcb_raw, const EliminateFastClearArgs& args) noexcept {
    return EmitFixedPacket<Op::EliminateFastClear>(dcb_raw, args);
}

inline bool EmitResolveColor(void* dcb_raw, const ResolveColorArgs& args) noexcept {
    return EmitFixedPacket<Op::ResolveColor>(dcb_raw, args);
}

inline bool EmitUploadTextureSubresource(void* dcb_raw, const UploadTextureArgs& args) noexcept {
    return EmitFixedPacket<Op::UploadTextureSubresource>(dcb_raw, args);
}

inline bool EmitClearDepthStencil(void* dcb_raw, const ClearDepthStencilArgs& args) noexcept {
    return EmitFixedPacket<Op::ClearDepthStencil>(dcb_raw, args);
}

inline constexpr uint32_t kNativePostFlag_Lut3d        = 1u << 0;
inline constexpr uint32_t kNativePostFlag_AutoExposure = 1u << 1;
inline constexpr uint32_t kNativePostFlag_Ca           = 1u << 2;
inline constexpr uint32_t kNativePostFlag_TrueBlack    = 1u << 3;
inline constexpr uint32_t kNativePostFlag_ResetHistory = 1u << 4;
inline constexpr uint32_t kNativePostFlag_Bloom        = 1u << 5;
inline constexpr uint32_t kNativePostFlag_MotionBlur   = 1u << 6;
inline constexpr uint32_t kNativePostFlag_HasDepth     = 1u << 7;
inline constexpr uint32_t kNativePostFlag_HasVel       = 1u << 8;
inline constexpr uint32_t kNativePostFlag_Dof          = 1u << 9;
inline constexpr uint32_t kNativePostFlag_DofCustom    = 1u << 10;
inline constexpr uint32_t kNativePostFlag_DofNearCust  = 1u << 11;
inline constexpr uint32_t kNativePostFlag_DofFarCust   = 1u << 12;
inline constexpr uint32_t kNativePostFlag_DofAutoFocus = 1u << 13;
inline constexpr uint32_t kNativePostFlag_CamMoved     = 1u << 14;
inline constexpr uint32_t kNativePostFlag_ObjMoved     = 1u << 15;

struct NativePostProcessArgs {
    uint64_t in_color_tsharp[4];
    uint64_t lut3d_tsharp[4];
    uint64_t in_depth_tsharp[4];
    uint64_t vel_tsharp[4];
    uint32_t out_cb_regs[11];
    uint32_t flags;
    int32_t  tone_type;
    float    exposure;
    float    gamma;
    float    tone_factor;
    float    filmic_contrast;
    float    scene_lum_scale;
    float    middle_gray;
    float    min_exposure;
    float    max_exposure;
    float    meter_rect[4];
    float    adapt_sens;
    float    adapt_scale;
    float    adapt_speed_limit;
    float    dark_sens;
    float    dark_scale;
    float    dark_speed_limit;
    float    hue_rad;
    float    saturation;
    float    value_scale;
    float    contrast;
    float    vig_power;
    float    vig_fov_dep;
    float    fov_y_rad;
    float    aspect;
    float    ca_lat_disp[2];
    float    ca_uni_disp[2];
    int32_t  ca_wave_samples;
    float    delta_time_sec;
    uint32_t frame_index;
    uint32_t out_width;
    uint32_t out_height;
    // Step 2: Live GPARAM Bloom & Glare parameters
    float    bloom_luminance;
    float    bloom_threshold;
    float    bloom_remap;
    float    bloom_radius_scale;
    float    bloom_luma_gamma;
    float    bloom_dispersion;
    int32_t  glare_shape;
    uint32_t bloom_reserved;
    // Step 3: Native Motion Blur (row-vector inv(curVP) * prevVP + live GPARAM MB settings)
    float    clip_to_prev_clip[16];
    float    mb_time_ratio;
    float    mb_max_len;
    float    mb_vel_scale;
    float    mb_near_z;
    // Step 4: Native Depth of Field (live GPARAM physical thin-lens + CustomDof + AutoFocus)
    float    dof_focus_dist;     // param+0x1b0
    float    dof_fstop;          // param+0x1b4
    float    dof_ccd_diag_mm;    // param+0x1c0 (default 43.267 mm)
    float    dof_scale;          // param+0x1d8 (clamped (0, 0.5])
    float    dof_near_start;     // param+0x2dc
    float    dof_near_end;       // param+0x2e0
    float    dof_near_coc_size;  // param+0x2e4
    float    dof_near_coc_scale; // param+0x2e8
    float    dof_far_start;      // param+0x2ec
    float    dof_far_end;        // param+0x2f0
    float    dof_far_coc_size;   // param+0x2f4
    float    dof_far_coc_scale;  // param+0x2f8
    float    dof_far_cutoff;     // param+0x2fc
    float    dof_view_near_z;    // linear depth near plane (m)
    float    dof_view_far_z;     // linear depth far plane (m)
    float    dof_af_sens;        // param+0x190 (AutoFocus speed)
};
static_assert(sizeof(NativePostProcessArgs) == 496, "NativePostProcessArgs is 124 dwords");

inline bool IsNativePostFxEnabled() noexcept {
    return bb_direct_vk_native_postfx_enabled && (bb_direct_vk_native_postfx_enabled() != 0);
}

inline float GetFrameDtSec() noexcept {
    if (bb_direct_vk_frame_dt_sec) {
        return bb_direct_vk_frame_dt_sec();
    }
    return 1.0f / 60.0f;
}

inline bool IsTrueBlackEnabled() noexcept {
    return bb_direct_vk_true_black_enabled && (bb_direct_vk_true_black_enabled() != 0);
}

inline bool EmitNativePostProcess(void* dcb_raw, const NativePostProcessArgs& args) noexcept {
    return EmitFixedPacket<Op::NativePostProcess>(dcb_raw, args);
}

struct GenerateMipsSpdArgs {
    uint32_t tex_tsharp[8]; // 32 B: full Gcn::Image T# of mipmapped target
    uint32_t base_width;    // 4 B: mip 0 width
    uint32_t base_height;   // 4 B: mip 0 height
    uint32_t num_mips;      // 4 B: total mip levels (e.g. 6 -> generates mips 1..5)
    uint32_t flags;         // 4 B: reserved (0)
};
static_assert(sizeof(GenerateMipsSpdArgs) == 48, "GenerateMipsSpdArgs is 12 dwords");

inline bool IsSsrSpdEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_SsrSpd) != 0u;
}

inline bool EmitGenerateMipsSpd(void* dcb_raw, const GenerateMipsSpdArgs& args) noexcept {
    return EmitFixedPacket<Op::GenerateMipsSpd>(dcb_raw, args);
}

enum class LocalShadowStaticAction : uint32_t {
    BeginBuild = 1u,
    SaveStatic = 2u,
    LoadStatic = 3u,
    SaveFull   = 4u,
    LoadFull   = 5u,
};

struct LocalShadowStaticOpArgs {
    uint32_t action;
    uint32_t slot_id;
    uint32_t dim;
    uint32_t flags;
    uint64_t cam_hash;
};
static_assert(sizeof(LocalShadowStaticOpArgs) == 24, "LocalShadowStaticOpArgs is 6 dwords");

inline bool EmitLocalShadowStaticOp(void* dcb_raw, const LocalShadowStaticOpArgs& args) noexcept {
    return EmitFixedPacket<Op::LocalShadowStaticOp>(dcb_raw, args);
}

struct ShadowMdiDrawArgs {
    uint32_t batch_id;
    uint32_t view_idx;
    uint32_t dim;
    uint32_t flags; // bit 0 = is_build_pass, bit 1 = is_csm
};
static_assert(sizeof(ShadowMdiDrawArgs) == 16, "ShadowMdiDrawArgs is 4 dwords");

inline bool EmitShadowMdiDraw(void* dcb_raw, const ShadowMdiDrawArgs& args) noexcept {
    return EmitFixedPacket<Op::ShadowMdiDraw>(dcb_raw, args);
}

struct GbufMdiDrawArgs {
    uint32_t frame_id;
    uint32_t flags; // bit 0 = dry_run_audit
};
static_assert(sizeof(GbufMdiDrawArgs) == 8, "GbufMdiDrawArgs is 2 dwords");

inline bool EmitGbufMdiDraw(void* dcb_raw, const GbufMdiDrawArgs& args) noexcept {
    return EmitFixedPacket<Op::GbufMdiDraw>(dcb_raw, args);
}

struct ClusteredLightBindArgs {
    uint64_t snap_seq;
};
static_assert(sizeof(ClusteredLightBindArgs) == 8, "ClusteredLightBindArgs is 2 dwords");

inline bool EmitClusteredLightBind(void* dcb_raw, uint64_t snap_seq) noexcept {
    const ClusteredLightBindArgs args{snap_seq};
    return EmitFixedPacket<Op::ClusteredLightBind>(dcb_raw, args);
}

struct GpuSkinningDispatchArgs {
    uint64_t snap_seq;
};
static_assert(sizeof(GpuSkinningDispatchArgs) == 8, "GpuSkinningDispatchArgs is 2 dwords");

inline bool EmitGpuSkinningDispatch(void* dcb_raw, uint64_t snap_seq) noexcept {
    const GpuSkinningDispatchArgs args{snap_seq};
    return EmitFixedPacket<Op::GpuSkinningDispatch>(dcb_raw, args);
}

struct SkinShadowMdiDrawArgs {
    uint64_t snap_seq;
    uint32_t view_idx;
    uint32_t flags; // bit 15 = is_csm (bits 0..1 = cascade_idx), else bits 0..15 = local shadow dim
};
static_assert(sizeof(SkinShadowMdiDrawArgs) == 16, "SkinShadowMdiDrawArgs is 4 dwords");

inline bool EmitSkinShadowMdiDraw(void* dcb_raw, uint64_t snap_seq, uint32_t view_idx,
                                  uint32_t flags) noexcept {
    const SkinShadowMdiDrawArgs args{snap_seq, view_idx, flags};
    return EmitFixedPacket<Op::SkinShadowMdiDraw>(dcb_raw, args);
}

struct SkinGbufMdiDrawArgs {
    uint64_t snap_seq;
    uint32_t flags;
    uint32_t pad;
};
static_assert(sizeof(SkinGbufMdiDrawArgs) == 16, "SkinGbufMdiDrawArgs is 4 dwords");

inline bool EmitSkinGbufMdiDraw(void* dcb_raw, uint64_t snap_seq, uint32_t flags) noexcept {
    const SkinGbufMdiDrawArgs args{snap_seq, flags, 0u};
    return EmitFixedPacket<Op::SkinGbufMdiDraw>(dcb_raw, args);
}

struct SkinVelMdiDrawArgs {
    uint64_t snap_seq;
    uint32_t flags;
    uint32_t pad;
};
static_assert(sizeof(SkinVelMdiDrawArgs) == 16, "SkinVelMdiDrawArgs is 4 dwords");

inline bool EmitSkinVelMdiDraw(void* dcb_raw, uint64_t snap_seq, uint32_t flags) noexcept {
    const SkinVelMdiDrawArgs args{snap_seq, flags, 0u};
    return EmitFixedPacket<Op::SkinVelMdiDraw>(dcb_raw, args);
}

// ============================================================================
// V2.1: Direct Index/Topology State, Direct/Indirect Draw & Dispatch Stream
// ============================================================================

inline constexpr uint32_t kIndexFlag_SetPrim      = 1u << 8;
inline constexpr uint32_t kIndexFlag_SetIbAddr    = 1u << 9;
inline constexpr uint32_t kIndexFlag_SetIndexSize = 1u << 10;

struct SetIndexStateArgs {
    uint64_t ib_va;
    uint32_t prim_type;
    uint32_t index_and_flags; // bits[0..7]=index_size (0=16b,1=32b), bits[8..10]=kIndexFlag_*
};
static_assert(sizeof(SetIndexStateArgs) == 16, "SetIndexStateArgs is 4 dwords");

struct DrawIndexedArgs {
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t start_index;
    int32_t  base_vertex;
};
static_assert(sizeof(DrawIndexedArgs) == 16, "DrawIndexedArgs is 4 dwords");

struct DrawIndexAddrArgs {
    uint64_t ib_va;
    uint32_t index_count;
    uint32_t prim_and_size; // bits[0..5]=prim_type, bit 8=set_prim, bit 9=set_index_size, bits[16..23]=index_size
};
static_assert(sizeof(DrawIndexAddrArgs) == 16, "DrawIndexAddrArgs is 4 dwords");

struct DrawAutoArgs {
    uint32_t vertex_count;
    uint32_t instance_count;
    int32_t  start_vertex;
};
static_assert(sizeof(DrawAutoArgs) == 12, "DrawAutoArgs is 3 dwords");

struct DrawIndirectArgs {
    uint64_t args_va;
    uint32_t byte_offset;
    uint32_t is_indexed;
};
static_assert(sizeof(DrawIndirectArgs) == 16, "DrawIndirectArgs is 4 dwords");

struct DispatchDirectArgs {
    uint32_t group_x;
    uint32_t group_y;
    uint32_t group_z;
};
static_assert(sizeof(DispatchDirectArgs) == 12, "DispatchDirectArgs is 3 dwords");

struct DispatchIndirectArgs {
    uint64_t args_va;
    uint32_t byte_offset;
    uint32_t reserved;
};
static_assert(sizeof(DispatchIndirectArgs) == 16, "DispatchIndirectArgs is 4 dwords");

// Preserves sce::Gnm::DrawCommandBuffer::m_flags bit 0 (+0x28) for ZPass SET_PREDICATION.
inline uint32_t GetDcbPredicationBit(const void* dcb_raw) noexcept {
    return (*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(dcb_raw) + 0x28)) & 1u;
}

template <Op kOp, typename ArgsT>
inline bool EmitPredicatedPacket(void* dcb_raw, const ArgsT& args) noexcept {
    static_assert((sizeof(ArgsT) % 4u) == 0u, "ArgsT must be dword-aligned");
    if (!dcb_raw) {
        return false;
    }
    constexpr uint32_t kBodyDwords = 2u + static_cast<uint32_t>(sizeof(ArgsT) / 4u);
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + kBodyDwords);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(kBodyDwords) | GetDcbPredicationBit(dcb_raw);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(kOp);
    std::memcpy(&pkt[3], &args, sizeof(ArgsT));
    return true;
}

inline bool EmitSetIndexState(void* dcb_raw, const SetIndexStateArgs& args) noexcept {
    if ((args.index_and_flags & (kIndexFlag_SetPrim | kIndexFlag_SetIbAddr | kIndexFlag_SetIndexSize)) == 0u) {
        return true;
    }
    return EmitFixedPacket<Op::SetIndexState>(dcb_raw, args);
}

inline bool EmitDrawIndexed(
    void* dcb_raw,
    uint32_t index_count,
    uint32_t instance_count,
    uint32_t start_index,
    int32_t base_vertex) noexcept
{
    const DrawIndexedArgs args{index_count, instance_count, start_index, base_vertex};
    return EmitPredicatedPacket<Op::DrawIndexed>(dcb_raw, args);
}

inline bool EmitDrawIndexAddr(
    void* dcb_raw,
    uint64_t ib_va,
    uint32_t index_count,
    uint32_t prim_type,
    uint32_t index_size) noexcept
{
    const uint32_t flags = (prim_type & 0x3Fu) | 0x100u | 0x200u | ((index_size & 0xFFu) << 16);
    const DrawIndexAddrArgs args{ib_va, index_count, flags};
    return EmitPredicatedPacket<Op::DrawIndexAddr>(dcb_raw, args);
}

inline bool EmitDrawAuto(
    void* dcb_raw,
    uint32_t vertex_count,
    uint32_t instance_count,
    int32_t start_vertex) noexcept
{
    const DrawAutoArgs args{vertex_count, instance_count, start_vertex};
    return EmitPredicatedPacket<Op::DrawAuto>(dcb_raw, args);
}

inline bool EmitDrawIndirect(
    void* dcb_raw,
    uint64_t args_va,
    uint32_t byte_offset,
    bool is_indexed) noexcept
{
    const DrawIndirectArgs args{args_va, byte_offset, is_indexed ? 1u : 0u};
    return EmitPredicatedPacket<Op::DrawIndirect>(dcb_raw, args);
}

inline bool EmitDispatchDirect(
    void* dcb_raw,
    uint32_t group_x,
    uint32_t group_y,
    uint32_t group_z) noexcept
{
    const DispatchDirectArgs args{group_x, group_y, group_z};
    return EmitPredicatedPacket<Op::DispatchDirect>(dcb_raw, args);
}

inline bool EmitDispatchIndirect(
    void* dcb_raw,
    uint64_t args_va,
    uint32_t byte_offset) noexcept
{
    const DispatchIndirectArgs args{args_va, byte_offset, 0u};
    return EmitPredicatedPacket<Op::DispatchIndirect>(dcb_raw, args);
}

// ============================================================================
// V2.2: Native C++20 V# Descriptor Builders, Active Stage / PS Input Linkage,
//       and Coalesced Bitmasked Stage User-Data SGPR Emitter
// ============================================================================

// Verified against eboot.bin file offset 0x48d55c0 (VMA 0x48d15c0) minus Bank::Sh (0x2C00):
//   0: CS=0x240, 1: PS=0x00C, 2: VS=0x04C, 3: GS=0x08C, 4: ES=0x0CC, 5: HS=0x10C, 6: LS=0x14C
inline constexpr uint16_t kShStageUserDataBase[8] = {
    0x0240u, 0x000Cu, 0x004Cu, 0x008Cu, 0x00CCu, 0x010Cu, 0x014Cu, 0x0000u
};

// Direct SET_SH_REG fallback without Razor NOP packets when dst_reg + count > 16.
inline void EmitSetShRegDirect(
    void* dcb_raw,
    uint32_t gnm_stage,
    uint32_t dst_reg,
    const uint32_t* dwords,
    uint32_t count) noexcept
{
    if (!dcb_raw || count == 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 2u + count);
    if (!pkt) {
        return;
    }
    const uint32_t shader_type_bit =
        (*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(dcb_raw) + 0x28)) & 2u;
    pkt[0] = 0xC0007600u | (count << 16) | shader_type_bit;
    pkt[1] = static_cast<uint32_t>(kShStageUserDataBase[gnm_stage & 7u]) + dst_reg;
    std::memcpy(&pkt[2], dwords, count * sizeof(uint32_t));
}

struct StageUserDataBatch {
    uint32_t vals[16];
    uint32_t mask = 0u;
    StageUserDataBatch() noexcept : mask(0u) {}

    inline void SetDwords(void* dcb_raw, uint32_t gnm_stage, uint32_t dst_reg, const void* src, uint32_t count) noexcept {
        if (dst_reg + count <= 16u) {
            std::memcpy(&vals[dst_reg], src, count * sizeof(uint32_t));
            mask |= ((1u << count) - 1u) << dst_reg;
        } else {
            EmitSetShRegDirect(dcb_raw, gnm_stage, dst_reg, static_cast<const uint32_t*>(src), count);
        }
    }

    inline void SetPtr(void* dcb_raw, uint32_t gnm_stage, uint32_t dst_reg, const void* ptr) noexcept {
        const uint64_t va = reinterpret_cast<uint64_t>(ptr);
        const uint32_t dw[2] = {static_cast<uint32_t>(va), static_cast<uint32_t>(va >> 32)};
        SetDwords(dcb_raw, gnm_stage, dst_reg, dw, 2u);
    }

    inline void SetDword(void* dcb_raw, uint32_t gnm_stage, uint32_t dst_reg, uint32_t val) noexcept {
        SetDwords(dcb_raw, gnm_stage, dst_reg, &val, 1u);
    }

    inline void Flush(void* dcb_raw, uint32_t gnm_stage, bool spec_invariant = false) noexcept {
        if (mask == 0u || !dcb_raw) {
            return;
        }
        const uint32_t count = static_cast<uint32_t>(__builtin_popcount(mask));
        const uint32_t body_dwords = 3u + count;
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + body_dwords);
        if (!pkt) {
            mask = 0u;
            return;
        }
        const uint32_t sh_base = static_cast<uint32_t>(kShStageUserDataBase[gnm_stage & 7u]);
        pkt[0] = MakeNopHeader(body_dwords);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetStageUserData) |
                 (spec_invariant ? kUdFlagSpecInvariant : 0u);
        pkt[3] = sh_base | ((mask & 0xFFFFu) << 16);
        uint32_t m = mask & 0xFFFFu;
        const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(m));
        const uint32_t shifted = m >> tz;
        if ((shifted & (shifted + 1u)) == 0u) [[likely]] {
            std::memcpy(&pkt[4], &vals[tz], count * sizeof(uint32_t));
        } else {
            uint32_t out_idx = 4u;
            while (m != 0u) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(m));
                m &= (m - 1u);
                pkt[out_idx++] = vals[bit];
            }
        }
        mask = 0u;
    }
};

inline void EmitSinglePtrUserData(void* dcb_raw, uint32_t gnm_stage, uint32_t dst_reg, const void* ptr) noexcept {
    StageUserDataBatch b{};
    b.SetPtr(dcb_raw, gnm_stage, dst_reg, ptr);
    b.Flush(dcb_raw, gnm_stage);
}

// 1-to-1 C++20 replacement for libSceGnm V# Buffer helpers:
//   0x1070710 setBaseAddress, 0x1070730 setStride, 0x10707b0 setNumElements,
//   0x1070960 initAsConstantBuffer, 0x10710c0 setResourceMemoryType, 0x1071180 getBaseAddress.
inline uint64_t Vsharp_GetBaseAddress(const void* vsharp_ptr) noexcept {
    const auto* v = static_cast<const uint32_t*>(vsharp_ptr);
    return static_cast<uint64_t>(v[0]) | (static_cast<uint64_t>(v[1] & 0xFFFu) << 32);
}

inline void Vsharp_SetBaseAddress(void* vsharp_ptr, uint64_t addr) noexcept {
    auto* v = static_cast<uint32_t*>(vsharp_ptr);
    v[0] = static_cast<uint32_t>(addr);
    v[1] = (v[1] & 0xFFFFF000u) | (static_cast<uint32_t>(addr >> 32) & 0xFFFu);
}

inline void Vsharp_SetStride(void* vsharp_ptr, uint32_t stride) noexcept {
    auto* v = static_cast<uint32_t*>(vsharp_ptr);
    v[1] = (v[1] & 0xC000FFFFu) | ((stride << 16) & 0x3FFF0000u);
}

inline void Vsharp_SetNumElements(void* vsharp_ptr, uint32_t num_elements) noexcept {
    static_cast<uint32_t*>(vsharp_ptr)[2] = num_elements;
}

inline void Vsharp_InitAsConstantBuffer(void* vsharp_ptr, const void* addr_ptr, uint32_t byte_size) noexcept {
    const uint64_t addr = reinterpret_cast<uint64_t>(addr_ptr);
    auto* v = static_cast<uint32_t*>(vsharp_ptr);
    v[0] = static_cast<uint32_t>(addr);
    v[1] = (static_cast<uint32_t>(addr >> 32) & 0xFFFu) | 0x00100000u;
    v[2] = static_cast<uint32_t>(byte_size + 15u) >> 4;
    v[3] = 0x20077FACu;
}

inline void Vsharp_SetResourceMemoryType(
    void* vsharp_ptr,
    uint32_t mtype,
    uint32_t l1_cache_bypass,
    uint32_t kcache_enable) noexcept
{
    auto* v = static_cast<uint32_t*>(vsharp_ptr);
    const uint32_t d_hi = ((mtype >> 2) & 0x4u) | ((l1_cache_bypass != 0u) ? 0x3u : 0x0u);
    const uint32_t w1_base = (v[1] & 0xFFFF0FFFu) | ((mtype & 0x3u) << 14);
    v[3] = (v[3] & 0xC7FFFFFFu) | (d_hi << 27);
    v[1] = w1_base | ((kcache_enable != 0u) ? 0x3000u : 0x0u);
}

inline bool DirectRingEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_DirectRing) != 0u;
}

inline bool DrawBundleEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_DrawBundle) != 0u;
}

enum class DrawBundleKind : uint32_t {
    Indexed   = 0u,
    Auto      = 1u,
    IndexAddr = 2u,
};

struct DrawBundleBookmark {
    uintptr_t begin_ptr = 0u;
    uint32_t* mark_ptr = nullptr;
};

inline DrawBundleBookmark CaptureDrawBundleBookmark(const void* dcb_raw) noexcept {
    if (!dcb_raw || !DrawBundleEnabled()) {
        return {};
    }
    const auto* dcb = static_cast<const uint8_t*>(dcb_raw);
    return DrawBundleBookmark{
        *reinterpret_cast<const uintptr_t*>(dcb + 0x00),
        *reinterpret_cast<uint32_t* const*>(dcb + 0x10),
    };
}

inline bool IsBundleableStatePacket(const uint32_t* p, uint32_t hdr, uint32_t bw) noexcept {
    // Must be an unpredicated Type-3 Op::Nop (0x10) DirectVk packet with <= 255 payload words.
    if ((hdr & 0xC000FF01u) != 0xC0001000u || bw < 2u || (bw - 2u) > 255u ||
        p[1] != kNopPayloadTag) {
        return false;
    }
    const uint32_t op_word = p[2];
    if ((op_word & 0xFF00u) != 0u) {
        return false;
    }
    switch (static_cast<Op>(op_word & 0xFFu)) {
    case Op::SetIndexState:
        return bw == 6u;
    case Op::SetStageUserData:
        // Graphics SH bank only (< 0x200u); CS stage (0x240u) updates cs_state separately.
        return bw >= 3u && (p[3] & 0xFFFFu) < 0x200u;
    case Op::SetContextRegsPacked:
        return bw >= 4u;
    case Op::BindVsShader:
        return bw == 9u;
    case Op::BindPsShader:
        return bw == 14u || bw == 2u;
    case Op::BindEsShader:
        return bw == 6u;
    case Op::BindGsShader:
        return bw == 9u;
    case Op::BindHsShader:
        return bw == 10u;
    case Op::BindLsShader:
        return bw == 6u;
    case Op::SetVgtControl:
    case Op::SetDirectStateIds:
        return bw == 2u;
    default:
        return false;
    }
}

// Coalesces the contiguous suffix of pure DirectVk graphics state packets in `[mark .. cmd_ptr)`
// together with the draw arguments into a single in-place `Op::DrawBundle` packet, shrinking the
// DCB footprint by `2 * sub_count` dwords and eliminating 8-12 separate Stage-A packet dispatches.
inline bool EmitDrawBundleRaw(
    void* dcb_raw,
    const DrawBundleBookmark& mark,
    DrawBundleKind kind,
    const uint32_t draw_words[4]) noexcept
{
    if (!dcb_raw) {
        return false;
    }
    const uint32_t standalone_words = (kind == DrawBundleKind::Auto) ? 6u : 7u;
    if (mark.mark_ptr == nullptr) [[likely]] {
        uint32_t* const pkt = ReserveDcbDwords(dcb_raw, standalone_words);
        if (!pkt) {
            return false;
        }
        const uint32_t body_dw = standalone_words - 1u;
        const Op standalone_op = (kind == DrawBundleKind::Indexed) ? Op::DrawIndexed
                               : (kind == DrawBundleKind::Auto)    ? Op::DrawAuto
                                                                   : Op::DrawIndexAddr;
        pkt[0] = MakeNopHeader(body_dw) | GetDcbPredicationBit(dcb_raw);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(standalone_op);
        std::memcpy(&pkt[3], draw_words, (body_dw - 2u) * sizeof(uint32_t));
        return true;
    }
    auto* dcb = static_cast<uint8_t*>(dcb_raw);
    const uintptr_t cur_begin = *reinterpret_cast<const uintptr_t*>(dcb + 0x00);
    uint32_t* const old_cmd_ptr = *reinterpret_cast<uint32_t* const*>(dcb + 0x10);
    uint32_t* bundle_start = nullptr;
    uint32_t sub_count = 0u;
    if (cur_begin == mark.begin_ptr && mark.mark_ptr < old_cmd_ptr) {
        bundle_start = mark.mark_ptr;
        uint32_t* p = mark.mark_ptr;
        bool walk_ok = true;
        while (p < old_cmd_ptr) {
            const uint32_t hdr = p[0];
            const uint32_t pkt_type = hdr >> 30;
            if (pkt_type == 2u) {
                ++p;
                bundle_start = p;
                sub_count = 0u;
                continue;
            }
            if (pkt_type != 3u) {
                walk_ok = false;
                break;
            }
            const uint32_t bw = ((hdr >> 16) & 0x3FFFu) + 1u;
            uint32_t* const next_p = p + 1u + bw;
            if (next_p > old_cmd_ptr) {
                walk_ok = false;
                break;
            }
            if (IsBundleableStatePacket(p, hdr, bw) && sub_count < 4095u) {
                ++sub_count;
            } else {
                bundle_start = next_p;
                sub_count = 0u;
            }
            p = next_p;
        }
        if (!walk_ok || p != old_cmd_ptr) {
            sub_count = 0u;
        } else if (sub_count > 0u) {
            const ptrdiff_t state_dwords = old_cmd_ptr - bundle_start;
            if (state_dwords <= 0 || static_cast<size_t>(state_dwords) + 7u > 0x3FFFu) {
                sub_count = 0u;
            }
        }
    }

    uint32_t* const reserved_pkt = ReserveDcbDwords(dcb_raw, standalone_words);
    if (!reserved_pkt) {
        return false;
    }

    if (sub_count == 0u || *reinterpret_cast<const uintptr_t*>(dcb + 0x00) != cur_begin ||
        reserved_pkt != old_cmd_ptr) {
        const uint32_t body_dw = standalone_words - 1u;
        const Op standalone_op = (kind == DrawBundleKind::Indexed) ? Op::DrawIndexed
                               : (kind == DrawBundleKind::Auto)    ? Op::DrawAuto
                                                                   : Op::DrawIndexAddr;
        reserved_pkt[0] = MakeNopHeader(body_dw) | GetDcbPredicationBit(dcb_raw);
        reserved_pkt[1] = kNopPayloadTag;
        reserved_pkt[2] = static_cast<uint32_t>(standalone_op);
        std::memcpy(&reserved_pkt[3], draw_words, (body_dw - 2u) * sizeof(uint32_t));
        return true;
    }

    uint32_t* dst = bundle_start + 3u;
    uint32_t* src = bundle_start;
    uint32_t cur_hdr = src[0];
    for (uint32_t i = 0u; i < sub_count; ++i) {
        const uint32_t bw = ((cur_hdr >> 16) & 0x3FFFu) + 1u;
        const uint32_t payload_words = bw - 2u;
        uint32_t* const next_src = src + 1u + bw;
        const uint32_t next_hdr = (i + 1u < sub_count) ? next_src[0] : 0u;
        const uint32_t sub_hdr = (src[2] & 0xFFFF00FFu) | (payload_words << 8);
        if (i == 0u) {
            if (payload_words != 0u) {
                std::memmove(dst + 1u, src + 3u, payload_words * sizeof(uint32_t));
            }
            dst[0] = sub_hdr;
        } else {
            dst[0] = sub_hdr;
            if (payload_words != 0u) {
                std::memmove(dst + 1u, src + 3u, payload_words * sizeof(uint32_t));
            }
        }
        dst += 1u + payload_words;
        src = next_src;
        cur_hdr = next_hdr;
    }

    std::memcpy(dst, draw_words, 4u * sizeof(uint32_t));
    dst += 4u;

    const uint32_t bundle_body_words = static_cast<uint32_t>((dst - bundle_start) - 1);
    bundle_start[0] = MakeNopHeader(bundle_body_words) | GetDcbPredicationBit(dcb_raw);
    bundle_start[1] = kNopPayloadTag;
    bundle_start[2] = static_cast<uint32_t>(Op::DrawBundle) |
                      (static_cast<uint32_t>(kind) << 16) |
                      (sub_count << 20);
    *reinterpret_cast<uint32_t**>(dcb + 0x10) = dst;
    return true;
}

inline bool EmitDrawIndexedBundled(
    void* dcb_raw,
    const DrawBundleBookmark& mark,
    uint32_t index_count,
    uint32_t instance_count,
    uint32_t start_index,
    int32_t base_vertex) noexcept
{
    const uint32_t draw_words[4] = {
        index_count,
        instance_count,
        start_index,
        static_cast<uint32_t>(base_vertex),
    };
    return EmitDrawBundleRaw(dcb_raw, mark, DrawBundleKind::Indexed, draw_words);
}

inline bool EmitDrawAutoBundled(
    void* dcb_raw,
    const DrawBundleBookmark& mark,
    uint32_t vertex_count,
    uint32_t instance_count,
    int32_t start_vertex) noexcept
{
    const uint32_t draw_words[4] = {
        vertex_count,
        instance_count,
        static_cast<uint32_t>(start_vertex),
        0u,
    };
    return EmitDrawBundleRaw(dcb_raw, mark, DrawBundleKind::Auto, draw_words);
}

inline bool EmitDrawIndexAddrBundled(
    void* dcb_raw,
    const DrawBundleBookmark& mark,
    uint64_t ib_va,
    uint32_t index_count,
    uint32_t prim_type,
    uint32_t index_size) noexcept
{
    const uint32_t flags = (prim_type & 0x3Fu) | 0x100u | 0x200u | ((index_size & 0xFFu) << 16);
    const uint32_t draw_words[4] = {
        static_cast<uint32_t>(ib_va),
        static_cast<uint32_t>(ib_va >> 32),
        index_count,
        flags,
    };
    return EmitDrawBundleRaw(dcb_raw, mark, DrawBundleKind::IndexAddr, draw_words);
}

// 1-to-1 C++20 replacement for 0x1076030 (DrawCommandBuffer::setActiveShaderStages)
inline void EmitSetActiveShaderStages(void* dcb_raw, uint32_t stages) noexcept {
    if (stages != 0x00u && stages != 0x45u && stages != 0xADu &&
        stages != 0xB0u && stages != 0x200u) {
        return;
    }
    if (DirectRingEnabled()) {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 5u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(4u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetContextRegsPacked) | (1u << 16);
        pkt[3] = 0x02D5u | (1u << 16); // VGT_SHADER_STAGES_EN, count=1
        pkt[4] = stages;
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
    if (!pkt) {
        return;
    }
    pkt[0] = 0xC0016900u;
    pkt[1] = 0x000002D5u; // VGT_SHADER_STAGES_EN
    pkt[2] = stages;
}

// Fused 1-to-1 C++20 replacement for 0x10873a0 (generatePsShaderUsageTable) + 0x1075000 (setPsShaderUsage).
// Must be 100% stateless/thread-safe because GXWorker:1..5 and GXRenderThread invoke this concurrently!
inline void GenerateAndEmitPsShaderUsage(
    void* dcb_raw,
    const void* vs_exports_raw,
    uint32_t num_vs_exports,
    const void* ps_inputs_raw,
    uint32_t num_ps_inputs) noexcept
{
    if (!dcb_raw || num_ps_inputs == 0u) {
        return;
    }
    const bool direct_ring = DirectRingEnabled();
    if (direct_ring && num_ps_inputs <= 32u && bb_direct_vk_lookup_ps_usage_id) [[likely]] {
        const uint32_t usage_id = bb_direct_vk_lookup_ps_usage_id(
            vs_exports_raw, num_vs_exports, ps_inputs_raw, num_ps_inputs) & 0x3FFu;
        if (usage_id != 0u) [[likely]] {
            uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
            if (!pkt) {
                return;
            }
            pkt[0] = MakeNopHeader(2u);
            pkt[1] = kNopPayloadTag;
            pkt[2] = static_cast<uint32_t>(Op::SetDirectStateIds) |
                     (3u << 16) |
                     (usage_id << 20);
            return;
        }
    }
    const uint32_t hdr_dwords = direct_ring ? 4u : 2u;
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, hdr_dwords + num_ps_inputs);
    if (!pkt) {
        return;
    }
    if (direct_ring) {
        pkt[0] = MakeNopHeader(3u + num_ps_inputs);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetContextRegsPacked) | (1u << 16);
        pkt[3] = 0x0191u | (num_ps_inputs << 16); // SPI_PS_INPUT_CNTL_0..31
    } else {
        pkt[0] = 0xC0006900u | (num_ps_inputs << 16);
        pkt[1] = 0x00000191u; // SPI_PS_INPUT_CNTL_0..31
    }

    if (num_ps_inputs <= 32u) {
        uint32_t* dst = &pkt[hdr_dwords];
        const auto* vs_exp = static_cast<const uint8_t*>(vs_exports_raw);
        const auto* ps_in_u16 = static_cast<const uint16_t*>(ps_inputs_raw);
        const auto* ps_in_u8 = static_cast<const uint8_t*>(ps_inputs_raw);
        for (uint32_t i = 0u; i < num_ps_inputs; ++i) {
            uint32_t match_val = 0x20u;
            const uint8_t target_sem = ps_in_u8[i * 2u];
            for (uint32_t k = 0u; k < num_vs_exports; ++k) {
                if (vs_exp[k * 2u] == target_sem) {
                    match_val = vs_exp[k * 2u + 1u];
                    break;
                }
            }
            const uint32_t ps_w = ps_in_u16[i];
            const uint32_t lo6 = (((ps_w >> 7) & 0x1E0u) | match_val) & 0x3Fu;
            const uint32_t mid2 = lo6 | (((ps_w >> 8) & 0x3u) << 8);
            const uint32_t bit10 = (((ps_w >> 12) | (ps_w >> 10)) & 0x1u) << 10;
            dst[i] = mid2 | bit10;
        }
    }
}

// ============================================================================
// V2.3: Coalesced Context Register Batch & Single-Packet RTV/DSV Binders
// ============================================================================

inline uint32_t FloatBits(float f) noexcept {
    uint32_t u = 0u;
    std::memcpy(&u, &f, sizeof(uint32_t));
    return u;
}

// 1-to-1 C++20 replacement for 0x10868c0 (bextr $0x30c, 0x14(%rdi))
inline uint32_t GnmRt_GetWidthHeightSampleCode(const void* gnm_rt) noexcept {
    return (static_cast<const uint32_t*>(gnm_rt)[5] >> 12) & 0x7u;
}

// 1-to-1 C++20 replacement for 0x10726c0 (bextr $0x202, (%rdi))
inline uint32_t GnmDt_GetNumSamplesLog2(const void* gnm_dt) noexcept {
    return (static_cast<const uint32_t*>(gnm_dt)[0] >> 2) & 0x3u;
}

// Coalesces arbitrary (including non-contiguous and automatically merged contiguous)
// Context-bank register writes into a single Op::SetContextRegsPacked Direct Vulkan packet.
struct ContextRegBatch {
    static constexpr uint32_t kMaxPayloadWords = 128u;
    static constexpr uint32_t kFlagFromDirectState = 0x80000000u;
    uint32_t payload[kMaxPayloadWords];
    uint32_t num_words = 0u;
    uint32_t num_spans = 0u;
    uint32_t last_span_hdr_idx = 0u;
    uint32_t last_end_reg = 0xFFFFFFFFu;
    bool from_direct_state = false;
    explicit ContextRegBatch(bool from_direct_state_ = false) noexcept
        : num_words(0u),
          num_spans(0u),
          last_span_hdr_idx(0u),
          last_end_reg(0xFFFFFFFFu),
          from_direct_state(from_direct_state_) {}

    inline void Flush(void* dcb_raw) noexcept {
        if (num_spans == 0u || !dcb_raw) {
            num_words = 0u;
            num_spans = 0u;
            last_end_reg = 0xFFFFFFFFu;
            return;
        }
        const uint32_t body_dwords = 2u + num_words;
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 1u + body_dwords);
        if (pkt) {
            pkt[0] = MakeNopHeader(body_dwords);
            pkt[1] = kNopPayloadTag;
            pkt[2] = static_cast<uint32_t>(Op::SetContextRegsPacked) |
                     ((num_spans & 0x7FFFu) << 16) |
                     (from_direct_state ? kFlagFromDirectState : 0u);
            std::memcpy(pkt + 3u, payload, num_words * sizeof(uint32_t));
        }
        num_words = 0u;
        num_spans = 0u;
        last_end_reg = 0xFFFFFFFFu;
    }

    inline void Write1(void* dcb_raw, uint32_t ctx_reg, uint32_t v0) noexcept {
        if (ctx_reg == last_end_reg && num_words + 1u <= kMaxPayloadWords) {
            payload[last_span_hdr_idx] += (1u << 16);
            payload[num_words++] = v0;
            ++last_end_reg;
            return;
        }
        if (num_words + 2u > kMaxPayloadWords) {
            Flush(dcb_raw);
        }
        last_span_hdr_idx = num_words;
        payload[num_words++] = (ctx_reg & 0xFFFFu) | (1u << 16);
        payload[num_words++] = v0;
        last_end_reg = ctx_reg + 1u;
        ++num_spans;
    }

    inline void WriteN(void* dcb_raw, uint32_t ctx_reg, const uint32_t* vals, uint32_t count) noexcept {
        if (count == 0u) {
            return;
        }
        if (ctx_reg == last_end_reg && num_words + count <= kMaxPayloadWords) {
            payload[last_span_hdr_idx] += (count << 16);
            std::memcpy(&payload[num_words], vals, count * sizeof(uint32_t));
            num_words += count;
            last_end_reg += count;
            return;
        }
        if (num_words + 1u + count > kMaxPayloadWords) {
            Flush(dcb_raw);
        }
        last_span_hdr_idx = num_words;
        payload[num_words++] = (ctx_reg & 0xFFFFu) | (count << 16);
        std::memcpy(&payload[num_words], vals, count * sizeof(uint32_t));
        num_words += count;
        last_end_reg = ctx_reg + count;
        ++num_spans;
    }

    // --- Rasterizer & Viewport / Scissor State (0x1076b30 .. 0x10766d0) ---
    inline void SetPrimitiveSetup(void* dcb_raw, uint32_t prim_setup) noexcept {
        Write1(dcb_raw, 0x204u, prim_setup & 0x0F7FE03Fu);
    }

    inline void SetClipControl(void* dcb_raw, uint32_t clip_ctrl) noexcept {
        Write1(dcb_raw, 0x205u, clip_ctrl & 0x00393FFFu);
    }

    inline void SetPolygonOffsetFrontBack(void* dcb_raw, float scaled_bias, float slope_bias) noexcept {
        const uint32_t sb = FloatBits(scaled_bias);
        const uint32_t sl = FloatBits(slope_bias);
        const uint32_t vals[4] = {sb, sl, sb, sl};
        WriteN(dcb_raw, 0x2E0u, vals, 4u);
    }

    inline void SetPolygonOffsetClamp(void* dcb_raw, float clamp_val) noexcept {
        Write1(dcb_raw, 0x2DFu, FloatBits(clamp_val));
    }

    inline void SetPolygonOffsetZFormat(void* dcb_raw, uint32_t z_fmt) noexcept {
        static constexpr uint32_t kZFmtTable[4] = {0x0u, 0xF0u, 0xE8u, 0x1E9u};
        Write1(dcb_raw, 0x2DEu, (z_fmt <= 3u) ? kZFmtTable[z_fmt] : 0u);
    }

    inline void SetAaScissorEnable(void* dcb_raw, uint32_t msaa_en, uint32_t scissor_en) noexcept {
        Write1(dcb_raw, 0x292u, (msaa_en & 1u) | ((scissor_en << 1) & 2u));
    }

    inline void SetViewport(
        void* dcb_raw,
        uint32_t vp_id,
        float dmin,
        float dmax,
        const float* scale,
        const float* offset) noexcept
    {
        const uint32_t zrange[2] = {FloatBits(dmin), FloatBits(dmax)};
        const uint32_t xform[6] = {
            FloatBits(scale[0]), FloatBits(offset[0]),
            FloatBits(scale[1]), FloatBits(offset[1]),
            FloatBits(scale[2]), FloatBits(offset[2]),
        };
        WriteN(dcb_raw, 0x0B4u + vp_id * 2u, zrange, 2u);
        WriteN(dcb_raw, 0x10Fu + vp_id * 6u, xform, 6u);
    }

    inline void SetViewportTransform(void* dcb_raw, uint32_t vp_ctrl) noexcept {
        Write1(dcb_raw, 0x206u, vp_ctrl & 0x00000F3Fu);
    }

    inline void SetGenericScissor(void* dcb_raw, int32_t left, int32_t top, int32_t right, int32_t bottom) noexcept {
        const uint32_t vals[2] = {
            static_cast<uint32_t>(static_cast<uint16_t>(left)) | (static_cast<uint32_t>(top) << 16),
            static_cast<uint32_t>(static_cast<uint16_t>(right)) | (static_cast<uint32_t>(bottom) << 16),
        };
        WriteN(dcb_raw, 0x00Cu, vals, 2u);
    }

    inline void SetHardwareScreenOffset(void* dcb_raw, int32_t off_x, int32_t off_y) noexcept {
        Write1(
            dcb_raw,
            0x08Du,
            (static_cast<uint32_t>(off_x) & 0x1FCu) |
            ((static_cast<uint32_t>(off_y) << 16) & 0x01FC0000u));
    }

    inline void SetGuardBands(void* dcb_raw, float clip_x, float clip_y, float disc_x, float disc_y) noexcept {
        // 0x2FA = VERT_CLIP_ADJ (clip_y), 0x2FB = VERT_DISCARD_ADJ (disc_y),
        // 0x2FC = HORZ_CLIP_ADJ (clip_x), 0x2FD = HORZ_DISCARD_ADJ (disc_x)
        const uint32_t vals[4] = {
            FloatBits(clip_y),
            FloatBits(disc_y),
            FloatBits(clip_x),
            FloatBits(disc_x),
        };
        WriteN(dcb_raw, 0x2FAu, vals, 4u);
    }

    inline void SetViewportScissor(
        void* dcb_raw,
        uint32_t vp_id,
        int32_t left,
        int32_t top,
        int32_t right,
        int32_t bottom,
        uint32_t win_off_enable) noexcept
    {
        const uint32_t win_off_dis_bit = (win_off_enable == 0u) ? 0x80000000u : 0u;
        const uint32_t vals[2] = {
            (static_cast<uint32_t>(left) & 0x7FFFu) |
                ((static_cast<uint32_t>(top) << 16) & 0x7FFF0000u) |
                win_off_dis_bit,
            (static_cast<uint32_t>(right) & 0x7FFFu) |
                ((static_cast<uint32_t>(bottom) << 16) & 0x7FFF0000u),
        };
        WriteN(dcb_raw, 0x094u + vp_id * 2u, vals, 2u);
    }

    // --- Blend, Depth-Stencil & Clear State (0x1072fd0 .. 0x1076ab0) ---
    inline void SetAlphaToMaskControl(void* dcb_raw, uint32_t a2c_enable) noexcept {
        Write1(dcb_raw, 0x2DCu, 0xAA00u | (a2c_enable & 1u));
    }

    inline void SetRenderTargetMask(void* dcb_raw, uint32_t rt_mask) noexcept {
        Write1(dcb_raw, 0x08Eu, rt_mask);
    }

    inline void SetBlendControl(void* dcb_raw, uint32_t slot, uint32_t bc) noexcept {
        Write1(dcb_raw, 0x1E0u + slot, bc & 0xFFFF1FFFu);
    }

    inline void SetBlendColor(void* dcb_raw, float r, float g, float b, float a) noexcept {
        const uint32_t vals[4] = {FloatBits(r), FloatBits(g), FloatBits(b), FloatBits(a)};
        WriteN(dcb_raw, 0x105u, vals, 4u);
    }

    inline void SetDepthControl(void* dcb_raw, uint32_t depth_ctrl) noexcept {
        Write1(dcb_raw, 0x200u, depth_ctrl & 0xC07007FFu);
    }

    inline void SetStencil(void* dcb_raw, uint32_t stencil_ctrl) noexcept {
        Write1(dcb_raw, 0x10Bu, stencil_ctrl & 0x00FFFFFFu);
    }

    inline void SetStencilSeparate(void* dcb_raw, uint32_t combined_stencil) noexcept {
        const uint32_t vals[2] = {combined_stencil, combined_stencil};
        WriteN(dcb_raw, 0x10Cu, vals, 2u);
    }

    inline void SetDepthBoundsRangeBits(void* dcb_raw, uint32_t zmin_bits, uint32_t zmax_bits) noexcept {
        const uint32_t vals[2] = {zmin_bits, zmax_bits};
        WriteN(dcb_raw, 0x008u, vals, 2u);
    }

    inline void SetDepthClearValue(void* dcb_raw, float depth_clear) noexcept {
        Write1(dcb_raw, 0x00Bu, FloatBits(depth_clear));
    }

    inline void SetStencilClearValue(void* dcb_raw, uint32_t stencil_clear) noexcept {
        Write1(dcb_raw, 0x00Au, stencil_clear & 0xFFu);
    }

    inline void SetCmaskClearColor(void* dcb_raw, uint32_t slot, const uint32_t* clear_dwords) noexcept {
        WriteN(dcb_raw, 0x323u + slot * 0x0Fu, clear_dwords, 2u);
    }

    inline void SetScanModeControl(void* dcb_raw, uint32_t log2_samples, uint32_t wh_packed) noexcept {
        const uint32_t scan_mode =
            (log2_samples & 0x7u) | ((wh_packed & 0x7u) << 12) | (1u << 20);
        Write1(dcb_raw, 0x201u, scan_mode & 0x0F3F7777u);
    }

    inline void SetDbRenderOverrideControl(void* dcb_raw, uint32_t mode, uint32_t rop3) noexcept {
        const uint32_t val =
            0x11000100u | ((mode << 1) & 0x2u) | ((rop3 << 4) & 0x70u);
        Write1(dcb_raw, 0x001u, val);
    }

    // 1-to-1 C++20 replacement for 0x1096bd0 (Gnmx::setupScreenAaSampleLocations)
    inline void SetAaSampleLocations(void* dcb_raw, uint32_t sample_code) noexcept {
        uint32_t locs[16] = {};
        uint64_t prio = 0ULL;
        uint32_t max_dist = 0u;
        switch (sample_code) {
            case 1u:
                for (int i = 0; i < 4; ++i) locs[i * 4] = 0x0000C44Cu;
                prio = 0x10ULL;
                max_dist = 4u;
                break;
            case 2u:
                for (int i = 0; i < 4; ++i) locs[i * 4] = 0x22EEA66Au;
                prio = 0x1032ULL;
                max_dist = 6u;
                break;
            case 3u:
                for (int i = 0; i < 4; ++i) {
                    locs[i * 4 + 0] = 0x5BB137D9u;
                    locs[i * 4 + 1] = 0x1FF5739Du;
                }
                prio = 0x54106327ULL;
                max_dist = 7u;
                break;
            case 4u:
                for (int i = 0; i < 4; ++i) {
                    locs[i * 4 + 0] = 0x5BB137D9u;
                    locs[i * 4 + 1] = 0x1FF5739Du;
                    locs[i * 4 + 2] = 0x6E8224A8u;
                    locs[i * 4 + 3] = 0x0AC640ECu;
                }
                prio = 0xA85410FEB632DC97ULL;
                max_dist = 8u;
                break;
            default:
                break;
        }
        const uint32_t prio_words[2] = {
            static_cast<uint32_t>(prio),
            static_cast<uint32_t>(prio >> 32),
        };
        const uint32_t aa_cfg =
            (sample_code & 0x7u) |
            ((sample_code & 0x7u) << 20) |
            ((max_dist & 0xFu) << 13);
        WriteN(dcb_raw, 0x2FEu, locs, 16u);
        WriteN(dcb_raw, 0x2F5u, prio_words, 2u);
        Write1(dcb_raw, 0x2F8u, aa_cfg);
    }

    // 1-to-1 C++20 replacement for 0x1096f60 (Gnmx::setupScreenViewport)
    inline void SetupScreenViewport(
        void* dcb_raw,
        uint32_t left,
        uint32_t top,
        uint32_t right,
        uint32_t bottom,
        float z_scale,
        float z_offset) noexcept
    {
        const float w = static_cast<float>(static_cast<int32_t>(right - left));
        const float h = static_cast<float>(static_cast<int32_t>(bottom - top));
        const float scale[3] = {w * 0.5f, h * -0.5f, z_scale};
        const float offset[3] = {
            static_cast<float>(left) + scale[0],
            static_cast<float>(top) + h * 0.5f,
            z_offset,
        };
        SetViewport(dcb_raw, 0u, 0.0f, 1.0f, scale, offset);
        SetViewportTransform(dcb_raw, 0x3Fu);
        SetGenericScissor(
            dcb_raw,
            static_cast<int32_t>(left),
            static_cast<int32_t>(top),
            static_cast<int32_t>(right),
            static_cast<int32_t>(bottom));
        int32_t off_x = static_cast<int32_t>(__builtin_floorf(offset[0] * 0.0625f + 0.5f));
        int32_t off_y = static_cast<int32_t>(__builtin_floorf(offset[1] * 0.0625f + 0.5f));
        if (off_x >= 0x200) off_x = 0x1FF;
        if (off_y >= 0x200) off_y = 0x1FF;
        SetHardwareScreenOffset(dcb_raw, off_x, off_y);
        const float abs_sx = __builtin_fabsf(scale[0]);
        const float abs_sy = __builtin_fabsf(scale[1]);
        const float hw_x = static_cast<float>(off_x << 4);
        const float hw_y = static_cast<float>(off_y << 4);
        const float cx0 = offset[0] - abs_sx - hw_x + 16384.0f;
        const float cx1 = 16384.0f - abs_sx - offset[0] + hw_x;
        const float cy0 = offset[1] - abs_sy - hw_y + 16384.0f;
        const float cy1 = 16384.0f - abs_sy - offset[1] + hw_y;
        const float clip_x = ((cx1 < cx0) ? cx1 : cx0) / abs_sx;
        const float clip_y = ((cy1 < cy0) ? cy1 : cy0) / abs_sy;
        SetGuardBands(dcb_raw, clip_x, clip_y, 1.0f, 1.0f);
    }
};

// 1-to-1 single-packet replacement for 0x10738b0 (DrawCommandBuffer::setRenderTarget)
// V3.1: embeds 12-bit pre-registered DirectTarget UID in bits [31:20] (valid in bit 19, slot in [18:16]).
inline void EmitSetRenderTarget(void* dcb_raw, uint32_t slot, const void* rtv_raw) noexcept {
    if (!dcb_raw) {
        return;
    }
    const auto* rtv = static_cast<const uint32_t*>(rtv_raw);
    const bool valid = (rtv != nullptr) && (rtv[0] != 0u);
    if (valid) {
        // body_dwords = 14: [0]=tag, [1]=op|slot|valid|uid12, [2..12]=cb_regs[0..10], [13]=cb_extent(rtv[6])
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 15u);
        if (!pkt) {
            return;
        }
        const uint32_t uid = LookupDirectColorTargetUid(rtv);
        pkt[0] = MakeNopHeader(14u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetRenderTarget) |
                 ((slot & 0x7u) << 16) |
                 (1u << 19) |
                 ((uid & 0xFFFu) << 20);
        std::memcpy(pkt + 3u, rtv, 11u * sizeof(uint32_t));
        pkt[14] = rtv[6];
    } else {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(2u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetRenderTarget) | ((slot & 0x7u) << 16);
    }
}

// 1-to-1 single-packet replacement for 0x10739b0 (DrawCommandBuffer::setDepthRenderTarget, 6 PM4 packets -> 1 packet)
// V3.1: embeds 12-bit pre-registered DirectTarget UID in bits [31:20] (valid in bit 16).
inline void EmitSetDepthRenderTarget(void* dcb_raw, const void* dt_raw) noexcept {
    if (!dcb_raw) {
        return;
    }
    const auto* dt = static_cast<const uint32_t*>(dt_raw);
    const bool valid = (dt != nullptr) && (dt[2] != 0u || dt[3] != 0u);
    if (valid) {
        // body_dwords = 15: [0]=tag, [1]=op|valid|uid12, [2..14]=dt[0..12] (db_regs[8], view, htile_base, htile_surf, ovr2, db_extent)
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 16u);
        if (!pkt) {
            return;
        }
        const uint32_t uid = LookupDirectDepthTargetUid(dt);
        pkt[0] = MakeNopHeader(15u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetDepthRenderTarget) |
                 (1u << 16) |
                 ((uid & 0xFFFu) << 20);
        std::memcpy(pkt + 3u, dt, 13u * sizeof(uint32_t));
    } else {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(2u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetDepthRenderTarget);
    }
}

inline bool DirectShaderBindEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_DirectShaderBind) != 0u;
}

// 1-to-1 single-packet replacement for 0x1075480 (GfxContext::setVsShader, 6 PM4 packets / 29 dw -> 1 packet / 10 dw)
inline void EmitBindVsShader(void* dcb_raw, const void* vs_regs_raw, uint32_t modifier) noexcept {
    if (!dcb_raw || !vs_regs_raw) {
        return;
    }
    const auto* vs = static_cast<const uint32_t*>(vs_regs_raw);
    if ((modifier & 0xFCFFFC3Fu) != 0u || vs[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 10u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(9u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindVsShader);
    pkt[3] = vs[0]; // SPI_SHADER_PGM_LO_VS (Sh+0x48)
    pkt[4] = vs[1]; // SPI_SHADER_PGM_HI_VS (Sh+0x49)
    pkt[5] = (modifier == 0u) ? vs[2] : ((vs[2] & 0xFCFFFC3Fu) | modifier); // RSRC1_VS (Sh+0x4A)
    pkt[6] = vs[3]; // SPI_SHADER_PGM_RSRC2_VS (Sh+0x4B)
    pkt[7] = vs[4]; // SPI_VS_OUT_CONFIG (Ctx+0x1B1)
    pkt[8] = vs[5]; // SPI_SHADER_POS_FORMAT (Ctx+0x1C3)
    pkt[9] = vs[6]; // PA_CL_VS_OUT_CNTL (Ctx+0x207)
}

// 1-to-1 single-packet replacement for 0x10753c0 (GfxContext::setPsShader, 9 PM4 packets / 40 dw -> 1 packet / 15 or 3 dw)
inline void EmitBindPsShader(void* dcb_raw, const void* ps_regs_raw, bool sdk350 = false) noexcept {
    if (!dcb_raw) {
        return;
    }
    if (!ps_regs_raw) {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(2u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::BindPsShader) | (sdk350 ? (1u << 17) : 0u);
        return;
    }
    const auto* ps = static_cast<const uint32_t*>(ps_regs_raw);
    if (ps[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 15u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(14u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindPsShader) | (1u << 16);
    std::memcpy(pkt + 3u, ps, 12u * sizeof(uint32_t));
}

// 1-to-1 single-packet replacement for 0x1075840 (GfxContext::setCsShader, 23 dw -> 10 dw)
inline void EmitBindCsShader(void* dcb_raw, const void* cs_regs_raw, uint32_t modifier = 0u) noexcept {
    if (!dcb_raw || !cs_regs_raw) {
        return;
    }
    const auto* cs = static_cast<const uint32_t*>(cs_regs_raw);
    if ((modifier & 0xFFFFFC3Fu) != 0u || cs[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 10u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(9u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindCsShader);
    pkt[3] = cs[0];
    pkt[4] = 0u;
    pkt[5] = (modifier == 0u) ? cs[2] : ((cs[2] & 0xFFFFFC3Fu) | modifier);
    pkt[6] = cs[3];
    pkt[7] = cs[4];
    pkt[8] = cs[5];
    pkt[9] = cs[6];
}

// 1-to-1 single-packet replacement for 0x1075560 (GfxContext::setEsShader, 20 dw -> 7 dw)
inline void EmitBindEsShader(void* dcb_raw, const void* es_regs_raw, uint32_t modifier = 0u) noexcept {
    if (!dcb_raw || !es_regs_raw) {
        return;
    }
    const auto* es = static_cast<const uint32_t*>(es_regs_raw);
    if ((modifier & 0xFCFFFC3Fu) != 0u || es[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 7u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(6u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindEsShader);
    pkt[3] = es[0];
    pkt[4] = 0u;
    pkt[5] = (modifier == 0u) ? es[2] : ((es[2] & 0xFCFFFC3Fu) | modifier);
    pkt[6] = es[3];
}

// 1-to-1 single-packet replacement for 0x10759d0 (GfxContext::setGsShader, 29 dw -> 10 dw)
inline void EmitBindGsShader(void* dcb_raw, const void* gs_regs_raw) noexcept {
    if (!dcb_raw || !gs_regs_raw) {
        return;
    }
    const auto* gs = static_cast<const uint32_t*>(gs_regs_raw);
    if (gs[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 10u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(9u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindGsShader);
    pkt[3] = gs[0];
    pkt[4] = 0u;
    pkt[5] = gs[2];
    pkt[6] = gs[3];
    pkt[7] = gs[4];
    pkt[8] = gs[5];
    pkt[9] = gs[6];
}

// 1-to-1 single-packet replacement for 0x10755d0 (GfxContext::setHsShader, 30 dw -> 11 dw)
inline void EmitBindHsShader(void* dcb_raw, const void* hs_regs_raw, const void* tess_regs_raw) noexcept {
    if (!dcb_raw || !hs_regs_raw || !tess_regs_raw) {
        return;
    }
    const auto* hs = static_cast<const uint32_t*>(hs_regs_raw);
    const auto* ts = static_cast<const uint32_t*>(tess_regs_raw);
    if (hs[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 11u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(10u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindHsShader);
    pkt[3] = hs[0];
    pkt[4] = 0u;
    pkt[5] = hs[2];
    pkt[6] = hs[3];
    pkt[7] = hs[4];
    pkt[8] = hs[5];
    pkt[9] = hs[6];
    pkt[10] = ts[0];
}

// 1-to-1 single-packet replacement for 0x10757d0 (GfxContext::setLsShader, 23 dw -> 7 dw)
inline void EmitBindLsShader(void* dcb_raw, const void* ls_regs_raw, uint32_t modifier = 0u) noexcept {
    if (!dcb_raw || !ls_regs_raw) {
        return;
    }
    const auto* ls = static_cast<const uint32_t*>(ls_regs_raw);
    const uint32_t allowed = (modifier & 0xFFFFFC3Fu) == 0u ? 0xFFFFFC3Fu : 0xFCFFFC3Fu;
    if ((modifier & allowed) != 0u || ls[1] != 0u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 7u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(6u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::BindLsShader);
    pkt[3] = ls[0];
    pkt[4] = 0u;
    pkt[5] = (modifier == 0u) ? ls[2] : ((ls[2] & allowed) | modifier);
    pkt[6] = ls[3];
}

// 1-to-1 single-packet replacement for 0x26bb6c0 -> 0x1072870 (DrawCommandBuffer::initializeDefaultHardwareState, 256 dw -> 3 dw)
inline void EmitInitDefaultHardwareState(void* dcb_raw, uint32_t gen = 3u) noexcept {
    if (!dcb_raw) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(2u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::InitDefaultHardwareState) | ((gen & 0xFFu) << 16);
}

// 1-to-1 single-packet replacement for 0x1075960 (DrawCommandBuffer::setVgtControl, 9 dw -> 3 dw)
inline void EmitSetVgtControl(void* dcb_raw, uint32_t prim_group_size_minus_one, uint32_t partial_vs_wave_mode) noexcept {
    if (!dcb_raw || prim_group_size_minus_one >= 0x100u || partial_vs_wave_mode >= 2u) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(2u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::SetVgtControl) |
             ((prim_group_size_minus_one & 0xFFu) << 16) |
             ((partial_vs_wave_mode & 0x1u) << 24);
}

// Stage 3B: 3-dword DirectVk packet carrying dense 10-bit DirectStates IDs
// (`kind`: 0=Raster, 1=Blend, 2=DepthStencil; `state_id`: 0..1023, 0 clears).
inline void EmitSetDirectStateId(void* dcb_raw, uint32_t kind, uint32_t state_id) noexcept {
    if (!dcb_raw) {
        return;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 3u);
    if (!pkt) {
        return;
    }
    pkt[0] = MakeNopHeader(2u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::SetDirectStateIds) |
             ((kind & 0xFu) << 16) |
             ((state_id & 0x3FFu) << 20);
}

// 1-to-1 single-packet replacement for 0x10756b0 (DrawCommandBuffer::setGsOnChipControl)
inline void EmitSetGsOnChipControl(void* dcb_raw, uint64_t gs_onchip_qword, uint32_t gs_prims) noexcept {
    if (!dcb_raw) {
        return;
    }
    const uint32_t lo = static_cast<uint32_t>(gs_onchip_qword);
    const uint32_t vgt_gs_mode = (lo & 0xFFFFFFCFu) | ((gs_prims << 4) & 0x30u);
    if (lo != 0u) {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 5u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(4u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetContextRegsPacked) | (1u << 16);
        pkt[3] = 0x0290u | (1u << 16); // VGT_GS_MODE
        pkt[4] = vgt_gs_mode;
    } else {
        uint32_t* pkt = ReserveDcbDwords(dcb_raw, 7u);
        if (!pkt) {
            return;
        }
        pkt[0] = MakeNopHeader(6u);
        pkt[1] = kNopPayloadTag;
        pkt[2] = static_cast<uint32_t>(Op::SetContextRegsPacked) | (2u << 16);
        pkt[3] = 0x0290u | (1u << 16); // VGT_GS_MODE
        pkt[4] = vgt_gs_mode;
        pkt[5] = 0x02E5u | (1u << 16); // VGT_GS_ONCHIP_CNTL
        pkt[6] = 0u;
    }
}

// 1-to-1 coalesced replacement for 0x1075a90 (setEsGsRing) + 0x1075af0 (setGsVsRing)
inline void EmitSetEsGsAndGsVsRings(
    void* dcb_raw,
    uint32_t es_stride,
    const void* gs_ring_info_raw,
    uint32_t gs_ring_mask) noexcept
{
    if (!dcb_raw || !gs_ring_info_raw) {
        return;
    }
    const auto* info = static_cast<const uint32_t*>(gs_ring_info_raw);
    ContextRegBatch batch{};
    batch.Write1(dcb_raw, 0x02ABu, es_stride & 0x7FFFu); // VGT_ESGS_RING_ITEMSIZE
    const uint32_t item_sizes[4] = {
        static_cast<uint32_t>(info[0]) & 0x3FFu,
        static_cast<uint32_t>(info[1]) & 0x3FFu,
        static_cast<uint32_t>(info[2]) & 0x3FFu,
        static_cast<uint32_t>(info[3]) & 0x3FFu,
    };
    batch.WriteN(dcb_raw, 0x02D7u, item_sizes, 4u); // VGT_GSVS_RING_ITEMSIZE_0..3
    const uint32_t s0 = info[0];
    const uint32_t s1 = s0 + info[1];
    const uint32_t s2 = s1 + info[2];
    const uint32_t s3 = s2 + info[3];
    const uint32_t offsets[3] = {
        (s0 * gs_ring_mask) & 0x7FFFu,
        (s1 * gs_ring_mask) & 0x7FFFu,
        (s2 * gs_ring_mask) & 0x7FFFu,
    };
    batch.WriteN(dcb_raw, 0x0298u, offsets, 3u); // VGT_GSVS_RING_OFFSET_1..3
    batch.Write1(dcb_raw, 0x02CEu, gs_ring_mask & 0x7FFu); // VGT_GS_MAX_VERT_OUT
    batch.Write1(dcb_raw, 0x02ACu, (s3 * gs_ring_mask) & 0x7FFFu); // VGT_GSVS_RING_ITEMSIZE
    batch.Flush(dcb_raw);
}

// ============================================================================
// V2.4: Native DrawCommandBuffer::init (0x1071270) & Coalesced EOP Label Batch
// ============================================================================

inline bool DefaultDcbOutOfSpaceCallback(void* /*dcb*/, uint32_t /*dwords*/, void* /*ud*/) noexcept {
    return false;
}

// 1-to-1 instruction-accurate C++20 replacement for 0x1071270 (sce::Gnm::DrawCommandBuffer::init)
inline void InitDrawCommandBuffer(void* dcb_raw, void* buf, uint32_t byte_size,
                                  void* callback, void* user_data) noexcept {
    if (!dcb_raw) {
        return;
    }
    auto* dcb = static_cast<uint8_t*>(dcb_raw);
    const uint32_t dwords = byte_size >> 2;
    *reinterpret_cast<void**>(dcb + 0x10) = buf;
    *reinterpret_cast<void**>(dcb + 0x00) = buf;
    *reinterpret_cast<uint32_t*>(dcb + 0x38) = dwords;
    *reinterpret_cast<void**>(dcb + 0x08) =
        static_cast<uint8_t*>(buf) + (static_cast<size_t>(dwords) << 2);
    if (callback != nullptr) {
        *reinterpret_cast<void**>(dcb + 0x18) = callback;
        *reinterpret_cast<void**>(dcb + 0x20) = user_data;
    } else {
        *reinterpret_cast<bool (**)(void*, uint32_t, void*)>(dcb + 0x18) =
            &DefaultDcbOutOfSpaceCallback;
        *reinterpret_cast<void**>(dcb + 0x20) = nullptr;
    }
}

// Coalesces up to 32 End-of-Pipe 64-bit zero status writes (CGQueryLabelPoolGnm_WriteReleaseLabel,
// 0x26d3c80 -> 0x26bb6d0 -> 0x10778f0) into a single DirectVk::Op::ReleaseLabelsBatch packet.
struct ReleaseLabelBatch {
    static constexpr uint32_t kMaxLabels = 32u;
    void* dcb = nullptr;
    uint32_t count = 0u;
    uint64_t addrs[kMaxLabels]{};

    explicit ReleaseLabelBatch(void* dcb_raw) noexcept : dcb(dcb_raw) {}

    inline void Flush() noexcept {
        if (count == 0u || !dcb) {
            count = 0u;
            return;
        }
        // Packet layout: [0]=NOP header (body = 2 + 2*batch), [1]=kNopPayloadTag,
        // [2]=Op::ReleaseLabelsBatch | (batch << 16), [3..2+2*batch]=uint64_t addresses[batch]
        // Split down to 1 label (5 dwords) if needed so nearly-full DCB chunks never drop
        // EoP label releases and permanently leak DCB/CCB ring slots.
        uint32_t offset = 0u;
        while (offset < count) {
            uint32_t batch = count - offset;
            uint32_t body_dwords = 2u + batch * 2u;
            uint32_t* pkt = ReserveDcbDwords(dcb, 1u + body_dwords);
            while (!pkt && batch > 1u) {
                batch >>= 1;
                body_dwords = 2u + batch * 2u;
                pkt = ReserveDcbDwords(dcb, 1u + body_dwords);
            }
            if (!pkt) {
                break;
            }
            pkt[0] = MakeNopHeader(body_dwords);
            pkt[1] = kNopPayloadTag;
            pkt[2] = static_cast<uint32_t>(Op::ReleaseLabelsBatch) | (batch << 16);
            std::memcpy(pkt + 3u, &addrs[offset], static_cast<size_t>(batch) * sizeof(uint64_t));
            offset += batch;
        }
        count = 0u;
    }

    inline void AddPoolSlot(const void* pool_raw, uint64_t* slot_base) noexcept {
        if (!pool_raw || !slot_base) {
            return;
        }
        const uint64_t qwords_per_slot =
            *reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(pool_raw) + 0x08);
        uint64_t* status_ptr = &slot_base[qwords_per_slot - 1u];
        *status_ptr = 2ULL;
        if (count == kMaxLabels) {
            Flush();
        }
        addrs[count++] = reinterpret_cast<uint64_t>(status_ptr);
    }
};

// Coalesces up to 32 End-of-Pipe 32-bit value status writes (CGGpuFreeListAllocatorGnm_DeferFreeWithEoPLabelA,
// 0x26aa5a0 -> 0x10778f0 with Data32 value=4) into a single DirectVk::Op::ReleaseU32LabelsBatch packet.
struct ReleaseU32LabelBatch {
    static constexpr uint32_t kMaxLabels = 32u;
    void* dcb = nullptr;
    uint32_t value = 4u;
    uint32_t count = 0u;
    uint64_t addrs[kMaxLabels]{};

    explicit ReleaseU32LabelBatch(void* dcb_raw, uint32_t val = 4u) noexcept
        : dcb(dcb_raw), value(val) {}

    inline void Flush() noexcept {
        if (count == 0u || !dcb) {
            count = 0u;
            return;
        }
        // Packet layout: [0]=NOP header (body = 3 + 2*batch), [1]=kNopPayloadTag,
        // [2]=Op::ReleaseU32LabelsBatch | (batch << 16), [3]=value, [4..3+2*batch]=uint64_t addrs[batch]
        // Split down to 1 label (6 dwords) if needed so nearly-full DCB chunks never drop
        // EoP block-free labels and permanently leak 64 KiB GX resource cache blocks.
        uint32_t offset = 0u;
        while (offset < count) {
            uint32_t batch = count - offset;
            uint32_t body_dwords = 3u + batch * 2u;
            uint32_t* pkt = ReserveDcbDwords(dcb, 1u + body_dwords);
            while (!pkt && batch > 1u) {
                batch >>= 1;
                body_dwords = 3u + batch * 2u;
                pkt = ReserveDcbDwords(dcb, 1u + body_dwords);
            }
            if (!pkt) {
                break;
            }
            pkt[0] = MakeNopHeader(body_dwords);
            pkt[1] = kNopPayloadTag;
            pkt[2] = static_cast<uint32_t>(Op::ReleaseU32LabelsBatch) | (batch << 16);
            pkt[3] = value;
            std::memcpy(pkt + 4u, &addrs[offset], static_cast<size_t>(batch) * sizeof(uint64_t));
            offset += batch;
        }
        count = 0u;
    }

    inline void Add(uint64_t gpu_addr) noexcept {
        if (!gpu_addr) {
            return;
        }
        if (count == kMaxLabels) {
            Flush();
        }
        addrs[count++] = gpu_addr;
    }
};

// Emits a single 32-bit End-of-Pipe block status write via Op::ReleaseU32LabelsBatch (0 RenderPass breaks, 0 legacy PM4 EventWriteEopTask).
inline bool TryEmitSingleReleaseU32Label(void* dcb_raw, uint64_t gpu_addr, uint32_t value = 4u) noexcept {
    if (!EnabledV5Sub(kV5Sub_DecommissionLegacyPm4) || !dcb_raw || !gpu_addr) {
        return false;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 6u);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(5u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::ReleaseU32LabelsBatch) | (1u << 16);
    pkt[3] = value;
    std::memcpy(pkt + 4u, &gpu_addr, sizeof(uint64_t));
    return true;
}

// ============================================================================
// V3.3: Direct VkQueryPool OcclusionQuery (replaces 0x1077660 writeOcclusionQuery)
// ============================================================================
// Packet layout (5 dwords, body_dwords = 4):
//   [0] = MakeNopHeader(4u)
//   [1] = kNopPayloadTag
//   [2] = Op::OcclusionQuery | (query_op << 16)   (0 = ClearAndBegin, 1 = End, 2 = ClearOnly)
//   [3] = lo32(results_va)
//   [4] = hi32(results_va)
inline bool WaitOneGpuStep() noexcept {
    if (bb_direct_vk_wait_one_gpu_step) {
        return bb_direct_vk_wait_one_gpu_step() != 0;
    }
    return false;
}

inline void ClearOcclusionCpu(void* gpu_buf, uint32_t bytes) noexcept {
    if (!gpu_buf || bytes == 0u) {
        return;
    }
    if (bb_direct_vk_clear_occlusion_cpu) {
        bb_direct_vk_clear_occlusion_cpu(gpu_buf, bytes);
    } else {
        std::memset(gpu_buf, 0, bytes);
    }
}

inline bool TryDirectOcclusionQuery(void* dcb_raw,
                                    uint32_t query_op,
                                    const void* results_gpu_addr) noexcept {
    if (!EnabledV3Sub(kV3Sub_DirectSwapQuery) || !dcb_raw) {
        return false;
    }
    const uint64_t addr = reinterpret_cast<uint64_t>(results_gpu_addr);
    if (addr == 0ULL || (addr & 0xFULL) != 0ULL || query_op > 2u) {
        return true;
    }
    // C7a (M4-3): Zero the 128-byte occlusion result block immediately on CPU at BeginQuery
    // so next-frame CPU GetData never reads a recycled slot's stale 0x80000000 valid bit
    // while the GPU is >= 1 frame behind (eliminates 1-frame occlusion pop-in).
    if (query_op == 0u || query_op == 2u) {
        ClearOcclusionCpu(const_cast<void*>(results_gpu_addr), 128u);
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 5u);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(4u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::OcclusionQuery) | ((query_op & 0xFFFFu) << 16);
    pkt[3] = static_cast<uint32_t>(addr);
    pkt[4] = static_cast<uint32_t>(addr >> 32);
    return true;
}

// ============================================================================
// V6.2 / V7.1: Direct Timestamp / TimestampDisjoint / Event Query (0 legacy EventWriteEop)
// ============================================================================
// Packet layout (5 dwords, body_dwords = 4):
//   [0] = MakeNopHeader(4u)
//   [1] = kNopPayloadTag
//   [2] = Op::TimestampQuery | (query_op << 16)
//           query_op == 0 -> BeginQuery case 3: writes gpuData[2] (+0x10) = GpuClock64()
//           query_op == 1 -> EndQuery case 2/3: writes gpuData[1] (+0x08) = GpuClock64(),
//                                               then gpuData[0] (+0x00) = 1ULL
//           query_op == 2 -> EndQuery case 0 (D3D11_QUERY_EVENT): writes gpuData[0] (+0x00) = 1ULL
//                            ordered after host copies without premature KickRecording(true)
//   [3] = lo32(results_va)
//   [4] = hi32(results_va)
inline bool TryDirectTimestampQuery(void* dcb_raw,
                                    uint32_t query_op,
                                    const void* results_gpu_addr) noexcept {
    if (!EnabledV6Sub(kV6Sub_StageARingBypass) || !dcb_raw || query_op > 2u) {
        return false;
    }
    if (query_op == 2u && !EnabledV7Sub(kV7Sub_BoundedCueAndQueries)) {
        return false;
    }
    const uint64_t addr = reinterpret_cast<uint64_t>(results_gpu_addr);
    if (addr == 0ULL || (addr & 0x7ULL) != 0ULL) {
        return true;
    }
    uint32_t* pkt = ReserveDcbDwords(dcb_raw, 5u);
    if (!pkt) {
        return false;
    }
    pkt[0] = MakeNopHeader(4u);
    pkt[1] = kNopPayloadTag;
    pkt[2] = static_cast<uint32_t>(Op::TimestampQuery) | ((query_op & 0xFFFFu) << 16);
    pkt[3] = static_cast<uint32_t>(addr);
    pkt[4] = static_cast<uint32_t>(addr >> 32);
    return true;
}

// ============================================================================
// Phase 4 (Path 2A): Multi-Threaded Direct Vulkan 1.3 Worker Context Bridge
// ============================================================================
// Reads Orbis `GXWorkerThreadContext*` from guest TLS slot `0x53e4658` (`+0xa0` = `worker_id`:
// `0` = master render thread, `1..5` = `GXWorker:1..5`, `7` = fallback/other) with `+0 B` host
// static `PT_TLS` overhead.
inline constexpr uint32_t kMaxMtDirectWorkers = 16u;

inline uint32_t CurrentGxWorkerId() noexcept {
    if (__builtin_expect(g_eboot_live_slide == 0ULL, 0)) {
        return 0u;
    }
    const void* ctx = *reinterpret_cast<void* const*>(gx_guest_tls_slot(0x53e4658ULL));
    if (!ctx) {
        return 15u;
    }
    const uint32_t wid =
        *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(ctx) + 0xa0u);
    return wid < kMaxMtDirectWorkers ? wid : 15u;
}

inline int MtDirectVkMode() noexcept {
    return GetGxRuntimeFlags().mt_direct_vk_mode;
}

inline bool MtDirectVkEnabled() noexcept {
    return MtDirectVkMode() > 0;
}

inline void NoteImmediateBufferShadow(uint64_t dst_va,
                                      uint64_t src_va,
                                      uint32_t byte_size,
                                      uint32_t flags = kCopyFlagKnownCpuSource) noexcept {
    if (!MtDirectVkEnabled() || !bb_direct_vk_mt_note_copy_batch || dst_va == 0ULL ||
        src_va == 0ULL || byte_size == 0u) {
        return;
    }
    const CopyRegion reg{dst_va, src_va, byte_size, flags};
    bb_direct_vk_mt_note_copy_batch(&reg, 1u);
}

inline bool TryCompileMtCommandList(const void* ctx_base, void* cmd_list_impl) noexcept {
    if (!MtDirectVkEnabled() || !bb_direct_vk_mt_try_compile_cmd_list || !ctx_base ||
        !cmd_list_impl) {
        return false;
    }
    return bb_direct_vk_mt_try_compile_cmd_list(ctx_base, cmd_list_impl) != 0;
}

} // namespace gx_direct_vk
