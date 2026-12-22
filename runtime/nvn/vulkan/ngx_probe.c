// FEAT-03 Gate 1B: NGX extension and init diagnostic bridge (no DLAA draw calls).
// Enabled ONLY with LARECOMP_NGX_PROBE=1. In its absence, no DLL is loaded.
#include "ngx_probe.h"
#include "../../rt.h"
#include "../../settings.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

typedef int (__cdecl *NgxInstFn)(char (*)[VK_MAX_EXTENSION_NAME_SIZE], unsigned int);
typedef int (__cdecl *NgxDevFn)(VkInstance, VkPhysicalDevice, char (*)[VK_MAX_EXTENSION_NAME_SIZE], unsigned int);
typedef int (__cdecl *NgxInitFn)(VkInstance, VkPhysicalDevice, VkDevice,
                                  PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr);
typedef int (__cdecl *NgxStopFn)(VkDevice);
typedef int (__cdecl *NgxCreateFn)(VkDevice, VkCommandBuffer, uint32_t, uint32_t);
typedef int (__cdecl *NgxEvaluateFn)(VkCommandBuffer, const NgxRealFrame *);
typedef const char *(__cdecl *NgxStatusFn)(void);

static HMODULE ngx_module;
static NgxInstFn query_instance;
static NgxDevFn query_device;
static NgxInitFn start_ngx;
static NgxStopFn stop_ngx;
static NgxCreateFn create_dlaa;
static NgxEvaluateFn evaluate_dlaa;
static NgxStatusFn status_ngx;
static bool requested, loaded, allowed, initialized;
static bool attempted_load;
static char instance_names[16][VK_MAX_EXTENSION_NAME_SIZE];
static char device_names[16][VK_MAX_EXTENSION_NAME_SIZE];
static uint32_t instance_count, device_count;

static const char *bridge_status(void) { return status_ngx ? status_ngx() : "bridge unavailable"; }
static bool has_name(const char **names, uint32_t count, const char *value) {
    for (uint32_t i=0; i<count; i++) if (!strcmp(names[i], value)) return true;
    return false;
}
static bool available_name(const VkExtensionProperties *names, uint32_t count, const char *value) {
    for (uint32_t i=0; i<count; i++) if (!strcmp(names[i].extensionName, value)) return true;
    return false;
}
static void disable_ngx(const char *why) {
    allowed = false;
    LOG("[ngx] disabled: %s (%s)\n", why, bridge_status());
}
static void ensure_loaded(void) {
    if (attempted_load) return;
    attempted_load = true;
    const char *env = getenv("LARECOMP_NGX_PROBE");
    requested = (env && !strcmp(env,"1"));
    if (!requested) return;
    wchar_t exe[MAX_PATH], full[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) { LOG("[ngx] disabled: cannot locate executable directory\n"); return; }
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (!slash) { LOG("[ngx] disabled: cannot locate executable directory\n"); return; }
    slash[1] = L'\0';
    if (wcslen(exe) + wcslen(L"pkza_ngx_bridge.dll") >= MAX_PATH) return;
    wcscpy(full, exe);
    wcscat(full, L"pkza_ngx_bridge.dll");
    ngx_module = LoadLibraryExW(full, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);  // (AUD01-010)
    if (!ngx_module) { LOG("[ngx] disabled: pkza_ngx_bridge.dll missing or cannot load (Win32 %lu)\n", GetLastError()); return; }
    query_instance = (NgxInstFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_instance_extensions");
    query_device = (NgxDevFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_device_extensions");
    start_ngx = (NgxInitFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_initialize");
    stop_ngx = (NgxStopFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_shutdown");
    status_ngx = (NgxStatusFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_status");
    create_dlaa = (NgxCreateFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_create_dlaa_feature");
    evaluate_dlaa = (NgxEvaluateFn)(void *)GetProcAddress(ngx_module,"pkza_ngx_evaluate_dlaa_frame");
    if (!query_instance || !query_device || !start_ngx || !stop_ngx || !status_ngx || !create_dlaa || !evaluate_dlaa) {
        LOG("[ngx] disabled: bridge API mismatch\n");
        FreeLibrary(ngx_module); ngx_module = NULL; return;
    }
    loaded = allowed = true;
    LOG("[ngx] Gate 2E bridge loaded; DLAA requested by %s\n", g_settings.dlaa ? "saved F1 setting" : "test launcher");
}
uint32_t ngx_probe_instance_extensions(const char **enabled, uint32_t count, uint32_t capacity) {
    ensure_loaded();
    if (!loaded || !allowed) return count;
    int n = query_instance(instance_names, 16);
    if (n < 0 || n > 16) { disable_ngx("instance extension query failed"); return count; }
    instance_count = (uint32_t)n;
    uint32_t avail_count = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &avail_count, NULL) != VK_SUCCESS || avail_count > 4096) {
        disable_ngx("cannot enumerate instance extensions"); return count;
    }
    VkExtensionProperties *av = calloc(avail_count ? avail_count : 1, sizeof(*av));
    if (!av) { disable_ngx("out of memory"); return count; }
    VkResult r = vkEnumerateInstanceExtensionProperties(NULL, &avail_count, av);
    if (r != VK_SUCCESS) { free(av); disable_ngx("instance extension enumeration failed"); return count; }
    // Check all requirements/capacity before changing Vulkan's extension set.
    uint32_t needed = 0;
    for (uint32_t i=0; i<instance_count; i++) {
        if (!instance_names[i][0] || !available_name(av, avail_count, instance_names[i])) {
            free(av); disable_ngx("required instance extension unavailable"); return count;
        }
        if (!has_name(enabled, count, instance_names[i])) needed++;
    }
    free(av);
    if (needed > capacity-count) { disable_ngx("instance extension capacity exhausted"); return count; }
    for (uint32_t i=0; i<instance_count; i++)
        if (!has_name(enabled, count, instance_names[i])) enabled[count++] = instance_names[i];
    LOG("[ngx] required instance extensions prepared: %u\n", instance_count);
    return count;
}
uint32_t ngx_probe_device_extensions(VkInstance instance, VkPhysicalDevice gpu,
                                     const VkExtensionProperties *available, uint32_t available_count,
                                     const char **enabled, uint32_t count, uint32_t capacity) {
    if (!loaded || !allowed) return count;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    if (props.vendorID != 0x10de) { disable_ngx("selected GPU is not NVIDIA"); return count; }
    int n = query_device(instance, gpu, device_names, 16);
    if (n < 0 || n > 16) { disable_ngx("device extension query failed"); return count; }
    device_count = (uint32_t)n;
    uint32_t needed=0;
    for (uint32_t i=0; i<device_count; i++) {
        if (!device_names[i][0] || !available_name(available, available_count, device_names[i])) {
            disable_ngx("required device extension unavailable"); return count;
        }
        if (!has_name(enabled, count, device_names[i])) needed++;
    }
    if (needed > capacity-count) { disable_ngx("device extension capacity exhausted"); return count; }
    for (uint32_t i=0; i<device_count; i++)
        if (!has_name(enabled, count, device_names[i])) enabled[count++] = device_names[i];
    LOG("[ngx] required device extensions prepared: %u\n", device_count);
    return count;
}
void ngx_probe_initialize(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) {
    if (!loaded || !allowed) return;
    int r = start_ngx(instance, gpu, device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
    if (r == 0) { initialized = true; LOG("[ngx] NGX INIT SUCCESS; no DLAA feature created\n"); }
    else { LOG("[ngx] NGX INIT FAILED: %s\n", bridge_status()); allowed = false; }
}
// The diagnostic is enabled only when BOTH environment flags are explicitly 1.
// Normal launches never allocate, create, or evaluate an NGX DLAA feature.
bool ngx_probe_shadow_enabled(void) {
    const char *p = getenv("LARECOMP_NGX_PROBE"), *e = getenv("LARECOMP_NGX_REALFRAME");
    return initialized && allowed && !g_settings.dlaa && p && !strcmp(p,"1") && e && !strcmp(e,"1");
}
void ngx_probe_shadow_frame(VkDevice device, VkCommandBuffer cmd, const NgxRealFrame *fr) {
    static bool attempted;
    if (attempted || !ngx_probe_shadow_enabled() || !fr || !cmd || !fr->w || !fr->h) return;
    attempted = true;  // exactly one evaluation for the lifetime of this process
    LOG("[ngx] Gate 2C: real-scene DLAA shadow test, %ux%u, FSR2 displayed\n", fr->w,fr->h);
    int r = create_dlaa(device,cmd,fr->w,fr->h);
    if (r != 0) {
        LOG("[ngx] DLAA REAL FRAME CREATE FAILED: %s; FSR2 unchanged\n", bridge_status());
        return;
    }
    LOG("[ngx] DLAA REAL FRAME CREATE SUCCESS\n");
    r = evaluate_dlaa(cmd,fr);
    if (r == 0) LOG("[ngx] DLAA REAL FRAME EVALUATE SUCCESS (shadow only; NOT displayed)\n");
    else LOG("[ngx] DLAA REAL FRAME EVALUATE FAILED: %s; FSR2 unchanged\n", bridge_status());
}
// Gate 2E: normal game launches load NGX when DLAA is selected in saved settings.
// The diagnostic launcher can initialize NGX even while selecting the Game/FSR2 option,
// allowing a live F1 switch. On failure fall back for the lifetime of the process.
bool ngx_probe_dlaa_ready(void) { return initialized && allowed; }
bool ngx_probe_dlaa_enabled(void) { return ngx_probe_dlaa_ready() && g_settings.dlaa; }
bool ngx_probe_dlaa_frame(VkDevice device, VkCommandBuffer cmd, const NgxRealFrame *fr) {
    static bool failed, created;
    static unsigned success_frames;
    if (!ngx_probe_dlaa_enabled() || failed || !fr || !cmd) return false;
    if (!created) {
        LOG("[ngx] Gate 2E: creating persistent DLAA at %ux%u (F1 controlled)\n",fr->w,fr->h);
        if (create_dlaa(device,cmd,fr->w,fr->h) != 0) {
            LOG("[ngx] DLAA PERSISTENT CREATE FAILED: %s; FSR2 fallback until restart\n",bridge_status());
            failed = true;
            return false;
        }
        created = true;
        LOG("[ngx] DLAA PERSISTENT CREATE SUCCESS\n");
    }
    if (evaluate_dlaa(cmd,fr) != 0) {
        LOG("[ngx] DLAA PERSISTENT EVALUATE FAILED: %s; FSR2 fallback until restart\n",bridge_status());
        failed = true;
        return false;
    }
    ++success_frames;
    if (success_frames == 1) LOG("[ngx] DLAA PERSISTENT EVALUATE SUCCESS; output blitted to scene (HUD above)\n");
    if (success_frames % 3600 == 0) LOG("[ngx] DLAA PERSISTENT PROGRESS: %u frames\n",success_frames);
    return true;
}
void ngx_probe_shutdown(VkDevice device) {
    if (!initialized || !loaded) return;
    int r = stop_ngx(device);
    LOG("[ngx] NGX shutdown: %s (%s)\n", r == 0 ? "SUCCESS" : "FAILED", bridge_status());
    initialized = false;
}
#else
uint32_t ngx_probe_instance_extensions(const char **e, uint32_t n, uint32_t cap) { (void)e;(void)cap;return n; }
uint32_t ngx_probe_device_extensions(VkInstance i, VkPhysicalDevice p, const VkExtensionProperties *av, uint32_t na,
                                     const char **e, uint32_t n, uint32_t cap) {
    (void)i;(void)p;(void)av;(void)na;(void)e;(void)cap;return n;
}
void ngx_probe_initialize(VkInstance i, VkPhysicalDevice p, VkDevice d) {(void)i;(void)p;(void)d;}
bool ngx_probe_shadow_enabled(void) { return false; }
void ngx_probe_shadow_frame(VkDevice d, VkCommandBuffer c, const NgxRealFrame *f) {(void)d;(void)c;(void)f;}
bool ngx_probe_dlaa_ready(void) { return false; }
bool ngx_probe_dlaa_enabled(void) { return false; }
bool ngx_probe_dlaa_frame(VkDevice d, VkCommandBuffer c, const NgxRealFrame *f) {(void)d;(void)c;(void)f;return false;}
void ngx_probe_shutdown(VkDevice d) {(void)d;}
#endif
