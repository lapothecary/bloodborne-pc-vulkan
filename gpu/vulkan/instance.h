// SPDX-License-Identifier: GPL-2.0-or-later
// bbport vulkan: the Vulkan instance, the chosen GPU and the logical device with what the port
// enables on it: queues (graphics and present, a readback queue of a compute family), the VMA
// allocator, and the device's capabilities as the renderer and the shader translator ask them.
#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "vulkan/platform.h"

namespace Frontend {
class WindowSDL;
struct WindowSystemInfo;
} // namespace Frontend

VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaPool)

namespace Vulkan {

class Instance {
public:
    /// The device for the window (`device_index` < 0: the best GPU).
    Instance(Frontend::WindowSDL& window, s32 device_index, bool validation = false,
             bool crash_diagnostic = false);
    /// A device without a window, for the renderer's regression tests.
    Instance(s32 device_index, bool validation);
    ~Instance();
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    vk::Instance GetInstance() const {
        return *instance;
    }
    vk::PhysicalDevice GetPhysicalDevice() const {
        return physical_device;
    }
    vk::Device GetDevice() const {
        return *device;
    }
    /// Immutable Set 1 descriptor set layout (`binding 0`, 16-byte vertex-stage UBO) for
    /// Character Motion Vectors (`ObjectMotion`). Always valid for the lifetime of `VkDevice`.
    [[nodiscard]] vk::DescriptorSetLayout GetMotionAddrSetLayout() const noexcept {
        return *motion_addr_set_layout;
    }
    VmaAllocator GetAllocator() const {
        return allocator;
    }
    /// Dedicated ping-pong VMA pool for world 2D BC textures so live Texture Quality switches
    /// return 100% of freed VRAM blocks back to the GPU driver without fragmentation.
    VmaPool GetActiveWorldBcPool() const noexcept {
        return world_bc_pools[active_world_bc_pool.load(std::memory_order_relaxed) & 1u];
    }
    void SwapWorldBcPool() const noexcept {
        active_world_bc_pool.fetch_xor(1u, std::memory_order_relaxed);
    }

    // Queues. Presenting uses a dedicated queue when available on non-NVIDIA GPUs (or
    // BB_PRESENT_OWN_QUEUE=1): graphics_family queue 1 when queueCount >= 2, else an eligible
    // compute-family queue verified for surface support by Swapchain.
    static constexpr u32 NoFamily = ~0u;
    u32 GetGraphicsQueueFamilyIndex() const {
        return graphics_family;
    }
    u32 GetPresentQueueFamilyIndex() const {
        return present_family;
    }
    vk::Queue GetGraphicsQueue() const {
        return graphics_queue;
    }
    vk::Queue GetPresentQueue() const {
        return present_queue;
    }
    /// True when graphics_family exposed >= 2 queues and queue 1 is reserved for present_scheduler
    /// + vkQueuePresentKHR (zero mutex contention with draw_scheduler, zero cross-family sharing).
    bool HasDedicatedPresentGraphicsQueue() const noexcept {
        return present_queue_dedicated_gfx;
    }
    /// Optional non-graphics queue (e.g. compute family) reserved for vkQueuePresentKHR when
    /// graphics_family exposes only 1 queue. Swapchain checks getSurfaceSupportKHR before use.
    vk::Queue GetPresentCandidateQueue() const noexcept {
        return present_candidate_queue;
    }
    u32 GetPresentCandidateFamilyIndex() const noexcept {
        return present_candidate_family;
    }
    bool IsPresentCandidateSharedWithReadback() const noexcept {
        return present_candidate_shared_with_readback;
    }
    /// A queue of a compute family without graphics (null when there is none or with
    /// BB_READBACK_QUEUE=0), for reading back finished GPU writes without waiting behind frames.
    vk::Queue GetReadbackQueue() const {
        return readback_queue;
    }
    u32 GetReadbackQueueFamilyIndex() const {
        return readback_family;
    }
    /// Dedicated compute-only queue (queue index 1 when queueCount >= 2, else shared with readback
    /// under GetSharedComputeQueueMutex()) for overlapping compute passes behind graphics passes.
    vk::Queue GetAsyncComputeQueue() const noexcept {
        return async_compute_queue;
    }
    u32 GetAsyncComputeQueueFamilyIndex() const noexcept {
        return async_compute_family;
    }
    bool IsAsyncComputeSharedWithReadback() const noexcept {
        return async_compute_shared_with_readback;
    }
    bool HasDistinctAsyncComputeQueue() const noexcept {
        return async_compute_queue && async_compute_family != NoFamily &&
               async_compute_family != graphics_family;
    }
    const std::array<u32, 2>& GetGfxAsyncQueueFamilies() const noexcept {
        return gfx_async_families;
    }
    /// True when full-res FP16 HDR render targets should be created with VK_SHARING_MODE_CONCURRENT
    /// across Graphics + Async Compute so NativePostFX Bloom+AutoExp can overlap MotionBlur+DoF
    /// even without a temporal upscaler (FXAA, SMAA, Native Off).
    bool ShareHdrWithAsyncCompute() const noexcept {
        return share_hdr_with_async_compute;
    }
    bool IsReadbackQueueShared() const noexcept {
        return async_compute_shared_with_readback || present_candidate_shared_with_readback;
    }
    std::mutex& GetSharedComputeQueueMutex() const noexcept {
        return shared_compute_queue_mutex;
    }
    /// Externally synchronizes all device queues (`Scheduler::submit_mutex` ->
    /// `shared_compute_queue_mutex`) around `vkDeviceWaitIdle` so graphics, async-compute,
    /// readback, and compute-present queues never race with device-idle waits (Vulkan spec).
    /// Pass `submit_mutex_held = true` ONLY when the caller already holds `Scheduler::submit_mutex`.
    vk::Result WaitDeviceIdle(bool submit_mutex_held = false) const;

    // Identity.
    u32 GetVendorID() const {
        return properties.vendorID;
    }
    vk::DriverId GetDriverID() const {
        return driver_id;
    }
    const char* GetDeviceName() const noexcept {
        return properties.deviceName.data();
    }
    u32 ApiVersion() const {
        return properties.apiVersion;
    }
    /// AMD GCN 3/4 (GFX8: Polaris, Tonga, Fiji, Carrizo, Stoney): RADV puts the chip in the device
    /// name ("... (RADV POLARIS10)"). The proprietary and PAL drivers name the card only.
    bool IsAmdGfx8() const {
        if (properties.vendorID != 0x1002) {
            return false;
        }
        const std::string_view name{properties.deviceName.data()};
        for (const std::string_view chip :
             {"POLARIS", "TONGA", "FIJI", "ICELAND", "CARRIZO", "STONEY", "VEGAM"}) {
            if (name.find(chip) != std::string_view::npos) {
                return true;
            }
        }
        return false;
    }
    /// Frozen AMD Windows proprietary Vulkan driver (`amdvlk64.dll <= 2.0.279`, Vulkan `<= 1.3.260`)
    /// used by legacy GCN4 (Polaris RX 400/500) & GCN5 (Vega) GPUs/APUs. Modern RDNA 1-4 Windows
    /// drivers report `>= 2.0.283`. Affected by two confirmed driver bugs:
    ///   1. `vkQueuePresentKHR` on compute queue family 1 null-derefs in `IcdPresentBuffers+0x21f6`.
    ///   2. NativePostFX fullscreen pass reflects `u+v > 1` as `(1-v, 1-u)` (refs #39/#93/#113).
    [[nodiscard]] bool IsLegacyAmdProprietaryGcn() const noexcept {
        return driver_id == vk::DriverId::eAmdProprietary &&
               properties.driverVersion <= VK_MAKE_VERSION(2, 0, 279);
    }
    bool IsIntegrated() const {
        return properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu;
    }

    // Limits.
    vk::DeviceSize UniformMinAlignment() const {
        return properties.limits.minUniformBufferOffsetAlignment;
    }
    vk::DeviceSize StorageMinAlignment() const {
        return properties.limits.minStorageBufferOffsetAlignment;
    }
    vk::DeviceSize MaxStorageBufferRange() const {
        return properties.limits.maxStorageBufferRange;
    }
    vk::DeviceSize NonCoherentAtomSize() const {
        return properties.limits.nonCoherentAtomSize;
    }
    u32 SubgroupSize() const {
        return vk11_props.subgroupSize;
    }
    u32 MaxComputeSharedMemorySize() const {
        return properties.limits.maxComputeSharedMemorySize;
    }
    float MaxSamplerLodBias() const {
        return properties.limits.maxSamplerLodBias;
    }
    float MaxSamplerAnisotropy() const {
        return properties.limits.maxSamplerAnisotropy;
    }
    u32 MaxPushDescriptors() const {
        return max_push_descriptors;
    }
    u32 GetMaxViewportWidth() const {
        return properties.limits.maxViewportDimensions[0];
    }
    u32 GetMaxViewportHeight() const {
        return properties.limits.maxViewportDimensions[1];
    }
    u32 GetMaxFramebufferWidth() const {
        return properties.limits.maxFramebufferWidth;
    }
    u32 GetMaxFramebufferHeight() const {
        return properties.limits.maxFramebufferHeight;
    }
    u32 GetMaxSamplerAllocationCount() const {
        // KosmicKrisp fails sampler creation past 1024 unique samplers whatever it reports.
        return driver_id == vk::DriverId::eMesaKosmickrisp
                   ? 1024u
                   : properties.limits.maxSamplerAllocationCount;
    }
    vk::SampleCountFlags GetColorSampleCounts() const {
        return properties.limits.framebufferColorSampleCounts;
    }
    vk::SampleCountFlags GetDepthSampleCounts() const {
        return properties.limits.framebufferDepthSampleCounts &
               properties.limits.framebufferStencilSampleCounts;
    }
    const vk::PhysicalDeviceVulkan12Properties& GetVk12Properties() const noexcept {
        return vk12_props;
    }
    const vk::PhysicalDeviceMemoryProperties& GetMemoryProperties() const noexcept {
        return memory_properties;
    }

    // Core features.
    bool IsStorageImageWriteWithoutFormatEnabled() const {
        return features.shaderStorageImageWriteWithoutFormat;
    }
    bool IsAnisotropicFilteringSupported() const {
        return features.samplerAnisotropy;
    }
    bool IsDepthBoundsSupported() const {
        return features.depthBounds;
    }
    bool IsShaderFloat64Supported() const {
        return features.shaderFloat64;
    }
    bool IsShaderInt64Supported() const {
        return features.shaderInt64;
    }
    bool IsShaderInt16Supported() const {
        return features.shaderInt16;
    }
    bool IsOcclusionQueryPrecise() const {
        return features.occlusionQueryPrecise;
    }
    bool IsInheritedQueriesSupported() const noexcept {
        return bool(features.inheritedQueries);
    }
    bool IsGeometryStageSupported() const {
        return features.geometryShader;
    }
    bool IsTessellationSupported() const {
        return features.tessellationShader;
    }
    bool IsLogicOpSupported() const {
        return features.logicOp;
    }
    [[nodiscard]] bool IsDepthBiasClampSupported() const noexcept {
        return bool(features.depthBiasClamp);
    }
    [[nodiscard]] const vk::PhysicalDeviceFeatures& GetFeatures() const noexcept {
        return features;
    }
    bool IsShaderFloat16Supported() const {
        return vk12_features.shaderFloat16;
    }
    bool IsShaderFloat16Enabled() const {
        return vk12_features.shaderFloat16;
    }
    bool IsShaderInt8Supported() const {
        return vk12_features.shaderInt8;
    }
    bool IsBufferInt64AtomicsSupported() const {
        return vk12_features.shaderBufferInt64Atomics;
    }
    bool IsGpuDrivenMdiSupported() const noexcept {
        return bool(features.multiDrawIndirect) && bool(features.shaderInt64) &&
               bool(vk12_features.drawIndirectCount) && bool(vk12_features.bufferDeviceAddress) &&
               bool(vk12_features.scalarBlockLayout) && shader_draw_parameters &&
               bool(vk13_features.shaderDemoteToHelperInvocation) &&
               bool(vk11_props.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eQuad) &&
               bool(vk11_props.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eVote) &&
               bool(vk11_props.subgroupSupportedStages & vk::ShaderStageFlagBits::eFragment);
    }
    u32 MaxBindlessSampledImages() const noexcept {
        return std::min(vk12_props.maxDescriptorSetUpdateAfterBindSampledImages,
                        vk12_props.maxPerStageDescriptorUpdateAfterBindSampledImages);
    }
    u32 MaxBindlessSamplers() const noexcept {
        return std::min(vk12_props.maxDescriptorSetUpdateAfterBindSamplers,
                        vk12_props.maxPerStageDescriptorUpdateAfterBindSamplers);
    }
    bool IsBindlessUpdateUnusedWhilePendingSupported() const noexcept {
        return bool(vk12_features.descriptorBindingUpdateUnusedWhilePending);
    }
    bool IsBindlessSupported() const noexcept {
        return bool(vk12_features.descriptorIndexing) &&
               bool(vk12_features.shaderSampledImageArrayNonUniformIndexing) &&
               bool(vk12_features.descriptorBindingSampledImageUpdateAfterBind) &&
               bool(vk12_features.descriptorBindingUpdateUnusedWhilePending) &&
               bool(vk12_features.descriptorBindingPartiallyBound) &&
               bool(vk12_features.runtimeDescriptorArray) &&
               MaxBindlessSampledImages() >= 16384u && MaxBindlessSamplers() >= 16u;
    }
    bool IsSharedInt64AtomicsSupported() const {
        return vk12_features.shaderSharedInt64Atomics;
    }
    bool IsSubgroupSizeControlEnabled() const {
        return vk13_features.subgroupSizeControl;
    }
    bool IsSubgroupSize64Supported(
        vk::ShaderStageFlagBits stage = vk::ShaderStageFlagBits::eCompute) const {
        return vk13_features.subgroupSizeControl && vk13_props.maxSubgroupSize >= 64 &&
               bool(vk13_props.requiredSubgroupSizeStages & stage);
    }
    bool IsSubgroupSize32Supported(vk::ShaderStageFlagBits stage) const {
        return vk13_features.subgroupSizeControl && vk13_props.minSubgroupSize <= 32 &&
               bool(vk13_props.requiredSubgroupSizeStages & stage);
    }

    // Extensions.
    bool IsMaintenance8Supported() const {
        return ext.maintenance_8;
    }
    bool IsBufferMarkerSupported() const {
        return ext.buffer_marker;
    }
    bool IsDeviceFaultSupported() const {
        return ext.device_fault;
    }
    bool IsHdrMetadataSupported() const {
        return ext.hdr_metadata;
    }
    bool IsLowLatency2Supported() const {
        return ext.nv_low_latency2;
    }
    bool IsAmdAntiLagSupported() const {
        return ext.amd_anti_lag;
    }
    bool IsPipelineShadingRateSupported() const {
        return ext.pipeline_shading_rate;
    }
    bool IsPresentTimingSupported() const {
        return ext.present_timing;
    }
    bool IsPresentModeFifoLatestReadySupported() const {
        return ext.fifo_latest_ready;
    }
    bool IsGoogleDisplayTimingSupported() const {
        return ext.google_display_timing;
    }
    bool IsFullScreenExclusiveSupported() const {
        return ext.full_screen_exclusive;
    }
    bool IsAttachmentFeedbackLoopLayoutSupported() const {
        return ext.feedback_loop;
    }
    bool IsCustomBorderColorSupported() const {
        return ext.custom_border_color;
    }
    bool IsShaderStencilExportSupported() const {
        return ext.stencil_export;
    }
    bool IsDepthClipControlSupported() const {
        return ext.depth_clip_control;
    }
    bool IsDepthClipEnableSupported() const {
        return ext.depth_clip_enable;
    }
    bool IsDepthRangeUnrestrictedSupported() const {
        return ext.depth_range_unrestricted;
    }
    bool IsExtendedDynamicState3Supported() const {
        return ext.dynamic_state_3;
    }
    bool IsDynamicColorWriteMaskSupported() const {
        return ext.dynamic_state_3 && dynamic_color_write_mask;
    }
    bool IsDynamicDepthClampEnableSupported() const {
        return ext.dynamic_state_3 && dynamic_depth_clamp_enable;
    }
    bool IsDynamicRenderingUnusedAttachmentsSupported() const noexcept {
        return ext.unused_attachments && dynamic_rendering_unused_attachments;
    }
    bool IsVertexInputDynamicState() const {
        return ext.vertex_input_dynamic_state;
    }
    bool IsFragmentShaderBarycentricSupported() const {
        return ext.barycentric;
    }
    bool IsAmdShaderExplicitVertexParameterSupported() const {
        return ext.explicit_vertex_parameter;
    }
    bool IsListRestartSupported() const {
        return ext.list_restart && list_restart;
    }
    bool IsPatchListRestartSupported() const {
        return ext.list_restart && patch_list_restart;
    }
    bool IsProvokingVertexSupported() const {
        return ext.provoking_vertex;
    }
    bool IsImageLoadStoreLodSupported() const {
        return ext.image_load_store_lod;
    }
    bool IsAmdGcnShaderSupported() const {
        return ext.amd_gcn_shader;
    }
    bool IsAmdShaderTrinaryMinMaxSupported() const {
        return ext.trinary_minmax;
    }
    bool IsShaderAtomicFloatBuffer32MinMaxSupported() const {
        return ext.atomic_float2 && atomic_float_buffer_minmax;
    }
    bool IsShaderAtomicFloatImage32MinMaxSupported() const {
        return ext.atomic_float2 && atomic_float_image_minmax;
    }
    bool IsWorkgroupMemoryExplicitLayoutSupported() const {
        return ext.workgroup_layout && workgroup_layout_16bit;
    }
    bool IsMixedDepthSamplesSupported() const {
        return ext.nv_mixed_samples || ext.amd_mixed_samples;
    }
    bool IsMixedAnySamplesSupported() const {
        return ext.amd_mixed_samples;
    }
    bool Is2dViewOf3dSupported() const {
        return ext.view_2d_of_3d && view_2d_of_3d;
    }
    bool IsImageViewMinLodSupported() const {
        return ext.image_view_min_lod;
    }
    bool IsBlockTexelViewSupported() const {
        return block_texel_view;
    }
    bool IsShaderSubgroupClockSupported() const {
        return ext.shader_clock && subgroup_clock;
    }
    /// Stage 2 (v1.3.9): Hardware Ray Tracing (`VK_KHR_deferred_host_operations` +
    /// `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`, `R32G32B32_SFLOAT` AS vertex support,
    /// and all KHR dispatch pointers loaded; disabled cleanly when `BB_HW_RT=0`).
    [[nodiscard]] bool IsRayTracingSupported() const noexcept {
        return ray_tracing_supported;
    }
    [[nodiscard]] bool IsRayTracingDisabledByEnv() const noexcept {
        return ray_tracing_disabled_by_env;
    }
    /// Full PT Module 1: Hardware `VK_EXT_opacity_micromap` (OMM) accelerator for alpha-cutout
    /// static BLASes (`BB_RT_OMM=0` forces non-OMM fallback for A/B benchmarking).
    [[nodiscard]] bool IsOpacityMicromapSupported() const noexcept {
        return opacity_micromap_supported;
    }
    [[nodiscard]] bool IsOpacityMicromapDisabledByEnv() const noexcept {
        return opacity_micromap_disabled_by_env;
    }
    [[nodiscard]] u32 MaxOmm4StateSubdivisionLevel() const noexcept {
        return omm_max_4state_subdiv;
    }
    /// Read-only capability probes for Module 4 (`VkPathTracerPass` RayGen + SER):
    /// Vulkan SER (`VK_EXT/NV_ray_tracing_invocation_reorder`) is RayGen-only, not legal in
    /// compute `VK_KHR_ray_query`.
    [[nodiscard]] bool IsRtSerCapable() const noexcept {
        return rt_ser_capable;
    }
    [[nodiscard]] bool IsRtPipelineCapable() const noexcept {
        return rt_pipeline_capable;
    }
    [[nodiscard]] bool IsPipelineExecutablePropertiesSupported() const noexcept {
        return ext.pipeline_executable_properties;
    }
    [[nodiscard]] const vk::PhysicalDeviceAccelerationStructurePropertiesKHR&
    GetAccelerationStructureProperties() const noexcept {
        return accel_struct_props;
    }
    [[nodiscard]] u32 MinAccelScratchOffsetAlignment() const noexcept {
        return std::max<u32>(accel_struct_props.minAccelerationStructureScratchOffsetAlignment,
                             256u);
    }
    [[nodiscard]] u64 MaxAccelInstanceCount() const noexcept {
        return accel_struct_props.maxInstanceCount;
    }
    [[nodiscard]] u64 MaxAccelPrimitiveCount() const noexcept {
        return accel_struct_props.maxPrimitiveCount;
    }
    [[nodiscard]] u64 MaxAccelGeometryCount() const noexcept {
        return accel_struct_props.maxGeometryCount;
    }
    /// Guest memory can be exported as a dma-buf (BbGuestMemory).
    bool IsGuestMemoryExportSupported() const {
        return ext.memory_fd && ext.dma_buf;
    }
    /// Host memory can be imported (VK_EXT_external_memory_host; BbGuestMemory).
    bool IsHostMemoryImportSupported() const {
        return ext.memory_host;
    }
    /// BB_GUEST_UNCACHED=1 (AMD, diagnostic): the GPU reads the game's memory past its caches
    /// (VK_AMD_device_coherent_memory), as NVIDIA reads imported host memory.
    bool IsGuestUncached() const {
        return ext.guest_uncached;
    }

    // Upscalers.
    /// AMD RDNA 1 (Navi 10/12/14: RX 5500/5600/5700) lacks native INT8 DP4a (`v_dot4_i32_i8`);
    /// AMD Windows drivers emulate `shaderIntegerDotProduct` in software, causing 15+ s shader
    /// compile stalls on FSR 4.
    [[nodiscard]] bool IsAmdRdna1Gpu() const noexcept {
        if (properties.vendorID != 0x1002u) {
            return false;
        }
        const u32 id = properties.deviceID;
        return (id >= 0x7310u && id <= 0x731Fu) || (id >= 0x7340u && id <= 0x734Fu) ||
               (id >= 0x7360u && id <= 0x736Fu);
    }
    /// True when the GPU has genuine hardware INT8 DP4a acceleration (excludes software-emulated
    /// `shaderIntegerDotProduct` on RDNA 1 / Vega / Polaris / Pascal).
    [[nodiscard]] bool HasHardwareInt8Dot4() const noexcept {
        const bool signed_hw = bool(vk13_props.integerDotProduct4x8BitPackedSignedAccelerated) ||
                               bool(vk13_props.integerDotProduct8BitSignedAccelerated);
        const bool unsigned_hw =
            bool(vk13_props.integerDotProduct4x8BitPackedUnsignedAccelerated) ||
            bool(vk13_props.integerDotProduct8BitUnsignedAccelerated);
        return signed_hw && unsigned_hw && !IsAmdRdna1Gpu();
    }
    /// FSR 4 v07 INT8/DOT4: Float16, Int8, Int16, hardware-accelerated int8 dot products, linear
    /// compute derivatives, extended storage image formats (override via BB_FSR4_FORCE=1).
    bool IsFsr4Int8Supported() const {
        return vk12_features.shaderFloat16 && vk12_features.shaderInt8 && features.shaderInt16 &&
               vk13_features.shaderIntegerDotProduct && (fsr4_force || HasHardwareInt8Dot4()) &&
               ext.compute_derivatives && derivatives_linear &&
               features.shaderStorageImageExtendedFormats;
    }
    /// FSR 4.1.1: INT8 model passes and VK_VALVE_shader_mixed_float_dot_product.
    bool IsFsr411Supported() const {
        return IsFsr4Int8Supported() && ext.mixed_float_dot;
    }
    /// FSR 4.1.1 with FP16 matrices (the FP8 variant emulated, for testing).
    bool IsFsr411MatrixSupported() const {
        return IsFsr411Supported() && ext.cooperative_matrix && vk12_features.vulkanMemoryModel &&
               vk13_features.subgroupSizeControl && vk13_features.computeFullSubgroups &&
               vk12_features.storageBuffer8BitAccess;
    }
    /// FSR 4.1.1's FP8 matrix variant (RDNA4).
    bool IsFsr411Fp8Supported() const {
        return IsFsr411MatrixSupported() && ext.float8;
    }

    // Memory.
    bool CanReportMemoryUsage() const {
        return ext.memory_budget;
    }
    bool IsMemoryPrioritySupported() const {
        return ext.memory_priority;
    }
    /// Bytes in use in the heaps the port counts (device local; all on integrated GPUs).
    [[nodiscard]] u64 GetDeviceMemoryUsage() const;
    /// The driver's current budget of those heaps (other processes' use taken out).
    [[nodiscard]] u64 GetDeviceMemoryBudgetNow() const;
    /// Returns both {usage, budget} in a single getMemoryProperties2 kernel ioctl.
    [[nodiscard]] std::pair<u64, u64> GetDeviceMemoryUsageAndBudget() const;
    /// What the port plans to use at most (taken at startup).
    [[nodiscard]] u64 GetTotalMemoryBudget() const {
        return total_memory_budget;
    }
    /// Effective device-local VRAM bytes (capped by BB_VRAM_LIMIT_MB when set).
    [[nodiscard]] u64 GetPhysicalVramBytes() const noexcept {
        return physical_vram_bytes;
    }
    /// Discrete GPUs with <= 4.5 GiB effective VRAM (2/3/4 GB cards), or integrated GPUs whose
    /// effective memory budget (after reserving system RAM) is <= 4.5 GiB (e.g. 7-8 GB RAM APUs).
    [[nodiscard]] bool IsLowVramDevice() const noexcept {
        constexpr u64 LowVramLimit = (4ULL << 30) + (512ULL << 20);
        if (!IsIntegrated()) {
            return physical_vram_bytes > 0 && physical_vram_bytes <= LowVramLimit;
        }
        return total_memory_budget > 0 && total_memory_budget <= LowVramLimit;
    }
    /// Discrete GPUs with <= 6.5 GiB effective VRAM (4 GB & 6 GB cards such as GTX 1650 /
    /// GTX 1660 SUPER / RTX 2060, 1:1 with TextureCache::TightVramCollectorLimit), or integrated
    /// GPUs whose effective memory budget is <= 6.5 GiB. Selects compact GPU-Driven pools.
    [[nodiscard]] bool IsTightVramDevice() const noexcept {
        constexpr u64 TightVramLimit = (6ULL << 30) + (512ULL << 20);
        if (!IsIntegrated()) {
            return physical_vram_bytes > 0 && physical_vram_bytes <= TightVramLimit;
        }
        return total_memory_budget > 0 && total_memory_budget <= TightVramLimit;
    }

    // Formats.
    [[nodiscard]] bool IsFormatSupported(vk::Format format, vk::FormatFeatureFlags2 flags) const;
    /// `format`, or a stand-in with the features when it lacks them.
    [[nodiscard]] vk::Format GetSupportedFormat(vk::Format format,
                                                vk::FormatFeatureFlags2 flags) const;

private:
    Instance(const Frontend::WindowSystemInfo& window_info, s32 device_index, bool validation,
             bool crash_diagnostic);
    void PickPhysicalDevice(s32 device_index);
    void ReadProperties();
    void CreateDevice();
    void CreateAllocator();
    void ComputeMemoryBudget();
    void ReadFormats();
    vk::FormatFeatureFlags2 FormatFeatures(vk::Format format) const;

    /// Extensions enabled on the device.
    struct Extensions {
        bool maintenance_5, maintenance_8, buffer_marker, feedback_loop, depth_range_unrestricted,
            dynamic_state_3, unused_attachments, custom_border_color, depth_clip_control,
            depth_clip_enable, vertex_input_dynamic_state, list_restart, explicit_vertex_parameter,
            barycentric, provoking_vertex, stencil_export, image_load_store_lod, amd_gcn_shader,
            trinary_minmax, nv_mixed_samples, amd_mixed_samples, atomic_float, atomic_float2,
            workgroup_layout, view_2d_of_3d, image_view_min_lod, memory_budget, memory_priority,
            memory_fd, dma_buf, memory_host, compute_derivatives, mixed_float_dot, cooperative_matrix,
            float8, shader_clock, guest_uncached, hdr_metadata, nv_low_latency2, amd_anti_lag,
            device_fault, pipeline_shading_rate, present_timing, fifo_latest_ready,
            google_display_timing, full_screen_exclusive, deferred_host_operations,
            acceleration_structure, ray_query, opacity_micromap, pipeline_executable_properties;
    };

    vk::UniqueInstance instance;
    vk::UniqueDebugUtilsMessengerEXT debug_callback;
    vk::PhysicalDevice physical_device;
    vk::UniqueDevice device;
    vk::UniqueDescriptorSetLayout motion_addr_set_layout;
    VmaAllocator allocator{};
    std::array<VmaPool, 2> world_bc_pools{};
    mutable std::atomic<u32> active_world_bc_pool{0};
    vk::Queue graphics_queue;
    vk::Queue present_queue;
    vk::Queue present_candidate_queue;
    vk::Queue readback_queue;
    vk::Queue async_compute_queue;
    u32 graphics_family = 0;
    u32 present_family = 0;
    u32 present_candidate_family = NoFamily;
    u32 readback_family = NoFamily;
    u32 async_compute_family = NoFamily;
    std::array<u32, 2> gfx_async_families{0u, 0u};
    bool present_queue_dedicated_gfx = false;
    bool present_candidate_shared_with_readback = false;
    bool async_compute_shared_with_readback = false;
    bool share_hdr_with_async_compute = false;
    mutable std::mutex shared_compute_queue_mutex;

    vk::PhysicalDeviceProperties properties;
    vk::PhysicalDeviceMemoryProperties memory_properties;
    vk::PhysicalDeviceVulkan11Properties vk11_props;
    vk::PhysicalDeviceVulkan12Properties vk12_props;
    vk::PhysicalDeviceVulkan13Properties vk13_props;
    vk::PhysicalDeviceAccelerationStructurePropertiesKHR accel_struct_props{};
    vk::DriverId driver_id{};
    u32 max_push_descriptors = 0;
    vk::PhysicalDeviceFeatures features;
    vk::PhysicalDeviceVulkan12Features vk12_features;
    vk::PhysicalDeviceVulkan13Features vk13_features;
    Extensions ext{};
    // Features of extensions the renderer checks one by one.
    bool dynamic_color_write_mask = false;
    bool dynamic_depth_clamp_enable = false;
    bool dynamic_rendering_unused_attachments = false;
    bool list_restart = false;
    bool fsr4_force = false;
    bool patch_list_restart = false;
    bool atomic_float_buffer_minmax = false;
    bool atomic_float_image_minmax = false;
    bool workgroup_layout_16bit = false;
    bool view_2d_of_3d = false;
    bool subgroup_clock = false;
    bool derivatives_linear = false;
    bool block_texel_view = false;
    bool shader_draw_parameters = false;
    bool ray_tracing_supported = false;
    bool ray_tracing_disabled_by_env = false;
    bool opacity_micromap_supported = false;
    bool opacity_micromap_disabled_by_env = false;
    u32 omm_max_4state_subdiv = 0u;
    bool rt_ser_capable = false;
    bool rt_pipeline_capable = false;

    std::vector<std::string> available_extensions;
    std::unordered_map<vk::Format, vk::FormatFeatureFlags2> format_features;
    std::vector<u32> counted_heaps; ///< the heaps of the usage and budget figures
    u64 total_memory_budget = 0;
    u64 physical_vram_bytes = 0;
};

/// Memory statistics: device-local VMA blocks and the allocations in them (the difference is
/// free space VMA keeps).
void VmaDeviceUsage(u64& block_bytes, u64& allocation_bytes);

/// Process-wide GPU memory usage from VK_EXT_memory_budget (or VMA fallback): device-local
/// heaps (`vram_bytes`) and host-visible / shared system heaps (`gtt_bytes`). Cross-platform.
void VmaProcessMemoryUsage(u64& vram_bytes, u64& gtt_bytes);

} // namespace Vulkan
