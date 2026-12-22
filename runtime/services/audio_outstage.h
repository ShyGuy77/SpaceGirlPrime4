// AUDIO-QA-01: audren's stereo output stage - the 5.1 fold-down and the output limiter - kept header-only (static
// functions, no exports) so tools/test_audio_outstage.c can run it on synthetic and captured mixes.
//
// The limiter (MP4-AUD-05's, given a look-ahead): the output is delayed OS_LOOKAHEAD samples (1.33 ms at 48 kHz) and
// the gain follows the smallest gain any sample inside that window needs, so it is already down when a peak arrives.
// The old one had no look-ahead: its 0.5 ms attack let the first milliseconds of an explosion overshoot by 4-8 dB, and
// the tanh knee squeezed that into the last 1 dB - audible crackle. The knee stays as a safety net (it should now
// only see the last fraction of a dB, if anything). MP4_LIMITER_LOOKAHEAD=0: the old limiter, sample for sample.
#ifndef AUDIO_OUTSTAGE_H
#define AUDIO_OUTSTAGE_H
#include <math.h>
#include <string.h>
#include <stdint.h>

#define OS_LOOKAHEAD 64
#define OS_THR 0.89f  // -1 dBFS

typedef struct {
    float k[4];       // fold-down gains: front, centre, LFE, rear (the DeviceSink DownMixParameter order)
    float lim_env;    // old limiter: level follower; new limiter: the current gain (1 = no cut)
    int lookahead;    // 1: look-ahead limiter; 0: MP4-AUD-05's
    float in_pk, gain;  // the last sample's level before the limiter and the gain it got (for meters)
    uint32_t pos;
    float dl[2][OS_LOOKAHEAD];  // the delayed output
    float need[OS_LOOKAHEAD];   // the gain each delayed sample needs
} OutStage;

static inline float os_finite(float v) { return isfinite(v) && fabsf(v) > 1e-30f ? v : 0.0f; }

static inline void outstage_init(OutStage *s, int lookahead) {
    memset(s, 0, sizeof *s);
    s->k[0] = 1.0f, s->k[1] = 0.707f, s->k[2] = 0.251f, s->k[3] = 0.707f;
    s->lookahead = lookahead;
    s->lim_env = lookahead ? 1.0f : 0.0f;
    for (int i = 0; i < OS_LOOKAHEAD; i++) s->need[i] = 1.0f;
}

// ch: FL FR FC LFE BL BR at full scale 1.0 (nch < 6: only the fronts are used). Returns the stage's knee/clamp hits.
static inline int outstage_process(OutStage *s, const float *ch, int nch, float *outL, float *outR) {
    float L = ch[0], R = ch[1];
    if (nch >= 6) {
        L = s->k[0] * ch[0] + s->k[1] * ch[2] + s->k[2] * ch[3] + s->k[3] * ch[4];
        R = s->k[0] * ch[1] + s->k[1] * ch[2] + s->k[2] * ch[3] + s->k[3] * ch[5];
    }
    if (!isfinite(L)) L = 0;
    if (!isfinite(R)) R = 0;
    const float thr = OS_THR;
    float pk = fabsf(L) > fabsf(R) ? fabsf(L) : fabsf(R);
    s->in_pk = pk;
    if (!s->lookahead) {  // MP4-AUD-05 (0.5 ms attack, 250 ms release, no look-ahead)
        s->lim_env += (pk - s->lim_env) * (pk > s->lim_env ? 0.041f : 0.000083f);
        s->lim_env = os_finite(s->lim_env);
        s->gain = s->lim_env > thr ? thr / s->lim_env : 1.0f;
        L *= s->gain, R *= s->gain;
    } else {
        uint32_t p = s->pos;
        float dL = s->dl[0][p], dR = s->dl[1][p];  // the sample leaving the window
        s->dl[0][p] = L, s->dl[1][p] = R;
        const float aim = 0.99f * thr;  // (a hair under the threshold: the gain's approach is exponential)
        s->need[p] = pk > aim ? aim / pk : 1.0f;
        s->pos = (p + 1) % OS_LOOKAHEAD;
        float target = 1.0f;
        for (int i = 0; i < OS_LOOKAHEAD; i++) if (s->need[i] < target) target = s->need[i];
        // down: fast enough to reach the target within the window (time constant 1/8 of it); up: 200 ms release
        s->lim_env += (target - s->lim_env) * (target < s->lim_env ? 8.0f / OS_LOOKAHEAD : 0.0001f);
        s->lim_env = os_finite(s->lim_env);
        if (!(s->lim_env > 0) || s->lim_env > 1) s->lim_env = 1;
        L = dL * s->lim_env, R = dR * s->lim_env;
        s->gain = s->lim_env;
    }
    int hits = 0;
    float a = fabsf(L);
    if (a > thr) L = copysignf(thr + (1 - thr) * tanhf((a - thr) / (1 - thr)), L), hits++;
    a = fabsf(R);
    if (a > thr) R = copysignf(thr + (1 - thr) * tanhf((a - thr) / (1 - thr)), R), hits++;
    *outL = isfinite(L) ? (L < -1 ? -1 : L > 1 ? 1 : L) : 0;
    *outR = isfinite(R) ? (R < -1 ? -1 : R > 1 ? 1 : R) : 0;
    return hits;
}
#endif
