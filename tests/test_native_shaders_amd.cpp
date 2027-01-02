// SPDX-License-Identifier: GPL-2.0-or-later
// Regression test for Issue #18: AMD native VS slot extraction (`needs_buffer_offsets == false`),
// `ExplicitInterpAMD` fragment guard, SPIR-V native-replacement detection across `spirv-opt`,
// and per-module native-replacement tracking.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "render/dynamic_state.h"
#include "shader/backend/spirv/native_shaders.h"
#include "shader/backend/spirv/spirv_opt.h"

namespace {

constexpr u32 kSpirvMagic = 0x07230203u;
constexpr u32 kSpirvVersion16 = 0x00010600u;

constexpr u32 kOpName = 5u;
constexpr u32 kOpMemoryModel = 14u;
constexpr u32 kOpEntryPoint = 15u;
constexpr u32 kOpCapability = 17u;
constexpr u32 kOpTypeVoid = 19u;
constexpr u32 kOpTypeFunction = 33u;
constexpr u32 kOpTypeInt = 21u;
constexpr u32 kOpTypeFloat = 22u;
constexpr u32 kOpTypeVector = 23u;
constexpr u32 kOpTypeImage = 25u;
constexpr u32 kOpTypeSampler = 26u;
constexpr u32 kOpTypeRuntimeArray = 29u;
constexpr u32 kOpTypeStruct = 30u;
constexpr u32 kOpTypePointer = 32u;
constexpr u32 kOpConstant = 43u;
constexpr u32 kOpFunction = 54u;
constexpr u32 kOpLabel = 248u;
constexpr u32 kOpReturn = 253u;
constexpr u32 kOpFunctionEnd = 56u;
constexpr u32 kOpVariable = 59u;
constexpr u32 kOpLoad = 61u;
constexpr u32 kOpStore = 62u;
constexpr u32 kOpAccessChain = 65u;
constexpr u32 kOpDecorate = 71u;
constexpr u32 kOpMemberDecorate = 72u;

constexpr u32 kCapShader = 1u;
constexpr u32 kExecModelVertex = 0u;
constexpr u32 kExecModelFragment = 4u;

constexpr u32 kStorageClassUniformConstant = 0u;
constexpr u32 kStorageClassInput = 1u;
constexpr u32 kStorageClassOutput = 3u;
constexpr u32 kStorageClassPushConstant = 9u;
constexpr u32 kStorageClassStorageBuffer = 12u;

constexpr u32 kDecoBlock = 2u;
constexpr u32 kDecoArrayStride = 6u;
constexpr u32 kDecoLocation = 30u;
constexpr u32 kDecoBinding = 33u;
constexpr u32 kDecoDescriptorSet = 34u;
constexpr u32 kDecoOffset = 35u;
constexpr u32 kDecoExplicitInterpAMD = 4999u;

struct SpvBuilder {
    u32 next_id = 1u;
    std::vector<u32> caps;
    std::vector<u32> entry;
    std::vector<u32> names;
    std::vector<u32> decos;
    std::vector<u32> types;
    std::vector<u32> body;

    u32 NewId() {
        return next_id++;
    }

    static void Emit(std::vector<u32>& dst, u32 op, std::initializer_list<u32> operands) {
        dst.push_back((static_cast<u32>(operands.size() + 1u) << 16) | op);
        for (u32 v : operands) {
            dst.push_back(v);
        }
    }

    static void EmitStr(std::vector<u32>& dst, u32 op, std::initializer_list<u32> prefix,
                        const std::string& str, std::initializer_list<u32> suffix = {}) {
        const size_t str_words = (str.size() + 1u + 3u) / 4u;
        const size_t wc = 1u + prefix.size() + str_words + suffix.size();
        dst.push_back((static_cast<u32>(wc) << 16) | op);
        for (u32 v : prefix) {
            dst.push_back(v);
        }
        const size_t base = dst.size();
        dst.resize(base + str_words, 0u);
        std::memcpy(dst.data() + base, str.c_str(), str.size() + 1u);
        for (u32 v : suffix) {
            dst.push_back(v);
        }
    }

    std::vector<u32> Finish() const {
        std::vector<u32> out{kSpirvMagic, kSpirvVersion16, 0u /* Sirit generator */, next_id, 0u};
        out.insert(out.end(), caps.begin(), caps.end());
        Emit(out, kOpMemoryModel, {0u /* Logical */, 1u /* GLSL450 */});
        out.insert(out.end(), entry.begin(), entry.end());
        out.insert(out.end(), names.begin(), names.end());
        out.insert(out.end(), decos.begin(), decos.end());
        out.insert(out.end(), types.begin(), types.end());
        out.insert(out.end(), body.begin(), body.end());
        return out;
    }
};

struct SyntheticVsConfig {
    u32 num_inputs = 2u;
    u32 num_outputs = 4u;
    u32 base_binding = 0u;
    std::vector<u32> buf_slots{};     // 0-based PushData buffer slots
    bool emit_buf_off_names = false;  // true = NVIDIA, false = AMD (needs_buffer_offsets == false)
    bool duplicate_ssbo_alias = false;
    bool emit_invalid_ssbo0 = false;
    u32 push_member_access = 11u;     // 11 = motion_param (ok); 0 = xoffset (reject); 4 = ud_regs0 (reject)
};

std::vector<u32> BuildSyntheticVs(const SyntheticVsConfig& cfg) {
    SpvBuilder b;
    SpvBuilder::Emit(b.caps, kOpCapability, {kCapShader});

    const u32 main_fn = b.NewId();
    const u32 void_t = b.NewId();
    const u32 fn_t = b.NewId();
    const u32 f32_t = b.NewId();
    const u32 u32_t = b.NewId();
    const u32 vec4_t = b.NewId();
    const u32 in_vec4_ptr = b.NewId();
    const u32 out_vec4_ptr = b.NewId();
    const u32 rta_u32_t = b.NewId();
    const u32 ssbo_struct_t = b.NewId();
    const u32 ssbo_ptr_t = b.NewId();
    const u32 ssbo_u32_ptr_t = b.NewId();

    SpvBuilder::Emit(b.types, kOpTypeVoid, {void_t});
    SpvBuilder::Emit(b.types, kOpTypeFunction, {fn_t, void_t});
    SpvBuilder::Emit(b.types, kOpTypeFloat, {f32_t, 32u});
    SpvBuilder::Emit(b.types, kOpTypeInt, {u32_t, 32u, 0u});
    SpvBuilder::Emit(b.types, kOpTypeVector, {vec4_t, f32_t, 4u});
    SpvBuilder::Emit(b.types, kOpTypePointer, {in_vec4_ptr, kStorageClassInput, vec4_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {out_vec4_ptr, kStorageClassOutput, vec4_t});
    SpvBuilder::Emit(b.types, kOpTypeRuntimeArray, {rta_u32_t, u32_t});
    SpvBuilder::Emit(b.decos, kOpDecorate, {rta_u32_t, kDecoArrayStride, 4u});
    SpvBuilder::Emit(b.types, kOpTypeStruct, {ssbo_struct_t, rta_u32_t});
    SpvBuilder::Emit(b.decos, kOpDecorate, {ssbo_struct_t, kDecoBlock});
    SpvBuilder::Emit(b.decos, kOpMemberDecorate, {ssbo_struct_t, 0u, kDecoOffset, 0u});
    SpvBuilder::Emit(b.types, kOpTypePointer,
                     {ssbo_ptr_t, kStorageClassStorageBuffer, ssbo_struct_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {ssbo_u32_ptr_t, kStorageClassStorageBuffer, u32_t});

    // PushData struct with 13 u32 members (member 0..7 = viewport/ud_regs, member 11 = motion_param).
    const u32 pc_struct_t = b.NewId();
    {
        std::vector<u32> members{pc_struct_t};
        for (u32 m = 0; m < 13u; ++m) {
            members.push_back(u32_t);
            SpvBuilder::Emit(b.decos, kOpMemberDecorate, {pc_struct_t, m, kDecoOffset, m * 4u});
        }
        b.types.push_back((static_cast<u32>(members.size() + 1u) << 16) | kOpTypeStruct);
        b.types.insert(b.types.end(), members.begin(), members.end());
        SpvBuilder::Emit(b.decos, kOpDecorate, {pc_struct_t, kDecoBlock});
    }
    const u32 pc_ptr_t = b.NewId();
    const u32 pc_u32_ptr_t = b.NewId();
    SpvBuilder::Emit(b.types, kOpTypePointer, {pc_ptr_t, kStorageClassPushConstant, pc_struct_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {pc_u32_ptr_t, kStorageClassPushConstant, u32_t});

    const u32 c0 = b.NewId();
    const u32 c_member = b.NewId();
    SpvBuilder::Emit(b.types, kOpConstant, {u32_t, c0, 0u});
    SpvBuilder::Emit(b.types, kOpConstant, {u32_t, c_member, cfg.push_member_access});

    const u32 pc_var = b.NewId();
    SpvBuilder::Emit(b.types, kOpVariable, {pc_ptr_t, pc_var, kStorageClassPushConstant});
    SpvBuilder::EmitStr(b.names, kOpName, {pc_var}, "push_data");

    std::vector<u32> in_vars;
    for (u32 i = 0; i < cfg.num_inputs; ++i) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {in_vec4_ptr, v, kStorageClassInput});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoLocation, i});
        in_vars.push_back(v);
    }
    std::vector<u32> out_vars;
    for (u32 i = 0; i < cfg.num_outputs; ++i) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {out_vec4_ptr, v, kStorageClassOutput});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoLocation, i});
        out_vars.push_back(v);
    }

    std::vector<u32> ssbo_vars;
    for (size_t i = 0; i < cfg.buf_slots.size(); ++i) {
        const u32 slot = cfg.buf_slots[i];
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {ssbo_ptr_t, v, kStorageClassStorageBuffer});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoDescriptorSet, 0u});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoBinding, cfg.base_binding + static_cast<u32>(i)});
        // Sirit emits 1-based `ssbo_{slot + 1}` because DefineBuffers() post-increments
        // `binding.buffer++` before calling DefineBuffer().
        const std::string ssbo_name =
            cfg.emit_invalid_ssbo0 && i == 0u ? "ssbo_0" : ("ssbo_" + std::to_string(slot + 1u));
        SpvBuilder::EmitStr(b.names, kOpName, {v}, ssbo_name);
        ssbo_vars.push_back(v);

        if (cfg.duplicate_ssbo_alias && i == 0u) {
            const u32 alias_v = b.NewId();
            SpvBuilder::Emit(b.types, kOpVariable,
                             {ssbo_ptr_t, alias_v, kStorageClassStorageBuffer});
            SpvBuilder::Emit(b.decos, kOpDecorate, {alias_v, kDecoDescriptorSet, 0u});
            SpvBuilder::Emit(b.decos, kOpDecorate,
                             {alias_v, kDecoBinding, cfg.base_binding + static_cast<u32>(i)});
            SpvBuilder::EmitStr(b.names, kOpName, {alias_v}, ssbo_name);
            ssbo_vars.push_back(alias_v);
        }
        if (cfg.emit_buf_off_names) {
            const u32 fake_off_id = b.NewId();
            SpvBuilder::EmitStr(b.names, kOpName, {fake_off_id},
                                "buf" + std::to_string(slot) + "_off");
        }
    }

    // EntryPoint with all input/output interface vars
    {
        std::vector<u32> ep;
        const std::string name = "main";
        const size_t str_words = (name.size() + 1u + 3u) / 4u;
        const size_t wc = 3u + str_words + in_vars.size() + out_vars.size();
        ep.push_back((static_cast<u32>(wc) << 16) | kOpEntryPoint);
        ep.push_back(kExecModelVertex);
        ep.push_back(main_fn);
        const size_t base = ep.size();
        ep.resize(base + str_words, 0u);
        std::memcpy(ep.data() + base, name.c_str(), name.size() + 1u);
        ep.insert(ep.end(), in_vars.begin(), in_vars.end());
        ep.insert(ep.end(), out_vars.begin(), out_vars.end());
        b.entry.insert(b.entry.end(), ep.begin(), ep.end());
    }

    // Function body: load every input, every SSBO, push_data member, and store to every output.
    const u32 lbl = b.NewId();
    SpvBuilder::Emit(b.body, kOpFunction, {void_t, main_fn, 0u, fn_t});
    SpvBuilder::Emit(b.body, kOpLabel, {lbl});

    u32 last_in_val = 0u;
    for (u32 v : in_vars) {
        last_in_val = b.NewId();
        SpvBuilder::Emit(b.body, kOpLoad, {vec4_t, last_in_val, v});
    }
    for (u32 v : ssbo_vars) {
        const u32 ac = b.NewId();
        const u32 ld = b.NewId();
        SpvBuilder::Emit(b.body, kOpAccessChain, {ssbo_u32_ptr_t, ac, v, c0, c0});
        SpvBuilder::Emit(b.body, kOpLoad, {u32_t, ld, ac});
    }
    {
        const u32 pc_ac = b.NewId();
        const u32 pc_ld = b.NewId();
        SpvBuilder::Emit(b.body, kOpAccessChain, {pc_u32_ptr_t, pc_ac, pc_var, c_member});
        SpvBuilder::Emit(b.body, kOpLoad, {u32_t, pc_ld, pc_ac});
    }
    for (u32 v : out_vars) {
        SpvBuilder::Emit(b.body, kOpStore, {v, last_in_val});
    }
    SpvBuilder::Emit(b.body, kOpReturn, {});
    SpvBuilder::Emit(b.body, kOpFunctionEnd, {});
    return b.Finish();
}

std::vector<u32> BuildSyntheticFsF7229091(bool with_explicit_interp_amd) {
    SpvBuilder b;
    SpvBuilder::Emit(b.caps, kOpCapability, {kCapShader});

    const u32 main_fn = b.NewId();
    const u32 void_t = b.NewId();
    const u32 fn_t = b.NewId();
    const u32 f32_t = b.NewId();
    const u32 vec2_t = b.NewId();
    const u32 vec4_t = b.NewId();
    const u32 in_vec2_ptr = b.NewId();
    const u32 out_vec4_ptr = b.NewId();
    const u32 img_t = b.NewId();
    const u32 img_ptr_t = b.NewId();
    const u32 smp_t = b.NewId();
    const u32 smp_ptr_t = b.NewId();

    SpvBuilder::Emit(b.types, kOpTypeVoid, {void_t});
    SpvBuilder::Emit(b.types, kOpTypeFunction, {fn_t, void_t});
    SpvBuilder::Emit(b.types, kOpTypeFloat, {f32_t, 32u});
    SpvBuilder::Emit(b.types, kOpTypeVector, {vec2_t, f32_t, 2u});
    SpvBuilder::Emit(b.types, kOpTypeVector, {vec4_t, f32_t, 4u});
    SpvBuilder::Emit(b.types, kOpTypePointer, {in_vec2_ptr, kStorageClassInput, vec2_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {out_vec4_ptr, kStorageClassOutput, vec4_t});
    // OpTypeImage: f32, Dim=2D(1), Depth=0, Arrayed=0, MS=0, Sampled=1, Format=Unknown(0)
    SpvBuilder::Emit(b.types, kOpTypeImage, {img_t, f32_t, 1u, 0u, 0u, 0u, 1u, 0u});
    SpvBuilder::Emit(b.types, kOpTypePointer, {img_ptr_t, kStorageClassUniformConstant, img_t});
    SpvBuilder::Emit(b.types, kOpTypeSampler, {smp_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {smp_ptr_t, kStorageClassUniformConstant, smp_t});

    const u32 in_uv = b.NewId();
    const u32 out_col = b.NewId();
    const u32 img_var = b.NewId();
    const u32 smp_var = b.NewId();
    SpvBuilder::Emit(b.types, kOpVariable, {in_vec2_ptr, in_uv, kStorageClassInput});
    SpvBuilder::Emit(b.decos, kOpDecorate, {in_uv, kDecoLocation, 0u});
    if (with_explicit_interp_amd) {
        SpvBuilder::Emit(b.decos, kOpDecorate, {in_uv, kDecoExplicitInterpAMD});
    }
    SpvBuilder::Emit(b.types, kOpVariable, {out_vec4_ptr, out_col, kStorageClassOutput});
    SpvBuilder::Emit(b.decos, kOpDecorate, {out_col, kDecoLocation, 0u});
    SpvBuilder::Emit(b.types, kOpVariable, {img_ptr_t, img_var, kStorageClassUniformConstant});
    SpvBuilder::Emit(b.decos, kOpDecorate, {img_var, kDecoDescriptorSet, 0u});
    SpvBuilder::Emit(b.decos, kOpDecorate, {img_var, kDecoBinding, 0u});
    SpvBuilder::Emit(b.types, kOpVariable, {smp_ptr_t, smp_var, kStorageClassUniformConstant});
    SpvBuilder::Emit(b.decos, kOpDecorate, {smp_var, kDecoDescriptorSet, 0u});
    SpvBuilder::Emit(b.decos, kOpDecorate, {smp_var, kDecoBinding, 1u});

    SpvBuilder::EmitStr(b.entry, kOpEntryPoint, {kExecModelFragment, main_fn}, "main",
                        {in_uv, out_col});

    const u32 lbl = b.NewId();
    SpvBuilder::Emit(b.body, kOpFunction, {void_t, main_fn, 0u, fn_t});
    SpvBuilder::Emit(b.body, kOpLabel, {lbl});
    const u32 ld_uv = b.NewId();
    const u32 ld_img = b.NewId();
    const u32 ld_smp = b.NewId();
    SpvBuilder::Emit(b.body, kOpLoad, {vec2_t, ld_uv, in_uv});
    SpvBuilder::Emit(b.body, kOpLoad, {img_t, ld_img, img_var});
    SpvBuilder::Emit(b.body, kOpLoad, {smp_t, ld_smp, smp_var});
    SpvBuilder::Emit(b.body, kOpReturn, {});
    SpvBuilder::Emit(b.body, kOpFunctionEnd, {});
    return b.Finish();
}

// Synthetic G-Buffer/Foliage fragment shader matching a native 6-MRT shader's descriptors &
// inputs, plus ObjectMotion inputs (Loc 30/31 vec4) and RG32UI output (Loc 7 uvec2).
std::vector<u32> BuildSyntheticMotionFs(const std::vector<u32>& in_locs, u32 num_ssbos,
                                        const std::vector<u32>& img_arrayed, u32 num_samplers,
                                        u32 base_binding = 0u, bool with_motion = true) {
    SpvBuilder b;
    SpvBuilder::Emit(b.caps, kOpCapability, {kCapShader});

    const u32 main_fn = b.NewId();
    const u32 void_t = b.NewId();
    const u32 fn_t = b.NewId();
    const u32 f32_t = b.NewId();
    const u32 u32_t = b.NewId();
    const u32 vec4_t = b.NewId();
    const u32 uvec2_t = b.NewId();
    const u32 in_vec4_ptr = b.NewId();
    const u32 out_vec4_ptr = b.NewId();
    const u32 out_uvec2_ptr = b.NewId();
    const u32 rta_u32_t = b.NewId();
    const u32 ssbo_struct_t = b.NewId();
    const u32 ssbo_ptr_t = b.NewId();
    const u32 ssbo_u32_ptr_t = b.NewId();
    const u32 img2d_t = b.NewId();
    const u32 img2d_ptr_t = b.NewId();
    const u32 img2da_t = b.NewId();
    const u32 img2da_ptr_t = b.NewId();
    const u32 smp_t = b.NewId();
    const u32 smp_ptr_t = b.NewId();

    SpvBuilder::Emit(b.types, kOpTypeVoid, {void_t});
    SpvBuilder::Emit(b.types, kOpTypeFunction, {fn_t, void_t});
    SpvBuilder::Emit(b.types, kOpTypeFloat, {f32_t, 32u});
    SpvBuilder::Emit(b.types, kOpTypeInt, {u32_t, 32u, 0u});
    SpvBuilder::Emit(b.types, kOpTypeVector, {vec4_t, f32_t, 4u});
    SpvBuilder::Emit(b.types, kOpTypeVector, {uvec2_t, u32_t, 2u});
    SpvBuilder::Emit(b.types, kOpTypePointer, {in_vec4_ptr, kStorageClassInput, vec4_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {out_vec4_ptr, kStorageClassOutput, vec4_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {out_uvec2_ptr, kStorageClassOutput, uvec2_t});
    SpvBuilder::Emit(b.types, kOpTypeRuntimeArray, {rta_u32_t, u32_t});
    SpvBuilder::Emit(b.decos, kOpDecorate, {rta_u32_t, kDecoArrayStride, 4u});
    SpvBuilder::Emit(b.types, kOpTypeStruct, {ssbo_struct_t, rta_u32_t});
    SpvBuilder::Emit(b.decos, kOpDecorate, {ssbo_struct_t, kDecoBlock});
    SpvBuilder::Emit(b.decos, kOpMemberDecorate, {ssbo_struct_t, 0u, kDecoOffset, 0u});
    SpvBuilder::Emit(b.types, kOpTypePointer,
                     {ssbo_ptr_t, kStorageClassStorageBuffer, ssbo_struct_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {ssbo_u32_ptr_t, kStorageClassStorageBuffer, u32_t});
    SpvBuilder::Emit(b.types, kOpTypeImage, {img2d_t, f32_t, 1u, 0u, 0u, 0u, 1u, 0u});
    SpvBuilder::Emit(b.types, kOpTypePointer, {img2d_ptr_t, kStorageClassUniformConstant, img2d_t});
    SpvBuilder::Emit(b.types, kOpTypeImage, {img2da_t, f32_t, 1u, 0u, 1u, 0u, 1u, 0u});
    SpvBuilder::Emit(b.types, kOpTypePointer,
                     {img2da_ptr_t, kStorageClassUniformConstant, img2da_t});
    SpvBuilder::Emit(b.types, kOpTypeSampler, {smp_t});
    SpvBuilder::Emit(b.types, kOpTypePointer, {smp_ptr_t, kStorageClassUniformConstant, smp_t});

    const u32 c0 = b.NewId();
    SpvBuilder::Emit(b.types, kOpConstant, {u32_t, c0, 0u});

    std::vector<u32> in_vars;
    for (u32 loc : in_locs) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {in_vec4_ptr, v, kStorageClassInput});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoLocation, loc});
        in_vars.push_back(v);
    }
    if (with_motion) {
        for (u32 loc : {30u, 31u}) {
            const u32 v = b.NewId();
            SpvBuilder::Emit(b.types, kOpVariable, {in_vec4_ptr, v, kStorageClassInput});
            SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoLocation, loc});
            in_vars.push_back(v);
        }
    }
    std::vector<u32> out_vars;
    for (u32 i = 0; i < 6u; ++i) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {out_vec4_ptr, v, kStorageClassOutput});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoLocation, i});
        out_vars.push_back(v);
    }
    u32 out_mv = 0u;
    if (with_motion) {
        out_mv = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {out_uvec2_ptr, out_mv, kStorageClassOutput});
        SpvBuilder::Emit(b.decos, kOpDecorate, {out_mv, kDecoLocation, 7u});
        out_vars.push_back(out_mv);
    }

    u32 binding = base_binding;
    std::vector<u32> ssbo_vars;
    for (u32 i = 0; i < num_ssbos; ++i) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {ssbo_ptr_t, v, kStorageClassStorageBuffer});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoDescriptorSet, 0u});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoBinding, binding++});
        ssbo_vars.push_back(v);
    }
    std::vector<std::pair<u32, u32>> img_vars;
    for (u32 arrayed : img_arrayed) {
        const u32 v = b.NewId();
        const u32 ptr_t = arrayed ? img2da_ptr_t : img2d_ptr_t;
        const u32 ty = arrayed ? img2da_t : img2d_t;
        SpvBuilder::Emit(b.types, kOpVariable, {ptr_t, v, kStorageClassUniformConstant});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoDescriptorSet, 0u});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoBinding, binding++});
        img_vars.push_back({v, ty});
    }
    std::vector<u32> smp_vars;
    for (u32 i = 0; i < num_samplers; ++i) {
        const u32 v = b.NewId();
        SpvBuilder::Emit(b.types, kOpVariable, {smp_ptr_t, v, kStorageClassUniformConstant});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoDescriptorSet, 0u});
        SpvBuilder::Emit(b.decos, kOpDecorate, {v, kDecoBinding, binding++});
        smp_vars.push_back(v);
    }

    {
        std::vector<u32> ep;
        const std::string name = "main";
        const size_t str_words = (name.size() + 1u + 3u) / 4u;
        const size_t wc = 3u + str_words + in_vars.size() + out_vars.size();
        ep.push_back((static_cast<u32>(wc) << 16) | kOpEntryPoint);
        ep.push_back(kExecModelFragment);
        ep.push_back(main_fn);
        const size_t base = ep.size();
        ep.resize(base + str_words, 0u);
        std::memcpy(ep.data() + base, name.c_str(), name.size() + 1u);
        ep.insert(ep.end(), in_vars.begin(), in_vars.end());
        ep.insert(ep.end(), out_vars.begin(), out_vars.end());
        b.entry.insert(b.entry.end(), ep.begin(), ep.end());
    }

    const u32 lbl = b.NewId();
    SpvBuilder::Emit(b.body, kOpFunction, {void_t, main_fn, 0u, fn_t});
    SpvBuilder::Emit(b.body, kOpLabel, {lbl});
    u32 last_in = 0u;
    for (u32 v : in_vars) {
        last_in = b.NewId();
        SpvBuilder::Emit(b.body, kOpLoad, {vec4_t, last_in, v});
    }
    for (u32 v : ssbo_vars) {
        const u32 ac = b.NewId();
        const u32 ld = b.NewId();
        SpvBuilder::Emit(b.body, kOpAccessChain, {ssbo_u32_ptr_t, ac, v, c0, c0});
        SpvBuilder::Emit(b.body, kOpLoad, {u32_t, ld, ac});
    }
    for (auto [v, ty] : img_vars) {
        const u32 ld = b.NewId();
        SpvBuilder::Emit(b.body, kOpLoad, {ty, ld, v});
    }
    for (u32 v : smp_vars) {
        const u32 ld = b.NewId();
        SpvBuilder::Emit(b.body, kOpLoad, {smp_t, ld, v});
    }
    for (u32 i = 0; i < 6u; ++i) {
        SpvBuilder::Emit(b.body, kOpStore, {out_vars[i], last_in});
    }
    if (out_mv != 0u) {
        const u32 dummy_uvec2 = b.NewId();
        SpvBuilder::Emit(b.body, 80u /* OpCompositeConstruct */, {uvec2_t, dummy_uvec2, c0, c0});
        SpvBuilder::Emit(b.body, kOpStore, {out_mv, dummy_uvec2});
    }
    SpvBuilder::Emit(b.body, kOpReturn, {});
    SpvBuilder::Emit(b.body, kOpFunctionEnd, {});
    return b.Finish();
}

/// Checks that `spv` contains the specialized `OpConstant %u32 <expected_val>` at the exact
/// result ID where the native template had `OpSpecConstant` (SpecId 0), and that binding 0 was
/// rebased to `expected_binding0`.
void VerifySpecializedVs(const std::vector<u32>& spv, u32 expected_slot, u32 expected_binding0) {
    assert(Shader::Backend::SPIRV::IsNativeShaderSpirv(spv));
    bool found_binding0 = false;
    bool found_spec_id0 = false;
    bool found_const_slot = false;
    std::vector<u8> is_u32_t(spv[3], 0u);
    for (size_t pos = 5; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        assert(wc > 0 && pos + wc <= spv.size());
        if (op == kOpFunction) {
            break;
        }
        if (op == kOpDecorate && wc == 4u) {
            if (spv[pos + 2] == 1u /* SpecId */ && spv[pos + 3] == 0u) {
                found_spec_id0 = true;
            }
            if (spv[pos + 2] == kDecoBinding && spv[pos + 3] == expected_binding0) {
                found_binding0 = true;
            }
        } else if (op == kOpTypeInt && wc == 4u && spv[pos + 1] < spv[3] && spv[pos + 2] == 32u) {
            is_u32_t[spv[pos + 1]] = 1u;
        } else if (op == kOpConstant && wc == 4u && spv[pos + 1] < spv[3] &&
                   is_u32_t[spv[pos + 1]] && spv[pos + 3] == expected_slot) {
            found_const_slot = true;
        }
        pos += wc;
    }
    assert(!found_spec_id0);
    assert(found_binding0);
    assert(found_const_slot);
}

} // namespace

int main(int argc, char** argv) {
    using namespace Shader::Backend::SPIRV;
    const std::string dump_dir = (argc >= 3 && std::strcmp(argv[1], "--dump-motion-spv") == 0)
                                     ? std::string(argv[2])
                                     : std::string{};

    // 1. Scaleform 2404 VS (Issue #18 root cause): AMD (no buf{N}_off, only ssbo_{N+1}) & NVIDIA.
    for (const bool emit_buf_off : {false, true}) {
        for (const u32 slot : {0u, 3u}) {
            const auto ref = BuildSyntheticVs({
                .num_inputs = 2u,
                .num_outputs = 4u,
                .base_binding = slot + 2u,
                .buf_slots = {slot},
                .emit_buf_off_names = emit_buf_off,
                .duplicate_ssbo_alias = true,
            });
            assert(!IsNativeShaderSpirv(ref));
            std::vector<u32> out;
            const bool replaced = TryReplaceWithNativeShader(0x0000000024042a9bull, ref, out);
            assert(replaced);
            VerifySpecializedVs(out, slot, slot + 2u);
        }
    }

    // 2. LightTileBatcher 8747a367 VS: AMD & NVIDIA, slots 0 and 2.
    for (const bool emit_buf_off : {false, true}) {
        for (const u32 slot : {0u, 2u}) {
            const auto ref = BuildSyntheticVs({
                .num_inputs = 2u,
                .num_outputs = 2u,
                .base_binding = slot,
                .buf_slots = {slot},
                .emit_buf_off_names = emit_buf_off,
            });
            std::vector<u32> out;
            assert(TryReplaceWithNativeShader(0x000000008747a367ull, ref, out));
            VerifySpecializedVs(out, slot, slot);
        }
    }

    // 3. 4-buffer FLVER G-Buffer skinned VS (3deaa573) on AMD with aliased ssbo_6 (slots 5..8).
    {
        const auto ref = BuildSyntheticVs({
            .num_inputs = 7u,
            .num_outputs = 5u,
            .base_binding = 12u,
            .buf_slots = {5u, 6u, 7u, 8u},
            .emit_buf_off_names = false,
            .duplicate_ssbo_alias = true,
        });
        std::vector<u32> out;
        assert(TryReplaceWithNativeShader(0x000000003deaa573ull, ref, out));
        VerifySpecializedVs(out, 5u, 12u);
    }

    // 4. 5-buffer FLVER foliage dual-skin4 VS (b10c4f55) on AMD (slots 5..9).
    {
        const auto ref = BuildSyntheticVs({
            .num_inputs = 7u,
            .num_outputs = 5u,
            .base_binding = 10u,
            .buf_slots = {5u, 6u, 7u, 8u, 9u},
            .emit_buf_off_names = false,
            .duplicate_ssbo_alias = true,
        });
        std::vector<u32> out;
        assert(TryReplaceWithNativeShader(0x00000000b10c4f55ull, ref, out));
        VerifySpecializedVs(out, 5u, 10u);
    }

    // 5. Rejections: non-consecutive slots, clip_disable (xoffset), ud_regs0, invalid ssbo_0.
    {
        std::vector<u32> out;
        const auto gap_ref = BuildSyntheticVs({
            .num_inputs = 7u,
            .num_outputs = 5u,
            .buf_slots = {5u, 6u, 8u, 9u},
            .emit_buf_off_names = false,
        });
        assert(!TryReplaceWithNativeShader(0x000000003deaa573ull, gap_ref, out));

        const auto clip_ref = BuildSyntheticVs({
            .num_inputs = 2u,
            .num_outputs = 4u,
            .buf_slots = {0u},
            .emit_buf_off_names = false,
            .push_member_access = 0u, // xoffset
        });
        assert(!TryReplaceWithNativeShader(0x0000000024042a9bull, clip_ref, out));

        const auto ud_ref = BuildSyntheticVs({
            .num_inputs = 2u,
            .num_outputs = 4u,
            .buf_slots = {0u},
            .emit_buf_off_names = false,
            .push_member_access = 4u, // ud_regs0
        });
        assert(!TryReplaceWithNativeShader(0x0000000024042a9bull, ud_ref, out));

        const auto bad0_ref = BuildSyntheticVs({
            .num_inputs = 2u,
            .num_outputs = 4u,
            .buf_slots = {0u},
            .emit_buf_off_names = false,
            .emit_invalid_ssbo0 = true,
        });
        assert(!TryReplaceWithNativeShader(0x0000000024042a9bull, bad0_ref, out));
    }

    // 6. Full OptimizeSPIRV (TryReplaceWithNativeShader + spirv-opt) preserves native SPIR-V tag.
    {
        auto spv = BuildSyntheticVs({
            .num_inputs = 2u,
            .num_outputs = 4u,
            .base_binding = 1u,
            .buf_slots = {1u},
            .emit_buf_off_names = false,
        });
        assert(!IsNativeShaderSpirv(spv));
        const bool opt_ok = OptimizeSPIRV(spv, 0x0000000024042a9bull);
        assert(opt_ok);
        assert(IsNativeShaderSpirv(spv));
    }

    // 7. ExplicitInterpAMD fragment guard: smooth matches ps_f7229091, ExplicitInterpAMD rejects.
    {
        std::vector<u32> out;
        const auto smooth_fs = BuildSyntheticFsF7229091(/*with_explicit_interp_amd=*/false);
        assert(TryReplaceWithNativeShader(0x00000000f7229091ull, smooth_fs, out));
        assert(IsNativeShaderSpirv(out));

        out.clear();
        const auto amd_pv_fs = BuildSyntheticFsF7229091(/*with_explicit_interp_amd=*/true);
        assert(!TryReplaceWithNativeShader(0x00000000f7229091ull, amd_pv_fs, out));
    }

    // 8. Native shader module tracking (including handle recycling to non-native).
    {
        constexpr u64 kHandle = 0x123456789ABCULL;
        assert(!IsNativeShaderModule(0ull));
        assert(!IsNativeShaderModule(kHandle));
        NoteNativeShaderModule(kHandle, true);
        assert(IsNativeShaderModule(kHandle));
        NoteNativeShaderModule(kHandle, false);
        assert(!IsNativeShaderModule(kHandle));
    }

    // 9. DynamicState::Invalidate() must re-emit all 5 stencil commands (Enable, Op, Ref,
    // WriteMask, CompareMask) when stencil_test turns back on with IDENTICAL values to before
    // an internal graphics pipeline bind (NativePostFx::Execute / ExecuteHalfResSsgi) even
    // across an intervening stencil_test=false draw (refs #18).
    {
        Vulkan::DynamicState ds;
        ds.Invalidate();
        const Vulkan::StencilOps equal_ops{
            .fail_op = vk::StencilOp::eKeep,
            .pass_op = vk::StencilOp::eKeep,
            .depth_fail_op = vk::StencilOp::eKeep,
            .compare_op = vk::CompareOp::eEqual,
        };
        ds.SetStencilTestEnabled(true);
        ds.SetStencilOps(equal_ops, equal_ops);
        ds.SetStencilReferences(1u, 1u);
        ds.SetStencilWriteMasks(0xFFu, 0xFFu);
        ds.SetStencilCompareMasks(0xFFu, 0xFFu);
        u32 emitted = 0u;
        ds.CommitWith(true, true, true, true, [&](auto&&) { ++emitted; });
        assert(emitted >= 5u);
        assert(!ds.AnyDirty());

        // Identical draw without Invalidate emits nothing.
        emitted = 0u;
        ds.CommitWith(true, true, true, true, [&](auto&&) { ++emitted; });
        assert(emitted == 0u);

        // Internal graphics pipeline bind (e.g. NativePostFx Tonemap) invalidates dynamic state.
        ds.Invalidate();

        // Intervening non-stenciled UI draw commits non-deferred states and keeps StencilParameters
        // deferred.
        ds.SetStencilTestEnabled(false);
        emitted = 0u;
        ds.CommitWith(true, true, true, true, [&](auto&&) { ++emitted; });
        assert(emitted > 0u);

        // Subsequent Scaleform stenciled draw with the EXACT same ops/ref/masks as pre-PostFX
        // must re-emit all 5 stencil dynamic state commands (Enable + Op + Ref + Write + Compare).
        ds.SetStencilTestEnabled(true);
        ds.SetStencilOps(equal_ops, equal_ops);
        ds.SetStencilReferences(1u, 1u);
        ds.SetStencilWriteMasks(0xFFu, 0xFFu);
        ds.SetStencilCompareMasks(0xFFu, 0xFFu);
        emitted = 0u;
        ds.CommitWith(true, true, true, true, [&](auto&&) { ++emitted; });
        assert(emitted == 5u);
        assert(!ds.AnyDirty());
    }

    // 10. Issue #55: Native GLSL G-Buffer & Foliage fragment shaders stay native when
    // Character Motion Vectors (`fs.motion_vectors`, Loc 30/31 + Out Loc 7 RG32UI) is enabled.
    {
        struct MotionCase {
            u64 hash;
            const char* name;
            std::vector<u32> in_locs;
            u32 num_ssbos;
            std::vector<u32> img_arrayed;
            u32 num_samplers;
            u32 base_binding;
        };
        const std::vector<MotionCase> cases = {
            {0x0000000050287a64ull, "ps_50287a64_motion", {0, 1, 2, 3, 4}, 7u, {0, 0, 0, 0, 0, 0, 1, 1, 0}, 4u, 2u},
            {0x00000000bb10e440ull, "ps_bb10e440_motion", {0, 1, 2, 3, 4}, 7u, {0, 0, 0, 0, 0, 0}, 4u, 3u},
            {0x000000008aba0ecdull, "ps_8aba0ecd_motion", {0, 1, 2, 3, 4, 5}, 7u, {0, 0, 0, 0, 0, 0, 0, 0}, 5u, 0u},
            {0x000000009e3394c8ull, "ps_9e3394c8_motion", {0, 1, 2, 3, 4}, 6u, {0, 0, 0, 1, 1, 0}, 4u, 1u},
            {0x0000000052738b8aull, "ps_52738b8a_motion", {0, 1, 2, 4, 5, 6, 7, 8}, 7u, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0}, 4u, 0u},
            {0x00000000dbb222ebull, "ps_dbb222eb_motion", {0, 1, 2, 3, 4, 5, 6}, 7u, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 5u, 0u},
            {0x0000000070bb42afull, "ps_70bb42af_motion", {0, 1, 2, 3, 4}, 5u, {0, 0, 0, 0, 0, 0, 0, 1, 1}, 4u, 0u},
        };
        if (!dump_dir.empty()) {
            std::filesystem::create_directories(dump_dir);
        }
        for (const auto& tc : cases) {
            const auto ref = BuildSyntheticMotionFs(tc.in_locs, tc.num_ssbos, tc.img_arrayed,
                                                    tc.num_samplers, tc.base_binding, true);
            std::vector<u32> out;
            assert(TryReplaceWithNativeShader(tc.hash, ref, out));
            assert(IsNativeShaderSpirv(out));

            // Verify Location 30, 31, 7 and PackHalf2x16(58) were injected cleanly.
            bool has_loc30 = false, has_loc31 = false, has_loc7 = false, has_pack_half = false;
            for (size_t pos = 5; pos < out.size();) {
                const u32 wc = out[pos] >> 16;
                const u32 op = out[pos] & 0xFFFFu;
                assert(wc > 0 && pos + wc <= out.size());
                if (op == kOpDecorate && wc == 4u && out[pos + 2] == kDecoLocation) {
                    if (out[pos + 3] == 30u) has_loc30 = true;
                    if (out[pos + 3] == 31u) has_loc31 = true;
                    if (out[pos + 3] == 7u) has_loc7 = true;
                } else if (op == 12u /* OpExtInst */ && wc >= 6u && out[pos + 4] == 58u) {
                    has_pack_half = true;
                }
                pos += wc;
            }
            assert(has_loc30 && has_loc31 && has_loc7 && has_pack_half);

            if (!dump_dir.empty()) {
                std::ofstream f(std::filesystem::path(dump_dir) / (std::string(tc.name) + ".spv"),
                                std::ios::binary);
                f.write(reinterpret_cast<const char*>(out.data()), out.size() * sizeof(u32));
                assert(bool(f));
            }

            // Full OptimizeSPIRV pipeline must preserve native tag and succeed.
            auto opt_spv = ref;
            assert(OptimizeSPIRV(opt_spv, tc.hash));
            assert(IsNativeShaderSpirv(opt_spv));
            if (!dump_dir.empty()) {
                std::ofstream f(
                    std::filesystem::path(dump_dir) / (std::string(tc.name) + ".opt.spv"),
                    std::ios::binary);
                f.write(reinterpret_cast<const char*>(opt_spv.data()), opt_spv.size() * sizeof(u32));
                assert(bool(f));
            }
        }
    }

    // 11. Issue #101: Native Scaleform VS (`vs_24042a9b`) must decode 14-bit lim_y (`65532u`)
    // and full_band bit 1 (`-0.95` vs `-0.30`) matching `EmitUiEdgeStretch`, with zero stale
    // 15-bit `65534u` constant.
    {
        const auto ref = BuildSyntheticVs({
            .num_inputs = 2u,
            .num_outputs = 4u,
            .base_binding = 0u,
            .buf_slots = {0u},
            .emit_buf_off_names = false,
        });
        std::vector<u32> out;
        assert(TryReplaceWithNativeShader(0x0000000024042a9bull, ref, out));
        assert(IsNativeShaderSpirv(out));
        bool has_65532 = false;
        bool has_65534 = false;
        bool has_neg095 = false;
        const u32 neg095_bits = [] {
            float f = -0.95f;
            u32 b = 0u;
            std::memcpy(&b, &f, sizeof(b));
            return b;
        }();
        for (size_t pos = 5; pos < out.size();) {
            const u32 wc = out[pos] >> 16;
            const u32 op = out[pos] & 0xFFFFu;
            assert(wc > 0 && pos + wc <= out.size());
            if (op == kOpConstant && wc == 4u) {
                if (out[pos + 3] == 65532u) has_65532 = true;
                if (out[pos + 3] == 65534u) has_65534 = true;
                if (out[pos + 3] == neg095_bits) has_neg095 = true;
            }
            pos += wc;
        }
        assert(has_65532 && !has_65534 && has_neg095);
    }

    std::printf("native-shaders-amd-test: PASS\n");
    return 0;
}
