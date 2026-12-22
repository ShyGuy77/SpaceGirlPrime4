// PERF2-06: opt-in correction after Run 108 measured 0.75/0.50 game-clock rates.
// Design reference: MIT R1 7a148ef6 (Jeff Aigner), with frame_rate.c credits to
// Valiantsin Dzerakh/totk-pc-recomp and MacNativeGames. Original implementation;
// attribution and MIT notice: docs/MP4ReCOMP_PERF2_Timing_Provenance.md.
// Three coupled mechanisms: update step, movement/turn time pair, half-step cache
// tolerance. MP4's 24 readers load mapped guest data at runtime, so update that
// pair rather than rewriting 48 additional instruction sites. The shared 1/60
// constant at 0x13be780 is NEVER changed; only its transform-cache load is hooked.
#include "mp4_realtime.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "rt.h"

static bool effective;
static uint64_t qa_period_ns;
static uint64_t headroom_from;
static _Atomic int headroom_active;
static Mp4RealtimeAverage average;
static _Atomic uint64_t step_and_half;

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static void publish(float step) {
    atomic_store_explicit(&step_and_half, (uint64_t)float_bits(step) |
        ((uint64_t)float_bits(step * 0.5f) << 32), memory_order_release);
}

static bool word(uint64_t offset, uint32_t expected) {
#ifdef MP4_REALTIME_TEST
    extern bool mp4_realtime_test_word(uint64_t, uint32_t);
    return mp4_realtime_test_word(offset, expected);
#else
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        if (m->base == MAIN_BASE && m->size >= 4 && offset <= m->size - 4)
            return *(const uint32_t *)(uintptr_t)(MAIN_BASE + offset) == expected;
    }
    return false;
#endif
}

static void store_pair(uint32_t step) {
#ifdef MP4_REALTIME_TEST
    extern void mp4_realtime_test_pair(uint32_t);
    mp4_realtime_test_pair(step);
#else
    __atomic_store_n((uint32_t *)(uintptr_t)(MAIN_BASE + 0x13bf400), step, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)(uintptr_t)(MAIN_BASE + 0x13bf404), step, __ATOMIC_RELEASE);
#endif
}

void mp4_realtime_reset(void) {
    effective = false;
    qa_period_ns = 0;
    headroom_from = 0;
    atomic_store_explicit(&headroom_active, 0, memory_order_release);
    average = (Mp4RealtimeAverage){0};
    publish(1.0f / 60.0f);
    const char *e = getenv("MP4_REALTIME");
    // PERF2c release default; MP4_REALTIME=0 remains the matched-pair rollback.
    bool requested = !e || !strcmp(e, "1");
    if (!requested) { LOG("[mp4-realtime] requested=0 effective=0 (original timing)\n"); return; }
    bool valid = !g_game_is_la && word(0x236544, 0xbd403260) &&
        word(0x2a2534, 0x900088e9) && word(0x2a2538, 0xbd478122) &&
        word(0x13bf400, 0x3c888889) && word(0x13bf404, 0x3d088889) && word(0x13be780, 0x3c888889);
#define MP4_RT_PAIR(A, W0, W1) valid = valid && word(A, W0) && word((A) + 4, W1);
#include "mp4_realtime_sites.inc"
#undef MP4_RT_PAIR
    effective = valid;
    LOG("[mp4-realtime] requested=1 effective=%d (5-interval average; max 66.7ms; >250ms gap resets; 24 live pair readers)\n", effective);
    if (!effective) LOG("[mp4-realtime] original instruction/data guards failed; all helpers retain original behavior\n");
    // Optional manual QA cap. Applied by the existing NVN pacer; not a second
    // sleep and not an update-count clock. Disabled in all normal benchmarks.
    const char *q = getenv("MP4_QA_FPS");
    if (q && strcmp(q, "0")) {
        unsigned hz = !strcmp(q, "30") ? 30 : !strcmp(q, "45") ? 45 : !strcmp(q, "60") ? 60 : 0;
        const char *probe = getenv("MP4_TIMING_PROBE");
        if (effective && hz && !(probe && !strcmp(probe, "1"))) qa_period_ns = (1000000000ull + hz / 2) / hz;
        LOG("[mp4-qa] requested_max_fps=%s effective_max_fps=%u (existing pacer; slower guest intervals retained)\n", q,
            qa_period_ns ? hz : 0);
    }
    const char *h = getenv("MP4_HEADROOM_FROM_FRAME");
    if (h && strcmp(h, "0")) {
        char *end = NULL;
        errno = 0;
        unsigned long long from = strtoull(h, &end, 10);
        const char *probe = getenv("MP4_TIMING_PROBE");
        // Original input ends at 5735; never uncap within that route. This mode
        // is diagnostic only and cannot be combined with a QA cap or clock probe.
        if (effective && h[0] >= '0' && h[0] <= '9' && end && !*end && !errno && from >= 5835 &&
            (!q || !strcmp(q, "0")) && !(probe && !strcmp(probe, "1"))) headroom_from = from;
        LOG("[mp4-headroom] requested_from=%s effective_from=%llu (post-replay diagnostic; not native acceptance)\n",
            h, (unsigned long long)headroom_from);
    }
}

uint64_t mp4_realtime_qa_period_ns(void) { return qa_period_ns; }

void mp4_realtime_diagnostic_frame(uint64_t frame) {
    if (headroom_from && frame >= headroom_from && !atomic_exchange_explicit(&headroom_active, 1, memory_order_acq_rel))
        LOG("[mp4-headroom] active=1 frame=%llu (subsequent presents unpaced)\n", (unsigned long long)frame);
}
int mp4_realtime_headroom_active(void) { return atomic_load_explicit(&headroom_active, memory_order_acquire); }

void mp4_realtime_present(void) {
    if (effective) publish(mp4_realtime_average(&average, plat_now_ns()));
}

uint32_t rt_mp4_realtime_step_bits(uint32_t original) {
    // Preserve a zero/negative/NaN/Inf message rather than unpausing a subsystem.
    if (!effective || !original || (original & 0x80000000u) || (original & 0x7f800000u) == 0x7f800000u) return original;
    uint32_t step = (uint32_t)atomic_load_explicit(&step_and_half, memory_order_acquire);
    // loader.c commits module data read/write. Both exact pair words are guarded
    // at reset; all known generated readers use LD32, not folded float literals.
    store_pair(step);
    return step;
}

uint32_t rt_mp4_realtime_tolerance_bits(uint32_t original) {
    return effective ? (uint32_t)(atomic_load_explicit(&step_and_half, memory_order_acquire) >> 32) : original;
}
