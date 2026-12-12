// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* runtime_pad.c part: per-controller stick neutral and travel (biased clones), dead zones; the stick axis in the PS4 scale.
 * #included by runtime_pad.c in order (one translation unit: it shares that file's
 * statics); not compiled on its own. */
/* Per-controller stick neutral (see the file header): the value each axis holds while the
 * sticks are untouched, taken from a quiet window after the pad opens. Works for any pad; a
 * genuine one settles at 0 and the subtraction is a no-op. */
#define PAD_CAL_QUIET 512              /* an axis is quiet when it moved no more than this */
#define PAD_CAL_QUIET_SAMPLES 8
#define PAD_CAL_TIMEOUT_US 3000000u    /* after this, an all-zero reading is accepted as the neutral */
#define PAD_CAL_BIAS 8192              /* |neutral| past this: a biased neutral and a reduced travel */
#define PAD_CAL_REFINE 90              /* % of the base travel a push must reach to count as the full scale */
#include "../../gpu/shim/bb_env.h"
static int cal_enabled=-1, pad_deadzone=-1, pad_deadzone_outer=-1, cal_manual;
static int cal_have_center, cal_started, cal_quiet_count;
static int cal_center[4], cal_prev[4], cal_manual_center[4];
static int cal_base[4];                /* 0: normal pad; else |neutral| of a biased axis */
static int cal_max[4][2];              /* largest push seen per direction on a biased axis */
static uint64_t cal_since;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }
static uint8_t trigger(int16_t v) { int x=v>>7; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static void cal_load(void) {
    static int loaded;
    if (loaded) return;
    loaded=1;
    const char *v=bb_env("BB_PAD_CENTER_CAL"); cal_enabled=!(v && *v=='0');
    /* Radial inner/outer dead zone (default 2..127, matching shadPS4's analog_deadzone):
     * r in [inner, outer] maps linearly to the full unit-circle deflection, clamping squircle /
     * square diagonals (DualSense, Xbox, Hall-effect pads) back onto r <= 1.0. */
    v=bb_env("BB_PAD_DEADZONE"); pad_deadzone=v && *v ? atoi(v) : 2;
    if (pad_deadzone<0) pad_deadzone=0; else if (pad_deadzone>126) pad_deadzone=126;
    v=bb_env("BB_PAD_DEADZONE_OUTER"); pad_deadzone_outer=v && *v ? atoi(v) : 127;
    if (pad_deadzone_outer<=pad_deadzone) pad_deadzone_outer=pad_deadzone<127 ? pad_deadzone+1 : 127;
    v=bb_env("BB_PAD_CENTER");
    if (v && *v && sscanf(v,"%d,%d,%d,%d",&cal_manual_center[0],&cal_manual_center[1],
                          &cal_manual_center[2],&cal_manual_center[3])==4) {
        cal_manual=1;
        printf("Runtime: pad center (BB_PAD_CENTER): lx=%d ly=%d rx=%d ry=%d\n",
               cal_manual_center[0],cal_manual_center[1],cal_manual_center[2],cal_manual_center[3]);
    }
}
static void cal_set_base(void) {
    int biased=0;
    for (int i=0;i<4;++i) {
        const int a=abs(cal_center[i]);
        cal_base[i]=a>=PAD_CAL_BIAS ? a : 0;   /* a biased axis spans one half of the int16 range */
        cal_max[i][0]=cal_max[i][1]=0;
        biased|=cal_base[i]!=0;
    }
    if (biased)
        printf("Runtime: pad travel (biased neutral, per-axis scaling): lx=%d ly=%d rx=%d ry=%d\n",
               cal_base[0]?cal_base[0]:32768,cal_base[1]?cal_base[1]:32768,
               cal_base[2]?cal_base[2]:32768,cal_base[3]?cal_base[3]:32768);
}
/* Full-scale travel of one direction. A biased axis starts from its neutral's magnitude and is
 * refined by the largest push seen (once that push is close to the base travel), so a direction
 * whose physical travel is a few percent shorter still reaches full deflection. */
static int cal_travel(int axis,int dir) {
    const int base=cal_base[axis] ? cal_base[axis] : 32768;
    return cal_base[axis] && cal_max[axis][dir]*100>=base*PAD_CAL_REFINE ? cal_max[axis][dir] : base;
}
static void cal_reset(void) {
    cal_load();
    cal_started=0; cal_quiet_count=0; cal_since=0; memset(cal_prev,0,sizeof cal_prev);
    if (cal_manual) { memcpy(cal_center,cal_manual_center,sizeof cal_center); cal_have_center=1; }
    else if (!cal_enabled) { memset(cal_center,0,sizeof cal_center); cal_have_center=1; }
    else { cal_have_center=0; memset(cal_center,0,sizeof cal_center); memset(cal_base,0,sizeof cal_base); }
    if (cal_have_center) cal_set_base();
}
/* The value each axis holds while the sticks are untouched (SDL's pre-report zeros are skipped);
 * once it is known, the largest push seen per direction on a biased axis (see cal_travel). */
static void cal_sample(const int16_t raw[4]) {
    if (cal_have_center) {
        for (int i=0;i<4;++i) {
            if (!cal_base[i]) continue;
            const int d=raw[i]-cal_center[i], dir=d>=0, travel=dir ? d : -d;
            if (travel>cal_max[i][dir]) cal_max[i][dir]=travel;
        }
        return;
    }
    int allzero=1; for (int i=0;i<4;++i) if (raw[i]) allzero=0;
    int quiet=1; for (int i=0;i<4;++i) if (cal_started && abs(raw[i]-cal_prev[i])>PAD_CAL_QUIET) quiet=0;
    const uint64_t now=now_us();
    if (!cal_started) { cal_started=1; cal_since=now; }
    if (allzero && now-cal_since<PAD_CAL_TIMEOUT_US) quiet=0;
    if (quiet) {
        if (++cal_quiet_count>=PAD_CAL_QUIET_SAMPLES) {
            /* Only the clone pattern (all four axes biased) is taken as the neutral: a genuine pad
             * opened with a stick held steady would otherwise keep that push as its neutral. */
            int biased=0;
            for (int i=0;i<4;++i) biased+=abs(raw[i])>=PAD_CAL_BIAS;
            for (int i=0;i<4;++i) cal_center[i]=biased==4 ? raw[i] : 0;
            cal_have_center=1;
            if (biased==4)
                printf("Runtime: pad neutral: lx=%d ly=%d rx=%d ry=%d\n",cal_center[0],cal_center[1],cal_center[2],cal_center[3]);
            else if (biased)
                printf("Runtime: pad neutral 0 (%d of 4 axes off-center at open: a stick held, not a biased pad)\n",biased);
            cal_set_base();
        }
    } else cal_quiet_count=0;
    for (int i=0;i<4;++i) cal_prev[i]=raw[i];
}
/* Convert a signed deflection in [-127.5, +127.5] to the PS4 0..255 stick byte. Bloodborne
 * decodes each axis via (byte / 255.0f) * 2.0f - 1.0f (true center at 127.5), so exact zero
 * outputs the PS4 neutral byte 128 while non-zero rounds symmetrically around 127.5 (+1 -> 255,
 * -1 -> 0, and opposite diagonals yield identical float magnitudes). */
static uint8_t stick_byte_from_signed(double v) {
    if (v==0.0) return 128;
    const long b=lround(127.5+v);
    return (uint8_t)(b<0 ? 0 : b>255 ? 255 : b);
}
/* One 2D stick pair in the PS4 0..255 scale. Each axis first subtracts its neutral and scales by
 * its own travel (cal_travel) into -128..128 so biased clones still reach full deflection in both
 * directions. Dead zone and outer saturation (BB_PAD_DEADZONE / BB_PAD_DEADZONE_OUTER) are then
 * applied radially on r = hypot(fx, fy) and clamped onto the unit circle (r <= 127.5):
 * - Eliminates axial cross-deadzone snapping and cardinal slowdown.
 * - Normalizes DualSense / Xbox / Hall-effect squircle and square diagonals (r = 1.15..1.41)
 *   back onto r <= 1.0 so diagonals never outrun cardinals inside Bloodborne's 37% radial
 *   camera deadzone (eboot.bin 0x1fdcc90 -> 0xf95ef0). */
static void stick_pair(int axis_x,int axis_y,int16_t raw_x,int16_t raw_y,
                       uint8_t *out_x,uint8_t *out_y) {
    const int dx=raw_x-cal_center[axis_x];
    const int dy=raw_y-cal_center[axis_y];
    const int tx=cal_travel(axis_x,dx>=0 ? 1 : 0);
    const int ty=cal_travel(axis_y,dy>=0 ? 1 : 0);
    double fx=tx>0 ? (double)dx*128.0/(double)tx : 0.0;
    double fy=ty>0 ? (double)dy*128.0/(double)ty : 0.0;
    if (fx>128.0) fx=128.0; else if (fx<-128.0) fx=-128.0;
    if (fy>128.0) fy=128.0; else if (fy<-128.0) fy=-128.0;
    const double r=hypot(fx,fy);
    const double inner=(double)pad_deadzone;
    const double outer=(double)pad_deadzone_outer;
    if (r<=inner || inner>=outer) {
        *out_x=128;
        *out_y=128;
        return;
    }
    double norm=(r-inner)/(outer-inner);
    if (norm>1.0) norm=1.0;
    const double scale=(127.5*norm)/r;
    *out_x=stick_byte_from_signed(fx*scale);
    *out_y=stick_byte_from_signed(fy*scale);
}
