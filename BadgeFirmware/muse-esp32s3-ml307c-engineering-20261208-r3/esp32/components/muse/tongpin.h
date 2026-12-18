#pragma once
#include <stdint.h>
#include <stdbool.h>

// Commands are issued on the LVGL task. The network worker never calls LVGL.
typedef enum {
    CAST_OFF, CAST_WAIT, CAST_CONFIRM, CAST_DOWNLOAD, CAST_READY, CAST_FRAME,
    CAST_DRAWING, CAST_VISIBLE, CAST_OFFLINE, CAST_TIMEOUT, CAST_BUSY, CAST_FAILED
} cast_phase_t;

void tongpin_open(void);
void tongpin_demo_poll(void);
void tongpin_close(void);
cast_phase_t tongpin_phase(void);
uint32_t tongpin_code(void);
void tongpin_accept(uint32_t code);
// On success LVGL owns these RGB565 pixels until the view is destroyed.
uint16_t *tongpin_take(void);
void tongpin_drawn(void);
void tongpin_release(uint16_t *pixels);
