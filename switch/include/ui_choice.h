/* On-screen list of the system dialogs (source/ui_choice.c), drawn by the renderer */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define UI_PANEL_W 760
#define UI_PANEL_H 450
int gow3gpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus);
int gow3gpu_choice_poll(void);
/* The panel (UI_PANEL_W x UI_PANEL_H RGBA8) while a list is open, locked until
 * ui_choice_panel_unlock; NULL (not locked) when none is open. `version` changes with it. */
const uint32_t *ui_choice_panel_lock(uint32_t *version);
void ui_choice_panel_unlock(void);
#ifdef __cplusplus
}
#endif
