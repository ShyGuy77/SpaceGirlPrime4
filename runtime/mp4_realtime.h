// Opt-in real-time step. No Cpu or game-library ABI/header changes.
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t last;
    double samples[5];
    unsigned count, next;
} Mp4RealtimeAverage;

static inline float mp4_realtime_average(Mp4RealtimeAverage *s, uint64_t now) {
    uint64_t last = s->last;
    s->last = now;
    if (!last || now <= last || now - last > 250000000ull || now - last < 1000000ull) {
        s->count = s->next = 0;
        return 1.0f / 60.0f;
    }
    double dt = (double)(now - last) * 1e-9;
    if (dt > 1.0 / 15.0) dt = 1.0 / 15.0;
    s->samples[s->next++ % 5] = dt;
    if (s->count < 5) s->count++;
    double sum = 0;
    for (unsigned i = 0; i < s->count; i++) sum += s->samples[i];
    return (float)(sum / s->count);
}

void mp4_realtime_reset(void);
void mp4_realtime_present(void);
uint32_t rt_mp4_realtime_step_bits(uint32_t original);
uint32_t rt_mp4_realtime_tolerance_bits(uint32_t original);

// Zero by default; optional maximum display rate for manual owner QA only.
uint64_t mp4_realtime_qa_period_ns(void);
// Opt-in headroom diagnostic: arm only after the preserved benchmark replay.
void mp4_realtime_diagnostic_frame(uint64_t frame);
int mp4_realtime_headroom_active(void);
