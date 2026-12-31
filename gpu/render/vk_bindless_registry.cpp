// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_bindless_registry.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "bb_golden_engine.h"
#include "bbport_settings.h"
#include "buffers/buffer.h"
#include "core/memory.h"
#include "gcn/sharps.h"
#include "render/gcn_to_vk.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "shader/info.h"
#include "textures/texture_cache.h"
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

[[nodiscard]] bool IsVkFormatSrgb(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR8Srgb:
    case vk::Format::eR8G8Srgb:
    case vk::Format::eR8G8B8Srgb:
    case vk::Format::eB8G8R8Srgb:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eA8B8G8R8SrgbPack32:
    case vk::Format::eBc1RgbSrgbBlock:
    case vk::Format::eBc1RgbaSrgbBlock:
    case vk::Format::eBc2SrgbBlock:
    case vk::Format::eBc3SrgbBlock:
    case vk::Format::eBc7SrgbBlock:
        return true;
    default:
        return false;
    }
}

std::mutex g_bindless_inst_mutex;
BindlessRegistry* g_bindless_active = nullptr;

} // namespace

BindlessRegistry::MaterialStagingSlot::MaterialStagingSlot() = default;
BindlessRegistry::MaterialStagingSlot::~MaterialStagingSlot() = default;

BindlessRegistry::BindlessRegistry(const Instance& instance, Scheduler& scheduler)
    : instance_{instance}, scheduler_{scheduler}, mode_{GetBindlessMode()},
      supported_{instance.IsBindlessSupported()} {
    if (mode_ == BindlessMode::Off) {
        return; // Strictly 0 B VRAM and 0.000 ms CPU
    }
    if (!supported_) {
        std::fprintf(stderr,
                     "[VkBindlessRegistry] BB_GPU_BINDLESS=%u requested but device lacks Vulkan 1.2 "
                     "descriptor indexing / UpdateUnusedWhilePending (sampled=%u samplers=%u); "
                     "falling back to Off\n",
                     static_cast<u32>(mode_), instance_.MaxBindlessSampledImages(),
                     instance_.MaxBindlessSamplers());
        std::fflush(stderr);
        BbGoldenEngine::DisableGpuGbufMdi();
        return;
    }

    if (!InitVulkanResources()) {
        std::fprintf(stderr,
                     "[VkBindlessRegistry] Failed to initialize Set 2 resources; falling back to Off\n");
        std::fflush(stderr);
        BbGoldenEngine::DisableGpuGbufMdi();
        return;
    }

    last_log_tp_ = std::chrono::steady_clock::now();
    initialized_ = true;
    {
        std::scoped_lock lk{g_bindless_inst_mutex};
        g_bindless_active = this;
    }
    s_active_instance_.store(this, std::memory_order_release);

    std::fprintf(stderr,
                 "[VkBindlessRegistry] Set 2 initialized (mode=%u [1=Active,2=DryRunAudit] | "
                 "tex_cap=%u sampler_cap=%u mat_cap=%u staging_ring=%ux%uB | tight_vram=%d)\n",
                 static_cast<u32>(mode_), max_textures_, max_samplers_, max_materials_,
                 kBindlessStagingRingSlots,
                 static_cast<u32>(staging_slot_capacity_entries_ * sizeof(GpuMaterialEntry)),
                 instance_.IsTightVramDevice() ? 1 : 0);
    std::fflush(stderr);
}

BindlessRegistry::~BindlessRegistry() {
    {
        std::scoped_lock lk{g_bindless_inst_mutex};
        if (g_bindless_active == this) {
            g_bindless_active = nullptr;
        }
    }
    BindlessRegistry* expected = this;
    s_active_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    if (initialized_) {
        LogAuditSummary("shutdown");
    }

    std::scoped_lock lk{mutex_};
    initialized_ = false;
    tex_key_to_mat_subs_.clear();
    pending_materialize_.Clear();
    has_pending_materialize_.store(false, std::memory_order_relaxed);
    slot_alias_keys_.clear();
    diag_pending_state_.clear();
    sem_miss_samples_.clear();
    tex_lookup_.Clear();
    tex_slot_meta_.clear();
    for (auto& s : material_staging_ring_) {
        s.buf.reset();
    }
    material_ssbo_.reset();
    fallback_init_staging_.reset();
    for (auto& s : fallback_samplers_) {
        s.reset();
    }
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
    const bool tight_vram = instance_.IsTightVramDevice();

    const u32 target_tex = tight_vram ? kBindlessMaxTexturesLowVram : kBindlessMaxTexturesDefault;
    max_textures_ = std::min(target_tex, instance_.MaxBindlessSampledImages());
    max_samplers_ = kBindlessReservedSamplerSlots;
    max_materials_ = tight_vram ? kBindlessMaxMaterialsLowVram : kBindlessMaxMaterialsDefault;

    if (max_textures_ <= kBindlessReservedTextureSlots ||
        instance_.MaxBindlessSamplers() < kBindlessReservedSamplerSlots) {
        return false;
    }

    tex_alloc_.Reset(max_textures_, kBindlessReservedTextureSlots);
    tex_slot_meta_.assign(max_textures_, BindlessTexSlotMeta{});
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        tex_slot_meta_[i] = BindlessTexSlotMeta{
            .guest_addr = 0u,
            .width = 1u,
            .height = 1u,
            .vk_format = static_cast<u32>(vk::Format::eR8G8B8A8Unorm),
            .is_srgb = 0u,
            .is_gpu_rt = 0u,
            .lookup_eligible = 0u,
            .live = 1u,
        };
    }
    material_table_.Reset(max_materials_);
    material_staging_tracker_.Reset();

    // 1. Set 2 DescriptorSetLayout (binding 0: texture2D[], binding 1: 4 immutable samplers, binding 2: SSBO)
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

    const vk::DescriptorBindingFlags tex_array_flags =
        vk::DescriptorBindingFlagBits::eUpdateAfterBind |
        vk::DescriptorBindingFlagBits::ePartiallyBound |
        vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending;
    const std::array<vk::DescriptorBindingFlags, 3> binding_flags = {
        tex_array_flags,
        vk::DescriptorBindingFlags{}, // 4 immutable wrap samplers (updated only when GPU idle on AF change)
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

    // 4. Immutable built-in material samplers (slots 0..3: RR, CC, CR, RC — real player AF setting)
    active_aniso_level_ = ResolveBindlessAnisoLevel(
        BbSettings::Get().anisotropic.load(std::memory_order_relaxed),
        instance_.IsAnisotropicFilteringSupported(), instance_.MaxSamplerAnisotropy());
    if (!CreateImmutableSamplers(active_aniso_level_, fallback_samplers_)) {
        return false;
    }

    // 5. GpuMaterialTable SSBO + 4-slot HostUncached staging ring (never overwrites in-flight copies)
    const u64 mat_bytes = static_cast<u64>(max_materials_) * sizeof(GpuMaterialEntry);
    material_ssbo_ = std::make_unique<VideoCore::Buffer>(
        instance_, 0, mat_bytes, VideoCore::MemoryType::DeviceLocal, "BindlessMaterialTableSSBO");
    staging_slot_capacity_entries_ = tight_vram ? 1024u : 2048u; // 128 KiB / 256 KiB per ring slot
    const u64 staging_slot_bytes =
        static_cast<u64>(staging_slot_capacity_entries_) * sizeof(GpuMaterialEntry);
    for (u32 i = 0; i < kBindlessStagingRingSlots; ++i) {
        material_staging_ring_[i].buf = std::make_unique<VideoCore::Buffer>(
            instance_, 0, staging_slot_bytes, VideoCore::MemoryType::HostUncached,
            "BindlessMaterialStagingRing");
    }

    // 6. Write immutable fallback textures [0..3], immutable samplers [0..3], and material SSBO [binding 2]
    std::array<vk::DescriptorImageInfo, kBindlessReservedTextureSlots> fb_infos{};
    for (u32 i = 0; i < kBindlessReservedTextureSlots; ++i) {
        fb_infos[i] = vk::DescriptorImageInfo{
            .imageView = *fallback_views_[i],
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
    }
    std::array<vk::DescriptorImageInfo, kBindlessReservedSamplerSlots> smp_infos{};
    for (u32 i = 0; i < kBindlessReservedSamplerSlots; ++i) {
        smp_infos[i] = vk::DescriptorImageInfo{
            .sampler = *fallback_samplers_[i],
        };
    }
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
            .dstArrayElement = 0u,
            .descriptorCount = kBindlessReservedSamplerSlots,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = smp_infos.data(),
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

bool BindlessRegistry::CreateImmutableSamplers(
    float aniso_level, std::array<vk::UniqueSampler, kBindlessReservedSamplerSlots>& out) {
    const vk::Device dev = instance_.GetDevice();
    const bool aniso_enable = aniso_level > 1.0f;
    static constexpr std::array<std::pair<vk::SamplerAddressMode, vk::SamplerAddressMode>,
                                kBindlessReservedSamplerSlots>
        kWrapModes = {{
            {vk::SamplerAddressMode::eRepeat, vk::SamplerAddressMode::eRepeat},           // 0: RR
            {vk::SamplerAddressMode::eClampToEdge, vk::SamplerAddressMode::eClampToEdge}, // 1: CC
            {vk::SamplerAddressMode::eClampToEdge, vk::SamplerAddressMode::eRepeat},      // 2: CR
            {vk::SamplerAddressMode::eRepeat, vk::SamplerAddressMode::eClampToEdge},      // 3: RC
        }};
    static constexpr std::array<const char*, kBindlessReservedSamplerSlots> kSmpNames = {
        "BindlessSampler0_RepeatRepeat",
        "BindlessSampler1_ClampClamp",
        "BindlessSampler2_ClampRepeat",
        "BindlessSampler3_RepeatClamp",
    };
    for (u32 i = 0; i < kBindlessReservedSamplerSlots; ++i) {
        const vk::SamplerCreateInfo smp_ci{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = kWrapModes[i].first,
            .addressModeV = kWrapModes[i].second,
            .addressModeW = vk::SamplerAddressMode::eRepeat,
            .anisotropyEnable = aniso_enable,
            .maxAnisotropy = aniso_enable ? aniso_level : 1.0f,
            .minLod = 0.0f,
            .maxLod = VK_LOD_CLAMP_NONE,
            .borderColor = vk::BorderColor::eFloatOpaqueBlack,
        };
        auto [sres, smp] = dev.createSamplerUnique(smp_ci);
        if (sres != vk::Result::eSuccess) {
            return false;
        }
        out[i] = std::move(smp);
        Vulkan::SetObjectName(dev, *out[i], "{}", kSmpNames[i]);
    }
    return true;
}

void BindlessRegistry::SyncImmutableSamplersAf() {
    if (!initialized_) {
        return;
    }
    const float desired = ResolveBindlessAnisoLevel(
        BbSettings::Get().anisotropic.load(std::memory_order_relaxed),
        instance_.IsAnisotropicFilteringSupported(), instance_.MaxSamplerAnisotropy());
    std::array<vk::UniqueSampler, kBindlessReservedSamplerSlots> fresh{};
    std::array<vk::UniqueSampler, kBindlessReservedSamplerSlots> old_samplers{};
    (void)TrySyncBindlessAniso(
        syncing_aniso_, active_aniso_level_, desired,
        [&](float aniso) { return CreateImmutableSamplers(aniso, fresh); },
        [&]() {
            // Strictly outside PreSubmitCallback and outside any active RenderPass: wait for GPU
            // idle before rewriting immutable binding 1 slots [0..3] (runs only on live AF change).
            scheduler_.EndRendering();
            scheduler_.Finish();
        },
        [&]() {
            std::array<vk::DescriptorImageInfo, kBindlessReservedSamplerSlots> smp_infos{};
            for (u32 i = 0; i < kBindlessReservedSamplerSlots; ++i) {
                smp_infos[i] = vk::DescriptorImageInfo{.sampler = *fresh[i]};
            }
            const vk::WriteDescriptorSet write{
                .dstSet = set2_,
                .dstBinding = kBindlessBindingSamplers,
                .dstArrayElement = 0u,
                .descriptorCount = kBindlessReservedSamplerSlots,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = smp_infos.data(),
            };
            instance_.GetDevice().updateDescriptorSets(1u, &write, 0u, nullptr);
        },
        [&]() {
            // Swap out old samplers strictly AFTER `scheduler_.Finish()` + `updateDescriptorSets()`
            // so `old_samplers` destroys only once Set 2 no longer references them.
            old_samplers = std::move(fallback_samplers_);
            fallback_samplers_ = std::move(fresh);
        });
}

void BindlessRegistry::EnsureFallbackTexturesUploaded() {
    if (!fallback_textures_uploaded_) {
        RecordFallbackTextureInit();
    } else if (fallback_init_staging_ && fallback_init_tick_ != 0u &&
               scheduler_.IsFree(fallback_init_tick_)) {
        fallback_init_staging_.reset();
        fallback_init_tick_ = 0u;
    }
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

const char* BindlessRegistry::PendingDiagReasonName(PendingDiagReason r) noexcept {
    switch (r) {
    case PendingDiagReason::None: return "none";
    case PendingDiagReason::NotAttempted: return "not_attempted";
    case PendingDiagReason::NoCachedTSharp: return "no_tsharp";
    case PendingDiagReason::EvictedRequeued: return "evicted_requeued";
    case PendingDiagReason::InvalidTSharp: return "invalid_tsharp";
    case PendingDiagReason::InvalidSwizzle: return "invalid_swizzle";
    case PendingDiagReason::UndefinedVkFmt: return "undef_vk_fmt";
    case PendingDiagReason::ZeroGuestDesc: return "zero_guest_desc";
    case PendingDiagReason::UnmappedGpuPages: return "unmapped_gpu_pages";
    case PendingDiagReason::FindImageNull: return "find_image_null";
    case PendingDiagReason::ViewNoBindlessSlot: return "view_no_slot";
    case PendingDiagReason::SlotNotLive: return "slot_not_live";
    }
    return "unknown";
}

void BindlessRegistry::RecordPendingDiagLocked(const BindlessTexLookupKey& key, u32 view_slot,
                                               PendingDiagReason reason, u8 tries) noexcept {
    if (mode_ == BindlessMode::Off) {
        return;
    }
    if (diag_pending_state_.size() < 128u ||
        diag_pending_state_.find(key) != diag_pending_state_.end()) {
        diag_pending_state_[key] = PendingDiagState{view_slot, reason, tries};
    }
}

void BindlessRegistry::RepatchMaterialsForTexKeyLocked(const BindlessTexLookupKey& key,
                                                       u32 active_slot) noexcept {
    // Always record the slot change for external subscribers (per-entity DOL1/DOL2 in
    // `StaticMeshRegistry`) BEFORE early-returning on `tex_key_to_mat_subs_`.
    const bool valid = (active_slot != kInvalidBindlessSlot && active_slot <= 0xFFFFu);
    pending_tex_slot_events_[key] = valid ? active_slot : kInvalidBindlessSlot;
    has_pending_tex_slot_events_.store(true, std::memory_order_release);

    const bool has_ext_sub = (external_tex_sub_refs_.find(key) != external_tex_sub_refs_.end());
    auto it = tex_key_to_mat_subs_.find(key);
    if (it == tex_key_to_mat_subs_.end()) {
        if (!valid && has_ext_sub) {
            if (pending_materialize_.HasCachedTSharp(key)) {
                if (pending_materialize_.Enqueue(key)) {
                    has_pending_materialize_.store(true, std::memory_order_release);
                }
            } else {
                retired_ext_tex_keys_.insert(key);
                has_retired_ext_tex_keys_.store(true, std::memory_order_release);
            }
        }
        return;
    }
    bool any_became_pending = false;
    for (auto& sub : it->second) {
        if (!material_table_.IsLive(sub.mat_id)) {
            continue;
        }
        const u16 dst_slot = valid ? static_cast<u16>(active_slot)
                                   : DefaultFallbackTexSlotForIndex(sub.tex_idx);
        material_table_.PatchTexSlot(sub.mat_id, sub.tex_idx, dst_slot);
        has_dirty_materials_.store(true, std::memory_order_release);
        if (valid && sub.is_resolved == 0u) {
            sub.is_resolved = 1u;
            ++stat_mat_tex_resolved_;
            if (stat_mat_tex_pending_ > 0u) {
                --stat_mat_tex_pending_;
            }
        } else if (!valid && sub.is_resolved != 0u) {
            sub.is_resolved = 0u;
            if (stat_mat_tex_resolved_ > 0u) {
                --stat_mat_tex_resolved_;
            }
            ++stat_mat_tex_pending_;
            any_became_pending = true;
        }
    }
    if (valid) {
        if (!diag_pending_state_.empty()) {
            diag_pending_state_.erase(key);
        }
    } else if (any_became_pending || has_ext_sub) {
        // Re-enqueue ONLY if a cached T# still exists for `key`: when `RetireRange` already freed
        // the guest block, `NoteGuestTextureRangeRetired` erased the T# so freed memory never
        // resurrects as a ghost texture.
        const bool has_tsharp = pending_materialize_.HasCachedTSharp(key);
        if (has_tsharp && pending_materialize_.Enqueue(key)) {
            has_pending_materialize_.store(true, std::memory_order_release);
        }
        if (!has_tsharp && any_became_pending) {
            bool any_mat_marked = false;
            for (const auto& sub : it->second) {
                if (material_table_.IsLive(sub.mat_id)) {
                    retired_mat_ids_.insert(sub.mat_id);
                    retired_skin_mat_ids_.insert(sub.mat_id);
                    any_mat_marked = true;
                }
            }
            if (any_mat_marked) {
                has_retired_mat_ids_.store(true, std::memory_order_release);
                has_retired_skin_mat_ids_.store(true, std::memory_order_release);
            }
        }
        if (!has_tsharp && has_ext_sub) {
            retired_ext_tex_keys_.insert(key);
            has_retired_ext_tex_keys_.store(true, std::memory_order_release);
        }
        RecordPendingDiagLocked(
            key, kInvalidBindlessSlot,
            has_tsharp ? PendingDiagReason::EvictedRequeued : PendingDiagReason::NoCachedTSharp,
            0u);
    }
}

u32 BindlessRegistry::RegisterSampledImageViewGlobal(vk::ImageView view, VAddr guest_addr,
                                                     bool is_srgb, bool lookup_eligible,
                                                     u8 lookup_priority, u32 width, u32 height,
                                                     u32 vk_format, bool is_gpu_rt) noexcept {
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst || !view) {
        return kInvalidBindlessSlot;
    }
    return inst->RegisterSampledImageView(view, guest_addr, is_srgb, lookup_eligible,
                                          lookup_priority, width, height, vk_format, is_gpu_rt);
}

bool BindlessRegistry::PromoteSlotFromGpuRtGlobal(u32 slot, VAddr guest_addr, bool is_srgb,
                                                  u8 lookup_priority) noexcept {
    if (slot == kInvalidBindlessSlot || guest_addr == 0u) {
        return false;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return false;
    }
    return inst->PromoteSlotFromGpuRt(slot, guest_addr, is_srgb, lookup_priority);
}

void BindlessRegistry::UnregisterSampledImageViewGlobal(u32 slot, VAddr guest_addr,
                                                        bool is_srgb) noexcept {
    if (slot == kInvalidBindlessSlot) {
        return;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return;
    }
    inst->UnregisterSampledImageView(slot, guest_addr, is_srgb);
}

bool BindlessRegistry::IsGuestAddrSubscribedGlobal(VAddr guest_addr) noexcept {
    if (guest_addr == 0u) {
        return false;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return false;
    }
    return inst->IsGuestAddrSubscribed(guest_addr);
}

void BindlessRegistry::NoteGuestTextureRangeRetiredGlobal(VAddr addr, u64 size) noexcept {
    if (addr == 0u || size == 0u) {
        return;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return;
    }
    inst->NoteGuestTextureRangeRetired(addr, size);
}

bool BindlessRegistry::IsGuestAddrSubscribed(VAddr guest_addr) const noexcept {
    if (guest_addr == 0u) {
        return false;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return false;
    }
    const BindlessTexLookupKey k_unorm{guest_addr, false};
    const BindlessTexLookupKey k_srgb{guest_addr, true};
    return tex_key_to_mat_subs_.find(k_unorm) != tex_key_to_mat_subs_.end() ||
           tex_key_to_mat_subs_.find(k_srgb) != tex_key_to_mat_subs_.end() ||
           external_tex_sub_refs_.find(k_unorm) != external_tex_sub_refs_.end() ||
           external_tex_sub_refs_.find(k_srgb) != external_tex_sub_refs_.end();
}

void BindlessRegistry::NoteGuestTextureRangeRetired(VAddr addr, u64 size) noexcept {
    if (addr == 0u || size == 0u) {
        return;
    }
    const u64 end = (UINT64_MAX - addr < size) ? UINT64_MAX : (addr + size);
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    (void)pending_materialize_.EraseRange(addr, size);
    if (pending_materialize_.Empty()) {
        has_pending_materialize_.store(false, std::memory_order_release);
    }
    if (!diag_pending_state_.empty()) {
        for (auto it = diag_pending_state_.begin(); it != diag_pending_state_.end();) {
            if (it->first.guest_addr >= addr && it->first.guest_addr < end) {
                it = diag_pending_state_.erase(it);
            } else {
                ++it;
            }
        }
    }
    u64 hits = 0u;
    bool any_mat_retired = false;
    for (const auto& [k, subs] : tex_key_to_mat_subs_) {
        if (k.guest_addr >= addr && k.guest_addr < end) {
            ++hits;
            for (const auto& sub : subs) {
                if (material_table_.IsLive(sub.mat_id)) {
                    retired_mat_ids_.insert(sub.mat_id);
                    retired_skin_mat_ids_.insert(sub.mat_id);
                    any_mat_retired = true;
                }
            }
        }
    }
    if (any_mat_retired) {
        has_retired_mat_ids_.store(true, std::memory_order_release);
        has_retired_skin_mat_ids_.store(true, std::memory_order_release);
    }
    bool any_ext_retired = false;
    for (const auto& [k, _] : external_tex_sub_refs_) {
        if (k.guest_addr >= addr && k.guest_addr < end) {
            ++hits;
            retired_ext_tex_keys_.insert(k);
            any_ext_retired = true;
        }
    }
    if (any_ext_retired) {
        has_retired_ext_tex_keys_.store(true, std::memory_order_release);
    }
    stat_retired_range_sub_hits_ += hits;
}

void BindlessRegistry::DrainRetiredMatIds(std::vector<u32>& out_mat_ids) noexcept {
    out_mat_ids.clear();
    if (!has_retired_mat_ids_.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (retired_mat_ids_.empty()) {
        has_retired_mat_ids_.store(false, std::memory_order_release);
        return;
    }
    out_mat_ids.reserve(retired_mat_ids_.size());
    for (u32 mid : retired_mat_ids_) {
        out_mat_ids.push_back(mid);
    }
    retired_mat_ids_.clear();
    has_retired_mat_ids_.store(false, std::memory_order_release);
}

void BindlessRegistry::DrainRetiredSkinMatIds(std::vector<u32>& out_mat_ids) noexcept {
    out_mat_ids.clear();
    if (!has_retired_skin_mat_ids_.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (retired_skin_mat_ids_.empty()) {
        has_retired_skin_mat_ids_.store(false, std::memory_order_release);
        return;
    }
    out_mat_ids.reserve(retired_skin_mat_ids_.size());
    for (u32 mid : retired_skin_mat_ids_) {
        out_mat_ids.push_back(mid);
    }
    retired_skin_mat_ids_.clear();
    has_retired_skin_mat_ids_.store(false, std::memory_order_release);
}

void BindlessRegistry::DrainRetiredExtTexKeys(std::vector<BindlessTexLookupKey>& out_keys) noexcept {
    out_keys.clear();
    if (!has_retired_ext_tex_keys_.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (retired_ext_tex_keys_.empty()) {
        has_retired_ext_tex_keys_.store(false, std::memory_order_release);
        return;
    }
    out_keys.reserve(retired_ext_tex_keys_.size());
    for (const auto& k : retired_ext_tex_keys_) {
        out_keys.push_back(k);
    }
    retired_ext_tex_keys_.clear();
    has_retired_ext_tex_keys_.store(false, std::memory_order_release);
}

void BindlessRegistry::NoteMaterialTexTSharpsGlobal(const u32* tsharps_8dw, u32 count) noexcept {
    if (!tsharps_8dw || count == 0u) {
        return;
    }
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst) {
        return;
    }
    std::scoped_lock lk{inst->mutex_};
    if (!inst->initialized_) {
        return;
    }
    const u32 clamped = std::min<u32>(count, 12u);
    for (u32 i = 0; i < clamped; ++i) {
        std::array<u32, 8> arr{};
        std::memcpy(arr.data(), tsharps_8dw + static_cast<size_t>(i) * 8u, 32u);
        arr[7] = 0u;
        Gcn::Image img{};
        std::memcpy(&img, arr.data(), sizeof(img));
        if (!img.Valid() || img.Address() == 0u || img.GetType() != Gcn::ImageType::Color2D ||
            img.IsMsaa()) {
            continue;
        }
        const vk::Format vk_fmt = GcnToVk::TrySurfaceFormat(img.GetDataFmt(), img.GetNumberFmt());
        const bool is_srgb = IsVkFormatSrgb(vk_fmt);
        const BindlessTexLookupKey key{img.Address(), is_srgb};
        inst->pending_materialize_.CacheTSharp(key, arr);
        // If a material or entity DOL already subscribed while waiting for T#, queue it now.
        if (inst->tex_lookup_.Lookup(key.guest_addr, key.is_srgb) == kInvalidBindlessSlot &&
            (inst->tex_key_to_mat_subs_.find(key) != inst->tex_key_to_mat_subs_.end() ||
             inst->external_tex_sub_refs_.find(key) != inst->external_tex_sub_refs_.end())) {
            if (inst->pending_materialize_.Enqueue(key)) {
                inst->has_pending_materialize_.store(true, std::memory_order_release);
            }
        }
    }
}

bool BindlessRegistry::NoteSemMissNameGlobal(const char* name, u32 tex_type, s32 ps_slot) noexcept {
    BindlessRegistry* inst = s_active_instance_.load(std::memory_order_acquire);
    if (!inst || inst->mode_ != BindlessMode::DryRunAudit) {
        return true; // Done: not auditing
    }
    std::scoped_lock lk{inst->mutex_};
    if (!inst->initialized_ || inst->sem_miss_samples_.size() >= kMaxSemMissSamples) {
        return true;
    }
    const char* s = (name && name[0]) ? name : "<null>";
    for (const auto& existing : inst->sem_miss_samples_) {
        if (existing.name == s && existing.tex_type == tex_type && existing.ps_slot == ps_slot) {
            return false;
        }
    }
    inst->sem_miss_samples_.push_back(SemMissSample{std::string{s}, tex_type, ps_slot});
    return inst->sem_miss_samples_.size() >= kMaxSemMissSamples;
}

u32 BindlessRegistry::RegisterSampledImageView(vk::ImageView view, VAddr guest_addr, bool is_srgb,
                                               bool lookup_eligible, u8 lookup_priority, u32 width,
                                               u32 height, u32 vk_format, bool is_gpu_rt) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return kInvalidBindlessSlot;
    }
    const u32 slot = tex_alloc_.Allocate();
    if (slot == kInvalidBindlessSlot) {
        return kInvalidBindlessSlot;
    }
    WriteTextureDescriptorLocked(slot, view);
    if (slot < tex_slot_meta_.size()) {
        tex_slot_meta_[slot] = BindlessTexSlotMeta{
            .guest_addr = guest_addr,
            .vk_view_handle = reinterpret_cast<u64>(static_cast<VkImageView>(view)),
            .width = width,
            .height = height,
            .vk_format = vk_format,
            .is_srgb = is_srgb ? u8{1u} : u8{0u},
            .is_gpu_rt = is_gpu_rt ? u8{1u} : u8{0u},
            .lookup_eligible = lookup_eligible ? u8{1u} : u8{0u},
            .live = 1u,
        };
    }
    if (lookup_eligible && guest_addr != 0u) {
        u32 active_slot = kInvalidBindlessSlot;
        if (tex_lookup_.Insert(guest_addr, is_srgb, slot, lookup_priority, active_slot)) {
            RepatchMaterialsForTexKeyLocked(BindlessTexLookupKey{guest_addr, is_srgb}, active_slot);
        }
    }
    return slot;
}

bool BindlessRegistry::PromoteSlotFromGpuRt(u32 slot, VAddr guest_addr, bool is_srgb,
                                            u8 lookup_priority) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return false;
    }
    u32 active_slot = kInvalidBindlessSlot;
    bool active_changed = false;
    if (!PromoteTexSlotFromGpuRt(slot, guest_addr, is_srgb, lookup_priority, tex_alloc_,
                                 tex_slot_meta_, tex_lookup_, active_slot, active_changed)) {
        return false;
    }
    if (active_changed) {
        RepatchMaterialsForTexKeyLocked(BindlessTexLookupKey{guest_addr, is_srgb}, active_slot);
    }
    return true;
}

void BindlessRegistry::UnregisterSampledImageView(u32 slot, VAddr guest_addr,
                                                  bool is_srgb) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    BindlessTexSlotMeta prev_meta{};
    if (slot < tex_slot_meta_.size() && !tex_alloc_.IsSlotReserved(slot)) {
        prev_meta = tex_slot_meta_[slot];
        tex_slot_meta_[slot] = BindlessTexSlotMeta{};
    }
    if (guest_addr != 0u) {
        u32 fallback_slot = kInvalidBindlessSlot;
        if (tex_lookup_.Remove(guest_addr, is_srgb, slot, fallback_slot)) {
            RepatchMaterialsForTexKeyLocked(BindlessTexLookupKey{guest_addr, is_srgb},
                                            fallback_slot);
        }
    }
    // Defense-in-depth: also purge via the primary `(guest_addr, is_srgb)` recorded in
    // `tex_slot_meta_[slot]` so a reclaimed slot can NEVER remain indexed under a stale VA.
    if (prev_meta.live != 0u && prev_meta.lookup_eligible != 0u && prev_meta.guest_addr != 0u) {
        const bool prev_srgb = (prev_meta.is_srgb != 0u);
        if (prev_meta.guest_addr != guest_addr || prev_srgb != is_srgb) {
            u32 fallback_slot = kInvalidBindlessSlot;
            if (tex_lookup_.Remove(prev_meta.guest_addr, prev_srgb, slot, fallback_slot)) {
                RepatchMaterialsForTexKeyLocked(BindlessTexLookupKey{prev_meta.guest_addr, prev_srgb},
                                                fallback_slot);
            }
        }
    }
    if (auto ait = slot_alias_keys_.find(slot); ait != slot_alias_keys_.end()) {
        for (const auto& akey : ait->second) {
            u32 fallback_slot = kInvalidBindlessSlot;
            if (tex_lookup_.Remove(akey.guest_addr, akey.is_srgb, slot, fallback_slot)) {
                RepatchMaterialsForTexKeyLocked(akey, fallback_slot);
            }
        }
        slot_alias_keys_.erase(ait);
    }
    const u64 retire_tick = scheduler_.CurrentTick();
    // Quarantine `slot` until `retire_tick` finishes on the GPU WITHOUT mutating the descriptor
    // while in-flight draws may still read it (`VUID-vkUpdateDescriptorSets-None-03047`).
    // `TextureCache` keeps the underlying `VkImageView` alive via `scheduler_.DeferOperation`, and
    // `ProcessFrameMaintenance()` overwrites `slot` with fallback slot 0 strictly post-retire.
    (void)tex_alloc_.Retire(slot, retire_tick);
    has_quarantined_slots_.store(true, std::memory_order_release);
}

u32 BindlessRegistry::LookupTextureSlot(VAddr guest_addr, bool is_srgb) const noexcept {
    if (guest_addr == 0u) {
        return kInvalidBindlessSlot;
    }
    std::scoped_lock lk{mutex_};
    return tex_lookup_.Lookup(guest_addr, is_srgb);
}

void BindlessRegistry::EnsureTextureKeyEnqueued(VAddr guest_addr, bool is_srgb) noexcept {
    if (guest_addr == 0u) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    if (tex_lookup_.Lookup(guest_addr, is_srgb) != kInvalidBindlessSlot) {
        return;
    }
    const BindlessTexLookupKey key{guest_addr, is_srgb};
    if (pending_materialize_.HasCachedTSharp(key) && pending_materialize_.Enqueue(key)) {
        has_pending_materialize_.store(true, std::memory_order_release);
    }
}

void BindlessRegistry::SubscribeExternalTexKey(VAddr guest_addr, bool is_srgb) noexcept {
    if (guest_addr == 0u) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    ++external_tex_sub_refs_[BindlessTexLookupKey{guest_addr, is_srgb}];
}

void BindlessRegistry::UnsubscribeExternalTexKey(VAddr guest_addr, bool is_srgb) noexcept {
    if (guest_addr == 0u) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    const BindlessTexLookupKey key{guest_addr, is_srgb};
    auto it = external_tex_sub_refs_.find(key);
    if (it == external_tex_sub_refs_.end()) {
        return;
    }
    if (it->second <= 1u) {
        external_tex_sub_refs_.erase(it);
        if (tex_key_to_mat_subs_.find(key) == tex_key_to_mat_subs_.end()) {
            pending_materialize_.EraseKey(key);
            diag_pending_state_.erase(key);
        }
    } else {
        --it->second;
    }
}

void BindlessRegistry::DrainTexSlotEvents(std::vector<BindlessTexSlotEvent>& out) noexcept {
    out.clear();
    if (!has_pending_tex_slot_events_.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (pending_tex_slot_events_.empty()) {
        has_pending_tex_slot_events_.store(false, std::memory_order_release);
        return;
    }
    out.reserve(pending_tex_slot_events_.size());
    for (const auto& [k, slot] : pending_tex_slot_events_) {
        out.push_back(BindlessTexSlotEvent{k, slot});
    }
    pending_tex_slot_events_.clear();
    has_pending_tex_slot_events_.store(false, std::memory_order_release);
}

void BindlessRegistry::FlushPendingMaterialPatches() {
    if (!IsAvailable()) {
        return;
    }
    // Guarantee 1x1 fallback textures are initialized BEFORE the very first `GbufMdi:Draw`,
    // then flush every dirty material patch into `material_ssbo_`.
    EnsureFallbackTexturesUploaded();
    FlushDirtyMaterials(/*wait_if_busy=*/true);
}

BindlessMaterialInspectInfo BindlessRegistry::InspectMaterialSlots(u32 mat_id) const noexcept {
    BindlessMaterialInspectInfo out{};
    out.mat_id = mat_id;
    std::scoped_lock lk{mutex_};
    if (!initialized_ || mat_id >= material_table_.Capacity()) {
        return out;
    }
    out.ref_count = material_table_.RefCountAt(mat_id);
    out.slot_state = material_table_.SlotStateAt(mat_id);
    out.material_dirty_pending = material_table_.IsDirty(mat_id);
    out.entry = material_table_.EntryAt(mat_id);
    if (mat_id != kBindlessDefaultMaterialSlot && !material_table_.IsLive(mat_id)) {
        return out;
    }
    out.valid = true;
    out.key = material_table_.KeyAt(mat_id);
    for (u32 i = 0; i < kMatTexSlotCount; ++i) {
        const u16 s = out.entry.tex_slots[i];
        if (s < tex_slot_meta_.size()) {
            out.slot_meta[i] = tex_slot_meta_[s];
        }
        const u64 kva = out.key.tex_guest_addrs[i];
        const bool ksrgb = ((out.key.tex_srgb_mask >> i) & 1u) != 0u;
        out.lookup_depth[i] = (kva != 0u) ? tex_lookup_.KeyDepth(kva, ksrgb) : 0u;
        const u32 cur_lk = (kva != 0u) ? tex_lookup_.Lookup(kva, ksrgb) : kInvalidBindlessSlot;
        out.lookup_active_slot[i] =
            (cur_lk != kInvalidBindlessSlot && cur_lk <= 0xFFFFu) ? static_cast<u16>(cur_lk)
                                                                  : static_cast<u16>(0xFFFFu);
    }
    return out;
}

BindlessTexSlotMeta BindlessRegistry::InspectTextureSlot(u32 tex_slot) const noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_ || tex_slot >= tex_slot_meta_.size()) {
        return BindlessTexSlotMeta{};
    }
    return tex_slot_meta_[tex_slot];
}

BindlessTexLookupDiag BindlessRegistry::InspectTextureLookup(VAddr guest_addr,
                                                             bool is_srgb) const noexcept {
    BindlessTexLookupDiag out{};
    if (guest_addr == 0u) {
        return out;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return out;
    }
    out.lookup_depth = tex_lookup_.KeyDepth(guest_addr, is_srgb);
    const u32 slot = tex_lookup_.Lookup(guest_addr, is_srgb);
    if (slot != kInvalidBindlessSlot && slot <= 0xFFFFu) {
        out.active_slot = static_cast<u16>(slot);
        if (slot < tex_slot_meta_.size()) {
            out.meta = tex_slot_meta_[slot];
        }
    }
    return out;
}

void BindlessRegistry::InspectTextureSlotsBatch(const u16* tex_slots, BindlessTexSlotMeta* out_meta,
                                                size_t count) const noexcept {
    if (!tex_slots || !out_meta || count == 0u) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        for (size_t i = 0; i < count; ++i) {
            out_meta[i] = BindlessTexSlotMeta{};
        }
        return;
    }
    const size_t sz = tex_slot_meta_.size();
    for (size_t i = 0; i < count; ++i) {
        const u32 slot = tex_slots[i];
        out_meta[i] = (slot < sz) ? tex_slot_meta_[slot] : BindlessTexSlotMeta{};
    }
}

BindlessMaterialCbAuditSample BindlessRegistry::SnapshotMaterialCbAudit() const noexcept {
    BindlessMaterialCbAuditSample out{};
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return out;
    }
    const u32 cap = material_table_.Capacity();
    for (u32 slot = 1u; slot < cap; ++slot) {
        if (!material_table_.IsLive(slot)) {
            continue;
        }
        const auto& e = material_table_.EntryAt(slot);
        ++out.total_materials;
        const u32 bkt = e.flags & 0xFFu;
        if (bkt == static_cast<u32>(GbufPsoBucket::Opaque1Layer)) {
            ++out.mats_1l;
        } else if (bkt == static_cast<u32>(GbufPsoBucket::Opaque2LayerAlb)) {
            ++out.mats_2l_alb;
        } else if (bkt == static_cast<u32>(GbufPsoBucket::Opaque2LayerFull)) {
            ++out.mats_2l_full;
        } else if (bkt == static_cast<u32>(GbufPsoBucket::AlphaCutout1L)) {
            ++out.mats_cutout;
        }
        if (e.tex_slots[kMatTexLightmapDol1] != kBindlessTexFallbackBlack) {
            ++out.mats_with_dol1;
        }
        if (e.tex_slots[kMatTexLightmapDol2] != kBindlessTexFallbackBlack) {
            ++out.mats_with_dol2;
        }
        const bool has_mask_scale = (e.extra_params[1] != 0.0f);
        if (has_mask_scale) {
            ++out.mats_with_mask_scale_nz;
        }
        const bool has_nz_diff =
            (e.albedo_scale[0] != 0.0f || e.albedo_scale[1] != 0.0f || e.albedo_scale[2] != 0.0f);
        if (!has_nz_diff && bkt >= static_cast<u32>(GbufPsoBucket::Opaque1Layer) &&
            bkt <= static_cast<u32>(GbufPsoBucket::AlphaCutout1L)) {
            ++out.zero_diff_mats;
        }
        const bool has_nonid_uv =
            (e.uv_scale01[0] != 1.0f || e.uv_scale01[1] != 1.0f ||
             e.uv_scale01[2] != 1.0f || e.uv_scale01[3] != 1.0f ||
             e.uv_scale23[0] != 1.0f || e.uv_scale23[1] != 1.0f ||
             e.uv_scale23[2] != 1.0f || e.uv_scale23[3] != 1.0f);
        const bool nontrivial =
            (e.albedo_scale[0] != 1.0f || e.albedo_scale[1] != 1.0f ||
             e.albedo_scale[2] != 1.0f || e.spec_rough_params[3] != 0.0f ||
             has_mask_scale || has_nonid_uv);
        if (nontrivial) {
            ++out.mats_with_nontrivial_cb;
        }
        const bool same_dn =
            (e.tex_slots[0] == e.tex_slots[1] && e.tex_slots[0] >= kBindlessReservedTextureSlots);
        if (same_dn && bkt >= static_cast<u32>(GbufPsoBucket::Opaque1Layer) &&
            bkt <= static_cast<u32>(GbufPsoBucket::AlphaCutout1L)) {
            ++out.mats_same_diff_norm;
        }
        const bool distinct_dn = (e.tex_slots[0] != e.tex_slots[1] &&
                                  e.tex_slots[0] >= kBindlessReservedTextureSlots &&
                                  e.tex_slots[1] >= kBindlessReservedTextureSlots);
        auto fetch_meta = [&](u16 s) noexcept -> BindlessTexSlotMeta {
            return (s < tex_slot_meta_.size()) ? tex_slot_meta_[s] : BindlessTexSlotMeta{};
        };
        if (bkt == static_cast<u32>(GbufPsoBucket::Opaque1Layer)) {
            const bool prev_distinct =
                out.has_sample_1l &&
                (out.sample_1l.tex_slots[0] != out.sample_1l.tex_slots[1] &&
                 out.sample_1l.tex_slots[0] >= kBindlessReservedTextureSlots &&
                 out.sample_1l.tex_slots[1] >= kBindlessReservedTextureSlots);
            const bool better =
                !out.has_sample_1l ||
                (distinct_dn && !prev_distinct) ||
                (distinct_dn == prev_distinct && has_nz_diff && nontrivial &&
                 out.sample_1l.spec_rough_params[3] == 0.0f);
            if (better) {
                out.sample_1l = e;
                out.sample_1l_key = material_table_.KeyAt(slot);
                out.sample_1l_slot0_meta = fetch_meta(e.tex_slots[0]);
                out.has_sample_1l = true;
            }
        } else if (bkt == static_cast<u32>(GbufPsoBucket::Opaque2LayerAlb)) {
            const bool prev_distinct =
                out.has_sample_2l_alb &&
                (out.sample_2l_alb.tex_slots[0] != out.sample_2l_alb.tex_slots[1] &&
                 out.sample_2l_alb.tex_slots[0] >= kBindlessReservedTextureSlots &&
                 out.sample_2l_alb.tex_slots[1] >= kBindlessReservedTextureSlots);
            const bool prev_has_mask = (out.sample_2l_alb.extra_params[1] != 0.0f);
            const bool prev_has_nz_diff =
                (out.sample_2l_alb.albedo_scale[0] != 0.0f ||
                 out.sample_2l_alb.albedo_scale[1] != 0.0f ||
                 out.sample_2l_alb.albedo_scale[2] != 0.0f);
            const bool prev_has_uv =
                (out.sample_2l_alb.uv_scale01[0] != 1.0f ||
                 out.sample_2l_alb.uv_scale01[2] != 1.0f ||
                 out.sample_2l_alb.uv_scale23[2] != 1.0f);
            const bool better =
                !out.has_sample_2l_alb ||
                (distinct_dn && !prev_distinct) ||
                (distinct_dn == prev_distinct &&
                 ((has_mask_scale && has_nz_diff && !(prev_has_mask && prev_has_nz_diff)) ||
                  (has_mask_scale == prev_has_mask && has_nz_diff == prev_has_nz_diff &&
                   has_nonid_uv && !prev_has_uv)));
            if (better) {
                out.sample_2l_alb = e;
                out.sample_2l_alb_key = material_table_.KeyAt(slot);
                out.sample_2l_slot0_meta = fetch_meta(e.tex_slots[0]);
                out.has_sample_2l_alb = true;
            }
        } else if (bkt == static_cast<u32>(GbufPsoBucket::Opaque2LayerFull)) {
            const bool prev_distinct =
                out.has_sample_2l_full &&
                (out.sample_2l_full.tex_slots[0] != out.sample_2l_full.tex_slots[1] &&
                 out.sample_2l_full.tex_slots[0] >= kBindlessReservedTextureSlots &&
                 out.sample_2l_full.tex_slots[1] >= kBindlessReservedTextureSlots);
            const bool has_l2_norm = (e.tex_slots[kMatTexNormal1] >= kBindlessReservedTextureSlots);
            const bool prev_l2_norm =
                out.has_sample_2l_full &&
                (out.sample_2l_full.tex_slots[kMatTexNormal1] >= kBindlessReservedTextureSlots);
            const bool better =
                !out.has_sample_2l_full || (distinct_dn && !prev_distinct) ||
                (distinct_dn == prev_distinct && has_l2_norm && !prev_l2_norm);
            if (better) {
                out.sample_2l_full = e;
                out.sample_2l_full_key = material_table_.KeyAt(slot);
                out.has_sample_2l_full = true;
            }
        } else if (bkt == static_cast<u32>(GbufPsoBucket::AlphaCutout1L)) {
            const bool prev_distinct =
                out.has_sample_cutout &&
                (out.sample_cutout.tex_slots[0] != out.sample_cutout.tex_slots[1] &&
                 out.sample_cutout.tex_slots[0] >= kBindlessReservedTextureSlots &&
                 out.sample_cutout.tex_slots[1] >= kBindlessReservedTextureSlots);
            const bool has_dth = (e.extra_params[3] != 0.0f);
            const bool prev_dth = out.has_sample_cutout && (out.sample_cutout.extra_params[3] != 0.0f);
            const bool better =
                !out.has_sample_cutout || (distinct_dn && !prev_distinct) ||
                (distinct_dn == prev_distinct && has_dth && !prev_dth);
            if (better) {
                out.sample_cutout = e;
                out.sample_cutout_key = material_table_.KeyAt(slot);
                out.has_sample_cutout = true;
            }
        }
    }
    return out;
}

u32 BindlessRegistry::AcquireMaterial(const GpuMaterialEntry& base_entry,
                                      const u64 (&tex_guest_addrs)[kMatTexSlotCount],
                                      u16 tex_srgb_mask, u16 tex_present_mask) noexcept {
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return kBindlessDefaultMaterialSlot;
    }

    BindlessMaterialKey key{};
    key.base_entry = base_entry;
    for (u32 i = 0; i < kMatTexSlotCount; ++i) {
        key.base_entry.tex_slots[i] = DefaultFallbackTexSlotForIndex(i);
        key.tex_guest_addrs[i] = tex_guest_addrs[i];
    }
    key.tex_srgb_mask = tex_srgb_mask;
    key.tex_present_mask = tex_present_mask;

    bool newly_allocated = false;
    const u32 mat_id = material_table_.Acquire(key, newly_allocated);
    if (!newly_allocated || mat_id == kBindlessDefaultMaterialSlot) {
        return mat_id;
    }

    GpuMaterialEntry resolved = key.base_entry;
    for (u32 i = 0; i < kMatTexSlotCount; ++i) {
        const u64 va = tex_guest_addrs[i];
        if (va == 0u) {
            continue;
        }
        const bool is_srgb = ((tex_srgb_mask >> i) & 1u) != 0u;
        const BindlessTexLookupKey tkey{va, is_srgb};
        const u32 live_slot = tex_lookup_.Lookup(va, is_srgb);
        const bool is_res = (live_slot != kInvalidBindlessSlot && live_slot <= 0xFFFFu);
        if (is_res) {
            resolved.tex_slots[i] = static_cast<u16>(live_slot);
            ++stat_mat_tex_resolved_;
        } else {
            ++stat_mat_tex_pending_;
            if (pending_materialize_.Enqueue(tkey)) {
                has_pending_materialize_.store(true, std::memory_order_release);
            }
        }
        ++stat_mat_tex_total_;
        tex_key_to_mat_subs_[tkey].push_back(
            MaterialTexSub{mat_id, static_cast<u8>(i), is_res ? u8{1u} : u8{0u}});
    }
    material_table_.UpdateEntry(mat_id, resolved);
    has_dirty_materials_.store(true, std::memory_order_release);
    return mat_id;
}

void BindlessRegistry::ReleaseMaterial(u32 mat_id, u64 retire_tick) noexcept {
    if (mat_id == kBindlessDefaultMaterialSlot) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_ || !material_table_.IsLive(mat_id)) {
        return;
    }
    // Snapshot the material's texture key before Release clears it if refcount drops to 0.
    const BindlessMaterialKey prev_key = material_table_.KeyAt(mat_id);
    if (!material_table_.Release(mat_id, retire_tick)) {
        return; // Still referenced by other live meshes
    }
    has_dirty_materials_.store(true, std::memory_order_release);
    has_quarantined_slots_.store(true, std::memory_order_release);

    for (u32 i = 0; i < kMatTexSlotCount; ++i) {
        const u64 va = prev_key.tex_guest_addrs[i];
        if (va == 0u) {
            continue;
        }
        const bool is_srgb = ((prev_key.tex_srgb_mask >> i) & 1u) != 0u;
        const BindlessTexLookupKey tkey{va, is_srgb};
        auto it = tex_key_to_mat_subs_.find(tkey);
        if (it == tex_key_to_mat_subs_.end()) {
            continue;
        }
        auto& subs = it->second;
        for (size_t k = 0; k < subs.size();) {
            if (subs[k].mat_id == mat_id && subs[k].tex_idx == i) {
                if (subs[k].is_resolved != 0u) {
                    if (stat_mat_tex_resolved_ > 0u) --stat_mat_tex_resolved_;
                } else {
                    if (stat_mat_tex_pending_ > 0u) --stat_mat_tex_pending_;
                }
                if (stat_mat_tex_total_ > 0u) --stat_mat_tex_total_;
                subs[k] = subs.back();
                subs.pop_back();
            } else {
                ++k;
            }
        }
        if (subs.empty()) {
            tex_key_to_mat_subs_.erase(it);
            if (external_tex_sub_refs_.find(tkey) == external_tex_sub_refs_.end()) {
                pending_materialize_.EraseKey(tkey);
                diag_pending_state_.erase(tkey);
            }
        }
    }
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

void BindlessRegistry::NoteTexExtractDiag(const u64 delta[kTexExtractDiagCount]) noexcept {
    if (!delta) {
        return;
    }
    std::scoped_lock lk{mutex_};
    if (!initialized_) {
        return;
    }
    for (size_t i = 0; i < kTexExtractDiagCount; ++i) {
        tex_extract_diag_[i] += delta[i];
    }
}

void BindlessRegistry::FlushDirtyMaterials(bool wait_if_busy) {
    if (!has_dirty_materials_.load(std::memory_order_acquire)) {
        return;
    }
    while (true) {
        u32 ring_idx = kInvalidBindlessSlot;
        std::vector<vk::BufferCopy> copies;
        u64 flush_bytes = 0u;
        u64 wait_tick = 0u;

        {
            std::scoped_lock lk{mutex_};
            if (!material_table_.HasDirtySlots()) {
                has_dirty_materials_.store(false, std::memory_order_release);
                return;
            }
            auto is_free = [this](u64 tick) { return scheduler_.IsFree(tick); };
            ring_idx = material_staging_tracker_.TryAcquire(is_free);
            if (ring_idx == kInvalidBindlessSlot) {
                if (!wait_if_busy) {
                    return; // All 4 staging ring slots still in flight; leave dirty slots for next tick
                }
                wait_tick = material_staging_tracker_.OldestInFlightTick();
            } else {
                std::vector<u32> dirty_ids;
                material_table_.PopDirtyBatch(staging_slot_capacity_entries_, dirty_ids);
                if (dirty_ids.empty()) {
                    return;
                }

                u8* staging = material_staging_ring_[ring_idx].buf->mapped_data.data();
                u64 staging_off = 0u;
                size_t i = 0;
                while (i < dirty_ids.size()) {
                    const u32 run_start = dirty_ids[i];
                    u32 run_len = 1u;
                    while (i + run_len < dirty_ids.size() &&
                           dirty_ids[i + run_len] == run_start + run_len) {
                        ++run_len;
                    }
                    const u64 run_bytes = static_cast<u64>(run_len) * sizeof(GpuMaterialEntry);
                    for (u32 k = 0; k < run_len; ++k) {
                        std::memcpy(staging + staging_off +
                                        static_cast<u64>(k) * sizeof(GpuMaterialEntry),
                                    &material_table_.EntryAt(run_start + k),
                                    sizeof(GpuMaterialEntry));
                    }
                    copies.push_back(vk::BufferCopy{
                        .srcOffset = staging_off,
                        .dstOffset = static_cast<u64>(run_start) * sizeof(GpuMaterialEntry),
                        .size = run_bytes,
                    });
                    staging_off += run_bytes;
                    i += run_len;
                }
                flush_bytes = staging_off;
                material_staging_ring_[ring_idx].buf->Flush(0u, flush_bytes);
            }
        }

        if (ring_idx == kInvalidBindlessSlot) {
            if (wait_tick != 0u) {
                scheduler_.Wait(wait_tick);
                continue;
            }
            return;
        }

        if (copies.empty() || flush_bytes == 0u) {
            if (!wait_if_busy) {
                return;
            }
            continue;
        }

        const vk::Buffer src = material_staging_ring_[ring_idx].buf->Handle();
        const vk::Buffer dst = material_ssbo_->Handle();
        scheduler_.EndRendering();
        scheduler_.Record([src, dst, regions = std::move(copies)](vk::CommandBuffer cmdbuf) {
            // P0-2: Pre-copy WAR Sync2 barrier before overwriting device-local material SSBO.
            const vk::MemoryBarrier2 pre_war{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eVertexShader |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eIndexInput,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eIndexRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1u,
                .pMemoryBarriers = &pre_war,
            });
            cmdbuf.copyBuffer(src, dst, static_cast<u32>(regions.size()), regions.data());
            const vk::MemoryBarrier2 mb{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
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

        const u64 submit_tick = scheduler_.CurrentTick();
        {
            std::scoped_lock lk{mutex_};
            material_staging_tracker_.MarkSubmitted(ring_idx, submit_tick);
        }

        if (!wait_if_busy) {
            return;
        }
    }
}

void BindlessRegistry::MaterializePendingTextures(VideoCore::TextureCache& texture_cache,
                                                  Runtime& runtime, Core::MemoryManager* memory,
                                                  u32 max_per_tick) {
    if (!IsAvailable() || !has_pending_materialize_.load(std::memory_order_acquire) ||
        max_per_tick == 0u) {
        return;
    }

    std::vector<BindlessPendingMaterializeQueue::BatchItem> batch;
    {
        std::scoped_lock lk{mutex_};
        if (!initialized_) {
            has_pending_materialize_.store(false, std::memory_order_relaxed);
            return;
        }
        pending_materialize_.PopBatch(
            max_per_tick,
            [this](const BindlessTexLookupKey& key) noexcept {
                // Skip if already resident in Set 2 or if all subscribing materials AND external
                // subscribers (per-entity DOL1/DOL2) retired.
                return tex_lookup_.Lookup(key.guest_addr, key.is_srgb) == kInvalidBindlessSlot &&
                       (tex_key_to_mat_subs_.find(key) != tex_key_to_mat_subs_.end() ||
                        external_tex_sub_refs_.find(key) != external_tex_sub_refs_.end());
            },
            batch);
        if (pending_materialize_.Empty()) {
            has_pending_materialize_.store(false, std::memory_order_release);
        }
    }

    if (batch.empty()) {
        return;
    }

    // Strictly outside RenderPass and strictly WITHOUT holding `mutex_` (FindTexture -> ImageView
    // constructor calls `RegisterSampledImageViewGlobal` which locks `mutex_`).
    scheduler_.EndRendering();

    constexpr auto kShaderStages =
        vk::PipelineStageFlagBits2::eAllGraphics | vk::PipelineStageFlagBits2::eComputeShader;
    bool any_transit = false;
    u64 materialized_now = 0u;
    std::vector<std::pair<BindlessTexLookupKey, u8>> retries;
    struct MaterializeOutcome {
        BindlessTexLookupKey key{};
        u32 view_slot{kInvalidBindlessSlot};
        PendingDiagReason reason{PendingDiagReason::None};
        u8 tries{0u};
        bool requeued{false};
    };
    std::vector<MaterializeOutcome> outcomes;
    outcomes.reserve(batch.size());

    const auto valid_swizzle = [](u64 sel) noexcept {
        return sel <= u64(Gcn::CompSwizzle::Alpha) && sel != 2u && sel != 3u;
    };

    for (const auto& item : batch) {
        const u8 attempt = static_cast<u8>(item.retries + 1u);
        Gcn::Image tsharp{};
        std::memcpy(&tsharp, item.tsharp.data(), sizeof(tsharp));
        reinterpret_cast<u32*>(&tsharp)[7] = 0u;
        if (!tsharp.Valid() || tsharp.Address() == 0u ||
            tsharp.GetType() != Gcn::ImageType::Color2D || tsharp.IsMsaa()) {
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::InvalidTSharp, attempt, false});
            continue;
        }
        if (!valid_swizzle(tsharp.dst_sel_x) || !valid_swizzle(tsharp.dst_sel_y) ||
            !valid_swizzle(tsharp.dst_sel_z) || !valid_swizzle(tsharp.dst_sel_w)) {
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::InvalidSwizzle, attempt, false});
            continue;
        }
        if (GcnToVk::TrySurfaceFormat(tsharp.GetDataFmt(), tsharp.GetNumberFmt()) ==
            vk::Format::eUndefined) {
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::UndefinedVkFmt, attempt, false});
            continue;
        }

        Shader::ImageResource res{};
        res.is_array = false;
        VideoCore::TextureCache::ImageDesc desc{tsharp, res};
        if (desc.info.guest_address == 0u || desc.info.guest_size == 0u) {
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::ZeroGuestDesc, attempt, false});
            continue;
        }
        if (memory && !memory->IsValidGpuMapping(desc.info.guest_address, desc.info.guest_size)) {
            retries.emplace_back(item.key, item.retries);
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::UnmappedGpuPages, attempt,
                                                  true});
            continue;
        }

        const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
        if (!image_id) {
            outcomes.push_back(MaterializeOutcome{item.key, kInvalidBindlessSlot,
                                                  PendingDiagReason::FindImageNull, attempt, false});
            continue;
        }
        VideoCore::Image& img = texture_cache.GetImage(image_id);
        VideoCore::ImageView& view = texture_cache.FindTexture(image_id, desc, nullptr, true);
        if (runtime.Transit(&img, vk::ImageLayout::eShaderReadOnlyOptimal, kShaderStages,
                            vk::AccessFlagBits2::eShaderRead)) {
            any_transit = true;
        }
        // Promote materialized static world/DOL asset textures to `DirectImmutable` (identical
        // to `DirectUploadTextureSubresource`) so `TrackImage` never leaves small DOL lightmaps
        // or textures marked `SharedHotPage` / non-immutable, preserving 100% Tier-1/Tier-2
        // `BindDirectTextures` fast-path hits (~0.30 ms BindTex) on legacy draws.
        if (VideoCore::False(img.flags & VideoCore::ImageFlagBits::GpuModified) &&
            !img.info.props.is_depth && !img.binding.is_target) {
            texture_cache.MarkDirectImmutableAsset(image_id, &desc.view_info);
        }
        ++materialized_now;
        const u32 vslot = view.BindlessTextureSlot();
        outcomes.push_back(MaterializeOutcome{
            item.key, vslot,
            (vslot == kInvalidBindlessSlot) ? PendingDiagReason::ViewNoBindlessSlot
                                            : PendingDiagReason::None,
            attempt, false});
    }

    if (any_transit) {
        runtime.FlushBarriers();
    }

    if (materialized_now > 0u || !retries.empty() || !outcomes.empty()) {
        std::scoped_lock lk{mutex_};
        stat_mat_tex_materialized_ += materialized_now;
        for (const auto& out : outcomes) {
            if (out.requeued) {
                RecordPendingDiagLocked(out.key, out.view_slot, out.reason, out.tries);
                continue;
            }
            PendingDiagReason final_reason = out.reason;
            if (out.view_slot != kInvalidBindlessSlot && out.view_slot <= 0xFFFFu) {
                const bool slot_is_gpu_rt =
                    (out.view_slot >= tex_slot_meta_.size()) ||
                    (tex_slot_meta_[out.view_slot].is_gpu_rt != 0u);
                if (tex_alloc_.IsSlotLive(out.view_slot) &&
                    !tex_alloc_.IsSlotReserved(out.view_slot) && !slot_is_gpu_rt) {
                    if (tex_lookup_.Lookup(out.key.guest_addr, out.key.is_srgb) ==
                        kInvalidBindlessSlot) {
                        // Alias-link (priority 0) for parent-image overlaps, sRGB->UNORM hardware
                        // fallbacks, or pre-existing non-lookup-eligible views so subscribers resolve
                        // immediately and clean up automatically when `out.view_slot` is unregistered.
                        u32 active_slot = kInvalidBindlessSlot;
                        if (tex_lookup_.Insert(out.key.guest_addr, out.key.is_srgb, out.view_slot,
                                               /*priority=*/0u, active_slot)) {
                            auto& aliases = slot_alias_keys_[out.view_slot];
                            if (std::find(aliases.begin(), aliases.end(), out.key) ==
                                aliases.end()) {
                                aliases.push_back(out.key);
                            }
                            RepatchMaterialsForTexKeyLocked(out.key, active_slot);
                        }
                    }
                } else {
                    final_reason = PendingDiagReason::SlotNotLive;
                }
            }
            if (tex_lookup_.Lookup(out.key.guest_addr, out.key.is_srgb) == kInvalidBindlessSlot) {
                RecordPendingDiagLocked(out.key, out.view_slot, final_reason, out.tries);
            }
        }
        for (const auto& [rkey, prev_retries] : retries) {
            if (tex_lookup_.Lookup(rkey.guest_addr, rkey.is_srgb) == kInvalidBindlessSlot &&
                (tex_key_to_mat_subs_.find(rkey) != tex_key_to_mat_subs_.end() ||
                 external_tex_sub_refs_.find(rkey) != external_tex_sub_refs_.end())) {
                if (pending_materialize_.RequeueForRetry(rkey, prev_retries)) {
                    has_pending_materialize_.store(true, std::memory_order_release);
                }
            }
        }
    }
}

void BindlessRegistry::ProcessFrameMaintenance() {
    if (!IsAvailable()) {
        return;
    }

    // B6-1: Zero-mutex, zero-clock steady-state fast path (~2 ns when no slots are quarantined,
    // no material patches are dirty, and fallback textures are already uploaded).
    const bool log_poll = ((++maint_log_poll_ & 63u) == 0u);
    const bool has_quarantine = has_quarantined_slots_.load(std::memory_order_acquire);
    const bool has_dirty = has_dirty_materials_.load(std::memory_order_acquire);
    if (fallback_textures_uploaded_ && !has_quarantine && !has_dirty && !log_poll) {
        return;
    }

    // NOTE: Called from `scheduler_.SetPreSubmitCallback` inside `Flush()`/`Finish()`. NEVER
    // call `SyncImmutableSamplersAf()` / `scheduler_.Finish()` here (infinite recursion).
    if (!fallback_textures_uploaded_) {
        EnsureFallbackTexturesUploaded();
    }

    bool should_log = false;
    if (has_quarantine || log_poll) {
        std::scoped_lock lk{mutex_};
        if (has_quarantine) {
            auto is_free = [this](u64 retire_tick) { return scheduler_.IsFree(retire_tick); };
            // P1-11: Batch all reclaimed texture slot fallback writes into ONE vkUpdateDescriptorSets.
            std::vector<u32> reclaimed_tex_slots;
            tex_alloc_.ReclaimCompletedIf(is_free, [&](u32 reclaimed_slot) {
                reclaimed_tex_slots.push_back(reclaimed_slot);
            });
            if (!reclaimed_tex_slots.empty()) {
                const vk::DescriptorImageInfo fb_info{
                    .imageView = *fallback_views_[kBindlessTexFallbackWhite],
                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                };
                std::vector<vk::WriteDescriptorSet> writes;
                writes.reserve(reclaimed_tex_slots.size());
                for (u32 slot : reclaimed_tex_slots) {
                    writes.push_back(vk::WriteDescriptorSet{
                        .dstSet = set2_,
                        .dstBinding = kBindlessBindingTextures,
                        .dstArrayElement = slot,
                        .descriptorCount = 1u,
                        .descriptorType = vk::DescriptorType::eSampledImage,
                        .pImageInfo = &fb_info,
                    });
                }
                instance_.GetDevice().updateDescriptorSets(static_cast<u32>(writes.size()),
                                                           writes.data(), 0u, nullptr);
            }
            material_table_.ReclaimCompletedIf(is_free);
            has_quarantined_slots_.store(tex_alloc_.QuarantinedCount() > 0u ||
                                             material_table_.QuarantinedCount() > 0u,
                                         std::memory_order_release);
        }

        if (log_poll) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_log_tp_ >= std::chrono::seconds(5)) {
                last_log_tp_ = now;
                should_log = true;
            }
        }
    }

    if (has_dirty) {
        FlushDirtyMaterials();
    }

    if (should_log) {
        LogAuditSummary("5s");
    }
}

vk::Buffer BindlessRegistry::MaterialBuffer() const noexcept {
    return material_ssbo_ ? material_ssbo_->Handle() : vk::Buffer{};
}

BindlessRegistry::GlobalTelemetry BindlessRegistry::SnapshotTelemetryGlobal() noexcept {
    GlobalTelemetry out{};
    std::scoped_lock lk{g_bindless_inst_mutex};
    if (!g_bindless_active) {
        out.mode = GetBindlessMode();
        return out;
    }
    out.mode = g_bindless_active->Mode();
    out.available = g_bindless_active->IsAvailable();
    out.stats = g_bindless_active->SnapshotStats();
    return out;
}

float BindlessRegistry::ActiveAnisoLevelGlobal() noexcept {
    std::scoped_lock lk{g_bindless_inst_mutex};
    return g_bindless_active ? g_bindless_active->ActiveAnisoLevel() : 0.0f;
}

BindlessRegistrySnapshot BindlessRegistry::SnapshotStats() const noexcept {
    BindlessRegistrySnapshot s{};
    std::scoped_lock lk{mutex_};
    s.tex_live = tex_alloc_.LiveCount();
    s.tex_cap = tex_alloc_.Capacity();
    s.tex_quarantined = tex_alloc_.QuarantinedCount();
    s.tex_reclaimed = tex_alloc_.TotalReclaimed();
    s.sampler_live = kBindlessReservedSamplerSlots;
    s.sampler_cap = max_samplers_;
    s.sampler_dedup_hits = 0u;
    s.sampler_quarantined = 0u;
    s.sampler_reclaimed = 0u;
    s.material_live = material_table_.LiveCount();
    s.material_cap = material_table_.Capacity();
    s.material_dedup_hits = material_table_.DedupHits();
    s.material_quarantined = material_table_.QuarantinedCount();
    s.material_reclaimed = material_table_.TotalReclaimed();
    s.mat_tex_total = stat_mat_tex_total_;
    s.mat_tex_resolved = stat_mat_tex_resolved_;
    s.mat_tex_pending = stat_mat_tex_pending_;
    s.mat_tex_materialized = stat_mat_tex_materialized_;
    s.retired_range_sub_hits = stat_retired_range_sub_hits_;
    s.tex_extract_diag = tex_extract_diag_;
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
    const u64 map_total = s.gbuf_audit.MapStaticTotalSubmeshes();
    const double map_cov_pct = s.gbuf_audit.MapStaticCoveragePercent();
    const double tex_pct =
        s.mat_tex_total > 0u
            ? (100.0 * static_cast<double>(s.mat_tex_resolved) / static_cast<double>(s.mat_tex_total))
            : 0.0;

    std::fprintf(stderr,
                 "[VkBindlessRegistry][%s] tex_slots=%u/%u (q=%llu recl=%llu) | "
                 "sampler_slots=%u/%u (dedup=%llu q=%llu recl=%llu) | "
                 "materials=%u/%u (dedup=%llu q=%llu mat_recl=%llu) | "
                 "mat_tex_resolved=%llu/%llu (%.1f%% | pending=%llu | matz=%llu | ret_hits=%llu) | "
                 "gbuf_static=%llu/%llu (%.1f%% | map=%llu/%llu %.1f%%: 1L=%llu 2LAlb=%llu "
                 "2LFull=%llu Cutout=%llu) | "
                 "fb=%llu (spx=%llu alpha=%llu wind=%llu multiVB=%llu attrs=%llu boneObj=%llu "
                 "other=%llu)\n",
                 reason ? reason : "periodic", s.tex_live, s.tex_cap,
                 static_cast<unsigned long long>(s.tex_quarantined),
                 static_cast<unsigned long long>(s.tex_reclaimed), s.sampler_live, s.sampler_cap,
                 static_cast<unsigned long long>(s.sampler_dedup_hits),
                 static_cast<unsigned long long>(s.sampler_quarantined),
                 static_cast<unsigned long long>(s.sampler_reclaimed), s.material_live,
                 s.material_cap, static_cast<unsigned long long>(s.material_dedup_hits),
                 static_cast<unsigned long long>(s.material_quarantined),
                 static_cast<unsigned long long>(s.material_reclaimed),
                 static_cast<unsigned long long>(s.mat_tex_resolved),
                 static_cast<unsigned long long>(s.mat_tex_total), tex_pct,
                 static_cast<unsigned long long>(s.mat_tex_pending),
                 static_cast<unsigned long long>(s.mat_tex_materialized),
                 static_cast<unsigned long long>(s.retired_range_sub_hits),
                 static_cast<unsigned long long>(covered), static_cast<unsigned long long>(total),
                 cov_pct, static_cast<unsigned long long>(covered),
                 static_cast<unsigned long long>(map_total), map_cov_pct,
                 static_cast<unsigned long long>(b[static_cast<size_t>(GbufPsoBucket::Opaque1Layer)]),
                 static_cast<unsigned long long>(
                     b[static_cast<size_t>(GbufPsoBucket::Opaque2LayerAlb)]),
                 static_cast<unsigned long long>(
                     b[static_cast<size_t>(GbufPsoBucket::Opaque2LayerFull)]),
                 static_cast<unsigned long long>(
                     b[static_cast<size_t>(GbufPsoBucket::AlphaCutout1L)]),
                 static_cast<unsigned long long>(b[static_cast<size_t>(GbufPsoBucket::Fallback)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::UnsupportedSpx)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::AlphaOrTranslucent)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::WindOrSkin)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::MultiVbStream)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::MissingAttrs)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::BoneOrObj)]),
                 static_cast<unsigned long long>(
                     fb[static_cast<size_t>(GbufFallbackReason::Other)]));
    if (mode_ == BindlessMode::DryRunAudit) {
        u64 diag_sum = 0u;
        for (u64 v : s.tex_extract_diag) {
            diag_sum += v;
        }
        if (s.mat_tex_total == 0u || diag_sum > 0u) {
            std::fprintf(stderr,
                         "[VkBindlessRegistry][%s] tex_extract_diag: bad_mat=%llu empty_list=%llu "
                         "sem_miss=%llu bad_slotObj=%llu bad_texWrap=%llu bad_srvVtbl=%llu "
                         "bad_imgType=%llu zero_va=%llu\n",
                         reason ? reason : "periodic",
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagBadMat]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagEmptyList]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagSemMiss]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagBadSlotObj]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagBadTexWrap]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagBadSrvVtbl]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagBadImgType]),
                         static_cast<unsigned long long>(s.tex_extract_diag[kTexDiagZeroVa]));
        }
        if (!sem_miss_logged_.load(std::memory_order_relaxed)) {
            std::vector<SemMissSample> snap;
            {
                std::scoped_lock lk{mutex_};
                if (!sem_miss_samples_.empty() &&
                    !sem_miss_logged_.exchange(true, std::memory_order_acq_rel)) {
                    snap = sem_miss_samples_;
                }
            }
            if (!snap.empty()) {
                std::fprintf(stderr, "[VkBindlessRegistry][sem_miss] first %zu unique unmapped:",
                             snap.size());
                for (const auto& item : snap) {
                    std::fprintf(stderr, " '%s'(type=%u,slot=%d)", item.name.c_str(),
                                 item.tex_type, item.ps_slot);
                }
                std::fprintf(stderr, "\n");
            }
        }
    }
    if ((mode_ == BindlessMode::DryRunAudit || mode_ == BindlessMode::Active) &&
        s.mat_tex_pending > 0u && !pending_diag_logged_.load(std::memory_order_relaxed)) {
        struct PendingDiagItem {
            u64 va{0u};
            bool srgb{false};
            bool has_tsharp{false};
            u32 data_fmt{0u};
            u32 num_fmt{0u};
            u32 view_slot{kInvalidBindlessSlot};
            PendingDiagReason reason{PendingDiagReason::NotAttempted};
            u8 tries{0u};
        };
        std::vector<PendingDiagItem> stuck;
        const bool is_shutdown = (reason && std::strcmp(reason, "shutdown") == 0);
        {
            std::scoped_lock lk{mutex_};
            if ((pending_materialize_.Empty() || is_shutdown) && stat_mat_tex_pending_ > 0u) {
                for (const auto& [key, subs] : tex_key_to_mat_subs_) {
                    bool any_unresolved = false;
                    for (const auto& sub : subs) {
                        if (sub.is_resolved == 0u) {
                            any_unresolved = true;
                            break;
                        }
                    }
                    if (!any_unresolved) {
                        continue;
                    }
                    PendingDiagItem d{};
                    d.va = key.guest_addr;
                    d.srgb = key.is_srgb;
                    std::array<u32, 8> ts{};
                    if (pending_materialize_.TryGetCachedTSharp(key, ts)) {
                        d.has_tsharp = true;
                        Gcn::Image img{};
                        std::memcpy(&img, ts.data(), sizeof(img));
                        d.data_fmt = static_cast<u32>(img.data_format);
                        d.num_fmt = static_cast<u32>(img.num_format);
                    }
                    auto vit = diag_pending_state_.find(key);
                    if (vit != diag_pending_state_.end()) {
                        d.view_slot = vit->second.view_slot;
                        d.reason = vit->second.reason;
                        d.tries = vit->second.tries;
                    } else if (!d.has_tsharp) {
                        d.reason = PendingDiagReason::NoCachedTSharp;
                    }
                    stuck.push_back(d);
                    if (stuck.size() >= 3u) {
                        break;
                    }
                }
                if (!stuck.empty() &&
                    pending_diag_logged_.exchange(true, std::memory_order_acq_rel)) {
                    stuck.clear();
                }
            }
        }
        if (!stuck.empty()) {
            std::fprintf(stderr, "[VkBindlessRegistry][pending_diag] first %zu stuck pending:",
                         stuck.size());
            for (const auto& d : stuck) {
                std::fprintf(stderr,
                             " (va=0x%llx srgb=%u has_tsharp=%u dataFmt=%u numFmt=%u "
                             "viewSlot=0x%x reason=%s tries=%u)",
                             static_cast<unsigned long long>(d.va), d.srgb ? 1u : 0u,
                             d.has_tsharp ? 1u : 0u, d.data_fmt, d.num_fmt, d.view_slot,
                             PendingDiagReasonName(d.reason), static_cast<unsigned>(d.tries));
            }
            std::fprintf(stderr, "\n");
        }
    }
    std::fflush(stderr);
}

} // namespace Vulkan
