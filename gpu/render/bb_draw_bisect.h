// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

#include "common/types.h"

namespace Vulkan::BbDrawBisect {

extern std::atomic<bool> g_hide_selected;
extern std::atomic<bool> g_force_twosided_shadow;
extern std::atomic<bool> g_last_draw_twosided;
extern std::atomic<bool> g_pair_capture_active;
extern std::atomic<bool> g_mismatch_scan_active;
extern std::atomic<bool> g_frame_pass_dump_active;

inline constexpr std::size_t kMaxPinnedDraws = 64u;
inline constexpr std::size_t kMaxLegacyDrawTextures = 16u;

enum class TexViewSubstKind : u8 {
    None = 0u,
    PromptAtlas = 1u,
    PromptIcon = 2u,
    UiUpscale = 3u,
    PortraitStudio = 4u,
    SceneProxy = 5u,
    UpscalerRedir = 6u,
};

[[nodiscard]] inline const char* TexViewSubstName(u8 kind) noexcept {
    switch (static_cast<TexViewSubstKind>(kind)) {
    case TexViewSubstKind::PromptAtlas:
        return "UI_PROMPT_ATLAS";
    case TexViewSubstKind::PromptIcon:
        return "UI_PROMPT_ICON";
    case TexViewSubstKind::UiUpscale:
        return "UI_UPSCALE";
    case TexViewSubstKind::PortraitStudio:
        return "PORTRAIT_STUDIO";
    case TexViewSubstKind::SceneProxy:
        return "SCENE_PROXY";
    case TexViewSubstKind::UpscalerRedir:
        return "UPSCALER_REDIR";
    case TexViewSubstKind::None:
    default:
        return "";
    }
}

struct LegacyDrawTexCapture {
    u64 guest_va{0u};
    u64 vk_view_handle{0u};
    u32 width{0u};
    u32 height{0u};
    u8 slot_idx{0u};
    u8 data_fmt{0u};
    u8 num_fmt{0u};
    u8 img_type{0u};
    u8 mip_count{0u};
    u8 is_srgb{0u};
    u8 is_depth{0u};
    u8 is_written{0u};
    u8 view_subst_kind{0u};
};

struct LegacyDrawTexInfo {
    u64 guest_va{0u};
    u64 bound_view_handle{0u};
    u32 width{0u};
    u32 height{0u};
    u32 tc_vk_format{0u};
    u16 bl_slot{0xFFFFu};
    u16 bl_depth{0u};
    u16 tc_overlaps{0u};
    u8 slot_idx{0u};
    u8 data_fmt{0u};
    u8 num_fmt{0u};
    u8 img_type{0u};
    u8 mip_count{0u};
    u8 is_srgb{0u};
    u8 is_depth{0u};
    u8 is_written{0u};
    u8 bl_live{0u};
    u8 bl_rt{0u};
    u8 bl_view_match{2u}; // 0=MISMATCH, 1=EQ, 2=NA
    u8 tc_found{0u};
    u8 view_subst_kind{0u};
    u8 tc_same_backing{0u};
};

struct LegacyDrawDetail {
    bool valid{false};
    u32 ordinal{0u};
    u32 idx_cnt{0u};
    u32 inst_cnt{1u};
    u16 w{0u};
    u16 h{0u};
    u8 mrt{0u};
    u8 cull{0u};
    bool has_depth{false};
    bool has_stencil{false};
    bool proxy_active{false};

    u64 vs{0u};
    u64 ps{0u};
    u64 hs{0u};
    u64 ds{0u};
    u64 gs{0u};
    bool vs_native{false};
    bool ps_native{false};
    u16 ps_cube_mask{0u};

    bool depth_test{false};
    bool depth_write{false};
    u8 depth_cmp{0u};
    bool stencil_test{false};
    u8 stencil_ref{0u};
    u8 stencil_wmask{0u};
    u8 stencil_cmask{0u};
    bool blend0_enable{false};
    u8 prim_type{0u};

    bool is_indexed{false};
    bool ib_u32{false};
    u64 ib_va{0u};
    u32 vertex_offset{0u};
    u32 vb_count{0u};
    std::array<u64, 4> vb_va{};
    std::array<u32, 4> vb_stride{};

    std::array<u64, 8> rt_va{};
    std::array<u32, 8> rt_fmt{};
    u64 db_va{0u};
    u32 db_fmt{0u};

    u32 tex_count{0u};
    std::array<LegacyDrawTexInfo, kMaxLegacyDrawTextures> tex{};

    // Optional G-Buffer shading diagnostic readout (populated strictly during bisect/pair capture).
    struct GbufShadeDiag {
        bool valid{false};
        bool has_mat_cb{false};
        bool has_inst_cb{false};
        bool has_gparam_cb{false};
        bool has_uv_cb{false};
        std::array<float, 3> alb{};
        std::array<float, 3> spec{};
        float gloss_scale{0.0f};
        float alpha_pass{0.0f};
        float blood_amount{0.0f};
        float global_spec_scale{0.0f};
        u32 lset{0u};
        float inst_alpha{0.0f};
        float rt1_z{0.0f};
        std::array<float, 4> env_w{};
        std::array<float, 4> sh_r{};
        std::array<float, 4> sh_g{};
        std::array<float, 4> sh_b{};
        std::array<float, 4> uv_diff{};
        std::array<float, 4> uv_spec{};
        std::array<float, 4> uv_shin{};
        std::array<float, 4> uv_norm{};
        std::array<float, 3> eye_xyz{};
        bool has_eye{false};
        std::array<u32, 6> rt_view_fmt{};
        u32 samp_count{0u};
        std::array<float, 4> samp_bias{};
        std::array<float, 4> samp_min_lod{};
        std::array<float, 4> samp_max_lod{};
        std::array<u8, 4> samp_aniso{};
        std::array<u8, 4> samp_thr{};
        std::array<u8, 4> samp_min{};
        std::array<u8, 4> samp_mag{};
        std::array<u8, 4> samp_mip{};
        std::array<u8, 4> samp_cx{};
        std::array<u8, 4> samp_cy{};
        std::array<u8, 4> samp_cc{};
    } shade{};
};

void PublishLegacyDrawDetail(const LegacyDrawDetail& detail) noexcept;
[[nodiscard]] LegacyDrawDetail SnapshotLegacyDrawDetail() noexcept;
void ClearLegacyDrawDetail() noexcept;

enum class PairTargetKind : u8 {
    None = 0u,
    StaticGbufMdi = 1u,  // Selected Static G-Buffer MDI -> capture Legacy G-Buffer + Shadow + RT0..5+Depth
    SkinnedGbufMdi = 2u, // Selected Skinned G-Buffer MDI -> capture Legacy G-Buffer + Shadow + RT0..5+Depth
    LegacyGbuf = 3u,     // Selected Legacy draw -> capture matching Shadow pass (CSM/Local)
    ShadowPass = 4u,     // Selected Shadow pass draw -> capture matching Main-Scene G-Buffer draw
};

enum class GbufRtCmpMode : u8 {
    SkinnedMdi = 0u, // toggles dbg_skin_gbuf_force_legacy, compares st == 0x08 interior
    StaticMdi = 1u,  // toggles dbg_gbuf_mdi_force_legacy, compares st != 0x08 && st != 0x00 interior
    AllMdi = 2u,     // toggles both Static + Skinned MDI, compares all non-sky (st != 0x00) interior
};

struct PairCaptureResult {
    bool matched{false};
    u8 match_score{0u}; // 3=exact (idx+VB0/IB), 2=strong (idx+tex), 1=idx-only
    bool shadow_matched{false};
    u8 shadow_match_score{0u};
    PairTargetKind kind{PairTargetKind::None};
    u32 target_idx_cnt{0u};
    u16 csm_hits{0u};
    u16 local_hits{0u};
    u16 local_max_res{0u};
    u8 csm_cull{0xFFu};
    u8 local_cull{0xFFu};
    std::string mdi_report;
    LegacyDrawDetail legacy_detail{};
    LegacyDrawDetail shadow_detail{};
    std::string rt_compare_report;
};

void StartPairCapture(PairTargetKind kind, u32 idx_cnt, u64 vb0_va, u64 ib_va, u64 match_tex0_va,
                      std::string mdi_report) noexcept;
[[nodiscard]] bool ConsumePairCaptureResult(PairCaptureResult& out) noexcept;

extern std::atomic<bool> g_gbuf_rt_cmp_active;
void StartGbufRtCompare(GbufRtCmpMode mode = GbufRtCmpMode::AllMdi) noexcept;
[[nodiscard]] bool ConsumeGbufRtCompareResult(std::string& out) noexcept;

struct SceneMismatchScanResult {
    bool valid{false};
    u32 legacy_draws_scanned{0u};
    u32 static_mdi_scanned{0u};
    u32 skin_mdi_scanned{0u};
    u32 real_bug_count{0u};
    u32 info_count{0u};
    u32 benign_count{0u};
    std::string saved_path;
    std::string report;
};

void RequestSceneMismatchScan(std::string context_header = {}, std::string out_path = {}) noexcept;
[[nodiscard]] bool ConsumeSceneMismatchScanResult(SceneMismatchScanResult& out) noexcept;
[[nodiscard]] SceneMismatchScanResult SnapshotSceneMismatchScanResult() noexcept;
void RecordMismatchScanStaticMdi(u32 total_scanned, std::vector<std::string> real_lines,
                                 std::vector<std::string> info_lines) noexcept;
void RecordMismatchScanSkinMdi(u32 total_scanned, std::vector<std::string> real_lines,
                               std::vector<std::string> info_lines) noexcept;

void RequestFramePassDump(std::string out_path) noexcept;
void RecordFramePassEvent(const char* kind, const char* detail) noexcept;
[[nodiscard]] std::string FormatLegacyDrawReport(const LegacyDrawDetail& det, int ordinal,
                                                 u16 csm_hits, u8 csm_cull, u16 local_hits,
                                                 u16 local_max_res, u8 local_cull,
                                                 const char* match_tag = nullptr,
                                                 const char* prefix = "LegacyDrawBisect");

inline constexpr std::size_t kMaxLegacyBisectRangeDraws = 64u;

struct LegacyBisectRangeEntry {
    u32 ordinal{0u};
    u32 idx_cnt{0u};
    u32 inst_cnt{1u};
    u16 w{0u};
    u16 h{0u};
    u8 mrt{0u};
    u8 cull{0u};
    u64 vs{0u};
    u64 ps{0u};
};

struct LegacyBisectRangeSnapshot {
    u32 total_visible{0u};
    u32 range_min{0u};
    u32 range_max{0u};
    bool truncated{false};
    std::vector<LegacyBisectRangeEntry> draws;
};

void PublishLegacyRangeSnapshot(LegacyBisectRangeSnapshot snap) noexcept;
[[nodiscard]] LegacyBisectRangeSnapshot SnapshotLegacyRangeGlobal() noexcept;
void ClearLegacyRangeSnapshot() noexcept;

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
