/*
 * mux.c -- multiplexing engine (see mux.h for the high-level design).
 *
 * Threads:
 *   reader  -> decodes frames, pushes events to the loop (inbound queue)
 *   writer  -> drains the outbound frame queue via SSL_write (sole writer)
 *   loop    -> poll() over local non-blocking sockets, owns all stream state
 *
 * Flow control: each stream has a send credit (`send_window`). DATA may only
 * be emitted while credit remains; credit is replenished by WINDOW_UPDATE,
 * which the peer sends once it has written received bytes to its local socket.
 * This bounds buffered memory per stream and keeps streams independent.
 */

#define _GNU_SOURCE
#include "mux.h"
#include "frame.h"
#include "iobuf.h"
#include "log.h"
#include "tls.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ---- tunables ---------------------------------------------------------- */
#define MUX_MAX_STREAMS        4096
/* Per-stream initial flow-control credit. Tunable at runtime via
 * MP_FC_WINDOW_KIB (must match on both ends). */
#define MUX_DEFAULT_WINDOW_KIB 1024           /* 1 MiB */
#define MUX_READ_CHUNK         16384          /* <= MP_FRAME_MAX_PAYLOAD */
#define MUX_GLOBAL_OUT_CAP     (32 * 1024 * 1024) /* backstop on queued bytes */
#define MUX_READS_PER_TICK     8              /* recv() calls per fd per loop  */
#define MUX_POLL_TIMEOUT_MS    1000
#define MUX_PING_SECS          5
#define MUX_WATCHDOG_SECS      12
#define MUX_HASH_BUCKETS       8192           /* power of two */

/* ---- stream ------------------------------------------------------------ */
struct stream {
    uint32_t id;            /* 0 = free slot */
    int      fd;            /* local socket; -1 while an agent open is pending */
    struct iobuf out;       /* bytes to write to the local fd (peer -> local) */
    long     send_window;   /* credit to send DATA (local -> peer) */
    size_t   to_credit;     /* bytes written to local, not yet credited back   */
    int      established;   /* local fd ready for I/O */
    int      local_read_eof;/* local socket EOF on read (we sent CLOSE) */
    int      peer_eof;      /* peer sent CLOSE (no more inbound DATA) */
    int      did_shutwr;    /* we shutdown(SHUT_WR) the local fd */
    int      hnext;         /* hash chain (index or -1) */
};

/* ---- events (reader/external -> loop) ---------------------------------- */
enum mux_ev_kind { MEV_FRAME, MEV_NEW_CLIENT, MEV_CONNECT_RESULT, MEV_STOP };

struct mux_event {
    enum mux_ev_kind kind;
    uint32_t sid;
    uint8_t  ftype;
    uint8_t *payload;       /* FRAME: owned, freed by loop */
    uint16_t len;
    int      fd;            /* NEW_CLIENT / CONNECT_RESULT */
    uint16_t port;          /* NEW_CLIENT */
    char     host[256];     /* NEW_CLIENT */
    struct mux_event *next;
};

/* ---- outbound frames (loop -> writer) ----------------------------------
 * We store the fully-encoded wire bytes (header + payload) so the writer
 * emits each frame as a SINGLE SSL_write -> one TLS record per frame, instead
 * of one record for the 7-byte header and another for the payload (which adds
 * overhead and interacts badly with Nagle). */
struct out_frame {
    uint8_t *wire;          /* owned, freed by writer: [7B header][payload] */
    size_t   wlen;
    struct out_frame *next;
};

struct mux {
    SSL *ssl;
    int  tunnel_fd;
    mux_role_t role;
    struct mux_cbs cbs;

    pthread_t reader_th, writer_th;
    int reader_started, writer_started;

    volatile int stop;

    /* Refcount: 1 for the owner (mux_run/mux_free) plus 1 per detached worker
     * (agent connect/rotate threads). The struct is freed only when it reaches
     * 0, so a worker may safely outlive the session. tunnel_shutdown guards a
     * one-shot shutdown of the tunnel fd. */
    pthread_mutex_t ref_mu;
    int refcount;
    int tunnel_shutdown;

    /* liveness */
    volatile time_t last_recv;

    /* wake pipe for the event loop */
    int wake[2];

    /* inbound event queue (reader/external -> loop) */
    pthread_mutex_t evq_mu;
    struct mux_event *evq_head, *evq_tail;

    /* outbound frame queue (loop -> writer) */
    pthread_mutex_t outq_mu;
    pthread_cond_t  outq_cv;
    struct out_frame *outq_head, *outq_tail;
    size_t outq_bytes;

    /* streams (owned by the loop thread only) */
    struct stream streams[MUX_MAX_STREAMS];
    int hbuckets[MUX_HASH_BUCKETS];
    int free_list[MUX_MAX_STREAMS];
    int free_top;
    int global_paused;
    uint32_t next_sid;       /* SERVER: stream id allocator */
    long init_window;        /* per-stream initial flow-control window */

    /* poll scratch (loop thread only) */
    struct pollfd *pfds;
    int           *pfd_stream;   /* pollfd index -> stream index (or -1) */
};

/* ========================================================================
 * Outbound queue / writer
 * ===================================================================== */

static int out_enqueue(struct mux *m, uint32_t sid, uint8_t type,
                       const void *data, uint16_t len)
{
    struct out_frame *f = calloc(1, sizeof(*f));
    if (!f) return -1;
    f->wlen = MP_FRAME_HEADER_LEN + len;
    f->wire = malloc(f->wlen);
    if (!f->wire) { free(f); return -1; }
    mp_frame_encode_header(f->wire, sid, type, len);
    if (len > 0) memcpy(f->wire + MP_FRAME_HEADER_LEN, data, len);

    pthread_mutex_lock(&m->outq_mu);
    if (m->outq_tail) m->outq_tail->next = f;
    else              m->outq_head = f;
    m->outq_tail = f;
    m->outq_bytes += f->wlen;
    pthread_cond_signal(&m->outq_cv);
    pthread_mutex_unlock(&m->outq_mu);
    return 0;
}

static size_t out_bytes(struct mux *m)
{
    pthread_mutex_lock(&m->outq_mu);
    size_t b = m->outq_bytes;
    pthread_mutex_unlock(&m->outq_mu);
    return b;
}

/* Write a full buffer to the TLS session (one TLS record for the whole
 * frame; loops only on partial SSL_write). */
static int tls_write_full(SSL *ssl, const uint8_t *p, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = mp_tls_write_cb(ssl, p + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void *writer_main(void *arg)
{
    struct mux *m = arg;
    for (;;) {
        pthread_mutex_lock(&m->outq_mu);
        while (!m->outq_head && !m->stop)
            pthread_cond_wait(&m->outq_cv, &m->outq_mu);
        if (m->stop && !m->outq_head) {
            pthread_mutex_unlock(&m->outq_mu);
            break;
        }
        struct out_frame *f = m->outq_head;
        m->outq_head = f->next;
        if (!m->outq_head) m->outq_tail = NULL;
        m->outq_bytes -= f->wlen;
        int drained_empty = (m->outq_head == NULL);
        pthread_mutex_unlock(&m->outq_mu);

        int rc = tls_write_full(m->ssl, f->wire, f->wlen);
        free(f->wire);
        free(f);
        if (rc < 0) {
            LOGW("mux: tunnel write failed, stopping session");
            mux_stop(m);
            break;
        }
        /* When the queue empties, nudge the loop so it can lift a global
         * backpressure pause promptly. */
        if (drained_empty)
            mp_poke_wakepipe(m->wake[1]);
    }
    /* Drain anything left so we don't leak on teardown. */
    pthread_mutex_lock(&m->outq_mu);
    struct out_frame *f = m->outq_head;
    m->outq_head = m->outq_tail = NULL;
    m->outq_bytes = 0;
    pthread_mutex_unlock(&m->outq_mu);
    while (f) { struct out_frame *n = f->next; free(f->wire); free(f); f = n; }
    return NULL;
}

/* ========================================================================
 * Inbound event queue
 * ===================================================================== */

static int ev_push(struct mux *m, struct mux_event *e)
{
    e->next = NULL;
    pthread_mutex_lock(&m->evq_mu);
    if (m->evq_tail) m->evq_tail->next = e;
    else             m->evq_head = e;
    m->evq_tail = e;
    pthread_mutex_unlock(&m->evq_mu);
    mp_poke_wakepipe(m->wake[1]);
    return 0;
}

static struct mux_event *ev_pop_all(struct mux *m)
{
    pthread_mutex_lock(&m->evq_mu);
    struct mux_event *h = m->evq_head;
    m->evq_head = m->evq_tail = NULL;
    pthread_mutex_unlock(&m->evq_mu);
    return h;
}

/* ========================================================================
 * Reader
 * ===================================================================== */

static void *reader_main(void *arg)
{
    struct mux *m = arg;
    uint8_t *payload = malloc(MP_FRAME_MAX_PAYLOAD);
    if (!payload) { mux_stop(m); return NULL; }

    while (!m->stop) {
        uint32_t sid; uint8_t type; uint16_t len;
        int rc = mp_frame_read(mp_tls_read_cb, m->ssl, &sid, &type,
                               payload, MP_FRAME_MAX_PAYLOAD, &len);
        if (rc < 0) {
            if (!m->stop) LOGW("mux: tunnel read closed/error");
            break;
        }
        m->last_recv = time(NULL);

        struct mux_event *e = calloc(1, sizeof(*e));
        if (!e) break;
        e->kind = MEV_FRAME;
        e->sid = sid;
        e->ftype = type;
        e->len = len;
        if (len > 0) {
            e->payload = malloc(len);
            if (!e->payload) { free(e); break; }
            memcpy(e->payload, payload, len);
        }
        ev_push(m, e);
    }
    free(payload);
    mux_stop(m);
    return NULL;
}

/* ========================================================================
 * Stream table (loop thread only)
 * ===================================================================== */

static void streams_init(struct mux *m)
{
    for (int i = 0; i < MUX_HASH_BUCKETS; i++) m->hbuckets[i] = -1;
    for (int i = 0; i < MUX_MAX_STREAMS; i++) {
        m->streams[i].id = 0;
        m->streams[i].hnext = -1;
        m->free_list[i] = MUX_MAX_STREAMS - 1 - i; /* arbitrary order */
    }
    m->free_top = MUX_MAX_STREAMS;
}

static struct stream *stream_alloc(struct mux *m, uint32_t id)
{
    if (m->free_top == 0) return NULL;
    int idx = m->free_list[--m->free_top];
    struct stream *s = &m->streams[idx];
    memset(s, 0, sizeof(*s));
    s->id = id;
    s->fd = -1;
    s->send_window = m->init_window;
    iobuf_init(&s->out);
    int b = id & (MUX_HASH_BUCKETS - 1);
    s->hnext = m->hbuckets[b];
    m->hbuckets[b] = idx;
    return s;
}

static struct stream *stream_find(struct mux *m, uint32_t id)
{
    if (id == 0) return NULL;
    int b = id & (MUX_HASH_BUCKETS - 1);
    for (int i = m->hbuckets[b]; i != -1; i = m->streams[i].hnext)
        if (m->streams[i].id == id) return &m->streams[i];
    return NULL;
}

static void stream_destroy(struct mux *m, struct stream *s)
{
    int idx = (int)(s - m->streams);
    int b = s->id & (MUX_HASH_BUCKETS - 1);
    int *pp = &m->hbuckets[b];
    while (*pp != -1) {
        if (*pp == idx) { *pp = s->hnext; break; }
        pp = &m->streams[*pp].hnext;
    }
    if (s->fd >= 0) { shutdown(s->fd, SHUT_RDWR); close(s->fd); }
    iobuf_free(&s->out);
    s->id = 0;
    s->fd = -1;
    s->hnext = -1;
    m->free_list[m->free_top++] = idx;
}

/* ========================================================================
 * Stream helpers
 * ===================================================================== */

/* Disable Nagle on a local socket: deliver small frames (request headers,
 * response tails) without the ~40ms coalescing delay. */
static void set_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

static void send_window_update(struct mux *m, struct stream *s, int force)
{
    if (s->to_credit == 0) return;
    if (!force && (long)s->to_credit < m->init_window / 2) return;
    uint32_t delta = (uint32_t)s->to_credit;
    uint8_t p[4] = { (uint8_t)(delta >> 24), (uint8_t)(delta >> 16),
                     (uint8_t)(delta >> 8), (uint8_t)delta };
    if (out_enqueue(m, s->id, MP_T_WINDOW_UPDATE, p, 4) == 0)
        s->to_credit = 0;
}

/* Try to finalise a stream once both directions are done and `out` is drained. */
static void stream_maybe_finalize(struct mux *m, struct stream *s)
{
    if (iobuf_pending(&s->out) == 0 && s->peer_eof && !s->did_shutwr && s->fd >= 0) {
        /* Inbound finished and flushed: send FIN to the local peer. */
        shutdown(s->fd, SHUT_WR);
        s->did_shutwr = 1;
    }
    if (s->local_read_eof && s->peer_eof && iobuf_pending(&s->out) == 0) {
        send_window_update(m, s, 1);
        stream_destroy(m, s);
    }
}

/* ========================================================================
 * Local socket I/O (loop thread)
 * ===================================================================== */

/* Read from the local socket and forward as DATA frames (bounded by credit).
 * Returns 0 to keep the stream, -1 if the stream was destroyed. */
static int local_readable(struct mux *m, struct stream *s)
{
    if (!s->established || s->local_read_eof) return 0;
    uint8_t buf[MUX_READ_CHUNK];
    for (int i = 0; i < MUX_READS_PER_TICK && s->send_window > 0; i++) {
        size_t want = (size_t)s->send_window;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t n = recv(s->fd, buf, want, 0);
        if (n > 0) {
            if (out_enqueue(m, s->id, MP_T_DATA, buf, (uint16_t)n) < 0) {
                stream_destroy(m, s);
                return -1;
            }
            s->send_window -= n;
            continue;
        }
        if (n == 0) {
            /* Local half-closed: no more DATA from us. */
            s->local_read_eof = 1;
            out_enqueue(m, s->id, MP_T_CLOSE, (uint8_t[]){0}, 1);
            stream_maybe_finalize(m, s);
            return (s->id == 0) ? -1 : 0;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) { i--; continue; }
        /* Hard error. */
        s->local_read_eof = 1;
        out_enqueue(m, s->id, MP_T_CLOSE, (uint8_t[]){1}, 1);
        s->peer_eof = 1; /* tear down fully */
        stream_maybe_finalize(m, s);
        return (s->id == 0) ? -1 : 0;
    }
    return 0;
}

/* Flush buffered inbound bytes to the local socket. */
static int local_writable(struct mux *m, struct stream *s)
{
    if (s->fd < 0) return 0;
    while (iobuf_pending(&s->out) > 0) {
        size_t pend = iobuf_pending(&s->out);
        ssize_t n = send(s->fd, iobuf_ptr(&s->out), pend, MSG_NOSIGNAL);
        if (n > 0) {
            iobuf_consume(&s->out, (size_t)n);
            s->to_credit += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        /* Hard error: drop the stream. */
        s->peer_eof = 1;
        s->local_read_eof = 1;
        stream_destroy(m, s);
        return -1;
    }
    /* Credit the peer for what we drained (more aggressive when fully empty). */
    send_window_update(m, s, iobuf_pending(&s->out) == 0);
    stream_maybe_finalize(m, s);
    return 0;
}

/* ========================================================================
 * Event handling (loop thread)
 * ===================================================================== */

static void handle_new_client(struct mux *m, struct mux_event *e)
{
    /* Server: allocate a stream and ask the agent to OPEN the target. */
    uint32_t sid;
    do { sid = ++m->next_sid; } while (sid == 0);

    struct stream *s = stream_alloc(m, sid);
    if (!s) {
        LOGW("mux: stream table full, dropping client");
        close(e->fd);
        return;
    }
    s->fd = e->fd;
    s->established = 0;       /* wait for OPEN_ACK before talking to the client */
    mp_set_nonblock(s->fd);
    set_nodelay(s->fd);

    size_t hlen = strlen(e->host);
    if (hlen > 255) hlen = 255;
    uint8_t openb[2 + 256];
    openb[0] = (uint8_t)(e->port >> 8);
    openb[1] = (uint8_t)(e->port);
    memcpy(openb + 2, e->host, hlen);
    LOGI("stream %u: CONNECT %s:%u", sid, e->host, e->port);
    if (out_enqueue(m, sid, MP_T_OPEN, openb, (uint16_t)(2 + hlen)) < 0)
        stream_destroy(m, s);
}

static void handle_connect_result(struct mux *m, struct mux_event *e)
{
    /* Agent: a target connection attempt finished. */
    struct stream *s = stream_find(m, e->sid);
    if (!s) {
        if (e->fd >= 0) { shutdown(e->fd, SHUT_RDWR); close(e->fd); }
        return;
    }
    if (e->fd < 0) {
        uint8_t st = 1;
        out_enqueue(m, e->sid, MP_T_OPEN_ACK, &st, 1);
        stream_destroy(m, s);
        return;
    }
    s->fd = e->fd;
    mp_set_nonblock(s->fd);
    set_nodelay(s->fd);
    s->established = 1;
    uint8_t ok = 0;
    out_enqueue(m, e->sid, MP_T_OPEN_ACK, &ok, 1);
    /* Any DATA that arrived before connect is in s->out and flushes next loop. */
}

/* SOCKS5 reply: VER REP RSV ATYP BND.ADDR(4) BND.PORT(2). */
static void queue_socks_reply(struct stream *s, uint8_t rep)
{
    uint8_t r[10] = { 0x05, rep, 0x00, 0x01, 0,0,0,0, 0,0 };
    iobuf_append(&s->out, r, sizeof(r));
}

static void handle_frame(struct mux *m, struct mux_event *e)
{
    switch (e->ftype) {
    case MP_T_OPEN: {
        if (m->role != MUX_ROLE_AGENT || e->len < 3) break;
        uint16_t port = ((uint16_t)e->payload[0] << 8) | e->payload[1];
        char host[256];
        size_t hl = e->len - 2;
        if (hl > sizeof(host) - 1) hl = sizeof(host) - 1;
        memcpy(host, e->payload + 2, hl);
        host[hl] = 0;
        LOGI("OPEN sid=%u host=%s port=%u", e->sid, host, port);
        struct stream *s = stream_alloc(m, e->sid);
        if (!s) {
            uint8_t st = 2;
            out_enqueue(m, e->sid, MP_T_OPEN_ACK, &st, 1);
            break;
        }
        if (m->cbs.open_remote &&
            m->cbs.open_remote(m, e->sid, host, port) < 0) {
            uint8_t st = 1;
            out_enqueue(m, e->sid, MP_T_OPEN_ACK, &st, 1);
            stream_destroy(m, s);
        }
        break;
    }
    case MP_T_OPEN_ACK: {
        if (m->role != MUX_ROLE_SERVER || e->len < 1) break;
        struct stream *s = stream_find(m, e->sid);
        if (!s) break;
        uint8_t status = e->payload[0];
        if (status == 0) {
            s->established = 1;
            queue_socks_reply(s, 0x00);
        } else {
            LOGW("stream %u: OPEN_ACK failed (%u)", e->sid, status);
            queue_socks_reply(s, 0x05);
            s->peer_eof = 1;
            s->local_read_eof = 1;  /* close after the reply flushes */
            if (m->cbs.on_open_failed) m->cbs.on_open_failed(m, e->sid, status);
        }
        break;
    }
    case MP_T_DATA: {
        struct stream *s = stream_find(m, e->sid);
        if (!s) {
            /* Unknown/closed stream: tell the peer to stop. */
            out_enqueue(m, e->sid, MP_T_CLOSE, (uint8_t[]){0}, 1);
            break;
        }
        if (e->len > 0)
            iobuf_append(&s->out, e->payload, e->len);
        break;
    }
    case MP_T_WINDOW_UPDATE: {
        if (e->len < 4) break;
        struct stream *s = stream_find(m, e->sid);
        if (!s) break;
        uint32_t delta = ((uint32_t)e->payload[0] << 24) |
                         ((uint32_t)e->payload[1] << 16) |
                         ((uint32_t)e->payload[2] << 8)  |
                          (uint32_t)e->payload[3];
        s->send_window += (long)delta;
        break;
    }
    case MP_T_CLOSE: {
        struct stream *s = stream_find(m, e->sid);
        if (!s) break;
        s->peer_eof = 1;
        stream_maybe_finalize(m, s);
        break;
    }
    case MP_T_PING:
        out_enqueue(m, e->sid, MP_T_PONG, e->payload, e->len);
        break;
    case MP_T_PONG:
        break;
    case MP_T_ROTATE:
        if (m->role == MUX_ROLE_AGENT && m->cbs.on_rotate)
            m->cbs.on_rotate(m);
        break;
    case MP_T_ROTATED:
        if (m->role == MUX_ROLE_SERVER && m->cbs.on_rotated) {
            char ip[256];
            size_t n = e->len < sizeof(ip) - 1 ? e->len : sizeof(ip) - 1;
            if (n) memcpy(ip, e->payload, n);
            ip[n] = 0;
            m->cbs.on_rotated(m, ip);
        }
        break;
    default:
        LOGW("mux: unexpected frame type 0x%02x sid=%u", e->ftype, e->sid);
        break;
    }
}

static void process_events(struct mux *m)
{
    struct mux_event *e = ev_pop_all(m);
    while (e) {
        struct mux_event *n = e->next;
        switch (e->kind) {
        case MEV_FRAME:          handle_frame(m, e); break;
        case MEV_NEW_CLIENT:     handle_new_client(m, e); break;
        case MEV_CONNECT_RESULT: handle_connect_result(m, e); break;
        case MEV_STOP:           m->stop = 1; break;
        }
        free(e->payload);
        free(e);
        e = n;
    }
}

/* ========================================================================
 * Event loop
 * ===================================================================== */

static void loop_run(struct mux *m)
{
    time_t last_ping = time(NULL);
    m->pfds = calloc(MUX_MAX_STREAMS + 1, sizeof(*m->pfds));
    m->pfd_stream = calloc(MUX_MAX_STREAMS + 1, sizeof(*m->pfd_stream));
    if (!m->pfds || !m->pfd_stream) { mux_stop(m); }

    while (!m->stop) {
        /* Backpressure backstop: if the outbound queue is huge, stop reading
         * local sockets until the writer drains. */
        m->global_paused = (out_bytes(m) > MUX_GLOBAL_OUT_CAP);

        int nf = 0;
        m->pfds[nf].fd = m->wake[0];
        m->pfds[nf].events = POLLIN;
        m->pfd_stream[nf] = -1;
        nf++;

        for (int i = 0; i < MUX_MAX_STREAMS; i++) {
            struct stream *s = &m->streams[i];
            if (s->id == 0 || s->fd < 0) continue;
            short ev = 0;
            if (s->established && !s->local_read_eof &&
                s->send_window > 0 && !m->global_paused)
                ev |= POLLIN;
            if (iobuf_pending(&s->out) > 0)
                ev |= POLLOUT;
            m->pfds[nf].fd = s->fd;
            m->pfds[nf].events = ev; /* POLLHUP/POLLERR reported regardless */
            m->pfds[nf].revents = 0;
            m->pfd_stream[nf] = i;
            nf++;
        }

        int rc = poll(m->pfds, nf, MUX_POLL_TIMEOUT_MS);
        if (rc < 0) {
            if (errno == EINTR) continue;
            LOGE("mux: poll: %s", strerror(errno));
            break;
        }

        if (m->pfds[0].revents & POLLIN) {
            mp_drain_wakepipe(m->wake[0]);
            process_events(m);
        }

        for (int k = 1; k < nf; k++) {
            short re = m->pfds[k].revents;
            if (!re) continue;
            int si = m->pfd_stream[k];
            struct stream *s = &m->streams[si];
            if (s->id == 0) continue;  /* destroyed during this pass */

            if (re & POLLOUT)
                if (local_writable(m, s) < 0) continue;
            if (s->id == 0) continue;
            if (re & POLLIN)
                if (local_readable(m, s) < 0) continue;
            if (s->id == 0) continue;
            if (re & (POLLERR | POLLHUP | POLLNVAL)) {
                /* Flush whatever we can, then drop. */
                if (iobuf_pending(&s->out) > 0) local_writable(m, s);
                if (s->id != 0) {
                    s->peer_eof = 1;
                    s->local_read_eof = 1;
                    out_enqueue(m, s->id, MP_T_CLOSE, (uint8_t[]){0}, 1);
                    stream_destroy(m, s);
                }
            }
        }

        time_t now = time(NULL);
        if (now - m->last_recv > MUX_WATCHDOG_SECS) {
            LOGW("mux: no data for >%ds, ending session", MUX_WATCHDOG_SECS);
            break;
        }
        if (m->role == MUX_ROLE_AGENT && now - last_ping >= MUX_PING_SECS) {
            uint64_t v = (uint64_t)now;
            uint8_t nonce[8];
            for (int i = 0; i < 8; i++) nonce[i] = (uint8_t)(v >> (56 - 8*i));
            out_enqueue(m, MP_CTRL_STREAM, MP_T_PING, nonce, sizeof(nonce));
            last_ping = now;
        }
    }

    /* Teardown: drop every stream (closes local fds, flushes nothing). */
    for (int i = 0; i < MUX_MAX_STREAMS; i++)
        if (m->streams[i].id != 0)
            stream_destroy(m, &m->streams[i]);

    free(m->pfds);
    free(m->pfd_stream);
    m->pfds = NULL;
    m->pfd_stream = NULL;
}

/* ========================================================================
 * Public API
 * ===================================================================== */

struct mux *mux_new(SSL *ssl, int tunnel_fd, mux_role_t role,
                    const struct mux_cbs *cbs)
{
    struct mux *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->ssl = ssl;
    m->tunnel_fd = tunnel_fd;
    m->role = role;
    if (cbs) m->cbs = *cbs;
    m->last_recv = time(NULL);
    pthread_mutex_init(&m->ref_mu, NULL);
    m->refcount = 1;

    long win_kib = MUX_DEFAULT_WINDOW_KIB;
    const char *wenv = getenv("MP_FC_WINDOW_KIB");
    if (wenv && *wenv) {
        long v = atol(wenv);
        if (v >= 64 && v <= 16384) win_kib = v;  /* clamp 64 KiB .. 16 MiB */
    }
    m->init_window = win_kib * 1024;
    pthread_mutex_init(&m->evq_mu, NULL);
    pthread_mutex_init(&m->outq_mu, NULL);
    pthread_cond_init(&m->outq_cv, NULL);
    if (mp_make_wakepipe(m->wake) < 0) {
        free(m);
        return NULL;
    }
    streams_init(m);
    return m;
}

void mux_run(struct mux *m)
{
    if (pthread_create(&m->reader_th, NULL, reader_main, m) == 0)
        m->reader_started = 1;
    if (pthread_create(&m->writer_th, NULL, writer_main, m) == 0)
        m->writer_started = 1;

    loop_run(m);

    mux_stop(m);
    if (m->reader_started) pthread_join(m->reader_th, NULL);
    if (m->writer_started) pthread_join(m->writer_th, NULL);
}

void mux_stop(struct mux *m)
{
    m->stop = 1;
    /* Wake the loop. */
    mp_poke_wakepipe(m->wake[1]);
    /* Wake the writer. */
    pthread_mutex_lock(&m->outq_mu);
    pthread_cond_broadcast(&m->outq_cv);
    pthread_mutex_unlock(&m->outq_mu);
    /* Unblock the reader's SSL_read, exactly once: shut the tunnel fd only on
     * the first stop, while it is still guaranteed valid. */
    pthread_mutex_lock(&m->ref_mu);
    int do_shutdown = !m->tunnel_shutdown;
    m->tunnel_shutdown = 1;
    pthread_mutex_unlock(&m->ref_mu);
    if (do_shutdown && m->tunnel_fd >= 0) shutdown(m->tunnel_fd, SHUT_RDWR);
}

void mux_ref(struct mux *m)
{
    pthread_mutex_lock(&m->ref_mu);
    m->refcount++;
    pthread_mutex_unlock(&m->ref_mu);
}

static void mux_destroy(struct mux *m)
{
    /* Drain leftover events, closing any sockets they still own so a worker
     * that posted after the loop exited doesn't leak an fd. */
    struct mux_event *e = ev_pop_all(m);
    while (e) {
        struct mux_event *n = e->next;
        if ((e->kind == MEV_NEW_CLIENT || e->kind == MEV_CONNECT_RESULT) && e->fd >= 0) {
            shutdown(e->fd, SHUT_RDWR);
            close(e->fd);
        }
        free(e->payload);
        free(e);
        e = n;
    }
    close(m->wake[0]);
    close(m->wake[1]);
    pthread_mutex_destroy(&m->evq_mu);
    pthread_mutex_destroy(&m->outq_mu);
    pthread_cond_destroy(&m->outq_cv);
    pthread_mutex_destroy(&m->ref_mu);
    free(m);
}

void mux_unref(struct mux *m)
{
    if (!m) return;
    pthread_mutex_lock(&m->ref_mu);
    int rc = --m->refcount;
    pthread_mutex_unlock(&m->ref_mu);
    if (rc <= 0) mux_destroy(m);
}

void mux_free(struct mux *m)
{
    /* Release the owner's reference; the struct is freed once the last
     * in-flight worker also releases its reference. */
    mux_unref(m);
}

long mux_idle_secs(struct mux *m)
{
    return (long)(time(NULL) - m->last_recv);
}

int mux_post_new_client(struct mux *m, int client_fd,
                        const char *host, uint16_t port)
{
    if (m->stop) { shutdown(client_fd, SHUT_RDWR); close(client_fd); return -1; }
    struct mux_event *e = calloc(1, sizeof(*e));
    if (!e) { close(client_fd); return -1; }
    e->kind = MEV_NEW_CLIENT;
    e->fd = client_fd;
    e->port = port;
    snprintf(e->host, sizeof(e->host), "%s", host ? host : "");
    return ev_push(m, e);
}

int mux_post_connect_result(struct mux *m, uint32_t sid, int fd)
{
    /* Session already ending: don't touch the event queue (the loop is gone);
     * just drop the freshly-connected socket. */
    if (m->stop) { if (fd >= 0) { shutdown(fd, SHUT_RDWR); close(fd); } return -1; }
    struct mux_event *e = calloc(1, sizeof(*e));
    if (!e) { if (fd >= 0) close(fd); return -1; }
    e->kind = MEV_CONNECT_RESULT;
    e->sid = sid;
    e->fd = fd;
    return ev_push(m, e);
}

int mux_send_ctrl(struct mux *m, uint8_t type, const void *payload, uint16_t len)
{
    return out_enqueue(m, MP_CTRL_STREAM, type, payload, len);
}
