// SPDX-License-Identifier: GPL-2.0-or-later
// Run the production TAA shader on synthetic inputs, including undefined/invalid history.
#include <cassert>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <fstream>
#include <vector>
#include "vulkan/instance.h"
#include "render/scheduler.h"
#include "test_vk_image.h"
#include "bbgpu/shaders/taa_comp.h"
#include "bbgpu/shaders/taa_sharpen_comp.h"
#include <vk_mem_alloc.h>

int main(int argc, char** argv) {
    using namespace Vulkan;
    Instance instance(0, false);
    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    d.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    d.init(instance.GetInstance()); d.init(instance.GetDevice());
    const auto device = instance.GetDevice();
    Scheduler scheduler(instance);
    // Odd dimensions and a pixel beyond 2000 exercise bounds and subpixel precision.
    constexpr u32 W = 2049, H = 7, N = W * H, X = 2010, center = 3 * W + X;
    std::array<TestImage, 8> images;
    std::array<vk::UniqueImageView, 8> views;
    for (u32 i = 0; i < images.size(); ++i) {
        const auto format = i != 4 && i != 6 ? vk::Format::eR32G32B32A32Sfloat
                                  : vk::Format::eR16G16B16A16Sfloat;
        images[i] = TestImage(device, instance.GetAllocator());
        images[i].Create({.imageType = vk::ImageType::e2D, .format = format,
            .extent = {W,H,1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst});
        views[i] = device.createImageViewUnique({.image = vk::Image(images[i]),
            .viewType = vk::ImageViewType::e2D, .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor,0,1,0,1}},nullptr,d).value;
    }
    std::array<vk::DescriptorSetLayoutBinding,8> bindings{};
    for (u32 i = 0; i < bindings.size(); ++i) {
        const bool is_sampler = (i < 4 || i == 7);
        bindings[i] = {.binding=i,
            .descriptorType=is_sampler ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage,
            .descriptorCount=1,.stageFlags=vk::ShaderStageFlagBits::eCompute};
    }
    auto descriptors = device.createDescriptorSetLayoutUnique({
        .flags=vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount=u32(bindings.size()),.pBindings=bindings.data()},nullptr,d).value;
    const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute,0,64};
    auto layout = device.createPipelineLayoutUnique({.setLayoutCount=1,.pSetLayouts=&*descriptors,
        .pushConstantRangeCount=1,.pPushConstantRanges=&push},nullptr,d).value;
    std::vector<u32> override_code;
    if (argc > 1) {
        std::ifstream source(argv[1],std::ios::binary|std::ios::ate);
        const auto bytes=source.tellg();
        assert(source && bytes>0 && bytes%4==0);
        override_code.resize(size_t(bytes)/4);
        source.seekg(0); source.read(reinterpret_cast<char*>(override_code.data()),bytes);
        assert(source);
    }
    auto module = device.createShaderModuleUnique({
        .codeSize=override_code.empty() ? sizeof(TAA_COMP) : override_code.size()*4,
        .pCode=override_code.empty() ? TAA_COMP : override_code.data()},nullptr,d).value;
    auto pipeline = device.createComputePipelineUnique({}, {
        .stage={.stage=vk::ShaderStageFlagBits::eCompute,.module=*module,.pName="main"},
        .layout=*layout},nullptr,d).value;
    auto sampler = device.createSamplerUnique({.magFilter=vk::Filter::eNearest,
        .minFilter=vk::Filter::eNearest,.mipmapMode=vk::SamplerMipmapMode::eNearest,
        .addressModeU=vk::SamplerAddressMode::eClampToEdge,
        .addressModeV=vk::SamplerAddressMode::eClampToEdge,
        .addressModeW=vk::SamplerAddressMode::eClampToEdge},nullptr,d).value;
    VkBuffer staging{}; VmaAllocation allocation{}; VmaAllocationInfo ai{};
    const VkBufferCreateInfo bi{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size=N*16*5, .usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo ac{.flags=VMA_ALLOCATION_CREATE_MAPPED_BIT |
        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, .usage=VMA_MEMORY_USAGE_AUTO,
        .requiredFlags=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    assert(vmaCreateBuffer(instance.GetAllocator(),&bi,&ac,&staging,&allocation,&ai)==VK_SUCCESS);
    const auto barrier = [&](vk::CommandBuffer cmd, vk::PipelineStageFlags2 source,
                             vk::AccessFlags2 source_access, vk::PipelineStageFlags2 dest,
                             vk::AccessFlags2 dest_access) {
        const vk::MemoryBarrier2 b{.srcStageMask=source,.srcAccessMask=source_access,
            .dstStageMask=dest,.dstAccessMask=dest_access};
        cmd.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&b},d);
    };
    const auto half = [](u16 v) {
        const int exponent=(v>>10)&31;
        const float mantissa=float(v&1023);
        return (v&0x8000 ? -1.f : 1.f)*
            (exponent==0 ? std::ldexp(mantissa,-24) : std::ldexp(1.f+mantissa/1024.f,exponent-15));
    };
    const auto run = [&](const char* label, u32 reset, float history, float history_depth,
                         float motion, float high, float expected, bool poison=false,
                         float scene_depth=0.5f, float z_translation=0.f,
                         float jitter_x=0.f, bool edge=false, float depth_slope=0.f,
                         bool thin_edge=false, bool history_edge=false,
                         bool thin_history=false, bool history_stripe=false,
                         float reactive_val=0.f, bool use_reactive=false) {
        auto* pixels = static_cast<float*>(ai.pMappedData);
        for (u32 image = 0; image < 5; ++image) {
            for (u32 p = 0; p < N; ++p) {
                float* c=pixels+image*N*4+p*4;
                if (image == 4) {
                    c[0]=c[1]=c[2]=c[3]=(p==center ? reactive_val : 0.f);
                    continue;
                }
                c[0]=c[1]=c[2]=image==0 ? (p==center ? 0.25f : high) :
                    image==1 ? scene_depth : image==2 ? 0.f : history;
                c[3]=image==3 ? history_depth : 1.f;
                if (image==2) c[0]=motion;
                if (image==1) c[0]=std::clamp(scene_depth+(int(p%W)-int(X))*depth_slope,0.f,1.f);
                if (image==1 && thin_edge && p%W==X-1) c[0]=0.99f;
                if (image==3 && poison) c[0]=c[1]=c[2]=std::numeric_limits<float>::quiet_NaN();
                // A tap of another surface (behind this one) must not blend in.
                if (image==3 && edge && p%W==X+1) c[3]=0.75f;
                // A one-pixel line in front in the history only (missed by this jitter phase).
                if (image==3 && thin_history && p%W!=X) c[3]=scene_depth;
                if (image==3 && history_edge && p%W!=X) c[0]=c[1]=c[2]=0.25f;
                // 2px bright stripe [0.25, history, history, 0.25] centered across X, X+1.
                if (image==3 && history_stripe && (p%W!=X && p%W!=X+1)) c[0]=c[1]=c[2]=0.25f;
            }
        }
        // A dark neighbor and a bright neighbor make history clipping measurable.
        pixels[(center-1)*4]=pixels[(center-1)*4+1]=pixels[(center-1)*4+2]=0.f;
        const auto cmd=scheduler.CommandBuffer();
        std::array<vk::ImageMemoryBarrier2,8> transitions{};
        for (u32 i=0;i<8;++i) {
            transitions[i]={.srcStageMask=vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask=vk::AccessFlagBits2::eNone,.dstStageMask=vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask=vk::AccessFlagBits2::eMemoryRead|vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout=vk::ImageLayout::eUndefined,.newLayout=vk::ImageLayout::eGeneral,
                .image=vk::Image(images[i]),.subresourceRange={vk::ImageAspectFlagBits::eColor,0,1,0,1}};
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount=8,.pImageMemoryBarriers=transitions.data()},d);
        for (u32 i=0;i<4;++i) {
            const vk::BufferImageCopy region{.bufferOffset=i*N*16,
                .imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},.imageExtent={W,H,1}};
            cmd.copyBufferToImage(staging,vk::Image(images[i]),vk::ImageLayout::eGeneral,region,d);
        }
        {
            const vk::BufferImageCopy rreg{.bufferOffset=4*N*16,
                .imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},.imageExtent={W,H,1}};
            cmd.copyBufferToImage(staging,vk::Image(images[7]),vk::ImageLayout::eGeneral,rreg,d);
        }
        barrier(cmd,vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eComputeShader,vk::AccessFlagBits2::eShaderRead);
        std::array<vk::DescriptorImageInfo,8> infos{};
        std::array<vk::WriteDescriptorSet,8> writes{};
        for (u32 i=0;i<8;++i) {
            const bool is_sampler = (i < 4 || i == 7);
            infos[i]={.sampler=is_sampler ? *sampler : vk::Sampler{}, .imageView=*views[i],
                .imageLayout=vk::ImageLayout::eGeneral};
            writes[i]={.dstBinding=i,.descriptorCount=1,.descriptorType=bindings[i].descriptorType,
                .pImageInfo=&infos[i]};
        }
        struct Params {
            float x,y;u32 reset,pad;
            std::array<float,4> proj,prev_proj,previous_z;
        } params{jitter_x,0,reset,use_reactive ? (1u << 16) : 0u,{1,1,1,-0.05f},{1,1,1,-0.05f},
                 {0,0,1,z_translation}};
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute,*pipeline,d);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,*layout,0,writes,d);
        cmd.pushConstants(*layout,vk::ShaderStageFlagBits::eCompute,0,sizeof(params),&params,d);
        cmd.dispatch((W+7)/8,(H+7)/8,1,d);
        barrier(cmd,vk::PipelineStageFlagBits2::eComputeShader,vk::AccessFlagBits2::eShaderWrite,
                vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferRead);
        for (u32 i=4;i<6;++i) {
            const vk::BufferImageCopy region{.bufferOffset=(i-4)*16,
                .imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},
                .imageOffset={s32(X),3,0},.imageExtent={1,1,1}};
            cmd.copyImageToBuffer(vk::Image(images[i]),vk::ImageLayout::eGeneral,staging,region,d);
        }
        barrier(cmd,vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost,vk::AccessFlagBits2::eHostRead);
        scheduler.Finish();
        const auto* result=static_cast<u16*>(ai.pMappedData);
        if (std::abs(half(result[0])-expected)>=0.001f) {
            std::fprintf(stderr,"TAA regression: %s: actual %.6f, expected %.6f\n",
                         label,half(result[0]),expected);
            std::fflush(stdout);
        }
        assert(std::abs(half(result[0])-expected)<0.001f);
        const auto* next=reinterpret_cast<const float*>(static_cast<const char*>(ai.pMappedData)+16);
        assert(half(result[3])==1.f &&
               std::abs(next[3]-(thin_edge ? 0.99f : scene_depth+jitter_x*depth_slope))<1e-7f);
        assert(std::abs(next[0]-expected)<0.001f);
        std::printf("TAA shader: %s PASS (%.3f)\n",label,half(result[0]));
    };
    const auto tm_blend = [](float cur, float hist, float w) {
        const float ct = cur / (1.0f + cur);
        const float ht = hist / (1.0f + hist);
        const float m = ct * (1.0f - w) + ht * w;
        return m / std::max(1.0f - m, 1e-4f);
    };
    const float exp_stat = tm_blend(0.25f, 0.75f, 0.92f);
    const float exp_move = tm_blend(0.25f, 0.75f, 0.74f);
    const float exp_clip = tm_blend(0.25f, 0.30f, 0.92f);
    const float w_half_edge = (0.92f - 0.18f * (0.5f / 3.0f) - 0.06f * 0.5f) * 0.5f;
    const float exp_edge = tm_blend(0.25f, 0.75f, w_half_edge);
    const float w_half_full = 0.92f - 0.18f * (0.5f / 3.0f) - 0.06f * 0.5f;
    // Catmull-Rom at fx=0.5 on [0.25, 0.75, 0.75, 0.25] sharpens to 0.8125 (vs bilinear 0.75).
    const float exp_cr_stripe = tm_blend(0.25f, 0.8125f, w_half_full);

    run("reset ignores poisoned history",1,0.75f,0.5f,0,1,0.25f,true);
    run("reset unjitters current color",1,0.75f,0.5f,0,1,0.625f,true,0.5f,0,0.5f);
    run("temporal accumulation",0,0.75f,0.5f,0,1,exp_stat);
    run("motion reduces persistence",0,0.75f,0.5f,4,1,exp_move);
    run("neighborhood clipping",0,1,0.5f,0,0.3f,exp_clip);
    // Foreground history over this surface without motion (an object that moved away, or a
    // thin one this jitter phase missed) is kept but clipped to the current neighbourhood.
    run("static disocclusion is clipped",0,0.75f,0.25f,0,0.3f,exp_clip);
    run("moving disocclusion is rejected",0,0.75f,0.25f,2,1,0.25f);
    run("out-of-frame motion",0,0.75f,0.5f,50,1,0.25f);
    run("invalid history",0,0.75f,0.5f,0,1,0.25f,true);
    run("far depth retains full precision",0,0.75f,0.99998f,0,1,exp_stat,false,0.99998f);
    run("far unrelated surface rejected",0,0.75f,0.9998f,2,1,0.25f,false,0.99998f);
    run("camera translation preserves history",0,0.75f,0.75f,0,1,exp_stat,false,0.5f,0.1f);
    run("bilinear edge keeps matching tap",0,0.75f,0.5f,0.5f,1,exp_edge,false,0.5f,0,0,true);
    run("catmull-rom sharpens subpixel stripe",0,0.75f,0.5f,0.5f,1,exp_cr_stripe,
        false,0.5f,0,0,false,0,false,false,false,true);
    run("sky retains history",0,0.75f,1.f,0,1,exp_stat,false,1.f);
    run("sky rejects geometry",0,0.75f,0.99998f,0,1,0.25f,false,1.f);
    // Unfiltered raw_current=0.25 stays crisp under +/-0.4 jitter instead of bilinear-blurring to 0.55.
    run("sloping depth positive jitter",0,0.75f,0.99036f,0,1,exp_stat,
        false,0.99f,0,0.4f,false,0.0009f);
    run("sloping depth negative jitter",0,0.75f,0.98964f,0,1,exp_stat,
        false,0.99f,0,-0.4f,false,0.0009f);
    run("thin foreground retains history",0,0.75f,0.99f,0,1,exp_stat,
        false,1.f,0,0,false,0,true);
    run("thin line missed by this frame keeps history",0,0.75f,0.25f,0,1,exp_stat,
        false,0.5f,0,0,false,0,false,false,true);
    run("tiny motion at large pixel coordinate",0,0.75f,0.5f,-0.00003f,1,exp_stat,
        false,0.5f,0,0,false,0,false,true);
    // Step 9a: reactive mask sheds history on static particles/sparks while leaving non-reactive pixels untouched.
    const float exp_reactive = tm_blend(0.25f, 0.75f, 0.92f * (1.0f - 0.85f * 0.9f));
    run("reactive mask off ignores mask tex",0,0.75f,0.5f,0,1,exp_stat,
        false,0.5f,0,0,false,0,false,false,false,false,0.9f,false);
    run("reactive mask zero keeps persistence",0,0.75f,0.5f,0,1,exp_stat,
        false,0.5f,0,0,false,0,false,false,false,false,0.0f,true);
    run("reactive mask sheds VFX spark ghosting",0,0.75f,0.5f,0,1,exp_reactive,
        false,0.5f,0,0,false,0,false,false,false,false,0.9f,true);
    std::array<vk::DescriptorSetLayoutBinding,2> sharpen_bindings{};
    for (u32 i=0;i<2;++i) sharpen_bindings[i]={.binding=i,
        .descriptorType=vk::DescriptorType::eStorageImage,.descriptorCount=1,
        .stageFlags=vk::ShaderStageFlagBits::eCompute};
    auto sharpen_desc=device.createDescriptorSetLayoutUnique({
        .flags=vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount=2,.pBindings=sharpen_bindings.data()},nullptr,d).value;
    const vk::PushConstantRange sharpen_push{vk::ShaderStageFlagBits::eCompute,0,4};
    auto sharpen_layout=device.createPipelineLayoutUnique({.setLayoutCount=1,.pSetLayouts=&*sharpen_desc,
        .pushConstantRangeCount=1,.pPushConstantRanges=&sharpen_push},nullptr,d).value;
    auto sharpen_module=device.createShaderModuleUnique({.codeSize=sizeof(TAA_SHARPEN_COMP),
        .pCode=TAA_SHARPEN_COMP},nullptr,d).value;
    auto sharpen_pipeline=device.createComputePipelineUnique({}, {
        .stage={.stage=vk::ShaderStageFlagBits::eCompute,.module=*sharpen_module,.pName="main"},
        .layout=*sharpen_layout},nullptr,d).value;
    const auto sharpen=[&](const char* label,float strength,float scale,bool flat) {
        auto* input=static_cast<float*>(ai.pMappedData);
        for (u32 p=0;p<N;++p) {
            for (u32 c=0;c<3;++c) input[p*4+c]=(p==center && !flat ? 0.55f : 0.5f)*scale;
            input[p*4+3]=0.99998f;
        }
        const auto cmd=scheduler.CommandBuffer();
        barrier(cmd,vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eMemoryRead|vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite);
        const vk::BufferImageCopy upload{.imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},
            .imageExtent={W,H,1}};
        cmd.copyBufferToImage(staging,vk::Image(images[5]),vk::ImageLayout::eGeneral,upload,d);
        barrier(cmd,vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eComputeShader,
                vk::AccessFlagBits2::eShaderStorageRead|vk::AccessFlagBits2::eShaderStorageWrite);
        const std::array<vk::DescriptorImageInfo,2> si{{
            {.imageView=*views[5],.imageLayout=vk::ImageLayout::eGeneral},
            {.imageView=*views[4],.imageLayout=vk::ImageLayout::eGeneral}}};
        std::array<vk::WriteDescriptorSet,2> sw{};
        for (u32 i=0;i<2;++i) sw[i]={.dstBinding=i,.descriptorCount=1,
            .descriptorType=vk::DescriptorType::eStorageImage,.pImageInfo=&si[i]};
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute,*sharpen_pipeline,d);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,*sharpen_layout,0,sw,d);
        cmd.pushConstants(*sharpen_layout,vk::ShaderStageFlagBits::eCompute,0,4,&strength,d);
        cmd.dispatch((W+7)/8,(H+7)/8,1,d);
        barrier(cmd,vk::PipelineStageFlagBits2::eComputeShader,
                vk::AccessFlagBits2::eShaderStorageRead|vk::AccessFlagBits2::eShaderStorageWrite,
                vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferRead);
        const vk::BufferImageCopy history_copy{.bufferOffset=N*16,
            .imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},.imageExtent={W,H,1}};
        cmd.copyImageToBuffer(vk::Image(images[5]),vk::ImageLayout::eGeneral,staging,history_copy,d);
        const vk::BufferImageCopy output_copy{.bufferOffset=N*32,
            .imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},.imageExtent={W,H,1}};
        cmd.copyImageToBuffer(vk::Image(images[4]),vk::ImageLayout::eGeneral,staging,output_copy,d);
        barrier(cmd,vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost,vk::AccessFlagBits2::eHostRead);
        scheduler.Finish();
        const auto* bytes=static_cast<const char*>(ai.pMappedData);
        assert(!std::memcmp(bytes,bytes+N*16,N*16)); // Color and depth history remain exact.
        const auto* output=reinterpret_cast<const u16*>(bytes+N*32);
        for (u32 p=0;p<N;++p) {
            for (u32 c=0;c<3;++c) {
                const float value=half(output[p*4+c]);
                assert(std::isfinite(value) && value>=0 && value<=std::max(1.f,scale));
                if (flat || strength<=0) {
                    if (std::abs(value-input[p*4+c])>=0.003f)
                        std::fprintf(stderr,"RCAS %s pixel %u: %.6f expected %.6f\n",label,p,value,input[p*4+c]);
                    assert(std::abs(value-input[p*4+c])<0.003f);
                }
            }
            assert(half(output[p*4+3])==1.f);
        }
        const float value=half(output[center*4]);
        if (!flat && strength>0 && scale==1) assert(value>input[center*4]+0.002f);
        std::printf("TAA RCAS: %s PASS (%.4f), history unchanged\n",label,value);
        return value;
    };
    sharpen("zero bypass",0,1,false);
    sharpen("lower limit",-1,1,false);
    const float middle=sharpen("half strength",0.5f,1,false);
    const float maximum=sharpen("full strength",1,1,false);
    assert(maximum>middle);
    assert(sharpen("above one (extra pass for FSR)",2,1,false)>maximum);
    sharpen("flat gray",1,1,true);
    sharpen("flat black",1,0,true);
    sharpen("flat HDR",1,8,true);
    sharpen("HDR detail",1,8,false);
    vmaDestroyBuffer(instance.GetAllocator(),staging,allocation);

    // ---- Step 6b: TAAU 2x Temporal Upsampling GPU verification (32x16 -> 64x32) ----
    {
        constexpr u32 SW = 32, SH = 16, SN = SW * SH;
        constexpr u32 OW = 64, OH = 32, ON = OW * OH;
        std::array<TestImage, 7> u_img;
        std::array<vk::UniqueImageView, 7> u_view;
        for (u32 i = 0; i < u_img.size(); ++i) {
            const bool is_src = (i < 3); // color, depth, motion at render size (SW x SH)
            const u32 iw = is_src ? SW : OW;
            const u32 ih = is_src ? SH : OH;
            const auto fmt = (i != 4 && i != 6) ? vk::Format::eR32G32B32A32Sfloat
                                                : vk::Format::eR16G16B16A16Sfloat;
            u_img[i] = TestImage(device, instance.GetAllocator());
            u_img[i].Create({.imageType = vk::ImageType::e2D, .format = fmt,
                .extent = {iw, ih, 1}, .mipLevels = 1, .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                         vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst});
            u_view[i] = device.createImageViewUnique({.image = vk::Image(u_img[i]),
                .viewType = vk::ImageViewType::e2D, .format = fmt,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}, nullptr, d).value;
        }
        VkBuffer u_staging{}; VmaAllocation u_alloc{}; VmaAllocationInfo u_ai{};
        const VkBufferCreateInfo ubi{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = ON * 16 * 5,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        assert(vmaCreateBuffer(instance.GetAllocator(), &ubi, &ac, &u_staging, &u_alloc, &u_ai) == VK_SUCCESS);

        auto run_taau = [&](const std::vector<float>& src_col, const std::vector<float>& src_dep,
                            const std::vector<float>& src_mot, const std::vector<float>& hist_in,
                            float jx, float jy, u32 reset_flag,
                            std::vector<float>& out_hist, std::vector<float>& out_rgb) {
            auto* dst = static_cast<float*>(u_ai.pMappedData);
            std::memcpy(dst, src_col.data(), SN * 16);
            std::memcpy(dst + ON * 4, src_dep.data(), SN * 16);
            std::memcpy(dst + ON * 8, src_mot.data(), SN * 16);
            std::memcpy(dst + ON * 12, hist_in.data(), ON * 16);

            const auto cmd = scheduler.CommandBuffer();
            for (u32 i = 0; i < 7; ++i) {
                const vk::ImageMemoryBarrier2 tb{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer | vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(u_img[i]),
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &tb}, d);
            }
            for (u32 i = 0; i < 4; ++i) {
                const u32 iw = i < 3 ? SW : OW;
                const u32 ih = i < 3 ? SH : OH;
                const vk::BufferImageCopy cp{.bufferOffset = u64(i) * ON * 16,
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                    .imageExtent = {iw, ih, 1}};
                cmd.copyBufferToImage(u_staging, vk::Image(u_img[i]), vk::ImageLayout::eGeneral, cp, d);
            }
            barrier(cmd, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead);
            std::array<vk::DescriptorImageInfo, 8> u_infos{};
            std::array<vk::WriteDescriptorSet, 8> u_writes{};
            for (u32 i = 0; i < 8; ++i) {
                const bool is_sampler = (i < 4 || i == 7);
                const u32 view_idx = (i == 7) ? 0u : i;
                u_infos[i] = {.sampler = is_sampler ? *sampler : vk::Sampler{},
                    .imageView = *u_view[view_idx], .imageLayout = vk::ImageLayout::eGeneral};
                u_writes[i] = {.dstBinding = i, .descriptorCount = 1,
                    .descriptorType = is_sampler ? vk::DescriptorType::eCombinedImageSampler
                                                 : vk::DescriptorType::eStorageImage,
                    .pImageInfo = &u_infos[i]};
            }
            struct {
                float jitter[2];
                u32 reset, pad;
                float proj[4], prev_proj[4], previous_z[4];
            } p{{jx, jy}, reset_flag, 0u, {1, 1, 1, -0.05f}, {1, 1, 1, -0.05f}, {0, 0, 1, 0}};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline, d);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, u_writes, d);
            cmd.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(p), &p, d);
            cmd.dispatch((OW + 7) / 8, (OH + 7) / 8, 1, d);
            barrier(cmd, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderStorageWrite,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
            const vk::BufferImageCopy hc{.bufferOffset = ON * 16 * 4,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .imageExtent = {OW, OH, 1}};
            cmd.copyImageToBuffer(vk::Image(u_img[5]), vk::ImageLayout::eGeneral, u_staging, hc, d);
            barrier(cmd, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                    vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
            scheduler.Finish();

            out_hist.resize(ON * 4);
            std::memcpy(out_hist.data(), static_cast<const float*>(u_ai.pMappedData) + ON * 16, ON * 16);
            out_rgb.resize(ON);
            for (u32 k = 0; k < ON; ++k) out_rgb[k] = out_hist[k * 4];
        };

        std::vector<float> src_col(SN * 4, 0.0f), src_dep(SN * 4, 0.5f), src_mot(SN * 4, 0.0f);
        std::vector<float> hist(ON * 4, 0.0f), out_rgb;

        // 1. TAAU 2x reset Blackman-Harris edge reconstruction (no NaN, no ringing).
        for (u32 y = 0; y < SH; ++y) {
            for (u32 x = 0; x < SW; ++x) {
                const float v = (x >= 16) ? 0.9f : 0.1f;
                const u32 idx = (y * SW + x) * 4;
                src_col[idx] = src_col[idx + 1] = src_col[idx + 2] = v;
                src_col[idx + 3] = 1.0f;
            }
        }
        run_taau(src_col, src_dep, src_mot, hist, 0.0f, 0.0f, 1u, hist, out_rgb);
        for (u32 k = 0; k < ON; ++k) {
            assert(std::isfinite(out_rgb[k]) && out_rgb[k] >= 0.095f && out_rgb[k] <= 0.905f);
        }
        const float left_flat = out_rgb[16 * OW + 10];
        const float right_flat = out_rgb[16 * OW + 50];
        assert(std::abs(left_flat - 0.1f) < 0.01f && std::abs(right_flat - 0.9f) < 0.01f);
        std::printf("TAAU 2x: reset Blackman-Harris edge PASS (L=%.3f R=%.3f)\n", left_flat, right_flat);

        // 2. TAAU 2x subpixel super-resolution across jittered frames on a half-source-pixel edge
        //    at output x = 31 (uv.x = 31/64 = 15.5/32).
        const std::array<std::array<float, 2>, 4> jitters{{
            {-0.25f, -0.25f}, {+0.25f, -0.25f}, {-0.25f, +0.25f}, {+0.25f, +0.25f}}};
        for (u32 frame = 0; frame < 8; ++frame) {
            const float jx = jitters[frame % 4][0];
            const float jy = jitters[frame % 4][1];
            for (u32 y = 0; y < SH; ++y) {
                for (u32 x = 0; x < SW; ++x) {
                    const float uv_x = (float(x) + 0.5f - jx) / float(SW);
                    const float v = (uv_x >= 31.0f / 64.0f) ? 0.9f : 0.1f;
                    const u32 idx = (y * SW + x) * 4;
                    src_col[idx] = src_col[idx + 1] = src_col[idx + 2] = v;
                    src_col[idx + 3] = 1.0f;
                }
            }
            run_taau(src_col, src_dep, src_mot, hist, jx, jy, frame == 0 ? 1u : 0u, hist, out_rgb);
        }
        const float ox30 = out_rgb[16 * OW + 30];
        const float ox31 = out_rgb[16 * OW + 31];
        assert(ox30 < 0.40f && ox31 > ox30 + 0.25f && ox31 > 0.60f);
        std::printf("TAAU 2x: subpixel super-resolution edge PASS (ox30=%.3f -> ox31=%.3f)\n", ox30, ox31);

        // 3. TAAU 2x motion scaling: 1.0 source px motion = 2.0 output px history reprojection.
        std::fill(src_col.begin(), src_col.end(), 0.2f);
        std::fill(src_mot.begin(), src_mot.end(), 0.0f);
        for (u32 k = 0; k < SN; ++k) {
            src_col[k * 4 + 3] = 1.0f;
            src_mot[k * 4] = 1.0f; // +1.0 src px -> +2.0 output px
        }
        for (u32 y = 0; y < OH; ++y) {
            for (u32 x = 0; x < OW; ++x) {
                const u32 idx = (y * OW + x) * 4;
                const float hv = (x == 34) ? 0.85f : 0.2f;
                hist[idx] = hist[idx + 1] = hist[idx + 2] = hv;
                hist[idx + 3] = 0.5f;
            }
        }
        // Set source neighborhood bright enough so variance clip preserves 0.85 at ox = 32 -> hist(34).
        for (u32 y = 0; y < SH; ++y) {
            for (u32 x = 15; x <= 17; ++x) {
                const u32 idx = (y * SW + x) * 4;
                src_col[idx] = src_col[idx + 1] = src_col[idx + 2] = (x == 16) ? 0.85f : 0.2f;
            }
        }
        run_taau(src_col, src_dep, src_mot, hist, 0.0f, 0.0f, 0u, hist, out_rgb);
        const float reproj = out_rgb[16 * OW + 32];
        assert(reproj > 0.65f);
        std::printf("TAAU 2x: scaled motion reprojection PASS (ox32<-hist34 = %.3f)\n", reproj);

        vmaDestroyBuffer(instance.GetAllocator(), u_staging, u_alloc);
    }
}
