/*
 * nv2a_dk.c -- Bare-metal Deko3D renderer for the NV2A pushbuffer executor
 * on Nintendo Switch (Tegra X1 Maxwell).
 *
 * Architecture:
 *   - 3-slot command/fence ring (CPU records frame N while GPU executes N-1/N-2).
 *   - Reuses gl_vsh.c + gl_psh.c (nv2a_shader_vk = 1, "set = 0, " stripped)
 *     compiled via vendored patched uam (19 patches, resident frontend) into
 *     .dksh with persistent SD disk cache (sdmc:/switch/defjamx/dksh_cache.bin).
 *   - Native Maxwell BC1/BC2/BC3 upload for both original Xbox DXT textures and
 *     XRTEX01 HD texture pack DDS files.
 *   - Straight-alpha RGBA8 PNG support via nv2a_hdtex (compatible with
 *     DefJamFFNY-recomp / Thunderstore packs under sdmc:/switch/defjamx/mods/).
 *   - Hardware GPU timestamp reporting (dkCmdBufReportCounter) for zero-guesswork
 *     profiling on retail Switch clocks.
 */
#include "nv2a_dk.h"
#include <pthread.h>
#include "nv2a_dk_uam.h"
#include "nv2a_hdtex.h"
#include "nv2a_backend.h"
#include "gl_vsh.h"
#include "gl_psh.h"

#include <deko3d.h>
#include <switch.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern int xbox_video_widescreen(void);

/* ── Memory & Cache Budgets ───────────────────────────────────────── */
#define DK_NUM_SLOTS       3
#define DK_NUM_FB          3
#define DK_SCREEN_W        1280
#define DK_SCREEN_H        720
#define DK_CODE_POOL_SZ    (16u * 1024u * 1024u)
#define DK_DATA_POOL_SZ    (288u * 1024u * 1024u)
#define DK_DATA_SLOT_SZ    ((DK_DATA_POOL_SZ / DK_NUM_SLOTS) & ~(DK_MEMBLOCK_ALIGNMENT - 1u))
#define DK_CMD_MEM_SZ      (4u * 1024u * 1024u)
#define DK_IMG_POOL_SZ     (1024u * 1024u * 1024u)
#define DK_MAX_TEX_DESC    8192
#define DK_MAX_SAMP_DESC   64
#define NV2A_PSH_CTRL_NO_ALPHA_TEST 0x80000000u
#define DK_MAX_SHADERS     1024
#define DK_MAX_TEX         2048
#define DK_MAX_RT          16
#define DK_MAX_INST        16

/* ── NV097 method register indices (offset / 4) ───────────────────── */
#define R_SURF_CLIP_X       (0x0200 / 4)
#define R_SURF_CLIP_Y       (0x0204 / 4)
#define R_SURF_FMT          (0x0208 / 4)
#define R_BLEND_EN          (0x0304 / 4)
#define R_BLEND_SRC         (0x0344 / 4)
#define R_BLEND_DST         (0x0348 / 4)
#define R_BLEND_COLOR       (0x034C / 4)
#define R_BLEND_EQ          (0x0350 / 4)
#define R_ALPHA_FUNC        (0x033C / 4)
#define R_ALPHA_REF         (0x0340 / 4)
#define R_ALPHA_EN          (0x0300 / 4)
#define R_DEPTH_TEST_EN     (0x030C / 4)
#define R_DEPTH_FUNC        (0x0354 / 4)
#define R_DEPTH_WRITE       (0x035C / 4)
#define R_STENCIL_EN        (0x032C / 4)
#define R_STENCIL_MASK      (0x0360 / 4)
#define R_STENCIL_FUNC      (0x0364 / 4)
#define R_STENCIL_REF       (0x0368 / 4)
#define R_STENCIL_READ_MASK (0x036C / 4)
#define R_STENCIL_OP_FAIL   (0x0370 / 4)
#define R_STENCIL_OP_ZFAIL  (0x0374 / 4)
#define R_STENCIL_OP_ZPASS  (0x0378 / 4)
#define R_COLOR_MASK        (0x0358 / 4)
#define R_CULL_EN           (0x0308 / 4)
#define R_CULL_FACE         (0x039C / 4)
#define R_FRONT_FACE        (0x03A0 / 4)
#define R_FOG_COLOR         (0x02A8 / 4)
#define R_CLIP_MIN          (0x0394 / 4)
#define R_CLIP_MAX          (0x0398 / 4)
#define R_COMB_COLOR_ICW    (0x0AC0 / 4)
#define R_COMB_COLOR_OCW    (0x1E40 / 4)
#define R_COMB_ALPHA_ICW    (0x0260 / 4)
#define R_COMB_ALPHA_OCW    (0x0AA0 / 4)
#define R_COMB_FACTOR0      (0x0A60 / 4)
#define R_COMB_FACTOR1      (0x0A80 / 4)
#define R_COMB_CONTROL      (0x1E60 / 4)
#define R_COMB_SPEC_CW0     (0x0288 / 4)
#define R_COMB_SPEC_CW1     (0x028C / 4)
#define R_COMB_SPEC_C0      (0x1E20 / 4)
#define R_COMB_SPEC_C1      (0x1E24 / 4)
#define R_SHADER_STAGE_PROG (0x1E70 / 4)
#define R_SHADER_OTHER_IN   (0x1E78 / 4)
#define R_TEX_OFFSET(i)     ((0x1B00 + (i) * 0x40) / 4)
#define R_TEX_FORMAT(i)     ((0x1B04 + (i) * 0x40) / 4)
#define R_TEX_ADDR(i)       ((0x1B08 + (i) * 0x40) / 4)
#define R_TEX_CONTROL0(i)   ((0x1B0C + (i) * 0x40) / 4)
#define R_TEX_CONTROL1(i)   ((0x1B10 + (i) * 0x40) / 4)
#define R_TEX_FILTER(i)     ((0x1B14 + (i) * 0x40) / 4)
#define R_TEX_RECT(i)       ((0x1B1C + (i) * 0x40) / 4)
#define R_TEX_PAL(i)        ((0x1B20 + (i) * 0x40) / 4)

/* ── Uniform blocks matching gl_vsh.c / gl_psh.c (std140) ─────────── */
typedef struct {
    float u_surf[4];
    float u_m[4][4];
    float u_vpoff[4];
    float u_aa[2];
    int32_t u_xform;
    float   u_ws_dy;
} VsUniforms;

typedef struct {
    float u_tscale[4][4];   /* std140 vec2 array stride = 16 bytes */
    float u_c0[8][4];
    float u_c1[8][4];
    float u_fc0[4];
    float u_fc1[4];
    float u_fogcolor[4];
    int32_t u_alpha_func;
    float   u_alpha_ref;
    float   _pad[2];
} FsUniforms;

/* ── Caches ───────────────────────────────────────────────────────── */
typedef struct {
    int      used;
    uint64_t hash;
    int      stage;
    DkShader shader;
    uint32_t code_off;
    uint16_t attr_mask;
    uint8_t  attr_mask_valid;
} ShaderEntry;

typedef struct {
    int      used;
    uint32_t va;
    uint32_t pal_va;
    uint32_t color, w, h, pitch;
    uint32_t up_w, up_h, up_mips, dkfmt;
    uint32_t content_hash;
    uint32_t desc_idx;
    uint32_t pool_off;
    uint32_t pool_sz;
    uint64_t last_frame;
    uint64_t last_upload_frame;
    uint8_t  dyn_streak;
    uint8_t  is_streaming;
    uint8_t  hd_pending;
    int      is_hd;
    const Nv2aHdWideInfo *wide;
    DkImage  img;
} TexEntry;

#define DK_MAX_WIDE_CACHE 384
#define DK_WIDE_HT_SZ     512u
enum { WIDE_EMPTY = 0, WIDE_LOADING = 1, WIDE_READY = 2, WIDE_FAILED = 3 };
typedef struct {
    int         used;
    uint8_t     state;
    const char *path;
    uint32_t    desc_idx;
    uint32_t    w, h;
    DkImage     img;
} WideTexEntry;

typedef struct {
    int      used;
    int      has_wide;
    uint32_t color_va, zeta_va;
    uint32_t w, h;
    uint32_t color_off, depth_off;
    uint32_t desc_idx;
    DkImage  color_img, depth_img;
    DkImageView color_view, depth_view;
} RtEntry;

/* ── Global Deko3D State ──────────────────────────────────────────── */
static int         s_ready = 0;
static int         s_failed = 0;
static volatile int s_dk_idle_for_restart = 0;

int nv2a_dk_is_idle_for_restart(void)
{
    return s_dk_idle_for_restart;
}

static DkDevice    s_dev;
static DkQueue     s_queue;
static DkSwapchain s_swapchain;
static DkMemBlock  s_fb_blk = NULL;
static DkImage     s_fb_imgs[DK_NUM_FB];
static DkImageView s_fb_views[DK_NUM_FB];

static void       *s_code_cpu;
static DkMemBlock  s_code_blk;
static uint32_t    s_code_cursor;

static void       *s_data_cpu;
static DkMemBlock  s_data_blk;
static DkGpuAddr   s_data_gpu;
static uint32_t    s_slot_cursor[DK_NUM_SLOTS];

static void       *s_cmd_cpu[DK_NUM_SLOTS];
static DkMemBlock  s_cmd_blk[DK_NUM_SLOTS];
static DkCmdBuf    s_cmdbuf[DK_NUM_SLOTS];
static DkFence     s_fence[DK_NUM_SLOTS];
static int         s_slot_in_flight[DK_NUM_SLOTS];
static int         s_cur_slot = 0;
static int         s_cmd_open = 0;

static void       *s_img_cpu;
static DkMemBlock  s_img_blk;
static uint32_t    s_img_cursor;

static DkMemBlock           s_desc_blk;
static DkImageDescriptor   *s_tex_descs;
static DkSamplerDescriptor *s_samp_descs;
static DkGpuAddr            s_tex_desc_gpu;
static DkGpuAddr            s_samp_desc_gpu;
static uint32_t             s_next_tex_desc = 1; /* 0 = white dummy */

static DkImage     s_white_img;
static uint32_t    s_white_off;

static DkShader    s_blit_vs;
static DkShader    s_blit_fs;
static DkShader    s_rcas_fs;
static int         s_rcas_ready = 0;
static DkShader    s_fxaa_fs;
static int         s_fxaa_ready = 0;
static int         s_fxaa_enabled = 0;
static float       s_rt_scale_y = 1.0f;
static uint32_t    s_rt_target_h = 480u;
static float       s_af = 16.0f;
static float       s_lod_bias = -0.25f;
static float       s_rcas_strength = 0.35f;
static float       s_rcas_con = 0.406126f;
typedef struct {
    float params[4];
} RcasUniforms;
static DkShader    s_sf_down_fs;
static DkShader    s_sf_blur_h_fs;
static DkShader    s_sf_blur_v_fs;
#define SF_W 64
#define SF_H 36
static DkImage     s_sf_img[2];
static DkImageView s_sf_view[2];
static uint32_t    s_sf_desc[2];
static int         s_sf_ready = 0;
static DkShader    s_ovl_fs;
static DkShader    s_fixed_vs;

/* ── FPS Overlay (toggle: L + R + D-Pad Down) ─────────────────────── */
#define OVL_W 128
#define OVL_H 16
static DkImage     s_ovl_img;
static DkImageView s_ovl_view;
static uint32_t    s_ovl_off;
static uint32_t    s_ovl_desc;
static uint32_t    s_ovl_pixels[OVL_W * OVL_H];
static int         s_ovl_enabled = 0;
static int         s_ovl_combo_prev = 0;
static int         s_ovl_ready = 0;
#define PROG_W 480
#define PROG_H 64
static DkImage     s_prog_img;
static DkImageView s_prog_view;
static uint32_t    s_prog_off = UINT32_MAX;
static uint32_t    s_prog_desc = 0;
static int         s_prog_ready = 0;
static uint32_t    s_prog_pixels[PROG_W * PROG_H];
static uint64_t    s_ovl_t0 = 0;
static uint32_t    s_ovl_frames = 0;
static float       s_ovl_fps = 0.0f;
static float       s_ovl_ms = 0.0f;
static int         s_ovl_dirty = 1;
static char        s_ovl_text[32] = "0.0 FPS";
static PadState    s_ovl_pad;

/* ── Voice Subtitle Overlay (UTF-8, drawn only when active) ───────── */
#define SUB_W 480
#define SUB_H 36
__attribute__((weak)) int pc_speech_subs_current(char *out, size_t cap) { (void)out; (void)cap; return 0; }
static DkImage     s_sub_img;
static DkImageView s_sub_view;
static uint32_t    s_sub_off = UINT32_MAX;
static uint32_t    s_sub_desc = 0;
static uint32_t    s_sub_pixels[SUB_W * SUB_H];
static char        s_sub_last[256];
static int         s_sub_ready = 0;

/* ── Switch Mod Menu Overlay (960x540 RGBA8, on-demand raster) ────── */
#define MENU_W 960
#define MENU_H 540
#define MENU_STAGE_SZ (2112u * 1024u) /* aligned >= 960*540*4 (2,073,600 bytes) */
__attribute__((weak)) int defjam_mod_menu_is_open(void) { return 0; }
__attribute__((weak)) int defjam_mod_menu_restart_requested(void) { return 0; }
__attribute__((weak)) void defjam_mod_menu_update(uint64_t buttons, int32_t lx, int32_t ly)
{ (void)buttons; (void)lx; (void)ly; }
__attribute__((weak)) const uint32_t *defjam_mod_menu_render_if_dirty(void) { return NULL; }
static DkImage     s_menu_img;
static DkImageView s_menu_view;
static uint32_t    s_menu_off = UINT32_MAX;
static uint32_t    s_menu_desc = 0;
static DkMemBlock  s_menu_stage_blk = NULL;
static void       *s_menu_stage_cpu = NULL;
static DkGpuAddr   s_menu_stage_gpu = 0;
static int         s_menu_ready = 0;
static volatile int s_samplers_dirty = 0;

/* Live runtime getters/setters for Mod Menu */
int   nv2a_dk_get_fps_overlay(void) { return s_ovl_enabled; }
void  nv2a_dk_set_fps_overlay(int on) { s_ovl_enabled = on ? 1 : 0; s_ovl_dirty = 1; }
int   nv2a_dk_get_af(void) { return (int)(s_af + 0.5f); }
void  nv2a_dk_set_af(int af) {
    if (af < 1) af = 1;
    if (af > 16) af = 16;
    s_af = (float)af;
    s_samplers_dirty = 1;
}
float nv2a_dk_get_lod_bias(void) { return s_lod_bias; }
void  nv2a_dk_set_lod_bias(float bias) {
    if (bias < -1.0f) bias = -1.0f;
    if (bias > 1.0f) bias = 1.0f;
    s_lod_bias = bias;
    s_samplers_dirty = 1;
}
float nv2a_dk_get_rcas(void) { return s_rcas_strength; }
void  nv2a_dk_set_rcas(float strength) {
    if (strength < 0.0f) strength = 0.0f;
    if (strength > 1.0f) strength = 1.0f;
    s_rcas_strength = strength;
    s_rcas_con = exp2f(-(1.0f - s_rcas_strength) * 2.0f);
}
int   nv2a_dk_get_fxaa(void) { return s_fxaa_enabled; }
void  nv2a_dk_set_fxaa(int on) { s_fxaa_enabled = on ? 1 : 0; }
int   nv2a_dk_get_rt_height(void) { return (int)s_rt_target_h; }

/* ── HD Story Portraits (v1.3.3 #370: 3x snapshot -> 384x384 / 96x96) */
#define PORT_SCALE 3u
__attribute__((weak)) int defjam_portrait_lookup(uint32_t edge, const uint8_t *indices,
                                                 const uint8_t *palette, uint8_t *out_rgba)
{ (void)edge; (void)indices; (void)palette; (void)out_rgba; return 0; }
static int      s_port_active = 0;
static int      s_port_drawn = 0;
static int      s_port_swizzled = 0;
static uint32_t s_port_target = 0;
static uint32_t s_port_edge = 0;
static uint32_t s_port_gen = 1;
static uint8_t *s_port_hd_bgra = NULL;
static uint32_t s_port_hd_edge = 0;
static int      s_port_hd_ready = 0;
static DkImage     s_port_color_img, s_port_depth_img;
static DkImageView s_port_color_view, s_port_depth_view;
static uint32_t    s_port_rt_edge = 0;
static uint32_t    s_port_c_off = UINT32_MAX, s_port_d_off = UINT32_MAX;
static int         s_port_rt_ready = 0;
static int         s_port_rt_bound = 0;

/* ── Native Hor+ Widescreen 2D Placement (owned by nv2a_pb_exec.c) ── */
extern float nv2a_ws_get_k(void);
extern int   nv2a_ws_get_hud_frames(void);
extern int   nv2a_ws_get_hud_bottom(void);
extern int   nv2a_ws_want_side_fill(void);
extern void  nv2a_ws_note_wide(void);
extern void  nv2a_ws_on_flip(void);

static uint32_t    s_ws_st_xf[3];
static uint32_t    s_ws_st_cls[4];
static uint32_t    s_ws_st_rt_quad = 0;

enum { WS_PLACE_NONE = 0, WS_PLACE_CENTER = 1, WS_PLACE_LEFT = 2, WS_PLACE_RIGHT = 3 };

static inline float ws_map_x(float x, int mode, float k)
{
    switch (mode) {
    case WS_PLACE_LEFT:   return x * k;
    case WS_PLACE_RIGHT:  return 640.0f - (640.0f - x) * k;
    case WS_PLACE_CENTER: return 320.0f + (x - 320.0f) * k;
    default:              return x;
    }
}

static ShaderEntry s_shaders[DK_MAX_SHADERS];
static TexEntry    s_tex_cache[DK_MAX_TEX];
static WideTexEntry s_wide_cache[DK_MAX_WIDE_CACHE];
static int16_t      s_wide_ht[DK_WIDE_HT_SZ];
static uint32_t     s_img_epoch = 1;
static RtEntry     s_rts[DK_MAX_RT];
static int         s_cur_rt = -1;
static int         s_last_rt = -1;
/* Texture bind deduplication cache (invalidated in dk_state_cache_invalidate and side-slab draw) */
static DkResHandle s_st_tex[4] = {0};
static int         s_st_tex_valid = 0;

/* Phase 1 CPU optimization caches (zero visual impact, O(1) lookups & state dedup) */
#define DK_SHADER_HT_SZ 2048u
#define DK_TEX_HT_SZ    4096u
static int16_t     s_shader_ht[DK_SHADER_HT_SZ];
static int         s_shader_ht_init = 0;
static int16_t     s_tex_ht[DK_TEX_HT_SZ];
static uint32_t    s_tex_ht_tombstones = 0;
static uint32_t    s_last_vp_gen = 0;
static uint32_t    s_last_vp_start = 0;
static DkShader   *s_last_vs = NULL;
static uint32_t    s_slot_vsc_gen = 0;
static DkGpuAddr   s_slot_vsc_gpu = 0;

/* Per-command-buffer Deko3D state dedup cache */
static int                 s_st_valid = 0;
static int                 s_st_sc_valid = 0;
static int                 s_st_blend_valid = 0;
static int                 s_st_stencil_valid = 0;
static const DkShader     *s_st_vs = NULL;
static const DkShader     *s_st_fs = NULL;
static DkColorState        s_st_cs;
static DkBlendState        s_st_bs;
static uint32_t            s_st_bc = 0;
static DkColorWriteState   s_st_cws;
static DkDepthStencilState s_st_dss;
static uint32_t            s_st_st_packed = 0;
static DkRasterizerState   s_st_rs;
static DkScissor           s_st_sc;

static uint16_t            s_st_attr_mask = 0;
static uint16_t            s_last_vsh_attr_mask = 0xFFFFu;

static inline void dk_state_cache_invalidate(void)
{
    s_st_valid = 0;
    s_st_sc_valid = 0;
    s_st_blend_valid = 0;
    s_st_stencil_valid = 0;
    s_st_vs = NULL;
    s_st_fs = NULL;
    s_st_attr_mask = 0;
    s_st_tex_valid = 0;
}

static inline uint32_t tex_key_hash(uint32_t va, uint32_t pal_va, uint32_t color,
                                    uint32_t w, uint32_t h, uint32_t pitch)
{
    uint32_t x = va ^ (pal_va * 0x9E3779B1u) ^ (color * 0x85EBCA77u) ^
                 ((w << 16) | (h & 0xFFFFu)) ^ (pitch * 0xC2B2AE3Du);
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return x & (DK_TEX_HT_SZ - 1u);
}

static void tex_ht_reset(void)
{
    memset(s_tex_ht, -1, sizeof s_tex_ht);
    s_tex_ht_tombstones = 0;
}

static void tex_ht_insert(int slot)
{
    const TexEntry *t = &s_tex_cache[slot];
    uint32_t idx = tex_key_hash(t->va, t->pal_va, t->color, t->w, t->h, t->pitch);
    for (uint32_t step = 0; step < DK_TEX_HT_SZ; step++) {
        uint32_t pos = (idx + step) & (DK_TEX_HT_SZ - 1u);
        int16_t cur = s_tex_ht[pos];
        if (cur < 0) {
            if (cur == -2 && s_tex_ht_tombstones > 0) s_tex_ht_tombstones--;
            s_tex_ht[pos] = (int16_t)slot;
            return;
        }
    }
}

static void tex_ht_rebuild(void)
{
    tex_ht_reset();
    for (int i = 0; i < DK_MAX_TEX; i++) {
        if (s_tex_cache[i].used)
            tex_ht_insert(i);
    }
}

static void tex_ht_remove(int slot)
{
    const TexEntry *t = &s_tex_cache[slot];
    uint32_t idx = tex_key_hash(t->va, t->pal_va, t->color, t->w, t->h, t->pitch);
    for (uint32_t step = 0; step < DK_TEX_HT_SZ; step++) {
        uint32_t pos = (idx + step) & (DK_TEX_HT_SZ - 1u);
        int16_t cur = s_tex_ht[pos];
        if (cur == -1)
            return;
        if (cur == slot) {
            s_tex_ht[pos] = -2;
            s_tex_ht_tombstones++;
            if (s_tex_ht_tombstones > 1024u)
                tex_ht_rebuild();
            return;
        }
    }
}

static int tex_ht_find(uint32_t va, uint32_t pal_va, uint32_t color,
                       uint32_t w, uint32_t h, uint32_t pitch)
{
    uint32_t idx = tex_key_hash(va, pal_va, color, w, h, pitch);
    for (uint32_t step = 0; step < DK_TEX_HT_SZ; step++) {
        uint32_t pos = (idx + step) & (DK_TEX_HT_SZ - 1u);
        int16_t cur = s_tex_ht[pos];
        if (cur == -1)
            return -1;
        if (cur >= 0) {
            const TexEntry *t = &s_tex_cache[cur];
            if (t->used && t->va == va && t->pal_va == pal_va &&
                t->color == color && t->w == w && t->h == h && t->pitch == pitch)
                return cur;
        }
    }
    return -1;
}

static uint64_t    s_frame = 0;
static uint64_t    s_draws = 0;
static uint64_t    s_fps_t0 = 0;
static uint32_t    s_fps_frames = 0;
static uint32_t    s_fps_draws = 0;
static int         s_fps_log = -1;

/* Non-invasive per-window diagnostics (zero-guesswork telemetry) */
static uint32_t    s_diag_data_fail = 0;
static uint32_t    s_diag_data_peak = 0;
static uint32_t    s_diag_tex_fail = 0;
static uint32_t    s_diag_shd_fail = 0;
static uint32_t    s_diag_vsh_miss = 0;
static uint32_t    s_diag_psh_miss = 0;
static uint32_t    s_diag_qerr = 0;
static uint32_t    s_diag_rt_switches = 0;
static uint32_t    s_diag_flip_rt_changes = 0;
static int         s_diag_prev_flip_rt = -1;
static uint32_t    s_diag_draws_in_frame = 0;
static uint32_t    s_diag_max_draws_frame = 0;
static uint32_t    s_diag_clears_frame = 0;
static uint32_t    s_diag_clears_tot = 0;
static uint32_t    s_diag_tex_uploads = 0;
static uint32_t    s_diag_tex_hits = 0;
static uint64_t    s_diag_t_vsh = 0;
static uint64_t    s_diag_t_psh = 0;
static uint64_t    s_diag_t_vsc = 0;
static uint64_t    s_diag_t_tex = 0;
static uint64_t    s_diag_t_vtx = 0;
static uint64_t    s_diag_t_draw = 0;
static uint64_t    s_diag_t_fence = 0;
static uint64_t    s_diag_t_acq = 0;
static uint64_t    s_diag_t_pres = 0;
static uint64_t    s_diag_data_bytes = 0;
static uint64_t    s_diag_vsc_bytes = 0;
static uint64_t    s_diag_indices = 0;
static uint32_t    s_diag_hd_draws = 0;
static uint32_t    s_diag_img_evicts = 0;

/* Hardware GPU timestamp query pool (zero-stall readback on fence completion) */
typedef struct {
    uint64_t counter;
    uint64_t timestamp;
} DkTsReport;

static DkMemBlock  s_ts_blk = NULL;
static DkTsReport *s_ts_cpu = NULL;
static DkGpuAddr   s_ts_gpu = 0;
static int         s_slot_has_ts[DK_NUM_SLOTS];
static uint64_t    s_diag_gpu_scene_ns = 0;
static uint64_t    s_diag_gpu_flip_ns = 0;
static uint64_t    s_diag_gpu_tot_ns = 0;
static uint64_t    s_diag_gpu_max_ns = 0;
static uint32_t    s_diag_gpu_frames = 0;

/* ── Helpers ──────────────────────────────────────────────────────── */
static inline uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint64_t fnv1a_64(const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint32_t quick_tex_hash(uint32_t va, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint32_t h = 2166136261u ^ bytes;
    if (!bytes) return h;
    uint32_t step = bytes / 256u;
    if (step < 4u) step = 4u;
    step &= ~3u;
    for (uint32_t i = 0; i + 4u <= bytes; i += step) {
        uint32_t w;
        memcpy(&w, mem + i, 4);
        h = (h ^ w) * 16777619u;
    }
    uint32_t tail = 0;
    memcpy(&tail, mem + bytes - (bytes >= 4 ? 4 : bytes), bytes >= 4 ? 4 : bytes);
    return (h ^ tail) * 16777619u;
}

static uint32_t tex_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    if (color == 0x0C) return ((w + 3u) / 4u) * ((h + 3u) / 4u) * 8u;
    if (color == 0x0E || color == 0x0F) return ((w + 3u) / 4u) * ((h + 3u) / 4u) * 16u;
    if (pitch) return pitch * h;
    switch (color) {
    case 0x00: case 0x01: case 0x0B: case 0x19: return w * h;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x1A: return w * h * 2u;
    default: return w * h * 4u;
    }
}

/* Table-driven Xbox Morton unswizzle */
static uint32_t s_swz_col[4096], s_swz_row[4096], s_swz_w, s_swz_h;

static uint32_t swizzle_index(uint32_t u, uint32_t v, uint32_t w, uint32_t h)
{
    uint32_t out = 0, bit = 0, mw = w - 1u, mh = h - 1u;
    for (uint32_t m = 1u; mw >= m || mh >= m; m <<= 1) {
        if (mw >= m) { if (u & m) out |= 1u << bit; bit++; }
        if (mh >= m) { if (v & m) out |= 1u << bit; bit++; }
    }
    return out;
}

static void swizzle_tables(uint32_t w, uint32_t h)
{
    if (w == s_swz_w && h == s_swz_h) return;
    for (uint32_t i = 0; i < w && i < 4096; i++) s_swz_col[i] = swizzle_index(i, 0, w, h);
    for (uint32_t i = 0; i < h && i < 4096; i++) s_swz_row[i] = swizzle_index(0, i, w, h);
    s_swz_w = w; s_swz_h = h;
}

/* Convert gl_vsh/gl_psh Vulkan GLSL ("set = 0, ", "#version 450") into Deko3D GLSL 460 */
static char *to_dk_glsl(const char *src)
{
    size_t len = strlen(src);
    char *dst = (char *)malloc(len + 64);
    if (!dst) return NULL;
    const char *p = src;
    char *o = dst;
    if (strncmp(p, "#version 450", 12) == 0) {
        memcpy(o, "#version 460", 12);
        o += 12; p += 12;
    }
    while (*p) {
        if (strncmp(p, "set = 0, ", 9) == 0) {
            p += 9;
            continue;
        }
        if (strncmp(p, "gl_InstanceIndex", 16) == 0) {
            memcpy(o, "gl_InstanceID", 13);
            o += 13; p += 16;
            continue;
        }
        if (strncmp(p, "gl_VertexIndex", 14) == 0) {
            memcpy(o, "gl_VertexID", 11);
            o += 11; p += 14;
            continue;
        }
        *o++ = *p++;
    }
    *o = '\0';
    return dst;
}

static int upload_shader_dksh(const uint8_t *dksh, size_t sz, DkShader *out, uint32_t *out_off)
{
    uint32_t off = align_up(s_code_cursor, DK_SHADER_CODE_ALIGNMENT);
    if (off + sz > DK_CODE_POOL_SZ) {
        fprintf(stderr, "[nv2a_dk] code pool exhausted!\n");
        return 0;
    }
    memcpy((uint8_t *)s_code_cpu + off, dksh, sz);
    armDCacheFlush((uint8_t *)s_code_cpu + off, sz);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, s_code_blk, off);
    dkShaderInitialize(out, &sm);
    s_code_cursor = off + (uint32_t)sz;
    if (out_off) *out_off = off;
    return 1;
}

static inline uint32_t shader_ht_bucket(uint64_t hash, int stage)
{
    uint64_t h = hash ^ ((uint64_t)(uint32_t)stage * 0x9E3779B97F4A7C15ULL);
    h ^= h >> 33;
    return (uint32_t)(h & (DK_SHADER_HT_SZ - 1u));
}

static ShaderEntry *find_shader_entry(uint64_t hash, int stage)
{
    if (!s_shader_ht_init) {
        memset(s_shader_ht, -1, sizeof s_shader_ht);
        s_shader_ht_init = 1;
        return NULL;
    }
    uint32_t idx = shader_ht_bucket(hash, stage);
    for (uint32_t step = 0; step < DK_SHADER_HT_SZ; step++) {
        int16_t slot = s_shader_ht[(idx + step) & (DK_SHADER_HT_SZ - 1u)];
        if (slot < 0)
            return NULL;
        ShaderEntry *e = &s_shaders[slot];
        if (e->used && e->hash == hash && e->stage == stage)
            return e;
    }
    return NULL;
}

static DkShader *find_shader(uint64_t hash, int stage)
{
    ShaderEntry *e = find_shader_entry(hash, stage);
    return e ? &e->shader : NULL;
}

static DkShader *get_or_compile_shader(uint64_t hash, int stage, const char *vk_glsl)
{
    DkShader *hit = find_shader(hash, stage);
    if (hit) return hit;
    int slot = -1;
    for (int i = 0; i < DK_MAX_SHADERS; i++) {
        if (!s_shaders[i].used) { slot = i; break; }
    }
    if (slot < 0) return NULL;

    char *dk_glsl = to_dk_glsl(vk_glsl);
    if (!dk_glsl) return NULL;

    uint8_t *dksh = NULL;
    size_t dksh_sz = 0;
    int ok = nv2a_dk_uam_get_or_compile(hash, stage, dk_glsl, &dksh, &dksh_sz);
    free(dk_glsl);
    if (!ok) {
        static int s_uam_fail_n = 0;
        if (s_uam_fail_n < 16) {
            s_uam_fail_n++;
            fprintf(stderr, "[nv2a_dk] uam compile FAILED stage=%d hash=%016llx\n",
                    stage, (unsigned long long)hash);
        }
        return NULL;
    }

    uint32_t off = 0;
    if (!upload_shader_dksh(dksh, dksh_sz, &s_shaders[slot].shader, &off)) {
        free(dksh);
        return NULL;
    }
    free(dksh);

    s_shaders[slot].used = 1;
    s_shaders[slot].hash = hash;
    s_shaders[slot].stage = stage;
    s_shaders[slot].code_off = off;
    {
        uint32_t idx = shader_ht_bucket(hash, stage);
        for (uint32_t step = 0; step < DK_SHADER_HT_SZ; step++) {
            uint32_t pos = (idx + step) & (DK_SHADER_HT_SZ - 1u);
            if (s_shader_ht[pos] < 0) {
                s_shader_ht[pos] = (int16_t)slot;
                break;
            }
        }
    }
    return &s_shaders[slot].shader;
}

/* ── Per-slot data ring allocation ────────────────────────────────── */
static void *data_alloc(uint32_t size, uint32_t align, DkGpuAddr *out_gpu)
{
    uint32_t base = (uint32_t)s_cur_slot * DK_DATA_SLOT_SZ;
    uint32_t cur = align_up(s_slot_cursor[s_cur_slot], align);
    if (cur + size > DK_DATA_SLOT_SZ) {
        /* Wrap safety: flush not done here, caller skips oversized transient */
        s_diag_data_fail++;
        return NULL;
    }
    s_slot_cursor[s_cur_slot] = cur + size;
    s_diag_data_bytes += size;
    if (s_slot_cursor[s_cur_slot] > s_diag_data_peak)
        s_diag_data_peak = s_slot_cursor[s_cur_slot];
    *out_gpu = s_data_gpu + base + cur;
    return (uint8_t *)s_data_cpu + base + cur;
}

static int         s_hd_async_on = 0;
static void begin_cmd_if_needed(void);
static void hd_async_init(void);
static void dk_drain_async_hd(void);

static void *data_alloc_tex(uint32_t size, uint32_t align, DkGpuAddr *out_gpu)
{
    void *p = data_alloc(size, align, out_gpu);
    if (p || size > DK_DATA_SLOT_SZ)
        return p;
    /* Flush pending commands on this slot so we can safely recycle staging memory */
    if (s_cmd_open) {
        DkCmdList cl = dkCmdBufFinishList(s_cmdbuf[s_cur_slot]);
        dkQueueSubmitCommands(s_queue, cl);
        dkQueueWaitIdle(s_queue);
        s_cmd_open = 0;
        s_slot_in_flight[s_cur_slot] = 0;
        s_cur_rt = -1;
    }
    begin_cmd_if_needed();
    p = data_alloc(size, align, out_gpu);
    if (p) {
        if (s_diag_data_fail > 0) s_diag_data_fail--;
        static uint32_t s_flush_logs = 0;
        if (s_flush_logs < 8) {
            s_flush_logs++;
            fprintf(stderr, "[nv2a_dk] staging slot flushed mid-frame for %u KB texture upload\n",
                    size / 1024u);
        }
    }
    return p;
}

static void begin_cmd_if_needed(void)
{
    if (s_cmd_open) return;
    if (s_slot_in_flight[s_cur_slot]) {
        uint64_t fw0 = armGetSystemTick();
        dkFenceWait(&s_fence[s_cur_slot], -1);
        s_diag_t_fence += (armGetSystemTick() - fw0);
        s_slot_in_flight[s_cur_slot] = 0;
        if (s_ts_cpu && s_slot_has_ts[s_cur_slot]) {
            const DkTsReport *tr = s_ts_cpu + s_cur_slot * 3;
            uint64_t t0 = tr[0].timestamp;
            uint64_t t1 = tr[1].timestamp;
            uint64_t t2 = tr[2].timestamp;
            if (t2 >= t0 && t1 >= t0 && t2 >= t1) {
                uint64_t sc_ns = dkTimestampToNs(t1 - t0);
                uint64_t fl_ns = dkTimestampToNs(t2 - t1);
                uint64_t tot_ns = dkTimestampToNs(t2 - t0);
                s_diag_gpu_scene_ns += sc_ns;
                s_diag_gpu_flip_ns  += fl_ns;
                s_diag_gpu_tot_ns   += tot_ns;
                if (tot_ns > s_diag_gpu_max_ns) s_diag_gpu_max_ns = tot_ns;
                s_diag_gpu_frames++;
            }
            s_slot_has_ts[s_cur_slot] = 0;
        }
    }
    s_slot_cursor[s_cur_slot] = 0;
    s_slot_vsc_gen = 0;
    s_slot_vsc_gpu = 0;
    dk_state_cache_invalidate();
    dkCmdBufClear(s_cmdbuf[s_cur_slot]);
    dkCmdBufAddMemory(s_cmdbuf[s_cur_slot], s_cmd_blk[s_cur_slot], 0, DK_CMD_MEM_SZ);
    dkCmdBufBindImageDescriptorSet(s_cmdbuf[s_cur_slot], s_tex_desc_gpu, DK_MAX_TEX_DESC);
    dkCmdBufBindSamplerDescriptorSet(s_cmdbuf[s_cur_slot], s_samp_desc_gpu, DK_MAX_SAMP_DESC);
    /* Vertex attribute layout is bound lazily per shader attr_mask (s_st_attr_mask = 0). */
    if (s_ts_cpu) {
        DkGpuAddr a0 = s_ts_gpu + (uint32_t)(s_cur_slot * 3 * sizeof(DkTsReport));
        dkCmdBufReportCounter(s_cmdbuf[s_cur_slot], DkCounter_TimestampPipelineTop, a0);
    }
    s_cmd_open = 1;
    if (s_ready)
        dk_drain_async_hd();
}

/* ── NV2A -> Deko3D enum mapping ──────────────────────────────────── */
static DkBlendFactor map_blend(uint32_t gl)
{
    switch (gl) {
    case 0:      return DkBlendFactor_Zero;
    case 1:      return DkBlendFactor_One;
    case 0x0300: return DkBlendFactor_SrcColor;
    case 0x0301: return DkBlendFactor_InvSrcColor;
    case 0x0302: return DkBlendFactor_SrcAlpha;
    case 0x0303: return DkBlendFactor_InvSrcAlpha;
    case 0x0304: return DkBlendFactor_DstAlpha;
    case 0x0305: return DkBlendFactor_InvDstAlpha;
    case 0x0306: return DkBlendFactor_DstColor;
    case 0x0307: return DkBlendFactor_InvDstColor;
    case 0x0308: return DkBlendFactor_SrcAlphaSaturate;
    case 0x8001: return DkBlendFactor_ConstColor;
    case 0x8002: return DkBlendFactor_InvConstColor;
    case 0x8003: return DkBlendFactor_ConstAlpha;
    case 0x8004: return DkBlendFactor_InvConstAlpha;
    default:     return DkBlendFactor_One;
    }
}

static DkBlendOp map_blend_op(uint32_t gl)
{
    switch (gl) {
    case 0x8006: return DkBlendOp_Add;
    case 0x8007: return DkBlendOp_Min;
    case 0x8008: return DkBlendOp_Max;
    case 0x800A: return DkBlendOp_Sub;
    case 0x800B: return DkBlendOp_RevSub;
    default:     return DkBlendOp_Add;
    }
}

static DkCompareOp map_cmp(uint32_t gl)
{
    switch (gl) {
    case 0x0200: return DkCompareOp_Never;
    case 0x0201: return DkCompareOp_Less;
    case 0x0202: return DkCompareOp_Equal;
    case 0x0203: return DkCompareOp_Lequal;
    case 0x0204: return DkCompareOp_Greater;
    case 0x0205: return DkCompareOp_NotEqual;
    case 0x0206: return DkCompareOp_Gequal;
    default:     return DkCompareOp_Always;
    }
}

static DkStencilOp map_stencil_op(uint32_t gl)
{
    switch (gl) {
    case 0x1E01: return DkStencilOp_Replace;
    case 0x1E02: return DkStencilOp_Incr;
    case 0x1E03: return DkStencilOp_Decr;
    case 0x150A: return DkStencilOp_Invert;
    case 0x8507: return DkStencilOp_IncrWrap;
    case 0x8508: return DkStencilOp_DecrWrap;
    default:     return DkStencilOp_Keep;
    }
}

static DkWrapMode map_wrap(uint32_t nv)
{
    switch (nv) {
    case 1:  return DkWrapMode_Repeat;
    case 2:  return DkWrapMode_MirroredRepeat;
    case 3:  return DkWrapMode_ClampToEdge;
    case 4:  return DkWrapMode_ClampToBorder;
    default: return DkWrapMode_Repeat;
    }
}

/* ── Present shader (fullscreen quad) ─────────────────────────────── */
static const char s_blit_vs_src[] =
    "#version 460\n"
    "layout(location = 0) out vec2 vUV;\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0,\n"
    "                  (gl_VertexID == 2) ? 3.0 : -1.0);\n"
    "    vUV = (p + 1.0) * 0.5;\n"
    "    gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";

static const char s_blit_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    fragColor = vec4(texture(u_src, vUV).rgb, 1.0);\n"
    "}\n";

/* Single-pass FXAA (edge-directed luma anti-aliasing, zero extra render target). */
static const char s_fxaa_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    vec2 inv = 1.0 / vec2(textureSize(u_src, 0));\n"
    "    const vec3 luma = vec3(0.299, 0.587, 0.114);\n"
    "    vec3 rgbNW = texture(u_src, clamp(vUV + vec2(-inv.x, -inv.y), 0.0, 1.0)).rgb;\n"
    "    vec3 rgbNE = texture(u_src, clamp(vUV + vec2( inv.x, -inv.y), 0.0, 1.0)).rgb;\n"
    "    vec3 rgbSW = texture(u_src, clamp(vUV + vec2(-inv.x,  inv.y), 0.0, 1.0)).rgb;\n"
    "    vec3 rgbSE = texture(u_src, clamp(vUV + vec2( inv.x,  inv.y), 0.0, 1.0)).rgb;\n"
    "    vec3 rgbM  = texture(u_src, vUV).rgb;\n"
    "    float lumaNW = dot(rgbNW, luma);\n"
    "    float lumaNE = dot(rgbNE, luma);\n"
    "    float lumaSW = dot(rgbSW, luma);\n"
    "    float lumaSE = dot(rgbSE, luma);\n"
    "    float lumaM  = dot(rgbM,  luma);\n"
    "    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));\n"
    "    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));\n"
    "    vec2 dir;\n"
    "    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));\n"
    "    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));\n"
    "    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * 0.125), 1.0 / 128.0);\n"
    "    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);\n"
    "    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * inv;\n"
    "    vec3 rgbA = 0.5 * (\n"
    "        texture(u_src, clamp(vUV + dir * (1.0 / 3.0 - 0.5), 0.0, 1.0)).rgb +\n"
    "        texture(u_src, clamp(vUV + dir * (2.0 / 3.0 - 0.5), 0.0, 1.0)).rgb);\n"
    "    vec3 rgbB = rgbA * 0.5 + 0.25 * (\n"
    "        texture(u_src, clamp(vUV + dir * -0.5, 0.0, 1.0)).rgb +\n"
    "        texture(u_src, clamp(vUV + dir *  0.5, 0.0, 1.0)).rgb);\n"
    "    float lumaB = dot(rgbB, luma);\n"
    "    vec3 res = ((lumaB < lumaMin) || (lumaB > lumaMax)) ? rgbA : rgbB;\n"
    "    fragColor = vec4(res, 1.0);\n"
    "}\n";

/* AMD FidelityFX RCAS sharpening pass (5-tap cross filter with noise suppression). */
static const char s_rcas_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(binding = 1) uniform RcasParams {\n"
    "    vec4 u_params;\n"
    "};\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    vec2 inv = 1.0 / vec2(textureSize(u_src, 0));\n"
    "    vec3 e = texture(u_src, vUV).rgb;\n"
    "    vec3 b = texture(u_src, clamp(vUV + vec2(0.0, -inv.y), 0.0, 1.0)).rgb;\n"
    "    vec3 d = texture(u_src, clamp(vUV + vec2(-inv.x, 0.0), 0.0, 1.0)).rgb;\n"
    "    vec3 f = texture(u_src, clamp(vUV + vec2( inv.x, 0.0), 0.0, 1.0)).rgb;\n"
    "    vec3 h = texture(u_src, clamp(vUV + vec2(0.0,  inv.y), 0.0, 1.0)).rgb;\n"
    "    float bL = b.g + 0.5 * (b.r + b.b);\n"
    "    float dL = d.g + 0.5 * (d.r + d.b);\n"
    "    float eL = e.g + 0.5 * (e.r + e.b);\n"
    "    float fL = f.g + 0.5 * (f.r + f.b);\n"
    "    float hL = h.g + 0.5 * (h.r + h.b);\n"
    "    vec3 mn = min(min(min(b, d), min(f, h)), e);\n"
    "    vec3 mx = max(max(max(b, d), max(f, h)), e);\n"
    "    vec3 hitMin = mn / (4.0 * mx + vec3(1e-5));\n"
    "    vec3 hitMax = (vec3(1.0) - mx) / min(4.0 * mn - vec3(4.0), vec3(-1e-5));\n"
    "    vec3 lobeRGB = max(-hitMin, hitMax);\n"
    "    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * u_params.x;\n"
    "    float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
    "    float maxL = max(max(bL, dL), max(max(fL, hL), eL));\n"
    "    float minL = min(min(bL, dL), min(min(fL, hL), eL));\n"
    "    float rcpL = 1.0 / max(maxL - minL, 1e-4);\n"
    "    nz = clamp(abs(nz) * rcpL, 0.0, 1.0);\n"
    "    nz = -0.5 * nz + 1.0;\n"
    "    lobe *= nz;\n"
    "    vec3 outC = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);\n"
    "    fragColor = vec4(clamp(outC, 0.0, 1.0), 1.0);\n"
    "}\n";

/* Silky blurred ambient side-fill (3-pass 64x36 downsample + separable Gaussian).
 * Matches DefJamFFNY-recomp/docs/widescreen/08-fmv-ai-pipeline.md:
 *   scale=848:480, boxblur=24:3, eq=brightness=-0.12:saturation=0.8 */
static const char s_sf_down_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    vec2 base = vec2(0.125 + vUV.x * 0.75, vUV.y);\n"
    "    vec2 step_uv = vec2(0.75 / (64.0 * 4.0), 1.0 / (36.0 * 4.0));\n"
    "    vec3 col = vec3(0.0);\n"
    "    for (int y = 0; y < 4; y++) {\n"
    "        float vy = clamp(base.y + (float(y) - 1.5) * step_uv.y, 0.004, 0.996);\n"
    "        for (int x = 0; x < 4; x++) {\n"
    "            float vx = clamp(base.x + (float(x) - 1.5) * step_uv.x, 0.128, 0.872);\n"
    "            col += texture(u_src, vec2(vx, vy)).rgb;\n"
    "        }\n"
    "    }\n"
    "    fragColor = vec4(col * (1.0 / 16.0), 1.0);\n"
    "}\n";

static const char s_sf_blur_h_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    const float dx = 1.5 / 64.0;\n"
    "    vec3 col = texture(u_src, vUV).rgb * 0.227027;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x + dx * 1.0, 0.005, 0.995), vUV.y)).rgb * 0.194595;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x - dx * 1.0, 0.005, 0.995), vUV.y)).rgb * 0.194595;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x + dx * 2.0, 0.005, 0.995), vUV.y)).rgb * 0.121622;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x - dx * 2.0, 0.005, 0.995), vUV.y)).rgb * 0.121622;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x + dx * 3.0, 0.005, 0.995), vUV.y)).rgb * 0.054054;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x - dx * 3.0, 0.005, 0.995), vUV.y)).rgb * 0.054054;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x + dx * 4.0, 0.005, 0.995), vUV.y)).rgb * 0.016216;\n"
    "    col += texture(u_src, vec2(clamp(vUV.x - dx * 4.0, 0.005, 0.995), vUV.y)).rgb * 0.016216;\n"
    "    fragColor = vec4(col, 1.0);\n"
    "}\n";

static const char s_sf_blur_v_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    const float dy = 1.5 / 36.0;\n"
    "    vec3 col = texture(u_src, vUV).rgb * 0.227027;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y + dy * 1.0, 0.005, 0.995))).rgb * 0.194595;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y - dy * 1.0, 0.005, 0.995))).rgb * 0.194595;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y + dy * 2.0, 0.005, 0.995))).rgb * 0.121622;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y - dy * 2.0, 0.005, 0.995))).rgb * 0.121622;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y + dy * 3.0, 0.005, 0.995))).rgb * 0.054054;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y - dy * 3.0, 0.005, 0.995))).rgb * 0.054054;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y + dy * 4.0, 0.005, 0.995))).rgb * 0.016216;\n"
    "    col += texture(u_src, vec2(vUV.x, clamp(vUV.y - dy * 4.0, 0.005, 0.995))).rgb * 0.016216;\n"
    "    float luma = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "    col = mix(vec3(luma), col, 0.80);\n"
    "    col = max(col - vec3(0.08), vec3(0.0)) * 0.82;\n"
    "    fragColor = vec4(col, 1.0);\n"
    "}\n";

static const char s_ovl_fs_src[] =
    "#version 460\n"
    "layout(location = 0) in vec2 vUV;\n"
    "layout(binding = 0) uniform sampler2D u_src;\n"
    "layout(location = 0) out vec4 fragColor;\n"
    "void main() {\n"
    "    fragColor = texture(u_src, vec2(vUV.x, 1.0 - vUV.y));\n"
    "}\n";

/* Minimal 5x7 font for the FPS overlay and shader precompile screen */
static const uint8_t *ovl_glyph(char c)
{
    static const uint8_t g_sp[7]    = {0,0,0,0,0,0,0};
    static const uint8_t g_dot[7]   = {0,0,0,0,0,0x0C,0x0C};
    static const uint8_t g_col[7]   = {0,0x0C,0x0C,0,0x0C,0x0C,0};
    static const uint8_t g_sl[7]    = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t g_pct[7]   = {0x19,0x1A,0x02,0x04,0x08,0x0B,0x13};
    static const uint8_t g_dash[7]  = {0,0,0,0x1F,0,0,0};
    static const uint8_t g_0[7]     = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
    static const uint8_t g_1[7]     = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t g_2[7]     = {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F};
    static const uint8_t g_3[7]     = {0x1F,0x02,0x04,0x06,0x01,0x11,0x0E};
    static const uint8_t g_4[7]     = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t g_5[7]     = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t g_6[7]     = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
    static const uint8_t g_7[7]     = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t g_8[7]     = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t g_9[7]     = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};
    static const uint8_t g_A[7]     = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t g_B[7]     = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t g_C[7]     = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t g_D[7]     = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
    static const uint8_t g_E[7]     = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t g_F[7]     = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t g_G[7]     = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
    static const uint8_t g_H[7]     = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t g_I[7]     = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t g_J[7]     = {0x07,0x02,0x02,0x02,0x12,0x12,0x0C};
    static const uint8_t g_K[7]     = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t g_L[7]     = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t g_M[7]     = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t g_N[7]     = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t g_O[7]     = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t g_P[7]     = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t g_Q[7]     = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
    static const uint8_t g_R[7]     = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t g_S[7]     = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t g_T[7]     = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t g_U[7]     = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t g_V[7]     = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t g_W[7]     = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
    static const uint8_t g_X[7]     = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t g_Y[7]     = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t g_Z[7]     = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
    static const uint8_t g_m[7]     = {0x00,0x00,0x1A,0x15,0x15,0x11,0x11};
    static const uint8_t g_s[7]     = {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E};
    switch (c) {
    case '0': return g_0; case '1': return g_1; case '2': return g_2;
    case '3': return g_3; case '4': return g_4; case '5': return g_5;
    case '6': return g_6; case '7': return g_7; case '8': return g_8;
    case '9': return g_9; case '.': return g_dot; case ':': return g_col;
    case '/': return g_sl; case '%': return g_pct; case '-': return g_dash;
    case 'A': return g_A; case 'B': return g_B; case 'C': return g_C;
    case 'D': return g_D; case 'E': return g_E; case 'F': return g_F;
    case 'G': return g_G; case 'H': return g_H; case 'I': return g_I;
    case 'J': return g_J; case 'K': return g_K; case 'L': return g_L;
    case 'M': return g_M; case 'N': return g_N; case 'O': return g_O;
    case 'P': return g_P; case 'Q': return g_Q; case 'R': return g_R;
    case 'S': return g_S; case 'T': return g_T; case 'U': return g_U;
    case 'V': return g_V; case 'W': return g_W; case 'X': return g_X;
    case 'Y': return g_Y; case 'Z': return g_Z;
    case 'm': return g_m; case 's': return g_s;
    default:  return g_sp;
    }
}

static void ovl_rasterize(const char *txt, uint32_t fg_abgr)
{
    const uint32_t bg = 0xB8000000u; /* semi-transparent black pill */
    for (int i = 0; i < OVL_W * OVL_H; i++)
        s_ovl_pixels[i] = bg;

    int x = 5;
    int y0 = 4;
    for (const char *p = txt; *p && x + 6 < OVL_W; p++, x += 6) {
        const uint8_t *g = ovl_glyph(*p);
        for (int r = 0; r < 7; r++) {
            uint8_t bits = g[r];
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c))
                    s_ovl_pixels[(y0 + r) * OVL_W + x + c] = fg_abgr;
            }
        }
    }
}

static void ovl_poll_toggle(void)
{
    padUpdate(&s_ovl_pad);
    u64 down = padGetButtons(&s_ovl_pad);
    HidAnalogStickState ls = padGetStickPos(&s_ovl_pad, 0);
    defjam_mod_menu_update(down, ls.x, ls.y);
    if (defjam_mod_menu_is_open()) {
        s_ovl_combo_prev = 0;
        return;
    }
    const u64 combo = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Down;
    int active = ((down & combo) == combo);
    if (active && !s_ovl_combo_prev) {
        s_ovl_enabled = !s_ovl_enabled;
        s_ovl_dirty = 1;
        fprintf(stderr, "[nv2a_dk] FPS overlay %s\n", s_ovl_enabled ? "ON" : "OFF");
    }
    s_ovl_combo_prev = active;
}

/* Extended 5x7 font for voice subtitles (ASCII + Spanish/Portuguese Latin-1) */
static const uint8_t *sub_glyph(uint32_t cp)
{
    /* Lowercase -> uppercase + accent base mapping for crisp 5x7 legibility */
    static const uint8_t g_excl[7]  = {0x04,0x04,0x04,0x04,0x04,0x00,0x04};
    static const uint8_t g_quot[7]  = {0x0A,0x0A,0x00,0x00,0x00,0x00,0x00};
    static const uint8_t g_apos[7]  = {0x04,0x04,0x00,0x00,0x00,0x00,0x00};
    static const uint8_t g_comma[7] = {0x00,0x00,0x00,0x00,0x0C,0x04,0x08};
    static const uint8_t g_ques[7]  = {0x0E,0x11,0x01,0x02,0x04,0x00,0x04};
    static const uint8_t g_iexcl[7] = {0x04,0x00,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t g_iques[7] = {0x04,0x00,0x04,0x08,0x10,0x11,0x0E};
    static const uint8_t g_lpar[7]  = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t g_rpar[7]  = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
    static const uint8_t g_amp[7]   = {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D};
    static const uint8_t g_ntilde[7]= {0x0D,0x12,0x11,0x19,0x15,0x13,0x11};
    static const uint8_t g_semi[7]  = {0x00,0x0C,0x0C,0x00,0x0C,0x04,0x08};
    static const uint8_t g_plus[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
    static const uint8_t g_eq[7]    = {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
    static const uint8_t g_ast[7]   = {0x00,0x04,0x15,0x0E,0x15,0x04,0x00};
    static const uint8_t g_hash[7]  = {0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A};
    static const uint8_t g_doll[7]  = {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04};
    if (cp >= 'a' && cp <= 'z') cp -= 32u;
    switch (cp) {
    case '!': return g_excl;  case '"': return g_quot;  case '\'': case 0x2019: case 0x2018: return g_apos;
    case ',': return g_comma; case '?': return g_ques;  case 0x00A1: return g_iexcl;
    case 0x00BF: return g_iques; case '(': return g_lpar; case ')': return g_rpar;
    case '&': return g_amp;   case ';': return g_semi;  case '+': return g_plus;
    case '=': return g_eq;    case '*': return g_ast;   case '#': return g_hash;
    case '$': return g_doll;
    case 0x00D1: case 0x00F1: return g_ntilde; /* Ñ ñ */
    case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: case 0x00C4:
    case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: case 0x00E4: return ovl_glyph('A');
    case 0x00C7: case 0x00E7: return ovl_glyph('C');
    case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB:
    case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB: return ovl_glyph('E');
    case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF:
    case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF: return ovl_glyph('I');
    case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: case 0x00D6:
    case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: return ovl_glyph('O');
    case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC:
    case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC: return ovl_glyph('U');
    case 0x2013: case 0x2014: return ovl_glyph('-');
    case 0x2026: return ovl_glyph('.');
    default: return (cp < 0x80u) ? ovl_glyph((char)cp) : ovl_glyph(' ');
    }
}

static uint32_t utf8_decode_all(const char *s, uint32_t *out, uint32_t max)
{
    uint32_t n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p && n < max) {
        uint32_t cp = *p++;
        if (cp >= 0xF0u && p[0] && p[1] && p[2]) {
            cp = ((cp & 0x07u) << 18) | ((p[0] & 0x3Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
            p += 3;
        } else if (cp >= 0xE0u && p[0] && p[1]) {
            cp = ((cp & 0x0Fu) << 12) | ((p[0] & 0x3Fu) << 6) | (p[1] & 0x3Fu);
            p += 2;
        } else if (cp >= 0xC0u && p[0]) {
            cp = ((cp & 0x1Fu) << 6) | (p[0] & 0x3Fu);
            p += 1;
        }
        if (cp == '\r' || cp == '\n') cp = ' ';
        out[n++] = cp;
    }
    return n;
}

static void sub_rasterize(const char *txt)
{
    memset(s_sub_pixels, 0, sizeof s_sub_pixels);
    uint32_t cps[256];
    uint32_t len = utf8_decode_all(txt, cps, 256);
    if (!len) return;

    const uint32_t max_chars = (SUB_W - 24u) / 6u; /* ~76 chars per line */
    uint32_t line_start[2] = { 0, 0 }, line_len[2] = { 0, 0 };
    uint32_t nlines = 1;
    if (len <= max_chars) {
        line_len[0] = len;
    } else {
        uint32_t split = max_chars;
        for (uint32_t i = max_chars; i > max_chars / 3u; i--) {
            if (cps[i] == ' ') { split = i; break; }
        }
        line_len[0] = split;
        uint32_t s2 = split;
        while (s2 < len && cps[s2] == ' ') s2++;
        line_start[1] = s2;
        line_len[1] = (len - s2 > max_chars) ? max_chars : (len - s2);
        if (line_len[1] > 0) nlines = 2;
    }

    uint32_t widest = line_len[0] > line_len[1] ? line_len[0] : line_len[1];
    uint32_t box_w = widest * 6u + 16u;
    if (box_w > SUB_W) box_w = SUB_W;
    uint32_t box_h = (nlines == 2) ? 26u : 15u;
    uint32_t bx0 = (SUB_W - box_w) / 2u;
    uint32_t by0 = (SUB_H - box_h) / 2u;
    const uint32_t bg = 0xC4000000u; /* semi-transparent black pill */
    for (uint32_t y = by0; y < by0 + box_h && y < SUB_H; y++)
        for (uint32_t x = bx0; x < bx0 + box_w && x < SUB_W; x++)
            s_sub_pixels[y * SUB_W + x] = bg;

    const uint32_t fg = 0xFFF2F6FFu;     /* warm white (ABGR) */
    const uint32_t shadow = 0xFF000000u;
    for (uint32_t l = 0; l < nlines; l++) {
        uint32_t lw = line_len[l] * 6u;
        int x = (int)((SUB_W - lw) / 2u);
        int y0 = (int)(by0 + 4u + l * 10u);
        for (uint32_t i = 0; i < line_len[l]; i++, x += 6) {
            const uint8_t *g = sub_glyph(cps[line_start[l] + i]);
            for (int r = 0; r < 7; r++) {
                uint8_t bits = g[r];
                for (int c = 0; c < 5; c++) {
                    if (bits & (0x10u >> c)) {
                        int px = x + c, py = y0 + r;
                        if (px + 1 < SUB_W && py + 1 < SUB_H)
                            s_sub_pixels[(py + 1) * SUB_W + (px + 1)] = shadow;
                    }
                }
            }
            for (int r = 0; r < 7; r++) {
                uint8_t bits = g[r];
                for (int c = 0; c < 5; c++) {
                    if (bits & (0x10u >> c)) {
                        int px = x + c, py = y0 + r;
                        if (px >= 0 && py >= 0 && px < SUB_W && py < SUB_H)
                            s_sub_pixels[py * SUB_W + px] = fg;
                    }
                }
            }
        }
    }
}

/* ── Texture Pool Helper ──────────────────────────────────────────── */
static uint32_t img_alloc(uint32_t size, uint32_t align)
{
    uint32_t off = align_up(s_img_cursor, align);
    if (off + size > DK_IMG_POOL_SZ) {
        s_diag_img_evicts++;
        fprintf(stderr, "[nv2a_dk] image pool full (%u MB); evicting texture cache\n",
                DK_IMG_POOL_SZ / (1024u * 1024u));
        dkQueueWaitIdle(s_queue);
        s_img_epoch++;
        memset(s_tex_cache, 0, sizeof s_tex_cache);
        tex_ht_reset();
        memset(s_wide_cache, 0, sizeof s_wide_cache);
        memset(s_wide_ht, -1, sizeof s_wide_ht);
        s_next_tex_desc = (s_menu_ready && s_menu_desc) ? (s_menu_desc + 1u) :
                          (s_sub_ready && s_sub_desc) ? (s_sub_desc + 1u) :
                          (s_prog_ready && s_prog_desc) ? (s_prog_desc + 1u) :
                          (s_ovl_ready && s_ovl_desc) ? (s_ovl_desc + 1u) : 1u;
        /* Keep render targets, FPS overlay, subtitle and progress surfaces intact */
        uint32_t rt_end = s_white_off + 4096u;
        if (s_ovl_ready && s_ovl_off != UINT32_MAX) {
            uint32_t ovl_end = s_ovl_off + align_up(OVL_W * OVL_H * 4u, 4096u);
            if (ovl_end > rt_end) rt_end = ovl_end;
        }
        if (s_sub_ready && s_sub_off != UINT32_MAX) {
            uint32_t sub_end = s_sub_off + align_up(SUB_W * SUB_H * 4u, 4096u);
            if (sub_end > rt_end) rt_end = sub_end;
        }
        if (s_prog_ready && s_prog_off != UINT32_MAX) {
            uint32_t prog_end = s_prog_off + align_up(PROG_W * PROG_H * 4u, 4096u);
            if (prog_end > rt_end) rt_end = prog_end;
        }
        if (s_port_rt_ready && s_port_d_off != UINT32_MAX) {
            DkImageLayout const *pl = dkImageGetLayout(&s_port_depth_img);
            uint32_t pend = s_port_d_off + (uint32_t)dkImageLayoutGetSize(pl);
            if (pend > rt_end) rt_end = pend;
        }
        for (int i = 0; i < DK_MAX_RT; i++) {
            if (s_rts[i].used) {
                DkImageLayout const *l = dkImageGetLayout(&s_rts[i].color_img);
                uint32_t e1 = s_rts[i].color_off + (uint32_t)dkImageLayoutGetSize(l);
                if (e1 > rt_end) rt_end = e1;
                l = dkImageGetLayout(&s_rts[i].depth_img);
                uint32_t e2 = s_rts[i].depth_off + (uint32_t)dkImageLayoutGetSize(l);
                if (e2 > rt_end) rt_end = e2;
                if (s_rts[i].desc_idx >= s_next_tex_desc)
                    s_next_tex_desc = s_rts[i].desc_idx + 1u;
            }
        }
        s_img_cursor = align_up(rt_end, align);
        off = s_img_cursor;
        if (off + size > DK_IMG_POOL_SZ)
            return UINT32_MAX;
    }
    s_img_cursor = off + size;
    return off;
}

static void init_sampler_desc(uint32_t idx, DkWrapMode u, DkWrapMode v)
{
    DkSampler s;
    dkSamplerDefaults(&s);
    s.minFilter = DkFilter_Linear;
    s.magFilter = DkFilter_Linear;
    s.mipFilter = DkMipFilter_Linear;
    s.wrapMode[0] = u;
    s.wrapMode[1] = v;
    s.wrapMode[2] = DkWrapMode_ClampToEdge;
    s.maxAnisotropy = s_af;
    s.lodBias = s_lod_bias;
    dkSamplerDescriptorInitialize(&s_samp_descs[idx], &s);
}

static uint32_t sampler_index_for(uint32_t addr_u, uint32_t addr_v)
{
    uint32_t u = (addr_u >= 1 && addr_u <= 4) ? addr_u - 1 : 0;
    uint32_t v = (addr_v >= 1 && addr_v <= 4) ? addr_v - 1 : 0;
    return u * 4 + v;
}

static void dk_diag_log(const char *msg)
{
    static int s_first = 1;
    FILE *f = fopen("sdmc:/switch/defjamx/dk_diag.txt", s_first ? "w" : "a");
    s_first = 0;
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

/* ── Canonical Shader Hashing, Key Recording & Precompilation ─────── */
static const char kShaderKeysPath[] = "sdmc:/switch/defjamx/shader_keys.bin";
static const char kDefaultXbePath[] = "sdmc:/switch/defjamx/game/default.xbe";
static int s_shk_hdr_ok = 0;

static uint32_t vsh_exec_len(const uint32_t (*prog)[4], uint32_t slots, uint32_t start)
{
    if (!prog || start >= slots) return 0;
    uint32_t max_len = slots - start;
    if (max_len > 136u) max_len = 136u;
    for (uint32_t i = 0; i < max_len; i++) {
        if (prog[start + i][3] & 1u)
            return i + 1u;
    }
    return max_len;
}

static uint64_t vsh_hash_canonical(const uint32_t (*prog)[4], uint32_t slots, uint32_t start)
{
    uint32_t len = vsh_exec_len(prog, slots, start);
    if (!len) return 0;
    return fnv1a_64(prog[start], (size_t)len * 16u) ^ 0x57533238ULL;
}

static void psh_key_normalize(Nv2aPshKey *pk)
{
    uint32_t count = pk->control & 0xFFu;
    if (count > 8u) count = 8u;
    pk->control = (pk->control & (0x00011100u | NV2A_PSH_CTRL_NO_ALPHA_TEST)) | count;
    for (uint32_t i = count; i < 8u; i++) {
        pk->color_icw[i] = 0;
        pk->color_ocw[i] = 0;
        pk->alpha_icw[i] = 0;
        pk->alpha_ocw[i] = 0;
    }
    pk->shader_program &= 0xFFFFFu;
    uint32_t m2 = (pk->shader_program >> 10) & 0x1Fu;
    uint32_t m3 = (pk->shader_program >> 15) & 0x1Fu;
    if (m2 == 15u || m2 == 16u || m3 == 15u || m3 == 16u)
        pk->other_input &= 0x00FF0000u;
    else
        pk->other_input = 0;
}

static void record_shader_key(uint32_t kind, const void *payload, uint32_t payload_bytes)
{
    if (!payload || !payload_bytes) return;
    if (!s_shk_hdr_ok) {
        FILE *test = fopen(kShaderKeysPath, "rb");
        int need_hdr = 1;
        if (test) {
            char magic[4];
            uint32_t ver = 0;
            if (fread(magic, 1, 4, test) == 4 && memcmp(magic, "DJSK", 4) == 0 &&
                fread(&ver, 4, 1, test) == 1 && ver == 1u) {
                need_hdr = 0;
            }
            fclose(test);
        }
        if (need_hdr) {
            FILE *w = fopen(kShaderKeysPath, "wb");
            if (!w) return;
            uint32_t ver = 1u;
            fwrite("DJSK", 1, 4, w);
            fwrite(&ver, 4, 1, w);
            fflush(w);
            fclose(w);
        }
        s_shk_hdr_ok = 1;
    }
    FILE *fp = fopen(kShaderKeysPath, "ab");
    if (!fp) return;
    fwrite(&kind, 4, 1, fp);
    fwrite(&payload_bytes, 4, 1, fp);
    fwrite(payload, 1, payload_bytes, fp);
    fflush(fp);
    fclose(fp);
}

static int is_internal_shader_key(uint64_t key)
{
    switch (key) {
    case 0xB1170002ULL:
    case 0xB1170004ULL:
    case 0xB1170005ULL:
    case 0xB1170008ULL:
    case 0xB1170009ULL:
    case 0xB117000AULL:
    case 0xF1CED004ULL:
        return 1;
    default:
        return 0;
    }
}

static void preload_cached_shader_cb(uint64_t key, int stage, const uint8_t *dksh, size_t sz, void *ctx)
{
    uint32_t *count = (uint32_t *)ctx;
    if (is_internal_shader_key(key) || !dksh || !sz) return;
    if (find_shader(key, stage)) return;
    int slot = -1;
    for (int i = 0; i < DK_MAX_SHADERS; i++) {
        if (!s_shaders[i].used) { slot = i; break; }
    }
    if (slot < 0) return;
    uint32_t off = 0;
    if (!upload_shader_dksh(dksh, sz, &s_shaders[slot].shader, &off)) return;
    s_shaders[slot].used = 1;
    s_shaders[slot].hash = key;
    s_shaders[slot].stage = stage;
    s_shaders[slot].code_off = off;
    uint32_t idx = shader_ht_bucket(key, stage);
    for (uint32_t step = 0; step < DK_SHADER_HT_SZ; step++) {
        uint32_t pos = (idx + step) & (DK_SHADER_HT_SZ - 1u);
        if (s_shader_ht[pos] < 0) {
            s_shader_ht[pos] = (int16_t)slot;
            break;
        }
    }
    if (count) (*count)++;
}

static void prog_draw_text(int x0, int y0, int scale, const char *txt, uint32_t fg_abgr)
{
    int x = x0;
    for (const char *p = txt; *p; p++, x += 6 * scale) {
        const uint8_t *g = ovl_glyph(*p);
        for (int r = 0; r < 7; r++) {
            uint8_t bits = g[r];
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    for (int sy = 0; sy < scale; sy++) {
                        int py = y0 + r * scale + sy;
                        if (py < 0 || py >= PROG_H) continue;
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x + c * scale + sx;
                            if (px < 0 || px >= PROG_W) continue;
                            s_prog_pixels[py * PROG_W + px] = fg_abgr;
                        }
                    }
                }
            }
        }
    }
}

static inline uint32_t prog_white(float alpha)
{
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    uint32_t v = (uint32_t)(alpha * 255.0f + 0.5f);
    return 0xFF000000u | (v << 16) | (v << 8) | v;
}

static inline float prog_smooth(float t)
{
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static void prog_fill_pill(int x0, int y0, int x1, int y1, uint32_t col_abgr)
{
    int h = y1 - y0;
    int w = x1 - x0;
    if (w <= 0 || h <= 0) return;
    int r = h / 2;
    if (r > w / 2) r = w / 2;
    for (int y = y0; y < y1; y++) {
        if (y < 0 || y >= PROG_H) continue;
        for (int x = x0; x < x1; x++) {
            if (x < 0 || x >= PROG_W) continue;
            /* Round pill corners */
            int dx = 0, dy = 0;
            if (x < x0 + r) dx = (x0 + r) - x;
            else if (x >= x1 - r) dx = x - (x1 - r - 1);
            if (y < y0 + r) dy = (y0 + r) - y;
            else if (y >= y1 - r) dy = y - (y1 - r - 1);
            if (dx > 0 && dy > 0 && (dx * dx + dy * dy) > r * r)
                continue;
            s_prog_pixels[y * PROG_W + x] = col_abgr;
        }
    }
}

static const char *s_prog_label = "PREPARING GRAPHICS";
static const char *s_prog_note  = NULL;

static void dk_draw_shader_progress_ex(float progress, float opacity, int finishing)
{
    if (!s_prog_ready || !s_swapchain || !s_queue) return;
    if (dkQueueIsInErrorState(s_queue)) return;

    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;
    float alpha = prog_smooth(opacity);

    memset(s_prog_pixels, 0, sizeof s_prog_pixels);
    for (int i = 0; i < PROG_W * PROG_H; i++)
        s_prog_pixels[i] = 0xFF000000u;

    if (alpha > 0.004f) {
        const int bx0 = 60, bx1 = 420;
        const int by0 = 38, by1 = 42; /* 4 px thin pill bar, matching recharged_nx */
        const int bar_w = bx1 - bx0;
        const int text_y = 14;

        /* Left label: matches recharged_nx "Preparing graphics" at 88% white */
        prog_draw_text(bx0, text_y, 2, s_prog_label ? s_prog_label : "PREPARING GRAPHICS", prog_white(0.88f * alpha));

        /* Right percentage: matches recharged_nx at 45% white, caps at 99% until finishing */
        int pct = finishing ? (int)(progress * 100.0f + 0.5f) : (int)(progress * 100.0f);
        if (!finishing && pct > 99) pct = 99;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        char pbuf[16];
        snprintf(pbuf, sizeof pbuf, "%d%%", pct);
        int plen = (int)strlen(pbuf) * 12; /* 6 * scale(2) */
        prog_draw_text(bx1 - plen, text_y, 2, pbuf, prog_white(0.45f * alpha));

        /* Track: 12% white */
        prog_fill_pill(bx0, by0, bx1, by1, prog_white(0.12f * alpha));

        /* Fill: 92% white */
        int fill_w = (int)((float)bar_w * progress + 0.5f);
        if (fill_w > 0)
            prog_fill_pill(bx0, by0, bx0 + fill_w, by1, prog_white(0.92f * alpha));

        /* Optional note under the bar (scale=1, 6 px/char, 40% white) */
        if (s_prog_note && *s_prog_note) {
            int nlen = (int)strlen(s_prog_note) * 6;
            int nx = (PROG_W - nlen) / 2;
            if (nx < 8) nx = 8;
            prog_draw_text(nx, by1 + 8, 1, s_prog_note, prog_white(0.45f * alpha));
        }
    }

    DkCmdBuf cb = s_cmdbuf[s_cur_slot];
    dkCmdBufClear(cb);
    s_slot_cursor[s_cur_slot] = 0;
    dkCmdBufBindImageDescriptorSet(cb, s_tex_desc_gpu, DK_MAX_TEX_DESC);
    dkCmdBufBindSamplerDescriptorSet(cb, s_samp_desc_gpu, 16);

    DkGpuAddr pgpu = 0;
    void *pcpu = data_alloc(sizeof s_prog_pixels, 256, &pgpu);
    if (!pcpu) return;
    memcpy(pcpu, s_prog_pixels, sizeof s_prog_pixels);
    DkCopyBuf src = { pgpu, 0, 0 };
    DkImageRect dst = { 0, 0, 0, PROG_W, PROG_H, 1 };
    dkCmdBufCopyBufferToImage(cb, &src, &s_prog_view, &dst, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);

    int fb = dkQueueAcquireImage(s_queue, s_swapchain);
    const DkImageView *fbv = &s_fb_views[fb];
    dkCmdBufBindRenderTargets(cb, &fbv, 1, NULL);
    float clr[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; /* pure black like recharged_nx */
    dkCmdBufClearColor(cb, 0, DkColorMask_RGBA, clr);

    DkRasterizerState rs; dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;
    DkDepthStencilState dss; dkDepthStencilStateDefaults(&dss);
    dss.depthTestEnable = false; dss.depthWriteEnable = false;
    DkColorState cs; dkColorStateDefaults(&cs);
    DkColorWriteState cws; dkColorWriteStateDefaults(&cws);
    dkCmdBufBindRasterizerState(cb, &rs);
    dkCmdBufBindDepthStencilState(cb, &dss);
    dkCmdBufBindColorState(cb, &cs);
    dkCmdBufBindColorWriteState(cb, &cws);

    /* 1:1 native 720p centered blit (crisp edges, zero upscaling blur) */
    const float dw = (float)PROG_W;
    const float dh = (float)PROG_H;
    const float dx = ((float)DK_SCREEN_W - dw) * 0.5f;
    const float dy = ((float)DK_SCREEN_H - dh) * 0.5f;
    DkViewport vp = { dx, dy, dw, dh, 0.0f, 1.0f };
    DkScissor  sc = { (uint32_t)dx, (uint32_t)dy, (uint32_t)dw, (uint32_t)dh };
    dkCmdBufSetViewports(cb, 0, &vp, 1);
    dkCmdBufSetScissors(cb, 0, &sc, 1);
    const DkShader *sh[2] = { &s_blit_vs, &s_ovl_fs };
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
    DkResHandle h = dkMakeTextureHandle(s_prog_desc, sampler_index_for(3, 3));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
    dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

    DkCmdList cl = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(s_queue, cl);
    dkQueuePresentImage(s_queue, s_swapchain, fb);
    dkQueueWaitIdle(s_queue);
    dkCmdBufClear(cb);
    s_slot_cursor[s_cur_slot] = 0;
    s_cmd_open = 0;
}

static void dk_draw_shader_progress(int cur, int total)
{
    if (total <= 0) return;
    dk_draw_shader_progress_ex((float)cur / (float)total, 1.0f, cur >= total);
}

static void dk_play_loading_finish_fade(void)
{
    if (!s_prog_ready || !s_swapchain || !s_queue) return;
    /* Hold 100% briefly then smooth fade-out to black (matches recharged_nx GraphicsLoadingView) */
    for (int i = 0; i < 6; i++) {
        dk_draw_shader_progress_ex(1.0f, 1.0f, 1);
        svcSleepThread(16000000ULL);
    }
    const int fade_steps = 14;
    for (int i = 1; i <= fade_steps; i++) {
        float op = 1.0f - (float)i / (float)fade_steps;
        dk_draw_shader_progress_ex(1.0f, op, 1);
        svcSleepThread(16000000ULL);
    }
}

static void dk_play_loading_preload_anim(void)
{
    if (!s_prog_ready || !s_swapchain || !s_queue) return;
    /* Brief, clean fade-in + sweep so the user sees the recharged_nx loading UI even when cached */
    const int fade_in = 10;
    for (int i = 1; i <= fade_in; i++) {
        float op = (float)i / (float)fade_in;
        float pr = 0.25f * op;
        dk_draw_shader_progress_ex(pr, op, 0);
        svcSleepThread(16000000ULL);
    }
    const int sweep = 24;
    for (int i = 1; i <= sweep; i++) {
        float t = (float)i / (float)sweep;
        float pr = 0.25f + 0.75f * prog_smooth(t);
        dk_draw_shader_progress_ex(pr, 1.0f, i == sweep);
        svcSleepThread(16000000ULL);
    }
    dk_play_loading_finish_fade();
}

typedef struct {
    int stage;
    uint64_t hash;
    uint32_t vsh_len;
    uint32_t vsh_prog[136][4];
    Nv2aPshKey psh_key;
} PrecompileJob;

static int precompile_list_add(PrecompileJob **arr, int *count, int *cap, const PrecompileJob *job, int *already_cached)
{
    for (int i = 0; i < *count; i++) {
        if ((*arr)[i].stage == job->stage && (*arr)[i].hash == job->hash)
            return 0;
    }
    if (nv2a_dk_uam_has_cached(job->hash)) {
        if (already_cached) (*already_cached)++;
        return 0;
    }
    if (*count >= *cap) {
        int ncap = (*cap == 0) ? 64 : (*cap * 2);
        PrecompileJob *narr = (PrecompileJob *)realloc(*arr, (size_t)ncap * sizeof(PrecompileJob));
        if (!narr) return -1;
        *arr = narr;
        *cap = ncap;
    }
    (*arr)[(*count)++] = *job;
    return 1;
}

static void add_psh_precompile_variants(PrecompileJob **arr, int *count, int *cap, const Nv2aPshKey *base, int *already_cached)
{
    Nv2aPshKey pk = *base;
    psh_key_normalize(&pk);
    PrecompileJob job;
    memset(&job, 0, sizeof job);
    job.stage = NV2A_UAM_FRAGMENT;
    job.psh_key = pk;
    job.hash = fnv1a_64(&pk, sizeof pk);
    precompile_list_add(arr, count, cap, &job, already_cached);

    if (base->final0 == 0 && base->final1 == 0) {
        const uint32_t fvars[2][2] = {
            { 0x0000000Cu, 0x00001C80u }, /* standard no-fog final combiner */
            { 0x130C0300u, 0x00001C80u }, /* standard fog final combiner */
        };
        for (int v = 0; v < 2; v++) {
            pk = *base;
            pk.final0 = fvars[v][0];
            pk.final1 = fvars[v][1];
            psh_key_normalize(&pk);
            job.psh_key = pk;
            job.hash = fnv1a_64(&pk, sizeof pk);
            precompile_list_add(arr, count, cap, &job, already_cached);
        }
    }
}

static void dk_precompile_shaders(void)
{
    PrecompileJob *jobs = NULL;
    int job_count = 0, job_cap = 0, already_cached = 0;
    int from_xbe = 0, from_keys = 0;

    /* 1. Scan default.xbe for XDK vertex shaders and D3DPIXELSHADERDEF structs */
    FILE *xbe = fopen(kDefaultXbePath, "rb");
    if (xbe) {
        fseek(xbe, 0, SEEK_END);
        long sz = ftell(xbe);
        fseek(xbe, 0, SEEK_SET);
        if (sz > 0x1000 && sz < 16 * 1024 * 1024) {
            uint8_t *buf = (uint8_t *)malloc((size_t)sz);
            if (buf && fread(buf, 1, (size_t)sz, xbe) == (size_t)sz) {
                /* VSH: header [0x78, 0x20|0x73|0x77, uint16 cnt] */
                for (long off = 0; off + 20 <= sz; off += 4) {
                    uint8_t b0 = buf[off], b1 = buf[off + 1];
                    uint16_t cnt = (uint16_t)buf[off + 2] | ((uint16_t)buf[off + 3] << 8);
                    if (b0 == 0x78 && (b1 == 0x20 || b1 == 0x73 || b1 == 0x77) &&
                        cnt >= 1 && cnt <= 136 && off + 4 + (long)cnt * 16 <= sz) {
                        int ok = 1;
                        for (uint16_t i = 0; i < cnt; i++) {
                            uint32_t w0;
                            memcpy(&w0, buf + off + 4 + i * 16, 4);
                            if (w0 != 0) { ok = 0; break; }
                        }
                        if (!ok) continue;
                        uint32_t last_w3;
                        memcpy(&last_w3, buf + off + 4 + (cnt - 1) * 16 + 12, 4);
                        if ((last_w3 & 1u) == 0) continue;

                        PrecompileJob job;
                        memset(&job, 0, sizeof job);
                        job.stage = NV2A_UAM_VERTEX;
                        memcpy(job.vsh_prog, buf + off + 4, (size_t)cnt * 16u);
                        job.vsh_len = vsh_exec_len(job.vsh_prog, cnt, 0);
                        job.hash = vsh_hash_canonical(job.vsh_prog, cnt, 0);
                        if (job.vsh_len && job.hash) {
                            if (precompile_list_add(&jobs, &job_count, &job_cap, &job, &already_cached) > 0)
                                from_xbe++;
                        }
                    }
                }
                /* PSH: D3DPIXELSHADERDEF (240 bytes, PSCombinerCount at +0xD4) */
                for (long off = 0; off + 0xF0 <= sz; off += 4) {
                    uint32_t comb_cnt, tex_modes, in_tex;
                    memcpy(&comb_cnt,  buf + off + 0xD4, 4);
                    memcpy(&tex_modes, buf + off + 0xD8, 4);
                    memcpy(&in_tex,    buf + off + 0xE0, 4);
                    uint32_t cnt = comb_cnt & 0xFFu;
                    if (cnt < 1 || cnt > 8) continue;
                    if ((comb_cnt & 0xFFFFFF00u) != 0x00011100u) continue;
                    if ((tex_modes & ~0xFFFFFu) != 0) continue;
                    uint32_t m0 = tex_modes & 0x1Fu, m1 = (tex_modes >> 5) & 0x1Fu;
                    uint32_t m2 = (tex_modes >> 10) & 0x1Fu, m3 = (tex_modes >> 15) & 0x1Fu;
                    if (m0 > 18 || m1 > 18 || m2 > 18 || m3 > 18) continue;
                    if ((in_tex & ~0x0FFF0000u) != 0) continue;

                    Nv2aPshKey pk;
                    memset(&pk, 0, sizeof pk);
                    memcpy(pk.alpha_icw, buf + off + 0x00, 32);
                    memcpy(&pk.final0,   buf + off + 0x20, 4);
                    memcpy(&pk.final1,   buf + off + 0x24, 4);
                    memcpy(pk.alpha_ocw, buf + off + 0x68, 32);
                    memcpy(pk.color_icw, buf + off + 0x88, 32);
                    memcpy(pk.color_ocw, buf + off + 0xB4, 32);
                    pk.control        = comb_cnt;
                    pk.shader_program = tex_modes;
                    pk.other_input    = in_tex;
                    int prev = job_count;
                    add_psh_precompile_variants(&jobs, &job_count, &job_cap, &pk, &already_cached);
                    from_xbe += (job_count - prev);
                }
            }
            free(buf);
        }
        fclose(xbe);
    }

    /* 2. Load previously recorded keys from shader_keys.bin */
    FILE *kf = fopen(kShaderKeysPath, "rb");
    if (kf) {
        char magic[4];
        uint32_t ver = 0;
        if (fread(magic, 1, 4, kf) == 4 && memcmp(magic, "DJSK", 4) == 0 &&
            fread(&ver, 4, 1, kf) == 1 && ver == 1u) {
            s_shk_hdr_ok = 1;
            uint32_t kind = 0, pbytes = 0;
            while (fread(&kind, 4, 1, kf) == 1 && fread(&pbytes, 4, 1, kf) == 1) {
                if (kind == 1u && pbytes >= 16u && pbytes <= 136u * 16u && (pbytes % 16u) == 0u) {
                    PrecompileJob job;
                    memset(&job, 0, sizeof job);
                    job.stage = NV2A_UAM_VERTEX;
                    if (fread(job.vsh_prog, 1, pbytes, kf) != pbytes) break;
                    uint32_t slots = pbytes / 16u;
                    job.vsh_len = vsh_exec_len(job.vsh_prog, slots, 0);
                    job.hash = vsh_hash_canonical(job.vsh_prog, slots, 0);
                    if (job.vsh_len && job.hash) {
                        if (precompile_list_add(&jobs, &job_count, &job_cap, &job, &already_cached) > 0)
                            from_keys++;
                    }
                } else if (kind == 2u && pbytes == sizeof(Nv2aPshKey)) {
                    Nv2aPshKey pk;
                    if (fread(&pk, 1, pbytes, kf) != pbytes) break;
                    psh_key_normalize(&pk);
                    PrecompileJob job;
                    memset(&job, 0, sizeof job);
                    job.stage = NV2A_UAM_FRAGMENT;
                    job.psh_key = pk;
                    job.hash = fnv1a_64(&pk, sizeof pk);
                    if (precompile_list_add(&jobs, &job_count, &job_cap, &job, &already_cached) > 0)
                        from_keys++;
                } else {
                    break;
                }
            }
        }
        fclose(kf);
    }

    if (job_count > 0) {
        fprintf(stderr, "[nv2a_dk] precompiling %d shaders (xbe=%d keys=%d cached=%d)\n",
                job_count, from_xbe, from_keys, already_cached);
        uint64_t t0 = armGetSystemTick();
        dk_draw_shader_progress(0, job_count);
        for (int i = 0; i < job_count; i++) {
            PrecompileJob *j = &jobs[i];
            if (j->stage == NV2A_UAM_VERTEX) {
                char vsrc[65536];
                const char *pre = nv2a_gl_vsh_prelude();
                int n = snprintf(vsrc, sizeof vsrc, "%s", pre);
                int pn = nv2a_gl_vsh_program(j->vsh_prog, j->vsh_len, 0, vsrc + n, sizeof(vsrc) - n);
                if (pn > 0) {
                    snprintf(vsrc + n + pn, sizeof(vsrc) - n - pn, "%s", nv2a_gl_vsh_main_program());
                    get_or_compile_shader(j->hash, NV2A_UAM_VERTEX, vsrc);
                }
            } else {
                char fsrc[32768];
                if (nv2a_gl_psh(&j->psh_key, fsrc, sizeof fsrc) > 0) {
                    get_or_compile_shader(j->hash, NV2A_UAM_FRAGMENT, fsrc);
                }
            }
            dk_draw_shader_progress(i + 1, job_count);
        }
        double secs = (double)(armGetSystemTick() - t0) / 19200000.0;
        fprintf(stderr, "[nv2a_dk] precompiled %d shaders in %.2f s\n", job_count, secs);
        dk_play_loading_finish_fade();
    }
    free(jobs);

    uint32_t preloaded = 0;
    nv2a_dk_uam_foreach_cached(preload_cached_shader_cb, &preloaded);
    fprintf(stderr, "[nv2a_dk] preloaded %u cached shaders into GPU code pool\n", preloaded);
    if (job_count == 0 && preloaded > 0) {
        dk_play_loading_preload_anim();
    }
}

/* ── Lazy Initialization ──────────────────────────────────────────── */
static int dk_init(void)
{
    if (s_ready) return 1;
    if (s_failed) return 0;

    fprintf(stderr, "[nv2a_dk] initializing bare-metal Deko3D renderer...\n");
    nv2a_shader_vk = 1;

    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.flags = DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_DepthZeroToOne;
    s_dev = dkDeviceCreate(&dm);
    if (!s_dev) { s_failed = 1; return 0; }

    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, s_dev);
    qm.flags = DkQueueFlags_Graphics;
    s_queue = dkQueueCreate(&qm);
    if (!s_queue) { s_failed = 1; return 0; }

    /* Code pool (shaders) */
    s_code_cpu = memalign(DK_MEMBLOCK_ALIGNMENT, DK_CODE_POOL_SZ);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, s_dev, DK_CODE_POOL_SZ);
    mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    mm.storage = s_code_cpu;
    s_code_blk = dkMemBlockCreate(&mm);

    /* Data ring pool (uniforms, vertices, indices, texture staging) */
    s_data_cpu = memalign(DK_MEMBLOCK_ALIGNMENT, DK_DATA_POOL_SZ);
    dkMemBlockMakerDefaults(&mm, s_dev, DK_DATA_POOL_SZ);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    mm.storage = s_data_cpu;
    s_data_blk = dkMemBlockCreate(&mm);
    s_data_gpu = dkMemBlockGetGpuAddr(s_data_blk);

    /* Image pool (render targets + textures + HD textures) */
    s_img_cpu = memalign(DK_MEMBLOCK_ALIGNMENT, DK_IMG_POOL_SZ);
    dkMemBlockMakerDefaults(&mm, s_dev, DK_IMG_POOL_SZ);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    mm.storage = s_img_cpu;
    s_img_blk = dkMemBlockCreate(&mm);

    /* Descriptor pool */
    uint32_t tex_desc_sz  = align_up(DK_MAX_TEX_DESC * sizeof(DkImageDescriptor), 256);
    uint32_t samp_desc_sz = align_up(DK_MAX_SAMP_DESC * sizeof(DkSamplerDescriptor), 256);
    uint32_t desc_tot = align_up(tex_desc_sz + samp_desc_sz, DK_MEMBLOCK_ALIGNMENT);
    void *desc_cpu = memalign(DK_MEMBLOCK_ALIGNMENT, desc_tot);
    dkMemBlockMakerDefaults(&mm, s_dev, desc_tot);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    mm.storage = desc_cpu;
    s_desc_blk = dkMemBlockCreate(&mm);
    s_tex_descs = (DkImageDescriptor *)desc_cpu;
    s_samp_descs = (DkSamplerDescriptor *)((uint8_t *)desc_cpu + tex_desc_sz);
    s_tex_desc_gpu = dkMemBlockGetGpuAddr(s_desc_blk);
    s_samp_desc_gpu = s_tex_desc_gpu + tex_desc_sz;

    /* Phase 1 graphics quality settings (configurable via defjamx_env.txt) */
    {
        const char *env_h = getenv("DEFJAM_RT_HEIGHT");
        if (env_h && *env_h) {
            int th = atoi(env_h);
            if (th <= 0 || th == 480) {
                s_rt_target_h = 480u;
                s_rt_scale_y = 1.0f;
            } else {
                if (th < 360) th = 360;
                if (th > 1080) th = 1080;
                s_rt_target_h = (uint32_t)th;
                s_rt_scale_y = (float)th / 480.0f;
            }
        } else {
            s_rt_target_h = 480u;
            s_rt_scale_y = 1.0f;
        }
        const char *env_af = getenv("DEFJAM_AF");
        if (env_af && *env_af) {
            int af = atoi(env_af);
            if (af < 1) af = 1;
            if (af > 16) af = 16;
            s_af = (float)af;
        } else {
            s_af = 16.0f;
        }
        const char *env_lb = getenv("DEFJAM_LOD_BIAS");
        if (env_lb && *env_lb) {
            float lb = (float)atof(env_lb);
            if (lb < -1.0f) lb = -1.0f;
            if (lb > 1.0f) lb = 1.0f;
            s_lod_bias = lb;
        } else {
            s_lod_bias = -0.25f;
        }
        const char *env_rcas = getenv("DEFJAM_RCAS");
        if (env_rcas && *env_rcas) {
            float rc = (float)atof(env_rcas);
            if (rc < 0.0f) rc = 0.0f;
            if (rc > 1.0f) rc = 1.0f;
            s_rcas_strength = rc;
        } else {
            s_rcas_strength = 0.0f;
        }
        s_rcas_con = exp2f(-(1.0f - s_rcas_strength) * 2.0f);
        const char *env_fxaa = getenv("DEFJAM_FXAA");
        s_fxaa_enabled = (env_fxaa && *env_fxaa == '1') ? 1 : 0;
        fprintf(stderr, "[nv2a_dk] gfx: rt_h=%u (scale_y=%.3f) af=%.0f lod_bias=%.2f rcas=%.2f (con=%.3f) fxaa=%d\n",
                s_rt_target_h, s_rt_scale_y, s_af, s_lod_bias, s_rcas_strength, s_rcas_con, s_fxaa_enabled);
    }

    for (uint32_t u = 0; u < 4; u++)
        for (uint32_t v = 0; v < 4; v++)
            init_sampler_desc(u * 4 + v, map_wrap(u + 1), map_wrap(v + 1));

    /* Per-slot command buffers & fences */
    for (int i = 0; i < DK_NUM_SLOTS; i++) {
        s_cmd_cpu[i] = memalign(DK_MEMBLOCK_ALIGNMENT, DK_CMD_MEM_SZ);
        dkMemBlockMakerDefaults(&mm, s_dev, DK_CMD_MEM_SZ);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        mm.storage = s_cmd_cpu[i];
        s_cmd_blk[i] = dkMemBlockCreate(&mm);
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, s_dev);
        s_cmdbuf[i] = dkCmdBufCreate(&cm);
        memset(&s_fence[i], 0, sizeof s_fence[i]);
        s_slot_has_ts[i] = 0;
    }

    /* Hardware GPU timestamp query pool (CpuUncached | GpuUncached) */
    {
        uint32_t ts_sz = DK_MEMBLOCK_ALIGNMENT;
        void *ts_mem = memalign(DK_MEMBLOCK_ALIGNMENT, ts_sz);
        if (ts_mem) {
            memset(ts_mem, 0, ts_sz);
            dkMemBlockMakerDefaults(&mm, s_dev, ts_sz);
            mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached;
            mm.storage = ts_mem;
            s_ts_blk = dkMemBlockCreate(&mm);
            if (s_ts_blk) {
                s_ts_cpu = (DkTsReport *)ts_mem;
                s_ts_gpu = dkMemBlockGetGpuAddr(s_ts_blk);
            }
        }
    }

    /* Swapchain (dedicated GpuCached|Image memblock per deko3d requirements) */
    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_RGBA8_Unorm;
    ilm.dimensions[0] = DK_SCREEN_W;
    ilm.dimensions[1] = DK_SCREEN_H;
    DkImageLayout fb_layout;
    dkImageLayoutInitialize(&fb_layout, &ilm);
    uint32_t fb_sz = (uint32_t)align_up((uint32_t)dkImageLayoutGetSize(&fb_layout),
                                        (uint32_t)dkImageLayoutGetAlignment(&fb_layout));
    dkMemBlockMakerDefaults(&mm, s_dev, align_up(fb_sz * DK_NUM_FB, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    mm.storage = NULL;
    s_fb_blk = dkMemBlockCreate(&mm);
    DkImage const *fb_ptrs[DK_NUM_FB];
    for (int i = 0; i < DK_NUM_FB; i++) {
        dkImageInitialize(&s_fb_imgs[i], &fb_layout, s_fb_blk, (uint32_t)(i * fb_sz));
        dkImageViewDefaults(&s_fb_views[i], &s_fb_imgs[i]);
        fb_ptrs[i] = &s_fb_imgs[i];
    }
    DkSwapchainMaker scm;
    dkSwapchainMakerDefaults(&scm, s_dev, nwindowGetDefault(), fb_ptrs, DK_NUM_FB);
    s_swapchain = dkSwapchainCreate(&scm);
    if (!s_swapchain) {
        fprintf(stderr, "[nv2a_dk] dkSwapchainCreate failed\n");
        s_failed = 1;
        return 0;
    }

    /* 1x1 white fallback texture (descriptor slot 0) */
    tex_ht_reset();
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.format = DkImageFormat_RGBA8_Unorm;
    ilm.dimensions[0] = 1; ilm.dimensions[1] = 1;
    DkImageLayout wl;
    dkImageLayoutInitialize(&wl, &ilm);
    s_white_off = img_alloc((uint32_t)dkImageLayoutGetSize(&wl), (uint32_t)dkImageLayoutGetAlignment(&wl));
    dkImageInitialize(&s_white_img, &wl, s_img_blk, s_white_off);
    DkImageView wv;
    dkImageViewDefaults(&wv, &s_white_img);
    dkImageDescriptorInitialize(&s_tex_descs[0], &wv, false, false);

    /* Init vendored patched uam compiler + persistent DKSH cache */
    if (!nv2a_dk_uam_init("sdmc:/switch/defjamx/dksh_cache.bin")) {
        fprintf(stderr, "[nv2a_dk] uam init failed\n");
        s_failed = 1;
        return 0;
    }

    /* Init XRTEX01 HD texture pack loader */
    memset(s_wide_ht, -1, sizeof s_wide_ht);
    nv2a_hdtex_init("sdmc:/switch/defjamx/mods");

    /* Compile present + fixed-function vertex shaders */
    uint8_t *dksh = NULL; size_t sz = 0;
    if (nv2a_dk_uam_get_or_compile(0xB1170004ULL, NV2A_UAM_VERTEX, s_blit_vs_src, &dksh, &sz)) {
        upload_shader_dksh(dksh, sz, &s_blit_vs, NULL); free(dksh);
    }
    if (nv2a_dk_uam_get_or_compile(0xB1170002ULL, NV2A_UAM_FRAGMENT, s_blit_fs_src, &dksh, &sz)) {
        upload_shader_dksh(dksh, sz, &s_blit_fs, NULL); free(dksh);
    }
    if (nv2a_dk_uam_get_or_compile(0xB117000BULL, NV2A_UAM_FRAGMENT, s_rcas_fs_src, &dksh, &sz)) {
        upload_shader_dksh(dksh, sz, &s_rcas_fs, NULL); free(dksh);
        s_rcas_ready = 1;
    }
    if (nv2a_dk_uam_get_or_compile(0xB117000CULL, NV2A_UAM_FRAGMENT, s_fxaa_fs_src, &dksh, &sz)) {
        upload_shader_dksh(dksh, sz, &s_fxaa_fs, NULL); free(dksh);
        s_fxaa_ready = 1;
    }
    if (nv2a_dk_uam_get_or_compile(0xB1170005ULL, NV2A_UAM_FRAGMENT, s_ovl_fs_src, &dksh, &sz)) {
        upload_shader_dksh(dksh, sz, &s_ovl_fs, NULL); free(dksh);
    }
    {
        int ok = 1;
        ok &= nv2a_dk_uam_get_or_compile(0xB1170008ULL, NV2A_UAM_FRAGMENT, s_sf_down_fs_src, &dksh, &sz);
        if (ok) { upload_shader_dksh(dksh, sz, &s_sf_down_fs, NULL); free(dksh); }
        ok &= nv2a_dk_uam_get_or_compile(0xB1170009ULL, NV2A_UAM_FRAGMENT, s_sf_blur_h_fs_src, &dksh, &sz);
        if (ok) { upload_shader_dksh(dksh, sz, &s_sf_blur_h_fs, NULL); free(dksh); }
        ok &= nv2a_dk_uam_get_or_compile(0xB117000AULL, NV2A_UAM_FRAGMENT, s_sf_blur_v_fs_src, &dksh, &sz);
        if (ok) { upload_shader_dksh(dksh, sz, &s_sf_blur_v_fs, NULL); free(dksh); }
        if (ok) {
            for (int i = 0; i < 2; i++) {
                DkImageLayoutMaker sfm;
                dkImageLayoutMakerDefaults(&sfm, s_dev);
                sfm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
                sfm.format = DkImageFormat_RGBA8_Unorm;
                sfm.dimensions[0] = SF_W; sfm.dimensions[1] = SF_H;
                DkImageLayout sfl;
                dkImageLayoutInitialize(&sfl, &sfm);
                uint32_t off = img_alloc((uint32_t)dkImageLayoutGetSize(&sfl), (uint32_t)dkImageLayoutGetAlignment(&sfl));
                if (off == UINT32_MAX) { ok = 0; break; }
                dkImageInitialize(&s_sf_img[i], &sfl, s_img_blk, off);
                dkImageViewDefaults(&s_sf_view[i], &s_sf_img[i]);
                s_sf_desc[i] = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
                dkImageDescriptorInitialize(&s_tex_descs[s_sf_desc[i]], &s_sf_view[i], false, false);
            }
            s_sf_ready = ok;
        }
    }

    /* FPS overlay image (128x16 RGBA8, toggled with L + R + D-Pad Down) */
    {
        DkImageLayoutMaker olm;
        dkImageLayoutMakerDefaults(&olm, s_dev);
        olm.format = DkImageFormat_RGBA8_Unorm;
        olm.dimensions[0] = OVL_W; olm.dimensions[1] = OVL_H;
        DkImageLayout ol;
        dkImageLayoutInitialize(&ol, &olm);
        s_ovl_off = img_alloc((uint32_t)dkImageLayoutGetSize(&ol), (uint32_t)dkImageLayoutGetAlignment(&ol));
        if (s_ovl_off != UINT32_MAX) {
            dkImageInitialize(&s_ovl_img, &ol, s_img_blk, s_ovl_off);
            dkImageViewDefaults(&s_ovl_view, &s_ovl_img);
            s_ovl_desc = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
            dkImageDescriptorInitialize(&s_tex_descs[s_ovl_desc], &s_ovl_view, false, false);
            padInitializeAny(&s_ovl_pad);
            s_ovl_t0 = armGetSystemTick();
            s_ovl_enabled = (getenv("RECOMP_FPS_OVERLAY") && *getenv("RECOMP_FPS_OVERLAY") == '1');
            s_ovl_ready = 1;
        }
    }

    /* Voice subtitle overlay image (480x36 RGBA8) */
    {
        DkImageLayoutMaker slm;
        dkImageLayoutMakerDefaults(&slm, s_dev);
        slm.format = DkImageFormat_RGBA8_Unorm;
        slm.dimensions[0] = SUB_W; slm.dimensions[1] = SUB_H;
        DkImageLayout sl;
        dkImageLayoutInitialize(&sl, &slm);
        s_sub_off = img_alloc((uint32_t)dkImageLayoutGetSize(&sl), (uint32_t)dkImageLayoutGetAlignment(&sl));
        if (s_sub_off != UINT32_MAX) {
            dkImageInitialize(&s_sub_img, &sl, s_img_blk, s_sub_off);
            dkImageViewDefaults(&s_sub_view, &s_sub_img);
            s_sub_desc = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
            dkImageDescriptorInitialize(&s_tex_descs[s_sub_desc], &s_sub_view, false, false);
            s_sub_ready = 1;
        }
    }

    /* Switch Mod Menu overlay image (960x540 RGBA8) + dedicated staging buffer */
    {
        DkImageLayoutMaker mlm;
        dkImageLayoutMakerDefaults(&mlm, s_dev);
        mlm.format = DkImageFormat_RGBA8_Unorm;
        mlm.dimensions[0] = MENU_W; mlm.dimensions[1] = MENU_H;
        DkImageLayout ml;
        dkImageLayoutInitialize(&ml, &mlm);
        s_menu_off = img_alloc((uint32_t)dkImageLayoutGetSize(&ml), (uint32_t)dkImageLayoutGetAlignment(&ml));
        s_menu_stage_cpu = memalign(DK_MEMBLOCK_ALIGNMENT, MENU_STAGE_SZ);
        if (s_menu_off != UINT32_MAX && s_menu_stage_cpu) {
            DkMemBlockMaker smm;
            dkMemBlockMakerDefaults(&smm, s_dev, MENU_STAGE_SZ);
            smm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            smm.storage = s_menu_stage_cpu;
            s_menu_stage_blk = dkMemBlockCreate(&smm);
            if (s_menu_stage_blk) {
                s_menu_stage_gpu = dkMemBlockGetGpuAddr(s_menu_stage_blk);
                dkImageInitialize(&s_menu_img, &ml, s_img_blk, s_menu_off);
                dkImageViewDefaults(&s_menu_view, &s_menu_img);
                s_menu_desc = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
                dkImageDescriptorInitialize(&s_tex_descs[s_menu_desc], &s_menu_view, false, false);
                s_menu_ready = 1;
            }
        }
    }
    {
        const char *pre = nv2a_gl_vsh_prelude();
        const char *fix = nv2a_gl_vsh_fixed();
        size_t flen = strlen(pre) + strlen(fix) + 1;
        char *buf = (char *)malloc(flen);
        snprintf(buf, flen, "%s%s", pre, fix);
        char *dk = to_dk_glsl(buf); free(buf);
        if (nv2a_dk_uam_get_or_compile(0xF1CED004ULL, NV2A_UAM_VERTEX, dk, &dksh, &sz)) {
            upload_shader_dksh(dksh, sz, &s_fixed_vs, NULL); free(dksh);
        }
        free(dk);
    }

    /* Upload 1x1 white texel via first command buffer */
    begin_cmd_if_needed();
    DkGpuAddr wgpu = 0;
    uint32_t *wcpu = (uint32_t *)data_alloc(4, 256, &wgpu);
    if (wcpu) {
        *wcpu = 0xFFFFFFFFu;
        DkCopyBuf src = { wgpu, 0, 0 };
        DkImageRect dst = { 0, 0, 0, 1, 1, 1 };
        dkCmdBufCopyBufferToImage(s_cmdbuf[s_cur_slot], &src, &wv, &dst, 0);
        dkCmdBufBarrier(s_cmdbuf[s_cur_slot], DkBarrier_Full, DkInvalidateFlags_Image);
    }
    /* DIAG: flush init white-texel upload alone to verify GPU queue health */
    {
        DkCmdList icl = dkCmdBufFinishList(s_cmdbuf[s_cur_slot]);
        dkQueueSubmitCommands(s_queue, icl);
        dkQueueWaitIdle(s_queue);
        s_cmd_open = 0;
        char dmsg[160];
        snprintf(dmsg, sizeof dmsg, "after init white-texel: err=%d",
                 (int)dkQueueIsInErrorState(s_queue));
        dk_diag_log(dmsg);
    }

    /* Shader precompile progress image (320x64 RGBA8) */
    {
        DkImageLayoutMaker pm;
        dkImageLayoutMakerDefaults(&pm, s_dev);
        pm.format = DkImageFormat_RGBA8_Unorm;
        pm.dimensions[0] = PROG_W; pm.dimensions[1] = PROG_H;
        DkImageLayout pl;
        dkImageLayoutInitialize(&pl, &pm);
        s_prog_off = img_alloc((uint32_t)dkImageLayoutGetSize(&pl), (uint32_t)dkImageLayoutGetAlignment(&pl));
        if (s_prog_off != UINT32_MAX) {
            dkImageInitialize(&s_prog_img, &pl, s_img_blk, s_prog_off);
            dkImageViewDefaults(&s_prog_view, &s_prog_img);
            s_prog_desc = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
            dkImageDescriptorInitialize(&s_tex_descs[s_prog_desc], &s_prog_view, false, false);
            s_prog_ready = 1;
        }
    }

    /* Precompile known XBE / recorded shaders & preload entire DKSH cache to GPU */
    dk_precompile_shaders();

    hd_async_init();

    s_fps_t0 = armGetSystemTick();
    s_fps_log = (getenv("RECOMP_FPS_LOG") && *getenv("RECOMP_FPS_LOG") == '1');
    s_ready = 1;
    fprintf(stderr, "[nv2a_dk] Deko3D ready (HD textures: %u entries, %u wide rules, async=%d)\n",
            nv2a_hdtex_entry_count(), nv2a_hdtex_wide_count(), s_hd_async_on);
    return 1;
}

/* ── Render Targets ───────────────────────────────────────────────── */
static int rt_get(uint32_t color_va, uint32_t zeta_va, uint32_t w, uint32_t h)
{
    if (w < 16) w = 640;
    if (h < 16) h = 480;
    if (s_rt_scale_y != 1.0f) {
        uint32_t sh = (uint32_t)((float)h * s_rt_scale_y + 0.5f);
        sh = (sh + 1u) & ~1u;
        h = sh;
    }
    if (w > 1920) w = 1920;
    if (h > 1080) h = 1080;

    for (int i = 0; i < DK_MAX_RT; i++) {
        if (s_rts[i].used && s_rts[i].color_va == color_va &&
            s_rts[i].w == w && s_rts[i].h == h)
            return i;
    }
    int slot = -1;
    for (int i = 0; i < DK_MAX_RT; i++) {
        if (!s_rts[i].used) { slot = i; break; }
    }
    if (slot < 0) slot = 0;

    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_RGBA8_Unorm;
    ilm.dimensions[0] = w; ilm.dimensions[1] = h;
    DkImageLayout cl;
    dkImageLayoutInitialize(&cl, &ilm);
    uint32_t c_off = img_alloc((uint32_t)dkImageLayoutGetSize(&cl), (uint32_t)dkImageLayoutGetAlignment(&cl));

    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_Z24S8;
    ilm.dimensions[0] = w; ilm.dimensions[1] = h;
    DkImageLayout dl;
    dkImageLayoutInitialize(&dl, &ilm);
    uint32_t d_off = img_alloc((uint32_t)dkImageLayoutGetSize(&dl), (uint32_t)dkImageLayoutGetAlignment(&dl));

    if (c_off == UINT32_MAX || d_off == UINT32_MAX) return -1;

    RtEntry *r = &s_rts[slot];
    r->used = 1;
    r->has_wide = 0;
    r->color_va = color_va;
    r->zeta_va = zeta_va;
    r->w = w; r->h = h;
    r->color_off = c_off; r->depth_off = d_off;
    dkImageInitialize(&r->color_img, &cl, s_img_blk, c_off);
    dkImageInitialize(&r->depth_img, &dl, s_img_blk, d_off);
    dkImageViewDefaults(&r->color_view, &r->color_img);
    dkImageViewDefaults(&r->depth_view, &r->depth_img);
    r->desc_idx = s_next_tex_desc < DK_MAX_TEX_DESC ? s_next_tex_desc++ : 0;
    dkImageDescriptorInitialize(&s_tex_descs[r->desc_idx], &r->color_view, false, false);
    return slot;
}

static void bind_rt(int idx)
{
    if (idx < 0 || idx == s_cur_rt) return;
    s_diag_rt_switches++;
    RtEntry *r = &s_rts[idx];
    const DkImageView *cv = &r->color_view;
    dkCmdBufBindRenderTargets(s_cmdbuf[s_cur_slot], &cv, 1, &r->depth_view);
    DkViewport vp = { 0.0f, 0.0f, (float)r->w, (float)r->h, 0.0f, 1.0f };
    dkCmdBufSetViewports(s_cmdbuf[s_cur_slot], 0, &vp, 1);
    DkScissor sc = { 0, 0, r->w, r->h };
    dkCmdBufSetScissors(s_cmdbuf[s_cur_slot], 0, &sc, 1);
    s_cur_rt = idx;
    s_last_rt = idx;
}

/* ── Async HD Texture & Wide Slab Loader (Core 2 background worker) ─ */
#define HD_Q_CAP  512u
#define HD_Q_MASK (HD_Q_CAP - 1u)
enum { HD_JOB_WIDE = 1, HD_JOB_TEX = 2 };

typedef struct {
    uint8_t     kind;
    const char *path;
    int         slot;
    uint32_t    va, pal_va, color, w, h, pitch, content_hash;
    uint32_t    img_epoch;
} HdAsyncReq;

typedef struct {
    HdAsyncReq     req;
    Nv2aHdTexImage img;
    int            ok;
} HdAsyncDone;

static int         s_hd_in_drain = 0;
static Thread      s_hd_thread;
static Mutex       s_hd_mtx;
static CondVar     s_hd_cv;
static HdAsyncReq  s_hd_req_q[HD_Q_CAP];
static uint32_t    s_hd_req_head = 0, s_hd_req_tail = 0;
static HdAsyncDone s_hd_done_q[HD_Q_CAP];
static uint32_t    s_hd_done_head = 0, s_hd_done_tail = 0;
static uint32_t    s_diag_async_up_cnt = 0;
static uint64_t    s_diag_async_up_ticks = 0;

static inline DkImageFormat hd_to_dkfmt(Nv2aHdTexFormat fmt)
{
    switch (fmt) {
    case NV2A_HDTEX_FMT_BC1: return DkImageFormat_RGBA_BC1;
    case NV2A_HDTEX_FMT_BC2: return DkImageFormat_RGBA_BC2;
    case NV2A_HDTEX_FMT_BC3: return DkImageFormat_RGBA_BC3;
    default:                 return DkImageFormat_RGBA8_Unorm;
    }
}

static void upload_hd_mips(DkCmdBuf cb, DkImage *img, DkImageFormat dkfmt,
                           uint32_t up_w, uint32_t up_h, uint32_t up_mips,
                           DkGpuAddr stg_gpu)
{
    if (up_mips == 1u) {
        DkImageView iv;
        dkImageViewDefaults(&iv, img);
        DkCopyBuf src = { stg_gpu, 0, 0 };
        DkImageRect dst = { 0, 0, 0, up_w, up_h, 1 };
        dkCmdBufCopyBufferToImage(cb, &src, &iv, &dst, 0);
    } else {
        uint32_t block_bytes = (dkfmt == DkImageFormat_RGBA_BC1) ? 8u : 16u;
        uint32_t mw = up_w, mh = up_h;
        size_t moff = 0;
        for (uint32_t m = 0; m < up_mips; m++) {
            DkImageView mv;
            dkImageViewDefaults(&mv, img);
            mv.mipLevelOffset = m; mv.mipLevelCount = 1;
            uint32_t bw = (mw + 3u) / 4u, bh = (mh + 3u) / 4u;
            DkCopyBuf src = { stg_gpu + moff, 0, 0 };
            DkImageRect dst = { 0, 0, 0, mw, mh, 1 };
            dkCmdBufCopyBufferToImage(cb, &src, &mv, &dst, 0);
            moff += (size_t)bw * bh * block_bytes;
            if (mw > 1u) mw >>= 1;
            if (mh > 1u) mh >>= 1;
        }
    }
}

static volatile int s_hd_stop = 0;

static void hd_worker_fn(void *arg)
{
    (void)arg;
    for (;;) {
        HdAsyncReq req;
        mutexLock(&s_hd_mtx);
        while (s_hd_req_head == s_hd_req_tail && !s_hd_stop)
            condvarWait(&s_hd_cv, &s_hd_mtx);
        if (s_hd_stop) {
            mutexUnlock(&s_hd_mtx);
            break;
        }
        req = s_hd_req_q[s_hd_req_head & HD_Q_MASK];
        s_hd_req_head++;
        mutexUnlock(&s_hd_mtx);

        Nv2aHdTexImage img = {0};
        int ok = 0;
        if (!s_hd_stop && req.img_epoch == __atomic_load_n(&s_img_epoch, __ATOMIC_RELAXED))
            ok = nv2a_hdtex_load_path(req.path, &img);

        for (;;) {
            mutexLock(&s_hd_mtx);
            if (s_hd_stop) {
                mutexUnlock(&s_hd_mtx);
                if (ok) nv2a_hdtex_free_image(&img);
                return;
            }
            if ((uint32_t)(s_hd_done_tail - s_hd_done_head) < HD_Q_CAP) {
                HdAsyncDone *d = &s_hd_done_q[s_hd_done_tail & HD_Q_MASK];
                d->req = req;
                d->img = img;
                d->ok  = ok;
                s_hd_done_tail++;
                mutexUnlock(&s_hd_mtx);
                break;
            }
            mutexUnlock(&s_hd_mtx);
            svcSleepThread(1000000ULL);
        }
    }
}

static void hd_async_init(void)
{
    const char *sync_env = getenv("RECOMP_TEXTURE_SYNC");
    if (!nv2a_hdtex_enabled() || (sync_env && *sync_env == '1')) {
        s_hd_async_on = 0;
        return;
    }
    s_hd_stop = 0;
    s_hd_req_head = s_hd_req_tail = 0;
    s_hd_done_head = s_hd_done_tail = 0;
    mutexInit(&s_hd_mtx);
    condvarInit(&s_hd_cv);
    Result rc = threadCreate(&s_hd_thread, hd_worker_fn, NULL, NULL, 0x20000, 0x34, 2);
    if (R_FAILED(rc))
        rc = threadCreate(&s_hd_thread, hd_worker_fn, NULL, NULL, 0x20000, 0x34, -2);
    if (R_SUCCEEDED(rc) && R_SUCCEEDED(threadStart(&s_hd_thread))) {
        s_hd_async_on = 1;
        fprintf(stderr, "[nv2a_dk] async HD texture worker started (prio 0x34)\n");
    } else {
        s_hd_async_on = 0;
        fprintf(stderr, "[nv2a_dk] async HD texture worker start failed (0x%X); using sync\n", rc);
    }
}

static void hd_async_shutdown(void)
{
    if (!s_hd_async_on)
        return;
    s_hd_async_on = 0;
    mutexLock(&s_hd_mtx);
    s_hd_stop = 1;
    condvarWakeAll(&s_hd_cv);
    mutexUnlock(&s_hd_mtx);
    threadWaitForExit(&s_hd_thread);
    threadClose(&s_hd_thread);
    while (s_hd_done_head != s_hd_done_tail) {
        HdAsyncDone *d = &s_hd_done_q[s_hd_done_head & HD_Q_MASK];
        if (d->ok) nv2a_hdtex_free_image(&d->img);
        s_hd_done_head++;
    }
    s_hd_req_head = s_hd_req_tail = 0;
    s_hd_done_head = s_hd_done_tail = 0;
}

static int hd_async_enqueue(const HdAsyncReq *req)
{
    if (!s_hd_async_on) return 0;
    mutexLock(&s_hd_mtx);
    if ((uint32_t)(s_hd_req_tail - s_hd_req_head) >= HD_Q_CAP) {
        mutexUnlock(&s_hd_mtx);
        return 0;
    }
    s_hd_req_q[s_hd_req_tail & HD_Q_MASK] = *req;
    s_hd_req_tail++;
    condvarWakeOne(&s_hd_cv);
    mutexUnlock(&s_hd_mtx);
    return 1;
}

static void dk_drain_async_hd(void)
{
    if (!s_hd_async_on || s_hd_in_drain || !s_cmd_open)
        return;
    s_hd_in_drain = 1;
    uint64_t _dr0 = armGetSystemTick();
    const size_t MAX_UPLOAD_PER_FRAME = 12u * 1024u * 1024u;
    size_t uploaded_bytes = 0;
    uint32_t uploaded_cnt = 0;
    DkCmdBuf cb = s_cmdbuf[s_cur_slot];

    for (;;) {
        if (uploaded_cnt > 0 && uploaded_bytes >= MAX_UPLOAD_PER_FRAME)
            break;
        HdAsyncDone done;
        mutexLock(&s_hd_mtx);
        if (s_hd_done_head == s_hd_done_tail) {
            mutexUnlock(&s_hd_mtx);
            break;
        }
        done = s_hd_done_q[s_hd_done_head & HD_Q_MASK];
        s_hd_done_head++;
        mutexUnlock(&s_hd_mtx);

        if (done.req.img_epoch != s_img_epoch) {
            nv2a_hdtex_free_image(&done.img);
            continue;
        }

        if (done.req.kind == HD_JOB_WIDE) {
            int slot = done.req.slot;
            if (slot < 0 || slot >= DK_MAX_WIDE_CACHE ||
                !s_wide_cache[slot].used || s_wide_cache[slot].path != done.req.path ||
                s_wide_cache[slot].state != WIDE_LOADING) {
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            WideTexEntry *wt = &s_wide_cache[slot];
            if (!done.ok || !done.img.data || !done.img.data_size) {
                wt->state = WIDE_FAILED;
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            DkImageFormat dkfmt = hd_to_dkfmt(done.img.format);
            uint32_t up_w = done.img.width, up_h = done.img.height, up_mips = done.img.mip_count;
            uint32_t up_sz = (uint32_t)done.img.data_size;
            DkGpuAddr stg_gpu = 0;
            void *stg_cpu = data_alloc_tex(up_sz, 256, &stg_gpu);
            cb = s_cmdbuf[s_cur_slot];
            if (!stg_cpu) {
                wt->state = WIDE_FAILED;
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            memcpy(stg_cpu, done.img.data, up_sz);
            nv2a_hdtex_free_image(&done.img);

            DkImageLayoutMaker ilm;
            dkImageLayoutMakerDefaults(&ilm, s_dev);
            ilm.format = dkfmt;
            ilm.dimensions[0] = up_w; ilm.dimensions[1] = up_h;
            ilm.mipLevels = up_mips;
            DkImageLayout il;
            dkImageLayoutInitialize(&il, &ilm);
            uint32_t img_sz = (uint32_t)dkImageLayoutGetSize(&il);
            uint32_t off = img_alloc(img_sz, (uint32_t)dkImageLayoutGetAlignment(&il));
            if (off == UINT32_MAX || done.req.img_epoch != s_img_epoch || s_next_tex_desc >= DK_MAX_TEX_DESC) {
                s_diag_tex_fail++;
                if (done.req.img_epoch == s_img_epoch) wt->state = WIDE_FAILED;
                continue;
            }
            wt->w = up_w; wt->h = up_h;
            wt->desc_idx = s_next_tex_desc++;
            dkImageInitialize(&wt->img, &il, s_img_blk, off);
            DkImageView iv;
            dkImageViewDefaults(&iv, &wt->img);
            dkImageDescriptorInitialize(&s_tex_descs[wt->desc_idx], &iv, false, false);
            upload_hd_mips(cb, &wt->img, dkfmt, up_w, up_h, up_mips, stg_gpu);
            wt->state = WIDE_READY;
            s_diag_tex_uploads++;
            uploaded_bytes += up_sz;
            uploaded_cnt++;
        } else if (done.req.kind == HD_JOB_TEX) {
            int slot = done.req.slot;
            if (slot < 0 || slot >= DK_MAX_TEX) {
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            TexEntry *t = &s_tex_cache[slot];
            if (!t->used || !t->hd_pending || t->is_hd ||
                t->va != done.req.va || t->pal_va != done.req.pal_va ||
                t->color != done.req.color || t->w != done.req.w ||
                t->h != done.req.h || t->pitch != done.req.pitch ||
                t->content_hash != done.req.content_hash) {
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            if (!done.ok || !done.img.data || !done.img.data_size) {
                t->hd_pending = 0;
                nv2a_hdtex_note_miss();
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            DkImageFormat dkfmt = hd_to_dkfmt(done.img.format);
            uint32_t up_w = done.img.width, up_h = done.img.height, up_mips = done.img.mip_count;
            uint32_t up_sz = (uint32_t)done.img.data_size;
            DkGpuAddr stg_gpu = 0;
            void *stg_cpu = data_alloc_tex(up_sz, 256, &stg_gpu);
            cb = s_cmdbuf[s_cur_slot];
            if (!stg_cpu) {
                t->hd_pending = 0;
                nv2a_hdtex_free_image(&done.img);
                continue;
            }
            memcpy(stg_cpu, done.img.data, up_sz);
            nv2a_hdtex_free_image(&done.img);

            DkImageLayoutMaker ilm;
            dkImageLayoutMakerDefaults(&ilm, s_dev);
            ilm.format = dkfmt;
            ilm.dimensions[0] = up_w; ilm.dimensions[1] = up_h;
            ilm.mipLevels = up_mips;
            DkImageLayout il;
            dkImageLayoutInitialize(&il, &ilm);
            uint32_t img_sz = (uint32_t)dkImageLayoutGetSize(&il);
            uint32_t off = img_alloc(img_sz, (uint32_t)dkImageLayoutGetAlignment(&il));
            if (off == UINT32_MAX || done.req.img_epoch != s_img_epoch || s_next_tex_desc >= DK_MAX_TEX_DESC) {
                s_diag_tex_fail++;
                if (done.req.img_epoch == s_img_epoch) t->hd_pending = 0;
                continue;
            }
            /* Allocate a FRESH descriptor index so in-flight GPU frames N-1/N-2
             * safely keep reading the untouched original Xbox texture descriptor. */
            uint32_t new_desc = s_next_tex_desc++;
            dkImageInitialize(&t->img, &il, s_img_blk, off);
            DkImageView iv;
            dkImageViewDefaults(&iv, &t->img);
            dkImageDescriptorInitialize(&s_tex_descs[new_desc], &iv, false, false);
            upload_hd_mips(cb, &t->img, dkfmt, up_w, up_h, up_mips, stg_gpu);
            t->desc_idx = new_desc;
            t->up_w = up_w; t->up_h = up_h; t->up_mips = up_mips; t->dkfmt = (uint32_t)dkfmt;
            t->pool_off = off; t->pool_sz = img_sz;
            t->is_hd = 1;
            t->hd_pending = 0;
            nv2a_hdtex_note_hit(done.req.path);
            {
                static uint32_t s_hd_hit_logs = 0;
                if (s_hd_hit_logs < 8) {
                    s_hd_hit_logs++;
                    fprintf(stderr, "[nv2a_dk][HDTEX] ASYNC HIT #%u c=%02X %ux%u -> %ux%u mips=%u fmt=%u\n",
                            s_hd_hit_logs, t->color, t->w, t->h, up_w, up_h, up_mips, (unsigned)dkfmt);
                }
            }
            s_diag_tex_uploads++;
            uploaded_bytes += up_sz;
            uploaded_cnt++;
        }
    }

    if (uploaded_cnt > 0) {
        dkCmdBufBarrier(cb, DkBarrier_Full,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
        s_diag_async_up_cnt += uploaded_cnt;
        s_diag_async_up_ticks += (armGetSystemTick() - _dr0);
    }
    s_hd_in_drain = 0;
}

static inline uint32_t wide_ht_hash(const char *path)
{
    uintptr_t p = (uintptr_t)path;
    uint32_t h = (uint32_t)(p ^ (p >> 16) ^ (p >> 32));
    h ^= h >> 16; h *= 0x85ebca6bu; h ^= h >> 13;
    return h & (DK_WIDE_HT_SZ - 1u);
}

static int wide_ht_find(const char *path)
{
    uint32_t idx = wide_ht_hash(path);
    for (uint32_t step = 0; step < DK_WIDE_HT_SZ; step++) {
        int16_t slot = s_wide_ht[(idx + step) & (DK_WIDE_HT_SZ - 1u)];
        if (slot < 0)
            return -1;
        WideTexEntry *wt = &s_wide_cache[slot];
        if (wt->used && (wt->path == path || (wt->path && strcmp(wt->path, path) == 0)))
            return (int)slot;
    }
    return -1;
}

static void wide_ht_insert(int slot)
{
    uint32_t idx = wide_ht_hash(s_wide_cache[slot].path);
    for (uint32_t step = 0; step < DK_WIDE_HT_SZ; step++) {
        uint32_t pos = (idx + step) & (DK_WIDE_HT_SZ - 1u);
        if (s_wide_ht[pos] < 0) {
            s_wide_ht[pos] = (int16_t)slot;
            return;
        }
    }
}

/* Upload a [wide] side/inner slab DDS/PNG into the Deko3D image pool (O(1) cached by path). */
static uint32_t wide_slab_get(const char *path)
{
    if (!path || !*path)
        return 0;
    int existing = wide_ht_find(path);
    if (existing >= 0) {
        WideTexEntry *wt = &s_wide_cache[existing];
        return (wt->state == WIDE_READY) ? wt->desc_idx : 0u;
    }
    int slot = -1;
    for (int i = 0; i < DK_MAX_WIDE_CACHE; i++) {
        if (!s_wide_cache[i].used) { slot = i; break; }
    }
    if (slot < 0)
        return 0;

    if (s_hd_async_on) {
        WideTexEntry *wt = &s_wide_cache[slot];
        wt->used = 1;
        wt->state = WIDE_LOADING;
        wt->path = path;
        wt->desc_idx = 0;
        wide_ht_insert(slot);
        HdAsyncReq req = {0};
        req.kind = HD_JOB_WIDE;
        req.path = path;
        req.slot = slot;
        req.img_epoch = s_img_epoch;
        if (!hd_async_enqueue(&req)) {
            wt->state = WIDE_EMPTY;
            wt->used = 0;
        }
        return 0;
    }

    Nv2aHdTexImage hd = {0};
    uint64_t _sl0 = armGetSystemTick();
    if (!nv2a_hdtex_load_path(path, &hd))
        return 0;
    s_diag_tex_uploads++;
    double _sl_ms = (double)(armGetSystemTick() - _sl0) / 19200.0;
    if (_sl_ms > 10.0) {
        fprintf(stderr, "[nv2a_dk][SLAB] %.2fms %ux%u fmt=%u %s\n",
                _sl_ms, hd.width, hd.height, (unsigned)hd.format, path);
    }

    DkImageFormat dkfmt = hd_to_dkfmt(hd.format);
    uint32_t up_w = hd.width, up_h = hd.height, up_mips = hd.mip_count;
    uint32_t up_sz = (uint32_t)hd.data_size;

    DkGpuAddr stg_gpu = 0;
    void *stg_cpu = data_alloc_tex(up_sz, 256, &stg_gpu);
    if (!stg_cpu) {
        nv2a_hdtex_free_image(&hd);
        return 0;
    }
    memcpy(stg_cpu, hd.data, up_sz);
    nv2a_hdtex_free_image(&hd);

    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.format = dkfmt;
    ilm.dimensions[0] = up_w; ilm.dimensions[1] = up_h;
    ilm.mipLevels = up_mips;
    DkImageLayout il;
    dkImageLayoutInitialize(&il, &ilm);
    uint32_t img_sz = (uint32_t)dkImageLayoutGetSize(&il);
    uint32_t off = img_alloc(img_sz, (uint32_t)dkImageLayoutGetAlignment(&il));
    if (off == UINT32_MAX) {
        s_diag_tex_fail++;
        return 0;
    }
    WideTexEntry *wt = &s_wide_cache[slot];
    wt->used = 1;
    wt->state = WIDE_READY;
    wt->path = path;
    wt->w = up_w;
    wt->h = up_h;
    wt->desc_idx = (s_next_tex_desc < DK_MAX_TEX_DESC) ? s_next_tex_desc++ : 0;
    dkImageInitialize(&wt->img, &il, s_img_blk, off);
    wide_ht_insert(slot);

    DkImageView iv;
    dkImageViewDefaults(&iv, &wt->img);
    dkImageDescriptorInitialize(&s_tex_descs[wt->desc_idx], &iv, false, false);
    upload_hd_mips(s_cmdbuf[s_cur_slot], &wt->img, dkfmt, up_w, up_h, up_mips, stg_gpu);
    dkCmdBufBarrier(s_cmdbuf[s_cur_slot], DkBarrier_Full,
                    DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
    return wt->desc_idx;
}

/* ── Texture Upload (Original + XRTEX01 HD Replacement) ───────────── */
static uint32_t tex_get(uint32_t va, uint32_t pal_va, uint32_t pal_reg,
                        uint32_t color, uint32_t w, uint32_t h, uint32_t pitch,
                        TexEntry **out_entry)
{
    if (out_entry) *out_entry = NULL;
    if (!va || !w || !h || w > 4096 || h > 4096)
        return 0;

    int reuse_slot = tex_ht_find(va, pal_va, color, w, h, pitch);
    if (reuse_slot >= 0) {
        TexEntry *t = &s_tex_cache[reuse_slot];
        if (t->last_frame == s_frame) {
            s_diag_tex_hits++;
            if (out_entry) *out_entry = t;
            return t->desc_idx;
        }
    }

    uint32_t bytes = tex_bytes(color, w, h, pitch);
    uint32_t qhash = quick_tex_hash(va, bytes);
    if (color == 0x0B && pal_va && (pal_reg & ~0x3Fu)) {
        uint32_t pal_entries = 256u >> ((pal_reg >> 2) & 3);
        qhash ^= quick_tex_hash(pal_va, pal_entries * 4u) * 2654435761u;
    }

    int skip_hd_hash = 0;
    if (reuse_slot >= 0) {
        TexEntry *t = &s_tex_cache[reuse_slot];
        if (t->content_hash == qhash) {
            t->last_frame = s_frame;
            s_diag_tex_hits++;
            if (out_entry) *out_entry = t;
            return t->desc_idx;
        }
        /* Content changed in-place at the same VA/format/dims: detect streaming
         * textures (e.g. .mad video frames) to skip SHA-256 while still hashing
         * recycled VAs on menu/screen transitions (>30 frames apart). */
        t->hd_pending = 0;
        if (s_frame >= t->last_upload_frame && (s_frame - t->last_upload_frame) <= 16u &&
            !t->is_hd && !t->wide) {
            if (t->dyn_streak < 255u) t->dyn_streak++;
            if (t->dyn_streak >= 2u) t->is_streaming = 1u;
        } else if (s_frame > t->last_upload_frame + 30u) {
            t->dyn_streak = 0u;
            t->is_streaming = 0u;
        }
        skip_hd_hash = (int)t->is_streaming;
    }

    int slot = reuse_slot;
    if (slot < 0) {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < DK_MAX_TEX; i++) {
            if (!s_tex_cache[i].used) { slot = i; break; }
            if (s_tex_cache[i].last_frame < oldest) { oldest = s_tex_cache[i].last_frame; slot = i; }
        }
    }
    if (slot < 0) return 0;

    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    DkImageFormat dkfmt = DkImageFormat_RGBA8_Unorm;
    uint32_t up_w = w, up_h = h, up_mips = 1;
    const void *up_ptr = NULL;
    uint32_t up_sz = 0;
    void *tmp_buf = NULL;
    Nv2aHdTexImage hd = {0};
    const Nv2aHdWideInfo *wide_info = NULL;
    const char *defer_hd_path = NULL;
    int is_hd = 0;

    /* Check HD Story portrait cache (384x384 / 96x96) for paletted portraits. */
    if (color == 0x0B && pal_va && (w == 128u || w == 32u) && w == h && (pal_reg & ~0x3Fu)) {
        uint32_t pal_entries = 256u >> ((pal_reg >> 2) & 3);
        if (pal_entries == 256u) {
            uint32_t hw = w * PORT_SCALE;
            uint8_t *pbuf = (uint8_t *)malloc((size_t)hw * hw * 4u);
            if (pbuf) {
                uint8_t lin_idx[128u * 128u];
                swizzle_tables(w, h);
                const uint8_t *src_idx = mem + va;
                for (uint32_t y = 0; y < h; y++) {
                    uint32_t r = s_swz_row[y];
                    for (uint32_t x = 0; x < w; x++)
                        lin_idx[y * w + x] = src_idx[s_swz_col[x] | r];
                }
                if (defjam_portrait_lookup(w, lin_idx, mem + pal_va, pbuf)) {
                    is_hd = 1;
                    up_w = hw; up_h = hw; up_mips = 1;
                    dkfmt = DkImageFormat_RGBA8_Unorm;
                    tmp_buf = pbuf;
                    up_ptr = pbuf;
                    up_sz = hw * hw * 4u;
                } else {
                    free(pbuf);
                }
            }
        }
    }

    /* Check XRTEX01 HD texture override & [wide] metadata first! */
    if (!is_hd && !skip_hd_hash && nv2a_hdtex_enabled()) {
        uint8_t sha[32];
        uint32_t pal_entries = (color == 0x0B) ? (256u >> ((pal_reg >> 2) & 3)) : 0;
        const uint8_t *pal_ptr = (color == 0x0B && pal_va) ? (mem + pal_va) : NULL;
        uint32_t bpp = 4u;
        switch (color) {
        case 0x00: case 0x01: case 0x0B: case 0x19: bpp = 1u; break;
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x1A: bpp = 2u; break;
        default: bpp = 4u; break;
        }
        uint32_t row_bytes = w * bpp;
        if (pitch && color != 0x0C && color != 0x0E && color != 0x0F && pitch > row_bytes) {
            nv2a_hdtex_hash_strided(color, w, h, pal_entries, w,
                                    mem + va, row_bytes, pitch,
                                    pal_ptr, pal_entries * 4u, sha);
        } else {
            nv2a_hdtex_hash(color, w, h, pal_entries, w,
                            mem + va, bytes, pal_ptr, pal_entries * 4u, sha);
        }
        wide_info = nv2a_hdtex_get_wide(sha);
        if (wide_info && wide_info->slab_count > 0 && s_hd_async_on) {
            for (uint32_t si = 0; si < wide_info->slab_count; si++)
                wide_slab_get(wide_info->slabs[si].path);
        }
        const char *hd_path = nv2a_hdtex_find_path(sha);
        if (hd_path) {
            if (s_hd_async_on) {
                defer_hd_path = hd_path;
            } else if (nv2a_hdtex_load(sha, &hd)) {
                static uint32_t s_hd_hit_logs = 0;
                if (s_hd_hit_logs < 8) {
                    s_hd_hit_logs++;
                    fprintf(stderr, "[nv2a_dk][HDTEX] HIT #%u c=%02X %ux%u -> %ux%u mips=%u fmt=%d\n",
                            s_hd_hit_logs, color, w, h, hd.width, hd.height, hd.mip_count, (int)hd.format);
                }
                is_hd = 1;
                up_w = hd.width; up_h = hd.height; up_mips = hd.mip_count;
                up_ptr = hd.data; up_sz = (uint32_t)hd.data_size;
                dkfmt = hd_to_dkfmt(hd.format);
            }
        } else {
            nv2a_hdtex_note_miss();
        }
    }

    if (!is_hd) {
        if (color == 0x0C && (w != h || w <= 64u || h <= 64u)) {
            /* Decode DXT1/BC1 small/non-square textures on CPU -> RGBA8_Unorm */
            uint32_t *out = (uint32_t *)malloc((size_t)w * h * 4u);
            if (!out) return 0;
            const uint8_t *src = mem + va;
            uint32_t bbw = (w + 3u) / 4u, bbh = (h + 3u) / 4u;
            for (uint32_t by = 0; by < bbh; by++) {
                for (uint32_t bx = 0; bx < bbw; bx++) {
                    const uint8_t *blk = src + (by * bbw + bx) * 8u;
                    uint16_t c0 = (uint16_t)(blk[0] | (blk[1] << 8));
                    uint16_t c1 = (uint16_t)(blk[2] | (blk[3] << 8));
                    uint32_t r0 = ((c0 >> 11) & 31u) * 255u / 31u;
                    uint32_t g0 = ((c0 >> 5) & 63u) * 255u / 63u;
                    uint32_t b0 = (c0 & 31u) * 255u / 31u;
                    uint32_t r1 = ((c1 >> 11) & 31u) * 255u / 31u;
                    uint32_t g1 = ((c1 >> 5) & 63u) * 255u / 63u;
                    uint32_t b1 = (c1 & 31u) * 255u / 31u;
                    uint32_t pal[4];
                    pal[0] = r0 | (g0 << 8) | (b0 << 16) | 0xFF000000u;
                    pal[1] = r1 | (g1 << 8) | (b1 << 16) | 0xFF000000u;
                    if (c0 > c1) {
                        pal[2] = ((2u * r0 + r1) / 3u) | (((2u * g0 + g1) / 3u) << 8) | (((2u * b0 + b1) / 3u) << 16) | 0xFF000000u;
                        pal[3] = ((r0 + 2u * r1) / 3u) | (((g0 + 2u * g1) / 3u) << 8) | (((b0 + 2u * b1) / 3u) << 16) | 0xFF000000u;
                    } else {
                        pal[2] = ((r0 + r1) / 2u) | (((g0 + g1) / 2u) << 8) | (((b0 + b1) / 2u) << 16) | 0xFF000000u;
                        pal[3] = 0u;
                    }
                    for (uint32_t py = 0; py < 4u && by * 4u + py < h; py++) {
                        uint8_t ir = blk[4u + py];
                        uint32_t *dst = out + (size_t)(by * 4u + py) * w + bx * 4u;
                        for (uint32_t px = 0; px < 4u && bx * 4u + px < w; px++) {
                            dst[px] = pal[(ir >> (px * 2u)) & 3u];
                        }
                    }
                }
            }
            tmp_buf = out;
            dkfmt = DkImageFormat_RGBA8_Unorm;
            up_ptr = tmp_buf;
            up_sz = w * h * 4u;
        } else if ((color == 0x0E || color == 0x0F) && (w != h || w <= 64u || h <= 64u)) {
            /* Decode DXT3/BC2 and DXT5/BC3 small/non-square textures on CPU -> RGBA8_Unorm */
            uint32_t *out = (uint32_t *)malloc((size_t)w * h * 4u);
            if (!out) return 0;
            const uint8_t *src = mem + va;
            uint32_t bbw = (w + 3u) / 4u, bbh = (h + 3u) / 4u;
            for (uint32_t by = 0; by < bbh; by++) {
                for (uint32_t bx = 0; bx < bbw; bx++) {
                    const uint8_t *blk = src + (by * bbw + bx) * 16u;
                    uint8_t alphas[8];
                    if (color == 0x0F) {
                        uint8_t a0 = blk[0], a1 = blk[1];
                        alphas[0] = a0; alphas[1] = a1;
                        if (a0 > a1) {
                            for (int k = 1; k <= 6; k++)
                                alphas[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
                        } else {
                            for (int k = 1; k <= 4; k++)
                                alphas[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5);
                            alphas[6] = 0;
                            alphas[7] = 255;
                        }
                    }
                    uint64_t abits = 0;
                    if (color == 0x0F) {
                        for (int k = 0; k < 6; k++) abits |= ((uint64_t)blk[2 + k]) << (k * 8);
                    }
                    uint16_t c0 = (uint16_t)(blk[8] | (blk[9] << 8));
                    uint16_t c1 = (uint16_t)(blk[10] | (blk[11] << 8));
                    uint32_t r0 = ((c0 >> 11) & 31u) * 255u / 31u;
                    uint32_t g0 = ((c0 >> 5) & 63u) * 255u / 63u;
                    uint32_t b0 = (c0 & 31u) * 255u / 31u;
                    uint32_t r1 = ((c1 >> 11) & 31u) * 255u / 31u;
                    uint32_t g1 = ((c1 >> 5) & 63u) * 255u / 63u;
                    uint32_t b1 = (c1 & 31u) * 255u / 31u;
                    uint32_t pal[4];
                    pal[0] = r0 | (g0 << 8) | (b0 << 16);
                    pal[1] = r1 | (g1 << 8) | (b1 << 16);
                    pal[2] = ((2u * r0 + r1) / 3u) | (((2u * g0 + g1) / 3u) << 8) | (((2u * b0 + b1) / 3u) << 16);
                    pal[3] = ((r0 + 2u * r1) / 3u) | (((g0 + 2u * g1) / 3u) << 8) | (((b0 + 2u * b1) / 3u) << 16);
                    for (uint32_t py = 0; py < 4u && by * 4u + py < h; py++) {
                        uint16_t ar = (uint16_t)(blk[py * 2u] | (blk[py * 2u + 1u] << 8));
                        uint8_t ir = blk[12u + py];
                        uint32_t *dst = out + (size_t)(by * 4u + py) * w + bx * 4u;
                        for (uint32_t px = 0; px < 4u && bx * 4u + px < w; px++) {
                            uint32_t a8;
                            if (color == 0x0F) {
                                uint32_t ai = (uint32_t)((abits >> ((py * 4u + px) * 3u)) & 7u);
                                a8 = alphas[ai];
                            } else {
                                uint32_t a4 = (ar >> (px * 4u)) & 0xFu;
                                a8 = a4 | (a4 << 4);
                            }
                            dst[px] = pal[(ir >> (px * 2u)) & 3u] | (a8 << 24);
                        }
                    }
                }
            }
            tmp_buf = out;
            dkfmt = DkImageFormat_RGBA8_Unorm;
            up_ptr = tmp_buf;
            up_sz = w * h * 4u;
        } else if (color == 0x0C || color == 0x0E || color == 0x0F) {
            dkfmt = (color == 0x0C) ? DkImageFormat_RGBA_BC1 :
                    (color == 0x0E) ? DkImageFormat_RGBA_BC2 : DkImageFormat_RGBA_BC3;
            up_ptr = mem + va;
            up_sz = bytes;
        } else if (color == 0x0B && pal_va && (pal_reg & ~0x3Fu)) {
            uint32_t entries = 256u >> ((pal_reg >> 2) & 3);
            uint32_t pal[256];
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = 0;
                if (i < entries) memcpy(&c, mem + pal_va + i * 4, 4);
                /* BGRA -> RGBA */
                pal[i] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
            }
            if (entries < 256)
                for (uint32_t i = entries; i < 256; i++) pal[i] = pal[0];
            tmp_buf = malloc((size_t)w * h * 4);
            if (!tmp_buf) return 0;
            swizzle_tables(w, h);
            const uint8_t *idx = mem + va;
            uint32_t *out = (uint32_t *)tmp_buf;
            for (uint32_t y = 0; y < h; y++) {
                uint32_t *row = out + (size_t)y * w, r = s_swz_row[y];
                for (uint32_t x = 0; x < w; x++) row[x] = pal[idx[s_swz_col[x] | r]];
            }
            up_ptr = tmp_buf; up_sz = w * h * 4;
        } else if (color == 0x06 || color == 0x07) {
            tmp_buf = malloc((size_t)w * h * 4);
            if (!tmp_buf) return 0;
            swizzle_tables(w, h);
            const uint32_t *src = (const uint32_t *)(mem + va);
            uint32_t *out = (uint32_t *)tmp_buf;
            uint32_t fill = (color == 0x07) ? 0xFF000000u : 0u;
            for (uint32_t y = 0; y < h; y++) {
                uint32_t *row = out + (size_t)y * w, r = s_swz_row[y];
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = src[s_swz_col[x] | r] | fill;
                    row[x] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
                }
            }
            up_ptr = tmp_buf; up_sz = w * h * 4;
        } else {
            Nv2aTexture nt = { va, w, h, pitch, color, 1, 1 };
            tmp_buf = malloc((size_t)w * h * 4);
            if (!tmp_buf) return 0;
            if (!nv2a_backend_decode_texture(&nt, (uint32_t *)tmp_buf)) {
                static uint32_t s_fail_fmts[8];
                static int s_fail_n = 0;
                int seen = 0;
                for (int k = 0; k < s_fail_n; k++) if (s_fail_fmts[k] == color) { seen = 1; break; }
                if (!seen && s_fail_n < 8) {
                    s_fail_fmts[s_fail_n++] = color;
                    fprintf(stderr, "[nv2a_dk][TEX-FAIL] va=%08X c=%02X %ux%u pitch=%u pal=%08X pr=%08X\n",
                            va, color, w, h, pitch, pal_va, pal_reg);
                }
                free(tmp_buf);
                return 0;
            }
            uint32_t *out = (uint32_t *)tmp_buf;
            for (uint32_t i = 0; i < w * h; i++) {
                uint32_t c = out[i];
                out[i] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
            }
            up_ptr = tmp_buf; up_sz = w * h * 4;
        }
    }

    /* Vertically replicate short RGBA8 textures (e.g. 256x8, 128x8 -> 256x64, 128x64)
     * to match the working 64-row block-linear layout and avoid 16px GOB-width gaps. */
    if (!is_hd && dkfmt == DkImageFormat_RGBA8_Unorm && up_mips == 1 && up_ptr &&
        up_h <= 16u && (64u % up_h) == 0u) {
        uint32_t scale = 64u / up_h;
        uint32_t row_bytes = up_w * 4u;
        uint32_t new_sz = row_bytes * 64u;
        uint8_t *rep = (uint8_t *)malloc(new_sz);
        if (rep) {
            const uint8_t *src = (const uint8_t *)up_ptr;
            for (uint32_t y = 0; y < up_h; y++) {
                const uint8_t *srow = src + (size_t)y * row_bytes;
                for (uint32_t sy = 0; sy < scale; sy++) {
                    memcpy(rep + (size_t)(y * scale + sy) * row_bytes, srow, row_bytes);
                }
            }
            free(tmp_buf);
            tmp_buf = rep;
            up_ptr = rep;
            up_h = 64u;
            up_sz = new_sz;
        }
    }

    /* Generate alpha-weighted box mipmaps for static original RGBA8 textures
     * (fixes UI/text aliasing). Skip for dynamic/streaming textures updated
     * in-place (reuse_slot >= 0, e.g. .mad video frames) or repeatedly
     * re-uploaded at the same VA with changing content (e.g. c=06 256x256
     * va=80E68800 which otherwise spends ~8 ms/upload on CPU mipmaps). */
    int is_dynamic_va = 0;
    if (reuse_slot < 0 && !is_hd && dkfmt == DkImageFormat_RGBA8_Unorm) {
        for (int k = 0; k < DK_MAX_TEX; k++) {
            if (s_tex_cache[k].used && s_tex_cache[k].va == va && s_tex_cache[k].w == w && s_tex_cache[k].h == h) {
                is_dynamic_va = 1;
                break;
            }
        }
    }
    uint32_t gen_mips = up_mips;
    uint32_t total_up_sz = up_sz;
    if (reuse_slot < 0 && !is_dynamic_va && !is_hd && dkfmt == DkImageFormat_RGBA8_Unorm && up_mips == 1 && up_ptr &&
        up_w >= 8u && up_h >= 8u && up_w <= 2048u && up_h <= 2048u) {
        uint32_t mw = up_w, mh = up_h;
        size_t tot = (size_t)mw * mh * 4u;
        uint32_t m = 1;
        while (m < 6u && mw >= 8u && mh >= 8u) {
            mw >>= 1; mh >>= 1;
            tot += (size_t)mw * mh * 4u;
            m++;
        }
        if (m > 1u) {
            gen_mips = m;
            total_up_sz = (uint32_t)tot;
        }
    }

    DkGpuAddr stg_gpu = 0;
    void *stg_cpu = data_alloc_tex(total_up_sz, 256, &stg_gpu);
    if (!stg_cpu) {
        free(tmp_buf);
        nv2a_hdtex_free_image(&hd);
        return 0;
    }

    if (gen_mips > 1u && up_mips == 1u) {
        uint8_t *mip_buf = (uint8_t *)malloc(total_up_sz);
        if (mip_buf) {
            memcpy(mip_buf, up_ptr, up_sz);
            const uint8_t *src = mip_buf;
            uint8_t *dst = mip_buf + up_sz;
            uint32_t sw = up_w, sh = up_h;
            for (uint32_t m = 1u; m < gen_mips; m++) {
                uint32_t dw = sw >> 1, dh = sh >> 1;
                for (uint32_t y = 0; y < dh; y++) {
                    const uint8_t *r0 = src + (size_t)(y * 2u) * sw * 4u;
                    const uint8_t *r1 = r0 + (size_t)sw * 4u;
                    uint8_t *o = dst + (size_t)y * dw * 4u;
                    for (uint32_t x = 0; x < dw; x++) {
                        const uint8_t *p0 = r0 + x * 8u;
                        const uint8_t *p1 = p0 + 4u;
                        const uint8_t *p2 = r1 + x * 8u;
                        const uint8_t *p3 = p2 + 4u;
                        uint32_t a0 = p0[3], a1 = p1[3], a2 = p2[3], a3 = p3[3];
                        uint32_t asum = a0 + a1 + a2 + a3;
                        if (asum == 1020u) {
                            o[0] = (uint8_t)((p0[0] + p1[0] + p2[0] + p3[0] + 2u) >> 2);
                            o[1] = (uint8_t)((p0[1] + p1[1] + p2[1] + p3[1] + 2u) >> 2);
                            o[2] = (uint8_t)((p0[2] + p1[2] + p2[2] + p3[2] + 2u) >> 2);
                            o[3] = 255u;
                        } else if (asum > 0u) {
                            uint32_t inv = (1u << 16) / asum;
                            o[0] = (uint8_t)(((p0[0]*a0 + p1[0]*a1 + p2[0]*a2 + p3[0]*a3) * inv + (1u << 15)) >> 16);
                            o[1] = (uint8_t)(((p0[1]*a0 + p1[1]*a1 + p2[1]*a2 + p3[1]*a3) * inv + (1u << 15)) >> 16);
                            o[2] = (uint8_t)(((p0[2]*a0 + p1[2]*a1 + p2[2]*a2 + p3[2]*a3) * inv + (1u << 15)) >> 16);
                            o[3] = (uint8_t)((asum + 2u) >> 2);
                        } else {
                            o[0] = (uint8_t)((p0[0] + p1[0] + p2[0] + p3[0] + 2u) >> 2);
                            o[1] = (uint8_t)((p0[1] + p1[1] + p2[1] + p3[1] + 2u) >> 2);
                            o[2] = (uint8_t)((p0[2] + p1[2] + p2[2] + p3[2] + 2u) >> 2);
                            o[3] = 0u;
                        }
                        o += 4;
                    }
                }
                src = dst;
                dst += (size_t)dw * dh * 4u;
                sw = dw;
                sh = dh;
            }
            memcpy(stg_cpu, mip_buf, total_up_sz);
            free(mip_buf);
            up_mips = gen_mips;
        } else {
            memcpy(stg_cpu, up_ptr, up_sz);
        }
    } else {
        memcpy(stg_cpu, up_ptr, up_sz);
    }
    free(tmp_buf);
    nv2a_hdtex_free_image(&hd);

    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.format = dkfmt;
    ilm.dimensions[0] = up_w; ilm.dimensions[1] = up_h;
    ilm.mipLevels = up_mips;
    DkImageLayout il;
    dkImageLayoutInitialize(&il, &ilm);
    uint32_t img_sz = (uint32_t)dkImageLayoutGetSize(&il);
    TexEntry *t = &s_tex_cache[slot];
    int in_place = (reuse_slot == slot && t->used && t->desc_idx &&
                    t->is_hd == is_hd && t->pool_sz >= img_sz &&
                    t->up_w == up_w && t->up_h == up_h &&
                    t->up_mips == up_mips && t->dkfmt == (uint32_t)dkfmt);
    uint32_t off = in_place ? t->pool_off : img_alloc(img_sz, (uint32_t)dkImageLayoutGetAlignment(&il));
    if (off == UINT32_MAX) { s_diag_tex_fail++; return 0; }
    s_diag_tex_uploads++;

    int desc_dirty = 0;
    if (!in_place) {
        if (t->used)
            tex_ht_remove(slot);
        t->used = 1;
        t->va = va; t->pal_va = pal_va;
        t->color = color; t->w = w; t->h = h; t->pitch = pitch;
        t->up_w = up_w; t->up_h = up_h; t->up_mips = up_mips; t->dkfmt = (uint32_t)dkfmt;
        t->pool_off = off; t->pool_sz = img_sz;
        t->is_hd = is_hd;
        if (reuse_slot != slot) {
            t->dyn_streak = 0u;
            t->is_streaming = 0u;
        }
        t->hd_pending = 0u;
        if (!t->desc_idx)
            t->desc_idx = (s_next_tex_desc < DK_MAX_TEX_DESC) ? s_next_tex_desc++ : 0;
        dkImageInitialize(&t->img, &il, s_img_blk, off);
        tex_ht_insert(slot);
        desc_dirty = 1;
    }
    t->content_hash = qhash;
    t->last_frame = s_frame;
    t->last_upload_frame = s_frame;
    t->wide = wide_info;
    if (defer_hd_path && !t->is_hd) {
        HdAsyncReq req = {0};
        req.kind = HD_JOB_TEX;
        req.path = defer_hd_path;
        req.slot = slot;
        req.va = va; req.pal_va = pal_va; req.color = color;
        req.w = w; req.h = h; req.pitch = pitch;
        req.content_hash = qhash;
        req.img_epoch = s_img_epoch;
        if (hd_async_enqueue(&req))
            t->hd_pending = 1u;
    }
    if (out_entry) *out_entry = t;

    DkImageView iv;
    dkImageViewDefaults(&iv, &t->img);
    if (desc_dirty)
        dkImageDescriptorInitialize(&s_tex_descs[t->desc_idx], &iv, false, false);

    /* Upload base level (and DDS or auto-generated RGBA8 mip levels) */
    if (up_mips == 1) {
        DkCopyBuf src = { stg_gpu, 0, 0 };
        DkImageRect dst = { 0, 0, 0, up_w, up_h, 1 };
        dkCmdBufCopyBufferToImage(s_cmdbuf[s_cur_slot], &src, &iv, &dst, 0);
    } else if (dkfmt == DkImageFormat_RGBA8_Unorm) {
        uint32_t mw = up_w, mh = up_h;
        size_t moff = 0;
        for (uint32_t m = 0; m < up_mips; m++) {
            DkImageView mv;
            dkImageViewDefaults(&mv, &t->img);
            mv.mipLevelOffset = m; mv.mipLevelCount = 1;
            DkCopyBuf src = { stg_gpu + moff, 0, 0 };
            DkImageRect dst = { 0, 0, 0, mw, mh, 1 };
            dkCmdBufCopyBufferToImage(s_cmdbuf[s_cur_slot], &src, &mv, &dst, 0);
            moff += (size_t)mw * mh * 4u;
            if (mw > 1) mw >>= 1;
            if (mh > 1) mh >>= 1;
        }
    } else {
        uint32_t block_bytes = (dkfmt == DkImageFormat_RGBA_BC1) ? 8 : 16;
        uint32_t mw = up_w, mh = up_h;
        size_t moff = 0;
        for (uint32_t m = 0; m < up_mips; m++) {
            DkImageView mv;
            dkImageViewDefaults(&mv, &t->img);
            mv.mipLevelOffset = m; mv.mipLevelCount = 1;
            uint32_t bw = (mw + 3u) / 4u, bh = (mh + 3u) / 4u;
            DkCopyBuf src = { stg_gpu + moff, 0, 0 };
            DkImageRect dst = { 0, 0, 0, mw, mh, 1 };
            dkCmdBufCopyBufferToImage(s_cmdbuf[s_cur_slot], &src, &mv, &dst, 0);
            moff += (size_t)bw * bh * block_bytes;
            if (mw > 1) mw >>= 1;
            if (mh > 1) mh >>= 1;
        }
    }
    dkCmdBufBarrier(s_cmdbuf[s_cur_slot], DkBarrier_Full,
                    desc_dirty ? (DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache)
                               : DkInvalidateFlags_Image);
    return t->desc_idx;
}

static int tex_size_from_format(uint32_t color)
{
    if (color >= 0x0C && color <= 0x0F)
        return 1;
    switch (color) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x1B: case 0x1C: case 0x1D:
    case 0x1E: case 0x1F: case 0x20: case 0x24: case 0x25: case 0x26:
    case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x40: case 0x41: case 0x43: case 0x44:
    case 0x45: case 0x46:
        return 0;
    default:
        return 1;
    }
}

/* ── HD Story Portrait Snapshot (3x RT + Readback + Downsample) ───── */
static int portrait_rt_ensure(uint32_t hd_edge)
{
    if (s_port_rt_ready && s_port_rt_edge == hd_edge)
        return 1;
    if (!dk_init()) return 0;
    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_RGBA8_Unorm;
    ilm.dimensions[0] = hd_edge; ilm.dimensions[1] = hd_edge;
    DkImageLayout cl;
    dkImageLayoutInitialize(&cl, &ilm);
    uint32_t c_off = img_alloc((uint32_t)dkImageLayoutGetSize(&cl), (uint32_t)dkImageLayoutGetAlignment(&cl));

    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_Z24S8;
    ilm.dimensions[0] = hd_edge; ilm.dimensions[1] = hd_edge;
    DkImageLayout dl;
    dkImageLayoutInitialize(&dl, &ilm);
    uint32_t d_off = img_alloc((uint32_t)dkImageLayoutGetSize(&dl), (uint32_t)dkImageLayoutGetAlignment(&dl));
    if (c_off == UINT32_MAX || d_off == UINT32_MAX) {
        fprintf(stderr, "[PORTRAITS] rt_ensure(%u) FAILED: c_off=0x%X d_off=0x%X\n", hd_edge, c_off, d_off);
        return 0;
    }

    s_port_c_off = c_off; s_port_d_off = d_off;
    s_port_rt_edge = hd_edge;
    dkImageInitialize(&s_port_color_img, &cl, s_img_blk, c_off);
    dkImageInitialize(&s_port_depth_img, &dl, s_img_blk, d_off);
    dkImageViewDefaults(&s_port_color_view, &s_port_color_img);
    dkImageViewDefaults(&s_port_depth_view, &s_port_depth_img);
    s_port_rt_ready = 1;
    s_port_rt_bound = 0;
    return 1;
}

static void portrait_bind_rt(void)
{
    if (s_port_rt_bound) return;
    const DkImageView *cv = &s_port_color_view;
    dkCmdBufBindRenderTargets(s_cmdbuf[s_cur_slot], &cv, 1, &s_port_depth_view);
    DkViewport vp = { 0.0f, 0.0f, (float)s_port_rt_edge, (float)s_port_rt_edge, 0.0f, 1.0f };
    dkCmdBufSetViewports(s_cmdbuf[s_cur_slot], 0, &vp, 1);
    DkScissor sc = { 0, 0, s_port_rt_edge, s_port_rt_edge };
    dkCmdBufSetScissors(s_cmdbuf[s_cur_slot], 0, &sc, 1);
    s_port_rt_bound = 1;
    s_cur_rt = -1;
}

void nv2a_portrait_begin(uint32_t target_phys, uint32_t edge, int swizzled)
{
    if (edge != 32u && edge != 128u) return;
    s_port_active = 1;
    s_port_drawn = 0;
    s_port_target = target_phys;
    s_port_edge = edge;
    s_port_swizzled = swizzled;
    s_port_rt_bound = 0;
}

void nv2a_portrait_flush(void)
{
    if (!s_port_active || !s_port_drawn || !s_port_rt_ready)
        return;
    uint32_t edge = s_port_edge;
    uint32_t hd_edge = edge * PORT_SCALE;
    uint32_t hd_bytes = hd_edge * hd_edge * 4u;

    /* Create temporary CPU-visible readback buffer */
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, s_dev, align_up(hd_bytes, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock rb_blk = dkMemBlockCreate(&mm);
    if (!rb_blk) {
        s_port_active = 0;
        s_port_drawn = 0;
        return;
    }

    begin_cmd_if_needed();
    DkCmdBuf cb = s_cmdbuf[s_cur_slot];
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkCopyBuf dst = { dkMemBlockGetGpuAddr(rb_blk), 0, 0 };
    DkImageRect src = { 0, 0, 0, hd_edge, hd_edge, 1 };
    dkCmdBufCopyImageToBuffer(cb, &s_port_color_view, &src, &dst, 0);
    DkCmdList cl = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(s_queue, cl);
    dkQueueWaitIdle(s_queue);
    dkCmdBufClear(cb);
    s_cmd_open = 0;
    s_port_rt_bound = 0;
    s_cur_rt = -1;

    const uint32_t *rgba = (const uint32_t *)dkMemBlockGetCpuAddr(rb_blk);
    free(s_port_hd_bgra);
    s_port_hd_bgra = (uint8_t *)malloc(hd_bytes);
    if (s_port_hd_bgra && rgba) {
        uint32_t *dst_bgra = (uint32_t *)s_port_hd_bgra;
        /* Flip vertically: Deko3D readback rows are inverted relative to Xbox portrait RAM. */
        for (uint32_t y = 0; y < hd_edge; y++) {
            const uint32_t *src_row = rgba + (size_t)(hd_edge - 1u - y) * hd_edge;
            uint32_t *dst_row = dst_bgra + (size_t)y * hd_edge;
            for (uint32_t x = 0; x < hd_edge; x++) {
                uint32_t c = src_row[x];
                dst_row[x] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
            }
        }
        s_port_hd_edge = edge;
        s_port_hd_ready = 1;

        /* 3x3 box downsample back to native guest RAM so the game's quantizer sees crisp faces */
        uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
        uint32_t *guest_px = (uint32_t *)(mem + s_port_target);
        if (s_port_swizzled) swizzle_tables(edge, edge);
        for (uint32_t y = 0; y < edge; y++) {
            for (uint32_t x = 0; x < edge; x++) {
                uint32_t rb = 0, gb = 0, bb = 0, ab = 0;
                for (uint32_t dy = 0; dy < PORT_SCALE; dy++) {
                    for (uint32_t dx = 0; dx < PORT_SCALE; dx++) {
                        uint32_t p = dst_bgra[(y * PORT_SCALE + dy) * hd_edge + (x * PORT_SCALE + dx)];
                        bb += p & 0xFFu;
                        gb += (p >> 8) & 0xFFu;
                        rb += (p >> 16) & 0xFFu;
                        ab += (p >> 24) & 0xFFu;
                    }
                }
                uint32_t avg = ((bb + 4u) / 9u) | (((gb + 4u) / 9u) << 8) |
                               (((rb + 4u) / 9u) << 16) | (((ab + 4u) / 9u) << 24);
                uint32_t out_idx = s_port_swizzled ? (s_swz_col[x] | s_swz_row[y]) : (y * edge + x);
                guest_px[out_idx] = avg;
            }
        }
    }
    dkMemBlockDestroy(rb_blk);
    s_port_active = 0;
    s_port_drawn = 0;
}

int nv2a_portrait_take(uint32_t edge, uint8_t *out_bgra)
{
    nv2a_portrait_flush();
    if (!s_port_hd_ready || s_port_hd_edge != edge || !s_port_hd_bgra)
        return 0;
    if (out_bgra) {
        size_t bytes = (size_t)(edge * PORT_SCALE) * (size_t)(edge * PORT_SCALE) * 4u;
        memcpy(out_bgra, s_port_hd_bgra, bytes);
    }
    free(s_port_hd_bgra);
    s_port_hd_bgra = NULL;
    s_port_hd_ready = 0;
    return 1;
}

void nv2a_portrait_notify_changed(void)
{
    s_port_gen++;
    /* Invalidate cached 128x128 / 32x32 paletted textures so refreshed portraits show immediately */
    for (int i = 0; i < DK_MAX_TEX; i++) {
        if (s_tex_cache[i].used && s_tex_cache[i].color == 0x0Bu &&
            s_tex_cache[i].w == s_tex_cache[i].h &&
            (s_tex_cache[i].w == 128u || s_tex_cache[i].w == 32u)) {
            s_tex_cache[i].content_hash = 0;
            s_tex_cache[i].hd_pending = 0;
        }
    }
}

/* Clean-background snapshot for Z-only loading screens (e.g. VS ONE ON ONE poster)
 * where the game clears depth without clearing color and alpha-blends the pulsing
 * heart (tex=8368B000) every frame. Without restoring the untouched background, the
 * heart accumulates onto itself and freezes opaque. */
static DkMemBlock  s_vs_bg_blk = NULL;
static DkImage     s_vs_bg_img;
static DkImageView s_vs_bg_view;
static uint32_t    s_vs_bg_w = 0, s_vs_bg_h = 0;
static int         s_vs_bg_rt = -1;
static int         s_vs_bg_saved = 0;
static int         s_clr_no_color_frame = 0;

static int vs_bg_ensure(uint32_t w, uint32_t h)
{
    if (s_vs_bg_blk && s_vs_bg_w == w && s_vs_bg_h == h)
        return 1;
    if (s_vs_bg_blk) {
        dkQueueWaitIdle(s_queue);
        dkMemBlockDestroy(s_vs_bg_blk);
        s_vs_bg_blk = NULL;
    }
    DkImageLayoutMaker ilm;
    dkImageLayoutMakerDefaults(&ilm, s_dev);
    ilm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    ilm.format = DkImageFormat_RGBA8_Unorm;
    ilm.dimensions[0] = w;
    ilm.dimensions[1] = h;
    DkImageLayout l;
    dkImageLayoutInitialize(&l, &ilm);
    uint32_t sz = align_up((uint32_t)dkImageLayoutGetSize(&l), DK_MEMBLOCK_ALIGNMENT);
    DkMemBlockMaker mbm;
    dkMemBlockMakerDefaults(&mbm, s_dev, sz);
    mbm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    s_vs_bg_blk = dkMemBlockCreate(&mbm);
    if (!s_vs_bg_blk) {
        s_vs_bg_w = s_vs_bg_h = 0;
        return 0;
    }
    dkImageInitialize(&s_vs_bg_img, &l, s_vs_bg_blk, 0);
    dkImageViewDefaults(&s_vs_bg_view, &s_vs_bg_img);
    s_vs_bg_w = w;
    s_vs_bg_h = h;
    return 1;
}

/* ── Backend Callbacks ────────────────────────────────────────────── */
static void dk_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    if (!dk_init()) return;
    if (dkQueueIsInErrorState(s_queue)) { s_diag_qerr++; return; }
    int is_port = (s_port_active && (s->color_va & 0x7FFFFFFFu) == s_port_target &&
                   s->width == s_port_edge && s->height == s_port_edge &&
                   portrait_rt_ensure(s_port_edge * PORT_SCALE));
    if (!is_port && s_port_active && s_port_drawn)
        nv2a_portrait_flush();
    begin_cmd_if_needed();
    int rt = -1;
    if (is_port) {
        portrait_bind_rt();
        DkScissor sc = { 0, 0, s_port_rt_edge, s_port_rt_edge };
        dkCmdBufSetScissors(s_cmdbuf[s_cur_slot], 0, &sc, 1);
        s_st_sc = sc;
        s_st_sc_valid = 1;
        s_port_drawn = 1;
    } else {
        s_port_rt_bound = 0;
        rt = rt_get(s->color_va, rs ? rs->zeta_va : 0, s->width, s->height);
        bind_rt(rt);
        uint32_t rt_w = (rt >= 0) ? s_rts[rt].w : s->width;
        uint32_t rt_h = (rt >= 0) ? s_rts[rt].h : s->height;
        DkScissor sc = { 0, 0, rt_w, rt_h };
        dkCmdBufSetScissors(s_cmdbuf[s_cur_slot], 0, &sc, 1);
        s_st_sc = sc;
        s_st_sc_valid = 1;
    }
    s_diag_clears_frame++;
    s_diag_clears_tot++;
    if (!is_port && rt >= 0) {
        if (flags & 0xF0) {
            s_clr_no_color_frame = 0;
            s_vs_bg_saved = 0;
        } else if (flags & 0x03) {
            s_clr_no_color_frame = 1;
        }
    }
    if (flags & 0xF0) {
        if (rt >= 0) s_rts[rt].has_wide = 0;
        float c[4] = {
            ((argb >> 16) & 0xFF) / 255.0f,
            ((argb >>  8) & 0xFF) / 255.0f,
            ( argb        & 0xFF) / 255.0f,
            ((argb >> 24) & 0xFF) / 255.0f,
        };
        uint32_t cmask = ((flags & 0x10) ? DkColorMask_R : 0) |
                         ((flags & 0x20) ? DkColorMask_G : 0) |
                         ((flags & 0x40) ? DkColorMask_B : 0) |
                         ((flags & 0x80) ? DkColorMask_A : 0);
        dkCmdBufClearColor(s_cmdbuf[s_cur_slot], 0, cmask, c);
    }
    if (flags & 0x03) {
        float depth = (float)(zstencil >> 8) / 16777215.0f;
        uint32_t st = zstencil & 0xFFu;
        dkCmdBufClearDepthStencil(s_cmdbuf[s_cur_slot], (flags & 1) != 0, depth,
                                  (flags & 2) ? 0xFFu : 0u, st);
    }
    {
        static int s_dc = 0;
        if (s_dc < 4) {
            s_dc++;
            fprintf(stderr, "[nv2a_dk][CLR#%d] rt=%d va=0x%08X %ux%u flags=0x%x argb=0x%08X z=0x%08X\n",
                    s_dc, rt, s->color_va, s->width, s->height, flags, argb, zstencil);
        }
    }
}

/* Bitmask of vertex input attributes v0..v15 read by an NV2A vertex program.
 * Mirrors src() in nv2a_gl/gl_vsh.c exactly: mux == 2 reads v[f(t, 1, 9, 4)]. */
#define NV2A_FIXED_ATTR_MASK 0x1E19u /* v0, v3, v4, v9, v10, v11, v12 */

static inline uint16_t nv2a_vsh_attr_mask(const uint32_t (*prog)[4], uint32_t slots, uint32_t start)
{
    uint16_t mask = 0;
    for (uint32_t pc = start; pc < slots; pc++) {
        const uint32_t *t = prog[pc];
        uint32_t m0 = (t[2] >> 26) & 3u;
        uint32_t m1 = (t[2] >> 11) & 3u;
        uint32_t m2 = (t[3] >> 28) & 3u;
        if (m0 == 2u || m1 == 2u || m2 == 2u) {
            uint32_t reg = (t[1] >> 9) & 0xFu;
            mask |= (uint16_t)(1u << reg);
        }
        if (t[3] & 1u) /* FINAL */
            break;
    }
    return mask ? mask : 1u;
}

static inline void copy_v4(uint8_t *dst, const uint8_t *src)
{
#if defined(__aarch64__)
    vst1q_u32((uint32_t *)dst, vld1q_u32((const uint32_t *)src));
#else
    uint64_t a, b;
    memcpy(&a, src, 8);
    memcpy(&b, src + 8, 8);
    memcpy(dst, &a, 8);
    memcpy(dst + 8, &b, 8);
#endif
}

typedef struct {
    uint16_t mask;
    uint16_t n_attrs;
    uint32_t stride;
    DkVtxAttribState attribs[NV2A_RAW_ATTRS];
    uint16_t src_off[NV2A_RAW_ATTRS];
    uint8_t  attr_idx[NV2A_RAW_ATTRS];
    int8_t   slot_of_attr[NV2A_RAW_ATTRS];
} VtxLayout;

#define VTX_LAYOUT_CACHE_SZ 64
static VtxLayout s_vtx_layouts[VTX_LAYOUT_CACHE_SZ];
static uint32_t  s_vtx_layout_count = 0;
static uint64_t  s_diag_vtx_bytes = 0;
static uint64_t  s_diag_vtx_verts = 0;

static const VtxLayout *get_vtx_layout(uint16_t mask)
{
    if (!mask) mask = 1u;
    for (uint32_t i = 0; i < s_vtx_layout_count; i++) {
        if (s_vtx_layouts[i].mask == mask)
            return &s_vtx_layouts[i];
    }
    uint32_t idx = (s_vtx_layout_count < VTX_LAYOUT_CACHE_SZ) ? s_vtx_layout_count++ : (mask % VTX_LAYOUT_CACHE_SZ);
    VtxLayout *l = &s_vtx_layouts[idx];
    memset(l, 0, sizeof *l);
    l->mask = mask;
    uint32_t dst_off = 0, n_attrs = 0;
    for (int a = 0; a < NV2A_RAW_ATTRS; a++) {
        l->attribs[a].bufferId = 0;
        l->attribs[a].size = DkVtxAttribSize_4x32;
        l->attribs[a].type = DkVtxAttribType_Float;
        l->attribs[a].isBgra = 0;
        if (mask & (1u << a)) {
            l->attribs[a].isFixed = 0;
            l->attribs[a].offset = dst_off;
            l->src_off[n_attrs] = (uint16_t)(a * 16);
            l->attr_idx[n_attrs] = (uint8_t)a;
            l->slot_of_attr[a] = (int8_t)n_attrs;
            n_attrs++;
            dst_off += 16u;
        } else {
            l->attribs[a].isFixed = 1;
            l->attribs[a].offset = 0;
            l->slot_of_attr[a] = -1;
        }
    }
    l->stride = dst_off;
    l->n_attrs = (uint16_t)n_attrs;
    return l;
}

static inline float dk_read_attr_x(const Nv2aRawBatch *b, const VtxLayout *vl,
                                   const uint8_t *vtx_cpu, uint32_t a, uint32_t vi)
{
    int8_t sl = vl->slot_of_attr[a];
    if (sl >= 0) {
        const float *fp = (const float *)(vtx_cpu + (size_t)vi * vl->stride + (size_t)sl * 16u);
        return fp[0];
    }
    if (!(b->attr_present & (1u << a)))
        return b->attr_const[a][0];
    if (b->attr_direct & (1u << a)) {
        const uint8_t *p = b->direct[a].ptr + (size_t)vi * b->direct[a].stride;
        switch (b->direct[a].type) {
        case 2: { float f; memcpy(&f, p, 4); return f; }
        case 0: return (float)p[2] * (1.0f / 255.0f);
        case 4: return (float)p[0] * (1.0f / 255.0f);
        case 1: { int16_t s; memcpy(&s, p, 2); float f = (float)s * (1.0f / 32767.0f); return f < -1.0f ? -1.0f : f; }
        case 5: { int16_t s; memcpy(&s, p, 2); return (float)s; }
        default: return 0.0f;
        }
    }
    return b->attrs[(size_t)vi * NV2A_RAW_ATTRS * 4u + a * 4u];
}

static void dk_draw_raw(const Nv2aRawBatch *b)
{
    if (!dk_init() || !b || !b->index_count || !b->vertex_count) return;
    if (dkQueueIsInErrorState(s_queue)) { s_diag_qerr++; return; }
    begin_cmd_if_needed();

    uint64_t _dt0 = armGetSystemTick();
    int is_port = (s_port_active && (b->color_va & 0x7FFFFFFFu) == s_port_target &&
                   b->surface.width == s_port_edge && b->surface.height == s_port_edge &&
                   portrait_rt_ensure(s_port_edge * PORT_SCALE));
    if (!is_port && s_port_active && s_port_drawn) {
        nv2a_portrait_flush();
        begin_cmd_if_needed();
    }
    int rt = -1;
    if (is_port) {
        portrait_bind_rt();
        s_port_drawn = 1;
    } else {
        s_port_rt_bound = 0;
        rt = rt_get(b->color_va, b->zeta_va, b->surface.width, b->surface.height);
        bind_rt(rt);
    }

    /* Build vertex shader */
    DkShader *vs = &s_fixed_vs;
    uint16_t attr_mask = NV2A_FIXED_ATTR_MASK;
    if (b->xform == 2 && b->vp_program && b->vp_slots) {
        if (b->vp_prog_gen && b->vp_prog_gen == s_last_vp_gen &&
            b->vp_start == s_last_vp_start && s_last_vs) {
            vs = s_last_vs;
            attr_mask = s_last_vsh_attr_mask;
        } else {
            uint64_t vhash = vsh_hash_canonical(b->vp_program, b->vp_slots, b->vp_start);
            ShaderEntry *se = vhash ? find_shader_entry(vhash, NV2A_UAM_VERTEX) : NULL;
            DkShader *compiled = se ? &se->shader : NULL;
            if (!compiled && vhash) {
                char vsrc[65536];
                const char *pre = nv2a_gl_vsh_prelude();
                int n = snprintf(vsrc, sizeof vsrc, "%s", pre);
                int pn = nv2a_gl_vsh_program(b->vp_program, b->vp_slots, b->vp_start, vsrc + n, sizeof(vsrc) - n);
                if (pn > 0) {
                    snprintf(vsrc + n + pn, sizeof(vsrc) - n - pn, "%s", nv2a_gl_vsh_main_program());
                    compiled = get_or_compile_shader(vhash, NV2A_UAM_VERTEX, vsrc);
                    if (compiled) {
                        se = find_shader_entry(vhash, NV2A_UAM_VERTEX);
                        uint32_t vlen = vsh_exec_len(b->vp_program, b->vp_slots, b->vp_start);
                        if (vlen) record_shader_key(1u, b->vp_program[b->vp_start], vlen * 16u);
                    } else {
                        s_diag_shd_fail++;
                    }
                } else {
                    s_diag_vsh_miss++;
                }
            }
            if (compiled) {
                uint16_t am;
                if (se && se->attr_mask_valid) {
                    am = se->attr_mask;
                } else {
                    am = nv2a_vsh_attr_mask(b->vp_program, b->vp_slots, b->vp_start);
                    if (se) {
                        se->attr_mask = am;
                        se->attr_mask_valid = 1;
                    }
                }
                vs = compiled;
                attr_mask = am;
                s_last_vp_gen = b->vp_prog_gen;
                s_last_vp_start = b->vp_start;
                s_last_vs = compiled;
                s_last_vsh_attr_mask = am;
            }
        }
    }
    uint64_t _dt1 = armGetSystemTick();
    s_diag_t_vsh += (_dt1 - _dt0);

    /* Build fragment shader (NV2A register combiners) */
    Nv2aPshKey pk;
    memset(&pk, 0, sizeof pk);
    const uint32_t *r = b->regs;
    for (int i = 0; i < 8; i++) {
        pk.color_icw[i] = r[R_COMB_COLOR_ICW + i];
        pk.color_ocw[i] = r[R_COMB_COLOR_OCW + i];
        pk.alpha_icw[i] = r[R_COMB_ALPHA_ICW + i];
        pk.alpha_ocw[i] = r[R_COMB_ALPHA_OCW + i];
    }
    pk.control = r[R_COMB_CONTROL];
    if (!r[R_ALPHA_EN] || r[R_ALPHA_FUNC] == 0x207u)
        pk.control |= NV2A_PSH_CTRL_NO_ALPHA_TEST;
    pk.final0  = r[R_COMB_SPEC_CW0];
    pk.final1  = r[R_COMB_SPEC_CW1];
    pk.shader_program = r[R_SHADER_STAGE_PROG];
    pk.other_input    = r[R_SHADER_OTHER_IN];
    psh_key_normalize(&pk);
    uint64_t fhash = fnv1a_64(&pk, sizeof pk);
    DkShader *fs = find_shader(fhash, NV2A_UAM_FRAGMENT);
    if (!fs) {
        char fsrc[32768];
        if (nv2a_gl_psh(&pk, fsrc, sizeof fsrc) <= 0) { s_diag_psh_miss++; return; }
        fs = get_or_compile_shader(fhash, NV2A_UAM_FRAGMENT, fsrc);
        if (!fs) { s_diag_shd_fail++; return; }
        record_shader_key(2u, &pk, (uint32_t)sizeof pk);
    }
    uint64_t _dt2 = armGetSystemTick();
    s_diag_t_psh += (_dt2 - _dt1);

    DkCmdBuf cb = s_cmdbuf[s_cur_slot];
    if (vs != s_st_vs || fs != s_st_fs) {
        const DkShader *shaders[2] = { vs, fs };
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
        s_st_vs = vs;
        s_st_fs = fs;
    }

    /* Vertex shader uniforms (binding 0 & 6) */
    float ws_k = nv2a_ws_get_k();
    int ws_mode = (ws_k < 0.999f) ? (int)b->ws_mode : WS_PLACE_NONE;
    if (b->xform < 3u) s_ws_st_xf[b->xform]++;
    DkGpuAddr vsu_gpu = 0, vsc_gpu = 0;
    VsUniforms *vsu = (VsUniforms *)data_alloc(sizeof(VsUniforms), DK_UNIFORM_BUF_ALIGNMENT, &vsu_gpu);
    if (!vsu) return;
    float zmax = b->zeta_va ? ((((r[R_SURF_FMT] >> 4) & 0xFu) == 1u) ? 65535.0f : 16777215.0f) : 1.0f;
    float ws_sx = 2.0f / (float)b->surface.width;
    float ws_ox = -1.0f;
    if (ws_mode == WS_PLACE_CENTER)     { ws_sx *= ws_k; ws_ox = -ws_k; }
    else if (ws_mode == WS_PLACE_LEFT)  { ws_sx *= ws_k; ws_ox = -1.0f; }
    else if (ws_mode == WS_PLACE_RIGHT) { ws_sx *= ws_k; ws_ox = 1.0f - 2.0f * ws_k; }
    vsu->u_surf[0] = ws_sx;
    vsu->u_surf[1] = 2.0f / (float)b->surface.height;
    vsu->u_surf[2] = 1.0f / zmax;
    vsu->u_surf[3] = ws_ox;
    memcpy(vsu->u_m, b->composite, sizeof vsu->u_m);
    memcpy(vsu->u_vpoff, b->vp_offset, sizeof vsu->u_vpoff);
    vsu->u_aa[0] = b->aa_sx ? b->aa_sx : 1.0f;
    vsu->u_aa[1] = b->aa_sy ? b->aa_sy : 1.0f;
    vsu->u_xform = (int32_t)b->xform;
    vsu->u_ws_dy = b->ws_dy * (b->aa_sy ? b->aa_sy : 1.0f);
    dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, vsu_gpu, align_up(sizeof(VsUniforms), DK_UNIFORM_BUF_ALIGNMENT));

    if (b->xform == 2) {
        /* nv2a_dk draws non-instanced (gl_InstanceIndex == 0): only c[0..191] (3072 B) is read.
         * Reuse the bound UBO when vp_const_gen matches within this command buffer slot. */
        uint64_t _dt_vsc0 = armGetSystemTick();
        if (!(b->vp_const_gen && b->vp_const_gen == s_slot_vsc_gen && s_slot_vsc_gpu)) {
            uint32_t csz = align_up(192u * 16u, DK_UNIFORM_BUF_ALIGNMENT);
            float *vc = (float *)data_alloc(csz, DK_UNIFORM_BUF_ALIGNMENT, &vsc_gpu);
            if (vc) {
                s_diag_vsc_bytes += csz;
                uint32_t copy_n = (b->vp_consts && b->vp_const_count)
                    ? (b->vp_const_count < 192u ? b->vp_const_count : 192u) : 0u;
                if (copy_n)
                    memcpy(vc, b->vp_consts, copy_n * 16u);
                if (copy_n < 192u)
                    memset((uint8_t *)vc + copy_n * 16u, 0, (192u - copy_n) * 16u);
                dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 6, vsc_gpu, csz);
                s_slot_vsc_gen = b->vp_const_gen;
                s_slot_vsc_gpu = vsc_gpu;
            }
        }
        s_diag_t_vsc += (armGetSystemTick() - _dt_vsc0);
    }

    /* Fragment shader uniforms (binding 1) & textures (bindings 2..5) */
    uint64_t _dt_tex0 = armGetSystemTick();
    DkGpuAddr fsu_gpu = 0;
    FsUniforms *fsu = (FsUniforms *)data_alloc(sizeof(FsUniforms), DK_UNIFORM_BUF_ALIGNMENT, &fsu_gpu);
    if (!fsu) return;
    memset(fsu, 0, sizeof *fsu);
    DkResHandle tex_handles[4];
    int tex0_active = 0, tex0_is_rt = 0, draw_has_hd = 0;
    uint32_t tex0_w = 0, tex0_h = 0;
    TexEntry *tex0_entry = NULL;
    uint32_t tex0_au = 0, tex0_av = 0;
    uint32_t tex0_desc_base = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t fmt_reg = r[R_TEX_FORMAT(i)];
        uint32_t ctrl0   = r[R_TEX_CONTROL0(i)];
        uint32_t ctrl1   = r[R_TEX_CONTROL1(i)];
        uint32_t color   = (fmt_reg >> 8) & 0xFFu;
        uint32_t addr    = r[R_TEX_ADDR(i)];
        uint32_t au = addr & 0xFu, av = (addr >> 8) & 0xFu;
        uint32_t tw = 0, th = 0, pitch = 0;
        if (tex_size_from_format(color)) {
            tw = 1u << ((fmt_reg >> 20) & 0xFu);
            th = 1u << ((fmt_reg >> 24) & 0xFu);
            fsu->u_tscale[i][0] = 1.0f;
            fsu->u_tscale[i][1] = 1.0f;
        } else {
            uint32_t rect = r[R_TEX_RECT(i)];
            tw = (rect >> 16) & 0xFFFFu;
            th = rect & 0xFFFFu;
            pitch = ctrl1 >> 16;
            fsu->u_tscale[i][0] = tw ? 1.0f / (float)tw : 1.0f;
            fsu->u_tscale[i][1] = th ? 1.0f / (float)th : 1.0f;
        }
        uint32_t mode = (pk.shader_program >> (5 * i)) & 0x1Fu;
        uint32_t desc = 0;
        if (mode != 0 && (ctrl0 & 0x40000000u) && b->tex_va[i]) {
            int rt_hit = -1;
            for (int k = 0; k < DK_MAX_RT; k++) {
                if (s_rts[k].used && s_rts[k].color_va == b->tex_va[i]) {
                    rt_hit = k;
                    break;
                }
            }
            if (rt_hit >= 0) {
                dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
                desc = s_rts[rt_hit].desc_idx;
                if (i == 0) tex0_is_rt = 1;
            } else {
                TexEntry *te = NULL;
                desc = tex_get(b->tex_va[i], b->pal_va[i], r[R_TEX_PAL(i)], color, tw, th, pitch, &te);
                if (te && te->is_hd) draw_has_hd = 1;
                if (i == 0) tex0_entry = te;
            }
            if (i == 0) {
                tex0_active = 1; tex0_w = tw; tex0_h = th;
                tex0_au = au; tex0_av = av; tex0_desc_base = desc;
            }
        }
        tex_handles[i] = dkMakeTextureHandle(desc, sampler_index_for(au, av));
    }
    for (int i = 0; i < 8; i++) {
        uint32_t c0 = r[R_COMB_FACTOR0 + i], c1 = r[R_COMB_FACTOR1 + i];
        fsu->u_c0[i][0] = ((c0 >> 16) & 0xFF) / 255.0f;
        fsu->u_c0[i][1] = ((c0 >>  8) & 0xFF) / 255.0f;
        fsu->u_c0[i][2] = ( c0        & 0xFF) / 255.0f;
        fsu->u_c0[i][3] = ((c0 >> 24) & 0xFF) / 255.0f;
        fsu->u_c1[i][0] = ((c1 >> 16) & 0xFF) / 255.0f;
        fsu->u_c1[i][1] = ((c1 >>  8) & 0xFF) / 255.0f;
        fsu->u_c1[i][2] = ( c1        & 0xFF) / 255.0f;
        fsu->u_c1[i][3] = ((c1 >> 24) & 0xFF) / 255.0f;
    }
    uint32_t fc0 = r[R_COMB_SPEC_C0], fc1 = r[R_COMB_SPEC_C1], fog = r[R_FOG_COLOR];
    fsu->u_fc0[0] = ((fc0 >> 16) & 0xFF) / 255.0f; fsu->u_fc0[1] = ((fc0 >> 8) & 0xFF) / 255.0f;
    fsu->u_fc0[2] = (fc0 & 0xFF) / 255.0f;         fsu->u_fc0[3] = ((fc0 >> 24) & 0xFF) / 255.0f;
    fsu->u_fc1[0] = ((fc1 >> 16) & 0xFF) / 255.0f; fsu->u_fc1[1] = ((fc1 >> 8) & 0xFF) / 255.0f;
    fsu->u_fc1[2] = (fc1 & 0xFF) / 255.0f;         fsu->u_fc1[3] = ((fc1 >> 24) & 0xFF) / 255.0f;
    fsu->u_fogcolor[0] = ( fog        & 0xFF) / 255.0f;
    fsu->u_fogcolor[1] = ((fog >>  8) & 0xFF) / 255.0f;
    fsu->u_fogcolor[2] = ((fog >> 16) & 0xFF) / 255.0f;
    fsu->u_fogcolor[3] = ((fog >> 24) & 0xFF) / 255.0f;
    fsu->u_alpha_func = r[R_ALPHA_EN] ? (int32_t)r[R_ALPHA_FUNC] : 0x207;
    fsu->u_alpha_ref  = (float)(r[R_ALPHA_REF] & 0xFFu);
    /* Handle [wide] stretch / inner replacement before binding uniforms & textures */
    const Nv2aHdWideInfo *wide0 = (ws_k < 0.999f && tex0_active && tex0_entry) ? tex0_entry->wide : NULL;
    if (wide0) {
        nv2a_ws_note_wide();
        if (rt >= 0) s_rts[rt].has_wide = 1;
        if (wide0->is_stretch && ws_mode == WS_PLACE_CENTER) {
            ws_mode = WS_PLACE_NONE;
            vsu->u_surf[0] = 2.0f / (float)b->surface.width;
            vsu->u_surf[3] = -1.0f;
            dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, vsu_gpu, align_up(sizeof(VsUniforms), DK_UNIFORM_BUF_ALIGNMENT));
        } else if (wide0->slab_count > 0 && ws_mode == WS_PLACE_CENTER) {
            for (uint32_t si = 0; si < wide0->slab_count; si++) {
                if (wide0->slabs[si].is_inner) {
                    uint32_t idesc = wide_slab_get(wide0->slabs[si].path);
                    if (idesc)
                        tex_handles[0] = dkMakeTextureHandle(idesc, sampler_index_for(tex0_au, tex0_av));
                    break;
                }
            }
        }
    }
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, fsu_gpu, align_up(sizeof(FsUniforms), DK_UNIFORM_BUF_ALIGNMENT));
    if (!s_st_tex_valid || memcmp(s_st_tex, tex_handles, sizeof tex_handles) != 0) {
        dkCmdBufBindTextures(cb, DkStage_Fragment, 2, tex_handles, 4);
        memcpy(s_st_tex, tex_handles, sizeof tex_handles);
        s_st_tex_valid = 1;
    }
    s_diag_t_tex += (armGetSystemTick() - _dt_tex0);

    /* Render state (deduplicated per command buffer) */
    DkColorState cs; dkColorStateDefaults(&cs);
    dkColorStateSetBlendEnable(&cs, 0, r[R_BLEND_EN] != 0);
    if (!s_st_valid || memcmp(&cs, &s_st_cs, sizeof cs) != 0) {
        dkCmdBufBindColorState(cb, &cs);
        s_st_cs = cs;
    }
    if (r[R_BLEND_EN]) {
        uint32_t bc = r[R_BLEND_COLOR];
        DkBlendState bs; dkBlendStateDefaults(&bs);
        bs.colorBlendOp = bs.alphaBlendOp = map_blend_op(r[R_BLEND_EQ]);
        bs.srcColorBlendFactor = bs.srcAlphaBlendFactor = map_blend(r[R_BLEND_SRC]);
        bs.dstColorBlendFactor = bs.dstAlphaBlendFactor = map_blend(r[R_BLEND_DST]);
        if (!s_st_blend_valid || bc != s_st_bc) {
            dkCmdBufSetBlendConst(cb,
                                  ((bc >> 16) & 0xFF) / 255.0f,
                                  ((bc >>  8) & 0xFF) / 255.0f,
                                  ( bc        & 0xFF) / 255.0f,
                                  ((bc >> 24) & 0xFF) / 255.0f);
            s_st_bc = bc;
        }
        if (!s_st_blend_valid || memcmp(&bs, &s_st_bs, sizeof bs) != 0) {
            dkCmdBufBindBlendStates(cb, 0, &bs, 1);
            s_st_bs = bs;
        }
        s_st_blend_valid = 1;
    }

    DkColorWriteState cws; dkColorWriteStateDefaults(&cws);
    uint32_t cm = r[R_COLOR_MASK];
    cws.masks = ((cm & 0x00010000u) ? DkColorMask_R : 0) |
                ((cm & 0x00000100u) ? DkColorMask_G : 0) |
                ((cm & 0x00000001u) ? DkColorMask_B : 0) |
                ((cm & 0x01000000u) ? DkColorMask_A : 0);
    if (!s_st_valid || memcmp(&cws, &s_st_cws, sizeof cws) != 0) {
        dkCmdBufBindColorWriteState(cb, &cws);
        s_st_cws = cws;
    }

    int has_depth = (b->zeta_va != 0);
    DkDepthStencilState dss; dkDepthStencilStateDefaults(&dss);
    dss.depthTestEnable = has_depth && (r[R_DEPTH_TEST_EN] != 0);
    dss.depthWriteEnable = has_depth && (r[R_DEPTH_WRITE] != 0);
    dss.depthCompareOp = r[R_DEPTH_FUNC] ? map_cmp(r[R_DEPTH_FUNC]) : DkCompareOp_Lequal;
    if (has_depth && r[R_STENCIL_EN]) {
        dss.stencilTestEnable = true;
        dss.stencilFrontCompareOp = dss.stencilBackCompareOp =
            r[R_STENCIL_FUNC] ? map_cmp(r[R_STENCIL_FUNC]) : DkCompareOp_Always;
        dss.stencilFrontFailOp = dss.stencilBackFailOp = map_stencil_op(r[R_STENCIL_OP_FAIL]);
        dss.stencilFrontDepthFailOp = dss.stencilBackDepthFailOp = map_stencil_op(r[R_STENCIL_OP_ZFAIL]);
        dss.stencilFrontPassOp = dss.stencilBackPassOp = map_stencil_op(r[R_STENCIL_OP_ZPASS]);
        uint8_t sm = (uint8_t)(r[R_STENCIL_MASK] & 0xFFu);
        uint8_t sr = (uint8_t)(r[R_STENCIL_REF] & 0xFFu);
        uint8_t srm = (uint8_t)(r[R_STENCIL_READ_MASK] & 0xFFu);
        uint32_t packed = (uint32_t)sm | ((uint32_t)sr << 8) | ((uint32_t)srm << 16);
        if (!s_st_stencil_valid || packed != s_st_st_packed) {
            dkCmdBufSetStencil(cb, DkFace_FrontAndBack, sm, sr, srm);
            s_st_st_packed = packed;
            s_st_stencil_valid = 1;
        }
    }
    if (!s_st_valid || memcmp(&dss, &s_st_dss, sizeof dss) != 0) {
        dkCmdBufBindDepthStencilState(cb, &dss);
        s_st_dss = dss;
    }

    DkRasterizerState rs; dkRasterizerStateDefaults(&rs);
    rs.depthClampEnable = 1;
    rs.cullMode = r[R_CULL_EN] ? ((r[R_CULL_FACE] == 0x0404) ? DkFace_Front :
                                  (r[R_CULL_FACE] == 0x0408) ? DkFace_FrontAndBack : DkFace_Back) : DkFace_None;
    rs.frontFace = (r[R_FRONT_FACE] == 0x0900) ? DkFrontFace_CW : DkFrontFace_CCW;
    if (!s_st_valid || memcmp(&rs, &s_st_rs, sizeof rs) != 0) {
        dkCmdBufBindRasterizerState(cb, &rs);
        s_st_rs = rs;
    }
    s_st_valid = 1;

    /* Restore untouched VS poster background before alpha-blending the pulsing heart */
    if (!is_port && rt >= 0 && s_clr_no_color_frame && b->tex_va[0] == 0x8368B000u &&
        b->vertex_count == 4 && r[R_BLEND_EN]) {
        uint32_t rw = s_rts[rt].w, rh = s_rts[rt].h;
        DkImageRect full = { 0, 0, 0, rw, rh, 1 };
        if (!s_vs_bg_saved || s_vs_bg_rt != rt || s_vs_bg_w != rw || s_vs_bg_h != rh) {
            if (vs_bg_ensure(rw, rh)) {
                dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
                dkCmdBufCopyImage(cb, &s_rts[rt].color_view, &full, &s_vs_bg_view, &full, 0);
                dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
                s_vs_bg_saved = 1;
                s_vs_bg_rt = rt;
            }
        } else {
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
            dkCmdBufCopyImage(cb, &s_vs_bg_view, &full, &s_rts[rt].color_view, &full, 0);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
        }
    }

    if (tex0_is_rt) {
        s_ws_st_rt_quad++;
        if (ws_mode != WS_PLACE_NONE) {
            ws_mode = WS_PLACE_NONE;
            vsu->u_surf[0] = 2.0f / (float)b->surface.width;
            vsu->u_surf[3] = -1.0f;
        }
    }
    if (ws_mode >= 0 && ws_mode < 4) s_ws_st_cls[ws_mode]++;

    {
        uint32_t src_w = b->surface.width, src_h = b->surface.height;
        uint32_t rt_w = is_port ? s_port_rt_edge : ((rt >= 0) ? s_rts[rt].w : src_w);
        uint32_t rt_h = is_port ? s_port_rt_edge : ((rt >= 0) ? s_rts[rt].h : src_h);
        uint32_t aa_sx = (uint32_t)(b->aa_sx > 0.5f ? b->aa_sx : 1.0f);
        uint32_t aa_sy = (uint32_t)(b->aa_sy > 0.5f ? b->aa_sy : 1.0f);
        uint32_t x0 = (r[R_SURF_CLIP_X] & 0xFFFFu) * aa_sx;
        uint32_t cw = (r[R_SURF_CLIP_X] >> 16) * aa_sx;
        uint32_t y0 = (r[R_SURF_CLIP_Y] & 0xFFFFu) * aa_sy;
        uint32_t ch = (r[R_SURF_CLIP_Y] >> 16) * aa_sy;
        DkScissor sc = { 0, 0, src_w, src_h };
        if (cw > 0 && ch > 0 && x0 < src_w && y0 < src_h) {
            sc.x = x0;
            sc.y = y0;
            sc.width  = (x0 + cw > src_w) ? (src_w - x0) : cw;
            sc.height = (y0 + ch > src_h) ? (src_h - y0) : ch;
        }
        if (ws_mode != WS_PLACE_NONE) {
            float sx0 = ws_map_x((float)sc.x / (float)aa_sx, ws_mode, ws_k) * (float)aa_sx;
            float sx1 = ws_map_x((float)(sc.x + sc.width) / (float)aa_sx, ws_mode, ws_k) * (float)aa_sx;
            if (sx0 < 0.0f) sx0 = 0.0f;
            if (sx1 > (float)src_w) sx1 = (float)src_w;
            sc.x = (uint32_t)sx0;
            sc.width = (sx1 > sx0) ? (uint32_t)(sx1 - sx0 + 0.5f) : 0u;
        }
        if (rt_w != src_w || rt_h != src_h) {
            float fx = src_w ? (float)rt_w / (float)src_w : 1.0f;
            float fy = src_h ? (float)rt_h / (float)src_h : 1.0f;
            uint32_t nx = (uint32_t)((float)sc.x * fx + 0.5f);
            uint32_t ny = (uint32_t)((float)sc.y * fy + 0.5f);
            uint32_t nw = (uint32_t)((float)sc.width * fx + 0.5f);
            uint32_t nh = (uint32_t)((float)sc.height * fy + 0.5f);
            if (nx > rt_w) nx = rt_w;
            if (ny > rt_h) ny = rt_h;
            if (nx + nw > rt_w) nw = rt_w - nx;
            if (ny + nh > rt_h) nh = rt_h - ny;
            sc.x = nx; sc.y = ny; sc.width = nw; sc.height = nh;
        }
        if (!s_st_sc_valid || memcmp(&sc, &s_st_sc, sizeof sc) != 0) {
            dkCmdBufSetScissors(cb, 0, &sc, 1);
            s_st_sc = sc;
            s_st_sc_valid = 1;
        }
    }

    /* Vertex attributes (compacted to only v0..v15 read by the active vertex shader) */
    uint64_t _dt_vtx0 = armGetSystemTick();
    const VtxLayout *vl = get_vtx_layout(attr_mask);
    if (s_st_attr_mask != attr_mask) {
        DkVtxBufferState vbs = { vl->stride, 0 };
        dkCmdBufBindVtxAttribState(cb, vl->attribs, NV2A_RAW_ATTRS);
        dkCmdBufBindVtxBufferState(cb, &vbs, 1);
        s_st_attr_mask = attr_mask;
    }
    uint32_t vtx_stride = vl->stride;
    uint32_t vtx_sz = b->vertex_count * vtx_stride;
    DkGpuAddr vtx_gpu = 0, idx_gpu = 0;
    void *vtx_cpu = data_alloc(vtx_sz, 16, &vtx_gpu);
    if (!vtx_cpu) return;
    if (b->attr_direct) {
        const uint32_t vc = b->vertex_count;
        const uint32_t na = vl->n_attrs;
        uint8_t *dst_base = (uint8_t *)vtx_cpu;
        for (uint32_t k = 0; k < na; k++) {
            uint32_t a = vl->attr_idx[k];
            uint8_t *dst = dst_base + (k << 4);
            if (!(b->attr_present & (1u << a))) {
#if defined(__aarch64__)
                float32x4_t cv = vld1q_f32(b->attr_const[a]);
                for (uint32_t vi = 0; vi < vc; vi++, dst += vtx_stride)
                    vst1q_f32((float *)dst, cv);
#else
                for (uint32_t vi = 0; vi < vc; vi++, dst += vtx_stride)
                    copy_v4(dst, (const uint8_t *)b->attr_const[a]);
#endif
            } else if (!(b->attr_direct & (1u << a))) {
                const uint8_t *src = (const uint8_t *)b->attrs + (size_t)a * 16u;
                for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += vtx_stride)
                    copy_v4(dst, src);
            } else {
                const uint8_t *src = b->direct[a].ptr;
                const uint32_t stride = b->direct[a].stride;
                const uint32_t sz = b->direct[a].size;
                switch (b->direct[a].type) {
                case 2: /* float */
                    if (sz == 3u) {
                        for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                            const float *fp = (const float *)src;
                            float *dp = (float *)dst;
                            dp[0] = fp[0]; dp[1] = fp[1]; dp[2] = fp[2]; dp[3] = 1.0f;
                        }
                    } else if (sz == 2u) {
                        for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                            const float *fp = (const float *)src;
                            float *dp = (float *)dst;
                            dp[0] = fp[0]; dp[1] = fp[1]; dp[2] = 0.0f; dp[3] = 1.0f;
                        }
                    } else if (sz >= 4u) {
                        for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride)
                            copy_v4(dst, src);
                    } else {
                        for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                            float *dp = (float *)dst;
                            dp[0] = *(const float *)src; dp[1] = 0.0f; dp[2] = 0.0f; dp[3] = 1.0f;
                        }
                    }
                    break;
                case 0: { /* D3DCOLOR: BGRA -> RGBA */
                    const float inv255 = 1.0f / 255.0f;
                    for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                        float *dp = (float *)dst;
                        dp[0] = (float)src[2] * inv255;
                        dp[1] = (float)src[1] * inv255;
                        dp[2] = (float)src[0] * inv255;
                        dp[3] = (float)src[3] * inv255;
                    }
                    break;
                }
                case 4: { /* unsigned byte, normalised */
                    const float inv255 = 1.0f / 255.0f;
                    uint32_t c = sz < 4u ? sz : 4u;
                    for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                        float *dp = (float *)dst;
                        dp[0] = dp[1] = dp[2] = 0.0f; dp[3] = 1.0f;
                        for (uint32_t j = 0; j < c; j++)
                            dp[j] = (float)src[j] * inv255;
                    }
                    break;
                }
                case 1: { /* S1: short, normalised */
                    const float inv32767 = 1.0f / 32767.0f;
                    uint32_t c = sz < 4u ? sz : 4u;
                    for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                        const int16_t *sp = (const int16_t *)src;
                        float *dp = (float *)dst;
                        dp[0] = dp[1] = dp[2] = 0.0f; dp[3] = 1.0f;
                        for (uint32_t j = 0; j < c; j++) {
                            float f = (float)sp[j] * inv32767;
                            dp[j] = f < -1.0f ? -1.0f : f;
                        }
                    }
                    break;
                }
                case 5: { /* S32K: short, as-is */
                    uint32_t c = sz < 4u ? sz : 4u;
                    for (uint32_t vi = 0; vi < vc; vi++, src += stride, dst += vtx_stride) {
                        const int16_t *sp = (const int16_t *)src;
                        float *dp = (float *)dst;
                        dp[0] = dp[1] = dp[2] = 0.0f; dp[3] = 1.0f;
                        for (uint32_t j = 0; j < c; j++)
                            dp[j] = (float)sp[j];
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    } else if (attr_mask == 0xFFFFu) {
        memcpy(vtx_cpu, b->attrs, vtx_sz);
    } else {
        const uint8_t *src = (const uint8_t *)b->attrs;
        uint8_t *dst = (uint8_t *)vtx_cpu;
        const uint32_t vc = b->vertex_count;
        const uint16_t *so = vl->src_off;
        switch (vl->n_attrs) {
        case 1: {
            const uint32_t o0 = so[0];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 16)
                copy_v4(dst, src + o0);
            break;
        }
        case 2: {
            const uint32_t o0 = so[0], o1 = so[1];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 32) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
            }
            break;
        }
        case 3: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 48) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
                copy_v4(dst + 32, src + o2);
            }
            break;
        }
        case 4: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2], o3 = so[3];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 64) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
                copy_v4(dst + 32, src + o2);
                copy_v4(dst + 48, src + o3);
            }
            break;
        }
        case 5: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2], o3 = so[3], o4 = so[4];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 80) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
                copy_v4(dst + 32, src + o2);
                copy_v4(dst + 48, src + o3);
                copy_v4(dst + 64, src + o4);
            }
            break;
        }
        case 6: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2], o3 = so[3], o4 = so[4], o5 = so[5];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 96) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
                copy_v4(dst + 32, src + o2);
                copy_v4(dst + 48, src + o3);
                copy_v4(dst + 64, src + o4);
                copy_v4(dst + 80, src + o5);
            }
            break;
        }
        case 7: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2], o3 = so[3], o4 = so[4], o5 = so[5], o6 = so[6];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 112) {
                copy_v4(dst,      src + o0);
                copy_v4(dst + 16, src + o1);
                copy_v4(dst + 32, src + o2);
                copy_v4(dst + 48, src + o3);
                copy_v4(dst + 64, src + o4);
                copy_v4(dst + 80, src + o5);
                copy_v4(dst + 96, src + o6);
            }
            break;
        }
        case 8: {
            const uint32_t o0 = so[0], o1 = so[1], o2 = so[2], o3 = so[3], o4 = so[4], o5 = so[5], o6 = so[6], o7 = so[7];
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += 128) {
                copy_v4(dst,       src + o0);
                copy_v4(dst + 16,  src + o1);
                copy_v4(dst + 32,  src + o2);
                copy_v4(dst + 48,  src + o3);
                copy_v4(dst + 64,  src + o4);
                copy_v4(dst + 80,  src + o5);
                copy_v4(dst + 96,  src + o6);
                copy_v4(dst + 112, src + o7);
            }
            break;
        }
        default: {
            const uint32_t na = vl->n_attrs;
            for (uint32_t vi = 0; vi < vc; vi++, src += 256, dst += vtx_stride) {
                for (uint32_t ai = 0; ai < na; ai++)
                    copy_v4(dst + (ai << 4), src + so[ai]);
            }
            break;
        }
        }
    }
    s_diag_vtx_bytes += vtx_sz;
    s_diag_vtx_verts += b->vertex_count;
    dkCmdBufBindVtxBuffer(cb, 0, vtx_gpu, vtx_sz);

    uint32_t draw_idx_count = b->index_count;
    const uint32_t *draw_idx_src = b->indices;
    static uint32_t *s_quad_idx = NULL;
    static uint32_t s_quad_cap = 0;
    DkPrimitive prim = DkPrimitive_Triangles;
    switch (b->prim) {
    case 1: prim = DkPrimitive_Points; break;
    case 2: prim = DkPrimitive_Lines; break;
    case 3: prim = DkPrimitive_LineLoop; break;
    case 4: prim = DkPrimitive_LineStrip; break;
    case 5: prim = DkPrimitive_Triangles; break;
    case 6: case 9: prim = DkPrimitive_TriangleStrip; break;
    case 7: case 10: prim = DkPrimitive_TriangleFan; break;
    case 8: {
        uint32_t need = (b->index_count / 4u) * 6u;
        if (need > s_quad_cap) {
            free(s_quad_idx);
            s_quad_cap = need + 1024u;
            s_quad_idx = (uint32_t *)malloc(s_quad_cap * 4u);
        }
        if (s_quad_idx && need) {
            uint32_t m = 0;
            for (uint32_t qi = 0; qi + 3u < b->index_count; qi += 4u) {
                const uint32_t *q = b->indices + qi;
                s_quad_idx[m++] = q[0]; s_quad_idx[m++] = q[1]; s_quad_idx[m++] = q[2];
                s_quad_idx[m++] = q[0]; s_quad_idx[m++] = q[2]; s_quad_idx[m++] = q[3];
            }
            draw_idx_src = s_quad_idx;
            draw_idx_count = m;
        }
        prim = DkPrimitive_Triangles;
        break;
    }
    default: prim = DkPrimitive_Triangles; break;
    }
    int use_u16 = (b->vertex_count <= 65535u);
    uint32_t idx_sz = use_u16 ? (draw_idx_count * 2u) : (draw_idx_count * 4u);
    void *idx_cpu = data_alloc(idx_sz, use_u16 ? 2 : 4, &idx_gpu);
    if (!idx_cpu) return;
    if (use_u16) {
        uint16_t *dst = (uint16_t *)idx_cpu;
        for (uint32_t ii = 0; ii < draw_idx_count; ii++)
            dst[ii] = (uint16_t)draw_idx_src[ii];
        dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint16, idx_gpu);
    } else {
        memcpy(idx_cpu, draw_idx_src, idx_sz);
        dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint32, idx_gpu);
    }
    dkCmdBufDrawIndexed(cb, prim, draw_idx_count, 1, 0, 0, 0);
    s_diag_indices += draw_idx_count;
    if (draw_has_hd) s_diag_hd_draws++;
    s_diag_t_vtx += (armGetSystemTick() - _dt_vtx0);

    /* Replay [wide] side slabs clipped to left/right widescreen wings */
    if (wide0 && !wide0->is_stretch && wide0->slab_count > 0 &&
        ws_mode == WS_PLACE_CENTER && tex0_w > 0 && !tex0_is_rt) {
        s_st_sc_valid = 0;
        uint32_t rt_w = (rt >= 0) ? s_rts[rt].w : b->surface.width;
        uint32_t rt_h = (rt >= 0) ? s_rts[rt].h : b->surface.height;
        uint32_t wing_w = (uint32_t)((float)rt_w * (1.0f - ws_k) * 0.5f + 0.5f);
        uint32_t cx1 = rt_w - wing_w;
        float base_sx = vsu->u_surf[0];
        float base_ox = vsu->u_surf[3];

        /* Precompute anchor vertex span in X and U (attr 0 = pos, attr 9 = tc0) */
        float xmin = 1e30f, xmax = -1e30f, umin = 1e30f, umax = -1e30f;
        for (uint32_t vi = 0; vi < b->vertex_count; vi++) {
            float px = dk_read_attr_x(b, vl, (const uint8_t *)vtx_cpu, 0u, vi);
            float tu = dk_read_attr_x(b, vl, (const uint8_t *)vtx_cpu, 9u, vi) * fsu->u_tscale[0][0];
            if (px < xmin) xmin = px;
            if (px > xmax) xmax = px;
            if (tu < umin) umin = tu;
            if (tu > umax) umax = tu;
        }
        float x_span = xmax - xmin;
        float u_span = umax - umin;
        float dx_ndc_per_texel = 0.0f;
        if (b->xform == 0 && x_span > 1e-3f && u_span > 1e-4f) {
            dx_ndc_per_texel = (x_span / u_span) * base_sx / (float)tex0_w;
        } else {
            /* xform 1/2 (APT 640x480 menus): 640 source texels map to 2*ws_k in NDC.
             * Tile 1 (512px) covers [0..512] and Tile 2 (128px) covers [512..640];
             * dividing by tex0_w (512) pushed -512 slabs off-screen left (< -1.0 NDC). */
            dx_ndc_per_texel = (2.0f * ws_k) / 640.0f;
        }

        for (uint32_t si = 0; si < wide0->slab_count; si++) {
            const Nv2aHdWideSlab *sl = &wide0->slabs[si];
            if (sl->is_inner)
                continue;
            /* Clip to side wings so center 4:3 artwork is never overwritten */
            DkScissor sc_side;
            sc_side.y = 0;
            sc_side.height = rt_h;
            if (sl->offset < 0) {
                sc_side.x = 0;
                sc_side.width = wing_w;
            } else if (sl->offset > 0) {
                sc_side.x = cx1;
                sc_side.width = wing_w;
            } else {
                /* offset 0 non-inner: allow left wing first, then right wing */
                sc_side.x = 0;
                sc_side.width = rt_w;
            }
            if (sc_side.width == 0)
                continue;

            /* Skip slabs completely outside the visible screen NDC [-1, 1] */
            float slab_ox = base_ox + (float)sl->offset * dx_ndc_per_texel;
            if (slab_ox + 2.0f * ws_k < -1.05f || slab_ox > 1.05f)
                continue;

            uint32_t sdesc = wide_slab_get(sl->path);
            if (!sdesc)
                continue;

            DkGpuAddr svsu_gpu = 0;
            VsUniforms *svsu = (VsUniforms *)data_alloc(sizeof(VsUniforms), DK_UNIFORM_BUF_ALIGNMENT, &svsu_gpu);
            if (!svsu)
                break;
            *svsu = *vsu;
            svsu->u_surf[3] = slab_ox;

            DkResHandle stex[4];
            memcpy(stex, tex_handles, sizeof stex);
            stex[0] = dkMakeTextureHandle(sdesc, sampler_index_for(tex0_au, tex0_av));

            dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, svsu_gpu, align_up(sizeof(VsUniforms), DK_UNIFORM_BUF_ALIGNMENT));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 2, stex, 4);
            s_st_tex_valid = 0;
            dkCmdBufSetScissors(cb, 0, &sc_side, 1);
            dkCmdBufDrawIndexed(cb, prim, draw_idx_count, 1, 0, 0, 0);
    s_diag_indices += draw_idx_count;
    if (draw_has_hd) s_diag_hd_draws++;
            s_draws++;
            s_fps_draws++;
        }
        (void)tex0_desc_base;
    }
    s_diag_t_draw += (armGetSystemTick() - _dt0);
    s_draws++;
    s_fps_draws++;
    s_diag_draws_in_frame++;
    if (s_diag_draws_in_frame > s_diag_max_draws_frame)
        s_diag_max_draws_frame = s_diag_draws_in_frame;
}

/* Present a frozen copy of the last game frame with the Mod Menu overlaid.
 * Running this in a loop inside dk_flip() pauses the entire game (fights,
 * animated menus, cutscenes) while keeping menu navigation responsive. */
static void dk_present_mod_menu_frame(int frozen_rt, int frozen_wide, int frozen_do_sf)
{
    begin_cmd_if_needed();
    DkCmdBuf cb = s_cmdbuf[s_cur_slot];
    if (dkQueueIsInErrorState(s_queue)) {
        s_cmd_open = 0;
        return;
    }

    int fb = dkQueueAcquireImage(s_queue, s_swapchain);
    const DkImageView *fbv = &s_fb_views[fb];
    dkCmdBufBindRenderTargets(cb, &fbv, 1, NULL);

    int flip_has_rt = (frozen_rt >= 0 && s_rts[frozen_rt].used);
    if (!flip_has_rt || (!frozen_wide && !frozen_do_sf)) {
        float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        dkCmdBufClearColor(cb, 0, DkColorMask_RGBA, black);
    }

    if (flip_has_rt) {
        DkRasterizerState rs; dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        DkDepthStencilState dss; dkDepthStencilStateDefaults(&dss);
        dss.depthTestEnable = false; dss.depthWriteEnable = false;
        DkColorState cs; dkColorStateDefaults(&cs);
        DkColorWriteState cws; dkColorWriteStateDefaults(&cws);
        dkCmdBufBindRasterizerState(cb, &rs);
        dkCmdBufBindDepthStencilState(cb, &dss);
        dkCmdBufBindColorState(cb, &cs);
        dkCmdBufBindColorWriteState(cb, &cws);

        if (frozen_do_sf) {
            DkViewport vp = { 0.0f, 0.0f, (float)DK_SCREEN_W, (float)DK_SCREEN_H, 0.0f, 1.0f };
            DkScissor sc_full = { 0, 0, DK_SCREEN_W, DK_SCREEN_H };
            DkScissor sc_43   = { (uint32_t)(DK_SCREEN_W / 8), 0, (uint32_t)(DK_SCREEN_W * 3 / 4), DK_SCREEN_H };
            dkCmdBufSetViewports(cb, 0, &vp, 1);
            dkCmdBufSetScissors(cb, 0, &sc_full, 1);
            const DkShader *sh[2] = { &s_blit_vs, &s_blit_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
            DkResHandle hs = dkMakeTextureHandle(s_sf_desc[0], sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

            dkCmdBufSetScissors(cb, 0, &sc_43, 1);
            if (s_rcas_ready && s_rcas_strength > 0.001f) {
                DkGpuAddr ru_gpu = 0;
                RcasUniforms *ru = (RcasUniforms *)data_alloc(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT, &ru_gpu);
                if (ru) {
                    ru->params[0] = s_rcas_con;
                    ru->params[1] = ru->params[2] = ru->params[3] = 0.0f;
                    const DkShader *rsh[2] = { &s_blit_vs, &s_rcas_fs };
                    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, rsh, 2);
                    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, ru_gpu, align_up(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT));
                }
            }
            hs = dkMakeTextureHandle(s_rts[frozen_rt].desc_idx, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        } else {
            float dst_w = frozen_wide ? (float)DK_SCREEN_W : ((float)DK_SCREEN_H * 4.0f / 3.0f);
            float dst_x = ((float)DK_SCREEN_W - dst_w) * 0.5f;
            DkViewport vp = { dst_x, 0.0f, dst_w, (float)DK_SCREEN_H, 0.0f, 1.0f };
            DkScissor sc = { (uint32_t)dst_x, 0, (uint32_t)dst_w, DK_SCREEN_H };
            dkCmdBufSetViewports(cb, 0, &vp, 1);
            dkCmdBufSetScissors(cb, 0, &sc, 1);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            int use_pp = 0;
            if (s_rcas_ready && s_rcas_strength > 0.001f) {
                DkGpuAddr ru_gpu = 0;
                RcasUniforms *ru = (RcasUniforms *)data_alloc(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT, &ru_gpu);
                if (ru) {
                    ru->params[0] = s_rcas_con;
                    ru->params[1] = ru->params[2] = ru->params[3] = 0.0f;
                    const DkShader *rsh[2] = { &s_blit_vs, &s_rcas_fs };
                    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, rsh, 2);
                    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, ru_gpu, align_up(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT));
                    use_pp = 1;
                }
            }
            if (!use_pp) {
                const DkShader *sh[2] = { &s_blit_vs, &s_blit_fs };
                dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
            }
            DkResHandle h = dkMakeTextureHandle(s_rts[frozen_rt].desc_idx, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        }
    }

    if (s_samplers_dirty) {
        s_samplers_dirty = 0;
        for (uint32_t u = 0; u < 4; u++)
            for (uint32_t v = 0; v < 4; v++)
                init_sampler_desc(u * 4 + v, map_wrap(u + 1), map_wrap(v + 1));
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Descriptors);
    }

    if (s_menu_ready) {
        const uint32_t *mpx = defjam_mod_menu_render_if_dirty();
        if (mpx && s_menu_stage_cpu) {
            memcpy(s_menu_stage_cpu, mpx, (size_t)MENU_W * MENU_H * 4u);
            DkCopyBuf msrc = { s_menu_stage_gpu, 0, 0 };
            DkImageRect mdst = { 0, 0, 0, MENU_W, MENU_H, 1 };
            dkCmdBufCopyBufferToImage(cb, &msrc, &s_menu_view, &mdst, 0);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
        }
        float fit_w = (float)DK_SCREEN_W * 0.92f;
        float fit_h = fit_w * ((float)MENU_H / (float)MENU_W);
        if (fit_h > (float)DK_SCREEN_H * 0.92f) {
            fit_h = (float)DK_SCREEN_H * 0.92f;
            fit_w = fit_h * ((float)MENU_W / (float)MENU_H);
        }
        float mx = ((float)DK_SCREEN_W - fit_w) * 0.5f;
        float my = ((float)DK_SCREEN_H - fit_h) * 0.5f;
        DkViewport mvp = { mx, my, fit_w, fit_h, 0.0f, 1.0f };
        DkScissor msc = { (uint32_t)mx, (uint32_t)my, (uint32_t)fit_w, (uint32_t)fit_h };
        dkCmdBufSetViewports(cb, 0, &mvp, 1);
        dkCmdBufSetScissors(cb, 0, &msc, 1);
        const DkShader *msh[2] = { &s_blit_vs, &s_ovl_fs };
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, msh, 2);
        DkResHandle mhd = dkMakeTextureHandle(s_menu_desc, sampler_index_for(3, 3));
        dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &mhd, 1);
        DkColorState mcs; dkColorStateDefaults(&mcs);
        dkColorStateSetBlendEnable(&mcs, 0, true);
        dkCmdBufBindColorState(cb, &mcs);
        DkBlendState mbs; dkBlendStateDefaults(&mbs);
        mbs.colorBlendOp = mbs.alphaBlendOp = DkBlendOp_Add;
        mbs.srcColorBlendFactor = mbs.srcAlphaBlendFactor = DkBlendFactor_SrcAlpha;
        mbs.dstColorBlendFactor = mbs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;
        dkCmdBufBindBlendStates(cb, 0, &mbs, 1);
        dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
    }

    dkCmdBufSignalFence(cb, &s_fence[s_cur_slot], false);
    DkCmdList cl = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(s_queue, cl);
    if (!dkQueueIsInErrorState(s_queue)) {
        dkQueuePresentImage(s_queue, s_swapchain, fb);
        s_slot_in_flight[s_cur_slot] = 1;
        s_cur_slot = (s_cur_slot + 1) % DK_NUM_SLOTS;
    }
    s_cmd_open = 0;
    s_cur_rt = -1;
    s_st_tex_valid = 0;
}

static void dk_flip(void)
{
    if (!dk_init()) return;
    begin_cmd_if_needed();
    DkCmdBuf cb = s_cmdbuf[s_cur_slot];

    if (dkQueueIsInErrorState(s_queue)) {
        static int s_err_logged = 0;
        if (!s_err_logged) {
            s_err_logged = 1;
            fprintf(stderr, "[nv2a_dk][DIAG] queue IN ERROR STATE before acquire! frame=%llu draws=%llu last_rt=%d slot=%d\n",
                    (unsigned long long)s_frame, (unsigned long long)s_draws, s_last_rt, s_cur_slot);
            fflush(stderr);
        }
        return;
    }

    int diag = (s_frame < 3);
    if (diag) {
        fprintf(stderr, "[nv2a_dk][DIAG] flip enter frame=%llu draws=%llu last_rt=%d slot=%d ovl=%d\n",
                (unsigned long long)s_frame, (unsigned long long)s_draws, s_last_rt, s_cur_slot, s_ovl_enabled);
        fflush(stderr);
    }

    uint64_t _acq0 = armGetSystemTick();
    int fb = dkQueueAcquireImage(s_queue, s_swapchain);
    s_diag_t_acq += (armGetSystemTick() - _acq0);
    if (s_ts_cpu) {
        DkGpuAddr a1 = s_ts_gpu + (uint32_t)((s_cur_slot * 3 + 1) * sizeof(DkTsReport));
        dkCmdBufReportCounter(cb, DkCounter_Timestamp, a1);
    }
    const DkImageView *fbv = &s_fb_views[fb];
    dkCmdBufBindRenderTargets(cb, &fbv, 1, NULL);

    /* Present last rendered Xbox surface scaled to 1280x720 (4:3 or 16:9 widescreen) */
    dk_state_cache_invalidate();
    nv2a_ws_on_flip();
    int flip_has_rt = (s_last_rt >= 0 && s_rts[s_last_rt].used);
    int wide = 0, want_sf = 0, do_sf = 0;
    if (flip_has_rt) {
        wide = (nv2a_ws_get_k() < 0.999f);
        want_sf = nv2a_ws_want_side_fill();
        do_sf = wide && s_sf_ready && want_sf && !s_rts[s_last_rt].has_wide;
    }
    if (!flip_has_rt || (!wide && !do_sf)) {
        float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        dkCmdBufClearColor(cb, 0, DkColorMask_RGBA, black);
    }
    if (flip_has_rt) {
        if (want_sf) {
            static uint32_t s_sf_logs = 0;
            if (s_sf_logs < 8) {
                s_sf_logs++;
                fprintf(stderr, "[nv2a_dk][SF] #%u rt=%d has_wide=%d do_sf=%d clr_frame=%u draws_frame=%u\n",
                        s_sf_logs, s_last_rt, s_rts[s_last_rt].has_wide, do_sf,
                        s_diag_clears_frame, s_diag_draws_in_frame);
            }
        }
        DkRasterizerState rs; dkRasterizerStateDefaults(&rs);
        rs.cullMode = DkFace_None;
        DkDepthStencilState dss; dkDepthStencilStateDefaults(&dss);
        dss.depthTestEnable = false; dss.depthWriteEnable = false;
        DkColorState cs; dkColorStateDefaults(&cs);
        DkColorWriteState cws; dkColorWriteStateDefaults(&cws);
        dkCmdBufBindRasterizerState(cb, &rs);
        dkCmdBufBindDepthStencilState(cb, &dss);
        dkCmdBufBindColorState(cb, &cs);
        dkCmdBufBindColorWriteState(cb, &cws);

        if (do_sf) {
            DkViewport svp = { 0.0f, 0.0f, (float)SF_W, (float)SF_H, 0.0f, 1.0f };
            DkScissor  ssc = { 0, 0, SF_W, SF_H };
            const DkImageView *sf0 = &s_sf_view[0], *sf1 = &s_sf_view[1];
            DkResHandle hs;

            /* Pass 1: 4x4 box downsample of 4:3 content -> 64x36 ping */
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            dkCmdBufBindRenderTargets(cb, &sf0, 1, NULL);
            dkCmdBufSetViewports(cb, 0, &svp, 1);
            dkCmdBufSetScissors(cb, 0, &ssc, 1);
            const DkShader *sh_dn[2] = { &s_blit_vs, &s_sf_down_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh_dn, 2);
            hs = dkMakeTextureHandle(s_rts[s_last_rt].desc_idx, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

            /* Pass 2: Horizontal 9-tap Gaussian -> 64x36 pong */
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            dkCmdBufBindRenderTargets(cb, &sf1, 1, NULL);
            const DkShader *sh_h[2] = { &s_blit_vs, &s_sf_blur_h_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh_h, 2);
            hs = dkMakeTextureHandle(s_sf_desc[0], sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

            /* Pass 3: Vertical 9-tap Gaussian + eq(brightness, sat) -> 64x36 ping */
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            dkCmdBufBindRenderTargets(cb, &sf0, 1, NULL);
            const DkShader *sh_v[2] = { &s_blit_vs, &s_sf_blur_v_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh_v, 2);
            hs = dkMakeTextureHandle(s_sf_desc[1], sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

            /* Restore main swapchain target and composite blurred sides + sharp 4:3 center */
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            dkCmdBufBindRenderTargets(cb, &fbv, 1, NULL);
            DkViewport vp = { 0.0f, 0.0f, (float)DK_SCREEN_W, (float)DK_SCREEN_H, 0.0f, 1.0f };
            DkScissor  sc_full = { 0, 0, DK_SCREEN_W, DK_SCREEN_H };
            DkScissor  sc_43   = { (uint32_t)(DK_SCREEN_W / 8), 0, (uint32_t)(DK_SCREEN_W * 3 / 4), DK_SCREEN_H };
            dkCmdBufSetViewports(cb, 0, &vp, 1);
            dkCmdBufSetScissors(cb, 0, &sc_full, 1);
            const DkShader *sh[2] = { &s_blit_vs, &s_blit_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
            hs = dkMakeTextureHandle(s_sf_desc[0], sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);

            dkCmdBufSetScissors(cb, 0, &sc_43, 1);
            if (s_fxaa_ready && s_fxaa_enabled) {
                const DkShader *fsh[2] = { &s_blit_vs, &s_fxaa_fs };
                dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, fsh, 2);
            } else if (s_rcas_ready && s_rcas_strength > 0.001f) {
                DkGpuAddr ru_gpu = 0;
                RcasUniforms *ru = (RcasUniforms *)data_alloc(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT, &ru_gpu);
                if (ru) {
                    ru->params[0] = s_rcas_con;
                    ru->params[1] = ru->params[2] = ru->params[3] = 0.0f;
                    const DkShader *rsh[2] = { &s_blit_vs, &s_rcas_fs };
                    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, rsh, 2);
                    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, ru_gpu, align_up(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT));
                }
            }
            hs = dkMakeTextureHandle(s_rts[s_last_rt].desc_idx, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &hs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        } else {
            float dst_w = wide ? (float)DK_SCREEN_W : ((float)DK_SCREEN_H * 4.0f / 3.0f);
            float dst_x = ((float)DK_SCREEN_W - dst_w) * 0.5f;
            DkViewport vp = { dst_x, 0.0f, dst_w, (float)DK_SCREEN_H, 0.0f, 1.0f };
            DkScissor sc = { (uint32_t)dst_x, 0, (uint32_t)dst_w, DK_SCREEN_H };
            dkCmdBufSetViewports(cb, 0, &vp, 1);
            dkCmdBufSetScissors(cb, 0, &sc, 1);

            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
            int use_pp = 0;
            if (s_fxaa_ready && s_fxaa_enabled) {
                const DkShader *fsh[2] = { &s_blit_vs, &s_fxaa_fs };
                dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, fsh, 2);
                use_pp = 1;
            } else if (s_rcas_ready && s_rcas_strength > 0.001f) {
                DkGpuAddr ru_gpu = 0;
                RcasUniforms *ru = (RcasUniforms *)data_alloc(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT, &ru_gpu);
                if (ru) {
                    ru->params[0] = s_rcas_con;
                    ru->params[1] = ru->params[2] = ru->params[3] = 0.0f;
                    const DkShader *rsh[2] = { &s_blit_vs, &s_rcas_fs };
                    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, rsh, 2);
                    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, ru_gpu, align_up(sizeof(RcasUniforms), DK_UNIFORM_BUF_ALIGNMENT));
                    use_pp = 1;
                }
            }
            if (!use_pp) {
                const DkShader *sh[2] = { &s_blit_vs, &s_blit_fs };
                dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
            }
            DkResHandle h = dkMakeTextureHandle(s_rts[s_last_rt].desc_idx, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        }
    }

    /* Voice subtitles overlay (UTF-8, drawn only when a line is active) */
    if (s_sub_ready) {
        char sub_text[256];
        if (pc_speech_subs_current(sub_text, sizeof sub_text) && sub_text[0]) {
            if (strcmp(sub_text, s_sub_last) != 0) {
                snprintf(s_sub_last, sizeof s_sub_last, "%s", sub_text);
                sub_rasterize(sub_text);
                DkGpuAddr sgpu = 0;
                void *scpu = data_alloc(sizeof s_sub_pixels, 256, &sgpu);
                if (scpu) {
                    memcpy(scpu, s_sub_pixels, sizeof s_sub_pixels);
                    DkCopyBuf src = { sgpu, 0, 0 };
                    DkImageRect dst = { 0, 0, 0, SUB_W, SUB_H, 1 };
                    dkCmdBufCopyBufferToImage(cb, &src, &s_sub_view, &dst, 0);
                    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
                }
            }
            float scale = (float)DK_SCREEN_W / 640.0f;
            float sw = (float)SUB_W * scale;
            float sh = (float)SUB_H * scale;
            if (sw > (float)DK_SCREEN_W - 32.0f) {
                float fit = ((float)DK_SCREEN_W - 32.0f) / sw;
                sw *= fit; sh *= fit;
            }
            float sx = ((float)DK_SCREEN_W - sw) * 0.5f;
            float sy = (float)DK_SCREEN_H - sh - 24.0f;
            DkViewport svp = { sx, sy, sw, sh, 0.0f, 1.0f };
            DkScissor ssc = { (uint32_t)sx, (uint32_t)sy, (uint32_t)sw, (uint32_t)sh };
            dkCmdBufSetViewports(cb, 0, &svp, 1);
            dkCmdBufSetScissors(cb, 0, &ssc, 1);
            const DkShader *ssh[2] = { &s_blit_vs, &s_ovl_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, ssh, 2);
            DkResHandle shd = dkMakeTextureHandle(s_sub_desc, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &shd, 1);
            DkColorState scs; dkColorStateDefaults(&scs);
            dkColorStateSetBlendEnable(&scs, 0, true);
            dkCmdBufBindColorState(cb, &scs);
            DkBlendState sbs; dkBlendStateDefaults(&sbs);
            sbs.colorBlendOp = sbs.alphaBlendOp = DkBlendOp_Add;
            sbs.srcColorBlendFactor = sbs.srcAlphaBlendFactor = DkBlendFactor_SrcAlpha;
            sbs.dstColorBlendFactor = sbs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;
            dkCmdBufBindBlendStates(cb, 0, &sbs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        } else {
            s_sub_last[0] = '\0';
        }
    }

    /* FPS overlay (toggle: L + R + D-Pad Down) */
    if (s_ovl_ready) {
        ovl_poll_toggle();
        uint64_t now_ovl = armGetSystemTick();
        s_ovl_frames++;
        double dt_ovl = (double)(now_ovl - s_ovl_t0) / 19200000.0;
        if (dt_ovl >= 0.25) {
            s_ovl_fps = (float)(s_ovl_frames / dt_ovl);
            s_ovl_ms = s_ovl_fps > 0.01f ? (1000.0f / s_ovl_fps) : 0.0f;
            snprintf(s_ovl_text, sizeof s_ovl_text, "%.1f FPS %.1fms", s_ovl_fps, s_ovl_ms);
            s_ovl_t0 = now_ovl;
            s_ovl_frames = 0;
            s_ovl_dirty = 1;
        }
        if (s_ovl_enabled) {
            if (s_ovl_dirty) {
                uint32_t fg = (s_ovl_fps >= 55.0f) ? 0xFF50FF50u : /* green */
                              (s_ovl_fps >= 30.0f) ? 0xFF30E0FFu : /* yellow (ABGR) */
                                                     0xFF4040FFu;  /* red (ABGR) */
                ovl_rasterize(s_ovl_text, fg);
                DkGpuAddr ogpu = 0;
                void *ocpu = data_alloc(sizeof s_ovl_pixels, 256, &ogpu);
                if (ocpu) {
                    memcpy(ocpu, s_ovl_pixels, sizeof s_ovl_pixels);
                    DkCopyBuf src = { ogpu, 0, 0 };
                    DkImageRect dst = { 0, 0, 0, OVL_W, OVL_H, 1 };
                    dkCmdBufCopyBufferToImage(cb, &src, &s_ovl_view, &dst, 0);
                    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
                }
                s_ovl_dirty = 0;
            }
            const float ox = 16.0f, oy = 16.0f;
            const float ow = (float)(OVL_W * 2), oh = (float)(OVL_H * 2);
            DkViewport vp = { ox, oy, ow, oh, 0.0f, 1.0f };
            DkScissor sc = { (uint32_t)ox, (uint32_t)oy, (uint32_t)ow, (uint32_t)oh };
            dkCmdBufSetViewports(cb, 0, &vp, 1);
            dkCmdBufSetScissors(cb, 0, &sc, 1);
            const DkShader *osh[2] = { &s_blit_vs, &s_ovl_fs };
            dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, osh, 2);
            DkResHandle ohd = dkMakeTextureHandle(s_ovl_desc, sampler_index_for(3, 3));
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &ohd, 1);
            DkColorState ocs; dkColorStateDefaults(&ocs);
            dkColorStateSetBlendEnable(&ocs, 0, true);
            dkCmdBufBindColorState(cb, &ocs);
            DkBlendState obs; dkBlendStateDefaults(&obs);
            obs.colorBlendOp = obs.alphaBlendOp = DkBlendOp_Add;
            obs.srcColorBlendFactor = obs.srcAlphaBlendFactor = DkBlendFactor_SrcAlpha;
            obs.dstColorBlendFactor = obs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;
            dkCmdBufBindBlendStates(cb, 0, &obs, 1);
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
        }
    }

    /* Apply live AF / LOD bias sampler changes safely on the render thread */
    if (s_samplers_dirty) {
        s_samplers_dirty = 0;
        for (uint32_t u = 0; u < 4; u++)
            for (uint32_t v = 0; v < 4; v++)
                init_sampler_desc(u * 4 + v, map_wrap(u + 1), map_wrap(v + 1));
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Descriptors);
    }

    /* Switch Mod Menu overlay (hold Minus 1s) */
    if (s_menu_ready && defjam_mod_menu_is_open()) {
        const uint32_t *mpx = defjam_mod_menu_render_if_dirty();
        if (mpx && s_menu_stage_cpu) {
            memcpy(s_menu_stage_cpu, mpx, (size_t)MENU_W * MENU_H * 4u);
            DkCopyBuf msrc = { s_menu_stage_gpu, 0, 0 };
            DkImageRect mdst = { 0, 0, 0, MENU_W, MENU_H, 1 };
            dkCmdBufCopyBufferToImage(cb, &msrc, &s_menu_view, &mdst, 0);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
        }
        float fit_w = (float)DK_SCREEN_W * 0.92f;
        float fit_h = fit_w * ((float)MENU_H / (float)MENU_W);
        if (fit_h > (float)DK_SCREEN_H * 0.92f) {
            fit_h = (float)DK_SCREEN_H * 0.92f;
            fit_w = fit_h * ((float)MENU_W / (float)MENU_H);
        }
        float mx = ((float)DK_SCREEN_W - fit_w) * 0.5f;
        float my = ((float)DK_SCREEN_H - fit_h) * 0.5f;
        DkViewport mvp = { mx, my, fit_w, fit_h, 0.0f, 1.0f };
        DkScissor msc = { (uint32_t)mx, (uint32_t)my, (uint32_t)fit_w, (uint32_t)fit_h };
        dkCmdBufSetViewports(cb, 0, &mvp, 1);
        dkCmdBufSetScissors(cb, 0, &msc, 1);
        const DkShader *msh[2] = { &s_blit_vs, &s_ovl_fs };
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, msh, 2);
        DkResHandle mhd = dkMakeTextureHandle(s_menu_desc, sampler_index_for(3, 3));
        dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &mhd, 1);
        DkColorState mcs; dkColorStateDefaults(&mcs);
        dkColorStateSetBlendEnable(&mcs, 0, true);
        dkCmdBufBindColorState(cb, &mcs);
        DkBlendState mbs; dkBlendStateDefaults(&mbs);
        mbs.colorBlendOp = mbs.alphaBlendOp = DkBlendOp_Add;
        mbs.srcColorBlendFactor = mbs.srcAlphaBlendFactor = DkBlendFactor_SrcAlpha;
        mbs.dstColorBlendFactor = mbs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;
        dkCmdBufBindBlendStates(cb, 0, &mbs, 1);
        dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, 0, 0);
    }

    if (s_ts_cpu) {
        DkGpuAddr a2 = s_ts_gpu + (uint32_t)((s_cur_slot * 3 + 2) * sizeof(DkTsReport));
        dkCmdBufReportCounter(cb, DkCounter_Timestamp, a2);
        s_slot_has_ts[s_cur_slot] = 1;
    }
    dkCmdBufSignalFence(cb, &s_fence[s_cur_slot], false);
    DkCmdList cl = dkCmdBufFinishList(cb);
    uint64_t _pr0 = armGetSystemTick();
    dkQueueSubmitCommands(s_queue, cl);
    if (diag) {
        dkQueueWaitIdle(s_queue);
        char dmsg[160];
        snprintf(dmsg, sizeof dmsg, "after submit+waitIdle frame=%llu fb=%d draws=%llu last_rt=%d err=%d",
                 (unsigned long long)s_frame, fb, (unsigned long long)s_draws, s_last_rt, (int)dkQueueIsInErrorState(s_queue));
        dk_diag_log(dmsg);
    }
    if (dkQueueIsInErrorState(s_queue)) {
        dk_diag_log("SKIP present: queue in error state!");
        s_cmd_open = 0;
        s_cur_rt = -1;
        return;
    }
    dkQueuePresentImage(s_queue, s_swapchain, fb);
    s_diag_t_pres += (armGetSystemTick() - _pr0);
    if (diag) {
        int err = (int)dkQueueIsInErrorState(s_queue);
        fprintf(stderr, "[nv2a_dk][FLIP#%llu] fb=%d draws=%llu last_rt=%d (va=%08X %ux%u d=%u) err=%d\n",
                (unsigned long long)s_frame, fb, (unsigned long long)s_draws, s_last_rt,
                s_last_rt >= 0 ? s_rts[s_last_rt].color_va : 0,
                s_last_rt >= 0 ? s_rts[s_last_rt].w : 0,
                s_last_rt >= 0 ? s_rts[s_last_rt].h : 0,
                s_last_rt >= 0 ? s_rts[s_last_rt].desc_idx : 0,
                err);
    }
    if (s_last_rt != s_diag_prev_flip_rt) {
        s_diag_flip_rt_changes++;
        s_diag_prev_flip_rt = s_last_rt;
    }
    s_diag_draws_in_frame = 0;
    s_diag_clears_frame = 0;
    s_slot_in_flight[s_cur_slot] = 1;
    s_cmd_open = 0;
    s_cur_rt = -1;
    s_st_tex_valid = 0;
    s_cur_slot = (s_cur_slot + 1) % DK_NUM_SLOTS;
    s_frame++;
    s_fps_frames++;

    /* Pause the game while the Mod Menu is open, keeping the frozen frame on screen */
    if (s_menu_ready && defjam_mod_menu_is_open()) {
        int frozen_rt = s_last_rt;
        int frozen_wide = wide;
        int frozen_do_sf = do_sf;
        while (defjam_mod_menu_is_open() && !dkQueueIsInErrorState(s_queue)) {
            ovl_poll_toggle();
            if (defjam_mod_menu_restart_requested()) {
                fprintf(stderr, "[MODMENU] dk_flip: waiting for GPU idle before restart...\n");
                fflush(stderr);
                if (s_queue)
                    dkQueueWaitIdle(s_queue);
                s_dk_idle_for_restart = 1;
                fprintf(stderr, "[MODMENU] dk_flip: GPU idle, parked for main-thread restart\n");
                fflush(stderr);
                for (;;)
                    svcSleepThread(50000000ULL);
            }
            if (!defjam_mod_menu_is_open())
                break;
            dk_present_mod_menu_frame(frozen_rt, frozen_wide, frozen_do_sf);
        }
        s_last_rt = frozen_rt;
    }

    if (s_fps_log) {
        static uint64_t s_prev_pres_tick = 0;
        static uint32_t s_pace_gt18 = 0, s_pace_gt20 = 0, s_pace_gt25 = 0, s_pace_gt33 = 0;
        static uint32_t s_hist[8] = {0}; /* <15, 15-16, 16-17.5, 17.5-18.5, 18.5-20, 20-25, 25-33, >33 */
        static double s_pace_max_ms = 0.0, s_pace_min_ms = 9999.0;
        uint64_t now = armGetSystemTick();
        if (s_prev_pres_tick) {
            double fms = (double)(now - s_prev_pres_tick) / 19200.0;
            if (fms > s_pace_max_ms) s_pace_max_ms = fms;
            if (fms < s_pace_min_ms) s_pace_min_ms = fms;
            if      (fms < 15.0) s_hist[0]++;
            else if (fms < 16.0) s_hist[1]++;
            else if (fms < 17.5) s_hist[2]++;
            else if (fms < 18.5) s_hist[3]++;
            else if (fms < 20.0) s_hist[4]++;
            else if (fms < 25.0) s_hist[5]++;
            else if (fms < 33.0) s_hist[6]++;
            else                 s_hist[7]++;
            if (fms > 18.0) s_pace_gt18++;
            if (fms > 20.0) s_pace_gt20++;
            if (fms > 25.0) s_pace_gt25++;
            if (fms > 33.0) s_pace_gt33++;
        }
        s_prev_pres_tick = now;
        double dt = (double)(now - s_fps_t0) / 19200000.0;
        if (dt >= 10.0) {
            int rt_cnt = 0;
            for (int k = 0; k < DK_MAX_RT; k++) if (s_rts[k].used) rt_cnt++;
            fprintf(stderr, "[nv2a_dk] %.1f fps, %.0f draws/s, hdtex=%s(%u)\n",
                    s_fps_frames / dt, s_fps_draws / dt,
                    nv2a_hdtex_enabled() ? "on" : "off", nv2a_hdtex_entry_count());
            {
                uint32_t hf = 0, hp = 0, ht = 0, hu = 0, ho = 0, hm = 0;
                uint32_t aq_req = 0, aq_done = 0;
                if (s_hd_async_on) {
                    mutexLock(&s_hd_mtx);
                    aq_req  = (uint32_t)(s_hd_req_tail - s_hd_req_head);
                    aq_done = (uint32_t)(s_hd_done_tail - s_hd_done_head);
                    mutexUnlock(&s_hd_mtx);
                }
                nv2a_hdtex_stats(&hf, &hp, &ht, &hu, &ho, &hm);
                fprintf(stderr, "[nv2a_dk][HDTEX-STAT] fighters=%u portraits=%u tex=%u ui=%u other=%u miss=%u async_up=%u(%.1fms) q=%u/%u\n",
                        hf, hp, ht, hu, ho, hm, s_diag_async_up_cnt, s_diag_async_up_ticks / 19200.0, aq_req, aq_done);
                s_diag_async_up_cnt = 0;
                s_diag_async_up_ticks = 0;
            }
            fprintf(stderr, "[nv2a_dk][DIAG] data_peak=%.1f/%.1fMB data_fail=%u shd_fail=%u vsh_miss=%u psh_miss=%u tex_fail=%u qerr=%u\n",
                    s_diag_data_peak / (1024.0 * 1024.0), DK_DATA_SLOT_SZ / (1024.0 * 1024.0),
                    s_diag_data_fail, s_diag_shd_fail, s_diag_vsh_miss, s_diag_psh_miss,
                    s_diag_tex_fail, s_diag_qerr);
            fprintf(stderr, "[nv2a_dk][DIAG] rts=%d rt_sw=%u flip_rt=%d(%08X %ux%u) flip_chg=%u max_drw=%u clr=%u tex_up=%u tex_hit=%u\n",
                    rt_cnt, s_diag_rt_switches, s_last_rt,
                    s_last_rt >= 0 ? s_rts[s_last_rt].color_va : 0,
                    s_last_rt >= 0 ? s_rts[s_last_rt].w : 0,
                    s_last_rt >= 0 ? s_rts[s_last_rt].h : 0,
                    s_diag_flip_rt_changes, s_diag_max_draws_frame, s_diag_clears_tot,
                    s_diag_tex_uploads, s_diag_tex_hits);
            fprintf(stderr, "[WS-STAT] k=%.3f hud=%d/%d sf=%d xf=%u/%u/%u cls=N:%u/C:%u/L:%u/R:%u rtq=%u\n",
                    nv2a_ws_get_k(), nv2a_ws_get_hud_frames(), nv2a_ws_get_hud_bottom(),
                    nv2a_ws_want_side_fill(),
                    s_ws_st_xf[0], s_ws_st_xf[1], s_ws_st_xf[2],
                    s_ws_st_cls[0], s_ws_st_cls[1], s_ws_st_cls[2], s_ws_st_cls[3],
                    s_ws_st_rt_quad);
            s_ws_st_xf[0] = s_ws_st_xf[1] = s_ws_st_xf[2] = 0;
            s_ws_st_cls[0] = s_ws_st_cls[1] = s_ws_st_cls[2] = s_ws_st_cls[3] = 0;
            s_ws_st_rt_quad = 0;
            fprintf(stderr, "[nv2a_dk][PROF] ms/10s: vsh=%.0f psh=%.0f vsc=%.0f tex=%.0f vtx=%.0f tot=%.0f\n",
                    s_diag_t_vsh / 19200.0, s_diag_t_psh / 19200.0,
                    s_diag_t_vsc / 19200.0, s_diag_t_tex / 19200.0,
                    s_diag_t_vtx / 19200.0, s_diag_t_draw / 19200.0);
            {
                double wall_ms = dt * 1000.0;
                double fence_ms = s_diag_t_fence / 19200.0;
                double acq_ms = s_diag_t_acq / 19200.0;
                double pres_ms = s_diag_t_pres / 19200.0;
                double draw_ms = s_diag_t_draw / 19200.0;
                double out_ms = wall_ms - (fence_ms + acq_ms + pres_ms + draw_ms);
                fprintf(stderr, "[nv2a_dk][WAIT] ms: fence=%.0f acq=%.0f pres=%.0f draw=%.0f outside=%.0f wall=%.0f\n",
                        fence_ms, acq_ms, pres_ms, draw_ms, out_ms, wall_ms);
            }
            fprintf(stderr, "[nv2a_dk][PACE] >18=%u >20=%u >25=%u >33=%u max=%.2fms\n",
                    s_pace_gt18, s_pace_gt20, s_pace_gt25, s_pace_gt33, s_pace_max_ms);
            fprintf(stderr, "[nv2a_dk][HIST] <15=%u 15-16=%u 16-17.5=%u 17.5-18.5=%u 18.5-20=%u 20-25=%u 25-33=%u >33=%u min=%.2f max=%.2f\n",
                    s_hist[0], s_hist[1], s_hist[2], s_hist[3], s_hist[4], s_hist[5], s_hist[6], s_hist[7],
                    s_pace_min_ms < 9998.0 ? s_pace_min_ms : 0.0, s_pace_max_ms);
            memset(s_hist, 0, sizeof s_hist);
            s_pace_min_ms = 9999.0;
            s_pace_gt18 = s_pace_gt20 = s_pace_gt25 = s_pace_gt33 = 0;
            s_pace_max_ms = 0.0;
            if (s_diag_gpu_frames) {
                double sc_ms = s_diag_gpu_scene_ns / 1e6;
                double fl_ms = s_diag_gpu_flip_ns / 1e6;
                double tot_ms = s_diag_gpu_tot_ns / 1e6;
                double avg_ms = tot_ms / s_diag_gpu_frames;
                double fl_avg = fl_ms / s_diag_gpu_frames;
                double max_ms = s_diag_gpu_max_ns / 1e6;
                fprintf(stderr, "[nv2a_dk][GPU] frames=%u avg=%.2fms max=%.2fms scene=%.0fms flip=%.0fms(%.2fms/f) tot=%.0fms\n",
                        s_diag_gpu_frames, avg_ms, max_ms, sc_ms, fl_ms, fl_avg, tot_ms);
            } else {
                fprintf(stderr, "[nv2a_dk][GPU] frames=0 (no ts samples)\n");
            }
            {
                u64 mem_tot = 0, mem_used = 0;
                svcGetInfo(&mem_tot, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
                svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
                fprintf(stderr, "[nv2a_dk][DATA] ring=%.1fMB/s vtx=%.1fMB/s(%.0fB/v) vsc=%.1fMB/s idx=%.0f/s hd_drw=%u img=%.0f/%uMB ev=%u ram=%llu/%lluMB\n",
                        (s_diag_data_bytes / (1024.0 * 1024.0)) / dt,
                        (s_diag_vtx_bytes / (1024.0 * 1024.0)) / dt,
                        s_diag_vtx_verts ? ((double)s_diag_vtx_bytes / (double)s_diag_vtx_verts) : 0.0,
                        (s_diag_vsc_bytes / (1024.0 * 1024.0)) / dt,
                        s_diag_indices / dt, s_diag_hd_draws,
                        s_img_cursor / (1024.0 * 1024.0),
                        DK_IMG_POOL_SZ / (1024u * 1024u),
                        s_diag_img_evicts,
                        (unsigned long long)(mem_used / (1024u * 1024u)),
                        (unsigned long long)(mem_tot / (1024u * 1024u)));
            }
            s_diag_data_fail = s_diag_data_peak = s_diag_tex_fail = 0;
            s_diag_shd_fail = s_diag_vsh_miss = s_diag_psh_miss = 0;
            s_diag_qerr = s_diag_rt_switches = s_diag_flip_rt_changes = 0;
            s_diag_max_draws_frame = s_diag_clears_tot = 0;
            s_diag_tex_uploads = s_diag_tex_hits = 0;
            s_diag_t_vsh = s_diag_t_psh = s_diag_t_vsc = s_diag_t_tex = s_diag_t_vtx = s_diag_t_draw = 0;
            s_diag_t_fence = s_diag_t_acq = s_diag_t_pres = 0;
            s_diag_data_bytes = s_diag_vsc_bytes = s_diag_indices = 0;
            s_diag_vtx_bytes = s_diag_vtx_verts = 0;
            s_diag_hd_draws = s_diag_img_evicts = 0;
            s_diag_gpu_scene_ns = s_diag_gpu_flip_ns = s_diag_gpu_tot_ns = s_diag_gpu_max_ns = 0;
            s_diag_gpu_frames = 0;
            s_fps_t0 = now;
            s_fps_frames = 0;
            s_fps_draws = 0;
        }
    }
}

static const Nv2aBackend s_backend_dk = {
    .clear    = dk_clear,
    .draw     = NULL,
    .flip     = dk_flip,
    .draw_raw = dk_draw_raw,
    .flags    = NV2A_BACKEND_RAW_DIRECT,
};

void nv2a_dk_install(void)
{
    nv2a_backend_register(&s_backend_dk);
    fprintf(stderr, "[nv2a_dk] registered bare-metal Deko3D backend (uam + XRTEX01 HD textures)\n");
}

void nv2a_dk_show_progress(const char *label, const char *note, float progress, int finishing)
{
    if (!dk_init()) return;
    if (!s_prog_ready || !s_swapchain || !s_queue) return;
    const char *prev_label = s_prog_label;
    const char *prev_note  = s_prog_note;
    s_prog_label = (label && *label) ? label : "PREPARING GRAPHICS";
    s_prog_note  = (note && *note) ? note : NULL;
    if (finishing) {
        dk_play_loading_finish_fade();
    } else {
        dk_draw_shader_progress_ex(progress, 1.0f, 0);
    }
    s_prog_label = prev_label;
    s_prog_note  = prev_note;
}

void nv2a_dk_shutdown(void)
{
    if (!s_ready && !s_dev)
        return;
    s_ready = 0;

    hd_async_shutdown();

    if (s_queue)
        dkQueueWaitIdle(s_queue);

    nv2a_dk_uam_shutdown();

    if (s_swapchain) { dkSwapchainDestroy(s_swapchain); s_swapchain = NULL; }
    if (s_fb_blk)    { dkMemBlockDestroy(s_fb_blk);     s_fb_blk = NULL; }
    if (s_queue)     { dkQueueDestroy(s_queue);         s_queue = NULL; }

    if (s_menu_stage_blk) { dkMemBlockDestroy(s_menu_stage_blk); s_menu_stage_blk = NULL; s_menu_stage_cpu = NULL; }
    if (s_ts_blk)         { dkMemBlockDestroy(s_ts_blk);         s_ts_blk = NULL; }
    for (int i = 0; i < DK_NUM_SLOTS; i++) {
        if (s_cmd_blk[i]) { dkMemBlockDestroy(s_cmd_blk[i]); s_cmd_blk[i] = NULL; }
    }
    if (s_desc_blk) { dkMemBlockDestroy(s_desc_blk); s_desc_blk = NULL; }
    if (s_img_blk)  { dkMemBlockDestroy(s_img_blk);  s_img_blk = NULL; }
    if (s_data_blk) { dkMemBlockDestroy(s_data_blk); s_data_blk = NULL; }
    if (s_code_blk) { dkMemBlockDestroy(s_code_blk); s_code_blk = NULL; }
    if (s_dev)      { dkDeviceDestroy(s_dev);        s_dev = NULL; }
}

/* Telemetry hooks used by switch_nx.c perf_report() */
uint32_t nv2a_gl_frame_count(void) { return (uint32_t)s_frame; }
uint64_t nv2a_gl_texture_bytes(void) { return (uint64_t)s_img_cursor; }
uint32_t nv2a_gl_program_count(void)
{
    uint32_t n = 0;
    for (int i = 0; i < DK_MAX_SHADERS; i++)
        if (s_shaders[i].used) n++;
    return n;
}
void nv2a_gl_queue_stats(double secs, int *gl_idle_pct, int *exec_wait_pct)
{
    (void)secs;
    if (gl_idle_pct) *gl_idle_pct = -1;
    if (exec_wait_pct) *exec_wait_pct = -1;
}
