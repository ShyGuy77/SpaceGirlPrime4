#include <assert.h>
#include <stdio.h>
#include "mp4_timing_probe.h"

int main(void) {
    Mp4TimeWindow w = {0};
    assert(mp4_time_observe(&w, 1000000000, 10, 0) == MP4_TIME_FIRST);
    for (int i = 1; i <= 300; i++)
        assert(mp4_time_observe(&w, 1000000000ull + (uint64_t)i * 33333333, 10, i / 60.0) == MP4_TIME_OK);
    assert(fabs(w.simulation / w.wall - .5) < .00001); // 30 rendered, 60 fixed-step clock
    assert(mp4_time_observe(&w, w.last_ns + 1000000000, 10, 6) == MP4_TIME_GAP);
    assert(w.wall == 0 && w.simulation == 0); // never hide a long load inside an average
    assert(mp4_time_observe(&w, w.last_ns + 16666667, 20, 6) == MP4_TIME_RESET);
    assert(mp4_time_observe(&w, w.last_ns + 16666667, 20, 1) == MP4_TIME_RESET);
    for (int i = 0; i < 300; i++) mp4_time_observe(&w, w.last_ns + 16666667, 20, 1);
    assert(w.wall > 4.9 && w.simulation == 0 && w.positive == 0); // pause is retained, not divided away
    assert(mp4_time_observe(&w, w.last_ns + 1, 20, NAN) == MP4_TIME_BAD_READ);
    assert(w.wall == 0);
    assert(mp4_time_observe(&w, 100, 20, 1) == MP4_TIME_FIRST);
    assert(mp4_time_observe(&w, 99, 20, 1) == MP4_TIME_GAP);
    puts("PASS: independent clock ratio, long gap, pointer change, clock reset, freeze, invalid read, host reset");
    return 0;
}
