// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/assert.h"
#include "common/serdes.h"
#include "render/gcn_to_vk.h"
#include "render/gfx_push_state_tracker.h"
#include "render/pipeline.h"
#include "render/native_stream_consumer.h"
#include "render/vk_light_tile_batch.h"
#include "render/scheduler.h"
#include "shader/backend/spirv/emit_spirv_discard_frag.h"
#include "shader/backend/spirv/emit_spirv_quad_rect.h"
#include "shader/backend/spirv/native_shaders.h"
#include "shader/info.h"
#include "shader/resource.h"
#include "render/pipeline_cache.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

namespace Vulkan {

namespace {

using Shader::Backend::SPIRV::AuxShaderType;

/// Vulkan stage bits by software stage.
constexpr std::array SwStageBits = {
    vk::ShaderStageFlagBits::eFragment,
    vk::ShaderStageFlagBits::eTessellationControl,
    vk::ShaderStageFlagBits::eTessellationEvaluation,
    vk::ShaderStageFlagBits::eVertex,
    vk::ShaderStageFlagBits::eGeometry,
    vk::ShaderStageFlagBits::eCompute,
};

/// Wave64 where required (GCN's 64-bit lane masks / compute lockstep LDS), and Wave32 for
/// AMD RDNA fragment shaders that do not rely on 64-lane subgroup masks.
const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo Wave64{
    .requiredSubgroupSize = 64,
};
const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo Wave32{
    .requiredSubgroupSize = 32,
};

/// A cached pipeline the driver rejects is a damaged cache entry: the cache is rebuilt
/// (PipelineCache::WarmUp) instead of stopping the game at every start.
template <typename Result>
vk::UniquePipeline CheckPipeline(Result result, bool preloading, const char* kind) {
    if (preloading && result.result != vk::Result::eSuccess) {
        throw Serialization::CorruptData{fmt::format("cached {} pipeline rejected by the driver: {}",
                                                     kind, vk::to_string(result.result))};
    }
    ASSERT_MSG(result.result == vk::Result::eSuccess, "Failed to create {} pipeline: {}", kind,
               vk::to_string(result.result));
    return std::move(result.value);
}

struct SharedLayoutKey {
    VkDevice device{};
    vk::ShaderStageFlags push_stages{};
    bool uses_push_descriptors{};
    bool has_motion_set1{};
    bool is_compute{};
    std::vector<vk::DescriptorSetLayoutBinding> bindings;

    bool operator==(const SharedLayoutKey& o) const noexcept {
        if (device != o.device || push_stages != o.push_stages ||
            uses_push_descriptors != o.uses_push_descriptors ||
            has_motion_set1 != o.has_motion_set1 || is_compute != o.is_compute ||
            bindings.size() != o.bindings.size()) {
            return false;
        }
        for (size_t i = 0; i < bindings.size(); ++i) {
            const auto& a = bindings[i];
            const auto& b = o.bindings[i];
            if (a.binding != b.binding || a.descriptorType != b.descriptorType ||
                a.descriptorCount != b.descriptorCount || a.stageFlags != b.stageFlags) {
                return false;
            }
        }
        return true;
    }
};

} // namespace

// Pipeline

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, bool is_compute_)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;

void Pipeline::CreateLayouts(vk::ShaderStageFlags push_stages, const char* kind,
                             const std::string& debug_name, bool allow_failure) {
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    u32 binding{};
    for (const Shader::Info* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto stage_bit = is_compute ? SwStageBits[u32(stage->sw_stage)] : AllGraphicsStageBits;
        const auto add = [&](vk::DescriptorType type, u32 count) {
            bindings.push_back({
                .binding = binding,
                .descriptorType = type,
                .descriptorCount = count,
                .stageFlags = stage_bit,
            });
            binding += count;
        };
        for (size_t i = 0; i < stage->buffers.size(); ++i) {
            add(vk::DescriptorType::eStorageBuffer, 1);
        }
        for (const auto& image : stage->images) {
            add(image.is_written ? vk::DescriptorType::eStorageImage
                                 : vk::DescriptorType::eSampledImage,
                image.NumBindings(*stage));
        }
        for (size_t i = 0; i < stage->samplers.size(); ++i) {
            add(vk::DescriptorType::eSampler, 1);
        }
    }
    const u32 real_bindings = static_cast<u32>(bindings.size());
    const u32 max_push = instance.MaxPushDescriptors();
    // Phase 3.1: Canonicalize trailing VS eStorageBuffer bindings up to 10 VS slots (strictly
    // below `max_push` so `uses_push_descriptors` never regresses) when Vertex is the final active
    // graphics stage and uses only SSBOs. This unifies VkPipelineLayout across static (2 buf),
    // instanced (3 buf), 4-bone skinned (6 buf), and 8-bone skinned (10 buf) world/shadow meshes
    // sharing the same PS signature, preserving push descriptors across PSO switches (Vulkan 1.3 §14.2.7).
    if (!is_compute && !stages[u32(Shader::SwStage::Geometry)]) {
        if (const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
            vs && vs->images.empty() && vs->samplers.empty() && !vs->buffers.empty()) {
            constexpr u32 kCanonicalVsBuffers = 10u;
            const u32 vs_bufs = static_cast<u32>(vs->buffers.size());
            if (vs_bufs < kCanonicalVsBuffers && binding + 1u < max_push) {
                const u32 room = (max_push - 1u) - binding;
                const u32 pad = std::min<u32>(kCanonicalVsBuffers - vs_bufs, room);
                for (u32 p = 0; p < pad; ++p) {
                    bindings.push_back({
                        .binding = binding++,
                        .descriptorType = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = 1u,
                        .stageFlags = AllGraphicsStageBits,
                    });
                }
            }
        }
    }
    static const bool force_desc_set_cache = [] {
        const char* env = std::getenv("BB_DESC_SET_CACHE");
        return env && env[0] == '2';
    }();
    uses_push_descriptors = !force_desc_set_cache && (binding < max_push);
    const auto device = instance.GetDevice();

    SharedLayoutKey key{
        .device = static_cast<VkDevice>(device),
        .push_stages = push_stages,
        .uses_push_descriptors = uses_push_descriptors,
        .has_motion_set1 = has_motion_set1,
        .is_compute = is_compute,
        .bindings = {bindings.begin(), bindings.end()},
    };
    const auto attach_push_template = [&]() {
        desc_update_template = vk::DescriptorUpdateTemplate{};
        desc_template_slots = 0u;
        static const bool template_enabled = [] {
            const char* env = std::getenv("BB_PUSH_DESC_TEMPLATE");
            return !(env && env[0] == '0');
        }();
        if (!template_enabled || !uses_push_descriptors || real_bindings == 0u ||
            real_bindings > kMaxTrackedBindings || !shared_layout ||
            VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdPushDescriptorSetWithTemplateKHR == nullptr) {
            return;
        }
        for (u32 i = 0; i < real_bindings; ++i) {
            const auto& b = bindings[i];
            if (b.binding != i || b.descriptorCount != 1u) {
                return;
            }
            switch (b.descriptorType) {
            case vk::DescriptorType::eStorageBuffer:
            case vk::DescriptorType::eUniformBuffer:
            case vk::DescriptorType::eSampledImage:
            case vk::DescriptorType::eStorageImage:
            case vk::DescriptorType::eSampler:
            case vk::DescriptorType::eCombinedImageSampler:
                break;
            default:
                return;
            }
        }
        std::scoped_lock tlk{shared_layout->templates_mutex};
        for (const auto& [cnt, tmpl] : shared_layout->push_templates) {
            if (cnt == real_bindings) {
                desc_update_template = *tmpl;
                desc_template_slots = real_bindings;
                return;
            }
        }
        std::array<vk::DescriptorUpdateTemplateEntry, kMaxTrackedBindings> entries{};
        for (u32 i = 0; i < real_bindings; ++i) {
            entries[i] = vk::DescriptorUpdateTemplateEntry{
                .dstBinding = i,
                .dstArrayElement = 0u,
                .descriptorCount = 1u,
                .descriptorType = bindings[i].descriptorType,
                .offset = i * sizeof(PushTemplateSlot),
                .stride = sizeof(PushTemplateSlot),
            };
        }
        auto [tr, tmpl] = device.createDescriptorUpdateTemplateUnique({
            .descriptorUpdateEntryCount = real_bindings,
            .pDescriptorUpdateEntries = entries.data(),
            .templateType = vk::DescriptorUpdateTemplateType::ePushDescriptorsKHR,
            .descriptorSetLayout = desc_layout,
            .pipelineBindPoint =
                is_compute ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics,
            .pipelineLayout = pipeline_layout,
            .set = 0u,
        });
        if (tr == vk::Result::eSuccess && tmpl) {
            desc_update_template = *tmpl;
            desc_template_slots = real_bindings;
            shared_layout->push_templates.emplace_back(real_bindings, std::move(tmpl));
        }
    };
    static std::mutex layout_cache_mutex;
    static std::vector<std::pair<SharedLayoutKey, std::weak_ptr<SharedLayout>>> layout_cache;
    {
        std::scoped_lock lk{layout_cache_mutex};
        for (auto& [k, wp] : layout_cache) {
            if (k == key) {
                if (auto sp = wp.lock()) {
                    shared_layout = std::move(sp);
                    desc_layout = *shared_layout->desc_layout;
                    pipeline_layout = *shared_layout->pipeline_layout;
                    attach_push_template();
                    return;
                }
            }
        }
    }

    auto [set_result, set_layout] = device.createDescriptorSetLayoutUnique({
        .flags = uses_push_descriptors ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                                       : vk::DescriptorSetLayoutCreateFlagBits{},
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    });
    if (allow_failure && set_result != vk::Result::eSuccess) {
        throw Serialization::CorruptData{
            fmt::format("{} descriptor set layout rejected by driver: {}", kind,
                        vk::to_string(set_result))};
    }
    ASSERT_MSG(set_result == vk::Result::eSuccess, "Failed to create {} descriptor set layout: {}",
               kind, vk::to_string(set_result));

    const vk::PushConstantRange push_constants{
        .stageFlags = push_stages,
        .offset = 0,
        .size = sizeof(Shader::PushData),
    };
    const std::array<vk::DescriptorSetLayout, 2> sets{*set_layout,
                                                      instance.GetMotionAddrSetLayout()};
    auto [layout_result, layout] = device.createPipelineLayoutUnique({
        .setLayoutCount = has_motion_set1 ? 2U : 1U,
        .pSetLayouts = sets.data(),
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &push_constants,
    });
    if (allow_failure && layout_result != vk::Result::eSuccess) {
        throw Serialization::CorruptData{fmt::format("{} pipeline layout rejected by driver: {}",
                                                     kind, vk::to_string(layout_result))};
    }
    ASSERT_MSG(layout_result == vk::Result::eSuccess, "Failed to create {} pipeline layout: {}",
               kind, vk::to_string(layout_result));
    SetObjectName(device, *layout, "{} PipelineLayout {}", kind, debug_name);

    auto created = std::make_shared<SharedLayout>();
    created->desc_layout = std::move(set_layout);
    created->pipeline_layout = std::move(layout);
    {
        std::scoped_lock lk{layout_cache_mutex};
        for (auto& [k, wp] : layout_cache) {
            if (k == key) {
                if (auto sp = wp.lock()) {
                    shared_layout = std::move(sp);
                    desc_layout = *shared_layout->desc_layout;
                    pipeline_layout = *shared_layout->pipeline_layout;
                    attach_push_template();
                    return;
                }
                wp = created;
                shared_layout = std::move(created);
                desc_layout = *shared_layout->desc_layout;
                pipeline_layout = *shared_layout->pipeline_layout;
                attach_push_template();
                return;
            }
        }
        layout_cache.emplace_back(std::move(key), created);
    }
    shared_layout = std::move(created);
    desc_layout = *shared_layout->desc_layout;
    pipeline_layout = *shared_layout->pipeline_layout;
    attach_push_template();
}

void Pipeline::BindResources(std::span<vk::WriteDescriptorSet> set_writes,
                             const Shader::PushData& push_data,
                             std::span<const vk::DescriptorImageInfo> image_infos,
                             std::span<const vk::DescriptorBufferInfo> buffer_infos,
                             bool bulk_known) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = pipeline_layout;
    static const bool fast_bind =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageBFastBind);
    static const bool n2_delta_desc =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN2_NativeTextures);
    // Partial vkCmdPushDescriptorSetKHR updates and cross-pass push-constant skipping cause
    // dropped/corrupted bindings on Intel Arc Windows drivers (101.9175) and AMD RADV (Mesa 26.3.2).
    // On NVIDIA (0x10de), emit per-slot delta push descriptors. On AMD/Intel, track exact state
    // within the same pass & layout and ONLY skip vkCmdPushDescriptorSetKHR when 100% of bindings
    // are unchanged (never emitting partial push updates!) and skip duplicate in-pass push constants.
    static const bool delta_push_safe = [this] {
        if (const char* env = std::getenv("BB_DELTA_PUSH_DESC")) {
            return env[0] != '0';
        }
        return instance.GetVendorID() == 0x10de;
    }();
    const auto within = [](const auto* p, u32 count, const auto& array) {
        return p >= array.data() && p + count <= array.data() + array.size();
    };

    const bool can_track_push = n2_delta_desc && fast_bind && !IsCompute() &&
                                uses_push_descriptors && scheduler.IsRendering() &&
                                scheduler.IsRecordingDeferred();
    if (can_track_push && !delta_push_safe) {
        static thread_local std::unique_ptr<GfxPushStateTracker> tls_full_tracker;
        if (!tls_full_tracker) [[unlikely]] {
            tls_full_tracker = std::make_unique<GfxPushStateTracker>();
        }
        auto& tracker = scheduler.ActivePushStateTracker(*tls_full_tracker);
        const bool same_pass_layout =
            (tracker.scheduler == &scheduler &&
             tracker.desc_epoch == scheduler.GraphicsDescriptorEpoch() &&
             tracker.push_epoch == scheduler.PushConstantsEpoch() &&
             tracker.layout == layout);
        tracker.OnDraw(&scheduler, scheduler.GraphicsDescriptorEpoch(),
                       scheduler.PushConstantsEpoch(), layout);
        const bool need_push_constants =
            !same_pass_layout || !tracker.has_push_data ||
            (std::memcmp(&tracker.push_data, &push_data, sizeof(push_data)) != 0);
        if (need_push_constants) {
            tracker.push_data = push_data;
            tracker.has_push_data = true;
        }
        if (set_writes.empty()) {
            if (need_push_constants) {
                scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                });
            }
            return;
        }
        // Seed #2: Flat 24 B/slot `vkCmdPushDescriptorSetWithTemplateKHR` path on AMD/Intel.
        // Eliminates futile 0.7%-hit per-slot struct tracking, VkWriteDescriptorSet copies, and
        // pointer fixups while retaining a single SIMD memcmp whole-set skip.
        const vk::DescriptorUpdateTemplate tmpl = desc_update_template;
        const u32 tmpl_n = desc_template_slots;
        if (tmpl && set_writes.size() == tmpl_n) [[likely]] {
            std::array<PushTemplateSlot, kMaxTrackedBindings> packed;
            bool pack_ok = true;
            for (u32 i = 0; i < tmpl_n; ++i) {
                const auto& w = set_writes[i];
                if (w.dstBinding != i || w.descriptorCount != 1u || w.dstArrayElement != 0u ||
                    w.pTexelBufferView != nullptr) [[unlikely]] {
                    pack_ok = false;
                    break;
                }
                if (w.pImageInfo) {
                    packed[i].img = *w.pImageInfo;
                } else if (w.pBufferInfo) {
                    packed[i].buf = *w.pBufferInfo;
                } else [[unlikely]] {
                    pack_ok = false;
                    break;
                }
            }
            if (pack_ok) [[likely]] {
                const size_t payload_bytes = size_t(tmpl_n) * sizeof(PushTemplateSlot);
                if (BbStats::HudTelemetryActive()) [[unlikely]] {
                    BbStats::desc_push_total.fetch_add(tmpl_n, std::memory_order_relaxed);
                }
                if (same_pass_layout && tracker.last_template == tmpl &&
                    tracker.last_template_slots == tmpl_n &&
                    std::memcmp(tracker.template_slots.data(), packed.data(), payload_bytes) == 0) {
                    if (BbStats::HudTelemetryActive()) [[unlikely]] {
                        BbStats::desc_push_saved.fetch_add(tmpl_n, std::memory_order_relaxed);
                    }
                    if (need_push_constants) {
                        scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data),
                                                 &push_data);
                        });
                    }
                    return;
                }
                tracker.last_template = tmpl;
                tracker.last_template_slots = tmpl_n;
                std::memcpy(tracker.template_slots.data(), packed.data(), payload_bytes);
                scheduler.ReserveRecordData(payload_bytes + sizeof(Shader::PushData) + 96);
                const auto copied = scheduler.RecordData(
                    std::span<const PushTemplateSlot>{packed.data(), tmpl_n});
                const void* data_ptr = copied.data();
                if (need_push_constants) {
                    scheduler.Record([tmpl, layout, stage_flags, push_data,
                                      data_ptr](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data),
                                             &push_data);
                        cmdbuf.pushDescriptorSetWithTemplateKHR(tmpl, layout, 0u, data_ptr);
                    });
                } else {
                    scheduler.Record([tmpl, layout, data_ptr](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushDescriptorSetWithTemplateKHR(tmpl, layout, 0u, data_ptr);
                    });
                }
                return;
            }
        }
        bool all_trackable = same_pass_layout;
        bool all_matched = same_pass_layout;
        u64 total_slots = 0;
        for (const auto& write : set_writes) {
            total_slots += write.descriptorCount;
            const bool single_img = (write.pImageInfo != nullptr && !write.pBufferInfo);
            const bool single_buf = (write.pBufferInfo != nullptr && !write.pImageInfo);
            if (write.descriptorCount != 1 || write.dstArrayElement != 0 ||
                write.pTexelBufferView || write.dstBinding >= kMaxTrackedBindings ||
                (!single_img && !single_buf)) {
                all_trackable = false;
                all_matched = false;
                continue;
            }
            const u64 slot_bit = 1ULL << write.dstBinding;
            const bool slot_valid = (tracker.valid_mask & slot_bit) != 0;
            auto& slot = tracker.slots[write.dstBinding];
            if (single_img) {
                const auto& img = *write.pImageInfo;
                const VkSampler s_h = static_cast<VkSampler>(img.sampler);
                const VkImageView v_h = static_cast<VkImageView>(img.imageView);
                if (!slot_valid || !slot.is_image || slot.type != write.descriptorType ||
                    slot.sampler != s_h || slot.image_view != v_h ||
                    slot.image_layout != img.imageLayout) {
                    all_matched = false;
                    tracker.valid_mask |= slot_bit;
                    slot.is_image = true;
                    slot.type = write.descriptorType;
                    slot.sampler = s_h;
                    slot.image_view = v_h;
                    slot.image_layout = img.imageLayout;
                }
            } else {
                const auto& buf = *write.pBufferInfo;
                const VkBuffer b_h = static_cast<VkBuffer>(buf.buffer);
                if (!slot_valid || slot.is_image || slot.type != write.descriptorType ||
                    slot.buffer != b_h || slot.offset != buf.offset || slot.range != buf.range) {
                    all_matched = false;
                    tracker.valid_mask |= slot_bit;
                    slot.is_image = false;
                    slot.type = write.descriptorType;
                    slot.buffer = b_h;
                    slot.offset = buf.offset;
                    slot.range = buf.range;
                }
            }
        }
        if (BbStats::HudTelemetryActive() && total_slots != 0) [[unlikely]] {
            BbStats::desc_push_total.fetch_add(total_slots, std::memory_order_relaxed);
        }
        if (all_trackable && all_matched) {
            if (BbStats::HudTelemetryActive() && total_slots != 0) [[unlikely]] {
                BbStats::desc_push_saved.fetch_add(total_slots, std::memory_order_relaxed);
            }
            if (need_push_constants) {
                scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                });
            }
            return;
        }
        if (!all_trackable) {
            tracker.valid_mask = 0;
        }
        // Any change -> fall through to full bulk push emission WITHOUT bumping desc/push epochs
        // so the updated tracker stays warm for the next draw in this pass.
        const bool bulk =
            (bulk_known && (!image_infos.empty() || !buffer_infos.empty())) ||
            ((!image_infos.empty() || !buffer_infos.empty()) &&
             std::ranges::all_of(set_writes, [&](const vk::WriteDescriptorSet& write) {
                 return !write.pTexelBufferView &&
                        (!write.pImageInfo ||
                         within(write.pImageInfo, write.descriptorCount, image_infos)) &&
                        (!write.pBufferInfo ||
                         within(write.pBufferInfo, write.descriptorCount, buffer_infos));
             }));
        std::span<const vk::WriteDescriptorSet> writes;
        if (bulk) {
            scheduler.ReserveRecordData(set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                                        image_infos.size_bytes() + buffer_infos.size_bytes() +
                                        sizeof(Shader::PushData) + 256);
            writes = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{set_writes});
            const auto images = scheduler.RecordData(image_infos);
            const auto buffers = scheduler.RecordData(buffer_infos);
            for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(writes.data()),
                                         writes.size()}) {
                if (write.pImageInfo) {
                    write.pImageInfo = images.data() + (write.pImageInfo - image_infos.data());
                }
                if (write.pBufferInfo) {
                    write.pBufferInfo = buffers.data() + (write.pBufferInfo - buffer_infos.data());
                }
            }
        } else {
            size_t bytes = set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                           sizeof(Shader::PushData) + 64;
            for (const auto& write : set_writes) {
                bytes += write.descriptorCount *
                             (sizeof(vk::DescriptorBufferInfo) + sizeof(vk::DescriptorImageInfo) +
                              sizeof(vk::BufferView)) +
                         32;
            }
            scheduler.ReserveRecordData(bytes);
            writes = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{set_writes});
            for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(writes.data()),
                                         writes.size()}) {
                if (write.pBufferInfo) {
                    write.pBufferInfo =
                        scheduler.RecordData(std::span{write.pBufferInfo, write.descriptorCount})
                            .data();
                }
                if (write.pImageInfo) {
                    write.pImageInfo =
                        scheduler.RecordData(std::span{write.pImageInfo, write.descriptorCount})
                            .data();
                }
                if (write.pTexelBufferView) {
                    write.pTexelBufferView =
                        scheduler
                            .RecordData(std::span{write.pTexelBufferView, write.descriptorCount})
                            .data();
                }
            }
        }
        if (need_push_constants) {
            scheduler.Record([bind_point, layout, stage_flags, push_data,
                              writes](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
            });
        } else {
            scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
            });
        }
        return;
    }

    const bool can_delta_track = can_track_push && delta_push_safe;
    if (can_delta_track) {
        static thread_local std::unique_ptr<GfxPushStateTracker> tls_tracker;
        if (!tls_tracker) [[unlikely]] {
            tls_tracker = std::make_unique<GfxPushStateTracker>();
        }
        auto& tracker = scheduler.ActivePushStateTracker(*tls_tracker);
        tracker.OnDraw(&scheduler, scheduler.GraphicsDescriptorEpoch(),
                       scheduler.PushConstantsEpoch(), layout);
        const bool need_push_constants =
            !tracker.has_push_data ||
            (std::memcmp(&tracker.push_data, &push_data, sizeof(push_data)) != 0);
        if (need_push_constants) {
            tracker.push_data = push_data;
            tracker.has_push_data = true;
        }
        if (set_writes.empty()) {
            if (need_push_constants) {
                scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                });
            }
            return;
        }
        // Seed #2 (NVIDIA cold/layout-switch fast path): When `tracker.valid_mask == 0` (first
        // draw after render-pass begin or pipeline-layout switch), 100% of slots must be pushed
        // anyway — emit flat 24 B/slot `pushDescriptorSetWithTemplateKHR` (`3.67x` smaller chunk
        // traffic) while populating `tracker.slots` for subsequent per-slot delta draws.
        const vk::DescriptorUpdateTemplate nv_tmpl = desc_update_template;
        const u32 nv_tmpl_n = desc_template_slots;
        if (tracker.valid_mask == 0u && nv_tmpl && set_writes.size() == nv_tmpl_n) {
            std::array<PushTemplateSlot, kMaxTrackedBindings> packed;
            bool pack_ok = true;
            u64 new_mask = 0u;
            for (u32 i = 0; i < nv_tmpl_n; ++i) {
                const auto& w = set_writes[i];
                if (w.dstBinding != i || w.descriptorCount != 1u || w.dstArrayElement != 0u ||
                    w.pTexelBufferView != nullptr) [[unlikely]] {
                    pack_ok = false;
                    break;
                }
                auto& slot = tracker.slots[i];
                if (w.pImageInfo) {
                    const auto& img = *w.pImageInfo;
                    packed[i].img = img;
                    slot.is_image = true;
                    slot.type = w.descriptorType;
                    slot.sampler = static_cast<VkSampler>(img.sampler);
                    slot.image_view = static_cast<VkImageView>(img.imageView);
                    slot.image_layout = img.imageLayout;
                    new_mask |= (1ULL << i);
                } else if (w.pBufferInfo) {
                    const auto& buf = *w.pBufferInfo;
                    packed[i].buf = buf;
                    slot.is_image = false;
                    slot.type = w.descriptorType;
                    slot.buffer = static_cast<VkBuffer>(buf.buffer);
                    slot.offset = buf.offset;
                    slot.range = buf.range;
                    new_mask |= (1ULL << i);
                } else [[unlikely]] {
                    pack_ok = false;
                    break;
                }
            }
            if (pack_ok) [[likely]] {
                tracker.valid_mask = new_mask;
                if (BbStats::HudTelemetryActive()) [[unlikely]] {
                    BbStats::desc_push_total.fetch_add(nv_tmpl_n, std::memory_order_relaxed);
                }
                const size_t payload_bytes = size_t(nv_tmpl_n) * sizeof(PushTemplateSlot);
                scheduler.ReserveRecordData(payload_bytes + sizeof(Shader::PushData) + 96);
                const auto copied = scheduler.RecordData(
                    std::span<const PushTemplateSlot>{packed.data(), nv_tmpl_n});
                const void* data_ptr = copied.data();
                if (need_push_constants) {
                    scheduler.Record([nv_tmpl, layout, stage_flags, push_data,
                                      data_ptr](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data),
                                             &push_data);
                        cmdbuf.pushDescriptorSetWithTemplateKHR(nv_tmpl, layout, 0u, data_ptr);
                    });
                } else {
                    scheduler.Record([nv_tmpl, layout, data_ptr](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushDescriptorSetWithTemplateKHR(nv_tmpl, layout, 0u, data_ptr);
                    });
                }
                return;
            }
        }
        const bool bulk =
            (bulk_known && (!image_infos.empty() || !buffer_infos.empty())) ||
            ((!image_infos.empty() || !buffer_infos.empty()) &&
             std::ranges::all_of(set_writes, [&](const vk::WriteDescriptorSet& write) {
                 return !write.pTexelBufferView &&
                        (!write.pImageInfo ||
                         within(write.pImageInfo, write.descriptorCount, image_infos)) &&
                        (!write.pBufferInfo ||
                         within(write.pBufferInfo, write.descriptorCount, buffer_infos));
             }));
        if (bulk) {
            // Phase 3.1: Single-pass delta emission straight into `Scheduler::CurrentChunk()`
            // allocated lazily only when at least one descriptor slot actually changed.
            vk::WriteDescriptorSet* out_writes = nullptr;
            vk::DescriptorImageInfo* out_images = nullptr;
            vk::DescriptorBufferInfo* out_buffers = nullptr;
            u32 write_cnt = 0;
            u32 img_cnt = 0;
            u32 buf_cnt = 0;

            const size_t n_writes = set_writes.size();
            const auto ensure_chunk_alloc = [&](size_t first_idx) {
                if (out_writes) [[likely]] {
                    return;
                }
                u32 max_w = 0;
                u32 max_img = 0;
                u32 max_buf = 0;
                if (bulk_known) [[likely]] {
                    max_w = static_cast<u32>(n_writes - first_idx);
                    max_img = static_cast<u32>(image_infos.size());
                    max_buf = static_cast<u32>(buffer_infos.size());
                } else {
                    for (size_t k = first_idx; k < n_writes; ++k) {
                        const auto& w = set_writes[k];
                        ++max_w;
                        if (w.pImageInfo) {
                            max_img += w.descriptorCount;
                        } else if (w.pBufferInfo) {
                            max_buf += w.descriptorCount;
                        }
                    }
                }
                scheduler.ReserveRecordData(
                    max_w * sizeof(vk::WriteDescriptorSet) +
                    max_img * sizeof(vk::DescriptorImageInfo) +
                    max_buf * sizeof(vk::DescriptorBufferInfo) +
                    sizeof(Shader::PushData) + 256);
                out_writes = scheduler.AllocateRecordDataUnchecked<vk::WriteDescriptorSet>(max_w);
                out_images =
                    scheduler.AllocateRecordDataUnchecked<vk::DescriptorImageInfo>(max_img);
                out_buffers =
                    scheduler.AllocateRecordDataUnchecked<vk::DescriptorBufferInfo>(max_buf);
            };

            u64 total_slots = 0;
            u64 saved_slots = 0;
            for (size_t wi = 0; wi < n_writes; ++wi) {
                const auto& write = set_writes[wi];
                total_slots += write.descriptorCount;
                const bool single_img = (write.pImageInfo != nullptr && !write.pBufferInfo);
                const bool single_buf = (write.pBufferInfo != nullptr && !write.pImageInfo);
                if (write.descriptorCount == 1 && write.dstArrayElement == 0 &&
                    !write.pTexelBufferView && write.dstBinding < kMaxTrackedBindings &&
                    (single_img || single_buf)) [[likely]] {
                    const u64 slot_bit = 1ULL << write.dstBinding;
                    const bool slot_valid = (tracker.valid_mask & slot_bit) != 0;
                    auto& slot = tracker.slots[write.dstBinding];
                    if (single_img) {
                        const auto& img = *write.pImageInfo;
                        const VkSampler s_h = static_cast<VkSampler>(img.sampler);
                        const VkImageView v_h = static_cast<VkImageView>(img.imageView);
                        if (slot_valid && slot.is_image && slot.type == write.descriptorType &&
                            slot.sampler == s_h && slot.image_view == v_h &&
                            slot.image_layout == img.imageLayout) {
                            ++saved_slots;
                            continue;
                        }
                        tracker.valid_mask |= slot_bit;
                        slot.is_image = true;
                        slot.type = write.descriptorType;
                        slot.sampler = s_h;
                        slot.image_view = v_h;
                        slot.image_layout = img.imageLayout;
                        ensure_chunk_alloc(wi);
                        out_images[img_cnt] = img;
                        auto& dst_w = out_writes[write_cnt++];
                        dst_w = write;
                        dst_w.pImageInfo = &out_images[img_cnt++];
                    } else {
                        const auto& buf = *write.pBufferInfo;
                        const VkBuffer b_h = static_cast<VkBuffer>(buf.buffer);
                        if (slot_valid && !slot.is_image && slot.type == write.descriptorType &&
                            slot.buffer == b_h && slot.offset == buf.offset &&
                            slot.range == buf.range) {
                            ++saved_slots;
                            continue;
                        }
                        tracker.valid_mask |= slot_bit;
                        slot.is_image = false;
                        slot.type = write.descriptorType;
                        slot.buffer = b_h;
                        slot.offset = buf.offset;
                        slot.range = buf.range;
                        ensure_chunk_alloc(wi);
                        out_buffers[buf_cnt] = buf;
                        auto& dst_w = out_writes[write_cnt++];
                        dst_w = write;
                        dst_w.pBufferInfo = &out_buffers[buf_cnt++];
                    }
                } else {
                    for (u32 b = 0; b < write.descriptorCount; ++b) {
                        const u32 bind_idx = write.dstBinding + b;
                        if (bind_idx < kMaxTrackedBindings) {
                            tracker.valid_mask &= ~(1ULL << bind_idx);
                        }
                    }
                    if (write.pImageInfo) {
                        ensure_chunk_alloc(wi);
                        std::memcpy(&out_images[img_cnt], write.pImageInfo,
                                    write.descriptorCount * sizeof(vk::DescriptorImageInfo));
                        auto& dst_w = out_writes[write_cnt++];
                        dst_w = write;
                        dst_w.pImageInfo = &out_images[img_cnt];
                        img_cnt += write.descriptorCount;
                    } else if (write.pBufferInfo) {
                        ensure_chunk_alloc(wi);
                        std::memcpy(&out_buffers[buf_cnt], write.pBufferInfo,
                                    write.descriptorCount * sizeof(vk::DescriptorBufferInfo));
                        auto& dst_w = out_writes[write_cnt++];
                        dst_w = write;
                        dst_w.pBufferInfo = &out_buffers[buf_cnt];
                        buf_cnt += write.descriptorCount;
                    }
                }
            }
            if (BbStats::HudTelemetryActive()) [[unlikely]] {
                if (total_slots != 0) {
                    BbStats::desc_push_total.fetch_add(total_slots, std::memory_order_relaxed);
                }
                if (saved_slots != 0) {
                    BbStats::desc_push_saved.fetch_add(saved_slots, std::memory_order_relaxed);
                }
            }
            if (write_cnt == 0) {
                if (need_push_constants) {
                    scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data),
                                             &push_data);
                    });
                }
                return;
            }

            const std::span<const vk::WriteDescriptorSet> writes{out_writes, write_cnt};
            if (need_push_constants) {
                scheduler.Record([bind_point, layout, stage_flags, push_data,
                                  writes](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                    cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
                });
            } else {
                scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
                });
            }
            return;
        }
        tracker.InvalidateAll();
    }

    if (IsCompute()) {
        scheduler.BumpPushConstantsEpoch();
    } else if (!uses_push_descriptors) {
        scheduler.BumpGraphicsDescriptorEpoch();
    } else {
        scheduler.BumpDescriptorStateEpoch();
    }
    if (set_writes.empty()) {
        scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
        });
        return;
    }
    if (!uses_push_descriptors) {
        // Descriptor set lookups/updates stay on this thread; 4096-slot L1 SetFront cache
        // avoids redundant vkAllocateDescriptorSets + vkUpdateDescriptorSets on repeated binds.
        bool cache_hit = false;
        const auto desc_set = desc_heap.CommitOrCached(desc_layout, set_writes, &cache_hit);
        if (BbStats::HudTelemetryActive()) [[unlikely]] {
            if (cache_hit) {
                BbStats::desc_push_saved.fetch_add(set_writes.size(), std::memory_order_relaxed);
            }
            BbStats::desc_push_total.fetch_add(set_writes.size(), std::memory_order_relaxed);
        }
        if (fast_bind) {
            scheduler.Record([bind_point, layout, stage_flags, push_data,
                              desc_set](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
            });
        } else {
            scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            });
            scheduler.Record([bind_point, layout, desc_set](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
            });
        }
        return;
    }
    if (!scheduler.IsRecordingDeferred()) {
        scheduler.Record([&](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            cmdbuf.pushDescriptorSetKHR(
                bind_point, layout, 0,
                vk::ArrayProxy<const vk::WriteDescriptorSet>{
                    static_cast<u32>(set_writes.size()), set_writes.data()});
        });
        return;
    }
    // Seed #2: Deferred template push for Compute & non-tracked push-descriptor draws.
    if (fast_bind && desc_update_template && set_writes.size() == desc_template_slots) [[likely]] {
        const u32 tmpl_n = desc_template_slots;
        std::array<PushTemplateSlot, kMaxTrackedBindings> packed;
        bool pack_ok = true;
        for (u32 i = 0; i < tmpl_n; ++i) {
            const auto& w = set_writes[i];
            if (w.dstBinding != i || w.descriptorCount != 1u || w.dstArrayElement != 0u ||
                w.pTexelBufferView != nullptr) [[unlikely]] {
                pack_ok = false;
                break;
            }
            if (w.pImageInfo) {
                packed[i].img = *w.pImageInfo;
            } else if (w.pBufferInfo) {
                packed[i].buf = *w.pBufferInfo;
            } else [[unlikely]] {
                pack_ok = false;
                break;
            }
        }
        if (pack_ok) [[likely]] {
            const vk::DescriptorUpdateTemplate tmpl = desc_update_template;
            const size_t payload_bytes = size_t(tmpl_n) * sizeof(PushTemplateSlot);
            scheduler.ReserveRecordData(payload_bytes + sizeof(Shader::PushData) + 96);
            const auto copied = scheduler.RecordData(
                std::span<const PushTemplateSlot>{packed.data(), tmpl_n});
            const void* data_ptr = copied.data();
            scheduler.Record([tmpl, layout, stage_flags, push_data,
                              data_ptr](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                cmdbuf.pushDescriptorSetWithTemplateKHR(tmpl, layout, 0u, data_ptr);
            });
            return;
        }
    }
    // Deferred recording: the writes and the infos they point to are copied into the recording
    // chunk with the pointers aimed at the copies. When every write points into the caller's
    // info arrays (draws and dispatches), each array is copied once and the pointers rebased
    // (a copy per descriptor cost the recording thread ~3% of its time).
    const bool bulk =
        (fast_bind && bulk_known && (!image_infos.empty() || !buffer_infos.empty())) ||
        ((!image_infos.empty() || !buffer_infos.empty()) &&
         std::ranges::all_of(set_writes, [&](const vk::WriteDescriptorSet& write) {
             return !write.pTexelBufferView &&
                    (!write.pImageInfo ||
                     within(write.pImageInfo, write.descriptorCount, image_infos)) &&
                    (!write.pBufferInfo ||
                     within(write.pBufferInfo, write.descriptorCount, buffer_infos));
         }));
    if (!fast_bind) {
        scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
        });
    }
    std::span<const vk::WriteDescriptorSet> writes;
    if (bulk) {
        scheduler.ReserveRecordData(set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                                    image_infos.size_bytes() + buffer_infos.size_bytes() +
                                    sizeof(Shader::PushData) + 256);
        writes = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{set_writes});
        const auto images = scheduler.RecordData(image_infos);
        const auto buffers = scheduler.RecordData(buffer_infos);
        for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(writes.data()),
                                     writes.size()}) {
            if (write.pImageInfo) {
                write.pImageInfo = images.data() + (write.pImageInfo - image_infos.data());
            }
            if (write.pBufferInfo) {
                write.pBufferInfo = buffers.data() + (write.pBufferInfo - buffer_infos.data());
            }
        }
    } else {
        size_t bytes = set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                       sizeof(Shader::PushData) + 64;
        for (const auto& write : set_writes) {
            bytes += write.descriptorCount *
                         (sizeof(vk::DescriptorBufferInfo) + sizeof(vk::DescriptorImageInfo) +
                          sizeof(vk::BufferView)) +
                     32;
        }
        scheduler.ReserveRecordData(bytes);
        writes = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{set_writes});
        for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(writes.data()),
                                     writes.size()}) {
            if (write.pBufferInfo) {
                write.pBufferInfo =
                    scheduler.RecordData(std::span{write.pBufferInfo, write.descriptorCount}).data();
            }
            if (write.pImageInfo) {
                write.pImageInfo =
                    scheduler.RecordData(std::span{write.pImageInfo, write.descriptorCount}).data();
            }
            if (write.pTexelBufferView) {
                write.pTexelBufferView =
                    scheduler.RecordData(std::span{write.pTexelBufferView, write.descriptorCount})
                        .data();
            }
        }
    }
    if (fast_bind) {
        scheduler.Record([bind_point, layout, stage_flags, push_data,
                          writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
    } else {
        scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
    }
}

std::string Pipeline::GetDebugString() const {
    std::string names;
    for (const Shader::Info* stage : stages) {
        if (stage) {
            const auto name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            names = names.empty() ? name : fmt::format("{},{}", names, name);
        }
    }
    return names;
}

// ComputePipeline

ComputePipeline::ComputePipeline(const Instance& instance, Scheduler& scheduler,
                                 DescriptorHeap& desc_heap, const Shader::Profile& profile,
                                 vk::PipelineCache pipeline_cache, ComputePipelineKey compute_key_,
                                 const Shader::Info& info, vk::ShaderModule module,
                                 SerializationSupport& sdata, bool preloading, bool allow_failure)
    : Pipeline{instance, scheduler, desc_heap, profile, true}, compute_key{compute_key_} {
    stages[u32(Shader::SwStage::Compute)] = &info;
    stage_pure_cube_sampler_masks[u32(Shader::SwStage::Compute)] = info.PureCubeSamplerMask();
    const auto debug_name = GetDebugString();
    CreateLayouts(vk::ShaderStageFlagBits::eCompute, "Compute", debug_name,
                  preloading || allow_failure);
    const vk::ComputePipelineCreateInfo pipeline_ci{
        .stage =
            {
                .pNext = instance.IsSubgroupSize64Supported(vk::ShaderStageFlagBits::eCompute)
                             ? &Wave64
                             : nullptr,
                .stage = vk::ShaderStageFlagBits::eCompute,
                .module = module,
                .pName = "main",
            },
        .layout = pipeline_layout,
    };
    pipeline = CheckPipeline(instance.GetDevice().createComputePipelineUnique(pipeline_cache,
                                                                              pipeline_ci),
                             preloading || allow_failure, "compute");
    SetObjectName(instance.GetDevice(), *pipeline, "Compute Pipeline {}", debug_name);
}

ComputePipeline::~ComputePipeline() = default;

// GraphicsPipeline

namespace {

/// The dynamic state: everything Vulkan allows except what the key holds.
boost::container::static_vector<vk::DynamicState, 32> DynamicStates(const Instance& instance,
                                                                    bool has_vertex_bindings) {
    boost::container::static_vector<vk::DynamicState, 32> states = {
        vk::DynamicState::eViewportWithCount,  vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eBlendConstants,     vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::eDepthBias,
        vk::DynamicState::eStencilTestEnable,  vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilOp,          vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,          vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,          vk::DynamicState::ePrimitiveRestartEnable,
    };
    if (instance.IsDepthBoundsSupported()) {
        states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
        states.push_back(vk::DynamicState::eDepthBounds);
    }
    if (instance.IsDynamicColorWriteMaskSupported()) {
        states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    if (instance.IsDynamicDepthClampEnableSupported()) {
        states.push_back(vk::DynamicState::eDepthClampEnableEXT);
    }
    if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        states.push_back(vk::DynamicState::eAttachmentFeedbackLoopEnableEXT);
    }
    if (instance.IsVertexInputDynamicState()) {
        states.push_back(vk::DynamicState::eVertexInputEXT);
    } else if (has_vertex_bindings) {
        states.push_back(vk::DynamicState::eVertexInputBindingStride);
    }
    return states;
}

/// The blend state of color attachment `i`, with GCN's differences from Vulkan emulated.
vk::PipelineColorBlendAttachmentState BlendAttachment(const Instance& instance,
                                                      const GraphicsPipelineKey& key, u32 i) {
    const auto& control = key.blend_controls[i];
    const auto src_color = GcnToVk::BlendFactor(control.color_src_factor);
    const auto dst_color = GcnToVk::BlendFactor(control.color_dst_factor);
    const auto color_blend = GcnToVk::BlendOp(control.color_func);
    const bool separate = control.separate_alpha_blend;
    const auto src_alpha = separate ? GcnToVk::BlendFactor(control.alpha_src_factor) : src_color;
    const auto dst_alpha = separate ? GcnToVk::BlendFactor(control.alpha_dst_factor) : dst_color;
    const auto alpha_blend = separate ? GcnToVk::BlendOp(control.alpha_func) : color_blend;

    // Vulkan ignores factors for min/max, but a factor zeroing one operand makes the operation
    // a selection (min(s, 0) = 0, max(s, 0) = s for normalized alpha): an equivalent add.
    auto eff_src_alpha = src_alpha;
    auto eff_dst_alpha = dst_alpha;
    auto eff_alpha_blend = alpha_blend;
    if (alpha_blend == vk::BlendOp::eMin || alpha_blend == vk::BlendOp::eMax) {
        const bool takes_max = alpha_blend == vk::BlendOp::eMax;
        if (src_alpha == vk::BlendFactor::eOne && dst_alpha == vk::BlendFactor::eZero) {
            eff_alpha_blend = vk::BlendOp::eAdd;
            eff_src_alpha = takes_max ? vk::BlendFactor::eOne : vk::BlendFactor::eZero;
            eff_dst_alpha = vk::BlendFactor::eZero;
        } else if (src_alpha == vk::BlendFactor::eZero && dst_alpha == vk::BlendFactor::eOne) {
            eff_alpha_blend = vk::BlendOp::eAdd;
            eff_src_alpha = vk::BlendFactor::eZero;
            eff_dst_alpha = takes_max ? vk::BlendFactor::eOne : vk::BlendFactor::eZero;
        }
    }
    const bool self_scale = key.color_buffers[i].blend_self_scale;
    const auto scaled_min_max = [](vk::BlendOp op, vk::BlendFactor src, vk::BlendFactor dst) {
        return (op == vk::BlendOp::eMin || op == vk::BlendOp::eMax) &&
               (src != vk::BlendFactor::eOne || dst != vk::BlendFactor::eOne);
    };
    if ((scaled_min_max(color_blend, src_color, dst_color) && !self_scale) ||
        scaled_min_max(eff_alpha_blend, eff_src_alpha, eff_dst_alpha)) {
        LOG_WARNING(Render_Vulkan,
                    "Unimplemented use of min/max blend op with blend factor not equal to one.");
    }

    constexpr auto AllComponents = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                   vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    // Disable blending when no color channels are written to avoid RMW/blend pipeline overhead.
    const bool no_color_write = (key.write_masks[i] == vk::ColorComponentFlags{});
    vk::PipelineColorBlendAttachmentState state{
        .blendEnable = no_color_write ? VK_FALSE : control.enable,
        .srcColorBlendFactor = src_color,
        .dstColorBlendFactor = dst_color,
        .colorBlendOp = color_blend,
        .srcAlphaBlendFactor = eff_src_alpha,
        .dstAlphaBlendFactor = eff_dst_alpha,
        .alphaBlendOp = eff_alpha_blend,
        .colorWriteMask =
            instance.IsDynamicColorWriteMaskSupported() ? AllComponents : key.write_masks[i],
    };
    // The shader squares its output for this attachment (PsColorBuffer::blend_self_scale): the
    // factors must not scale again.
    if (self_scale) {
        LOG_WARNING(Render_Vulkan,
                    "Emulating scaled min/max blend with squared shader output on attachment {}",
                    i);
        state.srcColorBlendFactor = vk::BlendFactor::eOne;
        state.dstColorBlendFactor = vk::BlendFactor::eOne;
    }
    // With alpha masked out of the export (CB_SHADER_MASK), GCN blends with source alpha 1;
    // the shader still writes 0 there, so alpha-based color factors are resolved here.
    const bool alpha_masked_out =
        (key.cb_shader_mask.GetMask(i) & Gcn::ColorBufferMask::ComponentA) == 0;
    const auto source_alpha_as_one = [](vk::BlendFactor factor) {
        return factor == vk::BlendFactor::eSrcAlpha ? vk::BlendFactor::eOne
                                                    : vk::BlendFactor::eZero; // 1 - A
    };
    const auto uses_source_alpha = [](vk::BlendFactor factor) {
        return factor == vk::BlendFactor::eSrcAlpha || factor == vk::BlendFactor::eOneMinusSrcAlpha;
    };
    if (alpha_masked_out && uses_source_alpha(src_color)) {
        state.srcColorBlendFactor = source_alpha_as_one(src_color);
    }
    if (alpha_masked_out && uses_source_alpha(dst_color)) {
        state.dstColorBlendFactor = source_alpha_as_one(dst_color);
    }
    return state;
}

} // namespace

GraphicsPipeline::GraphicsPipeline(
    const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
    const Shader::Profile& profile, const GraphicsPipelineKey& key_,
    vk::PipelineCache pipeline_cache, std::span<const Shader::Info*, MaxShaderStages> infos,
    std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader_,
    std::span<const vk::ShaderModule> modules, SerializationSupport& sdata, bool preloading,
    bool allow_failure)
    : Pipeline{instance, scheduler, desc_heap, profile, false}, key{key_},
      fetch_shader{std::move(fetch_shader_)} {
    const vk::Device device = instance.GetDevice();
    std::ranges::copy(infos, stages.begin());
    const vk::ShaderModule vs_mod = modules.size() > u32(Shader::SwStage::Vertex)
                                        ? modules[u32(Shader::SwStage::Vertex)]
                                        : vk::ShaderModule{};
    vs_native_replaced =
        static_cast<bool>(vs_mod) &&
        Shader::Backend::SPIRV::IsNativeShaderModule(
            static_cast<u64>(reinterpret_cast<uintptr_t>(static_cast<VkShaderModule>(vs_mod))));
    const vk::ShaderModule ps_mod = modules.size() > u32(Shader::SwStage::Fragment)
                                        ? modules[u32(Shader::SwStage::Fragment)]
                                        : vk::ShaderModule{};
    ps_native_replaced =
        static_cast<bool>(ps_mod) &&
        Shader::Backend::SPIRV::IsNativeShaderModule(
            static_cast<u64>(reinterpret_cast<uintptr_t>(static_cast<VkShaderModule>(ps_mod))));
    has_motion_set1 = (key.motion_vectors != 0u);
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        stage_pure_cube_sampler_masks[s] =
            this->stages[s] ? this->stages[s]->PureCubeSamplerMask() : 0u;
    }
    RebuildNativeStreamMeta();
    const auto debug_name = GetDebugString();
    CreateLayouts(AllGraphicsStageBits, "Graphics", debug_name, preloading || allow_failure);
    const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;

    // Vertex input (static only without dynamic vertex input). Clear first so reused cross-vendor
    // recipe sdata can never accumulate duplicate bindings/attributes.
    if (!preloading && !instance.IsVertexInputDynamicState()) {
        sdata.vertex_attributes.clear();
        sdata.vertex_bindings.clear();
        sdata.divisors.clear();
        VertexInputs<Gcn::Buffer> guest_buffers;
        const auto& vs_info = runtime_infos[u32(Shader::SwStage::Vertex)].sw.vs;
        GetVertexInputs(sdata.vertex_attributes, sdata.vertex_bindings, sdata.divisors,
                        guest_buffers, vs_info.step_rate_0, vs_info.step_rate_1);
    }
    const vk::PipelineVertexInputDivisorStateCreateInfo divisor_state{
        .vertexBindingDivisorCount = static_cast<u32>(sdata.divisors.size()),
        .pVertexBindingDivisors = sdata.divisors.data(),
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{
        .pNext = sdata.divisors.empty() ? nullptr : &divisor_state,
        .vertexBindingDescriptionCount = static_cast<u32>(sdata.vertex_bindings.size()),
        .pVertexBindingDescriptions = sdata.vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(sdata.vertex_attributes.size()),
        .pVertexAttributeDescriptions = sdata.vertex_attributes.data(),
    };

    // Rect and quad lists are drawn as patches (auxiliary tessellation shaders).
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = GcnToVk::PrimitiveType(key.prim_type),
    };
    const bool is_rect_list = key.prim_type == Gcn::PrimitiveType::RectList;
    const bool is_quad_list = key.prim_type == Gcn::PrimitiveType::QuadList;
    const vk::PipelineTessellationStateCreateInfo tessellation_state{
        .patchControlPoints = is_rect_list ? 3U : (is_quad_list ? 4U : key.patch_control_points),
    };

    vk::StructureChain raster_chain = {
        vk::PipelineRasterizationStateCreateInfo{
            .depthClampEnable =
                !instance.IsDynamicDepthClampEnableSupported() && key.depth_clamp_enable &&
                (!key.depth_clip_enable || instance.IsDepthClipEnableSupported()),
            .rasterizerDiscardEnable = false,
            .polygonMode = GcnToVk::PolygonMode(key.polygon_mode),
            .lineWidth = 1.0f,
        },
        vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT{
            .provokingVertexMode = key.provoking_vtx_last == Gcn::ProvokingVtxLast::First
                                       ? vk::ProvokingVertexModeEXT::eFirstVertex
                                       : vk::ProvokingVertexModeEXT::eLastVertex,
        },
        vk::PipelineRasterizationDepthClipStateCreateInfoEXT{
            .depthClipEnable = key.depth_clip_enable,
        },
    };
    if (!instance.IsProvokingVertexSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT>();
    }
    if (!instance.IsDepthClipEnableSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationDepthClipStateCreateInfoEXT>();
    }

    if (!preloading) {
        sdata.multisampling = {
            .rasterizationSamples = GcnToVk::NumSamples(
                key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts()),
            .sampleShadingEnable =
                fs_info.addr_flags.persp_sample_ena || fs_info.addr_flags.linear_sample_ena,
        };
    }
    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control{
        .negativeOneToOne = key.clip_space == Gcn::ClipSpace::MinusWToW,
    };
    const vk::PipelineViewportStateCreateInfo viewport_info{
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };
    const auto dynamic_states = DynamicStates(instance, !sdata.vertex_bindings.empty());
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    // Stages: the translated ones, or generated ones where the primitive needs them.
    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages> shaders;
    vk::UniqueShaderModule aux_tcs;
    vk::UniqueShaderModule aux_tes;
    vk::UniqueShaderModule aux_fs;
    static const bool ps_wave32_enabled = [] {
        const char* e = std::getenv("BB_PS_WAVE32");
        return !e || e[0] != '0';
    }();
    static const bool force_gfx_wave64 = [] {
        const char* e = std::getenv("BB_GRAPHICS_WAVE64");
        return e && e[0] == '1';
    }();
    const bool is_amd = instance.GetVendorID() == 0x1002u;
    const auto add_stage = [&](vk::ShaderStageFlagBits stage, vk::ShaderModule module) {
        const void* subgroup_pnext = nullptr;
        if (force_gfx_wave64 || ShaderModuleRequiresWave64(module)) {
            if (instance.IsSubgroupSize64Supported(stage)) {
                subgroup_pnext = &Wave64;
            }
        } else if (stage == vk::ShaderStageFlagBits::eFragment && is_amd && ps_wave32_enabled &&
                   instance.IsSubgroupSize32Supported(stage)) {
            subgroup_pnext = &Wave32;
        }
        shaders.push_back({
            .pNext = subgroup_pnext,
            .stage = stage,
            .module = module,
            .pName = "main",
        });
    };
    const auto translated = [&](Shader::SwStage stage) -> vk::ShaderModule {
        return infos[u32(stage)] ? modules[u32(stage)] : vk::ShaderModule{};
    };
    if (const auto module = translated(Shader::SwStage::Vertex)) {
        add_stage(vk::ShaderStageFlagBits::eVertex, module);
    }
    if (const auto module = translated(Shader::SwStage::Geometry)) {
        add_stage(vk::ShaderStageFlagBits::eGeometry, module);
    }
    if (const auto module = translated(Shader::SwStage::TessellationControl)) {
        add_stage(vk::ShaderStageFlagBits::eTessellationControl, module);
    } else if (is_rect_list || is_quad_list) {
        if (!preloading) {
            sdata.tcs = Shader::Backend::SPIRV::EmitAuxilaryTessShader(
                is_quad_list ? AuxShaderType::QuadListTCS : AuxShaderType::RectListTCS, fs_info);
        }
        aux_tcs = vk::UniqueShaderModule(CompileSPV(sdata.tcs, device), device);
        add_stage(vk::ShaderStageFlagBits::eTessellationControl, *aux_tcs);
    }
    if (const auto module = translated(Shader::SwStage::TessellationEval)) {
        add_stage(vk::ShaderStageFlagBits::eTessellationEvaluation, module);
    } else if (is_rect_list || is_quad_list) {
        if (!preloading) {
            sdata.tes = Shader::Backend::SPIRV::EmitAuxilaryTessShader(
                AuxShaderType::PassthroughTES, fs_info);
        }
        aux_tes = vk::UniqueShaderModule(CompileSPV(sdata.tes, device), device);
        add_stage(vk::ShaderStageFlagBits::eTessellationEvaluation, *aux_tes);
    }
    if (const auto module = translated(Shader::SwStage::Fragment)) {
        add_stage(vk::ShaderStageFlagBits::eFragment, module);
    } else if (preloading ? !sdata.fragment.empty() : fs_info.clip_distance_emulation) {
        if (!preloading) {
            const auto& vs = runtime_infos[u32(Shader::SwStage::Vertex)].hw.vs;
            sdata.fragment = Shader::Backend::SPIRV::EmitDiscardFragmentShader(vs.outputs);
        }
        aux_fs = vk::UniqueShaderModule(CompileSPV(sdata.fragment, device), device);
        add_stage(vk::ShaderStageFlagBits::eFragment, *aux_fs);
    }

    // Attachments.
    const auto depth_format =
        instance.GetSupportedFormat(GcnToVk::DepthFormat(key.z_format, key.stencil_format),
                                    vk::FormatFeatureFlagBits2::eDepthStencilAttachment);
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats;
    for (u32 i = 0; i < key.num_color_attachments; ++i) {
        const auto& color = key.color_buffers[i];
        const auto format = instance.GetSupportedFormat(
            GcnToVk::SurfaceFormat(color.data_format, color.num_format),
            vk::FormatFeatureFlagBits2::eColorAttachment);
        if (!instance.IsFormatSupported(format, vk::FormatFeatureFlagBits2::eColorAttachment)) {
            LOG_WARNING(Render_Vulkan, "color buffer format {} does not support COLOR_ATTACHMENT_BIT",
                        vk::to_string(format));
        }
        color_formats[i] = format;
    }
    std::array<vk::SampleCountFlagBits, Gcn::NUM_COLOR_BUFFERS> color_samples;
    std::ranges::transform(key.color_samples, color_samples.begin(), [&instance](u8 samples) {
        return samples ? GcnToVk::NumSamples(samples, instance.GetColorSampleCounts())
                       : vk::SampleCountFlagBits::e1;
    });
    const vk::SampleCountFlagBits depth_vk_samples =
        GcnToVk::NumSamples(key.depth_samples, instance.GetDepthSampleCounts());
    const vk::SampleCountFlagBits pipe_vk_samples = GcnToVk::NumSamples(
        key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts());
    bool has_mixed_samples = (depth_vk_samples != pipe_vk_samples);
    for (u32 i = 0; i < key.num_color_attachments && !has_mixed_samples; ++i) {
        if (color_samples[i] != pipe_vk_samples) {
            has_mixed_samples = true;
        }
    }
    const vk::AttachmentSampleCountInfoAMD mixed_samples{
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = key.num_color_attachments ? color_samples.data() : nullptr,
        .depthStencilAttachmentSamples = depth_vk_samples,
    };
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .pNext = (instance.IsMixedDepthSamplesSupported() && has_mixed_samples) ? &mixed_samples
                                                                                : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = key.z_format != Gcn::DepthBuffer::ZFormat::Invalid
                                     ? depth_format
                                     : vk::Format::eUndefined,
        .stencilAttachmentFormat = key.stencil_format != Gcn::DepthBuffer::StencilFormat::Invalid
                                       ? depth_format
                                       : vk::Format::eUndefined,
    };
    std::array<vk::PipelineColorBlendAttachmentState, Gcn::NUM_COLOR_BUFFERS> attachments;
    for (u32 i = 0; i < key.num_color_attachments; i++) {
        attachments[i] = BlendAttachment(instance, key, i);
    }
    const vk::PipelineColorBlendStateCreateInfo color_blending{
        .logicOpEnable =
            instance.IsLogicOpSupported() && key.logic_op != Gcn::ColorControl::LogicOp::Copy,
        .logicOp = GcnToVk::LogicOp(key.logic_op),
        .attachmentCount = key.num_color_attachments,
        .pAttachments = attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };
    // Required without extended dynamic state 3 (it is all dynamic in practice).
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info{};

    // Screen-space reflections (ps_6c2323c2_ssr_raymarch) and alpha-blended tessellated VFX
    // billboards (PatchList + blend, no depth/stencil/sample-mask export) via VK_KHR_fragment_shading_rate.
    // SSR: 2x2 at >=6 MP (4K), 2x1 at >=3 MP (1440p); BB_SSR_SHADING_RATE=2x2|2x1|1x2|1x1|auto.
    // VFX billboards: 2x2 at >=6 MP (4K), 1x1 below 4K; BB_VFX_VRS=2x2|2x1|1x2|1x1|auto.
    constexpr u64 kSsrRaymarchPsHash = 0x000000006c2323c2ull;
    const auto* ps_stage = stages[u32(Shader::SwStage::Fragment)];
    const auto* ps_info = infos[u32(Shader::SwStage::Fragment)];
    const auto resolve_render_pixels = []() noexcept -> double {
        int rw = 0, rh = 0;
        if (const char* scene = std::getenv("BB_RENDER_RES");
            scene && std::sscanf(scene, "%dx%d", &rw, &rh) == 2 && rw > 0 && rh > 0) {
            // explicit upscaler render resolution
        } else if (const char* iw = std::getenv("BB_INTERNAL_WIDTH"),
                   *ih = std::getenv("BB_INTERNAL_HEIGHT");
                   iw && ih && std::atoi(iw) > 0 && std::atoi(ih) > 0) {
            rw = std::atoi(iw);
            rh = std::atoi(ih);
        } else if (const char* out = std::getenv("BB_OUTPUT_RES");
                   out && std::sscanf(out, "%dx%d", &rw, &rh) == 2 && rw > 0 && rh > 0) {
            // fallback to output resolution
        } else {
            rw = 1920;
            rh = 1080;
        }
        return double(rw) * double(rh);
    };
    const auto parse_vrs_rate = [&](const char* env_name, bool auto_2x1_at_1440p) noexcept {
        const char* env = std::getenv(env_name);
        const std::string_view text = (env && env[0]) ? std::string_view{env} : "auto";
        if (text == "2x2") {
            return vk::Extent2D{2, 2};
        }
        if (text == "2x1") {
            return vk::Extent2D{2, 1};
        }
        if (text == "1x2") {
            return vk::Extent2D{1, 2};
        }
        if (text == "auto") {
            const double pixels = resolve_render_pixels();
            if (pixels >= 6.0e6) {
                return vk::Extent2D{2, 2};
            }
            if (auto_2x1_at_1440p && pixels >= 3.0e6) {
                return vk::Extent2D{2, 1};
            }
        }
        return vk::Extent2D{1, 1};
    };

    vk::Extent2D vrs_rate{1, 1};
    bool vrs_is_vfx = false;
    if (instance.IsPipelineShadingRateSupported()) {
        if (ps_stage && ps_stage->pgm_hash == kSsrRaymarchPsHash) {
            vrs_rate = parse_vrs_rate("BB_SSR_SHADING_RATE", true);
        } else if (key.prim_type == Gcn::PrimitiveType::PatchPrimitive &&
                   key.num_color_attachments == 1 && key.blend_controls[0].enable &&
                   ps_info && !ps_info->stores.Get(Shader::IR::Attribute::Depth) &&
                   !ps_info->stores.Get(Shader::IR::Attribute::SampleMask) &&
                   !ps_info->stores.Get(Shader::IR::Attribute::StencilRef)) {
            vrs_rate = parse_vrs_rate("BB_VFX_VRS", false);
            vrs_is_vfx = (vrs_rate.width > 1 || vrs_rate.height > 1);
        }
    }
    const bool use_coarse_vrs = (vrs_rate.width > 1 || vrs_rate.height > 1);
#ifdef VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME
    vk::PipelineFragmentShadingRateStateCreateInfoKHR shading_rate_ci{
        .pNext = &rendering_ci,
        .fragmentSize = vrs_rate,
        .combinerOps = std::array{vk::FragmentShadingRateCombinerOpKHR::eKeep,
                                  vk::FragmentShadingRateCombinerOpKHR::eKeep},
    };
    if (use_coarse_vrs) {
        if (vrs_is_vfx) {
            static std::atomic_flag logged_vfx_vrs = ATOMIC_FLAG_INIT;
            if (!logged_vfx_vrs.test_and_set()) {
                std::printf("VFX Billboards: coarse %ux%u VRS active "
                            "(BB_VFX_VRS=1x1 for full rate)\n",
                            vrs_rate.width, vrs_rate.height);
            }
        } else {
            static std::atomic_flag logged_ssr_vrs = ATOMIC_FLAG_INIT;
            if (!logged_ssr_vrs.test_and_set()) {
                std::printf("Reflections (SSR): shading pass built with %ux%u VRS blocks "
                            "(BB_SSR_SHADING_RATE=1x1 for full rate)\n",
                            vrs_rate.width, vrs_rate.height);
            }
        }
    }
    const void* pipeline_pnext = use_coarse_vrs ? static_cast<const void*>(&shading_rate_ci)
                                                : static_cast<const void*>(&rendering_ci);
#else
    const void* pipeline_pnext = &rendering_ci;
#endif

    const vk::GraphicsPipelineCreateInfo pipeline_ci{
        .pNext = pipeline_pnext,
        .stageCount = static_cast<u32>(shaders.size()),
        .pStages = shaders.data(),
        .pVertexInputState = !instance.IsVertexInputDynamicState() ? &vertex_input : nullptr,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = &tessellation_state,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_chain.get(),
        .pMultisampleState = &sdata.multisampling,
        .pDepthStencilState = &depth_stencil_info,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = pipeline_layout,
    };
    pipeline = CheckPipeline(device.createGraphicsPipelineUnique(pipeline_cache, pipeline_ci),
                             preloading || allow_failure, "graphics");
    SetObjectName(device, *pipeline, "Graphics Pipeline {}", debug_name);
}

GraphicsPipeline::~GraphicsPipeline() = default;

void GraphicsPipeline::SetStageInfo(u32 sw_stage, const Shader::Info* info) noexcept {
    if (sw_stage < stages.size()) {
        stages[sw_stage] = info;
    }
    RebuildNativeStreamMeta();
}

void GraphicsPipeline::RebindStageInfos(
    std::span<const Shader::Info* const, MaxShaderStages> new_stages) noexcept {
    std::ranges::copy(new_stages, stages.begin());
    stages[static_cast<u32>(Shader::SwStage::Compute)] = nullptr;
    RebuildNativeStreamMeta();
}

void GraphicsPipeline::SetStagePureCubeSamplerMasks(
    std::span<const u16, MaxShaderStages> masks) noexcept {
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        stage_pure_cube_sampler_masks[s] = masks[s];
    }
    for (u32 slot = 0; slot < native_stream_meta.num_active_stages; ++slot) {
        if (const auto* st = native_stream_meta.active_stages[slot]) {
            native_stream_meta.smp_cube_clamp_mask[slot] = StagePureCubeSamplerMask(st->sw_stage);
        }
    }
}

void GraphicsPipeline::RebuildNativeStreamMeta() noexcept {
    auto& ns = native_stream_meta;
    ns = {};
    bool eligible = true;
    bool raw_smp_ok = true;
    u8 rej = 0u;
    u32 total_d = 0u;
    for (const auto* st : stages) {
        if (!st) {
            continue;
        }
        if (ns.num_active_stages >= Shader::Info::MaxUdSnapshots) {
            eligible = false;
            rej = static_cast<u8>(NativeStageAReject::StageMeta);
            break;
        }
        const u32 slot = ns.num_active_stages++;
        ns.active_stages[slot] = st;
        if (st->sw_stage == Shader::SwStage::Vertex) {
            ns.vs_slot = static_cast<u8>(slot);
            ns.vs_hash = st->pgm_hash;
        } else if (st->sw_stage == Shader::SwStage::Fragment) {
            ns.ps_slot = static_cast<u8>(slot);
            ns.ps_hash = st->pgm_hash;
            if (IsSpecialStageBInterceptPs(st->pgm_hash)) {
                ns.flags |= NativeStreamMeta::kSpecialPs;
            }
        }
        const u32 n_srvs = static_cast<u32>(st->images.size());
        const u32 n_smps = static_cast<u32>(st->samplers.size());
        total_d += static_cast<u32>(st->buffers.size()) + n_srvs + n_smps;
        if (st->uses_dma || n_srvs > NativeStreamMeta::kMaxNativeStageImages ||
            n_smps > 16u || st->buffers.size() > Shader::NUM_BUFFERS) {
            if (eligible) {
                eligible = false;
                rej = static_cast<u8>(NativeStageAReject::StageMeta);
            }
            continue;
        }
        bool need_flat = (n_srvs != 0u || n_smps != 0u);
        u32 b_contig = 0u;
        for (u32 b = 0; b < st->buffers.size(); ++b) {
            const auto& bdesc = st->buffers[b];
            if (bdesc.is_written) {
                if (eligible) {
                    eligible = false;
                    rej = static_cast<u8>(NativeStageAReject::SpecialBuf);
                }
                break;
            }
            if (bdesc.IsSpecial()) {
                if (bdesc.buffer_type == Shader::BufferType::Flatbuf) {
                    need_flat = true;
                } else if (bdesc.buffer_type != Shader::BufferType::ClipPlanes &&
                           bdesc.buffer_type != Shader::BufferType::BdaPagetable &&
                           bdesc.buffer_type != Shader::BufferType::FaultBuffer) {
                    if (eligible) {
                        eligible = false;
                        rej = static_cast<u8>(NativeStageAReject::SpecialBuf);
                    }
                    break;
                }
            } else {
                need_flat = true;
                const auto& bsf = bdesc.sharp_fetch;
                if (b < 32u && bdesc.post_op == Shader::SharpFetchPostOp::None &&
                    bsf.load_mask == 0xFu && bsf.offsets[0] != Shader::UNKNOWN_LOCATION &&
                    bsf.offsets[1] == bsf.offsets[0] + 1u &&
                    bsf.offsets[2] == bsf.offsets[0] + 2u &&
                    bsf.offsets[3] == bsf.offsets[0] + 3u) {
                    b_contig |= (1u << b);
                }
            }
        }
        ns.buf_contig_mask[slot] = b_contig;
        if (need_flat) {
            ns.need_flat_mask |= static_cast<u8>(1u << slot);
        }
        u32 contig_mask = 0u;
        for (u32 i = 0; i < n_srvs; ++i) {
            const auto& idesc = st->images[i];
            const auto& sf = idesc.sharp_fetch;
            bool any_unknown = false;
            for (u32 k = 0; k < 8u; ++k) {
                if (sf.offsets[k] == Shader::UNKNOWN_LOCATION) {
                    any_unknown = true;
                    break;
                }
            }
            if (idesc.is_written ||
                idesc.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
                idesc.is_r128 || idesc.post_op != Shader::SharpFetchPostOp::None ||
                sf.load_mask != 0xFFu || any_unknown) {
                if (eligible) {
                    eligible = false;
                    rej = static_cast<u8>(NativeStageAReject::SrvMeta);
                }
                break;
            }
            const u32 o0 = sf.offsets[0];
            if (sf.offsets[1] == o0 + 1u && sf.offsets[2] == o0 + 2u &&
                sf.offsets[3] == o0 + 3u && sf.offsets[4] == o0 + 4u &&
                sf.offsets[5] == o0 + 5u && sf.offsets[6] == o0 + 6u &&
                sf.offsets[7] == o0 + 7u) {
                contig_mask |= (1u << i);
            }
        }
        ns.img_contig_mask[slot] = contig_mask;
        u16 s_contig = 0u;
        for (u32 s = 0; s < n_smps; ++s) {
            const auto& sdesc = st->samplers[s];
            const auto& sf = sdesc.sharp_fetch;
            if (sdesc.post_op != Shader::SharpFetchPostOp::None || sf.load_mask != 0xFu ||
                sf.offsets[3] == Shader::UNKNOWN_LOCATION) {
                raw_smp_ok = false;
            } else if (s < 16u && sf.offsets[0] != Shader::UNKNOWN_LOCATION &&
                       sf.offsets[1] == sf.offsets[0] + 1u &&
                       sf.offsets[2] == sf.offsets[0] + 2u &&
                       sf.offsets[3] == sf.offsets[0] + 3u) {
                s_contig |= static_cast<u16>(1u << s);
            }
        }
        ns.smp_contig_mask[slot] = s_contig;
        ns.smp_cube_clamp_mask[slot] = StagePureCubeSamplerMask(st->sw_stage);
    }
    ns.total_desc = static_cast<u16>(total_d);
    ns.reject_reason = rej;
    if (eligible) {
        ns.flags |= NativeStreamMeta::kEligible;
    }
    if (raw_smp_ok) {
        ns.flags |= NativeStreamMeta::kRawSmpOk;
    }
    // Precompute Stage-A culler/batcher eligibility bits once per pipeline so `Rasterizer::Draw`
    // skips non-matching cullers & their `BB_SECTION` timers in a single bit-test.
    const Shader::Info* st_vs = stages[u32(Shader::SwStage::Vertex)];
    const Shader::Info* st_ps = stages[u32(Shader::SwStage::Fragment)];
    const Shader::Info* st_gs = stages[u32(Shader::SwStage::Geometry)];
    const Shader::Info* st_hs = stages[u32(Shader::SwStage::TessellationControl)];
    const Shader::Info* st_ds = stages[u32(Shader::SwStage::TessellationEval)];
    const bool ps_ltb_safe =
        st_ps && LightTileBatcher::IsBatchedLightAccPsHash(st_ps->pgm_hash) &&
        (ps_native_replaced ||
         Shader::Backend::SPIRV::IsSpvPatchedLightAccPsHash(st_ps->pgm_hash));
    if (st_vs && st_ps && !st_gs && !st_hs && !st_ds &&
        st_vs->pgm_hash == 0x000000008747a367ULL && !st_vs->uses_dma && !st_ps->uses_dma &&
        vs_native_replaced && ps_ltb_safe && (key.mrt_mask & 0xFFu) != 0u) {
        ns.flags |= NativeStreamMeta::kCullLight;
    }
    if (st_ps && (st_ps->pgm_hash == 0x00000000749e4f9eULL ||
                  st_ps->pgm_hash == 0x00000000b25e4faeULL ||
                  st_ps->pgm_hash == 0x0000000034bc187cULL)) {
        ns.flags |= NativeStreamMeta::kCullVel;
    }
    if (st_vs && !st_gs &&
        (st_vs->pgm_hash == 0x0000000024042a9bULL ||
         st_vs->pgm_hash == 0x00000000e94b5b06ULL ||
         st_vs->pgm_hash == 0x00000000a400228bULL ||
         st_vs->pgm_hash == 0x000000004cd21a0fULL ||
         st_vs->pgm_hash == 0x0000000041ae600fULL)) {
        ns.flags |= NativeStreamMeta::kCullVfx;
    }
}

template <typename Attribute, typename Binding>
void GraphicsPipeline::GetVertexInputs(
    VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<Gcn::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1,
    std::span<const Gcn::Buffer> sharps) const {
    using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
    if (!fetch_shader || fetch_shader->attributes.empty()) {
        return;
    }
    const auto& vs_info = GetStage(Shader::SwStage::Vertex);
    const bool given = sharps.size() == fetch_shader->attributes.size();
    for (u32 index = 0; const auto& attrib : fetch_shader->attributes) {
        const auto step_rate = attrib.GetStepRate();
        const auto raw_buffer = given ? sharps[index] : attrib.GetSharp(vs_info);
        ++index;
        const bool is_null = Shader::Gcn::IsNullVertexInput(raw_buffer);
        const auto input_fmt = Shader::Gcn::GetVertexInputFormat(raw_buffer, is_null);
        const auto buffer = is_null ? Gcn::Buffer{} : raw_buffer;
        // An impossible format is a V# read while the game rewrote it (seen with BBSC on,
        // 2026-10-14: data format 9 with number format 7): a float format for this draw instead
        // of ending the session.
        vk::Format format = GcnToVk::TrySurfaceFormat(input_fmt.data_format, input_fmt.num_format);
        if (format == vk::Format::eUndefined) {
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
                LOG_WARNING(Render_Vulkan, "vertex attribute {} with data format {} and number "
                            "format {}: read as 32-bit floats", attrib.semantic,
                            u32(input_fmt.data_format), u32(input_fmt.num_format));
            }
            format = vk::Format::eR32G32B32A32Sfloat;
        }
        attributes.push_back(Attribute{
            .location = attrib.semantic,
            .binding = attrib.semantic,
            .format = format,
            .offset = 0,
        });
        bindings.push_back(Binding{
            .binding = attrib.semantic,
            .stride = input_fmt.stride,
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
        });
        const u32 divisor = step_rate == InstanceIdType::OverStepRate0   ? step_rate_0
                            : step_rate == InstanceIdType::OverStepRate1 ? step_rate_1
                                                                         : 1;
        if constexpr (std::is_same_v<Binding, vk::VertexInputBindingDescription2EXT>) {
            bindings.back().divisor = divisor;
        } else if (step_rate != InstanceIdType::None) {
            divisors.push_back({.binding = attrib.semantic, .divisor = divisor});
        }
        guest_buffers.emplace_back(buffer);
    }
}

template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription>&,
    VertexInputs<vk::VertexInputBindingDescription>&,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>&, VertexInputs<Gcn::Buffer>&, u32,
    u32, std::span<const Gcn::Buffer>) const;
template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription2EXT>&,
    VertexInputs<vk::VertexInputBindingDescription2EXT>&,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>&, VertexInputs<Gcn::Buffer>&, u32,
    u32, std::span<const Gcn::Buffer>) const;

} // namespace Vulkan
