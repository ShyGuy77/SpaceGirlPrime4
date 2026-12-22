// PERF2-09d: NVIDIA DLAA through the NGX SDK (runtime/nvn/mp4_ngx.h): the only MP4ReCOMP code that calls NGX.
// Built into mp4_ngx_bridge.dll by tools/mp4inspect/mp4_dlaa_module.py (clang, msvc_rt_shim.cpp, nvsdk_ngx_s.lib), with
// NVIDIA's DLSS SDK, which is not in this repository. nvngx_dlss.dll is looked for next to the executable.
//
// Adapted from PrimeRecomp's runtime/nvn/ngx/dlss_ngx.cpp (MIT License, Copyright (c) 2026 Peiikai, Copyright (c)
// 2026 PrimeRecomp contributors; the full notice is in LICENSE-PrimeRecomp.txt next to this file). Changes for MP4:
// - MP4ReCOMP's own NGX project ID (never PrimeRecomp's);
// - IsHDR: MP4's input is the linear HDR scene before the game's tone-map (PrimeRecomp feeds a gamma image);
// - standard depth (not inverted); auto exposure; motion vectors at the render size, without jitter;
// - DLAA (input = output) at the game's dynamic render extent: one feature per extent, up to FEAT_MAX of them kept,
//   so the extent changes back and forth without making a feature again; a feature is released only once the
//   executable's submissions that used it have completed (no device-wide wait while the game runs);
// - each resource's whole image size and a render subrect at (0, 0); an optional render preset;
// - an ABI check with the executable; NGX's own log lines forwarded with MP4_NGX_LOG=1 (2: verbose).
#define MP4_NGX_BRIDGE_DLL 1
#include "../mp4_ngx.h"
#include "retention.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace {

// MP4ReCOMP's own GUID for NVSDK_NGX_ENGINE_TYPE_CUSTOM (generated for this project, 2026-12-12)
const char *kProjectId = "f2b059cf-0fa5-47ae-83e2-4e7618570224";
const char *kEngineVersion = "0.1";

void (*g_logfn)(const char *);
void LOG(const char *fmt, ...) {
    char b[640];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (g_logfn) g_logfn(b);
}

NVSDK_NGX_Parameter *g_caps;  // NGX's capability parameters (NGX owns them)
bool g_ready;                 // NGX initialised and DLSS available
bool g_tried;
std::string g_status = "not started";
std::wstring g_dir;           // the executable's folder: nvngx_dlss.dll is looked for there, NGX writes its data there
const wchar_t *g_dirs[1];
NVSDK_NGX_FeatureCommonInfo g_info;
VkDevice g_dev;
std::vector<std::string> g_inst_ext, g_dev_ext;

// The features, one per render extent (DLAA: input = output)
const int FEAT_MAX = retention::capacity;
VkPhysicalDevice gpu;
PFN_vkGetPhysicalDeviceMemoryProperties2 query;
bool pressure;
unsigned tick, peakCount;
uint64_t peakUsage, deferred;

void init_budget(VkInstance inst, VkPhysicalDevice phys, PFN_vkGetInstanceProcAddr get) {
    gpu = phys;
    query = nullptr;
    pressure = false;
    tick = peakCount = 0;
    peakUsage = deferred = 0;
    if (!get) return;
    auto list = (PFN_vkEnumerateDeviceExtensionProperties)get(inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!list || list(phys, nullptr, &n, nullptr) != VK_SUCCESS || !n) return;
    std::vector<VkExtensionProperties> extensions(n);
    if (list(phys, nullptr, &n, extensions.data()) != VK_SUCCESS) return;
    // device.c enables this extension whenever advertised.
    for (auto &ext : extensions)
        if (!strcmp(ext.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
            query = (PFN_vkGetPhysicalDeviceMemoryProperties2)get(inst, "vkGetPhysicalDeviceMemoryProperties2");
}

retention::Budget budget() {
    if (!query) return {};
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b{};
    b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    VkPhysicalDeviceMemoryProperties2 m{};
    m.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    m.pNext = &b;
    query(gpu, &m);
    // Ambiguous local heaps cannot reliably identify where NGX allocates.
    retention::Budget result{};
    for (unsigned i = 0; i < m.memoryProperties.memoryHeapCount; ++i) {
        auto heap = m.memoryProperties.memoryHeaps[i];
        if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        if (result.total || b.heapBudget[i] < retention::MiB || b.heapBudget[i] > heap.size) return {};
        result = {b.heapBudget[i] / retention::MiB, b.heapUsage[i] / retention::MiB};
    }
    return result;
}
struct Feat {
    NVSDK_NGX_Handle *handle;
    NVSDK_NGX_Parameter *params;
    uint32_t w, h, preset;
    int flags;
    uint64_t tag;       // the last submission that used it
    uint64_t used;      // the evaluation count when last used (least recently used goes first)
};
Feat g_feat[FEAT_MAX];
Feat *g_last;           // the feature the last evaluation used (another one this time: its history is old)
uint64_t g_evals, g_created, g_released, g_failed;

std::wstring exe_dir() {
#ifdef _WIN32
    wchar_t p[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, p, (DWORD)(sizeof p / sizeof *p));
    std::wstring s(p, n);
#else
    std::wstring s = L".";
#endif
    size_t k = s.find_last_of(L"/\\");
    return k == std::wstring::npos ? L"." : s.substr(0, k);
}

bool dlss_dll_present() {
#ifdef _WIN32
    std::wstring f = g_dir + L"\\nvngx_dlss.dll";
    return GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    return true;
#endif
}

double now_ms() {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    return 0;
#endif
}

void NVSDK_CONV ngx_log(const char *message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature source) {
    (void)level;
    size_t n = message ? strlen(message) : 0;
    LOG("[ngx-sdk %d] %s%s", (int)source, message ? message : "", n && message[n - 1] == '\n' ? "" : "\n");
}

void prepare_paths() {
    if (!g_dir.empty()) return;
    g_dir = exe_dir();
    g_dirs[0] = g_dir.c_str();
    memset(&g_info, 0, sizeof g_info);
    g_info.PathListInfo.Path = g_dirs;
    g_info.PathListInfo.Length = 1;
    const char *lv = getenv("MP4_NGX_LOG");
    if (lv && *lv && strcmp(lv, "0")) {
        g_info.LoggingInfo.LoggingCallback = ngx_log;
        g_info.LoggingInfo.MinimumLoggingLevel = !strcmp(lv, "2") ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_ON;
        g_info.LoggingInfo.DisableOtherLoggingSinks = false;
    }
}

NVSDK_NGX_FeatureDiscoveryInfo discovery() {
    NVSDK_NGX_FeatureDiscoveryInfo d = {};
    d.SDKVersion = NVSDK_NGX_Version_API;
    d.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    d.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    d.Identifier.v.ProjectDesc.ProjectId = kProjectId;
    d.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    d.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
    d.ApplicationDataPath = g_dir.c_str();
    d.FeatureInfo = &g_info;
    return d;
}

void release(Feat *f) {  // (the caller made sure the GPU is done with it)
    if (f->handle) NVSDK_NGX_VULKAN_ReleaseFeature(f->handle), g_released++;
    if (f->params) NVSDK_NGX_VULKAN_DestroyParameters(f->params);
    if (g_last == f) g_last = nullptr;
    memset(f, 0, sizeof *f);
}

uint32_t copy_exts(std::vector<std::string> &keep, uint32_t n, const VkExtensionProperties *p, const char **names, uint32_t cap) {
    keep.clear();
    for (uint32_t i = 0; i < n; i++) keep.push_back(p[i].extensionName);
    uint32_t k = 0;
    for (auto &s : keep) if (k < cap) names[k++] = s.c_str();
    return k;
}

// The feature for this extent and settings: kept, or made in e->cmd. *fresh: made now (its history is empty).
Feat *feature_for(const Mp4NgxEval *e, int flags, bool *fresh) {
    *fresh = false;
    Feat *hit = nullptr;
    for (Feat &f : g_feat)
        if (f.handle && f.w == e->render_w && f.h == e->render_h && f.flags == flags && f.preset == e->preset) {
            hit = &f;
            break;
        }
    if (hit && (++tick % 60)) return hit;
    auto mem = budget();
    if (mem.used > peakUsage) {
        peakUsage = mem.used;
        LOG("[mp4-dlaa] sampled local peak %llu MiB, created %llu, released %llu\n", peakUsage, g_created, g_released);
    }
    auto request = retention::weight(e->render_w, e->render_h);
    bool was = pressure;
    auto limit = retention::limits(mem, request, pressure);
    if ((!hit && g_created < 16 && !deferred) || was != pressure)
        LOG("[mp4-dlaa] local heap %llu/%llu MiB used/budget, slots %u, allowance %llu MiB, pressure %d\n",
            mem.used, mem.total, limit.slots, limit.charge, int(pressure));
    Feat *slot = retention::select(g_feat, g_last, hit, e->done_tag, limit, request, release);
    if (hit) return hit;
    if (!slot) {
        if (++deferred <= 5) LOG("[mp4-dlaa] budget or GPU busy, deferred %ux%u\n", e->render_w, e->render_h);
        return nullptr;
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&slot->params))) {
        slot->params = nullptr;
        LOG("[mp4-dlaa] NGX gave no parameters for a feature\n");
        return nullptr;
    }
    if (e->preset) NVSDK_NGX_Parameter_SetUI(slot->params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, e->preset);
    NVSDK_NGX_DLSS_Create_Params cp = {};
    cp.Feature.InWidth = e->render_w;
    cp.Feature.InHeight = e->render_h;
    cp.Feature.InTargetWidth = e->render_w;
    cp.Feature.InTargetHeight = e->render_h;
    cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
    cp.InFeatureCreateFlags = flags;
    cp.InEnableOutputSubrects = false;
    double t0 = now_ms();
    NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1(g_dev, (VkCommandBuffer)e->cmd, 1, 1, &slot->handle, slot->params, &cp);
    double t1 = now_ms();
    if (NVSDK_NGX_FAILED(r)) {
        LOG("[mp4-dlaa] creating the DLAA feature %ux%u failed (%#x)\n", e->render_w, e->render_h, (unsigned)r);
        slot->handle = nullptr;
        release(slot);
        return nullptr;
    }
    slot->w = e->render_w, slot->h = e->render_h, slot->flags = flags, slot->preset = e->preset;
    g_created++;
    int kept = 0;
    for (Feat &f : g_feat) kept += f.handle != nullptr;
    if ((unsigned)kept > peakCount) peakCount = kept;
    LOG("[mp4-dlaa] feature %ux%u made in %.1f ms (flags %#x, preset %u%s; %d kept)\n", e->render_w, e->render_h, t1 - t0,
        (unsigned)flags, e->preset, e->preset ? "" : " = NGX default", kept);
    *fresh = true;
    return slot;
}

}  // namespace

extern "C" {

uint32_t mp4ngx_abi(void) { return MP4NGX_ABI; }
void mp4ngx_set_log(void (*f)(const char *)) { g_logfn = f; }
const char *mp4ngx_status(void) { return g_status.c_str(); }
uint32_t mp4ngx_available(void) { return g_ready ? 1u : 0u; }

uint32_t mp4ngx_instance_extensions(const char **names, uint32_t cap) {
    prepare_paths();
    if (!dlss_dll_present()) { g_status = "nvngx_dlss.dll not found next to the executable"; return 0; }
    NVSDK_NGX_FeatureDiscoveryInfo d = discovery();
    uint32_t n = 0;
    VkExtensionProperties *p = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&d, &n, &p);
    if (NVSDK_NGX_FAILED(r)) {
        char b[128];
        snprintf(b, sizeof b, "NGX can't say which Vulkan instance extensions it needs (%#x): no NVIDIA driver?", (unsigned)r);
        g_status = b;
        return 0;
    }
    return copy_exts(g_inst_ext, n, p, names, cap);
}

uint32_t mp4ngx_device_extensions(void *instance, void *phys, const char **names, uint32_t cap) {
    prepare_paths();
    if (!dlss_dll_present()) return 0;
    NVSDK_NGX_FeatureDiscoveryInfo d = discovery();
    NVSDK_NGX_FeatureRequirement req = {};
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureRequirements((VkInstance)instance, (VkPhysicalDevice)phys, &d, &req)) &&
        req.FeatureSupported != NVSDK_NGX_FeatureSupportResult_Supported) {
        char b[128];
        snprintf(b, sizeof b, "this GPU or driver doesn't support DLSS (needs a GeForce RTX; NGX says %#x)", (unsigned)req.FeatureSupported);
        g_status = b;
        return 0;
    }
    uint32_t n = 0;
    VkExtensionProperties *p = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements((VkInstance)instance, (VkPhysicalDevice)phys, &d, &n, &p);
    if (NVSDK_NGX_FAILED(r)) {
        char b[128];
        snprintf(b, sizeof b, "NGX can't say which Vulkan device extensions it needs (%#x)", (unsigned)r);
        g_status = b;
        return 0;
    }
    return copy_exts(g_dev_ext, n, p, names, cap);
}

void mp4ngx_init(void *instance, void *phys, void *device, void *gipa, void *gdpa) {
    if (g_tried) return;
    g_tried = true;
    prepare_paths();
    g_dev = (VkDevice)device;
    if (!dlss_dll_present()) { g_status = "nvngx_dlss.dll not found next to the executable"; return; }
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion, g_dir.c_str(),
                                                              (VkInstance)instance, (VkPhysicalDevice)phys, (VkDevice)device,
                                                              (PFN_vkGetInstanceProcAddr)gipa, (PFN_vkGetDeviceProcAddr)gdpa, &g_info);
    if (NVSDK_NGX_FAILED(r)) {
        char b[96];
        snprintf(b, sizeof b, "NGX init failed (%#x): update the NVIDIA driver?", (unsigned)r);
        g_status = b;
        return;
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_caps))) {
        g_status = "NGX gave no capabilities";
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
        return;
    }
    int avail = 0, need_update = 0;
    unsigned int min_major = 0, min_minor = 0;
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &need_update);
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &min_major);
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &min_minor);
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    if (need_update) {
        char b[96];
        snprintf(b, sizeof b, "needs a newer NVIDIA driver (%u.%u or later)", min_major, min_minor);
        g_status = b;
    } else if (!avail) {
        g_status = "DLSS not available on this GPU (needs a GeForce RTX) or nvngx_dlss.dll is missing / wrong";
    }
    if (need_update || !avail) {
        NVSDK_NGX_VULKAN_DestroyParameters(g_caps);
        g_caps = nullptr;
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
        return;
    }
    init_budget((VkInstance)instance, (VkPhysicalDevice)phys, (PFN_vkGetInstanceProcAddr)gipa);
    g_ready = true;
    g_status = "ready";
    LOG("[mp4-dlaa] NGX ready (project %s, nvngx_dlss.dll from %ls)\n", kProjectId, g_dir.c_str());
}

void mp4ngx_shutdown(void *device) {
    for (Feat &f : g_feat) if (f.handle || f.params) release(&f);
    if (g_ready || g_caps) {
        LOG("[mp4-dlaa] peak kept %u, sampled peak local usage %llu MiB, deferred %llu\n", peakCount, peakUsage, deferred);
        LOG("[mp4-dlaa] NGX shut down: %llu evaluations, %llu failed, %llu features made, %llu released\n",
            (unsigned long long)g_evals, (unsigned long long)g_failed, (unsigned long long)g_created, (unsigned long long)g_released);
        if (g_caps) NVSDK_NGX_VULKAN_DestroyParameters(g_caps);
        g_caps = nullptr;
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
    }
    g_ready = false;
}

uint32_t mp4ngx_evaluate(const Mp4NgxEval *e) {
    if (!g_ready || !e || !e->cmd || !e->render_w || !e->render_h) return 0;
    if (e->out_w != e->render_w || e->out_h != e->render_h) {
        static int logged;
        if (logged++ < 3) LOG("[mp4-dlaa] output %ux%u is not the render extent %ux%u: not evaluated\n", e->out_w, e->out_h, e->render_w, e->render_h);
        return 0;
    }
    int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    bool fresh = false;
    Feat *f = feature_for(e, flags, &fresh);
    if (!f) { g_failed++; return 0; }
    f->tag = e->tag;  // (from here this submission may use it: made, or evaluated)
    bool reset = e->reset || fresh || g_last != f;
    VkCommandBuffer cb = (VkCommandBuffer)e->cmd;
    VkImageSubresourceRange col = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageSubresourceRange dep = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    NVSDK_NGX_Resource_VK rc = NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)e->color_view, (VkImage)e->color_image, col,
                                                                      (VkFormat)e->color_format, e->color_w, e->color_h, false);
    NVSDK_NGX_Resource_VK rd = NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)e->depth_view, (VkImage)e->depth_image, dep,
                                                                      (VkFormat)e->depth_format, e->depth_w, e->depth_h, false);
    NVSDK_NGX_Resource_VK rm = NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)e->mv_view, (VkImage)e->mv_image, col,
                                                                      (VkFormat)e->mv_format, e->mv_w, e->mv_h, false);
    NVSDK_NGX_Resource_VK ro = NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)e->out_view, (VkImage)e->out_image, col,
                                                                      (VkFormat)e->out_format, e->out_w, e->out_h, true);
    NVSDK_NGX_VK_DLSS_Eval_Params ep = {};
    ep.Feature.pInColor = &rc;
    ep.Feature.pInOutput = &ro;
    ep.pInDepth = &rd;
    ep.pInMotionVectors = &rm;
    ep.InJitterOffsetX = e->jitter_x;
    ep.InJitterOffsetY = e->jitter_y;
    ep.InRenderSubrectDimensions.Width = e->render_w;
    ep.InRenderSubrectDimensions.Height = e->render_h;
    ep.InReset = reset ? 1 : 0;
    ep.InMVScaleX = 1.0f;
    ep.InMVScaleY = 1.0f;
    ep.InPreExposure = 1.0f;
    ep.InExposureScale = 1.0f;
    ep.InFrameTimeDeltaInMsec = e->frame_ms;
    NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, f->handle, f->params, &ep);
    if (NVSDK_NGX_FAILED(r)) {
        g_failed++;
        static int logged;
        if (logged++ < 5) LOG("[mp4-dlaa] evaluate failed (%#x) at %ux%u\n", (unsigned)r, e->render_w, e->render_h);
        return 0;
    }
    f->used = ++g_evals;
    g_last = f;
    return 1;
}

}  // extern "C"
