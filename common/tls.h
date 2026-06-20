#ifndef MOBPROXY_TLS_H
#define MOBPROXY_TLS_H

#include <openssl/ssl.h>

/* Initialise OpenSSL once per process. Idempotent. */
void mp_tls_init(void);

/* Build a server context that requires client cert (mTLS).
 *  cert_pem / key_pem: server cert & private key.
 *  ca_pem: CA used to validate the agent's client cert.
 * Returns NULL on error. Caller frees with SSL_CTX_free(). */
SSL_CTX *mp_tls_server_ctx(const char *cert_pem, const char *key_pem,
                           const char *ca_pem);

/* Build a client context (agent side) that pins the server CA and presents
 * a client certificate. Returns NULL on error. */
SSL_CTX *mp_tls_client_ctx(const char *cert_pem, const char *key_pem,
                           const char *ca_pem);

/* IO callbacks compatible with mp_frame_read / mp_frame_write.
 *  ctx is a SSL*. */
int mp_tls_read_cb(void *ctx, void *buf, size_t len);
int mp_tls_write_cb(void *ctx, const void *buf, size_t len);

/* Plain socket IO callbacks (used by tunneld for local SOCKS5 listener,
 * and by agent for outbound TCP to destination hosts).
 *  ctx is an int*  pointing to the file descriptor. */
int mp_fd_read_cb(void *ctx, void *buf, size_t len);
int mp_fd_write_cb(void *ctx, const void *buf, size_t len);

#endif
