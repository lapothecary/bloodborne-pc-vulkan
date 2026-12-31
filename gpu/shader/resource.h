// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader translator: the resources a shader binds. Each is described by where its sharp
// is read at draw time (SharpFetch: per dword a flat user data slot or an immediate), the post
// operation the shader applied to the sharp, and how the shader uses it. The push data block
// (viewport transform, user data registers, buffer offsets) is defined here as well.
#pragma once

#include <array>
#include <cstring>
#include <limits>

#include <boost/container/static_vector.hpp>

#include "common/assert.h"
#include "common/types.h"
#include "gcn/sharps.h"
#include "shader/ir/type.h"

namespace Shader {

static constexpr u32 NUM_USER_DATA_REGS = 16;
static constexpr u32 NUM_IMAGES = 64;
static constexpr u32 NUM_BUFFERS = 40;
static constexpr u32 NUM_SAMPLERS = 16;
static constexpr u32 NUM_FMASKS = 8;

/// A dword index in the flattened user data.
using SharpLocation = u16;
constexpr SharpLocation UNKNOWN_LOCATION = std::numeric_limits<u16>::max();

/// How to assemble a sharp of type T: dwords from the flat user data (load_mask) or constants.
template <typename T>
struct SharpFetch {
    static constexpr std::size_t N = sizeof(T) / sizeof(u32);
    static_assert(N <= 8);

    std::array<u32, N> immediates;
    std::array<SharpLocation, N> offsets;
    u8 load_mask;

    bool operator==(const SharpFetch&) const = default;

    /// False if a dword's location is unknown (its read was not flattened).
    template <u32 num_dwords = N>
        requires(num_dwords <= N)
    constexpr bool Fetch(const u32* flatbuf, T* out) const {
        constexpr u8 all_loaded = static_cast<u8>((1u << num_dwords) - 1u);
        if ((load_mask & all_loaded) == all_loaded) [[likely]] {
            const SharpLocation o0 = offsets[0];
            if (o0 != UNKNOWN_LOCATION) [[likely]] {
                if constexpr (num_dwords == 4) {
                    if (offsets[1] == o0 + 1 && offsets[2] == o0 + 2 &&
                        offsets[3] == o0 + 3) [[likely]] {
                        std::memcpy(out, flatbuf + o0, 4 * sizeof(u32));
                        return true;
                    }
                } else if constexpr (num_dwords == 8) {
                    if (offsets[1] == o0 + 1 && offsets[2] == o0 + 2 &&
                        offsets[3] == o0 + 3 && offsets[4] == o0 + 4 &&
                        offsets[5] == o0 + 5 && offsets[6] == o0 + 6 &&
                        offsets[7] == o0 + 7) [[likely]] {
                        std::memcpy(out, flatbuf + o0, 8 * sizeof(u32));
                        return true;
                    }
                }
            }
        }
        std::array<u32, num_dwords> dwords;
        u8 mask = load_mask;
        for (u32 i = 0; i < num_dwords; i++, mask >>= 1) {
            if (offsets[i] == UNKNOWN_LOCATION) {
                return false;
            }
            dwords[i] = (mask & 1) ? flatbuf[offsets[i]] : immediates[i];
        }
        std::memcpy(out, dwords.data(), sizeof(dwords));
        return true;
    }
};

/// Edits the shader made to a sharp before use (see the resource discovery pass).
enum class SharpFetchPostOp : u8 {
    None,
    // Buffers
    BitwiseOrDw1WithImm,
    OffsetByProgramBase,
    // Images
    ConvertCubeTo2DArray,
    // Samplers
    DisableAnisoIfSingleLod,
    ForceRepeatXyzClamp,
    ForceLastTexelXyClamp,
    ClearAnisoRatioAndThreshold,
};

enum class BufferType : u8 {
    Guest,
    Flatbuf,      ///< the flattened user data (ReadConst)
    BdaPagetable, ///< the page table of buffer device addresses (DMA, paged buffers)
    FaultBuffer,  ///< DMA reads of unmapped pages are reported here
    GdsBuffer,
    SharedMemory, ///< LDS as a storage buffer
    ClipPlanes,
};

struct BufferResource {
    SharpFetch<::Gcn::Buffer> sharp_fetch{};
    IR::Type used_types{};
    BufferType buffer_type{};
    bool is_written{};
    bool is_formatted{};
    SharpFetchPostOp post_op{};
    u32 post_op_dw1_mask{};

    bool IsSpecial() const noexcept {
        return buffer_type != BufferType::Guest;
    }

    constexpr ::Gcn::Buffer GetSharpDirect(const u32* flat, VAddr pgm_base) const noexcept {
        ::Gcn::Buffer buffer;
        if (!sharp_fetch.Fetch(flat, &buffer)) {
            return ::Gcn::Buffer::Null();
        }
        if (post_op == SharpFetchPostOp::BitwiseOrDw1WithImm) {
            reinterpret_cast<u32*>(&buffer)[1] |= post_op_dw1_mask;
        } else if (post_op == SharpFetchPostOp::OffsetByProgramBase) {
            buffer.base_address += pgm_base;
        }
        return buffer.Valid() ? buffer : ::Gcn::Buffer::Null();
    }

    /// The V# at draw time (a null buffer if it cannot be read or is invalid).
    constexpr ::Gcn::Buffer GetSharp(const auto& info) const noexcept {
        return GetSharpDirect(info.FlatUserData().data(),
                              post_op == SharpFetchPostOp::OffsetByProgramBase ? info.ProgramBase()
                                                                               : 0);
    }
};
using BufferResourceList = boost::container::static_vector<BufferResource, NUM_BUFFERS>;

/// BB_LAYER_MEMORY: a guest buffer of 64 MiB or more (a shader given nearly all memory as one
/// buffer) is reached through the page table, not as one bound range: the game's memory is in
/// several buffers (its chunks, VRAM mirrors). docs/MEMORY_MODULE_PLAN.ru.md.
constexpr u64 PagedBufferMinSize = u64{64} << 20;
inline bool IsPagedBuffer(bool enabled, const ::Gcn::Buffer& sharp, u64 pgm_hash = 0,
                          u64 copy_shader_hash = 0) {
    if (!enabled || sharp.base_address == 0) {
        return false;
    }
    if (copy_shader_hash != 0 && pgm_hash == copy_shader_hash && sharp.GetStride() == 4) {
        return true;
    }
    return u64(sharp.GetSize()) >= PagedBufferMinSize;
}

/// Storage access to one mip level where the host cannot address levels in image operations:
/// a constant level is bound alone, a dynamic one as an array of single-level views.
enum class MipStorageFallbackMode : u16 {
    None,
    DynamicIndex,
    ConstantIndex,
};

struct ImageResource {
    SharpFetch<::Gcn::Image> sharp_fetch{};
    bool is_depth{};
    bool is_atomic{};
    bool is_array{};
    bool is_written{};
    bool is_r128{}; ///< a 4-dword T#
    /// Read other than by normalized sampling without offsets (texel loads, size queries,
    /// offsets): needs the native-size image, not a reduced scene proxy.
    bool needs_native{};
    u8 constant_mip_index{};
    MipStorageFallbackMode mip_fallback_mode{};
    SharpFetchPostOp post_op{};

    constexpr ::Gcn::Image GetSharpDirect(const u32* flat) const noexcept {
        ::Gcn::Image image{};
        if (!Fetch(flat, &image)) {
            return ::Gcn::Image::Null(is_depth);
        }
        if (post_op == SharpFetchPostOp::ConvertCubeTo2DArray) {
            image.type = u64(::Gcn::ImageType::Color2DArray);
            image.depth = (image.depth + 1) * 6 - 1;
        }
        if (!image.Valid()) {
            return ::Gcn::Image::Null(is_depth);
        }
        if (is_depth) {
            const auto format = image.GetDataFmt();
            if (format != ::Gcn::DataFormat::Format16 && format != ::Gcn::DataFormat::Format32) {
                return ::Gcn::Image::Null(true);
            }
        }
        return image;
    }

    /// The T# at draw time; a null image (depth or color) if unreadable or invalid, and for
    /// depth reads of formats other than 16/32-bit.
    constexpr ::Gcn::Image GetSharp(const auto& info) const noexcept {
        return GetSharpDirect(info.FlatUserData().data());
    }

    /// A 4-dword T# has its pitch equal to the width.
    constexpr bool Fetch(const u32* flatbuf, ::Gcn::Image* out) const {
        if (!is_r128) {
            return sharp_fetch.Fetch(flatbuf, out);
        }
        if (!sharp_fetch.Fetch<4>(flatbuf, out)) {
            return false;
        }
        out->pitch = out->width;
        return true;
    }

    constexpr u32 NumBindingsDirect(const ::Gcn::Image& tsharp) const noexcept {
        if (mip_fallback_mode != MipStorageFallbackMode::DynamicIndex) {
            return 1;
        }
        return tsharp.last_level - tsharp.base_level + 1;
    }

    u32 NumBindings(const auto& info) const {
        if (mip_fallback_mode != MipStorageFallbackMode::DynamicIndex) {
            return 1;
        }
        const ::Gcn::Image tsharp = GetSharp(info);
        return tsharp.last_level - tsharp.base_level + 1;
    }
};
using ImageResourceList = boost::container::static_vector<ImageResource, NUM_IMAGES>;

struct SamplerResource {
    SharpFetch<::Gcn::Sampler> sharp_fetch{};
    SharpFetchPostOp post_op{};
    SharpLocation post_op_tsharp_dw3_off{}; ///< DisableAnisoIfSingleLod: the T#'s dword 3
    bool is_depth{};
    /// Explicit-LOD (`textureLod`) or array/cubemap sampling: must not receive upscaler negative
    /// `SceneMipBias` (Vulkan §16.8.7 adds `mipLodBias` even to `OpImageSampleExplicitLod`).
    bool no_lod_bias{};
    /// Sampled against a PS4 cubemap exposed as Vulkan `2DArray` (`image.IsCube()` or
    /// `ConvertCubeTo2DArray`). Uses the 2 trailing padding bytes (keeps `sizeof == 36`).
    bool cube_clamp_edge{};
    /// Sampled against any non-cubemap image (`2D`/`2DArray`/`3D`/`1D`): disables pure-cube clamp
    /// on mixed-use samplers so 2D repeat wrapping is never altered.
    bool used_non_cube{};

    /// True when every access on this binding reads a PS4 cubemap exposed as Vulkan `2DArray`
    /// and never a plain non-cube texture. PS4 GCN applies seamless cube-face filtering even with
    /// `ClampMode::Wrap`, whereas Vulkan `2DArray` with `eRepeat` wraps bilinear taps near face
    /// seams to the opposite edge of the face across all mip levels. Clamping `clamp_x/y` to
    /// `ClampLastTexel` (`eClampToEdge`) prevents opposite-edge wrapping at every mip level.
    [[nodiscard]] constexpr bool IsPureCubeClamp() const noexcept {
        return cube_clamp_edge && !used_non_cube && !is_depth &&
               post_op != SharpFetchPostOp::ForceRepeatXyzClamp;
    }

    constexpr ::Gcn::Sampler GetSharpDirect(const u32* flat) const noexcept {
        ::Gcn::Sampler sampler{};
        sharp_fetch.Fetch(flat, &sampler);
        switch (post_op) {
        case SharpFetchPostOp::DisableAnisoIfSingleLod: {
            const u32 tsharp_dw3 = flat[post_op_tsharp_dw3_off];
            if (((tsharp_dw3 >> 12) & 0xff) == 0) {
                sampler.max_aniso = ::Gcn::AnisoRatio::One;
            }
            break;
        }
        case SharpFetchPostOp::ForceRepeatXyzClamp:
            sampler.clamp_x = ::Gcn::ClampMode::Wrap;
            sampler.clamp_y = ::Gcn::ClampMode::Wrap;
            sampler.clamp_z = ::Gcn::ClampMode::Wrap;
            break;
        case SharpFetchPostOp::ForceLastTexelXyClamp:
            sampler.clamp_x = ::Gcn::ClampMode::ClampLastTexel;
            sampler.clamp_y = ::Gcn::ClampMode::ClampLastTexel;
            sampler.clamp_z = ::Gcn::ClampMode::Wrap;
            break;
        case SharpFetchPostOp::ClearAnisoRatioAndThreshold:
            sampler.max_aniso = ::Gcn::AnisoRatio::One;
            sampler.aniso_threshold = 0;
            break;
        default:
            break;
        }
        return sampler;
    }

    constexpr ::Gcn::Sampler GetSharp(const auto& info) const noexcept {
        return GetSharpDirect(info.FlatUserData().data());
    }
};
using SamplerResourceList = boost::container::static_vector<SamplerResource, NUM_SAMPLERS>;
static_assert(sizeof(SamplerResource) == 36);

/// Deduplicates `SamplerResource` entries WITHOUT comparing `no_lod_bias`, `cube_clamp_edge`, or
/// `used_non_cube` (preserving descriptor binding indices across all native shaders and cached
/// recipes) and merges those usage flags onto the existing binding via bitwise OR.
[[nodiscard]] inline u32 AddOrMergeSamplerResource(SamplerResourceList& samplers,
                                                   const SamplerResource& desc) {
    for (u32 i = 0; i < static_cast<u32>(samplers.size()); ++i) {
        const SamplerResource& other = samplers[i];
        if (desc.sharp_fetch == other.sharp_fetch && desc.post_op == other.post_op &&
            desc.post_op_tsharp_dw3_off == other.post_op_tsharp_dw3_off &&
            desc.is_depth == other.is_depth) {
            samplers[i].no_lod_bias |= desc.no_lod_bias;
            samplers[i].cube_clamp_edge |= desc.cube_clamp_edge;
            samplers[i].used_non_cube |= desc.used_non_cube;
            return i;
        }
    }
    samplers.push_back(desc);
    return static_cast<u32>(samplers.size()) - 1u;
}

/// An FMask T# (its size specializes the shader; reads are answered with constants).
struct FMaskResource {
    SharpLocation sharp_idx;

    constexpr ::Gcn::Image GetSharpDirect(const u32* flat) const noexcept {
        return *reinterpret_cast<const ::Gcn::Image*>(&flat[sharp_idx]);
    }

    constexpr ::Gcn::Image GetSharp(const auto& info) const noexcept {
        return info.template ReadUdSharp<::Gcn::Image>(sharp_idx);
    }
};
using FMaskResourceList = boost::container::static_vector<FMaskResource, NUM_FMASKS>;

/// The push constant block shared by a pipeline's stages.
struct PushData {
    static constexpr u32 XOffsetIndex = 0;
    static constexpr u32 YOffsetIndex = 1;
    static constexpr u32 XScaleIndex = 2;
    static constexpr u32 YScaleIndex = 3;
    static constexpr u32 UdRegsIndex = 4;
    static constexpr u32 BufOffsetIndex = UdRegsIndex + NUM_USER_DATA_REGS / 4;
    static constexpr u32 MotionParamIndex = BufOffsetIndex + NUM_BUFFERS / 16 + 1;
    static constexpr u32 SceneSizeIndex = MotionParamIndex + 1;

    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    std::array<u32, NUM_USER_DATA_REGS> ud_regs;
    std::array<u8, NUM_BUFFERS> buf_offsets; ///< buffer offsets below the alignment (bytes)
    u32 motion_param; ///< object motion parameter index (0: off)
    u32 scene_size;   ///< reduced width | height << 16; 0 for native pixel coordinates

    void AddOffset(u32 binding, u32 offset) {
        ASSERT(offset < 256 && binding < buf_offsets.size());
        buf_offsets[binding] = offset;
    }
};
static_assert(sizeof(PushData) <= 128, "PushData exceeds the push constant size Vulkan guarantees");

} // namespace Shader
