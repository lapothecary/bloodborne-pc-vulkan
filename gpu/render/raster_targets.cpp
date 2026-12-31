// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Rasterizer, render targets: special passes (fast clear elimination, resolve, depth
// copies), target lookup, the render pass (BeginRendering) and the UI placement.

#include "bbport_portrait_remaster.h"
#include "render/direct_targets.h"
#include "render/raster_internal.h"
#include "render/vk_obj_vel_cull.h"
#include "render/vk_portrait_studio.h"
#include "shim/bbport_settings.h"
#include "textures/direct_textures.h"

namespace Vulkan {

namespace {

/// What a draw is: a draw, nothing, or a pass the color/depth control registers ask for.
enum class DrawPass {
    Draw,
    Skip,               ///< FMask decompression (nothing to do), or no primitive type
    EliminateFastClear, ///< CB_COLOR_CONTROL.MODE: writes the fast clear color
    Resolve,            ///< MRT0 resolved into MRT1
    DepthStencilCopy,   ///< no color, forced dirty/valid depth or stencil to another surface
};

struct DrawPassInfo {
    DrawPass pass;
    bool depth_copy = false;
    bool stencil_copy = false;
};

DrawPassInfo DrawPassOf(const Gcn::Regs& regs) {
    using Mode = Gcn::ColorControl::OperationMode;
    switch (regs.color_control.mode) {
    case Mode::EliminateFastClear:
        return {DrawPass::EliminateFastClear};
    case Mode::FmaskDecompress:
        return {DrawPass::Skip};
    case Mode::Resolve:
        return {DrawPass::Resolve};
    default:
        break;
    }
    if (regs.primitive_type == Gcn::PrimitiveType::None) {
        return {DrawPass::Skip};
    }
    // Games copy one depth/stencil surface to another with color off and the forced dirty and
    // valid bits, without a pixel shader: the copy is done here.
    const auto& db = regs.depth_buffer;
    const auto& force = regs.depth_render_override;
    const bool depth_copy = force.force_z_dirty && force.force_z_valid && db.DepthValid() &&
                            db.DepthWriteValid() && db.DepthAddress() != db.DepthWriteAddress();
    const bool stencil_copy = force.force_stencil_dirty && force.force_stencil_valid &&
                              db.StencilValid() && db.StencilWriteValid() &&
                              db.StencilAddress() != db.StencilWriteAddress();
    if (regs.color_control.mode == Mode::Disable && (depth_copy || stencil_copy)) {
        return {DrawPass::DepthStencilCopy, depth_copy, stencil_copy};
    }
    return {DrawPass::Draw};
}

} // namespace

bool Rasterizer::FilterDrawPasses() const {
    return DrawPassOf(Regs()).pass == DrawPass::Draw;
}

bool Rasterizer::FilterDraw() {
    const auto info = DrawPassOf(Regs());
    switch (info.pass) {
    case DrawPass::Draw:
        return true;
    case DrawPass::Skip:
        break;
    case DrawPass::EliminateFastClear:
        EliminateFastClear();
        break;
    case DrawPass::Resolve:
        Resolve();
        break;
    case DrawPass::DepthStencilCopy:
        DepthStencilCopy(info.depth_copy, info.stencil_copy);
        break;
    }
    return false;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && last.generation == generation && last.key_size == key_size &&
        std::memcmp(last.key.data(), key.data(), key_size) == 0) {
        if (last.memo_slot < target_memo.size()) {
            const auto& slot = target_memo[last.memo_slot];
            if (slot.generation == generation && slot.key_size == key_size &&
                std::memcmp(slot.key.data(), key.data(), key_size) == 0) {
                desc = slot.desc;
            }
        }
        last.changed = false;
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    last.changed = true;
    const auto remember = [&](VideoCore::ImageId image_id, u32 slot_idx) {
        last.key = key;
        last.key_size = key_size;
        last.memo_slot = slot_idx;
        last.generation = generation;
        last.image_id = image_id;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    const u32 slot_idx = static_cast<u32>(hash % target_memo.size());
    auto& memo = target_memo[slot_idx];
    if (memo.generation == generation && memo.key_size == key_size &&
        std::memcmp(memo.key.data(), key.data(), key_size) == 0 && memo_enabled) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id, slot_idx);
        return memo.image_id;
    }
    make_desc();
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.desc = desc;
        memo.color_view_memo = {};
        memo.depth_view_memo = {};
        remember(image_id, slot_idx);
    } else {
        last.memo_slot = ~0u;
        last.generation = ~0ULL;
    }
    return image_id;
}

VideoCore::ImageId Rasterizer::ResolveDirectColorTarget(
    u16 uid, const Gcn::ColorBuffer& col_buf, Gcn::CbDbExtent hint,
    VideoCore::TextureCache::ImageDesc& out_desc) {
    if (uid == 0u || uid >= DirectTargets::kMaxTargets) {
        return {};
    }
    DirectTargets::TargetSnapshot snap{};
    if (!DirectTargets::ReadTargetSlot(uid, snap) || snap.is_depth) {
        return {};
    }
    const auto* raw = reinterpret_cast<const u32*>(&col_buf);
    constexpr u32 kColorInfoIdentityMask = 0x80001FFFu;
    if (raw[0] != snap.raw_regs[0] || raw[1] != snap.raw_regs[1] ||
        raw[2] != snap.raw_regs[2] || raw[3] != snap.raw_regs[3] ||
        ((raw[4] ^ snap.raw_regs[4]) & kColorInfoIdentityMask) != 0u ||
        raw[5] != snap.raw_regs[5] || hint.raw != snap.raw_regs[6] ||
        raw[7] != snap.raw_regs[7] || raw[9] != snap.raw_regs[9]) {
        return {};
    }

    auto& cached = direct_target_cache[uid];
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && cached.slot_epoch == snap.epoch &&
        cached.registry_generation == generation && cached.image_id) {
        out_desc = cached.desc;
        texture_cache.MarkFound(cached.image_id);
        return cached.image_id;
    }

    if (snap.has_parent_tsharp && (cached.slot_epoch != snap.epoch || !cached.parent_ensured)) {
        Gcn::Image parent_img{};
        std::memcpy(&parent_img, snap.parent_tsharp.data(), sizeof(parent_img));
        if (parent_img.Valid()) {
            Shader::ImageResource parent_res{};
            const auto img_type = parent_img.GetType();
            parent_res.is_array = (img_type == Gcn::ImageType::Color1DArray ||
                                   img_type == Gcn::ImageType::Color2DArray ||
                                   img_type == Gcn::ImageType::Color2DMsaaArray);
            VideoCore::TextureCache::ImageDesc parent_desc(parent_img, parent_res);
            if (parent_desc.info.guest_address != 0 &&
                parent_desc.info.pixel_format != vk::Format::eUndefined) {
                (void)texture_cache.FindImage(parent_desc);
            }
        }
        cached.parent_ensured = true;
    }

    std::construct_at(&cached.desc, col_buf, hint);
    const u64 gen_before = texture_cache.RegistryGeneration();
    const VideoCore::ImageId id = texture_cache.FindImage(cached.desc);
    cached.image_id = id;
    cached.slot_epoch = snap.epoch;
    cached.color_view_memo = {};
    cached.registry_generation =
        (gen_before == texture_cache.RegistryGeneration()) ? gen_before : ~0ULL;
    out_desc = cached.desc;
    return id;
}

VideoCore::ImageId Rasterizer::ResolveDirectDepthTarget(
    u16 uid, const Gcn::DepthBuffer& depth_buf, Gcn::DepthView depth_view,
    Gcn::DepthControl depth_ctrl, VAddr htile_address, Gcn::CbDbExtent hint,
    VideoCore::TextureCache::ImageDesc& out_desc) {
    if (uid == 0u || uid >= DirectTargets::kMaxTargets) {
        return {};
    }
    DirectTargets::TargetSnapshot snap{};
    if (!DirectTargets::ReadTargetSlot(uid, snap) || !snap.is_depth) {
        return {};
    }
    const auto* raw = reinterpret_cast<const u32*>(&depth_buf);
    const u32 view_raw = std::bit_cast<u32>(depth_view);
    if (raw[0] != snap.raw_regs[0] || raw[1] != snap.raw_regs[1] ||
        raw[2] != snap.raw_regs[2] || raw[3] != snap.raw_regs[3] ||
        raw[6] != snap.raw_regs[6] || raw[7] != snap.raw_regs[7] ||
        view_raw != snap.raw_regs[8] || hint.raw != snap.raw_regs[12] ||
        (VAddr(snap.raw_regs[9]) << 8) != htile_address) {
        return {};
    }

    auto& cached = direct_target_cache[uid];
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && cached.slot_epoch == snap.epoch &&
        cached.registry_generation == generation && cached.image_id) {
        out_desc = cached.desc;
        out_desc.view_info.is_storage =
            bool(depth_ctrl.depth_write_enable && !depth_view.z_read_only);
        texture_cache.MarkFound(cached.image_id);
        return cached.image_id;
    }

    std::construct_at(&cached.desc, depth_buf, depth_view, depth_ctrl, htile_address, hint);
    const u64 gen_before = texture_cache.RegistryGeneration();
    const VideoCore::ImageId id = texture_cache.FindImage(cached.desc);
    cached.image_id = id;
    cached.slot_epoch = snap.epoch;
    cached.depth_view_memo = {};
    cached.registry_generation =
        (gen_before == texture_cache.RegistryGeneration()) ? gen_before : ~0ULL;
    out_desc = cached.desc;
    return id;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline, bool is_indirect) {
    BB_SECTION(PrepareRenderState);
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Disable;
    const s32 num_cb = std::bit_width(key.mrt_mask);
    const bool want_depth =
        (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    const VAddr htile_address = want_depth ? regs.depth_htile_data_base.GetAddress() : 0;
    const u64 cur_gen = texture_cache.RegistryGeneration();

    u8 active_cb_mask = 0;
    if (!skip_cb_binding) {
        for (s32 cb = 0; cb < num_cb; ++cb) {
            if ((key.mrt_mask & (1u << cb)) != 0 && regs.color_buffers[cb] &&
                regs.color_target_mask.GetMask(cb) != 0) {
                active_cb_mask |= static_cast<u8>(1u << cb);
            }
        }
    }

    // V3.1 Per-Pass Fast Path (~95% of draws): inline L1 register signature match with zero
    // 256-byte stack zeroing or FNV-1a hashing across consecutive draws in the same render pass.
    bool fast_hit = !BbToggle::Disabled(BbToggle::TextureBindingMemo) &&
                    prepared_pass.valid &&
                    prepared_pass.generation == cur_gen &&
                    prepared_pass.mrt_mask == key.mrt_mask &&
                    prepared_pass.skip_cb == skip_cb_binding &&
                    prepared_pass.active_cb_mask == active_cb_mask &&
                    prepared_pass.has_depth == want_depth;
    if (fast_hit) {
        constexpr u32 kColorInfoIdentityMask = 0x80001FFFu;
        u8 m = active_cb_mask;
        while (m != 0 && fast_hit) {
            const u32 cb = static_cast<u32>(std::countr_zero(m));
            m &= static_cast<u8>(m - 1u);
            const auto& cur = regs.color_buffers[cb];
            const auto& prev = prepared_pass.cb_buf[cb];
            const auto id = cb_descs[cb].first;
            fast_hit = bool(id) &&
                       !texture_cache.GetImage(id).binding.needs_rebind &&
                       CbExtent(cb).raw == prepared_pass.cb_extent[cb].raw &&
                       cur.base_address == prev.base_address &&
                       std::memcmp(&cur, &prev, 4 * sizeof(u32)) == 0 &&
                       ((cur.info.raw ^ prev.info.raw) & kColorInfoIdentityMask) == 0u &&
                       cur.attrib.raw == prev.attrib.raw &&
                       cur.cmask_base_address == prev.cmask_base_address &&
                       cur.fmask_base_address == prev.fmask_base_address;
        }
        if (fast_hit && want_depth) {
            const auto id = db_desc.first;
            fast_hit = bool(id) &&
                       !texture_cache.GetImage(id).binding.needs_rebind &&
                       DbExtent().raw == prepared_pass.db_extent.raw &&
                       htile_address == prepared_pass.htile_addr &&
                       std::bit_cast<u32>(regs.depth_view) == prepared_pass.depth_view_raw &&
                       std::memcmp(&regs.depth_buffer, &prepared_pass.depth_buf,
                                   sizeof(Gcn::DepthBuffer)) == 0;
        }
    }

    if (fast_hit) {
        for (s32 cb = 0; cb < num_cb; ++cb) {
            if (const auto id = cb_descs[cb].first) {
                bound_images.emplace_back(id);
                texture_cache.MarkFound(id);
                auto& img = texture_cache.GetImage(id);
                if (VideoCore::True(img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                    texture_cache.DemoteDirectImmutable(id);
                }
                img.binding.is_target = 1u;
            }
        }
        if (want_depth) {
            db_desc.second.view_info.is_storage =
                bool(regs.depth_control.depth_write_enable && !regs.depth_view.z_read_only);
            const auto id = db_desc.first;
            bound_images.emplace_back(id);
            texture_cache.MarkFound(id);
            auto& img = texture_cache.GetImage(id);
            if (VideoCore::True(img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(id);
            }
            img.binding.is_target = 1u;
        }
    } else {
        for (s32 cb = 0; cb < num_cb; ++cb) {
            auto& [image_id, desc] = cb_descs[cb];
            if ((active_cb_mask & (1u << cb)) == 0) {
                image_id = {};
                active_cb_uid[cb] = 0;
                last_targets[cb].generation = ~0ULL;
                last_targets[cb].memo_slot = ~0u;
                continue;
            }
            const auto& col_buf = regs.color_buffers[cb];
            const auto& hint = CbExtent(cb);
            const u16 uid = CbUid(cb);
            VideoCore::ImageId resolved = ResolveDirectColorTarget(uid, col_buf, hint, desc);
            if (resolved) {
                active_cb_uid[cb] = uid;
                // Direct target overwrote `desc`; invalidate `last_targets[cb]` so a later
                // fallback draw cannot hit L1 `last_targets[cb]` with this direct target's `desc`.
                last_targets[cb].generation = ~0ULL;
                last_targets[cb].memo_slot = ~0u;
            } else {
                active_cb_uid[cb] = 0;
                const u32 tag = 1;
                resolved = FindTargetMemoized(
                    desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
                    col_buf, hint);
                if (last_targets[cb].changed) {
                    fallback_cb_view_memo[cb] = {};
                }
            }
            image_id = bound_images.emplace_back(resolved);
            texture_cache.MarkFound(image_id);
            auto& image = texture_cache.GetImage(image_id);
            if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(image_id);
            }
            image.binding.is_target = 1u;
            prepared_pass.cb_buf[cb] = col_buf;
            prepared_pass.cb_extent[cb] = hint;
        }

        if (want_depth) {
            const auto& hint = DbExtent();
            auto& [image_id, desc] = db_desc;
            const u16 uid = DbUid();
            VideoCore::ImageId resolved = ResolveDirectDepthTarget(
                uid, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address, hint,
                desc);
            if (resolved) {
                active_db_uid = uid;
                last_targets[Gcn::NUM_COLOR_BUFFERS].generation = ~0ULL;
                last_targets[Gcn::NUM_COLOR_BUFFERS].memo_slot = ~0u;
            } else {
                active_db_uid = 0;
                const u32 tag = 2;
                resolved = FindTargetMemoized(
                    desc, last_targets[Gcn::NUM_COLOR_BUFFERS],
                    [&] {
                        std::construct_at(&desc, regs.depth_buffer, regs.depth_view,
                                          regs.depth_control, htile_address, hint);
                    },
                    tag, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address,
                    hint);
                if (last_targets[Gcn::NUM_COLOR_BUFFERS].changed) {
                    fallback_db_view_memo = {};
                }
            }
            image_id = bound_images.emplace_back(resolved);
            texture_cache.MarkFound(image_id);
            auto& image = texture_cache.GetImage(image_id);
            if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(image_id);
            }
            image.binding.is_target = 1u;
            prepared_pass.depth_buf = regs.depth_buffer;
            prepared_pass.depth_view_raw = std::bit_cast<u32>(regs.depth_view);
            prepared_pass.htile_addr = htile_address;
            prepared_pass.db_extent = hint;
        } else {
            db_desc.first = {};
            active_db_uid = 0;
        }

        prepared_pass.mrt_mask = key.mrt_mask;
        prepared_pass.skip_cb = skip_cb_binding;
        prepared_pass.active_cb_mask = active_cb_mask;
        prepared_pass.has_depth = want_depth;
        prepared_pass.generation = texture_cache.RegistryGeneration();
        prepared_pass.valid = (cur_gen == prepared_pass.generation);
    }
    target_unregistered_mid_pass = false;
    // bbport: the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera). Exclude all
    // offscreen SYSTEX_Menu_* character portrait / preview G-buffers (square Profile/ChrMakeGrid/
    // ChrMakePreview up to 1344x1344, portrait StatusBody/RankingBody up to 1120x1536, banner
    // StatusFace up to 1120x512) so they never hijack `camera_motion` depth or receive DLAA jitter.
    const bool is_gbuf_depth = [&]() noexcept {
        if (std::popcount(key.mrt_mask) < 5 || !bool(db_desc.first)) {
            return false;
        }
        const auto& db_img = texture_cache.GetImageUntouched(db_desc.first);
        return BbPortraitRemaster::IsMainSceneGBufferDim(db_img.info.size.width,
                                                         db_img.info.size.height);
    }();
    if (is_gbuf_depth) {
        mt_scene_depth_addr.store(regs.depth_buffer.DepthAddress(), std::memory_order_relaxed);
        last_scene_depth_id = db_desc.first;
        last_scene_depth_uid = texture_cache.GetImageUntouched(db_desc.first).image_uid;
    }
    const bool want_fire_haze_cam =
        BbSettings::NativePostFxActive() &&
        BbSettings::Get().fire_heat_haze.load(std::memory_order_relaxed);
    const bool want_vol_fog_cam =
        volumetric_fog && BbSettings::EffectiveVolumetricFogMode() > 0;
    const bool want_rt_cam =
        rt_accel && rt_accel->IsActiveThisFrame();
    camera_motion->SetSsrCameraTracking((native_ssr && BbSettings::EffectiveSsrMode() > 0) ||
                                        want_fire_haze_cam || want_vol_fog_cam || want_rt_cam);
    gbuffer_draw = camera_motion->WantsPassCamera() && is_gbuf_depth;
    offscreen_gbuf_draw = false;
    if (gbuffer_draw) {
        const auto& vp = regs.viewports[0];
        camera_motion->OnGBufferPass(db_desc.first, vp.xscale < 0.0f ? -1.0f : 1.0f,
                                     vp.yscale < 0.0f ? -1.0f : 1.0f);
    } else if (!is_gbuf_depth && std::popcount(key.mrt_mask) >= 5 && bool(db_desc.first) &&
               portrait_studio) {
        const auto& db_img = texture_cache.GetImageUntouched(db_desc.first);
        const u32 dw = db_img.info.size.width;
        const u32 dh = db_img.info.size.height;
        if (portrait_studio->NeedsOffscreenJitter(dw, dh)) {
            if ((dw == 512u && dh == 512u) || (dw == 128u && dh == 128u)) {
                portrait_studio->OnProfileGBufferDepth(db_desc.first, dw, dh);
            } else {
                const auto& vp = regs.viewports[0];
                portrait_studio->OnChrMakeGBufferDepth(
                    db_desc.first, dw, dh, vp.xscale < 0.0f ? -1.0f : 1.0f,
                    vp.yscale < 0.0f ? -1.0f : 1.0f);
                offscreen_gbuf_draw = true;
            }
        }
    }
    if (portrait_studio && cb_descs[0].first && BbPortraitRemaster::HasActiveProfileBake() &&
        BbPortraitRemaster::HasRegisteredTargets()) {
        const VAddr cb0_addr = cb_descs[0].second.info.guest_address;
        BbPortraitRemaster::RegisteredOffscreenTarget prof_target{};
        if (BbPortraitRemaster::LookupTargetByGpuAddr(cb0_addr, prof_target) &&
            prof_target.kind == BbPortraitRemaster::TargetKind::Profile) {
            portrait_studio->NoteProfileColorRender(cb_descs[0].first, prof_target);
        }
    }
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    // bbport: scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen post quads): transparents and
            // effects start. Include indirect GPU particles (`is_indirect` / `num_indices == 0`)
            // and single-quad VFX/distortion shaders (`GXFfx*` / `VS_VFX_*` / `GXFfxdistortion`).
            const auto* vs_stage = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            const u64 vs_hash = vs_stage ? vs_stage->pgm_hash : 0ull;
            const bool is_vfx_vs = IsSceneVfxOrDistortionVs(vs_hash);
            if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
                !regs.depth_control.depth_write_enable &&
                (is_indirect || regs.num_indices == 0 || regs.num_indices > 6 ||
                 regs.num_instances.NumInstances() > 1 || is_vfx_vs)) {
                if (upscaler->OnBlendedSceneDraw()) {
                    begin_memo.valid = false;
                    last_begin_memo_hit = false;
                }
            } else if (!BbSettings::NativePostFxActive() && !is_indirect && !is_vfx_vs &&
                       regs.num_indices > 0 && regs.num_indices <= 6 &&
                       regs.num_instances.NumInstances() <= 1) {
                // Legacy Yebis2 full-screen composite pass after transparents (NativePostFX
                // computes the reactive mask directly in RunPrePostHdr after ALL VFX complete).
                if (upscaler->OnSceneComposite()) {
                    begin_memo.valid = false;
                    last_begin_memo_hit = false;
                }
            }
        }
    }
}

void Rasterizer::EliminateFastClear() {
    // The fast clear color is written where the CMASK says the target is still cleared.
    const auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    texture_cache.FindRenderTarget(image_id, desc);
    const VAddr cmask = col_buf.CmaskAddress();
    if (!texture_cache.IsMetaCleared(cmask, col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(cmask, slice, false);
    }
    const VAddr target = col_buf.Address();
    ScopeMarker("EliminateFastClear:MRT={:#x}:M={:#x}", fmt::make_format_args(target, cmask), [&] {
                    runtime.ClearImage(&texture_cache.GetImage(image_id), desc.view_info.range,
                                       GcnToVk::ColorBufferClearValue(col_buf));
                });
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < Gcn::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[Gcn::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[Gcn::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = key.motion_vectors;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    sig.scene_generation = scene_targets ? scene_targets->Generation() : 0;
    sig.ui_generation = upscaler ? upscaler->UiGeneration() : 0;
    std::memcpy(&sig.depth_control, &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    sig.stencil_write = regs.WritesStencil();
    sig.native_viewport = UiComposition::NativeViewport(regs.viewports[0].xscale * 2,
                                                        regs.viewports[0].yscale * 2) ||
                          (regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
                           !regs.viewport_control.yscale_enable);
    return sig;
}

bool Rasterizer::InspectMtPassTargets(
    const Gcn::Regs& regs, const GraphicsPipeline* first_pso,
    std::span<const Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> cb_extents, Gcn::CbDbExtent db_extent,
    MtPassTargetSummary& out) noexcept {
    out = {};
    const auto fail = [&](u8 sub, VAddr addr = 0) noexcept {
        out.bail_substep = sub;
        if (addr != 0) {
            out.diag_addr = addr;
        }
        return false;
    };
    if (!first_pso || host_markers_enabled || guest_markers_enabled || FrameCapture::Active() ||
        Breadcrumbs::Enabled() || DynCheck::Enabled() ||
        (camera_motion && camera_motion->DebugOverlay())) {
        return fail(1);
    }
    if (DrawPassOf(regs).pass != DrawPass::Draw || regs.color_control.degamma_enable ||
        regs.depth_render_control.depth_clear_enable ||
        regs.depth_render_control.stencil_clear_enable) {
        return fail(2);
    }

    const auto& key = first_pso->GetGraphicsKey();
    if (key.num_color_attachments > Gcn::NUM_COLOR_BUFFERS) {
        return fail(3);
    }
    const bool has_motion_mv =
        key.motion_vectors != 0u && object_motion && object_motion->Enabled();
    if (key.motion_vectors != 0u && !has_motion_mv) {
        return fail(3);
    }
    const u32 guest_mrt_mask =
        key.motion_vectors != 0u ? (key.mrt_mask & ~(1u << Shader::MotionVectors::Output))
                                 : key.mrt_mask;
    const u32 num_guest_cb = std::bit_width(guest_mrt_mask);
    const auto* vs_stage = first_pso->GetStages()[u32(Shader::SwStage::Vertex)];
    const auto* ps_stage = first_pso->GetStages()[u32(Shader::SwStage::Fragment)];
    const u64 vs_hash = vs_stage ? vs_stage->pgm_hash : 0ULL;
    const u64 ps_hash = ps_stage ? ps_stage->pgm_hash : 0ULL;

    // Ensure `PrepareRenderState`'s `want_depth` agrees with `GraphicsPipelineKey` (or
    // `VK_EXT_dynamic_rendering_unused_attachments` when a color-only pass leaves a stale
    // `regs.depth_buffer` bound while `depth_enable == 0 && stencil_enable == 0`).
    const bool has_bound_ds = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();
    const bool want_depth =
        (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (want_depth && !has_bound_ds) {
        return fail(4, regs.depth_buffer.DepthAddress());
    }
    if (!want_depth && has_bound_ds) {
        const bool key_ds_empty =
            key.z_format == Gcn::DepthBuffer::ZFormat::Invalid &&
            key.stencil_format == Gcn::DepthBuffer::StencilFormat::Invalid;
        const bool unused_ds_ok =
            instance.IsDynamicRenderingUnusedAttachmentsSupported() &&
            key.depth_samples == key.num_samples;
        if (!key_ds_empty && !unused_ds_ok) {
            return fail(4, regs.depth_buffer.DepthAddress());
        }
    }
    if (want_depth && regs.depth_buffer.DepthAddress() == 0 &&
        regs.depth_buffer.StencilAddress() == 0) {
        return fail(4);
    }

    const bool color_disabled =
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Disable;
    u32 active_guest_cb_mask = 0u;
    if (!color_disabled) {
        for (u32 cb = 0; cb < num_guest_cb; ++cb) {
            if ((guest_mrt_mask & (1u << cb)) != 0u && regs.color_buffers[cb] &&
                regs.color_target_mask.GetMask(cb) != 0u) {
                active_guest_cb_mask |= (1u << cb);
            }
        }
    }

    // Keep Scaleform stencil-only masks (`active_guest_cb_mask == 0 && WritesStencil()`) on
    // Stage A/B so `TemporalUpscaler::RedirectDepth` and `VfxUiBatcher` stay single-threaded.
    if (active_guest_cb_mask == 0u && !has_motion_mv && (!want_depth || regs.WritesStencil())) {
        return fail(5, regs.depth_buffer.DepthAddress());
    }

    for (u32 cb = 0; cb < num_guest_cb; ++cb) {
        if ((guest_mrt_mask & (1u << cb)) == 0u) {
            continue;
        }
        if ((active_guest_cb_mask & (1u << cb)) == 0u) {
            // Unbound/masked shader MRT slot (e.g. CSM/Spot foliage alpha-test shadow depth):
            // `RefreshGraphicsKey` sets `key.color_buffers[cb] = FormatInvalid` (`eUndefined`),
            // matching Stage B's null `pColorAttachments[cb].imageView`.
            const auto& kcb = key.color_buffers[cb];
            if (kcb.data_format != Gcn::DataFormat::FormatInvalid &&
                !instance.IsDynamicRenderingUnusedAttachmentsSupported()) {
                return fail(6, regs.color_buffers[cb].Address());
            }
            continue;
        }
        if (regs.color_buffers[cb].Address() == 0 ||
            FrameCapture::IsDisplayBuffer(regs.color_buffers[cb].Address())) {
            return fail(6, regs.color_buffers[cb].Address());
        }
    }

    if (instance.IsMixedDepthSamplesSupported() && key.num_color_attachments > 0u) {
        for (u32 cb = 0; cb < key.num_color_attachments; ++cb) {
            if ((active_guest_cb_mask & (1u << cb)) != 0u &&
                key.color_samples[cb] != key.depth_samples) {
                return fail(7, regs.color_buffers[cb].Address());
            }
        }
    }

    const auto depth_format =
        instance.GetSupportedFormat(GcnToVk::DepthFormat(key.z_format, key.stencil_format),
                                    vk::FormatFeatureFlagBits2::eDepthStencilAttachment);
    out.num_color_attachments = key.num_color_attachments;
    for (u32 i = 0; i < key.num_color_attachments; ++i) {
        if (i < num_guest_cb && (active_guest_cb_mask & (1u << i)) == 0u) {
            out.color_formats[i] = vk::Format::eUndefined;
            continue;
        }
        const auto& color = key.color_buffers[i];
        out.color_formats[i] = instance.GetSupportedFormat(
            GcnToVk::SurfaceFormat(color.data_format, color.num_format),
            vk::FormatFeatureFlagBits2::eColorAttachment);
    }
    if (has_motion_mv) {
        out.color_formats[Shader::MotionVectors::Output] = vk::Format::eR32G32Uint;
        out.num_color_attachments =
            std::max<u32>(out.num_color_attachments, Shader::MotionVectors::Output + 1u);
        out.has_motion_attachment = true;
    }

    // Keep 2D / UI / Scaleform / SMAA / Tonemap LDR single-target 8-bit passes on Stage A/B so
    // `TemporalUpscaler::RedirectColor` and `VfxUiBatcher` never collide with secondary buffers,
    // while allowing 3D depth-tested passes such as `Object-Velocity` (`1280x720 R8G8B8A8Unorm`).
    bool single_8bit_3d_cand = false;
    u32 single_8bit_cb = 0u;
    if (std::popcount(active_guest_cb_mask) == 1) {
        const u32 only_cb = static_cast<u32>(std::countr_zero(active_guest_cb_mask));
        const vk::Format fmt = out.color_formats[only_cb];
        if (fmt == vk::Format::eR8G8B8A8Unorm || fmt == vk::Format::eR8G8B8A8Srgb ||
            fmt == vk::Format::eB8G8R8A8Unorm || fmt == vk::Format::eB8G8R8A8Srgb) {
            // Note: FLVER materials in `Pass 0x2e` (`Object-Velocity`, `1280x720 R8G8B8A8Unorm`)
            // may leave stencil write enabled on the disposable `1280x720 D32SfloatS8Uint`
            // scratch depth (`[r15+0xd20]`), which `VkMtDirectRecorder` already tracks via
            // `writes_stencil` and `stencilAttachmentFormat`.
            const bool is_3d_depth_pass =
                want_depth && regs.depth_control.depth_enable &&
                (!regs.WritesStencil() || ObjectVelocityCuller::IsObjectVelocityPs(ps_hash)) &&
                !regs.IsClipDisabled() && vs_hash != 0x000000000b0acf50ULL &&
                vs_hash != 0x0000000034e8a281ULL;
            if (!is_3d_depth_pass) {
                return fail(8, regs.color_buffers[only_cb].Address());
            }
            single_8bit_3d_cand = true;
            single_8bit_cb = only_cb;
        }
    }

    const bool reduced_cfg = scene_targets && scene_targets->ReducedMt();
    out.reduced_scene_active = reduced_cfg;
    bool pass_reduced = reduced_cfg && key.num_samples == 1;
    std::optional<SceneResolution::Size> pass_proxy_size;
    const auto check_same_proxy = [&](const VideoCore::ImageInfo& info, u32 level) noexcept {
        const auto p = scene_targets->ProxySizeInfoMt(info, level);
        if (!pass_proxy_size) {
            pass_proxy_size = p;
        }
        return *pass_proxy_size == p;
    };

    VideoCore::ImageInfo cb0_info{};
    for (u32 cb = 0; cb < num_guest_cb; ++cb) {
        if ((active_guest_cb_mask & (1u << cb)) == 0u) {
            continue;
        }
        VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[cb], cb_extents[cb]};
        VideoCore::ImageId id{};
        VideoCore::ImageInfo info{};
        u32 backing_samples = 1;
        vk::Format backing_fmt = vk::Format::eUndefined;
        vk::ImageAspectFlags aspect{};
        bool has_proxy = false;
        VideoCore::TextureCache::MtRejectDiag rdiag{};
        if (!texture_cache.TryInspectTargetMt(desc, id, info, backing_samples, backing_fmt, aspect,
                                              has_proxy, &rdiag)) {
            out.diag_flags = rdiag.flags;
            out.diag_w = rdiag.width;
            out.diag_h = rdiag.height;
            out.diag_guest_size = rdiag.guest_size;
            return fail(static_cast<u8>(90u + rdiag.substep), desc.info.guest_address);
        }
        if (backing_samples != key.color_samples[cb]) {
            out.diag_w = info.size.width;
            out.diag_h = info.size.height;
            out.diag_guest_size = info.guest_size;
            return fail(10, desc.info.guest_address);
        }
        if (single_8bit_3d_cand && cb == single_8bit_cb && upscaler && upscaler->IsUiColorMt(id)) {
            return fail(8, desc.info.guest_address);
        }
        out.cb_ids[cb] = id;
        if (cb == 0u) {
            cb0_info = info;
        }
        if (pass_reduced) {
            const auto& range = desc.view_info.range;
            if (!scene_targets->EligibleInfoMt(info, backing_samples, backing_fmt, aspect) ||
                range.base.layer != 0 || !check_same_proxy(info, range.base.level)) {
                pass_reduced = false;
            }
        }
    }

    VideoCore::ImageInfo db_info{};
    vk::Extent2D db_host_extent{};
    bool db_eligible_scene = false;
    if (want_depth) {
        const VAddr htile_addr = regs.depth_htile_data_base.GetAddress();
        VideoCore::TextureCache::ImageDesc desc{regs.depth_buffer, regs.depth_view,
                                                regs.depth_control, htile_addr, db_extent};
        VideoCore::ImageId id{};
        u32 backing_samples = 1;
        vk::Format backing_fmt = vk::Format::eUndefined;
        vk::ImageAspectFlags aspect{};
        bool has_proxy = false;
        VideoCore::TextureCache::MtRejectDiag rdiag{};
        if (!texture_cache.TryInspectTargetMt(desc, id, db_info, backing_samples, backing_fmt,
                                              aspect, has_proxy, &rdiag, &db_host_extent)) {
            out.diag_flags = rdiag.flags;
            out.diag_w = rdiag.width;
            out.diag_h = rdiag.height;
            out.diag_guest_size = rdiag.guest_size;
            return fail(static_cast<u8>(110u + rdiag.substep), desc.info.guest_address);
        }
        out.db_id = id;
        if (scene_targets) {
            db_eligible_scene =
                scene_targets->EligibleSceneInfoMt(db_info, backing_samples, backing_fmt, aspect);
            if (pass_reduced &&
                (!scene_targets->EligibleInfoMt(db_info, backing_samples, backing_fmt, aspect) ||
                 !check_same_proxy(db_info, 0))) {
                pass_reduced = false;
            }
        }
    }

    // On reduced presets, a depth-only pass targeting full-size `scene_depth` before G-Buffer
    // (`scene_started == false`) would stay native on Stage B; defer only that edge case.
    if (reduced_cfg && active_guest_cb_mask == 0u && db_eligible_scene) {
        return fail(12, regs.depth_buffer.DepthAddress());
    }

    out.depth_format =
        (want_depth && key.z_format != Gcn::DepthBuffer::ZFormat::Invalid)
            ? depth_format
            : vk::Format::eUndefined;
    out.stencil_format =
        (want_depth && key.stencil_format != Gcn::DepthBuffer::StencilFormat::Invalid)
            ? depth_format
            : vk::Format::eUndefined;
    out.rasterization_samples = GcnToVk::NumSamples(
        key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts());
    out.is_gbuffer = (std::popcount(active_guest_cb_mask) >= 5 && want_depth &&
                      BbPortraitRemaster::IsMainSceneGBufferDim(db_info.size.width,
                                                                db_info.size.height));
    const VAddr db_addr = want_depth ? regs.depth_buffer.DepthAddress() : VAddr{0};
    if (!out.is_gbuffer && want_depth && portrait_studio &&
        portrait_studio->NeedsOffscreenJitter(db_info.size.width, db_info.size.height)) {
        return fail(15, db_addr);
    }
    if (out.is_gbuffer && db_addr != 0) {
        mt_scene_depth_addr.store(db_addr, std::memory_order_relaxed);
    }
    const VAddr known_scene_db = mt_scene_depth_addr.load(std::memory_order_relaxed);
    if (upscaler && upscaler->Enabled() && want_depth && !out.is_gbuffer && known_scene_db == 0) {
        return fail(13, db_addr);
    }
    out.is_scene_depth =
        want_depth && (out.is_gbuffer || (db_addr != 0 && db_addr == known_scene_db));
    if (single_8bit_3d_cand && out.is_scene_depth) {
        return fail(8, regs.color_buffers[single_8bit_cb].Address());
    }
    out.depth_write_or_stencil_write =
        want_depth && (bool(regs.depth_control.depth_write_enable) || regs.WritesStencil());
    out.is_scene_color =
        out.is_scene_depth && out.cb_ids[0] && std::popcount(active_guest_cb_mask) <= 2 &&
        cb0_info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
        cb0_info.size.width == db_info.size.width && cb0_info.size.height == db_info.size.height;
    out.is_csm_shadow_pass =
        !pass_reduced && active_guest_cb_mask == 0u && want_depth &&
        VideoCore::Image::IsCsmShadowAtlas(db_info);
    if (out.is_csm_shadow_pass) {
        // Never race CPU 3's CsmDynamicRedirect flag from CPU 2 MT DirectVk workers:
        // live near cascades Q0/Q1 (`yoffset < height * 0.5`) stay 100% MT DirectVk, while
        // far cascades Q2/Q3 defer deterministically whenever CsmStaticCache can redirect them.
        const bool targets_far_quad =
            regs.viewports[0].yoffset >= static_cast<float>(db_info.size.height) * 0.5f;
        if (runtime.IsCsmDynamicRedirectActive() ||
            (targets_far_quad && runtime.IsCsmFarRedirectPossible())) {
            return fail(14, db_addr);
        }
    }

    if (pass_reduced && scene_targets) {
        const auto sz = scene_targets->SizeMt();
        const auto base = scene_targets->BaseSizeMt();
        if (sz.width != 0 && sz.height != 0 && base.width != 0 && base.height != 0) {
            const u32 eff_w =
                std::max(1u, u32(std::lround(double(sz.width) * 1920.0 / double(base.width))));
            const u32 eff_h =
                std::max(1u, u32(std::lround(double(sz.height) * 1080.0 / double(base.height))));
            out.scene_size = SceneResolution::Pack({eff_w, eff_h});
            out.target_scale = {float(sz.width) / float(base.width),
                                float(sz.height) / float(base.height)};
        }
    } else if (!pass_reduced && active_guest_cb_mask == 0u && want_depth &&
               db_host_extent.width != 0u && db_host_extent.height != 0u &&
               (db_host_extent.width != db_info.size.width ||
                db_host_extent.height != db_info.size.height)) {
        out.target_scale = {float(db_host_extent.width) / float(db_info.size.width),
                            float(db_host_extent.height) / float(db_info.size.height)};
    }
    out.sampler_lod_bias =
        (out.is_gbuffer && upscaler && !BbToggle::Disabled(BbToggle::SceneMipBias))
            ? upscaler->SceneMipBiasMt()
            : 0.0f;
    out.frame_jitter =
        (out.is_scene_depth && upscaler) ? upscaler->MtJitterForGuestFrame()
                                         : std::array<float, 2>{0.0f, 0.0f};
    return true;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline, u8 secondary_mode) {
    BB_SECTION(BeginRendering);
    // bbport: RenderStateMemo (see BeginMemo).
    const u8 want_sec = secondary_mode;
    const bool memo_on = !BbToggle::Disabled(BbToggle::RenderStateMemo) && !FrameCapture::Active();
    static const bool verbose_stats = [] {
        const char* env = std::getenv("BB_VERBOSE_STATS");
        return env && env[0] == '1';
    }();
    if (verbose_stats && BbStats::enabled &&
        ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        std::printf("Render state memo: %llu hits, %llu misses; texture sets: %llu hits, %llu "
                    "misses\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_misses));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3]);
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
    }
    last_begin_memo_hit = false;
    BeginSignature signature;
    if (memo_on) {
        signature = MakeBeginSignature(pipeline);
        const auto& regs = Regs();
        const u64 cur_cmd_epoch = scheduler.DescriptorStateEpoch();
        bool usable = begin_memo.valid && begin_memo.state.secondary_contents == want_sec &&
                      scheduler.IsRenderingWith(begin_memo.state) &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      signature == begin_memo.signature;
        for (u32 i = 0; i < signature.ids.size(); ++i) {
            const auto id = signature.ids[i];
            if (usable && id) {
                const auto& image = texture_cache.GetImage(id);
                const bool is_readonly_depth =
                    (i == Gcn::NUM_COLOR_BUFFERS) && !db_desc.second.view_info.is_storage &&
                    !(image.info.props.has_stencil && regs.WritesStencil());
                usable = (!image.binding.is_bound || is_readonly_depth) &&
                         !image.binding.needs_rebind;
            }
        }
        if (usable) {
            ++begin_memo_hits;
            begin_memo.cmd_epoch = cur_cmd_epoch;
            last_begin_memo_hit = true;
            attachment_feedback_loop = false;
            push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            in_csm_shadow_pass = begin_memo.in_csm_shadow_pass;
            ui_placement = begin_memo.ui_placement;
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    state.secondary_contents = want_sec;
    if (memo_on && !attachment_feedback_loop) {
        const auto& regs = Regs();
        const bool reg_clear = regs.depth_render_control.depth_clear_enable ||
                               regs.depth_render_control.stencil_clear_enable;
        const bool depth_layout_shifted =
            (state.depth_stencil_attachment.depth_clear && !db_desc.second.view_info.is_storage) ||
            (state.depth_stencil_attachment.stencil_clear && !db_desc.second.view_info.is_storage &&
             !regs.WritesStencil());
        if (!reg_clear && !depth_layout_shifted) {
            RenderState memo_state = state;
            for (u32 i = 0; i < memo_state.num_color_attachments; ++i) {
                memo_state.color_attachments[i].is_clear = 0;
                memo_state.color_attachments[i].clear_value = {};
            }
            memo_state.depth_stencil_attachment.depth_clear = false;
            memo_state.depth_stencil_attachment.stencil_clear = false;
            memo_state.depth_stencil_attachment.clear_value = {};
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), memo_state, push_data.scene_size,
                          target_scale, ui_placement, 0, in_csm_shadow_pass};
        }
    }
    return state;
}

bool Rasterizer::ReducedPass(const GraphicsPipeline* pipeline,
                             std::optional<SceneResolution::Size>& pass_size) {
    const auto& key = pipeline->GetGraphicsKey();
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the same image
    // through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // BB_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the native
    // size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = BbToggle::Disabled(BbToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) {
            pass_size = proxy;
        }
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (!id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(id);
        const auto& range = desc.view_info.range;
        // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
        if (!scene_targets->Eligible(image) || image.binding.is_bound ||
            image.binding.needs_rebind || range.base.layer ||
            !same_size(image, range.base.level)) {
            reduced = false;
        }
        if (debug_pass) {
            why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                               vk::to_string(image.info.pixel_format), image.info.size.width,
                               image.info.size.height, scene_targets->Eligible(image),
                               u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                               range.base.level, range.base.layer);
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    if (BbStats::enabled) {
        BbStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        BbStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    return reduced;
}

void Rasterizer::BindColorAttachments(RenderState& state, const GraphicsPipelineKey& key,
                                      bool reduced, TargetRedirect& redirect) {
    const auto& regs = Regs();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        auto& attachment = state.color_attachments[cb];
        if (!image_id) {
            attachment = {};
            continue;
        }
        const bool live = texture_cache.IsImageLive(image_id);
        auto* image = live ? &texture_cache.GetImage(image_id) : nullptr;
        if (!image || image->binding.needs_rebind) [[unlikely]] {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            last_targets[cb].memo_slot = ~0u;
            fallback_cb_view_memo[cb] = {};
            prepared_pass.valid = false;
            if (active_cb_uid[cb] != 0 && active_cb_uid[cb] < direct_target_cache.size()) {
                direct_target_cache[active_cb_uid[cb]].registry_generation = ~0ULL;
            }
            // Reconstruct `desc` cleanly from the live ColorBuffer register so stale sub-mip /
            // sub-slice offsets from a previous FindImage() call never leak into the rebound image.
            std::construct_at(&desc, regs.color_buffers[cb], CbExtent(cb));
            const VideoCore::ImageId rebound =
                desc.info.guest_address != 0 ? texture_cache.FindImage(desc) : VideoCore::ImageId{};
            if (!rebound || !texture_cache.IsImageLive(rebound)) {
                image_id = {};
                attachment = {};
                continue;
            }
            image_id = bound_images.emplace_back(rebound);
            image = &texture_cache.GetImage(image_id);
            if (VideoCore::True(image->flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(image_id);
            }
            image->binding.is_target = 1u;
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        VideoCore::TextureCache::ViewMemo* view_memo = nullptr;
        if (active_cb_uid[cb] != 0 && active_cb_uid[cb] < direct_target_cache.size()) {
            view_memo = &direct_target_cache[active_cb_uid[cb]].color_view_memo;
        } else {
            const auto& last = last_targets[cb];
            if (last.memo_slot < target_memo.size()) {
                auto& tm = target_memo[last.memo_slot];
                if (tm.generation == last.generation && tm.key_size == last.key_size &&
                    std::memcmp(tm.key.data(), last.key.data(), last.key_size) == 0) {
                    view_memo = &tm.color_view_memo;
                }
            }
            if (!view_memo) {
                view_memo = &fallback_cb_view_memo[cb];
            }
        }
        const auto& view = texture_cache.FindRenderTarget(image_id, desc, view_memo);
        const u32 slice = view.info.range.base.layer;
        const u32 mip = view.info.range.base.level;
        const auto& col_buf = regs.color_buffers[cb];
        bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
        vk::ClearValue clear_value =
            is_clear ? GcnToVk::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        // B2 (M1-3): Fold a deferred full-subresource ClearImage into LOAD_OP_CLEAR directly
        // before Runtime::Transit so no eTransferDstOptimal barrier or clearColorImage runs.
        if (!reduced && !image->binding.is_bound && !(cb == 0 && upscaler->Enabled()) &&
            image->backing &&
            image->backing->pending_clear.kind ==
                VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
            image->backing->pending_clear.base_level == mip &&
            image->backing->pending_clear.base_layer == slice &&
            image->backing->pending_clear.level_count == 1u &&
            image->backing->pending_clear.layer_count == 1u &&
            view.info.range.extent.levels == 1u && view.info.range.extent.layers == 1u) {
            clear_value.color.uint32 = image->backing->pending_clear.color;
            is_clear = true;
            image->backing->pending_clear = {};
        }

        constexpr auto ColorAccess =
            vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eColorAttachmentRead;
        if (reduced) {
            // The proxy is drawn; the native image is resolved when something reads it.
        } else if (image->binding.is_bound) {
            // Also sampled by this draw: a feedback loop.
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            const auto fb_layout = instance.IsAttachmentFeedbackLoopLayoutSupported()
                                       ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                       : vk::ImageLayout::eGeneral;
            runtime.FlushBarriers();
            needs_barrier |= runtime.Transit(
                image, fb_layout,
                vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                    vk::PipelineStageFlagBits2::eAllGraphics,
                ColorAccess | vk::AccessFlagBits2::eShaderRead);
            attachment_feedback_loop = true;
            // Patch any already-populated sampled descriptor pointing to a view of this image
            // so `vkCmdPushDescriptorSet` matches the new feedback-loop layout.
            if (image->backing && !image->backing->image_view_ids.empty()) {
                for (auto& info : image_infos) {
                    if (!info.imageView || info.imageLayout == fb_layout) {
                        continue;
                    }
                    for (const auto vid : image->backing->image_view_ids) {
                        if (*texture_cache.GetImageView(vid).image_view == info.imageView) {
                            info.imageLayout = fb_layout;
                            break;
                        }
                    }
                }
            }
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             ColorAccess, desc.view_info.range);
        }
        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, view.info.range.extent.layers);

        attachment.image_view = *view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;
        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info, is_clear);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            redirect.color = upscaler->RedirectColor(image_id, desc.view_info, redirect.target);
            if (redirect.color) {
                redirect.guest_extent = {image->info.size.width, image->info.size.height};
                redirect.original_color = {attachment.image_view, attachment.image_layout};
                if (redirect.target.view) {
                    attachment.image_view = redirect.target.view;
                    attachment.image_layout = redirect.target.layout;
                }
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }
}

void Rasterizer::BindDepthAttachment(RenderState& state, bool reduced, TargetRedirect& redirect) {
    auto& attachment = state.depth_stencil_attachment;
    auto& [image_id, desc] = db_desc;
    if (!image_id) {
        attachment = {};
        return;
    }
    const auto& regs = Regs();
    const auto htile_address = regs.depth_htile_data_base.GetAddress();
    const bool live = texture_cache.IsImageLive(image_id);
    if (!live || texture_cache.GetImageUntouched(image_id).binding.needs_rebind) [[unlikely]] {
        last_targets[Gcn::NUM_COLOR_BUFFERS].generation = ~0ULL;
        last_targets[Gcn::NUM_COLOR_BUFFERS].memo_slot = ~0u;
        fallback_db_view_memo = {};
        prepared_pass.valid = false;
        if (active_db_uid != 0 && active_db_uid < direct_target_cache.size()) {
            direct_target_cache[active_db_uid].registry_generation = ~0ULL;
        }
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, DbExtent());
        const VideoCore::ImageId rebound =
            desc.info.guest_address != 0 ? texture_cache.FindImage(desc) : VideoCore::ImageId{};
        if (!rebound || !texture_cache.IsImageLive(rebound)) {
            image_id = {};
            attachment = {};
            return;
        }
        image_id = bound_images.emplace_back(rebound);
        auto& rebound_img = texture_cache.GetImage(image_id);
        if (VideoCore::True(rebound_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
            texture_cache.DemoteDirectImmutable(image_id);
        }
        rebound_img.binding.is_target = 1u;
    }
    const u32 depth_memo_idx = desc.view_info.is_storage ? 1u : 0u;
    VideoCore::TextureCache::ViewMemo* view_memo = nullptr;
    if (active_db_uid != 0 && active_db_uid < direct_target_cache.size()) {
        view_memo = &direct_target_cache[active_db_uid].depth_view_memo[depth_memo_idx];
    } else {
        const auto& last = last_targets[Gcn::NUM_COLOR_BUFFERS];
        if (last.memo_slot < target_memo.size()) {
            auto& tm = target_memo[last.memo_slot];
            if (tm.generation == last.generation && tm.key_size == last.key_size &&
                std::memcmp(tm.key.data(), last.key.data(), last.key_size) == 0) {
                view_memo = &tm.depth_view_memo[depth_memo_idx];
            }
        }
        if (!view_memo) {
            view_memo = &fallback_db_view_memo[depth_memo_idx];
        }
    }
    const auto& view = texture_cache.FindDepthTarget(image_id, desc, view_memo);
    auto& image = texture_cache.GetImage(image_id);
    const u32 slice = view.info.range.base.layer;
    bool is_depth_clear =
        (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
         regs.depth_control.depth_write_enable) ||
        texture_cache.IsMetaCleared(htile_address, slice);
    bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
    float depth_clear_val = regs.depth_clear;
    u32 stencil_clear_val = regs.stencil_clear;
    texture_cache.TouchMeta(htile_address, slice, false);
    ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

    const bool csm_dyn_redirect_target =
        runtime.IsCsmDynamicRedirectActive() &&
        image.info.guest_address == runtime.CsmLiveGuestAddress() &&
        VideoCore::Image::IsCsmShadowAtlas(image.info) &&
        std::ranges::none_of(
            std::span{state.color_attachments}.first(state.num_color_attachments),
            [](const auto& color) { return bool(color.image_view); });
    // B2 (M1-3): Fold deferred depth/stencil clears (including merged depth+stencil clears) into
    // LOAD_OP_CLEAR before Runtime::Transit when the bound pass covers all pending aspects.
    if (!reduced && !csm_dyn_redirect_target && !image.binding.is_bound && image.backing &&
        image.backing->pending_clear.kind ==
            VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil &&
        image.backing->pending_clear.base_level == 0u &&
        image.backing->pending_clear.base_layer == slice &&
        image.backing->pending_clear.level_count == 1u &&
        image.backing->pending_clear.layer_count == 1u &&
        view.info.range.extent.layers == 1u) {
        const auto& pc = image.backing->pending_clear;
        const bool want_d = (pc.ds_aspect_mask & 1u) != 0u;
        const bool want_s = (pc.ds_aspect_mask & 2u) != 0u;
        if ((!want_d || regs.depth_buffer.DepthValid()) &&
            (!want_s || regs.depth_buffer.StencilValid())) {
            if (want_d && !is_depth_clear) {
                is_depth_clear = true;
                depth_clear_val = pc.depth;
            }
            if (want_s && !is_stencil_clear) {
                is_stencil_clear = true;
                stencil_clear_val = pc.stencil;
            }
            image.backing->pending_clear = {};
        }
    }

    // Read-only depth layouts unless it is also written as storage; stencil writes can be on
    // while depth writes are off. Pure read-only stencil tests (ops == Keep or write_mask == 0)
    // stay in eDepthStencilReadOnlyOptimal so deferred lighting draws sampling depth while
    // testing stencil never ping-pong layouts or split the render pass.
    const bool has_stencil = image.info.props.has_stencil;
    const bool storage = desc.view_info.is_storage || is_depth_clear;
    const bool stencil_write =
        has_stencil && !storage && (regs.WritesStencil() || is_stencil_clear);
    const bool readonly_depth = !storage && !stencil_write;
    // Keep `eDepthReadOnlyStencilAttachmentOptimal` strictly for passes that simultaneously sample
    // the depth aspect as an SRV (`image.binding.is_bound`). When depth is not sampled (e.g.
    // Scaleform HUD stencil clears/masks), use standard `eDepthStencilAttachmentOptimal` so AMD
    // proprietary Windows drivers (`amdvlk`) avoid split-aspect HTILE stencil/clear hazards.
    const auto layout = (storage || (stencil_write && !image.binding.is_bound))
                            ? (has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                           : vk::ImageLayout::eDepthAttachmentOptimal)
                        : stencil_write ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                        : vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    const auto dst_stage =
        readonly_depth
            ? (vk::PipelineStageFlagBits2::eAllGraphics |
               vk::PipelineStageFlagBits2::eComputeShader)
            : (vk::PipelineStageFlagBits2::eEarlyFragmentTests |
               vk::PipelineStageFlagBits2::eLateFragmentTests);
    const auto dst_access =
        readonly_depth
            ? (vk::AccessFlagBits2::eDepthStencilAttachmentRead |
               vk::AccessFlagBits2::eShaderRead)
            : (vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
               vk::AccessFlagBits2::eDepthStencilAttachmentRead);
    if (!reduced && !csm_dyn_redirect_target) {
        needs_barrier |= runtime.Transit(&image, layout, dst_stage, dst_access,
                                         desc.view_info.range);
    }
    const u32 depth_host_w =
        image.backing ? image.backing->image.image_ci.extent.width : image.info.size.width;
    const u32 depth_host_h =
        image.backing ? image.backing->image.image_ci.extent.height : image.info.size.height;
    state.width = std::min<u32>(state.width, depth_host_w);
    state.height = std::min<u32>(state.height, depth_host_h);
    state.num_layers = std::min<u32>(state.num_layers, view.info.range.extent.layers);

    attachment.image_view = *view.image_view;
    attachment.image_layout = image.backing->state.layout;
    attachment.clear_value = {};
    attachment.is_clear = 0;
    if (regs.depth_buffer.DepthValid()) {
        attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(depth_clear_val) : 0u;
        attachment.has_depth = true;
        attachment.depth_clear = is_depth_clear;
    }
    if (regs.depth_buffer.StencilValid()) {
        attachment.clear_value[1] = is_stencil_clear ? stencil_clear_val : 0u;
        attachment.has_stencil = true;
        attachment.stencil_clear = is_stencil_clear;
    }
    if (reduced) {
        const bool discard_depth = is_depth_clear && (!has_stencil || is_stencil_clear);
        const auto target =
            scene_targets->Attachment(image_id, desc.view_info, discard_depth, readonly_depth);
        attachment.image_view = target.view;
        attachment.image_layout = target.layout;
    }
    image.usage.depth_target = true;
    // A pass without a colour attachment (a Scaleform mask: colour writes off) writes the stencil
    // the next draws into the colour target still bound test: its depth goes where theirs does,
    // into the UI's only with the UI's colour target. Redirected under another target (the HUD's
    // own), the masks were lost to the draws they cut out (drawn into the guest depth): the HUD's
    // item icon strip was drawn whole, a grid of item icons over the screen.
    const bool depth_only = std::ranges::none_of(
        std::span{state.color_attachments}.first(state.num_color_attachments),
        [](const auto& color) { return bool(color.image_view); });
    const auto& cb0 = regs.color_buffers[0];
    const bool other_target = depth_only && cb0 && !upscaler->IsUiColorAddress(cb0.Address());
    if (upscaler->Enabled() && !other_target) {
        TemporalUpscaler::Target depth_target;
        redirect.depth = upscaler->RedirectDepth(image_id, depth_target);
        if (redirect.depth) {
            redirect.guest_extent = {image.info.size.width, image.info.size.height};
            if (depth_target.view) {
                attachment.image_view = depth_target.view;
                attachment.image_layout = depth_target.layout;
            }
            redirect.target = depth_target;
        }
    }
}

void Rasterizer::ApplyTargetRedirect(RenderState& state, const TargetRedirect& redirect) {
    // A pass drawn into the upscaler's output-size images (UI, display pass): every attachment
    // must be redirected; viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    in_csm_shadow_pass = false;
    ui_placement = {};
    if (!redirect.color && !redirect.depth) {
        return;
    }
    u32 color_targets = 0;
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        color_targets += state.color_attachments[cb].image_view ? 1 : 0;
    }
    const bool has_depth = bool(db_desc.first);
    if ((color_targets > 0 && !redirect.color) || (has_depth && !redirect.depth) ||
        color_targets > 1) {
        static u32 warned = 0;
        if (warned < 8) {
            ++warned;
            const auto describe = [&](VideoCore::ImageId id) {
                if (!id) {
                    return std::string{"-"};
                }
                const auto& info = texture_cache.GetImage(id).info;
                return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                   info.size.height, vk::to_string(info.pixel_format));
            };
            std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                        "targets)\n",
                        redirect.color ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                        redirect.depth ? "yes" : "no", describe(db_desc.first).c_str(),
                        state.num_color_attachments);
        }
        // Drawn at the game's size after all.
        if (redirect.color) {
            state.color_attachments[0].image_view = redirect.original_color.first;
            state.color_attachments[0].image_layout = redirect.original_color.second;
        }
        if (redirect.depth && redirect.target.view) {
            auto& depth_image = texture_cache.GetImage(db_desc.first);
            state.depth_stencil_attachment.image_view =
                *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
            state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
        }
        return;
    }
    const auto& regs = Regs();
    state.width = redirect.target.width;
    state.height = redirect.target.height;
    // The UI movie viewport is 1920x1080 even when the scene is 960x540: a native viewport (or
    // native window-space UI vertices) must not be doubled again. The final display copy still
    // uses the guest render-size coordinates.
    const auto& viewport = regs.viewports[0];
    const bool native_coordinates =
        redirect.target.native_ui &&
        (UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2) ||
         (regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
          !regs.viewport_control.yscale_enable));
    target_scale = UiComposition::Scale(redirect.guest_extent.first, redirect.guest_extent.second,
                                        redirect.target.width, redirect.target.height,
                                        native_coordinates);
    if (const auto edges = UiComposition::ScreenEdges(redirect.target.width, redirect.target.height);
        native_coordinates && (edges[0] < 1.0f || edges[1] < 1.0f)) {
        ui_placement = {edges[0], edges[1]};
    }
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    const auto& key = pipeline->GetGraphicsKey();
    // The G-buffer pass (or Bloodborne's 3D world Z-prepass `ps_4fd8db00`/`ps_9837d1c8`) of an
    // eligible scene starts the scene (reduced to the proxies from here on, BB_SCENE_RESOLUTION).
    const auto* frag_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const bool is_world_zprepass =
        !scene_started && !ui_pass_started && key.mrt_mask == 0u && db_desc.first && frag_stage &&
        (frag_stage->pgm_hash == 0x000000004fd8db00ULL ||
         frag_stage->pgm_hash == 0x000000009837d1c8ULL);
    if ((std::popcount(key.mrt_mask & 0x7f) >= 5 || is_world_zprepass) && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) {
        scene_started = true;
        ui_pass_started = false;
    }
    std::optional<SceneResolution::Size> pass_size;
    const bool reduced = ReducedPass(pipeline, pass_size);
    if (reduced) {
        const auto size = scene_targets->Size();
        const auto base = scene_targets->BaseSize();
        const u32 eff_w = std::max(1u, u32(std::lround(double(size.width) * 1920.0 / double(base.width))));
        const u32 eff_h = std::max(1u, u32(std::lround(double(size.height) * 1080.0 / double(base.height))));
        push_data.scene_size = SceneResolution::Pack({eff_w, eff_h});
    } else {
        push_data.scene_size = 0;
    }

    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    TargetRedirect redirect{};
    BindColorAttachments(state, key, reduced, redirect);
    BindDepthAttachment(state, reduced, redirect);
    ApplyTargetRedirect(state, redirect);
    if (!reduced && state.num_color_attachments >= 6u && state.depth_stencil_attachment.has_depth &&
        state.width >= 1280u && db_desc.first) {
        bool all6 = true;
        for (u32 cb = 0u; cb < 6u; ++cb) {
            if (!cb_descs[cb].first) {
                all6 = false;
                break;
            }
        }
        if (all6) {
            for (u32 cb = 0u; cb < 6u; ++cb) {
                last_gbuf_rt_ids_[cb] = cb_descs[cb].first;
                last_gbuf_rt_fmts_[cb] = cb_descs[cb].second.view_info.format;
            }
            last_gbuf_db_id_ = db_desc.first;
            last_gbuf_w_ = state.width;
            last_gbuf_h_ = state.height;
        }
    }
    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }
    if (state.num_color_attachments == 0 && !state.depth_stencil_attachment.has_depth &&
        !state.depth_stencil_attachment.has_stencil) {
        const auto size = scene_targets ? scene_targets->Size() : SceneResolution::Size{1920, 1080};
        state.width = size.width ? size.width : 1920;
        state.height = size.height ? size.height : 1080;
    }
    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / base).
        const auto size = scene_targets->Size();
        const auto base = scene_targets->BaseSize();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        target_scale = {float(size.width) / float(base.width),
                        float(size.height) / float(base.height)};
    } else if (db_desc.first && !redirect.depth) {
        const bool depth_only = std::ranges::none_of(
            std::span{state.color_attachments}.first(state.num_color_attachments),
            [](const auto& color) { return bool(color.image_view); });
        if (depth_only) {
            const auto& depth_img = texture_cache.GetImage(db_desc.first);
            in_csm_shadow_pass = VideoCore::Image::IsCsmShadowAtlas(depth_img.info);
            if (in_csm_shadow_pass && runtime.IsCsmDynamicRedirectActive() &&
                depth_img.info.guest_address == runtime.CsmLiveGuestAddress()) {
                runtime.TransitCsmDynamicForWrite();
                state.depth_stencil_attachment.image_view = runtime.CsmDynamicAtlasView();
                state.depth_stencil_attachment.image_layout =
                    vk::ImageLayout::eDepthAttachmentOptimal;
                state.width = runtime.CsmDynamicAtlasWidth();
                state.height = runtime.CsmDynamicAtlasHeight();
                target_scale = {float(state.width) / float(depth_img.info.size.width),
                                float(state.height) / float(depth_img.info.size.height)};
                runtime.NoteCsmDynamicDraw();
            } else if (depth_img.backing) {
                const u32 host_w = depth_img.backing->image.image_ci.extent.width;
                const u32 host_h = depth_img.backing->image.image_ci.extent.height;
                if (host_w != depth_img.info.size.width || host_h != depth_img.info.size.height) {
                    state.width = host_w;
                    state.height = host_h;
                    target_scale = {float(host_w) / float(depth_img.info.size.width),
                                    float(host_h) / float(depth_img.info.size.height)};
                }
            }
        }
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, Gcn::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth = db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    if (key.motion_vectors && object_motion && object_motion->Enabled()) {
        object_motion->Attach(state, state.width, state.height); // the G-buffer's motion target
    }
    return state;
}

void Rasterizer::UiEdgeStretch(const GraphicsPipeline* pipeline) {
    // BB_UI_DRAWS=<file>: while it exists, one frame's UI draws on another aspect ratio are
    // logged (then it is removed).
    static const char* trace_file = std::getenv("BB_UI_DRAWS");
    if (trace_file && ui_placement.edge_x != 0.0f) {
        static u64 traced_frame = ~0ull;
        const u64 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        static bool tracing = false;
        if (frame != traced_frame) {
            if (tracing) {
                std::remove(trace_file);
            }
            tracing = false;
            if (std::FILE* f = std::fopen(trace_file, "r")) {
                std::fclose(f);
                tracing = true;
            }
            traced_frame = frame;
        }
        if (tracing) {
            const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
            const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const auto& vp = Regs().viewports[0];
            u32 tw = 0, th = 0;
            if (ps && !ps->images.empty()) {
                const auto tex = ps->images[0].GetSharp(*ps);
                tw = u32(tex.width) + 1;
                th = u32(tex.height) + 1;
            }
            const auto& sc = Regs().screen_scissor;
            const auto& wsc = Regs().window_scissor;
            const auto& vsc = Regs().viewport_scissors[0];
            std::printf("UI draw: vs %016llx ps %016llx images %zu (%ux%u) clip %d indices %u viewport "
                        "%.0fx%.0f at %.0f,%.0f scissors screen %d,%d-%d,%d window %d,%d-%d,%d vp %d,%d-%d,%d "
                        "vport_scissor %d\n", (unsigned long long)vs.pgm_hash,
                        (unsigned long long)(ps ? ps->pgm_hash : 0), ps ? ps->images.size() : 0, tw, th,
                        Regs().IsClipDisabled() ? 0 : 1, Regs().num_indices, vp.xscale * 2, vp.yscale * 2,
                        vp.xoffset, vp.yoffset, sc.top_left_x, sc.top_left_y, sc.bottom_right_x,
                        sc.bottom_right_y, wsc.top_left_x, wsc.top_left_y, wsc.bottom_right_x,
                        wsc.bottom_right_y, vsc.top_left_x, vsc.top_left_y, vsc.bottom_right_x,
                        vsc.bottom_right_y, Regs().mode_control.vport_scissor_enable ? 1 : 0);
        }
    }
    // Every vertex shader but the motion vectors' has the corner snap (EmitUiEdgeStretch). A
    // picture over the whole screen (the title's: 2048x1024) keeps its proportions, and so does
    // text (its glyph sheet is 2048x2048). Masked content (Scaleform's masks are stencil tests:
    // the HUD's item icons slide in a strip much taller than their slot) and the masks stay.
    const auto& regs = Regs();
    if (ui_placement.edge_x == 0.0f || regs.IsClipDisabled() ||
        pipeline->GetGraphicsKey().motion_vectors ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        return;
    }
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    bool full_band = (!ps || ps->images.empty());
    if (ps && !ps->images.empty()) {
        const auto texture = ps->images[0].GetSharp(*ps);
        const u32 tw = u32(texture.width) + 1u;
        const u32 th = u32(texture.height) + 1u;
        if (UiComposition::SkipEdgeStretchForTexture(tw, th)) {
            return;
        }
        full_band = UiComposition::IsUiBackdropGradientTexture(tw, th);
    }
    push_data.motion_param = UiComposition::EdgeParam(ui_placement.edge_x, ui_placement.edge_y,
                                                      regs.viewports[0].yscale > 0.0f, full_band);
}

void Rasterizer::Resolve() {
    const auto& regs = Regs();
    VideoCore::TextureCache::ImageDesc src_desc{regs.color_buffers[0], CbExtent(0)};
    VideoCore::TextureCache::ImageDesc dst_desc{regs.color_buffers[1], CbExtent(1)};
    const auto src_id = texture_cache.FindImage(src_desc, true);
    const auto dst_id = texture_cache.FindImage(dst_desc, true);
    auto& src = texture_cache.GetImage(src_id);
    auto& dst = texture_cache.GetImage(dst_id);
    if (VideoCore::True(dst.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
        texture_cache.DemoteDirectImmutable(dst_id);
    }
    const VAddr src_address = regs.color_buffers[0].Address();
    const VAddr dst_address = regs.color_buffers[1].Address();
    ScopeMarker("Resolve:MRT0={:#x}:MRT1={:#x}", fmt::make_format_args(src_address, dst_address),
                [&] {
                    runtime.ResolveImage(&src, &dst, src_desc.view_info.range,
                                         dst_desc.view_info.range);
                });
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    // From the depth/stencil surface read to the one written (DB_*_READ_BASE vs WRITE_BASE).
    const auto& regs = Regs();
    const auto& db = regs.depth_buffer;
    const auto desc = [&](bool write) {
        return VideoCore::TextureCache::ImageDesc(db, regs.depth_view, regs.depth_control,
                                                  regs.depth_htile_data_base.GetAddress(),
                                                  DbExtent(), write);
    };
    auto read_desc = desc(false);
    auto write_desc = desc(true);
    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));
    VideoCore::SubresourceRange range;
    range.base.layer = regs.depth_view.slice_start;
    range.extent.layers = regs.depth_view.NumSlices() - range.base.layer;
    const VAddr depth_read = db.DepthAddress(), stencil_read = db.StencilAddress();
    const VAddr depth_write = db.DepthWriteAddress(), stencil_write = db.StencilWriteAddress();
    ScopeMarker("DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}",
                fmt::make_format_args(depth_read, stencil_read, depth_write, stencil_write),
                [&] { runtime.CopyDepthStencil(&read_image, &write_image, range); });
}

} // namespace Vulkan
