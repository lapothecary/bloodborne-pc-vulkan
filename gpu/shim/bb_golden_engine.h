// SPDX-License-Identifier: GPL-2.0-or-later
// bb_vulkan: Golden Engine C++20 Native GX Bridge
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace BbGoldenEngine {

struct Telemetry {
    std::uint64_t cpp_draws;
    std::uint64_t cpp_dispatches;
    std::uint64_t cpp_gpu_writes;
    std::uint64_t cpp_gpu_write_bytes;
    std::uint64_t cpp_manifest_hits;
    std::uint64_t cpp_camera_updates;
};

struct CameraBridgeState {
    float view[16];
    float inv_view[16];
    float prev_view[16];
    float prev_inv_view[16];
    float near_z;
    float far_z;
    float fov_y;
    float jitter[2];
    std::uint64_t update_epoch;
    bool has_view;
    bool has_inv_view;
    bool has_prev_view;
    bool has_params;
};

struct ShaderManifestInfo {
    const char* bundle;
    const char* name;
    const char* stage;
    std::uint64_t shader_hash;
    std::uint32_t crc32;
    std::uint32_t code_bytes;
    std::uint32_t instructions;
    std::uint8_t image_count;
    std::uint8_t sampler_count;
    std::uint8_t buffer_count;
    std::uint32_t max_cb_dwords;
};

struct HostSymbolMatch {
    const char* name;
    const char* module_name;
    std::uint64_t ps4_vma;
    std::uint32_t ps4_size;
    std::uintptr_t host_func_addr;
    std::uintptr_t host_offset;
    bool via_near_stub;
};

void PatchImage(unsigned char* image, std::uint64_t size);
bool ResolveHostAddress(std::uintptr_t addr, HostSymbolMatch* out) noexcept;
bool ResolveGuestVma(std::uint64_t vma, HostSymbolMatch* out) noexcept;
Telemetry ReadTelemetry() noexcept;
CameraBridgeState ReadCameraBridge() noexcept;
bool QueryShaderManifest(std::uint64_t pgm_hash, std::uint32_t crc32, std::uint32_t code_bytes,
                         ShaderManifestInfo* out) noexcept;
std::uint32_t GetShaderManifestCount() noexcept;
/// True only when all 6 cooperative dantelion_gx functions required for >6 extra GXWorkers
/// (0x2194580, 0x21b7050, 0x21b7e10, 0x21b8140, 0x21b8710, 0x21b8af0) are actively hooked.
bool IsGxExtraWorkersReady() noexcept;
/// True when 0x2219540 (GXLightEnvTable_CompactAndAssignIndices) was installed by PatchImage.
bool IsLightEnvCompactHookInstalled() noexcept;
/// Bitmask of Step 3.2j..3.2m cross-span MDI hooks installed by PatchImage:
///   bit 0 = 0x2219540 (GXLightEnvTable_CompactAndAssignIndices)
///   bit 1 = 0x227af20 (GXSceneBvhListener_RemoveEntity)
///   bit 2 = 0x2282d10 (GXSceneEntity_Dtor)
std::uint32_t GetGbufMdiLifecycleHooksMask() noexcept;
/// Hardcoded host-hook conflict skip list shared between PatchImage (ShouldInstallEntry) and CI tests.
[[nodiscard]] inline bool IsGxHardcodedSkipVma(std::uint64_t vma) noexcept {
    return vma == 0x22777d0ULL || vma == 0x22c39f0ULL ||
           vma == 0x22da690ULL || vma == 0x2313870ULL ||
           vma == 0x2315d40ULL;
}
/// Per-module VMA span filter shared between PatchImage (ShouldInstallEntry) and CI tests.
/// Preserves verified continuous module spans plus explicitly allowed cross-span native hooks
/// (0x2219540 GXLightEnvTable_CompactAndAssignIndices, 0x227af20 GXSceneBvhListener_RemoveEntity,
/// 0x2282d10 GXSceneEntity_Dtor in 06_DeferredLightingAndAO).
[[nodiscard]] inline bool IsGxModuleVmaSpanAllowed(const char* module_name,
                                                   std::uint64_t vma) noexcept {
    if (!module_name) {
        return false;
    }
    // 06_DeferredLightingAndAO ("06"): verified span 0x22900a0..0x22af630 (Files 1..3: 125/125)
    // plus explicit cross-span MDI hooks 0x2219540, 0x227af20, and 0x2282d10.
    if (module_name[0] == '0' && module_name[1] == '6') {
        return (vma >= 0x22900a0ULL && vma <= 0x22af630ULL) ||
               vma == 0x2219540ULL || vma == 0x227af20ULL || vma == 0x2282d10ULL;
    }
    // 04_SceneRenderer ("05"): verified span 0x21b6420..0x220fef0 (Sub-batches 4-1..4-8: 656/656)
    if (module_name[0] == '0' && module_name[1] == '5') {
        return vma >= 0x21b6420ULL && vma <= 0x220fef0ULL;
    }
    // 02_GX_GraphicsFramework ("02"): verified continuous span 0x2167030..0x21b5990 (Batches 1..6)
    if (module_name[0] == '0' && module_name[1] == '2') {
        return vma >= 0x2167030ULL && vma <= 0x21b5990ULL;
    }
    // 01_CoreGraphics2_GNM ("01"): verified continuous span 0x26a8090..0x26d5e90
    if (module_name[0] == '0' && module_name[1] == '1') {
        return vma >= 0x26a8090ULL && vma <= 0x26d5e90ULL;
    }
    return true;
}
/// Forces dantelion_gx GPU-Driven Shadow MDI off when Vulkan hardware lacks required MDI features.
void DisableGpuShadowMdi() noexcept;
void DisableGpuGbufMdi() noexcept;
/// Opens a short accelerated DOL1/DOL2 d30 lightmap change-detection window (in frames)
/// after Moon Phase / TimeZone reloads so async .btab lightmap swaps refresh G-Buffer MDI cleanly.
void NoteDolStreamBurst(std::uint32_t frames) noexcept;

/// In-game GX (dantelion_gx) Bisector config persisted to `gx_bisect.cfg` beside `bbport.ini`
/// so Windows & Linux users can bisect GX modules/functions without Python scripts.
struct GxBisectConfig {
    bool enabled = false;
    bool all_off = false;
    std::uint32_t disabled_mod_mask = 0u; ///< Bit i disables GetGxModuleName(i)
    std::uint32_t skip_min_idx = 0u;      ///< 1-based inclusive skip start (0 = off)
    std::uint32_t skip_max_idx = 0u;      ///< 1-based inclusive skip end (0 = off)
};

std::size_t GetGxEntryCount() noexcept;
bool GetGxEntryInfo(std::size_t idx_0based, std::uint64_t& out_vma, std::uint32_t& out_size,
                    const char*& out_name, const char*& out_module) noexcept;
std::size_t GetGxModuleCount() noexcept;
const char* GetGxModuleName(std::size_t mod_idx) noexcept;
GxBisectConfig GetActiveGxBisectConfig() noexcept;
GxBisectConfig LoadGxBisectConfig() noexcept;
bool SaveGxBisectConfig(const GxBisectConfig& cfg) noexcept;
void ClearGxBisectConfig() noexcept;
std::string GetGxBisectConfigPath();

} // namespace BbGoldenEngine
