// Payload-build getaddrinfo wrapper: all name lookups (libcurl's threaded
// resolver included) go through the bounded resolver instead of the SDK
// libc's getaddrinfo -> sceNetResolverStartNtoa(timeout=0, retry=0) path.
// The result is built here directly, so the libc getaddrinfo (with its
// getifaddrs() path for some hint flags) is never entered.
// Linked with -Wl,--wrap=getaddrinfo (see build-service.sh).

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <netdb.h>

int vb_resolve_ipv4(const char* host_in, unsigned int* out_addr, int wait_ms);

int __wrap_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                       struct addrinfo** res) {
    if (res) *res = NULL;
    if (!res) return EAI_FAIL;
    if (!node && !service) return EAI_NONAME;

    int socktype = SOCK_STREAM;
    int proto = 0;
    int flags = 0;
    int family = AF_UNSPEC;
    if (hints) {
        family = hints->ai_family;
        if (hints->ai_socktype) socktype = hints->ai_socktype;
        if (hints->ai_protocol) proto = hints->ai_protocol;
        flags = hints->ai_flags;
    }
    if (family != AF_UNSPEC && family != AF_INET) return EAI_FAMILY;
    if (socktype != SOCK_STREAM && socktype != SOCK_DGRAM && socktype != SOCK_RAW) return EAI_SOCKTYPE;
    if (!proto) proto = (socktype == SOCK_DGRAM) ? IPPROTO_UDP : (socktype == SOCK_RAW ? IPPROTO_RAW : IPPROTO_TCP);

    int port = 0;
    if (service && *service) {
        if (!strcasecmp(service, "http")) port = 80;
        else if (!strcasecmp(service, "https")) port = 443;
        else if (!strcasecmp(service, "ftp")) port = 21;
        else {
            char* end = NULL;
            long v = strtol(service, &end, 10);
            if (!end || *end || v <= 0 || v > 65535) return EAI_SERVICE;
            port = (int)v;
        }
    }

    unsigned int ip = 0;
    if (node && *node) {
        struct in_addr num;
        if (inet_pton(AF_INET, node, &num) == 1) {
            ip = num.s_addr;
        } else if (flags & AI_NUMERICHOST) {
            return EAI_NONAME;
        } else if (vb_resolve_ipv4(node, &ip, 6500) != 0 || ip == 0) {
            return EAI_AGAIN;
        }
    } else if (!(flags & AI_PASSIVE)) {
        ip = htonl(0x7f000001u); /* 127.0.0.1 */
    }

    struct sockaddr_in* sa = (struct sockaddr_in*)calloc(1, sizeof *sa);
    struct addrinfo* ai = (struct addrinfo*)calloc(1, sizeof *ai);
    if (!sa || !ai) {
        free(sa);
        free(ai);
        return EAI_MEMORY;
    }
    sa->sin_family = AF_INET;
    sa->sin_port = htons((unsigned short)port);
    sa->sin_addr.s_addr = ip;
    ai->ai_family = AF_INET;
    ai->ai_socktype = socktype;
    ai->ai_protocol = proto;
    ai->ai_addrlen = (socklen_t)sizeof *sa;
    ai->ai_addr = (struct sockaddr*)sa;
    ai->ai_canonname = (node && (flags & AI_CANONNAME)) ? strdup(node) : NULL;
    ai->ai_next = NULL;
    *res = ai;
    return 0;
}
