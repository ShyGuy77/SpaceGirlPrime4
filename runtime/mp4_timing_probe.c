// PERF2-06: observe the MP4 scheduler/transform-cache clock against the host clock.
// Captures context in x1 at audited virtual calls using existing hle_override.
// Each observer forwards the unchanged Cpu to the original compiled function.
// No function-entry profiling or dependency on optional x0 helpers is needed.
// [ctx+0x6f0268] -> manager; manager+0xa4 is the float clock read at main+0x2a253c
// and by scheduler main+0x1c4968. Reads are non-faulting; no guest writes occur.
#include "mp4_timing_probe.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#endif

static bool enabled, done;
static const char *setup_error;
static _Atomic uint64_t context;
static _Atomic uint64_t attempts, last_candidate, last_manager, last_site;
static _Atomic int acquire_status;
static atomic_flag capture_lock = ATOMIC_FLAG_INIT;
static _Atomic uint64_t root_site;
static uint64_t measured_context, settle_until;
static uint64_t start_ns, deadline, discovery_frame;
static unsigned phase_good;
static int phase = -1;
static Mp4TimeWindow window;
static unsigned windows, gaps, resets, failures;

static void request_close(void) {
    SDL_Event event = {.type = SDL_EVENT_QUIT};
    if (!SDL_PushEvent(&event)) LOG("[mp4-time] could not queue automatic close; harness timeout remains active\n");
}

static bool read_guest(uint64_t address, void *out, size_t size) {
#ifdef MP4_TIMING_PROBE_TEST
    extern bool mp4_timing_test_read(uint64_t, void *, size_t);
    return mp4_timing_test_read(address, out, size);
#elif defined(_WIN32)
    SIZE_T got = 0;
    if (address < 0x7000000000ull || address > 0x7800000000ull - size) return false;
    return ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)address, out, size, &got) && got == size;
#else
    (void)address; (void)out; (void)size;
    return false;
#endif
}

static bool word(uint64_t offset, uint32_t expected) {
    uint32_t actual = 0;
    return read_guest(0x7000000000ull + offset, &actual, sizeof actual) && actual == expected;
}

static bool code_matches(void) {
    // Exact original words, independently checked against private v1.1.0 main
    // build 8275fbe1ec5191c2; do not infer support from a pointer's numeric range.
    return !g_game_is_la &&
        word(0x3d87c8, 0x52804d08) && word(0x3d87cc, 0x72a00de8) && word(0x3d87d0, 0xf8686808) &&
        word(0x5c3640, 0x6dbe23e9) && word(0x5c3650, 0x72a00de8) && word(0x5c3658, 0xf8686808) &&
        word(0x5d04c8, 0x52804d08) && word(0x5d04cc, 0x72a00de8) && word(0x5d04d4, 0xf8686808) &&
        word(0x236544, 0xbd403260) && word(0x2a2524, 0x52804d08) &&
        word(0x2a2528, 0x72a00de8) && word(0x2a2530, 0xf8686ac8) && word(0x2a253c, 0xbd40a500);
}

static void acquire_context(uint64_t ctx, unsigned site);
#define MP4_TIME_SITE(N, A, W, C, CW) \
    static GuestFn time_original_##N; \
    static void time_observer_##N(Cpu *c) { \
        acquire_context(c->x[1], N); \
        __attribute__((musttail)) return time_original_##N(c); \
    }
#include "mp4_timing_probe_sites.inc"
#undef MP4_TIME_SITE

typedef struct {
    uint64_t offset, check_offset;
    uint32_t entry_word, check_word;
    GuestFn *original;
    HostFn observer;
} ProbeSite;
#define MP4_TIME_SITE(N, A, W, C, CW) {A, C, W, CW, &time_original_##N, time_observer_##N},
static ProbeSite sites[] = {
#include "mp4_timing_probe_sites.inc"
};
#undef MP4_TIME_SITE

void mp4_timing_probe_install(void) {
    const char *e = getenv("MP4_TIMING_PROBE");
    if (!e || strcmp(e, "1")) return;
#ifndef _WIN32
    LOG("[mp4-time] unavailable: Windows-only diagnostic\n");
#else
    enabled = true;
    if (getenv("LARECOMP_FNPROF")) { setup_error = "cannot combine with LARECOMP_FNPROF"; return; }
    if (!code_matches()) { setup_error = "original code guards do not match MP4 1.1.0"; return; }
    // Validate all targets before registering any observer. dispatch_lookup reads
    // the DLL's original tables, not the override registry or dispatch cache.
    for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++) {
        ProbeSite *site = &sites[i];
        if (!word(site->offset, site->entry_word) || !word(site->check_offset, site->check_word)) {
            setup_error = "virtual context-site instruction guard mismatch"; return;
        }
        *site->original = dispatch_lookup(MAIN_BASE + site->offset);
        if (!*site->original) { setup_error = "original virtual target missing from DLL table"; return; }
    }
    for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++)
        hle_override(MAIN_BASE + sites[i].offset, sites[i].observer, "MP4 timing observer (forward original)");
    LOG("[mp4-time] installed %u guarded virtual x1 observers; function-entry profiler OFF; original replay unchanged\n",
        (unsigned)(sizeof sites / sizeof sites[0]));
#endif
}

static void acquire_context(uint64_t ctx, unsigned site) {
    if (atomic_load_explicit(&context, memory_order_relaxed)) return;
    atomic_fetch_add_explicit(&attempts, 1, memory_order_relaxed);
    atomic_store_explicit(&last_candidate, ctx, memory_order_relaxed);
    atomic_store_explicit(&last_site, sites[site].offset, memory_order_relaxed);
    uint64_t manager = 0;
    float clock = -1;
    if (ctx > GUEST_HI - 0x6f0268ull || !read_guest(ctx + 0x6f0268, &manager, sizeof manager)) {
        atomic_store_explicit(&acquire_status, 1, memory_order_relaxed); return;
    }
    atomic_store_explicit(&last_manager, manager, memory_order_relaxed);
    if (manager > GUEST_HI - 0xa4 || !read_guest(manager + 0xa4, &clock, sizeof clock)) {
        atomic_store_explicit(&acquire_status, 2, memory_order_relaxed); return;
    }
    if (!isfinite(clock) || clock < 0) { atomic_store_explicit(&acquire_status, 3, memory_order_relaxed); return; }
    if (atomic_flag_test_and_set_explicit(&capture_lock, memory_order_acquire)) return;
    if (!atomic_load_explicit(&context, memory_order_relaxed)) {
        atomic_store_explicit(&root_site, sites[site].offset, memory_order_relaxed);
        atomic_store_explicit(&context, ctx, memory_order_release);
        atomic_store_explicit(&acquire_status, 4, memory_order_relaxed);
    }
    atomic_flag_clear_explicit(&capture_lock, memory_order_release);
}

bool mp4_timing_probe_frame(uint64_t frame) {
    if (!enabled) return false;
    if (done) return true;
    if (setup_error) {
        LOG("[mp4-time] unavailable: %s\n", setup_error);
        done = true; request_close(); return true;
    }
    uint64_t ctx = atomic_load_explicit(&context, memory_order_acquire);
    // Bounded acquisition, with distinct evidence for unvisited vs unreadable sites.
    if (!ctx) {
        if (!discovery_frame) discovery_frame = frame;
        if (frame == discovery_frame || frame % 600 == 0) {
            LOG("[mp4-time] acquisition frame=%llu calls=%llu last_site=0x%llx candidate=0x%llx manager=0x%llx state=%d\n",
                (unsigned long long)frame, (unsigned long long)atomic_load(&attempts),
                (unsigned long long)atomic_load(&last_site), (unsigned long long)atomic_load(&last_candidate),
                (unsigned long long)atomic_load(&last_manager), atomic_load(&acquire_status));
        }
        if (frame - discovery_frame >= 6000) {
            LOG("[mp4-time] unavailable: virtual x1 acquisition timed out (states: 0 unvisited, 1 context unreadable, 2 clock unreadable, 3 invalid clock)\n");
            done = true; request_close();
        }
        return true;
    }
    discovery_frame = 0;
    if (frame < 5835) return true;
    uint64_t now = plat_now_ns();
    if (ctx != measured_context) {
        measured_context = ctx; deadline = now; settle_until = now + 2000000000ull;
        window = (Mp4TimeWindow){0};
        LOG("[mp4-time] context acquired 0x%llx via virtual x1 site=0x%llx after %llu calls; measuring actual manager clock\n",
            (unsigned long long)ctx, (unsigned long long)atomic_load(&root_site), (unsigned long long)atomic_load(&attempts));
    }
    if (!start_ns) start_ns = now;
    static const int targets[4] = {60, 45, 30, 60};
    bool next = phase < 0 || phase_good >= 2 || now - start_ns >= 45000000000ull;
    if (next) {
        if (phase >= 0) LOG("[mp4-time] phase_end phase=%d valid_windows=%u timed_out=%d\n", phase, phase_good, phase_good < 2);
        if (++phase >= 4) {
            LOG("[mp4-time] complete windows=%u gaps=%u resets=%u read_failures=%u; evaluate per-window status\n", windows, gaps, resets, failures);
            done = true; request_close(); return true;
        }
        start_ns = now; deadline = now; phase_good = 0; window = (Mp4TimeWindow){0};
        LOG("[mp4-time] phase=%d target=%d; 2s settle, two contiguous >=5s windows, 45s maximum\n", phase, targets[phase]);
    }
    // Absolute-deadline diagnostic cap, not a simulation-step patch. A stall
    // resets the deadline instead of issuing a burst of catch-up presents.
    uint64_t period = 1000000000ull / (unsigned)targets[phase];
    if (now > deadline && now - deadline > 250000000ull) deadline = now;
    deadline += period;
    if (deadline > now) {
        extern __thread uint64_t g_blocked_ns;
        uint64_t before = plat_now_ns();
        plat_sleep_until_ns(deadline);
        g_blocked_ns += plat_now_ns() - before;
    }
    now = plat_now_ns();
    if (now - start_ns < 2000000000ull || now < settle_until) { window = (Mp4TimeWindow){0}; return true; }
    uint64_t manager = 0;
    float clock = -1;
    if (!read_guest(ctx + 0x6f0268, &manager, sizeof manager) || manager > 0x7800000000ull - 0xa4 ||
        !read_guest(manager + 0xa4, &clock, sizeof clock)) {
        failures++; window = (Mp4TimeWindow){0}; measured_context = 0;
        atomic_store_explicit(&context, 0, memory_order_release);
        if (failures <= 5 || frame % 600 == 0) LOG("[mp4-time] reacquire: context/clock read failed at frame %llu\n", (unsigned long long)frame);
        return true;
    }
    int status = mp4_time_observe(&window, now, manager, clock);
    if (status == MP4_TIME_GAP) gaps++;
    else if (status == MP4_TIME_RESET) resets++;
    else if (status == MP4_TIME_BAD_READ) failures++;
    if (window.wall >= 5.0) {
        double fps = window.intervals / window.wall;
        const char *valid = window.positive * 100 < window.intervals * 95 ? "frozen_or_mixed" :
                            fabs(fps / targets[phase] - 1) > 0.08 ? "outside_band" : "ok";
        if (!strcmp(valid, "ok")) phase_good++;
        LOG("[mp4-time] window phase=%d target=%d frame=%llu wall_s=%.6f sim_s=%.6f ratio=%.6f fps=%.3f positive=%llu samples=%llu status=%s\n",
            phase, targets[phase], (unsigned long long)frame, window.wall, window.simulation,
            window.simulation / window.wall, window.intervals / window.wall,
            (unsigned long long)window.positive, (unsigned long long)window.intervals, valid);
        windows++;
        window = (Mp4TimeWindow){.last_ns = now, .pointer = manager, .clock = clock};
        if (!strcmp(valid, "frozen_or_mixed")) {
            // A stale-but-readable context must not trap acquisition forever.
            // A genuinely paused clock remains rejected after re-acquisition.
            atomic_store_explicit(&context, 0, memory_order_release);
            measured_context = 0; window = (Mp4TimeWindow){0};
            LOG("[mp4-time] reacquire: frozen/mixed window; request fresh virtual context\n");
        }
    }
    return true;
}
