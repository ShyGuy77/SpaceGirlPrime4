// PERF2-10b: AMD FSR 3.1 / FSR 4 for MP4's HDR scene at 1x through AMD's FSR SDK 2.4 runtime (mp4_ffx.h). Windows only:
// amd_fidelityfx_loader_vk.dll is loaded from the executable's folder when MP4_UPSCALE=fsr3 asks for it, and its five C
// entry points are all that is used. Elsewhere: stubs (the provider then falls back to native).
//
// SDK 2.x details (as R6, PrimeRecomp's runtime/nvn/vulkan/fsr.cpp, MIT, found them; checked against the SDK's headers
// and its Vulkan backend source, Kits/FidelityFX/backend/vk/ffx_vk.cpp, at tag v2.4.0):
// - the Vulkan backend descriptor is FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK (FFX_API_BACKEND_ID_VK | 3), and the
//   context creation carries the upscaler API version (ffxCreateContextDescUpscaleVersion, FFX_UPSCALER_VERSION);
// - the version list names FSR 4 only when the query is given the device (a VkDeviceContext);
// - the backend makes its own image views from each resource's format and usage: a depth image must say
//   DEPTHTARGET (and STENCILTARGET for D24S8 / D32S8) or it is viewed as a colour image of the same size;
// - images in VK_IMAGE_LAYOUT_GENERAL are passed in the UNORDERED_ACCESS state; the backend moves them to the read
//   layouts it needs inside the command buffer and back to GENERAL at the end.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include "mp4_ffx.h"

extern "C" bool mp4_upscale_boot_is_fsr31(void);

static void LOG(const char *fmt, ...) {  // (as runtime/rt.h rt_log: one write per line)
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) fwrite(b, 1, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, stderr);
}

// Startup request for FSR 3.1 (MP4_UPSCALE env overrides saved g_settings.mp4_upscale)
static bool fsr3_requested(void) {
    return mp4_upscale_boot_is_fsr31();
}

#if defined(_WIN32)

#include <windows.h>
#include "../../../third_party/ffx-api/upscalers/include/ffx_upscale.h"
#include "../../../third_party/ffx-api/api/include/vk/ffx_api_vk.h"

static double now_ms(void) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static struct {
    bool tried, ok;
    HMODULE mod;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    const char *why;
} A;

static bool exe_dir(wchar_t *p, DWORD cap) {
    DWORD n = GetModuleFileNameW(NULL, p, cap - 64);
    if (!n || n >= cap - 64) return false;
    while (n > 0 && p[n - 1] != L'\\' && p[n - 1] != L'/') n--;
    p[n] = 0;
    return true;
}

static bool next_to_exe(const wchar_t *name, wchar_t *path, DWORD cap) {
    if (!exe_dir(path, cap)) return false;
    wcscat(path, name);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static bool dlls_there(void) {
    wchar_t p[MAX_PATH * 2];
    return next_to_exe(L"amd_fidelityfx_loader_vk.dll", p, MAX_PATH * 2) && next_to_exe(L"amd_fidelityfx_upscaler_vk.dll", p, MAX_PATH * 2);
}

bool mp4_ffx_load(const char **why) {
    if (A.tried) { if (!A.ok) *why = A.why; return A.ok; }
    A.tried = true;
    wchar_t p[MAX_PATH * 2], u[MAX_PATH * 2];
    if (!next_to_exe(L"amd_fidelityfx_loader_vk.dll", p, MAX_PATH * 2)) {
        A.why = "amd_fidelityfx_loader_vk.dll is not next to the executable";
    } else if (!next_to_exe(L"amd_fidelityfx_upscaler_vk.dll", u, MAX_PATH * 2)) {
        A.why = "amd_fidelityfx_upscaler_vk.dll is not next to the executable";
    } else if (!(A.mod = LoadLibraryExW(p, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))) {
        // (its own folder, the program's and System32 for what it imports; never the current directory or PATH:
        //  CODE-AUDIT-01E, AUD01-010)
        DWORD e = GetLastError();
        LOG("[mp4-fsr3] amd_fidelityfx_loader_vk.dll did not load: error %lu\n", (unsigned long)e);
        A.why = e == ERROR_MOD_NOT_FOUND ? "AMD's FSR runtime needs the Microsoft Visual C++ Redistributable (x64)"
                                         : "amd_fidelityfx_loader_vk.dll did not load";
    } else {
        A.create = (PfnFfxCreateContext)(void *)GetProcAddress(A.mod, "ffxCreateContext");
        A.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(A.mod, "ffxDestroyContext");
        A.query = (PfnFfxQuery)(void *)GetProcAddress(A.mod, "ffxQuery");
        A.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(A.mod, "ffxDispatch");
        if (!A.create || !A.destroy || !A.query || !A.dispatch) A.why = "amd_fidelityfx_loader_vk.dll lacks the FSR API";
        else A.ok = true;
    }
    if (!A.ok) { LOG("[mp4-fsr3] %s\n", A.why); *why = A.why; }
    else LOG("[mp4-fsr3] AMD FSR runtime loaded (amd_fidelityfx_loader_vk.dll next to the executable)\n");
    return A.ok;
}

// ------------------------------------------------------------------ device features (device.c, before vkCreateDevice)
static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

uint32_t mp4_ffx_device_features(VkPhysicalDevice phys, bool v13, const char **ext, uint32_t n_ext, uint32_t cap,
                                 VkPhysicalDeviceFeatures *b, VkPhysicalDeviceVulkan11Features *f11,
                                 VkPhysicalDeviceVulkan12Features *f12, VkPhysicalDeviceVulkan13Features *f13) {
    if (!fsr3_requested()) return n_ext;
    if (!dlls_there()) { LOG("[mp4-fsr3] AMD's DLLs are not next to the executable: device features unchanged\n"); return n_ext; }
    if (!v13) { LOG("[mp4-fsr3] not a Vulkan 1.3 device: device features unchanged\n"); return n_ext; }
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
    if (!ep) return n_ext;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, ep);
    // (what the GPU offers; the structures that go into the device's feature chain live past this call)
    VkPhysicalDeviceVulkan13Features h13 = {};
    h13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features h12 = {};
    h12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, h12.pNext = &h13;
    VkPhysicalDeviceVulkan11Features h11 = {};
    h11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, h11.pNext = &h12;
    VkPhysicalDeviceFeatures2 h = {};
    h.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, h.pNext = &h11;
#ifdef VK_KHR_compute_shader_derivatives
    static VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv;
    deriv = {};
    deriv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
    bool x_deriv = has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    if (x_deriv) deriv.pNext = h13.pNext, h13.pNext = &deriv;
#endif
#ifdef VK_KHR_cooperative_matrix
    static VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop;
    coop = {};
    coop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
    bool x_coop = has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    if (x_coop) coop.pNext = h13.pNext, h13.pNext = &coop;
#endif
#ifdef VK_EXT_shader_float8
    static VkPhysicalDeviceShaderFloat8FeaturesEXT fp8;
    fp8 = {};
    fp8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT;
    bool x_fp8 = has_ext(ep, ne, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    if (x_fp8) fp8.pNext = h13.pNext, h13.pNext = &fp8;
#endif
    vkGetPhysicalDeviceFeatures2(phys, &h);
    free(ep);
    char on[400] = "";
    size_t o = 0;
#define FFX_ON(dst, src, name)                                                                           \
    if (src && !dst) {                                                                                   \
        dst = VK_TRUE;                                                                                   \
        if (o < sizeof on) o += (size_t)snprintf(on + o, sizeof on - o, "%s%s", o ? ", " : "", name); \
    }
    FFX_ON(b->shaderInt16, h.features.shaderInt16, "shaderInt16")
    FFX_ON(b->shaderStorageImageReadWithoutFormat, h.features.shaderStorageImageReadWithoutFormat, "shaderStorageImageReadWithoutFormat")
    FFX_ON(f11->uniformAndStorageBuffer16BitAccess, h11.uniformAndStorageBuffer16BitAccess, "uniformAndStorageBuffer16BitAccess")
    FFX_ON(f11->storageBuffer16BitAccess, h11.storageBuffer16BitAccess, "storageBuffer16BitAccess")
    FFX_ON(f12->shaderFloat16, h12.shaderFloat16, "shaderFloat16")
    FFX_ON(f12->vulkanMemoryModel, h12.vulkanMemoryModel, "vulkanMemoryModel")
    FFX_ON(f12->vulkanMemoryModelDeviceScope, h12.vulkanMemoryModelDeviceScope, "vulkanMemoryModelDeviceScope")
    FFX_ON(f12->shaderSubgroupExtendedTypes, h12.shaderSubgroupExtendedTypes, "shaderSubgroupExtendedTypes")
    FFX_ON(f12->separateDepthStencilLayouts, h12.separateDepthStencilLayouts, "separateDepthStencilLayouts")
    FFX_ON(f13->subgroupSizeControl, h13.subgroupSizeControl, "subgroupSizeControl")
    FFX_ON(f13->computeFullSubgroups, h13.computeFullSubgroups, "computeFullSubgroups")
    FFX_ON(f13->shaderIntegerDotProduct, h13.shaderIntegerDotProduct, "shaderIntegerDotProduct")
#undef FFX_ON
#define FFX_EXT(have, feat, name)                                                                               \
    if (have && n_ext < cap) {                                                                                  \
        ext[n_ext++] = name;                                                                                    \
        feat.pNext = f13->pNext, f13->pNext = &feat; /* (as offered) */                                         \
        if (o < sizeof on) o += (size_t)snprintf(on + o, sizeof on - o, "%s%s", o ? ", " : "", name);           \
    }
#ifdef VK_KHR_compute_shader_derivatives
    FFX_EXT(x_deriv && (deriv.computeDerivativeGroupQuads || deriv.computeDerivativeGroupLinear), deriv,
            VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
#endif
#ifdef VK_KHR_cooperative_matrix
    coop.cooperativeMatrixRobustBufferAccess = VK_FALSE;
    FFX_EXT(x_coop && coop.cooperativeMatrix, coop, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)
#endif
#ifdef VK_EXT_shader_float8
    FFX_EXT(x_fp8 && fp8.shaderFloat8, fp8, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)
#endif
#undef FFX_EXT
    LOG("[mp4-fsr3] device features for AMD's FSR shaders: %s\n", o ? on : "nothing more was needed");
    return n_ext;
}

// ------------------------------------------------------------------ the upscaler versions this runtime has for the GPU
static struct {
    bool tried, ok;
    const char *why;
    VkDeviceContext dc;
    bool override_it;
    uint64_t id;
    char name[32];
} V;

bool mp4_ffx_pick(VkPhysicalDevice phys, VkDevice dev, const char **why) {
    if (V.tried) { if (!V.ok) *why = V.why; return V.ok; }
    if (!mp4_ffx_load(why)) return false;
    V.tried = true;
    V.dc.vkDevice = dev;
    V.dc.vkPhysicalDevice = phys;
    V.dc.vkDeviceProcAddr = vkGetDeviceProcAddr;
    ffxQueryDescGetVersions q = {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = &V.dc;
    uint64_t count = 0;
    q.outputCount = &count;
    ffxReturnCode_t rc = A.query(NULL, &q.header);
    uint64_t ids[16] = {0};
    const char *names[16] = {0};
    if (rc == FFX_API_RETURN_OK && count) {
        if (count > 16) count = 16;
        q.versionIds = ids;
        q.versionNames = names;
        rc = A.query(NULL, &q.header);
    }
    if (rc != FFX_API_RETURN_OK || !count) {
        LOG("[mp4-fsr3] AMD's runtime lists no upscaler for this GPU (error %u)\n", (unsigned)rc);
        V.why = "AMD's runtime has no upscaler for this GPU";
        *why = V.why;
        return false;
    }
    char list[200] = "";
    size_t o = 0;
    for (uint64_t i = 0; i < count && o < sizeof list; i++)
        o += (size_t)snprintf(list + o, sizeof list - o, "%s%s", i ? ", " : "", names[i] ? names[i] : "?");
    const char *want = getenv("MP4_FSR3_VERSION");
    if (want && !*want) want = NULL;
    for (uint64_t i = 0; i < count && !V.override_it; i++) {  // (the list starts with the newest)
        const char *nm = names[i] ? names[i] : "";
        bool ok = want ? !strncmp(nm, want, strlen(want)) : atoi(nm) >= 3;
        if (!ok) continue;
        V.override_it = true, V.id = ids[i];
        snprintf(V.name, sizeof V.name, "%s", nm);
    }
    LOG("[mp4-fsr3] AMD FSR runtime: upscalers for this GPU %s; using %s%s%s%s\n", list, V.override_it ? V.name : "none",
        want ? " (MP4_FSR3_VERSION=" : "", want ? want : "", want ? ")" : "");
    if (!V.override_it) {
        V.why = want ? "MP4_FSR3_VERSION names no upscaler AMD's runtime has for this GPU" : "AMD's runtime has no FSR 3 or 4 for this GPU";
        *why = V.why;
        return false;
    }
    V.ok = true;
    return true;
}

// ------------------------------------------------------------------ contexts and the dispatch
static void message(uint32_t type, const wchar_t *m) {
    char b[512];
    size_t i = 0;
    for (; m && m[i] && i < sizeof b - 1; i++) b[i] = m[i] < 128 ? (char)m[i] : '?';
    b[i] = 0;
    static int n;
    if (n++ < 50) LOG("[mp4-fsr3] AMD %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", b);
}

#define SLOTS 4
static struct Slot {
    ffxContext ctx;
    uint32_t w, h;
    uint64_t tag;   // (the last submission that used it)
    uint64_t used;  // (when it was last used: least recently used is replaced)
    bool have;
} slots[SLOTS];
static uint64_t use_clock;
static struct { uint64_t made, replaced, waited, failed, dispatched, dispatch_failed; double slowest_ms, total_ms; } tot;
static uint32_t fail_w, fail_h;  // (the extent whose context could not be made: not tried again until another extent)
static char provider_name[48];

static Slot *context_for(const Mp4Fsr2Eval *e, const char **why) {
    for (int i = 0; i < SLOTS; i++)
        if (slots[i].have && slots[i].w == e->render_w && slots[i].h == e->render_h) return &slots[i];
    if (fail_w == e->render_w && fail_h == e->render_h) { *why = "an FSR 3 context could not be made for this extent"; return NULL; }
    Slot *s = NULL;  // (an empty slot, else the least recently used)
    for (int i = 0; i < SLOTS && !s; i++) if (!slots[i].have) s = &slots[i];
    if (!s) {
        s = &slots[0];
        for (int i = 1; i < SLOTS; i++) if (slots[i].used < s->used) s = &slots[i];
    }
    if (s->have) {  // (replace the least recently used: once the GPU is done with its last frame)
        if (s->tag > e->done_tag) {
            if (s->tag >= e->tag || !e->wait) { *why = "every FSR 3 context is still in use"; return NULL; }
            e->wait(s->tag);
            tot.waited++;
        }
        A.destroy(&s->ctx, NULL);
        s->ctx = NULL;
        s->have = false;
        tot.replaced++;
    }
    double t0 = now_ms();
    // (linear HDR scene, its own exposure; standard depth: neither inverted nor infinite; motion vectors at render size)
    ffxCreateContextDescUpscale cd = {};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cd.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    const char *dbg = getenv("MP4_FSR3_DEBUG");
    if (dbg && *dbg && strcmp(dbg, "0")) cd.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    cd.maxRenderSize = {e->render_w, e->render_h};
    cd.maxUpscaleSize = {e->render_w, e->render_h};
    cd.fpMessage = message;
    ffxCreateBackendVKDesc bd = {};
    bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    bd.deviceContext = V.dc;
    ffxOverrideVersion ov = {};
    ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ov.versionId = V.id;
    ffxCreateContextDescUpscaleVersion uv = {};
    uv.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    uv.version = FFX_UPSCALER_VERSION;
    cd.header.pNext = &bd.header;
    bd.header.pNext = &ov.header;
    ov.header.pNext = &uv.header;
    s->ctx = NULL;
    ffxReturnCode_t rc = A.create(&s->ctx, &cd.header, NULL);
    double ms = now_ms() - t0;
    if (rc != FFX_API_RETURN_OK) {
        LOG("[mp4-fsr3] context for %ux%u failed: error %u\n", e->render_w, e->render_h, (unsigned)rc);
        *why = "an FSR 3 context could not be made";
        s->ctx = NULL;
        fail_w = e->render_w, fail_h = e->render_h, tot.failed++;
        return NULL;
    }
    if (!provider_name[0]) {  // (what the runtime actually made: logged once)
        ffxQueryGetProviderVersion pv = {};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (A.query(&s->ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
            snprintf(provider_name, sizeof provider_name, "%s", pv.versionName);
        else
            snprintf(provider_name, sizeof provider_name, "%s (not confirmed)", V.name);
        LOG("[mp4-fsr3] upscaler in use: FSR %s%s\n", provider_name,
            (cd.flags & FFX_UPSCALE_ENABLE_DEBUG_CHECKING) ? ", with AMD's debug checks (MP4_FSR3_DEBUG)" : "");
    }
    s->have = true, s->w = e->render_w, s->h = e->render_h, s->tag = 0;
    tot.made++, tot.total_ms += ms;
    if (ms > tot.slowest_ms) tot.slowest_ms = ms;
    if (tot.made <= 8) LOG("[mp4-fsr3] context %ux%u made in %.1f ms (%llu so far)\n", e->render_w, e->render_h, ms, (unsigned long long)tot.made);
    return s;
}

// One image in VK_IMAGE_LAYOUT_GENERAL (the UNORDERED_ACCESS state); depth formats say so, so the backend views them
// with the depth aspect in their own format (ffx_vk.cpp getVkFormatFromSurfaceFormatAndUsage / getImageAspect)
static FfxApiResource image(VkImage img, VkFormat fmt, uint32_t w, uint32_t h, uint32_t usage) {
    FfxApiResource r = {};
    r.resource = (void *)img;
    r.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffxApiGetSurfaceFormatVK(fmt);
    r.description.width = w;
    r.description.height = h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage | (ffxApiIsDepthFormat(fmt) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0) |
                          (ffxApiIsStencilFormat(fmt) ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0);
    return r;
}

bool mp4_ffx_evaluate(VkPhysicalDevice phys, VkDevice dev, const Mp4Fsr2Eval *e, const char **why) {
    if (!mp4_ffx_pick(phys, dev, why)) return false;
    if (!e->cmd || !e->render_w || !e->render_h || e->render_w > e->out_w || e->render_h > e->out_h) { *why = "bad FSR 3 inputs"; return false; }
    if (ffxApiGetSurfaceFormatVK(e->color_format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
        ffxApiGetSurfaceFormatVK(e->depth_format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
        ffxApiGetSurfaceFormatVK(e->mv_format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
        ffxApiGetSurfaceFormatVK(e->out_format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
        LOG("[mp4-fsr3] formats colour %d depth %d motion %d output %d: one is not one AMD's runtime takes\n", (int)e->color_format,
            (int)e->depth_format, (int)e->mv_format, (int)e->out_format);
        *why = "an input format AMD's runtime does not take";
        return false;
    }
    Slot *s = context_for(e, why);
    if (!s) return false;
    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = (void *)e->cmd;
    d.color = image(e->color, e->color_format, e->color_w, e->color_h, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.depth = image(e->depth, e->depth_format, e->depth_w, e->depth_h, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.motionVectors = image(e->mv, e->mv_format, e->mv_w, e->mv_h, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.output = image(e->out, e->out_format, e->out_w, e->out_h, FFX_API_RESOURCE_USAGE_UAV);
    // (no exposure, reactive or transparency-and-composition input: FSR makes its own exposure, the others stay empty)
    d.jitterOffset = {e->jitter_x, e->jitter_y};
    d.motionVectorScale = {1, 1};  // (already in render pixels)
    d.renderSize = {e->render_w, e->render_h};
    d.upscaleSize = {e->render_w, e->render_h};  // (1x)
    d.enableSharpening = e->sharpness > 0;
    d.sharpness = e->sharpness > 1 ? 1 : e->sharpness;
    d.frameTimeDelta = e->dt_ms;
    d.preExposure = 1;
    d.reset = e->reset;
    d.cameraNear = e->near_z;
    d.cameraFar = e->far_z;
    d.cameraFovAngleVertical = e->fov_y;
    d.viewSpaceToMetersFactor = 1;
    d.flags = 0;
    s->used = ++use_clock;
    s->tag = e->tag;
    ffxReturnCode_t rc = A.dispatch(&s->ctx, &d.header);
    if (rc != FFX_API_RETURN_OK) {
        tot.dispatch_failed++;
        if (tot.dispatch_failed <= 10) LOG("[mp4-fsr3] dispatch %ux%u failed: error %u\n", e->render_w, e->render_h, (unsigned)rc);
        *why = "FSR 3's dispatch failed (see the [mp4-fsr3] lines)";
        return false;
    }
    tot.dispatched++;
    return true;
}

void mp4_ffx_log_totals(void) {
    if (!tot.made && !tot.failed) return;
    LOG("[mp4-fsr3] at exit: FSR %s, %llu dispatched (%llu failed), contexts made %llu (replaced %llu, waited for the GPU %llu, "
        "failed %llu), creation %.1f ms average, %.1f ms slowest\n", provider_name[0] ? provider_name : "?",
        (unsigned long long)tot.dispatched, (unsigned long long)tot.dispatch_failed, (unsigned long long)tot.made,
        (unsigned long long)tot.replaced, (unsigned long long)tot.waited, (unsigned long long)tot.failed,
        tot.made ? tot.total_ms / (double)tot.made : 0.0, tot.slowest_ms);
}

#else  // (not Windows: AMD's runtime is Windows-only here)

uint32_t mp4_ffx_device_features(VkPhysicalDevice, bool, const char **, uint32_t n_ext, uint32_t, VkPhysicalDeviceFeatures *,
                                 VkPhysicalDeviceVulkan11Features *, VkPhysicalDeviceVulkan12Features *,
                                 VkPhysicalDeviceVulkan13Features *) {
    if (fsr3_requested()) LOG("[mp4-fsr3] AMD's FSR runtime is Windows-only: device features unchanged\n");
    return n_ext;
}
bool mp4_ffx_load(const char **why) { *why = "AMD's FSR runtime is Windows-only"; return false; }
bool mp4_ffx_pick(VkPhysicalDevice, VkDevice, const char **why) { return mp4_ffx_load(why); }
bool mp4_ffx_evaluate(VkPhysicalDevice, VkDevice, const Mp4Fsr2Eval *, const char **why) { return mp4_ffx_load(why); }
void mp4_ffx_log_totals(void) {}

#endif
