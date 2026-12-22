// Fake present: fast GPU work followed by a reporting stall must attribute the
// stall to reporting, not acquire/present. No game, GPU, sleeps or guest memory.
#include <assert.h>
#include <stdio.h>
#include "mp4_present_trace.h"
int main(void) {
    Mp4PresentTrace s;
    uint64_t now = 1000000000ull;
    mp4_present_trace_begin(&s, now);
    for (unsigned i = MP4_PT_SUBMIT; i <= MP4_PT_REST; i++)
        mp4_present_trace_mark(&s, i, now += 1000000);
    mp4_present_trace_mark(&s, MP4_PT_STATS, now += 200000000);
    mp4_present_trace_mark(&s, MP4_PT_THREADS, now += 40000000);
    mp4_present_trace_mark(&s, MP4_PT_FRAMELOG, now += 3000000);
    mp4_present_trace_mark(&s, MP4_PT_MEMORY, now += 1000000);
    assert(s.ns[MP4_PT_STATS] == 200000000 && s.ns[MP4_PT_THREADS] == 40000000);
    assert(s.ns[MP4_PT_ACQUIRE] == 1000000 && s.ns[MP4_PT_END] == 1000000);
    uint64_t sum = 0;
    for (unsigned i = 0; i < MP4_PT_N; i++) sum += s.ns[i];
    assert(sum == 251000000 && sum == mp4_present_trace_total(&s));
    mp4_present_trace_mark(&s, MP4_PT_END, now += 2000000);
    assert(s.ns[MP4_PT_END] == 3000000 && mp4_present_trace_total(&s) == 253000000);
    mp4_present_trace_mark(&s, MP4_PT_END, now - 1);
    assert(!s.valid && mp4_present_trace_total(&s) == 0);
    mp4_present_trace_begin(&s, 1);
    mp4_present_trace_mark(&s, MP4_PT_COLLECT, 200000001);
    mp4_present_trace_mark(&s, MP4_PT_STATS, 201000001);
    assert(s.ns[MP4_PT_COLLECT] == 200000000 && s.ns[MP4_PT_STATS] == 1000000);
    assert(mp4_present_trace_total(&s) == 201000000);
    mp4_present_trace_begin(&s, 5);
    assert(s.valid && s.ns[MP4_PT_STATS] == 0);
    mp4_present_trace_mark(&s, MP4_PT_N, 6);
    assert(!s.valid);
    puts("PASS: delayed statistics/thread reports remain distinct from GPU stages; totals conserved; clock/order errors rejected");
}
