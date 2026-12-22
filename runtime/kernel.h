// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>

#include "rt.h"

#define STACK_BASE 0x7200000000ull
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
#ifdef _WIN32
    uintptr_t host;
#else
    pthread_t host;
#endif
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    bool cancel, in_sync_wait;
    bool is_main;  // the process's main thread (kernel_create_main_thread)
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    KThread *wnext;
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    const uint32_t *sync_hs;  // and on these handles (LARECOMP_WAIT_DUMP)
    int sync_n;
    pthread_cond_t cond;   // each thread sleeps on its own condition; wakers signal it directly
    // in-place reboot (kernel_stop_threads): thread_main's setjmp point, where the thread unwinds to and ends
    jmp_buf unwind;
    bool started, finished;
    KThread *anext;        // every thread of this boot (g_klock)
    // (diagnostics: kernel_dump_threads) when the current kernel wait began; the handles of a WaitSynchronization
    uint64_t wait_since;
    uint64_t sync_handles;
    int32_t sync_count;
    // (PERF1, kernel_thread_report) this thread's own counters while it runs (g_klock: NULL once it finished), and their
    // values at the last report
    uint64_t *blocked_ns_p, *gpuwait_ns_p;
    uint64_t rep_blocked, rep_gpuwait;
    // (PERF1-C1) when this thread's current kwait began (0: not in one; written and read under g_klock): a wait that
    // spans a report window is counted in that window, not only once it ends
    uint64_t kwait_t0;
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

void kernel_thread_report(double now_s);  // (PERF1) LARECOMP_LOG_THREADS=1: [thr] busy / GPU wait / blocked per guest thread
KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern pthread_mutex_t g_klock;
extern KThread *g_waitlist;

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KThread *kernel_current_thread(void);
// (diagnostics) the "[hang]" dump (kernel.c): every guest thread and what it waits on, the kernel trace
void kernel_dump_threads(const char *prefix);
// The renderer's part of the hang dump (runtime/nvn/rqueue.c), called from the hang watch thread every second:
// check fills why and returns true when it sees a hang (limit_ns: LARECOMP_HANG_DUMP); state logs its side.
void kernel_hang_hooks(bool (*check)(uint64_t limit_ns, char *why, size_t n), void (*state)(const char *prefix));
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
uint64_t kernel_phys_largest(uint64_t *addr);  // largest svcMapPhysicalMemory region: size (0 if none), *addr
// HF11 FIX1: host-only ring inside the guest VA reservation, outside mapped physical memory.
// Claim fails unless the entire range is free. Guest mapping/unmapping of it is then refused.
bool kernel_claim_host_ring(uint64_t addr, uint64_t size);
// (MP4-GFX-04) host-owned address space inside the guest window, reserved in QueryMemory but not committed (pages are
// committed on first touch by the window's fault handler). false: outside the window or overlapping a region.
bool kernel_reserve_host_range(uint64_t addr, uint64_t size, const char *what);
void kernel_release_host_ring(void);
