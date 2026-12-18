/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0.
 *
 * 图库（勋章模式）：把 PC 端裁剪好的整屏图片存进 files 分区，供菜单选择后
 * 全屏常驻显示。与形象包共用分区但互不覆盖。
 *
 * 分区布局（files，4 MB）：
 *   0x000000 .. 0x280000  形象包（muse_pixel_avatar.c 使用）
 *   0x280000 .. 0x3D0000  3 个旧槽，每组 7 页；首页 ID 1..3，子页 ID 4..21
 *   0x3D0000 .. 0x400000  末尾 3 页 ID 22..24；每个 JPEG 独占 64 KiB
 *
 * 每槽：
 *   [magic "GLRY" 或 "GJPG"][u16 w][u16 h][u32 size][u32 crc][u32 reserved] = 20 B
 *   [RGB565 数据 w*h*2 或 JPEG 数据 size 字节]
 *
 * 串口命令：
 *   >gallery                      列表
 *   >gallery.put=<slot>,<bytes>   开始上传到槽位（slot 1..3）
 *   >gallery.chunk=<hex>          追加
 *   >gallery.commit               校验并写入
 *   >gallery.select=<slot>        命中并进入勋章模式
 *   >gallery.clear=<slot>         删除该槽
 *   >gallery.exit                 退出勋章模式
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_gallery.h"
#include "badge_jpeg.h"

#define TAG "gallery"

#define GALLERY_MAGIC   0x59524C47u   /* "GLRY" */
#define JPEG_MAGIC      0x47504A47u   /* "GJPG" */
#define GALLERY_BASE    (2560 * 1024)   /* 形象包占 0..2.5MB，图库从 2.5MB 起 */
#define GALLERY_SLOTS   MUSE_GALLERY_SLOTS
#define GALLERY_SLOT_SZ (448 * 1024)
#define PAGE_BYTES      (64u * 1024u)
#define LEGACY_SLOTS    MUSE_GALLERY_LEGACY_SLOTS
#define GROUP_PAGES     7
#define CHILDREN        (GROUP_PAGES - 1)
#define GROUP_END       (LEGACY_SLOTS * GROUP_PAGES)
#define GALLERY_MAX_W   466
#define GALLERY_MAX_H   466
#define GALLERY_HDR     20
#define CHUNK_MAX       2048

typedef struct {
    uint32_t magic;
    uint16_t w, h;
    uint32_t size;
    uint32_t crc;
    uint32_t reserved;
} gallery_hdr_t;

_Static_assert(sizeof(gallery_hdr_t) == GALLERY_HDR, "gallery header incompatible");
_Static_assert(PAGE_BYTES - GALLERY_HDR == MUSE_GALLERY_JPEG_MAX, "JPEG limit mismatch");
_Static_assert(GALLERY_SLOT_SZ == GROUP_PAGES * PAGE_BYTES, "legacy geometry mismatch");
_Static_assert(GALLERY_BASE + GALLERY_SLOTS * PAGE_BYTES == 0x400000, "gallery partition overrun");

static const esp_partition_t *s_part;
/* The current selection owns one reference; each display acquisition owns
 * another. Never hold the lock across I/O, allocation, free or LVGL calls. */
struct gallery_frame {
    unsigned refs;
    int slot, w, h;
    uint16_t pixels[];
};
_Static_assert(offsetof(gallery_frame_t, pixels) % 16 == 0, "JPEG output alignment");
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static gallery_frame_t *s_current;
static gallery_frame_t *s_pending;
static uint32_t s_gen;
static uint32_t s_request;        /* cancel an in-flight load on exit or newer selection */
static atomic_uint s_carousel_s = 0;
/* One startup scan, then an in-memory index for ATT reads and carousel ticks. */
static atomic_bool s_ready, s_writing;
static gallery_hdr_t s_index[GALLERY_SLOTS];
/* Gallery preferences never move pixels or change slot IDs. */
#define PREF_NS "badge_gallery"
static atomic_uint s_effects = 32; /* static picture, normal speed */

unsigned muse_gallery_effects(void) { return atomic_load(&s_effects); }

bool muse_gallery_set_effects(unsigned value)
{
    if (value >= 96 || !s_ready || atomic_exchange(&s_writing, true)) return false;
    bool ok = value == s_effects;
    nvs_handle_t h;
    if (!ok && nvs_open(PREF_NS, NVS_READWRITE, &h) == ESP_OK) {
        ok = nvs_set_u64(h, "effects", value) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        if (ok) s_effects = value;
    }
    s_writing = false;
    if (ok) ESP_LOGI(TAG, "effects mask=%u speed=%u", value & 31, value >> 5);
    return ok;
}
static uint8_t s_order[GALLERY_SLOTS]; /* zero-terminated unless full */
static uint64_t s_manual, s_saved_manual; /* content CRC in high bits, slot in low byte */
static bool s_saving_manual;

/* 上传状态 */
static uint8_t *s_up;
static size_t s_up_cap, s_up_len;
static int s_up_slot;
static bool s_up_open;

/* 标准 zlib CRC-32，与 PC 端 zlib.crc32 一致 */
uint32_t muse_gallery_crc16(const void *data, size_t size)
{
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(0, data, size);
#else
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;
    while (size--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; i++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
#endif
}

static bool valid_id(int slot) { return slot >= 1 && slot <= GALLERY_SLOTS; }

/* Called before publishing s_ready. NVS already checks the integrity of blobs;
 * sanitize old data and drop deleted images, retaining relative order. */
static void load_preferences(void)
{
    memset(s_order, 0, sizeof(s_order));
    s_manual = s_saved_manual = 0;
    nvs_handle_t h;
    if (nvs_open(PREF_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint64_t last;
    if (nvs_get_u64(h, "effects", &last) == ESP_OK && last < 96) s_effects = (unsigned)last;
    if (nvs_get_u64(h, "manual", &last) == ESP_OK) s_manual = s_saved_manual = last;
    uint8_t raw[GALLERY_SLOTS];
    size_t size = sizeof(raw), count = 0;
    if (nvs_get_blob(h, "order", raw, &size) == ESP_OK && size == sizeof(raw)) {
        for (size_t i = 0; i < size; ++i) {
            int slot = raw[i];
            if (valid_id(slot) && s_index[slot-1].magic && !memchr(s_order, slot, count))
                s_order[count++] = slot;
        }
    }
    nvs_close(h);
}

/* Coalesce concurrent manual selections. Do not hold the spinlock over NVS,
 * and never write for timer-driven changes or reselecting the same image. */
static void save_manual(void)
{
    portENTER_CRITICAL(&s_lock);
    if (s_saving_manual || s_manual == s_saved_manual) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    s_saving_manual = true;
    for (;;) {
        uint64_t last = s_manual;
        portEXIT_CRITICAL(&s_lock);
        nvs_handle_t h;
        esp_err_t err = nvs_open(PREF_NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_u64(h, "manual", last);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err != ESP_OK) ESP_LOGW(TAG, "cannot save manual choice: %s", esp_err_to_name(err));
        portENTER_CRITICAL(&s_lock);
        if (err == ESP_OK) s_saved_manual = last;
        if (s_manual == last || s_manual == s_saved_manual) break;
    }
    s_saving_manual = false;
    portEXIT_CRITICAL(&s_lock);
}

/* Caller holds s_writing; publishing happens only after a durable commit. */
static bool save_order(const uint8_t *order)
{
    nvs_handle_t h;
    if (nvs_open(PREF_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(h, "order", order, sizeof(s_order));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

size_t muse_gallery_get_order(uint8_t *slots, size_t cap)
{
    if (!slots || !cap || !s_ready) return 0;
    bool seen[GALLERY_SLOTS+1] = {false};
    size_t n = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < GALLERY_SLOTS && n < cap && s_order[i]; ++i) {
        int slot = s_order[i];
        if (s_index[slot-1].magic) { slots[n++] = slot; seen[slot] = true; }
    }
    for (int slot = 1; slot <= GALLERY_SLOTS && n < cap; ++slot)
        if (!seen[slot] && s_index[slot-1].magic) slots[n++] = slot;
    portEXIT_CRITICAL(&s_lock);
    return n;
}

bool muse_gallery_set_order(const uint8_t *slots, size_t count)
{
    if (!s_ready || (count && !slots) || count > GALLERY_SLOTS || atomic_exchange(&s_writing, true)) return false;
    uint8_t order[GALLERY_SLOTS] = {0};
    bool ok = false;
    if (count) {
        if (muse_gallery_get_order(order, sizeof(order)) != count) goto done;
        for (size_t i = 0; i < count; ++i) {
            if (!muse_gallery_slot_has(slots[i]) || memchr(order, slots[i], i)) goto done;
            order[i] = slots[i];
        }
    }
    if (memcmp(order, s_order, sizeof(order)) && !save_order(order)) goto done;
    portENTER_CRITICAL(&s_lock);
    memcpy(s_order, order, sizeof(order));
    portEXIT_CRITICAL(&s_lock);
    ok = true;
done:
    s_writing = false;
    return ok;
}

static int parent_slot(int slot)
{
    if (slot <= LEGACY_SLOTS || slot > GROUP_END) return 0;
    return (slot - LEGACY_SLOTS - 1) / CHILDREN + 1;
}

static size_t slot_off(int slot)
{
    int parent = parent_slot(slot);
    if (parent) return GALLERY_BASE + (size_t)(parent - 1) * GALLERY_SLOT_SZ +
                       (1u + (slot - LEGACY_SLOTS - 1) % CHILDREN) * PAGE_BYTES;
    return GALLERY_BASE + (size_t)(slot - 1) * (slot <= LEGACY_SLOTS ? GALLERY_SLOT_SZ : PAGE_BYTES);
}

static bool header_valid(int slot, const gallery_hdr_t *h)
{
    if (h->magic == JPEG_MAGIC) return h->w == GALLERY_MAX_W && h->h == GALLERY_MAX_H &&
        h->size >= 64 && h->size <= MUSE_GALLERY_JPEG_MAX;
    return h->magic == GALLERY_MAGIC && slot <= LEGACY_SLOTS && h->w >= 16 && h->w <= GALLERY_MAX_W &&
           h->h >= 16 && h->h <= GALLERY_MAX_H && h->size == (uint32_t)h->w * h->h * 2;
}

void muse_gallery_start(void)
{
    if (s_ready) return;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "files");
    if (!s_part || s_part->size < GALLERY_BASE + GALLERY_SLOTS * PAGE_BYTES) {
        ESP_LOGW(TAG, "missing or undersized 'files' partition");
        return;
    }
    for (int slot = 1; slot <= GALLERY_SLOTS; ++slot) {
        int parent = parent_slot(slot);
        gallery_hdr_t *h = &s_index[slot - 1];
        *h = (gallery_hdr_t){0};
        if (parent && s_index[parent - 1].magic == GALLERY_MAGIC) continue;
        if (esp_partition_read(s_part, slot_off(slot), h, sizeof(*h)) != ESP_OK) {
            ESP_LOGE(TAG, "cannot index slot %d; gallery disabled", slot);
            return;
        }
        if (!header_valid(slot, h)) *h = (gallery_hdr_t){0};
    }
    load_preferences();
    s_ready = true;
    ESP_LOGI(TAG, "ready, %d pages of %u KiB at 0x%x", GALLERY_SLOTS, PAGE_BYTES / 1024, (unsigned)GALLERY_BASE);
}

/* 读某个槽的头；无效返回 false */
static bool slot_hdr(int slot, gallery_hdr_t *out)
{
    if (!s_ready || !valid_id(slot)) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_index[slot - 1];
    portEXIT_CRITICAL(&s_lock);
    return out->magic != 0;
}

size_t muse_gallery_read_jpeg(int slot, size_t offset, uint8_t *dst, size_t count, size_t *total)
{
    if (!total) return 0;
    *total = 0;
    gallery_hdr_t h;
    if (!dst || !count || !slot_hdr(slot, &h) || h.magic != JPEG_MAGIC || offset >= h.size) return 0;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_writing, &expected, true)) return 0;
    size_t n = count < h.size - offset ? count : h.size - offset;
    gallery_hdr_t check;
    if (!slot_hdr(slot, &check) || check.crc != h.crc || check.size != h.size || check.magic != JPEG_MAGIC ||
        esp_partition_read(s_part, slot_off(slot) + GALLERY_HDR + offset, dst, n) != ESP_OK) n = 0;
    atomic_store(&s_writing, false);
    if (n) *total = h.size;
    return n;
}

bool muse_gallery_slot_available(int slot)
{
    if (!s_ready || !valid_id(slot)) return false;
    int parent = parent_slot(slot);
    gallery_hdr_t h;
    return !parent || !slot_hdr(parent, &h) || h.magic != GALLERY_MAGIC;
}

/* One NVS blob per slot, bound to the content CRC: names cannot follow a
 * replaced image, even if power fails before stale metadata is reclaimed. */
#define NAME_NS "badge_names"
static bool valid_name(const char *name, size_t n)
{
    if (n > MUSE_GALLERY_NAME_BYTES) return false;
    const unsigned char *p = (const unsigned char *)name;
    for (size_t i = 0; i < n;) {
        unsigned c = p[i++];
        if (c < 32 || c == 127) return false;
        if (c < 128) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        size_t extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (n-i < extra) return false;
        if ((c == 0xc2 && p[i] < 0xa0) || (c == 0xe0 && p[i] < 0xa0) ||
            (c == 0xed && p[i] >= 0xa0) || (c == 0xf0 && p[i] < 0x90) ||
            (c == 0xf4 && p[i] > 0x8f)) return false;
        while (extra--) if ((p[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

/* Called with s_writing held, never under the frame spinlock. */
static esp_err_t name_store(int slot, uint32_t crc, const char *name)
{
    nvs_handle_t handle;
    char key[16];
    snprintf(key, sizeof(key), "slot%d", slot);
    esp_err_t err = nvs_open(NAME_NS, name && *name ? NVS_READWRITE : NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND && (!name || !*name)) return ESP_OK;
    if (err != ESP_OK) return err;
    if (name && *name) {
        uint8_t data[sizeof(crc)+MUSE_GALLERY_NAME_BYTES];
        size_t n = strlen(name);
        memcpy(data, &crc, sizeof(crc));
        memcpy(data+sizeof(crc), name, n);
        err = nvs_set_blob(handle, key, data, sizeof(crc)+n);
    } else {
        size_t n = 0;
        err = nvs_get_blob(handle, key, NULL, &n);
        if (err == ESP_OK) {
            nvs_close(handle);
            err = nvs_open(NAME_NS, NVS_READWRITE, &handle);
            if (err != ESP_OK) return err;
            err = nvs_erase_key(handle, key);
        }
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_ERR_NVS_NOT_FOUND && (!name || !*name) ? ESP_OK : err;
}

static const char *metadata(int slot, uint32_t *crc, char *out, const char *new_name)
{
    gallery_hdr_t h;
    if (!slot_hdr(slot, &h)) return "empty";
    if (new_name) {
        if (*crc != h.crc) return "stale";
        if (!valid_name(new_name, strlen(new_name))) return "name syntax";
        return name_store(slot, h.crc, new_name) == ESP_OK ? NULL : "storage";
    }
    *crc = h.crc;
    out[0] = 0;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAME_NS, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return NULL;
    if (err != ESP_OK) return "storage";
    char key[16];
    snprintf(key, sizeof(key), "slot%d", slot);
    uint8_t data[sizeof(h.crc)+MUSE_GALLERY_NAME_BYTES];
    size_t n = sizeof(data);
    err = nvs_get_blob(handle, key, data, &n);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return NULL;
    if (err != ESP_OK || n <= sizeof(h.crc)) return "storage";
    if (memcmp(data, &h.crc, sizeof(h.crc))) return NULL;
    n -= sizeof(h.crc);
    if (!valid_name((const char *)data+sizeof(h.crc), n)) return "storage";
    memcpy(out, data+sizeof(h.crc), n);
    out[n] = 0;
    return NULL;
}

const char *muse_gallery_info(int slot, uint32_t *crc, char name[MUSE_GALLERY_NAME_BYTES+1])
{
    if (!crc || !name || !valid_id(slot)) return "info syntax";
    if (atomic_exchange(&s_writing, true)) return "busy";
    const char *err = metadata(slot, crc, name, NULL);
    s_writing = false;
    return err;
}

const char *muse_gallery_set_name(int slot, uint32_t crc, const char *name)
{
    if (!name || !valid_id(slot)) return "name syntax";
    if (atomic_exchange(&s_writing, true)) return "busy";
    const char *err = metadata(slot, &crc, NULL, name);
    s_writing = false;
    return err;
}

static bool rgb_allowed(int slot)
{
    if (!s_ready || slot < 1 || slot > LEGACY_SLOTS) return false;
    int first = LEGACY_SLOTS + 1 + (slot - 1) * CHILDREN;
    for (int i = first; i < first + CHILDREN; ++i) if (muse_gallery_slot_has(i)) return false;
    return true;
}

/* 分块擦除：一次擦 448 KB 会让 flash cache 长时间不可用，看门狗会重启。
 * 每 64 KB 让出一次 CPU，让 WiFi/UI 任务继续跑。 */
static bool erase_chunked(size_t off, size_t len)
{
    const size_t step = 64 * 1024;
    for (size_t done = 0; done < len; done += step) {
        size_t n = (len - done < step) ? (len - done) : step;
        esp_err_t e = esp_partition_erase_range(s_part, off + done, n);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "erase fail at %u: %s", (unsigned)(off + done), esp_err_to_name(e));
            return false;
        }
        vTaskDelay(1);           /* 让出 CPU，避免饿死看门狗 */
    }
    return true;
}

/* An empty index entry may still contain a torn upload. Check the entire page. */
typedef enum { PAGE_UNKNOWN, PAGE_DIRTY, PAGE_BLANK } page_state_t;
static page_state_t inspect_page(size_t base, uint8_t *scratch, size_t step)
{
    for (size_t pos = 0; pos < PAGE_BYTES; pos += step) {
        size_t n = PAGE_BYTES - pos < step ? PAGE_BYTES - pos : step;
        if (esp_partition_read(s_part, base + pos, scratch, n) != ESP_OK) return PAGE_UNKNOWN;
        for (size_t i = 0; i < n; ++i)
            if (scratch[i] != 0xff) return PAGE_DIRTY;
    }
    return PAGE_BLANK;
}

/* Optional hint from the editor. Never reserve the slot. The upload still
 * rechecks ownership and reads back all bytes before committing the header. */
bool muse_gallery_prepare_slot(int slot)
{
    if (!s_ready || !valid_id(slot) || atomic_exchange(&s_writing, true)) return false;
    bool ok = false;
    int64_t start = esp_timer_get_time();
    gallery_hdr_t h;
    size_t base = slot_off(slot);
    if (muse_gallery_slot_available(slot) && !muse_gallery_slot_has(slot) &&
        esp_partition_read(s_part, base, &h, sizeof(h)) == ESP_OK &&
        !header_valid(slot, &h)) {
        uint8_t scratch[512];
        page_state_t state = inspect_page(base, scratch, sizeof(scratch));
        ok = state == PAGE_BLANK || (state == PAGE_DIRTY && erase_chunked(base, PAGE_BYTES));
        ESP_LOGI(TAG, "prepare slot=%d erased=%d ok=%d prepare_us=%lld", slot,
                 state == PAGE_DIRTY && ok, ok, (long long)(esp_timer_get_time() - start));
    }
    s_writing = false;
    return ok;
}

void muse_gallery_drop_pending(void)
{
    portENTER_CRITICAL(&s_lock);
    gallery_frame_t *old = s_pending;
    s_pending = NULL;
    portEXIT_CRITICAL(&s_lock);
    heap_caps_free(old);
}

gallery_frame_t *muse_gallery_prepare_frame(void)
{
    muse_gallery_drop_pending();
    return heap_caps_aligned_alloc(16, sizeof(gallery_frame_t) + GALLERY_MAX_W * GALLERY_MAX_H * sizeof(uint16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

uint16_t *muse_gallery_frame_pixels(gallery_frame_t *frame) { return frame->pixels; }
void muse_gallery_discard_frame(gallery_frame_t *frame) { heap_caps_free(frame); }

static bool store_image(int slot, const gallery_hdr_t *header, const uint8_t *src, bool empty_only,
                        gallery_frame_t *decoded)
{
    if (!header_valid(slot, header) || !valid_id(slot) || !s_ready || atomic_exchange(&s_writing, true)) return false;
    const bool raw = header->magic == GALLERY_MAGIC;
    /* Recheck under the single-writer gate; the layout may have changed since BEGIN. */
    if ((empty_only && muse_gallery_slot_has(slot)) ||
        !(raw ? rgb_allowed(slot) : muse_gallery_slot_available(slot))) {
        s_writing = false;
        return false;
    }
    gallery_hdr_t old;
    bool legacy = slot_hdr(slot, &old) && old.magic == GALLERY_MAGIC;
    size_t slot_base = slot_off(slot);
    size_t len = header->size;
    /* Stage through internal RAM for cache-disabled flash writes. */
    const size_t step = 2048;
    const size_t off = slot_base + GALLERY_HDR;
    uint8_t *tmp = heap_caps_malloc(step, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tmp) {
        ESP_LOGE(TAG, "no internal RAM for write staging");
        s_writing = false;
        return false;
    }
    /* A legacy RGB image owns all seven pages until explicitly replaced.
     * A JPEG on the same home page must never erase its independent children. */
    int64_t started = esp_timer_get_time();
    page_state_t state = empty_only && !raw && !legacy ? inspect_page(slot_base, tmp, step) : PAGE_DIRTY;
    bool blank = state == PAGE_BLANK;
    int64_t scanned = esp_timer_get_time();
    bool ok = blank || (state == PAGE_DIRTY && erase_chunked(slot_base, raw || legacy ? GALLERY_SLOT_SZ : PAGE_BYTES));
    int64_t erased = esp_timer_get_time();
    for (size_t done = 0; ok && done < len; done += step) {
        size_t n = (len - done < step) ? (len - done) : step;
        memcpy(tmp, src + done, n);
        esp_err_t e = esp_partition_write(s_part, off + done, tmp, n);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "write fail at %u: %s", (unsigned)(off + done), esp_err_to_name(e));
            ok = false;
            break;
        }
        if ((done / step) % 8 == 7) vTaskDelay(1);
    }
    int64_t written = esp_timer_get_time();
    /* Publish the header only after an exact byte-for-byte readback. */
    for (size_t done = 0; ok && done < len; done += step) {
        size_t n = len - done < step ? len - done : step;
        ok = esp_partition_read(s_part, off + done, tmp, n) == ESP_OK && !memcmp(src + done, tmp, n);
    }
    if (ok) {
        memcpy(tmp, header, GALLERY_HDR);
        ok = esp_partition_write(s_part, slot_base, tmp, GALLERY_HDR) == ESP_OK &&
             esp_partition_read(s_part, slot_base, tmp, GALLERY_HDR) == ESP_OK && !memcmp(tmp, header, GALLERY_HDR);
    }
    heap_caps_free(tmp);
    /* An unsuccessful erase can leave the original header intact. Never
     * unlock the six child pages until we know the legacy header is gone. */
    gallery_hdr_t observed = *header;
    if (!ok) {
        if (esp_partition_read(s_part, slot_base, &observed, sizeof(observed)) != ESP_OK) {
            s_ready = false; /* unknown geometry: fail closed until next scan */
        } else if (!header_valid(slot, &observed)) {
            observed = (gallery_hdr_t){0};
        }
    }
    if (decoded) decoded->slot = slot;
    portENTER_CRITICAL(&s_lock);
    gallery_frame_t *old_pending = s_pending;
    s_pending = ok ? decoded : NULL;
    s_index[slot - 1] = observed;
    s_request++;   /* old in-flight reads must not publish after a replacement */
    portEXIT_CRITICAL(&s_lock);
    heap_caps_free(old_pending);
    if (ok && name_store(slot, 0, NULL) != ESP_OK) ESP_LOGW(TAG, "name cleanup failed for slot %d", slot);
    s_writing = false;
    ESP_LOGI(TAG, "slot=%d blank=%d scan_us=%lld erase_us=%lld write_us=%lld verify_meta_us=%lld",
             slot, blank, (long long)(scanned-started), (long long)(erased-scanned),
             (long long)(written-erased), (long long)(esp_timer_get_time()-written));
    return ok;
}

static bool save_jpeg(int slot, const uint8_t *data, size_t len, bool empty_only)
{
    if (!data || len < 64 || len > MUSE_GALLERY_JPEG_MAX || !muse_gallery_slot_available(slot) ||
        data[0] != 0xff || data[1] != 0xd8 || data[len - 2] != 0xff || data[len - 1] != 0xd9) return false;
    gallery_hdr_t h = { JPEG_MAGIC, GALLERY_MAX_W, GALLERY_MAX_H, (uint32_t)len, muse_gallery_crc16(data, len), 0 };
    return store_image(slot, &h, data, empty_only, NULL);
}

bool muse_gallery_commit_jpeg(int slot, const uint8_t *data, size_t len, uint32_t crc,
                              gallery_frame_t *decoded)
{
    if (!decoded || !data || len < 64 || len > MUSE_GALLERY_JPEG_MAX) return false;
    gallery_hdr_t h = { JPEG_MAGIC, GALLERY_MAX_W, GALLERY_MAX_H, (uint32_t)len, crc, 0 };
    return store_image(slot, &h, data, true, decoded);
}

bool muse_gallery_store_jpeg(int slot, const uint8_t *data, size_t len)
{
    return save_jpeg(slot, data, len, false);
}

bool muse_gallery_add_jpeg(int slot, const uint8_t *data, size_t len)
{
    return save_jpeg(slot, data, len, true);
}

bool muse_gallery_descriptor(int slot, uint32_t *crc, bool *jpeg)
{
    gallery_hdr_t h;
    if (!slot_hdr(slot, &h)) return false;
    *crc = h.crc;
    *jpeg = h.magic == JPEG_MAGIC;
    return true;
}

static void print_list(void)
{
    printf("@gallery");
    for (int i = 1; i <= GALLERY_SLOTS; i++) {
        gallery_hdr_t h;
        if (slot_hdr(i, &h)) printf(" %d=%ux%u", i, h.w, h.h);
        else printf(" %d=-", i);
    }
    printf(" active=%d\n", muse_gallery_active() ? 1 : 0);
    fflush(stdout);
}

static void release_frame(gallery_frame_t *frame)
{
    if (!frame) return;
    portENTER_CRITICAL(&s_lock);
    bool last = --frame->refs == 0;
    portEXIT_CRITICAL(&s_lock);
    if (last) heap_caps_free(frame);
}

static bool read_pixels(int slot, const gallery_hdr_t *h, uint16_t *out)
{
    const bool jpeg = h->magic == JPEG_MAGIC;
    void *data = jpeg ? heap_caps_malloc(h->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : out;
    if (!data) return false;
    bool ok = esp_partition_read(s_part, slot_off(slot) + GALLERY_HDR, data, h->size) == ESP_OK &&
              muse_gallery_crc16(data, h->size) == h->crc;
    if (jpeg) {
        if (ok) ok = badge_jpeg_decode(data, h->size, out);
        heap_caps_free(data);
    }
    return ok;
}

/* Publish only complete, verified frames; a failed read leaves the old one intact. */
static bool load_slot(int slot, uint32_t request, bool manual)
{
    gallery_hdr_t h;
    if (!slot_hdr(slot, &h)) {
        ESP_LOGW(TAG, "slot %d empty", slot);
        return false;
    }
    size_t frame_bytes = (size_t)h.w * h.h * sizeof(uint16_t);
    portENTER_CRITICAL(&s_lock);
    gallery_frame_t *buf = NULL;
    if (request == s_request && s_pending && s_pending->slot == slot) {
        buf = s_pending;
        s_pending = NULL;
    }
    portEXIT_CRITICAL(&s_lock);
    bool cached = buf != NULL;
    if (!buf) buf = heap_caps_aligned_alloc(16, sizeof(*buf) + frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        ESP_LOGE(TAG, "no PSRAM for %u B", (unsigned)frame_bytes);
        return false;
    }
    if (!cached && !read_pixels(slot, &h, buf->pixels)) {
        ESP_LOGW(TAG, "slot %d failed read, CRC or decode", slot);
        heap_caps_free(buf);
        return false;
    }
    buf->refs = 1;
    buf->slot = slot;
    buf->w = h.w;
    buf->h = h.h;
    portENTER_CRITICAL(&s_lock);
    if (request != s_request) {
        portEXIT_CRITICAL(&s_lock);
        heap_caps_free(buf);
        return false;
    }
    gallery_frame_t *old = s_current;
    s_current = buf;
    if (manual) s_manual = ((uint64_t)h.crc << 8) | (uint8_t)slot;
    s_gen++;
    portEXIT_CRITICAL(&s_lock);
    release_frame(old);
    if (manual) save_manual();
    ESP_LOGI(TAG, "slot %d selected: %dx%d (%u B) cached=%d", slot, h.w, h.h, (unsigned)h.size, cached);
    return true;
}

bool muse_gallery_select(int slot)
{
    if (slot < 1 || slot > GALLERY_SLOTS) return false;
    portENTER_CRITICAL(&s_lock);
    uint32_t request = ++s_request;
    portEXIT_CRITICAL(&s_lock);
    return load_slot(slot, request, true);
}

bool muse_gallery_restore(void)
{
    if (!s_ready) return false;
    portENTER_CRITICAL(&s_lock);
    uint64_t last = s_manual;
    uint32_t request = ++s_request;
    portEXIT_CRITICAL(&s_lock);
    gallery_hdr_t h;
    int preferred = (int)(last & 0xff);
    bool tried = slot_hdr(preferred, &h) && (last >> 8) == h.crc;
    if (tried && load_slot(preferred, request, false)) return true;
    uint8_t order[GALLERY_SLOTS];
    size_t count = muse_gallery_get_order(order, sizeof(order));
    for (size_t i = 0; i < count; ++i) {
        if (tried && order[i] == preferred) continue;
        if (load_slot(order[i], request, false)) return true;
    }
    return false;
}

bool muse_gallery_slot_has(int slot)
{
    gallery_hdr_t h;
    return slot_hdr(slot, &h);
}

int muse_gallery_current_slot(void)
{
    portENTER_CRITICAL(&s_lock);
    int slot = s_current ? s_current->slot : 0;
    portEXIT_CRITICAL(&s_lock);
    return slot;
}

uint32_t muse_gallery_generation(void)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t gen = s_gen;
    portEXIT_CRITICAL(&s_lock);
    return gen;
}

void muse_gallery_set_carousel(uint32_t seconds)
{
    s_carousel_s = seconds > 3600 ? 3600 : seconds;
    ESP_LOGI(TAG, "carousel %u s", (unsigned)s_carousel_s);
}

uint32_t muse_gallery_carousel(void)
{
    return s_carousel_s;
}

/* Skip empty slots without reloading the current picture. */
static bool step_slot(int direction, bool manual)
{
    portENTER_CRITICAL(&s_lock);
    int current = s_current ? s_current->slot : 0;
    uint32_t request = current ? ++s_request : 0;
    portEXIT_CRITICAL(&s_lock);
    if (!current) return false;
    uint8_t order[GALLERY_SLOTS];
    int count = (int)muse_gallery_get_order(order, sizeof(order));
    int pos = 0;
    while (pos < count && order[pos] != current) pos++;
    if (pos == count) return false;
    for (int i = 1; i < count; i++) {
        int slot = order[(pos + count + direction * i) % count];
        if (load_slot(slot, request, manual)) return true;
    }
    return false;
}

bool muse_gallery_next(void) { return step_slot(1, true); }
bool muse_gallery_prev(void) { return step_slot(-1, true); }
bool muse_gallery_advance(void) { return step_slot(1, false); }

static void drop_selection(int slot)
{
    gallery_frame_t *old = NULL;
    portENTER_CRITICAL(&s_lock);
    s_request++;
    if (s_current && (!slot || s_current->slot == slot)) {
        old = s_current;
        s_current = NULL;
        s_gen++;
    }
    portEXIT_CRITICAL(&s_lock);
    release_frame(old);
}

/* The settings UI copies each thumbnail into its own LVGL image. Only keep
 * one scratch buffer; don't pin another 192 KiB of duplicates in PSRAM. */
static uint16_t *s_thumb;

static bool clear_slot(int slot, const uint32_t *expected)
{
    if (!s_ready || !valid_id(slot) || atomic_exchange(&s_writing, true)) return false;
    gallery_hdr_t h;
    bool ok = slot_hdr(slot, &h);
    if (ok && expected) {
        uint8_t slots[GALLERY_SLOTS];
        ok = *expected == h.crc && slot != muse_gallery_current_slot() &&
             muse_gallery_get_order(slots, sizeof(slots)) > 1;
    }
    if (ok) muse_gallery_drop_pending();
    ok = ok && erase_chunked(slot_off(slot), h.magic == GALLERY_MAGIC ? GALLERY_SLOT_SZ : PAGE_BYTES);
    if (ok) {
        uint8_t order[GALLERY_SLOTS];
        bool changed = false;
        portENTER_CRITICAL(&s_lock);
        s_index[slot-1] = (gallery_hdr_t){0};
        if ((s_manual & 0xff) == (uint64_t)slot) s_manual = 0;
        for (int i = 0; i < GALLERY_SLOTS; ++i) {
            if (s_order[i] != slot) continue;
            memmove(s_order+i, s_order+i+1, GALLERY_SLOTS-i-1);
            s_order[GALLERY_SLOTS-1] = 0;
            memcpy(order, s_order, sizeof(order));
            changed = true;
            break;
        }
        portEXIT_CRITICAL(&s_lock);
        drop_selection(slot);
        save_manual();
        if (changed && !save_order(order)) ESP_LOGW(TAG, "order cleanup failed for slot %d", slot);
        if (name_store(slot, 0, NULL) != ESP_OK) ESP_LOGW(TAG, "name cleanup failed for slot %d", slot);
    }
    s_writing = false;
    ESP_LOGI(TAG, "slot %d cleared: %s", slot, ok ? "ok" : "error");
    return ok;
}


bool muse_gallery_clear(int slot) { return clear_slot(slot, NULL); }

bool muse_gallery_remove_if_idle(int slot, uint32_t crc)
{
    return clear_slot(slot, &crc);
}

const uint16_t *muse_gallery_slot_pixels(int slot, int *w, int *h)
{
    if (w) *w = 0;
    if (h) *h = 0;
    gallery_hdr_t hd;
    if (!slot_hdr(slot, &hd)) return NULL;

    const int tw = 64, th = 64;
    if (!s_thumb) s_thumb = heap_caps_malloc(tw * th * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_thumb) return NULL;
    const bool jpeg = hd.magic == JPEG_MAGIC;
    size_t row_bytes = (size_t)hd.w * sizeof(uint16_t);
    uint16_t *scratch = heap_caps_malloc(row_bytes * (jpeg ? hd.h : 1), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!scratch) return NULL;
    if (jpeg && !read_pixels(slot, &hd, scratch)) { heap_caps_free(scratch); return NULL; }
    for (int y = 0; y < th; y++) {
        int sy = y * hd.h / th;
        uint16_t *row = scratch;
        if (jpeg) row += sy * hd.w;
        else if (esp_partition_read(s_part, slot_off(slot) + GALLERY_HDR + sy * row_bytes, row, row_bytes) != ESP_OK) {
            heap_caps_free(scratch); return NULL;
        }
        for (int x = 0; x < tw; x++) {
            int sx = x * hd.w / tw;
            s_thumb[y * tw + x] = row[sx];
        }
    }
    heap_caps_free(scratch);
    if (w) *w = tw;
    if (h) *h = th;
    return s_thumb;
}

void muse_gallery_show_ui(void)
{
    /* UI 每 40 ms 的 frame_tick 会自己发现 active 并显示；
     * 这里只打一行日志，方便排查。 */
    ESP_LOGI(TAG, "show_ui requested (active=%d)", muse_gallery_active() ? 1 : 0);
}

const uint16_t *muse_gallery_pixels(int *w, int *h)
{
    portENTER_CRITICAL(&s_lock);
    gallery_frame_t *frame = s_current;
    if (frame) frame->refs++;
    portEXIT_CRITICAL(&s_lock);
    if (w) *w = frame ? frame->w : 0;
    if (h) *h = frame ? frame->h : 0;
    return frame ? frame->pixels : NULL;
}

void muse_gallery_display_release(const uint16_t *px)
{
    if (!px) return;
    release_frame((gallery_frame_t *)((uint8_t *)px - offsetof(gallery_frame_t, pixels)));
}

bool muse_gallery_active(void) { return muse_gallery_current_slot() != 0; }

void muse_gallery_exit(void)
{
    ESP_LOGW(TAG, "exit requested (uptime %lld ms)",
             (long long)(esp_timer_get_time() / 1000));
    drop_selection(0);
    ESP_LOGI(TAG, "exit badge mode");
}

/* ---- 串口命令 ---- */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t hexdecode(const char *t, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (t[0] && t[1]) {
        int hi = hexval(t[0]), lo = hexval(t[1]);
        if (hi < 0 || lo < 0) break;
        if (n >= cap) break;
        out[n++] = (uint8_t)((hi << 4) | lo);
        t += 2;
    }
    return n;
}


/* ---------------- 二进制上传（BLE） ---------------- */

bool muse_gallery_upload_begin(int slot, size_t bytes)
{
    if (!rgb_allowed(slot) || bytes != (size_t)GALLERY_MAX_W * GALLERY_MAX_H * 2) return false;
    muse_gallery_upload_abort();
    s_up = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_up) return false;
    s_up_cap = bytes;
    s_up_len = 0;
    s_up_slot = slot;
    s_up_open = true;
    return true;
}

size_t muse_gallery_upload_append(const uint8_t *data, size_t len)
{
    if (!s_up_open || !s_up || !data) return 0;
    if (s_up_len + len > s_up_cap) len = s_up_cap - s_up_len;
    if (len) memcpy(s_up + s_up_len, data, len);
    s_up_len += len;
    return s_up_len;
}

size_t muse_gallery_upload_len(void) { return s_up_len; }
size_t muse_gallery_upload_cap(void) { return s_up_cap; }

void muse_gallery_upload_abort(void)
{
    if (s_up) { heap_caps_free(s_up); s_up = NULL; }
    s_up_cap = s_up_len = 0;
    s_up_open = false;
}

bool muse_gallery_upload_commit(void)
{
    if (!s_up_open || !s_up || s_up_len != s_up_cap) {
        muse_gallery_upload_abort();
        return false;
    }
    uint16_t w = GALLERY_MAX_W, h = GALLERY_MAX_H;
    if (s_up_len != (size_t)w * h * 2) {
        muse_gallery_upload_abort();
        return false;
    }
    gallery_hdr_t hdr = { GALLERY_MAGIC, w, h, (uint32_t)s_up_len,
                          muse_gallery_crc16(s_up, s_up_len), 0 };
    bool ok = store_image(s_up_slot, &hdr, s_up, false, NULL);
    int slot = s_up_slot;
    muse_gallery_upload_abort();
    ESP_LOGI(TAG, "RGB upload slot %d -> %s", slot, ok ? "ok" : "fail");
    return ok;
}

bool muse_gallery_console(const char *line)
{
    if (!strcmp(line, "gallery")) { print_list(); return true; }

    if (!strncmp(line, "gallery.put=", 12)) {
        int slot = 0;
        long bytes = 0;
        if (sscanf(line + 12, "%d,%ld", &slot, &bytes) != 2) {
            printf("@gallery_put error usage\n"); fflush(stdout); return true;
        }
        if (slot < 1 || slot > LEGACY_SLOTS || bytes != GALLERY_MAX_W * GALLERY_MAX_H * 2) {
            printf("@gallery_put error range\n"); fflush(stdout); return true;
        }
        if (!muse_gallery_upload_begin(slot, (size_t)bytes)) {
            printf("@gallery_put error memory_or_occupied\n"); fflush(stdout); return true;
        }
        printf("@gallery_put ready %d %ld\n", slot, bytes);
        fflush(stdout);
        return true;
    }

    if (!strncmp(line, "gallery.chunk=", 14)) {
        if (!s_up_open || !s_up) { printf("@gallery_put error no_begin\n"); fflush(stdout); return true; }
        uint8_t tmp[CHUNK_MAX];
        size_t n = hexdecode(line + 14, tmp, sizeof(tmp));
        if (s_up_len + n > s_up_cap) n = s_up_cap - s_up_len;
        if (n) memcpy(s_up + s_up_len, tmp, n);
        s_up_len += n;
        printf("@gallery_put %u/%u\n", (unsigned)s_up_len, (unsigned)s_up_cap);
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "gallery.commit")) {
        if (!s_up_open || !s_up || s_up_len != s_up_cap) {
            printf("@gallery_install error incomplete\n"); fflush(stdout); return true;
        }
        int slot = s_up_slot;
        bool ok = muse_gallery_upload_commit();
        printf("@gallery_install %s %d\n", ok ? "ok" : "error", slot);
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "gallery.abort")) {
        muse_gallery_upload_abort();
        printf("@gallery_abort ok\n"); fflush(stdout); return true;
    }

    if (!strncmp(line, "gallery.select=", 15)) {
        int slot = atoi(line + 15);
        bool ok = muse_gallery_select(slot);
        printf("@gallery_select %s %d\n", ok ? "ok" : "error", slot);
        fflush(stdout);
        return true;
    }

    if (!strncmp(line, "gallery.clear=", 14)) {
        int slot = atoi(line + 14);
        if (slot < 1 || slot > GALLERY_SLOTS) {
            printf("@gallery_clear error range\n"); fflush(stdout); return true;
        }
        bool ok = muse_gallery_clear(slot);
        printf("@gallery_clear %s %d\n", ok ? "ok" : "error", slot);
        fflush(stdout);
        return true;
    }

    if (!strncmp(line, "gallery.carousel=", 17)) {
        long secs = strtol(line + 17, NULL, 10);
        muse_gallery_set_carousel(secs < 0 ? 0 : (uint32_t)secs);
        printf("@gallery_carousel %u\n", (unsigned)muse_gallery_carousel());
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "gallery.exit")) {
        muse_gallery_exit();
        printf("@gallery_exit ok\n");
        fflush(stdout);
        return true;
    }

    return false;
}
