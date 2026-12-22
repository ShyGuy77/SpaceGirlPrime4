// PERF2 diagnostic only: successful Vulkan allocation bytes, not physical residency.
#pragma once
#include "vk.h"
extern bool g_vk_memory_trace;
const VmaDeviceMemoryCallbacks *vk_memory_trace_begin(bool budget_extension);
VkResult vk_memory_trace_allocate(VkDevice dev, const VkMemoryAllocateInfo *info,
                                 const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory);
void vk_memory_trace_free(VkDevice dev, VkDeviceMemory memory, const VkAllocationCallbacks *callbacks);
void vk_memory_trace_sample(uint64_t frame, double now);
void vk_memory_trace_ring(const char *event, VmaAllocation memory, uint64_t size, uint64_t live, uint64_t peak);
