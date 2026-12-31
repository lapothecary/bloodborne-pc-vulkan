// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Vulkan pipelines for translated shaders. A pipeline holds its stages' Info
// (resources in binding order), a descriptor set layout (push descriptors when they fit) and a
// pipeline layout with the PushData block. Graphics pipelines are keyed by the stages and the
// fixed-function state that cannot be dynamic; compute pipelines by their shader permutation.
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "gcn/regs_raster.h"
#include "gcn/regs_targets.h"
#include "shader/frontend/fetch_shader.h"
#include "shader/profile.h"
#include "shader/runtime_info.h"
#include "vulkan/vk_common.h"

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Serialization {
struct Archive;
}

namespace Vulkan {

class Instance;
class Scheduler;
class DescriptorHeap;

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

static constexpr u32 MaxShaderStages = static_cast<u32>(Shader::SwStage::NumLogicalStages);
static constexpr u32 MaxVertexBufferCount = 32;

template <typename T>
using VertexInputs = boost::container::static_vector<T, MaxVertexBufferCount>;

class Pipeline {
public:
    Pipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             const Shader::Profile& profile, bool is_compute);
    virtual ~Pipeline();

    vk::Pipeline Handle() const noexcept {
        return *pipeline;
    }

    vk::PipelineLayout GetLayout() const noexcept {
        return pipeline_layout;
    }

    vk::DescriptorSetLayout GetDescriptorSetLayout() const noexcept {
        return desc_layout;
    }

    bool UsesPushDescriptors() const noexcept {
        return uses_push_descriptors;
    }

    vk::DescriptorUpdateTemplate GetDescriptorUpdateTemplate() const noexcept {
        return desc_update_template;
    }

    u32 GetDescriptorTemplateSlots() const noexcept {
        return desc_template_slots;
    }

    /// The stages present (the compute slot, or the graphics ones), null where absent.
    auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        if (is_compute) {
            return std::span{stages.cend() - 1, stages.cend()};
        }
        return std::span{stages.cbegin(), stages.cend() - 1};
    }

    const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    virtual void SetStageInfo(u32 sw_stage, const Shader::Info* info) noexcept {
        if (sw_stage < stages.size()) {
            stages[sw_stage] = info;
        }
    }

    bool IsCompute() const {
        return is_compute;
    }

    [[nodiscard]] bool HasMotionSet1() const noexcept {
        return has_motion_set1;
    }

    [[nodiscard]] u16 GetNativePsoId() const noexcept {
        return native_pso_id;
    }

    void SetNativePsoId(u16 id) const noexcept {
        native_pso_id = id;
    }

    [[nodiscard]] u16 StagePureCubeSamplerMask(Shader::SwStage sw_stage) const noexcept {
        const u32 idx = static_cast<u32>(sw_stage);
        return idx < stage_pure_cube_sampler_masks.size() ? stage_pure_cube_sampler_masks[idx] : 0u;
    }

    [[nodiscard]] bool IsPureCubeSampler(Shader::SwStage sw_stage, u32 sampler_idx) const noexcept {
        return sampler_idx < 16u &&
               ((StagePureCubeSamplerMask(sw_stage) >> sampler_idx) & 1u) != 0u;
    }

    void SetComputePureCubeSamplerMask(u16 mask) noexcept {
        stage_pure_cube_sampler_masks[static_cast<u32>(Shader::SwStage::Compute)] = mask;
    }

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    /// Records the push data and the descriptors. `image_infos` and `buffer_infos`: the arrays
    /// the writes point into, if known (their descriptors are then copied for the recording
    /// thread in one piece each).
    void BindResources(std::span<vk::WriteDescriptorSet> set_writes,
                       const Shader::PushData& push_data,
                       std::span<const vk::DescriptorImageInfo> image_infos = {},
                       std::span<const vk::DescriptorBufferInfo> buffer_infos = {},
                       bool bulk_known = false) const;

protected:
    /// The descriptor set layout of the stages' resources (buffers, images, samplers per stage,
    /// in the bindings the backend assigned) and the pipeline layout.
    void CreateLayouts(vk::ShaderStageFlags push_stages, const char* kind,
                       const std::string& debug_name, bool allow_failure = false);

    /// The stages' shader names, for debug object names.
    [[nodiscard]] std::string GetDebugString() const;

    struct SharedLayout {
        vk::UniqueDescriptorSetLayout desc_layout;
        vk::UniquePipelineLayout pipeline_layout;
        std::mutex templates_mutex;
        std::vector<std::pair<u32, vk::UniqueDescriptorUpdateTemplate>> push_templates;
    };

    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    vk::UniquePipeline pipeline;
    std::shared_ptr<SharedLayout> shared_layout;
    vk::PipelineLayout pipeline_layout{};
    vk::DescriptorSetLayout desc_layout{};
    vk::DescriptorUpdateTemplate desc_update_template{};
    u32 desc_template_slots{0};
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    std::array<u16, Shader::MaxStageTypes> stage_pure_cube_sampler_masks{};
    bool uses_push_descriptors{};
    bool has_motion_set1{};
    bool is_compute;
    mutable u16 native_pso_id{0};
};

struct ComputePipelineKey {
    size_t value;

    friend bool operator==(const ComputePipelineKey&, const ComputePipelineKey&) = default;

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

class ComputePipeline : public Pipeline {
public:
    /// (Nothing beyond the key and shader is needed to recreate it.)
    struct SerializationSupport {
        u32 dummy{};

        void Serialize(Serialization::Archive& ar) const;
        bool Deserialize(Serialization::Archive& ar);
    };

    /// `preloading`: recreated from the pipeline cache (a driver rejection is corrupt data).
    /// `allow_failure`: speculative pre-bake path (throws CorruptData instead of asserting).
    ComputePipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                    const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
                    ComputePipelineKey compute_key, const Shader::Info& info,
                    vk::ShaderModule module, SerializationSupport& sdata, bool preloading,
                    bool allow_failure = false);
    ~ComputePipeline() override;

private:
    ComputePipelineKey compute_key;
};

/// The fixed-function state baked into a graphics pipeline (compared bytewise).
struct GraphicsPipelineKey {
    std::array<size_t, MaxShaderStages> stage_hashes;
    std::array<vk::Format, MaxVertexBufferCount> vertex_buffer_formats;
    u32 patch_control_points;
    u32 num_color_attachments;
    std::array<Shader::PsColorBuffer, Gcn::NUM_COLOR_BUFFERS> color_buffers;
    std::array<Gcn::BlendControl, Gcn::NUM_COLOR_BUFFERS> blend_controls;
    std::array<vk::ColorComponentFlags, Gcn::NUM_COLOR_BUFFERS> write_masks;
    Gcn::ColorBufferMask cb_shader_mask;
    Gcn::ColorControl::LogicOp logic_op;
    u8 num_samples;
    u8 depth_samples;
    std::array<u8, Gcn::NUM_COLOR_BUFFERS> color_samples;
    u32 mrt_mask;
    u32 motion_vectors = 0;
    struct {
        Gcn::DepthBuffer::ZFormat z_format : 2;
        Gcn::DepthBuffer::StencilFormat stencil_format : 1;
        u32 depth_clamp_enable : 1;
    };
    struct {
        Gcn::PrimitiveType prim_type : 5;
        Gcn::PolygonMode polygon_mode : 2;
        Gcn::ClipSpace clip_space : 1;
        Gcn::ProvokingVtxLast provoking_vtx_last : 1;
        u32 depth_clip_enable : 1;
    };

    GraphicsPipelineKey() {
        std::memset(this, 0, sizeof(*this));
    }

    bool operator==(const GraphicsPipelineKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

class GraphicsPipeline : public Pipeline {
public:
    /// What recreating the pipeline from the cache needs besides the key and modules: the
    /// vertex input (without dynamic vertex input), multisampling, and the generated auxiliary
    /// shaders (rect/quad tessellation, clip distance discard).
    struct SerializationSupport {
        VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
        VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
        vk::PipelineMultisampleStateCreateInfo multisampling{};
        std::vector<u32> tcs{};
        std::vector<u32> tes{};
        std::vector<u32> fragment{};

        void Serialize(Serialization::Archive& ar) const;
        bool Deserialize(Serialization::Archive& ar);
    };

    GraphicsPipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                     const Shader::Profile& profile, const GraphicsPipelineKey& key,
                     vk::PipelineCache pipeline_cache,
                     std::span<const Shader::Info*, MaxShaderStages> stages,
                     std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
                     std::optional<const Shader::Gcn::FetchShaderData> fetch_shader,
                     std::span<const vk::ShaderModule> modules, SerializationSupport& sdata,
                     bool preloading, bool allow_failure = false);
    ~GraphicsPipeline() override;

    const std::optional<const Shader::Gcn::FetchShaderData>& GetFetchShader() const noexcept {
        return fetch_shader;
    }

    const GraphicsPipelineKey& GetGraphicsKey() const {
        return key;
    }

    /// Point 9 (P9.3): Immutable per-pipeline `bb_native_stream` eligibility & layout metadata
    /// precomputed once at `GraphicsPipeline` construction (replaces ~225k per-draw stage/buffer/
    /// image/offset checks per frame in both Unified 2-Pipeline and 3-Pipeline `PostDraw`).
    struct NativeStreamMeta {
        static constexpr u8 kEligible = 1u << 0;
        static constexpr u8 kRawSmpOk = 1u << 1;
        static constexpr u8 kSpecialPs = 1u << 2;
        static constexpr u8 kCullLight = 1u << 3;
        static constexpr u8 kCullVel = 1u << 4;
        static constexpr u8 kCullVfx = 1u << 5;
        static constexpr u32 kMaxNativeStageImages = 24u;
        u8 flags = 0u;
        u8 reject_reason = 0u; ///< Matches `NativeStageAReject` when !(flags & kEligible)
        u8 num_active_stages = 0u;
        u8 need_flat_mask = 0u; ///< bit i => active stage i requires non-empty `flattened_ud_buf`
        u8 vs_slot = 0xFFu;
        u8 ps_slot = 0xFFu;
        u16 total_desc = 0u;
        u64 vs_hash = 0u;
        u64 ps_hash = 0u;
        std::array<const Shader::Info*, Shader::Info::MaxUdSnapshots> active_stages{};
        std::array<u32, Shader::Info::MaxUdSnapshots> img_contig_mask{}; ///< bit j => img j offsets[0..7] contiguous
        std::array<u32, Shader::Info::MaxUdSnapshots> buf_contig_mask{}; ///< bit b => non-special buf b offsets[0..3] contiguous, post_op==None
        std::array<u16, Shader::Info::MaxUdSnapshots> smp_contig_mask{}; ///< bit s => smp s offsets[0..3] contiguous, post_op==None
        std::array<u16, Shader::Info::MaxUdSnapshots> smp_cube_clamp_mask{}; ///< bit s => per-permutation pure cubemap sampler
    };

    void SetStagePureCubeSamplerMasks(std::span<const u16, MaxShaderStages> masks) noexcept;

    [[nodiscard]] const NativeStreamMeta& GetNativeStreamMeta() const noexcept {
        return native_stream_meta;
    }

    /// True iff this pipeline's compiled Vertex `VkShaderModule` was replaced by its native
    /// Vulkan 1.3 GLSL shader (verified per-permutation, including after disk-cache reload).
    [[nodiscard]] bool IsVsNativeReplaced() const noexcept {
        return vs_native_replaced;
    }

    /// True iff this pipeline's compiled Fragment `VkShaderModule` was replaced by its native
    /// Vulkan 1.3 GLSL shader (verified per-permutation, including after disk-cache reload).
    [[nodiscard]] bool IsPsNativeReplaced() const noexcept {
        return ps_native_replaced;
    }

    /// Rebinds a single stage's Info pointer and refreshes `native_stream_meta` so cached
    /// `active_stages[]` pointers can never diverge from `Pipeline::stages[]`.
    void SetStageInfo(u32 sw_stage, const Shader::Info* info) noexcept override;

    /// Atomically rebinds all graphics stage Info pointers (e.g. from temporary worker clones to
    /// permanent `Program::info` in `program_cache`) and rebuilds `native_stream_meta` once.
    void RebindStageInfos(
        std::span<const Shader::Info* const, MaxShaderStages> new_stages) noexcept;

    void UpdateStageHash(u32 sw_stage, u64 new_hash) noexcept {
        if (sw_stage < key.stage_hashes.size()) {
            key.stage_hashes[sw_stage] = new_hash;
        }
    }

    /// The vertex input attributes and bindings of the fetch shader's attributes. `sharps`,
    /// when given, are their V#s as the GPU command thread read them (in the draw packet): the
    /// tables they come from may have been rewritten by a later constant engine dump by the
    /// time the recording thread gets here.
    template <typename Attribute, typename Binding>
    void GetVertexInputs(VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
                         VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
                         VertexInputs<Gcn::Buffer>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1, std::span<const Gcn::Buffer> sharps = {}) const;

private:
    void RebuildNativeStreamMeta() noexcept;

    GraphicsPipelineKey key;
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader{};
    NativeStreamMeta native_stream_meta{};
    bool vs_native_replaced = false;
    bool ps_native_replaced = false;
};

struct ClipDistanceShaderKey {
    std::array<std::tuple<u8, u8>, 8> clip_locations;

    bool operator==(const ClipDistanceShaderKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }
};

} // namespace Vulkan

template <>
struct std::hash<Vulkan::ComputePipelineKey> {
    std::size_t operator()(const Vulkan::ComputePipelineKey& key) const noexcept {
        return std::hash<size_t>{}(key.value);
    }
};

template <>
struct std::hash<Vulkan::GraphicsPipelineKey> {
    std::size_t operator()(const Vulkan::GraphicsPipelineKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};

template <>
struct std::hash<Vulkan::ClipDistanceShaderKey> {
    std::size_t operator()(const Vulkan::ClipDistanceShaderKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};
