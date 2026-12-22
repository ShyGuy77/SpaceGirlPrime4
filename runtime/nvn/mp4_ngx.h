// PERF2-09d: NVIDIA DLAA through NGX - the C interface between the executable and mp4_ngx_bridge.dll.
//
// NVIDIA's NGX SDK is proprietary, so the code that calls it is a small DLL of its own (runtime/nvn/ngx/mp4_ngx.cpp),
// built on the player's PC when they set up the optional DLAA module (tools/mp4inspect/mp4_dlaa_module.py, with the
// SDK from NVIDIA). Neither the SDK, nor the DLL built from it, nor NVIDIA's nvngx_dlss.dll is in this repository. The executable
// (MinGW, no NVIDIA headers) loads the bridge from its own folder only when MP4_UPSCALE=dlaa
// (runtime/nvn/vulkan/mp4_ngx_loader.c); without it, or on any failure, the frame stays native.
//
// Adapted from PrimeRecomp's runtime/nvn/dlss.h (MIT License, Copyright (c) 2026 Peiikai, Copyright (c) 2026
// PrimeRecomp contributors; the full notice is in runtime/nvn/ngx/LICENSE-PrimeRecomp.txt). Changes: MP4's own names,
// an ABI check, image sizes and a render subrect per resource, no jitter sequence (the executable chooses it), a
// render preset and a feature cache tagged with the executable's submissions.
//
// Only fixed-size types cross this boundary (MSVC and MinGW agree on their layout); handles are Vulkan's, as void *.
#pragma once
#include <stdint.h>
#if defined(MP4_NGX_BRIDGE_DLL) && defined(_WIN32)
#define MP4NGX_API __declspec(dllexport)
#else
#define MP4NGX_API
#endif

// The bridge's mp4ngx_abi() must return this: the version in the high 16 bits, sizeof(Mp4NgxEval) in the low 16.
#define MP4NGX_ABI_VERSION 1u
#define MP4NGX_ABI ((MP4NGX_ABI_VERSION << 16) | (uint32_t)sizeof(Mp4NgxEval))

// One DLAA evaluation, recorded into cmd (a command buffer outside any rendering). All images in
// VK_IMAGE_LAYOUT_GENERAL. Each resource gives its whole image's size; the part used is the render subrect at (0, 0).
typedef struct Mp4NgxEval {
    void *cmd;
    void *color_image, *color_view;   // the HDR linear scene (sampled)
    uint32_t color_format, color_w, color_h;
    void *depth_image, *depth_view;   // its depth, DEPTH aspect view (standard: 1.0 far)
    uint32_t depth_format, depth_w, depth_h;
    void *mv_image, *mv_view;         // RG16F camera motion vectors, pixels, current -> previous
    uint32_t mv_format, mv_w, mv_h;
    void *out_image, *out_view;       // the result (STORAGE usage), exactly render_w x render_h
    uint32_t out_format, out_w, out_h;
    uint32_t render_w, render_h;      // this frame's render extent (= the output for DLAA)
    float jitter_x, jitter_y;         // the sub-pixel offset the scene was drawn with, in render pixels
    float frame_ms;                   // 0: unknown
    uint32_t reset;                   // 1: history invalid (first frame, a cut, no camera motion, a skipped frame)
    uint32_t preset;                  // 0: NGX's default for DLAA, else an NVSDK_NGX_DLSS_Hint_Render_Preset value
    uint32_t pad;
    uint64_t tag;                     // the executable's submission this is recorded for (vk_pending_seq)
    uint64_t done_tag;                // every submission up to this one has completed (vk_completed_seq)
} Mp4NgxEval;

#ifdef __cplusplus
extern "C" {
#endif

// ---- exported by mp4_ngx_bridge.dll (looked up by name by mp4_ngx_loader.c)
MP4NGX_API uint32_t mp4ngx_abi(void);
MP4NGX_API void mp4ngx_set_log(void (*log)(const char *line));  // a finished line, ending in a newline
MP4NGX_API const char *mp4ngx_status(void);                     // one line: why DLAA is or isn't usable
MP4NGX_API uint32_t mp4ngx_available(void);                     // 1: NGX is up and DLSS is available
// Extensions NGX needs: instance ones before vkCreateInstance, device ones before vkCreateDevice. Names stay valid for
// the process. Returns how many were written (0: none needed, or NGX can't be used: mp4ngx_status says why).
MP4NGX_API uint32_t mp4ngx_instance_extensions(const char **names, uint32_t cap);
MP4NGX_API uint32_t mp4ngx_device_extensions(void *instance, void *phys, const char **names, uint32_t cap);
MP4NGX_API void mp4ngx_init(void *instance, void *phys, void *device, void *get_instance_proc, void *get_device_proc);
// Process exit, the device idle: every feature released, NGX shut down.
MP4NGX_API void mp4ngx_shutdown(void *device);
// 1: recorded. 0: failed (logged; the frame stays native).
MP4NGX_API uint32_t mp4ngx_evaluate(const Mp4NgxEval *e);

#ifdef __cplusplus
}
#endif
