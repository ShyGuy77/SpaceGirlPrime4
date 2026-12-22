// Opt-in PERF2 memory accounting. No VMA query or logging inside allocator callbacks.
// Driver usage is sampled; callback peaks count successful allocation bytes and can include host aliases.
#include "memory_trace.h"
#include "memory_trace_counts.h"
#include "../../rt.h"
#include <pthread.h>
#include <stdlib.h>

bool g_vk_memory_trace;
static bool budget_available;
static VkPhysicalDeviceMemoryProperties props;
static MP4MemCounts counts;
static pthread_mutex_t counts_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t driver_peak[VK_MAX_MEMORY_HEAPS], allocation_peak[VK_MAX_MEMORY_HEAPS];
static uint32_t allocation_count_peak[VK_MAX_MEMORY_HEAPS];
static double sample_at;

static void VKAPI_CALL allocated(VmaAllocator allocator, uint32_t type, VkDeviceMemory memory, VkDeviceSize size, void *user) {
    (void)allocator; (void)memory; (void)user;
    pthread_mutex_lock(&counts_lock);
    mp4_mem_change(&counts, type < props.memoryTypeCount ? props.memoryTypes[type].heapIndex : MP4_MEM_HEAPS, size, false, true);
    pthread_mutex_unlock(&counts_lock);
}
static void VKAPI_CALL released(VmaAllocator allocator, uint32_t type, VkDeviceMemory memory, VkDeviceSize size, void *user) {
    (void)allocator; (void)memory; (void)user;
    pthread_mutex_lock(&counts_lock);
    mp4_mem_change(&counts, type < props.memoryTypeCount ? props.memoryTypes[type].heapIndex : MP4_MEM_HEAPS, size, false, false);
    pthread_mutex_unlock(&counts_lock);
}
const VmaDeviceMemoryCallbacks *vk_memory_trace_begin(bool budget_extension) {
    const char *e = getenv("MP4_MEMORY_TRACE");
    g_vk_memory_trace = e && atoi(e) == 1;
    if (!g_vk_memory_trace) return NULL;
    budget_available = budget_extension;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &props);
    memset(&counts, 0, sizeof counts);
    memset(driver_peak, 0, sizeof driver_peak);
    memset(allocation_peak, 0, sizeof allocation_peak);
    memset(allocation_count_peak, 0, sizeof allocation_count_peak);
    sample_at = 0;
    LOG("[mp4-memory] schema=1 enabled=1 budget_ext=%d interval_s=1 peaks=allocation-events driver=sampled imports=outside-vma-not-additive-to-driver-or-process\n", budget_available);
    static const VmaDeviceMemoryCallbacks callbacks = {.pfnAllocate = allocated, .pfnFree = released};
    return &callbacks;
}
VkResult vk_memory_trace_allocate(VkDevice dev, const VkMemoryAllocateInfo *info,
                                 const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    VkResult result = vkAllocateMemory(dev, info, callbacks, memory);
    if (g_vk_memory_trace && result == VK_SUCCESS) {
        uint32_t type = info->memoryTypeIndex;
        unsigned heap = type < props.memoryTypeCount ? props.memoryTypes[type].heapIndex : MP4_MEM_HEAPS;
        pthread_mutex_lock(&counts_lock);
        mp4_mem_import_add(&counts, (uint64_t)(uintptr_t)*memory, heap, info->allocationSize);
        pthread_mutex_unlock(&counts_lock);
        LOG("[mp4-memory-import] type=%u heap=%u flags=%u bytes=%llu\n", type, heap,
            type < props.memoryTypeCount ? props.memoryTypes[type].propertyFlags : 0,
            (unsigned long long)info->allocationSize);
    }
    return result;
}
void vk_memory_trace_free(VkDevice dev, VkDeviceMemory memory, const VkAllocationCallbacks *callbacks) {
    vkFreeMemory(dev, memory, callbacks);
    if (g_vk_memory_trace && memory) {
        pthread_mutex_lock(&counts_lock);
        mp4_mem_import_free(&counts, (uint64_t)(uintptr_t)memory);
        pthread_mutex_unlock(&counts_lock);
    }
}
void vk_memory_trace_sample(uint64_t frame, double now) {
    if (!g_vk_memory_trace || !g_vk.vma || now < sample_at) return;
    sample_at = now + 1;
    // Query VMA without our lock: a VMA allocation callback can run under VMA's own locks.
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(g_vk.vma, budgets);
    MP4MemHeap snapshot[MP4_MEM_HEAPS];
    unsigned errors;
    pthread_mutex_lock(&counts_lock);
    memcpy(snapshot, counts.heap, sizeof snapshot); errors = counts.errors;
    pthread_mutex_unlock(&counts_lock);
    for (unsigned i = 0; i < props.memoryHeapCount; i++) {
        VmaBudget *b = &budgets[i]; MP4MemHeap *h = &snapshot[i];
        if (b->usage > driver_peak[i]) driver_peak[i] = b->usage;
        if (b->statistics.allocationBytes > allocation_peak[i]) allocation_peak[i] = b->statistics.allocationBytes;
        if (b->statistics.allocationCount > allocation_count_peak[i]) allocation_count_peak[i] = b->statistics.allocationCount;
        LOG("[mp4-memory] frame=%llu t=%.3f heap=%u device_local=%u capacity=%llu budget=%llu driver=%llu driver_sample_peak=%llu "
            "vma_alloc=%llu vma_alloc_count=%u vma_alloc_sample_peak=%llu vma_alloc_count_sample_peak=%u "
            "vma_blocks=%llu vma_blocks_peak=%llu vma_block_count=%llu vma_block_count_peak=%llu "
            "imports=%llu imports_peak=%llu import_count=%llu import_count_peak=%llu combined=%llu combined_peak=%llu combined_count=%llu errors=%u\n",
            (unsigned long long)frame, now, i, !!(props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT),
            (unsigned long long)props.memoryHeaps[i].size, (unsigned long long)b->budget, (unsigned long long)b->usage,
            (unsigned long long)driver_peak[i], (unsigned long long)b->statistics.allocationBytes, b->statistics.allocationCount,
            (unsigned long long)allocation_peak[i], allocation_count_peak[i],
            (unsigned long long)h->vma.bytes, (unsigned long long)h->vma.peak_bytes,
            (unsigned long long)h->vma.count, (unsigned long long)h->vma.peak_count,
            (unsigned long long)h->imported.bytes, (unsigned long long)h->imported.peak_bytes,
            (unsigned long long)h->imported.count, (unsigned long long)h->imported.peak_count,
            (unsigned long long)h->combined.bytes, (unsigned long long)h->combined.peak_bytes,
            (unsigned long long)h->combined.count, errors);
    }
}
void vk_memory_trace_ring(const char *event, VmaAllocation memory, uint64_t size, uint64_t live, uint64_t peak) {
    if (!g_vk_memory_trace) return;
    VmaAllocationInfo info;
    vmaGetAllocationInfo(g_vk.vma, memory, &info);
    uint32_t type = info.memoryType;
    LOG("[mp4-memory-ring] event=%s type=%u heap=%u flags=%u bytes=%llu live=%llu peak=%llu\n", event, type,
        props.memoryTypes[type].heapIndex, props.memoryTypes[type].propertyFlags,
        (unsigned long long)size, (unsigned long long)live, (unsigned long long)peak);
}
