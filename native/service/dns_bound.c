// Bounded IPv4 name resolution for the console service.
//
// Why this exists: libcurl 8.x's threaded resolver calls getaddrinfo(), and
// the PS5 payload SDK's libc implements getaddrinfo() with
// sceNetResolverStartNtoa(..., timeout=0, retry=0). On the console that
// resolver call occasionally blocks for minutes when a DNS reply is dropped
// (the service log showed crawls sitting on "0 pages" for 10+ minutes), and
// CURLOPT_TIMEOUT does NOT interrupt a blocking name lookup. Every request
// that needed a name then waited forever - which is why some consoles got
// stuck with the store / detail pages loading.
//
// This module resolves names with an explicit timeout/retry through
// libSceNet's resolver, runs the lookup on a worker thread with a bounded
// caller wait, de-duplicates concurrent lookups for the same host and caches
// the result briefly. The payload build wraps getaddrinfo() to use it, the
// in-process build's getaddrinfo() shim (compat_svc.c) calls it directly.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netdb.h>

#define VB_DNS_MAX 32
#define VB_DNS_OK_TTL_MS (10 * 60 * 1000)
#define VB_DNS_FAIL_TTL_MS 1000
#define VB_DNS_WAIT_MS 6500
#define VB_DNS_POLL_MS 20

typedef struct {
    char host[128];
    volatile int state; /* 0 idle, 1 resolving */
    unsigned int ip;    /* network byte order; 0 while unknown/failed */
    long long expires_ms;
    long long fail_until_ms;
} vb_dns_entry_t;

typedef struct {
    int idx;
    char host[128];
} vb_dns_job_t;

static vb_dns_entry_t g_vb_dns[VB_DNS_MAX];
static pthread_mutex_t g_vb_dns_lock = PTHREAD_MUTEX_INITIALIZER;

static long long vb_dns_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

#if defined(__PROSPERO__)
extern int sceNetPoolCreate(const char* name, int size, int flags);
extern int sceNetPoolDestroy(int id);
extern int sceNetResolverCreate(const char* name, int pool, int flags);
extern int sceNetResolverDestroy(int id);
extern int sceNetResolverStartNtoa(int rid, const char* hostname, unsigned int* addr, int timeout, int retry, int flags);
extern int* sceNetErrnoLoc(void);
void slog(const char* fmt, ...);

static int vb_dns_net_errno(void) {
    int* ep = sceNetErrnoLoc();
    return ep ? *ep : 0;
}

static int vb_dns_lookup_raw(const char* host, unsigned int* out_ip) {
    *out_ip = 0;
    int pool = sceNetPoolCreate("", 0x4000, 0);
    if (pool < 0) {
        slog("dns: sceNetPoolCreate failed (%d) host=%s", vb_dns_net_errno(), host);
        return -1;
    }
    int res = sceNetResolverCreate("", pool, 0);
    int rc = -1;
    if (res < 0) {
        slog("dns: sceNetResolverCreate failed (%d) host=%s", vb_dns_net_errno(), host);
    } else {
        unsigned int addr = 0;
        /* Explicit timeout + retry. PS5's timeout argument is in microseconds
           (values under 1s are rejected with EINVAL; 0 = the SDK default,
           which is what libc getaddrinfo passes and what can wait forever on
           a lost DNS reply). 3 s x (1 retry) stays inside our caller wait. */
        int s = sceNetResolverStartNtoa(res, host, &addr, 3000000, 1, 0);
        if (s == 0 && addr != 0) {
            *out_ip = addr;
            rc = 0;
        } else {
            slog("dns: resolve %s failed rc=0x%x net_errno=%d addr=0x%x", host, (unsigned)s, vb_dns_net_errno(), addr);
        }
        sceNetResolverDestroy(res);
    }
    sceNetPoolDestroy(pool);
    return rc;
}
#else
static int vb_dns_lookup_raw(const char* host, unsigned int* out_ip) {
    *out_ip = 0;
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &ai) != 0 || !ai) return -1;
    *out_ip = ((struct sockaddr_in*)ai->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(ai);
    return 0;
}
#endif

static void* vb_dns_thread(void* arg) {
    vb_dns_job_t* j = (vb_dns_job_t*)arg;
    unsigned int ip = 0;
    int ok = (vb_dns_lookup_raw(j->host, &ip) == 0 && ip != 0);
    long long now = vb_dns_now_ms();
    pthread_mutex_lock(&g_vb_dns_lock);
    vb_dns_entry_t* e = &g_vb_dns[j->idx];
    if (e->state == 1) {
        e->ip = ok ? ip : 0;
        e->state = 0;
        if (ok) {
            e->expires_ms = now + VB_DNS_OK_TTL_MS;
            e->fail_until_ms = 0;
        } else {
            e->expires_ms = 0;
            e->fail_until_ms = now + VB_DNS_FAIL_TTL_MS;
        }
    }
    pthread_mutex_unlock(&g_vb_dns_lock);
    free(j);
    return NULL;
}

/* Resolve an IPv4 address for host. Returns 0 and stores the address in
   network byte order in *out_addr on success, -1 otherwise. Never blocks
   longer than wait_ms (default VB_DNS_WAIT_MS). */
int vb_resolve_ipv4(const char* host_in, unsigned int* out_addr, int wait_ms) {
    if (out_addr) *out_addr = 0;
    if (!host_in || !*host_in || !out_addr) return -1;
    char host[128];
    size_t n = 0;
    while (host_in[n] && n + 1 < sizeof host) {
        host[n] = (char)tolower((unsigned char)host_in[n]);
        n++;
    }
    host[n] = 0;

    struct in_addr num;
    if (inet_pton(AF_INET, host, &num) == 1) {
        *out_addr = num.s_addr;
        return 0;
    }
    if (!strcmp(host, "localhost")) {
        *out_addr = htonl(0x7f000001u); /* 127.0.0.1 */
        return 0;
    }
    if (wait_ms <= 0) wait_ms = VB_DNS_WAIT_MS;
    long long start = vb_dns_now_ms();
    int idx = -1;
    int launch = 0;

    long long now = vb_dns_now_ms();
    pthread_mutex_lock(&g_vb_dns_lock);
    int free_idx = -1, match = -1;
    for (int i = 0; i < VB_DNS_MAX; i++) {
        if (g_vb_dns[i].host[0] && !strcmp(g_vb_dns[i].host, host)) {
            match = i;
            break;
        }
        if (free_idx < 0 && g_vb_dns[i].state == 0 && g_vb_dns[i].host[0] == 0) free_idx = i;
    }
    if (match >= 0) {
        vb_dns_entry_t* e = &g_vb_dns[match];
        if (e->state == 0 && e->ip && e->expires_ms > now) {
            *out_addr = e->ip;
            pthread_mutex_unlock(&g_vb_dns_lock);
            return 0;
        }
        if (e->state == 0 && !e->ip && e->fail_until_ms > now) {
            pthread_mutex_unlock(&g_vb_dns_lock);
            return -1;
        }
        idx = match;
    } else {
        if (free_idx < 0) {
            for (int i = 0; i < VB_DNS_MAX; i++) {
                if (g_vb_dns[i].state != 0) continue;
                int expired = g_vb_dns[i].ip ? (g_vb_dns[i].expires_ms <= now) : (g_vb_dns[i].fail_until_ms <= now);
                if (expired) {
                    free_idx = i;
                    break;
                }
            }
        }
        if (free_idx < 0) {
            pthread_mutex_unlock(&g_vb_dns_lock);
            return -1;
        }
        memset(&g_vb_dns[free_idx], 0, sizeof g_vb_dns[free_idx]);
        snprintf(g_vb_dns[free_idx].host, sizeof g_vb_dns[free_idx].host, "%s", host);
        idx = free_idx;
    }
    if (g_vb_dns[idx].state == 1) {
        /* Another thread is already resolving this host: wait for it below. */
        pthread_mutex_unlock(&g_vb_dns_lock);
    } else {
        g_vb_dns[idx].state = 1;
        g_vb_dns[idx].ip = 0;
        g_vb_dns[idx].expires_ms = 0;
        g_vb_dns[idx].fail_until_ms = 0;
        pthread_mutex_unlock(&g_vb_dns_lock);
        launch = 1;
    }

    if (launch) {
        vb_dns_job_t* j = (vb_dns_job_t*)calloc(1, sizeof *j);
        pthread_t th;
        int started = 0;
        if (j) {
            j->idx = idx;
            snprintf(j->host, sizeof j->host, "%s", host);
            if (pthread_create(&th, NULL, vb_dns_thread, j) == 0) {
                pthread_detach(th);
                started = 1;
            } else {
                free(j);
            }
        }
        if (!started) {
            pthread_mutex_lock(&g_vb_dns_lock);
            if (g_vb_dns[idx].state == 1) {
                g_vb_dns[idx].state = 0;
                g_vb_dns[idx].fail_until_ms = vb_dns_now_ms() + VB_DNS_FAIL_TTL_MS;
            }
            pthread_mutex_unlock(&g_vb_dns_lock);
            return -1;
        }
    }

    for (;;) {
        pthread_mutex_lock(&g_vb_dns_lock);
        vb_dns_entry_t* e = &g_vb_dns[idx];
        if (e->state == 0) {
            unsigned int ip = e->ip;
            pthread_mutex_unlock(&g_vb_dns_lock);
            *out_addr = ip;
            return ip ? 0 : -1;
        }
        pthread_mutex_unlock(&g_vb_dns_lock);
        if (vb_dns_now_ms() - start >= wait_ms) return -1;
        usleep(VB_DNS_POLL_MS * 1000);
    }
}
