// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <source_location>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include "upscale/scene_resolution.h"
#include "textures/image.h"

namespace VideoCore { class TextureCache; }
namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;

// Reduced raster targets, with native-size images retained for unmodified guest compute,
// integer texture loads, copies and CPU readbacks. All native access passes Runtime::Transit.
class SceneTargets {
public:
    SceneTargets(const Instance&, Scheduler&, Runtime&, VideoCore::TextureCache&);
    using Lookup = std::function<VideoCore::Image*(VideoCore::ImageId, u64)>;
    SceneTargets(const Instance&, Scheduler&, Runtime&, Lookup);
    ~SceneTargets();
    bool SetSize(SceneResolution::Size);
    void SetBaseSize(SceneResolution::Size base) {
        base_size = base;
        size = base;
        atomic_base_packed.store(PackMtSize(base), std::memory_order_release);
        atomic_size_packed.store(PackMtSize(base), std::memory_order_release);
    }
    SceneResolution::Size Size() const { return size; }
    SceneResolution::Size BaseSize() const { return base_size; }
    /// True when `(img_w, img_h)` equals `ref` or PS4 Gnm's 4/8-pixel tile-padded allocation for
    /// `ref` (e.g. `1680x1050 -> 1680x1052`, `1366x768 -> 1368x768`, `840x525 -> 840x528`).
    [[nodiscard]] static constexpr bool MatchesGnmSceneDim(u32 img_w, u32 img_h, u32 ref_w,
                                                           u32 ref_h) noexcept {
        if (ref_w == 0u || ref_h == 0u) {
            return false;
        }
        if (img_w == ref_w && img_h == ref_h) {
            return true;
        }
        const u32 pad4_w = (ref_w + 3u) & ~3u;
        const u32 pad4_h = (ref_h + 3u) & ~3u;
        if (img_w == pad4_w && img_h == pad4_h) {
            return true;
        }
        const u32 pad8_w = (ref_w + 7u) & ~7u;
        const u32 pad8_h = (ref_h + 7u) & ~7u;
        return img_w == pad8_w && img_h == pad8_h;
    }
    // Note: default-constructed SceneResolution::Size{} is 1920x1080 (NOT 0x0), so comparing
    // against Size{} silently disabled reduced proxies at 4K Performance (3840x2160 -> 1920x1080)
    // and 2880x1620 Quality (1.5x -> 1920x1080) (Issue #14).
    bool Reduced() const { return size.width > 0 && size.height > 0 && size != base_size; }
    [[nodiscard]] SceneResolution::Size SizeMt() const noexcept {
        return UnpackMtSize(atomic_size_packed.load(std::memory_order_acquire));
    }
    [[nodiscard]] SceneResolution::Size BaseSizeMt() const noexcept {
        return UnpackMtSize(atomic_base_packed.load(std::memory_order_acquire));
    }
    [[nodiscard]] bool ReducedMt() const noexcept {
        const auto s = SizeMt();
        const auto b = BaseSizeMt();
        return s.width > 0 && s.height > 0 && s != b;
    }
    [[nodiscard]] bool EligibleInfoMt(const VideoCore::ImageInfo& info, u32 backing_samples,
                                      vk::Format backing_fmt,
                                      vk::ImageAspectFlags aspect_mask) const noexcept;
    [[nodiscard]] bool EligibleSceneInfoMt(const VideoCore::ImageInfo& info, u32 backing_samples,
                                           vk::Format backing_fmt,
                                           vk::ImageAspectFlags aspect_mask) const noexcept;
    [[nodiscard]] SceneResolution::Size ProxySizeInfoMt(const VideoCore::ImageInfo& info,
                                                        u32 level = 0) const noexcept;
    /// A reduced proxy can stand in for the image: a 1920x1080 scene target or, scaled by
    /// the same factor, a half-resolution (960x540) one (toggle SceneHalfRes).
    bool Eligible(const VideoCore::Image&) const;
    /// Eligible at the full scene size (1920x1080): the upscaler's inputs, the scene start.
    bool EligibleScene(const VideoCore::Image&) const;
    /// The proxy size of an eligible image: the scene size divided like the native size.
    SceneResolution::Size ProxySize(const VideoCore::Image&, u32 level = 0) const;
    struct Target {
        vk::Image image;
        vk::ImageView view;
        vk::ImageLayout layout;
        vk::ImageUsageFlags usage;
    };
    Target Attachment(VideoCore::ImageId, const VideoCore::ImageViewInfo&,
                      bool discard_contents = false, bool readonly_depth = false);
    /// Returns a cached Depth-only (`eDepth` aspect, `is_storage = false`) sampled VkImageView
    /// for an existing depth proxy owned by this SceneTargets entry (zero layout/coherence mutation).
    vk::ImageView DepthSampledView(VideoCore::ImageId, const VideoCore::ImageViewInfo&);
    Target Read(VideoCore::ImageId, const VideoCore::ImageViewInfo&,
                vk::PipelineStageFlags2 = vk::PipelineStageFlagBits2::eComputeShader,
                vk::AccessFlags2 = vk::AccessFlagBits2::eShaderRead);
    /// Writes to the reduced proxy as a compute storage image (discarding previous content).
    Target StorageWrite(VideoCore::ImageId, const VideoCore::ImageViewInfo&,
                        vk::PipelineStageFlags2 = vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlags2 = vk::AccessFlagBits2::eShaderWrite);
    /// Copies one reduced color proxy level directly to another without touching native images.
    bool CopyProxy(VideoCore::ImageId src_id, u32 src_level, VideoCore::ImageId dst_id,
                   u32 dst_level);
    /// Clears existing reduced proxy levels directly without resolving or clearing the native image.
    bool TryClearColor(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                       const vk::ClearColorValue& color);
    /// Clears an existing reduced depth/stencil proxy directly without resolving or filling native.
    bool TryClearDepthStencil(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                              vk::ImageAspectFlags aspect,
                              const vk::ClearDepthStencilValue& value);
    /// A clear of `range` of a color image: the proxies it covers are not resolved first
    /// (BeginClear, before the native transition) and get the clear too (EndClear), so both
    /// copies hold the clear value and neither a resolve nor a later fill is needed.
    void BeginClear(VideoCore::Image& image, const VideoCore::SubresourceRange& range);
    void EndClear(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                  const vk::ClearColorValue& color);
    /// `caller`: for BB_SCENE_DEBUG, where the native image is accessed.
    void NativeAccess(VideoCore::Image&, vk::AccessFlags2,
                      std::source_location caller = std::source_location::current());
    /// The proxy of `image` for sampling when it holds the current content (else nullopt: the
    /// native image is current). Transitions only after other use (attachment, copy).
    /// Mipmapped targets have one proxy per level: views of one level only.
    std::optional<Target> SampleProxy(const VideoCore::Image& image,
                                      const VideoCore::ImageViewInfo& info);
    /// Whether SampleProxy would return the proxy of `image` for these levels.
    [[nodiscard]] bool ProxyCurrent(const VideoCore::Image& image, u32 level = 0,
                                    u32 levels = 1) const;
    /// Returns true if `view` is one of the reduced proxy `VkImageView` handles owned by `uid`.
    [[nodiscard]] bool OwnsView(u64 image_uid, vk::ImageView view, u32 level = 0) const;
    /// SampleProxy for a view obtained before (valid while Generation() is unchanged): the
    /// layout to sample it in.
    vk::ImageLayout PrepareSample(const VideoCore::Image& image, u32 level = 0);
    /// Changes when proxies and their views are destroyed (SetSize).
    [[nodiscard]] u64 Generation() const noexcept {
        return generation;
    }
    /// Whether NativeAccess has work for this image (a reduced-size proxy exists).
    [[nodiscard]] bool Tracks(u64 image_uid) const {
        return !copying && tracked.contains(image_uid);
    }
    void ResolveAll();
    void CleanupStaleEntries(); ///< Remove proxy entries for images no longer in texture cache
    bool debug = false; ///< BB_SCENE_DEBUG frame: print resolves and fills
private:
    struct Entry {
        VideoCore::ImageId source{};
        u64 uid = 0;
        u32 level = 0; ///< mip level of the native image this proxy stands for
        VideoCore::HostImage image;
        std::vector<std::pair<VideoCore::ImageViewInfo, vk::UniqueImageView>> views;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        vk::PipelineStageFlags2 stages = vk::PipelineStageFlagBits2::eTopOfPipe;
        vk::AccessFlags2 write_access{};
        SceneResolution::Coherence state;
        // Back-to-back partial depth/stencil clear coalescing while `!state.valid` (e.g. separate
        // depth + stencil clears after Scaleform UI wrote native stencil): once both aspects are
        // cleared with no intervening native access, clear the reduced proxy directly instead of
        // downsampling a cleared 1440p depth buffer (`scene proxy fill D32SfloatS8Uint`).
        vk::ImageAspectFlags pending_partial_ds_aspect{};
        vk::ClearDepthStencilValue pending_partial_ds_val{};
        bool preserving_partial_ds = false;
        // S6-3: Persistent cached depth/stencil resample views (auto-destroyed with Entry).
        vk::Image resample_src_img{};
        vk::Image resample_dst_img{};
        vk::Format resample_fmt = vk::Format::eUndefined;
        vk::UniqueImageView resample_depth_view;
        vk::UniqueImageView resample_stencil_view;
        vk::UniqueImageView resample_target_view;
    };
    static constexpr u64 Key(u64 uid, u32 level) {
        return uid << 4 | level;
    }
    Entry& Get(VideoCore::ImageId, u32 level = 0, bool discard_contents = false);
    vk::ImageView View(Entry&, const VideoCore::Image&, const VideoCore::ImageViewInfo&);
    void Copy(Entry&, VideoCore::Image&, bool to_native);
    // Depth/stencil formats without blit support (D32S8 on RADV) are resampled by a
    // fullscreen draw writing gl_FragDepth and, with stencil export, the stencil value.
    vk::FormatFeatureFlags Features(vk::Format) const;
    bool Blittable(vk::Format) const;
    bool ShaderResampled(const VideoCore::Image&) const;
    void Resample(Entry& e, vk::Image src, vk::Image dst, const VideoCore::Image& original,
                  vk::Extent2D dst_size);
    vk::Pipeline ResamplePipeline(vk::Format, bool stencil);
    void CreateResampleResources();
    void Transition(Entry&, vk::ImageAspectFlags, vk::ImageLayout,
                    vk::PipelineStageFlags2, vk::AccessFlags2);
    static constexpr u64 PackMtSize(SceneResolution::Size s) noexcept {
        return u64(s.width) | (u64(s.height) << 32);
    }
    static constexpr SceneResolution::Size UnpackMtSize(u64 p) noexcept {
        return {static_cast<u32>(p & 0xFFFF'FFFFull), static_cast<u32>(p >> 32)};
    }
    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    Lookup lookup;
    SceneResolution::Size size;
    SceneResolution::Size base_size{};
    std::atomic<u64> atomic_size_packed{0};
    std::atomic<u64> atomic_base_packed{0};
    std::unordered_map<u64, std::unique_ptr<Entry>> entries; ///< by Key(uid, level)
    std::unordered_set<u64> tracked; ///< uids with proxies
    bool copying = false;
    bool force_stencil_bits = false; ///< test the portable resampler on any driver
    u64 generation = 0;
    mutable std::mutex features_mutex;
    mutable std::unordered_map<vk::Format, vk::FormatFeatureFlags> format_features;
    mutable std::array<vk::FormatFeatureFlags, 256> format_table{};
    mutable std::array<std::atomic<bool>, 256> format_known{};
    std::array<std::pair<u64, Entry*>, 8> recent{}; ///< last entries by Key
    u32 recent_next = 0;
    vk::UniqueShaderModule fs_tri_vert, depth_frag, depth_stencil_frag, stencil_bits_frag;
    vk::UniqueDescriptorSetLayout resample_set_layout;
    vk::UniquePipelineLayout resample_layout;
    std::vector<std::pair<std::pair<vk::Format, bool>, vk::UniquePipeline>> resample_pipelines;
};
} // namespace Vulkan
