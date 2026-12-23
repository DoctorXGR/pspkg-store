// libc shims for the in-process console service (switchd fallback).
//
// switchd.elf is normally a payload linked against the SDK's static FreeBSD
// libc. When the same service objects are linked into the native title, a few
// symbols they need either are missing from libSceLibcInternal/libkernel or
// are only exported by libScePosixForWebKit (a system library a native title
// does not load, so calls jump to address 0). This file supplies them:
//   - strcasestr, fnmatch, mkstemp
//   - getaddrinfo / freeaddrinfo / gai_strerror / gethostbyname / getnameinfo
//     via libSceNet's resolver (mirrors ps5-payload-sdk libc/netdb.c)
//   - time_r/timegm, pipe2, getpwuid_r, dladdr, _setjmp/_longjmp, ...
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include <dlfcn.h>
#include <setjmp.h>
#include <langinfo.h>
#include <net/if.h>
#include <pwd.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* --- time ------------------------------------------------------------- */

static volatile int g_time_lock;

static void time_lock(void) {
    while (__sync_lock_test_and_set(&g_time_lock, 1)) usleep(50);
}
static void time_unlock(void) { __sync_lock_release(&g_time_lock); }

struct tm* gmtime_r(const time_t* t, struct tm* out) {
    if (!t || !out) return NULL;
    time_lock();
    struct tm* r = gmtime(t);
    if (r) *out = *r;
    time_unlock();
    return r ? out : NULL;
}

struct tm* localtime_r(const time_t* t, struct tm* out) {
    if (!t || !out) return NULL;
    time_lock();
    struct tm* r = localtime(t);
    if (r) *out = *r;
    time_unlock();
    return r ? out : NULL;
}

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant). */
static long long days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + (long long)doe - 719468LL;
}

time_t timegm(struct tm* tm) {
    if (!tm) { errno = EINVAL; return (time_t)-1; }
    int y = tm->tm_year + 1900;
    int m = tm->tm_mon + 1;
    int d = tm->tm_mday;
    long long days = days_from_civil(y, m, d);
    long long secs = days * 86400LL + (long long)tm->tm_hour * 3600LL +
                     (long long)tm->tm_min * 60LL + (long long)tm->tm_sec;
    long long wd = (days + 4) % 7; /* 1970-01-01 was a Thursday */
    if (wd < 0) wd += 7;
    tm->tm_wday = (int)wd;
    tm->tm_yday = (int)(days - days_from_civil(y, 1, 1));
    return (time_t)secs;
}

/* --- string helpers --------------------------------------------------- */

char* strcasestr(const char* hay, const char* needle) {
    if (!hay || !needle) return NULL;
    size_t nl = strlen(needle);
    if (nl == 0) return (char*)hay;
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, nl) == 0) return (char*)hay;
    }
    return NULL;
}

/* fnmatch: simple glob with stars, ?, and [set] classes (used by libarchive). */
static int fnmatch_rec(const char* pat, const char* str, int flags) {
    const int pathname = (flags & FNM_PATHNAME) != 0;
#ifdef FNM_CASEFOLD
    const int casefold = (flags & FNM_CASEFOLD) != 0;
#else
    const int casefold = 0;
#endif
    for (;;) {
        char pc = *pat++;
        if (pc == 0) return *str == 0 ? 0 : FNM_NOMATCH;
        if (pc == '*') {
            while (*pat == '*') pat++;
            if (*pat == 0) {
                if (pathname && strchr(str, '/')) return FNM_NOMATCH;
                return 0;
            }
            for (;;) {
                if (fnmatch_rec(pat, str, flags) == 0) return 0;
                if (*str == 0) return FNM_NOMATCH;
                if (pathname && *str == '/') return FNM_NOMATCH;
                str++;
            }
        }
        if (*str == 0) return FNM_NOMATCH;
        if (pc == '?') {
            if (pathname && *str == '/') return FNM_NOMATCH;
            str++;
            continue;
        }
        if (pc == '[') {
            if (pathname && *str == '/') return FNM_NOMATCH;
            const char* p = pat;
            int neg = 0;
            if (*p == '!' || *p == '^') { neg = 1; p++; }
            int matched = 0;
            char c = *str;
            while (*p && *p != ']') {
                char lo = *p++;
                if (*p == '-' && p[1] && p[1] != ']') {
                    p++;
                    char hi = *p++;
                    char cc = c;
                    if (casefold) { cc = (char)tolower((unsigned char)cc); lo = (char)tolower((unsigned char)lo); hi = (char)tolower((unsigned char)hi); }
                    if (cc >= lo && cc <= hi) matched = 1;
                } else {
                    char cc = c;
                    if (casefold) { cc = (char)tolower((unsigned char)cc); lo = (char)tolower((unsigned char)lo); }
                    if (cc == lo) matched = 1;
                }
            }
            if (*p == ']') p++;
            if (matched == neg) return FNM_NOMATCH;
            pat = p;
            str++;
            continue;
        }
        if (pc == '\\' && !(flags & FNM_NOESCAPE) && *pat) pc = *pat++;
        {
            char cc = *str;
            if (casefold) { cc = (char)tolower((unsigned char)cc); pc = (char)tolower((unsigned char)pc); }
            if (pc != cc) return FNM_NOMATCH;
        }
        str++;
    }
}

int fnmatch(const char* pat, const char* str, int flags) {
    if (!pat || !str) return FNM_NOMATCH;
    return fnmatch_rec(pat, str, flags);
}

/* --- filesystem helpers ----------------------------------------------- */

unsigned int if_nametoindex(const char* name) {
    (void)name;
    return 0;
}

int mkstemps(char* template_name, int suffix_length) {
    static const char letters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    static unsigned counter;
    const size_t length = template_name ? strlen(template_name) : 0;
    if (suffix_length < 0 || length < (size_t)suffix_length + 6u) { errno = EINVAL; return -1; }
    char* name = template_name + length - (size_t)suffix_length - 6u;
    for (int i = 0; i < 6; ++i)
        if (name[i] != 'X') { errno = EINVAL; return -1; }
    for (int attempt = 0; attempt < 100; ++attempt) {
        unsigned long long value = (unsigned long long)time(NULL) * 1000003ull +
                                   (unsigned long long)__atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED) * 2654435761ull;
        for (int i = 0; i < 6; ++i) {
            name[i] = letters[value % 36u];
            value /= 36u;
        }
        int file = open(template_name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (file >= 0 || errno != EEXIST) return file;
    }
    errno = EEXIST;
    return -1;
}

int mkstemp(char* template_name) { return mkstemps(template_name, 0); }

/* --- misc ------------------------------------------------------------- */

char* nl_langinfo(nl_item item) {
    (void)item;
    static char empty[1] = {0};
    return empty;
}

int ___mb_cur_max(void) { return 1; }

int dladdr(const void* addr, Dl_info* info) {
    (void)addr;
    if (info) memset(info, 0, sizeof(*info));
    return 0;
}

int _setjmp(jmp_buf env) { return setjmp(env); }
void _longjmp(jmp_buf env, int val) { longjmp(env, val); }

ssize_t recvmmsg(int fd, struct mmsghdr* msgvec, size_t vlen, int flags,
                 const struct timespec* timeout) {
    (void)fd; (void)msgvec; (void)vlen; (void)flags; (void)timeout;
    errno = ENOSYS;
    return -1;
}

ssize_t sendmmsg(int fd, struct mmsghdr* msgvec, size_t vlen, int flags) {
    (void)fd; (void)msgvec; (void)vlen; (void)flags;
    errno = ENOSYS;
    return -1;
}

int pipe2(int fds[2], int flags) {
    if (pipe(fds) != 0) return -1;
    if (flags & O_NONBLOCK) {
        int f0 = fcntl(fds[0], F_GETFL, 0);
        int f1 = fcntl(fds[1], F_GETFL, 0);
        if (f0 >= 0) fcntl(fds[0], F_SETFL, f0 | O_NONBLOCK);
        if (f1 >= 0) fcntl(fds[1], F_SETFL, f1 | O_NONBLOCK);
    }
    if (flags & O_CLOEXEC) {
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    }
    return 0;
}

int getpwuid_r(uid_t uid, struct passwd* pwd, char* buf, size_t buflen,
               struct passwd** result) {
    (void)uid; (void)pwd; (void)buf; (void)buflen;
    if (result) *result = NULL; /* no netrc lookup: curl skips the file */
    return 0;
}

/* The title's libc rejects fcntl(F_SETFD, FD_CLOEXEC) with EINVAL, which makes
   libcurl fail every socket ("fcntl set CLOEXEC: Invalid argument"). PS5 has
   no exec, so CLOEXEC is meaningless: accept it locally and forward every
   other command (F_GETFL/F_SETFL, locks, ...) to the real libc fcntl.
   All references are routed here with --wrap=fcntl. */
extern int __real_fcntl(int fd, int cmd, ...);

int __wrap_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    if (cmd == F_SETFD) return 0;   /* accept/ignore FD_CLOEXEC */
    if (cmd == F_GETFD) return 0;   /* nothing is ever marked close-on-exec */
    return __real_fcntl(fd, cmd, arg);
}

/* libarchive's zstd reader calls these weak trace hooks when a build has them
   enabled; the bundled libzstd.a leaves them undefined. */
void ZSTD_trace_decompress_begin(void* trace) { (void)trace; }
void ZSTD_trace_decompress_end(void* trace) { (void)trace; }

/* --- name resolution via libSceNet's resolver -------------------------- */

int sceNetPoolCreate(const char* name, int size, int flags);
int sceNetPoolDestroy(int id);
int sceNetResolverCreate(const char* name, int pool, int flags);
int sceNetResolverDestroy(int id);
int sceNetResolverStartNtoa(int rid, const char* hostname, unsigned int* addr, int timeout, int retry, int flags);
int sceNetResolverStartAton(int rid, const unsigned int* addr, char* hostname, int len, int timeout, int retry, int flags);
int* sceNetErrnoLoc(void);

void slog(const char* fmt, ...); /* from switchd.o when linked in-process */

/* Bounded, cached resolver from dns_bound.c. The old path called
   sceNetResolverStartNtoa(..., timeout=0, retry=0) directly, and a dropped
   DNS reply could block a lookup (and the whole worker) for minutes. */
int vb_resolve_ipv4(const char* host_in, unsigned int* out_addr, int wait_ms);

static int resolve_ntoa(const char* hostname, unsigned int* addr) {
    if (!hostname || !addr) return -1;
    return vb_resolve_ipv4(hostname, addr, 0) == 0 ? 0 : -1;
}

static int resolve_aton(const unsigned int* addr, char* hostname, size_t size) {
    int pool = -1, res = -1, err = 0;
    if ((pool = sceNetPoolCreate("", 0x4000, 0)) < 0) {
        int* ep = sceNetErrnoLoc();
        err = ep ? *ep : -1;
    } else if ((res = sceNetResolverCreate("", pool, 0)) < 0) {
        int* ep = sceNetErrnoLoc();
        err = ep ? *ep : -1;
    } else if (sceNetResolverStartAton(res, addr, hostname, (int)size, 0, 0, 0) < 0) {
        int* ep = sceNetErrnoLoc();
        err = ep ? *ep : -1;
    }
    if (res >= 0) sceNetResolverDestroy(res);
    if (pool >= 0) sceNetPoolDestroy(pool);
    return err;
}

static const char* gai_errs[] = {
    "Success",
    "Address family for hostname not supported",
    "Temporary failure in name resolution",
    "Invalid value for ai_flags",
    "Non-recoverable failure in name resolution",
    "ai_family not supported",
    "Memory allocation failure",
    "No address associated with hostname",
    "hostname nor servname provided, or not known",
    "servname not supported for ai_socktype",
    "ai_socktype not supported",
    "System error returned in errno",
    "Invalid value for hints",
    "Resolved protocol is unknown",
    "Argument buffer overflow"
};

const char* gai_strerror(int err) {
    static char buf[64];
    if (err >= 0 && err < (int)(sizeof gai_errs / sizeof gai_errs[0])) return gai_errs[err];
    snprintf(buf, sizeof buf, "Unknown network error code 0x%08x", (unsigned)err);
    return buf;
}

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** res) {
    if (!res) return EAI_NONAME;
    *res = NULL;
    if (!node && !service) return EAI_NONAME;

    int socktype = SOCK_STREAM;
    int proto = IPPROTO_TCP;
    int flags = 0;
    if (hints) {
        if (hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET) return EAI_FAMILY;
        if (hints->ai_socktype) socktype = hints->ai_socktype;
        if (hints->ai_protocol) proto = hints->ai_protocol;
        else if (socktype == SOCK_DGRAM) proto = IPPROTO_UDP;
        flags = hints->ai_flags;
    }
    if (socktype != SOCK_STREAM && socktype != SOCK_DGRAM && socktype != SOCK_RAW) return EAI_SOCKTYPE;

    int port = 0;
    if (service && *service) {
        if (!strcasecmp(service, "http")) port = 80;
        else if (!strcasecmp(service, "https")) port = 443;
        else {
            char* end = NULL;
            long v = strtol(service, &end, 10);
            if (!end || *end || v <= 0 || v > 65535) return EAI_SERVICE;
            port = (int)v;
        }
    }

    struct in_addr in;
    memset(&in, 0, sizeof in);
    if (node && *node) {
        if (inet_pton(AF_INET, node, &in) != 1) {
            if (flags & AI_NUMERICHOST) return EAI_NONAME;
            if (resolve_ntoa(node, &in.s_addr) != 0) return EAI_FAIL;
        }
    } else if (!(flags & AI_PASSIVE)) {
        in.s_addr = htonl(INADDR_LOOPBACK);
    }

    struct sockaddr_in* sa = (struct sockaddr_in*)calloc(1, sizeof(*sa));
    if (!sa) return EAI_MEMORY;
    sa->sin_family = AF_INET;
    sa->sin_port = htons((unsigned short)port);
    sa->sin_addr = in;

    struct addrinfo* ai = (struct addrinfo*)calloc(1, sizeof(*ai));
    if (!ai) { free(sa); return EAI_MEMORY; }
    ai->ai_family = AF_INET;
    ai->ai_socktype = socktype;
    ai->ai_protocol = proto;
    ai->ai_addrlen = (socklen_t)sizeof(*sa);
    ai->ai_addr = (struct sockaddr*)sa;
    ai->ai_next = NULL;
    if ((flags & AI_CANONNAME) && node) ai->ai_canonname = strdup(node);
    *res = ai;
    return 0;
}

void freeaddrinfo(struct addrinfo* res) {
    while (res) {
        struct addrinfo* next = res->ai_next;
        if (res->ai_canonname) free(res->ai_canonname);
        if (res->ai_addr) free(res->ai_addr);
        free(res);
        res = next;
    }
}

int gethostbyname_r(const char* name, struct hostent* ret, char* buf, size_t buflen,
                    struct hostent** result, int* h_errnop) {
    (void)h_errnop;
    if (!name || !ret || !result) return EINVAL;
    size_t need = strlen(name) + 1 + 2 * sizeof(char*) + sizeof(struct in_addr) + sizeof(char*);
    if (need > buflen) return ERANGE;
    struct in_addr in;
    if (resolve_ntoa(name, &in.s_addr) != 0) { *result = NULL; return 0; }
    ret->h_name = buf;
    strcpy(ret->h_name, name);
    buf += strlen(name) + 1;
    ret->h_addr_list = (char**)buf;
    buf += 2 * sizeof(char*);
    ret->h_addr_list[0] = buf;
    memcpy(ret->h_addr_list[0], &in, sizeof in);
    buf += sizeof in;
    ret->h_addr_list[1] = NULL;
    ret->h_aliases = (char**)buf;
    ret->h_aliases[0] = NULL;
    ret->h_addrtype = AF_INET;
    ret->h_length = (int)sizeof(struct in_addr);
    *result = ret;
    return 0;
}

struct hostent* gethostbyname(const char* name) {
    static struct in_addr inaddr;
    static char host[NI_MAXHOST];
    static char* addr_list[2];
    static char* aliases[1];
    static struct hostent h;
    if (!name) return NULL;
    if (resolve_ntoa(name, &inaddr.s_addr) != 0) return NULL;
    addr_list[0] = (char*)&inaddr;
    addr_list[1] = NULL;
    aliases[0] = NULL;
    snprintf(host, sizeof host, "%s", name);
    h.h_name = host;
    h.h_addr_list = addr_list;
    h.h_aliases = aliases;
    h.h_addrtype = AF_INET;
    h.h_length = (int)sizeof(struct in_addr);
    return &h;
}

int getnameinfo(const struct sockaddr* sa, socklen_t salen, char* host, size_t hostlen,
                char* serv, size_t servlen, int flags) {
    if (!sa || salen < (socklen_t)sizeof(struct sockaddr_in)) return EAI_FAIL;
    if (sa->sa_family != AF_INET) return EAI_FAMILY;
    const struct sockaddr_in* sin = (const struct sockaddr_in*)sa;
    if (host && hostlen > 0) {
        if (!(flags & NI_NUMERICHOST) &&
            resolve_aton(&sin->sin_addr.s_addr, host, hostlen) == 0) {
            /* reverse lookup succeeded */
        } else if (!inet_ntop(AF_INET, &sin->sin_addr, host, (socklen_t)hostlen)) {
            return EAI_SYSTEM;
        }
    }
    if (serv && servlen > 0) {
        if (!(flags & NI_NUMERICSERV)) {
            switch (ntohs(sin->sin_port)) {
                case 21: snprintf(serv, servlen, "ftp"); goto done;
                case 22: snprintf(serv, servlen, "ssh"); goto done;
                case 23: snprintf(serv, servlen, "telnet"); goto done;
                case 80: snprintf(serv, servlen, "http"); goto done;
                case 443: snprintf(serv, servlen, "https"); goto done;
                default: break;
            }
        }
        snprintf(serv, servlen, "%u", (unsigned)ntohs(sin->sin_port));
    }
done:
    return 0;
}
