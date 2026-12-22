// PERF2-10a: AMD FSR 2 for MP4's HDR scene at 1x (mp4_fsr2.h). Its shaders come from fsr2_shaders.cpp (GLSL compiled
// once per permutation with shaderc, then kept), as for the Z-A wrapper fsr2.cpp, which this file leaves alone.
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <wchar.h>
#include "../../../third_party/fsr2/ffx_fsr2.h"
#include "../../../third_party/fsr2/vk/ffx_fsr2_vk.h"
#include "mp4_fsr2.h"

static void LOG(const char *fmt, ...) {  // (as runtime/rt.h rt_log: one write per line)
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) fwrite(b, 1, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, stderr);
}

static double now_ms(void) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void message(FfxFsr2MsgType type, const wchar_t *m) {
    char b[512];
    size_t i = 0;
    for (; m && m[i] && i < sizeof b - 1; i++) b[i] = (char)m[i];
    b[i] = 0;
    static int n;
    if (n++ < 50) LOG("[mp4-fsr2] FSR 2 %s: %s\n", type == FFX_FSR2_MESSAGE_TYPE_ERROR ? "error" : "warning", b);
}

#define SLOTS 4
static struct Slot {
    FfxFsr2Context ctx;
    void *scratch;
    uint32_t w, h;
    uint64_t tag;  // (the last submission that used it)
    uint64_t used; // (when it was last used: least recently used is replaced)
    bool have;
} slots[SLOTS];
static uint64_t use_clock;
static struct { uint64_t made, replaced, waited, failed, dispatched, dispatch_failed; double slowest_ms, total_ms; } tot;
static uint32_t fail_w, fail_h;  // (the extent whose context could not be made: not tried again until another extent)

static Slot *context_for(VkPhysicalDevice phys, VkDevice dev, const Mp4Fsr2Eval *e, const char **why) {
    for (int i = 0; i < SLOTS; i++)
        if (slots[i].have && slots[i].w == e->render_w && slots[i].h == e->render_h) return &slots[i];
    Slot *s = NULL;  // (an empty slot, else the least recently used)
    for (int i = 0; i < SLOTS && !s; i++) if (!slots[i].have) s = &slots[i];
    if (!s) {
        s = &slots[0];
        for (int i = 1; i < SLOTS; i++) if (slots[i].used < s->used) s = &slots[i];
    }
    if (fail_w == e->render_w && fail_h == e->render_h) { *why = "an FSR 2 context could not be made for this extent"; return NULL; }
    if (s->have) {  // (replace the least recently used: once the GPU is done with its last frame)
        if (s->tag > e->done_tag) {
            if (s->tag >= e->tag || !e->wait) { *why = "every FSR 2 context is still in use"; return NULL; }
            e->wait(s->tag);
            tot.waited++;
        }
        ffxFsr2ContextDestroy(&s->ctx);
        s->have = false;
        tot.replaced++;
    }
    double t0 = now_ms();
    size_t sz = ffxFsr2GetScratchMemorySizeVK(phys);
    if (!s->scratch) s->scratch = calloc(1, sz);
    else memset(s->scratch, 0, sz);
    FfxFsr2ContextDescription d = {};
    if (!s->scratch || ffxFsr2GetInterfaceVK(&d.callbacks, s->scratch, sz, phys, vkGetDeviceProcAddr) != FFX_OK) {
        LOG("[mp4-fsr2] no FSR 2 Vulkan backend interface\n");
        *why = "FSR 2's Vulkan backend could not be set up";
        fail_w = e->render_w, fail_h = e->render_h, tot.failed++;
        return NULL;
    }
    // (linear HDR scene, its own exposure; standard depth: neither inverted nor infinite; motion vectors at render size)
    d.flags = FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR2_ENABLE_AUTO_EXPOSURE;
    d.maxRenderSize = {e->render_w, e->render_h};
    d.displaySize = {e->render_w, e->render_h};
    d.device = ffxGetDeviceVK(dev);
    d.fpMessage = message;
    FfxErrorCode r = ffxFsr2ContextCreate(&s->ctx, &d);
    double ms = now_ms() - t0;
    if (r != FFX_OK) {
        LOG("[mp4-fsr2] context for %ux%u failed: %d\n", e->render_w, e->render_h, (int)r);
        *why = "an FSR 2 context could not be made";
        fail_w = e->render_w, fail_h = e->render_h, tot.failed++;
        return NULL;
    }
    s->have = true, s->w = e->render_w, s->h = e->render_h, s->tag = 0;
    tot.made++, tot.total_ms += ms;
    if (ms > tot.slowest_ms) tot.slowest_ms = ms;
    if (tot.made <= 8) LOG("[mp4-fsr2] context %ux%u made in %.1f ms (%llu so far)\n", e->render_w, e->render_h, ms, (unsigned long long)tot.made);
    return s;
}

bool mp4_fsr2_evaluate(VkPhysicalDevice phys, VkDevice dev, const Mp4Fsr2Eval *e, const char **why) {
    if (!e->cmd || !e->render_w || !e->render_h || e->render_w > e->out_w || e->render_h > e->out_h) { *why = "bad FSR 2 inputs"; return false; }
    Slot *s = context_for(phys, dev, e, why);
    if (!s) return false;
    FfxFsr2DispatchDescription d = {};
    d.commandList = ffxGetCommandListVK(e->cmd);
    d.color = ffxGetTextureResourceVK(&s->ctx, e->color, e->color_view, e->color_w, e->color_h, e->color_format, L"FSR2_InputColor");
    d.depth = ffxGetTextureResourceVK(&s->ctx, e->depth, e->depth_view, e->depth_w, e->depth_h, e->depth_format, L"FSR2_InputDepth");
    d.motionVectors = ffxGetTextureResourceVK(&s->ctx, e->mv, e->mv_view, e->mv_w, e->mv_h, e->mv_format, L"FSR2_InputMotionVectors");
    d.output = ffxGetTextureResourceVK(&s->ctx, e->out, e->out_view, e->out_w, e->out_h, e->out_format, L"FSR2_OutputUpscaledColor",
                                       FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    // (no exposure, reactive or transparency-and-composition input: FSR 2 makes its own exposure, the others stay empty)
    d.jitterOffset = {e->jitter_x, e->jitter_y};
    d.motionVectorScale = {1, 1};  // (already in render pixels)
    d.renderSize = {e->render_w, e->render_h};
    d.enableSharpening = e->sharpness > 0;
    d.sharpness = e->sharpness > 1 ? 1 : e->sharpness;
    d.frameTimeDelta = e->dt_ms;
    d.preExposure = 1;
    d.reset = e->reset;
    d.cameraNear = e->near_z;
    d.cameraFar = e->far_z;
    d.cameraFovAngleVertical = e->fov_y;
    d.viewSpaceToMetersFactor = 1;
    s->used = ++use_clock;
    s->tag = e->tag;
    FfxErrorCode r = ffxFsr2ContextDispatch(&s->ctx, &d);
    if (r != FFX_OK) {
        tot.dispatch_failed++;
        if (tot.dispatch_failed <= 10) LOG("[mp4-fsr2] dispatch %ux%u failed: %d\n", e->render_w, e->render_h, (int)r);
        *why = "FSR 2's dispatch failed (see the [mp4-fsr2] lines)";
        return false;
    }
    tot.dispatched++;
    return true;
}

void mp4_fsr2_log_totals(void) {
    if (!tot.made && !tot.failed) return;
    LOG("[mp4-fsr2] at exit: %llu dispatched (%llu failed), contexts made %llu (replaced %llu, waited for the GPU %llu, failed %llu), "
        "creation %.1f ms average, %.1f ms slowest\n", (unsigned long long)tot.dispatched, (unsigned long long)tot.dispatch_failed,
        (unsigned long long)tot.made, (unsigned long long)tot.replaced, (unsigned long long)tot.waited, (unsigned long long)tot.failed,
        tot.made ? tot.total_ms / (double)tot.made : 0.0, tot.slowest_ms);
}
