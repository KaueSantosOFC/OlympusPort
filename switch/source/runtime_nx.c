#include "../include/runtime_nx.h"
#include <stdio.h>
#include <string.h>

static bool g_boost_applied = false;

void nx_apply_clock_boost(void) {
    /* Safe Handheld Overclock for Tegra X1 via clkrst */
    ClkrstSession session;
    Result rc = clkrstOpenSession(&session, PcvModuleId_CpuBus, 3);
    if (R_SUCCEEDED(rc)) {
        clkrstSetClockRate(&session, SWITCH_CPU_CLOCK_HZ);
        clkrstCloseSession(&session);
        g_boost_applied = true;
    }

    rc = clkrstOpenSession(&session, PcvModuleId_GPU, 3);
    if (R_SUCCEEDED(rc)) {
        clkrstSetClockRate(&session, SWITCH_GPU_CLOCK_HZ);
        clkrstCloseSession(&session);
    }

    rc = clkrstOpenSession(&session, PcvModuleId_EMC, 3);
    if (R_SUCCEEDED(rc)) {
        clkrstSetClockRate(&session, SWITCH_EMC_CLOCK_HZ);
        clkrstCloseSession(&session);
    }
}

bool nx_runtime_init(const SwitchConfig *config) {
    /* Initialize RomFS only if embedded archive is available */
    /* (God of War III loads directly from SDMC filesystem) */

    /* Initialize Default Controller */
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);

    /* Apply Hardware Clocks */
    /* clocks: clocks_nx.c, from the watchdog once the log is open (this boost ran without
     * clkrstInitialize, and a clock manager put its own rates back anyway) */
    (void)config;

    return true;
}

void nx_input_poll(NxInput *input) {
    if (!input) return;

    padUpdate(&input->pad);
    input->buttons_down = padGetButtonsDown(&input->pad);
    input->buttons_held = padGetButtons(&input->pad);

    HidAnalogStickState l_stick = padGetStickPos(&input->pad, 0);
    HidAnalogStickState r_stick = padGetStickPos(&input->pad, 1);

    input->left_stick_x = (float)l_stick.x / 32767.0f;
    input->left_stick_y = (float)l_stick.y / 32767.0f;
    input->right_stick_x = (float)r_stick.x / 32767.0f;
    input->right_stick_y = (float)r_stick.y / 32767.0f;
}

void nx_runtime_exit(void) {
}
