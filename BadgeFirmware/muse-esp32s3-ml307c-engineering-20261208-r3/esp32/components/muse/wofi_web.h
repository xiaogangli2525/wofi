#pragma once
#include <stddef.h>
#include <stdbool.h>

// LVGL is the only caller. A worker owns the AP and HTTP server.
void wofi_web_open(void);
void wofi_web_close(void);
bool wofi_web_running(void);
bool wofi_web_take_selection(void);
int wofi_web_info(char *ssid, size_t ns, char *key, size_t nk);
