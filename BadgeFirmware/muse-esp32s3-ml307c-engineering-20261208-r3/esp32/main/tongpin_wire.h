#pragma once
// v1 phone -> Badge announcement, Badge -> phone request, phone -> Badge header.
// All integers are little-endian. Do not cast unaligned network buffers to structs.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    TP_UDP_PORT = 45821, TP_TCP_PORT = 45822,
    TP_ANN_SIZE = 22, TP_REQ_SIZE = 12, TP_RESP_SIZE = 18,
    TP_MAX_JPEG = 256 * 1024, TP_EDGE = 466
};

typedef struct {
    uint32_t session, length, crc;
    bool reveal;
    uint16_t port;
} tp_offer_t;

typedef enum {
    TP_INVALID = -1, TP_OK = 0, TP_ENDED = 1, TP_BUSY = 2,
    TP_UNSUPPORTED = 3, TP_INTERNAL = 4
} tp_status_t;

typedef enum {
    TP_DISPLAYED = 0, TP_BAD_DATA = 1, TP_DISPLAY_ERROR = 2, TP_LOCAL_BUSY = 3
} tp_receipt_t;

static inline uint16_t tp_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t tp_u32(const uint8_t *p)
{
    return tp_u16(p) | ((uint32_t)tp_u16(p + 2) << 16);
}

static inline void tp_put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

// Pass one complete datagram. Keep the UDP source address alongside the offer.
// Validation here is framing only. Require a user-authorized sender before dialing.
static inline bool tp_parse_offer(const uint8_t *p, size_t n, tp_offer_t *out)
{
    if (!out || !p || n < TP_ANN_SIZE || memcmp(p, "BCC1", 4) ||
        p[4] != 1 || p[5] != 1 || p[6] != 1 || (p[7] != 0 && p[7] != 2)) return false;
    tp_offer_t o = {
        .reveal = p[7] == 2, .session = tp_u32(p + 8), .port = tp_u16(p + 12),
        .length = tp_u32(p + 14), .crc = tp_u32(p + 18)
    };
    if (!o.session || !o.port || !o.length || o.length > TP_MAX_JPEG) return false;
    *out = o;
    return true;
}

static inline void tp_request(uint8_t out[TP_REQ_SIZE], const tp_offer_t *offer, uint32_t device)
{
    memcpy(out, "BCQ1", 4);
    tp_put32(out + 4, offer->session);
    tp_put32(out + 8, device);
}

// Read exactly the header first. TP_OK authorizes reading offer->length bytes,
// never displaying them. Check the body CRC and decode before committing a frame.
static inline tp_status_t tp_parse_response(const uint8_t *p, size_t n, const tp_offer_t *offer)
{
    if (!p || !offer || n != TP_RESP_SIZE || memcmp(p, "BCR1", 4) ||
        p[4] > TP_INTERNAL) return TP_INVALID;
    if (p[4]) return (tp_status_t)p[4];
    if (p[5] != 1 || tp_u16(p + 6) != TP_EDGE || tp_u16(p + 8) != TP_EDGE ||
        !offer->length || offer->length > TP_MAX_JPEG ||
        tp_u32(p + 10) != offer->length || tp_u32(p + 14) != offer->crc) return TP_INVALID;
    return TP_OK;
}
