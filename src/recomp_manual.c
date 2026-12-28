/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#ifdef __SWITCH__
#include <switch/kernel/svc.h>
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

/* The generated register model (g_eax/g_esp are thread-local there) and the
 * XBOX_PTR/MEM32 accessors; the register names below are its macros. */
#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

extern ptrdiff_t g_xbox_mem_offset;

/* ── CRT memmove/memcpy (0x002016B0) ──────────────────────────
 *
 * The MSVC CRT memmove (memcpy is the same body). Its tail and backward-copy
 * paths dispatch through UnwindDown-style vectors indexed with a *negative*
 * register -- the table address in the instruction is the end of the table --
 * which the lifter's forward table reader cannot follow, so those jumps are
 * lowered to indirect tail calls into the middle of the function and fail to
 * resolve: every copy whose length is not a multiple of 4, and every
 * overlapping backward copy, would silently lose its tail (found in NFSU2,
 * same LIBCMT 1.0.5849).
 *
 * Replaced by the host memmove. cdecl (dst, src, count), returns dst, and
 * esi/edi are preserved, as the original restores them. Generated bodies are
 * skipped by tools.recomp --exclude-manual reading this file. */
static void crt_memmove(void)
{
    uint32_t dst = MEM32(esp + 4);
    uint32_t src = MEM32(esp + 8);
    uint32_t n   = MEM32(esp + 12);

    if (n)
        memmove((void *)XBOX_PTR(dst), (const void *)XBOX_PTR(src), n);
    eax = dst;
    esp += 4;   /* return address; cdecl, the caller pops the arguments */
}

void sub_002016B0(void) { crt_memmove(); }

/* ── D3DDevice_SetTimerCallback (0x00216410) ─────────────────
 *
 * stdcall (ULONGLONG time, callback, context), ret 0x10: calls back at rdtsc
 * time `time`, from D3D's DPC when the PTIMER alarm (now emulated in the
 * runtime) goes off. A time already past -- within 0x28 ticks of now --
 * is refused with 0x8876082A and nothing is armed.
 *
 * The game paces its 60 Hz input frames with one (0x000D7DE0 re-arms from
 * the callback 0x000D7EA0 at "expected + period"), and the game logic runs
 * once per input frame. Here the DPC waits for the guest lock, and during
 * loads a callback came more than a period late: the re-arm was in the past,
 * refused, and the chain was gone for good -- the game rendered its loading
 * screen forever after 9 frames. A late time is moved to just after now, so
 * the callback runs at once and the game catches up through its input ring. */
extern uint64_t xbox_ReadTimeStampCounter(void);
extern void sub_00216410_gen(void);

/* ── Frame clock phase lock (upstream DefJamFFNY-recomp PR #143 / issue #140) ──
 *
 * The game's 60 Hz frame clock (0x003A0178, callback 0x000D7EA0) queues one
 * simulation record per tick on the Xbox TSC clock. The main loop's step gate
 * (sub_000D75E0) drains 0..4 queued records before each rendered frame.
 * When the frame clock and the Switch's 60 Hz VSync drift in phase, ticks land
 * near the gate's boundary and alternate between 0 and 2 steps per frame
 * (0, 2, 0, 2...) -- fighters jump like 30 fps even at a locked 60.0 fps.
 *
 * Steer each FRAME_CLOCK_CB tick by at most +/-1% of a period toward mid-frame
 * between consecutive first checks of the gate, and apply the same shift to
 * the title's stored delay (clock + 0x1A90) so it preserves the phase. */
#define FRAME_CLOCK_OBJ 0x003A0178u
#define FRAME_CLOCK_CB  0x000D7EA0u

static int64_t  s_fc_check = 0;       /* TSC of gate's latest first check */
static int64_t  s_fc_frame = 0;       /* smoothed 2-frame mean between first checks */
static int64_t  s_fc_d[2] = {0, 0};   /* smoothed even/odd frame durations */
static int64_t  s_fc_d_cur = 0;       /* expected duration of the current frame */
static unsigned s_fc_parity = 0;      /* alternates 0/1 on each frame */
static unsigned s_fc_calls = 0;       /* gate calls since latest first check */
static unsigned s_fc_hist[4] = {0};
static unsigned s_fc_pairs = 0, s_fc_frames = 0, s_fc_prev_steps = 1;
static int64_t  s_fc_shift = 0;
static int64_t  s_fc_cb_tsc = 0;       /* TSC of latest FRAME_CLOCK_CB fire */
static int64_t  s_fc_seen_cb_tsc = 0;  /* latest s_fc_cb_tsc accounted for */

extern int xbox_gil_suspend(void);
extern void xbox_gil_resume(int depth);
extern void recomp_spin_yield(void);

static int fc_lock_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_FRAME_CLOCK_LOCK");
        on = (!e || !*e || *e != '0') ? 1 : 0;
    }
    return on;
}

static int fc_trace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_FRAME_CLOCK_TRACE");
        on = (e && *e == '1') ? 1 : 0;
    }
    return on;
}

void sub_000D75E0_enter(uint32_t ecx_val)
{
    s_fc_calls++;
    if (!ecx_val)
        return;

    int64_t cb_t = __atomic_load_n(&s_fc_cb_tsc, __ATOMIC_ACQUIRE);
    if (MEM32(ecx_val + 0x1A5C) != 0) {
        if (MEM32(ecx_val + 0x17CC) != 0 && cb_t > s_fc_seen_cb_tsc)
            s_fc_seen_cb_tsc = cb_t;
        return;
    }

    if (fc_lock_on() && MEM32(ecx_val + 0x17CC) == 0 && cb_t > s_fc_seen_cb_tsc) {
        int64_t t0 = (int64_t)xbox_ReadTimeStampCounter();
        int64_t deadline = t0 + 1833333LL; /* 2.5 ms max */
        while (MEM32(ecx_val + 0x17CC) == 0 && (int64_t)xbox_ReadTimeStampCounter() < deadline) {
            int d_gil = xbox_gil_suspend();
#ifdef __SWITCH__
            svcSleepThread(50000);
#else
            recomp_spin_yield();
#endif
            xbox_gil_resume(d_gil);
        }
    }
    if (cb_t > s_fc_seen_cb_tsc)
        s_fc_seen_cb_tsc = cb_t;

    int64_t now = (int64_t)xbox_ReadTimeStampCounter();
    int64_t prev = __atomic_load_n(&s_fc_check, __ATOMIC_RELAXED);
    if (prev && now > prev) {
        int64_t d = now - prev;
        if (d < 12222222LL * 3LL) { /* a frame (<50 ms), not a pause */
            s_fc_d[s_fc_parity] = s_fc_d[s_fc_parity]
                ? (s_fc_d[s_fc_parity] + (d - s_fc_d[s_fc_parity]) / 8)
                : d;
            s_fc_parity ^= 1;
            int64_t d0 = s_fc_d[0], d1 = s_fc_d[1];
            int64_t nf = (d0 && d1) ? ((d0 + d1) / 2) : d;
            int64_t dcur = s_fc_d[s_fc_parity] ? s_fc_d[s_fc_parity] : nf;
            __atomic_store_n(&s_fc_frame, nf, __ATOMIC_RELAXED);
            __atomic_store_n(&s_fc_d_cur, dcur, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&s_fc_check, now, __ATOMIC_RELEASE);

    unsigned steps = (s_fc_calls >= 2) ? (s_fc_calls - 2) : 0;
    s_fc_calls = 1;
    if (!fc_trace_on() || !prev)
        return;

    s_fc_hist[steps < 3 ? steps : 3]++;
    if ((steps == 0 && s_fc_prev_steps == 2) || (steps == 2 && s_fc_prev_steps == 0))
        s_fc_pairs++;
    s_fc_prev_steps = steps;
    if (++s_fc_frames >= 600) {
        int64_t f = __atomic_load_n(&s_fc_frame, __ATOMIC_RELAXED);
        if (f > 733333LL * 5LL) {
            fprintf(stderr, "[FRAMECLOCK] %u frames: steps 0:%u 1:%u 2:%u 3+:%u, 0/2 alternations %u;"
                            " frame %.3f ms, lock %s, steering %+.3f ms\n",
                    s_fc_frames, s_fc_hist[0], s_fc_hist[1], s_fc_hist[2], s_fc_hist[3], s_fc_pairs,
                    (double)f / 733333.333, fc_lock_on() ? "on" : "off",
                    (double)s_fc_shift / 733333.333);
        }
        memset(s_fc_hist, 0, sizeof s_fc_hist);
        s_fc_pairs = s_fc_frames = 0;
        s_fc_shift = 0;
    }
}

static int64_t fc_steer(uint64_t target, uint64_t now)
{
    uint32_t clock = MEM32(FRAME_CLOCK_OBJ);
    int64_t check = __atomic_load_n(&s_fc_check, __ATOMIC_ACQUIRE);
    int64_t frame = __atomic_load_n(&s_fc_frame, __ATOMIC_RELAXED);
    int64_t d_cur = __atomic_load_n(&s_fc_d_cur, __ATOMIC_RELAXED);
    if (!clock || !check || frame <= 0)
        return 0;

    int64_t period = (int64_t)(((uint64_t)MEM32(clock + 0x1A84) << 32) | MEM32(clock + 0x1A80));
    if (period <= 0 || frame < period - period / 7 || frame > period + period / 7)
        return 0; /* not running at the clock's rate */
    if ((int64_t)now - check > 3 * frame)
        return 0; /* the loop is not taking steps now */

    /* Parity-aware target: center the tick in the current frame (even/odd)
     * minus ~0.55 ms (400000 TSC ticks) to compensate for measured PTIMER
     * wakeup latency, so both short and long frames stay centered. */
    int64_t ideal = (d_cur > 0 ? d_cur : frame) / 2 - 400000LL;
    if (ideal < frame / 10)       ideal = frame / 10;
    if (ideal > frame * 9 / 10)   ideal = frame * 9 / 10;
    int64_t err = ((int64_t)target - (check + ideal)) % frame;
    if (err < 0) err += frame;
    if (err >= frame / 2) err -= frame;
    int64_t shift = -err / 4;
    if (shift > period / 50)  shift = period / 50;
    if (shift < -period / 50) shift = -period / 50;
    if (!shift)
        return 0;

    uint64_t stored = ((uint64_t)MEM32(clock + 0x1A94) << 32) | MEM32(clock + 0x1A90);
    stored += (uint64_t)shift;
    MEM32(clock + 0x1A90) = (uint32_t)stored;
    MEM32(clock + 0x1A94) = (uint32_t)(stored >> 32);
    s_fc_shift += shift;
    return shift;
}

void sub_00216410(void)
{
    uint64_t want = (uint64_t)MEM32(esp + 4) | ((uint64_t)MEM32(esp + 8) << 32);
    /* 1 ms ahead: D3D reads the TSC again after this, and the guest lock
     * can change hands in between -- a 5.6 us margin was still refused. */
    uint64_t now = xbox_ReadTimeStampCounter();
    uint64_t soon = now + 733333;

    static int trace = -1;
    static unsigned n;
    uint32_t cb = MEM32(esp + 12);

    if (trace < 0)
        trace = getenv("DEFJAM_TIMER_TRACE") && *getenv("DEFJAM_TIMER_TRACE") == '1';
    if (cb == FRAME_CLOCK_CB) {
        __atomic_store_n(&s_fc_cb_tsc, (int64_t)now, __ATOMIC_RELEASE);
        if (fc_lock_on()) {
            int64_t sh = fc_steer(want, now);
            if (sh != 0) {
                want += (uint64_t)sh;
                MEM32(esp + 4) = (uint32_t)want;
                MEM32(esp + 8) = (uint32_t)(want >> 32);
            }
        }
    }
    if (cb && want < soon) {
        MEM32(esp + 4) = (uint32_t)soon;
        MEM32(esp + 8) = (uint32_t)(soon >> 32);
    }
    sub_00216410_gen();
    if (trace && n++ < 200)
        fprintf(stderr, "[timer] SetTimerCallback(%llu ticks %s, cb %08X) -> %08X\n",
                (unsigned long long)(want - now),
                want < soon ? "LATE" : "ahead", cb, eax);
}

/* ── D3D PTIMER handler (0x002232E0) ─────────────────────────
 *
 * thiscall, ecx = the device's hardware block. Called by D3D's interrupt
 * dispatcher (0x002239A0) when PMC_INTR_0 bit 20 is up: acknowledges
 * PTIMER_INTR_0 (write-1-to-clear; nothing on RAM) and runs the callbacks
 * whose time has come, then re-programs the alarm. The runtime raises the
 * alarm (xbox_memory_layout.c, PTIMER); tell it the alarm was taken, or the
 * bits stay up and D3D's busy-waits, which call the dispatcher themselves,
 * run the handler -- and the game's input-frame callback -- again for every
 * turn. DEFJAM_TIMER_TRACE=1 logs the slots before and after. */
extern void sub_002232E0_gen(void);
extern void xbox_Nv2aPtimerTaken(void);

void sub_002232E0(void)
{
    static int trace = -1;
    static unsigned n;
    uint32_t blk = ecx;

    if (trace < 0)
        trace = getenv("DEFJAM_TIMER_TRACE") && *getenv("DEFJAM_TIMER_TRACE") == '1';
    if (trace && n < 200)
        fprintf(stderr, "[timer] PTIMER handler in: slots %08X:%08X %08X:%08X cur %u armed %u "
                "time %08X:%08X alarm %08X\n",
                MEM32(blk + 0x834), MEM32(blk + 0x830), MEM32(blk + 0x83C), MEM32(blk + 0x838),
                MEM32(blk + 0x840), MEM32(blk + 0x818),
                MEM32(0xFD009410u), MEM32(0xFD009400u), MEM32(0xFD009420u));
    sub_002232E0_gen();
    xbox_Nv2aPtimerTaken();
    if (trace && n++ < 200)
        fprintf(stderr, "[timer] PTIMER handler out: slots %08X:%08X %08X:%08X cur %u armed %u "
                "alarm %08X en %u\n",
                MEM32(blk + 0x834), MEM32(blk + 0x830), MEM32(blk + 0x83C), MEM32(blk + 0x838),
                MEM32(blk + 0x840), MEM32(blk + 0x818), MEM32(0xFD009420u), MEM32(0xFD009140u));
}

/* ── D3D fence wait, D3D_BlockOnTime (0x0021EC50) ────────────
 *
 * stdcall (fence, flags), ret 8. The XDK 5849 D3D keeps its device behind
 * the global at 0x00234768:
 *   +0x2C  write sequence, bumped as fences are inserted
 *   +0x30  pointer to the semaphore the GPU releases as it completes work
 * and this spins (0x0021ED87) until *(+0x30) catches up with the fence it
 * was asked for. The pushbuffer executor (RECOMP_PB_EXEC) only releases a
 * semaphore it has been told about, so hand it the real one once and run
 * the original wait against it -- reporting the GPU caught up instead would
 * let D3D reuse ring space and vertex memory the executor has not read yet
 * (the toolkit's d3d8ltcg-device-context.md). Same as NFSU2's 0x002E8F20;
 * without it the boot hung here before the first frame. */
#define DEFJAM_D3D_DEVICE_PTR 0x00234768u
extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern void sub_0021EC50_gen(void);

void sub_0021EC50(void)
{
    static int exec = -1;
    uint32_t dev = MEM32(DEFJAM_D3D_DEVICE_PTR);
    uint32_t sem = dev ? MEM32(dev + 0x30) : 0;

    if (exec < 0)
        exec = getenv("RECOMP_PB_EXEC") != NULL;
    if (exec) {
        static uint32_t registered;
        if (sem && sem != registered) {
            nv2a_pb_set_semaphore_target(sem);
            fprintf(stderr, "[D3D] GPU semaphore at 0x%08X\n", sem);
            registered = sem;
        }
        sub_0021EC50_gen();
        return;
    }
    if (sem)
        MEM32(sem) = MEM32(dev + 0x2C);     /* "GPU" is always caught up */
    eax = 0;
    esp += 4 + 8;                           /* return address, 2 stdcall args */
}

/* ── Front-buffer copy (0x0010D690) ──────────────────────────
 *
 * stdcall(dst): GetBackBuffer(-1) -- the front buffer --, GetDesc, LockRect
 * (0x0021DCB0), memcpy of width*height*4 bytes to dst, UnlockRect. The end of
 * the Sketch Artist uses it to keep the finished sketch as the next screen's
 * backdrop. The picture is in the renderer, not in guest memory, so the copy
 * was black; while this function runs, LockRect has the renderer write the
 * screen into the locked bits first. */
extern void sub_0010D690_gen(void);
extern void sub_0021DCB0_gen(void);
extern int (*xbox_nv2a_read_front)(uint32_t va, uint32_t pitch, uint32_t rows);
static int s_front_copy;

void sub_0010D690(void)
{
    s_front_copy = 1;
    sub_0010D690_gen();
    s_front_copy = 0;
}

/* LockRect(surface, D3DLOCKED_RECT *out {Pitch, pBits}, rect, flags), stdcall. */
void sub_0021DCB0(void)
{
    uint32_t out = MEM32(esp + 8), ret = MEM32(esp), surf = MEM32(esp + 4);
    static int trace = -1;

    sub_0021DCB0_gen();
    if (trace < 0)
        trace = getenv("DEFJAM_LOCK_TRACE") && *getenv("DEFJAM_LOCK_TRACE") == '1';
    if (trace && out)
        fprintf(stderr, "[lock] LockRect(surface %08X) from %08X -> bits %08X pitch %u%s\n",
                surf, ret, MEM32(out + 4), MEM32(out), s_front_copy ? " (front-buffer copy)" : "");
    if (s_front_copy && out && xbox_nv2a_read_front) {
        uint32_t pitch = MEM32(out), bits = MEM32(out + 4);
        if (pitch && bits)
            xbox_nv2a_read_front(bits, pitch, 4096);
    }
}

/* ── D3D interrupt handlers at DISPATCH_LEVEL ────────────────
 *
 * D3D services the GPU from its DPC and, with the interrupt
 * masked, from its own busy-waits (BlockUntilIdle and friends) on the game
 * thread: both call the vblank handler (0x002231D0) and the PGRAPH handler
 * (0x00223760), which queues flips. On the Xbox the two never interleave --
 * one is a DPC, the other runs with the interrupt off. Here the DPC runs on
 * the kernel timer thread, and lifted code hands over the guest lock at any
 * function entry, so the vblank count could move between D3D computing a
 * flip's target vblank and checking it. D3D retires a flip only when the
 * count *equals* its target, so that flip stayed pending forever and
 * PersistDisplay, which waits for pending flips, never returned (NFSU2: the
 * hang starting a race). Run at DISPATCH_LEVEL (the dispatch lock,
 * kernel_hal.c), neither can be interrupted by the other.
 *
 * Raising blocks on the lock that the timer thread holds while it waits for
 * the guest lock, so the guest lock is let go for the raise, as a kernel
 * call would; already at DISPATCH (inside the DPC) there is nothing to take. */
extern uint8_t xbox_KfRaiseIrql(uint8_t irql);
extern void xbox_KfLowerIrql(uint8_t irql);
extern uint8_t xbox_CurrentIrql(void);
extern void xbox_Nv2aVblankTaken(void);

static uint8_t d3d_isr_enter(void)
{
    uint8_t old = xbox_CurrentIrql();

    if (old < 2) {
        int d = xbox_gil_suspend();
        old = xbox_KfRaiseIrql(2);
        xbox_gil_resume(d);
    }
    return old;
}

static void d3d_isr_leave(uint8_t old)
{
    if (old < 2)
        xbox_KfLowerIrql(old);
}

/* Flips retired by a handler call: D3D's retire index, at +0x1BC of the
 * block both handlers take in ecx (their own reads index the pending-flip
 * slots from it). The pushbuffer executor's FLIP_STALL waits on these, as
 * PGRAPH waits on the retire's PGRAPH_INCREMENT write. */
extern void nv2a_pb_flip_retired(unsigned n);

/* Vblank handler, thiscall. It ends by writing PCRTC_INTR and spinning until
 * PMC_INTR bit 24 drops. Its callers (the DPC, D3D's busy-waits) have read
 * the bits before calling it, so this is the vblank being taken: clear them
 * now, and the spin ends at once instead of holding the guest lock until the
 * runtime's ack thread comes round. */
extern void sub_002231D0_gen(void);

void sub_002231D0(void)
{
    uint32_t blk = ecx;
    /* Read only once at DISPATCH: read before, a retire by the other
     * handler (DPC thread vs a D3D busy-wait) in between was counted by
     * both, the executor's flip index ran one off for good, and every
     * FLIP_STALL then waited out its 250 ms (NFS Carbon, console, 3.7 fps). */
    uint8_t old = d3d_isr_enter();
    uint32_t head = MEM32(blk + 0x1BC);

    xbox_Nv2aVblankTaken();
    sub_002231D0_gen();
    nv2a_pb_flip_retired(MEM32(blk + 0x1BC) - head);
    d3d_isr_leave(old);
}

/* PGRAPH handler, thiscall, ecx = the device's hardware block (+0 =
 * 0xFD000000). Reads a software-method trap from PGRAPH_INTR / NSOURCE /
 * TRAPPED_ADDR / TRAPPED_DATA, acknowledges it by writing PGRAPH_INTR back,
 * and acts on it: NOP(5) sets the event BlockOnTime sleeps on, a flip trap
 * queues the flip. The acknowledge is write-1-to-clear on
 * hardware and a no-op on RAM. Left pending, every turn of a busy-wait took
 * the same trap again (tens of thousands of flips a second, until the flip
 * targets were millions of vblanks ahead); guessed from the handler's
 * PGRAPH_FIFO writes, a trap posted during a call was sometimes dropped (the
 * fence event never set). So the executor posts traps under a lock held here
 * around the call, and a call that found one reports it taken, which clears
 * it (nv2a_pb_exec.c). */
extern void sub_00223760_gen(void);
extern void nv2a_pb_trap_lock(void);
extern void nv2a_pb_trap_unlock(void);
extern void nv2a_pb_trap_taken(void);

void sub_00223760(void)
{
    volatile uint32_t *nv = (volatile uint32_t *)XBOX_PTR(0xFD000000u);
    uint32_t blk = ecx;
    uint8_t old = d3d_isr_enter();
    uint32_t head = MEM32(blk + 0x1BC);     /* at DISPATCH, as above */
    uint32_t nsource;

    nv2a_pb_trap_lock();
    nsource = nv[0x400108 / 4];
    sub_00223760_gen();
    nv2a_pb_flip_retired(MEM32(blk + 0x1BC) - head);   /* a flip queued on its vblank retires at once */
    if (nsource)
        nv2a_pb_trap_taken();
    nv2a_pb_trap_unlock();
    d3d_isr_leave(old);
}

/* ── DirectSound DSP command post (0x0025F394) ───────────────
 *
 * thiscall, ecx = the DSP-side object. Copies a command block into the GP
 * DSP's scratch area, stores the command code at scratch + 0x810, and spins
 * until the DSP zeroes it (this loop does re-read memory). The scratch block
 * is ***(this + 8 + 0x10), the same chain the runtime's RECOMP_DSP_ACK notes
 * describe. There is no DSP, so register the word with the runtime's
 * completion list before running the original body. */
extern int xbox_ApuDspAckWord(uint32_t va);
extern void sub_0025F394_gen(void);

void sub_0025F394(void)
{
    uint32_t obj = MEM32(ecx + 8);
    uint32_t blk = obj ? MEM32(obj + 0x10) : 0;
    uint32_t scratch = blk ? MEM32(blk) : 0;

    static int s_dsp_log = 0;
    if (!s_dsp_log) { s_dsp_log = 1; fprintf(stderr, "[DSOUND-DIAG] sub_0025F394 called scratch=0x%08X\n", scratch); }
    if (scratch)
        xbox_ApuDspAckWord(scratch + 0x810);
    sub_0025F394_gen();
}

/* ── DirectSound AC'97 channel reset (0x00267B3D) ────────────
 *
 * thiscall, ecx = channel object. Sets RR (bit 1) in the channel's NABM
 * control byte, then waits for the controller to clear it -- except MSVC
 * hoisted the load out of the loop, so the original reads the byte once and
 * spins on the register copy forever unless the bit is already clear at that
 * one read:
 *
 *     mov  byte [eax+0xFEC0010B], 2
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * On hardware the reset has completed by then. There is no fault handling on
 * POSIX or Switch, so this is the same function with the reset completing at
 * once. Everything else -- the lock taken through sub_00256A8C/sub_00256AAE,
 * the buffer-descriptor base store, the 0xFEC0017C write for channel 1 and
 * the sub_00267880 re-arm -- is as the original does it. */
void sub_00267B3D(void)
{
    uint32_t ebp_saved = g_ebp, frame, chan, nabm;
    static int s_ac97_log = 0;
    if (s_ac97_log < 4) { s_ac97_log++; fprintf(stderr, "[AC97-DIAG] sub_00267B3D called #%d chan=0x%08X\n", s_ac97_log, ecx); }

    PUSH32(esp, ebp_saved);
    frame = esp;
    g_ebp = frame;
    g_seh_ebp = frame;
    esp -= 8;
    MEM32(frame - 4) = 0;
    PUSH32(esp, esi);
    esi = ecx;
    chan = esi;

    ecx = frame - 8;
    PUSH32(esp, 0x00267B51u); RECOMP_ABI_CALL(0x00256A8Cu, sub_00256A8C);

    nabm = MEM32(MEM32(chan) * 4 + 0x27C4C8u);
    MEM8(nabm + 0xFEC0010Bu) = 2;
    MEM8(nabm + 0xFEC0010Bu) &= (uint8_t)~2u;   /* reset complete */
    eax = nabm;
    SET_LO8(ecx, 0);

    MEM32(nabm + 0xFEC00100u) = MEM32(chan + 0x1C);
    if (MEM32(chan) == 1)
        MEM32(0xFEC0017Cu) = MEM32(chan + 0x28);

    PUSH32(esp, 1);
    PUSH32(esp, 1);
    ecx = chan;
    PUSH32(esp, MEM8(chan + 0x24));
    PUSH32(esp, MEM8(chan + 0x25));
    eax = MEM8(chan + 0x25);
    g_ebp = frame;
    g_seh_ebp = frame;
    PUSH32(esp, 0x00267BA4u); RECOMP_ABI_CALL(0x00267880u, sub_00267880);

    ecx = frame - 8;
    g_ebp = frame;
    g_seh_ebp = frame;
    PUSH32(esp, 0x00267BACu); RECOMP_ABI_CALL(0x00256AAEu, sub_00256AAE);

    POP32(esp, esi);
    esp = frame;
    POP32(esp, ebp_saved);
    g_ebp = ebp_saved;
    esp += 4;
}

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
/* ── Cinema renderer SC04 zero-step guard (0x000766B0, upstream PR #164) ──
 *
 * The retail cinema renderer substitutes 1/30 s when an SC04 shot has less
 * than 1/120 s pending (0x0029D24C = 0x3C088889). On host presentation a
 * rendered frame can run with zero simulation steps, inventing 33.33 ms of
 * video time while audio stays on real time. Suppress only the exact zero-
 * delta case for active unpaused "sc04" shots; preserve positive deltas, all
 * other scenes, and the original body's housekeeping/cleanup. */
extern void sub_000766B0_gen(void);

#define CINEMA_MIN_DELTA_VA 0x0029D24Cu
#define CINEMA_RETAIL_MIN   0x3C088889u
#define CINEMA_SHOT_STRIDE  0xCCu

#ifdef _WIN32
static INIT_ONCE s_cinema_lock_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_cinema_lock;
static BOOL CALLBACK cinema_lock_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&s_cinema_lock);
    return TRUE;
}
static void cinema_lock(void)
{
    InitOnceExecuteOnce(&s_cinema_lock_once, cinema_lock_init, NULL, NULL);
    EnterCriticalSection(&s_cinema_lock);
}
static void cinema_unlock(void) { LeaveCriticalSection(&s_cinema_lock); }
#else
static pthread_once_t s_cinema_lock_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_cinema_lock;
static void cinema_lock_init(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_cinema_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}
static void cinema_lock(void)
{
    pthread_once(&s_cinema_lock_once, cinema_lock_init);
    pthread_mutex_lock(&s_cinema_lock);
}
static void cinema_unlock(void) { pthread_mutex_unlock(&s_cinema_lock); }
#endif

static int sc04_fix_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_SC04_ZERO_DT_FIX");
        on = (!v || *v != '0') ? 1 : 0;
    }
    return on;
}

static int is_sc04_zero_delta(uint32_t player)
{
    uint32_t shots, idx, cnt;
    if (!player || !(MEM8(player) & 1u) || MEM8(player + 0x984u))
        return 0;
    if ((MEM32(player + 0x764u) & 0x7FFFFFFFu) != 0u)
        return 0;
    shots = MEM32(player + 0xC4u);
    idx   = MEM32(player + 0xCCu);
    cnt   = MEM32(player + 0xC8u);
    return shots && idx < cnt &&
           MEM32(shots + idx * CINEMA_SHOT_STRIDE) == 0x34306373u; /* "sc04" */
}

void sub_000766B0(void)
{
    static unsigned s_managed_depth = 0;
    uint32_t player = g_ecx;
    uint32_t saved;
    int known, suppress;

    if (!sc04_fix_enabled()) {
        sub_000766B0_gen();
        return;
    }

    cinema_lock();
    saved = MEM32(CINEMA_MIN_DELTA_VA);
    known = (saved == CINEMA_RETAIL_MIN || (s_managed_depth > 0 && saved == 0u));
    suppress = known && is_sc04_zero_delta(player);
    if (suppress) {
        MEM32(CINEMA_MIN_DELTA_VA) = 0u;
        s_managed_depth++;
    } else if (s_managed_depth > 0 && saved == 0u) {
        MEM32(CINEMA_MIN_DELTA_VA) = CINEMA_RETAIL_MIN;
    }
    sub_000766B0_gen();
    if (suppress)
        s_managed_depth--;
    if (known)
        MEM32(CINEMA_MIN_DELTA_VA) = saved;
    cinema_unlock();
}

/* ── Hot 2v2 CPU overrides (proven by LTO prof.bin: 23.5% of game:0 CPU) ──
 *
 * 1. sub_001F2983 (8.56%): D3DXMatrixMultiply(dst, a, b), stdcall ret 12.
 * 2. sub_001F2A81        : D3DXMatrixTranspose(dst, src), stdcall ret 8.
 * 3. sub_00118E30 (11.23%): 3-bone skinning 4x3 matrix blender -> 0x3A6210 + sub_00119910.
 * 4. sub_0021B7F0 (3.67%): D3D8 SetVertexShaderConstant pushbuffer writer.
 *
 * All four avoid volatile guest-RAM scalar traffic and SSE/MMX struct copies
 * while preserving bit-exact IEEE-754 mul+add order (no FMA rounding drift)
 * and exact x86 calling-convention / register-preservation semantics. */

void sub_001F2983(void)
{
    uint32_t dst_va = MEM32(esp + 4);
    uint32_t a_va   = MEM32(esp + 8);
    uint32_t b_va   = MEM32(esp + 12);
    const float *a  = (const float *)XBOX_PTR(a_va);
    const float *b  = (const float *)XBOX_PTR(b_va);
    float *dst      = (float *)XBOX_PTR(dst_va);

#ifdef __aarch64__
    /* Load all inputs before writing dst (safe when dst aliases a or b). */
    float32x4_t b0 = vld1q_f32(b + 0);
    float32x4_t b1 = vld1q_f32(b + 4);
    float32x4_t b2 = vld1q_f32(b + 8);
    float32x4_t b3 = vld1q_f32(b + 12);
    float32x4_t a0 = vld1q_f32(a + 0);
    float32x4_t a1 = vld1q_f32(a + 4);
    float32x4_t a2 = vld1q_f32(a + 8);
    float32x4_t a3 = vld1q_f32(a + 12);

    float32x4_t r0 = vaddq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(b0, a0, 0),
                                                    vmulq_laneq_f32(b1, a0, 1)),
                                         vmulq_laneq_f32(b2, a0, 2)),
                               vmulq_laneq_f32(b3, a0, 3));
    float32x4_t r1 = vaddq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(b0, a1, 0),
                                                    vmulq_laneq_f32(b1, a1, 1)),
                                         vmulq_laneq_f32(b2, a1, 2)),
                               vmulq_laneq_f32(b3, a1, 3));
    float32x4_t r2 = vaddq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(b0, a2, 0),
                                                    vmulq_laneq_f32(b1, a2, 1)),
                                         vmulq_laneq_f32(b2, a2, 2)),
                               vmulq_laneq_f32(b3, a2, 3));
    float32x4_t r3 = vaddq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(b0, a3, 0),
                                                    vmulq_laneq_f32(b1, a3, 1)),
                                         vmulq_laneq_f32(b2, a3, 2)),
                               vmulq_laneq_f32(b3, a3, 3));

    vst1q_f32(dst + 0,  r0);
    vst1q_f32(dst + 4,  r1);
    vst1q_f32(dst + 8,  r2);
    vst1q_f32(dst + 12, r3);
#else
    float out[16];
    for (int i = 0; i < 4; i++) {
        float x = a[i * 4 + 0], y = a[i * 4 + 1], z = a[i * 4 + 2], w = a[i * 4 + 3];
        for (int j = 0; j < 4; j++)
            out[i * 4 + j] = ((x * b[j] + y * b[4 + j]) + z * b[8 + j]) + w * b[12 + j];
    }
    memcpy(dst, out, sizeof(out));
#endif
    eax = dst_va;
    ecx = dst_va;
    esp += 16; /* stdcall ret 12 */
}

void sub_001F2A81(void)
{
    uint32_t dst_va = MEM32(esp + 4);
    uint32_t src_va = MEM32(esp + 8);
    const float *src = (const float *)XBOX_PTR(src_va);
    float *dst       = (float *)XBOX_PTR(dst_va);

#ifdef __aarch64__
    float32x4_t r0 = vld1q_f32(src + 0);
    float32x4_t r1 = vld1q_f32(src + 4);
    float32x4_t r2 = vld1q_f32(src + 8);
    float32x4_t r3 = vld1q_f32(src + 12);
    float32x4_t t0 = vtrn1q_f32(r0, r1);
    float32x4_t t1 = vtrn2q_f32(r0, r1);
    float32x4_t t2 = vtrn1q_f32(r2, r3);
    float32x4_t t3 = vtrn2q_f32(r2, r3);
    vst1q_f32(dst + 0,  vcombine_f32(vget_low_f32(t0),  vget_low_f32(t2)));
    vst1q_f32(dst + 4,  vcombine_f32(vget_low_f32(t1),  vget_low_f32(t3)));
    vst1q_f32(dst + 8,  vcombine_f32(vget_high_f32(t0), vget_high_f32(t2)));
    vst1q_f32(dst + 12, vcombine_f32(vget_high_f32(t1), vget_high_f32(t3)));
#else
    float out[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[j * 4 + i] = src[i * 4 + j];
    memcpy(dst, out, sizeof(out));
#endif
    eax = dst_va;
    ecx = src_va;
    esp += 12; /* stdcall ret 8 */
}

static void blend_bone_matrices(uint32_t weights_va, uint32_t bones_va,
                                uint32_t dst_va, int32_t count)
{
    const uint8_t *wptr  = (const uint8_t *)XBOX_PTR(weights_va);
    const uint8_t *bbase = (const uint8_t *)XBOX_PTR(bones_va);
    float *out           = (float *)XBOX_PTR(dst_va);
#ifdef __aarch64__
    float32x4_t row3 = vld1q_f32((const float *)XBOX_PTR(0x2E56E0u));
#else
    float row3[4];
    memcpy(row3, (const void *)XBOX_PTR(0x2E56E0u), sizeof(row3));
#endif

    for (int32_t i = 0; i < count; i++, wptr += 16, out += 16) {
        float w0, w1, w2, bf;
        uint32_t w1_bits, w2_bits;
        memcpy(&w0, wptr + 0,  4);
        memcpy(&w1, wptr + 4,  4);
        memcpy(&w2, wptr + 8,  4);
        memcpy(&bf, wptr + 12, 4);
        memcpy(&w1_bits, wptr + 4, 4);
        memcpy(&w2_bits, wptr + 8, 4);

        uint32_t packed = (uint32_t)(int32_t)bf;
        uint32_t b0 = (packed >> 24) & 0xFFu;
        const float *m0 = (const float *)(bbase + (b0 << 6));

#ifdef __aarch64__
        float32x4_t r0 = vmulq_n_f32(vld1q_f32(m0 + 0), w0);
        float32x4_t r1 = vmulq_n_f32(vld1q_f32(m0 + 4), w0);
        float32x4_t r2 = vmulq_n_f32(vld1q_f32(m0 + 8), w0);

        if (w1_bits != 0u) {
            uint32_t b1 = (packed >> 16) & 0xFFu;
            const float *m1 = (const float *)(bbase + (b1 << 6));
            r0 = vaddq_f32(r0, vmulq_n_f32(vld1q_f32(m1 + 0), w1));
            r1 = vaddq_f32(r1, vmulq_n_f32(vld1q_f32(m1 + 4), w1));
            r2 = vaddq_f32(r2, vmulq_n_f32(vld1q_f32(m1 + 8), w1));

            if (w2_bits != 0u) {
                uint32_t b2 = (packed >> 8) & 0xFFu;
                const float *m2 = (const float *)(bbase + (b2 << 6));
                r0 = vaddq_f32(r0, vmulq_n_f32(vld1q_f32(m2 + 0), w2));
                r1 = vaddq_f32(r1, vmulq_n_f32(vld1q_f32(m2 + 4), w2));
                r2 = vaddq_f32(r2, vmulq_n_f32(vld1q_f32(m2 + 8), w2));
            }
        }
        vst1q_f32(out + 0,  r0);
        vst1q_f32(out + 4,  r1);
        vst1q_f32(out + 8,  r2);
        vst1q_f32(out + 12, row3);
#else
        float r[12];
        for (int k = 0; k < 12; k++) r[k] = m0[k] * w0;
        if (w1_bits != 0u) {
            uint32_t b1 = (packed >> 16) & 0xFFu;
            const float *m1 = (const float *)(bbase + (b1 << 6));
            for (int k = 0; k < 12; k++) r[k] += m1[k] * w1;
            if (w2_bits != 0u) {
                uint32_t b2 = (packed >> 8) & 0xFFu;
                const float *m2 = (const float *)(bbase + (b2 << 6));
                for (int k = 0; k < 12; k++) r[k] += m2[k] * w2;
            }
        }
        memcpy(out, r, sizeof(r));
        memcpy(out + 12, row3, sizeof(row3));
#endif
    }
}

void sub_00118E30(void)
{
    uint32_t weights_va = MEM32(esp + 4);
    int32_t  max_count  = (int32_t)MEM32(esp + 8);
    uint32_t reg_base1  = MEM32(esp + 12);
    int32_t  reg_count1 = (int32_t)MEM32(esp + 16);
    uint32_t reg_base2  = MEM32(esp + 20);
    int32_t  reg_count2 = (int32_t)MEM32(esp + 24);
    uint32_t bones_va   = MEM32(esp + 28);

    int32_t n1 = (reg_count1 + ((reg_count1 >> 31) & 3)) >> 2;
    int32_t n2 = (reg_count2 + ((reg_count2 >> 31) & 3)) >> 2;

    if (n1 >= max_count) {
        n1 = max_count;
        n2 = 0;
    } else if (n1 + n2 >= max_count) {
        n2 = max_count - n1;
    }

    if (n1 > 0)
        blend_bone_matrices(weights_va, bones_va, 0x3A6210u, n1);

    /* Batch 1 always calls sub_00119910 (even when n1 <= 0, matching loc_00118E79). */
    PUSH32(esp, (uint32_t)reg_count1);
    PUSH32(esp, 0x3A6210u);
    PUSH32(esp, reg_base1);
    PUSH32(esp, 0x00118FA3u);
    sub_00119910();
    esp += 12;

    if (n2 > 0) {
        uint32_t dst2 = 0x3A6210u + ((uint32_t)n1 << 6);
        blend_bone_matrices(weights_va + ((uint32_t)n1 << 4), bones_va, dst2, n2);

        PUSH32(esp, (uint32_t)reg_count2);
        PUSH32(esp, dst2);
        PUSH32(esp, reg_base2);
        PUSH32(esp, 0x001190D8u);
        sub_00119910();
        esp += 12;
    }

    esp += 4; /* cdecl ret */
}

static inline uint32_t call_0021EF00_pb_flush(void)
{
    PUSH32(esp, 0x0021B8ABu);
    sub_0021EF00();
    return eax;
}

void sub_0021B7F0(void)
{
    uint32_t reg_idx = ecx;
    uint32_t src     = edx;
    uint32_t cnt     = MEM32(esp + 4);
    uint32_t pb      = MEM32(0x234770u);

    if (pb >= MEM32(0x234774u))
        pb = call_0021EF00_pb_flush();

    *(uint32_t *)XBOX_PTR(pb)     = 0x41EA4u;
    *(uint32_t *)XBOX_PTR(pb + 4) = reg_idx;
    pb += 8;

    if (cnt < 16u) {
        *(uint32_t *)XBOX_PTR(pb) = (cnt << 18) | 0xB80u;
        if (cnt)
            memcpy((void *)XBOX_PTR(pb + 4), (const void *)XBOX_PTR(src), cnt * 4u);
        pb += 4u + cnt * 4u;
    } else {
        for (;;) {
            *(uint32_t *)XBOX_PTR(pb) = 0x400B80u;
            memcpy((void *)XBOX_PTR(pb + 4), (const void *)XBOX_PTR(src), 64u);
            pb += 68u;
            cnt -= 16u;
            if (cnt == 0u)
                break;
            src += 64u;
            if (cnt < 16u) {
                *(uint32_t *)XBOX_PTR(pb) = (cnt << 18) | 0xB80u;
                memcpy((void *)XBOX_PTR(pb + 4), (const void *)XBOX_PTR(src), cnt * 4u);
                pb += 4u + cnt * 4u;
                break;
            }
            if (pb >= MEM32(0x234774u)) {
                MEM32(0x234770u) = pb;
                pb = call_0021EF00_pb_flush();
            }
        }
    }

    MEM32(0x234770u) = pb;
    ecx = 0;
    esp += 8; /* stdcall ret 4 */
}

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    /* The ICALL failure path stores esp through first (RECOMP_ICALL_FAIL_SYNC),
     * so the pushed return address names the call site. */
    fprintf(stderr, "[ICALL] Failed to resolve VA 0x%08X (total calls: %llu, "
            "called from 0x%08X)\n",
            va, (unsigned long long)g_icall_count, MEM32(g_esp));

    /* Dump last 16 call targets from the ring buffer */
    fprintf(stderr, "  Recent ICALL targets:\n");
    for (int i = 0; i < 16; i++) {
        int idx = (g_icall_trace_idx - 16 + i) & 15;
        if (g_icall_trace[idx])
            fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
    }
    fflush(stderr);
}

/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va)
{
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped %llu time(s) "
                    "(null or wild function pointer, at call #%llu, from 0x%08X)\n",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count, MEM32(g_esp));
    fflush(stderr);
}

/* ── Untranslated instructions ───────────────────────────────────────────
 *
 * The lifter emits RECOMP_UNIMPL(text, va) at every instruction it has no
 * translation for, in place of the bare comment it used to leave. The
 * instruction is still a no-op; this only stops the omission being silent.
 * RECOMP_UNIMPL_TRAP=1 aborts at the first hit, at the guest address of the
 * cause rather than wherever the damage surfaces. */
#include <stdlib.h>

void recomp_unimpl(const char *text, uint32_t va)
{
    static int printed;
    const char *trap = getenv("RECOMP_UNIMPL_TRAP");
    int stop = trap && *trap && *trap != '0';

    if (printed < 50 || stop) {
        printed++;
        fprintf(stderr,
                "[UNIMPL] untranslated instruction REACHED: `%s` at 0x%08X"
                " (a no-op; set RECOMP_UNIMPL_TRAP=1 to stop here)\n",
                text, va);
        fflush(stderr);
    }
    if (stop) abort();
}

/* ── Upstream QoL wrappers ─────────────────────────────────────────────── */
#include "options_volume.h"
#include "skip_intro.h"
#include "pc_restart_match.h"
#include "pc_songs.h"
#include "song_store.h"
#include "song_cursor.h"
#include "subtitles.h"
#include "pc_speech_subs.h"
#include "unlock_ram.h"
#include "fighter_portraits.h"

extern void nv2a_portrait_flush(void);

extern void __real_sub_0006BC90(void);
void __wrap_sub_0006BC90(void)
{
    defjam_skip_intro_enter();
    __real_sub_0006BC90();
}

extern void __real_sub_00079B60(void);
void __wrap_sub_00079B60(void)
{
    pc_restart_match_tick(g_ecx, 0x2Cu);
    __real_sub_00079B60();
}

extern void __real_sub_0007A8F0(void);
void __wrap_sub_0007A8F0(void)
{
    pc_restart_match_tick(g_ecx, 0x34u);
    __real_sub_0007A8F0();
}

extern void __real_sub_000CD0D0(void);
void __wrap_sub_000CD0D0(void)
{
    pc_restart_match_pause_button(g_ecx, MEM32(g_esp + 4));
    __real_sub_000CD0D0();
}

extern void __real_sub_00045180(void);
void __wrap_sub_00045180(void)
{
    uint32_t text = pc_restart_match_pause_text(MEM32(g_esp));
    if (text) {
        g_eax = text;
        g_esp += 8;
        return; /* thiscall ret 4 */
    }
    __real_sub_00045180();
}

extern void __real_sub_0001B0B0(void);
void __wrap_sub_0001B0B0(void)
{
    if (pc_restart_match_pause_heading(MEM32(g_esp)))
        MEMF(g_esp + 12u) = 2.0f;
    __real_sub_0001B0B0();
}

/* ── Custom Tracks (pc_songs / song_store / song_cursor) ───────────────── */
extern void sub_00013340_gen(void);
void sub_00013340(void)
{
    song_store_before_build(g_ecx);
    sub_00013340_gen();
    song_store_after_build();
}

extern void sub_00014540_gen(void);
void sub_00014540(void)
{
    uint32_t manager = g_ecx;
    song_store_before_load(manager);
    sub_00014540_gen();
    song_store_after_load(manager);
    options_volume_after_load(manager);
}

extern void sub_00020C40_gen(void);
void sub_00020C40(void) { song_store_build_playlist(sub_00020C40_gen, 0); }

extern void sub_00020D70_gen(void);
void sub_00020D70(void) { song_store_build_playlist(song_store_active() ? sub_00020C40_gen : sub_00020D70_gen, 1); }

extern void sub_0004FD80_gen(void);
void sub_0004FD80(void) { song_jukebox_build(sub_0004FD80_gen); }

extern void sub_00050E00_gen(void);
void sub_00050E00(void) { song_jukebox_enable(sub_00050E00_gen); }

extern void sub_00051140_gen(void);
void sub_00051140(void) { song_jukebox_disable(sub_00051140_gen); }

extern void sub_0004EEC0_gen(void);
void sub_0004EEC0(void) { song_jukebox_play(sub_0004EEC0_gen); }

extern void sub_00033590_gen(void);
void sub_00033590(void) { song_info_add(); }

extern void sub_00033630_gen(void);
void sub_00033630(void) { song_info_find(); }

extern void sub_0003BE50_gen(void);
void sub_0003BE50(void) { song_info_before_random(); sub_0003BE50_gen(); }

extern void sub_0003CFF0_gen(void);
void sub_0003CFF0(void)
{
    song_store_set_playlist(sub_0003CFF0_gen);
    song_store_playlist_built();
}

extern void sub_00068BA0_gen(void);
void sub_00068BA0(void)
{
    char text[192];
    uint32_t p = MEM32(g_esp + 4);
    int i;
    for (i = 0; p && i < (int)sizeof(text) - 1; i++) {
        char c = (char)MEM8(p + (uint32_t)i);
        if (!c) break;
        text[i] = c;
    }
    text[i] = 0;
    song_store_on_funccall(text);
    defjam_unlock_ram_on_funccall(text);
    sub_00068BA0_gen();
}

extern void sub_00077040_gen(void);
void sub_00077040(void)
{
    song_cursor_game_tick();
    defjam_unlock_ram_tick();
    sub_00077040_gen();
}

extern void sub_00131080_gen(void);
void sub_00131080(void)
{
    song_cursor_map_load();
    sub_00131080_gen();
}

extern void sub_001350E0_gen(void);
void sub_001350E0(void)
{
    song_cursor_play_node(MEM32(g_esp + 4));
    sub_001350E0_gen();
}

extern void sub_001A4D90_gen(void);
void sub_001A4D90(void)
{
    song_cursor_match_start();
    pc_speech_subs_clear_match();
    sub_001A4D90_gen();
}

/* ── Story & Voice Subtitles (subtitles.c / pc_speech_subs.c) ──────────── */
extern void sub_000DA8A0_gen(void);
void sub_000DA8A0(void)
{
    uint32_t state = g_ecx;
    sub_000DA8A0_gen();
    defjam_subtitles_after_nis_setup(state);
}

extern void sub_00034CF0_gen(void);
void sub_00034CF0(void)
{
    uint32_t p = MEM32(g_esp + 8);
    uint32_t fighter_idx = p ? MEM32(p) : 4u;
    uint8_t was_played = (fighter_idx < 4u) ? MEM8(fighter_idx * 0x64u + 0x3403BCu) : 1u;
    sub_00034CF0_gen();
    if (fighter_idx < 4u && !was_played && MEM8(fighter_idx * 0x64u + 0x3403BCu) != 0u) {
        uint32_t slot = 0;
        for (uint32_t f = 0; f < fighter_idx; f++) {
            if (MEM32(f * 0x64u + 0x3403A4u) != 0xFFFFFFFFu &&
                MEM32(f * 0x64u + 0x3403B4u) != 0xFFFFFFFFu) {
                slot++;
            }
        }
        pc_speech_subs_play_intro(slot);
    }
}

extern void sub_00034DE0_gen(void);
void sub_00034DE0(void)
{
    pc_speech_subs_reset();
    sub_00034DE0_gen();
}

extern void sub_00034E10_gen(void);
void sub_00034E10(void)
{
    uint32_t p = MEM32(g_esp + 8);
    uint32_t fighter_idx = p ? MEM32(p) : 4u;
    uint8_t was_played = (fighter_idx < 4u) ? MEM8(fighter_idx * 0x64u + 0x3403BDu) : 1u;
    sub_00034E10_gen();
    if (fighter_idx < 4u && !was_played && MEM8(fighter_idx * 0x64u + 0x3403BDu) != 0u) {
        pc_speech_subs_play_extro(fighter_idx);
    }
}

extern void sub_00034FA0_gen(void);
void sub_00034FA0(void)
{
    pc_speech_subs_reset();
    sub_00034FA0_gen();
}

/* ── HD Story Portraits (fighter_portraits.c: 384x384 / 96x96) ─────────── */
extern void sub_00017D90_gen(void);
void sub_00017D90(void)
{
    int is_port = (MEM32(g_esp) == 0x000180BDu);
    if (is_port)
        defjam_portrait_begin(g_ecx, MEM32(g_esp + 4));
    sub_00017D90_gen();
}

extern void sub_00018600_gen(void);
void sub_00018600(void)
{
    if (MEM32(g_esp) == 0x000179F0u) {
        nv2a_portrait_flush();
        defjam_portrait_store(128u, MEM32(g_esp + 4), MEM32(g_esp + 8));
    }
    sub_00018600_gen();
}

extern void sub_00018640_gen(void);
void sub_00018640(void)
{
    if (MEM32(g_esp) == 0x000179E7u) {
        nv2a_portrait_flush();
        defjam_portrait_store(32u, MEM32(g_esp + 4), MEM32(g_esp + 8));
    }
    sub_00018640_gen();
}

/* ── Suppress all in-game save / autosave popups when Unlock-in-RAM is active ── */
extern void sub_00144F20(void); /* Flash/UI command dispatcher */

static void mc_skip_save_popup(void)
{
    MEM8(0x0039FCE8u) = 0; /* mAutosave = 0 */

    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;

    /* Hide the Xbox memory-access icon if it was left visible (matches
     * sub_000D3390_gen / sub_000D1620). */
    if (MEM8(0x0039FD16u) != 0) {
        g_esp -= 4; MEM32(g_esp) = 0;
        g_esp -= 4; MEM32(g_esp) = 0;
        g_esp -= 4; MEM32(g_esp) = 0;
        g_esp -= 4; MEM32(g_esp) = 0x002B05FCu; /* "_level0._root.hideMemAccessIcon" */
        g_esp -= 4; MEM32(g_esp) = 0;           /* dummy return address */
        sub_00144F20();
        g_esp = saved_esp;
        MEM8(0x0039FD16u) = 0;
    }

    /* Same completion signal sub_000D16F0 sends when no popup is opened. */
    g_esp -= 4; MEM32(g_esp) = 0;
    g_esp -= 4; MEM32(g_esp) = 0;
    g_esp -= 4; MEM32(g_esp) = 0;
    g_esp -= 4; MEM32(g_esp) = 0x002B0B60u; /* "_level0._root.MCOPComplete" */
    g_esp -= 4; MEM32(g_esp) = 0;           /* dummy return address */
    sub_00144F20();

    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;

    g_esp += 4; /* pop caller return address (cdecl, 0 params) */
}

static void mc_call_cdecl0(void (*fn)(void))
{
    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;

    g_esp -= 4; MEM32(g_esp) = 0; /* dummy return address */
    fn();

    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    g_esp += 4; /* pop caller return address (cdecl) */
}

static void mc_call_cdecl1(void (*fn)(void), uint32_t arg0)
{
    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;

    g_esp -= 4; MEM32(g_esp) = arg0;
    g_esp -= 4; MEM32(g_esp) = 0; /* dummy return address */
    fn();

    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    g_esp += 4; /* pop caller return address (cdecl) */
}

extern void sub_000D1C30(void); /* AutosaveWarningCB / AutosaveFailedCB continuation */
extern void sub_000D26C0(void); /* ConfirmSaveCB ("No") continuation */
extern void sub_000D2980(void); /* AskAutosaveConfirmCB ("Yes, disable autosave") continuation */

extern void sub_000D16F0_gen(void);
void sub_000D16F0(void) /* AskAutosave */
{
    if (defjam_unlock_ram_is_tainted()) {
        mc_skip_save_popup();
        return;
    }
    sub_000D16F0_gen();
}

extern void sub_000D18C0_gen(void);
void sub_000D18C0(void) /* AskAutosaveConfirm */
{
    if (defjam_unlock_ram_is_tainted()) {
        /* Match MemCard.AskAutosaveConfirmCB (sub_000523D0) "confirm no autosave" */
        mc_call_cdecl1(sub_000D2980, 0);
        return;
    }
    sub_000D18C0_gen();
}

extern void sub_000D1990_gen(void);
void sub_000D1990(void) /* AutosaveFailed (~MEMCARD_AUTOSVEOFF) */
{
    if (defjam_unlock_ram_is_tainted()) {
        /* Match MemCard.AutosaveFailedCB (sub_00052410) "continue without autosave" */
        mc_call_cdecl0(sub_000D1C30);
        return;
    }
    sub_000D1990_gen();
}

extern void sub_000D1A60_gen(void);
void sub_000D1A60(void) /* AutoSaveWarning */
{
    if (defjam_unlock_ram_is_tainted()) {
        uint32_t arg0 = MEM32(g_esp + 4);
        if (arg0 == 0 || arg0 == 0xBu) {
            /* Match MemCard.AutosaveWarningCB (sub_00052450) -> sub_000D1C30()
             * so the initial Options/Beatbox load scan still runs. */
            mc_call_cdecl0(sub_000D1C30);
            return;
        }
        mc_skip_save_popup();
        return;
    }
    sub_000D1A60_gen();
}

extern void sub_000D1B60_gen(void);
void sub_000D1B60(void) /* AutosaveFailed (~MEMCARD_MAXSAVES) */
{
    if (defjam_unlock_ram_is_tainted()) { mc_skip_save_popup(); return; }
    sub_000D1B60_gen();
}

extern void sub_000D24D0_gen(void);
void sub_000D24D0(void) /* ConfirmSave (MEMCARD_WISHTOSVE_XBOX) */
{
    if (defjam_unlock_ram_is_tainted()) {
        /* Match MemCard.ConfirmSaveCB (sub_00052AB0) "No" */
        mc_call_cdecl0(sub_000D26C0);
        return;
    }
    sub_000D24D0_gen();
}

extern void sub_000D3390_gen(void);
void sub_000D3390(void) /* ASFailedOption (~MEMCARD_AUTOSVEOFF) */
{
    if (defjam_unlock_ram_is_tainted()) {
        MEM32(0x0039FD04u) = 0;
        mc_skip_save_popup();
        return;
    }
    sub_000D3390_gen();
}
