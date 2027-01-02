// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_static_mesh_registry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "buffers/buffer.h"
#include "buffers/direct_buffers.h"
#include "render/rt_accel_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_frame_capture.h"
#include "shim/bb_golden_engine.h"
#include "textures/texture_cache.h"
#include "vulkan/instance.h"

namespace Vulkan {

// Compile-time seal of `IsValidDolTextureFormat` integer constants against real `vk::Format` enums.
static_assert(static_cast<u32>(vk::Format::eBc7UnormBlock) == 145u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eBc7UnormBlock), 1024u, 512u));
static_assert(static_cast<u32>(vk::Format::eBc6HUfloatBlock) == 143u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eBc6HUfloatBlock), 512u, 512u));
static_assert(static_cast<u32>(vk::Format::eBc6HSfloatBlock) == 144u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eBc6HSfloatBlock), 512u, 512u));
static_assert(static_cast<u32>(vk::Format::eR16G16B16A16Sfloat) == 97u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eR16G16B16A16Sfloat), 128u, 128u));
static_assert(static_cast<u32>(vk::Format::eR8G8B8A8Unorm) == 37u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eR8G8B8A8Unorm), 1u, 1u) &&
              !IsValidDolTextureFormat(static_cast<u32>(vk::Format::eR8G8B8A8Unorm), 256u, 256u));
static_assert(static_cast<u32>(vk::Format::eB8G8R8A8Unorm) == 44u &&
              IsValidDolTextureFormat(static_cast<u32>(vk::Format::eB8G8R8A8Unorm), 1u, 1u));
static_assert(static_cast<u32>(vk::Format::eBc1RgbaUnormBlock) == 133u &&
              !IsValidDolTextureFormat(static_cast<u32>(vk::Format::eBc1RgbaUnormBlock), 2048u, 2048u));

namespace {

// Global CPU 1 <-> CPU 3 lock-free state & mutex-guarded queues (zero static PT_TLS).
struct GlobalRegistryBridge {
    std::mutex reg_mutex;
    std::vector<std::pair<StaticEntityRegHeader, std::vector<StaticSubmeshRegDesc>>> pending_regs;
    std::vector<PendingEntityRelease> pending_entity_releases;
    std::atomic<bool> has_pending_regs_or_releases{false};

    std::mutex retire_mutex;
    struct RetireEntry {
        VAddr addr{0};
        u64 size{0};
        u64 tick{0};
    };
    std::vector<RetireEntry> pending_retires;
    std::atomic<bool> has_pending_retires{false};
    std::atomic<u32> maint_audit_poll{0u};

    std::mutex slot_mutex;
    std::vector<u32> free_entity_slots;
    u32 next_entity_slot{0};
    u32 entity_gen_counter{1};

    // CPU 1 -> CPU 3 circular ring of batched shadow culling views (`CullView[N]`), separated
    // strictly by `pass_kind` (`0 = LocalShadow`, `1 = CsmDepth`) with explicit CPU 1 sealing.
    std::mutex batch_mutex;
    ShadowCullBatchRing<128u> cull_batches{};

    // CPU 1 -> CPU 3 circular ring of Main-Scene (passId 0x3e) G-Buffer MDI frame submits.
    // Each slot holds its own `live_mat_ids` and `entity_state_snap` keyed by `frame_id` so CPU 1
    // frame F+1 never clobbers CPU 3 frame F during pipelined execution.
    struct GbufFrameRingEntry {
        GbufMdiFrameSubmit frame{};
        u32 live_mat_frame_id{0};
        u32 live_mat_count{0};
        bool live_mat_srcs_valid{false};
        GbufLiveMatIdAudit lset_audit{};
        std::unique_ptr<u8[]> live_mat_ids;  // Lazy-allocated 16 KiB/slot (0 B when GbufMdi Off)
        std::unique_ptr<u8[]> live_mat_srcs; // Lazy-allocated 16 KiB/slot (0 B unless Bisector ON)
        GbufEntityStateSnapshotSlot entity_state_snap{}; // Lazy 64 KiB/slot (0 B when Off)
    };
    std::mutex gbuf_frame_mutex;
    std::array<GbufFrameRingEntry, kGbufFrameRingSlots> gbuf_frame_ring{};
    std::atomic<u32> last_submitted_gbuf_frame_id{0};
    std::atomic<u32> last_cpu1_finished_gbuf_frame_id{0};

    // Heap-allocated dense arrays (zero static PT_TLS, O(1) lock-free reads/writes on hot paths).
    std::unique_ptr<std::atomic<u32>[]> entity_ready_gen;
    std::unique_ptr<std::atomic<u32>[]> entity_live_state;
    std::unique_ptr<std::atomic<u32>[]> slot_active_gen;
    std::atomic<u32> entity_slot_high_water{0};
    std::atomic<bool> initialized{false};

    // Audit counters updated on CPU 1 (relaxed atomics).
    std::atomic<u64> entities_pure_opaque{0};
    std::atomic<u64> entities_mixed_mdi{0};
    std::atomic<u64> entities_fallback{0};
    std::atomic<u64> submeshes_opaque_mdi{0};
    std::atomic<u64> submeshes_fallback{0};
    std::atomic<u64> submeshes_wind_or_skin{0};
    std::atomic<u64> submeshes_fb_alpha{0};
    std::atomic<u64> submeshes_fb_cutout{0};
    std::atomic<u64> submeshes_fb_bone_obj{0};
    std::atomic<u64> rt_mixed_submeshes_skipped{0};
    std::atomic<u64> gbuf_legacy_cpu1_skipped{0};
    std::atomic<u64> gbuf_legacy_rt_skipped{0};
    std::array<std::atomic<u64>, 8> gbuf_rt_skip_diag{};
    std::atomic<u64> gbuf_placeholder_active{0};
    std::atomic<u64> gbuf_placeholder_total{0};
    std::atomic<u64> gbuf_placeholder_resynced{0};
    std::atomic<bool> gbuf_motion_or_proxy_blocked{false};
    RetiredEntityBitset entity_tex_retired_bits{};
    std::atomic<bool> force_resync_all_entities{false};
    std::atomic<u64> legacy_gbuf_tex_bind_ovr{0};
    std::atomic<u64> legacy_gbuf_tex_bind_plain{0};
    std::mutex legacy_tex_probe_mutex;
    StaticMeshRegistry::LegacyGbufTexProbeSnapshot legacy_tex_probe{};
    std::array<std::atomic<u64>, 10> fallback_reasons{};
    std::array<std::atomic<u64>, 8> tex_extract_diag{};

    std::atomic<bool> active_registry_present{false};

    void EnsureInit() {
        if (initialized.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock lk{slot_mutex};
        if (initialized.load(std::memory_order_relaxed)) {
            return;
        }
        entity_ready_gen = std::make_unique<std::atomic<u32>[]>(kMaxStaticMeshEntities);
        entity_live_state = std::make_unique<std::atomic<u32>[]>(kMaxStaticMeshEntities);
        slot_active_gen = std::make_unique<std::atomic<u32>[]>(kMaxStaticMeshEntities);
        for (u32 i = 0; i < kMaxStaticMeshEntities; ++i) {
            entity_ready_gen[i].store(0u, std::memory_order_relaxed);
            entity_live_state[i].store(0u, std::memory_order_relaxed);
            slot_active_gen[i].store(0u, std::memory_order_relaxed);
        }
        entity_tex_retired_bits.ClearAll();
        initialized.store(true, std::memory_order_release);
    }

    void TryRecycleSlot(u32 eslot, u32 expected_gen) noexcept {
        if (!initialized.load(std::memory_order_acquire) || eslot >= kMaxStaticMeshEntities ||
            expected_gen == 0u) {
            return;
        }
        std::scoped_lock lk{slot_mutex};
        if (slot_active_gen[eslot].load(std::memory_order_relaxed) == expected_gen) {
            slot_active_gen[eslot].store(0u, std::memory_order_release);
            entity_ready_gen[eslot].store(0u, std::memory_order_release);
            entity_live_state[eslot].store(0u, std::memory_order_release);
            free_entity_slots.push_back(eslot);
        }
    }
};

GlobalRegistryBridge& Bridge() noexcept {
    static GlobalRegistryBridge b{};
    return b;
}

inline void ComputeBoundingSphere(const float mn[3], const float mx[3], float out[4]) noexcept {
    const float cx = 0.5f * (mn[0] + mx[0]);
    const float cy = 0.5f * (mn[1] + mx[1]);
    const float cz = 0.5f * (mn[2] + mx[2]);
    const float ex = 0.5f * (mx[0] - mn[0]);
    const float ey = 0.5f * (mx[1] - mn[1]);
    const float ez = 0.5f * (mx[2] - mn[2]);
    const float r2 = ex * ex + ey * ey + ez * ez;
    out[0] = cx;
    out[1] = cy;
    out[2] = cz;
    out[3] = (r2 > 0.0f && std::isfinite(r2)) ? std::sqrt(r2) : 0.0f;
}

inline bool RangesOverlap(VAddr a0, u64 asz, VAddr b0, u64 bsz) noexcept {
    if (asz == 0u || bsz == 0u) {
        return false;
    }
    const VAddr a1 = a0 + asz;
    const VAddr b1 = b0 + bsz;
    return a0 < b1 && b0 < a1;
}

} // namespace

// ============================================================================
// Static Thread-Safe Bridge Methods
// ============================================================================

u32 StaticMeshRegistry::AllocateEntitySlotGlobal(u32& out_gen) noexcept {
    auto& b = Bridge();
    b.EnsureInit();
    std::scoped_lock lk{b.slot_mutex};
    u32 slot = kInvalidEntitySlot;
    if (!b.free_entity_slots.empty()) {
        slot = b.free_entity_slots.back();
        b.free_entity_slots.pop_back();
    } else if (b.next_entity_slot < kMaxStaticMeshEntities) {
        slot = b.next_entity_slot++;
        b.entity_slot_high_water.store(b.next_entity_slot, std::memory_order_release);
    } else {
        out_gen = 0u;
        return kInvalidEntitySlot;
    }
    u32 gen = ++b.entity_gen_counter;
    gen &= 0x00FFFFFFu;
    if (gen == 0u) {
        gen = ++b.entity_gen_counter & 0x00FFFFFFu;
        if (gen == 0u) {
            gen = 1u;
        }
    }
    b.slot_active_gen[slot].store(gen, std::memory_order_release);
    b.entity_ready_gen[slot].store(0u, std::memory_order_release);
    b.entity_live_state[slot].store(PackEntityLiveState(false, 0u, gen), std::memory_order_release);
    out_gen = gen;
    return slot;
}

void StaticMeshRegistry::ReleaseEntitySlotGlobal(u32 entity_slot, u32 expected_gen) noexcept {
    auto& b = Bridge();
    if (!b.initialized.load(std::memory_order_acquire) || entity_slot >= kMaxStaticMeshEntities ||
        expected_gen == 0u) {
        return;
    }
    // 0-frame disable on GPU only if this generation still owns the slot (never clobber a
    // slot that was already retired by CPU 3 and recycled to a newer generation).
    if (b.slot_active_gen[entity_slot].load(std::memory_order_acquire) == expected_gen) {
        u32 expected_ready = expected_gen;
        b.entity_ready_gen[entity_slot].compare_exchange_strong(expected_ready, 0u,
                                                                std::memory_order_acq_rel);
        u32 cur_live = b.entity_live_state[entity_slot].load(std::memory_order_acquire);
        while ((cur_live >> 8u) == expected_gen) {
            if (b.entity_live_state[entity_slot].compare_exchange_weak(cur_live, 0u,
                                                                       std::memory_order_acq_rel)) {
                break;
            }
        }
    }
    const u32 sub_fid = b.last_submitted_gbuf_frame_id.load(std::memory_order_acquire);
    const u32 cpu1_fid = b.last_cpu1_finished_gbuf_frame_id.load(std::memory_order_acquire);
    u32 release_after_fid = sub_fid;
    if (cpu1_fid != 0u &&
        (release_after_fid == 0u || static_cast<s32>(cpu1_fid - release_after_fid) > 0)) {
        release_after_fid = cpu1_fid;
    }
    {
        std::scoped_lock lk{b.reg_mutex};
        b.pending_entity_releases.push_back(
            PendingEntityRelease{entity_slot, expected_gen, release_after_fid});
        b.has_pending_regs_or_releases.store(true, std::memory_order_release);
    }
}

void StaticMeshRegistry::EnqueueEntityRegistrationGlobal(const StaticEntityRegHeader& hdr,
                                                         const StaticSubmeshRegDesc* submeshes,
                                                         u32 submesh_count) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    b.EnsureInit();
    const auto cls = static_cast<StaticEntityClass>(hdr.entity_class);
    if (cls == StaticEntityClass::PureOpaqueMdi) {
        b.entities_pure_opaque.fetch_add(1u, std::memory_order_relaxed);
    } else if (cls == StaticEntityClass::MixedMdi) {
        b.entities_mixed_mdi.fetch_add(1u, std::memory_order_relaxed);
    } else {
        b.entities_fallback.fetch_add(1u, std::memory_order_relaxed);
    }
    u32 shadow_mdi_subs = 0u;
    if (submeshes != nullptr) {
        for (u32 i = 0; i < submesh_count; ++i) {
            if (submeshes[i].is_shadow_caster != 0u) {
                ++shadow_mdi_subs;
            }
        }
    }
    b.submeshes_opaque_mdi.fetch_add(shadow_mdi_subs, std::memory_order_relaxed);
    b.submeshes_fallback.fetch_add(hdr.fallback_submesh_count, std::memory_order_relaxed);
    b.submeshes_wind_or_skin.fetch_add(hdr.wind_or_skin_submeshes, std::memory_order_relaxed);
    b.submeshes_fb_cutout.fetch_add(hdr.cutout_gbuf_submeshes, std::memory_order_relaxed);
    b.submeshes_fb_bone_obj.fetch_add(hdr.bone_obj_fb_submeshes, std::memory_order_relaxed);
    const u32 non_wind_fb = (hdr.fallback_submesh_count > hdr.wind_or_skin_submeshes)
                                ? (hdr.fallback_submesh_count - hdr.wind_or_skin_submeshes)
                                : 0u;
    const u32 non_alpha_other =
        static_cast<u32>(hdr.cutout_gbuf_submeshes) + static_cast<u32>(hdr.bone_obj_fb_submeshes);
    if (non_wind_fb > non_alpha_other) {
        b.submeshes_fb_alpha.fetch_add(non_wind_fb - non_alpha_other, std::memory_order_relaxed);
    }

    if (submesh_count == 0u || submeshes == nullptr || hdr.entity_slot >= kMaxStaticMeshEntities ||
        hdr.entity_gen == 0u) {
        return;
    }

    const u32 clamped = std::min<u32>(submesh_count, kMaxSubmeshesPerEntity);
    // CAS live state only if this generation still owns the slot (never resurrect a released slot).
    if (b.slot_active_gen[hdr.entity_slot].load(std::memory_order_acquire) != hdr.entity_gen) {
        return;
    }
    const u32 packed =
        PackEntityLiveState(true, hdr.initial_lod, hdr.entity_gen, hdr.initial_raw_lod);
    u32 cur_live = b.entity_live_state[hdr.entity_slot].load(std::memory_order_acquire);
    bool updated_live = false;
    while ((cur_live >> 8u) == hdr.entity_gen) {
        if (b.entity_live_state[hdr.entity_slot].compare_exchange_weak(
                cur_live, packed, std::memory_order_acq_rel)) {
            updated_live = true;
            break;
        }
    }
    if (!updated_live) {
        return;
    }
    std::vector<StaticSubmeshRegDesc> copy(submeshes, submeshes + clamped);
    {
        std::scoped_lock lk{b.reg_mutex};
        b.pending_regs.emplace_back(hdr, std::move(copy));
        b.has_pending_regs_or_releases.store(true, std::memory_order_release);
    }
}

void StaticMeshRegistry::NoteFallbackEntityGlobal(u32 fallback_submeshes,
                                                  u32 wind_or_skin_submeshes) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    const u32 reason = (wind_or_skin_submeshes >> 16u) & 0xFu;
    const u32 wind_cnt = wind_or_skin_submeshes & 0xFFFFu;
    const u32 cutout_cnt = (wind_or_skin_submeshes >> 20u) & 0xFFFu;
    b.entities_fallback.fetch_add(1u, std::memory_order_relaxed);
    b.submeshes_fallback.fetch_add(fallback_submeshes, std::memory_order_relaxed);
    b.submeshes_wind_or_skin.fetch_add(wind_cnt, std::memory_order_relaxed);
    b.submeshes_fb_cutout.fetch_add(cutout_cnt, std::memory_order_relaxed);
    const u32 non_wind_fb =
        (fallback_submeshes > wind_cnt) ? (fallback_submeshes - wind_cnt) : 0u;
    if (non_wind_fb > cutout_cnt) {
        const u32 rem = non_wind_fb - cutout_cnt;
        if (reason == 5u) {
            b.submeshes_fb_alpha.fetch_add(rem, std::memory_order_relaxed);
        } else if (reason == 3u || reason == 7u) {
            // reason 3 = mixed `<Obj` props, reason 7 = multi-bone/skinned `<Obj`
            b.submeshes_fb_bone_obj.fetch_add(rem, std::memory_order_relaxed);
        }
    }
    b.fallback_reasons[(reason < 10u) ? reason : 9u].fetch_add(1u, std::memory_order_relaxed);
}

void StaticMeshRegistry::NoteTexExtractDiagGlobal(const u32 diag8[8]) noexcept {
    if (!diag8) {
        return;
    }
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    for (size_t i = 0; i < 8u; ++i) {
        if (diag8[i] != 0u) {
            b.tex_extract_diag[i].fetch_add(diag8[i], std::memory_order_relaxed);
        }
    }
}

void StaticMeshRegistry::NoteRtMixedSkippedGlobal(u64 skipped_submeshes) noexcept {
    if (skipped_submeshes != 0u) {
        Bridge().rt_mixed_submeshes_skipped.fetch_add(skipped_submeshes, std::memory_order_relaxed);
    }
}

void StaticMeshRegistry::NoteGbufLegacySkippedGlobal(u64 cpu1_skipped, u64 rt_skipped,
                                                     const u64* diag8) noexcept {
    auto& b = Bridge();
    if (cpu1_skipped != 0u) {
        b.gbuf_legacy_cpu1_skipped.fetch_add(cpu1_skipped, std::memory_order_relaxed);
    }
    if (rt_skipped != 0u) {
        b.gbuf_legacy_rt_skipped.fetch_add(rt_skipped, std::memory_order_relaxed);
    }
    if (diag8 != nullptr) {
        for (size_t i = 0; i < 8u; ++i) {
            if (diag8[i] != 0u) {
                b.gbuf_rt_skip_diag[i].fetch_add(diag8[i], std::memory_order_relaxed);
            }
        }
    }
}

void StaticMeshRegistry::NoteGbufPlaceholderStatsGlobal(u64 active_ents, u64 total_ents,
                                                        u64 resynced_ents) noexcept {
    auto& b = Bridge();
    b.gbuf_placeholder_active.store(active_ents, std::memory_order_relaxed);
    b.gbuf_placeholder_total.store(total_ents, std::memory_order_relaxed);
    b.gbuf_placeholder_resynced.store(resynced_ents, std::memory_order_relaxed);
}

StaticMeshRegistry::GbufLegacySkipStats
StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal() noexcept {
    auto& b = Bridge();
    GbufLegacySkipStats out{};
    out.cpu1_skipped = b.gbuf_legacy_cpu1_skipped.load(std::memory_order_relaxed);
    out.rt_skipped = b.gbuf_legacy_rt_skipped.load(std::memory_order_relaxed);
    for (size_t i = 0; i < 8u; ++i) {
        out.rt_diag[i] = b.gbuf_rt_skip_diag[i].load(std::memory_order_relaxed);
    }
    out.placeholder_active = b.gbuf_placeholder_active.load(std::memory_order_relaxed);
    out.placeholder_total = b.gbuf_placeholder_total.load(std::memory_order_relaxed);
    out.placeholder_resynced = b.gbuf_placeholder_resynced.load(std::memory_order_relaxed);
    return out;
}

void StaticMeshRegistry::NoteLegacyGbufTexBindGlobal(bool used_ovr) noexcept {
    auto& b = Bridge();
    if (used_ovr) {
        b.legacy_gbuf_tex_bind_ovr.fetch_add(1u, std::memory_order_relaxed);
    } else {
        b.legacy_gbuf_tex_bind_plain.fetch_add(1u, std::memory_order_relaxed);
    }
}

void StaticMeshRegistry::RecordLegacyGbufPlainProbeGlobal(u64 diff0_va, u64 norm0_va,
                                                          u32 flags) noexcept {
    auto& b = Bridge();
    std::scoped_lock lk{b.legacy_tex_probe_mutex};
    if (!b.legacy_tex_probe.has_plain_probe) {
        b.legacy_tex_probe.has_plain_probe = true;
        b.legacy_tex_probe.plain_diff0_va = diff0_va;
        b.legacy_tex_probe.plain_norm0_va = norm0_va;
        b.legacy_tex_probe.plain_flags = flags;
    }
}

void StaticMeshRegistry::RecordLegacyGbufOvrProbeGlobal(u64 ovr_diff0_va, u64 ovr_norm0_va,
                                                        u64 slot_diff0_va, u64 slot_norm0_va,
                                                        u32 flags) noexcept {
    auto& b = Bridge();
    std::scoped_lock lk{b.legacy_tex_probe_mutex};
    if (!b.legacy_tex_probe.has_ovr_probe) {
        b.legacy_tex_probe.has_ovr_probe = true;
        b.legacy_tex_probe.ovr_diff0_va = ovr_diff0_va;
        b.legacy_tex_probe.ovr_norm0_va = ovr_norm0_va;
        b.legacy_tex_probe.ovr_slot_diff0_va = slot_diff0_va;
        b.legacy_tex_probe.ovr_slot_norm0_va = slot_norm0_va;
        b.legacy_tex_probe.ovr_flags = flags;
    }
}

StaticMeshRegistry::LegacyGbufTexProbeSnapshot
StaticMeshRegistry::SnapshotLegacyGbufTexProbeGlobal() noexcept {
    auto& b = Bridge();
    LegacyGbufTexProbeSnapshot out{};
    {
        std::scoped_lock lk{b.legacy_tex_probe_mutex};
        out = b.legacy_tex_probe;
    }
    out.ovr_calls = b.legacy_gbuf_tex_bind_ovr.load(std::memory_order_relaxed);
    out.plain_calls = b.legacy_gbuf_tex_bind_plain.load(std::memory_order_relaxed);
    return out;
}

void NoteLegacyGbufTexBind(bool used_ovr) noexcept {
    StaticMeshRegistry::NoteLegacyGbufTexBindGlobal(used_ovr);
}

void RecordLegacyGbufPlainProbe(u64 diff0_va, u64 norm0_va, u32 flags) noexcept {
    StaticMeshRegistry::RecordLegacyGbufPlainProbeGlobal(diff0_va, norm0_va, flags);
}

void RecordLegacyGbufOvrProbe(u64 ovr_diff0_va, u64 ovr_norm0_va, u64 slot_diff0_va,
                              u64 slot_norm0_va, u32 flags) noexcept {
    StaticMeshRegistry::RecordLegacyGbufOvrProbeGlobal(ovr_diff0_va, ovr_norm0_va, slot_diff0_va,
                                                       slot_norm0_va, flags);
}

void StaticMeshRegistry::SetGbufMotionOrProxyBlockedGlobal(bool blocked) noexcept {
    Bridge().gbuf_motion_or_proxy_blocked.store(blocked, std::memory_order_release);
}

bool StaticMeshRegistry::IsGbufMotionOrProxyBlockedGlobal() noexcept {
    return Bridge().gbuf_motion_or_proxy_blocked.load(std::memory_order_acquire);
}

void StaticMeshRegistry::NoteEntityLiveStateGlobal(u32 entity_slot, u32 expected_gen,
                                                   bool is_active, u8 resolved_lod) noexcept {
    auto& b = Bridge();
    if (!b.initialized.load(std::memory_order_acquire) || entity_slot >= kMaxStaticMeshEntities ||
        expected_gen == 0u) {
        return;
    }
    if (b.slot_active_gen[entity_slot].load(std::memory_order_acquire) != expected_gen) {
        return;
    }
    const u32 packed = PackEntityLiveState(is_active, UnpackLiveLodArgResolved(resolved_lod),
                                           expected_gen, UnpackLiveLodArgRaw(resolved_lod));
    u32 cur = b.entity_live_state[entity_slot].load(std::memory_order_acquire);
    while ((cur >> 8u) == expected_gen) {
        if (b.entity_live_state[entity_slot].compare_exchange_weak(cur, packed,
                                                                   std::memory_order_acq_rel)) {
            break;
        }
    }
}

bool StaticMeshRegistry::IsEntityGpuReadyGlobal(u32 entity_slot, u32 expected_gen) noexcept {
    auto& b = Bridge();
    if (expected_gen == 0u || !b.initialized.load(std::memory_order_acquire) ||
        entity_slot >= kMaxStaticMeshEntities) {
        return false;
    }
    return b.entity_ready_gen[entity_slot].load(std::memory_order_acquire) == expected_gen;
}

void StaticMeshRegistry::NoteBufferRangeRetiredGlobal(VAddr addr, u64 size,
                                                      u64 retire_tick) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire) || size == 0u) {
        return;
    }
    std::scoped_lock lk{b.retire_mutex};
    b.pending_retires.push_back({addr, size, retire_tick});
    b.has_pending_retires.store(true, std::memory_order_release);
}

bool StaticMeshRegistry::EnqueueCullViewGlobal(u32 frame_id, const ShadowMdiViewSubmit& view,
                                               u32& out_batch_id, u32& out_view_idx) noexcept {
    out_batch_id = 0u;
    out_view_idx = 0u;
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return false;
    }
    const bool init = b.initialized.load(std::memory_order_acquire);
    const auto* live_states = init ? b.entity_live_state.get() : nullptr;
    const u32 live_hw = init ? b.entity_slot_high_water.load(std::memory_order_acquire) : 0u;
    std::scoped_lock lk{b.batch_mutex};
    return b.cull_batches.Enqueue(frame_id, view, out_batch_id, out_view_idx, live_states, live_hw);
}

void StaticMeshRegistry::SealCullBatchGlobal(u32 batch_id) noexcept {
    if (batch_id == 0u) {
        return;
    }
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    const bool init = b.initialized.load(std::memory_order_acquire);
    const auto* live_states = init ? b.entity_live_state.get() : nullptr;
    const u32 live_hw = init ? b.entity_slot_high_water.load(std::memory_order_acquire) : 0u;
    std::scoped_lock lk{b.batch_mutex};
    (void)b.cull_batches.Seal(batch_id, live_states, live_hw);
}

void StaticMeshRegistry::SealActiveCullBatchByKindGlobal(u32 pass_kind) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    const bool init = b.initialized.load(std::memory_order_acquire);
    const auto* live_states = init ? b.entity_live_state.get() : nullptr;
    const u32 live_hw = init ? b.entity_slot_high_water.load(std::memory_order_acquire) : 0u;
    std::scoped_lock lk{b.batch_mutex};
    (void)b.cull_batches.SealActiveByKind(pass_kind, live_states, live_hw);
}

bool StaticMeshRegistry::TryFetchCullBatch(u32 batch_id,
                                           std::vector<ShadowMdiViewSubmit>& out_views,
                                           std::vector<u32>* out_entity_states,
                                           bool* out_entity_states_valid) const {
    out_views.clear();
    if (out_entity_states) {
        out_entity_states->clear();
    }
    if (out_entity_states_valid) {
        *out_entity_states_valid = false;
    }
    if (batch_id == 0u) {
        return false;
    }
    auto& b = Bridge();
    std::scoped_lock lk{b.batch_mutex};
    return b.cull_batches.TryFetch(batch_id, out_views, out_entity_states, out_entity_states_valid);
}

void StaticMeshRegistry::FlushCullViewBuffer(u32 ring_idx, u32 view_count) noexcept {
    if (ring_idx >= active_cull_ring_slots_ || view_count == 0u) {
        return;
    }
    auto& buf = ring_[ring_idx].cull_view_buf;
    if (buf) {
        const u64 bytes =
            std::min<u64>(buf->SizeBytes(), static_cast<u64>(view_count) * sizeof(GpuShadowCullView));
        buf->Flush(0u, bytes);
    }
}

void StaticMeshRegistry::FreezeGbufEntityStatesGlobal(u32 frame_id) noexcept {
    if (frame_id == 0u) {
        return;
    }
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{b.gbuf_frame_mutex};
    auto& slot = b.gbuf_frame_ring[frame_id & (kGbufFrameRingSlots - 1u)];
    if (slot.entity_state_snap.frame_id != frame_id) {
        if (b.initialized.load(std::memory_order_acquire) && b.entity_live_state) {
            const u32 hw = std::min<u32>(b.entity_slot_high_water.load(std::memory_order_acquire),
                                         kMaxStaticMeshEntities);
            slot.entity_state_snap.CaptureFromAtomics(frame_id, b.entity_live_state.get(), hw);
        } else {
            slot.entity_state_snap.CaptureFromAtomics(frame_id, nullptr, 0u);
        }
    }
    const u32 prev_cpu1 = b.last_cpu1_finished_gbuf_frame_id.load(std::memory_order_relaxed);
    if (prev_cpu1 == 0u || static_cast<s32>(frame_id - prev_cpu1) > 0) {
        b.last_cpu1_finished_gbuf_frame_id.store(frame_id, std::memory_order_release);
    }
}

bool StaticMeshRegistry::SubmitGbufFrameGlobal(const GbufMdiFrameSubmit& frame) noexcept {
    if (frame.frame_id == 0u) {
        return false;
    }
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lk{b.gbuf_frame_mutex};
    auto& slot = b.gbuf_frame_ring[frame.frame_id & (kGbufFrameRingSlots - 1u)];
    slot.frame = frame;
    if (slot.live_mat_frame_id != frame.frame_id) {
        slot.live_mat_count = 0u;
        slot.lset_audit = {};
    }
    // Preserve CPU 1's pre-frozen Frame F snapshot when CPU 1 Frame F+1 already began retiring
    // or mutating entities before Render Thread executed `bb_gx_emit_gbuf_mdi_draw(F)` (refs #103).
    if (slot.entity_state_snap.frame_id != frame.frame_id) {
        if (b.initialized.load(std::memory_order_acquire) && b.entity_live_state) {
            const u32 hw = std::min<u32>(b.entity_slot_high_water.load(std::memory_order_acquire),
                                         kMaxStaticMeshEntities);
            slot.entity_state_snap.CaptureFromAtomics(frame.frame_id, b.entity_live_state.get(),
                                                      hw);
        } else {
            slot.entity_state_snap.CaptureFromAtomics(frame.frame_id, nullptr, 0u);
        }
    }
    b.last_submitted_gbuf_frame_id.store(frame.frame_id, std::memory_order_release);
    return true;
}

u32 StaticMeshRegistry::DrainRetiredTexEntitiesGlobal(u32* out_eslots, u32* out_gens,
                                                      u32 max_count) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return 0u;
    }
    return b.entity_tex_retired_bits.Drain(out_eslots, max_count, out_gens);
}

bool StaticMeshRegistry::ConsumeRetiredTexEntityGlobal(u32 entity_slot, u32 expected_gen) noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return false;
    }
    return b.entity_tex_retired_bits.TestAndClear(entity_slot, expected_gen);
}

void StaticMeshRegistry::RequestAllEntitiesResyncGlobal() noexcept {
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    b.force_resync_all_entities.store(true, std::memory_order_release);
}

void StaticMeshRegistry::SetGbufLiveMatIdsGlobal(u32 frame_id, const u8* ids, const u8* srcs,
                                                 u32 count, const u32* stats7) noexcept {
    if (frame_id == 0u) {
        return;
    }
    auto& b = Bridge();
    if (!b.active_registry_present.load(std::memory_order_acquire)) {
        return;
    }
    const u32 clamped = std::min<u32>(count, kMaxStaticMeshEntities);
    std::scoped_lock lk{b.gbuf_frame_mutex};
    auto& slot = b.gbuf_frame_ring[frame_id & (kGbufFrameRingSlots - 1u)];
    slot.live_mat_frame_id = frame_id;
    slot.lset_audit = {};
    if (stats7) {
        slot.lset_audit.active = stats7[0];
        slot.lset_audit.resolved = stats7[1];
        slot.lset_audit.sample_id = stats7[2];
        slot.lset_audit.fb_exact = stats7[3];
        slot.lset_audit.fb_k0 = stats7[4];
        slot.lset_audit.miss = stats7[5];
        slot.lset_audit.unique_cnt = stats7[6];
    }
    if (ids && clamped > 0u) {
        if (!slot.live_mat_ids) {
            slot.live_mat_ids = std::make_unique<u8[]>(kMaxStaticMeshEntities);
        }
        std::memcpy(slot.live_mat_ids.get(), ids, clamped);
        if (srcs) {
            if (!slot.live_mat_srcs) {
                slot.live_mat_srcs = std::make_unique<u8[]>(kMaxStaticMeshEntities);
            }
            std::memcpy(slot.live_mat_srcs.get(), srcs, clamped);
            slot.live_mat_srcs_valid = true;
        } else {
            slot.live_mat_srcs_valid = false;
        }
        slot.live_mat_count = clamped;
    } else {
        slot.live_mat_count = 0u;
        slot.live_mat_srcs_valid = false;
    }
}

bool StaticMeshRegistry::TryFetchGbufFrame(u32 frame_id, GbufMdiFrameSubmit& out_frame,
                                           u8* out_live_mat_ids, u32 max_live_mat_ids,
                                           u32* out_live_mat_count,
                                           GbufLiveMatIdAudit* out_lset_audit,
                                           u8* out_live_mat_srcs, u32* out_entity_states,
                                           u32 max_entity_states, u32* out_entity_states_hw,
                                           bool* out_entity_states_valid) const noexcept {
    if (out_live_mat_count) {
        *out_live_mat_count = 0u;
    }
    if (out_lset_audit) {
        *out_lset_audit = {};
    }
    if (out_entity_states_hw) {
        *out_entity_states_hw = 0u;
    }
    if (out_entity_states_valid) {
        *out_entity_states_valid = false;
    }
    if (frame_id == 0u) {
        return false;
    }
    auto& b = Bridge();
    std::scoped_lock lk{b.gbuf_frame_mutex};
    const auto& slot = b.gbuf_frame_ring[frame_id & (kGbufFrameRingSlots - 1u)];
    if (slot.frame.frame_id != frame_id) {
        return false;
    }
    out_frame = slot.frame;
    if (slot.live_mat_frame_id == frame_id) {
        if (out_lset_audit) {
            *out_lset_audit = slot.lset_audit;
        }
        if (out_live_mat_ids && max_live_mat_ids > 0u && slot.live_mat_ids &&
            slot.live_mat_count > 0u) {
            const u32 n = std::min<u32>(slot.live_mat_count, max_live_mat_ids);
            std::memcpy(out_live_mat_ids, slot.live_mat_ids.get(), n);
            if (out_live_mat_srcs) {
                if (slot.live_mat_srcs && slot.live_mat_srcs_valid) {
                    std::memcpy(out_live_mat_srcs, slot.live_mat_srcs.get(), n);
                } else {
                    std::memset(out_live_mat_srcs, 3, n);
                }
            }
            if (out_live_mat_count) {
                *out_live_mat_count = n;
            }
        }
    }
    const bool snap_ok = slot.entity_state_snap.CopyOut(frame_id, out_entity_states,
                                                        max_entity_states, out_entity_states_hw);
    if (out_entity_states_valid) {
        *out_entity_states_valid = snap_ok;
    }
    return true;
}

void StaticMeshRegistry::NoteGbufFrameExecuted(u32 frame_id) noexcept {
    if (frame_id != 0u &&
        (last_executed_gbuf_frame_id_ == 0u ||
         static_cast<int32_t>(frame_id - last_executed_gbuf_frame_id_) > 0)) {
        last_executed_gbuf_frame_id_ = frame_id;
    }
    last_gbuf_exec_flip_ = FrameCapture::Flips();
    maint_ticks_since_gbuf_exec_ = 0u;
}

// ============================================================================
// Lifecycle & Lazy GPU Resource Allocation
// ============================================================================

StaticMeshRegistry::RingFrameBuffers::RingFrameBuffers() = default;
StaticMeshRegistry::RingFrameBuffers::~RingFrameBuffers() = default;
StaticMeshRegistry::GbufRingFrameBuffers::GbufRingFrameBuffers() = default;
StaticMeshRegistry::GbufRingFrameBuffers::~GbufRingFrameBuffers() = default;
StaticMeshRegistry::UploadStagingSlot::UploadStagingSlot() = default;
StaticMeshRegistry::UploadStagingSlot::~UploadStagingSlot() = default;

namespace {
std::mutex g_static_mesh_inst_mutex;
StaticMeshRegistry* g_static_mesh_active = nullptr;
} // namespace

StaticMeshRegistry::StaticMeshRegistry(const Instance& instance_, Scheduler& scheduler_,
                                       Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      mode_{GetShadowMdiMode()}, gbuf_mode_{GetGbufMdiMode()},
      supported_{instance_.IsGpuDrivenMdiSupported()} {
    if ((mode_ != ShadowMdiMode::Off || gbuf_mode_ != GbufMdiMode::Off) && !supported_) {
        std::fprintf(stderr,
                     "[GpuStaticMeshRegistry] Disabled: Vulkan device missing required MDI/BDA/"
                     "DrawIndirectCount/ShaderDrawParameters/SubgroupQuad features (auto-fallback "
                     "to legacy CPU path)\n");
        mode_ = ShadowMdiMode::Off;
        gbuf_mode_ = GbufMdiMode::Off;
        BbGoldenEngine::DisableGpuShadowMdi();
        BbGoldenEngine::DisableGpuGbufMdi();
    } else if (gbuf_mode_ != GbufMdiMode::Off && !instance_.IsBindlessSupported()) {
        std::fprintf(stderr,
                     "[GpuStaticMeshRegistry] Static G-Buffer MDI disabled: Vulkan device lacks "
                     "required Set 2 Bindless descriptor indexing (auto-fallback to legacy G-Buffer)\n");
        gbuf_mode_ = GbufMdiMode::Off;
        BbGoldenEngine::DisableGpuGbufMdi();
    }
    if (IsAvailable()) {
        auto& b = Bridge();
        b.EnsureInit();
        b.active_registry_present.store(true, std::memory_order_release);
        std::fprintf(stderr,
                     "[GpuStaticMeshRegistry] Armed (shadow_mdi=%u gbuf_mdi=%u, tight_vram=%u)\n",
                     static_cast<unsigned>(mode_), static_cast<unsigned>(gbuf_mode_),
                     instance.IsTightVramDevice() ? 1u : 0u);
    }
    {
        std::scoped_lock lk{g_static_mesh_inst_mutex};
        g_static_mesh_active = this;
    }
}

StaticMeshRegistry::~StaticMeshRegistry() {
    {
        std::scoped_lock lk{g_static_mesh_inst_mutex};
        if (g_static_mesh_active == this) {
            g_static_mesh_active = nullptr;
        }
    }
    auto& b = Bridge();
    b.active_registry_present.store(false, std::memory_order_release);
    if (resources_initialized_) {
        LogAuditSummary("shutdown");
    }
}

StaticMeshRegistry::GlobalTelemetry StaticMeshRegistry::SnapshotTelemetryGlobal() noexcept {
    GlobalTelemetry out{};
    std::scoped_lock lk{g_static_mesh_inst_mutex};
    if (!g_static_mesh_active) {
        out.shadow_mode = GetShadowMdiMode();
        out.gbuf_mode = GetGbufMdiMode();
        return out;
    }
    out.available = g_static_mesh_active->IsAvailable();
    out.shadow_mode = g_static_mesh_active->Mode();
    out.gbuf_mode = g_static_mesh_active->GbufMode();
    out.stats = g_static_mesh_active->SnapshotStats();
    return out;
}

bool StaticMeshRegistry::EnsureGpuResources() {
    if (resources_initialized_) {
        return true;
    }
    if (!IsAvailable()) {
        return false;
    }

    const auto pool = ComputeStaticMeshRegistryPoolProfile(instance.IsTightVramDevice());
    const u32 u16_cap_indices = pool.u16_cap_indices;
    const u32 u32_cap_indices = pool.u32_cap_indices;
    max_draws_per_view_bucket_ = pool.shadow_max_draws_per_view_bucket;
    active_cull_ring_slots_ = pool.shadow_cull_ring_slots;

    u16_arena_.Reset(u16_cap_indices);
    u32_arena_.Reset(u32_cap_indices);

    mega_ib_u16_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(u16_cap_indices) * sizeof(u16),
        VideoCore::MemoryType::DeviceLocal, "StaticIndexMegaU16");
    mega_ib_u32_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(u32_cap_indices) * sizeof(u32),
        VideoCore::MemoryType::DeviceLocal, "StaticIndexMegaU32");

    mesh_hot_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticMeshes) * sizeof(GpuStaticMeshHot),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticMeshHotSSBO");
    mesh_cold_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticMeshes) * sizeof(GpuStaticMeshCold),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticMeshColdSSBO");
    instance_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticInstances) * sizeof(GpuStaticInstance),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticInstanceSSBO");
    draw_group_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticDrawGroups) * sizeof(GpuDrawGroupEntry),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticDrawGroupSSBO");
    entity_lod_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticMeshEntities) * sizeof(GpuStaticEntityLodDesc),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticEntityLodSSBO");

    const u64 staging_bytes = pool.upload_staging_bytes; // Per-frame-in-flight ring
    for (u32 i = 0; i < kShadowMdiFramesInFlight; ++i) {
        upload_staging_ring_[i].buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, staging_bytes, VideoCore::MemoryType::HostUncached,
            "GpuStaticMeshUploadStaging");
        upload_staging_ring_[i].last_used_tick = 0u;
    }
    upload_staging_cursor_ = 0u;

    if (mode_ != ShadowMdiMode::Off) {
        const u64 indirect_bytes = static_cast<u64>(kMaxCullViewsPerBatch) * kNumShadowMdiBuckets *
                                   max_draws_per_view_bucket_ * sizeof(GpuIndirectDrawCmd);
        const u64 visible_bytes = static_cast<u64>(kMaxCullViewsPerBatch) * kNumShadowMdiBuckets *
                                  max_draws_per_view_bucket_ * sizeof(u32);
        const u64 count_bytes =
            static_cast<u64>(kMaxCullViewsPerBatch) * (kNumShadowMdiBuckets + 1u) * sizeof(u32);
        const u64 state_bytes = static_cast<u64>(kMaxStaticMeshEntities) * sizeof(u32);
        const u64 views_bytes = static_cast<u64>(kMaxCullViewsPerBatch) * sizeof(GpuShadowCullView);

        for (u32 i = 0; i < active_cull_ring_slots_; ++i) {
            auto& r = ring_[i];
            r.entity_state_buf = std::make_unique<VideoCore::Buffer>(
                instance, 0, state_bytes, VideoCore::MemoryType::Stream,
                "ShadowMdiEntityState");
            r.cull_view_buf = std::make_unique<VideoCore::Buffer>(
                instance, 0, views_bytes, VideoCore::MemoryType::Stream,
                "ShadowMdiCullViews");
            r.indirect_cmd_buf = std::make_unique<VideoCore::Buffer>(
                instance, 0, indirect_bytes, VideoCore::MemoryType::DeviceLocal,
                "ShadowMdiIndirectCmds");
            r.visible_inst_buf = std::make_unique<VideoCore::Buffer>(
                instance, 0, visible_bytes, VideoCore::MemoryType::DeviceLocal,
                "ShadowMdiVisibleInsts");
            r.draw_count_buf = std::make_unique<VideoCore::Buffer>(
                instance, 0, count_bytes, VideoCore::MemoryType::DeviceLocal,
                "ShadowMdiDrawCounts");
            r.last_used_tick = 0u;
            r.last_view_count = 0u;
            r.last_is_csm = false;
            r.has_pending_readback = false;
        }
        draw_count_readback_buf_ = std::make_unique<VideoCore::Buffer>(
            instance, 0, count_bytes * active_cull_ring_slots_, VideoCore::MemoryType::HostCached,
            "ShadowMdiDrawCountReadback");
    } else {
        active_cull_ring_slots_ = 0u;
    }

    cpu_meshes_hot_.resize(kMaxStaticMeshes);
    cpu_meshes_cold_.resize(kMaxStaticMeshes);
    mesh_meta_.resize(kMaxStaticMeshes);
    mesh_slot_pool_.Clear();
    cpu_instances_.resize(kMaxStaticInstances);
    instance_meta_.resize(kMaxStaticInstances);
    inst_slot_pool_.Clear();
    entity_slot_quarantine_.Clear();
    entity_to_instances_.resize(kMaxStaticMeshEntities);
    entity_gen_cpu3_.assign(kMaxStaticMeshEntities, 0u);
    entity_draw_group_.assign(kMaxStaticMeshEntities, 0u);
    entity_mat_ids_.assign(kMaxStaticMeshEntities, {});
    mat_id_to_eslots_.clear();
    scratch_entity_state_l1_.resize(kMaxStaticMeshEntities + (kMaxStaticMeshEntities / 4u));
    map_fp_index_.Reset(kMaxStaticMeshEntities);

    // Slot 0 in draw_group_ssbo is the canonical always-visible mask (`0xFFFFFFFF` x 8).
    draw_groups_.Reset(kMaxStaticDrawGroups);
    cpu_entity_lod_.assign(kMaxStaticMeshEntities, GpuStaticEntityLodDesc{});
    dirty_mesh_pages_.Clear();
    dirty_inst_pages_.Clear();
    dirty_dg_pages_.Clear();
    dirty_entity_gbuf_pages_.Clear();
    dirty_entity_lod_pages_.Clear();
    dirty_dg_pages_.MarkElement(0u);

    // Zero initial SSBO contents on GPU so unused slots are guaranteed inactive.
    runtime.FillBuffer(mesh_hot_ssbo_.get(), 0, mesh_hot_ssbo_->SizeBytes(), 0u);
    runtime.FillBuffer(instance_ssbo_.get(), 0, instance_ssbo_->SizeBytes(), 0u);
    runtime.FillBuffer(entity_lod_ssbo_.get(), 0, entity_lod_ssbo_->SizeBytes(), 0u);

    resources_initialized_ = true;
    if (IsGbufAvailable()) {
        (void)EnsureGbufGpuResources();
    }
    return true;
}

bool StaticMeshRegistry::EnsureGbufGpuResources() {
    if (gbuf_resources_initialized_) {
        return true;
    }
    if (!IsGbufAvailable()) {
        return false;
    }
    const auto pool = ComputeStaticMeshRegistryPoolProfile(instance.IsTightVramDevice());
    gbuf_max_draws_per_bucket_ = pool.gbuf_max_draws_per_bucket;

    entity_gbuf_cold_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, static_cast<u64>(kMaxStaticMeshEntities) * sizeof(GpuStaticEntityGbufCold),
        VideoCore::MemoryType::DeviceLocal, "GpuStaticEntityGbufColdSSBO");
    cpu_entity_gbuf_cold_.assign(kMaxStaticMeshEntities, GpuStaticEntityGbufCold{});
    entity_dol_tracker_.Reset(kMaxStaticMeshEntities);
    runtime.FillBuffer(entity_gbuf_cold_ssbo_.get(), 0, entity_gbuf_cold_ssbo_->SizeBytes(), 0u);

    // Layout of `entity_state_buf` (80 KiB total):
    //   [0 .. 16383]     u32 EntityLiveState (bit0=active, bits1..7=lod, bits8..31=entity_gen)
    //   [16384 .. 20479] packed u8 live LightEnvTable mat_id (4 bytes/u32, 0xFF = static fallback)
    constexpr u32 kLiveMatIdWords = kMaxStaticMeshEntities / 4u;
    const u64 state_bytes =
        static_cast<u64>(kMaxStaticMeshEntities + kLiveMatIdWords) * sizeof(u32);
    const u64 view_bytes = static_cast<u64>(kGbufMdiCullViewSlotStride) * 2u; // [0]=Phase1, [1]=Phase2
    const u64 indirect_bytes =
        static_cast<u64>(kNumGbufMdiBuckets) * gbuf_max_draws_per_bucket_ * sizeof(GpuIndirectDrawCmd);
    const u64 visible_bytes =
        static_cast<u64>(kNumGbufMdiBuckets) * gbuf_max_draws_per_bucket_ * sizeof(u32);
    const u64 sort_pairs_bytes =
        static_cast<u64>(kNumGbufMdiBuckets) * gbuf_max_draws_per_bucket_ * (2u * sizeof(u32));
    const u64 count_bytes = static_cast<u64>(kGbufMdiDrawCountWords) * sizeof(u32);
    const u64 p2_cand_bytes = static_cast<u64>(kMaxStaticInstances) * sizeof(u32);

    for (u32 i = 0; i < kGbufMdiCullRingSlots; ++i) {
        auto& r = gbuf_ring_[i];
        r.entity_state_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, state_bytes, VideoCore::MemoryType::Stream, "GbufMdiEntityState");
        if (!r.entity_state_buf->mapped_data.empty()) {
            std::memset(r.entity_state_buf->mapped_data.data(), 0x00,
                        static_cast<size_t>(kMaxStaticMeshEntities) * sizeof(u32));
            std::memset(r.entity_state_buf->mapped_data.data() +
                            static_cast<size_t>(kMaxStaticMeshEntities) * sizeof(u32),
                        0xFF, static_cast<size_t>(kLiveMatIdWords) * sizeof(u32));
            r.entity_state_buf->Flush(0u, state_bytes);
        }
        r.cull_view_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, view_bytes, VideoCore::MemoryType::Stream, "GbufMdiCullView");
        r.frame_ubo_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, sizeof(GpuGbufFrameUbo), VideoCore::MemoryType::Stream,
            "GbufMdiFrameUbo");
        r.indirect_cmd_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, indirect_bytes, VideoCore::MemoryType::DeviceLocal, "GbufMdiIndirectCmds");
        r.visible_inst_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, visible_bytes, VideoCore::MemoryType::DeviceLocal, "GbufMdiVisibleInsts");
        r.sort_pairs_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, sort_pairs_bytes, VideoCore::MemoryType::DeviceLocal, "GbufMdiSortPairs");
        r.draw_count_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, count_bytes, VideoCore::MemoryType::DeviceLocal, "GbufMdiDrawCounts");
        r.phase2_candidates_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, p2_cand_bytes, VideoCore::MemoryType::DeviceLocal, "GbufMdiPhase2Cands");
        r.last_used_tick = 0u;
        r.has_pending_readback = false;
        r.last_hiz_active = false;
    }
    gbuf_draw_count_readback_buf_ = std::make_unique<VideoCore::Buffer>(
        instance, 0, count_bytes * kGbufMdiCullRingSlots, VideoCore::MemoryType::HostCached,
        "GbufMdiDrawCountReadback");

    gbuf_resources_initialized_ = true;
    return true;
}

// ============================================================================
// CPU 3 Registration, Retirement, Mega-IB Copy & SSBO Upload
// ============================================================================

u32 StaticMeshRegistry::InternDrawGroup(const u32 (&words)[8], bool& out_dirty) {
    u32 dirty_slot = UINT32_MAX;
    const u32 slot = draw_groups_.Acquire(words, dirty_slot);
    if (dirty_slot != UINT32_MAX) {
        dirty_dg_pages_.MarkElement(dirty_slot);
        out_dirty = true;
    }
    return slot;
}

void StaticMeshRegistry::TombstoneEntityOnCpu3(u32 entity_slot, u32 expected_gen, u64 retire_tick,
                                               bool recycle_slot, BindlessRegistry* bindless) {
    if (entity_slot >= entity_to_instances_.size()) {
        return;
    }
    const u32 owned_gen = entity_gen_cpu3_[entity_slot];
    const u32 target_gen = (expected_gen != 0u) ? expected_gen : owned_gen;
    if (expected_gen != 0u && owned_gen != 0u && owned_gen != expected_gen) {
        // Stale release for an older generation; do not clobber newer instances in this slot.
        if (recycle_slot) {
            entity_slot_quarantine_.DeferFree({entity_slot, expected_gen}, retire_tick);
        }
        return;
    }

    auto& b = Bridge();
    if (b.initialized.load(std::memory_order_acquire) && target_gen != 0u) {
        u32 exp_ready = target_gen;
        b.entity_ready_gen[entity_slot].compare_exchange_strong(exp_ready, 0u,
                                                                std::memory_order_acq_rel);
        u32 cur_live = b.entity_live_state[entity_slot].load(std::memory_order_acquire);
        while ((cur_live >> 8u) == target_gen) {
            if (b.entity_live_state[entity_slot].compare_exchange_weak(cur_live, 0u,
                                                                       std::memory_order_acq_rel)) {
                break;
            }
        }
    }

    auto& inst_list = entity_to_instances_[entity_slot];
    for (const u32 inst_id : inst_list) {
        if (inst_id >= instance_meta_.size() || !instance_meta_[inst_id].alive) {
            continue;
        }
        const u32 mid = instance_meta_[inst_id].mesh_id;
        instance_meta_[inst_id].alive = false;
        instance_meta_[inst_id].mesh_id = kInvalidMeshId;
        cpu_instances_[inst_id].flags = 0u;
        cpu_instances_[inst_id].mesh_id = kInvalidMeshId;
        dirty_inst_pages_.MarkElement(inst_id);
        inst_slot_pool_.DeferFree(inst_id, retire_tick);
        if (live_instances_ > 0u) {
            --live_instances_;
        }
        ++stat_retired_instances_;

        if (mid < mesh_meta_.size() && mesh_meta_[mid].alive) {
            auto& mm = mesh_meta_[mid];
            if (mm.ref_count > 0u) {
                --mm.ref_count;
            }
            if (mm.ref_count == 0u) {
                mm.alive = false;
                mesh_dedup_.erase(mm.key);
                cpu_meshes_hot_[mid].flags = 0u;
                cpu_meshes_hot_[mid].index_count = 0u;
                cpu_meshes_hot_[mid].chunk_gen = ++chunk_gen_counter_;
                dirty_mesh_pages_.MarkElement(mid);
                if (mm.key.bucket_id < 4u &&
                    bucket_mesh_counts_[mm.key.bucket_id] > 0u) {
                    --bucket_mesh_counts_[mm.key.bucket_id];
                }
                if (mm.is_u32) {
                    u32_arena_.DeferFree(mm.mega_ib_first_idx, mm.mega_ib_count, retire_tick);
                    if (u32_mesh_count_ > 0u) {
                        --u32_mesh_count_;
                    }
                } else {
                    u16_arena_.DeferFree(mm.mega_ib_first_idx, mm.mega_ib_count, retire_tick);
                }
                if (bindless && bindless->IsAvailable() &&
                    mm.material_id != kBindlessDefaultMaterialSlot) {
                    bindless->ReleaseMaterial(mm.material_id, retire_tick);
                    mm.material_id = kBindlessDefaultMaterialSlot;
                }
                cpu_meshes_cold_[mid].material_id = kBindlessDefaultMaterialSlot;
                mesh_slot_pool_.DeferFree(mid, retire_tick);
                if (live_meshes_ > 0u) {
                    --live_meshes_;
                }
                ++stat_retired_meshes_;
            }
        }
    }
    inst_list.clear();
    if (entity_slot < entity_draw_group_.size() && entity_draw_group_[entity_slot] != 0u) {
        draw_groups_.Release(entity_draw_group_[entity_slot], retire_tick);
        entity_draw_group_[entity_slot] = 0u;
    }
    if (entity_slot < entity_mat_ids_.size() && !entity_mat_ids_[entity_slot].empty()) {
        for (const u32 mat_id : entity_mat_ids_[entity_slot]) {
            if (auto mit = mat_id_to_eslots_.find(mat_id); mit != mat_id_to_eslots_.end()) {
                auto& vec = mit->second;
                for (size_t k = 0; k < vec.size();) {
                    if (vec[k] == entity_slot) {
                        vec[k] = vec.back();
                        vec.pop_back();
                    } else {
                        ++k;
                    }
                }
                if (vec.empty()) {
                    mat_id_to_eslots_.erase(mit);
                }
            }
        }
        entity_mat_ids_[entity_slot].clear();
    }
    entity_gen_cpu3_[entity_slot] = 0u;
    map_fp_index_.Erase(entity_slot);
    if (entity_slot < cpu_entity_lod_.size()) {
        cpu_entity_lod_[entity_slot] = GpuStaticEntityLodDesc{};
        cpu_entity_lod_[entity_slot].lod_bitmask_flags = 0u;
        dirty_entity_lod_pages_.MarkElement(entity_slot);
    }
    if (gbuf_resources_initialized_ && entity_slot < cpu_entity_gbuf_cold_.size()) {
        cpu_entity_gbuf_cold_[entity_slot] = GpuStaticEntityGbufCold{};
        dirty_entity_gbuf_pages_.MarkElement(entity_slot);
        entity_dol_tracker_.ClearEntity(entity_slot, [bindless](const BindlessTexLookupKey& k) {
            if (bindless && bindless->IsAvailable()) {
                bindless->UnsubscribeExternalTexKey(k.guest_addr, k.is_srgb);
            }
        });
    }
    if (recycle_slot && target_gen != 0u) {
        entity_slot_quarantine_.DeferFree({entity_slot, target_gen}, retire_tick);
    }
}

void StaticMeshRegistry::UpdateEntityNoRealDolFlag(u32 eslot, BindlessRegistry* bindless) {
    if (!gbuf_resources_initialized_ || !bindless || !bindless->IsAvailable() ||
        eslot >= cpu_entity_gbuf_cold_.size() || eslot >= entity_to_instances_.size()) {
        return;
    }
    const auto& insts = entity_to_instances_[eslot];
    if (insts.empty()) {
        return;
    }
    const auto& ec = cpu_entity_gbuf_cold_[eslot];
    auto classify_slot = [bindless](u16 slot, u32& out_w, u32& out_h) noexcept -> int {
        out_w = 0u;
        out_h = 0u;
        // -1 = unresolved/pending, 0 = 1x1 placeholder/default white, 1 = real baked >1x1 DOL
        if (slot == 0xFFFFu) {
            return -1;
        }
        if (slot <= 2u) {
            return 0;
        }
        const BindlessTexSlotMeta m = bindless->InspectTextureSlot(slot);
        if (m.live == 0u || m.is_gpu_rt != 0u) {
            return -1;
        }
        out_w = m.width;
        out_h = m.height;
        return (m.width > 1u && m.height > 1u) ? 1 : 0;
    };
    u32 w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
    const int s1 = classify_slot(ec.dol1_slot, w1, h1);
    const int s2 = classify_slot(ec.dol2_slot, w2, h2);
    int desired = -1; // -1 = preserve existing CPU 1 flag while pending
    u32 dol_rank = 0u;
    if (s1 == 0 || s2 == 0) {
        desired = 1; // Explicit 1x1 placeholder / default white DOL -> set kInstFlagNoRealDol
        dol_rank = 0u;
    } else if (s1 == 1 && s2 == 1) {
        desired = 0; // Both DOL1 & DOL2 confirmed real >1x1 lightmaps -> clear kInstFlagNoRealDol
        dol_rank = ComputeGbufDolAreaRank(w1, h1);
    }
    if (desired < 0) {
        return;
    }
    const u32 rank_bits = (dol_rank << kInstFlagDolRankShift) & kInstFlagDolRankMask;
    for (const u32 cid : insts) {
        if (cid >= cpu_instances_.size()) {
            continue;
        }
        const u32 old_flags = cpu_instances_[cid].flags;
        const u32 cleared = old_flags & ~(kInstFlagNoRealDol | kInstFlagDolRankMask);
        const u32 new_flags =
            ((desired != 0) ? (cleared | kInstFlagNoRealDol) : cleared) | rank_bits;
        if (new_flags != old_flags) {
            cpu_instances_[cid].flags = new_flags;
            dirty_inst_pages_.MarkElement(cid);
        }
    }
}

void StaticMeshRegistry::SyncEntityDolSlots(BindlessRegistry* bindless, bool flush_dirty_ssbo) {
    if (!gbuf_resources_initialized_ || !bindless || !bindless->IsAvailable()) {
        return;
    }
    auto& b = Bridge();
    auto mark_entity_retired_safe = [&](u32 eslot) noexcept {
        if (eslot >= kMaxStaticMeshEntities) {
            return;
        }
        const u32 egen = (eslot < entity_gen_cpu3_.size()) ? entity_gen_cpu3_[eslot] : 0u;
        if (egen != 0u) {
            b.entity_tex_retired_bits.Mark(eslot, egen);
        }
    };
    u32 dummy_dirty_min = UINT32_MAX;
    u32 dummy_dirty_max = 0u;
    scratch_dirty_eslots_.clear();

    if (b.force_resync_all_entities.exchange(false, std::memory_order_acq_rel)) {
        const u32 hw = std::min<u32>(b.entity_slot_high_water.load(std::memory_order_acquire),
                                     static_cast<u32>(entity_gen_cpu3_.size()));
        for (u32 eslot = 0u; eslot < hw; ++eslot) {
            mark_entity_retired_safe(eslot);
        }
    }
    if (bindless->HasRetiredMatIds()) {
        bindless->DrainRetiredMatIds(scratch_retired_mat_ids_);
        if (!scratch_retired_mat_ids_.empty()) {
            std::sort(scratch_retired_mat_ids_.begin(), scratch_retired_mat_ids_.end());
            scratch_retired_mat_ids_.erase(
                std::unique(scratch_retired_mat_ids_.begin(), scratch_retired_mat_ids_.end()),
                scratch_retired_mat_ids_.end());
            for (const u32 mid : scratch_retired_mat_ids_) {
                if (mid == kBindlessDefaultMaterialSlot) {
                    continue;
                }
                if (auto mit = mat_id_to_eslots_.find(mid); mit != mat_id_to_eslots_.end()) {
                    for (const u32 eslot : mit->second) {
                        mark_entity_retired_safe(eslot);
                    }
                }
            }
        }
    }
    if (bindless->HasRetiredExtTexKeys()) {
        bindless->DrainRetiredExtTexKeys(scratch_retired_ext_keys_);
        if (!scratch_retired_ext_keys_.empty()) {
            scratch_retired_dol_eslots_.clear();
            for (const auto& key : scratch_retired_ext_keys_) {
                (void)entity_dol_tracker_.ResetRetiredKeySubscribers(
                    key, cpu_entity_gbuf_cold_, dummy_dirty_min, dummy_dirty_max,
                    scratch_retired_dol_eslots_, &scratch_dirty_eslots_);
            }
            for (const u32 eslot : scratch_retired_dol_eslots_) {
                mark_entity_retired_safe(eslot);
            }
        }
    }

    // Batch-inspect DOL slot metadata under a single BindlessRegistry mutex lock + cache across
    // pending checks (shared DOL1/DOL2 atlases never hit per-slot mutex contention).
    std::unordered_map<u32, bool> dol_valid_cache;
    auto is_dol_slot_valid = [bindless, &dol_valid_cache](u32 slot) -> bool {
        if (auto it = dol_valid_cache.find(slot); it != dol_valid_cache.end()) {
            return it->second;
        }
        const BindlessTexSlotMeta m = bindless->InspectTextureSlot(slot);
        const bool ok = m.live != 0u && m.is_gpu_rt == 0u &&
                        IsValidDolTextureFormat(m.vk_format, m.width, m.height);
        dol_valid_cache.emplace(slot, ok);
        return ok;
    };

    if (bindless->HasPendingTexSlotEvents()) {
        bindless->DrainTexSlotEvents(scratch_dol_events_);
        if (!scratch_dol_events_.empty()) {
            std::vector<u16> batch_slots;
            batch_slots.reserve(scratch_dol_events_.size());
            for (const auto& ev : scratch_dol_events_) {
                if (ev.active_slot != kInvalidBindlessSlot && ev.active_slot <= 0xFFFFu) {
                    batch_slots.push_back(static_cast<u16>(ev.active_slot));
                }
            }
            if (!batch_slots.empty()) {
                std::sort(batch_slots.begin(), batch_slots.end());
                batch_slots.erase(std::unique(batch_slots.begin(), batch_slots.end()),
                                  batch_slots.end());
                std::vector<BindlessTexSlotMeta> batch_metas(batch_slots.size());
                bindless->InspectTextureSlotsBatch(batch_slots.data(), batch_metas.data(),
                                                   batch_slots.size());
                dol_valid_cache.reserve(batch_slots.size());
                for (size_t i = 0; i < batch_slots.size(); ++i) {
                    const auto& m = batch_metas[i];
                    const bool ok = m.live != 0u && m.is_gpu_rt == 0u &&
                                    IsValidDolTextureFormat(m.vk_format, m.width, m.height);
                    dol_valid_cache.emplace(static_cast<u32>(batch_slots[i]), ok);
                }
            }
        }
        auto enqueue = [bindless](VAddr va, bool is_srgb) noexcept {
            bindless->EnsureTextureKeyEnqueued(va, is_srgb);
        };
        for (const auto& ev : scratch_dol_events_) {
            (void)entity_dol_tracker_.ApplyTexSlotChangeChecked(
                ev.key, ev.active_slot, cpu_entity_gbuf_cold_, dummy_dirty_min, dummy_dirty_max,
                enqueue, is_dol_slot_valid, mark_entity_retired_safe, &scratch_dirty_eslots_);
        }
    }
    if (entity_dol_tracker_.PendingEntityCount() > 0u) {
        auto lookup = [bindless](VAddr va, bool is_srgb) noexcept {
            return bindless->LookupTextureSlot(va, is_srgb);
        };
        (void)entity_dol_tracker_.ResolvePendingChecked(
            cpu_entity_gbuf_cold_, dummy_dirty_min, dummy_dirty_max, lookup, is_dol_slot_valid,
            mark_entity_retired_safe, &scratch_dirty_eslots_);
    }
    for (const u32 eslot : scratch_dirty_eslots_) {
        dirty_entity_gbuf_pages_.MarkElement(eslot);
        UpdateEntityNoRealDolFlag(eslot, bindless);
    }
    if (flush_dirty_ssbo && resources_initialized_ &&
        (dirty_entity_gbuf_pages_.HasAny() || dirty_inst_pages_.HasAny())) {
        (void)UploadDirtySsboRanges(scheduler.CurrentTick());
    }
}

void StaticMeshRegistry::ProcessRetirements(const std::vector<PendingRetireItem>& retires,
                                            BindlessRegistry* bindless) {
    if (retires.empty() || live_meshes_ == 0u || mesh_high_water_ == 0u) {
        return;
    }
    // Single-pass O(R*M + I): mark retired meshes once, then scan instances once.
    std::vector<u64> dead_mesh_tick(mesh_high_water_, 0u);
    bool any_dead_mesh = false;
    for (u32 mid = 0; mid < mesh_high_water_; ++mid) {
        const auto& mm = mesh_meta_[mid];
        if (!mm.alive) {
            continue;
        }
        u64 max_tick = 0u;
        for (const auto& r : retires) {
            if (RangesOverlap(mm.vb_base_va, mm.vb_alloc_size, r.addr, r.size) ||
                (mm.vb2_base_va != 0u && mm.vb2_alloc_size != 0u &&
                 RangesOverlap(mm.vb2_base_va, mm.vb2_alloc_size, r.addr, r.size)) ||
                RangesOverlap(mm.ib_base_va, mm.ib_alloc_size, r.addr, r.size)) {
                max_tick = std::max(max_tick, r.retire_tick);
            }
        }
        if (max_tick != 0u) {
            dead_mesh_tick[mid] = max_tick;
            any_dead_mesh = true;
        }
    }
    if (!any_dead_mesh) {
        return;
    }

    std::vector<std::pair<u32, u64>> dead_entities;
    for (u32 iid = 0; iid < instance_high_water_; ++iid) {
        const auto& im = instance_meta_[iid];
        if (im.alive && im.mesh_id < mesh_high_water_) {
            const u64 rt = dead_mesh_tick[im.mesh_id];
            if (rt != 0u) {
                dead_entities.emplace_back(im.entity_slot, rt);
            }
        }
    }
    if (dead_entities.empty()) {
        return;
    }
    std::sort(dead_entities.begin(), dead_entities.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    size_t i = 0;
    while (i < dead_entities.size()) {
        const u32 eslot = dead_entities[i].first;
        u64 max_tick = dead_entities[i].second;
        ++i;
        while (i < dead_entities.size() && dead_entities[i].first == eslot) {
            max_tick = std::max(max_tick, dead_entities[i].second);
            ++i;
        }
        // Tombstone & recycle slot immediately (with gen-guard so any later CPU 1 release
        // for the same (eslot, egen) cannot double-free or clobber a recycled occupant), and
        // notify CPU 1 (`g_mdi_table` / `g_rt_gbuf_skip_table`) generation-safely so unloaded
        // streaming chunks never leave stale CPU 1 records behind.
        const u32 owned_gen = (eslot < entity_gen_cpu3_.size()) ? entity_gen_cpu3_[eslot] : 0u;
        TombstoneEntityOnCpu3(eslot, owned_gen, max_tick, /*recycle_slot=*/true, bindless);
        if (owned_gen != 0u) {
            Bridge().entity_tex_retired_bits.Mark(eslot, owned_gen);
        }
    }
}

bool StaticMeshRegistry::UploadDirtySsboRanges(u64 submit_tick) {
    const bool has_mesh = dirty_mesh_pages_.HasAny();
    const bool has_inst = dirty_inst_pages_.HasAny();
    const bool has_dg = dirty_dg_pages_.HasAny();
    const bool has_egbuf =
        gbuf_resources_initialized_ && entity_gbuf_cold_ssbo_ && dirty_entity_gbuf_pages_.HasAny();
    const bool has_elod = entity_lod_ssbo_ && dirty_entity_lod_pages_.HasAny();
    if (!has_mesh && !has_inst && !has_dg && !has_egbuf && !has_elod) {
        return true;
    }

    // Acquire a free per-frame-in-flight staging slot (never overwrite a buffer still read by GPU).
    u32 chosen = UINT32_MAX;
    for (u32 step = 0; step < kShadowMdiFramesInFlight; ++step) {
        const u32 cand = (upload_staging_cursor_ + step) % kShadowMdiFramesInFlight;
        auto& s = upload_staging_ring_[cand];
        if (s.buf && !s.buf->mapped_data.empty() &&
            (s.last_used_tick == 0u || scheduler.IsFree(s.last_used_tick))) {
            chosen = cand;
            break;
        }
    }
    if (chosen == UINT32_MAX) {
        return false; // All staging slots in-flight; defer remaining dirty slices to next tick.
    }

    auto& slot = upload_staging_ring_[chosen];
    u8* const stage_ptr = slot.buf->mapped_data.data();
    const u64 stage_cap = slot.buf->SizeBytes();
    const vk::Buffer stage_handle = slot.buf->Handle();
    u64 stage_off = 0u;

    struct SsboCopyCmd {
        vk::Buffer dst{};
        vk::BufferCopy region{};
    };
    std::vector<SsboCopyCmd> copies;
    copies.reserve(16u);

    auto append_copy = [&](VideoCore::Buffer& dst, u64 dst_offset, const void* src, u64 bytes) {
        const u64 aligned_off = (stage_off + 15ULL) & ~15ULL;
        std::memcpy(stage_ptr + aligned_off, src, bytes);
        slot.buf->Flush(aligned_off, bytes);
        copies.push_back(SsboCopyCmd{dst.Handle(), vk::BufferCopy{aligned_off, dst_offset, bytes}});
        stage_off = aligned_off + bytes;
    };

    bool fully_flushed = true;

    // Upload Hot + Cold SoA dirty runs in lockstep so both stay coherent for every uploaded mesh_id.
    while (dirty_mesh_pages_.HasAny()) {
        const u64 aligned_hot = (stage_off + 15ULL) & ~15ULL;
        const u64 avail = (stage_cap > aligned_hot + 16ULL) ? (stage_cap - aligned_hot - 16ULL) : 0u;
        constexpr u64 kPairStride = sizeof(GpuStaticMeshHot) + sizeof(GpuStaticMeshCold);
        const u32 budget = static_cast<u32>(avail / kPairStride);
        u32 run_start = 0u;
        u32 run_count = 0u;
        if (!dirty_mesh_pages_.PopNextRun(budget, mesh_high_water_, run_start, run_count)) {
            if (dirty_mesh_pages_.HasAny()) {
                fully_flushed = false;
            }
            break;
        }
        append_copy(*mesh_hot_ssbo_, static_cast<u64>(run_start) * sizeof(GpuStaticMeshHot),
                    cpu_meshes_hot_.data() + run_start,
                    static_cast<u64>(run_count) * sizeof(GpuStaticMeshHot));
        append_copy(*mesh_cold_ssbo_, static_cast<u64>(run_start) * sizeof(GpuStaticMeshCold),
                    cpu_meshes_cold_.data() + run_start,
                    static_cast<u64>(run_count) * sizeof(GpuStaticMeshCold));
    }

    while (dirty_inst_pages_.HasAny()) {
        const u64 aligned = (stage_off + 15ULL) & ~15ULL;
        const u64 avail = (stage_cap > aligned) ? (stage_cap - aligned) : 0u;
        const u32 budget = static_cast<u32>(avail / sizeof(GpuStaticInstance));
        u32 run_start = 0u;
        u32 run_count = 0u;
        if (!dirty_inst_pages_.PopNextRun(budget, instance_high_water_, run_start, run_count)) {
            if (dirty_inst_pages_.HasAny()) {
                fully_flushed = false;
            }
            break;
        }
        append_copy(*instance_ssbo_, static_cast<u64>(run_start) * sizeof(GpuStaticInstance),
                    cpu_instances_.data() + run_start,
                    static_cast<u64>(run_count) * sizeof(GpuStaticInstance));
    }

    while (dirty_dg_pages_.HasAny()) {
        const u64 aligned = (stage_off + 15ULL) & ~15ULL;
        const u64 avail = (stage_cap > aligned) ? (stage_cap - aligned) : 0u;
        const u32 budget = static_cast<u32>(avail / sizeof(GpuDrawGroupEntry));
        u32 run_start = 0u;
        u32 run_count = 0u;
        if (!dirty_dg_pages_.PopNextRun(budget, draw_groups_.HighWater(), run_start, run_count)) {
            if (dirty_dg_pages_.HasAny()) {
                fully_flushed = false;
            }
            break;
        }
        append_copy(*draw_group_ssbo_, static_cast<u64>(run_start) * sizeof(GpuDrawGroupEntry),
                    draw_groups_.Data() + run_start,
                    static_cast<u64>(run_count) * sizeof(GpuDrawGroupEntry));
    }

    if (gbuf_resources_initialized_ && entity_gbuf_cold_ssbo_) {
        while (dirty_entity_gbuf_pages_.HasAny()) {
            const u64 aligned = (stage_off + 15ULL) & ~15ULL;
            const u64 avail = (stage_cap > aligned) ? (stage_cap - aligned) : 0u;
            const u32 budget = static_cast<u32>(avail / sizeof(GpuStaticEntityGbufCold));
            u32 run_start = 0u;
            u32 run_count = 0u;
            if (!dirty_entity_gbuf_pages_.PopNextRun(budget, kMaxStaticMeshEntities, run_start,
                                                     run_count)) {
                if (dirty_entity_gbuf_pages_.HasAny()) {
                    fully_flushed = false;
                }
                break;
            }
            append_copy(*entity_gbuf_cold_ssbo_,
                        static_cast<u64>(run_start) * sizeof(GpuStaticEntityGbufCold),
                        cpu_entity_gbuf_cold_.data() + run_start,
                        static_cast<u64>(run_count) * sizeof(GpuStaticEntityGbufCold));
        }
    }

    if (entity_lod_ssbo_) {
        while (dirty_entity_lod_pages_.HasAny()) {
            const u64 aligned = (stage_off + 15ULL) & ~15ULL;
            const u64 avail = (stage_cap > aligned) ? (stage_cap - aligned) : 0u;
            const u32 budget = static_cast<u32>(avail / sizeof(GpuStaticEntityLodDesc));
            u32 run_start = 0u;
            u32 run_count = 0u;
            if (!dirty_entity_lod_pages_.PopNextRun(budget, kMaxStaticMeshEntities, run_start,
                                                    run_count)) {
                if (dirty_entity_lod_pages_.HasAny()) {
                    fully_flushed = false;
                }
                break;
            }
            append_copy(*entity_lod_ssbo_,
                        static_cast<u64>(run_start) * sizeof(GpuStaticEntityLodDesc),
                        cpu_entity_lod_.data() + run_start,
                        static_cast<u64>(run_count) * sizeof(GpuStaticEntityLodDesc));
        }
    }

    if (!copies.empty()) {
        scheduler.EndRendering();
        scheduler.Record([stage_handle, copies = std::move(copies)](vk::CommandBuffer cmdbuf) {
            // P0-2: Explicit pre-copy WAR Sync2 barrier so prior shader/index reads from these
            // device-local SSBOs finish before `vkCmdCopyBuffer` writes into them.
            const vk::MemoryBarrier2 pre_war{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eVertexShader |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eIndexInput,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eIndexRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1u,
                .pMemoryBarriers = &pre_war,
            });
            for (const auto& c : copies) {
                cmdbuf.copyBuffer(stage_handle, c.dst, 1u, &c.region);
            }
            const vk::MemoryBarrier2 post_raw{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eVertexShader |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eIndexInput,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eIndexRead,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1u,
                .pMemoryBarriers = &post_raw,
            });
        });
        slot.last_used_tick = submit_tick;
        upload_staging_cursor_ = (chosen + 1u) % kShadowMdiFramesInFlight;
    }

    return fully_flushed;
}

void StaticMeshRegistry::ProcessPendingUploads(VideoCore::DirectBuffers::Manager& direct_buffers,
                                               BindlessRegistry* bindless) {
    if (!IsAvailable()) {
        return;
    }
    auto& b = Bridge();
    const bool bindless_on = (bindless != nullptr && bindless->IsAvailable());

    // Forward fallback, cutout, boneObj, & texture-extraction diag deltas into Tier 2 audit.
    if (bindless_on) {
        const u64 cur_fb = b.submeshes_fallback.load(std::memory_order_relaxed);
        const u64 cur_wind = b.submeshes_wind_or_skin.load(std::memory_order_relaxed);
        const u64 cur_alpha = b.submeshes_fb_alpha.load(std::memory_order_relaxed);
        const u64 cur_cutout = b.submeshes_fb_cutout.load(std::memory_order_relaxed);
        const u64 cur_bone_obj = b.submeshes_fb_bone_obj.load(std::memory_order_relaxed);
        const u64 d_fb = (cur_fb > last_synced_fb_subs_) ? (cur_fb - last_synced_fb_subs_) : 0u;
        const u64 d_wind = (cur_wind > last_synced_fb_wind_) ? (cur_wind - last_synced_fb_wind_) : 0u;
        const u64 d_alpha =
            (cur_alpha > last_synced_fb_alpha_) ? (cur_alpha - last_synced_fb_alpha_) : 0u;
        const u64 d_cutout =
            (cur_cutout > last_synced_fb_cutout_) ? (cur_cutout - last_synced_fb_cutout_) : 0u;
        const u64 d_bone_obj = (cur_bone_obj > last_synced_fb_bone_obj_)
                                   ? (cur_bone_obj - last_synced_fb_bone_obj_)
                                   : 0u;
        if (d_fb > 0u) {
            const u64 c = std::min(d_cutout, d_fb);
            for (u64 k = 0; k < c; ++k) {
                bindless->NoteGbufSubmeshAudit(GbufPsoBucket::AlphaCutout1L,
                                               GbufFallbackReason::None);
            }
            const u64 rem_fb = d_fb - c;
            const u64 w = std::min(d_wind, rem_fb);
            const u64 a = std::min(d_alpha, rem_fb - w);
            const u64 bo = std::min(d_bone_obj, rem_fb - w - a);
            const u64 o = rem_fb - w - a - bo;
            bindless->NoteGbufFallbackSubmeshes(static_cast<u32>(w), GbufFallbackReason::WindOrSkin);
            bindless->NoteGbufFallbackSubmeshes(static_cast<u32>(a),
                                                GbufFallbackReason::AlphaOrTranslucent);
            bindless->NoteGbufFallbackSubmeshes(static_cast<u32>(bo),
                                                GbufFallbackReason::BoneOrObj);
            bindless->NoteGbufFallbackSubmeshes(static_cast<u32>(o), GbufFallbackReason::Other);
            last_synced_fb_subs_ = cur_fb;
            last_synced_fb_wind_ = cur_wind;
            last_synced_fb_alpha_ = cur_alpha;
            last_synced_fb_cutout_ = cur_cutout;
            last_synced_fb_bone_obj_ = cur_bone_obj;
        }
        u64 d_diag[kTexExtractDiagCount]{};
        bool any_diag = false;
        for (size_t i = 0; i < kTexExtractDiagCount; ++i) {
            const u64 cur_d = b.tex_extract_diag[i].load(std::memory_order_relaxed);
            if (cur_d > last_synced_tex_diag_[i]) {
                d_diag[i] = cur_d - last_synced_tex_diag_[i];
                last_synced_tex_diag_[i] = cur_d;
                any_diag = true;
            }
        }
        if (any_diag) {
            bindless->NoteTexExtractDiag(d_diag);
        }
    }

    // 1. Drain VA retirements from DirectBuffers::RetireOverlapping (B6-1: 0 mutex when empty).
    std::vector<PendingRetireItem> retires;
    if (b.has_pending_retires.load(std::memory_order_acquire)) {
        std::scoped_lock lk{b.retire_mutex};
        if (!b.pending_retires.empty()) {
            retires.reserve(b.pending_retires.size());
            for (const auto& r : b.pending_retires) {
                retires.push_back({r.addr, r.size, r.tick});
            }
            b.pending_retires.clear();
        }
        b.has_pending_retires.store(false, std::memory_order_release);
    }

    // 2. Drain CPU 1 entity releases & new registrations (B6-1: 0 mutex when empty).
    std::vector<PendingEntityRelease> releases;
    std::vector<std::pair<StaticEntityRegHeader, std::vector<StaticSubmeshRegDesc>>> incoming;
    if (b.has_pending_regs_or_releases.load(std::memory_order_acquire)) {
        std::scoped_lock lk{b.reg_mutex};
        releases.swap(b.pending_entity_releases);
        incoming.swap(b.pending_regs);
        b.has_pending_regs_or_releases.store(false, std::memory_order_release);
    }
    if (!releases.empty()) {
        deferred_entity_releases_.insert(deferred_entity_releases_.end(), releases.begin(),
                                         releases.end());
    }
    const u64 cur_flip = FrameCapture::Flips();
    if (cur_flip > last_gbuf_exec_flip_) {
        maint_ticks_since_gbuf_exec_ =
            static_cast<u32>(std::min<u64>(cur_flip - last_gbuf_exec_flip_, 0xFFFFu));
    }

    const bool has_dirty_ssbo = dirty_mesh_pages_.HasAny() || dirty_inst_pages_.HasAny() ||
                                dirty_dg_pages_.HasAny() ||
                                (entity_lod_ssbo_ && dirty_entity_lod_pages_.HasAny()) ||
                                (gbuf_resources_initialized_ && dirty_entity_gbuf_pages_.HasAny());
    if (!resources_initialized_) {
        if (incoming.empty() && deferred_regs_.empty() && retires.empty() &&
            deferred_entity_releases_.empty()) {
            if (b.entities_fallback.load(std::memory_order_relaxed) > 0u) {
                MaybeLogPeriodicAudit();
            }
            return;
        }
        scheduler.EndRendering();
        if (!EnsureGpuResources()) {
            return;
        }
    }

    const u64 cur_tick = scheduler.CurrentTick();

    // 3. Process VA retirements & frame-gated CPU 1 entity releases BEFORE reclaiming or adding new
    //    entries. Releases triggered on CPU 1 frame F+1 wait until CPU 3 finishes frame F so
    //    `inst.flags` is never cleared mid-flight for entities already skipped in Legacy on frame F.
    if (!retires.empty()) {
        ProcessRetirements(retires, bindless);
    }
    if (!deferred_entity_releases_.empty()) {
        const bool gbuf_avail = IsGbufAvailable();
        size_t keep = 0u;
        for (size_t i = 0u; i < deferred_entity_releases_.size(); ++i) {
            const PendingEntityRelease r = deferred_entity_releases_[i];
            if (ShouldDrainDeferredEntityRelease(last_executed_gbuf_frame_id_,
                                                 r.release_after_gbuf_frame_id, gbuf_avail,
                                                 maint_ticks_since_gbuf_exec_)) {
                TombstoneEntityOnCpu3(r.entity_slot, r.expected_gen, cur_tick,
                                      /*recycle_slot=*/true, bindless);
            } else {
                deferred_entity_releases_[keep++] = r;
            }
        }
        deferred_entity_releases_.resize(keep);
    }

    // 4. Strictly gpu_timeline-gated reclamation of Mega-IB slices & quarantined SSBO/entity slots.
    auto is_tick_free = [this](u64 tick) noexcept { return scheduler.IsFree(tick); };
    u16_arena_.Reclaim(is_tick_free);
    u32_arena_.Reclaim(is_tick_free);
    mesh_slot_pool_.ReclaimCompleted(is_tick_free);
    inst_slot_pool_.ReclaimCompleted(is_tick_free);
    draw_groups_.ReclaimCompleted(is_tick_free);
    entity_slot_quarantine_.ReclaimCompletedEach(
        is_tick_free, [&b](const std::pair<u32, u32>& p) { b.TryRecycleSlot(p.first, p.second); });

    // 5. Move incoming registrations into work queue & sync reactive per-entity DOL1/DOL2 slots.
    for (auto& [hdr, subs] : incoming) {
        deferred_regs_.push_back(PendingRegItem{hdr, std::move(subs), 0u});
    }
    if (bindless_on &&
        (bindless->HasPendingTexSlotEvents() || bindless->HasRetiredMatIds() ||
         bindless->HasRetiredExtTexKeys() ||
         b.force_resync_all_entities.load(std::memory_order_relaxed))) {
        SyncEntityDolSlots(bindless, /*flush_dirty_ssbo=*/false);
    }

    if (deferred_regs_.empty() && pending_ready_entities_.empty() && !has_dirty_ssbo &&
        !dirty_mesh_pages_.HasAny() && !dirty_inst_pages_.HasAny() && !dirty_dg_pages_.HasAny() &&
        (!entity_lod_ssbo_ || !dirty_entity_lod_pages_.HasAny()) &&
        (!gbuf_resources_initialized_ || !dirty_entity_gbuf_pages_.HasAny())) {
        if ((b.maint_audit_poll.fetch_add(1u, std::memory_order_relaxed) & 63u) == 0u) {
            MaybeLogPeriodicAudit();
        }
        return;
    }

    if (!deferred_regs_.empty()) {
        // Ensure any `stream_override_buf` writebacks from earlier RenderPasses settle into their
        // permanent `DEVICE_LOCAL` VkBuffers before we resolve & copy indices!
        if (direct_buffers.HasPendingWritebacks()) {
            direct_buffers.FlushPendingWritebacks();
        }

        struct IbCopyCmd {
            vk::Buffer src{};
            vk::Buffer dst{};
            vk::BufferCopy region{};
        };
        std::vector<IbCopyCmd> ib_copies;
        std::deque<PendingRegItem> still_deferred;

        // Cap work per tick so large map loads never create a single-frame upload spike.
        constexpr u32 kMaxRegsPerTick = 256u;
        u32 processed = 0u;
        while (!deferred_regs_.empty() && processed < kMaxRegsPerTick) {
            PendingRegItem item = std::move(deferred_regs_.front());
            deferred_regs_.pop_front();
            ++processed;

            const u32 eslot = item.hdr.entity_slot;
            const u32 egen = item.hdr.entity_gen;
            if (eslot >= kMaxStaticMeshEntities || egen == 0u) {
                continue;
            }
            // Same-frame Register + Release race guard: drop immediately if CPU 1 released or
            // retired this (eslot, egen) before CPU 3 committed it.
            if (b.slot_active_gen[eslot].load(std::memory_order_acquire) != egen ||
                (b.entity_live_state[eslot].load(std::memory_order_acquire) >> 8u) != egen) {
                continue;
            }

            // Pre-check that every submesh resolves cleanly to permanent DEVICE_LOCAL buffers.
            struct ResolvedPair {
                VideoCore::DirectBuffers::StaticDeviceBufInfo vb{};
                VideoCore::DirectBuffers::StaticDeviceBufInfo vb2{};
                VideoCore::DirectBuffers::StaticDeviceBufInfo ib{};
                u64 ib_copy_byte_off{0};
                u64 ib_copy_bytes{0};
            };
            std::vector<ResolvedPair> resolved(item.submeshes.size());
            bool any_pending = false;
            bool any_unavailable = false;

            for (size_t i = 0; i < item.submeshes.size(); ++i) {
                const auto& sm = item.submeshes[i];
                const u64 idx_elem = sm.is_u32_index ? 4ULL : 2ULL;
                const u64 ib_byte_off = static_cast<u64>(sm.ib_first_idx) * idx_elem;
                const u64 ib_bytes = static_cast<u64>(sm.index_count) * idx_elem;
                const u64 vb_bytes =
                    std::max<u64>(sm.vb_stride, static_cast<u64>(sm.max_vertex) * sm.vb_stride);

                const auto vb_res =
                    direct_buffers.TryResolveStaticDeviceBuffer(sm.vb_va, vb_bytes, resolved[i].vb);
                const auto ib_res = direct_buffers.TryResolveStaticDeviceBuffer(
                    sm.ib_va + ib_byte_off, ib_bytes, resolved[i].ib);

                if (vb_res == VideoCore::DirectBuffers::StaticDeviceBufResult::PendingWriteback ||
                    ib_res == VideoCore::DirectBuffers::StaticDeviceBufResult::PendingWriteback) {
                    any_pending = true;
                    break;
                }
                if (vb_res != VideoCore::DirectBuffers::StaticDeviceBufResult::Resolved ||
                    ib_res != VideoCore::DirectBuffers::StaticDeviceBufResult::Resolved) {
                    any_unavailable = true;
                    break;
                }
                resolved[i].ib_copy_byte_off = resolved[i].ib.offset;
                resolved[i].ib_copy_bytes = ib_bytes;

                if (sm.vb2_va != 0u && sm.vb2_stride != 0u) {
                    const u64 vb2_bytes = std::max<u64>(
                        sm.vb2_stride, static_cast<u64>(sm.max_vertex) * sm.vb2_stride);
                    (void)direct_buffers.TryResolveStaticDeviceBuffer(sm.vb2_va, vb2_bytes,
                                                                      resolved[i].vb2);
                }
            }

            if (any_pending) {
                ++stat_pending_writeback_defers_;
                if (++item.defer_count <= 32u) {
                    still_deferred.push_back(std::move(item));
                }
                continue;
            }
            if (any_unavailable) {
                ++stat_unavailable_buf_drops_;
                // Keep entity on legacy path (ready_gen remains 0).
                continue;
            }

            // Clear any prior instances owned by this entity slot before replacing.
            if (!entity_to_instances_[eslot].empty()) {
                TombstoneEntityOnCpu3(eslot, 0u, cur_tick, /*recycle_slot=*/false, bindless);
            }

            bool dg_dirty = false;
            const u32 dg_slot = InternDrawGroup(item.hdr.draw_group, dg_dirty);
            (void)dg_dirty;
            if (eslot < entity_draw_group_.size()) {
                entity_draw_group_[eslot] = dg_slot;
            }

            bool entity_ok = true;
            std::vector<u32> created_instances;
            created_instances.reserve(item.submeshes.size());

            for (size_t i = 0; i < item.submeshes.size(); ++i) {
                const auto& sm = item.submeshes[i];
                const auto& rp = resolved[i];
                const bool is_u32 = (sm.is_u32_index != 0u);
                const bool is_cull_none = (sm.cull_mode == 0u);
                const u8 bucket_id = ComputeShadowMdiBucket(is_u32, is_cull_none);

                // Reserve instance slot first so an OOM break never leaves a dangling mesh refcount.
                u32 inst_id = kInvalidMeshId;
                if (!inst_slot_pool_.TryPop(inst_id)) {
                    if (instance_high_water_ < kMaxStaticInstances) {
                        inst_id = instance_high_water_++;
                    } else {
                        entity_ok = false;
                        break;
                    }
                }

                const u8 gbuf_tag = static_cast<u8>(
                    (sm.pso_bucket_id & 0x0Fu) | ((sm.is_shadow_caster ? 1u : 0u) << 4u) |
                    ((sm.is_alpha_test ? 1u : 0u) << 5u));
                MeshDedupKey dkey{
                    .vb_va = sm.vb_va,
                    .ib_va = sm.ib_va,
                    .ib_first_idx = sm.ib_first_idx,
                    .index_count = sm.index_count,
                    .vertex_offset = sm.vertex_offset,
                    .mat_key_hash = sm.mat_key_hash,
                    .vb_stride = sm.vb_stride,
                    .lod_level = sm.lod_level,
                    .bucket_id = bucket_id,
                    .gbuf_key_tag = gbuf_tag,
                };

                u32 mesh_id = kInvalidMeshId;
                if (auto dit = mesh_dedup_.find(dkey); dit != mesh_dedup_.end()) {
                    const u32 cand_mid = dit->second;
                    // P0-5 hard overflow contract: never accept a G-Buffer mesh with material_id==0.
                    if (!IsGbufSubmeshMaterialValid(bindless_on, sm.pso_bucket_id,
                                                    mesh_meta_[cand_mid].material_id)) {
                        inst_slot_pool_.DeferFree(inst_id, 0u);
                        entity_ok = false;
                        break;
                    }
                    mesh_id = cand_mid;
                    ++mesh_meta_[mesh_id].ref_count;
                    ++stat_meshes_dedup_hits_;
                } else {
                    u32 material_id = kBindlessDefaultMaterialSlot;
                    if (bindless_on) {
                        GpuMaterialEntry mat_entry = MakeDefaultGpuMaterialEntry();
                        u32 m_flags = static_cast<u32>(sm.pso_bucket_id);
                        if (sm.is_alpha_test != 0u ||
                            sm.pso_bucket_id == static_cast<u8>(GbufPsoBucket::AlphaCutout1L)) {
                            m_flags |= kGpuMatFlagAlphaTest;
                            mat_entry.alpha_cutoff =
                                (sm.mat_alpha_ref > 0.0f && std::isfinite(sm.mat_alpha_ref))
                                    ? sm.mat_alpha_ref
                                    : 0.5f;
                        } else {
                            mat_entry.alpha_cutoff = 0.0f;
                        }
                        if ((sm.mat_flags_extra & 1u) != 0u) m_flags |= kGpuMatFlagHasLightmap;
                        if ((sm.mat_flags_extra & 2u) != 0u) m_flags |= kGpuMatFlagHasEnvMap;
                        if ((sm.mat_flags_extra & 4u) != 0u) m_flags |= kGpuMatFlagTwoLayer;
                        if ((sm.mat_flags_extra & 8u) != 0u) m_flags |= kGpuMatFlagHasDetailBump;
                        if ((sm.mat_flags_extra & 16u) != 0u) m_flags |= kGpuMatFlagEmissive;
                        if (is_cull_none) m_flags |= kGpuMatFlagCullNone;
                        mat_entry.flags = m_flags;
                        mat_entry.flver_mat_flags = sm.flver_mat_flags;
                        mat_entry.mat_key_hash = sm.mat_key_hash;
                        std::memcpy(mat_entry.albedo_scale, sm.mat_cb_reg0, 16u);
                        std::memcpy(mat_entry.spec_rough_params, sm.mat_cb_reg1, 16u);
                        std::memcpy(mat_entry.uv_scale01, sm.mat_uv_scale01, 16u);
                        std::memcpy(mat_entry.uv_scale23, sm.mat_uv_scale23, 16u);
                        std::memcpy(mat_entry.extra_params, sm.mat_extra_params, 16u);
                        mat_entry.sampler_slots[0] =
                            static_cast<u16>((sm.tex_sampler_wrap_pack >> 0u) & 3u);
                        mat_entry.sampler_slots[1] =
                            static_cast<u16>((sm.tex_sampler_wrap_pack >> 2u) & 3u);
                        mat_entry.sampler_slots[2] =
                            static_cast<u16>((sm.tex_sampler_wrap_pack >> 4u) & 3u);
                        mat_entry.sampler_slots[3] =
                            static_cast<u16>((sm.tex_sampler_wrap_pack >> 6u) & 3u);
                        material_id = bindless->AcquireMaterial(
                            mat_entry, sm.tex_guest_addrs, sm.tex_srgb_mask, sm.tex_present_mask);
                        // P0-5 hard overflow contract: if Bindless material table overflowed and
                        // returned `material_id == 0` for a G-Buffer submesh, abort entity commit so
                        // `entity_ready_gen` is NEVER published (geometry remains safely in Legacy).
                        if (!IsGbufSubmeshMaterialValid(bindless_on, sm.pso_bucket_id,
                                                        material_id)) {
                            inst_slot_pool_.DeferFree(inst_id, 0u);
                            entity_ok = false;
                            break;
                        }
                    }

                    if (!mesh_slot_pool_.TryPop(mesh_id)) {
                        if (mesh_high_water_ < kMaxStaticMeshes) {
                            mesh_id = mesh_high_water_++;
                        } else {
                            if (bindless_on && material_id != kBindlessDefaultMaterialSlot) {
                                bindless->ReleaseMaterial(material_id, cur_tick);
                            }
                            inst_slot_pool_.DeferFree(inst_id, 0u);
                            entity_ok = false;
                            break;
                        }
                    }

                    // Allocate slice in StaticIndexMegaBuffer (4-index aligned for 8B/16B bursts).
                    auto alloc = is_u32 ? u32_arena_.Allocate(sm.index_count, 4u)
                                        : u16_arena_.Allocate(sm.index_count, 4u);
                    if (!alloc) {
                        ++stat_mega_ib_oom_;
                        if (bindless_on && material_id != kBindlessDefaultMaterialSlot) {
                            bindless->ReleaseMaterial(material_id, cur_tick);
                        }
                        mesh_slot_pool_.DeferFree(mesh_id, 0u);
                        inst_slot_pool_.DeferFree(inst_id, 0u);
                        entity_ok = false;
                        break;
                    }

                    // GPU->GPU index copy directly from DirectImmutableBuf (eTransferSrc).
                    const u64 elem_sz = is_u32 ? sizeof(u32) : sizeof(u16);
                    ib_copies.push_back(IbCopyCmd{
                        .src = rp.ib.handle,
                        .dst = is_u32 ? mega_ib_u32_->Handle() : mega_ib_u16_->Handle(),
                        .region = vk::BufferCopy{
                            rp.ib_copy_byte_off,
                            static_cast<u64>(alloc.first_index) * elem_sz,
                            rp.ib_copy_bytes,
                        },
                    });

                    const u32 cgen = ++chunk_gen_counter_;
                    u16 mflags = kMeshFlagAlive;
                    if (is_u32) mflags |= kMeshFlagIndexU32;
                    if (is_cull_none) mflags |= kMeshFlagCullNone;
                    if (sm.cull_mode == 1u) mflags |= kMeshFlagCullFront;
                    if (sm.is_alpha_test != 0u) mflags |= kMeshFlagAlphaTest;
                    if (sm.is_shadow_caster != 0u) mflags |= kMeshFlagShadowCaster;
                    if (sm.pso_bucket_id != 0u) mflags |= kMeshFlagGBufEligible;
                    mflags |= kMeshFlagRtBlasEligible;

                    GpuStaticMeshHot hot{};
                    hot.vb_bda = rp.vb.device_address;
                    hot.mega_ib_first_idx = alloc.first_index;
                    hot.index_count = sm.index_count;
                    hot.vertex_offset = sm.vertex_offset;
                    hot.vb_stride = sm.vb_stride;
                    hot.pos_offset = sm.pos_offset;
                    hot.flags = mflags;
                    hot.lod_level = sm.lod_level;
                    hot.bucket_id = bucket_id;
                    hot.chunk_gen = cgen;
                    ComputeBoundingSphere(sm.local_aabb_min, sm.local_aabb_max, hot.local_sphere);
                    hot.submesh_idx = sm.submesh_idx;
                    hot.model_uid = static_cast<u32>(item.hdr.model_res_ptr >> 4u);

                    GpuStaticMeshCold cold{};
                    cold.ib_bda = rp.ib.device_address;
                    cold.vb2_bda = rp.vb2.device_address;
                    cold.max_vertex = sm.max_vertex;
                    cold.vb2_stride = sm.vb2_stride;
                    cold.normal_offset = sm.normal_offset;
                    cold.tangent_offset = sm.tangent_offset;
                    cold.uv0_offset = sm.uv0_offset;
                    cold.uv1_offset = sm.uv1_offset;
                    cold.normal_fmt = sm.normal_fmt;
                    cold.uv_fmt = sm.uv_fmt;
                    cold.pso_bucket_id = static_cast<u32>(sm.pso_bucket_id);
                    cold.material_id = material_id;
                    cold.ib_first_idx_orig = sm.ib_first_idx;
                    cold.flver_mat_flags = sm.flver_mat_flags;
                    cold.chunk_gen = cgen;
                    cold.reserved = static_cast<u64>(sm.color_offset) |
                                    (static_cast<u64>(sm.tan1_offset) << 8u) |
                                    (static_cast<u64>(sm.mat_flags_extra) << 24u);

                    cpu_meshes_hot_[mesh_id] = hot;
                    cpu_meshes_cold_[mesh_id] = cold;
                    mesh_meta_[mesh_id] = MeshCpuMeta{
                        .key = dkey,
                        .vb_base_va = rp.vb.base_va,
                        .vb_alloc_size = rp.vb.alloc_size,
                        .vb2_base_va = rp.vb2.base_va,
                        .vb2_alloc_size = rp.vb2.alloc_size,
                        .ib_base_va = rp.ib.base_va,
                        .ib_alloc_size = rp.ib.alloc_size,
                        .mega_ib_first_idx = alloc.first_index,
                        .mega_ib_count = alloc.count,
                        .ref_count = 1u,
                        .chunk_gen = cgen,
                        .material_id = material_id,
                        .is_u32 = is_u32,
                        .alive = true,
                    };
                    mesh_dedup_.emplace(dkey, mesh_id);
                    dirty_mesh_pages_.MarkElement(mesh_id);
                    ++live_meshes_;
                    if (dkey.bucket_id < 4u) {
                        ++bucket_mesh_counts_[dkey.bucket_id];
                    }
                    if (is_u32) {
                        ++u32_mesh_count_;
                    }
                }

                GpuStaticInstance inst{};
                if (sm.has_custom_world != 0u) {
                    std::memcpy(inst.world_row0, sm.custom_world_row0, 16u);
                    std::memcpy(inst.world_row1, sm.custom_world_row1, 16u);
                    std::memcpy(inst.world_row2, sm.custom_world_row2, 16u);
                } else {
                    std::memcpy(inst.world_row0, item.hdr.world_row0, 16u);
                    std::memcpy(inst.world_row1, item.hdr.world_row1, 16u);
                    std::memcpy(inst.world_row2, item.hdr.world_row2, 16u);
                }
                if (!TransformLocalAabbToWorld(inst.world_row0, inst.world_row1, inst.world_row2,
                                               sm.local_aabb_min, sm.local_aabb_max, inst.aabb_min,
                                               inst.aabb_max)) {
                    std::memcpy(inst.aabb_min, item.hdr.world_aabb_min, 12u);
                    std::memcpy(inst.aabb_max, item.hdr.world_aabb_max, 12u);
                }
                ComputeBoundingSphere(inst.aabb_min, inst.aabb_max, inst.sphere_xyz_r);
                inst.mesh_id = mesh_id;
                inst.flags = item.hdr.entity_flags | kInstFlagActive;
                inst.draw_mask64 = item.hdr.draw_mask64;
                inst.draw_group_slot = dg_slot;
                inst.entity_slot = eslot;
                inst.chunk_gen = mesh_meta_[mesh_id].chunk_gen;
                inst.lod_level = sm.lod_level;
                inst.bucket_id = bucket_id;
                inst.entity_gen = egen;

                cpu_instances_[inst_id] = inst;
                instance_meta_[inst_id] = InstanceCpuMeta{
                    .entity_slot = eslot,
                    .entity_gen = egen,
                    .mesh_id = mesh_id,
                    .alive = true,
                };
                dirty_inst_pages_.MarkElement(inst_id);
                created_instances.push_back(inst_id);
                ++live_instances_;
            }

            if (entity_ok && !created_instances.empty()) {
                // CPU 3 duplicate `<Map` entity safety net: if an older zombie `<Map` entity still
                // occupies the exact same `(world_row0..2 + submesh_count + per-submesh geometry)`
                // fingerprint in another slot, evict it immediately before committing the fresh one.
                const bool is_static_map_entity =
                    ((item.hdr.entity_flags & kInstFlagMapPiece) != 0u) &&
                    ((item.hdr.entity_flags & kInstFlagRigidObj) == 0u);
                if (is_static_map_entity) {
                    MapEntityFingerprint fp{};
                    fp.submeshes.reserve(item.submeshes.size());
                    for (size_t si = 0; si < item.submeshes.size(); ++si) {
                        const auto& sm = item.submeshes[si];
                        const auto& rp = resolved[si];
                        const u64 cw_hash =
                            (sm.has_custom_world != 0u)
                                ? HashWorldRows3x4(sm.custom_world_row0, sm.custom_world_row1,
                                                   sm.custom_world_row2)
                                : 0u;
                        fp.submeshes.push_back(MapEntitySubmeshGeoKey{
                            .vb_base_va = rp.vb.base_va,
                            .ib_base_va = rp.ib.base_va,
                            .ib_first_idx = sm.ib_first_idx,
                            .index_count = sm.index_count,
                            .vertex_offset = sm.vertex_offset,
                            .lod_level = sm.lod_level,
                            .custom_world_hash = cw_hash,
                        });
                    }
                    fp.Finalize(item.hdr.world_row0, item.hdr.world_row1, item.hdr.world_row2);
                    u32 dup_eslot = kInvalidEntitySlot;
                    if (map_fp_index_.RegisterOrFindDuplicate(eslot, std::move(fp), dup_eslot) &&
                        dup_eslot != kInvalidEntitySlot && dup_eslot != eslot &&
                        dup_eslot < entity_gen_cpu3_.size()) {
                        const u32 dup_gen = entity_gen_cpu3_[dup_eslot];
                        // Step 4.1b: If `dup_eslot` is already queued in `deferred_entity_releases_`
                        // (normal `wantResync` handoff from CPU 1 frame F+1 while CPU 3 is still
                        // finishing frame F), do NOT tombstone it prematurely — let the deferred
                        // release finish right after `ExecuteFrame(F)` completes!
                        bool already_deferred = false;
                        for (const auto& dr : deferred_entity_releases_) {
                            if (dr.entity_slot == dup_eslot && dr.expected_gen == dup_gen) {
                                already_deferred = true;
                                break;
                            }
                        }
                        if (!already_deferred) {
                            TombstoneEntityOnCpu3(dup_eslot, dup_gen, cur_tick,
                                                  /*recycle_slot=*/true, bindless);
                            if (dup_gen != 0u) {
                                b.entity_tex_retired_bits.Mark(dup_eslot, dup_gen);
                            }
                            ++stat_dup_entities_evicted_;
                        }
                    }
                }
                entity_to_instances_[eslot] = std::move(created_instances);
                entity_gen_cpu3_[eslot] = egen;
                // Maintain O(k) inverse index `mat_id -> eslots` for `SyncEntityDolSlots`.
                if (bindless_on && eslot < entity_mat_ids_.size()) {
                    auto& emats = entity_mat_ids_[eslot];
                    emats.clear();
                    for (const u32 cid : entity_to_instances_[eslot]) {
                        const u32 mid = instance_meta_[cid].mesh_id;
                        if (mid < cpu_meshes_cold_.size()) {
                            const u32 mat_id = cpu_meshes_cold_[mid].material_id;
                            if (mat_id != kBindlessDefaultMaterialSlot) {
                                emats.push_back(mat_id);
                            }
                        }
                    }
                    if (!emats.empty()) {
                        std::sort(emats.begin(), emats.end());
                        emats.erase(std::unique(emats.begin(), emats.end()), emats.end());
                        for (const u32 mat_id : emats) {
                            mat_id_to_eslots_[mat_id].push_back(eslot);
                        }
                    }
                }
                pending_ready_entities_.emplace_back(eslot, egen);
                ++stat_entities_committed_;
                if (eslot < cpu_entity_lod_.size()) {
                    GpuStaticEntityLodDesc ld{};
                    std::memcpy(ld.lod_box_center, item.hdr.lod_box_center, 12u);
                    ld.lv01_border = item.hdr.lv01_border;
                    std::memcpy(ld.lod_box_half_ext, item.hdr.lod_box_half_ext, 12u);
                    ld.lv01_play = item.hdr.lv01_play;
                    ld.lv12_border = item.hdr.lv12_border;
                    ld.lv12_play = item.hdr.lv12_play;
                    ld.max_draw_dist_sq = item.hdr.max_draw_dist_sq;
                    ld.lod_bitmask_flags =
                        (item.hdr.lod_bitmask & 0x7u) | (item.hdr.lod_desc_flags & ~0x7u);
                    cpu_entity_lod_[eslot] = ld;
                    dirty_entity_lod_pages_.MarkElement(eslot);
                }
                if (gbuf_resources_initialized_ && eslot < cpu_entity_gbuf_cold_.size()) {
                    GpuStaticEntityGbufCold ec{};
                    std::memcpy(ec.lm_uv_scale_off, item.hdr.lm_uv_scale_off, 16u);
                    ec.lm_tint_amb[0] = item.hdr.lm_tint[0];
                    ec.lm_tint_amb[1] = item.hdr.lm_tint[1];
                    ec.lm_tint_amb[2] = item.hdr.lm_tint[2];
                    ec.lm_tint_amb[3] = item.hdr.amb_w;
                    ec.mat_id_u8 = item.hdr.mat_id_u8;
                    ec.inst_alpha = item.hdr.inst_alpha;
                    ec.flags = static_cast<u32>(item.hdr.entity_gbuf_flags) | kEntityGbufFlagValid;
                    if (bindless_on) {
                        entity_dol_tracker_.SetEntityDolsChecked(
                            eslot, item.hdr.entity_dol_addrs[0],
                            (item.hdr.entity_dol_srgb_mask & 1u) != 0u,
                            item.hdr.entity_dol_addrs[1],
                            (item.hdr.entity_dol_srgb_mask & 2u) != 0u, ec,
                            [bindless](VAddr va, bool is_srgb) noexcept {
                                return bindless->LookupTextureSlot(va, is_srgb);
                            },
                            [bindless](const BindlessTexLookupKey& k) noexcept {
                                bindless->SubscribeExternalTexKey(k.guest_addr, k.is_srgb);
                            },
                            [bindless](const BindlessTexLookupKey& k) noexcept {
                                bindless->UnsubscribeExternalTexKey(k.guest_addr, k.is_srgb);
                            },
                            [bindless](VAddr va, bool is_srgb) noexcept {
                                bindless->EnsureTextureKeyEnqueued(va, is_srgb);
                            },
                            [bindless](u32 slot) noexcept -> bool {
                                const BindlessTexSlotMeta m = bindless->InspectTextureSlot(slot);
                                return m.live != 0u && m.is_gpu_rt == 0u &&
                                       IsValidDolTextureFormat(m.vk_format, m.width, m.height);
                            },
                            [&b, egen](u32 bad_eslot) noexcept {
                                if (egen != 0u) {
                                    b.entity_tex_retired_bits.Mark(bad_eslot, egen);
                                }
                            });
                    } else {
                        entity_dol_tracker_.ClearEntity(eslot, [](const BindlessTexLookupKey&) {});
                    }
                    cpu_entity_gbuf_cold_[eslot] = ec;
                    dirty_entity_gbuf_pages_.MarkElement(eslot);
                    if (bindless_on) {
                        UpdateEntityNoRealDolFlag(eslot, bindless);
                    }
                }
                if (bindless_on) {
                    // Audit exactly 1 count per logical FLVER submesh (ignore duplicate LOD FaceSets)
                    // so G-Buffer coverage % is 100% honest apples-to-apples with fallback submeshes.
                    u32 last_audited_sub = UINT32_MAX;
                    for (const auto& sm : item.submeshes) {
                        if (sm.submesh_idx == last_audited_sub) {
                            continue;
                        }
                        last_audited_sub = sm.submesh_idx;
                        if (sm.is_alpha_test != 0u) {
                            // Rigid cutout submeshes are already audited via `cutout_gbuf_submeshes`.
                            continue;
                        }
                        const auto bucket =
                            (sm.pso_bucket_id < static_cast<u8>(GbufPsoBucket::Count))
                                ? static_cast<GbufPsoBucket>(sm.pso_bucket_id)
                                : GbufPsoBucket::Fallback;
                        const auto fb =
                            (sm.gbuf_fallback_reason < static_cast<u8>(GbufFallbackReason::Count))
                                ? static_cast<GbufFallbackReason>(sm.gbuf_fallback_reason)
                                : GbufFallbackReason::Other;
                        bindless->NoteGbufSubmeshAudit(bucket, fb);
                    }
                }
            } else {
                // Roll back partial entity cleanly so it stays 100% on legacy path.
                entity_to_instances_[eslot] = std::move(created_instances);
                entity_gen_cpu3_[eslot] = egen;
                TombstoneEntityOnCpu3(eslot, egen, cur_tick, /*recycle_slot=*/false, bindless);
            }
        }

        // Preserve any deferred items at the front for next tick.
        while (!still_deferred.empty()) {
            deferred_regs_.push_front(std::move(still_deferred.back()));
            still_deferred.pop_back();
        }

        if (!ib_copies.empty()) {
            scheduler.EndRendering();
            scheduler.Record([copies = std::move(ib_copies)](vk::CommandBuffer cmdbuf) {
                for (const auto& c : copies) {
                    cmdbuf.copyBuffer(c.src, c.dst, 1u, &c.region);
                }
                const vk::MemoryBarrier2 mb{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eIndexInput |
                                    vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eIndexRead |
                                     vk::AccessFlagBits2::eShaderStorageRead,
                };
                cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                    .memoryBarrierCount = 1u,
                    .pMemoryBarriers = &mb,
                });
            });
        }
    }

    // 6. Upload any dirty Hot/Cold/Instance/DrawGroup SSBO slices via ring staging + Sync2 barrier.
    const bool all_ssbos_uploaded = UploadDirtySsboRanges(cur_tick);
    // 7. Publish `entity_ready_gen` strictly AFTER all GPU index copies, SSBO uploads, and
    //    Sync2 barriers are recorded, and re-verify slot generation so a concurrent CPU 1
    //    release can never resurrect a dead entity slot.
    if (all_ssbos_uploaded && !pending_ready_entities_.empty()) {
        for (const auto& [eslot, egen] : pending_ready_entities_) {
            if (eslot < kMaxStaticMeshEntities && entity_gen_cpu3_[eslot] == egen &&
                !entity_to_instances_[eslot].empty() &&
                b.slot_active_gen[eslot].load(std::memory_order_acquire) == egen &&
                (b.entity_live_state[eslot].load(std::memory_order_acquire) >> 8u) == egen) {
                b.entity_ready_gen[eslot].store(egen, std::memory_order_release);
            }
        }
        pending_ready_entities_.clear();
    }
    MaybeLogPeriodicAudit();
}

void StaticMeshRegistry::ConsumeRingReadbackLocked(u32 ring_idx) noexcept {
    if (ring_idx >= active_cull_ring_slots_ || !draw_count_readback_buf_ ||
        draw_count_readback_buf_->mapped_data.empty()) {
        return;
    }
    auto& slot = ring_[ring_idx];
    if (!slot.has_pending_readback || slot.last_view_count == 0u) {
        return;
    }
    const u32 vcnt = std::min<u32>(slot.last_view_count, kMaxCullViewsPerBatch);
    constexpr u32 kIndexSumBase = kMaxCullViewsPerBatch * kNumShadowMdiBuckets;
    const u64 slot_stride =
        static_cast<u64>(kMaxCullViewsPerBatch) * (kNumShadowMdiBuckets + 1u) * sizeof(u32);
    const u64 off = static_cast<u64>(ring_idx) * slot_stride;
    draw_count_readback_buf_->Invalidate(off, slot_stride);
    const auto* counts =
        reinterpret_cast<const u32*>(draw_count_readback_buf_->mapped_data.data() + off);
    u64 batch_draws = 0u;
    for (u32 i = 0; i < vcnt * kNumShadowMdiBuckets; ++i) {
        const u32 c = ClampBucketDrawCount(counts[i], max_draws_per_view_bucket_,
                                           cull_readback_stats_.bucket_overflows);
        batch_draws += c;
        if (c > cull_readback_stats_.max_bucket_draws) {
            cull_readback_stats_.max_bucket_draws = c;
        }
    }
    u64 batch_indices = 0u;
    for (u32 v = 0; v < vcnt; ++v) {
        batch_indices += counts[kIndexSumBase + v];
    }
    if (slot.last_is_csm) {
        cull_readback_stats_.csm_draws_sum += batch_draws;
        cull_readback_stats_.csm_indices_sum += batch_indices;
        cull_readback_stats_.csm_views_sum += vcnt;
    } else {
        cull_readback_stats_.local_draws_sum += batch_draws;
        cull_readback_stats_.local_indices_sum += batch_indices;
        cull_readback_stats_.local_views_sum += vcnt;
    }
    slot.has_pending_readback = false;
}

bool StaticMeshRegistry::AcquireCullRingSlot(ShadowMdiRingSlot& out_slot, u32& out_instance_count,
                                             const u32* snap_entity_states,
                                             u32 snap_entity_states_hw,
                                             bool has_entity_states_snap) {
    if (!IsAvailable() || !resources_initialized_ || live_instances_ == 0u ||
        instance_high_water_ == 0u || active_cull_ring_slots_ == 0u) {
        return false;
    }
    const u32 nslots = active_cull_ring_slots_;
    const u32 idx = ring_cursor_ % nslots;
    auto& r = ring_[idx];
    if (r.last_used_tick != 0u && !scheduler.IsFree(r.last_used_tick)) {
        // Search all 32 (or 16 low-VRAM) ring slots first; only wait if every slot is in-flight.
        bool found = false;
        u32 oldest_idx = idx;
        u64 oldest_tick = r.last_used_tick;
        for (u32 step = 1u; step < nslots; ++step) {
            const u32 cand = (ring_cursor_ + step) % nslots;
            const u64 t = ring_[cand].last_used_tick;
            if (t == 0u || scheduler.IsFree(t)) {
                ring_cursor_ = cand;
                found = true;
                break;
            }
            if (t < oldest_tick) {
                oldest_tick = t;
                oldest_idx = cand;
            }
        }
        if (!found) {
            ++cull_readback_stats_.cull_ring_waits;
            scheduler.Wait(oldest_tick);
            ring_cursor_ = oldest_idx;
        }
    }
    const u32 chosen = ring_cursor_ % nslots;
    ring_cursor_ = (chosen + 1u) % nslots;
    auto& slot = ring_[chosen];
    // Drain completed GPU draw_counts from this free slot with 0 stall before overwriting it.
    if (slot.has_pending_readback &&
        (slot.last_used_tick == 0u || scheduler.IsFree(slot.last_used_tick))) {
        ConsumeRingReadbackLocked(chosen);
    }

    auto* dst_states =
        slot.entity_state_buf->mapped_data.empty()
            ? nullptr
            : reinterpret_cast<u32*>(slot.entity_state_buf->mapped_data.data());
    auto& b = Bridge();
    if (dst_states && b.initialized.load(std::memory_order_acquire)) {
        const u32 live_hw =
            std::min<u32>(b.entity_slot_high_water.load(std::memory_order_acquire),
                          kMaxStaticMeshEntities);
        const u32 clamped_snap_hw =
            has_entity_states_snap ? std::min<u32>(snap_entity_states_hw, kMaxStaticMeshEntities) : 0u;
        const u32 hw = std::max(live_hw, clamped_snap_hw);
        if (hw > 0u) {
            if (scratch_entity_state_l1_.size() < hw) {
                scratch_entity_state_l1_.resize(kMaxStaticMeshEntities +
                                                (kMaxStaticMeshEntities / 4u));
            }
            u32* const l1 = scratch_entity_state_l1_.data();
            if (has_entity_states_snap) {
                if (snap_entity_states != nullptr && clamped_snap_hw > 0u) {
                    std::memcpy(l1, snap_entity_states,
                                static_cast<u64>(clamped_snap_hw) * sizeof(u32));
                }
                if (hw > clamped_snap_hw) {
                    std::memset(l1 + clamped_snap_hw, 0,
                                static_cast<u64>(hw - clamped_snap_hw) * sizeof(u32));
                }
            } else {
                for (u32 i = 0; i < hw; ++i) {
                    l1[i] = b.entity_live_state[i].load(std::memory_order_relaxed);
                }
            }
            const u64 bytes = static_cast<u64>(hw) * sizeof(u32);
            std::memcpy(dst_states, l1, bytes);
            slot.entity_state_buf->Flush(0u, bytes);
        }
    }

    const u64 slot_count_bytes =
        static_cast<u64>(kMaxCullViewsPerBatch) * (kNumShadowMdiBuckets + 1u) * sizeof(u32);
    out_slot.entity_state_buf = slot.entity_state_buf->Handle();
    out_slot.cull_view_buf = slot.cull_view_buf->Handle();
    out_slot.indirect_cmd_buf = slot.indirect_cmd_buf->Handle();
    out_slot.visible_inst_buf = slot.visible_inst_buf->Handle();
    out_slot.sort_pairs_buf = slot.sort_pairs_buf ? slot.sort_pairs_buf->Handle() : vk::Buffer{};
    out_slot.draw_count_buf = slot.draw_count_buf->Handle();
    out_slot.draw_count_readback_buf =
        draw_count_readback_buf_ ? draw_count_readback_buf_->Handle() : vk::Buffer{};
    out_slot.draw_count_readback_offset = static_cast<u64>(chosen) * slot_count_bytes;
    out_slot.entity_state_mapped = dst_states;
    out_slot.cull_view_mapped =
        slot.cull_view_buf->mapped_data.empty()
            ? nullptr
            : reinterpret_cast<GpuShadowCullView*>(slot.cull_view_buf->mapped_data.data());
    out_slot.ring_idx = chosen;
    out_slot.max_draws_per_view_bucket = max_draws_per_view_bucket_;
    out_instance_count = instance_high_water_;
    return true;
}

void StaticMeshRegistry::MarkCullRingSlotUsed(u32 ring_idx, u64 submit_tick) noexcept {
    if (ring_idx < active_cull_ring_slots_) {
        ring_[ring_idx].last_used_tick = submit_tick;
    }
}

void StaticMeshRegistry::MarkCullRingBatchMeta(u32 ring_idx, u32 view_count, bool is_csm,
                                               bool has_readback) noexcept {
    if (ring_idx < active_cull_ring_slots_) {
        ring_[ring_idx].last_view_count = view_count;
        ring_[ring_idx].last_is_csm = is_csm;
        ring_[ring_idx].has_pending_readback = has_readback && (view_count > 0u);
    }
}

ShadowMdiCullReadbackStats StaticMeshRegistry::SnapshotCullReadbackStats() noexcept {
    for (u32 i = 0; i < active_cull_ring_slots_; ++i) {
        if (ring_[i].has_pending_readback &&
            (ring_[i].last_used_tick == 0u || scheduler.IsFree(ring_[i].last_used_tick))) {
            ConsumeRingReadbackLocked(i);
        }
    }
    return cull_readback_stats_;
}

void StaticMeshRegistry::ConsumeGbufRingReadbackLocked(u32 ring_idx) noexcept {
    if (ring_idx >= kGbufMdiCullRingSlots || !gbuf_draw_count_readback_buf_ ||
        gbuf_draw_count_readback_buf_->mapped_data.empty()) {
        return;
    }
    auto& slot = gbuf_ring_[ring_idx];
    if (!slot.has_pending_readback) {
        return;
    }
    const u64 slot_stride = static_cast<u64>(kGbufMdiDrawCountWords) * sizeof(u32);
    const u64 off = static_cast<u64>(ring_idx) * slot_stride;
    gbuf_draw_count_readback_buf_->Invalidate(off, slot_stride);
    const auto* counts =
        reinterpret_cast<const u32*>(gbuf_draw_count_readback_buf_->mapped_data.data() + off);
    u64 frame_p1_draws = 0u;
    u64 frame_p2_draws = 0u;
    for (u32 b = 0; b < kNumGbufMdiBuckets; ++b) {
        const u32 c1 = ClampBucketDrawCount(counts[kGbufMdiOffP1Draws + b],
                                            gbuf_max_draws_per_bucket_,
                                            gbuf_readback_stats_.bucket_overflows);
        const u32 c2 = ClampBucketDrawCount(counts[kGbufMdiOffP2Draws + b],
                                            gbuf_max_draws_per_bucket_,
                                            gbuf_readback_stats_.bucket_overflows);
        gbuf_readback_stats_.bucket_draws_sum[b] += static_cast<u64>(c1) + static_cast<u64>(c2);
        gbuf_readback_stats_.bucket_indices_sum[b] +=
            static_cast<u64>(counts[kGbufMdiOffP1Indices + b]) +
            static_cast<u64>(counts[kGbufMdiOffP2Indices + b]);
        frame_p1_draws += c1;
        frame_p2_draws += c2;
        const u32 bmax = std::max(c1, c2);
        if (bmax > gbuf_readback_stats_.max_bucket_draws) {
            gbuf_readback_stats_.max_bucket_draws = bmax;
        }
    }
    if (slot.last_hiz_active) {
        ++gbuf_readback_stats_.hiz_frames_readback;
        gbuf_readback_stats_.p1_draws_sum += frame_p1_draws;
        gbuf_readback_stats_.p2_draws_sum += frame_p2_draws;
        gbuf_readback_stats_.p1_occluded_draws_sum += counts[kGbufMdiOffP1OccDraws];
        gbuf_readback_stats_.p1_occluded_indices_sum += counts[kGbufMdiOffP1OccIndices];
        gbuf_readback_stats_.p2_rescued_draws_sum += counts[kGbufMdiOffP2RescDraws];
        gbuf_readback_stats_.p2_rescued_indices_sum += counts[kGbufMdiOffP2RescIndices];
    }
    gbuf_readback_stats_.lod_draws_sum[0] += counts[kGbufMdiOffLod0Draws + 0u];
    gbuf_readback_stats_.lod_draws_sum[1] += counts[kGbufMdiOffLod0Draws + 1u];
    gbuf_readback_stats_.lod_draws_sum[2] += counts[kGbufMdiOffLod0Draws + 2u];
    gbuf_readback_stats_.dist_culled_draws_sum += counts[kGbufMdiOffDistCulled];
    ++gbuf_readback_stats_.frames_readback;
    slot.has_pending_readback = false;
    slot.last_hiz_active = false;
}

bool StaticMeshRegistry::AcquireGbufCullRingSlot(GbufMdiRingSlot& out_slot,
                                                 u32& out_instance_count,
                                                 const u8* live_mat_ids,
                                                 u32 live_mat_count,
                                                 const u32* snap_entity_states,
                                                 u32 snap_entity_states_hw) {
    if (!IsGbufAvailable() || !resources_initialized_ || live_instances_ == 0u ||
        instance_high_water_ == 0u) {
        return false;
    }
    if (!gbuf_resources_initialized_ && !EnsureGbufGpuResources()) {
        return false;
    }
    const u32 idx = gbuf_ring_cursor_ % kGbufMdiCullRingSlots;
    auto& r = gbuf_ring_[idx];
    if (r.last_used_tick != 0u && !scheduler.IsFree(r.last_used_tick)) {
        bool found = false;
        u32 oldest_idx = idx;
        u64 oldest_tick = r.last_used_tick;
        for (u32 step = 1u; step < kGbufMdiCullRingSlots; ++step) {
            const u32 cand = (gbuf_ring_cursor_ + step) % kGbufMdiCullRingSlots;
            const u64 t = gbuf_ring_[cand].last_used_tick;
            if (t == 0u || scheduler.IsFree(t)) {
                gbuf_ring_cursor_ = cand;
                found = true;
                break;
            }
            if (t < oldest_tick) {
                oldest_tick = t;
                oldest_idx = cand;
            }
        }
        if (!found) {
            ++gbuf_readback_stats_.cull_ring_waits;
            scheduler.Wait(oldest_tick);
            gbuf_ring_cursor_ = oldest_idx;
        }
    }
    const u32 chosen = gbuf_ring_cursor_ % kGbufMdiCullRingSlots;
    gbuf_ring_cursor_ = (chosen + 1u) % kGbufMdiCullRingSlots;
    auto& slot = gbuf_ring_[chosen];
    if (slot.has_pending_readback &&
        (slot.last_used_tick == 0u || scheduler.IsFree(slot.last_used_tick))) {
        ConsumeGbufRingReadbackLocked(chosen);
    }

    auto* dst_states =
        slot.entity_state_buf->mapped_data.empty()
            ? nullptr
            : reinterpret_cast<u32*>(slot.entity_state_buf->mapped_data.data());
    auto& b = Bridge();
    if (dst_states && b.initialized.load(std::memory_order_acquire)) {
        const u32 live_hw =
            std::min<u32>(b.entity_slot_high_water.load(std::memory_order_acquire),
                          kMaxStaticMeshEntities);
        const u32 clamped_snap_hw =
            snap_entity_states ? std::min<u32>(snap_entity_states_hw, kMaxStaticMeshEntities) : 0u;
        const u32 hw = std::max(live_hw, clamped_snap_hw);
        if (hw > 0u) {
            constexpr u32 kTotalScratchWords =
                kMaxStaticMeshEntities + (kMaxStaticMeshEntities / 4u);
            if (scratch_entity_state_l1_.size() < kTotalScratchWords) {
                scratch_entity_state_l1_.resize(kTotalScratchWords);
            }
            // P1-11 + Step 4.1b: Stream the per-frame `entity_live_state` snapshot (with any
            // newer Frame F+1 slots `[clamped_snap_hw .. hw)` explicitly zeroed so they never
            // double-draw on Frame F!) via cached L1 scratch into WC (`HostUncached`) memory.
            u32* const l1_states = scratch_entity_state_l1_.data();
            if (snap_entity_states != nullptr) {
                if (clamped_snap_hw > 0u) {
                    std::memcpy(l1_states, snap_entity_states,
                                static_cast<u64>(clamped_snap_hw) * sizeof(u32));
                }
                if (hw > clamped_snap_hw) {
                    std::memset(l1_states + clamped_snap_hw, 0,
                                static_cast<u64>(hw - clamped_snap_hw) * sizeof(u32));
                }
            } else {
                for (u32 i = 0; i < hw; ++i) {
                    l1_states[i] = b.entity_live_state[i].load(std::memory_order_relaxed);
                }
            }
            const u64 state_bytes = static_cast<u64>(hw) * sizeof(u32);
            std::memcpy(dst_states, l1_states, state_bytes);
            slot.entity_state_buf->Flush(0u, state_bytes);

            const u32 live_words = (hw + 3u) >> 2u;
            const u32 live_bytes_total = live_words * sizeof(u32);
            const u32 clamped_live = std::min<u32>(live_mat_count, kMaxStaticMeshEntities);
            auto* const l1_live_u8 =
                reinterpret_cast<u8*>(scratch_entity_state_l1_.data() + kMaxStaticMeshEntities);
            const u32 copy_bytes =
                live_mat_ids ? std::min<u32>(clamped_live, live_bytes_total) : 0u;
            if (copy_bytes > 0u) {
                std::memcpy(l1_live_u8, live_mat_ids, copy_bytes);
            }
            if (copy_bytes < live_bytes_total) {
                std::memset(l1_live_u8 + copy_bytes, 0xFF, live_bytes_total - copy_bytes);
            }
            std::memcpy(dst_states + kMaxStaticMeshEntities, l1_live_u8, live_bytes_total);
            slot.entity_state_buf->Flush(static_cast<u64>(kMaxStaticMeshEntities) * sizeof(u32),
                                         live_bytes_total);
        }
    }

    const u64 slot_count_bytes = static_cast<u64>(kGbufMdiDrawCountWords) * sizeof(u32);
    out_slot.entity_state_buf = slot.entity_state_buf->Handle();
    out_slot.cull_view_buf = slot.cull_view_buf->Handle();
    out_slot.frame_ubo_buf = slot.frame_ubo_buf ? slot.frame_ubo_buf->Handle() : vk::Buffer{};
    out_slot.indirect_cmd_buf = slot.indirect_cmd_buf->Handle();
    out_slot.visible_inst_buf = slot.visible_inst_buf->Handle();
    out_slot.sort_pairs_buf = slot.sort_pairs_buf ? slot.sort_pairs_buf->Handle() : vk::Buffer{};
    out_slot.draw_count_buf = slot.draw_count_buf->Handle();
    out_slot.phase2_candidates_buf =
        slot.phase2_candidates_buf ? slot.phase2_candidates_buf->Handle() : vk::Buffer{};
    out_slot.draw_count_readback_buf =
        gbuf_draw_count_readback_buf_ ? gbuf_draw_count_readback_buf_->Handle() : vk::Buffer{};
    out_slot.draw_count_readback_offset = static_cast<u64>(chosen) * slot_count_bytes;
    out_slot.cull_view_p2_offset = kGbufMdiCullViewSlotStride;
    out_slot.entity_state_mapped = dst_states;
    out_slot.cull_view_mapped =
        slot.cull_view_buf->mapped_data.empty()
            ? nullptr
            : reinterpret_cast<GpuGbufCullView*>(slot.cull_view_buf->mapped_data.data());
    out_slot.cull_view_p2_mapped =
        slot.cull_view_buf->mapped_data.empty()
            ? nullptr
            : reinterpret_cast<GpuGbufCullView*>(slot.cull_view_buf->mapped_data.data() +
                                                 kGbufMdiCullViewSlotStride);
    out_slot.frame_ubo_mapped =
        (!slot.frame_ubo_buf || slot.frame_ubo_buf->mapped_data.empty())
            ? nullptr
            : reinterpret_cast<GpuGbufFrameUbo*>(slot.frame_ubo_buf->mapped_data.data());
    out_slot.ring_idx = chosen;
    out_slot.max_draws_per_bucket = gbuf_max_draws_per_bucket_;
    out_slot.max_phase2_candidates = kMaxStaticInstances;
    out_instance_count = instance_high_water_;
    return true;
}

void StaticMeshRegistry::FlushGbufCullViewBuffer(u32 ring_idx) noexcept {
    if (ring_idx >= kGbufMdiCullRingSlots) {
        return;
    }
    auto& buf = gbuf_ring_[ring_idx].cull_view_buf;
    if (buf) {
        buf->Flush(0u, std::min<u64>(buf->SizeBytes(),
                                     static_cast<u64>(kGbufMdiCullViewSlotStride) * 2u));
    }
}

void StaticMeshRegistry::FlushGbufFrameUboBuffer(u32 ring_idx) noexcept {
    if (ring_idx >= kGbufMdiCullRingSlots) {
        return;
    }
    auto& buf = gbuf_ring_[ring_idx].frame_ubo_buf;
    if (buf) {
        buf->Flush(0u, std::min<u64>(buf->SizeBytes(), sizeof(GpuGbufFrameUbo)));
    }
}

void StaticMeshRegistry::MarkGbufCullRingSlotUsed(u32 ring_idx, u64 submit_tick,
                                                  bool hiz_active, bool has_readback) noexcept {
    if (ring_idx < kGbufMdiCullRingSlots) {
        gbuf_ring_[ring_idx].last_used_tick = submit_tick;
        gbuf_ring_[ring_idx].has_pending_readback = has_readback;
        gbuf_ring_[ring_idx].last_hiz_active = hiz_active;
    }
}

GbufMdiCullReadbackStats StaticMeshRegistry::SnapshotGbufCullReadbackStats() noexcept {
    for (u32 i = 0; i < kGbufMdiCullRingSlots; ++i) {
        if (gbuf_ring_[i].has_pending_readback &&
            (gbuf_ring_[i].last_used_tick == 0u || scheduler.IsFree(gbuf_ring_[i].last_used_tick))) {
            ConsumeGbufRingReadbackLocked(i);
        }
    }
    return gbuf_readback_stats_;
}

EntityGbufColdAuditSample StaticMeshRegistry::SnapshotEntityGbufColdAudit() const noexcept {
    EntityGbufColdAuditSample out{};
    if (!gbuf_resources_initialized_) {
        return out;
    }
    out.pending_dol_entities = static_cast<u32>(entity_dol_tracker_.PendingEntityCount());
    const size_t entity_count = cpu_entity_gbuf_cold_.size();
    const size_t lod_count = cpu_entity_lod_.size();
    for (size_t eslot = 0u; eslot < entity_count; ++eslot) {
        const auto& ec = cpu_entity_gbuf_cold_[eslot];
        if ((ec.flags & kEntityGbufFlagValid) == 0u) {
            continue;
        }
        ++out.valid_entities;
        if ((ec.flags & kEntityGbufFlagHasDol1) != 0u) ++out.with_entity_dol1;
        if ((ec.flags & kEntityGbufFlagHasDol2) != 0u) ++out.with_entity_dol2;
        if (ec.dol1_slot != 0xFFFFu) ++out.with_resolved_dol1;
        if (ec.dol2_slot != 0xFFFFu) ++out.with_resolved_dol2;
        if ((ec.flags & kEntityGbufFlagHasLmTint) != 0u) ++out.with_entity_tint;
        const bool nonid_uv =
            (ec.lm_uv_scale_off[0] != 1.0f || ec.lm_uv_scale_off[1] != 1.0f ||
             ec.lm_uv_scale_off[2] != 0.0f || ec.lm_uv_scale_off[3] != 0.0f);
        if (nonid_uv) ++out.with_nonid_lmuv;
        if (ec.mat_id_u8 != 0u) ++out.with_nonzero_mat_id;
        if (eslot < lod_count) {
            const auto& ld = cpu_entity_lod_[eslot];
            const u32 lf = ld.lod_bitmask_flags;
            if ((lf & kEntityLodFlagValid) != 0u) {
                ++out.lod_valid_entities;
            }
            if ((lf & kEntityLodFlagHasParam) != 0u) {
                ++out.lod_param_entities;
                if (ld.lv01_border < 5000.0f) {
                    ++out.lod_finite_b01_entities;
                }
            }
            const u32 lmask = lf & 0x7u;
            if ((lmask & (lmask - 1u)) != 0u) {
                ++out.lod_multi_mask_entities;
            }
        }
        const bool has_dol1 = (ec.dol1_slot != 0xFFFFu);
        const bool cur_rich = has_dol1 && nonid_uv && (ec.mat_id_u8 != 0u);
        const bool prev_rich = (out.sample_cold.dol1_slot != 0xFFFFu) &&
                               (out.sample_cold.mat_id_u8 != 0u);
        if (!out.has_sample || (cur_rich && !prev_rich) ||
            (nonid_uv && has_dol1 && out.sample_cold.dol1_slot == 0xFFFFu)) {
            out.sample_cold = ec;
            out.has_sample = true;
        }
    }
    const u32 inst_limit = std::min<u32>(
        instance_high_water_,
        static_cast<u32>(std::min(cpu_instances_.size(), instance_meta_.size())));
    const u32 mesh_limit = static_cast<u32>(cpu_meshes_hot_.size());
    constexpr u16 kReqFlags = kMeshFlagAlive | kMeshFlagGBufEligible;
    for (u32 i = 0u; i < inst_limit; ++i) {
        if (!instance_meta_[i].alive) {
            continue;
        }
        const auto& inst = cpu_instances_[i];
        if ((inst.flags & kInstFlagActive) == 0u || inst.mesh_id >= mesh_limit) {
            continue;
        }
        if ((cpu_meshes_hot_[inst.mesh_id].flags & kReqFlags) != kReqFlags) {
            continue;
        }
        if (inst.lod_level == 0u) {
            ++out.inst_l0;
        } else if (inst.lod_level == 1u) {
            ++out.inst_l1;
        } else if (inst.lod_level == 2u) {
            ++out.inst_l2;
        }
    }
    return out;
}

vk::Buffer StaticMeshRegistry::MeshHotBuffer() const noexcept {
    return mesh_hot_ssbo_ ? mesh_hot_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::MeshColdBuffer() const noexcept {
    return mesh_cold_ssbo_ ? mesh_cold_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::EntityGbufColdBuffer() const noexcept {
    return entity_gbuf_cold_ssbo_ ? entity_gbuf_cold_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::EntityLodBuffer() const noexcept {
    return entity_lod_ssbo_ ? entity_lod_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::InstanceBuffer() const noexcept {
    return instance_ssbo_ ? instance_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::DrawGroupBuffer() const noexcept {
    return draw_group_ssbo_ ? draw_group_ssbo_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::IndexMegaBufferU16() const noexcept {
    return mega_ib_u16_ ? mega_ib_u16_->Handle() : vk::Buffer{};
}
vk::Buffer StaticMeshRegistry::IndexMegaBufferU32() const noexcept {
    return mega_ib_u32_ ? mega_ib_u32_->Handle() : vk::Buffer{};
}
u64 StaticMeshRegistry::IndexMegaBufferU16Bda() const noexcept {
    return mega_ib_u16_ ? static_cast<u64>(mega_ib_u16_->buffer.bda_addr) : 0ULL;
}
u64 StaticMeshRegistry::IndexMegaBufferU32Bda() const noexcept {
    return mega_ib_u32_ ? static_cast<u64>(mega_ib_u32_->buffer.bda_addr) : 0ULL;
}

void StaticMeshRegistry::NoteMainSceneDrawGroup(const u32 (&draw_group)[8], bool has_draw_group,
                                                u64 vis_mask64) noexcept {
    for (u32 w = 0u; w < 8u; ++w) {
        last_main_draw_group_[w] = draw_group[w];
    }
    last_main_has_draw_group_ = has_draw_group;
    last_main_vis_mask64_ = vis_mask64;
}

void StaticMeshRegistry::DrainPendingBufferRetirements(BindlessRegistry* bindless) {
    auto& b = Bridge();
    if (!b.has_pending_retires.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<PendingRetireItem> retires;
    {
        std::scoped_lock lk{b.retire_mutex};
        if (!b.pending_retires.empty()) {
            retires.reserve(b.pending_retires.size());
            for (const auto& r : b.pending_retires) {
                retires.push_back({r.addr, r.size, r.tick});
            }
            b.pending_retires.clear();
        }
        b.has_pending_retires.store(false, std::memory_order_release);
    }
    if (!retires.empty()) {
        ProcessRetirements(retires, bindless);
    }
}

bool StaticMeshRegistry::IsMeshAliveWithGen(u32 mesh_id, u32 expected_chunk_gen) const noexcept {
    if (mesh_id >= mesh_meta_.size() || mesh_id >= cpu_meshes_hot_.size()) {
        return false;
    }
    const auto& mm = mesh_meta_[mesh_id];
    const auto& hot = cpu_meshes_hot_[mesh_id];
    return mm.alive && ((hot.flags & kMeshFlagAlive) != 0u) && hot.chunk_gen == expected_chunk_gen;
}

bool StaticMeshRegistry::GetRtStaticMeshInfo(u32 mesh_id, u32 expected_chunk_gen,
                                             RtStaticMeshInfo& out) const noexcept {
    out = {};
    if (mesh_id >= mesh_meta_.size() || mesh_id >= cpu_meshes_hot_.size() ||
        mesh_id >= cpu_meshes_cold_.size()) {
        return false;
    }
    const auto& mm = mesh_meta_[mesh_id];
    const auto& hot = cpu_meshes_hot_[mesh_id];
    const auto& cold = cpu_meshes_cold_[mesh_id];
    if (!mm.alive || ((hot.flags & kMeshFlagAlive) == 0u) ||
        hot.chunk_gen != expected_chunk_gen || cold.chunk_gen != expected_chunk_gen) {
        return false;
    }
    if (hot.vb_bda == 0ULL || hot.vb_stride < 12u || hot.index_count < 3u ||
        cold.max_vertex < 3u) {
        return false;
    }
    const bool is_u32 = (hot.flags & kMeshFlagIndexU32) != 0u;
    const u64 mega_bda = is_u32 ? IndexMegaBufferU32Bda() : IndexMegaBufferU16Bda();
    if (mega_bda == 0ULL) {
        return false;
    }
    const u64 elem_sz = is_u32 ? 4ULL : 2ULL;

    out.mesh_id = mesh_id;
    out.chunk_gen = hot.chunk_gen;
    out.vb_bda = hot.vb_bda;
    out.ib_bda = mega_bda + static_cast<u64>(hot.mega_ib_first_idx) * elem_sz;
    out.ib_bda_orig = cold.ib_bda;
    out.vb2_bda = cold.vb2_bda;
    out.index_count = hot.index_count;
    out.max_vertex = cold.max_vertex;
    out.vertex_offset = hot.vertex_offset;
    out.vb_stride = hot.vb_stride;
    out.vb2_stride = cold.vb2_stride;
    out.pos_offset = hot.pos_offset;
    out.normal_offset = cold.normal_offset;
    out.uv0_offset = cold.uv0_offset;
    out.normal_fmt = cold.normal_fmt;
    out.uv_fmt = cold.uv_fmt;
    out.material_id = cold.material_id;
    out.pso_bucket_id = cold.pso_bucket_id;
    out.is_u32 = is_u32;
    out.is_cutout = (cold.pso_bucket_id == 4u) || ((hot.flags & kMeshFlagAlphaTest) != 0u);
    out.is_cull_none = (hot.flags & kMeshFlagCullNone) != 0u;
    out.has_smooth_normal =
        (cold.normal_fmt == 30u) && ((cold.normal_offset & 3u) == 0u) &&
        (static_cast<u32>(cold.normal_offset) + 4u <= hot.vb_stride);
    out.has_uv =
        ((cold.uv_fmt == 14u || cold.uv_fmt == 38u) && ((cold.uv0_offset & 3u) == 0u) &&
         (static_cast<u32>(cold.uv0_offset) + 4u <= hot.vb_stride));
    out.is_emissive = (((cold.reserved >> 24u) & 16u) != 0u);
    return true;
}

void StaticMeshRegistry::ExportRtStaticInstances(
    const float (&cam_eye)[3], float radius_m,
    std::vector<RtStaticInstanceInfo>& out) const {
    out.clear();
    if (!resources_initialized_ || cpu_instances_.empty() || entity_to_instances_.empty()) {
        return;
    }
    auto& b = Bridge();
    if (!b.initialized.load(std::memory_order_acquire) || !b.entity_live_state) {
        return;
    }
    const u32 ent_limit = std::min<u32>(
        b.entity_slot_high_water.load(std::memory_order_acquire),
        static_cast<u32>(std::min(entity_to_instances_.size(), entity_gen_cpu3_.size())));
    const u32 inst_limit = std::min<u32>(
        instance_high_water_,
        static_cast<u32>(std::min(cpu_instances_.size(), instance_meta_.size())));
    const u32 mesh_limit = static_cast<u32>(
        std::min({cpu_meshes_hot_.size(), cpu_meshes_cold_.size(), mesh_meta_.size()}));
    const u32 dg_limit = draw_groups_.HighWater();
    // Do NOT portal-cull TLAS geometry against the camera's current room `last_main_draw_group_`:
    // Bloodborne's MSBB DrawGroup hides exterior roofs/walls when standing inside rooms like Oedon
    // Chapel (causing RT Moon rays to leak through the missing roof until you step into a doorway
    // corner where the exterior DrawGroup flips back on!). Only exclude permanently hidden all-zero
    // DrawGroup entities (`EntityLiveState` + `vis_mask64` + 192 m radius handle all dynamic/map
    // lifetimes cleanly). Opt-in legacy camera-room DrawGroup culling via `BB_RT_USE_DRAW_GROUP=1`.
    static const bool use_cam_dg = []() noexcept {
        const char* v = std::getenv("BB_RT_USE_DRAW_GROUP");
        return v && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y');
    }();
    const bool check_cam_dg = use_cam_dg && last_main_has_draw_group_;
    const u64 vis_mask = last_main_vis_mask64_;
    const bool check_vis = (vis_mask != 0ULL);

    out.reserve(std::min<std::size_t>(live_instances_, kMaxRtTlasInstances));

    for (u32 eslot = 0u; eslot < ent_limit; ++eslot) {
        const auto& inst_list = entity_to_instances_[eslot];
        if (inst_list.empty()) {
            continue;
        }
        const u32 egen = entity_gen_cpu3_[eslot];
        if (egen == 0u) {
            continue;
        }
        const u32 estate = b.entity_live_state[eslot].load(std::memory_order_acquire);
        if ((estate >> 8u) != egen || (estate & 4u) == 0u) {
            continue; // Inactive / broken `<Obj>` / unloaded chunk -> 0-frame disable
        }

        if (eslot < entity_draw_group_.size()) {
            const u32 dg_slot = entity_draw_group_[eslot];
            if (dg_slot != 0u && dg_slot < dg_limit) {
                const auto& dg = draw_groups_.At(dg_slot);
                u32 any_bit = 0u;
                for (u32 w = 0u; w < 8u; ++w) {
                    any_bit |= check_cam_dg ? (dg.words[w] & last_main_draw_group_[w]) : dg.words[w];
                }
                if (any_bit == 0u) {
                    continue; // Permanently disabled all-zero DrawGroup (or opt-in room cull)
                }
            }
        }

        // Pass 1 over this entity's instances: collect present valid LOD bits within 360-degree
        // radius (ZERO frustum or Hi-Z culling) so strictly ONE LOD is emitted per entity.
        u8 present_lod_mask = 0u;
        for (const u32 inst_id : inst_list) {
            if (inst_id >= inst_limit || !instance_meta_[inst_id].alive) {
                continue;
            }
            const auto& inst = cpu_instances_[inst_id];
            if ((inst.flags & kInstFlagActive) == 0u || inst.mesh_id >= mesh_limit ||
                inst.entity_slot != eslot || inst.entity_gen != egen) {
                continue;
            }
            if (check_vis) {
                const u64 masked = inst.draw_mask64 & vis_mask;
                if (static_cast<u32>(masked) == 0u || static_cast<u32>(masked >> 32u) == 0u) {
                    continue;
                }
            }
            const auto& hot = cpu_meshes_hot_[inst.mesh_id];
            const auto& cold = cpu_meshes_cold_[inst.mesh_id];
            if (!mesh_meta_[inst.mesh_id].alive || ((hot.flags & kMeshFlagAlive) == 0u) ||
                hot.chunk_gen != inst.chunk_gen || cold.chunk_gen != inst.chunk_gen ||
                hot.index_count < 3u || cold.max_vertex < 3u || hot.vb_bda == 0ULL) {
                continue;
            }
            const float dx = inst.sphere_xyz_r[0] - cam_eye[0];
            const float dy = inst.sphere_xyz_r[1] - cam_eye[1];
            const float dz = inst.sphere_xyz_r[2] - cam_eye[2];
            const float dist_sq = dx * dx + dy * dy + dz * dz;
            const float max_r = radius_m + std::max(0.0f, inst.sphere_xyz_r[3]);
            if (dist_sq > max_r * max_r) {
                continue;
            }
            if (inst.lod_level <= 2u) {
                present_lod_mask |= static_cast<u8>(1u << inst.lod_level);
            }
        }

        const u8 chosen_lod = SelectRtExclusiveLod(present_lod_mask);
        if (chosen_lod > 2u) {
            continue;
        }

        float ent_alpha = 1.0f;
        if (eslot < cpu_entity_gbuf_cold_.size() && (cpu_entity_gbuf_cold_[eslot].flags & 8u) != 0u) {
            ent_alpha = cpu_entity_gbuf_cold_[eslot].inst_alpha;
        }

        // Pass 2: emit strictly the chosen exclusive LOD instances.
        for (const u32 inst_id : inst_list) {
            if (inst_id >= inst_limit || !instance_meta_[inst_id].alive) {
                continue;
            }
            const auto& inst = cpu_instances_[inst_id];
            if ((inst.flags & kInstFlagActive) == 0u || inst.lod_level != chosen_lod ||
                inst.mesh_id >= mesh_limit || inst.entity_slot != eslot ||
                inst.entity_gen != egen) {
                continue;
            }
            if (check_vis) {
                const u64 masked = inst.draw_mask64 & vis_mask;
                if (static_cast<u32>(masked) == 0u || static_cast<u32>(masked >> 32u) == 0u) {
                    continue;
                }
            }
            const auto& hot = cpu_meshes_hot_[inst.mesh_id];
            const auto& cold = cpu_meshes_cold_[inst.mesh_id];
            if (!mesh_meta_[inst.mesh_id].alive || ((hot.flags & kMeshFlagAlive) == 0u) ||
                hot.chunk_gen != inst.chunk_gen || cold.chunk_gen != inst.chunk_gen ||
                hot.index_count < 3u || cold.max_vertex < 3u || hot.vb_bda == 0ULL) {
                continue;
            }
            const float dx = inst.sphere_xyz_r[0] - cam_eye[0];
            const float dy = inst.sphere_xyz_r[1] - cam_eye[1];
            const float dz = inst.sphere_xyz_r[2] - cam_eye[2];
            const float dist_sq = dx * dx + dy * dy + dz * dz;
            const float max_r = radius_m + std::max(0.0f, inst.sphere_xyz_r[3]);
            if (dist_sq > max_r * max_r) {
                continue;
            }

            RtStaticInstanceInfo info{};
            info.inst_id = inst_id;
            info.mesh_id = inst.mesh_id;
            info.chunk_gen = inst.chunk_gen;
            std::memcpy(info.world_row0, inst.world_row0, sizeof(info.world_row0));
            std::memcpy(info.world_row1, inst.world_row1, sizeof(info.world_row1));
            std::memcpy(info.world_row2, inst.world_row2, sizeof(info.world_row2));
            info.dist_sq = dist_sq;
            info.inst_alpha = ent_alpha;
            info.inst_flags = inst.flags;
            out.push_back(info);
        }
    }
}

StaticMeshRegistryAuditStats StaticMeshRegistry::SnapshotStats() const noexcept {
    auto& b = Bridge();
    StaticMeshRegistryAuditStats s{};
    s.entities_pure_opaque = b.entities_pure_opaque.load(std::memory_order_relaxed);
    s.entities_mixed_mdi = b.entities_mixed_mdi.load(std::memory_order_relaxed);
    s.entities_fallback = b.entities_fallback.load(std::memory_order_relaxed);
    s.entities_registered = s.entities_pure_opaque + s.entities_mixed_mdi + s.entities_fallback;
    s.entities_ready = stat_entities_committed_;
    s.submeshes_opaque_mdi = b.submeshes_opaque_mdi.load(std::memory_order_relaxed);
    s.submeshes_fallback = b.submeshes_fallback.load(std::memory_order_relaxed);
    s.submeshes_wind_or_skin = b.submeshes_wind_or_skin.load(std::memory_order_relaxed);
    s.meshes_live = live_meshes_;
    s.meshes_dedup_hits = stat_meshes_dedup_hits_;
    s.instances_live = live_instances_;
    s.pending_writeback_defers = stat_pending_writeback_defers_;
    s.unavailable_buf_drops = stat_unavailable_buf_drops_;
    s.mega_ib_oom = stat_mega_ib_oom_;
    s.retired_meshes = stat_retired_meshes_;
    s.retired_instances = stat_retired_instances_;
    s.dup_entities_evicted = stat_dup_entities_evicted_;
    s.reclaimed_u16_slices = u16_arena_.TotalReclaimedSlices();
    s.reclaimed_u32_slices = u32_arena_.TotalReclaimedSlices();
    s.mega_ib_u16_used_bytes = static_cast<u64>(u16_arena_.UsedIndices()) * sizeof(u16);
    s.mega_ib_u16_cap_bytes = static_cast<u64>(u16_arena_.Capacity()) * sizeof(u16);
    s.mega_ib_u32_used_bytes = static_cast<u64>(u32_arena_.UsedIndices()) * sizeof(u32);
    s.mega_ib_u32_cap_bytes = static_cast<u64>(u32_arena_.Capacity()) * sizeof(u32);
    s.draw_groups_interned = draw_groups_.LiveCount();
    s.rt_mixed_submeshes_skipped = b.rt_mixed_submeshes_skipped.load(std::memory_order_relaxed);
    for (u32 i = 0; i < 10u; ++i) {
        s.fb_reasons[i] = b.fallback_reasons[i].load(std::memory_order_relaxed);
    }
    s.bucket_meshes = bucket_mesh_counts_;
    return s;
}

void StaticMeshRegistry::LogAuditSummary(const char* reason) const {
    const auto s = SnapshotStats();
    const u64 tot_ents = std::max<u64>(1u, s.entities_registered);
    const u64 tot_subs = std::max<u64>(1u, s.submeshes_opaque_mdi + s.submeshes_fallback);
    const u64 fb_other = s.fb_reasons[0] + s.fb_reasons[6] + s.fb_reasons[9];
    std::fprintf(
        stderr,
        "[GpuStaticMeshRegistry][%s] ents=%llu (PureOpaque=%.1f%% [%llu], MixedMdi=%.1f%% [%llu], "
        "Fallback=%.1f%% [%llu] {mapA=%llu objMix=%llu multi=%llu wind=%llu alpha=%llu bone=%llu "
        "cull=%llu other=%llu}, gpu_ready=%llu) | subs: mdi=%.1f%% (%llu) fb=%llu (wind/skin=%llu) "
        "rt_mixed_skipped=%llu | gpu: meshes=%llu (dedup=%llu bkt=%u/%u/%u/%u) insts=%llu dg=%llu | "
        "megaIB u16=%.2f/%.0f MiB u32=%.2f/%.0f MiB | wb_defer=%llu unavail=%llu oom=%llu "
        "retire(m=%llu i=%llu dup=%llu) reclaim(u16=%llu u32=%llu)\n",
        reason ? reason : "audit", static_cast<unsigned long long>(s.entities_registered),
        100.0 * static_cast<double>(s.entities_pure_opaque) / static_cast<double>(tot_ents),
        static_cast<unsigned long long>(s.entities_pure_opaque),
        100.0 * static_cast<double>(s.entities_mixed_mdi) / static_cast<double>(tot_ents),
        static_cast<unsigned long long>(s.entities_mixed_mdi),
        100.0 * static_cast<double>(s.entities_fallback) / static_cast<double>(tot_ents),
        static_cast<unsigned long long>(s.entities_fallback),
        static_cast<unsigned long long>(s.fb_reasons[1]),
        static_cast<unsigned long long>(s.fb_reasons[3]),
        static_cast<unsigned long long>(s.fb_reasons[4]),
        static_cast<unsigned long long>(s.fb_reasons[2]),
        static_cast<unsigned long long>(s.fb_reasons[5]),
        static_cast<unsigned long long>(s.fb_reasons[7]),
        static_cast<unsigned long long>(s.fb_reasons[8]),
        static_cast<unsigned long long>(fb_other),
        static_cast<unsigned long long>(s.entities_ready),
        100.0 * static_cast<double>(s.submeshes_opaque_mdi) / static_cast<double>(tot_subs),
        static_cast<unsigned long long>(s.submeshes_opaque_mdi),
        static_cast<unsigned long long>(s.submeshes_fallback),
        static_cast<unsigned long long>(s.submeshes_wind_or_skin),
        static_cast<unsigned long long>(s.rt_mixed_submeshes_skipped),
        static_cast<unsigned long long>(s.meshes_live),
        static_cast<unsigned long long>(s.meshes_dedup_hits), s.bucket_meshes[0], s.bucket_meshes[1],
        s.bucket_meshes[2], s.bucket_meshes[3],
        static_cast<unsigned long long>(s.instances_live),
        static_cast<unsigned long long>(s.draw_groups_interned),
        static_cast<double>(s.mega_ib_u16_used_bytes) / (1024.0 * 1024.0),
        static_cast<double>(s.mega_ib_u16_cap_bytes) / (1024.0 * 1024.0),
        static_cast<double>(s.mega_ib_u32_used_bytes) / (1024.0 * 1024.0),
        static_cast<double>(s.mega_ib_u32_cap_bytes) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(s.pending_writeback_defers),
        static_cast<unsigned long long>(s.unavailable_buf_drops),
        static_cast<unsigned long long>(s.mega_ib_oom),
        static_cast<unsigned long long>(s.retired_meshes),
        static_cast<unsigned long long>(s.retired_instances),
        static_cast<unsigned long long>(s.dup_entities_evicted),
        static_cast<unsigned long long>(s.reclaimed_u16_slices),
        static_cast<unsigned long long>(s.reclaimed_u32_slices));
}

void StaticMeshRegistry::MaybeLogPeriodicAudit() {
    const auto now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    constexpr u64 kIntervalNs = 5'000'000'000ULL; // 5 seconds
    if (last_audit_log_ns_ == 0u) {
        last_audit_log_ns_ = now_ns;
        return;
    }
    if (now_ns - last_audit_log_ns_ >= kIntervalNs) {
        last_audit_log_ns_ = now_ns;
        LogAuditSummary("5s");
    }
}

namespace {
std::mutex g_gbuf_mdi_bisect_mutex;
GbufMdiBisectInfo g_gbuf_mdi_bisect_info{};
GbufMdiBisectRangeSnapshot g_gbuf_mdi_bisect_range{};
std::vector<GbufMdiPinKey> g_gbuf_mdi_pins;
std::atomic<u32> g_gbuf_mdi_pin_count{0u};
} // namespace

void StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(const GbufMdiBisectInfo& info) noexcept {
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    g_gbuf_mdi_bisect_info = info;
}

GbufMdiBisectInfo StaticMeshRegistry::SnapshotGbufMdiBisectInfoGlobal() noexcept {
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    return g_gbuf_mdi_bisect_info;
}

void StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(GbufMdiBisectRangeSnapshot range) noexcept {
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    g_gbuf_mdi_bisect_range = std::move(range);
}

GbufMdiBisectRangeSnapshot StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal() noexcept {
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    return g_gbuf_mdi_bisect_range;
}

bool StaticMeshRegistry::PinGbufMdiDrawGlobal(const GbufMdiPinKey& key) noexcept {
    if (key.inst_id == 0xFFFFFFFFu || key.mesh_id == 0xFFFFFFFFu) {
        return false;
    }
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    for (const auto& existing : g_gbuf_mdi_pins) {
        if (existing == key) {
            return false;
        }
    }
    if (g_gbuf_mdi_pins.size() >= kMaxGbufMdiPinnedDraws) {
        return false;
    }
    g_gbuf_mdi_pins.push_back(key);
    g_gbuf_mdi_pin_count.store(static_cast<u32>(g_gbuf_mdi_pins.size()), std::memory_order_release);
    return true;
}

bool StaticMeshRegistry::UnpinGbufMdiDrawGlobal(u32 inst_id, u32 mesh_id) noexcept {
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    for (auto it = g_gbuf_mdi_pins.begin(); it != g_gbuf_mdi_pins.end(); ++it) {
        if (it->Matches(inst_id, mesh_id)) {
            g_gbuf_mdi_pins.erase(it);
            g_gbuf_mdi_pin_count.store(static_cast<u32>(g_gbuf_mdi_pins.size()),
                                       std::memory_order_release);
            return true;
        }
    }
    return false;
}

void StaticMeshRegistry::ClearGbufMdiPinsGlobal() noexcept {
    if (g_gbuf_mdi_pin_count.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    g_gbuf_mdi_pins.clear();
    g_gbuf_mdi_pin_count.store(0u, std::memory_order_release);
}

u32 StaticMeshRegistry::GetGbufMdiPinCountGlobal() noexcept {
    return g_gbuf_mdi_pin_count.load(std::memory_order_acquire);
}

std::vector<GbufMdiPinKey> StaticMeshRegistry::SnapshotGbufMdiPinsGlobal() noexcept {
    if (g_gbuf_mdi_pin_count.load(std::memory_order_acquire) == 0u) {
        return {};
    }
    std::scoped_lock lk{g_gbuf_mdi_bisect_mutex};
    return g_gbuf_mdi_pins;
}

void StaticMeshRegistry::SnapshotVisibleGbufInstances(
    const GpuGbufCullView& view, const u32* entity_states, u32 inst_count,
    std::vector<u32>& out_visible_inst_ids) const {
    out_visible_inst_ids.clear();
    if (!entity_states || inst_count == 0u || cpu_instances_.empty()) {
        return;
    }
    const u32 limit = std::min<u32>(inst_count, static_cast<u32>(cpu_instances_.size()));
    const u32 mesh_limit = static_cast<u32>(
        std::min(cpu_meshes_hot_.size(), cpu_meshes_cold_.size()));
    const u32 dg_limit = draw_groups_.HighWater();
    constexpr u16 kReqFlags = kMeshFlagAlive | kMeshFlagGBufEligible;
    const bool check_dg = (view.view_flags & kGbufCullFlagHasDrawGroup) != 0u;
    const bool use_gpu_lod = (view.view_flags & kGbufCullFlagGpuLod) != 0u;
    const float lod_cam[3] = {
        view.lod_cam_xyz_draw_scale[0],
        view.lod_cam_xyz_draw_scale[1],
        view.lod_cam_xyz_draw_scale[2],
    };

    out_visible_inst_ids.reserve(1024u);
    for (u32 inst_id = 0u; inst_id < limit; ++inst_id) {
        const auto& inst = cpu_instances_[inst_id];
        if ((inst.flags & kInstFlagActive) == 0u || inst.mesh_id >= mesh_limit ||
            inst.entity_slot >= kMaxStaticMeshEntities) {
            continue;
        }
        const u32 estate = entity_states[inst.entity_slot];
        if ((estate >> 8u) != inst.entity_gen || (estate & 4u) == 0u) {
            continue;
        }
        u32 chosen_lod = estate & 3u;
        if (use_gpu_lod && inst.entity_slot < cpu_entity_lod_.size()) {
            chosen_lod = EvaluateGpuLodAndDistCullCpu(
                cpu_entity_lod_[inst.entity_slot], estate, lod_cam, view.cam_dist_scale,
                view.global_lod_bias, view.lod_dist_scale, view.lod_cam_xyz_draw_scale[3]);
            if (chosen_lod == kGpuLodDistCulled) {
                continue;
            }
        }
        if (chosen_lod != inst.lod_level) {
            continue;
        }
        const u64 masked = inst.draw_mask64 & view.vis_mask64;
        if (static_cast<u32>(masked) == 0u || static_cast<u32>(masked >> 32u) == 0u) {
            continue;
        }
        if (check_dg && inst.draw_group_slot != 0u && inst.draw_group_slot < dg_limit) {
            const auto& dg = draw_groups_.At(inst.draw_group_slot);
            u32 any_bit = 0u;
            for (u32 w = 0u; w < 8u; ++w) {
                any_bit |= (dg.words[w] & view.active_draw_group[w]);
            }
            if (any_bit == 0u) {
                continue;
            }
        }
        bool culled = false;
        for (u32 p = 0u; p < 6u; ++p) {
            const float nx = view.frustum_planes[p][0];
            const float ny = view.frustum_planes[p][1];
            const float nz = view.frustum_planes[p][2];
            const float nw = view.frustum_planes[p][3];
            const float vx = (nx >= 0.0f) ? inst.aabb_max[0] : inst.aabb_min[0];
            const float vy = (ny >= 0.0f) ? inst.aabb_max[1] : inst.aabb_min[1];
            const float vz = (nz >= 0.0f) ? inst.aabb_max[2] : inst.aabb_min[2];
            if (nx * vx + ny * vy + nz * vz + nw < 0.0f) {
                culled = true;
                break;
            }
        }
        if (culled) {
            continue;
        }
        const auto& mesh = cpu_meshes_hot_[inst.mesh_id];
        if ((mesh.flags & kReqFlags) != kReqFlags || mesh.chunk_gen != inst.chunk_gen ||
            mesh.index_count < 3u) {
            continue;
        }
        const auto& cold = cpu_meshes_cold_[inst.mesh_id];
        const u32 pso_bkt = cold.pso_bucket_id;
        if (pso_bkt < 1u || pso_bkt > 4u || cold.material_id == 0u ||
            cold.chunk_gen != inst.chunk_gen) {
            continue;
        }
        if (((view.bucket_enable_mask >> pso_bkt) & 1u) == 0u) {
            continue;
        }
        out_visible_inst_ids.push_back(inst_id);
    }
}

GbufMdiBisectInfo StaticMeshRegistry::BuildGbufMdiBisectInfo(
    u32 selected_ordinal, u32 inst_id, u32 total_visible, const u32* entity_states,
    const u8* live_mat_srcs, u32 live_mat_count, u32 lset_ucnt,
    const BindlessRegistry& bindless, VideoCore::TextureCache* texture_cache) const noexcept {
    GbufMdiBisectInfo info{};
    info.total_visible = total_visible;
    info.selected_ordinal = selected_ordinal;
    info.inst_id = inst_id;
    info.lset_ucnt = lset_ucnt;
    if (inst_id >= cpu_instances_.size()) {
        return info;
    }
    const auto& inst = cpu_instances_[inst_id];
    if (inst.mesh_id >= cpu_meshes_hot_.size() || inst.mesh_id >= cpu_meshes_cold_.size()) {
        return info;
    }
    const auto& mesh = cpu_meshes_hot_[inst.mesh_id];
    const auto& cold = cpu_meshes_cold_[inst.mesh_id];
    info.valid = true;
    info.entity_slot = inst.entity_slot;
    info.mesh_id = inst.mesh_id;
    info.pso_bucket = cold.pso_bucket_id;
    info.index_count = mesh.index_count;
    info.mat_id = cold.material_id;
    info.flver_mat_flags = cold.flver_mat_flags;
    info.mesh_chunk_gen = mesh.chunk_gen;
    info.inst_chunk_gen = inst.chunk_gen;
    info.inst_flags = inst.flags;
    info.inst_lod = static_cast<u8>(inst.lod_level & 0xFFu);
    info.first_index = cold.ib_first_idx_orig;
    info.vertex_offset = mesh.vertex_offset;
    info.vb_stride = static_cast<u16>(mesh.vb_stride & 0xFFFFu);
    if (inst.mesh_id < mesh_meta_.size()) {
        const auto& mm = mesh_meta_[inst.mesh_id];
        info.mesh_alive = mm.alive;
        info.mesh_ref_count = mm.ref_count;
        info.mesh_meta_mat_id = mm.material_id;
        info.vb_va = mm.key.vb_va;
        info.ib_va = mm.key.ib_va;
        info.mat_key_hash = mm.key.mat_key_hash;
        info.is_u32_index = mm.is_u32;
    }
    if (entity_states && inst.entity_slot < kMaxStaticMeshEntities) {
        const u32 packed_mid = entity_states[kMaxStaticMeshEntities + (inst.entity_slot >> 2u)];
        info.live_mat_id_u8 = (packed_mid >> ((inst.entity_slot & 3u) * 8u)) & 0xFFu;
    }
    if (live_mat_srcs && inst.entity_slot < live_mat_count) {
        info.lset_src = live_mat_srcs[inst.entity_slot] & 3u;
    }
    if (inst.entity_slot < cpu_entity_gbuf_cold_.size()) {
        const auto& ecold = cpu_entity_gbuf_cold_[inst.entity_slot];
        info.static_mat_id_u8 = ecold.mat_id_u8;
        info.is_pure_gbuf = (ecold.flags & kEntityGbufFlagPureStep32) != 0u;
        info.in_rt_gbuf_tbl = (ecold.flags & kEntityGbufFlagInRtGbufTable) != 0u;
        info.dol1_slot = ecold.dol1_slot;
        info.dol2_slot = ecold.dol2_slot;
    }

    const auto fill_tex = [&](u16 slot, const BindlessTexSlotMeta& m, u64 key_va, bool ksrgb,
                              u16 lk_slot, u32 lk_depth) noexcept -> GbufMdiBisectTexInfo {
        GbufMdiBisectTexInfo t{};
        t.slot = slot;
        t.guest_va = (m.guest_addr != 0u) ? m.guest_addr : key_va;
        t.width = m.width;
        t.height = m.height;
        t.vk_format = m.vk_format;
        t.is_srgb = m.is_srgb;
        t.is_gpu_rt = m.is_gpu_rt;
        t.live = m.live;
        t.lookup_slot = lk_slot;
        t.lookup_depth = static_cast<u16>(std::min<u32>(lk_depth, 65535u));
        if (texture_cache && t.guest_va != 0u) {
            const bool eff_srgb = (m.guest_addr != 0u) ? (m.is_srgb != 0u) : ksrgb;
            const auto diag = texture_cache->InspectDirectAssetForBindlessDiag(
                t.guest_va, eff_srgb, m.vk_view_handle);
            t.cache_overlaps = static_cast<u16>(std::min<u32>(diag.overlap_count, 65535u));
            t.same_backing = diag.query_view_same_backing ? 1u : 0u;
            if (diag.found && diag.vk_view_handle != 0u && m.vk_view_handle != 0u) {
                t.view_match = (diag.vk_view_handle == m.vk_view_handle) ? 1u : 0u;
            } else {
                t.view_match = 2u;
            }
        }
        return t;
    };

    const auto minsp = bindless.InspectMaterialSlots(cold.material_id);
    info.mat_live = minsp.valid;
    info.mat_dirty = minsp.material_dirty_pending;
    info.mat_slot_state = minsp.slot_state;
    info.mat_ref_count = minsp.ref_count;
    if (minsp.valid) {
        info.alpha_cutoff = minsp.entry.alpha_cutoff;
        info.dither_scale = minsp.entry.extra_params[3];
        std::memcpy(info.albedo_scale, minsp.entry.albedo_scale, 16u);
        std::memcpy(info.spec_rough, minsp.entry.spec_rough_params, 16u);
        std::memcpy(info.uv_scale01, minsp.entry.uv_scale01, 16u);
        static constexpr std::array<u32, 9> kMap = {
            kMatTexDiffuse0, kMatTexNormal0, kMatTexSpec0,
            kMatTexShininess0, kMatTexDiffuse1, kMatTexNormal1,
            kMatTexSpec1, kMatTexShininess1, kMatTexBlendMask,
        };
        for (u32 i = 0u; i < 9u; ++i) {
            const u32 ti = kMap[i];
            const bool ksrgb = ((minsp.key.tex_srgb_mask >> ti) & 1u) != 0u;
            info.mat_tex[i] = fill_tex(minsp.entry.tex_slots[ti], minsp.slot_meta[ti],
                                       minsp.key.tex_guest_addrs[ti], ksrgb,
                                       minsp.lookup_active_slot[ti], minsp.lookup_depth[ti]);
        }
        const u16 eff_dol1 = (info.dol1_slot != 0xFFFFu)
                                 ? info.dol1_slot
                                 : minsp.entry.tex_slots[kMatTexLightmapDol1];
        const u16 eff_dol2 = (info.dol2_slot != 0xFFFFu)
                                 ? info.dol2_slot
                                 : minsp.entry.tex_slots[kMatTexLightmapDol2];
        const auto m_dol1 = bindless.InspectTextureSlot(eff_dol1);
        const auto m_dol2 = bindless.InspectTextureSlot(eff_dol2);
        const u64 d1_va = (m_dol1.guest_addr != 0u) ? m_dol1.guest_addr
                                                    : minsp.key.tex_guest_addrs[kMatTexLightmapDol1];
        const u64 d2_va = (m_dol2.guest_addr != 0u) ? m_dol2.guest_addr
                                                    : minsp.key.tex_guest_addrs[kMatTexLightmapDol2];
        const auto lk1 = bindless.InspectTextureLookup(d1_va, m_dol1.is_srgb != 0u);
        const auto lk2 = bindless.InspectTextureLookup(d2_va, m_dol2.is_srgb != 0u);
        info.dol1_tex = fill_tex(eff_dol1, m_dol1, d1_va, m_dol1.is_srgb != 0u, lk1.active_slot,
                                 lk1.lookup_depth);
        info.dol2_tex = fill_tex(eff_dol2, m_dol2, d2_va, m_dol2.is_srgb != 0u, lk2.active_slot,
                                 lk2.lookup_depth);
    } else {
        std::memcpy(info.albedo_scale, minsp.entry.albedo_scale, 16u);
        std::memcpy(info.spec_rough, minsp.entry.spec_rough_params, 16u);
        std::memcpy(info.uv_scale01, minsp.entry.uv_scale01, 16u);
        if (info.dol1_slot != 0xFFFFu) {
            const auto m1 = bindless.InspectTextureSlot(info.dol1_slot);
            const auto lk1 = bindless.InspectTextureLookup(m1.guest_addr, m1.is_srgb != 0u);
            info.dol1_tex = fill_tex(info.dol1_slot, m1, 0u, m1.is_srgb != 0u, lk1.active_slot,
                                     lk1.lookup_depth);
        }
        if (info.dol2_slot != 0xFFFFu) {
            const auto m2 = bindless.InspectTextureSlot(info.dol2_slot);
            const auto lk2 = bindless.InspectTextureLookup(m2.guest_addr, m2.is_srgb != 0u);
            info.dol2_tex = fill_tex(info.dol2_slot, m2, 0u, m2.is_srgb != 0u, lk2.active_slot,
                                     lk2.lookup_depth);
        }
    }
    return info;
}

} // namespace Vulkan
