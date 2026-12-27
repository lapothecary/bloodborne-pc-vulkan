// SPDX-License-Identifier: GPL-2.0-or-later
// Block 5, Step 5.4: Native Vulkan 1.3 GLSL -> SPIR-V shader replacement registry with
// strict Input/Output Location, interpolation-mode, and DescriptorSet/Binding signature verification.

#include "shader/backend/spirv/native_shaders.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bbgpu/shaders/cs_a954e79d_indirect_prep_comp.h"
#include "bbgpu/shaders/ps_0ef50047_pbr_frag.h"
#include "bbgpu/shaders/ps_0f61fd27_vsm_blur_frag.h"
#include "bbgpu/shaders/ps_111fce32_frag.h"
#include "bbgpu/shaders/ps_11ffdfb5_frag.h"
#include "bbgpu/shaders/ps_1ae03d75_vsm_moment_cldist_frag.h"
#include "bbgpu/shaders/ps_1ae03d75_vsm_moment_noclip_frag.h"
#include "bbgpu/shaders/ps_1c3953c6_gbuf_frag.h"
#include "bbgpu/shaders/ps_2390c887_gbuf7_frag.h"
#include "bbgpu/shaders/ps_20739372_frag.h"
#include "bbgpu/shaders/ps_2e86d610_frag.h"
#include "bbgpu/shaders/ps_32e47788_atmos_fog_frag.h"
#include "bbgpu/shaders/ps_38d65b32_frag.h"
#include "bbgpu/shaders/ps_5c02eaf8_frag.h"
#include "bbgpu/shaders/ps_5e224cb6_vfx_fog_frag.h"
#include "bbgpu/shaders/ps_6b42fc89_frag.h"
#include "bbgpu/shaders/ps_71c96598_vfx_fog_frag.h"
#include "bbgpu/shaders/ps_7cc2c044_pbr_frag.h"
#include "bbgpu/shaders/ps_832cdf8d_frag.h"
#include "bbgpu/shaders/ps_8aba0ecd_gbuf_frag.h"
#include "bbgpu/shaders/ps_8c08444c_blur13_frag.h"
#include "bbgpu/shaders/ps_a22c7f71_pbr_frag.h"
#include "bbgpu/shaders/ps_bae5454e_pbr_frag.h"
#include "bbgpu/shaders/ps_bb10e440_gbuf_frag.h"
#include "bbgpu/shaders/ps_cbbca5dc_frag.h"
#include "bbgpu/shaders/ps_d92266b9_pbr_frag.h"
#include "bbgpu/shaders/ps_e0305cef_post_frag.h"
#include "bbgpu/shaders/ps_e55e45eb_frag.h"
#include "bbgpu/shaders/ps_e96447c3_pbr_frag.h"
#include "bbgpu/shaders/ps_ed4c7668_lut3d_frag.h"
#include "bbgpu/shaders/ps_f55643de_frag.h"
#include "bbgpu/shaders/ps_f7229091_bgra_blit_frag.h"
#include "bbgpu/shaders/vs_061fbbf6_vert.h"
#include "bbgpu/shaders/vs_167daba6_vsm_shadow_vert.h"
#include "bbgpu/shaders/vs_1ea5a07e_vert.h"
#include "bbgpu/shaders/vs_24042a9b_vert.h"
#include "bbgpu/shaders/vs_8747a367_vert.h"
#include "bbgpu/shaders/vs_637500e0_vert.h"
#include "bbgpu/shaders/vs_6a833138_gbuf_inst_vert.h"
#include "bbgpu/shaders/vs_7620368b_gbuf_uv2_vert.h"
#include "bbgpu/shaders/vs_9da6aacb_gbuf_vert.h"
#include "bbgpu/shaders/vs_ecbef4c7_gbuf_inst_uv2_vert.h"
#include "bbgpu/shaders/ps_370174f7_frag.h"
#include "bbgpu/shaders/ps_d22cbfd1_frag.h"
#include "bbgpu/shaders/ps_149432ff_frag.h"
#include "bbgpu/shaders/ps_5de04266_frag.h"
#include "bbgpu/shaders/ps_3fe9e964_frag.h"
#include "bbgpu/shaders/ps_2140da2b_frag.h"
#include "bbgpu/shaders/ps_dda49e89_frag.h"
#include "bbgpu/shaders/ps_02cd8f9b_frag.h"
#include "bbgpu/shaders/ps_07d07cf3_frag.h"
#include "bbgpu/shaders/ps_0b2ace4c_frag.h"
#include "bbgpu/shaders/ps_186d69d5_frag.h"
#include "bbgpu/shaders/ps_201cb43d_frag.h"
#include "bbgpu/shaders/ps_22b357f3_frag.h"
#include "bbgpu/shaders/ps_3105494c_frag.h"
#include "bbgpu/shaders/ps_31b90cc5_frag.h"
#include "bbgpu/shaders/ps_41d3ce4b_frag.h"
#include "bbgpu/shaders/ps_44a82ffb_frag.h"
#include "bbgpu/shaders/ps_505ebdbe_frag.h"
#include "bbgpu/shaders/ps_5d7150da_frag.h"
#include "bbgpu/shaders/ps_5f76eb3d_frag.h"
#include "bbgpu/shaders/ps_600f86b0_frag.h"
#include "bbgpu/shaders/ps_799bfa32_frag.h"
#include "bbgpu/shaders/ps_88ae6537_frag.h"
#include "bbgpu/shaders/ps_896e7242_frag.h"
#include "bbgpu/shaders/ps_898dabb3_frag.h"
#include "bbgpu/shaders/ps_89f9ee3e_frag.h"
#include "bbgpu/shaders/ps_8d5387d9_frag.h"
#include "bbgpu/shaders/ps_8ea5be99_frag.h"
#include "bbgpu/shaders/ps_9f9ef267_frag.h"
#include "bbgpu/shaders/ps_b59b4c4e_frag.h"
#include "bbgpu/shaders/ps_b5b52d63_frag.h"
#include "bbgpu/shaders/ps_bb2ac1cb_frag.h"
#include "bbgpu/shaders/ps_205c82b3_frag.h"
#include "bbgpu/shaders/ps_c6edb19a_frag.h"
#include "bbgpu/shaders/ps_d729c469_frag.h"
#include "bbgpu/shaders/ps_d75fe2ff_frag.h"
#include "bbgpu/shaders/ps_f2531727_frag.h"
#include "bbgpu/shaders/ps_f40da260_frag.h"
#include "bbgpu/shaders/ps_f81596cd_frag.h"
#include "bbgpu/shaders/ps_006c079b_frag.h"
#include "bbgpu/shaders/ps_4fd8db00_frag.h"
#include "bbgpu/shaders/ps_5e4596f4_frag.h"
#include "bbgpu/shaders/ps_5e67d866_frag.h"
#include "bbgpu/shaders/ps_70bb42af_frag.h"
#include "bbgpu/shaders/ps_749e4f9e_frag.h"
#include "bbgpu/shaders/ps_765450df_frag.h"
#include "bbgpu/shaders/ps_8650418f_frag.h"
#include "bbgpu/shaders/ps_9837d1c8_frag.h"
#include "bbgpu/shaders/ps_9e1cb278_frag.h"
#include "bbgpu/shaders/ps_a291c498_frag.h"
#include "bbgpu/shaders/ps_a89e01e9_frag.h"
#include "bbgpu/shaders/ps_ab4e5342_frag.h"
#include "bbgpu/shaders/ps_babda34d_frag.h"
#include "bbgpu/shaders/ps_bd1d09f0_frag.h"
#include "bbgpu/shaders/ps_c575bc29_frag.h"
#include "bbgpu/shaders/ps_ca7226ec_frag.h"
#include "bbgpu/shaders/ps_ccbf44a6_frag.h"
#include "bbgpu/shaders/ps_dbeccd9c_frag.h"
#include "bbgpu/shaders/ps_e21e283a_frag.h"
#include "bbgpu/shaders/ps_e54449c7_frag.h"
#include "bbgpu/shaders/ps_fbe7c4b6_frag.h"
#include "bbgpu/shaders/ps_6c2323c2_frag.h"
#include "bbgpu/shaders/ps_6320bb24_frag.h"
#include "bbgpu/shaders/ps_e820ee9d_frag.h"
#include "bbgpu/shaders/ps_998b035e_frag.h"
#include "bbgpu/shaders/ps_a0e88f56_noclip_frag.h"
#include "bbgpu/shaders/ps_a0e88f56_cldist_frag.h"
#include "bbgpu/shaders/ps_86e96401_frag.h"
#include "bbgpu/shaders/ps_4b766f62_frag.h"
#include "bbgpu/shaders/ps_3c2b7974_frag.h"
#include "bbgpu/shaders/ps_474f0123_frag.h"
#include "bbgpu/shaders/ps_483f5dc1_frag.h"
#include "bbgpu/shaders/ps_50287a64_frag.h"
#include "bbgpu/shaders/ps_52738b8a_frag.h"
#include "bbgpu/shaders/ps_dbb222eb_frag.h"
#include "bbgpu/shaders/ps_9e3394c8_frag.h"
#include "bbgpu/shaders/cs_9a9cf8a9_comp.h"
#include "bbgpu/shaders/ps_265a6d2d_frag.h"
#include "bbgpu/shaders/ps_a2c4f30a_frag.h"
#include "bbgpu/shaders/ps_ff902740_frag.h"
#include "bbgpu/shaders/ps_e80526cc_frag.h"
#include "bbgpu/shaders/vs_3deaa573_vert.h"
#include "bbgpu/shaders/vs_803b9d24_vert.h"
#include "bbgpu/shaders/vs_b10c4f55_vert.h"
#include "bbgpu/shaders/vs_ddbe557e_vert.h"
#include "bbgpu/shaders/vs_e859b6d9_vert.h"
#include "bbgpu/shaders/ps_57f3b8c2_frag.h"
#include "bbgpu/shaders/ps_4eb5a42f_frag.h"
#include "bbgpu/shaders/ps_abf92450_frag.h"
#include "bbgpu/shaders/ps_01ae5388_frag.h"
#include "bbgpu/shaders/ps_9eb30215_frag.h"
#include "bbgpu/shaders/ps_4baeaa00_frag.h"
#include "bbgpu/shaders/ps_7cde8e5f_pack_frag.h"
#include "bbgpu/shaders/ps_7cde8e5f_noclip_frag.h"
#include "bbgpu/shaders/ps_7cde8e5f_cldist_frag.h"
#include "bbgpu/shaders/ps_b25e4fae_loc2_frag.h"
#include "bbgpu/shaders/ps_b25e4fae_loc3_frag.h"
#include "bbgpu/shaders/ps_2eacb983_sss_x_frag.h"
#include "bbgpu/shaders/ps_2eacb983_sss_x_loc1_frag.h"
#include "bbgpu/shaders/ps_8c13b984_sss_y_frag.h"
#include "bbgpu/shaders/ps_8c13b984_sss_y_loc1_frag.h"
#include "bbgpu/shaders/ps_0f54e5f9_2d_frag.h"
#include "bbgpu/shaders/ps_0f54e5f9_arr_frag.h"
#include "bbgpu/shaders/ps_d3c8bb21_frag.h"
#include "bbgpu/shaders/ps_34bc187c_frag.h"
#include "bbgpu/shaders/ps_a61e325d_frag.h"
#include "bbgpu/shaders/ps_133eb139_frag.h"
#include "bbgpu/shaders/ps_8a6c7657_frag.h"
#include "bbgpu/shaders/ps_6720ae0d_frag.h"
#include "bbgpu/shaders/ps_c31bd920_frag.h"
#include "bbgpu/shaders/ps_83da8467_frag.h"
#include "bbgpu/shaders/ps_c45c51cb_frag.h"
#include "bbgpu/shaders/ps_03c8079f_pack_frag.h"
#include "bbgpu/shaders/ps_03c8079f_noclip_frag.h"
#include "bbgpu/shaders/ps_03c8079f_cldist_frag.h"
#include "bbgpu/shaders/ps_9ce84451_pack_frag.h"
#include "bbgpu/shaders/ps_9ce84451_noclip_frag.h"
#include "bbgpu/shaders/ps_9ce84451_cldist_frag.h"
#include "bbgpu/shaders/ps_95391146_noclip_frag.h"
#include "bbgpu/shaders/ps_95391146_cldist_frag.h"
#include "bbgpu/shaders/ps_ff841760_noclip_frag.h"
#include "bbgpu/shaders/ps_ff841760_cldist_frag.h"

namespace Shader::Backend::SPIRV {

namespace {

constexpr u32 kSpirvMagic = 0x07230203u;

// SPIR-V opcodes
constexpr u32 kOpSourceExtension = 2u;
constexpr u32 kOpSource = 3u;
constexpr u32 kOpSourceContinued = 4u;
constexpr u32 kOpName = 5u;
constexpr u32 kOpMemberName = 6u;
constexpr u32 kOpString = 7u;
constexpr u32 kOpExtension = 10u;
constexpr u32 kOpExtInstImport = 11u;
constexpr u32 kOpExtInst = 12u;
constexpr u32 kOpMemoryModel = 14u;
constexpr u32 kOpEntryPoint = 15u;
constexpr u32 kOpExecutionMode = 16u;
constexpr u32 kOpCapability = 17u;
constexpr u32 kOpTypeBool = 20u;
constexpr u32 kOpTypeInt = 21u;
constexpr u32 kOpTypeFloat = 22u;
constexpr u32 kOpTypeVector = 23u;
constexpr u32 kOpTypeImage = 25u;
constexpr u32 kOpTypeSampler = 26u;
constexpr u32 kOpTypeSampledImage = 27u;
constexpr u32 kOpImageQuerySizeLod = 103u;
constexpr u32 kOpImageQuerySize = 104u;
constexpr u32 kGlslStd450Pow = 26u;
constexpr u32 kGlslStd450PackHalf2x16 = 58u;
constexpr u32 kOpTypeStruct = 30u;
constexpr u32 kOpTypePointer = 32u;
constexpr u32 kOpConstant = 43u;
constexpr u32 kOpSpecConstant = 50u;
constexpr u32 kOpFunction = 54u;
constexpr u32 kOpFunctionEnd = 56u;
constexpr u32 kOpFunctionCall = 57u;
constexpr u32 kOpVariable = 59u;
constexpr u32 kOpLoad = 61u;
constexpr u32 kOpStore = 62u;
constexpr u32 kOpAccessChain = 65u;
constexpr u32 kOpInBoundsAccessChain = 66u;
constexpr u32 kOpImageTexelPointer = 67u;
constexpr u32 kOpDecorate = 71u;
constexpr u32 kOpMemberDecorate = 72u;
constexpr u32 kOpDecorationGroup = 73u;
constexpr u32 kOpGroupDecorate = 74u;
constexpr u32 kOpGroupMemberDecorate = 75u;
constexpr u32 kOpVectorShuffle = 79u;
constexpr u32 kOpCompositeConstruct = 80u;
constexpr u32 kOpCompositeExtract = 81u;
constexpr u32 kOpCopyObject = 83u;
constexpr u32 kOpImageWrite = 99u;
constexpr u32 kOpBitcast = 124u;
constexpr u32 kOpFSub = 131u;
constexpr u32 kOpFMul = 133u;
constexpr u32 kOpFDiv = 136u;
constexpr u32 kOpLogicalAnd = 167u;
constexpr u32 kOpSelect = 169u;
constexpr u32 kOpFOrdGreaterThan = 186u;
constexpr u32 kOpReturn = 253u;
constexpr u32 kOpModuleProcessed = 330u;
constexpr u32 kOpExecutionModeId = 331u;
constexpr u32 kOpDecorateId = 332u;
constexpr u32 kOpDecorateString = 5632u;
constexpr u32 kOpMemberDecorateString = 5633u;
constexpr u32 kExecModelFragment = 4u;
constexpr u32 kBuiltInFragCoord = 15u;

// Storage classes
constexpr u32 kStorageClassUniformConstant = 0u;
constexpr u32 kStorageClassInput = 1u;
constexpr u32 kStorageClassUniform = 2u;
constexpr u32 kStorageClassOutput = 3u;
constexpr u32 kStorageClassPushConstant = 9u;
constexpr u32 kStorageClassStorageBuffer = 12u;

// Decorations
constexpr u32 kDecoSpecId = 1u;
constexpr u32 kDecoBlock = 2u;
constexpr u32 kDecoBufferBlock = 3u;
constexpr u32 kDecoBuiltIn = 11u;
constexpr u32 kDecoNoPerspective = 13u;
constexpr u32 kDecoFlat = 14u;
constexpr u32 kDecoCentroid = 16u;
constexpr u32 kDecoSample = 17u;
constexpr u32 kDecoLocation = 30u;
constexpr u32 kDecoBinding = 33u;
constexpr u32 kDecoDescriptorSet = 34u;
constexpr u32 kDecoOffset = 35u;
constexpr u32 kDecoExplicitInterpAMD = 4999u;
constexpr u32 kDecoPerVertexKHR = 5285u;

// Interpolation flag bits
constexpr u8 kInterpFlat = 0x1u;
constexpr u8 kInterpNoPersp = 0x2u;
constexpr u8 kInterpCentroid = 0x4u;
constexpr u8 kInterpSample = 0x8u;

struct NativeShaderCandidate {
    u64 pgm_hash;
    std::span<const u32> words;
    const char* label;
    bool is_cldist = false;
};

constexpr std::array<NativeShaderCandidate, 166> kNativeRegistry{{
    {0x000000000f61fd27ull, PS_0F61FD27_VSM_BLUR_FRAG, "ps_0f61fd27_vsm_blur"},
    {0x000000001ae03d75ull, PS_1AE03D75_VSM_MOMENT_CLDIST_FRAG, "ps_1ae03d75_vsm_moment_cldist", true},
    {0x000000001ae03d75ull, PS_1AE03D75_VSM_MOMENT_NOCLIP_FRAG, "ps_1ae03d75_vsm_moment_noclip"},
    {0x00000000f7229091ull, PS_F7229091_BGRA_BLIT_FRAG, "ps_f7229091_bgra_blit"},
    {0x00000000ed4c7668ull, PS_ED4C7668_LUT3D_FRAG, "ps_ed4c7668_lut3d"},
    {0x00000000167daba6ull, VS_167DABA6_VSM_SHADOW_VERT, "vs_167daba6_vsm_shadow"},
    {0x000000008c08444cull, PS_8C08444C_BLUR13_FRAG, "ps_8c08444c_blur13"},
    {0x0000000032e47788ull, PS_32E47788_ATMOS_FOG_FRAG, "ps_32e47788_atmos_fog"},
    {0x000000005e224cb6ull, PS_5E224CB6_VFX_FOG_FRAG, "ps_5e224cb6_vfx_fog"},
    {0x0000000071c96598ull, PS_71C96598_VFX_FOG_FRAG, "ps_71c96598_vfx_fog"},
    {0x00000000832cdf8dull, PS_832CDF8D_FRAG, "ps_832cdf8d"},
    {0x000000002e86d610ull, PS_2E86D610_FRAG, "ps_2e86d610"},
    {0x0000000020739372ull, PS_20739372_FRAG, "ps_20739372_2mrt"},
    {0x000000009da6aacbull, VS_9DA6AACB_GBUF_VERT, "vs_9da6aacb_gbuf"},
    {0x000000006a833138ull, VS_6A833138_GBUF_INST_VERT, "vs_6a833138_gbuf_inst"},
    {0x000000007620368bull, VS_7620368B_GBUF_UV2_VERT, "vs_7620368b_gbuf_uv2"},
    {0x00000000ecbef4c7ull, VS_ECBEF4C7_GBUF_INST_UV2_VERT, "vs_ecbef4c7_gbuf_inst_uv2"},
    {0x00000000bb10e440ull, PS_BB10E440_GBUF_FRAG, "ps_bb10e440_gbuf"},
    {0x000000008aba0ecdull, PS_8ABA0ECD_GBUF_FRAG, "ps_8aba0ecd_gbuf"},
    {0x000000001c3953c6ull, PS_1C3953C6_GBUF_FRAG, "ps_1c3953c6_gbuf"},
    {0x00000000a22c7f71ull, PS_A22C7F71_PBR_FRAG, "ps_a22c7f71_pbr"},
    {0x00000000d92266b9ull, PS_D92266B9_PBR_FRAG, "ps_d92266b9_pbr"},
    {0x000000007cc2c044ull, PS_7CC2C044_PBR_FRAG, "ps_7cc2c044_pbr"},
    {0x00000000e96447c3ull, PS_E96447C3_PBR_FRAG, "ps_e96447c3_pbr"},
    {0x00000000bae5454eull, PS_BAE5454E_PBR_FRAG, "ps_bae5454e_pbr"},
    {0x000000000ef50047ull, PS_0EF50047_PBR_FRAG, "ps_0ef50047_pbr"},
    {0x00000000e0305cefull, PS_E0305CEF_POST_FRAG, "ps_e0305cef_post"},
    {0x000000002390c887ull, PS_2390C887_GBUF7_FRAG, "ps_2390c887_gbuf7"},
    {0x00000000a954e79dull, CS_A954E79D_INDIRECT_PREP_COMP, "cs_a954e79d_indirect_prep"},
    {0x00000000e55e45ebull, PS_E55E45EB_FRAG, "ps_e55e45eb_godrays"},
    {0x000000005c02eaf8ull, PS_5C02EAF8_FRAG, "ps_5c02eaf8_tonemap"},
    {0x0000000011ffdfb5ull, PS_11FFDFB5_FRAG, "ps_11ffdfb5_bilateral"},
    {0x00000000111fce32ull, PS_111FCE32_FRAG, "ps_111fce32_dof_lerp"},
    {0x00000000cbbca5dcull, PS_CBBCA5DC_FRAG, "ps_cbbca5dc_ssao"},
    {0x00000000f55643deull, PS_F55643DE_FRAG, "ps_f55643de_csm_pcf"},
    {0x0000000038d65b32ull, PS_38D65B32_FRAG, "ps_38d65b32_gamma_lut1d"},
    {0x000000006b42fc89ull, PS_6B42FC89_FRAG, "ps_6b42fc89_pbr_3pt_vsm"},
    {0x00000000637500e0ull, VS_637500E0_VERT, "vs_637500e0_godrays"},
    {0x00000000061fbbf6ull, VS_061FBBF6_VERT, "vs_061fbbf6_post_quad"},
    {0x000000001ea5a07eull, VS_1EA5A07E_VERT, "vs_1ea5a07e_tonemap"},
    {0x00000000370174f7ull, PS_370174F7_FRAG, "ps_370174f7_pbr_1pt"},
    {0x00000000d22cbfd1ull, PS_D22CBFD1_FRAG, "ps_d22cbfd1_pbr_3pt"},
    {0x00000000149432ffull, PS_149432FF_FRAG, "ps_149432ff_pbr_4pt"},
    {0x000000005de04266ull, PS_5DE04266_FRAG, "ps_5de04266_pbr_5pt"},
    {0x000000003fe9e964ull, PS_3FE9E964_FRAG, "ps_3fe9e964_ibr"},
    {0x000000002140da2bull, PS_2140DA2B_FRAG, "ps_2140da2b_gbuf6"},
    {0x00000000dda49e89ull, PS_DDA49E89_FRAG, "ps_dda49e89_light_vol"},
    {0x0000000002cd8f9bull, PS_02CD8F9B_FRAG, "ps_02cd8f9b_2mrt"},
    {0x0000000007d07cf3ull, PS_07D07CF3_FRAG, "ps_07d07cf3_pbr_6pt"},
    {0x000000000b2ace4cull, PS_0B2ACE4C_FRAG, "ps_0b2ace4c_pbr_9pt"},
    {0x00000000186d69d5ull, PS_186D69D5_FRAG, "ps_186d69d5_pbr_2pt"},
    {0x00000000201cb43dull, PS_201CB43D_FRAG, "ps_201cb43d_pbr_10pt"},
    {0x0000000022b357f3ull, PS_22B357F3_FRAG, "ps_22b357f3_pbr_11pt"},
    {0x000000003105494cull, PS_3105494C_FRAG, "ps_3105494c_pbr_4pt"},
    {0x0000000031b90cc5ull, PS_31B90CC5_FRAG, "ps_31b90cc5_2mrt"},
    {0x0000000041d3ce4bull, PS_41D3CE4B_FRAG, "ps_41d3ce4b_2mrt"},
    {0x0000000044a82ffbull, PS_44A82FFB_FRAG, "ps_44a82ffb_2mrt"},
    {0x00000000505ebdbeull, PS_505EBDBE_FRAG, "ps_505ebdbe_pbr_10pt"},
    {0x000000005d7150daull, PS_5D7150DA_FRAG, "ps_5d7150da_pbr_6pt"},
    {0x000000005f76eb3dull, PS_5F76EB3D_FRAG, "ps_5f76eb3d_pbr_11pt"},
    {0x00000000600f86b0ull, PS_600F86B0_FRAG, "ps_600f86b0_pbr_2pt"},
    {0x00000000799bfa32ull, PS_799BFA32_FRAG, "ps_799bfa32_pbr_12pt"},
    {0x0000000088ae6537ull, PS_88AE6537_FRAG, "ps_88ae6537_2mrt"},
    {0x00000000896e7242ull, PS_896E7242_FRAG, "ps_896e7242_2mrt"},
    {0x00000000898dabb3ull, PS_898DABB3_FRAG, "ps_898dabb3_2mrt"},
    {0x0000000089f9ee3eull, PS_89F9EE3E_FRAG, "ps_89f9ee3e_pbr_3pt"},
    {0x000000008d5387d9ull, PS_8D5387D9_FRAG, "ps_8d5387d9_pbr_7pt"},
    {0x000000008ea5be99ull, PS_8EA5BE99_FRAG, "ps_8ea5be99_2mrt"},
    {0x000000009f9ef267ull, PS_9F9EF267_FRAG, "ps_9f9ef267_pbr_12pt"},
    {0x00000000b59b4c4eull, PS_B59B4C4E_FRAG, "ps_b59b4c4e_pbr_9pt"},
    {0x00000000b5b52d63ull, PS_B5B52D63_FRAG, "ps_b5b52d63_2mrt"},
    {0x00000000bb2ac1cbull, PS_BB2AC1CB_FRAG, "ps_bb2ac1cb_pbr_3pt"},
    {0x00000000205c82b3ull, PS_205C82B3_FRAG, "ps_205c82b3_pbr_4pt"},
    {0x00000000c6edb19aull, PS_C6EDB19A_FRAG, "ps_c6edb19a_pbr_8pt"},
    {0x00000000d729c469ull, PS_D729C469_FRAG, "ps_d729c469_2mrt"},
    {0x00000000d75fe2ffull, PS_D75FE2FF_FRAG, "ps_d75fe2ff_pbr_5pt"},
    {0x00000000f2531727ull, PS_F2531727_FRAG, "ps_f2531727_pbr_7pt"},
    {0x00000000f40da260ull, PS_F40DA260_FRAG, "ps_f40da260_pbr_1pt"},
    {0x00000000f81596cdull, PS_F81596CD_FRAG, "ps_f81596cd_pbr_8pt"},
    {0x00000000006c079bull, PS_006C079B_FRAG, "ps_006c079b_csm"},
    {0x000000004fd8db00ull, PS_4FD8DB00_FRAG, "ps_4fd8db00_zpre"},
    {0x000000005e4596f4ull, PS_5E4596F4_FRAG, "ps_5e4596f4_1mrt"},
    {0x000000005e67d866ull, PS_5E67D866_FRAG, "ps_5e67d866_tonemap_hd"},
    {0x0000000070bb42afull, PS_70BB42AF_FRAG, "ps_70bb42af_gbuf6"},
    {0x00000000749e4f9eull, PS_749E4F9E_FRAG, "ps_749e4f9e_half"},
    {0x00000000765450dfull, PS_765450DF_FRAG, "ps_765450df_fog_vol"},
    {0x000000008650418full, PS_8650418F_FRAG, "ps_8650418f_post"},
    {0x000000009837d1c8ull, PS_9837D1C8_FRAG, "ps_9837d1c8_depth"},
    {0x000000009e1cb278ull, PS_9E1CB278_FRAG, "ps_9e1cb278_dof"},
    {0x00000000a291c498ull, PS_A291C498_FRAG, "ps_a291c498_screen"},
    {0x00000000a89e01e9ull, PS_A89E01E9_FRAG, "ps_a89e01e9_gbuf6"},
    {0x00000000ab4e5342ull, PS_AB4E5342_FRAG, "ps_ab4e5342_2mrt"},
    {0x00000000babda34dull, PS_BABDA34D_FRAG, "ps_babda34d_1mrt"},
    {0x00000000bd1d09f0ull, PS_BD1D09F0_FRAG, "ps_bd1d09f0_mist"},
    {0x00000000c575bc29ull, PS_C575BC29_FRAG, "ps_c575bc29_2mrt"},
    {0x00000000ca7226ecull, PS_CA7226EC_FRAG, "ps_ca7226ec_gbuf6"},
    {0x00000000ccbf44a6ull, PS_CCBF44A6_FRAG, "ps_ccbf44a6_post"},
    {0x00000000dbeccd9cull, PS_DBECCD9C_FRAG, "ps_dbeccd9c_gbuf6"},
    {0x00000000e21e283aull, PS_E21E283A_FRAG, "ps_e21e283a_gbuf6"},
    {0x00000000e54449c7ull, PS_E54449C7_FRAG, "ps_e54449c7_gbuf6"},
    {0x00000000fbe7c4b6ull, PS_FBE7C4B6_FRAG, "ps_fbe7c4b6_bloom"},
    {0x000000006c2323c2ull, PS_6C2323C2_FRAG, "ps_6c2323c2_ssr_raymarch"},
    {0x000000006320bb24ull, PS_6320BB24_FRAG, "ps_6320bb24_ssr_mip_blur"},
    {0x00000000e820ee9dull, PS_E820EE9D_FRAG, "ps_e820ee9d_ssr_hiz_depth"},
    {0x00000000998b035eull, PS_998B035E_FRAG, "ps_998b035e_gbuf6_alpha"},
    {0x00000000a0e88f56ull, PS_A0E88F56_NOCLIP_FRAG, "ps_a0e88f56_csm_depth_noclip"},
    {0x00000000a0e88f56ull, PS_A0E88F56_CLDIST_FRAG, "ps_a0e88f56_vsm_depth_cldist", true},
    {0x0000000086e96401ull, PS_86E96401_FRAG, "ps_86e96401_yebis_copy"},
    {0x000000004b766f62ull, PS_4B766F62_FRAG, "ps_4b766f62_yebis_tap1"},
    {0x000000003c2b7974ull, PS_3C2B7974_FRAG, "ps_3c2b7974_yebis_tap3"},
    {0x00000000474f0123ull, PS_474F0123_FRAG, "ps_474f0123_yebis_tap4"},
    {0x00000000483f5dc1ull, PS_483F5DC1_FRAG, "ps_483f5dc1_yebis_tap5"},
    {0x0000000050287a64ull, PS_50287A64_FRAG, "ps_50287a64_gbuf6_foliage"},
    {0x0000000052738b8aull, PS_52738B8A_FRAG, "ps_52738b8a_gbuf6_foliage2"},
    {0x00000000dbb222ebull, PS_DBB222EB_FRAG, "ps_dbb222eb_gbuf6_foliage_lm"},
    {0x000000009e3394c8ull, PS_9E3394C8_FRAG, "ps_9e3394c8_gbuf6_foliage"},
    {0x000000008747a367ull, VS_8747A367_VERT, "vs_8747a367_light_acc"},
    {0x0000000024042a9bull, VS_24042A9B_VERT, "vs_24042a9b_scaleform_texgen"},
    {0x000000009a9cf8a9ull, CS_9A9CF8A9_COMP, "cs_9a9cf8a9_yebis_clear"},
    {0x00000000265a6d2dull, PS_265A6D2D_FRAG, "ps_265a6d2d_yebis_tap2"},
    {0x00000000a2c4f30aull, PS_A2C4F30A_FRAG, "ps_a2c4f30a_yebis_dof_comp"},
    {0x00000000ff902740ull, PS_FF902740_FRAG, "ps_ff902740_yebis_coc"},
    {0x00000000e80526ccull, PS_E80526CC_FRAG, "ps_e80526cc_yebis_tap7"},
    {0x000000003deaa573ull, VS_3DEAA573_VERT, "vs_3deaa573_gbuf_skin4"},
    {0x00000000ddbe557eull, VS_DDBE557E_VERT, "vs_ddbe557e_gbuf_foliage_skin4"},
    {0x00000000803b9d24ull, VS_803B9D24_VERT, "vs_803b9d24_gbuf_foliage_uv2"},
    {0x00000000b10c4f55ull, VS_B10C4F55_VERT, "vs_b10c4f55_gbuf_foliage_dual_skin4"},
    {0x00000000e859b6d9ull, VS_E859B6D9_VERT, "vs_e859b6d9_gbuf_foliage_inst_uv2"},
    {0x0000000057f3b8c2ull, PS_57F3B8C2_FRAG, "ps_57f3b8c2_bloom_copy"},
    {0x000000004eb5a42full, PS_4EB5A42F_FRAG, "ps_4eb5a42f_yebis_glare_thresh"},
    {0x00000000abf92450ull, PS_ABF92450_FRAG, "ps_abf92450_motblur_tile_dilate"},
    {0x0000000001ae5388ull, PS_01AE5388_FRAG, "ps_01ae5388_ssr_hiz_min4"},
    {0x000000009eb30215ull, PS_9EB30215_FRAG, "ps_9eb30215_const_fill"},
    {0x000000004baeaa00ull, PS_4BAEAA00_FRAG, "ps_4baeaa00_scaleform_cxform_bgra"},
    {0x000000007cde8e5full, PS_7CDE8E5F_PACK_FRAG, "ps_7cde8e5f_shadow_pack"},
    {0x000000007cde8e5full, PS_7CDE8E5F_NOCLIP_FRAG, "ps_7cde8e5f_shadow_noclip"},
    {0x000000007cde8e5full, PS_7CDE8E5F_CLDIST_FRAG, "ps_7cde8e5f_shadow_cldist", true},
    {0x00000000b25e4faeull, PS_B25E4FAE_LOC2_FRAG, "ps_b25e4fae_motblur_alpha_loc2"},
    {0x00000000b25e4faeull, PS_B25E4FAE_LOC3_FRAG, "ps_b25e4fae_motblur_alpha_loc3"},
    {0x000000002eacb983ull, PS_2EACB983_SSS_X_FRAG, "ps_2eacb983_sss_blur_x"},
    {0x000000002eacb983ull, PS_2EACB983_SSS_X_LOC1_FRAG, "ps_2eacb983_sss_blur_x_loc1"},
    {0x000000008c13b984ull, PS_8C13B984_SSS_Y_FRAG, "ps_8c13b984_sss_blur_y"},
    {0x000000008c13b984ull, PS_8C13B984_SSS_Y_LOC1_FRAG, "ps_8c13b984_sss_blur_y_loc1"},
    {0x000000000f54e5f9ull, PS_0F54E5F9_2D_FRAG, "ps_0f54e5f9_gbuf6_alpha_2d"},
    {0x000000000f54e5f9ull, PS_0F54E5F9_ARR_FRAG, "ps_0f54e5f9_gbuf6_alpha_arr"},
    {0x00000000d3c8bb21ull, PS_D3C8BB21_FRAG, "ps_d3c8bb21_motblur_vel_combine"},
    {0x0000000034bc187cull, PS_34BC187C_FRAG, "ps_34bc187c_motblur_obj_vel_opaque"},
    {0x00000000a61e325dull, PS_A61E325D_FRAG, "ps_a61e325d_glow_blur13"},
    {0x00000000133eb139ull, PS_133EB139_FRAG, "ps_133eb139_decal_5mrt"},
    {0x000000008a6c7657ull, PS_8A6C7657_FRAG, "ps_8a6c7657_fwd_pbr_csm"},
    {0x000000006720ae0dull, PS_6720AE0D_FRAG, "ps_6720ae0d_fwd_lm_sss_csm"},
    {0x00000000c31bd920ull, PS_C31BD920_FRAG, "ps_c31bd920_fwd_lm_ibl_csm"},
    {0x0000000083da8467ull, PS_83DA8467_FRAG, "ps_83da8467_ssao_reproj"},
    {0x00000000c45c51cbull, PS_C45C51CB_FRAG, "ps_c45c51cb_ssao_upscale"},
    {0x0000000003c8079full, PS_03C8079F_PACK_FRAG, "ps_03c8079f_shadow_alpha_pack"},
    {0x0000000003c8079full, PS_03C8079F_NOCLIP_FRAG, "ps_03c8079f_shadow_alpha_noclip"},
    {0x0000000003c8079full, PS_03C8079F_CLDIST_FRAG, "ps_03c8079f_shadow_alpha_cldist", true},
    {0x000000009ce84451ull, PS_9CE84451_PACK_FRAG, "ps_9ce84451_shadow_alpha_pack"},
    {0x000000009ce84451ull, PS_9CE84451_NOCLIP_FRAG, "ps_9ce84451_shadow_alpha_noclip"},
    {0x000000009ce84451ull, PS_9CE84451_CLDIST_FRAG, "ps_9ce84451_shadow_alpha_cldist", true},
    {0x0000000012483d6dull, PS_1AE03D75_VSM_MOMENT_CLDIST_FRAG, "ps_12483d6d_vsm_moment_cldist", true},
    {0x0000000012483d6dull, PS_1AE03D75_VSM_MOMENT_NOCLIP_FRAG, "ps_12483d6d_vsm_moment_noclip"},
    {0x0000000095391146ull, PS_95391146_CLDIST_FRAG, "ps_95391146_vsm_alpha_cldist", true},
    {0x0000000095391146ull, PS_95391146_NOCLIP_FRAG, "ps_95391146_vsm_alpha_noclip"},
    {0x00000000ff841760ull, PS_FF841760_CLDIST_FRAG, "ps_ff841760_vsm_alpha_cldist", true},
    {0x00000000ff841760ull, PS_FF841760_NOCLIP_FRAG, "ps_ff841760_vsm_alpha_noclip"},
}};

struct DescSlot {
    u32 set = 0;
    u32 binding = 0;
    u32 kind_tag = 0;
};

struct SpvInterfaceSig {
    u32 exec_model = 0xFFFFFFFFu;
    bool has_per_vertex_input = false;
    bool has_cldist = false;
    bool has_frag0_swizzle = false;
    bool bgra_export = false;
    bool has_image_query_size = false;
    bool has_pow = false;
    u64 in_loc_mask = 0;
    u64 out_loc_mask = 0;
    std::array<u8, 64> in_interp{};
    std::array<u8, 64> in_comps{};
    std::array<u8, 64> out_comps{};
    std::vector<DescSlot> descs;
};

bool ExtractInterfaceSig(std::span<const u32> spv, SpvInterfaceSig& sig) {
    if (spv.size() < 5 || spv[0] != kSpirvMagic) {
        return false;
    }
    const u32 bound = spv[3];
    if (bound == 0 || bound > 2'000'000u) {
        return false;
    }

    std::vector<u8> type_comps(bound, 0u);
    std::vector<u8> is_int32_type(bound, 0u);
    std::vector<u8> is_const_id(bound, 0u);
    std::vector<u32> const_u32_val(bound, 0xFFFFFFFFu);
    std::vector<u32> type_desc_tag(bound, 0u);
    std::vector<u8> struct_deco(bound, 0u); // 1 = Block, 2 = BufferBlock
    std::vector<u32> ptr_sc(bound, 0xFFFFFFFFu);
    std::vector<u32> ptr_pointee(bound, 0u);

    std::vector<u8> var_has_loc(bound, 0u);
    std::vector<u32> var_loc(bound, 0u);
    std::vector<u8> var_has_builtin(bound, 0u);
    std::vector<u8> var_interp(bound, 0u);
    std::vector<u8> var_per_vertex(bound, 0u);
    std::vector<u8> var_is_cldist(bound, 0u);
    std::vector<u8> var_has_binding(bound, 0u);
    std::vector<u32> var_binding(bound, 0u);
    std::vector<u32> var_set(bound, 0u);
    std::vector<u8> var_used(bound, 0u);

    std::vector<u8> frag0_ac_comp(bound, 0xFFu);
    std::vector<u32> extract_src(bound, 0u);
    std::vector<u32> extract_idx(bound, 0xFFFFFFFFu);
    std::array<u32, 4> frag0_store_val{};
    u32 frag0_var_id = 0xFFFFFFFFu;
    u32 glsl_std_450_id = 0xFFFFFFFFu;

    struct VarRec {
        u32 id;
        u32 ptr_type;
        u32 sc;
    };
    std::vector<VarRec> global_vars;
    bool in_func = false;

    for (size_t pos = 5; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0 || pos + wc > spv.size()) {
            return false;
        }
        const u32* w = &spv[pos];
        if (op == kOpFunction) {
            if (!in_func) {
                for (const auto& v : global_vars) {
                    if (v.sc == kStorageClassOutput && !var_has_builtin[v.id] &&
                        var_has_loc[v.id] && var_loc[v.id] == 0u) {
                        frag0_var_id = v.id;
                        break;
                    }
                }
            }
            in_func = true;
        }
        if (in_func) {
            // Track which global descriptor variables are actually referenced inside functions
            // (so unreferenced pre-spirv-opt declarations like %clip_planes are ignored),
            // and inspect exact `frag_color0` component export order (RGBA vs BGRA).
            switch (op) {
            case kOpLoad:
            case kOpImageTexelPointer:
            case kOpCopyObject:
                if (wc >= 4 && w[3] < bound) {
                    var_used[w[3]] = 1u;
                }
                break;
            case kOpAccessChain:
            case kOpInBoundsAccessChain:
                if (wc >= 4 && w[3] < bound) {
                    var_used[w[3]] = 1u;
                    if (wc == 5 && w[2] < bound && w[3] == frag0_var_id && w[4] < bound &&
                        const_u32_val[w[4]] < 4u) {
                        frag0_ac_comp[w[2]] = static_cast<u8>(const_u32_val[w[4]]);
                    }
                }
                break;
            case kOpCompositeExtract:
                if (wc == 5 && w[2] < bound) {
                    extract_src[w[2]] = w[3];
                    extract_idx[w[2]] = w[4];
                }
                break;
            case kOpStore:
                if (wc >= 3 && w[1] < bound) {
                    var_used[w[1]] = 1u;
                    const u8 comp = frag0_ac_comp[w[1]];
                    if (comp < 4u) {
                        frag0_store_val[comp] = w[2];
                    }
                }
                break;
            case kOpExtInst:
                if (wc >= 5 && w[3] == glsl_std_450_id && w[4] == kGlslStd450Pow) {
                    sig.has_pow = true;
                }
                if (wc >= 6 && w[5] < bound) {
                    var_used[w[5]] = 1u;
                }
                break;
            case kOpFunctionCall:
                for (u32 i = 3; i < wc; ++i) {
                    if (w[i] < bound) {
                        var_used[w[i]] = 1u;
                    }
                }
                break;
            case kOpImageQuerySizeLod:
            case kOpImageQuerySize:
                sig.has_image_query_size = true;
                break;
            default:
                break;
            }
            pos += wc;
            continue;
        }

        switch (op) {
        case kOpName:
            if (wc >= 3 && w[1] < bound) {
                const char* s = reinterpret_cast<const char*>(&w[2]);
                const size_t max_chars = (wc - 2u) * 4u;
                if (std::memchr(s, '\0', max_chars) != nullptr &&
                    std::strncmp(s, "cldist_attr", 11u) == 0) {
                    var_is_cldist[w[1]] = 1u;
                }
            }
            break;
        case kOpExtInstImport:
            if (wc >= 3) {
                const char* s = reinterpret_cast<const char*>(&w[2]);
                const size_t max_chars = (wc - 2u) * 4u;
                if (std::memchr(s, '\0', max_chars) != nullptr &&
                    std::strcmp(s, "GLSL.std.450") == 0) {
                    glsl_std_450_id = w[1];
                }
            }
            break;
        case kOpEntryPoint:
            if (wc >= 4 && sig.exec_model == 0xFFFFFFFFu) {
                sig.exec_model = w[1];
            }
            break;
        case kOpDecorate:
            if (wc >= 3 && w[1] < bound) {
                const u32 target = w[1];
                const u32 deco = w[2];
                if (deco == kDecoLocation && wc >= 4) {
                    var_has_loc[target] = 1u;
                    var_loc[target] = w[3];
                } else if (deco == kDecoBuiltIn) {
                    var_has_builtin[target] = 1u;
                } else if (deco == kDecoFlat) {
                    var_interp[target] |= kInterpFlat;
                } else if (deco == kDecoNoPerspective) {
                    var_interp[target] |= kInterpNoPersp;
                } else if (deco == kDecoCentroid) {
                    var_interp[target] |= kInterpCentroid;
                } else if (deco == kDecoSample) {
                    var_interp[target] |= kInterpSample;
                } else if (deco == kDecoPerVertexKHR || deco == kDecoExplicitInterpAMD) {
                    var_per_vertex[target] = 1u;
                } else if (deco == kDecoBinding && wc >= 4) {
                    var_has_binding[target] = 1u;
                    var_binding[target] = w[3];
                } else if (deco == kDecoDescriptorSet && wc >= 4) {
                    var_set[target] = w[3];
                } else if (deco == kDecoBlock) {
                    struct_deco[target] = 1u;
                } else if (deco == kDecoBufferBlock) {
                    struct_deco[target] = 2u;
                }
            }
            break;
        case kOpTypeInt:
            if (wc >= 4 && w[1] < bound) {
                type_comps[w[1]] = 1u;
                if (w[2] == 32u) {
                    is_int32_type[w[1]] = 1u;
                }
            }
            break;
        case kOpTypeFloat:
            if (wc >= 3 && w[1] < bound) {
                type_comps[w[1]] = 1u;
            }
            break;
        case kOpConstant:
            if (wc >= 4 && w[1] < bound && w[2] < bound) {
                is_const_id[w[2]] = 1u;
                if (wc == 4 && is_int32_type[w[1]]) {
                    const_u32_val[w[2]] = w[3];
                }
            }
            break;
        case kOpTypeVector:
            if (wc == 4 && w[1] < bound && w[3] <= 4u) {
                type_comps[w[1]] = static_cast<u8>(w[3]);
            }
            break;
        case kOpTypeImage:
            if (wc >= 8 && w[1] < bound) {
                // Tag encodes Image (0x1000) + dim + arrayed + ms + sampled (ignore depth hint w[4],
                // which glslang sets to 0 while EmitSPIRV also sets 0 or 1).
                const u32 dim = w[3] & 0x7u;
                const u32 arrayed = (w[5] & 0x1u) << 3;
                const u32 ms = (w[6] & 0x1u) << 4;
                const u32 sampled = (w[7] & 0x3u) << 5;
                type_desc_tag[w[1]] = 0x1000u | dim | arrayed | ms | sampled;
            }
            break;
        case kOpTypeSampler:
            if (wc == 2 && w[1] < bound) {
                type_desc_tag[w[1]] = 0x2000u;
            }
            break;
        case kOpTypeSampledImage:
            if (wc == 3 && w[1] < bound && w[2] < bound) {
                type_desc_tag[w[1]] = 0x3000u | (type_desc_tag[w[2]] & 0xFFFu);
            }
            break;
        case kOpTypeStruct:
            if (wc >= 2 && w[1] < bound) {
                type_desc_tag[w[1]] = 0x4000u;
            }
            break;
        case kOpTypePointer:
            if (wc == 4 && w[1] < bound && w[3] < bound) {
                ptr_sc[w[1]] = w[2];
                ptr_pointee[w[1]] = w[3];
            }
            break;
        case kOpVariable:
            if (wc >= 4 && w[1] < bound && w[2] < bound) {
                global_vars.push_back({w[2], w[1], w[3]});
            }
            break;
        default:
            break;
        }
        pos += wc;
    }

    if (sig.exec_model == 0xFFFFFFFFu) {
        return false;
    }

    for (const auto& v : global_vars) {
        const u32 pointee = ptr_pointee[v.ptr_type];
        if (v.sc == kStorageClassInput) {
            if (!var_used[v.id] || var_has_builtin[v.id] ||
                (pointee < bound && struct_deco[pointee] != 0 && !var_has_loc[v.id])) {
                continue;
            }
            if (var_per_vertex[v.id]) {
                sig.has_per_vertex_input = true;
            }
            if (var_is_cldist[v.id]) {
                sig.has_cldist = true;
            }
            if (!var_has_loc[v.id] || var_loc[v.id] >= 64u) {
                return false;
            }
            const u32 loc = var_loc[v.id];
            sig.in_loc_mask |= (1ull << loc);
            sig.in_interp[loc] = var_interp[v.id];
            sig.in_comps[loc] = (pointee < bound) ? type_comps[pointee] : 0u;
        } else if (v.sc == kStorageClassOutput) {
            if (var_has_builtin[v.id] ||
                (pointee < bound && struct_deco[pointee] != 0 && !var_has_loc[v.id])) {
                continue;
            }
            if (var_is_cldist[v.id]) {
                sig.has_cldist = true;
            }
            if (!var_has_loc[v.id] || var_loc[v.id] >= 64u) {
                return false;
            }
            const u32 loc = var_loc[v.id];
            sig.out_loc_mask |= (1ull << loc);
            sig.out_comps[loc] = (pointee < bound) ? type_comps[pointee] : 0u;
        } else if (var_has_binding[v.id] && var_used[v.id]) {
            u32 kind_tag = 0;
            if (v.sc == kStorageClassStorageBuffer) {
                kind_tag = 0x5001u; // SSBO
            } else if (v.sc == kStorageClassUniform) {
                kind_tag = (pointee < bound && struct_deco[pointee] == 2u) ? 0x5001u : 0x5002u;
            } else if (v.sc == kStorageClassUniformConstant && pointee < bound) {
                kind_tag = type_desc_tag[pointee];
            }
            if (kind_tag == 0) {
                return false;
            }
            // Deduplicate aliased views on the same (set, binding) (e.g. u32/u16/u8 SSBO aliases).
            bool found = false;
            for (const auto& existing : sig.descs) {
                if (existing.set == var_set[v.id] && existing.binding == var_binding[v.id]) {
                    if (existing.kind_tag != kind_tag) {
                        return false;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                sig.descs.push_back({var_set[v.id], var_binding[v.id], kind_tag});
            }
        }
    }

    std::ranges::sort(sig.descs, [](const DescSlot& a, const DescSlot& b) {
        return (a.set != b.set) ? (a.set < b.set) : (a.binding < b.binding);
    });
    const u32 v0 = frag0_store_val[0];
    const u32 v1 = frag0_store_val[1];
    const u32 v2 = frag0_store_val[2];
    if (v0 != 0u && v2 != 0u && v0 < bound && v2 < bound) {
        if (extract_src[v0] != 0u && extract_src[v0] == extract_src[v2]) {
            if (extract_idx[v0] == 2u && extract_idx[v2] == 0u) {
                sig.has_frag0_swizzle = true;
                sig.bgra_export = true;
            } else if (extract_idx[v0] == 0u && extract_idx[v2] == 2u) {
                sig.has_frag0_swizzle = true;
                sig.bgra_export = false;
            }
        } else if (v1 != 0u && v1 < bound && !is_const_id[v0] && !is_const_id[v1] &&
                   !is_const_id[v2]) {
            if (v0 > v1 && v1 > v2) {
                sig.has_frag0_swizzle = true;
                sig.bgra_export = true;
            } else if (v0 < v1 && v1 < v2) {
                sig.has_frag0_swizzle = true;
                sig.bgra_export = false;
            }
        }
    }
    return true;
}

bool ParseEnvFlag(const char* name, bool default_value) noexcept {
    const char* v = std::getenv(name);
    if (!v || !*v) {
        return default_value;
    }
    return !(v[0] == '0' && v[1] == '\0');
}

u32 ParseEnvU32(const char* name, u32 def) noexcept {
    const char* v = std::getenv(name);
    if (!v || !*v) {
        return def;
    }
    char* end = nullptr;
    const unsigned long val = std::strtoul(v, &end, 10);
    return (end && end != v) ? static_cast<u32>(val) : def;
}

std::atomic<bool> g_live_env_inited{false};
std::atomic<bool> g_live_native_enabled{true};
std::atomic<u32> g_live_skip_min{0xFFFFFFFFu};
std::atomic<u32> g_live_skip_max{0xFFFFFFFFu};
constexpr std::size_t kNativePinWords = 4u; // 256-bit lock-free skip-pin bitset
constexpr u32 kMaxNativePinBits = static_cast<u32>(kNativePinWords * 64u);
std::array<std::atomic<u64>, kNativePinWords> g_live_pinned_skips{};
std::mutex g_live_pin_mutex;
std::atomic<u64> g_live_bisect_epoch{0u};

bool IsNativePinBitSet(u32 idx) noexcept {
    if (idx >= kMaxNativePinBits) {
        return false;
    }
    const u64 word = g_live_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
    return ((word >> (idx & 63u)) & 1ULL) != 0ULL;
}

void EnsureLiveNativeShaderEnvInit() noexcept {
    if (g_live_env_inited.load(std::memory_order_acquire)) {
        return;
    }
    static std::mutex s_init_mutex;
    std::scoped_lock lk{s_init_mutex};
    if (g_live_env_inited.load(std::memory_order_relaxed)) {
        return;
    }
    g_live_native_enabled.store(ParseEnvFlag("BB_NATIVE_SHADERS", true),
                                std::memory_order_relaxed);
    g_live_skip_min.store(ParseEnvU32("BB_NATIVE_SHADER_SKIP_MIN", 0xFFFFFFFFu),
                          std::memory_order_relaxed);
    g_live_skip_max.store(ParseEnvU32("BB_NATIVE_SHADER_SKIP_MAX", 0xFFFFFFFFu),
                          std::memory_order_relaxed);
    g_live_env_inited.store(true, std::memory_order_release);
}

} // namespace

bool NativeShadersEnabled() noexcept {
    EnsureLiveNativeShaderEnvInit();
    return g_live_native_enabled.load(std::memory_order_relaxed);
}

u32 NativeShadersMinIdx() noexcept {
    static const u32 min_idx = ParseEnvU32("BB_NATIVE_SHADER_MIN", 0u);
    return min_idx;
}

u32 NativeShadersMaxIdx() noexcept {
    static const u32 max_idx =
        ParseEnvU32("BB_NATIVE_SHADER_MAX", static_cast<u32>(kNativeRegistry.size() - 1u));
    return max_idx;
}

namespace {

enum class BgraMode : u8 {
    RgbaOnly,
    BgraOnly,
    SpecConstBgra,
};

constexpr BgraMode ExpectedBgraMode(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case 0x0000000057f3b8c2ull: // ps_57f3b8c2_bloom_copy
    case 0x00000000f7229091ull: // ps_f7229091_bgra_blit
    case 0x000000008c08444cull: // ps_8c08444c_blur13
    case 0x00000000ed4c7668ull: // ps_ed4c7668_lut3d
    case 0x00000000a61e325dull: // ps_a61e325d_glow_blur13
        return BgraMode::SpecConstBgra;
    case 0x000000005c02eaf8ull: // ps_5c02eaf8_tonemap
    case 0x000000005e67d866ull: // ps_5e67d866_tonemap_hd
    case 0x0000000038d65b32ull: // ps_38d65b32_gamma_lut1d
    case 0x000000005e4596f4ull: // ps_5e4596f4_1mrt
    case 0x00000000babda34dull: // ps_babda34d_1mrt
    case 0x000000004baeaa00ull: // ps_4baeaa00_scaleform_cxform_bgra
        return BgraMode::BgraOnly;
    default:
        return BgraMode::RgbaOnly;
    }
}

constexpr size_t ExpectedVsConsecutiveBufs(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case 0x000000008747a367ull:
    case 0x0000000024042a9bull:
        return 1u;
    case 0x000000003deaa573ull:
    case 0x00000000ddbe557eull:
    case 0x00000000803b9d24ull:
    case 0x00000000e859b6d9ull:
        return 4u;
    case 0x00000000b10c4f55ull:
        return 5u;
    default:
        return 0u;
    }
}

s32 ExtractFirstConsecutiveBufSlot(std::span<const u32> spv, size_t expected_count) {
    if (expected_count == 0u || expected_count > 40u || spv.size() < 5 || spv[0] != kSpirvMagic) {
        return -1;
    }
    const u32 bound = spv[3];
    if (bound == 0 || bound > 2'000'000u) {
        return -1;
    }
    std::vector<u8> is_u32_type(bound, 0u);
    std::vector<u32> const_u32_val(bound, 0xFFFFFFFFu);
    u32 push_data_id = 0xFFFFFFFFu;
    u64 buf_off_mask = 0ull;
    u64 ssbo_mask = 0ull;
    bool buf_off_invalid = false;
    bool ssbo_invalid = false;
    bool in_func = false;

    for (size_t pos = 5; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0 || pos + wc > spv.size()) {
            return -1;
        }
        const u32* w = &spv[pos];
        if (op == kOpFunction) {
            in_func = true;
        }
        if (!in_func) {
            if (op == kOpName && wc >= 3) {
                const char* s = reinterpret_cast<const char*>(&w[2]);
                const size_t max_chars = (wc - 2u) * 4u;
                if (std::memchr(s, '\0', max_chars) != nullptr) {
                    if (s[0] == 'b' && s[1] == 'u' && s[2] == 'f' && s[3] >= '0' && s[3] <= '9') {
                        u32 val = 0u;
                        size_t p = 3u;
                        while (s[p] >= '0' && s[p] <= '9') {
                            val = (val < 100u) ? (val * 10u + static_cast<u32>(s[p] - '0')) : 100u;
                            ++p;
                        }
                        if (std::strcmp(s + p, "_off") == 0) {
                            if (val >= 40u || (buf_off_mask & (1ull << val)) != 0ull) {
                                buf_off_invalid = true;
                            } else {
                                buf_off_mask |= (1ull << val);
                            }
                        }
                    } else if (s[0] == 's' && s[1] == 's' && s[2] == 'b' && s[3] == 'o' &&
                               s[4] == '_' && s[5] >= '0' && s[5] <= '9') {
                        // On GPUs with minStorageBufferOffsetAlignment == 4 (all AMD GPUs),
                        // `profile.needs_buffer_offsets` is false so `DefineBufferProperties()`
                        // emits zero `buf{N}_off` names. `DefineBuffers()` still unconditionally
                        // emits `ssbo_{N + 1}` for every Guest SSBO (post-incrementing
                        // `binding.buffer++` before calling `DefineBuffer()`), with aliased
                        // element-type views sharing the same name.
                        u32 val = 0u;
                        size_t p = 5u;
                        while (s[p] >= '0' && s[p] <= '9') {
                            val = (val < 100u) ? (val * 10u + static_cast<u32>(s[p] - '0')) : 100u;
                            ++p;
                        }
                        if (s[p] == '\0') {
                            if (val == 0u || val > 40u) {
                                ssbo_invalid = true;
                            } else {
                                ssbo_mask |= (1ull << (val - 1u));
                            }
                        }
                    }
                }
            } else if (op == kOpTypeInt && wc == 4 && w[1] < bound && w[2] == 32u) {
                is_u32_type[w[1]] = 1u;
            } else if (op == kOpConstant && wc == 4 && w[1] < bound && w[2] < bound &&
                       is_u32_type[w[1]]) {
                const_u32_val[w[2]] = w[3];
            } else if (op == kOpVariable && wc >= 4 && w[2] < bound &&
                       w[3] == kStorageClassPushConstant) {
                push_data_id = w[2];
            }
        } else if ((op == kOpAccessChain || op == kOpInBoundsAccessChain) && wc >= 5 &&
                   w[3] == push_data_id) {
            const u32 member_id = w[4];
            const u32 member_idx = (member_id < bound) ? const_u32_val[member_id] : 0xFFFFFFFFu;
            // Reject non-standard permutations that access `xoffset..yscale` (`clip_disable` /
            // `emulate_depth_negative_one_to_one`) or `ud_regs0..3`.
            if (member_idx < 8u || member_idx == 0xFFFFFFFFu) {
                return -1;
            }
        }
        pos += wc;
    }
    const bool has_buf_off = (buf_off_mask != 0ull || buf_off_invalid);
    if ((has_buf_off && buf_off_invalid) || (!has_buf_off && ssbo_invalid)) {
        return -1;
    }
    const u64 active_mask = has_buf_off ? buf_off_mask : ssbo_mask;
    if (active_mask == 0ull || static_cast<size_t>(std::popcount(active_mask)) != expected_count) {
        return -1;
    }
    const u32 first = static_cast<u32>(std::countr_zero(active_mask));
    if (first + expected_count > 40u) {
        return -1;
    }
    const u64 expected_mask = ((1ull << expected_count) - 1ull) << first;
    if (active_mask != expected_mask) {
        return -1;
    }
    return static_cast<s32>(first);
}

bool SpecializeConstantId0(std::vector<u32>& spv, u32 value) {
    if (spv.size() < 5 || spv[0] != kSpirvMagic) {
        return false;
    }
    u32 spec_id = 0xFFFFFFFFu;
    for (size_t pos = 5; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0 || pos + wc > spv.size() || op == kOpFunction) {
            break;
        }
        if (op == kOpDecorate && wc == 4 && spv[pos + 2] == kDecoSpecId && spv[pos + 3] == 0u) {
            spec_id = spv[pos + 1];
            break;
        }
        pos += wc;
    }
    if (spec_id == 0xFFFFFFFFu) {
        return false;
    }

    std::vector<u32> patched;
    patched.reserve(spv.size());
    patched.insert(patched.end(), spv.begin(), spv.begin() + 5);

    bool in_func = false;
    bool specialized = false;
    for (size_t pos = 5; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0 || pos + wc > spv.size()) {
            return false;
        }
        if (op == kOpFunction) {
            in_func = true;
        }
        if (!in_func) {
            if (op == kOpDecorate && wc == 4 && spv[pos + 1] == spec_id &&
                spv[pos + 2] == kDecoSpecId) {
                pos += wc;
                continue;
            }
            if (op == kOpSpecConstant && wc == 4 && spv[pos + 2] == spec_id) {
                patched.push_back((4u << 16) | kOpConstant);
                patched.push_back(spv[pos + 1]);
                patched.push_back(spv[pos + 2]);
                patched.push_back(value);
                specialized = true;
                pos += wc;
                continue;
            }
        }
        patched.insert(patched.end(), spv.begin() + pos, spv.begin() + pos + wc);
        pos += wc;
    }
    if (!specialized) {
        return false;
    }
    spv = std::move(patched);
    return true;
}

bool IsPreTypeSectionOp(u32 op) noexcept {
    switch (op) {
    case kOpSourceExtension:
    case kOpSource:
    case kOpSourceContinued:
    case kOpName:
    case kOpMemberName:
    case kOpString:
    case kOpExtension:
    case kOpExtInstImport:
    case kOpMemoryModel:
    case kOpEntryPoint:
    case kOpExecutionMode:
    case kOpCapability:
    case kOpDecorate:
    case kOpMemberDecorate:
    case kOpDecorationGroup:
    case kOpGroupDecorate:
    case kOpGroupMemberDecorate:
    case kOpModuleProcessed:
    case kOpExecutionModeId:
    case kOpDecorateId:
    case kOpDecorateString:
    case kOpMemberDecorateString:
        return true;
    default:
        return false;
    }
}

// Injects the exact RG32UI object-motion epilogue (`EmitFragmentMotion` parity:
// Input Location 30/31 clip positions + Output Location 7 uvec2 {packHalf2x16(dx, dy),
// floatBitsToUint(valid ? gl_FragCoord.z : -1.0f)}) into a native GLSL fragment SPIR-V module
// so all G-Buffer & Foliage native shaders stay active when Character Motion Vectors are enabled.
bool InjectFragmentMotionRg32ui(std::vector<u32>& spv) {
    if (spv.size() < 5u || spv[0] != kSpirvMagic) {
        return false;
    }
    const u32 bound = spv[3];
    if (bound == 0u || bound > 2'000'000u) {
        return false;
    }

    // Pass 1: inspect existing types, GLSL.std.450 import, entry point, PushConstant block,
    // and FragCoord BuiltIn variable so we never emit duplicate scalar/vector types.
    u32 glsl_ext_id = 0u;
    u32 main_fn_id = 0u;
    u32 ty_bool = 0u;
    u32 ty_f32 = 0u;
    u32 ty_u32 = 0u;
    u32 ty_vec2 = 0u;
    u32 ty_vec4 = 0u;
    u32 ty_uvec2 = 0u;
    u32 ptr_in_vec4 = 0u;
    u32 ptr_out_uvec2 = 0u;
    u32 ptr_pc_f32 = 0u;
    u32 pc_var_id = 0u;
    u32 pc_struct_id = 0u;
    u32 var_fc_id = 0u;

    std::vector<u8> is_fragcoord_var(bound, 0u);
    std::vector<u32> ptr_sc(bound, 0xFFFFFFFFu);
    std::vector<u32> ptr_pointee(bound, 0u);
    std::unordered_map<u32, std::vector<u32>> struct_members;
    std::unordered_map<u64, u32> member_offsets;
    std::unordered_set<u32> ep_interface_ids;

    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size()) {
            return false;
        }
        const u32* w = &spv[pos];
        if (op == kOpFunction) {
            break;
        }
        switch (op) {
        case kOpExtInstImport:
            if (wc >= 3u) {
                const char* s = reinterpret_cast<const char*>(&w[2]);
                const size_t max_chars = (wc - 2u) * 4u;
                if (std::memchr(s, '\0', max_chars) != nullptr &&
                    std::strcmp(s, "GLSL.std.450") == 0) {
                    glsl_ext_id = w[1];
                }
            }
            break;
        case kOpEntryPoint:
            if (wc >= 4u && w[1] == kExecModelFragment && main_fn_id == 0u) {
                main_fn_id = w[2];
                u32 idx = 3u;
                while (idx < wc) {
                    const u32 word = w[idx++];
                    if ((word & 0xFFu) == 0u || ((word >> 8) & 0xFFu) == 0u ||
                        ((word >> 16) & 0xFFu) == 0u || ((word >> 24) & 0xFFu) == 0u) {
                        break;
                    }
                }
                while (idx < wc) {
                    ep_interface_ids.insert(w[idx++]);
                }
            }
            break;
        case kOpDecorate:
            if (wc == 4u && w[1] < bound && w[2] == kDecoBuiltIn && w[3] == kBuiltInFragCoord) {
                is_fragcoord_var[w[1]] = 1u;
            }
            break;
        case kOpMemberDecorate:
            if (wc == 5u && w[3] == kDecoOffset) {
                member_offsets[(static_cast<u64>(w[1]) << 32) | w[2]] = w[4];
            }
            break;
        case kOpTypeBool:
            if (wc == 2u && ty_bool == 0u) {
                ty_bool = w[1];
            }
            break;
        case kOpTypeFloat:
            if (wc == 3u && w[2] == 32u && ty_f32 == 0u) {
                ty_f32 = w[1];
            }
            break;
        case kOpTypeInt:
            if (wc == 4u && w[2] == 32u && w[3] == 0u && ty_u32 == 0u) {
                ty_u32 = w[1];
            }
            break;
        case kOpTypeVector:
            if (wc == 4u) {
                if (w[2] == ty_f32 && w[3] == 2u && ty_vec2 == 0u) {
                    ty_vec2 = w[1];
                } else if (w[2] == ty_f32 && w[3] == 4u && ty_vec4 == 0u) {
                    ty_vec4 = w[1];
                } else if (w[2] == ty_u32 && w[3] == 2u && ty_uvec2 == 0u) {
                    ty_uvec2 = w[1];
                }
            }
            break;
        case kOpTypeStruct:
            if (wc >= 2u) {
                struct_members[w[1]].assign(w + 2, w + wc);
            }
            break;
        case kOpTypePointer:
            if (wc == 4u && w[1] < bound) {
                ptr_sc[w[1]] = w[2];
                ptr_pointee[w[1]] = w[3];
                if (w[2] == kStorageClassInput && ty_vec4 != 0u && w[3] == ty_vec4 &&
                    ptr_in_vec4 == 0u) {
                    ptr_in_vec4 = w[1];
                } else if (w[2] == kStorageClassOutput && ty_uvec2 != 0u && w[3] == ty_uvec2 &&
                           ptr_out_uvec2 == 0u) {
                    ptr_out_uvec2 = w[1];
                } else if (w[2] == kStorageClassPushConstant && ty_f32 != 0u && w[3] == ty_f32 &&
                           ptr_pc_f32 == 0u) {
                    ptr_pc_f32 = w[1];
                }
            }
            break;
        case kOpVariable:
            if (wc >= 4u && w[1] < bound && w[2] < bound) {
                if (w[3] == kStorageClassPushConstant && pc_var_id == 0u) {
                    pc_var_id = w[2];
                    pc_struct_id = ptr_pointee[w[1]];
                } else if (w[3] == kStorageClassInput && is_fragcoord_var[w[2]] &&
                           ptr_pointee[w[1]] == ty_vec4 && var_fc_id == 0u) {
                    var_fc_id = w[2];
                }
            }
            break;
        default:
            break;
        }
        pos += wc;
    }

    // Verify we found main() and the standard PushData block with float xscale@8, yscale@12.
    if (main_fn_id == 0u || pc_var_id == 0u || ty_f32 == 0u) {
        return false;
    }
    const auto st_it = struct_members.find(pc_struct_id);
    if (st_it == struct_members.end() || st_it->second.size() < 4u ||
        st_it->second[2] != ty_f32 || st_it->second[3] != ty_f32) {
        return false;
    }
    const auto off2_it = member_offsets.find((static_cast<u64>(pc_struct_id) << 32) | 2u);
    const auto off3_it = member_offsets.find((static_cast<u64>(pc_struct_id) << 32) | 3u);
    if (off2_it == member_offsets.end() || off2_it->second != 8u ||
        off3_it == member_offsets.end() || off3_it->second != 12u) {
        return false;
    }

    // Allocate new SSA IDs for any missing declarations and our new motion variables.
    u32 next_id = bound;
    const auto alloc_id = [&next_id]() noexcept -> u32 { return next_id++; };

    const bool emit_glsl_ext = (glsl_ext_id == 0u);
    if (emit_glsl_ext) {
        glsl_ext_id = alloc_id();
    }
    const bool emit_ty_bool = (ty_bool == 0u);
    if (emit_ty_bool) {
        ty_bool = alloc_id();
    }
    const bool emit_ty_u32 = (ty_u32 == 0u);
    if (emit_ty_u32) {
        ty_u32 = alloc_id();
    }
    const bool emit_ty_vec2 = (ty_vec2 == 0u);
    if (emit_ty_vec2) {
        ty_vec2 = alloc_id();
    }
    const bool emit_ty_vec4 = (ty_vec4 == 0u);
    if (emit_ty_vec4) {
        ty_vec4 = alloc_id();
    }
    const bool emit_ty_uvec2 = (ty_uvec2 == 0u);
    if (emit_ty_uvec2) {
        ty_uvec2 = alloc_id();
    }
    const bool emit_ptr_in_vec4 = (ptr_in_vec4 == 0u);
    if (emit_ptr_in_vec4) {
        ptr_in_vec4 = alloc_id();
    }
    const bool emit_ptr_out_uvec2 = (ptr_out_uvec2 == 0u);
    if (emit_ptr_out_uvec2) {
        ptr_out_uvec2 = alloc_id();
    }
    const bool emit_ptr_pc_f32 = (ptr_pc_f32 == 0u);
    if (emit_ptr_pc_f32) {
        ptr_pc_f32 = alloc_id();
    }

    const u32 c_u32_2 = alloc_id();
    const u32 c_u32_3 = alloc_id();
    const u32 c_f32_0 = alloc_id();
    const u32 c_f32_eps = alloc_id();
    const u32 c_f32_half = alloc_id();
    const u32 c_f32_neg1 = alloc_id();

    const u32 var_cur_id = alloc_id();
    const u32 var_prev_id = alloc_id();
    const u32 var_out_id = alloc_id();
    const bool emit_var_fc = (var_fc_id == 0u);
    if (emit_var_fc) {
        var_fc_id = alloc_id();
    }
    const bool append_fc_to_ep = emit_var_fc || !ep_interface_ids.contains(var_fc_id);

    // Pass 2: rebuild the SPIR-V module with injected imports, EntryPoint interfaces,
    // decorations, types/constants/globals, and motion calculation before every main() OpReturn.
    std::vector<u32> out;
    out.reserve(spv.size() + 256u);
    out.insert(out.end(), spv.begin(), spv.begin() + 5);

    auto emit = [&out](u32 op, std::initializer_list<u32> ops) {
        out.push_back((static_cast<u32>(ops.size() + 1u) << 16) | op);
        for (u32 v : ops) {
            out.push_back(v);
        }
    };

    bool inserted_glsl_ext = !emit_glsl_ext;
    bool inserted_decorations = false;
    bool inserted_types_and_vars = false;
    bool patched_entry_point = false;
    bool in_main = false;
    u32 injected_returns = 0u;

    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size()) {
            return false;
        }
        const u32* w = &spv[pos];

        if (!inserted_glsl_ext && op == kOpMemoryModel) {
            emit(kOpExtInstImport,
                 {glsl_ext_id, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u});
            inserted_glsl_ext = true;
        }

        if (!inserted_decorations && !IsPreTypeSectionOp(op)) {
            emit(kOpDecorate, {var_cur_id, kDecoLocation, 30u});
            emit(kOpDecorate, {var_prev_id, kDecoLocation, 31u});
            emit(kOpDecorate, {var_out_id, kDecoLocation, 7u});
            if (emit_var_fc) {
                emit(kOpDecorate, {var_fc_id, kDecoBuiltIn, kBuiltInFragCoord});
            }
            inserted_decorations = true;
        }

        if (!inserted_types_and_vars && op == kOpFunction) {
            if (emit_ty_bool) {
                emit(kOpTypeBool, {ty_bool});
            }
            if (emit_ty_u32) {
                emit(kOpTypeInt, {ty_u32, 32u, 0u});
            }
            if (emit_ty_vec2) {
                emit(kOpTypeVector, {ty_vec2, ty_f32, 2u});
            }
            if (emit_ty_vec4) {
                emit(kOpTypeVector, {ty_vec4, ty_f32, 4u});
            }
            if (emit_ty_uvec2) {
                emit(kOpTypeVector, {ty_uvec2, ty_u32, 2u});
            }
            if (emit_ptr_in_vec4) {
                emit(kOpTypePointer, {ptr_in_vec4, kStorageClassInput, ty_vec4});
            }
            if (emit_ptr_out_uvec2) {
                emit(kOpTypePointer, {ptr_out_uvec2, kStorageClassOutput, ty_uvec2});
            }
            if (emit_ptr_pc_f32) {
                emit(kOpTypePointer, {ptr_pc_f32, kStorageClassPushConstant, ty_f32});
            }
            emit(kOpConstant, {ty_u32, c_u32_2, 2u});
            emit(kOpConstant, {ty_u32, c_u32_3, 3u});
            emit(kOpConstant, {ty_f32, c_f32_0, 0x00000000u});    // 0.0f
            emit(kOpConstant, {ty_f32, c_f32_eps, 0x3727C5ACu});  // 1e-5f
            emit(kOpConstant, {ty_f32, c_f32_half, 0x3F000000u}); // 0.5f
            emit(kOpConstant, {ty_f32, c_f32_neg1, 0xBF800000u}); // -1.0f

            emit(kOpVariable, {ptr_in_vec4, var_cur_id, kStorageClassInput});
            emit(kOpVariable, {ptr_in_vec4, var_prev_id, kStorageClassInput});
            emit(kOpVariable, {ptr_out_uvec2, var_out_id, kStorageClassOutput});
            if (emit_var_fc) {
                emit(kOpVariable, {ptr_in_vec4, var_fc_id, kStorageClassInput});
            }
            inserted_types_and_vars = true;
        }

        if (op == kOpEntryPoint && !patched_entry_point && wc >= 4u &&
            w[1] == kExecModelFragment && w[2] == main_fn_id) {
            const u32 extra = append_fc_to_ep ? 4u : 3u;
            out.push_back(((wc + extra) << 16) | kOpEntryPoint);
            out.insert(out.end(), w + 1, w + wc);
            out.push_back(var_cur_id);
            out.push_back(var_prev_id);
            out.push_back(var_out_id);
            if (append_fc_to_ep) {
                out.push_back(var_fc_id);
            }
            patched_entry_point = true;
            pos += wc;
            continue;
        }

        if (op == kOpFunction && wc >= 5u && w[2] == main_fn_id) {
            in_main = true;
        } else if (op == kOpFunctionEnd) {
            in_main = false;
        } else if (in_main && op == kOpReturn && wc == 1u) {
            const u32 cur = alloc_id();
            const u32 prev = alloc_id();
            const u32 p_xs = alloc_id();
            const u32 xs = alloc_id();
            const u32 p_ys = alloc_id();
            const u32 ys = alloc_id();
            const u32 cur_x = alloc_id();
            const u32 cur_y = alloc_id();
            const u32 cur_w = alloc_id();
            const u32 prev_x = alloc_id();
            const u32 prev_y = alloc_id();
            const u32 prev_z = alloc_id();
            const u32 prev_w = alloc_id();
            const u32 ndc_px = alloc_id();
            const u32 ndc_cx = alloc_id();
            const u32 sub_x = alloc_id();
            const u32 dx = alloc_id();
            const u32 ndc_py = alloc_id();
            const u32 ndc_cy = alloc_id();
            const u32 sub_y = alloc_id();
            const u32 dy = alloc_id();
            const u32 prev_front = alloc_id();
            const u32 cur_front = alloc_id();
            const u32 front = alloc_id();
            const u32 valid_f = alloc_id();
            const u32 out_dx = alloc_id();
            const u32 out_dy = alloc_id();
            const u32 mv_vec2 = alloc_id();
            const u32 packed_xy = alloc_id();
            const u32 fc = alloc_id();
            const u32 depth = alloc_id();
            const u32 has_valid = alloc_id();
            const u32 depth_or_inv = alloc_id();
            const u32 depth_bits = alloc_id();
            const u32 out_uvec2 = alloc_id();

            emit(kOpLoad, {ty_vec4, cur, var_cur_id});
            emit(kOpLoad, {ty_vec4, prev, var_prev_id});
            emit(kOpAccessChain, {ptr_pc_f32, p_xs, pc_var_id, c_u32_2});
            emit(kOpLoad, {ty_f32, xs, p_xs});
            emit(kOpAccessChain, {ptr_pc_f32, p_ys, pc_var_id, c_u32_3});
            emit(kOpLoad, {ty_f32, ys, p_ys});

            emit(kOpCompositeExtract, {ty_f32, cur_x, cur, 0u});
            emit(kOpCompositeExtract, {ty_f32, cur_y, cur, 1u});
            emit(kOpCompositeExtract, {ty_f32, cur_w, cur, 3u});
            emit(kOpCompositeExtract, {ty_f32, prev_x, prev, 0u});
            emit(kOpCompositeExtract, {ty_f32, prev_y, prev, 1u});
            emit(kOpCompositeExtract, {ty_f32, prev_z, prev, 2u});
            emit(kOpCompositeExtract, {ty_f32, prev_w, prev, 3u});

            emit(kOpFDiv, {ty_f32, ndc_px, prev_x, prev_w});
            emit(kOpFDiv, {ty_f32, ndc_cx, cur_x, cur_w});
            emit(kOpFSub, {ty_f32, sub_x, ndc_px, ndc_cx});
            emit(kOpFMul, {ty_f32, dx, sub_x, xs});

            emit(kOpFDiv, {ty_f32, ndc_py, prev_y, prev_w});
            emit(kOpFDiv, {ty_f32, ndc_cy, cur_y, cur_w});
            emit(kOpFSub, {ty_f32, sub_y, ndc_py, ndc_cy});
            emit(kOpFMul, {ty_f32, dy, sub_y, ys});

            emit(kOpFOrdGreaterThan, {ty_bool, prev_front, prev_w, c_f32_eps});
            emit(kOpFOrdGreaterThan, {ty_bool, cur_front, cur_w, c_f32_eps});
            emit(kOpLogicalAnd, {ty_bool, front, prev_front, cur_front});

            emit(kOpSelect, {ty_f32, valid_f, front, prev_z, c_f32_0});
            emit(kOpSelect, {ty_f32, out_dx, front, dx, c_f32_0});
            emit(kOpSelect, {ty_f32, out_dy, front, dy, c_f32_0});
            emit(kOpCompositeConstruct, {ty_vec2, mv_vec2, out_dx, out_dy});
            emit(kOpExtInst, {ty_u32, packed_xy, glsl_ext_id, kGlslStd450PackHalf2x16, mv_vec2});

            emit(kOpLoad, {ty_vec4, fc, var_fc_id});
            emit(kOpCompositeExtract, {ty_f32, depth, fc, 2u});
            emit(kOpFOrdGreaterThan, {ty_bool, has_valid, valid_f, c_f32_half});
            emit(kOpSelect, {ty_f32, depth_or_inv, has_valid, depth, c_f32_neg1});
            emit(kOpBitcast, {ty_u32, depth_bits, depth_or_inv});
            emit(kOpCompositeConstruct, {ty_uvec2, out_uvec2, packed_xy, depth_bits});
            emit(kOpStore, {var_out_id, out_uvec2});
            ++injected_returns;
        }

        out.insert(out.end(), w, w + wc);
        pos += wc;
    }

    if (!inserted_glsl_ext || !inserted_decorations || !inserted_types_and_vars ||
        !patched_entry_point || injected_returns == 0u) {
        return false;
    }
    out[3] = next_id;
    spv = std::move(out);
    return true;
}

} // namespace

u32 NativeShadersSkipMinIdx() noexcept {
    EnsureLiveNativeShaderEnvInit();
    return g_live_skip_min.load(std::memory_order_relaxed);
}

u32 NativeShadersSkipMaxIdx() noexcept {
    EnsureLiveNativeShaderEnvInit();
    return g_live_skip_max.load(std::memory_order_relaxed);
}

u32 NativeShaderRegistryCount() noexcept {
    return static_cast<u32>(kNativeRegistry.size());
}

bool GetNativeShaderEntryInfo(u32 idx_0based, u64& out_hash, const char*& out_label) noexcept {
    if (idx_0based >= kNativeRegistry.size()) {
        out_hash = 0u;
        out_label = "";
        return false;
    }
    out_hash = kNativeRegistry[idx_0based].pgm_hash;
    out_label = kNativeRegistry[idx_0based].label;
    return true;
}

void SetLiveNativeShaderBisect(bool enabled, u32 skip_min_0based, u32 skip_max_0based) noexcept {
    EnsureLiveNativeShaderEnvInit();
    const u32 n = static_cast<u32>(kNativeRegistry.size());
    u32 lo = skip_min_0based;
    u32 hi = skip_max_0based;
    if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu || n == 0u) {
        lo = 0xFFFFFFFFu;
        hi = 0xFFFFFFFFu;
    } else {
        if (lo >= n) lo = n - 1u;
        if (hi >= n) hi = n - 1u;
        if (hi < lo) hi = lo;
    }
    const bool prev_en = g_live_native_enabled.exchange(enabled, std::memory_order_relaxed);
    const u32 prev_lo = g_live_skip_min.exchange(lo, std::memory_order_relaxed);
    const u32 prev_hi = g_live_skip_max.exchange(hi, std::memory_order_relaxed);
    if (prev_en != enabled || prev_lo != lo || prev_hi != hi) {
        g_live_bisect_epoch.fetch_add(1u, std::memory_order_release);
    }
}

void GetLiveNativeShaderBisect(bool& out_enabled, u32& out_skip_min_0based,
                               u32& out_skip_max_0based) noexcept {
    EnsureLiveNativeShaderEnvInit();
    out_enabled = g_live_native_enabled.load(std::memory_order_relaxed);
    out_skip_min_0based = g_live_skip_min.load(std::memory_order_relaxed);
    out_skip_max_0based = g_live_skip_max.load(std::memory_order_relaxed);
}

void TogglePinnedSkip(u32 idx_0based) noexcept {
    EnsureLiveNativeShaderEnvInit();
    const u32 n = static_cast<u32>(kNativeRegistry.size());
    if (idx_0based >= n || idx_0based >= kMaxNativePinBits) {
        return;
    }
    const u64 bit = 1ULL << (idx_0based & 63u);
    std::scoped_lock lk{g_live_pin_mutex};
    const u64 cur = g_live_pinned_skips[idx_0based >> 6u].load(std::memory_order_relaxed);
    g_live_pinned_skips[idx_0based >> 6u].store(cur ^ bit, std::memory_order_release);
    g_live_bisect_epoch.fetch_add(1u, std::memory_order_release);
}

void SetPinnedSkip(u32 idx_0based, bool pinned) noexcept {
    EnsureLiveNativeShaderEnvInit();
    const u32 n = static_cast<u32>(kNativeRegistry.size());
    if (idx_0based >= n || idx_0based >= kMaxNativePinBits) {
        return;
    }
    const u64 bit = 1ULL << (idx_0based & 63u);
    std::scoped_lock lk{g_live_pin_mutex};
    const u64 cur = g_live_pinned_skips[idx_0based >> 6u].load(std::memory_order_relaxed);
    const u64 next = pinned ? (cur | bit) : (cur & ~bit);
    if (next != cur) {
        g_live_pinned_skips[idx_0based >> 6u].store(next, std::memory_order_release);
        g_live_bisect_epoch.fetch_add(1u, std::memory_order_release);
    }
}

void PinSkipRange(u32 lo_0based, u32 hi_0based) noexcept {
    EnsureLiveNativeShaderEnvInit();
    const u32 n = std::min<u32>(static_cast<u32>(kNativeRegistry.size()), kMaxNativePinBits);
    if (n == 0u || lo_0based > hi_0based || lo_0based >= n) {
        return;
    }
    const u32 hi = std::min<u32>(hi_0based, n - 1u);
    std::scoped_lock lk{g_live_pin_mutex};
    bool changed = false;
    for (u32 idx = lo_0based; idx <= hi; ++idx) {
        const u64 bit = 1ULL << (idx & 63u);
        const u64 cur = g_live_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
        const u64 next = cur | bit;
        if (next != cur) {
            g_live_pinned_skips[idx >> 6u].store(next, std::memory_order_release);
            changed = true;
        }
    }
    if (changed) {
        g_live_bisect_epoch.fetch_add(1u, std::memory_order_release);
    }
}

void ClearPinnedSkips() noexcept {
    EnsureLiveNativeShaderEnvInit();
    std::scoped_lock lk{g_live_pin_mutex};
    bool changed = false;
    for (auto& w : g_live_pinned_skips) {
        if (w.exchange(0ULL, std::memory_order_release) != 0ULL) {
            changed = true;
        }
    }
    if (changed) {
        g_live_bisect_epoch.fetch_add(1u, std::memory_order_release);
    }
}

bool IsPinnedSkip(u32 idx_0based) noexcept {
    if (idx_0based >= static_cast<u32>(kNativeRegistry.size())) {
        return false;
    }
    return IsNativePinBitSet(idx_0based);
}

u32 GetPinnedSkipCount() noexcept {
    u32 total = 0u;
    for (const auto& w : g_live_pinned_skips) {
        total += static_cast<u32>(std::popcount(w.load(std::memory_order_relaxed)));
    }
    return total;
}

u64 NativeShaderBisectEpoch() noexcept {
    return g_live_bisect_epoch.load(std::memory_order_acquire);
}

bool NativeShadersCustomRange() noexcept {
    return NativeShadersMinIdx() != 0u ||
           static_cast<size_t>(NativeShadersMaxIdx()) + 1u < kNativeRegistry.size() ||
           NativeShadersSkipMinIdx() != 0xFFFFFFFFu ||
           NativeShadersSkipMaxIdx() != 0xFFFFFFFFu ||
           GetPinnedSkipCount() != 0u;
}

bool HasNativeShader(u64 pgm_hash) noexcept {
    return NativeShaderName(pgm_hash) != nullptr;
}

bool IsNativeProxySafeShader(u64 pgm_hash) noexcept {
    if (!NativeShadersEnabled() || NativeShadersCustomRange()) {
        return false;
    }
    // `ps_38d65b32` (gamma LUT1D display pass) uses integer `texelFetch(fs_img0, coord, 0)` on
    // the post-upscale output image; every other native GLSL shader samples scene targets strictly
    // via normalized UVs (`texture`/`textureLod`) or dynamic `textureSize`.
    if (pgm_hash == 0x0000000038d65b32ULL) {
        return false;
    }
    return HasNativeShader(pgm_hash);
}

const char* NativeShaderName(u64 pgm_hash) noexcept {
    static const std::unordered_map<u64, const char*> names = [] {
        std::unordered_map<u64, const char*> m;
        m.reserve(kNativeRegistry.size() * 2u);
        for (const auto& entry : kNativeRegistry) {
            m.emplace(entry.pgm_hash, entry.label);
        }
        return m;
    }();
    const auto it = names.find(pgm_hash);
    return it != names.end() ? it->second : nullptr;
}

bool TryReplaceWithNativeShader(u64 pgm_hash, const std::vector<u32>& ref_spv,
                                std::vector<u32>& out_spv) {
    if (!NativeShadersEnabled()) {
        return false;
    }

    const size_t min_i = std::min<size_t>(NativeShadersMinIdx(), kNativeRegistry.size());
    const size_t max_i =
        std::min<size_t>(static_cast<size_t>(NativeShadersMaxIdx()) + 1u, kNativeRegistry.size());
    if (min_i >= max_i) {
        return false;
    }
    const u32 skip_min = NativeShadersSkipMinIdx();
    const u32 skip_max = NativeShadersSkipMaxIdx();
    const auto is_skipped = [skip_min, skip_max](size_t idx) noexcept -> bool {
        if (IsNativePinBitSet(static_cast<u32>(idx))) {
            return true;
        }
        if (skip_min == 0xFFFFFFFFu && skip_max == 0xFFFFFFFFu) {
            return false;
        }
        const u32 lo = (skip_min == 0xFFFFFFFFu) ? 0u : skip_min;
        const u32 hi = (skip_max == 0xFFFFFFFFu) ? lo : skip_max;
        return static_cast<u32>(idx) >= lo && static_cast<u32>(idx) <= hi;
    };

    bool any_hash_match = false;
    for (size_t idx = min_i; idx < max_i; ++idx) {
        if (!is_skipped(idx) && kNativeRegistry[idx].pgm_hash == pgm_hash) {
            any_hash_match = true;
            break;
        }
    }
    if (!any_hash_match) {
        return false;
    }

    SpvInterfaceSig ref_sig{};
    if (!ExtractInterfaceSig(ref_spv, ref_sig) || ref_sig.has_per_vertex_input) {
        return false;
    }
    constexpr u64 kMotionInMask = (1ull << 30u) | (1ull << 31u);
    constexpr u64 kMotionOutMask = (1ull << 7u);
    const bool ref_has_fs_motion =
        ref_sig.exec_model == kExecModelFragment &&
        (ref_sig.in_loc_mask & kMotionInMask) == kMotionInMask &&
        (ref_sig.out_loc_mask & kMotionOutMask) == kMotionOutMask &&
        ref_sig.in_interp[30] == 0u && ref_sig.in_interp[31] == 0u &&
        ref_sig.in_comps[30] == 4u && ref_sig.in_comps[31] == 4u &&
        ref_sig.out_comps[7] == 2u;
    const u64 ref_base_in_mask =
        ref_has_fs_motion ? (ref_sig.in_loc_mask & ~kMotionInMask) : ref_sig.in_loc_mask;
    const u64 ref_base_out_mask =
        ref_has_fs_motion ? (ref_sig.out_loc_mask & ~kMotionOutMask) : ref_sig.out_loc_mask;

    const BgraMode bgra_mode = ExpectedBgraMode(pgm_hash);
    if (ref_sig.exec_model == kExecModelFragment && ref_base_out_mask == 1ull &&
        ref_sig.has_frag0_swizzle) {
        if (bgra_mode == BgraMode::RgbaOnly && ref_sig.bgra_export) {
            return false;
        }
        if (bgra_mode == BgraMode::BgraOnly && !ref_sig.bgra_export) {
            return false;
        }
    }
    s32 vs_first_buf_slot = -1;
    const size_t expected_vs_bufs = ExpectedVsConsecutiveBufs(pgm_hash);
    if (expected_vs_bufs != 0u) {
        vs_first_buf_slot = ExtractFirstConsecutiveBufSlot(ref_spv, expected_vs_bufs);
        if (vs_first_buf_slot < 0) {
            return false;
        }
    }
    s32 cs_9a9_swz_mode = -1;
    if (pgm_hash == 0x000000009a9cf8a9ull) {
        const u32 bound = (ref_spv.size() >= 5 && ref_spv[0] == kSpirvMagic) ? ref_spv[3] : 0u;
        if (bound == 0u || bound > 2'000'000u) {
            return false;
        }
        struct Shuffle4 {
            u8 valid = 0u;
            u32 c0 = 0u, c1 = 0u, c2 = 0u, c3 = 0u;
        };
        std::vector<Shuffle4> shuffles(bound);
        bool in_fn = false;
        for (size_t pos = 5; pos < ref_spv.size();) {
            const u32 wc = ref_spv[pos] >> 16;
            const u32 op = ref_spv[pos] & 0xFFFFu;
            if (wc == 0u || pos + wc > ref_spv.size()) {
                return false;
            }
            const u32* w = &ref_spv[pos];
            if (op == kOpFunction) {
                in_fn = true;
            } else if (in_fn) {
                if (op == kOpVectorShuffle && wc == 9u && w[2] < bound) {
                    shuffles[w[2]] = {1u, w[5], w[6], w[7], w[8]};
                } else if (op == kOpImageWrite && wc >= 4u && w[3] < bound) {
                    const auto& sh = shuffles[w[3]];
                    if (!sh.valid) {
                        return false;
                    }
                    s32 cur = -1;
                    if (sh.c0 == 4u && sh.c1 == 5u && sh.c2 == 6u && sh.c3 == 7u) {
                        cur = 0; // RGBA
                    } else if (sh.c0 == 6u && sh.c1 == 5u && sh.c2 == 4u && sh.c3 == 7u) {
                        cur = 1; // BGRA
                    } else if (sh.c0 == 4u && sh.c1 == 5u && sh.c2 == 6u && sh.c3 == 0u) {
                        cur = 2; // RGB0 (B10G11R11)
                    } else {
                        return false;
                    }
                    if (cs_9a9_swz_mode >= 0 && cs_9a9_swz_mode != cur) {
                        return false;
                    }
                    cs_9a9_swz_mode = cur;
                }
            }
            pos += wc;
        }
        if (cs_9a9_swz_mode < 0) {
            return false;
        }
    }

    for (size_t idx = min_i; idx < max_i; ++idx) {
        if (is_skipped(idx)) {
            continue;
        }
        const auto& entry = kNativeRegistry[idx];
        if (entry.pgm_hash != pgm_hash || entry.is_cldist != ref_sig.has_cldist) {
            continue;
        }
        SpvInterfaceSig cand_sig{};
        if (!ExtractInterfaceSig(entry.words, cand_sig) || cand_sig.has_per_vertex_input) {
            continue;
        }
        // Reject unnormalized-UV (OpImageQuerySize*) and sRGB force-degamma (GLSL.std.450 Pow)
        // fallback permutations unless the native candidate explicitly supports them.
        if ((ref_sig.has_image_query_size && !cand_sig.has_image_query_size) ||
            (ref_sig.has_pow && !cand_sig.has_pow)) {
            continue;
        }
        if (cand_sig.exec_model != ref_sig.exec_model ||
            cand_sig.in_loc_mask != ref_base_in_mask ||
            cand_sig.out_loc_mask != ref_base_out_mask ||
            cand_sig.descs.size() != ref_sig.descs.size()) {
            continue;
        }

        bool locs_ok = true;
        for (u32 loc = 0; loc < 64u; ++loc) {
            if (cand_sig.in_loc_mask & (1ull << loc)) {
                if (cand_sig.in_interp[loc] != ref_sig.in_interp[loc] ||
                    cand_sig.in_comps[loc] == 0 ||
                    cand_sig.in_comps[loc] > ref_sig.in_comps[loc]) {
                    locs_ok = false;
                    break;
                }
            }
            if (cand_sig.out_loc_mask & (1ull << loc)) {
                if (cand_sig.out_comps[loc] == 0 ||
                    cand_sig.out_comps[loc] != ref_sig.out_comps[loc]) {
                    locs_ok = false;
                    break;
                }
            }
        }
        if (!locs_ok) {
            continue;
        }

        u32 base_binding = 0;
        if (!cand_sig.descs.empty()) {
            if (cand_sig.descs[0].binding == ref_sig.descs[0].binding) {
                base_binding = 0;
            } else if (cand_sig.descs[0].binding == 0 && ref_sig.descs[0].binding > 0) {
                base_binding = ref_sig.descs[0].binding;
            } else {
                continue;
            }
        }
        bool descs_ok = true;
        for (size_t i = 0; i < cand_sig.descs.size(); ++i) {
            if (cand_sig.descs[i].set != ref_sig.descs[i].set ||
                cand_sig.descs[i].binding + base_binding != ref_sig.descs[i].binding ||
                cand_sig.descs[i].kind_tag != ref_sig.descs[i].kind_tag) {
                descs_ok = false;
                break;
            }
        }
        if (!descs_ok) {
            continue;
        }

        // Exact interface match! Copy candidate SPIR-V and rebase Binding decorations if needed.
        out_spv.assign(entry.words.begin(), entry.words.end());
        if (base_binding != 0) {
            for (size_t pos = 5; pos < out_spv.size();) {
                const u32 wc = out_spv[pos] >> 16;
                const u32 op = out_spv[pos] & 0xFFFFu;
                if (wc == 0 || pos + wc > out_spv.size() || op == kOpFunction) {
                    break;
                }
                if (op == kOpDecorate && wc == 4 && out_spv[pos + 2] == kDecoBinding) {
                    out_spv[pos + 3] += base_binding;
                }
                pos += wc;
            }
        }
        if (expected_vs_bufs != 0u &&
            !SpecializeConstantId0(out_spv, static_cast<u32>(vs_first_buf_slot))) {
            return false;
        }
        if (bgra_mode == BgraMode::SpecConstBgra &&
            !SpecializeConstantId0(out_spv, ref_sig.bgra_export ? 1u : 0u)) {
            return false;
        }
        if (pgm_hash == 0x000000009a9cf8a9ull &&
            !SpecializeConstantId0(out_spv, static_cast<u32>(cs_9a9_swz_mode))) {
            return false;
        }
        if ((pgm_hash == 0x000000002eacb983ull || pgm_hash == 0x000000008c13b984ull ||
             pgm_hash == 0x00000000d3c8bb21ull || pgm_hash == 0x00000000c45c51cbull) &&
            !SpecializeConstantId0(out_spv, ref_sig.has_image_query_size ? 1u : 0u)) {
            return false;
        }
        if (ref_has_fs_motion && !InjectFragmentMotionRg32ui(out_spv)) {
            return false;
        }
        return true;
    }

    return false;
}

bool IsNativeShaderSpirv(std::span<const u32> spv) noexcept {
    constexpr u32 kKhronosGlslangGeneratorId = 8u;
    return spv.size() >= 5u && spv[0] == kSpirvMagic &&
           (spv[2] >> 16) == kKhronosGlslangGeneratorId;
}

namespace {

std::mutex g_native_module_mutex;
std::unordered_set<u64> g_native_shader_modules;

} // namespace

void NoteNativeShaderModule(u64 vk_module_handle, bool is_native) noexcept {
    if (vk_module_handle == 0ull) {
        return;
    }
    std::scoped_lock lk{g_native_module_mutex};
    if (is_native) {
        g_native_shader_modules.insert(vk_module_handle);
    } else {
        g_native_shader_modules.erase(vk_module_handle);
    }
}

bool IsNativeShaderModule(u64 vk_module_handle) noexcept {
    if (vk_module_handle == 0ull) {
        return false;
    }
    std::scoped_lock lk{g_native_module_mutex};
    return g_native_shader_modules.contains(vk_module_handle);
}

bool IsSpvPatchedLightAccPsHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case 0x0000000002aee188ULL: // Filter\GXLightAcc_DLineLight1.ppo
    case 0x0000000007aa7c3eULL: // Filter\GXLightAcc_PointLightShadowed2.ppo
    case 0x00000000093a99d8ULL: // Filter\GXLightAcc_PointLight11.ppo
    case 0x000000000a8a518bULL: // Filter\GXLightAcc_LegacyPointLightShadowed2.ppo
    case 0x000000001ac8be70ULL: // Filter\GXLightAcc_SpotLight4.ppo
    case 0x00000000205c82b3ULL: // Filter\GXLightAcc_DPointLightShadowed4.ppo
    case 0x00000000294503baULL: // Filter\GXLightAcc_DSpotLightShadowed2.ppo
    case 0x000000002994a496ULL: // Filter\GXLightAcc_LegacyPointLightShadowed4.ppo
    case 0x000000002aaa5cb1ULL: // Filter\GXLightAcc_PointLight7.ppo
    case 0x00000000376e0a37ULL: // Filter\GXLightAcc_DSpotLightShadowed4.ppo
    case 0x000000003aafbe57ULL: // Filter\GXLightAcc_PointLight9.ppo
    case 0x000000003b397883ULL: // Filter\GXLightAcc_DLineLight3.ppo
    case 0x000000003cd2ac34ULL: // Filter\GXLightAcc_PointLight6.ppo
    case 0x0000000040727870ULL: // Filter\GXLightAcc_PointLightShadowed4.ppo
    case 0x00000000428a80bfULL: // Filter\GXLightAcc_LegacyPointLight10.ppo
    case 0x0000000042bd4804ULL: // Filter\GXLightAcc_PointLight4.ppo
    case 0x0000000043d26ee3ULL: // Filter\GXLightAcc_LegacyPointLight7.ppo
    case 0x0000000046323550ULL: // Filter\GXLightAcc_SpotLight3.ppo
    case 0x0000000057a66dedULL: // Filter\GXLightAcc_PointLight1.ppo
    case 0x000000005e210809ULL: // Filter\GXLightAcc_LegacyPointLightShadowed3.ppo
    case 0x0000000065ff4c81ULL: // Filter\GXLightAcc_PointLight12.ppo
    case 0x000000006ab6cecbULL: // Filter\GXLightAcc_LegacyPointLight1.ppo
    case 0x00000000761d2013ULL: // Filter\GXLightAcc_DSpotLightShadowed3.ppo
    case 0x000000007b33e949ULL: // Filter\GXLightAcc_SpotLightShadowed4.ppo
    case 0x0000000082951fa5ULL: // Filter\GXLightAcc_DSpotLightShadowed1.ppo
    case 0x000000008aa6908eULL: // Filter\GXLightAcc_LegacyPointLightShadowed1.ppo
    case 0x000000008e4d8f54ULL: // Filter\GXLightAcc_SpotLightShadowed1.ppo
    case 0x0000000098506debULL: // Filter\GXLightAcc_PointLightShadowed1.ppo
    case 0x00000000a422d554ULL: // Filter\GXLightAcc_LegacyPointLight9.ppo
    case 0x00000000b3c63c01ULL: // Filter\GXLightAcc_LegacyPointLight6.ppo
    case 0x00000000b464a1f2ULL: // Filter\GXLightAcc_LegacyPointLight8.ppo
    case 0x00000000b47e0972ULL: // Filter\GXLightAcc_LegacyPointLight5.ppo
    case 0x00000000ba81fc0aULL: // Filter\GXLightAcc_PointLight5.ppo
    case 0x00000000bb2ac1cbULL: // Filter\GXLightAcc_DPointLightShadowed3.ppo
    case 0x00000000bcf67c52ULL: // Filter\GXLightAcc_SpotLight1.ppo
    case 0x00000000c023d70fULL: // Filter\GXLightAcc_LegacyPointLight4.ppo
    case 0x00000000c12ac9e5ULL: // Filter\GXLightAcc_SpotLight2.ppo
    case 0x00000000c37e6323ULL: // Filter\GXLightAcc_DLineLight2.ppo
    case 0x00000000c3eb1d3aULL: // Filter\GXLightAcc_PointLight3.ppo
    case 0x00000000c44db5d0ULL: // Filter\GXLightAcc_SpotLightShadowed3.ppo
    case 0x00000000d3143e39ULL: // Filter\GXLightAcc_DLineLight4.ppo
    case 0x00000000d3a7b5a0ULL: // Filter\GXLightAcc_LegacyPointLight11.ppo
    case 0x00000000d776fb27ULL: // Filter\GXLightAcc_LegacyPointLight3.ppo
    case 0x00000000db92e75cULL: // Filter\GXLightAcc_PointLight10.ppo
    case 0x00000000dea6db05ULL: // Filter\GXLightAcc_PointLight2.ppo
    case 0x00000000e1610d5bULL: // Filter\GXLightAcc_PointLight8.ppo
    case 0x00000000e4daeaaeULL: // Filter\GXLightAcc_LegacyPointLight12.ppo
    case 0x00000000e72d12aeULL: // Filter\GXLightAcc_SpotLightShadowed2.ppo
    case 0x00000000ea36a1b0ULL: // Filter\GXLightAcc_PointLightShadowed3.ppo
    case 0x00000000ecda90f6ULL: // Filter\GXLightAcc_LegacyPointLight2.ppo
        return true;
    default:
        return false;
    }
}

} // namespace Shader::Backend::SPIRV
