/*
 * 吧唧专用 BLE 传图服务（APK 用）。见 muse_blex.c 顶部的协议说明。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Queue the companion once, before the shared NimBLE host starts. */
void muse_blex_register(void);
/* Local-only enrollment; an existing owner never needs a new window. */
void muse_blex_storage_ready(void);
bool muse_blex_bound(void);
uint32_t muse_blex_passkey(void);
void muse_blex_host_config(void);
uint32_t muse_blex_compare(void);
void muse_blex_answer(uint32_t token, bool accept);
void muse_blex_unbind(void);
void muse_blex_factory_reset(void);
struct ble_gap_event;
int muse_blex_muse_gap(struct ble_gap_event *event);
void muse_blex_window_set(bool open);
int muse_blex_window_seconds(void);
bool muse_blex_connected(void);
bool muse_blex_upload_busy(void);
/* Called on the keeper, not the UI, for expiry and shutdown. */
bool muse_blex_window_poll(void);
