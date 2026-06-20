#include "tls.h"
#include "log.h"

#include <openssl/err.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* macOS/iOS: use SO_NOSIGPIPE instead */
#endif

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void do_init(void)
{
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
}

void mp_tls_init(void)
{
    pthread_once(&g_once, do_init);
}

static void log_ssl_errors(const char *prefix)
{
    unsigned long e;
    char buf[256];
    while ((e = ERR_get_error()) != 0) {
        ERR_error_string_n(e, buf, sizeof(buf));
        LOGE("%s: %s", prefix, buf);
    }
}

SSL_CTX *mp_tls_server_ctx(const char *cert_pem, const char *key_pem,
                           const char *ca_pem)
{
    mp_tls_init();
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) { log_ssl_errors("SSL_CTX_new"); return NULL; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    if (SSL_CTX_use_certificate_file(ctx, cert_pem, SSL_FILETYPE_PEM) != 1) {
        log_ssl_errors("use_certificate_file");
        SSL_CTX_free(ctx); return NULL;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key_pem, SSL_FILETYPE_PEM) != 1) {
        log_ssl_errors("use_PrivateKey_file");
        SSL_CTX_free(ctx); return NULL;
    }
    if (SSL_CTX_load_verify_locations(ctx, ca_pem, NULL) != 1) {
        log_ssl_errors("load_verify_locations");
        SSL_CTX_free(ctx); return NULL;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    return ctx;
}

SSL_CTX *mp_tls_client_ctx(const char *cert_pem, const char *key_pem,
                           const char *ca_pem)
{
    mp_tls_init();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { log_ssl_errors("SSL_CTX_new"); return NULL; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    if (SSL_CTX_use_certificate_file(ctx, cert_pem, SSL_FILETYPE_PEM) != 1) {
        log_ssl_errors("use_certificate_file");
        SSL_CTX_free(ctx); return NULL;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key_pem, SSL_FILETYPE_PEM) != 1) {
        log_ssl_errors("use_PrivateKey_file");
        SSL_CTX_free(ctx); return NULL;
    }
    if (SSL_CTX_load_verify_locations(ctx, ca_pem, NULL) != 1) {
        log_ssl_errors("load_verify_locations");
        SSL_CTX_free(ctx); return NULL;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    return ctx;
}

int mp_tls_read_cb(void *ctx, void *buf, size_t len)
{
    SSL *ssl = (SSL *)ctx;
    int n = SSL_read(ssl, buf, (int)len);
    if (n <= 0) {
        int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_ZERO_RETURN) return 0;
        return -1;
    }
    return n;
}

int mp_tls_write_cb(void *ctx, const void *buf, size_t len)
{
    SSL *ssl = (SSL *)ctx;
    int n = SSL_write(ssl, buf, (int)len);
    if (n <= 0) return -1;
    return n;
}

int mp_fd_read_cb(void *ctx, void *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n;
    do {
        n = recv(fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    return (int)n;
}

int mp_fd_write_cb(void *ctx, const void *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n;
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        do {
            n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return (int)len;
}
