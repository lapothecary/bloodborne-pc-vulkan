// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), bbport contributors
// SPDX-License-Identifier: MIT
//
// C interface between bbport and the DLSS bridge (libbbport_dlss.so / bbport_dlss.dll). The port
// contains no NVIDIA code: it loads the bridge at run time when it is present (next to bb-probe,
// with NVIDIA's libnvidia-ngx-dlss.so.<version> / nvngx_dlss.dll) and keeps
// its other upscalers when it is absent. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR.

#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BBPORT_DLSS_BRIDGE_ABI 3

typedef void (*BbDlssLogFn)(int warning, const char* message);

typedef struct BbDlssImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width;
    uint32_t height;
} BbDlssImage;

typedef struct BbDlssFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality; // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;
    uint32_t preset; // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = driver default
    int32_t hdr;     // 1: linear HDR colour with automatic exposure, 0: tonemapped colour
} BbDlssFeature;

typedef struct BbDlssEvaluate {
    BbDlssImage color;  // sampled
    BbDlssImage depth;  // sampled, hardware depth
    BbDlssImage motion; // sampled, render-resolution pixels, current to previous
    BbDlssImage output; // storage, general layout
    float jitter_x;
    float jitter_y;
    int32_t reset;
    float frame_ms;
    float sharpness; // 0..1; 0 leaves the output unsharpened
} BbDlssEvaluate;

typedef struct BbDlssFgFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t backbuffer_width;
    uint32_t backbuffer_height;
    VkFormat backbuffer_format;
    int32_t dynamic_resolution;
    int32_t depth_inverted;
    int32_t hdr;
} BbDlssFgFeature;

typedef struct BbDlssFgEvaluate {
    BbDlssImage backbuffer; // sampled (rendered backbuffer or HUDless base)
    BbDlssImage depth;      // sampled, hardware depth
    BbDlssImage motion;     // sampled, render-resolution pixels
    BbDlssImage hudless;    // optional HUDless color (if unused, pass empty image)
    BbDlssImage output;     // storage, interpolated frame output
    uint64_t frame_id;      // monotonically increasing per real frame
    uint32_t multi_frame_count; // 1 = 2x, 2 = 3x, 3 = 4x
    uint32_t multi_frame_index; // 1..multi_frame_count
    int32_t reset;
    int32_t depth_inverted;
    int32_t hdr;
    int32_t camera_motion_included;
    uint32_t render_subrect_width;
    uint32_t render_subrect_height;
    float jitter_x;
    float jitter_y;
    float mv_scale_x;
    float mv_scale_y;
    float camera_pos[3];
    float camera_up[3];
    float camera_right[3];
    float camera_fwd[3];
    float camera_near;
    float camera_far;
    float camera_fov;
    float camera_aspect;
    float camera_view_to_clip[16];
    float clip_to_camera_view[16];
    float clip_to_prev_clip[16];
    float prev_clip_to_clip[16];
    float clip_to_lens_clip[16];
} BbDlssFgEvaluate;

typedef struct BbDlssRrFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality;          // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;   // 0 standard depth, 1 reversed depth
    uint32_t preset;          // NVSDK_NGX_RayReconstruction_Hint_Render_Preset (0 Default, 4 D, 5 E, 6 F)
    int32_t hdr;              // 1: linear HDR color, 0: tonemapped color
    int32_t roughness_packed; // 1: roughness in normals.w (Packed), 0: separate roughness image
} BbDlssRrFeature;

typedef struct BbDlssRrEvaluate {
    BbDlssImage color;                 // sampled, linear HDR noisy scene color
    BbDlssImage depth;                 // sampled, hardware depth
    BbDlssImage motion;                // sampled, render-resolution pixels, current to previous
    BbDlssImage diffuse_albedo;        // sampled, linear diffuse albedo (non-sRGB)
    BbDlssImage specular_albedo;       // sampled, linear specular albedo (EnvBRDFApprox2, non-sRGB)
    BbDlssImage normals;               // sampled, world-space normals [-1,1] (+ roughness in .w if packed)
    BbDlssImage roughness;             // optional sampled linear roughness (unused if roughness_packed=1)
    BbDlssImage specular_hit_distance; // optional sampled world-space specular hit distance (R16F)
    BbDlssImage output;                // storage, general layout
    float jitter_x;
    float jitter_y;
    int32_t reset;
    float frame_ms;
    int32_t has_matrices;              // 1 if world_to_view & view_to_clip are populated
    float world_to_view[16];           // Row-major left-multiply World -> View
    float view_to_clip[16];            // Row-major left-multiply View -> Clip (+Y up)
} BbDlssRrEvaluate;

typedef struct BbDlssApi {
    uint32_t abi;
    // wchar_t paths (NGX's type): the directory with NVIDIA's DLSS library, and a writable data
    // directory.
    int32_t (*Configure)(const wchar_t* dll_directory, const wchar_t* data_directory,
                         BbDlssLogFn log);
    // Vulkan extensions NGX needs. The arrays stay valid until Shutdown.
    int32_t (*InstanceExtensions)(uint32_t* count, const VkExtensionProperties** extensions);
    int32_t (*DeviceExtensions)(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                                const VkExtensionProperties** extensions);
    int32_t (*Initialize)(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr get_instance_proc,
                          PFN_vkGetDeviceProcAddr get_device_proc);
    int32_t (*CreateFeature)(VkCommandBuffer command, const BbDlssFeature* feature);
    int32_t (*Evaluate)(VkCommandBuffer command, const BbDlssEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*ReleaseFeature)(void);
    void (*Shutdown)(void);
    // ABI 2 additions: multi-directory DLL discovery and DLSS-G Frame Generation.
    int32_t (*ConfigureEx)(const wchar_t* const* dll_directories, uint32_t dll_directory_count,
                           const wchar_t* data_directory, BbDlssLogFn log);
    int32_t (*FgAvailable)(uint32_t* out_max_multi_frame);
    int32_t (*FgCreate)(VkCommandBuffer command, const BbDlssFgFeature* feature);
    int32_t (*FgEvaluate)(VkCommandBuffer command, const BbDlssFgEvaluate* evaluate);
    void (*FgRelease)(void);
    // ABI 3 additions: DLSS-D Ray Reconstruction (NVSDK_NGX_Feature_RayReconstruction).
    int32_t (*RrAvailable)(void);
    int32_t (*RrCreate)(VkCommandBuffer command, const BbDlssRrFeature* feature);
    int32_t (*RrEvaluate)(VkCommandBuffer command, const BbDlssRrEvaluate* evaluate);
    void (*RrRelease)(void);
} BbDlssApi;

typedef const BbDlssApi* (*BbDlssGetApiFn)(void);

#ifdef __cplusplus
}
#endif
