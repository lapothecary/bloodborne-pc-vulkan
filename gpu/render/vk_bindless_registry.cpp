// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_bindless_registry.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "buffers/buffer.h"
#include "common/logging/log.h"
#include "render/scheduler.h"
#include "vulkan/instance.h"

namespace Vulkan {

namespace {

constexpr std::array<std::array<u8, 4>, kBindlessReservedTextureSlots> kFallbackTexels = {{
    {255u, 255u, 255u, 255u}, // 0: White albedo
    {128u, 128u, 255u, 255u}, // 1: Flat tangent normal (0.5, 0.5, 1.0)
    {0u, 0u, 0u, 0u},         // 2: Black / zero mask / zero emissive
    {128u, 128u, 128u, 255u}, // 3: Default mid roughness/specular
}};

constexpr std::array<const char*, kBindlessReservedTextureSlots> kFallbackNames = {{
    "BindlessFallbackWhite",
    "BindlessFallbackFlatNormal",
    "BindlessFallbackBlack",
    "BindlessFallbackRoughSpec",
}};

} // namespace

BindlessRegistry::BindlessRegistry(const Instance& instance, Scheduler& scheduler)
    : instance_{instance}, scheduler_{scheduler}, mode_{GetBindlessMode()},
      supported_{instance.IsBindlessSupported()} {
    if (mode_ == BindlessMode::Off) {
        return; // Strictly 0 B VRAM and 0.000 ms CPU
    }
    if (!supported_) {
        LOG_WARNING(Render_Vulkan,
                    "[VkBindlessRegistry] BB_GPU_BINDLESS={} requested but device lacks Vulkan 1.2 "
                    "descriptor indexing (sampled={} samplers={}); falling back to Off",
                    static_cast<u32>(mode_), instance_.MaxBindlessSampledImages(),
                    instance_.MaxBindlessSamplers());
        return;
    }

    if (!InitVulkanResources()) {
        LOG_ERROR(Render_Vulkan,
                  "[VkBindlessRegistry] Failed to initialize Set 2 resources; falling back to Off");
        return;
    }

    last_log_tp_ = std::chrono::steady_clock::now();
    initialized_ = true;
    s_active_instance_.store(this, std::memory_order_release);

    LOG_INFO(Render_Vulkan,
             "[VkBindlessRegistry] Set 2 initialized (mode={} [1=Active,2=DryRunAudit] | "
             "tex_cap={} sampler_cap={} mat_cap={} | low_vram={})",
             static_cast<u32>(mode_), max_textures_, max_samplers_, max_materials_,
             instance_.IsLowVramDevice() ? 1 : 0);
}

BindlessRegistry::~BindlessRegistry() {
    BindlessRegistry* expected = this;
    s_active_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    if (initialized_) {
        LogAuditSummary("shutdown");
    }

    std::scoped_lock lk{mutex_};
    initialized_ = false;
    sampler_key_handles_.clear();
    guest_addr_to_tex_slot_.clear();
    material_staging_.reset();
    material_ssbo_.reset();
    fallback_init_staging_.reset();
    fallback_sampler_.reset();
    for (auto& v : fallback_views_) {
        v.reset();
    }
    for (auto& img : fallback_images_) {
        img.Destroy();
    }
    descriptor_pool_.reset();
    set_layout_.reset();
}

bool BindlessRegistry::InitVulkanResources() {
    const vk::Device dev = instance_.GetDevice();
    const bool low_vram = instance_.IsLowVramDevice();

    const u32 target_tex = low_vram ? kBindlessMaxTexturesLowVram : kBindlessMaxTexturesDefault;
    max_textures_ = std::min(target_tex, instance_.MaxBindlessSampledImages());
    max_samplers_ = std::min(kBindlessMaxSamplersDefault, instance_.MaxBindlessSamplers());
    max_materials_ = low_vram ? kBindlessMaxMaterialsLowVram : kBindlessMaxMaterialsDefault;

    if (max_textures_ <= kBindlessReservedTextureSlots ||
        max_samplers_ <= kBindlessReservedSamplerSlots) {
        return false;
    }

    tex_alloc_.Reset(max_textures_, kBindlessReservedTextureSlots);
    sampler_table_.Reset(max_samplers_, kBindlessReservedSamplerSlots);
    material_table_.Reset(max_materials_);

    // 1. Set 2 DescriptorSetLayout (binding 0: texture2D[], binding 1: sampler[], binding 2: SSBO)
    constexpr vk::ShaderStageFlags kBindlessStages = vk::ShaderStageFlagBits::eVertex |
                                                     vk::ShaderStageFlagBits::eFragment |
                                                     vk::ShaderStageFlagBits::eCompute;
    const std::array<vk::DescriptorSetLayoutBinding, 3> bindings = {{
        {
            .binding = kBindlessBindingTextures,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = max_textures_,
            .stageFlags = kBindlessStages,
        },
        {
            .binding = kBindlessBindingSamplers,
            .descriptorType = vk::DescriptorType::eSampler,
            .descriptorCount = max_samplers_,
            .stageFlags = kBindlessStages,
        },
        {
            .binding = kBindlessBindingMaterials,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1u,
            .stageFlags = kBindlessStages,
        },
    }};

    vk::DescriptorBindingFlags array_flags =
        vk::DescriptorBindingFlagBits::eUpdateAfterBind |
        vk::DescriptorBindingFlagBits::ePartiallyBound;
    if (instance_.IsBindlessUpdateUnusedWhilePendingSupported()) {
        array_flags |= vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending;
    }
    const std::array<vk::DescriptorBindingFlags, 3> binding_flags = {
        array_flags,
        array_flags,
        vk::DescriptorBindingFlags{},
    };
    const vk::DescriptorSetLayoutBindingFlagsCreateInfo flags_ci{
        .bindingCount = static_cast<u32>(binding_flags.size()),
        .pBindingFlags = binding_flags.data(),
    };
    const vk::DescriptorSetLayoutCreateInfo layout_ci{
        .pNext = &flags_ci,
        .flags = vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    auto [layout_res, layout] = dev.createDescriptorSetLayoutUnique(layout_ci);
    if (layout_res != vk::Result::eSuccess) {
        return false;
    }
    set_layout_ = std::move(layout);
    Vulkan::SetObjectName(dev, *set_layout_, "BindlessSet2Layout");

    // 2. DescriptorPool + Set 2 allocation
    const std::array<vk::DescriptorPoolSize, 3> pool_sizes = {{
        {vk::DescriptorType::eSampledImage, max_textures_},
        {vk::DescriptorType::eSampler, max_samplers_},
        {vk::DescriptorType::eStorageBuffer, 1u},
    }};
    const vk::DescriptorPoolCreateInfo pool_ci{
        .flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind,
        .maxSets = 1u,
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    };
    auto [pool_res, pool] = dev.createDescriptorPoolUnique(pool_ci);
    if (pool_res != vk::Result::eSuccess) {
        return false;
    }
    descriptor_pool_ = std::move(pool);

    const vk::DescriptorSetLayout raw_layout = *set_layout_;
    const vk::DescriptorSetAllocateInfo alloc_ci{
        .descriptorPool = *descriptor_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &raw_layout,
    };
    auto [alloc_res, sets] = dev.allocateDescriptorSets(alloc_ci);
    if (alloc_res != vk::Result::eSuccess || sets.empty()) {
        return false;
    }
    set2_ = sets[0];
    Vulkan::SetObjectName(dev, set2_, "BindlessSet2");

    // 3. Immutable 1x1 fallback images + views (slots 0..3)
    const VmaAllocator allocator = instance_.GetAllocator();
    const vk::ImageCreateInfo img_ci{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        fallback_images_[i] = VideoCore::HostImage{dev, allocator};
        fallback_images_[i].Create(img_ci);
        Vulkan::SetObjectName(dev, fallback_images_[i].image, "{}", kFallbackNames[i]);

        const vk::ImageViewCreateInfo view_ci{
            .image = fallback_images_[i].image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0u,
                    .levelCount = 1u,
                    .baseArrayLayer = 0u,
                    .layerCount = 1u,
                },
        };
        auto [vres, view] = dev.createImageViewUnique(view_ci);
        if (vres != vk::Result::eSuccess) {
            return false;
        }
        fallback_views_[i] = std::move(view);
        Vulkan::SetObjectName(dev, *fallback_views_[i], "{}View", kFallbackNames[i]);
    }

    // 4. Default fallback sampler (slot 0)
    const bool aniso = instance_.IsAnisotropicFilteringSupported();
    const vk::SamplerCreateInfo smp_ci{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eRepeat,
        .addressModeV = vk::SamplerAddressMode::eRepeat,
        .addressModeW = vk::SamplerAddressMode::eRepeat,
        .anisotropyEnable = aniso,
        .maxAnisotropy = aniso ? std::min(16.0f, instance_.MaxSamplerAnisotropy()) : 1.0f,
        .minLod = 0.0f,
        .maxLod = VK_LOD_CLAMP_NONE,
        .borderColor = vk::BorderColor::eFloatOpaqueBlack,
    };
    auto [sres, smp] = dev.createSamplerUnique(smp_ci);
    if (sres != vk::Result::eSuccess) {
        return false;
    }
    fallback_sampler_ = std::move(smp);
    Vulkan::SetObjectName(dev, *fallback_sampler_, "BindlessFallbackSampler0");

    // 5. GpuMaterialTable SSBO (DeviceLocal + HostUncached staging for dirty uploads)
    const u64 mat_bytes = static_cast<u64>(max_materials_) * sizeof(GpuMaterialEntry);
    material_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance_, 0, mat_bytes, VideoCore::MemoryType::DeviceLocal, "BindlessMaterialTableSSBO");
    material_staging_ = std::make_unique<VideoCore::Buffer>(
        instance_, 0, mat_bytes, VideoCore::MemoryType::HostUncached,
        "BindlessMaterialTableStaging");

    // 6. Write immutable fallback slots [0..3], sampler [0], and material SSBO [binding 2]
    std::array<vk::DescriptorImageInfo, kBindlessReservedTextureSlots> fb_infos{};
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        fb_infos[i] = vk::DescriptorImageInfo{
            .imageView = *fallback_views_[i],
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
    }
    const vk::DescriptorImageInfo smp0_info{
        .sampler = *fallback_sampler_,
    };
    const vk::DescriptorBufferInfo mat_buf_info{
        .buffer = material_ssbo_->Handle(),
        .offset = 0u,
        .range = mat_bytes,
    };
    const std::array<vk::WriteDescriptorSet, 3> init_writes = {{
        {
            .dstSet = set2_,
            .dstBinding = kBindlessBindingTextures,
            .dstArrayElement = 0u,
            .descriptorCount = kBindlessReservedTextureSlots,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = fb_infos.data(),
        },
        {
            .dstSet = set2_,
            .dstBinding = kBindlessBindingSamplers,
            .dstArrayElement = kBindlessSamplerFallbackDefault,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &smp0_info,
        },
        {
            .dstSet = set2_,
            .dstBinding = kBindlessBindingMaterials,
            .dstArrayElement = 0u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &mat_buf_info,
        },
    }};
    dev.updateDescriptorSets(init_writes, {});
    return true;
}

void BindlessRegistry::RecordFallbackTextureInit() {
    if (fallback_textures_uploaded_) {
        return;
    }
    fallback_textures_uploaded_ = true;

    constexpr u64 kStride = 16u;
    fallback_init_staging_ = std::make_unique<VideoCore::Buffer>(
        instance_, 0, kStride * kBindlessReservedTextureSlots, VideoCore::MemoryType::HostUncached,
        "BindlessFallbackTexInit");
    u8* dst = fallback_init_staging_->mapped_data.data();
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        std::memcpy(dst + i * kStride, kFallbackTexels[i].data(), 4u);
    }
    fallback_init_staging_->Flush(0u, kStride * kBindlessReservedTextureSlots);

    std::array<vk::Image, kBindlessReservedTextureSlots> imgs{};
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        imgs[i] = fallback_images_[i].image;
    }
    const vk::Buffer src_buf = fallback_init_staging_->Handle();

    scheduler_.EndRendering();
    scheduler_.Record([imgs, src_buf](vk::CommandBuffer cmdbuf) {
        std::array<vk::ImageMemoryBarrier2, kBindlessReservedTextureSlots> to_dst{};
        for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
            to_dst[i] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eNone,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = imgs[i],
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = static_cast<u32>(to_dst.size()),
            .pImageMemoryBarriers = to_dst.data(),
        });

        for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
            const vk::BufferImageCopy region{
                .bufferOffset = static_cast<vk::DeviceSize>(i) * kStride,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                .imageExtent = {1u, 1u, 1u},
            };
            cmdbuf.copyBufferToImage(src_buf, imgs[i], vk::ImageLayout::eTransferDstOptimal, 1u,
                                     &region);
        }

        std::array<vk::ImageMemoryBarrier2, kBindlessReservedTextureSlots> to_read{};
        for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
            to_read[i] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = imgs[i],
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = static_cast<u32>(to_read.size()),
            .pImageMemoryBarriers = to_read.data(),
        });
    });
    fallback_init_tick_ = scheduler_.CurrentTick();
}

void BindlessRegistry::WriteTextureDescriptorLocked(u32 slot, vk::ImageView view) noexcept {
    const vk::DescriptorImageInfo info{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    const vk::WriteDescriptorSet write{
        .dstSet = set2_,
        .dstBinding = kBindlessBindingTextures,
        .dstArrayElement = slot,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eSampledImage,
        .pImageInfo = &info,
    };
    instance_.GetDevice().updateDescriptorSets(1u, &write, 0u, nullptr);
}

void BindlessRegistry::WriteSamplerDescriptorLocked(u32 slot, vk::Sampler sampler) noexcept {
    const vk::DescriptorImageInfo info{
        .sampler = sampler,
    };
    const vk::WriteDescriptorSet write{
        .dstSet = set2_,
        .dstBinding = kBindlessBindingSamplers,
        .dstArrayElement = slot,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eSampler,
        .pImageInfo = &info,
    };
    instance_.GetDevice().updateDescriptorSets(1u, &write, 0u, nullptr);
}

u32 BindlessRegistry::RegisterSampledImageViewGlobal(vk::ImageView view,
                                                     VAddr guest_addr) noexcept {
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst || !view) {
        return kInvalidBindlessSlot;
    }
    return inst->RegisterSampledImageView(view, guest_addr);
}

void BindlessRegistry::UnregisterSampledImageViewGlobal(u32 slot, VAddr guest_addr) noexcept {
    if (slot == kInvalidBindlessSlot) {
        return;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return;
    }
    inst->UnregisterSampledImageView(slot, guest_addr);
}

u32 BindlessRegistry::RegisterSamplerGlobal(u64 sampler_key, vk::Sampler sampler) noexcept {
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst || !sampler) {
        return kInvalidBindlessSlot;
    }
    return inst->RegisterSampler(sampler_key, sampler);
}

void BindlessRegistry::UnregisterSamplerGlobal(u64 sampler_key, vk::Sampler sampler) noexcept {
    if (!sampler) {
        return;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return;
    }
    inst->UnregisterSampler(sampler_key, sampler);
}

u32 BindlessRegistry::RegisterSampledImageView(vk::ImageView view, VAddr guest_addr) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return kInvalidBindlessSlot;
    }
    const u32 slot = tex_alloc_.Allocate();
    if (slot == kInvalidBindlessSlot) {
        return kInvalidBindlessSlot;
    }
    WriteTextureDescriptorLocked(slot, view);
    if (guest_addr != 0u) {
        guest_addr_to_tex_slot_[guest_addr] = slot;
    }
    return slot;
}

void BindlessRegistry::UnregisterSampledImageView(u32 slot, VAddr guest_addr) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    if (guest_addr != 0u) {
        auto it = guest_addr_to_tex_slot_.find(guest_addr);
        if (it != guest_addr_to_tex_slot_.end() && it->second == slot) {
            guest_addr_to_tex_slot_.erase(it);
        }
    }
    const u64 retire_tick = scheduler_.CurrentTick();
    if (tex_alloc_.Retire(slot, retire_tick)) {
        // Immediately overwrite with immutable fallback slot 0 so no live descriptor references
        // the VkImageView that is about to be destroyed.
        WriteTextureDescriptorLocked(slot, *fallback_views_[kBindlessTexFallbackWhite]);
    }
}

u32 BindlessRegistry::RegisterSampler(u64 sampler_key, vk::Sampler sampler) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return kInvalidBindlessSlot;
    }
    bool newly_allocated = false;
    const u32 slot = sampler_table_.Acquire(sampler_key, newly_allocated);
    if (slot == kInvalidBindlessSlot) {
        return kInvalidBindlessSlot;
    }
    auto& handles = sampler_key_handles_[sampler_key];
    handles.live.push_back(sampler);
    if (newly_allocated || !handles.bound) {
        handles.bound = sampler;
        WriteSamplerDescriptorLocked(slot, sampler);
    }
    return slot;
}

void BindlessRegistry::UnregisterSampler(u64 sampler_key, vk::Sampler sampler) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    u32 retired_slot = kInvalidBindlessSlot;
    const u64 retire_tick = scheduler_.CurrentTick();
    const bool retired = sampler_table_.Release(sampler_key, retire_tick, retired_slot);

    auto hit = sampler_key_handles_.find(sampler_key);
    if (retired) {
        if (hit != sampler_key_handles_.end()) {
            sampler_key_handles_.erase(hit);
        }
        if (retired_slot != kInvalidBindlessSlot) {
            WriteSamplerDescriptorLocked(retired_slot, *fallback_sampler_);
        }
        return;
    }

    // Another VideoCore::Sampler still shares this deduplicated slot: ensure the descriptor
    // points to a live handle if the destroyed one was currently bound.
    if (hit != sampler_key_handles_.end()) {
        auto& live = hit->second.live;
        auto rm = std::find(live.begin(), live.end(), sampler);
        if (rm != live.end()) {
            live.erase(rm);
        }
        if (hit->second.bound == sampler) {
            const u32 live_slot = sampler_table_.FindSlot(sampler_key);
            if (!live.empty() && live_slot != kInvalidBindlessSlot) {
                hit->second.bound = live.front();
                WriteSamplerDescriptorLocked(live_slot, hit->second.bound);
            } else if (live_slot != kInvalidBindlessSlot) {
                hit->second.bound = vk::Sampler{};
                WriteSamplerDescriptorLocked(live_slot, *fallback_sampler_);
            }
        }
    }
}

u32 BindlessRegistry::LookupTextureSlotByGuestAddr(VAddr guest_addr) const noexcept {
    if (guest_addr == 0u) {
        return kInvalidBindlessSlot;
    }
    std::scoped_lock lk{mutex_};
    auto it = guest_addr_to_tex_slot_.find(guest_addr);
    return (it != guest_addr_to_tex_slot_.end()) ? it->second : kInvalidBindlessSlot;
}

u32 BindlessRegistry::InternMaterial(const GpuMaterialEntry& entry) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return kBindlessDefaultMaterialSlot;
    }
    return material_table_.Intern(entry);
}

void BindlessRegistry::NoteGbufSubmeshAudit(GbufPsoBucket bucket,
                                            GbufFallbackReason fb_reason) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    gbuf_audit_.NoteSubmesh(bucket, fb_reason);
}

void BindlessRegistry::NoteGbufFallbackSubmeshes(u32 count,
                                                 GbufFallbackReason fb_reason) noexcept {
    if (count == 0u) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        gbuf_audit_.NoteSubmesh(GbufPsoBucket::Fallback, fb_reason);
    }
}

void BindlessRegistry::FlushDirtyMaterials() {
    u64 byte_off = 0u;
    u64 byte_len = 0u;
    {
        std::scoped_lock lk{mutex_};
        u32 first = 0u;
        u32 count = 0u;
        if (!material_table_.ConsumeDirtyRange(first, count) || count == 0u) {
            return;
        }
        byte_off = static_cast<u64>(first) * sizeof(GpuMaterialEntry);
        byte_len = static_cast<u64>(count) * sizeof(GpuMaterialEntry);
        u8* staging = material_staging_->mapped_data.data();
        std::memcpy(staging + byte_off, material_table_.Entries().data() + first, byte_len);
        material_staging_->Flush(byte_off, byte_len);
    }

    const vk::Buffer src = material_staging_->Handle();
    const vk::Buffer dst = material_ssbo_->Handle();
    const vk::BufferCopy region{byte_off, byte_off, byte_len};

    scheduler_.EndRendering();
    scheduler_.Record([src, dst, region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src, dst, 1u, &region);
        const vk::MemoryBarrier2 mb{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb,
        });
    });
}

void BindlessRegistry::ProcessFrameMaintenance() {
    if (!IsAvailable()) {
        return;
    }

    if (!fallback_textures_uploaded_) {
        RecordFallbackTextureInit();
    } else if (fallback_init_staging_ && fallback_init_tick_ != 0u &&
               scheduler_.IsFree(fallback_init_tick_)) {
        fallback_init_staging_.reset();
        fallback_init_tick_ = 0u;
    }

    bool should_log = false;
    {
        std::scoped_lock lk{mutex_};
        auto is_free = [this](u64 retire_tick) { return scheduler_.IsFree(retire_tick); };
        tex_alloc_.ReclaimCompletedIf(is_free);
        sampler_table_.ReclaimCompletedIf(is_free);

        const auto now = std::chrono::steady_clock::now();
        if (now - last_log_tp_ >= std::chrono::seconds(5)) {
            last_log_tp_ = now;
            should_log = true;
        }
    }

    FlushDirtyMaterials();

    if (should_log) {
        LogAuditSummary("5s");
    }
}

vk::Buffer BindlessRegistry::MaterialBuffer() const noexcept {
    return material_ssbo_ ? material_ssbo_->Handle() : vk::Buffer{};
}

BindlessRegistrySnapshot BindlessRegistry::SnapshotStats() const noexcept {
    BindlessRegistrySnapshot s{};
    std::scoped_lock lk{mutex_};
    s.tex_live = tex_alloc_.LiveCount();
    s.tex_cap = tex_alloc_.Capacity();
    s.tex_quarantined = tex_alloc_.QuarantinedCount();
    s.tex_reclaimed = tex_alloc_.TotalReclaimed();
    s.sampler_live = sampler_table_.LiveCount();
    s.sampler_cap = sampler_table_.Capacity();
    s.sampler_dedup_hits = sampler_table_.DedupHits();
    s.sampler_quarantined = sampler_table_.QuarantinedCount();
    s.sampler_reclaimed = sampler_table_.TotalReclaimed();
    s.material_count = material_table_.Count();
    s.material_cap = material_table_.Capacity();
    s.material_dedup_hits = material_table_.DedupHits();
    s.gbuf_audit = gbuf_audit_;
    return s;
}

void BindlessRegistry::LogAuditSummary(const char* reason) const {
    const auto s = SnapshotStats();
    const auto& b = s.gbuf_audit.bucket_submeshes;
    const auto& fb = s.gbuf_audit.fallback_reasons;
    const u64 covered = s.gbuf_audit.CoveredSubmeshes();
    const u64 total = s.gbuf_audit.total_static_submeshes;
    const double cov_pct = s.gbuf_audit.CoveragePercent();

    LOG_INFO(Render_Vulkan,
             "[VkBindlessRegistry][{}] tex_slots={}/{} (q={} recl={}) | "
             "sampler_slots={}/{} (dedup={} q={} recl={}) | "
             "materials={}/{} (dedup={}) | "
             "gbuf_static={}/{} ({:.1f}%: 1L={} 2LAlb={} 2LFull={} Cutout={}) | "
             "fb={} (spx={} alpha={} wind={} multiVB={} attrs={} other={})",
             reason ? reason : "periodic", s.tex_live, s.tex_cap, s.tex_quarantined,
             s.tex_reclaimed, s.sampler_live, s.sampler_cap, s.sampler_dedup_hits,
             s.sampler_quarantined, s.sampler_reclaimed, s.material_count, s.material_cap,
             s.material_dedup_hits, covered, total, cov_pct,
             b[static_cast<size_t>(GbufPsoBucket::Opaque1Layer)],
             b[static_cast<size_t>(GbufPsoBucket::Opaque2LayerAlb)],
             b[static_cast<size_t>(GbufPsoBucket::Opaque2LayerFull)],
             b[static_cast<size_t>(GbufPsoBucket::AlphaCutout1L)],
             b[static_cast<size_t>(GbufPsoBucket::Fallback)],
             fb[static_cast<size_t>(GbufFallbackReason::UnsupportedSpx)],
             fb[static_cast<size_t>(GbufFallbackReason::AlphaOrTranslucent)],
             fb[static_cast<size_t>(GbufFallbackReason::WindOrSkin)],
             fb[static_cast<size_t>(GbufFallbackReason::MultiVbStream)],
             fb[static_cast<size_t>(GbufFallbackReason::MissingAttrs)],
             fb[static_cast<size_t>(GbufFallbackReason::Other)]);
}

} // namespace Vulkan
