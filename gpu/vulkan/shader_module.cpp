// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/shader_module.h"

#include <shared_mutex>
#include <unordered_map>

#include "common/assert.h"

namespace Vulkan {

namespace {

std::shared_mutex g_wave64_mutex;
std::unordered_map<VkShaderModule, bool> g_module_requires_wave64;

} // namespace

bool SpirvRequiresWave64(std::span<const u32> code) noexcept {
    if (code.size() < 5 || code[0] != 0x07230203u) {
        return false;
    }
    constexpr u32 kOpCapability = 17u;
    constexpr u32 kOpDecorate = 71u;
    constexpr u32 kDecoBuiltIn = 11u;

    constexpr u32 kCapGroupNonUniformShuffle = 65u;
    constexpr u32 kCapGroupNonUniformShuffleRelative = 66u;

    constexpr u32 kBuiltInSubgroupSize = 36u;
    constexpr u32 kBuiltInSubgroupLocalInvocationId = 41u;
    constexpr u32 kBuiltInSubgroupEqMask = 42u;
    constexpr u32 kBuiltInSubgroupGeMask = 44u;
    constexpr u32 kBuiltInSubgroupGtMask = 45u;
    constexpr u32 kBuiltInSubgroupLeMask = 46u;
    constexpr u32 kBuiltInSubgroupLtMask = 43u;

    constexpr u32 kOpGroupNonUniformBroadcast = 337u;
    constexpr u32 kOpGroupNonUniformBallot = 339u;
    constexpr u32 kOpGroupNonUniformInverseBallot = 340u;
    constexpr u32 kOpGroupNonUniformBallotBitExtract = 341u;
    constexpr u32 kOpGroupNonUniformBallotBitCount = 342u;
    constexpr u32 kOpGroupNonUniformBallotFindLSB = 343u;
    constexpr u32 kOpGroupNonUniformBallotFindMSB = 344u;
    constexpr u32 kOpGroupNonUniformShuffle = 345u;
    constexpr u32 kOpGroupNonUniformShuffleXor = 346u;
    constexpr u32 kOpGroupNonUniformShuffleUp = 347u;
    constexpr u32 kOpGroupNonUniformShuffleDown = 348u;

    for (size_t pos = 5; pos < code.size();) {
        const u32 word = code[pos];
        const u32 wc = word >> 16;
        const u32 op = word & 0xFFFFu;
        if (wc == 0 || pos + wc > code.size()) {
            break;
        }
        switch (op) {
        case kOpCapability:
            if (wc == 2) {
                const u32 cap = code[pos + 1];
                if (cap == kCapGroupNonUniformShuffle ||
                    cap == kCapGroupNonUniformShuffleRelative) {
                    return true;
                }
            }
            break;
        case kOpDecorate:
            if (wc >= 4 && code[pos + 2] == kDecoBuiltIn) {
                switch (code[pos + 3]) {
                case kBuiltInSubgroupSize:
                case kBuiltInSubgroupLocalInvocationId:
                case kBuiltInSubgroupEqMask:
                case kBuiltInSubgroupLtMask:
                case kBuiltInSubgroupGeMask:
                case kBuiltInSubgroupGtMask:
                case kBuiltInSubgroupLeMask:
                    return true;
                default:
                    break;
                }
            }
            break;
        case kOpGroupNonUniformBroadcast:
        case kOpGroupNonUniformBallot:
        case kOpGroupNonUniformInverseBallot:
        case kOpGroupNonUniformBallotBitExtract:
        case kOpGroupNonUniformBallotBitCount:
        case kOpGroupNonUniformBallotFindLSB:
        case kOpGroupNonUniformBallotFindMSB:
        case kOpGroupNonUniformShuffle:
        case kOpGroupNonUniformShuffleXor:
        case kOpGroupNonUniformShuffleUp:
        case kOpGroupNonUniformShuffleDown:
            return true;
        default:
            break;
        }
        pos += wc;
    }
    return false;
}

void NoteShaderModuleSpv(vk::ShaderModule module, std::span<const u32> code) noexcept {
    if (!module) {
        return;
    }
    const bool req64 = SpirvRequiresWave64(code);
    std::unique_lock lk{g_wave64_mutex};
    g_module_requires_wave64[static_cast<VkShaderModule>(module)] = req64;
}

bool ShaderModuleRequiresWave64(vk::ShaderModule module) noexcept {
    if (!module) {
        return false;
    }
    std::shared_lock lk{g_wave64_mutex};
    const auto it = g_module_requires_wave64.find(static_cast<VkShaderModule>(module));
    return it != g_module_requires_wave64.end() && it->second;
}

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device) {
    const auto [result, module] = device.createShaderModule({
        .codeSize = code.size_bytes(),
        .pCode = code.data(),
    });
    ASSERT_MSG(result == vk::Result::eSuccess, "shader module: {}", vk::to_string(result));
    NoteShaderModuleSpv(module, code);
    return module;
}

} // namespace Vulkan
