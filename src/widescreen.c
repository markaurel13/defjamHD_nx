/*
 * Widescreen (Hor+ 16:9) implementation for Def Jam: Fight for NY (Switch / Deko3D).
 *
 * Adapted from DefJamFFNY-recomp/src/patches/widescreen.c.
 */
#include "widescreen.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "recomp_types.h"

static float g_aspect = 0.0f;
static float g_k = 1.0f;
static float g_fov_cap = 150.0f;
static int   s_ws_hud_live = 0;

float ws_aspect(void) { return g_aspect; }
float ws_k(void)      { return g_k; }

int ws_is_enabled(void)
{
    return g_aspect > WS_DESIGN_ASPECT;
}

void ws_set_enabled(int on)
{
    const char *env_sf = getenv("RECOMP_WS_SIDE_FILL");
    int side_fill = (env_sf && *env_sf == '0') ? 0 : 1;
    setenv("RECOMP_WIDESCREEN", on ? "1" : "0", 1);
    if (on) {
        g_aspect = 16.0f / 9.0f;
        g_k = WS_DESIGN_ASPECT / g_aspect;
        nv2a_ws_configure(g_k, 1.0f);
        nv2a_ws_set_side_fill(side_fill);
        nv2a_ws_set_left_tag((float)WS_MENU_LEFT_TAG);
        fprintf(stderr, "[WS] native Hor+ widescreen ON (runtime): k=%.4f\n", g_k);
    } else {
        g_aspect = 0.0f;
        g_k = 1.0f;
        nv2a_ws_configure(1.0f, 1.0f);
        nv2a_ws_set_side_fill(0);
        nv2a_ws_set_left_tag(0.0f);
        fprintf(stderr, "[WS] widescreen OFF (4:3, runtime)\n");
    }
}

/* Weak no-op defaults so non-Deko3D targets still link cleanly. */
__attribute__((weak)) void nv2a_ws_configure(float k, float hud_reach) { (void)k; (void)hud_reach; }
__attribute__((weak)) void nv2a_ws_hud_heartbeat(int bottom_rows)      { (void)bottom_rows; }
__attribute__((weak)) void nv2a_ws_set_left_tag(float y_offset)        { (void)y_offset; }
__attribute__((weak)) void nv2a_ws_set_side_fill(int on)               { (void)on; }

float ws_init(void)
{
    const char *env_ws = getenv("RECOMP_WIDESCREEN");
    const char *env_ar = getenv("RECOMP_WS_ASPECT");
    const char *env_sf = getenv("RECOMP_WS_SIDE_FILL");
    int side_fill = (env_sf && *env_sf == '0') ? 0 : 1;
    float a = 0.0f;

    if (env_ar && atof(env_ar) > 0.0) {
        a = (float)atof(env_ar);
    } else if (env_ws && *env_ws == '1') {
        a = 16.0f / 9.0f;
    }

    if (a <= WS_DESIGN_ASPECT)
        a = 0.0f;

    g_aspect = a;
    g_k = (a > 0.0f) ? (WS_DESIGN_ASPECT / a) : 1.0f;

    if (a > 0.0f) {
        float reach = (a > 16.0f / 9.0f * 1.01f) ? ((16.0f / 9.0f) / a) : 1.0f;
        nv2a_ws_configure(g_k, reach);
        nv2a_ws_set_side_fill(side_fill);
        nv2a_ws_set_left_tag((float)WS_MENU_LEFT_TAG);
        fprintf(stderr, "[WS] native Hor+ widescreen ON: aspect=%.4f k=%.4f sides=%s fov_cap=%.0f\n",
                a, g_k, side_fill ? "blur" : "black", g_fov_cap);
    } else {
        nv2a_ws_configure(1.0f, 1.0f);
        nv2a_ws_set_side_fill(0);
        nv2a_ws_set_left_tag(0.0f);
        fprintf(stderr, "[WS] widescreen OFF (4:3)\n");
    }
    return a;
}

/* Song notification (feloader.apt `chyron` clip, adapted from DefJamFFNY-recomp). */
#define WS_FELOADER_Y_AT       0xCD1Fu
#define WS_FELOADER_WINDOW_AT  0xCD10u
#define WS_FELOADER_WINDOW_LEN 18u
#define WS_FELOADER_WINDOW_FNV 0xB6C9DEB3u
#define WS_CHYRON_Y            385

static int g_apt_feloader = 0;

static int guest_name_is(uint32_t s, const char *want)
{
    uint32_t i, base = 0;
    for (i = 0; i < 256 && MEM8(s + i); i++)
        if (MEM8(s + i) == '/' || MEM8(s + i) == '\\')
            base = i + 1;
    for (i = 0; want[i]; i++) {
        uint8_t c = MEM8(s + base + i);
        if (c >= 'A' && c <= 'Z')
            c = (uint8_t)(c - 'A' + 'a');
        if (c != (uint8_t)want[i])
            return 0;
    }
    return MEM8(s + base + i) == 0;
}

void ws_apt_load_begin(uint32_t name)
{
    g_apt_feloader = (g_k < 1.0f) && name && guest_name_is(name, "feloader");
}

void ws_apt_load_done(uint32_t apt)
{
    static const char magic[] = "Apt Data";
    uint32_t h = 0x811C9DC5u, i;
    int y;
    if (!g_apt_feloader)
        return;
    g_apt_feloader = 0;
    for (i = 0; i < 8; i++)
        if (!apt || MEM8(apt + i) != (uint8_t)magic[i])
            return;
    y = (int16_t)(MEM8(apt + WS_FELOADER_Y_AT) | (MEM8(apt + WS_FELOADER_Y_AT + 1) << 8));
    for (i = 0; i < WS_FELOADER_WINDOW_LEN; i++) {
        uint32_t at = WS_FELOADER_WINDOW_AT + i;
        uint8_t b = (at == WS_FELOADER_Y_AT)     ? (uint8_t)(WS_CHYRON_Y & 0xFF)
                  : (at == WS_FELOADER_Y_AT + 1) ? (uint8_t)(WS_CHYRON_Y >> 8)
                  : MEM8(apt + at);
        h = (h ^ b) * 0x01000193u;
    }
    if (h == WS_FELOADER_WINDOW_FNV && y == WS_CHYRON_Y + WS_MENU_LEFT_TAG)
        return;
    if (h != WS_FELOADER_WINDOW_FNV || y != WS_CHYRON_Y) {
        fprintf(stderr, "[WS] song notification: feloader.apt at %08X is not the known build (%08X, y %d); left centred\n",
                apt, h, y);
        return;
    }
    y += WS_MENU_LEFT_TAG;
    MEM8(apt + WS_FELOADER_Y_AT)     = (uint8_t)(y & 0xFF);
    MEM8(apt + WS_FELOADER_Y_AT + 1) = (uint8_t)((y >> 8) & 0xFF);
    fprintf(stderr, "[WS] song notification: anchored left (feloader.apt %08X)\n", apt);
}

float ws_widen_fov(float fov_deg, float from, float to, float cap)
{
    const double d2r = 3.14159265358979323846 / 180.0;
    double f;
    if (!(to > from))
        return fov_deg;
    f = 2.0 * atan(tan(fov_deg * d2r * 0.5) * (to / from)) / d2r;
    if (f > cap)
        f = cap;
    return (float)f;
}

void ws_view_params(uint32_t vp, uint32_t mode, uint32_t pfov, uint32_t pasp, uint32_t py, uint32_t ph)
{
    float fov = MEMF(vp + 0x0C);
    float x   = MEMF(vp + 0x14);
    float y   = MEMF(vp + 0x18);
    float w   = MEMF(vp + 0x1C);
    float h   = MEMF(vp + 0x20);
    float a   = g_aspect;
    int full  = (x <= 0.5f && w >= 639.5f);
    static unsigned logged[3];

    if (mode > 2)
        return;

    if (mode == 2) {
        MEMF(pfov) = fov;
        if (a > 0.0f && !full)
            MEMF(pasp) = (float)((double)w / (double)g_k / (double)h);
        else
            MEMF(pasp) = (float)((double)w / (double)h);
        MEMF(py) = y;
        MEMF(ph) = h;
    } else if (mode == 1) {
        /* Cutscenes: authored 16:9 framing (640x360 letterbox at 4:3). */
        if (a <= 0.0f) {
            MEMF(pfov) = fov;
            MEM32(pasp) = 0x3FE38E39u; /* 16/9 */
            MEMF(py) = (float)((double)h * 0.25 * 0.5 + (double)y);
            MEMF(ph) = (float)((double)h - (double)h * 0.25);
        } else if (a >= WS_CUTSCENE_ASPECT) {
            MEMF(pfov) = ws_widen_fov(fov, WS_CUTSCENE_ASPECT, a, g_fov_cap);
            MEMF(pasp) = a;
            MEMF(py) = y;
            MEMF(ph) = h;
        } else {
            float hh = h * (a / WS_CUTSCENE_ASPECT);
            MEMF(pfov) = fov;
            MEM32(pasp) = 0x3FE38E39u;
            MEMF(py) = y + (h - hh) * 0.5f;
            MEMF(ph) = hh;
        }
    } else {
        if (a > 0.0f && full) {
            MEMF(pfov) = ws_widen_fov(fov, WS_DESIGN_ASPECT, a, g_fov_cap);
            MEMF(pasp) = a;
        } else {
            MEMF(pfov) = fov;
            MEM32(pasp) = 0x3FAAAAABu; /* 4/3 */
        }
        MEMF(py) = y;
        MEMF(ph) = h;
    }

    if (a > 0.0f && logged[mode]++ < 4)
        fprintf(stderr, "[WS] view mode %u %s: fov %.2f -> %.2f, aspect %.4f, y %.1f h %.1f\n",
                mode, full ? "full" : "sub", fov, MEMF(pfov), MEMF(pasp), MEMF(py), MEMF(ph));
}

void ws_view_rect_enter(uint32_t esp)
{
    float x = MEMF(esp + 4);
    float w = MEMF(esp + 12);
    static unsigned logged;
    if (g_aspect <= 0.0f || (x <= 0.5f && w >= 639.5f))
        return;
    MEMF(esp + 4)  = 320.0f + (x - 320.0f) * g_k;
    MEMF(esp + 12) = w * g_k;
    if (logged++ < 8)
        fprintf(stderr, "[WS] sub-view rect x %.1f w %.1f -> x %.1f w %.1f\n",
                x, w, MEMF(esp + 4), MEMF(esp + 12));
}

static void ws_send_hud_heartbeat(void)
{
    uint32_t i, fighters = 0;
    for (i = 0; i < 4; i++) {
        if (MEM32(0x340D70u + i * 0xC8u) != 0 &&
            (MEM8(0x340D70u + i * 0xC8u + 0xC0u) & 8u) == 0)
            fighters++;
    }
    nv2a_ws_hud_heartbeat(fighters >= 3u);
}

void ws_fight_step(void)
{
    s_ws_hud_live = 1;
    ws_send_hud_heartbeat();
}

void ws_match_update(uint32_t match_obj)
{
    uint32_t state = MEM32(match_obj + 0x2D820u);
    if (state != 5u && state != 8u)
        s_ws_hud_live = 0;
}

void ws_fight_tick(void)
{
    if (s_ws_hud_live)
        ws_send_hud_heartbeat();
}
