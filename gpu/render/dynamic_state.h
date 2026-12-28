// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the pipeline state set by commands rather than baked into pipelines
// (viewports, depth and stencil tests, rasterizer switches, blend constants...). Setters mark
// what changed; CommitWith hands each change to the recorder as a small command holding only
// its own values. A test's parameters wait while the test is off (they are committed when it is
// turned on).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

#include <boost/container/static_vector.hpp>

#include "common/types.h"
#include "gcn/regs_raster.h"
#include "gcn/regs_targets.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

/// Bloodborne's 86 `.gparam.dcx` map files all export `Slope Scaled Depth Bias = 0.005`
/// (copy-pasted from `Depth Smooth Compare`, overriding the engine's C++ default of `3.0f` in
/// `sub_eabaa0`), with `Depth Offset = 0.0` in Central Yharnam (`m24_00_0000`) and
/// `depthBiasInt = 0`. At 4096x4096+ CSM resolution, Bloodborne's 4-tap PCF + 2x2 bilinear shadow
/// lookup spans ~2.0 shadow texels, causing grazing mesh triangles to self-shadow and flicker
/// whenever temporal upscaling (FSR4/DLSS) is off (and worsening at 6144/8192 where texels shrink).
/// Applying a conservative clamped slope/constant depth-bias floor strictly on CSM shadow atlas
/// depth-only passes eliminates per-triangle shadow acne without peter-panning.
/// Overrides: `BB_CSM_SLOPE_BIAS=<float>` (`0` restores raw gparam 0.005),
/// `BB_CSM_CONST_BIAS=<float>`, `BB_CSM_BIAS_CLAMP=<float>`.
struct CsmDepthBiasConfig {
    float min_slope;
    float min_const;
    float max_clamp;
    bool raw_gcn_pcf;
};

inline const CsmDepthBiasConfig& GetCsmDepthBiasConfig() noexcept {
    static const CsmDepthBiasConfig cfg = [] {
        auto parse_f = [](const char* name, float def) noexcept -> float {
            if (const char* env = std::getenv(name); env && *env) {
                char* end = nullptr;
                const float v = std::strtof(env, &end);
                if (end != env && std::isfinite(v) && v >= 0.0f) {
                    return v;
                }
            }
            return def;
        };
        const bool raw_gcn = [] {
            const char* e = std::getenv("BB_NATIVE_SHADERS");
            return e && e[0] == '0';
        }();
        return CsmDepthBiasConfig{
            .min_slope = parse_f("BB_CSM_SLOPE_BIAS", 4.0f),
            .min_const = parse_f("BB_CSM_CONST_BIAS", 100.0f),
            .max_clamp = parse_f("BB_CSM_BIAS_CLAMP", 0.01f),
            .raw_gcn_pcf = raw_gcn,
        };
    }();
    return cfg;
}

inline void ApplyCsmDepthBias(bool is_csm_shadow_pass, float target_scale_x,
                              bool depth_write_eligible, bool& depth_bias_enable,
                              float& constant_bias, float& bias_clamp,
                              float& slope_bias) noexcept {
    if (!is_csm_shadow_pass || !depth_write_eligible) [[likely]] {
        return;
    }
    const auto& cfg = GetCsmDepthBiasConfig();
    if (cfg.min_slope <= 0.0f && cfg.min_const <= 0.0f) [[unlikely]] {
        return;
    }
    // Scale slope floor by CSM atlas resolution:
    // - Low (0.25x, 1024): 4x wider texels already produce 4x larger m; keep bias tight (2.0).
    // - Default (1.0x, 4096): 4.0 covers KernelScale(1.5) + BlurRadius(2.0) + 0.5-texel bilinear
    //   footprint, while const=100 ULPs (~0.6 mm in 100 m Cascade 0 Volume Depth) prevents flat
    //   reprojection acne with zero visible peter-panning.
    // - High/Ultra (1.5x/2.0x) with raw GCN ps_f55643de: UV PCF radius is unscaled, so texel span
    //   grows with target_scale_x; scale slope floor proportionally.
    // - High/Ultra with native GLSL ps_f55643de: pcf_res_scale keeps PCF at constant texel span,
    //   so 4.0 covers the full footprint while remaining 1.5-2x tighter in world space.
    float eff_slope = cfg.min_slope;
    if (target_scale_x < 0.5f) {
        eff_slope *= 0.5f;
    } else if (cfg.raw_gcn_pcf && target_scale_x > 1.0f) {
        eff_slope *= target_scale_x;
    }
    if (!depth_bias_enable) {
        depth_bias_enable = true;
        constant_bias = cfg.min_const;
        bias_clamp = cfg.max_clamp;
        slope_bias = eff_slope;
        return;
    }
    if (slope_bias >= 0.0f && slope_bias < eff_slope) {
        slope_bias = eff_slope;
        if (constant_bias >= 0.0f && constant_bias < cfg.min_const) {
            constant_bias = cfg.min_const;
        }
        if (bias_clamp == 0.0f && cfg.max_clamp > 0.0f) {
            bias_clamp = cfg.max_clamp;
        }
    }
}

using Viewports = boost::container::static_vector<vk::Viewport, Gcn::NUM_VIEWPORTS>;
using Scissors = boost::container::static_vector<vk::Rect2D, Gcn::NUM_VIEWPORTS>;
using ColorWriteMasks = std::array<vk::ColorComponentFlags, Gcn::NUM_COLOR_BUFFERS>;

/// BB_DYNSTATE_CHECK=1 (diagnostics): the scissor each command buffer really has, set by whom;
/// every draw compares it with what the state cache believed when the draw was decoded.
namespace DynCheck {
bool Enabled();
void Begin(vk::CommandBuffer cmd);
void Set(vk::CommandBuffer cmd, const Scissors& scissors, const char* who);
void SetViewports(vk::CommandBuffer cmd, const Viewports& viewports, const char* who);
void Draw(vk::CommandBuffer cmd, const Viewports& viewports, const Scissors& scissors, u64 vs, u64 ps);
} // namespace DynCheck

struct StencilOps {
    vk::StencilOp fail_op{};
    vk::StencilOp pass_op{};
    vk::StencilOp depth_fail_op{};
    vk::CompareOp compare_op{};

    bool operator==(const StencilOps&) const = default;
};

class DynamicState {
public:
    /// Marks everything changed (a new command buffer, or commands that set state themselves).
    void Invalidate() {
        dirty = AllBits;
    }

    /// The viewports and scissors only: set again at the start of every render pass.
    void InvalidateViewports() {
        dirty |= ViewportsBit | ScissorsBit;
    }

    [[nodiscard]] bool ViewportsDirty() const noexcept {
        return (dirty & (ViewportsBit | ScissorsBit)) != 0u;
    }

    /// Whether CommitWith would emit anything.
    [[nodiscard]] bool AnyDirty() const noexcept {
        return (dirty & ~Deferred()) != 0;
    }

    /// Passes each change to `emit` as a closure `void(vk::CommandBuffer)` and clears what it
    /// emitted. Unsupported states are dropped; a disabled test's parameters stay pending.
    template <typename Emit>
    void CommitWith(bool depth_bounds_supported, bool color_write_mask_supported,
                    bool feedback_loop_supported, bool depth_clamp_enable_supported,
                    Emit&& emit) {
        using Face = vk::StencilFaceFlagBits;
        const u32 pending = dirty & ~Deferred();
        if (pending == 0) {
            return;
        }
        const auto changed = [&](Bit bit) { return (pending & bit) != 0; };
        const bool vp_dirty = changed(ViewportsBit);
        const bool sc_dirty = changed(ScissorsBit);
        if (vp_dirty && sc_dirty && viewports.size() == 1 && scissors.size() == 1) [[likely]] {
            emit([vp = viewports[0], sc = scissors[0]](vk::CommandBuffer c) {
                c.setViewportWithCount(vp);
                c.setScissorWithCount(sc);
                if (DynCheck::Enabled()) [[unlikely]] {
                    DynCheck::SetViewports(c, Viewports{vp}, "cache");
                    DynCheck::Set(c, Scissors{sc}, "cache");
                }
            });
        } else {
            if (vp_dirty) {
                if (viewports.size() == 1) [[likely]] {
                    emit([vp = viewports[0]](vk::CommandBuffer c) {
                        c.setViewportWithCount(vp);
                        if (DynCheck::Enabled()) [[unlikely]] {
                            DynCheck::SetViewports(c, Viewports{vp}, "cache");
                        }
                    });
                } else {
                    emit([v = viewports](vk::CommandBuffer c) {
                        c.setViewportWithCount(v);
                        if (DynCheck::Enabled()) [[unlikely]] {
                            DynCheck::SetViewports(c, v, "cache");
                        }
                    });
                }
            }
            if (sc_dirty) {
                if (scissors.size() == 1) [[likely]] {
                    emit([sc = scissors[0]](vk::CommandBuffer c) {
                        c.setScissorWithCount(sc);
                        if (DynCheck::Enabled()) [[unlikely]] {
                            DynCheck::Set(c, Scissors{sc}, "cache");
                        }
                    });
                } else {
                    emit([v = scissors](vk::CommandBuffer c) {
                        c.setScissorWithCount(v);
                        if (DynCheck::Enabled()) [[unlikely]] {
                            DynCheck::Set(c, v, "cache");
                        }
                    });
                }
            }
        }
        if (changed(DepthTestBit)) {
            emit([v = depth_test](vk::CommandBuffer c) { c.setDepthTestEnable(v); });
        }
        if (changed(DepthWriteBit)) {
            // Set even with the test off: a command buffer must have it.
            emit([v = depth_write](vk::CommandBuffer c) { c.setDepthWriteEnable(v); });
        }
        if (changed(DepthCompareBit)) {
            emit([v = depth_compare](vk::CommandBuffer c) { c.setDepthCompareOp(v); });
        }
        if (changed(DepthBoundsTestBit) && depth_bounds_supported) {
            emit([v = depth_bounds_test](vk::CommandBuffer c) { c.setDepthBoundsTestEnable(v); });
        }
        if (changed(DepthBoundsBit) && depth_bounds_supported) {
            emit([lo = depth_bounds[0], hi = depth_bounds[1]](vk::CommandBuffer c) {
                c.setDepthBounds(lo, hi);
            });
        }
        if (changed(DepthBiasEnableBit)) {
            emit([v = depth_bias_enable](vk::CommandBuffer c) { c.setDepthBiasEnable(v); });
        }
        if (changed(DepthBiasBit)) {
            emit([b = depth_bias](vk::CommandBuffer c) { c.setDepthBias(b[0], b[1], b[2]); });
        }
        if (changed(StencilTestBit)) {
            emit([v = stencil_test](vk::CommandBuffer c) { c.setStencilTestEnable(v); });
        }
        // Per face, both faces in one command when both changed to the same value.
        const auto per_face = [&](Bit front_bit, Bit back_bit, const auto& front,
                                  const auto& back, auto set) {
            const bool f = changed(front_bit);
            const bool b = changed(back_bit);
            if (f && b && front == back) {
                emit([v = front, set](vk::CommandBuffer c) { set(c, Face::eFrontAndBack, v); });
                return;
            }
            if (f) {
                emit([v = front, set](vk::CommandBuffer c) { set(c, Face::eFront, v); });
            }
            if (b) {
                emit([v = back, set](vk::CommandBuffer c) { set(c, Face::eBack, v); });
            }
        };
        per_face(StencilFrontOpsBit, StencilBackOpsBit, stencil_ops[0], stencil_ops[1],
                 [](vk::CommandBuffer c, Face face, const StencilOps& o) {
                     c.setStencilOp(face, o.fail_op, o.pass_op, o.depth_fail_op, o.compare_op);
                 });
        per_face(StencilFrontRefBit, StencilBackRefBit, stencil_reference[0],
                 stencil_reference[1],
                 [](vk::CommandBuffer c, Face face, u32 v) { c.setStencilReference(face, v); });
        per_face(StencilFrontWriteBit, StencilBackWriteBit, stencil_write_mask[0],
                 stencil_write_mask[1],
                 [](vk::CommandBuffer c, Face face, u32 v) { c.setStencilWriteMask(face, v); });
        per_face(StencilFrontCompareBit, StencilBackCompareBit, stencil_compare_mask[0],
                 stencil_compare_mask[1],
                 [](vk::CommandBuffer c, Face face, u32 v) { c.setStencilCompareMask(face, v); });
        if (changed(PrimitiveRestartBit)) {
            emit([v = primitive_restart](vk::CommandBuffer c) { c.setPrimitiveRestartEnable(v); });
        }
        if (changed(RasterizerDiscardBit)) {
            emit([v = rasterizer_discard](vk::CommandBuffer c) {
                c.setRasterizerDiscardEnable(v);
            });
        }
        if (changed(CullModeBit)) {
            emit([v = cull_mode](vk::CommandBuffer c) { c.setCullMode(v); });
        }
        if (changed(FrontFaceBit)) {
            emit([v = front_face](vk::CommandBuffer c) { c.setFrontFace(v); });
        }
        if (changed(BlendConstantsBit)) {
            emit([v = blend_constants](vk::CommandBuffer c) { c.setBlendConstants(v.data()); });
        }
        if (changed(ColorWriteMasksBit) && color_write_mask_supported) {
            emit([v = color_write_masks](vk::CommandBuffer c) { c.setColorWriteMaskEXT(0, v); });
        }
        if (changed(LineWidthBit)) {
            emit([v = line_width](vk::CommandBuffer c) { c.setLineWidth(v); });
        }
        if (changed(FeedbackLoopBit) && feedback_loop_supported) {
            emit([v = feedback_loop](vk::CommandBuffer c) {
                c.setAttachmentFeedbackLoopEnableEXT(v ? vk::ImageAspectFlagBits::eColor
                                                       : vk::ImageAspectFlagBits::eNone);
            });
        }
        if (changed(DepthClampEnableBit) && depth_clamp_enable_supported) {
            emit([v = depth_clamp_enable](vk::CommandBuffer c) { c.setDepthClampEnableEXT(v); });
        }
        dirty &= ~pending;
    }

    void SetViewports(const Viewports& v) {
        if (!std::ranges::equal(viewports, v)) {
            viewports = v;
            dirty |= ViewportsBit;
        }
    }
    void SetScissors(const Scissors& v) {
        if (!std::ranges::equal(scissors, v)) {
            scissors = v;
            dirty |= ScissorsBit;
        }
    }
    void SetDepthTestEnabled(bool v) {
        Update(depth_test, v, DepthTestBit);
    }
    void SetDepthWriteEnabled(bool v) {
        Update(depth_write, v, DepthWriteBit);
    }
    void SetDepthCompareOp(vk::CompareOp v) {
        Update(depth_compare, v, DepthCompareBit);
    }
    void SetDepthBoundsTestEnabled(bool v) {
        Update(depth_bounds_test, v, DepthBoundsTestBit);
    }
    void SetDepthBounds(float min, float max) {
        Update(depth_bounds, std::array{min, max}, DepthBoundsBit);
    }
    void SetDepthBiasEnabled(bool v) {
        Update(depth_bias_enable, v, DepthBiasEnableBit);
    }
    void SetDepthBias(float constant, float clamp, float slope) {
        Update(depth_bias, std::array{constant, clamp, slope}, DepthBiasBit);
    }
    void SetStencilTestEnabled(bool v) {
        Update(stencil_test, v, StencilTestBit);
    }
    void SetStencilOps(const StencilOps& front, const StencilOps& back) {
        Update(stencil_ops[0], front, StencilFrontOpsBit);
        Update(stencil_ops[1], back, StencilBackOpsBit);
    }
    void SetStencilReferences(u32 front, u32 back) {
        Update(stencil_reference[0], front, StencilFrontRefBit);
        Update(stencil_reference[1], back, StencilBackRefBit);
    }
    void SetStencilWriteMasks(u32 front, u32 back) {
        Update(stencil_write_mask[0], front, StencilFrontWriteBit);
        Update(stencil_write_mask[1], back, StencilBackWriteBit);
    }
    void SetStencilCompareMasks(u32 front, u32 back) {
        Update(stencil_compare_mask[0], front, StencilFrontCompareBit);
        Update(stencil_compare_mask[1], back, StencilBackCompareBit);
    }
    void SetPrimitiveRestartEnabled(bool v) {
        Update(primitive_restart, v, PrimitiveRestartBit);
    }
    void SetRasterizerDiscardEnabled(bool v) {
        Update(rasterizer_discard, v, RasterizerDiscardBit);
    }
    void SetCullMode(vk::CullModeFlags v) {
        Update(cull_mode, v, CullModeBit);
    }
    [[nodiscard]] vk::CullModeFlags CurrentCullMode() const noexcept {
        return cull_mode;
    }
    void SetFrontFace(vk::FrontFace v) {
        Update(front_face, v, FrontFaceBit);
    }
    void SetBlendConstants(const std::array<float, 4>& v) {
        Update(blend_constants, v, BlendConstantsBit);
    }
    void SetColorWriteMasks(const ColorWriteMasks& v) {
        Update(color_write_masks, v, ColorWriteMasksBit);
    }
    void SetLineWidth(float v) {
        Update(line_width, v, LineWidthBit);
    }
    void SetAttachmentFeedbackLoopEnabled(bool v) {
        Update(feedback_loop, v, FeedbackLoopBit);
    }
    void SetDepthClampEnable(bool v) {
        Update(depth_clamp_enable, v, DepthClampEnableBit);
    }

private:
    enum Bit : u32 {
        ViewportsBit = 1u << 0,
        ScissorsBit = 1u << 1,
        DepthTestBit = 1u << 2,
        DepthWriteBit = 1u << 3,
        DepthCompareBit = 1u << 4,
        DepthBoundsTestBit = 1u << 5,
        DepthBoundsBit = 1u << 6,
        DepthBiasEnableBit = 1u << 7,
        DepthBiasBit = 1u << 8,
        StencilTestBit = 1u << 9,
        StencilFrontOpsBit = 1u << 10,
        StencilBackOpsBit = 1u << 11,
        StencilFrontRefBit = 1u << 12,
        StencilBackRefBit = 1u << 13,
        StencilFrontWriteBit = 1u << 14,
        StencilBackWriteBit = 1u << 15,
        StencilFrontCompareBit = 1u << 16,
        StencilBackCompareBit = 1u << 17,
        PrimitiveRestartBit = 1u << 18,
        RasterizerDiscardBit = 1u << 19,
        CullModeBit = 1u << 20,
        FrontFaceBit = 1u << 21,
        BlendConstantsBit = 1u << 22,
        ColorWriteMasksBit = 1u << 23,
        LineWidthBit = 1u << 24,
        FeedbackLoopBit = 1u << 25,
        DepthClampEnableBit = 1u << 26,
    };
    static constexpr u32 AllBits = (1u << 27) - 1;
    static constexpr u32 StencilParameters = StencilFrontOpsBit | StencilBackOpsBit |
                                             StencilFrontRefBit | StencilBackRefBit |
                                             StencilFrontWriteBit | StencilBackWriteBit |
                                             StencilFrontCompareBit | StencilBackCompareBit;

    /// Parameters of tests that are off: kept pending until the test is on.
    u32 Deferred() const noexcept {
        return (depth_test ? 0u : static_cast<u32>(DepthCompareBit)) |
               (depth_bounds_test ? 0u : static_cast<u32>(DepthBoundsBit)) |
               (depth_bias_enable ? 0u : static_cast<u32>(DepthBiasBit)) |
               (stencil_test ? 0u : StencilParameters);
    }

    template <typename T>
    void Update(T& field, const T& value, Bit bit) {
        if (!(field == value)) {
            field = value;
            dirty |= bit;
        }
    }

public:
    const Scissors& CurrentScissors() const {
        return scissors;
    }
    const Viewports& CurrentViewports() const {
        return viewports;
    }
    bool CurrentDepthTest() const noexcept { return depth_test; }
    bool CurrentDepthWrite() const noexcept { return depth_write; }
    vk::CompareOp CurrentDepthCompare() const noexcept { return depth_compare; }
    bool CurrentStencilTest() const noexcept { return stencil_test; }
    u32 CurrentStencilRefFront() const noexcept { return stencil_reference[0]; }
    u32 CurrentStencilWriteMaskFront() const noexcept { return stencil_write_mask[0]; }
    u32 CurrentStencilCompareMaskFront() const noexcept { return stencil_compare_mask[0]; }

private:
    u32 dirty = 0;
    Viewports viewports{};
    Scissors scissors{};
    bool depth_test = false;
    bool depth_write = false;
    vk::CompareOp depth_compare{};
    bool depth_bounds_test = false;
    std::array<float, 2> depth_bounds{};
    bool depth_bias_enable = false;
    std::array<float, 3> depth_bias{}; ///< constant, clamp, slope
    bool stencil_test = false;
    std::array<StencilOps, 2> stencil_ops{}; ///< front, back
    std::array<u32, 2> stencil_reference{};
    std::array<u32, 2> stencil_write_mask{};
    std::array<u32, 2> stencil_compare_mask{};
    bool primitive_restart = false;
    bool rasterizer_discard = false;
    vk::CullModeFlags cull_mode{};
    vk::FrontFace front_face{};
    std::array<float, 4> blend_constants{};
    ColorWriteMasks color_write_masks{};
    float line_width = 0.0f;
    bool feedback_loop = false;
    bool depth_clamp_enable = false;
};

} // namespace Vulkan
