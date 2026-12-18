/*
 * muse_xz_session.c — 把 Muse 会话接到 xiaozhi 协议服务器（xiaoyun）
 *
 * 实现 muse_chat.h 的语音回合语义，替代 muse_chat_session.cpp 的 Meta Noise 传输。
 * 只实现会话任务本体；状态壳（muse_chat.c 的 status/test/configured/report）
 * 与助手（muse_chat_text.c 的 caption_px/console/unescape）、muse_glue.c 的
 * node_id 均已有实现，本文件不得重复定义。
 *
 * 结构（对齐 muse_voice.c 的消费契约，零改动）：
 *   命令队列 s_cmds（BEGIN/END/CANCEL/TEXT/CONNECT/FORGET/TEST）
 *   麦克风流 s_in（16k mono PCM，语音任务写）→ 60ms 帧 → opus → WS 上行
 *   回复流 s_out（16k mono PCM）← opus 解码 ← WS 下行二进制
 *   事件队列 s_events（HEARD/REPLY/DONE/ERROR，gen 代际过滤）
 *   字幕/进度：回复文本累积 + 播放游标按字节换算（muse_chat_text.c 助手分页）
 */

#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "png.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"
#include "esp_audio_enc.h"
#include "esp_audio_dec.h"
#include "esp_audio_types.h"
#include "esp_opus_enc.h"
#include "esp_opus_dec.h"
#include "esp_ae_rate_cvt.h"
#include "esp_timer.h"
#if CONFIG_MUSE_LATEST_REPLY
#include "muse_latest_reply.h"
#endif
#include "muse_xz_cert.h"   /* xiaoyun 证书链（服务器缺中间证书，需内嵌） */

#include "muse_chat.h"
#include "muse_chat_priv.h"
#include "muse_state.h"
#include "muse_clock.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_audio.h"
#include "muse_review.h"

static const char *TAG = "muse_xz";

/* ---- 常量（对齐 muse_chat_session.cpp 的消费契约）---- */
#define MIC_RATE           16000
#define EV_TEXT            72     /* muse_voice.c 的 text[96] 缓冲，留量 */
#define FRAME_MS           60
#define FRAME_SAMPLES      (MIC_RATE * FRAME_MS / 1000)   /* 960 */
#define SPEECH_CHARS_PER_S 14     /* 原实现：字幕长度未知时的播报速度假设 */
#define REPLY_TEXT_MAX     (12 * 1024)
#define S_IN_FRAMES        (MIC_RATE * 8)    /* 8 s 麦克风积压（256 KB PSRAM） */
#define S_OUT_FRAMES       (MIC_RATE * 2)    /* 2 s 回复音频（64 KB PSRAM） */
#define EV_QUEUE_LEN       16
#define CMD_QUEUE_LEN      16
#define INCOMING_QUEUE_LEN 24

/* xiaoyun 服务器（OTA 端点；WS 地址由 OTA 响应下发写入 NVS）。
 * 域名必须用横线写法 47-109-102-210：证书 CN 只匹配它，
 * 点分写法（47.109.102.210）TLS SNI 校验失败。 */
#define XZ_OTA_URL_DEFAULT "https://47-109-102-210.sslip.io:28443/xiaoyun/ota/"

/* ---- 类型 ---- */
typedef enum {
    CMD_BEGIN,
    CMD_END,
    CMD_CANCEL,
    CMD_TEXT,
    CMD_CONNECT,
    CMD_FORGET,
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    char text[192];
} cmd_t;

typedef struct {
    uint32_t gen;
    muse_hatch_ev_t type;
    char text[EV_TEXT];
} ev_t;

typedef struct {
    bool binary;
    uint8_t *data;
    size_t len;
} payload_t;

/* ---- 会话状态 ---- */
static QueueHandle_t s_cmds, s_events, s_incoming;
static StreamBufferHandle_t s_in, s_out;
static TaskHandle_t s_task;
static bool s_started;

static atomic_uint s_gen;
static atomic_bool s_turn_live;        /* BEGIN 后、END/CANCEL 前（上行开） */
static atomic_bool s_listen_sent;      /* listen start 已发出 */
static atomic_bool s_reply_wait;       /* turn_end 后等回复 */

static esp_websocket_client_handle_t s_ws;
static volatile bool s_channel_open;
static volatile bool s_hello_done;
static volatile bool s_mcp_ready;   /* MCP 握手完成：服务器此时才处理音频 */
static bool s_begin_deferred;       /* 本回合在等 MCP 就绪 */
static int64_t s_begin_defer_us;    /* 开始等待的时刻 */
static char s_session_id[80];

/* 凭据（OTA 激活后写入 NVS "xz" 命名空间） */
static char s_ws_url[192];
static char s_ws_token[128];
static int  s_ws_ver = 1;
static volatile bool s_creds_ready;
static volatile bool s_ota_running;
static int64_t s_last_ota_ms;
static int64_t s_hello_deadline_ms;
static int64_t s_connected_ms;        /* 本连接建立时刻（判断会话是否过期） */
static uint32_t s_uplink_frames;
static uint32_t s_review_turn;   /* 本回合的 latest-reply 页编号 */
static int64_t s_next_send_us;   /* 下一帧的实时发送时刻（限速，别突发冲垮服务端 VAD） */

/* 服务端音频参数（hello 下发） */
static int s_srv_rate = 16000;
static int s_srv_frame_ms = 60;

/* opus 编解码（esp_audio_codec v2.5 的句柄是 void*） */
static void *s_enc;
static void *s_dec;
static int s_enc_frame_samples;      /* 960 */
static int s_enc_outbuf;
static uint8_t s_opus_out[4096];   /* opus 单帧输出缓冲（编码器实际上限由 s_enc_outbuf 校验） */
static int16_t s_enc_acc[FRAME_SAMPLES];
static size_t s_enc_acc_n;
static int s_dec_rate = -1;
static esp_ae_rate_cvt_handle_t s_resam;   /* 服务端采样率 → 16k */

/* 回复文本（字幕/进度） */
static char *s_reply;                /* REPLY_TEXT_MAX PSRAM */
static size_t s_reply_len;
static uint32_t s_reply_frames;      /* 本回合累计回复帧数（16k） */

static muse_hatch_state_t s_state = MUSE_HATCH_NOT_SET;
static char s_state_detail[48];
static char s_vm_id[64];
static volatile bool s_resting;

/* ---- 前置声明 ---- */
static void session_task(void *arg);
static void xz_report(muse_hatch_state_t st, const char *detail);
static bool ensure_connected(void);
static void send_listen_state(const char *state, const char *mode);
static void send_abort(const char *reason);
static void handle_text_json(cJSON *root);
static void handle_binary(const uint8_t *data, size_t len);

/* ---- 小工具 ---- */

static void mac_string(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool wifi_is_up(void)
{
    /* 经 muse_link op 表走 glue → wifi_mgr_is_connected() */
    return muse_wifi_connected();
}

/* NVS "xz" 命名空间：凭据与 OTA URL */
static bool xz_nvs_get_str(const char *key, char *out, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open("xz", NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    bool ok = nvs_get_str(h, key, out, &len) == ESP_OK;
    nvs_close(h);
    return ok && out[0];
}

static void xz_nvs_set_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("xz", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

static void xz_nvs_erase_all(void)
{
    nvs_handle_t h;
    if (nvs_open("xz", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_creds(void)
{
    if (!xz_nvs_get_str("ws_url", s_ws_url, sizeof(s_ws_url))) s_ws_url[0] = 0;
    if (!xz_nvs_get_str("ws_token", s_ws_token, sizeof(s_ws_token))) s_ws_token[0] = 0;
    char ver[12] = {0};
    if (xz_nvs_get_str("ws_ver", ver, sizeof(ver))) s_ws_ver = atoi(ver);
    if (s_ws_ver < 1 || s_ws_ver > 3) s_ws_ver = 1;
    s_creds_ready = s_ws_url[0] && s_ws_token[0];
}

static void state_event(muse_hatch_ev_t type, const char *text)
{
    if (!s_events) return;
    ev_t ev = { .gen = atomic_load(&s_gen), .type = type, .text = {0} };
    if (text) strlcpy(ev.text, text, sizeof(ev.text));
    xQueueSend(s_events, &ev, 0);
}

static void xz_report(muse_hatch_state_t st, const char *detail)
{
    muse_hatch_report(st, detail);
}

/* ---- OTA：check-version → 激活码 → websocket 凭据 ---- */

static void ota_show_code(const char *code)
{
    ESP_LOGW(TAG, "==== 设备未绑定：请在 xiaoyun 控制台输入激活码 %s ====", code);
    muse_state_set_caption("绑定码 %s", code);
}

static bool xz_ota_check(void)
{
    char ota_url[160];
    if (!xz_nvs_get_str("ota_url", ota_url, sizeof(ota_url))) {
        strlcpy(ota_url, XZ_OTA_URL_DEFAULT, sizeof(ota_url));
    }
    char mac[24], uuid[40];
    mac_string(mac, sizeof(mac));
    mac_string(uuid, sizeof(uuid));
    ESP_LOGI(TAG, "OTA check: %s", ota_url);

    cJSON *body = cJSON_CreateObject();
    if (!body) return false;
    cJSON_AddStringToObject(body, "mac", mac);
    cJSON *app = cJSON_CreateObject();
    cJSON_AddStringToObject(app, "version", "1.0.0");
    cJSON_AddItemToObject(body, "application", app);
    char *post = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!post) return false;

    esp_http_client_config_t cfg = {
        .url = ota_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .cert_pem = XZ_CA_PEM,
    };
    esp_http_client_handle_t hc = esp_http_client_init(&cfg);
    if (!hc) { free(post); return false; }
    esp_http_client_set_header(hc, "Device-Id", mac);
    esp_http_client_set_header(hc, "Client-Id", uuid);
    esp_http_client_set_header(hc, "Content-Type", "application/json");

    char *resp = malloc(8192);
    bool got_body = false;
    if (resp) {
        memset(resp, 0, 8192);
        esp_err_t err = esp_http_client_open(hc, (int)strlen(post));
        if (err == ESP_OK) {
            esp_http_client_write(hc, post, (int)strlen(post));
            int status = esp_http_client_fetch_headers(hc);
            int http_code = esp_http_client_get_status_code(hc);
            ESP_LOGI(TAG, "OTA HTTP %d (len %d)", http_code, status);
            int total = 0, got = 0;
            while (total < 8191 && (got = esp_http_client_read(hc, resp + total, 8191 - total)) > 0) total += got;
            resp[total] = 0;
            got_body = total > 0;
            ESP_LOGI(TAG, "OTA body %d bytes: %.200s", total, resp);
        } else {
            ESP_LOGE(TAG, "OTA open failed: %s", esp_err_to_name(err));
        }
        esp_http_client_close(hc);
    }
    esp_http_client_cleanup(hc);
    free(post);
    if (!got_body || !resp) { free(resp); return false; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return false;

    /* server_time → 系统时钟（主屏时间的云依赖修复点） */
    cJSON *st = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsObject(st)) {
        cJSON *ts = cJSON_GetObjectItem(st, "timestamp");
        if (cJSON_IsNumber(ts) && ts->valuedouble > 1000000000) {
            bool has_off = false;
            int off = 0;
            cJSON *o = cJSON_GetObjectItem(st, "timezone_offset");
            if (cJSON_IsNumber(o)) { has_off = true; off = (int)o->valuedouble; }
            muse_clock_set((int64_t)(ts->valuedouble * 1000.0), has_off, (int16_t)off, false, 0, true);
        }
    }

    /* websocket 凭据 → NVS → 完成 */
    cJSON *wsj = cJSON_GetObjectItem(root, "websocket");
    if (cJSON_IsObject(wsj)) {
        cJSON *u = cJSON_GetObjectItem(wsj, "url");
        cJSON *t = cJSON_GetObjectItem(wsj, "token");
        cJSON *v = cJSON_GetObjectItem(wsj, "version");
        if (cJSON_IsString(u) && u->valuestring[0] && cJSON_IsString(t)) {
            xz_nvs_set_str("ws_url", u->valuestring);
            xz_nvs_set_str("ws_token", t->valuestring);
            char vs[12] = "1";
            if (cJSON_IsNumber(v)) snprintf(vs, sizeof(vs), "%d", (int)v->valuedouble);
            xz_nvs_set_str("ws_ver", vs);
            load_creds();
            ESP_LOGI(TAG, "websocket 凭据已写入（version %s）", vs);
            cJSON_Delete(root);
            return true;
        }
    }

    /* 未绑定：激活码提示（xiaoyun：控制台 6 位码绑定，绑定后下次 OTA 下发凭据） */
    cJSON *act = cJSON_GetObjectItem(root, "activation");
    if (cJSON_IsObject(act)) {
        cJSON *code = cJSON_GetObjectItem(act, "code");
        if (cJSON_IsString(code) && code->valuestring[0]) {
            ota_show_code(code->valuestring);
        } else if (cJSON_IsNumber(code)) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%" PRId64, (int64_t)code->valuedouble);
            ota_show_code(buf);
        } else {
            cJSON *msg = cJSON_GetObjectItem(act, "message");
            if (cJSON_IsString(msg)) ESP_LOGI(TAG, "activation: %s", msg->valuestring);
        }
    }
    cJSON_Delete(root);
    return false;
}

/* ---- opus ---- */

static bool opus_enc_open(void)
{
    esp_opus_enc_config_t cfg = {
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,
        .channel = ESP_AUDIO_MONO,
        .bits_per_sample = ESP_AUDIO_BIT16,
        .bitrate = ESP_OPUS_BITRATE_AUTO,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
        .complexity = 0,
        .enable_fec = false,
        .enable_dtx = true,
        .enable_vbr = true,
    };
    if (esp_opus_enc_open(&cfg, sizeof(cfg), &s_enc) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "opus enc open failed");
        s_enc = NULL;
        return false;
    }
    /* esp_opus_enc_get_frame_size 返回的是【字节】：60ms@16k mono = 1920 B = 960 samples */
    int frame_bytes = 0;
    esp_opus_enc_get_frame_size(s_enc, &frame_bytes, &s_enc_outbuf);
    s_enc_frame_samples = frame_bytes / (int)sizeof(int16_t);
    ESP_LOGI(TAG, "opus enc: %d B/frame = %d samples (%d ms), outbuf=%d",
             frame_bytes, s_enc_frame_samples,
             s_enc_frame_samples * 1000 / MIC_RATE, s_enc_outbuf);
    if (s_enc_frame_samples <= 0 || s_enc_frame_samples > FRAME_SAMPLES * 2 ||
        s_enc_outbuf <= 0 || s_enc_outbuf > (int)sizeof(s_opus_out)) {
        ESP_LOGE(TAG, "opus enc sizes out of range (samples=%d outbuf=%d)",
                 s_enc_frame_samples, s_enc_outbuf);
        s_enc_frame_samples = FRAME_SAMPLES;
        s_enc_outbuf = (int)sizeof(s_opus_out);
    }
    return true;
}

static void opus_enc_close(void)
{
    if (s_enc) { esp_opus_enc_close(s_enc); s_enc = NULL; }
    s_enc_acc_n = 0;
}

static bool opus_dec_open(int rate, int frame_ms)
{
    esp_opus_dec_cfg_t cfg = {
        .sample_rate = (uint32_t)rate,
        .channel = ESP_AUDIO_MONO,
        .frame_duration = (esp_opus_dec_frame_duration_t)(
            frame_ms == 60 ? ESP_OPUS_DEC_FRAME_DURATION_60_MS :
            frame_ms == 20 ? ESP_OPUS_DEC_FRAME_DURATION_20_MS :
            frame_ms == 40 ? ESP_OPUS_DEC_FRAME_DURATION_40_MS :
            frame_ms == 80 ? ESP_OPUS_DEC_FRAME_DURATION_80_MS :
            frame_ms == 100 ? ESP_OPUS_DEC_FRAME_DURATION_100_MS :
            frame_ms == 120 ? ESP_OPUS_DEC_FRAME_DURATION_120_MS :
            frame_ms == 10 ? ESP_OPUS_DEC_FRAME_DURATION_10_MS :
            frame_ms == 5 ? ESP_OPUS_DEC_FRAME_DURATION_5_MS :
            ESP_OPUS_DEC_FRAME_DURATION_60_MS),
        .self_delimited = false,
    };
    if (s_dec) esp_opus_dec_close(s_dec);
    if (esp_opus_dec_open(&cfg, sizeof(cfg), &s_dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "opus dec open failed (%d Hz)", rate);
        s_dec = NULL;
        return false;
    }
    s_dec_rate = rate;
    if (s_resam) { esp_ae_rate_cvt_close(s_resam); s_resam = NULL; }
    if (rate != MIC_RATE) {
        esp_ae_rate_cvt_cfg_t rc = {
            .src_rate = (uint32_t)rate, .dest_rate = (uint32_t)MIC_RATE,
            .channel = 1, .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2,
            .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
        };
        if (esp_ae_rate_cvt_open(&rc, &s_resam) != ESP_AE_ERR_OK) {
            ESP_LOGE(TAG, "rate cvt open failed %d->%d", rate, MIC_RATE);
            s_resam = NULL;
        }
    }
    return true;
}

/* ---- WS ---- */

static void ws_send_json(const char *json)
{
    if (!s_ws || !s_channel_open) return;
    esp_websocket_client_send_text(s_ws, json, (int)strlen(json), pdMS_TO_TICKS(2000));
}

static void ws_send_binary(const uint8_t *data, size_t len)
{
    if (!s_ws || !s_channel_open) return;
    esp_websocket_client_send_bin(s_ws, (const char *)data, (int)len, pdMS_TO_TICKS(2000));
}

static void send_listen_state(const char *state, const char *mode)
{
    ESP_LOGI(TAG, "listen %s", state);
    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    if (s_session_id[0]) cJSON_AddStringToObject(m, "session_id", s_session_id);
    cJSON_AddStringToObject(m, "type", "listen");
    cJSON_AddStringToObject(m, "state", state);
    if (mode) cJSON_AddStringToObject(m, "mode", mode);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (s) { ws_send_json(s); cJSON_free(s); }
}

static void send_abort(const char *reason)
{
    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    if (s_session_id[0]) cJSON_AddStringToObject(m, "session_id", s_session_id);
    cJSON_AddStringToObject(m, "type", "abort");
    if (reason) cJSON_AddStringToObject(m, "reason", reason);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (s) { ws_send_json(s); cJSON_free(s); }
}

static void send_hello(void)
{
    char mac[24], uuid[40];
    mac_string(mac, sizeof(mac));
    mac_string(uuid, sizeof(uuid));
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "type", "hello");
    cJSON_AddNumberToObject(m, "version", s_ws_ver);
    cJSON_AddStringToObject(m, "transport", "websocket");
    cJSON *feat = cJSON_CreateObject();
    cJSON_AddBoolToObject(feat, "mcp", true);   /* 必须 true：服务器要完成 MCP 握手才进语音流程 */
    cJSON_AddBoolToObject(feat, "aec", false);
    cJSON_AddItemToObject(m, "features", feat);
    cJSON *ap = cJSON_CreateObject();
    cJSON_AddStringToObject(ap, "format", "opus");
    cJSON_AddNumberToObject(ap, "sample_rate", MIC_RATE);
    cJSON_AddNumberToObject(ap, "channels", 1);
    cJSON_AddNumberToObject(ap, "frame_duration", FRAME_MS);
    cJSON_AddItemToObject(m, "audio_params", ap);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (!s) return;
    int sent = esp_websocket_client_send_text(s_ws, s, (int)strlen(s), pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "hello send → %d", sent);
    cJSON_free(s);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)event_data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "ws connected");
        s_hello_done = false;
        send_hello();
        break;
    case WEBSOCKET_EVENT_DATA: {
        if (d->op_code != 0x1 && d->op_code != 0x2) break;
        if (d->data_len <= 0 || !d->data_ptr) break;
        if (d->payload_len != d->data_len) break;   /* 分片帧丢弃（单帧 ≤16KB 内） */
        payload_t *p = malloc(sizeof(payload_t));
        if (!p) break;
        p->binary = (d->op_code == 0x2);
        p->len = (size_t)d->data_len;
        p->data = malloc(p->len);
        if (!p->data) { free(p); break; }
        memcpy(p->data, d->data_ptr, p->len);
        if (xQueueSend(s_incoming, &p, 0) != pdTRUE) { free(p->data); free(p); }
        break;
    }
    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "ws disconnected");
        s_channel_open = false;
        s_hello_done = false;
        /* s_mcp_ready 不再参与门控 */
        s_session_id[0] = 0;
        if (s_state == MUSE_HATCH_REACHABLE) xz_report(MUSE_HATCH_OFFLINE, "ws closed");
        break;
    case WEBSOCKET_EVENT_ERROR:
        s_channel_open = false;
        s_hello_done = false;
        break;
    default:
        break;
    }
}

static bool ws_start(void)
{
    if (s_ws) esp_websocket_client_destroy(s_ws);
    esp_websocket_client_config_t cfg = {
        .uri = s_ws_url,
        .buffer_size = 4096,
        .task_stack = 6144,
        .reconnect_timeout_ms = 5000,
        .network_timeout_ms = 15000,
        .cert_pem = XZ_CA_PEM,
    };
    static char headers[320];   /* esp_websocket 保存的是指针，必须持久化 */
    char mac[24], uuid[40];
    mac_string(mac, sizeof(mac));
    mac_string(uuid, sizeof(uuid));
    snprintf(headers, sizeof(headers),
             "Authorization: Bearer %s\r\nDevice-Id: %s\r\nClient-Id: %s\r\nProtocol-Version: %d\r\n",
             s_ws_token, mac, uuid, s_ws_ver);
    cfg.headers = headers;
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) { ESP_LOGE(TAG, "ws init failed"); return false; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (esp_websocket_client_start(s_ws) != ESP_OK) {
        ESP_LOGE(TAG, "ws start failed");
        return false;
    }
    return true;
}

static void ws_stop(void)
{
    if (s_ws) { esp_websocket_client_stop(s_ws); esp_websocket_client_destroy(s_ws); s_ws = NULL; }
    s_channel_open = false;
    s_hello_done = false;
    /* s_mcp_ready 不再参与门控 */
    s_session_id[0] = 0;
}

/* ---- 下行处理 ---- */

/* MCP：服务器建链后要求 initialize / tools/list，答完才进入语音流程。
 * 只暴露语音相关的最小工具（音量），其余按 JSON-RPC 规范回空结果。 */
/* ---- 图片下发（MCP self.screen.preview_image）---- */
/* AI 生图后服务器通过 MCP 让设备显示一张图：参数 {"url": "https://..."}。
 * 先把图片下载下来并识别格式/尺寸；解码与显示在后续阶段接入。 */
static uint8_t *s_img_buf;
static size_t s_img_len;
static int s_img_w, s_img_h;
static char s_img_fmt[8];

static void img_free(void)
{
    if (s_img_buf) { heap_caps_free(s_img_buf); s_img_buf = NULL; }
    s_img_len = 0; s_img_w = s_img_h = 0; s_img_fmt[0] = 0;
}

/* 从 PNG IHDR 或 JPEG SOF 读出尺寸 */
static void img_probe(void)
{
    const uint8_t *d = s_img_buf;
    size_t n = s_img_len;
    s_img_w = s_img_h = 0;
    s_img_fmt[0] = 0;
    if (n >= 24 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
        strcpy(s_img_fmt, "png");
        s_img_w = (d[16] << 24) | (d[17] << 16) | (d[18] << 8) | d[19];
        s_img_h = (d[20] << 24) | (d[21] << 16) | (d[22] << 8) | d[23];
        return;
    }
    if (n >= 4 && d[0] == 0xFF && d[1] == 0xD8) {
        strcpy(s_img_fmt, "jpeg");
        /* 扫 SOF0/SOF1/SOF2 段取宽高 */
        size_t i = 2;
        while (i + 9 < n) {
            if (d[i] != 0xFF) { i++; continue; }
            uint8_t m = d[i + 1];
            if (m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            size_t seg = ((size_t)d[i + 2] << 8) | d[i + 3];
            if (seg < 2) break;
            if ((m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7) ||
                (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF)) {
                s_img_h = (d[i + 5] << 8) | d[i + 6];
                s_img_w = (d[i + 7] << 8) | d[i + 8];
                return;
            }
            i += 2 + seg;
        }
        return;
    }
    strcpy(s_img_fmt, "unknown");
}

/* 下载整张图到 PSRAM。返回 true 表示拿到数据。 */
static bool img_fetch(const char *url)
{
    img_free();
    ESP_LOGI(TAG, "img: GET %.100s", url);
    /* 图片与 OTA 同域（47-109-102-210.sslip.io:28443），复用内嵌的证书链 */
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .cert_pem = XZ_CA_PEM,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { ESP_LOGW(TAG, "img: init failed"); return false; }

    bool ok = false;
    uint8_t *buf = NULL;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        int clen = esp_http_client_fetch_headers(c);
        size_t cap = (clen > 0 && clen < (2 * 1024 * 1024)) ? (size_t)clen + 4096 : (256 * 1024);
        int status = esp_http_client_get_status_code(c);
        if (status == 200) {
            buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            size_t got = 0;
            while (buf) {
                if (got + 4096 > cap) {
                    /* 超出预估：翻倍，最多 4 MB */
                    size_t ncap = cap * 2;
                    if (ncap > 4 * 1024 * 1024) break;
                    uint8_t *nb = heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (!nb) break;
                    buf = nb; cap = ncap;
                }
                int r = esp_http_client_read(c, (char *)buf + got, 4096);
                if (r > 0) { got += (size_t)r; continue; }
                if (r == 0) break;
                break;
            }
            if (got > 32) {
                s_img_buf = buf; s_img_len = got;
                buf = NULL;
                ok = true;
            }
        } else {
            ESP_LOGW(TAG, "img: http status %d", status);
        }
    } else {
        ESP_LOGW(TAG, "img: open failed");
    }
    if (buf) heap_caps_free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    ESP_LOGI(TAG, "img: done ok=%d len=%u", (int)ok, (unsigned)s_img_len);
    if (ok) img_probe();
    return ok;
}

static void mcp_reply(const cJSON *id, cJSON *result);

/* PNG/JPEG 解码为 RGB565。透明像素与白底合成（屏幕上是白卡片）。 */
static uint16_t *img_decode_rgb565(const uint8_t *data, size_t len, int *ow, int *oh)
{
    *ow = *oh = 0;
    if (strcmp(s_img_fmt, "png") != 0) {
        ESP_LOGW(TAG, "unsupported image format: %s", s_img_fmt);
        return NULL;
    }

    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len)) {
        ESP_LOGW(TAG, "png read: %s", img.message);
        return NULL;
    }
    img.format = PNG_FORMAT_RGBA;
    size_t sz = PNG_IMAGE_SIZE(img);
    uint8_t *rgba = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rgba) {
        png_image_free(&img);
        ESP_LOGW(TAG, "png: no psram for %u B", (unsigned)sz);
        return NULL;
    }
    if (!png_image_finish_read(&img, NULL, rgba, 0, NULL)) {
        ESP_LOGW(TAG, "png decode: %s", img.message);
        heap_caps_free(rgba);
        png_image_free(&img);
        return NULL;
    }
    int w = (int)img.width, h = (int)img.height;
    png_image_free(&img);
    size_t npx = (size_t)w * h;

    uint16_t *out = heap_caps_malloc(npx * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) {
        heap_caps_free(rgba);
        return NULL;
    }
    /* RGBA -> RGB565，透明部分与白底合成（屏幕上是一张白卡片） */
    for (size_t i = 0; i < npx; i++) {
        uint32_t r = rgba[i * 4 + 0], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2], a = rgba[i * 4 + 3];
        if (a != 255) {
            r = (r * a + 255u * (255u - a)) / 255u;
            g = (g * a + 255u * (255u - a)) / 255u;
            b = (b * a + 255u * (255u - a)) / 255u;
        }
        out[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    heap_caps_free(rgba);
    *ow = w; *oh = h;
    return out;
}

static void mcp_tool_result_text(const cJSON *id, bool is_err, const char *text)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *content = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text);
    cJSON_AddItemToArray(content, item);
    cJSON_AddItemToObject(r, "content", content);
    cJSON_AddBoolToObject(r, "isError", is_err);
    mcp_reply(id, r);
}
static void mcp_reply(const cJSON *id, cJSON *result)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) { if (result) cJSON_Delete(result); return; }
    cJSON_AddStringToObject(root, "type", "mcp");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "jsonrpc", "2.0");
    if (id) cJSON_AddItemToObject(p, "id", cJSON_Duplicate(id, true));
    if (result) cJSON_AddItemToObject(p, "result", result);
    cJSON_AddItemToObject(root, "payload", p);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s) { ws_send_json(s); cJSON_free(s); }
}

static void mcp_error(const cJSON *id, int code, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "type", "mcp");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "jsonrpc", "2.0");
    if (id) cJSON_AddItemToObject(p, "id", cJSON_Duplicate(id, true));
    cJSON *err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", msg);
    cJSON_AddItemToObject(p, "error", err);
    cJSON_AddItemToObject(root, "payload", p);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s) { ws_send_json(s); cJSON_free(s); }
}

static void handle_mcp(cJSON *payload)
{
    if (!cJSON_IsObject(payload)) return;
    cJSON *id = cJSON_GetObjectItem(payload, "id");
    cJSON *method = cJSON_GetObjectItem(payload, "method");
    if (!cJSON_IsString(method)) return;
    const char *m = method->valuestring;
    ESP_LOGI(TAG, "mcp <- %s", m);

    if (!strcmp(m, "initialize")) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "protocolVersion", "2024-11-05");
        cJSON *caps = cJSON_CreateObject();
        cJSON *tools = cJSON_CreateObject();
        cJSON_AddBoolToObject(tools, "listChanged", false);
        cJSON_AddItemToObject(caps, "tools", tools);
        cJSON_AddItemToObject(r, "capabilities", caps);
        cJSON *info = cJSON_CreateObject();
        cJSON_AddStringToObject(info, "name", "muse-gadget");
        cJSON_AddStringToObject(info, "version", "1.0.0");
        cJSON_AddItemToObject(r, "serverInfo", info);
        mcp_reply(id, r);
        return;
    }

    if (!strcmp(m, "tools/list")) {
        cJSON *r = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", "self.audio_speaker.set_volume");
        cJSON_AddStringToObject(t, "description", "Set the speaker volume, 0 to 100");
        cJSON *schema = cJSON_CreateObject();
        cJSON_AddStringToObject(schema, "type", "object");
        cJSON *props = cJSON_CreateObject();
        cJSON *vol = cJSON_CreateObject();
        cJSON_AddStringToObject(vol, "type", "number");
        cJSON_AddStringToObject(vol, "description", "Volume from 0 to 100");
        cJSON_AddItemToObject(props, "volume", vol);
        cJSON_AddItemToObject(schema, "properties", props);
        cJSON *req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString("volume"));
        cJSON_AddItemToObject(schema, "required", req);
        cJSON_AddItemToObject(t, "inputSchema", schema);
        cJSON_AddItemToArray(arr, t);

        /* 让 AI 能把生成的图片发到屏幕上显示 */
        cJSON *t2 = cJSON_CreateObject();
        cJSON_AddStringToObject(t2, "name", "self.screen.preview_image");
        cJSON_AddStringToObject(t2, "description", "Preview an image on the screen");
        cJSON *s2 = cJSON_CreateObject();
        cJSON_AddStringToObject(s2, "type", "object");
        cJSON *p2 = cJSON_CreateObject();
        cJSON *u2 = cJSON_CreateObject();
        cJSON_AddStringToObject(u2, "type", "string");
        cJSON_AddStringToObject(u2, "description", "Image URL");
        cJSON_AddItemToObject(p2, "url", u2);
        cJSON_AddItemToObject(s2, "properties", p2);
        cJSON *req2 = cJSON_CreateArray();
        cJSON_AddItemToArray(req2, cJSON_CreateString("url"));
        cJSON_AddItemToObject(s2, "required", req2);
        cJSON_AddItemToObject(t2, "inputSchema", s2);
        cJSON_AddItemToArray(arr, t2);

        cJSON_AddItemToObject(r, "tools", arr);
        mcp_reply(id, r);
        s_mcp_ready = true;   /* 握手完成：此后服务器才处理音频 */
        ESP_LOGI(TAG, "mcp ready");
        return;
    }

    if (!strcmp(m, "tools/call")) {
        cJSON *params = cJSON_GetObjectItem(payload, "params");
        cJSON *name = params ? cJSON_GetObjectItem(params, "name") : NULL;
        cJSON *args = params ? cJSON_GetObjectItem(params, "arguments") : NULL;
        if (cJSON_IsString(name) && !strcmp(name->valuestring, "self.audio_speaker.set_volume")) {
            cJSON *v = args ? cJSON_GetObjectItem(args, "volume") : NULL;
            if (cJSON_IsNumber(v)) {
                int vol = (int)v->valuedouble;
                if (vol < 0) vol = 0;
                if (vol > 100) vol = 100;
                muse_audio_set_volume(vol);
                ESP_LOGI(TAG, "volume -> %d", vol);
            }
            cJSON *r = cJSON_CreateObject();
            cJSON *content = cJSON_CreateArray();
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", "text");
            cJSON_AddStringToObject(item, "text", "ok");
            cJSON_AddItemToArray(content, item);
            cJSON_AddItemToObject(r, "content", content);
            cJSON_AddBoolToObject(r, "isError", false);
            mcp_reply(id, r);
            return;
        }
        if (cJSON_IsString(name) && !strcmp(name->valuestring, "self.screen.preview_image")) {
            cJSON *u = args ? cJSON_GetObjectItem(args, "url") : NULL;
            if (!cJSON_IsString(u)) {
                mcp_tool_result_text(id, true, "missing url");
                return;
            }
            ESP_LOGI(TAG, "preview_image: %s", u->valuestring);
            if (img_fetch(u->valuestring)) {
                ESP_LOGI(TAG, "image fetched: %u B, %s %dx%d",
                         (unsigned)s_img_len, s_img_fmt, s_img_w, s_img_h);
                int iw = 0, ih = 0;
                uint16_t *px = img_decode_rgb565(s_img_buf, s_img_len, &iw, &ih);
                if (px) {
#if CONFIG_MUSE_LATEST_REPLY
                    /* 放到「最新回复」页，不覆盖主形象；左滑可见 */
                    muse_latest_reply_set_image(px, iw, ih);
                    ESP_LOGI(TAG, "image -> latest reply: %dx%d rgb565", iw, ih);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "image %dx%d shown on the latest-reply page",
                             iw, ih);
                    mcp_tool_result_text(id, false, msg);
#else
                    heap_caps_free(px);
                    mcp_tool_result_text(id, true, "image decoded but no display page");
#endif
                } else {
                    mcp_tool_result_text(id, true, "image decode failed");
                }
            } else {
                mcp_tool_result_text(id, true, "failed to fetch image");
            }
            return;
        }
        mcp_error(id, -32601, "method not found");
        return;
    }

    /* notifications/initialized、ping 等：有 id 就回空 result */
    if (id) mcp_reply(id, cJSON_CreateObject());
}


static void handle_text_json(cJSON *root)
{
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        ESP_LOGW(TAG, "frame without type");
        return;
    }
    if (strcmp(type->valuestring, "hello") != 0 && strcmp(type->valuestring, "mcp") != 0) {
        char *dump = cJSON_PrintUnformatted(root);
        ESP_LOGI(TAG, "down: %.280s", dump ? dump : "(null)");
        if (dump) cJSON_free(dump);
    }

    /* MCP 握手在 hello 之后立刻来，且不受 s_hello_done 门限约束 */
    if (!strcmp(type->valuestring, "mcp")) {
        handle_mcp(cJSON_GetObjectItem(root, "payload"));
        return;
    }

    if (!strcmp(type->valuestring, "hello")) {
        cJSON *sid = cJSON_GetObjectItem(root, "session_id");
        if (cJSON_IsString(sid)) strlcpy(s_session_id, sid->valuestring, sizeof(s_session_id));
        cJSON *ap = cJSON_GetObjectItem(root, "audio_params");
        if (cJSON_IsObject(ap)) {
            cJSON *r = cJSON_GetObjectItem(ap, "sample_rate");
            cJSON *f = cJSON_GetObjectItem(ap, "frame_duration");
            if (cJSON_IsNumber(r)) s_srv_rate = (int)r->valuedouble;
            if (cJSON_IsNumber(f)) s_srv_frame_ms = (int)f->valuedouble;
        }
        if (s_srv_rate != 8000 && s_srv_rate != 12000 && s_srv_rate != 16000 &&
            s_srv_rate != 24000 && s_srv_rate != 48000) s_srv_rate = 16000;
        ESP_LOGI(TAG, "server hello: session=%s rate=%d frame=%dms",
                 s_session_id, s_srv_rate, s_srv_frame_ms);
        s_hello_done = true;
        s_channel_open = true;
        s_connected_ms = esp_timer_get_time() / 1000;
        /* 按服务端 hello 的实际参数重建下行解码器（这一行曾被误删，导致音频帧全被丢弃） */
        opus_dec_open(s_srv_rate, s_srv_frame_ms);
        ESP_LOGI(TAG, "decoder ready: %d Hz / %d ms (dec=%p)", s_srv_rate, s_srv_frame_ms, s_dec);
        xz_report(MUSE_HATCH_REACHABLE, "xiaoyun");
        muse_hatch_report_vm(s_session_id);
        return;
    }
    if (!s_hello_done) return;

    if (!strcmp(type->valuestring, "stt")) {
        cJSON *t = cJSON_GetObjectItem(root, "text");
        state_event(MUSE_HATCH_EV_HEARD, cJSON_IsString(t) ? t->valuestring : "");
        return;
    }
    if (!strcmp(type->valuestring, "tts")) {
        cJSON *st = cJSON_GetObjectItem(root, "state");
        if (!cJSON_IsString(st)) return;
        if (!strcmp(st->valuestring, "start")) {
            if (s_reply) { s_reply[0] = 0; s_reply_len = 0; }
            s_reply_frames = 0;
            atomic_store(&s_reply_wait, true);
        } else if (!strcmp(st->valuestring, "sentence_start")) {
            cJSON *t = cJSON_GetObjectItem(root, "text");
            if (s_reply && cJSON_IsString(t)) {
                size_t tl = strlen(t->valuestring);
                if (s_reply_len + tl < REPLY_TEXT_MAX) {
                    memcpy(s_reply + s_reply_len, t->valuestring, tl);
                    s_reply_len += tl;
                    s_reply[s_reply_len] = 0;
                }
            }
            state_event(MUSE_HATCH_EV_REPLY, cJSON_IsString(t) ? t->valuestring : "");
            ESP_LOGI(TAG, "sentence: %u B \"%.60s\" (total %u)",
                     cJSON_IsString(t) ? (unsigned)strlen(t->valuestring) : 0u,
                     cJSON_IsString(t) ? t->valuestring : "", (unsigned)s_reply_len);
            /* 注意：不要在这里调 muse_review_store_complete()。
             * 它内部 xSemaphoreTake(s_lock, portMAX_DELAY) 无超时，若 UI 的
             * latest-reply 页正持锁，会话任务会被永久阻塞，表现为卡在
             * waiting for Muse。只在回合结束（tts stop）存一次。 */
        } else if (!strcmp(st->valuestring, "stop")) {
            /* 回合完成：把整段回复交给 latest-reply 页（左滑回看） */
            if (s_reply && s_reply_len) {
                muse_review_store_complete(s_review_turn, s_reply, false);
                ESP_LOGI(TAG, "review stored: %u bytes", (unsigned)s_reply_len);
            }
            state_event(MUSE_HATCH_EV_DONE, "");
        }
        return;
    }
    if (!strcmp(type->valuestring, "llm")) {
        cJSON *e = cJSON_GetObjectItem(root, "emotion");
        if (!cJSON_IsString(e)) return;
        const char *em = e->valuestring;
        if (strstr(em, "happy") || strstr(em, "laughing") || strstr(em, "funny")) {
            muse_state_set_mode(MUSE_MODE_IDLE);
            muse_state_make_happy();
        } else if (strstr(em, "sad") || strstr(em, "angry") || strstr(em, "error")) {
            muse_state_set_mode(MUSE_MODE_ERROR);
        } else if (strstr(em, "thinking") || strstr(em, "confused")) {
            muse_state_set_mode(MUSE_MODE_THINKING);
        } else {
            muse_state_set_mode(MUSE_MODE_SPEAKING);
        }
        return;
    }
    if (!strcmp(type->valuestring, "system")) {
        cJSON *c = cJSON_GetObjectItem(root, "command");
        if (cJSON_IsString(c) && !strcmp(c->valuestring, "reboot")) {
            esp_restart();
        }
        return;
    }
}

static void handle_binary(const uint8_t *data, size_t len)
{
    static uint32_t bin_count;
    bin_count++;
    if (!s_dec || !s_reply) {
        if (bin_count <= 3) {
            ESP_LOGW(TAG, "bin frame %u dropped: dec=%p reply=%p",
                     (unsigned)bin_count, s_dec, s_reply);
        }
        return;
    }
    esp_audio_dec_in_raw_t raw = {
        .buffer = (uint8_t *)data,
        .len = (uint32_t)len,
        .consumed = 0,
        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
    };
    static int16_t pcm[8192];
    esp_audio_dec_out_frame_t out = {
        .buffer = (uint8_t *)pcm,
        .len = (uint32_t)sizeof(pcm),
        .decoded_size = 0,
    };
    esp_audio_dec_info_t info = {0};
    esp_audio_err_t dr = esp_opus_dec_decode(s_dec, &raw, &out, &info);
    if (dr != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "opus dec failed: %d (in %u B)", (int)dr, (unsigned)len);
        return;
    }
    size_t frames = out.decoded_size / sizeof(int16_t);
    const int16_t *src = pcm;
    size_t out_frames = frames;

    static int16_t resam_buf[8192];
    if (s_resam && frames) {
        uint32_t want = sizeof(resam_buf) / sizeof(int16_t);
        uint32_t got = want;
        if (esp_ae_rate_cvt_process(s_resam, (esp_ae_sample_t)pcm, frames,
                                    (esp_ae_sample_t)resam_buf, &got) == ESP_AE_ERR_OK) {
            src = resam_buf;
            out_frames = got;
        }
    }
    if (out_frames) {
        size_t wrote = xStreamBufferSend(s_out, src, out_frames * sizeof(int16_t), 0);
        s_reply_frames += (uint32_t)out_frames;
        if (bin_count <= 3 || (bin_count % 40) == 0) {
            ESP_LOGI(TAG, "tts audio #%u: %u in, wrote %u B into s_out (space=%u), total %u",
                     (unsigned)bin_count, (unsigned)out_frames, (unsigned)wrote,
                     (unsigned)xStreamBufferSpacesAvailable(s_out), (unsigned)s_reply_frames);
        }
    } else if (bin_count <= 3) {
        ESP_LOGW(TAG, "tts audio #%u: decoded 0 frames (in %u B)",
                 (unsigned)bin_count, (unsigned)len);
    }
}

/* ---- 会话任务 ---- */

/* 上行泵：把 s_in 里的 PCM 攒成 60ms 帧 → opus → WS。
 * 由循环与 CMD_BEGIN/CMD_END 调用，保证命令与音频在同一轮到达时也能编码。 */
static void uplink_pump(void)
{
    if (!s_in || !s_enc || !s_enc_frame_samples) return;
    for (;;) {
        while (s_enc_acc_n < (size_t)s_enc_frame_samples) {
            size_t got = xStreamBufferReceive(s_in, s_enc_acc + s_enc_acc_n,
                                              (s_enc_frame_samples - s_enc_acc_n) * sizeof(int16_t), 0);
            if (!got) break;
            s_enc_acc_n += got / sizeof(int16_t);
        }
        if (s_enc_acc_n < (size_t)s_enc_frame_samples) return;   /* 不足一帧，等下次 */
        esp_audio_enc_in_frame_t in = {
            .buffer = (uint8_t *)s_enc_acc,
            .len = (uint32_t)(s_enc_frame_samples * sizeof(int16_t)),
        };
        esp_audio_enc_out_frame_t out = {
            .buffer = s_opus_out,
            .len = (uint32_t)sizeof(s_opus_out),
            .encoded_bytes = 0,
        };
        if (esp_opus_enc_process(s_enc, &in, &out) == ESP_AUDIO_ERR_OK && out.encoded_bytes) {
            ws_send_binary(s_opus_out, out.encoded_bytes);
            s_uplink_frames++;
        }
        s_enc_acc_n = 0;
    }
}

/* 回合结束时把不足一帧的尾巴补零编出去，别丢最后几十毫秒。 */
static void uplink_flush_tail(void)
{
    if (!s_enc || !s_enc_frame_samples || s_enc_acc_n == 0) return;
    memset(s_enc_acc + s_enc_acc_n, 0, (s_enc_frame_samples - s_enc_acc_n) * sizeof(int16_t));
    esp_audio_enc_in_frame_t in = {
        .buffer = (uint8_t *)s_enc_acc,
        .len = (uint32_t)(s_enc_frame_samples * sizeof(int16_t)),
    };
    esp_audio_enc_out_frame_t out = {
        .buffer = s_opus_out,
        .len = (uint32_t)sizeof(s_opus_out),
        .encoded_bytes = 0,
    };
    if (esp_opus_enc_process(s_enc, &in, &out) == ESP_AUDIO_ERR_OK && out.encoded_bytes) {
        ws_send_binary(s_opus_out, out.encoded_bytes);
        s_uplink_frames++;
    }
    s_enc_acc_n = 0;
}

static void session_task(void *arg)
{
    load_creds();
    int64_t last_fail_ms = 0;

    for (;;) {
        bool wifi = wifi_is_up();
        int64_t now = esp_timer_get_time() / 1000;

        /* token 轮换：xiaoyun 每次 OTA 都换发新 token，旧 token 作废。
         * 每次（重）连前强制刷新；hello 超时同样触发刷新。 */
        if (wifi && !s_ota_running && (now - s_last_ota_ms > (s_last_ota_ms ? 20000 : 3000))) {
            s_last_ota_ms = now;
            s_ota_running = true;
            bool need = !s_creds_ready || !s_ws || !s_hello_done;
            if (need) {
                if (s_ws) { ws_stop(); }
                xz_report(MUSE_HATCH_TESTING, "ota");
                bool got = xz_ota_check();
                if (got) {
                    xz_report(MUSE_HATCH_UNTESTED, "creds ready");
                } else {
                    last_fail_ms = now;
                    xz_report(MUSE_HATCH_UNREACHABLE, "bind pending");
                }
            }
            s_ota_running = false;
        }

        /* 凭据就绪 + WiFi：维持连接 */
        if (wifi && s_creds_ready && !s_ws && !s_ota_running) {
            xz_report(MUSE_HATCH_TESTING, "connecting");
            if (!ws_start()) last_fail_ms = now;
        }

        /* hello 超时：WS 连上但 10s 没等到服务端 hello → 断开，下轮刷新 token 重连 */
        if (s_ws && s_channel_open && !s_hello_done) {
            if (!s_hello_deadline_ms) s_hello_deadline_ms = now + 10000;
            if (now > s_hello_deadline_ms) {
                ESP_LOGW(TAG, "server hello timeout, refreshing token");
                s_hello_deadline_ms = 0;
                ws_stop();
                s_last_ota_ms = 0;
            }
        } else if (s_hello_done) {
            s_hello_deadline_ms = 0;
        }

        /* 处理下行 */
        payload_t *p = NULL;
        while (xQueueReceive(s_incoming, &p, 0) == pdTRUE) {
            if (p) {
                if (p->binary) handle_binary(p->data, p->len);
                else {
                    cJSON *root = cJSON_Parse((const char *)p->data);
                    if (root) { handle_text_json(root); cJSON_Delete(root); }
                    else { ESP_LOGW(TAG, "non-JSON text frame (%d B): %.120s",
                                     (int)p->len, (const char *)p->data); }
                }
                free(p->data);
                free(p);
            }
        }

        /* 上行泵：监听中就持续把 s_in 编码上送 */
        if (s_channel_open && s_hello_done && atomic_load(&s_turn_live) && atomic_load(&s_listen_sent)) {
            uplink_pump();
        }

        /* 被推迟的回合：MCP 就绪（或超时兜底）就补发 listen start */
        /* 命令处理 */
        cmd_t cmd;
        while (xQueueReceive(s_cmds, &cmd, 0) == pdTRUE) {
            switch (cmd.type) {
            case CMD_BEGIN:
                atomic_store(&s_listen_sent, false);
                if (ensure_connected()) {
                    send_listen_state("start", "manual");
                    atomic_store(&s_listen_sent, true);
                    atomic_store(&s_turn_live, true);
                    ESP_LOGI(TAG, "turn BEGIN ok (channel=%d hello=%d), backlog=%d",
                             s_channel_open, s_hello_done,
                             s_in ? (int)xStreamBufferBytesAvailable(s_in) : -1);
                    /* 语音任务常常已经把整段录音写进 s_in（feed_rest 同步跑完），
                     * 这里立刻送一程，别等到下一轮循环。 */
                    uplink_pump();
                } else {
                    state_event(MUSE_HATCH_EV_ERROR, "not connected");
                }
                break;
            case CMD_END:
                /* 若回合被推迟、start 还没发出去，END 先到：补发 start 再 stop，
                 * 否则服务器既没 start 也没 stop，这一轮永远不会有回复。 */
                if (s_begin_deferred) {
                    s_begin_deferred = false;
                    if (s_channel_open && s_hello_done) {
                        ESP_LOGW(TAG, "turn END with deferred BEGIN, sending start+stop");
                        send_listen_state("start", "manual");
                        atomic_store(&s_listen_sent, true);
                        atomic_store(&s_turn_live, true);
                    }
                }
                /* feed_rest 已把整段录音写进 s_in：这里排空并补尾巴，再发 stop */
                if (s_in) { uplink_pump(); }
                uplink_flush_tail();
                ESP_LOGI(TAG, "turn END: %u opus frames (%.1fs audio), backlog=%d",
                         s_uplink_frames, (double)s_uplink_frames * FRAME_MS / 1000.0,
                         s_in ? (int)xStreamBufferBytesAvailable(s_in) : -1);
                if (s_channel_open && atomic_load(&s_listen_sent)) {
                    send_listen_state("stop", NULL);
                }
                atomic_store(&s_turn_live, false);
                atomic_store(&s_listen_sent, false);
                atomic_store(&s_reply_wait, true);
                break;
            case CMD_CANCEL:
                s_begin_deferred = false;   /* 取消时丢弃待开始的回合 */
                atomic_store(&s_turn_live, false);
                atomic_store(&s_listen_sent, false);
                atomic_store(&s_reply_wait, false);
                if (s_channel_open) send_abort("interrupted");
                if (s_reply) { s_reply[0] = 0; s_reply_len = 0; }
                s_reply_frames = 0;
                xStreamBufferReset(s_in);
                xStreamBufferReset(s_out);
                break;
            case CMD_TEXT:
                if (ensure_connected()) {
                    cJSON *m = cJSON_CreateObject();
                    if (m) {
                        if (s_session_id[0]) cJSON_AddStringToObject(m, "session_id", s_session_id);
                        cJSON_AddStringToObject(m, "type", "listen");
                        cJSON_AddStringToObject(m, "state", "detect");
                        cJSON_AddStringToObject(m, "text", cmd.text);
                        char *s = cJSON_PrintUnformatted(m);
                        cJSON_Delete(m);
                        if (s) { ws_send_json(s); cJSON_free(s); }
                    }
                } else {
                    muse_hatch_console("error", "not connected", NULL);
                }
                break;
            case CMD_CONNECT:
                break;   /* 主循环自会重连 */
            case CMD_FORGET:
                xz_nvs_erase_all();
                load_creds();
                ws_stop();
                xz_report(MUSE_HATCH_NOT_SET, "forgot");
                break;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static bool ensure_connected(void)
{
    /* 会话过期：xiaoyun 会在长时间空闲后作废旧会话（token 每次都轮换）。
     * 症状：listen start/stop 与音频都发出去了，服务器却一条下行都不回。
     * 所以回合开始前，连接空闲超过 SESSION_MAX_IDLE_MS 就同步刷新 token 并重连。 */
    #define SESSION_MAX_IDLE_MS 45000
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_ws && s_channel_open && s_connected_ms &&
        (now_ms - s_connected_ms) > SESSION_MAX_IDLE_MS) {
        ESP_LOGW(TAG, "session idle %d s, refreshing before turn",
                 (int)((now_ms - s_connected_ms) / 1000));
        ws_stop();
        s_hello_deadline_ms = 0;
        if (wifi_is_up()) {
            if (!xz_ota_check()) {
                ESP_LOGW(TAG, "token refresh failed; retry with saved creds");
            }
            load_creds();
        }
    }
    if (s_ws && s_channel_open) return s_hello_done;
    if (!s_creds_ready || !wifi_is_up()) return false;
    if (!s_ws) ws_start();
    int64_t deadline = esp_timer_get_time() / 1000 + 6000;
    while (esp_timer_get_time() / 1000 < deadline) {
        if (s_channel_open && s_hello_done) return true;
        payload_t *p = NULL;
        while (xQueueReceive(s_incoming, &p, 0) == pdTRUE) {
            if (p) {
                if (!p->binary) {
                    cJSON *root = cJSON_Parse((const char *)p->data);
                    if (root) { handle_text_json(root); cJSON_Delete(root); }
                }
                free(p->data);
                free(p);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return s_channel_open && s_hello_done;
}

/* ---- muse_chat.h 实现（状态壳 muse_chat.c 已有的不在本文件）---- */

void muse_hatch_start(void)
{
    if (s_started) return;
    s_started = true;
    s_cmds = xQueueCreate(CMD_QUEUE_LEN, sizeof(cmd_t));
    s_events = xQueueCreate(EV_QUEUE_LEN, sizeof(ev_t));
    s_incoming = xQueueCreate(INCOMING_QUEUE_LEN, sizeof(payload_t *));
    /* 大缓冲必须用 WithCaps 放 PSRAM：xStreamBufferCreate 只走内部 RAM（58KB 装不下 256KB） */
    s_in = xStreamBufferCreateWithCaps(S_IN_FRAMES * sizeof(int16_t) + 1, 1, MALLOC_CAP_SPIRAM);
    s_out = xStreamBufferCreateWithCaps(S_OUT_FRAMES * sizeof(int16_t) + 1, 1, MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "start: cmds=%p in=%p out=%p reply=%p", s_cmds, s_in, s_out, s_reply);
    s_reply = heap_caps_malloc(REPLY_TEXT_MAX + 1, MALLOC_CAP_SPIRAM);
    if (s_reply) s_reply[0] = 0;
    atomic_init(&s_gen, 1);
    atomic_store(&s_turn_live, false);
    atomic_store(&s_listen_sent, false);
    atomic_store(&s_reply_wait, false);
    opus_enc_open();   /* 上行编码器（此前从未打开——上行静音的根因） */
    /* 下行解码器也先按默认参数打开：hello 到达后会按服务端实际参数重开。
     * 若只依赖 hello 打开，重连路径上一旦漏掉，音频帧会被静默丢弃
     * （症状：有文字回复但没声音，voice 报 No spoken reply）。 */
    opus_dec_open(MIC_RATE, FRAME_MS);
    ESP_LOGI(TAG, "codecs: enc=%p dec=%p", s_enc, s_dec);
    load_creds();
    /* 栈放 PSRAM（内部 RAM 紧张，与 muse_voice 的任务同法） */
    if (xTaskCreatePinnedToCoreWithCaps(session_task, "muse_xz", 48 * 1024, NULL,
                                        5, &s_task, 0, MUSE_BIG_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "session task create failed");
    }
}

/* 这套固件用 xiaoyun：只要有 OTA 地址（编译期内置）就算「已配置」，
 * 不必等第一轮拿到 ws 凭据。Meta 的 configured 判断不认我们。 */
bool muse_xz_configured(void)
{
    return XZ_OTA_URL_DEFAULT[0] != 0;   /* OTA 地址编译期内置，恒为已配置 */
}

bool muse_hatch_ready(void)
{
    return muse_hatch_configured() && wifi_is_up();
}

void muse_hatch_turn_begin(void)
{
    ESP_LOGI(TAG, "turn_begin: in=%p out=%p cmds=%p started=%d gen=%u",
             s_in, s_out, s_cmds, s_started, atomic_load(&s_gen));
    if (!s_in || !s_cmds) {
        ESP_LOGE(TAG, "session not started, skipping turn");
        return;
    }
    atomic_fetch_add(&s_gen, 1);
    xStreamBufferReset(s_in);
    s_enc_acc_n = 0;        /* 清掉上一轮残留的半帧，否则录音会串到新一轮 */
    s_uplink_frames = 0;
    s_next_send_us = 0;    /* 重新起节奏 */
    if (s_reply) { s_reply[0] = 0; s_reply_len = 0; }
    s_reply_frames = 0;
    cmd_t cmd = { .type = CMD_BEGIN, .text = {0} };
    xQueueSend(s_cmds, &cmd, 0);
    s_review_turn = muse_review_turn();   /* 左滑 latest reply 页用的回合号 */
}

void muse_hatch_turn_audio(const int16_t *pcm, size_t frames)
{
    if (!s_in) return;
    if (xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t), 0) != frames * sizeof(int16_t)) {
        ESP_LOGW(TAG, "mic backlog full, dropped audio");
    }
}

size_t muse_hatch_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    if (!s_in) return 0;
    return xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t),
                             pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

void muse_hatch_turn_end(void)
{
    if (!s_cmds) return;
    cmd_t cmd = { .type = CMD_END, .text = {0} };
    xQueueSend(s_cmds, &cmd, 0);
}

void muse_hatch_turn_cancel(void)
{
    if (!s_cmds) return;
    atomic_fetch_add(&s_gen, 1);
    cmd_t cmd = { .type = CMD_CANCEL, .text = {0} };
    xQueueSend(s_cmds, &cmd, 0);
}

muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap)
{
    if (!s_events) return MUSE_HATCH_EV_NONE;
    ev_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.gen == atomic_load(&s_gen)) {
            if (text) strlcpy(text, ev.text, cap);
            return ev.type;
        }
    }
    return MUSE_HATCH_EV_NONE;
}

muse_chat_fail_t muse_chat_turn_failure(void)
{
    return MUSE_CHAT_FAIL_NONE;   /* CONFIG_MUSE_RESEND_NOTES 未启用 */
}

bool muse_hatch_incoming(void)
{
    return false;   /* xiaozhi 协议无会话外推送（v1） */
}

bool muse_hatch_turn_caption(size_t played, char *out, size_t cap)
{
    if (!s_reply || !s_reply_len) return false;
    size_t at = (size_t)((uint64_t)played * SPEECH_CHARS_PER_S / MIC_RATE);
    if (at > s_reply_len) at = s_reply_len;
    return muse_hatch_caption_at(s_reply, at, out, cap);
}

float muse_turn_progress(size_t played, int *message)
{
    if (message) *message = s_reply_len ? 0 : -1;
    if (!s_reply_len) return 0.0f;
    float total = (float)s_reply_len * (float)MIC_RATE / (float)SPEECH_CHARS_PER_S;
    float p = (float)played / (total > 0 ? total : 1.0f);
    if (p > 0.99f) p = 0.99f;
    if (p < 0) p = 0;
    return p;
}

size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    if (!s_out) return 0;
    return xStreamBufferReceive(s_out, pcm, frames * sizeof(int16_t),
                                pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

size_t muse_hatch_mp3_selftest(int16_t **pcm)
{
    if (pcm) *pcm = NULL;
    return 0;   /* 本地自检测试项，非关键路径 */
}

void muse_hatch_text_turn(char *text)
{
    if (!s_cmds) { free(text); return; }
    cmd_t cmd = { .type = CMD_TEXT, .text = {0} };
    strlcpy(cmd.text, text ? text : "", sizeof(cmd.text));
    free(text);
    xQueueSend(s_cmds, &cmd, 0);
}

void muse_hatch_text_cancel(void)
{
    /* v1：文字回合不做中断 */
}

bool muse_chat_attach_jpeg(char *jpeg_base64, size_t len, uint32_t note)
{
    free(jpeg_base64);   /* 照片笔记依赖 Meta VM，v1 丢弃 */
    return false;
}

uint32_t muse_chat_note_id(void) { return 0; }

muse_chat_fail_t muse_chat_reserve_note_failure(void)
{
    return MUSE_CHAT_FAIL_NONE;
}

void muse_hatch_chat_connect(void)
{
    if (!s_cmds) return;
    cmd_t cmd = { .type = CMD_CONNECT, .text = {0} };
    xQueueSend(s_cmds, &cmd, 0);
}

void muse_hatch_chat_forget(void)
{
    if (!s_cmds) return;
    cmd_t cmd = { .type = CMD_FORGET, .text = {0} };
    xQueueSend(s_cmds, &cmd, 0);
}

void muse_hatch_set_resting(bool resting)
{
    s_resting = resting;   /* v1：蜂窝/WiFi 保持常连，暂无休眠降频策略 */
}
