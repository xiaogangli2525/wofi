/*
 * 吧唧专用 BLE 传图服务（APK 用）。
 *
 * 现有 ble_server.c 是 Meta 私有协议（Noise 加密），第三方 APK 用不了，
 * 所以这里提供独立 MSPX 服务，仅已认证的 LE SC 绑定手机可以访问：
 *
 *   服务 4d505853-0001-4000-8000-6c696e6b6267  ("MSPX")
 *     0x01 CMD  写 / 通知：ASCII 命令（不带换行也可，一次写一条）
 *     0x02 DAT  写无响应：二进制数据块（每块 <= MTU-3）
 *     0x03 STA  通知：状态/进度，T 成功时为二进制数据
 *
 * 命令：
 *   A<bytes>          开始形象包上传（≤2560 KiB）
 *   G<slot>,<bytes>   开始图库上传（slot 1..3，bytes=466*466*2）
 *   J<slot>,<bytes>,<crc32>  466×466 baseline JPEG, 8 hex CRC digits;
 *                           slots 1..24 store ≤65516 bytes, 0 benchmarks ≤256 KiB.
 *   C                 提交（按当前打开的上传类型）
 *   X                 放弃
 *   S<slot>           进入勋章模式显示该槽
 *   E                 退出勋章模式
 *   R<secs>           勋章模式自动轮播间隔（0 关闭）
 *   D<slot>           清空该图库槽（1..24）
 *   I<slot>           OK info <slot> <crc32> <UTF-8 hex or ->
 *   N<slot>,<crc32>,<UTF-8 hex or ->  name this exact image; '-' clears it
 *   T<slot>,<offset>  只读一段已存 JPEG。STA = 'T', slot, offset LE16, total LE16, JPEG bytes.
 *   B<20..100>        亮度百分比
 *   M<0|1>            恢复声音 / 静音
 *   ?                 查询状态；occ 只列旧版 1..3，v=2 的 used、avail 为 24 位掩码
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "badge_jpeg.h"
#include "badge_control.h"
#include "host/ble_att.h"
#include "host/ble_uuid.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/ble_sm.h"
#include "mbedtls/platform_util.h"
#include "psa/crypto.h"
#include "nvs.h"
#include "host/util/util.h"
#include "services/gatt/ble_svc_gatt.h"

#include "muse_blex.h"
#include "ble_server.h"
#include "muse_gallery.h"
#include "muse_pixel_avatar.h"
#include "muse_ui.h"
#include "muse_state.h"
#include "muse_settings.h"
#include "muse_link.h"
#include "muse_ble.h"
#include "badge_extra.h"

static const char *TAG = "muse.blex";

/* 4d505853-000X-4000-8000-6c696e6b6267, little-endian */
#define MSPX_UUID(x) BLE_UUID128_INIT(0x67, 0x62, 0x6b, 0x6e, 0x69, 0x6c, 0x00, 0x80, \
                                      0x00, 0x40, x, 0x00, 0x53, 0x58, 0x50, 0x4d)

static const ble_uuid128_t SVC_UUID = MSPX_UUID(0x01);
static const ble_uuid128_t CMD_UUID = MSPX_UUID(0x02);
static const ble_uuid128_t DAT_UUID = MSPX_UUID(0x03);
static const ble_uuid128_t STA_UUID = MSPX_UUID(0x04);

typedef enum { UP_NONE = 0, UP_AVATAR, UP_GALLERY, UP_JPEG } up_kind_t;

enum { EDGE = 466, RAW_SIZE = EDGE * EDGE * 2, JPEG_LIMIT = 256 * 1024,
       JPEG_STORE_LIMIT = 65536 - 20, LEGACY_SLOTS = 3, STATUS_SIZE = 192 };
_Static_assert(STATUS_SIZE >= 21 + MUSE_GALLERY_NAME_BYTES * 2, "MSPX info buffer too short");
_Static_assert(MUSE_GALLERY_SLOTS <= 24, "MSPX v2 uses six-digit slot masks");
typedef struct {
    uint8_t *data;
    size_t len, cap;
    uint32_t crc;
    int slot;
} jpeg_upload_t;
static jpeg_upload_t s_jpeg;

static up_kind_t s_kind;
static uint16_t s_cmd_handle;
static uint16_t s_sta_handle;
static atomic_uint s_conn = BLE_HS_CONN_HANDLE_NONE;
static atomic_bool s_sta_sub, s_upload, s_pending;
static atomic_llong s_until;
static char s_request[STATUS_SIZE];     /* NimBLE -> keeper; only one outstanding operation */
static uint32_t s_last_report;

/* MSPX uses authenticated numeric comparison. Pin the resolved
 * identity AND the SC bond's LTK digest: an address or a new key alone is
 * never enough. Only the keeper reads the bond store and persists a claim. */
typedef struct {
    ble_addr_t peer;
    uint8_t digest[32];
} badge_owner_t;
static badge_owner_t s_owner;
static atomic_bool s_bound, s_forget, s_passkey_seen, s_allow_check;
static atomic_uint s_epoch = 1, s_authorized_epoch, s_request_epoch;
static atomic_llong s_auth_deadline;
static bool s_owner_ready;
static atomic_uint s_compare;
void muse_blex_host_config(void)
{
    muse_ble_configure_host();
    ble_hs_cfg.sm_io_cap=BLE_SM_IO_CAP_DISP_YES_NO;
}

/* Upper bits identify this connection, lower 20 bits hold the six digits.
 * A delayed click must never approve a later connection's prompt. */
uint32_t muse_blex_compare(void)
{
    return !s_bound && !s_forget && muse_blex_window_seconds()>0 ? atomic_load(&s_compare) : 0;
}
void muse_blex_answer(uint32_t token, bool accept)
{
    unsigned epoch=s_epoch;
    uint16_t conn=s_conn;
    if(!token || token!=muse_blex_compare() || conn==BLE_HS_CONN_HANDLE_NONE ||
       (token>>20)!=(epoch&4095u) || !atomic_compare_exchange_strong(&s_compare,&token,0)) return;
    struct ble_sm_io io={.action=BLE_SM_IOACT_NUMCMP,.numcmp_accept=accept?1:0};
    if(epoch!=s_epoch || conn!=s_conn || !muse_blex_window_seconds())return;
    s_passkey_seen=accept;
    int rc=ble_sm_inject_io(conn,&io);
    if(rc){s_passkey_seen=false;ESP_LOGW(TAG,"comparison response failed rc=%d",rc);}
    if(!accept)muse_blex_window_set(false);
}

bool muse_blex_bound(void) { return s_bound; }

static bool persist_owner(const badge_owner_t *owner)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("badge_pair", NVS_READWRITE, &h);
    if (e != ESP_OK) return false;
    e = owner ? nvs_set_blob(h, "owner_v1", owner, sizeof(*owner)) : nvs_erase_key(h, "owner_v1");
    if (!owner && e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

void muse_blex_storage_ready(void)
{
    nvs_handle_t h;
    size_t n = sizeof(s_owner);
    esp_err_t e = nvs_open("badge_pair", NVS_READONLY, &h);
    if (e == ESP_OK) {
        e = nvs_get_blob(h, "owner_v1", &s_owner, &n);
        nvs_close(h);
    }
    s_bound = e == ESP_OK && n == sizeof(s_owner);
    s_owner_ready = s_bound || e == ESP_ERR_NVS_NOT_FOUND;
    if (!s_owner_ready) ESP_LOGE(TAG, "MSPX owner storage unavailable");
}

void muse_blex_unbind(void)
{
    s_forget = true;
    s_until = 0;
    s_authorized_epoch = 0;
    muse_link_ble_apply();
}

void muse_blex_factory_reset(void)
{
    muse_blex_unbind();
    if (!persist_owner(NULL)) ESP_LOGE(TAG, "MSPX reset failed");
}

int muse_blex_window_seconds(void)
{
    int64_t left = atomic_load(&s_until) - esp_timer_get_time();
    return left > 0 ? (int)((left + 999999) / 1000000) : 0;
}

static bool wants_advertising(void)
{
    return s_owner_ready && !s_forget && (s_bound || muse_blex_window_seconds() > 0) &&
           !ble_server_muse_gatt_refused();
}

bool muse_blex_connected(void)
{
    return s_bound && s_authorized_epoch == s_epoch && wants_advertising() &&
           s_conn != BLE_HS_CONN_HANDLE_NONE && s_sta_sub;
}

uint32_t muse_blex_passkey(void)
{
    if (!s_passkey_seen || !muse_blex_window_seconds() || s_bound || s_forget) return 0;
    muse_ble_status_t st = {0};
    muse_ble_status(&st);
    return st.passkey;
}

bool muse_blex_upload_busy(void) { return s_upload || s_pending; }

void muse_blex_window_set(bool open)
{
    if(!open)s_compare=0;
    /* Never grant a pre-existing Link connection access when the user taps Open. */
    if (open && (!s_owner_ready || s_bound || s_forget || ble_server_has_connection() || s_upload || s_pending)) return;
    atomic_store(&s_until, open ? esp_timer_get_time() + 300LL * 1000000 : 0);
    ESP_LOGI(TAG, "MSPX local window %s", open ? "open 300s" : "closed");
    muse_link_ble_apply();  /* wake the keeper, no blocking controller init on LVGL */
}

static bool read_bond(uint16_t conn, badge_owner_t *candidate)
{
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0 || !d.sec_state.encrypted || !d.sec_state.authenticated ||
        !d.sec_state.bonded || d.sec_state.key_size != 16) return false;
    struct ble_store_key_sec key = { .peer_addr = d.peer_id_addr };
    struct ble_store_value_sec sec = {0};
    size_t len = 0;
    bool ok = ble_store_read_our_sec(&key, &sec) == 0 && sec.sc && sec.authenticated &&
              sec.ltk_present && sec.key_size == 16 && ble_addr_cmp(&sec.peer_addr, &d.peer_id_addr) == 0 &&
              psa_crypto_init() == PSA_SUCCESS &&
              psa_hash_compute(PSA_ALG_SHA_256, sec.ltk, sizeof(sec.ltk), candidate->digest,
                               sizeof(candidate->digest), &len) == PSA_SUCCESS && len == sizeof(candidate->digest);
    candidate->peer = d.peer_id_addr;
    mbedtls_platform_zeroize(&sec, sizeof(sec));
    return ok;
}

static void authenticate(void)
{
    unsigned epoch = s_epoch;
    uint16_t conn = s_conn;
    badge_owner_t candidate = {0};
    if (conn == BLE_HS_CONN_HANDLE_NONE || !wants_advertising()) return;
    bool ok = read_bond(conn, &candidate);
    if (ok && s_bound) {
        ok = ble_addr_cmp(&s_owner.peer, &candidate.peer) == 0 &&
             memcmp(s_owner.digest, candidate.digest, sizeof(candidate.digest)) == 0;
    } else if (ok) {
        ok = s_passkey_seen && muse_blex_window_seconds() && epoch == s_epoch && !s_forget &&
             persist_owner(&candidate);
        if (ok) {
            s_owner = candidate;
            s_bound = true;
            s_until = 0;
        }
    }
    mbedtls_platform_zeroize(&candidate, sizeof(candidate));
    if (epoch != s_epoch || conn != s_conn || s_forget) return;
    if (ok) {
        s_authorized_epoch = epoch;
        ESP_LOGI(TAG, "MSPX owner authenticated");
    } else {
        ESP_LOGW(TAG, "MSPX rejected: SC bond or identity check failed");
        ble_gap_terminate(conn, BLE_ERR_AUTH_FAIL);
    }
}

static void notify_bytes(const void *data, size_t len)
{
    uint16_t conn = atomic_load(&s_conn);
    if (conn == BLE_HS_CONN_HANDLE_NONE || !muse_blex_connected() || s_request_epoch != s_epoch) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (!om || ble_gatts_notify_custom(conn, s_sta_handle, om) != 0) ESP_LOGW(TAG, "STA notify failed");
}

static void notify_status(const char *text)
{
    notify_bytes(text, strlen(text));
}

static size_t up_len(void)
{
    if (s_kind == UP_JPEG) return s_jpeg.len;
    if (s_kind == UP_AVATAR) return muse_pixel_avatar_upload_len();
    if (s_kind == UP_GALLERY) return muse_gallery_upload_len();
    return 0;
}

static size_t up_cap(void)
{
    if (s_kind == UP_JPEG) return s_jpeg.cap;
    if (s_kind == UP_AVATAR) return muse_pixel_avatar_upload_cap();
    if (s_kind == UP_GALLERY) return muse_gallery_upload_cap();
    return 0;
}

static void jpeg_clear(void)
{
    heap_caps_free(s_jpeg.data);
    s_jpeg = (jpeg_upload_t){0};
}

static void do_abort(void)
{
    if (s_kind == UP_JPEG) jpeg_clear();
    if (s_kind == UP_AVATAR) muse_pixel_avatar_upload_abort();
    if (s_kind == UP_GALLERY) muse_gallery_upload_abort();
    s_kind = UP_NONE;
    s_last_report = 0;
    atomic_store(&s_upload, false);
}

static int decimal(const char *s, int max)
{
    if (!*s) return -1;
    int value = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return -1;
        value = value * 10 + *s - '0';
        if (value > max) return -1;
    }
    return value;
}

static bool jpeg_request(const char *cmd, int *slot, size_t *bytes, uint32_t *crc)
{
    const char *p = cmd + 1;
    if (*p < '0' || *p > '9') return false;
    int id = *p++ - '0';
    if (id && *p >= '0' && *p <= '9') id = id * 10 + (*p++ - '0');
    if (id > MUSE_GALLERY_SLOTS || *p++ != ',') return false;
    *slot = id;
    const size_t limit = id ? JPEG_STORE_LIMIT : JPEG_LIMIT;
    size_t n = 0;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (*p++ - '0');
        if (n > limit) return false;
    }
    if (n < 64 || *p++ != ',' || strlen(p) != 8) return false;
    *bytes = n;
    *crc = 0;
    for (; *p; p++) {
        unsigned digit;
        if (*p >= '0' && *p <= '9') digit = *p - '0';
        else if (*p >= 'a' && *p <= 'f') digit = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') digit = *p - 'A' + 10;
        else return false;
        *crc = (*crc << 4) | digit;
    }
    return true;
}

/* Keeper only. Do not publish a frame that cannot be decoded on this board.
 * The caller owns the JPEG until do_abort(), after synchronous storage. */
static const char *commit_jpeg(void)
{
    if (!s_jpeg.data || s_jpeg.len != s_jpeg.cap) return "incomplete";
    if (muse_gallery_crc16(s_jpeg.data, s_jpeg.len) != s_jpeg.crc) return "crc";
    uint16_t *out = heap_caps_malloc(RAW_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) return "memory";
    bool valid = badge_jpeg_decode(s_jpeg.data, s_jpeg.len, out);
    heap_caps_free(out);
    if (!valid) return "decode";
    if (!muse_blex_connected()) return "closed";
    if (!s_jpeg.slot) {
        ESP_LOGI(TAG, "benchmark decode ok: %u B -> %u pixels", (unsigned)s_jpeg.len, (unsigned)(EDGE * EDGE));
        return NULL;
    }
    if (muse_gallery_upload_cap()) return "busy";
    if (!muse_gallery_slot_available(s_jpeg.slot)) return "unavailable";
    return muse_gallery_store_jpeg(s_jpeg.slot, s_jpeg.data, s_jpeg.len) ? NULL : "write";
}

static void format_status(char *out, size_t cap)
{
    muse_power_t p = muse_state_power();
    char occ[2 * LEGACY_SLOTS] = "-";
    unsigned pos = 0, used = 0, avail = 0;
    for (int i = 1; i <= MUSE_GALLERY_SLOTS; i++) {
        unsigned bit = 1u << (i - 1);
        if (muse_gallery_slot_available(i)) avail |= bit;
        if (!muse_gallery_slot_has(i)) continue;
        used |= bit;
        if (i > LEGACY_SLOTS) continue;
        if (pos) occ[pos++] = ',';
        occ[pos++] = '0' + i;
        occ[pos] = 0;
    }
    snprintf(out, cap, "ST auth=1 kind=%d len=%u cap=%u bat=%d chg=%d slot=%d occ=%s br=%d mute=%d car=%u jpg=1 v=2 used=%06x avail=%06x thumb=1 qr=1 mini=48 meta=1",
             (int)s_kind, (unsigned)up_len(), (unsigned)up_cap(), p.battery_pct,
             p.charging ? 1 : 0, muse_gallery_current_slot(), occ, muse_settings_brightness(),
             muse_settings_speaker_on() ? 0 : 1, (unsigned)muse_gallery_carousel(), used, avail);
}

/* The keeper reads at most one bounded slice. No cursor survives a disconnect;
 * each request supplies its own absolute offset, so retries are idempotent. */
enum { THUMB_HEADER = 6, THUMB_PAYLOAD = 106, MINI = 48 };
static uint16_t *mini;
static atomic_int mini_slot;
/* Build one bounded preview on the keeper, never decode on NimBLE's host stack. */
static bool build_mini(int slot)
{
    mini_slot = 0;
    if (slot < 1 || slot > MUSE_GALLERY_SLOTS) return false;
    if (!mini) mini = heap_caps_malloc(MINI*MINI*2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!mini) return false;
    uint8_t *jpg = heap_caps_malloc(JPEG_STORE_LIMIT,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    uint16_t *pixels = heap_caps_malloc(RAW_SIZE,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    size_t total=0;
    bool ok = jpg && pixels && muse_gallery_read_jpeg(slot,0,jpg,JPEG_STORE_LIMIT,&total)>0 &&
              badge_jpeg_decode(jpg,total,pixels);
    if (ok) {
        for (unsigned y=0;y<MINI;y++) for (unsigned x=0;x<MINI;x++) {
            unsigned r=0,g=0,b=0;
            for (unsigned j=0;j<4;j++) for(unsigned i=0;i<4;i++) {
                unsigned sy=(8*y+2*j+1)*EDGE/(8*MINI), sx=(8*x+2*i+1)*EDGE/(8*MINI);
                uint16_t v=pixels[sy*EDGE+sx];r+=v>>11;g+=(v>>5)&63;b+=v&31;
            }
            mini[y*MINI+x]=(r/16<<11)|(g/16<<5)|(b/16);
        }
        mini_slot=slot;
    }
    heap_caps_free(pixels);heap_caps_free(jpg);
    return ok;
}
/* A new client requests a single explicit read of the next STA value.
 * The command callback and the read callback run on the same NimBLE host. */
static uint8_t read_frame[THUMB_HEADER + THUMB_PAYLOAD];
static uint16_t read_size;
static int prepare_read(uint16_t conn, const char *cmd)
{
    read_size = 0;
    if (s_kind != UP_NONE) return BLE_ATT_ERR_UNLIKELY;
    const char *p = cmd + 1;
    int slot = 0;
    while (*p >= '0' && *p <= '9') {
        slot = slot * 10 + *p++ - '0';
        if (slot > MUSE_GALLERY_SLOTS) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (slot < 1 || *p != ',') return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int offset = decimal(p + 1, JPEG_STORE_LIMIT - 1);
    if (offset < 0) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    unsigned mtu = ble_att_mtu(conn);
    if (mtu < 23) return BLE_ATT_ERR_UNLIKELY;
    size_t cap = mtu - 3 - THUMB_HEADER, total = 0;
    if (cap > THUMB_PAYLOAD) cap = THUMB_PAYLOAD;
    size_t n;
    if(cmd[0]=='U') {
        total=MINI*MINI*2;
        if(slot!=mini_slot || !mini || (size_t)offset>=total) return BLE_ATT_ERR_UNLIKELY;
        n=total-offset<cap?total-offset:cap;
        memcpy(read_frame+THUMB_HEADER,((const uint8_t *)mini)+offset,n);
    } else n = muse_gallery_read_jpeg(slot, offset, read_frame + THUMB_HEADER, cap, &total);
    if (!n || n > cap || total > JPEG_STORE_LIMIT || offset + n > total) return BLE_ATT_ERR_UNLIKELY;
    read_frame[0] = 'T'; read_frame[1] = slot;
    read_frame[2] = offset; read_frame[3] = offset >> 8;
    read_frame[4] = total; read_frame[5] = total >> 8;
    read_size = THUMB_HEADER + n;
    return 0;
}
static void send_thumbnail(void)
{
    uint8_t frame[THUMB_HEADER + THUMB_PAYLOAD];
    const char *error = NULL;
    size_t total = 0, count = 0;
    uint16_t conn = atomic_load(&s_conn);
    const char *p = s_request + 1;
    int slot = 0;
    while (*p >= '0' && *p <= '9') {
        slot = slot * 10 + (*p++ - '0');
        if (slot > MUSE_GALLERY_SLOTS) break;
    }
    int offset = *p == ',' ? decimal(p + 1, JPEG_STORE_LIMIT - 1) : -1;
    if (s_kind != UP_NONE) error = "ERR busy";
    else if (slot < 1 || slot > MUSE_GALLERY_SLOTS || offset < 0) error = "ERR thumb syntax";
    else {
        const unsigned mtu = ble_att_mtu(conn);
        if (mtu >= 23) {
            size_t limit = mtu - 3 - THUMB_HEADER;
            if (limit > THUMB_PAYLOAD) limit = THUMB_PAYLOAD;
            count = muse_gallery_read_jpeg(slot, (size_t)offset, frame + THUMB_HEADER, limit, &total);
            if (count > limit || total > JPEG_STORE_LIMIT || (size_t)offset + count > total) count = 0;
        }
        if (!count) error = "ERR thumb";
        else {
            frame[0] = 'T'; frame[1] = (uint8_t)slot;
            frame[2] = (uint8_t)offset; frame[3] = (uint8_t)(offset >> 8);
            frame[4] = (uint8_t)total; frame[5] = (uint8_t)(total >> 8);
        }
    }
    s_pending = false;
    if (conn != atomic_load(&s_conn) || !muse_blex_connected()) return;
    if (error) notify_status(error);
    else notify_bytes(frame, THUMB_HEADER + count);
}

static int meta_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Processed by the keeper only after subscription, authorization and idle checks. */
static const char *meta_command(const char *cmd, char *out, size_t cap, size_t payload)
{
    const char *p = cmd + 1;
    if (*p < '1' || *p > '9') return "meta syntax";
    int slot = *p++ - '0';
    if (*p >= '0' && *p <= '9') slot = slot * 10 + (*p++ - '0');
    if (slot > MUSE_GALLERY_SLOTS) return "meta syntax";
    char name[MUSE_GALLERY_NAME_BYTES + 1];
    uint32_t crc = 0;
    if (cmd[0] == 'I') {
        if (*p) return "info syntax";
        const char *error = muse_gallery_info(slot, &crc, name);
        if (error) return error;
        int prefix = snprintf(out, cap, "OK info %d %08x ", slot, (unsigned)crc);
        size_t n = strlen(name);
        size_t len = (size_t)prefix + (n ? 2*n : 1);
        if (prefix < 0 || len >= cap || len > payload) return "mtu";
        static const char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < n; i++) {
            unsigned byte = (uint8_t)name[i];
            out[prefix + 2*i] = digits[byte >> 4];
            out[prefix + 2*i + 1] = digits[byte & 15];
        }
        if (!n) out[prefix] = '-';
        out[len] = 0;
        return NULL;
    }
    if (*p++ != ',' || strlen(p) < 10 || p[8] != ',') return "name syntax";
    for (int i = 0; i < 8; i++) {
        int d = meta_hex(*p++);
        if (d < 0) return "name syntax";
        crc = (crc << 4) | (unsigned)d;
    }
    p++;
    size_t len = strlen(p);
    if (len == 1 && *p == '-') len = 0;
    if (len % 2 || len > 2*MUSE_GALLERY_NAME_BYTES) return "name syntax";
    for (size_t i = 0; i < len; i += 2) {
        int hi = meta_hex(p[i]), lo = meta_hex(p[i+1]);
        if (hi < 0 || lo < 0 || !(hi || lo)) return "name syntax";
        name[i/2] = (char)((hi << 4) | lo);
    }
    name[len/2] = 0;
    const char *error = muse_gallery_set_name(slot, crc, name);
    if (error) return error;
    snprintf(out, cap, "OK name %d", slot);
    return NULL;
}

/* The application result goes through STA, independently of the ATT response. */
static void handle_cmd(const char *cmd, char *out, size_t out_cap)
{
    if (!cmd || !*cmd) { snprintf(out, out_cap, "ERR empty"); return; }
    if (strchr("CXE?",cmd[0]) && cmd[1]) { snprintf(out,out_cap,"ERR syntax"); return; }
    if (s_kind != UP_NONE && !strchr("CX?", cmd[0])) { snprintf(out,out_cap,"ERR busy"); return; }

    switch (cmd[0]) {
    case 'W':
    case 'O':
        if (!muse_blex_extra(cmd, out, out_cap)) snprintf(out, out_cap, "ERR unknown");
        return;
    case 'I':
    case 'N': {
        uint16_t conn = atomic_load(&s_conn);
        if (conn == BLE_HS_CONN_HANDLE_NONE || !muse_blex_connected()) {
            snprintf(out, out_cap, "ERR closed");
            return;
        }
        unsigned mtu = ble_att_mtu(conn);
        const char *error = mtu < 23 ? "mtu" : meta_command(cmd, out, out_cap, mtu-3);
        if (error) snprintf(out, out_cap, "ERR %s", error);
        return;
    }
    case 'V': {
        int slot=decimal(cmd+1,MUSE_GALLERY_SLOTS);
        if(build_mini(slot))snprintf(out,out_cap,"OK mini %d",slot);
        else snprintf(out,out_cap,"ERR mini");
        return;
    }
    case 'J': {
        jpeg_upload_t upload = {0};
        if (!jpeg_request(cmd, &upload.slot, &upload.cap, &upload.crc)) {
            snprintf(out, out_cap, "ERR jpeg syntax");
            return;
        }
        if (upload.slot && !muse_gallery_slot_available(upload.slot)) {
            snprintf(out, out_cap, "ERR jpeg unavailable");
            return;
        }
        upload.data = heap_caps_malloc(upload.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!upload.data) { snprintf(out, out_cap, "ERR jpeg memory"); return; }
        s_jpeg = upload;
        s_last_report = 0;
        s_kind = UP_JPEG;
        s_upload = true;
        muse_ui_upload_progress(2, 0);
        snprintf(out, out_cap, "OK jpeg %d %u", upload.slot, (unsigned)upload.cap);
        return;
    }
    case 'A': {                      /* A<bytes> */
        long bytes = decimal(cmd + 1, 2560 * 1024);
        if (bytes >= 64 && muse_pixel_avatar_upload_begin((size_t)bytes)) {
            s_kind = UP_AVATAR;
            s_last_report = 0;
            s_upload = true;
            muse_ui_upload_progress(1, 0);   /* 屏幕上开始显示进度 */
            snprintf(out, out_cap, "OK avatar %ld", bytes);
        } else {
            snprintf(out, out_cap, "ERR avatar begin");
        }
        return;
    }
    case 'G': {                      /* G<slot>,<bytes> */
        int slot = cmd[1] - '0';
        const long bytes = 466 * 466 * 2;
        if (slot < 1 || slot > LEGACY_SLOTS || cmd[2] != ',' || decimal(cmd + 3, bytes) != bytes) {
            snprintf(out, out_cap, "ERR gallery size");
            return;
        }
        if (muse_gallery_upload_begin(slot, (size_t)bytes)) {
            s_kind = UP_GALLERY;
            s_last_report = 0;
            s_upload = true;
            muse_ui_upload_progress(2, 0);
            snprintf(out, out_cap, "OK gallery %d %ld", slot, bytes);
        } else {
            snprintf(out, out_cap, "ERR gallery begin");
        }
        return;
    }
    case 'C': {                      /* commit */
        if (s_kind == UP_JPEG) {
            bool benchmark = s_jpeg.slot == 0;
            const char *err = commit_jpeg();
            do_abort();
            if (benchmark) muse_ui_upload_progress(0, 0);
            else muse_ui_upload_done(!err);
            if (err) snprintf(out, out_cap, "ERR jpeg %s", err);
            else snprintf(out, out_cap, "OK commit");
            return;
        }
        bool ok = false;
        if (s_kind == UP_AVATAR) ok = muse_pixel_avatar_upload_commit();
        else if (s_kind == UP_GALLERY) ok = muse_gallery_upload_commit();
        s_kind = UP_NONE;
        s_upload = false;
        muse_ui_upload_done(ok);
        snprintf(out, out_cap, ok ? "OK commit" : "ERR commit");
        return;
    }
    case 'X':
        do_abort();
        muse_ui_upload_progress(0, 0);
        snprintf(out, out_cap, "OK abort");
        return;
    case 'S': case 'B': case 'M': case 'R':
        badge_control(cmd, out, out_cap);
        return;
    case 'D': {                     /* D<slot>：清空该槽 */
        int slot = decimal(cmd + 1, MUSE_GALLERY_SLOTS);
        bool ok = muse_gallery_clear(slot);
        snprintf(out, out_cap, ok ? "OK clear %d" : "ERR clear", slot);
        return;
    }
    case 'E':
        muse_gallery_exit();
        snprintf(out, out_cap, "OK exit");
        return;
    case '?': format_status(out, out_cap); return;
    default:
        snprintf(out, out_cap, "ERR unknown");
        return;
    }
}

/* One producer (NimBLE host), one consumer (keeper). Flash erases, CRC and
 * NVS commits never run on the host's 4 KiB stack or block the ATT response.
 * The peer must await STA's OK before issuing the next command or first DAT. */
bool muse_blex_window_poll(void)
{
    int64_t deadline = atomic_load(&s_until);
    bool expired = deadline && esp_timer_get_time() >= deadline &&
                   atomic_compare_exchange_strong(&s_until, &deadline, 0);
    if (s_forget) {
        if (s_conn != BLE_HS_CONN_HANDLE_NONE) ble_server_disconnect_client();
        if (persist_owner(NULL)) {
            if (s_bound && ble_server_is_synced()) (void)ble_gap_unpair(&s_owner.peer);
            s_bound = false;
            mbedtls_platform_zeroize(&s_owner, sizeof(s_owner));
            s_forget = false;
            expired = true;
        }
    }
    if (atomic_exchange(&s_allow_check, false)) authenticate();
    if (s_conn != BLE_HS_CONN_HANDLE_NONE && s_authorized_epoch != s_epoch &&
        esp_timer_get_time() >= s_auth_deadline) ble_server_disconnect_client();
    if (s_pending) {
        if (s_request[0] == 'T' && s_request_epoch == s_epoch && muse_blex_connected()) {
            send_thumbnail();
        } else {
            char out[STATUS_SIZE] = "ERR closed";
            if (s_request_epoch == s_epoch && muse_blex_connected()) handle_cmd(s_request, out, sizeof(out));
            if (!strchr("INWO", s_request[0])) ESP_LOGI(TAG, "MSPX %c -> %s", s_request[0], out);
            mbedtls_platform_zeroize(s_request, sizeof(s_request));
            s_pending = false;  /* publish begin/commit before the peer can respond */
            notify_status(out);
            mbedtls_platform_zeroize(out, sizeof(out));
        }
    }
    if (!wants_advertising() && s_conn != BLE_HS_CONN_HANDLE_NONE) ble_server_disconnect_client();
    if (s_upload && !s_pending && s_conn == BLE_HS_CONN_HANDLE_NONE) {
        do_abort();
        muse_ui_upload_progress(0, 0);
    }
    return expired;
}

static int cmd_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (conn_handle != s_conn || !muse_blex_connected()) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    if (s_pending) return BLE_ATT_ERR_INSUFFICIENT_RES;

    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (!len || len >= sizeof(s_request)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (ble_hs_mbuf_to_flat(ctxt->om, s_request, len, NULL) != 0 || memchr(s_request, 0, len)) {
        mbedtls_platform_zeroize(s_request, sizeof(s_request));
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    while (len && (s_request[len-1] == '\n' || s_request[len-1] == '\r')) len--;
    if (!len) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    s_request[len] = 0;
    s_request_epoch = s_epoch;
    read_size = 0;
    if (s_request[0] == 'Q' || s_request[0]=='U') return prepare_read(conn_handle, s_request);
    s_pending = true;
    muse_link_ble_apply();
    return 0;
}

static int dat_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (conn_handle != s_conn || !muse_blex_connected()) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    if (s_pending || s_kind == UP_NONE) return BLE_ATT_ERR_UNLIKELY;

    uint8_t buf[512];
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    size_t before = up_len();
    if (!len || len > sizeof(buf) || before + len > up_cap()) {
        do_abort();
        muse_ui_upload_done(false);
        notify_status("ERR data size");
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, NULL) != 0) return BLE_ATT_ERR_UNLIKELY;

    size_t total;
    if (s_kind == UP_JPEG) {
        memcpy(s_jpeg.data + s_jpeg.len, buf, len);
        s_jpeg.len += len;
        total = s_jpeg.len;
    } else {
        total = (s_kind == UP_AVATAR) ? muse_pixel_avatar_upload_append(buf, len)
                                     : muse_gallery_upload_append(buf, len);
    }
    size_t cap = up_cap();
    if (total != before + len) {
        do_abort();
        muse_ui_upload_done(false);
        notify_status("ERR data");
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (cap) {
        muse_ui_upload_progress(s_kind == UP_AVATAR ? 1 : 2, (int)(total * 100 / cap));
    }

    /* 每 ~8 KB 报一次进度，避免通知风暴 */
    if (total - s_last_report >= 8192 || total == up_cap()) {
        s_last_report = (uint32_t)total;
        char msg[48];
        snprintf(msg, sizeof(msg), "P %u/%u", (unsigned)total, (unsigned)up_cap());
        notify_status(msg);
    }
    return 0;
}

static int sta_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (conn_handle != s_conn || !muse_blex_connected()) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        if (s_pending) return BLE_ATT_ERR_INSUFFICIENT_RES;
        if (read_size && s_sta_sub) {
            uint16_t n = read_size;
            read_size = 0;
            return os_mbuf_append(ctxt->om, read_frame, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        char out[STATUS_SIZE];
        format_status(out, sizeof(out));
        return os_mbuf_append(ctxt->om, out, strlen(out)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_chr_def s_chrs[] = {
    {
        .uuid = &CMD_UUID.u,
        .access_cb = cmd_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY |
                 BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
        .val_handle = &s_cmd_handle,
    },
    {
        .uuid = &DAT_UUID.u,
        .access_cb = dat_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP |
                 BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
    },
    {
        .uuid = &STA_UUID.u,
        .access_cb = sta_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN,
        .val_handle = &s_sta_handle,
    },
    {0},
};

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = s_chrs,
    },
    {0},
};

/* The standard Muse callback injects the random display passkey. Protect an
 * existing owner's key from its automatic repeat-pairing replacement; all
 * other official Muse/Link GAP handling remains with the original callback. */
int muse_blex_muse_gap(struct ble_gap_event *event)
{
    if(event->type==BLE_GAP_EVENT_PASSKEY_ACTION && event->passkey.params.action==BLE_SM_IOACT_NUMCMP){
        if(s_bound || s_forget || event->passkey.conn_handle!=s_conn || !muse_blex_window_seconds()){
            ble_gap_terminate(event->passkey.conn_handle,BLE_ERR_AUTH_FAIL);
        }else{
            s_compare=((s_epoch&4095u)<<20)|(event->passkey.params.numcmp+1u);
            muse_state_poke();
            ESP_LOGI(TAG,"numeric comparison pending");
        }
        return 0;
    }
    if (s_bound || s_forget) {
        if (event->type == BLE_GAP_EVENT_REPEAT_PAIRING) return BLE_GAP_REPEAT_PAIRING_IGNORE;
        if (event->type == BLE_GAP_EVENT_PASSKEY_ACTION) {
            ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }
    }
    return muse_ble_gap_event(event);
}

static int blex_gap_event(struct ble_gap_event *event)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0 && wants_advertising()) {
            if (s_pending || s_upload) {
                ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            s_epoch++;
            s_authorized_epoch = 0;
            s_allow_check = false;
            s_passkey_seen = false;
            mini_slot = 0;
            read_size = 0;
            s_sta_sub = false;
            s_auth_deadline = esp_timer_get_time() + (s_bound ? 12000000LL : 70000000LL);
            s_conn = event->connect.conn_handle;
            int rc = ble_gap_security_initiate(event->connect.conn_handle);
            if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "MSPX security request rc=%d",rc);
            muse_link_ble_apply();
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.conn_handle == s_conn && !s_bound && muse_blex_window_seconds() &&
            event->passkey.params.action == BLE_SM_IOACT_DISP) s_passkey_seen = true;
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.conn_handle != s_conn) break;
        s_compare=0;
        ESP_LOGI(TAG,"encryption result status=%d",event->enc_change.status);
        s_authorized_epoch = 0;
        s_allow_check = event->enc_change.status == 0;
        if (event->enc_change.status) ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
        muse_link_ble_apply();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        if (event->disconnect.conn.conn_handle != s_conn) break;
        s_compare=0;
        ESP_LOGI(TAG, "disconnected");
        s_epoch++;
        s_authorized_epoch = 0;
        s_allow_check = false;
        s_passkey_seen = false;
        mini_slot = 0;
        read_size = 0;
        s_sta_sub = false;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        muse_link_ble_apply();  /* keeper frees incomplete upload, never an in-flight commit */
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.conn_handle == s_conn && event->subscribe.attr_handle == s_sta_handle) {
            s_sta_sub = event->subscribe.cur_notify;
            ESP_LOGI(TAG, "STA subscribed=%d", (int)s_sta_sub);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu %d", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

/* 通过 ble_server 的 companion 机制在主机启动前注册（不能在启动后再
 * count_cfg/add_svcs，NimBLE 会崩）；GAP 事件也由它分发。 */
static const ble_companion_t s_companion = {
    .svcs = s_svcs,
    .on_gap_event = blex_gap_event,
    .adv_uuid128 = SVC_UUID.value,
    .wants_advertising = wants_advertising,
};

void muse_blex_register(void)
{
    static bool registered;
    if (registered) return;
    registered = true;
    ble_server_set_companion(&s_companion);
    ESP_LOGI(TAG, "MSPX service queued (companion)");
}
