// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-4A (v1.3.9-beta): SPIR-V validation & Live RTX GPU end-to-end self-test for
// NVIDIA DLSS 3.5 / 4 Ray Reconstruction (`libbbport_dlss.so` ABI 3 + `libnvidia-ngx-dlssd.so`).
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "bbgpu/shaders/dlss_rr_guide_prep_comp.h"
#include "render/scheduler.h"
#include "textures/image.h"
#include "upscale/vk_dlss.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static bool ValidateSpirv(const char* name, const u32* words, size_t byte_len) {
    assert(words != nullptr && byte_len >= 20u && (byte_len % 4u) == 0u);
    assert(words[0] == 0x07230203u);
    const size_t wc = byte_len / 4u;
    size_t i = 5u;
    u32 image_fetch_cnt = 0u;
    while (i < wc) {
        const u32 inst = words[i];
        const u32 op = inst & 0xFFFFu;
        const u32 cnt = inst >> 16u;
        assert(cnt >= 1u && i + cnt <= wc);
        if (op == 95u) {
            ++image_fetch_cnt;
        }
        i += cnt;
    }
    if (image_fetch_cnt != 0u) {
        std::fprintf(stderr, "[dlss-rr-test] FAIL: %s contains %u OpImageFetch!\n", name,
                     image_fetch_cnt);
        return false;
    }
    const auto tmp = std::filesystem::temp_directory_path() / (std::string{"bb_"} + name + ".spv");
    {
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(byte_len));
    }
    const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (rc != 0) {
        std::fprintf(stderr, "[dlss-rr-test] FAIL: spirv-val failed for %s (rc=%d)\n", name, rc);
        return false;
    }
    std::printf("[dlss-rr-test] SPIR-V %s (%zu B, 0 OpImageFetch): PASS\n", name, byte_len);
    return true;
}

int main() {
    assert(ValidateSpirv("dlss_rr_guide_prep", DLSS_RR_GUIDE_PREP_COMP,
                         sizeof(DLSS_RR_GUIDE_PREP_COMP)));

    Instance instance(/*enable_validation=*/false, /*dump_command_buffers=*/false);
    Dlss* dlss = Dlss::Get();
    if (!dlss || !dlss->Available() || !dlss->RrAvailable()) {
        std::printf("[dlss-rr-test] SKIP: DLSS-RR unavailable (%s)\n",
                    dlss ? dlss->RrProblem().c_str() : "no bridge");
        return 0;
    }

    Scheduler scheduler(instance);
    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    d.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());
    const vk::Device dev = instance.GetDevice();
    const VmaAllocator alloc = instance.GetAllocator();
    constexpr u32 kW = 256u;
    constexpr u32 kH = 256u;

    auto make_img = [&](vk::Format fmt, vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                        VideoCore::HostImage& img, vk::UniqueImageView& view) -> Dlss::Resource {
        img = VideoCore::HostImage(dev, alloc);
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = fmt,
            .extent = {kW, kH, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = dev.createImageViewUnique(
                      {
                          .image = vk::Image(img),
                          .viewType = vk::ImageViewType::e2D,
                          .format = fmt,
                          .subresourceRange = {aspect, 0u, 1u, 0u, 1u},
                      },
                      nullptr, d)
                   .value;
        return {vk::Image(img), *view, fmt, aspect, kW, kH};
    };

    const auto rw_usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                          vk::ImageUsageFlagBits::eTransferDst |
                          vk::ImageUsageFlagBits::eTransferSrc;
    VideoCore::HostImage img_col, img_dep, img_mv, img_da, img_sa, img_nr, img_hd, img_out;
    vk::UniqueImageView v_col, v_dep, v_mv, v_da, v_sa, v_nr, v_hd, v_out;

    const auto r_col = make_img(vk::Format::eR16G16B16A16Sfloat, rw_usage,
                                vk::ImageAspectFlagBits::eColor, img_col, v_col);
    const auto r_dep = make_img(
        vk::Format::eD32Sfloat,
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eDepthStencilAttachment |
            vk::ImageUsageFlagBits::eTransferDst,
        vk::ImageAspectFlagBits::eDepth, img_dep, v_dep);
    const auto r_mv = make_img(vk::Format::eR16G16Sfloat, rw_usage,
                               vk::ImageAspectFlagBits::eColor, img_mv, v_mv);
    const auto r_da = make_img(vk::Format::eA2B10G10R10UnormPack32, rw_usage,
                               vk::ImageAspectFlagBits::eColor, img_da, v_da);
    const auto r_sa = make_img(vk::Format::eA2B10G10R10UnormPack32, rw_usage,
                               vk::ImageAspectFlagBits::eColor, img_sa, v_sa);
    const auto r_nr = make_img(vk::Format::eR16G16B16A16Sfloat, rw_usage,
                               vk::ImageAspectFlagBits::eColor, img_nr, v_nr);
    const auto r_hd = make_img(vk::Format::eR16Sfloat, rw_usage,
                               vk::ImageAspectFlagBits::eColor, img_hd, v_hd);
    const auto r_out = make_img(vk::Format::eR16G16B16A16Sfloat, rw_usage,
                                vk::ImageAspectFlagBits::eColor, img_out, v_out);

    // Clear all inputs to clean finite values and transition into eGeneral before DLSS-RR eval.
    scheduler.Record([&](vk::CommandBuffer cmd) {
        auto bar = [&](vk::Image im, vk::ImageAspectFlags asp, vk::ImageLayout old_l,
                       vk::ImageLayout new_l, vk::PipelineStageFlags2 dst_s,
                       vk::AccessFlags2 dst_a) {
            const vk::ImageMemoryBarrier2 b{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = dst_s,
                .dstAccessMask = dst_a,
                .oldLayout = old_l,
                .newLayout = new_l,
                .image = im,
                .subresourceRange = {asp, 0u, 1u, 0u, 1u},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b}, d);
        };
        const vk::ImageSubresourceRange cr{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageSubresourceRange dr{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u};
        for (vk::Image im : {r_col.image, r_mv.image, r_da.image, r_sa.image, r_nr.image,
                             r_hd.image, r_out.image}) {
            bar(im, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer,
                vk::AccessFlagBits2::eTransferWrite);
        }
        bar(r_dep.image, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eUndefined,
            vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite);

        cmd.clearColorImage(r_col.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.25f, 0.20f, 0.15f, 1.0f}},
                            cr, d);
        cmd.clearColorImage(r_mv.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}}, cr,
                            d);
        cmd.clearColorImage(r_da.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.5f, 0.5f, 0.5f, 1.0f}}, cr,
                            d);
        cmd.clearColorImage(r_sa.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.04f, 0.04f, 0.04f, 1.0f}},
                            cr, d);
        cmd.clearColorImage(r_nr.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.0f, 1.0f, 0.0f, 0.35f}}, cr,
                            d);
        cmd.clearColorImage(r_hd.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{4.0f, 0.0f, 0.0f, 0.0f}}, cr,
                            d);
        cmd.clearColorImage(r_out.image, vk::ImageLayout::eTransferDstOptimal,
                            vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}}, cr,
                            d);
        cmd.clearDepthStencilImage(r_dep.image, vk::ImageLayout::eTransferDstOptimal,
                                   vk::ClearDepthStencilValue{0.5f, 0u}, dr, d);

        for (vk::Image im : {r_col.image, r_mv.image, r_da.image, r_sa.image, r_nr.image,
                             r_hd.image, r_out.image}) {
            bar(im, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        }
        bar(r_dep.image, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eShaderRead);
    });

    const Dlss::RrFeatureDesc desc{kW, kH, kW, kH, /*quality=DLAA*/ 0, /*hdr=*/true,
                                   /*preset=Auto*/ 0, /*roughness_packed=*/true};
    const vk::CommandBuffer cmd = scheduler.CommandBuffer();
    const bool created = dlss->CreateRrFeature(cmd, desc);
    assert(created && "CreateRrFeature failed");

    Dlss::RrFrame frame{};
    frame.color = r_col;
    frame.depth = r_dep;
    frame.motion = r_mv;
    frame.diffuse_albedo = r_da;
    frame.specular_albedo = r_sa;
    frame.normals = r_nr;
    frame.specular_hit_distance = r_hd;
    frame.output = r_out;
    frame.reset = true;
    frame.frame_ms = 16.6f;
    frame.has_matrices = true;
    frame.world_to_view = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    frame.view_to_clip = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, -0.1f, 0};

    const bool evaluated = dlss->EvaluateRr(cmd, frame);
    assert(evaluated && "EvaluateRr failed");
    scheduler.Finish();

    // Verify 2nd frame (non-reset temporal accumulation path)
    const vk::CommandBuffer cmd2 = scheduler.CommandBuffer();
    frame.reset = false;
    const bool evaluated2 = dlss->EvaluateRr(cmd2, frame);
    assert(evaluated2 && "EvaluateRr frame 2 failed");
    scheduler.Finish();

    dlss->ReleaseRrFeature();
    dlss->Shutdown();
    std::printf("[dlss-rr-test] Live RTX GPU DLSS-RR Create + 2-Frame Evaluate + Release: PASS!\n");
    return 0;
}
