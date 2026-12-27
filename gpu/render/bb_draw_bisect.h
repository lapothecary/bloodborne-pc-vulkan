// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

#include "common/types.h"

namespace Vulkan::BbDrawBisect {

extern std::atomic<bool> g_hide_selected;
extern std::atomic<bool> g_force_twosided_shadow;
extern std::atomic<bool> g_last_draw_twosided;

inline constexpr std::size_t kMaxPinnedDraws = 64u;

struct PinnedDrawKey {
    u64 vs{0u};
    u64 ps{0u};
    u32 idx_cnt{0u};
    u16 w{0u};
    u16 h{0u};
    u8 mrt{0u};
    u8 cull{0u};
    u32 orig_ordinal{0u};

    [[nodiscard]] constexpr bool Matches(u64 v, u64 p, u32 idx) const noexcept {
        return idx_cnt == idx && vs == v && ps == p;
    }
    [[nodiscard]] constexpr bool operator==(const PinnedDrawKey& o) const noexcept {
        return idx_cnt == o.idx_cnt && vs == o.vs && ps == o.ps;
    }
};

[[nodiscard]] inline bool IsPinnedDrawKeyMatched(const PinnedDrawKey* pins, std::size_t count,
                                                 u64 vs, u64 ps, u32 idx_cnt) noexcept {
    for (std::size_t i = 0u; i < count; ++i) {
        if (pins[i].Matches(vs, ps, idx_cnt)) {
            return true;
        }
    }
    return false;
}

bool PinDrawKey(const PinnedDrawKey& key) noexcept;
bool UnpinDrawKey(u64 vs, u64 ps, u32 idx_cnt) noexcept;
void RequestPinRange(u32 lo_1based, u32 hi_1based) noexcept;
void ClearPinnedDraws() noexcept;
[[nodiscard]] u32 GetPinnedDrawCount() noexcept;
[[nodiscard]] u64 PinnedDrawsEpoch() noexcept;
[[nodiscard]] std::vector<PinnedDrawKey> SnapshotPinnedDraws() noexcept;

struct TorchHandleOverlay {
    u32 first0{0u};
    u32 count0{0u};
    u32 first1{0u};
    u32 count1{0u};
};

// Returns two-sided handle sub-slices for verified Bloodborne tapered torches in LocalShadow
// passes (64..512px depth):
// - Player Torch & Hunter's Torch (wp_a_1800.partsbnd.dcx, idx=3306):
//     grip sleeve Y=[-0.225..+0.183] (first=864, cnt=96) + butt cap (first=3240, cnt=66).
// - Enemy Torches across c1020/c2180/c2600/c2630/c2631/c2632/c4000/c4110 (idx=708):
//     grip sleeve Z=[-0.139..+0.164] (first=96, cnt=96) + butt cap (first=642, cnt=66).
// Keeping the full mesh draw Cull=Back preserves complete head+shaft shadows from distant fires
// while stopping the close burning head (d=0.26..0.55 m) from projecting a huge 60-138 cm cone
// onto walls; adding only these 54 handle triangles with Cull=None restores a clean, realistic
// wooden handle shadow right through and behind the fist (11-26 cm @ 3 m wall).
[[nodiscard]] inline bool LookupTorchHandleLocalShadowOverlay(u32 w, u32 h, bool has_depth,
                                                              u32 num_indices,
                                                              TorchHandleOverlay& out) noexcept {
    if (num_indices != 3306u && num_indices != 708u) [[likely]] {
        return false;
    }
    if (!has_depth || w != h || (w != 64u && w != 128u && w != 256u && w != 512u)) {
        return false;
    }
    if (num_indices == 3306u) {
        out = {864u, 96u, 3240u, 66u};
        return true;
    }
    out = {96u, 96u, 642u, 66u};
    return true;
}

} // namespace Vulkan::BbDrawBisect
