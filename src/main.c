/**
 * Def Jam: Fight for NY (Xbox, NTSC-U) - recompiled game entry point
 *
 * Boot order (same on every host):
 *   crash reporter -> load default.xbe -> xbox_MemoryLayoutInit ->
 *   xbox_kernel_init -> xbox_path_init -> xbox_kernel_bridge_init ->
 *   g_esp = XBOX_STACK_TOP -> recomp_dispatch_init -> xbe_entry_point()
 *
 * Game data is the extracted disc (default.xbe, assets/, audio/, movies/, ...).
 * Where it is
 * looked for:
 *   Windows/Linux: $DEFJAM_GAME_DIR, else ./game
 *   Switch:        sdmc:/switch/defjamx/game
 */

#ifdef _WIN32
#  include <windows.h>
#  include <dbghelp.h>
#else
#  include <signal.h>
#  include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>

#include <xbox/xboxrecomp.h>
#include "widescreen.h"
#include "unlock_ram.h"
#include "mod_menu.h"

#ifdef __SWITCH__
/* libnx lives in switch_nx.c: <switch.h> and the Win32 vocabulary collide. */
void switch_boot(void);
void switch_shutdown(void);
void switch_sleep_ms(uint64_t ms);
void switch_exit_process(void);
void switch_error_dialog(const char *msg, const char *details);
#elif !defined(_WIN32)
int SDL_ShowSimpleMessageBox(uint32_t flags, const char *title, const char *message,
                             void *window);
#endif

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;
extern uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size);
extern void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val,
                                unsigned int size);

#define DEFJAM_APU_BASE 0xFE800000u
#define DEFJAM_APU_END  0xFE880000u

static uint32_t apu_mmio_rd(void *opaque, uint32_t off, unsigned size)
{
    return (uint32_t)mcpx_apu_mmio_read((MCPXAPUState *)opaque, off, size);
}

static void apu_mmio_wr(void *opaque, uint32_t off, uint32_t val, unsigned size)
{
    mcpx_apu_mmio_write((MCPXAPUState *)opaque, off, val, size);
}

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern void xbox_path_init(const char *game_dir, const char *save_dir);

#define DEFJAM_ENTRY_POINT 0x001F6357u


#if defined(__SWITCH__)
#  define DEFJAM_DEFAULT_GAME_DIR "sdmc:/switch/defjamx/game"
#  define DEFJAM_DEFAULT_SAVE_DIR "sdmc:/switch/defjamx/save"
#else
#  define DEFJAM_DEFAULT_GAME_DIR "game"
#  define DEFJAM_DEFAULT_SAVE_DIR NULL
#endif

/* ------------------------------------------------------------------ */
/* Crash reporting                                                     */
/* ------------------------------------------------------------------ */

/* What the guest was doing: its registers and the return addresses on its
 * stack. This is the useful half of any crash report -- the host PC names a
 * generated sub_XXXXXXXX at best, the guest stack names the whole chain. */
void print_guest_state_cb(void (*emit)(const char *s, void *ctx), void *ctx)
{
    char buf[256];
    snprintf(buf, sizeof buf, "  guest: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
             g_eax, g_ecx, g_edx, g_ebx);
    emit(buf, ctx);
    snprintf(buf, sizeof buf, "         esi=%08X edi=%08X esp=%08X\n",
             g_esi, g_edi, g_esp);
    emit(buf, ctx);

    if (g_xbox_mem_offset && g_esp >= 0x10000u && g_esp < 0x04000000u) {
        uint32_t sp_limit = XBOX_STACK_BASE + XBOX_STACK_SIZE;
        if (!(g_esp >= XBOX_STACK_BASE && g_esp < sp_limit)) {
            /* Secondary thread stack: bounded by g_fs_base (TIB sits at top of stack)
             * or at most 4 KiB above g_esp. */
            if (g_fs_base > g_esp && g_fs_base - g_esp <= 0x40000u)
                sp_limit = g_fs_base;
            else
                sp_limit = g_esp + 0x800u;
        }
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0, i;
        int n = snprintf(buf, sizeof buf, "  guest stack raw [esp+0..28]:");
        for (i = 0; i < 8 && g_esp + (uint32_t)i * 4u < sp_limit && n > 0 && (size_t)n < sizeof buf; i++)
            n += snprintf(buf + n, sizeof buf - (size_t)n, " %08X", sp[i]);
        if (n > 0 && (size_t)n < sizeof buf - 1) {
            buf[n++] = '\n';
            buf[n] = '\0';
        }
        emit(buf, ctx);
        emit("  guest stack (return addresses, innermost first):\n", ctx);
        for (i = 0; i < 512 && shown < 24; i++) {
            uint32_t v;
            if (g_esp + (uint32_t)i * 4u + 4u > sp_limit)
                break;
            v = sp[i];
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                snprintf(buf, sizeof buf, "    [esp+%-4d] 0x%08X\n", i * 4, v);
                emit(buf, ctx);
                shown++;
            }
        }
        if (shown == 0)
            emit("    (no code addresses found)\n", ctx);
    }
    /* Indirect-call ring buffer (last 16 guest icall targets) */
    {
        uint32_t idx = g_icall_trace_idx;
        int n = snprintf(buf, sizeof buf, "  icall trace (oldest->newest):");
        for (int k = 0; k < 16 && n > 0 && (size_t)n < sizeof buf; k++)
            n += snprintf(buf + n, sizeof buf - (size_t)n, " %08X", g_icall_trace[(idx + k) & 15]);
        if (n > 0 && (size_t)n < sizeof buf - 1) {
            buf[n++] = '\n';
            buf[n] = '\0';
        }
        emit(buf, ctx);
    }
}

void print_guest_state(void)
{
    fprintf(stderr, "  guest: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "         esi=%08X edi=%08X esp=%08X\n",
            g_esi, g_edi, g_esp);

    if (g_xbox_mem_offset && g_esp >= 0x10000u && g_esp < 0x04000000u) {
        uint32_t sp_limit = XBOX_STACK_BASE + XBOX_STACK_SIZE;
        if (!(g_esp >= XBOX_STACK_BASE && g_esp < sp_limit)) {
            /* Secondary thread stack: bounded by g_fs_base (TIB sits at top of stack)
             * or at most 4 KiB above g_esp. */
            if (g_fs_base > g_esp && g_fs_base - g_esp <= 0x40000u)
                sp_limit = g_fs_base;
            else
                sp_limit = g_esp + 0x800u;
        }
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0, i;
        fprintf(stderr, "  guest stack raw [esp+0..28]:");
        for (i = 0; i < 8 && g_esp + (uint32_t)i * 4u < sp_limit; i++)
            fprintf(stderr, " %08X", sp[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "  guest stack (return addresses, innermost first):\n");
        for (i = 0; i < 512 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (g_esp + (uint32_t)i * 4u >= sp_limit)
                break;
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, "    [esp+%-4d] 0x%08X\n", i * 4, v);
                shown++;
            }
        }
    }
    {
        unsigned k;
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X", g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    fflush(stderr);
}

#ifdef _WIN32
static LONG CALLBACK veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
        DWORD64 disp = 0;

        /* The NV2A aperture belongs to the runtime's own handlers. */
        if (fault >= 0xFD000000 && fault < 0xFE000000)
            return EXCEPTION_CONTINUE_SEARCH;

        fprintf(stderr, "[CRASH] access violation at RIP=0x%llX, %s 0x%llX "
                        "(guest VA 0x%08X)\n",
                (unsigned long long)ep->ContextRecord->Rip,
                ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)fault,
                (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset));
        memset(buf, 0, sizeof(buf));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        if (SymFromAddr(GetCurrentProcess(), ep->ContextRecord->Rip, &disp, sym))
            fprintf(stderr, "  in %s+0x%llX\n", sym->Name,
                    (unsigned long long)disp);
        print_guest_state();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_crash_reporter(void)
{
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    AddVectoredExceptionHandler(1, veh_handler);
}
#elif defined(__SWITCH__)
/* The CPU exception handler is in switch_nx.c; it calls print_guest_state. */
static void install_crash_reporter(void) {}
#else
#include <execinfo.h>

static void crash_signal(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    fprintf(stderr, "[CRASH] signal %d, fault addr %p (guest VA 0x%08X)\n",
            sig, si->si_addr,
            (uint32_t)((uintptr_t)si->si_addr - (uintptr_t)g_xbox_mem_offset));
    print_guest_state();
    {
        /* The host frames name the lifted function (sub_XXXXXXXX) that
         * faulted -- the guest stack alone does not on a worker thread. */
        void *frames[32];
        int n = backtrace(frames, 32);
        fprintf(stderr, "  host backtrace:\n");
        fflush(stderr);
        backtrace_symbols_fd(frames, n, 2);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_crash_reporter(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    {
        static char altstack[64 * 1024];
        stack_t ss;
        ss.ss_sp = altstack;
        ss.ss_size = sizeof(altstack);
        ss.ss_flags = 0;
        sigaltstack(&ss, NULL);
    }
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}
#endif

/* ------------------------------------------------------------------ */

static void *load_file(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    data = malloc((size_t)size);
    if (data && fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        data = NULL;
    }
    fclose(f);
    if (data)
        *out_size = (size_t)size;
    return data;
}

static void fatal(const char *msg)
{
    fprintf(stderr, "[FATAL] %s\n", msg);
#if defined(_WIN32)
    MessageBoxA(NULL, msg, "Def Jam recomp", MB_ICONERROR);
#elif defined(__SWITCH__)
    switch_error_dialog(msg, NULL);
#else
    SDL_ShowSimpleMessageBox(0x10, "Def Jam recomp", msg, NULL);
#endif
}

static int game_main(void);
void xbox_guest_pin(int interrupt);   /* win32_compat.c: the Xbox's one CPU */
void xbox_gil_enter(void);             /* kernel_bridge.c: the guest lock */
void xbox_gil_leave(void);
void xbox_gil_mark_main(void);

#ifdef __SWITCH__
#include <pthread.h>
/* The first guest thread runs inline on whichever host thread boots the
 * title, and Horizon's main thread stack is small for recompiled code; boot
 * on a thread with a stack sized like a desktop main thread instead. */
void xbox_nx_spread_thread(void);   /* win32_compat.c: off core 0, all cores allowed */
void xbox_nx_track_thread(void *entry);   /* win32_compat.c: Switch [perf] report */

static volatile int s_game_done = 0;

static void *game_thread(void *arg)
{
    xbox_nx_spread_thread();
    xbox_nx_track_thread(NULL);          /* "game:" in the [perf] report */
    *(int *)arg = game_main();
    s_game_done = 1;
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_attr_t attr;
    pthread_t th;
    int rc = 1;
    int restart = 0;

    (void)argc;
    if (argc > 0 && argv && argv[0] && argv[0][0])
        defjam_mod_menu_set_nro_path(argv[0]);
    switch_boot();
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024 * 1024);
    if (pthread_create(&th, &attr, game_thread, &rc) == 0) {
        while (!s_game_done && !defjam_mod_menu_restart_requested())
            switch_sleep_ms(20);
        restart = defjam_mod_menu_restart_requested();
        if (!restart)
            pthread_join(th, NULL);
    } else {
        fprintf(stderr, "[FATAL] cannot start the game thread\n");
    }

    if (restart) {
        extern void xa2_shutdown(void);
        extern void nv2a_dk_shutdown(void);
        extern int  nv2a_dk_is_idle_for_restart(void);
        int waited = 0;
        fprintf(stderr, "[MODMENU] Main thread waiting for GPU idle (max 2s)...\n");
        fflush(stderr);
        while (!nv2a_dk_is_idle_for_restart() && waited < 100) {
            switch_sleep_ms(20);
            waited++;
        }
        fprintf(stderr, "[MODMENU] Main thread teardown: idle=%d waited=%dms\n",
                nv2a_dk_is_idle_for_restart(), waited * 20);
        fflush(stderr);

        xa2_shutdown();
        nv2a_dk_shutdown();
        fprintf(stderr, "[MODMENU] Clean exit returning 0 from main()\n");
        fflush(stderr);
        switch_shutdown();
        return 0;
    }

    switch_shutdown();
    return rc;
}
#else
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return game_main();
}
#endif

static int game_main(void)
{
    xbox_guest_pin(0);     /* the boot thread becomes the title's first thread */
    char xbe_path[512];
    const char *game_dir;
    void *xbe_data;
    size_t xbe_size = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("=== Def Jam: Fight for NY (Xbox) - static recompilation ===\n");
    install_crash_reporter();
    {
        extern void defjam_prof_init(void);   /* prof_linux.c: DEFJAM_PROF */
        defjam_prof_init();
    }
    defjam_mod_menu_load_config();
    defjam_unlock_ram_init();
    if (getenv("DEFJAM_EXIT_TRACE"))
        atexit(print_guest_state);

    /* Runtime defaults this title needs; an explicit setting still wins.
     *   RECOMP_VBLANK      the linked D3D waits on its vblank ISR every frame
     *   RECOMP_AC97_READY  DirectSound needs the codec present to create; "plain"
     *                      is the variant that needs no fault handling */
#ifdef _WIN32
    if (!getenv("RECOMP_VBLANK"))     _putenv("RECOMP_VBLANK=1");
    if (!getenv("RECOMP_AC97_READY")) _putenv("RECOMP_AC97_READY=plain");
    if (!getenv("RECOMP_USB"))        _putenv("RECOMP_USB=1");
#else
    setenv("RECOMP_VBLANK", "1", 0);
    setenv("RECOMP_AC97_READY", "plain", 0);
    setenv("RECOMP_USB", "1", 0);       /* the pad is on the MCPX's OHCI */
    /* Four root ports, pads on 2 and 3: XAPI makes those players 1 and 2
     * (measured: port 0 -> 3, 1 -> 4, 2 -> 1, 3 -> 2). The default port 0
     * was player 3, and the title screen only listens to player 1. */
    setenv("RECOMP_USB_NDP", "4", 0);
    setenv("RECOMP_USB_PORT", "2", 0);
    setenv("RECOMP_USB_PORT2", "3", 0);
    /* Native Hor+ 16:9 widescreen (src/widescreen.c + nv2a_dk 2D placement).
     * RECOMP_WIDESCREEN=0 reverts to exact 4:3. */
    setenv("RECOMP_WIDESCREEN", "1", 0);
    setenv("RECOMP_PB_EXEC", "1", 0);   /* the title draws through NV2A */
#endif
#if defined(__SWITCH__)
    /* Every periodic log line flushes to the SD card; keep the log to what
     * matters on a console. RECOMP_QUIET=0 in defjamx_env.txt brings it back. */
    setenv("RECOMP_QUIET", "1", 0);
    /* The main thread takes the guest lock ahead of worker threads of the
     * same or lower priority: in the clothes shop, the loaders held it for
     * whole frames on the console (frames of 0.3-4 s). RECOMP_GIL_EAGER=0
     * hands it over first come, first served. */
    setenv("RECOMP_GIL_EAGER", "1", 0);
#if defined(DEFJAM_DEKO3D)
    /* Maxwell hardware frustum culling is free; CPU culling costs ~5% of the PB thread. */
    setenv("RECOMP_CULL", "0", 0);
#endif
#endif

    game_dir = getenv("DEFJAM_GAME_DIR");
    if (!game_dir || !game_dir[0])
        game_dir = DEFJAM_DEFAULT_GAME_DIR;
    {
        const char *lang_dir = getenv("DEFJAM_LANG_DIR");
        if (lang_dir && lang_dir[0])
            snprintf(xbe_path, sizeof(xbe_path), "%s/default.xbe", lang_dir);
        else
            snprintf(xbe_path, sizeof(xbe_path), "%s/default.xbe", game_dir);
    }

    xbe_data = load_file(xbe_path, &xbe_size);
    if (!xbe_data) {
        fprintf(stderr, "cannot read %s\n", xbe_path);
        fatal("Failed to load default.xbe. Put the extracted disc in the game "
              "directory (or set DEFJAM_GAME_DIR).");
        return 1;
    }
    printf("XBE %s: %zu bytes\n", xbe_path, xbe_size);

    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fatal("Failed to initialise the Xbox memory layout "
              "(the guest address range may be unavailable).");
        free(xbe_data);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    printf("Xbox memory mapped at host offset 0x%llX\n",
           (unsigned long long)g_xbox_mem_offset);

    /* Initialise native Hor+ widescreen (before renderer / entry point). */
    ws_init();

    /* The emulated APU. DirectSound's accesses reach it through the MMIO
     * accessors the DSOUND section is lifted with (regen.sh passes
     * --mmio-sections DSOUND), so the APU registers stay plain memory and no
     * fault handling is needed -- the same on every host. DEFJAM_APU=0 runs
     * without it (DirectSound then creates, but nothing ever plays).
     * Under RECOMP_AC97_READY=1 the runtime traps the APU instead (Windows). */
    if (getenv("RECOMP_AC97_READY")) {
        const char *apu = getenv("DEFJAM_APU");
        int plain = strcmp(getenv("RECOMP_AC97_READY"), "plain") == 0;

        if (!plain || !apu || strcmp(apu, "0") != 0) {
            g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
            fprintf(stderr, "[BOOT] emulated APU %s\n",
                    g_apu_state ? "up" : "FAILED to initialise");
            if (g_apu_state && plain)
                xbox_MmioRegister(DEFJAM_APU_BASE, DEFJAM_APU_END,
                                  apu_mmio_rd, apu_mmio_wr, g_apu_state);
        }
    }

    /* The USB host controllers the title's XPP library drives to find its
     * gamepad (RECOMP_USB). On hosts without fault handling their registers
     * are reached through the MMIO accessors the XPP section is lifted with. */
    {
        extern void xbox_OhciInit(void);
        xbox_OhciInit();
    }

#ifndef _WIN32
    /* The GPU renderer (DEFJAM_GL=0 falls back to the executor's CPU one). */
    {
        const char *gl = getenv("DEFJAM_GL");
        if (!gl || strcmp(gl, "0") != 0) {
#if defined(DEFJAM_DEKO3D)
            extern void nv2a_dk_install(void);
            nv2a_dk_install();
#elif defined(DEFJAM_VULKAN)
            extern void nv2a_vk_install(void);
            nv2a_vk_install();
#else
            extern void nv2a_gl_install(void);
            nv2a_gl_install();
#endif
        }
    }
#endif

    xbox_kernel_init();
    xbox_path_init(game_dir, DEFJAM_DEFAULT_SAVE_DIR);
    {
        extern void pc_songs_init(const char *game_dir, const char *data_root);
        extern void pc_speech_subs_load(const char *mod_dir);
        extern int  pc_speech_subs_enabled(void);
        extern void defjam_portraits_init(const char *data_root);
        char data_root[512];
        const char *slash = strrchr(DEFJAM_DEFAULT_SAVE_DIR, '/');
        if (slash && slash > DEFJAM_DEFAULT_SAVE_DIR)
            snprintf(data_root, sizeof(data_root), "%.*s",
                     (int)(slash - DEFJAM_DEFAULT_SAVE_DIR), DEFJAM_DEFAULT_SAVE_DIR);
        else
            snprintf(data_root, sizeof(data_root), "%s", DEFJAM_DEFAULT_SAVE_DIR);

        pc_songs_init(game_dir, data_root);
        const char *lang_dir = getenv("DEFJAM_LANG_DIR");
        if (lang_dir && lang_dir[0])
            pc_speech_subs_load(lang_dir);
        if (!pc_speech_subs_enabled())
            pc_speech_subs_load(data_root);
        defjam_portraits_init(data_root);
    }
    xbox_kernel_bridge_init();

    g_esp = XBOX_STACK_TOP;

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; "
                        "indirect calls will use the binary search\n");

    xbox_WatchdogStart();

    printf("Starting guest at 0x%08X (esp=0x%08X)\n", DEFJAM_ENTRY_POINT, g_esp);
    xbox_gil_mark_main();      /* the frame-rate thread (RECOMP_GIL_EAGER) */
    xbox_gil_enter();          /* guest code from here on (kernel_bridge.c) */
    xbe_entry_point();
    xbox_gil_leave();

    printf("Guest returned. Cleaning up.\n");
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe_data);
    return 0;
}
