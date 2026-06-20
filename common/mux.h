#ifndef MOBPROXY_MUX_H
#define MOBPROXY_MUX_H

#include <stdint.h>
#include <openssl/ssl.h>

/* -------------------------------------------------------------------------
 * mux -- the multiplexing engine shared by tunneld (server) and agentd.
 *
 * One TLS session carries N multiplexed streams. The engine runs three
 * long-lived threads per session:
 *
 *   - tunnel_reader : blocking SSL_read loop, decodes frames, posts them to
 *                     the event loop. Never touches local sockets.
 *   - tunnel_writer : the ONLY thread that calls SSL_write, draining an
 *                     outbound frame queue. A slow uplink blocks only itself.
 *   - event_loop    : poll() over all local (non-blocking) sockets + a wake
 *                     pipe. Sole owner of stream state and local fds, so local
 *                     I/O never blocks the tunnel and there are no fd races.
 *
 * Per-stream flow control (credits / WINDOW_UPDATE) bounds memory and
 * propagates backpressure end to end.
 * ------------------------------------------------------------------------- */

typedef enum {
    MUX_ROLE_SERVER,  /* tunneld: receives SOCKS clients, sends OPEN */
    MUX_ROLE_AGENT    /* agentd: receives OPEN, connects to targets */
} mux_role_t;

struct mux;

struct mux_cbs {
    void *user;

    /* AGENT: open a connection to host:port for stream `sid`. Must NOT block
     * the loop: kick off async work (e.g. a worker thread that does
     * getaddrinfo + non-blocking connect) and later call
     * mux_post_connect_result(). Return 0 if accepted, -1 to reject now
     * (engine sends OPEN_ACK error). */
    int  (*open_remote)(struct mux *m, uint32_t sid,
                        const char *host, uint16_t port);

    /* AGENT: ROTATE received on the control stream. */
    void (*on_rotate)(struct mux *m);

    /* SERVER: agent answered OPEN_ACK with a non-zero status for `sid`.
     * The engine already queued the SOCKS failure reply; this is for logs. */
    void (*on_open_failed)(struct mux *m, uint32_t sid, uint8_t status);

    /* SERVER: ROTATED received from the agent (NUL-terminated ip string). */
    void (*on_rotated)(struct mux *m, const char *ip);
};

/* Create an engine around an established, authenticated TLS session.
 * `tunnel_fd` is the underlying socket (used to unblock the reader on stop).
 * Does not take ownership of `ssl`/`tunnel_fd`; the caller frees them after
 * mux_run() returns and mux_free() is called. */
struct mux *mux_new(SSL *ssl, int tunnel_fd, mux_role_t role,
                    const struct mux_cbs *cbs);

/* Start reader+writer threads and run the event loop in the calling thread.
 * Returns when the session ends (tunnel dead / mux_stop). */
void mux_run(struct mux *m);

/* Release the owner's reference. Call after mux_run() has returned. The engine
 * is freed once any in-flight detached workers also release their references. */
void mux_free(struct mux *m);

/* Reference counting for detached worker threads (e.g. the agent's async
 * connect/rotate threads) that may outlive the session: take a reference
 * BEFORE spawning the worker, and mux_unref() when it is completely done
 * touching the mux, so the engine stays valid until every worker is done. */
void mux_ref(struct mux *m);
void mux_unref(struct mux *m);

/* Ask the session to stop. Thread-safe and idempotent. */
void mux_stop(struct mux *m);

/* Seconds since the last frame was received from the peer (liveness). */
long mux_idle_secs(struct mux *m);

/* SERVER: hand a freshly accepted + SOCKS5-handshaked client to the engine.
 * Takes ownership of client_fd. Thread-safe. Returns 0 ok, -1 on error. */
int mux_post_new_client(struct mux *m, int client_fd,
                        const char *host, uint16_t port);

/* AGENT: report the async connect result for stream `sid`.
 * fd >= 0 : connected (non-blocking) socket, ownership passed to engine.
 * fd <  0 : connect failed. Thread-safe. */
int mux_post_connect_result(struct mux *m, uint32_t sid, int fd);

/* Enqueue a control-stream frame (e.g. ROTATE). Thread-safe. The caller must
 * ensure `m` stays valid for the duration of the call. */
int mux_send_ctrl(struct mux *m, uint8_t type, const void *payload, uint16_t len);

#endif
