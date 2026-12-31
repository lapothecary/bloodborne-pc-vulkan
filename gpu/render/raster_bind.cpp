// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Rasterizer, resource binding: push data, buffers, vertex and index buffers, and the texture
// binding helper thread.

#include "bbport_button_prompts.h"
#include "bbport_settings.h"
#include "cp/cp_diagnostics.h"
#include "render/bb_draw_bisect.h"
#include "render/raster_internal.h"
#include "render/vk_fire_heat_haze.h"
#include "render/vk_portrait_studio.h"
#include "textures/direct_textures.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace Vulkan {

namespace {
/// Finds the maximum non-restart index in a 16-bit index buffer (`-1` if none valid).
/// Uses AVX2 `_mm256_max_epu16` (16 indices per vector iteration) when available.
[[nodiscard]] inline s64 ScanMaxIndex16(const u16* idx16, u32 num_idx, bool prim_restart,
                                        u16 restart_val) noexcept {
    if (num_idx == 0u) {
        return -1;
    }
    u32 n = 0u;
    u16 best = 0u;
    bool any_valid = false;
#if defined(__AVX2__)
    if (num_idx >= 16u) {
        if (!prim_restart) {
            __m256i vmax = _mm256_setzero_si256();
            for (; n + 16u <= num_idx; n += 16u) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx16 + n));
                vmax = _mm256_max_epu16(vmax, v);
            }
            __m128i m =
                _mm_max_epu16(_mm256_castsi256_si128(vmax), _mm256_extracti128_si256(vmax, 1));
            m = _mm_max_epu16(m, _mm_srli_si128(m, 8));
            m = _mm_max_epu16(m, _mm_srli_si128(m, 4));
            m = _mm_max_epu16(m, _mm_srli_si128(m, 2));
            best = static_cast<u16>(_mm_cvtsi128_si32(m) & 0xFFFFu);
            any_valid = true;
        } else {
            const __m256i vrest = _mm256_set1_epi16(static_cast<short>(restart_val));
            const __m256i vones = _mm256_set1_epi16(-1);
            __m256i vmax = _mm256_setzero_si256();
            __m256i vany = _mm256_setzero_si256();
            for (; n + 16u <= num_idx; n += 16u) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx16 + n));
                const __m256i eq = _mm256_cmpeq_epi16(v, vrest);
                vmax = _mm256_max_epu16(vmax, _mm256_andnot_si256(eq, v));
                vany = _mm256_or_si256(vany, _mm256_andnot_si256(eq, vones));
            }
            if (!_mm256_testz_si256(vany, vany)) {
                __m128i m =
                    _mm_max_epu16(_mm256_castsi256_si128(vmax), _mm256_extracti128_si256(vmax, 1));
                m = _mm_max_epu16(m, _mm_srli_si128(m, 8));
                m = _mm_max_epu16(m, _mm_srli_si128(m, 4));
                m = _mm_max_epu16(m, _mm_srli_si128(m, 2));
                best = static_cast<u16>(_mm_cvtsi128_si32(m) & 0xFFFFu);
                any_valid = true;
            }
        }
    }
#endif
    for (; n < num_idx; ++n) {
        const u16 idx = idx16[n];
        if (prim_restart && idx == restart_val) {
            continue;
        }
        if (!any_valid || idx > best) {
            best = idx;
            any_valid = true;
        }
    }
    return any_valid ? static_cast<s64>(best) : -1;
}

/// Finds the maximum non-restart index in a 32-bit index buffer (`-1` if none valid).
/// Uses AVX2 `_mm256_max_epu32` (8 indices per vector iteration) when available.
[[nodiscard]] inline s64 ScanMaxIndex32(const u32* idx32, u32 num_idx, bool prim_restart,
                                        u32 restart_val) noexcept {
    if (num_idx == 0u) {
        return -1;
    }
    u32 n = 0u;
    u32 best = 0u;
    bool any_valid = false;
#if defined(__AVX2__)
    if (num_idx >= 8u) {
        if (!prim_restart) {
            __m256i vmax = _mm256_setzero_si256();
            for (; n + 8u <= num_idx; n += 8u) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx32 + n));
                vmax = _mm256_max_epu32(vmax, v);
            }
            __m128i m =
                _mm_max_epu32(_mm256_castsi256_si128(vmax), _mm256_extracti128_si256(vmax, 1));
            m = _mm_max_epu32(m, _mm_srli_si128(m, 8));
            m = _mm_max_epu32(m, _mm_srli_si128(m, 4));
            best = static_cast<u32>(_mm_cvtsi128_si32(m));
            any_valid = true;
        } else {
            const __m256i vrest = _mm256_set1_epi32(static_cast<int>(restart_val));
            const __m256i vones = _mm256_set1_epi32(-1);
            __m256i vmax = _mm256_setzero_si256();
            __m256i vany = _mm256_setzero_si256();
            for (; n + 8u <= num_idx; n += 8u) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx32 + n));
                const __m256i eq = _mm256_cmpeq_epi32(v, vrest);
                vmax = _mm256_max_epu32(vmax, _mm256_andnot_si256(eq, v));
                vany = _mm256_or_si256(vany, _mm256_andnot_si256(eq, vones));
            }
            if (!_mm256_testz_si256(vany, vany)) {
                __m128i m =
                    _mm_max_epu32(_mm256_castsi256_si128(vmax), _mm256_extracti128_si256(vmax, 1));
                m = _mm_max_epu32(m, _mm_srli_si128(m, 8));
                m = _mm_max_epu32(m, _mm_srli_si128(m, 4));
                best = static_cast<u32>(_mm_cvtsi128_si32(m));
                any_valid = true;
            }
        }
    }
#endif
    for (; n < num_idx; ++n) {
        const u32 idx = idx32[n];
        if (prim_restart && idx == restart_val) {
            continue;
        }
        if (!any_valid || idx > best) {
            best = idx;
            any_valid = true;
        }
    }
    return any_valid ? static_cast<s64>(best) : -1;
}
inline bool StageBFastBind() noexcept {
    static const bool on =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageBFastBind);
    return on;
}
/// The push data's viewport transform: the first viewport's (as the vertex shader applies it
/// with clipping off; one viewport, see ViewportIndex).
Shader::PushData MakeUserData(const Gcn::Regs& regs) {
    const auto& ctl = regs.viewport_control;
    const auto& vp = regs.viewports[0];
    Shader::PushData push_data{};
    push_data.xoffset = ctl.xoffset_enable ? vp.xoffset : 0.f;
    push_data.xscale = ctl.xscale_enable ? vp.xscale : 1.f;
    push_data.yoffset = ctl.yoffset_enable ? vp.yoffset : 0.f;
    push_data.yscale = ctl.yscale_enable ? vp.yscale : 1.f;
    return push_data;
}
} // namespace

namespace {
void TraceShaderBinding(const Shader::Info& stage, VAddr addr, u64 size, bool written,
                        const VideoCore::BufferCache& cache, const VideoCore::Buffer* bound);
} // namespace

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!bind_prepared || BbToggle::Disabled(BbToggle::PreparedResources)) {
        return nullptr;
    }
    for (u32 i = 0; i < bind_prepared->num_stages; ++i) {
        const auto& candidate = bind_prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // Measured neutral on 16-core/32-thread Zen 4 (`DrawMisc` +0.07 ms Fork/Join vs `BindTex`
    // -0.05 ms, plus +2.3 ms core spin): keep opt-in via `BB_TEXTURE_HELPER=1`.
    const char* env = std::getenv("BB_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    return false;
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (pipeline->IsCompute() || !bind_helper.Available() || FrameCapture::Active() ||
        ui_pass_started || !native_srv_fast_cache || !native_sampler_cache ||
        BbSettings::Get().dbg_draw_bisect.load(std::memory_order_relaxed) ||
        BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed) ||
        BbToggle::Disabled(BbToggle::TextureBindHelper) ||
        BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) ||
        BbToggle::Disabled(BbToggle::UpdateImageFastPath)) {
        return false;
    }
    u32 total_tex_smp = 0;
    u32 total_bufs = 0;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Mip arrays or storage image writes make descriptor layout/barriers depend on T#s.
        for (const auto& image : stage->images) {
            if (image.is_written ||
                image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
        total_tex_smp += static_cast<u32>(stage->images.size() + stage->samplers.size());
        total_bufs += static_cast<u32>(stage->buffers.size());
    }
    // Only fork when there are textures/samplers to bind AND buffer/vertex work to overlap.
    return total_tex_smp != 0u && (total_bufs != 0u || draw_inputs.pending);
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        u8 srv_gen8 = 0u;
        const u16 srv_uid = VideoCore::DirectTextures::UnpackAndCleanSrv(tsharp, srv_gen8);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == Gcn::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        if (stage.sw_stage == Shader::SwStage::Fragment &&
            BbPortraitRemaster::IsRegisteredTargetFast(tsharp.Address())) {
            return false;
        }
        const auto& entry = ResolveImageDescEntry(
            tsharp, srv_uid, srv_gen8, image_desc,
            prepared ? &prepared->image_hashes[image_index] : nullptr);
        if (entry.found_generation != generation &&
            !(entry.found_direct_immutable &&
              texture_cache.IsRegisteredImmutable(entry.found_id, entry.found_uid))) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        // A key guide icon the GPU copied in (never uploaded, so never recognised there).
        if (image->MaybePromptIcon() && prompts->Active()) {
            image->prompt_icon =
                u8(BbPrompts::IconOf(reinterpret_cast<const void*>(image->info.guest_address), 1024));
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) || ((image->prompt_icon || image->prompt_atlas) && prompts->Active()) ||
            (ui_pass_started && prompts->IsUiTexture(*image)) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        // Pure read-only fast-path using Stage B's captured `flat_ud` & `bc_base` (never touches
        // `thread_local` `ud_snapshots`/`stage_regs` or mutates `texture_cache`/`texture_sets`).
        // Any miss stops immediately so Stage B resolves the remaining stages safely after Join().
        if (!self.TryBindTexturesFastOnHelper(*stage.info, stage.prepared, stage.flat_ud,
                                              task.bc_base, stage.binding, stage.write_index,
                                              stage.pure_cube_sampler_mask)) {
            return;
        }
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

namespace {
// bbport: BB_RES_STATS=1 (diagnostics) — what the bound shaders read their resource descriptors
// from: user data registers (state the API call set) or tables in memory (SRT walker), by kind,
// per draw and dispatch; printed every 5 s. Measures the step "descriptors read by the GPU"
// (docs/EMULATION_REMOVAL_PLAN.ru.md).
struct ResStats {
    u64 calls = 0, stages = 0, walker_stages = 0, readconst_stages = 0, dma_stages = 0;
    u64 flat_dwords = 0;
    // [kind][source]: kind 0 guest buffers, 1 images, 2 samplers; source 0 registers or
    // immediates, 1 memory (SRT), 2 mixed.
    u64 sharps[3][3]{};
    u64 buffers_written = 0, buffers_formatted = 0, images_written = 0, special_buffers = 0;
    std::unordered_set<u64> shaders, walker_shaders;
};
template <typename Fetch>
int SharpSource(const Fetch& fetch) {
    bool reg = false, mem = false;
    u8 mask = fetch.load_mask;
    for (u32 i = 0; i < fetch.offsets.size(); ++i, mask >>= 1) {
        if (!(mask & 1)) {
            continue;
        }
        (fetch.offsets[i] < Shader::NUM_USER_DATA_REGS ? reg : mem) = true;
    }
    return mem ? (reg ? 2 : 1) : 0;
}
void NoteResStats(const Pipeline* pipeline) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_RES_STATS");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static ResStats s;
    static auto window = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    ++s.calls;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        ++s.stages;
        s.shaders.insert(stage->pgm_hash);
        if (stage->srt_info.walker_func) {
            ++s.walker_stages;
            s.walker_shaders.insert(stage->pgm_hash);
        }
        s.readconst_stages += stage->has_readconst ? 1 : 0;
        s.dma_stages += stage->uses_dma ? 1 : 0;
        s.flat_dwords += stage->srt_info.flattened_bufsize_dw;
        for (const auto& b : stage->buffers) {
            if (b.IsSpecial()) {
                ++s.special_buffers;
                continue;
            }
            ++s.sharps[0][SharpSource(b.sharp_fetch)];
            s.buffers_written += b.is_written;
            s.buffers_formatted += b.is_formatted;
        }
        for (const auto& i : stage->images) {
            ++s.sharps[1][SharpSource(i.sharp_fetch)];
            s.images_written += i.is_written;
        }
        for (const auto& smp : stage->samplers) {
            ++s.sharps[2][SharpSource(smp.sharp_fetch)];
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    window = now;
    const double c = std::max<double>(1, s.calls);
    std::printf("Resource stats: %.0f binds/s, %.2f stages/bind, %.2f with SRT walker (%zu of %zu "
                "shaders), readconst %.2f, dma %.2f, flat %.1f dw/bind; per bind: buffers "
                "reg %.2f mem %.2f mixed %.2f (written %.2f, formatted %.2f, special %.2f), "
                "images reg %.2f mem %.2f mixed %.2f (written %.2f), samplers reg %.2f mem %.2f "
                "mixed %.2f\n",
                s.calls / seconds, s.stages / c, s.walker_stages / c, s.walker_shaders.size(),
                s.shaders.size(), s.readconst_stages / c, s.dma_stages / c, s.flat_dwords / c,
                s.sharps[0][0] / c, s.sharps[0][1] / c, s.sharps[0][2] / c, s.buffers_written / c,
                s.buffers_formatted / c, s.special_buffers / c, s.sharps[1][0] / c,
                s.sharps[1][1] / c, s.sharps[1][2] / c, s.images_written / c, s.sharps[2][0] / c,
                s.sharps[2][1] / c, s.sharps[2][2] / c);
    s = {};
}
} // namespace

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    BB_SECTION(BindResources);
    NoteResStats(pipeline);
    // BB_EXP_BARRIER_ALL=1 (experiment): a full memory barrier before every draw and dispatch.
    static const bool barrier_all = std::getenv("BB_EXP_BARRIER_ALL") != nullptr;
    if (barrier_all) {
        runtime.AccessGlobal(vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderWrite);
        needs_barrier = true;
    }
    if (pipeline->IsCompute()) [[unlikely]] {
        // bbport BB_HLE_STATS=1 (diagnostics): how often the compute shader substitutions fire.
        static const bool hle_stats = std::getenv("BB_HLE_STATS") != nullptr;
        // BB_HLE_OFF=mask (experiment): 1 image copy, 2 metadata clear, 4 image clear run as the
        // game's shaders.
        static const u32 hle_off = [] {
            const char* env = std::getenv("BB_HLE_OFF");
            return env ? u32(std::strtoul(env, nullptr, 0)) : 0u;
        }();
        static const bool copy_log = std::getenv("BB_IMAGE_COPY_LOG") != nullptr;
        if ((hle_off & 1) && copy_log) {
            IsComputeImageCopy(pipeline, true);
        }
        const int which = !(hle_off & 1) && IsComputeImageCopy(pipeline)   ? 1
                          : !(hle_off & 2) && IsComputeMetaClear(pipeline) ? 2
                          : !(hle_off & 4) && IsComputeImageClear(pipeline) ? 3
                                                                             : 0;
        if (hle_stats) {
            static std::array<u64, 4> counts{};
            static auto last = std::chrono::steady_clock::now();
            ++counts[which];
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(5)) {
                last = std::chrono::steady_clock::now();
                std::printf("HLE stats (5 s): image copy %llu, meta clear %llu, image clear %llu, "
                            "other binds %llu\n",
                            (unsigned long long)counts[1], (unsigned long long)counts[2],
                            (unsigned long long)counts[3], (unsigned long long)counts[0]);
                counts = {};
            }
        }
        if (which) {
            return false;
        }
    }

    // Stage 3C-3: Keep `set_writes` at its high-water mark and slice `[0, set_write_index)`
    // instead of clearing + value-initializing ~1.3 KiB of `vk::WriteDescriptorSet` every draw.
    set_write_index = 0;
    buffer_infos.clear();
    image_infos.clear();
    // bbport: G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    sampler_lod_bias = 0.0f;
    pipeline_is_compute = pipeline->IsCompute();
    if (!pipeline->IsCompute() && !BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        sampler_lod_bias = upscaler->SceneMipBias();
        static float reported = 0.0f;
        if (sampler_lod_bias != reported) {
            reported = sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", sampler_lod_bias);
        }
    }

    bool uses_dma = false;

    static const bool stats = [] {
        const char* env = std::getenv("BB_VERBOSE_STATS");
        return env && env[0] == '1';
    }();
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    if (BbSettings::Get().dbg_draw_bisect.load(std::memory_order_relaxed) ||
        BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed)) [[unlikely]] {
        dbg_bisect_ps_tex_count = 0u;
    }
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(Regs());
    if (!bind_helper.Available() || !HelperEligible(pipeline)) [[likely]] {
        ++helper_serial;
        size_t total_descriptors = 0;
        for (const auto* stage : pipeline->GetStages()) {
            if (stage) {
                total_descriptors +=
                    stage->buffers.size() + stage->images.size() + stage->samplers.size();
            }
        }
        if (set_writes.size() < total_descriptors) [[unlikely]] {
            set_writes.resize(total_descriptors);
        }
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            if (!stage->buffers.empty()) {
                BindBuffers(*stage, prepared, binding, push_data, set_write_index);
            }
            if (!stage->images.empty() || !stage->samplers.empty()) {
                BindTextures(*stage, prepared, binding, set_write_index, needs_barrier,
                             /*on_helper=*/false, nullptr, /*bind_samplers=*/true,
                             pipeline->StagePureCubeSamplerMask(stage->sw_stage));
            }
            uses_dma |= stage->uses_dma;
        }
    } else {
        // bbport: textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.bc_base = Regs().ta_bc_base;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            const size_t needed = static_cast<size_t>(set_write_index) + num_descriptors;
            if (set_writes.size() < needed) [[unlikely]] {
                set_writes.resize(needed);
            }
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, stage->FlatUserData().data(),
                                       texture_binding, set_write_index + num_buffers,
                                       pipeline->StagePureCubeSamplerMask(stage->sw_stage)};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, push_data, stage.write_index);
        }
        if (draw_inputs.pending && !BbToggle::Disabled(BbToggle::EarlyDrawInputs)) {
            ResolveVertexBuffers(draw_inputs.pipeline, draw_inputs.prepared);
            if (draw_inputs.is_indexed) {
                ResolveIndexBuffer(draw_inputs.index_offset);
            }
            draw_inputs.resolved = true;
        }
        bind_helper.Join();
        needs_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, needs_barrier,
                         /*on_helper=*/false, nullptr, /*bind_samplers=*/true,
                         stage.pure_cube_sampler_mask);
        }
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

namespace {
struct StageBVtxIdxDedup {
    const Scheduler* sched = nullptr;
    u64 vtx_epoch = 0;
    vk::Pipeline vtx_pipeline = VK_NULL_HANDLE;
    const void* last_vtx_memo = nullptr;
    u64 last_vtx_memo_gen = 0;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::Buffer> buffers;
    VertexInputs<vk::DeviceSize> offsets;

    u64 ib_emit_epoch = 0;
    vk::Buffer ib_handle = VK_NULL_HANDLE;
    vk::DeviceSize ib_offset = 0;
    vk::IndexType ib_type = vk::IndexType::eUint16;

    u64 ib_resolve_epoch = 0;
    VAddr ib_guest_addr = 0;
    u32 ib_guest_size = 0;
    bool ib_guest_index16 = false;
    vk::Buffer ib_resolved_handle = VK_NULL_HANDLE;
    vk::DeviceSize ib_resolved_offset = 0;
};

struct StageBIndexMemoEntry {
    static constexpr size_t NumSets = 256;
    static constexpr size_t NumWays = 2;
    static constexpr size_t TableSize = NumSets * NumWays;
    VAddr address = 0;
    u64 erase_gen = 0;
    u64 max_size = 0;
    const VideoCore::Buffer* direct_buf = nullptr;
    vk::Buffer vk_handle = VK_NULL_HANDLE;
    vk::DeviceSize vk_offset = 0;
    u32 last_use = 0;
};

struct StageBVtxIdxDedupBank {
    StageBVtxIdxDedup main;
    std::array<StageBVtxIdxDedup, Scheduler::kNumReorderBuckets> buckets;
    u32 ib_memo_clock = 0;
    std::array<VAddr, StageBIndexMemoEntry::TableSize> ib_memo_addrs{};
    std::array<StageBIndexMemoEntry, StageBIndexMemoEntry::TableSize> ib_memo{};
};

thread_local std::unique_ptr<StageBVtxIdxDedupBank> tls_vtx_idx_dedup;

StageBVtxIdxDedup& GetVtxIdxDedup(u32 bucket = Scheduler::kNoReorderBucket) {
    if (!tls_vtx_idx_dedup) [[unlikely]] {
        tls_vtx_idx_dedup = std::make_unique<StageBVtxIdxDedupBank>();
    }
    if (bucket < Scheduler::kNumReorderBuckets) [[unlikely]] {
        return tls_vtx_idx_dedup->buckets[bucket];
    }
    return tls_vtx_idx_dedup->main;
}
} // namespace

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers(pipeline ? pipeline->Handle() : vk::Pipeline{});
}

void Rasterizer::EmitVertexBuffers(vk::Pipeline target_pipeline) {
    BB_SECTION(EmitVertexBuffers);
    // bbport: only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw).
    auto& v = vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const auto* const memo = v.memo_hit;
    const u32 num_buffers = v.num_buffers;
    const auto* const bind_ptr = memo ? memo->bindings.data() : v.bindings.data();
    const u32 bind_cnt = memo ? memo->count : static_cast<u32>(v.bindings.size());
    const auto* const attr_ptr = memo ? memo->attributes.data() : v.attributes.data();
    const u32 attr_cnt = memo ? memo->count : static_cast<u32>(v.attributes.size());
    const auto* const buf_ptr = memo ? memo->host_buffers.data() : v.host_buffers.data();
    const auto* const off_ptr = memo ? memo->host_offsets.data() : v.host_offsets.data();
    // S4-4: Enable vertex buffer + vertex input dedup on ALL vendors (NVIDIA, AMD, Intel).
    // `vkCmdBindVertexBuffers` is pipeline-independent in core Vulkan on all GPUs; for
    // `vkCmdSetVertexInputEXT`, non-NVIDIA drivers (Intel Arc Windows / RADV) key layout dedup
    // on `target_pipeline` so dynamic vertex input state is always re-emitted on pipeline change.
    static const bool vtx_cmd_dedup = [] {
        if (const char* env = std::getenv("BB_VTX_IDX_DEDUP")) {
            return env[0] != '0';
        }
        return true;
    }();
    static const bool is_nvidia = (instance.GetVendorID() == 0x10de);
    if (dynamic_input && StageBFastBind() && vtx_cmd_dedup) {
        auto& d = GetVtxIdxDedup(scheduler.ActiveReorderBucket());
        const u64 cur_epoch = scheduler.DescriptorStateEpoch();
        const bool same_epoch = (d.sched == &scheduler && d.vtx_epoch == cur_epoch);
        const bool pipe_ok = is_nvidia || (target_pipeline && d.vtx_pipeline == target_pipeline);
        if (same_epoch && pipe_ok && memo != nullptr && d.last_vtx_memo == memo &&
            d.last_vtx_memo_gen == v.memo_gen) {
            return;
        }
        const bool same_layout =
            same_epoch && pipe_ok && d.bindings.size() == bind_cnt && d.attributes.size() == attr_cnt &&
            (bind_cnt == 0u ||
             std::memcmp(d.bindings.data(), bind_ptr, bind_cnt * sizeof(bind_ptr[0])) == 0) &&
            (attr_cnt == 0u ||
             std::memcmp(d.attributes.data(), attr_ptr, attr_cnt * sizeof(attr_ptr[0])) == 0);
        const bool same_buffers =
            same_epoch && d.buffers.size() == num_buffers &&
            (num_buffers == 0u ||
             (std::memcmp(d.buffers.data(), buf_ptr, num_buffers * sizeof(vk::Buffer)) == 0 &&
              std::memcmp(d.offsets.data(), off_ptr, num_buffers * sizeof(vk::DeviceSize)) == 0));
        if (same_layout && same_buffers) {
            d.last_vtx_memo = memo;
            d.last_vtx_memo_gen = v.memo_gen;
            return;
        }
        d.sched = &scheduler;
        d.vtx_epoch = cur_epoch;
        d.vtx_pipeline = target_pipeline;
        d.last_vtx_memo = memo;
        d.last_vtx_memo_gen = v.memo_gen;
        if (!same_buffers) {
            d.buffers.assign(buf_ptr, buf_ptr + num_buffers);
            d.offsets.assign(off_ptr, off_ptr + num_buffers);
        }
        if (same_layout) {
            if (num_buffers == 0u) {
                return;
            }
            scheduler.ReserveRecordData(
                num_buffers * (sizeof(vk::Buffer) + sizeof(vk::DeviceSize)) + 64);
            const auto buffers =
                scheduler.RecordData(std::span<const vk::Buffer>{buf_ptr, num_buffers});
            const auto offsets =
                scheduler.RecordData(std::span<const vk::DeviceSize>{off_ptr, num_buffers});
            scheduler.Record([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
            });
            return;
        }
        d.bindings.assign(bind_ptr, bind_ptr + bind_cnt);
        d.attributes.assign(attr_ptr, attr_ptr + attr_cnt);
        if (same_buffers) {
            scheduler.ReserveRecordData(
                bind_cnt * sizeof(bind_ptr[0]) + attr_cnt * sizeof(attr_ptr[0]) + 64);
            const auto bindings = scheduler.RecordData(
                std::span<const vk::VertexInputBindingDescription2EXT>{bind_ptr, bind_cnt});
            const auto attributes = scheduler.RecordData(
                std::span<const vk::VertexInputAttributeDescription2EXT>{attr_ptr, attr_cnt});
            scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
            });
            return;
        }
    }
    scheduler.ReserveRecordData(
        bind_cnt * sizeof(bind_ptr[0]) + attr_cnt * sizeof(attr_ptr[0]) +
        num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 128);
    if (dynamic_input) {
        const auto bindings = scheduler.RecordData(
            std::span<const vk::VertexInputBindingDescription2EXT>{bind_ptr, bind_cnt});
        const auto attributes = scheduler.RecordData(
            std::span<const vk::VertexInputAttributeDescription2EXT>{attr_ptr, attr_cnt});
        if (num_buffers == 0u) {
            scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
            });
            return;
        }
        const auto buffers =
            scheduler.RecordData(std::span<const vk::Buffer>{buf_ptr, num_buffers});
        const auto offsets =
            scheduler.RecordData(std::span<const vk::DeviceSize>{off_ptr, num_buffers});
        if (StageBFastBind()) {
            scheduler.Record(
                [bindings, attributes, num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
                    cmdbuf.setVertexInputEXT(bindings, attributes);
                    cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
                });
        } else {
            scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
                cmdbuf.setVertexInputEXT(bindings, attributes);
            });
            scheduler.Record([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
            });
        }
        return;
    }
    if (num_buffers == 0) {
        return;
    }
    const auto buffers = scheduler.RecordData(std::span<const vk::Buffer>{v.host_buffers.data(), num_buffers});
    const auto offsets = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_offsets.data(), num_buffers});
    const auto sizes = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_sizes.data(), num_buffers});
    const auto strides = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_strides.data(), num_buffers});
    scheduler.Record([num_buffers, buffers, offsets, sizes, strides](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                  strides.data());
    });
}

void Rasterizer::ResolveVertexBuffersDirect(const GraphicsPipeline* pipeline, u32 step0, u32 step1,
                                            const DirectVertexDrawInfo* direct_info) {
    ResolveVertexBuffersImpl(pipeline, nullptr, step0, step1, direct_info);
}

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    const auto& regs = Regs();
    ResolveVertexBuffersImpl(pipeline, prepared, regs.vgt_instance_step_rate_0,
                             regs.vgt_instance_step_rate_1, nullptr);
}

void Rasterizer::ResolveVertexBuffersImpl(const GraphicsPipeline* pipeline,
                                          const PreparedDraw* prepared, u32 step0_reg,
                                          u32 step1_reg,
                                          const DirectVertexDrawInfo* direct_info) {
    BB_SECTION(ResolveVertexBuffers);
    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }
    const auto& regs = Regs();
    auto& v = vertex_binds;
    v.num_buffers = 0;
    v.memo_hit = nullptr;
    v.memo_gen = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    auto& attributes = v.attributes;
    auto& bindings = v.bindings;
    attributes.clear();
    bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<Gcn::Buffer> guest_buffers;
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const auto* fire_ps_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const u64 fire_vs_hash = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
    const u64 fire_ps_hash = fire_ps_stage ? fire_ps_stage->pgm_hash : 0ull;
    const bool track_fire_haze =
        FireHeatHazeTracker::IsTrackedDraw(fire_vs_hash, fire_ps_hash) &&
        FireHeatHazeTracker::Active() &&
        FireHeatHazeTracker::Get().ShouldInspectThisFrame();
    const auto inspect_fire_haze =
        [&](std::span<const vk::VertexInputAttributeDescription2EXT> a_span,
            std::span<const vk::VertexInputBindingDescription2EXT> b_span,
            std::span<const Gcn::Buffer> g_span) noexcept {
            const bool is_idx = direct_info ? direct_info->is_indexed : draw_inputs.is_indexed;
            const u32 num_idx = direct_info ? direct_info->num_indices : regs.num_indices;
            const u32 num_inst =
                direct_info ? direct_info->num_instances : regs.num_instances.NumInstances();
            u32 v_off = 0u;
            u32 i_off = 0u;
            if (direct_info) {
                v_off = direct_info->first_vertex;
                i_off = direct_info->first_instance;
            } else {
                const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
                v_off = regs.index_offset;
                if (fetch) {
                    const auto ud = vs.UserData();
                    if (v_off == 0u && fetch->vertex_offset_sgpr != -1 &&
                        static_cast<u32>(fetch->vertex_offset_sgpr) < ud.size()) {
                        v_off = ud[fetch->vertex_offset_sgpr];
                    }
                    if (fetch->instance_offset_sgpr != -1 &&
                        static_cast<u32>(fetch->instance_offset_sgpr) < ud.size()) {
                        i_off = ud[fetch->instance_offset_sgpr];
                    }
                }
            }
            const bool idx16 =
                direct_info ? direct_info->index16
                            : (regs.index_buffer_type.index_type == Gcn::IndexType::Index16);
            const u32 idx_sz = idx16 ? 2u : 4u;
            const VAddr ib_va =
                !is_idx
                    ? VAddr{0}
                    : (direct_info ? direct_info->index_va
                                   : (regs.index_base_address.Address<VAddr>() +
                                      u64(draw_inputs.index_offset) * idx_sz));
            const bool p_restart = direct_info ? direct_info->prim_restart
                                               : (regs.enable_primitive_restart != 0u);
            const u32 p_restart_idx =
                direct_info ? direct_info->prim_restart_idx : regs.primitive_restart_index;
            FireHeatHazeTracker::Get().InspectDraw(
                fire_vs_hash, fire_ps_hash, num_idx, v_off, num_inst, i_off, is_idx, ib_va, idx16,
                p_restart, p_restart_idx, a_span, b_span, g_span, constant_ring.get(),
                kConstRingVertexBase, &direct_buffers);
        };
    if (constant_ring && !packet_vsharps.empty() &&
        packet_vsharps[0].base_address >= kConstRingVertexBase) {
        const bool dynamic_input = instance.IsVertexInputDynamicState();
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  step0_reg, step1_reg, packet_vsharps);
        if (track_fire_haze) [[unlikely]] {
            inspect_fire_haze(attributes, bindings, guest_buffers);
        }
        const vk::Buffer ring_handle = constant_ring->Handle();
        const u64 ring_cap = ConstantRing::GetCapacity();
        for (const auto& buffer : guest_buffers) {
            const u64 off = buffer.base_address >= kConstRingVertexBase
                                ? (buffer.base_address - kConstRingVertexBase)
                                : 0ULL;
            v.host_buffers.push_back(ring_handle);
            v.host_offsets.push_back(off);
            if (!dynamic_input) {
                const u64 max_sz = ring_cap > off ? (ring_cap - off) : 0ULL;
                v.host_sizes.push_back(std::min<u64>(buffer.GetSize(), max_sz));
                v.host_strides.push_back(buffer.GetStride());
            }
        }
        v.num_buffers = static_cast<u32>(guest_buffers.size());
        BbStats::native_buf_hits.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !BbToggle::Disabled(BbToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    StageBVertexMemoEntry* memo_hit_slot = nullptr;
    StageBVertexMemoEntry* memo_fill_slot = nullptr;
    const bool ce_stats = BbCeStats::Enabled();
    const std::span<const Gcn::Buffer> memo_vsharps =
        (ready && ready->count > 0 && ready->count <= 16 && !ce_stats)
            ? std::span<const Gcn::Buffer>{ready->buffers, ready->count}
            : ((instance.IsVertexInputDynamicState() && fetch && !packet_vsharps.empty() &&
                packet_vsharps.size() == fetch->attributes.size() && packet_vsharps.size() <= 16 &&
                !FrameCapture::Active() && !ce_stats)
                   ? packet_vsharps
                   : std::span<const Gcn::Buffer>{});
    if (!memo_vsharps.empty()) {
        if (!stage_b_vertex_memo) [[unlikely]] {
            stage_b_vertex_memo = std::make_unique<
                std::array<StageBVertexMemoEntry, StageBVertexMemoEntry::TableSize>>();
            stage_b_vertex_memo_keys =
                std::make_unique<std::array<u64, StageBVertexMemoEntry::TableSize>>();
            stage_b_vertex_memo_keys->fill(0ULL);
        }
        const u32 cnt = static_cast<u32>(memo_vsharps.size());
        const u32 step0 = step0_reg;
        const u32 step1 = step1_reg;
        const u32 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
        const u64 cur_erase_gen = direct_buffers.EraseGeneration();
        const u64 cur_exact_gen = VideoCore::DirectBuffers::ExactBufferTopologyGen();
        const u64 seed = reinterpret_cast<uintptr_t>(pipeline) ^
                         (u64(step0) * 0x9E3779B97F4A7C15ULL) ^
                         (u64(step1) * 0xBF58476D1CE4E5B9ULL);
        u64 vsharp_hash = 0;
        if (ready && ready->buffers_hash != 0) {
            vsharp_hash = ready->buffers_hash;
        } else if (!ready && packet_vsharps_hash != 0 &&
                   memo_vsharps.data() == packet_vsharps.data() &&
                   cnt == packet_vsharps.size()) {
            vsharp_hash = packet_vsharps_hash;
        } else {
            vsharp_hash = XXH3_64bits(memo_vsharps.data(), cnt * sizeof(Gcn::Buffer));
            if (!ready && memo_vsharps.data() == packet_vsharps.data() &&
                cnt == packet_vsharps.size()) {
                packet_vsharps_hash = vsharp_hash;
            }
        }
        const u64 memo_key = (vsharp_hash ^ seed) | 1ULL;
        const size_t set_base =
            ((memo_key >> 1) & (StageBVertexMemoEntry::NumSets - 1)) *
            StageBVertexMemoEntry::NumWays;
        const u64* const kptr = &(*stage_b_vertex_memo_keys)[set_base];
        for (size_t w = 0; w < StageBVertexMemoEntry::NumWays; ++w) {
            if (kptr[w] != memo_key) {
                continue;
            }
            auto& cand = (*stage_b_vertex_memo)[set_base + w];
            if (cand.erase_gen == cur_erase_gen &&
                cand.exact_gen == cur_exact_gen &&
                (!cand.has_transient_cue || cand.frame_number == cur_frame) &&
                cand.pipeline == pipeline && cand.step_rate_0 == step0 &&
                cand.step_rate_1 == step1 && cand.count == cnt &&
                std::memcmp(cand.vsharps.data(), memo_vsharps.data(),
                            cnt * sizeof(Gcn::Buffer)) == 0) {
                cand.last_use = ++stage_b_vertex_memo_clock;
                static const bool trace_shader = std::getenv("BB_TRACE_SHADER") != nullptr;
                if (cand.resolved_direct_valid && !cand.has_transient_cue && StageBFastBind() &&
                    !VideoCore::BufferCache::LayerPagedActive() && !InPlaceReads::Enabled() &&
                    !HasPendingHleCopies() && !trace_shader) [[likely]] {
                    bool uav_dirty = false;
                    for (u32 r = 0; r < cand.num_ranges; ++r) {
                        if (!cand.range_direct_buffers[r] ||
                            cand.range_direct_buffers[r]->uav_written) [[unlikely]] {
                            uav_dirty = true;
                            break;
                        }
                    }
                    if (!uav_dirty) [[likely]] {
                        // Stage 4B: Zero-copy direct memo hit — EmitVertexBuffers reads directly
                        // from `cand` and skips 4x memcmp via `(memo_hit, memo_gen)`.
                        v.memo_hit = &cand;
                        v.memo_gen = cand.gen;
                        v.num_buffers = cnt;
                        if (track_fire_haze) [[unlikely]] {
                            inspect_fire_haze(
                                {cand.attributes.data(), cnt}, {cand.bindings.data(), cnt},
                                {cand.vsharps.data(), cnt});
                        }
                        if (motion_draw) {
                            motion_geometry = cand.buffers_hash;
                        }
                        BbStats::native_buf_hits.fetch_add(cand.num_ranges,
                                                           std::memory_order_relaxed);
                        return;
                    }
                }
                attributes.assign(cand.attributes.begin(), cand.attributes.begin() + cnt);
                bindings.assign(cand.bindings.begin(), cand.bindings.begin() + cnt);
                guest_buffers.assign(cand.vsharps.begin(), cand.vsharps.begin() + cnt);
                memo_hit_slot = &cand;
                break;
            }
        }
        if (!memo_hit_slot) {
            if (ready) {
                attributes.assign(ready->attributes, ready->attributes + ready->count);
                bindings.assign(ready->bindings, ready->bindings + ready->count);
                guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
            } else {
                pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers, step0,
                                          step1, memo_vsharps);
            }
            if (attributes.size() == cnt && bindings.size() == cnt && guest_buffers.size() == cnt) {
                auto& w0 = (*stage_b_vertex_memo)[set_base];
                auto& w1 = (*stage_b_vertex_memo)[set_base + 1];
                const size_t victim_idx =
                    (w0.key == 0 || w0.last_use <= w1.last_use) ? set_base : (set_base + 1);
                auto& slot = (*stage_b_vertex_memo)[victim_idx];
                (*stage_b_vertex_memo_keys)[victim_idx] = memo_key;
                VAddr cue_base = 0;
                VAddr cue_end = 0;
                VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);
                bool any_cue = false;
                for (u32 i = 0; i < cnt; ++i) {
                    const VAddr b_addr = memo_vsharps[i].base_address;
                    if (b_addr != 0 &&
                        ((b_addr >= cue_base && b_addr < cue_end) ||
                         VideoCore::DirectBuffers::IsTransientCueHeap(
                             b_addr, memo_vsharps[i].GetSize()))) {
                        any_cue = true;
                        break;
                    }
                }
                slot.key = memo_key;
                slot.gen = ++stage_b_vertex_memo_gen;
                slot.last_use = ++stage_b_vertex_memo_clock;
                slot.erase_gen = cur_erase_gen;
                slot.exact_gen = cur_exact_gen;
                slot.frame_number = cur_frame;
                slot.has_transient_cue = any_cue;
                slot.resolved_direct_valid = false;
                slot.pipeline = pipeline;
                slot.step_rate_0 = step0;
                slot.step_rate_1 = step1;
                slot.count = cnt;
                slot.buffers_hash = vsharp_hash;
                std::memcpy(slot.vsharps.data(), memo_vsharps.data(), cnt * sizeof(Gcn::Buffer));
                std::copy_n(attributes.begin(), cnt, slot.attributes.begin());
                std::copy_n(bindings.begin(), cnt, slot.bindings.begin());
                slot.num_ranges = 0;
                memo_fill_slot = &slot;
            }
        }
    } else if (ready) {
        attributes.assign(ready->attributes, ready->attributes + ready->count);
        bindings.assign(ready->bindings, ready->bindings + ready->count);
        guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
        if (ce_stats && packet_vsharps.size() == ready->count) {
            static u64 compared = 0, differed = 0;
            ++compared;
            differed += std::memcmp(ready->buffers, packet_vsharps.data(),
                                    ready->count * sizeof(Gcn::Buffer)) != 0;
            if ((compared & 0xFFFF) == 0) {
                std::printf("CE stats: prepared V#s differed from the packet's in %llu of %llu "
                            "draws\n",
                            (unsigned long long)differed, (unsigned long long)compared);
            }
        }
    } else {
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  step0_reg, step1_reg, packet_vsharps);
        if (BbCeStats::Enabled() && !packet_vsharps.empty()) {
            // What reading the V# tables here would have given instead (the old path).
            static u64 compared = 0, differed = 0;
            const auto& fetch = pipeline->GetFetchShader();
            const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
            for (u32 i = 0; fetch && i < fetch->attributes.size() && i < packet_vsharps.size(); ++i) {
                ++compared;
                const auto now = fetch->attributes[i].GetSharp(vs);
                differed += std::memcmp(&now, &packet_vsharps[i], sizeof(now)) != 0;
            }
            if ((compared & 0xFFFF) == 0) {
                std::printf("CE stats: V#s read on the recording thread differed from the "
                            "packet's in %llu of %llu\n",
                            (unsigned long long)differed, (unsigned long long)compared);
            }
        }
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }
    if (track_fire_haze) [[unlikely]] {
        inspect_fire_haze(attributes, bindings, guest_buffers);
    }
    if (motion_draw && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        motion_geometry = ready           ? ready->buffers_hash
                          : memo_hit_slot ? memo_hit_slot->buffers_hash
                          : memo_fill_slot
                              ? memo_fill_slot->buffers_hash
                              : XXH3_64bits(guest_buffers.data(),
                                            guest_buffers.size() * sizeof(Gcn::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
        }
    }

    // The streams' memory in as few host ranges as possible: overlapping and touching streams
    // share one (a draw-preparation worker merged them already).
    struct Range {
        VAddr begin;
        VAddr end;
        const VideoCore::Buffer* buffer = nullptr;
        u64 offset = 0;
    };
    VertexInputs<Range> ranges;
    if (ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges.push_back({ready->ranges[i].base, ready->ranges[i].end});
        }
        if (memo_fill_slot && ranges.size() <= memo_fill_slot->ranges.size()) {
            memo_fill_slot->num_ranges = static_cast<u32>(ranges.size());
            for (u32 i = 0; i < memo_fill_slot->num_ranges; ++i) {
                memo_fill_slot->ranges[i] = {ranges[i].begin, ranges[i].end};
                u64 min_span = 1;
                for (const auto& b : guest_buffers) {
                    if (b.base_address >= ranges[i].begin && b.base_address < ranges[i].end) {
                        min_span = std::max<u64>(
                            min_span, (b.base_address - ranges[i].begin) +
                                          std::max<u64>(1, b.GetStride()));
                    }
                }
                memo_fill_slot->range_min_spans[i] = min_span;
            }
            u32 swm = 0;
            for (const auto& buffer : guest_buffers) {
                if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                    memo_fill_slot->range_indices[swm] = ready->range_index[swm];
                    ++swm;
                }
            }
        }
    } else if (memo_hit_slot) {
        for (u32 i = 0; i < memo_hit_slot->num_ranges; ++i) {
            ranges.push_back({memo_hit_slot->ranges[i].first, memo_hit_slot->ranges[i].second});
        }
    } else {
        VertexInputs<Range> streams;
        for (const auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                u64 raw_span = buffer.GetSize();
                const u64 stride = buffer.GetStride();
                if (stride > 0 && buffer.num_records > 0) {
                    const auto dfmt = buffer.GetDataFmt();
                    if (dfmt != Gcn::DataFormat::FormatInvalid &&
                        u32(dfmt) <= u32(Gcn::DataFormat::FormatBc7)) {
                        const u64 elem_bytes = Gcn::NumBitsPerBlock(dfmt) / 8u;
                        if (elem_bytes > 0 && elem_bytes <= stride) {
                            raw_span = (u64(buffer.num_records) - 1ULL) * stride + elem_bytes;
                        }
                    }
                }
                const u64 stream_size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                    buffer.base_address, raw_span);
                streams.push_back({buffer.base_address, buffer.base_address + stream_size});
            }
        }
        std::ranges::sort(streams, {}, &Range::begin);
        VAddr cur_exact_end = 0;
        for (const auto& raw_stream : streams) {
            auto stream = raw_stream;
            if (cur_exact_end != 0 && stream.begin < cur_exact_end && stream.end > cur_exact_end) {
                stream.end = cur_exact_end;
            }
            if (ranges.empty() || ranges.back().end <= stream.begin) {
                ranges.push_back(stream);
                cur_exact_end = VideoCore::DirectBuffers::LookupExactBufferEnd(stream.begin);
            } else {
                ranges.back().end = std::max(ranges.back().end, stream.end);
            }
        }
        if (memo_fill_slot && ranges.size() <= memo_fill_slot->ranges.size()) {
            memo_fill_slot->num_ranges = static_cast<u32>(ranges.size());
            for (u32 i = 0; i < memo_fill_slot->num_ranges; ++i) {
                memo_fill_slot->ranges[i] = {ranges[i].begin, ranges[i].end};
                u64 min_span = 1;
                for (const auto& b : guest_buffers) {
                    if (b.base_address >= ranges[i].begin && b.base_address < ranges[i].end) {
                        min_span = std::max<u64>(
                            min_span, (b.base_address - ranges[i].begin) +
                                          std::max<u64>(1, b.GetStride()));
                    }
                }
                memo_fill_slot->range_min_spans[i] = min_span;
            }
            u32 swm = 0;
            for (const auto& buffer : guest_buffers) {
                if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                    const auto it = std::ranges::find_if(ranges, [&](const Range& r) {
                        return buffer.base_address >= r.begin && buffer.base_address < r.end;
                    });
                    memo_fill_slot->range_indices[swm++] =
                        (it != ranges.end()) ? static_cast<u8>(it - ranges.begin()) : 0u;
                }
            }
        }
    }
    const bool is_direct_draw =
        (pipeline != nullptr && (direct_info != nullptr || draw_inputs.pipeline == pipeline));
    bool draw_bounds_computed = false;
    bool have_vtx_bound = false;
    u64 draw_vertex_end = 0;
    u32 draw_vertex_off = 0;
    u32 draw_instance_off = 0;

    const auto clamp_transient_draw_vb_size = [&](VAddr range_begin, VAddr range_end,
                                                  u64 min_span, u64 cur_size) -> u64 {
        if (!is_direct_draw || cur_size <= (16ULL << 10) ||
            !VideoCore::DirectBuffers::IsTransientCueHeap(range_begin, cur_size)) {
            return cur_size;
        }
        if (!draw_bounds_computed) {
            draw_bounds_computed = true;
            const bool is_idx = direct_info ? direct_info->is_indexed : draw_inputs.is_indexed;
            const u32 num_idx = direct_info ? direct_info->num_indices : regs.num_indices;
            if (direct_info) {
                draw_vertex_off = direct_info->first_vertex;
                draw_instance_off = direct_info->first_instance;
            } else {
                const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
                draw_vertex_off = regs.index_offset;
                draw_instance_off = 0;
                if (fetch) {
                    const auto ud = vs.UserData();
                    if (draw_vertex_off == 0 && fetch->vertex_offset_sgpr != -1 &&
                        static_cast<u32>(fetch->vertex_offset_sgpr) < ud.size()) {
                        draw_vertex_off = ud[fetch->vertex_offset_sgpr];
                    }
                    if (fetch->instance_offset_sgpr != -1 &&
                        static_cast<u32>(fetch->instance_offset_sgpr) < ud.size()) {
                        draw_instance_off = ud[fetch->instance_offset_sgpr];
                    }
                }
            }
            if (!is_idx) {
                draw_vertex_end = u64(draw_vertex_off) + u64(num_idx);
                have_vtx_bound = true;
            } else if (num_idx == 0) {
                draw_vertex_end = 0;
                have_vtx_bound = true;
            } else if (num_idx <= 65536u) {
                const bool index16 =
                    direct_info ? direct_info->index16
                                : (regs.index_buffer_type.index_type == Gcn::IndexType::Index16);
                const u32 index_size = index16 ? sizeof(u16) : sizeof(u32);
                const VAddr ib_addr =
                    direct_info ? direct_info->index_va
                                : (regs.index_base_address.Address<VAddr>() +
                                   u64(draw_inputs.index_offset) * index_size);
                const u64 ib_bytes = u64(num_idx) * index_size;
                if (ib_addr != 0 &&
                    !(HasPendingHleCopies() &&
                      PendingHleCopiesConflict(ib_addr, ib_bytes, false))) {
                    const u8* ib_ptr = direct_buffers.TryGetCpuMirrorPtr(ib_addr, ib_bytes);
                    if (!ib_ptr && !VideoCore::DirectBuffers::IsNativeOwnedAddress(ib_addr)) {
                        const bool ib_gpu_clean =
                            VideoCore::DirectBuffers::IsTransientCueHeap(ib_addr, ib_bytes)
                                ? (!VideoCore::DirectBuffers::IsCueHeapEverGpuModified() ||
                                   !buffer_cache.IsRegionGpuModified(ib_addr, ib_bytes))
                                : !buffer_cache.IsRegionGpuModified(ib_addr, ib_bytes);
                        if (ib_gpu_clean && memory->ClampRangeSize(ib_addr, ib_bytes) == ib_bytes) {
                            ib_ptr = reinterpret_cast<const u8*>(ib_addr);
                        }
                    }
                    if (ib_ptr) {
                        const bool prim_restart = direct_info
                                                      ? direct_info->prim_restart
                                                      : (regs.enable_primitive_restart != 0);
                        const u32 raw_restart_idx = direct_info ? direct_info->prim_restart_idx
                                                                : regs.primitive_restart_index;
                        const s64 v_off = static_cast<s64>(static_cast<s32>(draw_vertex_off));
                        const s64 max_raw =
                            index16
                                ? ScanMaxIndex16(reinterpret_cast<const u16*>(ib_ptr), num_idx,
                                                 prim_restart,
                                                 static_cast<u16>(raw_restart_idx & 0xFFFFu))
                                : ScanMaxIndex32(reinterpret_cast<const u32*>(ib_ptr), num_idx,
                                                 prim_restart, raw_restart_idx);
                        const s64 max_v = (max_raw >= 0) ? (v_off + max_raw) : -1;
                        draw_vertex_end = (max_v >= 0) ? static_cast<u64>(max_v + 1) : 0ULL;
                        have_vtx_bound = true;
                    }
                }
            }
        }
        if (!have_vtx_bound) {
            return cur_size;
        }
        const u32 num_inst =
            direct_info ? direct_info->num_instances : regs.num_instances.NumInstances();
        const size_t stream_cnt = std::min(guest_buffers.size(), bindings.size());
        u64 needed = min_span;
        for (size_t k = 0; k < stream_cnt; ++k) {
            const auto& b = guest_buffers[k];
            if (b.base_address < range_begin || b.base_address >= range_end) {
                continue;
            }
            const bool is_inst = (bindings[k].inputRate == vk::VertexInputRate::eInstance);
            const u32 div = bindings[k].divisor;
            const u64 elem_end =
                !is_inst ? draw_vertex_end
                         : (div == 0 ? (u64(draw_instance_off) + 1ULL)
                                     : (u64(draw_instance_off) +
                                        (num_inst > 0 ? (u64(num_inst - 1) / u64(div) + 1ULL)
                                                      : 1ULL)));
            const u64 stride = b.GetStride();
            const u64 stream_bytes =
                (stride == 0)
                    ? 16ULL
                    : (elem_end > 0 ? ((elem_end - 1ULL) * stride + std::max<u64>(stride, 16ULL))
                                    : 16ULL);
            needed = std::max<u64>(needed, (b.base_address - range_begin) + stream_bytes);
        }
        return std::min<u64>(cur_size, Common::AlignUp<u64>(needed, 64ULL));
    };

    const bool dynamic_input = instance.IsVertexInputDynamicState();
    bool all_ranges_clean_direct =
        (memo_fill_slot && !memo_fill_slot->has_transient_cue && dynamic_input &&
         ranges.size() <= 16);
    for (u32 r_idx = 0; r_idx < ranges.size(); ++r_idx) {
        auto& range = ranges[r_idx];
        u64 min_stream_span = 1;
        if (memo_hit_slot && r_idx < memo_hit_slot->num_ranges) {
            min_stream_span = memo_hit_slot->range_min_spans[r_idx];
        } else if (memo_fill_slot && r_idx < memo_fill_slot->num_ranges) {
            min_stream_span = memo_fill_slot->range_min_spans[r_idx];
        } else {
            for (const auto& b : guest_buffers) {
                if (b.base_address >= range.begin && b.base_address < range.end) {
                    min_stream_span =
                        std::max<u64>(min_stream_span,
                                      (b.base_address - range.begin) + std::max<u64>(1, b.GetStride()));
                }
            }
        }
        const u64 raw_range_size = range.end - range.begin;
        u64 size = raw_range_size;
        bool is_direct_buf = false;
        bool is_static_immutable = false;
        const bool is_transient_ring =
            (memo_hit_slot && !memo_hit_slot->has_transient_cue) ||
                    (memo_fill_slot && !memo_fill_slot->has_transient_cue)
                ? VideoCore::DirectBuffers::IsTransientAuxCpuRing(range.begin, 1ULL)
                : VideoCore::DirectBuffers::IsTransientCpuRingAddress(range.begin);
        if (!HasPendingHleCopies()) {
            u64 direct_size = raw_range_size;
            if (!is_transient_ring) {
                std::tie(range.buffer, range.offset) =
                    direct_buffers.TryResolveReadClamped(range.begin, direct_size,
                                                         &is_static_immutable);
            }
            if (range.buffer && direct_size >= min_stream_span) {
                size = direct_size;
                is_direct_buf = true;
            } else {
                is_static_immutable = false;
                range.buffer = nullptr;
                range.offset = 0;
                size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                    range.begin, memory->ClampRangeSize(range.begin, raw_range_size));
                size = clamp_transient_draw_vb_size(range.begin, range.end, min_stream_span, size);
                std::tie(range.buffer, range.offset) =
                    buffer_cache.ObtainBuffer(range.begin, size, false);
            }
        } else {
            size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                range.begin, memory->ClampRangeSize(range.begin, raw_range_size));
            if (PendingHleCopiesConflict(range.begin, size)) {
                FlushPendingHleCopies(*this);
            }
            u64 direct_size = size;
            if (!is_transient_ring) {
                std::tie(range.buffer, range.offset) =
                    direct_buffers.TryResolveReadClamped(range.begin, direct_size,
                                                         &is_static_immutable);
            }
            if (range.buffer && direct_size >= min_stream_span) {
                size = direct_size;
                is_direct_buf = true;
            } else {
                is_static_immutable = false;
                range.buffer = nullptr;
                range.offset = 0;
                size = clamp_transient_draw_vb_size(range.begin, range.end, min_stream_span, size);
                std::tie(range.buffer, range.offset) =
                    buffer_cache.ObtainBuffer(range.begin, size, false);
            }
        }
        if (all_ranges_clean_direct) {
            if (is_direct_buf && is_static_immutable && range.buffer &&
                range.buffer != &buffer_cache.GetStreamBuffer() && !range.buffer->uav_written) {
                memo_fill_slot->range_direct_buffers[r_idx] = range.buffer;
            } else {
                all_ranges_clean_direct = false;
            }
        }
        if (!is_direct_buf && InPlaceReads::Enabled()) {
            InPlaceReads::Note(range.begin, size, scheduler.CurrentTick(), 0, 2);
        }
        if (const auto* vs = pipeline ? pipeline->GetStages()[u32(Shader::SwStage::Vertex)] : nullptr) {
            TraceShaderBinding(*vs, range.begin, size, false, buffer_cache, range.buffer);
            // BB_TRACE_SHADER: the draw's counts and streams too, once a second.
            static const char* traced = std::getenv("BB_TRACE_SHADER");
            // BB_TRACE_VERTEX_DATA=1 with BB_TRACE_SHADER: the stream bytes whenever they differ
            // from the traced shader's previous draw (what it reads when this copy is taken).
            static const bool trace_data = std::getenv("BB_TRACE_VERTEX_DATA") != nullptr;
            if (traced && trace_data && std::strtoull(traced, nullptr, 16) == vs->pgm_hash &&
                size <= 256) {
                static std::array<u8, 256> last{};
                static u32 data_prints = 0;
                std::array<u8, 256> now{};
                std::memcpy(now.data(), reinterpret_cast<const void*>(range.begin), size);
                if (now != last && data_prints++ < 3000) {
                    std::string text;
                    const auto* f = reinterpret_cast<const float*>(now.data());
                    for (u64 i = 0; i < size / 4 && i < 24; ++i) {
                        text += fmt::format(" {:g}", f[i]);
                    }
                    std::printf("Vertex data: gpu frame %llu %#llx+%#llx:%s\n",
                                (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed),
                                (unsigned long long)range.begin, (unsigned long long)size,
                                text.c_str());
                    last = now;
                }
            }
            static std::atomic<u32> printed{0};
            const u32 second = BbStats::coarse_second.load(std::memory_order_relaxed);
            if (traced && std::strtoull(traced, nullptr, 16) == vs->pgm_hash &&
                printed.exchange(second) != second) {
                std::printf("Draw vs %016llx: %u indices, %u instances, range %#llx+%#llx",
                            (unsigned long long)vs->pgm_hash, regs.num_indices,
                            regs.num_instances.NumInstances(), (unsigned long long)range.begin,
                            (unsigned long long)size);
                for (const auto& b : guest_buffers) {
                    std::printf("; stream %#llx size %#llx stride %u",
                                (unsigned long long)b.base_address,
                                (unsigned long long)b.GetSize(), b.GetStride());
                }
                std::printf("%s\n", ready ? " (prepared)" : "");
            }
        }
        if (!StageBFastBind() || VideoCore::BufferCache::LayerPagedActive() ||
            (!is_direct_buf && range.buffer != &buffer_cache.GetStreamBuffer()) ||
            (is_direct_buf && range.buffer->uav_written)) {
            needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
            bound_buffers.emplace_back(range.buffer, range.offset, size, false);
        }
    }

    // Each stream at its offset in its range's buffer (null for streams without memory).
    u32 stream_with_memory = 0;
    for (const auto& buffer : guest_buffers) {
        u64 host_size = 0;
        if (!dynamic_input) {
            host_size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                buffer.base_address, buffer.GetSize());
        }
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto range =
                ready           ? ranges.begin() + ready->range_index[stream_with_memory++]
                : memo_hit_slot ? ranges.begin() + memo_hit_slot->range_indices[stream_with_memory++]
                : memo_fill_slot
                    ? ranges.begin() + memo_fill_slot->range_indices[stream_with_memory++]
                    : std::ranges::find_if(ranges, [&](const Range& r) {
                          return buffer.base_address >= r.begin && buffer.base_address < r.end;
                      });
            ASSERT(range != ranges.end());
            const u64 host_off = range->offset + buffer.base_address - range->begin;
            v.host_buffers.push_back(range->buffer->Handle());
            v.host_offsets.push_back(host_off);
            if (!dynamic_input) {
                const u64 buf_bytes = range->buffer->SizeBytes();
                host_size =
                    std::min<u64>(host_size, buf_bytes > host_off ? (buf_bytes - host_off) : 0ULL);
            }
        } else {
            v.host_buffers.push_back(VK_NULL_HANDLE);
            v.host_offsets.push_back(0);
        }
        if (!dynamic_input) {
            v.host_sizes.push_back(host_size);
            v.host_strides.push_back(buffer.GetStride());
        }
    }
    v.num_buffers = static_cast<u32>(guest_buffers.size());
    if (all_ranges_clean_direct && v.num_buffers == memo_fill_slot->count && v.num_buffers <= 16) {
        std::copy_n(v.host_buffers.begin(), v.num_buffers, memo_fill_slot->host_buffers.begin());
        std::copy_n(v.host_offsets.begin(), v.num_buffers, memo_fill_slot->host_offsets.begin());
        memo_fill_slot->gen = ++stage_b_vertex_memo_gen;
        memo_fill_slot->resolved_direct_valid = true;
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    // S4-4: `vkCmdBindIndexBuffer` is pipeline-independent in Vulkan across all GPU vendors.
    static const bool ib_cmd_dedup = [] {
        if (const char* env = std::getenv("BB_VTX_IDX_DEDUP")) {
            return env[0] != '0';
        }
        return true;
    }();
    if (StageBFastBind() && ib_cmd_dedup) {
        auto& d = GetVtxIdxDedup(scheduler.ActiveReorderBucket());
        const u64 cur_epoch = scheduler.DescriptorStateEpoch();
        if (d.sched == &scheduler && d.ib_emit_epoch == cur_epoch &&
            d.ib_handle == index_bind.handle && d.ib_offset == index_bind.offset &&
            d.ib_type == index_bind.type) {
            return;
        }
        d.sched = &scheduler;
        d.ib_emit_epoch = cur_epoch;
        d.ib_handle = index_bind.handle;
        d.ib_offset = index_bind.offset;
        d.ib_type = index_bind.type;
    }
    scheduler.Record([handle = index_bind.handle, offset = index_bind.offset,
                      type = index_bind.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindIndexBuffer(handle, offset, type);
    });
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    const auto& regs = Regs();
    const bool index16 = regs.index_buffer_type.index_type == Gcn::IndexType::Index16;
    const u32 index_size = index16 ? sizeof(u16) : sizeof(u32);
    const VAddr address = regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
    ResolveIndexBufferDirect(address, index16, regs.num_indices);
}

void Rasterizer::ResolveIndexBufferDirect(VAddr address, bool index16, u32 num_indices) {
    BB_SECTION(ResolveIndexBuffer);
    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }
    const u32 index_size = index16 ? sizeof(u16) : sizeof(u32);
    const u32 size = num_indices * index_size;
    if (HasPendingHleCopies() && PendingHleCopiesConflict(address, size, false)) {
        FlushPendingHleCopies(*this);
    }
    const bool can_ib_memo = StageBFastBind() && !VideoCore::BufferCache::LayerPagedActive() &&
                             !InPlaceReads::Enabled();
    const u64 cur_erase_gen = can_ib_memo ? direct_buffers.EraseGeneration() : 0ULL;
    size_t ib_set_base = 0;
    if (can_ib_memo) {
        if (!tls_vtx_idx_dedup) [[unlikely]] {
            tls_vtx_idx_dedup = std::make_unique<StageBVtxIdxDedupBank>();
        }
        auto& bank = *tls_vtx_idx_dedup;
        ib_set_base = ((((address >> 4) * 0x9E3779B97F4A7C15ULL) >> (64u - 8u)) &
                       (StageBIndexMemoEntry::NumSets - 1u)) *
                      StageBIndexMemoEntry::NumWays;
        const VAddr* const aptr = &bank.ib_memo_addrs[ib_set_base];
        for (size_t w = 0; w < StageBIndexMemoEntry::NumWays; ++w) {
            if (aptr[w] != address) {
                continue;
            }
            auto& e = bank.ib_memo[ib_set_base + w];
            if (e.erase_gen == cur_erase_gen && size <= e.max_size && e.direct_buf &&
                !e.direct_buf->uav_written && e.vk_handle) [[likely]] {
                e.last_use = ++bank.ib_memo_clock;
                BbStats::native_buf_hits.fetch_add(1, std::memory_order_relaxed);
                index_bind = {e.vk_handle, e.vk_offset,
                              index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32};
                return;
            }
        }
    }
    bool is_direct_buf = false;
    bool is_static_immutable = false;
    u64 idx_size = size;
    const VideoCore::Buffer* buffer = nullptr;
    u64 offset = 0;
    if (!VideoCore::DirectBuffers::IsTransientCpuRingAddress(address)) {
        std::tie(buffer, offset) =
            direct_buffers.TryResolveReadClamped(address, idx_size, &is_static_immutable);
    }
    if (buffer && idx_size >= size) {
        is_direct_buf = true;
    } else {
        is_static_immutable = false;
        buffer = nullptr;
        offset = 0;
        std::tie(buffer, offset) = buffer_cache.ObtainBuffer(address, size, false);
    }
    if (!is_direct_buf && InPlaceReads::Enabled()) {
        InPlaceReads::Note(address, size, scheduler.CurrentTick(), 0, 3);
    }
    // Tracked as a graphics read after the draw (ResetBindings): an upload into a mirrored index
    // range must not overtake the draw's fixed-function index fetches.
    if (!can_ib_memo || (!is_direct_buf && buffer != &buffer_cache.GetStreamBuffer()) ||
        (is_direct_buf && buffer->uav_written)) {
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size);
        bound_buffers.emplace_back(buffer, offset, size, false);
    } else if (is_direct_buf && is_static_immutable && address != 0) {
        auto& bank = *tls_vtx_idx_dedup;
        auto& w0 = bank.ib_memo[ib_set_base];
        auto& w1 = bank.ib_memo[ib_set_base + 1];
        size_t victim = ib_set_base;
        if (w0.address == address) {
            victim = ib_set_base;
        } else if (w1.address == address) {
            victim = ib_set_base + 1;
        } else if (w0.address == 0 || w0.erase_gen != cur_erase_gen) {
            victim = ib_set_base;
        } else if (w1.address == 0 || w1.erase_gen != cur_erase_gen) {
            victim = ib_set_base + 1;
        } else {
            victim = (w0.last_use <= w1.last_use) ? ib_set_base : (ib_set_base + 1);
        }
        auto& slot = bank.ib_memo[victim];
        const u64 prev_max =
            (slot.address == address && slot.erase_gen == cur_erase_gen) ? slot.max_size : 0ULL;
        slot.address = address;
        slot.erase_gen = cur_erase_gen;
        slot.max_size = std::max<u64>(prev_max, u64(size));
        slot.direct_buf = buffer;
        slot.vk_handle = buffer->Handle();
        slot.vk_offset = offset;
        slot.last_use = ++bank.ib_memo_clock;
        bank.ib_memo_addrs[victim] = address;
    }
    index_bind = {buffer->Handle(), offset, index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32};
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImageUntouched(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        if (!buffer) {
            // bbport BB_LAYER_MEMORY: a paged binding (any buffer of the game's memory).
            runtime.AccessGlobal(dst_stage, vk::AccessFlagBits2::eShaderRead | write_flag);
            continue;
        }
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

namespace {
// bbport: BB_TRACE_SHADER=hash[,hash...] (diagnostics) — the buffers those shaders bind: address,
// size, written or read, where the data is (in place: the game's memory over PCIe on a discrete
// GPU; VRAM; partly), how often; printed every 5 s.
void TraceShaderBinding(const Shader::Info& stage, VAddr addr, u64 size, bool written,
                        const VideoCore::BufferCache& cache, const VideoCore::Buffer* bound) {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> out;
        const char* env = std::getenv("BB_TRACE_SHADER");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            out.push_back(std::strtoull(at, &end, 16));
            at = end && *end == ',' ? end + 1 : nullptr;
        }
        return out;
    }();
    if (hashes.empty() || std::ranges::find(hashes, stage.pgm_hash) == hashes.end()) {
        return;
    }
    const bool in_place = cache.IsInPlace(addr, size);
    const bool any_in_place = cache.IsAnyInPlace(addr, size);
    struct Key {
        u64 hash, addr, size;
        bool written;
        const char* bound;
        auto operator<=>(const Key&) const = default;
    };
    struct Entry {
        u64 count = 0;
        int place = 0; // 0 VRAM, 1 in place, 2 partly
    };
    static std::mutex mutex;
    static std::map<Key, Entry> entries;
    static auto report = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    auto& entry = entries[{stage.pgm_hash, addr, size, written, cache.BoundPlace(bound)}];
    ++entry.count;
    entry.place = in_place ? 1 : any_in_place ? 2 : 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - report < std::chrono::seconds(5)) {
        return;
    }
    report = now;
    static constexpr const char* Places[] = {"VRAM", "in place", "partly in place"};
    for (const auto& [key, value] : entries) {
        std::printf("Shader %016llx binds %#llx+%#llx %s, %s, bound: %s, x%llu (uses_dma %d)\n",
                    (unsigned long long)key.hash, (unsigned long long)key.addr,
                    (unsigned long long)key.size, key.written ? "written" : "read",
                    Places[value.place], key.bound, (unsigned long long)value.count, int(stage.uses_dma));
    }
    entries.clear();
}
} // namespace

namespace {
/// BB_LAYER_PAGED_STATS=1 (diagnostics): paged bindings per shader, every 5 s.
void NotePagedBinding(u64 pgm_hash, const Gcn::Buffer& vsharp, bool written) {
    static const bool enabled = std::getenv("BB_LAYER_PAGED_STATS") != nullptr;
    if (!enabled) {
        return;
    }
    static std::map<std::pair<u64, u64>, std::pair<u64, u64>> counts;
    static u32 printed = 0;
    auto& count = counts[{pgm_hash, (vsharp.base_address << 1) | u64(written)}];
    ++count.first;
    count.second = vsharp.GetSize();
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (now - printed < 5) {
        return;
    }
    printed = now;
    for (const auto& [key, value] : counts) {
        std::printf("Paged binding: shader %016llx buffer %#llx+%#llx %s: %llu in 5 s\n",
                    (unsigned long long)key.first, (unsigned long long)(key.second >> 1),
                    (unsigned long long)value.second, (key.second & 1) ? "written" : "read",
                    (unsigned long long)value.first);
    }
    counts.clear();
}
} // namespace

void Rasterizer::BindSpecialBuffer(const Shader::BufferResource& desc, const Shader::Info& stage,
                                   u32 slot, u64 alignment) {
    switch (desc.buffer_type) {
    case Shader::BufferType::GdsBuffer: {
        const auto* gds = buffer_cache.GetGdsBuffer();
        buffer_infos.emplace_back(gds->Handle(), 0, gds->SizeBytes());
        needs_barrier |= runtime.IsBufferAccessed(gds, 0, gds->SizeBytes(), desc.is_written);
        bound_buffers.emplace_back(gds, 0, gds->SizeBytes(), desc.is_written);
        break;
    }
    case Shader::BufferType::Flatbuf: {
        // The flattened user data (ReadConst), copied into the stream buffer.
        const auto flat = stage.FlatUserData();
        const u32 size = static_cast<u32>(flat.size() * sizeof(u32));
        if (size == 0u) [[unlikely]] {
            buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            break;
        }
        if (FrameCapture::Active()) {
            FrameCapture::Buffer(stage.pgm_hash, slot, 0, flat.data(), size);
        }
        auto& stream = buffer_cache.GetStreamBuffer();
        const u64 offset = stream.Copy(flat.data(), size, alignment);
        buffer_infos.emplace_back(stream.Handle(), offset, size);
        break;
    }
    case Shader::BufferType::ClipPlanes: {
        // Permutations compiled without enabled planes never read the buffer: a null
        // descriptor satisfies the binding.
        if (Regs().clipper_control.user_clip_plane_enable == 0) {
            buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            break;
        }
        std::array<float, Gcn::NUM_CLIP_PLANES * 4> planes{};
        for (u32 i = 0; i < Gcn::NUM_CLIP_PLANES; ++i) {
            const auto& plane = Regs().clip_user_data[i];
            planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
            planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
            planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
            planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
        }
        auto& stream = buffer_cache.GetStreamBuffer();
        const u32 size = static_cast<u32>(sizeof(planes));
        const u64 offset = stream.Copy(planes.data(), size, alignment);
        buffer_infos.emplace_back(stream.Handle(), offset, size);
        break;
    }
    case Shader::BufferType::BdaPagetable: {
        const auto* table = buffer_cache.GetBdaPageTableBuffer();
        buffer_infos.emplace_back(table->Handle(), 0, table->SizeBytes());
        if (stage.uses_paged_buffers) {
            needs_barrier |= runtime.IsBufferAccessed(table, 0, table->SizeBytes(), false);
        }
        break;
    }
    case Shader::BufferType::FaultBuffer: {
        const auto* faults = buffer_cache.GetFaultBuffer();
        buffer_infos.emplace_back(faults->Handle(), 0, faults->SizeBytes());
        break;
    }
    case Shader::BufferType::SharedMemory: {
        // LDS as a storage buffer: zeroed, one block per workgroup.
        auto& stream = buffer_cache.GetStreamBuffer();
        const auto& cs = CsRegs();
        const auto size = cs.SharedMemSize() * cs.NumWorkgroups();
        const auto [data, offset] = stream.Map(size, alignment);
        std::memset(data, 0, size);
        stream.Commit();
        buffer_infos.emplace_back(stream.Handle(), offset, size);
        break;
    }
    default:
        UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
    }
}

void Rasterizer::BindGuestBuffer(const Shader::BufferResource& desc, const Gcn::Buffer& vsharp,
                                 const Shader::Info& stage, u32 slot, Shader::PushData& push_data,
                                 u64 alignment) {
    const VAddr address = vsharp.base_address;
    if (vsharp.GetSize() == 864 && gbuffer_draw && !camera_motion->PassHasCamera() &&
        camera_motion->WantsPassCamera() && memory->ClampRangeSize(address, 864) == 864) {
        camera_motion->OnConstants(reinterpret_cast<const float*>(address)); // the main camera
    } else if (vsharp.GetSize() == 864 && offscreen_gbuf_draw && portrait_studio &&
               portrait_studio->NeedsChrMakeCameraConstants() &&
               memory->ClampRangeSize(address, 864) == 864) {
        portrait_studio->OnChrMakeCameraConstants(reinterpret_cast<const float*>(address));
    }
    if (FrameCapture::Active()) {
        const bool mapped = address != 0 && memory->IsValidGpuMapping(address, 0);
        // Object motion research: the vertex shader buffers of G-buffer draws.
        if (gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex && mapped) {
            const auto* f = reinterpret_cast<const float*>(address);
            char note[192];
            std::snprintf(note, sizeof(note),
                          "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                          u32(stage.pgm_hash), slot, (unsigned long long)address,
                          u32(vsharp.GetSize()), u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
            FrameCapture::Note(note);
        }
        if (mapped && vsharp.GetSize() != 0) {
            FrameCapture::Buffer(stage.pgm_hash, slot, address,
                                 reinterpret_cast<const void*>(address),
                                 memory->ClampRangeSize(address, vsharp.GetSize()));
        }
    }
    if (address == 0 || vsharp.GetSize() == 0) {
        buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
        return;
    }
    if (Shader::IsPagedBuffer(VideoCore::BufferCache::LayerPagedActive(), vsharp, stage.pgm_hash,
                              Game::BufferCopyShader())) {
        // BB_LAYER_MEMORY: nearly all memory as one buffer. The shader reaches it through the
        // page table and the descriptor holds its record; it may touch any buffer of the game's
        // memory: barriers before it, and after it if it writes.
        const auto [record, record_offset] =
            buffer_cache.LayerPagedRecord(address, vsharp.GetSize(), desc.is_written);
        NotePagedBinding(stage.pgm_hash, vsharp, desc.is_written);
        if (!desc.is_written && InPlaceReads::Enabled()) {
            InPlaceReads::Note(address, vsharp.GetSize(), scheduler.CurrentTick(), stage.pgm_hash, 1);
        }
        push_data.AddOffset(slot, 0);
        buffer_infos.emplace_back(record->Handle(), record_offset, 32);
        const auto* precise =
            desc.is_written ? buffer_cache.precise_writes : buffer_cache.precise_reads;
        if (precise) {
            for (const auto& [p_addr, p_size] : *precise) {
                if (desc.is_written) {
                    texture_cache.InvalidateMemoryFromGPU(p_addr, p_size);
                }
                buffer_cache.ForEachLayerBuffer(
                    p_addr, p_size, [&](const VideoCore::Buffer* buf, u64 off, u64 sz) {
                        bound_buffers.emplace_back(buf, off, sz, desc.is_written);
                        needs_barrier |= runtime.IsBufferAccessed(buf, off, sz, desc.is_written);
                    });
            }
            return;
        }
        bound_buffers.emplace_back(nullptr, 0, 0, desc.is_written);
        if (desc.is_written) {
            const u64 inv_sz = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                address, memory->ClampRangeSize(address, vsharp.GetSize()), true);
            texture_cache.InvalidateMemoryFromGPU(address, inv_sz);
        }
        needs_barrier |= runtime.IsGlobalAccessed(desc.is_written);
        return;
    }
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);
    const bool in_cue = (address >= cue_base && address < cue_end);
    const bool can_try_direct_read =
        !desc.is_written && !in_cue &&
        !VideoCore::DirectBuffers::IsTransientAuxCpuRing(address, 1ULL) &&
        (!desc.is_formatted || (n1_native_bufs && !texture_cache.IsMeta(address)));
    bool is_direct_buf = false;
    const VideoCore::Buffer* buffer = nullptr;
    u64 offset = 0;
    u64 size = vsharp.GetSize();
    const bool buf_audit = BbCp::Diagnostics::DcbStatsEnabled();
    if (in_cue && !desc.is_written && !desc.is_formatted && !HasPendingHleCopies()) [[likely]] {
        const u64 raw_sz = vsharp.GetSize();
        const u64 clamped_mem_size =
            (address + raw_sz <= cue_end) ? raw_sz : memory->ClampRangeSize(address, raw_sz);
        size = VideoCore::DirectBuffers::ClampTransientCueReadSize(address, clamped_mem_size);
        if (buf_audit) [[unlikely]] {
            BbCp::Diagnostics::NoteStageBBufAudit(2u, size);
        }
        std::tie(buffer, offset) = buffer_cache.ObtainBuffer(address, size, false, false);
    } else if (can_try_direct_read && !HasPendingHleCopies()) {
        std::tie(buffer, offset) = direct_buffers.TryResolveReadClamped(address, size);
        is_direct_buf = (buffer != nullptr);
        if (buf_audit && is_direct_buf) [[unlikely]] {
            BbCp::Diagnostics::NoteStageBBufAudit(3u, size);
        }
        if (!buffer) {
            const u64 clamped_mem_size = memory->ClampRangeSize(address, vsharp.GetSize());
            if (clamped_mem_size != vsharp.GetSize()) {
                LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}", vsharp.GetSize(),
                          clamped_mem_size, stage.pgm_hash);
            }
            size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(address, clamped_mem_size, false);
            if (buf_audit) [[unlikely]] {
                BbCp::Diagnostics::NoteStageBBufAudit(4u, size);
            }
            std::tie(buffer, offset) =
                buffer_cache.ObtainBuffer(address, size, false, desc.is_formatted);
        }
    } else {
        const u64 clamped_mem_size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (clamped_mem_size != vsharp.GetSize()) {
            LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}", vsharp.GetSize(),
                      clamped_mem_size, stage.pgm_hash);
        }
        size = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
            address, clamped_mem_size, desc.is_written);
        if (HasPendingHleCopies() && PendingHleCopiesConflict(address, size, desc.is_written)) {
            if (buf_audit) [[unlikely]] {
                BbCp::Diagnostics::NoteStageBBufAudit(7u, size);
            }
            FlushPendingHleCopies(*this);
        }
        if (desc.is_written) {
            if (n1_native_bufs && !VideoCore::GuestInPlace() &&
                !VideoCore::BufferCache::LayerActive()) {
                std::tie(buffer, offset) =
                    direct_buffers.TryResolveWrite(address, size, /*full_overwrite=*/false,
                                                   /*track_access=*/false, &texture_cache);
                if (buffer) {
                    buffer->uav_written = true;
                    is_direct_buf = true;
                    buffer_cache.NoteExternalGpuModified(address, size);
                }
            }
            if (!buffer) {
                direct_buffers.OnGpuWrite(address, size);
            }
        } else if (can_try_direct_read) {
            std::tie(buffer, offset) = direct_buffers.TryResolveReadClamped(address, size);
            is_direct_buf = (buffer != nullptr);
            if (buf_audit && is_direct_buf) [[unlikely]] {
                BbCp::Diagnostics::NoteStageBBufAudit(3u, size);
            }
        }
        if (!buffer) {
            if (buf_audit) [[unlikely]] {
                BbCp::Diagnostics::NoteStageBBufAudit(desc.is_written ? 6u : 5u, size);
            }
            std::tie(buffer, offset) =
                buffer_cache.ObtainBuffer(address, size, desc.is_written, desc.is_formatted);
        }
    }
    if (!desc.is_written && !is_direct_buf && InPlaceReads::Enabled()) {
        InPlaceReads::Note(address, size, scheduler.CurrentTick(), stage.pgm_hash, 0);
    }
    TraceShaderBinding(stage, address, size, desc.is_written, buffer_cache, buffer);
    // Bound at the storage alignment below; the shader adds the rest (PushData::buf_offsets).
    const u64 offset_aligned = Common::AlignDown(offset, alignment);
    const u64 adjust = offset - offset_aligned;
    if (adjust % 4 != 0) {
        LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                    stage.pgm_hash);
    }
    push_data.AddOffset(slot, adjust);
    // BB_LAYER_MEMORY: a huge binding may end at the end of its guest chunk's buffer.
    buffer_infos.emplace_back(buffer->Handle(), offset_aligned,
                              std::min<u64>(size + adjust, buffer->SizeBytes() - offset_aligned));
    const auto* precise = desc.is_written
                              ? buffer_cache.precise_writes
                              : (vsharp.GetStride() == 4 ? buffer_cache.precise_reads : nullptr);
    if (precise) {
        for (const auto& [p_addr, p_size] : *precise) {
            const VAddr p_from = std::max<VAddr>(address, p_addr);
            const VAddr p_to = std::min<VAddr>(address + size, p_addr + p_size);
            if (p_from >= p_to) {
                continue;
            }
            const u64 p_off = offset + (p_from - address);
            const u64 p_len = p_to - p_from;
            bound_buffers.emplace_back(buffer, p_off, p_len, desc.is_written);
            if (desc.is_written) {
                texture_cache.InvalidateMemoryFromGPU(p_from, p_len);
            }
            needs_barrier |= runtime.IsBufferAccessed(buffer, p_off, p_len, desc.is_written);
        }
        return;
    }
    if (desc.is_written) {
        // Raw storage-buffer writes can also make an aliased cached image stale.
        texture_cache.InvalidateMemoryFromGPU(address, size);
    }
    if (desc.is_written || !StageBFastBind() || VideoCore::BufferCache::LayerPagedActive() ||
        (!is_direct_buf && buffer != &buffer_cache.GetStreamBuffer()) ||
        (is_direct_buf && buffer->uav_written)) {
        bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
    }
}

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index) {
    BB_SECTION(BindBuffers);
    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }
    const u64 alignment = instance.StorageMinAlignment();
    const RingStage* ring_stage = nullptr;
    for (u32 i = 0; i < num_ring_stages; ++i) {
        if (ring_stages[i].info == &stage) {
            ring_stage = &ring_stages[i];
            break;
        }
    }
    const u32* const stage_flat = stage.FlatUserData().data();
    const VAddr stage_pgm_base = stage.ProgramBase();
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    static const bool any_shader_traced = std::getenv("BB_TRACE_SHADER") != nullptr;
    const bool fast_direct_cb =
        n1_native_bufs && StageBFastBind() && !FrameCapture::Active() &&
        !VideoCore::BufferCache::LayerPagedActive() && !HasPendingHleCopies() &&
        buffer_cache.precise_reads == nullptr && !any_shader_traced &&
        !BbCp::Diagnostics::DcbStatsEnabled();
    u32 fast_buf_hits = 0u;
    u32 ring_cursor = 0;
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        const RingBinding* ring = nullptr;
        if (ring_stage) {
            while (ring_cursor < ring_stage->count &&
                   ring_stage->bindings[ring_cursor].index < index) {
                ++ring_cursor;
            }
            if (ring_cursor < ring_stage->count &&
                ring_stage->bindings[ring_cursor].index == index) {
                const auto& candidate = ring_stage->bindings[ring_cursor++];
                if (candidate.offset < RingNotCopied) {
                    ring = &candidate;
                    if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                        BbCp::Diagnostics::NoteStageBBufAudit(0u, candidate.size);
                    }
                } else if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                    BbCp::Diagnostics::NoteStageBBufAudit(1u, candidate.size);
                }
            }
        }
        if (ring) {
            // Copied into the constant ring by the GPU command thread (read-only).
            if (!desc.IsSpecial()) {
                if (ring->size == 864 && gbuffer_draw && !camera_motion->PassHasCamera() &&
                    camera_motion->WantsPassCamera()) {
                    if (ring->address != 0 && !buffer_cache.IsConstRamRange(ring->address, 864) &&
                        memory->ClampRangeSize(ring->address, 864) == 864) {
                        camera_motion->OnConstants(reinterpret_cast<const float*>(ring->address));
                    } else {
                        const u8* ring_data =
                            ring->ring == 0 ? constant_ring->Data(ring->offset)
                                            : worker_rings[ring->ring - 1]->Data(ring->offset);
                        camera_motion->OnConstants(reinterpret_cast<const float*>(ring_data));
                    }
                } else if (ring->size == 864 && offscreen_gbuf_draw && portrait_studio &&
                           portrait_studio->NeedsChrMakeCameraConstants()) {
                    if (ring->address != 0 && !buffer_cache.IsConstRamRange(ring->address, 864) &&
                        memory->ClampRangeSize(ring->address, 864) == 864) {
                        portrait_studio->OnChrMakeCameraConstants(
                            reinterpret_cast<const float*>(ring->address));
                    } else {
                        const u8* ring_data =
                            ring->ring == 0 ? constant_ring->Data(ring->offset)
                                            : worker_rings[ring->ring - 1]->Data(ring->offset);
                        portrait_studio->OnChrMakeCameraConstants(
                            reinterpret_cast<const float*>(ring_data));
                    }
                }
                push_data.AddOffset(binding.buffer, 0);
            }
            buffer_infos.emplace_back(RingHandle(ring->ring), ring->offset, ring->size);
        } else if (desc.IsSpecial()) {
            BindSpecialBuffer(desc, stage, binding.buffer, alignment);
        } else {
            const auto vsharp = prepared ? prepared->buffer_sharps[index]
                                         : desc.GetSharpDirect(stage_flat, stage_pgm_base);
            bool bound_fast_direct = false;
            if (fast_direct_cb && !desc.is_written && !desc.is_formatted) {
                const VAddr address = vsharp.base_address;
                const u64 raw_sz = vsharp.GetSize();
                if (address != 0u && raw_sz != 0u) {
                    u64 direct_sz = raw_sz;
                    VkBuffer direct_vk = VK_NULL_HANDLE;
                    u64 direct_off = 0ULL;
                    if (direct_buffers.TryResolveFastReadInline(
                            address, direct_sz, direct_vk, direct_off)) [[likely]] {
                        ++fast_buf_hits;
                        if (raw_sz == 864u) [[unlikely]] {
                            if (gbuffer_draw && !camera_motion->PassHasCamera() &&
                                camera_motion->WantsPassCamera() &&
                                memory->ClampRangeSize(address, 864u) == 864u) {
                                camera_motion->OnConstants(
                                    reinterpret_cast<const float*>(address));
                            } else if (offscreen_gbuf_draw && portrait_studio &&
                                       portrait_studio->NeedsChrMakeCameraConstants() &&
                                       memory->ClampRangeSize(address, 864u) == 864u) {
                                portrait_studio->OnChrMakeCameraConstants(
                                    reinterpret_cast<const float*>(address));
                            }
                        }
                        const u64 offset_aligned = Common::AlignDown(direct_off, alignment);
                        const u64 adjust = direct_off - offset_aligned;
                        push_data.AddOffset(binding.buffer, adjust);
                        buffer_infos.emplace_back(direct_vk, offset_aligned, direct_sz + adjust);
                        bound_fast_direct = true;
                    }
                }
            }
            if (!bound_fast_direct) {
                BindGuestBuffer(desc, vsharp, stage, binding.buffer, push_data, alignment);
            }
        }
        set_writes[write_index++] = vk::WriteDescriptorSet{
            .dstBinding = binding.unified++,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buffer_infos.back(),
        };
        ++binding.buffer;
    }
    if (fast_buf_hits != 0u) {
        BbStats::native_buf_hits.store(
            BbStats::native_buf_hits.load(std::memory_order_relaxed) + fast_buf_hits,
            std::memory_order_relaxed);
    }
}

} // namespace Vulkan
