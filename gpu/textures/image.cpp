// SPDX-License-Identifier: GPL-2.0-or-later
#include "textures/image.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <fmt/format.h>

#include <vk_mem_alloc.h>

#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "common/assert.h"
#include "render/gcn_to_vk.h"
#include "vulkan/instance.h"
#include "render/runtime.h"

namespace VideoCore {

namespace {

/// Every image can be copied, sampled and (but compressed ones) rendered to; color images and
/// compressed ones (through uncompressed views) are storage images too, so a compute clear never
/// needs a new image.
vk::ImageUsageFlags UsageOf(const Vulkan::Instance& instance, const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (info.props.is_block) {
        return usage | vk::ImageUsageFlagBits::eStorage;
    }
    if (info.props.is_depth) {
        return usage | vk::ImageUsageFlagBits::eDepthStencilAttachment;
    }
    usage |= vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eStorage;
    if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
    }
    return usage;
}

/// The format features those usages need (storage left out: it is always asked for and would
/// rule out formats the other usages are fine with).
vk::FormatFeatureFlags2 FeaturesOf(vk::ImageUsageFlags usage) {
    using U = vk::ImageUsageFlagBits;
    using F = vk::FormatFeatureFlagBits2;
    vk::FormatFeatureFlags2 features{};
    const std::pair<U, F> map[] = {
        {U::eTransferSrc, F::eTransferSrc},
        {U::eTransferDst, F::eTransferDst},
        {U::eSampled, F::eSampledImage},
        {U::eColorAttachment, F::eColorAttachment},
        {U::eDepthStencilAttachment, F::eDepthStencilAttachment},
    };
    for (const auto& [use, feature] : map) {
        if (usage & use) {
            features |= feature;
        }
    }
    return features;
}

vk::ImageType VulkanType(Gcn::ImageType type) {
    switch (type) {
    case Gcn::ImageType::Color1D:
    case Gcn::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case Gcn::ImageType::Color2D:
    case Gcn::ImageType::Color2DMsaa:
    case Gcn::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case Gcn::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("image type {}", u64(type));
    }
}

/// Images of BB_VMA_DEDICATED_MB (4) or more get memory of their own, returned to the driver when
/// they are freed: in shared blocks the collector's evictions left holes a block only returns
/// once wholly empty (~0.9 GB on an RX 7800 XT).
vk::DeviceSize DedicatedFrom() {
    static const vk::DeviceSize bytes = [] {
        const char* env = std::getenv("BB_VMA_DEDICATED_MB");
        return vk::DeviceSize(env ? std::strtoull(env, nullptr, 10) : 4) << 20;
    }();
    return bytes;
}

constexpr vk::AccessFlags2 WriteAccess = vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                         vk::AccessFlagBits2::eTransferWrite |
                                         vk::AccessFlagBits2::eShaderWrite |
                                         vk::AccessFlagBits2::eMemoryWrite;

vk::PipelineStageFlags2 ExpandStageMask(vk::PipelineStageFlags2 stages) noexcept {
    using S = vk::PipelineStageFlagBits2;
    if (stages & S::eAllCommands) {
        return ~vk::PipelineStageFlags2{};
    }
    if (stages & S::eAllGraphics) {
        stages |= S::eDrawIndirect | S::eIndexInput | S::eVertexAttributeInput |
                  S::eVertexShader | S::eTessellationControlShader |
                  S::eTessellationEvaluationShader | S::eGeometryShader | S::eFragmentShader |
                  S::eEarlyFragmentTests | S::eLateFragmentTests | S::eColorAttachmentOutput;
    }
    if (stages & S::eTransfer) {
        stages |= S::eCopy | S::eBlit | S::eResolve | S::eClear;
    }
    return stages;
}

/// Whether reaching `layout`, `access`, `stage` from `state` needs a barrier: another layout,
/// access, or unsynchronized pipeline stage (e.g. eCopy -> eBlit), or earlier writes to make
/// visible.
bool NeedsBarrier(const Image::State& state, vk::ImageLayout layout, vk::AccessFlags2 access,
                  vk::PipelineStageFlags2 stage) {
    if (state.layout != layout || state.access_mask != access ||
        bool(state.access_mask & WriteAccess)) {
        return true;
    }
    const auto dst_exp = ExpandStageMask(stage);
    return (ExpandStageMask(state.pl_stage) & dst_exp) != dst_exp;
}

} // namespace

Common::IncrementalIdProvider<u64> Image::next_uid{};

HostImage::~HostImage() {
    Destroy();
}

HostImage::HostImage(HostImage&& other) noexcept
    : device{other.device}, allocator{std::exchange(other.allocator, VK_NULL_HANDLE)},
      allocation{std::exchange(other.allocation, VK_NULL_HANDLE)},
      image{std::exchange(other.image, VK_NULL_HANDLE)}, image_ci{other.image_ci},
      size_bytes{std::exchange(other.size_bytes, 0)} {}

HostImage& HostImage::operator=(HostImage&& other) noexcept {
    if (this != &other) {
        Destroy();
        device = other.device;
        allocator = std::exchange(other.allocator, VK_NULL_HANDLE);
        allocation = std::exchange(other.allocation, VK_NULL_HANDLE);
        image = std::exchange(other.image, VK_NULL_HANDLE);
        image_ci = other.image_ci;
        size_bytes = std::exchange(other.size_bytes, 0);
    }
    return *this;
}

void HostImage::Create(const vk::ImageCreateInfo& create_info, VmaPool pool) {
    ASSERT(!image);
    image_ci = create_info;
    const VkImageCreateInfo vk_create_info = image_ci;
    VkImage handle{};
    VmaAllocationInfo alloc_info{};
    VkResult result = VK_ERROR_UNKNOWN;
    if (pool != VK_NULL_HANDLE) {
        const VmaAllocationCreateInfo pool_alloc_ci = {
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_UNKNOWN,
            .pool = pool,
        };
        result = vmaCreateImage(allocator, &vk_create_info, &pool_alloc_ci, &handle, &allocation,
                                &alloc_info);
    }
    if (result != VK_SUCCESS) {
        VmaAllocationCreateFlags dedicated = 0;
        if (device && DedicatedFrom() != 0) {
            const vk::DeviceImageMemoryRequirements query{.pCreateInfo = &image_ci};
            if (device.getImageMemoryRequirements(query).memoryRequirements.size >=
                DedicatedFrom()) {
                dedicated = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
            }
        }
        const bool is_render_target =
            bool(image_ci.usage & (vk::ImageUsageFlagBits::eColorAttachment |
                                   vk::ImageUsageFlagBits::eDepthStencilAttachment));
        const bool is_storage = bool(image_ci.usage & vk::ImageUsageFlagBits::eStorage);
        const bool is_block_fmt =
            image_ci.format >= vk::Format::eBc1RgbUnormBlock &&
            image_ci.format <= vk::Format::eBc7SrgbBlock;
        const float priority =
            is_render_target ? 1.0f : ((is_storage && !is_block_fmt) ? 0.5f : 0.25f);
        const VmaAllocationCreateInfo alloc_ci = {
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | dedicated,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            // Pin active render/depth targets at max priority (1.0), non-BC compute targets at
            // 0.5, and streamed world/BC textures at 0.25 so WDDM never demotes active HDR/G-Buffer
            // targets to System RAM ahead of world textures or UI copies.
            .priority = priority,
        };
        result = vmaCreateImage(allocator, &vk_create_info, &alloc_ci, &handle, &allocation,
                                &alloc_info);
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            // Soft budget enforcement (`WITHIN_BUDGET_BIT`) or dedicated allocation can reject an
            // image during transient VRAM/GTT spikes on 2-4 GB GPUs and low-RAM iGPUs. Retry
            // without the soft budget cap and dedicated bit so VMA can reuse blocks or spill to
            // GTT/system memory instead of crashing.
            VmaAllocationCreateInfo fallback_ci = alloc_ci;
            fallback_ci.flags &= ~(VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT |
                                   VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
            result = vmaCreateImage(allocator, &vk_create_info, &fallback_ci, &handle, &allocation,
                                    &alloc_info);
            if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
                fallback_ci.usage = VMA_MEMORY_USAGE_AUTO;
                result = vmaCreateImage(allocator, &vk_create_info, &fallback_ci, &handle,
                                        &allocation, &alloc_info);
            }
        }
    }
    ASSERT_MSG(result == VK_SUCCESS, "image allocation: {}", vk::to_string(vk::Result{result}));
    image = handle;
    size_bytes = alloc_info.size;
    BbStats::vk_image_bytes.fetch_add(size_bytes, std::memory_order_relaxed);
}

void HostImage::Destroy() {
    if (!image) {
        return;
    }
    BbStats::vk_image_bytes.fetch_sub(size_bytes, std::memory_order_relaxed);
    vmaDestroyImage(allocator, image, allocation);
    image = vk::Image{};
    allocation = {};
}

bool Image::IsQualifyingWorldBc(const ImageInfo& info) noexcept {
    return info.props.is_block && !info.props.is_depth && !info.props.is_volume &&
           info.num_samples == 1 && info.resources.layers == 1 &&
           (info.type == Gcn::ImageType::Color2D || info.type == Gcn::ImageType::Color2DArray) &&
           info.size.width >= 128u && info.size.height >= 128u && info.resources.levels >= 5u;
}

u8 Image::ComputeDesiredHostMipOffset(const ImageInfo& info, int tq) noexcept {
    tq = std::clamp(tq, 0, 3);
    if (tq > 0 && IsQualifyingWorldBc(info)) {
        return static_cast<u8>(std::min<u32>(static_cast<u32>(tq), info.resources.levels - 2u));
    }
    return 0u;
}

bool Image::IsCsmShadowAtlas(const ImageInfo& info) noexcept {
    return info.props.is_depth && !info.props.has_stencil && !info.props.is_block &&
           !info.props.is_volume && info.num_samples == 1 && info.resources.levels == 1 &&
           info.resources.layers == 1 && info.size.width == 4096u && info.size.height == 4096u;
}

u32 Image::ComputeDesiredCsmExtent(int sq, u32 max_dim) noexcept {
    sq = std::clamp(sq, 0, 4);
    if (sq == 0) {
        return 4u; // Off: tiny 4x4 depth map cleared to 1.0 (frees 64 MiB VRAM + unshadowed forward shaders)
    }
    if (sq == 1) {
        return 1024u; // Low: 1024x1024 (512x512 per cascade, 16x fewer pixels, saves 60 MiB VRAM)
    }
    if (sq == 3) {
        return std::min(6144u, std::max(4096u, max_dim)); // High: 6144x6144 (3K per cascade + crisp AA blur)
    }
    if (sq == 4) {
        return std::min(8192u, std::max(4096u, max_dim)); // Ultra: 8192x8192 (4K per cascade + raw razor-sharp)
    }
    return 4096u; // Default: native 4096x4096 (2048x2048 per cascade)
}

Image::Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, const ImageInfo& info_)
    : guest_begin{info_.guest_address}, guest_end{info_.guest_address + info_.guest_size},
      info{info_}, runtime{&runtime_}, slot_image_views{&slot_image_views_} {
    BbStats::Timer timer{BbStats::t_image_create};
    if (info.pixel_format == vk::Format::eUndefined) {
        return; // a placeholder (a stencil image's address)
    }
    image_uid = next_uid.Next();
    mip_hashes.resize(std::min<size_t>(info.resources.levels, mip_hashes.capacity()));

    vk::ImageCreateFlags create_flags =
        vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage;
    if (info.props.is_volume) {
        create_flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            create_flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        create_flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }
    usage_flags = UsageOf(instance, info);
    format_features = FeaturesOf(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    const vk::Format format = instance.GetSupportedFormat(info.pixel_format, format_features);
    const vk::ImageType vk_type = VulkanType(info.type);
    // Block-compressed images request eStorage alongside eExtendedUsage only so uncompressed
    // texel views can compute-clear them; AMD drivers reject eStorage in getImageFormatProperties2
    // on compressed formats like Bc6HUfloatBlock (which are never multisampled anyway).
    const vk::ImageUsageFlags query_usage =
        info.props.is_block ? (usage_flags & ~vk::ImageUsageFlagBits::eStorage) : usage_flags;
    const auto properties = instance.GetPhysicalDevice().getImageFormatProperties2(
        vk::PhysicalDeviceImageFormatInfo2{
            .format = format,
            .type = vk_type,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = query_usage,
            .flags = create_flags,
        });
    if (properties.result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} unsupported (flags {}, usage {})",
                  vk::to_string(format), vk::to_string(vk_type), vk::to_string(create_flags),
                  vk::to_string(usage_flags));
    }
    supported_samples = properties.result == vk::Result::eSuccess
                            ? properties.value.imageFormatProperties.sampleCounts
                            : vk::SampleCountFlagBits::e1;

    const int tq =
        std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3);
    host_mip_offset = ComputeDesiredHostMipOffset(info, tq);
    u32 host_w = std::max(info.size.width >> host_mip_offset, 1u);
    u32 host_h = std::max(info.size.height >> host_mip_offset, 1u);
    if (IsCsmShadowAtlas(info)) {
        const int sq =
            std::clamp(BbSettings::Get().shadow_quality.load(std::memory_order_relaxed), 0, 4);
        const u32 max_dim = std::min(instance.GetMaxFramebufferWidth(),
                                     instance.GetMaxFramebufferHeight());
        const u32 csm_ext = ComputeDesiredCsmExtent(sq, max_dim);
        host_w = csm_ext;
        host_h = csm_ext;
    }
    const u32 host_levels = HostMipLevels();

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = HostImage{instance.GetDevice(), instance.GetAllocator()};
    const VmaPool bc_pool =
        IsQualifyingWorldBc(info) ? instance.GetActiveWorldBcPool() : VK_NULL_HANDLE;
    const bool share_hdr_async =
        instance.ShareHdrWithAsyncCompute() &&
        format == vk::Format::eR16G16B16A16Sfloat && vk_type == vk::ImageType::e2D &&
        !info.props.is_depth && !info.props.is_block && info.num_samples == 1u &&
        host_levels == 1u && info.resources.layers == 1u && host_w >= 640u && host_h >= 360u &&
        bool(usage_flags & vk::ImageUsageFlagBits::eColorAttachment);
    const auto& async_families = instance.GetGfxAsyncQueueFamilies();
    backing->image.Create(
        vk::ImageCreateInfo{
            .flags = create_flags,
            .imageType = vk_type,
            .format = format,
            .extent{host_w, host_h, info.size.depth},
            .mipLevels = host_levels,
            .arrayLayers = info.resources.layers,
            .samples = Vulkan::GcnToVk::NumSamples(info.num_samples, supported_samples),
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage_flags,
            .sharingMode = share_hdr_async ? vk::SharingMode::eConcurrent
                                           : vk::SharingMode::eExclusive,
            .queueFamilyIndexCount = share_hdr_async ? 2u : 0u,
            .pQueueFamilyIndices = share_hdr_async ? async_families.data() : nullptr,
            .initialLayout = vk::ImageLayout::eUndefined,
        },
        bc_pool);
    Vulkan::SetObjectName(instance.GetDevice(), GetImage(),
                          "image {}x{}x{} {} {} {:#x}+{:#x} L{} M{}(+{}) S{}",
                          host_w, host_h, info.size.depth, Gcn::NameOf(info.tile_mode),
                          vk::to_string(info.pixel_format), info.guest_address, info.guest_size,
                          info.resources.layers, host_levels, u32(host_mip_offset),
                          info.num_samples);
}

Image::~Image() = default;

namespace {

std::shared_mutex& MtViewInsertMutex() noexcept {
    static std::shared_mutex m;
    return m;
}
} // namespace

ImageView& Image::FindView(const ImageViewInfo& view_info, bool ensure_guest_samples) {
    if (ensure_guest_samples && (backing->num_samples > 1) != (info.num_samples > 1)) {
        runtime->SetBackingSamples(this, info.num_samples);
    }
    auto& infos = backing->image_view_infos;
    auto& ids = backing->image_view_ids;
    if (backing->last_view < infos.size() && infos[backing->last_view] == view_info) {
        return (*slot_image_views)[ids[backing->last_view]];
    }
    if (const auto it = std::ranges::find(infos, view_info); it != infos.end()) {
        backing->last_view = u32(it - infos.begin());
        return (*slot_image_views)[ids[backing->last_view]];
    }
    std::unique_lock lk{MtViewInsertMutex()};
    const ImageViewId id = slot_image_views->insert(runtime->GetInstance(), view_info, *this);
    infos.push_back(view_info);
    ids.push_back(id);
    return (*slot_image_views)[id];
}

vk::ImageView Image::TryFindExistingViewMt(const ImageViewInfo& view_info) const noexcept {
    if (!backing || !slot_image_views ||
        (backing->num_samples > 1) != (info.num_samples > 1)) {
        return {};
    }
    std::shared_lock lk{MtViewInsertMutex()};
    const auto& infos = backing->image_view_infos;
    const auto& ids = backing->image_view_ids;
    const size_t n = std::min(infos.size(), ids.size());
    for (size_t i = 0; i < n; ++i) {
        if (infos[i] == view_info && slot_image_views->is_allocated(ids[i])) {
            return *(*slot_image_views)[ids[i]].image_view;
        }
    }
    return {};
}

void Image::GetBarriers(Barriers& out, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage, std::optional<SubresourceRange> range) {
    auto& whole = backing->state;
    auto& parts = backing->subresource_states;
    const bool covers_all_host_mips =
        range && range->base.level <= host_mip_offset &&
        range->base.level + range->extent.levels >= info.resources.levels &&
        range->base.layer == 0 && range->extent.layers == info.resources.layers;
    const bool partial = range && !covers_all_host_mips;
    const State target{dst_stage, dst_mask, dst_layout};
    const auto barrier = [&](const State& from, u32 level, u32 levels, u32 layer, u32 layers) {
        out.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = from.pl_stage,
            .srcAccessMask = from.access_mask,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = from.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{aspect_mask, level, levels, layer, layers},
        });
    };

    if (parts.empty()) {
        if (!NeedsBarrier(whole, dst_layout, dst_mask, dst_stage)) {
            whole.pl_stage |= dst_stage;
            whole.access_mask |= dst_mask;
            whole.layout = dst_layout;
            return;
        }
        if (!partial) {
            backing->settled = false;
            const bool read_stage_widen = whole.layout == dst_layout &&
                                          whole.access_mask == dst_mask &&
                                          !bool(whole.access_mask & WriteAccess);
            barrier(whole, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS);
            if (read_stage_widen) {
                whole.pl_stage |= dst_stage;
            } else {
                whole = target;
            }
            return;
        }
    }

    // Per level and layer: the parts in the range (all of them when the whole image goes to
    // one state again), runs of layers in the same state in one barrier each.
    const u32 num_layers = info.resources.layers;
    static const bool barrier_stats = [] {
        const char* env = std::getenv("BB_BARRIER_STATS");
        return env && env[0] == '1';
    }();
    if (barrier_stats) {
        // BB_BARRIER_STATS=1 (diagnostics): images whose subresource states cost the most.
        struct Row {
            u64 calls = 0, partial = 0, visited = 0, fills = 0;
            std::string what;
        };
        static std::mutex mutex;
        static std::unordered_map<u64, Row> rows;
        static auto last = std::chrono::steady_clock::now();
        std::scoped_lock lk{mutex};
        auto& row = rows[info.guest_address ^ (u64(info.resources.layers) << 48)];
        if (row.what.empty()) {
            row.what = fmt::format("{:#x} {}x{}x{} {} levels {} layers {} type {}", info.guest_address,
                                   info.size.width, info.size.height, info.size.depth,
                                   vk::to_string(info.pixel_format), info.resources.levels,
                                   info.resources.layers, u32(info.type));
        }
        ++row.calls;
        row.partial += partial;
        row.fills += parts.empty() ? info.resources.levels * num_layers : 0;
        row.visited += partial ? u64(range->extent.levels) * range->extent.layers
                               : u64(info.resources.levels) * num_layers;
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds(10)) {
            last = std::chrono::steady_clock::now();
            std::vector<std::pair<u64, const Row*>> top;
            for (const auto& [key, r] : rows) {
                top.emplace_back(r.visited + r.fills, &r);
            }
            std::ranges::sort(top, std::greater{}, &std::pair<u64, const Row*>::first);
            std::printf("Barrier stats (10 s, subresource walks):\n");
            for (size_t i = 0; i < top.size() && i < 10; ++i) {
                const Row& r = *top[i].second;
                std::printf("  %s: %llu calls (%llu partial), %llu visited, %llu filled\n",
                            r.what.c_str(), (unsigned long long)r.calls,
                            (unsigned long long)r.partial, (unsigned long long)r.visited,
                            (unsigned long long)r.fills);
            }
            rows.clear();
        }
    }
    const u32 max_levels = info.resources.levels;
    const size_t expected_parts = size_t(max_levels) * size_t(num_layers);
    if (parts.size() != expected_parts) {
        parts.assign(expected_parts, whole);
    }
    SubresourceRange walk = partial ? *range : SubresourceRange{{}, info.resources};
    if (walk.base.level >= max_levels || walk.base.layer >= num_layers ||
        walk.base.level + walk.extent.levels > max_levels ||
        walk.base.layer + walk.extent.layers > num_layers) {
        static u32 clamp_logs = 0;
        if (clamp_logs < 16) {
            ++clamp_logs;
            LOG_WARNING(Render_Vulkan,
                        "Image::GetBarriers clamped out-of-range subresource "
                        "m{}+{} l{}+{} to image L{}x{} ({:#x} {}x{})",
                        walk.base.level, walk.extent.levels, walk.base.layer, walk.extent.layers,
                        max_levels, num_layers, info.guest_address, info.size.width,
                        info.size.height);
        }
        walk.base.level = std::min(walk.base.level, max_levels > 0 ? max_levels - 1u : 0u);
        walk.base.layer = std::min(walk.base.layer, num_layers > 0 ? num_layers - 1u : 0u);
        walk.extent.levels = std::min(walk.extent.levels, max_levels - walk.base.level);
        walk.extent.layers = std::min(walk.extent.layers, num_layers - walk.base.layer);
    }
    if (backing->settled && backing->settled_range == walk && backing->settled_state == target &&
        !NeedsBarrier(target, dst_layout, dst_mask, dst_stage)) {
        whole = target;
        return;
    }
    const u32 first_level = walk.base.level;
    const u32 end_level = first_level + walk.extent.levels;
    const u32 first_layer = walk.base.layer;
    const u32 end_layer = first_layer + walk.extent.layers;
    for (u32 level = first_level; level < end_level; ++level) {
        for (u32 layer = first_layer; layer < end_layer;) {
            const u32 index = level * num_layers + layer;
            ASSERT(index < parts.size());
            const State from = parts[index];
            u32 run = 1;
            while (layer + run < end_layer && parts[index + run] == from) {
                ++run;
            }
            if (level >= host_mip_offset && NeedsBarrier(from, dst_layout, dst_mask, dst_stage)) {
                barrier(from, level - host_mip_offset, 1, layer, run);
            }
            std::fill_n(parts.begin() + index, run, target);
            layer += run;
        }
    }
    if (!partial) {
        parts.clear(); // all in one state: whole-image transitions again
    }
    backing->settled = partial;
    backing->settled_range = walk;
    backing->settled_state = target;
    whole = target;
}

Image::State Image::GetSubresourceState(u32 mip, u32 layer) const noexcept {
    const auto& parts = backing->subresource_states;
    if (parts.empty()) {
        return backing->state;
    }
    const u32 idx = mip * info.resources.layers + layer;
    return idx < parts.size() ? parts[idx] : backing->state;
}

void Image::SetSubresourceState(u32 mip, u32 layer, const State& st) {
    auto& parts = backing->subresource_states;
    if (parts.empty()) {
        parts.assign(info.resources.levels * info.resources.layers, backing->state);
    }
    const u32 idx = mip * info.resources.layers + layer;
    if (idx < parts.size()) {
        parts[idx] = st;
    }
    backing->settled = false;
}

} // namespace VideoCore
