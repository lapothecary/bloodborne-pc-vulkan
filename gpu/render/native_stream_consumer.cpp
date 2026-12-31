// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 5 / Step 1 (Main Switch): Direct `bb_native_stream` Vulkan consumer on Stage B.

#include "render/native_stream_consumer.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "bbport_settings.h"
#include "buffers/direct_buffers.h"
#include "cp/cp_diagnostics.h"
#include "render/cpu2_opt.h"
#include "render/direct_pso.h"
#include "render/direct_states.h"
#include "render/gcn_to_vk.h"
#include "render/pipeline.h"
#include "render/raster_internal.h"
#include "render/vk_light_tile_batch.h"
#include "render/vk_portrait_studio.h"
#include "render/vk_vsm_blur_batcher.h"
#include "textures/direct_textures.h"
#include "upscale/vk_temporal_upscaler.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

extern "C" bool BbLookupMappedEnd(u64 address, uintptr_t& out_end);

namespace Vulkan {

namespace {

inline u64 NowSteadyNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

inline bool IsListTopology(Gcn::PrimitiveType type) noexcept {
    switch (GcnToVk::PrimitiveType(type)) {
    case vk::PrimitiveTopology::ePointList:
    case vk::PrimitiveTopology::eLineList:
    case vk::PrimitiveTopology::eTriangleList:
    case vk::PrimitiveTopology::eLineListWithAdjacency:
    case vk::PrimitiveTopology::eTriangleListWithAdjacency:
        return true;
    default:
        return false;
    }
}

inline bool IsPatchListTopology(Gcn::PrimitiveType type) noexcept {
    return type == Gcn::PrimitiveType::PatchPrimitive || type == Gcn::PrimitiveType::QuadList ||
           type == Gcn::PrimitiveType::RectList;
}

} // namespace

void NativeStreamConsumer::OnLegacyDraw(bool count_draw) noexcept {
    if (count_draw) {
        ++total_.legacy_draws;
        ++window_.legacy_draws;
        BbStats::legacy_stream_draws.fetch_add(1u, std::memory_order_relaxed);
    }
    has_dyn_ = false;
    last_dyn_cmd_epoch_ = 0u;
    last_vp_cmd_epoch_ = 0u;
    last_vsharps_hash_ = 0u;
    last_vsharps_count_ = 0u;
    last_unified_dyn_epoch_ = 0u;
    last_unified_rs_id_ = 0u;
    last_unified_vsharps_gen_ = 0u;
    has_pass_regs_ = false;
    if ((++audit_tick_ & 0xFFu) == 0u) {
        MaybeLogAudit();
    }
}

void NativeStreamConsumer::MaybeLogAudit() noexcept {
    if (!BbCp::Diagnostics::DcbStatsEnabled()) {
        return;
    }
    const u64 now = NowSteadyNs();
    if (window_start_ns_ == 0u) {
        window_start_ns_ = now;
        return;
    }
    const u64 dt_ns = now - window_start_ns_;
    if (dt_ns < 5'000'000'000ULL) {
        return;
    }
    const double inv_s = 1e9 / static_cast<double>(dt_ns);
    const u64 tot_draws = window_.native_draws + window_.legacy_draws;
    const double nat_pct = tot_draws ? (100.0 * double(window_.native_draws) / double(tot_draws))
                                     : 0.0;
    const u64 dyn_tot = window_.dyn_skips + window_.dyn_updates;
    const double dyn_skip_pct =
        dyn_tot ? (100.0 * double(window_.dyn_skips) / double(dyn_tot)) : 0.0;
    std::array<u64, static_cast<size_t>(NativeStageAReject::Count)> rej{};
    for (size_t i = 0; i < rej.size(); ++i) {
        rej[i] = stage_a_rej_[i].exchange(0u, std::memory_order_relaxed);
    }
    std::printf(
        "[NativeStream-Exec] draws: native=%.0f/s (%.1f%%) legacy=%.0f/s | "
        "srv(fast=%.0f/s slow=%.0f/s) smp(fast=%.0f/s slow=%.0f/s) "
        "cb(ring=%.0f/s direct=%.0f/s) | dynSkip=%.1f%% rebinds=%llu srvEvict=%llu srvMiss=%llu "
        "err=%llu\n"
        "[NativeStream-Rej] notArmed=%llu preGate=%llu passChg=%llu specPs=%llu vpClip=%llu "
        "stMeta=%llu specBuf=%llu srvMeta=%llu srvTag=%llu smpTag=%llu fail=%llu\n",
        double(window_.native_draws) * inv_s, nat_pct, double(window_.legacy_draws) * inv_s,
        double(window_.srv_fast_hits) * inv_s, double(window_.srv_slow_hits) * inv_s,
        double(window_.smp_fast_hits) * inv_s, double(window_.smp_slow_hits) * inv_s,
        double(window_.cb_ring_hits) * inv_s, double(window_.cb_direct_hits) * inv_s,
        dyn_skip_pct, static_cast<unsigned long long>(window_.mid_pass_rebinds),
        static_cast<unsigned long long>(VideoCore::DirectTextures::SrvEvictionCount()),
        static_cast<unsigned long long>(total_.srv_uid_misses),
        static_cast<unsigned long long>(total_.stream_errors),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::NotArmed)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::PreGate)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::PassChange)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::SpecialPs)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::ViewportClip)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::StageMeta)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::SpecialBuf)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::SrvMeta)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::SrvTag)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::SmpTag)]),
        static_cast<unsigned long long>(rej[static_cast<size_t>(NativeStageAReject::StreamFail)]));
    window_ = {};
    window_start_ns_ = now;
}

void NativeStreamConsumer::ApplyNativeDynamicState(
    Rasterizer& r, const GraphicsPipeline* pipeline, u16 rs_id, u16 ds_id,
    Gcn::PrimitiveType prim_type, bool is_indexed, bool prim_restart_en, u32 prim_restart_idx,
    bool depth_valid, bool stencil_valid, bool depth_clear, bool stencil_clear,
    bool depth_ro, bool stencil_ro, u8 dyn_flags) noexcept {
    BB_SECTION(UpdateDynamicState);
    auto& dynamic_state = r.scheduler.GetDynamicState();
    const u64 cur_cmd_epoch = r.scheduler.DescriptorStateEpoch();
    const bool allow_dyn_skip =
        bb_native_stream::SubEnabled(bb_native_stream::kNsBit_DynDeltaSkip);

    const bool state_unchanged =
        allow_dyn_skip && !dynamic_state.AnyDirty() && dyn_flags == 0u &&
        last_dyn_cmd_epoch_ == cur_cmd_epoch &&
        last_rs_id_ == rs_id && last_ds_id_ == ds_id &&
        last_prim_type_ == static_cast<u8>(prim_type) &&
        last_is_indexed_ == is_indexed &&
        last_prim_restart_ == prim_restart_en &&
        last_depth_valid_ == depth_valid &&
        last_stencil_valid_ == stencil_valid &&
        last_depth_clear_ == depth_clear &&
        last_stencil_clear_ == stencil_clear &&
        last_depth_ro_ == depth_ro &&
        last_stencil_ro_ == stencil_ro &&
        last_csm_shadow_pass_ == r.in_csm_shadow_pass &&
        last_vp_scale_ == r.target_scale &&
        last_vp_jitter_ == r.draw_jitter;

    if (state_unchanged) [[likely]] {
        const auto& gkey = pipeline->GetGraphicsKey();
        dynamic_state.SetColorWriteMasks(gkey.write_masks);
        dynamic_state.SetAttachmentFeedbackLoopEnabled(r.attachment_feedback_loop);
        dynamic_state.SetDepthClampEnable(
            gkey.depth_clamp_enable &&
            (!gkey.depth_clip_enable || r.instance.IsDepthClipEnableSupported()));
        if (dynamic_state.AnyDirty()) {
            dynamic_state.CommitWith(
                r.instance.IsDepthBoundsSupported(), r.instance.IsDynamicColorWriteMaskSupported(),
                r.instance.IsAttachmentFeedbackLoopLayoutSupported(),
                r.instance.IsDynamicDepthClampEnableSupported(),
                [&](auto&& command) { r.scheduler.Record(std::move(command)); });
        }
        ++total_.dyn_skips;
        ++window_.dyn_skips;
        return;
    }

    ++total_.dyn_updates;
    ++window_.dyn_updates;
    const auto* const crs = DirectStates::GetCompiledRasterDyn(rs_id);
    const auto* const cds = DirectStates::GetCompiledDepthStencilDyn(ds_id);

    const u8 cur_vp_ctrl_bits = static_cast<u8>(
        (crs ? crs->vp_flags : 0u) |
        (prim_type == Gcn::PrimitiveType::RectList ? 16u : 0u));
    const bool need_vp =
        !allow_dyn_skip || dynamic_state.ViewportsDirty() ||
        (dyn_flags & (bb_native_stream::kDynFlagViewport | bb_native_stream::kDynFlagScissor)) != 0u ||
        last_vp_cmd_epoch_ != cur_cmd_epoch ||
        last_vp_ctrl_bits_ != cur_vp_ctrl_bits ||
        last_vp_scale_ != r.target_scale ||
        last_vp_jitter_ != r.draw_jitter;

    if (need_vp) {
        const bool clip_disabled = (cur_vp_ctrl_bits & 1u) != 0u ||
                                   prim_type == Gcn::PrimitiveType::RectList;
        const bool unrestricted_depth = r.instance.IsDepthRangeUnrestrictedSupported();
        float min_depth = cur_dyn_.vp_zmin;
        float max_depth = cur_dyn_.vp_zmax;
        if (!unrestricted_depth) {
            min_depth = std::max(min_depth, 0.0f);
            max_depth = std::min(max_depth, 1.0f);
        }

        vk::Viewport vp{};
        vp.minDepth = min_depth;
        vp.maxDepth = max_depth;
        if (clip_disabled) [[unlikely]] {
            vp.x = 0.0f;
            vp.y = 0.0f;
            vp.width = float(std::min<u32>(r.instance.GetMaxViewportWidth(), 16u * 1024u));
            vp.height = float(std::min<u32>(r.instance.GetMaxViewportHeight(), 16u * 1024u));
        } else {
            vp.x = (cur_dyn_.vp_xoffset - cur_dyn_.vp_xscale) * r.target_scale[0] + r.draw_jitter[0];
            vp.y = (cur_dyn_.vp_yoffset - cur_dyn_.vp_yscale) * r.target_scale[1] + r.draw_jitter[1];
            vp.width = cur_dyn_.vp_xscale * 2.0f * r.target_scale[0];
            vp.height = cur_dyn_.vp_yscale * 2.0f * r.target_scale[1];
        }

        const bool scaled = r.target_scale[0] != 1.0f || r.target_scale[1] != 1.0f;
        const s32 raw_x0 = cur_dyn_.sc_left;
        const s32 raw_y0 = cur_dyn_.sc_top;
        const u32 raw_w = (cur_dyn_.sc_right > cur_dyn_.sc_left)
                              ? static_cast<u32>(cur_dyn_.sc_right - cur_dyn_.sc_left)
                              : 0u;
        const u32 raw_h = (cur_dyn_.sc_bottom > cur_dyn_.sc_top)
                              ? static_cast<u32>(cur_dyn_.sc_bottom - cur_dyn_.sc_top)
                              : 0u;
        vk::Rect2D sc{};
        if (scaled) {
            const auto sc_fn = [](s32 v, float f) noexcept {
                return static_cast<s32>(std::lround(float(v) * f));
            };
            const s32 x0 = sc_fn(raw_x0, r.target_scale[0]);
            const s32 y0 = sc_fn(raw_y0, r.target_scale[1]);
            const s32 x1 = sc_fn(raw_x0 + static_cast<s32>(raw_w), r.target_scale[0]);
            const s32 y1 = sc_fn(raw_y0 + static_cast<s32>(raw_h), r.target_scale[1]);
            sc = vk::Rect2D{
                .offset = {x0, y0},
                .extent = {static_cast<u32>(std::max(x1 - x0, 0)),
                           static_cast<u32>(std::max(y1 - y0, 0))},
            };
        } else {
            sc = vk::Rect2D{
                .offset = {raw_x0, raw_y0},
                .extent = {raw_w, raw_h},
            };
        }
        Viewports vps;
        vps.push_back(vp);
        Scissors scs;
        scs.push_back(sc);
        dynamic_state.SetViewports(vps);
        dynamic_state.SetScissors(scs);
        last_vp_cmd_epoch_ = cur_cmd_epoch;
        last_vp_ctrl_bits_ = cur_vp_ctrl_bits;
        last_vp_scale_ = r.target_scale;
        last_vp_jitter_ = r.draw_jitter;
    }

    if (cds && crs) [[likely]] {
        const bool depth_test = cds->depth_enable && depth_valid;
        const bool depth_write = depth_test && !depth_ro && cds->depth_write_enable && !depth_clear;
        dynamic_state.SetDepthTestEnabled(depth_test);
        // Always update depthWriteEnable even when depthTestEnable is false so a prior draw's
        // VK_TRUE never leaks into a read-only depth attachment (VUID-vkCmdDrawIndexed-None-06886).
        dynamic_state.SetDepthWriteEnabled(depth_write);
        if (depth_test) {
            dynamic_state.SetDepthCompareOp(static_cast<vk::CompareOp>(cds->depth_compare_op_vk));
        }
        dynamic_state.SetDepthBoundsTestEnabled(cds->depth_bounds_enable);
        if (cds->depth_bounds_enable) {
            dynamic_state.SetDepthBounds(cur_dyn_.depth_bounds_min, cur_dyn_.depth_bounds_max);
        }
        bool db_en = crs->depth_bias_enable;
        float db_const = crs->depth_bias_const;
        float db_clamp = crs->depth_bias_clamp;
        float db_slope = crs->depth_bias_slope;
        ApplyCsmDepthBias(r.in_csm_shadow_pass, r.target_scale[0], depth_write, db_en, db_const,
                          db_clamp, db_slope);
        if (!r.instance.IsDepthBiasClampSupported()) {
            db_clamp = 0.0f;
        }
        dynamic_state.SetDepthBiasEnabled(db_en);
        if (db_en) {
            dynamic_state.SetDepthBias(db_const, db_clamp, db_slope);
        }
        const bool stencil_test = cds->stencil_enable && stencil_valid;
        dynamic_state.SetStencilTestEnabled(stencil_test);
        if (stencil_test) {
            const StencilOps front_ops{
                .fail_op = static_cast<vk::StencilOp>(cds->front_fail_vk),
                .pass_op = static_cast<vk::StencilOp>(cds->front_pass_vk),
                .depth_fail_op = static_cast<vk::StencilOp>(cds->front_zfail_vk),
                .compare_op = static_cast<vk::CompareOp>(cds->front_cmp_vk),
            };
            const StencilOps back_ops{
                .fail_op = static_cast<vk::StencilOp>(cds->back_fail_vk),
                .pass_op = static_cast<vk::StencilOp>(cds->back_pass_vk),
                .depth_fail_op = static_cast<vk::StencilOp>(cds->back_zfail_vk),
                .compare_op = static_cast<vk::CompareOp>(cds->back_cmp_vk),
            };
            dynamic_state.SetStencilOps(front_ops, back_ops);
            const u32 f_raw = cur_dyn_.stencil_ref_front;
            const u32 b_raw = cds->two_sided ? cur_dyn_.stencil_ref_back : cur_dyn_.stencil_ref_front;
            const u32 f_test = f_raw & 0xFFu;
            const u32 f_mask = (f_raw >> 8) & 0xFFu;
            const u32 f_wmask = (f_raw >> 16) & 0xFFu;
            const u32 f_op = (f_raw >> 24) & 0xFFu;
            const u32 b_test = b_raw & 0xFFu;
            const u32 b_mask = (b_raw >> 8) & 0xFFu;
            const u32 b_wmask = (b_raw >> 16) & 0xFFu;
            const u32 b_op = (b_raw >> 24) & 0xFFu;
            dynamic_state.SetStencilReferences(cds->front_uses_op_val ? f_op : f_test,
                                               cds->back_uses_op_val ? b_op : b_test);
            dynamic_state.SetStencilWriteMasks(
                (stencil_clear || stencil_ro || cds->front_all_keep) ? 0u : f_wmask,
                (stencil_clear || stencil_ro || cds->back_all_keep) ? 0u : b_wmask);
            dynamic_state.SetStencilCompareMasks(f_mask, b_mask);
        }
        const bool restart =
            prim_restart_en &&
            (r.instance.IsListRestartSupported() || !IsListTopology(prim_type)) &&
            (r.instance.IsPatchListRestartSupported() || !IsPatchListTopology(prim_type));
        ASSERT_MSG(!is_indexed || !restart || prim_restart_idx == 0xFFFFu ||
                       prim_restart_idx == 0xFFFFFFFFu,
                   "Primitive restart index other than -1 is not supported yet");
        dynamic_state.SetPrimitiveRestartEnabled(restart);
        dynamic_state.SetRasterizerDiscardEnabled(crs->rasterizer_discard);
        dynamic_state.SetCullMode(GcnToVk::IsPrimitiveCulled(prim_type)
                                      ? static_cast<vk::CullModeFlags>(crs->cull_mode_vk)
                                      : vk::CullModeFlagBits::eNone);
        dynamic_state.SetFrontFace(static_cast<vk::FrontFace>(crs->front_face_vk));
    }

    dynamic_state.SetLineWidth(cur_dyn_.line_width);
    const std::array<f32, 4> blend_c{cur_dyn_.blend_rgba[0], cur_dyn_.blend_rgba[1],
                                     cur_dyn_.blend_rgba[2], cur_dyn_.blend_rgba[3]};
    dynamic_state.SetBlendConstants(blend_c);
    const auto& gkey = pipeline->GetGraphicsKey();
    dynamic_state.SetColorWriteMasks(gkey.write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(r.attachment_feedback_loop);
    dynamic_state.SetDepthClampEnable(
        gkey.depth_clamp_enable &&
        (!gkey.depth_clip_enable || r.instance.IsDepthClipEnableSupported()));

    dynamic_state.CommitWith(
        r.instance.IsDepthBoundsSupported(), r.instance.IsDynamicColorWriteMaskSupported(),
        r.instance.IsAttachmentFeedbackLoopLayoutSupported(),
        r.instance.IsDynamicDepthClampEnableSupported(),
        [&](auto&& command) { r.scheduler.Record(std::move(command)); });

    // Invalidate legacy Rasterizer dynamic-state memo epochs so the next legacy DrawPacket
    // always reconciles cleanly with DynamicState.
    r.last_dyn_cmd_epoch = 0;
    r.last_vp_cmd_epoch = 0;

    last_dyn_cmd_epoch_ = cur_cmd_epoch;
    last_rs_id_ = rs_id;
    last_ds_id_ = ds_id;
    last_prim_type_ = static_cast<u8>(prim_type);
    last_is_indexed_ = is_indexed;
    last_prim_restart_ = prim_restart_en;
    last_depth_valid_ = depth_valid;
    last_stencil_valid_ = stencil_valid;
    last_depth_clear_ = depth_clear;
    last_stencil_clear_ = stencil_clear;
    last_depth_ro_ = depth_ro;
    last_stencil_ro_ = stencil_ro;
    last_csm_shadow_pass_ = r.in_csm_shadow_pass;
}

bool NativeStreamConsumer::ExecuteDrawStream(Rasterizer& r, const u32* stream, u32 size_dwords,
                                             u16 occ_handoff) noexcept {
    static_assert(sizeof(Gcn::ColorBuffer) == 15u * sizeof(u32));
    static_assert(sizeof(Gcn::DepthBuffer) == 8u * sizeof(u32));
    static_assert(sizeof(r.pipe_regs.screen_scissor) == 2u * sizeof(u32));
    static_assert(sizeof(r.pipe_regs.window_scissor) == 2u * sizeof(u32));
    static_assert(sizeof(r.pipe_regs.viewport_scissors[0]) == 2u * sizeof(u32));
    static_assert(sizeof(r.pipe_regs.viewports[0]) == 6u * sizeof(u32));

    BB_SECTION(DrawRecord);
    bb_native_stream::NativeStreamReader reader(stream, size_dwords);
    bb_native_stream::CmdHeader hdr{};
    const u32* pay = nullptr;

    // RAII guard activated ONLY on `CmdOp::BeginRenderPass` (~5% of draws) so `r.pipe_regs` and
    // `r.pipe_*` metadata stay 100% isolated for legacy HLE bridge draws (`+0 B` overhead on steady
    // pass draws).
    struct PassScopeGuard {
        Rasterizer& rast;
        bool active = false;
        const Gcn::Regs* prev_stage_regs = nullptr;
        std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> prev_cb_ext{};
        std::array<u16, Gcn::NUM_COLOR_BUFFERS> prev_cb_uid{};
        Gcn::CbDbExtent prev_db_ext{};
        u16 prev_db_uid = 0u;
        ~PassScopeGuard() {
            if (active) [[unlikely]] {
                Rasterizer::stage_regs = prev_stage_regs;
                rast.pipe_cb_extent = prev_cb_ext;
                rast.pipe_cb_uid = prev_cb_uid;
                rast.pipe_db_extent = prev_db_ext;
                rast.pipe_db_uid = prev_db_uid;
            }
        }
    } pass_guard{r};
    bool has_begin_pass_cmd = false;
    bool pass_depth_clear = false;
    bool pass_stencil_clear = false;

    const GraphicsPipeline* pipeline = nullptr;
    bb_native_stream::SetPipelineStatePayload pipe_pay{};
    u8 dyn_flags = deferred_dyn_flags_;

    // Vertex / index state extracted from `SetVertexBuffers`.
    bool has_vb_cmd = false;
    bool vb_indexed = false;
    bool vb_index32 = false;
    bool vb_prim_restart = false;
    bb_native_stream::SetVertexBuffersHeader vb_hdr{};

    // Stage resource descriptor state.
    bool resources_started = false;
    Shader::Backend::Bindings binding{};
    r.needs_barrier = false;
    const u64 buf_alignment = r.instance.StorageMinAlignment();
    u32 stage_cursor = 0u;
    std::span<const Shader::Info* const> pipe_stages{};
    static const bool all_motion = [] {
        const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
        return value && value[0] == '1';
    }();
    bool motion_gated = !all_motion;
    bool has_motion_palette = false;
    u64 motion_palette = 0ull;
    u32 ps_first_srv_dw7 = 0u;

    auto begin_resources = [&]() noexcept {
        if (resources_started) {
            return;
        }
        resources_started = true;
        // Keep Upscaler / UI phase tracking 100% synced BEFORE `BindNativeTextures` checks
        // `ui_pass_started` (and AFTER `SetDynamicState` + `BeginRenderPass` have updated state).
        const auto& gkey = pipeline->GetGraphicsKey();
        if (std::popcount(gkey.mrt_mask) == 1) {
            const u64 vs_h = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
            const auto* ps_st = pipe_stages[u32(Shader::SwStage::Fragment)];
            const u64 ps_h = ps_st ? ps_st->pgm_hash : 0ull;
            if (UiComposition::MovieShader(vs_h)) {
                r.ui_pass_started = true;
            }
            if (r.upscaler->Enabled()) {
                r.upscaler->OnDraw(
                    vs_h, ps_h, r.cb_descs[0].first, r.db_desc.first,
                    UiComposition::NativeViewport(cur_dyn_.vp_xscale * 2.0f,
                                                  cur_dyn_.vp_yscale * 2.0f));
                if (r.upscaler->InUiPhase()) {
                    r.ui_pass_started = true;
                }
            }
        } else {
            r.ui_pass_started = false;
        }
        r.set_write_index = 0u;
        r.buffer_infos.clear();
        r.image_infos.clear();
        r.dbg_bisect_ps_tex_count = 0u;
        r.pipeline_is_compute = false;
        r.sampler_lod_bias = 0.0f;
        if (!BbToggle::Disabled(BbToggle::SceneMipBias) &&
            std::popcount(gkey.mrt_mask & 0xFFu) >= 5) {
            r.sampler_lod_bias = r.upscaler->SceneMipBias();
        }
        size_t total_desc = 0u;
        for (const auto* st : pipe_stages) {
            if (st) {
                total_desc += st->buffers.size() + st->images.size() + st->samplers.size();
            }
        }
        if (r.set_writes.size() < total_desc) [[unlikely]] {
            r.set_writes.resize(total_desc);
        }
        r.push_data = {};
        r.push_data.xoffset = cur_dyn_.vp_xoffset;
        r.push_data.xscale = cur_dyn_.vp_xscale;
        r.push_data.yoffset = cur_dyn_.vp_yoffset;
        r.push_data.yscale = cur_dyn_.vp_yscale;
    };

    bool drew = false;
    while (reader.Next(hdr, pay)) {
        const auto op = static_cast<bb_native_stream::CmdOp>(hdr.op);
        switch (op) {
        case bb_native_stream::CmdOp::SetPipelineState: {
            std::memcpy(&pipe_pay, pay, sizeof(pipe_pay));
            pipeline = r.pipeline_cache.LookupPipelineByPsoId(pipe_pay.pso_id);
            if (!pipeline) [[unlikely]] {
                ++total_.stream_errors;
                return false;
            }
            pipe_stages = pipeline->GetStages();
            r.motion_draw = pipeline->GetGraphicsKey().motion_vectors != 0u;
            r.motion_geometry = 0u;
            break;
        }
        case bb_native_stream::CmdOp::SetDynamicState: {
            bb_native_stream::SetDynamicStatePayload next_dyn{};
            std::memcpy(&next_dyn, pay, sizeof(next_dyn));
            const u8 f = hdr.flags;
            if (!has_dyn_ || f == 0xFFu) {
                cur_dyn_ = next_dyn;
                has_dyn_ = true;
                dyn_flags = 0xFFu;
            } else {
                if (f & bb_native_stream::kDynFlagViewport) {
                    cur_dyn_.vp_xscale = next_dyn.vp_xscale;
                    cur_dyn_.vp_xoffset = next_dyn.vp_xoffset;
                    cur_dyn_.vp_yscale = next_dyn.vp_yscale;
                    cur_dyn_.vp_yoffset = next_dyn.vp_yoffset;
                    cur_dyn_.vp_zmin = next_dyn.vp_zmin;
                    cur_dyn_.vp_zmax = next_dyn.vp_zmax;
                }
                if (f & bb_native_stream::kDynFlagScissor) {
                    cur_dyn_.sc_left = next_dyn.sc_left;
                    cur_dyn_.sc_top = next_dyn.sc_top;
                    cur_dyn_.sc_right = next_dyn.sc_right;
                    cur_dyn_.sc_bottom = next_dyn.sc_bottom;
                }
                if (f & bb_native_stream::kDynFlagBlendColor) {
                    std::memcpy(cur_dyn_.blend_rgba, next_dyn.blend_rgba, sizeof(cur_dyn_.blend_rgba));
                }
                if (f & bb_native_stream::kDynFlagStencilRef) {
                    cur_dyn_.stencil_ref_front = next_dyn.stencil_ref_front;
                    cur_dyn_.stencil_ref_back = next_dyn.stencil_ref_back;
                }
                if (f & bb_native_stream::kDynFlagDepthBias) {
                    cur_dyn_.depth_bias_const = next_dyn.depth_bias_const;
                    cur_dyn_.depth_bias_slope = next_dyn.depth_bias_slope;
                    cur_dyn_.depth_bias_clamp = next_dyn.depth_bias_clamp;
                }
                if (f & bb_native_stream::kDynFlagDepthBounds) {
                    cur_dyn_.depth_bounds_min = next_dyn.depth_bounds_min;
                    cur_dyn_.depth_bounds_max = next_dyn.depth_bounds_max;
                }
                if (f & bb_native_stream::kDynFlagLineWidth) {
                    cur_dyn_.line_width = next_dyn.line_width;
                }
                if (f & bb_native_stream::kDynFlagBorderColor) {
                    cur_dyn_.ta_bc_base = next_dyn.ta_bc_base;
                }
                dyn_flags |= f;
            }
            if (resources_started) {
                r.push_data.xoffset = cur_dyn_.vp_xoffset;
                r.push_data.xscale = cur_dyn_.vp_xscale;
                r.push_data.yoffset = cur_dyn_.vp_yoffset;
                r.push_data.yscale = cur_dyn_.vp_yscale;
            }
            break;
        }
        case bb_native_stream::CmdOp::BeginRenderPass: {
            if (!pipeline) [[unlikely]] {
                ++total_.stream_errors;
                return false;
            }
            if (!pass_regs_) [[unlikely]] {
                pass_regs_ = std::make_unique<Gcn::Regs>();
                pass_regs_->SetDefaults();
            }
            bb_native_stream::BeginRenderPassHeader ph{};
            std::memcpy(&ph, pay, sizeof(ph));
            const u32* tp = pay + (sizeof(ph) / sizeof(u32));

            auto& pr = *pass_regs_;
            std::memcpy(&pr.color_control, &ph.color_control, sizeof(u32));
            pr.color_target_mask.raw = ph.color_target_mask;
            pr.color_shader_mask.raw = ph.color_shader_mask;
            std::memcpy(&pr.blend_control[0], &ph.blend_control0, sizeof(u32));
            std::memcpy(&pr.depth_control, &ph.depth_control, sizeof(u32));
            std::memcpy(&pr.stencil_control, &ph.stencil_control, sizeof(u32));
            pr.reg_array[0xA10C] = ph.stencil_ref_front;
            pr.reg_array[0xA10D] = ph.stencil_ref_back;
            std::memcpy(&pr.depth_render_control, &ph.depth_render_control, sizeof(u32));
            std::memcpy(&pr.depth_render_override, &ph.depth_render_override, sizeof(u32));
            std::memcpy(&pr.depth_clear, &ph.depth_clear, sizeof(u32));
            std::memcpy(&pr.stencil_clear, &ph.stencil_clear, sizeof(u32));
            std::memcpy(&pr.depth_view, &ph.depth_view, sizeof(u32));
            std::memcpy(&pr.depth_htile_data_base, &ph.depth_htile_data_base, sizeof(u32));
            std::memcpy(&pr.aa_config, &ph.aa_config, sizeof(u32));
            std::memcpy(&pr.clipper_control, &ph.clipper_control, sizeof(u32));
            std::memcpy(&pr.mode_control, &ph.mode_control, sizeof(u32));
            std::memcpy(&pr.viewport_control, &ph.viewport_control, sizeof(u32));
            std::memcpy(&pr.screen_scissor, ph.screen_scissor, sizeof(ph.screen_scissor));
            std::memcpy(&pr.window_scissor, ph.window_scissor, sizeof(ph.window_scissor));
            std::memcpy(&pr.viewport_scissors[0], ph.viewport_scissor0,
                        sizeof(ph.viewport_scissor0));
            std::memcpy(&pr.viewports[0], ph.viewport0, sizeof(ph.viewport0));
            pr.num_indices = ph.num_indices;
            std::memcpy(&pr.num_instances, &ph.num_instances, sizeof(u32));
            pr.primitive_type = static_cast<Gcn::PrimitiveType>(pipe_pay.prim_type);

            if (!pass_guard.active) {
                pass_guard.active = true;
                pass_guard.prev_stage_regs = Rasterizer::stage_regs;
                pass_guard.prev_cb_ext = r.pipe_cb_extent;
                pass_guard.prev_cb_uid = r.pipe_cb_uid;
                pass_guard.prev_db_ext = r.pipe_db_extent;
                pass_guard.prev_db_uid = r.pipe_db_uid;
            }
            for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                r.pipe_cb_uid[c] = ph.cb_uid[c];
                if ((ph.active_cb_mask & (1u << c)) != 0u) {
                    std::memcpy(&pr.color_buffers[c], tp, sizeof(Gcn::ColorBuffer));
                    tp += 15u;
                    r.pipe_cb_extent[c].raw = *tp++;
                } else {
                    std::memset(&pr.color_buffers[c], 0, sizeof(Gcn::ColorBuffer));
                    r.pipe_cb_extent[c].raw = 0u;
                }
            }
            if ((hdr.flags & bb_native_stream::kPassFlagHasCb0Hint) != 0u) {
                std::memcpy(&pr.color_buffers[0], tp, sizeof(Gcn::ColorBuffer));
                tp += 15u;
                r.pipe_cb_extent[0].raw = *tp++;
            }
            r.pipe_db_uid = ph.db_uid;
            if ((hdr.flags & bb_native_stream::kPassFlagHasDepth) != 0u) {
                std::memcpy(&pr.depth_buffer, tp, sizeof(Gcn::DepthBuffer));
                tp += 8u;
                r.pipe_db_extent.raw = *tp++;
            } else {
                std::memset(&pr.depth_buffer, 0, sizeof(Gcn::DepthBuffer));
                r.pipe_db_extent.raw = 0u;
            }
            last_pass_cb_ext_ = r.pipe_cb_extent;
            last_pass_cb_uid_ = r.pipe_cb_uid;
            last_pass_db_ext_ = r.pipe_db_extent;
            last_pass_db_uid_ = r.pipe_db_uid;
            has_pass_regs_ = true;
            Rasterizer::stage_regs = &pr;
            has_begin_pass_cmd = true;
            pass_depth_clear = (ph.pass_flags & 1u) != 0u;
            pass_stencil_clear = (ph.pass_flags & 2u) != 0u;

            if (r.vsm_blur_batcher) {
                if (r.vsm_blur_batcher->HasDeferredCopy()) [[unlikely]] {
                    r.FlushDeferredVsmCopy();
                }
                if (r.vsm_blur_batcher->HasPendingCopyBacks()) [[unlikely]] {
                    const auto& col0 = pr.color_buffers[0];
                    const bool is_vsm_target =
                        col0 && col0.GetDataFmt() == Gcn::DataFormat::Format16_16 &&
                        col0.GetNumberFmt() == Gcn::NumberFormat::Float;
                    if (!is_vsm_target) {
                        r.FlushVsmBlurCopyBacks(true);
                    }
                }
            }
            r.FlushDeferredBilateralCopy();
            if (r.HasPendingGbufMdi()) [[unlikely]] {
                (void)r.TryExecutePendingGbufMdiForCurrentDraw(pipeline);
            }
            if (r.HasClusteredLightPassEnabled()) [[unlikely]] {
                (void)r.TryExecuteClusteredLightCullForCurrentDraw(pipeline);
            }
            r.PrepareRenderState(pipeline);
            if (r.vsm_blur_batcher && r.vsm_blur_batcher->HasPendingCopyBacks() &&
                r.cb_descs[0].first) [[unlikely]] {
                const auto& cb0_range = r.cb_descs[0].second.view_info.range;
                if (r.vsm_blur_batcher->ConflictsWithCopyBack(
                        r.cb_descs[0].first, cb0_range.base.level, cb0_range.base.layer)) {
                    r.FlushVsmBlurCopyBacks();
                }
            }
            break;
        }
        case bb_native_stream::CmdOp::SetVertexBuffers: {
            std::memcpy(&vb_hdr, pay, sizeof(vb_hdr));
            has_vb_cmd = true;
            vb_indexed = (hdr.flags & bb_native_stream::kVbFlagIndexed) != 0u;
            vb_index32 = (hdr.flags & bb_native_stream::kVbFlagIndex32) != 0u;
            vb_prim_restart = (hdr.flags & bb_native_stream::kVbFlagPrimRestart) != 0u;
            const bool reuse_vs = (hdr.flags & bb_native_stream::kVbFlagReuseVsharps) != 0u;
            if (reuse_vs) {
                r.packet_vsharps = {r.stage_b_last_vsharps.data(), vb_hdr.num_vbs};
                r.packet_vsharps_hash =
                    (vb_hdr.num_vbs == last_vsharps_count_) ? last_vsharps_hash_ : 0u;
            } else {
                const auto* vs_in = reinterpret_cast<const Gcn::Buffer*>(pay + 6u);
                if (vb_hdr.num_vbs > 0u && vb_hdr.num_vbs <= r.stage_b_last_vsharps.size()) {
                    std::memcpy(r.stage_b_last_vsharps.data(), vs_in,
                                vb_hdr.num_vbs * sizeof(Gcn::Buffer));
                    r.packet_vsharps = {r.stage_b_last_vsharps.data(), vb_hdr.num_vbs};
                } else {
                    r.packet_vsharps = {vs_in, vb_hdr.num_vbs};
                }
                r.packet_vsharps_hash = 0u;
                last_vsharps_hash_ = 0u;
                last_vsharps_count_ = 0u;
            }
            break;
        }
        case bb_native_stream::CmdOp::BindStageResources: {
            if (!pipeline) [[unlikely]] {
                if (has_begin_pass_cmd || !r.bound_images.empty()) {
                    r.ResetBindings(false);
                }
                ++total_.stream_errors;
                return false;
            }
            bb_native_stream::BindStageResourcesHeader bh{};
            std::memcpy(&bh, pay, sizeof(bh));
            const u32* p = pay + 1u;
            const u32 num_ud = hdr.flags;

            // Advance `stage_cursor` to the next non-null stage in `pipe_stages`.
            const Shader::Info* stage = nullptr;
            while (stage_cursor < pipe_stages.size()) {
                if (pipe_stages[stage_cursor]) {
                    stage = pipe_stages[stage_cursor++];
                    break;
                }
                ++stage_cursor;
            }
            if (!stage) [[unlikely]] {
                if (has_begin_pass_cmd || !r.bound_images.empty()) {
                    r.ResetBindings(false);
                }
                ++total_.stream_errors;
                return false;
            }

            // Stage-B 3D hardware occlusion culling right at VS `BindStageResources` — BEFORE
            // touching PS textures, vertex/index resolution, descriptors, or Vulkan draw emission.
            if (stage->sw_stage == Shader::SwStage::Vertex && (pipe_pay.pad & 4u) != 0u &&
                vb_indexed && has_vb_cmd && occ_handoff != Rasterizer::kOccNoProbe &&
                size_dwords >= 6u) {
                bb_native_stream::CmdHeader tail_hdr{};
                std::memcpy(&tail_hdr, stream + (size_dwords - 6u), sizeof(tail_hdr));
                if (tail_hdr.op == static_cast<u8>(bb_native_stream::CmdOp::DrawIndexed) &&
                    tail_hdr.size_dwords == 6u) {
                    bb_native_stream::DrawIndexedPayload tail_dp{};
                    std::memcpy(&tail_dp, stream + (size_dwords - 5u), sizeof(tail_dp));
                    const auto* vs_cbs_in =
                        reinterpret_cast<const bb_native_stream::NativeConstBinding*>(
                            p + num_ud + u32(bh.num_srvs) * 3u + u32(bh.num_samplers));
                    std::array<Rasterizer::NativeOccCbSlot, Shader::NUM_BUFFERS> occ_cbs{};
                    u32 occ_cb_count = 0u;
                    for (u32 i = 0u; i < bh.num_cbs && occ_cb_count < occ_cbs.size(); ++i) {
                        const auto& cb = vs_cbs_in[i];
                        if ((cb.flags & (bb_native_stream::kNativeCbFlagSpecialNull |
                                         bb_native_stream::kNativeCbFlagSpecialBind)) != 0u) {
                            continue;
                        }
                        occ_cbs[occ_cb_count++] = Rasterizer::NativeOccCbSlot{
                            .gpu_va = cb.gpu_va,
                            .byte_size = cb.byte_size,
                            .ring_offset = cb.ring_offset,
                            .ring_id = cb.ring_id,
                            .stride16 =
                                (cb.flags & bb_native_stream::kNativeCbFlagStride16) != 0u,
                        };
                    }
                    u16 probe_entry = Rasterizer::kOccNoProbe;
                    const bool occluded = r.EvalNativeSceneOcclusion(
                        pipeline, vb_hdr.index_va, tail_dp.index_count,
                        std::max<u32>(1u, tail_dp.instance_count),
                        static_cast<u32>(tail_dp.vertex_offset), tail_dp.first_instance,
                        r.packet_vsharps, r.packet_vsharps_hash, {occ_cbs.data(), occ_cb_count},
                        occ_handoff, /*allow_skip=*/!has_begin_pass_cmd, probe_entry);
                    if (r.packet_vsharps_hash != 0u && vb_hdr.num_vbs > 0u &&
                        vb_hdr.num_vbs <= r.stage_b_last_vsharps.size()) {
                        last_vsharps_hash_ = r.packet_vsharps_hash;
                        last_vsharps_count_ = vb_hdr.num_vbs;
                    }
                    if (occluded) {
                        deferred_dyn_flags_ |= dyn_flags;
                        r.packet_vsharps = {};
                        return true;
                    }
                    occ_handoff = probe_entry;
                }
            }

            begin_resources();

            // 1. Inline scalar push user-data dwords (`PushData::ud_regs`).
            if (num_ud != 0u) {
                std::memcpy(&r.push_data.ud_regs[binding.user_data], p, num_ud * sizeof(u32));
                binding.user_data += num_ud;
                p += num_ud;
            }

            // Pointers to SRV, Sampler, and CB slices in the stream.
            const auto* srv_ptr = reinterpret_cast<const bb_native_stream::NativeSrvBinding*>(p);
            if (stage->sw_stage == Shader::SwStage::Fragment && bh.num_srvs != 0u) {
                ps_first_srv_dw7 = srv_ptr[0].dw7_tag;
            }
            p += u32(bh.num_srvs) * 3u;
            const u32* smp_ptr = p;
            p += u32(bh.num_samplers);
            const auto* cb_ptr = reinterpret_cast<const bb_native_stream::NativeConstBinding*>(p);

            // Software-prefetch native SRV fast-cache lines while CB binding runs (~100-200 cycles)
            // so random 16-bit UID lookups hit L1 on small-L3 CPUs (6c i5-8400, Steam Deck).
            if (bh.num_srvs != 0u && r.native_srv_fast_cache) [[likely]] {
                const u32 pf_cnt = std::min<u32>(bh.num_srvs, 8u);
                for (u32 k = 0; k < pf_cnt; ++k) {
                    const u16 uid = static_cast<u16>(srv_ptr[k].dw7_tag & 0xFFFFu);
                    if (uid != 0u) {
                        __builtin_prefetch(&r.native_srv_fast_cache[uid], 0, 3);
                    }
                }
            }

            // 2. Bind Buffers FIRST (exact Vulkan descriptor order: [buffers][images][samplers]).
            if (bh.num_cbs != 0u) {
                BB_SECTION(BindBuffers);
                if (r.direct_buffers.NeedsProcessEvents(r.scheduler.IsRendering())) [[unlikely]] {
                    r.direct_buffers.ProcessEvents(r.memory);
                }
                const bool track_vs_motion =
                    r.motion_draw && stage->sw_stage == Shader::SwStage::Vertex &&
                    r.object_motion && r.object_motion->Enabled();
                const u32* const motion_hash_trailer =
                    reinterpret_cast<const u32*>(cb_ptr + bh.num_cbs);
                u32 mhash_cursor = 0u;
                for (u32 i = 0; i < bh.num_cbs; ++i) {
                    const auto& cb = cb_ptr[i];
                    const bool has_mhash_slot =
                        (cb.flags & bb_native_stream::kNativeCbFlagMotionHash) != 0u;
                    const u32 mhash_slot = mhash_cursor;
                    if (has_mhash_slot) {
                        ++mhash_cursor;
                    }
                    const auto& desc = stage->buffers[cb.slot];
                    if ((cb.flags & bb_native_stream::kNativeCbFlagSpecialNull) != 0u) {
                        r.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                    } else if ((cb.flags & bb_native_stream::kNativeCbFlagSpecialBind) != 0u) {
                        r.BindSpecialBuffer(desc, *stage, binding.buffer, buf_alignment);
                    } else if (cb.ring_id != 0xFFu &&
                               cb.ring_offset < bb_native_stream::kNativeRingPending) [[likely]] {
                        ++total_.cb_ring_hits;
                        ++window_.cb_ring_hits;
                        if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                            BbCp::Diagnostics::NoteStageBBufAudit(0u, cb.byte_size);
                        }
                        if (!desc.IsSpecial()) {
                            if (cb.byte_size == 864u && r.gbuffer_draw &&
                                !r.camera_motion->PassHasCamera() &&
                                r.camera_motion->WantsPassCamera()) {
                                if (cb.gpu_va != 0 &&
                                    !r.buffer_cache.IsConstRamRange(cb.gpu_va, 864u) &&
                                    r.memory->ClampRangeSize(cb.gpu_va, 864u) == 864u) {
                                    r.camera_motion->OnConstants(
                                        reinterpret_cast<const float*>(cb.gpu_va));
                                } else {
                                    const u8* ring_data =
                                        cb.ring_id == 0u
                                            ? r.constant_ring->Data(cb.ring_offset)
                                            : r.worker_rings[cb.ring_id - 1u]->Data(cb.ring_offset);
                                    r.camera_motion->OnConstants(
                                        reinterpret_cast<const float*>(ring_data));
                                }
                            } else if (cb.byte_size == 864u && r.offscreen_gbuf_draw &&
                                       r.portrait_studio &&
                                       r.portrait_studio->NeedsChrMakeCameraConstants()) {
                                if (cb.gpu_va != 0 &&
                                    !r.buffer_cache.IsConstRamRange(cb.gpu_va, 864u) &&
                                    r.memory->ClampRangeSize(cb.gpu_va, 864u) == 864u) {
                                    r.portrait_studio->OnChrMakeCameraConstants(
                                        reinterpret_cast<const float*>(cb.gpu_va));
                                } else {
                                    const u8* ring_data =
                                        cb.ring_id == 0u
                                            ? r.constant_ring->Data(cb.ring_offset)
                                            : r.worker_rings[cb.ring_id - 1u]->Data(cb.ring_offset);
                                    r.portrait_studio->OnChrMakeCameraConstants(
                                        reinterpret_cast<const float*>(ring_data));
                                }
                            }
                            if (track_vs_motion &&
                                (cb.flags & bb_native_stream::kNativeCbFlagStride16) != 0u) {
                                const auto role = Motion::ClassifyBuffer(cb.byte_size);
                                if (role == Motion::BufferRole::Skeleton) {
                                    motion_gated = false;
                                } else if (role == Motion::BufferRole::SmallSkeleton &&
                                           motion_gated) {
                                    // Consume the Stage-A / ResolveWorker precomputed hash from
                                    // cacheable guest RAM — NEVER read write-combined ConstantRing
                                    // PCIe BAR VRAM on the CPU!
                                    if (has_mhash_slot &&
                                        (cb.flags & bb_native_stream::kNativeCbFlagMotionHashValid) !=
                                            0u) [[likely]] {
                                        u64 cb_hash = 0ull;
                                        std::memcpy(&cb_hash,
                                                    motion_hash_trailer + mhash_slot * 2u,
                                                    sizeof(cb_hash));
                                        Motion::FoldSmallSkeletonHash(motion_palette,
                                                                      has_motion_palette, cb_hash);
                                    } else if (cb.gpu_va != 0u &&
                                               !r.buffer_cache.IsConstRamRange(cb.gpu_va,
                                                                               cb.byte_size) &&
                                               r.memory->ClampRangeSize(cb.gpu_va, cb.byte_size) ==
                                                   cb.byte_size) {
                                        const u64 cb_hash = XXH3_64bits(
                                            reinterpret_cast<const void*>(cb.gpu_va), cb.byte_size);
                                        Motion::FoldSmallSkeletonHash(motion_palette,
                                                                      has_motion_palette, cb_hash);
                                    }
                                }
                            }
                            r.push_data.AddOffset(binding.buffer, 0u);
                        }
                        r.buffer_infos.emplace_back(r.RingHandle(cb.ring_id), cb.ring_offset,
                                                    cb.byte_size);
                    } else {
                        ++total_.cb_direct_hits;
                        ++window_.cb_direct_hits;
                        if (cb.ring_offset >= bb_native_stream::kNativeRingPending &&
                            cb.ring_id != 0xFFu && BbCp::Diagnostics::DcbStatsEnabled())
                            [[unlikely]] {
                            BbCp::Diagnostics::NoteStageBBufAudit(1u, cb.byte_size);
                        }
                        if (track_vs_motion && !desc.IsSpecial() &&
                            (cb.flags & bb_native_stream::kNativeCbFlagStride16) != 0u) {
                            const auto role = Motion::ClassifyBuffer(cb.byte_size);
                            if (role == Motion::BufferRole::Skeleton) {
                                motion_gated = false;
                            } else if (role == Motion::BufferRole::SmallSkeleton && motion_gated &&
                                       cb.gpu_va != 0u) {
                                const u8* pal_ptr =
                                    r.direct_buffers.TryGetCpuMirrorPtr(cb.gpu_va, cb.byte_size);
                                if (!pal_ptr &&
                                    !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(
                                        cb.gpu_va, cb.byte_size) &&
                                    r.memory->ClampRangeSize(cb.gpu_va, cb.byte_size) ==
                                        cb.byte_size) {
                                    pal_ptr = reinterpret_cast<const u8*>(cb.gpu_va);
                                }
                                if (pal_ptr) {
                                    Motion::FoldSmallSkeletonHash(
                                        motion_palette, has_motion_palette,
                                        XXH3_64bits(pal_ptr, cb.byte_size));
                                }
                            }
                        }
                        Gcn::Buffer synthetic{};
                        synthetic.base_address = cb.gpu_va;
                        synthetic.num_records = cb.byte_size;
                        synthetic.stride = 0u;
                        r.BindGuestBuffer(desc, synthetic, *stage, binding.buffer, r.push_data,
                                          buf_alignment);
                    }
                    r.set_writes[r.set_write_index++] = vk::WriteDescriptorSet{
                        .dstBinding = binding.unified++,
                        .dstArrayElement = 0,
                        .descriptorCount = 1,
                        .descriptorType = vk::DescriptorType::eStorageBuffer,
                        .pBufferInfo = &r.buffer_infos.back(),
                    };
                    ++binding.buffer;
                }
            }

            // 3. Bind SRVs & Samplers directly by NativeSrvUid / NativeSamplerUid.
            if (bh.num_srvs != 0u || bh.num_samplers != 0u) {
                u32 srv_fast = 0u, srv_slow = 0u, smp_fast = 0u, smp_slow = 0u, srv_miss = 0u;
                r.BindNativeTextures(
                    *stage, {srv_ptr, bh.num_srvs}, {smp_ptr, bh.num_samplers},
                    cur_dyn_.ta_bc_base, binding, r.set_write_index, r.needs_barrier,
                    srv_fast, srv_slow, smp_fast, smp_slow, &srv_miss,
                    pipeline->StagePureCubeSamplerMask(stage->sw_stage));
                total_.srv_fast_hits += srv_fast;
                window_.srv_fast_hits += srv_fast;
                total_.srv_slow_hits += srv_slow;
                window_.srv_slow_hits += srv_slow;
                total_.smp_fast_hits += smp_fast;
                window_.smp_fast_hits += smp_fast;
                total_.smp_slow_hits += smp_slow;
                window_.smp_slow_hits += smp_slow;
                total_.srv_uid_misses += srv_miss;
                window_.srv_uid_misses += srv_miss;
            }
            break;
        }
        case bb_native_stream::CmdOp::DrawIndexed:
        case bb_native_stream::CmdOp::DrawAuto: {
            if (!pipeline) [[unlikely]] {
                ++total_.stream_errors;
                return false;
            }
            begin_resources();
            const bool is_indexed = (op == bb_native_stream::CmdOp::DrawIndexed);
            u32 num_indices = 0u;
            u32 num_instances = 1u;
            u32 first_vertex = 0u;
            u32 first_instance = 0u;
            if (is_indexed) {
                bb_native_stream::DrawIndexedPayload dp{};
                std::memcpy(&dp, pay, sizeof(dp));
                num_indices = dp.index_count;
                num_instances = dp.instance_count;
                first_vertex = static_cast<u32>(dp.vertex_offset);
                first_instance = dp.first_instance;
            } else {
                bb_native_stream::DrawAutoPayload dp{};
                std::memcpy(&dp, pay, sizeof(dp));
                num_indices = dp.vertex_count;
                num_instances = dp.instance_count;
                first_vertex = dp.first_vertex;
                first_instance = dp.first_instance;
            }

            // Pass start (`BeginRenderPass`) or steady-pass (`begin_memo` fast path).
            if (r.HasPendingCmbAlbedo()) [[unlikely]] {
                r.CheckPendingCmbAlbedoForActiveDraw();
            }
            RenderState pass_state{};
            bool will_begin_pass = false;
            const auto& gkey = pipeline->GetGraphicsKey();
            if (has_begin_pass_cmd) [[unlikely]] {
                pass_state = r.BeginRendering(pipeline);
                will_begin_pass = !r.last_begin_memo_hit && r.scheduler.WillBeginRendering(pass_state);
                if (pass_regs_) {
                    // Never re-trigger one-shot depth/stencil clears if a later draw in the same
                    // pass invokes a mid-pass `BeginRendering` recovery.
                    pass_regs_->depth_render_control.depth_clear_enable = 0u;
                    pass_regs_->depth_render_control.stencil_clear_enable = 0u;
                }
            } else {
                if (r.vsm_blur_batcher) {
                    if (r.vsm_blur_batcher->HasDeferredCopy()) [[unlikely]] {
                        r.FlushDeferredVsmCopy();
                    }
                    if (r.vsm_blur_batcher->HasPendingCopyBacks()) [[unlikely]] {
                        const bool is_vsm_target =
                            r.cb_descs[0].first &&
                            r.texture_cache.GetImageUntouched(r.cb_descs[0].first)
                                    .info.pixel_format == vk::Format::eR16G16Sfloat;
                        if (!is_vsm_target) {
                            r.FlushVsmBlurCopyBacks(true);
                        }
                    }
                }
                r.FlushDeferredBilateralCopy();
                if (r.HasPendingGbufMdi()) [[unlikely]] {
                    const Gcn::Regs* const prev_regs = Rasterizer::stage_regs;
                    Rasterizer::stage_regs =
                        (has_pass_regs_ && pass_regs_) ? pass_regs_.get() : &r.pipe_regs;
                    const bool gbuf_ran = r.TryExecutePendingGbufMdiForCurrentDraw(pipeline);
                    Rasterizer::stage_regs = prev_regs;
                    if (gbuf_ran) {
                        if (!pass_guard.active) {
                            pass_guard.active = true;
                            pass_guard.prev_stage_regs = Rasterizer::stage_regs;
                            pass_guard.prev_cb_ext = r.pipe_cb_extent;
                            pass_guard.prev_cb_uid = r.pipe_cb_uid;
                            pass_guard.prev_db_ext = r.pipe_db_extent;
                            pass_guard.prev_db_uid = r.pipe_db_uid;
                        }
                        if (has_pass_regs_ && pass_regs_) {
                            r.pipe_cb_extent = last_pass_cb_ext_;
                            r.pipe_cb_uid = last_pass_cb_uid_;
                            r.pipe_db_extent = last_pass_db_ext_;
                            r.pipe_db_uid = last_pass_db_uid_;
                            Rasterizer::stage_regs = pass_regs_.get();
                        } else {
                            Rasterizer::stage_regs = &r.pipe_regs;
                        }
                        r.PrepareRenderState(pipeline);
                    }
                }
                if (r.HasClusteredLightPassEnabled()) [[unlikely]] {
                    const Gcn::Regs* const prev_regs = Rasterizer::stage_regs;
                    Rasterizer::stage_regs =
                        (has_pass_regs_ && pass_regs_) ? pass_regs_.get() : &r.pipe_regs;
                    const bool cl_ran = r.TryExecuteClusteredLightCullForCurrentDraw(pipeline);
                    Rasterizer::stage_regs = prev_regs;
                    if (cl_ran) {
                        if (!pass_guard.active) {
                            pass_guard.active = true;
                            pass_guard.prev_stage_regs = Rasterizer::stage_regs;
                            pass_guard.prev_cb_ext = r.pipe_cb_extent;
                            pass_guard.prev_cb_uid = r.pipe_cb_uid;
                            pass_guard.prev_db_ext = r.pipe_db_extent;
                            pass_guard.prev_db_uid = r.pipe_db_uid;
                        }
                        if (has_pass_regs_ && pass_regs_) {
                            r.pipe_cb_extent = last_pass_cb_ext_;
                            r.pipe_cb_uid = last_pass_cb_uid_;
                            r.pipe_db_extent = last_pass_db_ext_;
                            r.pipe_db_uid = last_pass_db_uid_;
                            Rasterizer::stage_regs = pass_regs_.get();
                        } else {
                            Rasterizer::stage_regs = &r.pipe_regs;
                        }
                        r.PrepareRenderState(pipeline);
                    }
                }
                if (r.upscaler->Enabled() && r.db_desc.first &&
                    r.db_desc.first == r.camera_motion->Depth() && r.cb_descs[0].first &&
                    r.texture_cache.IsImageLive(r.cb_descs[0].first) &&
                    r.texture_cache.IsImageLive(r.db_desc.first) &&
                    std::popcount(gkey.mrt_mask) <= 2) {
                    const auto& color = r.texture_cache.GetImage(r.cb_descs[0].first);
                    const auto& depth = r.texture_cache.GetImage(r.db_desc.first);
                    if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                        color.info.size.width == depth.info.size.width &&
                        color.info.size.height == depth.info.size.height) {
                        r.upscaler->OnSceneColor(r.cb_descs[0].first);
                        const auto* cds = DirectStates::GetCompiledDepthStencilDyn(pipe_pay.ds_id);
                        const bool dw = cds ? cds->depth_write_enable : false;
                        const auto* vs_st = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
                        const bool is_vfx_vs =
                            vs_st && Rasterizer::IsSceneVfxOrDistortionVs(vs_st->pgm_hash);
                        if (gkey.blend_controls[0].enable && !dw &&
                            (num_indices == 0u || num_indices > 6u || num_instances > 1u ||
                             is_vfx_vs)) {
                            if (r.upscaler->OnBlendedSceneDraw()) {
                                r.begin_memo.valid = false;
                                r.last_begin_memo_hit = false;
                            }
                        } else if (!BbSettings::NativePostFxActive() && !is_vfx_vs &&
                                   num_indices > 0u && num_indices <= 6u && num_instances <= 1u) {
                            if (r.upscaler->OnSceneComposite()) {
                                r.begin_memo.valid = false;
                                r.last_begin_memo_hit = false;
                            }
                        }
                    }
                }
                // Detect mid-pass color/depth feedback loop (`img.binding.is_bound`), image rebind
                // (`img.binding.needs_rebind`), external `EndRendering` (e.g. `OnBlendedSceneDraw`
                // transitioning scene color to `eTransferSrcOptimal`), or cleared `begin_memo` /
                // feedback-loop exit so `BeginRendering` restores attachment layouts cleanly.
                bool need_prepare_targets = r.target_unregistered_mid_pass;
                bool need_mid_pass_begin = need_prepare_targets || !r.begin_memo.valid ||
                                           r.attachment_feedback_loop ||
                                           !r.scheduler.IsRenderingWith(r.begin_memo.state);
                if (!need_prepare_targets) {
                    for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                        if (const auto cid = r.cb_descs[c].first) {
                            if (!r.texture_cache.IsImageLive(cid)) [[unlikely]] {
                                need_prepare_targets = true;
                                need_mid_pass_begin = true;
                                break;
                            }
                            const auto& cimg = r.texture_cache.GetImageUntouched(cid);
                            if (cimg.binding.needs_rebind) [[unlikely]] {
                                need_prepare_targets = true;
                                need_mid_pass_begin = true;
                                break;
                            }
                            if (cimg.binding.is_bound) [[unlikely]] {
                                need_mid_pass_begin = true;
                            }
                        }
                    }
                }
                if (!need_prepare_targets && r.db_desc.first) {
                    if (!r.texture_cache.IsImageLive(r.db_desc.first)) [[unlikely]] {
                        need_prepare_targets = true;
                        need_mid_pass_begin = true;
                    } else {
                        const auto& dimg = r.texture_cache.GetImageUntouched(r.db_desc.first);
                        const Gcn::Regs* const ref_regs =
                            (has_pass_regs_ && pass_regs_) ? pass_regs_.get() : &r.pipe_regs;
                        const bool ro_depth = !r.db_desc.second.view_info.is_storage &&
                                              !(dimg.info.props.has_stencil &&
                                                ref_regs->WritesStencil());
                        if (dimg.binding.needs_rebind) [[unlikely]] {
                            need_prepare_targets = true;
                            need_mid_pass_begin = true;
                        } else if (dimg.binding.is_bound && !ro_depth) [[unlikely]] {
                            need_mid_pass_begin = true;
                        }
                    }
                }
                if (need_mid_pass_begin) [[unlikely]] {
                    if (!pass_guard.active) {
                        pass_guard.active = true;
                        pass_guard.prev_stage_regs = Rasterizer::stage_regs;
                        pass_guard.prev_cb_ext = r.pipe_cb_extent;
                        pass_guard.prev_cb_uid = r.pipe_cb_uid;
                        pass_guard.prev_db_ext = r.pipe_db_extent;
                        pass_guard.prev_db_uid = r.pipe_db_uid;
                    }
                    if (has_pass_regs_ && pass_regs_) {
                        r.pipe_cb_extent = last_pass_cb_ext_;
                        r.pipe_cb_uid = last_pass_cb_uid_;
                        r.pipe_db_extent = last_pass_db_ext_;
                        r.pipe_db_uid = last_pass_db_uid_;
                        Rasterizer::stage_regs = pass_regs_.get();
                    } else {
                        if (!pass_regs_) {
                            pass_regs_ = std::make_unique<Gcn::Regs>();
                        }
                        *pass_regs_ = r.pipe_regs;
                        pass_regs_->depth_render_control.depth_clear_enable = 0u;
                        pass_regs_->depth_render_control.stencil_clear_enable = 0u;
                        Rasterizer::stage_regs = pass_regs_.get();
                    }
                    has_begin_pass_cmd = true;
                    if (need_prepare_targets) {
                        r.PrepareRenderState(pipeline);
                    }
                    pass_state = r.BeginRendering(pipeline);
                    will_begin_pass =
                        !r.last_begin_memo_hit && r.scheduler.WillBeginRendering(pass_state);
                    ++total_.mid_pass_rebinds;
                    ++window_.mid_pass_rebinds;
                } else {
                    r.attachment_feedback_loop = false;
                    will_begin_pass =
                        r.needs_barrier || r.runtime.HasPendingBarriers() ||
                        (r.begin_memo.valid && !r.scheduler.IsRenderingWith(r.begin_memo.state));
                }
            }

            // Resolve vertex & index buffers directly from `SetVertexBuffers` (zero `Gcn::Regs`).
            if (has_vb_cmd) {
                const Rasterizer::DirectVertexDrawInfo dv_info{
                    .index_va = vb_hdr.index_va,
                    .num_indices = num_indices,
                    .num_instances = num_instances,
                    .first_vertex = first_vertex,
                    .first_instance = first_instance,
                    .prim_restart_idx = vb_hdr.prim_restart_idx,
                    .is_indexed = is_indexed,
                    .index16 = !vb_index32,
                    .prim_restart = vb_prim_restart,
                };
                r.ResolveVertexBuffersDirect(pipeline, vb_hdr.step_rate_0, vb_hdr.step_rate_1,
                                             &dv_info);
                if (r.packet_vsharps_hash != 0u && vb_hdr.num_vbs > 0u &&
                    vb_hdr.num_vbs <= r.stage_b_last_vsharps.size()) {
                    last_vsharps_hash_ = r.packet_vsharps_hash;
                    last_vsharps_count_ = vb_hdr.num_vbs;
                }
                if (is_indexed) {
                    r.ResolveIndexBufferDirect(vb_hdr.index_va, !vb_index32, num_indices);
                }
            }

            const bool need_flush_barriers =
                r.needs_barrier || (will_begin_pass && r.runtime.HasPendingBarriers());
            if (will_begin_pass && HasPendingHleCopies()) [[unlikely]] {
                FlushPendingHleCopies(r);
            }
            if (need_flush_barriers) [[unlikely]] {
                if (r.scheduler.HasPendingReorderBuckets()) {
                    r.scheduler.FlushReorderBuckets();
                }
                r.runtime.FlushBarriers();
            }

            const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
            // Populate `PushData` scaling, Ultrawide `UiEdgeStretch`, and per-frame FX masks
            // cleanly without touching `Gcn::Regs` or `Shader::Info::ud_snapshots`.
            if (!has_begin_pass_cmd && r.begin_memo.valid) [[likely]] {
                r.push_data.scene_size = r.begin_memo.scene_size;
                r.target_scale = r.begin_memo.target_scale;
                r.in_csm_shadow_pass = r.begin_memo.in_csm_shadow_pass;
                r.ui_placement = r.begin_memo.ui_placement;
            }
            const auto saved_ui_placement = r.ui_placement;
            if (saved_ui_placement.edge_x != 0.0f && !gkey.motion_vectors) [[unlikely]] {
                const auto* crs = DirectStates::GetCompiledRasterDyn(pipe_pay.raster_id);
                const auto* cds = DirectStates::GetCompiledDepthStencilDyn(pipe_pay.ds_id);
                const bool clip_dis = (crs && (crs->vp_flags & 1u) != 0u);
                const bool st_active =
                    (cds && cds->stencil_enable && ((pipe_pay.pad & 2u) != 0u));
                if (!clip_dis && !st_active) {
                    bool big_tex = false;
                    bool full_band = (ps_first_srv_dw7 == 0u);
                    if (ps_first_srv_dw7 != 0u) {
                        const u16 uid = static_cast<u16>(ps_first_srv_dw7 & 0xFFFFu);
                        const u8 gen8 = static_cast<u8>((ps_first_srv_dw7 >> 16) & 0xFFu);
                        Gcn::Image tsharp{};
                        if ((ps_first_srv_dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic &&
                            VideoCore::DirectTextures::ReadNativeSrvByUid(uid, gen8, tsharp)) {
                            const u32 tw = u32(tsharp.width) + 1u;
                            const u32 th = u32(tsharp.height) + 1u;
                            big_tex = UiComposition::SkipEdgeStretchForTexture(tw, th);
                            full_band = UiComposition::IsUiBackdropGradientTexture(tw, th);
                        }
                    }
                    if (!big_tex) {
                        r.push_data.motion_param = UiComposition::EdgeParam(
                            saved_ui_placement.edge_x, saved_ui_placement.edge_y,
                            cur_dyn_.vp_yscale > 0.0f, full_band);
                    }
                }
            }
            r.ui_placement = {};
            r.ScaleToTarget(pipeline);
            r.ui_placement = saved_ui_placement;

            // Per-object motion vectors for G-Buffer draws (`motion_draw && motion_geometry`)
            // directly from `SetVertexBuffers` + VS `NativeConstBinding` (zero `Gcn::Regs`).
            if (r.motion_draw && r.motion_geometry) {
                r.push_data.motion_param = 0;
                if (r.object_motion && r.object_motion->Enabled()) {
                    BB_SECTION(Motion);
                    const u32 index_size = vb_index32 ? 4u : 2u;
                    const VAddr index_address = is_indexed ? vb_hdr.index_va : 0u;
                    if (!motion_gated ||
                        r.object_motion->Moving({.shader = vs_info.pgm_hash,
                                                 .geometry = r.motion_geometry,
                                                 .indices = index_address,
                                                 .index_count = num_indices,
                                                 .instances = num_instances,
                                                 .first_instance = first_instance},
                                                motion_palette)) {
                        Motion::VertexRange range{first_vertex, num_indices};
                        u64 topology = 0;
                        if (is_indexed) {
                            range = {};
                            const u64 bytes = u64(num_indices) * index_size;
                            const u8* ib_data =
                                index_address
                                    ? r.direct_buffers.TryGetCpuMirrorPtr(index_address, bytes)
                                    : nullptr;
                            if (!ib_data && index_address &&
                                !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(index_address,
                                                                                    bytes) &&
                                r.memory->ClampRangeSize(index_address, bytes) == bytes) {
                                ib_data = reinterpret_cast<const u8*>(index_address);
                            }
                            if (ib_data) {
                                const auto scanned = r.object_motion->IndexRange(
                                    {index_address, num_indices, index_size, s32(first_vertex),
                                     vb_prim_restart},
                                    [&] {
                                        const auto scan_range =
                                            index_size == 2u
                                                ? Motion::IndexedRange(
                                                      std::span(
                                                          reinterpret_cast<const u16*>(ib_data),
                                                          num_indices),
                                                      s32(first_vertex), vb_prim_restart)
                                                : Motion::IndexedRange(
                                                      std::span(
                                                          reinterpret_cast<const u32*>(ib_data),
                                                          num_indices),
                                                      s32(first_vertex), vb_prim_restart);
                                        return Motion::IndexRangeCache::Result{
                                            scan_range, XXH3_64bits(ib_data, bytes)};
                                    });
                                range = scanned.range;
                                topology = scanned.topology;
                            }
                        }
                        r.push_data.motion_param = r.object_motion->PrepareDraw({
                            .shader = vs_info.pgm_hash,
                            .geometry = r.motion_geometry,
                            .indices = index_address,
                            .topology = topology,
                            .index_count = num_indices,
                            .instances = num_instances,
                            .first_instance = first_instance,
                            .vertices = range,
                        });
                    }
                }
            }

            const bool jitter_eligible =
                vs_info.pgm_hash != 0x000000008747a367ULL &&
                (num_indices > 6u || num_instances > 1u);
            r.draw_jitter = {};
            if (jitter_eligible && r.db_desc.first) {
                if (r.upscaler->Enabled() && r.db_desc.first == r.camera_motion->Depth()) {
                    r.draw_jitter = r.upscaler->Jitter();
                } else if (r.portrait_studio) {
                    r.draw_jitter = r.portrait_studio->JitterForDepth(r.db_desc.first);
                }
            }

            if (will_begin_pass || need_flush_barriers) [[unlikely]] {
                r.scheduler.GetDynamicState().InvalidateViewports();
                if (!has_begin_pass_cmd) {
                    ++total_.mid_pass_rebinds;
                    ++window_.mid_pass_rebinds;
                }
            }

            const RenderState* active_state = nullptr;
            bool will_begin_now = false;
            if (has_begin_pass_cmd) [[unlikely]] {
                active_state = &pass_state;
                will_begin_now = will_begin_pass || need_flush_barriers ||
                                 !r.scheduler.IsRenderingWith(pass_state);
            } else if (r.begin_memo.valid) [[likely]] {
                active_state = &r.begin_memo.state;
                will_begin_now = (will_begin_pass || need_flush_barriers);
            }
            const auto ds_layout =
                (active_state && active_state->depth_stencil_attachment.image_view)
                    ? active_state->depth_stencil_attachment.image_layout
                    : vk::ImageLayout::eUndefined;
            const bool pass_depth_ro =
                ds_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                ds_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal ||
                ds_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
            const bool pass_stencil_ro =
                ds_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                ds_layout == vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal ||
                ds_layout == vk::ImageLayout::eStencilReadOnlyOptimal;

            const bool depth_valid = (pipe_pay.pad & 1u) != 0u;
            const bool stencil_valid = (pipe_pay.pad & 2u) != 0u;
            ApplyNativeDynamicState(
                r, pipeline, pipe_pay.raster_id, pipe_pay.ds_id,
                static_cast<Gcn::PrimitiveType>(pipe_pay.prim_type), is_indexed, vb_prim_restart,
                vb_hdr.prim_restart_idx, depth_valid, stencil_valid, pass_depth_clear,
                pass_stencil_clear, pass_depth_ro, pass_stencil_ro, dyn_flags);
            deferred_dyn_flags_ = 0u;
            bool csm_norm_flushed = false;
            const bool use_csm_norm =
                (active_state != nullptr) &&
                r.PrepareCsmNormalShadow(pipeline, *active_state, csm_norm_flushed);
            if (active_state != nullptr && !use_csm_norm) {
                (void)r.PrepareClusteredRtLocalShadows(pipeline, *active_state, csm_norm_flushed);
            }
            if (csm_norm_flushed) {
                will_begin_now = true;
            }
            if (active_state && GpuProfiler::IsHudOrProfilerActive()) [[unlikely]] {
                r.MarkPassDirect(pipeline, *active_state, will_begin_now, num_indices,
                                 std::max<u32>(1u, num_instances));
            }
            if (active_state && will_begin_now) [[unlikely]] {
                r.scheduler.BeginRendering(*active_state, 0u);
                if (r.begin_memo.valid) {
                    r.begin_memo.cmd_epoch = r.scheduler.DescriptorStateEpoch();
                }
            } else if (has_begin_pass_cmd && r.begin_memo.valid) [[unlikely]] {
                r.begin_memo.cmd_epoch = r.scheduler.DescriptorStateEpoch();
            }

            const bool drew_csm_norm =
                use_csm_norm && r.DrawCsmNormalShadow(pipeline, *active_state);
            if (drew_csm_norm) [[unlikely]] {
                // Replaced ps_f55643de in-place with Smooth Normal-Offset CSM pass (includes CsmDynamicAtlas).
            } else {
            // Emit vertex & index buffers, push descriptors, bind pipeline (deduped), draw!
            r.EmitVertexBuffers(pipeline->Handle());
            if (is_indexed) {
                BB_SECTION(BDrawEmit);
                r.EmitIndexBuffer();
            }
            {
                BB_SECTION(PipelineBind);
                pipeline->BindResources({r.set_writes.data(), r.set_write_index}, r.push_data,
                                        {r.image_infos.data(), r.image_infos.size()},
                                        {r.buffer_infos.data(), r.buffer_infos.size()}, true);
                r.SyncMotionSet1Binding(pipeline);
            }
            {
                BB_SECTION(BDrawEmit);
                if (!r.ShouldSkipClusteredLegacyLightAccDraw(pipeline, active_state) &&
                    !r.CheckDebugDrawBisect(pipeline, active_state, num_indices, num_instances,
                                            is_indexed, is_indexed ? vb_hdr.index_va : 0u,
                                            vb_index32, first_vertex)) [[likely]] {
                const vk::Pipeline handle = pipeline->Handle();
                const u64 cur_epoch = r.scheduler.DescriptorStateEpoch();
                const bool need_bind_pipeline =
                    (r.bound_graphics_epoch != cur_epoch) || (r.bound_graphics_pipeline != handle);
                r.bound_graphics_pipeline = handle;
                r.bound_graphics_epoch = cur_epoch;
                vk::QueryPool occ_pool{};
                u32 q_slot = 0u;
                const bool has_occ_query =
                    is_indexed && r.TryAllocateSceneOccQuery(occ_handoff, occ_pool, q_slot);
                const bool dbg_twosided =
                    BbDrawBisect::g_last_draw_twosided.load(std::memory_order_relaxed);
                BbDrawBisect::TorchHandleOverlay torch_ov{};
                const bool has_torch_ov =
                    is_indexed && !dbg_twosided && active_state &&
                    BbDrawBisect::LookupTorchHandleLocalShadowOverlay(
                        active_state->width, active_state->height,
                        active_state->depth_stencil_attachment.has_depth, num_indices, torch_ov);
                const vk::CullModeFlags dbg_restore_cull =
                    (dbg_twosided || has_torch_ov)
                        ? r.scheduler.GetDynamicState().CurrentCullMode()
                        : vk::CullModeFlags{};
                const bool dbg_toggle_cull =
                    dbg_twosided && (dbg_restore_cull != vk::CullModeFlagBits::eNone);
                if (dbg_toggle_cull) [[unlikely]] {
                    r.scheduler.Record([](vk::CommandBuffer cmdbuf) {
                        cmdbuf.setCullMode(vk::CullModeFlagBits::eNone);
                    });
                }
                if (is_indexed) {
                    if (has_occ_query) {
                        r.scheduler.Record([handle, need_bind_pipeline, occ_pool, q_slot,
                                            num_indices, num_instances, first_vertex,
                                            first_instance](vk::CommandBuffer cmdbuf) {
                            if (need_bind_pipeline) {
                                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                            }
                            cmdbuf.beginQuery(occ_pool, q_slot, {});
                            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                               first_instance);
                            cmdbuf.endQuery(occ_pool, q_slot);
                        });
                    } else if (need_bind_pipeline) {
                        r.scheduler.Record([handle, num_indices, num_instances, first_vertex,
                                            first_instance](vk::CommandBuffer cmdbuf) {
                            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                               first_instance);
                        });
                    } else {
                        r.scheduler.Record([num_indices, num_instances, first_vertex,
                                            first_instance](vk::CommandBuffer cmdbuf) {
                            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                               first_instance);
                        });
                    }
                } else {
                    if (need_bind_pipeline) {
                        r.scheduler.Record([handle, num_indices, num_instances, first_vertex,
                                            first_instance](vk::CommandBuffer cmdbuf) {
                            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
                        });
                    } else {
                        r.scheduler.Record([num_indices, num_instances, first_vertex,
                                            first_instance](vk::CommandBuffer cmdbuf) {
                            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
                        });
                    }
                }
                if (has_torch_ov && dbg_restore_cull != vk::CullModeFlagBits::eNone) [[unlikely]] {
                    r.scheduler.Record([torch_ov, num_instances, first_vertex, first_instance,
                                        dbg_restore_cull](vk::CommandBuffer cmdbuf) {
                        cmdbuf.setCullMode(vk::CullModeFlagBits::eNone);
                        cmdbuf.drawIndexed(torch_ov.count0, num_instances, torch_ov.first0,
                                           s32(first_vertex), first_instance);
                        cmdbuf.drawIndexed(torch_ov.count1, num_instances, torch_ov.first1,
                                           s32(first_vertex), first_instance);
                        cmdbuf.setCullMode(dbg_restore_cull);
                    });
                }
                if (dbg_toggle_cull) [[unlikely]] {
                    r.scheduler.Record([dbg_restore_cull](vk::CommandBuffer cmdbuf) {
                        cmdbuf.setCullMode(dbg_restore_cull);
                    });
                }
                }
            }
            }

            if (const auto* post_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
                post_ps && active_state) {
                if (post_ps->pgm_hash == 0x00000000f55643deULL) [[unlikely]] {
                    if (!drew_csm_norm && r.runtime.CsmDynamicOverlayReady()) {
                        r.DrawCsmDynamicOverlay(pipeline, *active_state);
                    }
                    r.MaybeCaptureVolFogCsmInputs(pipeline, *active_state);
                } else if (post_ps->pgm_hash == 0x00000000d92266b9ULL) [[unlikely]] {
                    r.MaybeCaptureVolFogDirLightInputs(pipeline, *active_state);
                    if (BbDrawBisect::g_gbuf_rt_cmp_active.load(std::memory_order_relaxed))
                        [[unlikely]] {
                        r.MaybeCaptureGbufRtCompare(pipeline, *active_state);
                        r.native_stage_a_pass.valid = false;
                        r.native_stage_a_pass.has_dyn = false;
                    }
                } else if (post_ps->pgm_hash == 0x000000003fe9e964ULL) [[unlikely]] {
                    r.MaybeCaptureNativeSsrInputs(pipeline, *active_state);
                }
            }

            {
                BB_SECTION(Kick);
                r.ResetBindings(false);
                r.scheduler.KickRecordingBatched();
            }
            drew = true;
            ++total_.native_draws;
            ++window_.native_draws;
            BbStats::native_stream_draws.fetch_add(1u, std::memory_order_relaxed);
            break;
        }
        default:
            break;
        }
    }

    MaybeLogAudit();
    return drew;
}

bool NativeStreamConsumer::ExecuteDirectDraw(
    Rasterizer& r, const GraphicsPipeline* pipeline, const PreparedDraw* /*used_prepared*/,
    bool is_indexed, u32 index_offset, const BatchedLightDrawOverride* batch_override,
    u16 occ_handoff) noexcept {
    if (!bb_native_stream::Enabled() || pipeline == nullptr) {
        return false;
    }
    const bool log_rej = BbCp::Diagnostics::DcbStatsEnabled();
    auto note_rej = [&](NativeStageAReject reason) noexcept {
        if (log_rej) [[unlikely]] {
            NoteStageAReject(reason);
        }
    };
    if (FrameCapture::Active() || Breadcrumbs::Enabled() || DynCheck::Enabled() ||
        BbCeStats::Enabled() || (r.occlusion && r.occlusion->Events() != 0) ||
        (batch_override != nullptr &&
         !bb_native_stream::SubEnabled(bb_native_stream::kNsBit_BatchOverride))) {
        note_rej(NativeStageAReject::PreGate);
        return false;
    }

    const u16 pso_id = pipeline->GetNativePsoId();
    const auto& regs = r.liverpool->regs;
    const auto& gkey = pipeline->GetGraphicsKey();
    const auto& ns = pipeline->GetNativeStreamMeta();
    const u64 ps_hash = ns.ps_hash;
    const bool allow_raw_intern =
        bb_native_stream::SubEnabled(bb_native_stream::kNsBit_RawPm4Intern);
    u16 n_rs_id = batch_override ? 0u : r.liverpool->direct_state.rs_id;
    u16 n_bs_id = batch_override ? 0u : r.liverpool->direct_state.bs_id;
    u16 n_ds_id = batch_override ? 0u : r.liverpool->direct_state.ds_id;
    if ((n_rs_id == 0u || n_bs_id == 0u || n_ds_id == 0u) && allow_raw_intern) [[unlikely]] {
        InternStateIdsFromRegs(regs, n_rs_id, n_bs_id, n_ds_id);
    }
    const auto cur_cmode = regs.color_control.mode;
    if (pso_id == 0u || n_rs_id == 0u || n_bs_id == 0u || n_ds_id == 0u) {
        note_rej(NativeStageAReject::PreGate);
        return false;
    }
    if ((ns.flags & GraphicsPipeline::NativeStreamMeta::kSpecialPs) != 0u) {
        note_rej(NativeStageAReject::SpecialPs);
        return false;
    }
    if ((ns.flags & GraphicsPipeline::NativeStreamMeta::kEligible) == 0u) [[unlikely]] {
        note_rej(static_cast<NativeStageAReject>(ns.reject_reason));
        return false;
    }
    if ((!regs.IsClipDisabled() && regs.viewports[0].xscale == 0.0f) ||
        regs.viewports[1].xscale != 0.0f || regs.clipper_control.user_clip_plane_enable != 0u) {
        note_rej(NativeStageAReject::ViewportClip);
        return false;
    }
    if (cur_cmode != Gcn::ColorControl::OperationMode::Normal &&
        cur_cmode != Gcn::ColorControl::OperationMode::Disable) {
        note_rej(NativeStageAReject::PassChange);
        return false;
    }

    const bool is_clear_draw = regs.depth_render_control.depth_clear_enable ||
                               regs.depth_render_control.stencil_clear_enable;
    const u64 cur_ns_epoch = r.liverpool->pso_non_shader_epoch;
    const bool steady_memo_on =
        bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SteadyPassMemo);
    u8 active_cb_mask = 0u;
    bool want_depth = false;
    bool want_cb0_hint = false;
    u64 cur_targets_sig = 0u;
    u32 cur_cb_mask = 0u;
    u32 cur_msaa = 0u;
    bool cur_dwrite = false;
    bool cur_wsten = false;
    bool cur_dvalid = false;
    bool cur_svalid = false;
    bool need_begin_pass = true;
    if (BbCpu2Opt::Enabled() && steady_memo_on && !batch_override && !is_clear_draw &&
        r.native_stage_a_pass.valid &&
        r.native_stage_a_pass.last_non_shader_epoch == cur_ns_epoch &&
        gkey.mrt_mask == r.native_stage_a_pass.mrt_mask &&
        r.liverpool->last_db_uid == r.native_stage_a_pass.db_uid &&
        r.liverpool->last_db_extent.raw == r.native_stage_a_pass.db_extent_raw &&
        r.liverpool->last_cb_uid == r.native_stage_a_pass.cb_uid &&
        std::memcmp(r.liverpool->last_cb_extent.data(),
                    r.native_stage_a_pass.cb_extent_raw.data(),
                    sizeof(r.native_stage_a_pass.cb_extent_raw)) == 0) [[likely]] {
        active_cb_mask = r.native_stage_a_pass.active_cb_mask;
        want_depth = r.native_stage_a_pass.want_depth;
        want_cb0_hint = r.native_stage_a_pass.want_cb0_hint;
        cur_targets_sig = r.native_stage_a_pass.targets_sig;
        cur_cb_mask = r.native_stage_a_pass.cb_mask;
        cur_msaa = r.native_stage_a_pass.msaa_samples;
        cur_dwrite = r.native_stage_a_pass.depth_write;
        cur_wsten = r.native_stage_a_pass.writes_stencil;
        cur_dvalid = r.native_stage_a_pass.depth_valid;
        cur_svalid = r.native_stage_a_pass.stencil_valid;
        need_begin_pass = false;
    } else {
        const bool skip_cb_bind = (cur_cmode == Gcn::ColorControl::OperationMode::Disable);
        const s32 num_cb_slots = std::bit_width(gkey.mrt_mask);
        if (!skip_cb_bind) {
            for (s32 cb = 0; cb < num_cb_slots; ++cb) {
                if ((gkey.mrt_mask & (1u << cb)) != 0u && regs.color_buffers[cb] &&
                    regs.color_target_mask.GetMask(cb) != 0u) {
                    active_cb_mask |= static_cast<u8>(1u << cb);
                }
            }
        }
        want_depth = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                     (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
        want_cb0_hint = (active_cb_mask == 0u) && want_depth && bool(regs.color_buffers[0]);
        cur_targets_sig = ComputeNativeTargetsSig(
            regs, r.liverpool->last_cb_extent.data(), r.liverpool->last_cb_uid.data(),
            r.liverpool->last_db_extent, r.liverpool->last_db_uid, active_cb_mask, want_depth,
            want_cb0_hint);
        cur_cb_mask = regs.color_target_mask.raw & regs.color_shader_mask.raw;
        cur_msaa = u32(regs.aa_config.msaa_num_samples);
        cur_dwrite =
            bool(regs.depth_control.depth_write_enable && !regs.depth_view.z_read_only);
        cur_wsten = regs.WritesStencil();
        cur_dvalid = regs.depth_buffer.DepthValid();
        cur_svalid = regs.depth_buffer.StencilValid();
        need_begin_pass =
            !steady_memo_on || !r.native_stage_a_pass.valid || is_clear_draw ||
            cur_cb_mask != r.native_stage_a_pass.cb_mask ||
            gkey.mrt_mask != r.native_stage_a_pass.mrt_mask ||
            u32(cur_cmode) != r.native_stage_a_pass.color_mode ||
            cur_msaa != r.native_stage_a_pass.msaa_samples ||
            cur_dwrite != r.native_stage_a_pass.depth_write ||
            cur_wsten != r.native_stage_a_pass.writes_stencil ||
            cur_dvalid != r.native_stage_a_pass.depth_valid ||
            cur_svalid != r.native_stage_a_pass.stencil_valid ||
            r.liverpool->last_cb_uid != r.native_stage_a_pass.cb_uid ||
            r.liverpool->last_db_uid != r.native_stage_a_pass.db_uid ||
            cur_targets_sig != r.native_stage_a_pass.targets_sig;
    }
    if (need_begin_pass && !bb_native_stream::SubEnabled(bb_native_stream::kNsBit_BeginRenderPass)) {
        note_rej(NativeStageAReject::PassChange);
        return false;
    }

    // O(1) active-stage binding using precomputed `GraphicsPipeline::NativeStreamMeta`.
    struct ActiveStageRef {
        const Shader::Info* info = nullptr;
        const BatchedLightStageOverride* ovr = nullptr;
        const u32* flat = nullptr;
        u32 flat_words = 0u;
    };
    const u32 num_active_stages = ns.num_active_stages;
    std::array<ActiveStageRef, Shader::Info::MaxUdSnapshots> active_stages{};
    const BatchedLightStageOverride* vs_ovr =
        (batch_override && ns.vs_slot < batch_override->stages.size())
            ? &batch_override->stages[ns.vs_slot]
            : nullptr;
    const size_t total_desc = ns.total_desc;
    for (u32 si = 0; si < num_active_stages; ++si) {
        const Shader::Info* stage = ns.active_stages[si];
        const auto* st_ovr = (batch_override && si < batch_override->stages.size())
                                 ? &batch_override->stages[si]
                                 : nullptr;
        const std::span<const u32> st_flat =
            st_ovr ? st_ovr->flattened_ud_buf : std::span<const u32>{stage->flattened_ud_buf};
        if (((ns.need_flat_mask >> si) & 1u) != 0u && st_flat.empty()) [[unlikely]] {
            note_rej(NativeStageAReject::StageMeta);
            return false;
        }
        active_stages[si] =
            ActiveStageRef{stage, st_ovr, st_flat.data(), static_cast<u32>(st_flat.size())};
    }

    // ---- Direct Vulkan Execution (ZERO stream packing, ZERO DrawPipe, ZERO Resolve0) ----
    BB_SECTION(DrawRecord);
    r.buffer_cache.NewPacket();
    r.needs_barrier = false;
    r.motion_draw = (gkey.motion_vectors != 0u);
    r.motion_geometry = 0u;

    if (r.HasPendingGbufMdi()) [[unlikely]] {
        if (r.TryExecutePendingGbufMdiForCurrentDraw(pipeline)) {
            need_begin_pass = true;
            has_dyn_ = false;
            last_unified_dyn_epoch_ = 0u;
        }
    }
    if (r.HasClusteredLightPassEnabled()) [[unlikely]] {
        if (r.TryExecuteClusteredLightCullForCurrentDraw(pipeline)) {
            need_begin_pass = true;
            has_dyn_ = false;
            last_unified_dyn_epoch_ = 0u;
        }
    }

    // 1. Dynamic state (1-cycle epoch fast-skip when regs & rs_id unchanged).
    const bool allow_dyn_delta =
        bb_native_stream::SubEnabled(bb_native_stream::kNsBit_DynDeltaSkip);
    const u64 cur_dyn_epoch = r.liverpool->dyn_reg_epoch;
    const bool dyn_fast_skip =
        allow_dyn_delta && !need_begin_pass && !batch_override && has_dyn_ &&
        last_unified_dyn_epoch_ == cur_dyn_epoch && last_unified_rs_id_ == n_rs_id;
    u8 dyn_flags = deferred_dyn_flags_;
    if (!dyn_fast_skip) {
        const auto next_dyn = ExtractNativeDynamicState(regs, n_rs_id);
        if (!allow_dyn_delta || need_begin_pass || !has_dyn_) {
            dyn_flags = 0xFFu;
        } else {
            if (std::memcmp(&next_dyn.vp_xscale, &cur_dyn_.vp_xscale, 6u * sizeof(float)) != 0) {
                dyn_flags |= bb_native_stream::kDynFlagViewport;
            }
            if (next_dyn.sc_left != cur_dyn_.sc_left || next_dyn.sc_top != cur_dyn_.sc_top ||
                next_dyn.sc_right != cur_dyn_.sc_right ||
                next_dyn.sc_bottom != cur_dyn_.sc_bottom) {
                dyn_flags |= bb_native_stream::kDynFlagScissor;
            }
            if (std::memcmp(next_dyn.blend_rgba, cur_dyn_.blend_rgba, sizeof(next_dyn.blend_rgba)) !=
                0) {
                dyn_flags |= bb_native_stream::kDynFlagBlendColor;
            }
            if (next_dyn.stencil_ref_front != cur_dyn_.stencil_ref_front ||
                next_dyn.stencil_ref_back != cur_dyn_.stencil_ref_back) {
                dyn_flags |= bb_native_stream::kDynFlagStencilRef;
            }
            if (std::memcmp(&next_dyn.depth_bias_const, &cur_dyn_.depth_bias_const,
                            3u * sizeof(float)) != 0) {
                dyn_flags |= bb_native_stream::kDynFlagDepthBias;
            }
            if (std::memcmp(&next_dyn.depth_bounds_min, &cur_dyn_.depth_bounds_min,
                            2u * sizeof(float)) != 0) {
                dyn_flags |= bb_native_stream::kDynFlagDepthBounds;
            }
            if (next_dyn.line_width != cur_dyn_.line_width) {
                dyn_flags |= bb_native_stream::kDynFlagLineWidth;
            }
            if (next_dyn.ta_bc_base != cur_dyn_.ta_bc_base) {
                dyn_flags |= bb_native_stream::kDynFlagBorderColor;
            }
        }
        cur_dyn_ = next_dyn;
        has_dyn_ = true;
        last_unified_dyn_epoch_ = batch_override ? 0u : cur_dyn_epoch;
        last_unified_rs_id_ = n_rs_id;
    }

    // 2. Render-pass prepare (~5% of draws) directly from live `r.liverpool->regs`.
    const bool pass_depth_clear = bool(regs.depth_render_control.depth_clear_enable);
    const bool pass_stencil_clear = bool(regs.depth_render_control.stencil_clear_enable);
    if (need_begin_pass) [[unlikely]] {
        if (r.vsm_blur_batcher) {
            if (r.vsm_blur_batcher->HasDeferredCopy()) [[unlikely]] {
                r.FlushDeferredVsmCopy();
            }
            if (r.vsm_blur_batcher->HasPendingCopyBacks()) [[unlikely]] {
                const auto& col0 = regs.color_buffers[0];
                const bool is_vsm_target =
                    col0 && col0.GetDataFmt() == Gcn::DataFormat::Format16_16 &&
                    col0.GetNumberFmt() == Gcn::NumberFormat::Float;
                if (!is_vsm_target) {
                    r.FlushVsmBlurCopyBacks(true);
                }
            }
        }
        r.FlushDeferredBilateralCopy();
        r.PrepareRenderState(pipeline);
        if (r.vsm_blur_batcher && r.vsm_blur_batcher->HasPendingCopyBacks() &&
            r.cb_descs[0].first) [[unlikely]] {
            const auto& cb0_range = r.cb_descs[0].second.view_info.range;
            if (r.vsm_blur_batcher->ConflictsWithCopyBack(
                    r.cb_descs[0].first, cb0_range.base.level, cb0_range.base.layer)) {
                r.FlushVsmBlurCopyBacks();
            }
        }
    }

    // 2b. Unified 2-pipeline 3D hardware occlusion culling BEFORE ConstantRing & DirectTextures.
    // Guest CB 0..5 are always 0x3fu; ObjectMotion attaches synthetic MRT 7 (1<<7 = 0x80 -> 0xBFu).
    constexpr u32 kMotionMrtMask = 0x3fu | (1u << Shader::MotionVectors::Output);
    const u32 occ_exp_mrt = gkey.motion_vectors ? kMotionMrtMask : 0x3fu;
    if (is_indexed && !batch_override && regs.num_indices >= 72u &&
        active_cb_mask == 0x3fu && occ_handoff != Rasterizer::kOccNoProbe &&
        ns.vs_slot < num_active_stages &&
        Rasterizer::IsSafeOpaqueGBufferDrawForOcc(regs, gkey.mrt_mask, occ_exp_mrt)) {
        const auto& vs_ref = active_stages[ns.vs_slot];
        const auto& vs_st = *vs_ref.info;
        const auto& fetch_occ = pipeline->GetFetchShader();
        boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS> occ_local_vs;
        std::span<const Gcn::Buffer> occ_vsharps{};
        u64 occ_vs_gen = 0u;
        u64 occ_vs_hash = 0u;
        if (fetch_occ && fetch_occ->attributes.size() <= occ_local_vs.capacity()) {
            const auto* fast_vs = r.pipeline_cache.PeekFastVsharps(pipeline, &occ_vs_gen);
            if (fast_vs && fast_vs->size() == fetch_occ->attributes.size()) {
                occ_vsharps = {fast_vs->data(), fast_vs->size()};
            } else {
                occ_vs_gen = 0u;
                const auto vs_ud = vs_st.UserData();
                for (const auto& attrib : fetch_occ->attributes) {
                    occ_local_vs.push_back(attrib.GetSharpDirect(vs_ud));
                }
                occ_vsharps = {occ_local_vs.data(), occ_local_vs.size()};
            }
            if (bb_native_stream::SubEnabled(bb_native_stream::kNsBit_ReuseVsharps) &&
                occ_vs_gen != 0u && occ_vs_gen == last_unified_vsharps_gen_ &&
                occ_vsharps.size() == last_vsharps_count_) {
                occ_vs_hash = last_vsharps_hash_;
            }
        }
        std::array<Rasterizer::NativeOccCbSlot, Shader::NUM_BUFFERS> occ_cbs{};
        u32 occ_cb_count = 0u;
        const VAddr vs_pgm_base = vs_st.ProgramBase();
        for (u32 b = 0u; b < vs_st.buffers.size() && occ_cb_count < occ_cbs.size(); ++b) {
            const auto& bdesc = vs_st.buffers[b];
            if (bdesc.IsSpecial()) {
                continue;
            }
            const Gcn::Buffer vsharp = bdesc.GetSharpDirect(vs_ref.flat, vs_pgm_base);
            if (!vsharp.Valid()) {
                continue;
            }
            occ_cbs[occ_cb_count++] = Rasterizer::NativeOccCbSlot{
                .gpu_va = vsharp.base_address,
                .byte_size = vsharp.GetSize(),
                .ring_offset = 0xFFFFFFFFu,
                .ring_id = 0xFFu,
                .stride16 = (vsharp.GetStride() == 16u),
            };
        }
        const u32 occ_idx_sz =
            (regs.index_buffer_type.index_type == Gcn::IndexType::Index16) ? 2u : 4u;
        const VAddr occ_idx_va =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * occ_idx_sz;
        u32 occ_first_vtx = regs.index_offset;
        u32 occ_first_inst = 0u;
        if (fetch_occ) {
            const auto vs_ud = vs_st.UserData();
            if (occ_first_vtx == 0u && fetch_occ->vertex_offset_sgpr != -1) {
                occ_first_vtx = vs_ud[fetch_occ->vertex_offset_sgpr];
            }
            if (fetch_occ->instance_offset_sgpr != -1) {
                occ_first_inst = vs_ud[fetch_occ->instance_offset_sgpr];
            }
        }
        u16 probe_entry = Rasterizer::kOccNoProbe;
        const bool occluded = r.EvalNativeSceneOcclusion(
            pipeline, occ_idx_va, regs.num_indices,
            std::max<u32>(1u, regs.num_instances.NumInstances()), occ_first_vtx, occ_first_inst,
            occ_vsharps, occ_vs_hash, {occ_cbs.data(), occ_cb_count}, occ_handoff,
            /*allow_skip=*/!need_begin_pass, probe_entry);
        if (occ_vs_gen != 0u && occ_vs_hash != 0u && !occ_vsharps.empty()) {
            last_vsharps_hash_ = occ_vs_hash;
            last_vsharps_count_ = static_cast<u32>(occ_vsharps.size());
            last_unified_vsharps_gen_ = occ_vs_gen;
        }
        if (occluded) {
            deferred_dyn_flags_ |= dyn_flags;
            return true;
        }
        occ_handoff = probe_entry;
    }

    // 3. Upscaler / UI phase tracking & resource binding setup.
    if (std::popcount(gkey.mrt_mask) == 1) {
        const u64 vs_h = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        if (UiComposition::MovieShader(vs_h)) {
            r.ui_pass_started = true;
        }
        if (r.upscaler->Enabled()) {
            r.upscaler->OnDraw(
                vs_h, ps_hash, r.cb_descs[0].first, r.db_desc.first,
                UiComposition::NativeViewport(cur_dyn_.vp_xscale * 2.0f,
                                              cur_dyn_.vp_yscale * 2.0f));
            if (r.upscaler->InUiPhase()) {
                r.ui_pass_started = true;
            }
        }
    } else {
        r.ui_pass_started = false;
    }
    r.set_write_index = 0u;
    r.buffer_infos.clear();
    r.image_infos.clear();
    r.dbg_bisect_ps_tex_count = 0u;
    r.pipeline_is_compute = false;
    r.sampler_lod_bias = 0.0f;
    if (!BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(gkey.mrt_mask & 0xFFu) >= 5) {
        r.sampler_lod_bias = r.upscaler->SceneMipBias();
    }
    if (r.set_writes.size() < total_desc) [[unlikely]] {
        r.set_writes.resize(total_desc);
    }
    r.push_data = {};
    r.push_data.xoffset = cur_dyn_.vp_xoffset;
    r.push_data.xscale = cur_dyn_.vp_xscale;
    r.push_data.yoffset = cur_dyn_.vp_yoffset;
    r.push_data.yscale = cur_dyn_.vp_yscale;

    // 4. Single-pass stage resources: scalar UD + inline ConstantRing/DirectBuffers + DirectTextures.
    Shader::Backend::Bindings binding{};
    const u64 buf_alignment = r.instance.StorageMinAlignment();
    const u64 ring_alignment =
        std::max<u64>(r.instance.StorageMinAlignment(), r.instance.UniformMinAlignment());
    static const bool all_motion = [] {
        const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
        return value && value[0] == '1';
    }();
    static const bool precise_readbacks =
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    static const bool n1_native_buf =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    static const bool stage_a_ring_bypass =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageARingBypass);
    static const bool stage_a_fast_const =
        gx_direct_vk::EnabledV7Sub(gx_direct_vk::kV7Sub_StageAFastConstAndPrep);
    static const bool stage_b_fast_bind =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageBFastBind);
    static const bool any_shader_traced = std::getenv("BB_TRACE_SHADER") != nullptr;
    const bool use_const_ring =
        r.constant_ring != nullptr && !BbToggle::Disabled(BbToggle::ConstantRing);
    const bool fast_cue_ring =
        use_const_ring && stage_a_ring_bypass && !precise_readbacks &&
        !VideoCore::BufferCache::LayerActive() && !VideoCore::ConstantsInPlace();
    const bool fast_direct_cb =
        n1_native_buf && stage_b_fast_bind && !FrameCapture::Active() &&
        !VideoCore::BufferCache::LayerPagedActive() && !HasPendingHleCopies() &&
        r.buffer_cache.precise_reads == nullptr && !any_shader_traced &&
        !BbCp::Diagnostics::DcbStatsEnabled();
    if (cached_cue_end_ == 0u) [[unlikely]] {
        VideoCore::DirectBuffers::GetTransientCueHeapBounds(cached_cue_base_, cached_cue_end_);
    }
    const VAddr cue_base = cached_cue_base_;
    const VAddr cue_end = cached_cue_end_;
    const bool cue_gpu_modified = VideoCore::DirectBuffers::IsCueHeapEverGpuModified();
    const bool has_const_ram = r.buffer_cache.HasAnyConstRam();
    const bool cue_has_const_ram =
        has_const_ram && cue_end > cue_base &&
        r.buffer_cache.IsConstRamRange(cue_base, cue_end - cue_base);
    if (use_const_ring && !unified_ring_memo_) [[unlikely]] {
        unified_ring_memo_ = std::make_unique<std::array<UnifiedRingMemo, kUnifiedRingMemoSize>>();
    }
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 cur_subm_seq = r.liverpool->graphics_subm_seq;
    const u64 cur_tick = r.scheduler.CurrentTick();
    const u64 cur_inv_gen = r.buffer_cache.TransientInvalidateGen();
    const u64 flat_subm_tick = cur_subm_seq ^ (cur_tick * 0x9E3779B97F4A7C15ULL);
    const u64 cue_subm_epoch =
        flat_subm_tick ^ (cur_inv_gen * 0xBF58476D1CE4E5B9ULL);
    const u64 max_memo_age = ConstantRing::GetMemoGuardBytes();

    // Zero-XXH3 `Flatbuf` memo keyed on `(stage_ptr|1, sz, subm_seq^tick, ud_epoch^inv_epoch)`:
    // bit 0 is set on `key_addr`, so it can never alias aligned CB VAddrs in `unified_ring_memo_`.
    auto copy_flat_epoch_to_ring = [&](VAddr key_addr, const void* src_ptr, u64 sz, u64 epoch_sig,
                                       u32& out_off) noexcept -> bool {
        auto& ring = *r.constant_ring;
        if (!precise_readbacks && sz >= 16 && sz <= 4096) {
            const size_t slot =
                ((key_addr >> 5) ^ (sz << 3) ^ (key_addr >> 16)) & (kUnifiedRingMemoSize - 1);
            auto& memo = (*unified_ring_memo_)[slot];
            const u64 cur_pos = ring.Position();
            if (memo.is_flat && memo.hash_or_subm == flat_subm_tick && memo.addr == key_addr &&
                memo.size == sz && memo.frame_or_stamp == epoch_sig && cur_pos >= memo.start_pos &&
                (cur_pos - memo.start_pos) < max_memo_age) {
                out_off = memo.offset;
                return true;
            }
            const auto off = ring.Allocate(sz, ring_alignment);
            if (!off) {
                return false;
            }
            std::memcpy(ring.Data(*off), src_ptr, sz);
            ring.Flush(*off, sz);
            memo.addr = key_addr;
            memo.size = static_cast<u32>(sz);
            memo.offset = static_cast<u32>(*off);
            memo.hash_or_subm = flat_subm_tick;
            memo.frame_or_stamp = epoch_sig;
            memo.start_pos = ring.Position() - sz;
            memo.is_flat = true;
            out_off = static_cast<u32>(*off);
            return true;
        }
        if (const auto off = ring.Allocate(sz, ring_alignment)) {
            std::memcpy(ring.Data(*off), src_ptr, sz);
            ring.Flush(*off, sz);
            out_off = static_cast<u32>(*off);
            return true;
        }
        return false;
    };

    // Zero-`XXH3` `cueHeap` stamp memo within the same submission + content-exact `XXH3_64bits`
    // memo across submissions, bounded strictly by `ConstantRing::MemoGuardBytes`.
    auto copy_to_ring = [&](VAddr key_addr, const void* src_ptr, u64 sz, bool is_cue,
                            u32& out_off) noexcept -> bool {
        auto& ring = *r.constant_ring;
        if (!precise_readbacks && sz >= 16 && sz <= 4096) {
            const size_t slot =
                ((key_addr >> 5) ^ (sz << 3) ^ (key_addr >> 16)) & (kUnifiedRingMemoSize - 1);
            auto& memo = (*unified_ring_memo_)[slot];
            const u64 cur_pos = ring.Position();
            const u64 stamp =
                is_cue ? VideoCore::DirectBuffers::ComputeTransientCueStampFast(
                             key_addr, sz, cue_base, cue_end)
                       : 0ULL;
            if (stamp != 0ULL && !memo.is_flat && memo.addr == key_addr && memo.size == sz &&
                memo.cue_epoch == cue_subm_epoch && memo.cue_stamp == stamp &&
                cur_pos >= memo.start_pos && (cur_pos - memo.start_pos) < max_memo_age) [[likely]] {
                out_off = memo.offset;
                return true;
            }
            u64 h = 0;
            bool h_valid = false;
            if (stamp == 0ULL) {
                h = XXH3_64bits(src_ptr, sz);
                h_valid = true;
                if (!memo.is_flat && memo.hash_valid && memo.frame_or_stamp == cur_frame &&
                    memo.addr == key_addr && memo.size == sz && memo.hash_or_subm == h &&
                    cur_pos >= memo.start_pos && (cur_pos - memo.start_pos) < max_memo_age) {
                    memo.cue_epoch = cue_subm_epoch;
                    memo.cue_stamp = stamp;
                    out_off = memo.offset;
                    return true;
                }
            }
            const auto off = ring.Allocate(sz, ring_alignment);
            if (!off) {
                return false;
            }
            std::memcpy(ring.Data(*off), src_ptr, sz);
            ring.Flush(*off, sz);
            memo.addr = key_addr;
            memo.size = static_cast<u32>(sz);
            memo.offset = static_cast<u32>(*off);
            memo.hash_or_subm = h;
            memo.frame_or_stamp = cur_frame;
            memo.cue_epoch = cue_subm_epoch;
            memo.cue_stamp = stamp;
            memo.start_pos = ring.Position() - sz;
            memo.is_flat = false;
            memo.hash_valid = h_valid;
            out_off = static_cast<u32>(*off);
            return true;
        }
        if (const auto off = ring.Allocate(sz, ring_alignment)) {
            std::memcpy(ring.Data(*off), src_ptr, sz);
            ring.Flush(*off, sz);
            out_off = static_cast<u32>(*off);
            return true;
        }
        return false;
    };

    bool motion_gated = !all_motion;
    bool has_motion_palette = false;
    u64 motion_palette = 0ull;
    u32 ps_first_srv_dw7 = 0u;

    for (u32 si = 0; si < num_active_stages; ++si) {
        const auto& as = active_stages[si];
        const Shader::Info* stage = as.info;
        const auto* st_ovr = as.ovr;
        const u32* const flat = as.flat;

        // 4a. Inline scalar push user-data dwords.
        const u32 ud_m = stage->ud_mask.mask;
        if (ud_m != 0u) {
            const auto ud = st_ovr ? st_ovr->user_data : stage->UserData();
            u32 m = ud_m;
            while (m != 0u) {
                const u32 bit = static_cast<u32>(std::countr_zero(m));
                m &= (m - 1u);
                r.push_data.ud_regs[binding.user_data++] = (bit < ud.size()) ? ud[bit] : 0u;
            }
        }

        // 4b. Buffers (exact Vulkan order: [buffers][images][samplers]).
        const u32 num_cbs = static_cast<u32>(stage->buffers.size());
        if (num_cbs != 0u) {
            BB_SECTION(BindBuffers);
            if (r.direct_buffers.NeedsProcessEvents(r.scheduler.IsRendering())) [[unlikely]] {
                r.direct_buffers.ProcessEvents(r.memory);
            }
            const bool track_vs_motion =
                r.motion_draw && stage->sw_stage == Shader::SwStage::Vertex &&
                r.object_motion && r.object_motion->Enabled();
            const VAddr pgm_base = st_ovr ? st_ovr->pgm_base : stage->pgm_base;
            const bool ovr_prebuilt_ring = (st_ovr != nullptr && !st_ovr->collect_ring_bindings);
            u32 fast_buf_hits = 0u;

            for (u32 b = 0; b < num_cbs; ++b) {
                const auto& desc = stage->buffers[b];
                if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                    r.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else if (desc.buffer_type == Shader::BufferType::BdaPagetable ||
                           desc.buffer_type == Shader::BufferType::FaultBuffer) {
                    r.BindSpecialBuffer(desc, *stage, binding.buffer, buf_alignment);
                } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                    const u64 flat_bytes = u64(as.flat_words) * sizeof(u32);
                    u32 ring_off = 0u;
                    bool flat_copied = false;
                    if (use_const_ring) {
                        const VAddr flat_key = reinterpret_cast<VAddr>(stage) | 1ULL;
                        if (!st_ovr && stage->last_flat_inv_epoch != 0u &&
                            stage->last_flat_ud_epoch != 0u) [[likely]] {
                            const u64 epoch_sig =
                                stage->last_flat_ud_epoch ^
                                (stage->last_flat_inv_epoch * 0x9E3779B97F4A7C15ULL);
                            flat_copied = copy_flat_epoch_to_ring(flat_key, flat, flat_bytes,
                                                                  epoch_sig, ring_off);
                        } else {
                            flat_copied =
                                copy_to_ring(flat_key, flat, flat_bytes, /*is_cue=*/false, ring_off);
                        }
                    }
                    if (flat_copied) {
                        ++total_.cb_ring_hits;
                        ++window_.cb_ring_hits;
                        r.buffer_infos.emplace_back(r.constant_ring->Handle(), ring_off,
                                                    flat_bytes);
                    } else {
                        r.BindSpecialBuffer(desc, *stage, binding.buffer, buf_alignment);
                    }
                } else {
                    bool bound_from_ring = false;
                    if (ovr_prebuilt_ring) {
                        for (const auto& rb : st_ovr->ring_bindings) {
                            if (rb.index == b && rb.offset < Rasterizer::RingNotCopied &&
                                rb.offset != Rasterizer::RingPending) {
                                ++total_.cb_ring_hits;
                                ++window_.cb_ring_hits;
                                if (rb.size == 864u && r.gbuffer_draw &&
                                    !r.camera_motion->PassHasCamera() &&
                                    r.camera_motion->WantsPassCamera()) {
                                    const u8* ring_data = r.constant_ring->Data(rb.offset);
                                    r.camera_motion->OnConstants(
                                        reinterpret_cast<const float*>(ring_data));
                                } else if (rb.size == 864u && r.offscreen_gbuf_draw &&
                                           r.portrait_studio &&
                                           r.portrait_studio->NeedsChrMakeCameraConstants()) {
                                    const u8* ring_data = r.constant_ring->Data(rb.offset);
                                    r.portrait_studio->OnChrMakeCameraConstants(
                                        reinterpret_cast<const float*>(ring_data));
                                }
                                r.push_data.AddOffset(binding.buffer, 0u);
                                r.buffer_infos.emplace_back(r.RingHandle(rb.ring), rb.offset,
                                                            rb.size);
                                bound_from_ring = true;
                                break;
                            }
                        }
                    }
                    if (!bound_from_ring) {
                        Gcn::Buffer vsharp{};
                        if (b < 32u && ((ns.buf_contig_mask[si] >> b) & 1u) != 0u) [[likely]] {
                            std::memcpy(&vsharp, flat + desc.sharp_fetch.offsets[0], sizeof(vsharp));
                            if (!vsharp.Valid()) [[unlikely]] {
                                vsharp = Gcn::Buffer::Null();
                            }
                        } else {
                            vsharp = desc.GetSharpDirect(flat, pgm_base);
                        }
                        const VAddr address = vsharp.base_address;
                        const u64 unclamped_sz = vsharp.GetSize();
                        u32 ring_off = 0u;
                        u64 ring_sz = 0u;
                        bool bound_fast_direct = false;
                        const bool in_cue = (address >= cue_base && address < cue_end);
                        if (fast_direct_cb && !in_cue && !desc.is_written && !desc.is_formatted &&
                            address != 0u && unclamped_sz > 0u) {
                            u64 direct_sz = unclamped_sz;
                            VkBuffer direct_vk = VK_NULL_HANDLE;
                            u64 direct_off = 0ULL;
                            if (r.direct_buffers.TryResolveFastReadInline(
                                    address, direct_sz, direct_vk, direct_off)) [[likely]] {
                                ++fast_buf_hits;
                                ++total_.cb_direct_hits;
                                ++window_.cb_direct_hits;
                                if (unclamped_sz == 864u) [[unlikely]] {
                                    if (r.gbuffer_draw && !r.camera_motion->PassHasCamera() &&
                                        r.camera_motion->WantsPassCamera() &&
                                        r.memory->ClampRangeSize(address, 864u) == 864u) {
                                        r.camera_motion->OnConstants(
                                            reinterpret_cast<const float*>(address));
                                    } else if (r.offscreen_gbuf_draw && r.portrait_studio &&
                                               r.portrait_studio->NeedsChrMakeCameraConstants() &&
                                               r.memory->ClampRangeSize(address, 864u) == 864u) {
                                        r.portrait_studio->OnChrMakeCameraConstants(
                                            reinterpret_cast<const float*>(address));
                                    }
                                }
                                if (track_vs_motion && vsharp.Valid() && vsharp.GetStride() == 16u) {
                                    const auto role = Motion::ClassifyBuffer(unclamped_sz);
                                    if (role == Motion::BufferRole::Skeleton) {
                                        motion_gated = false;
                                    } else if (role == Motion::BufferRole::SmallSkeleton &&
                                               motion_gated) {
                                        const u8* pal_ptr = r.direct_buffers.TryGetCpuMirrorPtr(
                                            address, unclamped_sz);
                                        if (pal_ptr) {
                                            Motion::FoldSmallSkeletonHash(
                                                motion_palette, has_motion_palette,
                                                XXH3_64bits(pal_ptr, unclamped_sz));
                                        }
                                    }
                                }
                                const u64 offset_aligned =
                                    Common::AlignDown(direct_off, buf_alignment);
                                const u64 adjust = direct_off - offset_aligned;
                                r.push_data.AddOffset(binding.buffer, adjust);
                                r.buffer_infos.emplace_back(direct_vk, offset_aligned,
                                                            direct_sz + adjust);
                                bound_fast_direct = true;
                            }
                        }
                        const u8* cached_ring_src = nullptr;
                        alignas(16) u8 sparse_motion_tmp[640];
                        if (!bound_fast_direct && use_const_ring && address != 0u &&
                            unclamped_sz > 0u) {
                            if (fast_cue_ring && !cue_gpu_modified && !cue_has_const_ram &&
                                in_cue) {
                                const u64 csz =
                                    (unclamped_sz > VideoCore::BufferCache::STREAM_THRESHOLD)
                                        ? VideoCore::DirectBuffers::ClampTransientCueReadSize(
                                              address, unclamped_sz)
                                        : std::min<u64>(unclamped_sz, cue_end - address);
                                if (csz > 0u && csz <= VideoCore::BufferCache::STREAM_THRESHOLD &&
                                    copy_to_ring(address, reinterpret_cast<const void*>(address),
                                                 csz, /*is_cue=*/true, ring_off)) {
                                    cached_ring_src = reinterpret_cast<const u8*>(address);
                                    ring_sz = csz;
                                    bound_from_ring = true;
                                }
                            } else if (!(n1_native_buf &&
                                         (VideoCore::DirectBuffers::IsNativeOwnedAddress(address) ||
                                          VideoCore::DirectBuffers::OverlapsNativeOwnedRange(
                                              address,
                                              unclamped_sz >
                                                      VideoCore::BufferCache::STREAM_THRESHOLD
                                                  ? VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                                                        address, unclamped_sz)
                                                  : unclamped_sz)))) {
                                const u64 csz =
                                    (n1_native_buf &&
                                     unclamped_sz > VideoCore::BufferCache::STREAM_THRESHOLD)
                                        ? VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                                              address, unclamped_sz)
                                        : unclamped_sz;
                                if (csz > 0u && csz <= VideoCore::BufferCache::STREAM_THRESHOLD &&
                                    !r.buffer_cache.IsRegionGpuModified(address, csz) &&
                                    !VideoCore::BufferCache::LayerMirrored(address, csz)) {
                                    uintptr_t mapped_end = 0;
                                    if (fast_cue_ring && stage_a_fast_const &&
                                        BbLookupMappedEnd(address, mapped_end) &&
                                        csz <= (mapped_end - address)) {
                                        if (copy_to_ring(address,
                                                         reinterpret_cast<const void*>(address),
                                                         csz, /*is_cue=*/false, ring_off)) {
                                            cached_ring_src = reinterpret_cast<const u8*>(address);
                                            ring_sz = csz;
                                            bound_from_ring = true;
                                        }
                                    } else if (const auto off =
                                                   r.constant_ring->Allocate(csz, ring_alignment)) {
                                        if (track_vs_motion && vsharp.Valid() &&
                                            vsharp.GetStride() == 16u && motion_gated &&
                                            Motion::ClassifyBuffer(static_cast<u32>(csz)) ==
                                                Motion::BufferRole::SmallSkeleton &&
                                            csz <= sizeof(sparse_motion_tmp)) {
                                            // Copy into cacheable L1 stack buffer first so we hash
                                            // without ever reading back from WC ConstantRing VRAM.
                                            r.memory->CopySparseMemory(address, sparse_motion_tmp,
                                                                       csz);
                                            std::memcpy(r.constant_ring->Data(*off),
                                                        sparse_motion_tmp, csz);
                                            cached_ring_src = sparse_motion_tmp;
                                        } else {
                                            r.memory->CopySparseMemory(
                                                address, r.constant_ring->Data(*off), csz);
                                        }
                                        r.constant_ring->Flush(*off, csz);
                                        ring_off = static_cast<u32>(*off);
                                        ring_sz = csz;
                                        bound_from_ring = true;
                                    }
                                }
                            }
                        }

                        if (bound_fast_direct) {
                            // Already bound directly via L1 FastReadCache above.
                        } else if (bound_from_ring) {
                            ++total_.cb_ring_hits;
                            ++window_.cb_ring_hits;
                            if (ring_sz == 864u && r.gbuffer_draw &&
                                !r.camera_motion->PassHasCamera() &&
                                r.camera_motion->WantsPassCamera()) {
                                if (!r.buffer_cache.IsConstRamRange(address, 864u) &&
                                    r.memory->ClampRangeSize(address, 864u) == 864u) {
                                    r.camera_motion->OnConstants(
                                        reinterpret_cast<const float*>(address));
                                } else {
                                    r.camera_motion->OnConstants(reinterpret_cast<const float*>(
                                        r.constant_ring->Data(ring_off)));
                                }
                            } else if (ring_sz == 864u && r.offscreen_gbuf_draw &&
                                       r.portrait_studio &&
                                       r.portrait_studio->NeedsChrMakeCameraConstants()) {
                                if (!r.buffer_cache.IsConstRamRange(address, 864u) &&
                                    r.memory->ClampRangeSize(address, 864u) == 864u) {
                                    r.portrait_studio->OnChrMakeCameraConstants(
                                        reinterpret_cast<const float*>(address));
                                } else {
                                    r.portrait_studio->OnChrMakeCameraConstants(
                                        reinterpret_cast<const float*>(
                                            r.constant_ring->Data(ring_off)));
                                }
                            }
                            if (track_vs_motion && vsharp.Valid() && vsharp.GetStride() == 16u) {
                                const auto role = Motion::ClassifyBuffer(ring_sz);
                                if (role == Motion::BufferRole::Skeleton) {
                                    motion_gated = false;
                                } else if (role == Motion::BufferRole::SmallSkeleton &&
                                           motion_gated && cached_ring_src) {
                                    Motion::FoldSmallSkeletonHash(
                                        motion_palette, has_motion_palette,
                                        XXH3_64bits(cached_ring_src, ring_sz));
                                }
                            }
                            r.push_data.AddOffset(binding.buffer, 0u);
                            r.buffer_infos.emplace_back(r.constant_ring->Handle(), ring_off,
                                                        ring_sz);
                        } else {
                            ++total_.cb_direct_hits;
                            ++window_.cb_direct_hits;
                            if (track_vs_motion && vsharp.Valid() && vsharp.GetStride() == 16u) {
                                const auto role = Motion::ClassifyBuffer(unclamped_sz);
                                if (role == Motion::BufferRole::Skeleton) {
                                    motion_gated = false;
                                } else if (role == Motion::BufferRole::SmallSkeleton &&
                                           motion_gated && address != 0u) {
                                    const u8* pal_ptr =
                                        r.direct_buffers.TryGetCpuMirrorPtr(address, unclamped_sz);
                                    if (!pal_ptr &&
                                        !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(
                                            address, unclamped_sz) &&
                                        r.memory->ClampRangeSize(address, unclamped_sz) ==
                                            unclamped_sz) {
                                        pal_ptr = reinterpret_cast<const u8*>(address);
                                    }
                                    if (pal_ptr) {
                                        Motion::FoldSmallSkeletonHash(
                                            motion_palette, has_motion_palette,
                                            XXH3_64bits(pal_ptr, unclamped_sz));
                                    }
                                }
                            }
                            r.BindGuestBuffer(desc, vsharp, *stage, binding.buffer, r.push_data,
                                              buf_alignment);
                        }
                    }
                }
                r.set_writes[r.set_write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &r.buffer_infos.back(),
                };
                ++binding.buffer;
            }
            if (fast_buf_hits != 0u) {
                BbStats::native_buf_hits.store(
                    BbStats::native_buf_hits.load(std::memory_order_relaxed) + fast_buf_hits,
                    std::memory_order_relaxed);
            }
        }

        // 4c. Single-pass direct SRVs & Samplers straight from `flat` (zero seqlock/temp buffer).
        if (!stage->images.empty() || !stage->samplers.empty()) {
            u32 srv_fast = 0u, srv_slow = 0u, smp_fast = 0u, smp_slow = 0u;
            u32* first_dw7_out =
                (stage->sw_stage == Shader::SwStage::Fragment) ? &ps_first_srv_dw7 : nullptr;
            r.BindDirectTextures(*stage, flat, cur_dyn_.ta_bc_base, ns.img_contig_mask[si],
                                 ns.smp_contig_mask[si], binding, r.set_write_index,
                                 r.needs_barrier, srv_fast, srv_slow, smp_fast, smp_slow,
                                 first_dw7_out, ns.smp_cube_clamp_mask[si]);
            total_.srv_fast_hits += srv_fast;
            window_.srv_fast_hits += srv_fast;
            total_.srv_slow_hits += srv_slow;
            window_.srv_slow_hits += srv_slow;
            total_.smp_fast_hits += smp_fast;
            window_.smp_fast_hits += smp_fast;
            total_.smp_slow_hits += smp_slow;
            window_.smp_slow_hits += smp_slow;
        }
    }

    // 5. Draw parameters, BeginRendering / steady-pass check, Vertex & Index buffers.
    const u32 num_indices = regs.num_indices;
    const u32 num_instances = regs.num_instances.NumInstances();
    const auto& fetch = pipeline->GetFetchShader();
    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    u32 first_vertex = regs.index_offset;
    u32 first_instance = 0u;
    if (fetch) {
        const auto vs_ud = vs_ovr ? vs_ovr->user_data : vs_info.UserData();
        if (first_vertex == 0u && fetch->vertex_offset_sgpr != -1) {
            first_vertex = vs_ud[fetch->vertex_offset_sgpr];
        }
        if (fetch->instance_offset_sgpr != -1) {
            first_instance = vs_ud[fetch->instance_offset_sgpr];
        }
    }

    if (r.HasPendingCmbAlbedo()) [[unlikely]] {
        r.CheckPendingCmbAlbedoForActiveDraw();
    }
    RenderState pass_state{};
    bool has_begin_pass_cmd = need_begin_pass;
    bool will_begin_pass = false;
    if (need_begin_pass) [[unlikely]] {
        pass_state = r.BeginRendering(pipeline);
        will_begin_pass = !r.last_begin_memo_hit && r.scheduler.WillBeginRendering(pass_state);
    } else {
        if (r.vsm_blur_batcher) {
            if (r.vsm_blur_batcher->HasDeferredCopy()) [[unlikely]] {
                r.FlushDeferredVsmCopy();
            }
            if (r.vsm_blur_batcher->HasPendingCopyBacks()) [[unlikely]] {
                const bool is_vsm_target =
                    r.cb_descs[0].first &&
                    r.texture_cache.GetImageUntouched(r.cb_descs[0].first).info.pixel_format ==
                        vk::Format::eR16G16Sfloat;
                if (!is_vsm_target) {
                    r.FlushVsmBlurCopyBacks(true);
                }
            }
        }
        r.FlushDeferredBilateralCopy();
        if (r.upscaler->Enabled() && r.db_desc.first &&
            r.db_desc.first == r.camera_motion->Depth() && r.cb_descs[0].first &&
            r.texture_cache.IsImageLive(r.cb_descs[0].first) &&
            r.texture_cache.IsImageLive(r.db_desc.first) &&
            std::popcount(gkey.mrt_mask) <= 2) {
            const auto& color = r.texture_cache.GetImage(r.cb_descs[0].first);
            const auto& depth = r.texture_cache.GetImage(r.db_desc.first);
            if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                color.info.size.width == depth.info.size.width &&
                color.info.size.height == depth.info.size.height) {
                r.upscaler->OnSceneColor(r.cb_descs[0].first);
                const auto* cds = DirectStates::GetCompiledDepthStencilDyn(n_ds_id);
                const bool dw = cds ? cds->depth_write_enable : false;
                const bool is_vfx_vs = Rasterizer::IsSceneVfxOrDistortionVs(vs_info.pgm_hash);
                if (gkey.blend_controls[0].enable && !dw &&
                    (num_indices == 0u || num_indices > 6u || num_instances > 1u || is_vfx_vs)) {
                    if (r.upscaler->OnBlendedSceneDraw()) {
                        r.begin_memo.valid = false;
                        r.last_begin_memo_hit = false;
                    }
                } else if (!BbSettings::NativePostFxActive() && !is_vfx_vs && num_indices > 0u &&
                           num_indices <= 6u && num_instances <= 1u) {
                    if (r.upscaler->OnSceneComposite()) {
                        r.begin_memo.valid = false;
                        r.last_begin_memo_hit = false;
                    }
                }
            }
        }
        bool need_prepare_targets = r.target_unregistered_mid_pass;
        bool need_mid_pass_begin = need_prepare_targets || !r.begin_memo.valid ||
                                   r.attachment_feedback_loop ||
                                   !r.scheduler.IsRenderingWith(r.begin_memo.state);
        if (!need_prepare_targets && active_cb_mask != 0u) {
            u8 cm = active_cb_mask;
            while (cm != 0u) {
                const u32 c = static_cast<u32>(std::countr_zero(cm));
                cm &= static_cast<u8>(cm - 1u);
                if (const auto cid = r.cb_descs[c].first) {
                    if (!r.texture_cache.IsImageLive(cid)) [[unlikely]] {
                        need_prepare_targets = true;
                        need_mid_pass_begin = true;
                        break;
                    }
                    const auto& cimg = r.texture_cache.GetImageUntouched(cid);
                    if (cimg.binding.needs_rebind) [[unlikely]] {
                        need_prepare_targets = true;
                        need_mid_pass_begin = true;
                        break;
                    }
                    if (cimg.binding.is_bound) [[unlikely]] {
                        need_mid_pass_begin = true;
                    }
                } else {
                    need_prepare_targets = true;
                    need_mid_pass_begin = true;
                    break;
                }
            }
        }
        if (!need_prepare_targets && r.db_desc.first) {
            if (!r.texture_cache.IsImageLive(r.db_desc.first)) [[unlikely]] {
                need_prepare_targets = true;
                need_mid_pass_begin = true;
            } else {
                const auto& dimg = r.texture_cache.GetImageUntouched(r.db_desc.first);
                const bool ro_depth = !r.db_desc.second.view_info.is_storage &&
                                      !(dimg.info.props.has_stencil && regs.WritesStencil());
                if (dimg.binding.needs_rebind) [[unlikely]] {
                    need_prepare_targets = true;
                    need_mid_pass_begin = true;
                } else if (dimg.binding.is_bound && !ro_depth) [[unlikely]] {
                    need_mid_pass_begin = true;
                }
            }
        }
        if (need_mid_pass_begin) [[unlikely]] {
            has_begin_pass_cmd = true;
            if (need_prepare_targets) {
                r.PrepareRenderState(pipeline);
            }
            pass_state = r.BeginRendering(pipeline);
            will_begin_pass = !r.last_begin_memo_hit && r.scheduler.WillBeginRendering(pass_state);
            ++total_.mid_pass_rebinds;
            ++window_.mid_pass_rebinds;
        } else {
            r.attachment_feedback_loop = false;
            will_begin_pass =
                r.needs_barrier || r.runtime.HasPendingBarriers() ||
                (r.begin_memo.valid && !r.scheduler.IsRenderingWith(r.begin_memo.state));
        }
    }

    // Resolve vertex & index buffers directly from PeekFastVsharps / batch_override (zero copy).
    const bool idx16 = regs.index_buffer_type.index_type == Gcn::IndexType::Index16;
    const u32 idx_sz = idx16 ? 2u : 4u;
    const VAddr idx_va =
        is_indexed ? (regs.index_base_address.Address<VAddr>() + u64(index_offset) * idx_sz) : 0u;
    const bool prim_restart = (regs.enable_primitive_restart & 1u) != 0u;
    const u32 prim_restart_idx = regs.primitive_restart_index;

    boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS> local_vsharps;
    u64 fast_vs_gen = 0u;
    if (batch_override) {
        r.packet_vsharps = batch_override->vsharps;
        r.packet_vsharps_hash = 0u;
    } else if (fetch && fetch->attributes.size() <= local_vsharps.capacity()) {
        const auto* fast_vs = r.pipeline_cache.PeekFastVsharps(pipeline, &fast_vs_gen);
        if (fast_vs && fast_vs->size() == fetch->attributes.size()) {
            r.packet_vsharps = {fast_vs->data(), fast_vs->size()};
        } else {
            fast_vs_gen = 0u;
            const auto vs_ud = vs_info.UserData();
            for (const auto& attrib : fetch->attributes) {
                local_vsharps.push_back(attrib.GetSharpDirect(vs_ud));
            }
            r.packet_vsharps = {local_vsharps.data(), local_vsharps.size()};
        }
        const u32 n_vsc = static_cast<u32>(r.packet_vsharps.size());
        if (bb_native_stream::SubEnabled(bb_native_stream::kNsBit_ReuseVsharps) &&
            fast_vs_gen != 0u && fast_vs_gen == last_unified_vsharps_gen_ &&
            n_vsc == last_vsharps_count_) {
            r.packet_vsharps_hash = last_vsharps_hash_;
        } else {
            r.packet_vsharps_hash = 0u;
        }
    } else {
        r.packet_vsharps = {};
        r.packet_vsharps_hash = 0u;
    }

    const Rasterizer::DirectVertexDrawInfo dv_info{
        .index_va = idx_va,
        .num_indices = num_indices,
        .num_instances = num_instances,
        .first_vertex = first_vertex,
        .first_instance = first_instance,
        .prim_restart_idx = prim_restart_idx,
        .is_indexed = is_indexed,
        .index16 = idx16,
        .prim_restart = prim_restart,
    };
    r.ResolveVertexBuffersDirect(pipeline, regs.vgt_instance_step_rate_0,
                                 regs.vgt_instance_step_rate_1, &dv_info);
    if (!batch_override && fast_vs_gen != 0u && r.packet_vsharps_hash != 0u &&
        !r.packet_vsharps.empty()) {
        last_vsharps_hash_ = r.packet_vsharps_hash;
        last_vsharps_count_ = static_cast<u32>(r.packet_vsharps.size());
        last_unified_vsharps_gen_ = fast_vs_gen;
    } else if (batch_override || fast_vs_gen == 0u) {
        last_unified_vsharps_gen_ = 0u;
    }
    if (is_indexed) {
        r.ResolveIndexBufferDirect(idx_va, idx16, num_indices);
    }

    const bool need_flush_barriers =
        r.needs_barrier || (will_begin_pass && r.runtime.HasPendingBarriers());
    if (will_begin_pass && HasPendingHleCopies()) [[unlikely]] {
        FlushPendingHleCopies(r);
    }
    if (need_flush_barriers) [[unlikely]] {
        if (r.scheduler.HasPendingReorderBuckets()) {
            r.scheduler.FlushReorderBuckets();
        }
        r.runtime.FlushBarriers();
    }

    if (!has_begin_pass_cmd && r.begin_memo.valid) [[likely]] {
        r.push_data.scene_size = r.begin_memo.scene_size;
        r.target_scale = r.begin_memo.target_scale;
        r.in_csm_shadow_pass = r.begin_memo.in_csm_shadow_pass;
        r.ui_placement = r.begin_memo.ui_placement;
    }
    const auto saved_ui_placement = r.ui_placement;
    if (saved_ui_placement.edge_x != 0.0f && !gkey.motion_vectors) [[unlikely]] {
        const auto* crs = DirectStates::GetCompiledRasterDyn(n_rs_id);
        const auto* cds = DirectStates::GetCompiledDepthStencilDyn(n_ds_id);
        const bool clip_dis = (crs && (crs->vp_flags & 1u) != 0u);
        const bool st_active = (cds && cds->stencil_enable && cur_svalid);
        if (!clip_dis && !st_active) {
            bool big_tex = false;
            bool full_band = (ps_first_srv_dw7 == 0u);
            if (ps_first_srv_dw7 != 0u) {
                const u16 uid = static_cast<u16>(ps_first_srv_dw7 & 0xFFFFu);
                const u8 gen8 = static_cast<u8>((ps_first_srv_dw7 >> 16) & 0xFFu);
                Gcn::Image tsharp{};
                if ((ps_first_srv_dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic &&
                    VideoCore::DirectTextures::ReadNativeSrvByUid(uid, gen8, tsharp)) {
                    const u32 tw = u32(tsharp.width) + 1u;
                    const u32 th = u32(tsharp.height) + 1u;
                    big_tex = UiComposition::SkipEdgeStretchForTexture(tw, th);
                    full_band = UiComposition::IsUiBackdropGradientTexture(tw, th);
                }
            }
            if (!big_tex) {
                r.push_data.motion_param = UiComposition::EdgeParam(
                    saved_ui_placement.edge_x, saved_ui_placement.edge_y,
                    cur_dyn_.vp_yscale > 0.0f, full_band);
            }
        }
    }
    r.ui_placement = {};
    r.ScaleToTarget(pipeline);
    r.ui_placement = saved_ui_placement;

    if (r.motion_draw && r.motion_geometry) {
        r.push_data.motion_param = 0;
        if (r.object_motion && r.object_motion->Enabled()) {
            BB_SECTION(Motion);
            const VAddr index_address = is_indexed ? idx_va : 0u;
            if (!motion_gated || r.object_motion->Moving({.shader = vs_info.pgm_hash,
                                                          .geometry = r.motion_geometry,
                                                          .indices = index_address,
                                                          .index_count = num_indices,
                                                          .instances = num_instances,
                                                          .first_instance = first_instance},
                                                         motion_palette)) {
                Motion::VertexRange range{first_vertex, num_indices};
                u64 topology = 0;
                if (is_indexed) {
                    range = {};
                    const u64 bytes = u64(num_indices) * idx_sz;
                    const u8* ib_data =
                        index_address ? r.direct_buffers.TryGetCpuMirrorPtr(index_address, bytes)
                                      : nullptr;
                    if (!ib_data && index_address &&
                        !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(index_address, bytes) &&
                        r.memory->ClampRangeSize(index_address, bytes) == bytes) {
                        ib_data = reinterpret_cast<const u8*>(index_address);
                    }
                    if (ib_data) {
                        const auto scanned = r.object_motion->IndexRange(
                            {index_address, num_indices, idx_sz, s32(first_vertex), prim_restart},
                            [&] {
                                const auto scan_range =
                                    idx_sz == 2u
                                        ? Motion::IndexedRange(
                                              std::span(reinterpret_cast<const u16*>(ib_data),
                                                        num_indices),
                                              s32(first_vertex), prim_restart)
                                        : Motion::IndexedRange(
                                              std::span(reinterpret_cast<const u32*>(ib_data),
                                                        num_indices),
                                              s32(first_vertex), prim_restart);
                                return Motion::IndexRangeCache::Result{
                                    scan_range, XXH3_64bits(ib_data, bytes)};
                            });
                        range = scanned.range;
                        topology = scanned.topology;
                    }
                }
                r.push_data.motion_param = r.object_motion->PrepareDraw({
                    .shader = vs_info.pgm_hash,
                    .geometry = r.motion_geometry,
                    .indices = index_address,
                    .topology = topology,
                    .index_count = num_indices,
                    .instances = num_instances,
                    .first_instance = first_instance,
                    .vertices = range,
                });
            }
        }
    }

    const bool jitter_eligible =
        vs_info.pgm_hash != 0x000000008747a367ULL && (num_indices > 6u || num_instances > 1u);
    r.draw_jitter = {};
    if (jitter_eligible && r.db_desc.first) {
        if (r.upscaler->Enabled() && r.db_desc.first == r.camera_motion->Depth()) {
            r.draw_jitter = r.upscaler->Jitter();
        } else if (r.portrait_studio) {
            r.draw_jitter = r.portrait_studio->JitterForDepth(r.db_desc.first);
        }
    }

    if (will_begin_pass || need_flush_barriers) [[unlikely]] {
        r.scheduler.GetDynamicState().InvalidateViewports();
        if (!has_begin_pass_cmd) {
            ++total_.mid_pass_rebinds;
            ++window_.mid_pass_rebinds;
        }
    }

    const RenderState* active_state = nullptr;
    bool will_begin_now = false;
    if (has_begin_pass_cmd) [[unlikely]] {
        active_state = &pass_state;
        will_begin_now =
            will_begin_pass || need_flush_barriers || !r.scheduler.IsRenderingWith(pass_state);
    } else if (r.begin_memo.valid) [[likely]] {
        active_state = &r.begin_memo.state;
        will_begin_now = (will_begin_pass || need_flush_barriers);
    }
    const auto ds_layout = (active_state && active_state->depth_stencil_attachment.image_view)
                               ? active_state->depth_stencil_attachment.image_layout
                               : vk::ImageLayout::eUndefined;
    const bool pass_depth_ro =
        bool(regs.depth_view.z_read_only) ||
        ds_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
        ds_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal ||
        ds_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
    const bool pass_stencil_ro =
        bool(regs.depth_view.stencil_read_only) ||
        ds_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
        ds_layout == vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal ||
        ds_layout == vk::ImageLayout::eStencilReadOnlyOptimal;

    ApplyNativeDynamicState(r, pipeline, n_rs_id, n_ds_id, regs.primitive_type, is_indexed,
                            prim_restart, prim_restart_idx, cur_dvalid, cur_svalid,
                            pass_depth_clear, pass_stencil_clear, pass_depth_ro, pass_stencil_ro,
                            dyn_flags);
    deferred_dyn_flags_ = 0u;
    bool csm_norm_flushed = false;
    const bool use_csm_norm =
        (active_state != nullptr) &&
        r.PrepareCsmNormalShadow(pipeline, *active_state, csm_norm_flushed);
    if (active_state != nullptr && !use_csm_norm) {
        (void)r.PrepareClusteredRtLocalShadows(pipeline, *active_state, csm_norm_flushed);
    }
    if (csm_norm_flushed) {
        will_begin_now = true;
    }
    if (active_state && GpuProfiler::IsHudOrProfilerActive()) [[unlikely]] {
        r.MarkPassDirect(pipeline, *active_state, will_begin_now, num_indices,
                         std::max<u32>(1u, num_instances));
    }
    if (active_state && will_begin_now) [[unlikely]] {
        r.scheduler.BeginRendering(*active_state, 0u);
        if (r.begin_memo.valid) {
            r.begin_memo.cmd_epoch = r.scheduler.DescriptorStateEpoch();
        }
    } else if (has_begin_pass_cmd && r.begin_memo.valid) [[unlikely]] {
        r.begin_memo.cmd_epoch = r.scheduler.DescriptorStateEpoch();
    }

    const bool drew_csm_norm = use_csm_norm && r.DrawCsmNormalShadow(pipeline, *active_state);
    if (drew_csm_norm) [[unlikely]] {
        // Replaced ps_f55643de in-place with Smooth Normal-Offset CSM pass (includes CsmDynamicAtlas).
    } else {
    r.EmitVertexBuffers(pipeline->Handle());
    if (is_indexed) {
        BB_SECTION(BDrawEmit);
        r.EmitIndexBuffer();
    }
    {
        BB_SECTION(PipelineBind);
        pipeline->BindResources({r.set_writes.data(), r.set_write_index}, r.push_data,
                                {r.image_infos.data(), r.image_infos.size()},
                                {r.buffer_infos.data(), r.buffer_infos.size()}, true);
        r.SyncMotionSet1Binding(pipeline);
    }
    {
        BB_SECTION(BDrawEmit);
        if (!r.ShouldSkipClusteredLegacyLightAccDraw(pipeline, active_state) &&
            !r.CheckDebugDrawBisect(pipeline, active_state, num_indices, num_instances, is_indexed,
                                    is_indexed ? idx_va : 0u, idx_sz == 4u, first_vertex))
            [[likely]] {
        const vk::Pipeline handle = pipeline->Handle();
        const u64 cur_epoch = r.scheduler.DescriptorStateEpoch();
        const bool need_bind_pipeline =
            (r.bound_graphics_epoch != cur_epoch) || (r.bound_graphics_pipeline != handle);
        r.bound_graphics_pipeline = handle;
        r.bound_graphics_epoch = cur_epoch;
        vk::QueryPool occ_pool{};
        u32 q_slot = 0u;
        const bool has_occ_query =
            is_indexed && r.TryAllocateSceneOccQuery(occ_handoff, occ_pool, q_slot);
        const bool dbg_twosided =
            BbDrawBisect::g_last_draw_twosided.load(std::memory_order_relaxed);
        BbDrawBisect::TorchHandleOverlay torch_ov{};
        const bool has_torch_ov =
            is_indexed && !dbg_twosided && active_state &&
            BbDrawBisect::LookupTorchHandleLocalShadowOverlay(
                active_state->width, active_state->height,
                active_state->depth_stencil_attachment.has_depth, num_indices, torch_ov);
        const vk::CullModeFlags dbg_restore_cull =
            (dbg_twosided || has_torch_ov) ? r.scheduler.GetDynamicState().CurrentCullMode()
                                           : vk::CullModeFlags{};
        const bool dbg_toggle_cull =
            dbg_twosided && (dbg_restore_cull != vk::CullModeFlagBits::eNone);
        if (dbg_toggle_cull) [[unlikely]] {
            r.scheduler.Record([](vk::CommandBuffer cmdbuf) {
                cmdbuf.setCullMode(vk::CullModeFlagBits::eNone);
            });
        }
        if (is_indexed) {
            if (has_occ_query) {
                r.scheduler.Record([handle, need_bind_pipeline, occ_pool, q_slot, num_indices,
                                    num_instances, first_vertex,
                                    first_instance](vk::CommandBuffer cmdbuf) {
                    if (need_bind_pipeline) {
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                    }
                    cmdbuf.beginQuery(occ_pool, q_slot, {});
                    cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                       first_instance);
                    cmdbuf.endQuery(occ_pool, q_slot);
                });
            } else if (need_bind_pipeline) {
                r.scheduler.Record([handle, num_indices, num_instances, first_vertex,
                                    first_instance](vk::CommandBuffer cmdbuf) {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                    cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                       first_instance);
                });
            } else {
                r.scheduler.Record([num_indices, num_instances, first_vertex,
                                    first_instance](vk::CommandBuffer cmdbuf) {
                    cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex),
                                       first_instance);
                });
            }
        } else {
            if (need_bind_pipeline) {
                r.scheduler.Record([handle, num_indices, num_instances, first_vertex,
                                    first_instance](vk::CommandBuffer cmdbuf) {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
                    cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
                });
            } else {
                r.scheduler.Record([num_indices, num_instances, first_vertex,
                                    first_instance](vk::CommandBuffer cmdbuf) {
                    cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
                });
            }
        }
        if (has_torch_ov && dbg_restore_cull != vk::CullModeFlagBits::eNone) [[unlikely]] {
            r.scheduler.Record([torch_ov, num_instances, first_vertex, first_instance,
                                dbg_restore_cull](vk::CommandBuffer cmdbuf) {
                cmdbuf.setCullMode(vk::CullModeFlagBits::eNone);
                cmdbuf.drawIndexed(torch_ov.count0, num_instances, torch_ov.first0,
                                   s32(first_vertex), first_instance);
                cmdbuf.drawIndexed(torch_ov.count1, num_instances, torch_ov.first1,
                                   s32(first_vertex), first_instance);
                cmdbuf.setCullMode(dbg_restore_cull);
            });
        }
        if (dbg_toggle_cull) [[unlikely]] {
            r.scheduler.Record([dbg_restore_cull](vk::CommandBuffer cmdbuf) {
                cmdbuf.setCullMode(dbg_restore_cull);
            });
        }
        }
    }
    }

    bool ended_rp_for_cmp = false;
    if (const auto* post_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        post_ps && active_state) {
        if (post_ps->pgm_hash == 0x00000000f55643deULL) [[unlikely]] {
            if (!drew_csm_norm && r.runtime.CsmDynamicOverlayReady()) {
                r.DrawCsmDynamicOverlay(pipeline, *active_state);
            }
            r.MaybeCaptureVolFogCsmInputs(pipeline, *active_state);
        } else if (post_ps->pgm_hash == 0x00000000d92266b9ULL) [[unlikely]] {
            r.MaybeCaptureVolFogDirLightInputs(pipeline, *active_state);
            if (BbDrawBisect::g_gbuf_rt_cmp_active.load(std::memory_order_relaxed)) [[unlikely]] {
                r.MaybeCaptureGbufRtCompare(pipeline, *active_state);
                r.native_stage_a_pass.valid = false;
                r.native_stage_a_pass.has_dyn = false;
                ended_rp_for_cmp = true;
            }
        } else if (post_ps->pgm_hash == 0x000000003fe9e964ULL) [[unlikely]] {
            r.MaybeCaptureNativeSsrInputs(pipeline, *active_state);
        }
    }

    {
        BB_SECTION(Kick);
        r.ResetBindings(false);
        r.scheduler.KickRecordingBatched();
    }

    // Update pass memo so steady-pass draws skip `PrepareRenderState` / `BeginRendering`.
    if (!is_clear_draw && !ended_rp_for_cmp) {
        r.native_stage_a_pass.valid = true;
        r.native_stage_a_pass.has_dyn = true;
        r.native_stage_a_pass.cb_mask = cur_cb_mask;
        r.native_stage_a_pass.mrt_mask = gkey.mrt_mask;
        r.native_stage_a_pass.color_mode = u32(cur_cmode);
        r.native_stage_a_pass.msaa_samples = cur_msaa;
        r.native_stage_a_pass.depth_write = cur_dwrite;
        r.native_stage_a_pass.writes_stencil = cur_wsten;
        r.native_stage_a_pass.depth_valid = cur_dvalid;
        r.native_stage_a_pass.stencil_valid = cur_svalid;
        r.native_stage_a_pass.cb_uid = r.liverpool->last_cb_uid;
        r.native_stage_a_pass.db_uid = r.liverpool->last_db_uid;
        r.native_stage_a_pass.active_cb_mask = active_cb_mask;
        r.native_stage_a_pass.want_depth = want_depth;
        r.native_stage_a_pass.want_cb0_hint = want_cb0_hint;
        r.native_stage_a_pass.db_extent_raw = r.liverpool->last_db_extent.raw;
        std::memcpy(r.native_stage_a_pass.cb_extent_raw.data(),
                    r.liverpool->last_cb_extent.data(),
                    sizeof(r.native_stage_a_pass.cb_extent_raw));
        r.native_stage_a_pass.last_non_shader_epoch = batch_override ? 0u : cur_ns_epoch;
        r.native_stage_a_pass.targets_sig = cur_targets_sig;
    } else {
        r.native_stage_a_pass.valid = false;
        r.native_stage_a_pass.has_dyn = false;
    }

    r.packet_vsharps = {};
    ++total_.native_draws;
    ++window_.native_draws;
    BbStats::native_stream_draws.fetch_add(1u, std::memory_order_relaxed);
    MaybeLogAudit();
    return true;
}

} // namespace Vulkan
