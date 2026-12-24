/* Quick Rematch uses the fight's native pause confirmation.
 * Hold R3 + L + R for 1 second during a fight to open "REMATCH?".
 *
 * Adapted from DefJamFFNY-recomp src/hooks/pc_restart_match.c.
 */
#include "pc_restart_match.h"
#define RECOMP_GENERATED_CODE
#include "recomp_funcs.h"
#include "input/xinput_xbox.h"

#include <stdio.h>
#include <time.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

extern void sub_00029680(void); /* guest allocator */
extern void sub_00077020(void); /* request restart on the mode manager's next tick */
extern void sub_000BD720(void); /* pause audio event */
extern void sub_000CCF20(void); /* initialize the native pause menu */
extern void sub_000D8DD0(void); /* venue post-effect event handler */

enum {
    MODE_MANAGER = 0x002FB1A4u,
    PAUSE_AUDIO_MANAGER = 0x002FB1BCu,
    MATCH_STATE = 0x00376F80u,
    MATCH_PHASE = 0x003B8F30u,
    MATCH_FLAGS = 0x0039C0C0u,
    REMATCH_FLAGS = 0x0037514Cu,
    REMATCH_FLAG = 0x400u,
    POST_EFFECT_MANAGER = 0x003A0188u,
    POST_EFFECT_PRESET = 0x80,
    POST_EFFECT_BLEND_TICKS = 0x84,
    POST_EFFECT_PREVIOUS_PRESET = 0x90,
    POST_EFFECT_BLAZIN_PRESET = 1,
    PORT_COUNT = 4,
    HOLD_MS = 1000,
    PAUSE_STATE = 0x24,
    PAUSE_ROW = 0x28,
    PAUSE_PORT = 0x2C,
    PAUSE_YES = 0x20,
    PAUSE_ENABLED = 0x23,
    PAUSE_MENU = 1,
    PAUSE_CONFIRMATION = 4,
    PAUSE_CONFIRM_BUTTON = 0x10,
};

static struct {
    uint64_t since;
    int holding, fired;
} s_hold[PORT_COUNT];

static struct {
    uint32_t screen, pause, return_port, return_row;
    int port, accepted;
} s_prompt;

static volatile int s_manual_trigger = 0;

int pc_restart_match_trigger(void)
{
    uint32_t match_state = MEM32(MATCH_STATE);
    if (MEM32(MATCH_PHASE) != 1u || (match_state != 5u && match_state != 8u))
        return 0;
    s_manual_trigger = 1;
    return 1;
}

static uint32_t s_question;

static uint64_t now_ms(void)
{
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick()) / 1000000ull;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
#endif
}

static uint32_t call_cdecl_ret(void (*fn)(void), uint32_t ecx_val, int nargs, const uint32_t *args)
{
    uint32_t saved_eax = g_eax, saved_ecx = g_ecx, saved_edx = g_edx;
    uint32_t saved_ebx = g_ebx, saved_esi = g_esi, saved_edi = g_edi;
    uint32_t saved_esp = g_esp;
    uint32_t ret;

    g_ecx = ecx_val;
    g_esp -= (uint32_t)(4 + nargs * 4);
    MEM32(g_esp) = 0;
    for (int i = 0; i < nargs; i++)
        MEM32(g_esp + 4u + (uint32_t)i * 4u) = args[i];
    fn();
    ret = g_eax;
    g_esp = saved_esp;
    g_eax = saved_eax; g_ecx = saved_ecx; g_edx = saved_edx;
    g_ebx = saved_ebx; g_esi = saved_esi; g_edi = saved_edi;
    return ret;
}

static int read_chord(int port, int *held)
{
    XBOX_INPUT_STATE pad;
    int connected = xbox_InputGetState((DWORD)port, &pad) == ERROR_SUCCESS;
    *held = connected && (pad.Gamepad.wButtons & XBOX_GAMEPAD_RIGHT_THUMB) &&
            pad.Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] >= 128 &&
            pad.Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] >= 128;
    return connected;
}

static int prepare_question(void)
{
    static const uint16_t question[] = {'R','E','M','A','T','C','H','?',0};
    if (!s_question) {
        const uint32_t args[] = {sizeof(question), 0x0029D4B4u, 0};
        s_question = call_cdecl_ret(sub_00029680, 0, 3, args);
        if (s_question)
            for (unsigned i = 0; i < sizeof(question) / sizeof(question[0]); ++i)
                MEM16(s_question + i * 2) = question[i];
    }
    return s_question != 0;
}

static void pause_audio(int paused)
{
    if (MEM32(PAUSE_AUDIO_MANAGER)) {
        const uint32_t args[] = {paused ? 0xF0000000u : 0xF0000001u, 0};
        call_cdecl_ret(sub_000BD720, 0, 2, args);
    }
}

static void open_prompt(uint32_t screen, uint32_t pause, int port)
{
    uint32_t state = MEM32(pause + PAUSE_STATE);
    if (!prepare_question())
        return;

    if (!state) {
        call_cdecl_ret(sub_000CCF20, pause, 0, NULL);
        pause_audio(1);
    }

    s_prompt.screen = screen;
    s_prompt.pause = pause;
    s_prompt.return_row = state ? MEM32(pause + PAUSE_ROW) : 0;
    s_prompt.return_port = state ? MEM32(pause + PAUSE_PORT) : (uint32_t)port;
    s_prompt.port = port;
    s_prompt.accepted = 0;
    MEM32(pause + PAUSE_PORT) = (uint32_t)port;
    MEM8(pause + PAUSE_YES) = 0;
    MEM32(pause + PAUSE_STATE) = PAUSE_CONFIRMATION;
    fprintf(stderr, "[REMATCH] prompt opened by pad %d\n", port + 1);
}

void pc_restart_match_tick(uint32_t screen, uint32_t pause_offset)
{
    uint32_t manager = MEM32(MODE_MANAGER);
    uint32_t pause = MEM32(screen + pause_offset);
    uint32_t match_state = MEM32(MATCH_STATE);
    int eligible = manager && MEM32(manager + 0x18u) == screen &&
                   !MEM8(manager + 0x21u) && !MEM32(manager + 0x24u) &&
                   !MEM32(screen + 0x24u) && MEM32(MATCH_PHASE) == 1u &&
                   (match_state == 5u || match_state == 8u) &&
                   !(MEM32(MATCH_FLAGS) & 0x40u) && pause && MEM8(pause + PAUSE_ENABLED);
    uint64_t now = now_ms();
    int allow_hold = eligible && !s_prompt.pause && MEM32(pause + PAUSE_STATE) <= PAUSE_MENU;
    int requester = -1;
    unsigned connected = 0;

    for (int port = 0; port < PORT_COUNT; ++port) {
        int held;
        if (read_chord(port, &held))
            connected |= 1u << port;
        if (!held) {
            s_hold[port].holding = s_hold[port].fired = 0;
        } else if (!allow_hold) {
            s_hold[port].fired = 1;
        } else if (!s_hold[port].holding) {
            s_hold[port].holding = 1;
            s_hold[port].since = now;
        } else if (!s_hold[port].fired && now - s_hold[port].since >= HOLD_MS) {
            s_hold[port].fired = 1;
            if (requester < 0)
                requester = port;
        }
    }

    if (s_prompt.pause) {
        if (screen != s_prompt.screen || pause != s_prompt.pause) {
            s_prompt.pause = 0;
            return;
        }

        int owner_connected = (connected & (1u << s_prompt.port)) != 0;
        if (!s_prompt.accepted && owner_connected &&
            MEM32(pause + PAUSE_STATE) == PAUSE_CONFIRMATION)
            return;

        s_prompt.pause = 0;
        if (s_prompt.accepted && eligible) {
            MEM32(pause + PAUSE_STATE) = 0;
            pause_audio(0);
            if (MEM32(POST_EFFECT_MANAGER + POST_EFFECT_PRESET) == POST_EFFECT_BLAZIN_PRESET ||
                (MEM32(POST_EFFECT_MANAGER + POST_EFFECT_BLEND_TICKS) &&
                 MEM32(POST_EFFECT_MANAGER + POST_EFFECT_PREVIOUS_PRESET) == POST_EFFECT_BLAZIN_PRESET)) {
                const uint32_t args[] = {0xF000000Cu, 0};
                call_cdecl_ret(sub_000D8DD0, 0, 2, args);
            }
            MEM32(REMATCH_FLAGS) |= REMATCH_FLAG;
            call_cdecl_ret(sub_00077020, manager, 0, NULL);
            fprintf(stderr, "[REMATCH] confirmed restart\n");
            return;
        }

        MEM32(pause + PAUSE_STATE) = PAUSE_MENU;
        MEM32(pause + PAUSE_ROW) = s_prompt.return_row;
        uint32_t return_port = s_prompt.return_port;
        if (return_port >= PORT_COUNT || !(connected & (1u << return_port))) {
            for (int port = 0; port < PORT_COUNT; ++port) {
                if (connected & (1u << port)) {
                    return_port = (uint32_t)port;
                    break;
                }
            }
        }
        MEM32(pause + PAUSE_PORT) = return_port;
        fprintf(stderr, "[REMATCH] returned to pause\n");
        return;
    }

    if (s_manual_trigger) {
        s_manual_trigger = 0;
        if (allow_hold && requester < 0)
            requester = 0;
    }

    if (requester >= 0)
        open_prompt(screen, pause, requester);
}

void pc_restart_match_pause_button(uint32_t pause, uint32_t button)
{
    if (s_prompt.pause == pause && button == PAUSE_CONFIRM_BUTTON &&
        MEM32(pause + PAUSE_STATE) == PAUSE_CONFIRMATION && MEM8(pause + PAUSE_YES)) {
        s_prompt.accepted = 1;
        MEM8(pause + PAUSE_YES) = 0;
    }
}

uint32_t pc_restart_match_pause_text(uint32_t caller)
{
    if (!s_prompt.pause)
        return 0;
    if (caller == 0x000CF3D3u)
        return s_question;
    if (caller == 0x000CF4A0u)
        return s_question + 16;
    return 0;
}

int pc_restart_match_pause_heading(uint32_t caller)
{
    return s_prompt.pause && (caller == 0x000CF3FCu || caller == 0x000CF40Cu);
}
