// PERF2-09d: the executable's side of NVIDIA DLAA (mp4_ngx_loader.h). Adapted from PrimeRecomp's
// runtime/nvn/vulkan/dlss.cpp (MIT License; the notice is in runtime/nvn/ngx/LICENSE-PrimeRecomp.txt): the Windows
// loader, in C, with an ABI check, the extension checks of the inherited ngx_probe.c, and MP4_UPSCALE=dlaa as the
// only way in. The inherited Z-A probe (ngx_probe.c, pkza_ngx_bridge.dll) is left as it was.
#include "mp4_ngx_loader.h"
#include "mp4_upscale.h"
#include "../../rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *fail_why;  // set once: the reason DLAA is not used this session
static bool inst_done, dev_done, inited;

static bool wanted(void) { return mp4_upscale_boot_kind() == MP4_UPSCALE_DLAA; }
static void fail(const char *why) {
    if (fail_why) return;
    fail_why = why;
    LOG("[mp4-dlaa] not used this session: %s\n", why);
}
static bool has_name(const char **names, uint32_t count, const char *value) {
    for (uint32_t i = 0; i < count; i++) if (!strcmp(names[i], value)) return true;
    return false;
}
static bool available_name(const VkExtensionProperties *av, uint32_t count, const char *value) {
    for (uint32_t i = 0; i < count; i++) if (!strcmp(av[i].extensionName, value)) return true;
    return false;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

static struct {
    bool tried;
    HMODULE mod;
    uint32_t (*abi)(void);
    void (*set_log)(void (*)(const char *));
    const char *(*status)(void);
    uint32_t (*available)(void);
    uint32_t (*instance_ext)(const char **, uint32_t);
    uint32_t (*device_ext)(void *, void *, const char **, uint32_t);
    void (*init)(void *, void *, void *, void *, void *);
    void (*shutdown)(void *);
    uint32_t (*evaluate)(const Mp4NgxEval *);
} B;

static void log_line(const char *line) { LOG("%s", line); }  // (the bridge's lines end with a newline)

#define SYM(f, name) (*(FARPROC *)&B.f = GetProcAddress(B.mod, name)) != NULL

bool mp4_ngx_load(const char **why) {
    if (B.tried) {
        if (!B.mod && why) *why = fail_why ? fail_why : "mp4_ngx_bridge.dll not loaded";
        return B.mod != NULL;
    }
    B.tried = true;
    if (GetModuleHandleW(L"pkza_ngx_bridge.dll")) {  // (two NGX users in one process: not supported)
        fail("the inherited Z-A NGX probe (pkza_ngx_bridge.dll) is loaded: unset LARECOMP_NGX_PROBE / F1 DLAA");
        if (why) *why = fail_why;
        return false;
    }
    wchar_t p[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, p, MAX_PATH);
    if (!n || n >= MAX_PATH) { fail("the executable's folder could not be found"); if (why) *why = fail_why; return false; }
    while (n > 0 && p[n - 1] != L'\\' && p[n - 1] != L'/') n--;
    p[n] = 0;
    wcscat(p, L"mp4_ngx_bridge.dll");
    if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) {
        fail("the optional DLAA module (mp4_ngx_bridge.dll) is not installed next to the program");
        if (why) *why = fail_why;
        return false;
    }
    // What the bridge imports is looked for in its own folder, then the program's folder and System32 - never the
    // current directory or PATH (CODE-AUDIT-01E, AUD01-010; was LOAD_WITH_ALTERED_SEARCH_PATH, which falls back to them)
    B.mod = LoadLibraryExW(p, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!B.mod) {
        static char b[96];
        snprintf(b, sizeof b, "mp4_ngx_bridge.dll did not load (Windows error %lu)", GetLastError());
        fail(b);
        if (why) *why = fail_why;
        return false;
    }
    bool ok = SYM(abi, "mp4ngx_abi") && SYM(set_log, "mp4ngx_set_log") && SYM(status, "mp4ngx_status") &&
              SYM(available, "mp4ngx_available") && SYM(instance_ext, "mp4ngx_instance_extensions") &&
              SYM(device_ext, "mp4ngx_device_extensions") && SYM(init, "mp4ngx_init") && SYM(shutdown, "mp4ngx_shutdown") &&
              SYM(evaluate, "mp4ngx_evaluate");
    if (!ok || B.abi() != MP4NGX_ABI) {
        static char b[128];
        snprintf(b, sizeof b, "mp4_ngx_bridge.dll is not from this version (ABI %#x, this executable %#x): build it again",
                 ok ? B.abi() : 0u, (unsigned)MP4NGX_ABI);
        FreeLibrary(B.mod);
        memset(&B, 0, sizeof B);
        B.tried = true;
        fail(b);
        if (why) *why = fail_why;
        return false;
    }
    B.set_log(log_line);
    LOG("[mp4-dlaa] mp4_ngx_bridge.dll loaded (ABI %#x)\n", B.abi());
    return true;
}

static const char *bridge_status(void) { return B.mod ? B.status() : "bridge not loaded"; }

uint32_t mp4_ngx_instance_extensions(const char **enabled, uint32_t count, uint32_t capacity) {
    if (!wanted() || fail_why || !mp4_ngx_load(NULL)) return count;
    const char *names[16];
    uint32_t n = B.instance_ext(names, 16);
    if (!n && strcmp(bridge_status(), "not started")) { fail(bridge_status()); return count; }
    uint32_t na = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &na, NULL) != VK_SUCCESS || na > 4096) { fail("instance extensions could not be listed"); return count; }
    VkExtensionProperties *av = calloc(na ? na : 1, sizeof *av);
    if (!av || vkEnumerateInstanceExtensionProperties(NULL, &na, av) != VK_SUCCESS) { free(av); fail("instance extensions could not be listed"); return count; }
    uint32_t need = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!available_name(av, na, names[i])) {
            static char b[VK_MAX_EXTENSION_NAME_SIZE + 64];
            snprintf(b, sizeof b, "the Vulkan instance has no %s, which NGX needs", names[i]);
            free(av);
            fail(b);
            return count;
        }
        if (!has_name(enabled, count, names[i])) need++;
    }
    free(av);
    if (need > capacity - count) { fail("no room for NGX's instance extensions"); return count; }
    for (uint32_t i = 0; i < n; i++) if (!has_name(enabled, count, names[i])) enabled[count++] = names[i];
    inst_done = true;
    LOG("[mp4-dlaa] NGX instance extensions: %u (%u added)\n", n, need);
    return count;
}

uint32_t mp4_ngx_device_extensions(VkInstance instance, VkPhysicalDevice gpu, const VkExtensionProperties *available,
                                   uint32_t available_count, const char **enabled, uint32_t count, uint32_t capacity) {
    if (!wanted() || fail_why || !inst_done) return count;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    if (props.vendorID != 0x10de) { fail("the GPU in use is not NVIDIA's"); return count; }
    const char *names[16];
    uint32_t n = B.device_ext((void *)instance, (void *)gpu, names, 16);
    if (!n && strcmp(bridge_status(), "not started")) { fail(bridge_status()); return count; }
    uint32_t need = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!available_name(available, available_count, names[i])) {
            static char b[VK_MAX_EXTENSION_NAME_SIZE + 64];
            snprintf(b, sizeof b, "the GPU driver has no %s, which NGX needs", names[i]);
            fail(b);
            return count;
        }
        if (!has_name(enabled, count, names[i])) need++;
    }
    if (need > capacity - count) { fail("no room for NGX's device extensions"); return count; }
    for (uint32_t i = 0; i < n; i++) if (!has_name(enabled, count, names[i])) enabled[count++] = names[i];
    dev_done = true;
    LOG("[mp4-dlaa] NGX device extensions: %u (%u added)\n", n, need);
    return count;
}

void mp4_ngx_init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) {
    if (!wanted() || fail_why || !inst_done || !dev_done || inited) return;
    inited = true;
    B.init((void *)instance, (void *)gpu, (void *)device, (void *)vkGetInstanceProcAddr, (void *)vkGetDeviceProcAddr);
    if (!B.available()) fail(bridge_status());
}

bool mp4_ngx_ready(const char **why) {
    if (fail_why || !B.mod || !inited || !B.available()) {
        if (why) *why = fail_why ? fail_why : !B.mod ? "mp4_ngx_bridge.dll not loaded" : !inited ? "NGX was not initialised" : bridge_status();
        return false;
    }
    return true;
}

bool mp4_ngx_evaluate(const Mp4NgxEval *e) { return mp4_ngx_ready(NULL) && B.evaluate(e) != 0; }

void mp4_ngx_shutdown(VkDevice device) {
    if (B.mod && inited) B.shutdown((void *)device);
    inited = false;
}

#else  // (NGX's bridge is Windows-only here)

bool mp4_ngx_load(const char **why) {
    if (wanted()) fail("DLAA is Windows-only in this build");
    if (why) *why = "DLAA is Windows-only in this build";
    return false;
}
uint32_t mp4_ngx_instance_extensions(const char **enabled, uint32_t count, uint32_t capacity) {
    (void)enabled, (void)capacity;
    return count;
}
uint32_t mp4_ngx_device_extensions(VkInstance instance, VkPhysicalDevice gpu, const VkExtensionProperties *available,
                                   uint32_t available_count, const char **enabled, uint32_t count, uint32_t capacity) {
    (void)instance, (void)gpu, (void)available, (void)available_count, (void)enabled, (void)capacity;
    (void)has_name, (void)available_name, (void)inst_done, (void)dev_done, (void)inited;
    return count;
}
void mp4_ngx_init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) { (void)instance, (void)gpu, (void)device; }
bool mp4_ngx_ready(const char **why) {
    if (why) *why = "DLAA is Windows-only in this build";
    return false;
}
bool mp4_ngx_evaluate(const Mp4NgxEval *e) { (void)e; return false; }
void mp4_ngx_shutdown(VkDevice device) { (void)device; }

#endif
