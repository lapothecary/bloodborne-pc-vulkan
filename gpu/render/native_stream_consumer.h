// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 5 / Step 1 (Main Switch): Direct `bb_native_stream` Vulkan consumer on Stage B.
//
// Consumes flat `bb_native_stream` binary packets (`SetPipelineState` -> `SetDynamicState` ->
// `SetVertexBuffers` -> `BindStageResources` -> `DrawIndexed`/`DrawAuto`) directly into Vulkan
// command recording with zero `Gcn::Regs` unpack/copy, zero `ud_snapshots`, zero `flattened_ud_buf`
// replay, and zero `PrepareRenderState`/`MakeBeginSignature`/`BOccSort` on steady-pass 3D draws.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "common/types.h"
#include "gcn/regs.h"
#include "render/direct_states.h"
#include "render/native_cmd_stream.h"

namespace Vulkan {

class GraphicsPipeline;
class Rasterizer;
struct BatchedLightDrawOverride;
struct PreparedDraw;

/// Pixel shaders handled by specialized PC-port HLE/intercept paths on `DrawRecord`.
inline bool IsSpecialStageBInterceptPs(u64 ps_hash) noexcept {
    return ps_hash == 0x000000000f61fd27ULL || // VSM Blur Compute Batcher
           ps_hash == 0x0000000011ffdfb5ULL || // Bilateral Shadow Blur Compute HLE
           ps_hash == 0x00000000cbbca5dcULL || // Native Full-Res Compute AO & Clustered SSAO capture
           ps_hash == 0x0000000083da8467ULL || // Native Full-Res Compute AO & Clustered SSAO capture
           ps_hash == 0x000000007b1a6a02ULL || // Vanilla ScreenSpaceAO2 -> Clustered SSAO capture
           ps_hash == 0x0000000063bf8617ULL || // Vanilla ScreenSpaceAO2_ReProj -> Clustered SSAO capture
           ps_hash == 0x000000005196090eULL || // Vanilla BilateralBlurAO4 -> Clustered SSAO capture
           ps_hash == 0x00000000a707b215ULL || // Vanilla BilateralBlurAOWithDepthNormal -> Clustered SSAO
           ps_hash == 0x00000000c45c51cbULL || // Native Full-Res Compute AO (VBAO/XeGTAO/HBAO+/Temporal)
           ps_hash == 0x0000000038d65b32ULL || // Display Gamma LUT1D PassFusion
           ps_hash == 0x00000000abf92450ULL || // Dead Yebis2 MotionBlurDilateVelocity skip
           ps_hash == 0x0000000032e47788ULL || // SSGI, Native SSR & Fire Heat Haze HDR capture
           ps_hash == 0x000000008650418fULL || // PassFusion: GXLightCmbAlbedo -> GXLightComposite
           ps_hash == 0x00000000e55e45ebULL || // Pack #6: Half-Res FP16 LightShaft Compute HLE
           ps_hash == 0x0000000086e96401ULL;   // Pack #6: 1:1 SampleColor1 DMA Copy HLE
}

inline bb_native_stream::SetDynamicStatePayload ExtractNativeDynamicState(
    const Gcn::Regs& regs, u16 rs_id) noexcept {
    bb_native_stream::SetDynamicStatePayload d{};
    const auto* crs = DirectStates::GetCompiledRasterDyn(rs_id);
    const auto& ctl = regs.viewport_control;
    const auto& vp = regs.viewports[0];
    d.vp_xscale = ctl.xscale_enable ? vp.xscale : 1.0f;
    d.vp_xoffset = ctl.xoffset_enable ? vp.xoffset : 0.0f;
    d.vp_yscale = ctl.yscale_enable ? vp.yscale : 1.0f;
    d.vp_yoffset = ctl.yoffset_enable ? vp.yoffset : 0.0f;
    const float zoffset = ctl.zoffset_enable ? vp.zoffset : 0.0f;
    const float zscale = ctl.zscale_enable ? vp.zscale : 1.0f;
    const bool minus_w_to_w = crs ? ((crs->vp_flags & 2u) != 0u)
                                  : (regs.clipper_control.clip_space == Gcn::ClipSpace::MinusWToW);
    d.vp_zmin = minus_w_to_w ? (zoffset - zscale) : zoffset;
    d.vp_zmax = zoffset + zscale;

    const bool offset = !regs.window_scissor.window_offset_disable;
    const s16 off_x = offset ? regs.window_offset.window_x_offset : 0;
    const s16 off_y = offset ? regs.window_offset.window_y_offset : 0;
    Gcn::Scissor sc{};
    sc.top_left_x = std::max({regs.screen_scissor.top_left_x,
                              s16(regs.window_scissor.top_left_x + off_x),
                              s16(regs.generic_scissor.top_left_x + off_x)});
    sc.top_left_y = std::max({regs.screen_scissor.top_left_y,
                              s16(regs.window_scissor.top_left_y + off_y),
                              s16(regs.generic_scissor.top_left_y + off_y)});
    sc.bottom_right_x = std::min({regs.screen_scissor.bottom_right_x,
                                  s16(regs.window_scissor.bottom_right_x + off_x),
                                  s16(regs.generic_scissor.bottom_right_x + off_x)});
    sc.bottom_right_y = std::min({regs.screen_scissor.bottom_right_y,
                                  s16(regs.window_scissor.bottom_right_y + off_y),
                                  s16(regs.generic_scissor.bottom_right_y + off_y)});
    const bool vport_sc_en = crs ? ((crs->vp_flags & 4u) != 0u)
                                 : (regs.mode_control.vport_scissor_enable != 0u);
    if (vport_sc_en) {
        const auto& own = regs.viewport_scissors[0];
        sc.top_left_x = std::max(sc.top_left_x, s16(own.top_left_x));
        sc.top_left_y = std::max(sc.top_left_y, s16(own.top_left_y));
        sc.bottom_right_x = std::min(Gcn::Scissor::Clamp(sc.bottom_right_x), own.bottom_right_x);
        sc.bottom_right_y = std::min(Gcn::Scissor::Clamp(sc.bottom_right_y), own.bottom_right_y);
    }
    const u32 sc_w = sc.GetWidth();
    const u32 sc_h = sc.GetHeight();
    d.sc_left = sc.top_left_x;
    d.sc_top = sc.top_left_y;
    d.sc_right = static_cast<int16_t>(std::min<s32>(s32(sc.top_left_x) + s32(sc_w), 32767));
    d.sc_bottom = static_cast<int16_t>(std::min<s32>(s32(sc.top_left_y) + s32(sc_h), 32767));

    for (u32 i = 0; i < 4u; ++i) {
        d.blend_rgba[i] = regs.blend_constants[i];
    }
    d.depth_bias_const = regs.poly_offset.front_offset;
    d.depth_bias_slope = regs.poly_offset.front_scale / 16.0f;
    d.depth_bias_clamp = regs.poly_offset.depth_bias;
    d.depth_bounds_min = regs.depth_bounds_min;
    d.depth_bounds_max = regs.depth_bounds_max;
    d.stencil_ref_front = regs.reg_array[0xA10C];
    d.stencil_ref_back = regs.reg_array[0xA10D];
    d.line_width = regs.line_control.Width();
    d.ta_bc_base = regs.ta_bc_base.base_addr;
    return d;
}

inline void InternStateIdsFromRegs(const Gcn::Regs& regs, u16& rs_id, u16& bs_id,
                                   u16& ds_id) noexcept {
    if (rs_id == 0u) {
        DirectStates::RasterStateDesc rs{};
        rs.primitive_setup = regs.reg_array[0xA204] & 0x0F7FE03Fu;
        rs.clip_control = regs.reg_array[0xA205] & 0x00393FFFu;
        const bool front_bias = regs.polygon_control.enable_polygon_offset_front != 0u;
        rs.slope_scale_depth_bias_bits = regs.reg_array[front_bias ? 0xA2E1u : 0xA2E3u];
        rs.depth_bias_clamp_bits = regs.reg_array[0xA2DFu];
        float db = 0.0f;
        std::memcpy(&db, &regs.reg_array[front_bias ? 0xA2E0u : 0xA2E2u], sizeof(float));
        db *= (1.0f / 16.0f);
        std::memcpy(&rs.depth_bias_bits, &db, sizeof(u32));
        rs.msaa_enable = static_cast<u8>(regs.reg_array[0xA292] & 1u);
        rs.scissor_enable = static_cast<u8>((regs.reg_array[0xA292] >> 1) & 1u);
        rs_id = DirectStates::InternRasterStateDesc(rs);
    }
    if (bs_id == 0u) {
        DirectStates::BlendStateDesc bs{};
        bs.render_target_channel_mask = regs.reg_array[0xA08E];
        for (u32 s = 0; s < 8u; ++s) {
            bs.blend_control[s] = regs.reg_array[0xA1E0 + s] & 0xFFFF1FFFu;
        }
        bs.alpha_to_coverage_enable = static_cast<u8>(regs.reg_array[0xA2DC] & 1u);
        bs_id = DirectStates::InternBlendStateDesc(bs);
    }
    if (ds_id == 0u) {
        DirectStates::DepthStencilStateDesc ds{};
        ds.depth_control = regs.reg_array[0xA200] & 0xC07007FFu;
        ds.stencil_control = regs.reg_array[0xA10B] & 0x00FFFFFFu;
        ds.stencil_op_control = regs.reg_array[0xA10C] & 0x00FFFF00u;
        ds_id = DirectStates::InternDepthStencilStateDesc(ds);
    }
}

inline u64 ComputeNativeTargetsSig(const Gcn::Regs& regs, const Gcn::CbDbExtent* cb_ext,
                                   const u16* cb_uid, Gcn::CbDbExtent db_ext, u16 db_uid,
                                   u8 active_cb_mask, bool want_depth,
                                   bool want_cb0_hint) noexcept {
    u64 h = u64(active_cb_mask) | (u64(want_depth ? 1u : 0u) << 8) |
            (u64(want_cb0_hint ? 1u : 0u) << 9);
    u8 m = active_cb_mask;
    while (m != 0u) {
        const u32 c = static_cast<u32>(std::countr_zero(m));
        m &= static_cast<u8>(m - 1u);
        if (cb_uid[c] == 0u) {
            const auto& cb = regs.color_buffers[c];
            u32 view_raw = 0u;
            std::memcpy(&view_raw, &cb.view, sizeof(u32));
            const u64 mix = (u64(cb.base_address) << 32) ^ u64(cb.info.raw) ^
                            (u64(cb_ext[c].raw) << 17) ^ u64(view_raw);
            h = (h ^ mix) * 0x9E3779B97F4A7C15ULL;
        }
    }
    if (want_cb0_hint) {
        h = (h ^ regs.color_buffers[0].Address()) * 0x94D049BB133111EBULL;
    }
    if (want_depth && db_uid == 0u) {
        u32 zinfo_raw = 0u;
        u32 dview_raw = 0u;
        std::memcpy(&zinfo_raw, &regs.depth_buffer.z_info, sizeof(u32));
        std::memcpy(&dview_raw, &regs.depth_view, sizeof(u32));
        const u64 mix = (u64(regs.depth_buffer.z_read_base) << 32) ^ u64(zinfo_raw) ^
                        (u64(db_ext.raw) << 17) ^ u64(dview_raw);
        h = (h ^ mix) * 0xBF58476D1CE4E5B9ULL;
    }
    return h;
}

enum class NativeStageAReject : u8 {
    NotArmed = 0,
    PreGate,
    PassChange,
    SpecialPs,
    ViewportClip,
    StageMeta,
    SpecialBuf,
    SrvMeta,
    SrvTag,
    SmpTag,
    StreamFail,
    Count,
};

struct NativeConsumerStats {
    u64 native_draws = 0;
    u64 legacy_draws = 0;
    u64 srv_fast_hits = 0;
    u64 srv_slow_hits = 0;
    u64 smp_fast_hits = 0;
    u64 smp_slow_hits = 0;
    u64 cb_ring_hits = 0;
    u64 cb_direct_hits = 0;
    u64 dyn_skips = 0;
    u64 dyn_updates = 0;
    u64 mid_pass_rebinds = 0;
    u64 srv_uid_misses = 0;
    u64 stream_errors = 0;
};

class NativeStreamConsumer {
public:
    NativeStreamConsumer() = default;

    /// Called from Stage A (relaxed atomic, only under `BB_DCB_STATS=1`) whenever a graphics draw
    /// falls back from `PacketKind::NativeDraw` to legacy `DrawPacket`.
    void NoteStageAReject(NativeStageAReject reason) noexcept {
        stage_a_rej_[static_cast<size_t>(reason)].fetch_add(1u, std::memory_order_relaxed);
    }

    /// Called on Stage B whenever a legacy `DrawPacket` establishes/updates pass state.
    void OnLegacyDraw(bool count_draw = true) noexcept;

    /// Called on Stage B on pass-breaking ops (`Task`, `Dispatch`, `Special`, `Drain`).
    void InvalidatePass() noexcept {
        has_dyn_ = false;
        deferred_dyn_flags_ = 0u;
        last_dyn_cmd_epoch_ = 0u;
        last_vp_cmd_epoch_ = 0u;
        last_unified_dyn_epoch_ = 0u;
        last_unified_rs_id_ = 0u;
    }

    /// Called on Stage B when a pass-preserving Task unexpectedly closed the render pass
    /// (e.g. `DirectVkCopyBatchTask` fallback): forces dynamic-state re-emission on the
    /// next draw while preserving cached `cur_dyn_` values untouched by the copy task.
    void InvalidatePassKeepDyn() noexcept {
        last_dyn_cmd_epoch_ = 0u;
        last_vp_cmd_epoch_ = 0u;
        last_unified_dyn_epoch_ = 0u;
        last_unified_rs_id_ = 0u;
    }

    /// Executes a single flat `bb_native_stream` draw chunk directly into Vulkan commands on
    /// Stage B, returning `true` on success (or `false` on malformed stream).
    bool ExecuteDrawStream(Rasterizer& r, const u32* stream, u32 size_dwords,
                           u16 occ_handoff) noexcept;

    /// Point 9 (`BB_UNIFIED_PIPE=1`): Zero-serialization 2-pipeline direct Vulkan execution.
    /// Runs directly on the unified GPU thread from live `liverpool->regs` + `pipeline` with
    /// zero `NativeStreamWriter` pack, zero `DrawPipe` ring, zero `bb:Resolve0`, and zero
    /// `NativeStreamReader` unpack. Returns `true` when executed, or `false` to fall back
    /// seamlessly to `DrawRecord` on the exact same thread.
    bool ExecuteDirectDraw(Rasterizer& r, const GraphicsPipeline* pipeline,
                           const PreparedDraw* used_prepared, bool is_indexed, u32 index_offset,
                           const BatchedLightDrawOverride* batch_override,
                           u16 occ_handoff) noexcept;

    [[nodiscard]] const NativeConsumerStats& CumulativeStats() const noexcept {
        return total_;
    }

    void MaybeLogAudit() noexcept;

private:
    void ApplyNativeDynamicState(Rasterizer& r, const GraphicsPipeline* pipeline, u16 rs_id,
                                 u16 ds_id, Gcn::PrimitiveType prim_type, bool is_indexed,
                                 bool prim_restart_en, u32 prim_restart_idx, bool depth_valid,
                                 bool stencil_valid, bool depth_clear, bool stencil_clear,
                                 bool depth_ro, bool stencil_ro, u8 dyn_flags) noexcept;

    // Cached Stage B dynamic state maintained purely from delta `SetDynamicState` packets.
    bool has_dyn_ = false;
    u8 deferred_dyn_flags_ = 0u;
    bb_native_stream::SetDynamicStatePayload cur_dyn_{};
    u64 last_dyn_cmd_epoch_ = 0;
    u64 last_vp_cmd_epoch_ = 0;
    u16 last_rs_id_ = 0;
    u16 last_bs_id_ = 0;
    u16 last_ds_id_ = 0;
    u8 last_prim_type_ = 0xFFu;
    u8 last_vp_ctrl_bits_ = 0xFFu;
    bool last_is_indexed_ = false;
    bool last_prim_restart_ = false;
    bool last_depth_valid_ = false;
    bool last_stencil_valid_ = false;
    bool last_depth_clear_ = false;
    bool last_stencil_clear_ = false;
    bool last_depth_ro_ = false;
    bool last_stencil_ro_ = false;
    bool last_csm_shadow_pass_ = false;
    std::array<float, 2> last_vp_scale_{};
    std::array<float, 2> last_vp_jitter_{};
    u64 last_vsharps_hash_ = 0;
    u32 last_vsharps_count_ = 0;
    u64 last_unified_dyn_epoch_ = 0;
    u16 last_unified_rs_id_ = 0;
    u64 last_unified_vsharps_gen_ = 0;
    VAddr cached_cue_base_ = 0;
    VAddr cached_cue_end_ = 0;

    /// Heap-allocated inline `ConstantRing` memo for `ExecuteDirectDraw` (`+0 B` `PT_TLS`).
    /// For `Flatbuf` (`is_flat == true`): `(stage_ptr|1, size, subm_seq^tick, epoch_sig)` key.
    /// For `cueHeap` CBs within the same submission: zero-`XXH3` `(cue_epoch, cue_stamp)` key.
    /// For all other CBs / cross-submit hits: content-exact `XXH3_64bits` hash key bounded
    /// strictly by `ConstantRing::MemoGuardBytes`.
    struct UnifiedRingMemo {
        VAddr addr = 0;
        u32 size = 0;
        u32 offset = 0;
        u64 hash_or_subm = 0;
        u64 frame_or_stamp = 0;
        u64 cue_epoch = 0;
        u64 cue_stamp = 0;
        u64 start_pos = 0;
        bool is_flat = false;
        bool hash_valid = false;
    };
    static constexpr size_t kUnifiedRingMemoSize = 4096;
    std::unique_ptr<std::array<UnifiedRingMemo, kUnifiedRingMemoSize>> unified_ring_memo_;
    /// Dedicated Stage-B scratch `Gcn::Regs` populated strictly on `CmdOp::BeginRenderPass`
    /// (~60x/frame) so `r.pipe_regs` stays 100% isolated for legacy HLE bridge draws (`+0 B` TLS).
    std::unique_ptr<Gcn::Regs> pass_regs_;
    bool has_pass_regs_ = false;
    std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> last_pass_cb_ext_{};
    std::array<u16, Gcn::NUM_COLOR_BUFFERS> last_pass_cb_uid_{};
    Gcn::CbDbExtent last_pass_db_ext_{};
    u16 last_pass_db_uid_ = 0u;

    NativeConsumerStats total_{};
    NativeConsumerStats window_{};
    u64 window_start_ns_ = 0;
    u32 audit_tick_ = 0;
    std::array<std::atomic<u64>, static_cast<size_t>(NativeStageAReject::Count)> stage_a_rej_{};
};

} // namespace Vulkan
