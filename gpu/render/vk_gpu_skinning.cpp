// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 (v1.3.8): GPU Compute Skinning + Dynamic/Skinned MDI — Phase A (`VkGpuSkinningPass`).

#include "render/vk_gpu_skinning.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

#include "bbgpu/shaders/gpu_skinning_comp.h"
#include "buffers/buffer_cache.h"
#include "buffers/direct_buffers.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_portrait_remaster.h"
#include "shim/bbport_settings.h"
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
constexpr std::size_t kModelResVbTableOffset = 0x170u;
constexpr std::size_t kModelResLayoutCountOffset = 0x190u;
constexpr std::size_t kModelResLayoutTableOffset = 0x198u;
constexpr std::size_t kModelResIsGlobalBoneOffset = 0x200u;
constexpr std::size_t kModelResMatTableOffset = 0x220u;
constexpr std::size_t kModelResMatTableEndOffset = 0x228u;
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
constexpr std::size_t kMeshEntryNumVbsOffset = 0x2au;
constexpr std::size_t kMeshEntryVbIdxArrOffset = 0x38u;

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

std::atomic<bool> g_gpu_skinning_enabled{false};
std::atomic<u8> g_gpu_skinning_mode{static_cast<u8>(GpuSkinningMode::Off)};
std::atomic<u32> g_gpu_skinning_max_tasks{2'048u};
std::atomic<u32> g_gpu_skinning_max_bones{16'384u};

std::mutex g_skin_telem_mutex;
GpuSkinningGlobalTelemetry g_skin_telem{};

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

struct Cpu1StagingState {
    std::mutex mutex;
    std::unordered_set<ModelPairKey, ModelPairKeyHash> seen_models;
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

} // namespace

bool GpuSkinningEnabledGlobal() noexcept {
    return g_gpu_skinning_enabled.load(std::memory_order_relaxed);
}

GpuSkinningMode GetGpuSkinningMode() noexcept {
    return static_cast<GpuSkinningMode>(g_gpu_skinning_mode.load(std::memory_order_relaxed));
}

void CollectGpuSkinningModelGlobal(const void* entity_id, const u8* model_res,
                                   const u8* skin_cache, const void* custom_hook,
                                   u64 cloth_hook_vtbl, u64 disp_lo, u64 disp_hi, u32 pass_id,
                                   u64 ge_image_base) noexcept {
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return;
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

    // Collect across Main Scene (`0x3e`) and Shadow passes (`1..0x34`) so characters casting shadows
    // from off-camera are also skinned once before shadows + G-Buffer run.
    if (pass_id != 0x3eu && (pass_id < 1u || pass_id > 0x34u)) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_pass;
        }
        return;
    }
    if (!IsSaneGuestPtr(entity_id) || !IsSaneGuestPtr(model_res)) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_null_res;
        }
        return;
    }
    if (model_res[kModelResGpuReadyOffset] == 0u) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_not_ready;
        }
        return;
    }

    // Lock-free fast-reject #1: models without a skin_cache or with bone_count <= 0 exit in ~10 ns.
    const s32 pre_bone_count = *reinterpret_cast<const s32*>(model_res + kModelResBoneCountOffset);
    if (!IsSaneGuestPtr(skin_cache) || pre_bone_count <= 0) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_no_bones;
        }
        return;
    }

    const s32 mesh_count = *reinterpret_cast<const s32*>(model_res + kModelResMeshCountOffset);
    if (mesh_count <= 0 || mesh_count > 512) {
        return;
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
        return;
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
        if ((*reinterpret_cast<const u16*>(me + kMeshEntryLodMaskOffset) & 0x7u) == 0u) {
            if (is_audit && pre_bone_count > 1) ++loc_rej_lod;
            continue;
        }
        const bool me_is_skinned =
            (me[kMeshEntryHasInvBindOffset] != 0u) ||
            (*reinterpret_cast<const u16*>(me + kMeshEntryPaletteCountOffset) != 0u);
        if (!me_is_skinned) {
            if (is_audit && pre_bone_count > 1) {
                ++loc_rej_nodyn;
                // Audit sanity check: verify no visible multi-bone submesh with `me[0x04]==0 &&
                // palCnt==0` secretly carries BoneIndices + BoneWeights in its vertex layout.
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
        if (is_audit && (loc_rej_f1 || loc_rej_lod || loc_rej_nodyn || loc_rej_disp || loc_bw_no_dyn)) {
            std::scoped_lock alk(g_audit_cov.mutex);
            g_audit_cov.rej_flags1 += loc_rej_f1;
            g_audit_cov.rej_lod += loc_rej_lod;
            g_audit_cov.rej_not_skinned += loc_rej_nodyn;
            g_audit_cov.rej_disp += loc_rej_disp;
            g_audit_cov.audit_bw_no_dyn += loc_bw_no_dyn;
        }
        return;
    }

    const ModelPairKey pair_key{
        reinterpret_cast<u64>(entity_id),
        reinterpret_cast<u64>(model_res),
    };

    std::scoped_lock lk(g_cpu1_stage.mutex);
    if (!g_cpu1_stage.seen_models.emplace(pair_key).second) {
        if (is_audit) {
            std::scoped_lock alk(g_audit_cov.mutex);
            ++g_audit_cov.rej_dup_model;
        }
        return; // Already collected this exact entity/part during an earlier pass this frame!
    }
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

    const u32 max_tasks = g_gpu_skinning_max_tasks.load(std::memory_order_relaxed);
    const u32 max_bones = g_gpu_skinning_max_bones.load(std::memory_order_relaxed);

    // Class-agnostic compatibility guards derived strictly from `emit_params + 0x20` (`custom_hook`):
    //   - `hook_vtbl == ResolveVma(0x52f54b0)`: Havok/XPBD Cloth `p40` -> strictly per-submesh check.
    //   - `hook_vtbl != ResolveVma(0x52f54b0)`: ChrMake/FaceGen `p498` or custom deform -> fallback.
    //   - Plus `IsChrMakePreviewActive()` and per-VB mutable flag `vbGpuObj[0x40] != 0`.
    const GpuSkinCustomHookInfo hook_info = ClassifyGpuSkinCustomHook(
        custom_hook, cloth_hook_vtbl, [](const void* p) noexcept { return IsSaneGuestPtr(p); });
    const GpuSkinClothVbProvider cloth_provider = hook_info.cloth_provider;
    const bool model_chrmake_morph =
        (hook_info.kind == GpuSkinCustomHookKind::OtherDeform) ||
        BbPortraitRemaster::IsChrMakePreviewActive();

    // All Bloodborne `chr/`+`parts/` skinned models use unified global bones (`model_res[0x200] != 0`),
    // whose finalized `bone * inv_bind` matrices are already in-sync in `skin_cache`'s `shadow_buf`
    // (`*(skin_cache + cur_slot * 8 + 0x20)`, verified `diff_bones=0/150` on live run `120be1f`).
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
            const s32 cur_slot = *reinterpret_cast<const s32*>(skin_cache + kSkinCacheCurSlotOffset);
            const s32 ring_cap = *reinterpret_cast<const s32*>(skin_cache + kSkinCacheRingCapOffset);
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
    u64 loc_nb_ng = 0u, loc_nb_nsh = 0u, loc_nb_oth = 0u;

    for (s32 m = 0; m < mesh_count; ++m) {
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

        ++g_cpu1_stage.snap.total_skinned_submeshes;

        // Guard 1: Per-submesh Havok / XPBD Cloth (`0xfd4710`: `cloth_begin[group_sub_idx] != nullptr`).
        const u16 group_sub_idx = *reinterpret_cast<const u16*>(me + kMeshEntryGroupSubIdxOffset);
        if (cloth_provider.IsSubmeshCloth(group_sub_idx)) {
            ++g_cpu1_stage.snap.fb_xpbd_cloth;
            continue;
        }
        // Guard 2: ChrMake / FaceGen morph targets (non-cloth stream hook or active ChrMake preview).
        if (model_chrmake_morph) {
            ++g_cpu1_stage.snap.fb_chrmake_morph;
            continue;
        }

        const u16 num_vbs = *reinterpret_cast<const u16*>(me + kMeshEntryNumVbsOffset);
        const s32* vb_idx_arr =
            *reinterpret_cast<const s32* const*>(me + kMeshEntryVbIdxArrOffset);
        if (num_vbs == 0u || num_vbs > 2u || !IsSaneGuestPtr(vb_idx_arr) || vb_idx_arr[0] < 0) {
            ++g_cpu1_stage.snap.fb_unsupported_vfmt;
            if (is_audit) {
                LogAuditUnsupportedVfmt(model_res, m, "bad_num_vbs", num_vbs, 0u, 0u, false, 0u, 0u,
                                        layout_table, layout_count);
            }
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
        if (!IsSaneGuestPtr(vb0_gpu_obj) || vb0_vert_cnt == 0u) {
            ++g_cpu1_stage.snap.fb_unsupported_vfmt;
            if (is_audit) {
                LogAuditUnsupportedVfmt(model_res, m, "bad_vb0_obj", num_vbs, vb0_layout_idx,
                                        vb0_stride, false, 0u, 0u, layout_table, layout_count);
            }
            continue;
        }
        // Guard 2b: mutable/dynamic vertex buffer (`FaceGenMeshJob::UploadVb` `0x1449190`).
        if (vb0_gpu_obj[kRefBufIsMutableVbOffset] != 0u) {
            ++g_cpu1_stage.snap.fb_chrmake_morph;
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
        u64 vb1_va = 0u;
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
            if (!IsSaneGuestPtr(vb1_gpu_obj) || vb1_vert_cnt == 0u) {
                ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                if (is_audit) {
                    LogAuditUnsupportedVfmt(model_res, m, "bad_vb1_obj", num_vbs, vb0_layout_idx,
                                            vb0_stride, true, vb1_layout_idx, vb1_stride,
                                            layout_table, layout_count);
                }
                continue;
            }
            if (vb1_gpu_obj[kRefBufIsMutableVbOffset] != 0u) {
                ++g_cpu1_stage.snap.fb_chrmake_morph;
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
                ++g_cpu1_stage.snap.fb_unsupported_vfmt;
                if (is_audit) {
                    LogAuditUnsupportedVfmt(model_res, m, "bad_vb1_span", num_vbs, vb0_layout_idx,
                                            vb0_stride, true, vb1_layout_idx, vb1_stride,
                                            layout_table, layout_count);
                }
                continue;
            }
            vb1_va = vb1_gpu_base + vb1_folded_off;
            vb1_bytes = static_cast<u32>(span1);
        }

        const u32 eff_vert_cnt = has_vb1 ? std::min(vb0_vert_cnt, vb1_vert_cnt) : vb0_vert_cnt;
        const u64 span0 = static_cast<u64>(eff_vert_cnt) * static_cast<u64>(vb0_stride);
        if (vb0_gpu_base == 0ULL || span0 == 0ULL || vb0_folded_off + span0 > vb0_req_size) {
            ++g_cpu1_stage.snap.fb_unsupported_vfmt;
            if (is_audit) {
                LogAuditUnsupportedVfmt(model_res, m, "bad_vb0_span", num_vbs, vb0_layout_idx,
                                        vb0_stride, has_vb1, vb1_layout_idx, vb1_stride,
                                        layout_table, layout_count);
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
                LogAuditUnsupportedVfmt(model_res, m, "layout_mismatch", num_vbs, vb0_layout_idx,
                                        vb0_stride, has_vb1, vb1_layout_idx, vb1_stride,
                                        layout_table, layout_count);
            }
            continue;
        }

        if (g_cpu1_stage.snap.tasks.size() >= max_tasks) {
            ++g_cpu1_stage.snap.fb_over_budget;
            continue;
        }

        // Resolve finalized 3x4 bone palette from `skin_cache` `shadow_buf` (deduplicated per entity).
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
            g_cpu1_stage.snap.bones.resize(base_idx + bcnt);
            std::memcpy(g_cpu1_stage.snap.bones.data() + base_idx, shadow_buf_bones,
                        static_cast<std::size_t>(bcnt) * sizeof(GpuSkinBone3x4));
            task_bone_base = base_idx;
            task_bone_count = bcnt;
            cached_global_bones_valid = true;
            cached_global_bone_base = base_idx;
            cached_global_bone_count = bcnt;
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

        g_cpu1_stage.snap.tasks.push_back(cpu_task);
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

    if (is_audit && (loc_nb_ng || loc_nb_nsh || loc_nb_oth)) {
        std::scoped_lock alk(g_audit_cov.mutex);
        g_audit_cov.nb_not_global += loc_nb_ng;
        g_audit_cov.nb_null_shadow += loc_nb_nsh;
        g_audit_cov.nb_other += loc_nb_oth;
    }
}

u64 SealGpuSkinningFrameGlobal() noexcept {
    if (!GpuSkinningEnabledGlobal()) [[likely]] {
        return 0ULL;
    }
    GpuSkinningCpuSnapshot sealed{};
    {
        std::scoped_lock lk(g_cpu1_stage.mutex);
        sealed = std::move(g_cpu1_stage.snap);
        g_cpu1_stage.snap = GpuSkinningCpuSnapshot{};
        g_cpu1_stage.seen_models.clear();
    }
    if (GetGpuSkinningMode() == GpuSkinningMode::Audit) {
        std::scoped_lock alk(g_audit_cov.mutex);
        g_audit_cov.seen_res_prev = std::move(g_audit_cov.seen_res_last);
        g_audit_cov.seen_res_last = std::move(g_audit_cov.seen_res_cur);
        g_audit_cov.seen_res_cur.clear();
    }
    return g_skin_seq_ring.Publish(std::move(sealed));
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

VkGpuSkinningPass::VkGpuSkinningPass(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const GpuSkinningMode requested = ParseGpuSkinningModeEnv();
    const bool tight_vram = instance.IsTightVramDevice();
    pool_ = ComputeGpuSkinningPoolProfile(tight_vram);

    if (requested == GpuSkinningMode::Off) {
        mode_ = GpuSkinningMode::Off;
        g_gpu_skinning_enabled.store(false, std::memory_order_release);
        g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
        PublishTelemetry();
        return;
    }

    if (!instance.IsGpuDrivenMdiSupported()) {
        std::fprintf(stderr,
                     "[VkGpuSkinning] GPU-Driven MDI/BDA unsupported on this device -> fallback Off\n");
        mode_ = GpuSkinningMode::Off;
        g_gpu_skinning_enabled.store(false, std::memory_order_release);
        g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
        PublishTelemetry();
        return;
    }

    mode_ = requested;
    slot_allocator_.Reset(pool_.max_vertices, pool_.retire_grace_frames);
    if (mode_ == GpuSkinningMode::Audit) {
        std::scoped_lock alk(g_audit_cov.mutex);
        g_audit_cov.ResetAll();
    }
    g_gpu_skinning_max_tasks.store(pool_.max_tasks, std::memory_order_release);
    g_gpu_skinning_max_bones.store(pool_.max_bones, std::memory_order_release);
    g_gpu_skinning_mode.store(static_cast<u8>(mode_), std::memory_order_release);
    g_gpu_skinning_enabled.store(true, std::memory_order_release);
    PublishTelemetry();

    std::fprintf(stderr,
                 "[VkGpuSkinning] initialized (mode=%s, profile=%s, max_verts=%u, max_tasks=%u, "
                 "max_bones=%u, vram=%.1f MiB [pingpong=%.1f MiB DeviceLocal, ring=%.1f MiB "
                 "Stream], Phase A dry-run — legacy draws untouched)\n",
                 ModeToString(mode_), pool_.tight_vram ? "compact(<=6.5GiB)" : "full",
                 pool_.max_vertices, pool_.max_tasks, pool_.max_bones,
                 static_cast<double>(pool_.TotalBudgetBytes()) / (1024.0 * 1024.0),
                 static_cast<double>(pool_.PingPongVramBytes()) / (1024.0 * 1024.0),
                 static_cast<double>(pool_.StreamRingBytes()) / (1024.0 * 1024.0));
}

VkGpuSkinningPass::~VkGpuSkinningPass() {
    g_gpu_skinning_enabled.store(false, std::memory_order_release);
    g_gpu_skinning_mode.store(static_cast<u8>(GpuSkinningMode::Off), std::memory_order_release);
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
    }

    if (gpu_ready_) {
        scheduler.Finish();
    }
    audit_src1_rb_buf_.reset();
    audit_src0_rb_buf_.reset();
    audit_verify_rb_buf_.reset();
    for (auto& slot : ring_) {
        slot.tasks_buf.reset();
        slot.bones_buf.reset();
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
    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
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
    compute_pipeline_ = Check(dev.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = mod,
                          .pName = "main"},
                .layout = *pipe_layout_,
            }));
    dev.destroyShaderModule(mod);

    const u64 vb_bank_bytes = static_cast<u64>(pool_.max_vertices) * sizeof(GpuSkinnedVertex);
    vb_pool_[0] = std::make_unique<VideoCore::Buffer>(
        instance, 0, vb_bank_bytes, VideoCore::MemoryType::DeviceLocal, "GpuSkinnedVbBank0");
    vb_pool_[1] = std::make_unique<VideoCore::Buffer>(
        instance, 0, vb_bank_bytes, VideoCore::MemoryType::DeviceLocal, "GpuSkinnedVbBank1");

    const u64 tasks_bytes = static_cast<u64>(pool_.max_tasks) * sizeof(GpuSkinDispatchTask);
    const u64 bones_bytes = static_cast<u64>(pool_.max_bones) * sizeof(GpuSkinBone3x4);
    const u64 stats_bytes = sizeof(GpuSkinStatsGpu);

    for (u32 i = 0u; i < kGpuSkinningFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.tasks_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, tasks_bytes, VideoCore::MemoryType::Stream, "GpuSkinTasksSSBO");
        slot.bones_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, bones_bytes, VideoCore::MemoryType::Stream, "GpuSkinBonesSSBO");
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
    const GpuSkinningCpuSnapshot& snap = *opt_snap;

    // Accumulate CPU-1 coverage & fallback telemetry even on empty frames.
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

    ++skin_frame_idx_;
    curr_bank_ = static_cast<u32>(skin_frame_idx_ & 1ULL);

    if (snap.tasks.empty() || snap.bones.empty()) {
        ++stats_.empty_frames;
        slot_allocator_.RetireStale(skin_frame_idx_);
        PublishTelemetry();
        MaybeLogPeriodicStats(SteadyNowNs());
        return false;
    }

    if (!EnsureGpuResources()) {
        return false;
    }

    if (direct_buffers.HasPendingWritebacks()) {
        direct_buffers.FlushPendingWritebacks();
    }

    struct ResolvedSrcVb {
        vk::Buffer handle{VK_NULL_HANDLE};
        u64 offset{0u};
        u64 bda{0u};
    };
    auto resolve_guest_vb = [&](u64 va, u32 bytes) -> ResolvedSrcVb {
        ResolvedSrcVb out{};
        if (va == 0ULL || bytes == 0u) {
            return out;
        }
        VideoCore::DirectBuffers::StaticDeviceBufInfo info{};
        if (direct_buffers.TryResolveStaticDeviceBuffer(va, bytes, info) ==
                VideoCore::DirectBuffers::StaticDeviceBufResult::Resolved &&
            info.handle && info.device_address != 0u) {
            out.handle = info.handle;
            out.offset = info.offset;
            out.bda = static_cast<u64>(info.device_address);
            return out;
        }
        auto [buf, offset] = buffer_cache.ObtainBuffer(va, bytes, /*is_written=*/false);
        if (buf && buf->Handle() && buf->buffer.bda_addr != 0u) {
            out.handle = buf->Handle();
            out.offset = offset;
            out.bda = static_cast<u64>(buf->buffer.bda_addr) + offset;
            return out;
        }
        return out;
    };

    // Resolve guest VB BDAs and acquire deterministic curr/prev vertex slots.
    std::vector<GpuSkinDispatchTask> gpu_tasks;
    gpu_tasks.reserve(std::min<std::size_t>(snap.tasks.size(), pool_.max_tasks));

    u32 total_verts = 0u;
    u32 frame_prev_valid = 0u;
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

    for (u32 i = 0u; i < static_cast<u32>(snap.tasks.size()); ++i) {
        if (gpu_tasks.size() >= pool_.max_tasks) {
            ++frame_over_budget;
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

        const auto acq = slot_allocator_.Acquire(ct.key, skin_frame_idx_);
        if (!acq.ok) {
            ++frame_over_budget;
            continue;
        }
        if (acq.prev_valid) {
            ++frame_prev_valid;
        }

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
                verify_gpu_task_idx = static_cast<s32>(gpu_tasks.size());
                verify_src0 = r0;
                verify_src1 = r1;
            }
        }
        gpu_tasks.push_back(dt);
        total_verts += ct.key.vertex_count;
    }

    // Retire unseen character/part slots after grace period (0 VRAM leaks on warp/despawn).
    slot_allocator_.RetireStale(skin_frame_idx_);

    stats_.fb_unresolved_vb += frame_unresolved_vb;
    stats_.fb_over_budget += frame_over_budget;
    stats_.covered_submeshes += gpu_tasks.size();
    stats_.prev_valid_submeshes += frame_prev_valid;

    if (gpu_tasks.empty() || total_verts == 0u) {
        ++stats_.empty_frames;
        PublishTelemetry();
        MaybeLogPeriodicStats(SteadyNowNs());
        return false;
    }

    const u32 upload_bones =
        std::min<u32>(static_cast<u32>(snap.bones.size()), pool_.max_bones);
    const u32 upload_tasks = static_cast<u32>(gpu_tasks.size());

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
    std::memcpy(slot.tasks_buf->mapped_data.data(), gpu_tasks.data(), tasks_bytes);
    slot.tasks_buf->Flush(0u, tasks_bytes);
    std::memcpy(slot.bones_buf->mapped_data.data(), snap.bones.data(), bones_bytes);
    slot.bones_buf->Flush(0u, bones_bytes);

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

    scheduler.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A730D01ULL, [] { return std::string{"GpuSkinning:Compute [VULKAN-NATIVE]"}; });
    }

    const vk::Buffer tasks_h = slot.tasks_buf->Handle();
    const vk::Buffer bones_h = slot.bones_buf->Handle();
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
    const u32 groups_x =
        (total_verts + kGpuSkinningWorkgroupSize - 1u) / kGpuSkinningWorkgroupSize;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (need_rb_copy) {
            cmdbuf.fillBuffer(stats_dev_h, 0u, sizeof(GpuSkinStatsGpu), 0u);
        }

        // Pre-compute Sync2 barrier: guarantees any prior-frame read of `vb_pool_[curr_bank_]`
        // (or `fillBuffer` on `stats_dev_h`) completes before `gpu_skinning.comp` writes.
        const vk::MemoryBarrier2 pre_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer |
                            vk::PipelineStageFlagBits2::eVertexAttributeInput |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eVertexAttributeRead |
                             vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &pre_barrier,
        });

        const std::array<vk::DescriptorBufferInfo, 4> buf_infos{{
            {tasks_h, 0u, VK_WHOLE_SIZE},
            {bones_h, 0u, VK_WHOLE_SIZE},
            {dst_vb_h, 0u, VK_WHOLE_SIZE},
            {stats_dev_h, 0u, sizeof(GpuSkinStatsGpu)},
        }};
        std::array<vk::WriteDescriptorSet, 4> writes{};
        for (u32 b = 0u; b < 4u; ++b) {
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

        // Post-compute Sync2 barrier: makes `curr_skinned_vb` visible to Shadows, G-Buffer,
        // Character MV, compute passes, and optional HostCached audit readback.
        const bool any_copy = need_rb_copy || do_verify_copy;
        const vk::MemoryBarrier2 post_compute{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexAttributeInput |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            (any_copy ? vk::PipelineStageFlagBits2::eTransfer
                                      : vk::PipelineStageFlagBits2::eNone),
            .dstAccessMask = vk::AccessFlagBits2::eVertexAttributeRead |
                             vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderStorageRead |
                             (any_copy ? vk::AccessFlagBits2::eTransferRead
                                       : vk::AccessFlagBits2::eNone),
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_compute,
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

GpuSkinningGlobalTelemetry VkGpuSkinningPass::SnapshotTelemetryGlobal() noexcept {
    std::scoped_lock lk(g_skin_telem_mutex);
    return g_skin_telem;
}

void VkGpuSkinningPass::PublishTelemetry() const noexcept {
    std::scoped_lock lk(g_skin_telem_mutex);
    g_skin_telem.mode = mode_;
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
    g_skin_telem.used_verts = slot_allocator_.UsedVertices();
    g_skin_telem.max_verts = pool_.max_vertices;
    g_skin_telem.active_slots = slot_allocator_.ActiveSlotCount();
}

void VkGpuSkinningPass::MaybeLogPeriodicStats(u64 now_ns) {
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
        "fb(xpbd=%llu chrmake=%llu vfmt=%llu bone=%llu budget=%llu unres_vb=%llu) | "
        "pool=%.2f/%.1f MiB (slots=%u alloc=%llu ret=%llu) | "
        "gpu_rb(t=%u v=%u oob=%u zw=%u) | seq_sync=%llu/%llu drop=%llu ring_waits=%llu\n",
        static_cast<unsigned long long>(stats_.frames_dispatched),
        static_cast<unsigned long long>(stats_.empty_frames),
        static_cast<unsigned long long>(stats_.covered_submeshes),
        static_cast<unsigned long long>(stats_.total_submeshes), cov_pct, prev_pct, avg_models,
        avg_verts, avg_bones, static_cast<unsigned long long>(stats_.single_stream_tasks),
        static_cast<unsigned long long>(stats_.dual_stream_tasks),
        static_cast<unsigned long long>(stats_.u16_bone_idx_tasks),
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
        static_cast<unsigned long long>(stats_.ring_waits));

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
