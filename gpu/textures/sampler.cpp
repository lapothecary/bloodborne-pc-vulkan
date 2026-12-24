// SPDX-License-Identifier: GPL-2.0-or-later
#include "textures/sampler.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "common/logging/log.h"
#include "render/gcn_to_vk.h"
#include "render/vk_bindless_registry.h"
#include "vulkan/instance.h"

namespace VideoCore {

namespace {

u64 HashSamplerCreateInfo(const vk::SamplerCreateInfo& ci,
                          const vk::SamplerCustomBorderColorCreateInfoEXT* custom) noexcept {
    u64 h = 0xcbf29ce484222325ULL;
    auto mix_u32 = [&h](u32 v) noexcept {
        h ^= v;
        h *= 0x100000001b3ULL;
    };
    auto mix_f32 = [&mix_u32](float f) noexcept {
        u32 bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        if (bits == 0x80000000u) {
            bits = 0u; // normalize -0.0f -> +0.0f
        }
        mix_u32(bits);
    };
    mix_u32(static_cast<u32>(ci.magFilter));
    mix_u32(static_cast<u32>(ci.minFilter));
    mix_u32(static_cast<u32>(ci.mipmapMode));
    mix_u32(static_cast<u32>(ci.addressModeU));
    mix_u32(static_cast<u32>(ci.addressModeV));
    mix_u32(static_cast<u32>(ci.addressModeW));
    mix_f32(ci.mipLodBias);
    mix_u32(static_cast<u32>(ci.anisotropyEnable));
    mix_f32(ci.maxAnisotropy);
    mix_u32(static_cast<u32>(ci.compareEnable));
    mix_u32(static_cast<u32>(ci.compareOp));
    mix_f32(ci.minLod);
    mix_f32(ci.maxLod);
    mix_u32(static_cast<u32>(ci.borderColor));
    mix_u32(static_cast<u32>(ci.unnormalizedCoordinates));
    if (custom != nullptr) {
        mix_u32(1u);
        for (int i = 0; i < 4; ++i) {
            mix_f32(custom->customBorderColor.float32[i]);
        }
    }
    h ^= h >> 33u;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33u;
    return h != 0u ? h : 1u;
}

} // namespace

Sampler::Sampler(const Vulkan::Instance& instance, const Gcn::Sampler& sampler,
                 Gcn::BorderColorBuffer border_color_base, bool is_depth, float extra_lod_bias) {
    namespace ToVk = Vulkan::GcnToVk;
    const bool anisotropic = instance.IsAnisotropicFilteringSupported() &&
                             (Gcn::IsAnisoFilter(sampler.xy_mag_filter) ||
                              Gcn::IsAnisoFilter(sampler.xy_min_filter));
    vk::BorderColor border = ToVk::BorderColor(sampler.border_color_type);
    if (border == vk::BorderColor::eFloatCustomEXT && !instance.IsCustomBorderColorSupported()) {
        LOG_WARNING(Render_Vulkan, "no custom border colors: opaque black instead");
        border = vk::BorderColor::eFloatOpaqueBlack;
    }
    // Custom border colors: four floats each in the table TA_BC_BASE points at.
    vk::SamplerCustomBorderColorCreateInfoEXT custom{};
    if (border == vk::BorderColor::eFloatCustomEXT) {
        const auto* table = border_color_base.Address<const std::array<float, 4>*>();
        custom.customBorderColor = vk::ClearColorValue{table[sampler.border_color_ptr]};
        custom.format = vk::Format::eR32G32B32A32Sfloat;
    }
    const float max_bias = instance.MaxSamplerLodBias();
    const vk::SamplerCreateInfo create_info = {
        .pNext = border == vk::BorderColor::eFloatCustomEXT ? &custom : nullptr,
        .magFilter = ToVk::Filter(sampler.xy_mag_filter),
        .minFilter = ToVk::Filter(sampler.xy_min_filter),
        .mipmapMode = ToVk::MipFilter(sampler.mip_filter),
        .addressModeU = ToVk::ClampMode(sampler.clamp_x),
        .addressModeV = ToVk::ClampMode(sampler.clamp_y),
        .addressModeW = ToVk::ClampMode(sampler.clamp_z),
        .mipLodBias = std::clamp(sampler.LodBias() + extra_lod_bias, -max_bias, max_bias),
        .anisotropyEnable = anisotropic,
        .maxAnisotropy =
            anisotropic ? std::clamp(sampler.MaxAniso(), 1.0f, instance.MaxSamplerAnisotropy())
                        : 1.0f,
        .compareEnable = is_depth,
        .compareOp = ToVk::DepthCompare(sampler.depth_compare_func),
        .minLod = sampler.MinLod(),
        .maxLod = sampler.MaxLod(),
        .borderColor = border,
        .unnormalizedCoordinates = false, // the shaders scale unnormalized coordinates
    };
    auto [result, created] = instance.GetDevice().createSamplerUnique(create_info);
    ASSERT_MSG(result == vk::Result::eSuccess, "sampler: {}", vk::to_string(result));
    handle = std::move(created);

    bindless_sampler_key = HashSamplerCreateInfo(
        create_info, border == vk::BorderColor::eFloatCustomEXT ? &custom : nullptr);
    bindless_sampler_slot =
        Vulkan::BindlessRegistry::RegisterSamplerGlobal(bindless_sampler_key, *handle);
}

Sampler::Sampler(Sampler&& other) noexcept
    : lru_id{other.lru_id}, bindless_sampler_slot{other.bindless_sampler_slot},
      handle{std::move(other.handle)}, bindless_sampler_key{other.bindless_sampler_key} {
    other.bindless_sampler_slot = Vulkan::kInvalidBindlessSlot;
    other.bindless_sampler_key = 0;
}

Sampler& Sampler::operator=(Sampler&& other) noexcept {
    if (this != &other) {
        if (bindless_sampler_slot != Vulkan::kInvalidBindlessSlot && handle) {
            Vulkan::BindlessRegistry::UnregisterSamplerGlobal(bindless_sampler_key, *handle);
        }
        lru_id = other.lru_id;
        handle = std::move(other.handle);
        bindless_sampler_slot = other.bindless_sampler_slot;
        bindless_sampler_key = other.bindless_sampler_key;
        other.bindless_sampler_slot = Vulkan::kInvalidBindlessSlot;
        other.bindless_sampler_key = 0;
    }
    return *this;
}

Sampler::~Sampler() {
    if (bindless_sampler_slot != Vulkan::kInvalidBindlessSlot && handle) {
        Vulkan::BindlessRegistry::UnregisterSamplerGlobal(bindless_sampler_key, *handle);
        bindless_sampler_slot = Vulkan::kInvalidBindlessSlot;
        bindless_sampler_key = 0;
    }
}

} // namespace VideoCore
