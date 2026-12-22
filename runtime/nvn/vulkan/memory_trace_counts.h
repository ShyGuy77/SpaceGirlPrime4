// Caller serializes events. Independent of Vulkan so accounting can be tested on the host.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MP4_MEM_HEAPS 16
#define MP4_MEM_IMPORTS 1024
typedef struct { uint64_t bytes, peak_bytes, count, peak_count; } MP4MemCount;
typedef struct { MP4MemCount vma, imported, combined; } MP4MemHeap;
typedef struct { uint64_t handle, bytes; unsigned heap; bool used; } MP4MemImport;
typedef struct {
    MP4MemHeap heap[MP4_MEM_HEAPS];
    MP4MemImport imported[MP4_MEM_IMPORTS];
    unsigned errors;
} MP4MemCounts;
static inline bool mp4_mem_change_one(MP4MemCount *c, uint64_t bytes, bool add) {
    if (add) {
        if (UINT64_MAX - c->bytes < bytes || c->count == UINT64_MAX) return false;
        c->bytes += bytes; c->count++;
        if (c->bytes > c->peak_bytes) c->peak_bytes = c->bytes;
        if (c->count > c->peak_count) c->peak_count = c->count;
    } else {
        if (!c->count || c->bytes < bytes) return false;
        c->bytes -= bytes; c->count--;
    }
    return true;
}
static inline void mp4_mem_change(MP4MemCounts *s, unsigned heap, uint64_t bytes, bool imported, bool add) {
    if (heap >= MP4_MEM_HEAPS) { s->errors++; return; }
    MP4MemHeap *h = &s->heap[heap];
    MP4MemCount one = imported ? h->imported : h->vma, both = h->combined;
    if (!mp4_mem_change_one(&one, bytes, add) || !mp4_mem_change_one(&both, bytes, add)) { s->errors++; return; }
    if (imported) h->imported = one; else h->vma = one;
    h->combined = both;
}
static inline void mp4_mem_import_add(MP4MemCounts *s, uint64_t handle, unsigned heap, uint64_t bytes) {
    if (!handle || heap >= MP4_MEM_HEAPS) { s->errors++; return; }
    int free_slot = -1;
    for (unsigned i = 0; i < MP4_MEM_IMPORTS; i++) {
        if (s->imported[i].used && s->imported[i].handle == handle) { s->errors++; return; }
        if (!s->imported[i].used && free_slot < 0) free_slot = (int)i;
    }
    if (free_slot < 0) { s->errors++; return; }
    unsigned before = s->errors;
    mp4_mem_change(s, heap, bytes, true, true);
    if (s->errors == before) s->imported[free_slot] = (MP4MemImport){handle, bytes, heap, true};
}
static inline void mp4_mem_import_free(MP4MemCounts *s, uint64_t handle) {
    if (!handle) return;
    for (unsigned i = 0; i < MP4_MEM_IMPORTS; i++) if (s->imported[i].used && s->imported[i].handle == handle) {
        mp4_mem_change(s, s->imported[i].heap, s->imported[i].bytes, true, false);
        s->imported[i].used = false;
        return;
    }
    s->errors++;
}
