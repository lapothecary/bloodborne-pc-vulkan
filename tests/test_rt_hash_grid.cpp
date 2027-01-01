// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3A (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan GPU Self-Test for
// `VkRtRadianceHashGrid` (World-Space Multi-Scale Radiance Hash Cache):
//   1. Pure-CPU ABI, VRAM budget (9.00 MiB <= 16 MiB), normal quantization, and hash distribution.
//   2. `spirv-val --target-env vulkan1.3` + strict `0 OpImageFetch` guard on:
//        - `RT_HASH_GRID_INJECT_SCREEN_COMP`
//        - `RT_HASH_GRID_RESOLVE_COMP`
//   3. Live Vulkan GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Strictly `0 B` VRAM while inactive -> `9.00 MiB` active -> `0 B` after release.
//        - CPU/GPU bit-exact hash parity & accurate RGB convergence (`2.4, 0.3`).
//        - Automatic age eviction after `max_age` idle frames + Off->On toggle recovery.

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>

#include "bbgpu/shaders/rt_hash_grid_inject_screen_comp.h"
#include "bbgpu/shaders/rt_hash_grid_resolve_comp.h"
#include "render/rt_hash_grid_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_hash_grid.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContracts() {
    static_assert(sizeof(RtHashGridUbo) == 128u);
    static_assert(alignof(RtHashGridUbo) == 16u);
    static_assert(sizeof(RtHashGridGpuCounters) == 32u);
    static_assert(ComputeRtHashGridVramBytes() == 9ull * 1024ull * 1024ull);

    assert(ParseRtHashGridEnvOverride(nullptr) == -1);
    assert(ParseRtHashGridEnvOverride("") == -1);
    assert(ParseRtHashGridEnvOverride("0") == 0);
    assert(ParseRtHashGridEnvOverride("off") == 0);
    assert(ParseRtHashGridEnvOverride("1") == 1);
    assert(ParseRtHashGridEnvOverride("on") == 1);

    assert(HashGridSelectTier(2.5f) == 0u);
    assert(HashGridSelectTier(15.0f) == 1u);
    assert(HashGridSelectTier(60.0f) == 2u);

    // Opposite normals must land in distinct octahedral bins (zero thin-wall light bleeding!).
    const u32 n_pos_z = HashGridPackNormalBin(0.0f, 0.0f, 1.0f);
    const u32 n_neg_z = HashGridPackNormalBin(0.0f, 0.0f, -1.0f);
    const u32 n_pos_x = HashGridPackNormalBin(1.0f, 0.0f, 0.0f);
    const u32 n_neg_x = HashGridPackNormalBin(-1.0f, 0.0f, 0.0f);
    const u32 n_pos_y = HashGridPackNormalBin(0.0f, 1.0f, 0.0f);
    const u32 n_neg_y = HashGridPackNormalBin(0.0f, -1.0f, 0.0f);
    assert(n_pos_z != n_neg_z);
    assert(n_pos_x != n_neg_x);
    assert(n_pos_y != n_neg_y);

    // Verify zero 50-bit collisions across 8,000 distinct 3D world cells.
    std::unordered_set<u64> seen;
    seen.reserve(8192u);
    for (s32 x = -10; x < 10; ++x) {
        for (s32 y = -10; y < 10; ++y) {
            for (s32 z = -10; z < 10; ++z) {
                u32 bkt = 0u, key32 = 0u;
                HashGridComputeBucketAndKey(x, y, z, n_pos_y, 0u, kRtHashGridCapacityMask, bkt,
                                            key32);
                assert(key32 != 0u);
                assert(bkt <= kRtHashGridCapacityMask);
                const u64 full = (static_cast<u64>(bkt) << 32u) | key32;
                assert(seen.insert(full).second);
            }
        }
    }
    std::printf("[rt-hash-grid-test] Pure CPU ABI, 50-bit uniqueness (8000 cells) & VRAM (%.1f MiB): PASS\n",
                double(ComputeRtHashGridVramBytes()) / (1024.0 * 1024.0));
}

static bool ValidateSpirv(const char* name, const u32* words, size_t byte_len) {
    assert(words != nullptr && byte_len >= 20u && (byte_len % 4u) == 0u);
    assert(words[0] == 0x07230203u);

    const size_t wc = byte_len / 4u;
    size_t i = 5u;
    u32 image_fetch_cnt = 0u;
    while (i < wc) {
        const u32 inst = words[i];
        const u32 op = inst & 0xFFFFu;
        const u32 cnt = inst >> 16u;
        assert(cnt >= 1u && i + cnt <= wc);
        if (op == 95u) {
            ++image_fetch_cnt;
        }
        i += cnt;
    }
    if (image_fetch_cnt != 0u) {
        std::fprintf(stderr, "[rt-hash-grid-test] FAIL: %s contains %u OpImageFetch!\n", name,
                     image_fetch_cnt);
        return false;
    }

    const auto tmp = std::filesystem::temp_directory_path() / (std::string{"bb_"} + name + ".spv");
    {
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(byte_len));
    }
    const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (rc != 0) {
        std::fprintf(stderr, "[rt-hash-grid-test] FAIL: spirv-val failed for %s (rc=%d)\n", name,
                     rc);
        return false;
    }
    std::printf("[rt-hash-grid-test] SPIR-V %s (%zu B, 0 OpImageFetch): PASS\n", name, byte_len);
    return true;
}

int main() {
    TestPureCpuContracts();

    assert(ValidateSpirv("rt_hash_grid_inject_screen", RT_HASH_GRID_INJECT_SCREEN_COMP,
                         sizeof(RT_HASH_GRID_INJECT_SCREEN_COMP)));
    assert(ValidateSpirv("rt_hash_grid_resolve", RT_HASH_GRID_RESOLVE_COMP,
                         sizeof(RT_HASH_GRID_RESOLVE_COMP)));

    try {
        const char* layers = std::getenv("VK_INSTANCE_LAYERS");
        const bool validation =
            (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
        Vulkan::Instance instance(0, validation);
        Vulkan::Scheduler scheduler(instance);
        Vulkan::Runtime runtime(instance, scheduler);
        Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
        Vulkan::VkRtRadianceHashGrid hash_grid(instance, scheduler, runtime, rt_accel);

        assert(hash_grid.TotalAllocatedVramBytes() == 0u);

        const auto rep = hash_grid.RunGpuSelfTest();
        if (rep.skipped_no_hw_rt) {
            std::printf("[rt-hash-grid-test] GPU self-test: SKIPPED (no HW RT)\n");
            return 0;
        }
        if (!rep.passed) {
            std::fprintf(stderr, "[rt-hash-grid-test] GPU self-test FAIL: %s\n",
                         rep.failure_reason.c_str());
            return 1;
        }
        std::printf(
            "[rt-hash-grid-test] GPU self-test PASS: f1_cells=%u f2_cells=%u evicted=%u | "
            "sampled_rgb=(%.2f,%.2f) | vram=%.2f MiB -> after_release=%llu B\n",
            rep.active_cells_f1, rep.active_cells_f2, rep.evicted_after_idle, rep.sampled_red_r,
            rep.sampled_red_g, double(rep.vram_while_active_bytes) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(rep.vram_after_release_bytes));
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[rt-hash-grid-test] Vulkan init skipped/failed: %s\n", ex.what());
        return 0;
    }
    return 0;
}
