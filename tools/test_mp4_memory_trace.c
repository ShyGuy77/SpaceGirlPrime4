// Actual diagnostic adapter with mocked allocation/query functions; no GPU or game.
#include "../runtime/nvn/vulkan/memory_trace.c"
#include <assert.h>
VkG g_vk;
static unsigned alloc_calls, free_calls, budget_calls;
static VkResult next_result;
static uint64_t next_handle = 1;
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *info,
                                               const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    (void)dev; (void)info; (void)callbacks; alloc_calls++;
    if (next_result == VK_SUCCESS) *memory=(VkDeviceMemory)(uintptr_t)next_handle++;
    return next_result;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice dev, VkDeviceMemory memory, const VkAllocationCallbacks *callbacks) {
    (void)dev; (void)memory; (void)callbacks; free_calls++;
}
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *out) {
    (void)physical; memset(out,0,sizeof *out); out->memoryHeapCount=2; out->memoryTypeCount=2;
    out->memoryHeaps[0].flags=VK_MEMORY_HEAP_DEVICE_LOCAL_BIT; out->memoryHeaps[0].size=8ull<<30;
    out->memoryTypes[0].propertyFlags=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    out->memoryHeaps[1].size=16ull<<30; out->memoryTypes[0].heapIndex=0;
    out->memoryTypes[1].heapIndex=1; out->memoryTypes[1].propertyFlags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
}
void vmaGetHeapBudgets(VmaAllocator a,VmaBudget *out) {
    (void)a; budget_calls++; memset(out,0,sizeof(*out)*VK_MAX_MEMORY_HEAPS);
    out[0].budget=8ull<<30;out[0].usage=2048;out[0].statistics.allocationBytes=1024;
    out[0].statistics.allocationCount=2;
}
void vmaGetAllocationInfo(VmaAllocator a,VmaAllocation allocation,VmaAllocationInfo *out) {
    (void)a;(void)allocation;memset(out,0,sizeof *out);out->memoryType=0;
}
int main(void) {
    _putenv_s("MP4_MEMORY_TRACE","0");
    assert(!vk_memory_trace_begin(true));
    VkMemoryAllocateInfo info={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=128,.memoryTypeIndex=1};
    VkDeviceMemory memory;
    assert(vk_memory_trace_allocate(VK_NULL_HANDLE,&info,NULL,&memory)==VK_SUCCESS);
    vk_memory_trace_free(VK_NULL_HANDLE,memory,NULL);
    vk_memory_trace_sample(0,0);
    assert(alloc_calls==1 && free_calls==1 && budget_calls==0 && !counts.heap[1].combined.bytes);
    _putenv_s("MP4_MEMORY_TRACE","1");
    const VmaDeviceMemoryCallbacks *cb=vk_memory_trace_begin(true);
    assert(cb);
    cb->pfnAllocate((VmaAllocator)(uintptr_t)1,0,(VkDeviceMemory)(uintptr_t)999,1024,NULL);
    next_result=VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(vk_memory_trace_allocate(VK_NULL_HANDLE,&info,NULL,&memory)==next_result);
    assert(counts.heap[1].combined.bytes==0);
    next_result=VK_SUCCESS;
    assert(vk_memory_trace_allocate(VK_NULL_HANDLE,&info,NULL,&memory)==VK_SUCCESS);
    assert(counts.heap[0].vma.bytes==1024 && counts.heap[1].imported.bytes==128);
    g_vk.vma=(VmaAllocator)(uintptr_t)1;
    LOG("[mp4-memory] staging_max_bytes=536870912\n");
    vk_memory_trace_ring("allocate",(VmaAllocation)(uintptr_t)1,64,64,64);
    vk_memory_trace_ring("retire",(VmaAllocation)(uintptr_t)1,64,0,64);
    vk_memory_trace_sample(0,0); vk_memory_trace_sample(1,0.1);
    assert(budget_calls==1);
    vk_memory_trace_free(VK_NULL_HANDLE,memory,NULL);
    cb->pfnFree((VmaAllocator)(uintptr_t)1,0,(VkDeviceMemory)(uintptr_t)999,1024,NULL);
    vk_memory_trace_sample(60,1.1);
    assert(budget_calls==2 && counts.errors==0);
    assert(counts.heap[0].combined.bytes==0 && counts.heap[1].combined.bytes==0);
    assert(counts.heap[0].combined.peak_bytes==1024 && counts.heap[1].combined.peak_bytes==128);
    puts("PASS: default-off forwarding, failed allocations, VMA blocks versus raw imports, actual free events and sample throttle");
}
