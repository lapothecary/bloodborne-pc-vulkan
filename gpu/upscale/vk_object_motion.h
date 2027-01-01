// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: object motion vectors for temporal upscaling (docs/ROADMAP.md, step 1).
//
// G-buffer shaders preserve clip positions for the exact indexed range of each draw.
// Matching includes vertex streams, index contents and base offsets. A missing match falls
// back to camera motion. See motion_history.h for CPU bookkeeping and its regression test.

#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include "upscale/motion_history.h"

#include "common/types.h"
#include "vulkan/vk_common.h"
#include "textures/image.h"

namespace Vulkan {

class Instance;
class Scheduler;
struct RenderState;
class TemporalUpscaler;
class CameraMotion;

class ObjectMotion {
public:
    ObjectMotion(const Instance& instance, Scheduler& scheduler);
    ~ObjectMotion();

    /// Canonical runtime predicate for 7-MRT (`0xBF`) Object Motion Vectors shared across
    /// `PipelineCache`, `Rasterizer::BeginRenderingFull`, and `VkGbufMdiPass` so 6-MRT vs 8-MRT
    /// attachment selection never disagrees across FXAA, TAA, DLAA, FSR, DLSS, SMAA T2x, FG, or
    /// Debug Overlay. Frame-latched by `SyncRuntimeState()` at display-pass boundaries.
    [[nodiscard]] static bool IsRuntimeActive(const TemporalUpscaler* upscaler,
                                              const CameraMotion* camera_motion) noexcept;
    [[nodiscard]] static bool IsRuntimeActiveFast() noexcept {
        return s_runtime_active.load(std::memory_order_acquire);
    }
    [[nodiscard]] static bool IsSupportedFast() noexcept {
        return s_supported.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool Supported() const noexcept {
        return supported;
    }
    [[nodiscard]] bool Enabled() const noexcept {
        return active.load(std::memory_order_acquire);
    }
    /// Permanent Set 1 descriptor set pointing to the 16-byte host-mapped `addr_buffer`
    /// (`{params_bda, positions_bda}`, `{0, 0}` when dormant). Always valid while `ObjectMotion`
    /// lives so cached `vs.motion_vectors` pipelines can bind Set 1 unconditionally.
    [[nodiscard]] vk::DescriptorSet AddrSet() const noexcept {
        return addr_set;
    }

    using DrawInfo = Motion::Draw;
    u32 PrepareDraw(const DrawInfo& draw);
    /// Phase 4.2b: Thread-safe G-Buffer object-motion parameter allocation for `GXWorker:1..5`.
    u32 PrepareDrawMt(u32 guest_flip_epoch, bool gated, const Motion::History::GateKey& gate_key,
                      u64 palette, bool is_indexed, VAddr index_address, u32 index_count,
                      u32 index_size, s32 base_vertex, bool prim_restart, u32 num_instances,
                      u32 first_instance, const void* index_cpu_ptr, u32& out_slot) noexcept;
    void NoteSlotSubmittedOnStageB(u32 slot) noexcept;

    /// Small skeletons: whether the bone palette changed (Motion::History::Moving).
    bool Moving(const Motion::History::GateKey& key, u64 palette) {
        std::scoped_lock lk{mt_mutex};
        return history.Moving(key, palette);
    }
    /// Index range and topology hash of an indexed draw, reused across frames.
    template <class Scan>
    Motion::IndexRangeCache::Result IndexRange(const Motion::IndexRangeCache::Key& key,
                                               Scan&& scan) {
        std::scoped_lock lk{mt_mutex};
        return index_ranges.Get(key, frame, scan);
    }

    /// Rendering of a motion pipeline: the motion attachment (render-target size).
    void Attach(RenderState& state, u32 width, u32 height);
    /// Restores `target.written = false` if `Attach()` armed the frame's first clear for a pass
    /// whose `BeginRendering` was subsequently skipped (so the next pass still clears slot 7).
    void RollbackUnrenderedClear(u32 width, u32 height) noexcept;

    /// Synchronize active/dormant state at frame boundary: lazily allocates ~65/129 MiB buffers
    /// on first activation and reclaims VRAM via `scheduler.DeferOperation` after >= 60 idle frames.
    /// Returns true if the active state transitioned (`OFF -> ON` or `ON -> OFF`).
    /// Must be called unconditionally once per frame (even when `CameraMotion::Enabled()` is false).
    bool SyncRuntimeState(bool temporal_consumer_available, bool debug_overlay);
    /// Start of a frame (display pass). Calls `SyncRuntimeState` then prepares the active ring.
    /// Returns true if the active state transitioned.
    bool OnFrameStart(bool temporal_consumer_available = true, bool debug_overlay = false);
    void InvalidateHistory() {
        std::scoped_lock lk{mt_mutex};
        history.NextFrame();
        history.NextFrame();
    }

    /// The motion image for the compose pass (layout General after this call) and whether it
    /// holds this frame's vectors at `width` x `height`.
    vk::ImageView PrepareRead(u32 width, u32 height, bool& valid);
    /// The image of the last PrepareRead (layout General), or null.
    [[nodiscard]] vk::ImageView View() const noexcept {
        return read_target && read_target->view ? *read_target->view : vk::ImageView{};
    }
    [[nodiscard]] vk::Image Image(u32 width, u32 height) const noexcept {
        const Target* target = Find(width, height);
        return target && target->written ? vk::Image(target->image) : vk::Image{};
    }

private:
    /// bbport: a motion image per render-target size. Scenes with G-buffer passes at two sizes
    /// (a reduced proxy and the full target) shared one image: every switch recreated it after
    /// a full GPU wait (Scheduler::Finish), twice a frame — ~70% of the draw recording thread's
    /// time and an idle GPU — and threw this frame's vectors away.
    struct Target {
        VideoCore::HostImage image;
        vk::UniqueImageView view;
        u32 width = 0, height = 0;
        bool written = false; ///< this frame's vectors are in the image
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        u64 used_frame = 0;
    };
    static constexpr u32 MaxTargets = 4;

    [[nodiscard]] const Target* Find(u32 width, u32 height) const noexcept {
        for (const auto& target : targets) {
            if (target.image && target.width == width && target.height == height) {
                return &target;
            }
        }
        return nullptr;
    }
    /// The image of this size, created when missing (replacing the one used longest ago; it is
    /// destroyed once the GPU is done with it, without waiting).
    Target& GetTarget(u32 width, u32 height);
    void AdvanceCpuHistoryToFlipLocked(u32 flip_epoch);
    bool AllocateBuffers();
    void TryReclaimDormantResources();

    const Instance& instance;
    Scheduler& scheduler;
    bool supported = false;
    std::atomic<bool> active{false};
    static inline std::atomic<bool> s_runtime_active{false};
    static inline std::atomic<bool> s_supported{false};

    // Parameter ring (host visible): FrameSlots frames of ParamsPerFrame entries (two u32x4),
    // element 0 all zero (motion off).
    static constexpr u32 FrameSlots = 4;
    static constexpr u32 ParamsPerFrame = 8192;
    // Positions (device local): two halves (current/previous frame) of vec4; element 0 is reserved.
    // 2M verts/frame (~64 MiB) covers >65x typical moving skinned vertices; compact 1M (~32 MiB)
    // on <= 6.5 GiB GPUs saves VRAM without exhausting history (P1-10).
    static constexpr u32 DefaultPositionsPerFrame = 2u << 20;
    static constexpr u32 CompactPositionsPerFrame = 1u << 20;
    static constexpr u32 IdleReclaimFrames = 60;
    u32 positions_per_frame = DefaultPositionsPerFrame;
    mutable std::mutex mt_mutex;
    Motion::History history;
    Motion::IndexRangeCache index_ranges;
    std::array<u64, FrameSlots> params_ticks{};
    std::array<u32, FrameSlots> slot_params_used{};
    u32 cpu_flip_epoch{~0u};
    u32 idle_frames = 0;
    u32 last_idle_flip_epoch{~0u};
    // Permanent 16-byte Set 1 UBO ({params_bda, positions_bda}) created in constructor.
    vk::Buffer addr_buffer{};
    VmaAllocation addr_allocation{};
    u64* addr_mapped = nullptr;
    vk::UniqueDescriptorPool addr_pool{};
    vk::DescriptorSet addr_set{};
    // Lazily allocated heavy buffers (~1 MiB params + ~64/128 MiB positions).
    vk::Buffer params_buffer{};
    VmaAllocation params_allocation{};
    u32* params_mapped = nullptr;
    vk::Buffer positions_buffer{};
    VmaAllocation positions_allocation{};
    bool alloc_failed_logged = false;

    u64 frame = 0;
    std::array<Target, MaxTargets> targets;
    const Target* read_target = nullptr; ///< of the last PrepareRead
};

} // namespace Vulkan
