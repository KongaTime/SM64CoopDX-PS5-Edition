// SPDX-License-Identifier: GPL-3.0-or-later
// Every thread the title starts: the IEEE floating-point state, and C++ thread_local destructors on the console.
//
// The C++ runtime registers them through __cxa_thread_atexit_impl, which the console's C library does not export: the
// module converter refuses a title that imports it ("no public SDK stub exports required symbol"). This defines it.
// The destructors must run when the thread's function returns, before libkernel's own key destructors free the thread's
// storage (the console's compiler emulates TLS, so that storage holds the thread_local objects): KongaTime's PS5_RPCS3
// libre layer measured that run after them they used freed memory (ps5/libre/threads/threads.c, which this follows).
// So the title's link wraps pthread_create and pthread_exit (ps5/CMakeLists.txt, ps5_title): a thread runs its function
// through a trampoline that runs the destructors after it, and pthread_exit runs them first. A thread that ends some
// other way still runs them, from a pthread key destructor (the fallback, in no fixed order with libkernel's).
#include <ps5platform/heap.h>
#include <ps5platform/shm.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include <atomic>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <stdlib.h>
#include <vector>

namespace {

struct Destructor {
    void (*run)(void *);
    void *object;
    Destructor *next;
};

pthread_key_t g_key;
pthread_once_t g_once = PTHREAD_ONCE_INIT;

void run_list(void *head);

void make_key() { pthread_key_create(&g_key, run_list); }

// This thread's destructors, newest first; one may register more, which run too.
void run_destructors() {
    pthread_once(&g_once, make_key);
    for (Destructor *d; (d = static_cast<Destructor *>(pthread_getspecific(g_key)));) {
        pthread_setspecific(g_key, d->next);
        d->run(d->object);
        free(d);
    }
}

void run_list(void *head) {
    pthread_setspecific(g_key, head);   // the key is cleared before its destructor runs: put the list back to walk it
    run_destructors();
}

struct Start {
    void *(*fn)(void *);
    void *arg;
    void *stack;   // ours (direct memory), retired when the thread ends
};

// Thread stacks in direct memory. pthread's own come from flexible memory, of which the console gives a title a few
// hundred MiB in all: with 8 MiB stacks (RADV's shader compiler needs them) the sixth P3 run had 34 MiB of it left at
// 5 s and ended in abort() at 7.5 s. A stack cannot be freed by the thread running on it, so an ended thread's stack is
// retired with a time, and freed by a later pthread_create once a second has passed (the thread is gone by then).
//
// GoW PS5: stacks as lazily backed virtual ranges. The runtime asks 256 MiB for every PPU and SPU host thread (deep
// lifted call chains), which Windows and Linux only reserve; backing them whole took 6 GB of the 12 GB pool at boot.
// A stack is a ps5platform virtual range: its top kInitial is backed at creation, the rest one 64 KiB unit at a time
// by the fault handler (gow_stack_fault, called from ascension/ps5/ps5_vm.cpp's SIGSEGV handler, which runs on the
// thread's alternate signal stack), the lowest kGuard never: an overflow still faults.
//
// All stacks live in ONE reservation, kSlots slots of kSlot bytes: the platform layer keeps only ~64 virtual ranges,
// and a range per stack made the 65th thread fail (EAGAIN) -- the SPU tasks the game then waited for never started,
// and it froze at its first 3D frame. A stack larger than a slot gets a slot (128 MiB: Windows reserves 256 MiB for
// these threads, they use a few).
constexpr size_t kInitial = size_t(1) << 20;
constexpr size_t kGuard = size_t(64) << 10;
constexpr size_t kAltStack = size_t(64) << 10;
constexpr size_t kSlot = size_t(128) << 20;
constexpr unsigned kSlots = 256;                          // 32 GiB of address space
// At 0x30_0000_0000: clear of the guest window (0x10_0000_0000, ps5_vm.cpp), the title heap (0x20_0000_0000, 16 GiB)
// and RADV's device memory (0x40_0000_0000). The first thread is made before the guest window is reserved.
constexpr uintptr_t kStackHint = 0x3000000000ull;
uintptr_t g_stack_base;                                   // the reservation, 0 = not yet (or refused)
uint8_t g_slot_used[kSlots];
std::once_flag g_stack_once;

void stack_region_init() {
    void *base = nullptr;
    if (ps5_vrange_reserve_at(reinterpret_cast<void *>(kStackHint), size_t(kSlots) * kSlot) == 0)
        g_stack_base = kStackHint;
    else if (ps5_vrange_reserve(size_t(kSlots) * kSlot, reinterpret_cast<void *>(kStackHint), kSlot, &base) == 0 && base)
        g_stack_base = reinterpret_cast<uintptr_t>(base);
    else
        fprintf(stderr, "[thread] reserving %zu GiB for thread stacks failed\n", (size_t(kSlots) * kSlot) >> 30);
}

void *stack_alloc(size_t size, size_t *got) {
    std::call_once(g_stack_once, stack_region_init);
    if (!g_stack_base) return nullptr;
    for (unsigned i = 0; i < kSlots; i++) {
        uint8_t z = 0;
        if (!__atomic_compare_exchange_n(&g_slot_used[i], &z, uint8_t(1), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        char *base = reinterpret_cast<char *>(g_stack_base + size_t(i) * kSlot);
        *got = size < kSlot ? (size + kGuard - 1) & ~(kGuard - 1) : kSlot;
        if (*got < kInitial) *got = kInitial;
        // sm64coopdx: no fault handler backs stacks lazily here, so the whole stack is committed now
        if (ps5_vrange_commit(base + kSlot - *got, *got, PROT_READ | PROT_WRITE) != 0) {
            __atomic_store_n(&g_slot_used[i], uint8_t(0), __ATOMIC_RELEASE);
            return nullptr;
        }
        return base + kSlot - *got;   // the stack is the top `got` bytes of its slot
    }
    return nullptr;
}
void stack_free(void *stack) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(stack);
    if (!g_stack_base || a < g_stack_base || a >= g_stack_base + size_t(kSlots) * kSlot) return;
    const unsigned i = unsigned((a - g_stack_base) / kSlot);
    ps5_vrange_decommit(reinterpret_cast<void *>(g_stack_base + size_t(i) * kSlot), kSlot);   // the memory goes back
    __atomic_store_n(&g_slot_used[i], uint8_t(0), __ATOMIC_RELEASE);
}

struct Retired {
    void *stack;
    time_t at;
};
std::mutex g_retired_mu;
std::vector<Retired> *g_retired;

void retire(void *stack) {
    if (!stack) return;
    std::lock_guard lk(g_retired_mu);
    if (!g_retired) g_retired = new std::vector<Retired>;
    g_retired->push_back({stack, time(nullptr)});
}
unsigned long g_stacks_live, g_threads_made;
void free_retired() {
    std::lock_guard lk(g_retired_mu);
    if (!g_retired) return;
    const time_t now = time(nullptr);
    for (size_t i = 0; i < g_retired->size();) {
        if (now - (*g_retired)[i].at >= 2) {
            stack_free((*g_retired)[i].stack);
            __atomic_fetch_sub(&g_stacks_live, 1, __ATOMIC_RELAXED);
            (*g_retired)[i] = g_retired->back();
            g_retired->pop_back();
        } else {
            ++i;
        }
    }
}
thread_local void *t_stack = nullptr;

// The console starts threads with flush-to-zero and denormals-are-zero set in MXCSR (bits 15 and 6), as it starts a title;
// _start clears them for the main thread only (title/fp_ieee.cpp). Code built here, the lifted guest code above all,
// expects IEEE denormals: the second console run's 03_fp and 05_neon_fp_mem got -0.0 where AArch64 gives a denormal.
void fp_ieee() {
    unsigned int control;
    __asm__ volatile("stmxcsr %0" : "=m"(control));
    control &= ~0x8040u;
    __asm__ volatile("ldmxcsr %0" : : "m"(control));
}

extern "C" void ps5_dump_register_self(void *entry);   // ps5/src/ps5_dump.c
void *trampoline(void *p) {
    const Start s = *static_cast<Start *>(p);
    free(p);
    fp_ieee();
    t_stack = s.stack;
    ps5_dump_register_self(reinterpret_cast<void *>(s.fn));
    // The alternate signal stack the guest-memory and stack fault handler runs on (a fault from a stack's own
    // unbacked page could not push a signal frame onto that stack).
    void *alt = ps5_heap_malloc(kAltStack);
    if (alt) {
        stack_t ss;
        memset(&ss, 0, sizeof ss);
        ss.ss_sp = alt;
        ss.ss_size = kAltStack;
        sigaltstack(&ss, nullptr);
    }
    void *result = s.fn(s.arg);
    run_destructors();
    if (alt) {
        stack_t ss;
        memset(&ss, 0, sizeof ss);
        ss.ss_flags = SS_DISABLE;
        sigaltstack(&ss, nullptr);
        ps5_heap_free(alt);
    }
    retire(t_stack);
    return result;
}

}  // namespace

extern "C" {

int __cxa_thread_atexit_impl(void (*destructor)(void *), void *object, void *) {
    pthread_once(&g_once, make_key);
    auto *d = static_cast<Destructor *>(malloc(sizeof(Destructor)));
    if (!d) return -1;
    *d = Destructor{destructor, object, static_cast<Destructor *>(pthread_getspecific(g_key))};
    if (pthread_setspecific(g_key, d) != 0) {
        free(d);
        return -1;
    }
    return 0;
}

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    auto *s = static_cast<Start *>(malloc(sizeof(Start)));
    if (!s) return 12;   // ENOMEM
    *s = Start{fn, arg, nullptr};
    // A thread that does not choose its stack (std::thread passes no attributes) gets 8 MiB, Linux's default: the
    // console's default is far smaller, and the first P3 run's render thread overflowed it inside RADV's shader
    // compiler (nir_opt_varyings, from vkCreateGraphicsPipelines). Threads with their own stack (the compat layer's,
    // ps5_vrange) or an explicit size of 8 MiB or more keep theirs.
    constexpr size_t kStack = size_t(8) << 20;
    free_retired();
    // GoW PS5: always a local attribute object. The caller's own is read (stack, size, detach state) but never written:
    // a stack placed into a caller's attributes would be shared by every later thread made from them.
    pthread_attr_t local;
    pthread_attr_t *use = nullptr;
    const bool own = pthread_attr_init(&local) == 0;
    if (own) use = &local;
    s->stack = nullptr;
    void *caddr = nullptr;
    size_t csize = 0;
    int detach = PTHREAD_CREATE_JOINABLE;
    if (attr) {
        pthread_attr_getstack(attr, &caddr, &csize);
        if (!csize) pthread_attr_getstacksize(attr, &csize);
        pthread_attr_getdetachstate(attr, &detach);
    }
    if (use) {
        pthread_attr_setdetachstate(use, detach);
        if (caddr && csize) {
            pthread_attr_setstack(use, caddr, csize);   // the caller's own stack
        } else {
            const size_t want = ((csize > kStack ? csize : kStack) + kGuard - 1) & ~(kGuard - 1);
            size_t got = 0;
            if (void *st = stack_alloc(want, &got)) {
                if (pthread_attr_setstack(use, st, got) == 0) { s->stack = st; __atomic_fetch_add(&g_stacks_live, 1, __ATOMIC_RELAXED); }
                else stack_free(st);
            }
            if (!s->stack) pthread_attr_setstacksize(use, kStack);   // flexible memory: keep it small
        }
    } else {
        use = const_cast<pthread_attr_t *>(attr);
    }
    __atomic_fetch_add(&g_threads_made, 1, __ATOMIC_RELAXED);
    const int e = __real_pthread_create(thread, use, trampoline, s);
    if (own) pthread_attr_destroy(&local);
    if (e != 0) {
        static unsigned long fails;
        if (++fails <= 20)
            fprintf(stderr, "[thread] pthread_create failed: %d (made %lu, stacks live %lu, stack %s)\n", e,
                    g_threads_made, g_stacks_live, s->stack ? "ours" : "default");
        if (s->stack) stack_free(s->stack);
        free(s);
    }
    return e;
}

[[noreturn]] void __real_pthread_exit(void *value);
[[noreturn]] void __wrap_pthread_exit(void *value) {
    run_destructors();
    retire(t_stack);
    __real_pthread_exit(value);
}

}  // extern "C"

extern "C" void gow_thread_stats(unsigned long* made, unsigned long* stacks) { *made = g_threads_made; *stacks = g_stacks_live; }

// A fault at `addr`: inside a thread stack's range above its guard, back the 64 KiB unit holding it (and the one above,
// so a frame straddling them is whole). 1 when handled.
extern "C" int gow_stack_fault(uintptr_t addr) {
    if (!g_stack_base || addr < g_stack_base || addr >= g_stack_base + size_t(kSlots) * kSlot) return 0;
    const unsigned i = unsigned((addr - g_stack_base) / kSlot);
    const uintptr_t b = g_stack_base + size_t(i) * kSlot;
    if (!__atomic_load_n(&g_slot_used[i], __ATOMIC_ACQUIRE) || addr < b + kGuard) return 0;   // a guard: a real overflow
    uintptr_t u = addr & ~(uintptr_t)(kGuard - 1);
    size_t n = kGuard * 2;
    if (u + n > b + kSlot) n = b + kSlot - u;
    return ps5_vrange_commit(reinterpret_cast<void *>(u), n, PROT_READ | PROT_WRITE) == 0 ? 1 : 0;
}
