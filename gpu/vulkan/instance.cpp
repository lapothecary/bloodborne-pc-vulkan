// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/instance.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <fmt/ranges.h>
#include <vk_mem_alloc.h>

#include "bbport_settings.h"
#include "bbport_threads.h"
#include "bbport_toggles.h"
#include "render/gcn_to_vk.h"
#include "render/scheduler.h"
#include "sdl_window.h"
#include "upscale/vk_dlss.h"
#include "vulkan/low_latency.h"

namespace Vulkan {

namespace {

/// BB_VRAM_LIMIT_MB=N (tests): the driver's VRAM budget taken as at most N MiB, at startup and
/// while the game runs, so the texture collector and VRAM copies behave as on a smaller card
/// (a 6 GB GTX 1660 Ti reports ~5600). Allocations themselves are not limited.
u64 VramLimit() {
    static const u64 limit = [] {
        const char* env = std::getenv("BB_VRAM_LIMIT_MB");
        const u64 mib = env && *env ? std::strtoull(env, nullptr, 10) : 0;
        if (mib != 0) {
            std::printf("GPU: VRAM budget limited to %llu MiB (BB_VRAM_LIMIT_MB)\n",
                        (unsigned long long)mib);
        }
        return mib << 20;
    }();
    return limit;
}

u64 LargestDeviceLocalHeap(const vk::PhysicalDeviceMemoryProperties& memory) {
    u64 largest = 0;
    for (u32 i = 0; i < memory.memoryHeapCount; ++i) {
        if (memory.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            largest = std::max<u64>(largest, memory.memoryHeaps[i].size);
        }
    }
    return largest;
}

/// How good a GPU is for the port: the API version first, then discrete over integrated, real
/// hardware over software renderers (they report system memory as device local), then VRAM.
std::tuple<bool, bool, bool, u64> Rank(vk::PhysicalDevice device) {
    const auto props = device.getProperties();
    return {props.apiVersion >= TargetVulkanApiVersion,
            props.deviceType == vk::PhysicalDeviceType::eDiscreteGpu,
            props.deviceType != vk::PhysicalDeviceType::eCpu,
            LargestDeviceLocalHeap(device.getMemoryProperties())};
}

std::string VersionString(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

/// The driver version as its vendor writes it (NVIDIA and Intel's Windows driver pack it their
/// own way).
std::string DriverVersionString(vk::DriverId driver, u32 version) {
    if (driver == vk::DriverId::eNvidiaProprietary) {
        return fmt::format("{}.{}.{}.{}", version >> 22, (version >> 14) & 0xff,
                           (version >> 6) & 0xff, version & 0x3f);
    }
    if (driver == vk::DriverId::eIntelProprietaryWindows) {
        return fmt::format("{}.{}", version >> 14, version & 0x3fff);
    }
    return VersionString(version);
}

/// Appends `features` to the pNext chain ending at `*tail`.
template <typename T>
void Link(void**& tail, T& features) {
    *tail = &features;
    tail = &features.pNext;
}

const Instance* stats_instance = nullptr;

} // namespace

Instance::Instance(Frontend::WindowSDL& window, s32 device_index, bool validation,
                   bool crash_diagnostic)
    : Instance(window.GetWindowInfo(), device_index, validation, crash_diagnostic) {}

Instance::Instance(s32 device_index, bool validation)
    : Instance(Frontend::WindowSystemInfo{}, device_index, validation, false) {}

Instance::Instance(const Frontend::WindowSystemInfo& window_info, s32 device_index,
                   bool validation, bool crash_diagnostic)
    : instance{CreateInstance(window_info.type, validation, crash_diagnostic)} {
    if (validation) {
        debug_callback = CreateDebugCallback(*instance);
    }
    PickPhysicalDevice(device_index);
    ReadProperties();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "the GPU supports Vulkan {}.{}; the port needs {}.{}",
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion),
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion));
    CreateDevice();
    LowLatency::Init(*this);
    // Compute effective memory budget before CreateAllocator so IsLowVramDevice() is valid for
    // integrated GPUs when picking the VMA large-heap block size.
    ComputeMemoryBudget();
    CreateAllocator();
    ReadFormats();
}

Instance::~Instance() {
    if (stats_instance == this) {
        stats_instance = nullptr;
    }
    if (device) {
        (void)WaitDeviceIdle();
    }
    LowLatency::Shutdown();
    // Shut down NVIDIA NGX/DLSS while VkDevice is still valid and idle (prevents
    // nvngx_dlss.dll!NVSDK_NGX_CUDA_Shutdown1 crashing in std::atexit after vkDestroyDevice).
    if (auto* dlss = Dlss::Get()) {
        dlss->Shutdown();
    }
    motion_addr_set_layout.reset();
    for (VmaPool& pool : world_bc_pools) {
        if (pool) {
            vmaDestroyPool(allocator, pool);
            pool = VK_NULL_HANDLE;
        }
    }
    vmaDestroyAllocator(allocator);
}

vk::Result Instance::WaitDeviceIdle(bool submit_mutex_held) const {
    if (!device) {
        return vk::Result::eSuccess;
    }
    // Fixed lock order across the entire engine: Scheduler::submit_mutex -> shared_compute_queue_mutex.
    std::unique_lock<std::mutex> submit_lock;
    if (!submit_mutex_held) {
        submit_lock = std::unique_lock<std::mutex>{Scheduler::submit_mutex};
    }
    std::scoped_lock compute_lock{shared_compute_queue_mutex};
    return device->waitIdle();
}

void Instance::PickPhysicalDevice(s32 device_index) {
    const auto devices = Check<"enumerate GPUs">(instance->enumeratePhysicalDevices());
    ASSERT_MSG(!devices.empty(), "no GPU with Vulkan found");
    // The launcher found the host's NVIDIA driver (bbport_vulkan.py), yet it gave no device: it
    // failed to load, and the game would quietly run on another GPU (#205).
    const char* drivers = std::getenv("VK_DRIVER_FILES");
    if (drivers && std::strstr(drivers, "/vulkan/nvidia/") &&
        std::ranges::none_of(devices, [](vk::PhysicalDevice device) {
            return device.getProperties().vendorID == 0x10de;
        })) {
        std::printf("GPU: WARNING: the host's NVIDIA Vulkan driver did not load, another GPU is "
                    "used (see the loader's errors above; --vulkan-info lists the NVIDIA "
                    "libraries it could not find)\n");
    }
    if (device_index >= 0) {
        ASSERT_MSG(u32(device_index) < devices.size(), "GPU {} asked for; there are {}",
                   device_index, devices.size());
        physical_device = devices[device_index];
        return;
    }
    physical_device = *std::ranges::max_element(
        devices, [](vk::PhysicalDevice a, vk::PhysicalDevice b) { return Rank(a) < Rank(b); });
}

void Instance::ReadProperties() {
    const auto chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR, vk::PhysicalDeviceDriverProperties>();
    properties = chain.get().properties;
    vk11_props = chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = chain.get<vk::PhysicalDeviceVulkan13Properties>();
    max_push_descriptors =
        chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>().maxPushDescriptors;
    const auto& driver = chain.get<vk::PhysicalDeviceDriverProperties>();
    driver_id = driver.driverID;
    memory_properties = physical_device.getMemoryProperties();
    {
        u64 local_bytes = 0;
        for (u32 i = 0; i < memory_properties.memoryHeapCount; ++i) {
            if (memory_properties.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
                local_bytes += memory_properties.memoryHeaps[i].size;
            }
        }
        physical_vram_bytes = VramLimit() != 0 ? std::min(local_bytes, VramLimit()) : local_bytes;
    }

    const auto [result, extensions] = physical_device.enumerateDeviceExtensionProperties();
    Check<"list the GPU's extensions">(result);
    available_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        available_extensions.emplace_back(extension.extensionName.data());
    }
    if (std::ranges::contains(available_extensions,
                              std::string_view{VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME})) {
        const auto as_chain =
            physical_device
                .getProperties2<vk::PhysicalDeviceProperties2,
                                vk::PhysicalDeviceAccelerationStructurePropertiesKHR>();
        accel_struct_props =
            as_chain.get<vk::PhysicalDeviceAccelerationStructurePropertiesKHR>();
    }
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    if (std::ranges::contains(available_extensions,
                              std::string_view{VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME})) {
        const auto omm_chain =
            physical_device.getProperties2<vk::PhysicalDeviceProperties2,
                                           vk::PhysicalDeviceOpacityMicromapPropertiesEXT>();
        omm_max_4state_subdiv =
            omm_chain.get<vk::PhysicalDeviceOpacityMicromapPropertiesEXT>()
                .maxOpacity4StateSubdivisionLevel;
    }
#endif
    rt_pipeline_capable =
        std::ranges::contains(available_extensions,
                              std::string_view{"VK_KHR_ray_tracing_pipeline"});
    rt_ser_capable =
        rt_pipeline_capable &&
        (std::ranges::contains(available_extensions,
                               std::string_view{"VK_EXT_ray_tracing_invocation_reorder"}) ||
         std::ranges::contains(available_extensions,
                               std::string_view{"VK_NV_ray_tracing_invocation_reorder"}));

    if (const char* env = std::getenv("BB_FSR4_FORCE"); env && env[0] == '1') {
        fsr4_force = true;
    }
    // In every log: reports of hangs and lost devices need it.
    std::printf("GPU: %s%s, %llu MiB VRAM; %s %s (%s), Vulkan %s\n",
                properties.deviceName.data(), IsIntegrated() ? " (integrated)" : "",
                (unsigned long long)(LargestDeviceLocalHeap(memory_properties) >> 20),
                driver.driverName.data(),
                DriverVersionString(driver_id, properties.driverVersion).c_str(),
                driver.driverInfo.data(), VersionString(properties.apiVersion).c_str());
    LOG_INFO(Render_Vulkan, "Subgroup size {}; extensions: {}", vk11_props.subgroupSize,
             fmt::join(available_extensions, ", "));
}

void Instance::CreateDevice() {
    const auto query = physical_device.getFeatures2<
        vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
        vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
        vk::PhysicalDeviceRobustness2FeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
        vk::PhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT,
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT, vk::PhysicalDeviceShaderClockFeaturesKHR,
        vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR,
        vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE,
        vk::PhysicalDeviceCooperativeMatrixFeaturesKHR, vk::PhysicalDeviceShaderFloat8FeaturesEXT
#ifdef VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME
        ,
        vk::PhysicalDeviceMemoryPriorityFeaturesEXT
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
        ,
        vk::PhysicalDeviceAntiLagFeaturesAMD
#endif
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
        ,
        vk::PhysicalDeviceFaultFeaturesEXT
#endif
#ifdef VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME
        ,
        vk::PhysicalDeviceFragmentShadingRateFeaturesKHR
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
        ,
        vk::PhysicalDeviceSwapchainMaintenance1FeaturesKHR,
        vk::PhysicalDevicePresentId2FeaturesKHR,
        vk::PhysicalDevicePresentTimingFeaturesEXT
#endif
        >();
    features = query.get().features;
    const auto& vk11 = query.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = query.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = query.get<vk::PhysicalDeviceVulkan13Features>();
    if (vk13_features.shaderIntegerDotProduct && !HasHardwareInt8Dot4()) {
        std::printf("Upscaler: FSR 4 %s on %s (no hardware INT8 dot4 acceleration%s; %s)\n",
                    fsr4_force ? "forced via BB_FSR4_FORCE=1" : "disabled",
                    properties.deviceName.data(),
                    IsAmdRdna1Gpu() ? ", AMD RDNA 1" : "",
                    fsr4_force ? "expect long shader compiles"
                               : "using FSR 3.1; set BB_FSR4_FORCE=1 to override");
    }

    std::vector<const char*> enabled;
    const auto has = [&](std::string_view name) {
        return std::ranges::contains(available_extensions, name);
    };
    const auto enable = [&](const char* name) {
        if (!has(name)) {
            LOG_INFO(Render_Vulkan, "Extension {} unavailable", name);
            return false;
        }
        enabled.push_back(name);
        return true;
    };

    for (const char* required :
         {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
          VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME}) {
        ASSERT_MSG(enable(required), "the GPU lacks the Vulkan extension {}", required);
    }
    const auto& robustness = query.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    ASSERT_MSG(robustness.robustBufferAccess2 && robustness.robustImageAccess2 &&
                   robustness.nullDescriptor,
               "the GPU lacks robustBufferAccess2, robustImageAccess2 or nullDescriptor");

    ext.maintenance_5 = enable(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    ext.maintenance_8 = enable(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    ext.hdr_metadata = enable(VK_EXT_HDR_METADATA_EXTENSION_NAME);
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    ext.nv_low_latency2 = enable(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    ext.amd_anti_lag = query.get<vk::PhysicalDeviceAntiLagFeaturesAMD>().antiLag &&
                       enable(VK_AMD_ANTI_LAG_EXTENSION_NAME);
#endif
    ext.buffer_marker = enable(VK_AMD_BUFFER_MARKER_EXTENSION_NAME); // GPU breadcrumbs
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    ext.device_fault = query.get<vk::PhysicalDeviceFaultFeaturesEXT>().deviceFault &&
                       enable(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
#endif
#ifdef VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME
    {
        const char* ssr_vrs = std::getenv("BB_SSR_SHADING_RATE");
        const bool vrs_disabled = ssr_vrs && std::string_view{ssr_vrs} == "1x1";
        if (!vrs_disabled) {
            ext.pipeline_shading_rate =
                query.get<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>()
                    .pipelineFragmentShadingRate &&
                enable(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        }
    }
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    {
        const char* pt_env = std::getenv("BB_PRESENT_TIMING");
        const bool pt_enabled = !(pt_env && pt_env[0] == '0');
        const auto& sm1_feat = query.get<vk::PhysicalDeviceSwapchainMaintenance1FeaturesKHR>();
        const auto& pid2_feat = query.get<vk::PhysicalDevicePresentId2FeaturesKHR>();
        const auto& pt_feat = query.get<vk::PhysicalDevicePresentTimingFeaturesEXT>();
        if (pt_enabled && sm1_feat.swapchainMaintenance1 && pid2_feat.presentId2 &&
            pt_feat.presentTiming &&
            has(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&
            has(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) &&
            has(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) &&
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceSurfaceCapabilities2KHR) {
            enable(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
            enable(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
            enable(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
#ifdef VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME
            if (has(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
                enable(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
            }
#endif
            ext.present_timing = true;
        }
    }
#endif
    // B4 (M1-5): VK_KHR_present_mode_fifo_latest_ready / VK_EXT_present_mode_fifo_latest_ready
    // provides Mailbox-like drop-old-frames VSync on AMD Windows (where Mailbox is not advertised).
    {
        struct FifoLatestReadyFeatures {
            VkStructureType sType = static_cast<VkStructureType>(1000361000);
            void* pNext = nullptr;
            VkBool32 presentModeFifoLatestReady = VK_FALSE;
        };
        const char* flr_ext =
            has("VK_KHR_present_mode_fifo_latest_ready")
                ? "VK_KHR_present_mode_fifo_latest_ready"
                : (has("VK_EXT_present_mode_fifo_latest_ready")
                       ? "VK_EXT_present_mode_fifo_latest_ready"
                       : nullptr);
        if (flr_ext) {
            FifoLatestReadyFeatures flr_query{};
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &flr_query;
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(
                static_cast<VkPhysicalDevice>(physical_device), &f2);
            if (flr_query.presentModeFifoLatestReady && enable(flr_ext)) {
                ext.fifo_latest_ready = true;
            }
        }
    }
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    // D3 (M2-3): VK_GOOGLE_display_timing (gamescope / Steam Deck Game Mode) feeds DisplayLock
    // refresh-cycle fitting and exact desiredPresentTime slot latching.
    {
        const char* dl_env = std::getenv("BB_DISPLAY_LOCK");
        const bool dl_enabled = !(dl_env && dl_env[0] == '0');
        if (dl_enabled) {
            ext.google_display_timing = enable(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        }
    }
#endif
#if defined(_WIN32) && defined(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME)
    // D4 (M2-8): Disallow implicit DXGI fullscreen exclusive promotions on Win32 Borderless so
    // Alt-Tab and overlays never trigger mode-switch stalls or swapchain loss.
    {
        const char* fse_env = std::getenv("BB_FSE_DISALLOW");
        const bool fse_enabled = !(fse_env && fse_env[0] == '0');
        if (fse_enabled) {
            ext.full_screen_exclusive = enable(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
        }
    }
#endif
    // The feedback loop layout only with its dynamic state.
    ext.feedback_loop = has(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
                        has(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
    if (ext.feedback_loop) {
        enable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
        enable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
    }
    ext.depth_range_unrestricted = enable(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    ext.dynamic_state_3 = enable(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    const auto& ds3_feats = query.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    dynamic_color_write_mask = ds3_feats.extendedDynamicState3ColorWriteMask;
    dynamic_depth_clamp_enable = ds3_feats.extendedDynamicState3DepthClampEnable;
    dynamic_rendering_unused_attachments =
        query.get<vk::PhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT>()
            .dynamicRenderingUnusedAttachments;
    ext.unused_attachments = dynamic_rendering_unused_attachments &&
                             enable(VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME);
    ext.custom_border_color = enable(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    ext.depth_clip_control = enable(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    ext.depth_clip_enable = enable(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    ext.vertex_input_dynamic_state = enable(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    ext.list_restart = enable(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    const auto& restart = query.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    list_restart = restart.primitiveTopologyListRestart;
    patch_list_restart = restart.primitiveTopologyPatchListRestart;
    // Barycentrics from AMD's explicit vertex parameters, else the KHR extension.
    ext.explicit_vertex_parameter = enable(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    ext.barycentric = !ext.explicit_vertex_parameter &&
                      enable(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    ext.provoking_vertex = enable(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    ext.stencil_export = enable(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    ext.image_load_store_lod = enable(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    ext.amd_gcn_shader = enable(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    ext.trinary_minmax = enable(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    ext.nv_mixed_samples = enable(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    ext.amd_mixed_samples = enable(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    ext.atomic_float = enable(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    ext.atomic_float2 = enable(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    const auto& atomics = query.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    atomic_float_buffer_minmax = atomics.shaderBufferFloat32AtomicMinMax;
    atomic_float_image_minmax = atomics.shaderImageFloat32AtomicMinMax;
    ext.workgroup_layout = enable(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    const auto& layout = query.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    workgroup_layout_16bit = layout.workgroupMemoryExplicitLayout16BitAccess;
    ext.view_2d_of_3d = enable(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    const auto& views = query.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    view_2d_of_3d = views.image2DViewOf3D && views.sampler2DViewOf3D;
    ext.image_view_min_lod = enable(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    ext.memory_budget = enable(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
#ifdef VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME
    ext.memory_priority =
        query.get<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>().memoryPriority &&
        enable(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
#endif
    // Guest direct memory allocated here and mapped by the runtime (BbGuestMemory), or host
    // memory imported where dma-bufs do not fit (NVIDIA).
    ext.memory_fd = enable(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    ext.dma_buf = ext.memory_fd && enable(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    ext.memory_host = enable(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (const char* env = std::getenv("BB_GUEST_UNCACHED"); env && env[0] == '1') {
        ext.guest_uncached = enable(VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
    }
    // FSR 4: quad derivatives in compute shaders; FSR 4.1.1: mixed float dot products, and
    // FP8 cooperative matrices for its RDNA4 variant (FP16 ones run it emulated, for tests).
    ext.compute_derivatives = enable(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    const auto& derivatives = query.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    derivatives_linear = derivatives.computeDerivativeGroupLinear;
    ext.mixed_float_dot = query.get<vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE>()
                              .shaderMixedFloatDotProductFloat16AccFloat32 &&
                          enable(VK_VALVE_SHADER_MIXED_FLOAT_DOT_PRODUCT_EXTENSION_NAME);
    ext.cooperative_matrix =
        query.get<vk::PhysicalDeviceCooperativeMatrixFeaturesKHR>().cooperativeMatrix &&
        enable(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    ext.float8 = ext.cooperative_matrix &&
                 query.get<vk::PhysicalDeviceShaderFloat8FeaturesEXT>()
                     .shaderFloat8CooperativeMatrix &&
                 enable(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    ext.shader_clock = enable(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    subgroup_clock = query.get<vk::PhysicalDeviceShaderClockFeaturesKHR>().shaderSubgroupClock;

    // Stage 2 (v1.3.9): Optional Hardware Ray Tracing (`VK_KHR_deferred_host_operations` +
    // `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`). Strictly skipped on non-RT GPUs or
    // when `BB_HW_RT=0` (0 overhead, 0 warnings, 1:1 non-RT fallback).
    ray_tracing_disabled_by_env = [] {
        const char* env = std::getenv("BB_HW_RT");
        return env && env[0] == '0' && env[1] == '\0';
    }();
    opacity_micromap_disabled_by_env = [] {
        const char* env = std::getenv("BB_RT_OMM");
        return env && env[0] == '0' && env[1] == '\0';
    }();
    if (ray_tracing_disabled_by_env) {
        std::printf("Hardware RT: disabled via BB_HW_RT=0 (non-RT fallback path)\n");
    } else if (has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
               has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
               has(VK_KHR_RAY_QUERY_EXTENSION_NAME) && vk12_features.bufferDeviceAddress &&
               vk12_features.scalarBlockLayout && features.shaderInt64) {
        vk::FormatProperties3 pos_fp3{};
        vk::FormatProperties2 pos_fp2{.pNext = &pos_fp3};
        physical_device.getFormatProperties2(vk::Format::eR32G32B32Sfloat, &pos_fp2);
        const bool pos_as_vb_supported =
            bool(pos_fp3.bufferFeatures &
                 vk::FormatFeatureFlagBits2::eAccelerationStructureVertexBufferKHR);
        const auto rt_feat_chain =
            physical_device
                .getFeatures2<vk::PhysicalDeviceFeatures2,
                              vk::PhysicalDeviceAccelerationStructureFeaturesKHR,
                              vk::PhysicalDeviceRayQueryFeaturesKHR>();
        const auto& as_feat =
            rt_feat_chain.get<vk::PhysicalDeviceAccelerationStructureFeaturesKHR>();
        const auto& rq_feat = rt_feat_chain.get<vk::PhysicalDeviceRayQueryFeaturesKHR>();
        if (pos_as_vb_supported && as_feat.accelerationStructure && rq_feat.rayQuery) {
            ext.deferred_host_operations = enable(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            ext.acceleration_structure = enable(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            ext.ray_query = enable(VK_KHR_RAY_QUERY_EXTENSION_NAME);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (!opacity_micromap_disabled_by_env &&
                has(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME) && omm_max_4state_subdiv >= 2u) {
                const auto omm_feat_chain =
                    physical_device
                        .getFeatures2<vk::PhysicalDeviceFeatures2,
                                      vk::PhysicalDeviceOpacityMicromapFeaturesEXT>();
                if (omm_feat_chain.get<vk::PhysicalDeviceOpacityMicromapFeaturesEXT>().micromap) {
                    ext.opacity_micromap = enable(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME);
                }
            }
#endif
        }
    }
    if (has(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
        const auto pe_feat =
            physical_device
                .getFeatures2<vk::PhysicalDeviceFeatures2,
                              vk::PhysicalDevicePipelineExecutablePropertiesFeaturesKHR>();
        if (pe_feat.get<vk::PhysicalDevicePipelineExecutablePropertiesFeaturesKHR>()
                .pipelineExecutableInfo) {
            ext.pipeline_executable_properties =
                enable(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
        }
    }

    // Queues: the first graphics family (2 queues when >= 2 available on non-NVIDIA GPUs or
    // BB_PRESENT_OWN_QUEUE=1 so present_scheduler + vkQueuePresentKHR never queue behind
    // draw[N+1] on queue 0); a compute family without graphics for readbacks, dedicated hardware
    // Async Compute overlap, and (when graphics_family has only 1 queue) an optional dedicated
    // present queue candidate verified for surface support by Swapchain.
    const auto families = physical_device.getQueueFamilyProperties();
    {
        std::string qsummary;
        for (u32 fi = 0; fi < u32(families.size()); ++fi) {
            const auto fl = families[fi].queueFlags;
            std::string bits;
            if (fl & vk::QueueFlagBits::eGraphics) bits += 'G';
            if (fl & vk::QueueFlagBits::eCompute) bits += 'C';
            if (fl & vk::QueueFlagBits::eTransfer) bits += 'T';
            if (fl & vk::QueueFlagBits::eSparseBinding) bits += 'S';
            if (fi > 0) qsummary += ' ';
            qsummary += fmt::format("{}({} x{})", fi, bits.empty() ? "-" : bits,
                                    families[fi].queueCount);
        }
        std::printf("Queue families: %s\n", qsummary.c_str());
    }
    const auto graphics = std::ranges::find_if(families, [](const auto& family) {
        return bool(family.queueFlags & vk::QueueFlagBits::eGraphics);
    });
    ASSERT_MSG(graphics != families.end(), "the GPU has no graphics queue");
    graphics_family = u32(graphics - families.begin());
    present_family = graphics_family;
    const bool want_own_present_queue = [&] {
        if (const char* env = std::getenv("BB_PRESENT_OWN_QUEUE"); env && env[0] != '\0') {
            return env[0] != '0';
        }
        // Separate present queue keeps draw[N+1] from stalling vkQueuePresentKHR on modern
        // AMD/Intel Windows WDDM; keep shared graphics queue on NVIDIA (Optimus perf) and on
        // legacy AMD GCN4/5 Windows `amdvlk64.dll <= 2.0.279` where presenting on compute queue
        // family 1 can null-deref inside `IcdPresentBuffers+0x21f6` (refs #113; opt-in via
        // BB_PRESENT_OWN_QUEUE=1).
        return properties.vendorID != 0x10de && !IsLegacyAmdProprietaryGcn();
    }();
    const u32 gfx_queues_created =
        (want_own_present_queue && graphics->queueCount >= 2u) ? 2u : 1u;
    present_queue_dedicated_gfx = (gfx_queues_created >= 2u);
    static constexpr std::array<float, 4> queue_priorities{1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<vk::DeviceQueueCreateInfo> queues{{
        .queueFamilyIndex = graphics_family,
        .queueCount = gfx_queues_created,
        .pQueuePriorities = queue_priorities.data(),
    }};
    const bool want_readback = [] {
        const char* env = std::getenv("BB_READBACK_QUEUE");
        return !env || env[0] != '0';
    }();
    const bool want_async_compute = [] {
        const char* env = std::getenv("BB_ASYNC_COMPUTE");
        return !env || env[0] != '0';
    }();
    const bool want_compute_present_candidate =
        want_own_present_queue && !present_queue_dedicated_gfx;
    u32 compute_queues_created = 0;
    u32 compute_family_idx = NoFamily;
    if (want_readback || want_async_compute || want_compute_present_candidate) {
        const auto compute = std::ranges::find_if(families, [](const auto& family) {
            return !(family.queueFlags & vk::QueueFlagBits::eGraphics) &&
                   (family.queueFlags & vk::QueueFlagBits::eCompute) && family.queueCount > 0;
        });
        if (compute != families.end()) {
            const u32 comp_family = u32(compute - families.begin());
            compute_family_idx = comp_family;
            const u32 wanted = (want_readback ? 1u : 0u) + (want_async_compute ? 1u : 0u) +
                               (want_compute_present_candidate ? 1u : 0u);
            compute_queues_created =
                std::min<u32>(std::min<u32>(wanted, u32(queue_priorities.size())),
                              compute->queueCount);
            if (want_readback) {
                readback_family = comp_family;
            }
            if (want_async_compute) {
                async_compute_family = comp_family;
            }
            queues.push_back({
                .queueFamilyIndex = comp_family,
                .queueCount = compute_queues_created,
                .pQueuePriorities = queue_priorities.data(),
            });
        }
    }

    // The features the port uses, of those the GPU has.
    vk::PhysicalDeviceFeatures2 core{
        .features{
            .robustBufferAccess = features.robustBufferAccess,
            .imageCubeArray = features.imageCubeArray,
            .independentBlend = features.independentBlend,
            .geometryShader = features.geometryShader,
            .tessellationShader = features.tessellationShader,
            .sampleRateShading = features.sampleRateShading,
            .dualSrcBlend = features.dualSrcBlend,
            .logicOp = features.logicOp,
            .multiDrawIndirect = features.multiDrawIndirect,
            .depthClamp = features.depthClamp,
            .depthBiasClamp = features.depthBiasClamp,
            .fillModeNonSolid = features.fillModeNonSolid,
            .depthBounds = features.depthBounds,
            .wideLines = features.wideLines,
            .multiViewport = features.multiViewport,
            .samplerAnisotropy = features.samplerAnisotropy,
            .occlusionQueryPrecise = features.occlusionQueryPrecise, // the game's queries
            .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
            .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
            .shaderImageGatherExtended = features.shaderImageGatherExtended,
            .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
            .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
            .shaderStorageImageWriteWithoutFormat =
                features.shaderStorageImageWriteWithoutFormat, // FSR 3
            .shaderClipDistance = features.shaderClipDistance,
            .shaderFloat64 = features.shaderFloat64,
            .shaderInt64 = features.shaderInt64,
            .shaderInt16 = features.shaderInt16,
            .sparseBinding = features.sparseBinding,
            .sparseResidencyBuffer = features.sparseResidencyBuffer,
            .inheritedQueries = features.inheritedQueries,
        },
    };
    vk::PhysicalDeviceVulkan11Features enable11{
        .storageBuffer16BitAccess = vk11.storageBuffer16BitAccess,
        .shaderDrawParameters = vk11.shaderDrawParameters,
    };
    shader_draw_parameters = bool(vk11.shaderDrawParameters);
    vk::PhysicalDeviceVulkan12Features enable12{
        .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
        .drawIndirectCount = vk12_features.drawIndirectCount,
        .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
        .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
        .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
        .shaderFloat16 = vk12_features.shaderFloat16,
        .shaderInt8 = vk12_features.shaderInt8,
        .descriptorIndexing = vk12_features.descriptorIndexing,
        .shaderSampledImageArrayNonUniformIndexing =
            vk12_features.shaderSampledImageArrayNonUniformIndexing,
        .descriptorBindingSampledImageUpdateAfterBind =
            vk12_features.descriptorBindingSampledImageUpdateAfterBind,
        .descriptorBindingStorageBufferUpdateAfterBind =
            vk12_features.descriptorBindingStorageBufferUpdateAfterBind,
        .descriptorBindingUpdateUnusedWhilePending =
            vk12_features.descriptorBindingUpdateUnusedWhilePending,
        .descriptorBindingPartiallyBound = vk12_features.descriptorBindingPartiallyBound,
        .runtimeDescriptorArray = vk12_features.runtimeDescriptorArray,
        .scalarBlockLayout = vk12_features.scalarBlockLayout,
        .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
        .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
        .hostQueryReset = vk12_features.hostQueryReset,
        .timelineSemaphore = vk12_features.timelineSemaphore,
        .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
        .vulkanMemoryModel = vk12_features.vulkanMemoryModel,
        .vulkanMemoryModelDeviceScope = vk12_features.vulkanMemoryModelDeviceScope,
        .shaderOutputLayer = vk12_features.shaderOutputLayer,
    };
    vk::PhysicalDeviceVulkan13Features enable13{
        .robustImageAccess = vk13_features.robustImageAccess,
        .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
        .subgroupSizeControl = vk13_features.subgroupSizeControl,
        .computeFullSubgroups = vk13_features.computeFullSubgroups,
        .synchronization2 = vk13_features.synchronization2,
        .dynamicRendering = vk13_features.dynamicRendering,
        .shaderIntegerDotProduct = vk13_features.shaderIntegerDotProduct,
        .maintenance4 = vk13_features.maintenance4,
    };
    vk::PhysicalDeviceRobustness2FeaturesEXT robust{
        .robustBufferAccess2 = true, .robustImageAccess2 = true, .nullDescriptor = true};
    vk::PhysicalDeviceVertexAttributeDivisorFeatures divisor{
        .vertexAttributeInstanceRateDivisor = true};
    vk::PhysicalDeviceCustomBorderColorFeaturesEXT border{
        .customBorderColors = true, .customBorderColorWithoutFormat = true};
    vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT dynamic3{
        .extendedDynamicState3DepthClampEnable = dynamic_depth_clamp_enable,
        .extendedDynamicState3ColorWriteMask = dynamic_color_write_mask};
    vk::PhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT unused_attachments{
        .dynamicRenderingUnusedAttachments = true};
    vk::PhysicalDeviceDepthClipControlFeaturesEXT clip_control{.depthClipControl = true};
    vk::PhysicalDeviceDepthClipEnableFeaturesEXT clip_enable{.depthClipEnable = true};
    vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT vertex_input{
        .vertexInputDynamicState = true};
    vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT list_restart_enable{
        .primitiveTopologyListRestart = list_restart,
        .primitiveTopologyPatchListRestart = patch_list_restart};
    vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR barycentric{
        .fragmentShaderBarycentric = true};
    vk::PhysicalDeviceProvokingVertexFeaturesEXT provoking{.provokingVertexLast = true};
    vk::PhysicalDeviceMaintenance5FeaturesKHR maintenance5{.maintenance5 = true};
    vk::PhysicalDeviceMaintenance8FeaturesKHR maintenance8{.maintenance8 = true};
    vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT feedback_layout{
        .attachmentFeedbackLoopLayout = true};
    vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT feedback_state{
        .attachmentFeedbackLoopDynamicState = true};
    vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT atomic2{
        .shaderBufferFloat32AtomicMinMax = atomic_float_buffer_minmax,
        .shaderImageFloat32AtomicMinMax = atomic_float_image_minmax};
    vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR workgroup{
        .workgroupMemoryExplicitLayout = layout.workgroupMemoryExplicitLayout,
        .workgroupMemoryExplicitLayoutScalarBlockLayout =
            layout.workgroupMemoryExplicitLayoutScalarBlockLayout,
        .workgroupMemoryExplicitLayout16BitAccess = workgroup_layout_16bit};
    vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT view3d{
        .image2DViewOf3D = views.image2DViewOf3D, .sampler2DViewOf3D = views.sampler2DViewOf3D};
    vk::PhysicalDeviceImageViewMinLodFeaturesEXT min_lod{.minLod = true};
    vk::PhysicalDeviceShaderClockFeaturesKHR clock{.shaderSubgroupClock = subgroup_clock};
    vk::PhysicalDeviceAccelerationStructureFeaturesKHR accel_struct_enable{
        .accelerationStructure = true};
    vk::PhysicalDeviceRayQueryFeaturesKHR ray_query_enable{.rayQuery = true};
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    vk::PhysicalDeviceOpacityMicromapFeaturesEXT opacity_micromap_enable{.micromap = true};
#endif
    vk::PhysicalDevicePipelineExecutablePropertiesFeaturesKHR pipe_exec_enable{
        .pipelineExecutableInfo = true};
    vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives_enable{
        .computeDerivativeGroupQuads = derivatives.computeDerivativeGroupQuads,
        .computeDerivativeGroupLinear = derivatives_linear};
    vk::PhysicalDeviceShaderMixedFloatDotProductFeaturesVALVE mixed_dot{
        .shaderMixedFloatDotProductFloat16AccFloat32 = true};
    vk::PhysicalDeviceCooperativeMatrixFeaturesKHR matrix{.cooperativeMatrix = true};
    vk::PhysicalDeviceShaderFloat8FeaturesEXT float8{.shaderFloat8 = true,
                                                      .shaderFloat8CooperativeMatrix = true};
    vk::PhysicalDeviceCoherentMemoryFeaturesAMD coherent{.deviceCoherentMemory = true};
#ifdef VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME
    vk::PhysicalDeviceMemoryPriorityFeaturesEXT memory_priority_features{.memoryPriority = true};
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    vk::PhysicalDeviceAntiLagFeaturesAMD anti_lag{.antiLag = true};
#endif
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    vk::PhysicalDeviceFaultFeaturesEXT device_fault_features{.deviceFault = true};
#endif
#ifdef VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME
    vk::PhysicalDeviceFragmentShadingRateFeaturesKHR shading_rate_features{
        .pipelineFragmentShadingRate = true};
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    vk::PhysicalDeviceSwapchainMaintenance1FeaturesKHR swapchain_maint1_features{
        .swapchainMaintenance1 = true};
    vk::PhysicalDevicePresentId2FeaturesKHR present_id2_features{.presentId2 = true};
    vk::PhysicalDevicePresentTimingFeaturesEXT present_timing_features{.presentTiming = true};
#endif
    struct FifoLatestReadyEnable {
        VkStructureType sType = static_cast<VkStructureType>(1000361000);
        void* pNext = nullptr;
        VkBool32 presentModeFifoLatestReady = VK_TRUE;
    } fifo_latest_ready_features{};

    vk::DeviceCreateInfo create_info{
        .queueCreateInfoCount = u32(queues.size()),
        .pQueueCreateInfos = queues.data(),
    };
    void** tail = const_cast<void**>(&create_info.pNext);
    Link(tail, core);
    Link(tail, enable11);
    Link(tail, enable12);
    Link(tail, enable13);
    Link(tail, robust);
    Link(tail, divisor);
    const auto link_if = [&](bool on, auto& features) {
        if (on) {
            Link(tail, features);
        }
    };
    link_if(ext.custom_border_color, border);
    link_if(ext.dynamic_state_3, dynamic3);
    link_if(ext.unused_attachments, unused_attachments);
    link_if(ext.depth_clip_control, clip_control);
    link_if(ext.depth_clip_enable, clip_enable);
    link_if(ext.vertex_input_dynamic_state, vertex_input);
    link_if(ext.list_restart, list_restart_enable);
    link_if(ext.barycentric, barycentric);
    link_if(ext.provoking_vertex, provoking);
    link_if(ext.maintenance_5, maintenance5);
    link_if(ext.maintenance_8, maintenance8);
    link_if(ext.feedback_loop, feedback_layout);
    link_if(ext.feedback_loop, feedback_state);
    link_if(ext.atomic_float2, atomic2);
    link_if(ext.workgroup_layout, workgroup);
    link_if(ext.view_2d_of_3d, view3d);
    link_if(ext.image_view_min_lod, min_lod);
    link_if(ext.shader_clock, clock);
    link_if(ext.acceleration_structure, accel_struct_enable);
    link_if(ext.ray_query, ray_query_enable);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    link_if(ext.opacity_micromap, opacity_micromap_enable);
#endif
    link_if(ext.pipeline_executable_properties, pipe_exec_enable);
    link_if(ext.compute_derivatives, derivatives_enable);
    link_if(ext.mixed_float_dot, mixed_dot);
    link_if(ext.cooperative_matrix, matrix);
    link_if(ext.float8, float8);
    link_if(ext.guest_uncached, coherent);
#ifdef VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME
    link_if(ext.memory_priority, memory_priority_features);
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    link_if(ext.amd_anti_lag, anti_lag);
#endif
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    link_if(ext.device_fault, device_fault_features);
#endif
#ifdef VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME
    link_if(ext.pipeline_shading_rate, shading_rate_features);
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    link_if(ext.present_timing, swapchain_maint1_features);
    link_if(ext.present_timing, present_id2_features);
    link_if(ext.present_timing, present_timing_features);
#endif
    link_if(ext.fifo_latest_ready, fifo_latest_ready_features);

    // DLSS (optional bridge library) needs its own device extensions on NVIDIA GPUs.
    const size_t own_extensions = enabled.size();
    void** const before_dlss_tail = tail;
    vk::PhysicalDeviceOpticalFlowFeaturesNV optical_flow{.opticalFlow = true};
    Dlss* dlss = Dlss::Get();
    if (dlss) {
        std::vector<const char*> dlss_extensions;
        dlss->AppendDeviceExtensions(*instance, physical_device, dlss_extensions);
        bool has_optical_flow = false;
        for (const char* name : dlss_extensions) {
            if (std::string_view{name} == VK_NV_OPTICAL_FLOW_EXTENSION_NAME) {
                has_optical_flow = true;
            }
            if (std::ranges::none_of(enabled,
                                     [&](const char* e) { return std::string_view{e} == name; })) {
                enabled.push_back(name);
            }
        }
        if (has_optical_flow) {
            Link(tail, optical_flow);
        }
    }
    const auto create = [&] {
        create_info.enabledExtensionCount = u32(enabled.size());
        create_info.ppEnabledExtensionNames = enabled.data();
        return physical_device.createDeviceUnique(create_info);
    };
    auto created = create();
    if (created.result != vk::Result::eSuccess && enabled.size() > own_extensions) {
        // The driver advertises NGX's extensions, but they need what the system may lack
        // (libcuda.so.1 where the AppImage's loader looks, the NVIDIA UVM module):
        // ErrorInitializationFailed. DLSS is optional: again without them (#135, #147).
        LOG_WARNING(Render_Vulkan, "Device creation with the DLSS extensions failed ({}): "
                    "again without them", vk::to_string(created.result));
        if (dlss) {
            dlss->Disable("the Vulkan device does not start with NGX's extensions: NVIDIA's "
                          "libcuda.so.1 or the nvidia-uvm module is missing");
        }
        *before_dlss_tail = nullptr;
        tail = before_dlss_tail;
        enabled.resize(own_extensions);
        created = create();
    }
    device = Check<"create the Vulkan device">(std::move(created));
    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
    if (ext.deferred_host_operations && ext.acceleration_structure && ext.ray_query) {
        const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
        const bool dispatch_ok =
            (d.vkCreateAccelerationStructureKHR != nullptr) &&
            (d.vkDestroyAccelerationStructureKHR != nullptr) &&
            (d.vkGetAccelerationStructureBuildSizesKHR != nullptr) &&
            (d.vkCmdBuildAccelerationStructuresKHR != nullptr) &&
            (d.vkCmdCopyAccelerationStructureKHR != nullptr) &&
            (d.vkGetAccelerationStructureDeviceAddressKHR != nullptr) &&
            (d.vkCmdWriteAccelerationStructuresPropertiesKHR != nullptr);
        if (dispatch_ok) {
            ray_tracing_supported = true;
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (ext.opacity_micromap) {
                const bool omm_dispatch_ok =
                    (d.vkCreateMicromapEXT != nullptr) &&
                    (d.vkDestroyMicromapEXT != nullptr) &&
                    (d.vkGetMicromapBuildSizesEXT != nullptr) &&
                    (d.vkCmdBuildMicromapsEXT != nullptr);
                if (omm_dispatch_ok) {
                    opacity_micromap_supported = true;
                } else {
                    LOG_WARNING(Render_Vulkan,
                                "VK_EXT_opacity_micromap enabled, but EXT dispatch pointers "
                                "failed to load; falling back to non-OMM cutout traversal");
                }
            }
#endif
            const char* omm_str = opacity_micromap_supported
                                      ? "OMM=ON"
                                      : (opacity_micromap_disabled_by_env ? "OMM=OFF(BB_RT_OMM=0)"
                                                                          : "OMM=N/A");
            const char* ser_str = rt_ser_capable
                                      ? "SER=CAPABLE(RayGen-only)"
                                      : "SER=N/A";
            std::printf("Hardware RT: VK_KHR_acceleration_structure + VK_KHR_ray_query ready "
                        "(scratchAlign=%u, maxInst=%llu, maxPrim=%llu | %s[max4State=%u] | %s)\n",
                        MinAccelScratchOffsetAlignment(),
                        static_cast<unsigned long long>(accel_struct_props.maxInstanceCount),
                        static_cast<unsigned long long>(accel_struct_props.maxPrimitiveCount),
                        omm_str, omm_max_4state_subdiv, ser_str);
        } else {
            LOG_WARNING(Render_Vulkan,
                        "Hardware RT extensions enabled, but one or more KHR dispatch pointers "
                        "failed to load; disabling HW RT cleanly");
        }
    }
    const vk::DescriptorSetLayoutBinding motion_addr_binding{
        .binding = 0u,
        .descriptorType = vk::DescriptorType::eUniformBuffer,
        .descriptorCount = 1u,
        .stageFlags = vk::ShaderStageFlagBits::eVertex,
    };
    motion_addr_set_layout = Check<"create motion address set layout">(
        device->createDescriptorSetLayoutUnique({
            .bindingCount = 1u,
            .pBindings = &motion_addr_binding,
        }));
    // An extension the driver lists and enables but whose commands it does not resolve counts
    // as missing: calling them jumped to address 0 (NVIDIA 595, #161; Intel ANV, #177).
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const auto require = [](bool& flag, const void* command, const char* name) {
        if (flag && !command) {
            LOG_WARNING(Render_Vulkan, "{} is enabled but its commands are not resolved: off",
                        name);
            flag = false;
        }
    };
    require(ext.buffer_marker, reinterpret_cast<const void*>(dispatch.vkCmdWriteBufferMarkerAMD),
            VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    require(ext.vertex_input_dynamic_state,
            reinterpret_cast<const void*>(dispatch.vkCmdSetVertexInputEXT),
            VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    require(ext.dynamic_state_3,
            reinterpret_cast<const void*>(dispatch.vkCmdSetColorWriteMaskEXT),
            VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    require(ext.memory_fd, reinterpret_cast<const void*>(dispatch.vkGetMemoryFdKHR),
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    ext.dma_buf = ext.dma_buf && ext.memory_fd;
    require(ext.memory_host,
            reinterpret_cast<const void*>(dispatch.vkGetMemoryHostPointerPropertiesEXT),
            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    require(ext.nv_low_latency2,
            reinterpret_cast<const void*>(dispatch.vkSetLatencySleepModeNV),
            VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    require(ext.nv_low_latency2,
            reinterpret_cast<const void*>(dispatch.vkLatencySleepNV),
            VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    require(ext.nv_low_latency2,
            reinterpret_cast<const void*>(dispatch.vkSetLatencyMarkerNV),
            VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    require(ext.amd_anti_lag,
            reinterpret_cast<const void*>(dispatch.vkAntiLagUpdateAMD),
            VK_AMD_ANTI_LAG_EXTENSION_NAME);
#endif
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    require(ext.device_fault,
            reinterpret_cast<const void*>(dispatch.vkGetDeviceFaultInfoEXT),
            VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    require(ext.present_timing,
            reinterpret_cast<const void*>(dispatch.vkSetSwapchainPresentTimingQueueSizeEXT),
            VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
    require(ext.present_timing,
            reinterpret_cast<const void*>(dispatch.vkGetSwapchainTimingPropertiesEXT),
            VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
    require(ext.present_timing,
            reinterpret_cast<const void*>(dispatch.vkGetSwapchainTimeDomainPropertiesEXT),
            VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
    require(ext.present_timing,
            reinterpret_cast<const void*>(dispatch.vkGetPastPresentationTimingEXT),
            VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
#endif
    ASSERT_MSG(dispatch.vkCmdPushDescriptorSetKHR,
               "the driver does not resolve vkCmdPushDescriptorSetKHR (VK_KHR_push_descriptor)");
    if (dlss) {
        dlss->Initialize(*instance, physical_device, *device);
    }
    graphics_queue = device->getQueue(graphics_family, 0);
    if (present_queue_dedicated_gfx) {
        present_queue = device->getQueue(graphics_family, 1);
        std::printf("Present queue: family %u queue 1 (dedicated vkQueuePresentKHR; blits strict-ordered on q0, BB_PRESENT_OWN_QUEUE=0 to share)\n",
                    graphics_family);
    } else {
        present_queue = graphics_queue;
    }
    if (readback_family != NoFamily) {
        readback_queue = device->getQueue(readback_family, 0);
        LOG_INFO(Render_Vulkan, "Readback queue: family {}", readback_family);
    }
    if (async_compute_family != NoFamily) {
        const bool dedicated_second = (readback_family != NoFamily && compute_queues_created >= 2u);
        const u32 queue_idx = dedicated_second ? 1u : 0u;
        async_compute_queue = device->getQueue(async_compute_family, queue_idx);
        async_compute_shared_with_readback = (readback_family != NoFamily && !dedicated_second);
        std::printf("Async compute queue: family %u queue %u (%s, BB_ASYNC_COMPUTE=0 to disable)\n",
                    async_compute_family, queue_idx,
                    async_compute_shared_with_readback ? "shared-mutex" : "dedicated");
        if (async_compute_queue && async_compute_family != graphics_family) {
            gfx_async_families = {graphics_family, async_compute_family};
            const char* env_bloom = std::getenv("BB_ASYNC_POSTFX_BLOOM");
            const bool bloom_enabled =
                env_bloom ? (env_bloom[0] != '0')
#ifdef _WIN32
                          : false;
#else
                          : (BbThreads::Available() > 8u);
#endif
            // Avoid disabling AMD RDNA DCC on FP16 color render targets unless explicitly forced.
            const bool vendor_ok =
                (properties.vendorID != 0x1002u) || (env_bloom && env_bloom[0] != '0');
            share_hdr_with_async_compute = bloom_enabled && vendor_ok;
        }
    }
    if (want_compute_present_candidate && compute_family_idx != NoFamily &&
        compute_queues_created >= 1u) {
        const u32 base_comp_used = (readback_family != NoFamily ? 1u : 0u) +
                                   (async_compute_family != NoFamily ? 1u : 0u);
        present_candidate_family = compute_family_idx;
        if (compute_queues_created > base_comp_used) {
            present_candidate_queue = device->getQueue(compute_family_idx, base_comp_used);
            present_candidate_shared_with_readback = false;
        } else if (readback_family != NoFamily) {
            // Share queue 0 with FastReadback (0/f in steady gameplay, never submits draw[N+1])
            // under shared_compute_queue_mutex so vkQueuePresentKHR stays off graphics_queue.
            present_candidate_queue = readback_queue;
            present_candidate_shared_with_readback = true;
        } else {
            present_candidate_family = NoFamily;
        }
    }
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions{
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };
    // Device memory taken and given back per frame (BB_FRAME_LOG alloc_mb).
    static const VmaDeviceMemoryCallbacks callbacks{
        .pfnAllocate = [](VmaAllocator, uint32_t, VkDeviceMemory, VkDeviceSize size, void*) {
            BbStats::device_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
        },
        .pfnFree = [](VmaAllocator, uint32_t, VkDeviceMemory, VkDeviceSize size, void*) {
            BbStats::device_free_bytes.fetch_add(size, std::memory_order_relaxed);
        },
    };
    // 64 MiB blocks (VMA's default is 256): a block goes back to the driver only once empty,
    // and images freed here and there (the texture collector) left big blocks mostly empty
    // and held. BB_VMA_BLOCK_MB=N. On <= 4.5 GiB discrete GPUs use 16 MiB blocks (32 MiB on
    // <= 6.5 GiB 6 GB cards) so freed textures/targets return whole blocks to WDDM with minimal
    // fragmentation holes.
    const VkDeviceSize block_size = [this] {
        const char* env = std::getenv("BB_VMA_BLOCK_MB");
        if (env && *env) {
            return VkDeviceSize(std::max(1ul, std::strtoul(env, nullptr, 10))) << 20;
        }
        if (IsLowVramDevice()) {
            return VkDeviceSize(16ul) << 20;
        }
        constexpr u64 kMidVram65GiB = (6ULL << 30) + (512ULL << 20);
        if (!IsIntegrated() && physical_vram_bytes > 0 && physical_vram_bytes <= kMidVram65GiB) {
            return VkDeviceSize(32ul) << 20;
        }
        return VkDeviceSize(64ul) << 20;
    }();
    VmaAllocatorCreateFlags vma_flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    if (ext.memory_priority) {
        vma_flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
    }
    const VmaAllocatorCreateInfo info{
        .flags = vma_flags,
        .physicalDevice = physical_device,
        .device = *device,
        .preferredLargeHeapBlockSize = block_size,
        .pDeviceMemoryCallbacks = &callbacks,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };
    Check<"create the memory allocator">(vk::Result(vmaCreateAllocator(&info, &allocator)));

    // Create two clean 16 MiB ping-pong pools exclusively for world 2D BC textures so live
    // Texture Quality resizing never fragments shared 64 MiB VMA blocks and returns freed VRAM
    // blocks immediately to the GPU driver.
    VkImageCreateInfo sample_bc_ci{};
    sample_bc_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    sample_bc_ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT |
                         (block_texel_view ? VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT : 0u);
    sample_bc_ci.imageType = VK_IMAGE_TYPE_2D;
    sample_bc_ci.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    sample_bc_ci.extent = {256, 256, 1};
    sample_bc_ci.mipLevels = 9;
    sample_bc_ci.arrayLayers = 1;
    sample_bc_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    sample_bc_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    sample_bc_ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_SAMPLED_BIT;
    sample_bc_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo sample_alloc_ci{};
    sample_alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    uint32_t bc_mem_type = 0;
    if (vmaFindMemoryTypeIndexForImageInfo(allocator, &sample_bc_ci, &sample_alloc_ci,
                                           &bc_mem_type) == VK_SUCCESS) {
        VmaPoolCreateInfo pool_ci{};
        pool_ci.memoryTypeIndex = bc_mem_type;
        pool_ci.blockSize = 16ull << 20;
        pool_ci.minBlockCount = 0;
        pool_ci.maxBlockCount = 0;
        // Streamed 2D world BC textures yield VRAM before active render/depth targets on WDDM.
        pool_ci.priority = 0.25f;
        for (VmaPool& pool : world_bc_pools) {
            if (vmaCreatePool(allocator, &pool_ci, &pool) != VK_SUCCESS) {
                pool = VK_NULL_HANDLE;
            }
        }
    }
    stats_instance = this;
}

void VmaDeviceUsage(u64& block_bytes, u64& allocation_bytes) {
    block_bytes = allocation_bytes = 0;
    if (!stats_instance) {
        return;
    }
    const auto& memory = stats_instance->GetMemoryProperties();
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(stats_instance->GetAllocator(), budgets.data());
    for (u32 heap = 0; heap < memory.memoryHeapCount; ++heap) {
        if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            block_bytes += budgets[heap].statistics.blockBytes;
            allocation_bytes += budgets[heap].statistics.allocationBytes;
        }
    }
}

void VmaProcessMemoryUsage(u64& vram_bytes, u64& gtt_bytes) {
    vram_bytes = gtt_bytes = 0;
    if (!stats_instance) {
        return;
    }
    const auto& memory = stats_instance->GetMemoryProperties();
    if (stats_instance->CanReportMemoryUsage()) {
        vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        vk::PhysicalDeviceMemoryProperties2 props{.pNext = &budget};
        stats_instance->GetPhysicalDevice().getMemoryProperties2(&props);
        for (u32 heap = 0; heap < memory.memoryHeapCount; ++heap) {
            if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
                vram_bytes += budget.heapUsage[heap];
            } else {
                gtt_bytes += budget.heapUsage[heap];
            }
        }
        return;
    }
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(stats_instance->GetAllocator(), budgets.data());
    for (u32 heap = 0; heap < memory.memoryHeapCount; ++heap) {
        if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
            vram_bytes += budgets[heap].usage;
        } else {
            gtt_bytes += budgets[heap].usage;
        }
    }
}

void Instance::ComputeMemoryBudget() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props{.pNext = ext.memory_budget ? &budget : nullptr};
    physical_device.getMemoryProperties2(&props);
    const auto& heaps = props.memoryProperties;
    u64 initial_usage = 0;
    u64 local_memory = 0;
    for (u32 i = 0; i < heaps.memoryHeapCount; ++i) {
        const bool local = bool(heaps.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal);
        if (!local && !IsIntegrated()) {
            continue; // system memory of discrete GPUs does not count
        }
        counted_heaps.push_back(i);
        local_memory += local ? heaps.memoryHeaps[i].size : 0;
        if (ext.memory_budget) {
            initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
        } else {
            total_memory_budget += heaps.memoryHeaps[i].size;
        }
    }
    if (VramLimit() != 0) {
        total_memory_budget = std::min(total_memory_budget, VramLimit());
    }
    if (!IsIntegrated()) {
        // Some for the system.
        total_memory_budget -= std::min<u64>(total_memory_budget / 8, 1_GB);
        const u64 effective_vram =
            (VramLimit() != 0) ? std::min(local_memory, VramLimit()) : local_memory;
        BbSettings::ConfigureVramDefaults(effective_vram);
        return;
    }
    // At least 8 GiB left for the system on integrated GPUs.
    const s64 available = s64(total_memory_budget - initial_usage);
    total_memory_budget = u64(std::max<s64>(available - s64(8_GB), s64(local_memory)));
    if (VramLimit() != 0) {
        total_memory_budget = std::min(total_memory_budget, VramLimit());
    }
    BbSettings::ConfigureVramDefaults(total_memory_budget);
}

u64 Instance::GetDeviceMemoryUsage() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props{.pNext = &budget};
    physical_device.getMemoryProperties2(&props);
    u64 usage = 0;
    for (const u32 heap : counted_heaps) {
        usage += budget.heapUsage[heap];
    }
    return usage;
}

u64 Instance::GetDeviceMemoryBudgetNow() const {
    return GetDeviceMemoryUsageAndBudget().second;
}

std::pair<u64, u64> Instance::GetDeviceMemoryUsageAndBudget() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props{.pNext = &budget};
    physical_device.getMemoryProperties2(&props);
    u64 usage = 0;
    u64 total = 0;
    for (const u32 heap : counted_heaps) {
        usage += budget.heapUsage[heap];
        total += budget.heapBudget[heap];
    }
    const u64 cap = VramLimit() != 0 ? std::min(total, VramLimit()) : total;
    return {usage, cap};
}

void Instance::ReadFormats() {
    const auto read = [&](vk::Format format) {
        if (!format_features.contains(format)) {
            vk::FormatProperties3 props3{};
            vk::FormatProperties2 props2{.pNext = &props3};
            physical_device.getFormatProperties2(format, &props2);
            format_features.emplace(format,
                                    props3.optimalTilingFeatures | props3.bufferFeatures);
        }
    };
    for (const auto& format : GcnToVk::SurfaceFormats()) {
        read(format.vk_format);
    }
    for (const auto& format : GcnToVk::DepthFormats()) {
        read(format.vk_format);
    }
    // Stand-ins and the presenter's formats.
    for (const auto format : {vk::Format::eA2R10G10B10UnormPack32, vk::Format::eB8G8R8A8Unorm,
                              vk::Format::eB8G8R8A8Srgb, vk::Format::eD24UnormS8Uint,
                              vk::Format::eD32SfloatS8Uint, vk::Format::eR8Unorm,
                              vk::Format::eR8G8Unorm}) {
        read(format);
    }

    // Views of other formats on block compressed images.
    const auto block_view = physical_device.getImageFormatProperties2(vk::PhysicalDeviceImageFormatInfo2{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    });
    block_texel_view = block_view.result == vk::Result::eSuccess;

    static const bool verbose_formats = [] {
        const char* e = std::getenv("BB_VERBOSE_STATS");
        return e && e[0] == '1';
    }();
    if (verbose_formats) {
        for (const auto& format : GcnToVk::SurfaceFormats()) {
            if (!IsFormatSupported(format.vk_format, format.flags)) {
                LOG_WARNING(Render_Vulkan, "Format {} (data {}, number {}) lacks {}",
                            vk::to_string(format.vk_format), u32(format.data_format),
                            u32(format.number_format),
                            vk::to_string(format.flags & ~FormatFeatures(format.vk_format)));
            }
        }
        for (const auto& format : GcnToVk::DepthFormats()) {
            if (!IsFormatSupported(format.vk_format, format.flags)) {
                LOG_WARNING(Render_Vulkan, "Depth format {} (z {}, stencil {}) lacks {}",
                            vk::to_string(format.vk_format), u32(format.z_format),
                            u32(format.stencil_format),
                            vk::to_string(format.flags & ~FormatFeatures(format.vk_format)));
            }
        }
    }
}

vk::FormatFeatureFlags2 Instance::FormatFeatures(vk::Format format) const {
    if (const auto it = format_features.find(format); it != format_features.end()) {
        return it->second;
    }
    // Not among the GCN formats: asked of the driver (rare; not cached, the table is shared).
    vk::FormatProperties3 props3{};
    vk::FormatProperties2 props2{.pNext = &props3};
    physical_device.getFormatProperties2(format, &props2);
    return props3.optimalTilingFeatures | props3.bufferFeatures;
}

bool Instance::IsFormatSupported(vk::Format format, vk::FormatFeatureFlags2 flags) const {
    return format == vk::Format::eUndefined || (FormatFeatures(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(vk::Format format, vk::FormatFeatureFlags2 flags) const {
    if (IsFormatSupported(format, flags)) [[likely]] {
        return format;
    }
    const auto first_supported = [&](std::initializer_list<vk::Format> candidates) {
        for (const auto candidate : candidates) {
            if (IsFormatSupported(candidate, flags)) {
                return candidate;
            }
        }
        return format;
    };
    switch (format) {
    case vk::Format::eD16UnormS8Uint:
        return first_supported({vk::Format::eD24UnormS8Uint, vk::Format::eD32SfloatS8Uint});
    case vk::Format::eR8Srgb:
        return first_supported({vk::Format::eR8Unorm});
    case vk::Format::eR8G8Srgb:
        return first_supported({vk::Format::eR8G8Unorm});
    default:
        return format;
    }
}

} // namespace Vulkan
