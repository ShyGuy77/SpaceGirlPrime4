// Opt-in PERF2-06 diagnostics. No guest writes, generated-code or DLL ABI changes.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <math.h>

typedef struct {
    uint64_t last_ns, pointer, intervals, positive;
    double clock, wall, simulation;
} Mp4TimeWindow;

enum { MP4_TIME_FIRST, MP4_TIME_OK, MP4_TIME_GAP, MP4_TIME_RESET, MP4_TIME_BAD_READ };

// Include zero deltas in wall time: silently dropping them would hide pauses or
// misinterpret a clock that updates less often than presents. A discontinuity
// starts a new contiguous window; it is never averaged out of an existing one.
static inline int mp4_time_observe(Mp4TimeWindow *w, uint64_t ns, uint64_t pointer, double clock) {
    if (!pointer || !isfinite(clock) || clock < 0) { *w = (Mp4TimeWindow){0}; return MP4_TIME_BAD_READ; }
    int result = MP4_TIME_OK;
    if (!w->last_ns) result = MP4_TIME_FIRST;
    else if (ns <= w->last_ns || ns - w->last_ns > 250000000ull) result = MP4_TIME_GAP;
    else if (pointer != w->pointer || clock < w->clock || clock - w->clock > 0.25) result = MP4_TIME_RESET;
    if (result != MP4_TIME_OK) *w = (Mp4TimeWindow){0};
    else {
        double delta = clock - w->clock;
        w->wall += (double)(ns - w->last_ns) * 1e-9;
        w->simulation += delta;
        w->intervals++;
        if (delta > 0) w->positive++;
    }
    w->last_ns = ns; w->pointer = pointer; w->clock = clock;
    return result;
}

void mp4_timing_probe_install(void);
bool mp4_timing_probe_frame(uint64_t frame);
