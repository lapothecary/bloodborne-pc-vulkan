// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the actual SPIR-V backend without opening a window or loading the game.
// Output is validated by spirv-val (see docs/upscaler.md).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <setjmp.h>
#include <span>
#include "shader/backend/spirv/emit_spirv.h"
#include "shader/ir/ir_emitter.h"

namespace {

bool HasDescriptorSet1Binding0(std::span<const u32> spv) {
    constexpr u32 kMagic = 0x07230203u;
    constexpr u32 kOpFunction = 54u;
    constexpr u32 kOpDecorate = 71u;
    constexpr u32 kDecoBinding = 33u;
    constexpr u32 kDecoDescriptorSet = 34u;
    if (spv.size() < 5u || spv[0] != kMagic) {
        return false;
    }
    u32 set1_var = 0u;
    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size() || op == kOpFunction) {
            break;
        }
        if (op == kOpDecorate && wc == 4u && spv[pos + 2] == kDecoDescriptorSet &&
            spv[pos + 3] == 1u) {
            set1_var = spv[pos + 1];
            break;
        }
        pos += wc;
    }
    if (set1_var == 0u) {
        return false;
    }
    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size() || op == kOpFunction) {
            break;
        }
        if (op == kOpDecorate && wc == 4u && spv[pos + 1] == set1_var &&
            spv[pos + 2] == kDecoBinding && spv[pos + 3] == 0u) {
            return true;
        }
        pos += wc;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    using namespace Shader;
    const std::filesystem::path dir = argc > 1 ? argv[1] : ".";
    std::filesystem::create_directories(dir);
    // Session-independent Set 1 UBO: must emit valid SPIR-V even with zero global addresses.
    MotionVectors::params_address = 0;
    MotionVectors::positions_address = 0;
    for (bool vertex : {true, false}) {
        for (bool motion : {false, true}) {
            Info info{};
            info.hw_stage = vertex ? HwStage::Vertex : HwStage::Fragment;
            info.sw_stage = vertex ? SwStage::Vertex : SwStage::Fragment;
            RuntimeInfo runtime{};
            runtime.Initialize(info.hw_stage, info.sw_stage);
            if (vertex) {
                runtime.hw.vs.motion_vectors = motion;
            } else {
                runtime.hw.fs.motion_vectors = motion;
                runtime.hw.fs.color_buffers[0].num_format = ::Gcn::NumberFormat::Float;
            }
            Common::ObjectPool<IR::Inst> pool;
            IR::Block block(pool);
            IR::IREmitter ir(block);
            const auto output = vertex ? IR::Attribute::Position0 : IR::Attribute::RenderTarget0;
            for (u32 component = 0; component < 4; ++component) {
                info.stores.Set(output, component);
                if (!vertex && component < 2) {
                    info.loads.Set(IR::Attribute::FragCoord, component);
                    ir.SetAttribute(output, ir.GetAttribute(IR::Attribute::FragCoord, component), component);
                } else {
                    ir.SetAttribute(output, ir.Imm32(component == 3 ? 1.0f : 0.0f), component);
                }
            }
            ir.Epilogue();
            IR::Program program(info);
            program.blocks.push_back(&block);
            program.syntax_list.push_back({.data = {.block = &block},
                                           .type = IR::AbstractSyntaxNode::Type::Block});
            program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
            Profile profile{};
            profile.supported_spirv = 0x00010600;
            profile.support_int64 = true;
            Backend::Bindings bindings{};
            const auto code = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
            if (vertex) {
                const bool has_set1 = HasDescriptorSet1Binding0(code);
                if (motion && !has_set1) {
                    std::fprintf(stderr,
                                 "FAIL: vertex-motion.spv missing OpDecorate DescriptorSet 1 / Binding 0\n");
                    return 1;
                }
                if (!motion && has_set1) {
                    std::fprintf(stderr,
                                 "FAIL: vertex-plain.spv unexpectedly contains DescriptorSet 1\n");
                    return 1;
                }
            }
            const auto path = dir / (std::string(vertex ? "vertex" : "fragment") +
                                      (motion ? "-motion.spv" : "-plain.spv"));
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(code.data()), code.size() * sizeof(u32));
            if (!out) { return 1; }
        }
    }
    std::puts("PASS: motion-shader-test (Set 1 Binding 0 UBO emitted with zero global addresses)");
}
