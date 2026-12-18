#pragma once
#include <stdbool.h>

bool muse_gojo_ui_enabled(void);
/* LVGL thread only. */
void muse_gojo_ui_build(void);
void muse_gojo_ui_tick(void);
bool muse_gojo_ui_wifi_open(void);
void muse_gojo_ui_raise(void);
/* Input task -> LVGL. */
bool muse_gojo_ui_task_active(void);
bool muse_gojo_ui_power_pending(void);
void muse_gojo_ui_power(bool long_press);
void muse_gojo_ui_voice_hint(bool offline);
