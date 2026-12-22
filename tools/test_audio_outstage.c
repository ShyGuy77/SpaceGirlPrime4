// AUDIO-QA-01 host test: audren's stereo output stage (runtime/services/audio_outstage.h).
//  1. Synthetic mixes: silence, each 5.1 channel alone (balance), a full-scale 6-channel worst case, a sudden
//     +8 dB burst, quiet material (must pass untouched), NaN / Inf. Old (MP4-AUD-05) and look-ahead limiter.
//  2. Optional: a 6-channel float WAV captured with MP4_AUDIO_QA_WAV (a private game capture) run through both
//     limiters: test_audio_outstage <in.wav> [old.wav new.wav] prints knee / clamp hits and the deepest cut, and can
//     write both stereo results for a listening comparison (private files: never shared).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "audio_outstage.h"  // (-Iruntime/services)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { long knee, clamp, n, nonfinite; float maxout, mincut; } Stats;

static void run(OutStage *s, const float *in6, long frames, float *out2, Stats *st) {
    memset(st, 0, sizeof *st);
    st->mincut = 1;
    for (long i = 0; i < frames; i++) {
        float L, R;
        st->knee += outstage_process(s, in6 + i * 6, 6, &L, &R);
        if (!isfinite(L) || !isfinite(R)) st->nonfinite++;
        if (fabsf(L) >= 1 || fabsf(R) >= 1) st->clamp++;
        if (fabsf(L) > st->maxout) st->maxout = fabsf(L);
        if (fabsf(R) > st->maxout) st->maxout = fabsf(R);
        if (s->lookahead && s->lim_env < st->mincut) st->mincut = s->lim_env;
        if (out2) out2[i * 2] = L, out2[i * 2 + 1] = R;
    }
    st->n = frames;
}

static float *buf6(long frames) { return calloc((size_t)frames * 6, sizeof(float)); }

static void synthetic(void) {
    const long N = 48000;
    float *in = buf6(N), *out = calloc((size_t)N * 2, sizeof(float));
    Stats st;
    for (int la = 0; la <= 1; la++) {
        OutStage s;
        // silence
        outstage_init(&s, la);
        memset(in, 0, sizeof(float) * N * 6);
        run(&s, in, N, out, &st);
        CHECK(st.maxout == 0 && st.knee == 0, "la=%d silence: max %g knee %ld", la, st.maxout, st.knee);
        // each channel alone at 0.5 (a 1 kHz sine): fold-down gains and sides
        static const float expL[6] = {1, 0, 0.707f, 0.251f, 0.707f, 0}, expR[6] = {0, 1, 0.707f, 0.251f, 0, 0.707f};
        for (int c = 0; c < 6; c++) {
            outstage_init(&s, la);
            memset(in, 0, sizeof(float) * N * 6);
            for (long i = 0; i < N; i++) in[i * 6 + c] = 0.5f * sinf(2 * (float)M_PI * 1000 * i / 48000);
            run(&s, in, N, out, &st);
            float pl = 0, pr = 0;
            for (long i = N / 2; i < N; i++) { if (fabsf(out[i * 2]) > pl) pl = fabsf(out[i * 2]); if (fabsf(out[i * 2 + 1]) > pr) pr = fabsf(out[i * 2 + 1]); }
            CHECK(fabsf(pl - 0.5f * expL[c]) < 0.002f && fabsf(pr - 0.5f * expR[c]) < 0.002f && st.knee == 0,
                  "la=%d channel %d alone: L %.4f R %.4f (want %.4f %.4f) knee %ld", la, c, pl, pr, 0.5f * expL[c], 0.5f * expR[c], st.knee);
        }
        // quiet fronts (-6 dB): untouched, only delayed by the look-ahead
        outstage_init(&s, la);
        memset(in, 0, sizeof(float) * N * 6);
        for (long i = 0; i < N; i++) in[i * 6] = in[i * 6 + 1] = 0.5f * sinf(2 * (float)M_PI * 440 * i / 48000);
        run(&s, in, N, out, &st);
        long d = la ? OS_LOOKAHEAD : 0;
        float err = 0;
        for (long i = d; i < N; i++) err = fmaxf(err, fabsf(out[i * 2] - in[(i - d) * 6]));
        CHECK(err < 1e-6f && st.knee == 0, "la=%d quiet: max error %g knee %ld", la, err, st.knee);
        // full-scale 6-channel worst case (all in phase, 60 Hz): the fold gives 2.665 = +8.5 dB
        outstage_init(&s, la);
        for (long i = 0; i < N; i++) for (int c = 0; c < 6; c++) in[i * 6 + c] = sinf(2 * (float)M_PI * 60 * i / 48000);
        run(&s, in, N, out, &st);
        printf("  la=%d worst case: knee %ld clamp %ld max out %.3f cut %.1f dB\n", la, st.knee, st.clamp, st.maxout, 20 * log10f(st.mincut));
        CHECK(st.nonfinite == 0 && st.maxout <= 1.0f, "la=%d worst case out of range", la);
        if (la) CHECK(st.knee == 0 && st.clamp == 0, "la=1 worst case: knee %ld clamp %ld", st.knee, st.clamp);
        // a sudden burst: -20 dB for 0.25 s, then +8 dB over the threshold (explosion), 0.25 s each, repeated
        outstage_init(&s, la);
        for (long i = 0; i < N; i++) {
            float a = (i / 12000) % 2 ? 2.2f : 0.1f;
            for (int c = 0; c < 6; c++) in[i * 6 + c] = c < 2 || c == 3 ? a * sinf(2 * (float)M_PI * 80 * i / 48000) : 0;
        }
        run(&s, in, N, out, &st);
        printf("  la=%d bursts: knee %ld clamp %ld max out %.3f\n", la, st.knee, st.clamp, st.maxout);
        if (la) CHECK(st.knee == 0 && st.clamp == 0, "la=1 bursts: knee %ld clamp %ld", st.knee, st.clamp);
        // NaN / Inf / denormal input
        outstage_init(&s, la);
        for (long i = 0; i < N; i++) for (int c = 0; c < 6; c++) in[i * 6 + c] = i % 3 == 0 ? NAN : i % 3 == 1 ? INFINITY : 1e-38f;
        run(&s, in, N, out, &st);
        CHECK(st.nonfinite == 0 && st.maxout <= 1.0f && isfinite(s.lim_env), "la=%d NaN/Inf: nonfinite %ld env %g", la, st.nonfinite, s.lim_env);
        // after the poison, normal audio comes through again
        for (long i = 0; i < N; i++) for (int c = 0; c < 6; c++) in[i * 6 + c] = c < 2 ? 0.3f * sinf(2 * (float)M_PI * 440 * i / 48000) : 0;
        run(&s, in, N, out, &st);
        CHECK(st.maxout > 0.29f && st.maxout < 0.31f, "la=%d recovery after NaN: max %g", la, st.maxout);
    }
    free(in), free(out);
}

static void wav_write(const char *path, const float *s2, long frames) {
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s\n", path); fails++; return; }
    uint32_t bytes = (uint32_t)(frames * 8);
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00020003, 48000, 48000 * 8, 0x00200008, 0x61746164, bytes};
    fwrite(h, 4, 11, f);
    fwrite(s2, 8, (size_t)frames, f);
    fclose(f);
}

static int capture(const char *in_path, const char *old_out, const char *new_out) {
    FILE *f = fopen(in_path, "rb");
    if (!f) { printf("cannot read %s\n", in_path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f) - 44;
    fseek(f, 44, SEEK_SET);
    long frames = size / 24;
    float *in = buf6(frames), *out = calloc((size_t)frames * 2, sizeof(float));
    frames = (long)fread(in, 24, (size_t)frames, f);
    fclose(f);
    printf("capture: %ld frames (%.1f s)\n", frames, frames / 48000.0);
    for (int la = 0; la <= 1; la++) {
        OutStage s;
        Stats st;
        outstage_init(&s, la);
        run(&s, in, frames, out, &st);
        float pre = 0;
        for (long i = 0; i < frames; i++) {
            const float *c = in + i * 6;
            float L = c[0] + 0.707f * c[2] + 0.251f * c[3] + 0.707f * c[4], R = c[1] + 0.707f * c[2] + 0.251f * c[3] + 0.707f * c[5];
            pre = fmaxf(pre, fmaxf(fabsf(L), fabsf(R)));
        }
        printf("  %s limiter: pre-limiter peak %+.1f dB, knee %ld samples, clamp %ld, max out %.3f%s\n", la ? "look-ahead" : "old",
               20 * log10f(pre > 0 ? pre : 1e-6f), st.knee, st.clamp, st.maxout, la ? "" : " (MP4-AUD-05)");
        if (la) printf("  look-ahead deepest cut %.1f dB\n", 20 * log10f(st.mincut));
        const char *o = la ? new_out : old_out;
        if (o) wav_write(o, out, frames);
    }
    free(in), free(out);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2) return capture(argv[1], argc >= 4 ? argv[2] : NULL, argc >= 4 ? argv[3] : NULL) || fails;
    synthetic();
    printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
