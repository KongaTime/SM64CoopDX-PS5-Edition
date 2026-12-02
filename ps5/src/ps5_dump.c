/* Where is every thread? Create /app0/dump.txt (any content) and each registered thread writes its call stack to the
 * log: "[dump] thread N entry +OFF: +OFF +OFF ..." as offsets from the image start. ps5/tools/sym.sh turns those into
 * functions and lines against build/us_pc/sm64coopdx. Needs frame pointers (the PS5 build has -fno-omit-frame-pointer). */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

int sceKernelUsleep(unsigned int microseconds);
extern char __image_start[];

#define MAX_THREADS 64
static struct { pthread_t t; uintptr_t entry; } s_thr[MAX_THREADS];
static int s_nthr;
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_done;

void ps5_dump_register_self(void *entry) {
    pthread_mutex_lock(&s_mu);
    if (s_nthr < MAX_THREADS) { s_thr[s_nthr].t = pthread_self(); s_thr[s_nthr].entry = (uintptr_t)entry; s_nthr++; }
    pthread_mutex_unlock(&s_mu);
}

static void on_sig(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    const ucontext_t *uc = (const ucontext_t *)ctx;
    const uintptr_t base = (uintptr_t)__image_start;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.mc_rip;
    uintptr_t rbp = (uintptr_t)uc->uc_mcontext.mc_rbp;
    const uintptr_t rsp = (uintptr_t)uc->uc_mcontext.mc_rsp;
    int self = -1;
    for (int i = 0; i < s_nthr; i++) if (pthread_equal(s_thr[i].t, pthread_self())) self = i;
    char line[1024];
    int n = snprintf(line, sizeof line, "[dump] thread %d entry +%lx: +%lx", self,
                     (unsigned long)(self >= 0 ? s_thr[self].entry - base : 0), (unsigned long)(rip - base));
    for (int d = 0; d < 40 && rbp && !(rbp & 7) && rbp >= rsp && rbp < rsp + (64u << 20); d++) {
        const uintptr_t *fp = (const uintptr_t *)rbp;
        const uintptr_t ret = fp[1];
        if (n < (int)sizeof line - 24) n += snprintf(line + n, sizeof line - n, " +%lx", (unsigned long)(ret - base));
        if (fp[0] <= rbp) break;
        rbp = fp[0];
    }
    fprintf(stderr, "%s\n", line);
    __atomic_store_n(&s_done, 1, __ATOMIC_RELEASE);
}

static void *watcher(void *arg) {
    (void)arg;
    for (;;) {
        sceKernelUsleep(1000000);
        if (access("/app0/dump.txt", F_OK) != 0) continue;
        unlink("/app0/dump.txt");
        pthread_mutex_lock(&s_mu);
        const int n = s_nthr;
        pthread_mutex_unlock(&s_mu);
        fprintf(stderr, "[dump] %d threads\n", n);
        for (int i = 0; i < n; i++) {
            s_done = 0;
            if (pthread_kill(s_thr[i].t, SIGUSR2) != 0) { fprintf(stderr, "[dump] thread %d: gone\n", i); continue; }
            for (int w = 0; w < 200 && !__atomic_load_n(&s_done, __ATOMIC_ACQUIRE); w++) sceKernelUsleep(1000);
            if (!s_done) fprintf(stderr, "[dump] thread %d: no answer\n", i);
        }
        fflush(stderr);
    }
    return NULL;
}

void ps5_dump_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, NULL);
    ps5_dump_register_self((void *)ps5_dump_init);
    pthread_t t;
    pthread_create(&t, NULL, watcher, NULL);
    pthread_detach(t);
}
