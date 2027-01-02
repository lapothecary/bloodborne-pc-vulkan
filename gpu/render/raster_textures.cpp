// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Rasterizer, texture and sampler binding with the memoized descriptions, lookups and texture
// sets.

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <unordered_map>
#include <chrono>
#include "bbport_button_prompts.h"
#include "bbport_portrait_remaster.h"
#include "bbport_settings.h"
#include <unordered_set>
#include <mutex>
#include "render/raster_internal.h"
#include "render/vk_portrait_studio.h"
#include "shader/backend/spirv/native_shaders.h"
#include "textures/direct_textures.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

namespace Vulkan {

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const Gcn::Image& raw_sharp,
                                                                   const Shader::ImageResource& res,
                                                                   u64 hash) {
    Gcn::Image sharp = raw_sharp;
    reinterpret_cast<u32*>(&sharp)[7] = 0u;
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 tq_bits =
        static_cast<u32>(BbPortraitRemaster::HasActiveProfileBake()
                             ? 0
                             : std::clamp(
                                   BbSettings::Get().texture_quality.load(std::memory_order_relaxed),
                                   0, 3))
        << 4;
    const u32 flags =
        u32(res.is_written) | (u32(res.is_depth) << 1) | (u32(res.is_array) << 2) | tq_bits;
    // Two-way set associative: a frame binds a few thousand distinct T#s.
    auto* set = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
    const auto matches = [&](const ImageDescCacheEntry& e) {
        return e.flags == flags && e.sharp == key;
    };
    const bool disabled = BbToggle::Disabled(BbToggle::ImageDescCache);
    ImageDescCacheEntry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Replace the least recently used way that no binding of this call points at.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (bind_epoch != 0 && slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (bind_epoch != 0 && slot->pinned == bind_epoch &&
            image_desc_overflow.size() < image_desc_overflow.capacity()) {
            slot = &image_desc_overflow.emplace_back();
        }
    }
    slot->last_use = ++desc_use_counter;
    auto& entry = *slot;
    if (entry.flags != flags || entry.sharp != key ||
        BbToggle::Disabled(BbToggle::ImageDescCache)) {
        entry.desc = VideoCore::TextureCache::ImageDesc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.srv_gen8 = 0;
        entry.found_direct_immutable = false;
        entry.found_generation = ~0ULL;
        entry.found_uid = 0;
        entry.view_memo = {};
    }
    return entry;
}

Rasterizer::ImageDescCacheEntry& Rasterizer::ResolveImageDescEntry(
    const Gcn::Image& clean_sharp, u16 srv_uid, u8 srv_gen8, const Shader::ImageResource& res,
    const u64* prepared_hash) {
    if (srv_uid != 0 && srv_gen8 != 0 && native_srv_cache &&
        !BbToggle::Disabled(BbToggle::ImageDescCache)) {
        const u32 tq_bits =
            static_cast<u32>(BbPortraitRemaster::HasActiveProfileBake()
                                 ? 0
                                 : std::clamp(BbSettings::Get().texture_quality.load(
                                                  std::memory_order_relaxed),
                                              0, 3))
            << 4;
        const u32 flags =
            u32(res.is_written) | (u32(res.is_depth) << 1) | (u32(res.is_array) << 2) | tq_bits;
        auto& entry = native_srv_cache[srv_uid];
        if (entry.srv_gen8 == srv_gen8 && entry.flags == flags) [[likely]] {
            return entry;
        }
        if (entry.pinned != bind_epoch || bind_epoch == 0) {
            entry.desc = VideoCore::TextureCache::ImageDesc{clean_sharp, res};
            std::memcpy(entry.sharp.data(), &clean_sharp, sizeof(entry.sharp));
            entry.flags = flags;
            entry.srv_gen8 = srv_gen8;
            entry.found_direct_immutable = false;
            entry.found_generation = ~0ULL;
            entry.found_uid = 0;
            entry.view_memo = {};
            return entry;
        }
    }
    return prepared_hash ? CachedImageDescEntry(clean_sharp, res, *prepared_hash)
                         : CachedImageDescEntry(clean_sharp, res);
}

bool Rasterizer::TransitSampled(VideoCore::Image& image,
                                const VideoCore::TextureCache::ImageDesc& desc,
                                const VideoCore::Image::Binding& binding, bool is_storage) {
    constexpr auto ShaderStages =
        vk::PipelineStageFlagBits2::eAllGraphics | vk::PipelineStageFlagBits2::eComputeShader;
    // Also a storage image of this draw (its own descriptor) or a render target (a feedback
    // loop): the whole image in the general or feedback loop layout. Depth images are never
    // storage, and a feedback loop makes no sense for them.
    if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
        if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
            return runtime.Transit(&image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                                   vk::PipelineStageFlagBits2::eAllGraphics,
                                   vk::AccessFlagBits2::eShaderRead);
        }
        return runtime.Transit(&image, vk::ImageLayout::eGeneral,
                               ShaderStages,
                               vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    }
    if (is_storage) {
        return runtime.Transit(&image, vk::ImageLayout::eGeneral,
                               ShaderStages,
                               vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                               desc.view_info.range);
    }
    const auto read_access =
        image.info.props.is_depth
            ? (vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eShaderRead)
            : vk::AccessFlagBits2::eShaderRead;
    return runtime.Transit(&image,
                           image.info.props.is_depth ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                     : vk::ImageLayout::eShaderReadOnlyOptimal,
                           ShaderStages,
                           read_access, desc.view_info.range);
}

bool Rasterizer::TryBindTexturesFastOnHelper(const Shader::Info& stage,
                                             const PreparedStage* prepared,
                                             const u32* stage_flat, Gcn::BorderColorBuffer bc_base,
                                             Shader::Backend::Bindings binding, u32 write_index,
                                             u16 pure_cube_sampler_mask) {
    const u32 stage_img_cnt = static_cast<u32>(stage.images.size());
    const u32 stage_smp_cnt = static_cast<u32>(stage.samplers.size());
    if (stage_img_cnt == 0u && stage_smp_cnt == 0u) {
        return true;
    }
    if (ui_pass_started || !native_srv_fast_cache || !native_sampler_cache ||
        BbSettings::Get().dbg_draw_bisect.load(std::memory_order_relaxed) ||
        BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed) ||
        BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed)) {
        return false;
    }
    if (image_infos.size() + stage_img_cnt + stage_smp_cnt > image_infos.capacity()) [[unlikely]] {
        return false;
    }
    const size_t saved_img_sz = image_infos.size();
    const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();

    for (u32 i = 0; i < stage_img_cnt; ++i) {
        const auto& res = stage.images[i];
        if (res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            image_infos.resize(saved_img_sz);
            return false;
        }
        const Gcn::Image tsharp =
            prepared ? prepared->image_sharps[i] : res.GetSharpDirect(stage_flat);
        const u32 dw7 = reinterpret_cast<const u32*>(&tsharp)[7];
        if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic) {
            image_infos.resize(saved_img_sz);
            return false;
        }
        const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
        if (uid == 0u) [[unlikely]] {
            image_infos.resize(saved_img_sz);
            return false;
        }
        u64 qw0 = 0;
        std::memcpy(&qw0, &tsharp, sizeof(u64));
        if (stage.sw_stage == Shader::SwStage::Fragment &&
            BbPortraitRemaster::IsRegisteredTargetFast((qw0 & 0x0000003fffffffffull) << 8)) {
            image_infos.resize(saved_img_sz);
            return false;
        }
        const auto& fe = native_srv_fast_cache[uid];
        const u8 tq_bits = static_cast<u8>(
            std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
            << 4);
        const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;
        if (fe.res_flags_valid != (rflags | 1u) || fe.dw7_tag != dw7 || fe.qw0 != qw0 ||
            fe.imm_epoch16 != cur_imm_epoch16) {
            image_infos.resize(saved_img_sz);
            return false;
        }
        texture_cache.NoteMtImageAccess(fe.id);
        image_infos.emplace_back(VK_NULL_HANDLE, fe.view,
                                 vk::ImageLayout::eShaderReadOnlyOptimal);
    }

    if (stage_smp_cnt != 0u) {
        const u32 color_bias_bits = std::bit_cast<u32>(sampler_lod_bias);
        const bool aniso_off = BbToggle::Disabled(BbToggle::ForcedAniso);
        const u8 forced_aniso =
            aniso_off
                ? u8(0)
                : u8(std::clamp(BbSettings::Get().anisotropic.load(std::memory_order_relaxed), 0,
                                16));
        const u64 cur_evict_gen = texture_cache.SamplerEvictGeneration();
        for (u32 s = 0; s < stage_smp_cnt; ++s) {
            const auto& sampler = stage.samplers[s];
            const Gcn::Sampler ssharp =
                prepared ? prepared->sampler_sharps[s] : sampler.GetSharpDirect(stage_flat);
            const bool cube_clamp =
                s < 16u && ((pure_cube_sampler_mask >> s) & 1u) != 0u;
            const u32 variant = SamplerLodBiasPolicy::SelectStageBVariant(
                sampler.is_depth, pipeline_is_compute, sampler.no_lod_bias, cube_clamp);
            const u32 dw3 = reinterpret_cast<const u32*>(&ssharp)[3];
            if (((dw3 >> 24) & 0x3Fu) != VideoCore::DirectTextures::kSamplerTagMagic) {
                image_infos.resize(saved_img_sz);
                return false;
            }
            const u32 cand_uid = (dw3 >> 12) & 0xFFFu;
            if (cand_uid == 0u || cand_uid >= VideoCore::DirectTextures::kMaxNativeSamplers) {
                image_infos.resize(saved_img_sz);
                return false;
            }
            const auto& sc = native_sampler_cache[cand_uid];
            if (!sc.handles[variant] || sc.tagged_sharp != ssharp ||
                sc.touched_ticks[variant] != cur_evict_gen || sc.forced_aniso != forced_aniso ||
                sc.forced_aniso_off != aniso_off ||
                (SamplerLodBiasPolicy::StageBVariantUsesLodBias(variant) &&
                 sc.bias_bits != color_bias_bits) ||
                sc.bc_base.base_addr != bc_base.base_addr) {
                image_infos.resize(saved_img_sz);
                return false;
            }
            image_infos.push_back(sc.desc_infos[variant]);
        }
    }

    for (u32 i = 0; i < stage_img_cnt; ++i) {
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &image_infos[saved_img_sz + i],
        };
    }
    for (u32 s = 0; s < stage_smp_cnt; ++s) {
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &image_infos[saved_img_sz + stage_img_cnt + s],
        };
    }
    BbStats::native_tex_hits.fetch_add(stage_img_cnt + stage_smp_cnt, std::memory_order_relaxed);
    return true;
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper, const Gcn::Image* override_sharps,
                              bool bind_samplers, u16 pure_cube_sampler_mask) {
    pending_portrait_sampler = VK_NULL_HANDLE;
    const bool bisect_cap_ps =
        (!on_helper && stage.sw_stage == Shader::SwStage::Fragment &&
         (BbSettings::Get().dbg_draw_bisect.load(std::memory_order_relaxed) ||
          BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed) ||
          BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed)));
    std::array<u8, BbDrawBisect::kMaxLegacyDrawTextures> bisect_ps_subst{};
    if (bisect_cap_ps) [[unlikely]] {
        dbg_bisect_ps_tex_count = 0u;
    }
    if (stage.images.empty()) {
        if (bind_samplers && !stage.samplers.empty()) {
            BB_SECTION(BindTextures);
            BindSamplers(stage, prepared, binding, write_index, pure_cube_sampler_mask);
        }
        return;
    }
    BB_SECTION(BindTextures);
    const u32 first_image_idx = image_infos.size();
    struct BisectPsTexScopeGuard {
        Rasterizer* self;
        const Shader::Info* st;
        const PreparedStage* prep;
        const Gcn::Image* ovr;
        const u8* subst;
        u32 base_info_idx;
        ~BisectPsTexScopeGuard() noexcept {
            if (!self) {
                return;
            }
            const u32 n = static_cast<u32>(st->images.size());
            const u32 cap = std::min<u32>(n, BbDrawBisect::kMaxLegacyDrawTextures);
            u32 out_n = 0u;
            for (u32 i = 0u; i < cap; ++i) {
                const auto& res = st->images[i];
                Gcn::Image ts = ovr ? ovr[i] : (prep ? prep->image_sharps[i] : res.GetSharp(*st));
                u8 dummy_gen = 0u;
                (void)VideoCore::DirectTextures::UnpackAndCleanSrv(ts, dummy_gen);
                const u64 va = ts.Address();
                if (va == 0u || !ts.Valid()) {
                    continue;
                }
                BbDrawBisect::LegacyDrawTexCapture c{};
                c.slot_idx = static_cast<u8>(i);
                c.guest_va = va;
                c.width = u32(ts.width) + 1u;
                c.height = u32(ts.height) + 1u;
                c.data_fmt = static_cast<u8>(ts.data_format);
                c.num_fmt = static_cast<u8>(ts.num_format);
                c.img_type = static_cast<u8>(ts.type);
                c.mip_count = static_cast<u8>((ts.last_level >= ts.base_level)
                                                  ? (ts.last_level - ts.base_level + 1u)
                                                  : 1u);
                c.is_srgb = (Gcn::NumberFormat(ts.num_format) == Gcn::NumberFormat::Srgb) ? 1u : 0u;
                c.is_depth = res.is_depth ? 1u : 0u;
                c.is_written = res.is_written ? 1u : 0u;
                c.view_subst_kind = subst ? subst[i] : 0u;
                if (base_info_idx + i < self->image_infos.size()) {
                    c.vk_view_handle = reinterpret_cast<u64>(
                        static_cast<VkImageView>(self->image_infos[base_info_idx + i].imageView));
                }
                self->dbg_bisect_ps_tex[out_n++] = c;
            }
            self->dbg_bisect_ps_tex_count = out_n;
        }
    };
    BisectPsTexScopeGuard bisect_ps_guard{bisect_cap_ps ? this : nullptr,
                                          &stage,
                                          prepared,
                                          override_sharps,
                                          bisect_cap_ps ? bisect_ps_subst.data() : nullptr,
                                          first_image_idx};
    TextureSet* set_slot = nullptr;
    u64 set_key = 0;
    std::array<Gcn::Image, TextureSet::MaxImages> local_image_sharps;
    std::array<u64, TextureSet::MaxImages> local_image_hashes;
    bool have_local_sharps = false;
    u64 local_set_key = 0;
    const u32* const stage_flat = override_sharps ? nullptr : stage.FlatUserData().data();
    const u32 stage_img_cnt = static_cast<u32>(stage.images.size());

    // Stage 3C-2: Zero-copy O(1) `NativeSrvUid` fast-path FIRST for pure-sampled immutable assets
    // (`100.0%` SRV UID coverage verified live). Reads ONLY `dw7` (`magic|gen|uid`) and `qw0`
    // (`base_addr|fmt`) directly from `stage_flat`, bypassing 32-byte `Gcn::Image` copies,
    // `ImageDescHash`, and `texture_sets` hash probes/evictions completely. Any RT/null/uncached
    // slot rewinds `image_infos` and falls through seamlessly to `BindTexturesFromSet`.
    if (!override_sharps && !on_helper && !prepared && native_srv_fast_cache &&
        !BbToggle::Disabled(BbToggle::TextureSetMemo) && !FrameCapture::Active() &&
        !(ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
          BbSettings::Get().ui_upscale.load(std::memory_order_relaxed))) [[likely]] {
        const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
        const u8 tq_bits = static_cast<u8>(
            std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
            << 4);
        bool fast_uid_ok = true;
        for (u32 i = 0; i < stage_img_cnt; ++i) {
            const auto& res = stage.images[i];
            const auto& sf = res.sharp_fetch;
            if (res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
                res.is_r128 || res.post_op != Shader::SharpFetchPostOp::None ||
                sf.load_mask != 0xFFu || sf.offsets[0] == Shader::UNKNOWN_LOCATION ||
                sf.offsets[1] == Shader::UNKNOWN_LOCATION ||
                sf.offsets[7] == Shader::UNKNOWN_LOCATION) [[unlikely]] {
                fast_uid_ok = false;
                break;
            }
            const u32 dw7 = stage_flat[sf.offsets[7]];
            if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic) [[unlikely]] {
                fast_uid_ok = false;
                break;
            }
            const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
            if (uid == 0u) [[unlikely]] {
                fast_uid_ok = false;
                break;
            }
            const u64 qw0 = static_cast<u64>(stage_flat[sf.offsets[0]]) |
                            (static_cast<u64>(stage_flat[sf.offsets[1]]) << 32);
            if (stage.sw_stage == Shader::SwStage::Fragment &&
                BbPortraitRemaster::IsRegisteredTargetFast((qw0 & 0x0000003fffffffffull) << 8)) {
                fast_uid_ok = false;
                break;
            }
            auto& fe = native_srv_fast_cache[uid];
            const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;
            if (fe.res_flags_valid != (rflags | 1u) || fe.dw7_tag != dw7 || fe.qw0 != qw0) {
                fast_uid_ok = false;
                break;
            }
            if (fe.imm_epoch16 != cur_imm_epoch16) [[unlikely]] {
                const auto& slow = native_srv_cache[uid];
                bool still_ok = false;
                if (slow.found_id == fe.id && slow.flags == rflags &&
                    texture_cache.IsRegisteredImmutable(fe.id, slow.found_uid)) {
                    const auto& img = texture_cache.GetImageUntouched(fe.id);
                    constexpr auto BadFlags = VideoCore::ImageFlagBits::Dirty |
                                              VideoCore::ImageFlagBits::GpuModified |
                                              VideoCore::ImageFlagBits::SharedHotPage;
                    still_ok =
                        img.backing && !img.binding.needs_rebind && !img.binding.is_target &&
                        !VideoCore::True(img.flags & BadFlags) &&
                        img.backing->subresource_states.empty() &&
                        img.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
                        img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                        static_cast<VkImageView>(fe.view) != VK_NULL_HANDLE;
                }
                if (!still_ok) {
                    fe.res_flags_valid = 0u;
                    fast_uid_ok = false;
                    break;
                }
                fe.imm_epoch16 = cur_imm_epoch16;
            }
            texture_cache.NoteMtImageAccess(fe.id);
            image_infos.emplace_back(VK_NULL_HANDLE, fe.view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal);
        }
        if (fast_uid_ok) {
            ++texture_set_hits;
            BbStats::native_tex_hits.fetch_add(stage_img_cnt, std::memory_order_relaxed);
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampledImage,
                    .pImageInfo = &image_infos[first_image_idx + i],
                };
            }
            BindSamplers(stage, prepared, binding, write_index, pure_cube_sampler_mask);
            return;
        }
        image_infos.resize(first_image_idx);
    }

    // Phase 3.4: Check group O(1) TextureSetMemo FIRST (covers both immutable material SRV sets
    // and RT/depth scene-target passes without per-slot checks).
    if (!on_helper && !prepared &&
        stage_img_cnt <= TextureSet::MaxImages &&
        !BbToggle::Disabled(BbToggle::TextureSetMemo) && !FrameCapture::Active()) {
        u64 key_acc = reinterpret_cast<u64>(&stage) * 0x9E3779B97F4A7C15ULL;
        for (u32 i = 0; i < stage_img_cnt; ++i) {
            const auto& res = stage.images[i];
            const Gcn::Image tsharp =
                override_sharps ? override_sharps[i] : res.GetSharpDirect(stage_flat);
            local_image_sharps[i] = tsharp;
            const u64 h = ImageDescHash(tsharp, res);
            local_image_hashes[i] = h;
            key_acc = (key_acc ^ h) * 0xFF51AFD7ED558CCDULL;
            key_acc ^= key_acc >> 32;
        }
        local_set_key = key_acc | 1ULL;
        have_local_sharps = true;
    }
    const Gcn::Image* const eff_image_sharps =
        override_sharps ? override_sharps
                        : (prepared ? prepared->image_sharps
                                    : (have_local_sharps ? local_image_sharps.data() : nullptr));
    const u64* const eff_image_hashes =
        prepared ? prepared->image_hashes : (have_local_sharps ? local_image_hashes.data() : nullptr);
    const u64 eff_precomputed_key = prepared ? prepared->image_set_key : local_set_key;
    if (!on_helper &&
        BindTexturesFromSet(stage, eff_image_hashes, eff_precomputed_key, first_image_idx, barrier,
                            set_slot, set_key)) {
        if (bisect_cap_ps && set_slot) [[unlikely]] {
            const u32 cap =
                std::min<u32>(stage_img_cnt, BbDrawBisect::kMaxLegacyDrawTextures);
            for (u32 i = 0u; i < cap; ++i) {
                if (set_slot->entries[i].proxy) {
                    bisect_ps_subst[i] = static_cast<u8>(BbDrawBisect::TexViewSubstKind::SceneProxy);
                }
            }
        }
        // Keep `native_srv_fast_cache[uid].imm_epoch16` fresh when an immutable TextureSet hits
        // after an `ImmutableRoEpoch16()` bump so `bb:TexBind` (`TryBindTexturesFastOnHelper`)
        // immediately resumes hitting on the very next frame.
        if (set_slot && set_slot->all_direct_immutable && native_srv_fast_cache &&
            eff_image_sharps) [[likely]] {
            const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                const u32 dw7 = reinterpret_cast<const u32*>(&eff_image_sharps[i])[7];
                if ((dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic) [[likely]] {
                    const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
                    if (uid != 0u) {
                        auto& fe = native_srv_fast_cache[uid];
                        if ((fe.res_flags_valid & 1u) != 0u && fe.dw7_tag == dw7 &&
                            fe.imm_epoch16 != cur_imm_epoch16) [[unlikely]] {
                            fe.imm_epoch16 = cur_imm_epoch16;
                        }
                    }
                }
            }
        }
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage_img_cnt; ++i) {
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = binding.unified++,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = &image_infos[first_image_idx + i],
            };
        }
        if (bind_samplers) {
            BindSamplers(stage, prepared, binding, write_index, pure_cube_sampler_mask);
        }
        return;
    }

    // Phase 3.4: On TextureSetMemo miss (or > MaxImages), use 32-byte `native_srv_fast_cache`
    // ONLY for shaders without a single `is_written` or `mip_fallback_mode != None`, matching
    // 32-bit `dw7` (`magic8|gen8|uid16`) + 64-bit `qw0` (`base_address` + fmt) with zero 32B memcmp.
    bool stage_pure_sampled = (set_key != 0 && !set_slot);
    if (!stage_pure_sampled && stage_img_cnt > TextureSet::MaxImages) {
        stage_pure_sampled = true;
        for (const auto& res : stage.images) {
            if (res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                stage_pure_sampled = false;
                break;
            }
        }
    }
    if (!on_helper && stage_pure_sampled && native_srv_fast_cache &&
        !BbToggle::Disabled(BbToggle::TextureSetMemo) && !FrameCapture::Active() &&
        !(ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
          BbSettings::Get().ui_upscale.load(std::memory_order_relaxed))) {
        const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
        bool fast_srv_ok = true;
        for (u32 i = 0; i < stage_img_cnt; ++i) {
            const auto& res = stage.images[i];
            const Gcn::Image tsharp =
                eff_image_sharps ? eff_image_sharps[i] : res.GetSharpDirect(stage_flat);
            const u32 dw7 = reinterpret_cast<const u32*>(&tsharp)[7];
            if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic) {
                fast_srv_ok = false;
                break;
            }
            const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
            if (uid == 0u) [[unlikely]] {
                fast_srv_ok = false;
                break;
            }
            u64 qw0 = 0;
            std::memcpy(&qw0, &tsharp, sizeof(u64));
            if (stage.sw_stage == Shader::SwStage::Fragment &&
                BbPortraitRemaster::IsRegisteredTargetFast((qw0 & 0x0000003fffffffffull) << 8)) {
                fast_srv_ok = false;
                break;
            }
            auto& fe = native_srv_fast_cache[uid];
            const u8 tq_bits = static_cast<u8>(
                std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
                << 4);
            const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;
            if (fe.res_flags_valid != (rflags | 1u) || fe.dw7_tag != dw7 || fe.qw0 != qw0) {
                fast_srv_ok = false;
                break;
            }
            if (fe.imm_epoch16 != cur_imm_epoch16) [[unlikely]] {
                const auto& slow = native_srv_cache[uid];
                bool still_ok = false;
                if (slow.found_id == fe.id && slow.flags == rflags &&
                    texture_cache.IsRegisteredImmutable(fe.id, slow.found_uid)) {
                    const auto& img = texture_cache.GetImageUntouched(fe.id);
                    constexpr auto BadFlags = VideoCore::ImageFlagBits::Dirty |
                                              VideoCore::ImageFlagBits::GpuModified |
                                              VideoCore::ImageFlagBits::SharedHotPage;
                    still_ok = img.backing && !img.binding.needs_rebind &&
                               !img.binding.is_target && !VideoCore::True(img.flags & BadFlags) &&
                               img.backing->subresource_states.empty() &&
                               img.backing->state.layout ==
                                   vk::ImageLayout::eShaderReadOnlyOptimal &&
                               img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                               static_cast<VkImageView>(fe.view) != VK_NULL_HANDLE;
                }
                if (!still_ok) {
                    fe.res_flags_valid = 0u;
                    fast_srv_ok = false;
                    break;
                }
                fe.imm_epoch16 = cur_imm_epoch16;
            }
            texture_cache.NoteMtImageAccess(fe.id);
            image_infos.emplace_back(VK_NULL_HANDLE, fe.view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal);
        }
        if (fast_srv_ok) {
            if (set_key != 0 && stage_img_cnt <= TextureSet::MaxImages && eff_image_hashes) {
                auto* pair = &texture_sets[((set_key >> 1) & ((texture_sets.size() / 2) - 1)) * 2];
                TextureSet& victim =
                    pair[0].key == 0
                        ? pair[0]
                        : (pair[1].key == 0
                               ? pair[1]
                               : (pair[0].last_use <= pair[1].last_use ? pair[0] : pair[1]));
                ++texture_set_why[victim.key != 0 ? 0 : 3];
                ++texture_set_misses;
                victim.key = set_key;
                victim.stage = &stage;
                std::copy_n(eff_image_hashes, stage_img_cnt, victim.hashes.begin());
                victim.last_use = ++texture_set_use_counter;
                victim.generation = texture_cache.RegistryGeneration();
                const u64 tq_tag = static_cast<u64>(std::clamp(
                    BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3));
                const u64 port_epoch =
                    static_cast<u64>(BbPortraitRemaster::RegistrationEpoch() & 0xFFFFFu);
                victim.scene_generation =
                    (scene_targets->Generation() << 22) | (port_epoch << 2) | tq_tag;
                victim.imm_epoch16 = cur_imm_epoch16;
                victim.count = static_cast<u8>(stage_img_cnt);
                victim.native_count = static_cast<u8>(stage_img_cnt);
                victim.valid_entries = static_cast<u8>(stage_img_cnt);
                victim.all_direct_immutable = true;
                for (u32 k = 0; k < stage_img_cnt; ++k) {
                    const Gcn::Image tsharp =
                        eff_image_sharps ? eff_image_sharps[k]
                                         : stage.images[k].GetSharpDirect(stage_flat);
                    const u16 uid = static_cast<u16>(reinterpret_cast<const u32*>(&tsharp)[7]);
                    const auto& fe = native_srv_fast_cache[uid];
                    const auto& slow = native_srv_cache[uid];
                    const auto& img = texture_cache.GetImageUntouched(fe.id);
                    victim.entries[k] = {fe.id, false, true, fe.view, img.backing, slow.found_uid,
                                         slow.found_desc.view_info.range};
                }
            } else {
                ++texture_set_hits;
            }
            BbStats::native_tex_hits.fetch_add(stage_img_cnt, std::memory_order_relaxed);
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampledImage,
                    .pImageInfo = &image_infos[first_image_idx + i],
                };
            }
            if (bind_samplers) {
                BindSamplers(stage, prepared, binding, write_index, pure_cube_sampler_mask);
            }
            return;
        }
        image_infos.resize(first_image_idx);
    }
    image_bindings.clear();
    image_binding_entries.clear();
    image_desc_overflow.clear();
    image_desc_storage.clear();
    ++bind_epoch;
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    std::array<u16, TextureSet::MaxImages> resolved_srv_uids{};
    std::array<u8, TextureSet::MaxImages> resolved_res_flags{};
    std::array<Gcn::Image, TextureSet::MaxImages> resolved_tagged_sharps{};
    bool set_ok = (set_key != 0);
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    boost::container::small_vector<bool, 16> binding_norm_ok;
    boost::container::small_vector<vk::ImageView, 16> direct_portrait_views;
    const bool sample_proxies = !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Reduced();
    const bool stage_proxy_safe =
        sample_proxies &&
        (Shader::Backend::SPIRV::IsNativeProxySafeShader(stage.pgm_hash) ||
         (stage.pgm_hash == 0x00000000c45c51cbULL && BbSettings::EffectiveAoAlgorithm() > 0));
    // An invalid T# binds a real 1x1x6 zeroed dummy sampled view for array/cubemap and depth
    // bindings (preventing undefined OpImageQuerySizeLod / textureSize on VK_NULL_HANDLE on AMD
    // RDNA 4 LLPC), falling back to VK_NULL_HANDLE only for storage or arbitrary scalar/3D bindings.
    const auto bind_null = [&](const Shader::ImageResource& desc) {
        vk::ImageView safe_view = VK_NULL_HANDLE;
        if (!desc.is_written) {
            const bool is_arr =
                desc.is_array || (desc.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray);
            if (desc.is_depth) {
                safe_view = is_arr ? *null_sampled_depth_2d_array_view_ : *null_sampled_depth_2d_view_;
            } else if (is_arr) {
                safe_view = *null_sampled_2d_array_view_;
            }
        }
        image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
        image_binding_entries.push_back(nullptr);
        binding_proxy_ok.push_back(false);
        binding_norm_ok.push_back(false);
        direct_portrait_views.push_back(safe_view);
        image_descriptor_array_sizes.push_back(1);
    };

    u64 local_native_hits = 0;
    u64 local_native_misses = 0;
    u32 resolved_native_count = 0;

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        auto tsharp = eff_image_sharps
                          ? eff_image_sharps[image_index]
                          : image_desc.GetSharpDirect(stage_flat);
        auto raw_tagged_tsharp = tsharp;
        u8 srv_gen8 = 0u;
        u16 srv_uid = VideoCore::DirectTextures::UnpackAndCleanSrv(tsharp, srv_gen8);
        // bbport: a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("BB_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == Gcn::DataFormat::FormatInvalid ||
            (image_desc.is_depth && data_fmt != Gcn::DataFormat::Format16 &&
             data_fmt != Gcn::DataFormat::Format32)) {
            bind_null(image_desc);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), static_cast<u32>(tsharp.pitch),
                        static_cast<u32>(tsharp.width), static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            bind_null(image_desc);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Registered SYSTEX_Menu_* offscreen portrait target interception BEFORE TextureCache
        // lookup: Step 5 disk-cache Profile hits serve straight from PortraitStudio's dedicated
        // slot without touching TextureCache or uploading 1 MiB of uninitialized/recycled guest
        // VRAM, and live portrait targets never populate `native_srv_cache`/`native_srv_fast_cache`.
        const bool is_portrait_target =
            !on_helper && stage.sw_stage == Shader::SwStage::Fragment && portrait_studio &&
            !image_desc.is_written && !image_desc.is_depth &&
            mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
            BbPortraitRemaster::IsRegisteredTargetFast(tsharp.Address());
        if (is_portrait_target) {
            set_ok = false;
            if (srv_uid != 0u) {
                if (native_srv_fast_cache) {
                    native_srv_fast_cache[srv_uid].res_flags_valid = 0u;
                }
                if (native_srv_cache) {
                    auto& slow = native_srv_cache[srv_uid];
                    slow.found_generation = 0u;
                    slow.found_id = {};
                    slow.found_direct_immutable = false;
                    slow.view_memo = {};
                }
            }
            BbPortraitRemaster::RegisteredOffscreenTarget target{};
            if (BbPortraitRemaster::LookupTargetByGpuAddr(tsharp.Address(), target) &&
                target.kind == BbPortraitRemaster::TargetKind::Profile &&
                tsharp.GetViewType(image_desc.is_array) == Gcn::ImageType::Color2D) {
                const vk::Format view_fmt = Vulkan::GcnToVk::TrySurfaceFormat(data_fmt, num_fmt);
                const u32 desc_w = static_cast<u32>(tsharp.width) + 1u;
                const u32 desc_h = static_cast<u32>(tsharp.height) + 1u;
                if (const auto studio =
                        portrait_studio->TryGetCachedProfileView(target, view_fmt, desc_w, desc_h)) {
                    image_bindings.emplace_back(VideoCore::ImageId{},
                                                &image_desc_storage.emplace_back());
                    image_binding_entries.push_back(nullptr);
                    binding_proxy_ok.push_back(false);
                    binding_norm_ok.push_back(false);
                    direct_portrait_views.push_back(studio.view);
                    image_descriptor_array_sizes.push_back(1);
                    pending_portrait_sampler = studio.sampler;
                    continue;
                }
            }
        }

        static const bool n2_native_tex =
            gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN2_NativeTextures);
        if (srv_uid == 0 && n2_native_tex && !is_portrait_target) {
            if (VideoCore::DirectTextures::RegisterNativeSrv(&tsharp, 0u, false) != 0) {
                raw_tagged_tsharp = tsharp;
                srv_uid = VideoCore::DirectTextures::UnpackAndCleanSrv(tsharp, srv_gen8);
            }
        }

        if (srv_uid != 0) {
            ++local_native_hits;
            if (image_index < TextureSet::MaxImages) {
                ++resolved_native_count;
                if (image_desc.mip_fallback_mode == Shader::MipStorageFallbackMode::None) {
                    resolved_srv_uids[image_index] = srv_uid;
                    const u8 tq_bits = static_cast<u8>(
                        std::clamp(
                            BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
                        << 4);
                    resolved_res_flags[image_index] = u8(image_desc.is_written) |
                                                      (u8(image_desc.is_depth) << 1) |
                                                      (u8(image_desc.is_array) << 2) | tq_bits;
                    resolved_tagged_sharps[image_index] = raw_tagged_tsharp;
                }
            }
        } else {
            ++local_native_misses;
        }

        // Same as image_desc.NumBindings(stage), without fetching the T# again.
        const u32 raw_num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? (tsharp.last_level >= tsharp.base_level
                       ? static_cast<u32>(tsharp.last_level - tsharp.base_level + 1)
                       : 1u)
                : 1u;
        const u32 rem_bindings =
            image_bindings.size() < image_bindings.capacity()
                ? static_cast<u32>(image_bindings.capacity() - image_bindings.size())
                : 0u;
        const u32 num_bindings = std::min(raw_num_bindings, rem_bindings);
        if (num_bindings == 0u) [[unlikely]] {
            break;
        }
        const bool eff_needs_native = image_desc.needs_native && !stage_proxy_safe;
        const bool norm_candidate = num_bindings == 1 && !eff_needs_native &&
                                    !image_desc.is_written &&
                                    mip_fallback_mode == Shader::MipStorageFallbackMode::None;
        const bool proxy_candidate = sample_proxies && norm_candidate;

        auto& desc_entry = ResolveImageDescEntry(
            tsharp, srv_uid, srv_gen8, image_desc,
            eff_image_hashes ? &eff_image_hashes[image_index] : nullptr);
        // BB_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        // The image bound: a stencil image with an associated depth image is read through the
        // depth-stencil image; one bound twice and written is used in the general layout.
        const auto mark_bound = [&](VideoCore::ImageId& image_id) {
            auto* image = &texture_cache.GetImage(image_id);
            if (const auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            debug_native(*image);
            if (image->binding.is_bound) {
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        };
        for (u32 i = 0; i < num_bindings; i++) {
            // bbport: a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered (or V3.2: while its DirectImmutable
            // asset slot remains live).
            const u64 current_gen = texture_cache.RegistryGeneration();
            const bool memo_valid =
                desc_entry.found_generation == current_gen ||
                (desc_entry.found_direct_immutable &&
                 texture_cache.IsRegisteredImmutable(desc_entry.found_id, desc_entry.found_uid));
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None && memo_valid &&
                !is_portrait_target && !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
                desc_entry.found_generation = current_gen;
                desc_entry.pinned = bind_epoch;
                auto& [image_id, _] =
                    image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                binding_norm_ok.push_back(norm_candidate);
                direct_portrait_views.push_back(VK_NULL_HANDLE);
                texture_cache.MarkFound(image_id);
                mark_bound(image_id);
                continue;
            }
            auto& desc = image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);
            binding_norm_ok.push_back(norm_candidate);
            direct_portrait_views.push_back(VK_NULL_HANDLE);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            const u64 generation = texture_cache.RegistryGeneration();
            image_id = texture_cache.FindImage(desc);
            if (!is_portrait_target &&
                mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                generation == texture_cache.RegistryGeneration() &&
                desc_entry.pinned != bind_epoch) {
                auto& resolved_img = texture_cache.GetImageUntouched(image_id);
                desc_entry.found_generation = generation;
                desc_entry.found_id = image_id;
                desc_entry.found_uid = resolved_img.image_uid;
                desc_entry.found_direct_immutable =
                    VideoCore::True(resolved_img.flags & VideoCore::ImageFlagBits::DirectImmutable) &&
                    !texture_cache.GetAssociatedDepth(resolved_img);
                desc_entry.found_desc = desc;
                desc_entry.view_memo = {};
            }
            mark_bound(image_id);
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < image_bindings.size(); ++binding_index) {
        auto& [image_id, desc_ptr] = image_bindings[binding_index];
        auto* memo_entry = image_binding_entries[binding_index];
        const auto& desc = *desc_ptr;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            if (binding_index < direct_portrait_views.size() &&
                direct_portrait_views[binding_index]) {
                image_infos.emplace_back(VK_NULL_HANDLE, direct_portrait_views[binding_index],
                                         vk::ImageLayout::eShaderReadOnlyOptimal);
            } else {
                image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            }
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                auto& rebind_desc = image_desc_storage.emplace_back(desc);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                memo_entry = nullptr;
                set_ok = false;
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry ? &memo_entry->view_memo : nullptr, !on_helper);
            const auto binding = image.binding;

            // BB_PROMPT_TRACE=1: a 32x32 texture holding a key guide icon's bytes, and the image
            // the cache found for it (once per address).
            if (static const bool trace = std::getenv("BB_PROMPT_TRACE") != nullptr;
                trace && desc.info.size.width <= 128 && desc.info.size.height <= 128) {
                static std::mutex traced_mutex;
                static std::unordered_set<VAddr> traced;
                const VAddr address = desc.info.guest_address;
                std::scoped_lock lock{traced_mutex};
                if (traced.insert(address).second) {
                    // Uncompressed ones are saved as they are in memory (out/present/tex_*.raw).
                    if (!desc.info.props.is_block && desc.info.num_bits == 32 &&
                        desc.info.size.width <= 64 && desc.info.size.height <= 64) {
                        char path[256];
                        std::snprintf(path, sizeof(path), "out/present/tex_%llx_%ux%u_t%u.raw",
                                      (unsigned long long)address, desc.info.size.width,
                                      desc.info.size.height, u32(desc.info.tile_mode));
                        if (FILE* f = std::fopen(path, "wb")) {
                            std::fwrite(reinterpret_cast<const void*>(address), 1,
                                        std::min<u32>(desc.info.guest_size, 64 * 64 * 4), f);
                            std::fclose(f);
                        }
                    }
                    std::printf("Prompt trace: bound %#llx %ux%u %s (icon %u) -> image %#llx %ux%u "
                                "levels %u flag %u at %llu ms\n",
                                (unsigned long long)address, desc.info.size.width,
                                desc.info.size.height, vk::to_string(desc.info.pixel_format).c_str(),
                                desc.info.guest_size >= 1024 ?
                                BbPrompts::IconOf(reinterpret_cast<const void*>(address), 1024) : 0,
                                (unsigned long long)image.info.guest_address, image.info.size.width,
                                image.info.size.height, image.info.resources.levels, u32(image.prompt_icon),
                                (unsigned long long)(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count()));
                }
            }
            // BB_UI_TEXTURE_LOG=<file>: when the file appears, every texture the UI draws of the
            // next 2 s bind (once each), for finding what a HUD element samples.
            if (static const char* ui_log = std::getenv("BB_UI_TEXTURE_LOG");
                ui_log && upscaler->Enabled() && upscaler->InUiPhase()) {
                static std::atomic<u64> until_ms{0};
                static std::mutex ui_mutex;
                static std::unordered_set<VAddr> ui_seen;
                const u64 now_ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                if (until_ms.load() == 0 && std::remove(ui_log) == 0) {
                    until_ms = now_ms + 2000;
                }
                if (now_ms < until_ms.load()) {
                    std::scoped_lock lock{ui_mutex};
                    if (ui_seen.insert(desc.info.guest_address).second) {
                        // BC7 atlases' contents as the GPU holds them (out/present).
                        if (desc.info.pixel_format == vk::Format::eBc7UnormBlock &&
                            image.info.size.width >= 512) {
                            static int dumped = 0;
                            scheduler.EndRendering();
                            const vk::Image vk_image = image.GetImage();
                            const u32 w = image.info.size.width, h = image.info.size.height;
                            const int index = dumped++;
                            scheduler.Record([this, vk_image, w, h, index](vk::CommandBuffer cmdbuf) {
                                Vulkan::DumpRaw(instance, scheduler, cmdbuf, vk_image, w, h, 1, index,
                                                "uiatlas", "bc7");
                            });
                        }
                        std::printf("UI texture: %#llx %ux%u levels %u %s tile %u -> image %#llx %ux%u\n",
                                    (unsigned long long)desc.info.guest_address, desc.info.size.width,
                                    desc.info.size.height, desc.info.resources.levels,
                                    vk::to_string(desc.info.pixel_format).c_str(),
                                    u32(desc.info.tile_mode),
                                    (unsigned long long)image.info.guest_address,
                                    image.info.size.width, image.info.size.height);
                    }
                }
            }
            // BB_PROMPT_TRACE=1: larger block-compressed textures rescanned for an icon's micro
            // tile (the game may copy icons into an atlas on the GPU), every 5 s per address.
            if (static const bool trace_atlas = std::getenv("BB_PROMPT_TRACE") != nullptr;
                trace_atlas && desc.info.props.is_block) {
                static std::mutex scan_mutex;
                static std::unordered_map<VAddr, u64> scanned;
                const VAddr address = desc.info.guest_address;
                const u64 now_ms = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                bool scan = false;
                {
                    std::scoped_lock lock{scan_mutex};
                    auto& last = scanned[address];
                    if (now_ms - last > 5000) {
                        last = now_ms;
                        scan = true;
                    }
                }
                if (scan) {
                    const auto* bytes = reinterpret_cast<const u8*>(address);
                    // Any 16-byte block of the cross icon (KG_Cancel, 2) with colour in it: blocks
                    // stay whole whatever the layout.
                    if (const u8* cancel = BbPrompts::IconBytes(2)) {
                        u32 hits = 0, first = 0;
                        for (u32 offset = 0; offset + 16 <= desc.info.guest_size; offset += 16) {
                            for (u32 b : {27u, 28u, 35u, 36u}) {
                                if (std::memcmp(bytes + offset, cancel + b * 16, 16) == 0) {
                                    if (!hits++) first = offset;
                                }
                            }
                        }
                        if (hits) {
                            std::printf("Prompt trace: %u cross blocks in bound %#llx %ux%u %s from %#x\n",
                                        hits, (unsigned long long)address, desc.info.size.width,
                                        desc.info.size.height,
                                        vk::to_string(desc.info.pixel_format).c_str(), first);
                        }
                    }
                    for (u32 offset = 0; offset + 1024 <= desc.info.guest_size; offset += 1024) {
                        if (const u32 icon = BbPrompts::IconOf(bytes + offset, 1024)) {
                            std::printf("Prompt trace: icon %u in bound %#llx %ux%u %s at %#x\n", icon,
                                        (unsigned long long)address, desc.info.size.width,
                                        desc.info.size.height,
                                        vk::to_string(desc.info.pixel_format).c_str(), offset);
                        }
                    }
                }
            }
            // bbport: one of the game's key guide icons, drawn by the port for the device in use
            // (vk_button_prompts.h). Not remembered in the texture set: the device may change.
            // A copy the GPU made (DMA) is recognised here, by its bytes in memory.
            if (image.MaybePromptIcon()) {
                image.prompt_icon =
                    u8(BbPrompts::IconOf(reinterpret_cast<const void*>(image.info.guest_address), 1024));
                image.prompt_icon_checked = true;
            }
            if (image.prompt_atlas && !is_storage && prompts->Active()) {
                if (const vk::ImageView atlas = prompts->AtlasView(runtime, image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, atlas, vk::ImageLayout::eShaderReadOnlyOptimal);
                    if (bisect_cap_ps && binding_index < BbDrawBisect::kMaxLegacyDrawTextures)
                        [[unlikely]] {
                        bisect_ps_subst[binding_index] =
                            static_cast<u8>(BbDrawBisect::TexViewSubstKind::PromptAtlas);
                    }
                    set_ok = false;
                    continue;
                }
            }
            if (image.prompt_icon && !is_storage && prompts->Active()) {
                if (const vk::ImageView icon = prompts->View(image.prompt_icon, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, icon, vk::ImageLayout::eShaderReadOnlyOptimal);
                    if (bisect_cap_ps && binding_index < BbDrawBisect::kMaxLegacyDrawTextures)
                        [[unlikely]] {
                        bisect_ps_subst[binding_index] =
                            static_cast<u8>(BbDrawBisect::TexViewSubstKind::PromptIcon);
                    }
                    set_ok = false;
                    continue;
                }
            }
            if (ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
                prompts->IsUiTexture(image)) {
                set_ok = false;
                if (!on_helper && binding_norm_ok[binding_index] && !is_storage &&
                    !binding.force_general && !binding.is_target &&
                    BbSettings::Get().ui_upscale.load(std::memory_order_relaxed)) {
                    if (const vk::ImageView ui_view =
                            prompts->UiView(runtime, image, desc.view_info)) {
                        image.usage.texture = 1u;
                        image_infos.emplace_back(VK_NULL_HANDLE, ui_view,
                                                 vk::ImageLayout::eShaderReadOnlyOptimal);
                        if (bisect_cap_ps && binding_index < BbDrawBisect::kMaxLegacyDrawTextures)
                            [[unlikely]] {
                            bisect_ps_subst[binding_index] =
                                static_cast<u8>(BbDrawBisect::TexViewSubstKind::UiUpscale);
                        }
                        continue;
                    }
                }
            }
            if (!on_helper && !is_storage && !binding.force_general && !binding.is_target &&
                stage.sw_stage == Shader::SwStage::Fragment && portrait_studio &&
                BbPortraitRemaster::HasRegisteredTargets()) {
                BbPortraitRemaster::RegisteredOffscreenTarget target{};
                if (BbPortraitRemaster::LookupTargetByGpuAddr(desc.info.guest_address, target)) {
                    set_ok = false;
                    if (const auto studio = portrait_studio->ProcessAndGetView(
                            runtime, image, desc.view_info, target)) {
                        image.usage.texture = 1u;
                        image_infos.emplace_back(VK_NULL_HANDLE, studio.view,
                                                 vk::ImageLayout::eShaderReadOnlyOptimal);
                        if (bisect_cap_ps && binding_index < BbDrawBisect::kMaxLegacyDrawTextures)
                            [[unlikely]] {
                            bisect_ps_subst[binding_index] =
                                static_cast<u8>(BbDrawBisect::TexViewSubstKind::PortraitStudio);
                        }
                        pending_portrait_sampler = studio.sampler;
                        continue;
                    }
                }
            }

            // bbport: a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched). Read-only depth
            // attachments can simultaneously sample the same depth proxy in DepthStencilReadOnly.
            const bool depth_ro_target =
                binding.is_target && image.info.props.is_depth &&
                !Regs().depth_control.depth_write_enable && !Regs().WritesStencil();
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                (!binding.is_target || depth_ro_target) &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (bisect_cap_ps && binding_index < BbDrawBisect::kMaxLegacyDrawTextures)
                        [[unlikely]] {
                        bisect_ps_subst[binding_index] =
                            static_cast<u8>(BbDrawBisect::TexViewSubstKind::SceneProxy);
                    }
                    if (set_ok && !binding.is_target && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, true, false, proxy->view,
                                                   image.backing, image.image_uid,
                                                   desc.view_info.range};
                    }
                    ++proxy_samples;
                    continue;
                }
            }
            barrier |= TransitSampled(image, desc, binding, is_storage);
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // bbport: the display pass reads the upscaled frame (scaled presets).
                const vk::ImageView orig_view = view;
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
                if (bisect_cap_ps && view != orig_view &&
                    binding_index < BbDrawBisect::kMaxLegacyDrawTextures) [[unlikely]] {
                    bisect_ps_subst[binding_index] =
                        static_cast<u8>(BbDrawBisect::TexViewSubstKind::UpscalerRedir);
                }
            }
            image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (set_ok && binding_index < resolved.size()) {
                const bool imm_ro =
                    !is_storage && !image.info.props.is_depth && !image.scene_proxy &&
                    !image.MaybePromptIcon() && !image.prompt_icon && !image.prompt_atlas &&
                    !VideoCore::True(image.flags & VideoCore::ImageFlagBits::GpuModified) &&
                    texture_cache.IsRegisteredImmutable(image_id, image.image_uid);
                resolved[binding_index] = {image_id, false, imm_ro, *image_view.image_view,
                                           image.backing, image.image_uid, desc.view_info.range};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
                if (imm_ro && set_ok && native_srv_fast_cache &&
                    image_bindings.size() == stage.images.size()) {
                    const u16 f_uid = resolved_srv_uids[binding_index];
                    constexpr auto BadFlags = VideoCore::ImageFlagBits::Dirty |
                                              VideoCore::ImageFlagBits::GpuModified |
                                              VideoCore::ImageFlagBits::SharedHotPage;
                    if (f_uid != 0u && !prompts->IsUiTexture(image) &&
                        !image.binding.needs_rebind && !VideoCore::True(image.flags & BadFlags) &&
                        image.backing && image.backing->subresource_states.empty() &&
                        layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
                        image.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                        (image.backing->state.pl_stage &
                         vk::PipelineStageFlagBits2::eAllGraphics) ==
                            vk::PipelineStageFlagBits2::eAllGraphics &&
                        !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                        const auto& raw_sharp = resolved_tagged_sharps[binding_index];
                        const u32 raw_dw7 = reinterpret_cast<const u32*>(&raw_sharp)[7];
                        if ((raw_dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic &&
                            static_cast<u16>(raw_dw7 & 0xFFFFu) == f_uid) {
                            u64 raw_qw0 = 0;
                            const auto* raw_u32 = reinterpret_cast<const u32*>(&raw_sharp);
                            std::memcpy(&raw_qw0, raw_u32 + 0, sizeof(u64));
                            auto& fe = native_srv_fast_cache[f_uid];
                            fe.qw0 = raw_qw0;
                            fe.view = view;
                            fe.dw7_tag = raw_dw7;
                            fe.rest_sig = ComputeSrvRestSig(raw_u32);
                            fe.id = image_id;
                            fe.imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
                            fe.last_access_tick8 = static_cast<u8>(scheduler.CurrentTick());
                            fe.res_flags_valid = resolved_res_flags[binding_index] | 1u;
                            if (mt_srv_publish) {
                                auto& mp = mt_srv_publish[f_uid];
                                u32 exp = mp.seq.load(std::memory_order_relaxed) & ~1u;
                                if (mp.seq.compare_exchange_strong(exp, exp + 1u,
                                                                   std::memory_order_acquire,
                                                                   std::memory_order_relaxed)) {
                                    mp.dw7_tag = raw_dw7;
                                    mp.qw0 = raw_qw0;
                                    mp.view = static_cast<VkImageView>(view);
                                    mp.imm_epoch16 = fe.imm_epoch16;
                                    mp.res_flags = resolved_res_flags[binding_index];
                                    mp.image_id = image_id;
                                    std::atomic_thread_fence(std::memory_order_release);
                                    mp.seq.store(exp + 2u, std::memory_order_release);
                                }
                            }
                            texture_cache.NoteMtImageAccess(image_id);
                        }
                    }
                }
            }
        }
    }
    if (local_native_hits != 0) {
        BbStats::native_tex_hits.fetch_add(local_native_hits, std::memory_order_relaxed);
    }
    if (local_native_misses != 0) {
        BbStats::native_tex_misses.fetch_add(local_native_misses, std::memory_order_relaxed);
    }

    if (set_ok && image_bindings.size() == stage.images.size()) {
        if (!set_slot) {
            static_assert(((std::tuple_size_v<decltype(texture_sets)> / 2) &
                           ((std::tuple_size_v<decltype(texture_sets)> / 2) - 1)) == 0);
            auto* pair = &texture_sets[((set_key >> 1) & ((texture_sets.size() / 2) - 1)) * 2];
            TextureSet& victim =
                pair[0].key == 0
                    ? pair[0]
                    : (pair[1].key == 0 ? pair[1]
                                        : (pair[0].last_use <= pair[1].last_use ? pair[0] : pair[1]));
            ++texture_set_why[victim.key != 0 ? 0 : 3];
            ++texture_set_misses;
            victim.key = set_key;
            victim.stage = &stage;
            if (eff_image_hashes) {
                std::copy_n(eff_image_hashes, stage.images.size(), victim.hashes.begin());
            }
            set_slot = &victim;
        }
        // Remember the set: the same T#s resolve the same way while no image is (un)registered,
        // or across unrelated streaming registrations when all_direct_immutable holds.
        set_slot->last_use = ++texture_set_use_counter;
        set_slot->generation = texture_cache.RegistryGeneration();
        const u64 tq_tag = static_cast<u64>(
            std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3));
        const u64 port_epoch =
            static_cast<u64>(BbPortraitRemaster::RegistrationEpoch() & 0xFFFFFu);
        set_slot->scene_generation =
            (scene_targets->Generation() << 22) | (port_epoch << 2) | tq_tag;
        set_slot->count = static_cast<u8>(stage.images.size());
        set_slot->native_count = static_cast<u8>(resolved_native_count);
        bool all_imm = true;
        u8 valid_cnt = 0;
        for (u32 k = 0; k < set_slot->count; ++k) {
            set_slot->entries[k] = resolved[k];
            if (resolved[k].id) {
                ++valid_cnt;
                if (!resolved[k].immutable_ro ||
                    !texture_cache.IsRegisteredImmutable(resolved[k].id, resolved[k].image_uid)) {
                    all_imm = false;
                }
            }
        }
        set_slot->valid_entries = valid_cnt;
        set_slot->all_direct_immutable = all_imm;
        set_slot->imm_epoch16 = all_imm ? VideoCore::DirectTextures::ImmutableRoEpoch16() : 0u;
    } else if (set_slot) {
        set_slot->key = 0;
        set_slot->last_use = 0;
        set_slot->imm_epoch16 = 0;
        set_slot->count = 0;
        set_slot->native_count = 0;
        set_slot->valid_entries = 0;
        set_slot->all_direct_immutable = false;
    }

    // One descriptor write per image resource: an array of single-level views for dynamic mip
    // indices.
    u32 info_index = first_image_idx;
    u32 binding_index = 0;
    for (const u32 array_size : image_descriptor_array_sizes) {
        const bool is_storage = image_bindings[binding_index].second->type ==
                                VideoCore::TextureCache::BindingType::Storage;
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified,
            .descriptorCount = array_size,
            .descriptorType =
                is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage,
            .pImageInfo = &image_infos[info_index],
        };
        info_index += array_size;
        binding_index += array_size;
        binding.unified += array_size;
    }

    if (bind_samplers) {
        BindSamplers(stage, prepared, binding, write_index, pure_cube_sampler_mask);
    }
}

void Rasterizer::BindNativeSamplers(const Shader::Info& stage, std::span<const u32> samplers,
                                    u32 ta_bc_base_addr, Shader::Backend::Bindings& binding,
                                    u32& write_index, u32& out_smp_fast, u32& out_smp_slow,
                                    u16 pure_cube_sampler_mask) {
    if (samplers.empty()) {
        pending_portrait_sampler = VK_NULL_HANDLE;
        return;
    }
    if (pending_portrait_sampler && samplers.size() == 1u) {
        const vk::Sampler studio_smp = pending_portrait_sampler;
        pending_portrait_sampler = VK_NULL_HANDLE;
        image_infos.emplace_back(studio_smp, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &image_infos.back(),
        };
        return;
    }
    pending_portrait_sampler = VK_NULL_HANDLE;
    Gcn::BorderColorBuffer bc_base{};
    bc_base.base_addr = ta_bc_base_addr;
    const u32 color_bias_bits = std::bit_cast<u32>(sampler_lod_bias);
    const bool aniso_off = BbToggle::Disabled(BbToggle::ForcedAniso);
    const u8 forced_aniso = aniso_off
        ? u8(0)
        : u8(std::clamp(BbSettings::Get().anisotropic.load(std::memory_order_relaxed), 0, 16));
    const u64 cur_evict_gen = texture_cache.SamplerEvictGeneration();

    const bool allow_smp_fast =
        bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SamplerFastCache);

    for (u32 idx = 0; idx < samplers.size(); ++idx) {
        const u32 packed = samplers[idx];
        const u16 uid = static_cast<u16>(packed & 0xFFFu);
        const auto& sampler = stage.samplers[idx];
        const bool cube_clamp =
            idx < 16u && ((pure_cube_sampler_mask >> idx) & 1u) != 0u;
        const u32 variant = SamplerLodBiasPolicy::SelectStageBVariant(
            sampler.is_depth, /*pipeline_is_compute=*/false, sampler.no_lod_bias, cube_clamp);
        const bool uses_bias = SamplerLodBiasPolicy::StageBVariantUsesLodBias(variant);
        const bool apply_cube_clamp = SamplerLodBiasPolicy::StageBVariantUsesCubeClamp(variant);
        const float eff_lod_bias = SamplerLodBiasPolicy::EffectiveLodBias(
            sampler_lod_bias, sampler.is_depth, sampler.no_lod_bias, cube_clamp);

        if (uid != 0u && uid < VideoCore::DirectTextures::kMaxNativeSamplers &&
            native_sampler_cache) [[likely]] {
            auto& sc = native_sampler_cache[uid];
            if (allow_smp_fast && sc.handles[variant] &&
                sc.touched_ticks[variant] == cur_evict_gen &&
                sc.forced_aniso == forced_aniso && sc.forced_aniso_off == aniso_off &&
                (!uses_bias || sc.bias_bits == color_bias_bits) &&
                sc.bc_base.base_addr == bc_base.base_addr) [[likely]] {
                ++out_smp_fast;
                image_infos.push_back(sc.desc_infos[variant]);
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampler,
                    .pImageInfo = &image_infos.back(),
                };
                continue;
            }
            Gcn::Sampler clean_ssharp{};
            if (VideoCore::DirectTextures::ReadNativeSamplerByUid(uid, clean_ssharp)) {
                ++out_smp_slow;
                Gcn::Sampler tagged_ssharp = clean_ssharp;
                auto* tdw = reinterpret_cast<u32*>(&tagged_ssharp);
                tdw[3] = (tdw[3] & ~VideoCore::DirectTextures::kSamplerTagMask) |
                         (VideoCore::DirectTextures::kSamplerTagMagic << 24) |
                         (u32(uid) << 12);
                if (!(sc.clean_sharp == clean_ssharp) || sc.forced_aniso != forced_aniso ||
                    sc.forced_aniso_off != aniso_off ||
                    sc.bc_base.base_addr != bc_base.base_addr) {
                    sc.tagged_sharp = tagged_ssharp;
                    sc.clean_sharp = clean_ssharp;
                    sc.bias_bits = color_bias_bits;
                    sc.bc_base = bc_base;
                    sc.forced_aniso = forced_aniso;
                    sc.forced_aniso_off = aniso_off;
                    sc.touched_ticks.fill(~0ULL);
                    sc.handles = {};
                    sc.desc_infos = {};
                } else if (uses_bias && sc.bias_bits != color_bias_bits) {
                    sc.bias_bits = color_bias_bits;
                    sc.touched_ticks[0] = ~0ULL;
                    sc.touched_ticks[1] = ~0ULL;
                    sc.handles[0] = VK_NULL_HANDLE;
                    sc.handles[1] = VK_NULL_HANDLE;
                    sc.desc_infos[0] = vk::DescriptorImageInfo{};
                    sc.desc_infos[1] = vk::DescriptorImageInfo{};
                }
                auto eff_sharp = clean_ssharp;
                ForceAnisotropy(eff_sharp, sampler.is_depth);
                SamplerLodBiasPolicy::ApplyCubeClampToEdge(eff_sharp, apply_cube_clamp);
                const vk::Sampler vk_sampler =
                    texture_cache.GetSampler(eff_sharp, bc_base, sampler.is_depth, eff_lod_bias);
                sc.tagged_sharp = tagged_ssharp;
                sc.handles[variant] = vk_sampler;
                sc.desc_infos[variant] = vk::DescriptorImageInfo{
                    vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
                sc.touched_ticks[variant] = cur_evict_gen;
                image_infos.push_back(sc.desc_infos[variant]);
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampler,
                    .pImageInfo = &image_infos.back(),
                };
                continue;
            }
        }
        ++out_smp_slow;
        Gcn::Sampler fallback{};
        SamplerLodBiasPolicy::ApplyCubeClampToEdge(fallback, apply_cube_clamp);
        const vk::Sampler vk_sampler =
            texture_cache.GetSampler(fallback, bc_base, sampler.is_depth, eff_lod_bias);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &image_infos.back(),
        };
    }
    if (out_smp_fast != 0u) {
        BbStats::native_tex_hits.fetch_add(out_smp_fast, std::memory_order_relaxed);
    }
}

void Rasterizer::BindNativeTextures(
    const Shader::Info& stage, std::span<const bb_native_stream::NativeSrvBinding> srvs,
    std::span<const u32> samplers, u32 ta_bc_base_addr, Shader::Backend::Bindings& binding,
    u32& write_index, bool& barrier, u32& out_srv_fast, u32& out_srv_slow, u32& out_smp_fast,
    u32& out_smp_slow, u32* out_srv_uid_miss, u16 pure_cube_sampler_mask) {
    if (srvs.empty()) {
        if (!samplers.empty()) {
            BB_SECTION(BindTextures);
            BindNativeSamplers(stage, samplers, ta_bc_base_addr, binding, write_index,
                               out_smp_fast, out_smp_slow, pure_cube_sampler_mask);
        }
        return;
    }
    BB_SECTION(BindTextures);
    const u32 first_image_idx = image_infos.size();
    const u32 stage_img_cnt = static_cast<u32>(srvs.size());

    // Fast-path (2-tier O(1)):
    //   Tier 1: `native_srv_fast_cache[uid]` for settled DirectImmutable assets (~2 ns).
    //   Tier 2: `native_srv_cache[uid]` for already-settled `GpuModified` RT/Shadow/SSAO/IBL SRVs
    //           in `eShaderReadOnlyOptimal` with full graphics-stage Sync2 visibility (`eAllGraphics`),
    //           non-proxied, non-prompt, preventing a single shadow-map slot from invalidating
    //           the entire stage's O(1) hits (0 `ReadNativeSrvByUid`, 0 `ImageDescHash`, 0 sets).
    if (bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SrvFastCache) &&
        native_srv_fast_cache && native_srv_cache && !BbToggle::Disabled(BbToggle::TextureSetMemo) &&
        !(ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
          BbSettings::Get().ui_upscale.load(std::memory_order_relaxed))) [[likely]] {
        const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
        const u64 cur_reg_gen = texture_cache.RegistryGeneration();
        const u8 cur_tick8 = static_cast<u8>(scheduler.CurrentTick());
        const bool reduced_proxies = scene_targets && scene_targets->Reduced();
        const bool stage_proxy_safe =
            reduced_proxies &&
            (Shader::Backend::SPIRV::IsNativeProxySafeShader(stage.pgm_hash) ||
             (stage.pgm_hash == 0x00000000c45c51cbULL && BbSettings::EffectiveAoAlgorithm() > 0));
        const bool prompts_active = prompts && prompts->Active();
        const u8 tq_bits = static_cast<u8>(
            std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
            << 4);
        bool fast_ok = true;
        for (u32 i = 0; i < stage_img_cnt; ++i) {
            if (i + 1u < stage_img_cnt) {
                const u16 next_uid = static_cast<u16>(srvs[i + 1u].dw7_tag & 0xFFFFu);
                if (next_uid != 0u) {
                    __builtin_prefetch(&native_srv_fast_cache[next_uid], 0, 3);
                }
            }
            const auto& sb = srvs[i];
            const u32 dw7 = sb.dw7_tag;
            const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
            if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic || uid == 0u) [[unlikely]] {
                fast_ok = false;
                break;
            }
            const u64 qw0 = static_cast<u64>(sb.dw0) | (static_cast<u64>(sb.dw1) << 32);
            if (stage.sw_stage == Shader::SwStage::Fragment &&
                BbPortraitRemaster::IsRegisteredTargetFast((qw0 & 0x0000003fffffffffull) << 8)) {
                fast_ok = false;
                break;
            }
            auto& fe = native_srv_fast_cache[uid];
            const auto& res = stage.images[i];
            if (res.is_depth) {
                const auto dfmt = Gcn::RemapDataFormat(
                    static_cast<Gcn::DataFormat>((sb.dw1 >> 20) & 0x3Fu));
                if (dfmt != Gcn::DataFormat::Format16 && dfmt != Gcn::DataFormat::Format32) {
                    fast_ok = false;
                    break;
                }
            }
            const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;
            if (fe.res_flags_valid == (rflags | 1u) && fe.dw7_tag == dw7 && fe.qw0 == qw0)
                [[likely]] {
                if (fe.imm_epoch16 != cur_imm_epoch16) [[unlikely]] {
                    const auto& slow = native_srv_cache[uid];
                    bool still_ok = false;
                    if (slow.found_id == fe.id && slow.flags == rflags &&
                        texture_cache.IsRegisteredImmutable(fe.id, slow.found_uid)) {
                        const auto& img = texture_cache.GetImageUntouched(fe.id);
                        constexpr auto BadFlags = VideoCore::ImageFlagBits::Dirty |
                                                  VideoCore::ImageFlagBits::GpuModified |
                                                  VideoCore::ImageFlagBits::SharedHotPage;
                        still_ok =
                            img.backing && !img.binding.needs_rebind && !img.binding.is_target &&
                            !VideoCore::True(img.flags & BadFlags) &&
                            img.backing->subresource_states.empty() &&
                            img.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
                            img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                            (img.backing->state.pl_stage &
                             vk::PipelineStageFlagBits2::eAllGraphics) ==
                                vk::PipelineStageFlagBits2::eAllGraphics &&
                            static_cast<VkImageView>(fe.view) != VK_NULL_HANDLE;
                    }
                    if (!still_ok) {
                        fe.res_flags_valid = 0u;
                        fast_ok = false;
                        break;
                    }
                    fe.imm_epoch16 = cur_imm_epoch16;
                }
                if (fe.last_access_tick8 != cur_tick8) [[unlikely]] {
                    fe.last_access_tick8 = cur_tick8;
                    texture_cache.NoteMtImageAccess(fe.id);
                }
                image_infos.emplace_back(VK_NULL_HANDLE, fe.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal);
                continue;
            }

            // Tier 2: Settled RT/Depth/Shadow map or non-fast-cached immutable SRV via O(1)
            // `native_srv_cache[uid]` (`ViewMemo` + active-target, Sync2 `pl_stage`, proxy & prompt
            // safety checks).
            const u8 gen8 = static_cast<u8>((dw7 >> 16) & 0xFFu);
            const auto& slow = native_srv_cache[uid];
            bool tier2_ok = false;
            vk::ImageView tier2_view{};
            if (slow.flags == rflags && slow.srv_gen8 == gen8 && slow.sharp[0] == qw0 &&
                slow.found_id && slow.view_memo.image_id == slow.found_id &&
                slow.view_memo.view_id &&
                (slow.found_generation == cur_reg_gen ||
                 (slow.found_direct_immutable &&
                  texture_cache.IsRegisteredImmutable(slow.found_id, slow.found_uid)))) {
                bool is_active_target = (slow.found_id == db_desc.first);
                for (u32 c = 0; !is_active_target && c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                    if (cb_descs[c].first == slow.found_id) {
                        is_active_target = true;
                    }
                }
                if (!is_active_target && !(upscaler && upscaler->RedirectsSampledMt(slow.found_id))) {
                    auto& img = texture_cache.GetImageUntouched(slow.found_id);
                    constexpr auto BadTier2Flags =
                        VideoCore::ImageFlagBits::Dirty | VideoCore::ImageFlagBits::SharedHotPage;
                    const bool prompt_bypass =
                        prompts_active &&
                        (img.prompt_icon || img.prompt_atlas || img.MaybePromptIcon());
                    const bool proxy_bypass =
                        reduced_proxies && !(res.needs_native && !stage_proxy_safe) &&
                        img.scene_proxy;
                    if (img.image_uid == slow.found_uid && img.backing &&
                        !img.backing->HasPendingClear() &&
                        img.backing == slow.view_memo.backing && !img.binding.needs_rebind &&
                        !img.binding.is_target && !prompt_bypass && !proxy_bypass &&
                        !VideoCore::True(img.flags & BadTier2Flags) &&
                        img.backing->subresource_states.empty() &&
                        img.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
                        img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                        (img.backing->state.pl_stage &
                         vk::PipelineStageFlagBits2::eAllGraphics) ==
                            vk::PipelineStageFlagBits2::eAllGraphics &&
                        !texture_cache.GetAssociatedDepth(img)) {
                        tier2_view =
                            texture_cache.GetImageView(slow.view_memo.view_id).image_view.get();
                        if (static_cast<VkImageView>(tier2_view) != VK_NULL_HANDLE) {
                            tier2_ok = true;
                            img.usage.texture = 1u;
                            texture_cache.MarkFound(slow.found_id);
                            texture_cache.NoteMtImageAccess(slow.found_id);
                            if (slow.found_direct_immutable && !img.scene_proxy &&
                                !img.prompt_icon && !img.prompt_atlas && !img.MaybePromptIcon() &&
                                !VideoCore::True(img.flags &
                                                 VideoCore::ImageFlagBits::GpuModified)) {
                                u32 slow_dw[8];
                                std::memcpy(slow_dw, slow.sharp.data(), sizeof(slow_dw));
                                fe.qw0 = qw0;
                                fe.view = tier2_view;
                                fe.dw7_tag = dw7;
                                fe.rest_sig = ComputeSrvRestSig(slow_dw);
                                fe.id = slow.found_id;
                                fe.imm_epoch16 = cur_imm_epoch16;
                                fe.last_access_tick8 = cur_tick8;
                                fe.res_flags_valid = rflags | 1u;
                            }
                        }
                    }
                }
            }
            if (!tier2_ok) {
                fast_ok = false;
                break;
            }
            image_infos.emplace_back(VK_NULL_HANDLE, tier2_view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal);
        }
        if (fast_ok) {
            if (stage.sw_stage == Shader::SwStage::Fragment &&
                (BbSettings::Get().dbg_draw_bisect.load(std::memory_order_relaxed) ||
                 BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed) ||
                 BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed)))
                [[unlikely]] {
                const u32 cap =
                    std::min<u32>(stage_img_cnt, BbDrawBisect::kMaxLegacyDrawTextures);
                u32 out_n = 0u;
                for (u32 i = 0u; i < cap; ++i) {
                    const auto& sb = srvs[i];
                    const u32 dw7 = sb.dw7_tag;
                    const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
                    const u8 gen8 = static_cast<u8>((dw7 >> 16) & 0xFFu);
                    Gcn::Image ts{};
                    if ((dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic && uid != 0u &&
                        VideoCore::DirectTextures::ReadNativeSrvByUid(uid, gen8, ts) &&
                        ts.Address() != 0u && ts.Valid()) {
                        BbDrawBisect::LegacyDrawTexCapture c{};
                        c.slot_idx = static_cast<u8>(i);
                        c.guest_va = ts.Address();
                        c.width = u32(ts.width) + 1u;
                        c.height = u32(ts.height) + 1u;
                        c.data_fmt = static_cast<u8>(ts.data_format);
                        c.num_fmt = static_cast<u8>(ts.num_format);
                        c.img_type = static_cast<u8>(ts.type);
                        c.mip_count = static_cast<u8>((ts.last_level >= ts.base_level)
                                                          ? (ts.last_level - ts.base_level + 1u)
                                                          : 1u);
                        c.is_srgb =
                            (Gcn::NumberFormat(ts.num_format) == Gcn::NumberFormat::Srgb) ? 1u : 0u;
                        c.is_depth = stage.images[i].is_depth ? 1u : 0u;
                        c.is_written = stage.images[i].is_written ? 1u : 0u;
                        if (first_image_idx + i < image_infos.size()) {
                            c.vk_view_handle = reinterpret_cast<u64>(static_cast<VkImageView>(
                                image_infos[first_image_idx + i].imageView));
                        }
                        dbg_bisect_ps_tex[out_n++] = c;
                    }
                }
                dbg_bisect_ps_tex_count = out_n;
            }
            ++texture_set_hits;
            out_srv_fast += stage_img_cnt;
            BbStats::native_tex_hits.fetch_add(stage_img_cnt, std::memory_order_relaxed);
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampledImage,
                    .pImageInfo = &image_infos[first_image_idx + i],
                };
            }
            BindNativeSamplers(stage, samplers, ta_bc_base_addr, binding, write_index,
                               out_smp_fast, out_smp_slow, pure_cube_sampler_mask);
            return;
        }
        image_infos.resize(first_image_idx);
    }

    // Slow-path (RT/Depth SRVs, newly uploaded assets): mark active pass targets `is_target = 1`
    // so read-only depth/RT self-sampling keeps exact Vulkan image layouts, reconstruct full
    // `Gcn::Image`s lock-free from `DirectTextures::ReadNativeSrvByUid`, and reuse `BindTextures`.
    for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
        if (const auto cid = cb_descs[c].first) {
            auto& cimg = texture_cache.GetImageUntouched(cid);
            if (!cimg.binding.is_target) {
                cimg.binding.is_target = 1u;
                bound_images.push_back(cid);
            }
        }
    }
    if (const auto did = db_desc.first) {
        auto& dimg = texture_cache.GetImageUntouched(did);
        if (!dimg.binding.is_target) {
            dimg.binding.is_target = 1u;
            bound_images.push_back(did);
        }
    }

    std::array<Gcn::Image, Shader::NUM_IMAGES> local_sharps{};
    for (u32 i = 0; i < stage_img_cnt; ++i) {
        const auto& sb = srvs[i];
        const auto& idesc = stage.images[i];
        const u32 dw7 = sb.dw7_tag;
        const u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
        const u8 gen8 = static_cast<u8>((dw7 >> 16) & 0xFFu);
        Gcn::Image tsharp{};
        if ((dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic && uid != 0u) {
            if (VideoCore::DirectTextures::ReadNativeSrvByUid(uid, gen8, tsharp)) {
                reinterpret_cast<u32*>(&tsharp)[7] = dw7;
            } else [[unlikely]] {
                if (out_srv_uid_miss) {
                    ++(*out_srv_uid_miss);
                }
                static std::atomic<u32> miss_logs{0};
                const u32 n = miss_logs.fetch_add(1u, std::memory_order_relaxed);
                if (n < 8u) {
                    std::printf("[NativeStream] ReadNativeSrvByUid MISS #%u: uid=%u gen8=%u "
                                "dw0=0x%08x dw1=0x%08x pgm=%016llx slot=%u evictions=%llu\n",
                                n + 1u, uid, u32(gen8), sb.dw0, sb.dw1,
                                static_cast<unsigned long long>(stage.pgm_hash), i,
                                static_cast<unsigned long long>(
                                    VideoCore::DirectTextures::SrvEvictionCount()));
                }
            }
        }
        if (!tsharp.Valid()) {
            tsharp = Gcn::Image::Null(idesc.is_depth);
        } else if (idesc.is_depth) {
            const auto dfmt = tsharp.GetDataFmt();
            if (dfmt != Gcn::DataFormat::Format16 && dfmt != Gcn::DataFormat::Format32) {
                tsharp = Gcn::Image::Null(true);
            }
        }
        local_sharps[i] = tsharp;
    }
    out_srv_slow += stage_img_cnt;
    BindTextures(stage, nullptr, binding, write_index, barrier, /*on_helper=*/false,
                 local_sharps.data(), /*bind_samplers=*/false);
    BindNativeSamplers(stage, samplers, ta_bc_base_addr, binding, write_index,
                       out_smp_fast, out_smp_slow, pure_cube_sampler_mask);
}

void Rasterizer::BindDirectTextures(
    const Shader::Info& stage, const u32* stage_flat, u32 ta_bc_base_addr, u32 img_contig_mask,
    u16 smp_contig_mask, Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
    u32& out_srv_fast, u32& out_srv_slow, u32& out_smp_fast, u32& out_smp_slow,
    u32* out_first_srv_dw7, u16 pure_cube_sampler_mask) {
    const u32 stage_img_cnt = static_cast<u32>(stage.images.size());
    const u32 stage_smp_cnt = static_cast<u32>(stage.samplers.size());
    if (stage_img_cnt == 0u && stage_smp_cnt == 0u) {
        return;
    }
    BB_SECTION(BindTextures);

    if (stage_img_cnt != 0u) {
        const u32 first_image_idx = image_infos.size();
        bool fast_ok = false;
        const bool allow_raw_intern =
            bb_native_stream::SubEnabled(bb_native_stream::kNsBit_RawPm4Intern);
        if (bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SrvFastCache) &&
            native_srv_fast_cache && native_srv_cache &&
            !BbToggle::Disabled(BbToggle::TextureSetMemo) &&
            !(ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
              BbSettings::Get().ui_upscale.load(std::memory_order_relaxed))) [[likely]] {
            const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
            const u64 cur_reg_gen = texture_cache.RegistryGeneration();
            const u8 cur_tick8 = static_cast<u8>(scheduler.CurrentTick());
            const bool reduced_proxies = scene_targets && scene_targets->Reduced();
            const bool stage_proxy_safe =
                reduced_proxies &&
                (Shader::Backend::SPIRV::IsNativeProxySafeShader(stage.pgm_hash) ||
                 (stage.pgm_hash == 0x00000000c45c51cbULL &&
                  BbSettings::EffectiveAoAlgorithm() > 0));
            const bool prompts_active = prompts && prompts->Active();
            const u8 tq_bits = static_cast<u8>(
                std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3)
                << 4);
            fast_ok = true;
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                const auto& res = stage.images[i];
                const auto& sf = res.sharp_fetch;
                u32 tmp_dw[8];
                const u32* raw_dw = nullptr;
                if (((img_contig_mask >> i) & 1u) != 0u) [[likely]] {
                    raw_dw = stage_flat + sf.offsets[0];
                } else {
                    for (u32 k = 0; k < 8u; ++k) {
                        tmp_dw[k] = stage_flat[sf.offsets[k]];
                    }
                    raw_dw = tmp_dw;
                }
                const u32 dw0 = raw_dw[0];
                const u32 dw1 = raw_dw[1];
                if (dw0 == 0u && (dw1 & 0x3Fu) == 0u) [[unlikely]] {
                    if (i == 0u && out_first_srv_dw7) {
                        *out_first_srv_dw7 = raw_dw[7];
                    }
                    fast_ok = false;
                    break;
                }
                if (res.is_depth) {
                    const auto dfmt = Gcn::RemapDataFormat(
                        static_cast<Gcn::DataFormat>((dw1 >> 20) & 0x3Fu));
                    if (dfmt != Gcn::DataFormat::Format16 && dfmt != Gcn::DataFormat::Format32) {
                        if (i == 0u && out_first_srv_dw7) {
                            *out_first_srv_dw7 = raw_dw[7];
                        }
                        fast_ok = false;
                        break;
                    }
                }
                u32 dw7 = raw_dw[7];
                u16 uid = static_cast<u16>(dw7 & 0xFFFFu);
                if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic || uid == 0u)
                    [[unlikely]] {
                    // Intern untagged RT/shadow/Scaleform SRVs on a local stack copy (never
                    // mutating `stage_flat`) so Tier 1/2 still hit O(1) without bailing the stage.
                    if (allow_raw_intern) {
                        if (raw_dw != tmp_dw) {
                            std::memcpy(tmp_dw, raw_dw, sizeof(tmp_dw));
                            raw_dw = tmp_dw;
                        }
                        VideoCore::DirectTextures::RegisterNativeSrv(tmp_dw, 0u, false);
                        dw7 = tmp_dw[7];
                        uid = static_cast<u16>(dw7 & 0xFFFFu);
                    }
                    if ((dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic || uid == 0u) {
                        if (i == 0u && out_first_srv_dw7) {
                            *out_first_srv_dw7 = dw7;
                        }
                        fast_ok = false;
                        break;
                    }
                }
                if (i == 0u && out_first_srv_dw7) {
                    *out_first_srv_dw7 = dw7;
                }
                u64 qw0 = 0;
                std::memcpy(&qw0, &raw_dw[0], sizeof(u64));
                if (stage.sw_stage == Shader::SwStage::Fragment &&
                    BbPortraitRemaster::IsRegisteredTargetFast((qw0 & 0x0000003fffffffffull) << 8)) {
                    fast_ok = false;
                    break;
                }
                const u32 rest_sig = ComputeSrvRestSig(raw_dw);
                const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;

                // Tier 1: Compact 32-byte `NativeSrvFastEntry` (`qw0 + rest_sig + dw7_tag`)
                // matching all 28 T# bytes with zero seqlock and 2x L2 cache density.
                auto& fe = native_srv_fast_cache[uid];
                if (fe.res_flags_valid == (rflags | 1u) && fe.dw7_tag == dw7 && fe.qw0 == qw0 &&
                    fe.rest_sig == rest_sig) [[likely]] {
                    if (fe.imm_epoch16 != cur_imm_epoch16) [[unlikely]] {
                        const auto& slow = native_srv_cache[uid];
                        bool still_ok = false;
                        if (slow.found_id == fe.id && slow.flags == rflags &&
                            texture_cache.IsRegisteredImmutable(fe.id, slow.found_uid)) {
                            const auto& img = texture_cache.GetImageUntouched(fe.id);
                            constexpr auto BadFlags = VideoCore::ImageFlagBits::Dirty |
                                                      VideoCore::ImageFlagBits::GpuModified |
                                                      VideoCore::ImageFlagBits::SharedHotPage;
                            still_ok =
                                img.backing && !img.binding.needs_rebind &&
                                !img.binding.is_target &&
                                !VideoCore::True(img.flags & BadFlags) &&
                                img.backing->subresource_states.empty() &&
                                img.backing->state.layout ==
                                    vk::ImageLayout::eShaderReadOnlyOptimal &&
                                img.backing->state.access_mask ==
                                    vk::AccessFlagBits2::eShaderRead &&
                                (img.backing->state.pl_stage &
                                 vk::PipelineStageFlagBits2::eAllGraphics) ==
                                    vk::PipelineStageFlagBits2::eAllGraphics &&
                                static_cast<VkImageView>(fe.view) != VK_NULL_HANDLE;
                        }
                        if (!still_ok) {
                            fe.res_flags_valid = 0u;
                            fast_ok = false;
                            break;
                        }
                        fe.imm_epoch16 = cur_imm_epoch16;
                    }
                    if (fe.last_access_tick8 != cur_tick8) [[unlikely]] {
                        fe.last_access_tick8 = cur_tick8;
                        texture_cache.NoteMtImageAccess(fe.id);
                    }
                    image_infos.emplace_back(VK_NULL_HANDLE, fe.view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal);
                    continue;
                }

                // Tier 2: Settled RT/Depth/Shadow or unpromoted immutable SRV via `native_srv_cache`
                // with full 28-byte match (zero `ValidateNativeSrvTag` seqlock).
                u64 qw1 = 0, qw2 = 0;
                std::memcpy(&qw1, &raw_dw[2], sizeof(u64));
                std::memcpy(&qw2, &raw_dw[4], sizeof(u64));
                const u32 dw6 = raw_dw[6];
                const u8 gen8 = static_cast<u8>((dw7 >> 16) & 0xFFu);
                const auto& slow = native_srv_cache[uid];
                bool tier2_ok = false;
                vk::ImageView tier2_view{};
                if (slow.flags == rflags && slow.srv_gen8 == gen8 && slow.sharp[0] == qw0 &&
                    slow.sharp[1] == qw1 && slow.sharp[2] == qw2 &&
                    static_cast<u32>(slow.sharp[3]) == dw6 && slow.found_id &&
                    slow.view_memo.image_id == slow.found_id && slow.view_memo.view_id &&
                    (slow.found_generation == cur_reg_gen ||
                     (slow.found_direct_immutable &&
                      texture_cache.IsRegisteredImmutable(slow.found_id, slow.found_uid)))) {
                    bool is_active_target = (slow.found_id == db_desc.first);
                    for (u32 c = 0; !is_active_target && c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                        if (cb_descs[c].first == slow.found_id) {
                            is_active_target = true;
                        }
                    }
                    if (!is_active_target &&
                        !(upscaler && upscaler->RedirectsSampledMt(slow.found_id))) {
                        auto& img = texture_cache.GetImageUntouched(slow.found_id);
                        constexpr auto BadTier2Flags = VideoCore::ImageFlagBits::Dirty |
                                                       VideoCore::ImageFlagBits::SharedHotPage;
                        const bool prompt_bypass =
                            prompts_active &&
                            (img.prompt_icon || img.prompt_atlas || img.MaybePromptIcon());
                        const bool proxy_bypass =
                            reduced_proxies && !(res.needs_native && !stage_proxy_safe) &&
                            img.scene_proxy;
                        if (img.image_uid == slow.found_uid && img.backing &&
                            !img.backing->HasPendingClear() &&
                            img.backing == slow.view_memo.backing && !img.binding.needs_rebind &&
                            !img.binding.is_target && !prompt_bypass && !proxy_bypass &&
                            !VideoCore::True(img.flags & BadTier2Flags) &&
                            img.backing->subresource_states.empty() &&
                            img.backing->state.layout ==
                                vk::ImageLayout::eShaderReadOnlyOptimal &&
                            img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                            (img.backing->state.pl_stage &
                             vk::PipelineStageFlagBits2::eAllGraphics) ==
                                vk::PipelineStageFlagBits2::eAllGraphics &&
                            !texture_cache.GetAssociatedDepth(img)) {
                            tier2_view =
                                texture_cache.GetImageView(slow.view_memo.view_id).image_view.get();
                            if (static_cast<VkImageView>(tier2_view) != VK_NULL_HANDLE) {
                                tier2_ok = true;
                                img.usage.texture = 1u;
                                texture_cache.MarkFound(slow.found_id);
                                texture_cache.NoteMtImageAccess(slow.found_id);
                                if (slow.found_direct_immutable && !img.scene_proxy &&
                                    !img.prompt_icon && !img.prompt_atlas &&
                                    !img.MaybePromptIcon() &&
                                    !VideoCore::True(img.flags &
                                                     VideoCore::ImageFlagBits::GpuModified)) {
                                    fe.qw0 = qw0;
                                    fe.view = tier2_view;
                                    fe.dw7_tag = dw7;
                                    fe.rest_sig = rest_sig;
                                    fe.id = slow.found_id;
                                    fe.imm_epoch16 = cur_imm_epoch16;
                                    fe.last_access_tick8 = cur_tick8;
                                    fe.res_flags_valid = rflags | 1u;
                                }
                            }
                        }
                    }
                }
                if (!tier2_ok) {
                    fast_ok = false;
                    break;
                }
                image_infos.emplace_back(VK_NULL_HANDLE, tier2_view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal);
            }
            if (fast_ok) {
                ++texture_set_hits;
                out_srv_fast += stage_img_cnt;
                BbStats::native_tex_hits.fetch_add(stage_img_cnt, std::memory_order_relaxed);
                for (u32 i = 0; i < stage_img_cnt; ++i) {
                    set_writes[write_index++] = vk::WriteDescriptorSet{
                        .dstBinding = binding.unified++,
                        .descriptorCount = 1,
                        .descriptorType = vk::DescriptorType::eSampledImage,
                        .pImageInfo = &image_infos[first_image_idx + i],
                    };
                }
            } else {
                image_infos.resize(first_image_idx);
            }
        }

        if (!fast_ok) {
            for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                if (const auto cid = cb_descs[c].first) {
                    auto& cimg = texture_cache.GetImageUntouched(cid);
                    if (!cimg.binding.is_target) {
                        cimg.binding.is_target = 1u;
                        bound_images.push_back(cid);
                    }
                }
            }
            if (const auto did = db_desc.first) {
                auto& dimg = texture_cache.GetImageUntouched(did);
                if (!dimg.binding.is_target) {
                    dimg.binding.is_target = 1u;
                    bound_images.push_back(did);
                }
            }
            std::array<Gcn::Image, Shader::NUM_IMAGES> local_sharps{};
            for (u32 i = 0; i < stage_img_cnt; ++i) {
                const auto& idesc = stage.images[i];
                const auto& sf = idesc.sharp_fetch;
                u32 raw_dw[8];
                if (((img_contig_mask >> i) & 1u) != 0u) [[likely]] {
                    std::memcpy(raw_dw, stage_flat + sf.offsets[0], sizeof(raw_dw));
                } else {
                    for (u32 k = 0; k < 8u; ++k) {
                        raw_dw[k] = stage_flat[sf.offsets[k]];
                    }
                }
                if (allow_raw_intern &&
                    ((raw_dw[7] >> 24) != VideoCore::DirectTextures::kSrvTagMagic ||
                     (raw_dw[7] & 0xFFFFu) == 0u) &&
                    (raw_dw[0] != 0u || (raw_dw[1] & 0x3Fu) != 0u)) {
                    VideoCore::DirectTextures::RegisterNativeSrv(raw_dw, 0u, false);
                }
                if (i == 0u && out_first_srv_dw7) {
                    *out_first_srv_dw7 = raw_dw[7];
                }
                Gcn::Image tsharp{};
                std::memcpy(&tsharp, raw_dw, sizeof(raw_dw));
                if (!tsharp.Valid()) {
                    tsharp = Gcn::Image::Null(idesc.is_depth);
                } else if (idesc.is_depth) {
                    const auto dfmt = tsharp.GetDataFmt();
                    if (dfmt != Gcn::DataFormat::Format16 && dfmt != Gcn::DataFormat::Format32) {
                        tsharp = Gcn::Image::Null(true);
                    }
                }
                local_sharps[i] = tsharp;
            }
            out_srv_slow += stage_img_cnt;
            BindTextures(stage, nullptr, binding, write_index, barrier, /*on_helper=*/false,
                         local_sharps.data(), /*bind_samplers=*/false);
        }
    }

    // Single-pass direct samplers (zero `UnpackAndCleanSampler` atomic seqlock on O(1) hit).
    if (stage_smp_cnt != 0u) {
        if (pending_portrait_sampler && stage_smp_cnt == 1u) {
            const vk::Sampler studio_smp = pending_portrait_sampler;
            pending_portrait_sampler = VK_NULL_HANDLE;
            image_infos.emplace_back(studio_smp, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = binding.unified++,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &image_infos.back(),
            };
            return;
        }
        pending_portrait_sampler = VK_NULL_HANDLE;
        Gcn::BorderColorBuffer bc_base{};
        bc_base.base_addr = ta_bc_base_addr;
        const u32 color_bias_bits = std::bit_cast<u32>(sampler_lod_bias);
        const bool aniso_off = BbToggle::Disabled(BbToggle::ForcedAniso);
        const u8 forced_aniso = aniso_off
            ? u8(0)
            : u8(std::clamp(BbSettings::Get().anisotropic.load(std::memory_order_relaxed), 0, 16));
        const u64 cur_evict_gen = texture_cache.SamplerEvictGeneration();
        const bool allow_smp_fast =
            bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SamplerFastCache);
        static const bool n2_native_tex =
            gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN2_NativeTextures);
        u64 local_smp_hits = 0u;
        for (u32 s = 0; s < stage_smp_cnt; ++s) {
            const auto& sampler = stage.samplers[s];
            Gcn::Sampler ssharp{};
            if (((smp_contig_mask >> s) & 1u) != 0u) [[likely]] {
                std::memcpy(&ssharp, stage_flat + sampler.sharp_fetch.offsets[0], sizeof(ssharp));
            } else {
                ssharp = sampler.GetSharpDirect(stage_flat);
            }
            const bool cube_clamp =
                s < 16u && ((pure_cube_sampler_mask >> s) & 1u) != 0u;
            const u32 variant = SamplerLodBiasPolicy::SelectStageBVariant(
                sampler.is_depth, /*pipeline_is_compute=*/false, sampler.no_lod_bias, cube_clamp);
            const bool uses_bias = SamplerLodBiasPolicy::StageBVariantUsesLodBias(variant);
            const bool apply_cube_clamp = SamplerLodBiasPolicy::StageBVariantUsesCubeClamp(variant);
            const float eff_lod_bias = SamplerLodBiasPolicy::EffectiveLodBias(
                sampler_lod_bias, sampler.is_depth, sampler.no_lod_bias, cube_clamp);
            const u32 dw3 = reinterpret_cast<const u32*>(&ssharp)[3];
            if (allow_smp_fast &&
                ((dw3 >> 24) & 0x3Fu) == VideoCore::DirectTextures::kSamplerTagMagic &&
                native_sampler_cache) [[likely]] {
                const u32 cand_uid = (dw3 >> 12) & 0xFFFu;
                if (cand_uid != 0u && cand_uid < VideoCore::DirectTextures::kMaxNativeSamplers)
                    [[likely]] {
                    auto& sc = native_sampler_cache[cand_uid];
                    if (sc.handles[variant] && sc.tagged_sharp == ssharp &&
                        sc.touched_ticks[variant] == cur_evict_gen &&
                        sc.forced_aniso == forced_aniso && sc.forced_aniso_off == aniso_off &&
                        (!uses_bias || sc.bias_bits == color_bias_bits) &&
                        sc.bc_base.base_addr == bc_base.base_addr) [[likely]] {
                        ++out_smp_fast;
                        ++local_smp_hits;
                        image_infos.push_back(sc.desc_infos[variant]);
                        set_writes[write_index++] = vk::WriteDescriptorSet{
                            .dstBinding = binding.unified++,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eSampler,
                            .pImageInfo = &image_infos.back(),
                        };
                        continue;
                    }
                }
            }
            // Point 9 (P9.4): Lock-free 32-entry MRU for untagged & `post_op` (`DisableAniso`)
            // samplers (avoids repeated `UnpackAndCleanSampler` + `RegisterNativeSampler` mutex).
            const u32* sdw = reinterpret_cast<const u32*>(&ssharp);
            const u32 mru_slot =
                ((sdw[0] ^ (sdw[1] >> 5) ^ (sdw[2] >> 11) ^ sdw[3] ^ (variant << 3)) & 31u);
            auto& rm = raw_sampler_mru[mru_slot];
            if (allow_smp_fast && rm.variant == static_cast<u8>(variant) &&
                rm.evict_gen == cur_evict_gen && rm.raw_sharp == ssharp &&
                rm.forced_aniso == forced_aniso && rm.forced_aniso_off == aniso_off &&
                (!uses_bias || rm.bias_bits == color_bias_bits) &&
                rm.bc_base_addr == bc_base.base_addr) [[likely]] {
                ++out_smp_fast;
                ++local_smp_hits;
                image_infos.push_back(rm.desc_info);
                set_writes[write_index++] = vk::WriteDescriptorSet{
                    .dstBinding = binding.unified++,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eSampler,
                    .pImageInfo = &image_infos.back(),
                };
                continue;
            }
            ++out_smp_slow;
            const Gcn::Sampler orig_raw_ssharp = ssharp;
            auto tagged_ssharp = ssharp;
            u16 smp_uid = VideoCore::DirectTextures::UnpackAndCleanSampler(ssharp);
            if (smp_uid == 0u && n2_native_tex) {
                if (VideoCore::DirectTextures::RegisterNativeSampler(&ssharp) != 0u) {
                    tagged_ssharp = ssharp;
                    smp_uid = VideoCore::DirectTextures::UnpackAndCleanSampler(ssharp);
                }
            }
            vk::Sampler vk_sampler{};
            if (smp_uid != 0u && native_sampler_cache) {
                ++local_smp_hits;
                auto& sc = native_sampler_cache[smp_uid];
                if (!(sc.clean_sharp == ssharp) || sc.forced_aniso != forced_aniso ||
                    sc.forced_aniso_off != aniso_off ||
                    sc.bc_base.base_addr != bc_base.base_addr) {
                    sc.tagged_sharp = tagged_ssharp;
                    sc.clean_sharp = ssharp;
                    sc.bias_bits = color_bias_bits;
                    sc.bc_base = bc_base;
                    sc.forced_aniso = forced_aniso;
                    sc.forced_aniso_off = aniso_off;
                    sc.touched_ticks.fill(~0ULL);
                    sc.handles = {};
                    sc.desc_infos = {};
                } else if (uses_bias && sc.bias_bits != color_bias_bits) {
                    sc.bias_bits = color_bias_bits;
                    sc.touched_ticks[0] = ~0ULL;
                    sc.touched_ticks[1] = ~0ULL;
                    sc.handles[0] = VK_NULL_HANDLE;
                    sc.handles[1] = VK_NULL_HANDLE;
                    sc.desc_infos[0] = vk::DescriptorImageInfo{};
                    sc.desc_infos[1] = vk::DescriptorImageInfo{};
                }
                if (sc.handles[variant] && sc.touched_ticks[variant] == cur_evict_gen) [[likely]] {
                    sc.tagged_sharp = tagged_ssharp;
                    vk_sampler = sc.handles[variant];
                } else {
                    auto eff_sharp = ssharp;
                    ForceAnisotropy(eff_sharp, sampler.is_depth);
                    SamplerLodBiasPolicy::ApplyCubeClampToEdge(eff_sharp, apply_cube_clamp);
                    vk_sampler = texture_cache.GetSampler(eff_sharp, bc_base, sampler.is_depth,
                                                          eff_lod_bias);
                    sc.tagged_sharp = tagged_ssharp;
                    sc.handles[variant] = vk_sampler;
                    sc.desc_infos[variant] = vk::DescriptorImageInfo{
                        vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
                    sc.touched_ticks[variant] = cur_evict_gen;
                }
            } else {
                ForceAnisotropy(ssharp, sampler.is_depth);
                SamplerLodBiasPolicy::ApplyCubeClampToEdge(ssharp, apply_cube_clamp);
                vk_sampler =
                    texture_cache.GetSampler(ssharp, bc_base, sampler.is_depth, eff_lod_bias);
            }
            const vk::DescriptorImageInfo dinfo{vk_sampler, VK_NULL_HANDLE,
                                                vk::ImageLayout::eGeneral};
            rm.raw_sharp = orig_raw_ssharp;
            rm.evict_gen = cur_evict_gen;
            rm.bias_bits = color_bias_bits;
            rm.bc_base_addr = bc_base.base_addr;
            rm.desc_info = dinfo;
            rm.variant = static_cast<u8>(variant);
            rm.forced_aniso = forced_aniso;
            rm.forced_aniso_off = aniso_off;
            image_infos.push_back(dinfo);
            set_writes[write_index++] = vk::WriteDescriptorSet{
                .dstBinding = binding.unified++,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampler,
                .pImageInfo = &image_infos.back(),
            };
        }
        if (local_smp_hits != 0u) {
            BbStats::native_tex_hits.fetch_add(local_smp_hits, std::memory_order_relaxed);
        }
    }
}

// bbport: the PS4 build samples most scene textures with little or no anisotropic filtering.
// Behind the temporal upscaler the output shows the detail of the output's mip level, and
// surfaces seen at a grazing angle (stairs, floors, walls along the view) stay blurred.
// Mipmapped linear samplers of graphics draws get BB_ANISO (16; 0 = the game's) times.
void Rasterizer::ForceAnisotropy(Gcn::Sampler& sharp, bool is_depth) const {
    const int forced = BbSettings::Get().anisotropic.load(std::memory_order_relaxed);
    static const bool verbose_sampler = [] {
        const char* e = std::getenv("BB_VERBOSE_STATS");
        return e && e[0] == '1';
    }();
    if (verbose_sampler && !is_depth && !pipeline_is_compute) {
        // The game's filters, once per kind: min filter, mip filter, ratio.
        static std::atomic<u64> seen{0};
        const u32 kind = u32(sharp.xy_min_filter) * 3 * 5 + u32(sharp.mip_filter) * 5 +
                         u32(sharp.max_aniso);
        if (kind < 64 && !(seen.load(std::memory_order_relaxed) & (1ull << kind)) &&
            !(seen.fetch_or(1ull << kind, std::memory_order_relaxed) & (1ull << kind))) {
            std::printf("Sampler: game uses min filter %u, mip filter %u, anisotropy %.0fx\n",
                        u32(sharp.xy_min_filter), u32(sharp.mip_filter),
                        sharp.MaxAniso());
        }
    }
    if (forced <= 1 || is_depth || pipeline_is_compute || BbToggle::Disabled(BbToggle::ForcedAniso) ||
        sharp.mip_filter == Gcn::MipFilter::None ||
        (sharp.xy_min_filter != Gcn::Filter::Bilinear &&
         sharp.xy_min_filter != Gcn::Filter::AnisoLinear)) {
        return;
    }
    const auto ratio = forced >= 16 ? Gcn::AnisoRatio::Sixteen
        : forced >= 8 ? Gcn::AnisoRatio::Eight
        : forced >= 4 ? Gcn::AnisoRatio::Four : Gcn::AnisoRatio::Two;
    if (Gcn::IsAnisoFilter(sharp.xy_min_filter) && sharp.MaxAniso() >= forced) {
        return;
    }
    sharp.xy_min_filter = Gcn::Filter::AnisoLinear;
    if (sharp.xy_mag_filter == Gcn::Filter::Bilinear) {
        sharp.xy_mag_filter = Gcn::Filter::AnisoLinear;
    }
    sharp.max_aniso = ratio;
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              u16 pure_cube_sampler_mask) {
    if (stage.samplers.empty()) {
        pending_portrait_sampler = VK_NULL_HANDLE;
        return;
    }
    if (pending_portrait_sampler && stage.samplers.size() == 1u) {
        const vk::Sampler studio_smp = pending_portrait_sampler;
        pending_portrait_sampler = VK_NULL_HANDLE;
        image_infos.emplace_back(studio_smp, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &image_infos.back(),
        };
        return;
    }
    pending_portrait_sampler = VK_NULL_HANDLE;
    const auto bc_base = Regs().ta_bc_base;
    const u32 color_bias_bits = std::bit_cast<u32>(sampler_lod_bias);
    const bool aniso_off = BbToggle::Disabled(BbToggle::ForcedAniso);
    const u8 forced_aniso = aniso_off
        ? u8(0)
        : u8(std::clamp(BbSettings::Get().anisotropic.load(std::memory_order_relaxed), 0, 16));
    const u64 cur_evict_gen = texture_cache.SamplerEvictGeneration();
    u64 local_native_hits = 0;
    u64 local_native_misses = 0;

    const u32* const stage_flat = stage.FlatUserData().data();
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        auto ssharp = prepared ? prepared->sampler_sharps[sampler_index]
                               : sampler.GetSharpDirect(stage_flat);
        const bool cube_clamp =
            sampler_index < 16u && ((pure_cube_sampler_mask >> sampler_index) & 1u) != 0u;
        const u32 variant = SamplerLodBiasPolicy::SelectStageBVariant(
            sampler.is_depth, pipeline_is_compute, sampler.no_lod_bias, cube_clamp);
        const bool uses_bias = SamplerLodBiasPolicy::StageBVariantUsesLodBias(variant);
        const bool apply_cube_clamp = SamplerLodBiasPolicy::StageBVariantUsesCubeClamp(variant);
        const float eff_lod_bias = SamplerLodBiasPolicy::EffectiveLodBias(
            sampler_lod_bias, sampler.is_depth, sampler.no_lod_bias, cube_clamp);
        const u32 dw3 = reinterpret_cast<const u32*>(&ssharp)[3];
        if (((dw3 >> 24) & 0x3Fu) == VideoCore::DirectTextures::kSamplerTagMagic &&
            native_sampler_cache) [[likely]] {
            const u32 cand_uid = (dw3 >> 12) & 0xFFFu;
            if (cand_uid != 0 && cand_uid < VideoCore::DirectTextures::kMaxNativeSamplers)
                [[likely]] {
                auto& sc = native_sampler_cache[cand_uid];
                if (sc.handles[variant] && sc.tagged_sharp == ssharp &&
                    sc.touched_ticks[variant] == cur_evict_gen &&
                    sc.forced_aniso == forced_aniso &&
                    sc.forced_aniso_off == aniso_off &&
                    (!uses_bias || sc.bias_bits == color_bias_bits) &&
                    sc.bc_base.base_addr == bc_base.base_addr) [[likely]] {
                    ++local_native_hits;
                    image_infos.push_back(sc.desc_infos[variant]);
                    set_writes[write_index++] = vk::WriteDescriptorSet{
                        .dstBinding = binding.unified++,
                        .descriptorCount = 1,
                        .descriptorType = vk::DescriptorType::eSampler,
                        .pImageInfo = &image_infos.back(),
                    };
                    continue;
                }
            }
        }
        auto tagged_ssharp = ssharp;
        u16 smp_uid = VideoCore::DirectTextures::UnpackAndCleanSampler(ssharp);
        static const bool n2_native_tex =
            gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN2_NativeTextures);
        if (smp_uid == 0 && n2_native_tex) {
            if (VideoCore::DirectTextures::RegisterNativeSampler(&ssharp) != 0) {
                tagged_ssharp = ssharp;
                smp_uid = VideoCore::DirectTextures::UnpackAndCleanSampler(ssharp);
            }
        }
        vk::Sampler vk_sampler{};
        if (smp_uid != 0 && native_sampler_cache) {
            ++local_native_hits;
            auto& sc = native_sampler_cache[smp_uid];
            if (!(sc.clean_sharp == ssharp) || sc.forced_aniso != forced_aniso ||
                sc.forced_aniso_off != aniso_off ||
                sc.bc_base.base_addr != bc_base.base_addr) {
                sc.tagged_sharp = tagged_ssharp;
                sc.clean_sharp = ssharp;
                sc.bias_bits = color_bias_bits;
                sc.bc_base = bc_base;
                sc.forced_aniso = forced_aniso;
                sc.forced_aniso_off = aniso_off;
                sc.touched_ticks.fill(~0ULL);
                sc.handles = {};
                sc.desc_infos = {};
            } else if (uses_bias && sc.bias_bits != color_bias_bits) {
                sc.bias_bits = color_bias_bits;
                sc.touched_ticks[0] = ~0ULL;
                sc.touched_ticks[1] = ~0ULL;
                sc.handles[0] = VK_NULL_HANDLE;
                sc.handles[1] = VK_NULL_HANDLE;
                sc.desc_infos[0] = vk::DescriptorImageInfo{};
                sc.desc_infos[1] = vk::DescriptorImageInfo{};
            }
            if (sc.handles[variant] && sc.touched_ticks[variant] == cur_evict_gen) [[likely]] {
                sc.tagged_sharp = tagged_ssharp;
                vk_sampler = sc.handles[variant];
            } else {
                auto eff_sharp = ssharp;
                ForceAnisotropy(eff_sharp, sampler.is_depth);
                SamplerLodBiasPolicy::ApplyCubeClampToEdge(eff_sharp, apply_cube_clamp);
                vk_sampler =
                    texture_cache.GetSampler(eff_sharp, bc_base, sampler.is_depth, eff_lod_bias);
                sc.tagged_sharp = tagged_ssharp;
                sc.handles[variant] = vk_sampler;
                sc.desc_infos[variant] = vk::DescriptorImageInfo{
                    vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
                sc.touched_ticks[variant] = cur_evict_gen;
                if (mt_sampler_publish &&
                    variant != SamplerLodBiasPolicy::kStageBVariantCsColor) {
                    auto& mp = mt_sampler_publish[smp_uid];
                    u32 exp = mp.seq.load(std::memory_order_relaxed) & ~1u;
                    if (mp.seq.compare_exchange_strong(exp, exp + 1u, std::memory_order_acquire,
                                                       std::memory_order_relaxed)) {
                        std::memcpy(mp.tagged_words.data(), &tagged_ssharp, sizeof(tagged_ssharp));
                        mp.bias_bits = sc.bias_bits;
                        mp.bc_base_addr = bc_base.base_addr;
                        mp.evict_gen = static_cast<u32>(cur_evict_gen);
                        mp.forced_aniso = forced_aniso;
                        mp.forced_aniso_off = static_cast<u8>(aniso_off);
                        mp.handles[SamplerLodBiasPolicy::kMtSlotGfxColor] =
                            static_cast<VkSampler>(
                                sc.touched_ticks[SamplerLodBiasPolicy::kStageBVariantGfxColor] ==
                                        cur_evict_gen
                                    ? sc.handles[SamplerLodBiasPolicy::kStageBVariantGfxColor]
                                    : vk::Sampler{});
                        mp.handles[SamplerLodBiasPolicy::kMtSlotDepth] = static_cast<VkSampler>(
                            sc.touched_ticks[SamplerLodBiasPolicy::kStageBVariantDepth] ==
                                    cur_evict_gen
                                ? sc.handles[SamplerLodBiasPolicy::kStageBVariantDepth]
                                : vk::Sampler{});
                        mp.handles[SamplerLodBiasPolicy::kMtSlotGfxColorUnbiased] =
                            static_cast<VkSampler>(
                                sc.touched_ticks
                                            [SamplerLodBiasPolicy::kStageBVariantGfxColorUnbiased] ==
                                        cur_evict_gen
                                    ? sc.handles
                                          [SamplerLodBiasPolicy::kStageBVariantGfxColorUnbiased]
                                    : vk::Sampler{});
                        mp.handles[SamplerLodBiasPolicy::kMtSlotGfxCubeClamp] =
                            static_cast<VkSampler>(
                                sc.touched_ticks[SamplerLodBiasPolicy::kStageBVariantGfxCubeClamp] ==
                                        cur_evict_gen
                                    ? sc.handles[SamplerLodBiasPolicy::kStageBVariantGfxCubeClamp]
                                    : vk::Sampler{});
                        std::atomic_thread_fence(std::memory_order_release);
                        mp.seq.store(exp + 2u, std::memory_order_release);
                    }
                }
            }
        } else {
            ++local_native_misses;
            ForceAnisotropy(ssharp, sampler.is_depth);
            SamplerLodBiasPolicy::ApplyCubeClampToEdge(ssharp, apply_cube_clamp);
            vk_sampler =
                texture_cache.GetSampler(ssharp, bc_base, sampler.is_depth, eff_lod_bias);
        }
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &image_infos.back(),
        };
    }

    if (local_native_hits != 0) {
        BbStats::native_tex_hits.fetch_add(local_native_hits, std::memory_order_relaxed);
    }
    if (local_native_misses != 0) {
        BbStats::native_tex_misses.fetch_add(local_native_misses, std::memory_order_relaxed);
    }
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const u64* image_hashes,
                                     u64 precomputed_key, u32 first_image_idx, bool& barrier,
                                     TextureSet*& slot, u64& out_key) {
    out_key = 0;
    const u32 count = static_cast<u32>(stage.images.size());
    if (!image_hashes || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        return false;
    }
    u64 key = precomputed_key;
    if (key == 0) {
        key = XXH3_64bits_withSeed(image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage)) |
              1ULL;
    }
    static_assert(((std::tuple_size_v<decltype(texture_sets)> / 2) &
                   ((std::tuple_size_v<decltype(texture_sets)> / 2) - 1)) == 0);
    // `key` always has bit 0 forced to 1 (`| 1ULL`), so shift right by 1 before masking so all
    // 8192 buckets (16384 ways) are utilized instead of only odd buckets.
    auto* pair = &texture_sets[((key >> 1) & ((texture_sets.size() / 2) - 1)) * 2];
    const u64 generation = texture_cache.RegistryGeneration();
    const u64 tq_tag = static_cast<u64>(
        std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3));
    const u64 port_epoch = static_cast<u64>(BbPortraitRemaster::RegistrationEpoch() & 0xFFFFFu);
    const u64 scene_gen = (scene_targets->Generation() << 22) | (port_epoch << 2) | tq_tag;

    const auto key_matches = [&](const TextureSet& cand) {
        return cand.key == key && cand.stage == &stage &&
               std::equal(cand.hashes.begin(), cand.hashes.begin() + count, image_hashes);
    };
    TextureSet* matched = nullptr;
    if (key_matches(pair[0])) {
        matched = &pair[0];
    } else if (key_matches(pair[1])) {
        matched = &pair[1];
    }

    if (!matched) {
        for (const auto& image : stage.images) {
            if (image.is_written ||
                image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Defer victim allocation until BindTextures confirms `set_ok` so uncacheable draws
        // (prompt icons/atlas, feedback targets, mip arrays) never evict live cached texture sets.
        out_key = key;
        slot = nullptr;
        return false;
    }

    out_key = key;
    TextureSet& set = *matched;
    set.last_use = ++texture_set_use_counter;
    slot = &set;

    const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
    bool gen_ok = (set.generation == generation);
    if (!gen_ok && set.count == count && set.all_direct_immutable) {
        if (set.imm_epoch16 == cur_imm_epoch16) [[likely]] {
            set.generation = generation;
            gen_ok = true;
        } else {
            bool all_live = true;
            for (u32 i = 0; i < count; ++i) {
                const auto& entry = set.entries[i];
                if (entry.id && !texture_cache.IsRegisteredImmutable(entry.id, entry.image_uid)) {
                    all_live = false;
                    break;
                }
            }
            if (all_live) {
                set.generation = generation;
                set.imm_epoch16 = cur_imm_epoch16;
                gen_ok = true;
            }
        }
    }

    if (set.count != count || !gen_ok || set.scene_generation != scene_gen) {
        ++texture_set_why[set.count == 0 ? 3 : 1];
        ++texture_set_misses;
        set.imm_epoch16 = 0;
        set.count = 0;
        set.valid_entries = 0;
        set.generation = ~0ull;
        set.all_direct_immutable = false;
        return false;
    }

    const bool prompts_on = prompts->Active();
    const bool upscaler_on = upscaler->Enabled();
    const auto record_set_stats = [&]() noexcept {
        ++texture_set_hits;
        const u32 valid_entries = set.valid_entries;
        const u32 set_nat = std::min<u32>(set.native_count, valid_entries);
        if (set_nat != 0) {
            BbStats::native_tex_hits.fetch_add(set_nat, std::memory_order_relaxed);
        }
        if (valid_entries > set_nat) {
            BbStats::native_tex_misses.fetch_add(valid_entries - set_nat,
                                                 std::memory_order_relaxed);
        }
        slot = nullptr;
    };

    // N3.2 + Phase 3.4: Single-pass zero-write fast path when every non-null texture in the set is
    // a settled read-only DirectImmutable asset in ShaderReadOnlyOptimal. When `imm_epoch16`
    // matches `ImmutableRoEpoch16()`, even `GetImageUntouched` / `HostImage` pointer chases are
    // skipped completely.
    if (set.all_direct_immutable) {
        if (set.imm_epoch16 == cur_imm_epoch16 &&
            !(ui_pass_started && stage.sw_stage == Shader::SwStage::Fragment &&
              BbSettings::Get().ui_upscale.load(std::memory_order_relaxed))) [[likely]] {
            for (u32 i = 0; i < count; ++i) {
                const auto& entry = set.entries[i];
                if (!entry.id) {
                    image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE,
                                             vk::ImageLayout::eGeneral);
                } else {
                    texture_cache.NoteMtImageAccess(entry.id);
                    image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal);
                }
            }
            record_set_stats();
            return true;
        }
        bool fast_ok = true;
        for (u32 i = 0; i < count; ++i) {
            const auto& entry = set.entries[i];
            if (!entry.id) {
                image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
                continue;
            }
            if (!entry.immutable_ro) {
                fast_ok = false;
                break;
            }
            const auto& image = texture_cache.GetImageUntouched(entry.id);
            if (image.backing != entry.backing || image.binding.needs_rebind ||
                image.binding.is_target ||
                VideoCore::True(image.flags &
                                (VideoCore::ImageFlagBits::Dirty |
                                 VideoCore::ImageFlagBits::GpuModified |
                                 VideoCore::ImageFlagBits::SharedHotPage)) ||
                !image.backing->subresource_states.empty() ||
                image.backing->state.layout != vk::ImageLayout::eShaderReadOnlyOptimal ||
                image.backing->state.access_mask != vk::AccessFlagBits2::eShaderRead) {
                fast_ok = false;
                break;
            }
            texture_cache.NoteMtImageAccess(image);
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal);
        }
        if (fast_ok) {
            set.imm_epoch16 = cur_imm_epoch16;
            record_set_stats();
            return true;
        }
        set.imm_epoch16 = 0;
        image_infos.resize(first_image_idx);
    }

    const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
    // Every image still has the backing its view belongs to and needs no refresh.
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        auto& image = texture_cache.GetImageUntouched(entry.id);
        // A key guide icon the GPU copied in, recognised by its bytes (then not from the set).
        if (image.MaybePromptIcon()) {
            image.prompt_icon =
                u8(BbPrompts::IconOf(reinterpret_cast<const void*>(image.info.guest_address), 1024));
            image.prompt_icon_checked = true;
        }
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (prompts_on && (image.prompt_icon || image.prompt_atlas)) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels)
                         : image.scene_proxy && proxies_on) ||
            (upscaler_on && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            set.generation = ~0ull;
            return false;
        }
    }
    record_set_stats();
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        auto& image = texture_cache.GetImageUntouched(entry.id);
        if (entry.immutable_ro && !image.backing->HasPendingClear() &&
            image.backing->subresource_states.empty() &&
            image.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
            image.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead) {
            texture_cache.NoteMtImageAccess(image);
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal);
            continue;
        }
        texture_cache.MarkFound(entry.id);
        image.binding.is_bound = 1u;
        bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (entry.proxy) {
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        constexpr auto ShaderStages =
            vk::PipelineStageFlagBits2::eAllGraphics | vk::PipelineStageFlagBits2::eComputeShader;
        const auto read_access =
            image.info.props.is_depth
                ? (vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                   vk::AccessFlagBits2::eShaderRead)
                : vk::AccessFlagBits2::eShaderRead;
        barrier |= runtime.Transit(&image, new_layout, ShaderStages,
                                   read_access, entry.range);
        image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    return true;
}

vk::ImageView Rasterizer::ResolveSrvViewMt(const Gcn::Image& raw_sharp,
                                           const Shader::ImageResource& res,
                                           u64* out_hits, u64* out_misses) {
    if (res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
        return {};
    }
    const u32 raw_dw7 = reinterpret_cast<const u32*>(&raw_sharp)[7];
    const u8 tq_bits = static_cast<u8>(
        std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3) << 4);
    const u8 rflags = (u8(res.is_depth) << 1) | (u8(res.is_array) << 2) | tq_bits;
    const u16 cur_imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
    u16 srv_uid = 0;
    u64 raw_qw0 = 0;
    std::memcpy(&raw_qw0, &raw_sharp, sizeof(u64));

    if ((raw_dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic) {
        srv_uid = static_cast<u16>(raw_dw7 & 0xFFFFu);
        if (srv_uid != 0u && mt_srv_publish) [[likely]] {
            const auto& mp = mt_srv_publish[srv_uid];
            const u32 s1 = mp.seq.load(std::memory_order_acquire);
            if ((s1 & 1u) == 0u && s1 != 0u) [[likely]] {
                const u32 dw7_tag = mp.dw7_tag;
                const u64 qw0 = mp.qw0;
                const VkImageView view = mp.view;
                const u16 imm_ep = mp.imm_epoch16;
                const u8 rf = mp.res_flags;
                const VideoCore::ImageId pub_id = mp.image_id;
                std::atomic_thread_fence(std::memory_order_acquire);
                const u32 s2 = mp.seq.load(std::memory_order_relaxed);
                if (s1 == s2 && dw7_tag == raw_dw7 && qw0 == raw_qw0 && rf == rflags &&
                    imm_ep == cur_imm_epoch16 && view != VK_NULL_HANDLE) [[likely]] {
                    texture_cache.NoteMtImageAccess(pub_id);
                    if (out_hits) {
                        ++(*out_hits);
                    }
                    return vk::ImageView{view};
                }
            }
        }
    }

    // Cold seqlock miss or immutable epoch bump: resolve safely under `TextureCache::mutex`
    // and publish into `mt_srv_publish` if tagged.
    Gcn::Image clean_sharp = raw_sharp;
    u8 dummy_gen8 = 0;
    (void)VideoCore::DirectTextures::UnpackAndCleanSrv(clean_sharp, dummy_gen8);
    VideoCore::ImageId resolved_id{};
    const vk::ImageView resolved =
        texture_cache.TryResolveDirectImmutableViewMt(clean_sharp, res, &resolved_id);
    if (!resolved) {
        if (out_misses) {
            ++(*out_misses);
        }
        return {};
    }
    if (out_hits) {
        ++(*out_hits);
    }
    if (srv_uid != 0u && mt_srv_publish) {
        auto& mp = mt_srv_publish[srv_uid];
        u32 exp = mp.seq.load(std::memory_order_relaxed) & ~1u;
        if (mp.seq.compare_exchange_strong(exp, exp + 1u, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            mp.dw7_tag = raw_dw7;
            mp.qw0 = raw_qw0;
            mp.view = static_cast<VkImageView>(resolved);
            mp.imm_epoch16 = VideoCore::DirectTextures::ImmutableRoEpoch16();
            mp.res_flags = rflags;
            mp.image_id = resolved_id;
            std::atomic_thread_fence(std::memory_order_release);
            mp.seq.store(exp + 2u, std::memory_order_release);
        }
    }
    return resolved;
}

Rasterizer::MtResolvedSrv Rasterizer::ResolveSceneSrvViewMt(
    const Gcn::Image& raw_sharp, const Shader::ImageResource& res,
    const MtPassTargetSummary& pass_targets, u64* out_hits, u64* out_misses) {
    MtResolvedSrv out{};
    if (const vk::ImageView fast = ResolveSrvViewMt(raw_sharp, res, out_hits, nullptr)) [[likely]] {
        out.view = fast;
        out.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        return out;
    }
    if (res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
        if (out_misses) {
            ++(*out_misses);
        }
        out.bail_substep = 1u;
        return out;
    }

    const u32 raw_dw7 = reinterpret_cast<const u32*>(&raw_sharp)[7];
    const bool has_srv_uid =
        ((raw_dw7 >> 24) == VideoCore::DirectTextures::kSrvTagMagic) &&
        ((raw_dw7 & 0xFFFFu) != 0u) &&
        ((raw_dw7 & 0xFFFFu) < VideoCore::DirectTextures::kMaxNativeSrvs);
    Gcn::Image clean_sharp = raw_sharp;
    u8 dummy_gen8 = 0;
    (void)VideoCore::DirectTextures::UnpackAndCleanSrv(clean_sharp, dummy_gen8);

    VideoCore::ImageId id{};
    u64 uid = 0;
    vk::ImageView view{};
    vk::ImageLayout layout = vk::ImageLayout::eUndefined;
    VideoCore::SubresourceRange range{};
    bool needs_transit = false;
    VideoCore::TextureCache::MtRejectDiag rdiag{};
    if (!texture_cache.TryResolveSceneSrvViewMt(clean_sharp, res, pass_targets.reduced_scene_active,
                                                scene_targets.get(), id, uid, view, layout, range,
                                                needs_transit, &rdiag) ||
        !view || !id) {
        if (out_misses) {
            ++(*out_misses);
        }
        out.bail_substep = rdiag.substep != 0u ? rdiag.substep : 10u;
        out.diag_flags = rdiag.flags;
        out.diag_w = rdiag.width;
        out.diag_h = rdiag.height;
        out.diag_guest_size = rdiag.guest_size;
        return out;
    }
    out.diag_flags = rdiag.flags;
    out.diag_w = rdiag.width;
    out.diag_h = rdiag.height;
    out.diag_guest_size = rdiag.guest_size;
    if (upscaler && upscaler->RedirectsSampledMt(id)) {
        if (out_misses) {
            ++(*out_misses);
        }
        out.bail_substep = 11u;
        return out;
    }
    for (const auto cb_id : pass_targets.cb_ids) {
        if (cb_id == id) {
            if (out_misses) {
                ++(*out_misses);
            }
            out.bail_substep = 12u;
            return out;
        }
    }
    if (pass_targets.db_id == id && pass_targets.depth_write_or_stencil_write) {
        if (out_misses) {
            ++(*out_misses);
        }
        out.bail_substep = 13u;
        return out;
    }

    if (has_srv_uid) {
        if (out_hits) {
            ++(*out_hits);
        }
    } else if (out_misses) {
        ++(*out_misses);
    }
    out.view = view;
    out.layout = layout;
    out.id = id;
    out.uid = uid;
    out.range = range;
    out.needs_stage_b_transit = needs_transit;
    return out;
}

vk::Sampler Rasterizer::ResolveSamplerMt(const Gcn::Sampler& raw_ssharp, bool is_depth,
                                         float lod_bias, Gcn::BorderColorBuffer bc_base,
                                         u64* out_hits, bool no_lod_bias, bool cube_clamp_edge) {
    const u32 color_bias_bits = std::bit_cast<u32>(lod_bias);
    const bool aniso_off = BbToggle::Disabled(BbToggle::ForcedAniso);
    const u8 forced_aniso =
        aniso_off ? u8(0)
                  : u8(std::clamp(BbSettings::Get().anisotropic.load(std::memory_order_relaxed),
                                  0, 16));
    const u32 cur_evict_gen = static_cast<u32>(texture_cache.SamplerEvictGeneration());
    const bool skip_bias = is_depth || no_lod_bias || cube_clamp_edge;
    const u32 slot_idx = SamplerLodBiasPolicy::SelectMtSlot(is_depth, no_lod_bias, cube_clamp_edge);

    std::array<u32, 4> raw_words{};
    std::memcpy(raw_words.data(), &raw_ssharp, sizeof(raw_words));
    const u32 dw3 = raw_words[3];
    u16 smp_uid = 0;

    if (((dw3 >> 24) & 0x3Fu) == VideoCore::DirectTextures::kSamplerTagMagic) {
        const u32 cand_uid = (dw3 >> 12) & 0xFFFu;
        if (cand_uid != 0u && cand_uid < VideoCore::DirectTextures::kMaxNativeSamplers) [[likely]] {
            smp_uid = static_cast<u16>(cand_uid);
            if (mt_sampler_publish) [[likely]] {
                const auto& mp = mt_sampler_publish[smp_uid];
                const u32 s1 = mp.seq.load(std::memory_order_acquire);
                if ((s1 & 1u) == 0u && s1 != 0u) [[likely]] {
                    const auto tw = mp.tagged_words;
                    const u32 bb = mp.bias_bits;
                    const u64 bca = mp.bc_base_addr;
                    const u32 eg = mp.evict_gen;
                    const VkSampler h = mp.handles[slot_idx];
                    const u8 fa = mp.forced_aniso;
                    const u8 fa_off = mp.forced_aniso_off;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    const u32 s2 = mp.seq.load(std::memory_order_relaxed);
                    if (s1 == s2 && h != VK_NULL_HANDLE && eg == cur_evict_gen &&
                        tw == raw_words && fa == forced_aniso && fa_off == u8(aniso_off) &&
                        (skip_bias || bb == color_bias_bits) && bca == bc_base.base_addr)
                        [[likely]] {
                        if (out_hits) {
                            ++(*out_hits);
                        }
                        return vk::Sampler{h};
                    }
                }
            }
        }
    }

    // Cold seqlock miss: clean S#, apply graphics forced anisotropy without reading mutable
    // `pipeline_is_compute`, resolve safely via `TextureCache::GetSamplerMt` (+0 B PT_TLS),
    // and publish into `mt_sampler_publish` if tagged.
    Gcn::Sampler clean_sharp = raw_ssharp;
    (void)VideoCore::DirectTextures::UnpackAndCleanSampler(clean_sharp);
    if (forced_aniso > 1u && !is_depth && !aniso_off &&
        clean_sharp.mip_filter != Gcn::MipFilter::None &&
        (clean_sharp.xy_min_filter == Gcn::Filter::Bilinear ||
         clean_sharp.xy_min_filter == Gcn::Filter::AnisoLinear)) {
        const auto ratio = forced_aniso >= 16 ? Gcn::AnisoRatio::Sixteen
                         : forced_aniso >= 8  ? Gcn::AnisoRatio::Eight
                         : forced_aniso >= 4  ? Gcn::AnisoRatio::Four
                                              : Gcn::AnisoRatio::Two;
        if (!(Gcn::IsAnisoFilter(clean_sharp.xy_min_filter) &&
              clean_sharp.MaxAniso() >= int(forced_aniso))) {
            clean_sharp.xy_min_filter = Gcn::Filter::AnisoLinear;
            if (clean_sharp.xy_mag_filter == Gcn::Filter::Bilinear) {
                clean_sharp.xy_mag_filter = Gcn::Filter::AnisoLinear;
            }
            clean_sharp.max_aniso = ratio;
        }
    }

    SamplerLodBiasPolicy::ApplyCubeClampToEdge(
        clean_sharp, SamplerLodBiasPolicy::MtSlotUsesCubeClamp(slot_idx));

    const vk::Sampler resolved = texture_cache.GetSamplerMt(
        clean_sharp, bc_base, is_depth,
        SamplerLodBiasPolicy::EffectiveLodBias(lod_bias, is_depth, no_lod_bias, cube_clamp_edge));
    if (smp_uid != 0u && resolved) {
        if (out_hits) {
            ++(*out_hits);
        }
        if (mt_sampler_publish) {
            auto& mp = mt_sampler_publish[smp_uid];
            u32 exp = mp.seq.load(std::memory_order_relaxed) & ~1u;
            if (mp.seq.compare_exchange_strong(exp, exp + 1u, std::memory_order_acquire,
                                               std::memory_order_relaxed)) {
                const bool same_base =
                    (exp != 0u && mp.tagged_words == raw_words && mp.evict_gen == cur_evict_gen &&
                     mp.forced_aniso == forced_aniso && mp.forced_aniso_off == u8(aniso_off) &&
                     mp.bc_base_addr == bc_base.base_addr);
                if (!same_base) {
                    mp.handles.fill(VK_NULL_HANDLE);
                    mp.tagged_words = raw_words;
                    mp.bias_bits = color_bias_bits;
                    mp.bc_base_addr = bc_base.base_addr;
                    mp.evict_gen = cur_evict_gen;
                    mp.forced_aniso = forced_aniso;
                    mp.forced_aniso_off = u8(aniso_off);
                } else if (!skip_bias && mp.bias_bits != color_bias_bits) {
                    mp.bias_bits = color_bias_bits;
                    mp.handles[SamplerLodBiasPolicy::kMtSlotGfxColor] = VK_NULL_HANDLE;
                }
                mp.handles[slot_idx] = static_cast<VkSampler>(resolved);
                std::atomic_thread_fence(std::memory_order_release);
                mp.seq.store(exp + 2u, std::memory_order_release);
            }
        }
    }
    return resolved;
}

void Rasterizer::InitNullSampledViews() {
    if (null_sampled_2d_array_view_) {
        return;
    }
    const vk::Device dev = instance.GetDevice();
    const VmaAllocator alloc = instance.GetAllocator();

    null_sampled_color_img_ = VideoCore::HostImage(dev, alloc);
    null_sampled_color_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 6u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    null_sampled_2d_array_view_ =
        Check<"create null sampled 2DArray view">(dev.createImageViewUnique({
            .image = vk::Image(null_sampled_color_img_),
            .viewType = vk::ImageViewType::e2DArray,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 6u},
        }));

    null_sampled_depth_img_ = VideoCore::HostImage(dev, alloc);
    null_sampled_depth_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eD32Sfloat,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 6u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    null_sampled_depth_2d_view_ =
        Check<"create null sampled depth 2D view">(dev.createImageViewUnique({
            .image = vk::Image(null_sampled_depth_img_),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eD32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u},
        }));
    null_sampled_depth_2d_array_view_ =
        Check<"create null sampled depth 2DArray view">(dev.createImageViewUnique({
            .image = vk::Image(null_sampled_depth_img_),
            .viewType = vk::ImageViewType::e2DArray,
            .format = vk::Format::eD32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 6u},
        }));

    const vk::Image c_img = vk::Image(null_sampled_color_img_);
    const vk::Image d_img = vk::Image(null_sampled_depth_img_);
    scheduler.Record([c_img, d_img](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange c_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 6u};
        const vk::ImageSubresourceRange d_rng{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 6u};
        const std::array<vk::ImageMemoryBarrier2, 2> to_dst{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eNone,
             .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eClear,
             .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .oldLayout = vk::ImageLayout::eUndefined,
             .newLayout = vk::ImageLayout::eTransferDstOptimal,
             .image = c_img,
             .subresourceRange = c_rng},
            {.srcStageMask = vk::PipelineStageFlagBits2::eNone,
             .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eClear,
             .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .oldLayout = vk::ImageLayout::eUndefined,
             .newLayout = vk::ImageLayout::eTransferDstOptimal,
             .image = d_img,
             .subresourceRange = d_rng},
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = to_dst.data()});
        cmdbuf.clearColorImage(c_img, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                               c_rng);
        cmdbuf.clearDepthStencilImage(d_img, vk::ImageLayout::eTransferDstOptimal,
                                      vk::ClearDepthStencilValue{0.0f, 0u}, d_rng);
        const std::array<vk::ImageMemoryBarrier2, 2> to_ro{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eClear,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eAllGraphics |
                             vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eTransferDstOptimal,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = c_img,
             .subresourceRange = c_rng},
            {.srcStageMask = vk::PipelineStageFlagBits2::eClear,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eAllGraphics |
                             vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eTransferDstOptimal,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = d_img,
             .subresourceRange = d_rng},
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = to_ro.data()});
    });
}

} // namespace Vulkan
