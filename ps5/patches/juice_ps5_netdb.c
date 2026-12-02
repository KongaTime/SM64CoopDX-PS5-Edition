/* See juice_ps5_netdb.h. Numeric addresses go through inet_pton/inet_ntop, a NULL node gives the wildcard
 * addresses (passive) or loopback, and names are looked up with gethostbyname (IPv4), which works on the console. */
#define JUICE_PS5_NETDB_IMPL
#include "juice_ps5_netdb.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int add(struct addrinfo **head, struct addrinfo ***tail, int family, const void *addr, uint16_t port,
               const struct addrinfo *hints) {
    struct addrinfo *ai = calloc(1, sizeof *ai + sizeof(struct sockaddr_in6));
    if (!ai) return EAI_MEMORY;
    struct sockaddr *sa = (struct sockaddr *)(ai + 1);
    if (family == AF_INET6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)sa;
        s6->sin6_len = sizeof *s6;
        s6->sin6_family = AF_INET6;
        s6->sin6_port = htons(port);
        memcpy(&s6->sin6_addr, addr, sizeof s6->sin6_addr);
        ai->ai_addrlen = sizeof *s6;
    } else {
        struct sockaddr_in *s4 = (struct sockaddr_in *)sa;
        s4->sin_len = sizeof *s4;
        s4->sin_family = AF_INET;
        s4->sin_port = htons(port);
        memcpy(&s4->sin_addr, addr, sizeof s4->sin_addr);
        ai->ai_addrlen = sizeof *s4;
    }
    ai->ai_family = family;
    ai->ai_socktype = hints && hints->ai_socktype ? hints->ai_socktype : SOCK_DGRAM;
    ai->ai_protocol = hints && hints->ai_protocol ? hints->ai_protocol : IPPROTO_UDP;
    ai->ai_addr = sa;
    **tail = ai;
    *tail = &ai->ai_next;
    (void)head;
    return 0;
}

int juice_ps5_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    *res = NULL;
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int flags = hints ? hints->ai_flags : 0;
    long port = 0;
    if (service && *service) {
        char *end;
        port = strtol(service, &end, 10);
        if (*end || port < 0 || port > 65535) return EAI_SERVICE;
    }
    struct addrinfo *head = NULL, **tail = &head;
    int rc = 0;
    const int want6 = family == AF_UNSPEC || family == AF_INET6;
    const int want4 = family == AF_UNSPEC || family == AF_INET;
    if (!node) {
        if (flags & AI_PASSIVE) {
            struct in6_addr any6 = IN6ADDR_ANY_INIT;
            struct in_addr any4 = { htonl(INADDR_ANY) };
            if (want6) rc = add(&head, &tail, AF_INET6, &any6, (uint16_t)port, hints);
            if (!rc && want4) rc = add(&head, &tail, AF_INET, &any4, (uint16_t)port, hints);
        } else {
            struct in6_addr lo6 = IN6ADDR_LOOPBACK_INIT;
            struct in_addr lo4 = { htonl(INADDR_LOOPBACK) };
            if (want6) rc = add(&head, &tail, AF_INET6, &lo6, (uint16_t)port, hints);
            if (!rc && want4) rc = add(&head, &tail, AF_INET, &lo4, (uint16_t)port, hints);
        }
    } else {
        struct in6_addr a6;
        struct in_addr a4;
        char tmp[64];
        /* "fe80::1%2" style scope suffixes: drop the scope */
        snprintf(tmp, sizeof tmp, "%s", node);
        char *pct = strchr(tmp, '%');
        if (pct) *pct = 0;
        if (inet_pton(AF_INET, tmp, &a4) == 1) {
            if (!want4) return EAI_FAMILY;
            rc = add(&head, &tail, AF_INET, &a4, (uint16_t)port, hints);
        } else if (inet_pton(AF_INET6, tmp, &a6) == 1) {
            if (!want6) return EAI_FAMILY;
            rc = add(&head, &tail, AF_INET6, &a6, (uint16_t)port, hints);
        } else {
            if (flags & AI_NUMERICHOST) return EAI_NONAME;
            if (!want4) return EAI_NONAME;
            struct hostent *he = gethostbyname(node);
            if (!he || he->h_addrtype != AF_INET || !he->h_addr_list) return EAI_NONAME;
            for (char **p = he->h_addr_list; *p && !rc; p++) rc = add(&head, &tail, AF_INET, *p, (uint16_t)port, hints);
        }
    }
    if (rc) { juice_ps5_freeaddrinfo(head); return rc; }
    if (!head) return EAI_NONAME;
    *res = head;
    return 0;
}

void juice_ps5_freeaddrinfo(struct addrinfo *ai) {
    while (ai) {
        struct addrinfo *next = ai->ai_next;
        free(ai);
        ai = next;
    }
}

int juice_ps5_getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host, socklen_t hostlen, char *serv,
                          socklen_t servlen, int flags) {
    (void)flags;   /* libjuice only asks for numeric host and service */
    uint16_t port;
    if (sa->sa_family == AF_INET && salen >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        if (host && !inet_ntop(AF_INET, &s4->sin_addr, host, hostlen)) return EAI_OVERFLOW;
        port = ntohs(s4->sin_port);
    } else if (sa->sa_family == AF_INET6 && salen >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        if (host && !inet_ntop(AF_INET6, &s6->sin6_addr, host, hostlen)) return EAI_OVERFLOW;
        port = ntohs(s6->sin6_port);
    } else {
        return EAI_FAMILY;
    }
    if (serv && servlen) {
        int n = snprintf(serv, servlen, "%u", port);
        if (n < 0 || (socklen_t)n >= servlen) return EAI_OVERFLOW;
    }
    return 0;
}
