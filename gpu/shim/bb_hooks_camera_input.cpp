// SPDX-License-Identifier: GPL-2.0-or-later
// Camera, aspect ratio, FOV/distance, follow/snap, ladder smoothing, look/analog/stick,
// Scaleform HUD/viewport/marker hooks, and player location telemetry.
#include "bb_guest_hooks_internal.h"
#include "bbport_camera_follow.h"
#include "bbport_crash_blackbox.h"
#include "bbport_dyn_shadow_policy.h"
#include "bbport_frame_rate.h"
#include "bbport_ladder_smooth.h"
#include "bbport_settings.h"
#include "upscale/ui_composition.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace BbGuestHooks {
namespace Detail {

/// The free camera (the community patch "Restore Debug Camera", Lance McDonald's: hold Cross and
/// press L3). Its code (0x1de3329..) keeps the mode in the camera manager (r12): byte +0xc4 is 1
/// while the free camera is on (+0x150 of r13: the player is locked in the first mode, free in
/// the second). The probe copies r12 out at the check that runs every update of that code
/// (0x1de344c: cmp byte [r12 + 0xc4], 1); the mouse then drives the free camera's right stick
/// instead of the follow camera's own turn. Only installed where the patch is in place.
alignas(8) std::atomic<u64> free_camera_manager{0};

bool InstallFreeCameraProbe() {
    constexpr u64 offset = 0x1de344c;
    static constexpr std::array<u8, 9> code = {0x41, 0x80, 0xbc, 0x24, 0xc4, 0x00, 0x00, 0x00, 0x01};
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size())) {
        return false; // the patch is off (or other code there)
    }
    Emitter e;
    e.Bytes({0x9c, 0x50});                         // pushfq; push rax
    e.Bytes({0x48, 0xb8});                         // movabs rax, &free_camera_manager
    e.U64(reinterpret_cast<u64>(&free_camera_manager));
    e.Bytes({0x4c, 0x89, 0x20});                   // mov [rax], r12
    e.Bytes({0x58, 0x9d});                         // pop rax; popfq
    for (const u8 b : code) {
        e.Bytes({b});                              // the check itself
    }
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + code.size());
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// Aspect ratio on the fly. The camera manager (0x1436b..) copies the active camera's projection
/// parameters into the current camera every frame (+0x50 vertical field of view, +0x54 aspect
/// ratio, +0x58 near, +0x5c far: four plain copies, and a blend of two cameras, one of them per
/// update); the projection (0x1d16830), the culling and the HUD's markers read them there. After the
/// copy the output's aspect ratio replaces the game's 1.777 when one is set (SetDisplayAspect): a
/// wider output sees more to the sides at the same height; a taller one keeps the width and sees
/// more above and below (the field of view widened: 2 atan(tan(fov / 2) * 16:9 / aspect), x87).
/// Nothing of the game's own code is changed but the jump.
alignas(8) std::atomic<std::uint32_t> camera_aspect_bits{0}; ///< float bits; 0: the game's
alignas(8) std::atomic<u64> camera_state{0};                   ///< the current camera (rbx there)
struct alignas(8) FovScale {
    std::atomic<std::uint32_t> bits{0}; ///< float: the tangent's factor; 0: the game's field of view
    float half = 0.5f;
};
FovScale camera_fov_scale;
struct ParamStore {
    u64 offset;
    std::array<u8, 5> code; ///< the store the jump covers (no RIP-relative operand)
};
constexpr std::array<ParamStore, 5> CameraParamStores = {{
    {0x1436c2c, {0xc5, 0xfa, 0x11, 0x43, 0x5c}}, // vmovss %xmm0, 0x5c(%rbx): the follow camera
    {0x1436d8a, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
    {0x1436e68, {0xc5, 0xf8, 0x11, 0x4b, 0x50}}, // vmovups %xmm1, 0x50(%rbx): a blend of two
    {0x1436eec, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
    {0x1436f4b, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
}};

int InstallCameraAspectHooks() {
    int installed = 0;
    for (const auto& site : CameraParamStores) {
        const u64 address = ImageBase + site.offset;
        if (std::memcmp(reinterpret_cast<const void*>(address), site.code.data(), site.code.size())) {
            continue;
        }
        Emitter e;
        for (const u8 b : site.code) {
            e.Bytes({b});
        }
        e.Bytes({0x9c, 0x50});                         // pushfq; push rax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_state
        e.U64(reinterpret_cast<u64>(&camera_state));
        e.Bytes({0x48, 0x89, 0x18});                   // mov [rax], rbx
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_aspect_bits
        e.U64(reinterpret_cast<u64>(&camera_aspect_bits));
        e.Bytes({0x8b, 0x00});                         // mov eax, [rax]
        e.Bytes({0x85, 0xc0, 0x74, 0x03});             // test eax, eax; je over the store
        e.Bytes({0x89, 0x43, 0x54});                   // mov [rbx + 0x54], eax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_fov_scale
        e.U64(reinterpret_cast<u64>(&camera_fov_scale));
        e.Bytes({0x83, 0x38, 0x00, 0x74, 0x15});       // cmp dword [rax], 0; je over the x87 part
        e.Bytes({0xd9, 0x43, 0x50});                   // fld dword [rbx + 0x50]: fov
        e.Bytes({0xd8, 0x48, 0x04});                   // fmul dword [rax + 4]: fov / 2
        e.Bytes({0xd9, 0xf2, 0xdd, 0xd8});             // fptan; fstp st0 (its 1.0)
        e.Bytes({0xd8, 0x08});                         // fmul dword [rax]: tan * factor
        e.Bytes({0xd9, 0xe8, 0xd9, 0xf3});             // fld1; fpatan: atan(tan * factor)
        e.Bytes({0xd8, 0xc0});                         // fadd st0, st0
        e.Bytes({0xd9, 0x5b, 0x50});                   // fstp dword [rbx + 0x50]
        e.Bytes({0x58, 0x9d});                         // pop rax; popfq
        e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
        e.U64(address + site.code.size());
        const u64 stub = PlaceStub(e);
        std::uint32_t rel = 0;
        if (!stub || !Rel32To(address + 5, stub, rel)) {
            continue;
        }
        WriteJumpOverTrap(address, 0xe9, rel);
        ++installed;
    }
    return installed;
}

/// The HUD's markers over characters (lock-on, enemies' health bars, damage numbers): projected
/// with the current camera, then placed in the game's 1920x1080 UI by `* (0.5, -0.5, ..) +
/// (0.5, 0.5, ..)` (three places), and drawn with the UI. The port puts the UI in the middle of a
/// wider (taller) output at its height (width): there a marker's 0.5 becomes 0.5 * output aspect /
/// 16:9 (16:9 / aspect for y), so it lands where its character is. The detour multiplies by the
/// port's vector instead of the game's constant; a marker past the UI's edges is hidden by the
/// game itself, as off screen.
struct MarkerSite {
    u64 offset;
    u64 scale, bias; ///< the constants the two instructions read
};
constexpr std::array<MarkerSite, 3> MarkerSites = {{
    {0x1644379, 0x48f9a00, 0x48f9a10},
    {0x1644c45, 0x48f9a60, 0x48f9a70},
    {0x16452b7, 0x48f9ad0, 0x48f9ae0},
}};
struct alignas(16) MarkerScale {
    float game[4];                     ///< the game's constant
    std::atomic<std::uint32_t> now[4]; ///< what the detour multiplies by
};
std::array<MarkerScale, MarkerSites.size()> marker_scales{};
std::atomic<int> marker_sites{0};
std::atomic<float> marker_kx{1.0f}, marker_ky{1.0f}; ///< SetDisplayAspect's, kept for a later install

void UpdateMarkerScales() {
    const float kx = marker_kx.load(std::memory_order_relaxed), ky = marker_ky.load(std::memory_order_relaxed);
    for (MarkerScale& m : marker_scales) {
        const float now[4] = {m.game[0] * kx, m.game[1] * ky, m.game[2], m.game[3]};
        for (int c = 0; c < 4; ++c) {
            std::uint32_t v;
            std::memcpy(&v, &now[c], 4);
            m.now[c].store(v, std::memory_order_relaxed);
        }
    }
}

/// `vmulps disp(%rip), %xmm0, %xmm0; vaddps disp(%rip), %xmm0, %xmm0` reading `scale`, `bias`.
bool MarkerCodeAt(u64 offset, u64 scale, u64 bias) {
    const auto* p = reinterpret_cast<const u8*>(ImageBase + offset);
    const auto reads = [&](int at, u8 opcode, u64 target) {
        std::int32_t disp;
        std::memcpy(&disp, p + at + 4, 4);
        return p[at] == 0xc5 && p[at + 1] == 0xf8 && p[at + 2] == opcode && p[at + 3] == 0x05 &&
               offset + at + 8 + disp == target;
    };
    return reads(0, 0x59, scale) && reads(8, 0x58, bias);
}

int InstallMarkerHooks() {
    int installed = 0;
    for (std::size_t i = 0; i < MarkerSites.size(); ++i) {
        const MarkerSite& site = MarkerSites[i];
        if (!MarkerCodeAt(site.offset, site.scale, site.bias)) {
            continue;
        }
        MarkerScale& m = marker_scales[i];
        std::memcpy(m.game, reinterpret_cast<const void*>(ImageBase + site.scale), sizeof(m.game));
        UpdateMarkerScales();
        const u64 address = ImageBase + site.offset;
        Emitter e;
        e.Bytes({0x50});                               // push rax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &now
        e.U64(reinterpret_cast<u64>(&m.now));
        e.Bytes({0xc5, 0xf8, 0x59, 0x00});             // vmulps xmm0, xmm0, [rax]
        e.Bytes({0x48, 0xb8});                         // movabs rax, the game's bias
        e.U64(ImageBase + site.bias);
        e.Bytes({0xc5, 0xf8, 0x58, 0x00});             // vaddps xmm0, xmm0, [rax]
        e.Bytes({0x58});                               // pop rax
        e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
        e.U64(address + 16);
        const u64 stub = PlaceStub(e);
        std::uint32_t rel = 0;
        if (!stub || !Rel32To(address + 5, stub, rel)) {
            continue;
        }
        // The rest of the two instructions: traps (the jump returns past them).
        const long page_size = sysconf(_SC_PAGESIZE);
        void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
        mprotect(page, (address + 16) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
        auto* code = reinterpret_cast<u8*>(address);
        code[0] = 0xcc;
        std::memset(code + 5, 0xcc, 11);
        mprotect(page, (address + 16) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
        WriteJumpOverTrap(address, 0xe9, rel);
        ++installed;
    }
    marker_sites.store(installed, std::memory_order_relaxed);
    return installed;
}

/// The HUD anchored to the output's edges. The game lays its HUD (menu/fe.gfx, Scaleform) out for
/// 1920x1080: on a wider output the port draws that screen in the middle, and its edges would stay
/// there. The HUD's groups are moved instead, as the game moves its own clips: through the
/// movie's members (GFx::Value, ObjectInterface::SetMember "x"/"y") from the thread the HUD lives
/// on. The bars, items and gauges (PlayerHUD) go to the left edge, blood echoes and insight
/// (PlayerHUD.Soul, .HeroPoint) and the autosave icon to the right; on a taller output the top
/// ones go up and the boss bar down. BB_HUD_ANCHOR=0 keeps them in the 16:9 middle.
/// GFx::Value as this build has it (the game's own copies: 0x1adb830, its path lookup 0x1f68aa5).
/// A managed value is linked into its ObjectInterface's list (AddRef 0x2f15b0, Release 0x2f1640).
struct GfxValue {
    u64 links[2] = {~u64(0), ~u64(0)};
    void* object_interface = nullptr;
    std::uint32_t type = 0, pad = 0;
    union {
        double number;
        void* data;
    } value{};
    u64 aux = 0;
};
static_assert(sizeof(GfxValue) == 0x30);
constexpr std::uint32_t GfxManaged = 0x40, GfxNumber = 5, GfxDisplayObject = 10;
/// ObjectInterface's methods in Scaleform 4's order: AddRef, Release, HasMember, GetMember
/// (the slot the game's path lookup calls), SetMember.
constexpr std::size_t SlotAddRef = 0x10, SlotRelease = 0x18, SlotGetMember = 0x28, SlotSetMember = 0x30;
using GfxRefFn = void (PS4_SYSV_ABI*)(void* oi, GfxValue* value, void* data);
using GfxGetFn = bool (PS4_SYSV_ABI*)(void* oi, void* data, const char* name, GfxValue* out, bool isdobj);
using GfxSetFn = bool (PS4_SYSV_ABI*)(void* oi, void* data, const char* name, const GfxValue* value, bool isdobj);
template <typename F>
F GfxMethod(void* oi, std::size_t slot) {
    return *reinterpret_cast<F*>(*reinterpret_cast<u8**>(oi) + slot);
}
bool GfxIsObject(const GfxValue& v) {
    return v.object_interface && (v.type & 0x8c) == 8;
}
void GfxRelease(GfxValue& v) {
    if (v.object_interface && (v.type & GfxManaged)) {
        GfxMethod<GfxRefFn>(v.object_interface, SlotRelease)(v.object_interface, &v, v.value.data);
    }
    v = GfxValue{};
}
/// `object`'s member `name` into `out` (released by the caller), false if none.
bool GfxGet(const GfxValue& object, const char* name, GfxValue& out) {
    out = GfxValue{};
    if (!GfxIsObject(object)) return false;
    const bool isdobj = (object.type & 0x8f) == GfxDisplayObject;
    return GfxMethod<GfxGetFn>(object.object_interface, SlotGetMember)(object.object_interface,
                                                                       object.value.data, name, &out, isdobj);
}
bool GfxGetNumber(const GfxValue& object, const char* name, double& number) {
    GfxValue v;
    const bool ok = GfxGet(object, name, v) && (v.type & 0x8f) == GfxNumber;
    if (ok) number = v.value.number;
    GfxRelease(v);
    return ok;
}
bool GfxSetNumber(const GfxValue& object, const char* name, double number) {
    if (!GfxIsObject(object)) return false;
    GfxValue v;
    v.type = GfxNumber;
    v.value.number = number;
    const bool isdobj = (object.type & 0x8f) == GfxDisplayObject;
    return GfxMethod<GfxSetFn>(object.object_interface, SlotSetMember)(object.object_interface,
                                                                       object.value.data, name, &v, isdobj);
}

/// The game's in-game screen (vtable 0x539c988) updates once a frame (0x1bf9e10: rdi the screen,
/// xmm0 the frame time) and makes its HUD there on first use: the HUD (a value wrapper, its
/// movie's root GFx::Value at +0x30) at screen + 0xa80. The groups are moved from that update,
/// through values got and released within it: nothing of a movie is kept past its frame (the HUD
/// movie is unloaded with areas, and its ObjectInterface with it).
constexpr u64 HudFrameSite = 0x1bf9e10;
constexpr unsigned char HudFrameCode[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp, rsp; push r15
constexpr u64 ScreenHudOffset = 0xa80;
constexpr u64 HudWrapperVtable = 0x539a070; ///< the value wrapper's (0x539a060 + 0x10)
std::atomic<float> hud_dx{0.0f}, hud_dy{0.0f}; ///< the shift for an edge, in the HUD's pixels
std::atomic<bool> hud_anchor_on{true};
std::atomic<bool> hud_dx_env_override{false};
/// A HUD group: its parent (0 root, 1 PlayerHUD), name and how it follows the edges (x by dx,
/// y by dy), and where the game put it.
struct HudItem {
    int parent;
    const char* name;
    float fx, fy;
    double base_x = 0, base_y = 0;
    double set_x = 0, set_y = 0; ///< what the port set last
    bool known = false;
};
std::array<HudItem, 5> hud_items = {{
    {0, "PlayerHUD", -1.0f, -1.0f},
    {1, "Soul", 2.0f, 0.0f}, // in PlayerHUD: twice, for its move to the left
    {1, "HeroPoint", 2.0f, 0.0f},
    {0, "AutoSaveIcon", 1.0f, -1.0f},
    {0, "BossTop", 0.0f, 1.0f},
}};

/// Each frame, from the game's screen update: the HUD groups where the output's edges are.
void PS4_SYSV_ABI HudFrame(u64 screen) {
    const u64 hud = screen ? *reinterpret_cast<const u64*>(screen + ScreenHudOffset) : 0;
    if (!hud) {
        return;
    }
    if (*reinterpret_cast<const u64*>(hud) != ImageBase + HudWrapperVtable) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("HUD: unexpected object at the screen's HUD: not anchored\n");
        }
        return;
    }
    const GfxValue& root = *reinterpret_cast<const GfxValue*>(hud + 0x30);
    static u64 last_hud = 0;
    static unsigned frames = 0;
    static float applied_dx = 0.0f, applied_dy = 0.0f;
    static bool mod_probed = false;
    static bool mod_preshifted_x = false;
    static bool mod_preshifted_y = false;
    if (hud != last_hud) {
        last_hud = hud; // a new HUD (another area): where the game put its groups is read again
        for (HudItem& item : hud_items) item.known = false;
        mod_probed = false;
        mod_preshifted_x = false;
        mod_preshifted_y = false;
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("HUD: anchored to the output's edges%s\n", hud_anchor_on ? "" : " off (BB_HUD_ANCHOR=0)");
        }
    }
    const bool dx_override = hud_dx_env_override.load(std::memory_order_relaxed);
    const float raw_dx = hud_anchor_on ? hud_dx.load(std::memory_order_relaxed) : 0.0f;
    const float raw_dy = hud_anchor_on ? hud_dy.load(std::memory_order_relaxed) : 0.0f;
    float dx = (mod_preshifted_x && !dx_override) ? 0.0f : raw_dx;
    float dy = mod_preshifted_y ? 0.0f : raw_dy;
    bool all_known = mod_probed;
    for (const HudItem& item : hud_items) all_known = all_known && item.known;
    // Rechecked every half second: the game may put a group back itself.
    if (dx == applied_dx && dy == applied_dy && all_known && ++frames % 32 != 0) {
        return;
    }
    if (!GfxIsObject(root)) {
        return;
    }
    GfxValue player;
    GfxGet(root, "PlayerHUD", player);
    if (!mod_probed && GfxIsObject(player)) {
        double px = 0.0, py = 0.0;
        if (GfxGetNumber(player, "x", px) && GfxGetNumber(player, "y", py)) {
            double hpx = 0.0, sx = 0.0, by = 0.0;
            bool has_hp = false, has_soul = false, has_boss = false;
            GfxValue hp_clip, soul_clip, boss_clip;
            if (GfxGet(player, "HP", hp_clip) && GfxIsObject(hp_clip)) {
                has_hp = GfxGetNumber(hp_clip, "x", hpx);
            }
            GfxRelease(hp_clip);
            if (GfxGet(player, "Soul", soul_clip) && GfxIsObject(soul_clip)) {
                has_soul = GfxGetNumber(soul_clip, "x", sx);
            }
            GfxRelease(soul_clip);
            if (GfxGet(root, "BossTop", boss_clip) && GfxIsObject(boss_clip)) {
                has_boss = GfxGetNumber(boss_clip, "y", by);
            }
            GfxRelease(boss_clip);

            const auto probe = Vulkan::UiComposition::DetectPreShiftedHud(
                px, py, has_hp, hpx, has_soul, sx, has_boss, by);
            mod_probed = true;
            mod_preshifted_x = probe.preshifted_x;
            mod_preshifted_y = probe.preshifted_y;
            if ((mod_preshifted_x && raw_dx > 0.5f && !dx_override) ||
                (mod_preshifted_y && raw_dy > 0.5f)) {
                static bool told_mod = false;
                if (!told_mod) {
                    told_mod = true;
                    std::printf("HUD: pre-shifted ultrawide fe.gfx detected (PlayerHUD.x=%.1f, "
                                "baked shift L=%.0f R=%.0f) - skipping duplicate edge anchor\n",
                                px, probe.left_shift, probe.right_shift);
                }
            }
            dx = (mod_preshifted_x && !dx_override) ? 0.0f : raw_dx;
            dy = mod_preshifted_y ? 0.0f : raw_dy;
        }
    }
    for (HudItem& item : hud_items) {
        GfxValue clip;
        if (!GfxGet(item.parent ? player : root, item.name, clip) || !GfxIsObject(clip)) {
            GfxRelease(clip);
            continue;
        }
        double x = 0, y = 0;
        if (GfxGetNumber(clip, "x", x) && GfxGetNumber(clip, "y", y)) {
            // Positions are in twips (1/20 pixel): a read back is that close.
            const auto moved = [](double a, double b) { return std::abs(a - b) > 0.06; };
            if (!item.known || moved(x, item.set_x) || moved(y, item.set_y)) {
                item.base_x = x; // first seen, or moved by the game since
                item.base_y = y;
                item.known = true;
            }
            const double nx = item.base_x + item.fx * dx, ny = item.base_y + item.fy * dy;
            if (moved(nx, x)) GfxSetNumber(clip, "x", nx);
            if (moved(ny, y)) GfxSetNumber(clip, "y", ny);
            double check_x = nx, check_y = ny;
            GfxGetNumber(clip, "x", check_x);
            GfxGetNumber(clip, "y", check_y);
            item.set_x = check_x;
            item.set_y = check_y;
            if (moved(check_x, nx) || moved(check_y, ny)) {
                static bool told = false;
                if (!told) {
                    told = true;
                    std::printf("HUD: %s did not take its place (%.1f, %.1f instead of %.1f, %.1f)\n",
                                item.name, check_x, check_y, nx, ny);
                }
            }
        }
        GfxRelease(clip);
    }
    GfxRelease(player);
    applied_dx = dx;
    applied_dy = dy;
}

/// The game's UI (Scaleform movies) for the output's aspect ratio. The menu system sets each movie's
/// viewport every frame (0x1f59100 -> MovieImpl::SetViewport 0x1f510, a GFx::Viewport on its
/// stack: buffer 1920x1080, the movie's view mode ShowAll, centred). Given the output's pixel
/// aspect ratio (Viewport::AspectRatio: (output width / height) / 16:9), a movie shows its 16:9
/// screen in the middle of a wider (taller) view, squeezed into the 1920x1080 frame, which the
/// output stretches back (UiComposition::Scale): what lies past the game's screen (the HUD's
/// groups at the edges) is drawn, not culled. BB_RE_VIEWPORT=1 logs the calls.
constexpr u64 SetViewportSite = 0x1f510;
std::atomic<float> gfx_pixel_aspect{1.0f};
void PS4_SYSV_ABI ViewportAdjust(u64 movie, u64 viewport, u64 caller) {
    auto* v = reinterpret_cast<std::int32_t*>(viewport);
    static const bool trace = [] {
        const char* env = std::getenv("BB_RE_VIEWPORT");
        return env && env[0] == '1';
    }();
    if (trace) {
        static std::atomic<int> calls{0};
        float scale, aspect;
        std::memcpy(&scale, v + 11, 4);
        std::memcpy(&aspect, v + 12, 4);
        if (++calls <= 24) {
            std::printf("Viewport: movie %#llx from %#llx: buffer %dx%d at %d,%d %dx%d scissor %d,%d %dx%d "
                        "flags %#x scale %.3f aspect %.3f; mode %d align %d\n",
                        (unsigned long long)movie, (unsigned long long)(caller - ImageBase), v[0], v[1], v[2],
                        v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], double(scale), double(aspect),
                        *reinterpret_cast<const int*>(movie + 0xe8), *reinterpret_cast<const int*>(movie + 0xec));
        }
    }
    // The game's full-screen movies (1920x1080 in a 1920x1080 frame) only.
    if (v[0] == 1920 && v[1] == 1080 && v[2] == 0 && v[3] == 0 && v[4] == 1920 && v[5] == 1080) {
        const float aspect = gfx_pixel_aspect.load(std::memory_order_relaxed);
        std::memcpy(v + 12, &aspect, 4);
    }
}

bool InstallViewportHook() {
    const u64 address = ImageBase + SetViewportSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), HudFrameCode, sizeof(HudFrameCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.SaveXmm();
    e.Bytes({0x49, 0x8b, 0x54, 0x24, 0x50}); // mov rdx, [r12 + 80]: the return address
    e.CallAbs(reinterpret_cast<const void*>(&ViewportAdjust));
    e.RestoreXmm();
    e.RestoreVolatile();
    for (const unsigned char b : HudFrameCode) e.Bytes({b});
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});
    e.U64(address + sizeof(HudFrameCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc;
    reinterpret_cast<u8*>(address)[5] = 0xcc;
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// The detour at the screen update's entry: the registers (xmm0: its frame time) kept around
/// the call, then its first instructions and a jump back.
bool InstallHudHook() {
    const u64 address = ImageBase + HudFrameSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), HudFrameCode, sizeof(HudFrameCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile(); // rdi (the screen) is kept as it is
    e.SaveXmm();
    e.CallAbs(reinterpret_cast<const void*>(&HudFrame));
    e.RestoreXmm();
    e.RestoreVolatile();
    for (const unsigned char b : HudFrameCode) e.Bytes({b});
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + sizeof(HudFrameCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc;
    reinterpret_cast<u8*>(address)[5] = 0xcc;
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// Native mouse look. The follow camera's update (0x143ac60, rdi the camera) derives its angles
/// from where the camera is around the player each frame, pitch at +0x140 and yaw at +0x144; in
/// its normal mode 0x143cde0..0x143cdf0 makes xmm1 = camera stick * turn speed * frame time, the
/// increment 0x143cdf0 adds to (pitch, yaw) before the game wraps the yaw and clamps the pitch,
/// and the camera is then placed from them. The detour adds the mouse's turn since the last update
/// (radians, taken and cleared atomically) to that increment: the mouse turns the camera as far as
/// it moved, with none of the stick's dead zone, response curve, acceleration or top speed.
constexpr u64 LookSite = 0x143cde0;
constexpr unsigned char LookSiteCode[16] = {0xc5, 0xa8, 0x59, 0xc9,                         // vmulps xmm1, xmm10, xmm1
                                            0xc5, 0xf8, 0x28, 0x95, 0x10, 0xfc, 0xff, 0xff, // vmovaps xmm2, [rbp - 0x3f0]
                                            0xc5, 0xe8, 0x59, 0xc9};                        // vmulps xmm1, xmm2, xmm1
alignas(8) std::atomic<u64> look_delta{0}; ///< (pitch, yaw) as two floats, taken by the detour
std::atomic<bool> look_installed{false};
std::atomic<long long> look_since_ms{0}; ///< when look_delta last went from empty to not

bool InstallLookHook() {
    const u64 address = ImageBase + LookSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), LookSiteCode, sizeof(LookSiteCode))) {
        return false;
    }
    Emitter e;
    for (const u8 b : LookSiteCode) {
        e.Bytes({b}); // the three instructions the jump covers (no RIP-relative operand)
    }
    e.Bytes({0x50, 0x51});                         // push rax; push rcx
    e.Bytes({0x48, 0xb8});                         // movabs rax, &look_delta
    e.U64(reinterpret_cast<u64>(&look_delta));
    e.Bytes({0x31, 0xc9});                         // xor ecx, ecx
    e.Bytes({0x48, 0x87, 0x08});                   // xchg [rax], rcx: taken and cleared
    // A turn counts as camera input, as the stick does (0x143b8cc): else the update pulls the
    // pitch back to its rest angle (+0x150) at once, and the rest angle follows the new pitch.
    e.Bytes({0x48, 0x85, 0xc9});                   // test rcx, rcx
    e.Bytes({0x74, 0x1d});                         // je past the three stores (29 bytes)
    e.Bytes({0xc7, 0x85, 0x3c, 0xfc, 0xff, 0xff, 0x01, 0x00, 0x00, 0x00}); // mov dword [rbp - 0x3c4], 1
    e.Bytes({0x41, 0xc6, 0x85, 0x5c, 0x01, 0x00, 0x00, 0x01});             // mov byte [r13 + 0x15c], 1
    e.Bytes({0x41, 0xc7, 0x85, 0x54, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}); // mov dword [r13 + 0x154], 0
    e.Bytes({0xc4, 0xe1, 0xf9, 0x6e, 0xd1});       // vmovq xmm2, rcx (xmm2 is dead here)
    e.Bytes({0xc5, 0xf0, 0x58, 0xca});             // vaddps xmm1, xmm1, xmm2
    e.Bytes({0x59, 0x58});                         // pop rcx; pop rax
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + sizeof(LookSiteCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// BB_RE_ANALOG=1 (reverse engineering): the pad device's analog getter (0x26917d0: rdi the
/// device, esi the axis, the value at [rdi + 0x1e4 + 4 * axis]) goes through AnalogProbe, which
/// counts who asks for the right stick (axes 2 and 3) by return address, every 5 s.
constexpr u64 AnalogGetter = 0x26917d0;
constexpr unsigned char AnalogGetterCode[6] = {0xc5, 0xf8, 0x57, 0xc0, 0x83, 0xfe};
struct ProbeSlot {
    std::atomic<u64> key{0}, count{0};
};
std::array<ProbeSlot, 256> probe_slots;
std::atomic<long long> probe_printed{0};

std::atomic<u64> probe_virtual[4]{}; // axis 2/3 at 0x2698deb: r13 (the virtual index), the array
std::atomic<u64> probe_calls{0};

float PS4_SYSV_ABI AnalogProbe(const u8* device, int axis, u64 ret, u64 caller_r13) {
    static std::atomic<u64> targets[2]{}; // bit set of the virtual indices (< 64 + 64) per axis
    static std::atomic<u64> targets_high[2]{};
    if (ret == ImageBase + 0x2698deb && (axis == 2 || axis == 3)) {
        const u64 index = caller_r13 & 0xffffffff;
        if (index < 64) {
            targets[axis - 2].fetch_or(u64(1) << index, std::memory_order_relaxed);
        } else if (index < 128) {
            targets_high[axis - 2].fetch_or(u64(1) << (index - 64), std::memory_order_relaxed);
        }
        probe_virtual[(axis - 2) * 2].store(caller_r13 & 0xffffffff, std::memory_order_relaxed);
        probe_virtual[(axis - 2) * 2 + 1].store(*reinterpret_cast<const u64*>(device + 0x100),
                                                std::memory_order_relaxed);
        // BB_RE_WATCH_VIRTUAL=1: the runtime's watchpoint on the virtual right stick X.
        static const bool watch_virtual = [] {
            const char* env = std::getenv("BB_RE_WATCH_VIRTUAL");
            return env && env[0] == '1';
        }();
        static const u64 watch_index = [] {
            const char* env = std::getenv("BB_RE_WATCH_INDEX");
            return env ? std::strtoull(env, nullptr, 0) : 62ull;
        }();
        if (watch_virtual && axis == 2 && (caller_r13 & 0xffffffff) == watch_index &&
            probe_calls.fetch_add(1) == 3000) {
            runtime_re_watch(*reinterpret_cast<const u64*>(device + 0x100) + 4 * (caller_r13 & 0xffffffff));
        }
    }
    const float value = unsigned(axis) <= 0x15 ? *reinterpret_cast<const float*>(device + 0x1e4 + 4 * axis)
                                                : 0.0f;
    if (axis == 2 || axis == 3) {
        const u64 key = (ret << 2) | u64(axis);
        for (std::size_t i = 0; i < probe_slots.size(); ++i) {
            auto& slot = probe_slots[((key * 0x9E3779B97F4A7C15ull >> 56) + i) & 255];
            u64 expected = 0;
            if (slot.key.load(std::memory_order_relaxed) == key ||
                slot.key.compare_exchange_strong(expected, key)) {
                slot.count.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    const long long now = time(nullptr);
    long long printed = probe_printed.load(std::memory_order_relaxed);
    if (now - printed >= 5 && probe_printed.compare_exchange_strong(printed, now)) {
        std::printf("RE analog: right stick readers (return - image, axis: count):");
        for (auto& slot : probe_slots) {
            if (const u64 key = slot.key.load(); key != 0) {
                std::printf(" %#llx/%llu:%llu", (unsigned long long)((key >> 2) - ImageBase),
                            (unsigned long long)(key & 3),
                            (unsigned long long)slot.count.exchange(0));
            }
        }
        std::printf("; targets RX %#llx:%#llx RY %#llx:%#llx",
                    (unsigned long long)targets_high[0].load(), (unsigned long long)targets[0].load(),
                    (unsigned long long)targets_high[1].load(), (unsigned long long)targets[1].load());
        std::printf("; virtual: RX index %llu in %#llx, RY index %llu in %#llx\n",
                    (unsigned long long)probe_virtual[0].load(), (unsigned long long)probe_virtual[1].load(),
                    (unsigned long long)probe_virtual[2].load(), (unsigned long long)probe_virtual[3].load());
    }
    // BB_RE_ZERO_VIRTUAL=1: the virtual inputs fed from the right stick's X at 0x2698deb get 0.
    static const bool zero_virtual = [] {
        const char* env = std::getenv("BB_RE_ZERO_VIRTUAL");
        return env && env[0] == '1';
    }();
    if (zero_virtual && axis == 2 && ret == ImageBase + 0x2698deb) {
        return 0.0f;
    }
    return value;
}

/// The getter's first bytes become a jump to `mov rdx, [rsp]; mov rcx, r13; jmp AnalogProbe`
/// (a tail call).
bool InstallAnalogProbe() {
    const u64 address = ImageBase + AnalogGetter;
    if (std::memcmp(reinterpret_cast<const void*>(address), AnalogGetterCode, sizeof(AnalogGetterCode))) {
        return false;
    }
    Emitter e;
    e.Bytes({0x48, 0x8b, 0x14, 0x24});             // mov rdx, [rsp]
    e.Bytes({0x4c, 0x89, 0xe9});                   // mov rcx, r13 (the caller's)
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(reinterpret_cast<u64>(&AnalogProbe));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// BB_RE_CAMSTICK=1 (reverse engineering): who calls the shared stick getter 0x1fdcc90 (vtable
/// slot 0x38 of the input manipulators: two dead zones from 0x49292f0, then 0xf92690), by return
/// address, every 5 s.
constexpr u64 StickThunk = 0x1fdcc90;
constexpr unsigned char StickThunkCode[4] = {0xc5, 0xfa, 0x10, 0x05};
std::array<ProbeSlot, 64> stick_slots;
std::atomic<long long> stick_printed{0};
thread_local u64 stick_ids = 0; // the call's action pair (esi | edx << 32)
std::atomic<u64> stick_seen[4]{}; // pair, last result, pair, last result (the first two pairs)
void PS4_SYSV_ABI StickCaller(u64 ret, u64 first, u64 second, u64 caller_r12) {
    stick_ids = (first & 0xffffffff) | (second << 32);
    // BB_RE_WATCH_CAMIN=1: the runtime's watchpoint on the camera input the manipulator keeps
    // (0x1526750 stores the camera stick at r12 + 0x40 after the call returning to 0x15283e4).
    static const bool watch_camera_input = [] {
        const char* env = std::getenv("BB_RE_WATCH_CAMIN");
        return env && env[0] == '1';
    }();
    static std::atomic<u64> camera_calls{0};
    if (watch_camera_input && ret == ImageBase + 0x15283e4 && camera_calls.fetch_add(1) == 1000) {
        runtime_re_watch(caller_r12 + 0x40);
    }
    for (std::size_t i = 0; i < stick_slots.size(); ++i) {
        auto& slot = stick_slots[((ret * 0x9E3779B97F4A7C15ull >> 58) + i) & 63];
        u64 expected = 0;
        if (slot.key.load(std::memory_order_relaxed) == ret || slot.key.compare_exchange_strong(expected, ret)) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    const long long now = time(nullptr);
    long long printed = stick_printed.load(std::memory_order_relaxed);
    if (now - printed >= 5 && stick_printed.compare_exchange_strong(printed, now)) {
        for (int i = 0; i < 4; i += 2) {
            const u64 ids = stick_seen[i].load();
            const u64 v = stick_seen[i + 1].load();
            float x, y;
            const std::uint32_t lo = std::uint32_t(v), hi = std::uint32_t(v >> 32);
            std::memcpy(&x, &lo, 4);
            std::memcpy(&y, &hi, 4);
            std::printf("RE stick (%#llx, %#llx): %.3f %.3f\n", (unsigned long long)(ids & 0xffffffff),
                        (unsigned long long)(ids >> 32), x, y);
        }
        std::printf("RE stick getter callers (return - image: count):");
        for (auto& slot : stick_slots) {
            if (const u64 key = slot.key.load(); key != 0) {
                std::printf(" %#llx:%llu", (unsigned long long)(key - ImageBase),
                            (unsigned long long)slot.count.exchange(0));
            }
        }
        std::printf("\n");
    }
}

/// The getter's result (x, y in rax): noted per action pair, returned (to be changed later).
u64 PS4_SYSV_ABI StickResult(u64 result) {
    const u64 ids = stick_ids;
    for (int i = 0; i < 4; i += 2) {
        u64 expected = 0;
        if (stick_seen[i].load() == ids || stick_seen[i].compare_exchange_strong(expected, ids)) {
            if (result != 0 || stick_seen[i + 1].load() == 0) {
                stick_seen[i + 1].store(result);
            }
            break;
        }
    }
    return result;
}

bool InstallStickProbe() {
    const u64 address = ImageBase + StickThunk;
    if (std::memcmp(reinterpret_cast<const void*>(address), StickThunkCode, sizeof(StickThunkCode))) {
        return false;
    }
    std::uint32_t inner, outer;
    std::memcpy(&inner, reinterpret_cast<const void*>(ImageBase + 0x49292f0), 4);
    std::memcpy(&outer, reinterpret_cast<const void*>(ImageBase + 0x49292f4), 4);
    Emitter e;
    e.SaveVolatile();
    e.Bytes({0x49, 0x8b, 0x7c, 0x24, 0x50}); // mov rdi, [r12 + 0x50]: the return address (rsi, rdx: the pair)
    e.Bytes({0x49, 0x8b, 0x0c, 0x24});       // mov rcx, [r12]: the caller's r12
    e.CallAbs(reinterpret_cast<const void*>(&StickCaller));
    e.RestoreVolatile();
    e.Bytes({0xb8}); e.U32(inner);              // mov eax, inner
    e.Bytes({0xc5, 0xf9, 0x6e, 0xc0});          // vmovd xmm0, eax
    e.Bytes({0xb8}); e.U32(outer);              // mov eax, outer
    e.Bytes({0xc5, 0xf9, 0x6e, 0xc8});          // vmovd xmm1, eax
    e.Bytes({0x48, 0x83, 0xec, 0x08});          // sub rsp, 8 (the callee's alignment)
    e.CallAbs(reinterpret_cast<const void*>(ImageBase + 0xf92690));
    e.Bytes({0x48, 0x83, 0xc4, 0x08});          // add rsp, 8
    e.SaveVolatile();
    e.Bytes({0x48, 0x89, 0xc7});                // mov rdi, rax
    e.CallAbs(reinterpret_cast<const void*>(&StickResult));
    e.Bytes({0x49, 0x89, 0x44, 0x24, 0x48});    // mov [r12 + 0x48], rax: the saved rax
    e.RestoreVolatile();
    e.Bytes({0xc3});                            // ret
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// The follow camera's update (0x143ac60: rdi the camera; its angles at +0x140 and +0x144, from
/// the camera stick's x and y, in radians within [-pi, pi]). BB_RE_CAMERA=1 hooks its entry:
/// BB_RE_WATCH_CAMANGLE=1 watches +0x140 (who writes it), BB_RE_CAM_ADD=<radians> turns the camera
/// by that much each update (does writing the angle turn it?).
constexpr u64 CameraUpdate = 0x143ac60;
constexpr unsigned char CameraUpdateCode[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr u64 CameraDistTargetSite = BbCameraFollow::kDistTargetSiteVma;
constexpr unsigned char CameraDistTargetCode[9] = {0xc4, 0xc1, 0x7a, 0x10, 0x95, 0x88, 0x01, 0x00, 0x00};
constexpr u64 CameraFovTargetSite = BbCameraFollow::kFovTargetSiteVma;
constexpr unsigned char CameraFovTargetCode[6] = {0xc4, 0xc1, 0x7a, 0x10, 0x55, 0x50};
constexpr u64 CameraPivotSite = BbCameraFollow::kPivotSiteVma;
constexpr u64 CameraPivotResume = BbCameraFollow::kPivotResumeVma;
constexpr unsigned char CameraPivotCode[9] = {0xc4, 0xc1, 0x78, 0x29, 0x85, 0x90, 0x00, 0x00, 0x00};

BbCameraFollow::RuntimeState g_cam_follow_state{};
bool g_re_camera_enabled = false;

void PS4_SYSV_ABI CameraEntry(u8* camera) {
    static const bool watch_angle = [] {
        const char* env = std::getenv("BB_RE_WATCH_CAMANGLE");
        return env && env[0] == '1';
    }();
    static const float add = [] {
        const char* env = std::getenv("BB_RE_CAM_ADD");
        return env ? std::strtof(env, nullptr) : 0.0f;
    }();
    static std::atomic<u64> calls{0};
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed);
    if (watch_angle && n == 1000) {
        runtime_re_watch(reinterpret_cast<u64>(camera) + 0x140);
    }
    if (add != 0.0f) {
        float& yaw = *reinterpret_cast<float*>(camera + 0x140);
        yaw += add;
        if (yaw > 3.14159265f) {
            yaw -= 6.28318531f;
        }
    }
    if (n % 2000 == 0) {
        std::printf("RE camera %p: angles %.3f %.3f\n", static_cast<void*>(camera),
                    *reinterpret_cast<float*>(camera + 0x140), *reinterpret_cast<float*>(camera + 0x144));
    }
}

BbLadderSmooth::RuntimeState g_ladder_smoother;

void PS4_SYSV_ABI LadderVisualYHook(u8* chr_ctrl, float* pos_xyz) {
    if (!chr_ctrl || !pos_xyz) {
        return;
    }
    const float dt = BbFrameRate::CurrentFramesPer30() * (1.0f / 30.0f);
    const float offset_y =
        g_ladder_smoother.UpdateAndGetOffset(chr_ctrl, pos_xyz[1], dt, BbFrameRate::FrameSeq());
    if (offset_y != 0.0f) {
        pos_xyz[1] += offset_y;
    }
}

bool InstallLadderSmoothHook() {
    if (!BbLadderSmooth::Enabled()) {
        return false;
    }
    const u64 site_addr = ImageBase + BbLadderSmooth::kWorldMatPosSiteVma;
    if (std::memcmp(reinterpret_cast<const void*>(site_addr),
                    BbLadderSmooth::kWorldMatPosCode,
                    sizeof(BbLadderSmooth::kWorldMatPosCode)) != 0) {
        return false;
    }
    Emitter e;
    // Execute the displaced store: vmovaps [rbp - 0xb0], xmm1
    e.Bytes({0xc5, 0xf8, 0x29, 0x8d, 0x50, 0xff, 0xff, 0xff});
    e.SaveVolatile();
    e.SaveXmm();
    e.Bytes({0x4c, 0x89, 0xf7});                         // mov rdi, r14 (ChrCtrl*)
    e.Bytes({0x48, 0x8d, 0xb5, 0x50, 0xff, 0xff, 0xff}); // lea rsi, [rbp - 0xb0] (visual pos xyz)
    e.CallAbs(reinterpret_cast<const void*>(&LadderVisualYHook));
    e.RestoreXmm();
    e.RestoreVolatile();
    e.JmpAbs(site_addr + sizeof(BbLadderSmooth::kWorldMatPosCode));

    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(site_addr + 5, stub, rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(site_addr & ~u64(page_size - 1));
    const std::size_t span =
        (site_addr + sizeof(BbLadderSmooth::kWorldMatPosCode)) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(site_addr)[0] = 0xcc;
    for (std::size_t i = 5; i < sizeof(BbLadderSmooth::kWorldMatPosCode); ++i) {
        reinterpret_cast<u8*>(site_addr)[i] = 0x90;
    }
    mprotect(page, span, Core::GuestCodeProtection());
    WriteJumpOverTrap(site_addr, 0xe9, rel);
    return true;
}

void PS4_SYSV_ABI CameraFollowEntryHook(u8* camera, u8* chr, float dt) {
    if (g_re_camera_enabled) {
        CameraEntry(camera);
    }
    g_ladder_smoother.NotePlayerChr(chr);
    const bool mouse_look_setting = BbSettings::Get().mouse_look.load(std::memory_order_relaxed);
    // Keep passive movement camera rotation (eye_shift_follow_ratio = 0.30f, matching PS4)
    // whenever the player is actively using a PlayStation (0) or Xbox/other (1) gamepad, even if
    // mouse_look remains enabled by default. Suppress it (1.0f) only while Mouse+KB (2) is active
    // so camera auto-tracking never fights manual mouse aim (refs #48).
    const int active_dev = runtime_pad_prompt_device();
    const bool mouse_look_active = mouse_look_setting && (active_dev == 2 || active_dev < 0);
    const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
    g_cam_follow_state.PreUpdate(camera, dt, mouse_look_active, mode);
}

std::atomic<bool> g_in_moonside_lake{false};
std::atomic<u32> g_loc_packed_map{0u};
std::atomic<float> g_loc_px{0.0f};
std::atomic<float> g_loc_py{0.0f};
std::atomic<float> g_loc_pz{0.0f};
std::atomic<bool> g_loc_has_pos{false};
std::atomic<float> g_loc_cam_yaw_deg{0.0f};
std::atomic<float> g_loc_cam_pitch_deg{0.0f};
std::atomic<bool> g_loc_has_cam{false};
std::atomic<float> g_loc_char_rot_deg{0.0f};
std::atomic<bool> g_loc_has_rot{false};
std::atomic<u64> g_loc_last_ms{0ull};



u32 ReadCurrentPackedMapForHooks() noexcept {
    constexpr u64 kCurrentMapListPtr = 0x0553B148ull;
    constexpr u64 kMapEntryStride = 0xA0ull;
    const u64 map_list = *reinterpret_cast<const volatile u64*>(ImageBase + kCurrentMapListPtr);
    if (!IsReadableGuestRange(map_list, 0x28u)) {
        return 0u;
    }
    const std::int32_t index = *reinterpret_cast<const volatile std::int32_t*>(map_list + 0x20u);
    const u64 map_array = *reinterpret_cast<const volatile u64*>(map_list + 0x10u);
    if (index < 0 || !IsReadableGuestRange(map_array, 0x28u)) {
        return 0u;
    }
    const std::int32_t count = *reinterpret_cast<const volatile std::int32_t*>(map_array + 0x18u);
    const u64 entries = *reinterpret_cast<const volatile u64*>(map_array + 0x20u);
    if (index >= count || entries < 0x10000ull) {
        return 0u;
    }
    const u64 entry_addr = entries + static_cast<u64>(index) * kMapEntryStride;
    if (entry_addr < entries || !IsReadableGuestRange(entry_addr, 0x10u)) {
        return 0u;
    }
    return *reinterpret_cast<const volatile u32*>(entry_addr + sizeof(u64));
}

bool ReadLocalPlayerPhysicsPosForHooks(float& out_x, float& out_y, float& out_z,
                                       float* out_rot_deg,
                                       bool* out_has_rot) noexcept {
    if (out_has_rot) {
        *out_has_rot = false;
    }
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return false;
    }
    const u64 player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    if (!IsReadableGuestRange(player, 0x3B8u)) {
        return false;
    }
    const u64 modules = *reinterpret_cast<const volatile u64*>(player + 0x3B0u);
    if (!IsReadableGuestRange(modules, 0x70u)) {
        return false;
    }
    const u64 physics = *reinterpret_cast<const volatile u64*>(modules + 0x68u);
    if (!IsReadableGuestRange(physics, 0x1ECu)) {
        return false;
    }
    const float x = *reinterpret_cast<const volatile float*>(physics + 0x1E0u);
    const float y = *reinterpret_cast<const volatile float*>(physics + 0x1E4u);
    const float z = *reinterpret_cast<const volatile float*>(physics + 0x1E8u);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    if (out_rot_deg && out_has_rot) {
        const float rot_y = *reinterpret_cast<const volatile float*>(physics + 0x1D4u);
        if (std::isfinite(rot_y)) {
            *out_rot_deg = std::remainder(rot_y * BbCameraFollow::kRadToDeg, 360.0f);
            *out_has_rot = true;
        }
    }
    out_x = x;
    out_y = y;
    out_z = z;
    return true;
}

namespace {

struct PlayerModelInsSnapshot {
    std::atomic<u64> seq{0ull};
    u32 count = 0u;
    std::array<u64, 32> addrs{};
};

PlayerModelInsSnapshot g_player_model_ins_snap{};

struct RtHandLanternPosSnapshot {
    std::atomic<u64> seq{0ull};
    bool active = false;
    float pos[3]{0.0f, 0.0f, 0.0f};
};

RtHandLanternPosSnapshot g_rt_hand_lantern_snap{};

void PublishLocalPlayerModelInsCache(const u64* addrs, u32 count) noexcept {
    const u32 n = (count <= 32u) ? count : 32u;
    const u64 s = g_player_model_ins_snap.seq.load(std::memory_order_relaxed);
    g_player_model_ins_snap.seq.store(s + 1ull, std::memory_order_release);
    g_player_model_ins_snap.count = n;
    for (u32 i = 0u; i < n; ++i) {
        g_player_model_ins_snap.addrs[i] = addrs[i];
    }
    g_player_model_ins_snap.seq.store(s + 2ull, std::memory_order_release);
}

} // namespace

/// Reads the local PlayerIns primary `SprjFD4ModelDispEntity*` (`PlayerIns +0x48 -> +0x18`),
/// all 24 equipped weapon/attire `SprjFD4ModelDispEntity*` slots (`PlayerIns +0x4D0`
/// `EquipModelHolder` -> `+0x08` primary and `+0x28..+0xE0` 24 slots, verified at `0x18f87ba..0x18f886b`),
/// and every attached `GXModelIns*` (`+0x10` + `DispEntity +0x88` circular list) for Enhanced
/// Hand Lantern self-shadow exclusion AND Hardware RT `RtInstanceMask::Player` tagging (#33).
void ReadLocalPlayerModelEntitiesForHooks(LocalPlayerModelEntities& out) noexcept {
    out = {};
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    constexpr u64 kPlayerEquipHolderOff = 0x04D0ull;
    constexpr std::size_t kPlayerEquipSlotCount = 24u;
    constexpr u64 kVtblSprjModelDispEntity = 0x053a0820ull;
    constexpr u64 kVtblGxModelIns = 0x053a2ac0ull;
    const u64 disp_vtbl = ImageBase + kVtblSprjModelDispEntity;
    const u64 gx_model_vtbl = ImageBase + kVtblGxModelIns;

    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return;
    }
    const u64 player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    if (!IsReadableGuestRange(player, 0x4D8u)) {
        return;
    }

    auto add_model_ins = [&](u64 mi) noexcept {
        if (mi < 0x10000ull || out.model_ins_count >= out.gx_model_ins.size()) {
            return;
        }
        if (!IsReadableGuestRange(mi, 0x10u)) {
            return;
        }
        for (u32 i = 0u; i < out.model_ins_count; ++i) {
            if (out.gx_model_ins[i] == mi) {
                return;
            }
        }
        out.gx_model_ins[out.model_ins_count++] = mi;
    };

    auto walk_disp_models = [&](u64 disp_ent) noexcept {
        // SprjFD4ModelDispEntity +0x88: circular doubly-linked ModelIns list sentinel (node+0x10 = ModelIns*).
        if (!IsReadableGuestRange(disp_ent, 0xA0u)) {
            return;
        }
        const u64 sentinel = disp_ent + 0x88ull;
        u64 cur = *reinterpret_cast<const volatile u64*>(sentinel);
        for (u32 steps = 0u; steps < 16u && cur != 0ull && cur != sentinel; ++steps) {
            if (!IsReadableGuestRange(cur, 0x18u)) {
                break;
            }
            const u64 mi = *reinterpret_cast<const volatile u64*>(cur + 0x10ull);
            if (mi >= 0x10000ull && IsReadableGuestRange(mi, 0x10u)) {
                const u64 mv = *reinterpret_cast<const volatile u64*>(mi);
                if (mv == gx_model_vtbl) {
                    add_model_ins(mi);
                }
            }
            cur = *reinterpret_cast<const volatile u64*>(cur);
        }
    };

    auto add_chr_model = [&](u64 chr_model, bool is_primary) noexcept {
        if (chr_model < 0x10000ull || !IsReadableGuestRange(chr_model, 0x20u)) {
            return;
        }
        // ChrModelIns +0x10 -> GXFlverModel* / GXModelIns*
        const u64 flver = *reinterpret_cast<const volatile u64*>(chr_model + 0x10u);
        if (flver >= 0x10000ull && IsReadableGuestRange(flver, 0x10u)) {
            const u64 fv = *reinterpret_cast<const volatile u64*>(flver);
            if (fv == gx_model_vtbl) {
                add_model_ins(flver);
            }
        }
        // ChrModelIns +0x18 -> SprjFD4ModelDispEntity* (vtable 0x053a0820)
        const u64 disp_ent = *reinterpret_cast<const volatile u64*>(chr_model + 0x18u);
        if (!IsReadableGuestRange(disp_ent, 0x220u)) {
            return;
        }
        if (*reinterpret_cast<const volatile u64*>(disp_ent) != disp_vtbl) {
            return;
        }
        walk_disp_models(disp_ent);
        if (is_primary && out.primary_disp_entity == 0ull) {
            out.primary_disp_entity = disp_ent;
            return;
        }
        if (disp_ent == out.primary_disp_entity) {
            return;
        }
        for (u32 i = 0u; i < out.extra_disp_count; ++i) {
            if (out.extra_disp_entities[i] == disp_ent) {
                return;
            }
        }
        if (out.extra_disp_count < out.extra_disp_entities.size()) {
            out.extra_disp_entities[out.extra_disp_count++] = disp_ent;
        }
    };

    const u64 primary_model = *reinterpret_cast<const volatile u64*>(player + 0x48u);
    add_chr_model(primary_model, /*is_primary=*/true);

    const u64 equip_holder = *reinterpret_cast<const volatile u64*>(player + kPlayerEquipHolderOff);
    if (equip_holder >= 0x10000ull && IsReadableGuestRange(equip_holder, 0xE8u)) {
        const u64 holder_primary = *reinterpret_cast<const volatile u64*>(equip_holder + 0x08u);
        add_chr_model(holder_primary, /*is_primary=*/out.primary_disp_entity == 0ull);
        for (std::size_t slot = 0u; slot < kPlayerEquipSlotCount; ++slot) {
            const u64 slot_model =
                *reinterpret_cast<const volatile u64*>(equip_holder + 0x28u + slot * sizeof(u64));
            add_chr_model(slot_model, /*is_primary=*/false);
        }
    }
}

void RefreshLocalPlayerModelEntitiesForHooks() noexcept {
    LocalPlayerModelEntities models{};
    ReadLocalPlayerModelEntitiesForHooks(models);
    PublishLocalPlayerModelInsCache(models.gx_model_ins.data(), models.model_ins_count);
    static const bool autobench_diag = (std::getenv("BB_AUTOBENCH_CMD") != nullptr);
    static u32 s_last_logged_sig = 0u;
    if (autobench_diag && models.model_ins_count > 0u) {
        const u32 sig = (models.extra_disp_count << 16u) | models.model_ins_count;
        if (sig != s_last_logged_sig) {
            s_last_logged_sig = sig;
            std::fprintf(stderr,
                         "[PlayerMaskDiag] primary_disp=0x%llx extra_disp=%u gx_model_ins=%u\n",
                         static_cast<unsigned long long>(models.primary_disp_entity),
                         models.extra_disp_count, models.model_ins_count);
        }
    }
}

u64 ReadLocalPlayerDispEntityForHooks() noexcept {
    LocalPlayerModelEntities models{};
    ReadLocalPlayerModelEntitiesForHooks(models);
    PublishLocalPlayerModelInsCache(models.gx_model_ins.data(), models.model_ins_count);
    return models.primary_disp_entity;
}

/// Collects nearby live, enabled, non-boss humanoid ChrIns instances from WorldChrMan (0x0553E878)
/// within `kNpcLanternMaxPlayerDistM` (~30 m) of `ref_pos` so waist-mounted NPC Hand Lanterns
/// (e.g. Simon the Harrowed) can exclude self-shadowing from their own lantern cubemap.
size_t CollectNearbyHumanoidNpcsForHooks(const float ref_pos[3],
                                         NearbyNpcLanternCandidate* out,
                                         size_t cap) noexcept {
    if (!ref_pos || !out || cap == 0u) {
        return 0u;
    }
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    constexpr u64 kEnemyInsVtable = 0x0538EBC0ull;
    constexpr u64 kVtblSprjModelDispEntity = 0x053a0820ull;
    constexpr float kMaxDistSq =
        BbDynShadow::kNpcLanternMaxPlayerDistM * BbDynShadow::kNpcLanternMaxPlayerDistM;

    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return 0u;
    }
    const u64 local_player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    const std::int32_t block_count =
        *reinterpret_cast<const volatile std::int32_t*>(chr_man + 0x20u);
    const u64 blocks = *reinterpret_cast<const volatile u64*>(chr_man + 0x28u);
    if (block_count <= 0 || block_count > 256 || !IsReadableGuestRange(blocks, 0x160u)) {
        return 0u;
    }

    const u64 enemy_vtbl = ImageBase + kEnemyInsVtable;
    const u64 disp_vtbl = ImageBase + kVtblSprjModelDispEntity;
    size_t count = 0u;

    for (std::int32_t b = 0; b < block_count && count < cap; ++b) {
        const u64 block = blocks + static_cast<u64>(b) * 0x160u;
        if (!IsReadableGuestRange(block, 0xC8u)) {
            continue;
        }
        const std::int32_t chr_count =
            *reinterpret_cast<const volatile std::int32_t*>(block + 0xB8u);
        const u64 entries = *reinterpret_cast<const volatile u64*>(block + 0xC0u);
        if (chr_count <= 0 || chr_count > 16384 || !IsReadableGuestRange(entries, 0x38u)) {
            continue;
        }
        for (std::int32_t i = 0; i < chr_count && count < cap; ++i) {
            const u64 slot_addr = entries + static_cast<u64>(i) * 0x38u;
            if (!IsReadableGuestRange(slot_addr, 8u)) {
                break;
            }
            const u64 chr = *reinterpret_cast<const volatile u64*>(slot_addr);
            if (chr == 0ull || chr == local_player || !IsReadableGuestRange(chr, 0x3D0u)) {
                continue;
            }
            // Skip EMEVD-disabled characters.
            const u64 entry_ptr = *reinterpret_cast<const volatile u64*>(chr + 0x18u);
            if (!IsReadableGuestRange(entry_ptr, 0x24u)) {
                continue;
            }
            const u8 entry_flags = *reinterpret_cast<const volatile u8*>(entry_ptr + 0x20u);
            if ((entry_flags & 0x01u) != 0u) {
                continue;
            }
            // Skip bosses (EnemyIns npc_type == 1).
            const u64 chr_vtbl = *reinterpret_cast<const volatile u64*>(chr);
            if (chr_vtbl == enemy_vtbl) {
                const u64 npc_holder = *reinterpret_cast<const volatile u64*>(chr + 0x3C8u);
                if (IsReadableGuestRange(npc_holder, 0x10u)) {
                    const u64 npc_param =
                        *reinterpret_cast<const volatile u64*>(npc_holder + 0x08u);
                    if (IsReadableGuestRange(npc_param, 0x130u)) {
                        const u8 npc_type =
                            *reinterpret_cast<const volatile u8*>(npc_param + 0x12Eu);
                        if (npc_type == 1u) {
                            continue;
                        }
                    }
                }
            }
            // Verify alive (hp > 0) and read world position from physics module.
            const u64 modules = *reinterpret_cast<const volatile u64*>(chr + 0x3B0u);
            if (!IsReadableGuestRange(modules, 0x70u)) {
                continue;
            }
            const u64 chr_data = *reinterpret_cast<const volatile u64*>(modules + 0x20u);
            if (!IsReadableGuestRange(chr_data, 0x100u)) {
                continue;
            }
            const std::int32_t hp =
                *reinterpret_cast<const volatile std::int32_t*>(chr_data + 0xF8u);
            if (hp <= 0) {
                continue;
            }
            const u64 physics = *reinterpret_cast<const volatile u64*>(modules + 0x68u);
            if (!IsReadableGuestRange(physics, 0x1ECu)) {
                continue;
            }
            const float x = *reinterpret_cast<const volatile float*>(physics + 0x1E0u);
            const float y = *reinterpret_cast<const volatile float*>(physics + 0x1E4u);
            const float z = *reinterpret_cast<const volatile float*>(physics + 0x1E8u);
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
                continue;
            }
            const float dx = x - ref_pos[0];
            const float dy = y - ref_pos[1];
            const float dz = z - ref_pos[2];
            if ((dx * dx + dy * dy + dz * dz) > kMaxDistSq) {
                continue;
            }
            // Resolve SprjFD4ModelDispEntity* (+0x48 -> +0x18, vtable 0x053a0820).
            u64 disp_ent = 0ull;
            const u64 model_holder = *reinterpret_cast<const volatile u64*>(chr + 0x48u);
            if (IsReadableGuestRange(model_holder, 0x20u)) {
                const u64 cand_disp = *reinterpret_cast<const volatile u64*>(model_holder + 0x18u);
                if (IsReadableGuestRange(cand_disp, 0x220u) &&
                    *reinterpret_cast<const volatile u64*>(cand_disp) == disp_vtbl) {
                    disp_ent = cand_disp;
                }
            }
            NearbyNpcLanternCandidate& dst = out[count++];
            dst.chr_pos[0] = x;
            dst.chr_pos[1] = y;
            dst.chr_pos[2] = z;
            dst.disp_entity = disp_ent;
        }
    }
    return count;
}

// Exact camera angle snap armed by offline Coordinate Teleport (`Insert -> Travel`).
// Consumed inside `ChrExFollowCam::Update` at 0x143ce67 (zero overhead when `g_cam_snap_frames == 0`).
std::atomic<int> g_cam_snap_frames{0};
std::atomic<u64> g_cam_snap_deadline_ms{0};
std::atomic<float> g_cam_snap_yaw_rad{0.0f};
std::atomic<float> g_cam_snap_pitch_rad{0.0f};
std::atomic<int> g_pivot_snap_frames{0};
std::atomic<u64> g_pivot_snap_deadline_ms{0};

void PS4_SYSV_ABI CameraAngleSnapHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    const int rem = g_cam_snap_frames.load(std::memory_order_acquire);
    if (rem <= 0 || !r || r->r13 < 0x10000ull || r->rbp < 0x10000ull) {
        return;
    }
    if (!IsReadableGuestRange(r->r13, 0x200u)) {
        return;
    }
    float yaw = g_cam_snap_yaw_rad.load(std::memory_order_relaxed);
    float pitch = g_cam_snap_pitch_rad.load(std::memory_order_relaxed);
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) {
        g_cam_snap_frames.store(0, std::memory_order_release);
        return;
    }
    constexpr float kTwoPi = 6.28318530717958647692f;
    yaw = std::remainder(yaw, kTwoPi);
    float min_pitch = -1.45f;
    float max_pitch = 1.45f;
    std::memcpy(&max_pitch, reinterpret_cast<const void*>(r->r13 + 0x1ecull), sizeof(max_pitch));
    std::memcpy(&min_pitch, reinterpret_cast<const void*>(r->r13 + 0x1f0ull), sizeof(min_pitch));
    if (!std::isfinite(min_pitch) || !std::isfinite(max_pitch) || min_pitch >= max_pitch) {
        min_pitch = -1.45f;
        max_pitch = 1.45f;
    }
    pitch = std::clamp(pitch, min_pitch, max_pitch);

    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(r->r13);
    cam->angle_pitch = pitch;
    cam->angle_yaw = yaw;
    std::memcpy(reinterpret_cast<void*>(r->r13 + 0x150ull), &pitch, sizeof(pitch));
    cam->rigidity_blend = 1.0f;
    cam->has_manual_look = 1u;
    const float zero_f = 0.0f;
    std::memcpy(reinterpret_cast<void*>(r->r13 + 0x154ull), &zero_f, sizeof(zero_f));
    const u32 manual_flag = 1u;
    std::memcpy(reinterpret_cast<void*>(r->rbp - 0x3c4ull), &manual_flag, sizeof(manual_flag));
    // Also update xmm0 lane 0 so the very next instruction `0x143ce71: vmovss [r13+0x150], xmm0`
    // stores the snapped pitch into rest_pitch rather than the pre-snap angle.
    std::memcpy(const_cast<Core::GuestRegisterSnapshot*>(r)->ymm[0].data(), &pitch, sizeof(pitch));

    g_loc_cam_pitch_deg.store(pitch * BbCameraFollow::kRadToDeg, std::memory_order_relaxed);
    g_loc_cam_yaw_deg.store(yaw * BbCameraFollow::kRadToDeg, std::memory_order_relaxed);
    g_loc_has_cam.store(true, std::memory_order_relaxed);

    int expected = rem;
    while (expected > 0 &&
           !g_cam_snap_frames.compare_exchange_weak(expected, expected - 1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
    }
}

bool InstallCameraAngleSnapHook() {
    // 0x143ce67: mov eax, [rbp-0x3c4]; test al, al (immediately after [r13+0x140]/[r13+0x144] write)
    constexpr std::array<u8, 8> code{0x8b, 0x85, 0x3c, 0xfc, 0xff, 0xff, 0x84, 0xc0};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x143ce67ull), code, 0,
                                      CameraAngleSnapHook);
}

// Optional Built-in Patch: Incense Urns Fix (urn_incense_fix=1 / BB_URN_INCENSE_FIX=1, default OFF).

void PS4_SYSV_ABI CameraFollowPivotHook(u8* camera, const float* prev_pivot_rebased, float* xmm_area) {
    if (xmm_area) {
        BbCrashBlackBox::UpdatePlayerPosition(xmm_area[0], xmm_area[1], xmm_area[2]);
        // Moonside Lake (m32_00_00_00 = 0x20000000) sits at Y = -219.4 m (Upper Byrgenwerth >= +4.7 m).
        // Short-circuit on Y >= -120 m so 99.9% of the game incurs zero pointer reads.
        const bool in_moonside =
            (xmm_area[1] < -120.0f) && (ReadCurrentPackedMapForHooks() == 0x20000000u);
        g_in_moonside_lake.store(in_moonside, std::memory_order_relaxed);
        static u32 loc_tick_div = 0;
        if ((loc_tick_div++ & 15u) == 0u ||
            g_loc_packed_map.load(std::memory_order_relaxed) == 0u) {
            const u32 packed = ReadCurrentPackedMapForHooks();
            g_loc_packed_map.store(packed, std::memory_order_relaxed);
            float px = 0.0f, py = 0.0f, pz = 0.0f, rot_deg = 0.0f;
            bool has_rot = false;
            if (packed != 0u && ReadLocalPlayerPhysicsPosForHooks(px, py, pz, &rot_deg, &has_rot)) {
                g_loc_px.store(px, std::memory_order_relaxed);
                g_loc_py.store(py, std::memory_order_relaxed);
                g_loc_pz.store(pz, std::memory_order_relaxed);
                g_loc_has_pos.store(true, std::memory_order_relaxed);
                if (has_rot) {
                    g_loc_char_rot_deg.store(rot_deg, std::memory_order_relaxed);
                }
                g_loc_has_rot.store(has_rot, std::memory_order_relaxed);
            } else {
                g_loc_has_pos.store(false, std::memory_order_relaxed);
                g_loc_has_rot.store(false, std::memory_order_relaxed);
            }
            if (camera && IsReadableGuestRange(reinterpret_cast<u64>(camera), 0x148u)) {
                const auto* cam_layout =
                    reinterpret_cast<const BbCameraFollow::ChrExFollowCamLayout*>(camera);
                const float pitch_rad = cam_layout->angle_pitch;
                const float yaw_rad = cam_layout->angle_yaw;
                if (std::isfinite(pitch_rad) && std::isfinite(yaw_rad)) {
                    constexpr float kRadToDeg = 57.2957795f;
                    g_loc_cam_pitch_deg.store(pitch_rad * kRadToDeg, std::memory_order_relaxed);
                    g_loc_cam_yaw_deg.store(yaw_rad * kRadToDeg, std::memory_order_relaxed);
                    g_loc_has_cam.store(true, std::memory_order_relaxed);
                } else {
                    g_loc_has_cam.store(false, std::memory_order_relaxed);
                }
            } else {
                g_loc_has_cam.store(false, std::memory_order_relaxed);
            }
            g_loc_last_ms.store(SteadyNowMsLoc(), std::memory_order_relaxed);
        }
        // Keep live camera yaw/pitch fresh every frame (2 L1-hot float reads) so Copy/Use in
        // `Insert -> Travel` always captures the exact frame angle with zero 16-frame staleness.
        // Note: NEVER set `cam_layout->reset_cut_flag = 1` here — that forces Bloodborne's
        // camera-cut reset branch at 0x143bcd0 which skips 0x143cde0 (mouse look) and 0x143ce67!
        if (g_cam_snap_frames.load(std::memory_order_acquire) > 0 &&
            SteadyNowMsLoc() > g_cam_snap_deadline_ms.load(std::memory_order_relaxed)) {
            g_cam_snap_frames.store(0, std::memory_order_release);
        }
        bool force_snap_pivot = false;
        int piv_rem = g_pivot_snap_frames.load(std::memory_order_acquire);
        if (piv_rem > 0) {
            if (SteadyNowMsLoc() > g_pivot_snap_deadline_ms.load(std::memory_order_relaxed)) {
                g_pivot_snap_frames.store(0, std::memory_order_release);
            } else {
                force_snap_pivot = true;
                while (piv_rem > 0 &&
                       !g_pivot_snap_frames.compare_exchange_weak(
                           piv_rem, piv_rem - 1, std::memory_order_acq_rel,
                           std::memory_order_relaxed)) {
                }
            }
        }
        if (camera && IsReadableGuestRange(reinterpret_cast<u64>(camera), 0x148u)) {
            const auto* cam_layout =
                reinterpret_cast<const BbCameraFollow::ChrExFollowCamLayout*>(camera);
            const float pitch_rad = cam_layout->angle_pitch;
            const float yaw_rad = cam_layout->angle_yaw;
            if (std::isfinite(pitch_rad) && std::isfinite(yaw_rad)) {
                g_loc_cam_pitch_deg.store(pitch_rad * BbCameraFollow::kRadToDeg,
                                          std::memory_order_relaxed);
                g_loc_cam_yaw_deg.store(yaw_rad * BbCameraFollow::kRadToDeg,
                                        std::memory_order_relaxed);
                g_loc_has_cam.store(true, std::memory_order_relaxed);
            }
        }
        const float ladder_vis_off_y = g_ladder_smoother.CurrentOffsetY();
        if (ladder_vis_off_y != 0.0f) {
            xmm_area[1] += ladder_vis_off_y;
        }
        const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
        g_cam_follow_state.ComputePivot(camera, prev_pivot_rebased, xmm_area, mode,
                                        force_snap_pivot);
        return;
    }
    const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
    g_cam_follow_state.ComputePivot(camera, prev_pivot_rebased, xmm_area, mode, false);
}


void PS4_SYSV_ABI CameraDistanceTargetHook(u8* raw_cam, float* xmm_area) {
    if (!raw_cam || !xmm_area) {
        return;
    }
    const int dist_pct = BbSettings::Get().camera_distance.load(std::memory_order_relaxed);
    if (dist_pct == BbSettings::Values::CameraDistanceDefault) {
        return;
    }
    const float target_dist = BbCameraFollow::ComputeTargetDistance(xmm_area[4], dist_pct);
    xmm_area[4] = target_dist;
    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(raw_cam);
    if (cam->reset_cut_flag != 0) {
        cam->arm_length_target = target_dist;
        cam->arm_length_cur = target_dist;
    }
}

void PS4_SYSV_ABI CameraFovTargetHook(u8* raw_cam, float* xmm_area) {
    if (!raw_cam || !xmm_area) {
        return;
    }
    const int fov_deg = BbSettings::Get().camera_fov.load(std::memory_order_relaxed);
    if (fov_deg == BbCameraFollow::kDefaultFovDeg) {
        return;
    }
    const float target_fov_rad = BbCameraFollow::ComputeTargetFovRad(xmm_area[4], fov_deg);
    xmm_area[4] = target_fov_rad;
    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(raw_cam);
    if (cam->reset_cut_flag != 0) {
        cam->fov_rad = target_fov_rad;
    }
}

bool InstallCameraFovAndDistanceHooks() {
    const u64 dist_addr = ImageBase + CameraDistTargetSite;
    const u64 fov_addr = ImageBase + CameraFovTargetSite;
    if (std::memcmp(reinterpret_cast<const void*>(dist_addr), CameraDistTargetCode,
                    sizeof(CameraDistTargetCode)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(fov_addr), CameraFovTargetCode,
                    sizeof(CameraFovTargetCode)) != 0) {
        return false;
    }

    // 1. Live LockCamParam target arm distance hook at 0x143ae6c (before blend into +0x188).
    Emitter e_dist;
    e_dist.SaveVolatile();
    e_dist.SaveXmm();
    e_dist.Bytes({0x4c, 0x89, 0xef}); // mov rdi, r13 (ChrExFollowCam*)
    e_dist.Bytes({0x48, 0x89, 0xe6}); // mov rsi, rsp (SaveXmm area: [4] = xmm1.x)
    e_dist.CallAbs(reinterpret_cast<const void*>(&CameraDistanceTargetHook));
    e_dist.RestoreXmm();
    e_dist.RestoreVolatile();
    for (const u8 b : CameraDistTargetCode) {
        e_dist.Bytes({b});
    }
    e_dist.JmpAbs(dist_addr + sizeof(CameraDistTargetCode));

    // 2. Live LockCamParam target vertical FOV hook at 0x143af5e (after [38,48] clamp, before blend into +0x50).
    Emitter e_fov;
    e_fov.SaveVolatile();
    e_fov.SaveXmm();
    e_fov.Bytes({0x4c, 0x89, 0xef}); // mov rdi, r13 (ChrExFollowCam*)
    e_fov.Bytes({0x48, 0x89, 0xe6}); // mov rsi, rsp (SaveXmm area: [4] = xmm1.x)
    e_fov.CallAbs(reinterpret_cast<const void*>(&CameraFovTargetHook));
    e_fov.RestoreXmm();
    e_fov.RestoreVolatile();
    for (const u8 b : CameraFovTargetCode) {
        e_fov.Bytes({b});
    }
    e_fov.JmpAbs(fov_addr + sizeof(CameraFovTargetCode));

    const u64 dist_stub = PlaceStub(e_dist);
    const u64 fov_stub = PlaceStub(e_fov);
    std::uint32_t dist_rel = 0;
    std::uint32_t fov_rel = 0;
    if (!dist_stub || !fov_stub ||
        !Rel32To(dist_addr + 5, dist_stub, dist_rel) ||
        !Rel32To(fov_addr + 5, fov_stub, fov_rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    {
        void* page = reinterpret_cast<void*>(dist_addr & ~u64(page_size - 1));
        const std::size_t span = (dist_addr + sizeof(CameraDistTargetCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(dist_addr)[0] = 0xcc;
        for (std::size_t i = 5; i < sizeof(CameraDistTargetCode); ++i) {
            reinterpret_cast<u8*>(dist_addr)[i] = 0x90;
        }
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(dist_addr, 0xe9, dist_rel);
    }
    {
        void* page = reinterpret_cast<void*>(fov_addr & ~u64(page_size - 1));
        const std::size_t span = (fov_addr + sizeof(CameraFovTargetCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(fov_addr)[0] = 0xcc;
        reinterpret_cast<u8*>(fov_addr)[5] = 0x90;
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(fov_addr, 0xe9, fov_rel);
    }
    return true;
}

bool InstallCameraFollowHooks() {
    if (const char* env = std::getenv("BB_CAMERA_FOLLOW_HOOK"); env && env[0] == '0') {
        return false;
    }
    const u64 entry_addr = ImageBase + CameraUpdate;
    const u64 pivot_addr = ImageBase + CameraPivotSite;
    if (std::memcmp(reinterpret_cast<const void*>(entry_addr), CameraUpdateCode, sizeof(CameraUpdateCode)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(pivot_addr), CameraPivotCode, sizeof(CameraPivotCode)) != 0) {
        return false;
    }

    // 1. Entry detour at 0x143ac60 (rdi = cam, rsi = chr, xmm0 = dt)
    Emitter e_entry;
    e_entry.SaveVolatile();
    e_entry.SaveXmm();
    e_entry.CallAbs(reinterpret_cast<const void*>(&CameraFollowEntryHook));
    e_entry.RestoreXmm();
    e_entry.RestoreVolatile();
    e_entry.Bytes({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}); // push rbp; mov rbp, rsp; push r15
    e_entry.JmpAbs(entry_addr + sizeof(CameraUpdateCode));

    // 2. Pivot smoothing detour at 0x143ba73 -> 0x143bab1 (62-byte block)
    Emitter e_pivot;
    e_pivot.SaveVolatile();
    e_pivot.SaveXmm();
    e_pivot.Bytes({0x4c, 0x89, 0xef});                         // mov rdi, r13 (cam)
    e_pivot.Bytes({0x48, 0x8d, 0xb5, 0xa0, 0xfd, 0xff, 0xff}); // lea rsi, [rbp - 0x260] (rebased prev pivot)
    e_pivot.Bytes({0x48, 0x89, 0xe2});                         // mov rdx, rsp (SaveXmm area: [0]=xmm0, [64]=xmm4)
    e_pivot.CallAbs(reinterpret_cast<const void*>(&CameraFollowPivotHook));
    e_pivot.RestoreXmm();
    e_pivot.RestoreVolatile();
    e_pivot.Bytes({0x41, 0x8a, 0x9d, 0x3c, 0x01, 0x00, 0x00}); // mov bl, byte [r13 + 0x13c] (live at 0x143bcd0)
    e_pivot.JmpAbs(ImageBase + CameraPivotResume);

    const u64 entry_stub = PlaceStub(e_entry);
    const u64 pivot_stub = PlaceStub(e_pivot);
    std::uint32_t entry_rel = 0;
    std::uint32_t pivot_rel = 0;
    if (!entry_stub || !pivot_stub ||
        !Rel32To(entry_addr + 5, entry_stub, entry_rel) ||
        !Rel32To(pivot_addr + 5, pivot_stub, pivot_rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    {
        void* page = reinterpret_cast<void*>(entry_addr & ~u64(page_size - 1));
        const std::size_t span = (entry_addr + sizeof(CameraUpdateCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(entry_addr)[0] = 0xcc;
        reinterpret_cast<u8*>(entry_addr)[5] = 0x90;
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(entry_addr, 0xe9, entry_rel);
    }
    {
        void* page = reinterpret_cast<void*>(pivot_addr & ~u64(page_size - 1));
        const std::size_t span = (pivot_addr + sizeof(CameraPivotCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(pivot_addr)[0] = 0xcc;
        for (std::size_t i = 5; i < sizeof(CameraPivotCode); ++i) {
            reinterpret_cast<u8*>(pivot_addr)[i] = 0x90;
        }
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(pivot_addr, 0xe9, pivot_rel);
    }
    return true;
}

bool InstallCameraProbe() {
    const u64 address = ImageBase + CameraUpdate;
    if (std::memcmp(reinterpret_cast<const void*>(address), CameraUpdateCode, sizeof(CameraUpdateCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.CallAbs(reinterpret_cast<const void*>(&CameraEntry)); // rdi: the camera, unchanged
    e.RestoreVolatile();
    e.Bytes({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57});         // the instructions the jump covers
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});         // jmp [rip]
    e.U64(address + sizeof(CameraUpdateCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}


std::size_t CameraParamStoreCount() noexcept {
    return CameraParamStores.size();
}

std::size_t MarkerSiteCount() noexcept {
    return MarkerSites.size();
}

} // namespace Detail

using namespace Detail;

bool FreeCameraActive() {
    const u64 manager = free_camera_manager.load(std::memory_order_relaxed);
    return manager != 0 && *reinterpret_cast<const volatile u8*>(manager + 0xc4) == 1;
}
bool InMoonsideLake() noexcept {
    return g_in_moonside_lake.load(std::memory_order_relaxed);
}

std::string FormatLocationLabel(std::uint32_t packed_map, bool has_pos, float px, float py,
                                float pz, bool in_moonside_lake) {
    if (packed_map == 0u) {
        return "Title / Menu";
    }
    const u32 area = (packed_map >> 24) & 0xFFu;
    const u32 block = (packed_map >> 16) & 0xFFu;
    const u32 map_key = packed_map & 0xFFFF0000u;
    char code[16]{};
    std::snprintf(code, sizeof(code), "m%02u_%02u", area, block);
    if (area == 29u) {
        return std::string("Chalice Dungeon [") + code + "]";
    }
    if (map_key == 0x20000000u && in_moonside_lake) {
        return std::string("Moonside Lake [") + code + "]";
    }

    struct AreaEntry {
        u32 key;
        const char* name;
    };
    static constexpr std::array<AreaEntry, 16> kAreas{{
        {0x15000000u, "Hunter's Dream"},
        {0x15010000u, "Abandoned Old Workshop"},
        {0x16000000u, "Hemwick Charnel Lane"},
        {0x17000000u, "Old Yharnam"},
        {0x18000000u, "Cathedral Ward"},
        {0x18010000u, "Central Yharnam"},
        {0x18020000u, "Upper Cathedral Ward"},
        {0x19000000u, "Forsaken Cainhurst Castle"},
        {0x1A000000u, "Nightmare of Mensis"},
        {0x1B000000u, "Forbidden Woods"},
        {0x1C000000u, "Yahar'gul, Unseen Village"},
        {0x20000000u, "Byrgenwerth"},
        {0x21000000u, "Nightmare Frontier"},
        {0x22000000u, "Hunter's Nightmare"},
        {0x23000000u, "Research Hall"},
        {0x24000000u, "Fishing Hamlet"},
    }};
    const char* area_name = nullptr;
    for (const auto& a : kAreas) {
        if (a.key == map_key) {
            area_name = a.name;
            break;
        }
    }
    if (!area_name) {
        return std::string(code);
    }

    // Nearest lamp/landmark sub-zone from verified v1.09 MSB coordinates (bloodborne_lamp_points.h).
    struct LampRef {
        u32 key;
        float x, y, z;
        const char* sub;
    };
    static constexpr std::array<LampRef, 44> kSubZones{{
        {0x16000000u, -172.0f, -22.05f, 485.5f, nullptr},
        {0x16000000u, -336.3f, 2.5f, 733.0f, "Witch's Abode"},
        {0x17000000u, 126.4f, -65.25f, 36.0f, nullptr},
        {0x17000000u, -139.98f, -126.75f, 57.36f, "Church of the Good Chalice"},
        {0x17000000u, 115.25f, -120.8f, -66.5f, "Graveyard of the Darkbeast"},
        {0x18000000u, 17.58f, -9.5f, 102.65f, nullptr},
        {0x18000000u, 67.85f, 35.71f, 339.75f, "Grand Cathedral"},
        {0x18010000u, -199.74f, -50.76f, 179.42f, "Iosefka's Clinic"},
        {0x18010000u, -195.6f, -40.53f, 220.33f, "Iosefka's Clinic"},
        {0x18010000u, -193.4f, -28.65f, 68.5f, nullptr},
        {0x18010000u, -124.8f, -26.88f, 64.3f, "Great Bridge"},
        {0x18010000u, -36.85f, -40.75f, 84.3f, "Tomb of Oedon"},
        {0x18020000u, -24.64f, 40.79f, 250.26f, nullptr},
        {0x18020000u, 45.28f, 51.39f, 300.37f, "Lumenflower Gardens"},
        {0x18020000u, 114.86f, 4.43f, 425.02f, "Altar of Despair"},
        {0x19000000u, -4.55f, 33.87f, -187.96f, nullptr},
        {0x19000000u, 47.83f, 111.87f, -350.42f, "Logarius' Seat"},
        {0x19000000u, 122.45f, 129.2f, -454.97f, "Vileblood Queen's Chamber"},
        {0x1A000000u, -56.79f, 974.05f, 18.92f, nullptr},
        {0x1A000000u, 84.58f, 986.69f, -0.37f, "Mergo's Loft: Base"},
        {0x1A000000u, 136.69f, 1061.26f, -14.86f, "Mergo's Loft: Middle"},
        {0x1A000000u, 140.72f, 1124.31f, -37.98f, "Wet Nurse's Lunarium"},
        {0x1B000000u, -190.12f, -76.30f, 252.22f, nullptr},
        {0x1B000000u, -334.92f, -186.54f, 479.0f, "Forbidden Grave"},
        {0x1C000000u, 257.4f, -51.41f, 69.9f, nullptr},
        {0x1C000000u, 260.44f, -88.04f, -55.59f, "Yahar'gul Chapel"},
        {0x1C000000u, 219.64f, -97.7f, -78.88f, "Hypogean Gaol"},
        {0x1C000000u, 418.8f, -123.66f, -253.4f, "Advent Plaza"},
        {0x20000000u, -400.47f, -180.84f, 414.6f, nullptr},
        {0x20000000u, -472.37f, -185.25f, 594.9f, "Lecture Building"},
        {0x20000000u, -444.22f, -177.25f, 514.19f, "Lecture Building 2F"},
        {0x20000000u, -508.98f, -271.24f, 371.03f, "Moonside Lake"},
        {0x21000000u, 0.35f, 1500.0f, 0.0f, nullptr},
        {0x21000000u, -104.65f, 1462.3f, -42.65f, "Amygdala's Chamber"},
        {0x22000000u, -481.68f, 1490.49f, -497.73f, nullptr},
        {0x22000000u, -434.08f, 1503.18f, -594.52f, "Nightmare Church"},
        {0x22000000u, -406.81f, 1503.79f, -743.0f, "Underground Corpse Pile"},
        {0x22000000u, -433.09f, 1535.71f, -261.57f, "Nightmare Grand Cathedral"},
        {0x23000000u, -318.67f, 1553.02f, -824.22f, nullptr},
        {0x23000000u, -432.15f, 1592.89f, -824.37f, "Lumenwood Garden"},
        {0x23000000u, -454.88f, 1595.57f, -824.44f, "Astral Clocktower"},
        {0x24000000u, -619.2f, 1594.66f, -817.2f, nullptr},
        {0x24000000u, -645.2f, 1614.6f, -867.2f, "Lighthouse Hut"},
        {0x24000000u, -695.2f, 1577.28f, -943.2f, "Coast"},
    }};

    const char* sub_name = nullptr;
    if (has_pos) {
        float best_d2 = 1e30f;
        for (const auto& r : kSubZones) {
            if (r.key != map_key) continue;
            const float dx = px - r.x;
            const float dy = (py - r.y) * 1.5f; // Weight vertical floor separation slightly higher.
            const float dz = pz - r.z;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best_d2) {
                best_d2 = d2;
                sub_name = r.sub;
            }
        }
    }

    if (sub_name) {
        // Standalone sub-areas (e.g. Lecture Building, Moonside Lake) don't need Byrgenwerth prefix.
        if (map_key == 0x20000000u) {
            return std::string(sub_name) + " [" + code + "]";
        }
        return std::string(area_name) + " - " + sub_name + " [" + code + "]";
    }
    return std::string(area_name) + " [" + code + "]";
}

std::string CurrentLocationLabel() {
    const u32 packed = g_loc_packed_map.load(std::memory_order_relaxed);
    const bool has_pos = g_loc_has_pos.load(std::memory_order_relaxed);
    const float px = g_loc_px.load(std::memory_order_relaxed);
    const float py = g_loc_py.load(std::memory_order_relaxed);
    const float pz = g_loc_pz.load(std::memory_order_relaxed);
    return FormatLocationLabel(packed, has_pos, px, py, pz, InMoonsideLake());
}

std::string CurrentLocationTelemetrySuffix() {
    if (g_loc_packed_map.load(std::memory_order_relaxed) == 0u) {
        return {};
    }
    const bool has_pos = g_loc_has_pos.load(std::memory_order_relaxed);
    const bool has_cam = g_loc_has_cam.load(std::memory_order_relaxed);
    const bool has_rot = g_loc_has_rot.load(std::memory_order_relaxed);
    if (!has_pos && !has_cam) {
        return {};
    }
    char buf[160]{};
    if (has_pos && has_cam && has_rot) {
        std::snprintf(buf, sizeof(buf),
                      " | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f, rot=%.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed),
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed),
                      g_loc_char_rot_deg.load(std::memory_order_relaxed));
    } else if (has_pos && has_cam) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed),
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed));
    } else if (has_pos) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.2f, %.2f, %.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed));
    } else {
        std::snprintf(buf, sizeof(buf), " | Cam=(yaw=%.2f, pitch=%+.2f)",
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed));
    }
    return buf;
}
std::uint64_t CameraState() {
    return camera_state.load(std::memory_order_relaxed);
}

bool HudEdgeAnchor() {
    return hud_anchor_on.load(std::memory_order_relaxed);
}

void HudEdgeShift(float& dx, float& dy) {
    if (!hud_anchor_on.load(std::memory_order_relaxed)) {
        dx = 0.0f;
        dy = 0.0f;
        return;
    }
    dx = hud_dx.load(std::memory_order_relaxed);
    dy = hud_dy.load(std::memory_order_relaxed);
}

void SetDisplayAspect(float aspect) {
    constexpr float game = 16.0f / 9.0f;
    const bool other = aspect > 0.5f && aspect < 8.0f && std::abs(aspect - game) > 0.001f;
    std::uint32_t bits = 0, fov = 0;
    float kx = 1.0f, ky = 1.0f; // the markers' scale: the UI is as high (wide) as the output
    if (other) {
        std::memcpy(&bits, &aspect, 4);
        if (aspect < game) {
            ky = game / aspect;
            std::memcpy(&fov, &ky, 4);
        } else {
            kx = aspect / game;
        }
    }
    camera_aspect_bits.store(bits, std::memory_order_relaxed);
    camera_fov_scale.bits.store(fov, std::memory_order_relaxed);
    // The HUD's groups: as far as the output's edge is from the 16:9 middle (the HUD's pixels).
    hud_dx.store(960.0f * (kx - 1.0f), std::memory_order_relaxed);
    hud_dy.store(540.0f * (ky - 1.0f), std::memory_order_relaxed);
    if (const char* env = std::getenv("BB_HUD_DX")) { // diagnostics: another shift
        hud_dx.store(std::strtof(env, nullptr), std::memory_order_relaxed);
        hud_dx_env_override.store(true, std::memory_order_relaxed);
    } else {
        hud_dx_env_override.store(false, std::memory_order_relaxed);
    }
    gfx_pixel_aspect.store(other ? aspect / game : 1.0f, std::memory_order_relaxed);
    marker_kx.store(kx, std::memory_order_relaxed);
    marker_ky.store(ky, std::memory_order_relaxed);
    UpdateMarkerScales();
    std::printf("Display: aspect ratio %.3f (%s): camera %s, HUD markers at %d places\n", double(aspect),
                other ? (aspect > game ? "wider than 16:9" : "taller than 16:9") : "the game's",
                other ? (aspect > game ? "sees more to the sides" : "sees more above and below")
                      : "as the game has it",
                marker_sites.load(std::memory_order_relaxed));
}

bool CameraLookAvailable() {
    return look_installed.load(std::memory_order_acquire);
}

bool CameraLookAdd(float pitch, float yaw) {
    if (!CameraLookAvailable()) {
        return false;
    }
    // Whether the camera takes the turns: a turn it has not taken for 100 ms (lock-on, menus,
    // cutscenes: its normal update does not run) means not, until it takes one again. Meanwhile
    // the caller drives the stick (lock-on switches targets with the stick) and the turn waiting
    // here is replaced rather than applied all at once later.
    static std::atomic<bool> active{true}, stored{false};
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    u64 old = look_delta.load(std::memory_order_acquire);
    if (stored.load(std::memory_order_relaxed)) {
        if (old == 0) {
            active.store(true, std::memory_order_relaxed);
        } else if (now - look_since_ms.load(std::memory_order_relaxed) > 100) {
            active.store(false, std::memory_order_relaxed);
        }
    }
    const bool taking = active.load(std::memory_order_relaxed);
    if (pitch == 0.0f && yaw == 0.0f) {
        return taking;
    }
    for (;;) {
        float p = 0.0f, y = 0.0f;
        if (old != 0 && taking) {
            const std::uint32_t lo = std::uint32_t(old), hi = std::uint32_t(old >> 32);
            std::memcpy(&p, &lo, 4);
            std::memcpy(&y, &hi, 4);
        }
        p += pitch;
        y += yaw;
        std::uint32_t lo, hi;
        std::memcpy(&lo, &p, 4);
        std::memcpy(&hi, &y, 4);
        const u64 next = u64(lo) | (u64(hi) << 32);
        if (look_delta.compare_exchange_weak(old, next, std::memory_order_acq_rel)) {
            if (old == 0 || !taking) {
                look_since_ms.store(now, std::memory_order_relaxed);
            }
            stored.store(true, std::memory_order_relaxed);
            return taking;
        }
    }
}

bool GetCurrentCameraAnglesDeg(float& out_yaw_deg, float& out_pitch_deg) noexcept {
    if (!g_loc_has_cam.load(std::memory_order_relaxed)) {
        return false;
    }
    const float y = g_loc_cam_yaw_deg.load(std::memory_order_relaxed);
    const float p = g_loc_cam_pitch_deg.load(std::memory_order_relaxed);
    if (!std::isfinite(y) || !std::isfinite(p)) {
        return false;
    }
    out_yaw_deg = y;
    out_pitch_deg = p;
    return true;
}


void SnapCameraPivot() noexcept {
    g_pivot_snap_deadline_ms.store(SteadyNowMsLoc() + 500ull, std::memory_order_relaxed);
    g_pivot_snap_frames.store(4, std::memory_order_release);
}

void SnapCameraAnglesDeg(float yaw_deg, float pitch_deg) noexcept {
    if (!std::isfinite(yaw_deg) || !std::isfinite(pitch_deg)) {
        return;
    }
    const float wrapped_yaw = std::remainder(yaw_deg, 360.0f);
    const float clamped_pitch = std::clamp(pitch_deg, -89.0f, 89.0f);
    g_cam_snap_yaw_rad.store(wrapped_yaw * BbCameraFollow::kDegToRad, std::memory_order_relaxed);
    g_cam_snap_pitch_rad.store(clamped_pitch * BbCameraFollow::kDegToRad,
                               std::memory_order_relaxed);
    const u64 deadline = SteadyNowMsLoc() + 500ull;
    g_cam_snap_deadline_ms.store(deadline, std::memory_order_relaxed);
    g_pivot_snap_deadline_ms.store(deadline, std::memory_order_relaxed);
    // Hold for 4 follow-camera updates so teleport pivot/eye settle cleanly on exact angles.
    g_pivot_snap_frames.store(4, std::memory_order_release);
    g_cam_snap_frames.store(4, std::memory_order_release);
}

bool IsLocalPlayerModelIns(std::uint64_t gx_model_ins_addr) noexcept {
    if (gx_model_ins_addr < 0x10000ull) {
        return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        const u64 s0 = Detail::g_player_model_ins_snap.seq.load(std::memory_order_acquire);
        if (s0 == 0ull || (s0 & 1ull) != 0ull) {
            continue;
        }
        const u32 n = Detail::g_player_model_ins_snap.count;
        const u32 clamped = (n <= 32u) ? n : 32u;
        bool matched = false;
        for (u32 i = 0u; i < clamped; ++i) {
            if (Detail::g_player_model_ins_snap.addrs[i] == gx_model_ins_addr) {
                matched = true;
                break;
            }
        }
        const u64 s1 = Detail::g_player_model_ins_snap.seq.load(std::memory_order_acquire);
        if (s0 == s1) {
            return matched;
        }
    }
    return false;
}

void PublishRtPlayerHandLanternPos(bool active, const float pos[3]) noexcept {
    const u64 s = Detail::g_rt_hand_lantern_snap.seq.load(std::memory_order_relaxed);
    Detail::g_rt_hand_lantern_snap.seq.store(s + 1ull, std::memory_order_release);
    Detail::g_rt_hand_lantern_snap.active = active && (pos != nullptr);
    if (Detail::g_rt_hand_lantern_snap.active) {
        Detail::g_rt_hand_lantern_snap.pos[0] = pos[0];
        Detail::g_rt_hand_lantern_snap.pos[1] = pos[1];
        Detail::g_rt_hand_lantern_snap.pos[2] = pos[2];
    } else {
        Detail::g_rt_hand_lantern_snap.pos[0] = 0.0f;
        Detail::g_rt_hand_lantern_snap.pos[1] = 0.0f;
        Detail::g_rt_hand_lantern_snap.pos[2] = 0.0f;
    }
    Detail::g_rt_hand_lantern_snap.seq.store(s + 2ull, std::memory_order_release);
}

bool GetRtPlayerHandLanternPos(float out_pos[3]) noexcept {
    if (!out_pos) {
        return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        const u64 s0 = Detail::g_rt_hand_lantern_snap.seq.load(std::memory_order_acquire);
        if (s0 == 0ull || (s0 & 1ull) != 0ull) {
            continue;
        }
        const bool active = Detail::g_rt_hand_lantern_snap.active;
        const float px = Detail::g_rt_hand_lantern_snap.pos[0];
        const float py = Detail::g_rt_hand_lantern_snap.pos[1];
        const float pz = Detail::g_rt_hand_lantern_snap.pos[2];
        const u64 s1 = Detail::g_rt_hand_lantern_snap.seq.load(std::memory_order_acquire);
        if (s0 == s1) {
            if (active) {
                out_pos[0] = px;
                out_pos[1] = py;
                out_pos[2] = pz;
            }
            return active;
        }
    }
    return false;
}

} // namespace BbGuestHooks
