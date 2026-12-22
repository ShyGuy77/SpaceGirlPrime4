// PERF2-10b: AMD FSR 3.1 (or FSR 4 where AMD's runtime has it for the GPU) for MP4's HDR scene at 1x, through AMD's FSR
// SDK 2.4 runtime (mp4_upscale.c's fsr3 provider). Two signed AMD DLLs next to the executable, loaded only when
// MP4_UPSCALE=fsr3 asks for them: amd_fidelityfx_loader_vk.dll (the FSR API: five C entry points) and
// amd_fidelityfx_upscaler_vk.dll (the upscalers; the loader finds it beside itself). The executable needs only AMD's
// MIT headers to build (third_party/ffx-api); the DLLs are never in git (claude-dev\fetch-ffx-sdk.ps1 fetches them).
// Same inputs as FSR 2 (Mp4Fsr2Eval, mp4_fsr2.h) and the same context handling: one context per render extent, up to
// 4, each released only once the GPU is done with it - never a device idle wait.
//   MP4_FSR3_VERSION=3.1|3.1.6|4...  which of the runtime's upscalers to use (the first listed that starts so);
//                                    default: the newest FSR 3 or 4 it lists for this GPU (FSR 3.1.6 on non-AMD GPUs)
//   MP4_FSR3_DEBUG=1                 AMD's own input checks (FFX_UPSCALE_ENABLE_DEBUG_CHECKING): warnings in the log
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "mp4_fsr2.h"  // (Mp4Fsr2Eval)

#ifdef __cplusplus
extern "C" {
#endif

// device.c, just before vkCreateDevice: with MP4_UPSCALE=fsr3 and AMD's DLLs next to the executable, turn on what AMD's
// shaders use where the GPU has it (16-bit types, the Vulkan memory model, compute shader derivatives, integer dot
// products; for FSR 4's ML models cooperative matrices and 8-bit floats), on Vulkan 1.3 devices only. Otherwise
// nothing changes. ext / n_ext / cap: the device extension list; returns its new length.
uint32_t mp4_ffx_device_features(VkPhysicalDevice phys, bool v13, const char **ext, uint32_t n_ext, uint32_t cap,
                                 VkPhysicalDeviceFeatures *b, VkPhysicalDeviceVulkan11Features *f11,
                                 VkPhysicalDeviceVulkan12Features *f12, VkPhysicalDeviceVulkan13Features *f13);
// Loads AMD's loader DLL (once). False: why says why (fixed text).
bool mp4_ffx_load(const char **why);
// Asks the runtime which upscalers it has for this GPU and picks one (once; logged). False: why says why.
bool mp4_ffx_pick(VkPhysicalDevice phys, VkDevice dev, const char **why);
// Records FSR 3 into e->cmd (views in e are not used: AMD's runtime makes its own). False: why says why.
bool mp4_ffx_evaluate(VkPhysicalDevice phys, VkDevice dev, const Mp4Fsr2Eval *e, const char **why);
// At exit: the upscaler used, contexts made / replaced, the slowest creation. Frees nothing (mp4_upscale_shutdown).
void mp4_ffx_log_totals(void);

#ifdef __cplusplus
}
#endif
