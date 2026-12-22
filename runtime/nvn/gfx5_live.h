#pragma once
#include "gfx5_keys.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

// A render-owned index, never traversed or updated by workers. Copy the
// *input* fragment key before dispatch (translation fills vs_out_mask).
// Linkage is deterministic for identical VS code, limits and input key.
typedef struct {
    uint64_t code[2], limit[2], fp[2], hash[2];
    ShaderKey key[2];
} G5Request;
typedef struct {
    uint32_t mask[2];
    _Atomic bool translated;
} G5Result;
typedef struct {
    G5Request in;
    const G5Result *result;
    const _Atomic int *state;
    void *program;
} G5Slot;
typedef struct { G5Slot way[4]; unsigned next; } G5Bucket;
typedef struct { G5Bucket bucket[1024]; } G5Index;

static inline G5Bucket *g5_bucket(G5Index *index, const G5Request *r) {
    return &index->bucket[(r->hash[0] ^ (r->hash[1] >> 12)) & 1023];
}
static inline void g5_track(G5Index *index, const G5Request *r, const G5Result *result,
                            const _Atomic int *state, void *program) {
    if (!program || !r->hash[0] || !r->hash[1]) return;
    G5Bucket *b = g5_bucket(index, r);
    // Replacement can only forfeit a future hit. No ownership of programs.
    b->way[b->next++ % 4] = (G5Slot){ *r, result, state, program };
}
static inline void g5_publish(G5Result *result, uint32_t v, uint32_t f) {
    result->mask[0] = v;
    result->mask[1] = f;
    atomic_store_explicit(&result->translated, true, memory_order_release);
}
static inline void *g5_match(G5Index *index, const G5Request *request, const uint32_t mask[2], int *state) {
    if (!request->hash[0] || !request->hash[1]) return NULL;
    G5Bucket *b = g5_bucket(index, request);
    for (int n = 0; n < 4; ++n) {
        G5Slot *s = &b->way[n];
        if (!s->program || !atomic_load_explicit(&s->result->translated, memory_order_acquire)) continue;
        if (memcmp(s->result->mask, mask, sizeof s->result->mask)) continue;
        G5Request c = s->in;
        for (int i = 0; i < 2; i++) {
            c.key[i].stencil_slots &= mask[i];
            c.key[i].sint_slots &= mask[i];
        }
        if (memcmp(&c, request, sizeof c) || !memcmp(c.key, s->in.key, sizeof c.key)) continue;
        int st = atomic_load(s->state);
        if (st != 0 && st != 1) continue;
        *state = st;
        return s->program;
    }
    return NULL;
}
