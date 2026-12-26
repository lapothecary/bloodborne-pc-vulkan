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

/// Runtime mode for `BB_GPU_SKINNING` (Stage 3 Step 3.1 default = `Off`, 0 B VRAM / 0.000 ms).
enum class GpuSkinningMode : u8 {
    Off = 0,    ///< Disabled (default in Step 3.1: 0 B VRAM, 0 CPU/GPU overhead).
    Active = 1, ///< Enabled (Phase A: same compute + audit path; Phase B will switch draws).
    Audit = 2,  ///< Dry-Run Audit: runs compute skinning + CPU-ref readback check + 5s telemetry.
};

/// Parses `BB_GPU_SKINNING` from an optional C-string (defaults to `Off` in Step 3.1).
[[nodiscard]] inline GpuSkinningMode ParseGpuSkinningModeString(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return GpuSkinningMode::Off;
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
    return GpuSkinningMode::Off;
}

[[nodiscard]] inline GpuSkinningMode ParseGpuSkinningModeEnv() noexcept {
    return ParseGpuSkinningModeString(std::getenv("BB_GPU_SKINNING"));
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

/// Sealed per-submesh Havok / XPBD Cloth StreamHook (`eboot.bin` `0xfd4710 -> 0x104a2b0 -> 0x10498d0`).
/// A submesh `me` (`group_sub_idx = *(u16*)(me + 0x02)`) is cloth iff
/// `group_sub_idx < count && begin[group_sub_idx] != nullptr`. Non-cloth submeshes of the same
/// character (head, torso, arms, legs, boots, weapons) remain eligible for GPU compute skinning.
struct GpuSkinClothVbProvider {
    void* const* begin{nullptr};
    std::size_t count{0u};

    [[nodiscard]] bool IsSubmeshCloth(u16 group_sub_idx) const noexcept {
        return begin != nullptr && static_cast<std::size_t>(group_sub_idx) < count &&
               begin[group_sub_idx] != nullptr;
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
///   if `p40[0x6a] != 0`: `cloth_vb_prov = *(p40 + 0x38)` -> Dinkumware `std::vector<void*>` `[+0x20, +0x28)`.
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

/// Sealed FLVER2 DXGI_FORMAT IDs from `eboot.bin` `sub_e4faa0` table (file 0x472ea80).
inline constexpr u32 kFlverDxgiPosR32G32B32Float   = 6u;
inline constexpr u32 kFlverDxgiBoneU16x4           = 12u;
inline constexpr u32 kFlverDxgiUnormU8x4           = 28u;
inline constexpr u32 kFlverDxgiUintU8x4            = 30u;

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
    u32 pad0{0u};             ///< +0x14 (4 B)
    u32 pad1{0u};             ///< +0x18 (4 B)
    u32 pad2{0u};             ///< +0x1c (4 B)
};
static_assert(sizeof(GpuSkinPushConstants) == 32u);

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
    u32 max_vertices{524'288u}; ///< Per ping-pong VB bank (x2 banks x 32 B = 32 MiB full / 16 MiB compact)
    u32 max_tasks{2'048u};      ///< Per frame-in-flight Stream ring slot
    u32 max_bones{16'384u};     ///< Per frame-in-flight Stream ring slot
    u32 frames_in_flight{kGpuSkinningFramesInFlight};
    u32 retire_grace_frames{kGpuSkinningRetireGraceFrames};

    [[nodiscard]] constexpr u64 PingPongVramBytes() const noexcept {
        return static_cast<u64>(max_vertices) * sizeof(GpuSkinnedVertex) * 2ULL;
    }

    [[nodiscard]] constexpr u64 StreamRingBytes() const noexcept {
        const u64 per_slot = static_cast<u64>(max_tasks) * sizeof(GpuSkinDispatchTask) +
                             static_cast<u64>(max_bones) * sizeof(GpuSkinBone3x4);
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
        // > 6.5 GiB GPUs: ~35.5 MiB total.
        p.max_vertices = 524'288u; // 32.0 MiB DeviceLocal (2 x 16.0 MiB ping-pong)
        p.max_tasks = 2'048u;      // 512 KiB Stream (4 x 128 KiB)
        p.max_bones = 16'384u;     // 3.0 MiB Stream (4 x 768 KiB)
    }
    return p;
}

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

    [[nodiscard]] AcquireResult Acquire(const GpuSkinEntityKey& key, u64 frame_idx) {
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
            res.slot_id = e.slot_id;
            res.vtx_offset = e.vtx_offset;
            e.last_frame = frame_idx;
            return res;
        }

        // First-fit allocation from sorted free ranges (256K-512K pool has tiny free-list count).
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
                slots_.emplace(key, SlotEntry{sid, off, key.vertex_count, frame_idx});
                used_vertices_ += key.vertex_count;
                ++total_allocs_;
                res.ok = true;
                res.prev_valid = false;
                res.slot_id = sid;
                res.vtx_offset = off;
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

    float m0[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float m1[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float m2[4]{0.0f, 0.0f, 0.0f, 0.0f};
    const u32 max_local_bone = task.bone_count - 1u;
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
