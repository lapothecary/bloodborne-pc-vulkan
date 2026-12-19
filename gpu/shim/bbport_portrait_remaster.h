// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne (1.09) Portrait & Character Creation Remaster + FaceGen Synchronization Fix.
//
// Seals the exact reverse-engineered FromSoftware offscreen character renderer and FaceGen
// structures from PS4 eboot.bin (CUSA03173 1.09):
//   - CSEzOffscreenRend      (0x1da6f30 .. 0x1da9520)
//   - CSMenuModelRend        (0x1da9520 .. 0x1dafee0)
//   - CSMenuFaceModelRend    (0x1dafee0 .. 0x1db1190, .bss table 0x558b580)
//   - CSMenuAsmModelRend     (0x1db1190 .. 0x1db39d0, .bss table 0x558b700)
//   - CSMenuProfileModelRend (0x1db39d0 .. 0x1db4b00, .bss table 0x558ba20)
//   - FaceGenMeshJob         (0x1855ed0 .. 0x18575c0)
//   - FaceGenTexJob          (0x1857e50 .. 0x1859bc0)
//   - FaceGenMeshJob::Upload (0x1449190 -> 0x2165150 Lock -> 0x26d0d30 MapBuffer deferred DMA)
//   - LoadGameMenu scheduler (0x1b40567 .. 0x1b40619)
//
// Root causes of broken/missing/exploded Load Game portraits on high-FPS PC (up to 5,000+ FPS):
//   1. CSMenuModelRend::Step_InitPlay (0x1dac170) waits ONLY for FaceGenTexJob::ready (+0x91 != 0)
//      and omits FaceGenMeshJob::state (+0x54 == 4), while LoadGameMenu (0x1b405e7..0x1b405f5)
//      sets frame-counted wait_frames = i*2 and pre-arms close_flag = 1 (+0x661 = 1). At uncapped
//      menu frame rates (1,000-5,000 FPS, 0.1-0.8 ms/frame), frame-counted waits expire before
//      FaceGen morphs & uploads its deferred DMA vertex buffer (0x1449190 -> 0x26d0d30).
//   2. CSMenuModelRend::Step_Finish_Play (0x1dac5c0) unregisters CSEzOffscreenRend and IMMEDIATELY
//      calls DestroyChrAsmModel (0x1daab70) in the same frame, freeing FaceGen dynamic vertex
//      buffers and textures back to DLAllocator. At 1,000-5,000 FPS, async Stage B (CPU 3) is still
//      recording/uploading the portrait's draws when that guest memory is freed and overwritten by
//      subsequent slots or leftover gameplay heap data, producing giant exploded polygons or hollow
//      hoods. Using wall-clock timing + FromSoftware's built-in freeze_flag (+0x663) detaches
//      CSEzOffscreenRend while keeping ChrAsmModel resident until Stage B + GPU completely drain.
//
// Remaster enhancements:
//   - Upgrades offscreen SYSTEX_Menu_* render target resolutions (exact aspect preserved;
//     SYSTEX_Menu_RankingBody stays 560x768 for bbcoop party portrait readback compatibility).
//   - Adds SSAO bit (0x08) to CSEzOffscreenRend::Setup SceneTargets pass mask (0x422014 -> 0x42201c).
//   - Keeps studio FXAA, SSAO, and dynamic shadows active on offscreen CSEzOffscreenRend views
//     regardless of gameplay post-processing toggles.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace BbPortraitRemaster {

// Exact CUSA03173 1.09 VMA offsets (relative to ImageBase).
namespace Vma {
constexpr std::uint64_t CSEzOffscreenRend_Ctor       = 0x01da6f30ull;
constexpr std::uint64_t CSEzOffscreenRend_Setup      = 0x01da7aa0ull;
constexpr std::uint64_t CSEzOffscreenRend_PassMaskIm = 0x01da82aaull; // mov qword [rbp-0x58], 0x422014
constexpr std::uint64_t CSEzOffscreenRend_PostInit   = 0x01da8394ull; // mov dword [rax+0x68], 2 (rax = SceneTargets*)
constexpr std::uint64_t CSEzOffscreenRend_Enable     = 0x01da87b0ull;

constexpr std::uint64_t CSMenuModelRend_Ctor         = 0x01da9520ull;
constexpr std::uint64_t CSMenuModelRend_Update       = 0x01daa530ull;
constexpr std::uint64_t CSMenuModelRend_IsReady      = 0x01daaef0ull;
constexpr std::uint64_t CSMenuModelRend_Step_Setup   = 0x01dab410ull;
constexpr std::uint64_t CSMenuModelRend_Step_WaitSet = 0x01dac0c0ull;
constexpr std::uint64_t CSMenuModelRend_Step_InitPl  = 0x01dac170ull;
constexpr std::uint64_t CSMenuModelRend_Step_WaitPl  = 0x01dac2d0ull;
constexpr std::uint64_t CSMenuModelRend_Step_Stop    = 0x01dac5c0ull;

constexpr std::uint64_t CSMenuFaceModelRend_Ctor     = 0x01dafee0ull;
constexpr std::uint64_t CSMenuAsmModelRend_Ctor      = 0x01db1190ull;
constexpr std::uint64_t CSMenuAsmModelRend_ResetCam  = 0x01db1730ull; // (this)
constexpr std::uint64_t CSMenuAsmModelRend_Rotate    = 0x01db2780ull; // (this, float dyaw, float dpitch)
constexpr std::uint64_t CSMenuAsmModelRend_Zoom      = 0x01db2990ull; // (this, float dzoom)
constexpr std::uint64_t CSMenuProfileModelRend_Ctor  = 0x01db39d0ull;
constexpr std::uint64_t FEChrMakeMenu_StepCamera     = 0x01b07870ull; // Per-frame ChrMake camera update (rdi = FEChrMakeMenu*)
constexpr std::uint64_t FormatKeyGuideHtml           = 0x01adf0d0ull; // (DLBasicString* out, KeyGuideList* list)

constexpr std::uint64_t FaceGenMeshJob_Morph         = 0x01856290ull;
constexpr std::uint64_t FaceGenMeshJob_UploadVb      = 0x01449190ull;
constexpr std::uint64_t FaceGenTexJob_Bake           = 0x01858670ull;
constexpr std::uint64_t FaceGenTexJob_FinalizeUpload = 0x01859820ull;
constexpr std::uint64_t ChrAsmPart_UpdateFaceGen     = 0x01ca7910ull;

// Scaleform 4 TextureImage creation from TexRepository & Matrix2F UV transform.
constexpr std::uint64_t Scaleform_Image_SetMatrixInv = 0x0009f590ull; // Image::SetMatrixInverse(this, const Matrix2F*, MemoryHeap*)
constexpr std::uint64_t Scaleform_SysTexGnmCapture   = 0x01f3007eull; // mov qword [rbp-0x238], 0 (11 B; rsi = const Gnm::Texture*)
constexpr std::uint64_t Scaleform_SysTexImage_Init   = 0x01f301a4ull; // mov [r14+0x70], r12d; mov eax, [rbp-0x4e0] (10 B)
constexpr std::uint64_t Scaleform_SysTexImage_Vtable = 0x053aae90ull;

// LoadGameMenu slot setup loop (0x1b40560..0x1b40619): exact 9-byte NOP alignment pad immediately
// after `mov word ptr [rbx+0x660], 0x101` (`rbx = CSMenuProfileModelRend*`, `r14 = slot 0..9`).
constexpr std::uint64_t LoadGameMenu_ProfilePostArm  = 0x01b405f7ull;

// Static .bss render target configuration tables.
constexpr std::uint64_t FaceModelTableBss            = 0x0558b580ull; // 12 entries, stride 0x18
constexpr std::uint64_t AsmModelTableBss             = 0x0558b700ull; // 6 entries,  stride 0x78
constexpr std::uint64_t ProfileModelTableBss         = 0x0558ba20ull; // 10 entries, stride 0x18

// Loaded eboot.bin image span covering .text, .rodata (0x49a1xxx SYSTEX_Menu_*), .data, and .bss.
constexpr std::uint64_t GuestImageSpanBytes          = 0x05600000ull;

// SceneTargets pass bitmasks (+0x48 on SceneTargets).
constexpr std::uint64_t OffscreenPassMaskStock       = 0x00422014ull;
constexpr std::uint64_t OffscreenPassMaskRemastered  = 0x0042201cull; // + bit 3 (0x08 = SSAO)
constexpr std::uint64_t MainSceneContextBit          = 0x00010000ull; // Set on main scene, clear on offscreen
} // namespace Vma

// Sealed guest memory layouts verified directly against eboot.bin disassembly.
struct FaceGenMeshJobLayout {
    std::uint8_t  pad00[0x54];
    std::int32_t  state;      // +0x54: 0=idle, 1=morphing, 2=morphed, 3=uploading, 4=uploaded/ready
    std::uint8_t  queued;     // +0x58
};
static_assert(offsetof(FaceGenMeshJobLayout, state) == 0x54);
static_assert(offsetof(FaceGenMeshJobLayout, queued) == 0x58);

struct FaceGenTexJobLayout {
    std::uint8_t  pad00[0x70];
    std::int32_t  state;      // +0x70: 0=idle, 1=baking, 2=baked, 3=uploading
    std::uint8_t  pad74[0x1c];
    std::uint8_t  queued;     // +0x90
    std::uint8_t  ready;      // +0x91: set to 1 by FaceGenTexJob::FinalizeUpload (0x1859b92)
};
static_assert(offsetof(FaceGenTexJobLayout, state) == 0x70);
static_assert(offsetof(FaceGenTexJobLayout, queued) == 0x90);
static_assert(offsetof(FaceGenTexJobLayout, ready) == 0x91);

struct ChrAsmPartFaceGenPairLayout {
    std::uint8_t  pad00[0x10];
    std::uint64_t mesh_job;   // +0x10: FaceGenMeshJobLayout*
    std::uint64_t tex_job;    // +0x18: FaceGenTexJobLayout*
};
static_assert(offsetof(ChrAsmPartFaceGenPairLayout, mesh_job) == 0x10);
static_assert(offsetof(ChrAsmPartFaceGenPairLayout, tex_job) == 0x18);

struct ChrAsmPartLayout {
    std::uint8_t  pad00[0x158];
    std::uint64_t fg_pair;    // +0x158: ChrAsmPartFaceGenPairLayout*
};
static_assert(offsetof(ChrAsmPartLayout, fg_pair) == 0x158);

struct ChrAsmModelLayout {
    static constexpr std::size_t kMaxParts = 24;
    std::uint8_t  pad00[0x28];
    std::uint64_t parts[kMaxParts]; // +0x28 .. +0xe7: ChrAsmPartLayout*[24]
};
static_assert(offsetof(ChrAsmModelLayout, parts) == 0x28);

struct CSEzOffscreenRendLayout {
    std::uint8_t  pad00[0x08];
    std::uint64_t tex_repo_entry; // +0x08: TexRepository entry (+0x18 = published GxTexture*)
    std::uint8_t  pad10[0x38];
    std::uint64_t scene_rend;     // +0x48: offscreen scene renderer (vcall +0x20 -> +0x148 GxTexture*)
    std::uint8_t  pad50[0x08];
    std::uint8_t  enabled;        // +0x58: 1 while registered with RendMan, 0 while frozen/stopped
};
static_assert(offsetof(CSEzOffscreenRendLayout, tex_repo_entry) == 0x08);
static_assert(offsetof(CSEzOffscreenRendLayout, scene_rend) == 0x48);
static_assert(offsetof(CSEzOffscreenRendLayout, enabled) == 0x58);

struct HkxAnimPlayerLayout {
    std::uint8_t  pad00[0xe4];
    std::uint8_t  paused;        // +0xe4: native HkxAnimPlayer::Step pause flag (0x1836d82 -> local_dt = 0)
};
static_assert(offsetof(HkxAnimPlayerLayout, paused) == 0xe4);

struct FrameStepInfoLayout {
    std::uint8_t  pad00[0x08];
    float         dt;            // +0x08: frame delta time read by CSMenuModelRend::Update (0x1daa5e5/67d/6e8)
    std::uint8_t  pad0c[0x34];
};
static_assert(offsetof(FrameStepInfoLayout, dt) == 0x08);
static_assert(sizeof(FrameStepInfoLayout) == 0x40);

struct CSMenuModelRendLayout {
    std::uint8_t  pad00[0x50];
    std::int32_t  step;          // +0x50 (6 = Wait_Play, 7 = Finish_Play)
    std::int32_t  next_step;     // +0x54
    std::uint8_t  pad58[0x70];
    std::uint64_t offscreen;     // +0xc8: CSEzOffscreenRendLayout*
    std::uint8_t  padD0[0x38];
    std::uint32_t width;         // +0x108: copied from ctor edx (0x1da9747)
    std::uint32_t height;        // +0x10c: copied from ctor ecx (0x1da974e)
    std::uint8_t  pad110[0x550];
    std::uint8_t  request_flag;  // +0x660
    std::uint8_t  close_flag;    // +0x661
    std::uint8_t  ready_flag;    // +0x662
    std::uint8_t  freeze_flag;   // +0x663: detaches offscreen RT in Step_WaitPlay without freeing ChrAsmModel
    std::uint8_t  pad664[0x14];
    std::uint64_t chr_asm_model; // +0x678: ChrAsmModelLayout*
    std::uint8_t  pad680[0x120];
    std::uint64_t hkx_anim_player; // +0x7a0: HkxAnimPlayerLayout* (0x1daa589)
    std::uint8_t  pad7a8[0x48];
    std::int32_t  wait_frames;   // +0x7f0: decremented per frame in Step_InitPlay (0x1dac277)
};
static_assert(offsetof(CSMenuModelRendLayout, step) == 0x50);
static_assert(offsetof(CSMenuModelRendLayout, offscreen) == 0xc8);
static_assert(offsetof(CSMenuModelRendLayout, width) == 0x108);
static_assert(offsetof(CSMenuModelRendLayout, height) == 0x10c);
static_assert(offsetof(CSMenuModelRendLayout, request_flag) == 0x660);
static_assert(offsetof(CSMenuModelRendLayout, close_flag) == 0x661);
static_assert(offsetof(CSMenuModelRendLayout, ready_flag) == 0x662);
static_assert(offsetof(CSMenuModelRendLayout, freeze_flag) == 0x663);
static_assert(offsetof(CSMenuModelRendLayout, chr_asm_model) == 0x678);
static_assert(offsetof(CSMenuModelRendLayout, hkx_anim_player) == 0x7a0);
static_assert(offsetof(CSMenuModelRendLayout, wait_frames) == 0x7f0);

// Sealed CSMenuAsmModelRend camera state (+0x800..+0x898; verified at 0x1db1730, 0x1db2780,
// 0x1db2990, 0x1db2d00).
//   BuildCameraMatrix (0x1db2d00) constructs:
//     eye     = target (+0x808) + R(yaw, pitch) * (0, 0, -dist)
//     row 0 (+0x830) = cam_right   (+X on screen; normalize(cross(world_up, forward)))
//     row 1 (+0x840) = cam_up      (+Y on screen; normalize(cross(forward, cam_right)))
//     row 2 (+0x850) = cam_forward (normalize(target - eye))
//     row 3 (+0x860) = eye
//   ResetCamera (0x1db1730) restores target (+0x808..+0x817) from AsmModelTableBss +0x14 + cam*0x10.
struct CSMenuAsmModelRendCameraLayout {
    std::uint8_t  pad00[0xc8];
    std::uint64_t offscreen;      // +0xc8: CSEzOffscreenRend* (+0x20/+0x28/+0x30 camera targets)
    std::uint8_t  padD0[0x730];
    std::uint32_t table_index;    // +0x800: 0..5 into AsmModelTableBss (0x558b700, stride 0x78)
    std::uint32_t cam_index;      // +0x804: 0=body, 1=face (stride 0x0c into cam_params)
    float         target[4];      // +0x808: orbit pivot / look-at point (x, y, z, w)
    std::uint8_t  pad818[0x18];
    float         cam_matrix[16]; // +0x830: 4x4 row-major [right, up, forward, eye]
    float         fov_y_rad;      // +0x870: vertical FOV in radians
    std::uint8_t  pad874[0x0c];
    float         cam_params[6];  // +0x880: [cam_idx*3 + 0]=dist, +1=pitch_rad, +2=yaw_rad
};
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, offscreen) == 0xc8);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, table_index) == 0x800);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, cam_index) == 0x804);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, target) == 0x808);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, cam_matrix) == 0x830);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, fov_y_rad) == 0x870);
static_assert(offsetof(CSMenuAsmModelRendCameraLayout, cam_params) == 0x880);

/// Pure 1:1 screen-space orbit-pivot panning math for Character Creation MMB drag.
/// Shifts `target` along the camera's current `right` and `up` basis vectors so dragging the
/// mouse pulls the character with the cursor (moving the orbit/zoom center in the opposite
/// direction) at a speed proportional to `dist * tan(fov_y / 2)`, clamped safely around the
/// factory default `base_target` from `AsmModelTableBss`.
struct ChrMakeTargetPanInput {
    float target[3];
    float base_target[3];
    float cam_right[3];
    float cam_up[3];
    float dist;
    float fov_y_rad;
    float dx_stage;    // +right in 1920x1080 stage pixels
    float dy_stage;    // +down in 1920x1080 stage pixels
    float sensitivity; // user mouse_sensitivity multiplier
};

[[nodiscard]] inline std::array<float, 3> ComputeChrMakeTargetPan(
    const ChrMakeTargetPanInput& in) noexcept {
    const float safe_dist = std::clamp(std::isfinite(in.dist) ? in.dist : 2.0f, 0.15f, 15.0f);
    const float safe_fov = std::clamp(std::isfinite(in.fov_y_rad) ? in.fov_y_rad : 0.70f, 0.20f, 1.80f);
    const float safe_sens = std::clamp(std::isfinite(in.sensitivity) ? in.sensitivity : 1.0f, 0.50f, 2.50f);
    // Visible world height at orbit distance = 2 * dist * tan(fov_y / 2) across ~900 stage-px
    // preview height -> 1:1 grab-and-drag at every zoom level (full body through close-up face).
    const float world_per_px = (2.0f * safe_dist * std::tan(safe_fov * 0.5f)) / 900.0f;
    const float scale = world_per_px * 1.15f * safe_sens;

    // Drag right (+dx) pulls model right -> orbit pivot moves left (-cam_right).
    // Drag down (+dy) pulls model down -> orbit pivot moves up (+cam_up).
    const float sx = -in.dx_stage * scale;
    const float sy = +in.dy_stage * scale;

    std::array<float, 3> out{
        in.target[0] + in.cam_right[0] * sx + in.cam_up[0] * sy,
        in.target[1] + in.cam_right[1] * sx + in.cam_up[1] * sy,
        in.target[2] + in.cam_right[2] * sx + in.cam_up[2] * sy,
    };
    // Clamp around the factory table pivot so the user can frame anything from boots to hat
    // without ever losing the character off-screen.
    constexpr float kMaxPanXZ = 1.25f;
    constexpr float kMaxPanDown = 1.40f;
    constexpr float kMaxPanUp = 1.00f;
    out[0] = std::clamp(out[0], in.base_target[0] - kMaxPanXZ, in.base_target[0] + kMaxPanXZ);
    out[1] = std::clamp(out[1], in.base_target[1] - kMaxPanDown, in.base_target[1] + kMaxPanUp);
    out[2] = std::clamp(out[2], in.base_target[2] - kMaxPanXZ, in.base_target[2] + kMaxPanXZ);
    return out;
}

/// Computes the next Character Creation orbit distance with 2x expanded zoom-in and zoom-out
/// limits (`[max(0.22, d_min * 0.5), min(12.0, d_max * 2.0)]`) and smooth exponential wheel
/// steps (`0.82^notches`: fine control right up to the face, brisk travel when zoomed out).
/// Positive `wheel_notches` zooms in (smaller distance), negative zooms out.
[[nodiscard]] inline float ComputeChrMakeZoomDist(float cur_dist, float d_min, float d_max,
                                                  float wheel_notches) noexcept {
    const float safe_min = (std::isfinite(d_min) && d_min > 0.05f) ? d_min : 0.8f;
    const float safe_max =
        (std::isfinite(d_max) && d_max > safe_min + 0.05f) ? d_max : (safe_min + 1.5f);
    const float ext_min = std::max(0.22f, safe_min * 0.5f);
    const float ext_max = std::min(12.0f, safe_max * 2.0f);
    const float safe_cur = std::clamp(std::isfinite(cur_dist) ? cur_dist : safe_min, ext_min, ext_max);
    const float clamped_notches = std::clamp(std::isfinite(wheel_notches) ? wheel_notches : 0.0f,
                                             -16.0f, 16.0f);
    const float next_dist = safe_cur * std::pow(0.82f, clamped_notches);
    return std::clamp(next_dist, ext_min, ext_max);
}

// Sealed FromSoftware KeyGuideList layout passed into FormatKeyGuideHtml (0x1adf0d0) and
// destroyed in UpdatePageButtonGuide (0x1ad657d..0x1ad65f2).
// When `static_ptr != nullptr` and `cap == 7` (< 8 SSO threshold), FormatKeyGuideHtml reads
// `static_ptr` directly and UpdatePageButtonGuide's destructor skips heap deallocation cleanly.
struct KeyGuideStrLayout {
    const char16_t* static_ptr;    // +0x00
    std::uint64_t   pad08;         // +0x08
    char16_t        inline_buf[8]; // +0x10..+0x1f (or heap ptr when cap >= 8)
    std::uint64_t   len;           // +0x20
    std::uint64_t   cap;           // +0x28 (< 8 => inline SSO, no free in dtor)
    void*           allocator;     // +0x30
    std::uint8_t    flag;          // +0x38
    std::uint8_t    pad39[7];      // +0x39..+0x3f
};
static_assert(sizeof(KeyGuideStrLayout) == 0x40);
static_assert(offsetof(KeyGuideStrLayout, inline_buf) == 0x10);
static_assert(offsetof(KeyGuideStrLayout, cap) == 0x28);

struct KeyGuideEntryLayout {
    std::uint64_t     pad00; // +0x00
    KeyGuideStrLayout icon;  // +0x08..+0x47
    KeyGuideStrLayout label; // +0x48..+0x87
};
static_assert(sizeof(KeyGuideEntryLayout) == 0x88);
static_assert(offsetof(KeyGuideEntryLayout, icon) + offsetof(KeyGuideStrLayout, inline_buf) == 0x18);
static_assert(offsetof(KeyGuideEntryLayout, icon) + offsetof(KeyGuideStrLayout, cap) == 0x30);
static_assert(offsetof(KeyGuideEntryLayout, label) + offsetof(KeyGuideStrLayout, inline_buf) == 0x58);
static_assert(offsetof(KeyGuideEntryLayout, label) + offsetof(KeyGuideStrLayout, cap) == 0x70);

struct KeyGuideListLayout {
    static constexpr std::size_t kMaxEntries = 16;
    KeyGuideEntryLayout entries[kMaxEntries]; // +0x000..+0x87f
    std::uint64_t       pad880;               // +0x880
    std::uint64_t       count;                // +0x888
};
static_assert(offsetof(KeyGuideListLayout, count) == 0x888);

[[nodiscard]] inline const char16_t* KeyGuideStrData(const KeyGuideStrLayout& s) noexcept {
    if (s.static_ptr != nullptr) {
        return s.static_ptr;
    }
    if (s.cap >= 8u) {
        const char16_t* heap_ptr = nullptr;
        std::memcpy(&heap_ptr, s.inline_buf, sizeof(heap_ptr));
        return heap_ptr;
    }
    return s.inline_buf;
}

[[nodiscard]] inline bool Utf16Contains(const char16_t* haystack,
                                        const char16_t* needle) noexcept {
    if (!haystack || !needle || needle[0] == u'\0') {
        return false;
    }
    for (std::size_t i = 0; haystack[i] != u'\0' && i < 256u; ++i) {
        std::size_t j = 0;
        while (needle[j] != u'\0' && haystack[i + j] == needle[j] && (i + j) < 256u) {
            ++j;
        }
        if (needle[j] == u'\0') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool Utf16HasCyrillic(const char16_t* s) noexcept {
    if (!s) {
        return false;
    }
    for (std::size_t i = 0; s[i] != u'\0' && i < 256u; ++i) {
        if (s[i] >= u'\x0400' && s[i] <= u'\x04FF') {
            return true;
        }
    }
    return false;
}

/// Inspects a KeyGuideList about to be formatted by `FormatKeyGuideHtml` (0x1adf0d0).
/// Returns true iff it is a Character Creation 3D preview guide (contains both a `KG_RS` Rotate
/// entry and a combined `KG_L2`+`KG_R2` Zoom entry). When `is_kbm` is true, appends native
/// `<img src='KG_LS' vspace='-8'> : Move` (MMB drag) and `<img src='KG_R3' vspace='-8'> : Reset`
/// (MMB click) entries whenever not already present, matching the guide's active language.
inline bool AugmentChrMakeKeyGuideList(KeyGuideListLayout& list, bool is_kbm,
                                       bool fallback_russian) noexcept {
    if (list.count == 0u || list.count > KeyGuideListLayout::kMaxEntries) {
        return false;
    }
    bool has_rotate = false;
    bool has_zoom = false;
    bool has_ls = false;
    bool has_r3 = false;
    bool any_cyrillic = false;
    for (std::size_t i = 0; i < list.count; ++i) {
        const char16_t* icon = KeyGuideStrData(list.entries[i].icon);
        const char16_t* label = KeyGuideStrData(list.entries[i].label);
        if (Utf16Contains(icon, u"KG_RS")) {
            has_rotate = true;
        }
        if (Utf16Contains(icon, u"KG_L2") && Utf16Contains(icon, u"KG_R2")) {
            has_zoom = true;
        }
        if (Utf16Contains(icon, u"KG_LS")) {
            has_ls = true;
        }
        if (Utf16Contains(icon, u"KG_R3")) {
            has_r3 = true;
        }
        if (Utf16HasCyrillic(label)) {
            any_cyrillic = true;
        }
    }
    if (!has_rotate || !has_zoom) {
        return false;
    }
    if (!is_kbm) {
        return true;
    }

    static constexpr char16_t kMoveIcon[] = u"<img src='KG_LS' vspace='-8'>";
    static constexpr char16_t kResetIcon[] = u"<img src='KG_R3' vspace='-8'>";
    static constexpr char16_t kMoveEn[] = u"Move";
    static constexpr char16_t kMoveRu[] = u"\x0421\x0434\x0432\x0438\x0433"; // Сдвиг
    static constexpr char16_t kResetEn[] = u"Reset";
    static constexpr char16_t kResetRu[] = u"\x0421\x0431\x0440\x043e\x0441"; // Сброс

    const bool use_ru = any_cyrillic || (fallback_russian && list.count == 0u);
    auto append_static = [&](const char16_t* icon_html, const char16_t* label_txt) {
        if (list.count >= KeyGuideListLayout::kMaxEntries) {
            return;
        }
        auto& e = list.entries[list.count++];
        std::memset(&e, 0, sizeof(e));
        e.icon.static_ptr = icon_html;
        e.icon.cap = 7u;
        e.icon.flag = 1u;
        e.label.static_ptr = label_txt;
        e.label.cap = 7u;
        e.label.flag = 1u;
    };
    if (!has_ls) {
        append_static(kMoveIcon, use_ru ? kMoveRu : kMoveEn);
    }
    if (!has_r3) {
        append_static(kResetIcon, use_ru ? kResetRu : kResetEn);
    }
    return true;
}

// Sealed FEChrMakeMenu preview model array (verified at 0x1b07870..0x1b07d00).
struct FEChrMakeMenuLayout {
    std::uint8_t  pad00[0xac8];
    std::uint64_t preview_models[4]; // +0xac8..+0xae7: 4x CSMenuAsmModelRend*
    std::int32_t  view_mode;         // +0xae8: 0/1=body, 2=face
};
static_assert(offsetof(FEChrMakeMenuLayout, preview_models) == 0xac8);
static_assert(offsetof(FEChrMakeMenuLayout, view_mode) == 0xae8);

// Scaleform::Render::Matrix2F (row-major 2x4 float matrix, 0x20 bytes; verified at 0x9f4d7 & 0x9f5e0).
struct ScaleformMatrix2F {
    float m00; // +0x00: X scale
    float m01; // +0x04: X shear
    float m02; // +0x08: 0.0f
    float tx;  // +0x0c: X translation
    float m10; // +0x10: Y shear
    float m11; // +0x14: Y scale
    float m12; // +0x18: 0.0f
    float ty;  // +0x1c: Y translation
};
static_assert(sizeof(ScaleformMatrix2F) == 0x20);
static_assert(offsetof(ScaleformMatrix2F, m00) == 0x00);
static_assert(offsetof(ScaleformMatrix2F, m11) == 0x14);

// FromSoftware's Scaleform::Render::TextureImage subclass for TexRepository SYSTEX_Menu_* targets
// (allocated 0x78 bytes at 0x1f300b7, vtable 0x53aae90).
struct ScaleformSysTexImageLayout {
    std::uint64_t vtable;          // +0x00: ImageBase + 0x53aae90
    std::uint32_t ref_count;       // +0x08
    std::uint32_t pad0c;           // +0x0c
    std::uint64_t texture;         // +0x10: Scaleform::Render::Texture* (actual GPU resolution)
    std::uint64_t reserved18;      // +0x18
    std::uint64_t matrix_ptr;      // +0x20: ScaleformMatrix2F* (allocated via Image::SetMatrixInverse)
    std::uint32_t format;          // +0x28
    std::uint32_t size_w;          // +0x2c: logical Image::GetSize().Width  (SWF placeholder width)
    std::uint32_t size_h;          // +0x30: logical Image::GetSize().Height (SWF placeholder height)
    std::uint32_t use_flags;       // +0x34: 0x100
    std::uint64_t name_reserved38; // +0x38: DLString header
    std::uint64_t name_buf_or_ptr; // +0x40: inline char16_t[8] if name_cap < 8, else heap char16_t*
    std::uint64_t name_inline_hi;  // +0x48
    std::uint64_t name_len;        // +0x50
    std::uint64_t name_cap;        // +0x58
    std::uint64_t name_alloc;      // +0x60
    std::uint8_t  flag_68;         // +0x68
    std::uint8_t  pad69[7];        // +0x69
    std::uint32_t backing_w;       // +0x70: physical GPU width checked by NeedsRecreate (0x1f307c0)
    std::uint32_t backing_h;       // +0x74: physical GPU height checked by NeedsRecreate (0x1f307d4)
};
static_assert(sizeof(ScaleformSysTexImageLayout) == 0x78);
static_assert(offsetof(ScaleformSysTexImageLayout, matrix_ptr) == 0x20);
static_assert(offsetof(ScaleformSysTexImageLayout, size_w) == 0x2c);
static_assert(offsetof(ScaleformSysTexImageLayout, size_h) == 0x30);
static_assert(offsetof(ScaleformSysTexImageLayout, name_buf_or_ptr) == 0x40);
static_assert(offsetof(ScaleformSysTexImageLayout, name_cap) == 0x58);
static_assert(offsetof(ScaleformSysTexImageLayout, backing_w) == 0x70);
static_assert(offsetof(ScaleformSysTexImageLayout, backing_h) == 0x74);

/// Semantic category of an offscreen `SYSTEX_Menu_*` character renderer.
enum class TargetKind : std::uint8_t {
    Unknown = 0,
    Profile = 1,        ///< Load Game save slot portrait (SYSTEX_Menu_Profile00..09) — Studio Bake mode
    ChrMakePreview = 2, ///< Character Creation main hero preview (SYSTEX_Menu_ChrMake*Preview*) — Live Settings mode
    ChrMakeGrid = 3,    ///< Character Creation preset grid thumbnail (SYSTEX_Menu_ChrMakeGrid*) — Live Settings mode
    StatusBody = 4,     ///< Status screen full-body preview (SYSTEX_Menu_StatusBody) — Live Settings mode
    StatusFace = 5,     ///< Status / Ranking face banner (SYSTEX_Menu_StatusFace / RankingFace) — Live Settings mode
    RankingBody = 6,    ///< Co-op / Ranking body (SYSTEX_Menu_RankingBody, kept 560x768 for bbcoop parity)
};

/// Exact guest/GPU identity of a live `SYSTEX_Menu_*` offscreen render target.
struct RegisteredOffscreenTarget {
    TargetKind kind = TargetKind::Unknown;
    std::uint32_t slot_index = 0;   ///< 0..9 Profile, 0..11 ChrMakeGrid, 0..3 ChrMakePreview
    std::uint32_t logical_w = 0;    ///< Stock PS4 SWF placeholder width
    std::uint32_t logical_h = 0;    ///< Stock PS4 SWF placeholder height
    std::uint32_t gpu_w = 0;        ///< Supersampled GPU render target width
    std::uint32_t gpu_h = 0;        ///< Supersampled GPU render target height
    std::uint64_t gnm_tex_addr = 0; ///< Exact 256-byte-aligned guest GPU base address of output texture
    std::uint64_t scene_targets = 0;
    std::uint64_t offscreen = 0;
    std::uint64_t model_rend = 0;
    std::uint32_t bake_generation = 0; ///< Incremented per Profile bake/cache load for SSAA/cache sync
};

/// Returns true if a `SceneTargets` options object belongs to an offscreen `CSEzOffscreenRend`
/// character studio view (Load Game portraits, Character Creation previews, Status body/face).
[[nodiscard]] inline bool IsOffscreenPortraitSceneTargets(std::uint64_t ctx_flags) noexcept {
    return (ctx_flags & Vma::MainSceneContextBit) == 0ull &&
           (ctx_flags & Vma::OffscreenPassMaskStock) == Vma::OffscreenPassMaskStock;
}

/// Returns true if a 5+ MRT depth target dimension belongs to the main 3D gameplay scene rather
/// than any offscreen SYSTEX_Menu_* character portrait/preview (even when remastered).
[[nodiscard]] inline bool IsMainSceneGBufferDim(std::uint32_t w, std::uint32_t h) noexcept {
    return w >= 1280u && h >= 720u && w > h;
}

/// Installs the FaceGen portrait synchronization fix and offscreen resolution/SSAO remaster hooks.
/// Safe to call once during guest hook setup before eboot.bin runs.
void Install(std::uint64_t image_base) noexcept;

/// True when the visual remaster (resolution upgrade + studio FXAA/SSAO/shadows) is active.
[[nodiscard]] bool RemasterEnabled() noexcept;

/// Looks up the exact `TargetKind` of a `SceneTargets*` object registered by `CSEzOffscreenRend`.
[[nodiscard]] TargetKind LookupSceneTargetsKind(std::uint64_t scene_targets_ptr) noexcept;

/// Returns true ONLY for Load Game `SYSTEX_Menu_Profile00..09` studio render contexts (which keep
/// peak studio FXAA/SSAO/Dynamic Shadows regardless of gameplay effect toggles, while Character
/// Creation and Status views reflect the player's live Graphics settings).
[[nodiscard]] bool IsStudioProfileSceneTargets(std::uint64_t scene_targets_ptr) noexcept;

/// Returns true while any Load Game portrait (`SYSTEX_Menu_Profile00..09`) is actively loading,
/// baking, or draining so `SyncFrameModelLod` locks high detail for portrait snapshots without
/// overriding live Model LOD changes in Character Creation or Status screens.
[[nodiscard]] bool HasActiveProfileBake() noexcept;

/// Returns true while a live Character Creation hero preview (`SYSTEX_Menu_ChrMakePreview*`) is
/// actively ticking in `Step_WaitPlay` / `FEChrMakeMenu::StepCamera`.
[[nodiscard]] bool IsChrMakePreviewActive() noexcept;

/// Direct 1:1 native mouse orbit input for Character Creation (`FEChrMakeMenu::StepCamera`,
/// 0x1b07870 -> `CSMenuAsmModelRend::Rotate` 0x1db2780). Bypasses PS4 digital right-stick
/// deadzones completely. `dx_stage` / `dy_stage` are raw deltas in 1920x1080 stage pixels.
void AddChrMakeMouseRotate(float dx_stage, float dy_stage) noexcept;

/// Direct 1:1 screen-space orbit-pivot panning input for Character Creation (bound to Middle
/// Mouse drag). Shifts `CSMenuAsmModelRend::target` (`+0x808`) along the active camera basis.
void AddChrMakeMousePan(float dx_stage, float dy_stage) noexcept;

/// Direct 0-latency native mouse wheel zoom for Character Creation (`CSMenuAsmModelRend::Zoom`
/// 0x1db2990). Positive `notches` = zoom in, negative = zoom out.
void AddChrMakeMouseZoomNotches(float notches) noexcept;

/// Requests an immediate camera reset (`CSMenuAsmModelRend::ResetCamera` 0x1db1730, equivalent to
/// PS4 R3) on the next `FEChrMakeMenu::StepCamera` frame (bound to Middle Mouse click).
void RequestChrMakeCameraReset() noexcept;

/// Clears any pending Character Creation mouse rotate/zoom/reset state (called when menu closes).
void ClearChrMakeMouseInput() noexcept;

/// Called by `PortraitStudio` the instant Load Game slot `slot_index` (`0..9`) finishes all 16
/// Halton sub-pixel SSAA samples and queues its disk cache save, letting `CloseRender` end early.
void NotifyProfileSsaaComplete(std::uint32_t slot_index) noexcept;

/// Fast lock-free check whether any offscreen `SYSTEX_Menu_*` GPU addresses have been registered.
[[nodiscard]] bool HasRegisteredTargets() noexcept;

/// Ultra-fast lock-free check (~1-2 ns Bloom + snapshot scan, zero mutex) whether `gpu_addr` is
/// currently a registered `SYSTEX_Menu_*` offscreen portrait target handled by `PortraitStudio`.
[[nodiscard]] bool IsRegisteredTargetFast(std::uint64_t gpu_addr) noexcept;

/// Monotonic epoch bumped whenever any `SYSTEX_Menu_*` GPU VA is registered, moved, or cleared,
/// allowing `Rasterizer` texture-set caches to drop stale gameplay entries at recycled addresses.
[[nodiscard]] std::uint32_t RegistrationEpoch() noexcept;

/// Exact guest VRAM address lookup for Vulkan offscreen AA / SSAA / cache passes (Steps 2-5).
[[nodiscard]] bool LookupTargetByGpuAddr(std::uint64_t gpu_addr,
                                         RegisteredOffscreenTarget& out) noexcept;

/// Step 5: Persistent disk portrait cache payload for a Load Game slot (`Profile00..09`).
struct CachedPortraitPayload {
    std::uint64_t hash_hi = 0;
    std::uint64_t hash_lo = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t cache_gen = 0;
    bool want_save = false;
    std::shared_ptr<const std::vector<std::uint8_t>> rgba_pixels;
};

/// True when persistent Load Game portrait disk caching is enabled (`BB_PORTRAIT_CACHE != 0`).
[[nodiscard]] bool PortraitCacheEnabled() noexcept;

/// Queries the Step 5 disk cache state for Load Game slot `slot_index` (`0..9`).
[[nodiscard]] bool GetProfileCacheState(std::uint32_t slot_index,
                                        CachedPortraitPayload& out) noexcept;

/// Compresses (`zlib`) and atomically saves a completed 16x SSAA `512x512` portrait to
/// `user/cache/<serial>/portraits/<hash32>.bbp` (safe to invoke from a deferred GPU callback).
void SaveProfilePortraitToDisk(std::uint32_t slot_index, std::uint64_t hash_hi,
                               std::uint64_t hash_lo, std::uint32_t width, std::uint32_t height,
                               const void* rgba_data, std::size_t rgba_bytes) noexcept;

} // namespace BbPortraitRemaster
