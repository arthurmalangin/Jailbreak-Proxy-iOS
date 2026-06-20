/*
 * tunneld -- mobproxy VPS-side daemon.
 *
 *   listen :7000  (mTLS)  accepts a single agent
 *   listen :1080  (plain) accepts SOCKS5 clients
 *   listen :7001  (plain) tiny admin HTTP API (token gated)
 *
 * The per-session multiplexing (framing, flow control, non-blocking local I/O)
 * lives in common/mux.c. This file only wires up the listeners, the SOCKS5
 * handshake, the agent authentication, and the admin API.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <openssl/ssl.h>
#include <openssl/err.h>

#include "../common/frame.h"
#include "../common/log.h"
#include "../common/mux.h"
#include "../common/tls.h"

#define DEFAULT_AGENT_PORT  7000
#define DEFAULT_SOCKS_PORT  1080
#define DEFAULT_ADMIN_PORT  7001

/* Current agent session (one at a time). Protected by g_mux_mu. */
static struct mux        *g_mux = NULL;
static pthread_mutex_t    g_mux_mu = PTHREAD_MUTEX_INITIALIZER;

#define MP_SESSION_STALE_SECS 12   /* agent PINGs every 5s -> 12s = 2+ missed  */
#define MP_GRACE_WINDOW_SECS  10   /* how long a client waits for a (re)connect */

/* Rotation state (global, fire-and-forget). */
#define ROTATE_PENDING_TIMEOUT 60
static pthread_mutex_t g_rotate_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_rotate_pending = 0;
static time_t          g_rotate_start_time = 0;
static char            g_rotate_result[256];

/* Configuration loaded at boot. */
static const char *opt_cert, *opt_key, *opt_ca;
static const char *opt_socks_user, *opt_socks_pass;
static const char *opt_agent_token, *opt_admin_token;
static int opt_agent_port = DEFAULT_AGENT_PORT;
static int opt_socks_port = DEFAULT_SOCKS_PORT;
static int opt_admin_port = DEFAULT_ADMIN_PORT;
static const char *opt_agent_bind = "0.0.0.0";
static const char *opt_socks_bind = "0.0.0.0";
static const char *opt_admin_bind = "127.0.0.1";

/* -------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------- */

static void enable_keepalive(int fd)
{
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    /* Disable Nagle on the tunnel: multiplexed frames must not be delayed. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int idle = 30;  setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 10; setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
    int cnt = 3;    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
#ifdef TCP_USER_TIMEOUT
    int u = 60000;  setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &u, sizeof(u));
#endif
}

static int tcp_listen(const char *bind_addr, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { LOGE("socket: %s", strerror(errno)); return -1; }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        LOGE("inet_pton(%s) failed", bind_addr); close(fd); return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        LOGE("bind :%d : %s", port, strerror(errno)); close(fd); return -1;
    }
    if (listen(fd, 1024) < 0) {
        LOGE("listen :%d : %s", port, strerror(errno)); close(fd); return -1;
    }
    LOGI("listening on %s:%d", bind_addr, port);
    return fd;
}

static ssize_t recv_full(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r;
        do { r = recv(fd, p + got, n - got, 0); } while (r < 0 && errno == EINTR);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int send_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r;
        do { r = send(fd, p + sent, n - sent, MSG_NOSIGNAL); } while (r < 0 && errno == EINTR);
        if (r <= 0) return -1;
        sent += (size_t)r;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * SOCKS5 handshake (runs in a short-lived per-accept thread)
 * ------------------------------------------------------------------------- */

static int socks5_handshake(int fd, char *out_host, uint16_t *out_port)
{
    uint8_t buf[262];

    if (recv_full(fd, buf, 2) < 0) return -1;
    if (buf[0] != 0x05) return -1;
    uint8_t nmethods = buf[1];
    if (nmethods == 0) return -1;
    if (recv_full(fd, buf, nmethods) < 0) return -1;

    int auth_required = (opt_socks_user && opt_socks_pass);
    int chosen = 0xFF;
    for (uint8_t i = 0; i < nmethods; i++) {
        if (auth_required) { if (buf[i] == 0x02) { chosen = 0x02; break; } }
        else               { if (buf[i] == 0x00) { chosen = 0x00; break; } }
    }
    uint8_t reply_method[2] = { 0x05, (uint8_t)chosen };
    if (send_full(fd, reply_method, 2) < 0) return -1;
    if (chosen == 0xFF) return -1;

    if (chosen == 0x02) {
        uint8_t hdr[2];
        if (recv_full(fd, hdr, 2) < 0) return -1;
        if (hdr[0] != 0x01) return -1;
        uint8_t ulen = hdr[1];
        char user[256], pass[256];
        if (ulen == 0 || recv_full(fd, user, ulen) < 0) return -1;
        user[ulen] = 0;
        uint8_t plen_b;
        if (recv_full(fd, &plen_b, 1) < 0) return -1;
        if (plen_b == 0 || recv_full(fd, pass, plen_b) < 0) return -1;
        pass[plen_b] = 0;

        int ok = (strcmp(user, opt_socks_user) == 0) &&
                 (strcmp(pass, opt_socks_pass) == 0);
        uint8_t auth_reply[2] = { 0x01, (uint8_t)(ok ? 0x00 : 0x01) };
        if (send_full(fd, auth_reply, 2) < 0) return -1;
        if (!ok) return -1;
    }

    uint8_t req[4];
    if (recv_full(fd, req, 4) < 0) return -1;
    if (req[0] != 0x05 || req[1] != 0x01) {
        uint8_t r[10] = {0x05, 0x07, 0x00, 0x01, 0,0,0,0, 0,0};
        send_full(fd, r, 10);
        return -1;
    }
    char host[256] = {0};
    switch (req[3]) {
    case 0x01: {
        uint8_t ip[4]; if (recv_full(fd, ip, 4) < 0) return -1;
        snprintf(host, sizeof(host), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
        break;
    }
    case 0x03: {
        uint8_t l; if (recv_full(fd, &l, 1) < 0) return -1;
        if (l == 0 || recv_full(fd, host, l) < 0) return -1;
        host[l] = 0;
        break;
    }
    case 0x04: {
        uint8_t ip[16]; if (recv_full(fd, ip, 16) < 0) return -1;
        char tmp[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, ip, tmp, sizeof(tmp));
        snprintf(host, sizeof(host), "%s", tmp);
        break;
    }
    default:
        return -1;
    }
    uint8_t portb[2];
    if (recv_full(fd, portb, 2) < 0) return -1;
    *out_port = ((uint16_t)portb[0] << 8) | portb[1];
    snprintf(out_host, 256, "%s", host);
    return 0;
}

static int socks5_send_reply(int fd, uint8_t rep)
{
    uint8_t r[10] = { 0x05, rep, 0x00, 0x01, 0,0,0,0, 0,0 };
    return send_full(fd, r, 10);
}

/* -------------------------------------------------------------------------
 * Per-client worker: SOCKS5 handshake, then hand the fd to the engine.
 * ------------------------------------------------------------------------- */

struct client_args { int client_fd; };

static void *client_thread(void *arg)
{
    struct client_args *ca = (struct client_args *)arg;
    int cfd = ca->client_fd;
    free(ca);

    /* Bound the SOCKS handshake so a stuck client can't hold a worker thread. */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char host[256] = {0};
    uint16_t port = 0;
    if (socks5_handshake(cfd, host, &port) < 0) {
        close(cfd);
        return NULL;
    }

    /* Reset to blocking-with-no-timeout; the engine sets the fd non-blocking. */
    tv.tv_sec = 0; tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Resolve a live session within the grace window, then post the client.
     * We hold g_mux_mu only during the (O(1)) post, so the session cannot be
     * freed under us. */
    for (int i = 0; i < MP_GRACE_WINDOW_SECS * 4; i++) {
        pthread_mutex_lock(&g_mux_mu);
        struct mux *m = g_mux;
        int live = m && mux_idle_secs(m) <= MP_SESSION_STALE_SECS;
        if (live) {
            mux_post_new_client(m, cfd, host, port);  /* takes ownership of cfd */
            pthread_mutex_unlock(&g_mux_mu);
            return NULL;
        }
        pthread_mutex_unlock(&g_mux_mu);
        usleep(250 * 1000);
    }

    LOGW("socks: no live agent after grace window, dropping %s:%u", host, port);
    socks5_send_reply(cfd, 0x01);
    close(cfd);
    return NULL;
}

static void *socks5_listener(void *arg)
{
    int lfd = *(int *)arg;
    free(arg);
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EMFILE || errno == ENFILE) {
                LOGW("socks accept: %s (fd exhaustion, retrying in 1s)", strerror(errno));
                sleep(1);
                continue;
            }
            LOGE("socks accept: %s", strerror(errno));
            break;
        }
        struct client_args *ca = calloc(1, sizeof(*ca));
        ca->client_fd = cfd;
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, ca) != 0) {
            close(cfd); free(ca); continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Admin HTTP listener (status + rotate)
 * ------------------------------------------------------------------------- */

static void admin_write(int fd, const char *status, const char *body)
{
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
        "HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
        status, strlen(body), body);
    send_full(fd, buf, n);
}

static int header_match(const char *line, const char *name, const char **out_value)
{
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) != 0) return 0;
    if (line[n] != ':') return 0;
    const char *v = line + n + 1;
    while (*v == ' ' || *v == '\t') v++;
    *out_value = v;
    return 1;
}

static int query_param(const char *qs, const char *name,
                       char *out_buf, size_t out_cap)
{
    if (!qs || !name || !out_buf || out_cap == 0) return 0;
    size_t nl = strlen(name);
    const char *p = qs;
    while (*p) {
        const char *eq = strchr(p, '=');
        const char *amp = strchr(p, '&');
        if (!eq) break;
        size_t kl = (size_t)(eq - p);
        if (kl == nl && memcmp(p, name, nl) == 0) {
            const char *vstart = eq + 1;
            const char *vend = amp ? amp : vstart + strlen(vstart);
            size_t vl = (size_t)(vend - vstart);
            if (vl >= out_cap) vl = out_cap - 1;
            memcpy(out_buf, vstart, vl);
            out_buf[vl] = 0;
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static void handle_rotate(int cfd)
{
    pthread_mutex_lock(&g_rotate_mu);
    time_t now = time(NULL);
    int already = g_rotate_pending &&
                  (now - g_rotate_start_time) < ROTATE_PENDING_TIMEOUT;
    if (already) {
        pthread_mutex_unlock(&g_rotate_mu);
        admin_write(cfd, "200 OK",
            "{\"success\":false,\"reason\":\"proxy already in rotate\"}");
        return;
    }
    pthread_mutex_unlock(&g_rotate_mu);

    /* Send ROTATE on the live session, holding g_mux_mu so it isn't freed. */
    pthread_mutex_lock(&g_mux_mu);
    struct mux *m = g_mux;
    int sent = 0;
    if (m && mux_idle_secs(m) <= MP_SESSION_STALE_SECS) {
        mux_send_ctrl(m, MP_T_ROTATE, NULL, 0);
        sent = 1;
    }
    pthread_mutex_unlock(&g_mux_mu);

    if (!sent) {
        admin_write(cfd, "200 OK",
            "{\"success\":false,\"reason\":\"no agent connected\"}");
        return;
    }

    pthread_mutex_lock(&g_rotate_mu);
    g_rotate_pending = 1;
    g_rotate_start_time = time(NULL);
    g_rotate_result[0] = 0;
    pthread_mutex_unlock(&g_rotate_mu);

    admin_write(cfd, "200 OK", "{\"success\":true}");
}

static void handle_status(int cfd)
{
    pthread_mutex_lock(&g_mux_mu);
    int connected = (g_mux != NULL) && mux_idle_secs(g_mux) <= MP_SESSION_STALE_SECS;
    pthread_mutex_unlock(&g_mux_mu);
    pthread_mutex_lock(&g_rotate_mu);
    int rotating = g_rotate_pending;
    pthread_mutex_unlock(&g_rotate_mu);
    char body[160];
    snprintf(body, sizeof(body),
        "{\"agent_connected\":%s,\"rotating\":%s}",
        connected ? "true" : "false",
        rotating ? "true" : "false");
    admin_write(cfd, "200 OK", body);
}

static void handle_admin_conn(int cfd)
{
    char buf[2048] = {0};
    ssize_t got = recv(cfd, buf, sizeof(buf) - 1, 0);
    if (got <= 0) { close(cfd); return; }
    buf[got] = 0;

    char *line = strtok(buf, "\r\n");
    if (!line) { close(cfd); return; }
    char method[16] = {0}, full_path[512] = {0};
    sscanf(line, "%15s %511s", method, full_path);

    char *qs = strchr(full_path, '?');
    if (qs) { *qs = 0; qs++; }
    const char *path = full_path;

    int authed = (opt_admin_token == NULL);
    if (qs && opt_admin_token) {
        char tok[256];
        if (query_param(qs, "token", tok, sizeof(tok))) {
            if (strcmp(tok, opt_admin_token) == 0) authed = 1;
        }
    }
    char *l;
    while ((l = strtok(NULL, "\r\n")) != NULL) {
        if (*l == 0) break;
        const char *v;
        if (header_match(l, "X-Auth-Token", &v)) {
            if (opt_admin_token && strcmp(v, opt_admin_token) == 0) authed = 1;
        }
    }
    if (!authed) {
        admin_write(cfd, "401 Unauthorized",
            "{\"success\":false,\"reason\":\"unauthorized\"}");
        close(cfd); return;
    }

    int is_status = (strcmp(path, "/status") == 0 || strcmp(path, "/api/status") == 0);
    int is_rotate = (strcmp(path, "/rotate") == 0 || strcmp(path, "/api/rotate") == 0);
    int is_get  = (strcmp(method, "GET") == 0);
    int is_post = (strcmp(method, "POST") == 0);

    if (is_status && (is_get || is_post)) handle_status(cfd);
    else if (is_rotate && (is_get || is_post)) handle_rotate(cfd);
    else admin_write(cfd, "404 Not Found",
            "{\"success\":false,\"reason\":\"not_found\"}");
    close(cfd);
}

static void *admin_listener(void *arg)
{
    int lfd = *(int *)arg;
    free(arg);
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        handle_admin_conn(cfd);
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Agent acceptance
 * ------------------------------------------------------------------------- */

static void srv_on_open_failed(struct mux *m, uint32_t sid, uint8_t status)
{
    (void)m;
    LOGW("stream %u: agent OPEN failed (status=%u)", sid, status);
}

static void srv_on_rotated(struct mux *m, const char *ip)
{
    (void)m;
    pthread_mutex_lock(&g_rotate_mu);
    snprintf(g_rotate_result, sizeof(g_rotate_result), "%s", ip);
    g_rotate_pending = 0;
    g_rotate_start_time = 0;
    pthread_mutex_unlock(&g_rotate_mu);
    LOGI("agent rotated -> %s", ip[0] ? ip : "(empty)");
}

/* Stop the current session (if any) and wait for its run loop to clear g_mux. */
static void preempt_current_session(void)
{
    pthread_mutex_lock(&g_mux_mu);
    struct mux *old = g_mux;
    pthread_mutex_unlock(&g_mux_mu);
    if (!old) return;
    LOGW("preempting old session");
    mux_stop(old);
    for (int i = 0; i < 50; i++) {
        pthread_mutex_lock(&g_mux_mu);
        int still = (g_mux == old);
        pthread_mutex_unlock(&g_mux_mu);
        if (!still) return;
        usleep(100 * 1000);
    }
    LOGW("preempt timeout, forcing g_mux=NULL");
    pthread_mutex_lock(&g_mux_mu);
    if (g_mux == old) g_mux = NULL;
    pthread_mutex_unlock(&g_mux_mu);
}

static void run_session(SSL *ssl, int agent_fd)
{
    /* HELLO: version u8 + auth_token */
    uint8_t hpay[1 + 256];
    uint32_t sid; uint8_t type; uint16_t hlen;
    if (mp_frame_read(mp_tls_read_cb, ssl, &sid, &type, hpay, sizeof(hpay), &hlen) < 0
        || sid != 0 || type != MP_T_HELLO || hlen < 1) {
        LOGW("agent: bad HELLO");
        goto cleanup;
    }
    if (hpay[0] != MP_PROTO_VERSION) {
        LOGW("agent: protocol version mismatch (got %u, want %u)",
             hpay[0], MP_PROTO_VERSION);
        goto cleanup;
    }
    if (opt_agent_token) {
        size_t tl = strlen(opt_agent_token);
        if (hlen != 1 + tl || memcmp(hpay + 1, opt_agent_token, tl) != 0) {
            LOGW("agent: HELLO token mismatch");
            goto cleanup;
        }
    }
    /* WELCOME: version u8 + session_id u64 */
    uint8_t wpay[1 + 8];
    wpay[0] = MP_PROTO_VERSION;
    uint64_t now = (uint64_t)time(NULL);
    for (int i = 0; i < 8; i++) wpay[1 + i] = (uint8_t)(now >> (56 - 8*i));
    if (mp_frame_write(mp_tls_write_cb, ssl, 0, MP_T_WELCOME, wpay, sizeof(wpay)) < 0)
        goto cleanup;
    LOGI("agent authenticated (proto v%u)", MP_PROTO_VERSION);

    preempt_current_session();

    struct mux_cbs cbs = {
        .on_open_failed = srv_on_open_failed,
        .on_rotated     = srv_on_rotated,
    };
    struct mux *m = mux_new(ssl, agent_fd, MUX_ROLE_SERVER, &cbs);
    if (!m) { LOGE("agent: mux_new failed"); goto cleanup; }

    pthread_mutex_lock(&g_mux_mu);
    g_mux = m;
    pthread_mutex_unlock(&g_mux_mu);

    mux_run(m);  /* blocks until the session ends */

    pthread_mutex_lock(&g_mux_mu);
    if (g_mux == m) g_mux = NULL;
    pthread_mutex_unlock(&g_mux_mu);
    mux_free(m);

cleanup:
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(agent_fd);
}

static SSL_CTX *g_ssl_ctx = NULL;

struct accept_args { int cfd; };

static void *agent_handler_thread(void *arg)
{
    struct accept_args *aa = (struct accept_args *)arg;
    int cfd = aa->cfd;
    free(aa);

    enable_keepalive(cfd);

    /* Bound the TLS handshake + HELLO so a stuck client never hangs a thread. */
    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    SSL *ssl = SSL_new(g_ssl_ctx);
    SSL_set_fd(ssl, cfd);
    if (SSL_accept(ssl) <= 0) {
        LOGW("agent: SSL_accept failed (timeout or bad client)");
        SSL_free(ssl); close(cfd);
        return NULL;
    }

    /* The mux reader/writer use blocking SSL; the keepalives + watchdog take
     * over for liveness, so clear the handshake timeouts. */
    tv.tv_sec = 0; tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    run_session(ssl, cfd);
    return NULL;
}

static void *agent_listener(void *arg)
{
    int lfd = *(int *)arg;
    free(arg);
    g_ssl_ctx = mp_tls_server_ctx(opt_cert, opt_key, opt_ca);
    if (!g_ssl_ctx) { LOGE("tls ctx failed"); return NULL; }
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        struct accept_args *aa = calloc(1, sizeof(*aa));
        aa->cfd = cfd;
        pthread_t t;
        if (pthread_create(&t, NULL, agent_handler_thread, aa) != 0) {
            LOGE("agent: pthread_create failed");
            free(aa); close(cfd); continue;
        }
        pthread_detach(t);
    }
    SSL_CTX_free(g_ssl_ctx);
    g_ssl_ctx = NULL;
    return NULL;
}

/* -------------------------------------------------------------------------
 * Main
 * ------------------------------------------------------------------------- */

static const char *env_or(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return (v && *v) ? v : fallback;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGPIPE, SIG_IGN);

    opt_cert        = env_or("MP_CERT",        "certs/server.crt");
    opt_key         = env_or("MP_KEY",         "certs/server.key");
    opt_ca          = env_or("MP_CA",          "certs/ca.crt");
    opt_socks_user  = env_or("MP_SOCKS_USER",  NULL);
    opt_socks_pass  = env_or("MP_SOCKS_PASS",  NULL);
    opt_agent_token = env_or("MP_AGENT_TOKEN", NULL);
    opt_admin_token = env_or("MP_ADMIN_TOKEN", NULL);

    const char *p;
    if ((p = env_or("MP_AGENT_PORT", NULL))) opt_agent_port = atoi(p);
    if ((p = env_or("MP_SOCKS_PORT", NULL))) opt_socks_port = atoi(p);
    if ((p = env_or("MP_ADMIN_PORT", NULL))) opt_admin_port = atoi(p);
    opt_agent_bind = env_or("MP_AGENT_BIND", opt_agent_bind);
    opt_socks_bind = env_or("MP_SOCKS_BIND", opt_socks_bind);
    opt_admin_bind = env_or("MP_ADMIN_BIND", opt_admin_bind);

    int afd = tcp_listen(opt_agent_bind, opt_agent_port);
    int sfd = tcp_listen(opt_socks_bind, opt_socks_port);
    int dfd = tcp_listen(opt_admin_bind, opt_admin_port);
    if (afd < 0 || sfd < 0 || dfd < 0) return 1;

    pthread_t t1, t2, t3;
    int *p1 = malloc(sizeof(int)); *p1 = afd; pthread_create(&t1, NULL, agent_listener, p1);
    int *p2 = malloc(sizeof(int)); *p2 = sfd; pthread_create(&t2, NULL, socks5_listener, p2);
    int *p3 = malloc(sizeof(int)); *p3 = dfd; pthread_create(&t3, NULL, admin_listener,  p3);

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    pthread_join(t3, NULL);
    return 0;
}
