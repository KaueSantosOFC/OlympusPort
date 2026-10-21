#ifndef RUNTIME_NX_H
#define RUNTIME_NX_H

#include <switch.h>
#include <stdbool.h>
#include <stdint.h>
#include "switch_config.h"

typedef struct {
    PadState pad;
    uint64_t buttons_down;
    uint64_t buttons_held;
    float    left_stick_x;
    float    left_stick_y;
    float    right_stick_x;
    float    right_stick_y;
} NxInput;

bool nx_runtime_init(const SwitchConfig *config);
void nx_runtime_exit(void);

void nx_input_poll(NxInput *input);
void nx_apply_clock_boost(void);

#endif /* RUNTIME_NX_H */
