// PERF2-09d: the executable's side of NVIDIA DLAA (runtime/nvn/mp4_ngx.h): loads mp4_ngx_bridge.dll from the
// executable's folder, only when MP4_UPSCALE=dlaa, and adds the Vulkan extensions NGX needs. Anything missing (the
// bridge, nvngx_dlss.dll, an NVIDIA RTX GPU, a recent driver, an extension) is logged once and DLAA is not used.
#pragma once
#include "vk.h"
#include "../mp4_ngx.h"

bool mp4_ngx_load(const char **why);  // the bridge is loaded and matches this executable (why: the reason when not)
// device.c: after the game's own extensions are chosen. Same contract as ngx_probe_*: returns the new count, adding
// only names not already enabled, all of them or none.
uint32_t mp4_ngx_instance_extensions(const char **enabled, uint32_t count, uint32_t capacity);
uint32_t mp4_ngx_device_extensions(VkInstance instance, VkPhysicalDevice gpu, const VkExtensionProperties *available,
                                   uint32_t available_count, const char **enabled, uint32_t count, uint32_t capacity);
void mp4_ngx_init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device);  // after vkCreateDevice
bool mp4_ngx_ready(const char **why);           // NGX is up and DLSS available
bool mp4_ngx_evaluate(const Mp4NgxEval *e);     // recorded into e->cmd
void mp4_ngx_shutdown(VkDevice device);         // process exit, the device idle
