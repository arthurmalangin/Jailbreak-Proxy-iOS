#ifndef MOBPROXY_IOBUF_H
#define MOBPROXY_IOBUF_H

#include <stddef.h>
#include <stdint.h>

/* -------------------------------------------------------------------------
 * iobuf -- a simple growable byte FIFO.
 *
 *   [........ consumed ........|---- pending ----|.... free ....]
 *   0                         off               len            cap
 *
 * Append at the tail (len), consume from the head (off). The consumed prefix
 * is reclaimed lazily by compaction so steady-state streaming does not realloc
 * on every consume.
 * ------------------------------------------------------------------------- */
struct iobuf {
    uint8_t *buf;
    size_t   cap;
    size_t   off;   /* start of pending data */
    size_t   len;   /* end of pending data */
};

void   iobuf_init(struct iobuf *b);
void   iobuf_free(struct iobuf *b);
/* Append len bytes. Returns 0 on success, -1 on OOM. */
int    iobuf_append(struct iobuf *b, const void *data, size_t len);
/* Number of pending (not-yet-consumed) bytes. */
size_t iobuf_pending(const struct iobuf *b);
/* Pointer to the first pending byte (valid until next append/consume). */
uint8_t *iobuf_ptr(struct iobuf *b);
/* Mark n pending bytes as consumed. */
void   iobuf_consume(struct iobuf *b, size_t n);

/* -------------------------------------------------------------------------
 * Portability helpers (Linux / Android / iOS-macOS).
 * ------------------------------------------------------------------------- */

/* Put fd in non-blocking mode. Returns 0 on success, -1 on error. */
int mp_set_nonblock(int fd);

/* Create a self-pipe used to wake a poll() loop from another thread.
 * fds[0] = read end (poll for POLLIN), fds[1] = write end (write 1 byte to
 * wake). Both ends are non-blocking. Returns 0 on success, -1 on error.
 * Avoids eventfd (Linux-only) for portability. */
int mp_make_wakepipe(int fds[2]);

/* Drain all bytes currently readable on a non-blocking wake-pipe read end. */
void mp_drain_wakepipe(int fd);

/* Write one byte to a wake-pipe write end (ignores EAGAIN: a pending byte is
 * already enough to wake the loop). */
void mp_poke_wakepipe(int fd);

#endif
