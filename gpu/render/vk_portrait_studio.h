// SPDX-License-Identifier: GPL-2.0-or-later
// Vulkan 1.3 offscreen character portrait & Character Creation studio post-processor:
//   - Step 2: Alpha-aware FXAA 3.11 / Studio HQ 16-step morphological AA + interior RCAS +
//             full premultiplied-alpha mipmap pyramid + 4x AF trilinear sampler
//   - Step 3: Live animated Character Creation (SYSTEX_Menu_ChrMakePreview*) lazy temporal AA:
//             * Real NVIDIA NGX DLAA 4 Transformer (Preset K) / DLAA 3 CNN when DLSS/DLAA active
//               and gameplay is idle (<300 draws); released automatically upon gameplay entry
//             * Halton-16 / RGSS-2 Temporal AA (Catmull-Rom + YCoCg variance clipping + depth
//               disocclusion) for TAA / FSR / XeSS / SMAA T2x and non-NVIDIA GPUs
//             * Motion-reprojected temporal + 16-step morphological alpha cutout smoothing with
//               foreground RGB dilation (zero shimmer, zero dark halo on Scaleform backdrop)
//   - Always-on peak Studio Quality for Load Game portraits (SYSTEX_Menu_Profile00..09)
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "bbport_portrait_remaster.h"
#include "common/types.h"
#include "textures/image.h"
#include "upscale/vk_dlss.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
class TextureCache;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Runtime;
class Scheduler;

struct PortraitStudioBinding {
    vk::ImageView view{};
    vk::Sampler sampler{};

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(view) && static_cast<bool>(sampler);
    }
};

class PortraitStudio {
public:
    PortraitStudio(const Instance& instance, Scheduler& scheduler,
                   VideoCore::TextureCache& texture_cache);
    ~PortraitStudio();

    /// Step 5 direct disk-cache portrait binding (`SYSTEX_Menu_Profile00..09`): serves the cached
    /// `512x512` 16x SSAA portrait directly by `target.slot_index`, completely independent of
    /// `TextureCache::Image` (immune to stale gameplay VRAM overlaps and avoids 1 MiB garbage
    /// guest uploads). Returns empty binding on cache miss so callers proceed to live rendering.
    [[nodiscard]] PortraitStudioBinding TryGetCachedProfileView(
        const BbPortraitRemaster::RegisteredOffscreenTarget& target, vk::Format view_format,
        u32 desc_w, u32 desc_h);

    /// Processes a registered `SYSTEX_Menu_*` offscreen image (if its `gpu_write_tick` or live
    /// AA/sharpness settings changed) and returns its antialiased, mipmapped `VkImageView` +
    /// trilinear sampler. Returns empty binding to pass the raw guest image through untouched
    /// (for example when AA is completely Off in Character Creation).
    [[nodiscard]] PortraitStudioBinding ProcessAndGetView(
        Runtime& runtime, VideoCore::Image& image, const VideoCore::ImageViewInfo& info,
        const BbPortraitRemaster::RegisteredOffscreenTarget& target);

    /// Lock-free Stage A / Stage B check: true when offscreen passes of size `(w, h)` need
    /// sub-pixel viewport jitter + camera CB capture on Stage B (never true during gameplay).
    [[nodiscard]] bool NeedsOffscreenJitter(u32 w, u32 h) const noexcept;

    /// Records the offscreen G-Buffer depth target and viewport axis signs for Character Creation.
    void OnChrMakeGBufferDepth(VideoCore::ImageId depth_id, u32 w, u32 h, float x_sign,
                               float y_sign);

    /// Records a 5+ MRT offscreen G-Buffer depth target belonging to an active Load Game portrait
    /// (`SYSTEX_Menu_Profile00..09`) so its 3D draws receive the frame's Halton-16 SSAA jitter.
    void OnProfileGBufferDepth(VideoCore::ImageId depth_id, u32 w, u32 h);

    /// Tracks a Load Game portrait color target rendered during the current frame so even
    /// scrolled-off slots (`Profile05..09`) accumulate all 16 Halton SSAA samples in `OnFrameEnd`.
    void NoteProfileColorRender(VideoCore::ImageId color_id,
                                const BbPortraitRemaster::RegisteredOffscreenTarget& target);

    /// Runs once at the end of every frame (display pass boundary): accumulates any un-sampled
    /// Load Game portrait renders and advances the global 16-phase Halton SSAA index.
    void OnFrameEnd(Runtime& runtime);

    /// Fast Stage B check: true when the active offscreen G-Buffer pass still needs its 864-byte
    /// scene camera constant buffer captured.
    [[nodiscard]] bool NeedsChrMakeCameraConstants() const noexcept {
        return static_cast<bool>(chr_make.depth_id) && !chr_make.pass_has_camera;
    }

    /// Captures the 864-byte Bloodborne scene camera constant buffer for the active offscreen
    /// Character Creation G-Buffer pass.
    void OnChrMakeCameraConstants(const float* data);

    /// Returns the active sub-pixel viewport jitter (pixels) if `depth_id` belongs to a
    /// temporal offscreen pass, or `{0, 0}` otherwise.
    [[nodiscard]] std::array<float, 2> JitterForDepth(
        VideoCore::ImageId depth_id) const noexcept;

    /// Releases cached GPU resources when TextureCache destroys an image.
    void OnImageDeleted(u64 image_uid);

    /// Periodically frees idle offscreen studio textures and lazy NGX DLAA context once the
    /// player enters gameplay (0 MiB VRAM retained during gameplay).
    void Maintenance(Runtime& runtime);

private:
    enum class TemporalMode : u8 {
        Off = 0,
        Taa = 1,
        SmaaT2x = 2,
        Dlaa = 3,
    };

    struct CameraState {
        std::array<float, 12> view{};
        std::array<float, 12> inv_view{};
        std::array<float, 4> proj{};
        bool valid = false;
    };

    struct Slot {
        VideoCore::HostImage image;
        vk::Image src_image{};
        vk::Format src_format{vk::Format::eUndefined};
        vk::ComponentMapping src_mapping{};
        vk::UniqueImageView src_view;
        std::vector<vk::UniqueImageView> mip_storage_views;
        std::vector<vk::UniqueImageView> mip_sampled_views;
        vk::UniqueImageView out_view_unorm;
        vk::UniqueImageView out_view_srgb;
        u32 width = 0;
        u32 height = 0;
        u32 mip_levels = 1;
        u64 processed_write_tick = ~0ull;
        u64 processed_settings_key = ~0ull;
        u64 last_used_tick = 0;
        s64 last_used_second = 0;

        // Step 4: 16x Halton sub-pixel SSAA premultiplied accumulation (Profile00..09 only,
        // allocated lazily during active bake and freed once locked & GPU idle).
        VideoCore::HostImage ssaa_accum;
        vk::UniqueImageView ssaa_accum_view;
        u32 ssaa_bake_gen = ~0u;
        u32 ssaa_sample_count = 0;
        u32 ssaa_phase_mask = 0;
        u64 ssaa_last_write_tick = ~0ull;
        u32 ssaa_last_render_frame = ~0u;
        u32 ssaa_warmup_seen = 0;
        bool ssaa_locked = false;

        // Step 5: Persistent disk cache upload / async save tracking per slot.
        u64 cached_hash_hi = 0;
        u64 cached_hash_lo = 0;
        u32 cached_upload_gen = ~0u;
        bool disk_save_queued = false;
    };

    struct ProfileSsaaState {
        static constexpr u32 kMaxSlots = 10u;
        static constexpr u32 kMaxDepthIds = 16u;
        static constexpr u32 kNumSamples = 16u;

        struct PendingCapture {
            VideoCore::ImageId color_id{};
            u64 color_uid = 0;
            BbPortraitRemaster::RegisteredOffscreenTarget target{};
        };

        u32 global_phase = 0; // 0..15 -> Halton(global_phase + 1, 2/3) - 0.5
        std::array<float, 2> cur_jitter{0.0f, -1.0f / 6.0f};
        std::array<VideoCore::ImageId, kMaxDepthIds> active_depth_ids{};
        u32 active_depth_count = 0;
        std::array<PendingCapture, kMaxSlots> pending_captures{};
        std::array<u32, kMaxSlots> slot_render_frame{};
        bool saw_render_this_frame = false;
    };

    struct ChrMakeTemporalState {
        VideoCore::ImageId depth_id{};
        u64 depth_uid = 0;
        u32 depth_w = 0;
        u32 depth_h = 0;
        float gbuf_x_sign = 1.0f;
        float gbuf_y_sign = 1.0f;
        bool pass_has_camera = false;
        CameraState pass_camera{};
        CameraState cur_camera{};
        CameraState prev_camera{};

        TemporalMode jitter_mode = TemporalMode::Off;
        u32 jitter_index = 0;
        std::array<float, 2> cur_jitter{};
        std::array<float, 2> prev_jitter{};

        // Lazy GPU targets (1344x1344), allocated only during active Character Creation temporal AA
        // and completely freed when idle >3s or upon entering gameplay.
        u32 res_w = 0;
        u32 res_h = 0;
        VideoCore::HostImage motion_image;
        vk::UniqueImageView motion_view;
        VideoCore::HostImage dlss_out_image;
        vk::UniqueImageView dlss_out_view;
        std::array<VideoCore::HostImage, 2> taa_history;
        std::array<vk::UniqueImageView, 2> taa_views;
        std::array<VideoCore::HostImage, 2> alpha_history;
        std::array<vk::UniqueImageView, 2> alpha_views;
        vk::Image cached_depth_img{};
        vk::Format cached_depth_fmt{vk::Format::eUndefined};
        vk::UniqueImageView cached_depth_view;

        u32 taa_ping = 0;
        u32 alpha_ping = 0;
        u64 active_target_uid = 0;
        TemporalMode active_mode = TemporalMode::Off;
        int active_dlss_preset = -1;
        bool has_prev_frame = false;
        bool force_reset = true;
        bool owns_dlss_feature = false;
        Dlss::FeatureDesc owned_dlss_desc{};
        std::chrono::steady_clock::time_point last_temporal_tp{};
        u64 last_used_tick = 0;
        s64 last_used_second = 0;
        bool logged_camera = false;
        int logged_mode_sig = -1;

        [[nodiscard]] bool HasGpuResources() const noexcept {
            return static_cast<bool>(motion_image) || static_cast<bool>(dlss_out_image) ||
                   static_cast<bool>(taa_history[0]) || static_cast<bool>(alpha_history[0]) ||
                   static_cast<bool>(cached_depth_view);
        }
    };

    [[nodiscard]] TemporalMode ResolveChrMakeTemporalMode() const noexcept;
    [[nodiscard]] bool IsProfileSsaaActive() const noexcept;
    bool EnsureSlotOutputImageLocked(Slot& slot, u32 w, u32 h, std::vector<Slot>& destroy_now);
    bool EnsureSlotViews(Slot& slot, VideoCore::Image& src_image,
                         const VideoCore::ImageViewInfo& info, std::vector<Slot>& destroy_now);
    bool EnsureSlotSsaaAccum(Slot& slot);
    bool AccumulateProfileSample(Runtime& runtime, VideoCore::Image& image,
                                 const VideoCore::ImageViewInfo& info,
                                 const BbPortraitRemaster::RegisteredOffscreenTarget& target,
                                 vk::ImageView& out_view_result);
    bool EnsureChrMakeResources(u32 w, u32 h, bool need_dlss, bool need_taa);
    vk::ImageView EnsureChrMakeDepthView(const VideoCore::Image& depth_img);
    void ReleaseChrMakeResources(bool wait_idle);
    void RecordMipPyramid(vk::CommandBuffer cmdbuf, vk::Image target_img,
                          const std::vector<vk::ImageView>& storage_views,
                          const std::vector<vk::ImageView>& sampled_views, u32 w, u32 h,
                          u32 levels, bool mip0_already_read_only = false) const;
    void RetireOrDestroyLocked(Slot&& slot, std::vector<Slot>& destroy_now);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;

    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout aa_pipeline_layout;
    vk::UniquePipeline aa_pipeline;
    vk::UniquePipelineLayout mip_pipeline_layout;
    vk::UniquePipeline mip_pipeline;

    vk::UniqueDescriptorSetLayout motion_desc_layout;
    vk::UniquePipelineLayout motion_pipeline_layout;
    vk::UniquePipeline motion_pipeline;
    VideoCore::HostImage motion_dummy_u32_image;
    vk::UniqueImageView motion_dummy_u32_view;
    bool motion_dummy_u32_initialized = false;

    vk::UniqueDescriptorSetLayout taa_desc_layout;
    vk::UniquePipelineLayout taa_pipeline_layout;
    vk::UniquePipeline taa_pipeline;

    vk::UniqueDescriptorSetLayout alpha_merge_desc_layout;
    vk::UniquePipelineLayout alpha_merge_pipeline_layout;
    vk::UniquePipeline alpha_merge_pipeline;

    vk::UniqueDescriptorSetLayout ssaa_desc_layout;
    vk::UniquePipelineLayout ssaa_pipeline_layout;
    vk::UniquePipeline ssaa_pipeline;

    vk::UniqueSampler trilinear_sampler;

    std::atomic<bool> dlss_failed{false};
    ChrMakeTemporalState chr_make{};
    ProfileSsaaState profile_ssaa{};

    std::mutex cache_mutex;
    std::unordered_map<u64, Slot> slots;
    std::array<Slot, ProfileSsaaState::kMaxSlots> cached_profile_slots{};
    std::vector<Slot> retired;
    std::atomic<bool> has_live_slots{false};
    bool logged_first_dispatch = false;
};

} // namespace Vulkan
