/*
 * xinput_nx.c -- the Switch's own controllers as the Xbox gamepad.
 *
 * Read with libnx's pad API rather than SDL. The face buttons go by label
 * by default -- Switch A is Xbox A -- because that is what the title's
 * on-screen prompts name: a positional layout makes "(B) Back" the Switch's
 * A button, and a player pressing B in a modal box (NFSU2's Help, opened
 * with Y) sees the game ignore them. RECOMP_PAD_LAYOUT=position (settable in
 * nfsu2x_env.txt) swaps to the Xbox positions instead: A<->B, X<->Y. Kept in
 * its own file because <switch.h> and the Win32 vocabulary the rest of the
 * runtime uses define some of the same names.
 *
 *   Xbox            Switch (default)   Switch (position)
 *   A               A                  B
 *   B               B                  A
 *   X               X                  Y
 *   Y               Y                  X
 *   White / Black   L / R
 *   LT / RT         ZL / ZR   (digital on the Switch: 0 or 255)
 *   Start / Back    + / -
 *   sticks, clicks, D-pad as they are
 *
 * Players follow the slots Horizon filled. By default handheld and No1 share
 * player 1 (standard Switch behavior). When RECOMP_HANDHELD_SPLIT=1 (toggled
 * live in the Mod Menu) and nothing is in No2..No4, handheld and No1 are split
 * into two players (handheld player 1, No1 player 2) so a second controller
 * waking up in handheld mode plays as P2 without the controller applet.
 * Port 1 is the second USB pad, for split screen; it is plugged in while
 * player 2 has a controller. The log names each change (`[NX] pads:`). Each gets its own port's rumble
 * (xbox_nx_pad_rumble): the Xbox's left, heavy motor as the low band, its
 * right, light motor as the high band, on both sides of the pad.
 *
 * RECOMP_NX_JOYCON=single puts players 1 and 2 in single Joy-Con mode, so
 * the two detached Joy-Cons are one player each, held sideways:
 *
 *   Xbox            sideways Joy-Con (either side)
 *   A / B / X / Y   right / bottom / top / left face button (Nintendo's
 *                   A B X Y positions, so the labels still match)
 *   LT / RT         SL / SR
 *   Start           - (left Joy-Con) or + (right)
 *   left stick      the stick, turned with the Joy-Con
 *
 * RECOMP_NX_JOYCON_ROTATE=0 leaves the stick unturned, in case the system
 * already turns it.
 */
#ifdef __SWITCH__
#include <switch.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xinput_nx.h"

#define NX_PADS 4   /* players */
#define NX_SRCS 5   /* slots: handheld, No1, No2, No3, No4 */

static const HidNpadIdType s_src_id[NX_SRCS] = {
    HidNpadIdType_Handheld, HidNpadIdType_No1, HidNpadIdType_No2,
    HidNpadIdType_No3, HidNpadIdType_No4,
};
static const char *const s_src_name[NX_SRCS] = { "handheld", "No1", "No2", "No3", "No4" };

static PadState s_src[NX_SRCS];
static int      s_ready;
static Mutex    s_lock;
static int      s_positional;
static int      s_handheld_split;
static int      s_rotate = 1;

static void nx_pad_init(void)
{
    const char *layout = getenv("RECOMP_PAD_LAYOUT");
    const char *hh_split = getenv("RECOMP_HANDHELD_SPLIT");
    const char *joycon = getenv("RECOMP_NX_JOYCON");
    const char *rotate = getenv("RECOMP_NX_JOYCON_ROTATE");
    int i;

    s_positional = layout && strcmp(layout, "position") == 0;
    s_handheld_split = (hh_split && strcmp(hh_split, "1") == 0) ? 1 : 0;
    s_rotate = !(rotate && strcmp(rotate, "0") == 0);
    padConfigureInput(NX_PADS, HidNpadStyleSet_NpadStandard);
    if (joycon && strcmp(joycon, "single") == 0) {
        hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
        hidSetNpadJoyAssignmentModeSingleByDefault(HidNpadIdType_No1);
        hidSetNpadJoyAssignmentModeSingleByDefault(HidNpadIdType_No2);
        hidSetNpadJoyAssignmentModeSingleByDefault(HidNpadIdType_No3);
        hidSetNpadJoyAssignmentModeSingleByDefault(HidNpadIdType_No4);
    }
    for (i = 0; i < NX_SRCS; i++)
        padInitialize(&s_src[i], s_src_id[i]);
    s_ready = 1;
}

/* Bit mask of the slots that make up each player, from what is connected
 * now (see the top of the file). Called with s_lock held. */
static void nx_assign(unsigned mask[NX_PADS])
{
    static unsigned shown[NX_PADS] = { ~0u, ~0u, ~0u, ~0u };
    unsigned on = 0;
    int i, p, changed = 0;

    for (i = 0; i < NX_PADS; i++)
        mask[i] = 0;
    for (i = 0; i < NX_SRCS; i++)
        if (hidGetNpadStyleSet(s_src_id[i]))
            on |= 1u << i;

    if ((on & ~3u) || !s_handheld_split) { /* No2..No4 present, or split OFF */
        mask[0] = on & 3u;                 /* handheld + No1 share player 1 */
        for (i = 2; i < NX_SRCS; i++)
            mask[i - 1] = on & (1u << i);  /* No2->P2, No3->P3, No4->P4 */
    } else if ((on & 3u) == 3u) {          /* split ON, handheld + No1: 2P */
        mask[0] = 1u;
        mask[1] = 2u;
    } else {
        mask[0] = on;
    }

    for (p = 0; p < NX_PADS; p++)
        if (mask[p] != shown[p])
            changed = 1;
    if (changed) {
        char line[160];
        int n = snprintf(line, sizeof line, "  [NX] pads:");
        for (p = 0; p < NX_PADS; p++) {
            n += snprintf(line + n, sizeof line - n, " player %d =", p + 1);
            if (!mask[p])
                n += snprintf(line + n, sizeof line - n, " none");
            for (i = 0; i < NX_SRCS; i++)
                if (mask[p] & (1u << i))
                    n += snprintf(line + n, sizeof line - n, " %s",
                                  s_src_name[i]);
            if (p + 1 < NX_PADS)
                n += snprintf(line + n, sizeof line - n, ";");
        }
        fprintf(stderr, "%s\n", line);
        for (p = 0; p < NX_PADS; p++)
            shown[p] = mask[p];
    }
}

/* One Joy-Con held sideways, rail up: the face buttons as Nintendo places
 * them (right = A, bottom = B, top = X, left = Y) and the stick turned a
 * quarter with the controller. */
static void nx_sideways(u32 style, u64 *b, HidAnalogStickState *stick,
                        HidAnalogStickState l, HidAnalogStickState r)
{
    u64 in = *b, out = 0;
    s32 x, y;

    if (style & HidNpadStyleTag_NpadJoyLeft) {
        /* turned anticlockwise: Down is on the right, Left at the bottom */
        if (in & HidNpadButton_Down)   out |= HidNpadButton_A;
        if (in & HidNpadButton_Left)   out |= HidNpadButton_B;
        if (in & HidNpadButton_Right)  out |= HidNpadButton_X;
        if (in & HidNpadButton_Up)     out |= HidNpadButton_Y;
        if (in & HidNpadButton_LeftSL) out |= HidNpadButton_ZL;
        if (in & HidNpadButton_LeftSR) out |= HidNpadButton_ZR;
        if (in & HidNpadButton_Minus)  out |= HidNpadButton_Plus;
        if (in & HidNpadButton_StickL) out |= HidNpadButton_StickL;
        x = s_rotate ? -l.y : l.x;
        y = s_rotate ?  l.x : l.y;
    } else {
        /* turned clockwise: X is on the right, A at the bottom */
        if (in & HidNpadButton_X)       out |= HidNpadButton_A;
        if (in & HidNpadButton_A)       out |= HidNpadButton_B;
        if (in & HidNpadButton_Y)       out |= HidNpadButton_X;
        if (in & HidNpadButton_B)       out |= HidNpadButton_Y;
        if (in & HidNpadButton_RightSL) out |= HidNpadButton_ZL;
        if (in & HidNpadButton_RightSR) out |= HidNpadButton_ZR;
        if (in & HidNpadButton_Plus)    out |= HidNpadButton_Plus;
        if (in & HidNpadButton_StickR)  out |= HidNpadButton_StickL;
        x = s_rotate ?  r.y : r.x;
        y = s_rotate ? -r.x : r.y;
    }
    if (x < -32767) x = -32767;
    if (y < -32767) y = -32767;
    stick->x = x;
    stick->y = y;
    *b = out;
}

static int stick_mag(HidAnalogStickState s)
{
    return (s.x < 0 ? -s.x : s.x) + (s.y < 0 ? -s.y : s.y);
}

__attribute__((weak)) int  defjam_mod_menu_is_open(void) { return 0; }
__attribute__((weak)) int  defjam_mod_menu_blocks_input(void) { return defjam_mod_menu_is_open(); }
__attribute__((weak)) void defjam_mod_menu_notify_close_btns_released(void) {}

static int s_rumble_disabled = -1;

int xbox_nx_get_rumble(void)
{
    if (s_rumble_disabled < 0) {
        const char *e = getenv("RECOMP_RUMBLE");
        s_rumble_disabled = (e && strcmp(e, "0") == 0) ? 1 : 0;
    }
    return !s_rumble_disabled;
}

void xbox_nx_set_rumble(int on)
{
    s_rumble_disabled = on ? 0 : 1;
}

int xbox_nx_get_nintendo_layout(void)
{
    if (!s_ready) {
        const char *layout = getenv("RECOMP_PAD_LAYOUT");
        return (layout && strcmp(layout, "position") == 0) ? 0 : 1;
    }
    return s_positional ? 0 : 1;
}

void xbox_nx_set_nintendo_layout(int on)
{
    s_positional = on ? 0 : 1;
}

int xbox_nx_get_handheld_split(void)
{
    if (!s_ready) {
        const char *e = getenv("RECOMP_HANDHELD_SPLIT");
        return (e && strcmp(e, "1") == 0) ? 1 : 0;
    }
    return s_handheld_split;
}

void xbox_nx_set_handheld_split(int on)
{
    s_handheld_split = on ? 1 : 0;
}

int xbox_nx_pad_read(unsigned port, uint16_t *digital, uint8_t analog[8],
                     int16_t thumbs[4])
{
    u64 b = 0;
    HidAnalogStickState l = {0}, r = {0};
    unsigned mask[NX_PADS];
    int i;

    if (port >= NX_PADS)
        return 0;
    mutexLock(&s_lock);
    if (!s_ready)
        nx_pad_init();
    nx_assign(mask);
    for (i = 0; i < NX_SRCS; i++) {
        PadState *pad = &s_src[i];
        u64 sb;
        u32 style;
        HidAnalogStickState sl, sr;

        if (!(mask[port] & (1u << i)))
            continue;
        padUpdate(pad);
        sb = padGetButtons(pad);
        sl = padGetStickPos(pad, 0);
        sr = padGetStickPos(pad, 1);
        style = padGetStyleSet(pad);
        /* A single Joy-Con (single mode): sideways, one stick. */
        if (!(style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld
                       | HidNpadStyleTag_NpadJoyDual))
                && (style & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight))) {
            nx_sideways(style, &sb, &sl, sl, sr);
            sr.x = sr.y = 0;
        }
        /* Two slots on one player: buttons of both, the stick moved more. */
        b |= sb;
        if (stick_mag(sl) > stick_mag(l)) l = sl;
        if (stick_mag(sr) > stick_mag(r)) r = sr;
    }
    mutexUnlock(&s_lock);

    if (!mask[port])
        return 0;

    if (defjam_mod_menu_blocks_input()) {
        *digital = 0;
        memset(analog, 0, 8);
        memset(thumbs, 0, 4 * sizeof(int16_t));
        return 1;
    }

    *digital = 0;
    if (b & HidNpadButton_Up)     *digital |= 0x0001;
    if (b & HidNpadButton_Down)   *digital |= 0x0002;
    if (b & HidNpadButton_Left)   *digital |= 0x0004;
    if (b & HidNpadButton_Right)  *digital |= 0x0008;
    if (b & HidNpadButton_Plus)   *digital |= 0x0010;   /* Start */
    if (b & HidNpadButton_Minus)  *digital |= 0x0020;   /* Back */
    if (b & HidNpadButton_StickL) *digital |= 0x0040;
    if (b & HidNpadButton_StickR) *digital |= 0x0080;

    memset(analog, 0, 8);
    if (s_positional) {
        analog[NX_XBOX_A] = (b & HidNpadButton_B)  ? 255 : 0;
        analog[NX_XBOX_B] = (b & HidNpadButton_A)  ? 255 : 0;
        analog[NX_XBOX_X] = (b & HidNpadButton_Y)  ? 255 : 0;
        analog[NX_XBOX_Y] = (b & HidNpadButton_X)  ? 255 : 0;
    } else {
        analog[NX_XBOX_A] = (b & HidNpadButton_A)  ? 255 : 0;
        analog[NX_XBOX_B] = (b & HidNpadButton_B)  ? 255 : 0;
        analog[NX_XBOX_X] = (b & HidNpadButton_X)  ? 255 : 0;
        analog[NX_XBOX_Y] = (b & HidNpadButton_Y)  ? 255 : 0;
    }
    analog[NX_XBOX_BLACK] = (b & HidNpadButton_R)  ? 255 : 0;
    analog[NX_XBOX_WHITE] = (b & HidNpadButton_L)  ? 255 : 0;
    analog[NX_XBOX_LT]    = (b & HidNpadButton_ZL) ? 255 : 0;
    analog[NX_XBOX_RT]    = (b & HidNpadButton_ZR) ? 255 : 0;

    /* libnx sticks are +-32767 with +y up, the Xbox's convention too. */
    thumbs[0] = (int16_t)l.x;
    thumbs[1] = (int16_t)l.y;
    thumbs[2] = (int16_t)r.x;
    thumbs[3] = (int16_t)r.y;
    return 1;
}

/* Vibration handles for one input source, re-fetched when its style changes
 * (Joy-Con pair swapped for a Pro Controller, say). */
typedef struct {
    HidNpadIdType            id;
    u32                      style;     /* HidNpadStyleTag, 0 = none */
    s32                      count;
    HidVibrationDeviceHandle handles[2];
} NxRumbleTarget;

static int nx_rumble_refresh(NxRumbleTarget *t, int active)
{
    u32 styles = active ? hidGetNpadStyleSet(t->id) : 0;
    u32 style = 0;
    s32 count = 2;

    if (t->id == HidNpadIdType_Handheld) {
        if (styles & HidNpadStyleTag_NpadHandheld) style = HidNpadStyleTag_NpadHandheld;
    } else if (styles & HidNpadStyleTag_NpadFullKey) {
        style = HidNpadStyleTag_NpadFullKey;
    } else if (styles & HidNpadStyleTag_NpadJoyDual) {
        style = HidNpadStyleTag_NpadJoyDual;
    } else if (styles & HidNpadStyleTag_NpadJoyLeft) {
        style = HidNpadStyleTag_NpadJoyLeft;  count = 1;
    } else if (styles & HidNpadStyleTag_NpadJoyRight) {
        style = HidNpadStyleTag_NpadJoyRight; count = 1;
    }
    if (style != t->style) {
        t->style = style;
        t->count = 0;
        if (style && R_SUCCEEDED(hidInitializeVibrationDevices(t->handles,
                                        count, t->id, (HidNpadStyleTag)style)))
            t->count = count;
    }
    return t->count;
}

void xbox_nx_pad_rumble(unsigned port, uint16_t left, uint16_t right)
{
    static NxRumbleTarget targets[NX_SRCS] = {
        { HidNpadIdType_Handheld, 0, 0, {{0}} },
        { HidNpadIdType_No1,      0, 0, {{0}} },
        { HidNpadIdType_No2,      0, 0, {{0}} },
        { HidNpadIdType_No3,      0, 0, {{0}} },
        { HidNpadIdType_No4,      0, 0, {{0}} },
    };
    HidVibrationDeviceHandle handles[2 * NX_SRCS];
    HidVibrationValue values[2 * NX_SRCS];
    HidVibrationValue v;
    unsigned mask[NX_PADS];
    s32 n = 0;
    int i, k;

    if (port >= NX_PADS)
        return;
    if (s_rumble_disabled < 0) {
        const char *e = getenv("RECOMP_RUMBLE");
        s_rumble_disabled = (e && strcmp(e, "0") == 0) ? 1 : 0;
    }
    if (s_rumble_disabled)
        return;

    mutexLock(&s_lock);
    if (!s_ready) {                       /* no pad read yet: nothing to shake */
        mutexUnlock(&s_lock);
        return;
    }
    nx_assign(mask);

    /* Standard HD rumble resonances: 160 Hz low band, 320 Hz high band. */
    v.amp_low   = (float)left  / 65535.0f;
    v.freq_low  = 160.0f;
    v.amp_high  = (float)right / 65535.0f;
    v.freq_high = 320.0f;
    for (i = 0; i < NX_SRCS; i++) {
        int c;
        if (!(mask[port] & (1u << i)))
            continue;
        c = nx_rumble_refresh(&targets[i], 1);
        for (k = 0; k < c; k++) {
            handles[n] = targets[i].handles[k];
            values[n] = v;
            n++;
        }
    }
    if (n)
        hidSendVibrationValues(handles, values, n);
    mutexUnlock(&s_lock);
}
#endif
