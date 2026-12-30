#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
#include "../src/runtime_pad.c"

static int capture;
int bbgpu_overlay_captures_input(void) { return capture; }
void bbgpu_mouse_take(double *dx, double *dy, int *up, int *down) { *dx=*dy=0; *up=*down=0; }
int bbgpu_mouse_captured(void) { return 0; }
void bbgpu_mouse_look_enable(int enabled) { (void)enabled; }
void bbgpu_mouse_capture(void) {}
int bbgpu_camera_look(float yaw, float pitch) { (void)yaw; (void)pitch; return 0; }
int bbgpu_free_camera(void) { return 0; }
int bbgpu_pointer_wanted(void) { return 0; }
int bbgpu_video_active(void) { return 0; }
int bbgpu_video_skip(void) { return 0; }
unsigned long long bbgpu_world_us(void) { return now_us(); }
int runtime_memory_low_info(uintptr_t va, int *prot, uintptr_t *end) { (void)va; (void)prot; (void)end; return 0; }
void bbgpu_filter_pad(uint32_t *buttons, uint8_t *sticks) { (void)buttons; (void)sticks; }
static uint32_t last_hotkey_edges, last_hotkey_flags;
void bbgpu_submit_gameplay_hotkeys(uint32_t edge_mask, uint32_t flags) {
    last_hotkey_edges |= edge_mask;
    last_hotkey_flags = flags;
}
void runtime_re_watch_tick(const void *pad_buffer, uint64_t reads) { (void)pad_buffer; (void)reads; }
const BbCoopApi *runtime_coop_api(void) { return NULL; }
uintptr_t runtime_libc_base;
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}

static uint16_t rumbled[2];
static bool virtual_rumble(void *userdata, uint16_t low, uint16_t high) {
    (void)userdata;
    rumbled[0]=low;
    rumbled[1]=high;
    return true;
}

static void inject(const char *path, const char *tokens) {
    FILE *f=fopen(path,"w");
    assert(f);
    fputs(tokens,f);
    fclose(f);
    usleep(25000);
}

int main(void) {
    char path[]="/tmp/bbport-pad-test-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0);
    close(fd);
    setenv("BB_PAD_FILE",path,1);
    /* bbport.ini controls: buttons moved, a trigger as a button and a button as a trigger. */
    char config[]="/tmp/bbport-pad-config-XXXXXX";
    int config_fd=mkstemp(config);
    assert(config_fd>=0);
    const char controls[]="upscaler=fsr3\npad.cross=b\npad.circle=a\npad.r2=rightshoulder\n"
                          "pad.r1=righttrigger\nkey.cross=X, Space\npad.bogus=a\n"
                          "key.l3=Left Ctrl+Q, Keypad +\n";
    assert(write(config_fd,controls,sizeof(controls)-1)==(ssize_t)(sizeof(controls)-1));
    close(config_fd);
    setenv("BB_CONFIG",config,1);
    setenv("SDL_VIDEODRIVER","dummy",1);
    /* Only the virtual test controller is a gamepad, whatever is plugged in. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMEPAD));
    /* The keyboard defaults: Escape the menu, R2 a Shift chord on the left button. */
    bind_defaults();
    assert(bindings[IN_OPTIONS].keys[0]==SDL_SCANCODE_ESCAPE && bindings[IN_OPTIONS].mods[0]<0);
    assert(bindings[IN_R2].keys[0]==MOUSE_KEY+SDL_BUTTON_LEFT && bindings[IN_R2].mods[0]==SDL_SCANCODE_LSHIFT);
    assert(bindings[IN_R1].keys[0]==MOUSE_KEY+SDL_BUTTON_LEFT && bindings[IN_R1].mods[0]<0);
    assert(bindings[IN_TRIANGLE].key_count==1 && bindings[IN_TRIANGLE].keys[0]==SDL_SCANCODE_V);
    assert(bindings[IN_SQUARE].key_count==1 && bindings[IN_SQUARE].keys[0]==SDL_SCANCODE_R);
    assert(bindings[IN_R3].key_count==1 && bindings[IN_R3].keys[0]==SDL_SCANCODE_Q);
    assert(bindings[IN_UP].key_count==2 && bindings[IN_UP].keys[0]==SDL_SCANCODE_3 &&
           bindings[IN_UP].keys[1]==SDL_SCANCODE_UP);
    assert(bindings[IN_DOWN].key_count==3 && bindings[IN_DOWN].keys[0]==SDL_SCANCODE_4 &&
           bindings[IN_DOWN].keys[2]==MOUSE_WHEEL_DOWN);
    /* A chord on the keyboard: Q alone is R3, Ctrl+Q is L3 and not R3 too. */
    load_bindings();
    assert(bindings[IN_L3].key_count==2 && bindings[IN_L3].keys[0]==SDL_SCANCODE_Q &&
           bindings[IN_L3].mods[0]==SDL_SCANCODE_LCTRL && bindings[IN_L3].keys[1]==SDL_SCANCODE_KP_PLUS &&
           bindings[IN_L3].mods[1]<0);
    {
        bool keys[SDL_SCANCODE_COUNT]={0};
        keys[SDL_SCANCODE_Q]=true;
        assert(key_down(keys,IN_R3) && !key_down(keys,IN_L3));
        keys[SDL_SCANCODE_LCTRL]=true;
        assert(key_down(keys,IN_L3) && !key_down(keys,IN_R3));
    }
    assert(pad_init()==0 && pad_open(1,0,0,NULL)==1);
    PadData data;
    inject(path,"cross l3 touchpad_left");
    assert(pad_read_state(1,&data)==0);
    assert((data.buttons & (BTN_CROSS|BTN_L3|BTN_TOUCHPAD))==(BTN_CROSS|BTN_L3|BTN_TOUCHPAD));
    /* A new touch gets a new id (1..127), as from a DualShock 4: the game ignores id 0. */
    assert(data.touch_count==1 && data.touches[0].x==480 && data.touches[0].y==471 && data.touches[0].id==1);
    inject(path,"touchpad_right");
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==1440 && data.touch_held_time>0);
    inject(path,"");
    assert(pad_read_state(1,&data)==0 && data.buttons==0 && data.touch_count==0);

    SDL_VirtualJoystickTouchpadDesc touch={.nfingers=2};
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type=SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes=SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons=SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask=(1u<<SDL_GAMEPAD_BUTTON_COUNT)-1;
    desc.axis_mask=(1u<<SDL_GAMEPAD_AXIS_COUNT)-1;
    desc.name="bbport test controller";
    desc.vendor_id=0x1d50;
    desc.product_id=0x6189;
    desc.ntouchpads=1;
    desc.touchpads=&touch;
    desc.Rumble=virtual_rumble;
    SDL_JoystickID id=SDL_AttachVirtualJoystick(&desc);
    assert(id!=0);
    SDL_Joystick *joystick=SDL_OpenJoystick(id);
    assert(joystick);
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,true,0.75f,0.5f,1.0f));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,true,0.25f,1.0f,1.0f));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,true));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(gamepad && data.touch_count==2 && (data.buttons & BTN_TOUCHPAD));
    assert(data.touches[0].x==1439 && data.touches[0].y==471 && data.touches[0].id==2);
    assert(data.touches[1].x==480 && data.touches[1].y==942 && data.touches[1].id==3);
    capture=1;
    assert(pad_read_state(1,&data)==0 && data.touch_count==0 && data.buttons==0);
    capture=0;
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,0,false,0,0,0));
    assert(SDL_SetJoystickVirtualTouchpad(joystick,0,1,false,0,0,0));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0 && data.touch_count==1 && data.touches[0].x==480);
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_TOUCHPAD,false));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_EAST,true));
    assert(SDL_SetJoystickVirtualButton(joystick,SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,true));
    assert(SDL_SetJoystickVirtualAxis(joystick,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,32767));
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
    assert(pad_read_state(1,&data)==0);
    assert(data.buttons==(BTN_CROSS|BTN_R2|BTN_R1) && data.r2==255);
    assert(bindings[IN_CROSS].key_count>=2 && bindings[IN_CROSS].keys[0]==SDL_SCANCODE_X &&
           bindings[IN_CROSS].keys[1]==SDL_SCANCODE_SPACE);
    assert(bindings[IN_WALK].key_count==1 && bindings[IN_WALK].keys[0]==SDL_SCANCODE_LALT);
    /* Vibration (#213): short visceral pulse stays alive for PAD_RUMBLE_MIN_US even if the game
     * stops it immediately; on non-PS (Xbox/standard) pads a small-motor-only pulse also drives
     * the large motor at half strength. */
    {
        const uint8_t hit[2]={200,100}, jolt[2]={0,200}, stop[2]={0,0};
        assert(pad_vibration(1,hit)==0 && rumbled[0]==200*257 && rumbled[1]==100*257);
        assert(pad_vibration(1,stop)==0 && rumbled[0]==200*257 && rumbled[1]==100*257);
        usleep(PAD_RUMBLE_MIN_US+50000);
        SDL_UpdateJoysticks();
        assert(rumbled[0]==0 && rumbled[1]==0);
        assert(pad_vibration(1,stop)==0 && rumbled[0]==0 && rumbled[1]==0);
        assert(pad_vibration(1,jolt)==0 && rumbled[0]==(200*257)/2 && rumbled[1]==200*257);
        usleep(PAD_RUMBLE_MIN_US+50000);
        assert(pad_vibration(1,stop)==0 && rumbled[0]==0 && rumbled[1]==0);
    }
    /* Multi-gamepad auto-follow (BB_PAD_FOLLOW): a second connected pad takes over when pressed
     * while the first pad stays silent (fixes virtual controllers stuck in slot 0). */
    {
        SDL_VirtualJoystickDesc desc2=desc;
        desc2.name="bbport second controller";
        desc2.ntouchpads=0;
        desc2.touchpads=NULL;
        SDL_JoystickID id2=SDL_AttachVirtualJoystick(&desc2);
        assert(id2!=0);
        SDL_Joystick *joy2=SDL_OpenJoystick(id2);
        assert(joy2);
        SDL_UpdateJoysticks();
        SDL_UpdateGamepads();
        /* Force rescan to discover pad 2, then press a button on pad 2 while pad 1 is idle. */
        pad_scan_slots();
        assert(pad_slot_count>=2 && SDL_GetGamepadID(gamepad)==id);
        assert(SDL_SetJoystickVirtualButton(joy2,SDL_GAMEPAD_BUTTON_SOUTH,true));
        SDL_UpdateJoysticks();
        SDL_UpdateGamepads();
        assert(pad_read_state(1,&data)==0);
        assert(gamepad && SDL_GetGamepadID(gamepad)==id2);
        assert(SDL_SetJoystickVirtualButton(joy2,SDL_GAMEPAD_BUTTON_SOUTH,false));
        SDL_CloseJoystick(joy2);
        pad_close_slots();
        assert(SDL_DetachVirtualJoystick(id2));
    }
    SDL_CloseJoystick(joystick);
    pad_close_slots();
    assert(SDL_DetachVirtualJoystick(id));
    SDL_Quit();
    unlink(path);
    unlink(config);
    /* Mouse: names, the look stick's speed-to-deflection at two frame rates, the wheel's presses. */
    assert(key_from_name("Mouse Left")==MOUSE_KEY+SDL_BUTTON_LEFT && key_from_name("wheel down")==MOUSE_WHEEL_DOWN);
    assert(key_from_name("Enter")==SDL_SCANCODE_RETURN && key_from_name("KP_Enter")==SDL_SCANCODE_KP_ENTER);
    {
        bool keys[SDL_SCANCODE_COUNT]={0};
        keys[SDL_SCANCODE_RETURN]=true;
        keys[SDL_SCANCODE_UP]=true;
        keys[SDL_SCANCODE_DOWN]=true;
        keys[SDL_SCANCODE_LEFT]=true;
        keys[SDL_SCANCODE_RIGHT]=true;
        assert(key_down(keys,IN_CROSS) && key_down(keys,IN_UP) && key_down(keys,IN_DOWN) &&
               key_down(keys,IN_LEFT) && key_down(keys,IN_RIGHT));
    }
    for (int rate=60;rate<=240;rate*=4) {
        PadData m; memset(&m,0,sizeof m);
        look_x=look_y=0; look_last_us=1;
        const uint64_t step=1000000/rate;
        for (int i=1;i<=rate;++i) { /* 500 pixels/s to the right for a second */
            m.right_x=m.right_y=128;
            apply_mouse_look(&m,500.0/rate,0,1+i*step,1);
        }
        assert(m.right_x>=128+16+50 && m.right_x<=128+16+62 && m.right_y==128);
        m.right_x=128;
        apply_mouse_look(&m,0,0,1+(rate+60)*step,1); /* still: back to the pad's stick */
        for (int i=0;i<20;++i) apply_mouse_look(&m,0,0,1+(rate+61+i)*step,1);
        assert(m.right_x==128);
    }
    mouse_wheel_step(1000000,0,2);
    assert(wheel_phase[1]==1 && mouse_key_down(MOUSE_WHEEL_DOWN));
    mouse_wheel_step(1000000+WHEEL_PRESS_US+2000,0,0);
    assert(!mouse_key_down(MOUSE_WHEEL_DOWN));
    mouse_wheel_step(1000000+WHEEL_PRESS_US+WHEEL_GAP_US+4000,0,0);
    assert(mouse_key_down(MOUSE_WHEEL_DOWN) && wheel_pending[1]==0);
    /* Settle previous pulse to idle, then test queue cap + opposite-direction instant cancel. */
    mouse_wheel_step(1100000,0,0);
    mouse_wheel_step(1150000,0,0);
    assert(wheel_phase[1]==0);
    mouse_wheel_step(2000000,0,10);
    assert(wheel_phase[1]==1 && wheel_pending[1]==WHEEL_MAX_PENDING-1);
    mouse_wheel_step(2005000,1,0);
    assert(wheel_pending[1]==0 && mouse_key_down(MOUSE_WHEEL_UP));
    /* Primary slot wins over alt mouse slot (`E, Mouse 4` -> `'K'` `"E"`), and `Mouse 4` resolves to `"X1"`. */
    {
        char lbl[32]={0};
        prompt_device=2;
        mouse_look=1;
        bindings_ready=1;
        bindings[IN_CROSS].key_count=2;
        bindings[IN_CROSS].keys[0]=SDL_SCANCODE_E; bindings[IN_CROSS].mods[0]=-1;
        bindings[IN_CROSS].keys[1]=MOUSE_KEY+SDL_BUTTON_X1; bindings[IN_CROSS].mods[1]=-1;
        assert(runtime_pad_prompt("cross",1,lbl,sizeof lbl)=='K' && !strcmp(lbl,"E"));
        bindings[IN_CROSS].keys[0]=MOUSE_KEY+SDL_BUTTON_X1; bindings[IN_CROSS].mods[0]=-1;
        bindings[IN_CROSS].keys[1]=SDL_SCANCODE_E; bindings[IN_CROSS].mods[1]=-1;
        assert(runtime_pad_prompt("cross",1,lbl,sizeof lbl)=='M' && !strcmp(lbl,"X1"));
    }
    /* Control Type (control_type=gamepad_ps / gamepad_xbox / keyboard / auto) forces prompts & releases mouse look. */
    {
        char cfg[]="/tmp/bbport-pad-ctrl-XXXXXX";
        int cfd=mkstemp(cfg);
        assert(cfd>=0);
        close(cfd);
        setenv("BB_CONFIG",cfg,1);
        FILE *f=fopen(cfg,"w"); assert(f); fputs("control_type=gamepad_xbox\npad.r1=y\n",f); fclose(f);
        load_bindings();
        assert(prompt_forced==1 && gamepad_only_mode()==1);
        assert(bindings[IN_R1].pad_count==1 && bindings[IN_R1].pad[0]==SDL_GAMEPAD_BUTTON_NORTH);
        f=fopen(cfg,"w"); assert(f); fputs("control_type=gamepad_ps\n",f); fclose(f);
        load_bindings();
        assert(prompt_forced==0 && gamepad_only_mode()==1);
        f=fopen(cfg,"w"); assert(f); fputs("control_type=keyboard\n",f); fclose(f);
        load_bindings();
        assert(prompt_forced==2 && gamepad_only_mode()==0);
        f=fopen(cfg,"w"); assert(f); fputs("control_type=auto\n",f); fclose(f);
        load_bindings();
        assert(prompt_forced==-1 && gamepad_only_mode()==0);
        unlink(cfg);
        unsetenv("BB_CONFIG");
    }
    /* Seamless Co-op touchpad/Back hold -> Map, double-tap -> Ping, lone tap -> game click. */
    {
        MapHold mh={0};
        int click=-1;
        /* Hold >= 450 ms triggers TOUCH_MAP once and never leaks a tap click. */
        assert(map_hold_step(&mh,1,0,1000000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,1,0,1450000,&click)==TOUCH_MAP && click==-1);
        assert(map_hold_step(&mh,1,0,1600000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,0,1700000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,0,2100000,&click)==0 && click==-1);
        /* Double-tap within 250 ms triggers TOUCH_PING and suppresses both taps. */
        assert(map_hold_step(&mh,1,1,3000000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,1,3060000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,1,1,3180000,&click)==TOUCH_PING && click==-1);
        assert(map_hold_step(&mh,0,1,3240000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,1,3600000,&click)==0 && click==-1);
        /* Single right-side tap delivers click=1 after the double-tap window expires. */
        assert(map_hold_step(&mh,1,1,4000000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,1,4050000,&click)==0 && click==-1);
        assert(map_hold_step(&mh,0,1,4310000,&click)==0 && click==1);
        assert(map_hold_step(&mh,0,1,4450000,&click)==0 && click==-1);
    }
    /* Mouse-button capture latch: holding LMB across an NPC dialog / menu / overlay close
     * or window refocus click must never fire R1/L2 in-world until LMB is physically lifted. */
    {
        SDL_MouseButtonFlags mask=0;
        int active=0;
        /* 1. Dialog open (inactive): LMB clicked -> suppressed while inactive and after resume. */
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,0,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,1,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,1,&mask,&active)==0);
        /* Independent RMB pressed while LMB is still suppressed still passes through cleanly. */
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK|SDL_BUTTON_RMASK,1,&mask,&active)==SDL_BUTTON_RMASK);
        /* Lifting LMB clears its suppression so the next fresh LMB click attacks immediately. */
        assert(filter_captured_mouse_buttons(0,1,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,1,&mask,&active)==SDL_BUTTON_LMASK);
        /* 2. Fast transition (window refocus or instant dialog close between polls): LMB already
         * down on the first active poll is still latched until release. */
        assert(filter_captured_mouse_buttons(0,0,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,1,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(0,1,&mask,&active)==0);
        assert(filter_captured_mouse_buttons(SDL_BUTTON_LMASK,1,&mask,&active)==SDL_BUTTON_LMASK);
    }
    /* Keyboard WASD SOCD Last-Input Priority + straight-line 180-degree reversals (BB_KEY_SOCD). */
    {
        KeyStick ks={0};
        uint8_t x=128, y=128;
        uint64_t t=1000000;
        /* Hold Left (A) until full deflection -> strictly left (x < 10, y == 128). */
        for (int i=0;i<10;++i, t+=16000) key_stick(&ks,t,1,0,0,0,&x,&y);
        assert(x<10 && y==128);
        /* Press Right (D) while still holding Left (A): last-input wins AND reverses straight
         * through center without perpendicular Y drift. */
        for (int i=0;i<10;++i, t+=16000) {
            x=128; y=128;
            key_stick(&ks,t,1,1,0,0,&x,&y);
            assert(y==128);
        }
        assert(x>245 && y==128);
        /* Release Right (D) while Left (A) stays held: resumes Left cleanly with zero Y drift. */
        for (int i=0;i<10;++i, t+=16000) {
            x=128; y=128;
            key_stick(&ks,t,1,0,0,0,&x,&y);
            assert(y==128);
        }
        assert(x<10 && y==128);
        /* Direct vertical 180-degree reversal W -> S: zero sideways X drift. */
        memset(&ks,0,sizeof ks);
        for (int i=0;i<10;++i, t+=16000) key_stick(&ks,t,0,0,1,0,&x,&y);
        assert(x==128 && y<10);
        for (int i=0;i<10;++i, t+=16000) {
            x=128; y=128;
            key_stick(&ks,t,0,0,0,1,&x,&y);
            assert(x==128);
        }
        assert(x==128 && y>245);
        /* Regular 90-degree turn (W -> D) still sweeps smoothly through the diagonal. */
        memset(&ks,0,sizeof ks);
        for (int i=0;i<10;++i, t+=16000) key_stick(&ks,t,0,0,1,0,&x,&y);
        x=128; y=128;
        key_stick(&ks,t,0,1,0,0,&x,&y); t+=16000;
        key_stick(&ks,t,0,1,0,0,&x,&y);
        assert(x>128 && y<128);
        /* Exact same-frame press of opposing keys cancels cleanly to neutral. */
        memset(&ks,0,sizeof ks);
        x=128; y=128;
        assert(key_stick(&ks,t,1,1,0,0,&x,&y)==0 && x==128 && y==128);
    }
    /* Keys typed during overlay / IME text-dialog capture must NEVER latch and fire after close. */
    {
        memset((void *)key_latch,0,sizeof(key_latch));
        capture=1;
        SDL_Event ev;
        memset(&ev,0,sizeof(ev));
        ev.type=SDL_EVENT_KEY_DOWN;
        ev.key.scancode=SDL_SCANCODE_RETURN;
        ev.key.repeat=false;
        key_watch(NULL,&ev);
        assert(key_latch[SDL_SCANCODE_RETURN]==0);
        /* Even a key latched right before capture opened is flushed during capture. */
        key_latch[SDL_SCANCODE_RETURN]=1;
        PadData d;
        sample_host(&d);
        assert(key_latch[SDL_SCANCODE_RETURN]==0 && d.buttons==0);
        capture=0;
        key_watch(NULL,&ev);
        assert(key_latch[SDL_SCANCODE_RETURN]==1);
        memset((void *)key_latch,0,sizeof(key_latch));
    }
    /* Radial stick calibration & unit-circle normalization (DualSense / Xbox squircle fix). */
    {
        memset(cal_center,0,sizeof cal_center);
        memset(cal_base,0,sizeof cal_base);
        pad_deadzone=2;
        pad_deadzone_outer=127;
        uint8_t sx=0, sy=0;
        /* Exact center and small noise inside inner radial deadzone -> neutral (128, 128). */
        stick_pair(2,3,0,0,&sx,&sy);
        assert(sx==128 && sy==128);
        stick_pair(2,3,380,-300,&sx,&sy); /* r = 1.89 <= 2 */
        assert(sx==128 && sy==128);
        /* Full cardinal deflections reach exact 255 / 0 on the active axis and 128 on the orthogonal. */
        stick_pair(2,3,32767,0,&sx,&sy);
        assert(sx==255 && sy==128);
        stick_pair(2,3,-32768,0,&sx,&sy);
        assert(sx==0 && sy==128);
        stick_pair(2,3,0,32767,&sx,&sy);
        assert(sx==128 && sy==255);
        stick_pair(2,3,0,-32768,&sx,&sy);
        assert(sx==128 && sy==0);
        /* DualSense squircle (27000, 27000) and square corner (32767, 32767) both clamp cleanly
         * onto the unit circle (~218 / ~37, NOT 232 or 255) with exact +/- symmetry. */
        stick_pair(2,3,27000,27000,&sx,&sy);
        assert(sx==218 && sy==218);
        stick_pair(2,3,32767,32767,&sx,&sy);
        assert(sx==218 && sy==218);
        stick_pair(2,3,-32768,-32768,&sx,&sy);
        assert(sx==37 && sy==37);
        /* Circular 50% push: cardinal and 45-deg diagonal produce matching radial magnitude. */
        stick_pair(2,3,16384,0,&sx,&sy);
        const double r_card=fabs((sx/255.0)*2.0-1.0);
        stick_pair(2,3,11585,11585,&sx,&sy);
        const double fx_d=(sx/255.0)*2.0-1.0, fy_d=(sy/255.0)*2.0-1.0;
        const double r_diag=hypot(fx_d,fy_d);
        assert(fabs(r_card-r_diag)<0.01);
        /* Near-cardinal slight tilt (20000, 1200 -> y=4.7) passes smoothly without axial snapping. */
        stick_pair(2,3,20000,1200,&sx,&sy);
        assert(sx>200 && sy>130);
        /* Biased Switch-style clone (neutral at +16384, travel 16384) still reaches full +/- range. */
        cal_center[2]=16384; cal_center[3]=16384;
        cal_base[2]=16384; cal_base[3]=16384;
        stick_pair(2,3,32767,16384,&sx,&sy);
        assert(sx==255 && sy==128);
        stick_pair(2,3,0,16384,&sx,&sy);
        assert(sx==0 && sy==128);
        memset(cal_center,0,sizeof cal_center);
        memset(cal_base,0,sizeof cal_base);
    }
    /* Dedicated Jump (#27) + Quick Item & Personal Effect hotkeys (#24). */
    {
        char hk_cfg[]="/tmp/bbport-pad-hotkeys-XXXXXX";
        const int fd=mkstemp(hk_cfg);
        assert(fd>=0);
        FILE *f=fdopen(fd,"w");
        assert(f);
        fprintf(f,"key.jump=C\npad.jump=leftstick\nkey.quick_1=1\nkey.quick_6=6\n"
                  "key.personal_1=7\nkey.personal_6==\n");
        fclose(f);
        setenv("BB_CONFIG",hk_cfg,1);
        load_bindings();
        assert(bindings[IN_JUMP].key_count==1 && bindings[IN_JUMP].keys[0]==SDL_SCANCODE_C);
        assert(bindings[IN_JUMP].pad_count==1 && bindings[IN_JUMP].pad[0]==SDL_GAMEPAD_BUTTON_LEFT_STICK);
        assert(bindings[IN_QUICK_1].key_count==1 && bindings[IN_QUICK_1].keys[0]==SDL_SCANCODE_1);
        assert(bindings[IN_QUICK_6].key_count==1 && bindings[IN_QUICK_6].keys[0]==SDL_SCANCODE_6);
        assert(bindings[IN_PERSONAL_1].key_count==1 && bindings[IN_PERSONAL_1].keys[0]==SDL_SCANCODE_7);
        assert(bindings[IN_PERSONAL_6].key_count==1 && bindings[IN_PERSONAL_6].keys[0]==SDL_SCANCODE_EQUALS);

        bool keys[SDL_SCANCODE_COUNT]={0};
        PadData d={0};
        d.timestamp=1000000;
        last_hotkey_edges=0; last_hotkey_flags=0;
        reset_gameplay_hotkeys();
        assert(last_hotkey_flags==1u && last_hotkey_edges==0u);

        /* Rising edge of Dedicated Jump (C) + Quick 1 (1) + Personal 6 (=) fires once. */
        keys[SDL_SCANCODE_C]=true;
        keys[SDL_SCANCODE_1]=true;
        keys[SDL_SCANCODE_EQUALS]=true;
        apply_keyboard(&d,keys,NULL);
        assert(last_hotkey_flags==1u);
        assert((last_hotkey_edges & (1u<<0))!=0u);  /* Jump */
        assert((last_hotkey_edges & (1u<<2))!=0u);  /* Quick 1 */
        assert((last_hotkey_edges & (1u<<13))!=0u); /* Personal 6 */

        /* Holding the same keys on next frame does NOT re-trigger rising edges. */
        last_hotkey_edges=0;
        d.timestamp+=16000;
        apply_keyboard(&d,keys,NULL);
        assert(last_hotkey_edges==0u);

        /* With Dedicated Jump bound, Shift + Space emits Roll-out-of-Sprint (bit 1) instead of
         * old Circle-tap jump macro! */
        memset(keys,0,sizeof keys);
        apply_keyboard(&d,keys,NULL);
        last_hotkey_edges=0;
        keys[SDL_SCANCODE_LSHIFT]=true;
        keys[SDL_SCANCODE_SPACE]=true;
        d.timestamp+=16000;
        apply_keyboard(&d,keys,NULL);
        assert((last_hotkey_edges & (1u<<1))!=0u);
        assert(jump_start_us==0u);

        /* Even when steam_pad_only blanks k=NULL, custom Quick/Personal hotkeys still fire via raw_keyboard_state (refs #42). */
        memset(keys,0,sizeof keys);
        apply_keyboard(&d,keys,NULL);
        last_hotkey_edges=0;
        keys[SDL_SCANCODE_1]=true;
        keys[SDL_SCANCODE_EQUALS]=true;
        raw_keyboard_state=keys;
        d.timestamp+=16000;
        apply_keyboard(&d,NULL,NULL);
        raw_keyboard_state=NULL;
        assert((last_hotkey_edges & (1u<<2))!=0u);
        assert((last_hotkey_edges & (1u<<13))!=0u);

        unlink(hk_cfg);
        unsetenv("BB_CONFIG");
        bind_defaults();
    }
    /* Keyboard Turn Smoothness (Snappy / Balanced / Smooth + 0 ms Combat Snap) & Instant Sprint flag. */
    {
        KeyStick ks_snappy={0}, ks_bal={0}, ks_smooth={0};
        uint8_t x0=128, y0=128, x1=128, y1=128, x2=128, y2=128;
        uint64_t t=2000000;
        for (int i=0;i<10;++i, t+=16000) {
            key_stick_ex(&ks_snappy,t,0,0,1,0,0,0,&x0,&y0);
            key_stick_ex(&ks_bal,t,0,0,1,0,1,0,&x1,&y1);
            key_stick_ex(&ks_smooth,t,0,0,1,0,2,0,&x2,&y2);
        }
        /* After one 16 ms tick turning W -> D: Snappy turns fastest, Balanced middle, Smooth gentlest. */
        t+=16000;
        key_stick_ex(&ks_snappy,t,0,1,0,0,0,0,&x0,&y0);
        key_stick_ex(&ks_bal,t,0,1,0,0,1,0,&x1,&y1);
        key_stick_ex(&ks_smooth,t,0,1,0,0,2,0,&x2,&y2);
        assert(x0>x1 && x1>x2 && x2>128);
        /* Combat Snap (Dodge / Attack): snaps immediately to exact D (255, 128) in 1 tick. */
        t+=16000;
        key_stick_ex(&ks_smooth,t,0,1,0,0,2,1,&x2,&y2);
        assert(x2==255 && y2==128);

        /* Instant Sprint flag bit 1 (`kFlagKbSprintHeld`) tracks Shift outside menus & jump macro. */
        bool keys[SDL_SCANCODE_COUNT]={0};
        PadData d={0};
        d.timestamp=3000000;
        last_hotkey_edges=0; last_hotkey_flags=0;
        reset_gameplay_hotkeys();
        keys[SDL_SCANCODE_LSHIFT]=true;
        apply_keyboard(&d,keys,NULL);
        assert((last_hotkey_flags & (1u<<1))!=0u);
        /* Releasing Shift immediately clears kFlagKbSprintHeld. */
        keys[SDL_SCANCODE_LSHIFT]=false;
        d.timestamp+=16000;
        apply_keyboard(&d,keys,NULL);
        assert((last_hotkey_flags & (1u<<1))==0u);
    }
    puts("PASS: pad ABI, debug camera chord, left/right clicks, SDL touch coordinates, overlay capture, controls, mouse, coop touchpad, WASD SOCD, radial stick, dedicated jump, item hotkeys, turn smoothness & instant sprint");
}
