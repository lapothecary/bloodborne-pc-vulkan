# bbport GPU library: shadPS4 video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(bbgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)
option(BB_PORTABLE_ISA "Target portable x86-64-v3 without AVX-512 (fixes Ryzen 1000-5000 / Intel / Steam Deck)" ON)
if (BB_PORTABLE_ISA)
    add_compile_options(-march=x86-64-v3 -mtune=generic -mno-avx512f)
    add_link_options(-march=x86-64-v3 -mtune=generic -mno-avx512f)
endif()

# bbport: link-time optimization (BB_LTO, default on) and profile-guided optimization
# (BB_PGO: off, generate = instrumented build, use = GCC profile dir or Clang .profdata file).
# Covers bbgpu and the static libraries linked into it. On Clang (Win32 CLANG64 & Linux Clang),
# uses ThinLTO (`-flto=thin`) and LLVM IR PGO (`-fprofile-generate` / `-fprofile-use=<profdata>`).
option(BB_LTO "Link-time optimization of bbgpu" ON)
set(BB_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use, or path to .profdata")
set(BB_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory (GCC) or default .profdata dir")
if (BB_LTO)
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-flto=thin)
        add_link_options(-flto=thin)
    else()
        include(CheckIPOSupported)
        check_ipo_supported(RESULT bb_ipo_ok OUTPUT bb_ipo_error)
        if (bb_ipo_ok)
            set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
            # Avoid GCC 14.2 lto1 ipa-icf ICE across FSR3/FSR4 Ffx* C header structs.
            add_compile_options(-fno-ipa-icf)
            add_link_options(-fno-ipa-icf)
        else()
            message(WARNING "LTO unavailable: ${bb_ipo_error}")
        endif()
    endif()
endif()
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if (BB_PGO STREQUAL "generate")
        add_compile_options(-fprofile-generate -fprofile-update=atomic)
        add_link_options(-fprofile-generate)
        add_compile_definitions(BB_PGO_GENERATE)
    elseif (BB_PGO AND NOT BB_PGO STREQUAL "off")
        set(_bb_pgo_file "${BB_PGO}")
        if (BB_PGO STREQUAL "use")
            set(_bb_pgo_file "${BB_PGO_DIR}/bbgpu.profdata")
        endif()
        if (EXISTS "${_bb_pgo_file}")
            message(STATUS "Clang IR PGO enabled: ${_bb_pgo_file}")
            add_compile_options(-fprofile-use=${_bb_pgo_file}
                                -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
                                -Wno-backend-plugin)
            add_link_options(-fprofile-use=${_bb_pgo_file})
        else()
            message(WARNING "Clang PGO profile not found: ${_bb_pgo_file} (continuing without PGO)")
        endif()
    endif()
else()
    if (BB_PGO STREQUAL "generate")
        # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
        add_compile_options(-fprofile-generate=${BB_PGO_DIR} -fprofile-update=atomic)
        add_link_options(-fprofile-generate=${BB_PGO_DIR})
        add_compile_definitions(BB_PGO_GENERATE)
    elseif (BB_PGO STREQUAL "use")
        # Partial training keeps unprofiled code optimized normally; counters from concurrent
        # threads can be slightly inconsistent (correction). Functions changed since the profile
        # (or built differently for it, bbgpu_init) are compiled without it.
        add_compile_options(-fprofile-use=${BB_PGO_DIR} -fprofile-partial-training
                            -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
    endif()
endif()

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
find_package(magic_enum QUIET)
if(NOT magic_enum_FOUND)
    # Header-only; packaged on few systems (the Windows cross build's MSYS2 has none).
    include(FetchContent)
    FetchContent_Declare(magic_enum GIT_REPOSITORY https://github.com/Neargye/magic_enum.git GIT_TAG v0.9.7)
    FetchContent_MakeAvailable(magic_enum)
endif()
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT TARGET GPUOpen::VulkanMemoryAllocator)
    # The header alone, without its CMake package (MSYS2: include/vma/vk_mem_alloc.h).
    find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
    add_library(GPUOpen::VulkanMemoryAllocator INTERFACE IMPORTED)
    target_include_directories(GPUOpen::VulkanMemoryAllocator INTERFACE ${VMA_INCLUDE_DIR})
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
find_library(SPIRV_TOOLS_OPT_LIB NAMES SPIRV-Tools-opt)
find_library(SPIRV_TOOLS_LIB NAMES SPIRV-Tools SPIRV-Tools-shared)
if (SPIRV_TOOLS_OPT_LIB AND SPIRV_TOOLS_LIB)
    add_library(PkgConfig::SPIRV_TOOLS INTERFACE IMPORTED)
    target_link_libraries(PkgConfig::SPIRV_TOOLS INTERFACE "${SPIRV_TOOLS_OPT_LIB}" "${SPIRV_TOOLS_LIB}")
else()
    pkg_check_modules(SPIRV_TOOLS REQUIRED IMPORTED_TARGET SPIRV-Tools)
endif()
if (NOT WIN32)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz QUIET)
if(NOT miniz_FOUND)
    # Distributions without a miniz package (Debian, Ubuntu: #136): built from its release.
    include(FetchContent)
    FetchContent_Declare(miniz GIT_REPOSITORY https://github.com/richgel999/miniz.git GIT_TAG 3.1.2)
    FetchContent_MakeAvailable(miniz)
    if(NOT TARGET miniz::miniz)
        add_library(miniz::miniz ALIAS miniz)
    endif()
endif()
find_package(Zydis REQUIRED)
find_package(ZLIB REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
if (WIN32)
    # Every target, the third-party ones too: what glibc and MSVC have and MinGW does not.
    include_directories(BEFORE platform/win32/include)
    enable_language(RC)
    # Bit-fields laid out as on Linux (GCC's way), not MSVC's: the GPU registers and the PS4's
    # structures are declared with them.
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-mno-ms-bitfields>)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/platform/win32/include/bbport_win32.h>")
endif()
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)

# bbport: FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/FSR-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers: SPIR-V arrays from glslang, in bbgpu/shaders/.
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_HEADERS "")
function(add_shader_header SOURCE OUT_DIR SHADER_NAME)
    set(OUT ${OUT_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${OUT_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OUT} --vn ${SYMBOL} ${DEFINES}
                -I${CMAKE_CURRENT_SOURCE_DIR}/third_party/amd-fsr1
                -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders ${SOURCE}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
        DEPENDS ${SOURCE} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
set(OWN_SHADER_DIR ${SHADER_INCLUDE}/bbgpu/shaders)
function(add_own_shader FILENAME SHADER_NAME)
    add_shader_header(${CMAKE_CURRENT_SOURCE_DIR}/${FILENAME} ${OWN_SHADER_DIR} ${SHADER_NAME} ${ARGN})
    set(SHADER_HEADERS ${SHADER_HEADERS} PARENT_SCOPE)
endfunction()
add_own_shader(render/shaders/depth_from_color.frag depth_from_color_frag)
add_own_shader(render/shaders/ui_upscale.comp ui_upscale_comp)
add_own_shader(render/shaders/texel_copy.frag texel_copy_frag)
add_own_shader(render/shaders/texel_copy.frag texel_copy_msaa_frag MSAA_SOURCE=1)
add_own_shader(render/shaders/depth_to_color.comp depth_to_color_r32f_comp)
add_own_shader(render/shaders/depth_to_color.comp depth_to_color_r32ui_comp DST_UINT=1)
add_own_shader(buffers/shaders/fault_scan.comp fault_scan_comp)
add_own_shader(render/shaders/fullscreen.vert fullscreen_vert)
add_own_shader(render/shaders/present_encode.frag present_encode_frag)
add_own_shader(render/shaders/present_encode.frag present_encode_lut1d_frag FUSE_GAMMA_LUT=1)
add_own_shader(render/shaders/present_encode.frag present_encode_hdr_native_frag NATIVE_HDR_INPUT=1)
add_own_shader(render/shaders/present_encode.frag present_encode_lut1d_hdr_native_frag FUSE_GAMMA_LUT=1 NATIVE_HDR_INPUT=1)
add_own_shader(render/shaders/native_postfx_luma_hist.comp native_postfx_luma_hist_comp)
add_own_shader(render/shaders/native_postfx_auto_exp.comp native_postfx_auto_exp_comp)
add_own_shader(render/shaders/native_postfx_bloom_down.comp native_postfx_bloom_down_comp)
add_own_shader(render/shaders/native_postfx_bloom_up.comp native_postfx_bloom_up_comp)
add_own_shader(render/shaders/native_postfx_mb_vel.comp native_postfx_mb_vel_comp)
add_own_shader(render/shaders/native_postfx_mb_blur.comp native_postfx_mb_blur_comp)
add_own_shader(render/shaders/native_postfx_dof_coc.comp native_postfx_dof_coc_comp)
add_own_shader(render/shaders/native_postfx_dof_bokeh.comp native_postfx_dof_bokeh_comp)
add_own_shader(render/shaders/native_postfx_dof_comp.comp native_postfx_dof_comp_comp)
add_own_shader(render/shaders/native_postfx_ssgi_prefilter.comp native_postfx_ssgi_prefilter_comp)
add_own_shader(render/shaders/native_postfx_ssgi_trace.comp native_postfx_ssgi_trace_comp)
add_own_shader(render/shaders/native_postfx_ssgi_upsample.frag native_postfx_ssgi_upsample_frag)
add_own_shader(render/shaders/native_postfx_tonemap.frag native_postfx_tonemap_frag)
add_own_shader(render/shaders/native_postfx_tonemap.frag native_postfx_tonemap_hdr_frag BB_NATIVE_HDR_OUT=1)
add_own_shader(render/shaders/native_postfx_tonemap_fused.frag native_postfx_tonemap_fused_frag)
add_own_shader(render/shaders/native_postfx_tonemap_fused.frag native_postfx_tonemap_fused_hdr_frag BB_NATIVE_HDR_OUT=1)
add_own_shader(render/shaders/native_postfx_fire_haze_copy.vert native_postfx_fire_haze_copy_vert)
add_own_shader(render/shaders/native_postfx_fire_haze_copy.frag native_postfx_fire_haze_copy_frag)
add_own_shader(render/shaders/native_postfx_fire_haze.vert native_postfx_fire_haze_vert)
add_own_shader(render/shaders/native_postfx_fire_haze.frag native_postfx_fire_haze_frag)
add_own_shader(render/shaders/csm_dyn_overlay.vert csm_dyn_overlay_vert)
add_own_shader(render/shaders/csm_dyn_overlay.frag csm_dyn_overlay_frag)
add_own_shader(render/shaders/csm_normal_shadow.frag csm_normal_shadow_frag)
add_own_shader(render/shaders/bilateral_blur_2d.comp bilateral_blur_2d_comp)
add_own_shader(render/shaders/bilateral_blur_h.comp bilateral_blur_h_comp)
add_own_shader(render/shaders/bilateral_blur_v.comp bilateral_blur_v_comp)
add_own_shader(render/shaders/native_ao_prefilter.comp native_ao_prefilter_comp)
add_own_shader(render/shaders/native_ao_main.comp native_ao_main_vbao_comp AO_ALGO=1)
add_own_shader(render/shaders/native_ao_main.comp native_ao_main_xegtao_comp AO_ALGO=2)
add_own_shader(render/shaders/native_ao_denoise.comp native_ao_denoise_p1_comp FINAL_R8=0)
add_own_shader(render/shaders/native_ao_denoise.comp native_ao_denoise_p2_comp FINAL_R8=1)
add_own_shader(render/shaders/light_shaft_radial.frag light_shaft_radial_frag)
add_own_shader(render/shaders/light_shaft_composite.frag light_shaft_composite_frag)
add_own_shader(render/shaders/vsm_blur_to_scratch.comp vsm_blur_to_scratch_comp)
add_own_shader(render/shaders/shadow_cull.comp shadow_cull_comp)
add_own_shader(render/shaders/gbuf_cull.comp gbuf_cull_comp)
add_own_shader(render/shaders/gbuf_sort.comp gbuf_sort_comp)
add_own_shader(render/shaders/cluster_light_cull.comp cluster_light_cull_comp)
add_own_shader(render/shaders/clustered_lights_shade.vert clustered_lights_shade_vert)
add_own_shader(render/shaders/clustered_lights_shade.frag clustered_lights_shade_frag)
add_own_shader(render/shaders/gpu_skinning.comp gpu_skinning_comp)
add_own_shader(render/shaders/gbuf_hiz_build.comp gbuf_hiz_build_comp)
add_own_shader(render/shaders/point_light_hiz_cull.comp point_light_hiz_cull_comp)
add_own_shader(render/shaders/gbuf_mdi.vert gbuf_mdi_1l_vert GBUF_VERTEX_MODE=0)
add_own_shader(render/shaders/gbuf_mdi.vert gbuf_mdi_2l_alb_vert GBUF_VERTEX_MODE=1)
add_own_shader(render/shaders/gbuf_mdi.vert gbuf_mdi_2l_full_vert GBUF_VERTEX_MODE=2)
add_own_shader(render/shaders/gbuf_mdi_depth.vert gbuf_mdi_depth_vert)
add_own_shader(render/shaders/gbuf_mdi_1l.frag gbuf_mdi_1l_frag)
add_own_shader(render/shaders/gbuf_mdi_2l_alb.frag gbuf_mdi_2l_alb_frag)
add_own_shader(render/shaders/gbuf_mdi_2l_full.frag gbuf_mdi_2l_full_frag)
add_own_shader(render/shaders/gbuf_mdi_cutout_1l.frag gbuf_mdi_cutout_1l_frag)
add_own_shader(render/shaders/shadow_mdi.vert shadow_mdi_vert)
add_own_shader(render/shaders/skin_shadow_mdi.vert skin_shadow_mdi_vert)
add_own_shader(render/shaders/skin_shadow_cutout_mdi.vert skin_shadow_cutout_mdi_vert)
add_own_shader(render/shaders/skin_shadow_cutout_csm.frag skin_shadow_cutout_csm_frag)
add_own_shader(render/shaders/skin_shadow_cutout_pcss.frag skin_shadow_cutout_pcss_frag)
add_own_shader(render/shaders/skin_shadow_cutout_vsm.frag skin_shadow_cutout_vsm_frag)
add_own_shader(render/shaders/skin_gbuf_mdi.vert skin_gbuf_mdi_vert)
add_own_shader(render/shaders/skin_gbuf_mdi.vert skin_gbuf_mdi_mv_vert WRITE_OBJ_MOTION=1)
add_own_shader(render/shaders/skin_gbuf_mdi_opaque.frag skin_gbuf_mdi_opaque_frag)
add_own_shader(render/shaders/skin_gbuf_mdi_opaque.frag skin_gbuf_mdi_opaque_mv_frag WRITE_OBJ_MOTION=1)
add_own_shader(render/shaders/skin_gbuf_mdi_cutout.frag skin_gbuf_mdi_cutout_frag)
add_own_shader(render/shaders/skin_gbuf_mdi_cutout.frag skin_gbuf_mdi_cutout_mv_frag WRITE_OBJ_MOTION=1)
add_own_shader(render/shaders/skin_vel_mdi.vert skin_vel_mdi_vert)
add_own_shader(render/shaders/skin_vel_mdi.frag skin_vel_mdi_frag)
add_own_shader(render/shaders/shadow_mdi_pcss.frag shadow_mdi_pcss_frag)
add_own_shader(render/shaders/shadow_mdi_vsm.frag shadow_mdi_vsm_frag)
add_own_shader(render/shaders/light_cmb_albedo.comp light_cmb_albedo_comp)
add_own_shader(render/shaders/ssr_glossy_spd.comp ssr_glossy_spd_comp)
add_own_shader(render/shaders/native_ssr_hiz.comp native_ssr_hiz_comp)
add_own_shader(render/shaders/native_ssr_radiance_spd.comp native_ssr_radiance_spd_comp)
add_own_shader(render/shaders/native_ssr_trace.comp native_ssr_trace_full_comp TRACE_FULL_TILE=1)
add_own_shader(render/shaders/native_ssr_trace.comp native_ssr_trace_half_comp TRACE_FULL_TILE=0)
add_own_shader(render/shaders/native_ssr_resolve.comp native_ssr_resolve_full_comp RESOLVE_FULL_RES=1)
add_own_shader(render/shaders/native_ssr_resolve.comp native_ssr_resolve_half_comp RESOLVE_FULL_RES=0)
add_own_shader(render/shaders/native_ssr_composite.frag native_ssr_composite_frag)
add_own_shader(render/shaders/volumetric_fog_resolve.comp volumetric_fog_resolve_comp)
add_own_shader(render/shaders/volumetric_fog_inject.comp volumetric_fog_inject_comp)
add_own_shader(render/shaders/volumetric_fog_integrate.comp volumetric_fog_integrate_comp)
add_own_shader(render/shaders/volumetric_fog_apply.frag volumetric_fog_apply_frag)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_bvh_debug_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_bvh_debug_comp.h
            --vn RT_BVH_DEBUG_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_bvh_debug.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_bvh_debug_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_bvh_debug.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_bvh_debug_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_omm_bake_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_omm_bake_comp.h
            --vn RT_OMM_BAKE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_omm_bake.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_omm_bake_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_omm_bake.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_omm_bake_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_emissive_mesh_extract_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_emissive_mesh_extract_comp.h
            --vn RT_EMISSIVE_MESH_EXTRACT_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_emissive_mesh_extract.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_emissive_mesh_extract_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_emissive_mesh_extract.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_emissive_mesh_extract_comp.h)
add_own_shader(render/shaders/rt_emissive_build_cdf.comp rt_emissive_build_cdf_comp)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_restir_di_initial_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_restir_di_initial_comp.h
            --vn RT_RESTIR_DI_INITIAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_initial.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_restir_di_initial_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_initial.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_restir_di_initial_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_restir_di_initial_omm2_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_OMM_2STATE=1
            -o ${OWN_SHADER_DIR}/rt_restir_di_initial_omm2_comp.h
            --vn RT_RESTIR_DI_INITIAL_OMM2_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_initial.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_restir_di_initial_omm2_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_initial.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_restir_di_initial_omm2_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_restir_di_spatial_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_restir_di_spatial_comp.h
            --vn RT_RESTIR_DI_SPATIAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_spatial.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_restir_di_spatial_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_spatial.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_restir_di_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_restir_di_spatial_comp.h)
add_own_shader(render/shaders/rt_restir_di_temporal.comp rt_restir_di_temporal_comp)
add_own_shader(render/shaders/rt_restir_di_atrous.comp rt_restir_di_atrous_comp)
add_own_shader(render/shaders/rt_restir_di_composite.frag rt_restir_di_composite_frag)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_hash_grid_inject_screen_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_hash_grid_inject_screen_comp.h
            --vn RT_HASH_GRID_INJECT_SCREEN_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_inject_screen.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_hash_grid_inject_screen_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_inject_screen.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_hash_grid_inject_screen_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_hash_grid_resolve_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_hash_grid_resolve_comp.h
            --vn RT_HASH_GRID_RESOLVE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_resolve.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_hash_grid_resolve_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_resolve.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_hash_grid_resolve_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_trace_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_trace_comp.h
            --vn RT_PT_TRACE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_trace_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_trace_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_trace_omm2_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_OMM_2STATE=1
            -o ${OWN_SHADER_DIR}/rt_pt_trace_omm2_comp.h
            --vn RT_PT_TRACE_OMM2_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_trace_omm2_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_trace_omm2_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_trace_spec_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_trace_spec_comp.h
            --vn RT_PT_TRACE_SPEC_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace_spec.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_trace_spec_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace_spec.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_trace_spec_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_trace_spec_omm2_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_OMM_2STATE=1
            -o ${OWN_SHADER_DIR}/rt_pt_trace_spec_omm2_comp.h
            --vn RT_PT_TRACE_SPEC_OMM2_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace_spec.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_trace_spec_omm2_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_trace_spec.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_hash_grid_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_trace_spec_omm2_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_restir_gi_temporal_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_restir_gi_temporal_comp.h
            --vn RT_PT_RESTIR_GI_TEMPORAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_restir_gi_temporal.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_restir_gi_temporal_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_restir_gi_temporal.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_restir_gi_temporal_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_restir_gi_spatial_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_restir_gi_spatial_comp.h
            --vn RT_PT_RESTIR_GI_SPATIAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_restir_gi_spatial.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_restir_gi_spatial_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_restir_gi_spatial.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_restir_gi_spatial_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_denoise_temporal_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_denoise_temporal_comp.h
            --vn RT_PT_DENOISE_TEMPORAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_denoise_temporal.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_denoise_temporal_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_denoise_temporal.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_denoise_temporal_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_pt_denoise_atrous_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_pt_denoise_atrous_comp.h
            --vn RT_PT_DENOISE_ATROUS_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_denoise_atrous.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_pt_denoise_atrous_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_denoise_atrous.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_pt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_pt_denoise_atrous_comp.h)
add_own_shader(render/shaders/rt_pt_composite.frag rt_pt_composite_frag)
add_own_shader(render/shaders/rt_bvh_debug_blit.frag rt_bvh_debug_blit_frag)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_shadows_moon_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_shadows_moon_comp.h
            --vn RT_SHADOWS_MOON_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_moon.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_shadows_moon_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_moon.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_shadows_moon_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_shadows_moon_omm2_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_OMM_2STATE=1
            -o ${OWN_SHADER_DIR}/rt_shadows_moon_omm2_comp.h
            --vn RT_SHADOWS_MOON_OMM2_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_moon.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_shadows_moon_omm2_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_moon.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_shadows_moon_omm2_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_shadows_local_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -o ${OWN_SHADER_DIR}/rt_shadows_local_comp.h
            --vn RT_SHADOWS_LOCAL_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_local.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_shadows_local_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_shadows_local.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_shadows_local_comp.h)
add_own_shader(render/shaders/rt_shadows_temporal.comp rt_shadows_temporal_comp)
add_own_shader(render/shaders/rt_shadows_atrous.comp rt_shadows_atrous_comp)
add_own_shader(render/shaders/rt_refl_hiz.comp rt_refl_hiz_comp)
add_own_shader(render/shaders/rt_refl_rad_spd.comp rt_refl_rad_spd_comp)
add_own_shader(render/shaders/rt_refl_prep_indirect.comp rt_refl_prep_indirect_comp)
add_own_shader(render/shaders/rt_refl_ssr.comp rt_refl_ssr_comp)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_refl_trace_opaque_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_REFL_USE_CUTOUT=0
            -o ${OWN_SHADER_DIR}/rt_refl_trace_opaque_comp.h
            --vn RT_REFL_TRACE_OPAQUE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_refl_trace_opaque_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_trace.comp VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_refl_trace_opaque_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_refl_trace_cutout_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0 -DRT_REFL_USE_CUTOUT=1
            -o ${OWN_SHADER_DIR}/rt_refl_trace_cutout_comp.h
            --vn RT_REFL_TRACE_CUTOUT_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_refl_trace_cutout_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_trace.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_refl_trace_cutout_comp.h)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_refl_shade_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0
            -o ${OWN_SHADER_DIR}/rt_refl_shade_comp.h
            --vn RT_REFL_SHADE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_shade.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_refl_shade_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_refl_shade.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_refl_shade_comp.h)
add_own_shader(render/shaders/rt_refl_temporal.comp rt_refl_temporal_comp)
add_own_shader(render/shaders/rt_refl_atrous.comp rt_refl_atrous_comp)
add_own_shader(render/shaders/rt_refl_composite.frag rt_refl_composite_frag)
add_own_shader(render/shaders/rt_refl_debug_blit.frag rt_refl_debug_blit_frag)
add_own_shader(render/shaders/rt_refl_sky_capture.comp rt_refl_sky_capture_comp)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_rtao_trace_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0
            -o ${OWN_SHADER_DIR}/rt_rtao_trace_comp.h
            --vn RT_RTAO_TRACE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_rtao_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_rtao_trace_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_rtao_trace.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_rtao_trace_comp.h)
add_own_shader(render/shaders/rt_rtao_temporal.comp rt_rtao_temporal_comp)
add_own_shader(render/shaders/rt_rtao_atrous.comp rt_rtao_atrous_comp)
add_own_shader(render/shaders/rt_gi_rad_spd.comp rt_gi_rad_spd_comp)
add_custom_command(OUTPUT ${OWN_SHADER_DIR}/rt_gi_trace_comp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OWN_SHADER_DIR}
    COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -g0
            -o ${OWN_SHADER_DIR}/rt_gi_trace_comp.h
            --vn RT_GI_TRACE_COMP -I${CMAKE_CURRENT_SOURCE_DIR}/render/shaders
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_gi_trace.comp
    COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OWN_SHADER_DIR}/rt_gi_trace_comp.h"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/header.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_gi_trace.comp
            ${CMAKE_CURRENT_SOURCE_DIR}/render/shaders/rt_common.glsl VERBATIM)
list(APPEND SHADER_HEADERS ${OWN_SHADER_DIR}/rt_gi_trace_comp.h)
add_own_shader(render/shaders/rt_gi_temporal.comp rt_gi_temporal_comp)
add_own_shader(render/shaders/rt_gi_atrous.comp rt_gi_atrous_comp)
add_own_shader(render/shaders/rt_gi_composite.frag rt_gi_composite_frag)
add_own_shader(render/shaders/rt_gi_debug_blit.frag rt_gi_debug_blit_frag)
add_own_shader(render/shaders/portrait_studio_aa.comp portrait_studio_aa_comp)
add_own_shader(render/shaders/portrait_studio_mip.comp portrait_studio_mip_comp)
add_own_shader(render/shaders/portrait_studio_taa.comp portrait_studio_taa_comp)
add_own_shader(render/shaders/portrait_studio_alpha_merge.comp portrait_studio_alpha_merge_comp)
add_own_shader(render/shaders/portrait_studio_ssaa_accum.comp portrait_studio_ssaa_accum_comp)
add_own_shader(upscale/shaders/camera_motion.comp camera_motion_comp)
add_own_shader(upscale/shaders/upscale_merge.comp upscale_merge_comp)
add_own_shader(upscale/shaders/upscale_merge.comp upscale_debug_comp IN_PLACE=1)
add_own_shader(upscale/shaders/upscale_merge.comp upscale_debug_ldr_comp IN_PLACE=1 LDR_OUTPUT=1)
add_own_shader(upscale/shaders/upscale_reactive.comp upscale_reactive_comp)
add_own_shader(upscale/shaders/taa.comp taa_comp)
add_own_shader(upscale/shaders/taa_sharpen.comp taa_sharpen_comp)
add_own_shader(upscale/shaders/taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_own_shader(upscale/shaders/taa_sharpen.comp taa_sharpen_ldr_in_comp LDR_OUTPUT=1 LDR_INPUT=1)
add_own_shader(upscale/shaders/fsr4_color.comp fsr4_decode_comp)
add_own_shader(upscale/shaders/fsr4_color.comp fsr4_encode_comp ENCODE=1)
add_own_shader(upscale/shaders/dlss_rr_guide_prep.comp dlss_rr_guide_prep_comp)
add_own_shader(upscale/shaders/fsr4_reactive.comp fsr4_reactive_comp)
# SMAA 1x Ultra / SMAA T2x for aa_mode=smaa / smaa_t2x (upscale/vk_smaa.cpp; third_party/smaa, MIT)
# and native Vulkan FXAA 3.11 Quality for aa_mode=fxaa under NativePostFX.
add_own_shader(upscale/shaders/smaa.comp smaa_edges_comp PASS=0)
add_own_shader(upscale/shaders/smaa.comp smaa_edges_hdr_comp PASS=0 HDR_FP16=1)
add_own_shader(upscale/shaders/smaa.comp smaa_weights_comp PASS=1)
add_own_shader(upscale/shaders/smaa.comp smaa_blend_comp PASS=2)
add_own_shader(upscale/shaders/smaa.comp smaa_blend_hdr_comp PASS=2 HDR_FP16=1)
add_own_shader(upscale/shaders/smaa.comp smaa_resolve_comp PASS=3)
add_own_shader(upscale/shaders/smaa.comp smaa_resolve_hdr_comp PASS=3 HDR_FP16=1)
add_own_shader(upscale/shaders/fxaa.comp fxaa_comp)
add_own_shader(upscale/shaders/fxaa.comp fxaa_hdr_comp HDR_FP16=1)
add_own_shader(render/shaders/buffer_multi_copy.comp buffer_multi_copy_comp)
add_own_shader(render/shaders/occlusion_resolve.comp occlusion_resolve_comp)
add_own_shader(render/shaders/gpu_timestamp.comp gpu_timestamp_comp)
add_own_shader(render/shaders/indirect_guard.comp indirect_guard_comp)
add_own_shader(render/shaders/indirect_draw_guard.comp indirect_draw_guard_comp)
add_own_shader(upscale/shaders/depth_resample.frag depth_resample_frag)
add_own_shader(upscale/shaders/depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_own_shader(upscale/shaders/depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_own_shader(upscale/shaders/camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
add_own_shader(shader/backend/spirv/native/ps_0f61fd27_vsm_blur.frag ps_0f61fd27_vsm_blur_frag)
add_own_shader(shader/backend/spirv/native/ps_1ae03d75_vsm_moment.frag ps_1ae03d75_vsm_moment_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_1ae03d75_vsm_moment.frag ps_1ae03d75_vsm_moment_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_f7229091_bgra_blit.frag ps_f7229091_bgra_blit_frag)
add_own_shader(shader/backend/spirv/native/ps_ed4c7668_lut3d.frag ps_ed4c7668_lut3d_frag)
add_own_shader(shader/backend/spirv/native/vs_167daba6_vsm_shadow.vert vs_167daba6_vsm_shadow_vert)
add_own_shader(shader/backend/spirv/native/ps_8c08444c_blur13.frag ps_8c08444c_blur13_frag)
add_own_shader(shader/backend/spirv/native/ps_32e47788_atmos_fog.frag ps_32e47788_atmos_fog_frag)
add_own_shader(shader/backend/spirv/native/ps_5e224cb6_vfx_fog.frag ps_5e224cb6_vfx_fog_frag)
add_own_shader(shader/backend/spirv/native/ps_71c96598_vfx_fog.frag ps_71c96598_vfx_fog_frag)
add_own_shader(shader/backend/spirv/native/ps_832cdf8d.frag ps_832cdf8d_frag)
add_own_shader(shader/backend/spirv/native/ps_2e86d610.frag ps_2e86d610_frag)
add_own_shader(shader/backend/spirv/native/ps_20739372.frag ps_20739372_frag)
add_own_shader(shader/backend/spirv/native/vs_9da6aacb_gbuf.vert vs_9da6aacb_gbuf_vert)
add_own_shader(shader/backend/spirv/native/vs_6a833138_gbuf_inst.vert vs_6a833138_gbuf_inst_vert)
add_own_shader(shader/backend/spirv/native/vs_7620368b_gbuf_uv2.vert vs_7620368b_gbuf_uv2_vert)
add_own_shader(shader/backend/spirv/native/vs_ecbef4c7_gbuf_inst_uv2.vert vs_ecbef4c7_gbuf_inst_uv2_vert)
add_own_shader(shader/backend/spirv/native/ps_bb10e440_gbuf.frag ps_bb10e440_gbuf_frag)
add_own_shader(shader/backend/spirv/native/ps_8aba0ecd_gbuf.frag ps_8aba0ecd_gbuf_frag)
add_own_shader(shader/backend/spirv/native/ps_1c3953c6_gbuf.frag ps_1c3953c6_gbuf_frag)
add_own_shader(shader/backend/spirv/native/ps_a22c7f71_pbr.frag ps_a22c7f71_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_d92266b9_pbr.frag ps_d92266b9_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_7cc2c044_pbr.frag ps_7cc2c044_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_e96447c3_pbr.frag ps_e96447c3_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_bae5454e_pbr.frag ps_bae5454e_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_0ef50047_pbr.frag ps_0ef50047_pbr_frag)
add_own_shader(shader/backend/spirv/native/ps_e0305cef_post.frag ps_e0305cef_post_frag)
add_own_shader(shader/backend/spirv/native/ps_2390c887_gbuf7.frag ps_2390c887_gbuf7_frag)
add_own_shader(shader/backend/spirv/native/cs_a954e79d_indirect_prep.comp cs_a954e79d_indirect_prep_comp)
add_own_shader(shader/backend/spirv/native/ps_e55e45eb.frag ps_e55e45eb_frag)
add_own_shader(shader/backend/spirv/native/ps_5c02eaf8.frag ps_5c02eaf8_frag)
add_own_shader(shader/backend/spirv/native/ps_11ffdfb5.frag ps_11ffdfb5_frag)
add_own_shader(shader/backend/spirv/native/ps_111fce32.frag ps_111fce32_frag)
add_own_shader(shader/backend/spirv/native/ps_cbbca5dc.frag ps_cbbca5dc_frag)
add_own_shader(shader/backend/spirv/native/ps_f55643de.frag ps_f55643de_frag)
add_own_shader(shader/backend/spirv/native/ps_38d65b32.frag ps_38d65b32_frag)
add_own_shader(shader/backend/spirv/native/ps_6b42fc89.frag ps_6b42fc89_frag)
add_own_shader(shader/backend/spirv/native/vs_637500e0.vert vs_637500e0_vert)
add_own_shader(shader/backend/spirv/native/vs_061fbbf6.vert vs_061fbbf6_vert)
add_own_shader(shader/backend/spirv/native/vs_1ea5a07e.vert vs_1ea5a07e_vert)
add_own_shader(shader/backend/spirv/native/vs_8747a367.vert vs_8747a367_vert)
add_own_shader(shader/backend/spirv/native/vs_24042a9b.vert vs_24042a9b_vert)
add_own_shader(shader/backend/spirv/native/ps_370174f7.frag ps_370174f7_frag)
add_own_shader(shader/backend/spirv/native/ps_d22cbfd1.frag ps_d22cbfd1_frag)
add_own_shader(shader/backend/spirv/native/ps_149432ff.frag ps_149432ff_frag)
add_own_shader(shader/backend/spirv/native/ps_5de04266.frag ps_5de04266_frag)
add_own_shader(shader/backend/spirv/native/ps_3fe9e964.frag ps_3fe9e964_frag)
add_own_shader(shader/backend/spirv/native/ps_2140da2b.frag ps_2140da2b_frag)
add_own_shader(shader/backend/spirv/native/ps_dda49e89.frag ps_dda49e89_frag)
add_own_shader(shader/backend/spirv/native/ps_02cd8f9b.frag ps_02cd8f9b_frag)
add_own_shader(shader/backend/spirv/native/ps_07d07cf3.frag ps_07d07cf3_frag)
add_own_shader(shader/backend/spirv/native/ps_0b2ace4c.frag ps_0b2ace4c_frag)
add_own_shader(shader/backend/spirv/native/ps_186d69d5.frag ps_186d69d5_frag)
add_own_shader(shader/backend/spirv/native/ps_201cb43d.frag ps_201cb43d_frag)
add_own_shader(shader/backend/spirv/native/ps_22b357f3.frag ps_22b357f3_frag)
add_own_shader(shader/backend/spirv/native/ps_3105494c.frag ps_3105494c_frag)
add_own_shader(shader/backend/spirv/native/ps_31b90cc5.frag ps_31b90cc5_frag)
add_own_shader(shader/backend/spirv/native/ps_41d3ce4b.frag ps_41d3ce4b_frag)
add_own_shader(shader/backend/spirv/native/ps_44a82ffb.frag ps_44a82ffb_frag)
add_own_shader(shader/backend/spirv/native/ps_505ebdbe.frag ps_505ebdbe_frag)
add_own_shader(shader/backend/spirv/native/ps_5d7150da.frag ps_5d7150da_frag)
add_own_shader(shader/backend/spirv/native/ps_5f76eb3d.frag ps_5f76eb3d_frag)
add_own_shader(shader/backend/spirv/native/ps_600f86b0.frag ps_600f86b0_frag)
add_own_shader(shader/backend/spirv/native/ps_799bfa32.frag ps_799bfa32_frag)
add_own_shader(shader/backend/spirv/native/ps_88ae6537.frag ps_88ae6537_frag)
add_own_shader(shader/backend/spirv/native/ps_896e7242.frag ps_896e7242_frag)
add_own_shader(shader/backend/spirv/native/ps_898dabb3.frag ps_898dabb3_frag)
add_own_shader(shader/backend/spirv/native/ps_89f9ee3e.frag ps_89f9ee3e_frag)
add_own_shader(shader/backend/spirv/native/ps_8d5387d9.frag ps_8d5387d9_frag)
add_own_shader(shader/backend/spirv/native/ps_8ea5be99.frag ps_8ea5be99_frag)
add_own_shader(shader/backend/spirv/native/ps_9f9ef267.frag ps_9f9ef267_frag)
add_own_shader(shader/backend/spirv/native/ps_b59b4c4e.frag ps_b59b4c4e_frag)
add_own_shader(shader/backend/spirv/native/ps_b5b52d63.frag ps_b5b52d63_frag)
add_own_shader(shader/backend/spirv/native/ps_bb2ac1cb.frag ps_bb2ac1cb_frag)
add_own_shader(shader/backend/spirv/native/ps_205c82b3.frag ps_205c82b3_frag)
add_own_shader(shader/backend/spirv/native/ps_c6edb19a.frag ps_c6edb19a_frag)
add_own_shader(shader/backend/spirv/native/ps_d729c469.frag ps_d729c469_frag)
add_own_shader(shader/backend/spirv/native/ps_d75fe2ff.frag ps_d75fe2ff_frag)
add_own_shader(shader/backend/spirv/native/ps_f2531727.frag ps_f2531727_frag)
add_own_shader(shader/backend/spirv/native/ps_f40da260.frag ps_f40da260_frag)
add_own_shader(shader/backend/spirv/native/ps_f81596cd.frag ps_f81596cd_frag)
add_own_shader(shader/backend/spirv/native/ps_006c079b.frag ps_006c079b_frag)
add_own_shader(shader/backend/spirv/native/ps_4fd8db00.frag ps_4fd8db00_frag)
add_own_shader(shader/backend/spirv/native/ps_5e4596f4.frag ps_5e4596f4_frag)
add_own_shader(shader/backend/spirv/native/ps_5e67d866.frag ps_5e67d866_frag)
add_own_shader(shader/backend/spirv/native/ps_70bb42af.frag ps_70bb42af_frag)
add_own_shader(shader/backend/spirv/native/ps_749e4f9e.frag ps_749e4f9e_frag)
add_own_shader(shader/backend/spirv/native/ps_765450df.frag ps_765450df_frag)
add_own_shader(shader/backend/spirv/native/ps_8650418f.frag ps_8650418f_frag)
add_own_shader(shader/backend/spirv/native/ps_9837d1c8.frag ps_9837d1c8_frag)
add_own_shader(shader/backend/spirv/native/ps_9e1cb278.frag ps_9e1cb278_frag)
add_own_shader(shader/backend/spirv/native/ps_a291c498.frag ps_a291c498_frag)
add_own_shader(shader/backend/spirv/native/ps_a89e01e9.frag ps_a89e01e9_frag)
add_own_shader(shader/backend/spirv/native/ps_ab4e5342.frag ps_ab4e5342_frag)
add_own_shader(shader/backend/spirv/native/ps_babda34d.frag ps_babda34d_frag)
add_own_shader(shader/backend/spirv/native/ps_bd1d09f0.frag ps_bd1d09f0_frag)
add_own_shader(shader/backend/spirv/native/ps_c575bc29.frag ps_c575bc29_frag)
add_own_shader(shader/backend/spirv/native/ps_ca7226ec.frag ps_ca7226ec_frag)
add_own_shader(shader/backend/spirv/native/ps_ccbf44a6.frag ps_ccbf44a6_frag)
add_own_shader(shader/backend/spirv/native/ps_dbeccd9c.frag ps_dbeccd9c_frag)
add_own_shader(shader/backend/spirv/native/ps_e21e283a.frag ps_e21e283a_frag)
add_own_shader(shader/backend/spirv/native/ps_e54449c7.frag ps_e54449c7_frag)
add_own_shader(shader/backend/spirv/native/ps_fbe7c4b6.frag ps_fbe7c4b6_frag)
add_own_shader(shader/backend/spirv/native/ps_6c2323c2.frag ps_6c2323c2_frag)
add_own_shader(shader/backend/spirv/native/ps_6320bb24.frag ps_6320bb24_frag)
add_own_shader(shader/backend/spirv/native/ps_e820ee9d.frag ps_e820ee9d_frag)
add_own_shader(shader/backend/spirv/native/ps_998b035e.frag ps_998b035e_frag)
add_own_shader(shader/backend/spirv/native/ps_a0e88f56.frag ps_a0e88f56_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_a0e88f56.frag ps_a0e88f56_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_86e96401.frag ps_86e96401_frag)
add_own_shader(shader/backend/spirv/native/ps_4b766f62.frag ps_4b766f62_frag)
add_own_shader(shader/backend/spirv/native/ps_3c2b7974.frag ps_3c2b7974_frag)
add_own_shader(shader/backend/spirv/native/ps_474f0123.frag ps_474f0123_frag)
add_own_shader(shader/backend/spirv/native/ps_483f5dc1.frag ps_483f5dc1_frag)
add_own_shader(shader/backend/spirv/native/ps_50287a64.frag ps_50287a64_frag)
add_own_shader(shader/backend/spirv/native/ps_52738b8a.frag ps_52738b8a_frag)
add_own_shader(shader/backend/spirv/native/ps_dbb222eb.frag ps_dbb222eb_frag)
add_own_shader(shader/backend/spirv/native/ps_9e3394c8.frag ps_9e3394c8_frag)
add_own_shader(shader/backend/spirv/native/cs_9a9cf8a9.comp cs_9a9cf8a9_comp)
add_own_shader(shader/backend/spirv/native/ps_265a6d2d.frag ps_265a6d2d_frag)
add_own_shader(shader/backend/spirv/native/ps_a2c4f30a.frag ps_a2c4f30a_frag)
add_own_shader(shader/backend/spirv/native/ps_ff902740.frag ps_ff902740_frag)
add_own_shader(shader/backend/spirv/native/ps_e80526cc.frag ps_e80526cc_frag)
add_own_shader(shader/backend/spirv/native/vs_3deaa573.vert vs_3deaa573_vert)
add_own_shader(shader/backend/spirv/native/vs_ddbe557e.vert vs_ddbe557e_vert)
add_own_shader(shader/backend/spirv/native/vs_803b9d24.vert vs_803b9d24_vert)
add_own_shader(shader/backend/spirv/native/vs_b10c4f55.vert vs_b10c4f55_vert)
add_own_shader(shader/backend/spirv/native/vs_e859b6d9.vert vs_e859b6d9_vert)
add_own_shader(shader/backend/spirv/native/ps_57f3b8c2.frag ps_57f3b8c2_frag)
add_own_shader(shader/backend/spirv/native/ps_4eb5a42f.frag ps_4eb5a42f_frag)
add_own_shader(shader/backend/spirv/native/ps_abf92450.frag ps_abf92450_frag)
add_own_shader(shader/backend/spirv/native/ps_01ae5388.frag ps_01ae5388_frag)
add_own_shader(shader/backend/spirv/native/ps_9eb30215.frag ps_9eb30215_frag)
add_own_shader(shader/backend/spirv/native/ps_4baeaa00.frag ps_4baeaa00_frag)
add_own_shader(shader/backend/spirv/native/ps_7cde8e5f.frag ps_7cde8e5f_pack_frag PACK_DEPTH=1)
add_own_shader(shader/backend/spirv/native/ps_7cde8e5f.frag ps_7cde8e5f_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_7cde8e5f.frag ps_7cde8e5f_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_b25e4fae.frag ps_b25e4fae_loc2_frag ATTR2_LOC=2)
add_own_shader(shader/backend/spirv/native/ps_b25e4fae.frag ps_b25e4fae_loc3_frag ATTR2_LOC=3)
add_own_shader(shader/backend/spirv/native/ps_2eacb983_sss_blur.frag ps_2eacb983_sss_x_frag SSS_AXIS_Y=0 ATTR0_LOC=0)
add_own_shader(shader/backend/spirv/native/ps_2eacb983_sss_blur.frag ps_2eacb983_sss_x_loc1_frag SSS_AXIS_Y=0 ATTR0_LOC=1)
add_own_shader(shader/backend/spirv/native/ps_2eacb983_sss_blur.frag ps_8c13b984_sss_y_frag SSS_AXIS_Y=1 ATTR0_LOC=0)
add_own_shader(shader/backend/spirv/native/ps_2eacb983_sss_blur.frag ps_8c13b984_sss_y_loc1_frag SSS_AXIS_Y=1 ATTR0_LOC=1)
add_own_shader(shader/backend/spirv/native/ps_0f54e5f9.frag ps_0f54e5f9_2d_frag ENV_ARRAY=0)
add_own_shader(shader/backend/spirv/native/ps_0f54e5f9.frag ps_0f54e5f9_arr_frag ENV_ARRAY=1)
add_own_shader(shader/backend/spirv/native/ps_d3c8bb21.frag ps_d3c8bb21_frag)
add_own_shader(shader/backend/spirv/native/ps_34bc187c.frag ps_34bc187c_frag)
add_own_shader(shader/backend/spirv/native/ps_a61e325d.frag ps_a61e325d_frag)
add_own_shader(shader/backend/spirv/native/ps_133eb139.frag ps_133eb139_frag)
add_own_shader(shader/backend/spirv/native/ps_8a6c7657.frag ps_8a6c7657_frag)
add_own_shader(shader/backend/spirv/native/ps_6720ae0d.frag ps_6720ae0d_frag)
add_own_shader(shader/backend/spirv/native/ps_c31bd920.frag ps_c31bd920_frag)
add_own_shader(shader/backend/spirv/native/ps_83da8467.frag ps_83da8467_frag)
add_own_shader(shader/backend/spirv/native/ps_c45c51cb.frag ps_c45c51cb_frag)
add_own_shader(shader/backend/spirv/native/ps_03c8079f.frag ps_03c8079f_pack_frag PACK_DEPTH=1)
add_own_shader(shader/backend/spirv/native/ps_03c8079f.frag ps_03c8079f_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_03c8079f.frag ps_03c8079f_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_9ce84451.frag ps_9ce84451_pack_frag PACK_DEPTH=1)
add_own_shader(shader/backend/spirv/native/ps_9ce84451.frag ps_9ce84451_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_9ce84451.frag ps_9ce84451_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_95391146.frag ps_95391146_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_95391146.frag ps_95391146_cldist_frag HAS_CLDIST=1)
add_own_shader(shader/backend/spirv/native/ps_ff841760.frag ps_ff841760_noclip_frag)
add_own_shader(shader/backend/spirv/native/ps_ff841760.frag ps_ff841760_cldist_frag HAS_CLDIST=1)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_own_shader(textures/shaders/detile.comp detile_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_own_shader(textures/shaders/detile.comp detile_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_own_shader(shim/shaders/map_3d.vert map_3d_vert)
add_own_shader(shim/shaders/map_3d.frag map_3d_frag)
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS shader/*.cpp)
# Own utilities (types, logging, paths, locks, containers): common/.
file(GLOB COMMON CONFIGURE_DEPENDS common/*.cpp common/logging/*.cpp)
# Own system libraries (Gnm, VideoOut, AvPlayer, event queues, interrupts): platform/.
file(GLOB_RECURSE PLATFORM_SOURCES CONFIGURE_DEPENDS platform/*.cpp)
# platform/win32: the POSIX subset over Win32 (with its headers in platform/win32/include).
if (NOT WIN32)
    list(FILTER PLATFORM_SOURCES EXCLUDE REGEX "/platform/win32/")
endif()
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
option(BB_DIAG_TRACERS "Compile legacy memory/write/wait bring-up tracers" OFF)
if (NOT BB_DIAG_TRACERS)
    list(FILTER SHIM_SOURCES EXCLUDE REGEX "shim/bbport_(free_check|write_log|wait_trace|heap_sites)\\.cpp$")
endif()
file(GLOB CLOTH_EXP_SOURCES CONFIGURE_DEPENDS cloth_exp/*.cpp)
file(GLOB GAME_ENGINE_SOURCES CONFIGURE_DEPENDS game_engine/*.cpp)
# The layer's own modules (independent of the shadPS4 code): layer/.
file(GLOB LAYER_SOURCES CONFIGURE_DEPENDS layer/*.cpp)
# Game profiles (what the translator knows about one game, out of its core): games/.
file(GLOB GAME_SOURCES CONFIGURE_DEPENDS games/*.cpp)
# The translator's own command processor (docs/TRANSLATOR_ARCHITECTURE.ru.md, step 2): cp/.
file(GLOB CP_SOURCES CONFIGURE_DEPENDS cp/*.cpp memory/*.cpp gcn/*.cpp textures/*.cpp buffers/*.cpp vulkan/*.cpp)
# The translator's rendering pieces (labels, timestamps, occlusion, draw preparation, profiling,
# frame capture, prompts): render/. Temporal upscaling, motion vectors, scene resolution: upscale/.
file(GLOB RENDER_SOURCES CONFIGURE_DEPENDS render/*.cpp)
file(GLOB UPSCALE_SOURCES CONFIGURE_DEPENDS upscale/*.cpp upscale/fsr411/*.cpp)
# Windows: linked into bb-probe.exe (a DLL cannot leave the runtime's symbols to the executable
# that loads it, as -Wl,--allow-shlib-undefined does on Linux).
if (WIN32)
    set(BBGPU_LIBRARY_TYPE STATIC)
else()
    set(BBGPU_LIBRARY_TYPE SHARED)
endif()
add_library(bbgpu ${BBGPU_LIBRARY_TYPE} ${RECOMPILER} ${COMMON} ${PLATFORM_SOURCES} ${SHIM_SOURCES} ${CLOTH_EXP_SOURCES} ${GAME_ENGINE_SOURCES} ${LAYER_SOURCES} ${GAME_SOURCES} ${CP_SOURCES}
    ${RENDER_SOURCES} ${UPSCALE_SOURCES})
add_dependencies(bbgpu host_shaders)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(bbgpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(bbgpu PRIVATE third_party/imgui third_party/imgui/backends)
# Dear ImGui stays private to libbbgpu.so. The library is linked into bb-probe, so its exports are
# in the global symbol scope; a Vulkan layer carrying its own Dear ImGui without -Bsymbolic
# (vkShade 0.1) had its ImGui_ImplVulkan_Init bound to this copy, which called the Vulkan loader
# with the layer's down-chain physical device handle ("Invalid physicalDevice", abort).
set_source_files_properties(third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_compile_definitions(bbgpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    BBCOOP_IN_GPU=1
    BB_DIAG_TRACERS=$<BOOL:${BB_DIAG_TRACERS}>
    BB_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf"
    BB_PARTY_ICONS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/art/party_icons.bin"
    BB_COOP_ART_PATH="${CMAKE_CURRENT_SOURCE_DIR}/art/coop_art.bin")
set_source_files_properties(shim/bbport_overlay.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
set_source_files_properties(shim/bbport_coop_hud.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/art/party_icons.bin;${CMAKE_CURRENT_SOURCE_DIR}/art/coop_art.bin")
target_include_directories(bbgpu PRIVATE . shim layer games cp ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include third_party/xbyak)
# Stamp exact release tag & git commit SHA into startup logs and crash black-box (only 2 TUs include it).
find_package(Git QUIET)
set(BB_GIT_COMMIT "unknown")
set(BB_GIT_TAG "dev")
set(_bb_git_sha "")
set(_bb_git_tag "")
if (GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
        OUTPUT_VARIABLE _bb_git_sha OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --exact-match HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
        OUTPUT_VARIABLE _bb_git_tag OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if (NOT _bb_git_tag)
        execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --abbrev=0
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
            OUTPUT_VARIABLE _bb_git_tag OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
endif()
# Local VM / Podman release builders sync without the 2 GiB .git directory and export
# BB_TAG / BB_SHORT_SHA (and CI exports GITHUB_REF_NAME / GITHUB_SHA). Respect them so
# ninja-triggered CMake re-configures (e.g., GLOB mismatch) never clobber bb_build_version.h
# back to "dev" / "unknown".
if (NOT _bb_git_sha AND DEFINED ENV{BB_SHORT_SHA} AND NOT "$ENV{BB_SHORT_SHA}" STREQUAL "")
    set(_bb_git_sha "$ENV{BB_SHORT_SHA}")
elseif (NOT _bb_git_sha AND DEFINED ENV{GITHUB_SHA} AND NOT "$ENV{GITHUB_SHA}" STREQUAL "")
    string(SUBSTRING "$ENV{GITHUB_SHA}" 0 7 _bb_git_sha)
endif()
if (NOT _bb_git_tag AND DEFINED ENV{BB_TAG} AND NOT "$ENV{BB_TAG}" STREQUAL "")
    set(_bb_git_tag "$ENV{BB_TAG}")
elseif (NOT _bb_git_tag AND DEFINED ENV{GITHUB_REF_NAME} AND NOT "$ENV{GITHUB_REF_NAME}" STREQUAL "")
    set(_bb_git_tag "$ENV{GITHUB_REF_NAME}")
endif()
if (_bb_git_sha)
    set(BB_GIT_COMMIT "${_bb_git_sha}")
endif()
if (_bb_git_tag)
    set(BB_GIT_TAG "${_bb_git_tag}")
endif()
set(_bb_ver_hdr "${SHADER_INCLUDE}/bb_build_version.h")
set(_bb_ver_content "// Auto-generated by gpu/CMakeLists.txt\n#pragma once\n#define BB_BUILD_TAG \"${BB_GIT_TAG}\"\n#define BB_BUILD_COMMIT \"${BB_GIT_COMMIT}\"\n")
set(_bb_ver_existing "")
if (EXISTS "${_bb_ver_hdr}")
    file(READ "${_bb_ver_hdr}" _bb_ver_existing)
endif()
if (NOT _bb_ver_existing STREQUAL _bb_ver_content)
    file(MAKE_DIRECTORY "${SHADER_INCLUDE}")
    file(WRITE "${_bb_ver_hdr}" "${_bb_ver_content}")
endif()
if (WIN32)
    target_include_directories(bbgpu PUBLIC platform/win32/include)
    target_compile_definitions(bbgpu PRIVATE BB_HOST_BUILDING)
else()
    add_compile_definitions(BB_HOST_EXPORT=)
endif()
target_compile_definitions(bbgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(bbgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
# Loaded with bb-probe at startup (DT_NEEDED, never dlopen): thread_local access without a
# TLS descriptor call (_dl_tlsdesc_return was ~2% of the draw recording thread).
if (NOT WIN32)
    target_compile_options(bbgpu PRIVATE -ftls-model=initial-exec -fno-semantic-interposition)
    # Runtime symbols (runtime_memory_*, runtime_process_*) resolve against bb-probe, while all
    # functions defined inside libbbgpu.so bind locally without @plt indirection (enabling full LTO inlining).
    target_link_options(bbgpu PRIVATE -Wl,--allow-shlib-undefined -Wl,-Bsymbolic-functions)
endif()
if (WIN32)
    set(BB_GX_ENGINE_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/../dantelion_gx/build_win32/libbb_gx_engine_native.a")
else()
    if (EXISTS "/mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/sysroot/usr/lib")
        target_link_directories(bbgpu PUBLIC "/mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/sysroot/usr/lib")
    endif()
    set(BB_GX_ENGINE_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/../dantelion_gx/build/libbb_gx_engine_native.a")
endif()
file(GLOB BB_ATRAC9_SOURCES CONFIGURE_DEPENDS ../third_party/LibAtrac9/C/src/*.c)
add_library(bbatrac9 STATIC ${BB_ATRAC9_SOURCES})
target_include_directories(bbatrac9 PUBLIC ../third_party/LibAtrac9/C/src)
target_compile_options(bbatrac9 PRIVATE -w)
if (NOT WIN32)
    target_compile_options(bbatrac9 PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(bbgpu PRIVATE bbatrac9 ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan
    PkgConfig::SPIRV_TOOLS
    "${BB_GX_ENGINE_ARCHIVE}")
target_link_libraries(bbgpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::FFMPEG miniz::miniz ZLIB::ZLIB Zydis::Zydis sirit)
if (NOT WIN32)
    target_link_libraries(bbgpu PUBLIC PkgConfig::X11)
endif()

# Windows: the runtime (src/, C) and this library in one bb-probe.exe (on Linux build.sh links the
# runtime against libbbgpu.so). Below 1 TiB stay the host heap and thread stacks the game packs
# into 40-bit fields: no high-entropy address randomization.
if (WIN32)
    file(GLOB BB_RUNTIME_SOURCES CONFIGURE_DEPENDS ../src/runtime*.c)
    add_executable(bb-probe ../src/probe.c ../src/vulkan_smoke.c ${BB_RUNTIME_SOURCES}
        platform/win32/bb-probe.rc)
    set_target_properties(bb-probe PROPERTIES OUTPUT_NAME "Bloodborne" C_STANDARD 11 C_EXTENSIONS ON
        ENABLE_EXPORTS ON)
    target_compile_definitions(bb-probe PRIVATE BB_HOST_BUILDING)
    target_include_directories(bb-probe PRIVATE .. ../src)
    target_compile_options(bb-probe PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra>)
    target_link_libraries(bb-probe PRIVATE bbgpu "${BB_GX_ENGINE_ARCHIVE}" bbgpu bbatrac9 pthread ws2_32 bcrypt dbghelp winmm ole32 onecore gdi32 user32
        ${Vulkan_LIBRARIES})
    # Plain -l names in the packages' CMake files (Zydis: Zycore) are found in the sysroot.
    foreach(root ${CMAKE_FIND_ROOT_PATH})
        target_link_directories(bb-probe PRIVATE ${root}/lib)
    endforeach()
    target_link_options(bb-probe PRIVATE -Wl,--disable-high-entropy-va
        -Wl,--stack,16777216 -Wl,--error-limit=0)
endif()

# Explicit test targets; neither launches the game nor needs a Vulkan device.
add_executable(motion-history-test EXCLUDE_FROM_ALL ../tests/test_motion_history.cpp)
target_compile_options(motion-history-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(motion-history-test PRIVATE ..)
add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(motion-shader-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_link_libraries(motion-shader-test PRIVATE bbgpu)
add_executable(ui-composition-test EXCLUDE_FROM_ALL ../tests/test_ui_composition.cpp)
target_compile_options(ui-composition-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-test PRIVATE ..)
add_executable(ui-resources-test EXCLUDE_FROM_ALL ../tests/test_ui_resources.cpp)
target_compile_options(ui-resources-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-resources-test PRIVATE ..)
add_executable(cp-decoder-test EXCLUDE_FROM_ALL ../tests/test_cp_decoder.cpp cp/cp_decoder.cpp)
target_compile_options(cp-decoder-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(cp-decoder-test PRIVATE cp)
add_executable(fx-init-clear-test EXCLUDE_FROM_ALL ../tests/test_fx_init_clear.cpp cp/cp_decoder.cpp)
target_compile_options(fx-init-clear-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(fx-init-clear-test PRIVATE . shim)
add_executable(effect-flags-test EXCLUDE_FROM_ALL ../tests/test_effect_flags.cpp)
target_compile_options(effect-flags-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(effect-flags-test PRIVATE shim)
add_executable(settings-test EXCLUDE_FROM_ALL ../tests/test_settings.cpp
    shim/bbport_settings.cpp shim/bbport_menu_i18n.cpp)
target_compile_options(settings-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(settings-test PRIVATE . .. shim)
add_executable(menu-i18n-test EXCLUDE_FROM_ALL ../tests/test_menu_i18n.cpp
    shim/bbport_menu_i18n.cpp shim/bbport_settings.cpp)
target_compile_options(menu-i18n-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(menu-i18n-test PRIVATE . .. shim)

add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(scene-resolution-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
# The test's Vulkan-Hpp inline methods have a different set of platform extensions
# from vk_platform.cpp. Keep them local and use an explicit dispatcher in the test.
target_compile_options(scene-resolution-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_scene_resolution.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(scene-resolution-test PRIVATE bbgpu)
add_executable(taa-shader-test EXCLUDE_FROM_ALL ../tests/test_taa_shader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(taa-shader-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(taa-shader-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_taa_shader.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(taa-shader-test PRIVATE bbgpu)
add_dependencies(taa-shader-test host_shaders)

add_executable(camera-motion-test EXCLUDE_FROM_ALL ../tests/test_camera_motion.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(camera-motion-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(camera-motion-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(camera-motion-test PRIVATE bbgpu)
add_dependencies(camera-motion-test host_shaders)

add_executable(translation-memory-test EXCLUDE_FROM_ALL ../tests/test_translation_memory.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(translation-memory-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(translation-memory-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_translation_memory.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(translation-memory-test PRIVATE bbgpu)

# bbport: FSR 4 benchmark outside the game (tools/fsr4_bench.cpp): ninja -C out/gpu fsr4-bench.
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    shim/bbport_settings.cpp shim/bbport_menu_i18n.cpp)
target_include_directories(upscaler-support-test PRIVATE . .. shim)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)

add_executable(fsr4-bench EXCLUDE_FROM_ALL tools/fsr4_bench.cpp
    upscale/fsr411/fsr411.cpp)
target_include_directories(fsr4-bench PRIVATE upscale/fsr411)
target_link_libraries(fsr4-bench PRIVATE ffx-vulkan::fsr4-v07-vulkan ffx-vulkan::fsr4-v07-assets Vulkan::Vulkan)

# bbport online module (gpu/bbnet, libbbnet.so): built when its libraries are there (shell.nix);
# BB_NET=OFF leaves it out. Without it the port plays offline.
option(BB_NET "Build the online module (shadNet)" ON)
if (BB_NET)
    find_package(Protobuf CONFIG QUIET)
    if (NOT Protobuf_FOUND)
        find_package(Protobuf QUIET)
    endif()
    find_package(nlohmann_json CONFIG QUIET)
    if (NOT nlohmann_json_FOUND AND NOT TARGET nlohmann_json::nlohmann_json)
        include(FetchContent)
        set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
        set(JSON_Install OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(nlohmann_json
            GIT_REPOSITORY https://github.com/nlohmann/json.git
            GIT_TAG v3.11.3
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(nlohmann_json)
        set(nlohmann_json_FOUND TRUE)
    endif()
    find_package(OpenSSL QUIET)
    find_package(ZLIB QUIET)
    find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc)
    find_library(MINIUPNPC_LIBRARY NAMES miniupnpc)
    if (NOT MINIUPNPC_INCLUDE OR NOT MINIUPNPC_LIBRARY)
        include(FetchContent)
        set(UPNPC_BUILD_STATIC ON CACHE BOOL "" FORCE)
        set(UPNPC_BUILD_SHARED OFF CACHE BOOL "" FORCE)
        set(UPNPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(UPNPC_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
        set(NO_GETADDRINFO OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(miniupnpc
            GIT_REPOSITORY https://github.com/miniupnp/miniupnp.git
            GIT_TAG miniupnpc_2_2_8
            GIT_SHALLOW TRUE
            SOURCE_SUBDIR miniupnpc)
        FetchContent_MakeAvailable(miniupnpc)
        set(MINIUPNPC_INCLUDE "${miniupnpc_SOURCE_DIR}/miniupnpc/include")
        set(MINIUPNPC_LIBRARY libminiupnpc-static)
    endif()
    if (Protobuf_FOUND AND (nlohmann_json_FOUND OR TARGET nlohmann_json::nlohmann_json) AND
        OpenSSL_FOUND AND ZLIB_FOUND AND MINIUPNPC_INCLUDE AND MINIUPNPC_LIBRARY)
        add_subdirectory(bbnet20)
        if (WIN32)
            message(STATUS "Online module: on (bbnet20.dll)")
        else()
            message(STATUS "Online module: on (libbbnet20.so)")
        endif()
    else()
        # Named one by one (#145: "the build has no online module" with no hint why).
        set(missing "")
        foreach(dep Protobuf nlohmann_json OpenSSL ZLIB)
            if (NOT ${dep}_FOUND)
                list(APPEND missing ${dep})
            endif()
        endforeach()
        if (NOT MINIUPNPC_INCLUDE OR NOT MINIUPNPC_LIBRARY)
            list(APPEND missing miniupnpc)
        endif()
        list(JOIN missing ", " missing)
        message(STATUS "Online module: off (missing: ${missing}; shell.nix lists the packages)")
    endif()
    if (Protobuf_FOUND AND (nlohmann_json_FOUND OR TARGET nlohmann_json::nlohmann_json) AND
        OpenSSL_FOUND AND ZLIB_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bbcoop/CMakeLists.txt")
        add_subdirectory(bbcoop)
        if (WIN32)
            message(STATUS "Co-op module: on (bbcoop.dll, Yharnam Together)")
        else()
            message(STATUS "Co-op module: on (libbbcoop.so, Yharnam Together)")
        endif()
    endif()
endif()

# bbport: the shader corpus replay (render/shader_capture.h): ninja -C out/gpu shader-corpus-test.
add_executable(shader-corpus-test EXCLUDE_FROM_ALL ../tests/test_shader_corpus.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(shader-corpus-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_compile_options(shader-corpus-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(shader-corpus-test PRIVATE bbgpu)

add_executable(srt-walker-fault-test EXCLUDE_FROM_ALL ../tests/test_srt_walker_fault.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(srt-walker-fault-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_compile_options(srt-walker-fault-test PRIVATE -UNDEBUG -Wall -Wextra)
target_link_libraries(srt-walker-fault-test PRIVATE bbgpu)

add_executable(crash-blackbox-test EXCLUDE_FROM_ALL ../tests/test_crash_blackbox.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(crash-blackbox-test PRIVATE .. . shim)
target_compile_options(crash-blackbox-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(crash-blackbox-test PRIVATE bbgpu)

add_executable(item-spawner-test EXCLUDE_FROM_ALL ../tests/test_item_spawner.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(item-spawner-test PRIVATE .. . shim)
target_compile_options(item-spawner-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(item-spawner-test PRIVATE bbgpu)

add_executable(gparam-lerp-fix-test EXCLUDE_FROM_ALL ../tests/test_gparam_lerp_fix.cpp)
target_include_directories(gparam-lerp-fix-test PRIVATE shim)
target_compile_options(gparam-lerp-fix-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(remo-seam-test EXCLUDE_FROM_ALL ../tests/test_remo_seam.cpp)
target_include_directories(remo-seam-test PRIVATE shim)
target_compile_options(remo-seam-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(yebis-bloom-math-test EXCLUDE_FROM_ALL ../tests/test_yebis_bloom_math.cpp)
target_include_directories(yebis-bloom-math-test PRIVATE .)
target_compile_options(yebis-bloom-math-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(native-stream-batch-dirty-test EXCLUDE_FROM_ALL
    ../tests/test_native_stream_batch_dirty.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(native-stream-batch-dirty-test PRIVATE .. . shim)
target_compile_options(native-stream-batch-dirty-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(native-stream-batch-dirty-test PRIVATE bbgpu)

add_executable(shader-ids-test EXCLUDE_FROM_ALL ../tests/test_shader_ids.cpp)
target_include_directories(shader-ids-test PRIVATE .)
target_compile_options(shader-ids-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(native-shaders-amd-test EXCLUDE_FROM_ALL
    ../tests/test_native_shaders_amd.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(native-shaders-amd-test PRIVATE .. . shim)
target_compile_options(native-shaders-amd-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(native-shaders-amd-test PRIVATE bbgpu)

add_executable(present-pacing-test EXCLUDE_FROM_ALL ../tests/test_present_pacing.cpp)
target_include_directories(present-pacing-test PRIVATE . shim)
target_link_libraries(present-pacing-test PRIVATE ZLIB::ZLIB)
target_compile_options(present-pacing-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(ui-interp-test EXCLUDE_FROM_ALL ../tests/test_ui_interp.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(ui-interp-test PRIVATE .. . shim)
target_link_libraries(ui-interp-test PRIVATE bbgpu)
target_compile_options(ui-interp-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(static-mesh-registry-test EXCLUDE_FROM_ALL ../tests/test_static_mesh_registry.cpp)
target_include_directories(static-mesh-registry-test PRIVATE .)
target_compile_options(static-mesh-registry-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(bindless-registry-test EXCLUDE_FROM_ALL ../tests/test_bindless_registry.cpp)
target_include_directories(bindless-registry-test PRIVATE .)
target_compile_options(bindless-registry-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(gbuf-mdi-test EXCLUDE_FROM_ALL ../tests/test_gbuf_mdi.cpp)
target_include_directories(gbuf-mdi-test PRIVATE .)
target_compile_options(gbuf-mdi-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(clustered-lights-test EXCLUDE_FROM_ALL ../tests/test_clustered_lights.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(clustered-lights-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(clustered-lights-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(clustered-lights-test PRIVATE bbgpu)
add_dependencies(clustered-lights-test host_shaders)

add_executable(volumetric-fog-test EXCLUDE_FROM_ALL ../tests/test_volumetric_fog.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(volumetric-fog-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(volumetric-fog-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(volumetric-fog-test PRIVATE bbgpu)
add_dependencies(volumetric-fog-test host_shaders)

add_executable(rt-accel-test EXCLUDE_FROM_ALL ../tests/test_rt_accel.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-accel-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-accel-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-accel-test PRIVATE bbgpu)
add_dependencies(rt-accel-test host_shaders)

add_executable(rt-shadows-test EXCLUDE_FROM_ALL ../tests/test_rt_shadows.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-shadows-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-shadows-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-shadows-test PRIVATE bbgpu)
add_dependencies(rt-shadows-test host_shaders)

add_executable(rt-reflections-test EXCLUDE_FROM_ALL ../tests/test_rt_reflections.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-reflections-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-reflections-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-reflections-test PRIVATE bbgpu)
add_dependencies(rt-reflections-test host_shaders)

add_executable(rt-gi-test EXCLUDE_FROM_ALL ../tests/test_rt_gi.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-gi-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-gi-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-gi-test PRIVATE bbgpu)
add_dependencies(rt-gi-test host_shaders)

add_executable(rt-emissive-pool-test EXCLUDE_FROM_ALL ../tests/test_rt_emissive_pool.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-emissive-pool-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-emissive-pool-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-emissive-pool-test PRIVATE bbgpu)
add_dependencies(rt-emissive-pool-test host_shaders)

add_executable(rt-restir-di-test EXCLUDE_FROM_ALL ../tests/test_rt_restir_di.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-restir-di-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-restir-di-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-restir-di-test PRIVATE bbgpu)
add_dependencies(rt-restir-di-test host_shaders)

add_executable(rt-hash-grid-test EXCLUDE_FROM_ALL ../tests/test_rt_hash_grid.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-hash-grid-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-hash-grid-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-hash-grid-test PRIVATE bbgpu)
add_dependencies(rt-hash-grid-test host_shaders)

add_executable(rt-path-tracer-test EXCLUDE_FROM_ALL ../tests/test_rt_path_tracer.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(rt-path-tracer-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(rt-path-tracer-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(rt-path-tracer-test PRIVATE bbgpu)
add_dependencies(rt-path-tracer-test host_shaders)

add_executable(dlss-rr-test EXCLUDE_FROM_ALL ../tests/test_dlss_rr.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(dlss-rr-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(dlss-rr-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(dlss-rr-test PRIVATE bbgpu)
add_dependencies(dlss-rr-test host_shaders)

add_executable(gpu-skinning-test EXCLUDE_FROM_ALL ../tests/test_gpu_skinning.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(gpu-skinning-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(gpu-skinning-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra -Werror)
target_link_libraries(gpu-skinning-test PRIVATE bbgpu)
add_dependencies(gpu-skinning-test host_shaders)

add_executable(pipeline-store-integrity-test EXCLUDE_FROM_ALL ../tests/test_pipeline_store_integrity.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(pipeline-store-integrity-test PRIVATE . shim ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(pipeline-store-integrity-test PRIVATE -UNDEBUG -fPIC -Wall -Wextra)
target_link_libraries(pipeline-store-integrity-test PRIVATE bbgpu)
add_dependencies(pipeline-store-integrity-test host_shaders)
