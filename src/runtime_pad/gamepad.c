// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* runtime_pad.c part: which SDL gamepad drives the game (BB_GAMEPAD), the test virtual pad; the guest libc heap report.
 * #included by runtime_pad.c in order (one translation unit: it shares that file's
 * statics); not compiled on its own. */

/* BB_GAMEPAD (the launcher's controller choice): its SDL GUID, or part of its name. Issue #15:
 * wheels and other controllers connected for good came first. */
#include "../../gpu/shim/bb_env.h"
static const char *preferred_gamepad(void) {
    static const char *want; static int read;
    if (!read) { want=bb_env("BB_GAMEPAD"); if (want && !*want) want=NULL; read=1; }
    return want;
}
static int is_preferred(SDL_JoystickID id, const char *want) {
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id),guid,sizeof guid);
    const char *name=SDL_GetGamepadNameForID(id);
    return !strcasecmp(guid,want) || (name && strcasestr(name,want));
}
/* BB_TEST_VPAD=1 (tests): a virtual gamepad without a touch surface (an Xbox-like pad) whose
 * buttons the pad file presses ("vpad:back"), so scripted runs go through the real gamepad path
 * (bindings, Back as the touchpad). BB_GAMEPAD=bbport picks it. */
static SDL_Joystick *test_vpad;
static void test_vpad_attach(void) {
    static int done;
    if (done) return;
    done=1;
    const char *env=bb_env("BB_TEST_VPAD");
    if (!env || env[0]!='1') return;
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_MISC1;
    desc.name="bbport test pad";
    const SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    test_vpad=id ? SDL_OpenJoystick(id) : NULL;
    printf("Runtime: test gamepad %s\n",test_vpad ? "attached" : SDL_GetError());
}
/* Multi-gamepad auto-follow (BB_PAD_FOLLOW=1 default, when BB_GAMEPAD does not pin a specific
 * controller): every connected SDL gamepad is kept open and the game automatically follows
 * whichever receives a button press or stick/trigger edge push (hysteresis: >20000 out, <8000 in,
 * so a silent virtual "Xbox 360 Controller" left by DS4Windows/ViGEm/Steam in slot 0 never steals
 * input from the real pad). When both the active pad and another fire at once (e.g. Steam virtual
 * pad mirroring the real pad), the currently active pad stays. Called under lock. */
#define PAD_SLOTS 8
typedef struct { SDL_Gamepad *pad; SDL_JoystickID id; uint64_t held; uint32_t pushed; } PadSlot;
static PadSlot pad_slots[PAD_SLOTS];
static int pad_slot_count, pad_follow=-1;

static uint64_t pad_slot_state(SDL_Gamepad *p, uint32_t was_pushed, uint32_t *pushed) {
    uint64_t held=0;
    for (int b=0; b<SDL_GAMEPAD_BUTTON_COUNT && b<64; ++b)
        if (SDL_GetGamepadButton(p,(SDL_GamepadButton)b)) held|=1ull<<b;
    uint32_t out=0;
    for (int a=0; a<SDL_GAMEPAD_AXIS_COUNT && a<32; ++a) {
        int v=SDL_GetGamepadAxis(p,(SDL_GamepadAxis)a);
        if (v<0) v=-v;
        if (v>20000 || (v>8000 && ((was_pushed>>a)&1u))) out|=1u<<a;
    }
    *pushed=out;
    return held;
}

static void pad_close_slots(void) {
    int closed_active=0;
    for (int i=0; i<pad_slot_count; ++i) {
        if (pad_slots[i].pad==gamepad) closed_active=1;
        if (pad_slots[i].pad) SDL_CloseGamepad(pad_slots[i].pad);
    }
    pad_slot_count=0;
    if (gamepad && !closed_active) SDL_CloseGamepad(gamepad);
    gamepad=NULL;
}

static void pad_scan_slots(void) {
    for (int i=0; i<pad_slot_count;) {
        if (SDL_GamepadConnected(pad_slots[i].pad)) { ++i; continue; }
        if (pad_slots[i].pad==gamepad) gamepad=NULL;
        SDL_CloseGamepad(pad_slots[i].pad);
        pad_slots[i]=pad_slots[--pad_slot_count];
    }
    int count=0, added=0;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    for (int k=0; ids && k<count && pad_slot_count<PAD_SLOTS; ++k) {
        int known=0;
        for (int i=0; i<pad_slot_count && !known; ++i) known=(pad_slots[i].id==ids[k]);
        if (known) continue;
        SDL_Gamepad *p=SDL_OpenGamepad(ids[k]);
        if (!p) continue;
        PadSlot *s=&pad_slots[pad_slot_count++];
        s->pad=p; s->id=ids[k];
        s->held=pad_slot_state(p,0,&s->pushed); /* held at connection: not a press */
        added=1;
    }
    if (added && pad_slot_count>1) {
        /* Refresh baseline state of existing slots so already-held buttons/triggers on slot 0
         * do not look like fresh presses on the first frame after a second pad connects. */
        for (int i=0; i<pad_slot_count; ++i)
            pad_slots[i].held=pad_slot_state(pad_slots[i].pad,pad_slots[i].pushed,&pad_slots[i].pushed);
    }
    SDL_free(ids);
}

/* Event-driven hotplug wake so KB/M never polls SDL_GetGamepads every frame while newly
 * attached real or virtual gamepads are still picked up immediately on the next read. */
static int pad_hotplug_dirty;
static int pad_hotplug_watch_added;
static bool SDLCALL pad_hotplug_watch(void *userdata, SDL_Event *event) {
    (void)userdata;
    if (event && (event->type == SDL_EVENT_GAMEPAD_ADDED ||
                  event->type == SDL_EVENT_GAMEPAD_REMOVED ||
                  event->type == SDL_EVENT_JOYSTICK_ADDED ||
                  event->type == SDL_EVENT_JOYSTICK_REMOVED)) {
        __atomic_store_n(&pad_hotplug_dirty, 1, __ATOMIC_RELEASE);
    }
    return true;
}

/* The chosen gamepad (BB_GAMEPAD), or multi-gamepad auto-follow (BB_PAD_FOLLOW=1), else the first
 * connected gamepad; called under lock. */
static SDL_Gamepad *current_gamepad(uint64_t now) {
    static int on_preferred; static uint64_t last_scan;
    if (!sdl_ready) {
        if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
            SDL_SetHint("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1");
        }
        sdl_ready = SDL_WasInit(SDL_INIT_GAMEPAD) ? 1 : SDL_InitSubSystem(SDL_INIT_GAMEPAD) ? 1 : -1;
    }
    if (sdl_ready<0) return NULL;
    if (!pad_hotplug_watch_added) {
        pad_hotplug_watch_added=1;
        SDL_AddEventWatch(pad_hotplug_watch, NULL);
    }
    int hotplug=0;
    if (__atomic_load_n(&pad_hotplug_dirty, __ATOMIC_ACQUIRE))
        hotplug=__atomic_exchange_n(&pad_hotplug_dirty, 0, __ATOMIC_ACQ_REL);
    test_vpad_attach();
    if (pad_follow<0) { const char *e=bb_env("BB_PAD_FOLLOW"); pad_follow=!(e && e[0]=='0'); }
    const char *want=preferred_gamepad();

    if (!want && pad_follow) {
        const int disconnected = gamepad && !SDL_GamepadConnected(gamepad);
        if (hotplug || disconnected || last_scan == 0 || now - last_scan > 500000) {
            last_scan=now;
            pad_scan_slots();
            if (!gamepad && pad_slot_count>0) {
                gamepad=pad_slots[0].pad;
                cal_reset();
                ++connected_count;
                printf("Runtime: gamepad connected: %s\n",SDL_GetGamepadName(gamepad));
                if (pad_slot_count>1)
                    printf("Runtime: %d gamepads listed; following the one that receives input\n",pad_slot_count);
            }
        }
        if (pad_slot_count>1) {
            SDL_Gamepad *next=NULL;
            int current_pressed=0;
            for (int i=0; i<pad_slot_count; ++i) {
                PadSlot *s=&pad_slots[i];
                uint32_t pushed=0;
                const uint64_t held=pad_slot_state(s->pad,s->pushed,&pushed);
                const int pressed=(held & ~s->held) || (pushed & ~s->pushed);
                s->held=held; s->pushed=pushed;
                if (!pressed) continue;
                if (s->pad==gamepad) current_pressed=1;
                else if (!next) next=s->pad;
            }
            if (next && !current_pressed) {
                printf("Runtime: gamepad switched to %s (active input)\n",SDL_GetGamepadName(next));
                gamepad=next;
                cal_reset();
            }
        }
        return gamepad;
    }

    if (gamepad && !SDL_GamepadConnected(gamepad)) { SDL_CloseGamepad(gamepad); gamepad=NULL; last_scan=0; }
    if ((hotplug && (!gamepad || (want && !on_preferred))) ||
        (!gamepad && (last_scan == 0 || now - last_scan > 500000)) ||
        (want && !on_preferred && now - last_scan > 1000000)) {
        last_scan=now;
        int count=0, pick=-1;
        SDL_JoystickID *ids=SDL_GetGamepads(&count);
        for (int i=0; want && ids && i<count && pick<0; ++i) if (is_preferred(ids[i],want)) pick=i;
        if (pick<0 && !gamepad && ids && count>0) pick=0;
        if (pick>=0 && (!gamepad || SDL_GetGamepadID(gamepad)!=ids[pick])) {
            if (gamepad) SDL_CloseGamepad(gamepad);
            gamepad=SDL_OpenGamepad(ids[pick]);
            cal_reset(); /* a new pad has its own neutral */
            on_preferred=want && gamepad && is_preferred(ids[pick],want);
            if (gamepad) {
                ++connected_count;
                printf("Runtime: gamepad connected: %s%s\n",SDL_GetGamepadName(gamepad),
                       !want ? "" : on_preferred ? " (the chosen one)" : " (the chosen one is not connected)");
            }
        }
        SDL_free(ids);
    }
    return gamepad;
}
/* bbport (frame stats): the game's libc heap, read every 5 s from a game thread (it reads the pad)
 * with libc.prx's malloc_stats (export stub at libc.prx+0x1f8c0; malloc_stats_fast returns 1 in this libc, the module at image +0x56e0000):
 * in use now and at most, and what it took from the system. A heap that keeps growing is a leak. */
typedef struct { uint16_t size, version; uint32_t reserved; uint64_t max_system, system, max_in_use, in_use; } MallocManagedSize;
static void report_guest_heap(void) {
    static int enabled=-1; static uint64_t last;
    if (enabled<0) enabled=bb_env("BB_FRAME_STATS")!=NULL;
    if (!enabled) return;
    const uint64_t now=now_us();
    if (now-last<5000000) return;
    last=now;
    /* Bloodborne's libc.prx (another game's libc has its exports elsewhere). */
    if (!runtime_libc_base) return;
    const uint8_t *stub=(const uint8_t *)(runtime_libc_base+0x1f8c0);
    if (runtime_libc_base!=0x800000000ull+0x56e0000 || stub[0]!=0xff || stub[1]!=0x25) return;
    ABI int (*stats)(MallocManagedSize *)=(ABI int (*)(MallocManagedSize *))(uintptr_t)stub;
    MallocManagedSize m={.size=sizeof(m),.version=1};
    const int result=stats(&m);
    if (result!=0) { static int told; if (!told++) printf("Guest heap: malloc_stats returned %#x\n",(unsigned)result); return; }
    {
        printf("Guest heap: %.1f MB in use (most %.1f), %.1f MB from the system (most %.1f)\n",
               m.in_use/1048576.0,m.max_in_use/1048576.0,m.system/1048576.0,m.max_system/1048576.0);
    }
}
