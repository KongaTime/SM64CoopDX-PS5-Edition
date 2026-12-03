/* sm64coopdx as a PS5 title (PPSA99640).
 *
 *   /app0                  the title folder (/data/homebrew/PPSA99640): eboot.bin, lang/, mods/, palettes/, dynos/
 *   /app0/user             the save folder (sys_user_path): sm64config.txt, saves, the ROM (baserom.us.z64), spvcache/
 *   /app0/sm64-log.txt     stderr and printf (the previous run's is sm64-log.prev.txt)
 *   /app0/sm64-args.txt    optional command line, e.g. "--client 192.168.1.20 7777" or "--server 7777"
 *   /app0/sm64-env.txt     optional NAME=VALUE lines (SM64_RES=2160 for 4K output)
 *
 * The ROM is the player's own copy of Super Mario 64 (US), put in /app0/user or /app0; the game checks it. */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sm64_main(int argc, char *argv[]);
void ps5_dump_init(void);
int sceKernelUsleep(unsigned int microseconds);

static void *log_flusher(void *arg) {
    (void)arg;
    for (;;) { sceKernelUsleep(500000); fflush(stderr); }
    return NULL;
}

static void open_log(void) {
    rename("/app0/sm64-log.txt", "/app0/sm64-log.prev.txt");
    if (freopen("/app0/sm64-log.txt", "w", stderr)) {
        static char buf[1 << 16];
        setvbuf(stderr, buf, _IOFBF, sizeof buf);
        pthread_t t;
        pthread_create(&t, NULL, log_flusher, NULL);
        pthread_detach(t);
    }
}

static void load_env(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        p[strcspn(p, "\r\n")] = 0;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(p, eq + 1, 1);
        fprintf(stderr, "[ps5] env %s=%s\n", p, eq + 1);
    }
    fclose(f);
}

static int load_args(const char *path, char **argv, int max) {
    int argc = 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        for (char *tok = strtok(line, " \t\r\n"); tok && argc < max; tok = strtok(NULL, " \t\r\n"))
            argv[argc++] = strdup(tok);
    }
    fclose(f);
    return argc;
}

/* SM64_NETTEST=1 (sm64-env.txt): before the game starts, the direct-connect socket as the game makes it
 * (src/pc/network/socket: IPv6, IPV6_V6ONLY off, non-blocking, port 7777), then 20 s of listening, logging every
 * datagram that arrives (address it came from), and the same on a plain IPv4 socket on 7778. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <time.h>
static void net_selftest(void) {
    int s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    fprintf(stderr, "[net] socket(AF_INET6) -> %d (errno %d)\n", s6, s6 < 0 ? errno : 0);
    if (s6 >= 0) {
        int off = 0, on = 1;
        fprintf(stderr, "[net] IPV6_V6ONLY=0 -> %d (errno %d)\n", setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off), errno);
        fprintf(stderr, "[net] SO_REUSEADDR -> %d\n", setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on));
        fprintf(stderr, "[net] O_NONBLOCK -> %d\n", fcntl(s6, F_SETFL, fcntl(s6, F_GETFL, 0) | O_NONBLOCK));
        int nb = 1;
        fprintf(stderr, "[net] FIONBIO -> %d (errno %d)\n", ioctl(s6, FIONBIO, &nb), errno);
        errno = 0;
        fprintf(stderr, "[net] SO_NBIO (0x1200) -> %d (errno %d)\n", setsockopt(s6, SOL_SOCKET, 0x1200, &nb, sizeof nb), errno);
        fflush(stderr);
        struct timespec t0, t1;
        char tmp[16];
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int e = (int)recv(s6, tmp, sizeof tmp, 0);
        int en = errno;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        fprintf(stderr, "[net] empty recv -> %d (errno %d) in %ld us\n", e, en,
                (long)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000));
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof a);
        a.sin6_family = AF_INET6;
        a.sin6_addr = in6addr_any;
        a.sin6_port = htons(7777);
        int rc = bind(s6, (struct sockaddr *)&a, sizeof a);
        fprintf(stderr, "[net] bind([::]:7777) -> %d (errno %d)\n", rc, rc < 0 ? errno : 0);
    }
    int s4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in b;
    memset(&b, 0, sizeof b);
    b.sin_family = AF_INET;
    b.sin_port = htons(7778);
    int rc4 = bind(s4, (struct sockaddr *)&b, sizeof b);
    fcntl(s4, F_SETFL, fcntl(s4, F_GETFL, 0) | O_NONBLOCK);
    fprintf(stderr, "[net] socket(AF_INET) %d, bind(0.0.0.0:7778) -> %d (errno %d)\n", s4, rc4, rc4 < 0 ? errno : 0);
    fflush(stderr);
    for (int t = 0; t < 200; t++) {
        char buf[256], ip[64];
        struct sockaddr_storage from;
        socklen_t fl = sizeof from;
        int n = s6 >= 0 ? (int)recvfrom(s6, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl) : -1;
        if (n >= 0) {
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&from)->sin6_addr, ip, sizeof ip);
            fprintf(stderr, "[net] 7777 (IPv6 socket) got %d bytes from %s\n", n, ip);
            sendto(s6, "pong6", 5, 0, (struct sockaddr *)&from, fl);
        }
        fl = sizeof from;
        n = (int)recvfrom(s4, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n >= 0) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)&from)->sin_addr, ip, sizeof ip);
            fprintf(stderr, "[net] 7778 (IPv4 socket) got %d bytes from %s\n", n, ip);
            sendto(s4, "pong4", 5, 0, (struct sockaddr *)&from, fl);
        }
        fflush(stderr);
        sceKernelUsleep(100000);
    }
    if (s6 >= 0) close(s6);
    close(s4);
    fprintf(stderr, "[net] self-test done\n");
}

/* libjuice (CoopNet's peer-to-peer links) logs to stdout by default; send it to the log file */
typedef void (*juice_log_cb_t)(int level, const char *message);
void juice_set_log_handler(juice_log_cb_t cb);
static void juice_log(int level, const char *message) { fprintf(stderr, "[juice %d] %s\n", level, message); }

/* Closing the title: the system shell ends it (sceSystemServiceLoadExec("exit")), as the PS5 RetroArch port does;
 * a title's own exit() raises SIGSYS. The shell does it asynchronously, so this waits. */
int sceSystemServiceLoadExec(const char *path, char *const argv[]);
void ps5_quit(void) {
    fprintf(stderr, "[ps5] quitting to the home screen\n");
    fflush(NULL);
    int rc = sceSystemServiceLoadExec("exit", NULL);
    fprintf(stderr, "[ps5] sceSystemServiceLoadExec(exit) -> 0x%08x\n", (unsigned)rc);
    fflush(stderr);
    if (rc >= 0) for (;;) sceKernelUsleep(100000);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    open_log();
    juice_set_log_handler(juice_log);
    fprintf(stderr, "[ps5] sm64coopdx PS5 title starting\n");
    ps5_dump_init();
    mkdir("/app0/user", 0777);
    load_env("/app0/sm64-env.txt");
    if (getenv("SM64_NETTEST") && getenv("SM64_NETTEST")[0] == '1') net_selftest();
    if (chdir("/app0") != 0) fprintf(stderr, "[ps5] chdir /app0: %s\n", strerror(errno));

    static char *args[64];
    int n = 0;
    args[n++] = "/app0/eboot.bin";
    n += load_args("/app0/sm64-args.txt", args + n, 60);
    args[n] = NULL;
    for (int i = 1; i < n; i++) fprintf(stderr, "[ps5] arg %d: %s\n", i, args[i]);
    fflush(stderr);
    const int rc = sm64_main(n, args);
    fprintf(stderr, "[ps5] sm64_main returned %d\n", rc);
    fflush(stderr);
    return rc;
}
