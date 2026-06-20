#ifndef MOBPROXY_FRAME_H
#define MOBPROXY_FRAME_H

#include <stdint.h>
#include <stddef.h>

#define MP_FRAME_HEADER_LEN 7
#define MP_FRAME_MAX_PAYLOAD 65535
#define MP_CTRL_STREAM 0u

/* Protocol version advertised in HELLO/WELCOME; a mismatch is rejected. */
#define MP_PROTO_VERSION 1

enum mp_frame_type {
    MP_T_HELLO    = 0x01,
    MP_T_WELCOME  = 0x02,
    MP_T_OPEN     = 0x10,
    MP_T_OPEN_ACK = 0x11,
    MP_T_DATA     = 0x12,
    MP_T_CLOSE    = 0x13,
    MP_T_WINDOW_UPDATE = 0x14,  /* payload: uint32 BE delta (credit, bytes) */
    MP_T_PING     = 0x20,
    MP_T_PONG     = 0x21,
    MP_T_ROTATE   = 0x30,
    MP_T_ROTATED  = 0x31,
};

struct mp_frame {
    uint32_t stream_id;
    uint8_t  type;
    uint16_t length;
    const uint8_t *payload;
};

/* Header encoding/decoding (host -> wire and reverse). */
void mp_frame_encode_header(uint8_t out[MP_FRAME_HEADER_LEN],
                            uint32_t stream_id, uint8_t type, uint16_t length);
void mp_frame_decode_header(const uint8_t in[MP_FRAME_HEADER_LEN],
                            uint32_t *stream_id, uint8_t *type, uint16_t *length);

/* Read/write functions. They operate on a generic IO callback so the same code
 * works with plain sockets and with TLS connections. Return 0 on success,
 * negative on error (eof or io error). */
typedef int (*mp_io_read_fn)(void *ctx, void *buf, size_t len);
typedef int (*mp_io_write_fn)(void *ctx, const void *buf, size_t len);

int mp_frame_read(mp_io_read_fn rd, void *ctx,
                  uint32_t *stream_id, uint8_t *type,
                  uint8_t *payload_buf, size_t payload_buf_cap, uint16_t *out_len);

int mp_frame_write(mp_io_write_fn wr, void *ctx,
                   uint32_t stream_id, uint8_t type,
                   const void *payload, uint16_t length);

#endif
