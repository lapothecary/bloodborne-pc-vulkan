// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#ifndef PS4_SYSV_ABI
#define PS4_SYSV_ABI __attribute__((sysv_abi))
#endif

namespace BbGParamLerpFix {

/// Exact PS4 eboot.bin (CUSA03173 v1.09) GParam property handler `pfnBlend` (vtable + 0x88) fix
/// for >30 FPS frame rates.
///
/// Root cause (proven on Research Hall m35_00_00_00 1F staircase / elevator):
///   All 9 integer/RGBA8 GParam property handlers in Bloodborne compute linear interpolation as:
///       vcvttss2si(float(target) * t + float(backup) * (1.0f - t))
///   Whenever a sub-zone GParam override starts or clears with `blendTime = 0.5 s` and a property
///   keeps the same integer value across the boundary (e.g. `ColorGrading::LutSourceId = 3` and
///   `MotionBlur::NumBaseSamples = 3` in `m35_00_0000.gparamxml` vs `m35_00_0100.gparamxml`),
///   `backup == target == 3` is interpolated over `t = k / (0.5 * fps)`:
///     - At 30 FPS (`t = k/15`): `3.0f * (1-t) + 3.0f * t == 3.0000000f` for all 14 steps.
///     - At 60/120/uncap FPS (`t = 1/30, 3/30, ...`): IEEE-754 float32 evaluates to `2.99999976f`,
///       which `vcvttss2si` truncates toward zero to `2`!
///   Consequences:
///     1. `ColorGrading::LutSourceId` drops `3 -> 2` (`m35_00_CGrading0002`, cold blue LUT) and gets
///        latched into `backup = 2` for 0.5-1.7 s when the next sub-zone collision triggers.
///     2. `MotionBlur::NumBaseSamples` simultaneously drops `3 -> 2`, violating Yebis2's
///        `nBaseSamples >= 3` invariant (triggering `Assertion Failed`, 25-tap zig-zag blur,
///        corrupted yellow/neon-green HDR frames, and GPU hangs — the actual root cause behind
///        the `InstallKernelSampleClamp` workaround at `0xbbc3e0`).
///     3. The same downward truncation affects every non-power-of-two integer (3, 5, 6, 7, 9, ...)
///        across all 8 scalar integer types and packed RGBA8 (`byte4`).
///
/// Fix semantics (100% PS4-faithful):
///   - If `!(t > 0.0f)` (covers `t <= 0.0f` and NaN): store `backup`.
///   - If `t >= 1.0f || backup == target`: store `target` directly (exact identity, zero drift).
///   - If `0.0f < t < 1.0f && backup != target`: evaluate the original float interpolation with
///     truncation toward zero (preserving PS4 timing such as `ColorGrading::Enable` 0 -> 1 staying
///     0 until `t == 1.0f`), clamped strictly to `[min(backup, target), max(backup, target)]`.
///
/// Verified eboot.bin handler node layout (all 9 classes):
///   - `self + 0x30`: `const uint8_t*` linked-list head
///   - `node + 0x10`: `const uint8_t*` next node pointer
///   - `node + 0x18`: `uint32_t` instance param ID
///   - `node + 0x1c`: value for 1/2/4-byte scalar and packed RGBA8 (`byte4`) handlers
///   - `node + 0x20`: value for 8-byte (`uint64_t` / `int64_t`) handlers

inline const std::uint8_t* LookupNode(const void* self, std::uint32_t id) noexcept {
    if (!self) {
        return nullptr;
    }
    const std::uint8_t* node = nullptr;
    std::memcpy(&node, static_cast<const std::uint8_t*>(self) + 0x30, sizeof(node));
    while (node != nullptr) {
        std::uint32_t node_id = 0;
        std::memcpy(&node_id, node + 0x18, sizeof(node_id));
        if (node_id == id) {
            return node;
        }
        std::memcpy(&node, node + 0x10, sizeof(node));
    }
    return nullptr;
}

template <typename T>
inline T LerpScalarInt(T backup, T target, float t) noexcept {
    static_assert(std::is_integral_v<T>);
    if (!(t > 0.0f)) {
        return backup;
    }
    if (t >= 1.0f || backup == target) {
        return target;
    }
    const T lo = std::min(backup, target);
    const T hi = std::max(backup, target);
    if constexpr (sizeof(T) <= 4) {
        // Exact PS4 float32 formula; convert through int64_t to avoid UB near UINT32_MAX / INT32_MIN.
        const float blended = static_cast<float>(target) * t + static_cast<float>(backup) * (1.0f - t);
        const std::int64_t truncated = static_cast<std::int64_t>(blended);
        const std::int64_t clamped =
            std::clamp(truncated, static_cast<std::int64_t>(lo), static_cast<std::int64_t>(hi));
        return static_cast<T>(clamped);
    } else if constexpr (std::is_unsigned_v<T>) {
        const double dt = static_cast<double>(t);
        const double blended = static_cast<double>(target) * dt + static_cast<double>(backup) * (1.0 - dt);
        if (blended <= 0.0) {
            return lo;
        }
        if (blended >= 18446744073709551616.0) {
            return hi;
        }
        return std::clamp(static_cast<std::uint64_t>(blended), lo, hi);
    } else {
        const double dt = static_cast<double>(t);
        const double blended = static_cast<double>(target) * dt + static_cast<double>(backup) * (1.0 - dt);
        if (blended <= -9223372036854775808.0) {
            return lo;
        }
        if (blended >= 9223372036854775808.0) {
            return hi;
        }
        return std::clamp(static_cast<std::int64_t>(blended), lo, hi);
    }
}

inline std::uint32_t LerpByte4(std::uint32_t backup, std::uint32_t target, float t) noexcept {
    if (!(t > 0.0f)) {
        return backup;
    }
    if (t >= 1.0f || backup == target) {
        return target;
    }
    std::uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const auto b = static_cast<std::uint8_t>((backup >> shift) & 0xffu);
        const auto g = static_cast<std::uint8_t>((target >> shift) & 0xffu);
        const std::uint8_t c = LerpScalarInt<std::uint8_t>(b, g, t);
        result |= static_cast<std::uint32_t>(c) << shift;
    }
    return result;
}

template <typename T>
inline bool BlendScalarImpl(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    const std::uint8_t* node = LookupNode(self, id);
    if (!node) {
        return false;
    }
    constexpr std::size_t ValueOffset = (sizeof(T) == 8) ? 0x20 : 0x1c;
    T bkp{};
    std::memcpy(&bkp, backup, sizeof(T));
    T tgt{};
    std::memcpy(&tgt, node + ValueOffset, sizeof(T));
    const T out = LerpScalarInt<T>(bkp, tgt, t);
    std::memcpy(dst, &out, sizeof(T));
    return true;
}

inline bool PS4_SYSV_ABI BlendByte4(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    const std::uint8_t* node = LookupNode(self, id);
    if (!node) {
        return false;
    }
    std::uint32_t bkp = 0;
    std::uint32_t tgt = 0;
    std::memcpy(&bkp, backup, sizeof(bkp));
    std::memcpy(&tgt, node + 0x1c, sizeof(tgt));
    const std::uint32_t out = LerpByte4(bkp, tgt, t);
    std::memcpy(dst, &out, sizeof(out));
    return true;
}

inline bool PS4_SYSV_ABI BlendU64(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::uint64_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendU32(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::uint32_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendU16(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::uint16_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendU8(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::uint8_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendI64(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::int64_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendI32(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::int32_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendI16(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::int16_t>(self, id, backup, dst, t);
}

inline bool PS4_SYSV_ABI BlendI8(const void* self, std::uint32_t id, const void* backup, void* dst, float t) noexcept {
    return BlendScalarImpl<std::int8_t>(self, id, backup, dst, t);
}

struct BlendHookEntry {
    std::uint64_t offset;
    const void* target;
    const char* name;
};

/// Exact prologue shared by all 9 GParam integer/RGBA8 `pfnBlend` (vtable + 0x88) functions:
///   `mov rax, [rdi + 0x30]; jmp +0x0e` (followed by a 10-byte alignment NOP).
inline constexpr std::array<std::uint8_t, 6> ExpectedEntry = {0x48, 0x8b, 0x47, 0x30, 0xeb, 0x0e};

inline const std::array<BlendHookEntry, 9>& HookTable() noexcept {
    static const std::array<BlendHookEntry, 9> table = {{
        {0x291b690ull, reinterpret_cast<const void*>(&BlendByte4), "byte4"},
        {0x2922a30ull, reinterpret_cast<const void*>(&BlendU64), "uint64"},
        {0x29235e0ull, reinterpret_cast<const void*>(&BlendU32), "uint32"},
        {0x2924140ull, reinterpret_cast<const void*>(&BlendU16), "uint16"},
        {0x2924c80ull, reinterpret_cast<const void*>(&BlendU8), "uint8"},
        {0x29257c0ull, reinterpret_cast<const void*>(&BlendI64), "int64"},
        {0x29262f0ull, reinterpret_cast<const void*>(&BlendI32), "int32"},
        {0x2926e50ull, reinterpret_cast<const void*>(&BlendI16), "int16"},
        {0x2927980ull, reinterpret_cast<const void*>(&BlendI8), "int8"},
    }};
    return table;
}

} // namespace BbGParamLerpFix
