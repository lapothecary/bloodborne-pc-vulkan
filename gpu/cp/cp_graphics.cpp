// SPDX-License-Identifier: GPL-2.0-or-later
// bbport cp: graphics submissions: the draw command buffer with the indirect buffers it calls,
// and the constant engine's buffer beside it.

#include <bit>
#include <chrono>
#include <thread>
#include <cstring>

#include <sys/resource.h>

#include <fmt/format.h>

#include "bbport_ce_stats.h"
#include "bbport_free_check.h"
#include "bbport_toggles.h"
#include "bbport_write_log.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/memory.h"
#include "cp/command_processor.h"
#include "cp/cp_diagnostics.h"
#include "cp/cp_packets.h"
#include "cp/cp_reg_inline.h"
#include "cp/cp_tasks.h"
#include "cp/pm4_selftest.h"
#include "platform/interrupts.h"
#include "platform/videoout/videoout.h"
#include "render/vk_draw_pipe.h"
#include "render/vk_draw_prep.h"
#include "buffers/buffer_cache.h"
#include "buffers/direct_buffers.h"
#include "render/cpu2_opt.h"
#include "render/rasterizer.h"
#include "render/direct_states.h"
#include "render/native_stream_shadow.h"
#include "render/vk_mt_direct_recorder.h"

namespace BbCp {

namespace {

using Vulkan::DrawPipe;

constexpr u32 DbZInfo = 0xA010;
constexpr u32 CbColor0Base = 0xA318;
constexpr u32 CbColor0Cmask = 0xA31F;
constexpr u32 CbColorStride = 0xF;
constexpr u32 NopHeader = 0xC0001000; ///< a NOP with one body dword

constexpr u32 ComputeShOffset = 0x200;
constexpr u32 ComputeWords = sizeof(ComputeProgram) / 4;


bool MemSemaphoreInOrder() {
    static const bool on = [] {
        const char* env = std::getenv("BB_MEM_SEMAPHORE_ORDER");
        return !(env && env[0] == '0');
    }();
    return on && Vulkan::Rasterizer::HonestLabels();
}

bool Pipelined(Op op) {
    switch (op) {
    case Op::Nop:
    case Op::ContextControl:
    case Op::ClearState:
    case Op::SetConfigReg:
    case Op::SetContextReg:
    case Op::SetShReg:
    case Op::SetUconfigReg:
    case Op::IndexType:
    case Op::NumInstances:
    case Op::IndexBase:
    case Op::IndexBufferSize:
    case Op::SetBase:
    case Op::DrawIndex2:
    case Op::DrawIndexOffset2:
    case Op::DrawIndexAuto:
    case Op::IndirectBuffer:
    case Op::AcquireMem:
    case Op::PfpSyncMe:
    case Op::IncrementDeCounter:
    case Op::WaitOnCeCounter:
    case Op::EventWrite:     // occlusion results only, no rasterizer state
    case Op::EventWriteEop:  // in order on the recording thread
    case Op::EventWriteEos:
    case Op::Rewind:         // CPU command-buffer gate; no rasterizer state
    case Op::MemSemaphore:   // pipelined via RunInOrder or drained when unmet
    case Op::WaitRegMem:     // waits for the recording thread only while unmet
    case Op::DispatchDirect: // handed over like draws
    case Op::DrawIndirect:
    case Op::DrawIndirectMulti:
    case Op::DrawIndexIndirect:
    case Op::DrawIndexIndirectMulti:
    case Op::DrawIndexIndirectCountMulti:
    case Op::DispatchIndirect:
    case Op::WriteData: // in order on the recording thread
    case Op::CopyData:
    case Op::DmaData:
        return true;
    default:
        return false;
    }
}

} // namespace


namespace {
/// BB_CE_WATCH=addr (diagnostics): constant RAM dumps and WRITE_DATA packets over that address.
void WatchCommandWrite(const char* what, VAddr address, u64 bytes, const void* data) {
    static const VAddr watched = [] {
        const char* env = std::getenv("BB_CE_WATCH");
        return env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    static std::atomic<u32> printed{0};
    if (!watched || watched < address || watched >= address + bytes ||
        printed.fetch_add(1, std::memory_order_relaxed) >= 3000) {
        return;
    }
    const auto* f = static_cast<const float*>(data) + (watched - address) / 4;
    std::printf("CE watch: gpu frame %llu %s %#llx+%llu: %g %g %g %g %g %g\n",
                (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed), what,
                (unsigned long long)address, (unsigned long long)bytes, f[0], f[1], f[2], f[3],
                f[4], f[5]);
}
} // namespace

// ---- Submission start and end ----------------------------------------------------------------

void CommandProcessor::BeginGraphics(Work& work) {
    work.started = true;
    ++flat_invalidation_epoch;
    ++graphics_subm_seq;
    current_draw_is_direct_vk = false;
    const bool top = work.seq != NoSeq;
    if (top && bb_native_stream::ShadowVerifyEnabled()) [[unlikely]] {
        if (!native_stream_shadow) {
            native_stream_shadow = std::make_unique<Vulkan::NativeStreamShadow>();
        }
        native_stream_shadow->BeginSubmission();
    }
    if (top && rasterizer) {
        rasterizer->GetDrawPreparation().BeginSubmission(work.seq, regs, gfx_reg_checksum);
    }
    if (Diagnostics::DcbStatsEnabled()) {
        Diagnostics::ScanDcb(work.dcb, 0);
    }
    cblock.Reset();
    // The constant engine first, so its constants are ready.
    if (!work.ccb.empty()) {
        work.ce.Push(work.ccb, 0);
        work.ce_started = true;
        RunConstantEngine(work);
    }
    // BB_PM4_SELFTEST: test packets before and after the submission, as indirect buffers.
    Pm4SelfTest::Injection selftest{};
    if (top && Pm4SelfTest::Enabled()) {
        selftest = Pm4SelfTest::Next(
            u32(work.dcb.size()),
            {.sync_for_cpu_read = [this](VAddr address, u64 size) { SyncForCpuRead(address, size); },
             .predicated_skips = [this] { return predication.skipped; },
             .occlusion_events = [this] { return rasterizer ? rasterizer->OcclusionEvents() : 0; },
             .submit_compute = [this](VAddr ring, u32 ring_dwords, VAddr read_pointer,
                                      std::span<const u32> words) {
                 const auto slot = asc_queues.insert(ring, reinterpret_cast<u32*>(read_pointer),
                                                     ring_dwords, 1u);
                 *asc_queues[slot].read_addr = 0;
                 SubmitAsc(slot.index + 1, words);
             }});
    }
    if (!selftest.after.empty()) {
        work.walk.Push(selftest.after, 1);
    }
    work.walk.Push(work.dcb, 0, top);
    work.walk.levels[work.walk.top].entered = true; // scanned and reset above
    if (!selftest.before.empty()) {
        work.walk.Push(selftest.before, 1);
    }
}

void CommandProcessor::EndGraphics(Work& work) {
    // The constant engine's buffer to its end.
    while (work.ce_started && RunConstantEngine(work) == Status::Wait) {
    }
    if (work.seq == NoSeq) {
        return;
    }
    if (native_stream_shadow) [[unlikely]] {
        native_stream_shadow->EndSubmission(true);
    }
    if (rasterizer) {
        rasterizer->RetireSubmission(); // prepared draws live until the recording thread is past
        rasterizer->GetDrawPreparation().EndSubmission();
        if (rasterizer->HasUnsubmittedSignals()) {
            rasterizer->SubmitForSignals();
        }
    }
    const u64 sub_idx = BbStats::submissions.fetch_add(1, std::memory_order_relaxed);
    if (BbStats::enabled && (sub_idx & 31ULL) == 0ULL) {
        if (rusage usage{}; getrusage(RUSAGE_THREAD, &usage) == 0) {
            BbStats::gpu_user_us.store(u64(usage.ru_utime.tv_sec) * 1000000 + usage.ru_utime.tv_usec,
                                       std::memory_order_relaxed);
            BbStats::gpu_sys_us.store(u64(usage.ru_stime.tv_sec) * 1000000 + usage.ru_stime.tv_usec,
                                      std::memory_order_relaxed);
            BbStats::gpu_invol_switches.store(usage.ru_nivcsw, std::memory_order_relaxed);
            BbStats::gpu_vol_switches.store(usage.ru_nvcsw, std::memory_order_relaxed);
            BbStats::gpu_minor_faults.store(usage.ru_minflt, std::memory_order_relaxed);
        }
    }
    if (work.copy && BbFreeCheck::Enabled()) {
        Diagnostics::CheckSubmittedCopy(*work.copy, work.seq);
    }
}

namespace {

inline void AuditStageADraw(const Gcn::Regs& regs, const Gcn::CbDbExtent* cb_extents,
                            const u16* cb_uids, u16 db_uid, bool is_direct_vk, u32 op_code) {
    if (!Diagnostics::DcbStatsEnabled()) [[likely]] {
        return;
    }
    const u64 vs_addr = regs.vs_program.Address<VAddr>();
    const u64 ps_addr = regs.ps_program.Address<VAddr>();
    const u32 target_mask = regs.color_target_mask.raw & regs.color_shader_mask.raw;
    u32 mrt_mask = 0u;
    for (u32 i = 0; i < 8u; ++i) {
        if (((target_mask >> (i * 4u)) & 0xFu) != 0u && bool(regs.color_buffers[i])) {
            mrt_mask |= (1u << i);
        }
    }
    u32 rt0_w = cb_extents[0].width;
    u32 rt0_h = cb_extents[0].height;
    if ((rt0_w == 0u || rt0_h == 0u) && bool(regs.color_buffers[0])) {
        rt0_w = regs.color_buffers[0].Pitch();
        rt0_h = regs.color_buffers[0].Height();
    }
    u64 state_sig = u64(mrt_mask) | (u64(regs.reg_array[0xA200]) << 8); // DB_DEPTH_CONTROL
    state_sig ^= (u64(regs.reg_array[0xA201]) * 0x9e3779b97f4a7c15ULL); // CB_COLOR_CONTROL
    state_sig ^= (u64(regs.reg_array[0xA205]) * 0xbf58476d1ce4e5b9ULL); // PA_SU_SC_MODE_CNTL
    state_sig ^= (u64(regs.reg_array[0xA1E0]) * 0x94d049bb133111ebULL); // CB_BLEND0_CONTROL
    state_sig ^= (u64(regs.reg_array[0xA1C5]) * 0x517cc1b727220a95ULL); // SPI_SHADER_COL_FORMAT
    state_sig ^= (u64(regs.reg_array[0xA31C]) * 0x2545f4914f6cdd1dULL); // CB_COLOR0_INFO
    Diagnostics::NoteDrawAudit(is_direct_vk, op_code, vs_addr, ps_addr, mrt_mask, rt0_w, rt0_h,
                               cb_uids[0], db_uid, state_sig);
}

} // namespace

void CommandProcessor::OnStageADraw(bool is_direct_vk, u32 op_code, u32 start_index,
                                    const u32* raw_pkt, u32 raw_dwords) noexcept {
    if (Diagnostics::DcbStatsEnabled()) [[unlikely]] {
        AuditStageADraw(regs, last_cb_extent.data(), last_cb_uid.data(), last_db_uid, is_direct_vk,
                        op_code);
    }
    if (native_stream_shadow) [[unlikely]] {
        if (is_direct_vk) {
            native_stream_shadow->PrepareDirectDraw(op_code, start_index);
        } else {
            native_stream_shadow->RecordLegacyPm4Draw(raw_pkt, raw_dwords);
        }
    }
}

// ---- The walk --------------------------------------------------------------------------------

CommandProcessor::Status CommandProcessor::RunGraphics(Work& work) {
    work.wait_hint = {};
    if (!work.started) {
        BeginGraphics(work);
    }
    static const bool direct_ring = [] {
        const char* env = std::getenv("BB_DIRECT_RING");
        return !(env && env[0] == '0');
    }();
    Walk& walk = work.walk;
    while (!walk.Done()) {
        if (num_commands.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            RunCommands();
        }
        Level& level = walk.levels[walk.top];
        if (!level.entered) {
            // An indirect (or test) buffer begins.
            level.entered = true;
            if (Diagnostics::DcbStatsEnabled()) {
                Diagnostics::ScanDcb({level.at, level.end}, level.depth);
            }
            cblock.Reset();
        }
        if (direct_ring && !work.waiting_at) {
            const bool has_rast = (rasterizer != nullptr);
            const bool need_checksum = has_rast && rasterizer->GetDrawPreparation().Enabled();
            // Track `pipe_dirty.batch_stage_b_mask` in both DrawPipe and UnifiedPipe so
            // VfxUiBatcher / LightTileBatcher observe stencil, scissor, blend, and target changes.
            RegDirty* const dirty_ptr =
                (has_rast && (rasterizer->UseDrawPipe() || rasterizer->UseUnifiedPipe()))
                    ? &pipe_dirty
                    : nullptr;
            const bool fast_inline_reg =
                !need_checksum && (!dirty_ptr || !dirty_ptr->track_all_blocks);
            const bool host_markers = has_rast && rasterizer->HostMarkersEnabled();
            while (level.at < level.end) {
                const u32 hdr = *level.at;
                if ((hdr & 0xC000FF00u) != 0xC0001000u) {
                    break;
                }
                const u32 bw = Header{hdr}.BodyWords();
                if (level.at + 1u + bw > level.end) [[unlikely]] {
                    break;
                }
                level.prev_at = level.at;
                level.prev_header = hdr;
                if (bw >= 2u && level.at[1] == NopPayload::DirectVulkan && has_rast &&
                    !host_markers) [[likely]] {
                    const u32 op_word = level.at[2];
                    const auto vk_op = DirectVk::Op(op_word & 0xFFFFu);
                    switch (vk_op) {
                    case DirectVk::Op::SetStageUserData: {
                        if (bw < 3u || (level.at[3] & 0xFFFFu) >= ComputeShOffset) {
                            break;
                        }
                        if (fast_inline_reg) [[likely]] {
                            const u32 sh_off = level.at[3] & 0xFFFFu;
                            u32 mask = level.at[3] >> 16;
                            const u32 count = bw - 3u;
                            if (static_cast<u32>(std::popcount(mask)) == count) [[likely]] {
                                const u32* const src = level.at + 4u;
                                u32* const base = &regs.reg_array[Bank::Sh + sh_off];
                                u32 diff = 0u;
                                if ((mask & (mask + 1u)) == 0u) [[likely]] {
                                    for (u32 i = 0u; i < count; ++i) {
                                        const u32 v = src[i];
                                        diff |= base[i] ^ v;
                                        base[i] = v;
                                    }
                                } else {
                                    u32 s = 0u;
                                    while (mask != 0u) {
                                        const u32 bit = static_cast<u32>(std::countr_zero(mask));
                                        mask &= (mask - 1u);
                                        const u32 v = src[s++];
                                        diff |= base[bit] ^ v;
                                        base[bit] = v;
                                    }
                                }
                                const bool touches_pgm = (sh_off & 0x3Fu) < 0x0Cu;
                                if (diff != 0u) {
                                    const u32 st = sh_off >> 6;
                                    if (st < 6u) [[likely]] {
                                        ++stage_ud_epoch[st];
                                        if ((op_word & DirectVk::kUdFlagSpecInvariant) == 0u ||
                                            touches_pgm) {
                                            ++direct_state.stage_spec_epoch[st];
                                        }
                                    }
                                }
                                if (touches_pgm) [[unlikely]] {
                                    ++pso_sig_epoch;
                                    ++pso_non_shader_epoch;
                                    ++direct_state.pso_misc_state_epoch;
                                }
                                level.at += 1u + bw;
                                continue;
                            }
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::SetDirectStateIds: {
                        if (fast_inline_reg && bw == 2u) [[likely]] {
                            const u32 kind = (op_word >> 16) & 0xFu;
                            const u16 id = static_cast<u16>((op_word >> 20) & 0x3FFu);
                            if (kind == 3u) {
                                if (id != 0u && direct_state.ps_usage_id == id) [[likely]] {
                                    level.at += 3u;
                                    continue;
                                }
                                direct_state.ps_usage_id = id;
                                if (const auto* u = Vulkan::DirectStates::GetPsUsagePtr(id))
                                    [[likely]] {
                                    u32* const dst = &regs.reg_array[Bank::Context + 0x191u];
                                    const u32* const src = u->dwords.data();
                                    const u32 cnt = u->count;
                                    u32 diff = 0u;
                                    for (u32 i = 0u; i < cnt; ++i) {
                                        const u32 v = src[i];
                                        diff |= dst[i] ^ v;
                                        dst[i] = v;
                                    }
                                    if (diff != 0u) {
                                        ++pso_sig_epoch;
                                    }
                                }
                                level.at += 3u;
                                continue;
                            }
                            if (id != 0u && ((kind == 0u && direct_state.rs_id == id) ||
                                             (kind == 1u && direct_state.bs_id == id) ||
                                             (kind == 2u && direct_state.ds_id == id))) {
                                level.at += 3u;
                                continue;
                            }
                            if (kind <= 2u) [[likely]] {
                                bool pso_chg = false;
                                bool dyn_chg = false;
                                bool pso_ns_chg = false;
                                ApplyDirectStateIdsFastInline(regs, dirty_ptr, false, kind, id,
                                                              pso_chg, dyn_chg, pso_ns_chg,
                                                              &direct_state);
                                if (pso_chg) {
                                    ++pso_sig_epoch;
                                }
                                if (pso_ns_chg) {
                                    ++pso_non_shader_epoch;
                                }
                                if (dyn_chg) {
                                    ++dyn_reg_epoch;
                                }
                                level.at += 3u;
                                continue;
                            }
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::BindPsShader: {
                        if (fast_inline_reg && bw == 14u && ((op_word >> 16) & 1u) != 0u &&
                            ((op_word >> 18) & 1u) == 0u) [[likely]] {
                            const u32* const pay = level.at + 3u;
                            u32* const sh = &regs.reg_array[Bank::Sh + 0x08u];
                            u32 diff = (sh[0] ^ pay[0]) | (sh[1] ^ pay[1]) | (sh[2] ^ pay[2]) |
                                       (sh[3] ^ pay[3]);
                            sh[0] = pay[0];
                            sh[1] = pay[1];
                            sh[2] = pay[2];
                            sh[3] = pay[3];
                            const u32 c17_diff = regs.reg_array[Bank::Context + 0x08Fu] ^ pay[11];
                            diff |= (regs.reg_array[Bank::Context + 0x1C4u] ^ pay[4]) |
                                    (regs.reg_array[Bank::Context + 0x1C5u] ^ pay[5]) |
                                    (regs.reg_array[Bank::Context + 0x1B3u] ^ pay[6]) |
                                    (regs.reg_array[Bank::Context + 0x1B4u] ^ pay[7]) |
                                    (regs.reg_array[Bank::Context + 0x1B6u] ^ pay[8]) |
                                    (regs.reg_array[Bank::Context + 0x1B8u] ^ pay[9]) |
                                    (regs.reg_array[Bank::Context + 0x203u] ^ pay[10]) | c17_diff;
                            regs.reg_array[Bank::Context + 0x1C4u] = pay[4];
                            regs.reg_array[Bank::Context + 0x1C5u] = pay[5];
                            regs.reg_array[Bank::Context + 0x1B3u] = pay[6];
                            regs.reg_array[Bank::Context + 0x1B4u] = pay[7];
                            regs.reg_array[Bank::Context + 0x1B6u] = pay[8];
                            regs.reg_array[Bank::Context + 0x1B8u] = pay[9];
                            regs.reg_array[Bank::Context + 0x203u] = pay[10];
                            regs.reg_array[Bank::Context + 0x08Fu] = pay[11];
                            if (c17_diff != 0u && dirty_ptr) {
                                dirty_ptr->stage_b_mask[0] |= (1ULL << 17);
                                dirty_ptr->batch_stage_b_mask[0] |= (1ULL << 17);
                            }
                            if (diff != 0u) {
                                ++pso_sig_epoch;
                                ++direct_state.stage_spec_epoch[0];
                            }
                            level.at += 15u;
                            continue;
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::BindVsShader: {
                        if (fast_inline_reg && bw == 9u && ((op_word >> 18) & 1u) == 0u) [[likely]] {
                            const u32* const pay = level.at + 3u;
                            u32* const sh = &regs.reg_array[Bank::Sh + 0x48u];
                            u32 diff = (sh[0] ^ pay[0]) | (sh[1] ^ pay[1]) | (sh[2] ^ pay[2]) |
                                       (sh[3] ^ pay[3]);
                            sh[0] = pay[0];
                            sh[1] = pay[1];
                            sh[2] = pay[2];
                            sh[3] = pay[3];
                            const u32 c64_diff = regs.reg_array[Bank::Context + 0x207u] ^ pay[6];
                            diff |= (regs.reg_array[Bank::Context + 0x1B1u] ^ pay[4]) |
                                    (regs.reg_array[Bank::Context + 0x1C3u] ^ pay[5]) | c64_diff;
                            regs.reg_array[Bank::Context + 0x1B1u] = pay[4];
                            regs.reg_array[Bank::Context + 0x1C3u] = pay[5];
                            regs.reg_array[Bank::Context + 0x207u] = pay[6];
                            if (c64_diff != 0u) {
                                if (dirty_ptr) {
                                    dirty_ptr->stage_b_mask[1] |= (1ULL << 0);
                                    dirty_ptr->batch_stage_b_mask[1] |= (1ULL << 0);
                                }
                                ++dyn_reg_epoch;
                            }
                            if (diff != 0u) {
                                ++pso_sig_epoch;
                                ++direct_state.stage_spec_epoch[1];
                            }
                            level.at += 10u;
                            continue;
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::SetContextRegsPacked: {
                        if (fast_inline_reg && bw >= 4u) [[likely]] {
                            bool pso_chg = false;
                            bool dyn_chg = false;
                            bool pso_ns_chg = false;
                            bool misc_chg = false;
                            if (ApplyContextRegsPackedInline(regs, dirty_ptr, false, op_word,
                                                             level.at + 3u, bw - 2u, pso_chg,
                                                             dyn_chg, pso_ns_chg, misc_chg,
                                                             &direct_state)) [[likely]] {
                                if (pso_chg) {
                                    ++pso_sig_epoch;
                                }
                                if (pso_ns_chg) {
                                    ++pso_non_shader_epoch;
                                }
                                if (misc_chg) {
                                    ++direct_state.pso_misc_state_epoch;
                                }
                                if (dyn_chg) {
                                    ++dyn_reg_epoch;
                                }
                                level.at += 1u + bw;
                                continue;
                            }
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::SetIndexState: {
                        if (fast_inline_reg && bw == 6u) [[likely]] {
                            bool pso_chg = false;
                            bool dyn_chg = false;
                            bool pso_ns_chg = false;
                            ApplyIndexStateInline(regs, dirty_ptr, false, level.at + 3u, 4u,
                                                  pso_chg, dyn_chg, pso_ns_chg);
                            if (pso_chg) {
                                ++pso_sig_epoch;
                            }
                            if (pso_ns_chg) {
                                ++pso_non_shader_epoch;
                            }
                            if (dyn_chg) {
                                ++dyn_reg_epoch;
                            }
                            level.at += 7u;
                            continue;
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::SetVgtControl: {
                        if (fast_inline_reg && bw == 2u) [[likely]] {
                            const u32 prim_group_sz_minus_1 = (op_word >> 16) & 0xFFu;
                            const u32 partial_vs_wave_mode = (op_word >> 24) & 1u;
                            WriteRegInline(regs, dirty_ptr, false, Bank::Context + 0x2AAu,
                                           (partial_vs_wave_mode << 16) | prim_group_sz_minus_1);
                            level.at += 3u;
                            continue;
                        }
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::BindEsShader:
                    case DirectVk::Op::BindGsShader:
                    case DirectVk::Op::BindHsShader:
                    case DirectVk::Op::BindLsShader:
                        if (ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state)) [[likely]] {
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    case DirectVk::Op::SetRenderTarget: {
                        const u32 slot = (op_word >> 16) & 0x7u;
                        const bool valid = ((op_word >> 19) & 1u) != 0u;
                        if ((valid && bw == 14u) || (!valid && bw == 2u)) [[likely]] {
                            ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state);
                            if (valid) {
                                last_cb_extent[slot].raw = level.at[14];
                                last_cb_uid[slot] = static_cast<u16>((op_word >> 20) & 0xFFFu);
                            } else {
                                last_cb_uid[slot] = 0u;
                            }
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::SetDepthRenderTarget: {
                        const bool valid = ((op_word >> 16) & 1u) != 0u;
                        if ((valid && bw == 15u) || (!valid && bw == 2u)) [[likely]] {
                            ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state);
                            if (valid) {
                                last_db_extent.raw = level.at[15];
                                last_db_uid = static_cast<u16>((op_word >> 20) & 0xFFFu);
                            } else {
                                last_db_extent.raw = 0u;
                                last_db_uid = 0u;
                            }
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::DrawIndexed:
                        if (bw == 6u) [[likely]] {
                            if (fast_inline_reg) [[likely]] {
                                DirectVk::DrawIndexedArgs a{};
                                std::memcpy(&a, level.at + 3u, sizeof(a));
                                const u32 base_vtx = static_cast<u32>(a.base_vertex);
                                const bool chg_idx_off =
                                    (regs.reg_array[Reg::VgtIndxOffset] != base_vtx);
                                const bool chg_inst =
                                    (regs.reg_array[Reg::VgtNumInstances] != a.instance_count);
                                const bool chg_max =
                                    (regs.reg_array[Reg::VgtDmaMaxSize] != a.index_count);
                                const bool chg_num =
                                    (regs.reg_array[Reg::VgtNumIndices] != a.index_count);
                                const bool chg_init = (regs.reg_array[Reg::VgtDrawInitiator] != 0u);
                                regs.reg_array[Reg::VgtIndxOffset] = base_vtx;
                                regs.reg_array[Reg::VgtNumInstances] = a.instance_count;
                                regs.reg_array[Reg::VgtDmaMaxSize] = a.index_count;
                                regs.reg_array[Reg::VgtNumIndices] = a.index_count;
                                regs.reg_array[Reg::VgtDrawInitiator] = 0u;
                                if (dirty_ptr) {
                                    dirty_ptr->stage_b_mask[0] |=
                                        (chg_idx_off ? (1ULL << 32) : 0ULL) |
                                        (chg_init ? (1ULL << 63) : 0ULL);
                                    dirty_ptr->stage_b_mask[1] |=
                                        (chg_max ? (1ULL << (83 - 64)) : 0ULL) |
                                        ((chg_inst || chg_num) ? (1ULL << (116 - 64)) : 0ULL);
                                }
                            } else {
                                ApplyGraphicsRegisterPacket(
                                    regs, level.at, gfx_reg_checksum, dirty_ptr, need_checksum,
                                    &pso_sig_epoch, &dyn_reg_epoch, &pso_non_shader_epoch,
                                    stage_ud_epoch.data(), &flat_invalidation_epoch, &direct_state);
                            }
                            const auto* prepared = level.prepared
                                                       ? rasterizer->GetDrawPreparation().NextDraw()
                                                       : nullptr;
                            if (!PredicationSkips(hdr)) [[likely]] {
                                current_draw_is_direct_vk = true;
                                OnStageADraw(true, u32(DirectVk::Op::DrawIndexed), level.at[5]);
                                rasterizer->Draw(true, level.at[5], prepared);
                            }
                            level.at += 7u;
                            continue;
                        }
                        break;
                    case DirectVk::Op::DrawAuto:
                        if (bw == 5u) [[likely]] {
                            if (fast_inline_reg) [[likely]] {
                                DirectVk::DrawAutoArgs a{};
                                std::memcpy(&a, level.at + 3u, sizeof(a));
                                const u32 start_vtx = static_cast<u32>(a.start_vertex);
                                const bool chg_idx_off =
                                    (regs.reg_array[Reg::VgtIndxOffset] != start_vtx);
                                const bool chg_inst =
                                    (regs.reg_array[Reg::VgtNumInstances] != a.instance_count);
                                const bool chg_num =
                                    (regs.reg_array[Reg::VgtNumIndices] != a.vertex_count);
                                const bool chg_init = (regs.reg_array[Reg::VgtDrawInitiator] != 2u);
                                regs.reg_array[Reg::VgtIndxOffset] = start_vtx;
                                regs.reg_array[Reg::VgtNumInstances] = a.instance_count;
                                regs.reg_array[Reg::VgtNumIndices] = a.vertex_count;
                                regs.reg_array[Reg::VgtDrawInitiator] = 2u;
                                if (dirty_ptr) {
                                    dirty_ptr->stage_b_mask[0] |=
                                        (chg_idx_off ? (1ULL << 32) : 0ULL) |
                                        (chg_init ? (1ULL << 63) : 0ULL);
                                    dirty_ptr->stage_b_mask[1] |=
                                        ((chg_inst || chg_num) ? (1ULL << (116 - 64)) : 0ULL);
                                }
                            } else {
                                ApplyGraphicsRegisterPacket(
                                    regs, level.at, gfx_reg_checksum, dirty_ptr, need_checksum,
                                    &pso_sig_epoch, &dyn_reg_epoch, &pso_non_shader_epoch,
                                    stage_ud_epoch.data(), &flat_invalidation_epoch, &direct_state);
                            }
                            const auto* prepared = level.prepared
                                                       ? rasterizer->GetDrawPreparation().NextDraw()
                                                       : nullptr;
                            if (!PredicationSkips(hdr)) [[likely]] {
                                current_draw_is_direct_vk = true;
                                OnStageADraw(true, u32(DirectVk::Op::DrawAuto));
                                rasterizer->Draw(false, 0u, prepared);
                            }
                            level.at += 6u;
                            continue;
                        }
                        break;
                    case DirectVk::Op::DrawIndexAddr:
                        if (bw == 6u) [[likely]] {
                            ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state);
                            const auto* prepared = level.prepared
                                                       ? rasterizer->GetDrawPreparation().NextDraw()
                                                       : nullptr;
                            if (!PredicationSkips(hdr)) [[likely]] {
                                current_draw_is_direct_vk = true;
                                OnStageADraw(true, u32(DirectVk::Op::DrawIndexAddr));
                                rasterizer->Draw(true, 0u, prepared);
                            }
                            level.at += 7u;
                            continue;
                        }
                        break;
                    case DirectVk::Op::DrawBundle:
                        if (bw >= 7u) [[likely]] {
                            ApplyGraphicsRegisterPacket(regs, level.at, gfx_reg_checksum, dirty_ptr,
                                                        need_checksum, &pso_sig_epoch,
                                                        &dyn_reg_epoch, &pso_non_shader_epoch,
                                                        stage_ud_epoch.data(),
                                                        &flat_invalidation_epoch,
                                                        &direct_state);
                            const auto* prepared = level.prepared
                                                       ? rasterizer->GetDrawPreparation().NextDraw()
                                                       : nullptr;
                            if (!PredicationSkips(hdr)) [[likely]] {
                                const u32 draw_kind = (op_word >> 16) & 0xFu;
                                const bool is_indexed = (draw_kind != 1u);
                                const u32 start_idx = (draw_kind == 0u) ? level.at[bw - 1u] : 0u;
                                current_draw_is_direct_vk = true;
                                OnStageADraw(true, u32(DirectVk::Op::DrawBundle), start_idx);
                                rasterizer->Draw(is_indexed, start_idx, prepared);
                            }
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    case DirectVk::Op::CopyBufferBatch: {
                        const u32 count = op_word >> 16;
                        if (count > 0u && count <= 32u && bw == 2u + count * 6u) [[likely]] {
                            const u32* const raw_regs = level.at + 3u;
                            rasterizer->NotifyVsmBeforeCopyBatch(raw_regs, count);
                            rasterizer->NotePendingCopySrcBatch(raw_regs, count);
                            const bool queued = rasterizer->RunInOrder(
                                &Tasks::DirectVkCopyBatchTask, level.at + 2u,
                                (1u + count * 6u) * sizeof(u32), BbToggle::PipelinedMemoryWrites,
                                false);
                            bool need_flat_inv = !BbCpu2Opt::Enabled();
                            for (u32 i = 0; i < count; ++i) {
                                DirectVk::CopyRegion reg{};
                                std::memcpy(&reg, raw_regs + i * 6u, sizeof(reg));
                                if (reg.dst_va && reg.byte_size) {
                                    const bool is_native =
                                        VideoCore::DirectBuffers::IsNativeOwnedAddress(reg.dst_va);
                                    const bool overlaps_cue =
                                        VideoCore::DirectBuffers::OverlapsTransientCueHeap(
                                            reg.dst_va, reg.byte_size);
                                    if (!is_native || overlaps_cue) [[unlikely]] {
                                        need_flat_inv = true;
                                    }
                                    if (queued) {
                                        rasterizer->NotePendingGpuWrite(reg.dst_va, reg.byte_size,
                                                                        false);
                                    }
                                    if (!is_native && !overlaps_cue) [[unlikely]] {
                                        rasterizer->NoteCopyIntoMemory(reg.dst_va, reg.byte_size);
                                    }
                                }
                            }
                            if (need_flat_inv) [[unlikely]] {
                                ++flat_invalidation_epoch;
                            } else {
                                ++BbCpu2Opt::g_counters.flat_inv_skips;
                            }
                            rasterizer->NoteStageACpuCopyBatch(raw_regs, count);
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::ReleaseLabelsBatch: {
                        const u32 count = op_word >> 16;
                        if (!BbFreeCheck::Enabled() && count > 0u && count <= 32u &&
                            bw == 2u + count * 2u) [[likely]] {
                            std::array<VAddr, 32> addrs{};
                            std::memcpy(addrs.data(), level.at + 3u, count * sizeof(VAddr));
                            if (rasterizer->RunInOrder(&Tasks::DirectVkReleaseLabelsBatchTask,
                                                       level.at + 2u,
                                                       (1u + count * 2u) * sizeof(u32),
                                                       BbToggle::PipelinedTasks, false)) {
                                DropReachedFences();
                                for (u32 i = 0; i < count; ++i) {
                                    NotePending(addrs[i], 0ULL, 8u, true);
                                }
                            }
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    case DirectVk::Op::ReleaseU32LabelsBatch: {
                        const u32 count = op_word >> 16;
                        if (!BbFreeCheck::Enabled() && count > 0u && count <= 32u &&
                            bw == 3u + count * 2u) [[likely]] {
                            const u32 value = level.at[3];
                            std::array<VAddr, 32> addrs{};
                            std::memcpy(addrs.data(), level.at + 4u, count * sizeof(VAddr));
                            if (rasterizer->RunInOrder(&Tasks::DirectVkReleaseU32LabelsBatchTask,
                                                       level.at + 2u,
                                                       (2u + count * 2u) * sizeof(u32),
                                                       BbToggle::PipelinedTasks, false)) {
                                DropReachedFences();
                                for (u32 i = 0; i < count; ++i) {
                                    NotePending(addrs[i], value, 4u, true);
                                }
                            }
                            level.at += 1u + bw;
                            continue;
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
                const Step step = Graphics(work, level, level.at, bw);
                if (step == Step::Next) [[likely]] {
                    level.at += 1u + bw;
                } else if (step == Step::Wait) {
                    return Status::Wait;
                }
            }
        }
        if (level.at >= level.end) {
            --walk.top;
            continue;
        }
        const u32 header = *level.at;
        const u32 type = header >> 30;
        if (type == 2) { // filler
            ++level.at;
            continue;
        }
        if (type != 3) {
            // The game may still be writing this buffer (a packet written after the walk began):
            // it is read again for a few milliseconds before it counts as bad. A buffer that stays
            // bad is reported as before, with the time it was waited.
            {
                BbSections::PauseADecodeScope pause_decode;
                static const long wait_us = [] {
                    const char* env = std::getenv("BB_PM4_WAIT_US");
                    return env ? std::atol(env) : 20000L;
                }();
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(wait_us);
                while (*level.at >> 30 != 3 && *level.at >> 30 != 2 &&
                       std::chrono::steady_clock::now() < until) {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
                if (*level.at >> 30 == 3 || *level.at >> 30 == 2) {
                    std::printf("PM4: the dword at %p was not a packet header at first, now %#x (the "
                                "game was still writing)\n", static_cast<const void*>(level.at), *level.at);
                    continue;
                }
            }
            // The packet before was walked with another header than memory holds now: the game wrote
            // it again after (or while) we read it, the tail of its body counted as the next packets.
            // A register-setting packet is walked again with the header as it is now (setting them
            // twice is the same as once). BB_PM4_RECOVER=0: stop as before.
            static const bool recover = [] {
                const char* env = std::getenv("BB_PM4_RECOVER");
                return !(env && env[0] == '0');
            }();
            if (recover && level.prev_at && level.recoveries < 4 && *level.prev_at != level.prev_header) {
                const Op prev_op = Header{level.prev_header}.Opcode();
                if (prev_op == Op::SetShReg || prev_op == Op::SetContextReg ||
                    prev_op == Op::SetUconfigReg) {
                    std::printf("PM4: the header at %p changed after it was walked (%#x, now %#x): the packet "
                                "is walked again\n", static_cast<const void*>(level.prev_at),
                                level.prev_header, *level.prev_at);
                    ++level.recoveries;
                    level.at = level.prev_at;
                    level.prev_at = nullptr;
                    continue;
                }
            }
            Diagnostics::ReportBadPacket(reinterpret_cast<uintptr_t>(level.begin),
                                         size_t(level.end - level.begin), level.at, work.seq,
                                         level.depth, work.copy.get());
            UNREACHABLE_MSG("PM4 type {} packet ({:#x})", type, header);
        }
        level.prev_at = level.at;
        level.prev_header = header;
        const u32 body_words = Header{header}.BodyWords();
        if (level.at + 1 + body_words > level.end) {
            LOG_ERROR(Render, "PM4 packet past the end of its buffer ({} dwords left)",
                      level.end - level.at);
            level.at = level.end;
            continue;
        }
        switch (Graphics(work, level, level.at, body_words)) {
        case Step::Next:
            level.at += 1 + body_words;
            break;
        case Step::Moved:
            break;
        case Step::Wait:
            return Status::Wait;
        }
    }
    EndGraphics(work);
    return Status::Done;
}

// ---- Graphics packets ------------------------------------------------------------------------

CommandProcessor::Step CommandProcessor::Graphics(Work& work, Level& level, const u32* packet,
                                                  u32 body_words) {
    const u32 header = packet[0];
    const u32* body = packet + 1;
    const Op op = Header{header}.Opcode();
    // A packet that waited is tried again: its registers and drain are done already.
    const bool retry = work.waiting_at == packet;
    if (!retry) {
        const bool need_checksum = rasterizer && rasterizer->GetDrawPreparation().Enabled();
        const bool use_draw_pipe = rasterizer && rasterizer->UseDrawPipe();
        const bool need_dirty = use_draw_pipe || (rasterizer && rasterizer->UseUnifiedPipe());
        const bool handled_completely = ApplyGraphicsRegisterPacket(
            regs, packet, gfx_reg_checksum, need_dirty ? &pipe_dirty : nullptr, need_checksum,
            &pso_sig_epoch, &dyn_reg_epoch, &pso_non_shader_epoch, stage_ud_epoch.data(),
            &flat_invalidation_epoch, &direct_state);
        // UnifiedPipe has no Stage-B pipe_regs shadow; never leave DrawPipe's reset flag sticky.
        if (need_dirty && !use_draw_pipe) {
            pipe_dirty.reset = false;
        }
        if (handled_completely) {
            return Step::Next;
        }
        if (op != Op::Nop && op != Op::SetContextReg) {
            ++flat_invalidation_epoch;
        }
        // Not before earlier fences either: these may write guest memory.
        if (op != Op::Nop && rasterizer && !Pipelined(op) &&
            !(op == Op::DmaData && DmaData::From(body).DstLow() == 0x3022C)) [[unlikely]] {
            rasterizer->DrainDrawPipe(u32(op));
            rasterizer->WaitDeferredSignals();
        }
    }
    work.waiting_at = nullptr;
    const auto wait = [&] {
        work.waiting_at = packet;
        return Step::Wait;
    };

    switch (op) {
    case Op::Nop: {
        if (body_words == 1) {
            break;
        }
        switch (body[0]) {
        case NopPayload::PatchedFlip:
            // After the writes before it (the display buffer's label, maybe still queued).
            if (rasterizer) {
                rasterizer->RunInOrder(&Tasks::FlipTask, packet, sizeof(u32),
                                       BbToggle::PipelinedMemoryWrites, false);
            } else {
                BbIrq::Raise(BbIrq::Line::GfxFlip);
            }
            break;
        case NopPayload::MarkerPush:
        case NopPayload::ColorMarkerPush:
            if (guest_markers_enabled && rasterizer) {
                const u32 bytes = (body_words - 1) * 2;
                const std::string_view label{reinterpret_cast<const char*>(body + 1), bytes};
                if (body[0] == NopPayload::MarkerPush) {
                    rasterizer->ScopeMarkerBegin(label, true);
                } else {
                    u32 color;
                    std::memcpy(&color, reinterpret_cast<const u8*>(body + 1) + bytes,
                                sizeof(color));
                    rasterizer->ScopedMarkerInsertColor(label, color, true);
                }
            }
            break;
        case NopPayload::MarkerPop:
            if (guest_markers_enabled && rasterizer) {
                rasterizer->ScopeMarkerEnd(true);
            }
            break;
        case NopPayload::DirectVulkan:
            if (body_words >= 2u) {
                const u32 op_word = body[1];
                const auto vk_op = DirectVk::Op(op_word & 0xFFFFu);
                switch (vk_op) {
                case DirectVk::Op::SetStageUserData: {
                    // Graphics stages applied in ApplyGraphicsRegisterPacket; CS stage updates cs_state.
                    if (body_words >= 3u) {
                        const u32 sh_offset = body[2] & 0xFFFFu;
                        if (sh_offset >= ComputeShOffset && sh_offset <= ComputeShOffset + ComputeWords) {
                            u32 mask = body[2] >> 16;
                            const u32 count = body_words - 3u;
                            if (static_cast<u32>(__builtin_popcount(mask)) == count) {
                                auto* state = reinterpret_cast<u32*>(&queues[GfxQueueId].cs_state);
                                const u32 base = sh_offset - ComputeShOffset;
                                if ((mask & (mask + 1u)) == 0u &&
                                    (base + count) * sizeof(u32) <= sizeof(ComputeProgram)) {
                                    std::memcpy(&state[base], body + 3u, count * sizeof(u32));
                                } else {
                                    u32 src = 3u;
                                    while (mask != 0u) {
                                        const u32 bit = static_cast<u32>(__builtin_ctz(mask));
                                        mask &= (mask - 1u);
                                        if ((base + bit) * sizeof(u32) < sizeof(ComputeProgram)) {
                                            state[base + bit] = body[src];
                                        }
                                        ++src;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::BindCsShader: {
                    if (body_words == 9u) {
                        auto* state = reinterpret_cast<u32*>(&queues[GfxQueueId].cs_state);
                        state[0x20Cu - ComputeShOffset] = body[2];
                        state[0x20Du - ComputeShOffset] = body[3];
                        state[0x212u - ComputeShOffset] = body[4];
                        state[0x213u - ComputeShOffset] = body[5];
                        state[0x207u - ComputeShOffset] = body[6];
                        state[0x208u - ComputeShOffset] = body[7];
                        state[0x209u - ComputeShOffset] = body[8];
                    }
                    break;
                }
                case DirectVk::Op::InitDefaultHardwareState: {
                    if (body_words == 2u) {
                        const u32 gen = (op_word >> 16) & 0xFFu;
                        if (gen <= 5u) {
                            last_cb_uid.fill(0u);
                            last_db_uid = 0u;
                        }
                        if (gen <= 3u || gen == 6u) {
                            auto* state = reinterpret_cast<u32*>(&queues[GfxQueueId].cs_state);
                            state[0x216u - ComputeShOffset] = 0xFFFFFFFFu;
                            state[0x217u - ComputeShOffset] = 0xFFFFFFFFu;
                            state[0x215u - ComputeShOffset] = (gen == 6u) ? 0x170u : 0u;
                        }
                    }
                    break;
                }
                case DirectVk::Op::SetContextRegsPacked:
                case DirectVk::Op::SetIndexState:
                case DirectVk::Op::BindVsShader:
                case DirectVk::Op::BindPsShader:
                case DirectVk::Op::BindEsShader:
                case DirectVk::Op::BindGsShader:
                case DirectVk::Op::BindHsShader:
                case DirectVk::Op::BindLsShader:
                case DirectVk::Op::SetVgtControl:
                case DirectVk::Op::SetDirectStateIds:
                    // Applied in ApplyGraphicsRegisterPacket (including DrawPreparation).
                    break;
                case DirectVk::Op::SetRenderTarget: {
                    const u32 slot = (op_word >> 16) & 0x7u;
                    const bool valid = ((op_word >> 19) & 1u) != 0u;
                    if (valid && body_words == 14u) {
                        last_cb_extent[slot].raw = body[13];
                        last_cb_uid[slot] = static_cast<u16>((op_word >> 20) & 0xFFFu);
                    } else if (!valid && body_words == 2u) {
                        last_cb_uid[slot] = 0u;
                    }
                    break;
                }
                case DirectVk::Op::SetDepthRenderTarget: {
                    const bool valid = ((op_word >> 16) & 1u) != 0u;
                    if (valid && body_words == 15u) {
                        last_db_extent.raw = body[14];
                        last_db_uid = static_cast<u16>((op_word >> 20) & 0xFFFu);
                    } else if (!valid && body_words == 2u) {
                        last_db_extent.raw = 0u;
                        last_db_uid = 0u;
                    }
                    break;
                }
                case DirectVk::Op::DrawBundle: {
                    if (rasterizer && body_words >= 7u) {
                        const u32 draw_kind = (op_word >> 16) & 0xFu;
                        const bool is_indexed = (draw_kind != 1u);
                        const u32 start_idx = (draw_kind == 0u) ? body[body_words - 2u] : 0u;
                        const auto* prepared =
                            level.prepared ? rasterizer->GetDrawPreparation().NextDraw() : nullptr;
                        if (!PredicationSkips(header)) {
                            current_draw_is_direct_vk = true;
                            OnStageADraw(true, u32(DirectVk::Op::DrawBundle), start_idx);
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDrawBundle", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(is_indexed, start_idx, prepared); });
                            } else {
                                rasterizer->Draw(is_indexed, start_idx, prepared);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::ExecuteSecondaryCmds: {
                    if (rasterizer && body_words == 6u) {
                        DirectVk::ExecuteSecondaryArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        const u32 recorded_draws = args.worker_and_draws >> 8;
                        if (recorded_draws != 0u) {
                            BbStats::draws.fetch_add(recorded_draws, std::memory_order_relaxed);
                        }
                        if ((args.occ_and_flags & DirectVk::kExecSecondaryFlagSyncRegs) != 0u) {
                            if (auto* rec = Vulkan::VkMtDirectRecorder::ActiveInstance()) {
                                if (const auto* meta = rec->LookupCompletedPass(
                                        args.worker_and_draws & 0xFFu, args.cmd_seq);
                                    meta && meta->has_end_sync) {
                                    if (meta->end_reset) {
                                        last_cb_extent.fill(CbDbExtent{});
                                        last_db_extent.raw = 0u;
                                        last_cb_uid.fill(0u);
                                        last_db_uid = 0u;
                                        auto* cs =
                                            reinterpret_cast<u32*>(&queues[GfxQueueId].cs_state);
                                        cs[0x216u - ComputeShOffset] = 0xFFFFFFFFu;
                                        cs[0x217u - ComputeShOffset] = 0xFFFFFFFFu;
                                        cs[0x215u - ComputeShOffset] = 0u;
                                    }
                                    u8 cb_mask = meta->end_cb_written_mask;
                                    while (cb_mask != 0u) {
                                        const u32 cb = static_cast<u32>(std::countr_zero(cb_mask));
                                        cb_mask &= static_cast<u8>(cb_mask - 1u);
                                        last_cb_extent[cb] = meta->end_cb_extent[cb];
                                        last_cb_uid[cb] = meta->end_cb_uid[cb];
                                    }
                                    if (meta->end_db_written) {
                                        last_db_extent = meta->end_db_extent;
                                        last_db_uid = meta->end_db_uid;
                                    }
                                    rasterizer->InvalidateStageARtMeta();
                                }
                            }
                        }
                        rasterizer->FlushVsmShadowMemo("exec_secondary");
                        rasterizer->FlushLightTileBatches();
                        rasterizer->FlushVfxUiBatches();
                        rasterizer->RunInOrder(&Tasks::DirectVkExecuteSecondaryTask, body + 2u,
                                               sizeof(args), BbToggle::PipelinedTasks, false);
                    }
                    break;
                }
                case DirectVk::Op::DrawIndexed: {
                    if (rasterizer && body_words == 6u) {
                        DirectVk::DrawIndexedArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        const auto* prepared =
                            level.prepared ? rasterizer->GetDrawPreparation().NextDraw() : nullptr;
                        if (!PredicationSkips(header)) {
                            current_draw_is_direct_vk = true;
                            OnStageADraw(true, u32(DirectVk::Op::DrawIndexed), args.start_index);
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDrawIndexed", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(true, args.start_index, prepared); });
                            } else {
                                rasterizer->Draw(true, args.start_index, prepared);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::ReleaseLabelsBatch: {
                    const u32 count = op_word >> 16;
                    if (rasterizer && count > 0 && count <= 32 && body_words == 2u + count * 2u) {
                        std::array<VAddr, 32> addrs{};
                        std::memcpy(addrs.data(), body + 2u, count * sizeof(VAddr));
                        if (BbFreeCheck::Enabled()) {
                            for (u32 i = 0; i < count; ++i) {
                                BbFreeCheck::NoteFenceDecoded(addrs[i], 0ULL, packet, packet,
                                                              work.seq);
                            }
                        }
                        if (rasterizer->RunInOrder(&Tasks::DirectVkReleaseLabelsBatchTask,
                                                   body + 1u, (1u + count * 2u) * sizeof(u32),
                                                   BbToggle::PipelinedTasks, false)) {
                            DropReachedFences();
                            for (u32 i = 0; i < count; ++i) {
                                NotePending(addrs[i], 0ULL, 8u, true);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::ReleaseU32LabelsBatch: {
                    const u32 count = op_word >> 16;
                    if (rasterizer && count > 0 && count <= 32 && body_words == 3u + count * 2u) {
                        const u32 value = body[2];
                        std::array<VAddr, 32> addrs{};
                        std::memcpy(addrs.data(), body + 3u, count * sizeof(VAddr));
                        if (BbFreeCheck::Enabled()) {
                            for (u32 i = 0; i < count; ++i) {
                                BbFreeCheck::NoteFenceDecoded(addrs[i], value, packet, packet,
                                                              work.seq);
                            }
                        }
                        if (rasterizer->RunInOrder(&Tasks::DirectVkReleaseU32LabelsBatchTask,
                                                   body + 1u, (2u + count * 2u) * sizeof(u32),
                                                   BbToggle::PipelinedTasks, false)) {
                            DropReachedFences();
                            for (u32 i = 0; i < count; ++i) {
                                NotePending(addrs[i], value, 4u, true);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::TimestampQuery: {
                    const u32 query_op = op_word >> 16;
                    if (rasterizer && body_words == 4u && query_op <= 2u) {
                        VAddr base_addr = 0;
                        std::memcpy(&base_addr, body + 2u, sizeof(VAddr));
                        base_addr &= 0xFFFFFFFFFFULL;
                        if (base_addr != 0 && (base_addr & 0x7ULL) == 0ULL) {
                            if (BbFreeCheck::Enabled()) {
                                if (query_op <= 1u) {
                                    const VAddr ts_addr =
                                        base_addr + (query_op == 0u ? 0x10ULL : 0x08ULL);
                                    BbFreeCheck::NoteFenceDecoded(ts_addr, 0ULL, packet, packet,
                                                                  work.seq);
                                }
                                if (query_op >= 1u) {
                                    BbFreeCheck::NoteFenceDecoded(base_addr, 1ULL, packet, packet,
                                                                  work.seq);
                                }
                            }
                            const Tasks::DirectTimestampEvent ev{base_addr, query_op, 0u};
                            if (rasterizer->RunInOrder(&Tasks::DirectVkTimestampQueryTask, &ev,
                                                       sizeof(ev), BbToggle::PipelinedTasks,
                                                       false) &&
                                query_op >= 1u) {
                                DropReachedFences();
                                NotePending(base_addr, 1ULL, 8u, true);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::OcclusionQuery: {
                    const u32 query_op = op_word >> 16;
                    if (rasterizer && body_words == 4u && query_op <= 2u) {
                        VAddr base_addr = 0;
                        std::memcpy(&base_addr, body + 2u, sizeof(VAddr));
                        base_addr &= 0xFFFFFFFFFFULL;
                        if (base_addr != 0 && (base_addr & 0xFULL) == 0ULL) {
                            const u64 clear_bytes = u64(num_counter_pairs) * 16ULL;
                            if (Vulkan::Rasterizer::OcclusionTranslated()) {
                                const Tasks::DirectOcclusionEvent occ{base_addr, num_counter_pairs,
                                                                      query_op};
                                const bool queued = rasterizer->RunInOrder(
                                    &Tasks::DirectVkOcclusionQueryTask, &occ, sizeof(occ),
                                    BbToggle::PipelinedMemoryWrites, false);
                                if (queued && query_op != 1u) {
                                    rasterizer->NotePendingGpuWrite(base_addr, clear_bytes);
                                }
                            } else if (query_op <= 1u) {
                                rasterizer->FlushLightTileBatches();
                                constexpr u64 Valid = 0x8000000000000000ull;
                                constexpr u64 Step = 0x2FFFFFFull;
                                if (query_op == 0u) {
                                    std::memset(reinterpret_cast<void*>(base_addr), 0, clear_bytes);
                                }
                                auto* counters = reinterpret_cast<u64*>(
                                    base_addr + (query_op == 1u ? 8ULL : 0ULL));
                                for (u32 i = 0; i < num_counter_pairs; ++i, counters += 2) {
                                    *counters = pixel_counter | Valid;
                                    rasterizer->NoteLateCommandWrite(
                                        reinterpret_cast<VAddr>(counters), counters, sizeof(u64));
                                }
                                pixel_counter += Step;
                            } else {
                                std::memset(reinterpret_cast<void*>(base_addr), 0, clear_bytes);
                                rasterizer->NoteLateCommandWrite(
                                    base_addr, reinterpret_cast<const void*>(base_addr),
                                    clear_bytes);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::CopyBufferBatch: {
                    const u32 count = op_word >> 16;
                    if (rasterizer && count > 0 && count <= 32 && body_words == 2u + count * 6u) {
                        rasterizer->NotifyVsmBeforeCopyBatch(body + 2u, count);
                        rasterizer->NotePendingCopySrcBatch(body + 2u, count);
                        const bool queued = rasterizer->RunInOrder(
                            &Tasks::DirectVkCopyBatchTask, body + 1, (1u + count * 6u) * sizeof(u32),
                            BbToggle::PipelinedMemoryWrites, false);
                        bool need_flat_inv = !BbCpu2Opt::Enabled();
                        for (u32 i = 0; i < count; ++i) {
                            DirectVk::CopyRegion reg{};
                            std::memcpy(&reg, body + 2u + i * 6u, sizeof(reg));
                            if (reg.dst_va && reg.byte_size) {
                                const bool is_native =
                                    VideoCore::DirectBuffers::IsNativeOwnedAddress(reg.dst_va);
                                const bool overlaps_cue =
                                    VideoCore::DirectBuffers::OverlapsTransientCueHeap(
                                        reg.dst_va, reg.byte_size);
                                if (!is_native || overlaps_cue) [[unlikely]] {
                                    need_flat_inv = true;
                                }
                                if (queued) {
                                    rasterizer->NotePendingGpuWrite(reg.dst_va, reg.byte_size,
                                                                    false);
                                }
                                if (!is_native && !overlaps_cue) [[unlikely]] {
                                    rasterizer->NoteCopyIntoMemory(reg.dst_va, reg.byte_size);
                                }
                            }
                        }
                        if (need_flat_inv) [[unlikely]] {
                            ++flat_invalidation_epoch;
                        } else {
                            ++BbCpu2Opt::g_counters.flat_inv_skips;
                        }
                        rasterizer->NoteStageACpuCopyBatch(body + 2u, count);
                    } else {
                        ++flat_invalidation_epoch;
                    }
                    break;
                }
                case DirectVk::Op::FillBuffer: {
                    if (rasterizer && body_words == 6u) {
                        DirectVk::FillArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.dst_va && args.byte_size) {
                            const bool is_native =
                                VideoCore::DirectBuffers::IsNativeOwnedAddress(args.dst_va);
                            const bool overlaps_cue =
                                VideoCore::DirectBuffers::OverlapsTransientCueHeap(
                                    args.dst_va, args.byte_size);
                            if (!BbCpu2Opt::Enabled() || !is_native || overlaps_cue) [[unlikely]] {
                                ++flat_invalidation_epoch;
                            } else {
                                ++BbCpu2Opt::g_counters.flat_inv_skips;
                            }
                            rasterizer->InvalidateStageACpuShadow(args.dst_va, args.byte_size);
                            if (rasterizer->RunInOrder(&Tasks::DirectVkFillTask, body + 2u,
                                                       sizeof(DirectVk::FillArgs),
                                                       BbToggle::PipelinedMemoryWrites, false)) {
                                rasterizer->NotePendingGpuWrite(args.dst_va, args.byte_size, false);
                            }
                            if (!is_native && !overlaps_cue) [[unlikely]] {
                                rasterizer->NoteCopyIntoMemory(args.dst_va, args.byte_size);
                            }
                        }
                    } else {
                        ++flat_invalidation_epoch;
                    }
                    break;
                }
                case DirectVk::Op::ClearColorImage: {
                    if (rasterizer && body_words == 18u) {
                        Vulkan::Rasterizer::DirectClearColorArgs args{};
                        static_assert(sizeof(args) == sizeof(DirectVk::ClearColorArgs));
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.dst_va && args.byte_size) {
                            if (!rasterizer->TryInterceptVsmClearColor(args)) {
                                if (rasterizer->RunInOrder(
                                        &Tasks::DirectVkClearColorTask, body + 2u,
                                        sizeof(DirectVk::ClearColorArgs),
                                        BbToggle::PipelinedMemoryWrites, false)) {
                                    rasterizer->NotePendingGpuWrite(args.dst_va, args.byte_size,
                                                                    false);
                                }
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::CopyTextureRegion: {
                    if (rasterizer && body_words == 34u) {
                        Vulkan::Rasterizer::DirectCopyTextureRegionArgs args{};
                        static_assert(sizeof(args) == sizeof(DirectVk::CopyTextureRegionArgs));
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.copy_w && args.copy_h && args.copy_d) {
                            if (!rasterizer->TryInterceptVsmCopyTextureRegion(args)) {
                                if (args.src_va && args.src_byte_size) {
                                    rasterizer->NotePendingRead(args.src_va, args.src_byte_size);
                                }
                                const bool queued = rasterizer->RunInOrder(
                                    &Tasks::DirectVkCopyTextureRegionTask, body + 2u,
                                    sizeof(DirectVk::CopyTextureRegionArgs),
                                    BbToggle::PipelinedMemoryWrites, false);
                                if (args.dst_va && args.dst_byte_size && queued) {
                                    rasterizer->NotePendingGpuWrite(args.dst_va,
                                                                    args.dst_byte_size, false);
                                }
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::DecompressDepth: {
                    if (rasterizer && body_words == 20u) {
                        DirectVk::DecompressDepthArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.slice_count && args.htile_data_base != 0u) {
                            if (args.dst_va && args.dst_byte_size) {
                                rasterizer->InvalidateVsmTargetRange(args.dst_va,
                                                                     args.dst_byte_size);
                            }
                            const bool queued = rasterizer->RunInOrder(
                                &Tasks::DirectVkDecompressDepthTask, body + 2u,
                                sizeof(DirectVk::DecompressDepthArgs),
                                BbToggle::PipelinedMemoryWrites, false);
                            if (args.dst_va && args.dst_byte_size && queued) {
                                rasterizer->NotePendingGpuWrite(args.dst_va, args.dst_byte_size,
                                                                false);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::EliminateFastClear: {
                    if (rasterizer && body_words == 18u) {
                        DirectVk::EliminateFastClearArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        Gcn::ColorBuffer col_buf{};
                        std::memcpy(&col_buf, args.cb_regs, sizeof(args.cb_regs));
                        if (args.slice_count && col_buf && col_buf.info.fast_clear &&
                            col_buf.CmaskAddress() != 0u) {
                            if (args.dst_va && args.dst_byte_size) {
                                rasterizer->InvalidateVsmTargetRange(args.dst_va,
                                                                     args.dst_byte_size);
                            }
                            const bool queued = rasterizer->RunInOrder(
                                &Tasks::DirectVkEliminateFastClearTask, body + 2u,
                                sizeof(DirectVk::EliminateFastClearArgs),
                                BbToggle::PipelinedMemoryWrites, false);
                            if (args.dst_va && args.dst_byte_size && queued) {
                                rasterizer->NotePendingGpuWrite(args.dst_va, args.dst_byte_size,
                                                                false);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::ResolveColor: {
                    if (rasterizer && body_words == 30u) {
                        DirectVk::ResolveColorArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.dst_va && args.src_va) {
                            if (args.dst_byte_size) {
                                rasterizer->InvalidateVsmTargetRange(args.dst_va,
                                                                     args.dst_byte_size);
                            }
                            if (args.src_byte_size) {
                                rasterizer->NotePendingRead(args.src_va, args.src_byte_size);
                            }
                            const bool queued = rasterizer->RunInOrder(
                                &Tasks::DirectVkResolveColorTask, body + 2u,
                                sizeof(DirectVk::ResolveColorArgs),
                                BbToggle::PipelinedMemoryWrites, false);
                            if (args.dst_byte_size && queued) {
                                rasterizer->NotePendingGpuWrite(args.dst_va, args.dst_byte_size,
                                                                false);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::UploadTextureSubresource: {
                    if (rasterizer && body_words == 26u) {
                        DirectVk::UploadTextureArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.src_stage_va && args.src_byte_size &&
                            args.extent_w && args.extent_h && args.extent_d) {
                            if (args.dst_va && args.dst_byte_size) {
                                rasterizer->InvalidateVsmTargetRange(args.dst_va,
                                                                     args.dst_byte_size);
                            }
                            rasterizer->NotePendingRead(args.src_stage_va, args.src_byte_size);
                            const bool queued = rasterizer->RunInOrder(
                                &Tasks::DirectVkUploadTextureTask, body + 2u,
                                sizeof(DirectVk::UploadTextureArgs),
                                BbToggle::PipelinedMemoryWrites, false);
                            if (args.dst_va && args.dst_byte_size && queued) {
                                rasterizer->NotePendingGpuWrite(args.dst_va, args.dst_byte_size,
                                                                false);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::ClearDepthStencil: {
                    if (rasterizer && body_words == 20u) {
                        Vulkan::Rasterizer::DirectClearDepthStencilArgs args{};
                        static_assert(sizeof(args) == sizeof(DirectVk::ClearDepthStencilArgs));
                        std::memcpy(&args, body + 2u, sizeof(args));
                        if (args.slice_count) {
                            if (!rasterizer->TryInterceptVsmClearDepth(args)) {
                                if (args.dst_va && args.dst_byte_size) {
                                    rasterizer->InvalidateVsmTargetRange(args.dst_va,
                                                                         args.dst_byte_size);
                                }
                                const bool queued = rasterizer->RunInOrder(
                                    &Tasks::DirectVkClearDepthStencilTask, body + 2u,
                                    sizeof(DirectVk::ClearDepthStencilArgs),
                                    BbToggle::PipelinedMemoryWrites, false);
                                if (args.dst_va && args.dst_byte_size && queued) {
                                    rasterizer->NotePendingGpuWrite(args.dst_va,
                                                                    args.dst_byte_size, false);
                                }
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::NativePostProcess: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::NativePostProcessArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkNativePostProcessTask, body + 2u,
                                               sizeof(DirectVk::NativePostProcessArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::GenerateMipsSpd: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::GenerateMipsSpdArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkGenerateMipsSpdTask, body + 2u,
                                               sizeof(DirectVk::GenerateMipsSpdArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::LocalShadowStaticOp: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::LocalShadowStaticOpArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkLocalShadowStaticOpTask, body + 2u,
                                               sizeof(DirectVk::LocalShadowStaticOpArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::ShadowMdiDraw: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::ShadowMdiDrawArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkShadowMdiDrawTask, body + 2u,
                                               sizeof(DirectVk::ShadowMdiDrawArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::GbufMdiDraw: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::GbufMdiDrawArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkGbufMdiDrawTask, body + 2u,
                                               sizeof(DirectVk::GbufMdiDrawArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::ClusteredLightBind: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::ClusteredLightBindArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkClusteredLightBindTask, body + 2u,
                                               sizeof(DirectVk::ClusteredLightBindArgs),
                                               BbToggle::PipelinedMemoryWrites, true);
                    }
                    break;
                }
                case DirectVk::Op::GpuSkinningDispatch: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::GpuSkinningDispatchArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkGpuSkinningDispatchTask, body + 2u,
                                               sizeof(DirectVk::GpuSkinningDispatchArgs),
                                               BbToggle::PipelinedMemoryWrites, true);
                    }
                    break;
                }
                case DirectVk::Op::SkinShadowMdiDraw: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::SkinShadowMdiDrawArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkSkinShadowMdiDrawTask, body + 2u,
                                               sizeof(DirectVk::SkinShadowMdiDrawArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::SkinGbufMdiDraw: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::SkinGbufMdiDrawArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkSkinGbufMdiDrawTask, body + 2u,
                                               sizeof(DirectVk::SkinGbufMdiDrawArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::SkinVelMdiDraw: {
                    constexpr u32 kExpectedWords =
                        2u + static_cast<u32>(sizeof(DirectVk::SkinVelMdiDrawArgs) / 4u);
                    if (rasterizer && body_words == kExpectedWords) {
                        rasterizer->RunInOrder(&Tasks::DirectVkSkinVelMdiDrawTask, body + 2u,
                                               sizeof(DirectVk::SkinVelMdiDrawArgs),
                                               BbToggle::PipelinedMemoryWrites, false);
                    }
                    break;
                }
                case DirectVk::Op::DrawIndexAddr: {
                    if (rasterizer && body_words == 6u) {
                        const auto* prepared =
                            level.prepared ? rasterizer->GetDrawPreparation().NextDraw() : nullptr;
                        if (!PredicationSkips(header)) {
                            current_draw_is_direct_vk = true;
                            OnStageADraw(true, u32(DirectVk::Op::DrawIndexAddr));
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDrawIndexAddr", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(true, 0u, prepared); });
                            } else {
                                rasterizer->Draw(true, 0u, prepared);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::DrawAuto: {
                    if (rasterizer && body_words == 5u) {
                        const auto* prepared =
                            level.prepared ? rasterizer->GetDrawPreparation().NextDraw() : nullptr;
                        if (!PredicationSkips(header)) {
                            current_draw_is_direct_vk = true;
                            OnStageADraw(true, u32(DirectVk::Op::DrawAuto));
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDrawAuto", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(false, 0u, prepared); });
                            } else {
                                rasterizer->Draw(false, 0u, prepared);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::DrawIndirect: {
                    if (rasterizer && body_words == 6u) {
                        DirectVk::DrawIndirectArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        indirect_args_addr = (args.args_va & 0xFFFFFFFFFFull) & ~7ull;
                        if (!PredicationSkips(header)) {
                            current_draw_is_direct_vk = true;
                            OnStageADraw(true, u32(DirectVk::Op::DrawIndirect));
                            const bool indexed = args.is_indexed != 0u;
                            const u32 stride = indexed ? 20u : 16u;
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDrawIndirect", fmt::make_format_args(at), [&] {
                                        rasterizer->DrawIndirect(indexed, indirect_args_addr,
                                                                 args.byte_offset, stride, 1u, 0ull,
                                                                 0u, 0u);
                                    });
                            } else {
                                rasterizer->DrawIndirect(indexed, indirect_args_addr,
                                                         args.byte_offset, stride, 1u, 0ull, 0u,
                                                         0u);
                            }
                        }
                    }
                    break;
                }
                case DirectVk::Op::DispatchDirect: {
                    if (rasterizer && body_words == 5u && !PredicationSkips(header)) {
                        DirectVk::DispatchDirectArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        auto& cs = GetCsRegs();
                        cs.dim_x = args.group_x;
                        cs.dim_y = args.group_y;
                        cs.dim_z = args.group_z;
                        cs.dispatch_initiator = 1u;
                        if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                            const void* at = packet;
                            rasterizer->ScopeMarker("gfx:{}:DirectDispatch",
                                                    fmt::make_format_args(at),
                                                    [&] { rasterizer->DispatchDirect(); });
                        } else {
                            rasterizer->DispatchDirect();
                        }
                    }
                    break;
                }
                case DirectVk::Op::DispatchIndirect: {
                    if (rasterizer && body_words == 6u) {
                        DirectVk::DispatchIndirectArgs args{};
                        std::memcpy(&args, body + 2u, sizeof(args));
                        indirect_args_addr = (args.args_va & 0xFFFFFFFFFFull) & ~7ull;
                        if (!PredicationSkips(header)) {
                            GetCsRegs().dispatch_initiator = 1u;
                            if (rasterizer->HostMarkersEnabled()) [[unlikely]] {
                                const void* at = packet;
                                rasterizer->ScopeMarker(
                                    "gfx:{}:DirectDispatchIndirect", fmt::make_format_args(at),
                                    [&] {
                                        rasterizer->DispatchIndirect(indirect_args_addr,
                                                                     args.byte_offset,
                                                                     3u * sizeof(u32));
                                    });
                            } else {
                                rasterizer->DispatchIndirect(indirect_args_addr, args.byte_offset,
                                                             3u * sizeof(u32));
                            }
                        }
                    }
                    break;
                }
                default:
                    break;
                }
            }
            break;
        default:
            break;
        }
        break;
    }
    case Op::ClearState:
        last_cb_uid.fill(0u);
        last_db_uid = 0u;
        break;
    case Op::ContextControl:
    case Op::SetConfigReg:
    case Op::SetUconfigReg:
    case Op::IndexType:
    case Op::NumInstances:
    case Op::IndexBase:
    case Op::IndexBufferSize:
    case Op::AcquireMem:
    case Op::PfpSyncMe:
        break; // registers only (ApplyGraphicsRegisterPacket)
    case Op::SetContextReg:
        SetContextRegHints(body, body_words);
        break;
    case Op::SetShReg: {
        const u32 offset = body[0] & 0xFFFF;
        if (offset >= ComputeShOffset && offset <= ComputeShOffset + ComputeWords) {
            const u32 bytes = (body_words - 1) * sizeof(u32);
            ASSERT(bytes <= sizeof(ComputeProgram));
            auto* state = reinterpret_cast<u32*>(&queues[GfxQueueId].cs_state);
            std::memcpy(state + (offset - ComputeShOffset), body + 1, bytes);
        }
        break;
    }
    case Op::SetPredication: {
        const auto set = SetPredication::From(body);
        if (set.Operation() == SetPredication::Clear) {
            predication.active = false;
            predication.tests.clear();
            break;
        }
        if (!set.Continue() || !predication.active) {
            predication.tests.clear();
        }
        predication.tests.push_back({u32(set.Operation()), set.Address()});
        predication.active = true;
        predication.evaluated = false;
        predication.draw_if_true = set.DrawIfTrue();
        predication.hint_no_wait = set.HintNoWait();
        break;
    }
    case Op::DrawIndex2:
    case Op::DrawIndexOffset2:
    case Op::DrawIndexAuto:
    case Op::DrawIndirect:
    case Op::DrawIndirectMulti:
    case Op::DrawIndexIndirect:
    case Op::DrawIndexIndirectMulti:
    case Op::DrawIndexIndirectCountMulti:
        Draw(level, op, packet, body_words);
        break;
    case Op::DispatchDirect: {
        if (PredicationSkips(header)) {
            break;
        }
        auto& cs = GetCsRegs();
        cs.dim_x = body[0];
        cs.dim_y = body[1];
        cs.dim_z = body[2];
        cs.dispatch_initiator = body[3];
        if (rasterizer && (cs.dispatch_initiator & 1)) {
            const void* at = packet;
            rasterizer->ScopeMarker("gfx:{}:DispatchDirect", fmt::make_format_args(at),
                                    [&] { rasterizer->DispatchDirect(); });
        }
        break;
    }
    case Op::DispatchIndirect: {
        if (PredicationSkips(header)) {
            break;
        }
        if (rasterizer && (GetCsRegs().dispatch_initiator & 1)) {
            const void* at = packet;
            rasterizer->ScopeMarker("gfx:{}:DispatchIndirect", fmt::make_format_args(at), [&] {
                rasterizer->DispatchIndirect(indirect_args_addr, body[0], 3 * sizeof(u32));
            });
        }
        break;
    }
    case Op::SetBase: {
        const auto set = SetBase::From(body);
        ASSERT(set.Index() == SetBase::DrawIndexIndirectPatchTable);
        indirect_args_addr = set.Address();
        break;
    }
    case Op::EventWrite: {
        const auto event = EventWrite::From(body, body_words);
        if (event.Type() == EventWrite::SoVgtStreamoutFlush ||
            event.Index() != EventWrite::IndexZpassDone ||
            (event.Type() != EventWrite::PixelPipeStatDump &&
             event.Type() != EventWrite::ZpassDone)) {
            break;
        }
        // Occlusion counters: the samples that passed, counted by Vulkan occlusion queries and
        // written by the GPU in stream order (vk_occlusion.h).
        if (rasterizer && Vulkan::Rasterizer::OcclusionTranslated()) {
            const Tasks::ZpassEvent zpass{event.Address(), num_counter_pairs};
            rasterizer->RunInOrder(&Tasks::ZpassDoneTask, &zpass, sizeof(zpass),
                                   BbToggle::PipelinedMemoryWrites, false);
            break;
        }
        // Else counters that always grow: everything visible.
        constexpr u64 Valid = 0x8000000000000000ull;
        constexpr u64 Step = 0x2FFFFFFull;
        auto* counters = reinterpret_cast<u64*>(event.Address());
        for (u32 i = 0; i < num_counter_pairs; ++i, counters += 2) {
            *counters = pixel_counter | Valid;
            if (rasterizer) {
                rasterizer->NoteLateCommandWrite(reinterpret_cast<VAddr>(counters), counters,
                                                 sizeof(u64));
            }
        }
        pixel_counter += Step;
        break;
    }
    case Op::EventWriteEos: {
        const auto eos = EventWriteEos::From(body);
        // C7c (M4-6): Guard YEBIS's 2-slot command buffer ring against stale embedded EOS labels.
        // YEBIS embeds an 8-byte label inside its own DCB via gnm_embed_data, emits EVENT_WRITE_EOS
        // to that DCB address, and immediately follows with WAIT_REG_MEM on the exact same address.
        // Because Vulkan orders commands in stream order, eliding both skips the deferred GPU
        // writeback that can otherwise overwrite live PM4 packets if the 2-slot ring wraps while
        // the GPU lags >= 2 frames behind CPU.
        static const bool kYebisEosGuard = [] {
            const char* env = std::getenv("BB_YEBIS_EOS_GUARD");
            return !(env && env[0] == '0' && env[1] == '\0');
        }();
        if (kYebisEosGuard && eos.Command() == EventWriteEos::SignalFence) {
            const VAddr lbl = eos.Address();
            const VAddr dcb_lo = reinterpret_cast<VAddr>(level.begin);
            const VAddr dcb_hi = reinterpret_cast<VAddr>(level.end);
            const u32* next_pkt = packet + 1u + body_words;
            if (lbl >= dcb_lo && lbl + sizeof(u32) <= dcb_hi && next_pkt < level.end) {
                const Header nh{next_pkt[0]};
                const u32 nbw = nh.BodyWords();
                if (nh.Type() == 3u && nh.Opcode() == Op::WaitRegMem && nbw >= 6u &&
                    next_pkt + 1u + nbw <= level.end) {
                    const auto next_wait = WaitRegMem::From(next_pkt + 1u);
                    if (next_wait.Memory() && next_wait.Address() == lbl &&
                        next_wait.TestValue(eos.Value())) {
                        level.at = next_pkt + 1u + nbw;
                        return Step::Moved;
                    }
                }
            }
        }
        if (BbFreeCheck::Enabled()) {
            BbFreeCheck::NoteFenceDecoded(eos.Address(), eos.Value(), packet, packet, work.seq);
        }
        if (rasterizer && rasterizer->RunInOrder(&Tasks::EventWriteEosTask, &eos, sizeof(eos),
                                                 BbToggle::PipelinedTasks, false)) {
            NotePendingEos(eos);
        }
        break;
    }
    case Op::EventWriteEop: {
        const auto eop = EventWriteEop::From(body);
        static const bool kYebisEopGuard = [] {
            const char* env = std::getenv("BB_YEBIS_EOS_GUARD");
            return !(env && env[0] == '0' && env[1] == '\0');
        }();
        if (kYebisEopGuard && eop.Int() == IntSel::None &&
            (eop.Data() == DataSel::Data32 || eop.Data() == DataSel::Data64)) {
            const VAddr lbl = eop.Address();
            const VAddr dcb_lo = reinterpret_cast<VAddr>(level.begin);
            const VAddr dcb_hi = reinterpret_cast<VAddr>(level.end);
            const u32* next_pkt = packet + 1u + body_words;
            if (lbl >= dcb_lo && lbl + sizeof(u32) <= dcb_hi && next_pkt < level.end) {
                const Header nh{next_pkt[0]};
                const u32 nbw = nh.BodyWords();
                if (nh.Type() == 3u && nh.Opcode() == Op::WaitRegMem && nbw >= 6u &&
                    next_pkt + 1u + nbw <= level.end) {
                    const auto next_wait = WaitRegMem::From(next_pkt + 1u);
                    if (next_wait.Memory() && next_wait.Address() == lbl &&
                        next_wait.TestValue(static_cast<u32>(eop.Value()))) {
                        level.at = next_pkt + 1u + nbw;
                        return Step::Moved;
                    }
                }
            }
        }
        if (BbFreeCheck::Enabled()) {
            BbFreeCheck::NoteFenceDecoded(eop.Address(), eop.Value(), packet, packet, work.seq);
        }
        if (!rasterizer) {
            Tasks::SignalEop(eop, 0);
        } else if (rasterizer->RunInOrder(&Tasks::EventWriteEopTask, &eop, sizeof(eop),
                                          BbToggle::PipelinedTasks, false)) {
            NotePendingEop(eop);
        }
        break;
    }
    case Op::DmaData: {
        const auto dma = DmaData::From(body);
        if (dma.DstLow() == 0x3022C || !rasterizer) {
            break; // a register the translator has no use for
        }
        // What the copy reads is known here: a later DUMP_CONST_RAM waits only if it overlaps.
        if (BbCeStats::Enabled() && dma.DstIsMemory()) {
            BbCeStats::NoteWrite(BbCeStats::Dma, dma.DstAddress(), dma.Bytes());
        }
        if (dma.SrcIsMemory()) {
            rasterizer->NotePendingRead(dma.SrcAddress(), dma.Bytes());
        }
        if (rasterizer->RunInOrder(&Tasks::DmaDataTask, &dma, sizeof(dma),
                                   BbToggle::PipelinedMemoryWrites, false) &&
            dma.DstIsMemory()) {
            rasterizer->NotePendingGpuWrite(dma.DstAddress(), dma.Bytes());
        }
        if (dma.DstIsMemory()) {
            rasterizer->NoteCopyIntoMemory(dma.DstAddress(), dma.Bytes());
        }
        break;
    }
    case Op::WriteData: {
        const u32 dst = WriteData::DstSel(body);
        ASSERT(dst == WriteData::DstMemoryAsync || dst == WriteData::DstMemory);
        ASSERT(!WriteData::OneAddress(body));
        const VAddr address = WriteData::Address(body);
        const u32 bytes = WriteData::Bytes(body_words);
        const u32* values = WriteData::Data(body);
        if (!rasterizer) {
            BbFreeCheck::Check(address, bytes, values, BbFreeCheck::WriteData);
            std::memcpy(reinterpret_cast<void*>(address), values, bytes);
            break;
        }
        // In order with the draws (on the draw recording thread when in use).
        if (BbCeStats::Enabled()) {
            BbCeStats::NoteWrite(BbCeStats::WriteData, address, bytes);
        }
        BbWriteLog::NoteIntent(address, values, bytes, BbWriteLog::WriteDataIntent);
        WatchCommandWrite("WriteData", address, bytes, values);
        if (rasterizer->RunInOrder(&Tasks::WriteDataTask, packet, (body_words + 1) * sizeof(u32),
                                   BbToggle::PipelinedMemoryWrites, false)) {
            NotePendingWrite(address, values, bytes);
            rasterizer->NotePendingGpuWrite(address, bytes);
        }
        break;
    }
    case Op::CopyData:
        CopyData(body);
        break;
    case Op::MemSemaphore: {
        const auto semaphore = MemSemaphore::From(body);
        if (semaphore.Signals()) {
            if (rasterizer && MemSemaphoreInOrder()) {
                rasterizer->RunInOrder(&Tasks::MemSemaphoreSignalTask, &semaphore,
                                       sizeof(semaphore), BbToggle::PipelinedTasks, false);
            } else {
                if (rasterizer) {
                    rasterizer->DrainDrawPipe(u32(op));
                    rasterizer->WaitDeferredSignals();
                }
                semaphore.Signal();
            }
            break;
        }
        {
            BbSections::PauseADecodeScope pause_decode;
            while (!semaphore.Signaled()) {
                // A signal in stream order may wait for work still in the draw pipe or not
                // submitted yet; this thread would spin on it forever.
                if (rasterizer && rasterizer->HasPendingVsmShadowWork()) {
                    rasterizer->FlushVsmShadowMemo("wait_mem_sem");
                    continue;
                }
                if (rasterizer && !rasterizer->DrawPipeIdle()) {
                    rasterizer->DrainDrawPipe(u32(op));
                    continue;
                }
                if (rasterizer && rasterizer->HasUnsubmittedSignals()) {
                    rasterizer->Flush();
                }
                work.wait_hint = {WaitKind::Semaphore64, 0u,
                                  reinterpret_cast<VAddr>(semaphore.Address()), 0u, 0u};
                return wait();
            }
        }
        semaphore.Take();
        break;
    }
    case Op::Rewind:
        // Valid once the game has written the packets after it.
        if (rasterizer && !(*reinterpret_cast<const volatile u32*>(body) >> 31)) {
            BbSections::PauseADecodeScope pause_decode;
            work.wait_hint = {WaitKind::RewindBit31, 0u, reinterpret_cast<VAddr>(body), 0u, 0u};
            return wait();
        }
        break;
    case Op::WaitRegMem:
        if (!WaitRegMemGraphics(work, body, retry)) {
            return wait();
        }
        break;
    case Op::IndirectBuffer: {
        const auto ib = IndirectBuffer::From(body);
        level.at += 1 + body_words;
        work.walk.Push({ib.Address(), ib.Dwords()}, level.depth + 1);
        return Step::Moved;
    }
    case Op::IncrementDeCounter:
        ++cblock.de_count;
        break;
    case Op::WaitOnCeCounter:
        while (cblock.ce_count <= cblock.de_count && work.ce_started && !work.ce.Done()) {
            RunConstantEngine(work);
        }
        // BB_CE_WAIT_LOG=1 (diagnostics): a wait the constant engine did not satisfy (its buffer
        // ended or never started): the draws after it read constants not dumped for them.
        if (cblock.ce_count <= cblock.de_count) {
            static const bool log = std::getenv("BB_CE_WAIT_LOG") != nullptr;
            static std::atomic<u32> printed{0};
            if (log && printed.fetch_add(1, std::memory_order_relaxed) < 2000) {
                std::printf("CE wait unmet: gpu frame %llu ce %u de %u started %d done %d ccb %zu\n",
                            (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed),
                            cblock.ce_count, cblock.de_count, int(work.ce_started),
                            int(work.ce.Done()), work.ccb.size());
            }
        }
        break;
    case Op::StrmoutBufferUpdate:
        LOG_WARNING(Render_Vulkan,
                    "STRMOUT_BUFFER_UPDATE not done (update memory {}, source {}, buffer {})",
                    body[0] & 1, (body[0] >> 1) & 3, (body[0] >> 8) & 3);
        break;
    case Op::GetLodStats:
        LOG_WARNING(Render_Vulkan, "GET_LOD_STATS not done");
        break;
    case Op::CondExec: {
        const auto cond = CondExec::From(body);
        if (cond.Command() != 0) {
            LOG_WARNING(Render, "COND_EXEC with a reserved command");
        }
        bool skip = !(*reinterpret_cast<const volatile u8*>(cond.Address()) != 0);
        // The condition as the command processor reads it when it gets here: a fence the
        // recording thread has yet to write (in stream order), else once the GPU has done the
        // work before this packet (this thread decodes ahead of it).
        if (rasterizer && VideoCore::GuestInPlace()) {
            u32 value = 0;
            if (!PendingFenceValue(cond.Address(), value)) {
                SyncForCpuRead(cond.Address(), sizeof(u32));
                value = *reinterpret_cast<const volatile u32*>(cond.Address());
            }
            skip = value == 0;
        }
        if (skip) {
            level.at = std::min(level.end, level.at + 1 + body_words + cond.Dwords());
            return Step::Moved;
        }
        break;
    }
    default:
        UNREACHABLE_MSG("PM4 opcode {:#x} ({} dwords) not handled", u32(op), body_words);
    }
    return Step::Next;
}

void CommandProcessor::SetContextRegHints(const u32* body, u32 body_words) {
    // A render target's memory is in tiles: its extent is not in the CB/DB registers, and
    // computing it from pitch and slices gives larger surfaces. The driver follows the setup with
    // a NOP holding the extent; it is taken from there.
    const u32 reg = Bank::Context + (body[0] & 0xFFFF);
    const u32* values = body + 1;
    const u32 count_field = body_words - 1; // the header's count: the NOP's offset in `values`
    if (reg >= CbColor0Base && reg < CbColor0Base + 8 * CbColorStride &&
        (reg - CbColor0Base) % CbColorStride == 0) {
        const u32 target = (reg - CbColor0Base) / CbColorStride;
        last_cb_uid[target] = 0u;
        if (count_field == 0x0E || count_field == 0x0D || count_field == 0x0B) {
            ASSERT_MSG(values[count_field] == NopHeader, "no extent hint after the CB setup");
            last_cb_extent[target].raw = values[count_field + 1];
        } else {
            last_cb_extent[target].raw = 0;
        }
    } else if (reg >= CbColor0Cmask && reg < CbColor0Cmask + 8 * CbColorStride &&
               (reg - CbColor0Cmask) % CbColorStride == 0) {
        last_cb_uid[(reg - CbColor0Cmask) / CbColorStride] = 0u;
        if (count_field == 0x04) {
            ASSERT_MSG(values[count_field] == NopHeader, "no extent hint after the CMASK setup");
            last_cb_extent[(reg - CbColor0Cmask) / CbColorStride].raw = values[count_field + 1];
        }
    } else if (reg == DbZInfo) {
        last_db_uid = 0u;
        if (count_field == 8) {
            ASSERT_MSG(values[20] == NopHeader, "no extent hint after the DB setup");
            last_db_extent.raw = values[21];
        } else {
            last_db_extent.raw = 0;
        }
    }
}

void CommandProcessor::Draw(Level& level, Op op, const u32* packet, u32 body_words) {
    const u32 header = packet[0];
    const u32* body = packet + 1;
    const void* at = packet;
    const bool direct =
        op == Op::DrawIndex2 || op == Op::DrawIndexOffset2 || op == Op::DrawIndexAuto;
    if (direct) {
        if (!rasterizer) {
            return;
        }
        // The submission's own draws were prepared ahead (taken even when skipped).
        const auto* prepared =
            level.prepared ? rasterizer->GetDrawPreparation().NextDraw() : nullptr;
        if (PredicationSkips(header)) {
            return;
        }
        current_draw_is_direct_vk = false;
        ++flat_invalidation_epoch;
        OnStageADraw(false, u32(op), 0u, packet, body_words + 1u);
        switch (op) {
        case Op::DrawIndex2:
            rasterizer->ScopeMarker("gfx:{}:DrawIndex2", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(true, 0, prepared); });
            break;
        case Op::DrawIndexOffset2:
            rasterizer->ScopeMarker("gfx:{}:DrawIndexOffset2", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(true, body[1], prepared); });
            break;
        default:
            rasterizer->ScopeMarker("gfx:{}:DrawIndexAuto", fmt::make_format_args(at),
                                    [&] { rasterizer->Draw(false, 0, prepared); });
            break;
        }
        return;
    }
    if (PredicationSkips(header) || !rasterizer) {
        return;
    }
    current_draw_is_direct_vk = false;
    ++flat_invalidation_epoch;
    OnStageADraw(false, u32(op), 0u, packet, body_words + 1u);
    const auto draw = DrawIndirect::From(body, body_words);
    const bool indexed = op != Op::DrawIndirect && op != Op::DrawIndirectMulti;
    u32 stride = indexed ? 20 : 16; // the argument records
    u32 count = 1;
    u64 count_address = 0;
    if (op == Op::DrawIndirectMulti || op == Op::DrawIndexIndirectMulti) {
        count = draw.Count();
        stride = draw.Stride();
    } else if (op == Op::DrawIndexIndirectCountMulti) {
        count = draw.MaxCount();
        stride = draw.CountStride();
        count_address = draw.CountInMemory() ? draw.CountAddress() : 0;
    }
    rasterizer->ScopeMarker("gfx:{}:DrawIndirect", fmt::make_format_args(at), [&] {
        rasterizer->DrawIndirect(indexed, indirect_args_addr, draw.DataOffset(), stride, count,
                                 count_address, draw.BaseVertexLoc(), draw.StartInstanceLoc());
    });
}

bool CommandProcessor::WaitRegMemGraphics(Work& work, const u32* body, bool retry) {
    const auto wait = WaitRegMem::From(body);
    const bool stats = Diagnostics::DcbStatsEnabled();
    // Display buffer labels: written when the flip is done. With nothing else to run, this
    // thread sleeps until then instead of spinning.
    if (wait.Memory() && vo_port && vo_port->IsVoLabel(reinterpret_cast<const u64*>(wait.Address())) &&
        num_submits == QueueSize(GfxQueueId)) {
        if (!wait.Test(regs.reg_array.data())) {
            if (rasterizer) {
                rasterizer->DrainDrawPipe(u32(Op::WaitRegMem));
            }
            if (stats) {
                Diagnostics::NoteWait(0);
            }
            BbSections::PauseADecodeScope pause_decode;
            const auto wait_start = std::chrono::steady_clock::now();
            vo_port->WaitVoLabel([&] { return wait.Test(regs.reg_array.data()); });
            BbStats::gpu_idle_ns.fetch_add(
                u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - wait_start)
                        .count()),
                std::memory_order_relaxed);
        }
        return true;
    }
    // A fence handed to the draw recording thread counts as written: that thread runs everything
    // in stream order.
    if (u32 value; !retry && wait.Memory() && !BbToggle::Disabled(BbToggle::PendingFenceWaits) &&
                   PendingFenceValue(wait.Address(), value) && wait.TestValue(value)) {
        if (stats) {
            Diagnostics::NoteWait(1);
        }
        return true;
    }
    if (!retry) {
        if (stats) [[unlikely]] {
            work.wait_start = std::chrono::steady_clock::now();
            work.wait_met_at_once = wait.Test(regs.reg_array.data());
        } else {
            work.wait_met_at_once = false;
        }
    }
    {
        BbSections::PauseADecodeScope pause_decode;
        while (!wait.Test(regs.reg_array.data())) {
            // The value may come from a fence the recording thread has yet to write: let it catch up
            // before yielding to the other queues.
            if (rasterizer && rasterizer->HasPendingVsmShadowWork()) {
                rasterizer->FlushVsmShadowMemo("wait_reg_mem");
                continue;
            }
            if (rasterizer && !rasterizer->DrawPipeIdle()) {
                rasterizer->DrainDrawPipe(u32(Op::WaitRegMem));
                continue;
            }
            // BB_HONEST_LABELS: a fence from another queue may wait for work not submitted yet.
            if (rasterizer && rasterizer->HasUnsubmittedSignals()) {
                rasterizer->Flush();
            }
            if (wait.Memory()) {
                work.wait_hint = {WaitKind::RegMem32, u8(wait.Function()), wait.Address(),
                                  wait.Reference(), wait.Mask()};
            }
            return false;
        }
    }
    if (stats) {
        Diagnostics::NoteWait(work.wait_met_at_once ? 2 : 3,
                              std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - work.wait_start)
                                  .count());
    }
    return true;
}

void CommandProcessor::CopyData(const u32* body) {
    // Values known when decoded (immediates, registers, the clock) are written by the GPU in
    // stream order like WRITE_DATA; copies from memory or GDS are GPU copies like DMA_DATA.
    const auto copy = BbCp::CopyData::From(body);
    const u32 bytes = copy.Bytes();
    const auto src = copy.Source();
    const auto dst = copy.Destination();
    const bool to_memory = dst == BbCp::CopyData::DstMemory || dst == BbCp::CopyData::DstL2 ||
                           dst == BbCp::CopyData::DstMemoryAsync;
    const bool from_memory = src == BbCp::CopyData::SrcMemory || src == BbCp::CopyData::SrcL2;
    std::optional<u64> value;
    switch (src) {
    case BbCp::CopyData::SrcImmediate:
        value = copy.w[1] | (bytes == 8 ? u64(copy.w[2]) << 32 : 0);
        break;
    case BbCp::CopyData::SrcRegister: {
        const u32 reg = copy.w[1] & 0x3FFFF;
        if (reg + bytes / 4 <= regs.reg_array.size()) {
            value = regs.reg_array[reg] | (bytes == 8 ? u64(regs.reg_array[reg + 1]) << 32 : 0);
        }
        break;
    }
    case BbCp::CopyData::SrcClock:
        value = GpuClock64(); // the clock of the end-of-pipe timestamps
        break;
    default:
        break;
    }
    if (src == BbCp::CopyData::SrcClock && rasterizer && to_memory && bytes == 8 &&
        Vulkan::Rasterizer::HonestLabels()) {
        const VAddr target = copy.DstAddress();
        if (rasterizer->RunInOrder(&Tasks::GpuClockCopyTask, &target, sizeof(target),
                                   BbToggle::PipelinedMemoryWrites, false)) {
            rasterizer->NotePendingGpuWrite(target, bytes);
        }
        return;
    }
    const bool handled_source = value || from_memory || src == BbCp::CopyData::SrcGds;
    if (!rasterizer || !handled_source || !(to_memory || dst == BbCp::CopyData::DstGds)) {
        static bool warned = false;
        if (!std::exchange(warned, true)) {
            LOG_WARNING(Render, "COPY_DATA from {} to {} ({} bytes) not done", u32(src),
                        u32(dst), bytes);
        }
        return;
    }
    if (to_memory && value) {
        // A WRITE_DATA of the value, through its path (GPU write, fence tracking).
        alignas(8) std::array<u32, 6> packet{};
        packet[0] = (3u << 30) | ((3 + bytes / 4 - 1) << 16) | (u32(Op::WriteData) << 8);
        packet[1] = WriteData::DstMemory << 8;
        packet[2] = u32(copy.DstAddress());
        packet[3] = u32(copy.DstAddress() >> 32);
        std::memcpy(&packet[4], &*value, bytes);
        if (rasterizer->RunInOrder(&Tasks::WriteDataTask, packet.data(),
                                   (Header{packet[0]}.BodyWords() + 1) * sizeof(u32),
                                   BbToggle::PipelinedMemoryWrites, false)) {
            NotePendingWrite(copy.DstAddress(), &packet[4], bytes);
            rasterizer->NotePendingGpuWrite(copy.DstAddress(), bytes);
        }
        return;
    }
    Tasks::CopyTask task{};
    task.num_bytes = bytes;
    task.dst_gds = dst == BbCp::CopyData::DstGds;
    task.dst = task.dst_gds ? copy.w[3] : copy.DstAddress();
    if (value) {
        task.fill = true;
        task.value = *value;
    } else {
        task.src_gds = src == BbCp::CopyData::SrcGds;
        task.src = task.src_gds ? copy.w[1] : copy.SrcAddress();
        if (!task.src_gds) {
            rasterizer->NotePendingRead(task.src, bytes);
        }
    }
    rasterizer->RunInOrder(&Tasks::CopyDataTask, &task, sizeof(task),
                           BbToggle::PipelinedMemoryWrites, false);
    if (!task.dst_gds) {
        rasterizer->NotePendingGpuWrite(task.dst, bytes);
    }
}

void CommandProcessor::SyncForCpuRead(VAddr address, u64 size) {
    if (!rasterizer) {
        return;
    }
    // The command processor reads memory when it reaches the packet; the GPU work recorded before
    // it may still be queued or running (this thread decodes ahead of it).
    rasterizer->DrainDrawPipe();
    rasterizer->Finish();
    rasterizer->ReadMemory(address, size, true); // this is the thread ReadMemory would ask
}

bool CommandProcessor::PredicationSkips(u32 header) {
    if (!predication.active || !(header & 1)) {
        return false;
    }
    if (!predication.evaluated) {
        predication.evaluated = true;
        bool any = false, ready = true;
        for (const auto& test : predication.tests) {
            switch (test.op) {
            case SetPredication::ZPass: {
                SyncForCpuRead(test.address, u64(num_counter_pairs) * 16);
                // The samples between each depth block's begin and end counters.
                constexpr u64 Valid = 0x8000000000000000ull;
                const auto* counters = reinterpret_cast<const u64*>(test.address);
                u64 samples = 0;
                for (u32 i = 0; i < num_counter_pairs; ++i) {
                    const u64 begin = counters[i * 2], end = counters[i * 2 + 1];
                    if (!(begin & Valid) || !(end & Valid)) {
                        ready = false;
                        continue;
                    }
                    samples += (end & ~Valid) - (begin & ~Valid);
                }
                any |= samples != 0;
                break;
            }
            case SetPredication::Bool64:
                SyncForCpuRead(test.address, sizeof(u64));
                any |= *reinterpret_cast<const u64*>(test.address) != 0;
                break;
            case SetPredication::Bool32:
                SyncForCpuRead(test.address, sizeof(u32));
                any |= *reinterpret_cast<const u32*>(test.address) != 0;
                break;
            default:
                // PrimCount (streamout overflow): none is tracked; it held.
                any |= !predication.draw_if_true;
                break;
            }
        }
        const bool draw =
            (!ready && predication.hint_no_wait) || (predication.draw_if_true ? any : !any);
        predication.skip = !draw;
    }
    predication.skipped += predication.skip ? 1 : 0;
    return predication.skip;
}

// ---- Constant engine -------------------------------------------------------------------------

CommandProcessor::Status CommandProcessor::RunConstantEngine(Work& work) {
    Walk& walk = work.ce;
    while (!walk.Done()) {
        RunCommands();
        Level& level = walk.levels[walk.top];
        if (level.at >= level.end) {
            --walk.top;
            continue;
        }
        const u32 header = *level.at;
        if ((header >> 30) != 3) {
            UNREACHABLE_MSG("constant engine: PM4 type {} packet", header >> 30);
        }
        const u32 body_words = Header{header}.BodyWords();
        const u32* body = level.at + 1;
        switch (Header{header}.Opcode()) {
        case Op::Nop:
            break;
        case Op::WriteConstRam:
            std::memcpy(constant_ram.data() + ConstRam::WriteOffset(body), body + 1,
                        (body_words - 1) * sizeof(u32));
            break;
        case Op::DumpConstRam: {
            const VAddr address = ConstRam::DumpAddress(body);
            const u32 bytes = ConstRam::DumpBytes(body);
            const u8* from = constant_ram.data() + ConstRam::DumpOffset(body);
            if (BbCeStats::Enabled()) {
                BbCeStats::NoteDump(address, bytes);
            }
            if (rasterizer && bytes != 0u) {
                rasterizer->NoteConstRamWrite(address, bytes);
            }
            // Earlier draws on the recording thread may still read constants here: only those
            // reading these bytes are waited for.
            if (rasterizer) {
                rasterizer->WaitForPendingReads(address, bytes);
            }
            WatchCommandWrite("DumpConstRam", address, bytes, from);
            BbFreeCheck::Check(address, bytes, from, BbFreeCheck::ConstRam);
            std::memcpy(reinterpret_cast<void*>(address), from, bytes);
            // No write tracking: the caches hear of it (in order, on the recording thread).
            if (rasterizer && !VideoCore::WriteTracking()) {
                rasterizer->NoteCommandWriteInOrder(address, from, bytes);
            }
            break;
        }
        case Op::IncrementCeCounter:
            ++cblock.ce_count;
            break;
        case Op::WaitOnDeCounterDiff:
            if (cblock.de_count - cblock.ce_count >= body[0]) {
                return Status::Wait; // the draw engine catches up
            }
            break;
        case Op::IndirectBufferConst: {
            const auto ib = IndirectBuffer::From(body);
            level.at += 1 + body_words;
            walk.Push({ib.Address(), ib.Dwords()}, level.depth + 1);
            continue;
        }
        default:
            UNREACHABLE_MSG("constant engine: PM4 opcode {:#x} not handled",
                            u32(Header{header}.Opcode()));
        }
        level.at += 1 + body_words;
    }
    return Status::Done;
}

// ---- Fences handed to the draw recording thread ----------------------------------------------

void CommandProcessor::DropReachedFences() {
    while (!pending_fences.empty() &&
           rasterizer->DrawPipeReached(pending_fences.front().position) &&
           rasterizer->SignalsPublished(pending_fences.front().position)) {
        pending_fences.pop_front();
    }
}

void CommandProcessor::NotePending(VAddr address, u64 value, u32 bytes, bool eop) {
    BbWriteLog::NoteIntent(address, &value, bytes,
                           eop ? BbWriteLog::FenceIntent : BbWriteLog::EosIntent);
    pending_fences.push_back({address, value, bytes, rasterizer->DrawPipeHead()});
    rasterizer->NotePendingGpuWrite(address, bytes);
}

void CommandProcessor::NotePendingEop(const EventWriteEop& eop) {
    DropReachedFences();
    eop.Signal([&](void* address, u64 value,
                   u32 bytes) { NotePending(reinterpret_cast<VAddr>(address), value, bytes, true); },
               [] {});
}

void CommandProcessor::NotePendingEos(const EventWriteEos& eos) {
    DropReachedFences();
    if (eos.Command() == EventWriteEos::SignalFence) {
        NotePending(eos.Address(), eos.Value(), sizeof(u32), false);
    }
}

void CommandProcessor::NotePendingWrite(VAddr address, const u32* data, u32 bytes) {
    if (bytes > sizeof(u64)) {
        return; // labels are small; larger writes are not waited on
    }
    u64 value = 0;
    std::memcpy(&value, data, bytes);
    pending_fences.push_back({address, value, bytes, rasterizer->DrawPipeHead()});
}

bool CommandProcessor::PendingFenceValue(VAddr address, u32& value) {
    for (auto it = pending_fences.rbegin(); it != pending_fences.rend(); ++it) {
        if (rasterizer->DrawPipeReached(it->position) && rasterizer->SignalsPublished(it->position)) {
            break; // written already, or a queued GPU signal (below)
        }
        if (address >= it->address && address + sizeof(u32) <= it->address + it->num_bytes) {
            value = u32(it->data >> ((address - it->address) * 8));
            return true;
        }
    }
    // BB_HONEST_LABELS: past the recording thread, a fence waits for the GPU to finish the work
    // before it; in stream order it is met already.
    if (Vulkan::Rasterizer::HonestLabels() && rasterizer) {
        u64 data = 0;
        if (rasterizer->PendingSignalValue(address, data)) {
            value = u32(data);
            return true;
        }
        if ((address & 7) == 4 && rasterizer->PendingSignalValue(address - 4, data)) {
            value = u32(data >> 32); // the high half of a 64-bit fence
            return true;
        }
    }
    return false;
}

size_t CommandProcessor::QueueSize(u32 queue) {
    std::scoped_lock lock{queues[queue].mutex};
    return queues[queue].works.size();
}

} // namespace BbCp
