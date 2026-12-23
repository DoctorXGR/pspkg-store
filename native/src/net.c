#define _GNU_SOURCE
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <zlib.h>

static void errset(char* e, size_t n, const char* fmt, ...) {
    if (!e || !n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e, n, fmt, ap);
    va_end(ap);
}

static int url_split(const char* url, char* host, size_t hcap, int* port, char* path, size_t pcap,
                     char* err, size_t errlen) {
    const char* p = url;
    if (!strncmp(p, "http://", 7)) p += 7;
    else if (!strncmp(p, "https://", 8)) { errset(err, errlen, "https is not supported on the local service client"); return -1; }
    else { errset(err, errlen, "bad url scheme"); return -1; }

    const char* slash = strchr(p, '/');
    const char* hostend = slash ? slash : p + strlen(p);
    const char* colon = memchr(p, ':', (size_t)(hostend - p));
    size_t hl = colon ? (size_t)(colon - p) : (size_t)(hostend - p);
    if (hl == 0 || hl >= hcap) { errset(err, errlen, "bad host in url"); return -1; }
    memcpy(host, p, hl);
    host[hl] = 0;
    *port = colon ? atoi(colon + 1) : 80;
    if (*port <= 0 || *port > 65535) *port = 80;
    snprintf(path, pcap, "%s", (slash && slash[0]) ? slash : "/");
    return 0;
}

static int tcp_connect(const char* host, int port, char* err, size_t errlen) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = NULL;
        char ps[16];
        snprintf(ps, sizeof ps, "%d", port);
        if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) {
            errset(err, errlen, "cannot resolve %s", host);
            return -1;
        }
        memcpy(&sa, res->ai_addr, sizeof(sa));
        freeaddrinfo(res);
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { errset(err, errlen, "socket() failed: %d", errno); return -1; }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif

    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr*)&sa, sizeof(sa));
    if (rc != 0 && errno != EINPROGRESS) {
        errset(err, errlen, "connect failed (%d)", errno);
        close(fd);
        return -1;
    }
    if (rc != 0) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv;
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        int sel = select(fd + 1, NULL, &wf, NULL, &tv);
        if (sel <= 0) {
            errset(err, errlen, sel == 0 ? "connect timed out - is the console service running?" : "select failed");
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr != 0) {
            errset(err, errlen, "connect failed (%d)", soerr);
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl);
    {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    struct timeval rtv;
    rtv.tv_sec = 25;
    rtv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof rtv);
    struct timeval stv;
    stv.tv_sec = 15;
    stv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);
    return fd;
}

static int send_all(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

typedef struct {
    int fd;
    unsigned char buf[16384];
    size_t pos, len;
} rdr_t;

static int rdr_fill(rdr_t* r) {
    if (r->pos < r->len) return 1;
    r->pos = 0;
    r->len = 0;
    ssize_t n;
    do {
        n = recv(r->fd, r->buf, sizeof r->buf, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return -1;
    r->len = (size_t)n;
    return 1;
}

/* Reads one line (stripped of CRLF). Returns length, or -1 on error/EOF. */
static int rdr_line(rdr_t* r, char* out, size_t cap) {
    size_t n = 0;
    for (;;) {
        if (r->pos >= r->len) {
            if (rdr_fill(r) < 0) return -1;
        }
        unsigned char c = r->buf[r->pos++];
        if (c == '\n') break;
        if (n + 1 < cap) out[n++] = (char)c;
    }
    while (n > 0 && out[n - 1] == '\r') n--;
    out[n] = 0;
    return (int)n;
}

/* Up to want bytes from the socket (buffered first). 0 = EOF, -1 = error. */
static int rdr_read(rdr_t* r, void* dst, size_t want) {
    if (want == 0) return 0;
    if (r->pos < r->len) {
        size_t take = r->len - r->pos;
        if (take > want) take = want;
        memcpy(dst, r->buf + r->pos, take);
        r->pos += take;
        return (int)take;
    }
    for (;;) {
        ssize_t n = recv(r->fd, dst, want, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        return (int)n; /* 0 = EOF */
    }
}

typedef struct {
    int status;
    long long content_length; /* -1 unknown */
    int chunked;
    int gzip;
} hdrs_t;

static int read_headers(rdr_t* r, char* first, size_t flcap, hdrs_t* h, char* err, size_t errlen) {
    memset(h, 0, sizeof *h);
    h->content_length = -1;
    if (rdr_line(r, first, flcap) < 0) { errset(err, errlen, "no response from server"); return -1; }
    char* sp = strchr(first, ' ');
    if (!sp) { errset(err, errlen, "bad HTTP response"); return -1; }
    h->status = atoi(sp + 1);
    char line[1024];
    for (;;) {
        int n = rdr_line(r, line, sizeof line);
        if (n < 0) { errset(err, errlen, "connection closed in headers"); return -1; }
        if (n == 0) break;
        char* colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        const char* v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(line, "Content-Length")) h->content_length = atoll(v);
        else if (!strcasecmp(line, "Transfer-Encoding") && strstr(v, "chunked")) h->chunked = 1;
        else if (!strcasecmp(line, "Content-Encoding") && strcasestr(v, "gzip")) h->gzip = 1;
    }
    return 0;
}

static int grow(char** buf, size_t* cap, size_t need) {
    if (*cap >= need) return 0;
    size_t ncap = *cap ? *cap : 4096;
    while (ncap < need) ncap *= 2;
    char* nb = (char*)realloc(*buf, ncap);
    if (!nb) return -1;
    *buf = nb;
    *cap = ncap;
    return 0;
}

static int read_body_mem(rdr_t* r, hdrs_t* h, char** out, size_t* outlen, char* err, size_t errlen) {
    size_t cap = 0, len = 0;
    char* buf = NULL;
    if (grow(&buf, &cap, 8192) != 0) { errset(err, errlen, "out of memory"); return -1; }
    if (h->chunked) {
        for (;;) {
            char line[64];
            if (rdr_line(r, line, sizeof line) < 0) { free(buf); errset(err, errlen, "connection closed in chunk header"); return -1; }
            long chunk = strtol(line, NULL, 16);
            if (chunk <= 0) break;
            if (grow(&buf, &cap, len + (size_t)chunk + 4) != 0) { free(buf); errset(err, errlen, "out of memory"); return -1; }
            size_t got = 0;
            while (got < (size_t)chunk) {
                int n = rdr_read(r, buf + len + got, (size_t)chunk - got);
                if (n <= 0) { free(buf); errset(err, errlen, "connection closed in body"); return -1; }
                got += (size_t)n;
            }
            len += (size_t)chunk;
            char crlf[4];
            rdr_line(r, crlf, sizeof crlf);
        }
    } else {
        for (;;) {
            if (grow(&buf, &cap, len + 8192) != 0) { free(buf); errset(err, errlen, "out of memory"); return -1; }
            size_t want = cap - len - 1;
            if (h->content_length >= 0) {
                if ((long long)len >= h->content_length) break;
                long long rem = h->content_length - (long long)len;
                if ((long long)want > rem) want = (size_t)rem;
            }
            int n = rdr_read(r, buf + len, want);
            if (n < 0) { free(buf); errset(err, errlen, "read failed"); return -1; }
            if (n == 0) break;
            len += (size_t)n;
        }
    }
    buf[len] = 0;
    *out = buf;
    if (outlen) *outlen = len;
    return 0;
}

/* Decompress a gzip response body in place, so JSON page payloads can be
   compressed by the service without the app needing to know the difference. */
static int gunzip_body(char** body, size_t* len, char* err, size_t errlen) {
    if (!body || !*body || !len || *len == 0) return 0;
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (inflateInit2(&zs, 15 + 32) != Z_OK) {
        errset(err, errlen, "gzip init failed");
        return -1;
    }
    size_t cap = (*len) * 3 + 4096;
    if (cap < 8192) cap = 8192;
    if (cap > 32 * 1024 * 1024) cap = 32 * 1024 * 1024;
    unsigned char* out = (unsigned char*)malloc(cap + 1);
    if (!out) {
        inflateEnd(&zs);
        errset(err, errlen, "out of memory");
        return -1;
    }
    zs.next_in = (Bytef*)(*body);
    zs.avail_in = (uInt)(*len > 0x7FFFFFFFu ? 0x7FFFFFFFu : *len);
    zs.next_out = out;
    zs.avail_out = (uInt)(cap > 0x7FFFFFFFu ? 0x7FFFFFFFu : cap);
    int zr;
    for (;;) {
        zr = inflate(&zs, Z_NO_FLUSH);
        if (zr == Z_STREAM_END) break;
        if (zr != Z_OK) {
            free(out);
            inflateEnd(&zs);
            errset(err, errlen, "gzip decode failed");
            return -1;
        }
        if (zs.avail_out == 0) {
            size_t used = (size_t)zs.total_out;
            if (cap >= 32 * 1024 * 1024) {
                free(out);
                inflateEnd(&zs);
                errset(err, errlen, "gzip body too large");
                return -1;
            }
            size_t ncap = cap * 2;
            if (ncap > 32 * 1024 * 1024) ncap = 32 * 1024 * 1024;
            unsigned char* nb = (unsigned char*)realloc(out, ncap + 1);
            if (!nb) {
                free(out);
                inflateEnd(&zs);
                errset(err, errlen, "out of memory");
                return -1;
            }
            out = nb;
            cap = ncap;
            zs.next_out = out + used;
            zs.avail_out = (uInt)(cap - used);
        } else {
            free(out);
            inflateEnd(&zs);
            errset(err, errlen, "gzip body truncated");
            return -1;
        }
    }
    size_t outlen = (size_t)zs.total_out;
    inflateEnd(&zs);
    out[outlen] = 0;
    free(*body);
    *body = (char*)out;
    *len = outlen;
    return 0;
}

void http_resp_free(http_resp* r) {
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->len = 0;
    r->status = 0;
}

int http_request(const char* method, const char* url, const char* token, const char* body,
                 http_resp* out, char* err, size_t errlen) {
    memset(out, 0, sizeof *out);
    char host[160], path[1024];
    int port = 80;
    if (url_split(url, host, sizeof host, &port, path, sizeof path, err, errlen) != 0) return -1;

    int fd = tcp_connect(host, port, err, errlen);
    if (fd < 0) return -1;

    size_t blen = body ? strlen(body) : 0;
    size_t rcap = 1024 + strlen(path) + strlen(host) + (token ? strlen(token) : 0) + blen;
    char* req = (char*)malloc(rcap);
    if (!req) { close(fd); errset(err, errlen, "out of memory"); return -1; }
    int n = snprintf(req, rcap, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: action-man-ps5/1.0\r\nAccept: */*\r\nAccept-Encoding: gzip\r\nConnection: close\r\n",
                     method, path, host, port);
    if (token && token[0]) n += snprintf(req + n, rcap - (size_t)n, "Authorization: Bearer %s\r\n", token);
    if (body) n += snprintf(req + n, rcap - (size_t)n, "Content-Type: application/json\r\nContent-Length: %zu\r\n", blen);
    n += snprintf(req + n, rcap - (size_t)n, "\r\n");
    if (body && blen) {
        memcpy(req + n, body, blen);
        n += (int)blen;
    }
    int sc = send_all(fd, req, (size_t)n);
    free(req);
    if (sc != 0) { close(fd); errset(err, errlen, "send failed (%d)", errno); return -1; }

    rdr_t r;
    memset(&r, 0, sizeof r);
    r.fd = fd;
    char first[256];
    hdrs_t h;
    int rc = read_headers(&r, first, sizeof first, &h, err, errlen);
    if (rc == 0) {
        rc = read_body_mem(&r, &h, &out->body, &out->len, err, errlen);
        if (rc == 0 && h.gzip && out->body && out->len > 0)
            rc = gunzip_body(&out->body, &out->len, err, errlen);
        if (rc == 0) out->status = h.status;
    }
    close(fd);
    if (rc != 0) { http_resp_free(out); return -1; }
    return 0;
}

int http_download(const char* url, const char* token, const char* dest, long long expected,
                  dl_progress* prog, char* err, size_t errlen) {
    char host[160], path[1024];
    int port = 80;
    if (url_split(url, host, sizeof host, &port, path, sizeof path, err, errlen) != 0) return -1;

    char last[256] = "download failed";
    for (int attempt = 0; attempt < 4; attempt++) {
        if (prog && prog->abort_flag) { errset(err, errlen, "cancelled"); return -1; }
        struct stat st;
        long long have = (stat(dest, &st) == 0) ? (long long)st.st_size : 0;
        if (expected > 0 && have == expected) {
            if (prog) { prog->got = have; prog->total = expected; }
            return 0;
        }
        if (have > 0 && expected > 0 && have > expected) {
            unlink(dest);
            have = 0;
        }

        int fd = tcp_connect(host, port, last, sizeof last);
        if (fd < 0) continue;

        size_t rcap = 1024 + strlen(path) + strlen(host) + (token ? strlen(token) : 0);
        char* req = (char*)malloc(rcap);
        if (!req) { close(fd); errset(err, errlen, "out of memory"); return -1; }
        int n = snprintf(req, rcap, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: action-man-ps5/1.0\r\nAccept: */*\r\nConnection: close\r\n",
                         path, host, port);
        if (token && token[0]) n += snprintf(req + n, rcap - (size_t)n, "Authorization: Bearer %s\r\n", token);
        if (have > 0) n += snprintf(req + n, rcap - (size_t)n, "Range: bytes=%lld-\r\n", have);
        n += snprintf(req + n, rcap - (size_t)n, "\r\n");
        int sc = send_all(fd, req, (size_t)n);
        free(req);
        if (sc != 0) { close(fd); snprintf(last, sizeof last, "send failed"); continue; }

        rdr_t r;
        memset(&r, 0, sizeof r);
        r.fd = fd;
        char first[256];
        hdrs_t h;
        if (read_headers(&r, first, sizeof first, &h, last, sizeof last) != 0) { close(fd); continue; }

        if (h.status == 416) {
            close(fd);
            if (expected > 0 && have >= expected) {
                if (prog) { prog->got = have; prog->total = expected; }
                return 0;
            }
            unlink(dest);
            snprintf(last, sizeof last, "HTTP 416");
            continue;
        }
        if (h.status != 200 && h.status != 206) {
            close(fd);
            snprintf(last, sizeof last, "HTTP %d from console service", h.status);
            if (h.status >= 400 && h.status < 500) { errset(err, errlen, "%s", last); return -1; }
            continue;
        }

        long long total = expected;
        if (h.status == 206) {
            if (h.content_length >= 0) total = have + h.content_length;
        } else {
            have = 0; /* server ignored Range: start again */
            if (h.content_length >= 0) total = h.content_length;
        }

        FILE* f = fopen(dest, have > 0 ? "ab" : "wb");
        if (!f) { close(fd); errset(err, errlen, "cannot write %s", dest); return -1; }
        long long got = have;
        if (prog) { prog->got = got; prog->total = total; }

        unsigned char* buf = (unsigned char*)malloc(65536);
        if (!buf) { fclose(f); close(fd); errset(err, errlen, "out of memory"); return -1; }
        int failed = 0;

        if (h.chunked) {
            for (;;) {
                char line[64];
                if (rdr_line(&r, line, sizeof line) < 0) { failed = 1; break; }
                long chunk = strtol(line, NULL, 16);
                if (chunk <= 0) break;
                long left = chunk;
                while (left > 0) {
                    if (prog && prog->abort_flag) { failed = 1; snprintf(last, sizeof last, "cancelled"); break; }
                    size_t want = (size_t)left > 65536 ? 65536 : (size_t)left;
                    int k = rdr_read(&r, buf, want);
                    if (k <= 0) { failed = 1; break; }
                    if (fwrite(buf, 1, (size_t)k, f) != (size_t)k) { failed = 1; break; }
                    got += k;
                    left -= k;
                    if (prog) prog->got = got;
                }
                if (failed) break;
                char crlf[4];
                rdr_line(&r, crlf, sizeof crlf);
            }
        } else {
            long long remaining = h.content_length; /* -1 = until EOF */
            for (;;) {
                if (prog && prog->abort_flag) { failed = 1; snprintf(last, sizeof last, "cancelled"); break; }
                size_t want = 65536;
                if (remaining >= 0) {
                    if (remaining == 0) break;
                    if ((long long)want > remaining) want = (size_t)remaining;
                }
                int k = rdr_read(&r, buf, want);
                if (k < 0) { failed = 1; snprintf(last, sizeof last, "read failed"); break; }
                if (k == 0) break;
                if (fwrite(buf, 1, (size_t)k, f) != (size_t)k) { failed = 1; snprintf(last, sizeof last, "disk write failed"); break; }
                got += k;
                if (remaining >= 0) remaining -= k;
                if (prog) prog->got = got;
            }
        }
        free(buf);
        fflush(f);
        fclose(f);
        close(fd);

        if (prog && prog->abort_flag) { errset(err, errlen, "cancelled"); return -1; }
        if (!failed && total > 0 && got == total) {
            if (prog) { prog->got = got; prog->total = total; }
            return 0;
        }
        if (!failed && total <= 0) {
            if (prog) { prog->got = got; prog->total = got; }
            return 0;
        }
        if (failed && !strcmp(last, "disk write failed")) { errset(err, errlen, "%s", last); return -1; }
        /* short read: try again, it resumes from what landed */
    }
    errset(err, errlen, "%s", last);
    return -1;
}
