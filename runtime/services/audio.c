// audren:u (audio renderer) and audout:u.
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "../hle.h"
#include "../settings.h"
#include "../ipc.h"
#include "audio_outstage.h"

// ------------------------------------------------------------------ audren: a CPU mixer modelled on
// Ryujinx's AudioRenderer (VoiceState / DataSourceHelper / StateUpdater; MIT, Ryujinx Team and Contributors,
// third_party/ryujinx/LICENSE.txt).
// Voices decode PCM16 / ADPCM wave buffers, resample to 48 kHz, and mix into their destination mix's
// buffers; sub mixes route into their destination; the final mix feeds the device sink, which we
// downmix to stereo and push to an SDL audio stream. Effects and splitters are not implemented.
#define WB_COUNT 4
#define MIXBUF_MAX 24
#define HIST 4

typedef struct {
    uint64_t addr, size, ctx;
    uint32_t start, end, loop_start, loop_end;
    int32_t loop_count;
    uint8_t loop, eos, sent;  // sent = IsSendToAudioProcessor
    uint32_t aqh;             // (AUDIO-QA-01 meter: the buffer's hash when the game sent it)
} WaveBuf;

// AUDIO-QA-01 test meters for 5.1 PCM voices (the movie audio): at each wavebuffer edge, the LFE step from the last
// sample of the previous buffer to the first of the next, whether the next buffer starts where the previous one ended
// in memory, and whether a buffer's memory changed between the game sending it and our finishing it (the game reusing
// it early). Off unless MP4_AUDIO_QA=1 (aq is defined with the other meters below).
static int aq;
static struct { int16_t last; int have; uint64_t end; uint32_t bufs, jumps, nonseq, changed, logged; int64_t prevk;
                uint32_t skips, repeats, nomatch, maxlag; } aqwb;
static char aq_seq[512];  // (the decoded frame numbers of the last loud buffers, logged in batches)
static int aq_seq_len, aq_seq_lines;
static uint32_t aq_hash(uint64_t addr, uint64_t size) {
    const uint8_t *b = (const uint8_t *)(uintptr_t)addr;
    uint32_t h = 2166136261u;
    for (uint64_t i = 0; i < size; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

typedef struct {  // per channel resource, "VoiceUpdateState"
    uint8_t valid[WB_COUNT];
    uint32_t wb_index, consumed;
    uint64_t played;
    int32_t offset, loop_count;
    float fraction;
    int16_t hist[HIST];
    int16_t pred_scale, h0, h1;
    float bq[2][2];  // biquad filter state per voice filter
} ChanState;

typedef struct {
    float mix[MIXBUF_MAX], prev[MIXBUF_MAX];
    uint8_t used;
} ChanRes;

typedef struct {
    uint8_t in_use, is_new, play_state;  // play_state: 0 started, 1 stopped, 2 stopping, 3 paused
    uint8_t fmt, chans, drop;
    uint32_t rate, wb_count, flush;
    float pitch, volume, prev_volume;
    int32_t mix_id;
    uint32_t splitter_id;
    uint32_t chan_ids[6];
    uint64_t ds_addr;
    uint16_t behaviour;
    uint8_t bq_on[2], bq_reset[2];
    float bq[2][5];  // a0 a1 a2 b1 b2
    WaveBuf wb[WB_COUNT];
} Voice;

typedef struct {
    uint8_t used;
    float volume;
    uint32_t bufs;
    int32_t dest;
    uint32_t dest_splitter;
    float vol[MIXBUF_MAX * MIXBUF_MAX];
    float *buf;  // bufs * sample_count
} Mix;

typedef struct Effect Effect;

// MP4-AUD-02: splitters. A voice (or mix) may send to a splitter instead of a mix: the splitter lists destinations,
// each a mix with its own 24 mix-buffer volumes. Metroid Prime 4 routes its music and most of its sound this way
// (the voice's mix id is "unused", 0x7fffffff), so ignoring them left everything but directly mixed voices silent.
#define SPL_DEST_MAX 4096
#define SPL_PER_INFO 64
typedef struct { uint8_t used; int32_t mix_id; float vol[MIXBUF_MAX], prev[MIXBUF_MAX]; } SplDest;
typedef struct { uint32_t n; int32_t dest[SPL_PER_INFO]; } SplInfo;

typedef struct {
    uint32_t sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, perf_frames;
    uint32_t splitters, revision;
    uint64_t elapsed_frames;
    uint32_t event_r, event_w;
    KEvent *event;
    uint32_t state;  // 0 started, 1 stopped
    pthread_mutex_t lock;
    Voice *voice;
    ChanRes *chres;
    ChanState *chst;
    Mix *mix;
    uint32_t nmix;
    uint8_t sink_used, sink_inputs, sink_input[6];
    Effect *fx;
    SplInfo *spl;     // [splitters]
    SplDest *spd;     // [SPL_DEST_MAX], by destination data id
    uint32_t spd_n;   // highest destination id seen + 1
    float lim_env, lim_peak;  // (lim_env: unused since AUDIO-QA-01, the limiter is in os); the loudest input sample of the last 10 s
    OutStage os;              // fold-down + limiter (audio_outstage.h)
    int os_ready;
    uint32_t lim_logs;
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
} Renderer;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
// AUD01-013: a NaN/Inf (or a denormal that never decays) in a filter or delay state would stay there for good and
// silence or slow down everything mixed after it: such a state value is reset to 0.
static float finite_or0(float v) { return isfinite(v) && fabsf(v) > 1e-30f ? v : 0.0f; }

// One sample of DSP ADPCM at absolute sample index s (frames of 8 bytes: header + 14 nibbles).
static int16_t adpcm_next(const uint8_t *data, uint64_t size, uint32_t s, const int16_t *coefs, ChanState *cs) {
    uint32_t frame = s / 14, n = s % 14;
    uint64_t hdr = (uint64_t)frame * 8;
    if (hdr + 1 + n / 2 >= size) return 0;
    uint8_t ps = data[hdr];
    int scale = ps & 15, ci = (ps >> 4) & 7;
    uint8_t b = data[hdr + 1 + n / 2];
    int nib = (n & 1) ? (int8_t)(b << 4) >> 4 : (int8_t)b >> 4;
    int pred = coefs[ci * 2] * cs->h0 + coefs[ci * 2 + 1] * cs->h1;
    int v = ((nib * (2048 << scale)) + pred + 1024) >> 11;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    cs->h1 = cs->h0;
    cs->h0 = (int16_t)v;
    return (int16_t)v;
}

static void mark_end(ChanState *cs, WaveBuf *wb, uint32_t *idx) {
    cs->valid[*idx] = 0;
    *idx = (*idx + 1) % WB_COUNT;
    cs->loop_count = 0;
    cs->consumed++;
    if (wb->eos) cs->played = 0;
}

// Decode up to `need` samples of channel `ch` into out; returns how many were produced.
static int decode_voice(Voice *v, int ch, ChanState *cs, int16_t *out, int need) {
    int y = 0;
    uint32_t idx = cs->wb_index;
    const int16_t *coefs = (const int16_t *)(uintptr_t)v->ds_addr;
    while (y < need) {
        if (!cs->valid[idx]) break;  // starving
        WaveBuf *wb = &v->wb[idx];
        if (cs->offset == 0 && v->fmt == 6 && wb->ctx) {
            const int16_t *c = (const int16_t *)(uintptr_t)wb->ctx;
            cs->pred_scale = c[0]; cs->h0 = c[1]; cs->h1 = c[2];
        }
        uint32_t start = wb->start, end = wb->end;
        if (cs->loop_count > 0 && wb->loop_start && wb->loop_end && wb->loop_start <= wb->loop_end) {
            start = wb->loop_start;
            end = wb->loop_end;
        }
        int total = (int)end - (int)start, n = 0;
        int avail = total - cs->offset;
        if (avail < 0) avail = 0;
        int want = need - y < avail ? need - y : avail;
        const uint8_t *data = (const uint8_t *)(uintptr_t)wb->addr;
        if (data && wb->size) {
            if (v->fmt == 2) {  // PCM16 interleaved
                const int16_t *pcm = (const int16_t *)data;
                uint64_t nsamp = wb->size / 2 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = pcm[s * v->chans + ch];
                }
            } else if (v->fmt == 6 && coefs && v->ds_addr >= 0x10000 && v->ds_addr < (1ull << 47)) {
                for (; n < want; n++) out[y + n] = adpcm_next(data, wb->size, start + cs->offset + n, coefs, cs);
            } else if (v->fmt == 3) {  // PCM float
                const float *pcm = (const float *)data;
                uint64_t nsamp = wb->size / 4 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = (int16_t)clampf(pcm[s * v->chans + ch] * 32767.f, -32768.f, 32767.f);
                }
            }
        }
        int aqm = aq > 0 && ch == 3 && v->fmt == 2 && v->chans >= 6 && data;
        if (aqm && n > 0 && cs->offset == 0) {
            int jump = aqwb.have ? abs(out[y] - aqwb.last) : 0;
            int seq = 1;  // (whether this buffer holds the decoded frame after the previous buffer's)
            uint64_t fp;
            memcpy(&fp, data + (uint64_t)(start + cs->offset) * v->chans * 2, 8);
            // movie.c's decoded 5.1 frames: the first sample (channels 0-3) of each, by decode number
            uint64_t *ring = SDL_GetPointerProperty(SDL_GetGlobalProperties(), "mp4.aq.movie_fp", NULL);
            uint32_t dn = ring ? (uint32_t)__atomic_load_n(&ring[0], __ATOMIC_ACQUIRE) : 0;
            int64_t k = -1;
            for (uint32_t j = 0; fp && j < 256 && j < dn; j++)  // (silence matches anything: not counted)
                if (ring[1 + (dn - 1 - j) % 256] == fp) { k = dn - 1 - j; break; }
            if (k >= 0 && dn - 1 - k > aqwb.maxlag) aqwb.maxlag = (uint32_t)(dn - 1 - k);
            if (fp && k < 0) aqwb.nomatch++;
            else if (k >= 0 && aqwb.prevk >= 0 && k != aqwb.prevk + 1) {
                seq = 0;
                if (k <= aqwb.prevk) aqwb.repeats++; else aqwb.skips++;
            }
            aqwb.prevk = k;
            if (k >= 0 && aq_seq_lines < 40) {
                aq_seq_len += snprintf(aq_seq + aq_seq_len, sizeof aq_seq - aq_seq_len, " %lld%s", (long long)k, seq ? "" : "!");
                if (aq_seq_len > 400) LOG("[audqa] 5.1 buffers hold decoded frames (of %u):%s\n", dn, aq_seq), aq_seq_len = 0, aq_seq_lines++;
            }
            aqwb.bufs++;
            if (jump > 3277) aqwb.jumps++;
            if (!seq) aqwb.nonseq++;
            if (jump > 3277 && aqwb.logged < 60 && ++aqwb.logged)
                LOG("[audqa] 5.1 wavebuffer %u (slot %u, start %u): LFE %d -> %d, decoded frame %lld of %u%s\n", aqwb.bufs,
                    idx, start, aqwb.last, out[y], (long long)k, dn, seq ? "" : " (out of sequence)");
            if (aqwb.bufs % 1000 == 0)
                LOG("[audqa] 5.1 wavebuffers: %u played, %u LFE edge jumps, %u out of sequence (%u skips, %u repeats), %u not "
                    "a decoded frame start, %u changed while queued; %u frames decoded, decode up to %u frames ahead\n", aqwb.bufs,
                    aqwb.jumps, aqwb.nonseq, aqwb.skips, aqwb.repeats, aqwb.nomatch, aqwb.changed, dn, aqwb.maxlag);
        }
        y += n;
        cs->offset += n;
        cs->played += n;
        if (aqm && n > 0 && (cs->offset >= total)) {
            aqwb.last = out[y - 1], aqwb.have = 1;
            if (aq_hash(wb->addr, wb->size) != wb->aqh) aqwb.changed++;
        }
        if (cs->offset >= total || n == 0) {
            cs->offset = 0;
            if (wb->loop) {
                cs->loop_count++;
                if (wb->loop_count >= 0 && (n == 0 || cs->loop_count > wb->loop_count)) mark_end(cs, wb, &idx);
                if (n == 0) break;
                if (v->behaviour & 1) cs->played = 0;  // PlayedSampleCountResetWhenLooping
            } else {
                mark_end(cs, wb, &idx);
            }
        }
    }
    cs->wb_index = idx;
    return y;
}

// UpdateParametersForCommandGeneration: returns whether the voice should be played this frame.
static int voice_prepare(Renderer *r, Voice *v) {
    int nch = v->chans > 6 ? 6 : v->chans;
    if (v->is_new) {
        for (int c = 0; c < nch; c++) memset(&r->chst[v->chan_ids[c] % r->voices], 0, sizeof(ChanState));
        v->prev_volume = v->volume;
        v->is_new = 0;
    }
    if (v->flush) {
        uint32_t wi = 0;
        for (uint32_t i = 0; i < v->flush; i++) {
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (i == 0) wi = cs->wb_index;
                cs->valid[(wi + i) % WB_COUNT] = 0;
                cs->wb_index = (cs->wb_index + 1) % WB_COUNT;
                cs->consumed++;
            }
            v->wb[(wi + i) % WB_COUNT].sent = 1;
        }
        v->flush = 0;
    }
    if (v->play_state == 0) {
        for (int i = 0; i < WB_COUNT; i++) {
            if (v->wb[i].sent) continue;
            for (int c = 0; c < nch; c++) r->chst[v->chan_ids[c] % r->voices].valid[i] = 1;
            v->wb[i].sent = 1;
        }
        ChanState *p = &r->chst[v->chan_ids[0] % r->voices];
        for (int i = 0; i < WB_COUNT; i++) if (p->valid[i]) return 1;
        return 0;
    }
    if (v->play_state == 2) {  // stopping: drop everything queued
        for (int i = 0; i < WB_COUNT; i++) {
            v->wb[i].sent = 1;
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (cs->valid[i]) { cs->wb_index = (cs->wb_index + 1) % WB_COUNT; cs->consumed++; }
                cs->valid[i] = 0;
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
            cs->offset = 0; cs->played = 0; cs->fraction = 0; cs->loop_count = 0;
            memset(cs->hist, 0, sizeof cs->hist);
            cs->pred_scale = cs->h0 = cs->h1 = 0;
        }
        v->play_state = 1;
    }
    return 0;
}

static Mix *find_mix(Renderer *r, int32_t id) { return id >= 0 && (uint32_t)id < r->nmix && r->mix[id].used ? &r->mix[id] : NULL; }

// ------------------------------------------------------------------ reverb (port of Ryujinx ReverbState/Command)
typedef struct { float *buf; uint32_t sr, cur, last, count, max; } DelayLine;

static void dl_set(DelayLine *d, float ms) {
    uint32_t n = (uint32_t)roundf(d->sr * ms);
    d->count = n < d->max ? n : d->max;
    d->cur = 0;
    d->last = d->count ? d->count - 1 : 0;
}
static void dl_init(DelayLine *d, uint32_t sr, float ms_max) {
    d->sr = sr;
    d->max = (uint32_t)roundf(sr * ms_max);
    free(d->buf);
    d->buf = calloc(d->max + 1, sizeof(float));
    dl_set(d, ms_max);
}
static float dl_read(DelayLine *d) { return d->buf[d->cur]; }
static float dl_update(DelayLine *d, float v) {
    float o = d->buf[d->cur];
    d->buf[d->cur++] = v;
    if (d->cur >= d->last) d->cur = 0;
    return o;
}
static float dl_tap_unsafe(DelayLine *d, uint32_t idx, int off) {
    int t = (int)d->cur - ((int)idx + off);
    if (t < 0) t += (int)d->count;
    if (t < 0 || (uint32_t)t > d->max) return 0;
    return d->buf[t];
}
static float dl_tap(DelayLine *d, uint32_t idx) {
    if (idx >= d->count) idx = d->count ? d->count - 1 : 0;
    return dl_tap_unsafe(d, idx, -1);
}

typedef struct { DelayLine dl; float rate; } DecayDelay;
static float dd_update(DecayDelay *d, float v) {
    float p = v - d->rate * dl_read(&d->dl);
    return dl_update(&d->dl, p) + p * d->rate;
}

typedef struct {
    uint8_t input[6], output[6];
    uint16_t ch_max, ch;
    int32_t sample_rate, early_mode, early_gain, pre_delay, late_mode, late_gain, decay_time, hf_decay_ratio,
        coloration, reverb_gain, out_gain, dry_gain;
} ReverbParam;

typedef struct {
    int ready;
    uint8_t raw[0x44];  // last parameter bytes seen
    ReverbParam p;
    DelayLine fdn[4], pre, fc;
    DecayDelay decay[4];
    uint32_t early_time[10], pre_time;
    float early_gain[10], hf_direct[4], hf_prev[4], prev_fb[4];
} Reverb;

static const float rv_fdn_times[20] = {53.953247f, 79.192566f, 116.238770f, 130.615295f, 53.953247f, 79.192566f,
    116.238770f, 170.615295f, 5, 10, 5, 10, 47.03f, 71, 103, 170, 53.953247f, 79.192566f, 116.238770f, 170.615295f};
static const float rv_decay_times[20] = {7, 9, 13, 17, 7, 9, 13, 17, 1, 1, 1, 1, 7, 7, 13, 9, 7, 9, 13, 17};
static const float rv_early_times[50] = {0.0f, 3.5f, 2.8f, 3.9f, 2.7f, 13.4f, 7.9f, 8.4f, 9.9f, 12.0f,
    0.0f, 11.8f, 5.5f, 11.2f, 10.4f, 38.1f, 22.2f, 29.6f, 21.2f, 24.8f,
    0.0f, 41.5f, 20.5f, 41.3f, 0.0f, 29.5f, 33.8f, 45.2f, 46.8f, 0.0f,
    33.1f, 43.3f, 22.8f, 37.9f, 14.9f, 35.3f, 17.9f, 34.2f, 0.0f, 43.3f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_early_gain[50] = {0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f,
    0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f, 0.68f, 0.68f,
    0.50f, 0.70f, 0.70f, 0.68f, 0.50f, 0.68f, 0.68f, 0.70f, 0.68f, 0.00f,
    0.93f, 0.92f, 0.87f, 0.86f, 0.94f, 0.81f, 0.80f, 0.77f, 0.76f, 0.65f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_pre_times[5] = {12.5f, 40.0f, 50.0f, 50.0f, 0.0f};

static float q14(int32_t v) { return v / 16384.0f; }
static uint32_t rv_rate(const ReverbParam *p) {
    uint32_t sr = (uint32_t)q14(p->sample_rate);  // samples per millisecond
    return sr && sr <= 192 ? sr : 48;
}

static void reverb_update(Reverb *rv) {
    ReverbParam *p = &rv->p;
    uint32_t sr = rv_rate(p);
    float pre_ms = q14(p->pre_delay), early_gain = q14(p->early_gain), coloration = q14(p->coloration);
    float decay_time = q14(p->decay_time);
    int em = p->early_mode >= 0 && p->early_mode < 5 ? p->early_mode : 4;
    int lm = p->late_mode >= 0 && p->late_mode < 5 ? p->late_mode : 0;
    for (int i = 0; i < 10; i++) {
        // AUD01-026: the tables hold 10 taps per early mode (5 modes); only mode 0's row was ever read
        uint32_t t = (uint32_t)roundf(sr * (rv_early_times[em * 10 + i] + pre_ms));
        rv->early_time[i] = (t < rv->pre.max ? t : rv->pre.max) + 1;
        rv->early_gain[i] = rv_early_gain[em * 10 + i] * early_gain;
    }
    if (p->ch == 2) { rv->early_gain[4] *= 0.5f; rv->early_gain[5] *= 0.5f; }
    uint32_t pt = (uint32_t)roundf(sr * (rv_pre_times[em] + pre_ms));
    rv->pre_time = pt < rv->pre.max ? pt : rv->pre.max;
    float hf_ratio = q14(p->hf_decay_ratio), hf_cos = cosf(1280.0f / sr);
    for (int i = 0; i < 4; i++) {
        dl_set(&rv->fdn[i], rv_fdn_times[lm * 4 + i]);
        dl_set(&rv->decay[i].dl, rv_decay_times[lm * 4 + i]);
        float a = -3.0f * (rv->decay[i].dl.count + rv->fdn[i].count);
        float b = decay_time > 0 ? a / (decay_time * sr) : -1000.0f;
        float c, d;
        if (hf_ratio < 0.995f && hf_ratio > 0) {
            float e = powf(10.0f, (((1.0f / hf_ratio) - 1.0f) * 2) / 100 * (b / 10));
            float f = 1.0f - e, g = 2.0f - (e * 2 * hf_cos);
            float h = sqrtf(fmaxf(0, g * g - f * f * 4));
            c = f != 0 ? (g - h) / (f * 2) : 0;
            d = 1.0f - c;
        } else {
            c = 0;
            d = 1;
        }
        rv->hf_direct[i] = powf(10.0f, b / 1000) * d * 0.7071f;
        rv->hf_prev[i] = c;
        rv->prev_fb[i] = 0;
        rv->decay[i].rate = 0.6f * (1.0f - coloration);
    }
}

static void reverb_init(Reverb *rv) {
    uint32_t sr = rv_rate(&rv->p);
    for (int i = 0; i < 4; i++) {
        dl_init(&rv->fdn[i], sr, rv_fdn_times[16 + i]);
        dl_init(&rv->decay[i].dl, sr, rv_decay_times[16 + i]);
    }
    dl_init(&rv->pre, sr, 150.0f);  // long pre-delay needs REV3+... 350 ms
    dl_init(&rv->fc, sr, 5.0f);
    reverb_update(rv);
    rv->ready = 1;
}

static void reverb_process(Reverb *rv, float *const *in, float *const *out, uint32_t n) {
    static const int8_t oe1[10] = {0}, te[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    static const int8_t o1[4] = {0}, tf1[4] = {0, 1, 2, 3};
    static const int8_t oe2[10] = {0, 0, 1, 1, 0, 1, 0, 0, 1, 1}, o2[4] = {0, 0, 1, 1}, tf2[4] = {2, 0, 3, 1};
    static const int8_t oe4[10] = {0, 0, 1, 1, 0, 1, 2, 2, 3, 3}, o4[4] = {0, 1, 2, 3}, tf4[4] = {0, 1, 2, 3};
    static const int8_t oe6[20] = {0, 5, 0, 5, 1, 5, 1, 5, 4, 5, 4, 5, 2, 5, 2, 5, 3, 5, 3, 5};
    static const int8_t te6[20] = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9};
    static const int8_t o6[6] = {0, 1, 2, 3, 4, 5}, tf6[6] = {0, 1, 2, 3, -1, 3};
    int ch = rv->p.ch;
    const int8_t *oe, *tel, *o, *tf;
    int ne, nf;
    switch (ch) {
    case 1: oe = oe1; tel = te; o = o1; tf = tf1; ne = 10; nf = 4; break;
    case 2: oe = oe2; tel = te; o = o2; tf = tf2; ne = 10; nf = 4; break;
    case 4: oe = oe4; tel = te; o = o4; tf = tf4; ne = 10; nf = 4; break;
    case 6: oe = oe6; tel = te6; o = o6; tf = tf6; ne = 20; nf = 6; break;
    default: return;
    }
    float reverb_gain = q14(rv->p.reverb_gain), late_gain = q14(rv->p.late_gain);
    float out_gain = q14(rv->p.out_gain), dry_gain = q14(rv->p.dry_gain);
    for (uint32_t s = 0; s < n; s++) {
        float ov[6] = {0}, fb[4], fo[4], cin[6];
        for (int i = 0; i < ne; i++) ov[oe[i]] += dl_tap_unsafe(&rv->pre, rv->early_time[tel[i]], 0) * rv->early_gain[tel[i]];
        if (ch == 6) ov[5] *= 0.2f;
        float pre = 0;
        for (int c = 0; c < ch; c++) { cin[c] = in[c][s] * 64; pre += cin[c] * reverb_gain; }
        dl_update(&rv->pre, pre);
        float late = dl_tap(&rv->pre, rv->pre_time) * late_gain;
        for (int i = 0; i < 4; i++) {
            fo[i] = dl_read(&rv->fdn[i]) * rv->hf_direct[i] + rv->prev_fb[i] * rv->hf_prev[i];
            rv->prev_fb[i] = fo[i] = finite_or0(fo[i]);
        }
        fb[0] = fo[2] + fo[1];
        fb[1] = -fo[0] - fo[3];
        fb[2] = fo[0] - fo[3];
        fb[3] = fo[1] - fo[2];
        for (int i = 0; i < 4; i++) {
            fo[i] = finite_or0(dd_update(&rv->decay[i], finite_or0(fb[i] + late)));
            dl_update(&rv->fdn[i], fo[i]);
        }
        for (int i = 0; i < nf; i++) if (tf[i] >= 0) ov[o[i]] += fo[tf[i]];
        if (ch == 6) ov[4] += dl_update(&rv->fc, (fo[2] - fo[3]) * 0.5f);
        for (int c = 0; c < ch; c++) out[c][s] = (ov[c] * out_gain + cin[c] * dry_gain) / 64;
    }
}

// MP4-AUD-03: the aux effect (type 2). Each frame the renderer writes its input mix buffers into a "send" ring in the
// game's memory and replaces its output buffers with what the game wrote into a "return" ring: the game's own code
// (nn::audio::ReadAuxSendBuffer / WriteAuxReturnBuffer) processes the sound in between. Parameter (effect + 0x20):
// s8 input[24], output[24], u32 channels @0x30, sample rate, ring size in samples @0x38, max channels, send info
// @0x40, send storage @0x48, return info @0x50, return storage @0x58. An AuxBufferInfo is 0x80 bytes: the game's
// offsets at 0 / 4, the renderer's read offset at 0x40 and write offset at 0x44 (nn::audio::dsp::Write/ReadAuxBufferDsp).
typedef struct {
    int8_t input[24], output[24];
    uint32_t ch, count_max;
    uint64_t send_info, send_buf, ret_info, ret_buf;
} Aux;

// AUDIO-QA-01: the biquad filter effect (type 6; REV15's float version of BiquadFilterEffectParameter): input[6],
// output[6], 4 reserved, float numerator b0 b1 b2, float denominator a1 a2 (stored negated, as in the voices'
// filters: y = b0 x + b1 x1 + b2 x2 + a1 y1 + a2 y2), u8 channel count, u8 status.
typedef struct {
    int8_t input[6], output[6];
    float k[5];
    uint8_t ch;
    float st[6][2];
} BiquadFx;

// AUDIO-QA-01: the delay (type 3) and I3DL2 reverb (type 5) effects are still not rendered, but their dry path is:
// the output is the input times the effect's dry gain (Delay: Q14 at +40; I3dl2Reverb: float at +68), the wet part
// (echo / reverb) left out. Passing the whole input through, as before, was wrong for Metroid Prime 4: its reverb bus
// (mix 3: delay -> delay -> I3DL2 reverb with dry gain 0 -> two filters) is fed 4-8 dB hotter than the direct sound,
// for the reverb's quiet wet output (-16 / -18 dB). Passed through dry it doubled every cutscene sound at that level:
// the explosion overload. MP4_NO_FX_DRYGAIN=1: passed through whole again.
typedef struct {
    int8_t input[6], output[6];
    uint8_t ch;
    float dry;
} DryFx;

struct Effect {
    uint8_t type, enabled;
    int32_t mix_id;
    uint32_t order;
    Reverb rv;
    Aux aux;
    BiquadFx bq;
    DryFx dry;
    uint32_t aux_seen;  // the game's return write offset at our previous frame (unchanged: it wrote nothing since)
};

static bool aux_ptr_ok(uint64_t p) { return p >= 0x10000 && p < (1ull << 47) && !(p & 3); }

// One aux effect on a mix, for this frame of N samples (nn::audio::dsp::CommandListProcessor::ProcessCommand<AuxCommand>,
// once per channel: write offset = channel * N, and the ring offsets advance by channels * N after the last one).
static void aux_process(Effect *fx, Mix *m, uint32_t N) {
    Aux *a = &fx->aux;
    uint32_t ch = a->ch > 24 ? 24 : a->ch, cm = a->count_max;  // (AUD01-026: input/output hold 24 channels)
    static int no_aux = -1;
    if (no_aux < 0) no_aux = getenv("MP4_NO_AUX") ? 1 : 0;
    bool ready = ch && cm >= ch * N && aux_ptr_ok(a->send_info) && aux_ptr_ok(a->send_buf) && aux_ptr_ok(a->ret_info) &&
                 aux_ptr_ok(a->ret_buf);
    for (uint32_t c = 0; c < ch; c++)
        if (a->input[c] < 0 || (uint32_t)a->input[c] >= m->bufs || a->output[c] < 0 || (uint32_t)a->output[c] >= m->bufs)
            return;
    if (!fx->enabled || !ready || no_aux) {  // off: the renderer's offsets are reset and the sound passes through
        if (ready && !no_aux) {
            memset((void *)(uintptr_t)(a->send_info + 0x40), 0, 8), *(uint32_t *)(uintptr_t)(a->send_info + 0x4c) = 0;
            memset((void *)(uintptr_t)(a->ret_info + 0x40), 0, 8), *(uint32_t *)(uintptr_t)(a->ret_info + 0x4c) = 0;
        }
        for (uint32_t c = 0; c < ch; c++)
            if (a->input[c] != a->output[c])
                memcpy(m->buf + a->output[c] * N, m->buf + a->input[c] * N, N * sizeof(float));
        return;
    }
    uint32_t *wr = (uint32_t *)(uintptr_t)(a->send_info + 0x44), *rd = (uint32_t *)(uintptr_t)(a->ret_info + 0x40);
    int32_t *sb = (int32_t *)(uintptr_t)a->send_buf, *rb = (int32_t *)(uintptr_t)a->ret_buf;
    uint32_t w0 = *wr, r0 = *rd;
    if (w0 >= cm) w0 = 0;
    if (r0 >= cm) r0 = 0;
    // MP4-AUD-04: Metroid Prime 4's ring holds exactly two frames (2880 samples for 6 channels), so the game has to
    // read and answer every single frame (the console's renderer runs one frame per 5 ms, never two in a row). When it
    // has not written up to our read position (its write offset, return info + 4), what is there is an old lap:
    // this frame passes through unprocessed instead of replaying it. renderer_tick waits for the game (aux_wait).
    uint32_t gw = *(uint32_t *)(uintptr_t)(a->ret_info + 4);
    bool behind = gw != r0 || gw == fx->aux_seen;
    fx->aux_seen = gw;
    {
        static uint32_t frames, late, shown;
        frames++;
        late += behind;
        if (frames == 2000) {  // (every 10 s of sound, a few times: how often the game was late)
            if (shown < 6 && ++shown) LOG("[audren] aux: game late for %u of %u frames\n", late, frames);
            frames = late = 0;
        }
    }
    for (uint32_t c = 0; c < ch; c++) {
        const float *in = m->buf + a->input[c] * N;
        uint32_t p = (w0 + c * N) % cm;
        for (uint32_t i = 0; i < N; i++, p = p + 1 == cm ? 0 : p + 1) sb[p] = (int32_t)lrintf(in[i]);
    }
    for (uint32_t c = 0; c < ch; c++) {
        float *out = m->buf + a->output[c] * N;
        uint32_t p = (r0 + c * N) % cm;
        if (behind) {
            if (a->input[c] != a->output[c]) memcpy(out, m->buf + a->input[c] * N, N * sizeof(float));
            continue;
        }
        for (uint32_t i = 0; i < N; i++, p = p + 1 == cm ? 0 : p + 1) out[i] = (float)rb[p];
    }
    *wr = (w0 + ch * N) % cm;
    *rd = (r0 + ch * N) % cm;
}

// Effect slot update from EffectInParameterVersion1 (0xC0 bytes: type, is_new, enabled, mix, buffers, order, data).
static void effect_update(Effect *fx, const uint8_t *e) {
    if (fx->type != e[0]) memset(&fx->rv.p, 0, sizeof fx->rv.p), fx->rv.ready = 0;
    fx->type = e[0];
    fx->enabled = e[2];
    memcpy(&fx->mix_id, e + 4, 4);
    memcpy(&fx->order, e + 0x18, 4);
    if (fx->type == 2) {  // aux
        const uint8_t *d = e + 0x20;
        Aux a;
        memset(&a, 0, sizeof a);
        memcpy(a.input, d, 24);
        memcpy(a.output, d + 0x18, 24);
        memcpy(&a.ch, d + 0x30, 4);
        memcpy(&a.count_max, d + 0x38, 4);
        memcpy(&a.send_info, d + 0x40, 8);
        memcpy(&a.send_buf, d + 0x48, 8);
        memcpy(&a.ret_info, d + 0x50, 8);
        memcpy(&a.ret_buf, d + 0x58, 8);
        if (memcmp(&a, &fx->aux, sizeof a)) {
            fx->aux = a;
            static int nlog;
            if (nlog < 8 && ++nlog)
                LOG("[audren] aux effect: mix %d, %u channels, in %d %d %d %d %d %d -> out %d %d %d %d %d %d, ring %u samples, "
                    "enabled %u\n", fx->mix_id, a.ch, a.input[0], a.input[1], a.input[2], a.input[3], a.input[4], a.input[5],
                    a.output[0], a.output[1], a.output[2], a.output[3], a.output[4], a.output[5], a.count_max, fx->enabled);
        }
        return;
    }
    if (fx->type == 3 || fx->type == 5) {
        const uint8_t *d = e + 0x20;
        DryFx *x = &fx->dry;
        uint16_t ch;
        memcpy(x->input, d, 6);
        memcpy(x->output, d + 6, 6);
        memcpy(&ch, d + 14, 2);
        x->ch = ch > 6 ? 6 : (uint8_t)ch;
        if (fx->type == 3) {
            int32_t q;
            memcpy(&q, d + 40, 4);
            x->dry = q / 16384.0f;
        } else
            memcpy(&x->dry, d + 68, 4);
        if (!isfinite(x->dry) || x->dry < 0 || x->dry > 4) x->dry = 1;  // (unreadable: pass through, as before)
        return;
    }
    if (fx->type == 6) {
        const uint8_t *d = e + 0x20;
        BiquadFx *b = &fx->bq;
        float k[5];
        memcpy(k, d + 16, sizeof k);
        if (e[1] || memcmp(k, b->k, sizeof k)) memset(b->st, 0, sizeof b->st);  // (new, or other coefficients)
        memcpy(b->input, d, 6);
        memcpy(b->output, d + 6, 6);
        memcpy(b->k, k, sizeof k);
        b->ch = d[36] > 6 ? 6 : d[36];
        for (int i = 0; i < 5; i++) if (!isfinite(b->k[i])) b->ch = 0;  // (an unusable filter is left out)
        return;
    }
    if (fx->type != 4) return;
    const uint8_t *d = e + 0x20;
    uint16_t ch_max, ch;
    memcpy(&ch_max, d + 12, 2);
    memcpy(&ch, d + 14, 2);
    if (ch_max != 1 && ch_max != 2 && ch_max != 4 && ch_max != 6) return;
    if (ch != 1 && ch != 2 && ch != 4 && ch != 6) return;
    if (e[1] || !fx->rv.ready) {
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        if (getenv("LARECOMP_AUDIO_LOG"))
            LOG("[audren] reverb init: ch %u rate %d early %d/%d pre %d late %d/%d decay %d hf %d col %d gains %d/%d/%d\n",
                ch, fx->rv.p.sample_rate, fx->rv.p.early_mode, fx->rv.p.early_gain, fx->rv.p.pre_delay,
                fx->rv.p.late_mode, fx->rv.p.late_gain, fx->rv.p.decay_time, fx->rv.p.hf_decay_ratio,
                fx->rv.p.coloration, fx->rv.p.reverb_gain, fx->rv.p.out_gain, fx->rv.p.dry_gain);
        reverb_init(&fx->rv);
    } else if (memcmp(fx->rv.raw, d, 0x40)) {  // parameters changed (status byte at 0x40 ignored)
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        reverb_update(&fx->rv);
    }
}

// AUDIO-QA-01: Metroid Prime 4 puts one on its main sound bus (mix 2, every sound passes it) at boot and never changes
// it: a high shelf, 0 dB below ~150 Hz, -6 dB above ~2 kHz. Left out (as before), everything above ~1 kHz was up to
// 6 dB louder than on the Switch - harsher, and a mix that ran into the limiter. MP4_NO_FX_BIQUAD=1: left out again.
static void biquad_fx(Effect *fx, Mix *m, uint32_t N) {
    static int off = -1;
    if (off < 0) off = getenv("MP4_NO_FX_BIQUAD") && strcmp(getenv("MP4_NO_FX_BIQUAD"), "0") ? 1 : 0;
    BiquadFx *b = &fx->bq;
    for (int c = 0; c < b->ch; c++) {
        if ((uint8_t)b->input[c] >= m->bufs || (uint8_t)b->output[c] >= m->bufs) continue;
        float *in = m->buf + (uint8_t)b->input[c] * N, *out = m->buf + (uint8_t)b->output[c] * N;
        if (!fx->enabled || off) {
            if (in != out) memcpy(out, in, N * sizeof(float));
            continue;
        }
        float *st = b->st[c], *k = b->k;
        for (uint32_t i = 0; i < N; i++) {
            float x = in[i], y = x * k[0] + st[0];
            st[0] = x * k[1] + y * k[3] + st[1];
            st[1] = x * k[2] + y * k[4];
            out[i] = y;
        }
        st[0] = finite_or0(st[0]), st[1] = finite_or0(st[1]);
        if (!isfinite(out[N - 1])) memset(out, 0, N * sizeof(float));
    }
}

static void dry_fx(Effect *fx, Mix *m, uint32_t N) {
    static int off = -1;
    if (off < 0) off = getenv("MP4_NO_FX_DRYGAIN") && strcmp(getenv("MP4_NO_FX_DRYGAIN"), "0") ? 1 : 0;
    DryFx *x = &fx->dry;
    float g = fx->enabled && !off ? x->dry : 1.0f;  // (a disabled effect passes its input through)
    for (int c = 0; c < x->ch; c++) {
        if ((uint8_t)x->input[c] >= m->bufs || (uint8_t)x->output[c] >= m->bufs) continue;
        float *in = m->buf + (uint8_t)x->input[c] * N, *out = m->buf + (uint8_t)x->output[c] * N;
        if (g == 1.0f) { if (in != out) memcpy(out, in, N * sizeof(float)); continue; }
        for (uint32_t i = 0; i < N; i++) out[i] = in[i] * g;
    }
}

static void apply_effects(Renderer *r, int32_t mix_id, Mix *m) {
    uint32_t N = r->sample_count;
    for (uint32_t order = 0; order < r->effects; order++) {
        for (uint32_t i = 0; i < r->effects; i++) {
            Effect *fx = &r->fx[i];
            if (fx->type == 2 && fx->mix_id == mix_id && fx->order == order) { aux_process(fx, m, N); continue; }
            if (fx->type == 6 && fx->mix_id == mix_id && fx->order == order) { biquad_fx(fx, m, N); continue; }
            if ((fx->type == 3 || fx->type == 5) && fx->mix_id == mix_id && fx->order == order) { dry_fx(fx, m, N); continue; }
            if (fx->type != 4 || fx->mix_id != mix_id || fx->order != order || !fx->rv.ready) continue;
            int ch = fx->rv.p.ch;
            float *in[6], *out[6];
            int ok = 1;
            for (int c = 0; c < ch; c++) {
                if (fx->rv.p.input[c] >= m->bufs || fx->rv.p.output[c] >= m->bufs) ok = 0;
                in[c] = m->buf + (fx->rv.p.input[c] % MIXBUF_MAX) * N;
                out[c] = m->buf + (fx->rv.p.output[c] % MIXBUF_MAX) * N;
            }
            if (!ok) continue;
            static int no_reverb = -1;
            if (no_reverb < 0) no_reverb = getenv("LARECOMP_NO_REVERB") ? 1 : 0;
            static int toggle = -1;
            if (toggle < 0) toggle = getenv("LARECOMP_REVERB_TOGGLE") ? atoi(getenv("LARECOMP_REVERB_TOGGLE")) : 0;
            int off = no_reverb || !g_settings.reverb || (toggle && (r->elapsed_frames / toggle) % 2);
            if (fx->enabled && !off) reverb_process(&fx->rv, in, out, N);
            else
                for (int c = 0; c < ch; c++) if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        }
    }
}

static int hf_log = -1;
static double hf[1024];

// AUDIO-QA-01 (test-only, off unless MP4_AUDIO_QA=1): once a second, the loudest sample of each sub mix (after its
// effects, times its volume) and of each final-mix channel, before and after the limiter, the limiter's deepest cut,
// how many samples the tanh knee rounded off or the clamp cut, and the emptiest the device queue got.
// MP4_AUDIO_QA_WAV=<file>: the six final-mix channels before the fold-down (32-bit float; a private capture).
static int aq = -1;
static struct { float mix[8], ch[6], pre, post, gmin; uint32_t knee, clamp, frames, qmin, qzero, starve6; } aqs;
static FILE *aq_wav;
static uint32_t aq_wav_bytes;
static void aq_reset(void) { memset(&aqs, 0, sizeof aqs); aqs.gmin = 1; aqs.qmin = 0xffffffffu; }
static void aq_wav_header(void) {
    uint32_t h[11] = {0x46464952, 36 + aq_wav_bytes, 0x45564157, 0x20746d66, 16, 0x00060003, 48000, 48000 * 24,
                      0x00200018, 0x61746164, aq_wav_bytes};
    fseek(aq_wav, 0, SEEK_SET);
    fwrite(h, 4, 11, aq_wav);
    fseek(aq_wav, 0, SEEK_END);
}
static void aq_init(void) {
    aq = getenv("MP4_AUDIO_QA") && strcmp(getenv("MP4_AUDIO_QA"), "0") ? 1 : 0;
    aq_reset();
    if (aq && getenv("MP4_AUDIO_QA_WAV") && (aq_wav = fopen(getenv("MP4_AUDIO_QA_WAV"), "wb"))) aq_wav_header();
    if (aq) LOG("[audqa] on%s\n", aq_wav ? " (6-channel capture)" : "");
}
static float aq_peak(const float *b, uint32_t n, float g) {
    float pk = 0;
    for (uint32_t i = 0; i < n; i++) if (fabsf(b[i]) > pk) pk = fabsf(b[i]);
    return pk * fabsf(g) / 32768.f;
}
static float aq_db(float v) { return v > 1e-6f ? 20 * log10f(v) : -120; }
static void aq_frame_end(Renderer *r) {
    if (++aqs.frames < r->sample_rate / r->sample_count) return;  // (one line a second)
    LOG("[audqa] f%llu sub", (unsigned long long)r->elapsed_frames);
    for (uint32_t m = 1; m < 8 && m < r->nmix; m++)
        if (r->mix[m].used) LOG(" m%u %.1f", m, aq_db(aqs.mix[m]));
    LOG(" | final %.1f ch", aq_db(aqs.mix[0]));
    for (int c = 0; c < 6; c++) LOG(" %.1f", aq_db(aqs.ch[c]));
    LOG(" | pre %.1f post %.1f gain %.1f dB knee %u clamp %u | queue min %d zero %u | 5.1 voice dry %u\n", aq_db(aqs.pre),
        aq_db(aqs.post), aq_db(aqs.gmin), aqs.knee, aqs.clamp, aqs.qmin == 0xffffffffu ? -1 : (int)aqs.qmin, aqs.qzero, aqs.starve6);
    if (aq_wav) { aq_wav_header(); fflush(aq_wav); }
    aq_reset();
}

static void render_frame(Renderer *r, float *stereo) {
    if (hf_log < 0) hf_log = getenv("LARECOMP_AUDIO_HF") ? 1 : 0;
    if (aq < 0) aq_init();
    static int stall_every = -1, stall_ms;  // (AUDIO-QA-01 stress, MP4_AUDIO_QA_STALL=<every s>,<ms>: a hitch now and then)
    static uint32_t stall_n;
    if (stall_every < 0) {
        const char *e = aq > 0 ? getenv("MP4_AUDIO_QA_STALL") : NULL;
        stall_every = e ? atoi(e) : 0;
        stall_ms = e && strchr(e, ',') ? atoi(strchr(e, ',') + 1) : 0;
    }
    if (stall_every > 0 && stall_ms > 0 && ++stall_n % (uint32_t)(stall_every * 200) == 0) SDL_Delay((uint32_t)stall_ms);
    uint32_t N = r->sample_count;
    for (uint32_t m = 0; m < r->nmix; m++)
        if (r->mix[m].buf) memset(r->mix[m].buf, 0, sizeof(float) * MIXBUF_MAX * N);
    int16_t tmp[HIST + 4096];
    float smp[4096];
    for (uint32_t vi = 0; vi < r->voices; vi++) {
        Voice *v = &r->voice[vi];
        if (!v->in_use) continue;
        int play = voice_prepare(r, v);
        if (!play || v->wb_count == 0 || v->drop) continue;
        Mix *dst = find_mix(r, v->mix_id);
        float ratio = (float)v->rate / r->sample_rate * v->pitch;
        if (!(ratio > 0) || ratio > 8) ratio = 1;
        int nch = v->chans > 6 ? 6 : v->chans;
        for (int c = 0; c < nch; c++) {
            uint32_t rid = v->chan_ids[c] % r->voices;
            ChanState *cs = &r->chst[rid];
            ChanRes *cr = &r->chres[rid];
            int need = (int)(cs->fraction + ratio * N);
            if (need > 4096) need = 4096;
            memcpy(tmp, cs->hist, sizeof cs->hist);
            int got = decode_voice(v, c, cs, tmp + HIST, need);
            if (got < need) memset(tmp + HIST + got, 0, (need - got) * 2);
            if (aq > 0 && got < need && v->chans >= 6 && c == 0) aqs.starve6++;  // (AUDIO-QA-01: a 5.1 voice ran dry)
            float pos = cs->fraction;
            for (uint32_t i = 0; i < N; i++, pos += ratio) {
                int k = (int)pos;
                float f = pos - k;
                if (k + 3 > need + HIST - 1) k = need + HIST - 4;
                float y0 = tmp[k], y1 = tmp[k + 1], y2 = tmp[k + 2], y3 = tmp[k + 3];
                if (ratio == 1.0f && f == 0) { smp[i] = y1; continue; }
                // 4-point Hermite between y1 and y2
                float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2 * y2 - 0.5f * y3;
                float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                smp[i] = ((c3 * f + c2) * f + c1) * f + y1;
            }
            for (int fi = 0; fi < 2; fi++) {
                if (!v->bq_on[fi]) continue;
                float *st = cs->bq[fi], *k = v->bq[fi];
                if (v->bq_reset[fi]) st[0] = st[1] = 0;
                for (uint32_t i = 0; i < N; i++) {
                    float in = smp[i], o = in * k[0] + st[0];
                    st[0] = in * k[1] + o * k[3] + st[1];
                    st[1] = in * k[2] + o * k[4];
                    smp[i] = o;
                }
                st[0] = finite_or0(st[0]), st[1] = finite_or0(st[1]);
                if (!isfinite(smp[N - 1])) memset(smp, 0, N * sizeof smp[0]);
            }
            cs->fraction = cs->fraction + ratio * N - need;
            if (cs->fraction < 0 || cs->fraction >= 1) cs->fraction = 0;
            memcpy(cs->hist, tmp + need, sizeof cs->hist);
            if (hf_log) {
                // Goertzel power around 19.6 kHz (scaled by volume)
                double w = 2 * M_PI * 19582.0 / r->sample_rate, cw = 2 * cos(w), q1 = 0, q2 = 0;
                for (uint32_t i = 0; i < N; i++) { double q0 = cw * q1 - q2 + smp[i]; q2 = q1; q1 = q0; }
                double e = (q1 * q1 + q2 * q2 - q1 * q2 * cw) * v->volume * v->volume / N;
                hf[vi] += e;
            }
            static int solo = -2;
            if (solo == -2) solo = getenv("LARECOMP_AUDIO_SOLO") ? atoi(getenv("LARECOMP_AUDIO_SOLO")) : -1;
            if (solo >= 0 && (int)vi != solo) continue;
            if (!dst) {  // MP4-AUD-02: through a splitter - channel c takes destinations c, c + nch, c + 2 nch, ...
                if (!r->spl || v->splitter_id >= r->splitters) continue;
                SplInfo *si = &r->spl[v->splitter_id];
                for (uint32_t k = (uint32_t)c; k < si->n; k += (uint32_t)nch) {
                    int32_t id = si->dest[k];
                    if (id < 0 || id >= SPL_DEST_MAX) continue;
                    SplDest *sd = &r->spd[id];
                    Mix *dm = sd->used ? find_mix(r, sd->mix_id) : NULL;
                    if (!dm) continue;
                    for (uint32_t b = 0; b < dm->bufs && b < MIXBUF_MAX; b++) {
                        float g0 = v->prev_volume * sd->prev[b], g1 = v->volume * sd->vol[b];
                        if (g0 == 0 && g1 == 0) continue;
                        float *o = dm->buf + b * N, dg = (g1 - g0) / N;
                        for (uint32_t i = 0; i < N; i++) o[i] += smp[i] * (g0 + dg * i);
                    }
                }
                continue;
            }
            for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++) {
                float g0 = v->prev_volume * cr->prev[b], g1 = v->volume * cr->mix[b];
                if (g0 == 0 && g1 == 0) continue;
                float *o = dst->buf + b * N, dg = (g1 - g0) / N;
                for (uint32_t i = 0; i < N; i++) o[i] += smp[i] * (g0 + dg * i);
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanRes *cr = &r->chres[v->chan_ids[c] % r->voices];
            memcpy(cr->prev, cr->mix, sizeof cr->prev);
        }
        v->bq_reset[0] = v->bq_reset[1] = 0;
        v->prev_volume = v->volume;
    }
    if (hf_log && r->elapsed_frames % 200 == 0) {
        LOG("[audren] hf f%llu:", (unsigned long long)r->elapsed_frames);
        for (uint32_t k = 0; k < r->voices; k++)
            if (hf[k] > 1e6)
                LOG(" v%u=%.0f(%llx bq %d%d %.3f/%.3f fmt %u rate %u pitch %.3f)", k, hf[k] / 1e6,
                    (unsigned long long)r->voice[k].wb[0].addr, r->voice[k].bq_on[0], r->voice[k].bq_on[1],
                    r->voice[k].bq[1][0], r->voice[k].bq[1][3], r->voice[k].fmt, r->voice[k].rate, r->voice[k].pitch);
        LOG("\n");
        memset(hf, 0, sizeof hf);
    }
    for (uint32_t k = 0; r->spd && k < r->spd_n; k++)  // (the splitter volumes' ramps end here)
        if (r->spd[k].used) memcpy(r->spd[k].prev, r->spd[k].vol, sizeof r->spd[k].prev);
    // sub mixes, deepest first
    int depth[64] = {0};
    int maxd = 0;
    for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
        if (!r->mix[m].used) continue;
        int d = 0;
        for (Mix *x = &r->mix[m]; x && d < 64; x = find_mix(r, x->dest)) { if (x == &r->mix[0]) break; d++; }
        depth[m] = d;
        if (d > maxd) maxd = d;
    }
    for (int d = maxd; d >= 1; d--) {
        for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
            Mix *s = &r->mix[m];
            if (!s->used || depth[m] != d) continue;
            apply_effects(r, (int32_t)m, s);
            if (aq && m < 8) {
                float pk = aq_peak(s->buf, s->bufs * N, s->volume);
                if (pk > aqs.mix[m]) aqs.mix[m] = pk;
            }
            Mix *t = find_mix(r, s->dest);
            if (!t || t == s) continue;
            for (uint32_t i = 0; i < s->bufs; i++)
                for (uint32_t j = 0; j < t->bufs; j++) {
                    float g = s->volume * s->vol[i * MIXBUF_MAX + j];
                    if (g == 0) continue;
                    float *src = s->buf + i * N, *o = t->buf + j * N;
                    for (uint32_t k = 0; k < N; k++) o[k] += src[k] * g;
                }
        }
    }
    // final mix -> device sink (FL FR FC LFE BL BR) -> stereo
    Mix *f = find_mix(r, 0);
    if (f) apply_effects(r, 0, f);
    if (aq && f) {
        float pk = aq_peak(f->buf, f->bufs * N, f->volume);
        if (pk > aqs.mix[0]) aqs.mix[0] = pk;
    }
    if (!r->os_ready) {  // MP4_LIMITER_LOOKAHEAD=0: MP4-AUD-05's limiter (no look-ahead)
        const char *e = getenv("MP4_LIMITER_LOOKAHEAD");
        outstage_init(&r->os, !(e && !strcmp(e, "0")));
        r->os_ready = 1;
    }
    for (uint32_t i = 0; i < N; i++) {
        float ch[6] = {0};
        if (f && r->sink_used)
            for (int c = 0; c < r->sink_inputs && c < 6; c++)
                if (r->sink_input[c] < f->bufs) ch[c] = f->buf[r->sink_input[c] * N + i] * f->volume / 32768.f;
        float L, R;
        // MP4-AUD-05: an output limiter. Folding six channels to stereo adds the centre, bass and rear channels to
        // the fronts, so loud passages (the 5.1 cutscene movies, explosions) went past full scale and were cut off
        // flat: crackle. The level above the threshold (-1 dB) is turned down smoothly instead (AUDIO-QA-01: with a
        // 1.3 ms look-ahead, audio_outstage.h). MP4_NO_LIMITER=1: the old cut.
        static int no_lim = -1;
        if (no_lim < 0) no_lim = getenv("MP4_NO_LIMITER") ? 1 : 0;
        if (no_lim) {
            L = ch[0], R = ch[1];
            if (r->sink_inputs >= 6) {
                L += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[4];
                R += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[5];
            }
            L = isfinite(L) ? clampf(L, -1, 1) : 0, R = isfinite(R) ? clampf(R, -1, 1) : 0;
        } else {
            int knee = outstage_process(&r->os, ch, r->sink_inputs >= 6 ? 6 : 2, &L, &R);
            if (r->os.in_pk > r->lim_peak) r->lim_peak = r->os.in_pk;
            if (aq) {
                aqs.knee += (uint32_t)knee;
                if (r->os.gain < aqs.gmin) aqs.gmin = r->os.gain;
            }
        }
        stereo[i * 2] = L, stereo[i * 2 + 1] = R;
        if (aq) {
            for (int c = 0; c < 6; c++) if (fabsf(ch[c]) > aqs.ch[c]) aqs.ch[c] = fabsf(ch[c]);
            if (aq_wav && fwrite(ch, sizeof ch, 1, aq_wav) == 1) aq_wav_bytes += sizeof ch;
            if (r->os.in_pk > aqs.pre) aqs.pre = r->os.in_pk;
            aqs.clamp += (fabsf(L) >= 1) + (fabsf(R) >= 1);
            float pk = fabsf(L) > fabsf(R) ? fabsf(L) : fabsf(R);
            if (pk > aqs.post) aqs.post = pk;
        }
    }
    if (aq) aq_frame_end(r);
    if (r->elapsed_frames % 2000 == 1999) {  // (every 10 s: the loudest sample before the limiter, when over full scale)
        if (r->lim_peak > 1.0f && r->lim_logs < 12 && ++r->lim_logs)
            LOG("[audren] limiter: peak %.1f dB over full scale in the last 10 s\n", 20 * log10f(r->lim_peak));
        r->lim_peak = 0;
    }
}

// Output gain: menu volume times LARECOMP_AUDIO_GAIN (applied live).
static void apply_gain(SDL_AudioStream *st) {
    static double env = -1;
    if (env < 0) env = getenv("LARECOMP_AUDIO_GAIN") ? atof(getenv("LARECOMP_AUDIO_GAIN")) : 1.0;
    float g = (float)(env * g_settings.volume);
    if (st && SDL_GetAudioStreamGain(st) != g) SDL_SetAudioStreamGain(st, g);
}

static void wav_header(FILE *f, uint32_t bytes) {
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00020003, 48000, 48000 * 8,
                      0x00200008, 0x61746164, bytes};
    fseek(f, 0, SEEK_SET);
    fwrite(h, 4, 11, f);
    fseek(f, 0, SEEK_END);
}

// After a frame: give the game's audio thread the time to read the aux send ring and write the return ring (it has
// done both when its read offset equals our write offset and its write offset our read offset) before the next frame
// is rendered. At most 3 ms a frame; a game that isn't answering at all (loading, paused) is not waited for.
static void aux_wait(Renderer *r) {
    static int idle;
    uint64_t si = 0, ri = 0;  // AUD01-013: the ring addresses are read under the lock (RequestUpdate rewrites them)
    pthread_mutex_lock(&r->lock);
    for (uint32_t i = 0; i < r->effects && !si; i++)
        if (r->fx[i].type == 2 && r->fx[i].enabled && r->fx[i].aux.ch && aux_ptr_ok(r->fx[i].aux.send_info) &&
            aux_ptr_ok(r->fx[i].aux.ret_info) && aux_ptr_ok(r->fx[i].aux.send_buf) && aux_ptr_ok(r->fx[i].aux.ret_buf))
            si = r->fx[i].aux.send_info, ri = r->fx[i].aux.ret_info;
    pthread_mutex_unlock(&r->lock);
    if (!si || getenv("MP4_NO_AUX")) return;
    const volatile uint32_t *s = (const volatile uint32_t *)(uintptr_t)si;
    const volatile uint32_t *t = (const volatile uint32_t *)(uintptr_t)ri;
    int budget = idle > 40 ? 1 : 30;  // (x 0.1 ms)
    for (int k = 0; k < budget && !r->quit; k++) {
        if (s[0] == s[0x44 / 4] && t[1] == t[0x40 / 4]) { idle = 0; return; }
        SDL_DelayNS(100000);
    }
    if (idle < 1000) idle++;
}

static void *renderer_tick(void *arg) {
    Renderer *r = arg;
    float out[2 * 4096];
    uint32_t N = r->sample_count > 4096 ? 4096 : r->sample_count;
    int frame_bytes = (int)(N * 2 * sizeof(float));
    uint64_t next = 0;
    struct timespec now;
    int target = 4 * frame_bytes;  // queued audio to keep ahead of the device: >= 2 device periods
    if (r->stream) {
        SDL_AudioSpec dev;
        int dev_frames = 0;
        if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(r->stream), &dev, &dev_frames) && dev_frames > 0) {
            int t = (2 * dev_frames * (int)r->sample_rate / (dev.freq ? dev.freq : 48000) + (int)N) * 2 * (int)sizeof(float);
            if (t > target) target = t;
            LOG("[audren] device %d Hz, %d frames/period; queue target %d samples\n", dev.freq, dev_frames,
                target / (2 * (int)sizeof(float)));
        }
    }
    while (!r->quit) {
        if (r->stream) {
            // AUD01-006: a device that stops pulling (unplugged headset, PulseAudio stall) must not stop the renderer
            // for good - the game waits on its event. Past a few frames' time the queue is dropped, as audout does.
            uint64_t limit = SDL_GetTicksNS() + 4ull * N * 1000000000ull / r->sample_rate + 250000000ull;
            while (SDL_GetAudioStreamQueued(r->stream) >= target && !r->quit) {
                if (SDL_GetTicksNS() > limit) {
                    static int warned;
                    if (warned++ < 5)
                        LOG("[audren] device stalled (%d bytes queued): queue dropped\n", SDL_GetAudioStreamQueued(r->stream));
                    SDL_ClearAudioStream(r->stream);
                    break;
                }
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
        } else {
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t t = now.tv_sec * 1000000000ull + now.tv_nsec;
            if (!next) next = t;
            if (next > t) { struct timespec ts = {0, (long)(next - t)}; nanosleep(&ts, NULL); }
            next += (uint64_t)N * 1000000000ull / r->sample_rate;
        }
        pthread_mutex_lock(&r->lock);
        if (r->state == 0) {
            render_frame(r, out);
            r->elapsed_frames++;
        } else {
            memset(out, 0, frame_bytes);
        }
        pthread_mutex_unlock(&r->lock);
        if (r->stream && aq > 0 && r->state == 0 && r->elapsed_frames > 200) {  // (AUDIO-QA-01: queued bytes before this frame)
            int q = SDL_GetAudioStreamQueued(r->stream);
            if (q >= 0 && (uint32_t)q < aqs.qmin) aqs.qmin = (uint32_t)q;
            if (q == 0) aqs.qzero++;
        }
        if (r->stream) { apply_gain(r->stream); SDL_PutAudioStreamData(r->stream, out, frame_bytes); }
        if (r->wav && r->state == 0) {
            fwrite(out, 1, frame_bytes, r->wav);
            r->wav_bytes += frame_bytes;
            if ((r->elapsed_frames & 255) == 0) { wav_header(r->wav, r->wav_bytes); fflush(r->wav); }
        }
        pthread_mutex_lock(&g_klock);
        kernel_signal(r->event);
        pthread_mutex_unlock(&g_klock);
        if (r->state == 0) aux_wait(r);
    }
    return NULL;
}

// MP4-AUD-01: the voice record's layout. Version 0 (0x170 bytes, Link's Awakening): two biquad filters of 12 bytes
// (enable, reserved, s16 Q14 numerator[3] / denominator[2]). Version 1 (0x188 bytes; Metroid Prime 4, REV15 -
// nn::audio::VoiceInfoManager::UpdateVoiceInParameter(Voice::UpdateData<1>)): each filter is 0x18 bytes (enable, 3
// reserved, float numerator[3] / denominator[2]), so everything after the filters sits 0x18 further on. Reading MP4's
// voices as version 0 misread every voice: no sound, and an ADPCM coefficient address of -1 crashed the decoder.
#define VOICE_V0_SIZE 0x170
#define VOICE_V1_SIZE 0x188
static void update_voice(Renderer *r, Voice *v, const uint8_t *p, uint8_t *out, bool v1) {
    const int d = v1 ? VOICE_V1_SIZE - VOICE_V0_SIZE : 0;  // (the shift of every field after the biquad filters)
    uint8_t is_new = p[8];
    if (is_new) {
        memset(v, 0, sizeof *v);
        v->play_state = 1;
        v->mix_id = -1;
        v->splitter_id = 0xFFFFFFFF;
        for (int i = 0; i < WB_COUNT; i++) v->wb[i].sent = 1;
        v->is_new = 1;
    }
    v->in_use = 1;
    uint8_t ps = p[10];
    if (ps == 0) v->play_state = 0;
    else if (ps == 1) { if (v->play_state != 1) v->play_state = 2; }
    else if (ps == 2) v->play_state = 3;
    v->fmt = p[11];
    memcpy(&v->rate, p + 12, 4);
    uint32_t ch;
    memcpy(&ch, p + 24, 4);
    v->chans = ch > 6 ? 6 : (uint8_t)ch;
    memcpy(&v->pitch, p + 28, 4);
    memcpy(&v->volume, p + 32, 4);
    memcpy(&v->wb_count, p + 60 + d, 4);
    memcpy(&v->ds_addr, p + 72 + d, 8);
    memcpy(&v->mix_id, p + 88 + d, 4);
    memcpy(&v->splitter_id, p + 92 + d, 4);
    memcpy(v->chan_ids, p + 320 + d, 24);
    v->flush += p[345 + d];
    memcpy(&v->behaviour, p + 348 + d, 2);
    if (p[344 + d]) v->drop = 0;
    for (int f = 0; f < 2; f++) {  // BiquadFilterParameter: enable, reserved, numerator[3], denominator[2]
        const uint8_t *b = p + 36 + f * (v1 ? 0x18 : 12);
        if (b[0] && !v->bq_on[f]) {
            v->bq_reset[f] = 1;
            if (getenv("LARECOMP_AUDIO_LOG")) {
                int16_t k[5];
                memcpy(k, b + 2, 10);
                LOG("[audren] v%ld biquad%d on: %d %d %d / %d %d\n", (long)(v - r->voice), f, k[0], k[1], k[2], k[3], k[4]);
            }
        }
        v->bq_on[f] = b[0];
        if (v1) {  // (version 1: floats, already scaled)
            memcpy(v->bq[f], b + 4, 5 * sizeof(float));
        } else {
            int16_t c[5];
            memcpy(c, b + 2, 10);
            for (int k = 0; k < 5; k++) v->bq[f][k] = c[k] / 16384.0f;
        }
    }
    if (is_new) {  // (the first voices' routes, for the log)
        static int nlog;
        if (nlog < 12 && ++nlog)
            LOG("[audren] voice %ld: format %u, %u Hz, %u ch, mix %d, splitter %d\n", (long)(v - r->voice), v->fmt, v->rate,
                v->chans, v->mix_id, (int)v->splitter_id);
    }
    ChanState *cs0 = &r->chst[v->chan_ids[0] % r->voices];
    if (is_new)
        for (int c = 0; c < v->chans; c++) memset(r->chst[v->chan_ids[c] % r->voices].valid, 0, WB_COUNT);
    for (int i = 0; i < WB_COUNT; i++) {
        const uint8_t *w = p + 96 + d + i * 0x38;
        WaveBuf *wb = &v->wb[i];
        if (!cs0->valid[i] && wb->sent) wb->addr = 0;
        if (!w[26]) {  // !SentToServer: a new buffer for the DSP
            memcpy(&wb->addr, w, 8);
            memcpy(&wb->size, w + 8, 8);
            memcpy(&wb->start, w + 16, 4);
            memcpy(&wb->end, w + 20, 4);
            wb->loop = w[24];
            wb->eos = w[25];
            memcpy(&wb->loop_count, w + 28, 4);
            memcpy(&wb->ctx, w + 32, 8);
            memcpy(&wb->loop_start, w + 48, 4);
            memcpy(&wb->loop_end, w + 52, 4);
            if ((r->revision >> 24) - '0' < 8) {  // WaveBuffer version 1: loop forever over [start, end)
                wb->loop_count = -1;
                wb->loop_start = wb->loop_end = 0;
            }
            wb->sent = 0;
            if (aq > 0 && v->fmt == 2 && v->chans >= 6 && wb->addr && wb->size) wb->aqh = aq_hash(wb->addr, wb->size);
            static int dumped;
            if (getenv("LARECOMP_AUDIO_DUMPWB") && !dumped && wb->size > 0x100000 && v->fmt == 6 && v->ds_addr) {
                dumped = 1;
                FILE *f = fopen("build/wb_dump.bin", "wb");
                if (f) {
                    uint32_t hdr[4] = {(uint32_t)wb->size, wb->start, wb->end, (uint32_t)(wb->ctx != 0)};
                    fwrite(hdr, 4, 4, f);
                    fwrite((const void *)(uintptr_t)v->ds_addr, 1, 32, f);
                    int16_t ctx[3] = {0};
                    if (wb->ctx) memcpy(ctx, (const void *)(uintptr_t)wb->ctx, 6);
                    fwrite(ctx, 2, 3, f);
                    fwrite((const void *)(uintptr_t)wb->addr, 1, wb->size, f);
                    fclose(f);
                    LOG("[audren] dumped wave buffer %llx (%llx bytes) ds %llx ctx %d %d %d\n", (unsigned long long)wb->addr,
                        (unsigned long long)wb->size, (unsigned long long)v->ds_addr, ctx[0], ctx[1], ctx[2]);
                }
            }
            static int vlog = -1;
            if (vlog < 0) vlog = getenv("LARECOMP_AUDIO_LOG") ? 1 : 0;
            if (vlog)
                LOG("[audren] f%llu v%ld wb%d fmt %u rate %u ch %u pitch %.3f vol %.3f mix %d res %u addr %llx size %llx "
                    "[%u,%u) loop %u/%d eos %u ctx %llx ds %llx\n", (unsigned long long)r->elapsed_frames,
                    (long)(v - r->voice), i, v->fmt, v->rate, v->chans, v->pitch, v->volume, v->mix_id, v->chan_ids[0],
                    (unsigned long long)wb->addr, (unsigned long long)wb->size, wb->start, wb->end, wb->loop,
                    wb->loop_count, wb->eos, (unsigned long long)wb->ctx, (unsigned long long)v->ds_addr);
            if (vlog && v->ds_addr) {
                const int16_t *k = (const int16_t *)(uintptr_t)v->ds_addr;
                LOG("[audren]   coefs v%ld:", (long)(v - r->voice));
                for (int j = 0; j < 19; j++) LOG(" %d", k[j]);
                LOG("\n");
            }
        }
    }
    // VoiceOutStatus
    if (is_new || v->is_new) {
        memset(out, 0, 0x10);
    } else {
        memcpy(out, &cs0->played, 8);
        memcpy(out + 8, &cs0->consumed, 4);
        out[12] = v->drop;
    }
}

// The splitter section of an update (nn::audio::server::SplitterContext::Update): a 0x20 header 'SNDH' {info count,
// data count}, then only what changed: infos 'SNDI' {id, sample rate, destination count, destination data ids...}
// of 0x1c + 4 * count bytes, then destination data 'SNDD' {id, float volume[24], mix id @0x68, (version 2: two float
// biquad filters @0x6c), in use, reset previous volume} of 0x70 (version 1) or 0xa8 (version 2) bytes.
static void update_splitters(Renderer *r, const uint8_t *p, const uint8_t *end) {
    if (end < p + 0x20 || *(const uint32_t *)p != 0x48444E53) return;
    if (!r->spl) r->spl = calloc(r->splitters ? r->splitters : 1, sizeof(SplInfo));
    if (!r->spd) r->spd = calloc(SPL_DEST_MAX, sizeof(SplDest));
    uint32_t ninfo = *(const uint32_t *)(p + 4), ndata = *(const uint32_t *)(p + 8);
    const uint8_t *q = p + 0x20;
    for (uint32_t i = 0; i < ninfo && q + 0x10 <= end; i++) {
        if (*(const uint32_t *)q != 0x49444E53) break;
        int32_t id, n;
        memcpy(&id, q + 4, 4);
        memcpy(&n, q + 12, 4);
        if (n < 0 || q + 0x10 + (size_t)n * 4 > end) break;
        if (id >= 0 && (uint32_t)id < r->splitters) {
            SplInfo *si = &r->spl[id];
            si->n = n > SPL_PER_INFO ? SPL_PER_INFO : (uint32_t)n;
            memcpy(si->dest, q + 0x10, si->n * 4);
        }
        q += 0x1c + (size_t)n * 4;
    }
    if (!ndata || q >= end) return;
    size_t stride = (size_t)(end - q) >= (size_t)ndata * 0xa8 ? 0xa8 : 0x70;
    {
        static int logged;
        if (!logged++) LOG("[audren] splitters: destination records of 0x%x bytes (%u infos, %u destinations in this update)\n",
                           (unsigned)stride, ninfo, ndata);
    }
    for (uint32_t i = 0; i < ndata && q + stride <= end; i++, q += stride) {
        if (*(const uint32_t *)q != 0x44444E53) break;
        int32_t id;
        memcpy(&id, q + 4, 4);
        if (id < 0 || id >= SPL_DEST_MAX) continue;
        SplDest *sd = &r->spd[id];
        uint8_t used = q[stride == 0xa8 ? 0x9c : 0x6c], reset = stride == 0xa8 ? q[0x9d] : 0;
        memcpy(sd->vol, q + 8, sizeof sd->vol);
        memcpy(&sd->mix_id, q + 0x68, 4);
        if ((used && !sd->used) || reset) memcpy(sd->prev, sd->vol, sizeof sd->prev);  // (no ramp from a stale volume)
        sd->used = used;
        if ((uint32_t)id + 1 > r->spd_n) r->spd_n = (uint32_t)id + 1;
    }
}

static void update_mix(Renderer *r, const uint8_t *p, int id) {
    if (id < 0 || (uint32_t)id >= r->nmix) return;
    Mix *m = &r->mix[id];
    memcpy(&m->volume, p, 4);
    memcpy(&m->bufs, p + 8, 4);
    if (m->bufs > MIXBUF_MAX) m->bufs = MIXBUF_MAX;
    m->used = p[12];
    memcpy(&m->dest, p + 0x924, 4);
    memcpy(&m->dest_splitter, p + 0x928, 4);
    if (aq < 0) aq_init();
    if (aq > 0 && (int32_t)m->dest_splitter >= 0) {  // (AUDIO-QA-01: a sub mix routed through a splitter - not implemented)
        static int n;
        if (n < 8 && ++n) LOG("[audqa] mix %d: dest_splitter %u (dest %d)\n", id, m->dest_splitter, m->dest);
    }
    memcpy(m->vol, p + 0x24, sizeof m->vol);
    if (!m->buf) m->buf = calloc(MIXBUF_MAX * r->sample_count, sizeof(float));
    LOG("[audren] mix %d used %u vol %.3f bufs %u dest %d:", id, m->used, m->volume, m->bufs, m->dest);
    for (int i = 0; i < MIXBUF_MAX * MIXBUF_MAX; i++)
        if (m->vol[i] != 0) LOG(" %d>%d=%.3f", i / MIXBUF_MAX, i % MIXBUF_MAX, m->vol[i]);
    LOG("\n");
}

// RequestUpdate: input is an UpdateDataHeader + sections; write a matching output.
static void request_update(Renderer *r, IpcReq *req, IpcResp *resp) {
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (!in || !out || in->size < 0x40 || !out->size) return;  // (AUD01-013: the 0x40-byte header is read below)
    const uint8_t *ip = (const uint8_t *)(uintptr_t)in->addr;
    uint8_t *op = (uint8_t *)(uintptr_t)out->addr;
    const uint32_t *h = (const uint32_t *)ip;
    uint32_t behavior_sz = h[1], pools_sz = h[2], voices_sz = h[3], chans_sz = h[4], effects_sz = h[5];
    uint32_t mixes_sz = h[6], sinks_sz = h[7], perf_sz = h[8];
    // AUD01-013: every section the header names (and its total, h[15]) has to lie inside the input buffer
    if (h[15] > in->size ||
        (uint64_t)0x40 + behavior_sz + pools_sz + voices_sz + chans_sz + effects_sz > in->size ||
        (uint64_t)mixes_sz + sinks_sz + perf_sz > h[15] ||
        (uint64_t)0x40 + behavior_sz + pools_sz + voices_sz + chans_sz + effects_sz > (uint64_t)h[15] - perf_sz - sinks_sz - mixes_sz) {
        static int bad;
        if (bad++ < 5) LOG("[audren] update: section sizes outside the %llu-byte input, ignored\n", (unsigned long long)in->size);
        return;
    }
    {
        static int dump_n = -1;
        static long count;
        if (dump_n < 0) dump_n = getenv("LARECOMP_AUDIO_DUMP") ? 1 : 0;
        count++;
        if (dump_n && (count == 300 || count == 2000 || count == 6000 || count == 12000)) {
            char path[64];
            snprintf(path, sizeof path, "build/audren_in_%ld.bin", count);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(ip, 1, in->size, f); fclose(f); }
            LOG("[audren] dumped %s (%llu bytes, rev %08x)\n", path, (unsigned long long)in->size, r->revision);
        }
    }
    // the voice record size: 0x188 (version 1, float biquad filters) when the section divides by it and not by 0x170
    // (or holds exactly one record per voice), else 0x170
    bool v1 = voices_sz % VOICE_V1_SIZE == 0 &&
              (voices_sz % VOICE_V0_SIZE != 0 || voices_sz == r->voices * VOICE_V1_SIZE);
    uint32_t vsize = v1 ? VOICE_V1_SIZE : VOICE_V0_SIZE;
    {
        static int logged;
        if (!logged++) LOG("[audren] voice records: 0x%x bytes (version %d), %u in the update\n", vsize, v1 ? 1 : 0,
                           voices_sz / vsize);
    }
    uint32_t npools = pools_sz / 0x20, nvoices = voices_sz / vsize, neffects = effects_sz / 0xC0;
    uint32_t nchans = chans_sz / 0x70, nsinks = sinks_sz / 0x140;
    if (nvoices > r->voices) nvoices = r->voices;
    if (nchans > r->voices) nchans = r->voices;
    memset(op, 0, out->size);
    uint32_t *oh = (uint32_t *)op;
    oh[0] = h[0];
    uint32_t o = 0x40;
    pthread_mutex_lock(&r->lock);
    // memory pools: acknowledge attach/detach requests
    const uint8_t *pin = ip + 0x40 + behavior_sz;
    oh[2] = npools * 0x10;
    for (uint32_t i = 0; i < npools && o + 0x10 <= out->size; i++, o += 0x10) {
        uint32_t st = *(const uint32_t *)(pin + i * 0x20 + 0x10);
        *(uint32_t *)(op + o) = st == 4 ? 5 : st == 2 ? 3 : st;
    }
    // voice channel resources
    const uint8_t *cin = pin + pools_sz;
    for (uint32_t i = 0; i < nchans; i++) {
        const uint8_t *c = cin + i * 0x70;
        uint32_t id;
        memcpy(&id, c, 4);
        if (id >= r->voices) continue;
        r->chres[id].used = c[0x64];
        if (c[0x64]) memcpy(r->chres[id].mix, c + 4, sizeof r->chres[id].mix);
    }
    // voices
    const uint8_t *vin = cin + chans_sz;
    oh[3] = r->voices * 0x10;
    for (uint32_t i = 0; i < r->voices; i++) r->voice[i].in_use = 0;
    for (uint32_t i = 0; i < nvoices && o + 0x10 <= out->size; i++, o += 0x10) {
        const uint8_t *v = vin + i * vsize;
        if (v[9]) update_voice(r, &r->voice[i], v, op + o, v1);
    }
    // effects (not processed): report them as enabled/disabled per request
    // MP4-04F: from REV9 the out status is version 2: 0x10 + a 0x80 result state per effect (0x90). Metroid Prime 4's
    // nn::audio::EffectManager::UpdateEffectOutStatus consumes 0x90 each and RequestUpdateAudioRenderer aborts with
    // 2153-0041 (InvalidUpdateInfo) when the header's size disagrees - the 0x10 of older games stopped it at boot.
    const uint32_t rev = (r->revision >> 24) - '0', eo = rev >= 9 ? 0x90 : 0x10;
    {
        static int logged;
        if (!logged++) LOG("[audren] revision REV%u: effect out status 0x%x each\n", rev, eo);
    }
    const uint8_t *ein = vin + voices_sz;
    oh[5] = neffects * eo;
    for (uint32_t i = 0; i < neffects && o + eo <= out->size; i++, o += eo) {
        const uint8_t *e = ein + i * 0xC0;
        op[o] = e[2] ? 3 : 4;  // EffectState Enabled / Disabled
        if (i < r->effects) effect_update(&r->fx[i], e);
        static uint32_t seen_types;
        if (e[0] && e[0] < 32 && !(seen_types & (1u << e[0]))) {
            seen_types |= 1u << e[0];
            LOG("[audren] effect type %u used%s: slot %u mix %d enabled %u\n", e[0], e[0] == 4 || e[0] == 2 || e[0] == 6 ? "" : e[0] == 3 || e[0] == 5 ? " (dry path only)" : " (not implemented)", i,
                *(const int32_t *)(e + 4), e[2]);
        }
        if (e[0] && getenv("LARECOMP_AUDIO_LOG")) {
            static uint8_t last[16][0xC0];
            if (i < 16 && memcmp(last[i], e, 0xC0)) {
                memcpy(last[i], e, 0xC0);
                LOG("[audren] f%llu effect %u:", (unsigned long long)r->elapsed_frames, i);
                for (int k = 0; k < 0x70; k += 4) LOG(" %08x", *(const uint32_t *)(e + k));
                LOG("\n");
            }
        }
    }
    const uint8_t *spin = ein + effects_sz;  // (the splitter section, when there is one, up to the mixes)
    // mixes: the section ends right before the sinks
    const uint8_t *sin = ip + h[15] - perf_sz - sinks_sz;
    const uint8_t *min = sin - mixes_sz;
    if (r->splitters && min > spin) update_splitters(r, spin, min);
    if ((r->revision >> 24) - '0' >= 7 && mixes_sz >= 0x20 && *(const uint32_t *)min == 0xCAFEBABE) {
        uint32_t n = *(const uint32_t *)(min + 4);
        if (n > (mixes_sz - 0x20) / 0x930) n = (mixes_sz - 0x20) / 0x930;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *m = min + 0x20 + i * 0x930;
            int32_t id;
            memcpy(&id, m + 16, 4);
            update_mix(r, m, id);
        }
    } else {
        for (uint32_t i = 0; i < mixes_sz / 0x930; i++) update_mix(r, min + i * 0x930, i);
    }
    // sinks
    oh[7] = nsinks * 0x20;
    for (uint32_t i = 0; i < nsinks && o + 0x20 <= out->size; i++, o += 0x20) {
        const uint8_t *s = sin + i * 0x140;
        if (s[0] == 1) {  // device sink
            r->sink_used = s[1];
            uint32_t n;
            memcpy(&n, s + 0x20 + 0x100, 4);
            r->sink_inputs = n > 6 ? 6 : n;
            memcpy(r->sink_input, s + 0x124, 6);
            if (aq < 0) aq_init();
            if (aq > 0) {  // (AUDIO-QA-01: the game's own downmix request - DeviceParameter 0x12b enabled, 0x12c float[4])
                static uint8_t last[0x15];
                static int n;
                if (memcmp(last, s + 0x12b, sizeof last) && n < 16 && ++n) {
                    float k[4];
                    memcpy(last, s + 0x12b, sizeof last);
                    memcpy(k, s + 0x12c, sizeof k);
                    LOG("[audqa] sink downmix enabled %u coefficients %.4f %.4f %.4f %.4f\n", s[0x12b], k[0], k[1], k[2], k[3]);
                }
            }
            static int slog;
            if (s[1] && !slog++)
                LOG("[audren] device sink: %u inputs, final mix buffers %u %u %u %u %u %u\n", n, s[0x124], s[0x125], s[0x126],
                    s[0x127], s[0x128], s[0x129]);
        }
    }
    uint64_t elapsed = r->elapsed_frames;
    pthread_mutex_unlock(&r->lock);
    oh[8] = perf_sz || rev >= 9 ? 0x10 : 0;  // (MP4-04F: newer clients always consume 0x10 here)
    o += oh[8];
    oh[1] = 0xB0;  // behavior / error info
    o += 0xB0;
    oh[10] = 0x10;  // render info: elapsed frame count
    if (o + 0x10 <= out->size) *(uint64_t *)(op + o) = elapsed;
    o += 0x10;
    oh[15] = o;
    (void)resp;
}

static void renderer_open_output(Renderer *r) {
    if (getenv("LARECOMP_AUDIO_WAV")) {
        r->wav = fopen(getenv("LARECOMP_AUDIO_WAV"), "wb");
        if (r->wav) wav_header(r->wav, 0);
    }
    if (getenv("LARECOMP_NO_AUDIO") && strcmp(getenv("LARECOMP_NO_AUDIO"), "0")) return;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { LOG("[audren] SDL audio init failed: %s\n", SDL_GetError()); return; }
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, (int)r->sample_rate};
    r->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!r->stream) { LOG("[audren] SDL audio open failed: %s\n", SDL_GetError()); return; }
    if (getenv("LARECOMP_AUDIO_GAIN")) SDL_SetAudioStreamGain(r->stream, (float)atof(getenv("LARECOMP_AUDIO_GAIN")));
    SDL_ResumeAudioStreamDevice(r->stream);
}

static void audio_renderer(Service *s, IpcReq *req, IpcResp *resp) {
    Renderer *r = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = r->sample_rate; resp_size(resp, 4); break;
    case 1: OUT(uint32_t, 0) = r->sample_count; resp_size(resp, 4); break;
    case 2: OUT(uint32_t, 0) = r->mix_buffers; resp_size(resp, 4); break;
    case 3: OUT(uint32_t, 0) = r->state; resp_size(resp, 4); break;
    case 4: case 10: request_update(r, req, resp); break;
    case 5: r->state = 0; break;
    case 6: r->state = 1; break;
    case 7: resp->copy_handles[resp->ncopy++] = r->event_r; break;
    case 8: break;
    case 9: OUT(uint32_t, 0) = 100; resp_size(resp, 4); break;
    default: LOG("[audren] IAudioRenderer cmd %u (ok)\n", req->cmd);
    }
}

static uint32_t new_event_handle(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

static void audio_device(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 6: {  // ListAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "AudioTvOutput");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 3: case 10: {  // GetActiveAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "AudioTvOutput", b->size);
        break;
    }
    case 4: case 11: case 12: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 5: OUT(uint32_t, 0) = 2; resp_size(resp, 4); break;  // GetActiveChannelCount
    case 8: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: break;
    }
}

typedef struct AudioOut AudioOut;
static void audio_track(Renderer *r, AudioOut *a);

SERVICE("audren:u", audren_u) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // OpenAudioRenderer(params, work size, aruid, pid, transfer mem, process)
        Renderer *r = calloc(1, sizeof *r);
        const uint32_t *p = (const uint32_t *)req->data;
        r->sample_rate = p[0]; r->sample_count = p[1]; r->mix_buffers = p[2]; r->submixes = p[3];
        r->voices = p[4]; r->sinks = p[5]; r->effects = p[6]; r->perf_frames = p[7];
        r->splitters = p[9];
        r->revision = p[12];
        r->state = 1;
        if (r->voices > 1024) r->voices = 1024;
        // AUD01-013: parameters the rest of the renderer divides by or sizes buffers with
        if (r->sample_rate < 8000 || r->sample_rate > 192000) r->sample_rate = 48000;
        if (r->sample_count == 0 || r->sample_count > 4096) r->sample_count = 240;
        if (r->submixes > 255) r->submixes = 255;
        if (r->effects > 256) r->effects = 256;
        if (r->splitters > 1024) r->splitters = 1024;
        r->nmix = r->submixes + 1;
        pthread_mutex_init(&r->lock, NULL);
        r->voice = calloc(r->voices, sizeof(Voice));
        r->chres = calloc(r->voices, sizeof(ChanRes));
        r->chst = calloc(r->voices, sizeof(ChanState));
        r->mix = calloc(r->nmix, sizeof(Mix));
        r->fx = calloc(r->effects ? r->effects : 1, sizeof(Effect));
        renderer_open_output(r);
        r->event = kernel_create_event_pair(&r->event_w, &r->event_r);
        pthread_create(&r->thread, NULL, renderer_tick, r);
        audio_track(r, NULL);
        LOG("[audren] renderer %u Hz, %u samples/frame, %u voices, %u mixes, %u mix buffers, %u splitters, %u effects\n",
            r->sample_rate, r->sample_count, r->voices, r->nmix, r->mix_buffers, r->splitters, r->effects);
        ipc_return_object(resp, service_new("IAudioRenderer", audio_renderer, r));
        break;
    }
    case 1: OUT(uint64_t, 0) = 0x1000000; resp_size(resp, 8); break;  // GetWorkBufferSize: 16 MB
    case 2: case 4: ipc_return_object(resp, service_new("IAudioDevice", audio_device, NULL)); break;
    default: LOG("[audren] cmd %u (ok)\n", req->cmd);
    }
}

// ------------------------------------------------------------------ audout (buffers released in real time)
typedef struct AudioOut {
    uint32_t rate, channels, state;
    uint64_t tags[64], sizes[64], datas[64];
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    int queued, released_n;
    uint64_t released[64];
    uint32_t ev_r, ev_w;
    KEvent *event;
    uint64_t played, loops;
    pthread_mutex_t lock;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
} AudioOut;

// Every renderer / audio out of this boot: a reboot stops their threads (they read guest memory and signal this
// boot's kernel events) and closes their output streams.
static Renderer *g_rens[8];
static AudioOut *g_outs[8];
static pthread_mutex_t g_track_lock = PTHREAD_MUTEX_INITIALIZER;
static void audio_track(Renderer *r, AudioOut *a) {
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) {
        if (r && !g_rens[i]) { g_rens[i] = r; r = NULL; }
        if (a && !g_outs[i]) { g_outs[i] = a; a = NULL; }
    }
    pthread_mutex_unlock(&g_track_lock);
}

static void audout_free(AudioOut *a) {
    a->quit = true;
    pthread_join(a->thread, NULL);
    if (a->stream) SDL_DestroyAudioStream(a->stream);
    if (a->wav) fclose(a->wav);
    free(a);
}

// The game closes its IAudioOut after every movie (the title's attract loop opens one per showing): stop the
// thread and the output stream then, or each showing leaves both running and fills g_outs.
static void audout_close(Service *s) {
    AudioOut *a = s->state;
    bool mine = false;
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) if (g_outs[i] == a) { g_outs[i] = NULL; mine = true; }
    pthread_mutex_unlock(&g_track_lock);
    if (!mine) return;  // (a reboot already closed it)
    s->state = NULL;
    audout_free(a);
    LOG("[audout] closed\n");
}

RT_ON_RESET(audio_reset) {
    int n = 0;
    for (int i = 0; i < 8; i++) {
        Renderer *r = g_rens[i];
        if (r) {
            r->quit = true;
            pthread_join(r->thread, NULL);
            if (r->stream) SDL_DestroyAudioStream(r->stream);
            if (r->wav) { wav_header(r->wav, r->wav_bytes); fclose(r->wav); }
            for (uint32_t m = 0; m < r->nmix; m++) free(r->mix[m].buf);
            for (uint32_t e = 0; r->fx && e < (r->effects ? r->effects : 1); e++) {  // AUD01-013: reverb delay lines
                Reverb *rv = &r->fx[e].rv;
                for (int k = 0; k < 4; k++) free(rv->fdn[k].buf), free(rv->decay[k].dl.buf);
                free(rv->pre.buf), free(rv->fc.buf);
            }
            free(r->spl), free(r->spd);
            pthread_mutex_destroy(&r->lock);
            free(r->voice), free(r->chres), free(r->chst), free(r->mix), free(r->fx);
            free(r);
            g_rens[i] = NULL;
            n++;
        }
        if (g_outs[i]) { audout_free(g_outs[i]); g_outs[i] = NULL; n++; }
    }
    LOG("[audio] reboot: %d outputs closed\n", n);
}

// Buffers are copied into an SDL stream and released once the stream has drained below its target, so the
// stream plays the role of the hardware queue. Without a device, buffers are released in real time.
static void *audout_thread(void *arg) {
    AudioOut *a = arg;
    uint32_t ch = a->channels ? a->channels : 2;
    int target = 0;
    if (a->stream) {
        SDL_AudioSpec dev;
        int dev_frames = 0;
        if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream), &dev, &dev_frames) || dev_frames <= 0)
            dev_frames = 1024;
        target = 2 * dev_frames * 2 * (int)ch;  // bytes of s16 at the source rate (close enough at 48 kHz)
    }
    while (!a->quit) {
        a->loops++;
        pthread_mutex_lock(&a->lock);
        uint64_t size = 0, tag = 0, data = 0;
        if (a->state == 0 && a->queued) { size = a->sizes[0]; tag = a->tags[0]; data = a->datas[0]; }
        pthread_mutex_unlock(&a->lock);
        if (!size) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); continue; }
        uint64_t frames = size / (2 * ch);
        if (a->stream) {
            apply_gain(a->stream);
            if (data) SDL_PutAudioStreamData(a->stream, (const void *)(uintptr_t)data, (int)size);
            // a device that stops pulling (seen with PulseAudio) must not hold the buffer forever: the game's audio
            // thread waits for the release and everything else waits for it. Past a few buffers' time, let go.
            uint64_t limit = SDL_GetTicksNS() + 4 * frames * 1000000000ull / (a->rate ? a->rate : 48000) + 100000000ull;
            while (SDL_GetAudioStreamQueued(a->stream) > target && !a->quit) {
                if (SDL_GetTicksNS() > limit) {
                    static int warned;
                    if (warned++ < 5) LOG("[audout] device stalled (%d bytes queued): released anyway\n", SDL_GetAudioStreamQueued(a->stream));
                    SDL_ClearAudioStream(a->stream);
                    break;
                }
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
        } else {
            uint64_t ns = frames * 1000000000ull / (a->rate ? a->rate : 48000);
            struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
            nanosleep(&ts, NULL);
        }
        if (a->wav && data) { fwrite((const void *)(uintptr_t)data, 1, size, a->wav); a->wav_bytes += (uint32_t)size; }
        pthread_mutex_lock(&a->lock);
        if (a->queued && a->tags[0] == tag) {
            if (a->released_n < 64) a->released[a->released_n++] = a->tags[0];
            memmove(a->tags, a->tags + 1, (a->queued - 1) * 8);
            memmove(a->sizes, a->sizes + 1, (a->queued - 1) * 8);
            memmove(a->datas, a->datas + 1, (a->queued - 1) * 8);
            a->queued--;
            a->played += frames;
        }
        pthread_mutex_unlock(&a->lock);
        pthread_mutex_lock(&g_klock);
        kernel_signal(a->event);
        pthread_mutex_unlock(&g_klock);
    }
    return NULL;
}

// (LARECOMP_WAIT_DUMP, runtime/kernel.c) each audio out's queue
void audio_wait_dump(void) {
    for (int i = 0; i < 8; i++) {
        AudioOut *a = g_outs[i];
        if (!a) continue;
        LOG("[wait] audout %d: state %u queued %d released %d played %llu loops %llu stream %d event %d\n", i, a->state,
            a->queued, a->released_n, (unsigned long long)a->played, (unsigned long long)a->loops,
            a->stream ? SDL_GetAudioStreamQueued(a->stream) : -1, a->event ? a->event->signaled : -1);
    }
}

static void audio_out(Service *s, IpcReq *req, IpcResp *resp) {
    AudioOut *a = s->state;
    if (getenv("LARECOMP_AUDIO_LOG") && req->cmd != 3 && req->cmd != 7) {
        IpcBuf *ob = out_buf(req, 0);
        LOG("[audout] cmd %u out %llx/%llx\n", req->cmd, ob ? (unsigned long long)ob->addr : 0ull,
            ob ? (unsigned long long)ob->size : 0ull);
    }
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = a->state; resp_size(resp, 4); break;   // GetAudioOutState
    case 1: a->state = 0; break;                                      // Start
    case 2: a->state = 1; break;                                      // Stop
    case 3: case 7: {  // AppendAudioOutBuffer(tag) <- AudioOutBuffer {next, samples, capacity, size, offset}
        IpcBuf *b = in_buf(req, 0);
        uint64_t tag = IN(uint64_t, 0);
        uint64_t size = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[3] : 0;
        if (getenv("LARECOMP_AUDIO_LOG") && b)
            LOG("[audout] append tag %llx buf %llx size %llx: %llx %llx %llx %llx %llx\n", (unsigned long long)tag,
                (unsigned long long)b->addr, (unsigned long long)b->size, ((unsigned long long *)(uintptr_t)b->addr)[0],
                ((unsigned long long *)(uintptr_t)b->addr)[1], ((unsigned long long *)(uintptr_t)b->addr)[2],
                ((unsigned long long *)(uintptr_t)b->addr)[3], ((unsigned long long *)(uintptr_t)b->addr)[4]);
        pthread_mutex_lock(&a->lock);
        // AudioOutBuffer {next, samples, capacity, size, offset}
        uint64_t data = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[1] + ((uint64_t *)(uintptr_t)b->addr)[4] : 0;
        if (a->queued < 64) {
            a->tags[a->queued] = tag;
            a->sizes[a->queued] = size ? size : 4096;
            a->datas[a->queued] = size ? data : 0;
            a->queued++;
        }
        pthread_mutex_unlock(&a->lock);
        break;
    }
    case 4: resp->copy_handles[resp->ncopy++] = a->ev_r; break;  // RegisterBufferEvent
    case 5: case 8: {  // GetReleasedAudioOutBuffers -> tags
        IpcBuf *b = out_buf(req, 0);
        pthread_mutex_lock(&a->lock);
        int n = a->released_n;
        int max = b ? (int)(b->size / 8) : 0;
        if (n > max) n = max;
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, b->size);  // SDK reads entry 0 even when n == 0
        for (int i = 0; i < n; i++) ((uint64_t *)(uintptr_t)b->addr)[i] = a->released[i];
        if (getenv("LARECOMP_AUDIO_LOG") && n) LOG("[audout] released %d (first %llx)\n", n, (unsigned long long)a->released[0]);
        memmove(a->released, a->released + n, (a->released_n - n) * 8);
        a->released_n -= n;
        pthread_mutex_unlock(&a->lock);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 6: {  // ContainsAudioOutBuffer(tag) -> bool (still queued)
        uint64_t tag = IN(uint64_t, 0);
        bool in = false;
        pthread_mutex_lock(&a->lock);
        for (int i = 0; i < a->queued; i++) in |= a->tags[i] == tag;
        pthread_mutex_unlock(&a->lock);
        OUT(uint8_t, 0) = in;
        resp_size(resp, 1);
        break;
    }
    case 9: OUT(uint32_t, 0) = (uint32_t)a->queued; resp_size(resp, 4); break;
    case 10: OUT(uint64_t, 0) = a->played; resp_size(resp, 8); break;
    case 11: {  // FlushAudioOutBuffers -> bool: every queued buffer is released now (the game waits for the event)
        pthread_mutex_lock(&a->lock);
        int n = a->queued;
        for (int i = 0; i < n; i++) if (a->released_n < 64) a->released[a->released_n++] = a->tags[i];
        a->queued = 0;
        pthread_mutex_unlock(&a->lock);
        if (n) {
            pthread_mutex_lock(&g_klock);
            kernel_signal(a->event);
            pthread_mutex_unlock(&g_klock);
        }
        OUT(uint8_t, 0) = n > 0;
        resp_size(resp, 1);
        break;
    }
    case 12: break;
    case 13: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: LOG("[audout] IAudioOut cmd %u (ok)\n", req->cmd);
    }
}

SERVICE("audout:u", audout_u) {
    (void)s;
    switch (req->cmd) {
    case 0: case 2: {  // ListAudioOuts
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "DeviceOut");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 1: case 3: {  // OpenAudioOut(rate, channels, aruid, name) -> rate, channels, format, state + IAudioOut
        AudioOut *a = calloc(1, sizeof *a);
        a->rate = IN(uint32_t, 0) ? IN(uint32_t, 0) : 48000;
        a->channels = IN(uint16_t, 4) ? IN(uint16_t, 4) : 2;
        if (a->channels != 1 && a->channels != 2 && a->channels != 6) a->channels = 2;
        a->state = 1;
        pthread_mutex_init(&a->lock, NULL);
        a->event = kernel_create_event_pair(&a->ev_w, &a->ev_r);
        if (getenv("LARECOMP_AUDOUT_WAV")) a->wav = fopen(getenv("LARECOMP_AUDOUT_WAV"), "wb");
        if (!(getenv("LARECOMP_NO_AUDIO") && strcmp(getenv("LARECOMP_NO_AUDIO"), "0")) && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            SDL_AudioSpec spec = {SDL_AUDIO_S16, (int)a->channels, (int)a->rate};
            a->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
            if (a->stream) {
                if (getenv("LARECOMP_AUDIO_GAIN")) SDL_SetAudioStreamGain(a->stream, (float)atof(getenv("LARECOMP_AUDIO_GAIN")));
                SDL_ResumeAudioStreamDevice(a->stream);
            }
        }
        pthread_create(&a->thread, NULL, audout_thread, a);
        audio_track(NULL, a);
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "DeviceOut", b->size);
        OUT(uint32_t, 0) = a->rate;
        OUT(uint32_t, 4) = a->channels;
        OUT(uint32_t, 8) = 2;  // PCM16
        OUT(uint32_t, 12) = 1; // stopped
        resp_size(resp, 16);
        Service *svc = service_new("IAudioOut", audio_out, a);
        svc->on_close = audout_close;
        ipc_return_object(resp, svc);
        LOG("[audout] opened %u Hz, %u ch\n", a->rate, a->channels);
        break;
    }
    default: LOG("[audout] cmd %u (ok)\n", req->cmd);
    }
}
