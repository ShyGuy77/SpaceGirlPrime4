// Standalone synthetic tests. No game data or Vulkan device required.
#include <assert.h>
#include <stdio.h>
#include <pthread.h>
#include "../runtime/nvn/gfx5_live.h"

static G5Index index5;
static const uint32_t masks[] = {1, 4};
static G5Result results[1024];
static _Atomic int status[1024];
static void *publish(void *unused) {
    (void)unused;
    for (int i = 0; i < 1024; ++i) {
        g5_publish(&results[i], 1, 4);
        atomic_store(&status[i], 1);
    }
    return NULL;
}

int main(void) {
    ShaderInfo info = {0};
    assert(gfx5_bound_mask(NULL) == UINT32_MAX);
    assert(gfx5_bound_mask(&info) == UINT32_MAX);
    info.msl = "ok";
    info.nbtex = 1;
    assert(gfx5_bound_mask(&info) == 0);
    info.ntex = 2;
    info.tex[0].handle_offset = 0x20;
    info.tex[1].handle_offset = 0x118;
    assert(gfx5_bound_mask(&info) == 0x80000001u);
    info.nbtex = 0;
    assert(gfx5_bound_mask(&info) == 0x80000001u);
    info.error[0] = 'x';
    assert(gfx5_bound_mask(&info) == UINT32_MAX);
    info.error[0] = 0;
    info.tex[0].handle_offset++;
    assert(gfx5_bound_mask(&info) == UINT32_MAX);
    info.tex[0].handle_offset = 0x120;
    assert(gfx5_bound_mask(&info) == UINT32_MAX);

    G5Request raw = { .code = { 512, 1024 }, .fp = { 9, 11 }, .hash = { 1, 2 } };
    raw.key[0].stencil_slots = 9;
    raw.key[1].sint_slots = 12;
    G5Request canonical = raw;
    canonical.key[0].stencil_slots = 1;
    canonical.key[1].sint_slots = 4;
    G5Result first = {0}, second = {0};
    _Atomic int a = 0, b = 0;
    int state = -1;
#define MATCH(r) g5_match(&index5, &(r), masks, &state)
    g5_track(&index5, &raw, &first, &a, &first);
    assert(!MATCH(canonical));
    g5_publish(&first, 1, 4);
    assert(MATCH(canonical) == &first && state == 0);
    assert(!MATCH(raw));
    assert(!g5_match(&index5, &canonical, (uint32_t[]){1, 0}, &state));
    atomic_store(&a, 1);
    assert(MATCH(canonical) == &first && state == 1);
#define DIFFERENT(field) do { G5Request changed = canonical; changed.field++; assert(!MATCH(changed)); } while (0)
    DIFFERENT(hash[0]); DIFFERENT(code[1]); DIFFERENT(fp[0]); DIFFERENT(limit[1]);
    DIFFERENT(key[0].attr_kind[1]); DIFFERENT(key[1].rt_kind[0]); DIFFERENT(key[1].vs_out_mask);
    DIFFERENT(key[0].xfb_count[0]); DIFFERENT(key[0].pos_probe); DIFFERENT(key[0].layer_from);
    DIFFERENT(key[1].sint_slots); DIFFERENT(key[0].stencil_slots);
    G5Request collision = canonical;
    collision.hash[0] += 1024;
    assert(!MATCH(collision));
    g5_track(&index5, &raw, &second, &b, &second);
    g5_publish(&second, 1, 4);
    assert(MATCH(canonical) == &first);
    atomic_store(&a, 2);
    assert(MATCH(canonical) == &second);
    atomic_store(&b, 2);
    assert(!MATCH(canonical));
    atomic_store(&a, 1);
    for (int j = 0; j < 4; ++j) g5_track(&index5, &collision, &first, &a, &first);
    assert(!MATCH(canonical));
    for (int j = 0; j < 64; ++j) {
        memset(&index5, 0, sizeof index5);
        assert(!MATCH(canonical));
        g5_track(&index5, &raw, &first, &a, NULL);
        assert(!MATCH(canonical));
        g5_track(&index5, &raw, &first, &a, &first);
        assert(MATCH(canonical) == &first);
    }
    memset(&index5, 0, sizeof index5);
    for (int j = 0; j < 1024; ++j) {
        raw.hash[0] = j + 1;
        g5_track(&index5, &raw, &results[j], &status[j], &results[j]);
    }
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, publish, NULL));
    for (int j = 0; j < 1024; ++j) {
        canonical.hash[0] = j + 1;
        void *p = MATCH(canonical);
        assert(!p || p == &results[j]);
    }
    assert(!pthread_join(worker, NULL));
    for (int j = 0; j < 1024; ++j) {
        canonical.hash[0] = j + 1;
        assert(MATCH(canonical) == &results[j] && state == 1);
    }
    puts("PASS: masks, typed state, linkage, unpublished/failed, competition, eviction, reset and 1024 worker publications");
}
