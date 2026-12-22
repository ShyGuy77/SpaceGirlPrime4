// PERF2-09a: the MP4 temporal upscaler interface (DLAA / DLSS Super Resolution / FSR 2 / FSR 3.1 plug in here).
//
// MP4 draws its 3D scene into one HDR image (B10G11R11, the render extent in its top-left part) with a standard depth
// target of the same size, then one full-screen pass tone-maps that image through a 33^3 colour LUT and scales it to
// the output; the HUD is drawn afterwards at the output size. exec.c (mp4_upscale_hook) finds the scene image, its
// depth and the tone-map draw each frame and, just before the tone-map draw, hands them to the selected provider here.
// A provider writes its result back into the scene image, so the game's own tone-map, LUT and HUD passes are kept.
//
// Off unless MP4_UPSCALE names a provider: native rendering is the default and the fallback. A provider that is not
// supported or fails is logged once with its reason, and the frame (and every later one) stays native.
//   MP4_UPSCALE=passthrough        copy the scene out and back (identity): proves detection and the hand-back path
//   MP4_UPSCALE_PROOF=1            (passthrough only) the scene's top-left quarter is also copied over its
//                                  bottom-right quarter: a deliberate, visible mark that the write-back reaches
//                                  the picture before the tone-map and that the HUD stays on top, unaffected
//   MP4_UPSCALE=dlaa               PERF2-09d: NVIDIA DLAA (DLSS at 1x) on the HDR scene, with the camera motion
//                                  vectors (on by itself) and a Halton sub-pixel jitter on the scene's passes. Needs
//                                  mp4_ngx_bridge.dll and nvngx_dlss.dll next to the executable and a GeForce RTX.
//   MP4_DLAA_PAD=0                (dlaa) disable budgeted 1:1 padding and use exact-size features on every step
//   MP4_DLAA_JITTER_FLIP=y|x|xy    (dlaa) negate the jitter DLSS is told, in y (1 = y), x or both (a test switch: the
//                                  image is drawn with the same jitter; only what DLSS is told changes)
//   MP4_DLAA_PRESET=J|K            (dlaa) DLSS's render preset for DLAA (default: NGX's own, K in SDK 310.x)
//   MP4_NGX_LOG=1|2                (dlaa) NGX's own log lines in the game's log (2: verbose)
//   MP4_UPSCALE=fsr2               PERF2-10a: AMD FSR 2 at 1x on the HDR scene, with the same motion vectors and jitter
//                                  as DLAA. Built in (third_party/fsr2, mp4_fsr2.cpp): no DLL, any Vulkan GPU.
//   MP4_FSR2_JITTER_FLIP=y|x|xy    (fsr2) negate the jitter FSR 2 is told (a test switch, as for DLAA)
//   MP4_FSR2_SHARPNESS=0..1        (fsr2) FSR 2's sharpening (RCAS); default 0, off
//   MP4_UPSCALE=fsr3               PERF2-10b: AMD FSR 3.1 at 1x (FSR 4 where AMD's runtime has it for the GPU) with the
//                                  same inputs as FSR 2, through AMD's FSR SDK 2.4 runtime (mp4_ffx.cpp): needs
//                                  amd_fidelityfx_loader_vk.dll and amd_fidelityfx_upscaler_vk.dll next to the
//                                  executable; any Vulkan 1.3 GPU. ("fsr31" and "fsr3.1" name it too.)
//   MP4_FSR3_JITTER_FLIP=y|x|xy    (fsr3) negate the jitter FSR 3 is told (a test switch, as for DLAA)
//   MP4_FSR3_SHARPNESS=0..1        (fsr3) FSR 3's sharpening; default 0, off
//   MP4_FSR3_VERSION=3.1|4...      (fsr3) which of the runtime's upscalers (default: its newest FSR 3 or 4)
//   MP4_FSR3_DEBUG=1               (fsr3) AMD's own input checks, as warnings in the log
#pragma once
#include "vk.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MP4_UPSCALE_NATIVE = 0,
    MP4_UPSCALE_PASSTHROUGH,
    MP4_UPSCALE_DLAA,          // PERF2-09d: NVIDIA DLAA (mp4_ngx_loader.h)
    MP4_UPSCALE_DLSS,          // PERF2-09 (parked)
    MP4_UPSCALE_FSR2,          // PERF2-10a: AMD FSR 2 at 1x (mp4_fsr2.h)
    MP4_UPSCALE_FSR31,         // PERF2-10b: AMD FSR 3.1 / 4 at 1x (mp4_ffx.h)
    MP4_UPSCALE_COUNT
} Mp4UpscaleKind;

// One frame's inputs, in the scene image's pixels. The render extent is the part of the image the scene occupies.
typedef struct Mp4UpscaleFrame {
    TexBackend *color;               // HDR linear scene (sampled by the tone-map draw), VK_IMAGE_LAYOUT_GENERAL
    TexBackend *depth;               // its depth target (standard: 1.0 far), VK_IMAGE_LAYOUT_GENERAL
    uint32_t render_w, render_h;     // the scene's extent this frame
    uint32_t output_w, output_h;     // the provider's output extent (in the scene image; = render for 1x)
    uint32_t tonemap_w, tonemap_h;   // the tone-map draw's target (the game's output image)
    float jitter_x, jitter_y;        // the sub-pixel jitter the scene was drawn with this frame (mp4_upscale_jitter)
    // PERF2-09b (mp4_camera.h; MP4_MV=1): camera motion vectors, RG16F, at least the render extent, in pixels from
    // this frame to the last (in the scene image's rows: MP4's images are stored bottom-up), without the jitter,
    // GENERAL layout. Static world only: moving characters and the camera-locked arm cannon are not yet right.
    // NULL when motion vectors are off; with no camera motion this frame (mv_valid false) the image is last frame's.
    TexBackend *mv;
    bool mv_valid;
    float cam_delta[3];              // the camera-relative position change of static points (mp4_camera.h)
    float dt_ms;
    bool reset;                      // history invalid: first frame, size change, scene image change, camera cut
    uint64_t frame;
} Mp4UpscaleFrame;

typedef struct Mp4UpscaleProvider {
    const char *name;
    // Can it run on this device / build at all? why: a short reason when not.
    bool (*supported)(const char **why);
    // (Re)create for this input / output extent and colour format; called on the first frame and on any change.
    // cb: the current command buffer (outside any render pass), for initial layouts or the provider's own setup.
    bool (*create)(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why);
    // Record the frame into cb (outside any render pass). Writes the result into f->color.
    bool (*evaluate)(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why);
    void (*reset)(void);             // drop history (the next evaluate starts fresh)
    void (*shutdown)(void);          // process exit: log only, free nothing (the game's thread may still submit)
    bool jitters;                    // temporal: the scene is drawn with a sub-pixel jitter (mp4_upscale_jitter)
} Mp4UpscaleProvider;

Mp4UpscaleKind mp4_upscale_boot_kind(void);    // startup-resolved provider (MP4_UPSCALE env, else saved g_settings.mp4_upscale)
Mp4UpscaleKind mp4_upscale_requested(void);    // live requested provider (env override, else g_settings.mp4_upscale if boot-compatible)
Mp4UpscaleKind mp4_upscale_effective_kind(void); // currently active provider (NATIVE if off, fallen back, or waiting for restart)
const char *mp4_upscale_effective_name(void);  // display label for currently active provider ("Native", "DLAA (1x)", ...)
bool mp4_upscale_env_override(void);           // true when MP4_UPSCALE environment variable is overriding the UI setting
bool mp4_upscale_needs_restart(int setting_mode); // true when switching to setting_mode requires restart for startup Vulkan extensions
bool mp4_upscale_provider_available(int setting_mode, char *reason, size_t cap); // non-invasive DLL/GPU check (loads no DLLs)
bool mp4_upscale_active(void);                 // requested and not fallen back to native
// exec.c, at the tone-map draw (after vk_end_pass): run the provider. False: the frame stays native.
bool mp4_upscale_frame(VkCommandBuffer cb, Mp4UpscaleFrame *f);
// exec.c: the tone-map draw was found but this frame's inputs were not usable (why: a short, fixed reason)
void mp4_upscale_missed(uint64_t frame, const char *why);
// exec.c, once per frame, before the scene's first pass: this frame's sub-pixel jitter in render pixels (x right,
// y down the image's rows), from a Halton (2, 3) sequence of 8 phases. Zero (false) unless the active provider is
// temporal and took the frame before: a frame it does not take is never shown jittered.
bool mp4_upscale_jitter(uint64_t frame, float *x, float *y);
void mp4_upscale_shutdown(void);               // device.c backend_quit: logs its totals; later frames stay native

#ifdef __cplusplus
}
#endif
