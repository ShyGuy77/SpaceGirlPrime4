// FEAT-03 Gate 1B: optional diagnostic-only NVIDIA NGX initialization.
// No NGX SDK headers or proprietary dependencies in this source tree.
#pragma once
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdbool.h>

// Returned arrays refer to internal fixed-size buffers; valid for the lifetime of the process.
uint32_t ngx_probe_instance_extensions(const char **enabled, uint32_t count, uint32_t capacity);
uint32_t ngx_probe_device_extensions(VkInstance instance, VkPhysicalDevice gpu,
                                     const VkExtensionProperties *available, uint32_t available_count,
                                     const char **enabled, uint32_t count, uint32_t capacity);
void ngx_probe_initialize(VkInstance instance, VkPhysicalDevice gpu, VkDevice device);
void ngx_probe_shutdown(VkDevice device);

// Gate 2C: Vulkan handles are process-local, passed through C ABI to the MSVC NGX DLL.
// No NVIDIA headers, SDK libraries, or DLL imports are required by the MinGW runtime.
typedef struct NgxRealFrame {
    VkImage color, depth, mv, output;
    VkImageView color_view, depth_view, mv_view, output_view;
    VkFormat color_format, depth_format, mv_format, output_format;
    uint32_t w, h;
    float jx, jy, dt_ms;
    uint32_t reset;
} NgxRealFrame;
bool ngx_probe_shadow_enabled(void);
void ngx_probe_shadow_frame(VkDevice dev, VkCommandBuffer cmd, const NgxRealFrame *frame);
// Gate 2E: persistent F1 Video > Temporal anti-aliasing selector.
bool ngx_probe_dlaa_ready(void);   // startup Vulkan extensions and NGX initialization completed
bool ngx_probe_dlaa_enabled(void); // F1 setting selected and NGX ready
bool ngx_probe_dlaa_frame(VkDevice dev, VkCommandBuffer cmd, const NgxRealFrame *frame);
