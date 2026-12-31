// SPDX-License-Identifier: GPL-2.0-or-later
// Full-game multi-threaded Vulkan shader & PSO pre-baker ("0% -> 100%").
// Parses all 7 Dantelion2 .shaderbnd.dcx archives directly from dvdroot_ps4/shader/,
// reconstructs exact Gnm stage registers, PSSL resource types, EUD tables, and GCN fetch shaders,
// compiles all unique CS/PS/VS programs to optimized SPIR-V + VkShaderModule, and pre-warms
// Compute + paired Graphics pipelines into the persistent driver VkPipelineCache.

#include "render/pipeline_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zlib.h>

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/signals.h"
#include "gcn/regs_shader.h"
#include "gcn/sharps.h"
#include "render/blob_store.h"
#include "render/direct_shaders.h"
#include "render/pipeline_store.h"
#include "render/recipe_catalog.h"
#include "render/scheduler.h"
#include "shader/backend/spirv/native_shaders.h"
#include "shader/backend/spirv/spirv_opt.h"
#include "shader/frontend/fetch_shader.h"
#include "shim/bbport_crash_blackbox.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

namespace {

bool InflateZlibStream(const u8* src, size_t src_len, size_t expected_uncomp,
                       std::vector<u8>& out) {
    out.resize(expected_uncomp > 0 ? expected_uncomp : (src_len * 4 + 4096));
    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(src_len);
    if (inflateInit(&zs) != Z_OK) {
        return false;
    }
    int ret = Z_OK;
    size_t total = 0;
    while (ret == Z_OK) {
        if (total == out.size()) {
            out.resize(out.size() * 2 + 65536);
        }
        zs.next_out = reinterpret_cast<Bytef*>(out.data() + total);
        zs.avail_out = static_cast<uInt>(out.size() - total);
        ret = inflate(&zs, Z_NO_FLUSH);
        total = zs.total_out;
    }
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) {
        return false;
    }
    out.resize(total);
    return true;
}

u32 ReadBe32(const u8* p) noexcept {
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]);
}

template <typename T>
T ReadLe(const u8* p) noexcept {
    T val{};
    std::memcpy(&val, p, sizeof(T));
    return val;
}

bool LoadDcxFile(const std::filesystem::path& path, std::vector<u8>& out_bnd) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return false;
    }
    const auto fsize = f.tellg();
    if (fsize <= 64) {
        return false;
    }
    std::vector<u8> raw(static_cast<size_t>(fsize));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(raw.data()), fsize)) {
        return false;
    }
    if (std::memcmp(raw.data(), "BND4", 4) == 0) {
        out_bnd = std::move(raw);
        return true;
    }
    if (std::memcmp(raw.data(), "DCX\0", 4) != 0) {
        return false;
    }
    const u32 uncomp_size = ReadBe32(raw.data() + 0x1C);
    static constexpr size_t kCandidateOffsets[] = {0x4C, 0x50, 0x48, 0x2C};
    for (size_t off : kCandidateOffsets) {
        if (off < raw.size() &&
            InflateZlibStream(raw.data() + off, raw.size() - off, uncomp_size, out_bnd) &&
            out_bnd.size() >= 64 && std::memcmp(out_bnd.data(), "BND4", 4) == 0) {
            return true;
        }
    }
    for (size_t off = 0x20; off < std::min<size_t>(raw.size(), 0x90); ++off) {
        if (raw[off] == 0x78 &&
            InflateZlibStream(raw.data() + off, raw.size() - off, uncomp_size, out_bnd) &&
            out_bnd.size() >= 64 && std::memcmp(out_bnd.data(), "BND4", 4) == 0) {
            return true;
        }
    }
    return false;
}

struct BndShaderEntry {
    std::string bundle;
    std::string name;
    std::string stem;
    std::string ext;
    std::vector<u8> bytes;
};

bool ParseBnd4Entries(const std::string& bundle_name, const std::vector<u8>& bnd,
                      std::vector<BndShaderEntry>& out_entries) {
    if (bnd.size() < 0x40 || std::memcmp(bnd.data(), "BND4", 4) != 0) {
        return false;
    }
    const u32 count = ReadLe<u32>(bnd.data() + 0x0C);
    const u64 entry_size = ReadLe<u64>(bnd.data() + 0x20);
    const bool is_unicode = bnd[0x30] != 0;
    if (entry_size < 24 || 0x40ULL + u64(count) * entry_size > bnd.size()) {
        return false;
    }
    for (u32 i = 0; i < count; ++i) {
        const u8* e = bnd.data() + 0x40 + size_t(i) * size_t(entry_size);
        const u64 comp_size = ReadLe<u64>(e + 0x08);
        u64 uncomp_size = comp_size;
        u32 data_off = 0;
        u32 name_off = 0;
        if (entry_size >= 36) {
            uncomp_size = ReadLe<u64>(e + 0x10);
            data_off = ReadLe<u32>(e + 0x18);
            name_off = ReadLe<u32>(e + 0x20);
        } else {
            data_off = ReadLe<u32>(e + 0x18);
            name_off = entry_size >= 32 ? ReadLe<u32>(e + 0x1C) : 0u;
        }
        if (u64(data_off) + comp_size > bnd.size() || comp_size == 0) {
            continue;
        }
        std::string name;
        if (name_off > 0 && name_off < bnd.size()) {
            if (is_unicode) {
                for (size_t p = name_off; p + 1 < bnd.size(); p += 2) {
                    const u16 ch = ReadLe<u16>(bnd.data() + p);
                    if (ch == 0) {
                        break;
                    }
                    name.push_back(ch < 128 ? static_cast<char>(ch) : '_');
                }
            } else {
                for (size_t p = name_off; p < bnd.size() && bnd[p] != 0; ++p) {
                    name.push_back(static_cast<char>(bnd[p]));
                }
            }
        }
        std::vector<u8> payload;
        const u8* src = bnd.data() + data_off;
        if (comp_size >= 2 && src[0] == 0x78 &&
            (src[1] == 0x9C || src[1] == 0xDA || src[1] == 0x01 || src[1] == 0x5E)) {
            if (!InflateZlibStream(src, static_cast<size_t>(comp_size),
                                   static_cast<size_t>(uncomp_size), payload)) {
                payload.assign(src, src + comp_size);
            }
        } else {
            payload.assign(src, src + comp_size);
        }

        const size_t dot = name.find_last_of('.');
        std::string stem = dot != std::string::npos ? name.substr(0, dot) : name;
        std::string ext = dot != std::string::npos ? name.substr(dot) : "";
        for (char& c : ext) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        out_entries.push_back(BndShaderEntry{
            .bundle = bundle_name,
            .name = std::move(name),
            .stem = bundle_name + ":" + stem,
            .ext = std::move(ext),
            .bytes = std::move(payload),
        });
    }
    return true;
}

struct ParsedOrbShader {
    struct InputSlot {
        u8 usage_type;
        u8 api_slot;
        u8 start_reg;
        u8 flags;
    };
    struct VtxInputSem {
        u8 semantic;
        u8 vgpr;
        u8 num_elems;
    };
    struct VtxExportSem {
        u8 semantic;
        u8 out_index;
    };
    struct PsInputSem {
        u8 semantic;
        u8 flags;
    };
    struct PsslResInfo {
        u8 cat = 0xFF;
        u8 pssl_type = 0;
        u32 stride = 0;
    };

    std::string bundle;
    std::string name;
    std::string stem;
    u8 container_stage = 0; // 1=VS, 2=PS, 4=CS
    u64 hash = 0;
    std::vector<u32> code;
    u32 rsrc1 = 0;
    u32 rsrc2 = 0;
    // Stage-specific register words from Shdr body
    u32 vs_out_cntl = 0;
    u32 ps_z_fmt = 0;
    u32 ps_col_fmt = 0;
    u32 ps_input_ena = 0;
    u32 ps_input_addr = 0;
    u32 ps_in_control = 0;
    u32 ps_baryc_cntl = 0;
    u32 ps_db_shader_cntl = 0;
    u32 ps_cb_shader_mask = 0;
    std::array<u32, 3> cs_threads{1, 1, 1};

    std::vector<InputSlot> slots;
    std::vector<VtxInputSem> vs_inputs;
    std::vector<VtxExportSem> vs_exports;
    std::vector<PsInputSem> ps_inputs;
    std::unordered_map<u32, PsslResInfo> srv_by_slot;
    std::unordered_map<u32, PsslResInfo> uav_by_slot;
};

bool ParseOrbContainer(const BndShaderEntry& entry, ParsedOrbShader& out) {
    const auto& raw = entry.bytes;
    if (raw.size() < 0x60 || std::memcmp(raw.data() + 0x24, "Shdr\x07", 5) != 0) {
        return false;
    }
    // Skip .dpo domain shaders (both .vpo and .dpo use Shdr stage_type == 1).
    if (entry.ext == ".dpo" || entry.ext == ".gpo" || entry.ext == ".hpo") {
        return false;
    }
    const size_t shdr = 0x24;
    const u8 stype = raw[shdr + 8];
    if (stype != 1 && stype != 2 && stype != 4) {
        return false; // Only VS (1), PS (2), CS (4)
    }

    const size_t common = shdr + 0x10;
    const u8 num_slots = raw[common + 3];
    const u32 shdr_off = ReadLe<u32>(raw.data() + common + 8);
    const size_t ucode = common + shdr_off;
    if (ucode + 16 > raw.size()) {
        return false;
    }
    const u32* code_ptr = reinterpret_cast<const u32*>(raw.data() + ucode);
    if (code_ptr[0] != 0xBEEB03FFu) {
        return false;
    }
    const size_t orb_off = ucode + size_t(code_ptr[1] + 1u) * 8u;
    if (orb_off + sizeof(Gcn::BinaryInfo) > raw.size()) {
        return false;
    }
    const auto* bin_info = reinterpret_cast<const Gcn::BinaryInfo*>(raw.data() + orb_off);
    if (!bin_info->Valid() || bin_info->length == 0 || ucode + bin_info->length > raw.size()) {
        return false;
    }

    out.bundle = entry.bundle;
    out.name = entry.name;
    out.stem = entry.stem;
    out.container_stage = stype;
    out.hash = bin_info->shader_hash;
    out.code.assign(code_ptr, code_ptr + (bin_info->length / sizeof(u32)));

    const size_t body = common + 0x10;
    out.rsrc1 = ReadLe<u32>(raw.data() + body + 0x00);
    out.rsrc2 = ReadLe<u32>(raw.data() + body + 0x04);

    size_t slot_off = 0;
    u8 num_vs_in = 0, num_vs_exp = 0, num_ps_in = 0;
    if (stype == 1) { // VS
        if (body + 0x18 > ucode) {
            return false;
        }
        out.vs_out_cntl = ReadLe<u32>(raw.data() + body + 0x10);
        num_vs_in = raw[body + 0x14];
        num_vs_exp = raw[body + 0x15];
        slot_off = body + 0x18;
    } else if (stype == 2) { // PS
        if (body + 0x2C > ucode) {
            return false;
        }
        out.ps_z_fmt = ReadLe<u32>(raw.data() + body + 0x08);
        out.ps_col_fmt = ReadLe<u32>(raw.data() + body + 0x0C);
        out.ps_input_ena = ReadLe<u32>(raw.data() + body + 0x10);
        out.ps_input_addr = ReadLe<u32>(raw.data() + body + 0x14);
        out.ps_in_control = ReadLe<u32>(raw.data() + body + 0x18);
        out.ps_baryc_cntl = ReadLe<u32>(raw.data() + body + 0x1C);
        out.ps_db_shader_cntl = ReadLe<u32>(raw.data() + body + 0x20);
        out.ps_cb_shader_mask = ReadLe<u32>(raw.data() + body + 0x24);
        num_ps_in = raw[body + 0x28];
        slot_off = body + 0x2C;
    } else if (stype == 4) { // CS
        if (body + 0x18 > ucode) {
            return false;
        }
        out.cs_threads[0] = std::max<u32>(1u, ReadLe<u32>(raw.data() + body + 0x08) & 0xFFFFu);
        out.cs_threads[1] = std::max<u32>(1u, ReadLe<u32>(raw.data() + body + 0x0C) & 0xFFFFu);
        out.cs_threads[2] = std::max<u32>(1u, ReadLe<u32>(raw.data() + body + 0x10) & 0xFFFFu);
        slot_off = body + 0x18;
    }

    if (slot_off + size_t(num_slots) * 4u > ucode) {
        return false;
    }
    out.slots.reserve(num_slots);
    for (u8 s = 0; s < num_slots; ++s) {
        const u8* sp = raw.data() + slot_off + size_t(s) * 4u;
        out.slots.push_back({sp[0], sp[1], sp[2], sp[3]});
    }
    size_t cur = slot_off + size_t(num_slots) * 4u;
    if (stype == 1) {
        for (u8 k = 0; k < num_vs_in && cur + 4 <= ucode; ++k, cur += 4) {
            out.vs_inputs.push_back({raw[cur], raw[cur + 1], raw[cur + 2]});
        }
        for (u8 k = 0; k < num_vs_exp && cur + 2 <= ucode; ++k, cur += 2) {
            out.vs_exports.push_back({raw[cur], raw[cur + 1]});
        }
    } else if (stype == 2) {
        for (u8 k = 0; k < num_ps_in && cur + 2 <= ucode; ++k, cur += 2) {
            out.ps_inputs.push_back({raw[cur], raw[cur + 1]});
        }
    }

    // Parse PSSL resource reflection table after OrbShdr to get exact T# image dimensions (Cube/3D/Array/MSAA).
    const u32 pssl_rel = ReadLe<u32>(raw.data() + 0x10);
    const size_t pssl_off = 0x24 + size_t(pssl_rel);
    if (pssl_rel > 0 && pssl_off + 0x1C <= raw.size()) {
        const u32 nres = ReadLe<u32>(raw.data() + pssl_off);
        for (u32 r = 0; r < nres && r < 256; ++r) {
            const size_t ro = pssl_off + 0x1C + size_t(r) * 24u;
            if (ro + 24u > raw.size()) {
                break;
            }
            const u32 api_slot = ReadLe<u32>(raw.data() + ro + 0x00);
            const u32 btype = ReadLe<u32>(raw.data() + ro + 0x08);
            const u32 sz = ReadLe<u32>(raw.data() + ro + 0x0C);
            const u8 pssl_type = static_cast<u8>(btype & 0xFFu);
            const u8 cat = static_cast<u8>((btype >> 8) & 0xFFu);
            if (cat == 0x05 || cat == 0x01) {
                out.srv_by_slot[api_slot] = {cat, pssl_type, sz};
            } else if (cat == 0x00) {
                out.uav_by_slot[api_slot] = {cat, pssl_type, sz};
            }
        }
    }
    return true;
}

Gcn::Buffer MakeSyntheticBuffer(uintptr_t backing_addr, u32 stride) noexcept {
    Gcn::Buffer b{};
    b.base_address = static_cast<u64>(backing_addr) & ((1ULL << 40) - 1ULL);
    if (b.base_address == 0) {
        b.base_address = 0x100000ULL;
    }
    b.stride = stride & 0x3FFFu;
    b.num_records = stride == 0 ? 4096u : 1024u;
    b.dst_sel_x = u32(Gcn::CompSwizzle::Red);
    b.dst_sel_y = u32(Gcn::CompSwizzle::Green);
    b.dst_sel_z = u32(Gcn::CompSwizzle::Blue);
    b.dst_sel_w = u32(Gcn::CompSwizzle::Alpha);
    b.num_format = u32(Gcn::NumberFormat::Float);
    b.data_format = u32(Gcn::DataFormat::Format32_32_32_32);
    b.type = 0;
    return b;
}

Gcn::Image MakeSyntheticImage(uintptr_t /*valid_addr*/, Gcn::ImageType img_type,
                              bool is_storage) noexcept {
    Gcn::Image img{};
    // Use a deterministic non-zero base_address with bit 15 (Gcn::Sampler::force_unnormalized) and
    // bit 20 (Gcn::Sampler::force_degamma) cleared so seeding EUD with default_img never injects
    // ASLR-dependent sRGB Pow(..., 2.4) degamma ops into sampler slots during offline pre-baking.
    img.base_address = 0x2000ULL;
    img.data_format = u64(is_storage ? Gcn::DataFormat::Format32_32_32_32
                                     : Gcn::DataFormat::Format8_8_8_8);
    img.num_format = u64(is_storage ? Gcn::NumberFormat::Float : Gcn::NumberFormat::Unorm);
    // Keep width=height=pitch=0 so dword 2 & 4 bits 15/20 stay clear when EUD is seeded with
    // 8-dword default_img and a 4-dword sampler lives at any 4-dword offset (prevents bogus
    // force_unnormalized / force_degamma Pow(2.4) ops during offline base baking).
    img.width = 0;
    img.height = 0;
    img.dst_sel_x = u64(Gcn::CompSwizzle::Red);
    img.dst_sel_y = u64(Gcn::CompSwizzle::Green);
    img.dst_sel_z = u64(Gcn::CompSwizzle::Blue);
    img.dst_sel_w = u64(Gcn::CompSwizzle::Alpha);
    img.base_level = 0;
    img.last_level = img_type == Gcn::ImageType::Color2DMsaa ? 2 : 0;
    img.tiling_index = u64(Gcn::TileMode::Thin1DThin);
    img.type = u64(img_type);
    img.depth = (img_type == Gcn::ImageType::Color3D) ? 31
                : (img_type == Gcn::ImageType::Color2DArray) ? 3 : 0;
    img.pitch = 0;
    img.last_array = (img_type == Gcn::ImageType::Cube) ? 5
                     : (img_type == Gcn::ImageType::Color2DArray) ? 3 : 0;
    return img;
}

struct SyntheticStageEnv {
    alignas(64) std::array<u32, Gcn::NUM_USER_DATA> user_data{};
    alignas(64) std::array<u32, 512> eud{};
    alignas(64) std::array<u32, 256> vb_table{};
    alignas(64) std::array<u32, 512> res_table{};
    alignas(64) std::array<u32, 512> cb_table{};
    alignas(64) std::array<u32, 256> smp_table{};
    alignas(64) std::array<u32, 256> rw_table{};
    alignas(64) std::array<u32, 256> fetch_code{};
    alignas(64) std::array<u32, 256> dummy_mem{};

    void Build(const ParsedOrbShader& sh) {
        user_data.fill(0);
        smp_table.fill(0);
        dummy_mem.fill(0);
        const uintptr_t dummy_ptr = reinterpret_cast<uintptr_t>(dummy_mem.data());
        const Gcn::Buffer default_cb = MakeSyntheticBuffer(dummy_ptr, 16);
        const Gcn::Buffer default_vb = MakeSyntheticBuffer(dummy_ptr, 16);
        const Gcn::Image default_img =
            MakeSyntheticImage(dummy_ptr, Gcn::ImageType::Color2D, false);

        for (size_t i = 0; i + 4 <= vb_table.size(); i += 4) {
            std::memcpy(&vb_table[i], &default_vb, sizeof(default_vb));
        }
        for (size_t i = 0; i + 4 <= cb_table.size(); i += 4) {
            std::memcpy(&cb_table[i], &default_cb, sizeof(default_cb));
        }
        for (size_t i = 0; i + 8 <= res_table.size(); i += 8) {
            std::memcpy(&res_table[i], &default_img, sizeof(default_img));
        }
        for (size_t i = 0; i + 8 <= rw_table.size(); i += 8) {
            const Gcn::Image rw_img = MakeSyntheticImage(dummy_ptr, Gcn::ImageType::Color2D, true);
            std::memcpy(&rw_table[i], &rw_img, sizeof(rw_img));
        }
        // Seed EUD with valid 2D image descriptors so even unlisted slots decode cleanly.
        for (size_t i = 0; i + 8 <= eud.size(); i += 8) {
            std::memcpy(&eud[i], &default_img, sizeof(default_img));
        }

        const auto write_words = [&](u32 start_reg, const void* src, size_t dwords) {
            const auto* w = static_cast<const u32*>(src);
            if (start_reg < Gcn::NUM_USER_DATA) {
                const size_t n = std::min<size_t>(dwords, Gcn::NUM_USER_DATA - start_reg);
                std::memcpy(&user_data[start_reg], w, n * sizeof(u32));
            }
            if (start_reg + dwords <= eud.size()) {
                std::memcpy(&eud[start_reg], w, dwords * sizeof(u32));
            }
        };
        const auto write_ptr = [&](u32 start_reg, const void* target) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(target);
            const u32 pair[2] = {static_cast<u32>(p), static_cast<u32>(p >> 32)};
            write_words(start_reg, pair, 2);
        };

        u32 vb_sgpr = 2;
        bool has_vb_ptr = false;
        for (const auto& sl : sh.slots) {
            switch (sl.usage_type) {
            case 0x07: { // ImmGdsCounterRange (1 dword)
                const u32 zero = 0;
                write_words(sl.start_reg, &zero, 1);
                break;
            }
            case 0x12: // SubPtrFetchShader
                write_ptr(sl.start_reg, fetch_code.data());
                break;
            case 0x13: // PtrResourceTable (PS4 Gnm kShaderInputUsagePtrResourceTable)
            case 0x14: // PtrInternalResourceTable
                write_ptr(sl.start_reg, res_table.data());
                break;
            case 0x15: // PtrSamplerTable
                write_ptr(sl.start_reg, smp_table.data());
                break;
            case 0x16: // PtrConstBufferTable (PS4 Gnm kShaderInputUsagePtrConstBufferTable)
                write_ptr(sl.start_reg, cb_table.data());
                break;
            case 0x17: // PtrVertexBufferTable
                vb_sgpr = sl.start_reg;
                has_vb_ptr = true;
                write_ptr(sl.start_reg, vb_table.data());
                break;
            case 0x18: // PtrResourceTable / PtrSoBufferTable
                write_ptr(sl.start_reg, res_table.data());
                break;
            case 0x19: // PtrRwResourceTable / PtrConstBufferTable
                write_ptr(sl.start_reg, rw_table.data());
                break;
            case 0x1A: // PtrInternalGlobalTable / PtrRwResourceTable
                write_ptr(sl.start_reg, rw_table.data());
                break;
            case 0x1B: // PtrExtendedUserData
                write_ptr(sl.start_reg, eud.data());
                break;
            case 0x1D: // PtrSamplerTable
                write_ptr(sl.start_reg, smp_table.data());
                break;
            case 0x01: { // ImmSampler (4 dwords)
                const u32 smp[4] = {0, 0, 0, 0};
                write_words(sl.start_reg, smp, 4);
                break;
            }
            case 0x02: // ImmConstBuffer (4 dwords)
                write_words(sl.start_reg, &default_cb, 4);
                break;
            case 0x03: // ImmVertexBuffer (4 dwords)
                write_words(sl.start_reg, &default_vb, 4);
                break;
            case 0x00:   // ImmResource (SRV: 8-dword T# if flags&1 else 4-dword V#)
            case 0x04: { // ImmRwResource (UAV: 8-dword T# if flags&1 else 4-dword V#)
                const bool is_rw = (sl.usage_type == 0x04);
                const auto& map = is_rw ? sh.uav_by_slot : sh.srv_by_slot;
                const auto it = map.find(sl.api_slot);
                const u8 pssl_t = (it != map.end()) ? it->second.pssl_type : 0xFFu;
                const bool is_buf =
                    ((sl.flags & 1u) == 0u) ||
                    (it != map.end() &&
                     (it->second.cat == 0x01 || pssl_t == 0x00 ||
                      (pssl_t >= 0x12 && pssl_t <= 0x15)));
                if (is_buf) {
                    const u32 stride =
                        (it != map.end() && it->second.stride > 0) ? (it->second.stride * 4u) : 4u;
                    const Gcn::Buffer sb = MakeSyntheticBuffer(dummy_ptr, stride);
                    write_words(sl.start_reg, &sb, 4);
                } else {
                    Gcn::ImageType img_t = Gcn::ImageType::Color2D;
                    switch (pssl_t) {
                    case 0x01:
                        img_t = Gcn::ImageType::Color1D;
                        break;
                    case 0x03:
                    case 0x0F:
                        img_t = Gcn::ImageType::Color3D;
                        break;
                    case 0x04:
                        img_t = Gcn::ImageType::Cube;
                        break;
                    case 0x06:
                    case 0x07:
                        img_t = Gcn::ImageType::Color2DArray;
                        break;
                    case 0x08:
                    case 0x0A:
                    case 0x0B:
                        img_t = Gcn::ImageType::Color2DMsaa;
                        break;
                    default:
                        img_t = Gcn::ImageType::Color2D;
                        break;
                    }
                    const Gcn::Image im = MakeSyntheticImage(dummy_ptr, img_t, is_rw);
                    write_words(sl.start_reg, &im, 8);
                }
                break;
            }
            default:
                break;
            }
        }

        // Synthesize exact GCN FetchShader instructions for VS inputs.
        size_t pc = 0;
        if (sh.container_stage == 1) {
            if (!has_vb_ptr) {
                vb_sgpr = 2;
                write_ptr(vb_sgpr, vb_table.data());
            }
            const u32 dst_s = 12; // s[12:15] scratch V# inside fetch shader
            for (size_t k = 0; k < sh.vs_inputs.size() && pc + 6 < fetch_code.size(); ++k) {
                const auto& vin = sh.vs_inputs[k];
                const u32 elems = std::clamp<u32>(vin.num_elems, 1u, 4u);
                const u32 dfmt = (elems == 1)   ? u32(Gcn::DataFormat::Format32)
                                 : (elems == 2) ? u32(Gcn::DataFormat::Format32_32)
                                 : (elems == 3) ? u32(Gcn::DataFormat::Format32_32_32)
                                                : u32(Gcn::DataFormat::Format32_32_32_32);
                const u32 nfmt = u32(Gcn::NumberFormat::Float);
                const u32 dw_off = static_cast<u32>(k * 4u);
                // s_load_dwordx4 s[12:15], s[vb_sgpr:vb_sgpr+1], dw_off
                fetch_code[pc++] =
                    0xC0800100u | (dst_s << 15) | ((vb_sgpr / 2u) << 9) | (dw_off & 0xFFu);
                // s_waitcnt lgkmcnt(0)
                fetch_code[pc++] = 0xBF8C007Fu;
                // tbuffer_load_format_{x..xyzw} v[vgpr], v0, s[12:15], 0 idxen format:[dfmt, float]
                fetch_code[pc++] = (0x3Au << 26) | (nfmt << 23) | (dfmt << 19) |
                                   ((elems - 1u) << 16) | (1u << 13);
                fetch_code[pc++] = ((dst_s / 4u) << 16) | (u32(vin.vgpr) << 8) | 0u;
            }
            fetch_code[pc++] = 0xBF8C007Fu; // s_waitcnt 0
        }
        fetch_code[pc++] = 0xBE802000u; // s_setpc_b64 s[0:1]
    }

    void ApplyRecipeOverrides(const RecipeCatalog::StageRecipe& rec) {
        if (!rec.spec.fetch_shader_data) {
            return;
        }
        const uintptr_t dummy_ptr = reinterpret_cast<uintptr_t>(dummy_mem.data());
        const auto& attrs = rec.spec.fetch_shader_data->attributes;
        const uintptr_t vb_ptr = reinterpret_cast<uintptr_t>(vb_table.data());
        const u32 vb_pair[2] = {static_cast<u32>(vb_ptr), static_cast<u32>(vb_ptr >> 32)};
        for (size_t i = 0; i < attrs.size(); ++i) {
            const auto& attr = attrs[i];
            if (static_cast<size_t>(attr.sgpr_base) + 1 < Gcn::NUM_USER_DATA) {
                user_data[attr.sgpr_base] = vb_pair[0];
                user_data[attr.sgpr_base + 1] = vb_pair[1];
            }
            if (static_cast<size_t>(attr.dword_offset) + 4 <= vb_table.size()) {
                Gcn::Buffer vb = MakeSyntheticBuffer(dummy_ptr, 16);
                if (i < rec.spec.vs_attribs.size()) {
                    const auto& vsa = rec.spec.vs_attribs[i];
                    switch (vsa.num_class) {
                    case Gcn::NumberClass::Sint:
                        vb.num_format = u64(Gcn::NumberFormat::Sint);
                        break;
                    case Gcn::NumberClass::Uint:
                        vb.num_format = u64(Gcn::NumberFormat::Uint);
                        break;
                    default:
                        vb.num_format = u64(Gcn::NumberFormat::Float);
                        break;
                    }
                    vb.dst_sel_x = u64(vsa.dst_select.r);
                    vb.dst_sel_y = u64(vsa.dst_select.g);
                    vb.dst_sel_z = u64(vsa.dst_select.b);
                    vb.dst_sel_w = u64(vsa.dst_select.a);
                }
                std::memcpy(&vb_table[attr.dword_offset], &vb, sizeof(vb));
            }
        }
    }
};

struct ScopedRecipeReplay {
    explicit ScopedRecipeReplay(const RecipeCatalog::StageRecipe& rec,
                                const std::vector<u32>* flat_override = nullptr) noexcept {
        const auto* flat = (flat_override && !flat_override->empty())
                               ? flat_override
                               : (!rec.flattened_ud_buf.empty() ? &rec.flattened_ud_buf : nullptr);
        Shader::flat_buf_replay = flat;
        Shader::Gcn::fetch_shader_replay =
            rec.spec.fetch_shader_data ? &*rec.spec.fetch_shader_data : nullptr;
    }
    ~ScopedRecipeReplay() noexcept {
        Shader::flat_buf_replay = nullptr;
        Shader::Gcn::fetch_shader_replay = nullptr;
    }
};

template <typename T>
void WriteSharpToFlatBuf(std::vector<u32>& flat, const Shader::SharpFetch<T>& fetch, const T& val,
                         u32 num_dwords = Shader::SharpFetch<T>::N) noexcept {
    u32 dwords[8]{};
    std::memcpy(dwords, &val, sizeof(T));
    for (u32 k = 0; k < num_dwords; ++k) {
        if ((fetch.load_mask & (1u << k)) == 0) {
            continue;
        }
        const auto off = fetch.offsets[k];
        if (off != Shader::UNKNOWN_LOCATION && off < flat.size()) {
            flat[off] = dwords[k];
        }
    }
}

/// Reconciles `rec.flattened_ud_buf` with `rec.spec` using `template_info`'s exact `SharpFetch`
/// offsets. Older `BB_EXPORT_RECIPES=1` catalogs recorded `Program::info.flattened_ud_buf` from
/// perm 0 alongside perm >= 1's `StageSpecialization`, causing offline replay to reproduce perm 0's
/// V#/T#/S# descriptors (e.g. stride=0 instead of stride=16) and discard the perm as a duplicate.
std::vector<u32> BuildReconciledRecipeFlatBuf(const Shader::Info* template_info,
                                              const RecipeCatalog::StageRecipe& rec,
                                              uintptr_t dummy_ptr) {
    std::vector<u32> flat = rec.flattened_ud_buf;
    if (!template_info) {
        return flat;
    }
    const size_t min_dw = std::max<size_t>(16u, template_info->srt_info.flattened_bufsize_dw);
    if (flat.size() < min_dw) {
        flat.resize(min_dw, 0u);
    }

    u32 bnd = 0;
    const size_t nbuf = std::min(template_info->buffers.size(), rec.spec.buffers.size());
    for (size_t i = 0; i < nbuf; ++i, ++bnd) {
        const auto& desc = template_info->buffers[i];
        if (desc.IsSpecial()) {
            continue;
        }
        const bool want_bound =
            (bnd < Shader::StageSpecialization::MaxStageResources) && rec.spec.bitset[bnd];
        if (!want_bound) {
            if (desc.GetSharpDirect(flat.data(), 0)) {
                WriteSharpToFlatBuf(flat, desc.sharp_fetch, Gcn::Buffer::Null());
            }
            continue;
        }
        Gcn::Buffer b{};
        if (!desc.sharp_fetch.Fetch(flat.data(), &b) || !b.Valid() || !b) {
            b = MakeSyntheticBuffer(dummy_ptr, 0);
        }
        const auto& bs = rec.spec.buffers[i];
        b.type = 0;
        b.stride = bs.stride;
        b.swizzle_enable = bs.swizzle_enable;
        if (b.num_records == 0) {
            b.num_records = 1024u;
        }
        if (b.base_address == 0) {
            b.base_address = static_cast<u64>(dummy_ptr) & ((1ULL << 40) - 1ULL);
        }
        if (u64(b.GetSize()) >= Shader::PagedBufferMinSize) {
            b.num_records = 1024u;
        }
        if (bs.is_formatted) {
            b.data_format = bs.data_format;
            b.num_format = bs.num_format;
            b.dst_sel_x = u32(bs.dst_select.r);
            b.dst_sel_y = u32(bs.dst_select.g);
            b.dst_sel_z = u32(bs.dst_select.b);
            b.dst_sel_w = u32(bs.dst_select.a);
        }
        if (bs.swizzle_enable) {
            b.index_stride = bs.index_stride;
            b.element_size = bs.element_size;
        }
        WriteSharpToFlatBuf(flat, desc.sharp_fetch, b);
    }

    // Advance binding index past any extra buffer entries so images stay aligned with `bitset`.
    bnd = static_cast<u32>(template_info->buffers.size());
    const size_t nimg = std::min(template_info->images.size(), rec.spec.images.size());
    for (size_t i = 0; i < nimg; ++i, ++bnd) {
        const auto& desc = template_info->images[i];
        const bool want_bound =
            (bnd < Shader::StageSpecialization::MaxStageResources) && rec.spec.bitset[bnd];
        const u32 ndw = desc.is_r128 ? 4u : 8u;
        if (!want_bound) {
            if (desc.GetSharpDirect(flat.data())) {
                WriteSharpToFlatBuf(flat, desc.sharp_fetch, Gcn::Image::Null(desc.is_depth), ndw);
            }
            continue;
        }
        const auto& is = rec.spec.images[i];
        const auto desired_type = is.is_cube ? Gcn::ImageType::Cube : is.type;
        Gcn::Image im{};
        if (!desc.Fetch(flat.data(), &im) || !im.Valid() || !im) {
            im = MakeSyntheticImage(dummy_ptr, desired_type, is.is_storage);
        }
        im.type = u64(desired_type);
        if (im.base_address == 0) {
            im.base_address = 0x2000ULL;
        }
        if (desc.is_depth) {
            im.data_format = u64(Gcn::DataFormat::Format32);
            im.num_format = u64(Gcn::NumberFormat::Float);
        } else if (is.num_conversion != Gcn::NumberConversion::None) {
            switch (is.num_conversion) {
            case Gcn::NumberConversion::UintToUscaled:
                im.data_format = u64(Gcn::DataFormat::Format8_8_8_8);
                im.num_format = u64(Gcn::NumberFormat::Uscaled);
                break;
            case Gcn::NumberConversion::SintToSscaled:
                im.data_format = u64(Gcn::DataFormat::Format8_8_8_8);
                im.num_format = u64(Gcn::NumberFormat::Sscaled);
                break;
            case Gcn::NumberConversion::UnormToUbnorm:
                im.data_format = u64(Gcn::DataFormat::Format8_8_8_8);
                im.num_format = u64(Gcn::NumberFormat::Ubnorm);
                break;
            case Gcn::NumberConversion::Sint8ToSnormNz:
                im.data_format = u64(Gcn::DataFormat::Format8_8_8_8);
                im.num_format = u64(Gcn::NumberFormat::SnormNz);
                break;
            case Gcn::NumberConversion::Sint16ToSnormNz:
                im.data_format = u64(Gcn::DataFormat::Format16_16_16_16);
                im.num_format = u64(Gcn::NumberFormat::SnormNz);
                break;
            case Gcn::NumberConversion::Uint32ToUnorm:
                im.data_format = u64(Gcn::DataFormat::Format32_32_32_32);
                im.num_format = u64(Gcn::NumberFormat::Unorm);
                break;
            case Gcn::NumberConversion::SrgbToNorm:
                im.data_format = u64(Gcn::DataFormat::FormatBc6);
                im.num_format = u64(Gcn::NumberFormat::Srgb);
                break;
            default:
                break;
            }
        } else if (is.is_srgb) {
            im.data_format = u64(Gcn::DataFormat::Format8_8_8_8);
            im.num_format = u64(Gcn::NumberFormat::Srgb);
        } else if (is.is_integer) {
            im.data_format = u64(Gcn::DataFormat::Format32_32_32_32);
            im.num_format = u64(Gcn::NumberFormat::Uint);
        } else if (Gcn::IsInteger(im.GetNumberFmt()) ||
                   im.GetNumberFmt() == Gcn::NumberFormat::Srgb ||
                   im.GetNumberConversion() != is.num_conversion) {
            im.data_format = u64(is.is_storage ? Gcn::DataFormat::Format32_32_32_32
                                               : Gcn::DataFormat::Format8_8_8_8);
            im.num_format = u64(is.is_storage ? Gcn::NumberFormat::Float : Gcn::NumberFormat::Unorm);
        }
        if (is.is_storage) {
            im.dst_sel_x = u64(is.dst_select.r);
            im.dst_sel_y = u64(is.dst_select.g);
            im.dst_sel_z = u64(is.dst_select.b);
            im.dst_sel_w = u64(is.dst_select.a);
        }
        if (desc.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex &&
            is.num_bindings >= 1u) {
            im.base_level = 0;
            im.last_level = std::min<u64>(15u, is.num_bindings - 1u);
        }
        WriteSharpToFlatBuf(flat, desc.sharp_fetch, im, ndw);
    }

    const size_t nsmp = std::min(template_info->samplers.size(), rec.spec.samplers.size());
    for (size_t i = 0; i < nsmp; ++i) {
        const auto& desc = template_info->samplers[i];
        const auto& ss = rec.spec.samplers[i];
        Gcn::Sampler s{};
        desc.sharp_fetch.Fetch(flat.data(), &s);
        if (s.force_unnormalized != ss.force_unnormalized ||
            s.force_degamma != ss.force_degamma) {
            s.force_unnormalized = ss.force_unnormalized;
            s.force_degamma = ss.force_degamma;
            WriteSharpToFlatBuf(flat, desc.sharp_fetch, s);
        }
    }

    return flat;
}

/// Normalizes `rec.spec.runtime_info` back to pre-`InjectClipDistanceAttributes` `hw.fs.num_inputs`
/// ONLY when a legacy catalog recipe was captured by an older `perm 0` / async-worker path that
/// stored `num_inputs == hw_num_interp + 1`. Recipes captured from `perm >= 1` already store
/// pre-inject `hw_num_interp` — blindly decrementing them drops the last fragment input attribute
/// (`fs_in_attrN_p`) on every planar-reflection clip-plane shader (e.g. Byrgenwerth moon
/// reflection) while still colliding with live runtime's pre-inject `StageSpecialization`.
Shader::RuntimeInfo PrepareRecipeRuntimeInfo(const RecipeCatalog::StageRecipe& rec,
                                             const ParsedOrbShader& sh) noexcept {
    auto rt_info = rec.spec.runtime_info;
    if (rec.sw_stage == SwStage::Fragment && rt_info.hw.fs.clip_distance_emulation &&
        rt_info.hw.fs.num_inputs > 0) {
        const u32 hw_num_interp = std::min<u32>(sh.ps_in_control & 0x3Fu, u32(sh.ps_inputs.size()));
        if (hw_num_interp > 0 && rt_info.hw.fs.num_inputs == hw_num_interp + 1u) {
            --rt_info.hw.fs.num_inputs;
        }
    }
    return rt_info;
}

/// Returns true if an already-resident module `m_spec` covers `rec_spec` at runtime
/// (matching `StageSpecialization::operator==` while ignoring session-local `paged` bit).
bool StageSpecCoversRecipe(const Shader::StageSpecialization& m_spec,
                           const Shader::StageSpecialization& rec_spec) {
    if (!m_spec.Valid()) {
        return false;
    }
    auto m_norm = m_spec;
    auto r_norm = rec_spec;
    for (auto& b : m_norm.buffers) {
        b.paged = false;
    }
    for (auto& b : r_norm.buffers) {
        b.paged = false;
    }
    if (m_norm == r_norm) {
        return true;
    }
    if (r_norm.runtime_info.sw_stage == Shader::SwStage::Fragment &&
        r_norm.runtime_info.hw.fs.clip_distance_emulation &&
        r_norm.runtime_info.hw.fs.num_inputs == m_norm.runtime_info.hw.fs.num_inputs + 1u) {
        --r_norm.runtime_info.hw.fs.num_inputs;
        return m_norm == r_norm;
    }
    return false;
}

/// Returns false when a catalog StageRecipe was captured by an older translator revision that
/// produced a different resource count (`buffers`/`images`/`samplers`) for the same `pgm_hash`.
/// Such recipes can never be produced or matched by the current translator, so skipping them
/// avoids re-compiling unmatchable duplicates on every startup.
bool IsRecipeResourceLayoutCompatible(const Shader::Info& info,
                                      const RecipeCatalog::StageRecipe& rec) noexcept {
    return info.buffers.size() == rec.spec.buffers.size() &&
           info.images.size() == rec.spec.images.size() &&
           info.samplers.size() == rec.spec.samplers.size();
}

Shader::RuntimeInfo BuildSyntheticRuntimeInfo(const ParsedOrbShader& sh,
                                              const Vulkan::Instance& instance,
                                              const ParsedOrbShader* paired_vs = nullptr) {
    using Shader::HwStage;
    using Shader::SwStage;
    Shader::RuntimeInfo rt{};
    if (sh.container_stage == 4) {
        Gcn::ComputeProgram cs_prog{};
        std::memcpy(&cs_prog.settings, &sh.rsrc1, 4);
        std::memcpy(reinterpret_cast<u8*>(&cs_prog.settings) + 4, &sh.rsrc2, 4);
        rt.Initialize(HwStage::Compute, SwStage::Compute);
        rt.props.num_user_data = cs_prog.settings.num_user_regs;
        rt.props.num_allocated_vgprs = cs_prog.settings.num_vgprs * 4;
        rt.props.fp_denorm_mode32 = cs_prog.settings.fp_denorm_mode32;
        rt.props.fp_denorm_mode16_64 = cs_prog.settings.fp_denorm_mode64;
        rt.props.fp_round_mode32 = cs_prog.settings.fp_round_mode32;
        rt.props.fp_round_mode16_64 = cs_prog.settings.fp_round_mode64;
        rt.hw.cs.workgroup_size = {sh.cs_threads[0], sh.cs_threads[1], sh.cs_threads[2]};
        rt.hw.cs.tgid_enable = {cs_prog.IsTgidEnabled(0), cs_prog.IsTgidEnabled(1),
                                cs_prog.IsTgidEnabled(2)};
        rt.hw.cs.shared_memory_size = cs_prog.SharedMemSize();
        return rt;
    }

    bool has_fetch_slot = false;
    for (const auto& sl : sh.slots) {
        if (sl.usage_type == 0x12) {
            has_fetch_slot = true;
            break;
        }
    }

    Gcn::ShaderProgram gfx_prog{};
    std::memcpy(&gfx_prog.settings, &sh.rsrc1, 4);
    std::memcpy(reinterpret_cast<u8*>(&gfx_prog.settings) + 4, &sh.rsrc2, 4);
    const auto fill_common = [&] {
        rt.props.num_user_data = gfx_prog.settings.num_user_regs;
        rt.props.num_input_vgprs =
            (sh.container_stage == 1 && (has_fetch_slot || !sh.vs_inputs.empty()))
                ? 3u
                : u32(gfx_prog.settings.vgpr_comp_cnt);
        rt.props.num_allocated_vgprs = gfx_prog.NumVgprs();
        rt.props.fp_denorm_mode32 = gfx_prog.settings.fp_denorm_mode32;
        rt.props.fp_denorm_mode16_64 = gfx_prog.settings.fp_denorm_mode64;
        rt.props.fp_round_mode32 = gfx_prog.settings.fp_round_mode32;
        rt.props.fp_round_mode16_64 = gfx_prog.settings.fp_round_mode64;
    };

    if (sh.container_stage == 1) {
        rt.Initialize(HwStage::Vertex, SwStage::Vertex);
        fill_common();
        auto& vs = rt.hw.vs;
        Gcn::VsOutputControl ctl{};
        std::memcpy(&ctl, &sh.vs_out_cntl, sizeof(u32));
        u32 num_outputs = 0;
        if (ctl.vs_out_misc_enable) {
            auto& misc = vs.outputs[num_outputs++];
            misc[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
            misc[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
            misc[2] = ctl.use_vtx_kill_flag
                          ? Output::KillFlag
                          : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex
                                                           : Output::None);
            misc[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
        }
        const std::array<bool, 2> dist_vecs = {bool(ctl.vs_out_ccdist0_enable),
                                               bool(ctl.vs_out_ccdist1_enable)};
        for (u32 vec = 0; vec < dist_vecs.size(); ++vec) {
            if (dist_vecs[vec]) {
                auto& map = vs.outputs[num_outputs++];
                for (u32 comp = 0; comp < map.size(); ++comp) {
                    const u32 idx = vec * 4 + comp;
                    map[comp] = ctl.IsClipDistEnabled(idx)
                                    ? Output(u32(Output::ClipDist0) + idx)
                                    : (ctl.IsCullDistEnabled(idx)
                                           ? Output(u32(Output::CullDist0) + idx)
                                           : Output::None);
                }
            }
        }
        vs.num_outputs = num_outputs;
        vs.emulate_depth_negative_one_to_one = !instance.IsDepthClipControlSupported();
        rt.sw.vs.step_rate_0 = 0;
        rt.sw.vs.step_rate_1 = 0;
        return rt;
    }

    // Pixel Shader (stage == 2)
    rt.Initialize(HwStage::Fragment, SwStage::Fragment);
    fill_common();
    auto& fs = rt.hw.fs;
    std::memcpy(&fs.en_flags, &sh.ps_input_ena, sizeof(u32));
    std::memcpy(&fs.addr_flags, &sh.ps_input_addr, sizeof(u32));
    const u32 num_interp = std::min<u32>(sh.ps_in_control & 0x3Fu, u32(sh.ps_inputs.size()));
    fs.num_inputs = num_interp;
    fs.num_samples = 1;
    fs.z_export_format = static_cast<Gcn::ShaderExportFormat>(sh.ps_z_fmt & 0xFu);
    for (u32 i = 0; i < num_interp; ++i) {
        u8 param_idx = static_cast<u8>(i);
        if (paired_vs) {
            for (const auto& exp : paired_vs->vs_exports) {
                if (exp.semantic == sh.ps_inputs[i].semantic) {
                    param_idx = static_cast<u8>(exp.out_index & 0x1Fu);
                    break;
                }
            }
        }
        const bool is_flat = (sh.ps_inputs[i].flags & 0x02u) != 0;
        fs.inputs[i] = {
            .param_index = param_idx,
            .is_default = false,
            .is_flat = is_flat,
            .default_value = 0,
        };
    }
    // Populate exported color buffer formats matching Bloodborne's exact G-Buffer / HDR / UI RTs.
    u32 active_mrt_mask = 0;
    for (u32 cb = 0; cb < Shader::MaxColorBuffers; ++cb) {
        if (((sh.ps_col_fmt >> (cb * 4u)) & 0xFu) != 0) {
            active_mrt_mask |= (1u << cb);
        }
    }
    static constexpr Gcn::CompMapping kRgZeroMap = {
        .r = Gcn::CompSwizzle::Red,
        .g = Gcn::CompSwizzle::Green,
        .b = Gcn::CompSwizzle::Blue,
        .a = Gcn::CompSwizzle::Zero,
    };
    static constexpr Gcn::CompMapping kBgraMap = {
        .r = Gcn::CompSwizzle::Blue,
        .g = Gcn::CompSwizzle::Green,
        .b = Gcn::CompSwizzle::Red,
        .a = Gcn::CompSwizzle::Alpha,
    };
    for (u32 cb = 0; cb < Shader::MaxColorBuffers; ++cb) {
        const u32 exp_fmt = (sh.ps_col_fmt >> (cb * 4u)) & 0xFu;
        if (exp_fmt == 0) {
            continue;
        }
        auto& col = fs.color_buffers[cb];
        col.export_format = static_cast<Gcn::ShaderExportFormat>(exp_fmt);
        col.swizzle = Gcn::IdentityMapping;
        if (active_mrt_mask == 0x3Fu) {
            // 6-MRT Bloodborne G-Buffer: 8888 Unorm x2, 8888 Srgb (Albedo), 8888 Unorm, RG16F, RGBA16F
            if (cb == 2) {
                col.data_format = Gcn::DataFormat::Format8_8_8_8;
                col.num_format = Gcn::NumberFormat::Srgb;
            } else if (cb == 4) {
                col.data_format = Gcn::DataFormat::Format10_11_11;
                col.num_format = Gcn::NumberFormat::Float;
                col.swizzle = kRgZeroMap;
            } else if (cb == 5) {
                col.data_format = Gcn::DataFormat::Format16_16_16_16;
                col.num_format = Gcn::NumberFormat::Float;
            } else {
                col.data_format = Gcn::DataFormat::Format8_8_8_8;
                col.num_format = Gcn::NumberFormat::Unorm;
            }
        } else if (active_mrt_mask == 0x03u) {
            if (sh.bundle == "gxdecal") {
                col.data_format = Gcn::DataFormat::Format8_8_8_8;
                col.num_format = (cb == 0) ? Gcn::NumberFormat::Srgb : Gcn::NumberFormat::Unorm;
            } else {
                col.data_format = Gcn::DataFormat::Format10_11_11;
                col.num_format = Gcn::NumberFormat::Float;
                col.swizzle = kRgZeroMap;
            }
        } else if (sh.bundle == "gxgui") {
            col.data_format = Gcn::DataFormat::Format8_8_8_8;
            col.num_format = Gcn::NumberFormat::Unorm;
            col.swizzle = kBgraMap;
        } else {
            col.data_format = Gcn::DataFormat::Format16_16_16_16;
            col.num_format = Gcn::NumberFormat::Float;
        }
    }
    return rt;
}

void CleanupObsoleteCacheFiles(const std::filesystem::path& cache_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(cache_dir, ec)) {
        return;
    }
    size_t removed = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(cache_dir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string fn = entry.path().filename().string();
        if (fn == "vk_driver_cache_opt31.bin" || fn == "vk_driver_cache_opt32.bin" ||
            fn == "vk_driver_cache_opt33.bin" || fn == "vk_driver_cache_opt34.bin") {
            if (std::filesystem::remove(entry.path(), ec)) {
                ++removed;
            }
        }
    }
    if (removed > 0) {
        std::printf("[BB-BAKE] Cleaned %zu obsolete driver cache files\n", removed);
        std::fflush(stdout);
    }
}

double ComputeDirectorySizeMiB(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return 0.0;
    }
    u64 bytes = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            bytes += entry.file_size(ec);
        }
    }
    return double(bytes) / (1024.0 * 1024.0);
}

std::u8string AsciiLowerU8(const std::u8string& s) {
    std::u8string out = s;
    for (auto& ch : out) {
        if (ch >= u8'A' && ch <= u8'Z') {
            ch = static_cast<char8_t>(ch - u8'A' + u8'a');
        }
    }
    return out;
}

std::filesystem::path StripTrailingEmptyComponents(const std::filesystem::path& p) {
    auto norm = p.lexically_normal();
    while (!norm.empty() && (!norm.has_filename() || norm.filename() == ".")) {
        auto parent = norm.parent_path();
        if (parent == norm) {
            break;
        }
        norm = std::move(parent);
    }
    return norm;
}

/// Resolves split base/patch game directories (e.g. shadPS4-style `CUSA03173` + `CUSA03173-patch`)
/// regardless of whether `input_dir` points to the base folder OR the `-patch` / `-update` folder.
void ResolveGameAndPatchRoots(const std::filesystem::path& input_dir,
                              std::filesystem::path& out_base_dir,
                              std::filesystem::path& out_patch_dir) {
    static constexpr std::u8string_view kPatchSuffixes[] = {
        u8"-patch", u8"_patch", u8".patch", u8"-update",
        u8"_update", u8".update", u8"-patch0109", u8"-1.09",
    };
    auto has_shader_dir = [](const std::filesystem::path& dir) {
        std::error_code ec;
        return std::filesystem::is_directory(dir / "dvdroot_ps4" / "shader", ec);
    };
    auto has_base_shaders = [](const std::filesystem::path& dir) {
        std::error_code ec;
        return std::filesystem::is_regular_file(
                   dir / "dvdroot_ps4" / "shader" / "gxshader.shaderbnd.dcx", ec) ||
               (std::filesystem::is_directory(dir / "dvdroot_ps4" / "shader", ec) &&
                std::filesystem::is_regular_file(dir / "sce_module" / "libc.prx", ec));
    };

    std::error_code ec;
    const auto norm = StripTrailingEmptyComponents(input_dir);
    out_base_dir = norm;
    out_patch_dir.clear();

    const auto fname = norm.filename().u8string();
    const auto fname_lower = AsciiLowerU8(fname);
    const auto parent = norm.parent_path();

    // Check if `input_dir` itself is a patch folder (e.g. `CUSA03173-patch`) or lacks base shaders.
    std::u8string base_stem;
    for (const auto suf : kPatchSuffixes) {
        if (fname_lower.size() > suf.size() &&
            std::u8string_view(fname_lower).substr(fname_lower.size() - suf.size()) == suf) {
            base_stem = fname.substr(0, fname.size() - suf.size());
            break;
        }
    }

    const bool input_has_base = has_base_shaders(norm);
    if ((!base_stem.empty() || !input_has_base) && !parent.empty() && parent != norm) {
        std::filesystem::path resolved_base;
        if (!base_stem.empty()) {
            const auto direct = parent / std::filesystem::path(base_stem);
            if (has_base_shaders(direct) || has_shader_dir(direct)) {
                resolved_base = direct;
            }
        }
        if (resolved_base.empty()) {
            const auto base_stem_lower = AsciiLowerU8(base_stem);
            std::filesystem::path fallback_base;
            std::error_code it_ec;
            for (const auto& entry : std::filesystem::directory_iterator(
                     parent, std::filesystem::directory_options::skip_permission_denied, it_ec)) {
                if (!entry.is_directory(it_ec)) {
                    continue;
                }
                const auto cand = entry.path();
                if (cand == norm) {
                    continue;
                }
                if (!base_stem_lower.empty() &&
                    AsciiLowerU8(cand.filename().u8string()) == base_stem_lower &&
                    (has_base_shaders(cand) || has_shader_dir(cand))) {
                    resolved_base = cand;
                    break;
                }
                if (!input_has_base && fallback_base.empty() && has_base_shaders(cand)) {
                    fallback_base = cand;
                }
            }
            if (resolved_base.empty()) {
                resolved_base = std::move(fallback_base);
            }
        }
        if (!resolved_base.empty()) {
            out_base_dir = std::move(resolved_base);
            out_patch_dir = norm;
            return;
        }
    }

    // Standard case: `input_dir` is the base folder — locate sibling patch folder if present.
    if (const char* penv = std::getenv("BB_PATCH_DIR"); penv && *penv) {
        std::filesystem::path explicit_patch{
            std::u8string_view(reinterpret_cast<const char8_t*>(penv))};
        if (std::filesystem::exists(explicit_patch, ec)) {
            out_patch_dir = std::move(explicit_patch);
            return;
        }
    }
    if (!fname.empty() && !parent.empty() && parent != norm) {
        for (const auto suf : kPatchSuffixes) {
            std::u8string patch_name = fname;
            patch_name.append(suf.data(), suf.size());
            const auto cand = parent / std::filesystem::path(patch_name);
            if (std::filesystem::is_directory(cand, ec)) {
                out_patch_dir = cand;
                return;
            }
        }
        // Case-insensitive sibling match (for Linux case-sensitive filesystems)
        std::error_code it_ec;
        for (const auto& entry : std::filesystem::directory_iterator(
                 parent, std::filesystem::directory_options::skip_permission_denied, it_ec)) {
            if (!entry.is_directory(it_ec)) {
                continue;
            }
            const auto cand_lower = AsciiLowerU8(entry.path().filename().u8string());
            for (const auto suf : kPatchSuffixes) {
                std::u8string wanted = fname_lower;
                wanted.append(suf.data(), suf.size());
                if (cand_lower == wanted) {
                    out_patch_dir = entry.path();
                    return;
                }
            }
        }
    }
}

/// Scans `eboot.bin` (or `out/boot.bin`) for embedded `Shdr\x07` shader containers:
///   - `00 03 E2 20` (`354` Scaleform GFx UI, internal GNM & Compute shaders -> `"gxgui"`),
///   - `00 03 0D 20` (`Yebis2` Post-FX shaders with `col_fmt != 9` -> `"eboot_yebis"`).
void ScanEmbeddedEbootShaders(const std::filesystem::path& game_dir,
                              const std::filesystem::path& patch_root,
                              std::vector<ParsedOrbShader>& cs_list,
                              std::vector<ParsedOrbShader>& ps_list,
                              std::vector<ParsedOrbShader>& vs_list,
                              std::unordered_map<u64, size_t>& cs_seen,
                              std::unordered_map<u64, size_t>& ps_seen,
                              std::unordered_map<u64, size_t>& vs_seen) {
    std::error_code ec;
    std::filesystem::path exe_path;
    if (!patch_root.empty() && std::filesystem::exists(patch_root / "eboot.bin", ec)) {
        exe_path = patch_root / "eboot.bin";
    } else if (std::filesystem::exists(game_dir / "eboot.bin", ec)) {
        exe_path = game_dir / "eboot.bin";
    } else if (std::filesystem::exists("out/boot.bin", ec)) {
        exe_path = "out/boot.bin";
    } else if (std::filesystem::exists("boot.bin", ec)) {
        exe_path = "boot.bin";
    } else {
        return;
    }
    std::ifstream ef(exe_path, std::ios::binary | std::ios::ate);
    if (!ef) {
        return;
    }
    const auto fsize = ef.tellg();
    if (fsize < 0x1000 || fsize > std::streamoff(256LL * 1024LL * 1024LL)) {
        return;
    }
    std::vector<u8> exe(static_cast<size_t>(fsize));
    ef.seekg(0);
    if (!ef.read(reinterpret_cast<char*>(exe.data()), fsize)) {
        return;
    }

    static constexpr u8 kShdrMagic[5] = {'S', 'h', 'd', 'r', 0x07};
    for (size_t pos = 0x24; pos + 0x60 < exe.size();) {
        const void* found = std::memchr(exe.data() + pos, 'S', exe.size() - pos - 0x60);
        if (!found) {
            break;
        }
        const size_t shdr = static_cast<const u8*>(found) - exe.data();
        pos = shdr + 1;
        if (shdr < 0x24 || std::memcmp(exe.data() + shdr, kShdrMagic, 5) != 0) {
            continue;
        }
        const size_t base = shdr - 0x24;
        const u8* p4 = exe.data() + base;
        const bool is_scaleform_gnm =
            (p4[0] == 0x00 && p4[1] == 0x03 && p4[2] == 0xE2 && p4[3] == 0x20);
        const bool is_yebis =
            (p4[0] == 0x00 && p4[1] == 0x03 && p4[2] == 0x0D && p4[3] == 0x20);
        if (!is_scaleform_gnm && !is_yebis) {
            continue;
        }
        const u8 stype = exe[shdr + 8];
        if (stype != 1 && stype != 2 && stype != 4) {
            continue;
        }
        const size_t common = shdr + 0x10;
        const u32 shdr_off = ReadLe<u32>(exe.data() + common + 8);
        const size_t ucode = common + size_t(shdr_off);
        if (ucode <= common || ucode + 16 > exe.size()) {
            continue;
        }
        if (is_yebis && stype == 2) {
            const size_t body = common + 0x10;
            if (body + 0x10 <= exe.size()) {
                const u32 col_fmt = ReadLe<u32>(exe.data() + body + 0x0C);
                // Bloodborne's Yebis2 configuration exclusively uses EXP_32_ABGR (4) and never
                // touches the 2,513 duplicate EXP_FP16_ABGR (9) shaders embedded in .rodata.
                if ((col_fmt & 0xFu) == 9u) {
                    continue;
                }
            }
        }
        const u32 dw0 = ReadLe<u32>(exe.data() + ucode);
        const u32 dw1 = ReadLe<u32>(exe.data() + ucode + 4);
        if (dw0 != 0xBEEB03FFu) {
            continue;
        }
        const size_t orb_off = ucode + size_t(dw1 + 1u) * 8u;
        if (orb_off + sizeof(Gcn::BinaryInfo) > exe.size()) {
            continue;
        }
        size_t end_off = orb_off + sizeof(Gcn::BinaryInfo);
        const u32 pssl_rel = ReadLe<u32>(exe.data() + base + 0x10);
        const size_t pssl_abs = base + 0x24 + size_t(pssl_rel);
        if (pssl_rel > 0 && pssl_abs < base + 0x40000 && pssl_abs + 0x1C <= exe.size()) {
            const u32 nres = std::min<u32>(ReadLe<u32>(exe.data() + pssl_abs), 256u);
            end_off = std::max(end_off, std::min(exe.size(), pssl_abs + 0x1C + size_t(nres) * 24u));
        }

        BndShaderEntry entry{
            .bundle = is_scaleform_gnm ? "gxgui" : "eboot_yebis",
            .name = "eboot",
            .stem = "eboot",
            .ext = stype == 1 ? ".vpo" : (stype == 2 ? ".ppo" : ".cpo"),
            .bytes = {exe.begin() + static_cast<std::ptrdiff_t>(base),
                      exe.begin() + static_cast<std::ptrdiff_t>(end_off)},
        };
        ParsedOrbShader parsed{};
        if (!ParseOrbContainer(entry, parsed)) {
            continue;
        }
        if (parsed.container_stage == 1) {
            if (!vs_seen.contains(parsed.hash)) {
                vs_seen[parsed.hash] = vs_list.size();
                vs_list.push_back(std::move(parsed));
            }
        } else if (parsed.container_stage == 2) {
            if (!ps_seen.contains(parsed.hash)) {
                ps_seen[parsed.hash] = ps_list.size();
                ps_list.push_back(std::move(parsed));
            }
        } else if (parsed.container_stage == 4) {
            if (!cs_seen.contains(parsed.hash)) {
                cs_seen[parsed.hash] = cs_list.size();
                cs_list.push_back(std::move(parsed));
            }
        }
        pos = orb_off + 8;
    }
}

bool ResolveBootBakeGameDir(std::filesystem::path& out_dir) {
    static constexpr const char* kEnvVars[] = {"BB_GAME_DIR", "BB_SHADER_GAME_DIR"};
    std::error_code ec;
    for (const char* ev : kEnvVars) {
        const char* val = std::getenv(ev);
        if (!val || !*val) {
            continue;
        }
        const std::filesystem::path raw{
            std::u8string_view(reinterpret_cast<const char8_t*>(val))};
        std::filesystem::path base_dir;
        std::filesystem::path patch_root;
        ResolveGameAndPatchRoots(raw, base_dir, patch_root);
        if (std::filesystem::is_directory(base_dir / "dvdroot_ps4" / "shader", ec)) {
            out_dir = raw;
            return true;
        }
    }
    return false;
}

std::filesystem::path BakeInflightPath(const std::filesystem::path& cache_root) {
    return cache_root / "bake_inflight.txt";
}

std::filesystem::path BakeQuarantinePath(const std::filesystem::path& cache_root) {
    return cache_root / "bake_quarantine.txt";
}

std::string MakeBakeQuarantineTag(const vk::PhysicalDeviceProperties& gpu_props) {
    char buf[160]{};
    // v2: canonical pre-remap zero-padded GraphicsPipelineKey / ComputePipelineKey hashes
    // (fixes Issue #88 where non-deterministic perm_hash_remap invalidated v1 quarantine entries).
    std::snprintf(buf, sizeof(buf), "v2:%04x:%04x:%08x:%u:%u",
                  static_cast<unsigned>(gpu_props.vendorID),
                  static_cast<unsigned>(gpu_props.deviceID),
                  static_cast<unsigned>(gpu_props.driverVersion),
                  static_cast<unsigned>(PipelineStore::ShaderMetaVersion),
                  static_cast<unsigned>(PipelineStore::PipelineKeyVersion));
    return std::string{buf};
}

/// Copies all logical fields of a `GraphicsPipelineKey` into a zero-initialized struct so struct
/// tail/interior padding bytes and unused bitfield bits are guaranteed zero before XXH3 hashing.
[[nodiscard]] GraphicsPipelineKey CanonicalizeGraphicsPipelineKey(
    const GraphicsPipelineKey& src) noexcept {
    GraphicsPipelineKey dst{};
    dst.stage_hashes = src.stage_hashes;
    dst.vertex_buffer_formats = src.vertex_buffer_formats;
    dst.patch_control_points = src.patch_control_points;
    dst.num_color_attachments = src.num_color_attachments;
    dst.color_buffers = src.color_buffers;
    dst.blend_controls = src.blend_controls;
    dst.write_masks = src.write_masks;
    dst.cb_shader_mask = src.cb_shader_mask;
    dst.logic_op = src.logic_op;
    dst.num_samples = src.num_samples;
    dst.depth_samples = src.depth_samples;
    dst.color_samples = src.color_samples;
    dst.mrt_mask = src.mrt_mask;
    dst.motion_vectors = src.motion_vectors;
    dst.z_format = src.z_format;
    dst.stencil_format = src.stencil_format;
    dst.depth_clamp_enable = src.depth_clamp_enable;
    dst.prim_type = src.prim_type;
    dst.polygon_mode = src.polygon_mode;
    dst.clip_space = src.clip_space;
    dst.provoking_vtx_last = src.provoking_vtx_last;
    dst.depth_clip_enable = src.depth_clip_enable;
    return dst;
}

/// Deterministic pre-remap quarantine hash for a GraphicsPipelineKey (independent of parallel
/// stage-compilation permutation indices in `perm_hash_remap`, refs Issue #88).
[[nodiscard]] u64 ComputeCanonicalGfxQuarantineHash(const GraphicsPipelineKey& raw_key) noexcept {
    const GraphicsPipelineKey canon = CanonicalizeGraphicsPipelineKey(raw_key);
    return static_cast<u64>(std::hash<GraphicsPipelineKey>{}(canon));
}

/// Suppresses Windows Error Reporting dialogs and ~750 MB crash-dump snapshots in short-lived
/// `--bake-shaders` worker processes when isolating driver compiler faults (e.g. Blackwell
/// nvgpucomp64.dll 0xC0000409 __fastfail, refs Issue #88).
void SuppressBakeCrashDumps() noexcept {
#ifdef _WIN32
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    using FnWerSetFlags = HRESULT(WINAPI*)(DWORD);
    if (HMODULE hWer = ::LoadLibraryW(L"wer.dll")) {
        if (auto* fn = reinterpret_cast<FnWerSetFlags>(::GetProcAddress(hWer, "WerSetFlags"))) {
            // WER_FAULT_REPORTING_NO_UI (0x20) | WER_FAULT_REPORTING_NO_HEAP_ON_QUEUE (0x40) |
            // WER_FAULT_REPORTING_DISABLE_SNAPSHOT_CRASH (0x80).
            (void)fn(0x0020u | 0x0040u | 0x0080u);
        }
    }
#endif
}

/// Parses `<token>=<hex>` from a bake_inflight.txt or bake_quarantine.txt line.
bool ParseBakeHexField(const std::string& line, const char* token, u64& out_val) {
    const std::string needle = std::string{token} + "=";
    size_t search_pos = 0;
    while (search_pos < line.size()) {
        const auto pos = line.find(needle, search_pos);
        if (pos == std::string::npos) {
            return false;
        }
        if (pos == 0 || line[pos - 1] == ' ' || line[pos - 1] == '\t') {
            char* endp = nullptr;
            const char* start = line.c_str() + pos + needle.size();
            const unsigned long long v = std::strtoull(start, &endp, 16);
            if (endp == start) {
                return false;
            }
            out_val = static_cast<u64>(v);
            return true;
        }
        search_pos = pos + needle.size();
    }
    return false;
}

/// Parses `key=<16-hex>` from a bake_inflight.txt or bake_quarantine.txt line.
bool ParseBakeKeyHex(const std::string& line, u64& out_key) {
    return ParseBakeHexField(line, "key", out_key);
}

struct BakeQuarantineState {
    std::unordered_set<u64> pso_keys;
    std::unordered_set<u64> ps_hashes;
    std::unordered_map<u64, u32> ps_crash_counts;

    void NoteLine(const std::string& line) {
        u64 kh = 0;
        if (ParseBakeKeyHex(line, kh)) {
            pso_keys.insert(kh);
        }
        u64 psh = 0;
        if (ParseBakeHexField(line, "ps", psh) && psh != 0ull) {
            const u32 cnt = ++ps_crash_counts[psh];
            // If the exact same pixel shader triggers >= 2 fatal driver compiler crashes on this
            // driver version, quarantine the PS across remaining PSO variants for this driver tag
            // so Blackwell does not crash 15x on the first run (refs Issue #88).
            if (cnt >= 2u) {
                ps_hashes.insert(psh);
            }
        }
    }
};

BakeQuarantineState LoadBakeQuarantine(const std::filesystem::path& cache_root,
                                       const std::string& expected_tag) {
    BakeQuarantineState out;
    const auto qpath = BakeQuarantinePath(cache_root);
    std::ifstream in(qpath);
    if (!in.is_open()) {
        return out;
    }
    std::string header;
    if (!std::getline(in, header)) {
        return out;
    }
    while (!header.empty() && (header.back() == '\r' || header.back() == '\n')) {
        header.pop_back();
    }
    const std::string expected_header = "# tag=" + expected_tag;
    if (header != expected_header) {
        // Driver or build changed: reset stale quarantine so fixed drivers recompile cleanly.
        in.close();
        std::error_code ec;
        std::filesystem::remove(qpath, ec);
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        out.NoteLine(line);
    }
    return out;
}

bool AppendBakeQuarantineLine(const std::filesystem::path& cache_root,
                              const std::string& expected_tag, const std::string& inflight_line,
                              uint32_t exit_code) {
    u64 kh = 0;
    if (!ParseBakeKeyHex(inflight_line, kh)) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(cache_root, ec);
    const auto qpath = BakeQuarantinePath(cache_root);
    const std::string expected_header = "# tag=" + expected_tag;
    bool has_valid_header = false;
    {
        std::ifstream chk(qpath);
        std::string h;
        if (chk.is_open() && std::getline(chk, h)) {
            while (!h.empty() && (h.back() == '\r' || h.back() == '\n')) {
                h.pop_back();
            }
            has_valid_header = (h == expected_header);
        }
    }
    std::ofstream out(qpath, has_valid_header ? (std::ios::out | std::ios::app)
                                              : (std::ios::out | std::ios::trunc));
    if (!out.is_open()) {
        return false;
    }
    if (!has_valid_header) {
        out << expected_header << '\n';
    }
    char hex_rc[32]{};
    std::snprintf(hex_rc, sizeof(hex_rc), "0x%08x", static_cast<unsigned>(exit_code));
    out << inflight_line << " exit=" << hex_rc << '\n' << std::flush;
    return true;
}

/// Persistent single-handle unbuffered checkpoint file written immediately before every
/// vkCreateGraphicsPipelines / vkCreateComputePipelines call on Blackwell / single-thread
/// PSO baking. Survives Windows __fastfail (0xC0000409) which bypasses SEH and VEH (refs #31).
class BakeInflightCheckpoint {
public:
    BakeInflightCheckpoint() = default;
    ~BakeInflightCheckpoint() { Close(/*remove_file=*/false); }

    bool Open(const std::filesystem::path& p, bool enable) {
        enabled_ = enable;
        path_ = p;
        if (!enabled_) {
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(path_.parent_path(), ec);
#ifdef _WIN32
        handle_ = ::CreateFileW(path_.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            enabled_ = false;
            return false;
        }
#else
        fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd_ < 0) {
            enabled_ = false;
            return false;
        }
#endif
        return true;
    }

    void Write(const char* phase, u64 key_hash, size_t ridx, u64 vs_h, u64 ps_h, u64 gs_h,
               u64 tcs_h, u64 tes_h, u32 prim, u32 mrt, size_t pso_done) {
        if (!enabled_) {
            return;
        }
        char buf[320]{};
        const int len = std::snprintf(
            buf, sizeof(buf),
            "phase=%s key=%016llx ridx=%zu vs=%08llx ps=%08llx gs=%08llx tcs=%08llx tes=%08llx "
            "prim=%u mrt=%u pso=%zu\n",
            phase, static_cast<unsigned long long>(key_hash), ridx,
            static_cast<unsigned long long>(vs_h), static_cast<unsigned long long>(ps_h),
            static_cast<unsigned long long>(gs_h), static_cast<unsigned long long>(tcs_h),
            static_cast<unsigned long long>(tes_h), static_cast<unsigned>(prim),
            static_cast<unsigned>(mrt), pso_done);
        if (len <= 0) {
            return;
        }
        std::scoped_lock lk{mu_};
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER zero{};
            ::SetFilePointerEx(handle_, zero, nullptr, FILE_BEGIN);
            DWORD written = 0;
            ::WriteFile(handle_, buf, static_cast<DWORD>(len), &written, nullptr);
            ::SetEndOfFile(handle_);
        }
#else
        if (fd_ >= 0) {
            (void)::pwrite(fd_, buf, static_cast<size_t>(len), 0);
            (void)::ftruncate(fd_, static_cast<off_t>(len));
        }
#endif
    }

    void Close(bool remove_file) {
        std::scoped_lock lk{mu_};
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        if (remove_file && !path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
        enabled_ = false;
    }

private:
    bool enabled_ = false;
    std::filesystem::path path_{};
    std::mutex mu_{};
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

} // namespace

bool PipelineCache::ShouldRunBootBake(std::filesystem::path& out_game_dir) const {
    if (const char* env = std::getenv("BB_BOOT_BAKE"); env && env[0] == '0') {
        return false;
    }
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return false;
    }
    const bool diagnostic_run =
        Shader::Backend::SPIRV::NativeShadersCustomRange() ||
        !Shader::Backend::SPIRV::NativeShadersEnabled() ||
        (std::getenv("BB_GX_SKIP_MIN") != nullptr && std::getenv("BB_GX_SKIP_MIN")[0] != '\0') ||
        (std::getenv("BB_GX_SKIP_MAX") != nullptr && std::getenv("BB_GX_SKIP_MAX")[0] != '\0') ||
        (std::getenv("BB_EXPORT_RECIPES") != nullptr && std::getenv("BB_EXPORT_RECIPES")[0] == '1');
    if (diagnostic_run) {
        return false;
    }
    if (!ResolveBootBakeGameDir(out_game_dir)) {
        return false;
    }
    return !HasValidBootBakeStamp();
}

int PipelineCache::BakeAllGameShaders(const std::filesystem::path& game_dir) {
    // Wait for async WarmUp() to finish so `program_cache` and `graphics_pipelines` are complete
    // before scanning/compiling, preventing duplicate work and unsynchronized concurrent writes.
    EnsurePrewarmDone();
    const char* ui_env = std::getenv("BB_BAKE_BOOTUI");
    const bool report_ui = (ui_env && ui_env[0] == '1');
    return BakeAllGameShadersImpl(game_dir, /*close_store=*/true, /*report_boot_ui=*/report_ui);
}

#ifdef _WIN32
bool PipelineCache::RunWin32ChildBootBake(const std::filesystem::path& game_dir) {
    if (const char* env = std::getenv("BB_BOOT_BAKE_CHILD"); env && env[0] == '0') {
        return false;
    }
    wchar_t exe_buf[4096]{};
    const DWORD exe_len = ::GetModuleFileNameW(nullptr, exe_buf, 4095);
    if (exe_len == 0 || exe_len >= 4095) {
        return false;
    }
    const std::filesystem::path exe_path{exe_buf};
    const std::filesystem::path user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const std::filesystem::path cache_root = Common::FS::GetUserPath(Common::FS::PathType::CacheDir);
    const std::string serial{Common::ElfInfo::Instance().GameSerial()};
    if (game_dir.empty() || user_dir.empty()) {
        return false;
    }

    const auto gpu_props = instance.GetPhysicalDevice().getProperties();
    const std::string qtag = MakeBakeQuarantineTag(gpu_props);

    auto quote_arg = [](const std::wstring& s) -> std::wstring {
        std::wstring out = L"\"";
        for (wchar_t c : s) {
            if (c == L'"') {
                out += L"\\\"";
            } else {
                out += c;
            }
        }
        out += L"\"";
        return out;
    };

    const std::wstring cmd_line =
        quote_arg(exe_path.wstring()) + L" --bake-shaders " + quote_arg(game_dir.wstring()) +
        L" " + quote_arg(user_dir.wstring());

    // Helper: set child-only env vars via SetEnvironmentVariableW around CreateProcessW.
    constexpr int kMaxAttempts = 16;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (prewarm_cancel.load(std::memory_order_acquire)) {
            return false;
        }
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE read_pipe = nullptr;
        HANDLE write_pipe = nullptr;
        if (!::CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
            return false;
        }
        ::SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = write_pipe;
        si.hStdError = write_pipe;
        si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);

        PROCESS_INFORMATION pi{};
        std::wstring mutable_cmd = cmd_line;

        // Pass BB_BAKE_BOOTUI=1 and BB_BAKE_SERIAL to the child process cleanly.
        wchar_t prev_ui[16]{};
        const DWORD had_ui = ::GetEnvironmentVariableW(L"BB_BAKE_BOOTUI", prev_ui, 16);
        wchar_t prev_ser[64]{};
        const DWORD had_ser = ::GetEnvironmentVariableW(L"BB_BAKE_SERIAL", prev_ser, 64);
        ::SetEnvironmentVariableW(L"BB_BAKE_BOOTUI", L"1");
        if (!serial.empty()) {
            std::wstring wser(serial.begin(), serial.end());
            ::SetEnvironmentVariableW(L"BB_BAKE_SERIAL", wser.c_str());
        }

        const BOOL ok = ::CreateProcessW(
            exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);

        ::SetEnvironmentVariableW(L"BB_BAKE_BOOTUI", had_ui ? prev_ui : nullptr);
        ::SetEnvironmentVariableW(L"BB_BAKE_SERIAL", had_ser ? prev_ser : nullptr);
        ::CloseHandle(write_pipe);

        if (!ok) {
            ::CloseHandle(read_pipe);
            return false;
        }

        std::string pending;
        char buf[1024];
        DWORD nread = 0;
        while (::ReadFile(read_pipe, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
            if (prewarm_cancel.load(std::memory_order_acquire)) {
                ::TerminateProcess(pi.hProcess, 1);
                break;
            }
            pending.append(buf, nread);
            size_t nl = 0;
            while ((nl = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, nl);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                pending.erase(0, nl + 1);

                u32 ph = 0, pct = 0, done = 0, total = 0;
                if (std::sscanf(line.c_str(), "[BB-BAKE] UI phase=%u pct=%u done=%u total=%u",
                                &ph, &pct, &done, &total) == 4) {
                    const u32 scaled = std::min(94u, (pct * 94u) / 100u);
                    BbStats::boot_bake_phase.store(ph, std::memory_order_release);
                    BbStats::boot_bake_done.store(done, std::memory_order_relaxed);
                    BbStats::boot_bake_total.store(total, std::memory_order_relaxed);
                    u32 prev = BbStats::boot_bake_pct.load(std::memory_order_relaxed);
                    while (scaled > prev && !BbStats::boot_bake_pct.compare_exchange_weak(
                                                prev, scaled, std::memory_order_relaxed)) {
                    }
                } else if (line.starts_with("[BB-BAKE] START") ||
                           line.starts_with("[BB-BAKE] DONE") ||
                           line.starts_with("[BB-BAKE] ERROR") ||
                           line.starts_with("[BB-BAKE] RECOVERED")) {
                    std::printf("%s\n", line.c_str());
                    std::fflush(stdout);
                }
            }
        }
        ::CloseHandle(read_pipe);

        ::WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 1;
        ::GetExitCodeProcess(pi.hProcess, &exit_code);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);

        if (exit_code == 0) {
            BbStats::boot_bake_phase.store(0u, std::memory_order_release);
            BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
            BbStats::boot_bake_total.store(0u, std::memory_order_relaxed);
            return true;
        }

        // Non-zero exit (e.g. RTX 50-series Blackwell nvgpucomp64.dll 0xC0000409 __fastfail):
        // quarantine the exact in-flight PSO hash and resume cleanly without crashing the game!
        const auto inflight_path = BakeInflightPath(cache_root);
        std::string inflight_line;
        {
            std::ifstream inf(inflight_path);
            if (inf.is_open()) {
                std::getline(inf, inflight_line);
                while (!inflight_line.empty() &&
                       (inflight_line.back() == '\r' || inflight_line.back() == '\n')) {
                    inflight_line.pop_back();
                }
            }
        }
        std::error_code ec;
        std::filesystem::remove(inflight_path, ec);

        if (!inflight_line.empty() &&
            AppendBakeQuarantineLine(cache_root, qtag, inflight_line, exit_code)) {
            std::printf(
                "[BB-BAKE] Driver crash 0x%08x during boot pre-bake (%s) — quarantined PSO and "
                "resuming (attempt %d/%d)\n",
                static_cast<unsigned>(exit_code), inflight_line.c_str(), attempt, kMaxAttempts);
            std::fflush(stdout);
            continue;
        }

        std::printf(
            "[BB-BAKE] Warning: child boot pre-bake exited with 0x%08x (no in-flight PSO "
            "checkpoint) — skipping remaining boot bake so game can launch cleanly\n",
            static_cast<unsigned>(exit_code));
        std::fflush(stdout);
        // Return true so parent does NOT crash itself retrying the same driver fault in-process!
        BbStats::boot_bake_phase.store(0u, std::memory_order_release);
        BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
        BbStats::boot_bake_total.store(0u, std::memory_order_relaxed);
        return true;
    }

    std::printf(
        "[BB-BAKE] Warning: reached max Blackwell driver-crash quarantine retries (%d) — "
        "continuing to game\n",
        kMaxAttempts);
    std::fflush(stdout);
    BbStats::boot_bake_phase.store(0u, std::memory_order_release);
    BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
    BbStats::boot_bake_total.store(0u, std::memory_order_relaxed);
    return true;
}
#else
bool PipelineCache::RunLinuxChildBootBake(const std::filesystem::path& game_dir) {
    char exe_buf[4096]{};
    const ssize_t exe_len = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len <= 0) {
        return false;
    }
    exe_buf[exe_len] = '\0';

    const std::string exe_path{exe_buf};
    const std::string game_arg = game_dir.string();
    const std::string user_arg = Common::FS::GetUserPath(Common::FS::PathType::UserDir).string();
    const std::string serial{Common::ElfInfo::Instance().GameSerial()};
    if (game_arg.empty() || user_arg.empty()) {
        return false;
    }

    // Build child argv & envp BEFORE fork() so the post-fork child stays 100% async-signal-safe.
    std::vector<std::string> env_storage;
    if (environ) {
        for (char** ep = environ; *ep; ++ep) {
            std::string_view entry{*ep};
            if (entry.starts_with("BB_BAKE_BOOTUI=") || entry.starts_with("BB_BAKE_SERIAL=") ||
                entry.starts_with("MANGOHUD=")) {
                continue;
            }
            env_storage.emplace_back(entry);
        }
    }
    env_storage.emplace_back("BB_BAKE_BOOTUI=1");
    if (!serial.empty()) {
        env_storage.emplace_back("BB_BAKE_SERIAL=" + serial);
    }
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);

    std::string a0 = exe_path;
    std::string a1 = "--bake-shaders";
    std::string a2 = game_arg;
    std::string a3 = user_arg;
    char* const argv[] = {a0.data(), a1.data(), a2.data(), a3.data(), nullptr};

    // Close parent BlobStore before the child populates fresh cache files so WarmUp() re-scans.
    BbCache::BlobStore::Instance().Close();

    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) {
        return false;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        cpu_set_t all_cpus;
        CPU_ZERO(&all_cpus);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            CPU_SET(cpu, &all_cpus);
        }
        ::sched_setaffinity(0, sizeof(all_cpus), &all_cpus);
        ::setpriority(PRIO_PROCESS, 0, 0);
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        ::execve(exe_path.c_str(), argv, envp.data());
        ::_exit(127);
    }

    ::close(pipefd[1]);
    FILE* fp = ::fdopen(pipefd[0], "r");
    if (!fp) {
        ::close(pipefd[0]);
        ::kill(pid, SIGTERM);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        return false;
    }

    char line[512];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        if (prewarm_cancel.load(std::memory_order_acquire)) {
            ::kill(pid, SIGTERM);
            break;
        }
        u32 ph = 0, pct = 0, done = 0, total = 0;
        if (std::sscanf(line, "[BB-BAKE] UI phase=%u pct=%u done=%u total=%u", &ph, &pct, &done,
                        &total) == 4) {
            // Map child 0..100% into 0..94% so parent WarmUp smoothly sweeps 94..100%.
            const u32 scaled = std::min(94u, (pct * 94u) / 100u);
            BbStats::boot_bake_phase.store(ph, std::memory_order_release);
            BbStats::boot_bake_done.store(done, std::memory_order_relaxed);
            BbStats::boot_bake_total.store(total, std::memory_order_relaxed);
            u32 prev = BbStats::boot_bake_pct.load(std::memory_order_relaxed);
            while (scaled > prev && !BbStats::boot_bake_pct.compare_exchange_weak(
                                        prev, scaled, std::memory_order_relaxed)) {
            }
        } else if (std::strncmp(line, "[BB-BAKE] START", 15) == 0 ||
                   std::strncmp(line, "[BB-BAKE] DONE", 14) == 0 ||
                   std::strncmp(line, "[BB-BAKE] ERROR", 15) == 0) {
            std::fputs(line, stdout);
            std::fflush(stdout);
        }
    }
    std::fclose(fp);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return false;
    }
    BbStats::boot_bake_phase.store(0u, std::memory_order_release);
    BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
    BbStats::boot_bake_total.store(0u, std::memory_order_relaxed);
    return true;
}
#endif

int PipelineCache::BakeAllGameShadersImpl(const std::filesystem::path& game_dir, bool close_store,
                                          bool report_boot_ui) {
    const auto t_start = std::chrono::steady_clock::now();
    std::filesystem::path base_dir;
    std::filesystem::path patch_root;
    ResolveGameAndPatchRoots(game_dir, base_dir, patch_root);
    const auto shader_dir = base_dir / "dvdroot_ps4" / "shader";
    if (!std::filesystem::exists(shader_dir)) {
        std::fprintf(stderr, "[BB-BAKE] ERROR: shader directory not found: %s\n",
                     shader_dir.string().c_str());
        std::fflush(stderr);
        return 1;
    }

    const auto cache_root = Common::FS::GetUserPath(Common::FS::PathType::CacheDir);
    CleanupObsoleteCacheFiles(cache_root);
    RecipeCatalog::Get().Initialize();

    static constexpr const char* kBundles[] = {
        "gxshader.shaderbnd.dcx",         "gxgui.shaderbnd.dcx",
        "gxposteffect.shaderbnd.dcx",     "gxrenderershader.shaderbnd.dcx",
        "gxdecal.shaderbnd.dcx",          "gxffxshader.shaderbnd.dcx",
        "gxflvershader.shaderbnd.dcx",
    };

    std::printf("[BB-BAKE] SCANNING dir=\"%s\"\n", shader_dir.string().c_str());
    std::fflush(stdout);

    std::vector<ParsedOrbShader> cs_list;
    std::vector<ParsedOrbShader> ps_list;
    std::vector<ParsedOrbShader> vs_list;
    std::unordered_map<u64, size_t> cs_by_hash;
    std::unordered_map<u64, size_t> ps_by_hash;
    std::unordered_map<u64, size_t> vs_by_hash;
    std::unordered_map<std::string, u64> stem_vs_hash;
    std::unordered_map<std::string, u64> stem_ps_hash;

    const auto patch_shader_dir =
        patch_root.empty() ? std::filesystem::path{} : (patch_root / "dvdroot_ps4" / "shader");
    for (const char* bname : kBundles) {
        std::error_code bec;
        auto bpath = shader_dir / bname;
        if (!patch_shader_dir.empty() && std::filesystem::exists(patch_shader_dir / bname, bec)) {
            bpath = patch_shader_dir / bname;
        }
        if (!std::filesystem::exists(bpath, bec)) {
            continue;
        }
        std::vector<u8> bnd_bytes;
        if (!LoadDcxFile(bpath, bnd_bytes)) {
            continue;
        }
        std::string short_bundle = bname;
        if (const auto dot = short_bundle.find('.'); dot != std::string::npos) {
            short_bundle.resize(dot);
        }
        std::vector<BndShaderEntry> entries;
        if (!ParseBnd4Entries(short_bundle, bnd_bytes, entries)) {
            continue;
        }
        for (const auto& e : entries) {
            ParsedOrbShader parsed{};
            if (!ParseOrbContainer(e, parsed)) {
                continue;
            }
            const std::string qualified_stem = short_bundle + ":" + parsed.stem;
            if (parsed.container_stage == 1) {
                stem_vs_hash[qualified_stem] = parsed.hash;
                if (!vs_by_hash.contains(parsed.hash)) {
                    vs_by_hash[parsed.hash] = vs_list.size();
                    vs_list.push_back(std::move(parsed));
                }
            } else if (parsed.container_stage == 2) {
                stem_ps_hash[qualified_stem] = parsed.hash;
                if (!ps_by_hash.contains(parsed.hash)) {
                    ps_by_hash[parsed.hash] = ps_list.size();
                    ps_list.push_back(std::move(parsed));
                }
            } else if (parsed.container_stage == 4) {
                if (!cs_by_hash.contains(parsed.hash)) {
                    cs_by_hash[parsed.hash] = cs_list.size();
                    cs_list.push_back(std::move(parsed));
                }
            }
        }
    }
    ScanEmbeddedEbootShaders(base_dir, patch_root, cs_list, ps_list, vs_list, cs_by_hash,
                             ps_by_hash, vs_by_hash);

    // Link paired VS <-> PS by bundle-qualified BND4 stem so PS interpolants & VS descriptor start offsets match.
    struct PassPairEntry {
        u64 v_hash;
        u64 p_hash;
        std::string bundle;
    };
    std::unordered_map<u64, u64> ps_to_vs_pair;
    std::unordered_map<u64, u64> vs_to_ps_pair;
    std::vector<PassPairEntry> pass_pairs;
    for (const auto& [qstem, v_hash] : stem_vs_hash) {
        if (const auto pit = stem_ps_hash.find(qstem); pit != stem_ps_hash.end()) {
            ps_to_vs_pair.try_emplace(pit->second, v_hash);
            vs_to_ps_pair.try_emplace(v_hash, pit->second);
            const auto colon = qstem.find(':');
            pass_pairs.push_back({
                .v_hash = v_hash,
                .p_hash = pit->second,
                .bundle = (colon != std::string::npos) ? qstem.substr(0, colon) : std::string{},
            });
        }
    }

    const size_t total_shaders = cs_list.size() + ps_list.size() + vs_list.size();
    if (total_shaders == 0) {
        std::fprintf(stderr, "[BB-BAKE] ERROR: no shaders found in %s\n",
                     shader_dir.string().c_str());
        return 1;
    }

    // Unlock full multi-core CPU affinity for shader baker workers (parent MOMainThread may be
    // pinned to a 1-2 core critical mask by BbThreads::ApplyProcessThreadTopology()).
#ifdef _WIN32
    {
        DWORD_PTR proc_mask = 0, sys_mask = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask != 0) {
            SetThreadAffinityMask(GetCurrentThread(), proc_mask);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    }
#else
    {
        cpu_set_t all_cpus;
        CPU_ZERO(&all_cpus);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            CPU_SET(cpu, &all_cpus);
        }
        ::sched_setaffinity(0, sizeof(all_cpus), &all_cpus);
    }
#endif

    const u32 num_threads = std::clamp(std::thread::hardware_concurrency(), 2u, 24u);
    const auto gpu_props = instance.GetPhysicalDevice().getProperties();
    BbCrashBlackBox::EnsureWin32UnhandledFilter();
    // Separate driver PSO compilation concurrency from our thread-safe C++ SPIR-V recompiler:
    // Windows NVIDIA nvgpucomp64.dll (especially Blackwell / 621.xx) allocates large per-thread
    // compiler arenas and can fault inside shared VkPipelineCache / slab decommit paths when
    // multiple threads invoke vkCreateGraphicsPipelines simultaneously. Each PSO worker also uses
    // its own private VkPipelineCache merged once after joining (Vulkan best practice).
    u32 default_pso_threads = std::min(num_threads, 8u);
#ifdef _WIN32
    if (gpu_props.vendorID == 0x10deu) {
        const std::string_view dev_name{gpu_props.deviceName.data()};
        const bool is_blackwell =
            (gpu_props.deviceID >= 0x2b00u && gpu_props.deviceID <= 0x2fffu) ||
            dev_name.find("RTX 50") != std::string_view::npos;
        default_pso_threads = is_blackwell ? 1u : std::min(num_threads, 4u);
    }
#endif
    u32 pso_threads = default_pso_threads;
    if (const char* env = std::getenv("BB_BAKE_PSO_THREADS"); env && env[0]) {
        const int parsed = std::atoi(env);
        if (parsed >= 1) {
            pso_threads = std::clamp(static_cast<u32>(parsed), 1u, num_threads);
        }
    }
    const bool log_pso_breadcrumbs =
        (pso_threads == 1u) ||
        (std::getenv("BB_BAKE_LOG_PSO") != nullptr && std::getenv("BB_BAKE_LOG_PSO")[0] == '1');
    if (close_store) {
        SuppressBakeCrashDumps();
    }
    const std::string quarantine_tag = MakeBakeQuarantineTag(gpu_props);
    BakeQuarantineState quarantine = LoadBakeQuarantine(cache_root, quarantine_tag);
    // Recover any stale bake_inflight.txt left by an earlier hard driver crash (e.g. direct
    // CLI `--bake-shaders` invocation without a supervising runner).
    {
        const auto stale_inflight = BakeInflightPath(cache_root);
        std::error_code ec;
        if (std::filesystem::exists(stale_inflight, ec)) {
            std::string stale_line;
            {
                std::ifstream inf(stale_inflight);
                if (inf.is_open()) {
                    std::getline(inf, stale_line);
                    while (!stale_line.empty() &&
                           (stale_line.back() == '\r' || stale_line.back() == '\n')) {
                        stale_line.pop_back();
                    }
                }
            }
            std::filesystem::remove(stale_inflight, ec);
            u64 stale_key = 0;
            if (!stale_line.empty() && ParseBakeKeyHex(stale_line, stale_key) &&
                !quarantine.pso_keys.contains(stale_key)) {
                if (AppendBakeQuarantineLine(cache_root, quarantine_tag, stale_line, 0xC0000409u)) {
                    quarantine.NoteLine(stale_line);
                    std::printf("[BB-BAKE] RECOVERED crashed PSO from previous run (%s) — "
                                "quarantined\n",
                                stale_line.c_str());
                    std::fflush(stdout);
                }
            }
        }
    }
    const bool enable_inflight_checkpoint =
#ifdef _WIN32
        (gpu_props.vendorID == 0x10deu || pso_threads == 1u) ||
#endif
        (std::getenv("BB_BAKE_CHECKPOINT") != nullptr &&
         std::getenv("BB_BAKE_CHECKPOINT")[0] == '1');
    BakeInflightCheckpoint inflight_cp;
    inflight_cp.Open(BakeInflightPath(cache_root), enable_inflight_checkpoint);
    if (!quarantine.pso_keys.empty() || !quarantine.ps_hashes.empty()) {
        std::printf(
            "[BB-BAKE] Quarantine active: skipping %zu previously driver-crashing PSO(s) and "
            "%zu repeat-crashing PS hash(es)\n",
            quarantine.pso_keys.size(), quarantine.ps_hashes.size());
        std::fflush(stdout);
    }

    auto make_worker_caches = [&](u32 count) {
        std::vector<vk::UniquePipelineCache> caches;
        caches.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            auto [res, cache] = instance.GetDevice().createPipelineCacheUnique({});
            if (res == vk::Result::eSuccess) {
                caches.push_back(std::move(cache));
            } else {
                caches.emplace_back();
            }
        }
        return caches;
    };
    auto merge_worker_caches = [&](std::vector<vk::UniquePipelineCache>& caches) {
        std::vector<vk::PipelineCache> raw;
        raw.reserve(caches.size());
        for (const auto& c : caches) {
            if (c) {
                raw.push_back(*c);
            }
        }
        if (!raw.empty() && pipeline_cache) {
            (void)instance.GetDevice().mergePipelineCaches(*pipeline_cache, raw);
        }
        caches.clear();
    };

    std::printf(
        "[BB-BAKE] START total=%zu (cs=%zu ps=%zu vs=%zu pairs=%zu) threads=%u pso_threads=%u "
        "gpu=\"%s\"\n",
        total_shaders, cs_list.size(), ps_list.size(), vs_list.size(), pass_pairs.size(),
        num_threads, pso_threads, gpu_props.deviceName.data());
    std::fflush(stdout);
    BbCrashBlackBox::RecordEventFmt(
        "BAKE", "START total=%zu threads=%u pso_threads=%u gpu=%s", total_shaders, num_threads,
        pso_threads, gpu_props.deviceName.data());

    struct BakeWorkerScope {
        u32 idx;
        BakeWorkerScope(const BbCrashBlackBox::BakeWorkerInfo& info) : idx(info.worker_idx) {
            BbCrashBlackBox::SetBakeWorkerState(info);
        }
        ~BakeWorkerScope() { BbCrashBlackBox::ClearBakeWorkerState(idx); }
    };

    std::atomic<size_t> done_count{0};
    std::atomic<size_t> spv_built{0};
    std::atomic<size_t> spv_cached{0};
    std::atomic<size_t> cs_pso_built{0};
    std::atomic<size_t> gfx_pso_built{0};
    std::atomic<u32> last_reported_pct{0};
    std::mutex commit_mutex;
    std::mutex print_mutex;
    const auto make_spv_io = [](const std::vector<u32>& raw_spv,
                                const std::vector<u32>& opt_spv) noexcept -> Program::SpirvIoInfo {
        Program::SpirvIoInfo io{};
        const auto& active = !opt_spv.empty() ? opt_spv : raw_spv;
        if (active.size() >= 5) {
            PipelineStore::ScanSpirvInterfaceLocations(active, io.in_loc_mask, io.out_loc_mask,
                                                       &io.has_cldist, &io.uses_motion_set1);
            if (!io.has_cldist && !raw_spv.empty() && !opt_spv.empty()) {
                u64 tmp_in = 0;
                u64 tmp_out = 0;
                PipelineStore::ScanSpirvInterfaceLocations(raw_spv, tmp_in, tmp_out,
                                                           &io.has_cldist);
            }
            io.valid = true;
        }
        return io;
    };

    const char* ui_stdout_env = std::getenv("BB_BAKE_BOOTUI");
    const bool emit_boot_ui_stdout = report_boot_ui && ui_stdout_env && ui_stdout_env[0] == '1';
    std::atomic<u64> last_ui_emit_ns{0};
    const auto emit_boot_ui_line = [&](bool force) {
        if (!emit_boot_ui_stdout) {
            return;
        }
        const u64 now_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        if (!force) {
            const u64 prev_ns = last_ui_emit_ns.load(std::memory_order_relaxed);
            if (now_ns > prev_ns && (now_ns - prev_ns) < 25'000'000ULL) {
                return;
            }
        }
        last_ui_emit_ns.store(now_ns, std::memory_order_relaxed);
        std::scoped_lock lk{print_mutex};
        std::printf("[BB-BAKE] UI phase=%u pct=%u done=%u total=%u\n",
                    BbStats::boot_bake_phase.load(std::memory_order_relaxed),
                    BbStats::boot_bake_pct.load(std::memory_order_relaxed),
                    BbStats::boot_bake_done.load(std::memory_order_relaxed),
                    BbStats::boot_bake_total.load(std::memory_order_relaxed));
        std::fflush(stdout);
    };

    const auto set_boot_pct = [&](u32 pct, bool force_emit = false) {
        if (!report_boot_ui) {
            return;
        }
        pct = std::min(pct, 100u);
        u32 prev = BbStats::boot_bake_pct.load(std::memory_order_relaxed);
        while (pct > prev && !BbStats::boot_bake_pct.compare_exchange_weak(
                                 prev, pct, std::memory_order_relaxed)) {
        }
        emit_boot_ui_line(force_emit);
    };

    // Determine how many base shaders are missing so incremental updates allocate smooth UI weight.
    size_t missing_base_shaders = 0;
    for (const auto& s : cs_list) missing_base_shaders += program_cache.contains(s.hash) ? 0u : 1u;
    for (const auto& s : ps_list) missing_base_shaders += program_cache.contains(s.hash) ? 0u : 1u;
    for (const auto& s : vs_list) missing_base_shaders += program_cache.contains(s.hash) ? 0u : 1u;

    const u32 phase1_start_pct =
        report_boot_ui ? BbStats::boot_bake_pct.load(std::memory_order_relaxed) : 0u;
    const u32 phase1_end_pct =
        (missing_base_shaders > 0) ? std::max(phase1_start_pct, 36u) : phase1_start_pct;
    if (report_boot_ui && missing_base_shaders > 0) {
        BbStats::boot_bake_phase.store(1u, std::memory_order_release);
        BbStats::boot_bake_total.store(static_cast<u32>(total_shaders), std::memory_order_relaxed);
        BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
        emit_boot_ui_line(true);
    }

    const auto report_progress = [&](const char* phase_name, bool force = false) {
        const size_t cur = done_count.load(std::memory_order_relaxed);
        if (report_boot_ui && missing_base_shaders > 0 && phase1_end_pct > phase1_start_pct) {
            BbStats::boot_bake_done.store(static_cast<u32>(cur), std::memory_order_relaxed);
            const u32 ui_pct =
                phase1_start_pct +
                static_cast<u32>((cur * (phase1_end_pct - phase1_start_pct)) /
                                 std::max<size_t>(1, total_shaders));
            set_boot_pct(ui_pct);
        }
        const u32 pct =
            total_shaders > 0
                ? static_cast<u32>(std::min<size_t>(100, (cur * 100) / total_shaders))
                : 100u;
        if (!force && pct <= last_reported_pct.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lk{print_mutex};
        if (!force && pct <= last_reported_pct.load(std::memory_order_relaxed)) {
            return;
        }
        last_reported_pct.store(pct, std::memory_order_relaxed);
        std::printf(
            "[BB-BAKE] PROGRESS pct=%u done=%zu total=%zu spv_built=%zu cached=%zu pso=%zu "
            "phase=%s\n",
            pct, cur, total_shaders, spv_built.load(std::memory_order_relaxed),
            spv_cached.load(std::memory_order_relaxed),
            cs_pso_built.load(std::memory_order_relaxed) +
                gfx_pso_built.load(std::memory_order_relaxed),
            phase_name);
        std::fflush(stdout);
    };

    const auto compile_batch = [&](const std::vector<ParsedOrbShader>& list, const char* phase_name,
                                   bool is_vs_phase) {
        const bool has_cs_pso = !list.empty() && list[0].container_stage == 4;
        const u32 batch_threads = has_cs_pso ? pso_threads : num_threads;
        auto local_caches = has_cs_pso ? make_worker_caches(batch_threads)
                                       : std::vector<vk::UniquePipelineCache>{};
        std::atomic<size_t> next_idx{0};
        auto worker_fn = [&](u32 tid) {
            const vk::PipelineCache worker_cache =
                (has_cs_pso && tid < local_caches.size() && local_caches[tid]) ? *local_caches[tid]
                                                                               : *pipeline_cache;
            Shader::Pools local_pools;
            auto env = std::make_unique<SyntheticStageEnv>();
            for (;;) {
                if (prewarm_cancel.load(std::memory_order_relaxed)) {
                    break;
                }
                const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= list.size()) {
                    break;
                }
                const auto& sh = list[idx];
                bool already_have = false;
                {
                    std::scoped_lock lk{commit_mutex};
                    already_have = program_cache.contains(sh.hash);
                }
                if (already_have) {
                    spv_cached.fetch_add(1, std::memory_order_relaxed);
                    done_count.fetch_add(1, std::memory_order_relaxed);
                    report_progress(phase_name);
                    continue;
                }

                env->Build(sh);
                const ParsedOrbShader* paired_vs = nullptr;
                Shader::Backend::Bindings start_bnd{};
                if (sh.container_stage == 2) {
                    if (const auto vit = ps_to_vs_pair.find(sh.hash); vit != ps_to_vs_pair.end()) {
                        if (const auto v_idx_it = vs_by_hash.find(vit->second);
                            v_idx_it != vs_by_hash.end()) {
                            paired_vs = &vs_list[v_idx_it->second];
                        }
                    }
                } else if (is_vs_phase) {
                    if (const auto pit = vs_to_ps_pair.find(sh.hash); pit != vs_to_ps_pair.end()) {
                        std::scoped_lock lk{commit_mutex};
                        if (const auto p_found = program_cache.find(pit->second);
                            p_found != program_cache.end()) {
                            p_found->second->info.AddBindings(start_bnd);
                        }
                    }
                }

                const HwStage hw_st = (sh.container_stage == 4)   ? HwStage::Compute
                                      : (sh.container_stage == 2) ? HwStage::Fragment
                                                                  : HwStage::Vertex;
                const SwStage sw_st = (sh.container_stage == 4)   ? SwStage::Compute
                                      : (sh.container_stage == 2) ? SwStage::Fragment
                                                                  : SwStage::Vertex;

                Shader::ShaderParams params{
                    .user_data = env->user_data,
                    .code = sh.code,
                    .hash = sh.hash,
                };
                auto rt_info = BuildSyntheticRuntimeInfo(sh, instance, paired_vs);
                Shader::Info info(hw_st, sw_st, params);
                auto run_bnd = start_bnd;
                std::vector<u32> raw_spv;
                std::vector<u32> opt_spv;
                vk::ShaderModule mod = CompileModuleRaw(
                    local_pools, info, rt_info, sh.code, 0, run_bnd, &raw_spv,
                    Shader::Backend::SPIRV::SpirvOptEnabled() ? &opt_spv : nullptr);
                const bool ok = static_cast<bool>(mod);

                if (ok) {
                    auto spec = Shader::StageSpecialization(info, rt_info, profile, start_bnd);

                    // Pre-bake secondary HDR/LDR attachment specialization (`_1`) for single-MRT
                    // full-screen passes (SSR, Deferred PBR, PostFX) that cannot skip asynchronously.
                    vk::ShaderModule mod1{};
                    Shader::StageSpecialization spec1{};
                    Shader::Info info1(hw_st, sw_st, params);
                    std::vector<u32> raw_spv1, opt_spv1;
                    const bool want_alt_fs =
                        (sh.container_stage == 2) && ((sh.ps_col_fmt & ~0xFu) == 0u) &&
                        ((sh.ps_col_fmt & 0xFu) != 0u) &&
                        (sh.bundle == "gxrenderershader" || sh.bundle == "gxposteffect");
                    if (want_alt_fs) {
                        auto rt_alt = rt_info;
                        if (sh.bundle == "gxrenderershader") {
                            // Dual-HDR MRT0+MRT1 bound (SSR & Deferred lighting passes where cb1 is bound with export=0)
                            auto& cb1 = rt_alt.hw.fs.color_buffers[1];
                            cb1.data_format = Gcn::DataFormat::Format16_16_16_16;
                            cb1.num_format = Gcn::NumberFormat::Float;
                            cb1.export_format = Gcn::ShaderExportFormat::Zero;
                            cb1.swizzle = Gcn::IdentityMapping;
                        } else {
                            // LDR RGBA8 Unorm post-FX pass
                            auto& cb0 = rt_alt.hw.fs.color_buffers[0];
                            cb0.data_format = Gcn::DataFormat::Format8_8_8_8;
                            cb0.num_format = Gcn::NumberFormat::Unorm;
                            cb0.swizzle = Gcn::IdentityMapping;
                        }
                        auto run_bnd1 = start_bnd;
                        mod1 = CompileModuleRaw(
                            local_pools, info1, rt_alt, sh.code, 1, run_bnd1, &raw_spv1,
                            Shader::Backend::SPIRV::SpirvOptEnabled() ? &opt_spv1 : nullptr);
                        if (mod1) {
                            spec1 = Shader::StageSpecialization(info1, rt_alt, profile, start_bnd);
                        }
                    }

                    std::unique_ptr<ComputePipeline> built_cs;
                    ComputePipelineKey cs_key{};
                    ComputePipeline::SerializationSupport cs_sdata{};
                    if (sh.container_stage == 4) {
                        cs_key.value = HashCombine(sh.hash, 0);
                        bool have_cs = false;
                        {
                            std::scoped_lock lk{commit_mutex};
                            have_cs = compute_pipelines.contains(cs_key);
                        }
                        if (!have_cs) {
                            BbCrashBlackBox::BakeWorkerInfo wi{};
                            wi.worker_idx = tid;
                            wi.phase = "base_cs";
                            wi.recipe_idx = static_cast<u32>(idx);
                            wi.stage_mask = (1u << static_cast<u32>(SwStage::Compute));
                            wi.cs_hash = sh.hash;
                            wi.aux_flags = (tid < local_caches.size() && local_caches[tid]) ? 8u : 0u;
                            BakeWorkerScope worker_scope{wi};
                            try {
                                built_cs = std::make_unique<ComputePipeline>(
                                    instance, scheduler, desc_heap, profile, worker_cache,
                                    cs_key, info, mod, cs_sdata, false, /*allow_failure=*/true);
                            } catch (const std::exception&) {
                                built_cs.reset();
                            }
                        }
                    }

                    {
                        std::scoped_lock lk{commit_mutex};
                        Program* committed_prog = nullptr;
                        if (auto existing_it = program_cache.find(sh.hash);
                            existing_it == program_cache.end()) {
                            auto new_prog = std::make_unique<Program>();
                            new_prog->info = std::move(info);
                            new_prog->info.user_data = {};
                            new_prog->info.last_flat_ud_epoch = 0;
                            new_prog->info.last_flat_inv_epoch = 0;
                            spec.info = &new_prog->info;
                            spec.NormalizeUnboundDefaults(profile);
                            const u64 spec_digest0 = PipelineStore::ComputeDiskStageDigest(
                                new_prog->info, spec, profile);
                            const auto spv_io = make_spv_io(raw_spv, opt_spv);
                            if (!raw_spv.empty()) {
                                PipelineStore::SaveShaderBinary(std::move(raw_spv), sh.hash, 0,
                                                                spec_digest0);
                            }
                            if (!opt_spv.empty()) {
                                PipelineStore::SaveOptShaderBinary(std::move(opt_spv), sh.hash, 0,
                                                                   spec_digest0);
                            }
                            const u64 perm_hash = HashCombine(sh.hash, 0);
                            PipelineStore::SaveShaderMeta(new_prog->info, spec, perm_hash, 0,
                                                          spec_digest0, false);
                            new_prog->AddPermut(mod, std::move(spec), spv_io, spec_digest0,
                                                new_prog->info.PureCubeSamplerMask());
                            if (mod1) {
                                spec1.info = &new_prog->info;
                                spec1.NormalizeUnboundDefaults(profile);
                                if (spec1 == new_prog->modules[0].spec) {
                                    instance.GetDevice().destroyShaderModule(mod1);
                                } else {
                                    const u64 spec_digest1 =
                                        PipelineStore::ComputeDiskStageDigest(info1, spec1,
                                                                              profile);
                                    const auto spv_io1 = make_spv_io(raw_spv1, opt_spv1);
                                    if (!raw_spv1.empty()) {
                                        PipelineStore::SaveShaderBinary(std::move(raw_spv1), sh.hash,
                                                                        1, spec_digest1);
                                    }
                                    if (!opt_spv1.empty()) {
                                        PipelineStore::SaveOptShaderBinary(std::move(opt_spv1),
                                                                           sh.hash, 1,
                                                                           spec_digest1);
                                    }
                                    const u64 perm_hash1 = HashCombine(sh.hash, 1);
                                    PipelineStore::SaveShaderMeta(info1, spec1, perm_hash1, 1,
                                                                  spec_digest1, false);
                                    new_prog->AddPermut(mod1, std::move(spec1), spv_io1,
                                                        spec_digest1,
                                                        info1.PureCubeSamplerMask());
                                }
                            }
                            new_prog->info_template = std::make_unique<Shader::Info>(new_prog->info);
                            committed_prog = new_prog.get();
                            program_cache.emplace(sh.hash, std::move(new_prog));
                            DirectShaders::NoteProgramCreated(sh.hash, committed_prog);
                            spv_built.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            committed_prog = existing_it->second.get();
                            instance.GetDevice().destroyShaderModule(mod);
                            if (mod1) {
                                instance.GetDevice().destroyShaderModule(mod1);
                            }
                        }
                        if (built_cs && committed_prog && !compute_pipelines.contains(cs_key)) {
                            // Rebind from moved-from stack `info` to permanent `committed_prog->info`.
                            built_cs->SetStageInfo(static_cast<u32>(SwStage::Compute),
                                                   &committed_prog->info);
                            const u64 cs_digest =
                                !committed_prog->modules.empty()
                                    ? committed_prog->modules[0].spec_digest
                                    : 0ULL;
                            PipelineStore::SaveCompute(cs_key, cs_sdata, cs_digest, false);
                            compute_pipelines.emplace(cs_key, std::move(built_cs));
                            cs_pso_built.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                done_count.fetch_add(1, std::memory_order_relaxed);
                report_progress(phase_name);
            }
        };

        std::vector<std::thread> workers;
        workers.reserve(batch_threads);
        for (u32 t = 0; t < batch_threads; ++t) {
            workers.emplace_back(worker_fn, t);
        }
        for (auto& w : workers) {
            w.join();
        }
        if (has_cs_pso) {
            merge_worker_caches(local_caches);
        }
    };

    // Phase 1: Compute Shaders (all 38 CS -> SPIR-V + ComputePipeline VkPipeline)
    compile_batch(cs_list, "compute", false);
    // Phase 2: Pixel Shaders (all 1,346 PS -> SPIR-V, establishing exact descriptor offsets)
    compile_batch(ps_list, "fragment", false);
    // Phase 3: Vertex Shaders (all VS -> SPIR-V using paired PS descriptor offsets)
    compile_batch(vs_list, "vertex", true);

    // Phase 3.5: Pre-bake runtime shader permutations from RecipeCatalog (`data/shader_recipes.bbrc`).
    std::atomic<size_t> recipe_perm_built{0};
    std::atomic<size_t> recipe_pso_built{0};
    std::atomic<size_t> pso_skipped{0};
    std::unordered_map<u64, u64> perm_hash_remap;
    {
        const auto& stage_recipes = RecipeCatalog::Get().GetStageRecipes();
        if (!stage_recipes.empty()) {
            // Map every known pgm_hash -> parsed shader entry from local game archives.
            std::unordered_map<u64, const ParsedOrbShader*> shader_by_hash;
            shader_by_hash.reserve(cs_list.size() + ps_list.size() + vs_list.size());
            for (const auto& s : cs_list) shader_by_hash.try_emplace(s.hash, &s);
            for (const auto& s : ps_list) shader_by_hash.try_emplace(s.hash, &s);
            for (const auto& s : vs_list) shader_by_hash.try_emplace(s.hash, &s);

            // Snapshot already-present stage digests so we only compile genuinely missing perms.
            std::unordered_set<u64> existing_digests;
            for (const auto& [h, prog] : program_cache) {
                if (!prog) continue;
                for (const auto& m : prog->modules) {
                    if (!m.module) continue;
                    existing_digests.insert(RecipeCatalog::ComputeCanonicalStageDigest(
                        h, prog->info.hw_stage, prog->info.sw_stage, m.spec));
                }
            }

            struct PendingPermJob {
                const ParsedOrbShader* sh;
                const RecipeCatalog::StageRecipe* rec;
            };
            std::vector<PendingPermJob> perm_jobs;
            for (const auto& rec : stage_recipes) {
                bool covered = existing_digests.contains(rec.spec_digest);
                if (const auto pit = program_cache.find(rec.pgm_hash);
                    pit != program_cache.end() && pit->second) {
                    if (covered) {
                        for (size_t i = 0; i < pit->second->modules.size(); ++i) {
                            const auto& m = pit->second->modules[i];
                            if (m.module &&
                                RecipeCatalog::ComputeCanonicalStageDigest(
                                    rec.pgm_hash, pit->second->info.hw_stage,
                                    pit->second->info.sw_stage, m.spec) == rec.spec_digest) {
                                const u64 actual_h = HashCombine(rec.pgm_hash, i);
                                if (actual_h != rec.perm_hash) {
                                    perm_hash_remap[rec.perm_hash] = actual_h;
                                }
                                break;
                            }
                        }
                    } else if (!IsRecipeResourceLayoutCompatible(pit->second->info, rec)) {
                        covered = true;
                    } else {
                        for (size_t i = 0; i < pit->second->modules.size(); ++i) {
                            const auto& m = pit->second->modules[i];
                            if (m.module && StageSpecCoversRecipe(m.spec, rec.spec)) {
                                const u64 actual_h = HashCombine(rec.pgm_hash, i);
                                if (actual_h != rec.perm_hash) {
                                    perm_hash_remap[rec.perm_hash] = actual_h;
                                }
                                covered = true;
                                break;
                            }
                        }
                    }
                }
                if (covered) {
                    continue;
                }
                const auto sit = shader_by_hash.find(rec.pgm_hash);
                if (sit == shader_by_hash.end()) {
                    continue;
                }
                perm_jobs.push_back({sit->second, &rec});
            }

            // Sort by (pgm_hash, perm_idx) so multi-perm insertions preserve deterministic ordering.
            std::ranges::sort(perm_jobs, [](const PendingPermJob& a, const PendingPermJob& b) {
                if (a.rec->pgm_hash != b.rec->pgm_hash) return a.rec->pgm_hash < b.rec->pgm_hash;
                return a.rec->perm_idx < b.rec->perm_idx;
            });

            if (!perm_jobs.empty() && !prewarm_cancel.load(std::memory_order_relaxed)) {
                report_progress("recipe_perms", true);
                const u32 phase2_start_pct =
                    report_boot_ui ? BbStats::boot_bake_pct.load(std::memory_order_relaxed) : 0u;
                const u32 phase2_end_pct =
                    std::max(phase2_start_pct, (missing_base_shaders > 0) ? 56u : 30u);
                std::atomic<size_t> perm_done_cnt{0};
                if (report_boot_ui) {
                    BbStats::boot_bake_phase.store(2u, std::memory_order_release);
                    BbStats::boot_bake_total.store(static_cast<u32>(perm_jobs.size()),
                                                   std::memory_order_relaxed);
                    BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
                    emit_boot_ui_line(true);
                }
                std::atomic<size_t> next_job{0};
                auto perm_worker = [&] {
                    Shader::Pools local_pools;
                    auto env = std::make_unique<SyntheticStageEnv>();
                    for (;;) {
                        if (prewarm_cancel.load(std::memory_order_relaxed)) {
                            break;
                        }
                        const size_t jidx = next_job.fetch_add(1, std::memory_order_relaxed);
                        if (jidx >= perm_jobs.size()) {
                            break;
                        }
                        struct PermTickGuard {
                            std::atomic<size_t>& done_cnt;
                            size_t total;
                            u32 start_pct;
                            u32 end_pct;
                            bool report;
                            decltype(set_boot_pct)& set_pct;
                            ~PermTickGuard() {
                                const size_t cur =
                                    done_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
                                if (report) {
                                    BbStats::boot_bake_done.store(static_cast<u32>(cur),
                                                                  std::memory_order_relaxed);
                                    if (end_pct > start_pct) {
                                        set_pct(start_pct +
                                                static_cast<u32>((cur * (end_pct - start_pct)) /
                                                                 std::max<size_t>(1, total)));
                                    }
                                }
                            }
                        } perm_tick{perm_done_cnt, perm_jobs.size(), phase2_start_pct,
                                    phase2_end_pct, report_boot_ui, set_boot_pct};
                        const auto& job = perm_jobs[jidx];
                        const auto& sh = *job.sh;
                        const auto& rec = *job.rec;

                        env->Build(sh);
                        env->ApplyRecipeOverrides(rec);

                        Shader::ShaderParams params{
                            .user_data = env->user_data,
                            .code = sh.code,
                            .hash = sh.hash,
                        };
                        auto rt_info = PrepareRecipeRuntimeInfo(rec, sh);
                        auto run_bnd = rec.spec.start;
                        Shader::Info info(rec.hw_stage, rec.sw_stage, params);
                        std::vector<u32> raw_spv;
                        std::vector<u32> opt_spv;

                        vk::ShaderModule mod{};
                        Shader::StageSpecialization built_spec{};
                        const Shader::Info* tmpl_info = nullptr;
                        {
                            std::scoped_lock lk{commit_mutex};
                            if (const auto pit = program_cache.find(rec.pgm_hash);
                                pit != program_cache.end() && pit->second) {
                                tmpl_info = pit->second->info_template
                                                ? pit->second->info_template.get()
                                                : &pit->second->info;
                            }
                        }
                        const auto reconciled_flat = BuildReconciledRecipeFlatBuf(
                            tmpl_info, rec, reinterpret_cast<uintptr_t>(env->dummy_mem.data()));
                        {
                            ScopedRecipeReplay replay{rec, &reconciled_flat};
                            mod = CompileModuleRaw(
                                local_pools, info, rt_info, sh.code, rec.perm_idx, run_bnd,
                                &raw_spv,
                                Shader::Backend::SPIRV::SpirvOptEnabled() ? &opt_spv : nullptr);
                            if (mod) {
                                built_spec = Shader::StageSpecialization(info, rt_info, profile,
                                                                         rec.spec.start);
                            }
                        }
                        if (!mod) {
                            continue;
                        }

                        const auto spv_io = make_spv_io(raw_spv, opt_spv);
                        std::scoped_lock lk{commit_mutex};
                        auto pit = program_cache.find(rec.pgm_hash);
                        if (pit == program_cache.end() || !pit->second) {
                            auto new_prog = std::make_unique<Program>();
                            new_prog->info = std::move(info);
                            new_prog->info.user_data = {};
                            new_prog->info.last_flat_ud_epoch = 0;
                            new_prog->info.last_flat_inv_epoch = 0;
                            built_spec.info = &new_prog->info;
                            built_spec.NormalizeUnboundDefaults(profile);
                            const size_t actual_idx = 0;
                            const u64 sd = PipelineStore::ComputeDiskStageDigest(
                                new_prog->info, built_spec, profile);
                            if (!raw_spv.empty()) {
                                PipelineStore::SaveShaderBinary(std::move(raw_spv), rec.pgm_hash,
                                                                actual_idx, sd);
                            }
                            if (!opt_spv.empty()) {
                                PipelineStore::SaveOptShaderBinary(std::move(opt_spv), rec.pgm_hash,
                                                                   actual_idx, sd);
                            }
                            const u64 actual_ph = HashCombine(rec.pgm_hash, actual_idx);
                            PipelineStore::SaveShaderMeta(new_prog->info, built_spec, actual_ph,
                                                          actual_idx, sd, false);
                            new_prog->AddPermut(mod, std::move(built_spec), spv_io, sd,
                                                new_prog->info.PureCubeSamplerMask());
                            new_prog->info_template = std::make_unique<Shader::Info>(new_prog->info);
                            Program* raw_ptr = new_prog.get();
                            program_cache.emplace(rec.pgm_hash, std::move(new_prog));
                            DirectShaders::NoteProgramCreated(rec.pgm_hash, raw_ptr);
                            if (actual_ph != rec.perm_hash) {
                                perm_hash_remap[rec.perm_hash] = actual_ph;
                            }
                            recipe_perm_built.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }

                        auto& prog = *pit->second;
                        built_spec.info = &prog.info;
                        built_spec.NormalizeUnboundDefaults(profile);
                        // Avoid duplicate specialization if another worker already added it.
                        bool dup = false;
                        for (size_t i = 0; i < prog.modules.size(); ++i) {
                            if (prog.modules[i].module && prog.modules[i].spec == built_spec) {
                                const u64 actual_ph = HashCombine(rec.pgm_hash, i);
                                if (actual_ph != rec.perm_hash) {
                                    perm_hash_remap[rec.perm_hash] = actual_ph;
                                }
                                dup = true;
                                break;
                            }
                        }
                        if (dup) {
                            instance.GetDevice().destroyShaderModule(mod);
                            continue;
                        }

                        const size_t actual_idx = prog.NextFreePermIdx();
                        built_spec.info = &prog.info;
                        const u64 sd =
                            PipelineStore::ComputeDiskStageDigest(info, built_spec, profile);
                        if (!raw_spv.empty()) {
                            PipelineStore::SaveShaderBinary(std::move(raw_spv), rec.pgm_hash,
                                                            actual_idx, sd);
                        }
                        if (!opt_spv.empty()) {
                            PipelineStore::SaveOptShaderBinary(std::move(opt_spv), rec.pgm_hash,
                                                               actual_idx, sd);
                        }
                        const u64 actual_ph = HashCombine(rec.pgm_hash, actual_idx);
                        PipelineStore::SaveShaderMeta(info, built_spec, actual_ph, actual_idx, sd,
                                                      false);
                        prog.InsertPermut(mod, std::move(built_spec), actual_idx, spv_io, sd,
                                          info.PureCubeSamplerMask());
                        if (actual_ph != rec.perm_hash) {
                            perm_hash_remap[rec.perm_hash] = actual_ph;
                        }
                        recipe_perm_built.fetch_add(1, std::memory_order_relaxed);
                    }
                };

                std::vector<std::thread> workers;
                workers.reserve(num_threads);
                for (u32 t = 0; t < num_threads; ++t) {
                    workers.emplace_back(perm_worker);
                }
                for (auto& w : workers) {
                    w.join();
                }
            }
        }
    }

    const size_t total_pso_steps =
        (instance.IsVertexInputDynamicState() ? pass_pairs.size() : 0u) +
        (instance.IsVertexInputDynamicState() ? RecipeCatalog::Get().GetGraphicsPsoRecipes().size()
                                              : 0u) +
        RecipeCatalog::Get().GetComputePsoRecipes().size();
    const u32 phase3_start_pct =
        report_boot_ui ? BbStats::boot_bake_pct.load(std::memory_order_relaxed) : 0u;
    const u32 phase3_end_pct = std::max(phase3_start_pct, 96u);
    std::atomic<size_t> pso_steps_done{0};
    if (report_boot_ui && total_pso_steps > 0) {
        BbStats::boot_bake_phase.store(3u, std::memory_order_release);
        BbStats::boot_bake_total.store(static_cast<u32>(total_pso_steps),
                                       std::memory_order_relaxed);
        BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
        emit_boot_ui_line(true);
    }
    const auto note_pso_step = [&] {
        const size_t cur = pso_steps_done.fetch_add(1, std::memory_order_relaxed) + 1;
        if (report_boot_ui) {
            BbStats::boot_bake_done.store(static_cast<u32>(cur), std::memory_order_relaxed);
            if (phase3_end_pct > phase3_start_pct) {
                set_boot_pct(phase3_start_pct +
                             static_cast<u32>((cur * (phase3_end_pct - phase3_start_pct)) /
                                              std::max<size_t>(1, total_pso_steps)));
            }
        }
    };

    // Persist all Phase 1-3.5 SPIR-V/meta blobs + profile.bin BEFORE entering driver PSO
    // compilation so a fatal driver fault during Phase 4 / 4.5 (e.g. Blackwell 0xC0000409)
    // preserves 100% of compiled shaders and allows instant checkpoint resume (refs #31).
    SaveProfile();
    BbCache::BlobStore::Instance().Flush();

    // Lightweight dedup key set for standalone `--bake-shaders` (`close_store == true`):
    // allows destroying each temporary VkPipeline immediately after SaveGraphics() so the
    // driver never holds 3,000+ live compiled PSOs in VRAM/compiler-heap simultaneously.
    std::unordered_set<GraphicsPipelineKey> baked_gfx_keys;
    {
        std::shared_lock gr_lk{graphics_pipelines_mutex};
        baked_gfx_keys.reserve(graphics_pipelines.size() + 4096);
        for (const auto& [k, _] : graphics_pipelines) {
            baked_gfx_keys.insert(k);
        }
    }

    // Phase 4: Pre-warm driver VkPipelineCache with paired VS+PS GraphicsPipelines for core/decal/VFX passes.
    if (instance.IsVertexInputDynamicState() && !pass_pairs.empty() &&
        !prewarm_cancel.load(std::memory_order_relaxed)) {
        auto local_caches = make_worker_caches(pso_threads);
        std::atomic<size_t> next_pair{0};
        auto pso_worker = [&](u32 tid) {
            const vk::PipelineCache worker_cache =
                (tid < local_caches.size() && local_caches[tid]) ? *local_caches[tid]
                                                                 : *pipeline_cache;
            for (;;) {
                if (prewarm_cancel.load(std::memory_order_relaxed)) {
                    break;
                }
                const size_t idx = next_pair.fetch_add(1, std::memory_order_relaxed);
                if (idx >= pass_pairs.size()) {
                    break;
                }
                struct StepGuard {
                    decltype(note_pso_step)& fn;
                    ~StepGuard() { fn(); }
                } step_guard{note_pso_step};
                const auto& pair_entry = pass_pairs[idx];
                const u64 v_hash = pair_entry.v_hash;
                const u64 p_hash = pair_entry.p_hash;
                const Program* vp = nullptr;
                const Program* pp = nullptr;
                {
                    std::scoped_lock lk{commit_mutex};
                    const auto vit = program_cache.find(v_hash);
                    const auto pit = program_cache.find(p_hash);
                    if (vit == program_cache.end() || pit == program_cache.end() ||
                        vit->second->modules.empty() || pit->second->modules.empty()) {
                        continue;
                    }
                    vp = vit->second.get();
                    pp = pit->second.get();
                }
                // Verify VS descriptor start matches PS descriptor end before linking VkPipeline.
                Shader::Backend::Bindings check_bnd{};
                pp->info.AddBindings(check_bnd);
                if (!(vp->modules[0].spec.start == check_bnd)) {
                    continue;
                }
                // Verify VS exports every FS SPIR-V Input Location (VUID-RuntimeSpirv-OpEntryPoint-08743).
                const auto& fs_rt = pp->modules[0].spec.runtime_info.hw.fs;
                const auto& fs_io = pp->modules[0].spv_io;
                const auto& vs_io = vp->modules[0].spv_io;
                bool io_ok = true;
                if (fs_io.valid && vs_io.valid) {
                    if ((fs_io.in_loc_mask & ~vs_io.out_loc_mask) != 0ULL) {
                        io_ok = false;
                    }
                } else {
                    for (u32 inp_i = 0; inp_i < fs_rt.num_inputs; ++inp_i) {
                        const auto& inp = fs_rt.inputs[inp_i];
                        if (!inp.IsDefault() && inp.param_index < 32u) {
                            const auto attr = static_cast<Shader::IR::Attribute>(
                                static_cast<u32>(Shader::IR::Attribute::Param0) + inp.param_index);
                            if (!vp->info.stores.GetAny(attr)) {
                                io_ok = false;
                                break;
                            }
                        }
                    }
                }
                if (!io_ok) {
                    continue;
                }

                const bool is_gui = (pair_entry.bundle == "gxgui");
                const bool is_fullscreen_strip = (!vp->info.has_fetch_shader && !is_gui);
                GraphicsPipelineKey key{};
                key.z_format = Gcn::DepthBuffer::ZFormat::Z32Float;
                key.stencil_format = (pp->info.mrt_mask == 0)
                                         ? Gcn::DepthBuffer::StencilFormat::Invalid
                                         : Gcn::DepthBuffer::StencilFormat::Stencil8;
                key.depth_clamp_enable = 1;
                key.depth_clip_enable = 1;
                key.clip_space = is_gui ? Gcn::ClipSpace::MinusWToW : Gcn::ClipSpace::ZeroToW;
                key.prim_type = is_fullscreen_strip ? Gcn::PrimitiveType::TriangleStrip
                                                    : Gcn::PrimitiveType::TriangleList;
                key.polygon_mode = Gcn::PolygonMode::Fill;
                key.depth_samples = 1;
                key.num_samples = 1;
                key.mrt_mask = pp->info.mrt_mask;
                key.num_color_attachments = std::bit_width(key.mrt_mask);
                key.cb_shader_mask.raw =
                    (key.num_color_attachments >= 8)
                        ? 0xFFFFFFFFu
                        : ((1u << (key.num_color_attachments * 4u)) - 1u);
                key.stage_hashes[static_cast<u32>(SwStage::Fragment)] = HashCombine(p_hash, 0);
                key.stage_hashes[static_cast<u32>(SwStage::Vertex)] = HashCombine(v_hash, 0);
                for (u32 cb = 0; cb < key.num_color_attachments; ++cb) {
                    if ((key.mrt_mask & (1u << cb)) == 0) {
                        continue;
                    }
                    key.color_buffers[cb] =
                        pp->modules[0].spec.runtime_info.hw.fs.color_buffers[cb];
                    key.write_masks[cb] = vk::ColorComponentFlagBits::eR |
                                          vk::ColorComponentFlagBits::eG |
                                          vk::ColorComponentFlagBits::eB |
                                          vk::ColorComponentFlagBits::eA;
                    key.color_samples[cb] = 1;
                }
                const u64 pso_hash = std::hash<GraphicsPipelineKey>{}(key);
                const u64 quarantine_hash = ComputeCanonicalGfxQuarantineHash(key);
                if (quarantine.pso_keys.contains(quarantine_hash) ||
                    quarantine.ps_hashes.contains(p_hash)) {
                    pso_skipped.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                {
                    std::shared_lock gr_lk{graphics_pipelines_mutex};
                    if (baked_gfx_keys.contains(key)) {
                        continue;
                    }
                }
                std::array<const Shader::Info*, MaxShaderStages> infos{};
                std::array<Shader::RuntimeInfo, MaxShaderStages> rts{};
                std::array<vk::ShaderModule, MaxShaderStages> mods{};
                std::array<u64, MaxShaderStages> stage_digests{};
                std::array<u16, MaxShaderStages> stage_cube_masks{};
                infos[static_cast<u32>(SwStage::Fragment)] = &pp->info;
                infos[static_cast<u32>(SwStage::Vertex)] = &vp->info;
                rts[static_cast<u32>(SwStage::Fragment)] = pp->modules[0].spec.runtime_info;
                rts[static_cast<u32>(SwStage::Vertex)] = vp->modules[0].spec.runtime_info;
                mods[static_cast<u32>(SwStage::Fragment)] = pp->modules[0].module;
                mods[static_cast<u32>(SwStage::Vertex)] = vp->modules[0].module;
                stage_digests[static_cast<u32>(SwStage::Fragment)] = pp->modules[0].spec_digest;
                stage_digests[static_cast<u32>(SwStage::Vertex)] = vp->modules[0].spec_digest;
                stage_cube_masks[static_cast<u32>(SwStage::Fragment)] =
                    pp->modules[0].pure_cube_sampler_mask;
                stage_cube_masks[static_cast<u32>(SwStage::Vertex)] =
                    vp->modules[0].pure_cube_sampler_mask;

                GraphicsPipeline::SerializationSupport sdata{};
                std::unique_ptr<GraphicsPipeline> built;
                inflight_cp.Write("pair_gfx", quarantine_hash, idx, v_hash, p_hash, 0ull, 0ull,
                                  0ull, static_cast<u32>(key.prim_type), key.num_color_attachments,
                                  cs_pso_built.load(std::memory_order_relaxed) +
                                      gfx_pso_built.load(std::memory_order_relaxed));
                {
                    BbCrashBlackBox::BakeWorkerInfo wi{};
                    wi.worker_idx = tid;
                    wi.phase = "pair_gfx";
                    wi.recipe_idx = static_cast<u32>(idx);
                    wi.stage_mask = (1u << static_cast<u32>(SwStage::Vertex)) |
                                    (1u << static_cast<u32>(SwStage::Fragment));
                    wi.vs_hash = v_hash;
                    wi.ps_hash = p_hash;
                    wi.prim_type = static_cast<u32>(key.prim_type);
                    wi.patch_cp = key.patch_control_points;
                    wi.num_mrt = key.num_color_attachments;
                    wi.z_format = static_cast<u32>(key.z_format);
                    wi.aux_flags = (tid < local_caches.size() && local_caches[tid]) ? 8u : 0u;
                    BakeWorkerScope worker_scope{wi};
                    try {
                        built = std::make_unique<GraphicsPipeline>(
                            instance, scheduler, desc_heap, profile, key, worker_cache, infos, rts,
                            vp->modules[0].spec.fetch_shader_data, mods, sdata, false,
                            /*allow_failure=*/true);
                        built->SetStagePureCubeSamplerMasks(stage_cube_masks);
                    } catch (const std::exception& e) {
                        if (pso_skipped.fetch_add(1, std::memory_order_relaxed) < 5) {
                            std::printf(
                                "[BB-BAKE] Skipped speculative pair PSO (vs=%08llx ps=%08llx): %s\n",
                                static_cast<unsigned long long>(v_hash),
                                static_cast<unsigned long long>(p_hash), e.what());
                        }
                        continue;
                    }
                }
                {
                    std::scoped_lock lk{commit_mutex};
                    std::unique_lock gr_lk{graphics_pipelines_mutex};
                    if (baked_gfx_keys.insert(key).second) {
                        PipelineStore::SaveGraphics(key, pso_hash, sdata, stage_digests, false);
                        if (!close_store) {
                            graphics_pipelines.emplace(key, std::move(built));
                        }
                        gfx_pso_built.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        };

        std::vector<std::thread> workers;
        workers.reserve(pso_threads);
        for (u32 t = 0; t < pso_threads; ++t) {
            workers.emplace_back(pso_worker, t);
        }
        for (auto& w : workers) {
            w.join();
        }
        merge_worker_caches(local_caches);
    }

    // Phase 4.5: Pre-warm driver VkPipelineCache with GraphicsPipeline recipes from RecipeCatalog.
    {
        const auto& pso_recipes = RecipeCatalog::Get().GetGraphicsPsoRecipes();
        if (instance.IsVertexInputDynamicState() && !pso_recipes.empty()) {
            // Build O(1) lookup from perm_hash -> (Program*, perm_idx).
            std::unordered_map<u64, std::pair<const Program*, size_t>> perm_lookup;
            perm_lookup.reserve(program_cache.size() * 2);
            for (const auto& [h, prog] : program_cache) {
                if (!prog) continue;
                for (size_t i = 0; i < prog->modules.size(); ++i) {
                    if (prog->modules[i].module) {
                        perm_lookup.try_emplace(HashCombine(h, i), prog.get(), i);
                    }
                }
            }

            report_progress("recipe_pso", true);
            BbCrashBlackBox::RecordEventFmt(
                "BAKE", "Phase 4.5 recipe_pso start (gfx=%zu pso_threads=%u)",
                pso_recipes.size(), pso_threads);
            auto local_caches = make_worker_caches(pso_threads);
            std::atomic<size_t> next_rec{0};
            auto recipe_pso_worker = [&](u32 tid) {
                for (;;) {
                    if (prewarm_cancel.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const size_t ridx = next_rec.fetch_add(1, std::memory_order_relaxed);
                    if (ridx >= pso_recipes.size()) {
                        break;
                    }
                    struct StepGuard {
                        decltype(note_pso_step)& fn;
                        ~StepGuard() { fn(); }
                    } step_guard{note_pso_step};
                    const auto& rec = pso_recipes[ridx];
                    // Compute deterministic quarantine key BEFORE perm_hash_remap so quarantine
                    // hits reliably across launches regardless of parallel stage compile order
                    // (fixes Issue #88 11.5 GB CrashDumps loop on Blackwell).
                    const u64 quarantine_hash = ComputeCanonicalGfxQuarantineHash(rec.key);
                    if (quarantine.pso_keys.contains(quarantine_hash)) {
                        pso_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    GraphicsPipelineKey key = CanonicalizeGraphicsPipelineKey(rec.key);
                    for (auto& sh_h : key.stage_hashes) {
                        if (sh_h != 0) {
                            if (const auto rm = perm_hash_remap.find(sh_h);
                                rm != perm_hash_remap.end()) {
                                sh_h = rm->second;
                            }
                        }
                    }
                    const u64 pso_hash = std::hash<GraphicsPipelineKey>{}(key);
                    {
                        std::shared_lock gr_lk{graphics_pipelines_mutex};
                        if (baked_gfx_keys.contains(key)) {
                            continue;
                        }
                    }

                    std::array<const Shader::Info*, MaxShaderStages> infos{};
                    std::array<Shader::RuntimeInfo, MaxShaderStages> rts{};
                    std::array<vk::ShaderModule, MaxShaderStages> mods{};
                    std::array<Program::SpirvIoInfo, MaxShaderStages> spv_ios{};
                    std::array<u64, MaxShaderStages> stage_digests{};
                    std::array<u16, MaxShaderStages> stage_cube_masks{};
                    std::optional<Shader::Gcn::FetchShaderData> fetch_data{};
                    bool all_stages_ready = true;
                    bool has_any_stage = false;
                    Shader::Backend::Bindings check_bnd{};
                    for (u32 s = 0; s < MaxShaderStages; ++s) {
                        const u64 sh_h = key.stage_hashes[s];
                        if (sh_h == 0) {
                            continue;
                        }
                        has_any_stage = true;
                        const auto it = perm_lookup.find(sh_h);
                        if (it == perm_lookup.end()) {
                            all_stages_ready = false;
                            break;
                        }
                        const Program* p = it->second.first;
                        const size_t pidx = it->second.second;
                        if (!(p->modules[pidx].spec.start == check_bnd)) {
                            all_stages_ready = false;
                            break;
                        }
                        const bool key_mv = (key.motion_vectors != 0u);
                        if (s == static_cast<u32>(SwStage::Vertex) &&
                            (p->modules[pidx].spec.runtime_info.hw.vs.motion_vectors != key_mv ||
                             (p->modules[pidx].spv_io.valid &&
                              p->modules[pidx].spv_io.uses_motion_set1 != key_mv))) {
                            all_stages_ready = false;
                            break;
                        }
                        if (s == static_cast<u32>(SwStage::Fragment) &&
                            p->modules[pidx].spec.runtime_info.hw.fs.motion_vectors != key_mv) {
                            all_stages_ready = false;
                            break;
                        }
                        p->info.AddBindings(check_bnd);
                        infos[s] = &p->info;
                        rts[s] = p->modules[pidx].spec.runtime_info;
                        mods[s] = p->modules[pidx].module;
                        spv_ios[s] = p->modules[pidx].spv_io;
                        stage_digests[s] = p->modules[pidx].spec_digest;
                        stage_cube_masks[s] = p->modules[pidx].pure_cube_sampler_mask;
                        if (s == static_cast<u32>(SwStage::Vertex)) {
                            fetch_data = p->modules[pidx].spec.fetch_shader_data;
                        }
                    }
                    if (!has_any_stage || !all_stages_ready ||
                        key.num_color_attachments > Gcn::NUM_COLOR_BUFFERS) {
                        continue;
                    }
                    // Verify every stage-to-stage SPIR-V Location link (VS->TCS, TCS->TES, VS->GS,
                    // and prev->FS including RectList/QuadList aux tessellation passthrough) to
                    // prevent Vulkan UB (VUID-RuntimeSpirv-OpEntryPoint-08743) on strict drivers
                    // (e.g. RTX 5080 Blackwell 621.xx nvgpucomp64.dll, refs #31).
                    auto check_stage_link = [&](u32 src_slot, u32 dst_slot) -> bool {
                        if (!infos[src_slot] || !infos[dst_slot]) {
                            return true;
                        }
                        const auto& src_io = spv_ios[src_slot];
                        const auto& dst_io = spv_ios[dst_slot];
                        if (src_io.valid && dst_io.valid) {
                            return (dst_io.in_loc_mask & ~src_io.out_loc_mask) == 0ULL;
                        }
                        return true;
                    };
                    bool io_ok = true;
                    const u32 vs_slot = static_cast<u32>(SwStage::Vertex);
                    const u32 tcs_slot = static_cast<u32>(SwStage::TessellationControl);
                    const u32 tes_slot = static_cast<u32>(SwStage::TessellationEval);
                    const u32 gs_slot = static_cast<u32>(SwStage::Geometry);
                    const u32 fs_slot = static_cast<u32>(SwStage::Fragment);
                    if (infos[tcs_slot] && !check_stage_link(vs_slot, tcs_slot)) io_ok = false;
                    if (io_ok && infos[tes_slot] && !check_stage_link(tcs_slot, tes_slot)) io_ok = false;
                    if (io_ok && infos[gs_slot] &&
                        !check_stage_link(infos[tes_slot] ? tes_slot : vs_slot, gs_slot)) {
                        io_ok = false;
                    }
                    const u32 prev_slot =
                        infos[gs_slot] ? gs_slot : (infos[tes_slot] ? tes_slot : vs_slot);
                    const Shader::Info* fs_stage = infos[fs_slot];
                    const Shader::Info* prev_stage = infos[prev_slot];
                    if (io_ok && fs_stage && prev_stage) {
                        const auto& fs_io = spv_ios[fs_slot];
                        const auto& prev_io = spv_ios[prev_slot];
                        if (fs_io.valid && prev_io.valid) {
                            if ((fs_io.in_loc_mask & ~prev_io.out_loc_mask) != 0ULL) {
                                io_ok = false;
                            }
                        } else {
                            const auto& fs_rt = rts[fs_slot].hw.fs;
                            for (u32 inp_i = 0; inp_i < fs_rt.num_inputs && inp_i < 32u; ++inp_i) {
                                const auto& inp = fs_rt.inputs[inp_i];
                                if (!inp.IsDefault() && inp.param_index < 32u) {
                                    const auto attr = static_cast<Shader::IR::Attribute>(
                                        static_cast<u32>(Shader::IR::Attribute::Param0) +
                                        inp.param_index);
                                    if (!prev_stage->stores.GetAny(attr)) {
                                        io_ok = false;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (!io_ok) {
                        pso_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    // Build fresh host-native sdata (never carry cross-vendor sdata blindly) and
                    // skip any cross-vendor recipe rejected by the active GPU driver instead of
                    // aborting the boot-splash precompilation bar.
                    GraphicsPipeline::SerializationSupport sdata{};
                    std::unique_ptr<GraphicsPipeline> built;
                    const u64 vs_h =
                        infos[static_cast<u32>(SwStage::Vertex)]
                            ? infos[static_cast<u32>(SwStage::Vertex)]->pgm_hash
                            : 0ull;
                    const u64 ps_h =
                        infos[static_cast<u32>(SwStage::Fragment)]
                            ? infos[static_cast<u32>(SwStage::Fragment)]->pgm_hash
                            : 0ull;
                    if (ps_h != 0ull && quarantine.ps_hashes.contains(ps_h)) {
                        pso_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    const u64 gs_h =
                        infos[static_cast<u32>(SwStage::Geometry)]
                            ? infos[static_cast<u32>(SwStage::Geometry)]->pgm_hash
                            : 0ull;
                    const u64 tcs_h =
                        infos[static_cast<u32>(SwStage::TessellationControl)]
                            ? infos[static_cast<u32>(SwStage::TessellationControl)]->pgm_hash
                            : 0ull;
                    const u64 tes_h =
                        infos[static_cast<u32>(SwStage::TessellationEval)]
                            ? infos[static_cast<u32>(SwStage::TessellationEval)]->pgm_hash
                            : 0ull;
                    u32 st_mask = 0u;
                    for (u32 s = 0; s < MaxShaderStages; ++s) {
                        if (infos[s]) st_mask |= (1u << s);
                    }
                    u32 aux_fl = (tid < local_caches.size() && local_caches[tid]) ? 8u : 0u;
                    if (tcs_h || tes_h) aux_fl |= 1u;
                    if (gs_h) aux_fl |= 2u;
                    if (key.prim_type == Gcn::PrimitiveType::RectList ||
                        key.prim_type == Gcn::PrimitiveType::QuadList) {
                        aux_fl |= 4u;
                    }
                    if (log_pso_breadcrumbs) {
                        BbCrashBlackBox::RecordEventFmt(
                            "PSO", "recipe_gfx[%zu] vs=%08llx ps=%08llx prim=%u mrt=%u", ridx,
                            static_cast<unsigned long long>(vs_h),
                            static_cast<unsigned long long>(ps_h),
                            static_cast<unsigned>(key.prim_type),
                            static_cast<unsigned>(key.num_color_attachments));
                    }
                    inflight_cp.Write("recipe_gfx", quarantine_hash, ridx, vs_h, ps_h, gs_h, tcs_h,
                                      tes_h, static_cast<u32>(key.prim_type),
                                      key.num_color_attachments,
                                      cs_pso_built.load(std::memory_order_relaxed) +
                                          gfx_pso_built.load(std::memory_order_relaxed));
                    {
                        BbCrashBlackBox::BakeWorkerInfo wi{};
                        wi.worker_idx = tid;
                        wi.phase = "recipe_gfx";
                        wi.recipe_idx = static_cast<u32>(ridx);
                        wi.stage_mask = st_mask;
                        wi.vs_hash = vs_h;
                        wi.ps_hash = ps_h;
                        wi.gs_hash = gs_h;
                        wi.tcs_hash = tcs_h;
                        wi.tes_hash = tes_h;
                        wi.prim_type = static_cast<u32>(key.prim_type);
                        wi.patch_cp = key.patch_control_points;
                        wi.num_mrt = key.num_color_attachments;
                        wi.z_format = static_cast<u32>(key.z_format);
                        wi.aux_flags = aux_fl;
                        BakeWorkerScope worker_scope{wi};
                        const vk::PipelineCache active_cache =
                            (tid < local_caches.size() && local_caches[tid]) ? *local_caches[tid]
                                                                             : *pipeline_cache;
                        try {
                            built = std::make_unique<GraphicsPipeline>(
                                instance, scheduler, desc_heap, profile, key, active_cache, infos,
                                rts, fetch_data, mods, sdata, false, /*allow_failure=*/true);
                            built->SetStagePureCubeSamplerMasks(stage_cube_masks);
                        } catch (const std::exception& e) {
                            if (pso_skipped.fetch_add(1, std::memory_order_relaxed) < 5) {
                                std::printf(
                                    "[BB-BAKE] Skipped driver-rejected recipe gfx PSO (vs=%08llx "
                                    "ps=%08llx): %s\n",
                                    static_cast<unsigned long long>(vs_h),
                                    static_cast<unsigned long long>(ps_h), e.what());
                            }
                            continue;
                        }
                    }
                    bool checkpoint_cache = false;
                    {
                        std::scoped_lock lk{commit_mutex};
                        std::unique_lock gr_lk{graphics_pipelines_mutex};
                        if (baked_gfx_keys.insert(key).second) {
                            PipelineStore::SaveGraphics(key, pso_hash, sdata, stage_digests, false);
                            if (!close_store) {
                                graphics_pipelines.emplace(key, std::move(built));
                            }
                            recipe_pso_built.fetch_add(1, std::memory_order_relaxed);
                            const size_t built_now =
                                gfx_pso_built.fetch_add(1, std::memory_order_relaxed) + 1;
                            if ((built_now % 200u) == 0u) {
                                report_progress("recipe_pso", true);
                                checkpoint_cache = (pso_threads == 1u);
                            }
                        }
                    }
                    // On serialized Blackwell/1-thread baking, merge & flush driver cache every
                    // 200 PSOs and recycle the local VkPipelineCache so a later driver fault
                    // preserves progress and nvgpucomp64.dll's per-cache arena stays compact.
                    if (checkpoint_cache) {
                        if (tid < local_caches.size() && local_caches[tid] && pipeline_cache) {
                            const vk::PipelineCache src = *local_caches[tid];
                            (void)instance.GetDevice().mergePipelineCaches(*pipeline_cache, src);
                            auto [res, fresh] = instance.GetDevice().createPipelineCacheUnique({});
                            if (res == vk::Result::eSuccess) {
                                local_caches[tid] = std::move(fresh);
                            }
                        }
                        SaveDriverPipelineCache();
                        BbCache::BlobStore::Instance().Flush();
                    }
                }
            };

            std::vector<std::thread> workers;
            workers.reserve(pso_threads);
            for (u32 t = 0; t < pso_threads; ++t) {
                workers.emplace_back(recipe_pso_worker, t);
            }
            for (auto& w : workers) {
                w.join();
            }
            merge_worker_caches(local_caches);
        }

        // Phase 4.5B: Pre-warm driver VkPipelineCache with ComputePipeline recipes from
        // RecipeCatalog (`perm >= 1` compute shaders such as 0x42f2a521 / 0x2da7fe60 that
        // otherwise stall ~0.8-1.0s synchronously on first gameplay frame).
        const auto& cs_recipes = RecipeCatalog::Get().GetComputePsoRecipes();
        if (!cs_recipes.empty()) {
            std::unordered_map<u64, std::pair<const Program*, size_t>> cs_perm_lookup;
            cs_perm_lookup.reserve(program_cache.size());
            for (const auto& [h, prog] : program_cache) {
                if (!prog || prog->info.sw_stage != SwStage::Compute) continue;
                for (size_t i = 0; i < prog->modules.size(); ++i) {
                    if (prog->modules[i].module) {
                        cs_perm_lookup.try_emplace(HashCombine(h, i), prog.get(), i);
                    }
                }
            }

            BbCrashBlackBox::RecordEventFmt(
                "BAKE", "Phase 4.5B recipe_cs start (cs=%zu pso_threads=%u)",
                cs_recipes.size(), pso_threads);
            auto local_cs_caches = make_worker_caches(pso_threads);
            std::atomic<size_t> next_cs{0};
            auto recipe_cs_worker = [&](u32 tid) {
                const vk::PipelineCache worker_cache =
                    (tid < local_cs_caches.size() && local_cs_caches[tid]) ? *local_cs_caches[tid]
                                                                           : *pipeline_cache;
                for (;;) {
                    if (prewarm_cancel.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const size_t cidx = next_cs.fetch_add(1, std::memory_order_relaxed);
                    if (cidx >= cs_recipes.size()) {
                        break;
                    }
                    struct StepGuard {
                        decltype(note_pso_step)& fn;
                        ~StepGuard() { fn(); }
                    } step_guard{note_pso_step};
                    ComputePipelineKey key = cs_recipes[cidx].key;
                    const u64 quarantine_cs_hash = key.value;
                    if (quarantine.pso_keys.contains(quarantine_cs_hash)) {
                        pso_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (const auto rm = perm_hash_remap.find(key.value);
                        rm != perm_hash_remap.end()) {
                        key.value = rm->second;
                    }
                    {
                        std::scoped_lock lk{commit_mutex};
                        if (compute_pipelines.contains(key)) {
                            continue;
                        }
                    }
                    const auto it = cs_perm_lookup.find(key.value);
                    if (it == cs_perm_lookup.end()) {
                        continue;
                    }
                    const Program* p = it->second.first;
                    const size_t pidx = it->second.second;
                    ComputePipeline::SerializationSupport cs_sdata{};
                    std::unique_ptr<ComputePipeline> built;
                    if (log_pso_breadcrumbs) {
                        BbCrashBlackBox::RecordEventFmt(
                            "PSO", "recipe_cs[%zu] cs=%08llx perm=%zu", cidx,
                            static_cast<unsigned long long>(p->info.pgm_hash), pidx);
                    }
                    inflight_cp.Write("recipe_cs", quarantine_cs_hash, cidx, p->info.pgm_hash, 0ull,
                                      0ull, 0ull, 0ull, 0u, 0u,
                                      cs_pso_built.load(std::memory_order_relaxed) +
                                          gfx_pso_built.load(std::memory_order_relaxed));
                    {
                        BbCrashBlackBox::BakeWorkerInfo wi{};
                        wi.worker_idx = tid;
                        wi.phase = "recipe_cs";
                        wi.recipe_idx = static_cast<u32>(cidx);
                        wi.stage_mask = (1u << static_cast<u32>(SwStage::Compute));
                        wi.cs_hash = p->info.pgm_hash;
                        wi.aux_flags =
                            (tid < local_cs_caches.size() && local_cs_caches[tid]) ? 8u : 0u;
                        BakeWorkerScope worker_scope{wi};
                        try {
                            built = std::make_unique<ComputePipeline>(
                                instance, scheduler, desc_heap, profile, worker_cache, key, p->info,
                                p->modules[pidx].module, cs_sdata, false, /*allow_failure=*/true);
                            built->SetComputePureCubeSamplerMask(
                                p->modules[pidx].pure_cube_sampler_mask);
                        } catch (const std::exception& e) {
                            if (pso_skipped.fetch_add(1, std::memory_order_relaxed) < 5) {
                                std::printf(
                                    "[BB-BAKE] Skipped driver-rejected recipe cs PSO (cs=%08llx): %s\n",
                                    static_cast<unsigned long long>(p->info.pgm_hash), e.what());
                            }
                            continue;
                        }
                    }
                    {
                        std::scoped_lock lk{commit_mutex};
                        if (!compute_pipelines.contains(key)) {
                            PipelineStore::SaveCompute(key, cs_sdata, p->modules[pidx].spec_digest,
                                                       false);
                            compute_pipelines.emplace(key, std::move(built));
                            recipe_pso_built.fetch_add(1, std::memory_order_relaxed);
                            cs_pso_built.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            };

            std::vector<std::thread> cs_workers;
            cs_workers.reserve(pso_threads);
            for (u32 t = 0; t < pso_threads; ++t) {
                cs_workers.emplace_back(recipe_cs_worker, t);
            }
            for (auto& w : cs_workers) {
                w.join();
            }
            merge_worker_caches(local_cs_caches);
        }
    }

    inflight_cp.Close(/*remove_file=*/true);
    report_progress("saving", true);
    if (report_boot_ui) {
        BbStats::boot_bake_phase.store(4u, std::memory_order_release);
        BbStats::boot_bake_done.store(0u, std::memory_order_relaxed);
        BbStats::boot_bake_total.store(0u, std::memory_order_relaxed);
        set_boot_pct(98u, true);
    }
    SaveProfile();
    SaveDriverPipelineCache();
    if (!prewarm_cancel.load(std::memory_order_relaxed)) {
        SaveBootBakeStamp();
    }
    set_boot_pct(100u, true);
    if (close_store) {
        BbCache::BlobStore::Instance().Close();
    }

    const double elapsed_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    const double cache_mib = ComputeDirectorySizeMiB(cache_root);
    std::printf(
        "[BB-BAKE] DONE elapsed_s=%.2f programs=%zu spv_built=%zu spv_cached=%zu cs_pso=%zu "
        "gfx_pso=%zu recipe_perms=%zu recipe_psos=%zu skipped_psos=%zu cache_mib=%.2f\n",
        elapsed_s, program_cache.size(), spv_built.load(), spv_cached.load(),
        compute_pipelines.size(),
        close_store ? baked_gfx_keys.size() : graphics_pipelines.size(), recipe_perm_built.load(),
        recipe_pso_built.load(), pso_skipped.load(), cache_mib);
    std::fflush(stdout);
    return 0;
}

struct PipelineCache::AutoBakeReadyStage {
    HwStage hw_stage{};
    SwStage sw_stage{};
    u64 hash = 0;
    bool is_extra_perm = false;
    Shader::Info info{};
    Shader::StageSpecialization spec{};
    u64 spec_digest = 0;
    vk::ShaderModule mod{};
    std::vector<u32> raw_spv;
    std::vector<u32> opt_spv;
    bool has_cs = false;
    ComputePipelineKey cs_key{};
    std::unique_ptr<ComputePipeline> built_cs;
    ComputePipeline::SerializationSupport cs_sdata{};
};

namespace {
void SetPoliteAutoBakeThreadPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
    pthread_setname_np(pthread_self(), "bb:AutoBake");
    setpriority(PRIO_PROCESS, 0, 19);
    struct sched_param sp{};
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
#endif
}

} // namespace

void PipelineCache::StartBackgroundAutoBake() {
    if (const char* env = std::getenv("BB_AUTO_BAKE"); env && env[0] == '0') {
        return;
    }
    const bool bisect_run =
        Shader::Backend::SPIRV::NativeShadersCustomRange() ||
        !Shader::Backend::SPIRV::NativeShadersEnabled() ||
        (std::getenv("BB_GX_SKIP_MIN") != nullptr && std::getenv("BB_GX_SKIP_MIN")[0] != '\0') ||
        (std::getenv("BB_GX_SKIP_MAX") != nullptr && std::getenv("BB_GX_SKIP_MAX")[0] != '\0');
    if (bisect_run) {
        std::printf("[bb_vulkan] Background Auto-Baker paused during diagnostic/bisect run\n");
        std::fflush(stdout);
        return;
    }
    constexpr size_t kFullGameShaderThreshold = 5500;
    std::unordered_set<u64> warm_digests;
    warm_digests.reserve(program_cache.size() * 2 + 512);
    for (const auto& [h, prog] : program_cache) {
        if (!prog) continue;
        for (const auto& m : prog->modules) {
            if (!m.module) continue;
            warm_digests.insert(RecipeCatalog::ComputeCanonicalStageDigest(
                h, prog->info.hw_stage, prog->info.sw_stage, m.spec));
        }
    }
    size_t missing_recipe_perms = 0;
    for (const auto& rec : RecipeCatalog::Get().GetStageRecipes()) {
        if (warm_digests.contains(rec.spec_digest)) {
            continue;
        }
        bool covered = false;
        if (const auto pit = program_cache.find(rec.pgm_hash);
            pit != program_cache.end() && pit->second) {
            if (!IsRecipeResourceLayoutCompatible(pit->second->info, rec)) {
                covered = true;
            } else {
                for (const auto& m : pit->second->modules) {
                    if (m.module && StageSpecCoversRecipe(m.spec, rec.spec)) {
                        covered = true;
                        break;
                    }
                }
            }
        }
        if (covered) {
            warm_digests.insert(rec.spec_digest);
        } else {
            ++missing_recipe_perms;
        }
    }

    if (program_cache.size() >= kFullGameShaderThreshold && missing_recipe_perms == 0) {
        const u32 n = static_cast<u32>(program_cache.size());
        BbStats::shader_autobake_done.store(n, std::memory_order_relaxed);
        BbStats::shader_autobake_total.store(n, std::memory_order_relaxed);
        BbStats::shader_autobake_active.store(false, std::memory_order_relaxed);
        std::printf("[bb_vulkan] Background Auto-Baker: all %zu game shaders + %zu recipe perms already warm (0%% CPU)\n",
                    program_cache.size(), RecipeCatalog::Get().GetStageRecipes().size());
        return;
    }

    const char* gdir_env = std::getenv("BB_GAME_DIR");
    if (!gdir_env || !*gdir_env) {
        return;
    }
    const std::filesystem::path raw_game_dir{
        std::u8string_view(reinterpret_cast<const char8_t*>(gdir_env))};
    std::filesystem::path game_root_dir;
    std::filesystem::path patch_root;
    ResolveGameAndPatchRoots(raw_game_dir, game_root_dir, patch_root);
    const std::filesystem::path shader_dir = game_root_dir / "dvdroot_ps4" / "shader";
    std::error_code ec;
    if (!std::filesystem::exists(shader_dir, ec)) {
        return;
    }

    std::unordered_set<u64> warm_hashes;
    std::unordered_map<u64, Shader::Backend::Bindings> ps_bindings_map;
    std::unordered_map<u64, const Shader::Info*> template_infos;
    warm_hashes.reserve(program_cache.size() + 512);
    template_infos.reserve(program_cache.size() + 512);
    for (const auto& [h, prog] : program_cache) {
        if (!prog) {
            continue;
        }
        warm_hashes.insert(h);
        template_infos.emplace(h, prog->info_template ? prog->info_template.get() : &prog->info);
        if (prog->info.sw_stage == SwStage::Fragment) {
            Shader::Backend::Bindings b{};
            prog->info.AddBindings(b);
            ps_bindings_map.emplace(h, b);
        }
    }

    autobake_stop.store(false, std::memory_order_relaxed);

    autobake_thread = std::thread([this, game_root_dir, patch_root, shader_dir,
                                   warm = std::move(warm_hashes),
                                   warm_dig = std::move(warm_digests),
                                   ps_bnd_init = std::move(ps_bindings_map),
                                   tmpl_infos = std::move(template_infos)]() mutable {
        struct AutoBakeActiveGuard {
            ~AutoBakeActiveGuard() {
                BbStats::shader_autobake_active.store(false, std::memory_order_release);
            }
        } autobake_active_guard{};
        SetPoliteAutoBakeThreadPriority();
        const auto t0 = std::chrono::steady_clock::now();

        static constexpr const char* kBundles[] = {
            "gxshader.shaderbnd.dcx",         "gxgui.shaderbnd.dcx",
            "gxposteffect.shaderbnd.dcx",     "gxrenderershader.shaderbnd.dcx",
            "gxdecal.shaderbnd.dcx",          "gxffxshader.shaderbnd.dcx",
            "gxflvershader.shaderbnd.dcx",
        };

        std::vector<ParsedOrbShader> cs_list, ps_list, vs_list;
        std::unordered_map<u64, size_t> cs_seen, ps_seen, vs_seen;
        std::unordered_map<std::string, u64> stem_vs_hash, stem_ps_hash;

        const auto patch_shader_dir =
            patch_root.empty() ? std::filesystem::path{} : (patch_root / "dvdroot_ps4" / "shader");
        for (const char* bname : kBundles) {
            if (autobake_stop.load(std::memory_order_relaxed)) {
                BbStats::shader_autobake_active.store(false, std::memory_order_relaxed);
                return;
            }
            std::error_code bec;
            auto bpath = shader_dir / bname;
            if (!patch_shader_dir.empty() &&
                std::filesystem::exists(patch_shader_dir / bname, bec)) {
                bpath = patch_shader_dir / bname;
            }
            if (!std::filesystem::exists(bpath, bec)) {
                continue;
            }
            std::vector<u8> bnd_bytes;
            if (!LoadDcxFile(bpath, bnd_bytes)) {
                continue;
            }
            std::string short_bundle = bname;
            if (const auto dot = short_bundle.find('.'); dot != std::string::npos) {
                short_bundle.resize(dot);
            }
            std::vector<BndShaderEntry> entries;
            if (!ParseBnd4Entries(short_bundle, bnd_bytes, entries)) {
                continue;
            }
            for (const auto& e : entries) {
                ParsedOrbShader parsed{};
                if (!ParseOrbContainer(e, parsed)) {
                    continue;
                }
                const std::string qstem = short_bundle + ":" + parsed.stem;
                if (parsed.container_stage == 1) {
                    stem_vs_hash[qstem] = parsed.hash;
                    if (!vs_seen.contains(parsed.hash)) {
                        vs_seen[parsed.hash] = vs_list.size();
                        vs_list.push_back(std::move(parsed));
                    }
                } else if (parsed.container_stage == 2) {
                    stem_ps_hash[qstem] = parsed.hash;
                    if (!ps_seen.contains(parsed.hash)) {
                        ps_seen[parsed.hash] = ps_list.size();
                        ps_list.push_back(std::move(parsed));
                    }
                } else if (parsed.container_stage == 4) {
                    if (!cs_seen.contains(parsed.hash)) {
                        cs_seen[parsed.hash] = cs_list.size();
                        cs_list.push_back(std::move(parsed));
                    }
                }
            }
        }
        ScanEmbeddedEbootShaders(game_root_dir, patch_root, cs_list, ps_list, vs_list, cs_seen,
                                 ps_seen, vs_seen);

        const size_t total_all = cs_list.size() + ps_list.size() + vs_list.size();
        if (total_all == 0) {
            BbStats::shader_autobake_active.store(false, std::memory_order_relaxed);
            return;
        }

        std::unordered_map<u64, u64> ps_to_vs_pair, vs_to_ps_pair;
        for (const auto& [qstem, v_hash] : stem_vs_hash) {
            if (const auto pit = stem_ps_hash.find(qstem); pit != stem_ps_hash.end()) {
                ps_to_vs_pair.try_emplace(pit->second, v_hash);
                vs_to_ps_pair.try_emplace(v_hash, pit->second);
            }
        }

        size_t already_warm_count = 0;
        for (const auto& s : cs_list) already_warm_count += warm.contains(s.hash) ? 1 : 0;
        for (const auto& s : ps_list) already_warm_count += warm.contains(s.hash) ? 1 : 0;
        for (const auto& s : vs_list) already_warm_count += warm.contains(s.hash) ? 1 : 0;

        // Check if we also have missing StageRecipe permutations from RecipeCatalog.
        std::unordered_map<u64, const ParsedOrbShader*> shader_by_hash;
        shader_by_hash.reserve(total_all);
        for (const auto& s : cs_list) shader_by_hash.try_emplace(s.hash, &s);
        for (const auto& s : ps_list) shader_by_hash.try_emplace(s.hash, &s);
        for (const auto& s : vs_list) shader_by_hash.try_emplace(s.hash, &s);

        std::vector<std::pair<const ParsedOrbShader*, const RecipeCatalog::StageRecipe*>>
            pending_recipes;
        for (const auto& rec : RecipeCatalog::Get().GetStageRecipes()) {
            if (warm_dig.contains(rec.spec_digest)) {
                continue;
            }
            if (const auto it = shader_by_hash.find(rec.pgm_hash); it != shader_by_hash.end()) {
                pending_recipes.emplace_back(it->second, &rec);
            }
        }

        const size_t total_work = total_all + pending_recipes.size();
        if (already_warm_count >= total_all && pending_recipes.empty()) {
            BbStats::shader_autobake_done.store(static_cast<u32>(total_work),
                                                std::memory_order_relaxed);
            BbStats::shader_autobake_total.store(static_cast<u32>(total_work),
                                                 std::memory_order_relaxed);
            BbStats::shader_autobake_active.store(false, std::memory_order_release);
            return;
        }
        BbStats::shader_autobake_total.store(static_cast<u32>(total_work),
                                             std::memory_order_relaxed);
        BbStats::shader_autobake_done.store(static_cast<u32>(already_warm_count),
                                            std::memory_order_relaxed);
        BbStats::shader_autobake_active.store(true, std::memory_order_release);

        const u32 hw_threads = std::max(1u, std::thread::hardware_concurrency());
        const u32 polite_workers = std::clamp(hw_threads / 6u, 1u, 3u);
        std::printf("[bb_vulkan] Background Auto-Baker started politely (%zu / %zu cached, "
                    "compiling %zu base + %zu recipe perms on %u idle-priority threads)\n",
                    already_warm_count, total_all, total_all - already_warm_count,
                    pending_recipes.size(), polite_workers);
        std::fflush(stdout);

        std::mutex ps_bnd_mutex;
        std::atomic<u32> done_all{static_cast<u32>(already_warm_count)};
        std::atomic<u32> last_logged_decile{
            static_cast<u32>((already_warm_count * 10) / std::max<size_t>(1, total_all))};

        auto run_polite_phase = [&](const std::vector<ParsedOrbShader>& list, bool is_vs_phase) {
            std::atomic<size_t> next_idx{0};
            auto worker = [&] {
                SetPoliteAutoBakeThreadPriority();
                Shader::Pools local_pools;
                auto env = std::make_unique<SyntheticStageEnv>();
                for (;;) {
                    if (autobake_stop.load(std::memory_order_relaxed)) {
                        return;
                    }
                    const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= list.size()) {
                        return;
                    }
                    const auto& sh = list[idx];
                    if (warm.contains(sh.hash)) {
                        continue;
                    }

                    env->Build(sh);
                    const ParsedOrbShader* paired_vs = nullptr;
                    Shader::Backend::Bindings start_bnd{};
                    if (sh.container_stage == 2) {
                        if (const auto vit = ps_to_vs_pair.find(sh.hash); vit != ps_to_vs_pair.end()) {
                            if (const auto v_idx = vs_seen.find(vit->second); v_idx != vs_seen.end()) {
                                paired_vs = &vs_list[v_idx->second];
                            }
                        }
                    } else if (is_vs_phase) {
                        if (const auto pit = vs_to_ps_pair.find(sh.hash); pit != vs_to_ps_pair.end()) {
                            std::scoped_lock lk{ps_bnd_mutex};
                            if (const auto bit = ps_bnd_init.find(pit->second);
                                bit != ps_bnd_init.end()) {
                                start_bnd = bit->second;
                            }
                        }
                    }

                    const HwStage hw_st = (sh.container_stage == 4)   ? HwStage::Compute
                                          : (sh.container_stage == 2) ? HwStage::Fragment
                                                                      : HwStage::Vertex;
                    const SwStage sw_st = (sh.container_stage == 4)   ? SwStage::Compute
                                          : (sh.container_stage == 2) ? SwStage::Fragment
                                                                      : SwStage::Vertex;
                    Shader::ShaderParams params{
                        .user_data = env->user_data,
                        .code = sh.code,
                        .hash = sh.hash,
                    };
                    auto rt_info = BuildSyntheticRuntimeInfo(sh, instance, paired_vs);
                    Shader::Info info(hw_st, sw_st, params);
                    auto run_bnd = start_bnd;
                    std::vector<u32> raw_spv, opt_spv;
                    vk::ShaderModule mod = CompileModuleRaw(
                        local_pools, info, rt_info, sh.code, 0, run_bnd, &raw_spv,
                        Shader::Backend::SPIRV::SpirvOptEnabled() ? &opt_spv : nullptr);

                    if (mod) {
                        if (sh.container_stage == 2) {
                            Shader::Backend::Bindings pb{};
                            info.AddBindings(pb);
                            std::scoped_lock lk{ps_bnd_mutex};
                            ps_bnd_init.emplace(sh.hash, pb);
                        }
                        auto spec = Shader::StageSpecialization(info, rt_info, profile, start_bnd);
                        auto item = std::make_shared<AutoBakeReadyStage>();
                        item->hw_stage = hw_st;
                        item->sw_stage = sw_st;
                        item->hash = sh.hash;
                        item->info = std::move(info);
                        item->spec = std::move(spec);
                        item->spec.info = &item->info;
                        item->spec_digest = PipelineStore::ComputeDiskStageDigest(
                            item->info, item->spec, profile);
                        item->mod = mod;

                        if (sh.container_stage == 4) {
                            item->cs_key.value = HashCombine(sh.hash, 0);
                            try {
                                item->built_cs = std::make_unique<ComputePipeline>(
                                    instance, scheduler, desc_heap, profile, *pipeline_cache,
                                    item->cs_key, item->info, mod, item->cs_sdata, false,
                                    /*allow_failure=*/true);
                                item->has_cs = true;
                            } catch (const std::exception&) {
                                item->built_cs.reset();
                                item->has_cs = false;
                            }
                        }

                        if (!raw_spv.empty()) {
                            PipelineStore::SaveShaderBinary(std::move(raw_spv), sh.hash, 0,
                                                            item->spec_digest);
                        }
                        if (!opt_spv.empty()) {
                            PipelineStore::SaveOptShaderBinary(std::move(opt_spv), sh.hash, 0,
                                                               item->spec_digest);
                        }
                        const u64 perm_hash = HashCombine(sh.hash, 0);
                        PipelineStore::SaveShaderMeta(item->info, item->spec, perm_hash, 0,
                                                      item->spec_digest, false);
                        if (item->has_cs && item->built_cs) {
                            PipelineStore::SaveCompute(item->cs_key, item->cs_sdata,
                                                       item->spec_digest, false);
                        }

                        {
                            std::scoped_lock qlk{autobake_mutex};
                            autobake_ready.push_back(std::move(item));
                            autobake_has_ready.store(true, std::memory_order_release);
                        }
                    }

                    const u32 cur = done_all.fetch_add(1, std::memory_order_relaxed) + 1;
                    BbStats::shader_autobake_done.store(cur, std::memory_order_relaxed);
                    const u32 dec = static_cast<u32>((size_t(cur) * 10) / total_all);
                    u32 prev_dec = last_logged_decile.load(std::memory_order_relaxed);
                    if (dec > prev_dec && dec <= 10 &&
                        last_logged_decile.compare_exchange_strong(prev_dec, dec)) {
                        std::printf("[bb_vulkan] Background Auto-Baker: %u%% (%u / %zu)\n",
                                    dec * 10, cur, total_all);
                        std::fflush(stdout);
                    }
                }
            };

            std::vector<std::thread> pool;
            pool.reserve(polite_workers);
            for (u32 t = 0; t < polite_workers; ++t) {
                pool.emplace_back(worker);
            }
            for (auto& w : pool) {
                w.join();
            }
        };

        run_polite_phase(cs_list, false);
        run_polite_phase(ps_list, false);
        run_polite_phase(vs_list, true);

        // Polite RecipeCatalog permutation pass (extra runtime perms `perm >= 1`).
        if (!pending_recipes.empty() && !autobake_stop.load(std::memory_order_relaxed)) {
            std::atomic<size_t> next_r{0};
            auto r_worker = [&] {
                SetPoliteAutoBakeThreadPriority();
                Shader::Pools local_pools;
                auto env = std::make_unique<SyntheticStageEnv>();
                for (;;) {
                    if (autobake_stop.load(std::memory_order_relaxed)) {
                        return;
                    }
                    const size_t ridx = next_r.fetch_add(1, std::memory_order_relaxed);
                    if (ridx >= pending_recipes.size()) {
                        return;
                    }
                    const auto& [sh_ptr, rec_ptr] = pending_recipes[ridx];
                    const auto& sh = *sh_ptr;
                    const auto& rec = *rec_ptr;
                    env->Build(sh);
                    env->ApplyRecipeOverrides(rec);

                    Shader::ShaderParams params{
                        .user_data = env->user_data,
                        .code = sh.code,
                        .hash = sh.hash,
                    };
                    auto rt_info = PrepareRecipeRuntimeInfo(rec, sh);
                    auto run_bnd = rec.spec.start;
                    auto item = std::make_shared<AutoBakeReadyStage>();
                    item->hw_stage = rec.hw_stage;
                    item->sw_stage = rec.sw_stage;
                    item->hash = rec.pgm_hash;
                    item->is_extra_perm = true;
                    item->info = Shader::Info(rec.hw_stage, rec.sw_stage, params);

                    const Shader::Info* tmpl_info = nullptr;
                    if (const auto tit = tmpl_infos.find(rec.pgm_hash); tit != tmpl_infos.end()) {
                        tmpl_info = tit->second;
                    }
                    const auto reconciled_flat = BuildReconciledRecipeFlatBuf(
                        tmpl_info, rec, reinterpret_cast<uintptr_t>(env->dummy_mem.data()));
                    {
                        ScopedRecipeReplay replay{rec, &reconciled_flat};
                        item->mod = CompileModuleRaw(
                            local_pools, item->info, rt_info, sh.code, rec.perm_idx, run_bnd,
                            &item->raw_spv,
                            Shader::Backend::SPIRV::SpirvOptEnabled() ? &item->opt_spv : nullptr);
                        if (item->mod) {
                            item->spec =
                                Shader::StageSpecialization(item->info, rt_info, profile, rec.spec.start);
                            item->spec.NormalizeUnboundDefaults(profile);
                            item->spec_digest = PipelineStore::ComputeDiskStageDigest(
                                item->info, item->spec, profile);
                            if (rec.sw_stage == SwStage::Compute) {
                                // Pre-warm the driver VkPipelineCache for heavy perm>=1 compute PSOs
                                // on the idle worker thread so gameplay never stalls synchronously.
                                item->cs_key.value =
                                    HashCombine(rec.pgm_hash, static_cast<size_t>(rec.perm_idx));
                                try {
                                    item->built_cs = std::make_unique<ComputePipeline>(
                                        instance, scheduler, desc_heap, profile, *pipeline_cache,
                                        item->cs_key, item->info, item->mod, item->cs_sdata, false,
                                        /*allow_failure=*/true);
                                    item->has_cs = true;
                                } catch (const std::exception&) {
                                    item->built_cs.reset();
                                    item->has_cs = false;
                                }
                            }
                        }
                    }
                    if (item->mod) {
                        std::scoped_lock qlk{autobake_mutex};
                        autobake_ready.push_back(std::move(item));
                        autobake_has_ready.store(true, std::memory_order_release);
                    }
                    const u32 cur = done_all.fetch_add(1, std::memory_order_relaxed) + 1;
                    BbStats::shader_autobake_done.store(cur, std::memory_order_relaxed);
                }
            };
            std::vector<std::thread> rpool;
            rpool.reserve(polite_workers);
            for (u32 t = 0; t < polite_workers; ++t) {
                rpool.emplace_back(r_worker);
            }
            for (auto& w : rpool) {
                w.join();
            }
        }

        driver_cache_dirty.store(true, std::memory_order_relaxed);
        BbStats::shader_autobake_active.store(false, std::memory_order_release);
        if (!autobake_stop.load(std::memory_order_relaxed)) {
            const double secs =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("[bb_vulkan] Background Auto-Baker: 100%% COMPLETE (%zu shaders + %zu recipe perms warm in %.1f s)\n",
                        total_all, pending_recipes.size(), secs);
            std::fflush(stdout);
        }
    });
}

void PipelineCache::StopBackgroundAutoBake() {
    autobake_stop.store(true, std::memory_order_relaxed);
    if (autobake_thread.joinable()) {
        autobake_thread.join();
    }
    std::scoped_lock qlk{autobake_mutex};
    for (auto& item : autobake_ready) {
        if (item && item->mod) {
            instance.GetDevice().destroyShaderModule(item->mod);
        }
    }
    autobake_ready.clear();
    autobake_has_ready.store(false, std::memory_order_relaxed);
    BbStats::shader_autobake_active.store(false, std::memory_order_relaxed);
}

void PipelineCache::DrainAutoBakeReadyStages() {
    std::vector<std::shared_ptr<AutoBakeReadyStage>> batch;
    {
        std::scoped_lock qlk{autobake_mutex};
        if (autobake_ready.empty()) {
            autobake_has_ready.store(false, std::memory_order_relaxed);
            return;
        }
        // Limit per-frame stage commits to 2 during active gameplay so AutoBake never stalls
        // bb:DrawRec with 16 shader saves + programs_mutex writes + Info deep-copies in 1 frame.
        const bool active_gameplay =
            !BbStats::loading_burst.load(std::memory_order_relaxed) &&
            BbStats::gpu_frames.load(std::memory_order_relaxed) >= 30ull;
        const size_t max_take = active_gameplay ? 2u : 16u;
        const size_t take = std::min<size_t>(autobake_ready.size(), max_take);
        batch.reserve(take);
        for (size_t i = 0; i < take; ++i) {
            batch.push_back(std::move(autobake_ready.back()));
            autobake_ready.pop_back();
        }
        if (autobake_ready.empty()) {
            autobake_has_ready.store(false, std::memory_order_relaxed);
        }
    }

    bool any_committed = false;
    for (auto& item : batch) {
        if (!item || !item->mod) {
            continue;
        }
        if (item->is_extra_perm) {
            auto pit = program_cache.find(item->hash);
            if (pit != program_cache.end() && pit->second) {
                auto& prog = *pit->second;
                bool dup = false;
                for (const auto& m : prog.modules) {
                    if (m.module && m.spec == item->spec) {
                        dup = true;
                        break;
                    }
                }
                if (dup) {
                    instance.GetDevice().destroyShaderModule(item->mod);
                    item->mod = nullptr;
                    continue;
                }
                const size_t actual_idx = prog.NextFreePermIdx();
                if (item->spec_digest == 0ULL) {
                    item->spec_digest = PipelineStore::ComputeDiskStageDigest(
                        item->info, item->spec, profile);
                }
                if (!item->raw_spv.empty()) {
                    PipelineStore::SaveShaderBinary(std::move(item->raw_spv), item->hash,
                                                    actual_idx, item->spec_digest);
                }
                if (!item->opt_spv.empty()) {
                    PipelineStore::SaveOptShaderBinary(std::move(item->opt_spv), item->hash,
                                                       actual_idx, item->spec_digest);
                }
                item->spec.info = &prog.info;
                item->spec.NormalizeUnboundDefaults(profile);
                PipelineStore::SaveShaderMeta(item->info, item->spec,
                                              HashCombine(item->hash, actual_idx), actual_idx,
                                              item->spec_digest, false);
                {
                    std::unique_lock lk{programs_mutex};
                    prog.InsertPermut(item->mod, std::move(item->spec), actual_idx, {},
                                      item->spec_digest, item->info.PureCubeSamplerMask());
                }
                if (item->has_cs && item->built_cs) {
                    const ComputePipelineKey actual_cs_key{HashCombine(item->hash, actual_idx)};
                    if (actual_cs_key == item->cs_key && !compute_pipelines.contains(actual_cs_key)) {
                        item->built_cs->SetStageInfo(static_cast<u32>(SwStage::Compute),
                                                     &prog.info);
                        PipelineStore::SaveCompute(actual_cs_key, item->cs_sdata,
                                                   item->spec_digest, false);
                        compute_pipelines.emplace(actual_cs_key, std::move(item->built_cs));
                    }
                }
                any_committed = true;
                continue;
            }
            // Program didn't exist yet: save as perm 0 and fall through to create it.
            if (item->spec_digest == 0ULL) {
                item->spec_digest =
                    PipelineStore::ComputeDiskStageDigest(item->info, item->spec, profile);
            }
            if (!item->raw_spv.empty()) {
                PipelineStore::SaveShaderBinary(std::move(item->raw_spv), item->hash, 0,
                                                item->spec_digest);
            }
            if (!item->opt_spv.empty()) {
                PipelineStore::SaveOptShaderBinary(std::move(item->opt_spv), item->hash, 0,
                                                   item->spec_digest);
            }
            PipelineStore::SaveShaderMeta(item->info, item->spec, HashCombine(item->hash, 0), 0,
                                          item->spec_digest, false);
        }
        if (program_cache.contains(item->hash)) {
            instance.GetDevice().destroyShaderModule(item->mod);
            item->mod = nullptr;
            continue;
        }
        auto new_prog = std::make_unique<Program>();
        new_prog->info = std::move(item->info);
        new_prog->info.user_data = {};
        new_prog->info.last_flat_ud_epoch = 0;
        new_prog->info.last_flat_inv_epoch = 0;
        item->spec.info = &new_prog->info;
        new_prog->AddPermut(item->mod, std::move(item->spec), {}, item->spec_digest,
                            new_prog->info.PureCubeSamplerMask());
        new_prog->info_template = std::make_unique<Shader::Info>(new_prog->info);
        Program* raw_ptr = new_prog.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(item->hash, std::move(new_prog));
        }
        DirectShaders::NoteProgramCreated(item->hash, raw_ptr);
        if (item->has_cs && item->built_cs && !compute_pipelines.contains(item->cs_key)) {
            // Rebind ComputePipeline's stage Info pointer from temporary `item->info`
            // (which was moved-from and is about to be freed with `batch`) to permanent `raw_ptr->info`.
            item->built_cs->SetStageInfo(static_cast<u32>(SwStage::Compute), &raw_ptr->info);
            compute_pipelines.emplace(item->cs_key, std::move(item->built_cs));
        }
        any_committed = true;
    }
    if (any_committed) {
        NoteDriverPipelineCacheDirty();
    }
}

} // namespace Vulkan
