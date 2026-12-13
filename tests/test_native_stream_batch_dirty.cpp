// SPDX-License-Identifier: GPL-2.0-or-later
// Regression test for Stage 5 NativeStream + batch_override (`VsmShadowMemo`, `LightTileBatcher`,
// `VfxUiBatcher`) Stage-B `Gcn::RegDirty` inductive preservation and `InternStateIdsFromRegs`
// front/back polygon-offset parity.

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "common/assert.h"
#include "cp/cp_reg_inline.h"
#include "gcn/regs.h"
#include "render/direct_states.h"
#include "render/native_stream_consumer.h"

namespace {

using StageBChunks =
    std::array<u32, Gcn::RegDirty::StageBNumChunks * Gcn::RegDirty::StageBChunkWords>;

void CaptureStageBChunks(const Gcn::Regs& regs, StageBChunks& out) noexcept {
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        std::memcpy(&out[bit * Gcn::RegDirty::StageBChunkWords],
                    regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit),
                    Gcn::RegDirty::StageBChunkWords * sizeof(u32));
    }
}

void RestoreStageBChunks(Gcn::Regs& regs, const StageBChunks& in) noexcept {
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        std::memcpy(regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit),
                    &in[bit * Gcn::RegDirty::StageBChunkWords],
                    Gcn::RegDirty::StageBChunkWords * sizeof(u32));
    }
}

void MarkStageBDiffDirty(const StageBChunks& prev, const StageBChunks& next,
                         Gcn::RegDirty& dirty) noexcept {
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        if (std::memcmp(&prev[bit * Gcn::RegDirty::StageBChunkWords],
                        &next[bit * Gcn::RegDirty::StageBChunkWords],
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32)) != 0) {
            if (bit < 64u) {
                dirty.stage_b_mask[0] |= (1ULL << bit);
            } else {
                dirty.stage_b_mask[1] |= (1ULL << (bit - 64u));
            }
            const u32 word_off = Gcn::RegDirty::StageBChunkWordOffset(bit);
            dirty.blocks.set(word_off / Gcn::RegDirty::BlockWords);
        }
    }
}

void ApplyLegacyDrawPacketToStageB(const Gcn::Regs& stage_a_regs, Gcn::RegDirty& dirty,
                                   Gcn::Regs& stage_b_pipe_regs) noexcept {
    if (dirty.reset) {
        stage_b_pipe_regs.SetStageBDefaults();
    }
    u64 m0 = dirty.stage_b_mask[0];
    while (m0 != 0ULL) {
        const u32 bit = static_cast<u32>(std::countr_zero(m0));
        m0 &= (m0 - 1ULL);
        const u32 off = Gcn::RegDirty::StageBChunkWordOffset(bit);
        std::memcpy(stage_b_pipe_regs.reg_array.data() + off, stage_a_regs.reg_array.data() + off,
                    Gcn::RegDirty::StageBChunkWords * sizeof(u32));
    }
    u64 m1 = dirty.stage_b_mask[1];
    while (m1 != 0ULL) {
        const u32 bit = 64u + static_cast<u32>(std::countr_zero(m1));
        m1 &= (m1 - 1ULL);
        const u32 off = Gcn::RegDirty::StageBChunkWordOffset(bit);
        std::memcpy(stage_b_pipe_regs.reg_array.data() + off, stage_a_regs.reg_array.data() + off,
                    Gcn::RegDirty::StageBChunkWords * sizeof(u32));
    }
    dirty.Clear();
}

void VerifyStageBChunksExact(const Gcn::Regs& expected, const Gcn::Regs& actual,
                             const char* label) noexcept {
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        const u32 off = Gcn::RegDirty::StageBChunkWordOffset(bit);
        if (std::memcmp(expected.reg_array.data() + off, actual.reg_array.data() + off,
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32)) != 0) {
            std::fprintf(stderr, "FAIL [%s]: Stage B pipe_regs mismatch at chunk %u (reg 0x%x)\n",
                         label, bit, off);
            std::abort();
        }
    }
}

void TestBatcherInductiveDirtyAcrossNativeAndLegacy() {
    // Test all 8 combinations of (draw0, draw1, draw2) taking NativeDraw (true) vs legacy
    // DrawPacket (false), matching VsmShadowMemo::FinishPendingFace immediately followed by a
    // legacy DrawPacket (`ps_0f61fd27` VSM Blur or `ps_11ffdfb5` Bilateral Shadow Blur).
    for (u32 mask = 0u; mask < 8u; ++mask) {
        Gcn::Regs stage_a{};
        Gcn::Regs stage_b{};
        stage_a.SetDefaults();
        stage_b.SetDefaults();
        Gcn::RegDirty dirty{};
        dirty.track_all_blocks = false;

        // 1. Previous legacy DrawPacket (`ps_38d65b32` / `ps_e55e45eb`) ran with 1920x1080
        // viewport, blend_control[0].enable = 1, color_buffers[0] = 0x100000.
        stage_a.viewports[0].xscale = 960.0f;
        stage_a.viewports[0].yscale = -540.0f;
        stage_a.viewports[0].xoffset = 960.0f;
        stage_a.viewports[0].yoffset = 540.0f;
        stage_a.screen_scissor.bottom_right_x = 1920;
        stage_a.screen_scissor.bottom_right_y = 1080;
        stage_a.blend_control[0].enable = 1u;
        stage_a.color_buffers[0].base_address = 0x1000u;
        dirty.MarkField(stage_a, stage_a.viewports[0]);
        dirty.MarkField(stage_a, stage_a.screen_scissor);
        dirty.MarkField(stage_a, stage_a.blend_control[0]);
        dirty.MarkField(stage_a, stage_a.color_buffers[0]);
        ApplyLegacyDrawPacketToStageB(stage_a, dirty, stage_b);

        // 2. Now VSM shadow pass begins on NativeStream (128x128 target, blend disabled,
        // depth enabled). NativeDraw never clears `dirty` or updates `stage_b`.
        stage_a.viewports[0].xscale = 64.0f;
        stage_a.viewports[0].yscale = -64.0f;
        stage_a.viewports[0].xoffset = 64.0f;
        stage_a.viewports[0].yoffset = 64.0f;
        stage_a.screen_scissor.bottom_right_x = 128;
        stage_a.screen_scissor.bottom_right_y = 128;
        stage_a.blend_control[0].enable = 0u;
        stage_a.depth_control.depth_enable = 1u;
        stage_a.color_buffers[0].base_address = 0x2000u;
        dirty.MarkField(stage_a, stage_a.viewports[0]);
        dirty.MarkField(stage_a, stage_a.screen_scissor);
        dirty.MarkField(stage_a, stage_a.blend_control[0]);
        dirty.MarkField(stage_a, stage_a.depth_control);
        dirty.MarkField(stage_a, stage_a.color_buffers[0]);
        dirty.rs_chunks_deferred = true;
        dirty.ds_chunks_deferred = true;

        std::array<StageBChunks, 3> buffered_draws{};
        for (u32 i = 0; i < 3u; ++i) {
            stage_a.num_indices = 300u + i * 100u;
            stage_a.depth_bounds_min = 0.1f * float(i);
            dirty.MarkField(stage_a, stage_a.num_indices);
            dirty.MarkField(stage_a, stage_a.depth_bounds_min);
            CaptureStageBChunks(stage_a, buffered_draws[i]);
        }

        // 3. `ps_0f61fd27` VSM Blur arrives: same 128x128 viewport/scissor/blend_control[0]=0
        // and same color_buffers[0], only depth_enable=0 and num_indices=3 changed!
        stage_a.depth_control.depth_enable = 0u;
        stage_a.num_indices = 3u;
        dirty.MarkField(stage_a, stage_a.depth_control);
        dirty.MarkField(stage_a, stage_a.num_indices);

        // 4. Flush buffered draws using the inductive diff rule (never calling `dirty.Clear()`).
        StageBChunks caller_chunks{};
        CaptureStageBChunks(stage_a, caller_chunks);
        const StageBChunks* prev_chunks = &caller_chunks;
        for (u32 i = 0; i < 3u; ++i) {
            RestoreStageBChunks(stage_a, buffered_draws[i]);
            MarkStageBDiffDirty(*prev_chunks, buffered_draws[i], dirty);
            const bool takes_native = ((mask >> i) & 1u) != 0u;
            if (!takes_native) {
                ApplyLegacyDrawPacketToStageB(stage_a, dirty, stage_b);
                VerifyStageBChunksExact(stage_a, stage_b, "replayed legacy draw");
            }
            prev_chunks = &buffered_draws[i];
        }
        RestoreStageBChunks(stage_a, caller_chunks);
        MarkStageBDiffDirty(*prev_chunks, caller_chunks, dirty);

        // 5. Deferred flags must survive when all 3 draws took NativeDraw.
        if (mask == 0x7u) {
            ASSERT(dirty.rs_chunks_deferred);
            ASSERT(dirty.ds_chunks_deferred);
        }

        // 6. Immediately following legacy DrawPacket (`ps_0f61fd27` VSM Blur) syncs Stage B.
        // Before the fix, `mask == 0x7u` left stage_b with stale 1920x1080 viewport/scissor,
        // blend_control[0].enable=1, and stale color_buffers[0]=0x1000!
        ApplyLegacyDrawPacketToStageB(stage_a, dirty, stage_b);
        VerifyStageBChunksExact(stage_a, stage_b, "post-batch legacy VSM blur");
        ASSERT(stage_b.viewports[0].xscale == 64.0f);
        ASSERT(stage_b.screen_scissor.bottom_right_x == 128);
        ASSERT(stage_b.blend_control[0].enable == 0u);
        ASSERT(stage_b.color_buffers[0].base_address == 0x2000u);
        ASSERT(stage_b.depth_control.depth_enable == 0u);
    }

    // 7. Verify `dirty.reset` (CLEAR_STATE) survives an all-NativeDraw batch flush.
    {
        Gcn::Regs stage_a{};
        Gcn::Regs stage_b{};
        stage_a.SetDefaults();
        stage_b.SetDefaults();
        stage_b.color_buffers[0].base_address = 0x9999u; // stale pre-CLEAR_STATE target

        Gcn::RegDirty dirty{};
        dirty.track_all_blocks = false;
        dirty.reset = true;

        StageBChunks caller_chunks{};
        CaptureStageBChunks(stage_a, caller_chunks);
        StageBChunks batch_chunks = caller_chunks;
        stage_a.num_indices = 24u;
        CaptureStageBChunks(stage_a, batch_chunks);
        RestoreStageBChunks(stage_a, caller_chunks);

        MarkStageBDiffDirty(caller_chunks, batch_chunks, dirty);
        // NativeDraw leaves `dirty` untouched.
        MarkStageBDiffDirty(batch_chunks, caller_chunks, dirty);
        ASSERT(dirty.reset);

        ApplyLegacyDrawPacketToStageB(stage_a, dirty, stage_b);
        VerifyStageBChunksExact(stage_a, stage_b, "post-batch CLEAR_STATE reset");
        ASSERT(stage_b.color_buffers[0].base_address == 0u);
    }
}

void TestInternStateIdsBackFaceDepthBiasParity() {
    Gcn::Regs regs{};
    regs.SetDefaults();

    // Case 1: Front-face polygon offset enabled -> reads front_offset (0xA2E1) & front_scale (0xA2E0).
    regs.polygon_control.enable_polygon_offset_front = 1u;
    regs.polygon_control.enable_polygon_offset_back = 0u;
    regs.poly_offset.depth_bias = 0.05f;
    regs.poly_offset.front_scale = 32.0f;
    regs.poly_offset.front_offset = 4.0f;
    regs.poly_offset.back_scale = 80.0f;
    regs.poly_offset.back_offset = 9.0f;

    u16 rs_front = 0u, bs_front = 0u, ds_front = 0u;
    Vulkan::InternStateIdsFromRegs(regs, rs_front, bs_front, ds_front);
    ASSERT(rs_front != 0u && bs_front != 0u && ds_front != 0u);
    const auto* crs_front = Vulkan::DirectStates::GetCompiledRasterDyn(rs_front);
    ASSERT(crs_front != nullptr);
    ASSERT(crs_front->depth_bias_enable);
    ASSERT(std::fabs(crs_front->depth_bias_const - 4.0f) < 1e-6f);
    ASSERT(std::fabs(crs_front->depth_bias_slope - 2.0f) < 1e-6f);
    ASSERT(std::fabs(crs_front->depth_bias_clamp - 0.05f) < 1e-6f);

    // Case 2: Back-face-only polygon offset enabled -> must read back_offset (0xA2E3) & back_scale (0xA2E2).
    regs.polygon_control.enable_polygon_offset_front = 0u;
    regs.polygon_control.enable_polygon_offset_back = 1u;

    u16 rs_back = 0u, bs_back = 0u, ds_back = 0u;
    Vulkan::InternStateIdsFromRegs(regs, rs_back, bs_back, ds_back);
    ASSERT(rs_back != 0u && rs_back != rs_front);
    const auto* crs_back = Vulkan::DirectStates::GetCompiledRasterDyn(rs_back);
    ASSERT(crs_back != nullptr);
    ASSERT(crs_back->depth_bias_enable);
    ASSERT(std::fabs(crs_back->depth_bias_const - 9.0f) < 1e-6f);
    ASSERT(std::fabs(crs_back->depth_bias_slope - 5.0f) < 1e-6f);
    ASSERT(std::fabs(crs_back->depth_bias_clamp - 0.05f) < 1e-6f);
}

void TestDeferredDirectStateMarksBatchDirty() {
    Gcn::Regs regs{};
    regs.SetDefaults();
    Gcn::RegDirty dirty{};
    dirty.track_all_blocks = false;
    BbCp::CommandProcessor::DirectStateTrack ds_track{};

    // 1. Apply an initial Scaleform DepthStencil state (stencil_enable=1, zpass=Keep).
    Vulkan::DirectStates::DepthStencilStateDesc ds_a{};
    ds_a.depth_control = 0x1u;     // stencil_enable = 1 (context 0x200 -> chunk 64 = mask[1] bit 0)
    ds_a.stencil_control = 0x0001u; // context 0x10B -> chunk 33 = mask[0] bit 33 (deferred!)
    ds_a.stencil_op_control = 0x00FFFF00u;
    const u16 id_a = Vulkan::DirectStates::InternDepthStencilStateDesc(ds_a);
    ASSERT(id_a != 0u);

    bool pso_chg = false, dyn_chg = false, pso_ns_chg = false;
    BbCp::ApplyDirectStateIdsFastInline(regs, &dirty, false, 2u, id_a, pso_chg, dyn_chg, pso_ns_chg,
                                        &ds_track);
    ASSERT((dirty.batch_stage_b_mask[1] & 1ULL) != 0ULL);        // 0xA200 (depth_control)
    ASSERT((dirty.batch_stage_b_mask[0] & (1ULL << 33)) != 0ULL); // 0xA10B (stencil_control)
    ASSERT(dirty.ds_chunks_deferred);

    // 2. Clear batcher dirty bits (as VfxUiBatcher does on opening a batch) and switch to a
    // second DS state that ONLY modifies deferred `stencil_control` (0xA10B, e.g. Incr vs Decr).
    dirty.Clear();
    dirty.ClearBatchStageBDirty();
    dirty.ds_chunks_deferred = false;

    Vulkan::DirectStates::DepthStencilStateDesc ds_b = ds_a;
    ds_b.stencil_control = 0x0003u; // only deferred 0xA10B changed!
    const u16 id_b = Vulkan::DirectStates::InternDepthStencilStateDesc(ds_b);
    ASSERT(id_b != 0u && id_b != id_a);

    BbCp::ApplyDirectStateIdsFastInline(regs, &dirty, false, 2u, id_b, pso_chg, dyn_chg, pso_ns_chg,
                                        &ds_track);
    ASSERT((dirty.batch_stage_b_mask[0] & (1ULL << 33)) != 0ULL);
    ASSERT((dirty.stage_b_mask[0] & (1ULL << 33)) == 0ULL); // Stage-B sync stays deferred
    ASSERT(dirty.ds_chunks_deferred);

    // 3. Same for deferred RasterState `scissor_enable` (0xA292 -> chunk 82 = mask[1] bit 18).
    Vulkan::DirectStates::RasterStateDesc rs_a{};
    rs_a.scissor_enable = 0u;
    const u16 rs_id_a = Vulkan::DirectStates::InternRasterStateDesc(rs_a);
    Vulkan::DirectStates::RasterStateDesc rs_b = rs_a;
    rs_b.scissor_enable = 1u;
    const u16 rs_id_b = Vulkan::DirectStates::InternRasterStateDesc(rs_b);
    ASSERT(rs_id_a != 0u && rs_id_b != 0u && rs_id_a != rs_id_b);

    BbCp::ApplyDirectStateIdsFastInline(regs, &dirty, false, 0u, rs_id_a, pso_chg, dyn_chg,
                                        pso_ns_chg, &ds_track);
    dirty.Clear();
    dirty.ClearBatchStageBDirty();
    dirty.rs_chunks_deferred = false;

    BbCp::ApplyDirectStateIdsFastInline(regs, &dirty, false, 0u, rs_id_b, pso_chg, dyn_chg,
                                        pso_ns_chg, &ds_track);
    ASSERT((dirty.batch_stage_b_mask[1] & (1ULL << (82u - 64u))) != 0ULL);
    ASSERT((dirty.stage_b_mask[1] & (1ULL << (82u - 64u))) == 0ULL);
    ASSERT(dirty.rs_chunks_deferred);
}

} // namespace

int main() {
    TestBatcherInductiveDirtyAcrossNativeAndLegacy();
    TestInternStateIdsBackFaceDepthBiasParity();
    TestDeferredDirectStateMarksBatchDirty();
    std::printf("native-stream-batch-dirty-test: PASS\n");
    return 0;
}
