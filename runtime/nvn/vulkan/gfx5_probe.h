// Included once by exec.c. Process totals, flushed by renderer_stats.
// No worker accesses the render index. No logging from workers or draws.
#include "../gfx5_live.h"
static bool g5_trace, g5_btex, g5_rekey;
static pthread_once_t g5_once = PTHREAD_ONCE_INIT;
static void g5_init(void) {
    g5_rekey = !ENV("LARECOMP_LIVE_SM_REKEY") || atoi(ENV("LARECOMP_LIVE_SM_REKEY")) == 1;
    g5_btex = !ENV("LARECOMP_SLOT_MASK_BTEX") || atoi(ENV("LARECOMP_SLOT_MASK_BTEX")) == 1;
    g5_trace = ENV("LARECOMP_GFX5_TRACE") && atoi(ENV("LARECOMP_GFX5_TRACE")) == 1;
}
static bool g5_active(void) {
    pthread_once(&g5_once, g5_init);
    return g5_trace;
}
static bool g5_lookup_on(void) {
    pthread_once(&g5_once, g5_init);
    return g5_trace || g5_rekey;
}
enum { G5_PROG, G5_PIPE, G5_PENDING, G5_READY, G5_USED, G5_ARRAY, G5_CHANGED,
       G5_TQ, G5_LOCK, G5_TRANS, G5_CQ, G5_SPV, G5_PQ, G5_DRIVER,
       G5_HIT, G5_MISS, G5_COMPILER, G5_LEAD, G5_LT1, G5_LT16, G5_LEADSUM,
       G5_AFFECTED, G5_LONGEST, G5_COUNT };
static _Atomic uint64_t g5_stats[G5_COUNT];
#define G5_ADD(i, v) atomic_fetch_add_explicit(&g5_stats[i], (v), memory_order_relaxed)
#define G5_GET(i) ((unsigned long long)atomic_load(&g5_stats[i]))
static G5Index g5_index;
static uint64_t g5_prev_frame, g5_streak;
extern uint64_t renderer_exec_frame(void);
static void g5_skip(void) {
    if (!g5_active()) return;
    uint64_t frame = renderer_exec_frame();
    if (g5_streak && frame == g5_prev_frame) return;
    g5_streak = frame == g5_prev_frame + 1 ? g5_streak + 1 : 1;
    g5_prev_frame = frame;
    G5_ADD(G5_AFFECTED, 1);
    if (g5_streak > G5_GET(G5_LONGEST)) atomic_store(&g5_stats[G5_LONGEST], g5_streak);
}
uint64_t gfx5_spv_start(bool hit) {
    if (!g5_active()) return 0;
    G5_ADD(hit ? G5_HIT : G5_MISS, 1);
    return hit ? 0 : SDL_GetTicksNS();
}
void gfx5_spv_done(uint64_t tick) {
    if (tick) G5_ADD(G5_COMPILER, SDL_GetTicksNS() - tick);
}
// Latest set to first draw by code address pair. Collisions lose samples.
// This is a lead-time sample only, never a program identity.
static pthread_mutex_t g5_lead_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { _Atomic uint64_t vs; uint64_t fs, tick; } g5_lead[4096];
static unsigned g5_bin(uint64_t v, uint64_t f) { return ((v >> 8) ^ (f >> 12)) & 4095; }
void gfx5_set(uint64_t v, uint64_t f) {
    if (!v || !f || !g5_active()) return;
    unsigned j = g5_bin(v, f);
    pthread_mutex_lock(&g5_lead_lock);
    g5_lead[j].fs = f;
    g5_lead[j].tick = SDL_GetTicksNS();
    atomic_store(&g5_lead[j].vs, v);
    pthread_mutex_unlock(&g5_lead_lock);
}
static void g5_draw(uint64_t v, uint64_t f) {
    unsigned j = g5_bin(v, f);
    if (!v || v != atomic_load(&g5_lead[j].vs)) return;
    pthread_mutex_lock(&g5_lead_lock);
    if (v == atomic_load(&g5_lead[j].vs) && f == g5_lead[j].fs) {
        uint64_t dt = SDL_GetTicksNS() - g5_lead[j].tick;
        atomic_store(&g5_lead[j].vs, 0);
        G5_ADD(G5_LEAD, 1);
        G5_ADD(G5_LEADSUM, dt);
        G5_ADD(G5_LT1, dt < 1000000);
        G5_ADD(G5_LT16, dt < 16666667);
    }
    pthread_mutex_unlock(&g5_lead_lock);
}
static void g5_reset(void) {
    memset(&g5_index, 0, sizeof g5_index);
    g5_streak = 0;
    pthread_mutex_lock(&g5_lead_lock);
    for (unsigned i = 0; i < 4096; ++i) atomic_store(&g5_lead[i].vs, 0);
    pthread_mutex_unlock(&g5_lead_lock);
}
static void g5_report(void) {
    if (!g5_active()) return;
    LOG("[gfx5] live=%llu pipe=%llu pending=%llu ready=%llu reused=%llu arrays=%llu changed=%llu frames=%llu longest=%llu\n",
        G5_GET(G5_PROG), G5_GET(G5_PIPE), G5_GET(G5_PENDING), G5_GET(G5_READY), G5_GET(G5_USED),
        G5_GET(G5_ARRAY), G5_GET(G5_CHANGED), G5_GET(G5_AFFECTED), G5_GET(G5_LONGEST));
    LOG("[gfx5] ns tq=%llu lock=%llu translate=%llu cq=%llu spv=%llu pq=%llu driver=%llu\n",
        G5_GET(G5_TQ), G5_GET(G5_LOCK), G5_GET(G5_TRANS), G5_GET(G5_CQ), G5_GET(G5_SPV), G5_GET(G5_PQ), G5_GET(G5_DRIVER));
    LOG("[gfx5] all_spv hit=%llu miss=%llu shaderc_ns=%llu lead=%llu lt1=%llu lt16=%llu lead_ns=%llu\n",
        G5_GET(G5_HIT), G5_GET(G5_MISS), G5_GET(G5_COMPILER), G5_GET(G5_LEAD), G5_GET(G5_LT1), G5_GET(G5_LT16), G5_GET(G5_LEADSUM));
}
