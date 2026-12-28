// SPDX-License-Identifier: GPL-2.0-or-later
// bbport textures: how a binding sees an image: view type, format, levels and layers, swizzle.
#pragma once

#include "gcn/regs_targets.h"
#include "gcn/sharps.h"
#include "textures/types.h"
#include "vulkan/vk_common.h"

namespace Shader {
struct ImageResource;
}

namespace Vulkan {
class Instance;
}

namespace VideoCore {

struct ImageViewInfo {
    ImageViewInfo() = default;
    /// A texture or storage image binding.
    ImageViewInfo(const Gcn::Image& image, const Shader::ImageResource& desc) noexcept;
    /// A color target.
    explicit ImageViewInfo(const Gcn::ColorBuffer& buffer) noexcept;
    /// A depth target.
    ImageViewInfo(const Gcn::DepthBuffer& buffer, Gcn::DepthView view, Gcn::DepthControl control);

    Gcn::ImageType type = Gcn::ImageType::Color2D;
    vk::Format format = vk::Format::eR8G8B8A8Unorm;
    SubresourceRange range;
    vk::ComponentMapping mapping{};
    u32 min_lod = 0; ///< 4.8 fixed point
    bool is_storage = false;

    auto operator<=>(const ImageViewInfo&) const = default;
};

struct Image;

struct ImageView {
    ImageView(const Vulkan::Instance& instance, const ImageViewInfo& info, const Image& image);
    ~ImageView();
    ImageView(const ImageView&) = delete;
    ImageView& operator=(const ImageView&) = delete;
    ImageView(ImageView&& other) noexcept;
    ImageView& operator=(ImageView&& other) noexcept;

    /// Immediately detaches this view from Set 2 Bindless Registry (switches descriptor to fallback
    /// and enters gpu_timeline quarantine at CurrentTick) BEFORE Deferred destruction starts.
    void DetachBindlessEarly() noexcept;

    /// Non-destructively promotes an existing sampled 2D color view registered while `GpuModified`
    /// was temporarily set into `(guest_addr, is_srgb)` Bindless lookup once `MarkDirectImmutableAsset`
    /// clears `GpuModified` (updates `bindless_guest_addr` so teardown unregisters cleanly).
    void PromoteBindlessFromGpuRt(const Image& image) noexcept;

    [[nodiscard]] u32 BindlessTextureSlot() const noexcept { return bindless_tex_slot; }
    [[nodiscard]] bool BindlessIsSrgb() const noexcept { return bindless_is_srgb; }

    ImageViewInfo info;
    vk::UniqueImageView image_view;
    u32 bindless_tex_slot = 0xFFFFFFFFu;
    VAddr bindless_guest_addr = 0;
    vk::Format bindless_vk_format = vk::Format::eUndefined;
    bool bindless_is_srgb = false;
};

} // namespace VideoCore
