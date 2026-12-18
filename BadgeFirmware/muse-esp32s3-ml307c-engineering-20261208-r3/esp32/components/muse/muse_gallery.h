/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 图库（勋章模式）：PC 端裁剪好的整屏图片存进 files 分区，菜单选中后全屏常驻。 */

#define MUSE_GALLERY_SLOTS 24
#define MUSE_GALLERY_LEGACY_SLOTS 3
#define MUSE_GALLERY_JPEG_MAX (65536u - 20u)
#define MUSE_GALLERY_NAME_BYTES 72

void muse_gallery_start(void);

/* Restore the last explicit choice, falling back to the first readable image. */
bool muse_gallery_restore(void);

/* Set a complete permutation of occupied physical slots, or count=0 to reset.
 * get_order writes at most cap IDs, appending newer images in slot order. */
bool muse_gallery_set_order(const uint8_t *slots, size_t count);
size_t muse_gallery_get_order(uint8_t *slots, size_t cap);

/* 加载某个槽位并激活勋章模式（复用已读进 PSRAM 的数据）。 */
bool muse_gallery_select(int slot);

/* 切到下一个 / 上一个有内容的槽位。 */
bool muse_gallery_next(void);
bool muse_gallery_prev(void);
/* Timer-driven step: never overwrite the last manual choice in NVS. */
bool muse_gallery_advance(void);

/* 旧 RGB565 图释放前，其余六页不可清空或写入。 */
bool muse_gallery_clear(int slot);
bool muse_gallery_remove_if_idle(int slot, uint32_t crc);
bool muse_gallery_descriptor(int slot, uint32_t *crc, bool *jpeg);
/* Check occupancy inside the writer gate. Never replace an existing image. */
bool muse_gallery_add_jpeg(int slot, const uint8_t *data, size_t len);
bool muse_gallery_prepare_slot(int slot);

/* Web upload owns the prepared frame until a successful commit transfers it. */
typedef struct gallery_frame gallery_frame_t;
gallery_frame_t *muse_gallery_prepare_frame(void);
uint16_t *muse_gallery_frame_pixels(gallery_frame_t *frame);
void muse_gallery_discard_frame(gallery_frame_t *frame);
bool muse_gallery_commit_jpeg(int slot, const uint8_t *data, size_t len, uint32_t crc,
                              gallery_frame_t *decoded);
void muse_gallery_drop_pending(void);

/* True for occupied or writable slots, not for pages hidden by an RGB565 image. */
bool muse_gallery_slot_available(int slot);

/* Caller has verified transport CRC and decoded a 466x466 baseline JPEG. */
bool muse_gallery_store_jpeg(int slot, const uint8_t *data, size_t len);
size_t muse_gallery_read_jpeg(int slot, size_t offset, uint8_t *dst, size_t count, size_t *total);

/* 某槽位是否有图（读头部，不加载像素）。 */
bool muse_gallery_slot_has(int slot);

/* Only from a task permitted to access NVS. NULL on success, otherwise
 * a short protocol error. No image bytes or headers are modified. */
const char *muse_gallery_info(int slot, uint32_t *crc, char name[MUSE_GALLERY_NAME_BYTES+1]);
const char *muse_gallery_set_name(int slot, uint32_t crc, const char *name);

/* 正在显示的槽位；0 表示没在勋章模式。 */
int muse_gallery_current_slot(void);

/* 换图计数：每次切槽 +1，UI 据此重挂图片源。 */
uint32_t muse_gallery_generation(void);

/* 勋章模式自动轮播：间隔秒数（默认 0，暂停）。 */
void muse_gallery_set_carousel(uint32_t seconds);
uint32_t muse_gallery_carousel(void);
/* Bits 0..4: breathe, sparkle, snow, hearts, halo. Bits 5..6: slow/normal/fast. */
unsigned muse_gallery_effects(void);
bool muse_gallery_set_effects(unsigned value);

/* LVGL 任务专用。共享的 64x64 缩略图仅在下一次请求前有效，调用方须立即复制。 */
const uint16_t *muse_gallery_slot_pixels(int slot, int *w, int *h);

/* 通知 UI 立刻显示（不等下一次 tick）。 */
void muse_gallery_show_ui(void);

/* 获取当前全屏图的一份显示引用（RGB565）；未激活返回 NULL。
 * 即使切槽或退出，引用仍然有效。每次非空获取须在 LVGL 解绑并清除缓存后释放一次。 */
const uint16_t *muse_gallery_pixels(int *w, int *h);
void muse_gallery_display_release(const uint16_t *px);
bool muse_gallery_active(void);

/* 退出勋章模式 */
void muse_gallery_exit(void);

/* 串口命令入口；识别则返回 true */
bool muse_gallery_console(const char *line);

/* 标准 zlib CRC-32（与 PC 端 zlib.crc32 一致） */
uint32_t muse_gallery_crc16(const void *data, size_t size);

/* ---- 旧 RGB565 上传仅供 1..3 且无同组 JPEG 子页时使用 ---- */
bool muse_gallery_upload_begin(int slot, size_t bytes);
size_t muse_gallery_upload_append(const uint8_t *data, size_t len);
size_t muse_gallery_upload_len(void);
size_t muse_gallery_upload_cap(void);
bool muse_gallery_upload_commit(void);
void muse_gallery_upload_abort(void);
