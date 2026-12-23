// Plain HTTP/1.1 client over BSD sockets (LAN only - the pspkg store on the PC
// is plain http). GET/POST into memory, and ranged downloads into a file.
#pragma once
#include <stddef.h>

typedef struct {
    char* body;    /* malloc'd, NUL terminated (may be NULL) */
    size_t len;
    int status;    /* HTTP status, 0 if transport failed */
} http_resp;

void http_resp_free(http_resp* r);

/* Returns 0 when an HTTP exchange happened (check out->status), -1 on transport error. */
int http_request(const char* method, const char* url, const char* token, const char* body,
                 http_resp* out, char* err, size_t errlen);

typedef struct {
    volatile long long got;
    volatile long long total;
    volatile int abort_flag;
} dl_progress;

/* Downloads url to dest, resuming from an existing partial file (Range). Returns
   0 when the file is complete (or was already), -1 on error. */
int http_download(const char* url, const char* token, const char* dest, long long expected,
                  dl_progress* prog, char* err, size_t errlen);
