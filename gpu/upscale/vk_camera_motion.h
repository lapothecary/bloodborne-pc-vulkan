// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: camera motion vectors for temporal upscaling (docs/upscaler.md). The scene constants
// give the camera of each frame; the previous one is kept here. BB_DEBUG_MOTION=1 blends the
// motion vectors as colors into the frame before it is copied to the display.

#pragma once

#include <array>
#include <vector>

#include "common/types.h"
#include "vulkan/vk_common.h"
#include "buffers/buffer.h"
#include "textures/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class ObjectMotion;

class CameraMotion {
public:
    CameraMotion(const Instance& instance, Scheduler& scheduler,
                 VideoCore::TextureCache& texture_cache, Runtime& runtime);
    ~CameraMotion();
    void InvalidateHistory() { current.valid = previous.valid = false; }
    void SetObjectMotion(ObjectMotion* motion) noexcept {
        object_motion = motion;
    }
    /// Native Bloodborne Pass 0x2e (`velWrap`) half-res object velocity texture for this frame,
    /// used whenever full-res G-Buffer `ObjectMotion` is off (`BB_OBJECT_MOTION=0`).
    void SetNativeVelocity(vk::ImageView view, vk::ImageLayout layout, u32 fps_q4_int) noexcept {
        native_vel_view = view;
        native_vel_layout = layout;
        native_vel_fps_q4 = fps_q4_int;
    }
    /// This frame's object motion image (after RecordMotion), for the debug view; or null.
    vk::ImageView ObjectMotionView() const noexcept;
    /// 1x1 RG32UI fallback view (General layout, cleared to -1.0f sentinel) when object motion is off.
    vk::ImageView DummyObjectMotionView() const noexcept {
        return dummy_object_view ? *dummy_object_view : vk::ImageView{};
    }
    vk::Image ObjectMotionImage(u32 width, u32 height) const noexcept;

    void SetJitter(std::array<float, 2> value) noexcept {
        previous_jitter = jitter;
        jitter = value;
    }

    [[nodiscard]] bool Enabled() const noexcept {
        return debug_overlay || for_upscaler;
    }

    void SetSsrCameraTracking(bool enabled) noexcept {
        track_for_ssr = enabled;
    }

    [[nodiscard]] bool WantsPassCamera() const noexcept {
        return Enabled() || track_for_ssr;
    }

    struct SsrCameraSnapshot {
        std::array<float, 12> view{};     ///< world to view, 3x4 rows
        std::array<float, 12> inv_view{}; ///< view to world, 3x4 rows
        std::array<float, 4> proj{};      ///< x scale, y scale (+y down), z scale, z offset
        std::array<float, 2> jitter{};    ///< render-pixel jitter (0,0 when upscaler off)
        bool valid = false;
    };

    [[nodiscard]] SsrCameraSnapshot SnapshotForSsr() const noexcept {
        const Camera& cam = pass_has_camera ? pass_camera : current;
        if (!cam.valid) {
            return {};
        }
        const std::array<float, 2> active_jitter =
            for_upscaler ? jitter : std::array<float, 2>{0.0f, 0.0f};
        return {cam.view, cam.inv_view, cam.proj, active_jitter, true};
    }

    void ResetPassCameraWhenDisabled() noexcept {
        if (!Enabled()) {
            pass_has_camera = false;
            frame_has_camera = false;
            frame_gbuffer_passes = 0;
            depth_id = {};
        }
    }

    [[nodiscard]] bool DebugOverlay() const noexcept {
        return debug_overlay;
    }

    [[nodiscard]] bool PassHasCamera() const noexcept {
        return pass_has_camera;
    }

    /// Both cameras and the scene depth of the current frame are known.
    [[nodiscard]] bool Ready() const noexcept {
        return current.valid && previous.valid && depth_id;
    }
    [[nodiscard]] VideoCore::ImageId Depth() const noexcept {
        return depth_id;
    }
    /// The render size in the scene constants (the game's viewport; its targets may be
    /// allocated larger, e.g. 1916x1080 for a 1916x1078 scene), or zero before the first camera.
    [[nodiscard]] std::array<u32, 2> RenderSize() const noexcept {
        return render_size;
    }
    /// Vertical field of view and near/far planes of the current camera.
    [[nodiscard]] float VerticalFov() const noexcept;
    [[nodiscard]] float Near() const noexcept;
    /// The camera in the world: its position and its right, up and forward axes (the view to
    /// world matrix's columns; forward the way it looks).
    void CameraVectors(float position[3], float up[3], float right[3], float forward[3]) const noexcept;
    // Current projection, previous projection, and row Z of previous-view * inverse-view.
    [[nodiscard]] std::array<std::array<float, 4>, 3> TaaDepthParameters() const noexcept;

    /// Row-major post-multiply (+Y up clip space) matrices for NVIDIA DLSS-G Frame Generation.
    struct DlssgMatrices {
        std::array<float, 16> camera_view_to_clip{};
        std::array<float, 16> clip_to_camera_view{};
        std::array<float, 16> clip_to_prev_clip{};
        std::array<float, 16> prev_clip_to_clip{};
        bool valid = false;
    };
    static DlssgMatrices ComputeDlssgMatricesFromCameras(
        const std::array<float, 12>& cur_view, const std::array<float, 12>& cur_inv_view,
        const std::array<float, 4>& cur_proj, const std::array<float, 12>& prev_view,
        const std::array<float, 12>& prev_inv_view,
        const std::array<float, 4>& prev_proj) noexcept;
    bool ComputeDlssgMatrices(DlssgMatrices& out) const noexcept;
    /// Row-major left-multiply World -> View and View -> Clip (+Y up) matrices for NVIDIA DLSS-RR.
    bool ComputeDlssRrMatrices(std::array<float, 16>& world_to_view,
                               std::array<float, 16>& view_to_clip) const noexcept;
    /// bbport: the matrices and jitter of the motion of this frame, printed with an upscaler dump
    /// (BB_DUMP_TRIGGER) for offline checks of the vectors.
    void PrintState(int frame) const;

    /// Records the motion vector pass (Scheduler::Record): `depth_view` (depth aspect, General
    /// layout) into `motion_view` (RG16F storage, General), pixels, previous minus current.
    void RecordMotion(vk::ImageView depth_view, vk::ImageView motion_view, u32 width, u32 height);

    /// A bound constant buffer of 864 bytes: checks the scene constant signature.
    void OnConstants(const float* data);

    /// Raw world position (`inv_view` col 3) and raw view Z axis (`inv_view` col 2) of `current`
    /// camera, matching `SceneOcclusionCuller::UpdateCameraFromSceneConstants` convention.
    bool CurrentInvViewPosAndZ(float pos[3], float z_axis[3]) const noexcept;

    /// The G-buffer pass (5+ color targets): its depth is the scene depth.
    /// `x_sign`/`y_sign`: signs of the G-buffer pass's viewport x/y scale (window = ndc * scale +
    /// offset). The motion shaders take ndc as +y down the screen, so the projection's scales are
    /// multiplied by them: the game's viewport decides which way view +y goes, per frame.
    void OnGBufferPass(VideoCore::ImageId depth, float x_sign = 1.0f, float y_sign = 1.0f);

    /// The pass copying the finished frame (`frame`, the last target drawn) to the display: the
    /// frame's depth and camera are complete. Records the debug overlay, starts a new frame.
    void OnDisplayPass(VideoCore::ImageId frame);

private:
    struct Camera {
        std::array<float, 12> view{};     ///< world to view, 3x4 rows
        std::array<float, 12> inv_view{}; ///< view to world, 3x4 rows
        std::array<float, 4> proj{};      ///< x scale, y scale, z scale, z offset
        bool valid = false;
    };

    void Overlay(VideoCore::ImageId frame);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool debug_overlay = false;
    bool for_upscaler = false;
    bool track_for_ssr = false;
    vk::UniqueDescriptorSetLayout motion_desc_layout;
    vk::UniquePipelineLayout motion_pipeline_layout;
    vk::UniquePipeline motion_pipeline;
    VideoCore::HostImage dummy_object_image;
    vk::UniqueImageView dummy_object_view;
    bool dummy_object_ready = false;

    ObjectMotion* object_motion = nullptr;
    vk::ImageView native_vel_view{};
    vk::ImageLayout native_vel_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    u32 native_vel_fps_q4 = 0;
    Camera current, previous;
    bool frame_has_camera = false;
    /// bbport: the camera of the G-buffer pass in progress (OnConstants), committed as the frame's
    /// camera once per frame (CommitFrameCamera: the motion pass or the display pass).
    Camera pass_camera;
    bool pass_has_camera = false;
    bool committed = false;
    u32 frame_gbuffer_passes = 0;
    std::array<std::array<float, 3>, 4> pass_positions{};
    void CommitFrameCamera();
    std::array<float, 2> jitter{}, previous_jitter{};
    std::array<u32, 2> render_size{};
    VideoCore::ImageId depth_id{};
    float gbuffer_x_sign = 1.0f; ///< bbport: signs of the G-buffer viewport scales (OnGBufferPass)
    float gbuffer_y_sign = 1.0f;

    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline overlay_pipeline;
    /// Debug: the last two finished frames (RGBA8 packed), for the reprojection check.
    std::unique_ptr<VideoCore::Buffer> frames[2];
    u32 frame_index = 0;
};

} // namespace Vulkan
