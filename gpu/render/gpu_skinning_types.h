// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 (v1.3.8): GPU Compute Skinning + Dynamic/Skinned MDI — Pure C++20 ABI, Pool Profile,
// Deterministic Curr/Prev Slot Manager, Seq-Sync Ring, and 1:1 CPU Skinning Reference.
//
// Zero Vulkan headers so unit tests and `dantelion_gx` / `gpu` code can share exact binary layouts.
//
// Sealed Bloodborne FLVER2 Skinned Vertex Contract (verified across all 1,435 `chr/`+`parts/`
// archives = 1,551 FLVERs, 6,947 skinned meshes, and `eboot.bin` `sub_e4faa0` table at 0x472ea80):
//   - Bone count per vertex: 100.0% 4-bone (`sem_idx == 0` only; 0 meshes use 8-bone).
//   - Position (sem=0):      100.0% DXGI 6  (`R32G32B32_FLOAT`, 12 B, always stream 0 offset 0).
//   - Normal   (sem=3):      100.0% DXGI 30 (`R8G8B8A8_UINT`, 4 B, `(u8 - 127) / 127`).
//   - Tangent0 (sem=6):       99.5% DXGI 30 (`R8G8B8A8_UINT`, 4 B, `(u8 - 127) / 127`, w = sign).
//   - BoneWeights (sem=1):   100.0% DXGI 28 (`R8G8B8A8_UNORM`, 4 B, `u8 / 255`, sum-normalized).
//   - BoneIndices (sem=2):    98.3% DXGI 30 (`R8G8B8A8_UINT`, 4 B) + 1.7% DXGI 12
//                            (`R16G16B16A16_UINT`, 8 B, large bosses with > 255 bones).
//   - Streams: 66.5% 1-stream (28..52 B) + 33.5% 2-stream ([20 B, 28/32 B], [12 B, 24/32 B]).
//   - UV0/UV1 (sem=5, idx=0): 98.36% DXGI 14 (`R16G16B16A16_SINT`, 8 B `{uv0, uv1}`) + 1.47%
//                             DXGI 38 (`R16G16_SINT`, 4 B `{uv0}`), decoded via `* (1/2048)` (`vs_3deaa573`).
//   - Color   (sem=10):       100.0% DXGI 28 (`R8G8B8A8_UNORM`, 4 B); 99.83% at `sem_idx == 1`!
//   - Bone palette: row-major 3x4 affine matrices (3 x vec4 = 48 B/bone), world-space * invBind.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/types.h"

namespace Vulkan {

/// Runtime mode for `BB_GPU_SKINNING` (Stage 3 Step 3.2E default = `Active` on `beta`;
/// explicit `0`/`off`/`false` disables cleanly with 0 B VRAM / 0.000 ms CPU/GPU).
enum class GpuSkinningMode : u8 {
    Off = 0,    ///< Disabled (0 B VRAM, 0 CPU/GPU overhead).
    Active = 1, ///< Enabled by default: compute skinning + Shadow/Cutout/G-Buffer/Velocity MDI.
    Audit = 2,  ///< Dry-Run Audit: runs compute skinning + CPU-ref readback check + 5s telemetry.
};

/// Parses `BB_GPU_SKINNING` from an optional C-string (defaults to `Active` on `beta`, matching
/// `ParseShadowMdiModeEnv` / `ParseGbufMdiModeEnv` / `ParseClusteredLightsModeEnv`).
[[nodiscard]] inline GpuSkinningMode ParseGpuSkinningModeString(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return GpuSkinningMode::Active;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0 || std::strcmp(raw, "false") == 0 ||
        std::strcmp(raw, "FALSE") == 0) {
        return GpuSkinningMode::Off;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "on") == 0 ||
        std::strcmp(raw, "ON") == 0 || std::strcmp(raw, "true") == 0 ||
        std::strcmp(raw, "TRUE") == 0 || std::strcmp(raw, "active") == 0 ||
        std::strcmp(raw, "ACTIVE") == 0) {
        return GpuSkinningMode::Active;
    }
    if (std::strcmp(raw, "2") == 0 || std::strcmp(raw, "audit") == 0 ||
        std::strcmp(raw, "AUDIT") == 0 || std::strcmp(raw, "dryrun") == 0 ||
        std::strcmp(raw, "DRYRUN") == 0) {
        return GpuSkinningMode::Audit;
    }
    return GpuSkinningMode::Active;
}

[[nodiscard]] inline GpuSkinningMode ParseGpuSkinningModeEnv() noexcept {
    return ParseGpuSkinningModeString(std::getenv("BB_GPU_SKINNING"));
}

/// Runtime mode for `BB_GPU_SKIN_GBUF` (Step 3.2E default = `Active` whenever `BB_GPU_SKINNING`
/// is enabled and `BindlessRegistry` is available; explicit `0`/`off`/`false` disables cleanly).
enum class GpuSkinGbufMode : u8 {
    Off = 0,    ///< Disabled (zero G-Buffer audit/registration overhead).
    Active = 1, ///< Enabled by default: live Skinned G-Buffer MDI + deterministic RT7 Character MV.
    Audit = 2,  ///< Dry-Run Audit: classifies `0x3e` skinned candidates, probes Bindless & targets.
};

[[nodiscard]] inline GpuSkinGbufMode ParseGpuSkinGbufModeString(const char* raw) noexcept {
    const GpuSkinningMode m = ParseGpuSkinningModeString(raw);
    return static_cast<GpuSkinGbufMode>(static_cast<u8>(m));
}

[[nodiscard]] inline GpuSkinGbufMode ParseGpuSkinGbufModeEnv() noexcept {
    return ParseGpuSkinGbufModeString(std::getenv("BB_GPU_SKIN_GBUF"));
}

/// Optional verbose periodic 5s diagnostic log toggle `BB_GPU_SKIN_LOG` (Step 3.2E):
/// defaults to `false` in production `Active` mode (`Audit` mode always enables periodic logs).
[[nodiscard]] inline bool ParseGpuSkinLogString(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return false;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "on") == 0 ||
        std::strcmp(raw, "ON") == 0 || std::strcmp(raw, "true") == 0 ||
        std::strcmp(raw, "TRUE") == 0) {
        return true;
    }
    return false;
}

[[nodiscard]] inline bool ParseGpuSkinLogEnv() noexcept {
    return ParseGpuSkinLogString(std::getenv("BB_GPU_SKIN_LOG"));
}

/// Optional isolation toggle `BB_GPU_SKIN_SHADOW_CUTOUT` (Step 3.2C): defaults to `true` when
/// `BB_GPU_SKINNING=1`; set `0`/`off`/`false` to disable only Skinned Cutout Shadows MDI.
[[nodiscard]] inline bool ParseGpuSkinShadowCutoutString(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return true;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0 || std::strcmp(raw, "false") == 0 ||
        std::strcmp(raw, "FALSE") == 0) {
        return false;
    }
    return true;
}

[[nodiscard]] inline bool ParseGpuSkinShadowCutoutEnv() noexcept {
    return ParseGpuSkinShadowCutoutString(std::getenv("BB_GPU_SKIN_SHADOW_CUTOUT"));
}

/// 2-phase race-free retirement state machine for CPU-3 Bindless material cache entries shared
/// with CPU-1's lock-free `IsGbufMatReadyGlobal` lookup (Step 3.2E):
///   - Phase 1 (`retired_unlisted_frame == 0` && `cur_frame - last_used_frame > grace_frames`):
///     unlist from CPU-1 ready set and stamp `retired_unlisted_frame = cur_frame` while keeping
///     the cache entry & Bindless material slot alive for any in-flight CPU-1/CPU-2 snapshot.
///   - Revival: touching the material before Phase 2 clears `retired_unlisted_frame = 0` and
///     re-lists it cleanly without reallocating a Bindless slot.
///   - Phase 2 (`retired_unlisted_frame != 0` && `cur_frame >= retired_unlisted_frame + drain`):
///     all in-flight frames drained -> release Bindless slot and erase cache entry.
enum class GpuSkinMatRetireAction : u8 {
    Keep = 0,
    UnlistPhase1 = 1,
    ReleasePhase2 = 2,
};

inline constexpr u64 kGpuSkinMatRetireGraceFrames = 120ULL;
inline constexpr u64 kGpuSkinMatTombstoneDrainFrames = 4ULL;

[[nodiscard]] constexpr GpuSkinMatRetireAction EvaluateGpuSkinMatRetireStep(
    u64 cur_frame, u64 last_used_frame, u64 retired_unlisted_frame, bool release_all,
    u64 grace_frames = kGpuSkinMatRetireGraceFrames,
    u64 drain_frames = kGpuSkinMatTombstoneDrainFrames) noexcept {
    if (release_all) {
        return GpuSkinMatRetireAction::ReleasePhase2;
    }
    if (retired_unlisted_frame != 0ULL) {
        return (cur_frame >= retired_unlisted_frame + drain_frames)
                   ? GpuSkinMatRetireAction::ReleasePhase2
                   : GpuSkinMatRetireAction::Keep;
    }
    if (cur_frame > last_used_frame && (cur_frame - last_used_frame) > grace_frames) {
        return GpuSkinMatRetireAction::UnlistPhase1;
    }
    return GpuSkinMatRetireAction::Keep;
}

/// Optional isolation kill-switch `BB_GPU_SKIN_VEL` (Step 3.2D): defaults to `true` whenever
/// `BB_GPU_SKINNING=1`; set `0`/`off`/`false` to disable only 720p Skinned Velocity MDI.
[[nodiscard]] inline bool ParseGpuSkinVelString(const char* raw) noexcept {
    return ParseGpuSkinShadowCutoutString(raw);
}

[[nodiscard]] inline bool ParseGpuSkinVelEnv() noexcept {
    return ParseGpuSkinVelString(std::getenv("BB_GPU_SKIN_VEL"));
}

/// Deterministic fallback reasons tracked per skinned submesh in CPU-1 / CPU-3 audit telemetry.
enum class GpuSkinningFallbackReason : u8 {
    None = 0,
    XpbdCloth = 1,       ///< Per-submesh Havok/XPBD cloth override (`0xfd4710`: `cloth_begin[group_sub_idx] != nullptr`).
    ChrMakeMorph = 2,    ///< Active `GXModelIns+0x498` deform, mutable VB (`vbGpuObj[0x40] != 0`), or ChrMake preview.
    UnsupportedVfmt = 3, ///< Missing/unaligned Pos/Nrm/BoneI/BoneW or >2 vertex streams.
    NoBonePalette = 4,   ///< Missing bone matrices or `bone_count == 0`.
    OverBudget = 5,      ///< Frame task/bone/vertex pool capacity reached.
    UnresolvedSrcVb = 6, ///< Source guest VB VA not yet resident in DirectBuffers or BufferCache.
};

/// Maximum sanity limit for per-model Havok/XPBD cloth submesh override vector (`0x10498d0`).
inline constexpr std::size_t kGpuSkinMaxClothSubmeshes = 512u;

/// Sealed 16-byte CPU cloth vertex entry inside `cloth_vb_prov + 0x48` (`eboot.bin` `0x1049fb6` /
/// `0x104a6c4` / `0x1049860`). Havok Cloth (`0x1067de0`) / `ClothExp` writes live simulated
/// vertex positions (`float3` at `+0x00`) and normals (`u8x4` at `+0x0c`) directly into `cpu_ptr`
/// every frame, then `0x1068018` uploads `cpu_ptr -> MapDynamicBuffer_B` (the static `CGBufferGnm`
/// GPU VA at `+0x20` stays all-zero in guest CPU memory).
struct GpuSkinClothCpuVbEntry {
    u32 mesh_idx{0u};
    u32 byte_size{0u};
    const void* cpu_ptr{nullptr};
};
static_assert(sizeof(GpuSkinClothCpuVbEntry) == 16u);
static_assert(offsetof(GpuSkinClothCpuVbEntry, mesh_idx) == 0x00u);
static_assert(offsetof(GpuSkinClothCpuVbEntry, byte_size) == 0x04u);
static_assert(offsetof(GpuSkinClothCpuVbEntry, cpu_ptr) == 0x08u);

/// Sealed per-submesh Havok / XPBD Cloth StreamHook (`eboot.bin` `0xfd4710 -> 0x104a2b0 -> 0x10498d0`).
/// A submesh `me` (`group_sub_idx = *(u16*)(me + 0x02)`) is cloth iff
/// `group_sub_idx < count && begin[group_sub_idx] != nullptr`. Non-cloth submeshes of the same
/// character (head, torso, arms, legs, boots, weapons) remain eligible for GPU compute skinning.
struct GpuSkinClothVbProvider {
    void* const* begin{nullptr};
    std::size_t count{0u};
    const GpuSkinClothCpuVbEntry* cpu_begin{nullptr};
    std::size_t cpu_count{0u};

    [[nodiscard]] bool IsSubmeshCloth(u16 group_sub_idx) const noexcept {
        return begin != nullptr && static_cast<std::size_t>(group_sub_idx) < count &&
               begin[group_sub_idx] != nullptr;
    }

    [[nodiscard]] void* GetSubmeshVb(u16 group_sub_idx) const noexcept {
        return IsSubmeshCloth(group_sub_idx) ? begin[group_sub_idx] : nullptr;
    }

    /// Looks up the live CPU-simulated vertex buffer for `group_sub_idx` (`0x104a6c4..0x104a707`).
    [[nodiscard]] bool GetSubmeshCpuVb(u16 group_sub_idx, const void*& out_ptr,
                                       u32& out_bytes) const noexcept {
        out_ptr = nullptr;
        out_bytes = 0u;
        if (cpu_begin == nullptr || cpu_count == 0u) {
            return false;
        }
        const u32 want = static_cast<u32>(group_sub_idx);
        for (std::size_t i = 0u; i < cpu_count; ++i) {
            if (cpu_begin[i].mesh_idx == want) {
                if (cpu_begin[i].cpu_ptr != nullptr && cpu_begin[i].byte_size > 0u) {
                    out_ptr = cpu_begin[i].cpu_ptr;
                    out_bytes = cpu_begin[i].byte_size;
                    return true;
                }
                return false;
            }
        }
        return false;
    }
};

/// Classification of the class-agnostic stream hook at `emit_params + 0x20` inside `0x224df10`.
enum class GpuSkinCustomHookKind : u8 {
    None = 0,        ///< No stream hook (`custom_hook == nullptr`).
    XpbdCloth = 1,   ///< Havok / XPBD Cloth `p40` (`*(u64*)custom_hook == ResolveVma(0x52f54b0)`).
    OtherDeform = 2, ///< Non-cloth custom stream hook (`p498` / `ChrMake` / `FaceGen` deform).
};

struct GpuSkinCustomHookInfo {
    GpuSkinCustomHookKind kind{GpuSkinCustomHookKind::None};
    GpuSkinClothVbProvider cloth_provider{};
};

/// Resolves the per-submesh Havok/XPBD cloth VB provider directly from `p40` (`emit_params + 0x20`):
///   if `p40[0x6a] != 0`: `cloth_vb_prov = *(p40 + 0x38)`:
///     - `[+0x20, +0x28)`: `std::vector<void*>` of `CGBufferGnm*` GPU buffers
///     - `[+0x48, +0x50)`: `std::vector<GpuSkinClothCpuVbEntry>` of live simulated CPU VBs
/// Safely returns an empty provider (non-cloth) on null/disabled/malformed pointers (mirrors `0xfd4744`).
template <typename IsSanePtrFn>
[[nodiscard]] inline GpuSkinClothVbProvider ResolveGpuSkinClothVbProviderFromHook(
    const u8* p40, IsSanePtrFn&& is_sane_ptr) noexcept {
    GpuSkinClothVbProvider out{};
    if (!is_sane_ptr(p40) || p40[0x6au] == 0u) {
        return out;
    }
    const u8* cloth_vb_prov = *reinterpret_cast<const u8* const*>(p40 + 0x38u);
    if (!is_sane_ptr(cloth_vb_prov)) {
        return out;
    }
    void* const* cloth_begin = *reinterpret_cast<void* const* const*>(cloth_vb_prov + 0x20u);
    void* const* cloth_end = *reinterpret_cast<void* const* const*>(cloth_vb_prov + 0x28u);
    if (!is_sane_ptr(cloth_begin) || !is_sane_ptr(cloth_end) || cloth_end < cloth_begin) {
        return out;
    }
    const std::size_t n = static_cast<std::size_t>(cloth_end - cloth_begin);
    if (n == 0u || n > kGpuSkinMaxClothSubmeshes) {
        return out;
    }
    out.begin = cloth_begin;
    out.count = n;

    const auto* cpu_b =
        *reinterpret_cast<const GpuSkinClothCpuVbEntry* const*>(cloth_vb_prov + 0x48u);
    const auto* cpu_e =
        *reinterpret_cast<const GpuSkinClothCpuVbEntry* const*>(cloth_vb_prov + 0x50u);
    if (is_sane_ptr(cpu_b) && is_sane_ptr(cpu_e) && cpu_e > cpu_b) {
        const std::size_t cn = static_cast<std::size_t>(cpu_e - cpu_b);
        if (cn <= kGpuSkinMaxClothSubmeshes) {
            out.cpu_begin = cpu_b;
            out.cpu_count = cn;
        }
    }
    return out;
}

/// Classifies `custom_hook = *(emit_params + 0x20)` without dereferencing caller-specific `obj` layouts.
template <typename IsSanePtrFn>
[[nodiscard]] inline GpuSkinCustomHookInfo ClassifyGpuSkinCustomHook(
    const void* custom_hook, u64 cloth_hook_vtbl, IsSanePtrFn&& is_sane_ptr) noexcept {
    GpuSkinCustomHookInfo info{};
    if (!is_sane_ptr(custom_hook)) {
        return info;
    }
    const u64 hook_vtbl = *reinterpret_cast<const u64*>(custom_hook);
    if (cloth_hook_vtbl != 0ULL && hook_vtbl == cloth_hook_vtbl) {
        info.kind = GpuSkinCustomHookKind::XpbdCloth;
        info.cloth_provider = ResolveGpuSkinClothVbProviderFromHook(
            static_cast<const u8*>(custom_hook), is_sane_ptr);
        return info;
    }
    info.kind = GpuSkinCustomHookKind::OtherDeform;
    return info;
}

/// Convenience wrapper for `GXModelIns*` (`p490 = *(model_ins + 0x490)` -> `p40 = *(p490 + 0x40)`).
template <typename IsSanePtrFn>
[[nodiscard]] inline GpuSkinClothVbProvider ResolveGpuSkinClothVbProvider(
    const u8* model_ins, IsSanePtrFn&& is_sane_ptr) noexcept {
    if (!is_sane_ptr(model_ins)) {
        return GpuSkinClothVbProvider{};
    }
    const u8* p490 = *reinterpret_cast<const u8* const*>(model_ins + 0x490u);
    if (!is_sane_ptr(p490)) {
        return GpuSkinClothVbProvider{};
    }
    const u8* p40 = *reinterpret_cast<const u8* const*>(p490 + 0x40u);
    return ResolveGpuSkinClothVbProviderFromHook(p40, is_sane_ptr);
}

/// Frame-in-flight ring depth for CPU->GPU `MemoryType::Stream` task & bone uploads.
inline constexpr u32 kGpuSkinningFramesInFlight = 4u;
/// Sequence-indexed CPU-1 -> CPU-3 snapshot handoff ring size (matches ClusteredLights).
inline constexpr u32 kGpuSkinningSeqRingSlots = 16u;
/// Workgroup X size of `gpu_skinning.comp` (optimal across AMD RDNA / NVIDIA / Intel Xe).
inline constexpr u32 kGpuSkinningWorkgroupSize = 64u;
/// Unseen slot retirement grace period (frames) — cleanly reclaims VRAM on warp/despawn without
/// thrashing when an enemy briefly leaves frustum.
inline constexpr u32 kGpuSkinningRetireGraceFrames = 30u;

/// Bit flags for `GpuSkinDispatchTask::flags`.
inline constexpr u32 kGpuSkinFlagBoneIdxU16   = 1u << 0; ///< 1 = R16G16B16A16_UINT (8 B), 0 = R8G8B8A8_UINT (4 B)
inline constexpr u32 kGpuSkinFlagHasTangent   = 1u << 1; ///< 1 = Tangent0 attribute present
inline constexpr u32 kGpuSkinFlagNrmStream1   = 1u << 2; ///< 1 = Normal in stream 1, 0 = stream 0
inline constexpr u32 kGpuSkinFlagTanStream1   = 1u << 3; ///< 1 = Tangent0 in stream 1, 0 = stream 0
inline constexpr u32 kGpuSkinFlagBoneIStream1 = 1u << 4; ///< 1 = BoneIndices in stream 1, 0 = stream 0
inline constexpr u32 kGpuSkinFlagBoneWStream1 = 1u << 5; ///< 1 = BoneWeights in stream 1, 0 = stream 0
inline constexpr u32 kGpuSkinFlagRigidNrmW    = 1u << 6; ///< 1 = Rigid 1-bone-per-vertex from `normal.w` byte (`vs_9da6aacb` multi-bone `<Obj>`)

/// Sealed FLVER2 DXGI_FORMAT IDs from `eboot.bin` `sub_e4faa0` table (file 0x472ea80).
inline constexpr u32 kFlverDxgiPosR32G32B32Float   = 6u;
inline constexpr u32 kFlverDxgiBoneU16x4           = 12u;
inline constexpr u32 kFlverDxgiUvS16x4             = 14u; ///< `UVPair_S16x4` (8 B: `{uv0.xy, uv1.xy}`, 98.36%)
inline constexpr u32 kFlverDxgiUnormU8x4           = 28u; ///< `BoneWeights` & `Color` (4 B, 100.0%)
inline constexpr u32 kFlverDxgiUintU8x4            = 30u; ///< `Normal`, `Tangent`, `BoneIndices`
inline constexpr u32 kFlverDxgiUvS16x2             = 38u; ///< `UV_S16x2` (4 B: `{uv0.xy}`, 1.47%)
/// Exact UV fixed-point decode factor from `vs_3deaa573.vert:137` (`vec4(vs_in_attr6) * (1/2048)`).
inline constexpr float kFlverUvInt16Scale          = 0.00048828125f;
inline constexpr u32 kFlverSemanticUv              = 5u;
inline constexpr u32 kFlverSemanticColor           = 10u;

/// Compact 32-byte world-space skinned output vertex (`curr_skinned_vb` / `prev_skinned_vb`).
///   - `pos[3]` at offset `0` (`VK_FORMAT_R32G32B32_SFLOAT`, stride `32 B`) is directly consumable
///     by G-Buffer, Shadows, Character Motion Vectors (`curr` vs `prev`), and `v1.3.9` Dynamic RT BLAS
///     (`VkAccelerationStructureGeometryTrianglesDataKHR`) with zero layout conversion!
///   - Normal and Tangent0 are packed as `snorm16x2` (`<= 2.65e-5` max vector error, 20x cleaner than fp16).
struct alignas(16) GpuSkinnedVertex {
    float pos[3]{};       ///< +0x00 (12 B): World-space skinned position (exact fp32)
    u32 meta{0u};         ///< +0x0c (4 B):  bit 0 = has_tangent, bit 1 = bitangent_sign_neg (< 0)
    u32 nrm_xy{0u};       ///< +0x10 (4 B):  packSnorm2x16(nrm.x, nrm.y)
    u32 nrm_z_tan_x{0u};  ///< +0x14 (4 B):  packSnorm2x16(nrm.z, tan.x)
    u32 tan_yz{0u};       ///< +0x18 (4 B):  packSnorm2x16(tan.y, tan.z)
    u32 reserved{0u};     ///< +0x1c (4 B):  0u
};
static_assert(sizeof(GpuSkinnedVertex) == 32u);
static_assert(alignof(GpuSkinnedVertex) == 16u);
static_assert(offsetof(GpuSkinnedVertex, pos) == 0u);
static_assert(offsetof(GpuSkinnedVertex, meta) == 12u);
static_assert(offsetof(GpuSkinnedVertex, nrm_xy) == 16u);
static_assert(offsetof(GpuSkinnedVertex, nrm_z_tan_x) == 20u);
static_assert(offsetof(GpuSkinnedVertex, tan_yz) == 24u);

/// 64-byte GPU compute skinning dispatch task descriptor (1:1 ABI with `gpu_skinning.comp`).
struct alignas(16) GpuSkinDispatchTask {
    u64 src_vb0_bda{0u};      ///< +0x00 (8 B): BDA of stream 0 (folded byte_off + base_vtx * stride0)
    u64 src_vb1_bda{0u};      ///< +0x08 (8 B): BDA of stream 1 (0 if 1-stream)
    u32 first_global_vtx{0u}; ///< +0x10 (4 B): Monotonic prefix sum for O(log N) 1D dispatch mapping
    u32 vertex_count{0u};     ///< +0x14 (4 B): Vertex count of this skinned submesh
    u32 dst_curr_vtx_off{0u}; ///< +0x18 (4 B): Base vertex index in `curr_skinned_vb`
    u32 bone_base_idx{0u};    ///< +0x1c (4 B): Base bone index in `bones_ssbo` (3 x vec4 per bone)
    u32 bone_count{0u};       ///< +0x20 (4 B): Valid bone count for clamping
    u32 strides_packed{0u};   ///< +0x24 (4 B): low16 = vb0_stride, high16 = vb1_stride (4-byte aligned)
    u32 attr_pack0{0u};       ///< +0x28 (4 B): [7:0]=pos_off, [15:8]=nrm_off, [23:16]=tan_off, [31:24]=bone_i_off
    u32 attr_pack1{0u};       ///< +0x2c (4 B): [7:0]=bone_w_off, [15:8]=reserved, [31:16]=flags
    u32 slot_id{0u};          ///< +0x30 (4 B): Stable slot ID from `GpuSkinSlotAllocator`
    u32 entity_hash_lo{0u};   ///< +0x34 (4 B): Low 32 bits of deterministic entity-submesh key
    u32 reserved0{0u};        ///< +0x38 (4 B)
    u32 reserved1{0u};        ///< +0x3c (4 B)
};
static_assert(sizeof(GpuSkinDispatchTask) == 64u);
static_assert(alignof(GpuSkinDispatchTask) == 16u);
static_assert(offsetof(GpuSkinDispatchTask, src_vb0_bda) == 0u);
static_assert(offsetof(GpuSkinDispatchTask, first_global_vtx) == 16u);
static_assert(offsetof(GpuSkinDispatchTask, attr_pack0) == 40u);
static_assert(offsetof(GpuSkinDispatchTask, attr_pack1) == 44u);

/// 32-byte push constants for `gpu_skinning.comp`.
struct alignas(16) GpuSkinPushConstants {
    u32 task_count{0u};       ///< +0x00 (4 B)
    u32 total_vertices{0u};   ///< +0x04 (4 B)
    u32 max_output_verts{0u}; ///< +0x08 (4 B)
    u32 max_bones{0u};        ///< +0x0c (4 B)
    u32 flags{0u};            ///< +0x10 (4 B): bit 0 = collect GPU stats
    u32 total_workgroups{0u}; ///< +0x14 (4 B): valid entries in `wg_map[]` (`binding 4`)
    u32 pad1{0u};             ///< +0x18 (4 B)
    u32 pad2{0u};             ///< +0x1c (4 B)
};
static_assert(sizeof(GpuSkinPushConstants) == 32u);

/// Packs `(task_idx, chunk_idx)` into a single `u32` entry for `wg_map[]` (`binding 4`).
/// Guarantees each 64-vertex workgroup processes strictly one task (0 binary search, 0 warp divergence).
[[nodiscard]] constexpr u32 PackGpuSkinWgMap(u32 task_idx, u32 chunk_idx) noexcept {
    return (task_idx & 0xFFFFu) | ((chunk_idx & 0xFFFFu) << 16u);
}

/// Combines finalized bone-palette hash with immutable source-VB BDA and vertex-layout metadata
/// for double-bank stationary compute skip (`stationary_frames >= 2`). Returns 0 when `bone_hash == 0`
/// so unhashed/fallback palettes are always re-skinned.
[[nodiscard]] constexpr u64 ComputeGpuSkinStateHash(u64 bone_hash, u64 vb0_bda, u64 vb1_bda,
                                                    u32 strides_packed, u32 attr_pack0,
                                                    u32 attr_pack1, u32 bone_count) noexcept {
    if (bone_hash == 0ULL) {
        return 0ULL;
    }
    auto mix = [](u64 h, u64 v) noexcept -> u64 {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
        return h;
    };
    u64 h = bone_hash;
    h = mix(h, vb0_bda);
    h = mix(h, vb1_bda);
    h = mix(h, (static_cast<u64>(strides_packed) << 32u) | static_cast<u64>(attr_pack0));
    h = mix(h, (static_cast<u64>(attr_pack1) << 32u) | static_cast<u64>(bone_count));
    return (h == 0ULL) ? 1ULL : h;
}

/// 32-byte DeviceLocal compute stats buffer (`binding = 3`).
struct alignas(16) GpuSkinStatsGpu {
    u32 tasks_dispatched{0u}; ///< +0x00
    u32 verts_written{0u};    ///< +0x04
    u32 oob_bone_clamps{0u};  ///< +0x08
    u32 zero_weight_verts{0u};///< +0x0c
    u32 pad[4]{};             ///< +0x10..0x1c
};
static_assert(sizeof(GpuSkinStatsGpu) == 32u);

/// 48-byte row-major 3x4 affine bone matrix (`3 x vec4`, exact match with Bloodborne `bone * invBind`).
struct alignas(16) GpuSkinBone3x4 {
    float row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
    float row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
};
static_assert(sizeof(GpuSkinBone3x4) == 48u);

/// VRAM-tier pool profile (`tight_vram == true` for <= 6.5 GiB GPUs per Issue #81 hardening).
struct GpuSkinningPoolProfile {
    bool tight_vram{false};
    u32 max_vertices{1'572'864u}; ///< Per ping-pong VB bank (x2 banks x 32 B = 96 MiB full / 16 MiB compact)
    u32 max_tasks{4'096u};        ///< Per frame-in-flight Stream ring slot
    u32 max_bones{32'768u};       ///< Per frame-in-flight Stream ring slot
    u32 frames_in_flight{kGpuSkinningFramesInFlight};
    u32 retire_grace_frames{kGpuSkinningRetireGraceFrames};

    [[nodiscard]] constexpr u64 PingPongVramBytes() const noexcept {
        return static_cast<u64>(max_vertices) * sizeof(GpuSkinnedVertex) * 2ULL;
    }

    [[nodiscard]] constexpr u32 MaxWgMapEntries() const noexcept {
        return max_tasks +
               ((max_vertices + kGpuSkinningWorkgroupSize - 1u) / kGpuSkinningWorkgroupSize);
    }

    [[nodiscard]] constexpr u64 StreamRingBytes() const noexcept {
        const u64 per_slot = static_cast<u64>(max_tasks) * sizeof(GpuSkinDispatchTask) +
                             static_cast<u64>(max_bones) * sizeof(GpuSkinBone3x4) +
                             static_cast<u64>(MaxWgMapEntries()) * sizeof(u32);
        return per_slot * static_cast<u64>(frames_in_flight);
    }

    [[nodiscard]] constexpr u64 TotalBudgetBytes() const noexcept {
        return PingPongVramBytes() + StreamRingBytes();
    }
};

[[nodiscard]] constexpr GpuSkinningPoolProfile ComputeGpuSkinningPoolProfile(
    bool tight_vram) noexcept {
    GpuSkinningPoolProfile p{};
    p.tight_vram = tight_vram;
    if (tight_vram) {
        // <= 6.5 GiB GPUs (e.g. GTX 1650 4 GB / GTX 1660 SUPER 6 GB): ~17.8 MiB total.
        p.max_vertices = 262'144u; // 16.0 MiB DeviceLocal (2 x 8.0 MiB ping-pong)
        p.max_tasks = 1'024u;      // 256 KiB Stream (4 x 64 KiB)
        p.max_bones = 8'192u;      // 1.5 MiB Stream (4 x 384 KiB)
    } else {
        // > 6.5 GiB GPUs: ~103.0 MiB total (1.5M verts gives >1.5x headroom over 903k bonfire peak).
        p.max_vertices = 1'572'864u; // 96.0 MiB DeviceLocal (2 x 48.0 MiB ping-pong)
        p.max_tasks = 4'096u;        // 1.0 MiB Stream (4 x 256 KiB)
        p.max_bones = 32'768u;       // 6.0 MiB Stream (4 x 1.5 MiB)
    }
    return p;
}

/// Safe CPU-1 vertex budget reserving 12.5% headroom against free-list fragmentation so any
/// submesh admitted by CPU-1 (and skipped from legacy shadow draws) always fits in `vb_pool_`.
[[nodiscard]] constexpr u32 Cpu1SafeVertexBudget(u32 max_vertices) noexcept {
    return max_vertices - (max_vertices >> 3u);
}

/// Pure live-A/B predicate gating Skinned Shadow MDI emission & legacy shadow draw skipping.
[[nodiscard]] constexpr bool IsGpuSkinningShadowMdiSkipEffective(GpuSkinningMode mode,
                                                                 bool force_legacy) noexcept {
    return (mode == GpuSkinningMode::Active) && !force_legacy;
}

[[nodiscard]] inline bool GpuSkinU16ContainsAscii(const char16_t* s, std::size_t slen,
                                                  const char* needle) noexcept {
    if (!s || !needle) {
        return false;
    }
    std::size_t nlen = 0u;
    while (needle[nlen] != '\0') {
        ++nlen;
    }
    if (nlen == 0u || nlen > slen) {
        return false;
    }
    for (std::size_t i = 0u; i + nlen <= slen; ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < nlen; ++j) {
            if (s[i + j] != static_cast<char16_t>(static_cast<u8>(needle[j]))) {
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

/// Sealed `resolvedMat + 0x18` (`mat_flags`) opaque shadow predicate (`eboot.bin` `0xe57b8d..0xe57be9`):
/// `0x01` is standard Opaque (`flverMat[0x8c] == 0`), and `0x80` (`'Emi'`, `flverMat[0xa7] != 0`)
/// is also opaque in shadow passes (`shadow_mat_mask = 0x87 / 0x85`) whenever `flverMat[0x8c] == 0`.
/// Alpha-cutout (`0x04` or `0x80` with `info8c != 0`) is handled by `IsGpuSkinShadowCutoutMaterial`.
[[nodiscard]] constexpr bool IsGpuSkinShadowOpaqueMaterial(u32 mat_flags,
                                                           u32 flver_alpha_test_flag) noexcept {
    return (mat_flags == 1u || mat_flags == 0x80u) && (flver_alpha_test_flag == 0u);
}

/// Step 3.2C: Sealed Skinned Cutout Shadow material predicate (`ps_9ce84451` CSM & `ps_1f654729`
/// Local PCSS/VSM). Admits standard character cutout materials (`mat_flags == 4` or `1/0x80` with
/// `flverMat[0x8c] != 0`) whose `.spx` contains `"ColDifSpcBumpIbl"` (including `_Bloody`, `_BlC`,
/// `_Cm`, `_Df`, `_Cloth`) while excluding vertex-alpha / special shaders (`Hair`, `Eye`, `TrIbl`,
/// `Mul`, `Ghost`, `Water`, `Grass`, `Snow`, `Displacement`, `SOPos`, `FRPG_`).
[[nodiscard]] inline bool IsGpuSkinShadowCutoutMaterial(const char16_t* spx, std::size_t slen,
                                                        u32 mat_flags,
                                                        u32 flver_alpha_test_flag) noexcept {
    const bool is_cutout_flags =
        (mat_flags == 4u) ||
        ((mat_flags == 1u || mat_flags == 0x80u) && flver_alpha_test_flag != 0u);
    if (!is_cutout_flags || !spx || slen == 0u) {
        return false;
    }
    if (!GpuSkinU16ContainsAscii(spx, slen, "ColDifSpcBumpIbl")) {
        return false;
    }
    const bool is_excluded =
        GpuSkinU16ContainsAscii(spx, slen, "Hair") || GpuSkinU16ContainsAscii(spx, slen, "Eye") ||
        GpuSkinU16ContainsAscii(spx, slen, "TrIbl") || GpuSkinU16ContainsAscii(spx, slen, "Mul") ||
        GpuSkinU16ContainsAscii(spx, slen, "Ghost") ||
        GpuSkinU16ContainsAscii(spx, slen, "Water") ||
        GpuSkinU16ContainsAscii(spx, slen, "Grass") || GpuSkinU16ContainsAscii(spx, slen, "Snow") ||
        GpuSkinU16ContainsAscii(spx, slen, "Displacement") ||
        GpuSkinU16ContainsAscii(spx, slen, "SOPos") || GpuSkinU16ContainsAscii(spx, slen, "FRPG_");
    return !is_excluded;
}

/// 48-byte GPU per-draw descriptor for Skinned Cutout Shadow MDI (`skin_shadow_cutout_mdi.vert`,
/// `Set 0, binding 1`, std430). Pulls skinned `pos` from `curr_skinned_vb[skinned_vtx_off + v]`
/// and `uv0` directly via BDA from `src_vb0_bda` / `src_vb1_bda` (`0 B` added to `GpuSkinnedVertex`).
struct alignas(16) GpuSkinShadowCutoutDrawDesc {
    u64 src_vb0_bda{0u};       ///< +0x00 (8 B): Folded source VB stream 0 BDA
    u64 src_vb1_bda{0u};       ///< +0x08 (8 B): Folded source VB stream 1 BDA (0 if 1-stream)
    u32 skinned_vtx_off{0u};   ///< +0x10 (4 B): Base vertex index in `curr_skinned_vb`
    u32 bindless_mat_id{0u};   ///< +0x14 (4 B): Set 2 `GpuMaterialEntry` slot
    u32 vfmt_meta{0u};         ///< +0x18 (4 B): `PackGpuSkinGbufVfmtMeta(...)`
    u32 vb_strides_packed{0u}; ///< +0x1c (4 B): low16 = vb0_stride, high16 = vb1_stride
    u32 draw_flags{0u};        ///< +0x20 (4 B): b0 = cull_none
    u32 pad[3]{};              ///< +0x24..0x2f (12 B)
};
static_assert(sizeof(GpuSkinShadowCutoutDrawDesc) == 48u);
static_assert(alignof(GpuSkinShadowCutoutDrawDesc) == 16u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, src_vb0_bda) == 0u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, src_vb1_bda) == 8u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, skinned_vtx_off) == 16u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, bindless_mat_id) == 20u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, vfmt_meta) == 24u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, vb_strides_packed) == 28u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, draw_flags) == 32u);
static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, pad) == 36u);

/// Maximum Skinned Cutout Shadow draws across all shadow views in one frame (768 KiB/ring slot).
inline constexpr u32 kMaxGpuSkinShadowCutoutDrawsPerFrame = 16'384u;

/// Handle-only guest index-buffer resolution result (`vkCmdBindIndexBuffer` does NOT need BDA).
struct GpuSkinResolvedIbHandle {
    u64 handle{0u};
    u64 offset{0u};
};

/// Pure selector for guest index-buffer resolution: prefers DirectBuffers (`TryResolveReadClamped`)
/// when the clamped span covers `req_bytes`, otherwise falls back to `BufferCache::ObtainBuffer`.
/// Neither path requires a non-zero `bda_addr` (unlike compute-shader vertex BDA loads).
[[nodiscard]] constexpr GpuSkinResolvedIbHandle SelectGpuSkinIndexBuffer(
    u64 direct_handle, u64 direct_offset, u64 direct_clamped_bytes, u64 req_bytes,
    u64 cache_handle, u64 cache_offset) noexcept {
    if (req_bytes == 0u) {
        return {};
    }
    if (direct_handle != 0u && direct_clamped_bytes >= req_bytes) {
        return {direct_handle, direct_offset};
    }
    if (cache_handle != 0u) {
        return {cache_handle, cache_offset};
    }
    return {};
}

/// Per-frame shadow-branch rejection diagnostics (`[VkGpuSkinning][sh_rej]`).
struct GpuSkinShadowRejStats {
    u64 unarmed{0u};        ///< Skinned model in shadow pass while pass_id had no armed shadow view
    u64 notask{0u};         ///< Armed shadow view, but model had 0 admitted skinning tasks
    u64 layer24{0u};        ///< Model had `model_res[0x250] != 0`
    u64 matflg{0u};         ///< Shadow submesh had unsupported `mat_flags` (e.g. 0x02 or cutout off)
    u64 alpha{0u};          ///< Opaque `mat_flags` (0x01/0x80) with bad flverMat or cutout disabled
    u64 sub_noskin{0u};     ///< Shadow submesh had no admitted skinning task (cloth/ChrMake/rigid)
    u64 lod_miss{0u};       ///< No FaceSet IB matched `effective_lod`
    u64 ib_unsup{0u};       ///< Unsupported IB topology/format/cull/wrapper/range
    u64 not_mixed{0u};      ///< Partially covered model with `allow_mixed_skip == false`
    u64 rigid_mdl{0u};      ///< Non-skinned (rigid `<Obj>` / `<Map>`) model in armed shadow view
    u64 cut_spx{0u};        ///< Cutout shadow submesh had excluded `.spx` (Hair/Eye/TrIbl/etc.)
    u64 cut_uv{0u};         ///< Cutout shadow submesh lacked supported FLVER2 UV0 (`DXGI 14/38`)
    u64 cut_ovr{0u};        ///< Cutout shadow submesh had non-identity VS UV or tex/param/mod override
    u64 cut_pend{0u};       ///< Cutout shadow material still warming up in Bindless (frame 1)
    u64 cut_nobindless{0u}; ///< Cutout shadow skipped because Bindless Set 2 was unavailable
};

/// Pure audit helper counting unexecuted shadow views that had >= 1 resolved draw.
struct GpuSkinUnexecShadowAudit {
    u64 views{0u};
    u64 draws{0u};
};

template <typename ViewRange>
[[nodiscard]] constexpr GpuSkinUnexecShadowAudit AuditGpuSkinUnexecutedViews(
    const ViewRange& views) noexcept {
    GpuSkinUnexecShadowAudit out{};
    for (const auto& rv : views) {
        if (!rv.executed && !rv.draws.empty()) {
            ++out.views;
            out.draws += rv.draws.size();
        }
    }
    return out;
}

/// Exact parity with `LookupTorchHandleLocalShadowOverlay`: two-sided torch handle overlay
/// emitted with `pipe_none` (CullNone) immediately after the main CullBack draw on local shadow
/// cubemap faces (`index_count == 3306` Hunter's Torch or `708` Torch).
[[nodiscard]] constexpr bool IsTorchHandleLocalShadowOverlay(bool is_local, u8 cull_none,
                                                             u32 index_count) noexcept {
    return is_local && cull_none == 0u && (index_count == 3306u || index_count == 708u);
}

/// Pipeline cull-mode requirements for a resolved Skinned Shadow MDI view (opaque + cutout).
struct GpuSkinShadowViewPipelineReqs {
    bool need_back{false};
    bool need_none{false};
    bool need_cutout_back{false};
    bool need_cutout_none{false};
    u32 cutout_draws{0u};
    u64 total_indices{0u};
};

template <typename DrawRange>
[[nodiscard]] constexpr GpuSkinShadowViewPipelineReqs ComputeGpuSkinShadowViewPipelineReqs(
    const DrawRange& draws, bool is_local) noexcept {
    GpuSkinShadowViewPipelineReqs req{};
    for (const auto& d : draws) {
        const bool is_cutout = [&]() noexcept {
            if constexpr (requires { d.is_cutout; }) {
                return d.is_cutout != 0u;
            } else {
                return false;
            }
        }();
        if (is_cutout) {
            if (d.cull_none != 0u) {
                req.need_cutout_none = true;
            } else {
                req.need_cutout_back = true;
            }
            ++req.cutout_draws;
        } else if (d.cull_none != 0u) {
            req.need_none = true;
        } else {
            req.need_back = true;
            if (IsTorchHandleLocalShadowOverlay(is_local, d.cull_none, d.index_count)) {
                req.need_none = true;
            }
        }
        req.total_indices += d.index_count;
    }
    return req;
}

/// Pure sort-key comparator for Skinned Shadow MDI draws inside one view:
/// orders strictly by `(is_cutout, cull_none, ib_handle_raw, ib_offset, is_u32)` so all opaque
/// draws execute first (0 descriptor sets), followed by all cutout draws in the same RenderPass.
struct GpuSkinShadowSortKey {
    u8 is_cutout{0u};
    u8 cull_none{0u};
    u8 is_u32{0u};
    u64 ib_handle_raw{0u};
    u64 ib_offset{0u};
};

[[nodiscard]] constexpr bool GpuSkinShadowDrawSortLess(const GpuSkinShadowSortKey& a,
                                                       const GpuSkinShadowSortKey& b) noexcept {
    if (a.is_cutout != b.is_cutout) return a.is_cutout < b.is_cutout;
    if (a.cull_none != b.cull_none) return a.cull_none < b.cull_none;
    if (a.ib_handle_raw != b.ib_handle_raw) return a.ib_handle_raw < b.ib_handle_raw;
    if (a.ib_offset != b.ib_offset) return a.ib_offset < b.ib_offset;
    return a.is_u32 < b.is_u32;
}

/// Exact FLVER2 LOD resolution matching `GameEngine_InstancedDraw_RecordPass` (`0x2254a10:2294`)
/// and `sub_21cfb30` (`eboot.bin` `0x21cfc00..0x21cfc36` / `0x21d3c0b`).
[[nodiscard]] constexpr u32 ResolveFlverEffectiveLod(u32 requested_lod, u32 max_lod,
                                                     u32 lod_bitmask) noexcept {
    u32 cur_lod = requested_lod;
    if (max_lod > 0u && max_lod <= cur_lod) {
        cur_lod = max_lod - 1u;
    }
    if (cur_lod != 0u && cur_lod < 32u) {
        if (((lod_bitmask >> cur_lod) & 1u) == 0u) {
            u32 probe = cur_lod - 1u;
            u32 resolved = 0u;
            while (probe != 0u) {
                const u32 next_probe = probe - 1u;
                const bool bit_set = (((lod_bitmask >> probe) & 1u) != 0u);
                probe = next_probe;
                if (bit_set) {
                    resolved = next_probe + 1u;
                    break;
                }
            }
            cur_lod = resolved;
        }
    }
    return cur_lod;
}

/// Maximum shadow views served per frame by Skinned Shadow MDI (CSM Q0..Q3 + overlay + 144 local faces via viewIdx 0/8/9).
inline constexpr u32 kMaxGpuSkinShadowViewsPerFrame = 160u;

/// Shadow target kind for Skinned Shadow MDI (Step 3.2A).
enum class GpuSkinShadowViewKind : u8 {
    LocalShadow = 0, ///< Local cubemap face (`R16G16Sfloat` VSM/PCSS + D32 depth)
    CsmLive = 1,     ///< Directional CSM quadrant `0..3` in `live_csm_atlas` (0 MRT, depth-only)
    CsmDynAtlas = 2, ///< Directional CSM quadrant `2..3` in `CsmDynamicAtlas` (0 MRT, depth-only)
};

/// Plain-data per-view descriptor passed from `dantelion_gx` (CPU 1) to `VkGpuSkinningPass` (CPU 3).
/// Exact 1:1 push-constant math with `shadow_mdi.vert` & `shadow_mdi_{pcss,vsm}.frag`.
struct GpuSkinShadowViewDesc {
    float vp_row0[4]{};       ///< Row 0 of camera-relative (local) or world (CSM) ViewProj
    float vp_row1[4]{};       ///< Row 1
    float vp_row2[4]{};       ///< Row 2
    float vp_row3[4]{};       ///< Row 3
    float eye_inv_far[4]{};   ///< xyz = light world pos (0 for CSM), w = 1/farZ (0 for CSM)
    float depth_bias_const{0.0f};
    float depth_bias_slope{0.0f};
    u32 viewport_dim{0u};     ///< Local face dim (64..512) or CSM atlas width
    u32 pass_id{0u};          ///< Shadow pass slot (`ShadowPassSlotIndex(view_idx, pass_id)`: `1..0x34, 0x3d` or `64..159` for ext banks 8/9)
    u32 cascade_idx{0u};      ///< CSM quadrant `0..3` (0 for local shadows)
    u32 kind{0u};             ///< `GpuSkinShadowViewKind`
};
static_assert(sizeof(GpuSkinShadowViewDesc) == 104u);

/// CPU-1 captured opaque or cutout skinned shadow draw referencing a task inside `snap.tasks`.
struct GpuSkinShadowCpuDraw {
    u32 view_idx{0u};
    u32 task_idx{0u};
    u64 ib_va{0u};
    u32 ib_bytes{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u64 mat_key_hash{0u};
    u32 vfmt_meta{0u};
    u32 strides_packed{0u};
    u8 is_u32{0u};
    u8 cull_none{0u};
    u8 is_cutout{0u};
    u8 pad{0u};
};

// ============================================================================
// Step 3.2B-1 (Phase A): Sealed Skinned G-Buffer MDI & Character MV Contracts
// ============================================================================
// Verified across all 6,947 skinned FLVER2 meshes (`chr/` + `parts/`), `allmaterialbnd.mtdbnd.dcx`,
// native shaders (`vs_3deaa573.vert`, `ps_e21e283a.frag`, `ps_70bb42af.frag`, `ps_50287a64.frag`,
// `ps_998b035e.frag`, `ps_2140da2b.frag`), `game_engine_adhoc_gx.cpp:800-962, 4857-4873`, and
// `native_shaders.cpp:1514-1540` (`InjectFragmentMotionRg32ui`, `RT7` `0xBF` `RG32UI`).

/// Parsed UV0/UV1 and Color attribute metadata for BDA vertex pulling in Skinned G-Buffer VS
/// (`0 B` added to `GpuSkinnedVertex` — `curr/prev_skinned_vb` stay strictly `32 B`/vertex).
struct GpuSkinGbufVfmt {
    bool has_uv{false};
    bool uv_is_pair{false};   ///< true = DXGI 14 (`S16x4` `{uv0,uv1}`), false = DXGI 38 (`S16x2`)
    bool uv_stream1{false};   ///< true = pull UV from `src_vb1_bda`, false = `src_vb0_bda`
    u8 uv_off{0xFFu};         ///< 4-byte aligned byte offset in source VB
    u8 uv_fmt{0u};            ///< 14 or 38
    bool has_color{false};
    bool color_stream1{false};
    u8 color_sidx{0u};        ///< FLVER2 semantic index (1 on 99.83% of skinned meshes, 0 fallback)
    u8 color_off{0xFFu};      ///< 4-byte aligned byte offset in source VB (`0xFF` = absent -> 1.0)
};

/// Packs `GpuSkinGbufVfmt` into a single 32-bit word stored in `GpuSkinGbufDrawDesc::vfmt_meta`.
[[nodiscard]] constexpr u32 PackGpuSkinGbufVfmtMeta(const GpuSkinGbufVfmt& v) noexcept {
    const u32 flags = (v.has_uv ? 1u : 0u) | (v.uv_is_pair ? 2u : 0u) |
                      (v.uv_stream1 ? 4u : 0u) | (v.has_color ? 8u : 0u) |
                      (v.color_stream1 ? 16u : 0u) | ((static_cast<u32>(v.color_sidx) & 7u) << 5u);
    return static_cast<u32>(v.uv_off) | (static_cast<u32>(v.color_off) << 8u) | (flags << 16u) |
           (static_cast<u32>(v.uv_fmt) << 24u);
}

[[nodiscard]] constexpr GpuSkinGbufVfmt UnpackGpuSkinGbufVfmtMeta(u32 packed) noexcept {
    GpuSkinGbufVfmt v{};
    v.uv_off = static_cast<u8>(packed & 0xFFu);
    v.color_off = static_cast<u8>((packed >> 8u) & 0xFFu);
    const u32 flags = (packed >> 16u) & 0xFFu;
    v.has_uv = (flags & 1u) != 0u;
    v.uv_is_pair = (flags & 2u) != 0u;
    v.uv_stream1 = (flags & 4u) != 0u;
    v.has_color = (flags & 8u) != 0u;
    v.color_stream1 = (flags & 16u) != 0u;
    v.color_sidx = static_cast<u8>((flags >> 5u) & 7u);
    v.uv_fmt = static_cast<u8>((packed >> 24u) & 0xFFu);
    return v;
}

/// Scans one FLVER2 runtime vertex-element table (`stride = 0x1c`, offsets `sem@0`, `sidx@4`,
/// `fmt@8`, `boff@16`) to extract UV0/UV1 (`sem=5, sidx=0`) and Color (`sem=10`, preferring
/// `sidx=1` [99.83% of Bloodborne chr/parts] with `sidx=0` fallback).
inline void ScanGpuSkinGbufVertexElems(const u8* elems, u32 elem_count, u32 stream_stride,
                                       bool is_stream1, GpuSkinGbufVfmt& io) noexcept {
    if (!elems || elem_count == 0u || elem_count > 32u || stream_stride < 4u ||
        stream_stride > 256u) {
        return;
    }
    constexpr std::size_t kElemStride = 0x1cu;
    for (u32 ei = 0u; ei < elem_count; ++ei) {
        const u8* ve = elems + static_cast<std::size_t>(ei) * kElemStride;
        u32 sem = 0u, sidx = 0u, fmt = 0u, boff = 0u;
        std::memcpy(&sem, ve + 0x00u, 4u);
        std::memcpy(&sidx, ve + 0x04u, 4u);
        std::memcpy(&fmt, ve + 0x08u, 4u);
        std::memcpy(&boff, ve + 0x10u, 4u);
        if ((boff & 3u) != 0u || boff >= stream_stride || boff > 252u) {
            continue;
        }
        if (sem == kFlverSemanticUv && sidx == 0u) {
            if (fmt == kFlverDxgiUvS16x4 && boff + 8u <= stream_stride) {
                io.has_uv = true;
                io.uv_is_pair = true;
                io.uv_stream1 = is_stream1;
                io.uv_off = static_cast<u8>(boff);
                io.uv_fmt = static_cast<u8>(kFlverDxgiUvS16x4);
            } else if (fmt == kFlverDxgiUvS16x2 && boff + 4u <= stream_stride) {
                io.has_uv = true;
                io.uv_is_pair = false;
                io.uv_stream1 = is_stream1;
                io.uv_off = static_cast<u8>(boff);
                io.uv_fmt = static_cast<u8>(kFlverDxgiUvS16x2);
            }
        } else if (sem == kFlverSemanticColor && fmt == kFlverDxgiUnormU8x4 &&
                   boff + 4u <= stream_stride) {
            // `vs_3deaa573` reads `COLOR1` (`sidx == 1`, present on 99.83% of skinned meshes);
            // prefer `sidx == 1` over `sidx == 0` when both exist.
            if (sidx == 1u || (!io.has_color && sidx == 0u)) {
                io.has_color = true;
                io.color_stream1 = is_stream1;
                io.color_sidx = static_cast<u8>(sidx);
                io.color_off = static_cast<u8>(boff);
            }
        }
    }
}

/// Skinned G-Buffer MDI PSO bucket classification (`vs 3deaa573` + `ps_e21e283a` / `ps_70bb42af`).
enum class GpuSkinGbufBucket : u8 {
    Fallback = 0,  ///< SSS/Skin/Hair/Eye/Emi/Glow/Ghost/2-layer/Cloth/ChrMake/unsupported
    OpaqueIbl = 1, ///< `ps_e21e283a_gbuf6` (64.5% of `3deaa573`: `matFlags == 1 && info8c == 0`)
    CutoutIbl = 2, ///< `ps_70bb42af_gbuf6` (29.5% of `3deaa573`: `matFlags == 4 || info8c != 0`)
};

/// Sealed G-Buffer Main Scene (`pass_kind == 0xf`) stencil_ref formula (`game_engine_adhoc_gx.cpp:4862-4872`):
///   - Bit 3 (`0x08`): pass_kind == 0xf (Main Scene G-Buffer)
///   - Bit 0 (`0x01`): recv_shadow (`(draw_flags_178 & 4) != 0 && flverMat[0x90] == 0`)
///   - Bit 2 (`0x04`): `resolvedMat[0x29] != 0` (takes priority over `mat[0x25]`)
///   - Bit 1 (`0x02`): `resolvedMat[0x25] != 0` (when `mat[0x29] == 0`)
[[nodiscard]] constexpr u8 ComputeBloodborneGbufStencilRef(bool recv_shadow_flag,
                                                           bool flver_no_shadow_recv, bool mat25,
                                                           bool mat29) noexcept {
    u8 ref = 0x08u;
    if (recv_shadow_flag && !flver_no_shadow_recv) {
        ref |= 0x01u;
    }
    if (mat29) {
        ref |= 0x04u;
    } else if (mat25) {
        ref |= 0x02u;
    }
    return ref;
}

/// Valid Main Scene G-Buffer (`pass_kind == 0xf`) stencil reference (`0x08..0x0f`).
/// Step 3.2B-2 uses `VK_DYNAMIC_STATE_STENCIL_REFERENCE` to emit all values with 0 extra pipelines.
[[nodiscard]] constexpr bool IsValidBloodborneGbufStencilRef(u8 ref) noexcept {
    return (ref & 0xF8u) == 0x08u;
}

/// Pure classifier for Skinned G-Buffer `.spx` shaders (sealed from `allmaterialbnd.mtdbnd.dcx`):
/// Admits strictly the standard character/armor/weapon IBL family (`GXFlver_ColDifSpcBumpIbl`,
/// `_Bloody`, `_BlC`, `_Bloody_Cm`, `_Bloody_Cm_Cloth`) mapping to `ps_e21e283a` (`OpaqueIbl`) and
/// `ps_70bb42af` (`CutoutIbl`), while cleanly excluding SSS/Skin/Hair/Eye/Emissive/Ghost/2-layer.
/// `out_rej_kind`: 0=eligible, 1=mat_flags unsupported, 2=spx unsupported.
inline void ClassifyGpuSkinGbufSpx(const char16_t* spx, std::size_t slen, u32 mat_flags, u32 info8c,
                                   GpuSkinGbufBucket& out_bucket, u8& out_rej_kind,
                                   bool& out_is_cm_spx) noexcept {
    out_bucket = GpuSkinGbufBucket::Fallback;
    out_rej_kind = 2u;
    out_is_cm_spx = false;

    const bool is_opaque_or_cutout = (mat_flags == 1u || mat_flags == 4u);
    if (!is_opaque_or_cutout) {
        out_rej_kind = 1u;
        return;
    }
    if (!spx || slen == 0u) {
        out_rej_kind = 2u;
        return;
    }
    const bool is_excluded =
        GpuSkinU16ContainsAscii(spx, slen, "SSS") || GpuSkinU16ContainsAscii(spx, slen, "Skin") ||
        GpuSkinU16ContainsAscii(spx, slen, "Hair") || GpuSkinU16ContainsAscii(spx, slen, "Eye") ||
        GpuSkinU16ContainsAscii(spx, slen, "FgFace") || GpuSkinU16ContainsAscii(spx, slen, "Emi") ||
        GpuSkinU16ContainsAscii(spx, slen, "Glow") || GpuSkinU16ContainsAscii(spx, slen, "Ghost") ||
        GpuSkinU16ContainsAscii(spx, slen, "TrIbl") || GpuSkinU16ContainsAscii(spx, slen, "_Df") ||
        GpuSkinU16ContainsAscii(spx, slen, "Mul") || GpuSkinU16ContainsAscii(spx, slen, "Water") ||
        GpuSkinU16ContainsAscii(spx, slen, "Displacement") ||
        GpuSkinU16ContainsAscii(spx, slen, "SOPos") || GpuSkinU16ContainsAscii(spx, slen, "FRPG_") ||
        GpuSkinU16ContainsAscii(spx, slen, "Grass") || GpuSkinU16ContainsAscii(spx, slen, "Snow") ||
        GpuSkinU16ContainsAscii(spx, slen, "Pom") || GpuSkinU16ContainsAscii(spx, slen, "DOL") ||
        GpuSkinU16ContainsAscii(spx, slen, "_Burn") ||
        GpuSkinU16ContainsAscii(spx, slen, "_Decal") ||
        GpuSkinU16ContainsAscii(spx, slen, "_ZFeather");
    if (is_excluded || !GpuSkinU16ContainsAscii(spx, slen, "ColDifSpcBumpIbl")) {
        out_rej_kind = 2u;
        return;
    }

    out_is_cm_spx = GpuSkinU16ContainsAscii(spx, slen, "_Cm");
    const bool is_cutout = (mat_flags == 4u) || (info8c != 0u);
    out_bucket = is_cutout ? GpuSkinGbufBucket::CutoutIbl : GpuSkinGbufBucket::OpaqueIbl;
    out_rej_kind = 0u;
}

/// Stage 2B RT-only exclusion filter for dynamic/skinned/cloth/rigid submeshes:
/// excludes swaying ground grass, translucent water, stream-out, decals, ghost/VFX layers while
/// admitting solid characters, SSS skin/hair, `_Df` cloth/armor, burning props, and animated `<Obj>`.
[[nodiscard]] inline bool IsRtExcludedDynamicSpx(const char16_t* spx, std::size_t slen) noexcept {
    if (!spx || slen == 0u) {
        return false;
    }
    return GpuSkinU16ContainsAscii(spx, slen, "Grass") ||
           GpuSkinU16ContainsAscii(spx, slen, "Water") ||
           GpuSkinU16ContainsAscii(spx, slen, "SOPos") ||
           GpuSkinU16ContainsAscii(spx, slen, "Ghost") ||
           GpuSkinU16ContainsAscii(spx, slen, "_Decal") ||
           GpuSkinU16ContainsAscii(spx, slen, "_ZFeather");
}

/// 64-byte GPU per-draw descriptor for Skinned G-Buffer MDI (Step 3.2B-2 ready, std430).
/// Pulls `pos/nrm/tan` from `curr_skinned_vb[skinned_vtx_off + v]`, `prev_pos` from
/// `prev_skinned_vb[skinned_vtx_off + v]` (deterministic Character MV, 0 occurrence collisions!),
/// and `uv0/uv1/color` directly from `src_vb0_bda`/`src_vb1_bda` (`0 B` extra vertex VRAM).
struct alignas(16) GpuSkinGbufDrawDesc {
    u64 src_vb0_bda{0u};       ///< +0x00 (8 B): Folded source VB stream 0 BDA
    u64 src_vb1_bda{0u};       ///< +0x08 (8 B): Folded source VB stream 1 BDA (0 if 1-stream)
    u32 skinned_vtx_off{0u};   ///< +0x10 (4 B): Shared base vertex index in `curr` & `prev` VBs
    u32 entity_cb_idx{0u};     ///< +0x14 (4 B): Index into `GpuSkinGbufEntityCb[]`
    u32 bindless_mat_id{0u};   ///< +0x18 (4 B): Set 2 `GpuMaterialEntry` slot
    u32 vfmt_meta{0u};         ///< +0x1c (4 B): `PackGpuSkinGbufVfmtMeta(...)`
    u32 draw_flags{0u};        ///< +0x20 (4 B): b0=prev_valid b1=cull_none b2=cutout b3=blood [8:15]=st_ref [16:23]=mat_id
    u32 index_count{0u};       ///< +0x24 (4 B)
    u32 first_index{0u};       ///< +0x28 (4 B)
    s32 base_vertex{0};        ///< +0x2c (4 B): Base vertex offset into skinned VB
    u32 vb_strides_packed{0u}; ///< +0x30 (4 B): low16 = vb0_stride, high16 = vb1_stride
    u32 env_cube_pair{0u};     ///< +0x34 (4 B): low16 = env0_idx, high16 = env1_idx
    u32 paint_tex_pair{0u};    ///< +0x38 (4 B): low16 = paint_alb_slot, high16 = paint_spec_slot
    float blood_amount{0.0f};  ///< +0x3c (4 B): evalCb[24] (`g_BloodAmount`)
};
static_assert(sizeof(GpuSkinGbufDrawDesc) == 64u);
static_assert(alignof(GpuSkinGbufDrawDesc) == 16u);
static_assert(offsetof(GpuSkinGbufDrawDesc, src_vb0_bda) == 0u);
static_assert(offsetof(GpuSkinGbufDrawDesc, skinned_vtx_off) == 16u);
static_assert(offsetof(GpuSkinGbufDrawDesc, draw_flags) == 32u);
static_assert(offsetof(GpuSkinGbufDrawDesc, vb_strides_packed) == 48u);
static_assert(offsetof(GpuSkinGbufDrawDesc, blood_amount) == 60u);

/// 176-byte std140 per-frame UBO for `skin_gbuf_mdi.{vert,frag}` (Set 0 binding 4).
struct alignas(16) GpuSkinGbufFrameUbo {
    float cur_vp_row0[4]{};
    float cur_vp_row1[4]{};
    float cur_vp_row2[4]{};
    float cur_vp_row3[4]{};
    float prev_vp_row0[4]{};
    float prev_vp_row1[4]{};
    float prev_vp_row2[4]{};
    float prev_vp_row3[4]{};
    float cur_eye_spec[4]{0.0f, 0.0f, 0.0f, 1.0f};   ///< xyz = cur_eye, w = global_spec_scale (PS CB9 dw 12)
    float prev_eye_valid[4]{0.0f, 0.0f, 0.0f, 0.0f}; ///< xyz = prev_eye, w = prev_cam_valid (1.0 / 0.0)
    float screen_lod_mv[4]{0.0f, 0.0f, 1.0f, 0.0f};  ///< x=+w*0.5, y=-h*0.5, z=exp2(SceneMipBias), w=0
};
static_assert(sizeof(GpuSkinGbufFrameUbo) == 176u);
static_assert(alignof(GpuSkinGbufFrameUbo) == 16u);

/// POD camera + PS CB9 packet submitted on CPU 2 (`bb_gx_emit_skin_gbuf_mdi_draw`) right after
/// `0x2219540` (`LightEnvTable::CompactAndAssignIndices`) for the exact `snap_seq`.
struct GpuSkinGbufFrameSubmit {
    u64 snap_seq{0u};
    float vp_row0[4]{};
    float vp_row1[4]{};
    float vp_row2[4]{};
    float vp_row3[4]{};
    float eye_xyz[3]{};
    float global_spec_scale{1.0f};
    float screen_size[2]{};
    u32 flags{0u};
    u32 pad{0u};
};
static_assert(sizeof(GpuSkinGbufFrameSubmit) == 104u);

inline constexpr u32 kMaxGpuSkinGbufDrawsPerFrame = 4'096u;
inline constexpr u32 kMaxGpuSkinGbufEntitiesPerFrame = 1'024u;
inline constexpr u32 kMaxGpuSkinEnvCubeSlots = 32u;  ///< Slot 0 = permanent 1x1x6 black fallback
inline constexpr u32 kMaxGpuSkinPaintTexSlots = 64u; ///< Slot 0 = (0,0,0,1) albedo no-op, Slot 1 = (0,0,0,0) spec no-op
inline constexpr u32 kMaxGpuSkinPaintSlotsPerEntity = 4u; ///< `GXPaintDecalTarget::paint_pairs[0..3]` (`+0x20..+0x38`)
/// Sealed `resolvedMat + 0xe4` (`0xe58540` / `0xede050` `"[PaintDecal] SlotNo"`, range `0..3`).
inline constexpr std::size_t kResolvedMatPaintSlotOffset = 0xe4u;
inline constexpr u32 kGpuSkinPaintNoopPair = (1u << 16u); ///< low16=0 (alb no-op), high16=1 (spec no-op)

[[nodiscard]] constexpr u8 SelectGpuSkinPaintSlot(u32 raw_slot) noexcept {
    return (raw_slot < kMaxGpuSkinPaintSlotsPerEntity)
               ? static_cast<u8>(raw_slot)
               : static_cast<u8>(kMaxGpuSkinPaintSlotsPerEntity);
}

[[nodiscard]] constexpr u32 ResolveGpuSkinPaintPairForSlot(
    const u32 slot_pairs[kMaxGpuSkinPaintSlotsPerEntity], u8 slot_idx) noexcept {
    return (slot_idx < kMaxGpuSkinPaintSlotsPerEntity) ? slot_pairs[slot_idx]
                                                       : kGpuSkinPaintNoopPair;
}

/// Applies the live `Bypass Character Blood (PaintTex)` debug override onto a Skinned G-Buffer
/// draw descriptor: forces both `PaintAlbedo` and `PaintGlossSpec` to permanent no-op fallback
/// slots (`kGpuSkinPaintNoopPair = 1u << 16u`) and zeroes `blood_amount`.
inline void ApplyGpuSkinPaintTexBypass(GpuSkinGbufDrawDesc& dd, bool bypass_paint_tex) noexcept {
    if (bypass_paint_tex) [[unlikely]] {
        dd.paint_tex_pair = kGpuSkinPaintNoopPair;
        dd.blood_amount = 0.0f;
    }
}

/// Deterministic key identifying a visible Skinned G-Buffer MDI submesh across frames so the
/// Unified Draw & MDI Bisector stays stable regardless of worker-thread collection order.
struct GpuSkinGbufBisectKey {
    u64 model_ins_ptr{0u};
    u64 mat_key_hash{0u};
    u32 mesh_idx{0u};
    u32 first_index{0u};
    u32 index_count{0u};
    u32 stable_flags{0u}; ///< bucket | (cull_none << 8) | (stencil_ref << 16)

    [[nodiscard]] constexpr bool operator==(const GpuSkinGbufBisectKey& o) const noexcept {
        return model_ins_ptr == o.model_ins_ptr && mat_key_hash == o.mat_key_hash &&
               mesh_idx == o.mesh_idx && first_index == o.first_index &&
               index_count == o.index_count && stable_flags == o.stable_flags;
    }
};

[[nodiscard]] constexpr GpuSkinGbufBisectKey MakeGpuSkinGbufBisectKey(
    u64 model_ins_ptr, u64 mat_key_hash, u32 mesh_idx, u32 first_index, u32 index_count, u8 bucket,
    u8 cull_none, u8 stencil_ref) noexcept {
    GpuSkinGbufBisectKey k{};
    k.model_ins_ptr = model_ins_ptr;
    k.mat_key_hash = mat_key_hash;
    k.mesh_idx = mesh_idx;
    k.first_index = first_index;
    k.index_count = index_count;
    k.stable_flags = static_cast<u32>(bucket) | (static_cast<u32>(cull_none != 0u ? 1u : 0u) << 8u) |
                     (static_cast<u32>(stencil_ref) << 16u);
    return k;
}

[[nodiscard]] constexpr bool GpuSkinGbufBisectKeyLess(const GpuSkinGbufBisectKey& a,
                                                      const GpuSkinGbufBisectKey& b) noexcept {
    if (a.model_ins_ptr != b.model_ins_ptr) return a.model_ins_ptr < b.model_ins_ptr;
    if (a.mesh_idx != b.mesh_idx) return a.mesh_idx < b.mesh_idx;
    if (a.mat_key_hash != b.mat_key_hash) return a.mat_key_hash < b.mat_key_hash;
    if (a.first_index != b.first_index) return a.first_index < b.first_index;
    if (a.index_count != b.index_count) return a.index_count < b.index_count;
    return a.stable_flags < b.stable_flags;
}

/// Returns the 1-based ordinal of `key` inside a sorted, deduplicated frozen bisect snapshot,
/// or `0u` if absent.
[[nodiscard]] inline u32 FindGpuSkinGbufBisectOrdinal(
    const std::vector<GpuSkinGbufBisectKey>& sorted_frozen_keys,
    const GpuSkinGbufBisectKey& key) noexcept {
    const auto it = std::lower_bound(sorted_frozen_keys.begin(), sorted_frozen_keys.end(), key,
                                     GpuSkinGbufBisectKeyLess);
    if (it != sorted_frozen_keys.end() && *it == key) {
        return static_cast<u32>(std::distance(sorted_frozen_keys.begin(), it)) + 1u;
    }
    return 0u;
}

/// Returns true iff `ordinal_1based` falls inside the clamped `[raw_min..raw_max]` skip slice.
[[nodiscard]] constexpr bool ShouldSkipGpuSkinGbufBisectOrdinal(
    u32 ordinal_1based, u32 total_visible, int raw_min, int raw_max) noexcept {
    if (ordinal_1based == 0u || total_visible == 0u || raw_min < 1 || raw_max < raw_min) {
        return false;
    }
    const u32 lo = std::clamp<u32>(static_cast<u32>(raw_min), 1u, total_visible);
    const u32 hi = std::clamp<u32>(static_cast<u32>(raw_max), lo, total_visible);
    return ordinal_1based >= lo && ordinal_1based <= hi;
}

/// Multi-pin entry for Skinned G-Buffer MDI Draw Bisector (up to 64 stable `GpuSkinGbufBisectKey` pins).
inline constexpr u32 kMaxGpuSkinGbufPinnedDraws = 64u;

struct GpuSkinGbufPinEntry {
    GpuSkinGbufBisectKey key{};
    u32 orig_ordinal{0u};
};

[[nodiscard]] inline bool IsGpuSkinGbufKeyPinned(const GpuSkinGbufPinEntry* pins, std::size_t count,
                                                 const GpuSkinGbufBisectKey& key) noexcept {
    for (std::size_t i = 0u; i < count; ++i) {
        if (pins[i].key == key) {
            return true;
        }
    }
    return false;
}

/// Result returned by `CollectGpuSkinningGbufGlobal` to `0x224df10` for safe legacy G-Buffer skip.
struct GpuSkinGbufCollectResult {
    bool skip_entire_gbuf_emit{false}; ///< Every visible `mat_mask & 5` submesh covered -> skip `{4,5,*}`
    u64 clear_vis_lo{0ULL};            ///< Covered submesh bits [0..63] to clear on `{4,5,*}` ONLY
    u64 clear_vis_hi{0ULL};            ///< Covered submesh bits [64..127] to clear on `{4,5,*}` ONLY
};

/// Pure gate helper: true iff active Skinned G-Buffer MDI rendering & CPU-1 legacy skipping are armed.
[[nodiscard]] constexpr bool IsGpuSkinGbufMdiSkipEffective(
    GpuSkinningMode skin_mode, GpuSkinGbufMode gbuf_mode, bool gbuf_force_legacy,
    bool master_force_legacy = false) noexcept {
    return (skin_mode == GpuSkinningMode::Active) && (gbuf_mode == GpuSkinGbufMode::Active) &&
           !gbuf_force_legacy && !master_force_legacy;
}

// ============================================================================
// Step 3.2D: 720p Skinned Motion Blur / Object-Velocity Pass MDI (`Pass 0x2e` / `subPass=0x2f`)
// ============================================================================

/// Compact 16-byte per-draw descriptor for `skin_vel_mdi.vert` (Set 0 binding 2, std430).
struct alignas(16) GpuSkinVelDrawDesc {
    u32 skinned_vtx_off{0u}; ///< +0x00 (4 B): Shared base vertex index in `curr` & `prev` skinned VBs
    u32 draw_flags{0u};      ///< +0x04 (4 B): bit 0 = prev_valid
    u32 pad0{0u};            ///< +0x08 (4 B)
    u32 pad1{0u};            ///< +0x0c (4 B)
};
static_assert(sizeof(GpuSkinVelDrawDesc) == 16u);
static_assert(alignof(GpuSkinVelDrawDesc) == 16u);
static_assert(offsetof(GpuSkinVelDrawDesc, skinned_vtx_off) == 0u);
static_assert(offsetof(GpuSkinVelDrawDesc, draw_flags) == 4u);

/// 176-byte std140 per-frame UBO for `skin_vel_mdi.{vert,frag}` (Set 0 binding 3).
struct alignas(16) GpuSkinVelFrameUbo {
    float cur_vp_row0[4]{};
    float cur_vp_row1[4]{};
    float cur_vp_row2[4]{};
    float cur_vp_row3[4]{};
    float prev_vp_row0[4]{};
    float prev_vp_row1[4]{};
    float prev_vp_row2[4]{};
    float prev_vp_row3[4]{};
    float cur_eye_pad[4]{0.0f, 0.0f, 0.0f, 0.0f};    ///< xyz = cur_eye, w = 0
    float prev_eye_valid[4]{0.0f, 0.0f, 0.0f, 0.0f}; ///< xyz = prev_eye, w = prev_cam_valid (1/0)
    float vel_params[4]{4.0f, 4.0f, 1.0f, 0.0f};     ///< xy = enc_scale, z = obj_fps_scale, w = 0
};
static_assert(sizeof(GpuSkinVelFrameUbo) == 176u);
static_assert(alignof(GpuSkinVelFrameUbo) == 16u);

/// 200-byte POD camera + explicit Pass `0x2e` `velWrap`/`halfDepth` GNM descriptor packet
/// submitted on CPU 2 (`bb_gx_emit_skin_vel_mdi_draw`) at `(subPass=0x2f, phase=1)` completely
/// independently of `Skinned G-Buffer` (`BB_GPU_SKIN_GBUF=0`) and CPU 2's lazy OM cache flush.
struct GpuSkinVelFrameSubmit {
    u64 snap_seq{0u};
    float vp_row0[4]{};
    float vp_row1[4]{};
    float vp_row2[4]{};
    float vp_row3[4]{};
    float eye_xyz[3]{};
    u32 flags{0u};
    u32 scene_width{0u};       ///< Main scene width from camCb dw 4 (half-res guard fallback)
    u32 scene_height{0u};      ///< Main scene height from camCb dw 5 (half-res guard fallback)
    u32 vel_rt_regs[11]{};     ///< Raw 11-dword Gnm::RenderTarget at `*(viewBytes+0xd10)+0x10`
    u32 depth_rt_regs[13]{};   ///< Raw 13-dword Gnm::DepthRenderTarget at `*(viewBytes+0xd20)+0x10`
    u32 targets_valid{0u};     ///< 1 when both `velWrap` and `halfDepth` descriptors were captured
    u32 pad0{0u};
};
static_assert(sizeof(GpuSkinVelFrameSubmit) == 200u);
static_assert(offsetof(GpuSkinVelFrameSubmit, vel_rt_regs) == 0x60u);
static_assert(offsetof(GpuSkinVelFrameSubmit, depth_rt_regs) == 0x8cu);
static_assert(offsetof(GpuSkinVelFrameSubmit, targets_valid) == 0xc0u);

/// Unpacked explicit Pass `0x2e` raw target registers peeked by `DirectSkinVelMdiDraw` on CPU 3.
struct GpuSkinVelRawTargets {
    u32 vel_rt_regs[11]{};
    u32 depth_rt_regs[13]{};
    u32 scene_width{0u};
    u32 scene_height{0u};
    bool valid{false};
};

/// Defense-in-depth guard ensuring `DirectSkinVelMdiDraw` ONLY ever renders to matching half-res
/// `(velWrap, halfDepth)` attachments and can NEVER accidentally paint onto the full-res HDR scene.
[[nodiscard]] constexpr bool IsValidGpuSkinVelHalfResTarget(u32 color_w, u32 color_h, u32 depth_w,
                                                            u32 depth_h, u32 main_scene_w,
                                                            u32 main_scene_h) noexcept {
    if (color_w == 0u || color_h == 0u || color_w != depth_w || color_h != depth_h) {
        return false;
    }
    if (main_scene_w > 0u && main_scene_h > 0u) {
        if (color_w >= main_scene_w || color_h >= main_scene_h) {
            return false;
        }
        // Allow up to +16 px tolerance on 2x dimensions for odd resolutions / GNM 8-px tile padding
        // (e.g. 1680x1050 -> 840x528, 1366x768 -> 688x384).
        if (color_w * 2u > main_scene_w + 16u || color_h * 2u > main_scene_h + 16u) {
            return false;
        }
    }
    return true;
}

inline constexpr u32 kMaxGpuSkinVelDrawsPerFrame = 4'096u;

/// Result returned by `CollectGpuSkinningVelGlobal` to `0x224df10` (`game_engine_adhoc_gx.cpp:7057`)
/// for safe full or partial selective skip of `b_vel{0x2fu, 7u, 0xffu}`.
struct GpuSkinVelCollectResult {
    bool skip_entire_vel_emit{false}; ///< Every visible `b_vel` submesh covered -> skip `emit_buckets`
    u64 clear_vis_lo{0ULL};           ///< Covered submesh bits [0..63] to mask out of `vel_bundle`
    u64 clear_vis_hi{0ULL};           ///< Covered submesh bits [64..127] to mask out of `vel_bundle`
};

/// Pure live-A/B gate: true iff 720p Skinned Velocity MDI rendering & CPU-1 skip are armed.
[[nodiscard]] constexpr bool IsGpuSkinVelMdiSkipEffective(
    GpuSkinningMode skin_mode, bool vel_env_enabled, bool native_postfx_active,
    bool vel_force_legacy, bool master_force_legacy = false) noexcept {
    return (skin_mode == GpuSkinningMode::Active) && vel_env_enabled && native_postfx_active &&
           !vel_force_legacy && !master_force_legacy;
}

/// Returns true when `VkGpuSkinningPass::ExecuteCompute` should skip dispatching
/// `gpu_skinning.comp` (`0.00 ms` GPU) because GPU skinning is forced to Legacy A/B mode and no
/// skinned MDI consumer (Shadow, G-Buffer, Velocity) is active or has in-flight recorded draws.
/// Audit mode (`BB_GPU_SKINNING=2`) ALWAYS runs compute skinning so CPU-ref verification works.
[[nodiscard]] constexpr bool ShouldSkipGpuSkinningCompute(GpuSkinningMode mode,
                                                          bool master_force_legacy,
                                                          bool gbuf_active, bool vel_active,
                                                          bool snap_has_mdi_draws = false) noexcept {
    if (mode == GpuSkinningMode::Off) {
        return true;
    }
    if (mode == GpuSkinningMode::Audit) {
        return false;
    }
    if (snap_has_mdi_draws) {
        return false;
    }
    return master_force_legacy && !gbuf_active && !vel_active;
}

/// Sealed `shader_pass == 7` (`pass_kind == 1`, `b_vel{0x2fu, 7u, 0xffu}`) material predicate for
/// GPU-skinned character/enemy/weapon meshes on `layer == 2u`: admits opaque (`0x01`), cutout
/// (`0x04`), and emissive (`0x80`) character materials (all of which emit `vs 855f61b6` ->
/// `ps_749e4f9e` / `ps_b25e4fae` solid silhouettes in Pass `0x2e`), while keeping translucent
/// (`0x02`), special (`0x08`/`0x40`), and non-standard `.spx` materials cleanly on legacy.
[[nodiscard]] inline bool IsGpuSkinVelMaterial(const char16_t* spx, std::size_t slen,
                                               u32 mat_flags) noexcept {
    if (mat_flags != 1u && mat_flags != 4u && mat_flags != 0x80u) {
        return false;
    }
    if (!spx || slen == 0u) {
        return false;
    }
    const bool is_excluded =
        GpuSkinU16ContainsAscii(spx, slen, "Ghost") ||
        GpuSkinU16ContainsAscii(spx, slen, "Water") ||
        GpuSkinU16ContainsAscii(spx, slen, "Displacement") ||
        GpuSkinU16ContainsAscii(spx, slen, "SOPos") ||
        GpuSkinU16ContainsAscii(spx, slen, "FRPG_") ||
        GpuSkinU16ContainsAscii(spx, slen, "Grass") ||
        GpuSkinU16ContainsAscii(spx, slen, "Snow");
    return !is_excluded;
}

/// Pure sort-key comparator for 720p Skinned Velocity MDI draws: orders strictly by
/// `(cull_none, ib_handle_raw, ib_offset, is_u32)` -> at most 2 PSO binds (`CullBack`, `CullNone`).
struct GpuSkinVelSortKey {
    u8 cull_none{0u};
    u8 is_u32{0u};
    u64 ib_handle_raw{0u};
    u64 ib_offset{0u};
};

[[nodiscard]] constexpr bool GpuSkinVelSortLess(const GpuSkinVelSortKey& a,
                                                const GpuSkinVelSortKey& b) noexcept {
    if (a.cull_none != b.cull_none) return a.cull_none < b.cull_none;
    if (a.ib_handle_raw != b.ib_handle_raw) return a.ib_handle_raw < b.ib_handle_raw;
    if (a.ib_offset != b.ib_offset) return a.ib_offset < b.ib_offset;
    return a.is_u32 < b.is_u32;
}

/// Pure selective-skip decision helper for `b_vel{0x2fu, 7u, 0xffu}` (mirrors `0x224df10:7057`).
struct GpuSkinVelSkipApplyOut {
    bool skip_entire{false};
    bool partial_mask{false};
    bool force_op3_single{false};
    u64 remaining_vis_lo{0ULL};
    u64 remaining_vis_hi{0ULL};
};

[[nodiscard]] constexpr GpuSkinVelSkipApplyOut ApplySkinVelSelectiveSkip(
    u64 orig_vis_lo, u64 orig_vis_hi, const GpuSkinVelCollectResult& res) noexcept {
    GpuSkinVelSkipApplyOut out{};
    out.remaining_vis_lo = orig_vis_lo;
    out.remaining_vis_hi = orig_vis_hi;
    if (res.skip_entire_vel_emit) {
        out.skip_entire = true;
        out.remaining_vis_lo = 0ULL;
        out.remaining_vis_hi = 0ULL;
        return out;
    }
    if ((res.clear_vis_lo | res.clear_vis_hi) != 0ULL) {
        out.partial_mask = true;
        out.force_op3_single = true;
        out.remaining_vis_lo = orig_vis_lo & ~res.clear_vis_lo;
        out.remaining_vis_hi = orig_vis_hi & ~res.clear_vis_hi;
    }
    return out;
}

/// Exact 1:1 CPU reference for `skin_vel_mdi.{vert,frag}` + `ps_749e4f9e.frag` / `ps_b25e4fae.frag`
/// encoding (matches `Rasterizer::FrameMbFpsQ4()` Q4.4 quantization and `!prev_valid` guard).
struct GpuSkinVelPixelOut {
    float r{0.5f};
    float g{0.5f};
    float b{0.0f};
    float a{1.0f};
};

[[nodiscard]] inline float DecodeMbFpsScaleFromQ4(u8 mb_fps_q4) noexcept {
    const float fps_q = static_cast<float>(mb_fps_q4) * 0.0625f;
    return (fps_q >= 1.0f) ? fps_q : 1.0f;
}

[[nodiscard]] inline GpuSkinVelPixelOut EvaluateSkinVelPixelCpu(
    const float cur_clip[4], const float prev_clip_in[4], const float enc_scale[2], u8 mb_fps_q4,
    bool draw_prev_valid, bool cam_prev_valid) noexcept {
    const float obj_fps_scale = DecodeMbFpsScaleFromQ4(mb_fps_q4);
    const float cw = cur_clip[3];
    const float cur_ndc_x = (cw > 1e-5f) ? (cur_clip[0] / cw) : 0.0f;
    const float cur_ndc_y = (cw > 1e-5f) ? (cur_clip[1] / cw) : 0.0f;
    float prev_ndc_x = cur_ndc_x;
    float prev_ndc_y = cur_ndc_y;
    if (draw_prev_valid && cam_prev_valid && prev_clip_in[3] > 1e-5f) {
        prev_ndc_x = prev_clip_in[0] / prev_clip_in[3];
        prev_ndc_y = prev_clip_in[1] / prev_clip_in[3];
    }
    const float vx =
        std::clamp((enc_scale[0] * (cur_ndc_x - prev_ndc_x) * obj_fps_scale) * 0.5f + 0.5f, 0.0f,
                   1.0f);
    const float vy =
        std::clamp((enc_scale[1] * (cur_ndc_y - prev_ndc_y) * obj_fps_scale) * 0.5f + 0.5f, 0.0f,
                   1.0f);
    const float depth_norm = cw / (10.0f + cw);
    return GpuSkinVelPixelOut{vx, vy, depth_norm, 1.0f};
}

/// Valid PS4 GCN `DST_SEL` component swizzle (`gpu/gcn/formats.h:97-104`, 1:1 `vk_bindless_registry.cpp`):
/// `0=Zero, 1=One, 4=Red, 5=Green, 6=Blue, 7=Alpha` (`2` and `3` are reserved/invalid).
[[nodiscard]] constexpr bool IsValidGcnCompSwizzle(u32 sel) noexcept {
    return sel <= 7u && sel != 2u && sel != 3u;
}

/// Pure sort-key comparator for Skinned G-Buffer MDI draws: orders strictly by
/// `(bucket, cull_none, stencil_ref, ib_handle_raw, ib_offset, is_u32)` to minimize PSO binds,
/// `vkCmdSetStencilReference`, and IB rebinds inside a single pass.
struct GpuSkinGbufSortKey {
    u8 bucket{0u};
    u8 cull_none{0u};
    u8 stencil_ref{0x09u};
    u8 is_u32{0u};
    u64 ib_handle_raw{0u};
    u64 ib_offset{0u};
};

[[nodiscard]] constexpr bool GpuSkinGbufSortLess(const GpuSkinGbufSortKey& a,
                                                 const GpuSkinGbufSortKey& b) noexcept {
    if (a.bucket != b.bucket) return a.bucket < b.bucket;
    if (a.cull_none != b.cull_none) return a.cull_none < b.cull_none;
    if (a.stencil_ref != b.stencil_ref) return a.stencil_ref < b.stencil_ref;
    if (a.ib_handle_raw != b.ib_handle_raw) return a.ib_handle_raw < b.ib_handle_raw;
    if (a.ib_offset != b.ib_offset) return a.ib_offset < b.ib_offset;
    return a.is_u32 < b.is_u32;
}

/// Pure CPU mirror of `ps_e21e283a` / `ps_70bb42af` `PaintTex` blood/mud blend formula
/// (verifies exact algebraic no-op when `paint_alb=(0,0,0,1)` and `paint_gs=(0,0)`).
struct GpuSkinPaintBlendOut {
    float albedo[3]{};
    float f0[3]{};
    float gloss{0.0f};
};

[[nodiscard]] constexpr GpuSkinPaintBlendOut EvaluateSkinPaintBlendCpu(
    const float base_rgb[3], const float f0_base[3], float shin_x, float gloss_scale,
    float det_w, const float paint_alb[4], const float paint_gs[2]) noexcept {
    GpuSkinPaintBlendOut out{};
    if (det_w != 0.0f) {
        const float pa = paint_alb[3];
        for (int i = 0; i < 3; ++i) {
            out.albedo[i] = det_w * ((pa * base_rgb[i] + paint_alb[i]) - base_rgb[i]) + base_rgb[i];
            const float gs_sq = paint_gs[1] * paint_gs[1];
            out.f0[i] = det_w * ((pa * f0_base[i] + gs_sq) - f0_base[i]) + f0_base[i];
        }
        out.gloss = (det_w * ((pa * shin_x + paint_gs[0]) - shin_x) + shin_x) * gloss_scale;
    } else {
        for (int i = 0; i < 3; ++i) {
            out.albedo[i] = base_rgb[i];
            out.f0[i] = f0_base[i];
        }
        out.gloss = shin_x * gloss_scale;
    }
    return out;
}

/// 96-byte GPU per-entity G-Buffer shading CB (`game_engine_adhoc_gx.cpp:800-962` `FillInstanceRow`
/// 1:1 parity: SH L1 + dual EnvMap weights + Blood/Alpha/RT1.z/Dither + live `LightEnvTable` `mat_id`).
struct alignas(16) GpuSkinGbufEntityCb {
    float sh_r[4]{};                   ///< +0x00 (16 B): L1 Spherical Harmonics Red (`out_inst_row + 0x90`)
    float sh_g[4]{};                   ///< +0x10 (16 B): L1 Spherical Harmonics Green (`+0xa0`)
    float sh_b[4]{};                   ///< +0x20 (16 B): L1 Spherical Harmonics Blue (`+0xb0`)
    float env_w[4]{0.0f, 1.0f, 1.0f, 1.0f}; ///< +0x30 (16 B): `{blend, env0_s, env1_s, RT5.w}` (`item_env+0x14c`: `x=envMapInterpRatio`, `y=scale0` for `T#30`/`env0`, `z=scale1` for `T#31`/`env1`)
    float blood_alpha_rt1z_dith[4]{0.0f, 1.0f, 1.0f, 0.0f}; ///< +0x40 (16 B): `{blood_amt, inst_alpha, rt1_z, dither_scale}`
    u32 mat_id_u8{0u};                 ///< +0x50 (4 B): Live `LightEnvTable` `lset` (`RT3.w`)
    u32 stencil_ref{0x09u};            ///< +0x54 (4 B): Sealed G-Buffer stencil reference (`0x09` default)
    u32 flags{0u};                     ///< +0x58 (4 B): b0=prev_valid b1=blood_nz b2=tex_ovr b3=param_ovr b4=mod_lst
    u32 env_dims_packed{0x00010001u};  ///< +0x5c (4 B): low16 = env0_dim, high16 = env1_dim (eliminates per-pixel TXQ textureSize)
};
static_assert(sizeof(GpuSkinGbufEntityCb) == 96u);
static_assert(alignof(GpuSkinGbufEntityCb) == 16u);
static_assert(offsetof(GpuSkinGbufEntityCb, env_w) == 48u);
static_assert(offsetof(GpuSkinGbufEntityCb, blood_alpha_rt1z_dith) == 64u);
static_assert(offsetof(GpuSkinGbufEntityCb, mat_id_u8) == 80u);

/// Sealed dual-EnvMap IBL blend weights matching `eboot.bin` (`0x22efbf0 -> 0x22f3c40..0x22f3d14`)
/// and `skin_gbuf_mdi_{opaque,cutout}.frag`:
///   - `T#30` (`env0`, primary zone cubemap) receives `c_env0 = (1 - blend) * scale0`
///   - `T#31` (`env1`, secondary/default cubemap) receives `c_env1 = blend * scale1`
[[nodiscard]] constexpr std::array<float, 2> ComputeGpuSkinEnvBlendWeights(float blend,
                                                                           float scale0,
                                                                           float scale1) noexcept {
    return {(1.0f - blend) * scale0, blend * scale1};
}

/// CPU-1 / CPU-3 Skinned G-Buffer Dry-Run Audit rejection & coverage breakdown (`[gbuf_audit]`).
struct GpuSkinGbufAuditStats {
    u64 gbuf_submeshes_total{0u};
    u64 eligible_opaque{0u};
    u64 eligible_cutout{0u};
    u64 prev_valid_eligible{0u};
    u64 rej_layer{0u};
    u64 rej_cloth{0u};
    u64 rej_chrmake{0u};
    u64 rej_vfmt_uv{0u};
    u64 rej_mat_unsup{0u};
    u64 rej_spx_unsup{0u};
    u64 rej_special_stencil{0u};
    u64 rej_mod_override{0u};
    u64 rej_ib_unsup{0u};
    u64 rej_budget{0u};
    u64 rej_not_skinned{0u};
    u64 rej_noskin_task{0u};
    u64 rej_bindless_pend{0u};
    u64 obs_cm_spx{0u};
    u64 obs_blood_nonzero{0u};
    u64 obs_tex_ovr{0u};
    u64 obs_param_ovr{0u};
    u64 obs_mod_listener{0u};
    std::array<u64, 8> st_hist{}; ///< Histogram of eligible G-Buffer stencil refs `0x08..0x0f`
};

/// Live G-Buffer target state observed on CPU 3 (`6-MRT 0x3F` vs `7-MRT 0xBF` ObjectMotion).
struct GpuSkinGbufTargetAudit {
    u32 width{0u};
    u32 height{0u};
    u32 mrt_mask{0u};
    u32 color_count{0u};
    bool proxy_active{false};
    bool has_depth{false};
    bool has_stencil{false};
    bool obj_motion_active{false};
    u8 live_stencil_ref{0u};
    u8 live_stencil_wmask{0u};
    bool live_stencil_enable{false};
    bool valid{false};
};

/// Exact 1:1 CPU reference for deterministic per-vertex Character Motion Vectors written to
/// `RT7` (`0xBF`, `VK_FORMAT_R32G32_UINT`, matching `InjectFragmentMotionRg32ui` in
/// `native_shaders.cpp:1514-1540` and `camera_motion.comp:96-117`).
/// When `prev_valid == false` or either clip `w <= 1e-5`, encodes `depth_bits = bit_cast<u32>(-1.0f)`
/// so `camera_motion.comp` falls back cleanly to full-precision camera motion + Pass `0x2e` `velWrap`.
struct GpuSkinMotionPixelOut {
    float dx_px{0.0f};
    float dy_px{0.0f};
    u32 depth_bits{0xBF800000u}; ///< `-1.0f` when invalid, `bit_cast<u32>(frag_z)` when valid
    bool valid{false};
};

[[nodiscard]] inline GpuSkinMotionPixelOut ComputeDeterministicMotionSampleCpu(
    const float cur_clip[4], const float prev_clip[4], float xscale, float yscale, float frag_z,
    bool prev_valid) noexcept {
    GpuSkinMotionPixelOut out{};
    constexpr float kEps = 1e-5f;
    if (!prev_valid || cur_clip[3] <= kEps || prev_clip[3] <= kEps) {
        return out;
    }
    const float ndc_cx = cur_clip[0] / cur_clip[3];
    const float ndc_cy = cur_clip[1] / cur_clip[3];
    const float ndc_px = prev_clip[0] / prev_clip[3];
    const float ndc_py = prev_clip[1] / prev_clip[3];
    out.dx_px = (ndc_px - ndc_cx) * xscale;
    out.dy_px = (ndc_py - ndc_cy) * yscale;
    std::memcpy(&out.depth_bits, &frag_z, sizeof(u32));
    out.valid = true;
    return out;
}

/// Result returned by `CollectGpuSkinningModelGlobal` to `0x224df10` for legacy shadow skip control.
struct GpuSkinShadowCollectResult {
    bool skip_entire_shadow_emit{false}; ///< Every visible shadow submesh covered -> skip `emit_buckets`
    u64 clear_vis_lo{0ULL};              ///< Covered submesh bits [0..63] to mask out of `bundle.p38_vis_lo`
    u64 clear_vis_hi{0ULL};              ///< Covered submesh bits [64..127] to mask out of `bundle.p40_vis_hi`
};

/// Helper packing functions for `GpuSkinDispatchTask`.
[[nodiscard]] constexpr u32 PackGpuSkinStrides(u16 vb0_stride, u16 vb1_stride) noexcept {
    return static_cast<u32>(vb0_stride) | (static_cast<u32>(vb1_stride) << 16u);
}

[[nodiscard]] constexpr u32 PackGpuSkinAttr0(u8 pos_off, u8 nrm_off, u8 tan_off,
                                             u8 bone_i_off) noexcept {
    return static_cast<u32>(pos_off) | (static_cast<u32>(nrm_off) << 8u) |
           (static_cast<u32>(tan_off) << 16u) | (static_cast<u32>(bone_i_off) << 24u);
}

[[nodiscard]] constexpr u32 PackGpuSkinAttr1(u8 bone_w_off, u16 flags) noexcept {
    return static_cast<u32>(bone_w_off) | (static_cast<u32>(flags) << 16u);
}

/// Deterministic per-entity, per-submesh identity key (eliminates `occurrence` collisions across
/// identical enemies standing side-by-side at a bonfire!).
struct GpuSkinEntityKey {
    u64 model_ins_ptr{0u}; ///< Persistent `GXModelIns*` address (unique per spawned character/part)
    u64 model_res_ptr{0u}; ///< `GXModelMeshResource*` address (disambiguates recycled/reloaded assets)
    u32 mesh_idx{0u};      ///< FLVER mesh index within `model_res`
    u32 vertex_count{0u};  ///< Vertex count (guards against mesh replacement)

    [[nodiscard]] bool operator==(const GpuSkinEntityKey& o) const noexcept {
        return model_ins_ptr == o.model_ins_ptr && model_res_ptr == o.model_res_ptr &&
               mesh_idx == o.mesh_idx && vertex_count == o.vertex_count;
    }
};

struct GpuSkinEntityKeyHash {
    [[nodiscard]] std::size_t operator()(const GpuSkinEntityKey& k) const noexcept {
        u64 h = k.model_ins_ptr * 0x9e3779b97f4a7c15ULL;
        h ^= (k.model_res_ptr + 0xbf58476d1ce4e5b9ULL + (h << 6u) + (h >> 2u));
        const u64 mv = (static_cast<u64>(k.mesh_idx) << 32u) | static_cast<u64>(k.vertex_count);
        h ^= (mv * 0x94d049bb133111ebULL);
        h ^= h >> 30u;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27u;
        h *= 0x94d049bb133111ebULL;
        h ^= h >> 31u;
        return static_cast<std::size_t>(h);
    }
};

/// Deterministic `curr/prev` vertex-pool allocator with adjacent free-range coalescing and
/// frame-age retirement (zero VRAM leaks across teleports and enemy despawns).
///
/// Each live `(model_ins, model_res, mesh_idx)` owns ONE fixed vertex interval `[vtx_offset, count)`
/// in BOTH ping-pong VBs (`vb_pool[0]` and `vb_pool[1]`). When touched on consecutive frames
/// (`last_frame == frame - 1`), `prev_valid` is guaranteed true at the exact same `vtx_offset` in the
/// previous bank!
class GpuSkinSlotAllocator {
public:
    struct AcquireResult {
        bool ok{false};
        bool prev_valid{false};
        u32 slot_id{0u};
        u32 vtx_offset{0u};
        u32 stationary_frames{0u}; ///< Consecutive frames with bit-identical `bone_hash` (0 = moving/new)
    };

    explicit GpuSkinSlotAllocator(u32 capacity_vertices = 0u,
                                  u32 retire_grace_frames = kGpuSkinningRetireGraceFrames) {
        Reset(capacity_vertices, retire_grace_frames);
    }

    void Reset(u32 capacity_vertices, u32 retire_grace_frames = kGpuSkinningRetireGraceFrames) {
        capacity_ = capacity_vertices;
        retire_grace_ = retire_grace_frames;
        used_vertices_ = 0u;
        next_slot_id_ = 1u;
        total_allocs_ = 0u;
        total_retires_ = 0u;
        slots_.clear();
        free_ranges_.clear();
        if (capacity_ > 0u) {
            free_ranges_.push_back(FreeRange{0u, capacity_});
        }
    }

    [[nodiscard]] AcquireResult Acquire(const GpuSkinEntityKey& key, u64 frame_idx,
                                        u64 bone_hash = 0u) {
        AcquireResult res{};
        if (key.vertex_count == 0u || capacity_ == 0u) {
            return res;
        }
        auto it = slots_.find(key);
        if (it != slots_.end()) {
            SlotEntry& e = it->second;
            res.ok = true;
            // `prev_valid` holds iff the previous frame (`frame_idx - 1`) also wrote this exact slot
            // into the opposite ping-pong bank (handles first frame, respawn, and teleport cleanly).
            res.prev_valid = (frame_idx > 0u && e.last_frame + 1ULL == frame_idx);
            if (res.prev_valid && bone_hash != 0u && bone_hash == e.last_bone_hash) {
                e.stationary_frames = std::min<u32>(e.stationary_frames + 1u, 1024u);
            } else {
                e.stationary_frames = 0u;
                e.last_bone_hash = bone_hash;
            }
            res.slot_id = e.slot_id;
            res.vtx_offset = e.vtx_offset;
            res.stationary_frames = e.stationary_frames;
            e.last_frame = frame_idx;
            return res;
        }

        auto try_alloc_first_fit = [&]() -> AcquireResult {
            AcquireResult r{};
            for (std::size_t i = 0; i < free_ranges_.size(); ++i) {
                if (free_ranges_[i].count >= key.vertex_count) {
                    const u32 off = free_ranges_[i].offset;
                    if (free_ranges_[i].count == key.vertex_count) {
                        free_ranges_.erase(free_ranges_.begin() + static_cast<std::ptrdiff_t>(i));
                    } else {
                        free_ranges_[i].offset += key.vertex_count;
                        free_ranges_[i].count -= key.vertex_count;
                    }
                    const u32 sid = next_slot_id_++;
                    if (next_slot_id_ == 0u) {
                        next_slot_id_ = 1u;
                    }
                    slots_.emplace(key,
                                   SlotEntry{sid, off, key.vertex_count, frame_idx, bone_hash, 0u});
                    used_vertices_ += key.vertex_count;
                    ++total_allocs_;
                    r.ok = true;
                    r.prev_valid = false;
                    r.slot_id = sid;
                    r.vtx_offset = off;
                    r.stationary_frames = 0u;
                    return r;
                }
            }
            return r;
        };

        // First-fit allocation from sorted free ranges (256K-1M pool has tiny free-list count).
        res = try_alloc_first_fit();
        if (res.ok) {
            return res;
        }

        // On-demand stale eviction: if grace-period slots from earlier frames (`last_frame <
        // frame_idx`) occupy the pool, reclaim oldest unseen slots first (NEVER touching slots
        // already live in `frame_idx`) so live shadow/G-Buffer tasks never fail due to grace churn.
        while (true) {
            auto oldest_it = slots_.end();
            for (auto sit = slots_.begin(); sit != slots_.end(); ++sit) {
                if (sit->second.last_frame < frame_idx) {
                    if (oldest_it == slots_.end() ||
                        sit->second.last_frame < oldest_it->second.last_frame) {
                        oldest_it = sit;
                    }
                }
            }
            if (oldest_it == slots_.end()) {
                break;
            }
            ReleaseRange(oldest_it->second.vtx_offset, oldest_it->second.vtx_count);
            used_vertices_ -= oldest_it->second.vtx_count;
            ++total_retires_;
            slots_.erase(oldest_it);
            res = try_alloc_first_fit();
            if (res.ok) {
                return res;
            }
        }
        return res;
    }

    /// Retires any slot unseen for `> retire_grace_frames` frames and coalesces returned ranges.
    u32 RetireStale(u64 current_frame) {
        u32 retired = 0u;
        for (auto it = slots_.begin(); it != slots_.end();) {
            const SlotEntry& e = it->second;
            if (current_frame > e.last_frame &&
                (current_frame - e.last_frame) > static_cast<u64>(retire_grace_)) {
                ReleaseRange(e.vtx_offset, e.vtx_count);
                used_vertices_ -= e.vtx_count;
                ++retired;
                ++total_retires_;
                it = slots_.erase(it);
            } else {
                ++it;
            }
        }
        return retired;
    }

    [[nodiscard]] u32 CapacityVertices() const noexcept { return capacity_; }
    [[nodiscard]] u32 UsedVertices() const noexcept { return used_vertices_; }
    [[nodiscard]] u32 ActiveSlotCount() const noexcept {
        return static_cast<u32>(slots_.size());
    }
    [[nodiscard]] u32 FreeRangeCount() const noexcept {
        return static_cast<u32>(free_ranges_.size());
    }
    [[nodiscard]] u64 TotalAllocs() const noexcept { return total_allocs_; }
    [[nodiscard]] u64 TotalRetires() const noexcept { return total_retires_; }

private:
    struct SlotEntry {
        u32 slot_id{0u};
        u32 vtx_offset{0u};
        u32 vtx_count{0u};
        u64 last_frame{0u};
        u64 last_bone_hash{0u};
        u32 stationary_frames{0u};
    };

    struct FreeRange {
        u32 offset{0u};
        u32 count{0u};
    };

    void ReleaseRange(u32 offset, u32 count) {
        if (count == 0u) {
            return;
        }
        auto pos = std::lower_bound(
            free_ranges_.begin(), free_ranges_.end(), offset,
            [](const FreeRange& r, u32 off) { return r.offset < off; });
        pos = free_ranges_.insert(pos, FreeRange{offset, count});

        // Coalesce with right neighbor.
        if (pos + 1 != free_ranges_.end() && pos->offset + pos->count == (pos + 1)->offset) {
            pos->count += (pos + 1)->count;
            free_ranges_.erase(pos + 1);
        }
        // Coalesce with left neighbor.
        if (pos != free_ranges_.begin() && (pos - 1)->offset + (pos - 1)->count == pos->offset) {
            (pos - 1)->count += pos->count;
            free_ranges_.erase(pos);
        }
    }

    u32 capacity_{0u};
    u32 retire_grace_{kGpuSkinningRetireGraceFrames};
    u32 used_vertices_{0u};
    u32 next_slot_id_{1u};
    u64 total_allocs_{0u};
    u64 total_retires_{0u};
    std::unordered_map<GpuSkinEntityKey, SlotEntry, GpuSkinEntityKeyHash> slots_;
    std::vector<FreeRange> free_ranges_;
};

/// Exact `seq`-indexed CPU-1 -> CPU-3 snapshot handoff ring (`Capacity = 16`).
/// Guarantees zero frame lag (`drop == 0`) even when CPU 1 runs ahead of CPU 3 by 1..4 frames.
template <typename SnapshotT, std::size_t Capacity = kGpuSkinningSeqRingSlots>
class GpuSkinningSeqRing {
    static_assert((Capacity & (Capacity - 1u)) == 0u && Capacity >= 4u,
                  "Capacity must be a power of 2 >= 4");

public:
    u64 Publish(SnapshotT&& snap) {
        std::scoped_lock lk(mutex_);
        const u64 seq = ++next_seq_;
        snap.seq = seq;
        Slot& slot = slots_[seq & (Capacity - 1u)];
        slot.seq = seq;
        slot.snap = std::move(snap);
        slot.valid = true;
        return seq;
    }

    u64 PublishWithSeq(u64 seq, SnapshotT&& snap) {
        std::scoped_lock lk(mutex_);
        if (seq == 0u) {
            seq = ++next_seq_;
        } else if (seq > next_seq_) {
            next_seq_ = seq;
        }
        snap.seq = seq;
        Slot& slot = slots_[seq & (Capacity - 1u)];
        slot.seq = seq;
        slot.snap = std::move(snap);
        slot.valid = true;
        return seq;
    }

    [[nodiscard]] std::optional<SnapshotT> FetchBySeq(u64 seq) {
        if (seq == 0u) {
            return std::nullopt;
        }
        std::scoped_lock lk(mutex_);
        Slot& slot = slots_[seq & (Capacity - 1u)];
        if (!slot.valid || slot.seq != seq) {
            return std::nullopt;
        }
        slot.valid = false;
        return std::move(slot.snap);
    }

    void Clear() {
        std::scoped_lock lk(mutex_);
        for (auto& s : slots_) {
            s.valid = false;
            s.seq = 0u;
        }
    }

private:
    struct Slot {
        u64 seq{0u};
        bool valid{false};
        SnapshotT snap{};
    };
    std::mutex mutex_;
    u64 next_seq_{0u};
    std::array<Slot, Capacity> slots_{};
};

// ============================================================================
// Sealed Per-Submesh Skinning Predicate (`eboot.bin` `0x21d10b1`/`0x21d10de`)
// ============================================================================
// IMPORTANT: `resolvedMat[0x1d]` (`flverMat[0xa5]`) is NOT `is_skinned` — per `eboot.bin`
// `0x21d0735` vs `0x21d0809`, `mat[0x1d]` only selects dual-SRV bone binding (`vtbl[+0x40/+0x48]`,
// mostly cloth/special materials), while standard skinned characters/enemies/Hunter armor have
// `mat[0x1d] == 0 && mat[0x2c] == 0` and bind the regular bone CB (`vtbl[+0x30/+0x38]`).
// The true per-submesh skinning flags (matching `gx_csm_shadow_layout.h:324,328`) are:
//   - `me[0x04] != 0` (FLVER2 `Mesh::dynamic` / `hasInvBind`), OR
//   - `*(u16*)(me + 0x18) != 0` (`paletteCount`).
constexpr std::size_t kGpuSkinMeshEntryHasInvBindOffset = 0x04u;
constexpr std::size_t kGpuSkinMeshEntryPaletteCountOffset = 0x18u;

[[nodiscard]] inline bool IsGpuSkinMeshEntrySkinned(const u8* me) noexcept {
    if (me == nullptr) {
        return false;
    }
    u16 pal_cnt = 0u;
    std::memcpy(&pal_cnt, me + kGpuSkinMeshEntryPaletteCountOffset, sizeof(u16));
    return (me[kGpuSkinMeshEntryHasInvBindOffset] != 0u) || (pal_cnt != 0u);
}

// ============================================================================
// 1:1 CPU Reference Packing & Skinning Math (matches `gpu_skinning.comp`)
// ============================================================================

[[nodiscard]] inline u32 PackSnorm2x16Cpu(float x, float y) noexcept {
    auto to_i16 = [](float v) noexcept -> u16 {
        const float clamped = std::clamp(v, -1.0f, 1.0f);
        const int scaled = static_cast<int>(std::lround(clamped * 32767.0f));
        const int sat = std::clamp(scaled, -32767, 32767);
        return static_cast<u16>(static_cast<s16>(sat));
    };
    return static_cast<u32>(to_i16(x)) | (static_cast<u32>(to_i16(y)) << 16u);
}

inline void UnpackSnorm2x16Cpu(u32 packed, float& out_x, float& out_y) noexcept {
    const s16 ix = static_cast<s16>(packed & 0xFFFFu);
    const s16 iy = static_cast<s16>((packed >> 16u) & 0xFFFFu);
    out_x = std::clamp(static_cast<float>(ix) / 32767.0f, -1.0f, 1.0f);
    out_y = std::clamp(static_cast<float>(iy) / 32767.0f, -1.0f, 1.0f);
}

inline void UnpackGpuSkinnedVertexCpu(const GpuSkinnedVertex& v, float out_pos[3], float out_nrm[3],
                                      float out_tan[4], bool& out_has_tangent) noexcept {
    out_pos[0] = v.pos[0];
    out_pos[1] = v.pos[1];
    out_pos[2] = v.pos[2];
    UnpackSnorm2x16Cpu(v.nrm_xy, out_nrm[0], out_nrm[1]);
    UnpackSnorm2x16Cpu(v.nrm_z_tan_x, out_nrm[2], out_tan[0]);
    UnpackSnorm2x16Cpu(v.tan_yz, out_tan[1], out_tan[2]);
    out_has_tangent = (v.meta & 1u) != 0u;
    out_tan[3] = ((v.meta & 2u) != 0u) ? -1.0f : 1.0f;
}

/// 1:1 CPU reference implementation of `gpu_skinning.comp` for unit testing & live audit readback.
/// Reads raw FLVER vertex bytes from `src_vb0` (and optional `src_vb1`), applies exact Bloodborne
/// 4-bone row-major 3x4 affine skinning (`vs_3deaa573.vert` math), and outputs `GpuSkinnedVertex`.
[[nodiscard]] inline GpuSkinnedVertex SkinVertexReferenceCpu(
    const u8* src_vb0, const u8* src_vb1, u32 vtx_idx, const GpuSkinDispatchTask& task,
    const GpuSkinBone3x4* bones, u32 total_bones) noexcept {
    GpuSkinnedVertex out{};
    if (!src_vb0 || !bones || task.bone_count == 0u || total_bones == 0u) {
        return out;
    }

    const u32 stride0 = task.strides_packed & 0xFFFFu;
    const u32 stride1 = task.strides_packed >> 16u;
    const u32 pos_off = task.attr_pack0 & 0xFFu;
    const u32 nrm_off = (task.attr_pack0 >> 8u) & 0xFFu;
    const u32 tan_off = (task.attr_pack0 >> 16u) & 0xFFu;
    const u32 bi_off = (task.attr_pack0 >> 24u) & 0xFFu;
    const u32 bw_off = task.attr_pack1 & 0xFFu;
    const u32 flags = task.attr_pack1 >> 16u;

    auto read_u32 = [&](bool use_s1, u32 byte_off) noexcept -> u32 {
        const u8* base = use_s1 ? (src_vb1 + static_cast<std::size_t>(vtx_idx) * stride1)
                                : (src_vb0 + static_cast<std::size_t>(vtx_idx) * stride0);
        u32 val = 0u;
        std::memcpy(&val, base + byte_off, sizeof(u32));
        return val;
    };
    auto read_f32 = [&](bool use_s1, u32 byte_off) noexcept -> float {
        const u32 bits = read_u32(use_s1, byte_off);
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(float));
        return f;
    };

    const float px = read_f32(false, pos_off + 0u);
    const float py = read_f32(false, pos_off + 4u);
    const float pz = read_f32(false, pos_off + 8u);

    const u32 nrm_raw = read_u32((flags & kGpuSkinFlagNrmStream1) != 0u, nrm_off);
    constexpr float kInv127 = 1.0f / 127.0f;
    const float nx = (static_cast<float>(nrm_raw & 0xFFu) - 127.0f) * kInv127;
    const float ny = (static_cast<float>((nrm_raw >> 8u) & 0xFFu) - 127.0f) * kInv127;
    const float nz = (static_cast<float>((nrm_raw >> 16u) & 0xFFu) - 127.0f) * kInv127;

    const bool has_tan = (flags & kGpuSkinFlagHasTangent) != 0u;
    float tx = 1.0f, ty = 0.0f, tz = 0.0f, tw = 1.0f;
    if (has_tan) {
        const u32 tan_raw = read_u32((flags & kGpuSkinFlagTanStream1) != 0u, tan_off);
        tx = (static_cast<float>(tan_raw & 0xFFu) - 127.0f) * kInv127;
        ty = (static_cast<float>((tan_raw >> 8u) & 0xFFu) - 127.0f) * kInv127;
        tz = (static_cast<float>((tan_raw >> 16u) & 0xFFu) - 127.0f) * kInv127;
        tw = (static_cast<float>((tan_raw >> 24u) & 0xFFu) - 127.0f) * kInv127;
    }

    float m0[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float m1[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float m2[4]{0.0f, 0.0f, 0.0f, 0.0f};
    const u32 max_local_bone = task.bone_count - 1u;
    if ((flags & kGpuSkinFlagRigidNrmW) != 0u) {
        const u32 local_b = std::min((nrm_raw >> 24u) & 0xFFu, max_local_bone);
        const u32 global_b = std::min(task.bone_base_idx + local_b, total_bones - 1u);
        const GpuSkinBone3x4& b = bones[global_b];
        for (int c = 0; c < 4; ++c) {
            m0[c] = b.row0[c];
            m1[c] = b.row1[c];
            m2[c] = b.row2[c];
        }
    } else {
        u32 bidx[4]{0u, 0u, 0u, 0u};
        const bool bi_s1 = (flags & kGpuSkinFlagBoneIStream1) != 0u;
        if ((flags & kGpuSkinFlagBoneIdxU16) != 0u) {
            const u32 w0 = read_u32(bi_s1, bi_off + 0u);
            const u32 w1 = read_u32(bi_s1, bi_off + 4u);
            bidx[0] = w0 & 0xFFFFu;
            bidx[1] = w0 >> 16u;
            bidx[2] = w1 & 0xFFFFu;
            bidx[3] = w1 >> 16u;
        } else {
            const u32 w0 = read_u32(bi_s1, bi_off);
            bidx[0] = w0 & 0xFFu;
            bidx[1] = (w0 >> 8u) & 0xFFu;
            bidx[2] = (w0 >> 16u) & 0xFFu;
            bidx[3] = (w0 >> 24u) & 0xFFu;
        }

        const u32 bw_raw = read_u32((flags & kGpuSkinFlagBoneWStream1) != 0u, bw_off);
        constexpr float kInv255 = 1.0f / 255.0f;
        float w[4]{
            static_cast<float>(bw_raw & 0xFFu) * kInv255,
            static_cast<float>((bw_raw >> 8u) & 0xFFu) * kInv255,
            static_cast<float>((bw_raw >> 16u) & 0xFFu) * kInv255,
            static_cast<float>((bw_raw >> 24u) & 0xFFu) * kInv255,
        };
        const float w_sum = w[0] + w[1] + w[2] + w[3];
        const float inv_w_sum = 1.0f / std::max(0.00100000005f, w_sum);
        for (int i = 0; i < 4; ++i) {
            w[i] *= inv_w_sum;
        }

        for (int i = 0; i < 4; ++i) {
            if (i > 0 && w[i] == 0.0f) {
                continue;
            }
            const u32 local_b = std::min(bidx[i], max_local_bone);
            const u32 global_b = std::min(task.bone_base_idx + local_b, total_bones - 1u);
            const GpuSkinBone3x4& b = bones[global_b];
            for (int c = 0; c < 4; ++c) {
                m0[c] += b.row0[c] * w[i];
                m1[c] += b.row1[c] * w[i];
                m2[c] += b.row2[c] * w[i];
            }
        }
    }

    out.pos[0] = m0[0] * px + m0[1] * py + m0[2] * pz + m0[3];
    out.pos[1] = m1[0] * px + m1[1] * py + m1[2] * pz + m1[3];
    out.pos[2] = m2[0] * px + m2[1] * py + m2[2] * pz + m2[3];

    float onx = m0[0] * nx + m0[1] * ny + m0[2] * nz;
    float ony = m1[0] * nx + m1[1] * ny + m1[2] * nz;
    float onz = m2[0] * nx + m2[1] * ny + m2[2] * nz;
    const float nlen = std::sqrt(onx * onx + ony * ony + onz * onz);
    if (nlen > 1e-6f) {
        onx /= nlen;
        ony /= nlen;
        onz /= nlen;
    } else {
        onx = 0.0f;
        ony = 1.0f;
        onz = 0.0f;
    }

    float otx = 1.0f, oty = 0.0f, otz = 0.0f;
    if (has_tan) {
        otx = m0[0] * tx + m0[1] * ty + m0[2] * tz;
        oty = m1[0] * tx + m1[1] * ty + m1[2] * tz;
        otz = m2[0] * tx + m2[1] * ty + m2[2] * tz;
        const float tlen = std::sqrt(otx * otx + oty * oty + otz * otz);
        if (tlen > 1e-6f) {
            otx /= tlen;
            oty /= tlen;
            otz /= tlen;
        } else {
            otx = 1.0f;
            oty = 0.0f;
            otz = 0.0f;
        }
    }

    out.meta = (has_tan ? 1u : 0u) | ((has_tan && tw < 0.0f) ? 2u : 0u);
    out.nrm_xy = PackSnorm2x16Cpu(onx, ony);
    out.nrm_z_tan_x = PackSnorm2x16Cpu(onz, otx);
    out.tan_yz = PackSnorm2x16Cpu(oty, otz);
    out.reserved = 0u;
    return out;
}

} // namespace Vulkan
