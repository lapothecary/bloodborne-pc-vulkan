// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 11 (Target C): Soft-Particle VFX, Scaleform GFx 2D HUD & Small-Draw Run Batcher on Stage A.

#include "render/vk_vfx_ui_batch.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__AVX2__) || defined(__F16C__)
#include <immintrin.h>
#endif

#include "buffers/direct_buffers.h"
#include "common/alignment.h"
#include "cp/cp_tasks.h"
#include "render/raster_internal.h"
#include "shader/backend/spirv/native_shaders.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

extern "C" bool BbLookupMappedEnd(u64 address, uintptr_t& out_end);

namespace Vulkan {

namespace {

constexpr u64 kLightAccVsHash = 0x000000008747a367ULL;
constexpr u64 kVsmShadowVsHash = 0x00000000167daba6ULL;

constexpr u64 kScaleform2404VsHash = 0x0000000024042a9bULL;
constexpr u64 kScaleformE94BVsHash = 0x00000000e94b5b06ULL;
constexpr u64 kScaleformA400VsHash = 0x00000000a400228bULL;

constexpr u64 kFfxTessLsHash = 0x000000004cd21a0fULL;
constexpr u64 kFfxQuadVsHash = 0x0000000041ae600fULL;

constexpr bool IsTargetVsOrLsHash(u64 h) noexcept {
    return h == kScaleform2404VsHash || h == kScaleformE94BVsHash || h == kScaleformA400VsHash ||
           h == kFfxTessLsHash || h == kFfxQuadVsHash;
}

constexpr bool IsFfxHsHash(u64 h) noexcept {
    return h == 0x000000008453cd1cULL || h == 0x00000000bc234799ULL ||
           h == 0x00000000d67db0efULL;
}

constexpr bool IsFfxDsHash(u64 h) noexcept {
    return h == 0x000000007f03e945ULL || h == 0x000000000c1888bdULL ||
           h == 0x000000000c6f6c39ULL || h == 0x0000000052d756dfULL ||
           h == 0x00000000da35f466ULL;
}

constexpr bool IsFfxSoftPsHash(u64 h) noexcept {
    return h == 0x0000000071c96598ULL || h == 0x000000005e224cb6ULL ||
           h == 0x00000000d729c469ULL || h == 0x0000000020739372ULL;
}

constexpr bool IsFfxSoft2MrtPsHash(u64 h) noexcept {
    return h == 0x00000000d729c469ULL || h == 0x0000000020739372ULL;
}

constexpr s32 RegWordToStageBSlot(u32 reg_word) noexcept {
    if (reg_word >= 0xA000u && reg_word < 0xA000u + 114u * 8u) {
        return static_cast<s32>(reg_word - 0xA000u);
    }
    if (reg_word >= 0xC038u && reg_word < 0xC040u) {
        return static_cast<s32>(114u * 8u + (reg_word - 0xC038u));
    }
    if (reg_word >= 0xC240u && reg_word < 0xC240u + 3u * 8u) {
        return static_cast<s32>(115u * 8u + (reg_word - 0xC240u));
    }
    return -1;
}

void ZeroStageBWordRange(VfxUiBatcher::StageBChunks& c, u32 first_word, u32 word_count) noexcept {
    for (u32 w = first_word; w < first_word + word_count; ++w) {
        const s32 slot = RegWordToStageBSlot(w);
        if (slot >= 0) {
            c[static_cast<size_t>(slot)] = 0u;
        }
    }
}

static_assert(Gcn::RegDirty::StageBNumChunks == 118u && Gcn::RegDirty::StageBChunkWords == 8u);
static_assert(Gcn::RegDirty::StageBChunkWordOffset(0u) == 0xA000u);
static_assert(Gcn::RegDirty::StageBChunkWordOffset(113u) == 0xA000u + 113u * 8u);
static_assert(Gcn::RegDirty::StageBChunkWordOffset(114u) == 0xC038u);
static_assert(Gcn::RegDirty::StageBChunkWordOffset(115u) == 0xC240u);
static_assert(Gcn::RegDirty::StageBChunkWordOffset(117u) == 0xC240u + 2u * 8u);

void CaptureStageBChunks(const Gcn::Regs& regs, VfxUiBatcher::StageBChunks& out) noexcept {
    const u32* const r = regs.reg_array.data();
    std::memcpy(&out[0u], r + 0xA000u, 114u * 8u * sizeof(u32));
    std::memcpy(&out[114u * 8u], r + 0xC038u, 8u * sizeof(u32));
    std::memcpy(&out[115u * 8u], r + 0xC240u, 3u * 8u * sizeof(u32));
}

void RestoreStageBChunks(Gcn::Regs& regs, const VfxUiBatcher::StageBChunks& in) noexcept {
    u32* const r = regs.reg_array.data();
    std::memcpy(r + 0xA000u, &in[0u], 114u * 8u * sizeof(u32));
    std::memcpy(r + 0xC038u, &in[114u * 8u], 8u * sizeof(u32));
    std::memcpy(r + 0xC240u, &in[115u * 8u], 3u * 8u * sizeof(u32));
}

void NormalizeStageBChunksForRun(VfxUiBatcher::StageBChunks& c) noexcept {
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, index_offset) / 4u), 1u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, index_base_address) / 4u), 2u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, index_buffer_type) / 4u), 1u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, draw_initiator) / 4u), 1u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, num_indices) / 4u), 1u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, enable_primitive_restart) / 4u),
                        1u);
    ZeroStageBWordRange(c, static_cast<u32>(offsetof(Gcn::Regs, primitive_restart_index) / 4u), 1u);
}

struct StageBRunMaskTable {
    VfxUiBatcher::StageBChunks mask{};
    std::array<u8, Gcn::RegDirty::StageBNumChunks> chunk_mode{}; // 0=skip, 1=full_eq, 2=masked
    u64 check_mask[2]{};
    StageBRunMaskTable() noexcept {
        mask.fill(~0u);
        NormalizeStageBChunksForRun(mask);
        for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
            const u32* m = &mask[bit * Gcn::RegDirty::StageBChunkWords];
            bool all_zero = true;
            bool all_ones = true;
            for (u32 k = 0; k < Gcn::RegDirty::StageBChunkWords; ++k) {
                if (m[k] != 0u) all_zero = false;
                if (m[k] != ~0u) all_ones = false;
            }
            chunk_mode[bit] = all_zero ? 0u : (all_ones ? 1u : 2u);
            if (!all_zero) {
                if (bit < 64u) {
                    check_mask[0] |= (1ULL << bit);
                } else {
                    check_mask[1] |= (1ULL << (bit - 64u));
                }
            }
        }
    }
};

bool StageBMatchesRun(const Gcn::Regs& regs, Gcn::RegDirty& dirty,
                      const VfxUiBatcher::StageBChunks& run_norm) noexcept {
    static const StageBRunMaskTable tbl{};
    u64 d0 = dirty.batch_stage_b_mask[0] & tbl.check_mask[0];
    u64 d1 = dirty.batch_stage_b_mask[1] & tbl.check_mask[1];
    if ((d0 | d1) == 0ULL) [[likely]] {
        dirty.ClearBatchStageBDirty();
        return true;
    }
    auto check_bit = [&](u32 bit) noexcept -> bool {
        const u8 mode = tbl.chunk_mode[bit];
        const u32* src = regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit);
        const u32* ref = &run_norm[bit * Gcn::RegDirty::StageBChunkWords];
        if (mode == 1u) {
            return std::memcmp(src, ref, Gcn::RegDirty::StageBChunkWords * sizeof(u32)) == 0;
        }
        const u32* m = &tbl.mask[bit * Gcn::RegDirty::StageBChunkWords];
        for (u32 k = 0; k < Gcn::RegDirty::StageBChunkWords; ++k) {
            if ((src[k] & m[k]) != ref[k]) {
                return false;
            }
        }
        return true;
    };
    while (d0) {
        const u32 bit = static_cast<u32>(std::countr_zero(d0));
        d0 &= (d0 - 1ULL);
        if (!check_bit(bit)) {
            return false;
        }
    }
    while (d1) {
        const u32 bit = 64u + static_cast<u32>(std::countr_zero(d1));
        d1 &= (d1 - 1ULL);
        if (!check_bit(bit)) {
            return false;
        }
    }
    dirty.ClearBatchStageBDirty();
    return true;
}

struct StageBDiffMask {
    u64 mask[2]{0ULL, 0ULL};
};

StageBDiffMask ComputeStageBDiff(const VfxUiBatcher::StageBChunks& prev,
                                 const VfxUiBatcher::StageBChunks& next) noexcept {
    StageBDiffMask diff{};
#if defined(__AVX2__)
    for (u32 bit = 0; bit < 64u; ++bit) {
        const __m256i va = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(&prev[bit * Gcn::RegDirty::StageBChunkWords]));
        const __m256i vb = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(&next[bit * Gcn::RegDirty::StageBChunkWords]));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(va, vb)) != -1) {
            diff.mask[0] |= (1ULL << bit);
        }
    }
    for (u32 bit = 64u; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        const __m256i va = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(&prev[bit * Gcn::RegDirty::StageBChunkWords]));
        const __m256i vb = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(&next[bit * Gcn::RegDirty::StageBChunkWords]));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(va, vb)) != -1) {
            diff.mask[1] |= (1ULL << (bit - 64u));
        }
    }
#else
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        if (std::memcmp(&prev[bit * Gcn::RegDirty::StageBChunkWords],
                        &next[bit * Gcn::RegDirty::StageBChunkWords],
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32)) != 0) {
            if (bit < 64u) {
                diff.mask[0] |= (1ULL << bit);
            } else {
                diff.mask[1] |= (1ULL << (bit - 64u));
            }
        }
    }
#endif
    return diff;
}

void ApplyStageBDiffDirty(const StageBDiffMask& diff, Gcn::RegDirty& dirty) noexcept {
    u64 m0 = diff.mask[0];
    u64 m1 = diff.mask[1];
    dirty.stage_b_mask[0] |= m0;
    dirty.stage_b_mask[1] |= m1;
    while (m0) {
        const u32 bit = static_cast<u32>(std::countr_zero(m0));
        m0 &= (m0 - 1ULL);
        dirty.blocks.set(Gcn::RegDirty::StageBChunkWordOffset(bit) / Gcn::RegDirty::BlockWords);
    }
    while (m1) {
        const u32 bit = 64u + static_cast<u32>(std::countr_zero(m1));
        m1 &= (m1 - 1ULL);
        dirty.blocks.set(Gcn::RegDirty::StageBChunkWordOffset(bit) / Gcn::RegDirty::BlockWords);
    }
}

bool IsReadableCpuSourceRange(VAddr addr, u64 size) noexcept {
    if (!addr || size == 0u) {
        return false;
    }
    if (VideoCore::DirectBuffers::IsTransientCueHeap(addr, size) ||
        VideoCore::DirectBuffers::IsTransientAuxCpuRing(addr, size)) {
        return true;
    }
    uintptr_t mapped_end = 0;
    return BbLookupMappedEnd(addr, mapped_end) && size <= (mapped_end - addr);
}

bool BatchLogEnabled() noexcept {
    static const bool on = [] {
        const char* env = std::getenv("BB_VFX_UI_BATCH_LOG");
        return env && env[0] == '1';
    }();
    return on;
}

float HalfToFloat(u16 h) noexcept {
#if defined(__F16C__)
    return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(static_cast<int>(h))));
#else
    const u32 sign = static_cast<u32>(h & 0x8000u) << 16u;
    const u32 exp = (h >> 10u) & 0x1Fu;
    const u32 mant = h & 0x03FFu;
    u32 bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            u32 m = mant;
            s32 e = -14;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (static_cast<u32>(e + 127) << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    return std::bit_cast<float>(bits);
#endif
}

constexpr std::array<float, 256> MakeUnorm8Lut() noexcept {
    std::array<float, 256> lut{};
    for (u32 i = 0; i < 256u; ++i) {
        lut[i] = static_cast<float>(i) / 255.0f;
    }
    return lut;
}
constexpr auto kUnorm8Lut = MakeUnorm8Lut();

u32 DataFormatByteSize(Gcn::DataFormat dfmt) noexcept {
    using DF = Gcn::DataFormat;
    switch (dfmt) {
    case DF::Format8:
        return 1u;
    case DF::Format16:
    case DF::Format8_8:
        return 2u;
    case DF::Format32:
    case DF::Format16_16:
    case DF::Format8_8_8_8:
    case DF::Format10_11_11:
    case DF::Format11_11_10:
    case DF::Format10_10_10_2:
    case DF::Format2_10_10_10:
        return 4u;
    case DF::Format32_32:
    case DF::Format16_16_16_16:
        return 8u;
    case DF::Format32_32_32:
        return 12u;
    case DF::Format32_32_32_32:
        return 16u;
    default:
        return 0u;
    }
}

float ConvertScalarFloat(u32 raw_u, s32 raw_s, u32 bits, Gcn::NumberFormat nfmt) noexcept {
    using NF = Gcn::NumberFormat;
    const u32 max_u = (bits == 32u) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    const s32 max_s = (bits == 32u) ? 0x7FFFFFFF : static_cast<s32>((1u << (bits - 1u)) - 1u);
    switch (nfmt) {
    case NF::Unorm:
        return static_cast<float>(raw_u) / static_cast<float>(max_u);
    case NF::Snorm:
        return std::max(-1.0f, static_cast<float>(raw_s) / static_cast<float>(max_s));
    case NF::Uscaled:
        return static_cast<float>(raw_u);
    case NF::Sscaled:
        return static_cast<float>(raw_s);
    case NF::Float:
        if (bits == 32u) {
            return std::bit_cast<float>(raw_u);
        }
        if (bits == 16u) {
            return HalfToFloat(static_cast<u16>(raw_u));
        }
        return 0.0f;
    default:
        return 0.0f;
    }
}

bool DecodeAttrFloat4(const Gcn::Buffer& vsharp, const u8* elem_ptr,
                      std::array<float, 4>& out) noexcept {
    using DF = Gcn::DataFormat;
    using NF = Gcn::NumberFormat;
    const DF dfmt = Gcn::DataFormat(vsharp.data_format);
    const NF nfmt = Gcn::NumberFormat(vsharp.num_format);
    if (Gcn::GetNumberClass(vsharp.GetNumberFmt()) != Gcn::NumberClass::Float) {
        return false;
    }
    if (vsharp.GetNumberConversion() != Gcn::NumberConversion::None) {
        return false;
    }

    std::array<float, 4> raw{0.0f, 0.0f, 0.0f, 1.0f};
    switch (dfmt) {
    case DF::Format32:
    case DF::Format32_32:
    case DF::Format32_32_32:
    case DF::Format32_32_32_32: {
        const u32 comps = (dfmt == DF::Format32)          ? 1u
                          : (dfmt == DF::Format32_32)     ? 2u
                          : (dfmt == DF::Format32_32_32)  ? 3u
                                                          : 4u;
        for (u32 c = 0; c < comps; ++c) {
            u32 u = 0;
            std::memcpy(&u, elem_ptr + c * 4u, 4u);
            raw[c] = ConvertScalarFloat(u, static_cast<s32>(u), 32u, nfmt);
        }
        break;
    }
    case DF::Format16:
    case DF::Format16_16:
    case DF::Format16_16_16_16: {
        const u32 comps = (dfmt == DF::Format16)             ? 1u
                          : (dfmt == DF::Format16_16)        ? 2u
                                                             : 4u;
        for (u32 c = 0; c < comps; ++c) {
            u16 u = 0;
            std::memcpy(&u, elem_ptr + c * 2u, 2u);
            raw[c] = ConvertScalarFloat(u, static_cast<s16>(u), 16u, nfmt);
        }
        break;
    }
    case DF::Format8:
    case DF::Format8_8:
    case DF::Format8_8_8_8: {
        const u32 comps = (dfmt == DF::Format8)         ? 1u
                          : (dfmt == DF::Format8_8)     ? 2u
                                                        : 4u;
        for (u32 c = 0; c < comps; ++c) {
            const u8 u = elem_ptr[c];
            raw[c] = ConvertScalarFloat(u, static_cast<s8>(u), 8u, nfmt);
        }
        break;
    }
    default:
        return false;
    }

    const Gcn::CompSwizzle sels[4]{
        Gcn::CompSwizzle(vsharp.dst_sel_x),
        Gcn::CompSwizzle(vsharp.dst_sel_y),
        Gcn::CompSwizzle(vsharp.dst_sel_z),
        Gcn::CompSwizzle(vsharp.dst_sel_w),
    };
    for (u32 i = 0; i < 4u; ++i) {
        switch (sels[i]) {
        case Gcn::CompSwizzle::Zero:
            out[i] = 0.0f;
            break;
        case Gcn::CompSwizzle::One:
            out[i] = 1.0f;
            break;
        case Gcn::CompSwizzle::Red:
            out[i] = raw[0];
            break;
        case Gcn::CompSwizzle::Green:
            out[i] = raw[1];
            break;
        case Gcn::CompSwizzle::Blue:
            out[i] = raw[2];
            break;
        case Gcn::CompSwizzle::Alpha:
            out[i] = raw[3];
            break;
        default:
            return false;
        }
    }
    return true;
}

struct FastFloat4Decoder {
    enum class Kind : u8 {
        Invalid = 0,
        F32x4_RGBA,
        F32x2_XY01,
        U8x4_Unorm_RGBA,
        U8x4_Unorm_BGRA,
        F16x4_RGBA,
        F16x2_XY01,
        Generic,
    };
    Kind kind = Kind::Invalid;
    Gcn::Buffer vsharp{};

    [[nodiscard]] bool IsValid() const noexcept {
        return kind != Kind::Invalid;
    }

    static FastFloat4Decoder Prepare(const Gcn::Buffer& vs) noexcept {
        using DF = Gcn::DataFormat;
        using NF = Gcn::NumberFormat;
        using CS = Gcn::CompSwizzle;
        FastFloat4Decoder d{};
        if (Gcn::GetNumberClass(vs.GetNumberFmt()) != Gcn::NumberClass::Float ||
            vs.GetNumberConversion() != Gcn::NumberConversion::None) {
            return d;
        }
        const DF dfmt = DF(vs.data_format);
        switch (dfmt) {
        case DF::Format32:
        case DF::Format32_32:
        case DF::Format32_32_32:
        case DF::Format32_32_32_32:
        case DF::Format16:
        case DF::Format16_16:
        case DF::Format16_16_16_16:
        case DF::Format8:
        case DF::Format8_8:
        case DF::Format8_8_8_8:
            break;
        default:
            return d;
        }
        const CS sx = CS(vs.dst_sel_x);
        const CS sy = CS(vs.dst_sel_y);
        const CS sz = CS(vs.dst_sel_z);
        const CS sw = CS(vs.dst_sel_w);
        const auto valid_sel = [](CS s) noexcept {
            return s == CS::Zero || s == CS::One || s == CS::Red || s == CS::Green ||
                   s == CS::Blue || s == CS::Alpha;
        };
        if (!valid_sel(sx) || !valid_sel(sy) || !valid_sel(sz) || !valid_sel(sw)) {
            return d;
        }
        d.vsharp = vs;
        const NF nfmt = NF(vs.num_format);
        const bool rgba = (sx == CS::Red && sy == CS::Green && sz == CS::Blue && sw == CS::Alpha);
        const bool xy01 = (sx == CS::Red && sy == CS::Green && (sz == CS::Blue || sz == CS::Zero) &&
                           (sw == CS::Alpha || sw == CS::One));
        if (dfmt == DF::Format32_32_32_32 && nfmt == NF::Float && rgba) {
            d.kind = Kind::F32x4_RGBA;
        } else if (dfmt == DF::Format32_32 && nfmt == NF::Float && xy01) {
            d.kind = Kind::F32x2_XY01;
        } else if (dfmt == DF::Format8_8_8_8 && nfmt == NF::Unorm && rgba) {
            d.kind = Kind::U8x4_Unorm_RGBA;
        } else if (dfmt == DF::Format8_8_8_8 && nfmt == NF::Unorm && sx == CS::Blue &&
                   sy == CS::Green && sz == CS::Red && sw == CS::Alpha) {
            d.kind = Kind::U8x4_Unorm_BGRA;
        } else if (dfmt == DF::Format16_16_16_16 && nfmt == NF::Float && rgba) {
            d.kind = Kind::F16x4_RGBA;
        } else if (dfmt == DF::Format16_16 && nfmt == NF::Float && xy01) {
            d.kind = Kind::F16x2_XY01;
        } else {
            d.kind = Kind::Generic;
        }
        return d;
    }

    [[gnu::always_inline]] void Decode(const u8* src, float out[4]) const noexcept {
        switch (kind) {
        case Kind::F32x4_RGBA:
            std::memcpy(out, src, 16u);
            return;
        case Kind::F32x2_XY01:
            std::memcpy(out, src, 8u);
            out[2] = 0.0f;
            out[3] = 1.0f;
            return;
        case Kind::U8x4_Unorm_RGBA:
            out[0] = kUnorm8Lut[src[0]];
            out[1] = kUnorm8Lut[src[1]];
            out[2] = kUnorm8Lut[src[2]];
            out[3] = kUnorm8Lut[src[3]];
            return;
        case Kind::U8x4_Unorm_BGRA:
            out[0] = kUnorm8Lut[src[2]];
            out[1] = kUnorm8Lut[src[1]];
            out[2] = kUnorm8Lut[src[0]];
            out[3] = kUnorm8Lut[src[3]];
            return;
        case Kind::F16x4_RGBA: {
#if defined(__F16C__)
            u64 h4 = 0;
            std::memcpy(&h4, src, 8u);
            _mm_storeu_ps(out, _mm_cvtph_ps(_mm_cvtsi64_si128(static_cast<long long>(h4))));
#else
            u16 h[4];
            std::memcpy(h, src, 8u);
            out[0] = HalfToFloat(h[0]);
            out[1] = HalfToFloat(h[1]);
            out[2] = HalfToFloat(h[2]);
            out[3] = HalfToFloat(h[3]);
#endif
            return;
        }
        case Kind::F16x2_XY01: {
#if defined(__F16C__)
            u32 h2 = 0;
            std::memcpy(&h2, src, 4u);
            alignas(16) float tmp[4];
            _mm_store_ps(tmp, _mm_cvtph_ps(_mm_cvtsi32_si128(static_cast<int>(h2))));
            out[0] = tmp[0];
            out[1] = tmp[1];
            out[2] = 0.0f;
            out[3] = 1.0f;
#else
            u16 h[2];
            std::memcpy(h, src, 4u);
            out[0] = HalfToFloat(h[0]);
            out[1] = HalfToFloat(h[1]);
            out[2] = 0.0f;
            out[3] = 1.0f;
#endif
            return;
        }
        default: {
            std::array<float, 4> tmp{};
            DecodeAttrFloat4(vsharp, src, tmp);
            std::memcpy(out, tmp.data(), 16u);
            return;
        }
        }
    }
};

bool DecodeAttrBitcastU32X(const Gcn::Buffer& vsharp, const u8* elem_ptr, u32& out_u32) noexcept {
    using DF = Gcn::DataFormat;
    const auto nclass = Gcn::GetNumberClass(vsharp.GetNumberFmt());
    if (nclass == Gcn::NumberClass::Float) {
        std::array<float, 4> f{};
        if (!DecodeAttrFloat4(vsharp, elem_ptr, f)) {
            return false;
        }
        out_u32 = std::bit_cast<u32>(f[0]);
        return true;
    }
    if (vsharp.GetNumberConversion() != Gcn::NumberConversion::None) {
        return false;
    }
    const DF dfmt = Gcn::DataFormat(vsharp.data_format);
    std::array<u32, 4> raw{0u, 0u, 0u, 1u};
    const bool is_signed = (nclass == Gcn::NumberClass::Sint);
    switch (dfmt) {
    case DF::Format8:
    case DF::Format8_8:
    case DF::Format8_8_8_8: {
        const u32 comps = (dfmt == DF::Format8) ? 1u : (dfmt == DF::Format8_8) ? 2u : 4u;
        for (u32 c = 0; c < comps; ++c) {
            const u8 b = elem_ptr[c];
            raw[c] = is_signed ? static_cast<u32>(static_cast<s32>(static_cast<s8>(b)))
                               : static_cast<u32>(b);
        }
        break;
    }
    case DF::Format16:
    case DF::Format16_16:
    case DF::Format16_16_16_16: {
        const u32 comps = (dfmt == DF::Format16) ? 1u : (dfmt == DF::Format16_16) ? 2u : 4u;
        for (u32 c = 0; c < comps; ++c) {
            u16 w = 0;
            std::memcpy(&w, elem_ptr + c * 2u, 2u);
            raw[c] = is_signed ? static_cast<u32>(static_cast<s32>(static_cast<s16>(w)))
                               : static_cast<u32>(w);
        }
        break;
    }
    case DF::Format32:
    case DF::Format32_32:
    case DF::Format32_32_32:
    case DF::Format32_32_32_32: {
        const u32 comps = (dfmt == DF::Format32)          ? 1u
                          : (dfmt == DF::Format32_32)     ? 2u
                          : (dfmt == DF::Format32_32_32)  ? 3u
                                                          : 4u;
        for (u32 c = 0; c < comps; ++c) {
            std::memcpy(&raw[c], elem_ptr + c * 4u, 4u);
        }
        break;
    }
    default:
        return false;
    }
    switch (Gcn::CompSwizzle(vsharp.dst_sel_x)) {
    case Gcn::CompSwizzle::Zero:
        out_u32 = 0u;
        return true;
    case Gcn::CompSwizzle::One:
        out_u32 = 1u;
        return true;
    case Gcn::CompSwizzle::Red:
        out_u32 = raw[0];
        return true;
    case Gcn::CompSwizzle::Green:
        out_u32 = raw[1];
        return true;
    case Gcn::CompSwizzle::Blue:
        out_u32 = raw[2];
        return true;
    case Gcn::CompSwizzle::Alpha:
        out_u32 = raw[3];
        return true;
    default:
        return false;
    }
}

Gcn::Buffer MakeVec4BufferDesc(u32 num_verts, Gcn::NumberFormat nfmt) noexcept {
    Gcn::Buffer buf{};
    buf.base_address = 0;
    buf.stride = 16u;
    buf.num_records = num_verts;
    buf.dst_sel_x = u32(Gcn::CompSwizzle::Red);
    buf.dst_sel_y = u32(Gcn::CompSwizzle::Green);
    buf.dst_sel_z = u32(Gcn::CompSwizzle::Blue);
    buf.dst_sel_w = u32(Gcn::CompSwizzle::Alpha);
    buf.num_format = u32(nfmt);
    buf.data_format = u32(Gcn::DataFormat::Format32_32_32_32);
    return buf;
}

bool DwordsEqualAt(const u8* a, size_t a_len, const u8* b, size_t b_len,
                   std::span<const u32> dword_indices) noexcept {
    for (const u32 idx : dword_indices) {
        const size_t byte_off = static_cast<size_t>(idx) * 4u;
        if (byte_off + 4u > a_len || byte_off + 4u > b_len) {
            return false;
        }
        if (std::memcmp(a + byte_off, b + byte_off, 4u) != 0) {
            return false;
        }
    }
    return true;
}

bool DwordRangeEqual(const u8* a, size_t a_len, const u8* b, size_t b_len, u32 first_dw,
                     u32 count_dw) noexcept {
    const size_t off = static_cast<size_t>(first_dw) * 4u;
    const size_t bytes = static_cast<size_t>(count_dw) * 4u;
    if (off + bytes > a_len || off + bytes > b_len) {
        return false;
    }
    return std::memcmp(a + off, b + off, bytes) == 0;
}

bool CompareFfxBufferBytes(u64 stage_hash, u32 buf_ord, const u8* a, size_t a_len, const u8* b,
                           size_t b_len) noexcept {
    if (IsFfxHsHash(stage_hash)) {
        return buf_ord == 0u && DwordRangeEqual(a, a_len, b, b_len, 0u, 4u);
    }
    if (IsFfxDsHash(stage_hash)) {
        if (buf_ord == 0u) {
            static constexpr u32 kDsTessDwords[]{1u, 2u, 3u, 4u, 6u};
            return DwordsEqualAt(a, a_len, b, b_len, kDsTessDwords);
        }
        if (buf_ord == 1u) {
            static constexpr u32 kDsCommonSparse[]{19u, 23u, 27u};
            return DwordRangeEqual(a, a_len, b, b_len, 0u, 16u) &&
                   DwordsEqualAt(a, a_len, b, b_len, kDsCommonSparse) &&
                   DwordRangeEqual(a, a_len, b, b_len, 64u, 32u);
        }
        return false;
    }
    if (stage_hash == kFfxQuadVsHash) {
        if (buf_ord != 0u) {
            return false;
        }
        static constexpr u32 kVsQuadSparse[]{19u, 23u, 27u, 31u, 72u, 73u};
        return DwordRangeEqual(a, a_len, b, b_len, 0u, 8u) &&
               DwordRangeEqual(a, a_len, b, b_len, 12u, 4u) &&
               DwordsEqualAt(a, a_len, b, b_len, kVsQuadSparse) &&
               DwordRangeEqual(a, a_len, b, b_len, 80u, 4u) &&
               DwordRangeEqual(a, a_len, b, b_len, 96u, 4u);
    }
    if (IsFfxSoftPsHash(stage_hash)) {
        if (buf_ord == 0u) {
            // Note: dwords[36..39] (tint) are already normalized to (1,1,1,1) in both buffers!
            static constexpr u32 kPsCommon1Mrt[]{16u, 17u, 18u, 43u, 47u, 51u, 95u};
            if (!DwordsEqualAt(a, a_len, b, b_len, kPsCommon1Mrt)) {
                return false;
            }
            if (IsFfxSoft2MrtPsHash(stage_hash) &&
                !DwordRangeEqual(a, a_len, b, b_len, 88u, 4u)) {
                return false;
            }
            return true;
        }
        if (buf_ord == 1u) {
            return DwordRangeEqual(a, a_len, b, b_len, 4u, 16u);
        }
        return false;
    }
    return a_len == b_len && (a_len == 0u || std::memcmp(a, b, a_len) == 0);
}

} // namespace

VfxUiBatcher::VfxUiBatcher()
    : small_staging_map(kCpuStagingSlots), coarse_epoch_256k(kCoarseBuckets, 0u) {
    open.sf2404_cb_dwords.reserve(4096);
    for (auto& a : open.attrs) {
        a.bytes.reserve(8192);
    }
    for (auto& st : open.stages) {
        st.user_data.reserve(16);
        st.flattened_ud_buf.reserve(64);
        st.images.reserve(8);
        st.samplers.reserve(4);
        for (auto& b : st.bufs) {
            b.bytes.reserve(512);
        }
    }
}

bool VfxUiBatcher::Enabled() noexcept {
    static const bool on = [] {
        const char* env = std::getenv("BB_VFX_UI_BATCH");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool VfxUiBatcher::IsBatchSafeTask(Rasterizer::OrderedTask task, const void* data,
                                   u32 size) noexcept {
    if (task == &BbCp::Tasks::DirectVkReleaseLabelsBatchTask ||
        task == &BbCp::Tasks::DirectVkReleaseU32LabelsBatchTask) {
        return data != nullptr && size >= sizeof(u32);
    }
    if (task == &Rasterizer::NoteCommandWriteTask || task == &BbCp::Tasks::WriteDataTask) {
        return data != nullptr && size >= sizeof(u64) * 2u;
    }
    if (task != &BbCp::Tasks::DirectVkCopyBatchTask || !data || size < sizeof(u32)) {
        return false;
    }
    u32 op_word = 0;
    std::memcpy(&op_word, data, sizeof(u32));
    const u32 count = op_word >> 16;
    if (count == 0u || count > 32u ||
        size < sizeof(u32) + count * sizeof(Rasterizer::DirectCopyRegion)) {
        return false;
    }
    const auto* raw = static_cast<const u8*>(data) + sizeof(u32);
    for (u32 i = 0; i < count; ++i) {
        Rasterizer::DirectCopyRegion reg{};
        std::memcpy(&reg, raw + i * sizeof(Rasterizer::DirectCopyRegion), sizeof(reg));
        if (reg.byte_size == 0u) {
            continue;
        }
        if (reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource) {
            return false;
        }
    }
    return true;
}

void VfxUiBatcher::RecomputeLargeStagingBounds() noexcept {
    VAddr min_v = ~VAddr{0};
    VAddr max_v = 0;
    u32 active = 0;
    for (const auto& s : large_staging) {
        if (s.byte_size == 0u) {
            continue;
        }
        min_v = std::min(min_v, s.dst_va);
        max_v = std::max(max_v, s.dst_va + s.byte_size);
        ++active;
    }
    large_min_va = min_v;
    large_max_va = max_v;
    large_active_count = active;
}

void VfxUiBatcher::WipeStagingShadow() noexcept {
    ++coarse_wipe_bias;
    if (large_active_count != 0u) {
        large_staging.fill(CpuStagingSlot{});
        large_min_va = ~VAddr{0};
        large_max_va = 0;
        large_active_count = 0;
    }
}

void VfxUiBatcher::WakeStagingShadow(u64 cur_frame) noexcept {
    if (!shadow_awake || cur_frame > last_shadow_active_frame + kShadowSleepFrames) {
        WipeStagingShadow();
        shadow_awake = true;
    }
    last_shadow_active_frame = cur_frame;
}

void VfxUiBatcher::NoteStageACpuCopyBatch(const u32* raw_regions, u32 count,
                                          u64 subm_seq) noexcept {
    if (!shadow_awake || !raw_regions || count == 0u || count > 32u || !Enabled()) [[likely]] {
        return;
    }
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    if (cur_frame > last_shadow_active_frame + kShadowSleepFrames) {
        shadow_awake = false;
        WipeStagingShadow();
        return;
    }
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);
    for (u32 i = 0; i < count; ++i) {
        Rasterizer::DirectCopyRegion reg{};
        std::memcpy(&reg, raw_regions + i * 6u, sizeof(reg));
        if (!reg.dst_va || reg.byte_size == 0u) {
            continue;
        }
        if (reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource || !reg.src_va ||
            !IsReadableCpuSourceRange(reg.src_va, reg.byte_size)) {
            InvalidateCpuShadow(reg.dst_va, reg.byte_size);
            continue;
        }
        const u64 src_cue_stamp = VideoCore::DirectBuffers::ComputeTransientCueStampFast(
            reg.src_va, reg.byte_size, cue_base, cue_end);
        const u32 stamp = ++staging_clock;
        if (reg.byte_size <= kSmallStagingMaxBytes) {
            const u32 ce0 = CoarseEpochAt(reg.dst_va);
            const u32 ce1 = CoarseEpochAt(reg.dst_va + reg.byte_size - 1u);
            const size_t set_base = SmallStagingSet(reg.dst_va >> 12) * kCpuStagingWays;
            bool updated_in_place = false;
            for (size_t w = 0; w < kCpuStagingWays; ++w) {
                auto& s = small_staging_map[set_base + w];
                if (s.byte_size == reg.byte_size && s.dst_va == reg.dst_va && s.coarse_e0 == ce0 &&
                    s.coarse_e1 == ce1) {
                    s.src_va = reg.src_va;
                    s.recorded_subm_seq = subm_seq;
                    s.src_cue_stamp = src_cue_stamp;
                    s.last_use = stamp;
                    updated_in_place = true;
                    break;
                }
            }
            if (updated_in_place) {
                continue;
            }
            InvalidateCpuShadow(reg.dst_va, reg.byte_size);
            size_t victim = set_base;
            for (size_t w = 0; w < kCpuStagingWays; ++w) {
                const auto& s = small_staging_map[set_base + w];
                if (s.byte_size == 0u || s.dst_va == reg.dst_va ||
                    s.recorded_subm_seq != subm_seq) {
                    victim = set_base + w;
                    break;
                }
                if (s.last_use < small_staging_map[victim].last_use) {
                    victim = set_base + w;
                }
            }
            auto& slot = small_staging_map[victim];
            slot.dst_va = reg.dst_va;
            slot.src_va = reg.src_va;
            slot.recorded_subm_seq = subm_seq;
            slot.src_cue_stamp = src_cue_stamp;
            slot.byte_size = reg.byte_size;
            slot.last_use = stamp;
            slot.coarse_e0 = ce0;
            slot.coarse_e1 = ce1;
        } else {
            bool updated_in_place = false;
            if (large_active_count != 0u && reg.dst_va >= large_min_va &&
                (reg.dst_va + reg.byte_size) <= large_max_va) {
                for (auto& s : large_staging) {
                    if (s.byte_size == reg.byte_size && s.dst_va == reg.dst_va) {
                        s.src_va = reg.src_va;
                        s.recorded_subm_seq = subm_seq;
                        s.src_cue_stamp = src_cue_stamp;
                        s.last_use = stamp;
                        updated_in_place = true;
                        break;
                    }
                }
            }
            if (updated_in_place) {
                continue;
            }
            InvalidateCpuShadow(reg.dst_va, reg.byte_size);
            size_t victim = 0u;
            for (size_t s = 0; s < large_staging.size(); ++s) {
                if (large_staging[s].byte_size == 0u || large_staging[s].dst_va == reg.dst_va ||
                    large_staging[s].recorded_subm_seq != subm_seq) {
                    victim = s;
                    break;
                }
                if (large_staging[s].last_use < large_staging[victim].last_use) {
                    victim = s;
                }
            }
            auto& slot = large_staging[victim];
            slot.dst_va = reg.dst_va;
            slot.src_va = reg.src_va;
            slot.recorded_subm_seq = subm_seq;
            slot.src_cue_stamp = src_cue_stamp;
            slot.byte_size = reg.byte_size;
            slot.last_use = stamp;
            RecomputeLargeStagingBounds();
        }
    }
}

void VfxUiBatcher::InvalidateCpuShadow(VAddr addr, u64 size) noexcept {
    if (!shadow_awake || !addr || size == 0u) [[likely]] {
        return;
    }
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    if (cur_frame > last_shadow_active_frame + kShadowSleepFrames) {
        shadow_awake = false;
        WipeStagingShadow();
        return;
    }
    const VAddr end = (size > (~0ULL - addr)) ? ~0ULL : (addr + size);
    const u64 span = end - addr;

    // 1. O(1) invalidation of `<= 4 KiB` staging hash table:
    if (span <= 32768u) {
        const VAddr p_lo =
            (addr >= kSmallStagingMaxBytes) ? ((addr - kSmallStagingMaxBytes) >> 12) : 0ULL;
        const VAddr p_hi = (end - 1u) >> 12;
        for (VAddr p = p_lo; p <= p_hi; ++p) {
            const size_t set_base = SmallStagingSet(p) * kCpuStagingWays;
            for (size_t w = 0; w < kCpuStagingWays; ++w) {
                auto& slot = small_staging_map[set_base + w];
                if (slot.byte_size != 0u && slot.dst_va < end &&
                    addr < (slot.dst_va + slot.byte_size)) {
                    slot.byte_size = 0u;
                }
            }
        }
    } else {
        const VAddr g_lo = addr >> kCoarseShift;
        const VAddr g_hi = (end - 1u) >> kCoarseShift;
        if ((g_hi - g_lo) < 512u) {
            u32 epoch = ++coarse_clock;
            if (epoch == 0u) [[unlikely]] {
                epoch = ++coarse_clock;
            }
            for (VAddr g = g_lo; g <= g_hi; ++g) {
                coarse_epoch_256k[static_cast<size_t>(g & (kCoarseBuckets - 1u))] = epoch;
            }
        } else {
            ++coarse_wipe_bias;
        }
    }

    // 2. Tight-bounded `32`-slot check for `> 4 KiB` dynamic VB/IB rings (shrinks bounds on clear):
    if (large_active_count != 0u) {
        bool cleared_any = false;
        const bool overlaps_dst_bounds = (addr < large_max_va && end > large_min_va);
        for (auto& slot : large_staging) {
            if (slot.byte_size == 0u) {
                continue;
            }
            const bool dst_hit =
                overlaps_dst_bounds && addr < (slot.dst_va + slot.byte_size) && slot.dst_va < end;
            const bool src_hit =
                slot.src_va != 0u && addr < (slot.src_va + slot.byte_size) && slot.src_va < end;
            if (dst_hit || src_hit) {
                slot = CpuStagingSlot{};
                cleared_any = true;
            }
        }
        if (cleared_any) {
            RecomputeLargeStagingBounds();
        }
    }
}

const u8* VfxUiBatcher::ResolveCpuReadableRange(Rasterizer& rasterizer, VAddr addr,
                                                u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return nullptr;
    }
    if (VideoCore::DirectBuffers::IsTransientCueHeap(addr, byte_size) ||
        VideoCore::DirectBuffers::IsTransientAuxCpuRing(addr, byte_size)) {
        return reinterpret_cast<const u8*>(addr);
    }
    if (byte_size <= LightTileBatcher::kMaxShadowBytes && rasterizer.light_tile_batcher) {
        if (const u8* sh =
                rasterizer.light_tile_batcher->LookupCpuShadow(addr, static_cast<u32>(byte_size))) {
            return sh;
        }
    }
    if (VideoCore::DirectBuffers::IsCpuReadableImmutableRange(addr, byte_size)) {
        return reinterpret_cast<const u8*>(addr);
    }
    if (!VideoCore::DirectBuffers::OverlapsNativeOwnedRange(addr, byte_size)) {
        if (!rasterizer.PendingWriteOverlaps(addr, byte_size) &&
            IsReadableCpuSourceRange(addr, byte_size)) {
            return reinterpret_cast<const u8*>(addr);
        }
        return nullptr;
    }

    // Dynamic native-owned `GXGnmBuffer`: consult Stage-A `CopyBufferBatch` staging shadow (or
    // wake the shadow cleanly if it was asleep so subsequent draws have fresh staging).
    // Transient `src_va` pointers (`cueHeap` / `auxCpuRing`) are strictly valid only within the
    // exact submission (`recorded_subm_seq == cur_subm_seq`) and while their `cueHeap` granule
    // stamp is unchanged; older persistent buffers cleanly fall back to `NativeStream` VRAM bind.
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    if (!shadow_awake || cur_frame > last_shadow_active_frame + kShadowSleepFrames) {
        WakeStagingShadow(cur_frame);
        return nullptr;
    }
    last_shadow_active_frame = cur_frame;

    const u64 cur_subm_seq = rasterizer.liverpool->graphics_subm_seq;
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);

    u32 best_use = 0u;
    const u8* best_ptr = nullptr;
    if (byte_size <= kSmallStagingMaxBytes) {
        const VAddr page = addr >> 12;
        for (u32 step = 0; step < 2u; ++step) {
            if (step == 1u && page == 0u) {
                break;
            }
            const size_t set_base = SmallStagingSet(page - step) * kCpuStagingWays;
            for (size_t w = 0; w < kCpuStagingWays; ++w) {
                auto& slot = small_staging_map[set_base + w];
                if (slot.byte_size == 0u) {
                    continue;
                }
                if (slot.recorded_subm_seq != cur_subm_seq) {
                    slot.byte_size = 0u;
                    continue;
                }
                if (addr < slot.dst_va) {
                    continue;
                }
                const u64 sub_off = addr - slot.dst_va;
                if (sub_off >= slot.byte_size || byte_size > (slot.byte_size - sub_off)) {
                    continue;
                }
                if (slot.coarse_e0 != CoarseEpochAt(slot.dst_va) ||
                    slot.coarse_e1 != CoarseEpochAt(slot.dst_va + slot.byte_size - 1u))
                    [[unlikely]] {
                    slot.byte_size = 0u;
                    continue;
                }
                if (slot.src_cue_stamp != 0u &&
                    VideoCore::DirectBuffers::ComputeTransientCueStampFast(
                        slot.src_va, slot.byte_size, cue_base, cue_end) != slot.src_cue_stamp)
                    [[unlikely]] {
                    slot.byte_size = 0u;
                    continue;
                }
                if (slot.last_use >= best_use) {
                    const VAddr src = slot.src_va + sub_off;
                    if (IsReadableCpuSourceRange(src, byte_size)) {
                        best_use = slot.last_use;
                        best_ptr = reinterpret_cast<const u8*>(src);
                    }
                }
            }
        }
    }
    if (large_active_count != 0u && addr >= large_min_va && addr < large_max_va &&
        byte_size <= (large_max_va - addr)) {
        bool expired_large = false;
        for (auto& slot : large_staging) {
            if (slot.byte_size == 0u) {
                continue;
            }
            if (slot.recorded_subm_seq != cur_subm_seq) {
                slot = CpuStagingSlot{};
                expired_large = true;
                continue;
            }
            if (addr < slot.dst_va) {
                continue;
            }
            const u64 sub_off = addr - slot.dst_va;
            if (sub_off >= slot.byte_size || byte_size > (slot.byte_size - sub_off)) {
                continue;
            }
            if (slot.src_cue_stamp != 0u &&
                VideoCore::DirectBuffers::ComputeTransientCueStampFast(
                    slot.src_va, slot.byte_size, cue_base, cue_end) != slot.src_cue_stamp)
                [[unlikely]] {
                slot = CpuStagingSlot{};
                expired_large = true;
                continue;
            }
            if (slot.last_use >= best_use) {
                const VAddr src = slot.src_va + sub_off;
                if (IsReadableCpuSourceRange(src, byte_size)) {
                    best_use = slot.last_use;
                    best_ptr = reinterpret_cast<const u8*>(src);
                }
            }
        }
        if (expired_large) {
            RecomputeLargeStagingBounds();
        }
    }
    return best_ptr;
}

bool VfxUiBatcher::TryBatchDraw(Rasterizer& rasterizer, const GraphicsPipeline* pipeline,
                                const PreparedDraw* /*used_prepared*/, bool is_indexed,
                                u32 index_offset) {
    auto& lp = *rasterizer.liverpool;
    const auto& regs = lp.regs;
    const u32 num_indices = regs.num_indices;
    if (!HasPendingDraws() && (num_indices == 0u || num_indices > kMaxSmallDrawIndices)) [[likely]] {
        return false;
    }
    if (!Enabled() || flushing || !pipeline || pipeline->IsCompute() ||
        !rasterizer.constant_ring || BbToggle::Disabled(BbToggle::ConstantRing) ||
        !rasterizer.instance.IsVertexInputDynamicState()) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    if (num_indices == 0u || num_indices > kMaxSmallDrawIndices ||
        regs.num_instances.NumInstances() != 1u || regs.depth_render_control.depth_clear_enable ||
        regs.depth_render_control.stencil_clear_enable ||
        (rasterizer.occlusion && rasterizer.occlusion->Events() != 0)) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    const auto stages_span = pipeline->GetStages();
    const Shader::Info* vs_stage = stages_span[u32(Shader::SwStage::Vertex)];
    const Shader::Info* gs_stage = stages_span[u32(Shader::SwStage::Geometry)];
    const Shader::Info* hs_stage = stages_span[u32(Shader::SwStage::TessellationControl)];
    const Shader::Info* ds_stage = stages_span[u32(Shader::SwStage::TessellationEval)];
    const Shader::Info* ps_stage = stages_span[u32(Shader::SwStage::Fragment)];
    if (!vs_stage || gs_stage) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    const u64 vs_hash = vs_stage->pgm_hash;
    // Instant ~2 ns reject for all non-VFX / non-Scaleform draws (95%+ of engine draws):
    if (!IsTargetVsOrLsHash(vs_hash)) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    const auto& fetch = pipeline->GetFetchShader();
    if (!fetch || fetch->attributes.empty() || fetch->attributes.size() > kMaxAttrs) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }
    if (fetch->instance_offset_sgpr != -1 &&
        static_cast<size_t>(fetch->instance_offset_sgpr) < vs_stage->UserData().size() &&
        vs_stage->UserData()[fetch->instance_offset_sgpr] != 0u) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    const Gcn::PrimitiveType prim = regs.primitive_type;
    // Require the actual compiled VS permutation to be native-replaced (`vs_24042a9b.vert`);
    // packing `-float(quad_idx + 1)` into `vs_in_attr1.w` for a raw GCN VS causes every batched
    // quad to sample Quad 0's transform/UV matrix (e.g. unmasked HUD icon sheet on AMD).
    const bool native_sf2404 = pipeline->IsVsNativeReplaced();
    const u64 ps_hash = ps_stage ? ps_stage->pgm_hash : 0ULL;

    Mode cand_mode = Mode::None;
    u32 patch_cp = 1u;
    bool pipe_cached = false;
    {
        const auto& mru_pm = pipe_meta_cache[pipe_meta_mru];
        if (mru_pm.pipeline == pipeline && mru_pm.prim == prim &&
            mru_pm.native_sf2404 == native_sf2404) [[likely]] {
            if (!mru_pm.valid) {
                if (HasPendingDraws()) {
                    Flush(rasterizer);
                }
                return false;
            }
            cand_mode = mru_pm.mode;
            patch_cp = mru_pm.patch_cp;
            pipe_cached = true;
        } else {
            for (u32 pi = 0; pi < kPipeMetaCacheSize; ++pi) {
                const auto& pm = pipe_meta_cache[pi];
                if (pm.pipeline == pipeline && pm.prim == prim &&
                    pm.native_sf2404 == native_sf2404) {
                    pipe_meta_mru = pi;
                    if (!pm.valid) {
                        if (HasPendingDraws()) {
                            Flush(rasterizer);
                        }
                        return false;
                    }
                    cand_mode = pm.mode;
                    patch_cp = pm.patch_cp;
                    pipe_cached = true;
                    break;
                }
            }
        }
    }

    if (!pipe_cached) [[unlikely]] {
        bool ok = true;
        for (const auto& attr : fetch->attributes) {
            if (attr.GetStepRate() != Shader::Gcn::VertexAttribute::InstanceIdType::None) {
                ok = false;
                break;
            }
        }
        for (const auto* st : stages_span) {
            if (!ok || !st) {
                continue;
            }
            if (st->uses_dma || st->has_storage_images) {
                ok = false;
                break;
            }
            u32 ns_count = 0u;
            for (const auto& desc : st->buffers) {
                if (desc.IsSpecial()) {
                    continue;
                }
                if (desc.is_written || desc.is_formatted || ++ns_count > kMaxNonSpecialBufs) {
                    ok = false;
                    break;
                }
            }
        }
        const auto& key = pipeline->GetGraphicsKey();
        if (ok && prim != key.prim_type) {
            ok = false;
        }
        if (ok) {
            switch (prim) {
            case Gcn::PrimitiveType::TriangleList:
            case Gcn::PrimitiveType::RectList:
            case Gcn::PrimitiveType::QuadList:
            case Gcn::PrimitiveType::TriangleStrip:
                break;
            case Gcn::PrimitiveType::PatchPrimitive:
                patch_cp = std::max<u32>(key.patch_control_points, 1u);
                if (!hs_stage || !ds_stage) {
                    ok = false;
                }
                break;
            default:
                ok = false;
                break;
            }
        }
        if (ok) {
            if (!hs_stage && !ds_stage && vs_hash == kScaleform2404VsHash &&
                fetch->attributes.size() == 2u && fetch->attributes[0].semantic == 0u &&
                fetch->attributes[1].semantic == 1u && native_sf2404) {
                cand_mode = Mode::Scaleform2404;
            } else if (!hs_stage && !ds_stage && vs_hash == kScaleformE94BVsHash &&
                       fetch->attributes.size() == 3u && fetch->attributes[0].semantic == 0u &&
                       fetch->attributes[1].semantic == 1u && fetch->attributes[2].semantic == 2u) {
                cand_mode = Mode::ScaleformE94B;
            } else if (!hs_stage && !ds_stage && vs_hash == kScaleformA400VsHash &&
                       fetch->attributes.size() == 2u && fetch->attributes[0].semantic == 0u &&
                       fetch->attributes[1].semantic == 1u) {
                cand_mode = Mode::ScaleformA400;
            } else if (ps_stage && IsFfxSoftPsHash(ps_hash) &&
                       ((vs_hash == kFfxTessLsHash && hs_stage && ds_stage &&
                         IsFfxHsHash(hs_stage->pgm_hash) && IsFfxDsHash(ds_stage->pgm_hash)) ||
                        (vs_hash == kFfxQuadVsHash && !hs_stage && !ds_stage)) &&
                       fetch->attributes.size() >= 2u && fetch->attributes[1].semantic == 1u) {
                cand_mode = Mode::FfxTintBaked;
            } else {
                ok = false;
            }
        }
        const u32 ins_idx = pipe_meta_next++ & (kPipeMetaCacheSize - 1u);
        pipe_meta_mru = ins_idx;
        auto& slot = pipe_meta_cache[ins_idx];
        slot = PipeMetaEntry{
            .pipeline = pipeline,
            .prim = prim,
            .valid = ok,
            .native_sf2404 = native_sf2404,
            .mode = cand_mode,
            .patch_cp = patch_cp,
        };
        if (!ok) {
            if (cand_mode == Mode::None) {
                ++fb_layout;
            }
            if (HasPendingDraws()) {
                Flush(rasterizer);
            }
            return false;
        }
    }

    // Per-draw vertex count divisibility check:
    bool count_ok = true;
    switch (prim) {
    case Gcn::PrimitiveType::TriangleList:
    case Gcn::PrimitiveType::RectList:
        count_ok = (num_indices % 3u) == 0u;
        break;
    case Gcn::PrimitiveType::QuadList:
        count_ok = (num_indices % 4u) == 0u;
        break;
    case Gcn::PrimitiveType::TriangleStrip:
        count_ok = num_indices >= 3u;
        break;
    case Gcn::PrimitiveType::PatchPrimitive:
        count_ok = (num_indices % patch_cp) == 0u;
        break;
    default:
        count_ok = false;
        break;
    }
    if (!count_ok) {
        if (HasPendingDraws()) {
            Flush(rasterizer);
        }
        return false;
    }

    ++stat_candidates_seen;
    if (cand_mode == Mode::FfxTintBaked) {
        WakeStagingShadow(BbStats::frame_number.load(std::memory_order_relaxed));
    }

    // Check if an open batch must flush before inspecting CBs/VBs due to pipeline / state change:
    if (open.active) {
        const bool same_pipe_state =
            open.pipeline == pipeline && open.mode == cand_mode && open.prim_type == prim &&
            std::memcmp(&open.cb_extent, &lp.last_cb_extent, sizeof(open.cb_extent)) == 0 &&
            open.db_extent.raw == lp.last_db_extent.raw &&
            open.cb_uid == lp.last_cb_uid && open.db_uid == lp.last_db_uid &&
            StageBMatchesRun(regs, lp.pipe_dirty, open.norm_chunks);
        if (!same_pipe_state) {
            ++fb_regs;
            Flush(rasterizer);
        } else if (open.num_verts + num_indices + 4u > kMaxMergedVertices ||
                   (cand_mode == Mode::Scaleform2404 &&
                    open.sf2404_quads >= kMaxScaleform2404Quads)) {
            Flush(rasterizer);
        }
    }

    // Read stage descriptors & constant buffers on Stage A (zero locks, zero 9 KiB stack zeroing!):
    struct LocalBuf {
        u32 sharp_idx;
        const u8* ptr;
        u32 size;
    };
    struct LocalStage {
        const Shader::Info* info;
        u32 num_bufs;
        u32 num_images;
        u32 num_samplers;
        bool t_s_from_open;
        std::array<LocalBuf, kMaxNonSpecialBufs> bufs;
        std::array<Gcn::Image, 24> images;
        std::array<Gcn::Sampler, 16> samplers;
    };
    std::array<LocalStage, Shader::MaxStageTypes> local_stages;
    u32 num_active_stages = 0u;
    // Note: `Pipeline::GetStages()` is ordered `[Fragment(0), TessControl(1), TessEval(2),
    // Vertex(3), Geometry(4)]`, so `VS/LS` is NOT `slot 0` whenever `PS` is active!
    u32 vs_slot = ~0u;
    u32 hs_slot = ~0u;
    u32 ds_slot = ~0u;
    u32 ps_slot = ~0u;

    for (const auto* st : stages_span) {
        if (!st) {
            continue;
        }
        if (st->images.size() > 24u || st->samplers.size() > 16u) {
            ++fb_layout;
            if (open.active) {
                Flush(rasterizer);
            }
            return false;
        }
        const u32 slot = num_active_stages++;
        if (st == vs_stage) {
            vs_slot = slot;
        }
        if (st == hs_stage) {
            hs_slot = slot;
        }
        if (st == ds_stage) {
            ds_slot = slot;
        }
        if (st == ps_stage) {
            ps_slot = slot;
        }
        auto& ls = local_stages[slot];
        ls.info = st;
        ls.num_bufs = 0u;
        ls.num_images = 0u;
        ls.num_samplers = 0u;
        for (u32 idx = 0; idx < st->buffers.size(); ++idx) {
            const auto& desc = st->buffers[idx];
            if (desc.IsSpecial()) {
                continue;
            }
            const Gcn::Buffer sharp = desc.GetSharp(*st);
            if (!sharp.base_address || sharp.GetSize() == 0u || sharp.swizzle_enable ||
                sharp.add_tid_enable) {
                ++fb_cb;
                if (open.active) {
                    Flush(rasterizer);
                }
                return false;
            }
            const VAddr b_addr = sharp.base_address;
            u64 clamped_sz = sharp.GetSize();
            const u8* ptr = nullptr;
            // Fast-path 1: Transient CUE heap / Aux CPU ring (zero 4 MiB ExactBufferTable probe).
            if (VideoCore::DirectBuffers::IsTransientCueHeap(b_addr, 16u)) {
                clamped_sz = VideoCore::DirectBuffers::ClampTransientCueReadSize(b_addr, clamped_sz);
                if (clamped_sz > 0u && clamped_sz <= 16384u &&
                    VideoCore::DirectBuffers::IsTransientCueHeap(b_addr, clamped_sz)) {
                    ptr = reinterpret_cast<const u8*>(b_addr);
                }
            } else if (clamped_sz > 0u && clamped_sz <= 16384u &&
                       VideoCore::DirectBuffers::IsTransientAuxCpuRing(b_addr, clamped_sz)) {
                ptr = reinterpret_cast<const u8*>(b_addr);
            } else {
                // Fast-path 2: Stage-A CPU shadow (skips 4 MiB ExactBufferTable when covered).
                u32 shadow_rem = 0u;
                if (clamped_sz > 0u && clamped_sz <= LightTileBatcher::kMaxShadowBytes &&
                    rasterizer.light_tile_batcher) {
                    if (const u8* sh = rasterizer.light_tile_batcher->LookupCpuShadow(
                            b_addr, 1u, &shadow_rem)) {
                        if (clamped_sz <= shadow_rem && clamped_sz <= 16384u) [[likely]] {
                            ptr = sh;
                        }
                    }
                }
                if (!ptr) {
                    clamped_sz = VideoCore::DirectBuffers::ClampNativeGpuReadSize(b_addr, clamped_sz);
                    if (clamped_sz > 0u && clamped_sz <= 16384u) {
                        ptr = ResolveCpuReadableRange(rasterizer, b_addr, clamped_sz);
                    }
                }
            }
            if (!ptr || clamped_sz == 0u || clamped_sz > 16384u) {
                ++fb_cb;
                if (open.active) {
                    Flush(rasterizer);
                }
                return false;
            }
            ls.bufs[ls.num_bufs++] = LocalBuf{
                .sharp_idx = idx,
                .ptr = ptr,
                .size = static_cast<u32>(clamped_sz),
            };
        }
        const bool ud_unchanged =
            open.active && slot < open.num_stages && open.stages[slot].info == st &&
            st->last_flat_inv_epoch != 0u && st->last_flat_ud_epoch != 0u &&
            st->last_flat_inv_epoch == lp.flat_invalidation_epoch &&
            st->last_flat_inv_epoch == open.stages[slot].last_inv_epoch &&
            st->last_flat_ud_epoch == open.stages[slot].last_ud_epoch;
        if (ud_unchanged) {
            ls.num_images = static_cast<u32>(st->images.size());
            ls.num_samplers = static_cast<u32>(st->samplers.size());
            ls.t_s_from_open = true;
        } else {
            ls.t_s_from_open = false;
            for (const auto& img_desc : st->images) {
                ls.images[ls.num_images++] = img_desc.GetSharp(*st);
            }
            for (const auto& samp_desc : st->samplers) {
                ls.samplers[ls.num_samplers++] = samp_desc.GetSharp(*st);
            }
        }
    }

    // Validate mode-specific buffer counts & sizes using exact `SwStage` slots:
    std::array<float, 4> ffx_tint{1.0f, 1.0f, 1.0f, 1.0f};
    bool mode_bufs_ok = (vs_slot != ~0u);
    if (mode_bufs_ok && cand_mode == Mode::Scaleform2404) {
        mode_bufs_ok = local_stages[vs_slot].num_bufs == 1u &&
                       local_stages[vs_slot].bufs[0].size >= 96u;
    } else if (mode_bufs_ok && cand_mode == Mode::ScaleformE94B) {
        mode_bufs_ok = local_stages[vs_slot].num_bufs == 1u &&
                       local_stages[vs_slot].bufs[0].size >= 64u;
    } else if (mode_bufs_ok && cand_mode == Mode::ScaleformA400) {
        mode_bufs_ok = local_stages[vs_slot].num_bufs == 1u &&
                       local_stages[vs_slot].bufs[0].size >= 32u;
    } else if (mode_bufs_ok && cand_mode == Mode::FfxTintBaked) {
        if (ps_slot == ~0u) {
            mode_bufs_ok = false;
        } else {
            const auto& ps_ls = local_stages[ps_slot];
            bool ok = ps_ls.num_bufs == 2u && ps_ls.bufs[0].size >= 384u &&
                      ps_ls.bufs[1].size >= 80u;
            if (ok && vs_hash == kFfxTessLsHash) {
                ok = num_active_stages == 4u && hs_slot != ~0u && ds_slot != ~0u &&
                     local_stages[vs_slot].num_bufs == 0u &&
                     (local_stages[hs_slot].num_bufs == 0u ||
                      (local_stages[hs_slot].num_bufs == 1u &&
                       local_stages[hs_slot].bufs[0].size >= 16u)) &&
                     local_stages[ds_slot].num_bufs == 2u &&
                     local_stages[ds_slot].bufs[0].size >= 28u &&
                     local_stages[ds_slot].bufs[1].size >= 384u;
            } else if (ok && vs_hash == kFfxQuadVsHash) {
                ok = num_active_stages == 2u && local_stages[vs_slot].num_bufs == 1u &&
                     local_stages[vs_slot].bufs[0].size >= 400u;
            } else {
                ok = false;
            }
            if (ok) {
                std::memcpy(ffx_tint.data(), ps_ls.bufs[0].ptr + 36u * 4u, 16u);
            }
            mode_bufs_ok = ok;
        }
    }
    if (!mode_bufs_ok) {
        ++fb_cb;
        if (open.active) {
            Flush(rasterizer);
        }
        return false;
    }

    // Check T#/S# & CB compatibility with open batch (if active):
    if (open.active) {
        bool compat = (open.num_stages == num_active_stages && open.vs_slot == vs_slot &&
                       open.ffx_ps_slot == ps_slot);
        for (u32 s = 0; compat && s < num_active_stages; ++s) {
            const auto& ost = open.stages[s];
            const auto& lst = local_stages[s];
            if (ost.info != lst.info || ost.pgm_base != lst.info->ProgramBase() ||
                ost.images.size() != lst.num_images || ost.samplers.size() != lst.num_samplers ||
                ost.num_bufs != lst.num_bufs) {
                compat = false;
                break;
            }
            if (!lst.t_s_from_open) {
                if (lst.num_images > 0u &&
                    std::memcmp(ost.images.data(), lst.images.data(),
                                lst.num_images * sizeof(Gcn::Image)) != 0) {
                    compat = false;
                    break;
                }
                if (lst.num_samplers > 0u &&
                    std::memcmp(ost.samplers.data(), lst.samplers.data(),
                                lst.num_samplers * sizeof(Gcn::Sampler)) != 0) {
                    compat = false;
                    break;
                }
            }
            for (u32 b = 0; b < lst.num_bufs; ++b) {
                if (ost.bufs[b].sharp_idx != lst.bufs[b].sharp_idx) {
                    compat = false;
                    break;
                }
                // VS CB0 in Scaleform modes is packed/pre-transformed per draw!
                if (s == vs_slot && b == 0u &&
                    (cand_mode == Mode::Scaleform2404 || cand_mode == Mode::ScaleformE94B ||
                     cand_mode == Mode::ScaleformA400)) {
                    continue;
                }
                if (cand_mode == Mode::FfxTintBaked) {
                    if (s == ps_slot && b == 0u) {
                        static constexpr u32 kPsCommon1Mrt[]{16u, 17u, 18u, 43u, 47u, 51u, 95u};
                        if (!DwordsEqualAt(ost.bufs[b].bytes.data(), ost.bufs[b].bytes.size(),
                                           lst.bufs[b].ptr, lst.bufs[b].size, kPsCommon1Mrt)) {
                            compat = false;
                            break;
                        }
                        if (IsFfxSoft2MrtPsHash(ps_hash) &&
                            !DwordRangeEqual(ost.bufs[b].bytes.data(), ost.bufs[b].bytes.size(),
                                             lst.bufs[b].ptr, lst.bufs[b].size, 88u, 4u)) {
                            compat = false;
                            break;
                        }
                        continue;
                    }
                    if (!CompareFfxBufferBytes(lst.info->pgm_hash, b, ost.bufs[b].bytes.data(),
                                               ost.bufs[b].bytes.size(), lst.bufs[b].ptr,
                                               lst.bufs[b].size)) {
                        compat = false;
                        break;
                    }
                    continue;
                }
                if (ost.bufs[b].bytes.size() != lst.bufs[b].size ||
                    std::memcmp(ost.bufs[b].bytes.data(), lst.bufs[b].ptr, lst.bufs[b].size) != 0) {
                    compat = false;
                    break;
                }
            }
        }
        if (!compat) {
            ++fb_cb;
            Flush(rasterizer);
        }
    }

    // Resolve index stream into expanded vertex indices:
    u32 vertex_offset = regs.index_offset;
    if (vertex_offset == 0u && fetch->vertex_offset_sgpr != -1 &&
        static_cast<size_t>(fetch->vertex_offset_sgpr) < vs_stage->UserData().size()) {
        vertex_offset = vs_stage->UserData()[fetch->vertex_offset_sgpr];
    }

    u32 exp_indices[kMaxSmallDrawIndices];
    u8 exp_restart[kMaxSmallDrawIndices];
    u32 max_vtx_idx = 0u;
    bool any_valid_idx = false;
    bool any_restart = false;
    const bool prim_restart_en = is_indexed && regs.enable_primitive_restart != 0u;
    const u32 restart_val = regs.primitive_restart_index;

    if (is_indexed) {
        const bool is_u16 = (regs.index_buffer_type.index_type == Gcn::IndexType::Index16);
        const u32 idx_sz = is_u16 ? 2u : 4u;
        const VAddr ib_addr =
            regs.index_base_address.Address<VAddr>() + static_cast<u64>(index_offset) * idx_sz;
        const u64 ib_bytes = static_cast<u64>(num_indices) * idx_sz;
        const u8* ib_ptr = ResolveCpuReadableRange(rasterizer, ib_addr, ib_bytes);
        if (!ib_ptr) {
            ++fb_ib;
            if (open.active) {
                Flush(rasterizer);
            }
            return false;
        }
        if (!prim_restart_en) [[likely]] {
            any_valid_idx = true;
            if (is_u16) {
                for (u32 i = 0; i < num_indices; ++i) {
                    u16 v16 = 0;
                    std::memcpy(&v16, ib_ptr + i * 2u, 2u);
                    const u32 vtx = static_cast<u32>(v16) + vertex_offset;
                    exp_indices[i] = vtx;
                    if (vtx > max_vtx_idx) {
                        max_vtx_idx = vtx;
                    }
                }
            } else {
                for (u32 i = 0; i < num_indices; ++i) {
                    u32 raw_idx = 0;
                    std::memcpy(&raw_idx, ib_ptr + i * 4u, 4u);
                    const u32 vtx = raw_idx + vertex_offset;
                    exp_indices[i] = vtx;
                    if (vtx > max_vtx_idx) {
                        max_vtx_idx = vtx;
                    }
                }
            }
        } else {
            const u32 restart_cmp = is_u16 ? (restart_val & 0xFFFFu) : restart_val;
            for (u32 i = 0; i < num_indices; ++i) {
                u32 raw_idx = 0u;
                if (is_u16) {
                    u16 v16 = 0;
                    std::memcpy(&v16, ib_ptr + i * 2u, 2u);
                    raw_idx = v16;
                } else {
                    std::memcpy(&raw_idx, ib_ptr + i * 4u, 4u);
                }
                if (raw_idx == restart_cmp) {
                    exp_restart[i] = 1u;
                    any_restart = true;
                    continue;
                }
                exp_restart[i] = 0u;
                const u32 vtx = raw_idx + vertex_offset;
                exp_indices[i] = vtx;
                max_vtx_idx = any_valid_idx ? std::max(max_vtx_idx, vtx) : vtx;
                any_valid_idx = true;
            }
        }
    } else {
        for (u32 i = 0; i < num_indices; ++i) {
            exp_indices[i] = vertex_offset + i;
        }
        max_vtx_idx = vertex_offset + num_indices - 1u;
        any_valid_idx = true;
    }

    if (!any_valid_idx) {
        if (open.active) {
            Flush(rasterizer);
        }
        return false;
    }

    // Resolve all vertex attribute V# streams on Stage A:
    const u32 num_attrs = static_cast<u32>(fetch->attributes.size());
    std::array<Gcn::Buffer, kMaxAttrs> attr_sharps{};
    std::array<const u8*, kMaxAttrs> attr_ptrs{};
    std::array<u32, kMaxAttrs> attr_elem_bytes{};
    std::array<u32, kMaxAttrs> attr_src_strides{};

    for (u32 a = 0; a < num_attrs; ++a) {
        const Gcn::Buffer vsharp = fetch->attributes[a].GetSharp(*vs_stage);
        const u32 fmt_bytes = DataFormatByteSize(Gcn::DataFormat(vsharp.data_format));
        const u32 src_stride = vsharp.GetStride();
        if (!vsharp.base_address || fmt_bytes == 0u || fmt_bytes > 16u || vsharp.swizzle_enable ||
            vsharp.add_tid_enable || (src_stride == 0u && max_vtx_idx > 0u) || src_stride > 256u) {
            ++fb_vb;
            if (open.active) {
                Flush(rasterizer);
            }
            return false;
        }
        if (vsharp.num_records != 0u && src_stride != 0u && max_vtx_idx >= vsharp.num_records) {
            ++fb_vb;
            if (open.active) {
                Flush(rasterizer);
            }
            return false;
        }
        const u64 needed_bytes = static_cast<u64>(max_vtx_idx) * src_stride + fmt_bytes;
        const u8* vb_ptr = ResolveCpuReadableRange(rasterizer, vsharp.base_address, needed_bytes);
        if (!vb_ptr) {
            ++fb_vb;
            if (open.active) {
                Flush(rasterizer);
            }
            return false;
        }
        attr_sharps[a] = vsharp;
        attr_ptrs[a] = vb_ptr;
        attr_elem_bytes[a] = fmt_bytes;
        attr_src_strides[a] = src_stride != 0u ? src_stride : fmt_bytes;
    }

    // De-interleave each attribute into a compact 4-byte-aligned `<= 16 B` stream in ConstantRing:
    std::array<Gcn::Buffer, kMaxAttrs> out_sharps = attr_sharps;
    std::array<u32, kMaxAttrs> out_strides{};
    for (u32 a = 0; a < num_attrs; ++a) {
        out_strides[a] = Common::AlignUp(attr_elem_bytes[a], 4u);
        out_sharps[a].stride = out_strides[a];
    }

    bool mode_attrs_ok = true;
    if (cand_mode == Mode::Scaleform2404) {
        if (Gcn::GetNumberClass(attr_sharps[1].GetNumberFmt()) != Gcn::NumberClass::Float ||
            attr_sharps[1].GetNumberConversion() != Gcn::NumberConversion::None) {
            mode_attrs_ok = false;
        } else {
            out_sharps[1] = MakeVec4BufferDesc(0u, Gcn::NumberFormat::Float);
            out_strides[1] = 16u;
        }
    } else if (cand_mode == Mode::ScaleformE94B) {
        if (Gcn::GetNumberClass(attr_sharps[0].GetNumberFmt()) != Gcn::NumberClass::Float ||
            Gcn::GetNumberClass(attr_sharps[1].GetNumberFmt()) != Gcn::NumberClass::Float ||
            Gcn::GetNumberClass(attr_sharps[2].GetNumberFmt()) != Gcn::NumberClass::Float ||
            attr_sharps[0].GetNumberConversion() != Gcn::NumberConversion::None ||
            attr_sharps[1].GetNumberConversion() != Gcn::NumberConversion::None ||
            attr_sharps[2].GetNumberConversion() != Gcn::NumberConversion::None) {
            mode_attrs_ok = false;
        } else {
            for (u32 a = 0; a < 3u; ++a) {
                out_sharps[a] = MakeVec4BufferDesc(0u, Gcn::NumberFormat::Float);
                out_strides[a] = 16u;
            }
        }
    } else if (cand_mode == Mode::ScaleformA400) {
        const auto nc1 = Gcn::GetNumberClass(attr_sharps[1].GetNumberFmt());
        if (Gcn::GetNumberClass(attr_sharps[0].GetNumberFmt()) != Gcn::NumberClass::Float ||
            attr_sharps[0].GetNumberConversion() != Gcn::NumberConversion::None ||
            attr_sharps[1].GetNumberConversion() != Gcn::NumberConversion::None) {
            mode_attrs_ok = false;
        } else {
            const Gcn::NumberFormat out_nf1 =
                (nc1 == Gcn::NumberClass::Sint)   ? Gcn::NumberFormat::Sint
                : (nc1 == Gcn::NumberClass::Uint) ? Gcn::NumberFormat::Uint
                                                  : Gcn::NumberFormat::Float;
            out_sharps[0] = MakeVec4BufferDesc(0u, Gcn::NumberFormat::Float);
            out_strides[0] = 16u;
            out_sharps[1] = MakeVec4BufferDesc(0u, out_nf1);
            out_strides[1] = 16u;
        }
    } else if (cand_mode == Mode::FfxTintBaked) {
        const auto ds1 = attr_sharps[1].DstSelect();
        if (Gcn::GetNumberClass(attr_sharps[1].GetNumberFmt()) != Gcn::NumberClass::Float ||
            attr_sharps[1].GetNumberConversion() != Gcn::NumberConversion::None ||
            ds1.r != Gcn::CompSwizzle::Red || ds1.g != Gcn::CompSwizzle::Green ||
            ds1.b != Gcn::CompSwizzle::Blue || ds1.a != Gcn::CompSwizzle::Alpha) {
            mode_attrs_ok = false;
        } else {
            out_sharps[1] = MakeVec4BufferDesc(0u, Gcn::NumberFormat::Float);
            out_strides[1] = 16u;
        }
    }
    if (!mode_attrs_ok) {
        ++fb_vb;
        if (open.active) {
            Flush(rasterizer);
        }
        return false;
    }

    if (open.active) {
        bool vsharp_compat = (open.mode == cand_mode && open.num_attrs == num_attrs);
        for (u32 a = 0; vsharp_compat && a < num_attrs; ++a) {
            const auto& oa = open.attrs[a].out_vsharp;
            const auto& ca = out_sharps[a];
            if (oa.stride != ca.stride || oa.data_format != ca.data_format ||
                oa.num_format != ca.num_format || oa.dst_sel_x != ca.dst_sel_x ||
                oa.dst_sel_y != ca.dst_sel_y || oa.dst_sel_z != ca.dst_sel_z ||
                oa.dst_sel_w != ca.dst_sel_w) {
                vsharp_compat = false;
            }
        }
        if (!vsharp_compat) {
            ++fb_vb;
            Flush(rasterizer);
        }
    }

    const u32 cur_sf2404_quad_idx = open.active ? open.sf2404_quads : 0u;
    const float* sf_cb_f32 =
        (vs_slot != ~0u && local_stages[vs_slot].num_bufs >= 1u)
            ? reinterpret_cast<const float*>(local_stages[vs_slot].bufs[0].ptr)
            : nullptr;
    const u32 sf_cb_dwords =
        (vs_slot != ~0u && local_stages[vs_slot].num_bufs >= 1u)
            ? (local_stages[vs_slot].bufs[0].size >> 2u)
            : 0u;

    // Step B1: Prepare hoisted per-attribute decoders ONCE per draw (eliminates the old double
    // vertex decode pass and per-vertex DecodeAttrFloat4 format/swizzle dispatch).
    FastFloat4Decoder dec0{};
    FastFloat4Decoder dec1{};
    FastFloat4Decoder dec2{};
    u16 a400_r0[kMaxSmallDrawIndices];
    u16 a400_r1[kMaxSmallDrawIndices];
    bool decoders_ok = true;
    if (cand_mode == Mode::Scaleform2404) {
        dec1 = FastFloat4Decoder::Prepare(attr_sharps[1]);
        decoders_ok = dec1.IsValid();
    } else if (cand_mode == Mode::ScaleformE94B) {
        dec0 = FastFloat4Decoder::Prepare(attr_sharps[0]);
        dec1 = FastFloat4Decoder::Prepare(attr_sharps[1]);
        dec2 = FastFloat4Decoder::Prepare(attr_sharps[2]);
        decoders_ok = dec0.IsValid() && dec1.IsValid() && dec2.IsValid();
    } else if (cand_mode == Mode::ScaleformA400) {
        dec0 = FastFloat4Decoder::Prepare(attr_sharps[0]);
        decoders_ok = dec0.IsValid();
        for (u32 i = 0; decoders_ok && i < num_indices; ++i) {
            if (any_restart && exp_restart[i]) {
                continue;
            }
            const u8* src_m =
                attr_ptrs[1] + static_cast<size_t>(exp_indices[i]) * attr_src_strides[1];
            u32 m_idx = 0u;
            if (!DecodeAttrBitcastU32X(attr_sharps[1], src_m, m_idx)) {
                decoders_ok = false;
                break;
            }
            const float base_r = static_cast<float>(m_idx << 1u) + 0.1f;
            if (!(base_r >= 0.0f && base_r < 16384.0f)) {
                decoders_ok = false;
                break;
            }
            const u32 r0 = static_cast<u32>(static_cast<s32>(base_r));
            const u32 r1 = static_cast<u32>(static_cast<s32>(base_r + 1.0f));
            if (r1 * 4u + 4u > sf_cb_dwords) {
                decoders_ok = false;
                break;
            }
            a400_r0[i] = static_cast<u16>(r0);
            a400_r1[i] = static_cast<u16>(r1);
        }
    } else if (cand_mode == Mode::FfxTintBaked) {
        dec1 = FastFloat4Decoder::Prepare(attr_sharps[1]);
        decoders_ok = dec1.IsValid();
    }
    if (!decoders_ok) {
        ++fb_vb;
        if (open.active) {
            Flush(rasterizer);
        }
        return false;
    }

    // Build flat emit vertex list (with exact degenerate stitching for TriangleStrip) BEFORE
    // mutating `open` so degenerate empty strips return cleanly with zero rollback:
    static constexpr u32 kMaxEmitVerts = kMaxSmallDrawIndices + 256u;
    u32 emit_vtx_buf[kMaxEmitVerts];
    u16 emit_src_i[kMaxEmitVerts];
    const u32* emit_vtx_ptr = exp_indices;
    bool use_direct_indices = true;
    u32 init_repeat_count = 0u;
    u32 emit_count = 0u;
    u32 appended_prims = 0u;

    if (prim == Gcn::PrimitiveType::TriangleStrip) {
        use_direct_indices = false;
        emit_vtx_ptr = emit_vtx_buf;
        u32 cur_verts = open.active ? open.num_verts : 0u;
        bool have_intra_prev = false;
        u32 prev_last_vtx = 0u;
        u16 prev_last_i = 0u;
        u32 seg_start = 0u;
        while (seg_start < num_indices) {
            if (any_restart) {
                while (seg_start < num_indices && exp_restart[seg_start]) {
                    ++seg_start;
                }
            }
            u32 seg_end = seg_start;
            if (any_restart) {
                while (seg_end < num_indices && !exp_restart[seg_end]) {
                    ++seg_end;
                }
            } else {
                seg_end = num_indices;
            }
            const u32 seg_len = seg_end - seg_start;
            if (seg_len >= 3u) {
                if (cur_verts > 0u) {
                    // Preserve even vertex offset parity so front/back triangle winding is exact!
                    const u32 prev_copies = ((cur_verts & 1u) == 0u) ? 1u : 2u;
                    if (!have_intra_prev) {
                        init_repeat_count = prev_copies;
                    } else {
                        for (u32 c = 0; c < prev_copies; ++c) {
                            emit_vtx_buf[emit_count] = prev_last_vtx;
                            emit_src_i[emit_count] = prev_last_i;
                            ++emit_count;
                        }
                    }
                    cur_verts += prev_copies;
                    emit_vtx_buf[emit_count] = exp_indices[seg_start];
                    emit_src_i[emit_count] = static_cast<u16>(seg_start);
                    ++emit_count;
                    ++cur_verts;
                }
                for (u32 k = seg_start; k < seg_end; ++k) {
                    emit_vtx_buf[emit_count] = exp_indices[k];
                    emit_src_i[emit_count] = static_cast<u16>(k);
                    ++emit_count;
                }
                cur_verts += seg_len;
                have_intra_prev = true;
                prev_last_vtx = exp_indices[seg_end - 1u];
                prev_last_i = static_cast<u16>(seg_end - 1u);
                ++appended_prims;
            }
            seg_start = seg_end + 1u;
        }
    } else if (!any_restart) [[likely]] {
        emit_vtx_ptr = exp_indices;
        use_direct_indices = true;
        emit_count = num_indices;
        appended_prims = num_indices;
    } else {
        use_direct_indices = false;
        emit_vtx_ptr = emit_vtx_buf;
        for (u32 i = 0; i < num_indices; ++i) {
            if (!exp_restart[i]) {
                emit_vtx_buf[emit_count] = exp_indices[i];
                emit_src_i[emit_count] = static_cast<u16>(i);
                ++emit_count;
            }
        }
        appended_prims = emit_count;
    }

    if (appended_prims == 0u) {
        return false;
    }

    // Initialize `open` if starting a new sequential batch:
    if (!open.active) {
        open.Reset();
        open.active = true;
        open.mode = cand_mode;
        open.pipeline = pipeline;
        open.prim_type = prim;
        open.patch_cp_count = patch_cp;
        open.num_attrs = num_attrs;
        open.num_stages = num_active_stages;
        open.vs_slot = vs_slot;
        open.ffx_ps_slot = ps_slot;
        CaptureStageBChunks(regs, open.base_chunks);
        open.norm_chunks = open.base_chunks;
        NormalizeStageBChunksForRun(open.norm_chunks);
        lp.pipe_dirty.ClearBatchStageBDirty();
        open.cb_extent = lp.last_cb_extent;
        open.db_extent = lp.last_db_extent;
        open.cb_uid = lp.last_cb_uid;
        open.db_uid = lp.last_db_uid;

        for (u32 a = 0; a < num_attrs; ++a) {
            open.attrs[a].out_vsharp = out_sharps[a];
            open.attrs[a].stride = out_strides[a];
        }
        for (u32 s = 0; s < num_active_stages; ++s) {
            auto& dst_st = open.stages[s];
            const auto& src_st = local_stages[s];
            dst_st.info = src_st.info;
            dst_st.pgm_hash = src_st.info->pgm_hash;
            dst_st.pgm_base = src_st.info->ProgramBase();
            dst_st.last_ud_epoch = src_st.info->last_flat_ud_epoch;
            dst_st.last_inv_epoch =
                (src_st.info->last_flat_inv_epoch == lp.flat_invalidation_epoch)
                    ? src_st.info->last_flat_inv_epoch
                    : 0u;
            const auto ud = src_st.info->UserData();
            const auto flat = src_st.info->FlatUserData();
            dst_st.user_data.assign(ud.begin(), ud.end());
            dst_st.flattened_ud_buf.assign(flat.begin(), flat.end());
            if (s == vs_slot && fetch->vertex_offset_sgpr != -1) {
                const size_t sgpr = static_cast<size_t>(fetch->vertex_offset_sgpr);
                if (sgpr < dst_st.user_data.size()) {
                    dst_st.user_data[sgpr] = 0u;
                }
                if (sgpr < dst_st.flattened_ud_buf.size()) {
                    dst_st.flattened_ud_buf[sgpr] = 0u;
                }
            }
            dst_st.num_bufs = src_st.num_bufs;
            for (u32 b = 0; b < src_st.num_bufs; ++b) {
                dst_st.bufs[b].sharp_idx = src_st.bufs[b].sharp_idx;
                if (s == vs_slot && b == 0u && cand_mode == Mode::ScaleformE94B) {
                    static constexpr float kIdentityE94B[16]{
                        0.0f, 0.0f, 0.0f, 0.0f, // cx_add
                        1.0f, 1.0f, 1.0f, 1.0f, // cx_mul
                        1.0f, 0.0f, 0.0f, 0.0f, // pos_row0
                        0.0f, 1.0f, 0.0f, 0.0f, // pos_row1
                    };
                    dst_st.bufs[b].bytes.resize(sizeof(kIdentityE94B));
                    std::memcpy(dst_st.bufs[b].bytes.data(), kIdentityE94B, sizeof(kIdentityE94B));
                } else if (s == vs_slot && b == 0u && cand_mode == Mode::ScaleformA400) {
                    static constexpr float kIdentityA400[8]{
                        1.0f, 0.0f, 0.0f, 0.0f, // row0
                        0.0f, 1.0f, 0.0f, 0.0f, // row1
                    };
                    dst_st.bufs[b].bytes.resize(sizeof(kIdentityA400));
                    std::memcpy(dst_st.bufs[b].bytes.data(), kIdentityA400, sizeof(kIdentityA400));
                } else if (s == vs_slot && b == 0u && cand_mode == Mode::Scaleform2404) {
                    dst_st.bufs[b].bytes.clear();
                } else {
                    dst_st.bufs[b].bytes.assign(src_st.bufs[b].ptr,
                                                src_st.bufs[b].ptr + src_st.bufs[b].size);
                    if (cand_mode == Mode::FfxTintBaked && s == ps_slot && b == 0u &&
                        dst_st.bufs[b].bytes.size() >= 40u * 4u) {
                        static constexpr float kUnitTint[4]{1.0f, 1.0f, 1.0f, 1.0f};
                        std::memcpy(dst_st.bufs[b].bytes.data() + 36u * 4u, kUnitTint, 16u);
                    }
                }
            }
            if (src_st.t_s_from_open) {
                dst_st.images.resize(src_st.info->images.size());
                for (size_t i = 0; i < src_st.info->images.size(); ++i) {
                    dst_st.images[i] = src_st.info->images[i].GetSharp(*src_st.info);
                }
                dst_st.samplers.resize(src_st.info->samplers.size());
                for (size_t i = 0; i < src_st.info->samplers.size(); ++i) {
                    dst_st.samplers[i] = src_st.info->samplers[i].GetSharp(*src_st.info);
                }
            } else {
                dst_st.images.assign(src_st.images.data(), src_st.images.data() + src_st.num_images);
                dst_st.samplers.assign(src_st.samplers.data(),
                                       src_st.samplers.data() + src_st.num_samplers);
            }
        }
    }

    // Step B1: Single-pass attribute-major vertex packing with one `resize` per stream and zero
    // per-vertex `vector::insert` / `last_vtx` copies:
    const u32 total_added = init_repeat_count + emit_count;
    for (u32 a = 0; a < num_attrs; ++a) {
        auto& stream = open.attrs[a];
        const u32 out_stride = stream.stride;
        const size_t old_sz = stream.bytes.size();
        stream.bytes.resize(old_sz + static_cast<size_t>(total_added) * out_stride);
        u8* dst = stream.bytes.data() + old_sz;
        for (u32 r = 0; r < init_repeat_count; ++r) {
            std::memcpy(dst, stream.last_vtx.data(), out_stride);
            dst += out_stride;
        }
        const u8* const src_base = attr_ptrs[a];
        const size_t src_stride = attr_src_strides[a];

        if (cand_mode == Mode::Scaleform2404 && a == 1u) {
            const float q_neg = -static_cast<float>(cur_sf2404_quad_idx + 1u);
            for (u32 k = 0; k < emit_count; ++k) {
                float p[4];
                dec1.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, p);
                const float out_v[4]{p[0], p[1], 0.0f, q_neg};
                std::memcpy(dst, out_v, 16u);
                dst += 16u;
            }
        } else if (cand_mode == Mode::ScaleformE94B) {
            if (a == 0u) {
                const float a0 = sf_cb_f32[0], a1 = sf_cb_f32[1], a2 = sf_cb_f32[2],
                            a3 = sf_cb_f32[3];
                const float m0 = sf_cb_f32[4], m1 = sf_cb_f32[5], m2 = sf_cb_f32[6],
                            m3 = sf_cb_f32[7];
                for (u32 k = 0; k < emit_count; ++k) {
                    float f[4];
                    dec0.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, f);
                    const float out_v[4]{
                        f[0] * m0 + a0,
                        f[1] * m1 + a1,
                        f[2] * m2 + a2,
                        f[3] * m3 + a3,
                    };
                    std::memcpy(dst, out_v, 16u);
                    dst += 16u;
                }
            } else if (a == 1u) {
                for (u32 k = 0; k < emit_count; ++k) {
                    float f[4];
                    dec1.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, f);
                    const float out_v[4]{f[0], f[1], 0.0f, 1.0f};
                    std::memcpy(dst, out_v, 16u);
                    dst += 16u;
                }
            } else {
                const float m00 = sf_cb_f32[8u], m01 = sf_cb_f32[9u], m03 = sf_cb_f32[11u];
                const float m10 = sf_cb_f32[12u], m11 = sf_cb_f32[13u], m13 = sf_cb_f32[15u];
                for (u32 k = 0; k < emit_count; ++k) {
                    float f[4];
                    dec2.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, f);
                    const float out_v[4]{
                        m00 * f[0] + m01 * f[1] + m03,
                        m10 * f[0] + m11 * f[1] + m13,
                        0.0f,
                        1.0f,
                    };
                    std::memcpy(dst, out_v, 16u);
                    dst += 16u;
                }
            }
        } else if (cand_mode == Mode::ScaleformA400) {
            if (a == 1u) {
                std::memset(dst, 0, static_cast<size_t>(emit_count) * 16u);
                dst += static_cast<size_t>(emit_count) * 16u;
            } else {
                for (u32 k = 0; k < emit_count; ++k) {
                    float p[4];
                    dec0.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, p);
                    const u32 si = use_direct_indices ? k : static_cast<u32>(emit_src_i[k]);
                    const float* row0 = sf_cb_f32 + static_cast<u32>(a400_r0[si]) * 4u;
                    const float* row1 = sf_cb_f32 + static_cast<u32>(a400_r1[si]) * 4u;
                    const float out_v[4]{
                        row0[0] * p[0] + row0[1] * p[1] + row0[3],
                        row1[0] * p[0] + row1[1] * p[1] + row1[3],
                        0.0f,
                        1.0f,
                    };
                    std::memcpy(dst, out_v, 16u);
                    dst += 16u;
                }
            }
        } else if (cand_mode == Mode::FfxTintBaked && a == 1u) {
            // Both 0x4cd21a0f and 0x41ae600f swizzle vs_in_attr1.zyxw into fs_in_attr0_p:
            const float t0 = ffx_tint[2], t1 = ffx_tint[1], t2 = ffx_tint[0], t3 = ffx_tint[3];
            for (u32 k = 0; k < emit_count; ++k) {
                float c[4];
                dec1.Decode(src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride, c);
                const float out_v[4]{c[0] * t0, c[1] * t1, c[2] * t2, c[3] * t3};
                std::memcpy(dst, out_v, 16u);
                dst += 16u;
            }
        } else {
            const u32 elem_sz = attr_elem_bytes[a];
            if (out_stride == elem_sz) [[likely]] {
                for (u32 k = 0; k < emit_count; ++k) {
                    std::memcpy(dst, src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride,
                                elem_sz);
                    dst += elem_sz;
                }
            } else {
                const u32 pad = out_stride - elem_sz;
                for (u32 k = 0; k < emit_count; ++k) {
                    std::memcpy(dst, src_base + static_cast<size_t>(emit_vtx_ptr[k]) * src_stride,
                                elem_sz);
                    std::memset(dst + elem_sz, 0, pad);
                    dst += out_stride;
                }
            }
        }

        if (prim == Gcn::PrimitiveType::TriangleStrip) {
            std::memcpy(stream.last_vtx.data(), dst - out_stride, out_stride);
        }
    }
    open.num_verts += total_added;

    if (cand_mode == Mode::Scaleform2404) {
        const size_t base_dw = open.sf2404_cb_dwords.size();
        open.sf2404_cb_dwords.resize(base_dw + 24u);
        std::memcpy(&open.sf2404_cb_dwords[base_dw], local_stages[vs_slot].bufs[0].ptr,
                    24u * sizeof(u32));
        ++open.sf2404_quads;
    }

    ++open.num_draws;
    if (cand_mode == Mode::FfxTintBaked) {
        ++stat_ffx_draws_in;
        if (open.num_draws >= 2u) {
            ++stat_ffx_draws_saved;
        }
    } else if (cand_mode == Mode::Scaleform2404 || cand_mode == Mode::ScaleformE94B ||
               cand_mode == Mode::ScaleformA400) {
        ++stat_ui_draws_in;
        if (open.num_draws >= 2u) {
            ++stat_ui_draws_saved;
        }
    } else {
        ++stat_eq_draws_in;
        if (open.num_draws >= 2u) {
            ++stat_eq_draws_saved;
        }
    }

    BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void VfxUiBatcher::Flush(Rasterizer& rasterizer) {
    if (flushing || !open.active) {
        open.Reset();
        return;
    }
    if (open.num_verts == 0u || !open.pipeline) {
        open.Reset();
        return;
    }
    flushing = true;

    const u64 cb_align = std::max<u64>(rasterizer.instance.StorageMinAlignment(),
                                       rasterizer.instance.UniformMinAlignment());

    // 1+2. Allocate all vertex attribute streams & stage CBs in ConstantRing.
    // Never silently drop batched UI/VFX draws if the ring is momentarily full: drain & wait for
    // the GPU to retire older ticks (`flushing == true` prevents recursion) and retry cleanly.
    std::array<Gcn::Buffer, kMaxAttrs> vsharps_ovr{};
    std::array<std::array<Rasterizer::RingBinding, Shader::NUM_BUFFERS>, Shader::MaxStageTypes>
        stage_rings{};
    std::array<BatchedLightStageOverride, Shader::MaxStageTypes> stage_ovrs{};
    const auto allocate_batch = [&]() -> bool {
        for (u32 a = 0; a < open.num_attrs; ++a) {
            auto& stream = open.attrs[a];
            const u64 vb_bytes = stream.bytes.size();
            const auto vb_off = rasterizer.constant_ring->Allocate(vb_bytes, 16u);
            if (!vb_off) {
                return false;
            }
            std::memcpy(rasterizer.constant_ring->Data(*vb_off), stream.bytes.data(), vb_bytes);
            rasterizer.constant_ring->Flush(*vb_off, vb_bytes);
            Gcn::Buffer vs_desc = stream.out_vsharp;
            vs_desc.base_address = kConstRingVertexBase + *vb_off;
            vs_desc.num_records = open.num_verts;
            vsharps_ovr[a] = vs_desc;
        }
        for (u32 s = 0; s < open.num_stages; ++s) {
            const auto& st = open.stages[s];
            for (u32 b = 0; b < st.num_bufs; ++b) {
                const u8* cb_src = nullptr;
                u64 cb_bytes = 0u;
                if (s == open.vs_slot && b == 0u && open.mode == Mode::Scaleform2404) {
                    cb_src = reinterpret_cast<const u8*>(open.sf2404_cb_dwords.data());
                    cb_bytes = open.sf2404_cb_dwords.size() * sizeof(u32);
                } else {
                    cb_src = st.bufs[b].bytes.data();
                    cb_bytes = st.bufs[b].bytes.size();
                }
                const u64 alloc_bytes = std::max<u64>(Common::AlignUp(cb_bytes, 16ULL), 16ULL);
                const auto cb_off = rasterizer.constant_ring->Allocate(alloc_bytes, cb_align);
                if (!cb_off) {
                    return false;
                }
                u8* dst = rasterizer.constant_ring->Data(*cb_off);
                if (cb_bytes > 0u) {
                    std::memcpy(dst, cb_src, cb_bytes);
                }
                if (alloc_bytes > cb_bytes) {
                    std::memset(dst + cb_bytes, 0, alloc_bytes - cb_bytes);
                }
                rasterizer.constant_ring->Flush(*cb_off, alloc_bytes);
                stage_rings[s][b] = Rasterizer::RingBinding{
                    .index = st.bufs[b].sharp_idx,
                    .size = static_cast<u32>(alloc_bytes),
                    .offset = *cb_off,
                    .address = 0u,
                    .ring = 0u,
                    .always_note = 0u,
                };
            }
            stage_ovrs[s] = BatchedLightStageOverride{
                .pgm_base = st.pgm_base,
                .user_data = st.user_data,
                .flattened_ud_buf = st.flattened_ud_buf,
                .ring_bindings =
                    std::span<const Rasterizer::RingBinding>{stage_rings[s].data(), st.num_bufs},
            };
        }
        return true;
    };
    bool alloc_ok = allocate_batch();
    if (!alloc_ok) [[unlikely]] {
        rasterizer.Finish();
        alloc_ok = allocate_batch();
    }

    if (alloc_ok) {
        auto& lp = *rasterizer.liverpool;
        StageBChunks saved_chunks{};
        CaptureStageBChunks(lp.regs, saved_chunks);
        const auto saved_cb_extent = lp.last_cb_extent;
        const auto saved_db_extent = lp.last_db_extent;
        const auto saved_cb_uid = lp.last_cb_uid;
        const auto saved_db_uid = lp.last_db_uid;

        RestoreStageBChunks(lp.regs, open.base_chunks);
        ++lp.dyn_reg_epoch;
        lp.regs.num_indices = open.num_verts;
        lp.regs.index_offset = 0u;
        lp.regs.primitive_type = open.prim_type;
        lp.regs.enable_primitive_restart = 0u;
        lp.last_cb_extent = open.cb_extent;
        lp.last_db_extent = open.db_extent;
        lp.last_cb_uid = open.cb_uid;
        lp.last_db_uid = open.db_uid;

        const bool track_pipe_dirty = rasterizer.UseDrawPipe();
        StageBDiffMask stage_b_diff{};
        if (track_pipe_dirty) {
            StageBChunks cur_chunks = open.base_chunks;
            const auto set_stage_b_slot = [](StageBChunks& c, u32 reg_word, u32 val) noexcept {
                const s32 slot = RegWordToStageBSlot(reg_word);
                if (slot >= 0) {
                    c[static_cast<size_t>(slot)] = val;
                }
            };
            set_stage_b_slot(cur_chunks, static_cast<u32>(offsetof(Gcn::Regs, num_indices) / 4u),
                             lp.regs.num_indices);
            set_stage_b_slot(cur_chunks, static_cast<u32>(offsetof(Gcn::Regs, index_offset) / 4u),
                             lp.regs.index_offset);
            set_stage_b_slot(cur_chunks,
                             static_cast<u32>(offsetof(Gcn::Regs, primitive_type) / 4u),
                             static_cast<u32>(lp.regs.primitive_type));
            set_stage_b_slot(cur_chunks,
                             static_cast<u32>(offsetof(Gcn::Regs, enable_primitive_restart) / 4u),
                             lp.regs.enable_primitive_restart);
            stage_b_diff = ComputeStageBDiff(saved_chunks, cur_chunks);
            // Preserve live `lp.pipe_dirty` across `NativeDraw` (which leaves Stage B `pipe_regs`
            // and `lp.pipe_dirty` untouched) while still staying exact on legacy `DrawPacket`.
            ApplyStageBDiffDirty(stage_b_diff, lp.pipe_dirty);
        }

        const BatchedLightDrawOverride draw_ovr{
            .stages = std::span<const BatchedLightStageOverride>{stage_ovrs.data(), open.num_stages},
            .vsharps = std::span<const Gcn::Buffer>{vsharps_ovr.data(), open.num_attrs},
            .note_guest_vb_ib_reads = false,
        };
        rasterizer.PostDraw(open.pipeline, nullptr, false, 0u, nullptr, nullptr, &draw_ovr);
        BbStats::draws.fetch_add(1, std::memory_order_relaxed);
        if (open.num_draws >= 2u) {
            ++stat_batches_emitted;
        } else {
            ++stat_single_passthrough;
        }

        RestoreStageBChunks(lp.regs, saved_chunks);
        ++lp.dyn_reg_epoch;
        lp.last_cb_extent = saved_cb_extent;
        lp.last_db_extent = saved_db_extent;
        lp.last_cb_uid = saved_cb_uid;
        lp.last_db_uid = saved_db_uid;
        if (track_pipe_dirty) {
            ApplyStageBDiffDirty(stage_b_diff, lp.pipe_dirty);
        }
        lp.pipe_dirty.MarkAllBatchStageBDirty();

        const u64 total_saved =
            stat_ffx_draws_saved + stat_ui_draws_saved + stat_eq_draws_saved;
        if (!first_active_logged && open.num_draws >= 3u) {
            first_active_logged = true;
            std::printf(
                "[VfxUiBatcher] Active: coalesced %u sequential %s draws (%u verts) into 1 draw "
                "(total_saved=%llu)\n",
                open.num_draws,
                open.mode == Mode::FfxTintBaked    ? "FFX-SoftParticle"
                : open.mode == Mode::Scaleform2404 ? "Scaleform-2404"
                : open.mode == Mode::ScaleformE94B ? "Scaleform-E94B"
                : open.mode == Mode::ScaleformA400 ? "Scaleform-A400"
                                                   : "SmallEq",
                open.num_verts, static_cast<unsigned long long>(total_saved));
            std::fflush(stdout);
        }
        if ((!summary_logged && stat_candidates_seen >= 400u) ||
            (BatchLogEnabled() && (stat_candidates_seen % 2000u) < open.num_draws)) {
            summary_logged = true;
            std::printf(
                "[VfxUiBatcher] Summary(seen=%llu): saved=%llu (ffx=%llu/%llu ui=%llu/%llu "
                "eq=%llu/%llu) multi_emitted=%llu singles=%llu task_flushes=%llu "
                "splits=(regs=%llu layout=%llu cb=%llu vb=%llu ib=%llu)\n",
                static_cast<unsigned long long>(stat_candidates_seen),
                static_cast<unsigned long long>(total_saved),
                static_cast<unsigned long long>(stat_ffx_draws_saved),
                static_cast<unsigned long long>(stat_ffx_draws_in),
                static_cast<unsigned long long>(stat_ui_draws_saved),
                static_cast<unsigned long long>(stat_ui_draws_in),
                static_cast<unsigned long long>(stat_eq_draws_saved),
                static_cast<unsigned long long>(stat_eq_draws_in),
                static_cast<unsigned long long>(stat_batches_emitted),
                static_cast<unsigned long long>(stat_single_passthrough),
                static_cast<unsigned long long>(stat_task_flushes),
                static_cast<unsigned long long>(fb_regs),
                static_cast<unsigned long long>(fb_layout),
                static_cast<unsigned long long>(fb_cb),
                static_cast<unsigned long long>(fb_vb),
                static_cast<unsigned long long>(fb_ib));
            std::fflush(stdout);
        }
    }

    open.Reset();
    flushing = false;
}

} // namespace Vulkan
