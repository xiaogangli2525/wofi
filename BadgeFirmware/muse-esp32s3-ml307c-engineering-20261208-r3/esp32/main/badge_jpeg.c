// The transport owns the compressed buffer. Each decode has private scratch memory.
#include "badge_jpeg.h"
#include <string.h>
#include "esp_heap_caps.h"
#include "rom/tjpgd.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"

enum { EDGE = 466, JPEG_LIMIT = 256 * 1024, JPEG_POOL = 4096 };

/* Require one 8-bit YCbCr baseline frame before scan data. Do not ask the
 * decoder to resize, clip or rotate: 466 is not a multiple of the MCU size. */
static bool jpeg_header(const uint8_t *p, size_t n)
{
    if (n < 64 || p[0]!=0xff || p[1]!=0xd8 || p[n-2]!=0xff || p[n-1]!=0xd9) return false;
    bool frame = false;
    size_t off = 2;
    while (off + 4 <= n) {
        if (p[off++] != 0xff) return false;
        while (off < n && p[off] == 0xff) off++;
        if (off + 3 > n) return false;
        unsigned marker = p[off++];
        size_t len = (p[off] << 8) | p[off+1];
        if (len < 2 || len > n - off) return false;
        if (marker == 0xda) return frame && len == 12 && p[off+2] == 3 && off + len < n-2;
        if (marker == 0xc0) {
            if (frame || len != 17 || p[off+2] != 8 || p[off+7] != 3 ||
                ((p[off+3] << 8) | p[off+4]) != EDGE || ((p[off+5] << 8) | p[off+6]) != EDGE) return false;
            unsigned sampling = p[off+9];
            if ((sampling != 0x11 && sampling != 0x21 && sampling != 0x22) ||
                p[off+12] != 0x11 || p[off+15] != 0x11) return false;
            frame = true;
        } else if (marker != 0xc4 && marker != 0xdb && marker != 0xdd && marker != 0xfe &&
                   (marker < 0xe0 || marker > 0xef)) return false;
        off += len;
    }
    return false;
}

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t pos, pixels;
    uint16_t *out;
} jpeg_reader_t;

static UINT jpeg_input(JDEC *jd, BYTE *dst, UINT len)
{
    jpeg_reader_t *r = jd->device;
    size_t left = r->length - r->pos;
    if (len > left) len = left;
    if (dst && len) memcpy(dst, r->data + r->pos, len);
    r->pos += len;
    return len;
}

static UINT jpeg_output(JDEC *jd, void *block, JRECT *rect)
{
    jpeg_reader_t *r = jd->device;
    if (rect->right >= EDGE || rect->bottom >= EDGE || rect->left > rect->right || rect->top > rect->bottom ||
        rect->right - rect->left >= 16 || rect->bottom - rect->top >= 16) return 0;
    const uint8_t *rgb = block;
    const unsigned width = rect->right - rect->left + 1;
    for (int y = rect->top; y <= rect->bottom; ++y) {
        uint16_t *row = r->out + y * EDGE + rect->left;
        for (unsigned x = 0; x < width; ++x, rgb += 3) {
            /* ESP32-S3 stores native 16-bit pixels little endian. */
            row[x] = ((rgb[0]&0xf8)<<8) | ((rgb[1]&0xfc)<<3) | (rgb[2]>>3);
        }
    }
    r->pixels += width * (rect->bottom - rect->top + 1);
    return 1;
}

/* Caller owns data and the 466x466 RGB565 output. Each invocation has its
 * own cursor, decoder state and scratch pool, including concurrent reads
 * from the LVGL and keeper tasks. No accesses to the BLE receive buffer. */
bool badge_jpeg_decode(const uint8_t *data, size_t len, uint16_t *out)
{
    if (!data || !out || len > JPEG_LIMIT || !jpeg_header(data, len)) return false;
    // Native RGB565, no resize or rotation. The S3 SIMD path requires 16-byte alignment.
    if (((uintptr_t)out & 15u) == 0) {
        jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
        cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        jpeg_dec_handle_t dec = NULL;
        if (jpeg_dec_open(&cfg, &dec) == JPEG_ERR_OK) {
            jpeg_dec_io_t io = { .inbuf = (uint8_t *)data, .inbuf_len = (int)len };
            jpeg_dec_header_info_t info = {0};
            int bytes = 0;
            bool ready = jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK &&
                         info.width == EDGE && info.height == EDGE &&
                         jpeg_dec_get_outbuf_len(dec, &bytes) == JPEG_ERR_OK &&
                         bytes == EDGE * EDGE * 2;
            io.outbuf = (uint8_t *)out;
            bool decoded = ready && jpeg_dec_process(dec, &io) == JPEG_ERR_OK &&
                           io.out_size == bytes;
            jpeg_dec_close(dec);
            if (decoded) {
                ESP_LOGI("badge_jpeg", "RGB565 decoder=esp_new_jpeg");
                return true;
            }
        }
    }
    ESP_LOGI("badge_jpeg", "RGB565 decoder=ROM");
    jpeg_reader_t r = { .data = data, .length = len, .out = out };
    void *pool = heap_caps_malloc(JPEG_POOL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) return false;
    JDEC jd = {0};
    JRESULT rc = jd_prepare(&jd, jpeg_input, pool, JPEG_POOL, &r);
    bool ok = rc == JDR_OK && jd.width == EDGE && jd.height == EDGE &&
              jd_decomp(&jd, jpeg_output, 0) == JDR_OK && r.pixels == EDGE * EDGE;
    heap_caps_free(pool);
    return ok;
}
