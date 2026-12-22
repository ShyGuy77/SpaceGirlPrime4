// PERF2-10a: AMD FSR 2 (third_party/fsr2, MIT) for MP4's HDR scene at 1x (mp4_upscale.c's fsr2 provider). A wrapper of
// its own, not the Pokemon Z-A one (fsr2.cpp / vk_fsr2.h, kept as it was): MP4's scene is linear HDR before the
// tone-map (HDR + auto exposure), its depth is standard (1.0 far, not inverted, finite far plane) and its render
// extent changes with the game's dynamic resolution, so there is one FSR 2 context per extent (up to 4, the least
// recently used one made again), each released only once the GPU is done with it - never a device idle wait.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// One frame. All images in VK_IMAGE_LAYOUT_GENERAL, the content in their top-left render_w x render_h. mv: RG16F, in
// render pixels, from this frame to the last, without the jitter. out: a storage image of at least render_w x render_h
// (the result, 1x). jitter: in render pixels as FSR 2 is to be told. tag: the submission the command buffer goes into
// (vk_pending_seq); done_tag: the last one the GPU finished (vk_completed_seq); wait: waits for a submission's end
// (vk_wait_seq), for a context about to be replaced whose last frame the GPU may still be running.
typedef struct Mp4Fsr2Eval {
    VkCommandBuffer cmd;  // a command buffer the caller begins and ends (FSR 2 makes its vkCmd* calls itself)
    VkImage color, depth, mv, out;
    VkImageView color_view, depth_view, mv_view, out_view;
    VkFormat color_format, depth_format, mv_format, out_format;
    uint32_t color_w, color_h, depth_w, depth_h, mv_w, mv_h, out_w, out_h;
    uint32_t render_w, render_h;
    float jitter_x, jitter_y, dt_ms, near_z, far_z, fov_y, sharpness;
    bool reset;
    uint64_t tag, done_tag;
    void (*wait)(uint64_t tag);
} Mp4Fsr2Eval;

// Records FSR 2 into e->cmd. False: not done, why says why (fixed text; details in the [mp4-fsr2] log lines).
bool mp4_fsr2_evaluate(VkPhysicalDevice phys, VkDevice dev, const Mp4Fsr2Eval *e, const char **why);
// At exit: contexts made, replaced, the slowest creation. Frees nothing (mp4_upscale_shutdown).
void mp4_fsr2_log_totals(void);

#ifdef __cplusplus
}
#endif
