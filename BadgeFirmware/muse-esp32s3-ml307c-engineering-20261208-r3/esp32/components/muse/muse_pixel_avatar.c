/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0.
 *
 * 本地像素形象（不依赖 Muse 云 / littlefs / WebP）
 *
 * 形象以「资产包」形式存放在 files 分区（裸 flash，不经文件系统），
 * 通过 USB 串口命令上传：
 *     >pixel.begin=<字节数>
 *     >pixel.chunk=<十六进制>      （可多次，每次 ≤ 512 字节）
 *     >pixel.commit
 * 其它命令：pixel / pixel.on / pixel.off / pixel.abort / pixel.clear
 *
 * 包的格式由 muse_pixel_art.c 定义（"MSPIX01"，含双重 CRC 校验）。
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_pixel_avatar.h"
#include "muse_state.h"

#define TAG "pixel_avatar"

#define STORE_MAGIC 0x4B50534Du  /* "MSPK" little-endian */
#define STORE_HDR   12           /* magic, size, crc32 */
#define STORE_MAX   (2560 * 1024)  /* 2.5 MB：256x256 x8帧 x2状态 约 2.0 MB */
#define CHUNK_MAX   2048         /* 单条 pixel.chunk 最多解出的字节数 */

/* 动画包：在单帧包基础上扩展，magic 换成 "MSPIXA01"，
 * 头部 18..19 改为帧数，帧延时表紧跟在调色板之后。
 *   [64 头][palette 2*colors][delays 2*frames][indices frames*w*h][alpha frames*w*h]
 * 单帧包仍按 MSPIX01 走官方解析器。 */
#define ANIM_MAGIC   "MSPIXA01"
#define ANIM_HDR     64

#define STATES_MAGIC "MSPIXST"   /* 7 字符 + NUL */
#define STATES_MAX   8

static uint16_t s_states = 1;                    /* 状态组数（1 = 单组，兼容 MSPIXA01） */
static uint16_t s_state_count[STATES_MAX];       /* 每状态帧数 */
static uint16_t s_state_off[STATES_MAX];         /* 每状态起始帧号 */
static uint16_t s_total_frames;
static const uint8_t *s_state_delay;             /* delays[total_frames] */

static uint16_t s_frames = 1;
static uint16_t s_frame_delay_ms = 100;
static int s_cur_frame = -1;
static uint32_t s_anim_t0_ms;
static muse_pixel_pack_t s_frame_pack;    /* 当前帧的视图（指针指向帧数据） */
static const uint8_t *s_pal_ptr;
static const uint8_t *s_idx_ptr;
static const uint8_t *s_alpha_ptr;
static const uint8_t *s_delay_ptr;
static uint16_t s_w, s_h, s_colors;

typedef struct {
    uint32_t magic;
    uint32_t size;
    uint32_t crc;
} store_hdr_t;

static const esp_partition_t *s_part;
static uint8_t *s_bytes;               /* PSRAM 中的包字节 */
static size_t s_size;
static muse_pixel_avatar_t s_model;    /* pack + revision */
static bool s_ready;
static bool s_enabled = true;
static uint32_t s_revision;
static atomic_int s_refs;

/* 上传（USB 控制台任务） */
static uint8_t *s_up;
static size_t s_up_cap, s_up_len;
static bool s_up_active;

/* 切换待决：新包已就绪但仍有渲染引用 */
static uint8_t *s_pending_bytes;
static size_t s_pending_size;

static void release_old(uint8_t *bytes)
{
    if (bytes) heap_caps_free(bytes);
}

/* 动画包解析：成功则设置 s_frames 与各帧指针（索引视图在 acquire 里按帧偏移） */
static bool parse_anim(const uint8_t *d, size_t n, muse_pixel_pack_t *out)
{
    if (n < ANIM_HDR + 4 || memcmp(d, ANIM_MAGIC, 8) != 0) return false;
    uint32_t total = (uint32_t)d[8] | ((uint32_t)d[9] << 8) |
                     ((uint32_t)d[10] << 16) | ((uint32_t)d[11] << 24);
    if (total != n) return false;
    uint16_t w = (uint16_t)(d[12] | (d[13] << 8));
    uint16_t h = (uint16_t)(d[14] | (d[15] << 8));
    uint16_t colors = (uint16_t)(d[16] | (d[17] << 8));
    uint16_t frames = (uint16_t)(d[18] | (d[19] << 8));
    if (w < 16 || w > MUSE_PIXEL_EDGE_MAX || h < 16 || h > MUSE_PIXEL_EDGE_MAX) return false;
    if (colors < 1 || colors > MUSE_PIXEL_PALETTE_MAX) return false;
    if (frames < 1 || frames > 200) return false;
    size_t pixels = (size_t)w * h;
    size_t need = ANIM_HDR + 2u * colors + 2u * frames + 2u * frames * pixels;
    if (need != n) return false;
    uint32_t crc_body = (uint32_t)d[56] | ((uint32_t)d[57] << 8) |
                        ((uint32_t)d[58] << 16) | ((uint32_t)d[59] << 24);
    if (muse_pixel_pack_crc(d + 64, n - 64) != crc_body) return false;
    uint32_t crc_hdr = (uint32_t)d[60] | ((uint32_t)d[61] << 8) |
                       ((uint32_t)d[62] << 16) | ((uint32_t)d[63] << 24);
    if (muse_pixel_pack_crc(d, 60) != crc_hdr) return false;

    s_w = w; s_h = h; s_colors = colors;
    s_frames = frames;
    s_states = 1;                 /* 单组包：一组帧 */
    s_state_count[0] = frames;
    s_state_off[0] = 0;
    s_pal_ptr = d + ANIM_HDR;
    s_delay_ptr = s_pal_ptr + 2u * colors;
    s_idx_ptr = s_delay_ptr + 2u * frames;
    s_alpha_ptr = s_idx_ptr + (size_t)frames * pixels;
    s_frame_delay_ms = (uint16_t)(s_delay_ptr[0] | (s_delay_ptr[1] << 8));
    if (!s_frame_delay_ms) s_frame_delay_ms = 100;
    s_state_delay = s_delay_ptr;

    /* 先给出第 0 帧视图，供校验与首帧显示 */
    out->data = d;
    out->source_key = d + 24;
    out->palette = s_pal_ptr;
    out->indices = s_idx_ptr;
    out->alpha = s_alpha_ptr;
    out->size = n;
    out->width = w;
    out->height = h;
    out->colors = colors;
    /* 至少一帧有可见像素 */
    bool visible = false;
    for (size_t i = 0; i < pixels && !visible; i++) visible = s_alpha_ptr[i] != 0;
    if (!visible) return false;
    ESP_LOGI(TAG, "anim pack: %ux%u, %u colors, %u frames", w, h, colors, frames);
    return true;
}

/* 解析多状态包。成功设置 s_states / s_state_count / s_state_off / 指针。 */
static bool parse_states(const uint8_t *d, size_t n, muse_pixel_pack_t *out)
{
    if (n < ANIM_HDR + 4 || memcmp(d, STATES_MAGIC, 8) != 0) return false;
    uint32_t total = (uint32_t)d[8] | ((uint32_t)d[9] << 8) |
                     ((uint32_t)d[10] << 16) | ((uint32_t)d[11] << 24);
    if (total != n) return false;
    uint16_t w = (uint16_t)(d[12] | (d[13] << 8));
    uint16_t h = (uint16_t)(d[14] | (d[15] << 8));
    uint16_t colors = (uint16_t)(d[16] | (d[17] << 8));
    uint16_t states = (uint16_t)(d[18] | (d[19] << 8));
    if (w < 16 || w > MUSE_PIXEL_EDGE_MAX || h < 16 || h > MUSE_PIXEL_EDGE_MAX) return false;
    if (colors < 1 || colors > MUSE_PIXEL_PALETTE_MAX) return false;
    if (states < 1 || states > STATES_MAX) return false;

    size_t pixels = (size_t)w * h;
    const uint8_t *pal = d + ANIM_HDR;
    const uint8_t *cnt = pal + 2u * colors;
    const uint8_t *dly = cnt + 2u * states;
    uint32_t sum = 0;
    for (uint16_t i = 0; i < states; i++) {
        uint16_t k = (uint16_t)(cnt[2 * i] | (cnt[2 * i + 1] << 8));
        if (k < 1 || k > 200) return false;
        s_state_count[i] = k;
        s_state_off[i] = (uint16_t)sum;
        sum += k;
    }
    if (sum < 1 || sum > 600) return false;
    size_t need = ANIM_HDR + 2u * colors + 2u * states + 2u * sum + 2u * sum * pixels;
    if (need != n) return false;

    uint32_t crc_body = (uint32_t)d[56] | ((uint32_t)d[57] << 8) |
                        ((uint32_t)d[58] << 16) | ((uint32_t)d[59] << 24);
    if (muse_pixel_pack_crc(d + 64, n - 64) != crc_body) return false;
    uint32_t crc_hdr = (uint32_t)d[60] | ((uint32_t)d[61] << 8) |
                       ((uint32_t)d[62] << 16) | ((uint32_t)d[63] << 24);
    if (muse_pixel_pack_crc(d, 60) != crc_hdr) return false;

    s_w = w; s_h = h; s_colors = colors;
    s_states = states;
    s_total_frames = (uint16_t)sum;
    s_pal_ptr = pal;
    s_state_delay = dly;
    s_idx_ptr = dly + 2u * sum;
    s_alpha_ptr = s_idx_ptr + (size_t)sum * pixels;
    s_frames = (uint16_t)sum;
    s_frame_delay_ms = (uint16_t)(dly[0] | (dly[1] << 8));
    if (!s_frame_delay_ms) s_frame_delay_ms = 100;

    out->data = d;
    out->source_key = d + 24;
    out->palette = s_pal_ptr;
    out->indices = s_idx_ptr;
    out->alpha = s_alpha_ptr;
    out->size = n;
    out->width = w;
    out->height = h;
    out->colors = colors;

    bool visible = false;
    for (size_t i = 0; i < pixels && !visible; i++) visible = s_alpha_ptr[i] != 0;
    if (!visible) return false;
    ESP_LOGI(TAG, "states pack: %ux%u, %u colors, %u states / %u frames",
             w, h, colors, states, (unsigned)sum);
    return true;
}

/* 按时间挑选当前帧，返回该帧的 pack 视图 */
/* 设备当前状态 -> 包内的状态组索引。
 * 两组：0=眨眼（空闲/聆听/思考/错误等都用它），1=说话。 */
static int state_index_for_mode(void)
{
    float secs = 0;
    muse_mode_t m = muse_state_mode(&secs);
    if (m == MUSE_MODE_SPEAKING) return 1;
    return 0;
}

static void select_frame(muse_pixel_pack_t *p)
{
    if (s_frames <= 1) return;

    /* 定位当前状态组在帧数组里的范围 */
    uint16_t first = 0, count = s_frames;
    if (s_states > 1) {
        int st = state_index_for_mode();
        if (st >= (int)s_states) st = 0;
        first = s_state_off[st];
        count = s_state_count[st];
        if (count == 0) { first = 0; count = s_frames; }
        if ((uint32_t)first + count > s_frames) { first = 0; count = s_frames; }
    }
    const uint8_t *dly = s_state_delay ? s_state_delay : s_delay_ptr;

    uint32_t total = 0;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t k = first + i;
        total += (uint16_t)(dly[2 * k] | (dly[2 * k + 1] << 8));
    }
    if (!total) return;

    uint32_t pos = (uint32_t)((esp_timer_get_time() / 1000) - s_anim_t0_ms) % total;
    uint32_t acc = 0;
    uint16_t pick = first;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t k = first + i;
        uint16_t d = (uint16_t)(dly[2 * k] | (dly[2 * k + 1] << 8));
        if (pos < acc + d) { pick = k; break; }
        acc += d;
    }

    size_t pixels = (size_t)s_w * s_h;
    p->indices = s_idx_ptr + (size_t)pick * pixels;
    p->alpha = s_alpha_ptr + (size_t)pick * pixels;
    if ((int)pick != s_cur_frame) {
        s_cur_frame = (int)pick;
        s_model.revision = ++s_revision;   /* 换帧要让 UI 重绘 */
    }
}

static bool load_from_partition(void)
{
    if (!s_part) return false;
    store_hdr_t hdr = {0};
    if (esp_partition_read(s_part, 0, &hdr, sizeof(hdr)) != ESP_OK) return false;
    /* 动画包可到 STORE_MAX；单帧官方包的上限由 muse_pixel_pack_parse 自己把关 */
    if (hdr.magic != STORE_MAGIC || hdr.size < 64 || hdr.size > STORE_MAX) {
        return false;
    }
    uint8_t *buf = heap_caps_malloc(hdr.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        ESP_LOGE(TAG, "no PSRAM for pack (%u B)", (unsigned)hdr.size);
        return false;
    }
    if (esp_partition_read(s_part, STORE_HDR, buf, hdr.size) != ESP_OK) {
        heap_caps_free(buf);
        return false;
    }
    if (muse_pixel_pack_crc(buf, hdr.size) != hdr.crc) {
        ESP_LOGW(TAG, "stored pack crc mismatch");
        heap_caps_free(buf);
        return false;
    }
    muse_pixel_pack_t parsed;
    bool is_anim = false;
    s_frames = 1;
    if (muse_pixel_pack_parse(buf, hdr.size, &parsed)) {
        /* 单帧包（官方格式） */
    } else if (parse_anim(buf, hdr.size, &parsed)) {
        is_anim = true;
    } else if (parse_states(buf, hdr.size, &parsed)) {
        is_anim = true;
    } else {
        ESP_LOGW(TAG, "stored pack failed validation");
        heap_caps_free(buf);
        return false;
    }
    if (is_anim) s_anim_t0_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_cur_frame = -1;
    /* 旧字节在有引用时留到引用归零（release 里释放） */
    uint8_t *old = s_bytes;
    s_bytes = buf;
    s_size = hdr.size;
    s_model.pack = parsed;
    s_model.revision = ++s_revision;
    s_ready = true;
    if (old && atomic_load(&s_refs) == 0) release_old(old);
    else if (old) {
        /* 保守：留一份待回收，避免渲染中途悬空 */
        if (s_pending_bytes && s_pending_bytes != old) release_old(s_pending_bytes);
        s_pending_bytes = old;
        s_pending_size = 0;
    }
    ESP_LOGI(TAG, "pack loaded: %ux%u, %u colors, %u B",
             parsed.width, parsed.height, parsed.colors, (unsigned)hdr.size);
    return true;
}

static bool save_to_partition(const uint8_t *data, size_t size)
{
    if (!s_part || size < 64 || size > STORE_MAX) return false;
    store_hdr_t hdr = { STORE_MAGIC, (uint32_t)size, muse_pixel_pack_crc(data, size) };
    size_t need = STORE_HDR + size;
    size_t erase = (need + s_part->erase_size - 1) / s_part->erase_size * s_part->erase_size;
    if (erase > STORE_MAX) erase = STORE_MAX;
    esp_err_t err = esp_partition_erase_range(s_part, 0, erase);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase failed: %s", esp_err_to_name(err));
        return false;
    }
    if (esp_partition_write(s_part, 0, &hdr, sizeof(hdr)) != ESP_OK) return false;
    if (esp_partition_write(s_part, STORE_HDR, data, size) != ESP_OK) return false;
    return true;
}

void muse_pixel_avatar_start(void)
{
    if (s_part) return;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "files");
    if (!s_part) {
        ESP_LOGW(TAG, "no 'files' partition; pixel avatars unavailable");
        return;
    }
    atomic_store(&s_refs, 0);
    load_from_partition();
}

bool muse_pixel_avatar_poll(void)
{
    if (!s_part) {
        s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "files");
        if (!s_part) return false;
    }
    if (!s_ready) load_from_partition();
    return !s_ready;   /* true 表示还需再试 */
}

const muse_pixel_avatar_t *muse_pixel_avatar_acquire(void)
{
    if (!s_ready || !s_enabled) return NULL;
    if (s_frames > 1) {
        /* 动画：按时间挑帧，并更新 revision 让 UI 重绘 */
        muse_pixel_pack_t p = s_model.pack;
        select_frame(&p);
        s_model.pack = p;
    }
    atomic_fetch_add(&s_refs, 1);
    return &s_model;
}

void muse_pixel_avatar_release(const muse_pixel_avatar_t *view)
{
    if (!view) return;
    int left = atomic_fetch_sub(&s_refs, 1) - 1;
    if (left <= 0) {
        atomic_store(&s_refs, 0);
        /* 引用归零：可以把旧字节和下装好的新包落实了 */
        if (s_pending_bytes) {
            release_old(s_pending_bytes);
            s_pending_bytes = NULL;
            s_pending_size = 0;
        }
    }
}

void muse_pixel_avatar_clear(void)
{
    if (s_part) {
        esp_partition_erase_range(s_part, 0, s_part->erase_size);
    }
    if (s_bytes) { release_old(s_bytes); s_bytes = NULL; }
    s_size = 0;
    s_ready = false;
    s_model.revision = ++s_revision;
    ESP_LOGI(TAG, "pack cleared");
}

void muse_pixel_avatar_source_changed(void) { }
void muse_pixel_avatar_identity(const uint8_t source_key[32]) { (void)source_key; }
void muse_pixel_avatar_identity_unavailable(void) { }
void muse_pixel_avatar_journal_changed(void) { }
void muse_pixel_avatar_invalidate(void) { }
bool muse_pixel_avatar_test_boot_offline(void) { return false; }

/* ---- USB 控制台 ---- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t hex_decode(const char *text, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (text[0] && text[1]) {
        int hi = hex_nibble(text[0]), lo = hex_nibble(text[1]);
        if (hi < 0 || lo < 0) break;
        if (n >= cap) break;
        out[n++] = (uint8_t)((hi << 4) | lo);
        text += 2;
    }
    return n;
}

static void print_status(void)
{
    if (s_ready) {
        printf("@pixel %s %ux%u colors=%u bytes=%u\n",
               s_enabled ? "on" : "off",
               s_model.pack.width, s_model.pack.height, s_model.pack.colors,
               (unsigned)s_size);
    } else {
        printf("@pixel empty %s\n", s_enabled ? "on" : "off");
    }
    fflush(stdout);
}


/* ---------------- 二进制上传（BLE） ---------------- */

bool muse_pixel_avatar_upload_begin(size_t bytes)
{
    if (bytes < 64 || bytes > STORE_MAX) return false;
    if (s_up) { heap_caps_free(s_up); s_up = NULL; }
    s_up = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_up) return false;
    s_up_cap = bytes;
    s_up_len = 0;
    s_up_active = true;
    return true;
}

size_t muse_pixel_avatar_upload_append(const uint8_t *data, size_t len)
{
    if (!s_up_active || !s_up || !data) return 0;
    if (s_up_len + len > s_up_cap) len = s_up_cap - s_up_len;
    if (len) memcpy(s_up + s_up_len, data, len);
    s_up_len += len;
    return s_up_len;
}

size_t muse_pixel_avatar_upload_len(void) { return s_up_len; }
size_t muse_pixel_avatar_upload_cap(void) { return s_up_cap; }

void muse_pixel_avatar_upload_abort(void)
{
    if (s_up) { heap_caps_free(s_up); s_up = NULL; }
    s_up_cap = s_up_len = 0;
    s_up_active = false;
}

bool muse_pixel_avatar_upload_commit(void)
{
    if (!s_up_active || !s_up || s_up_len != s_up_cap) {
        muse_pixel_avatar_upload_abort();
        return false;
    }
    muse_pixel_pack_t check;
    if (!muse_pixel_pack_parse(s_up, s_up_len, &check) &&
        !parse_anim(s_up, s_up_len, &check) &&
        !parse_states(s_up, s_up_len, &check)) {
        muse_pixel_avatar_upload_abort();
        return false;
    }
    bool ok = save_to_partition(s_up, s_up_len);
    if (ok) ok = load_from_partition();
    muse_pixel_avatar_upload_abort();
    ESP_LOGI(TAG, "ble avatar upload -> %s", ok ? "ok" : "fail");
    return ok;
}

bool muse_pixel_avatar_console(const char *line)
{
    if (!strcmp(line, "pixel")) { print_status(); return true; }

    if (!strcmp(line, "pixel.on") || !strcmp(line, "pixel.off")) {
        s_enabled = line[6] == 'o' && line[7] == 'n';
        printf("@pixel %s\n", s_enabled ? "on" : "off");
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "pixel.clear")) {
        muse_pixel_avatar_clear();
        printf("@pixel cleared\n");
        fflush(stdout);
        return true;
    }

    if (!strncmp(line, "pixel.begin=", 12)) {
        long want = strtol(line + 12, NULL, 10);
        /* 单帧官方包仍受 MUSE_PIXEL_PACK_MAX 约束（解析器会校验）；
         * 动画包是本机扩展格式，允许到 STORE_MAX（128 KB），
         * 这样 64x64 可放 15 帧、128x128 可放 3 帧。 */
        if (want < 64 || want > STORE_MAX) {
            printf("@pixel_upload error size\n");
            fflush(stdout);
            return true;
        }
        if (s_up) { heap_caps_free(s_up); s_up = NULL; }
        s_up = heap_caps_malloc((size_t)want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_up) {
            printf("@pixel_upload error memory\n");
            fflush(stdout);
            return true;
        }
        s_up_cap = (size_t)want;
        s_up_len = 0;
        s_up_active = true;
        printf("@pixel_upload ready %ld\n", want);
        fflush(stdout);
        return true;
    }

    if (!strncmp(line, "pixel.chunk=", 12)) {
        if (!s_up_active || !s_up) {
            printf("@pixel_upload error no_begin\n");
            fflush(stdout);
            return true;
        }
        uint8_t tmp[CHUNK_MAX];
        size_t n = hex_decode(line + 12, tmp, sizeof(tmp));
        if (s_up_len + n > s_up_cap) n = s_up_cap - s_up_len;
        if (n) memcpy(s_up + s_up_len, tmp, n);
        s_up_len += n;
        printf("@pixel_upload %u/%u\n", (unsigned)s_up_len, (unsigned)s_up_cap);
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "pixel.abort")) {
        if (s_up) { heap_caps_free(s_up); s_up = NULL; }
        s_up_cap = s_up_len = 0;
        s_up_active = false;
        printf("@pixel_upload aborted\n");
        fflush(stdout);
        return true;
    }

    if (!strcmp(line, "pixel.commit")) {
        if (!s_up_active || !s_up || s_up_len != s_up_cap) {
            printf("@pixel_install error incomplete\n");
            fflush(stdout);
            return true;
        }
        muse_pixel_pack_t check;
        /* 单帧官方格式或本机动画格式，任一通过即可 */
        if (!muse_pixel_pack_parse(s_up, s_up_len, &check) &&
            !parse_anim(s_up, s_up_len, &check) &&
            !parse_states(s_up, s_up_len, &check)) {
            printf("@pixel_install error invalid\n");
            fflush(stdout);
            return true;
        }
        bool ok = save_to_partition(s_up, s_up_len);
        if (ok) ok = load_from_partition();
        if (s_up) { heap_caps_free(s_up); s_up = NULL; }
        s_up_cap = s_up_len = 0;
        s_up_active = false;
        printf("@pixel_install %s\n", ok ? "ok" : "error");
        fflush(stdout);
        return true;
    }

    return false;
}
