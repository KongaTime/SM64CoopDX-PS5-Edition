/* See https_ps5.h. A small HTTP/1.1 client: one GET per connection (Connection: close), Content-Length or chunked
 * bodies, redirects. TLS is mbedTLS (deps: ps5/tools/build-mbedtls.sh); the console's name lookup is gethostbyname
 * (its getaddrinfo is not reliable), and entropy is the kernel's arc4random (mbedtls_hardware_poll below). */
#include "https_ps5.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MBEDTLS_USER_CONFIG_FILE "mbedtls/mbedtls_ps5_config.h"   /* as the library was built (build-mbedtls.sh) */
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#define CA_FILE "/app0/ps5/cacert.pem"
#define USER_AGENT "sm64coopdx-ps5/1.0 (PS5 homebrew mod browser)"

void arc4random_buf(void *buf, size_t n);

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    arc4random_buf(output, len);
    *olen = len;
    return 0;
}

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int s_ready;
static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static mbedtls_x509_crt s_ca;
static mbedtls_ssl_config s_conf;

static int tls_init(char *err, size_t errlen) {
    if (s_ready) return 0;
    psa_crypto_init();
    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_drbg);
    mbedtls_x509_crt_init(&s_ca);
    mbedtls_ssl_config_init(&s_conf);
    int rc = mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, (const unsigned char *)"sm64ps5", 7);
    if (rc) { snprintf(err, errlen, "random seed failed (-0x%04x)", -rc); return -1; }
    rc = mbedtls_x509_crt_parse_file(&s_ca, CA_FILE);
    if (rc < 0) { snprintf(err, errlen, "can't read %s (-0x%04x)", CA_FILE, -rc); return -1; }
    fprintf(stderr, "[https] CA bundle loaded (%d certificates skipped)\n", rc);
    rc = mbedtls_ssl_config_defaults(&s_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc) { snprintf(err, errlen, "TLS setup failed (-0x%04x)", -rc); return -1; }
    mbedtls_ssl_conf_authmode(&s_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&s_conf, &s_ca, NULL);
    mbedtls_ssl_conf_rng(&s_conf, mbedtls_ctr_drbg_random, &s_drbg);
    s_ready = 1;
    return 0;
}

/* ---------------------------------------------------------------- sockets */
static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t n = send(fd, buf, len, 0);
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t n = recv(fd, buf, len, 0);
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_RECV_FAILED;
    return (int)n;
}

static int tcp_connect(const char *host, int port, char *err, size_t errlen) {
    struct hostent *he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || !he->h_addr_list || !he->h_addr_list[0]) {
        snprintf(err, errlen, "can't find %s (no internet?)", host);
        return -1;
    }
    for (char **a = he->h_addr_list; *a; a++) {
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) continue;
        struct timeval tv = { 20, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_len = sizeof sa;
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        memcpy(&sa.sin_addr, *a, sizeof sa.sin_addr);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) return fd;
        close(fd);
    }
    snprintf(err, errlen, "can't connect to %s (errno %d)", host, errno);
    return -1;
}

/* ---------------------------------------------------------------- HTTP */
struct Buf { unsigned char *p; size_t n, cap; };

static int buf_add(struct Buf *b, const void *d, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (b->n + n + 1 > cap) cap *= 2;
        unsigned char *p = realloc(b->p, cap);
        if (!p) return -1;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    b->p[b->n] = 0;
    return 0;
}

static int parse_url(const char *url, char *host, size_t hostlen, char *path, size_t pathlen) {
    if (strncmp(url, "https://", 8) != 0) return -1;
    const char *h = url + 8, *slash = strchr(h, '/');
    size_t hl = slash ? (size_t)(slash - h) : strlen(h);
    if (hl == 0 || hl >= hostlen) return -1;
    memcpy(host, h, hl);
    host[hl] = 0;
    snprintf(path, pathlen, "%s", slash ? slash : "/");
    return 0;
}

/* header value (case-insensitive name), copied into out */
static int header_get(const char *headers, const char *name, char *out, size_t outlen) {
    size_t nl = strlen(name);
    for (const char *line = headers; line && *line; ) {
        const char *end = strstr(line, "\r\n");
        if (!end) break;
        if ((size_t)(end - line) > nl && strncasecmp(line, name, nl) == 0 && line[nl] == ':') {
            const char *v = line + nl + 1;
            while (*v == ' ') v++;
            size_t vl = (size_t)(end - v);
            if (vl >= outlen) vl = outlen - 1;
            memcpy(out, v, vl);
            out[vl] = 0;
            return 1;
        }
        line = end + 2;
    }
    return 0;
}

static int dechunk(struct Buf *b) {
    size_t r = 0, w = 0;
    for (;;) {
        char *end;
        unsigned long len = strtoul((char *)b->p + r, &end, 16);
        char *crlf = strstr((char *)b->p + r, "\r\n");
        if (!crlf || (char *)end > crlf) return -1;
        r = (size_t)(crlf - (char *)b->p) + 2;
        if (len == 0) break;
        if (r + len > b->n) return -1;
        memmove(b->p + w, b->p + r, len);
        w += len;
        r += len + 2;
    }
    b->n = w;
    b->p[w] = 0;
    return 0;
}

/* One request. Returns the status, or -1 (res->error says why). location gets a redirect target. */
static int request_once(const char *host, const char *path, size_t max_bytes, HttpsProgressFn progress, void *user,
                        struct HttpsResult *res, struct Buf *body, char *location, size_t loclen) {
    int fd = tcp_connect(host, 443, res->error, sizeof res->error);
    if (fd < 0) return -1;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_init(&ssl);
    int status = -1, rc;
    if ((rc = mbedtls_ssl_setup(&ssl, &s_conf)) || (rc = mbedtls_ssl_set_hostname(&ssl, host))) {
        snprintf(res->error, sizeof res->error, "TLS setup failed (-0x%04x)", -rc);
        goto out;
    }
    mbedtls_ssl_set_bio(&ssl, &fd, bio_send, bio_recv, NULL);
    while ((rc = mbedtls_ssl_handshake(&ssl)) != 0) {
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        char e[96];
        mbedtls_strerror(rc, e, sizeof e);
        uint32_t flags = mbedtls_ssl_get_verify_result(&ssl);
        snprintf(res->error, sizeof res->error, "secure connection failed: %s%s", e, flags ? " (certificate)" : "");
        goto out;
    }
    char req[6144];
    int reqlen = snprintf(req, sizeof req,
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                          path, host, USER_AGENT);
    for (int off = 0; off < reqlen; ) {
        rc = mbedtls_ssl_write(&ssl, (const unsigned char *)req + off, (size_t)(reqlen - off));
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (rc <= 0) { snprintf(res->error, sizeof res->error, "send failed (-0x%04x)", -rc); goto out; }
        off += rc;
    }

    struct Buf raw = { 0 };
    size_t header_end = 0, content_length = 0;
    int chunked = 0, have_len = 0;
    unsigned char tmp[16384];
    for (;;) {
        rc = mbedtls_ssl_read(&ssl, tmp, sizeof tmp);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == 0) break;
        if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;
        if (rc < 0) {
            if (header_end && have_len && raw.n - header_end >= content_length) break;
            snprintf(res->error, sizeof res->error, rc == MBEDTLS_ERR_SSL_TIMEOUT ? "the server stopped answering" : "receive failed (-0x%04x)", -rc);
            free(raw.p);
            goto out;
        }
        if (buf_add(&raw, tmp, (size_t)rc)) { snprintf(res->error, sizeof res->error, "out of memory"); free(raw.p); goto out; }
        if (!header_end) {
            char *e = strstr((char *)raw.p, "\r\n\r\n");
            if (e) {
                header_end = (size_t)(e - (char *)raw.p) + 4;
                char v[256];
                if (header_get((char *)raw.p, "Content-Length", v, sizeof v)) { content_length = strtoull(v, NULL, 10); have_len = 1; }
                if (header_get((char *)raw.p, "Transfer-Encoding", v, sizeof v) && strstr(v, "chunked")) chunked = 1;
            }
        }
        if (header_end) {
            size_t got = raw.n - header_end;
            if (got > max_bytes) { snprintf(res->error, sizeof res->error, "the file is too big"); free(raw.p); goto out; }
            if (progress && progress(user, got, have_len ? content_length : 0)) {
                snprintf(res->error, sizeof res->error, "cancelled");
                free(raw.p);
                goto out;
            }
            if (have_len && !chunked && got >= content_length) break;
        }
    }
    if (!header_end) { snprintf(res->error, sizeof res->error, "no answer from the server"); free(raw.p); goto out; }

    status = atoi((char *)raw.p + 9);   /* "HTTP/1.1 200 OK" */
    raw.p[header_end - 2] = 0;          /* headers end with one CRLF now */
    char headers[16384];
    snprintf(headers, sizeof headers, "%s\r\n", (char *)raw.p);
    if (location) { location[0] = 0; header_get(headers, "Location", location, loclen); }
    char cd[256];
    if (header_get(headers, "Content-Disposition", cd, sizeof cd)) {
        char *f = strstr(cd, "filename=");
        if (f) {
            f += 9;
            if (*f == '"') { f++; char *q = strchr(f, '"'); if (q) *q = 0; }
            else { char *q = strchr(f, ';'); if (q) *q = 0; }
            snprintf(res->filename, sizeof res->filename, "%s", f);
        }
    }
    body->n = 0;
    if (buf_add(body, raw.p + header_end, raw.n - header_end)) status = -1;
    free(raw.p);
    if (status > 0 && chunked && dechunk(body)) { snprintf(res->error, sizeof res->error, "bad chunked reply"); status = -1; }

out:
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_ssl_free(&ssl);
    close(fd);
    return status;
}

int https_get(const char *url, size_t max_bytes, HttpsProgressFn progress, void *user, struct HttpsResult *res) {
    memset(res, 0, sizeof *res);
    pthread_mutex_lock(&s_lock);
    int ret = -1;
    if (tls_init(res->error, sizeof res->error)) goto done;
    static char cur[4096], path[4096];
    char host[256];
    snprintf(cur, sizeof cur, "%s", url);
    struct Buf body = { 0 };
    for (int hop = 0; hop < 6; hop++) {
        if (parse_url(cur, host, sizeof host, path, sizeof path)) {
            snprintf(res->error, sizeof res->error, "unsupported address: %.100s", cur);
            break;
        }
        static char location[4096];
        int status = request_once(host, path, max_bytes, progress, user, res, &body, location, sizeof location);
        res->status = status;
        if (status < 0) break;
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && location[0]) {
            if (location[0] == '/') { static char next[4096]; snprintf(next, sizeof next, "https://%s%s", host, location); snprintf(cur, sizeof cur, "%s", next); }
            else snprintf(cur, sizeof cur, "%s", location);
            continue;
        }
        if (status != 200) { snprintf(res->error, sizeof res->error, "the server answered %d", status); break; }
        snprintf(res->final_url, sizeof res->final_url, "%s", cur);
        res->data = body.p;
        res->size = body.n;
        body.p = NULL;
        ret = 0;
        break;
    }
    free(body.p);
done:
    pthread_mutex_unlock(&s_lock);
    if (ret) fprintf(stderr, "[https] %s: %s\n", url, res->error);
    return ret;
}
