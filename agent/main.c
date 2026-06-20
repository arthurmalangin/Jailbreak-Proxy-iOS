/*
 * agentd -- mobproxy on-device agent.
 *
 * One outbound mTLS connection to tunneld:7000. The multiplexing core
 * (framing, flow control, non-blocking I/O) lives in common/mux.c. This file
 * handles connecting/authenticating the tunnel, opening target connections
 * (asynchronously, off the event loop), and IP rotation.
 *
 * Portable: Linux (Android NDK), iOS (palera1n/checkra1n), plain Linux.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Apple portability shims */
#ifdef __APPLE__
#ifndef TCP_KEEPIDLE
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#include <CoreFoundation/CoreFoundation.h>
typedef int      IOReturn;
typedef uint32_t IOPMAssertionID;
typedef uint32_t IOPMAssertionLevel;
#define kIOPMAssertionLevelOn 255
#define kIOReturnSuccess 0
extern IOReturn IOPMAssertionCreateWithName(CFStringRef AssertionType,
                                            IOPMAssertionLevel AssertionLevel,
                                            CFStringRef Name,
                                            IOPMAssertionID *AssertionID);
#endif

#include <openssl/ssl.h>

#include "../common/frame.h"
#include "../common/log.h"
#include "../common/mux.h"
#include "../common/tls.h"

/* Prevent deep-sleep from freezing the daemon on iOS (IOPMAssertion). */
static void acquire_nosleep(void)
{
#ifdef __APPLE__
    IOPMAssertionID aid = 0;
    IOReturn rc = IOPMAssertionCreateWithName(
        CFSTR("PreventUserIdleSystemSleep"),
        kIOPMAssertionLevelOn,
        CFSTR("mobproxy agentd"),
        &aid);
    if (rc == kIOReturnSuccess)
        LOGI("nosleep: power assertion acquired (id=%u)", (unsigned)aid);
    else
        LOGW("nosleep: assertion failed (rc=0x%x)", rc);
#endif
}

/* Rotation result survives reconnects: cycling mobile data kills the tunnel
 * between ROTATE and ROTATED, so we stash it and flush on the next session. */
static pthread_mutex_t g_rotate_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_rotate_result[256];
static int             g_rotate_has_result = 0;

static const char *opt_server_host;
static int opt_server_port = 7000;
static const char *opt_cert, *opt_key, *opt_ca;
static const char *opt_token;
static const char *opt_bind_if;
static const char *opt_rotate_cmd;
static int opt_reconnect_secs = 2;

/* -------------------------------------------------------------------------
 * Outbound TCP connect, optionally bound to a specific interface.
 * Returns a CONNECTED, NON-BLOCKING fd (ready to hand to the mux), or -1.
 * ------------------------------------------------------------------------- */

static void bind_to_iface(int fd, const char *ifname)
{
    if (!ifname || !*ifname) return;
#if defined(__APPLE__)
    unsigned int idx = if_nametoindex(ifname);
    if (idx == 0) { LOGD("if_nametoindex(%s): unknown iface", ifname); return; }
    if (setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof(idx)) < 0)
        LOGD("IP_BOUND_IF(%s): %s (non-fatal)", ifname, strerror(errno));
#elif defined(SO_BINDTODEVICE)
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname, (socklen_t)strlen(ifname)) < 0)
        LOGD("SO_BINDTODEVICE(%s): %s (non-fatal)", ifname, strerror(errno));
#else
    (void)fd;
#endif
}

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

/* Connect timeout per address. Short so a dead address (e.g. an unreachable
 * IPv6 on a carrier without working v6) fails fast and we move to the next,
 * instead of stalling each connection ~10s+. */
#define MP_CONNECT_TIMEOUT_SECS 5
#define MP_TUNNEL_CONNECT_TIMEOUT_SECS 8

/* Non-blocking connect with an explicit timeout (portable: blocking connect
 * ignores SO_SNDTIMEO on Darwin and would hang ~75s on flaky 4G). */
static int connect_addr(int family, int socktype, int protocol,
                        const struct sockaddr *sa, socklen_t salen,
                        const char *ifname, int timeout_secs)
{
    int fd = socket(family, socktype, protocol);
    if (fd < 0) return -1;
    bind_to_iface(fd, ifname);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    int cr = connect(fd, sa, salen);
    if (cr != 0) {
        if (errno != EINPROGRESS) { close(fd); return -1; }
        fd_set wf; FD_ZERO(&wf); FD_SET(fd, &wf);
        struct timeval tv = { .tv_sec = timeout_secs, .tv_usec = 0 };
        int sel = select(fd + 1, NULL, &wf, NULL, &tv);
        if (sel <= 0) { close(fd); return -1; }
        int soerr = 0; socklen_t sl = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr != 0) { close(fd); return -1; }
    }
    /* Leave the socket non-blocking: the mux event loop expects that. */
    return fd;
}

static int connect_one(struct addrinfo *p, const char *ifname, int timeout_secs)
{
    return connect_addr(p->ai_family, p->ai_socktype, p->ai_protocol,
                        p->ai_addr, p->ai_addrlen, ifname, timeout_secs);
}

/* -------------------------------------------------------------------------
 * Resolved-address cache.
 *
 * Caches getaddrinfo() results (short TTL) to save a DNS round-trip on repeated
 * connections to the same host, and orders IPv4 before IPv6 by default (mobile
 * data behind CGNAT is typically IPv4-only). Set MP_PREFER_IPV6=1 to keep the
 * resolver's native ordering.
 * ------------------------------------------------------------------------- */
#define MP_DNS_TTL_SECS    60
#define MP_DNS_CACHE_SIZE  64
#define MP_MAX_ADDRS       8

struct dns_addr {
    int family, socktype, protocol;
    socklen_t addrlen;
    struct sockaddr_storage addr;
};
struct dns_entry {
    char key[320];
    struct dns_addr a[MP_MAX_ADDRS];
    int  n;
    time_t expiry;
};
static struct dns_entry g_dns[MP_DNS_CACHE_SIZE];
static pthread_mutex_t  g_dns_mu = PTHREAD_MUTEX_INITIALIZER;

static int dns_prefer_ipv6(void)
{
    const char *v = getenv("MP_PREFER_IPV6");
    return (v && *v && strcmp(v, "0") != 0);
}

/* Resolve host:port into `out` (IPv4 first by default). Returns count, or -1. */
static int resolve_cached(const char *host, uint16_t port,
                          struct dns_addr *out, int out_max)
{
    char key[320];
    snprintf(key, sizeof(key), "%s:%u", host, port);
    time_t now = time(NULL);

    pthread_mutex_lock(&g_dns_mu);
    for (int i = 0; i < MP_DNS_CACHE_SIZE; i++) {
        if (g_dns[i].n > 0 && g_dns[i].expiry > now &&
            strcmp(g_dns[i].key, key) == 0) {
            int n = g_dns[i].n < out_max ? g_dns[i].n : out_max;
            memcpy(out, g_dns[i].a, n * sizeof(struct dns_addr));
            pthread_mutex_unlock(&g_dns_mu);
            return n;
        }
    }
    pthread_mutex_unlock(&g_dns_mu);

    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int gerr = getaddrinfo(host, portstr, &hints, &res);
    if (gerr != 0) { LOGW("getaddrinfo(%s): %s", host, gai_strerror(gerr)); return -1; }

    struct dns_addr tmp[MP_MAX_ADDRS];
    int n = 0;
    int prefer6 = dns_prefer_ipv6();
    /* Two passes for deterministic family ordering. */
    int order[2] = { prefer6 ? AF_INET6 : AF_INET, prefer6 ? AF_INET : AF_INET6 };
    for (int pass = 0; pass < 2 && n < MP_MAX_ADDRS; pass++) {
        for (struct addrinfo *p = res; p && n < MP_MAX_ADDRS; p = p->ai_next) {
            if (p->ai_family != order[pass]) continue;
            tmp[n].family = p->ai_family;
            tmp[n].socktype = p->ai_socktype;
            tmp[n].protocol = p->ai_protocol;
            tmp[n].addrlen = p->ai_addrlen;
            memcpy(&tmp[n].addr, p->ai_addr, p->ai_addrlen);
            n++;
        }
    }
    freeaddrinfo(res);
    if (n == 0) return -1;

    /* Store into the cache (reuse same key, else an expired/oldest slot). */
    pthread_mutex_lock(&g_dns_mu);
    int slot = -1; time_t oldest = now + 1;
    for (int i = 0; i < MP_DNS_CACHE_SIZE; i++) {
        if (strcmp(g_dns[i].key, key) == 0) { slot = i; break; }
        if (g_dns[i].n == 0 || g_dns[i].expiry <= now) { slot = i; break; }
        if (g_dns[i].expiry < oldest) { oldest = g_dns[i].expiry; slot = i; }
    }
    if (slot < 0) slot = 0;
    snprintf(g_dns[slot].key, sizeof(g_dns[slot].key), "%s", key);
    memcpy(g_dns[slot].a, tmp, n * sizeof(struct dns_addr));
    g_dns[slot].n = n;
    g_dns[slot].expiry = now + MP_DNS_TTL_SECS;
    pthread_mutex_unlock(&g_dns_mu);

    int copy = n < out_max ? n : out_max;
    memcpy(out, tmp, copy * sizeof(struct dns_addr));
    return copy;
}

static int connect_via_iface(const char *host, uint16_t port, const char *ifname)
{
    struct dns_addr addrs[MP_MAX_ADDRS];
    int n = resolve_cached(host, port, addrs, MP_MAX_ADDRS);
    if (n < 0) return -1;
    for (int i = 0; i < n; i++) {
        int fd = connect_addr(addrs[i].family, addrs[i].socktype, addrs[i].protocol,
                              (struct sockaddr *)&addrs[i].addr, addrs[i].addrlen,
                              ifname, MP_CONNECT_TIMEOUT_SECS);
        if (fd >= 0) return fd;
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Async target open (runs off the event loop): getaddrinfo + connect block,
 * so they must never run in the reader/loop threads.
 * ------------------------------------------------------------------------- */

struct connect_args {
    struct mux *m;
    uint32_t sid;
    char host[256];
    uint16_t port;
};

static void *connect_worker(void *arg)
{
    struct connect_args *ca = arg;
    int fd = connect_via_iface(ca->host, ca->port, opt_bind_if);
    mux_post_connect_result(ca->m, ca->sid, fd);  /* fd<0 => failure */
    mux_unref(ca->m);   /* release the ref taken in agent_open_remote */
    free(ca);
    return NULL;
}

static int agent_open_remote(struct mux *m, uint32_t sid,
                             const char *host, uint16_t port)
{
    struct connect_args *ca = calloc(1, sizeof(*ca));
    if (!ca) return -1;
    ca->m = m;
    ca->sid = sid;
    ca->port = port;
    snprintf(ca->host, sizeof(ca->host), "%s", host);
    /* Hold a reference for the worker: it may still be in connect() when the
     * session ends, so the mux must stay valid until it reports its result. */
    mux_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, connect_worker, ca) != 0) {
        mux_unref(m);
        free(ca);
        return -1;
    }
    pthread_detach(t);
    return 0;  /* result posted asynchronously */
}

/* -------------------------------------------------------------------------
 * Rotation: run external command, capture last stdout line (the new IP).
 * ------------------------------------------------------------------------- */

static int run_rotate(const char *cmd, char *out_ip, size_t cap)
{
    if (!cmd || !*cmd) { snprintf(out_ip, cap, "no_cmd"); return -1; }

    const char *shell = getenv("MP_SHELL");
    if (!shell || !*shell) {
#ifdef __APPLE__
        shell = "/var/jb/usr/bin/sh";
#else
        shell = "/bin/sh";
#endif
    }

    int pipefd[2];
    if (pipe(pipefd) < 0) { snprintf(out_ip, cap, "pipe_failed"); return -1; }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]); close(pipefd[1]);
        snprintf(out_ip, cap, "fork_failed");
        return -1;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execl(shell, shell, "-c", cmd, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    char buf[1024];
    ssize_t n;
    out_ip[0] = 0;
    char line[256]; size_t li = 0;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char ch = buf[i];
            if (ch == '\n' || ch == '\r') {
                line[li] = 0;
                if (li > 0) snprintf(out_ip, cap, "%s", line);
                li = 0;
            } else if (li < sizeof(line) - 1) {
                line[li++] = ch;
            }
        }
    }
    if (li > 0) { line[li] = 0; snprintf(out_ip, cap, "%s", line); }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

struct rotate_args {
    struct mux *m;
    char cmd[2048];
};

static void *rotate_thread(void *arg)
{
    struct rotate_args *ra = (struct rotate_args *)arg;
    LOGI("rotate: running command...");
    char ip[256] = {0};
    int rc = run_rotate(ra->cmd, ip, sizeof(ip));
    LOGI("rotate: done (rc=%d, output=%.200s)", rc, ip[0] ? ip : "(empty)");

    pthread_mutex_lock(&g_rotate_mu);
    snprintf(g_rotate_result, sizeof(g_rotate_result), "%s", ip);
    g_rotate_has_result = 1;
    pthread_mutex_unlock(&g_rotate_mu);

    /* Force a reconnect; the new session flushes ROTATED. The mux owns the
     * tunnel fd and tears the session down cleanly. */
    LOGI("rotate: requesting reconnect");
    mux_stop(ra->m);
    mux_unref(ra->m);   /* release the ref taken in agent_on_rotate */
    free(ra);
    return NULL;
}

static void agent_on_rotate(struct mux *m)
{
    LOGI("ROTATE received, dispatching to background thread");
    struct rotate_args *ra = calloc(1, sizeof(*ra));
    if (!ra) return;
    ra->m = m;
    snprintf(ra->cmd, sizeof(ra->cmd), "%s", opt_rotate_cmd ? opt_rotate_cmd : "");
    /* The rotate command can run for many seconds (radio cycle) and then calls
     * mux_stop; hold a reference so the mux stays valid until it is done. */
    mux_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, rotate_thread, ra) != 0) {
        LOGE("ROTATE: failed to spawn rotate_thread");
        mux_unref(m);
        free(ra);
    } else {
        pthread_detach(t);
    }
}

/* -------------------------------------------------------------------------
 * Connect + handshake. Returns 0 on success (fills *out_ssl, *out_fd), -1 err.
 * ------------------------------------------------------------------------- */

static int tunnel_connect(SSL **out_ssl, int *out_fd)
{
    int fd = -1;
    char portstr[8]; snprintf(portstr, sizeof(portstr), "%d", opt_server_port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(opt_server_host, portstr, &hints, &res) != 0) {
        LOGE("resolve %s failed", opt_server_host);
        return -1;
    }
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        fd = connect_one(p, opt_bind_if, MP_TUNNEL_CONNECT_TIMEOUT_SECS);
        if (fd >= 0) { enable_keepalive(fd); break; }
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;

    /* connect_one left the fd non-blocking; the handshake below uses blocking
     * I/O with timeouts, so restore blocking mode. */
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);

    SSL_CTX *ctx = mp_tls_client_ctx(opt_cert, opt_key, opt_ca);
    if (!ctx) { close(fd); return -1; }
    SSL *ssl = SSL_new(ctx);
    SSL_CTX_free(ctx);
    SSL_set_fd(ssl, fd);

    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (SSL_connect(ssl) <= 0) {
        LOGE("SSL_connect failed (timeout or handshake error)");
        SSL_free(ssl); close(fd); return -1;
    }

    /* HELLO: version u8 + token */
    size_t tl = opt_token ? strlen(opt_token) : 0;
    if (tl > 255) tl = 255;
    uint8_t buf[1 + 256];
    buf[0] = MP_PROTO_VERSION;
    memcpy(buf + 1, opt_token ? opt_token : "", tl);
    if (mp_frame_write(mp_tls_write_cb, ssl, 0, MP_T_HELLO, buf, (uint16_t)(1 + tl)) < 0)
        goto fail;

    /* WELCOME */
    uint32_t sid; uint8_t type; uint16_t len;
    uint8_t wbuf[64];
    if (mp_frame_read(mp_tls_read_cb, ssl, &sid, &type, wbuf, sizeof(wbuf), &len) < 0
        || sid != 0 || type != MP_T_WELCOME || len < 1) {
        LOGE("HELLO/WELCOME exchange failed");
        goto fail;
    }
    if (wbuf[0] != MP_PROTO_VERSION) {
        LOGE("server protocol version mismatch (got %u, want %u)",
             wbuf[0], MP_PROTO_VERSION);
        goto fail;
    }

    /* Hand the blocking SSL to the mux (its reader/writer use blocking I/O;
     * keepalives + the in-mux watchdog provide liveness). */
    tv.tv_sec = 0; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    LOGI("connected & authenticated (proto v%u)", MP_PROTO_VERSION);
    *out_ssl = ssl;
    *out_fd = fd;
    return 0;

fail:
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    return -1;
}

/* Flush a pending ROTATED result on a fresh session (single-threaded here,
 * before the mux threads start, so a direct frame write is safe). */
static void flush_pending_rotated(SSL *ssl)
{
    pthread_mutex_lock(&g_rotate_mu);
    int has = g_rotate_has_result;
    char res[256] = {0};
    if (has) {
        snprintf(res, sizeof(res), "%s", g_rotate_result);
        g_rotate_has_result = 0;
    }
    pthread_mutex_unlock(&g_rotate_mu);
    if (!has) return;

    LOGI("flushing pending ROTATED -> %s", res[0] ? res : "(empty)");
    if (mp_frame_write(mp_tls_write_cb, ssl, MP_CTRL_STREAM, MP_T_ROTATED,
                       res, (uint16_t)strlen(res)) < 0) {
        LOGW("flush ROTATED failed, restoring for next session");
        pthread_mutex_lock(&g_rotate_mu);
        if (!g_rotate_has_result) {
            snprintf(g_rotate_result, sizeof(g_rotate_result), "%s", res);
            g_rotate_has_result = 1;
        }
        pthread_mutex_unlock(&g_rotate_mu);
    }
}

/* -------------------------------------------------------------------------
 * Main
 * ------------------------------------------------------------------------- */

static const char *env_or(const char *name, const char *fb)
{
    const char *v = getenv(name);
    return (v && *v) ? v : fb;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGPIPE, SIG_IGN);

    setvbuf(stderr, NULL, _IOLBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);

    acquire_nosleep();

    opt_server_host = env_or("MP_SERVER_HOST", "127.0.0.1");
    const char *p = env_or("MP_SERVER_PORT", NULL);
    if (p) opt_server_port = atoi(p);
    opt_cert  = env_or("MP_CERT",  "certs/agent.crt");
    opt_key   = env_or("MP_KEY",   "certs/agent.key");
    opt_ca    = env_or("MP_CA",    "certs/ca.crt");
    opt_token = env_or("MP_AGENT_TOKEN", NULL);
    opt_bind_if = env_or("MP_BIND_IFACE", NULL);
    opt_rotate_cmd = env_or("MP_ROTATE_CMD", "echo $(date +%s)");

    int attempt = 0;
    while (1) {
        attempt++;
        LOGI("connect attempt #%d to %s:%d", attempt, opt_server_host, opt_server_port);

        SSL *ssl = NULL;
        int fd = -1;
        if (tunnel_connect(&ssl, &fd) == 0) {
            attempt = 0;
            flush_pending_rotated(ssl);

            struct mux_cbs cbs = {
                .open_remote = agent_open_remote,
                .on_rotate   = agent_on_rotate,
            };
            struct mux *m = mux_new(ssl, fd, MUX_ROLE_AGENT, &cbs);
            if (m) {
                mux_run(m);   /* blocks until the session ends */
                mux_free(m);
            }
            SSL_shutdown(ssl);
            SSL_free(ssl);
            close(fd);
        }

        LOGW("disconnected, reconnecting in %ds", opt_reconnect_secs);
        sleep(opt_reconnect_secs);
    }
    return 0;
}
