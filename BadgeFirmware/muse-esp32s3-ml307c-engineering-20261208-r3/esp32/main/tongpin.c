// Foreground, user-confirmed LAN demo. No writes to gallery or credentials.
#include "tongpin.h"
#include "tongpin_wire.h"
#include "badge_jpeg.h"
#include "muse_gallery.h"
#include "muse_blex.h"
#include "wofi_web.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if CONFIG_HOMEHUB_DEV_BUILD && __has_include("../build-local/wofi_test.h")
#include "../build-local/wofi_test.h"
#endif
#if CONFIG_HOMEHUB_DEV_BUILD && WOFI_TEST_CAST_CONTINUOUS && WOFI_TEST_CAST_AUTO_ACCEPT
#define DEMO_CAST 1
#else
#define DEMO_CAST 0
#endif

static atomic_bool running;
static atomic_int phase;
static atomic_uint token;
static _Atomic(uint16_t *) pending_frame;
static const char *TAG = "tongpin";

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static void pause_worker(void) { vTaskDelay(pdMS_TO_TICKS(20) + 1); }
static bool busy(void) { return muse_blex_upload_busy() || wofi_web_running(); }

cast_phase_t tongpin_phase(void) { return (cast_phase_t)atomic_load(&phase); }
uint32_t tongpin_code(void) { return token % 1000000u; }

static bool transition(int from, int to)
{
    return atomic_compare_exchange_strong(&phase, &from, to);
}

void tongpin_accept(uint32_t code)
{
    if (code == tongpin_code()) transition(CAST_CONFIRM, CAST_DOWNLOAD);
}

void tongpin_close(void) { phase = CAST_OFF; }
void tongpin_release(uint16_t *pixels) { heap_caps_free(pixels); }

uint16_t *tongpin_take(void)
{
    if (!transition(CAST_FRAME, CAST_DRAWING)) return NULL;
    return atomic_exchange(&pending_frame, NULL);
}

void tongpin_drawn(void) { transition(CAST_DRAWING, CAST_VISIBLE); }

// Use non-blocking sockets and absolute deadlines, including fragmented TCP reads.
static bool wait_fd(int fd, bool writing, int64_t deadline)
{
    while (phase != CAST_OFF) {
        int64_t left = deadline - now_ms();
        if (left <= 0) break;
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval tv = {.tv_usec = (long)(left > 100 ? 100 : left) * 1000};
        int rc = select(fd + 1, writing ? NULL : &set, writing ? &set : NULL, NULL, &tv);
        if (rc > 0) return true;
        if (rc < 0 && errno != EINTR) break;
    }
    return false;
}

static bool exact(int fd, uint8_t *p, size_t n, bool writing, int timeout)
{
    int64_t deadline = now_ms() + timeout;
    while (n && wait_fd(fd, writing, deadline)) {
        int r = writing ? send(fd, p, n, 0) : recv(fd, p, n, 0);
        if (r < 0 && (errno == EINTR || errno == EWOULDBLOCK || errno == EAGAIN)) continue;
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return n == 0;
}

static bool dial(int fd, const struct sockaddr_in *addr)
{
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) return false;
    if (!connect(fd, (const struct sockaddr *)addr, sizeof(*addr))) return true;
    if (errno != EINPROGRESS || !wait_fd(fd, true, now_ms() + 3000)) return false;
    int err = 0;
    socklen_t n = sizeof(err);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n) == 0 && !err;
}

typedef enum { RETRY, FAILED, COMPLETE } result_t;

static result_t pull(int fd, const tp_offer_t *o, uint32_t device)
{
    uint8_t req[TP_REQ_SIZE], hdr[TP_RESP_SIZE];
    tp_request(req, o, device);
    if (!exact(fd, req, sizeof(req), true, 1000) ||
        !exact(fd, hdr, sizeof(hdr), false, 3000)) return RETRY;
    tp_status_t status = tp_parse_response(hdr, sizeof(hdr), o);
    if (status == TP_BUSY || status == TP_INTERNAL) return RETRY;
    if (status != TP_OK) return FAILED;

    uint8_t ack = TP_BAD_DATA;
    result_t result = RETRY;
    uint8_t *data = heap_caps_malloc(o->length, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    uint16_t *pixels = NULL;
    if (!data) { ack = TP_LOCAL_BUSY; goto finish; }
    if (!exact(fd, data, o->length, false, 10000) ||
        muse_gallery_crc16(data, o->length) != o->crc) goto finish;
    if (busy()) { ack = TP_LOCAL_BUSY; goto finish; }

    pixels = heap_caps_aligned_alloc(16, TP_EDGE * TP_EDGE * sizeof(uint16_t),
                                    MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (!pixels) { ack = TP_LOCAL_BUSY; goto finish; }
    result = FAILED;
    ack = TP_DISPLAY_ERROR;
    if (!badge_jpeg_decode(data, o->length, pixels)) goto finish;
    heap_caps_free(data);
    data = NULL;
    if (o->reveal) {
        uint8_t signal = 0x10;
        if (!transition(CAST_DOWNLOAD, CAST_READY) || !exact(fd, &signal, 1, true, 1000) ||
            !exact(fd, &signal, 1, false, 31000) || signal != 0x11) goto finish;
    }
    if (busy()) { ack = TP_LOCAL_BUSY; goto finish; }
    pending_frame = pixels;
    pixels = NULL;
    if (!transition(o->reveal ? CAST_READY : CAST_DOWNLOAD, CAST_FRAME)) goto finish;
    int64_t until = now_ms() + 1500;
    while ((phase == CAST_FRAME || phase == CAST_DRAWING) && now_ms() < until) pause_worker();
    if (phase == CAST_VISIBLE) {
        ack = TP_DISPLAYED;
        result = COMPLETE;
    }
finish:
    heap_caps_free(data);
    heap_caps_free(pixels);
    if (!exact(fd, &ack, 1, true, 1000)) ESP_LOGW(TAG, "receipt not confirmed");
    return result;
}

typedef struct {
    tp_offer_t offer;
    struct sockaddr_in peer;
    int64_t last;
} invitation_t;

// Restrict replies to the local STA subnet and demo TCP port. Do not dial an
// arbitrary host/port from an untrusted packet.
static bool receive_offer(int fd, const esp_netif_ip_info_t *net, invitation_t *out, bool first)
{
    uint8_t msg[TP_ANN_SIZE + 1];
    struct sockaddr_in src = {0};
    socklen_t len = sizeof(src);
    int got = recvfrom(fd, msg, sizeof(msg), 0, (struct sockaddr *)&src, &len);
    tp_offer_t o;
    if (got != TP_ANN_SIZE || !tp_parse_offer(msg, TP_ANN_SIZE, &o) ||
        o.port != TP_TCP_PORT) return false;
    uint32_t ip = src.sin_addr.s_addr, mask = net->netmask.addr;
    uint32_t host = ip & ~mask;
    if (!mask || !host || host == ~mask || ip == net->ip.addr ||
        (ip & mask) != (net->ip.addr & mask) || (ntohl(ip) >= 0xe0000000u)) return false;
    if (!first && (out->peer.sin_addr.s_addr != ip || out->offer.session != o.session ||
        out->offer.length != o.length || out->offer.crc != o.crc ||
        out->offer.reveal != o.reveal)) return false;
    src.sin_port = htons(o.port);
    out->peer = src;
    out->offer = o;
    out->last = now_ms();
    return true;
}

static bool station(esp_netif_ip_info_t *net)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    return sta && esp_netif_is_netif_up(sta) &&
           esp_netif_get_ip_info(sta, net) == ESP_OK && net->ip.addr != 0;
}

static cast_phase_t listen_once(int udp, const esp_netif_ip_info_t *net, uint32_t device)
{
#if DEMO_CAST
    // Only the single receiver task accesses this history across listens.
    static struct { uint32_t ip, session; int64_t until; } seen[8];
    static unsigned cursor;
    int64_t check_net = now_ms() + 1000;
#endif
    invitation_t invite = {0};
    const int64_t deadline = now_ms() + 60000;
    while (phase != CAST_OFF && now_ms() < deadline) {
#if DEMO_CAST
        if (now_ms() >= check_net) {
            esp_netif_ip_info_t current;
            if (!station(&current) || current.ip.addr != net->ip.addr ||
                current.netmask.addr != net->netmask.addr) return CAST_OFFLINE;
            check_net = now_ms() + 1000;
        }
#endif
        if (busy()) return CAST_BUSY;
        if (phase == CAST_DOWNLOAD) break;
        if (phase == CAST_CONFIRM && now_ms() - invite.last > 2500) {
            // Do not reuse a confirmation for a replacement sender.
            return CAST_TIMEOUT;
        }
        if (!wait_fd(udp, false, now_ms() + 100)) continue;
        if (receive_offer(udp, net, &invite, phase == CAST_WAIT) && phase == CAST_WAIT) {
#if DEMO_CAST
            bool duplicate = false;
            for (unsigned i = 0; i < 8; ++i)
                if (seen[i].ip == invite.peer.sin_addr.s_addr &&
                    seen[i].session == invite.offer.session && seen[i].until > now_ms())
                    duplicate = true;
            if (duplicate) continue;
#endif
            token = invite.offer.session;
            transition(CAST_WAIT, DEMO_CAST ? CAST_DOWNLOAD : CAST_CONFIRM);
        }
    }
    if (phase != CAST_DOWNLOAD) return CAST_TIMEOUT;

    for (int attempt = 0; attempt < 4 && phase == CAST_DOWNLOAD; ++attempt) {
        if (busy()) return CAST_BUSY;
        if (attempt) {
            // Require a fresh matching announcement rather than blindly redialling.
            uint8_t junk[32];
            for (int i=0; i<32 && recv(udp, junk, sizeof(junk), 0)>0; ++i) {}
            int64_t limit = now_ms() + 3000;
            bool fresh = false;
            while (wait_fd(udp, false, limit)) {
                if (receive_offer(udp, net, &invite, false)) { fresh=true; break; }
            }
            if (!fresh) return CAST_TIMEOUT;
        }
        esp_netif_ip_info_t current;
        if (!station(&current) || current.ip.addr != net->ip.addr) return CAST_OFFLINE;
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) return CAST_BUSY;
        int64_t begin = now_ms();
        result_t result = dial(fd, &invite.peer) ? pull(fd, &invite.offer, device) : RETRY;
        close(fd);
        ESP_LOGI(TAG, "attempt=%d bytes=%u result=%d ms=%ld", attempt+1,
                 (unsigned)invite.offer.length, (int)result, (long)(now_ms()-begin));
        if (result == COMPLETE) {
#if DEMO_CAST
            seen[cursor].ip = invite.peer.sin_addr.s_addr;
            seen[cursor].session = invite.offer.session;
            seen[cursor].until = now_ms() + 120000;
            cursor = (cursor + 1) % 8;
#endif
            return CAST_VISIBLE;
        }
        if (result == FAILED) return CAST_FAILED;
    }
    return CAST_FAILED;
}

static void cast_task(void *unused)
{
    (void)unused;
    esp_netif_ip_info_t net;
    uint8_t mac[6];
    int fd = -1;
    cast_phase_t result = CAST_OFFLINE;
    if (!station(&net) || esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) goto done;
    struct sockaddr_in local = {.sin_family=AF_INET, .sin_port=htons(TP_UDP_PORT)};
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    result = CAST_BUSY;
    if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(fd, (struct sockaddr *)&local, sizeof(local))) goto done;
#if DEMO_CAST
    ESP_LOGI(TAG, "continuous receiver ready");
#endif
    result = listen_once(fd, &net, muse_gallery_crc16(mac, sizeof(mac)));
done:
    if (fd >= 0) close(fd);
    // A successful take transfers ownership to LVGL. Never free its pixels here.
    int old = atomic_load(&phase);
    while (old != CAST_OFF && old != CAST_VISIBLE &&
           !atomic_compare_exchange_weak(&phase, &old, (int)result)) {}
    heap_caps_free(atomic_exchange(&pending_frame, NULL));
    running = false;
    vTaskDeleteWithCaps(NULL);
}

void tongpin_open(void)
{
    if (atomic_exchange(&running, true)) { phase = CAST_OFF; return; }
    phase = CAST_WAIT;
    if (xTaskCreateWithCaps(cast_task, "tongpin", 6144, NULL, 4, NULL,
                           MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM) != pdPASS) {
        phase = CAST_BUSY;
        running = false;
    }
}

void tongpin_demo_poll(void)
{
#if DEMO_CAST
    static int64_t retry;
    if (running || now_ms() < retry) return;
    esp_netif_ip_info_t net;
    if (busy() || !station(&net)) {
        retry = now_ms() + 1000;
        return;
    }
    retry = now_ms() + 500;
    tongpin_open();
#endif
}
