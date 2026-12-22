// PERF2-06 measurement only. Exclusive present stages include diagnostic/report I/O.
// No clock reads or output here; caller supplies monotonic timestamps when enabled.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum {
    MP4_PT_SUBMIT, MP4_PT_ACQUIRE, MP4_PT_SCALE, MP4_PT_BLIT, MP4_PT_OVERLAY,
    MP4_PT_END, MP4_PT_REST, MP4_PT_COLLECT, MP4_PT_STATS, MP4_PT_THREADS, MP4_PT_FRAMELOG,
    MP4_PT_MEMORY, MP4_PT_N
};
typedef struct {
    uint64_t start, mark, ns[MP4_PT_N];
    bool valid;
} Mp4PresentTrace;

static inline void mp4_present_trace_begin(Mp4PresentTrace *s, uint64_t now) {
    *s = (Mp4PresentTrace){.start = now, .mark = now, .valid = true};
}
static inline void mp4_present_trace_mark(Mp4PresentTrace *s, unsigned stage, uint64_t now) {
    if (stage >= MP4_PT_N || now < s->mark) { s->valid = false; return; }
    s->ns[stage] += now - s->mark;
    s->mark = now;
}
static inline uint64_t mp4_present_trace_total(const Mp4PresentTrace *s) {
    return s->valid ? s->mark - s->start : 0;
}
