#include "frame.h"

#include <string.h>

void mp_frame_encode_header(uint8_t out[MP_FRAME_HEADER_LEN],
                            uint32_t stream_id, uint8_t type, uint16_t length)
{
    out[0] = (uint8_t)(stream_id >> 24);
    out[1] = (uint8_t)(stream_id >> 16);
    out[2] = (uint8_t)(stream_id >> 8);
    out[3] = (uint8_t)(stream_id);
    out[4] = type;
    out[5] = (uint8_t)(length >> 8);
    out[6] = (uint8_t)(length);
}

void mp_frame_decode_header(const uint8_t in[MP_FRAME_HEADER_LEN],
                            uint32_t *stream_id, uint8_t *type, uint16_t *length)
{
    *stream_id = ((uint32_t)in[0] << 24)
               | ((uint32_t)in[1] << 16)
               | ((uint32_t)in[2] << 8)
               |  (uint32_t)in[3];
    *type      = in[4];
    *length    = ((uint16_t)in[5] << 8) | (uint16_t)in[6];
}

/* Read exactly len bytes via the provided IO callback. */
static int read_full(mp_io_read_fn rd, void *ctx, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        int n = rd(ctx, p + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int write_full(mp_io_write_fn wr, void *ctx, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        int n = wr(ctx, p + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

int mp_frame_read(mp_io_read_fn rd, void *ctx,
                  uint32_t *stream_id, uint8_t *type,
                  uint8_t *payload_buf, size_t payload_buf_cap, uint16_t *out_len)
{
    uint8_t hdr[MP_FRAME_HEADER_LEN];
    if (read_full(rd, ctx, hdr, sizeof(hdr)) < 0) return -1;

    uint16_t length;
    mp_frame_decode_header(hdr, stream_id, type, &length);

    if (length > 0) {
        if (length > payload_buf_cap) return -2;
        if (read_full(rd, ctx, payload_buf, length) < 0) return -1;
    }
    *out_len = length;
    return 0;
}

int mp_frame_write(mp_io_write_fn wr, void *ctx,
                   uint32_t stream_id, uint8_t type,
                   const void *payload, uint16_t length)
{
    uint8_t hdr[MP_FRAME_HEADER_LEN];
    mp_frame_encode_header(hdr, stream_id, type, length);
    if (write_full(wr, ctx, hdr, sizeof(hdr)) < 0) return -1;
    if (length > 0 && payload != NULL) {
        if (write_full(wr, ctx, payload, length) < 0) return -1;
    }
    return 0;
}
