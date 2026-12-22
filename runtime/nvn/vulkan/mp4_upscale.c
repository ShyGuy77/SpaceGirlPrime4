// PERF2-09a: the MP4 temporal upscaler interface and its providers: passthrough, DLAA (09d), FSR 2 (10a), FSR 3 (10b)
// (mp4_upscale.h).
#include "mp4_upscale.h"
#include "mp4_camera.h"
#include "mp4_ffx.h"
#include "mp4_fsr2.h"
#include "mp4_ngx_loader.h"
#include "record.h"
#include "../../hle.h"
#include "../../rt.h"
#include "../../settings.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

static const char *const kind_name[MP4_UPSCALE_COUNT] = {"native", "passthrough", "dlaa", "dlss", "fsr2", "fsr3.1"};

// ================================================================== passthrough
// The scene's render extent is copied into a private image and back, unchanged: what every real provider does with
// its inputs and output (read the scene image, write the result into it before the tone-map), with no processing.
// MP4_UPSCALE_PROOF=1 also copies the top-left quarter over the bottom-right one: a visible mark of the write-back.
static TexBackend pt_img;
static bool pt_proof;

static bool pt_supported(const char **why) { (void)why; return true; }

static bool pt_create(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (f->output_w != f->render_w || f->output_h != f->render_h) { *why = "passthrough is 1x only"; return false; }
    if (pt_img.image && pt_img.format == f->color->format && pt_img.width == f->render_w && pt_img.height == f->render_h) return true;
    if (pt_img.image) vk_defer_image(pt_img.image, pt_img.mem);  // (no views were made of it)
    memset(&pt_img, 0, sizeof pt_img);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f->color->format,
                            .extent = {f->render_w, f->render_h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &pt_img.image, &pt_img.mem, NULL) != VK_SUCCESS) {
        memset(&pt_img, 0, sizeof pt_img);
        *why = "its image could not be allocated";
        return false;
    }
    pt_img.format = f->color->format; pt_img.width = f->render_w; pt_img.height = f->render_h; pt_img.depth = 1;
    pt_img.layers = 1; pt_img.levels = 1; pt_img.samples = 1; pt_img.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    pt_img.base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, pt_img.image, pt_img.aspect);
    return true;
}

static bool pt_evaluate(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (!pt_img.image) { *why = "not created"; return false; }
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {f->render_w, f->render_h, 1}};
    vk_full_barrier(cb);  // (the scene's draws before the copy out)
    rec_CmdCopyImage(cb, f->color->image, VK_IMAGE_LAYOUT_GENERAL, pt_img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    rec_CmdCopyImage(cb, pt_img.image, VK_IMAGE_LAYOUT_GENERAL, f->color->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    if (pt_proof && f->render_w >= 2 && f->render_h >= 2) {
        VkImageCopy q = rg;
        q.dstOffset = (VkOffset3D){(int32_t)(f->render_w / 2), (int32_t)(f->render_h / 2), 0};
        q.extent = (VkExtent3D){f->render_w / 2, f->render_h / 2, 1};
        rec_CmdCopyImage(cb, pt_img.image, VK_IMAGE_LAYOUT_GENERAL, f->color->image, VK_IMAGE_LAYOUT_GENERAL, 1, &q);
    }
    vk_full_barrier(cb);  // (the copy back before the tone-map reads it)
    return true;
}

static void pt_reset(void) {}  // (no history)

static void pt_shutdown(void) {}  // (its image stays until the process ends: see mp4_upscale_shutdown)

static const Mp4UpscaleProvider passthrough = {"passthrough", pt_supported, pt_create, pt_evaluate, pt_reset, pt_shutdown, false};

// ================================================================== DLAA (PERF2-09d): NVIDIA DLSS at 1x
// The HDR scene, its depth and the camera motion vectors go to DLSS (mp4_ngx_bridge.dll, through mp4_ngx_loader.c)
// with the jitter the scene was drawn with; its output (RGBA16F, the render extent) is blitted back into the scene
// image, which the game's tone-map then reads as before. NGX records into a secondary command buffer of its own:
// the frame's commands go through the recorder thread (record.h), so NGX cannot record into the frame's own.
// History reset: first frame and extent / image changes (mp4_upscale_frame), camera cuts and frames without camera
// motion (09b), and a skipped frame.
static struct {
    TexBackend out;                  // DLSS's output, exact extent or the verified 1:1 envelope
    VkCommandPool pool[4];
    VkCommandBuffer buf[4];
    uint64_t seq[4];
    int k;
    bool flip_x, flip_y, checked;
    uint32_t preset;
    uint64_t evaluated, no_motion, jittered;
} dl;

#include "mp4_dlaa_pad.h"

static bool dl_supported(const char **why) {
    const char *opt = getenv("MP4_DLAA_PAD");
    pad.enabled = !opt || !*opt || !strcmp(opt, "1");
    const char *e = getenv("MP4_DLAA_JITTER_FLIP");
    if (e && *e && strcmp(e, "0")) {
        dl.flip_y = !strcmp(e, "1") || strchr(e, 'y') || strchr(e, 'Y');
        dl.flip_x = strchr(e, 'x') || strchr(e, 'X');
    }
    const char *p = getenv("MP4_DLAA_PRESET");
    if (p && *p) {
        char c = (char)(p[0] & ~0x20);
        dl.preset = c >= 'A' && c <= 'O' ? (uint32_t)(c - 'A' + 1) : (uint32_t)atoi(p);
        if (dl.preset > 15) dl.preset = 0;
    }
    return mp4_ngx_load(why);
}

static bool dl_exact(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why);

static bool dl_create(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (!mp4_ngx_ready(why)) return false;
    if (f->output_w != f->render_w || f->output_h != f->render_h) { *why = "DLAA is 1x only"; return false; }
    if (!dl.checked) {
        VkFormatProperties o, s;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R16G16B16A16_SFLOAT, &o);
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f->color->format, &s);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
        if ((o.optimalTilingFeatures & need) != need) { *why = "RGBA16F can't be DLSS's output on this GPU"; return false; }
        if (!(s.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) { *why = "the scene's format can't be blitted into on this GPU"; return false; }
        dl.checked = true;
        LOG("[mp4-dlaa] DLAA on the HDR scene: jitter told to DLSS %s, preset %s%c\n",
            dl.flip_x && dl.flip_y ? "negated in x and y" : dl.flip_y ? "negated in y" : dl.flip_x ? "negated in x" : "as drawn",
            dl.preset ? "" : "NGX default", dl.preset ? (char)('A' + dl.preset - 1) : ' ');
    }
    return pad.enabled || dl_exact(cb, f, why);
}

static bool dl_exact(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (dl.out.image && dl.out.width == f->render_w && dl.out.height == f->render_h) return true;
    if (dl.out.image) vk_views_forget(&dl.out), vk_defer_image(dl.out.image, dl.out.mem);
    memset(&dl.out, 0, sizeof dl.out);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                            .extent = {f->render_w, f->render_h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &dl.out.image, &dl.out.mem, NULL) != VK_SUCCESS) {
        memset(&dl.out, 0, sizeof dl.out);
        *why = "its output image could not be allocated";
        return false;
    }
    dl.out.format = VK_FORMAT_R16G16B16A16_SFLOAT; dl.out.width = f->render_w; dl.out.height = f->render_h; dl.out.depth = 1;
    dl.out.layers = 1; dl.out.levels = 1; dl.out.samples = 1; dl.out.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    dl.out.base_type = VK_IMAGE_VIEW_TYPE_2D; dl.out.usage = usage; dl.out.storage = true;
    vk_image_init_layout(cb, dl.out.image, dl.out.aspect);
    return true;
}

// A secondary command buffer for NGX to record into, recorded on this thread (as exec.c fsr2_cmd)
static VkCommandBuffer dl_cmd(void) {
    int k = dl.k = (dl.k + 1) & 3;
    if (!dl.pool[k]) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = g_vk.qfam};
        if (vkCreateCommandPool(g_vk.dev, &pi, NULL, &dl.pool[k]) != VK_SUCCESS) { dl.pool[k] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = dl.pool[k],
                                          .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1};
        if (vkAllocateCommandBuffers(g_vk.dev, &ai, &dl.buf[k]) != VK_SUCCESS) return VK_NULL_HANDLE;
    } else {
        if (dl.seq[k] > vk_completed_seq()) vk_wait_seq(dl.seq[k]);
        if (vkResetCommandPool(g_vk.dev, dl.pool[k], 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    dl.seq[k] = vk_pending_seq();
    VkCommandBufferInheritanceInfo ii = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, .pInheritanceInfo = &ii};
    if (vkBeginCommandBuffer(dl.buf[k], &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    return dl.buf[k];
}

static bool dl_evaluate(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    Mp4UpscaleFrame input = *f;
    bool was_active = pad.active;
    if (pad.cooldown) --pad.cooldown;
    if (pad.active && pad.retry_reset) {
        // A failed view, command buffer or dispatch gets the original path next frame.
        pad_release();
        pad.cooldown = 120;
    }
    if (pad.enabled && !pad.cooldown && pad_prepare(cb, f)) {
        pad.active = true;
        if (f->render_w != dl.out.width || f->render_h != dl.out.height) {
            pad_copy(cb, &input);
            ++pad.copied;
        } else ++pad.direct;
    } else {
        if (pad.enabled && !pad.cooldown) {
            pad_release();
            pad.cooldown = 120;
            LOG("[dlaa-pad] exact DLAA at %ux%u, pressure %d\n", f->render_w, f->render_h, pad.pressure);
        }
        if (pad.enabled && !dl_exact(cb, f, why)) { pad.retry_reset = true; return false; }
    }
    input.reset |= was_active != pad.active || pad.retry_reset;
    pad.retry_reset = pad.enabled;  // cleared only after a successful evaluation
    if (!f->mv) { *why = "no motion vector image"; return false; }
    static const VkComponentMapping id = {0};
    VkImageView cv = vk_image_view(input.color, VK_IMAGE_VIEW_TYPE_2D, input.color->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView zv = vk_image_view(input.depth, VK_IMAGE_VIEW_TYPE_2D, input.depth->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView mv = vk_image_view(input.mv, VK_IMAGE_VIEW_TYPE_2D, input.mv->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView ov = vk_image_view(&dl.out, VK_IMAGE_VIEW_TYPE_2D, dl.out.format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!cv || !zv || !mv || !ov) { *why = "an image view for DLSS could not be made"; return false; }
    VkCommandBuffer sec = dl_cmd();
    if (!sec) { *why = "no command buffer for NGX"; return false; }
    Mp4NgxEval e = {.cmd = sec,
                    .color_image = input.color->image, .color_view = cv, .color_format = (uint32_t)input.color->format,
                    .color_w = input.color->width, .color_h = input.color->height,
                    .depth_image = input.depth->image, .depth_view = zv, .depth_format = (uint32_t)input.depth->format,
                    .depth_w = input.depth->width, .depth_h = input.depth->height,
                    .mv_image = input.mv->image, .mv_view = mv, .mv_format = (uint32_t)input.mv->format,
                    .mv_w = input.mv->width, .mv_h = input.mv->height,
                    .out_image = dl.out.image, .out_view = ov, .out_format = (uint32_t)dl.out.format,
                    .out_w = dl.out.width, .out_h = dl.out.height,
                    .render_w = input.render_w, .render_h = input.render_h,
                    .jitter_x = dl.flip_x ? -input.jitter_x : input.jitter_x, .jitter_y = dl.flip_y ? -input.jitter_y : input.jitter_y,
                    .frame_ms = input.dt_ms, .reset = input.reset || !input.mv_valid, .preset = dl.preset,
                    .tag = vk_pending_seq(), .done_tag = vk_completed_seq()};
    vk_full_barrier(cb);  // (the scene, its depth and the motion vectors written before NGX reads them)
    bool ok = mp4_ngx_evaluate(&e);
    // (always executed: a feature NGX made in it this frame must be initialised even if the evaluation failed)
    if (vkEndCommandBuffer(sec) != VK_SUCCESS) { *why = "NGX's command buffer could not be ended"; return false; }
    rec_CmdExecuteCommands(cb, 1, &sec);
    if (!ok) { *why = "DLSS evaluation failed (see the [mp4-dlaa] lines)"; return false; }
    vk_full_barrier(cb);  // (DLSS's output before the blit reads it)
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)f->render_w, (int32_t)f->render_h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)f->render_w, (int32_t)f->render_h, 1}}};
    rec_CmdBlitImage(cb, dl.out.image, VK_IMAGE_LAYOUT_GENERAL, f->color->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    vk_full_barrier(cb);  // (the scene rewritten before the tone-map reads it)
    pad.retry_reset = false;
    dl.evaluated++;
    dl.no_motion += !f->mv_valid;
    dl.jittered += f->jitter_x != 0 || f->jitter_y != 0;
    return true;
}

static void dl_reset(void) {}  // (the reset goes with the evaluation: Mp4NgxEval.reset)

static void dl_shutdown(void) {
    if (pad.enabled)
        LOG("[dlaa-pad] direct %llu copied %llu allocated %llu retired %llu peak %llu bytes\n",
            (unsigned long long)pad.direct, (unsigned long long)pad.copied, (unsigned long long)pad.allocations,
            (unsigned long long)pad.drops, (unsigned long long)pad.peak);
    if (dl.evaluated || dl.out.image)
        LOG("[mp4-dlaa] at exit: %llu frames resolved, %llu of them jittered, %llu without camera motion (history reset)\n",
            (unsigned long long)dl.evaluated, (unsigned long long)dl.jittered, (unsigned long long)dl.no_motion);
    // (the output image, the command pools and NGX with its features stay until the process ends: see mp4_upscale_shutdown)
}

static const Mp4UpscaleProvider dlaa = {"dlaa", dl_supported, dl_create, dl_evaluate, dl_reset, dl_shutdown, true};

// ================================================================== FSR 2 (PERF2-10a) and FSR 3 (PERF2-10b): AMD FSR at 1x
// As DLAA: the HDR scene, its depth, the motion vectors (camera and movers, 09b / 09e) and the jitter the scene was
// drawn with go to FSR; its output (RGBA16F, the render extent) is blitted back into the scene image before the game's
// tone-map. FSR records into a secondary command buffer of its own (the frame's commands go through the recorder,
// record.h). The camera's near / far planes and field of view come from the camera solve (mp4cam_lens).
// fsr2: AMD FSR 2 built into the executable (mp4_fsr2.cpp: no DLL, any GPU).
// fsr3: AMD FSR 3.1 (FSR 4 where AMD's runtime has it for the GPU) through AMD's FSR SDK 2.4 runtime DLLs next to the
//       executable (mp4_ffx.cpp), with the same inputs; MP4_FSR3_VERSION / MP4_FSR3_DEBUG: see mp4_ffx.h.
// MP4_FSR2_JITTER_FLIP / MP4_FSR3_JITTER_FLIP=y|x|xy negate the jitter FSR is told (a test switch);
// MP4_FSR2_SHARPNESS / MP4_FSR3_SHARPNESS=0..1 turn on its sharpening (default off).
typedef struct FsState {
    const char *tag, *label, *flip_env, *sharp_env;  // log prefix, name in the log, the two switches
    bool v3;                                         // FSR 3 (AMD's runtime), not the built-in FSR 2
    TexBackend out;
    VkCommandPool pool[4];
    VkCommandBuffer buf[4];
    uint64_t seq[4];
    int k;
    bool flip_x, flip_y, checked, sharp_env_set;
    float sharpness;
    uint64_t evaluated, no_motion, jittered, no_lens;
} FsState;
static FsState fs = {.tag = "[mp4-fsr2]", .label = "FSR 2", .flip_env = "MP4_FSR2_JITTER_FLIP", .sharp_env = "MP4_FSR2_SHARPNESS"};
static FsState f3 = {.tag = "[mp4-fsr3]", .label = "FSR 3", .flip_env = "MP4_FSR3_JITTER_FLIP", .sharp_env = "MP4_FSR3_SHARPNESS",
                     .v3 = true};

static bool fx_supported(FsState *s, const char **why) {
    const char *e = getenv(s->flip_env);
    if (e && *e && strcmp(e, "0")) {
        s->flip_y = !strcmp(e, "1") || strchr(e, 'y') || strchr(e, 'Y');
        s->flip_x = strchr(e, 'x') || strchr(e, 'X');
    }
    const char *p = getenv(s->sharp_env);
    s->sharp_env_set = (p && *p);
    s->sharpness = s->sharp_env_set ? (float)atof(p) : (float)g_settings.mp4_fsr_sharpness / 100.0f;
    if (!(s->sharpness > 0)) s->sharpness = 0;
    if (s->sharpness > 1) s->sharpness = 1;
    if (s->v3) return mp4_ffx_load(why);  // (AMD's DLLs: the GPU's upscalers are asked at the first frame)
    (void)why;
    return true;  // (FSR 2 is built in; the device's formats are checked at the first frame)
}

static bool fx_create(FsState *s, VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (f->output_w != f->render_w || f->output_h != f->render_h) { *why = s->v3 ? "FSR 3 runs at 1x here" : "FSR 2 runs at 1x here"; return false; }
    if (!s->checked) {
        VkFormatProperties o, c;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R16G16B16A16_SFLOAT, &o);
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f->color->format, &c);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
        if ((o.optimalTilingFeatures & need) != need) { *why = s->v3 ? "RGBA16F can't be FSR 3's output on this GPU" : "RGBA16F can't be FSR 2's output on this GPU"; return false; }
        if (!(c.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) { *why = "the scene's format can't be blitted into on this GPU"; return false; }
        if (s->v3 && !mp4_ffx_pick(g_vk.phys, g_vk.dev, why)) return false;
        s->checked = true;
        LOG("%s %s on the HDR scene: jitter told to %s %s, sharpening %s%.2f\n", s->tag, s->label, s->label,
            s->flip_x && s->flip_y ? "negated in x and y" : s->flip_y ? "negated in y" : s->flip_x ? "negated in x" : "as drawn",
            s->sharpness > 0 ? "" : "off ", s->sharpness);
    }
    if (s->out.image && s->out.width == f->render_w && s->out.height == f->render_h) return true;
    if (s->out.image) vk_views_forget(&s->out), vk_defer_image(s->out.image, s->out.mem);
    memset(&s->out, 0, sizeof s->out);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                            .extent = {f->render_w, f->render_h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &s->out.image, &s->out.mem, NULL) != VK_SUCCESS) {
        memset(&s->out, 0, sizeof s->out);
        *why = "its output image could not be allocated";
        return false;
    }
    s->out.format = VK_FORMAT_R16G16B16A16_SFLOAT; s->out.width = f->render_w; s->out.height = f->render_h; s->out.depth = 1;
    s->out.layers = 1; s->out.levels = 1; s->out.samples = 1; s->out.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    s->out.base_type = VK_IMAGE_VIEW_TYPE_2D; s->out.usage = usage; s->out.storage = true;
    vk_image_init_layout(cb, s->out.image, s->out.aspect);
    return true;
}

// A secondary command buffer for FSR to record into, recorded on this thread (as dl_cmd)
static VkCommandBuffer fx_cmd(FsState *s) {
    int k = s->k = (s->k + 1) & 3;
    if (!s->pool[k]) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = g_vk.qfam};
        if (vkCreateCommandPool(g_vk.dev, &pi, NULL, &s->pool[k]) != VK_SUCCESS) { s->pool[k] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool[k],
                                          .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1};
        if (vkAllocateCommandBuffers(g_vk.dev, &ai, &s->buf[k]) != VK_SUCCESS) return VK_NULL_HANDLE;
    } else {
        if (s->seq[k] > vk_completed_seq()) vk_wait_seq(s->seq[k]);
        if (vkResetCommandPool(g_vk.dev, s->pool[k], 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    s->seq[k] = vk_pending_seq();
    VkCommandBufferInheritanceInfo ii = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, .pInheritanceInfo = &ii};
    if (vkBeginCommandBuffer(s->buf[k], &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    return s->buf[k];
}

static void fs_wait(uint64_t tag) { vk_wait_seq(tag); }

static bool fx_evaluate(FsState *s, VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) {
    if (!s->out.image) { *why = "not created"; return false; }
    if (!f->mv) { *why = "no motion vector image"; return false; }
    VkImageView cv = VK_NULL_HANDLE, zv = VK_NULL_HANDLE, mv = VK_NULL_HANDLE, ov = VK_NULL_HANDLE;
    if (!s->v3) {  // (FSR 2 is given views; AMD's runtime makes its own)
        static const VkComponentMapping id = {0};
        cv = vk_image_view(f->color, VK_IMAGE_VIEW_TYPE_2D, f->color->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        zv = vk_image_view(f->depth, VK_IMAGE_VIEW_TYPE_2D, f->depth->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
        mv = vk_image_view(f->mv, VK_IMAGE_VIEW_TYPE_2D, f->mv->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        ov = vk_image_view(&s->out, VK_IMAGE_VIEW_TYPE_2D, s->out.format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!cv || !zv || !mv || !ov) { *why = "an image view for FSR 2 could not be made"; return false; }
    }
    float zn = 0.1f, zf = 10000.0f, fov = 1.0f;
    if (!mp4cam_lens(&zn, &zf, &fov)) s->no_lens++;
    VkCommandBuffer sec = fx_cmd(s);
    if (!sec) { *why = s->v3 ? "no command buffer for FSR 3" : "no command buffer for FSR 2"; return false; }
    float live_sharp = s->sharp_env_set ? s->sharpness : ((float)g_settings.mp4_fsr_sharpness / 100.0f);
    if (!(live_sharp > 0.0f)) live_sharp = 0.0f;
    if (live_sharp > 1.0f) live_sharp = 1.0f;
    Mp4Fsr2Eval e = {.cmd = sec,
                     .color = f->color->image, .depth = f->depth->image, .mv = f->mv->image, .out = s->out.image,
                     .color_view = cv, .depth_view = zv, .mv_view = mv, .out_view = ov,
                     .color_format = f->color->format, .depth_format = f->depth->format, .mv_format = f->mv->format, .out_format = s->out.format,
                     .color_w = f->color->width, .color_h = f->color->height, .depth_w = f->depth->width, .depth_h = f->depth->height,
                     .mv_w = f->mv->width, .mv_h = f->mv->height, .out_w = s->out.width, .out_h = s->out.height,
                     .render_w = f->render_w, .render_h = f->render_h,
                     .jitter_x = s->flip_x ? -f->jitter_x : f->jitter_x, .jitter_y = s->flip_y ? -f->jitter_y : f->jitter_y,
                     .dt_ms = f->dt_ms > 1 && f->dt_ms < 100 ? f->dt_ms : 16.7f, .near_z = zn, .far_z = zf, .fov_y = fov,
                     .sharpness = live_sharp, .reset = f->reset || !f->mv_valid,
                     .tag = vk_pending_seq(), .done_tag = vk_completed_seq(), .wait = fs_wait};
    vk_full_barrier(cb);  // (the scene, its depth and the motion vectors written before FSR reads them)
    bool ok = s->v3 ? mp4_ffx_evaluate(g_vk.phys, g_vk.dev, &e, why) : mp4_fsr2_evaluate(g_vk.phys, g_vk.dev, &e, why);
    // (always executed, even when nothing was recorded: the command buffer was begun)
    if (vkEndCommandBuffer(sec) != VK_SUCCESS) { *why = s->v3 ? "FSR 3's command buffer could not be ended" : "FSR 2's command buffer could not be ended"; return false; }
    rec_CmdExecuteCommands(cb, 1, &sec);
    if (!ok) return false;
    vk_full_barrier(cb);  // (FSR's output before the blit reads it)
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)f->render_w, (int32_t)f->render_h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)f->render_w, (int32_t)f->render_h, 1}}};
    rec_CmdBlitImage(cb, s->out.image, VK_IMAGE_LAYOUT_GENERAL, f->color->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    vk_full_barrier(cb);  // (the scene rewritten before the tone-map reads it)
    s->evaluated++;
    s->no_motion += !f->mv_valid;
    s->jittered += f->jitter_x != 0 || f->jitter_y != 0;
    return true;
}

static void fx_shutdown(FsState *s) {
    if (s->evaluated || s->out.image)
        LOG("%s at exit: %llu frames resolved, %llu of them jittered, %llu without camera motion (history reset), "
            "%llu without the camera's planes (defaults)\n", s->tag, (unsigned long long)s->evaluated, (unsigned long long)s->jittered,
            (unsigned long long)s->no_motion, (unsigned long long)s->no_lens);
    if (s->v3) mp4_ffx_log_totals();
    else mp4_fsr2_log_totals();
    // (the output image, the command pools and the FSR contexts stay until the process ends: see mp4_upscale_shutdown)
}

// (the reset goes with the dispatch: Mp4Fsr2Eval.reset)
static bool fs_supported(const char **why) { return fx_supported(&fs, why); }
static bool fs_create(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) { return fx_create(&fs, cb, f, why); }
static bool fs_evaluate(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) { return fx_evaluate(&fs, cb, f, why); }
static void fs_reset(void) {}
static void fs_shutdown(void) { fx_shutdown(&fs); }
static const Mp4UpscaleProvider fsr2_prov = {"fsr2", fs_supported, fs_create, fs_evaluate, fs_reset, fs_shutdown, true};

static bool f3_supported(const char **why) { return fx_supported(&f3, why); }
static bool f3_create(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) { return fx_create(&f3, cb, f, why); }
static bool f3_evaluate(VkCommandBuffer cb, const Mp4UpscaleFrame *f, const char **why) { return fx_evaluate(&f3, cb, f, why); }
static void f3_shutdown(void) { fx_shutdown(&f3); }
static const Mp4UpscaleProvider fsr3_prov = {"fsr3", f3_supported, f3_create, f3_evaluate, fs_reset, f3_shutdown, true};

// ================================================================== selection, frames, fallback, logging
// DLSS Super Resolution (PERF2-09, parked) is named so a request for it is logged, and falls back.
static const Mp4UpscaleProvider *const providers[MP4_UPSCALE_COUNT] = {[MP4_UPSCALE_PASSTHROUGH] = &passthrough,
                                                                        [MP4_UPSCALE_DLAA] = &dlaa, [MP4_UPSCALE_FSR2] = &fsr2_prov,
                                                                        [MP4_UPSCALE_FSR31] = &fsr3_prov};

static int boot_kind = -1;
static bool env_override;
static int requested = -1;
static const Mp4UpscaleProvider *prov;
static bool fell_back, created;
static _Atomic bool quitting;  // (mp4_upscale_shutdown: frames after it stay native)
// AUD01-005: the F1 menu (UI thread) asks for the effective name while the render thread evaluates a frame; a change of
// the setting switched prov / created / fell_back under the render thread's feet (a NULL provider called). Everything
// that reads or switches the provider holds this lock (the providers never call back into these functions).
static pthread_mutex_t up_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t fail_streak;  // (AUD01-018: DLAA evaluations failed in a row; a few are skipped, not fatal)
#define DLAA_FAIL_TOLERANCE 30
static uint32_t c_rw, c_rh, c_ow, c_oh;
static VkFormat c_fmt;
static VkImage c_color;
static uint64_t c_frame = ~0ull, ok_frame = ~0ull;
static struct { uint64_t frames, evaluated, resets, missed, extent_changes, image_changes; } totals;
static struct { const char *why; uint64_t n; } misses[8];

static Mp4UpscaleKind setting_to_kind(int s) {
    switch (s) {
    case MP4_TAA_DLAA: return MP4_UPSCALE_DLAA;
    case MP4_TAA_FSR2: return MP4_UPSCALE_FSR2;
    case MP4_TAA_FSR31: return MP4_UPSCALE_FSR31;
    default: return MP4_UPSCALE_NATIVE;
    }
}

static void fall_back(const char *why) {
    if (fell_back) return;
    fell_back = true;
    int r = requested >= 0 && requested < MP4_UPSCALE_COUNT ? requested : MP4_UPSCALE_NATIVE;
    LOG("[mp4-upscale] requested %s, effective native: %s\n", kind_name[r], why ? why : "unknown");
}

#ifdef _WIN32
static bool mp4_dll_next_to_exe(const wchar_t *name) {
    wchar_t p[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, p, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    while (n > 0 && p[n - 1] != L'\\' && p[n - 1] != L'/') n--;
    p[n] = 0;
    wcscat(p, name);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}
#endif

// REL-01C: the optional module the player sets up in the launcher (tools/mp4inspect/mp4_dlaa_module.py): both files or none
static bool dlaa_module_present(void) {
#ifdef _WIN32
    return mp4_dll_next_to_exe(L"mp4_ngx_bridge.dll") && mp4_dll_next_to_exe(L"nvngx_dlss.dll");
#else
    return false;
#endif
}

Mp4UpscaleKind mp4_upscale_boot_kind(void) {
    if (boot_kind >= 0) return (Mp4UpscaleKind)boot_kind;
    boot_kind = MP4_UPSCALE_NATIVE;
    const char *e = getenv("MP4_UPSCALE");
    if (e && *e) {
        env_override = true;
        for (int k = 0; k < MP4_UPSCALE_COUNT; k++) if (!strcmp(e, kind_name[k])) boot_kind = k;
        if (!strcmp(e, "fsr31") || !strcmp(e, "fsr3")) boot_kind = MP4_UPSCALE_FSR31;
        if (boot_kind == MP4_UPSCALE_NATIVE && strcmp(e, "native") && strcmp(e, "0"))
            LOG("[mp4-upscale] MP4_UPSCALE=%s is not a provider: native\n", e);
    } else {
        env_override = false;
        boot_kind = (int)setting_to_kind(g_settings.mp4_upscale);
        // DLAA saved, but its module isn't there: a plain Native start. The setting is kept, so DLAA runs from the first
        // start after the module is set up (mp4_upscale_needs_restart says so until then).
        if (boot_kind == MP4_UPSCALE_DLAA && !dlaa_module_present()) {
            boot_kind = MP4_UPSCALE_NATIVE;
            LOG("[mp4-upscale] requested dlaa, effective native: the optional DLAA module isn't installed\n");
        }
    }
    return (Mp4UpscaleKind)boot_kind;
}

bool mp4_upscale_boot_is_fsr31(void) {
    return mp4_upscale_boot_kind() == MP4_UPSCALE_FSR31;
}

bool mp4_upscale_env_override(void) {
    (void)mp4_upscale_boot_kind();
    return env_override;
}

bool mp4_upscale_needs_restart(int setting_mode) {
    Mp4UpscaleKind bk = mp4_upscale_boot_kind();
    if (env_override) return false;
    Mp4UpscaleKind want = setting_to_kind(setting_mode);
    if (want == MP4_UPSCALE_DLAA && bk != MP4_UPSCALE_DLAA) return true;
    if (want == MP4_UPSCALE_FSR31 && bk != MP4_UPSCALE_FSR31) return true;
    return false;
}

// Non-invasive check for UI status text: checks companion DLLs and GPU vendor without loading DLLs during Native sessions.
bool mp4_upscale_provider_available(int setting_mode, char *reason, size_t cap) {
    if (reason && cap) reason[0] = 0;
    if (setting_mode == MP4_TAA_NATIVE || setting_mode == MP4_TAA_FSR2) return true;
#ifdef _WIN32
    if (setting_mode == MP4_TAA_DLAA) {
        if (g_gpu_vendor && g_gpu_vendor != 0x10de) {
            if (reason && cap) snprintf(reason, cap, "Requires an RTX graphics card.");
            return false;
        }
        if (!dlaa_module_present()) {
            if (reason && cap) snprintf(reason, cap, "Needs the optional DLAA module: launcher > Settings > Video > Set up...");
            return false;
        }
        return true;
    }
    if (setting_mode == MP4_TAA_FSR31) {
        if (!mp4_dll_next_to_exe(L"amd_fidelityfx_loader_vk.dll") || !mp4_dll_next_to_exe(L"amd_fidelityfx_upscaler_vk.dll")) {
            if (reason && cap) snprintf(reason, cap, "Missing AMD FidelityFX Vulkan DLLs next to mp4recomp.exe.");
            return false;
        }
        return true;
    }
#else
    if (reason && cap) snprintf(reason, cap, "Windows-only in this build.");
    return false;
#endif
    return true;
}

static void activate_kind(Mp4UpscaleKind want, bool initial) {
    requested = (int)want;
    fell_back = false;
    fail_streak = 0;
    created = false;
    c_frame = ~0ull;
    ok_frame = ~0ull;
    prov = NULL;
    if (want == MP4_UPSCALE_NATIVE) {
        if (!initial) LOG("[mp4-upscale] switched -> native\n");
        return;
    }
    const char *p = getenv("MP4_UPSCALE_PROOF");
    pt_proof = want == MP4_UPSCALE_PASSTHROUGH && p && strcmp(p, "0");
    prov = providers[want];
    const char *why = "not available in this build";
    if (!prov || !prov->supported(&why)) fall_back(why);
    else LOG("[mp4-upscale] %s %s, effective %s%s (waiting for the scene and tone-map passes)\n",
             initial ? "requested" : "switched to", kind_name[want], prov->name, pt_proof ? " with the proof mark" : "");
}

static Mp4UpscaleKind requested_locked(void) {
    Mp4UpscaleKind bk = mp4_upscale_boot_kind();
    Mp4UpscaleKind want = bk;
    if (!env_override) {
        Mp4UpscaleKind s = setting_to_kind(g_settings.mp4_upscale);
        // DLAA and FSR 3.1 require startup Vulkan instance/device extensions; stay Native until restart if not booted for them.
        if ((s == MP4_UPSCALE_DLAA && bk != MP4_UPSCALE_DLAA) ||
            (s == MP4_UPSCALE_FSR31 && bk != MP4_UPSCALE_FSR31))
            want = MP4_UPSCALE_NATIVE;
        else
            want = s;
    }
    if (requested < 0) activate_kind(want, true);
    else if ((Mp4UpscaleKind)requested != want) activate_kind(want, false);
    return (Mp4UpscaleKind)requested;
}
static Mp4UpscaleKind effective_locked(void) {
    Mp4UpscaleKind k = requested_locked();
    return (k != MP4_UPSCALE_NATIVE && !fell_back && prov && !atomic_load_explicit(&quitting, memory_order_acquire)) ? k
                                                                                                                  : MP4_UPSCALE_NATIVE;
}
static bool active_locked(void) { return effective_locked() != MP4_UPSCALE_NATIVE; }

Mp4UpscaleKind mp4_upscale_requested(void) {
    pthread_mutex_lock(&up_mx);
    Mp4UpscaleKind k = requested_locked();
    pthread_mutex_unlock(&up_mx);
    return k;
}

Mp4UpscaleKind mp4_upscale_effective_kind(void) {
    pthread_mutex_lock(&up_mx);
    Mp4UpscaleKind k = effective_locked();
    pthread_mutex_unlock(&up_mx);
    return k;
}

const char *mp4_upscale_effective_name(void) {
    switch (mp4_upscale_effective_kind()) {
    case MP4_UPSCALE_DLAA: return "DLAA (1x)";
    case MP4_UPSCALE_FSR2: return "AMD FSR 2 (1x)";
    case MP4_UPSCALE_FSR31: return "AMD FSR 3.1 (1x)";
    case MP4_UPSCALE_PASSTHROUGH: return "Passthrough";
    default: return "Native";
    }
}

bool mp4_upscale_active(void) {
    return mp4_upscale_effective_kind() != MP4_UPSCALE_NATIVE;
}
static void missed_locked(uint64_t frame, const char *why);

static void log_stats(const char *when) {
    char miss[256] = "";
    size_t o = 0;
    for (int i = 0; i < 8 && misses[i].why && o < sizeof miss; i++)
        o += (size_t)snprintf(miss + o, sizeof miss - o, "%s%s %llu", i ? ", " : "", misses[i].why, (unsigned long long)misses[i].n);
    LOG("[mp4-upscale] %s: %s, %llu frames, %llu evaluated, %llu resets, %llu missed%s%s%s, render %ux%u -> %ux%u, extent changes %llu, "
        "scene image changes %llu\n", when, fell_back ? "native (fell back)" : prov ? prov->name : "native",
        (unsigned long long)totals.frames, (unsigned long long)totals.evaluated, (unsigned long long)totals.resets,
        (unsigned long long)totals.missed, o ? " (" : "", miss, o ? ")" : "", c_rw, c_rh, c_ow, c_oh,
        (unsigned long long)totals.extent_changes, (unsigned long long)totals.image_changes);
}

void mp4_upscale_missed(uint64_t frame, const char *why) {
    pthread_mutex_lock(&up_mx);
    if (active_locked()) missed_locked(frame, why);
    pthread_mutex_unlock(&up_mx);
}
static void missed_locked(uint64_t frame, const char *why) {
    totals.missed++;
    for (int i = 0; i < 8; i++) {
        if (misses[i].why == why) { misses[i].n++; return; }
        if (!misses[i].why) {
            misses[i].why = why, misses[i].n = 1;
            LOG("[mp4-upscale] frame %llu stays native: %s (first time; counted in the stats)\n", (unsigned long long)frame, why);
            return;
        }
    }
}

static bool frame_locked(VkCommandBuffer cb, Mp4UpscaleFrame *f);
bool mp4_upscale_frame(VkCommandBuffer cb, Mp4UpscaleFrame *f) {
    // AUD01-018: the frame interval (nothing set it: DLAA was told 0 ms, FSR always 16.7)
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    if (!(f->dt_ms > 0)) {
        float dt = last_ns ? (float)((now - last_ns) / 1e6) : 16.7f;
        f->dt_ms = dt < 1 ? 1 : dt > 250 ? 250 : dt;
    }
    last_ns = now;
    pthread_mutex_lock(&up_mx);
    bool ok = frame_locked(cb, f);
    pthread_mutex_unlock(&up_mx);
    return ok;
}
static bool frame_locked(VkCommandBuffer cb, Mp4UpscaleFrame *f) {
    if (!active_locked() || !f->color || !f->depth || !f->render_w || !f->render_h) return false;
    totals.frames++;
    const char *why = NULL;
    bool size = !created || f->render_w != c_rw || f->render_h != c_rh || f->output_w != c_ow || f->output_h != c_oh ||
                f->color->format != c_fmt;
    if (created && (f->render_w != c_rw || f->render_h != c_rh)) {
        totals.extent_changes++;
        if (totals.extent_changes <= 8)
            LOG("[mp4-upscale] frame %llu: render extent %ux%u -> %ux%u\n", (unsigned long long)f->frame, c_rw, c_rh, f->render_w, f->render_h);
    }
    if (created && f->color->image != c_color) {
        totals.image_changes++;
        if (totals.image_changes <= 4) LOG("[mp4-upscale] frame %llu: the scene image changed\n", (unsigned long long)f->frame);
    }
    f->reset = f->reset || size || f->color->image != c_color || c_frame + 1 != f->frame;  // (f->reset: a camera cut, PERF2-09b)
    if (size) {
        if (!prov->create(cb, f, &why)) { fall_back(why); return false; }
        if (!created)
            LOG("[mp4-upscale] %s from frame %llu: scene %ux%u format %d (render %ux%u -> output %ux%u), depth %ux%u format %d, "
                "tone-map target %ux%u\n", prov->name, (unsigned long long)f->frame, f->color->width, f->color->height, (int)f->color->format,
                f->render_w, f->render_h, f->output_w, f->output_h, f->depth->width, f->depth->height, (int)f->depth->format,
                f->tonemap_w, f->tonemap_h);
        created = true;
        c_rw = f->render_w, c_rh = f->render_h, c_ow = f->output_w, c_oh = f->output_h, c_fmt = f->color->format;
    }
    if (f->reset) totals.resets++, prov->reset();
    c_color = f->color->image;
    c_frame = f->frame;
    if (!prov->evaluate(cb, f, &why)) {
        // AUD01-018 (host side; the NGX bridge is unchanged): DLAA keeps a few features, one per render extent, and
        // has none free while the GPU still uses them all (dynamic resolution stepping quickly) - that frame stays
        // native instead of DLAA going off for the session. Only a run of failures falls back.
        if (prov == &dlaa && ++fail_streak < DLAA_FAIL_TOLERANCE) {
            missed_locked(f->frame, "DLAA evaluation failed (tried again next frame)");
            return false;
        }
        if (prov == &dlaa && pad.active) pad_release();
        fall_back(why);
        return false;
    }
    fail_streak = 0;
    ok_frame = f->frame;
    totals.evaluated++;
    if (totals.evaluated == 60 || totals.evaluated % 1800 == 0) log_stats("stats");
    return true;
}

static float halton(uint32_t i, uint32_t base) {
    float f = 1, r = 0;
    while (i > 0) f /= (float)base, r += f * (float)(i % base), i /= base;
    return r;
}

bool mp4_upscale_jitter(uint64_t frame, float *x, float *y) {
    *x = *y = 0;
    pthread_mutex_lock(&up_mx);
    bool on = active_locked() && prov && prov->jitters && ok_frame != ~0ull && ok_frame + 1 == frame;
    pthread_mutex_unlock(&up_mx);
    if (!on) return false;
    static uint32_t index;
    uint32_t i = index++ % 8 + 1;  // (8 phases: DLSS's guide for 1x; FSR's own count at 1x, 8 x ratio^2, is 8 too)
    *x = halton(i, 2) - 0.5f;
    *y = halton(i, 3) - 0.5f;
    return true;
}

// At quit (device.c backend_quit) the totals are logged and nothing is freed. With the recorder thread off (the default)
// the game's thread still translates and submits its frames while backend_quit runs: a frame recorded with NGX's
// command buffer before this point can be submitted after it. Freeing the pools and NGX here crashed the driver in that
// submission (134, 09d-dlaa-flip: c0000005 in vkQueueSubmit2 after "NGX shut down"). The process ends without a GPU
// teardown anyway (device.c quick_exit_handler), so everything simply stays; frames after this one stay native.
void mp4_upscale_shutdown(void) {
    pthread_mutex_lock(&up_mx);
    if (requested > MP4_UPSCALE_NATIVE) {
        atomic_store_explicit(&quitting, true, memory_order_release);
        log_stats("at exit");
        mp4cam_log_totals("at exit");
        if (prov) prov->shutdown();
    }
    pthread_mutex_unlock(&up_mx);
}

// Reboot (Quit to Start Screen -> Play): textures from the previous boot were released, so drop frame/image history.
RT_ON_RESET(mp4_upscale_reboot_reset) {
    pthread_mutex_lock(&up_mx);
    c_color = VK_NULL_HANDLE;
    c_frame = ~0ull;
    ok_frame = ~0ull;
    fail_streak = 0;
    if (prov) prov->reset();
    pthread_mutex_unlock(&up_mx);
}
