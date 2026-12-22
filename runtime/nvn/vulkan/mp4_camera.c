// PERF2-09b: MP4's camera motion between frames, from its scene draws' camera-relative matrices (mp4_camera.h).
#include "mp4_camera.h"
#include "mp4_upscale.h"
#include "../../hle.h"
#include "../../rt.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int mp4_mv_mode(void) {
    static int env_mode = -1, last_logged = -1;
    if (env_mode < 0) {
        const char *a = getenv("MP4_MV"), *b = getenv("MP4_MV_DEBUG");
        env_mode = b && *b && strcmp(b, "0") ? 2 : a && *a && strcmp(a, "0") ? 1 : 0;
    }
    Mp4UpscaleKind k = mp4_upscale_requested();
    int mode = env_mode;
    if (!mode && (k == MP4_UPSCALE_DLAA || k == MP4_UPSCALE_FSR2 || k == MP4_UPSCALE_FSR31)) mode = 1;  // (09d / 10a / 10b: DLAA and FSR need them)
    if (mode && k == MP4_UPSCALE_NATIVE) {
        if (last_logged != -2) {
            LOG("[mp4-mv] MP4_MV / MP4_MV_DEBUG need MP4_UPSCALE (a provider, e.g. passthrough): motion vectors off\n");
            last_logged = -2;
        }
        return 0;
    }
    if (mode && mode != last_logged) {
        LOG("[mp4-mv] camera motion vectors on%s\n", mode == 2 ? ", with the debug overlay" : "");
        last_logged = mode;
    }
    return mode;
}

// ================================================================== one frame's draws
#define CAM_MAX_OBJ 1024
#define CAM_MAX_PR 8
#define CAM_HASH 4096  // (repeat numbering: a power of two, over CAM_MAX_OBJ)

typedef struct {
    uint64_t key;
    float m[16];  // (vertex constant buffer 3: its translation column m + 12 places it; PERF2-09e: all of it, for movers)
    const void *tgt;
    Mp4CamMesh mesh;  // (PERF2-09e: its box)
    bool has_mesh;
    float zn, zf;
} CamObj;
typedef struct { float m[16]; const void *tgt; uint32_t n; } CamPR;
typedef struct {
    uint64_t frame;
    const void *scene;  // (set at its tone-map: the image its solve used)
    int nobj, npr;
    bool overflow;
    CamObj obj[CAM_MAX_OBJ];
    CamPR pr[CAM_MAX_PR];
} CamFrame;

static CamFrame frames[2];
static CamFrame *cur = &frames[0], *last = &frames[1];
static bool started;
static uint64_t hkey[CAM_HASH];
static uint32_t hcount[CAM_HASH];

static uint64_t mix64(uint64_t x) {
    x ^= x >> 33, x *= 0xff51afd7ed558ccdull, x ^= x >> 33, x *= 0xc4ceb9fe1a85ec53ull, x ^= x >> 33;
    return x;
}

// The n-th draw with this key this frame (0, 1, ...): instanced repeats of one mesh get keys of their own
static uint32_t repeat_no(uint64_t key) {
    if (!key) key = 1;
    for (uint32_t i = (uint32_t)mix64(key) & (CAM_HASH - 1), k = 0; k < CAM_HASH; i = (i + 1) & (CAM_HASH - 1), k++) {
        if (hkey[i] == key) return hcount[i]++;
        if (!hkey[i]) { hkey[i] = key, hcount[i] = 1; return 0; }
    }
    return 0xFFFFFFFFu;  // (full: never with CAM_MAX_OBJ draws)
}

static void begin_frame(uint64_t frame) {
    CamFrame *t = last;
    last = cur, cur = t;
    cur->frame = frame, cur->scene = NULL, cur->nobj = cur->npr = 0, cur->overflow = false;
    memset(hkey, 0, sizeof hkey);
    started = true;
}

RT_ON_RESET(mp4cam_reboot_reset) {
    memset(frames, 0, sizeof frames);
    cur = &frames[0], last = &frames[1];
    started = false;
    memset(hkey, 0, sizeof hkey);
    memset(hcount, 0, sizeof hcount);
}

void mp4cam_draw(uint64_t frame, const void *target, const float *m, uint64_t key, const Mp4CamMesh *mesh, float zn, float zf) {
    if (!started || cur->frame != frame) begin_frame(frame);
    for (int i = 0; i < 16; i++) if (!isfinite(m[i])) return;
    if (fabsf(m[12]) < 1e-6f && fabsf(m[13]) < 1e-6f && fabsf(m[15]) < 1e-6f && fabsf(m[14]) > 1e-6f) {
        // camera-origin: PR (counted: the most common one into the scene image is the camera's)
        for (int i = 0; i < cur->npr; i++) {
            CamPR *p = &cur->pr[i];
            if (p->tgt != target) continue;
            bool same = true;
            for (int j = 0; j < 16 && same; j++) same = fabsf(p->m[j] - m[j]) <= 1e-5f * (1.0f + fabsf(m[j]));
            if (same) { p->n++; return; }
        }
        if (cur->npr < CAM_MAX_PR) {
            CamPR *p = &cur->pr[cur->npr++];
            memcpy(p->m, m, sizeof p->m), p->tgt = target, p->n = 1;
        }
        return;
    }
    if (m[15] <= 1e-3f) return;  // (behind the eye, or not a perspective object)
    if (cur->nobj >= CAM_MAX_OBJ) { cur->overflow = true; return; }
    CamObj *o = &cur->obj[cur->nobj++];
    o->key = mix64(key ^ mix64((uint64_t)repeat_no(key) + 0x9e3779b97f4a7c15ull));
    memcpy(o->m, m, sizeof o->m);
    o->tgt = target;
    o->has_mesh = mesh != NULL;
    if (mesh) o->mesh = *mesh;
    o->zn = zn, o->zf = zf;
}

// ================================================================== the solve
static bool inv4d(const double *m, double *o) {  // (a 4x4 inverse, Gauss-Jordan with pivoting; column-major in and out)
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) a[r][c] = m[c * 4 + r], a[r][c + 4] = r == c;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return false;
        if (p != c) for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[p][k], a[p][k] = t; }
        double s = 1.0 / a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] *= s;
        for (int r = 0; r < 4; r++) {
            if (r == c || a[r][c] == 0) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[c * 4 + r] = a[r][c + 4];
    return true;
}

static void mulv(const double *m, const float *v, double *o) {  // o = m x v (column-major)
    for (int i = 0; i < 4; i++) o[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2] + m[12 + i] * v[3];
}

// The frame's camera PR: the most common camera-origin matrix drawn into its scene image
static const CamPR *frame_pr(const CamFrame *f) {
    const CamPR *best = NULL;
    for (int i = 0; i < f->npr; i++)
        if (f->pr[i].tgt == f->scene && (!best || f->pr[i].n > best->n)) best = &f->pr[i];
    return best;
}

static int cmp_obj(const void *a, const void *b) {
    uint64_t x = ((const CamObj *)a)->key, y = ((const CamObj *)b)->key;
    return x < y ? -1 : x > y;
}
static int cmp_f(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

// ================================================================== PERF2-09e: movers
static bool movers_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MP4_MV_MOVERS");
        on = !(e && !strcmp(e, "0"));
        LOG("[mp4-mv] movers (per-object motion: arm cannon, enemies, doors) %s\n", on ? "on" : "off (MP4_MV_MOVERS=0)");
    }
    return on;
}

// Object-space boxes of the meshes movers draw, kept per mesh (the same vertices, format and index range)
#define BOX_HASH 4096
typedef struct { uint64_t key; float lo[3], hi[3]; uint8_t state; } Box;  // (state 1: a box, 2: none can be made)
static Box boxes[BOX_HASH];
static int nboxes;

static uint64_t mesh_key(const Mp4CamMesh *m) {
    const uint64_t k[9] = {m->vaddr, m->vsize, m->iaddr, (uint64_t)m->stride << 32 | m->off, (uint64_t)m->fmt << 32 | m->itype,
                           (uint64_t)m->count << 32 | m->first, (uint64_t)(uint32_t)m->base, m->indexed, 0x6d6f766572ull};
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 9; i++) h = mix64(h ^ k[i]);
    return h ? h : 1;
}

static float half_f(uint16_t h) {
    uint32_t sgn = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1F, f = h & 0x3FF, u;
    if (e == 0) {  // (zero / subnormal)
        float v = (float)f * (1.0f / 16777216.0f);
        return sgn ? -v : v;
    }
    u = e == 31 ? sgn | 0x7F800000u | (f << 13) : sgn | ((e + 112) << 23) | (f << 13);
    float r;
    memcpy(&r, &u, 4);
    return r;
}

// Vertex v's position (attribute 0): float or half x, y, z. False when outside the buffer or not a float position.
static bool vertex_pos(const Mp4CamMesh *m, uint64_t v, float o[3]) {
    uint32_t size = m->fmt == 0x22 ? 12 : m->fmt == 0x2E ? 16 : m->fmt == 0x1D ? 6 : m->fmt == 0x29 ? 8 : 0;
    if (!size) return false;
    uint64_t at = v * m->stride + m->off;
    if (at + size > m->vsize) return false;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(m->vaddr + at);
    if (size >= 12) memcpy(o, p, 12);
    else for (int i = 0; i < 3; i++) { uint16_t h; memcpy(&h, p + 2 * i, 2); o[i] = half_f(h); }
    return isfinite(o[0]) && isfinite(o[1]) && isfinite(o[2]);
}

static const Box *mesh_box(const Mp4CamMesh *m) {
    uint64_t key = mesh_key(m);
    uint32_t i = (uint32_t)key & (BOX_HASH - 1);
    for (int k = 0; k < BOX_HASH; k++, i = (i + 1) & (BOX_HASH - 1)) {
        if (boxes[i].key == key) return boxes[i].state == 1 ? &boxes[i] : NULL;
        if (!boxes[i].key) break;
    }
    if (nboxes >= BOX_HASH * 3 / 4) { memset(boxes, 0, sizeof boxes); nboxes = 0; i = (uint32_t)key & (BOX_HASH - 1); }
    while (boxes[i].key) i = (i + 1) & (BOX_HASH - 1);
    Box *b = &boxes[i];
    b->key = key, b->state = 2, nboxes++;
    if (!m->vaddr || !m->stride || !m->count || m->count > (1u << 20) || (m->indexed && (!m->iaddr || m->itype > 2))) return NULL;
    float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, p[3];
    uint32_t used = 0, isz = m->indexed ? 1u << m->itype : 0;
    for (uint32_t k = 0; k < m->count; k++) {
        int64_t v;
        if (m->indexed) {
            const uint8_t *ix = (const uint8_t *)(uintptr_t)(m->iaddr + (uint64_t)k * isz);
            uint32_t x = isz == 1 ? ix[0] : 0;
            if (isz == 2) { uint16_t t; memcpy(&t, ix, 2); x = t; }
            if (isz == 4) memcpy(&x, ix, 4);
            if ((isz == 2 && x == 0xFFFF) || (isz == 4 && x == 0xFFFFFFFFu)) continue;  // (primitive restart)
            v = (int64_t)x + m->base;
        } else v = (int64_t)m->first + k;
        if (v < 0 || !vertex_pos(m, (uint64_t)v, p)) continue;
        for (int a = 0; a < 3; a++) lo[a] = p[a] < lo[a] ? p[a] : lo[a], hi[a] = p[a] > hi[a] ? p[a] : hi[a];
        used++;
    }
    if (used < 3) return NULL;
    memcpy(b->lo, lo, sizeof lo), memcpy(b->hi, hi, sizeof hi), b->state = 1;
    return b;
}

static void mat_mul(const double *a, const double *b, double *o) {  // o = a x b (column-major)
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
}

static struct {
    uint64_t frames, movers, kind[2], nobox, offscreen;
    struct { uint32_t fmt; uint64_t n; } nobox_fmt[8];
    uint64_t fb_movers[2], fb_hit[2], fb_pixels[2];  // (read back from the motion vector pass)
} mv_tot;

void mp4cam_mover_pixels(const uint8_t *kind, const uint32_t *pixels, int n) {
    for (int i = 0; i < n; i++) {
        int k = kind[i] ? 1 : 0;
        mv_tot.fb_movers[k]++, mv_tot.fb_hit[k] += pixels[i] > 0, mv_tot.fb_pixels[k] += pixels[i];
    }
}

static void nobox(uint32_t fmt) {
    mv_tot.nobox++;
    for (int i = 0; i < 8; i++) {
        if (mv_tot.nobox_fmt[i].n && mv_tot.nobox_fmt[i].fmt == fmt) { mv_tot.nobox_fmt[i].n++; return; }
        if (!mv_tot.nobox_fmt[i].n) { mv_tot.nobox_fmt[i].fmt = fmt, mv_tot.nobox_fmt[i].n = 1; return; }
    }
}

// The draws found in both frames whose matrix now differs from what the camera's motion alone makes of last frame's
// (PRc x T(delta) x PRp^-1 x last) by more than a quarter pixel at a corner of their box. Largest on screen first.
#define MOVER_CAND 256
typedef struct { float area; Mp4Mover m; } Cand;
static int cmp_cand(const void *a, const void *b) {
    float x = ((const Cand *)a)->area, y = ((const Cand *)b)->area;
    return x > y ? -1 : x < y;
}

static void find_movers(const double *mc, const double *ic, const double *ip, const CamObj *sorted, int ns, const void *scene,
                        uint32_t w, uint32_t h, Mp4CamSolve *out) {
    static Cand cand[MOVER_CAND];
    double t[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, out->delta[0], out->delta[1], out->delta[2], 1}, kt[16], k[16];
    mat_mul(mc, t, kt);
    mat_mul(kt, ip, k);  // (last frame's clip -> this frame's clip, for what does not move)
    int n = 0;
    for (int i = 0; i < cur->nobj && n < MOVER_CAND; i++) {
        const CamObj *o = &cur->obj[i];
        if (o->tgt != scene || !o->has_mesh) continue;
        const CamObj *q = bsearch(o, sorted, (size_t)ns, sizeof sorted[0], cmp_obj);
        if (!q) continue;
        double dc[16], dp[16], pred[16];
        for (int j = 0; j < 16; j++) dc[j] = o->m[j], dp[j] = q->m[j];
        mat_mul(k, dp, pred);
        double diff = 0;  // (cheap first: the largest change of a column, against that column's length)
        for (int c = 0; c < 4; c++) {
            double len = 1e-6, e = 0;
            for (int r = 0; r < 4; r++) len += dc[c * 4 + r] * dc[c * 4 + r], e += (dc[c * 4 + r] - pred[c * 4 + r]) * (dc[c * 4 + r] - pred[c * 4 + r]);
            e = sqrt(e / len);
            diff = e > diff ? e : diff;
        }
        if (diff < 1e-4) continue;  // (moves with the camera: the camera's motion vectors are right for it)
        const Box *b = mesh_box(&o->mesh);
        if (!b) { nobox(o->mesh.fmt); continue; }
        double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30, px = 0;
        int front = 0;
        for (int c = 0; c < 8; c++) {
            float v[4] = {c & 1 ? b->hi[0] : b->lo[0], c & 2 ? b->hi[1] : b->lo[1], c & 4 ? b->hi[2] : b->lo[2], 1};
            double a[4], p[4];
            mulv(dc, v, a);
            mulv(pred, v, p);
            if (a[3] <= 1e-4) continue;
            front++;
            double ax = a[0] / a[3], ay = a[1] / a[3];
            x0 = ax < x0 ? ax : x0, x1 = ax > x1 ? ax : x1, y0 = ay < y0 ? ay : y0, y1 = ay > y1 ? ay : y1;
            if (p[3] > 1e-4) {
                double ex = fabs(ax - p[0] / p[3]) * w * 0.5, ey = fabs(ay - p[1] / p[3]) * h * 0.5;
                px = ex > px ? ex : px, px = ey > px ? ey : px;
            } else px = 1e9;
        }
        if (!front) continue;                       // (behind the eye)
        if (front < 8) x0 = y0 = -2, x1 = y1 = 2;  // (crosses the eye's plane: anywhere on screen)
        if (x1 < -1 || x0 > 1 || y1 < -1 || y0 > 1) { mv_tot.offscreen++; continue; }
        if (px < 0.25) continue;
        double inv[16];
        if (!inv4d(dc, inv)) continue;
        x0 = x0 < -1 ? -1 : x0, y0 = y0 < -1 ? -1 : y0, x1 = x1 > 1 ? 1 : x1, y1 = y1 > 1 ? 1 : y1;
        Cand *cd = &cand[n++];
        Mp4Mover *mv = &cd->m;
        cd->area = (float)((x1 - x0) * (y1 - y0));
        for (int j = 0; j < 16; j++) mv->inv_cur[j] = (float)inv[j], mv->prev[j] = q->m[j];
        double cw[4];
        mulv(ic, o->m + 12, cw);
        float kind = fabs(cw[3] - 1) > 0.02 ? 0.0f : 1.0f;  // (0: drawn with its own projection, the first-person group)
        for (int a = 0; a < 3; a++) {
            float e = b->hi[a] - b->lo[a], pad = 0.05f * e + 1e-3f;
            mv->lo[a] = b->lo[a] - pad, mv->hi[a] = b->hi[a] + pad;
        }
        mv->lo[3] = mv->hi[3] = 0;
        double pxw = 2.0 / (w ? w : 1), pxh = 2.0 / (h ? h : 1);  // (two pixels of slack around the rectangle)
        mv->rect[0] = (float)(x0 - pxw), mv->rect[1] = (float)(y0 - pxh), mv->rect[2] = (float)(x1 + pxw), mv->rect[3] = (float)(y1 + pxh);
        mv->zr[0] = o->zn, mv->zr[1] = o->zf, mv->zr[2] = kind, mv->zr[3] = 0;
    }
    qsort(cand, (size_t)n, sizeof cand[0], cmp_cand);
    if (n > MP4CAM_MAX_MOVERS) n = MP4CAM_MAX_MOVERS;
    for (int i = 0; i < n; i++) out->movers[i] = cand[i].m;
    out->nmovers = n;
    mv_tot.frames++, mv_tot.movers += (uint64_t)n;
    for (int i = 0; i < n; i++) mv_tot.kind[out->movers[i].zr[2] > 0.5f]++;
    if (mv_tot.frames <= 3 || mv_tot.frames % 1800 == 0)
        LOG("[mp4-mv] movers: %d this frame (%llu frames so far)\n", n, (unsigned long long)mv_tot.frames);
}

static struct { uint64_t calls, solved; } totals;
static struct { const char *why; uint64_t n; } fails[10];
static double sum_match, sum_inl;

// ---- PERF2-09c: each run of frames without camera motion, logged when it ends (30 good frames in a row), so the
// failures can be tied to what was on screen: its frames, its time since the first frame, the reasons, and what the
// solve had to work with (objects drawn into the scene now / last frame, found in both, of those with the camera's
// projection). Good frames inside a run (fewer than 30 in a row) are counted, not logged.
static struct { int obj_cur, obj_prev, keyed; } diag;  // (this frame's solve)
static struct {
    bool open;
    uint64_t first, last;
    double t0, t1;
    uint32_t frames, ok_inside, ok_tail;
    struct { const char *why; uint32_t n; } why[8];
    double obj_cur, obj_prev, keyed, matched, pr;
} run;
static uint64_t nruns, run_frames;
static double t_start = -1;

static double now_s(void) {
    struct timespec ts;
    if (!timespec_get(&ts, TIME_UTC)) return 0;
    double t = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
    if (t_start < 0) t_start = t;
    return t - t_start;
}

static void run_close(void) {
    if (!run.open) return;
    run.open = false;
    nruns++, run_frames += run.frames;
    if (nruns > 300 && nruns % 50) return;  // (a long session: every 50th after the first 300)
    char why[320] = "";
    size_t o = 0;
    for (int i = 0; i < 8 && run.why[i].why && o < sizeof why; i++)
        o += (size_t)snprintf(why + o, sizeof why - o, "%s%s %u", i ? ", " : "", run.why[i].why, run.why[i].n);
    double n = run.frames;
    LOG("[mp4-mv] run %llu without camera motion: frames %llu-%llu, %u failed (%u good inside), %.1f-%.1f s: %s; per failed frame: "
        "objects %.1f now / %.1f last, in both %.1f, with the camera projection %.1f, camera matrices %.1f\n",
        (unsigned long long)nruns, (unsigned long long)run.first, (unsigned long long)run.last, run.frames, run.ok_inside, run.t0, run.t1,
        why, run.obj_cur / n, run.obj_prev / n, run.keyed / n, run.matched / n, run.pr / n);
}

static void run_fail(uint64_t frame, const char *why, int matched) {
    double t = now_s();
    if (!run.open) {
        memset(&run, 0, sizeof run);
        run.open = true, run.first = frame, run.t0 = t;
    }
    run.last = frame, run.t1 = t, run.frames++;
    run.ok_inside += run.ok_tail, run.ok_tail = 0;
    for (int i = 0; i < 8; i++) {
        if (run.why[i].why == why) { run.why[i].n++; break; }
        if (!run.why[i].why) { run.why[i].why = why, run.why[i].n = 1; break; }
    }
    run.obj_cur += diag.obj_cur, run.obj_prev += diag.obj_prev, run.keyed += diag.keyed, run.matched += matched;
    run.pr += started && cur->frame == frame ? cur->npr : 0;
}

static void run_ok(void) {
    now_s();
    if (run.open && ++run.ok_tail >= 30) run_close();
}

static bool fail(Mp4CamSolve *out, const char *why, uint64_t frame) {
    run_fail(frame, why, out->matches);
    out->valid = false, out->reset = true, out->why = why;
    for (int i = 0; i < 10; i++) {
        if (fails[i].why == why) { fails[i].n++; break; }
        if (!fails[i].why) {
            fails[i].why = why, fails[i].n = 1;
            LOG("[mp4-mv] frame %llu: no camera motion: %s (first time; counted in the stats)\n", (unsigned long long)frame, why);
            break;
        }
    }
    return false;
}

// PERF2-10a: the camera's near and far planes and vertical field of view, from its projection x view rotation PR
// (column-major, no translation). A GL-style projection (MP4's depth mode is [-1, 1]): the w row is -(the view axis),
// the y row f x (the up axis), f = 1 / tan(fov_y / 2); the z row A x (the view axis) and B in the last column, with
// A = -(far + near) / (far - near), B = -2 far near / (far - near). (Its depth, (z / w + 1) / 2, is then exactly
// what a [0, 1] projection with the same planes gives: FSR 2 needs no flag for it.)
static struct { float zn, zf, fov; bool have; } lens;
static void note_lens(const double *m) {
    double lw = 0, ly = 0, zw = 0;
    for (int c = 0; c < 3; c++) lw += m[c * 4 + 3] * m[c * 4 + 3], ly += m[c * 4 + 1] * m[c * 4 + 1], zw += m[c * 4 + 2] * m[c * 4 + 3];
    if (lw <= 0 || ly <= 0 || fabs(m[15]) > 1e-6 * sqrt(lw)) return;  // (not a perspective projection)
    double s = 1 / sqrt(lw), f = sqrt(ly) * s, a = -zw / lw, b = m[14] * s;
    double zn = b / (a - 1), zf = b / (a + 1), fov = 2 * atan(1 / f);
    if (!(zn > 0 && zf > zn * 1.01 && fov > 0.05 && fov < 3.0)) {
        static int n;
        if (n++ < 3) LOG("[mp4-mv] camera projection not understood (near %.4g, far %.4g, fov %.3f): FSR 2 uses defaults\n", zn, zf, fov);
        return;
    }
    bool first = !lens.have;
    lens.zn = (float)zn, lens.zf = (float)zf, lens.fov = (float)fov, lens.have = true;
    if (first) LOG("[mp4-mv] camera: near %.4g, far %.6g, vertical field of view %.1f degrees\n", zn, zf, fov * 57.29578);
}

bool mp4cam_lens(float *zn, float *zf, float *fov_y) {
    if (!lens.have) return false;
    *zn = lens.zn, *zf = lens.zf, *fov_y = lens.fov;
    return true;
}

bool mp4cam_solve(uint64_t frame, const void *scene, uint32_t w, uint32_t h, Mp4CamSolve *out) {
    static CamObj sorted[CAM_MAX_OBJ];
    static float dx[CAM_MAX_OBJ], dy[CAM_MAX_OBJ], dz[CAM_MAX_OBJ], d3[CAM_MAX_OBJ][3];
    memset(out, 0, sizeof *out);
    memset(&diag, 0, sizeof diag);
    totals.calls++;
    if (totals.calls % 1800 == 0) mp4cam_log_totals("stats");
    if (!started || cur->frame != frame) return fail(out, "no scene draws seen this frame", frame);
    cur->scene = scene;
    const CamPR *pc = frame_pr(cur);
    if (!pc) return fail(out, "no camera matrix into the scene this frame", frame);
    double mc[16], ic[16];
    for (int i = 0; i < 16; i++) mc[i] = pc->m[i];
    if (!inv4d(mc, ic)) return fail(out, "the camera matrix has no inverse", frame);
    for (int i = 0; i < 16; i++) out->inv_cur[i] = (float)ic[i];
    note_lens(mc);
    memcpy(out->prev, pc->m, sizeof out->prev);  // (until the last frame's is known)
    if (last->frame + 1 != frame || !last->scene) return fail(out, "no last frame to compare with", frame);
    const CamPR *pp = frame_pr(last);
    if (!pp) return fail(out, "no camera matrix last frame", frame);
    double mp[16], ip[16];
    for (int i = 0; i < 16; i++) mp[i] = pp->m[i];
    if (!inv4d(mp, ip)) return fail(out, "the camera matrix has no inverse", frame);
    {   // a cut: the view axis (the w row) turned more than ~18 degrees in a frame
        double la = 0, lb = 0, dot = 0;
        for (int i = 0; i < 3; i++) la += mc[i * 4 + 3] * mc[i * 4 + 3], lb += mp[i * 4 + 3] * mp[i * 4 + 3], dot += mc[i * 4 + 3] * mp[i * 4 + 3];
        if (la <= 0 || lb <= 0 || dot / sqrt(la * lb) < 0.95) return fail(out, "camera cut (the view turned too far in a frame)", frame);
    }
    // the same draws last frame and now: their camera-relative positions
    int ns = 0;
    for (int i = 0; i < last->nobj; i++) if (last->obj[i].tgt == last->scene) sorted[ns++] = last->obj[i];
    diag.obj_prev = ns;
    qsort(sorted, (size_t)ns, sizeof sorted[0], cmp_obj);
    int n = 0;
    for (int i = 0; i < cur->nobj; i++) {
        const CamObj *o = &cur->obj[i];
        if (o->tgt != scene) continue;
        diag.obj_cur++;
        const CamObj *q = bsearch(o, sorted, (size_t)ns, sizeof sorted[0], cmp_obj);
        if (!q) continue;
        diag.keyed++;
        double a[4], b[4];
        mulv(ic, o->m + 12, a);
        mulv(ip, q->m + 12, b);
        if (fabs(a[3] - 1) > 0.02 || fabs(b[3] - 1) > 0.02) continue;  // (not drawn with the camera's projection: arm cannon)
        d3[n][0] = (float)(a[0] / a[3] - b[0] / b[3]), d3[n][1] = (float)(a[1] / a[3] - b[1] / b[3]), d3[n][2] = (float)(a[2] / a[3] - b[2] / b[3]);
        dx[n] = d3[n][0], dy[n] = d3[n][1], dz[n] = d3[n][2];
        n++;
    }
    out->matches = n;
    if (n < 3) return fail(out, "too few draws found in both frames", frame);
    qsort(dx, (size_t)n, sizeof dx[0], cmp_f), qsort(dy, (size_t)n, sizeof dy[0], cmp_f), qsort(dz, (size_t)n, sizeof dz[0], cmp_f);
    float med[3] = {dx[n / 2], dy[n / 2], dz[n / 2]};
    float mlen = sqrtf(med[0] * med[0] + med[1] * med[1] + med[2] * med[2]);
    float tol = 0.03f + 0.1f * mlen;  // (float rounding of positions ~100 units out, plus slow drift)
    double s[3] = {0, 0, 0};
    int k = 0;
    for (int i = 0; i < n; i++) {
        float ex = d3[i][0] - med[0], ey = d3[i][1] - med[1], ez = d3[i][2] - med[2];
        if (ex * ex + ey * ey + ez * ez > tol * tol) continue;
        s[0] += d3[i][0], s[1] += d3[i][1], s[2] += d3[i][2], k++;
    }
    out->inliers = k;
    if (k < 3 || k * 3 < n) return fail(out, "the draws disagree on the camera motion", frame);
    for (int i = 0; i < 3; i++) out->delta[i] = (float)(s[i] / k);
    float dl = sqrtf(out->delta[0] * out->delta[0] + out->delta[1] * out->delta[1] + out->delta[2] * out->delta[2]);
    if (dl > 10.0f) return fail(out, "camera cut (it moved more than 10 units in a frame)", frame);
    memcpy(out->prev, pp->m, sizeof out->prev);
    out->valid = true;
    if (movers_on()) find_movers(mc, ic, ip, sorted, ns, scene, w, h, out);
    totals.solved++;
    run_ok();
    sum_match += n, sum_inl += k;
    if (totals.solved <= 3 || totals.solved % 1800 == 0)
        LOG("[mp4-mv] frame %llu: camera delta %.4f %.4f %.4f from %d of %d draws (%d camera matrices, %d objects%s)\n",
            (unsigned long long)frame, out->delta[0], out->delta[1], out->delta[2], k, n, cur->npr, cur->nobj,
            cur->overflow ? ", more not kept" : "");
    return true;
}

void mp4cam_log_totals(const char *when) {
    if (!totals.calls) return;
    if (!strcmp(when, "at exit")) run_close();
    char why[320] = "";
    size_t o = 0;
    for (int i = 0; i < 10 && fails[i].why && o < sizeof why; i++)
        o += (size_t)snprintf(why + o, sizeof why - o, "%s%s %llu", i ? ", " : "", fails[i].why, (unsigned long long)fails[i].n);
    if (mv_tot.frames) {
        char nb[160] = "";
        size_t q = 0;
        for (int i = 0; i < 8 && mv_tot.nobox_fmt[i].n && q < sizeof nb; i++)
            q += (size_t)snprintf(nb + q, sizeof nb - q, "%s0x%02x %llu", i ? ", " : "", mv_tot.nobox_fmt[i].fmt, (unsigned long long)mv_tot.nobox_fmt[i].n);
        double fp = mv_tot.fb_movers[0] ? 100.0 * mv_tot.fb_hit[0] / mv_tot.fb_movers[0] : 0, mo = mv_tot.fb_movers[1] ? 100.0 * mv_tot.fb_hit[1] / mv_tot.fb_movers[1] : 0;
        LOG("[mp4-mv] movers %s: %.2f per frame (first-person %llu, moving %llu over %llu frames), without a box %llu%s%s%s, off screen %llu; "
            "on screen (read back): first-person %.0f%% of %llu with pixels (%.0f each), moving %.0f%% of %llu (%.0f each)\n",
            when, (double)mv_tot.movers / mv_tot.frames, (unsigned long long)mv_tot.kind[0], (unsigned long long)mv_tot.kind[1],
            (unsigned long long)mv_tot.frames, (unsigned long long)mv_tot.nobox, q ? " (formats " : "", nb, q ? ")" : "",
            (unsigned long long)mv_tot.offscreen, fp, (unsigned long long)mv_tot.fb_movers[0],
            mv_tot.fb_hit[0] ? (double)mv_tot.fb_pixels[0] / mv_tot.fb_hit[0] : 0.0, mo, (unsigned long long)mv_tot.fb_movers[1],
            mv_tot.fb_hit[1] ? (double)mv_tot.fb_pixels[1] / mv_tot.fb_hit[1] : 0.0);
    }
    LOG("[mp4-mv] %s: %llu frames, %llu with camera motion (%.1f draws matched, %.1f agreeing on average), %llu without%s%s%s; "
        "%llu runs without camera motion closed so far (%llu frames)\n",
        when, (unsigned long long)totals.calls, (unsigned long long)totals.solved, totals.solved ? sum_match / (double)totals.solved : 0.0,
        totals.solved ? sum_inl / (double)totals.solved : 0.0, (unsigned long long)(totals.calls - totals.solved), o ? " (" : "", why,
        o ? ")" : "", (unsigned long long)nruns, (unsigned long long)run_frames);
}
