/* In-game Switch Mod Menu styled after DefJamFFNY-recomp's pc_ui_theme.cpp.
 *
 * Palette & elements match pc_ui_theme.cpp:
 *   - Dark vignette + staggered brickwork
 *   - Left torn-edge parchment poster ("DEF JAM / FIGHT FOR NY / MOD MENU NX")
 *   - Right charcoal panel with crimson tabs + gold top overline
 *   - Switch native shared font via FreeType 2 (full UTF-8 Spanish accents)
 *   - Rendered on-demand into a 960x540 RGBA8 buffer (zero idle CPU cost)
 */
#include "mod_menu.h"

#ifdef __SWITCH__
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>

#include "unlock_ram.h"
#include "widescreen.h"
#include "song_cursor.h"

/* External live getters/setters implemented in nv2a_dk.c, switch_nx.c, xinput_nx.c */
__attribute__((weak)) int   nv2a_dk_get_fps_overlay(void) { return 0; }
__attribute__((weak)) void  nv2a_dk_set_fps_overlay(int on) { (void)on; }
__attribute__((weak)) int   nv2a_dk_get_af(void) { return 16; }
__attribute__((weak)) void  nv2a_dk_set_af(int af) { (void)af; }
__attribute__((weak)) float nv2a_dk_get_lod_bias(void) { return -0.25f; }
__attribute__((weak)) void  nv2a_dk_set_lod_bias(float bias) { (void)bias; }
__attribute__((weak)) float nv2a_dk_get_rcas(void) { return 0.35f; }
__attribute__((weak)) void  nv2a_dk_set_rcas(float strength) { (void)strength; }

__attribute__((weak)) int   switch_nx_get_gpu_mhz(void) { return 307; }
__attribute__((weak)) int   switch_nx_set_gpu_mhz(int mhz) { (void)mhz; return 0; }

__attribute__((weak)) int   xbox_nx_get_rumble(void) { return 1; }
__attribute__((weak)) void  xbox_nx_set_rumble(int on) { (void)on; }
__attribute__((weak)) int   xbox_nx_get_nintendo_layout(void) { return 1; }
__attribute__((weak)) void  xbox_nx_set_nintendo_layout(int on) { (void)on; }
__attribute__((weak)) int   xbox_nx_get_handheld_split(void) { return 0; }
__attribute__((weak)) void  xbox_nx_set_handheld_split(int on) { (void)on; }

#define CFG_PATH "sdmc:/switch/defjamx_re/modmenu.cfg"
#define CFG_TMP  "sdmc:/switch/defjamx_re/modmenu.cfg.tmp"

/* ABGR packed for little-endian DkImageFormat_RGBA8_Unorm */
static inline uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

/* Def Jam FFNY Recomp theme palette (pc_ui_theme.cpp) */
#define COL_BG_DARK      rgba( 14,  13,  12, 232)
#define COL_BRICK        rgba(115, 103,  80,  34)
#define COL_PANEL_BG     rgba( 22,  21,  19, 248)
#define COL_PANEL_BDR    rgba( 81,  75,  65, 255)
#define COL_CARD_BG      rgba( 36,  33,  30, 255)
#define COL_CARD_BDR     rgba( 62,  56,  49, 255)
#define COL_SEL_BG       rgba( 92,  41,  33, 255)
#define COL_TAB_IDLE     rgba( 41,  36,  31, 255)
#define COL_TAB_ACTIVE   rgba(141,  45,  42, 255)
#define COL_GOLD         rgba(214, 173,  82, 255)
#define COL_GOLD_SOFT    rgba(214, 173,  82,  95)
#define COL_TEXT         rgba(233, 223, 200, 255)
#define COL_TEXT_DIM     rgba(192, 183, 166, 255)
#define COL_TEXT_MUTED   rgba(146, 137, 122, 255)
#define COL_PAPER        rgba(233, 223, 200, 255)
#define COL_INK          rgba( 22,  21,  19, 255)
#define COL_GREEN        rgba( 74, 198, 114, 255)
#define COL_GREEN_BG     rgba( 26,  64,  38, 255)
#define COL_AMBER        rgba(232, 168,  60, 255)
#define COL_AMBER_BG     rgba( 78,  52,  16, 255)
#define COL_CRIMSON      rgba(168,  56,  52, 255)

static uint32_t s_fb[MOD_MENU_W * MOD_MENU_H];
static volatile int s_open = 0;
static volatile int s_swallow_close_btn = 0;
static volatile int s_dirty = 1;
static int s_tab = 0;
static int s_cursor[3] = { 0, 0, 0 };
static int s_unlock_cfg = 0;
static int s_ws_cfg = 1;

static int is_docked_mode(void)
{
#ifdef __SWITCH__
    return appletGetOperationMode() == AppletOperationMode_Console ? 1 : 0;
#else
    return 0;
#endif
}
static int s_boot_unlock_cfg = 0;
static int s_boot_ws_cfg = 1;
static int s_confirm_restart = 0;
static int s_confirm_sel = 0; /* 0 = Sí, 1 = No */
static volatile int s_restart_requested = 0;
static char s_nro_path[256] = "sdmc:/switch/defjamx_re/defjamx.nro";

static int needs_restart(void)
{
    return (s_unlock_cfg != s_boot_unlock_cfg) ||
           (s_ws_cfg != s_boot_ws_cfg);
}

void defjam_mod_menu_set_nro_path(const char *path)
{
    if (path && *path)
        snprintf(s_nro_path, sizeof(s_nro_path), "%s", path);
}

const char *defjam_mod_menu_get_nro_path(void)
{
    return s_nro_path;
}

int defjam_mod_menu_restart_requested(void)
{
    return s_restart_requested;
}

static void request_restart(void)
{
    /* Keep s_open = 1 so the game stays frozen and APU stays paused while
     * main() joins game_thread and tears down audio, Deko3D, and services. */
    fprintf(stderr, "[MODMENU] Restart requested (target=%s)\n", s_nro_path);
    fflush(stderr);
    s_restart_requested = 1;
}

static char s_toast[96];
static uint64_t s_toast_until_ms = 0;

/* Input state */
static uint64_t s_minus_hold_start_ms = 0;
static int s_minus_fired = 0;
static uint64_t s_prev_btns = 0;
static int s_nav_dir_prev = 0;
static uint64_t s_nav_next_ms = 0;

static uint64_t menu_now_ms(void)
{
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick()) / 1000000ull;
#else
    return 0;
#endif
}

static void show_toast(const char *msg, uint32_t ms)
{
    snprintf(s_toast, sizeof(s_toast), "%s", msg ? msg : "");
    s_toast_until_ms = menu_now_ms() + ms;
    s_dirty = 1;
}

/* ── Software rasterizer ─────────────────────────────────────────── */
static inline uint32_t blend_px(uint32_t dst, uint32_t src, uint8_t a)
{
    if (a == 255) return src;
    if (a == 0)   return dst;
    uint32_t inv = 255u - a;
    uint32_t r = ((src & 0xFFu) * a + (dst & 0xFFu) * inv) / 255u;
    uint32_t g = (((src >> 8) & 0xFFu) * a + ((dst >> 8) & 0xFFu) * inv) / 255u;
    uint32_t b = (((src >> 16) & 0xFFu) * a + ((dst >> 16) & 0xFFu) * inv) / 255u;
    uint32_t da = (dst >> 24) & 0xFFu;
    uint32_t oa = a + (da * inv) / 255u;
    return rgba((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)(oa > 255u ? 255u : oa));
}

static void fill_rect(int x, int y, int w, int h, uint32_t col)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > MOD_MENU_W ? MOD_MENU_W : x + w;
    int y1 = y + h > MOD_MENU_H ? MOD_MENU_H : y + h;
    uint8_t a = (uint8_t)(col >> 24);
    for (int py = y0; py < y1; py++) {
        uint32_t *row = s_fb + py * MOD_MENU_W;
        if (a == 255) {
            for (int px = x0; px < x1; px++) row[px] = col;
        } else {
            for (int px = x0; px < x1; px++) row[px] = blend_px(row[px], col, a);
        }
    }
}

static void stroke_rect(int x, int y, int w, int h, int t, uint32_t col)
{
    fill_rect(x, y, w, t, col);
    fill_rect(x, y + h - t, w, t, col);
    fill_rect(x, y, t, h, col);
    fill_rect(x + w - t, y, t, h, col);
}

static void fill_triangle(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t col)
{
    int minx = (int)floorf(fminf(x0, fminf(x1, x2)));
    int maxx = (int)ceilf(fmaxf(x0, fmaxf(x1, x2)));
    int miny = (int)floorf(fminf(y0, fminf(y1, y2)));
    int maxy = (int)ceilf(fmaxf(y0, fmaxf(y1, y2)));
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= MOD_MENU_W) maxx = MOD_MENU_W - 1;
    if (maxy >= MOD_MENU_H) maxy = MOD_MENU_H - 1;
    float denom = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2);
    if (fabsf(denom) < 0.0001f) return;
    uint8_t a = (uint8_t)(col >> 24);
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = ((y1 - y2) * (px - x2) + (x2 - x1) * (py - y2)) / denom;
            float w1 = ((y2 - y0) * (px - x2) + (x0 - x2) * (py - y2)) / denom;
            float w2 = 1.0f - w0 - w1;
            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                uint32_t *dst = &s_fb[y * MOD_MENU_W + x];
                *dst = (a == 255) ? col : blend_px(*dst, col, a);
            }
        }
    }
}

/* ── UTF-8 decoder ───────────────────────────────────────────────── */
static uint32_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)*p;
    if (!*s) return 0;
    if (*s < 0x80) { *p += 1; return *s; }
    if ((*s & 0xE0) == 0xC0 && s[1]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        *p += 2;
        return cp;
    }
    if ((*s & 0xF0) == 0xE0 && s[1] && s[2]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        *p += 3;
        return cp;
    }
    if ((*s & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
                      ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        *p += 4;
        return cp;
    }
    *p += 1;
    return '?';
}

/* ── FreeType 2 / Switch Shared Font ─────────────────────────────── */
#ifdef __SWITCH__
static int s_ft_ready = -1;
static FT_Library s_ft_lib = NULL;
static FT_Face s_ft_face = NULL;
static PlFontData s_pl_font;
static int s_pl_inited = 0;

static int ft_ensure_init(void)
{
    if (s_ft_ready >= 0) return s_ft_ready;
    s_ft_ready = 0;
    Result rc = plInitialize(PlServiceType_User);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[MODMENU] plInitialize failed (0x%X)\n", rc);
        return 0;
    }
    s_pl_inited = 1;
    rc = plGetSharedFontByType(&s_pl_font, PlSharedFontType_Standard);
    if (R_FAILED(rc) || !s_pl_font.address || s_pl_font.size == 0) {
        fprintf(stderr, "[MODMENU] plGetSharedFontByType failed (0x%X)\n", rc);
        return 0;
    }
    if (FT_Init_FreeType(&s_ft_lib) != 0) {
        fprintf(stderr, "[MODMENU] FT_Init_FreeType failed\n");
        return 0;
    }
    if (FT_New_Memory_Face(s_ft_lib, (const FT_Byte *)s_pl_font.address,
                           (FT_Long)s_pl_font.size, 0, &s_ft_face) != 0) {
        fprintf(stderr, "[MODMENU] FT_New_Memory_Face failed\n");
        return 0;
    }
    fprintf(stderr, "[MODMENU] Switch System Font loaded (%u bytes)\n", (unsigned)s_pl_font.size);
    s_ft_ready = 1;
    return 1;
}

static int measure_text(const char *txt, int px_size)
{
    if (!txt || !*txt) return 0;
    if (!ft_ensure_init()) return (int)strlen(txt) * (px_size * 3 / 5);
    FT_Set_Pixel_Sizes(s_ft_face, 0, (FT_UInt)px_size);
    int w = 0;
    const char *p = txt;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        if (FT_Load_Char(s_ft_face, cp, FT_LOAD_DEFAULT) == 0)
            w += (int)(s_ft_face->glyph->advance.x >> 6);
    }
    return w;
}

static void draw_text(int x, int y_top, int px_size, uint32_t col, const char *txt)
{
    if (!txt || !*txt) return;
    if (!ft_ensure_init()) return;
    FT_Set_Pixel_Sizes(s_ft_face, 0, (FT_UInt)px_size);
    int baseline = y_top + (int)(s_ft_face->size->metrics.ascender >> 6);
    int pen_x = x;
    uint8_t base_a = (uint8_t)(col >> 24);
    const char *p = txt;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        if (FT_Load_Char(s_ft_face, cp, FT_LOAD_RENDER) != 0)
            continue;
        FT_GlyphSlot g = s_ft_face->glyph;
        FT_Bitmap *bm = &g->bitmap;
        int gx = pen_x + g->bitmap_left;
        int gy = baseline - g->bitmap_top;
        for (unsigned r = 0; r < bm->rows; r++) {
            int dy = gy + (int)r;
            if (dy < 0 || dy >= MOD_MENU_H) continue;
            uint32_t *row = s_fb + dy * MOD_MENU_W;
            const uint8_t *src = bm->buffer + r * (unsigned)abs(bm->pitch);
            for (unsigned c = 0; c < bm->width; c++) {
                int dx = gx + (int)c;
                if (dx < 0 || dx >= MOD_MENU_W) continue;
                uint8_t cov = src[c];
                if (!cov) continue;
                uint8_t a = (uint8_t)(((unsigned)cov * base_a) / 255u);
                row[dx] = blend_px(row[dx], col, a);
            }
        }
        pen_x += (int)(g->advance.x >> 6);
    }
}
#else
static int measure_text(const char *txt, int px_size)
{
    return txt ? (int)strlen(txt) * (px_size * 3 / 5) : 0;
}
static void draw_text(int x, int y_top, int px_size, uint32_t col, const char *txt)
{
    (void)x; (void)y_top; (void)px_size; (void)col; (void)txt;
}
#endif

static void draw_text_right(int x_right, int y_top, int px_size, uint32_t col, const char *txt)
{
    int w = measure_text(txt, px_size);
    draw_text(x_right - w, y_top, px_size, col, txt);
}

/* ── Option values & persistence ─────────────────────────────────── */
static const int kAfSteps[] = { 1, 2, 4, 8, 16 };
static const float kRcasSteps[] = { 0.0f, 0.25f, 0.35f, 0.50f, 0.75f, 1.0f };
static const float kLodSteps[] = { -0.50f, -0.25f, 0.0f, 0.25f };

static int mod_menu_is_es(void)
{
    static int s_cached = -1;
    if (s_cached >= 0)
        return s_cached;

    const char *ov = getenv("DEFJAM_LANG");
    if (ov && ov[0]) {
        if (strcasecmp(ov, "es") == 0 || strcasecmp(ov, "es-419") == 0 ||
            strcasecmp(ov, "spanish") == 0)
            s_cached = 1;
        else
            s_cached = 0;
        return s_cached;
    }

#ifdef __SWITCH__
    {
        SetLanguage sl = SetLanguage_ENUS;
        u64 lcode = 0;
        Result rc = setInitialize();
        if (R_SUCCEEDED(rc)) {
            if (R_SUCCEEDED(setGetSystemLanguage(&lcode)))
                setMakeLanguage(lcode, &sl);
            setExit();
            s_cached = (sl == SetLanguage_ES || sl == SetLanguage_ES419) ? 1 : 0;
            return s_cached;
        }
    }
#endif

    const char *active = getenv("DEFJAM_LANG_ACTIVE");
    s_cached = (active && strcasecmp(active, "es") == 0) ? 1 : 0;
    return s_cached;
}

static const char *kTabNamesEs[3] = { "MODS", "VIDEO", "SISTEMA" };
static const char *kTabNamesEn[3] = { "MODS", "VIDEO", "SYSTEM" };
static const int kTabCounts[3] = { 2, 5, 3 };

static int step_int(int cur, const int *arr, int n, int dir)
{
    int idx = 0;
    for (int i = 0; i < n; i++) {
        if (arr[i] == cur) { idx = i; break; }
    }
    idx = (idx + dir + n) % n;
    return arr[idx];
}

static float step_float(float cur, const float *arr, int n, int dir)
{
    int idx = 0;
    float best = 999.0f;
    for (int i = 0; i < n; i++) {
        float d = fabsf(arr[i] - cur);
        if (d < best) { best = d; idx = i; }
    }
    idx = (idx + dir + n) % n;
    return arr[idx];
}

void defjam_mod_menu_load_config(void)
{
    /* Automatic Portátil (480p) / Docked (540p) + SMAA 0.10 (optimized early-stencil + zero-copy) */
    setenv("DEFJAM_RT_HEIGHT", is_docked_mode() ? "540" : "480", 1);
    setenv("DEFJAM_SMAA", "1", 0);

    FILE *f = fopen(CFG_PATH, "r");
    if (!f) {
        const char *ws = getenv("RECOMP_WIDESCREEN");
        if (ws && *ws) s_ws_cfg = (*ws != '0') ? 1 : 0;
        const char *ua = getenv("DEFJAM_UNLOCK_ALL");
        if (!ua || !*ua) ua = getenv("RECOMP_UNLOCK_ALL");
        if (ua && *ua) s_unlock_cfg = (strcmp(ua, "0") != 0) ? 1 : 0;
        s_boot_unlock_cfg = s_unlock_cfg;
        s_boot_ws_cfg = s_ws_cfg;
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = '\0';
        char *val = eq + 1;
        size_t len = strlen(val);
        while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r'))
            val[--len] = '\0';
        if (strcmp(line, "af") == 0) {
            setenv("DEFJAM_AF", val, 1);
        } else if (strcmp(line, "rcas") == 0) {
            setenv("DEFJAM_RCAS", val, 1);
        } else if (strcmp(line, "lod_bias") == 0) {
            setenv("DEFJAM_LOD_BIAS", val, 1);
        } else if (strcmp(line, "widescreen") == 0) {
            s_ws_cfg = (strcmp(val, "0") != 0) ? 1 : 0;
            setenv("RECOMP_WIDESCREEN", s_ws_cfg ? "1" : "0", 1);
        } else if (strcmp(line, "gpu_mhz") == 0) {
            int m = atoi(val);
            if (m == 307 || m == 384 || m == 460)
                setenv("DEFJAM_GPU_MHZ", val, 1);
        } else if (strcmp(line, "rumble") == 0) {
            setenv("RECOMP_RUMBLE", val, 1);
        } else if (strcmp(line, "nintendo_layout") == 0) {
            setenv("RECOMP_PAD_LAYOUT", strcmp(val, "0") == 0 ? "position" : "label", 1);
        } else if (strcmp(line, "handheld_split") == 0) {
            setenv("RECOMP_HANDHELD_SPLIT", strcmp(val, "1") == 0 ? "1" : "0", 1);
        } else if (strcmp(line, "song_shortcuts") == 0) {
            setenv("DEFJAM_SONG_SHORTCUTS", val, 1);
        } else if (strcmp(line, "unlock_all") == 0) {
            s_unlock_cfg = (strcmp(val, "0") != 0) ? 1 : 0;
            setenv("DEFJAM_UNLOCK_ALL", s_unlock_cfg ? "1" : "0", 1);
        } else if (strcmp(line, "fps_overlay") == 0) {
            setenv("RECOMP_FPS_OVERLAY", val, 1);
        }
    }
    fclose(f);
    s_boot_unlock_cfg = s_unlock_cfg;
    s_boot_ws_cfg = s_ws_cfg;
    fprintf(stderr, "[MODMENU] Loaded %s\n", CFG_PATH);
}

static void save_config(void)
{
    /* Never persist Debug Labels to disk. */
    FILE *f = fopen(CFG_TMP, "w");
    if (!f) {
        fprintf(stderr, "[MODMENU] save failed: %s (errno=%d)\n", CFG_TMP, errno);
        return;
    }
    fprintf(f, "# Def Jam NX Mod Menu settings\n");
    fprintf(f, "unlock_all=%d\n", s_unlock_cfg);
    fprintf(f, "af=%d\n", nv2a_dk_get_af());
    fprintf(f, "rcas=%.2f\n", nv2a_dk_get_rcas());
    fprintf(f, "lod_bias=%.2f\n", nv2a_dk_get_lod_bias());
    fprintf(f, "widescreen=%d\n", s_ws_cfg);
    fprintf(f, "gpu_mhz=%d\n", switch_nx_get_gpu_mhz());
    fprintf(f, "rumble=%d\n", xbox_nx_get_rumble());
    fprintf(f, "nintendo_layout=%d\n", xbox_nx_get_nintendo_layout());
    fprintf(f, "handheld_split=%d\n", xbox_nx_get_handheld_split());
    fprintf(f, "song_shortcuts=%d\n", song_cursor_get_enabled());
    fprintf(f, "fps_overlay=%d\n", nv2a_dk_get_fps_overlay());
    fclose(f);
    /* Switch FatFs rename fails if destination already exists */
    remove(CFG_PATH);
    if (rename(CFG_TMP, CFG_PATH) != 0)
        fprintf(stderr, "[MODMENU] rename failed: %s (errno=%d)\n", CFG_PATH, errno);
}

static void activate_option(int tab, int row, int dir)
{
    int persist = 1;
    if (tab == 0) { /* MODS */
        switch (row) {
        case 0:
            s_unlock_cfg = !s_unlock_cfg;
            show_toast(mod_menu_is_es()
                ? "Reinicia el juego para aplicar."
                : "Restart the game to apply.", 3000);
            break;
        case 1:
            song_cursor_set_enabled(!song_cursor_get_enabled());
            break;
        }
    } else if (tab == 1) { /* VIDEO */
        switch (row) {
        case 0:
            nv2a_dk_set_fps_overlay(!nv2a_dk_get_fps_overlay());
            break;
        case 1:
            nv2a_dk_set_af(step_int(nv2a_dk_get_af(), kAfSteps, 5, dir));
            break;
        case 2:
            nv2a_dk_set_rcas(step_float(nv2a_dk_get_rcas(), kRcasSteps, 6, dir));
            break;
        case 3:
            nv2a_dk_set_lod_bias(step_float(nv2a_dk_get_lod_bias(), kLodSteps, 4, dir));
            break;
        case 4:
            s_ws_cfg = !s_ws_cfg;
            show_toast(mod_menu_is_es()
                ? "Reinicia el juego para aplicar."
                : "Restart the game to apply.", 3000);
            break;
        }
    } else if (tab == 2) { /* SISTEMA */
        switch (row) {
        case 0:
            xbox_nx_set_rumble(!xbox_nx_get_rumble());
            break;
        case 1:
            xbox_nx_set_nintendo_layout(!xbox_nx_get_nintendo_layout());
            break;
        case 2:
            xbox_nx_set_handheld_split(!xbox_nx_get_handheld_split());
            break;
        }
    }
    if (persist) save_config();
    s_dirty = 1;
}

/* ── Drawing the Def Jam FFNY Recomp theme ───────────────────────── */
static void get_row_info(int tab, int row, const char **label, char *val, size_t val_cap,
                         const char **desc, int *is_on, int *is_action)
{
    int es = mod_menu_is_es();
    *is_on = 0;
    *is_action = 0;
    val[0] = '\0';

    if (tab == 0) {
        switch (row) {
        case 0: {
            int on = s_unlock_cfg;
            *label = es ? "Desbloquear todo" : "Unlock All";
            if (s_unlock_cfg != s_boot_unlock_cfg)
                snprintf(val, val_cap, "%s *", on ? "ON" : "OFF");
            else
                snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "Desbloquea los 74 luchadores, escenarios y 10.000 pts solo en RAM. "
                  "No toca tu partida en la SD (* requiere reiniciar)."
                : "Unlocks all 74 fighters, venues and 10,000 pts in RAM only. "
                  "Does not modify your SD save (* restart required).";
            *is_on = on;
            break;
        }
        case 1: {
            int on = song_cursor_get_enabled();
            *label = es ? "Atajos de Canciones (R3 + D-Pad)" : "Song Shortcuts (R3 + D-Pad)";
            snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "Permite saltar (R3+Der) o reiniciar (R3+Izq) la canción en menús y combates."
                : "Skip (R3+Right) or restart (R3+Left) the current song in menus and fights.";
            *is_on = on;
            break;
        }
        }
    } else if (tab == 1) {
        switch (row) {
        case 0: {
            int on = nv2a_dk_get_fps_overlay();
            *label = es ? "Contador FPS" : "FPS Counter";
            snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "Muestra FPS y milisegundos en la esquina superior (atajo: L+R+Abajo)."
                : "Shows FPS and frame time in the top corner (shortcut: L+R+Down).";
            *is_on = on;
            break;
        }
        case 1:
            *label = es ? "Filtro Anisotrópico (AF)" : "Anisotropic Filtering (AF)";
            snprintf(val, val_cap, "%dx", nv2a_dk_get_af());
            *desc = es
                ? "Mejora la nitidez de texturas en ángulos inclinados. Aplicado en vivo."
                : "Improves texture sharpness at steep angles. Applied live.";
            break;
        case 2: {
            float rc = nv2a_dk_get_rcas();
            *label = es ? "Nitidez RCAS" : "RCAS Sharpness";
            if (rc <= 0.01f) snprintf(val, val_cap, "OFF");
            else snprintf(val, val_cap, "%.2f", rc);
            *desc = es
                ? "Filtro de enfoque AMD FidelityFX RCAS en el pase final."
                : "AMD FidelityFX RCAS sharpening filter on the final pass.";
            *is_on = (rc > 0.01f);
            break;
        }
        case 3:
            *label = "Mipmap LOD Bias";
            snprintf(val, val_cap, "%+.2f", nv2a_dk_get_lod_bias());
            *desc = es
                ? "Ajusta la nitidez de mipmaps. Valores negativos dan texturas más definidas."
                : "Adjusts mipmap sharpness. Negative values produce crisper textures.";
            break;
        case 4: {
            int on = s_ws_cfg;
            *label = "Widescreen 16:9";
            if (s_ws_cfg != s_boot_ws_cfg)
                snprintf(val, val_cap, "%s *", on ? "ON" : "OFF");
            else
                snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "Alterna entre pantalla panorámica 16:9 nativa y el formato 4:3 original (* requiere reiniciar)."
                : "Switches between native 16:9 widescreen and original 4:3 aspect ratio (* restart required).";
            *is_on = on;
            break;
        }
        }
    } else {
        switch (row) {
        case 0: {
            int on = xbox_nx_get_rumble();
            *label = es ? "Vibración (HD Rumble)" : "Rumble (HD Rumble)";
            snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "Activa o desactiva la vibración de los Joy-Con / Pro Controller."
                : "Enables or disables Joy-Con / Pro Controller vibration.";
            *is_on = on;
            break;
        }
        case 1: {
            int nin = xbox_nx_get_nintendo_layout();
            *label = es ? "Disposición Botones" : "Button Layout";
            snprintf(val, val_cap, "%s", nin ? "Nintendo" : "Xbox");
            *desc = es
                ? "Nintendo usa las letras A/B/X/Y de la consola. Xbox intercambia A↔B y X↔Y."
                : "Nintendo matches the console A/B/X/Y labels. Xbox swaps A↔B and X↔Y.";
            break;
        }
        case 2: {
            int on = xbox_nx_get_handheld_split();
            *label = es ? "Handheld + Externo (2P)" : "Handheld + External (2P)";
            snprintf(val, val_cap, "%s", on ? "ON" : "OFF");
            *desc = es
                ? "OFF: los controles integrados y el primer control externo comparten P1. "
                  "ON: la Switch es P1 y el control externo es P2."
                : "OFF: built-in controls and the first external controller share P1. "
                  "ON: Switch is P1 and the external controller is P2.";
            *is_on = on;
            break;
        }
        }
    }
}

static int draw_wrapped_text(int x, int y, int max_w, int max_y, int px_size, int line_h,
                             uint32_t col, const char *txt)
{
    int line_y = y;
    const char *p = txt;
    while (p && *p && line_y + px_size <= max_y) {
        while (*p == ' ') p++;
        if (!*p) break;
        char line[128];
        size_t len = 0;
        size_t last_space = 0;
        size_t prev_len = 0;
        const char *q = p;
        int wrapped = 0;
        while (*q && len < sizeof(line) - 5) {
            if (*q == ' ') last_space = len;
            prev_len = len;
            const char *next = q;
            (void)utf8_next(&next);
            size_t clen = (size_t)(next - q);
            memcpy(line + len, q, clen);
            len += clen;
            line[len] = '\0';
            if (measure_text(line, px_size) > max_w) {
                if (last_space > 0) {
                    line[last_space] = '\0';
                    p += last_space;
                } else if (prev_len > 0) {
                    line[prev_len] = '\0';
                    p += prev_len;
                } else {
                    p = next;
                }
                wrapped = 1;
                break;
            }
            q = next;
        }
        if (!wrapped)
            p = q;
        draw_text(x, line_y, px_size, col, line);
        line_y += line_h;
    }
    return line_y;
}

static void render_menu(void)
{
    /* 1. Dark vignette background */
    fill_rect(0, 0, MOD_MENU_W, MOD_MENU_H, COL_BG_DARK);

    /* 2. Staggered brickwork (pc_ui_theme.cpp: 118x46 bricks) */
    const int bw = 118, bh = 46;
    for (int row = 0; row * bh < MOD_MENU_H; row++) {
        int off = (row & 1) ? (bw / 2) : 0;
        for (int col = -1; col * bw < MOD_MENU_W + bw; col++) {
            stroke_rect(col * bw + off, row * bh, bw, bh, 1, COL_BRICK);
        }
    }

    /* 3. Left torn-edge parchment poster */
    const int px = 28, py = 28, pw = 236, ph = 484;
    const int tear_h = 12;
    fill_rect(px + 6, py + 6, pw, ph - tear_h, rgba(0, 0, 0, 120)); /* subtle drop shadow */
    fill_rect(px, py, pw, ph - tear_h, COL_PAPER);
    for (int i = 0; i < 9; i++) {
        float x0 = (float)px + (float)pw * (float)i / 9.0f;
        float w  = (float)pw / 9.0f;
        float tip_y = (float)(py + ph - (i % 3) * 3);
        fill_triangle(x0, (float)(py + ph - tear_h),
                      x0 + w, (float)(py + ph - tear_h),
                      x0 + w * 0.42f, tip_y, COL_PAPER);
    }

    draw_text(px + 20, py + 22, 24, COL_INK, "DEF JAM");
    fill_rect(px + 20, py + 54, 110, 4, COL_INK);
    draw_text(px + 20, py + 72, 46, COL_INK, "FIGHT");
    draw_text(px + 20, py + 120, 46, COL_INK, "FOR NY");
    fill_rect(px + 20, py + 178, pw - 40, 2, rgba(22, 21, 19, 90));
    draw_text(px + 20, py + 190, 18, rgba(141, 45, 42, 255), "MOD MENU NX");
    draw_text(px + 20, py + 216, 13, rgba(65, 58, 48, 255), "THE STREETS ARE WAITING.");

    /* Box position on the left poster for the focused option description / toast */
    const int bx = px + 18, by = py + 266, bw_card = pw - 36, bh_card = 152;
    fill_rect(bx, by, bw_card, bh_card, rgba(28, 25, 22, 240));
    stroke_rect(bx, by, bw_card, bh_card, 2, COL_GOLD_SOFT);
    fill_rect(bx, by, bw_card, 3, COL_GOLD);

    int es = mod_menu_is_es();
    const char *const *tab_names = es ? kTabNamesEs : kTabNamesEn;

    draw_text(px + 20, py + 436, 12, rgba(65, 58, 48, 255),
              es ? "Mantener (-) 1s: Abrir/Cerrar" : "Hold (-) 1s: Open/Close");

    /* 4. Right settings panel */
    const int rx = 286, ry = 28, rw = MOD_MENU_W - rx - 28, rh = 484;
    fill_rect(rx, ry, rw, rh, COL_PANEL_BG);
    stroke_rect(rx, ry, rw, rh, 2, COL_PANEL_BDR);

    /* Tabs */
    const int tab_y = ry + 16, tab_h = 40, tab_gap = 8;
    const int tab_w = (rw - 32 - tab_gap * 2) / 3;
    for (int t = 0; t < 3; t++) {
        int tx = rx + 16 + t * (tab_w + tab_gap);
        int active = (t == s_tab);
        fill_rect(tx, tab_y, tab_w, tab_h, active ? COL_TAB_ACTIVE : COL_TAB_IDLE);
        stroke_rect(tx, tab_y, tab_w, tab_h, 1, active ? COL_GOLD : COL_PANEL_BDR);
        if (active)
            fill_rect(tx, tab_y, tab_w, 3, COL_GOLD);
        int tw = measure_text(tab_names[t], 17);
        draw_text(tx + (tab_w - tw) / 2, tab_y + 10, 17,
                  active ? COL_TEXT : COL_TEXT_DIM, tab_names[t]);
    }

    /* Option rows */
    int count = kTabCounts[s_tab];
    const int row_x = rx + 16, row_w = rw - 32;
    const int row_h = (count > 6) ? 44 : 50;
    const int row_gap = (count > 6) ? 7 : 9;
    const int pill_h = (count > 6) ? 28 : (row_h - 20);
    const int rows_y0 = tab_y + tab_h + 18;
    const char *sel_label = "";
    const char *sel_desc = "";

    for (int i = 0; i < count; i++) {
        const char *label = "", *desc = "";
        char val[48];
        int is_on = 0, is_action = 0;
        get_row_info(s_tab, i, &label, val, sizeof(val), &desc, &is_on, &is_action);

        int sel = (i == s_cursor[s_tab]);
        if (sel) {
            sel_label = label;
            sel_desc = desc;
        }

        int oy = rows_y0 + i * (row_h + row_gap);
        fill_rect(row_x, oy, row_w, row_h, sel ? COL_SEL_BG : COL_CARD_BG);
        stroke_rect(row_x, oy, row_w, row_h, 1, sel ? COL_GOLD : COL_CARD_BDR);
        if (sel)
            fill_rect(row_x, oy, 4, row_h, COL_GOLD);

        draw_text(row_x + 16, oy + (row_h - 17) / 2, 17, sel ? COL_TEXT : COL_TEXT_DIM, label);

        /* Right value pill */
        uint32_t pill_bg = is_action ? COL_CRIMSON : (is_on ? COL_GREEN_BG : rgba(28, 25, 22, 255));
        uint32_t pill_fg = is_action ? COL_TEXT : (is_on ? COL_GREEN : COL_GOLD);
        uint32_t pill_bd = is_action ? COL_GOLD : (is_on ? COL_GREEN : COL_GOLD_SOFT);
        int vw = measure_text(val, 15);
        int pw_pill = vw + 26;
        if (pw_pill < 76) pw_pill = 76;
        int px_pill = row_x + row_w - pw_pill - 12;
        int py_pill = oy + (row_h - pill_h) / 2;
        fill_rect(px_pill, py_pill, pw_pill, pill_h, pill_bg);
        stroke_rect(px_pill, py_pill, pw_pill, pill_h, 1, pill_bd);
        draw_text(px_pill + (pw_pill - vw) / 2, py_pill + (pill_h - 15) / 2, 15, pill_fg, val);
    }

    /* Draw description / toast wrapped inside the left poster card */
    uint64_t now = menu_now_ms();
    int is_toast = (s_toast[0] && now < s_toast_until_ms);
    const char *box_title = is_toast ? (es ? "AVISO" : "NOTICE") : sel_label;
    const char *box_body  = is_toast ? s_toast : sel_desc;
    int max_w = bw_card - 24;
    int title_end_y = draw_wrapped_text(bx + 12, by + 11, max_w, by + 48, 12, 15,
                                        COL_GOLD, box_title);
    int div_y = title_end_y + 4;
    fill_rect(bx + 12, div_y, max_w, 1, COL_GOLD_SOFT);
    draw_wrapped_text(bx + 12, div_y + 9, max_w, by + bh_card - 8, 13, 18,
                      is_toast ? COL_GOLD : COL_TEXT, box_body);

    /* Footer controls hint */
    const int foot_y = ry + rh - 38;
    fill_rect(rx + 16, foot_y, rw - 32, 1, COL_PANEL_BDR);
    {
        const char *h_tab = es ? "Pestaña" : "Tab";
        const char *h_nav = es ? "Navegar" : "Navigate";
        const char *h_chg = es ? "Cambiar" : "Change";
        const char *h_cls = es ? "Cerrar"  : "Close";
        int hx = rx + 20;
        draw_text(hx, foot_y + 9, 13, COL_GOLD, "L/R");
        hx += measure_text("L/R", 13) + 6;
        draw_text(hx, foot_y + 9, 13, COL_TEXT_MUTED, h_tab);
        hx += measure_text(h_tab, 13) + 18;
        draw_text(hx, foot_y + 9, 13, COL_GOLD, "↑↓");
        hx += measure_text("↑↓", 13) + 6;
        draw_text(hx, foot_y + 9, 13, COL_TEXT_MUTED, h_nav);
        hx += measure_text(h_nav, 13) + 18;
        draw_text(hx, foot_y + 9, 13, COL_GOLD, "←→ / A");
        hx += measure_text("←→ / A", 13) + 6;
        draw_text(hx, foot_y + 9, 13, COL_TEXT_MUTED, h_chg);
        draw_text_right(rx + rw - 20, foot_y + 9, 13, COL_TEXT_MUTED, h_cls);
        draw_text_right(rx + rw - 20 - measure_text(h_cls, 13) - 6, foot_y + 9, 13, COL_GOLD, "B");
    }

    /* Restart confirmation modal when closing with pending restart-only changes */
    if (s_confirm_restart) {
        fill_rect(0, 0, MOD_MENU_W, MOD_MENU_H, rgba(0, 0, 0, 170));
        const int cw = 480, ch = 204;
        const int cx = (MOD_MENU_W - cw) / 2;
        const int cy = (MOD_MENU_H - ch) / 2;
        fill_rect(cx, cy, cw, ch, COL_PANEL_BG);
        stroke_rect(cx, cy, cw, ch, 2, COL_GOLD);
        fill_rect(cx, cy, cw, 4, COL_GOLD);

        const char *title = es ? "REINICIAR JUEGO" : "RESTART GAME";
        int tw = measure_text(title, 20);
        draw_text(cx + (cw - tw) / 2, cy + 20, 20, COL_GOLD, title);
        fill_rect(cx + 28, cy + 52, cw - 56, 1, COL_GOLD_SOFT);

        const char *msg = es
            ? "Para aplicar estos cambios debes reiniciar el juego. ¿Reiniciar ahora?"
            : "Restart the game to apply these changes. Restart now?";
        int mw = measure_text(msg, 15);
        if (mw <= cw - 48) {
            draw_text(cx + (cw - mw) / 2, cy + 72, 15, COL_TEXT, msg);
        } else {
            draw_wrapped_text(cx + 28, cy + 66, cw - 56, cy + 114, 15, 20, COL_TEXT, msg);
        }

        const int bw = 136, bh = 42, bgap = 28;
        const int by_btn = cy + 122;
        const int bx_yes = cx + (cw - (bw * 2 + bgap)) / 2;
        const int bx_no  = bx_yes + bw + bgap;
        const char *labels[2] = { es ? "REINICIAR" : "RESTART", es ? "LUEGO" : "LATER" };
        const int xs[2] = { bx_yes, bx_no };
        for (int i = 0; i < 2; i++) {
            int sel = (s_confirm_sel == i);
            fill_rect(xs[i], by_btn, bw, bh, sel ? COL_TAB_ACTIVE : COL_CARD_BG);
            stroke_rect(xs[i], by_btn, bw, bh, 2, sel ? COL_GOLD : COL_CARD_BDR);
            if (sel) fill_rect(xs[i], by_btn, bw, 3, COL_GOLD);
            int lw = measure_text(labels[i], 17);
            draw_text(xs[i] + (bw - lw) / 2, by_btn + 11, 17,
                      sel ? COL_TEXT : COL_TEXT_DIM, labels[i]);
        }

        const char *hint = es
            ? "←→ Elegir    A Confirmar    B Cerrar"
            : "←→ Select    A Confirm    B Close";
        int hw = measure_text(hint, 12);
        draw_text(cx + (cw - hw) / 2, cy + ch - 26, 12, COL_TEXT_MUTED, hint);
    }
}

/* ── Public API ──────────────────────────────────────────────────── */
int defjam_mod_menu_is_open(void)
{
    return s_open;
}

int defjam_mod_menu_blocks_input(void)
{
    return s_open || s_swallow_close_btn;
}

void defjam_mod_menu_notify_close_btns_released(void)
{
    s_swallow_close_btn = 0;
}

void defjam_mod_menu_mark_dirty(void)
{
    s_dirty = 1;
}

void defjam_mod_menu_update(uint64_t buttons, int32_t lx, int32_t ly)
{
#ifdef __SWITCH__
    uint64_t now = menu_now_ms();
    if (s_swallow_close_btn && !(buttons & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Minus)))
        s_swallow_close_btn = 0;
    int minus_down = ((buttons & HidNpadButton_Minus) != 0);
    if (minus_down) {
        if (s_minus_hold_start_ms == 0) {
            s_minus_hold_start_ms = now;
            s_minus_fired = 0;
        } else if (!s_minus_fired && (now - s_minus_hold_start_ms >= 1000ull)) {
            s_minus_fired = 1;
            if (s_open && !s_confirm_restart && needs_restart()) {
                s_confirm_restart = 1;
                s_confirm_sel = 0;
                s_dirty = 1;
                s_prev_btns = buttons;
                return;
            }
            s_confirm_restart = 0;
            s_open = !s_open;
            if (!s_open)
                s_swallow_close_btn = 1;
            s_dirty = 1;
            s_prev_btns = buttons;
            fprintf(stderr, "[MODMENU] %s\n", s_open ? "OPEN" : "CLOSE");
            return;
        }
    } else {
        s_minus_hold_start_ms = 0;
        s_minus_fired = 0;
    }

    if (!s_open) {
        s_prev_btns = buttons;
        return;
    }

    uint64_t pressed = buttons & ~s_prev_btns;
    s_prev_btns = buttons;

    if (s_toast[0] && menu_now_ms() >= s_toast_until_ms) {
        s_toast[0] = '\0';
        s_dirty = 1;
    }

    if (s_confirm_restart) {
        if (pressed & (HidNpadButton_Left | HidNpadButton_Right |
                       HidNpadButton_Up | HidNpadButton_Down)) {
            s_confirm_sel = !s_confirm_sel;
            s_dirty = 1;
        } else if (pressed & HidNpadButton_A) {
            if (s_confirm_sel == 0) {
                request_restart();
            } else {
                s_confirm_restart = 0;
                s_open = 0;
                s_swallow_close_btn = 1;
                fprintf(stderr, "[MODMENU] CLOSE (restart declined)\n");
            }
        } else if (pressed & HidNpadButton_B) {
            s_confirm_restart = 0;
            s_open = 0;
            s_swallow_close_btn = 1;
            fprintf(stderr, "[MODMENU] CLOSE (restart dialog dismissed)\n");
        }
        return;
    }

    if (pressed & HidNpadButton_B) {
        if (needs_restart()) {
            s_confirm_restart = 1;
            s_confirm_sel = 0;
            s_dirty = 1;
            return;
        }
        s_open = 0;
        s_swallow_close_btn = 1;
        return;
    }
    if (pressed & HidNpadButton_L) {
        s_tab = (s_tab + 2) % 3;
        s_dirty = 1;
    } else if (pressed & HidNpadButton_R) {
        s_tab = (s_tab + 1) % 3;
        s_dirty = 1;
    }

    /* Up/Down navigation with repeat (D-Pad or Left Stick Y) */
    int nav = 0;
    if ((buttons & HidNpadButton_Up) || ly > 18000) nav = -1;
    else if ((buttons & HidNpadButton_Down) || ly < -18000) nav = 1;

    if (nav != 0) {
        if (nav != s_nav_dir_prev) {
            int n = kTabCounts[s_tab];
            s_cursor[s_tab] = (s_cursor[s_tab] + nav + n) % n;
            s_nav_dir_prev = nav;
            s_nav_next_ms = now + 260;
            s_dirty = 1;
        } else if (now >= s_nav_next_ms) {
            int n = kTabCounts[s_tab];
            s_cursor[s_tab] = (s_cursor[s_tab] + nav + n) % n;
            s_nav_next_ms = now + 95;
            s_dirty = 1;
        }
    } else {
        s_nav_dir_prev = 0;
    }

    /* Value change */
    if (pressed & (HidNpadButton_A | HidNpadButton_Right)) {
        activate_option(s_tab, s_cursor[s_tab], 1);
    } else if (pressed & HidNpadButton_Left) {
        activate_option(s_tab, s_cursor[s_tab], -1);
    }
    (void)lx;
#else
    (void)buttons; (void)lx; (void)ly;
#endif
}

const uint32_t *defjam_mod_menu_render_if_dirty(void)
{
    if (!s_open || !s_dirty)
        return NULL;
    s_dirty = 0;
    render_menu();
    return s_fb;
}
