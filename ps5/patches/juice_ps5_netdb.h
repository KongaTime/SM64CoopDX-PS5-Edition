/* libjuice on the PS5: getaddrinfo / freeaddrinfo / getnameinfo that do not depend on the console's resolver.
 * The console's getaddrinfo fails for a passive bind (NULL host), which is how libjuice opens every peer socket.
 * Force-included into libjuice's sources by ps5/tools/build-coopnet.sh; the code is juice_ps5_netdb.c. */
#pragma once
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>

#ifdef __cplusplus
extern "C" {
#endif
int juice_ps5_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
void juice_ps5_freeaddrinfo(struct addrinfo *ai);
int juice_ps5_getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host, socklen_t hostlen, char *serv,
                          socklen_t servlen, int flags);
#ifdef __cplusplus
}
#endif

#ifndef JUICE_PS5_NETDB_IMPL
#define getaddrinfo juice_ps5_getaddrinfo
#define freeaddrinfo juice_ps5_freeaddrinfo
#define getnameinfo juice_ps5_getnameinfo
#endif
