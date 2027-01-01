// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: temporal upscaling of Bloodborne's HDR scene color (docs/upscaler.md). BB_UPSCALER=fsr3
// runs FSR 3.1 (FireBurn/FSR-Vulkan, native Vulkan) on the scene color right before the
// post-processing combine pass, with the scene depth and camera motion vectors, and writes the
// result back so the game's own post, tonemap and UI continue unchanged (Native AA preset).
//
// Guest targets stay at 1920x1080. Host scene targets use output/preset dimensions,
// resized at frame boundaries. At 1080p HDR reconstruction precedes post; other outputs
// reconstruct tonemapped scene proxies before output-size UI/display composition.
// BB_RENDER_RES retains the older startup-patched guest-resolution path.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "shader/bb_shader_ids.h"
#include "vulkan/vk_common.h"
#include "upscale/vk_dlss.h"
#include "upscale/vk_fsr4.h"
#include "textures/image.h"

struct FfxVkPortableUpscaleContext;

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class FrameGeneration;

class Instance;
class NativePostFx;
class Scheduler;
class Runtime;
class CameraMotion;
class SceneTargets;

/// bbport BB_FINAL_DUMP_TRIGGER: the frame as presented (after FSR and post processing) is saved
/// as final_<w>x<h> in BB_DUMP_DIR when the trigger file exists (consumed). `image` in General.
/// An image's level 0 as a raw file (block-compressed: 1 byte per texel), after the commands so far.
void DumpRaw(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
             vk::Image image, u32 width, u32 height, u32 bytes_per_texel, int index, const char* name,
             const char* format);
/// One presented image as a raw file (<dir>/f<index>_<name>_...raw), after the commands so far.
void DumpPresented(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                   vk::Image image, u32 width, u32 height, vk::Format format, int index,
                   const char* name);
void DumpFinalFrameIfDue(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                         vk::Image image, u32 width, u32 height, vk::Format format);

class TemporalUpscaler {
public:
    TemporalUpscaler(const Instance& instance, Scheduler& scheduler,
                     VideoCore::TextureCache& texture_cache, Runtime& runtime,
                     CameraMotion& camera_motion, SceneTargets& scene_targets);
    ~TemporalUpscaler();

    [[nodiscard]] bool Enabled() const noexcept {
        return enabled;
    }

    /// Attaches NativePostFx so post-tonemap AA/RCAS/blit passes snapshot the exact pre-HUD SDR
    /// frame right before Scaleform HUD draws (for pixel-exact HDR10 paper-white HUD isolation).
    void SetNativePostFx(NativePostFx* postfx) noexcept {
        native_postfx = postfx;
    }

    /// A draw into a full-size RGBA16F target with the scene depth: the scene color.
    void OnSceneColor(VideoCore::ImageId color);

    /// A blended (transparent) draw into the scene color that is not a full-screen pass: the
    /// first one of a frame snapshots the opaque scene for the reactive mask. Returns true if it ended rendering.
    bool OnBlendedSceneDraw();

    /// A full-screen pass into the scene color: after a snapshot, the reactive mask is taken
    /// before it (the fog composite rewrites every pixel). Returns true if it ended rendering.
    bool OnSceneComposite();

    /// Before a compute dispatch: the post-processing combine shader triggers the upscale.
    void OnDispatch(u64 cs_hash);

    /// Phase 1 (v1.2.4): Linear HDR temporal AA / upscaling before NativePostFX.
    /// True for DLAA/DLSS/FSR 3.1/FSR 4/TAA when BB_HDR_PREPOST_AA != 0 (false for SMAA/FXAA/Off).
    [[nodiscard]] bool WantsPrePostHdr() const noexcept;
    /// True when post-tonemap SMAA T2x temporal AA is active (explicit SMAA T2x or TAA fallback
    /// when output resolution exceeds startup render resolution).
    [[nodiscard]] bool SmaaT2xWanted() const noexcept;
    /// True when any post-tonemap LDR AA pass (SMAA 1x / SMAA T2x / FXAA 3.11) is active.
    [[nodiscard]] bool PostLdrAaActive() const noexcept;

    struct PrePostInput {
        vk::Image color_image{};
        vk::ImageView color_view{};
        vk::ImageLayout color_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        vk::ImageUsageFlags color_usage{};
        vk::Extent2D render_extent{};
        vk::Extent2D output_extent{};
        vk::Image depth_image{};
        vk::ImageView depth_view{};
        vk::ImageLayout depth_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        vk::Format depth_format = vk::Format::eUndefined;
        bool reduced_proxy = false;
    };
    /// Resolves the true render-resolution Linear HDR & Depth inputs for NativePostFX, reading
    /// reduced SceneTargets proxies directly without triggering a full-res resolve blit.
    PrePostInput ResolvePrePostInput(VideoCore::ImageId hdr_id, vk::ImageView default_hdr_view,
                                     VideoCore::ImageId depth_id, vk::ImageView default_depth_view);

    struct ReducedAttachment {
        vk::Image image{};
        vk::ImageView view{};
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        vk::Extent2D extent{};
    };
    /// True when `image` is actively rendered through a reduced-size SceneTargets proxy.
    [[nodiscard]] bool IsReducedSceneTarget(const VideoCore::Image& image) const;
    /// Acquires `id`'s reduced-size SceneTargets color attachment proxy for full-screen overwrite
    /// (e.g. NativePostFX Tonemap when Upscaler is Off and output < startup render resolution).
    ReducedAttachment AcquireReducedColorAttachment(VideoCore::ImageId id,
                                                    const VideoCore::ImageViewInfo& info,
                                                    bool discard_contents = false);

    struct PrePostHdrResult {
        bool executed = false;
        vk::Image image{};
        vk::ImageView view{};
        vk::Extent2D extent{};
        bool use_ui_target = false;
        vk::Image ui_image{};
        vk::ImageView ui_view{};
    };
    /// Runs DLAA/DLSS/FSR 3.1/FSR 4/TAA in Linear HDR (`R16G16B16A16_SFLOAT`) inside NativePostFX.
    /// Transitions `output_image` to `eShaderReadOnlyOptimal` for subsequent PostFX stages and
    /// optionally prepares `ui_image` as Tonemap's direct output target (zero extra blit).
    PrePostHdrResult RunPrePostHdr(VideoCore::ImageId hdr_id, vk::Image src_img,
                                   vk::ImageView src_view, vk::ImageLayout src_layout,
                                   vk::Extent2D src_extent, vk::ImageUsageFlags src_usage,
                                   bool src_is_guest_hdr, VideoCore::ImageId out_id,
                                   vk::Format out_format, vk::Extent2D out_extent_guest);

    /// Stage PT-4A: True when NVIDIA DLSS 3.5/4 Ray Reconstruction should capture G-Buffer guides
    /// and replace standard DLSS-SR with unified neural denoising + upscaling this frame.
    [[nodiscard]] bool WantsDlssRr() const;
    /// Stage PT-4A: Converts live Deferred G-Buffer (`RT0..RT3 + Depth + optional Specular Hit
    /// Distance`) into NVIDIA-spec linear DLSS-RR guide buffers (`RGBA16F` Diffuse Albedo,
    /// `RGBA16F` EnvBRDF Specular Albedo, `RGBA16F` World Normal + Roughness, `R16F` Hit Distance).
    /// Strictly 0.00 ms and 0 B VRAM whenever `WantsDlssRr()` is false.
    void CaptureDlssRrGuides(vk::ImageView depth_view, vk::ImageLayout depth_layout,
                             vk::ImageView normal_view, vk::ImageLayout normal_layout,
                             vk::ImageView mat_view, vk::ImageLayout mat_layout,
                             vk::ImageView g0_view, vk::ImageLayout g0_layout,
                             vk::ImageView g2_view, vk::ImageLayout g2_layout,
                             vk::ImageView spec_hit_view, u32 render_w, u32 render_h);

    /// Start of a frame in the command stream (display pass).
    bool OnFrameStart();
    bool RasterScaling() const;
    /// bbport: LOD bias for scene materials, log2(render / output) while a reduced scene is
    /// upscaled (0 at native size, for TAA and without an upscaler).
    [[nodiscard]] float SceneMipBias() const;
    /// bbport: the state RedirectColor/RedirectDepth/RasterScaling depend on, for memoizing a
    /// draw's render state (Rasterizer::BeginRendering).
    [[nodiscard]] u64 RedirectState() const noexcept {
        return u64(ui_phase) | u64(display_redirect) << 1 | u64(done_this_frame) << 2 |
               u64(ui_in_place) << 3 | u64(display_in_place) << 4 |
               u64(ui_hud_started) << 5 | u64(hudless_taken) << 6 |
               u64(ui_color.index) << 8 | u64(ui_depth.index) << 36;
    }


    /// Increments whenever off-screen UI targets (`ui_image`/`ui_depth_image`) are recreated or
    /// released, invalidating any cached render-pass attachment views (`BeginMemo`).
    [[nodiscard]] u64 UiGeneration() const noexcept {
        return ui_generation;
    }

    /// This frame's sub-pixel jitter in pixels (screen x right, y down); zero when off and after
    /// the upscale (post and UI are not jittered).
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept {
        return done_this_frame ? std::array<float, 2>{} : jitter;
    }

    /// Phase 4.2b: Guest-thread / Stage-B flip epoch hooks so `GXWorker:1..5` compute the exact
    /// Halton sub-pixel jitter phase for the guest frame being built even when `SubmitsAhead=2`
    /// overlaps guest frame `K+1` with Stage B's `DisplayPass` of frame `K`.
    static void NoteGuestFlipSubmittedForMt() noexcept;
    [[nodiscard]] static u32 GuestFlipsSubmittedForMt() noexcept;
    [[nodiscard]] static u32 StageBFlipsRetiredForMt() noexcept;
    void OnStageBFlipRetiredForMt() noexcept;
    [[nodiscard]] std::array<float, 2> MtJitterForGuestFrame() const noexcept;
    [[nodiscard]] float SceneMipBiasMt() const noexcept {
        return std::bit_cast<float>(mt_scene_mip_bias_bits.load(std::memory_order_relaxed));
    }
    [[nodiscard]] bool RedirectsSampledMt(VideoCore::ImageId image) const noexcept {
        const u32 idx = mt_redirected_sampled_id.load(std::memory_order_relaxed);
        return idx != 0u && image.index == idx;
    }
    [[nodiscard]] bool IsUiColorMt(VideoCore::ImageId image) const noexcept {
        const u32 idx = mt_ui_color_id.load(std::memory_order_relaxed);
        return idx != 0u && image.index == idx;
    }

    // Scaled presets.

    /// After identifying this draw's targets, before drawing any UI pixels. Menus use
    /// spatial background copy and native UI, without needing scene depth or FSR history.
    void OnDraw(u64 vs_hash, u64 ps_hash, VideoCore::ImageId color, VideoCore::ImageId depth,
                bool native_viewport);

    /// A pass's first color target: the last render-size RGBA8 target before the UI is the
    /// game's finished frame.
    void OnColorTarget(VideoCore::ImageId color);

    struct Target {
        vk::ImageView view;
        vk::ImageLayout layout;
        u32 width, height;
        bool native_ui = false;
    };
    /// Render target redirection (UI passes, display pass): false when not redirected.
    /// `view` is the game's view of the image: redirected views mirror its format (sRGB) and,
    /// for sampling, its channel swizzle.
    bool RedirectColor(VideoCore::ImageId color, const VideoCore::ImageViewInfo& view,
                       Target& target);
    bool RedirectDepth(VideoCore::ImageId depth, Target& target);
    /// Whether `address` is the UI's colour target (the one RedirectColor redirects).
    [[nodiscard]] bool IsUiColorAddress(VAddr address) const;
    /// A sampled image replaced by the upscaled frame (post-Yebis passes during ui_phase and the
    /// final display pass).
    bool RedirectSampled(VideoCore::ImageId image, const VideoCore::ImageViewInfo& info,
                         vk::ImageView& view, vk::ImageLayout& layout);
    /// Whether RedirectSampled would replace `image` (it may record a barrier then).
    [[nodiscard]] bool RedirectsSampled(VideoCore::ImageId image) const {
        return image == ui_color &&
               ((display_redirect && !display_in_place) || (ui_phase && !ui_in_place));
    }
    /// Whether `image` is currently being redirected to offscreen `ui_image` as color target.
    [[nodiscard]] bool IsUiColorRedirected(VideoCore::ImageId image) const noexcept {
        return ui_phase && !ui_in_place && image == ui_color;
    }
    /// Exact view format & component swizzle last used by RedirectSampled on `ui_image`,
    /// so Presenter::EncodeInterpolated matches PassFusion's fused Gamma 1D LUT pass identically.
    [[nodiscard]] bool LastSampledViewParams(vk::Format& out_format,
                                             vk::ComponentMapping& out_mapping) const noexcept {
        if (!has_last_sampled_view) {
            return false;
        }
        out_format = last_sampled_format;
        out_mapping = last_sampled_mapping;
        return true;
    }

    /// Presenter: the output-size display buffer standing in for the guest one at `address`.
    struct Display {
        vk::Image image;
        vk::ImageView sampled_view;
        vk::Format format;
        u32 width, height;
    };
    bool DisplayOverride(VAddr address, Display& display,
                         vk::Format view_format = vk::Format::eUndefined,
                         vk::ComponentMapping view_mapping = {});
    /// The game's display pass of `address` begins (recording thread): frame generation
    /// interpolates this frame now, its scene with the UI complete.
    void OnDisplayPassStart(VAddr address);
    /// The frame's UI is being drawn (after the scaled scene, before the display pass).
    bool InUiPhase() const {
        return ui_phase;
    }
    /// Frame generation (null until made); the presenter takes its outputs.
    FrameGeneration* GetFrameGeneration() const {
        return frame_generation.get();
    }
    /// Pack #2: True when frame generation wants the display pass to populate its own buffer.
    [[nodiscard]] bool FrameGenWanted() const noexcept;
    /// Forwards Bloodborne's native Pass 0x2e (`velWrap`) object velocity view into CameraMotion
    /// so both temporal upscalers and Frame Generation receive exact character/cloth/weapon MVs.
    void SetNativeObjectVelocity(vk::ImageView view, vk::ImageLayout layout,
                                 u32 fps_q4_int) noexcept;
    /// Pack #2: True when the display pass input (`ui_color`) is redirected to `ui_image`.
    [[nodiscard]] bool IsDisplayRedirected() const noexcept {
        return display_redirect && !display_in_place;
    }
    /// Pack #2: Output extent of `ui_image` when `IsDisplayRedirected()` is true.
    [[nodiscard]] vk::Extent2D UiExtent() const noexcept {
        return vk::Extent2D{ui_width, ui_height};
    }
    /// BB_PRESENT_DUMP_TRIGGER: whether this presented frame is to be saved (consumes the trigger).
    bool PresentDumpDue();
    /// Saves `image` (General layout, 4 bytes a pixel) as present_<w>x<h> in BB_DUMP_DIR.
    void DumpPresented(vk::Image image, u32 width, u32 height, vk::Format format);

private:
    /// bbport: views of guest images the upscaler reads, kept across frames: FSR 4 registers
    /// images by view in a registry of eight (a new view per frame filled it at Native AA).
    vk::ImageView CachedView(const VideoCore::Image& image, vk::Format format,
                             vk::ImageAspectFlags aspect);
    struct ViewEntry {
        vk::Image image;
        u64 uid = 0;
        vk::Format format{};
        vk::ImageAspectFlags aspect{};
        vk::ImageView view;
        u64 last_use = 0;
    };
    std::array<ViewEntry, 6> view_cache{};
    u64 view_uses = 0;

    void Run();
    void RunScaled();
    void RunUiOnly(VideoCore::ImageId color, VideoCore::ImageId depth);
    void EnsureUiResources(u32 width, u32 height, vk::Format color, vk::Format depth);
    void PrepareUiDepth(VideoCore::ImageId depth);
    /// Render size below the scaled-preset output size (the resolution patch is on).
    [[nodiscard]] bool Scaled() const;
    /// A target of the patched render size: the game allocates it with aligned dimensions
    /// (a 1916x1078 scene in 1916x1080 targets).
    [[nodiscard]] bool RenderTarget(u32 w, u32 h) const {
        if (!scaled_session) return w == 1920 && h == 1080;
        return w >= render_width && h >= render_height && w < render_width + 8 &&
               h < render_height + 8;
    }
    /// The scene's size inside a `w` x `h` render target: the game's viewport.
    [[nodiscard]] std::array<u32, 2> SceneSize(u32 w, u32 h) const;
    // The scene color is drawn into a reduced SceneTargets proxy (live presets).
    [[nodiscard]] bool ReducedScene(const VideoCore::Image& color) const;
    /// Available and switched on (menu setting, toggle 1 << 24).
    [[nodiscard]] bool Active() const;
    [[nodiscard]] bool ReactiveOn() const;
    /// SMAA wanted on this frame's scene: aa_mode=smaa/smaa_t2x, no upscaler, a 3D scene.
    [[nodiscard]] bool SmaaWanted() const;
    /// Native Vulkan FXAA 3.11 wanted: aa_mode=fxaa, no upscaler, NativePostFX enabled (Yebis2
    /// runs Bloodborne's own FXAA when NativePostFX is off), a 3D scene.
    [[nodiscard]] bool FxaaWanted() const;
    /// Any post-tonemap LDR AA pass (SMAA 1x / SMAA T2x / native FXAA 3.11) wanted this frame.
    [[nodiscard]] bool PostLdrAaWanted() const;
    /// True when pre-UI LDR AMD FidelityFX RCAS should sharpen the 3D scene target (Upscaler Off).
    [[nodiscard]] bool SharpenLdrWanted() const noexcept;
    /// Runs pre-UI post-LDR AA (FXAA/SMAA) and/or AMD FidelityFX RCAS on guest `ldr_target`.
    void ApplyPreUiPostLdr(VideoCore::ImageId color);
    /// Runs AMD FidelityFX RCAS (`taa_sharpen_ldr_in_pipeline`, FSR_RCAS_DENOISE=1) directly on an
    /// 8-bit `RGBA8` `eGeneral` source view (zero `RGBA32F` copy / `blitImage`). When `dst_view` is
    /// non-null, writes directly into `dst_view` (eliminating the final `copyImage` too) and
    /// returns null; otherwise writes into `extra_sharpen_ldr_image` and returns it for copy-back.
    /// When `amount_override >= 0.0f`, uses that exact strength without re-reading settings.
    vk::Image RunLdrRcasDirect(vk::ImageView src_view, vk::ImageView dst_view, u32 w, u32 h,
                               float amount_override = -1.0f);
    /// Lazily creates the `eR8G8B8A8Unorm` compute storage view of `ui_image`.
    vk::ImageView EnsureUiStorageView();
    /// Lazily creates/resizes the `eR8G8B8A8Unorm` RCAS scratch image (`extra_sharpen_ldr_image`).
    void EnsureExtraSharpenLdrScratch(u32 w, u32 h);
    /// Legacy fallback for non-`eStorage` LDR images.
    vk::Image RunLdrRcas(vk::Image src_img, vk::ImageLayout src_layout, u32 w, u32 h);
    /// Runs SMAA 1x / SMAA T2x / native FXAA 3.11 on `color` (or its `scene_targets` proxy) and
    /// returns the smoothed image in GENERAL layout (null if it could not run).
    vk::Image RunSmaa(VideoCore::ImageId color, bool proxy = false);
    bool EnsureResources(u32 width, u32 height, u32 out_width, u32 out_height, bool hdr);
    /// Releases the FSR 3 context and shared upscaler intermediate images back to VMA/WDDM.
    void ReleaseUpscalerResources();
    /// Releases off-screen UI composition targets when gameplay runs zero-copy in-place.
    void ReleaseUiResources();
    void CreatePipelines();
    /// Records the reactive mask pass; false when there is no snapshot this frame.
    bool RecordReactive(vk::ImageView color_view);
    /// FSR 4 is selected, possible in this session (not BB_RENDER_RES) and has not failed.
    [[nodiscard]] bool UseFsr4() const;
    /// bbport: DLSS selected and the bridge is ready (NVIDIA RTX, gpu/dlss_bridge).
    [[nodiscard]] bool UseDlss() const;
    /// Records DLSS into `cmdbuf` (output in General). `hdr`: linear scene color input.
    bool RecordDlss(vk::CommandBuffer cmdbuf, const Dlss::Resource& color,
                    const Dlss::Resource& depth, u32 w, u32 h, u32 ow, u32 oh, float frame_ms,
                    bool hdr);
    /// Records FSR 4 into output_image; on a permanent failure FSR 3 takes over.
    bool RecordFsr4(vk::CommandBuffer cmdbuf, Fsr4Upscaler::Image color, Fsr4Upscaler::Image depth,
                    u32 w, u32 h, u32 ow, u32 oh, float frame_ms);
    void RecordTaa(vk::CommandBuffer cmdbuf, vk::ImageView color, vk::ImageView depth,
                   bool has_reactive = false);
    /// AMD FidelityFX RCAS (`taa_sharpen.comp`, FSR_RCAS_DENOISE=1) on `target` (`output_image`
    /// when !ldr, `ui_image` when ldr) in General layout. With `full_strength` (or DLSS/DLAA which
    /// has no internal sharpening) applies the full 0..2 menu range; otherwise adds the 1..2
    /// portion past FSR's 1.0 maximum.
    void ExtraSharpen(vk::Image target, bool ldr, u32 w, u32 h, bool full_strength = false);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    CameraMotion& camera_motion;
    SceneTargets& scene_targets;
    int applied_preset = -1;
    int applied_upscaler = -1;
    int applied_dlss_preset = -1;
    int applied_dlss_rr_preset = -1;
    int applied_aa_mode = -1;
    bool dispatched_last_frame = false;
    bool last_active = false, last_jitter = false;


    bool enabled = false;
    bool failed = false;
    bool taa_size_fallback = false; ///< TAA selected while render != output -> clean SMAA T2x fallback
    bool taa_fallback_logged = false;
    /// An FSR 3 dispatch recorded on a recording thread failed; `failed` at the next frame.
    std::atomic<bool> dispatch_failed{false};
    u64 trigger_hash = 0x9a9cf8a9;
    VideoCore::ImageId scene_color{};
    bool done_this_frame = false;
    bool hdr_prepost_done = false; ///< Phase 1: Linear HDR AA/upscale already ran inside NativePostFX
    u32 preset_file_frames = 0; ///< BB_PRESET_FILE polling
    u32 applied_output = 0; ///< BbSettings::PackSize
    float applied_aspect = 0.0f; ///< the output's, given to the game's camera
    bool snapshot_taken = false;
    bool opaque_valid = false;
    bool opaque_layout_general = false; ///< Tracks whether `opaque_image` has left eUndefined -> eGeneral
    bool mask_ready = false;
    std::array<float, 2> jitter{};
    u32 jitter_index = 0;
    bool reset = true;
    u64 frame_id = 0;
    std::chrono::steady_clock::time_point last_frame{};

    u32 width = 0, height = 0;             ///< render size
    u32 out_width = 0, out_height = 0;     ///< output size of the context
    bool context_hdr = true;
    u32 target_width = 1920, target_height = 1080; ///< output size of scaled presets
    u64 ui_trigger_vs = Shader::Ids::kVsGxSimple.hash;
    VideoCore::ImageId ldr_target{};
    VideoCore::ImageId ui_color{}, ui_depth{};
    bool ui_phase = false;         ///< from the upscale to the next display pass
    bool ui_in_place = false;      ///< native-size guest target: scale UI viewport in-place without ui_image blit
    u32 ui_in_place_streak = 0;    ///< consecutive zero-copy in-place UI frames (for low-VRAM cleanup)
    bool ui_hud_started = false;   ///< true once the first actual Scaleform HUD draw begins (after post-Yebis Glow/AA)
    const bool ui_trace_on = std::getenv("BB_UI_TRACE") != nullptr; ///< diagnostics
    std::string ui_trace;
    bool display_redirect = false; ///< the display pass of an upscaled frame
    bool display_in_place = false; ///< display pass samples guest ui_color directly into host display.image
    bool ui_read_barrier = false;
    bool has_last_sampled_view = false;
    vk::Format last_sampled_format{};
    vk::ComponentMapping last_sampled_mapping{};
    VideoCore::HostImage ui_image;
    VideoCore::HostImage ui_depth_image;
    vk::UniqueImageView ui_view;
    vk::UniqueImageView ui_depth_view;
    bool depth_blit = false;
    bool scaled_session = false;
    u32 ui_width = 0, ui_height = 0;
    u64 ui_generation = 0;
    u32 render_width = 0, render_height = 0;
    vk::Format ui_format = vk::Format::eUndefined;
    vk::Format ui_depth_format = vk::Format::eUndefined;
    /// Views of the port's images in the formats/swizzles the game's views use.
    struct MirrorView {
        vk::Image image{};
        vk::Format format;
        vk::ComponentMapping mapping;
        bool sampled_only = false;
        vk::UniqueImageView view;
    };
    vk::ImageView Mirror(vk::Image image, std::vector<MirrorView>& views, vk::Format format,
                         vk::ComponentMapping mapping, bool sampled_only = false);
    std::vector<MirrorView> ui_views;
    struct DisplayImage {
        VideoCore::HostImage image;
        std::vector<MirrorView> views;
        vk::Format format{};
        u32 width = 0, height = 0;
        u64 ui_generation = 0;
        bool valid = false;
    };
    std::mutex display_mutex;
    int present_dump_remaining = 0, present_dump_index = 0;
    std::unordered_map<VAddr, DisplayImage> displays;
    FfxVkPortableUpscaleContext* context = nullptr;
    bool resources_ready = false; ///< images below match width/height/out size
    bool resources_fsr4 = false;  ///< made for FSR 4 (no FSR 3 context)
    bool resources_taa = false;
    std::unique_ptr<Fsr4Upscaler> fsr4;
    std::unique_ptr<class FrameGeneration> frame_generation;
    /// aa_mode=smaa without an upscaler (RunSmaa); made on first use.
    std::unique_ptr<class Smaa> smaa;
    bool smaa_done = false; ///< this frame's SMAA ran at the game's own size (OnDraw)
    bool hudless_taken = false; ///< this frame's UI-less image went to frame generation
    /// Inputs of this frame's scene run, for frame generation (CaptureFrameGenScene).
    void CaptureFrameGenScene(vk::Image depth_image, vk::Format depth_format,
                              vk::ImageLayout depth_layout, vk::Image motion_img,
                              vk::ImageView motion_v, u32 w, u32 h, u32 ow, u32 oh, float frame_ms,
                              bool frame_reset);
    void EnsureFgMotionResources(u32 w, u32 h);
    VideoCore::HostImage fg_motion_image;
    vk::UniqueImageView fg_motion_view;
    u32 fg_motion_w = 0, fg_motion_h = 0;
    bool fsr4_failed = false;
    bool dlss_failed = false;
    bool dlss_rr_failed = false;
    bool dlss_rr_feature_live = false;
    bool dlss_sr_feature_live = false;
    // Stage PT-4A: Lazily allocated NVIDIA DLSS-RR G-Buffer guide buffers (strictly 0 B when Off).
    void EnsureDlssRrGuideResources(u32 w, u32 h);
    void ReleaseDlssRrGuideResources(bool wait_idle = true);
    VideoCore::HostImage rr_diff_albedo_image;
    VideoCore::HostImage rr_spec_albedo_image;
    VideoCore::HostImage rr_normal_rough_image;
    VideoCore::HostImage rr_spec_hit_image;
    vk::UniqueImageView rr_diff_albedo_view;
    vk::UniqueImageView rr_spec_albedo_view;
    vk::UniqueImageView rr_normal_rough_view;
    vk::UniqueImageView rr_spec_hit_view;
    vk::UniqueDescriptorSetLayout rr_guide_desc_layout;
    vk::UniquePipelineLayout rr_guide_pipeline_layout;
    vk::UniquePipeline rr_guide_pipeline;
    vk::UniqueSampler rr_point_sampler;
    vk::UniqueSampler rr_linear_sampler;
    u32 rr_guides_w = 0, rr_guides_h = 0;
    bool rr_guides_ready = false;
    bool rr_guides_has_hit_dist = false;
    u32 rr_missed_guide_frames = 0;
    VideoCore::HostImage motion_image;
    VideoCore::HostImage output_image;
    vk::UniqueImageView motion_view;
    vk::UniqueImageView output_view;
    VideoCore::HostImage opaque_image;   ///< scene color before the blended draws
    VideoCore::HostImage reactive_image; ///< R8 reactive mask
    vk::UniqueImageView opaque_view;
    vk::UniqueImageView reactive_view;
    vk::UniqueDescriptorSetLayout reactive_desc_layout;
    vk::UniquePipelineLayout reactive_pipeline_layout;
    vk::UniquePipeline reactive_pipeline;
    vk::UniqueDescriptorSetLayout merge_desc_layout;
    vk::UniquePipelineLayout merge_pipeline_layout;
    vk::UniquePipeline merge_pipeline;
    vk::UniqueDescriptorSetLayout debug_desc_layout;
    vk::UniquePipelineLayout debug_pipeline_layout;
    vk::UniquePipeline debug_pipeline;
    vk::UniquePipeline debug_ldr_pipeline;
    void RecordDebugOverlay(vk::Image target, bool ldr, u32 ow, u32 oh, bool has_reactive);
    std::array<VideoCore::HostImage, 2> taa_history;
    std::array<vk::UniqueImageView, 2> taa_history_views;
    u32 taa_next = 0;
    vk::UniqueSampler taa_sampler;
    vk::UniqueDescriptorSetLayout taa_desc_layout;
    vk::UniquePipelineLayout taa_pipeline_layout;
    vk::UniquePipeline taa_pipeline;
    vk::UniqueDescriptorSetLayout taa_sharpen_desc_layout;
    vk::UniquePipelineLayout taa_sharpen_pipeline_layout;
    vk::UniquePipeline taa_sharpen_pipeline;
    vk::UniquePipeline taa_sharpen_ldr_pipeline;
    vk::UniquePipeline taa_sharpen_ldr_in_pipeline;
    // bbport: FSR 4 in linear light on the scaled presets (fsr4_color.comp): the decoded input
    // and the passes that decode it and encode the output again.
    VideoCore::HostImage fsr4_linear_image;
    bool fsr4_linear_frame = false; ///< this frame's FSR 4 input was decoded (and the output encoded)
    vk::UniqueImageView fsr4_linear_view;
    vk::UniqueDescriptorSetLayout fsr4_decode_desc_layout;
    vk::UniquePipelineLayout fsr4_decode_pipeline_layout;
    vk::UniquePipeline fsr4_decode_pipeline;
    vk::UniqueDescriptorSetLayout fsr4_encode_desc_layout;
    vk::UniquePipelineLayout fsr4_encode_pipeline_layout;
    vk::UniquePipeline fsr4_encode_pipeline;
    vk::UniqueSampler fsr4_linear_sampler;
    vk::UniqueDescriptorSetLayout fsr4_reactive_desc_layout;
    vk::UniquePipelineLayout fsr4_reactive_pipeline_layout;
    vk::UniquePipeline fsr4_reactive_pipeline;
    /// bbport: FSR 4 takes no reactive mask: its output is blended with `color` (the frame it
    /// upscaled, render size, General layout, same colour space as the output) where the mask
    /// marks blended effects (fsr4_reactive.comp). Recorded after FSR 4 into `cmdbuf`.
    void RecordFsr4Reactive(vk::CommandBuffer cmdbuf, vk::ImageView color, u32 w, u32 h, u32 ow,
                            u32 oh);
    // ExtraSharpen / RunLdrRcas: RGBA32F input copy (RCAS reads neighbours), optional RGBA8Unorm
    // output for guest ldr_target copies, and ui_image UNORM storage view.
    VideoCore::HostImage extra_sharpen_image;
    vk::UniqueImageView extra_sharpen_view;
    u32 extra_sharpen_width = 0, extra_sharpen_height = 0;
    VideoCore::HostImage extra_sharpen_ldr_image;
    vk::UniqueImageView extra_sharpen_ldr_view;
    u32 extra_sharpen_ldr_width = 0, extra_sharpen_ldr_height = 0;
    vk::UniqueImageView ui_storage_view;
    // Live preset resampling in scaled_session when the chosen preset differs from startup BB_RENDER_RES.
    VideoCore::HostImage live_color_image;
    VideoCore::HostImage live_depth_image;
    vk::UniqueImageView live_color_view;
    vk::UniqueImageView live_depth_view;
    u32 live_input_w = 0, live_input_h = 0;
    vk::Format live_color_fmt = vk::Format::eUndefined;
    vk::Format live_depth_fmt = vk::Format::eUndefined;
    void EnsureLiveInputResources(u32 w, u32 h, vk::Format color_fmt, vk::Format depth_fmt);

    NativePostFx* native_postfx = nullptr;
    std::atomic<u64> mt_jitter_state{0};
    std::atomic<u32> mt_scene_mip_bias_bits{0};
    std::atomic<u32> mt_redirected_sampled_id{0};
    std::atomic<u32> mt_ui_color_id{0};
    u32 stage_b_flips_retired = 0;
    bool flip_frame_started = false;
};

} // namespace Vulkan
