#include "../runtime/nvn/vulkan/memory_trace_counts.h"
#include <assert.h>
#include <stdio.h>
static MP4MemCounts s;
int main(void) {
    mp4_mem_change(&s, 0, 64, false, true);
    mp4_mem_import_add(&s, 11, 0, 128);
    assert(s.heap[0].combined.peak_bytes == 192 && s.heap[0].combined.count == 2);
    mp4_mem_import_free(&s, 11);
    mp4_mem_change(&s, 0, 64, false, false);
    assert(s.heap[0].combined.bytes == 0 && s.heap[0].combined.peak_bytes == 192);
    // Independent peaks must not be added as if they were simultaneous.
    mp4_mem_change(&s, 0, 256, false, true);
    assert(s.heap[0].combined.peak_bytes == 256);
    mp4_mem_import_add(&s, 11, 1, 3328);
    assert(s.heap[1].imported.bytes == 3328 && s.heap[0].imported.bytes == 0);
    mp4_mem_import_add(&s, 11, 1, 99); // duplicate must not corrupt totals
    mp4_mem_import_free(&s, 11);
    mp4_mem_import_free(&s, 11); // duplicate free is incomplete evidence, not silent underflow
    mp4_mem_change(&s, 2, 1, false, false);
    mp4_mem_change(&s, MP4_MEM_HEAPS, 1, false, true);
    assert(s.errors == 4 && s.heap[1].combined.bytes == 0);
    memset(&s, 0, sizeof s);
    for (unsigned i=1;i<=MP4_MEM_IMPORTS;i++) mp4_mem_import_add(&s,i,0,1);
    mp4_mem_import_add(&s,MP4_MEM_IMPORTS+1,0,1);
    assert(s.errors == 1 && s.heap[0].combined.bytes == MP4_MEM_IMPORTS);
    for (unsigned i=1;i<=MP4_MEM_IMPORTS;i++) mp4_mem_import_free(&s,i);
    assert(s.heap[0].combined.bytes == 0 && s.heap[0].combined.count == 0);
    puts("PASS: allocation/free peaks, independent heaps, alias accounting, handle reuse, invalid/overflow evidence");
}
