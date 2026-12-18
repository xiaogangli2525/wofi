// Offline, opt-in console for the Waveshare S3 175C. No router or cloud required.
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <net/if.h>
#include "muse_state.h"
#include "muse_settings.h"
#include "muse_gallery.h"
#include "muse_blex.h"
#include "badge_control.h"
#include "badge_jpeg.h"
#include "wofi_web.h"
#if CONFIG_HOMEHUB_DEV_BUILD && __has_include("../build-local/wofi_test.h")
#include "../build-local/wofi_test.h"
#endif

#if CONFIG_HOMEHUB_DEV_BUILD && defined(WOFI_TEST_SECONDS)
#define WEB_SECONDS WOFI_TEST_SECONDS
#else
#define WEB_SECONDS 600
#endif
#define AP_HOST "192.168.4.1"
extern const uint8_t page_start[] asm("_binary_console_html_start");
extern const uint8_t page_end[] asm("_binary_console_html_end");
static atomic_bool running, online, stop, selected;
static atomic_int remain;
static char name[20], password[13];
static esp_netif_t *ap;

static bool active(void)
{
    return online && !stop && remain > 0;
}

// No requests from the STA interface. Require a same-origin browser fetch for
// every API, including reads. Never enable cross-origin response headers.
static bool allowed(httpd_req_t *r)
{
    char host[32], marker[8];
    return active() &&
        httpd_req_get_hdr_value_str(r, "Host", host, sizeof(host)) == ESP_OK &&
        (!strcmp(host, AP_HOST) || !strcmp(host, AP_HOST ":80")) &&
        httpd_req_get_hdr_value_str(r, "X-Wofi", marker, sizeof(marker)) == ESP_OK &&
        !strcmp(marker, "1");
}

static esp_err_t reject(httpd_req_t *r, const char *status, const char *reason)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    httpd_resp_sendstr(r, reason);
    return ESP_FAIL; // close the connection, including any unread request body
}

static esp_err_t page(httpd_req_t *r)
{
    if (!active()) return ESP_FAIL;
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(r, "Content-Security-Policy",
        "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src 'self' blob: data:; frame-ancestors 'none'; base-uri 'none'");
    return httpd_resp_send(r, (const char *)page_start, page_end - page_start);
}

static esp_err_t state(httpd_req_t *r)
{
    muse_power_t p = muse_state_power();
    char data[1536];
    uint8_t order[MUSE_GALLERY_SLOTS];
    size_t count = muse_gallery_get_order(order, sizeof(order));
    unsigned mask = 0;
    for (int i = 1; i <= MUSE_GALLERY_SLOTS; i++)
        if (muse_gallery_slot_available(i)) mask |= 1u << (i - 1);
    size_t at = snprintf(data, sizeof(data),
        "{\"battery\":%d,\"charging\":%d,\"slot\":%d,\"brightness\":%d,\"mute\":%d,"
        "\"period\":%u,\"effects\":%u,\"seconds\":%d,\"available\":%u,\"items\":[",
        p.battery_pct, !!p.charging, muse_gallery_current_slot(), muse_settings_brightness(),
        !muse_settings_speaker_on(), (unsigned)muse_gallery_carousel(), muse_gallery_effects(), atomic_load(&remain), mask);
    for (size_t i = 0; i < count; ++i) {
        uint32_t crc;
        bool jpeg;
        if (!muse_gallery_descriptor(order[i], &crc, &jpeg))
            return reject(r, "409 Conflict", "gallery changed");
        if (at >= sizeof(data)) return ESP_FAIL;
        at += snprintf(data + at, sizeof(data) - at,
            "%s{\"id\":%u,\"crc\":\"%08x\",\"jpeg\":%d}", i ? "," : "",
            (unsigned)order[i], (unsigned)crc, jpeg);
    }
    if (at + 3 > sizeof(data)) return ESP_FAIL;
    strcpy(data + at, "]}");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, data);
}

// Format is <slot>,<eight hexadecimal CRC digits>. No partial conversions.
static int image_id(const char *q, uint32_t *crc)
{
    unsigned id = 0;
    if (*q < '1' || *q > '9') return 0;
    while (*q >= '0' && *q <= '9') {
        id = id * 10 + (*q++ - '0');
        if (id > MUSE_GALLERY_SLOTS) return 0;
    }
    if (*q++ != ',' || strlen(q) != 8) return 0;
    *crc = 0;
    for (; *q; ++q) {
        const char *hex = "0123456789abcdef";
        const char *d = strchr(hex, *q);
        if (!d) return 0;
        *crc = (*crc << 4) | (unsigned)(d - hex);
    }
    return (int)id;
}

static esp_err_t download(httpd_req_t *r, int id, uint32_t crc)
{
    uint8_t *buf = heap_caps_malloc(MUSE_GALLERY_JPEG_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return reject(r, "503 Service Unavailable", "memory");
    size_t size = 0;
    size_t n = muse_gallery_read_jpeg(id, 0, buf, MUSE_GALLERY_JPEG_MAX, &size);
    esp_err_t result;
    if (!n || n != size || muse_gallery_crc16(buf, n) != crc)
        result = reject(r, "409 Conflict", "refresh gallery");
    else {
        httpd_resp_set_type(r, "image/jpeg");
        result = httpd_resp_send(r, (const char *)buf, n);
    }
    heap_caps_free(buf);
    return result;
}

static esp_err_t upload(httpd_req_t *r, int id, uint32_t crc)
{
    size_t n = r->content_len;
    if (n < 64 || n > MUSE_GALLERY_JPEG_MAX)
        return reject(r, "413 Payload Too Large", "image length");
    char format[24];
    if (httpd_req_get_hdr_value_str(r, "Content-Type", format, sizeof(format)) != ESP_OK ||
        strcmp(format, "image/jpeg")) return reject(r, "415 Unsupported Media Type", "JPEG only");
    if (!muse_gallery_slot_available(id) || muse_gallery_slot_has(id))
        return reject(r, "409 Conflict", "slot not empty");
    uint8_t *buf = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return reject(r, "503 Service Unavailable", "memory");
    size_t at = 0;
    int64_t start = esp_timer_get_time();
    while (at < n && active() && esp_timer_get_time() - start < 15000000) {
        int got = httpd_req_recv(r, (char *)buf + at, n - at);
        if (got <= 0) break;
        at += (size_t)got;
    }
    int64_t received = esp_timer_get_time();
    esp_err_t result;
    if (at != n || muse_gallery_crc16(buf, n) != crc) {
        result = reject(r, "400 Bad Request", "length or CRC");
    } else {
        int64_t checked = esp_timer_get_time();
        gallery_frame_t *frame = muse_gallery_prepare_frame();
        bool valid = frame && badge_jpeg_decode(buf, n, muse_gallery_frame_pixels(frame));
        int64_t decoded = esp_timer_get_time();
        if (!frame) result = reject(r, "503 Service Unavailable", "memory");
        else if (!valid) result = reject(r, "400 Bad Request", "invalid JPEG");
        else if (!active() || muse_blex_upload_busy() || !muse_gallery_commit_jpeg(id, buf, n, crc, frame))
            result = reject(r, "409 Conflict", "refresh gallery");
        else {
            frame = NULL;
            int64_t rx_us = received - start;
            int64_t save_us = esp_timer_get_time() - received;
            (void)rx_us;
            (void)save_us;
            result = httpd_resp_sendstr(r, "OK stored");
            ESP_LOGI("wofi_web", "slot=%d bytes=%u recv_us=%lld check_decode_save_us=%lld",
                     id, (unsigned)n, (long long)rx_us, (long long)save_us);
            ESP_LOGI("wofi_web", "crc_us=%lld decode_alloc_us=%lld",
                     (long long)(checked-received), (long long)(decoded-checked));
        }
        muse_gallery_discard_frame(frame);
    }
    heap_caps_free(buf);
    return result;
}

enum route { STATE, IMAGE, ADD, REMOVE, CONTROL, PREPARE };

static esp_err_t api(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    if (!allowed(r)) return reject(r, "403 Forbidden", "session closed");
    enum route route = (enum route)(intptr_t)r->user_ctx;
    if (route != ADD && r->content_len) return reject(r, "400 Bad Request", "unexpected body");
    if (route == STATE) return state(r);
    char q[24];
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK)
        return reject(r, "400 Bad Request", "missing parameter");
    if (route != IMAGE && (muse_blex_upload_busy() || muse_gallery_upload_cap()))
        return reject(r, "409 Conflict", "transfer busy");
    if (route == PREPARE) {
        int slot = 0;
        for (size_t i = 0; q[i]; ++i) {
            if (i >= 2 || q[i] < '0' || q[i] > '9')
                return reject(r, "400 Bad Request", "invalid slot");
            slot = 10 * slot + q[i] - '0';
        }
        if (!slot || slot > MUSE_GALLERY_SLOTS) return reject(r, "400 Bad Request", "invalid slot");
        if (!muse_gallery_prepare_slot(slot)) return reject(r, "409 Conflict", "slot unavailable");
        return httpd_resp_sendstr(r, "OK prepared");
    }
    if (route == CONTROL) {
        char result[48];
        badge_control(q, result, sizeof(result));
        if (strncmp(result, "OK ", 3)) return reject(r, "409 Conflict", result);
        if (q[0] == 'S' || (q[0] == 'E' && muse_gallery_active())) selected = true;
        return httpd_resp_sendstr(r, result);
    }
    uint32_t crc;
    int id = image_id(q, &crc);
    if (!id) return reject(r, "400 Bad Request", "invalid image reference");
    if (route == IMAGE) return download(r, id, crc);
    if (route == ADD) return upload(r, id, crc);
    if (!muse_gallery_remove_if_idle(id, crc))
        return reject(r, "409 Conflict", "keep current or last picture");
    return httpd_resp_sendstr(r, "OK removed");
}

static bool start_http(httpd_handle_t *server)
{
    static struct ifreq iface;
    memset(&iface, 0, sizeof(iface));
    esp_err_t err = esp_netif_get_netif_impl_name(ap, iface.ifr_name);
    if (err != ESP_OK || !iface.ifr_name[0]) {
        ESP_LOGE("wofi_web", "AP interface unavailable: %s", esp_err_to_name(err));
        return false;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.if_name = &iface;
    cfg.max_open_sockets = 3;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
#if CONFIG_SPIRAM_XIP_FROM_PSRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#endif
    cfg.recv_wait_timeout = 4;
    cfg.send_wait_timeout = 4;
    ESP_LOGI("wofi_web", "HTTP on %s, largest internal block %u", iface.ifr_name,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    err = httpd_start(server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE("wofi_web", "HTTP start: %s", esp_err_to_name(err));
        return false;
    }
    const httpd_uri_t routes[] = {
        {.uri="/", .method=HTTP_GET, .handler=page},
        {.uri="/api/state", .method=HTTP_GET, .handler=api, .user_ctx=(void *)STATE},
        {.uri="/api/image", .method=HTTP_GET, .handler=api, .user_ctx=(void *)IMAGE},
        {.uri="/api/image", .method=HTTP_POST, .handler=api, .user_ctx=(void *)ADD},
        {.uri="/api/remove", .method=HTTP_POST, .handler=api, .user_ctx=(void *)REMOVE},
        {.uri="/api/control", .method=HTTP_POST, .handler=api, .user_ctx=(void *)CONTROL},
        {.uri="/api/prepare", .method=HTTP_POST, .handler=api, .user_ctx=(void *)PREPARE},
    };
    for (size_t i = 0; i < sizeof(routes)/sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(*server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE("wofi_web", "Route %s: %s", routes[i].uri, esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

static void worker(void *unused)
{
    (void)unused;
    httpd_handle_t server = NULL;
    wifi_mode_t mode;
    bool changed = false;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err != ESP_OK || mode != WIFI_MODE_STA) {
        ESP_LOGE("wofi_web", "STA unavailable: %s", esp_err_to_name(err));
        goto done;
    }
    if (!ap) ap = esp_netif_create_default_wifi_ap();
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    size_t free_dma = heap_caps_get_free_size(caps);
    size_t largest = heap_caps_get_largest_free_block(caps);
    ESP_LOGI("wofi_web", "Before AP: DMA free=%u largest=%u", (unsigned)free_dma, (unsigned)largest);
    if (free_dma < 8192 || largest < 2048) {
        ESP_LOGE("wofi_web", "Insufficient internal DMA memory for SoftAP");
        goto done;
    }
    err = ap ? esp_wifi_set_mode(WIFI_MODE_APSTA) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        ESP_LOGE("wofi_web", "AP mode: %s", esp_err_to_name(err));
        goto done;
    }
    changed = true;
    wifi_config_t cfg = {0};
    strcpy((char *)cfg.ap.ssid, name);
    strcpy((char *)cfg.ap.password, password);
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.channel = 1;
    cfg.ap.max_connection = 1;
    err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE("wofi_web", "AP config: %s", esp_err_to_name(err));
        goto done;
    }
    esp_wifi_deauth_sta(0);
    // Changing AP configuration can restart the interface asynchronously.
    int64_t timeout = esp_timer_get_time() + 3000000;
    int last_index = -1;
    int64_t stable_since = 0;
    while (!stop) {
        esp_netif_ip_info_t ip;
        esp_netif_dhcp_status_t dhcp;
        int index = esp_netif_get_netif_impl_index(ap);
        if (index > 0 && esp_netif_is_netif_up(ap) &&
            esp_netif_dhcps_get_status(ap, &dhcp) == ESP_OK && dhcp == ESP_NETIF_DHCP_STARTED &&
            esp_netif_get_ip_info(ap, &ip) == ESP_OK && ip.ip.addr == inet_addr(AP_HOST)) {
            if (index != last_index) {
                last_index = index;
                stable_since = esp_timer_get_time();
            } else if (esp_timer_get_time() - stable_since >= 200000) {
                if (start_http(&server)) break;
                if (server || esp_netif_get_netif_impl_index(ap) == index) goto done;
                last_index = -1;
            }
        } else {
            last_index = -1;
        }
        if (esp_timer_get_time() >= timeout) {
            ESP_LOGE("wofi_web", "AP/DHCP timeout");
            goto done;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (stop || !server) goto done;
    int64_t deadline = esp_timer_get_time() + WEB_SECONDS * 1000000LL;
    remain = WEB_SECONDS;
    online = true;
    ESP_LOGI("wofi_web", "Ready http://" AP_HOST "/ (%d s)", WEB_SECONDS);
    while (!stop) {
        int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) break;
        remain = (int)((left + 999999) / 1000000);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
done:
    online = false;
    remain = 0;
    if (server) httpd_stop(server);
    muse_gallery_drop_pending();
    if (changed) esp_wifi_set_mode(WIFI_MODE_STA);
    running = false;
    vTaskDeleteWithCaps(NULL);
}

void wofi_web_open(void)
{
    if (atomic_exchange(&running, true)) return;
    stop = false;
    selected = false;
#if CONFIG_HOMEHUB_DEV_BUILD && defined(WOFI_TEST_SSID)
    _Static_assert(sizeof(WOFI_TEST_SSID) <= sizeof(name), "Test SSID too long");
    strcpy(name, WOFI_TEST_SSID);
#else
    snprintf(name, sizeof(name), "WOFI-%04X", (unsigned)(esp_random() & 0xffff));
#endif
#if CONFIG_HOMEHUB_DEV_BUILD && defined(WOFI_TEST_PASSWORD)
    _Static_assert(sizeof(WOFI_TEST_PASSWORD) >= 9 && sizeof(WOFI_TEST_PASSWORD) <= sizeof(password),
                   "Expected 8 to 12 characters");
    strcpy(password, WOFI_TEST_PASSWORD);
#else
    const char alphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    for (size_t i = 0; i < sizeof(password)-1; i++) password[i] = alphabet[esp_random() & 31];
#endif
    if (xTaskCreateWithCaps(worker, "wofi_ap", 4608, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE("wofi_web", "AP task allocation failed");
        running = false;
    }
}

bool wofi_web_take_selection(void) { return atomic_exchange(&selected, false); }
void wofi_web_close(void) { stop = true; }
bool wofi_web_running(void) { return running && !stop; }

int wofi_web_info(char *ssid, size_t ns, char *key, size_t nk)
{
    if (!running || stop) return -1;
    if (!active()) return 0;
    snprintf(ssid, ns, "%s", name);
    snprintf(key, nk, "%s", password);
    return remain;
}
