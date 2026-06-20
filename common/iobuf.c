#include "iobuf.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void iobuf_init(struct iobuf *b)
{
    b->buf = NULL;
    b->cap = 0;
    b->off = 0;
    b->len = 0;
}

void iobuf_free(struct iobuf *b)
{
    free(b->buf);
    b->buf = NULL;
    b->cap = b->off = b->len = 0;
}

/* Ensure there is room for `need` more bytes at the tail, compacting and/or
 * growing as required. */
static int iobuf_reserve(struct iobuf *b, size_t need)
{
    if (b->len + need <= b->cap)
        return 0;

    /* Reclaim the consumed prefix first. */
    size_t pending = b->len - b->off;
    if (b->off > 0) {
        if (pending > 0)
            memmove(b->buf, b->buf + b->off, pending);
        b->off = 0;
        b->len = pending;
        if (b->len + need <= b->cap)
            return 0;
    }

    size_t newcap = b->cap ? b->cap : 4096;
    while (newcap < b->len + need)
        newcap *= 2;
    uint8_t *nb = realloc(b->buf, newcap);
    if (!nb)
        return -1;
    b->buf = nb;
    b->cap = newcap;
    return 0;
}

int iobuf_append(struct iobuf *b, const void *data, size_t len)
{
    if (len == 0)
        return 0;
    if (iobuf_reserve(b, len) < 0)
        return -1;
    memcpy(b->buf + b->len, data, len);
    b->len += len;
    return 0;
}

size_t iobuf_pending(const struct iobuf *b)
{
    return b->len - b->off;
}

uint8_t *iobuf_ptr(struct iobuf *b)
{
    return b->buf + b->off;
}

void iobuf_consume(struct iobuf *b, size_t n)
{
    if (n >= b->len - b->off) {
        b->off = b->len = 0;
        return;
    }
    b->off += n;
    /* Reset to the start when everything is consumed or the consumed prefix
     * grows large, to keep memmove costs amortised. */
    if (b->off == b->len) {
        b->off = b->len = 0;
    } else if (b->off > 65536 && b->off * 2 > b->cap) {
        size_t pending = b->len - b->off;
        memmove(b->buf, b->buf + b->off, pending);
        b->off = 0;
        b->len = pending;
    }
}

int mp_set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    if (fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;
    return 0;
}

int mp_make_wakepipe(int fds[2])
{
    if (pipe(fds) < 0)
        return -1;
    if (mp_set_nonblock(fds[0]) < 0 || mp_set_nonblock(fds[1]) < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    return 0;
}

void mp_drain_wakepipe(int fd)
{
    uint8_t tmp[256];
    ssize_t n;
    do {
        n = read(fd, tmp, sizeof(tmp));
    } while (n > 0);
}

void mp_poke_wakepipe(int fd)
{
    uint8_t one = 1;
    ssize_t n;
    do {
        n = write(fd, &one, 1);
    } while (n < 0 && errno == EINTR);
    /* EAGAIN (pipe full) is fine: a wake byte is already pending. */
}
