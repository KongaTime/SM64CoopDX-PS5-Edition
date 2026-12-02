/* HTTPS GET on the console (mbedTLS over the console's sockets), for the mod browser. One request at a time; call it from
 * a worker thread (it blocks). Certificates are checked against /app0/ps5/cacert.pem. */
#pragma once
#include <stddef.h>

struct HttpsResult {
    unsigned char *data;    /* the body (malloc'd, NUL-terminated); free with free() */
    size_t size;
    int status;             /* the final HTTP status */
    char filename[128];     /* from Content-Disposition, if any */
    char error[160];        /* why it failed */
    char final_url[512];    /* where the last redirect led (truncated) */
};

/* progress: called as the body arrives (total 0 = unknown); return nonzero to cancel. */
typedef int (*HttpsProgressFn)(void *user, size_t got, size_t total);

/* GET url (https://, follows up to 5 redirects), body into res. Returns 0 on HTTP 200. */
int https_get(const char *url, size_t max_bytes, HttpsProgressFn progress, void *user, struct HttpsResult *res);
